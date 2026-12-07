/*-
 * Copyright (c) 2002-2026 The UbixOS Project.
 * All rights reserved.
 *
 * This was developed by Christopher W. Olsen for the UbixOS Project.
 *
 * Redistribution and use in source and binary forms, with or without modification, are permitted
 * provided that the following conditions are met:
 *
 * 1) Redistributions of source code must retain the above copyright notice, this list of
 *    conditions, the following disclaimer and the list of authors.
 * 2) Redistributions in binary form must reproduce the above copyright notice, this list of
 *    conditions, the following disclaimer and the list of authors in the documentation and/or
 *    other materials provided with the distribution.
 * 3) Neither the name of the UbixOS Project nor the names of its contributors may be used to
 *    endorse or promote products derived from this software without specific prior written
 *    permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE AUTHOR AND CONTRIBUTORS "AS IS" AND ANY EXPRESS OR IMPLIED
 * WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS
 * FOR A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT OWNER OR CONTRIBUTORS
 * BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES
 * (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA,
 * OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
 * CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT
 * OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */

#include <sys/signal.h>
#include <sys/sysproto_posix.h>
#include <sys/thread.h>
#include <sys/trap.h>
#include <sys/errno.h>
#include <ubixos/signal.h>
#include <ubixos/sched.h>
#include <ubixos/sched_internal.h>
#include <ubixos/endtask.h>
#include <ubixos/tty.h>
#include <ubixos/uaccess.h>
#include <machine/signal.h>
#include <lib/kprintf.h>
#include <string.h>
#include <assert.h>

/*
 * The userland ABI for sigaction/sigprocmask is musl's (Linux-style): every
 * program is built against musl, which issues rt_sigaction/rt_sigprocmask
 * (UbixOS slots 416/340) with its own kernel structure and flag values.  The
 * kernel keeps FreeBSD-style state internally; these helpers translate at the
 * boundary.  Getting this wrong corrupted user memory — the kernel used to copy
 * its 16-byte sigset_t into musl's 8-byte buffers (clobbering the caller's
 * stack) — and misread flags (musl SA_SIGINFO == kernel SA_RESETHAND).
 */
struct musl_ksigaction
{
	void *handler;
	unsigned long flags;
	void *restorer;
	u_int32_t mask[2]; /* musl _NSIG/8 == 8 bytes: signals 1..64 */
};

/* musl (Linux) sa_flags values, identical on i386 and aarch64. */
#define MUSL_SA_NOCLDSTOP 0x00000001UL
#define MUSL_SA_NOCLDWAIT 0x00000002UL
#define MUSL_SA_SIGINFO 0x00000004UL
#define MUSL_SA_ONSTACK 0x08000000UL
#define MUSL_SA_RESTART 0x10000000UL
#define MUSL_SA_NODEFER 0x40000000UL
#define MUSL_SA_RESETHAND 0x80000000UL

/* Bytes of a user sigset musl passes (its _NSIG/8). */
#define MUSL_SIGSET_BYTES 8

/* musl's (Linux) stack_t for sigaltstack, identical on aarch64 and x86_64, and
 * its ss_flags values.  The kernel keeps struct ubx_sigaltstack (FreeBSD order
 * and values) in the thread.  Fixed-width members: musl is LP64. */
struct musl_stack
{
	u_int64_t ss_sp;
	int ss_flags;
	u_int64_t ss_size; /* fixed width: the kernel's size_t is a 32-bit int */
};
_Static_assert(sizeof(struct musl_stack) == 24, "musl LP64 stack_t is 24 bytes");

#define MUSL_SS_ONSTACK 1
#define MUSL_SS_DISABLE 2

/* -----------------------------------------------------------------------
 * Signals with SIG_DFL action = terminate the process.
 * Bit N-1 represents signal N (same encoding as sig_pending).
 * --------------------------------------------------------------------- */
#define SIGTERM_MASK                                                                                                   \
	((1u << 0) |  /* SIGHUP  1  */                                                                                 \
	 (1u << 1) |  /* SIGINT  2  */                                                                                 \
	 (1u << 2) |  /* SIGQUIT 3  */                                                                                 \
	 (1u << 3) |  /* SIGILL  4  */                                                                                 \
	 (1u << 4) |  /* SIGTRAP 5  */                                                                                 \
	 (1u << 5) |  /* SIGABRT 6  */                                                                                 \
	 (1u << 6) |  /* SIGBUS  7  */                                                                                 \
	 (1u << 7) |  /* SIGFPE  8  */                                                                                 \
	 (1u << 8) |  /* SIGKILL 9  */                                                                                 \
	 (1u << 10) | /* SIGSEGV 11 */                                                                                 \
	 (1u << 12) | /* SIGPIPE 13 */                                                                                 \
	 (1u << 14))  /* SIGTERM 15 */

/* Signals whose SIG_DFL action is to stop the process.
 * SIGTTIN/SIGTTOU are intentionally excluded: they are already handled
 * as EINTR in the TTY read/write paths.  Adding them here would stop
 * boot-time daemons permanently when no job-control shell exists to
 * send SIGCONT.  Re-add once a full job-control shell is wired up. */
#define SIGSTOP_MASK                                                                                                   \
	((1u << (SIGTSTP - 1)) | /* 20 - Ctrl+Z */                                                                     \
	 (1u << (SIGSTOP - 1)))  /* 19 - unconditional stop */

/**
 * signal_interrupts_wait - does a pending, unblocked signal end a blocking wait?
 *
 * Only a signal that will actually do something: one with a user handler, or
 * whose default action terminates or stops the process.  A default-ignored
 * signal (SIGCHLD, SIGWINCH, SIGURG) or an explicitly ignored one must not:
 * every child exit posts SIGCHLD to the parent, so waitpid() returned EINTR
 * instead of reaping the very child it was waiting for.
 */
int signal_interrupts_wait(struct thread *td)
{
	u_int32_t pend = td->sig_pending & ~td->sigmask.__bits[0];
	int sig;

	for (sig = 1; pend != 0 && sig <= 31; sig++)
	{
		u_int32_t bit = 1u << (sig - 1);
		void (*h)(int);

		if (!(pend & bit))
			continue;
		pend &= ~bit;
		h = td->sigact[sig].sa_handler;
		if (h == SIG_IGN)
			continue;
		if (h != SIG_DFL)
			return (1);
		if (bit & (SIGTERM_MASK | SIGSTOP_MASK))
			return (1);
	}
	return (0);
}

/* Pending stop signals cleared by SIGCONT. */
#define SIGPENDSTOP_MASK ((1u << (SIGTSTP - 1)) | (1u << (SIGSTOP - 1)) | (1u << (SIGTTIN - 1)) | (1u << (SIGTTOU - 1)))

/*
 * Per-delivery signal tracing.  signal_check() runs on every syscall/exception
 * return, so its trace fires on every SIGCHLD/etc. and floods serial.log.  Off
 * by default; set g_debug_signals = 1 to re-enable while debugging signals.  The
 * SIG_DFL-terminate line is always logged (rare and useful).
 */
