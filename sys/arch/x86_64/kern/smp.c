/*-
 * Copyright (c) 2002-2026 The UbixOS Project.  All rights reserved.
 *
 * x86-64 SMP application-processor startup (smp-plan, x86_64 AP boot).
 *
 * Brings the secondary CPUs out of reset via the standard INIT-SIPI-SIPI
 * sequence.  IPIs are sent through the **x2APIC** (MSR-based) rather than the
 * legacy xAPIC MMIO window, so no LAPIC page has to be mapped (the MMIO base is
 * above the low-1 GB physmap).  Each AP starts in 16-bit real mode at the copied
 * trampoline (boot/ap_trampoline.S), walks to 64-bit long mode on the shared
 * kernel PML4, and lands in x86_64_ap_entry().
 *
 * Each AP then enters the shared scheduler (x86_64_ap_entry): it becomes a
 * per-CPU idle task and runs runnable threads off the (SMP-safe) run queue in
 * parallel with the BSP, sleeping in hlt — woken by the reschedule IPI — when
 * nothing is runnable.
 */

#include "../x86_64.h"
#include <x86_64/pcpu.h>
#include <ubixos/cpu_enum.h>
#include <ubixos/vitals.h>
#include <ubixos/sched.h>          /* schedNewTask, set_current, sched, QOS_IDLE — AP scheduler entry */
#include <ubixos/sched_internal.h> /* ready_mask — idle-loop missed-wakeup guard */
#include <lib/kmalloc.h>
#include <lib/kconsole.h> /* kconsole_enable_mp — engage console locking once SMP is live */
#include <string.h>

#define MSR_APIC_BASE 0x1B         /* IA32_APIC_BASE: bit11 = global enable, bit10 = x2APIC */
#define MSR_X2APIC_SVR 0x80F       /* Spurious Interrupt Vector Register */
#define MSR_X2APIC_LINT0 0x835     /* LVT LINT0 */
#define MSR_X2APIC_LINT1 0x836     /* LVT LINT1 */
#define MSR_X2APIC_ICR 0x830       /* x2APIC Interrupt Command Register (single 64-bit write) */
#define MSR_X2APIC_EOI 0x80B       /* End Of Interrupt */
#define MSR_X2APIC_LVT_TIMER 0x832 /* LVT Timer: vector, mask (bit 16), periodic (bit 17) */
#define MSR_X2APIC_TMR_INIT 0x838  /* timer initial count */
#define MSR_X2APIC_TMR_CUR 0x839   /* timer current count */
#define MSR_X2APIC_TMR_DIV 0x83E   /* timer divide configuration */

#define SVR_ENABLE 0x100u       /* SVR bit 8: software-enable the LAPIC */
#define LVT_MASKED (1u << 16)   /* LVT mask bit */
#define LVT_PERIODIC (1u << 17) /* LVT timer mode = periodic */
#define TMR_DIV_16 0x3u         /* divide configuration: bus clock / 16 */
#define HZ_TICK 100u            /* scheduler tick rate (matches the BSP's PIT) */
#define LVT_EXTINT 0x700u       /* delivery mode = ExtINT (pass the 8259 through) */
#define LVT_NMI 0x400u          /* delivery mode = NMI */

#define APIC_BASE_ENABLE (1u << 11)
#define APIC_BASE_X2APIC (1u << 10)

/* ICR command fields (low 32 bits). */
#define ICR_INIT 0x00000500u    /* delivery mode = INIT */
#define ICR_STARTUP 0x00000600u /* delivery mode = Startup (SIPI) */
#define ICR_ASSERT 0x00004000u  /* level = assert */

#define AP_TRAMP_PHYS 0x8000  /* low page the trampoline runs at (SIPI vector 0x08) */
#define AP_ARGS_PHYS 0x8F00   /* arg block within that page (matches ap_trampoline.S) */
#define AP_SIPI_VECTOR 0x08   /* AP_TRAMP_PHYS >> 12 */
#define AP_KSTACK_SIZE 0x8000 /* 32 KB per-AP kernel stack */

