/*-
 * Copyright (c) 2002-2026 The UbixOS Project.  All rights reserved.
 *
 * x86-64 bring-up support shims (smp-plan / Phase 3).  Minimal implementations of
 * the few machine-dependent / global symbols the first machine-independent kernel
 * objects (vmm_memory.c, kmalloc.c) reference, so they can link before the full
 * generic kernel is ported.  The real kprintf/vitals/etc. replace these shims as
 * later phases link them.  Sibling of aarch64's ksupport.c.
 */

#include "x86_64.h"
#include <ubixos/spinlock.h>
#include <ubixos/vitals.h>
#include <ubixos/callout.h>
#include <ubixos/endtask.h>
#include <ubixos/random.h>
#include <ubixos/sched.h>
#include <x86_64/pcpu.h> /* curcpu()->irq_depth — no yield inside an interrupt handler */
#include <sys/shutdown.h>
#include <sys/types.h>
#include <sys/thread.h>  /* struct thread, O_FILES (getfd) */
#include <sys/descrip.h> /* getfd decl + g_* hook decls */
#include <lib/kconsole.h>
#include <lib/kprintf.h>
#include <stdarg.h>

/* Reboot-countdown flag the scheduler tick checks (set by the kbd Ctrl-Alt-Del
 * affordance on i386; inactive here — no MI provider linked for x86_64). */
volatile u_int32_t reboot_at_tick = 0;

/**
 * machine_power (x86_64): power off through the ACPI PM1a control register QEMU
 * exposes (0x604 for the PIIX4/ICH9 PM block, 0xB004 on Bochs / older QEMU);
 * otherwise, and for a reset, pulse the CPU reset line through the 8042, then
 * fall back to a triple fault.  Does not return.
 *
 * Real hardware would need the FADT's PM1a port and SLP_TYPa value (ACPI table
 * parsing) — not done yet; on such machines power-off resets instead.
 */
void machine_power(int off)
{
	__asm__ volatile("cli");
	if (off)
	{
		outw(0x604, 0x2000);
		outw(0xB004, 0x2000);
	}
	for (int i = 0; i < 100000 && (inb(0x64) & 0x02); i++)
		;
	outb(0x64, 0xFE); /* 8042: pulse the CPU reset line */
	{
		struct __attribute__((packed))
		{
			u_int16_t limit;
			u_int64_t base;
		} nullidt = {0, 0};
		__asm__ volatile("lidt %0; int3" : : "m"(nullidt)); /* triple fault */
	}
	for (;;)
		__asm__ volatile("hlt");
}

/* NOTE: systemVitals, the g_device_find + g_fs + g_tty hooks, getfd, klog,
 * the callout helpers, krandom_stir, endTask and smp_cpu_count are now provided
 * by the real MI files (vitals.c, descrip.c, klog.c, callout.c, random.c,
 * endtask.c, cpu_enum.c) linked for the full POSIX syscall table; the bring-up
 * stubs that used to live here were removed. */

int sys_shutdown(shutdownCMD_t cmd)
{
	(void)cmd;
	serial_puts("sys_shutdown: halting.\n");
	for (;;)
		__asm__ __volatile__("cli; hlt");
}

/* --- strncpy (string.h; the freestanding build provides no libc) ------------- */
char *strncpy(char *dst, const char *src, unsigned long n)
{
	unsigned long i = 0;
	for (; i < n && src[i] != '\0'; i++)
		dst[i] = src[i];
	for (; i < n; i++)
		dst[i] = '\0';
	return dst;
}

/* --- strcpy (used by the UbixFS pool driver's directory code) ----------------- */
char *strcpy(char *dst, const char *src)
{
	char *d = dst;
	while ((*d++ = *src++) != '\0')
		;
	return dst;
}

/* --- atomic spinlock (x86 xchg via the gcc builtin) --------------------------- */

void spinLockInit(spinLock_t lock)
{
	if (lock != 0)
		lock->locked = 0;
}

/**
 * Report whether this CPU is inside a hardware interrupt handler (before its EOI).
 *
 * Not the same as RFLAGS.IF: syscalls also run with interrupts off, and they
 * may contend for mutex-style locks held across a sleep (vfs_io_lock).
 */
static int in_interrupt(void)
{
	return (curcpu()->irq_depth > 0);
}

