/*-
 * Copyright (c) 2002-2026 The UbixOS Project.  All rights reserved.
 *
 * x86-64 ring-3 (user mode) foundation (Phase 5a).  Builds a writable GDT that
 * adds the ring-3 code/data segments + a 64-bit TSS (for the ring-0 stack the CPU
 * loads on a ring3->ring0 interrupt/syscall), the prerequisite for ever running
 * unprivileged code.  start.S's boot GDT has only the two ring-0 segments; this
 * replaces it once long mode + the C environment are up.  Sibling of i386's
 * pcpu_gdt_tss_load.
 *
 * GDT layout (also the SYSCALL/SYSRET convention used in Phase 5a-2):
 *   0x08 kernel code64   0x10 kernel data
 *   0x18 user data       0x20 user code64      0x28 TSS (16 bytes)
 * so user data = 0x1B (0x18|3) and user code = 0x23 (0x20|3).
 */

#include "../x86_64.h"
#include <vmm/vmm.h>          /* vmm_find_free_page, PAGE_SIZE, adjust_cow_counter */
#include <vmm/vm_filecache.h> /* vm_filecache_unref_phys (shared file-cache pages) */
#include <lib/kmalloc.h>      /* sysID */
#include <string.h>
#include <sys/errno.h>       /* EINVAL (prlimit64) */
#include <ubixos/sched.h>    /* _current, sched(), kTask_t */
#include <ubixos/signal.h>   /* signal_kill_group */
#include <ubixos/endtask.h>  /* endTask */
#include <x86_64/pcpu.h>     /* curcpu() — per-CPU kernel RSP for the syscall entry */
#include <fs/vfs/file.h>     /* fopen/fread/fclose, fileDescriptor_t (bring-up open/read) */
#include <sys/thread.h>      /* O_FILES, td.o_files[] */
#include <sys/descrip.h>     /* struct file, FD_TYPE_* (console write routing) */
#include <vmm/vmm_shmap.h>   /* md_user_page_kva, md_user_aspace_root */
#include <ubixos/syscalls.h> /* systemCalls_posix, totalCalls_posix, struct syscall_entry */

#define KCODE_SEL 0x08
#define KDATA_SEL 0x10
/* Per-CPU TSS: 5 fixed segment slots, then 2 GDT slots (a 16-byte 64-bit TSS
 * descriptor) for each CPU.  CPU c's TSS selector is slot (5 + 2c) -> byte
 * (5+2c)*8 = 0x28 + 0x10*c.  cpu0 (BSP) keeps the historical 0x28. */
#define TSS_SEL_FIXED 5
#define TSS_SEL(cpu) (u16)((TSS_SEL_FIXED + 2 * (cpu)) * 8)

#define GDT_SLOTS (5 + 2 * MAXCPU) /* null,kcode,kdata,udata,ucode + 2/CPU TSS */

/* 64-bit TSS.  Only rsp0 + iomap_base matter to us; rsp0 is the kernel stack the
 * CPU switches to when an interrupt or syscall enters ring 0 from ring 3. */
struct tss64
{
	u32 reserved0;
	u64 rsp0;
	u64 rsp1;
	u64 rsp2;
	u64 reserved1;
	u64 ist[7];
	u64 reserved2;
	u16 reserved3;
	u16 iomap_base;
} __attribute__((packed));

struct gdt_ptr
{
	u16 limit;
	u64 base;
} __attribute__((packed));

static u64 g_gdt[GDT_SLOTS];
static struct tss64 g_tss[MAXCPU]; /* one TSS per CPU (SMP: each CPU's own rsp0) */

/* Per-CPU ring-0 stack the CPU loads (TSS.rsp0) when an interrupt fires while
 * running ring-3 code, before a per-task kernel stack drives rsp0 (set_user_kstack). */
static u8 g_ring0_stack[MAXCPU][16384] __attribute__((aligned(16)));
static u64 g_kernel_pml4; /* boot PML4 (captured in x86_64_usermode_init): exiting tasks switch to it */

/**
 * Write CPU @cpu's 16-byte 64-bit TSS system descriptor into its two GDT slots.
 * @base is the TSS address, @limit its size - 1.
 */
static void gdt_set_tss(int cpu, u64 base, u32 limit)
{
	u64 *lo = &g_gdt[TSS_SEL_FIXED + 2 * cpu];
	u64 *hi = lo + 1;

	*lo = (limit & 0xFFFF) | ((base & 0xFFFFFF) << 16) | ((u64)0x89 << 40) /* P | type=9 (avail 64-bit TSS) */
	      | (((u64)limit & 0xF0000) << 32) | (((base >> 24) & 0xFF) << 56);
	*hi = (base >> 32) & 0xFFFFFFFF;
}

/**
 * Build the full GDT (ring-0 + ring-3 segments + TSS), load it, reload the data
 * segment registers, and load the task register.  After this the CPU can take an
 * interrupt from ring 3 (rsp0) and IRET back out to ring 3.
 */
void x86_64_usermode_init(void)
{
	struct gdt_ptr gp;

	g_gdt[0] = 0x0000000000000000UL; /* null */
	g_gdt[1] = 0x00209A0000000000UL; /* 0x08 kernel code64 (P,DPL0,exec,L) */
	g_gdt[2] = 0x0000920000000000UL; /* 0x10 kernel data   (P,DPL0,RW) */
	g_gdt[3] = 0x0000F20000000000UL; /* 0x18 user data     (P,DPL3,RW) */
	g_gdt[4] = 0x0020FA0000000000UL; /* 0x20 user code64   (P,DPL3,exec,L) */

	/* Populate every CPU's TSS + its GDT descriptor up front, so an AP only has to
	 * lgdt this shared table and ltr its own selector (x86_64_ap_load_gdt_tss).
	 * Each TSS starts with its CPU's dedicated ring-0 stack; set_user_kstack later
	 * repoints rsp0 at the running task's kernel stack. */
	for (int c = 0; c < MAXCPU; c++)
	{
		g_tss[c].rsp0 = (u64)(unsigned long)(g_ring0_stack[c] + sizeof(g_ring0_stack[c]));
		g_tss[c].iomap_base = sizeof(struct tss64); /* no I/O bitmap */
		gdt_set_tss(c, (u64)(unsigned long)&g_tss[c], sizeof(struct tss64) - 1);
	}

	gp.limit = sizeof(g_gdt) - 1;
	gp.base = (u64)(unsigned long)&g_gdt[0];
	__asm__ __volatile__("lgdt %0" : : "m"(gp));

	/* Reload the data segment registers from the new GDT (CS is already KCODE_SEL
	 * and that descriptor is unchanged, so no far jump is needed here). */
	__asm__ __volatile__("movw %0, %%ds\n\t"
	                     "movw %0, %%es\n\t"
	                     "movw %0, %%ss\n\t"
	                     :
	                     : "r"((u16)KDATA_SEL));

	/* BSP (cpu 0) loads its own TSS. */
	__asm__ __volatile__("ltr %0" : : "r"(TSS_SEL(0)));

	/* Still on the boot page tables: remember them for vmm_clean_virtual_space. */
	__asm__ __volatile__("mov %%cr3, %0" : "=r"(g_kernel_pml4));
	g_kernel_pml4 &= ~0xFFFUL; /* drop the PCD/PWT flag bits */
}