extern u8 ap_trampoline_start[];
extern u8 ap_trampoline_end[];

static u64 g_kernel_cr3; /* the kernel PML4 the APs run on (captured at init) */

/* LAPIC timer counts per 10 ms tick, measured once on the BSP against the TSC
 * (x86_64_lapic_timer_init) and shared: every LAPIC runs off the same bus clock.
 * 0 until measured; an AP arms its timer the first time it sees it non-zero. */
static volatile u32 g_lapic_tick_count;
static int g_smp_aps_online; /* APs started by x86_64_smp_init (0 = BSP only) */

static u64 rdmsr64(u32 msr)
{
	u32 lo, hi;
	__asm__ __volatile__("rdmsr" : "=a"(lo), "=d"(hi) : "c"(msr));
	return ((u64)hi << 32) | lo;
}

static void wrmsr64(u32 msr, u64 val)
{
	__asm__ __volatile__("wrmsr" : : "c"(msr), "a"((u32)val), "d"((u32)(val >> 32)));
}

/** @return non-zero if the CPU advertises x2APIC (CPUID.1:ECX bit 21). */
static int x2apic_supported(void)
{
	u32 a = 1, b = 0, c = 0, d = 0;
	__asm__ __volatile__("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(1));
	return (c & (1u << 21)) != 0;
}

/* Busy-loop delays.  These must NOT depend on the PIT/sysTicks: enabling the
 * LAPIC re-gates the CPU's interrupt input through LINT0, so the 8259 timer is
 * briefly not delivering until LINT0=ExtINT is set, and the AP-start sequence
 * runs across that window.  Iteration counts are rough (QEMU is lenient about
 * INIT-SIPI timing). */
static void delay_long(void) /* ~INIT->SIPI gap (>=10 ms equivalent) */
{
	for (volatile u64 i = 0; i < 20000000ULL; i++)
		__asm__ __volatile__("pause");
}

static void delay_short(void) /* ~SIPI->SIPI gap */
{
	for (volatile int i = 0; i < 200000; i++)
		__asm__ __volatile__("pause");
}

#define RESCHED_VECTOR 0xFD       /* SMP reschedule IPI (isr_resched in isr.S / idt.c) */
#define TLB_SHOOTDOWN_VECTOR 0xFC /* SMP TLB-shootdown IPI (isr_tlbflush in isr.S / idt.c) */
#define ICR_FIXED 0x00000000u     /* delivery mode = Fixed (vector in low 8 bits) */

/* TLB-shootdown rendezvous: one VA in flight at a time, serialised by g_tlb_busy.
 * The IPI handler (isr_tlbflush, isr.S) reads g_tlb_shootdown_va, invlpg's it, then
 * decrements g_tlb_shootdown_acks — so those two are non-static (referenced from asm). */
volatile u64 g_tlb_shootdown_va;
volatile int g_tlb_shootdown_acks;
static volatile int g_tlb_busy;

/** Send an x2APIC IPI: @cmd (delivery mode + vector + flags) to @apicid. */
static void send_ipi(u32 apicid, u32 cmd)
{
	wrmsr64(MSR_X2APIC_ICR, ((u64)apicid << 32) | cmd);
}

/** Signal end-of-interrupt to this CPU's x2APIC. */
void x86_64_lapic_eoi(void)
{
	wrmsr64(MSR_X2APIC_EOI, 0);
}

/**
 * Measure how many LAPIC timer counts make one scheduler tick, against the TSC.
 *
 * Runs the timer one-shot and masked from its maximum count for 10 ms of TSC
 * time and reads how far it fell.  Needs the BSP's TSC calibration.
 *
 * @return counts per tick, or 0 if the TSC is not calibrated.
 */
static u32 lapic_timer_calibrate(void)
{
	u64 hz = x86_64_tsc_hz(), t0, span;
	u32 left;

	if (hz == 0)
		return 0;
	span = hz / HZ_TICK;
	wrmsr64(MSR_X2APIC_TMR_DIV, TMR_DIV_16);
	wrmsr64(MSR_X2APIC_LVT_TIMER, LVT_MASKED | APIC_TIMER_VECTOR);
	wrmsr64(MSR_X2APIC_TMR_INIT, 0xFFFFFFFFu);
	t0 = x86_64_rdtsc();
	while (x86_64_rdtsc() - t0 < span)
		__asm__ __volatile__("pause");
	left = (u32)rdmsr64(MSR_X2APIC_TMR_CUR);
	wrmsr64(MSR_X2APIC_TMR_INIT, 0); /* stop */
	return 0xFFFFFFFFu - left;
}

/**
 * Measure the LAPIC timer rate on the BSP and let the APs arm their timers.
 *
 * Call once, after x86_64_tsc_calibrate(): the APs are started (x86_64_smp_init)
 * before the TSC is calibrated, so an AP cannot measure the rate itself.  The
 * BSP measures it on its own LAPIC (left stopped and masked; the BSP keeps
 * ticking off the PIT), publishes it, then sends the reschedule IPI so every
 * idle AP leaves hlt and arms its timer (x86_64_ap_entry).
 */
void x86_64_lapic_timer_init(void)
{
	u32 n;

	if (g_smp_aps_online == 0)
		return; /* no APs: the BSP's PIT is the only tick */
	n = lapic_timer_calibrate();
	if (n == 0)
	{
		kprintf("smp: TSC not calibrated; AP LAPIC timers not started\n");
		return;
	}
	__atomic_store_n(&g_lapic_tick_count, n, __ATOMIC_RELEASE);
	kprintf("smp: LAPIC timer %u counts per tick; arming %d AP(s)\n", n, g_smp_aps_online);
	arch_smp_reschedule();
}

/**
 * Start this AP's periodic 100 Hz LAPIC timer (vector APIC_TIMER_VECTOR).
 *
 * Only the BSP gets the PIT (IRQ0), so without this an AP never takes a timer
 * interrupt: a CPU-bound user task on it is never preempted, never charged a
 * time slice and never sees a signal.  The tick handler (idt.c) charges the
 * tick and preempts ring 3 exactly as IRQ0 does on the BSP; global timekeeping
 * (sysTicks, callouts) stays on the BSP.
 *
 * @return 1 if the timer was armed, 0 if the rate is not measured yet.
 */
int x86_64_lapic_timer_start(void)
{
	u32 n = __atomic_load_n(&g_lapic_tick_count, __ATOMIC_ACQUIRE);

	if (n == 0)
		return 0;
	wrmsr64(MSR_X2APIC_TMR_DIV, TMR_DIV_16);
	wrmsr64(MSR_X2APIC_LVT_TIMER, LVT_PERIODIC | APIC_TIMER_VECTOR);
	wrmsr64(MSR_X2APIC_TMR_INIT, n);
	return 1;
}

/**
 * Wake the application processors so an idle one re-runs sched() and picks up
 * newly-enqueued work.  Called (as arch_smp_reschedule) from the MI run-queue
 * enqueue.  Sends a fixed reschedule IPI to every online AP except the caller's
 * own CPU; a busy AP ignores it (isr_resched just EOIs), an idle (hlt'd) AP wakes.
 * Runs under schedulerSpinLock — a single wrmsr per AP, so it is cheap.
 */
void arch_smp_reschedule(void)
{
	u32 self = curcpu()->cpuid;
	int c;

	for (c = 1; c < MAXCPU; c++)
	{
		if ((u32)c == self || g_pcpu[c].heartbeat == 0)
			continue; /* not this CPU, and only CPUs that came online */
		send_ipi(g_pcpu[c].apicid, RESCHED_VECTOR | ICR_FIXED | ICR_ASSERT);
	}
}

/**
 * Targeted reschedule (arch_smp_reschedule_cpu override): wake exactly @cpu so it
 * re-runs the scheduler and picks up work just enqueued on its per-CPU run queue.
 * One x2APIC IPI, no broadcast — the per-CPU-run-queue fast path.  No-op for the
 * caller's own CPU or a CPU that never came online.  Runs under schedulerSpinLock.
 */
void arch_smp_reschedule_cpu(unsigned cpu)
{
	if (cpu >= MAXCPU || cpu == curcpu()->cpuid || g_pcpu[cpu].heartbeat == 0)
		return;
	send_ipi(g_pcpu[cpu].apicid, RESCHED_VECTOR | ICR_FIXED | ICR_ASSERT);
}

/**
 * Cross-CPU TLB shootdown.  After a PTE in the address space rooted at @pml4_phys
 * has changed, flush @va from this CPU and from every other online CPU currently
 * running that same address space (a sibling thread sharing the cr3).
 *
 * x86 invlpg is local-only, so a stale entry on another CPU would let a sibling
 * thread keep using an old (e.g. pre-COW, read-only) mapping.  aarch64 needs no
 * equivalent — its `tlbi ... is` broadcasts in hardware.
 *
 * Fast path: a single-threaded process (and a not-yet-live AS being built by exec)
 * runs on at most one CPU, so the same-cr3 scan finds no remote target and this is
 * just a local invlpg — no IPI, no spin (so the common case pays almost nothing and
 * cannot deadlock).  Only a genuinely shared AS live elsewhere triggers the
 * rendezvous.  The wait runs with interrupts enabled and the handler is lock-free,
 * so servicing an inbound shootdown while we hold g_tlb_busy cannot deadlock against
 * another sender.
 */
void x86_64_tlb_shootdown(u64 pml4_phys, u64 va)
{
	int targets[MAXCPU];
	int nt = 0;
	u32 self;
	u64 rflags;
	int c;

	__asm__ __volatile__("invlpg (%0)" : : "r"((void *)(uintptr_t)va) : "memory"); /* local */

	self = curcpu()->cpuid;
	for (c = 0; c < MAXCPU; c++)
	{
		kTask_t *cur;

		if ((u32)c == self || g_pcpu[c].heartbeat == 0)
			continue;
		cur = g_pcpu[c].current;
		if (cur != 0 && cur->md.md_cr3 == pml4_phys)
			targets[nt++] = c;
	}
	if (nt == 0)
		return; /* address space not live on any other CPU — local flush sufficed */

	__asm__ __volatile__("pushfq; popq %0" : "=r"(rflags)::"memory");
	__asm__ __volatile__("sti"); /* keep IF on through the spins so we serve others' shootdowns */

	while (__sync_lock_test_and_set(&g_tlb_busy, 1))
		__asm__ __volatile__("pause");

	g_tlb_shootdown_va = va;
	__sync_synchronize();
	g_tlb_shootdown_acks = nt;
	__sync_synchronize();

	for (c = 0; c < nt; c++)
		send_ipi(g_pcpu[targets[c]].apicid, TLB_SHOOTDOWN_VECTOR | ICR_FIXED | ICR_ASSERT);

	while (g_tlb_shootdown_acks != 0)
		__asm__ __volatile__("pause");

	__sync_lock_release(&g_tlb_busy);

	if ((rflags & 0x200) == 0)
		__asm__ __volatile__("cli"); /* restore the caller's interrupt-disable state */
}

/**
 * AP 64-bit C entry (reached from ap_trampoline.S once in long mode on the kernel
 * PML4).  Set up this CPU's per-CPU GS + execution environment, become a dedicated
 * idle task, and enter the shared scheduler: from here the AP pulls runnable tasks
 * off the (now SMP-safe) run queue and runs them in parallel with the BSP.
 *
 * The idle task is QOS_IDLE and is installed as curcpu()->idle so sched() dispatches
 * it explicitly (never enqueued).  When no task is runnable the idle loop sleeps in
 * hlt and is woken by the reschedule IPI (arch_smp_reschedule, sent on enqueue).
 * Does not return.  A per-CPU LAPIC timer (x86_64_lapic_timer_start) gives the AP
 * its own tick, so CPU-bound tasks on it are preempted like on the BSP.
 */
void x86_64_ap_entry(u32 cpuid)
{
	kTask_t *idle;
	int timer_armed = 0;

	x86_64_pcpu_install(cpuid);    /* GS_BASE -> g_pcpu[cpuid]; curcpu() valid */
	x86_64_ap_load_gdt_tss(cpuid); /* shared GDT + this CPU's TSS + the shared IDT */

	/* Every CPU has its own local APIC and must enable it itself: x2APIC mode +
	 * the SVR software-enable bit, as the BSP does in x86_64_smp_init.  Without
	 * this the AP's LAPIC stays software-disabled and silently drops the
	 * reschedule IPI — tasks homed on this CPU's run queue sat READY forever
	 * while it slept in hlt (the 2-CPU desktop hang: authd/login never ran).
	 * LINT0/LINT1 stay masked: the legacy 8259 (PIT) is routed to the BSP only. */
	{
		u64 ab = rdmsr64(MSR_APIC_BASE);
		wrmsr64(MSR_APIC_BASE, ab | APIC_BASE_ENABLE | APIC_BASE_X2APIC);
		wrmsr64(MSR_X2APIC_SVR, SVR_ENABLE | 0xFF);
		wrmsr64(MSR_X2APIC_LINT0, 0x10000u); /* masked */
		wrmsr64(MSR_X2APIC_LINT1, 0x10000u); /* masked */
	}

	curcpu()->heartbeat = 0xA5 + cpuid; /* liveness marker the BSP polls */

	/* Become this CPU's idle task.  schedNewTask gives it a kTask_t + kernel stack
	 * and links it into taskList; we run on the AP's own stack until the first
	 * switch_to away saves our context into idle->md.md_kstack. */
	idle = schedNewTask();
	idle->md.md_cr3 = g_kernel_cr3; /* idle runs in the kernel address space */
	idle->priority = QOS_IDLE;
	idle->base_priority = QOS_IDLE;
	idle->state = RUNNING;
	__builtin_strncpy(idle->name, "idle", sizeof(idle->name) - 1);
	set_current(idle);
	curcpu()->idle = idle;

	/* Advertise this CPU's run queue as a placement target (v2 load distribution):
	 * sched_select_cpu() will now home freshly-runnable tasks here. */
	cpu_rq(cpuid)->online = 1;

	for (;;)
	{
		/* This CPU's own tick: preempts CPU-bound user tasks here (the PIT only
		 * reaches the BSP).  The BSP measures the rate after this AP is up
		 * (x86_64_lapic_timer_init) and IPIs us; arm on the first pass after. */
		if (!timer_armed)
			timer_armed = x86_64_lapic_timer_start();

		sched(); /* pull + run a ready task; returns here when only idle is runnable */

		/* Idle: sleep in hlt until a reschedule IPI (from another CPU enqueuing work)
		 * wakes us.  Close the missed-wakeup window with IRQs disabled — check the run
		 * queue once more; if work appeared, loop without sleeping, else `sti; hlt`
		 * atomically (a pending IPI is delivered only after hlt, so it always wakes
		 * us).  ready_mask is read locklessly as a hint: a stale "empty" still gets
		 * the enqueuer's IPI, and sched() re-checks under the lock. */
		__asm__ __volatile__("cli");
		if (this_rq()->ready_mask != 0)
		{
			__asm__ __volatile__("sti");
			continue;
		}
		__asm__ __volatile__("sti; hlt");
	}
}

/**
 * Start the application processors.  Enable x2APIC on the BSP, stage the AP
 * trampoline in low memory, and INIT-SIPI-SIPI each non-boot enumerated CPU,
 * confirming liveness via its pcpu heartbeat.
 *
 * @return the number of APs that came online.
 */
int x86_64_smp_init(void)
{
	unsigned i;
	int next_cpuid = 1;
	int online = 0;
	u64 ab;

	if (g_cpu_desc_count <= 1)
	{
		kprintf("smp: single CPU; no APs to start\n");
		return 0;
	}
	if (!x2apic_supported())
	{
		kprintf("smp: x2APIC not supported; APs not started (BSP only)\n");
		return 0;
	}

	/* SMP is about to come up and the MMU is long since on — safe to engage console
	 * locking so the APs' kprintf()s don't interleave with the BSP's. */
	kconsole_enable_mp();

	/* Capture the kernel PML4 (current CR3 at early boot) — the APs run on it. */
	__asm__ __volatile__("mov %%cr3, %0" : "=r"(g_kernel_cr3));

	/* Enable x2APIC on the BSP, then software-enable the LAPIC (SVR) and route
	 * LINT0 = ExtINT so the legacy 8259 PIT keeps reaching the CPU (enabling the
	 * LAPIC otherwise gates off the external-interrupt input → the PIT, hence
	 * sysTicks + scheduler preemption, would stop dead). */
	ab = rdmsr64(MSR_APIC_BASE);
	wrmsr64(MSR_APIC_BASE, ab | APIC_BASE_ENABLE | APIC_BASE_X2APIC);
	wrmsr64(MSR_X2APIC_SVR, SVR_ENABLE | 0xFF);
	wrmsr64(MSR_X2APIC_LINT0, LVT_EXTINT);
	wrmsr64(MSR_X2APIC_LINT1, LVT_NMI);

	/* Stage the trampoline at the SIPI page. */
	memcpy(P2V(AP_TRAMP_PHYS), ap_trampoline_start, (size_t)(ap_trampoline_end - ap_trampoline_start));

	for (i = 0; i < g_cpu_desc_count; i++)
	{
		u32 apicid = (u32)g_cpu_desc[i].hwid;
		u8 *args;
		void *stack;
		int cpuid;

		if (g_cpu_desc[i].is_boot || !g_cpu_desc[i].enabled)
			continue;
		if (next_cpuid >= MAXCPU)
			break;
		cpuid = next_cpuid++;

		stack = kmalloc(AP_KSTACK_SIZE);
		if (stack == 0)
		{
			kprintf("smp: out of memory for cpu%d stack\n", cpuid);
			continue;
		}

		/* Fill the trampoline arg block (physical low memory, reached via P2V). */
		args = (u8 *)P2V(AP_ARGS_PHYS);
		*(volatile u32 *)(args + 0x00) = (u32)g_kernel_cr3;                      /* ARG_CR3 */
		*(volatile u64 *)(args + 0x08) = (u64)(uintptr_t)stack + AP_KSTACK_SIZE; /* ARG_STACK */
		*(volatile u32 *)(args + 0x10) = (u32)cpuid;                             /* ARG_CPUID */
		*(volatile u64 *)(args + 0x18) = (u64)(uintptr_t)&x86_64_ap_entry;       /* ARG_ENTRY */

		g_pcpu[cpuid].apicid = apicid;
		g_pcpu[cpuid].heartbeat = 0;
		__asm__ __volatile__("mfence" ::: "memory");

		/* INIT, then two SIPIs (Intel MP startup protocol). */
		send_ipi(apicid, ICR_INIT | ICR_ASSERT);
		delay_long(); /* >=10 ms */
		send_ipi(apicid, ICR_STARTUP | AP_SIPI_VECTOR);
		delay_short();
		send_ipi(apicid, ICR_STARTUP | AP_SIPI_VECTOR);

		/* Wait for the AP to set its heartbeat (busy loop — independent of the PIT). */
		{
			volatile u64 spin = 0;
			while (g_pcpu[cpuid].heartbeat == 0 && spin < 100000000ULL)
			{
				spin++;
				__asm__ __volatile__("pause");
			}
		}

		if (g_pcpu[cpuid].heartbeat != 0)
		{
			kprintf(
			    "smp: cpu%d (apic %u) online (heartbeat 0x%X)\n", cpuid, apicid, g_pcpu[cpuid].heartbeat);
			online++;
		}
		else
		{
			kprintf("smp: cpu%d (apic %u) did NOT start\n", cpuid, apicid);
		}
	}

	kprintf("smp: %d AP(s) online (+ BSP)\n", online);
	g_smp_aps_online = online;
	return online;
}