int g_debug_signals = 0x0;

/**
 * Does @td have a pending, unblocked signal whose default action terminates the
 * process (SIGINT/SIGKILL/SIGTERM/…)?  Used by in-kernel blocking waits (e.g. a
 * socket recv) to decide whether to abort and unwind to userspace, where the
 * signal is actually delivered — otherwise a process blocked in the kernel with
 * a dead peer (a hung ping) can never be Ctrl-C'd or killed.  SIGKILL/SIGSTOP
 * are always effective (they ignore the mask).
 *
 * @return non-zero if such a signal is pending.
 */
int signal_fatal_pending(struct thread *td)
{
	u_int32_t always = (1u << (SIGKILL - 1)) | (1u << (SIGSTOP - 1));
	u_int32_t deliverable = td->sig_pending & (~td->sigmask.__bits[0] | always);

	return (deliverable & SIGTERM_MASK) != 0;
}

/**
 * signal_post - enqueue a kernel signal for a task
 * @pid: target task ID
 * @sig: signal number to deliver (1-31)
 *
 * This helper posts a signal to the task identified by @pid. It only
 * updates `sig_pending`, `sig_code`, and control bits, so it is safe
 * to call from interrupt context without taking locks or invoking the
 * scheduler.
 */
void signal_post(int pid, int sig)
{
	kTask_t *t;

	if (sig < 1 || sig > 31)
		return;

	t = schedFindTask((u_int32_t)pid);
	if (t == NULL)
		return;

	if (sig == SIGCONT)
	{
		t->td.sig_pending &= ~SIGPENDSTOP_MASK;
		if (t->state == STOPPED)
		{
			t->t_stopped_sig = 0;
			sched_ready(t);
		}
	}
	t->td.sig_code[sig - 1] = SI_KERNEL;
	t->td.sig_pending |= (1u << (sig - 1));
}

/**
 * signal_post_kill - enqueue a user-generated signal for a task
 * @sender_pid: sending process ID
 * @target_pid: receiving process ID
 * @sig: signal number to deliver (1-31)
 *
 * Posts a signal to @target_pid and marks the source as a user signal
 * with `SI_USER`. Used by `sys_kill` and `sys_tkill` to preserve the
 * sending PID in `sig_extra[].si_pid`.
 */
void signal_post_kill(int sender_pid, int target_pid, int sig)
{
	kTask_t *t;

	if (sig < 1 || sig > 31)
		return;

	t = schedFindTask((u_int32_t)target_pid);
	if (t == NULL)
		return;

	t->td.sig_code[sig - 1] = SI_USER;
	t->td.sig_extra[sig - 1].si_pid = sender_pid;
	t->td.sig_pending |= (1u << (sig - 1));
}

/**
 * signal_post_fault - record a synchronous fault signal for the current task
 * @sig: fault signal number (SIGSEGV or SIGBUS)
 * @fault_addr: address that caused the fault
 * @fault_code: architecture-specific fault code to store in `si_code`
 *
 * Marks the current task as having a pending synchronous fault signal.
 * This is used for page faults and other CPU traps that should be raised
 * as a process signal. The caller must release any held locks before
 * calling `signal_check()` so signal delivery can proceed safely.
 */
void signal_post_fault(int sig, void *fault_addr, int fault_code)
{
	struct thread *td;

	if (_current == NULL || sig < 1 || sig > 31)
		return;

	td = &_current->td;
	td->sig_code[sig - 1] = (u_int8_t)fault_code;
	td->sig_extra[sig - 1].si_addr = fault_addr;
	td->sig_pending |= (1u << (sig - 1));
}

/**
 * signal_post_tty - deliver a terminal-generated signal to the fg process group
 * @term: terminal state structure
 * @sig: signal number to deliver
 *
 * Sends `sig` to every task in the terminal's foreground process group.
 * If no foreground process group exists, it falls back to the most recently
 * created live task attached to the terminal.
 */
void signal_post_tty(tty_term *term, int sig)
{
	kTask_t *t, *target = NULL;
	int sent = 0;

	if (sig < 1 || sig > 31 || term == NULL)
		return;

	/* Primary: signal every task in the foreground process group. */
	if (term->t_pgrp != 0)
	{
		for (t = taskList; t != NULL; t = t->next)
		{
			if (t->state == DEAD || (pid_t)t->pgrp != term->t_pgrp)
				continue;
			t->td.sig_code[sig - 1] = SI_KERNEL;
			t->td.sig_pending |= (1u << (sig - 1));
			sent = 1;
		}
		if (sent)
			return;
	}

	/* Fallback: signal the most recently created live task on this terminal.
	 * A task is "on this terminal" if either its inherited term pointer or its
	 * controlling-terminal pointer matches.  Pty children acquire only ct_tty
	 * (via opening /dev/ttyvN after setsid), so checking both is required. */
	for (t = taskList; t != NULL; t = t->next)
	{
		if (t->state == DEAD)
			continue;
		if (t->term != term && t->ct_tty != term)
			continue;
		if (target == NULL || t->id > target->id)
			target = t;
	}
	if (target != NULL)
	{
		target->td.sig_code[sig - 1] = SI_KERNEL;
		target->td.sig_pending |= (1u << (sig - 1));
	}
}

/**
 * signal_post_pgrp - post a signal to all tasks in a process group
 * @pgrp: process group ID
 * @sig: signal number to deliver
 *
 * Sends @sig to every live task whose process group matches @pgrp. If the
 * signal is `SIGCONT`, any stopped tasks are also resumed immediately and
 * pending stop signals are cleared in accordance with POSIX semantics.
 */
void signal_post_pgrp(pid_t pgrp, int sig)
{
	kTask_t *t;

	if (sig < 1 || sig > 31 || pgrp == 0)
		return;
	for (t = taskList; t != NULL; t = t->next)
	{
		if (t->state == DEAD || (pid_t)t->pgrp != pgrp)
			continue;
		if (sig == SIGCONT)
		{
			/* Discard pending stop signals. */
			t->td.sig_pending &= ~SIGPENDSTOP_MASK;
			/* Wake stopped task so it can run again. */
			if (t->state == STOPPED)
			{
				t->t_stopped_sig = 0;
				sched_ready(t);
			}
		}
		t->td.sig_code[sig - 1] = SI_KERNEL;
		t->td.sig_pending |= (1u << (sig - 1));
	}
}

/**
 * End every other thread of the current task's thread group.
 *
 * Each sibling is marked as part of a group exit carrying the group's status
 * (@code for exit_group, else killed by @sig), posted SIGKILL, and woken if it
 * sleeps; it terminates at its next signal check.  POSIX: exit() and a fatal
 * signal end the whole process, not just the calling thread.
 *
 * @param code exit status for exit_group (used when @sig is 0)
 * @param sig  terminating signal, or 0 for a normal exit_group
 */
