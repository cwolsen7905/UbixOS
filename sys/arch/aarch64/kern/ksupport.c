/*-
 * Copyright (c) 2002-2026 The UbixOS Project.
 * All rights reserved.
 *
 * AArch64 bring-up kernel-support stubs.
 *
 * Minimal stand-ins for the generic kernel facilities the scheduler core
 * depends on, so sched_core/sched_dispatch can LINK and run on aarch64 before
 * the real subsystems are ported.  Each is intentionally simple and clearly
 * temporary:
 *   - kmalloc/kfree   bump allocator over a static arena (no real free yet)
 *   - kpanic          print + halt
 *   - spinLock*       single-CPU no-ops (no other CPU to contend with)
 *   - systemVitals    a static vitals node (sysTicks driven by timer.c)
 *   - callout_*        no-ops (timed sleeps not wired yet)
 *   - krandom_stir     no-op (CSPRNG not ported)
 *   - sys_shutdown     halt
 *   - endTask          mark ZOMBIE (full reaping path not ported)
 *   - reboot_at_tick   inactive
 *
 * These are replaced one by one as kmalloc/vmm, the CSPRNG, callouts and
 * endtask are ported to aarch64.
 */

#include "bringup.h"
#include <sys/types.h>
#include <ubixos/sched.h>
#include <aarch64/pcpu.h> /* curcpu()->irq_depth — no yield inside an interrupt handler */
#include <ubixos/spinlock.h>
#include <ubixos/vitals.h>
#include <ubixos/callout.h>
#include <sys/shutdown.h>
#include <vmm/vmm_shmap.h>      /* vmm_shmap_exit */
#include <mpi/mpi.h>            /* mpi_destroyProcessMboxes — free a task's mailboxes on exit */
#include <sys/descrip.h>        /* g_device_find — bus-device lookup hook (ubx_device_find shim) */
#include <sys/bus.h>            /* struct ubx_device */
#include <sys/sysproto_posix.h> /* sys_close — close the task's fds on exit (pipe-EOF) */

/* systemVitals is now the real generic vitals node (sys/kern/vitals.c),
 * allocated by vitals_init() during kmain bring-up. */

/* ---- deferred reboot (inactive on aarch64 bring-up) --------------------- */

volatile u_int32_t reboot_at_tick = 0;

/* kmalloc/kfree are now the real generic allocator (sys/lib/kmalloc.c), backed
 * by vmm_get_free_malloc_page (vmm_machdep.c) over identity-mapped RAM. */

/* ---- panic -------------------------------------------------------------- */

/**
 * Print a message and halt the CPU.  Never returns.
 */
void kpanic(const char *fmt, ...)
{
	char buf[512];
	va_list ap;

	uart_puts("\nKERNEL PANIC: ");
	va_start(ap, fmt);
	kvprintf(fmt, NULL, buf, 10, ap, sizeof(buf) - 1);
	va_end(ap);
	buf[sizeof(buf) - 1] = '\0';
	uart_puts(buf);
	for (;;)
		__asm__ volatile("wfi");
}

/* ---- spinlocks (single-CPU) -------------------------------------------- */

/**
 * Initialise a spinlock.
 */
void spinLockInit(spinLock_t lock)
{
	if (lock != 0)
		lock->locked = 0;
}

/*
 * Real atomic spinlock (smp-plan M3/M4).  Until APs were brought up these were
 * uniprocessor stubs (just set lock->locked); with a second core actually
 * running, the kernel heap (kmalloc) and every other spinLock-guarded structure
 * race and corrupt.  Mirror i386's yielding-mutex contract: atomic acquire via
 * LL/SC (ldaxr/stxr), yield the CPU while contended (so the holder runs), and a
 * store-release unlock.
 */

/**
 * Report whether this CPU is inside an interrupt handler (before its EOI).
 *
 * Not the same as PSTATE.I: syscalls also run with IRQs masked, and they may
 * contend for mutex-style locks held across a sleep (vfs_io_lock).  Before the
 * per-CPU block is installed (TPIDR_EL1 == 0) there are no interrupts yet.
 */
static int in_interrupt(void)
{
	u_int64_t base;

	__asm__ __volatile__("mrs %0, tpidr_el1" : "=r"(base));
	return (base != 0 && curcpu()->irq_depth > 0);
}

