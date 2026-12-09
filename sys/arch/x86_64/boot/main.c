/*-
 * Copyright (c) 2002-2026 The UbixOS Project.  All rights reserved.
 *
 * x86-64 bring-up C entry.  Reached from start.S in 64-bit long mode with paging
 * on (identity map of the low 1 GB).  Phase 1: COM1 banner (proof the long-mode
 * transition + 64-bit C ABI work).  Phase 2: install the IDT so CPU faults are
 * visible instead of a silent triple-fault.  The rest of the kernel grows from
 * here (paging allocator, then the i386 drivers widened to 64-bit).
 */

#include "x86_64.h"
#include <ubixos/sched.h>
#include <ubixos/tty.h> /* tty_init — pty pool + VT100 engine */
#include <x86_64/pcpu.h>
#include <fs/vfs/vfs.h>         /* vfs_init, VFS_TYPE_FAT/DEVFS/PROCFS */
#include <fs/vfs/mount.h>       /* vfs_mount */
#include <fs/vfs/file.h>        /* vfs_opendir/readdir/closedir, kDIR_t, struct kdirent */
#include <fs/fat/fat.h>         /* fat_init */
#include <fs/devfs/devfs.h>     /* devfs_init — /dev/{null,zero,tty,...} */
#include <fs/procfs/procfs.h>   /* procfs_init — /proc */
#include <fs/ubixfs/ubfs_vfs.h> /* ubfs_vfs_init/set_raw — UbixFS pool root */

/**
 * x86-64 kernel C entry.  @mb_magic / @mb_info are the boot magic + info pointer
 * start.S preserved (zero-extended) in the SysV arg registers.
 */