void signal_kill_group(u_int32_t code, int sig)
{
	pidType gid, ids[64];
	kTask_t *t;
	u_int32_t flags;
	int i, n, more;

	if (_current == NULL)
		return;
	gid = (_current->tgid != 0) ? _current->tgid : _current->id;
	do
	{
		n = 0;
		more = 0;
		save_flags(flags);
		cli();
		spinLock(&schedulerSpinLock);
		for (t = taskList; t != NULL; t = t->next)
		{
			if (t == _current || t->state == ZOMBIE || t->state == DEAD || t->group_exit)
				continue;
			if (((t->tgid != 0) ? t->tgid : t->id) != gid)
				continue;
			if (n == (int)(sizeof(ids) / sizeof(ids[0])))
			{
				more = 1;
				break;
			}
			t->group_exit = 1;
			t->exit_code = code & 0xff;
			t->exit_signal = (u_int8_t)(sig & 0x7f);
			ids[n++] = t->id;
		}
		spinUnlock(&schedulerSpinLock);
		restore_flags(flags);

		for (i = 0; i < n; i++)
		{
			signal_post(ids[i], SIGKILL);
			sched_wake_task(schedFindTask(ids[i]));
		}
	} while (more);
}

/**
 * Terminate the current process because of signal @sig (default action of a
 * fatal signal, SIGKILL, or an undeliverable fault): end the thread group, then
 * this thread.  A thread ended by a sibling's group exit keeps the status the
 * sibling recorded.  Does not return.
 */
void signal_terminate(int sig)
{
	if (!_current->group_exit)
	{
		kprintf("signal: SIG_DFL terminate sig=%d pid=%d name=%s\n", sig, _current->id, _current->name);
		_current->exit_signal = (u_int8_t)(sig & 0x7f); /* wait4 W_SIGNALED */
		signal_kill_group(0, sig);
	}
	endTask(_current->id);
	/* Loop: a single sched_yield() can bail under SMP lock contention and
	 * return — resuming the dead task on torn-down page tables (see aarch64
	 * do_exit).  Retry until it switches. */
	for (;;)
		sched_yield();
}

/**
 * Raise synchronous fault signal @sig (SIGSEGV, SIGBUS, SIGILL, SIGFPE) for the
 * current task from a user-mode trap with frame @tf.  A caught, unblocked
 * signal is delivered to its handler; a default, ignored or blocked one ends the
 * process (returning to the faulting instruction would only fault again).
 * Returns only when a handler frame has been set up in @tf.
 *
 * @param addr  faulting address for si_addr
 * @param code  si_code (SEGV_MAPERR, SEGV_ACCERR, ...)
 */
void signal_fault_deliver(struct trapframe *tf, int sig, void *addr, int code)
{
	struct thread *td = &_current->td;
	void (*h)(int) = td->sigact[sig].sa_handler;

	if (h == SIG_DFL || h == SIG_IGN || (td->sigmask.__bits[0] & (1u << (sig - 1))))
		signal_terminate(sig);
	signal_post_fault(sig, addr, code);
	td->frame = tf;
	signal_check(tf);
}

/**
 * signal_check - check pending signals and deliver the highest-priority one
 * @frame: trapframe from the interrupted user context
 *
 * Called before returning to user mode from a syscall. This routine finds
 * the lowest-numbered pending signal that is not masked and delivers it.
 * Default actions for `SIG_DFL`, ignored signals, and custom handlers are
 * handled here; custom handler delivery is deferred to `signal_deliver_frame`.
 */
void signal_check(struct trapframe *frame)
{
	struct thread *td = &_current->td;
	u_int32_t pending, unblocked;
	int sig;
	struct sigaction *sa;

	(void)frame;

	pending = td->sig_pending;
	/* SIGKILL cannot be blocked (it is how a thread group is torn down). */
	unblocked = pending & (~td->sigmask.__bits[0] | (1u << (SIGKILL - 1)));

	if (unblocked == 0)
		return;

	if (g_debug_signals)
		kprintf("signal_check: pid=%d name=%s pending=0x%X mask=0x%X unblocked=0x%X\n",
		        _current->id,
		        _current->name,
		        pending,
		        td->sigmask.__bits[0],
		        unblocked);

	/* Pick the lowest-numbered pending unblocked signal. */
	for (sig = 1; sig <= 31; sig++)
	{
		if (!(unblocked & (1u << (sig - 1))))
			continue;

		/* Clear the pending bit before delivery so we don't re-deliver. */
		td->sig_pending &= ~(1u << (sig - 1));

		sa = &td->sigact[sig];

		/* SIGKILL cannot be caught or ignored. */
		if (sig == SIGKILL)
			signal_terminate(sig);

		if ((void *)sa->sa_handler == (void *)0x1 /* SIG_IGN */)
		{
			/* ignored — discard */
			return;
		}

		if (g_debug_signals)
			kprintf("signal_check: sig=%d handler=0x%X\n", sig, (u_int32_t)(uintptr_t)sa->sa_handler);

		if ((void *)sa->sa_handler == (void *)0x0 /* SIG_DFL */ || sa->sa_handler == NULL)
		{
			/* Default action: stop for SIGSTOP_MASK, terminate for
			 * SIGTERM_MASK, ignore for the rest (SIGCHLD etc.). */
			if ((1u << (sig - 1)) & SIGSTOP_MASK)
			{
				sched_stop(_current, sig);
				sched_yield();
				/* Resumes here after SIGCONT wakes us via sched_ready. */
				return;
			}
			if ((1u << (sig - 1)) & SIGTERM_MASK)
				signal_terminate(sig);
			return;
		}

		/* Custom handler — deliver via signal frame. */
		signal_deliver_frame(sig, sa, frame, td);

		/* SA_RESETHAND: reset to SIG_DFL after first delivery. */
		if (sa->sa_flags & SA_RESETHAND)
			memset(&td->sigact[sig], 0, sizeof(struct sigaction));
		return;
	}
}

/**
 * Reset signal dispositions across execve, per POSIX: a signal currently *caught*
 * by a custom handler is restored to SIG_DFL; signals left at SIG_IGN or SIG_DFL
 * are preserved (so is the signal mask and any pending signals).  Called from each
 * arch's execve once it commits to the new image.
 *
 * Without this a new image inherits the previous program's handler addresses —
 * e.g. a shell's SIGCHLD job-control handler (and musl's __restore_rt restorer) —
 * which are stale text/trampoline VAs in the new image.  The fault is silent until
 * such a signal is delivered (a child exits → SIGCHLD), then the kernel sets the
 * EL0 PC to the stale handler and the instruction fetch aborts → SIGSEGV.  This is
 * why a fork+wait program faulted at __restore_rt only when launched from the
 * job-control shell, not from init (which leaves SIGCHLD at SIG_DFL).
 */
/**
 * Whether @td has a usable alternate signal stack.
 *
 * @return 1 if one is set and enabled, 0 otherwise.
 */
static int sigstk_enabled(const struct thread *td)
{
	return (td->td_sigstk.ss_size != 0 && (td->td_sigstk.ss_flags & SS_DISABLE) == 0);
}

