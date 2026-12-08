/*-
 * Copyright (c) 2002-2026 The UbixOS Project.
 * All rights reserved.
 *
 * AArch64 exception handling (QEMU `virt` bring-up, Phase 12).
 *
 * vectors.S funnels every EL1 trap here as aarch64_exception(kind, frame).
 * Synchronous faults and unexpected vectors dump ESR/ELR/FAR and park the CPU
 * (so a fault is visible instead of a silent hang).  IRQs are routed to the GIC
 * dispatcher (Phase 12b); until that lands an IRQ is reported and parked.
 */

#include "bringup.h"
#include <aarch64/pcpu.h>          /* curcpu() — preempt only on the BSP under SMP */
#include <ubixos/sched.h>          /* _current — identify the faulting task in dumps */
#include <ubixos/sched_internal.h> /* CONFIG_SCHED_PERCPU — secondary EL0 preemption gate */
#include <ubixos/endtask.h>        /* endTask — terminate a faulting user process */
#include <ubixos/syscalls.h>       /* errno_to_user — W-009 errno bridge at syscall exit */
#include <ubixos/signal.h>         /* signal_check / sys_sigreturn + AARCH64_SIGTRAMP_RETADDR */
#include <sys/trap.h>              /* struct trapframe (aarch64 layout) */
#include <sys/sysproto_posix.h>    /* struct sys_sigreturn_args */
#include <ubixos/callout.h>        /* callout_run_expired — wake timed sleepers from the timer IRQ */
#include <ubixos/spinlock.h>       /* spinTryLock — re-entrancy-safe sched-lock grab in the ISR */
#include <ubixos/vitals.h>         /* systemVitals->sysTicks — current callout deadline clock */
#include <vmm/vm_map.h>            /* vmm_demand_fault — lazy PT_LOAD / mmap page faulting */

enum
{
	EXC_INVALID = 0,
	EXC_SYNC = 1,
	EXC_IRQ = 2,
	EXC_EL0_SYNC = 3,
};

#define ESR_EC_SVC64 0x15    /* ESR_EL1 EC for an AArch64 SVC instruction */
#define ESR_EC_IABT_LOW 0x20 /* instruction abort taken from a lower EL (EL0) */
#define ESR_EC_DABT_LOW 0x24 /* data abort taken from a lower EL (EL0) */
#define SPSR_M_MASK 0x0full  /* PSTATE mode bits; 0b0000 == EL0t (was at EL0) */

/**
 * Read a system register by name into a u_int64_t.
 */