/**
 * Acquire a spinlock (atomic test-and-set; yields while contended).
 *
 * Mutex-style, as on aarch64: a holder may block (disk I/O, a yield) while
 * holding the lock, so a contender must yield its CPU rather than spin —
 * spinning could starve the holder off this very CPU forever (the kernel is
 * not preemptive).  Short holds still see a brief pause-spin first.
 *
 * Inside an interrupt handler it only spins: a yield there would switch tasks
 * before the handler's EOI, leaving that vector in service on
 * this CPU's LAPIC and masking its timer and IPIs (the aarch64 lost-CPU hang).
 * The locks handlers take (schedulerSpinLock via sched_wakeup_chan) are held
 * briefly with interrupts off, so the holder is on another CPU and the spin
 * ends.
 */
void spinLock(spinLock_t lock)
{
	if (lock == 0)
		return;
	while (__sync_lock_test_and_set(&lock->locked, 1) != 0)
	{
		for (int i = 0; i < 64 && lock->locked != 0; i++)
			__asm__ __volatile__("pause");
		if (in_interrupt())
		{
			while (lock->locked != 0)
				__asm__ __volatile__("pause");
		}
		else if (lock->locked != 0)
			sched_yield();
	}
}

void spinUnlock(spinLock_t lock)
{
	if (lock != 0)
		__sync_lock_release(&lock->locked);
}

int spinTryLock(spinLock_t lock)
{
	if (lock == 0)
		return 0;
	return __sync_lock_test_and_set(&lock->locked, 1) != 0 ? 1 : 0;
}

/* --- panic / assert ----------------------------------------------------------- */

/**
 * Print a formatted panic message on the serial console and halt this CPU.
 * Formats like the aarch64 kpanic; it used to print the format string raw.
 *
 * @param fmt kprintf-style format
 */
void kpanic(const char *fmt, ...)
{
	char buf[512];
	va_list ap;

	serial_puts("\nKERNEL PANIC: ");
	va_start(ap, fmt);
	kvprintf(fmt, NULL, buf, 10, ap, sizeof(buf) - 1);
	va_end(ap);
	buf[sizeof(buf) - 1] = '\0';
	serial_puts(buf);
	serial_puts("\n");
	for (;;)
		__asm__ __volatile__("cli; hlt");
}

void __assert(const char *func, const char *file, int line, const char *e)
{
	(void)line;
	serial_puts("\nassert failed: ");
	serial_puts(e);
	serial_puts(" in ");
	serial_puts(func);
	serial_puts(" (");
	serial_puts(file);
	serial_puts(")\n");
	for (;;)
		__asm__ __volatile__("cli; hlt");
}

/* --- console: register COM1 as a kconsole sink so the real kprintf.c routes
 * here (graduated from the bring-up stub kprintf).  x86_64_console_init() must
 * run before the first kprintf. --------------------------------------------- */

static void kc_serial_putc(int c)
{
	if (c == '\n')
		serial_putc('\r'); /* serial sink owns CR/LF expansion */
	serial_putc((char)c);
}

static struct kconsole g_kc_serial = {kc_serial_putc, "com1", KC_SERIAL, 0};

void x86_64_console_init(void)
{
	kconsole_register(&g_kc_serial);
}

/* --- string ops the freestanding build needs (no arch lib/string.c yet) ------- */

int strcmp(const char *a, const char *b)
{
	while (*a != '\0' && *a == *b)
	{
		a++;
		b++;
	}
	return (int)(unsigned char)*a - (int)(unsigned char)*b;
}

int strncmp(const char *a, const char *b, unsigned long n)
{
	for (; n != 0; n--, a++, b++)
	{
		if (*a != *b)
			return (int)(unsigned char)*a - (int)(unsigned char)*b;
		if (*a == '\0')
			break;
	}
	return 0;
}

/* --- freestanding mem ops (the compiler emits calls to these) ----------------- */

/* rep stosb / rep movsb: on every x86-64 CPU since Ivy Bridge (ERMSB) these are
 * the fastest general-purpose fill/copy, and they are a single instruction —
 * nothing for the compiler to turn back into a call.  These were byte loops. */
void *memset(void *dst, int c, unsigned long n)
{
	void *d = dst;
	__asm__ __volatile__("rep stosb" : "+D"(d), "+c"(n) : "a"(c) : "memory");
	return dst;
}

void *memcpy(void *dst, const void *src, unsigned long n)
{
	void *d = dst;
	__asm__ __volatile__("rep movsb" : "+D"(d), "+S"(src), "+c"(n) : : "memory");
	return dst;
}

int memcmp(const void *a, const void *b, unsigned long n)
{
	const unsigned char *x = (const unsigned char *)a, *y = (const unsigned char *)b;
	for (; n-- != 0; x++, y++)
		if (*x != *y)
			return (int)*x - (int)*y;
	return 0;
}