/**
 * Whether user stack pointer @sp is inside @td's alternate signal stack.
 *
 * @return 1 if it is, 0 otherwise.
 */
static int sigstk_on(const struct thread *td, u_int64_t sp)
{
	return (sigstk_enabled(td) && sp - td->td_sigstk.ss_sp < td->td_sigstk.ss_size);
}

/**
 * Pick the stack a handler for @sa runs on: the top of the alternate stack when
 * the action has SA_ONSTACK, one is set, and the thread is not already on it;
 * otherwise the interrupted stack pointer @sp.
 *
 * @return the stack pointer to build the signal frame below.
 */
static u_int64_t signal_handler_sp(const struct thread *td, const struct sigaction *sa, u_int64_t sp)
{
	if ((sa->sa_flags & SA_ONSTACK) && sigstk_enabled(td) && !sigstk_on(td, sp))
		return (td->td_sigstk.ss_sp + td->td_sigstk.ss_size);
	return (sp);
}

void signal_exec_reset(struct thread *td)
{
	int sig;

	/* The alternate stack belonged to the old image. */
	memset(&td->td_sigstk, 0, sizeof(td->td_sigstk));

	for (sig = 1; sig < (int)(sizeof(td->sigact) / sizeof(td->sigact[0])); sig++)
	{
		void *h = (void *)td->sigact[sig].sa_handler;

		/* Leave SIG_DFL (0x0) and SIG_IGN (0x1) untouched; reset only real handlers. */
		if (h != (void *)0x0 && h != (void *)0x1)
			memset(&td->sigact[sig], 0, sizeof(struct sigaction));
	}
}

/*
 * 64-bit siginfo for SA_SIGINFO handlers, in musl's (Linux) layout: si_signo,
 * si_errno, si_code, then the union at offset 16; 128 bytes total.  Built on
 * the user stack above the sigcontext; the kernel fills signo and code (SI_USER).
 */
#if defined(__aarch64__) || defined(__x86_64__)
#define UBX_SIGINFO64_BYTES 128

static u_int64_t signal_push_siginfo(u_int64_t sp, int sig)
{
	u_int64_t si = (sp - UBX_SIGINFO64_BYTES) & ~(u_int64_t)15;
	int *w = (int *)(uintptr_t)si;

	memset(w, 0, UBX_SIGINFO64_BYTES);
	w[0] = sig; /* si_signo */
	w[1] = 0;   /* si_errno */
	w[2] = 0;   /* si_code = SI_USER */
	return si;
}
#endif

#if defined(__i386__)

/**
 * write_trampoline - emit the sigreturn trampoline into a stack frame
 * @buf: buffer to write the trampoline bytes into
 * @sc_addr: address of the saved sigcontext structure
 *
 * The trampoline code pushes the sigcontext address and a zero return
 * value, then executes syscall 417 via `int $0x80` to invoke `sys_sigreturn`.
 */
static void write_trampoline(u_int8_t *buf, u_int32_t sc_addr)
{
	buf[0] = 0x68;
	buf[1] = (u_int8_t)(sc_addr >> 0);
	buf[2] = (u_int8_t)(sc_addr >> 8);
	buf[3] = (u_int8_t)(sc_addr >> 16);
	buf[4] = (u_int8_t)(sc_addr >> 24);
	buf[5] = 0x6A;
	buf[6] = 0x00;
	buf[7] = 0xB8;
	buf[8] = 0xA1;
	buf[9] = 0x01;
	buf[10] = 0x00;
	buf[11] = 0x00;
	buf[12] = 0xCD;
	buf[13] = 0x80;
}

/**
 * save_sigcontext - capture the interrupted user CPU state for signal return
 * @sc: saved context structure to populate
 * @frame: trapframe from the interrupted user context
 * @td: thread state for the current task
 * @sa: signal action being delivered
 * @sig: signal number being delivered
 *
 * Saves registers, flags, and the current signal mask so the signal
 * handler can return to the interrupted syscall or user code correctly.
 * It also applies the handler's mask and deferred signal semantics.
 */
static void save_sigcontext(
    struct ubx_sigcontext *sc, struct trapframe *frame, struct thread *td, struct sigaction *sa, int sig)
{
	u_int32_t sc_num = frame->tf_err & 0xFFFF;
	u_int32_t sc_err = (frame->tf_err >> 16) & 0xFFFF;

	sc->sc_eax = (u_int32_t)frame->tf_eax;
	sc->sc_ecx = (u_int32_t)frame->tf_ecx;
	sc->sc_edx = (u_int32_t)frame->tf_edx;
	sc->sc_ebx = (u_int32_t)frame->tf_ebx;
	sc->sc_esp = (u_int32_t)frame->tf_esp;
	sc->sc_ebp = (u_int32_t)frame->tf_ebp;
	sc->sc_esi = (u_int32_t)frame->tf_esi;
	sc->sc_edi = (u_int32_t)frame->tf_edi;
	sc->sc_eip = (u_int32_t)frame->tf_eip;
	sc->sc_eflags = (u_int32_t)frame->tf_eflags;
	/* When interrupted from sigsuspend, restore the pre-sigsuspend mask. */
	if (td->td_pflags & TDP_OLDMASK)
	{
		memcpy(&sc->sc_mask, &td->td_oldsigmask, sizeof(sigset_t));
		td->td_pflags &= ~TDP_OLDMASK;
	}
	else
	{
		memcpy(&sc->sc_mask, &td->sigmask, sizeof(sigset_t));
	}

	/* SA_RESTART: re-execute the interrupted syscall after the handler. */
	if ((sa->sa_flags & SA_RESTART) && sc_err == EINTR && sc_num != 0)
	{
		sc->sc_eip = (u_int32_t)frame->tf_eip - 2; /* point back to int $0x80 */
		sc->sc_eax = sc_num;                       /* restore original syscall# */
	}

	td->sigmask.__bits[0] |= sa->sa_mask.__bits[0];
	if (!(sa->sa_flags & SA_NODEFER))
		td->sigmask.__bits[0] |= (1u << (sig - 1));
}

/**
 * signal_deliver_frame - construct a user stack frame for a signal handler
 * @sig: signal number being delivered
 * @sa: action describing the handler and flags
 * @frame: trapframe for the interrupted user context
 * @td: task/thread state for the current task
 *
 * Builds either an SA_SIGINFO or standard signal frame on the user stack,
 * writes the sigreturn trampoline, and adjusts `frame->tf_esp` and
 * `frame->tf_eip` so execution enters the signal handler on return.
 */
