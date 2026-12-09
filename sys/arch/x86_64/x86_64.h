/*-
 * Copyright (c) 2002-2026 The UbixOS Project.  All rights reserved.
 *
 * x86-64 bring-up internal declarations.  Shared by the standalone bring-up
 * objects under boot/ and kern/ until the port reuses the generic kernel
 * headers.  Reached as "x86_64.h" (the build adds -Isys/arch/x86_64).
 */
#ifndef _X86_64_BRINGUP_H
#define _X86_64_BRINGUP_H

typedef unsigned char u8;
typedef unsigned short u16;
typedef unsigned int u32;
typedef unsigned long u64;

/* The kernel is linked at the higher half; a kernel-symbol VMA minus KERNBASE is
 * its physical (load) address.  Must match ldscript.x86_64 + start.S. */
#define KERNBASE 0xFFFFFFFF80000000UL
#define KERN_VIRT_TO_PHYS(v) ((u64)(v) - KERNBASE)

/* Physmap (direct map): start.S maps all RAM at PHYSMAP_BASE (PML4[256]), so the
 * kernel reaches any physical address as a pointer there — the replacement for the
 * low identity map once it is dropped (user space owns the low half).  P2V turns a
 * physical address into a kernel pointer; V2P recovers the physical address (e.g.
 * for a PTE or a device DMA address). */
#define PHYSMAP_BASE 0xFFFF800000000000UL
#define P2V(p) ((void *)((u64)(p) + PHYSMAP_BASE))
#define V2P(v) ((u64)(v) - PHYSMAP_BASE)

/* Port I/O (shared by the serial console + PIC/PIT). */
static inline void outb(u16 port, u8 val)
{
	__asm__ __volatile__("outb %0, %1" : : "a"(val), "Nd"(port));
}

static inline u8 inb(u16 port)
{
	u8 r;
	__asm__ __volatile__("inb %1, %0" : "=a"(r) : "Nd"(port));
	return r;
}

static inline void io_wait(void)
{
	outb(0x80, 0); /* write to an unused port — a short, portable I/O delay */
}

static inline void outw(u16 port, u16 val)
{
	__asm__ __volatile__("outw %0, %1" : : "a"(val), "Nd"(port));
}

static inline u16 inw(u16 port)
{
	u16 r;
	__asm__ __volatile__("inw %1, %0" : "=a"(r) : "Nd"(port));
	return r;
}

static inline void outl(u16 port, u32 val)
{
	__asm__ __volatile__("outl %0, %1" : : "a"(val), "Nd"(port));
}

static inline u32 inl(u16 port)
{
	u32 r;
	__asm__ __volatile__("inl %1, %0" : "=a"(r) : "Nd"(port));
	return r;
}

/* console.c — COM1 serial console (the bring-up console). */
void serial_init(void);
void serial_putc(char c);
void serial_puts(const char *s);
void serial_puthex(u64 v);
void serial_putdec(u64 v);
int serial_getc(void);           /* non-blocking COM1 read: byte, or -1 if none */
int serial_rx_ready(void);       /* non-zero if a received byte is waiting */
int serial_irq(void);            /* COM1 IRQ4 handler: drain the UART into the RX ring */
void serial_rx_irq_enable(void); /* switch COM1 receive from polling to IRQ4 */

/* dev/console_tty.c — wire COM1 into the VFS console fileops (login/shell tty). */
struct thread;
void x86_64_console_tty_init(void);              /* install g_console_ops + tty hooks */
void x86_64_console_rx_wake(void);               /* COM1 IRQ: wake readers waiting for input */
int x86_64_console_setup_fds(struct thread *td); /* fds 0/1/2 -> console for a task */

/* ksupport.c — register COM1 as a kconsole sink (so the real kprintf routes here). */
void x86_64_console_init(void);
int kprintf(const char *fmt, ...);

/* idt.c — 64-bit IDT + exception handling (Phase 2). */
void idt_init(void);
void idt_load(void);                    /* AP: adopt the shared IDT (lidt) */
void x86_64_ap_load_gdt_tss(u32 cpuid); /* AP: shared GDT + its own TSS + IDT */

/*
 * Trapframe pushed by the ISR stubs (isr.S): GP registers (r15 at the lowest
 * address), then vector + error code, then the CPU-pushed IRET frame.
 */
struct x86_64_trapframe
{
	u64 rax, rbx, rcx, rdx, rsi, rdi, rbp;
	u64 r8, r9, r10, r11, r12, r13, r14, r15;
	u64 vector, error;
	u64 rip, cs, rflags, rsp, ss;
};

void x86_64_exception(struct x86_64_trapframe *tf);

/* usermode.c — ring-3 GDT + TSS, per-process address spaces, syscalls (5a/5b). */
void x86_64_usermode_init(void);
u64 x86_64_ring0_stack_top(void);
void x86_64_map_user_page(u64 va, u64 phys, int writable);
void x86_64_map_user_page_to(u64 pml4_phys, u64 va, u64 phys, int writable);
u64 x86_64_create_user_space(void);
void x86_64_free_user_space(u64 pml4_phys);                     /* reclaim a user AS (execve teardown) */
void x86_64_map_user_page_cow(u64 pml4_phys, u64 va, u64 phys); /* fork COW share (RO) */
int x86_64_cow_fault(u64 pml4_phys, u64 va, int pid);           /* resolve a COW write fault */
void x86_64_tlb_shootdown(u64 pml4_phys, u64 va);               /* SMP: flush va on every CPU on this AS */
void x86_64_set_user_kstack(u64 top);
void x86_64_syscall_init(void); /* enable SYSCALL/SYSRET (STAR/LSTAR/SFMASK/EFER.SCE) */
void x86_64_syscall(struct x86_64_trapframe *tf);