#define READ_SYSREG(reg)                                                                                               \
	({                                                                                                             \
		u_int64_t _v;                                                                                          \
		__asm__ volatile("mrs %0, " #reg : "=r"(_v));                                                          \
		_v;                                                                                                    \
	})

/**
 * Install the EL1 vector table base (VBAR_EL1) and synchronize.
 */
void aarch64_vbar_init(void)
{
	u_int64_t base = (u_int64_t)(uintptr_t)vectors_el1;
	__asm__ volatile("msr vbar_el1, %0; isb" : : "r"(base));
}

/**
 * Run the work owed on a syscall's way back to EL0: a deferred reschedule, then
 * signal delivery.
 *
 * A timer tick or reschedule IPI that arrived while this CPU was in EL1 set
 * resched_pending instead of switching (the kernel is not preemptible).  A
 * syscall return is a safe switch point, the same as a voluntary sched_yield():
 * sched() charges the deferred tick to the time slice and lets a higher-priority
 * ready task run.  Signals are checked after, against whatever task resumes here.
 *
 * @param tf  the syscall's trapframe (already recorded in _current->td.frame).
 */
static void aarch64_svc_return(struct trapframe *tf)
{
	if (_current == 0)
		return;
	if (curcpu()->resched_pending)
	{
		curcpu()->resched_pending = 0;
		sched();
	}
	signal_check(tf); /* may rewrite tf to enter a handler */
}

/**
 * C exception dispatcher called from every vector stub.  @kind is one of the
 * EXC_* values; @frame points at the saved GPRs (unused for now).
 */
void aarch64_exception(u_int64_t kind, void *frame)
{
	(void)frame;

	/* IRQs: hand off to the GIC dispatcher and resume (ERET in the stub).  If we
	 * preempted EL0 (timer tick), deliver any pending signal on the way out so a
	 * Ctrl-C reaches a CPU-bound foreground program, not just one blocked in a
	 * syscall. */
	if (kind == EXC_IRQ)
	{
		struct trapframe *tf = (struct trapframe *)frame;
		int ticked;

		/* spinLock must not yield from here: a switch before the EOI leaves the
		 * interrupt active on this CPU's GIC (see spinLock in ksupport.c). */
		curcpu()->irq_depth++;
		ticked = aarch64_irq_dispatch();
		curcpu()->irq_depth--;
		int from_el0 = (tf->tf_spsr & SPSR_M_MASK) == 0;

		/* Non-preemptible kernel: only a timer tick that interrupted EL0 (user
		 * mode) triggers a reschedule.  An EL1 (kernel) context — e.g. a driver
		 * busy-polling a virtio ring during boot — must run to its next voluntary
		 * sched_yield()/block instead of being preempted mid-spin: the aarch64
		 * resume of a preempted EL1 spin is what wedges the desktop launch.
		 * Kernel threads already cooperate (RX poll yields, tcpip blocks).
		 *
		 * SMP: with per-CPU run queues (CONFIG_SCHED_PERCPU) every core time-slices its
		 * own EL0 task.  This is safe because a secondary preempts its OWN _current into
		 * its OWN queue — no other CPU dispatches it, so the double-dispatch / torn
		 * context-save corruption that forced BSP-only preemption on the single global
		 * queue (proven on x86_64) cannot occur.  Under the legacy global queue
		 * (flag 0) preemption stays BSP-only and the secondaries are cooperative. */
#if CONFIG_SCHED_PERCPU
		if (ticked && from_el0 && _current != 0)
#else
		if (ticked && from_el0 && _current != 0 && curcpu()->cpuid == 0)
#endif
		{
			_current->td.frame = tf;
			curcpu()->resched_pending = 0; /* this tick is the reschedule */
			signal_check(tf);              /* deliver Ctrl-C etc. to a CPU-bound foreground task */
			sched();                       /* preempt the user task — sched() also fires expired callouts */
		}
		else if (ticked)
		{
			/* A tick or reschedule IPI that landed in EL1 cannot switch here (the
			 * kernel is not preemptible yet), but it must not be lost either: it
			 * used to be dropped, so a task living in syscalls was never charged
			 * its time slice and a just-woken higher-priority task waited until
			 * the busy task happened to take a tick in EL0.  Defer it: the next
			 * return to EL0 from a syscall runs it (aarch64_svc_return). */
			curcpu()->resched_pending = 1;
		}
		if (ticked && !from_el0 && curcpu()->cpuid == 0)
		{
			/* Timer interrupted an EL1 (kernel) context — a non-preemptible point, so
			 * we must NOT context-switch here (resuming a preempted EL1 spin corrupts
			 * the desktop launch; see the preempt gate above).  But we MUST still
			 * advance time-based wakeups: otherwise a process that spends a long time
			 * in EL1 — e.g. dropbear busy-polling in sys_select's sched_yield loop —
			 * starves the virtio-net RX poll thread (its sched_wait_event_timeout
			 * callout never fires) and lwIP's protocol timers, so inbound packets pile
			 * up unread (SSH input freezes; pings/connections drop intermittently).
			 * Running the expired callouts only marks those sleepers READY; they run on
			 * the next voluntary sched_yield(), so there is no unsafe switch here.
			 * BSP-only (callouts are a global list) + trylock so we silently skip the
			 * tick if the interrupted context already holds the scheduler lock. */
			if (!spinTryLock(&schedulerSpinLock))
			{
				callout_run_expired(systemVitals->sysTicks);
				spinUnlock(&schedulerSpinLock);
			}
		}
		return;
	}

	/* Synchronous exception from EL0 — normally an SVC, or a returning signal
	 * handler faulting on the magic trampoline address. */
	if (kind == EXC_EL0_SYNC)
	{
		u_int64_t esr = READ_SYSREG(esr_el1);
		u_int64_t ec = (esr >> 26) & 0x3f;
		struct trapframe *tf = (struct trapframe *)frame;
		u_int64_t *gpr = (u_int64_t *)frame; /* saved x0..x30 (KERNEL_ENTRY layout) */

		if (_current != 0)
			_current->td.frame = tf;

		if (ec == ESR_EC_SVC64)
		{
			/* x8 = syscall number; x0..x5 (gpr[0..5]) are the arguments.  The
			 * return value lands in x0 via KERNEL_EXIT (exit never returns). */
			gpr[0] = (u_int64_t)errno_to_user((register_t)aarch64_syscall(gpr[8], gpr));
			aarch64_svc_return(tf);
			return; /* ERET back to EL0 */
		}

		/* A returning signal handler `ret`s to AARCH64_SIGTRAMP_RETADDR; the
		 * instruction fetch faults here.  The user SP is back at the sigframe, so
		 * scp == sp_el0 — restore the interrupted context and resume it. */
		if (ec == ESR_EC_IABT_LOW && tf->tf_elr == AARCH64_SIGTRAMP_RETADDR && _current != 0)
		{
			struct sys_sigreturn_args a = {.scp = (struct ubx_sigcontext *)(uintptr_t)tf->tf_sp};
			sys_sigreturn(&_current->td, &a);
			signal_check(tf); /* deliver another queued signal, if any */
			return;
		}

		/* A write that took a data-abort *permission* fault may be a copy-on-write
		 * page shared by fork — give this writer a private copy and resume, rather
		 * than killing it.  ISS: DFSC[5:0] == 0b0011LL is a permission fault (levels
		 * 1-3); WnR (bit 6) set means the access was a write. */
		if (ec == ESR_EC_DABT_LOW && _current != 0 && _current->md.md_ttbr0 != 0)
		{
			u_int64_t iss = esr & 0x1FFFFFFUL;
			u_int64_t dfsc = iss & 0x3FUL;
			int is_write = (iss >> 6) & 0x1;

			if (is_write && (dfsc == 0x0D || dfsc == 0x0E || dfsc == 0x0F))
			{
				u_int64_t far = READ_SYSREG(far_el1);
				if (pmap_cow_fault((u_int64_t *)(uintptr_t)_current->md.md_ttbr0, far, _current->id) ==
				    0)
					return; /* ERET and retry the write on the private copy */
			}
		}

		/* A not-present (translation) fault on an address a VMA covers is a demand
		 * fault — materialise that one page lazily and retry, instead of killing the
		 * process.  Covers a data access (DABT) and an instruction fetch into a
		 * not-yet-faulted code page (IABT — how a demand-paged text segment first
		 * runs).  FSC 0b0001LL (0x04-0x07) is a translation fault at levels 0-3. */
		if ((ec == ESR_EC_DABT_LOW || ec == ESR_EC_IABT_LOW) && _current != 0 && _current->md.md_ttbr0 != 0)
		{
			u_int64_t fsc = esr & 0x3FUL; /* DFSC / IFSC */

			if (fsc >= 0x04 && fsc <= 0x07)
			{
				u_int64_t far = READ_SYSREG(far_el1);
				if (vmm_demand_fault((u_int64_t *)(uintptr_t)_current->md.md_ttbr0, (uintptr_t)far) ==
				    0)
					return; /* ERET and retry on the freshly-mapped page */
			}
		}

		/* An instruction/data abort from EL0 is a fault in the process's own
		 * code (a bad pointer, stack overflow, …).  Deliver SIGSEGV with proper
		 * Unix semantics: a process with a handler catches it; otherwise SIG_DFL
		 * terminates just that process.  Either way the OS keeps running and we
		 * never ERET back to the faulting instruction (signal_check rewrites tf
		 * to the handler, or endTasks + sched_yields away). */
		if ((ec == ESR_EC_DABT_LOW || ec == ESR_EC_IABT_LOW) && _current != 0)
		{
			u_int64_t far = READ_SYSREG(far_el1);
			kprintf("EL0 fault: pid=%d (%s) SIGSEGV at 0x%lx pc=0x%lx (esr=0x%lx)\n",
			        _current->id,
			        _current->name,
			        far,
			        tf->tf_elr,
			        esr);
			signal_fault_deliver(tf, SIGSEGV, (void *)(uintptr_t)far, SEGV_MAPERR);
			return; /* ERET into the handler (otherwise the process was ended) */
		}

		/* Any other EL0 sync cause (undef, …) falls through to the dump. */
	}

	u_int64_t esr = READ_SYSREG(esr_el1);
	u_int64_t elr = READ_SYSREG(elr_el1);
	u_int64_t far = READ_SYSREG(far_el1);

	/* The kernel's side of copy-on-write.  PAN is off, so a syscall touches the
	 * current process's user buffers through their user VA at EL1; writing a page
	 * that fork left read-only+COW takes a same-EL data abort (EC 0x25) here.
	 * Resolve it exactly like an EL0 write — copy the page and retry — instead of
	 * mistaking the kernel's legitimate write for a fatal kernel bug. */
	if (kind == EXC_SYNC && _current != 0 && _current->md.md_ttbr0 != 0)
	{
		u_int64_t ec = (esr >> 26) & 0x3f;
		u_int64_t iss = esr & 0x1FFFFFFUL;
		u_int64_t dfsc = iss & 0x3FUL;
		int is_write = (iss >> 6) & 0x1;

		if (ec == 0x25 && is_write && (dfsc == 0x0D || dfsc == 0x0E || dfsc == 0x0F))
		{
			if (pmap_cow_fault((u_int64_t *)(uintptr_t)_current->md.md_ttbr0, far, _current->id) == 0)
				return; /* ERET and retry the kernel store on the private copy */
		}

		/* The kernel touching a not-yet-faulted user page on the process's behalf
		 * mid-syscall (e.g. copying argv/buffers that live in a demand-paged VMA)
		 * takes a same-EL translation fault (EC 0x25, FSC 0x04-0x07).  Resolve it
		 * the same way an EL0 access would, then retry the kernel access. */
		if (ec == 0x25 && (dfsc >= 0x04 && dfsc <= 0x07))
		{
			if (vmm_demand_fault((u_int64_t *)(uintptr_t)_current->md.md_ttbr0, (uintptr_t)far) == 0)
				return; /* ERET and retry the kernel access on the mapped page */
		}
	}

	if (kind == EXC_SYNC)
		kprintf("\n*** aarch64 synchronous exception ***\n");
	else
		kprintf("\n*** aarch64 unexpected/invalid vector ***\n");

	kprintf("  ESR_EL1=0x%lx  EC=0x%lx  ELR_EL1=0x%lx  FAR_EL1=0x%lx\n", esr, (esr >> 26) & 0x3f, elr, far);
	if (_current != 0)
		kprintf("  task: pid=%d name=%s state=%d md_entry=0x%lx md_usp=0x%lx md_ttbr0=0x%lx\n",
		        _current->id,
		        _current->name,
		        _current->state,
		        _current->md.md_entry,
		        _current->md.md_usp,
		        _current->md.md_ttbr0);
	if (frame != 0)
	{
		u_int64_t *g = (u_int64_t *)frame;
		kprintf("  frame: x30(lr)=0x%lx elr=0x%lx spsr=0x%lx sp_el0=0x%lx\n", g[30], g[32], g[33], g[34]);
	}

	/*
	 * Containment: if a *user* task faulted — at EL0 (a bad access in its own
	 * code) or in the kernel mid-syscall (a bad user pointer the kernel
	 * dereferenced on its behalf) — terminate just that process and reschedule,
	 * so a buggy application can't take down the whole OS.  Mirrors do_exit
	 * (endTask + sched_yield, which never returns here).
	 *
	 * A fault with no current user task (md_usp == 0: a kernel thread / early
	 * boot) is a genuine kernel bug with no safe recovery — keep failing fast by
	 * parking the CPU after the dump.  Only instruction/data aborts are treated
	 * as recoverable; other synchronous causes (e.g. a kernel BRK) still park.
	 */
	{
		u_int64_t ec = (esr >> 26) & 0x3f;
		int is_abort = (ec == 0x20 || ec == 0x21 || /* instruction abort (lower / same EL) */
		                ec == 0x24 || ec == 0x25);  /* data abort (lower / same EL) */

		if (is_abort && _current != 0 && _current->md.md_usp != 0)
		{
			kprintf("  -> terminating offending user task pid=%d (%s); OS continues\n",
			        _current->id,
			        _current->name);
			_current->exit_signal = 11; /* SIGSEGV for wait4 (W_SIGNALED) */
			endTask(_current->id);
			/* Loop: one sched_yield() can bail under SMP lock contention and
			 * return — ERETing the dead task back to EL0 on torn-down tables
			 * (see do_exit).  Retry until the switch takes. */
			for (;;)
				sched_yield();
		}
	}

	for (;;)
		__asm__ volatile("wfi");
}