void signal_deliver_frame(int sig, struct sigaction *sa, struct trapframe *frame, struct thread *td)
{
	u_int32_t new_esp, sc_addr;

	if (sa->sa_flags & SA_SIGINFO)
	{
		struct ubx_sigframe_info *fp;
		u_int32_t info_addr;

		new_esp = ((u_int32_t)frame->tf_esp - (u_int32_t)sizeof(struct ubx_sigframe_info)) & ~3u;
		fp = (struct ubx_sigframe_info *)new_esp;
		sc_addr = new_esp + (u_int32_t) __builtin_offsetof(struct ubx_sigframe_info, sf_sc);
		info_addr = new_esp + (u_int32_t) __builtin_offsetof(struct ubx_sigframe_info, sf_info);

		write_trampoline(fp->sf_trampoline, sc_addr);
		fp->sf_retaddr = new_esp + (u_int32_t) __builtin_offsetof(struct ubx_sigframe_info, sf_trampoline);
		fp->sf_signo = (u_int32_t)sig;
		fp->sf_info_ptr = info_addr;
		fp->sf_uctx_ptr = 0;

		memset(&fp->sf_info, 0, sizeof(fp->sf_info));
		fp->sf_info.si_signo = sig;
		fp->sf_info.si_errno = 0;
		fp->sf_info.si_code = (int)(u_int8_t)td->sig_code[sig - 1];
		if (fp->sf_info.si_code == SI_USER)
		{
			fp->sf_info.u.__kill.si_pid = td->sig_extra[sig - 1].si_pid;
		}
		else
		{
			fp->sf_info.u.si_addr = td->sig_extra[sig - 1].si_addr;
		}

		save_sigcontext(&fp->sf_sc, frame, td, sa, sig);
		frame->tf_esp = (int)new_esp;
		frame->tf_eip = (int)(uintptr_t)sa->sa_sigaction;
	}
	else
	{
		struct ubx_sigframe *fp;

		new_esp = ((u_int32_t)frame->tf_esp - (u_int32_t)sizeof(struct ubx_sigframe)) & ~3u;
		fp = (struct ubx_sigframe *)new_esp;
		sc_addr = new_esp + (u_int32_t) __builtin_offsetof(struct ubx_sigframe, sf_sc);

		write_trampoline(fp->sf_trampoline, sc_addr);
		fp->sf_retaddr = new_esp + (u_int32_t) __builtin_offsetof(struct ubx_sigframe, sf_trampoline);
		fp->sf_signum = (u_int32_t)sig;

		save_sigcontext(&fp->sf_sc, frame, td, sa, sig);
		frame->tf_esp = (int)new_esp;
		frame->tf_eip = (int)(uintptr_t)sa->sa_handler;
	}
}

/**
 * sys_sigreturn - restore user CPU state after a signal handler finishes
 * @td: thread state for the calling task
 * @args: syscall arguments containing the saved sigcontext pointer
 *
 * This syscall is invoked by the signal trampoline generated by
 * `write_trampoline`. It restores saved registers and signal mask, then
 * returns control to the interrupted user context.
 */
int sys_sigreturn(struct thread *td, struct sys_sigreturn_args *args)
{
	struct ubx_sigcontext *scp = args->scp;
	struct trapframe *frame = td->frame;

	if (g_debug_signals)
		kprintf("sys_sigreturn: pid=%d scp=%p eip=0x%X esp=0x%X\n",
		        _current->id,
		        scp,
		        scp ? scp->sc_eip : 0,
		        scp ? scp->sc_esp : 0);

	if (scp == NULL)
	{
		td->td_retval[0] = -1;
		return (-1);
	}

	/* Restore saved registers. */
	frame->tf_eax = (int)scp->sc_eax;
	frame->tf_ecx = (int)scp->sc_ecx;
	frame->tf_edx = (int)scp->sc_edx;
	frame->tf_ebx = (int)scp->sc_ebx;
	frame->tf_esp = (int)scp->sc_esp;
	frame->tf_ebp = (int)scp->sc_ebp;
	frame->tf_esi = (int)scp->sc_esi;
	frame->tf_edi = (int)scp->sc_edi;
	frame->tf_eip = (int)scp->sc_eip;
	frame->tf_eflags = (int)(scp->sc_eflags | 0x200u); /* IF must be set for user mode */

	/* Restore sigmask. */
	memcpy(&td->sigmask, &scp->sc_mask, sizeof(sigset_t));

	td->td_retval[0] = (int)scp->sc_eax;
	td->td_retval[1] = (int)scp->sc_edx;
	return (0);
}

#elif defined(__aarch64__)

/**
 * signal_deliver_frame - construct an EL0 signal-handler frame (aarch64)
 *
 * Carves a 16-byte-aligned sigcontext off the user stack, saves the interrupted
 * EL0 register state into it, then redirects the trapframe so KERNEL_EXIT ERETs
 * straight into the handler: x0 = signo (x1/x2 = NULL siginfo/ucontext for
 * SA_SIGINFO), LR = the magic return address (its later fetch faults and the
 * EL0 sync handler turns that into sigreturn), SP = the new frame, PC = handler.
 *
 * SA_RESTART is not yet honoured: an interrupted syscall returns its result
 * (e.g. -EINTR) and the program retries — sufficient for Ctrl-C/SIGWINCH.
 */
void signal_deliver_frame(int sig, struct sigaction *sa, struct trapframe *frame, struct thread *td)
{
	/* SA_SIGINFO: a real siginfo above the frame (the handler used to get NULL,
	 * so si->si_signo faulted). */
	u_int64_t base = signal_handler_sp(td, sa, frame->tf_sp);
	u_int64_t si = (sa->sa_flags & SA_SIGINFO) ? signal_push_siginfo(base, sig) : 0;
	u_int64_t top = si ? si : base;
	u_int64_t new_sp = (top - (u_int64_t)sizeof(struct ubx_sigframe)) & ~(u_int64_t)15;
	struct ubx_sigframe *fp = (struct ubx_sigframe *)(uintptr_t)new_sp;
	struct ubx_sigcontext *sc = &fp->sf_sc;

	for (int i = 0; i < 31; i++)
		sc->sc_x[i] = frame->tf_x[i];
	sc->sc_sp = frame->tf_sp;
	sc->sc_pc = frame->tf_elr;
	sc->sc_pstate = frame->tf_spsr;

	/* When interrupted from sigsuspend, embed the pre-sigsuspend mask. */
	if (td->td_pflags & TDP_OLDMASK)
	{
		memcpy(&sc->sc_mask, &td->td_oldsigmask, sizeof(sigset_t));
		td->td_pflags &= ~TDP_OLDMASK;
	}
	else
	{
		memcpy(&sc->sc_mask, &td->sigmask, sizeof(sigset_t));
	}

	/* Block sa_mask (and, unless SA_NODEFER, this signal) for the handler. */
	td->sigmask.__bits[0] |= sa->sa_mask.__bits[0];
	if (!(sa->sa_flags & SA_NODEFER))
		td->sigmask.__bits[0] |= (1u << (sig - 1));

	frame->tf_x[0] = (u_int64_t)(unsigned)sig;
	frame->tf_x[1] = si; /* siginfo_t * (0 unless SA_SIGINFO) */
	frame->tf_x[2] = 0;  /* ucontext: not provided */
	frame->tf_x[30] = AARCH64_SIGTRAMP_RETADDR;
	frame->tf_sp = new_sp;
	frame->tf_elr =
	    (sa->sa_flags & SA_SIGINFO) ? (u_int64_t)(uintptr_t)sa->sa_sigaction : (u_int64_t)(uintptr_t)sa->sa_handler;
}