/* syscall_md.c — mmap/brk return a 64-bit VA directly (td_retval is 32-bit), so
 * the syscall entry intercepts them.  See x86_64_syscall. */
u64 x86_64_user_mmap(u64 addr, u64 len, u64 prot, u64 flags, u64 fd, u64 off);
u64 x86_64_user_brk(u64 newbrk);

/* execfile.c — load an ELF64 + build the SysV initial stack (Phase 5e). */
u64 x86_64_build_user_image(const void *image, u64 *out_entry, u64 *out_usp);
void x86_64_exec_demo(const char *path);                 /* load + run a real on-disk static ELF64 */
void x86_64_run_dynamic_init(const char *path);          /* exec /bin/init via ld-musl, then idle (no return) */
void x86_64_native_syscall(struct x86_64_trapframe *tf); /* int $0x81 — UbixOS-native ABI (MPI, ubix_api) */

/* fork.c — fork(2): copy address space + trapframe (Phase 5e). */
long x86_64_fork(struct x86_64_trapframe *parent_tf);
long x86_64_rfork(struct x86_64_trapframe *parent_tf); /* rfork(RFMEM): thread create, shares the AS */
long x86_64_clone(struct x86_64_trapframe *parent_tf); /* clone (posix_spawn): COW-copies the AS, new stack */
void x86_64_user_demo(void);                           /* 5a one-shot (kept; superseded by proc_demo) */
void x86_64_proc_demo(void);                           /* 5b scheduled ring-3 process */
void x86_64_elf_demo(void);                            /* 5d-C: load a synthesized ELF64 via the MI loader */

/* userentry.S — ring-3 entry primitives. */
void x86_64_enter_user(u64 user_rip, u64 user_rsp); /* coroutine (5a one-shot) */
void x86_64_leave_user(void);
void x86_64_iret_to_user(u64 user_rip, u64 user_rsp); /* bare IRETQ (scheduled tasks) */

/* dev/vga_fb.c — Bochs/std-VGA linear framebuffer (desktop display, like i386 VESA). */
int x86_64_fb_init(void);
void x86_64_fb_present(void);

/* dev/input.c — PS/2 mouse (8042 aux channel) bring-up; sys_getmouse polls it. */
void x86_64_mouse_init(void);

/* dev/virtio_net.c + net/virtio_netif.c — virtio-net NIC + lwIP bring-up. */
int x86_64_virtio_net_init(void); /* probe the virtio-net-pci device */
int x86_64_net_init(void);        /* start lwIP (tcpip thread + DHCP) over it */

/* dev/ac97.c — Intel AC'97 audio; registers /dev/audio (major 20). */
int x86_64_ac97_init(void);

/* kern/madt.c — ACPI MADT CPU enumeration into the MI cpu_enum table (SMP phase 1). */
void x86_64_enum_cpus(void);

/* kern/smp.c — start the application processors (INIT-SIPI-SIPI via x2APIC). */
int x86_64_smp_init(void);
void x86_64_ap_entry(u32 cpuid); /* AP 64-bit entry from ap_trampoline.S */

/* dev/virtio_blk.c — virtio-blk over legacy virtio-pci (Phase 5c). */
struct ubx_device;
int virtio_blk_init(void);
int virtio_blk_read(struct ubx_device *dev, u32 lba, u32 count, void *buf);
int virtio_blk_write(struct ubx_device *dev, u32 lba, u32 count, void *buf);
int x86_64_virtio_blk_pool_minor(void); /* minor of the MBR UbixFS pool (0x9C), or -1 */

/* vmm/vmm_machdep.c — physical page allocator setup (Phase 3). */
void x86_64_mem_init(u32 boot_magic, u32 boot_info); /* RAM from the PVH e820 / UEFI memory map */
struct ubix_bootinfo;
extern struct ubix_bootinfo g_x86_64_bootinfo; /* UEFI loader hand-off (valid if g_x86_64_have_bootinfo) */
extern int g_x86_64_have_bootinfo;

/* irq.c — 8259 PIC + PIT timer + IRQ dispatch (Phase 4a). */
void pic_remap(void);
void pit_init(unsigned hz);
void irq_eoi(unsigned vector);
void irq_unmask(unsigned irq);   /* unmask one PIC line (0..15) */
int x86_64_irq(unsigned vector); /* called from the common ISR path for vec >= 32; 1 if timer tick */
u64 timer_ticks(void);
u64 x86_64_tsc_hz(void);            /* calibrated TSC ticks/second (0 = uncalibrated) */
u64 x86_64_rdtsc(void);             /* raw TSC read */
int x86_64_lapic_timer_start(void); /* smp.c: arm this AP's 100 Hz LAPIC tick (0 = rate unknown) */
void x86_64_lapic_timer_init(void); /* smp.c: BSP measures the LAPIC rate, APs then arm */
void x86_64_lapic_eoi(void);        /* smp.c: x2APIC end-of-interrupt */
#define APIC_TIMER_VECTOR 0xFB      /* per-AP LAPIC timer tick (isr_apictimer) */

/* boot/main.c — the 64-bit C entry (called from start.S). */
void kmain_x86_64(u32 mb_magic, u32 mb_info);

/* cpu_switch.S — register-level context switch (Phase 4b). */
void x86_64_ctx_switch(u64 *save_rsp, u64 next_rsp);

/* ctxtest.c — verify the context switch (bring-up demo, Phase 4b). */
void x86_64_ctx_test(void);

#endif /* _X86_64_BRINGUP_H */