void kmain_x86_64(u32 mb_magic, u32 mb_info)
{
	serial_init();
	x86_64_console_init(); /* register COM1 as a kconsole sink for kprintf */
	serial_puts("\nuBixOS x86_64 (long mode) - boot OK\n");
	serial_puts("x86_64 bring-up: COM1 up, PAE+LME+paging on, 64-bit C ABI live.\n");
	serial_puts("  boot magic=");
	serial_puthex(mb_magic);
	serial_puts(" info=");
	serial_puthex(mb_info);
	serial_puts("\n");

	/* Install the per-CPU block (GS_BASE -> g_pcpu[0]) before anything reads
	 * _current — once interrupts are on, the timer's sched_account_tick() reads
	 * _current via %gs:16, so GS_BASE must already point at a block whose
	 * `current` is NULL.  (aarch64 installs TPIDR_EL1 at the top of kmain for the
	 * same reason.) */
	x86_64_pcpu_install(0);

	/* Ring-3 GDT + TSS (the ring-0 stack the CPU loads on a ring3->ring0 trap),
	 * then enable the SYSCALL/SYSRET fast path (the entry musl uses). */
	x86_64_usermode_init();
	x86_64_syscall_init();

	idt_init();
	serial_puts("IDT installed: 256 gates, 32 CPU-exception handlers (faults now visible).\n");

	x86_64_mem_init(mb_magic, mb_info);

	/* Phase 3 smoke test: the kernel heap (MI kmalloc over the MI page allocator). */
	{
		extern void *kmalloc(u32);
		extern void kfree(void *);
		char *a = (char *)kmalloc(4096);
		char *b = (char *)kmalloc(256);
		serial_puts("kmalloc test: a=");
		serial_puthex((u64)a);
		serial_puts(" b=");
		serial_puthex((u64)b);
		if (a != 0)
		{
			a[0] = 0x5A;
			a[4095] = 0xA5;
			serial_puts((a[0] == 0x5A && a[4095] == (char)0xA5) ? " [rw ok]" : " [rw FAIL]");
		}
		kfree(a);
		kfree(b);
		serial_puts(" [freed]\n");
	}

	/* Allocate + initialise systemVitals (now the real vitals.c, not a static stub);
	 * the scheduler reads systemVitals->sysTicks, so this must run before any sched(). */
	{
		extern int vitals_init(void);
		extern int time_init(void);
		vitals_init();
		time_init(); /* boot wall-clock epoch from the CMOS RTC (else clock = 1970) */
	}

	/* SMP phase 1: enumerate CPUs from the ACPI MADT into the MI cpu_enum table
	 * (the physmap is up, so the ACPI tables in low RAM are readable via P2V). */
	x86_64_enum_cpus();

	/* SMP: start the application processors (INIT-SIPI-SIPI via x2APIC).  Each AP
	 * walks to long mode on the kernel PML4 and parks in a per-CPU idle.  The BSP's
	 * CR3 here is the kernel PML4 (no process has execve'd yet), which the APs adopt. */
	x86_64_smp_init();

	/* Phase 4a: PIC + PIT timer + interrupts. */
	pic_remap();
	pit_init(100); /* 100 Hz */
	__asm__ __volatile__("sti");
	serial_puts("PIC remapped (IRQ 32-47), PIT at 100 Hz, interrupts on.\n");
	{
		extern void x86_64_tsc_calibrate(void);
		x86_64_tsc_calibrate(); /* TSC clock source: uptime + lost-tick catch-up */
	}
	x86_64_lapic_timer_init(); /* the APs' own ticks need the TSC rate: arm them now */

	/* Verify the timer IRQ fires: print the first 3 one-second marks. */
	{
		u64 next = 100;
		int marks = 0;
		while (marks < 3)
		{
			if (timer_ticks() >= next)
			{
				serial_puts("  timer tick ");
				serial_putdec(timer_ticks());
				serial_puts(" (~");
				serial_putdec((timer_ticks() / 100));
				serial_puts("s)\n");
				next += 100;
				marks++;
			}
			__asm__ __volatile__("hlt"); /* wait for the next interrupt */
		}
	}

	/* Phase 4b-1: verify the raw register switch (cpu_switch.S) in isolation. */
	x86_64_ctx_test();

	/* Phase 4b-2: bring up the machine-independent scheduler over that switch.
	 * sched_init() creates task 0 (the kernel task); set_current() makes this
	 * boot context that task so sched()/switch_to have a valid "prev". */
	{
		extern int sched_init(void);
		extern kTask_t *taskList;
		extern void x86_64_sched_demo(void);

		u64 boot_cr3;

		sched_init();
		set_current(taskList);
		taskList->state = RUNNING;
		taskList->priority = QOS_DEFAULT; /* share the CPU at the default QoS */
		taskList->base_priority = QOS_DEFAULT;
		/* sched_init() builds the boot task without md_new_task, leaving md_cr3 = 0;
		 * record the boot PML4 so switch_to restores it when a user task exits back
		 * to this kernel context (the boot PML4 keeps the low identity that the MI
		 * ELF loader's direct frame access relies on — user PML4s do not). */
		__asm__ __volatile__("mov %%cr3, %0" : "=r"(boot_cr3));
		taskList->md.md_cr3 = boot_cr3;
		x86_64_sched_demo();
	}

	/* Phase 5b: run a real ring-3 process the scheduler dispatches, in its own
	 * per-process address space (supersedes the 5a one-shot enter/leave demo). */
	x86_64_proc_demo();

	/* Phase 5c: probe the virtio-blk-pci disk, then mount its FAT partition as the
	 * VFS root and list it — proof the block driver + buffer cache + FAT + VFS all
	 * work together (the foundation execve/init will load binaries through). */
	if (virtio_blk_init() == 0)
	{
		vfs_init();
		fat_init();      /* register the FAT driver with the VFS */
		ubfs_vfs_init(); /* register the UbixFS pool driver (before any pool mount) */
		devfs_init();    /* register devfs + queue /dev/{null,zero,tty,console,...} */
		procfs_init();   /* register procfs (/proc) */

		/* Wire COM1 into the VFS console fileops so login/shell stdin/stdout work. */
		x86_64_console_tty_init();

		/* Set up the pty pool + VT100 line-discipline engine (sys/posix/tty.c) so
		 * the graphical terminal (bin/views/term) can run a shell on a pty. */
		tty_init();

		/* Bring up the std-VGA linear framebuffer (for views/objGFX), like i386's
		 * VESA LFB.  sys_mapfb hands its physical BAR to the compositor. */
		x86_64_fb_init();

		/* Enable the PS/2 mouse on the 8042 aux channel (polled by sys_getmouse). */
		x86_64_mouse_init();

		/* Probe the virtio-net-pci NIC (lwIP is brought up over it just before the
		 * init handoff, once the scheduler can run the tcpip + RX threads). */
		x86_64_virtio_net_init();

		/* Probe the AC'97 audio controller and register /dev/audio (for aural). */
		x86_64_ac97_init();

		/* Prefer the UbixFS pool as root (parity with i386 K5/M3 + aarch64 K5/M4):
		 * the pool lives on its own MBR partition (type 0x9C) staged with the full
		 * world by mkimage.sh, mounted via the bcache raw vdev.  A bad/absent pool
		 * unwinds cleanly (initfs fails -> mountpoint freed), so we fall back to the
		 * FAT partition (vtblk0s1).  The dataset read can transiently miss on the very
		 * first cold reads, so retry a few times with a settle-spin (no scheduler
		 * yet) before giving up — the long-standing "works on the second boot" race. */
		int root_is_pool = 0;
		int pool_minor = x86_64_virtio_blk_pool_minor();
		if (pool_minor > 0)
		{
			int rc, mtry;
			ubfs_vfs_set_raw(1);
			rc = vfs_mount(1, pool_minor, 0, VFS_TYPE_UBIXFS, "/", "rw");
			for (mtry = 0; rc != 0 && mtry < 8; mtry++)
			{
				volatile int s;
				for (s = 0; s < 2000000; s++)
					; /* brief settle delay; no scheduler yet */
				rc = vfs_mount(1, pool_minor, 0, VFS_TYPE_UBIXFS, "/", "rw");
			}
			if (rc == 0)
			{
				fileDescriptor_t *probe = fopen("/bin/init", "r");
				if (probe != 0)
				{
					fclose(probe);
					root_is_pool = 1;
					serial_puts(
					    "vfs: mounted UbixFS pool root on vtblk0s3 (raw) — pool root live\n");
				}
				else
					serial_puts(
					    "ubixfs: pool is / but /bin/init missing — falling through to FAT\n");
			}
		}

		/* Partition 1 (vtblk0s1, major 1 / minor 1) is the FAT volume — the fallback
		 * root when the pool is unavailable. */
		if (root_is_pool || vfs_mount(1, 1, 0, VFS_TYPE_FAT, "/", "rw") == 0)
		{
			kDIR_t *d = vfs_opendir("/");
			if (!root_is_pool)
				serial_puts("vfs: mounted FAT root on vtblk0s1 (fallback)\n");
			serial_puts("vfs: readdir / :\n");
			if (d != 0)
			{
				struct kdirent e;
				int n = 0;
				while (vfs_readdir(d, &e) == 0 && n < 32)
				{
					serial_puts("  /");
					serial_puts(e.d_name);
					serial_puts("\n");
					n++;
				}
				vfs_closedir(d);
				serial_puts("vfs: root readable — disk-backed root works on x86_64.\n");
			}
			else
				serial_puts("vfs: opendir(/) failed\n");

			/* Mount devfs at /dev and procfs at /proc so the services + login have
			 * pseudo-devices (/dev/null, /dev/tty, /dev/console) and /proc.  Match
			 * aarch64's boot: the kernel mounts these, init need not. */
			if (vfs_mount(0, 0, 0, VFS_TYPE_DEVFS, "/dev", "rw") == 0)
				serial_puts("vfs: devfs mounted at /dev\n");
			else
				serial_puts("vfs: devfs mount FAILED\n");
			if (vfs_mount(0, 0, 0, VFS_TYPE_PROCFS, "/proc", "rw") == 0)
				serial_puts("vfs: procfs mounted at /proc\n");
			else
				serial_puts("vfs: procfs mount FAILED\n");

			/* Phase 5e FINAL: hand off to the disk-backed userland — exec /bin/init
			 * (PID 1) via the dynamic linker (ld-musl-x86_64.so.1), the same boot
			 * chain as i386/aarch64.  init starts the /etc/init.d services and the
			 * system console (views/login).  Never returns on success. */
			/* Bring up lwIP over the virtio-net NIC (tcpip thread + RX poll thread +
			 * DHCP).  The scheduler is up, so the threads it spawns will run; a no-op
			 * if no NIC was found. */
			x86_64_net_init();

			kprintf("\n--- disk-backed userland: exec /bin/init ---\n");
			x86_64_run_dynamic_init("/bin/init");
		}
		else
			serial_puts("vfs: FAT mount failed\n");
	}

	serial_puts("x86_64 Phase 4b-2 (generic scheduler) verified. Idle.\n");
	for (;;)
		__asm__ __volatile__("hlt");
}