/**
 * sys_sigreturn - restore the interrupted EL0 context after a handler (aarch64)
 *
 * Invoked from the EL0 sync handler when a returning signal handler faults on
 * the magic LR; @args->scp points at the sigcontext (== the user SP at the
 * fault).  Restores the saved registers/PC/PSTATE/SP into td->frame so the
 * trap-return epilogue ERETs back to the originally-interrupted code.
 */
int sys_sigreturn(struct thread *td, struct sys_sigreturn_args *args)
{
	struct ubx_sigcontext *scp = args->scp;
	struct trapframe *frame = td->frame;

	if (scp == NULL || frame == NULL)
	{
		td->td_retval[0] = -1;
		return (-1);
	}

	for (int i = 0; i < 31; i++)
		frame->tf_x[i] = scp->sc_x[i];
	frame->tf_sp = scp->sc_sp;
	frame->tf_elr = scp->sc_pc;
	frame->tf_spsr = scp->sc_pstate;

	memcpy(&td->sigmask, &scp->sc_mask, sizeof(sigset_t));

	/* x0 (tf_x[0]) carries the resumed user return value, restored above. */
	td->td_retval[0] = (register_t)frame->tf_x[0];
	return (0);
}

#elif defined(__x86_64__)

/**
 * signal_deliver_frame - construct a ring-3 signal-handler frame (x86_64)
 *
 * Carves a 16-byte-aligned sigcontext off the user stack (saving the interrupted
 * GP regs + RIP/RFLAGS/RSP), plants the magic return address just below it, and
 * redirects the trapframe so the SYSRET/IRET return enters the handler: RDI =
 * signo, RSP = the new frame (so the handler's `ret` pops the magic address ->
 * faults -> sigreturn, with the user RSP then pointing at the sigcontext), RIP =
 * handler.  No on-stack trampoline (the user stack need not be executable).
 */
void signal_deliver_frame(int sig, struct sigaction *sa, struct trapframe *frame, struct thread *td)
{
	/* Skip the SysV 128-byte red zone below RSP: a leaf function may keep live
	 * data there, which the frame would otherwise overwrite.  A fresh alternate
	 * stack has no red zone to protect. */
	u_int64_t base = signal_handler_sp(td, sa, frame->tf_rsp);
	u_int64_t below = (base == frame->tf_rsp) ? frame->tf_rsp - 128 : base;
	u_int64_t si = (sa->sa_flags & SA_SIGINFO) ? signal_push_siginfo(below, sig) : 0;
	u_int64_t top = si ? si : below;
	u_int64_t sc_addr = (top - (u_int64_t)sizeof(struct ubx_sigcontext)) & ~(u_int64_t)15;
	u_int64_t new_rsp = sc_addr - 8; /* the magic return address sits here */
	struct ubx_sigcontext *sc = (struct ubx_sigcontext *)(uintptr_t)sc_addr;

	sc->sc_rax = frame->tf_rax;
	sc->sc_rbx = frame->tf_rbx;
	sc->sc_rcx = frame->tf_rcx;
	sc->sc_rdx = frame->tf_rdx;
	sc->sc_rsi = frame->tf_rsi;
	sc->sc_rdi = frame->tf_rdi;
	sc->sc_rbp = frame->tf_rbp;
	sc->sc_r8 = frame->tf_r8;
	sc->sc_r9 = frame->tf_r9;
	sc->sc_r10 = frame->tf_r10;
	sc->sc_r11 = frame->tf_r11;
	sc->sc_r12 = frame->tf_r12;
	sc->sc_r13 = frame->tf_r13;
	sc->sc_r14 = frame->tf_r14;
	sc->sc_r15 = frame->tf_r15;
	sc->sc_rip = frame->tf_rip;
	sc->sc_rflags = frame->tf_rflags;
	sc->sc_rsp = frame->tf_rsp;

	if (td->td_pflags & TDP_OLDMASK)
	{
		memcpy(&sc->sc_mask, &td->td_oldsigmask, sizeof(sigset_t));
		td->td_pflags &= ~TDP_OLDMASK;
	}
	else
	{
		memcpy(&sc->sc_mask, &td->sigmask, sizeof(sigset_t));
	}

	td->sigmask.__bits[0] |= sa->sa_mask.__bits[0];
	if (!(sa->sa_flags & SA_NODEFER))
		td->sigmask.__bits[0] |= (1u << (sig - 1));

	*(u_int64_t *)(uintptr_t)new_rsp = X86_64_SIGTRAMP_RETADDR;

	frame->tf_rdi = (u_int64_t)(unsigned)sig; /* handler's first arg */
	frame->tf_rsi = si;                       /* siginfo_t * (0 unless SA_SIGINFO) */
	frame->tf_rdx = 0;                        /* ucontext: not provided */
	frame->tf_rsp = new_rsp;
	frame->tf_rip =
	    (sa->sa_flags & SA_SIGINFO) ? (u_int64_t)(uintptr_t)sa->sa_sigaction : (u_int64_t)(uintptr_t)sa->sa_handler;
}

/**
 * sys_sigreturn - restore the interrupted ring-3 context after a handler (x86_64)
 *
 * Invoked from the #PF handler when a returning handler faults on the magic
 * return address; @args->scp == the user RSP at the fault (the sigcontext).
 * Restores the saved registers/RIP/RFLAGS/RSP into td->frame so the return
 * epilogue resumes the originally-interrupted code.
 */
int sys_sigreturn(struct thread *td, struct sys_sigreturn_args *args)
{
	struct ubx_sigcontext *scp = args->scp;
	struct trapframe *frame = td->frame;

	if (scp == NULL || frame == NULL)
	{
		td->td_retval[0] = -1;
		return (-1);
	}

	frame->tf_rax = scp->sc_rax;
	frame->tf_rbx = scp->sc_rbx;
	frame->tf_rcx = scp->sc_rcx;
	frame->tf_rdx = scp->sc_rdx;
	frame->tf_rsi = scp->sc_rsi;
	frame->tf_rdi = scp->sc_rdi;
	frame->tf_rbp = scp->sc_rbp;
	frame->tf_r8 = scp->sc_r8;
	frame->tf_r9 = scp->sc_r9;
	frame->tf_r10 = scp->sc_r10;
	frame->tf_r11 = scp->sc_r11;
	frame->tf_r12 = scp->sc_r12;
	frame->tf_r13 = scp->sc_r13;
	frame->tf_r14 = scp->sc_r14;
	frame->tf_r15 = scp->sc_r15;
	frame->tf_rip = scp->sc_rip;
	frame->tf_rflags = scp->sc_rflags;
	frame->tf_rsp = scp->sc_rsp;

	memcpy(&td->sigmask, &scp->sc_mask, sizeof(sigset_t));

	td->td_retval[0] = (register_t)frame->tf_rax;
	return (0);
}

#endif /* arch signal-frame delivery */

