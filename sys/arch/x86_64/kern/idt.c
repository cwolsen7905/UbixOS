/*-
 * Copyright (c) 2002-2026 The UbixOS Project.  All rights reserved.
 *
 * x86-64 IDT + exception handling (long-mode bring-up Phase 2).
 *
 * Builds a 256-entry 64-bit IDT, installs the 32 CPU-exception stubs (isr.S), and
 * provides the C handler that dumps the trapframe over the serial console so any
 * fault is visible instead of a silent triple-fault — the x86_64 analogue of
 * i386's idt.c + aarch64's aarch64_exception.
 */

#include "x86_64.h"
#include <x86_64/pcpu.h>        /* curcpu() — report the faulting CPU in the dump */
#include <ubixos/sched.h>       /* _current, sched() — ring-3 fault containment */
#include <ubixos/endtask.h>     /* endTask */
#include <sys/trap.h>           /* struct trapframe */
#include <machine/signal.h>     /* X86_64_SIGTRAMP_RETADDR, struct ubx_sigcontext */
#include <ubixos/signal.h>      /* signal_fault_deliver */
#include <sys/sysproto_posix.h> /* struct sys_sigreturn_args, sys_sigreturn */
#include <vmm/vm_map.h>         /* vmm_demand_fault — lazy PT_LOAD / mmap page faulting */

#define KERNEL_CS 0x08    /* 64-bit code selector (start.S GDT) */
#define IDT_GATE_INT 0x8E /* present, DPL0, 64-bit interrupt gate */
#define NIDT 256

/* 64-bit IDT gate descriptor (16 bytes). */
struct idt_gate
{
	u16 off_lo;
	u16 selector;
	u8 ist;
	u8 attr;
	u16 off_mid;
	u32 off_hi;
	u32 zero;
} __attribute__((packed));

struct idt_ptr
{
	u16 limit;
	u64 base;
} __attribute__((packed));

/*
 * Trapframe — matches the push order in isr_common (isr.S): GP regs (rax at the
 * lowest address), then vector + error code, then the CPU-pushed iret frame.
 */
static struct idt_gate g_idt[NIDT];
static struct idt_ptr g_idt_ptr;

extern void *isr_stub_table[48]; /* isr.S — 32 CPU exceptions + 16 PIC IRQ stubs */
extern void isr_syscall(void);   /* isr.S — the int 0x80 (vector 128) entry */
extern void isr_syscall81(void); /* isr.S — the int 0x81 (vector 129) native-ABI entry */
extern void isr_resched(void);   /* isr.S — reschedule IPI (vector 0xFD): EOI + iretq */
extern void isr_tlbflush(void);  /* isr.S — TLB-shootdown IPI (vector 0xFC): invlpg + ack + EOI */
extern void isr_apictimer(void); /* isr.S — per-AP LAPIC timer tick (vector 0xFB) */

#define IDT_GATE_USER 0xEE /* present, DPL3, 64-bit interrupt gate (ring 3 may invoke) */

static void idt_set_gate(int vec, void *handler, u8 attr)
{
	u64 addr = (u64)handler;
	g_idt[vec].off_lo = (u16)(addr & 0xFFFF);
	g_idt[vec].selector = KERNEL_CS;
	g_idt[vec].ist = 0;
	g_idt[vec].attr = attr;
	g_idt[vec].off_mid = (u16)((addr >> 16) & 0xFFFF);
	g_idt[vec].off_hi = (u32)((addr >> 32) & 0xFFFFFFFF);
	g_idt[vec].zero = 0;
}