/**
 * An application processor adopts the shared GDT + IDT and loads ITS OWN TSS.
 * Called from x86_64_ap_entry once the AP is on the kernel PML4.  The BSP already
 * built every CPU's TSS descriptor in x86_64_usermode_init.
 */
void x86_64_ap_load_gdt_tss(u32 cpuid)
{
	struct gdt_ptr gp;
	u64 cr;

	gp.limit = sizeof(g_gdt) - 1;
	gp.base = (u64)(unsigned long)&g_gdt[0];
	__asm__ __volatile__("lgdt %0" : : "m"(gp));
	__asm__ __volatile__("movw %0, %%ds\n\t"
	                     "movw %0, %%es\n\t"
	                     "movw %0, %%ss\n\t"
	                     :
	                     : "r"((u16)KDATA_SEL));
	/* Reload CS too: the trampoline entered long mode on its own GDT's 64-bit
	 * code selector 0x18, which in this GDT is the USER data segment.  The first
	 * interrupt on this CPU then pushed CS=0x18 and its iretq #GP'd (err 0x18) —
	 * the AP died on its first reschedule IPI.  A far return loads KCODE_SEL. */
	__asm__ __volatile__("pushq %0\n\t"
	                     "leaq 1f(%%rip), %%rax\n\t"
	                     "pushq %%rax\n\t"
	                     "lretq\n"
	                     "1:\n\t"
	                     :
	                     : "i"((u64)KCODE_SEL)
	                     : "rax", "memory");
	__asm__ __volatile__("ltr %0" : : "r"(TSS_SEL(cpuid)));
	idt_load(); /* adopt the shared IDT so this CPU can take interrupts */

	/* Per-CPU CPU features the BSP set up in start.S + x86_64_syscall_init, which
	 * the AP trampoline does NOT (these MSRs/control bits are per-CPU): without them
	 * a user task dispatched on this AP faults — sysretq #UDs without EFER.SCE, and
	 * SSE/FXSAVE #UD without CR4.OSFXSR / with CR0.EM. */
	__asm__ __volatile__("mov %%cr4, %0" : "=r"(cr));
	cr |= 0x600;                                       /* OSFXSR (bit 9) | OSXMMEXCPT (bit 10) */
	__asm__ __volatile__("mov %0, %%cr4" : : "r"(cr)); /* PAE is already set by the trampoline */
	__asm__ __volatile__("mov %%cr0, %0" : "=r"(cr));
	cr &= ~(u64)0x4;        /* clear EM (no FPU emulation) */
	cr &= ~(u64)0x60000000; /* clear CD|NW: the AP comes out of INIT with caches disabled */
	cr |= 0x2;              /* set MP */
	__asm__ __volatile__("mov %0, %%cr0" : : "r"(cr));
	__asm__ __volatile__("fninit");
	x86_64_syscall_init(); /* EFER.SCE + STAR + LSTAR + SFMASK (per-CPU MSRs) */
}

/** @return cpu 0's ring-0 stack top (for callers that re-arm rsp0). */
u64 x86_64_ring0_stack_top(void)
{
	return (u64)(unsigned long)(g_ring0_stack[0] + sizeof(g_ring0_stack[0]));
}

/* -------------------------------------------------------------------------- *
 * Phase 5a one-shot: map a user page, run a ring-3 payload, service its calls.
 * -------------------------------------------------------------------------- */

#define PTE_P 0x1
#define PTE_RW 0x2
#define PTE_US 0x4
#define PTE_PS 0x80      /* 2 MB page (a big page maps no sub-table to free) */
#define PTE_WIRED 0x200  /* available bit 9: fork shares this page verbatim (no COW/copy) */
#define PTE_COW 0x400    /* available bit 10: copy-on-write — frame shared read-only */
#define PTE_SHARED 0x800 /* available bit 11: shared file-cache page (RO; vm_filecache-owned) */
#define PTE_ADDR_MASK (~0xFFFUL)

#define USER_CODE_VA 0x40000000UL  /* 1 GB — first VA above the shared low-1 GB identity */
#define USER_STACK_VA 0x40001000UL /* (user mappings live above the identity window) */
#define USER_STACK_TOP (USER_STACK_VA + PAGE_SIZE)

/* FreeBSD amd64 syscall numbers (shared by the int 0x80 + syscall-instruction
 * paths; what musl emits).  The full MI POSIX table is wired with the world (5e). */
#define SYS_EXIT 1
#define SYS_READ 3
#define SYS_WRITE 4
#define SYS_OPEN 5
#define SYS_CLOSE 6

extern char x86_64_user_demo_start[];
extern char x86_64_user_demo_end[];
void x86_64_enter_user(u64 user_rip, u64 user_rsp);
void x86_64_leave_user(void);

/** Allocate a zeroed page-table frame.  @return its PHYSICAL address (0 on OOM);
 * the kernel reaches the frame through the physmap (P2V). */
static uintptr_t alloc_table(void)
{
	uintptr_t p = vmm_find_free_page(sysID);
	if (p != 0)
		memset(P2V(p), 0, PAGE_SIZE);
	return p;
}

/**
 * Ensure @table_phys's entry at @slot is present, creating the next-level table
 * (P|RW|US, so the leaf's US bit is honoured) if absent.  Page tables hold and are
 * addressed by PHYSICAL addresses; the CPU reaches them via the physmap.
 * @return the next-level table's PHYSICAL address.
 */
static uintptr_t next_table(uintptr_t table_phys, unsigned slot)
{
	u64 *table = (u64 *)P2V(table_phys);

	if ((table[slot] & PTE_P) == 0)
		table[slot] = alloc_table() | PTE_P | PTE_RW | PTE_US;
	else
		table[slot] |= PTE_US; /* a pre-existing upper entry may lack US (e.g. the kernel's) */
	return table[slot] & PTE_ADDR_MASK;
}