/**
 * Acquire a spinlock (atomic test-and-set; yields while contended).
 *
 * Inside an interrupt handler it spins instead of yielding.  A yield there
 * switches tasks before the handler's EOI (the PL011 receive IRQ wakes
 * the console reader through sched_wakeup_chan, which takes schedulerSpinLock):
 * the interrupt stays active on this CPU's GIC, masking its timer tick and the
 * reschedule IPI, and if the interrupted task was going to sleep the CPU goes
 * deaf for good (idle in wfi with ready work queued).  The locks handlers take
 * (schedulerSpinLock via sched_wakeup_chan) are held briefly, never across a
 * sleep, and with IRQs masked, so the holder is on another CPU and the spin
 * ends.
 */
void spinLock(spinLock_t lock)
{
	if (lock == 0)
		return;
	for (;;)
	{
		u_int32_t cur, res;
		__asm__ __volatile__("1: ldaxr   %w0, [%2]      \n"
		                     "   cbnz    %w0, 2f        \n" /* held -> bail, don't store */
		                     "   stxr    %w1, %w3, [%2] \n" /* try claim (store 1) */
		                     "   cbnz    %w1, 1b        \n" /* lost exclusive -> retry */
		                     "2:                        \n"
		                     : "=&r"(cur), "=&r"(res)
		                     : "r"(&lock->locked), "r"(1u)
		                     : "memory");
		if (cur == 0)
			return; /* was free and we claimed it */
		if (in_interrupt())
		{
			while (lock->locked != 0)
				__asm__ __volatile__("yield");
		}
		else
		{
			while (lock->locked != 0)
				sched_yield(); /* mutex-style: let the holder run */
		}
	}
}

/**
 * Release a spinlock (store-release, pairs with the ldaxr acquire).
 */
void spinUnlock(spinLock_t lock)
{
	if (lock != 0)
		__asm__ __volatile__("stlr wzr, [%0]" : : "r"(&lock->locked) : "memory");
}

/**
 * Try to acquire a spinlock without waiting.
 *
 * @return 0 if acquired, non-zero if already held.
 */
int spinTryLock(spinLock_t lock)
{
	u_int32_t cur, res = 1;

	if (lock == 0)
		return 0;
	__asm__ __volatile__("   ldaxr   %w0, [%2]      \n"
	                     "   cbnz    %w0, 1f        \n" /* held -> fail */
	                     "   stxr    %w1, %w3, [%2] \n" /* try claim */
	                     "1:                        \n"
	                     : "=&r"(cur), "+&r"(res)
	                     : "r"(&lock->locked), "r"(1u)
	                     : "memory");
	return (cur == 0 && res == 0) ? 0 : 1; /* acquired only if free AND store won */
}

/* callouts are now the real generic subsystem (sys/kern/callout.c). */

/* ---- misc stubs --------------------------------------------------------- */

/* krandom_stir is now the real CSPRNG (sys/kern/random.c). */

/**
 * Shut down / reboot the machine — bring-up: just halt.
 */
int sys_shutdown(shutdownCMD_t cmd)
{
	(void)cmd;
	kprintf("sys_shutdown: halting.\n");
	for (;;)
		__asm__ volatile("wfi");
	return 0;
}

/**
 * Bus-device lookup shim: the generic newbus registry (sys/sys/bus.c) is not
 * linked on aarch64 — block devices register through the g_device_find hook
 * instead (virtio-blk installs it).  devfs and other generic code call
 * ubx_device_find() directly, so provide it here by delegating to that hook.
 *
 * @return the matching device, or NULL (the hook is unset, or no match).
 */
struct ubx_device *ubx_device_find(int major, int minor)
{
	if (g_device_find == 0)
		return (0);
	return (struct ubx_device *)g_device_find(major, minor);
}

/**
 * assert() failure handler — print the location and panic.
 */
void __assert(const char *func, const char *file, int line, const char *expr)
{
	kpanic("assert failed: %s (%s:%d in %s)\n", expr, file, line, func != 0 ? func : "?");
}

/**
 * Terminate a task — bring-up: mark it ZOMBIE (the generic reap path then
 * transitions it to DEAD).  The full address-space teardown is not ported.
 */