/** Build the IDT (32 exception vectors + 16 PIC IRQ vectors + the syscall gate). */
void idt_init(void)
{
	for (int v = 0; v < 48; v++)
		idt_set_gate(v, isr_stub_table[v], IDT_GATE_INT);

	/* Vector 0x80: DPL3 so ring-3 code can `int $0x80` (the POSIX/FreeBSD syscall). */
	idt_set_gate(0x80, (void *)isr_syscall, IDT_GATE_USER);
	/* Vector 0x81: DPL3 — the UbixOS-native ABI (lib/ubix_api: MPI, ubix_getcwd). */
	idt_set_gate(0x81, (void *)isr_syscall81, IDT_GATE_USER);
	/* Vector 0xFD: the SMP reschedule IPI (DPL0 — kernel/IPI only). */
	idt_set_gate(0xFD, (void *)isr_resched, IDT_GATE_INT);
	/* Vector 0xFC: the SMP TLB-shootdown IPI (DPL0 — kernel/IPI only). */
	idt_set_gate(0xFC, (void *)isr_tlbflush, IDT_GATE_INT);
	/* Vector 0xFB: an AP's LAPIC timer tick (DPL0). */
	idt_set_gate(APIC_TIMER_VECTOR, (void *)isr_apictimer, IDT_GATE_INT);

	g_idt_ptr.limit = (u16)(sizeof(g_idt) - 1);
	g_idt_ptr.base = (u64)&g_idt[0];
	__asm__ __volatile__("lidt %0" : : "m"(g_idt_ptr));
}

/**
 * Load the (already-built) shared IDT on the calling CPU.  The IDT table itself
 * is BSP-global and lives on the shared kernel PML4, so an AP only re-runs lidt —
 * no per-CPU IDT is needed.  Called from x86_64_ap_load_gdt_tss.
 */
void idt_load(void)
{
	__asm__ __volatile__("lidt %0" : : "m"(g_idt_ptr));
}

static const char *const g_exc_names[32] = {"#DE divide error",
                                            "#DB debug",
                                            "NMI",
                                            "#BP breakpoint",
                                            "#OF overflow",
                                            "#BR bound range",
                                            "#UD invalid opcode",
                                            "#NM device n/a",
                                            "#DF double fault",
                                            "coproc seg overrun",
                                            "#TS invalid TSS",
                                            "#NP segment n/p",
                                            "#SS stack fault",
                                            "#GP general protection",
                                            "#PF page fault",
                                            "reserved(15)",
                                            "#MF x87 FP error",
                                            "#AC alignment check",
                                            "#MC machine check",
                                            "#XM SIMD FP",
                                            "#VE virtualization",
                                            "#CP control prot",
                                            "22",
                                            "23",
                                            "24",
                                            "25",
                                            "26",
                                            "27",
                                            "28",
                                            "29",
                                            "30",
                                            "31"};

/**
 * C exception handler (from isr_common).  Dumps the trapframe and halts — bring-up
 * exceptions are fatal; this just makes them visible.
 */
/* The Unix signal a ring-3 CPU exception kills its task with, for wait4's
 * W_SIGNALED status (a shell then reports "Segmentation fault", etc.). */
static u_int8_t x86_64_fault_signal(unsigned vector)
{
	switch (vector)
	{
		case 0:            /* #DE divide error */
		case 16:           /* #MF x87 FP */
		case 19:           /* #XM SIMD FP */
			return 8;  /* SIGFPE */
		case 6:            /* #UD invalid opcode */
			return 4;  /* SIGILL */
		case 17:           /* #AC alignment check */
			return 10; /* SIGBUS */
		case 3:            /* #BP breakpoint */
			return 5;  /* SIGTRAP */
		default:           /* #GP, #PF, #SS, ... */
			return 11; /* SIGSEGV */
	}
}