/**
 * sys_sigprocmask - manipulate the calling thread's signal mask
 * @td: thread state for the calling task
 * @args: syscall arguments containing the old/new masks and operation
 *
 * Implements the `sigprocmask` syscall. It can return the current mask,
 * replace it, block additional signals, or unblock signals depending on
 * `args->how`.
 */
int sys_sigprocmask(struct thread *td, struct sys_sigprocmask_args *args)
{
	sigset_t in;

	td->td_retval[0] = -1;

	/* musl's sigsets are MUSL_SIGSET_BYTES (signals 1..64): copy exactly that
	 * much each way, never the kernel's wider sigset_t. */
	if (args->oset != 0x0)
	{
		memcpy(args->oset, &td->sigmask, MUSL_SIGSET_BYTES);
		td->td_retval[0] = 0x0;
	}

	if (args->set != 0x0)
	{
		memset(&in, 0, sizeof(in));
		memcpy(&in, args->set, MUSL_SIGSET_BYTES);
		if (args->how == SIG_SETMASK)
		{
			if (args->set != 0x0)
			{
				td->sigmask.__bits[0] = in.__bits[0];
				td->sigmask.__bits[1] = in.__bits[1];
				td->td_retval[0] = 0;
			}
			else
			{
				td->td_retval[0] = -1;
			}
		}
		else if (args->how == SIG_BLOCK)
		{
			if (args->set != 0x0)
			{
				td->sigmask.__bits[0] |= in.__bits[0];
				td->sigmask.__bits[1] |= in.__bits[1];
				td->sigmask.__bits[2] |= in.__bits[2];
				td->sigmask.__bits[3] |= in.__bits[3];
				td->td_retval[0] = 0;
			}
			else
			{
				td->td_retval[0] = -1;
			}
		}
		else if (args->how == SIG_UNBLOCK)
		{
			if (args->set != 0x0)
			{
				td->sigmask.__bits[0] &= ~in.__bits[0];
				td->sigmask.__bits[1] &= ~in.__bits[1];
				td->sigmask.__bits[2] &= ~in.__bits[2];
				td->sigmask.__bits[3] &= ~in.__bits[3];
				td->td_retval[0] = 0;
			}
			else
			{
				td->td_retval[0] = -1;
			}
		}
		else
		{
			kprintf("SPM: 0x%X", args->how);
			td->td_retval[0] = -1;
		}
	}

	return (0);
}

/*
 * signal_ast_check — deliver pending unblocked signals when returning from a
 * timer interrupt to user mode (ring-3).  Called by timerInt after sched()
 * when the interrupted CS had RPL=3.
 *
 * Handles SIG_DFL terminate and SIG_IGN only.  Custom handlers are left
 * pending; they will be delivered at the next POSIX syscall exit via
 * signal_check().  (Full register state for custom-handler frame delivery
 * from AST context requires additional assembly scaffolding.)
 */
void signal_ast_check(void)
{
	struct thread *td;
	u_int32_t pending, unblocked;
	int sig;
	struct sigaction *sa;

	if (_current == NULL)
		return;

	td = &_current->td;
	pending = td->sig_pending;
	/* SIGKILL cannot be blocked (it is how a thread group is torn down). */
	unblocked = pending & (~td->sigmask.__bits[0] | (1u << (SIGKILL - 1)));
	if (unblocked == 0)
		return;

	for (sig = 1; sig <= 31; sig++)
	{
		if (!(unblocked & (1u << (sig - 1))))
			continue;

		sa = &td->sigact[sig];

		if ((void *)sa->sa_handler == (void *)0x1)
		{ /* SIG_IGN */
			td->sig_pending &= ~(1u << (sig - 1));
			return;
		}

		if ((void *)sa->sa_handler == (void *)0x0 || sa->sa_handler == NULL)
		{
			if ((1u << (sig - 1)) & SIGSTOP_MASK)
			{
				td->sig_pending &= ~(1u << (sig - 1));
				/* sched_stop + yield — returns when SIGCONT wakes us. */
				sched_stop(_current, sig);
				sched_yield();
				return;
			}
			if ((1u << (sig - 1)) & SIGTERM_MASK)
			{
				td->sig_pending &= ~(1u << (sig - 1));
				kprintf("signal: AST SIG_DFL terminate sig=%d pid=%d name=%s\n",
				        sig,
				        _current->id,
				        _current->name);
				_current->exit_signal = (u_int8_t)(sig & 0x7f); /* wait4 W_SIGNALED */
				endTask(_current->id);
				/* Loop: see the SIG_DFL terminate above — a bailed yield must
				 * never resume the dead task. */
				for (;;)
					sched_yield();
			}
			/* SIG_DFL ignore (e.g. SIGCHLD) */
			td->sig_pending &= ~(1u << (sig - 1));
			return;
		}

		/* Custom handler: leave pending for syscall delivery. */
		return;
	}
}

/**
 * sigsuspend's wake predicate (runs under the scheduler lock).
 *
 * @return nonzero if an unblocked signal is pending for the thread @arg.
 */
static int sigsuspend_ready(void *arg)
{
	struct thread *td = (struct thread *)arg;

	return ((td->sig_pending & ~td->sigmask.__bits[0]) != 0);
}

/**
 * sys_sigsuspend - atomically replace the current signal mask and wait
 * @td: thread state for the calling task
 * @args: syscall arguments containing the new signal mask
 *
 * Replaces the caller's signal mask with `args->sigmask` and suspends the
 * task until an unblocked signal becomes pending. The original mask is
 * preserved in `td->td_oldsigmask` and restored by `sys_sigreturn`.
 * This syscall always returns `-1` with `EINTR`.
 *
 * FreeBSD slot 179; musl rt_sigsuspend also uses 179.
 */
int sys_sigsuspend(struct thread *td, struct sys_sigsuspend_args *args)
{
	if (args->sigmask == NULL)
	{
		td->td_retval[0] = -1;
		return (EINVAL);
	}

	/*
	 * Save the pre-sigsuspend mask so save_sigcontext can embed it in the
	 * signal frame.  sigreturn will restore it, giving the correct POSIX
	 * atomicity: the original mask is restored after the handler runs, not
	 * before (which would miss signals that arrive between restore and iret).
	 */
	memcpy(&td->td_oldsigmask, &td->sigmask, sizeof(sigset_t));
	td->td_pflags |= TDP_OLDMASK;

	memset(&td->sigmask, 0, sizeof(sigset_t));
	memcpy(&td->sigmask, args->sigmask, MUSL_SIGSET_BYTES); /* musl's 8-byte set */
	td->sigmask.__bits[0] &= ~(1u << (SIGKILL - 1));

	/* Sleep until an unblocked signal arrives.  This was a sched_yield loop,
	 * and job-control shells (tcsh) wait for their foreground job here — so a
	 * shell waiting on a long build stayed runnable and competed with it for
	 * the CPU.  A child's exit makes the parent READY (sched_common's ZOMBIE
	 * handling), ending the sleep at once; other signals are noticed within the
	 * 100 ms timeout. */
	while ((td->sig_pending & ~td->sigmask.__bits[0]) == 0)
		sched_wait_event_timeout(&td->sig_pending, sigsuspend_ready, td, 10);

	/*
	 * Do NOT restore td->sigmask here.  We leave the pause mask installed so
	 * that signal_check (called at syscall exit) sees the pending signal as
	 * unblocked and calls signal_deliver_frame.  save_sigcontext will embed
	 * td_oldsigmask in the signal frame; sigreturn restores it, so the
	 * original mask is back in place after the handler returns.
	 */
	td->td_retval[0] = -1; /* sigsuspend always returns -1/EINTR */
	return (EINTR);
}

