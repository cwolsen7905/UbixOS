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

#ifndef _UBIXOS_SCHED_INTERNAL_H
#define _UBIXOS_SCHED_INTERNAL_H

#include <ubixos/sched.h>
#include <ubixos/spinlock.h>

/*
 * Shared scheduler state owned by sched_core.c, consumed by sched_switch.c.
 * Not part of the public sched.h API.
 */
extern kTask_t *taskList;
extern struct spinLock schedulerSpinLock;

/* Phase 2: priority run queues. */
#define SCHED_PRIORITIES 32

/*
 * v2 per-CPU scheduler selector (docs/design/smp-scheduler-v2-plan.md).
 *   0 (default) — one global run queue under schedulerSpinLock (the 2002 design;
 *                 UP + the current x86_64 cooperative SMP).  this_rq()/cpu_rq()
 *                 always resolve to g_rq[0], so behaviour is unchanged.
 *   1           — per-CPU run queues: each CPU schedules from g_rq[cpuid] under its
 *                 own rq_lock.  Built + validated behind this flag before it becomes
 *                 the SMP default.
 */
#define CONFIG_SCHED_PERCPU 1

/* Run-queue storage is an array sized for the worst case; index 0 is the only one
 * used when CONFIG_SCHED_PERCPU is 0.  Must be >= MAXCPU (asserted in sched_core.c). */
#define SCHED_MAX_CPUS 8

/*
 * A run queue: the priority buckets + a summary bitmask for the O(1) pick + (v2) its
 * own lock.  A task lives in exactly one run queue at a time (t->on_rq); t->rq_cpu
 * records which one.  See docs/design/smp-scheduler-v2-plan.md.
 */
struct runqueue
{
	kTask_t *bucket[SCHED_PRIORITIES]; /* circular FIFO list head per priority band */
	u_int32_t ready_mask;              /* bit N set ↔ bucket[N] is non-empty */
	u_int32_t nr_running;              /* v2: tasks currently on this queue (load metric) */
	int online;                        /* v2: 1 once a CPU schedules from this queue (APs set it) */
	int running_idle;                  /* v2: 1 if this CPU ran its idle thread last tick (balance hint) */
	struct spinLock rq_lock;           /* v2: per-CPU run-queue lock (unused when flag 0) */
	kTask_t *switching_from;           /* task whose context THIS CPU is saving in switch_to;
	                                    * consumed by sched_resume_unlock immediately after the
	                                    * switch to clear its on_cpu (same-CPU handoff only). */
};
extern struct runqueue g_rq[SCHED_MAX_CPUS];

/* Per-CPU counts of how each sched_common() call ended (sched_dispatch.c); shown in /proc/sched. */
extern volatile u_int32_t g_sched_stat[SCHED_MAX_CPUS][6];

/* Sentinel t->rq_cpu meaning "no home queue chosen yet": rq_enqueue_locked picks the
 * least-loaded online CPU on first enqueue (v2 load distribution).  Set at task creation. */
#define RQ_CPU_UNSET 0xFFFFFFFFu

/* BSP-spill threshold: keep work on the BSP until it already has this many ready tasks
 * queued, then balance the next task to a secondary.  At 1, a lone task stays on the
 * BSP (a quiet desktop = uniprocessor latency) but the SECOND concurrently-ready task
 * spills to the second core — real two-core parallelism under any multitasking, now
 * that secondaries are preemptive (CONFIG_SCHED_PERCPU).  See sched_select_cpu(). */
#define SCHED_SPILL_THRESH 1

/* Periodic load-balance interval (scheduler ticks).  Every ~this often the BSP pulls
 * one queued task off a busy core onto an idle one — soft affinity (rq_cpu is a
 * preference, not a lock) the way modern schedulers balance.  See sched_balance_locked(). */
#define SCHED_BALANCE_INTERVAL 10

/* Don't load-balance until the system is past boot: migrating a latency-critical
 * system task (the compositor) mid-startup-handshake wedges the desktop.  By this
 * many ticks the desktop is fully up and only steady-state CPU-bound work remains. */
#define SCHED_BALANCE_WARMUP                                                                                           \
	0x7FFFFFFF /* DISABLED: the current migrate-one-task policy                                                    \
	            * ping-pongs a lone busy task between cores (each move = full TLB flush + cold caches +            \
	            * a fork/fault storm through the pmap lock), and it can also migrate a CPU's idle-band             \
	            * task, leaving that queue empty — a dying task then spins in its exit-yield loop with           \
	            * EL1 IRQs masked (a lost core).  Re-enable only with a smarter policy: never migrate              \
	            * the idle band, never migrate when the donor has a single busy task, and respect                  \
	            * on_cpu.  Placement still spreads load at first-enqueue via sched_select_cpu(). */

/* Wake-time rescue (rq_enqueue_locked): re-home a waking task to an idle core when
 * its home core is busy with a sustained CPU hog.  The on-device slow-boot serial
 * trace showed the failure it heals: the whole desktop cohort homed to one core
 * with the other near-idle, and (balancer disabled, homes sticky) nothing ever
 * corrected it.  The trigger is deliberately conservative — only when the home CPU
 * was running non-idle work at the last tick boundary (a sustained hog; an MPI
 * partner that blocks within microseconds samples as idle) AND the target is idle
 * with an empty queue — so transient request/response exchanges don't scatter. */
#define SCHED_WAKE_RESCUE 1

/* Per-task migration cooldown (scheduler ticks): a task the balancer just moved to
 * another core is pinned there for at least this long before it can be migrated again.
 * This is the real anti-ping-pong damper — without it a CPU-bound task that keeps a
 * donor core busy while the recipient repeatedly goes idle bounces back and forth on
 * consecutive balance passes.  Chosen well above SCHED_BALANCE_INTERVAL so a moved
 * task settles (warms its new cache) before it's a candidate again. */
#define SCHED_MIGRATE_COOLDOWN 100

/* Trace each balancer migration to the kernel console.  Useful during SMP bring-up
 * to watch task placement; off by default — on a busy core the migrations are
 * frequent enough to drown real log output. */
#define SCHED_BALANCE_DEBUG 0

/* This CPU's run queue / a specific CPU's run queue.  With CONFIG_SCHED_PERCPU 0 both
 * always return &g_rq[0] (the single global queue). */
struct runqueue *this_rq(void);
struct runqueue *cpu_rq(unsigned cpu);

void pid_hash_remove(kTask_t *t);

/* Run-queue helpers — caller must hold schedulerSpinLock. */
void rq_enqueue_locked(kTask_t *t);

/* SMP: poke other CPUs so an idle one wakes to run newly-enqueued work.  Weak
 * no-op by default (sched_core.c); x86_64 (kern/smp.c) IPIs its online APs. */
void arch_smp_reschedule(void);
/* Targeted SMP wakeup: poke exactly @cpu (per-CPU run queues).  Weak no-op default in
 * sched_core.c; x86_64/aarch64 override to IPI that one CPU. */
void arch_smp_reschedule_cpu(unsigned cpu);
void rq_dequeue_locked(kTask_t *t);

/* Periodic load balancer (CONFIG_SCHED_PERCPU): migrate one queued task from a busy
 * core to an idle one.  Caller holds schedulerSpinLock; a no-op except on the BSP at
 * the balance interval.  Weak/no-op under flag 0. */
void sched_balance_locked(void);

#endif /* _UBIXOS_SCHED_INTERNAL_H */