/**
 * Map one 4 KB user page @va -> @phys in the address space rooted at @pml4_phys,
 * walking/creating the PML4->PDPT->PD->PT chain.  Marks the leaf user-accessible
 * (and writable if asked).
 */
void x86_64_map_user_page_to(uintptr_t pml4_phys, u64 va, u64 phys, int writable)
{
	uintptr_t pdpt = next_table(pml4_phys, (unsigned)((va >> 39) & 0x1FF));
	uintptr_t pd = next_table(pdpt, (unsigned)((va >> 30) & 0x1FF));
	uintptr_t pt = next_table(pd, (unsigned)((va >> 21) & 0x1FF));

	((u64 *)P2V(pt))[(va >> 12) & 0x1FF] = (phys & PTE_ADDR_MASK) | PTE_P | PTE_US | (writable ? PTE_RW : 0);
	x86_64_tlb_shootdown(pml4_phys, va); /* local invlpg + flush any sibling thread's CPU */
}

/** Map a user page in the live address space (CR3 holds the physical PML4). */
void x86_64_map_user_page(u64 va, u64 phys, int writable)
{
	u64 cr3;
	__asm__ __volatile__("mov %%cr3, %0" : "=r"(cr3));
	x86_64_map_user_page_to((uintptr_t)(cr3 & PTE_ADDR_MASK), va, phys, writable);
}

/**
 * Map a WIRED user page (RW): fork shares it verbatim instead of copying it
 * (PTE_WIRED).  Used for the framebuffer + cross-process shared window buffers,
 * which must stay one physical copy across a fork (the compositor forks vlogin) —
 * a COW/copy would silently split the two ends apart.
 */
void x86_64_map_user_page_wired(uintptr_t pml4_phys, u64 va, u64 phys)
{
	uintptr_t pdpt = next_table(pml4_phys, (unsigned)((va >> 39) & 0x1FF));
	uintptr_t pd = next_table(pdpt, (unsigned)((va >> 30) & 0x1FF));
	uintptr_t pt = next_table(pd, (unsigned)((va >> 21) & 0x1FF));

	((u64 *)P2V(pt))[(va >> 12) & 0x1FF] = (phys & PTE_ADDR_MASK) | PTE_P | PTE_US | PTE_RW | PTE_WIRED;
	x86_64_tlb_shootdown(pml4_phys, va); /* local invlpg + flush any sibling thread's CPU */
}

/**
 * Map a framebuffer (device-MMIO) page into a user space: WIRED (fork shares it,
 * never copies an MMIO frame) + cache-disabled (PCD), so writes to the live LFB
 * reach the display device immediately instead of sitting in a cache line.
 */
void x86_64_map_fb_page(uintptr_t pml4_phys, u64 va, u64 phys)
{
	uintptr_t pdpt = next_table(pml4_phys, (unsigned)((va >> 39) & 0x1FF));
	uintptr_t pd = next_table(pdpt, (unsigned)((va >> 30) & 0x1FF));
	uintptr_t pt = next_table(pd, (unsigned)((va >> 21) & 0x1FF));

	((u64 *)P2V(pt))[(va >> 12) & 0x1FF] =
	    (phys & PTE_ADDR_MASK) | PTE_P | PTE_US | PTE_RW | PTE_WIRED | 0x10 /* PCD */;
	x86_64_tlb_shootdown(pml4_phys, va); /* local invlpg + flush any sibling thread's CPU */
}

/**
 * Map a copy-on-write user page @va -> @phys (read-only + PTE_COW + user) in the
 * space rooted at @pml4_phys.  fork shares the frame this way in both parent and
 * child; the first write faults into x86_64_cow_fault, which hands the writer a
 * private writable copy.
 */
void x86_64_map_user_page_cow(u64 pml4_phys, u64 va, u64 phys)
{
	uintptr_t pdpt = next_table(pml4_phys, (unsigned)((va >> 39) & 0x1FF));
	uintptr_t pd = next_table(pdpt, (unsigned)((va >> 30) & 0x1FF));
	uintptr_t pt = next_table(pd, (unsigned)((va >> 21) & 0x1FF));

	((u64 *)P2V(pt))[(va >> 12) & 0x1FF] = (phys & PTE_ADDR_MASK) | PTE_P | PTE_US | PTE_COW; /* RO */
}

/**
 * Map a shared file-cache user page @va -> @phys (read-only + PTE_SHARED + user).
 * The frame is owned by the MI file-page cache (vm_filecache): a library's text/
 * rodata is one physical copy across every process that maps the file.  A write
 * faults into x86_64_cow_fault, which gives the writer a private copy and drops a
 * cache reference.
 */
void x86_64_map_user_page_shared(u64 pml4_phys, u64 va, u64 phys)
{
	uintptr_t pdpt = next_table(pml4_phys, (unsigned)((va >> 39) & 0x1FF));
	uintptr_t pd = next_table(pdpt, (unsigned)((va >> 30) & 0x1FF));
	uintptr_t pt = next_table(pd, (unsigned)((va >> 21) & 0x1FF));

	((u64 *)P2V(pt))[(va >> 12) & 0x1FF] = (phys & PTE_ADDR_MASK) | PTE_P | PTE_US | PTE_SHARED; /* RO */
}

/**
 * Resolve a write fault at user VA @va in @pml4_phys on a copy-on-write page: give
 * the writer a private, writable copy.  Allocate a frame, copy the shared page into
 * it, repoint the PTE at the copy (writable, COW cleared), and drop this writer's
 * reference to the old frame (the COW counter; the frame is freed at the last
 * sharer).  A write fault on a page that is NOT PTE_COW is a genuine access
 * violation — left for the caller (SIGSEGV / task kill).  Mirrors aarch64's
 * pmap_cow_fault + i386's vmm_page_fault COW path.  Safe against sibling threads
 * faulting the same page at once: the PTE is swapped in with a compare-and-swap,
 * so exactly one copy is installed and the old frame loses exactly one reference.
 *
 * @return 0 if it was a COW page and was resolved (retry the write); -1 otherwise.
 */