/**
 * Translate musl sa_flags to the kernel's (FreeBSD-valued) SA_* flags.
 */
static int musl_to_kernel_saflags(unsigned long f)
{
	int k = 0;

	if (f & MUSL_SA_NOCLDSTOP)
		k |= SA_NOCLDSTOP;
	if (f & MUSL_SA_NOCLDWAIT)
		k |= SA_NOCLDWAIT;
	if (f & MUSL_SA_SIGINFO)
		k |= SA_SIGINFO;
	if (f & MUSL_SA_ONSTACK)
		k |= SA_ONSTACK;
	if (f & MUSL_SA_RESTART)
		k |= SA_RESTART;
	if (f & MUSL_SA_NODEFER)
		k |= SA_NODEFER;
	if (f & MUSL_SA_RESETHAND)
		k |= SA_RESETHAND;
	return (k);
}

/**
 * Translate the kernel's SA_* flags back to musl's values.
 */
static unsigned long kernel_to_musl_saflags(int k)
{
	unsigned long f = 0;

	if (k & SA_NOCLDSTOP)
		f |= MUSL_SA_NOCLDSTOP;
	if (k & SA_NOCLDWAIT)
		f |= MUSL_SA_NOCLDWAIT;
	if (k & SA_SIGINFO)
		f |= MUSL_SA_SIGINFO;
	if (k & SA_ONSTACK)
		f |= MUSL_SA_ONSTACK;
	if (k & SA_RESTART)
		f |= MUSL_SA_RESTART;
	if (k & SA_NODEFER)
		f |= MUSL_SA_NODEFER;
	if (k & SA_RESETHAND)
		f |= MUSL_SA_RESETHAND;
	return (f);
}

/**
 * sys_sigaction - examine or change signal action for the calling task
 * @td: thread state for the calling task
 * @args: syscall arguments containing signal number, new action, and old action
 *
 * If `args->oact` is non-null, stores the current handler for `args->sig`
 * into that structure. If `args->act` is non-null, installs the new
 * handler from that structure. Returns 0 on success or -1 on invalid input.
 */
int sys_sigaction(struct thread *td, struct sys_sigaction_args *args)
{
	const struct musl_ksigaction *uact = (const struct musl_ksigaction *)args->act;
	struct musl_ksigaction *uoact = (struct musl_ksigaction *)args->oact;
	struct sigaction *k;

	td->td_retval[0] = -1;

	if (args->sig < 1 || (size_t)args->sig >= (sizeof(td->sigact) / sizeof(td->sigact[0])))
	{
		return (0);
	}
	k = &td->sigact[args->sig];

	if (uoact != 0x0)
	{
		struct musl_ksigaction o;

		memset(&o, 0, sizeof(o));
		o.handler = (void *)k->sa_handler;
		o.flags = kernel_to_musl_saflags(k->sa_flags);
		o.mask[0] = k->sa_mask.__bits[0];
		o.mask[1] = k->sa_mask.__bits[1];
		memcpy(uoact, &o, sizeof(o));
		td->td_retval[0] = 0;
	}

	if (uact != 0x0)
	{
		struct musl_ksigaction a;

		memcpy(&a, uact, sizeof(a));
		memset(k, 0, sizeof(*k));
		k->sa_handler = (void (*)(int))a.handler;
		k->sa_flags = musl_to_kernel_saflags(a.flags);
		k->sa_mask.__bits[0] = a.mask[0];
		k->sa_mask.__bits[1] = a.mask[1];
		td->td_retval[0] = 0;
	}
	return (0);
}

/**
 * The calling thread's user stack pointer at syscall entry.
 *
 * @return the saved user SP, 0 if there is no trap frame.
 */
static u_int64_t signal_user_sp(const struct thread *td)
{
	if (td->frame == NULL)
		return (0);
#if defined(__aarch64__)
	return (td->frame->tf_sp);
#elif defined(__x86_64__)
	return (td->frame->tf_rsp);
#else
	return (td->frame->tf_esp);
#endif
}

/**
 * sys_sigaltstack - set and/or query the calling thread's alternate signal stack
 * @td: thread state for the calling task
 * @args: new stack (musl stack_t, may be NULL) and where to return the old one
 *
 * FreeBSD semantics with musl's stack_t at the boundary.  The old setting is
 * reported (SS_ONSTACK while a handler runs on it, SS_DISABLE when none is
 * set) before the new one is applied.  The stack's memory is not validated:
 * a bad one faults at delivery, as on FreeBSD.
 *
 * @return 0; td_retval[0] is 0, or -EFAULT (bad pointer), -EPERM (changing it
 *         while running on it), -EINVAL (unknown flag) or -ENOMEM (smaller
 *         than MINSIGSTKSZ).
 */
int sys_sigaltstack(struct thread *td, struct sys_sigaltstack_args *args)
{
	struct musl_stack nss;
	int onstack = sigstk_on(td, signal_user_sp(td));
	int err = 0;

	if (args->ss != NULL)
	{
		err = copyin(args->ss, &nss, sizeof(nss));
		if (err == 0 && onstack)
			err = -EPERM;
		else if (err == 0 && (nss.ss_flags & ~MUSL_SS_DISABLE) != 0)
			err = -EINVAL;
		else if (err == 0 && !(nss.ss_flags & MUSL_SS_DISABLE) && nss.ss_size < MINSIGSTKSZ)
			err = -ENOMEM;
	}

	if (err == 0 && args->oss != NULL)
	{
		struct musl_stack oss;

		memset(&oss, 0, sizeof(oss));
		oss.ss_sp = td->td_sigstk.ss_sp;
		oss.ss_size = td->td_sigstk.ss_size;
		oss.ss_flags = onstack ? MUSL_SS_ONSTACK : (sigstk_enabled(td) ? 0 : MUSL_SS_DISABLE);
		err = copyout(&oss, args->oss, sizeof(oss));
	}

	if (err == 0 && args->ss != NULL)
	{
		memset(&td->td_sigstk, 0, sizeof(td->td_sigstk));
		if (nss.ss_flags & MUSL_SS_DISABLE)
			td->td_sigstk.ss_flags = SS_DISABLE;
		else
		{
			td->td_sigstk.ss_sp = nss.ss_sp;
			td->td_sigstk.ss_size = nss.ss_size;
		}
	}

	td->td_retval[0] = err;
	return (-err);
}