void x86_64_exception(struct x86_64_trapframe *tf)
{
	u64 cr2;

	/* Vector 128 (0x80) is the POSIX/FreeBSD syscall gate (DPL3) — dispatch + IRETQ. */
	if (tf->vector == 128)
	{
		x86_64_syscall(tf);
		return;
	}

	/* Vector 129 (0x81) is the UbixOS-native syscall gate (DPL3) — lib/ubix_api's
	 * MPI mailboxes, ubix_getcwd, etc.  Dispatch via the native table + IRETQ. */
	if (tf->vector == 129)
	{
		x86_64_native_syscall(tf);
		return;
	}

	/* Vectors 32..47 are hardware IRQs (PIC-remapped) — handle + EOI, then IRETQ.
	 * Vector 0xFB is an AP's own LAPIC timer: the same tick, minus the global
	 * timekeeping the BSP's PIT does. */
	if (tf->vector >= 32)
	{
		int ticked;

		/* spinLock must not yield from here: a switch before the EOI leaves the
		 * vector in service on this CPU (see spinLock in ksupport.c). */
		curcpu()->irq_depth++;
		if (tf->vector == APIC_TIMER_VECTOR)
		{
			extern void sched_account_tick(void);
			sched_account_tick();
			x86_64_lapic_eoi();
			ticked = 1;
		}
		else
			ticked = x86_64_irq((unsigned)tf->vector);
		curcpu()->irq_depth--;

		/* Preemptive scheduling: a timer tick (IRQ0) that interrupted a *user*
		 * (ring-3) task preempts it — pick the next runnable task.  The kernel
		 * itself stays non-preemptive (mirrors aarch64's EL0-only reschedule): an
		 * in-kernel context — a driver polling a virtio ring at boot, a service
		 * mid-syscall — runs to its next voluntary sched_yield()/block rather than
		 * being preempted mid-operation.  EOI was already sent by x86_64_irq, so
		 * the next task can take its own ticks.  On the way out we deliver any
		 * pending signal so Ctrl-C reaches a CPU-bound foreground program (not just
		 * one blocked in a syscall), exactly like the syscall-return path. */
		if (ticked && (tf->cs & 3) == 3 && _current != 0)
		{
			extern void signal_check(struct trapframe * frame);
			_current->td.frame = (struct trapframe *)tf;
			curcpu()->resched_pending = 0; /* this tick is the reschedule */
			signal_check((struct trapframe *)tf);
			sched();
		}
		else if (ticked)
		{
			/* A tick that landed in ring 0 cannot switch here (the kernel is not
			 * preemptible yet), but it must not be lost: it used to be dropped,
			 * so a task living in syscalls was never charged its time slice.  The
			 * next syscall return to ring 3 runs it (x86_64_syscall_return). */
			curcpu()->resched_pending = 1;
		}
		return;
	}

	/* A ring-3 fault on the magic signal-return address means a handler is
	 * returning: restore the interrupted context via sys_sigreturn (the user RSP
	 * points at the saved sigcontext) and IRETQ back into it, rather than faulting. */
	if (tf->vector == 14 && (tf->cs & 3) == 3 && tf->rip == X86_64_SIGTRAMP_RETADDR)
	{
		struct sys_sigreturn_args sra;
		sra.scp = (struct ubx_sigcontext *)(uintptr_t)tf->rsp;
		_current->td.frame = (struct trapframe *)tf;
		sys_sigreturn(&_current->td, &sra);
		return; /* tf now holds the restored context */
	}

	/* Copy-on-write: a write fault (#PF with error bit 1 set) on a PTE_COW page —
	 * hand the writer a private, writable copy and resume.  Works from ring 3 (a
	 * user store) and ring 0 (the kernel writing a user COW page).  A write fault on
	 * a non-COW read-only page returns -1 and falls through to the real fault path. */
	if (tf->vector == 14 && (tf->error & 0x2) && _current != 0 && _current->md.md_cr3 != 0)
	{
		u64 fault_va;
		__asm__ __volatile__("mov %%cr2, %0" : "=r"(fault_va));
		if (x86_64_cow_fault(_current->md.md_cr3, fault_va, (int)_current->id) == 0)
			return; /* resolved — retry the faulting store */
	}

	/* Demand paging: a NOT-PRESENT fault (#PF error bit P=0) on a VMA-tracked page —
	 * a demand-loaded ELF segment or a file-backed/anon mmap.  vmm_demand_fault
	 * materialises the page (read-only file pages shared + cached via vm_filecache,
	 * writable/anon private) and returns 0 to retry.  Works from ring 3 (a user
	 * access) and ring 0 (a syscall touching an un-faulted user page, e.g. the argv
	 * copy).  -1 means no VMA covers it → fall through to the real fault path. */
	if (tf->vector == 14 && (tf->error & 0x1) == 0 && _current != 0 && _current->md.md_cr3 != 0)
	{
		u64 fault_va;
		__asm__ __volatile__("mov %%cr2, %0" : "=r"(fault_va));
		if (vmm_demand_fault((u64 *)(uintptr_t)_current->md.md_cr3, (uintptr_t)fault_va) == 0)
		{
			return; /* resolved — retry the faulting access */
		}
	}

	__asm__ __volatile__("mov %%cr2, %0" : "=r"(cr2));

	serial_puts("\n*** x86_64 exception: ");
	serial_puts((char *)g_exc_names[tf->vector < 32 ? tf->vector : 31]);
	serial_puts(" (vec=");
	serial_putdec(tf->vector);
	serial_puts(" err=");
	serial_puthex(tf->error);
	serial_puts(")\n");
	serial_puts("  RIP=");
	serial_puthex(tf->rip);
	serial_puts(" CS=");
	serial_puthex(tf->cs);
	serial_puts(" RFLAGS=");
	serial_puthex(tf->rflags);
	serial_puts("\n  RSP=");
	serial_puthex(tf->rsp);
	serial_puts(" RBP=");
	serial_puthex(tf->rbp);
	serial_puts(" CR2=");
	serial_puthex(cr2);
	serial_puts(" pid=");
	serial_putdec(_current ? (int)_current->id : -1);
	serial_puts(" cpu=");
	serial_putdec((int)curcpu()->cpuid);
	serial_puts(" name=");
	serial_puts(_current ? (char *)_current->name : (char *)"(none)");
	serial_puts("\n");

	/* Fault-containment: a fault taken in ring 3 (CS RPL == 3) is the user
	 * program's fault, not the kernel's — terminate the task and schedule on, so a
	 * buggy app can't take down the OS (the x86_64 analog of aarch64's EL0->kill). */
	if ((tf->cs & 3) == 3)
	{
		/* Raise the signal with Unix semantics, as aarch64 does: a handler
		 * catches it; otherwise the whole process (every thread) ends. */
		if (_current != 0)
		{
			int sig = x86_64_fault_signal((unsigned)tf->vector);
			void *addr = (tf->vector == 14) ? (void *)(uintptr_t)cr2 : (void *)(uintptr_t)tf->rip;
			int code = (tf->vector == 14 && (tf->error & 1)) ? SEGV_ACCERR : SEGV_MAPERR;

			serial_puts("  (ring-3 fault — raising the signal)\n");
			signal_fault_deliver((struct trapframe *)tf, sig, addr, code);
			return; /* IRETQ into the handler frame signal_check built */
		}
		endTask(0);
		sched();
		/* not reached */
	}

	/* A ring-0 fault while servicing a *user process's* syscall (md_usp != 0 marks a
	 * ring-3 task) is almost always that syscall dereferencing a bad user-supplied
	 * value — recoverable by killing the offending task rather than halting the whole
	 * OS (e.g. a corrupt fork child passing a garbage fd).  The syscall faulted before
	 * mutating shared state in the cases that hit this, so abandoning its kernel stack
	 * is survivable.  A fault with no user task is a genuine kernel bug — halt. */
	if (_current != 0 && _current->md.md_usp != 0)
	{
		serial_puts("  (ring-0 fault in a syscall — terminating the user task)\n");
		_current->exit_signal = 11; /* SIGSEGV: a bad user pointer, as on Unix */
		endTask(_current->id);
		sched();
		/* not reached */
	}

	for (;;)
		__asm__ __volatile__("cli; hlt");
}