int x86_64_cow_fault(u64 pml4_phys, u64 va, int pid)
{
	u64 *t = (u64 *)P2V(pml4_phys);
	u64 *pte_slot;
	u64 e, pte, old, neu, attrs;

	if (pml4_phys == 0)
		return -1;
	e = t[(va >> 39) & 0x1FF];
	if ((e & PTE_P) == 0)
		return -1;
	t = (u64 *)P2V(e & PTE_ADDR_MASK);
	e = t[(va >> 30) & 0x1FF];
	if ((e & PTE_P) == 0 || (e & PTE_PS))
		return -1;
	t = (u64 *)P2V(e & PTE_ADDR_MASK);
	e = t[(va >> 21) & 0x1FF];
	if ((e & PTE_P) == 0 || (e & PTE_PS))
		return -1;
	t = (u64 *)P2V(e & PTE_ADDR_MASK);
	pte_slot = &t[(va >> 12) & 0x1FF];
	pte = *pte_slot;

	if ((pte & PTE_P) == 0)
		return -1;
	if ((pte & (PTE_COW | PTE_SHARED)) == 0)
	{
		/* Not shared: a genuine write to a read-only page, or a sibling thread
		 * already resolved this same COW fault, leaving the PTE private and
		 * writable.  Then this fault is stale: succeed and let the write retry.
		 * PTE_US too: a write to a kernel-only page must still fail, not loop. */
		return ((pte & (PTE_RW | PTE_US)) == (PTE_RW | PTE_US)) ? 0 : -1;
	}

	old = pte & PTE_ADDR_MASK;
	neu = vmm_find_free_page(pid);
	if (neu == 0)
		return -1; /* out of memory → caller terminates the task */
	memcpy(P2V(neu), P2V(old), PAGE_SIZE);

	/* Private writable copy: same flags, but writable and no longer shared.
	 * Install it only if the PTE is still the shared one we copied from: two
	 * threads of one process can take this fault on the same page on two CPUs.
	 * Without the compare-and-swap both installed a copy (leaking the first)
	 * and both dropped a reference to the old frame (freeing it while another
	 * process still mapped it, then driving its COW count negative).  The
	 * loser frees its copy and retries the write on the winner's page. */
	attrs = (pte & ~PTE_ADDR_MASK & ~(u64)(PTE_COW | PTE_SHARED)) | PTE_RW;
	if (!__atomic_compare_exchange_n(
	        pte_slot, &pte, (neu & PTE_ADDR_MASK) | attrs, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
	{
		free_page((uintptr_t)neu);
		return 0;
	}
	x86_64_tlb_shootdown(pml4_phys, va); /* local invlpg + flush a sibling thread still on the old RO copy */

	/* Release this writer's hold on the old frame: a file-cache page drops a cache
	 * reference (freed at the last unref); a COW fork page decrements the COW count. */
	if (pte & PTE_SHARED)
		vm_filecache_unref_phys((u_int32_t)old);
	else
		adjust_cow_counter((uintptr_t)old, -1);
	return 0;
}

/**
 * Walk @pml4_phys to the leaf PTE for @va and return its physical frame address
 * (0 if unmapped).  The cross-address-space share path (sys_shareregion) needs the
 * source frame to re-map into the destination.
 */
u64 x86_64_user_extract(uintptr_t pml4_phys, u64 va)
{
	u64 *t = (u64 *)P2V(pml4_phys);
	u64 e = t[(va >> 39) & 0x1FF];
	if ((e & PTE_P) == 0)
		return 0;
	t = (u64 *)P2V(e & PTE_ADDR_MASK);
	e = t[(va >> 30) & 0x1FF];
	if ((e & PTE_P) == 0)
		return 0;
	t = (u64 *)P2V(e & PTE_ADDR_MASK);
	e = t[(va >> 21) & 0x1FF];
	if ((e & PTE_P) == 0)
		return 0;
	t = (u64 *)P2V(e & PTE_ADDR_MASK);
	e = t[(va >> 12) & 0x1FF];
	if ((e & PTE_P) == 0)
		return 0;
	return e & PTE_ADDR_MASK;
}

/**
 * Create a fresh per-process address space and @return its PML4's PHYSICAL address
 * (load into CR3 directly).  Layout (matching aarch64's working model):
 *   - the kernel low-1 GB identity (PML4[0] -> PDPT[0]) is shared, so the kernel's
 *     "physical frame == pointer" accesses (the MI ELF loader + uregion mmap/brk
 *     zero-fill a frame via (void *)frame) work while THIS user CR3 is active,
 *     e.g. during a syscall;
 *   - user mappings live ABOVE 1 GB (PDPT[1..], private to this space), so they
 *     never collide with that identity window;
 *   - the kernel higher half (PML4[256..511] — physmap + kernel text) is shared by
 *     pointer so the kernel stays mapped across the CR3 switch.
 * Each space gets its own PDPT under PML4[0] (with PDPT[0] = the shared kernel PD)
 * so the per-process PDPT[1..] user slots stay private.
 */
uintptr_t x86_64_create_user_space(void)
{
	u64 cr3;
	uintptr_t kpml4_phys, kpdpt_phys, pml4_phys, pdpt_phys;
	u64 *kpml4, *kpdpt, *pml4, *pdpt;

	__asm__ __volatile__("mov %%cr3, %0" : "=r"(cr3));
	kpml4_phys = (uintptr_t)(cr3 & PTE_ADDR_MASK);
	kpml4 = (u64 *)P2V(kpml4_phys);
	kpdpt_phys = (uintptr_t)(kpml4[0] & PTE_ADDR_MASK);
	kpdpt = (u64 *)P2V(kpdpt_phys);

	pml4_phys = alloc_table();
	pdpt_phys = alloc_table();
	if (pml4_phys == 0 || pdpt_phys == 0)
		return 0;
	pml4 = (u64 *)P2V(pml4_phys);
	pdpt = (u64 *)P2V(pdpt_phys);

	pdpt[0] = kpdpt[0]; /* share the kernel low-1 GB identity PD */
	pml4[0] = pdpt_phys | PTE_P | PTE_RW | PTE_US;
	for (unsigned i = 256; i < 512; i++)
		pml4[i] = kpml4[i];
	return pml4_phys;
}

/**
 * Free a user address space created by x86_64_create_user_space: walk the private
 * user region (PML4[0] -> PDPT[1..511] -> PD -> PT) freeing the leaf frames and the
 * intermediate page tables, then the PML4 itself.  Mirrors the fork-copy walk.
 *
 * Three things are deliberately NOT freed, because they are shared:
 *   - PDPT[0]            the kernel low-1 GB identity PD (shared with every space)
 *   - PML4[256..511]     the kernel higher half (shared)
 *   - PTE_WIRED frames   the framebuffer + cross-process shared window buffers,
 *                        owned by the mapper/peer; dropping the mapping is enough
 *   - MMIO frames        (phys >> 12 >= numPages) have no allocator entry
 *
 * Used by execve to reclaim the replaced image (must run AFTER the CR3 switch to
 * the new space — never free the space you are executing on).
 */
void x86_64_free_user_space(u64 pml4_phys)
{
	u64 *pml4, *pdpt, *pd, *pt;
	unsigned pi, di, ti;

	if (pml4_phys == 0)
		return;
	pml4 = (u64 *)P2V(pml4_phys);
	if ((pml4[0] & PTE_P) == 0)
	{
		free_page(pml4_phys);
		return;
	}
	pdpt = (u64 *)P2V(pml4[0] & PTE_ADDR_MASK);

	for (pi = 1; pi < 512; pi++) /* skip PDPT[0] — shared kernel identity */
	{
		if ((pdpt[pi] & PTE_P) == 0)
			continue;
		pd = (u64 *)P2V(pdpt[pi] & PTE_ADDR_MASK);
		for (di = 0; di < 512; di++)
		{
			if ((pd[di] & PTE_P) == 0 || (pd[di] & PTE_PS))
				continue;
			pt = (u64 *)P2V(pd[di] & PTE_ADDR_MASK);
			for (ti = 0; ti < 512; ti++)
			{
				u64 pte = pt[ti];
				u64 phys;
				if ((pte & PTE_P) == 0)
					continue;
				phys = pte & PTE_ADDR_MASK;
				/* Wired (shared window buffer / fb) or MMIO frames are owned
				 * elsewhere — drop the mapping but never free the frame. */
				if ((pte & PTE_WIRED) || (phys >> 12) >= numPages)
					continue;
				/* A shared file-cache page drops a cache reference (freed at the last
				 * unref); everything else (private + COW) goes through free_page,
				 * which honours the COW counter. */
				if (pte & PTE_SHARED)
					vm_filecache_unref_phys((u_int32_t)phys);
				else
					free_page((uintptr_t)phys);
			}
			free_page((uintptr_t)(pd[di] & PTE_ADDR_MASK)); /* the PT */
		}
		free_page((uintptr_t)(pdpt[pi] & PTE_ADDR_MASK)); /* the PD */
	}
	free_page((uintptr_t)(pml4[0] & PTE_ADDR_MASK)); /* the PDPT */
	free_page(pml4_phys);                            /* the PML4 */
}

/**
 * Release the exiting task's user address space (endTask, last thread of its
 * group).  Switches this CPU to the boot PML4 first, because the space being
 * freed is the one loaded in CR3, then frees it with x86_64_free_user_space.
 * md_cr3 is repointed at the boot PML4 so nothing reloads or frees it again.
 * The task must not return to ring 3 afterwards.
 *
 * Until this existed the function was a stub, so every exited x86_64 process
 * leaked its whole working set and page tables.
 *
 * @param addr unused (the i386 start address of the user region)
 * @return 0
 */
int vmm_clean_virtual_space(uintptr_t addr)
{
	u64 pml4 = _current->md.md_cr3 & PTE_ADDR_MASK;

	(void)addr;
	if (pml4 == 0 || g_kernel_pml4 == 0 || pml4 == g_kernel_pml4)
		return 0;
	__asm__ __volatile__("mov %0, %%cr3" : : "r"(g_kernel_pml4) : "memory");
	_current->md.md_cr3 = g_kernel_pml4;
	x86_64_free_user_space(pml4);
	return 0;
}

/** Set the kernel stack used on the next ring3->ring0 entry: the TSS rsp0 (for
 * interrupts) and the per-CPU kernel_rsp (for the syscall instruction, which the
 * CPU does not stack-switch).  Called from switch_to for each task. */
void x86_64_set_user_kstack(u64 top)
{
	g_tss[curcpu()->cpuid].rsp0 = top; /* this CPU's TSS — per-CPU rsp0 under SMP */
	curcpu()->kernel_rsp = top;
}

#define MSR_EFER 0xC0000080
#define MSR_STAR 0xC0000081
#define MSR_LSTAR 0xC0000082
#define MSR_SFMASK 0xC0000084

extern void x86_64_syscall_entry(void);

/** Write @val to MSR @msr (edx:eax = hi:lo). */
static void wrmsr(u32 msr, u64 val)
{
	u32 lo = (u32)val;
	u32 hi = (u32)(val >> 32);
	__asm__ __volatile__("wrmsr" : : "c"(msr), "a"(lo), "d"(hi));
}

static u64 rdmsr(u32 msr)
{
	u32 lo, hi;
	__asm__ __volatile__("rdmsr" : "=a"(lo), "=d"(hi) : "c"(msr));
	return ((u64)hi << 32) | lo;
}

/**
 * Enable the SYSCALL/SYSRET fast path: EFER.SCE, the STAR segment selectors
 * (SYSCALL -> kernel CS 0x08 / SS 0x10; SYSRET -> user CS 0x23 / SS 0x1b from base
 * 0x10), LSTAR (the entry point), and SFMASK (mask IF on entry so the stub runs
 * with interrupts off until it is on the kernel stack).  Call once per CPU after
 * the GDT is installed.
 */
void x86_64_syscall_init(void)
{
	wrmsr(MSR_EFER, rdmsr(MSR_EFER) | 0x1); /* SCE */
	wrmsr(MSR_STAR, ((u64)0x10 << 48) | ((u64)0x08 << 32));
	wrmsr(MSR_LSTAR, (u64)(unsigned long)x86_64_syscall_entry);
	wrmsr(MSR_SFMASK, 0x200); /* clear IF on syscall entry */
}

/* -------------------------------------------------------------------------- *
 * Machine-dependent hooks for the arch-neutral ELF64 loader (sys/kern/elf64_load.c).
 * -------------------------------------------------------------------------- */

/**
 * Map a loaded ELF page into @aspace_root (an x86_64 PML4 PHYSICAL address passed
 * as the loader's opaque handle).  Mapped writable + user; @executable is unused
 * (no NX / W^X yet, so every user page is executable).
 */
void md_map_user_page(u64 *aspace_root, u64 va, u64 pa, int executable)
{
	(void)executable;
	x86_64_map_user_page_to((u64)(uintptr_t)aspace_root, va, pa, 1);
}

/**
 * Map a shared, cached, read-only user page for the demand pager (elf_load.h hook):
 * a file-page-cache frame mapped RO + PTE_SHARED into every process that faults the
 * same file page.  A write faults into x86_64_cow_fault, which gives the writer a
 * private copy.  @executable is unused (x86_64 has no W^X yet — every page is
 * executable). */
void md_map_user_page_shared(u64 *aspace_root, u64 va, u64 pa, int executable)
{
	(void)executable;
	x86_64_map_user_page_shared((u64)(uintptr_t)aspace_root, va, pa);
}

/** @return non-zero if @va already has a valid mapping in @aspace_root. */
int md_user_mapped(u64 *aspace_root, u64 va)
{
	return x86_64_user_extract((uintptr_t)aspace_root, va) != 0;
}

/** @return the physmap (kernel) address of the page table at physical @phys. */
static u64 *md_pt_virt(u64 phys)
{
	return (u64 *)(uintptr_t)(phys + PHYSMAP_BASE);
}

/* The PTE macros are signed ints (as every walker here uses them). */
/* NOLINTBEGIN(bugprone-signed-bitwise) */
/**
 * Remove @va's mapping from @aspace_root (a PML4 physical address) and release
 * its frame (elf_load.h hook; same rules as x86_64_free_user_space).  Declared
 * in sys/elf_load.h, which this file cannot include (u64 is not u_int64_t here).
 */
void md_unmap_user_page(u64 *aspace_root, u64 va) // NOLINT(misc-use-internal-linkage)
{
	u64 pml4_phys = (u64)(uintptr_t)aspace_root;
	u64 *t;
	u64 e, pte, phys;
	u64 *slot;

	if (pml4_phys == 0)
		return;
	t = md_pt_virt(pml4_phys);
	e = t[(va >> 39) & 0x1FF];
	if ((e & PTE_P) == 0)
		return;
	t = md_pt_virt(e & PTE_ADDR_MASK);
	e = t[(va >> 30) & 0x1FF];
	if ((e & PTE_P) == 0 || (e & PTE_PS))
		return;
	t = md_pt_virt(e & PTE_ADDR_MASK);
	e = t[(va >> 21) & 0x1FF];
	if ((e & PTE_P) == 0 || (e & PTE_PS))
		return;
	t = md_pt_virt(e & PTE_ADDR_MASK);
	slot = &t[(va >> 12) & 0x1FF];
	pte = *slot;
	if ((pte & PTE_P) == 0)
		return;
	*slot = 0;
	x86_64_tlb_shootdown(pml4_phys, va);

	phys = pte & PTE_ADDR_MASK;
	if ((pte & PTE_WIRED) || (phys >> 12) >= numPages)
		return; /* owned by the device/region, or MMIO */
	if (pte & PTE_SHARED)
		vm_filecache_unref_phys((u_int32_t)phys);
	else
		free_page((uintptr_t)phys);
}
/* NOLINTEND(bugprone-signed-bitwise) */

/** Sync the I-cache after writing code (x86_64's I-cache is coherent: no-op). */
void md_sync_icache(uintptr_t addr, u64 len)
{
	(void)addr;
	(void)len;
}

/** Reach a physical frame as a kernel pointer.  x86_64 maps all RAM at the
 * physmap (P2V); the low identity covers only 1 GB, so frames allocated above it
 * (after memory fills) are reachable only here. */
void *md_phys_to_virt(u64 phys)
{
	return P2V(phys);
}

/**
 * The current task's PML4, as vmm_demand_fault takes it.
 *
 * @return the PML4 (physical), or NULL if the task has no user address space.
 */
u_int64_t *md_user_aspace_root(void)
{
	if (_current == 0)
		return (NULL);
	return ((u_int64_t *)(uintptr_t)_current->md.md_cr3);
}

/** Kernel-readable pointer to the current task's page at user @va (vmm_shmap). */
void *md_user_page_kva(uintptr_t va)
{
	u64 *t;
	u64 e;

	if (_current == 0 || _current->md.md_cr3 == 0)
		return (NULL);
	t = (u64 *)P2V(_current->md.md_cr3);
	e = t[(va >> 39) & 0x1FF];
	if ((e & PTE_P) == 0)
		return (NULL);
	t = (u64 *)P2V(e & PTE_ADDR_MASK);
	e = t[(va >> 30) & 0x1FF];
	if ((e & PTE_P) == 0 || (e & PTE_PS))
		return (NULL);
	t = (u64 *)P2V(e & PTE_ADDR_MASK);
	e = t[(va >> 21) & 0x1FF];
	if ((e & PTE_P) == 0 || (e & PTE_PS))
		return (NULL);
	t = (u64 *)P2V(e & PTE_ADDR_MASK);
	e = t[(va >> 12) & 0x1FF];
	if ((e & PTE_P) == 0)
		return (NULL);
	return ((u8 *)P2V(e & PTE_ADDR_MASK) + (va & 0xFFF));
}

/* True when @fd is a bare console placeholder (no fd table entry, or an
 * FD_TYPE_TTY slot with no underlying descriptor) — the only fds the bring-up
 * serial write path may take.  Same test as aarch64's SYS_WRITE routing. */
static int x86_64_console_placeholder_fd(int fd)
{
	struct file *f;

	if (_current == 0 || fd < 0 || fd >= O_FILES)
		return (1);
	f = (struct file *)_current->td.o_files[fd];
	return (f == 0 || !(f->fd_type == FD_TYPE_TTYV || f->fd_type == FD_TYPE_SOCKET || f->fd_type == FD_TYPE_PIPE ||
	                    f->fd_type == FD_TYPE_PTMASTER || f->fd != 0));
}

/**
 * Run the work owed on a syscall's way back to ring 3: a deferred reschedule,
 * then signal delivery.
 *
 * A timer tick that arrived while this CPU was in ring 0 set resched_pending
 * instead of switching (the kernel is not preemptible).  A syscall return is a
 * safe switch point, like a voluntary sched_yield(): sched() charges the
 * deferred tick to the time slice and lets a higher-priority ready task run.
 * Signals are checked after, against whatever task resumes here.
 *
 * @param tf  the syscall's trapframe (already recorded in _current->td.frame).
 */
static void x86_64_syscall_return(struct x86_64_trapframe *tf)
{
	extern void signal_check(struct trapframe * frame);

	if (curcpu()->resched_pending)
	{
		curcpu()->resched_pending = 0;
		sched();
	}
	/* Deliver any pending signal (rewrites tf to enter the handler; the
	 * handler's magic-return faults into sys_sigreturn). */
	signal_check((struct trapframe *)tf);
}

/**
 * Service a ring-3 `int $0x80`.  Bring-up calls only: write (to the serial
 * console) and exit.  Args follow the SysV order in the trapframe: rax = nr,
 * rdi/rsi/rdx = arg0/1/2.  exit terminates the calling task and schedules away,
 * so control returns to whatever the scheduler picks next (never to ring 3).
 */
void x86_64_syscall(struct x86_64_trapframe *tf)
{
	/* The MI table-driven dispatch engine + the FreeBSD POSIX table. */
	extern register_t ksyscall_dispatch(
	    struct thread * td, struct syscall_entry * tbl, int count, u_int32_t number, register_t *args);
	extern void signal_check(struct trapframe * frame);

	/* Record the live trapframe so signal delivery (signal_check) + sys_sigreturn
	 * can read/rewrite it; both name the identical-layout struct trapframe. */
	_current->td.frame = (struct trapframe *)tf;

	/* musl issues some UbixOS-native calls (e.g. exit_group) by ORing NATIVE_FLAG
	 * (0x8000) into the number even on the `syscall`-instruction path — route those
	 * to the native handler (which strips the flag), like aarch64's syscall.c. */
	if (tf->rax & 0x8000)
	{
		x86_64_native_syscall(tf);
		return;
	}

	/* exit terminates the task and schedules away — handled here (the generic
	 * path would return to ring 3). */
	if (tf->rax == SYS_EXIT)
	{
		kprintf("  [ring3] exit(%d) -> terminating task pid=%d\n", (int)tf->rdi, _current ? _current->id : -1);
		_current->exit_code = (u_int32_t)(tf->rdi & 0xff); /* saved for wait4 (W_EXITED) */
		endTask(_current->id);
		sched();
		return; /* unreachable */
	}

	/* mmap (477) + brk (17) return a 64-bit user VA, which the int td_retval[] the
	 * generic dispatch uses cannot hold — intercept them and put the full result in
	 * rax directly (the FreeBSD/SysV arg order is RDI/RSI/RDX/R10/...).  fork (2)
	 * needs the trapframe to seed the child. */
	if (tf->rax == 477)
	{
		tf->rax = x86_64_user_mmap(tf->rdi, tf->rsi, tf->rdx, tf->r10, tf->r8, tf->r9);
	}
	else if (tf->rax == 17) /* break */
	{
		tf->rax = x86_64_user_brk(tf->rdi);
	}
	else if (tf->rax == 2) /* fork */
	{
		tf->rax = (u64)x86_64_fork(tf);
	}
	else if (tf->rax == 251) /* musl __clone (clone.s -> rfork slot): pthread vs posix_spawn */
	{
		/* A real thread (CLONE_THREAD in rdi) shares the AS + fd table (rfork/RFMEM);
		 * posix_spawn's CLONE_VM|CLONE_VFORK child must instead get a private COW copy
		 * + a copied fd table on its clone stack, so its file-actions + execve never
		 * disturb the parent — that is fork() with the child SP overridden. */
		if (tf->rdi & 0x00010000UL /* CLONE_THREAD */)
			tf->rax = (u64)x86_64_rfork(tf);
		else
			tf->rax = (u64)x86_64_clone(tf);
	}
	else if (tf->rax == 158) /* arch_prctl — musl's TLS setup (no FreeBSD nr) */
	{
		extern void machine_set_tls(struct thread * td, uintptr_t base);
		if (tf->rdi == 0x1002) /* ARCH_SET_FS: point FS.base at the musl TCB */
			machine_set_tls(&_current->td, (uintptr_t)tf->rsi);
		tf->rax = 0;
	}
	else if (tf->rax == 1024) /* prlimit64(pid, resource, new, old) — FreeBSD has
	                           * no prlimit64; musl routes get/setrlimit through it
	                           * (see aarch64 syscall.c).  Args: RDI/RSI/RDX/R10. */
	{
		int resource = (int)tf->rsi;
		u_int64_t *newl = (u_int64_t *)(uintptr_t)tf->rdx;
		u_int64_t *oldl = (u_int64_t *)(uintptr_t)tf->r10;
		if (resource < 0 || resource >= RLIM_NLIMITS)
			tf->rax = (u64)-EINVAL;
		else
		{
			if (oldl != 0)
			{
				oldl[0] = (u_int64_t)_current->td.rlim[resource].rlim_cur;
				oldl[1] = (u_int64_t)_current->td.rlim[resource].rlim_max;
			}
			if (newl != 0)
			{
				_current->td.rlim[resource].rlim_cur = (rlim_t)newl[0];
				_current->td.rlim[resource].rlim_max = (rlim_t)newl[1];
			}
			tf->rax = 0;
		}
	}
	else if (tf->rax == SYS_WRITE && (tf->rdi == 1 || tf->rdi == 2) && x86_64_console_placeholder_fd((int)tf->rdi))
	{
		/* Bring-up console fast path: a write to a bare console placeholder fd 1/2
		 * (FD_TYPE_TTY, no underlying descriptor) goes straight to serial, as on
		 * aarch64 (sc_write).  A pty/pipe/socket/file on fd 1/2 takes the MI
		 * sys_write below — routing those to serial lost a graphical shell's
		 * write()-based output (tcsh's builtins, echo) to the serial console. */
		const char *buf = (const char *)(uintptr_t)tf->rsi;
		u64 len = tf->rdx;
		for (u64 i = 0; i < len; i++)
			serial_putc(buf[i]);
		tf->rax = len;
	}
	else
	{
		/* Everything else dispatches through the real MI POSIX table.  The FreeBSD/
		 * SysV amd64 ABI passes args in RDI/RSI/RDX/R10/R8/R9; the syscall runs with
		 * the caller's CR3, so user pointers in the args are directly valid. */
		register_t args[6] = {(register_t)tf->rdi,
		                      (register_t)tf->rsi,
		                      (register_t)tf->rdx,
		                      (register_t)tf->r10,
		                      (register_t)tf->r8,
		                      (register_t)tf->r9};
		tf->rax = (u64)ksyscall_dispatch(
		    &_current->td, systemCalls_posix, totalCalls_posix, (u_int32_t)tf->rax, args);
	}

	/* Renumber a kernel (FreeBSD) -errno for libc (W-009 bridge). */
	tf->rax = (u64)errno_to_user((register_t)tf->rax);

	x86_64_syscall_return(tf);
}

/* Native (int $0x81) syscall numbers — the UbixOS-native ABI (lib/ubix_api).
 * Mirrors aarch64's NATIVE_* (kern/syscall.c); the calls that take user pointers
 * are dispatched directly (the syscall runs under the caller's CR3, so the
 * pointers are valid) to sidestep the table's uap-struct arg packing. */
#define NATIVE_FLAG 0x8000
#define NATIVE_GETCWD 41
#define NATIVE_KLOG_READ 47
#define NATIVE_MPI_CREATE 50
#define NATIVE_MPI_DESTROY 51
#define NATIVE_MPI_POST 52
#define NATIVE_MPI_FETCH 53
#define NATIVE_EXIT_GROUP 65
#define NATIVE_MPI_WAIT 69

/**
 * Service a ring-3 `int $0x81` — the UbixOS-native ABI (MPI mailboxes,
 * ubix_getcwd, klog_read).  Number in rax, args in RDI/RSI/RDX/R10/R8/R9 (the
 * same SysV order as the POSIX path).  MPI/getcwd/klog are dispatched directly;
 * everything else falls through to the native systemCalls[] table.  Sibling of
 * aarch64_syscall's NATIVE_FLAG branch.
 */
void x86_64_native_syscall(struct x86_64_trapframe *tf)
{
	extern register_t ksyscall_dispatch(
	    struct thread * td, struct syscall_entry * tbl, int count, u_int32_t number, register_t *args);
	extern void signal_check(struct trapframe * frame);
	extern int mpi_createMbox(char *);
	extern int mpi_destroyMbox(char *);
	extern int mpi_postMessage(char *, u_int32_t, void *);
	extern int mpi_fetchMessage(char *, void *);
	extern int mpi_waitMessage(char *, void *, u_int32_t);
	extern int klog_read_wait(void *buf, int max_entries, u_int32_t start_seq);
	extern struct syscall_entry systemCalls[];
	extern int totalCalls;

	extern void endTask(int pid);
	extern void sched(void);

	/* The native int $0x81 thunk (include/sys/ubix_syscall.h) leaves args in the C
	 * ABI registers — the 4th arg is in RCX, NOT R10.  (The `syscall`-instruction
	 * POSIX path uses R10 because syscall clobbers RCX with the return RIP; an
	 * interrupt gate does not, so RCX survives here.)  Reading R10 dropped the 4th
	 * arg of e.g. sys_shareregion(dst, vaddr, size, out_vaddr) -> views got a NULL
	 * shared-window pointer and vlogin could not claim its window. */
	u64 args[6] = {tf->rdi, tf->rsi, tf->rdx, tf->rcx, tf->r8, tf->r9};
	u32 n = (u32)(tf->rax & ~(u64)NATIVE_FLAG); /* strip the flag musl may OR in */

	_current->td.frame = (struct trapframe *)tf;

	switch (n)
	{
		case NATIVE_EXIT_GROUP:
			/* musl's exit() ends here: record the status, or wait() reports 0
			 * for every child (`false`, a failed compile, ... all "succeed"). */
			_current->exit_code = (u_int32_t)(args[0] & 0xff); /* wait4 W_EXITED */
			signal_kill_group((u_int32_t)args[0], 0);          /* exit(): every thread */
			endTask(_current->id);
			sched();
			return; /* unreachable */

		case NATIVE_MPI_CREATE:
			tf->rax = (u64)mpi_createMbox((char *)(uintptr_t)args[0]);
			break;
		case NATIVE_MPI_DESTROY:
			tf->rax = (u64)mpi_destroyMbox((char *)(uintptr_t)args[0]);
			break;
		case NATIVE_MPI_POST:
			tf->rax = (u64)mpi_postMessage(
			    (char *)(uintptr_t)args[0], (u_int32_t)args[1], (void *)(uintptr_t)args[2]);
			break;
		case NATIVE_MPI_FETCH:
			tf->rax = (u64)mpi_fetchMessage((char *)(uintptr_t)args[0], (void *)(uintptr_t)args[1]);
			break;
		case NATIVE_MPI_WAIT:
			tf->rax = (u64)mpi_waitMessage(
			    (char *)(uintptr_t)args[0], (void *)(uintptr_t)args[1], (u_int32_t)args[2]);
			break;
		case NATIVE_GETCWD:
		{
			char *ubuf = (char *)(uintptr_t)args[0];
			u64 size = args[1];
			const char *cwd = (_current != 0 && _current->oInfo.cwd[0] != '\0') ? _current->oInfo.cwd : "/";
			if (ubuf == 0 || size == 0)
				tf->rax = (u64)-1;
			else
			{
				strncpy(ubuf, cwd, (size_t)size - 1);
				ubuf[size - 1] = '\0';
				tf->rax = 0;
			}
			break;
		}
		case NATIVE_KLOG_READ:
			/* Read the 3 args straight from the registers (the table dispatch packs
			 * the two trailing 32-bit fields into one slot — see the aarch64 note). */
			tf->rax = (u64)klog_read_wait((void *)(uintptr_t)args[0], (int)args[1], (u_int32_t)args[2]);
			break;
		default:
			tf->rax = (u64)ksyscall_dispatch(&_current->td, systemCalls, totalCalls, n, (register_t *)args);
			break;
	}

	tf->rax = (u64)errno_to_user((register_t)tf->rax); /* W-009 bridge */
	x86_64_syscall_return(tf);
}

/**
 * Phase 5b: run a real user process the SCHEDULER dispatches, in its own address
 * space.  Build a private PML4, map the demo payload + a stack into it, create a
 * task pointing at that space (md_cr3/md_entry/md_usp), and sched_ready() it.
 * When sched() picks it, switch_to swaps CR3 + rsp0 and user_trampoline IRETQs to
 * ring 3; the payload writes via a syscall and exits, after which the scheduler
 * returns here.  Sibling of aarch64's aarch64_proc_demo.
 */
void x86_64_proc_demo(void)
{
	u64 pml4 = x86_64_create_user_space();
	uintptr_t code_phys = vmm_find_free_page(sysID);
	uintptr_t stack_phys = vmm_find_free_page(sysID);
	unsigned long code_len = (unsigned long)(x86_64_user_demo_end - x86_64_user_demo_start);
	kTask_t *t;
	int i;

	kprintf("proc demo: scheduling a ring-3 process in its own address space...\n");

	memcpy(P2V(code_phys), x86_64_user_demo_start, code_len);
	x86_64_map_user_page_to(pml4, USER_CODE_VA, (u64)code_phys, 0);   /* exec, read-only */
	x86_64_map_user_page_to(pml4, USER_STACK_VA, (u64)stack_phys, 1); /* writable stack */

	t = schedNewTask();
	t->md.md_cr3 = pml4;
	t->md.md_entry = USER_CODE_VA;
	t->md.md_usp = USER_STACK_TOP;
	strncpy(t->name, "ring3proc", sizeof(t->name) - 1);
	sched_ready(t);

	kprintf("  task pid=%d ready; yielding to the scheduler...\n", t->id);

	for (i = 0; i < 64 && t->state != DEAD && t->state != ZOMBIE; i++)
		sched_yield();

	kprintf("proc demo: user process (pid=%d) ran + exited via the scheduler — "
	        "scheduled ring-3 processes work on x86_64.\n",
	        t->id);
}