void endTask(pidType pid)
{
	(void)pid;
	if (_current != 0)
	{
		/* CLONE_CHILD_CLEARTID: zero the user word and futex-wake its waiter
		 * (musl's pthread_join, and the thread-list lock held across a thread's
		 * exit), while the — possibly shared — address space is still mapped.
		 * aarch64 never did this; it went unnoticed while exiting threads
		 * crashed in __unmapself first, then ld.lld's main thread waited
		 * forever for a worker that had exited.  Same as sys/kern/endtask.c. */
		itimer_task_exit(_current); /* no SIGALRM callout on a dead task */
		if (_current->clear_tid != NULL)
		{
			*_current->clear_tid = 0;
			sched_wakeup_chan(_current->clear_tid);
			_current->clear_tid = NULL;
		}

		/* Drop this thread's reference on the fd table; the last thread of the
		 * process closes the fds (fd_table_exit, shared with the x86_64 endTask).
		 *
		 * FILES: shared with fork children through the descriptor's dup count
		 * (fork_copy_fdtable), so only the last user really closes.
		 *
		 * PIPES: a parent blocked reading this task's pipe write-end sees EOF when
		 * the writer exits (the bmake Cmd_Exec case: fork + read child output —
		 * without this it hangs forever).
		 *
		 * SOCKETS: a process that exits (or is killed — e.g. a ^C'd ping) with an
		 * open socket must release its lwIP netconn, or the RAW/TCP/UDP PCB, its
		 * queued netbufs, and the TCPIP_MSG_INPKT buffers behind them leak, and
		 * the network eventually drops every inbound packet.  socket_fo_close is
		 * refcount-safe (g_socket_refcount): it only tears down the lwIP socket on
		 * the LAST alias, so a fork-shared socket the other process still holds
		 * survives.
		 *
		 * TTY: only the per-process fd slot is freed; the shared device is never
		 * closed (closing a job-control child's inherited pty fd once corrupted
		 * the device and panicked the kernel).
		 *
		 * Threads (rfork(RFMEM)) share the table, so an earlier thread exiting
		 * leaves the fds open for its still-running siblings. */
		fd_table_exit(&_current->td);

		if (sched_tgid_others_alive(_current->tgid, _current->id) == 0)
		{

			/* Release the user address space.  The bring-up teardown used to be a
			 * no-op, so every exited process leaked its entire working set: a long run
			 * of short-lived processes (an on-device kernel build forks ~120 clang
			 * invocations, each ~60 MB) exhausted RAM and OOM-panicked the kernel.
			 *
			 * Free the demand-fault VMA tree (+ its backing file fds) like execve does,
			 * then the pages + page tables.  pmap_free_user_space must run with this L1
			 * no longer the active TTBR0, so switch to the kernel L1 first — the task is
			 * exiting and will not re-enter EL0, and the next dispatch installs the
			 * successor's TTBR0.  Same last-thread-of-group guard as the fd close above:
			 * an rfork(RFMEM) sibling still sharing the AS must keep it mapped. */
			{
				u_int64_t *l1 = (u_int64_t *)(uintptr_t)_current->md.md_ttbr0;

				if (l1 != 0 && l1 != aarch64_kernel_l1())
				{
					vmm_shmap_exit(_current->id); /* flush MAP_SHARED writes before the AS goes */
					vm_map_free(&_current->vm_map);
					pmap_switch(aarch64_kernel_l1());
					pmap_free_user_space(l1);
					_current->md.md_ttbr0 = 0; /* freed — never reuse or double-free */
				}
			}
		}

		/* Free the task's MPI mailboxes so their names/pids do not leak — a leaked
		 * mailbox blocks a relaunched owner (e.g. a respawned authd/login) from
		 * recreating it. */
		mpi_destroyProcessMboxes(_current->id);
		sched_reparent_children(_current); /* orphans -> init */
		/* ZOMBIE through the shared helper, as sys/kern/endtask.c does: under the
		 * scheduler lock it takes the task off any run queue (a stale entry was
		 * how an exited thread kept being re-dispatched) and disarms a pending
		 * timed-sleep callout. */
		sched_zombie(_current);
	}
}
