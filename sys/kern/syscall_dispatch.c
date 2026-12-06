/*-
 * Copyright (c) 2002-2026 The UbixOS Project.  All rights reserved.
 *
 * Generic, table-driven syscall dispatch engine.
 *
 * The two syscall vectors — native (systemCalls[], int $0x81) and POSIX
 * (systemCalls_posix[], int $0x80) — are tables of {sc_args, name, handler,
 * status}.  A handler is sys_foo(struct thread *td, struct foo_args *uap); the
 * uap is just the arguments laid out as register-width slots (ARG_COUNT =
 * sizeof(uap)/sizeof(register_t)), so an arch trampoline that has gathered the
 * raw argument words into args[] can dispatch any entry by copying sc_args words
 * into a uap buffer and calling the handler.
 *
 * This is the architecture-neutral core; each arch keeps only a thin trampoline
 * (i386 gathers args off the user stack in asm; aarch64 reads x0-x7).  It lets
 * both arches share one syscall table instead of hand-mapping per arch.
 */

#include <sys/types.h>
#include <ubixos/syscalls.h>
#include <ubixos/sched.h>
#include <sys/errno.h>
#include <lib/kprintf.h>

#define SYSCALL_MAX_ARGS 8

/*
 * FreeBSD errno (index) -> the Linux number musl decodes.  1..34 are the same
 * in both numberings and are not listed.  FreeBSD values Linux lacks map to
 * the nearest meaning.  Removed in step E2, when musl takes FreeBSD values.
 */
static const unsigned char g_errno_bsd_to_linux[ELAST + 1] = {
    [EAGAIN] = 11,           [EINPROGRESS] = 115,    [EALREADY] = 114,     [ENOTSOCK] = 88,
    [EDESTADDRREQ] = 89,     [EMSGSIZE] = 90,        [EPROTOTYPE] = 91,    [ENOPROTOOPT] = 92,
    [EPROTONOSUPPORT] = 93,  [ESOCKTNOSUPPORT] = 94, [EOPNOTSUPP] = 95,    [EPFNOSUPPORT] = 96,
    [EAFNOSUPPORT] = 97,     [EADDRINUSE] = 98,      [EADDRNOTAVAIL] = 99, [ENETDOWN] = 100,
    [ENETUNREACH] = 101,     [ENETRESET] = 102,      [ECONNABORTED] = 103, [ECONNRESET] = 104,
    [ENOBUFS] = 105,         [EISCONN] = 106,        [ENOTCONN] = 107,     [ESHUTDOWN] = 108,
    [ETOOMANYREFS] = 109,    [ETIMEDOUT] = 110,      [ECONNREFUSED] = 111, [ELOOP] = 40,
    [ENAMETOOLONG] = 36,     [EHOSTDOWN] = 112,      [EHOSTUNREACH] = 113, [ENOTEMPTY] = 39,
    [EPROCLIM] = 11,         [EUSERS] = 87,          [EDQUOT] = 122,       [ESTALE] = 116,
    [EREMOTE] = 66,          [EBADRPC] = 71,         [ERPCMISMATCH] = 71,  [EPROGUNAVAIL] = 71,
    [EPROGMISMATCH] = 71,    [EPROCUNAVAIL] = 71,    [ENOLCK] = 37,        [ENOSYS] = 38,
    [EFTYPE] = 22,           [EAUTH] = 13,           [ENEEDAUTH] = 13,     [EIDRM] = 43,
    [ENOMSG] = 42,           [EOVERFLOW] = 75,       [ECANCELED] = 125,    [EILSEQ] = 84,
    [ENOATTR] = 61,          [EDOOFUS] = 22,         [EBADMSG] = 74,       [EMULTIHOP] = 72,
    [ENOLINK] = 67,          [EPROTO] = 71,          [ENOTCAPABLE] = 1,    [ECAPMODE] = 1,
    [ENOTRECOVERABLE] = 131, [EOWNERDEAD] = 130,
};

/**
 * Renumber a positive kernel (FreeBSD) errno to the value libc decodes.
 *
 * Used where an errno crosses to userland as data rather than as a syscall
 * return (SO_ERROR).  Values outside the FreeBSD range pass through.
 *
 * @param e  A positive <sys/errno.h> value, or 0.
 * @return The userland errno number.
 */
int errno_bsd_to_user(int e)
{
	if (e > ERANGE && e <= ELAST && g_errno_bsd_to_linux[e] != 0)
		return (g_errno_bsd_to_linux[e]);
	return (e);
}

/**
 * Renumber a syscall's return value on its way back to userland.
 *
 * Applied once per syscall at each arch's exit (after the handler, before
 * signal delivery).  Only -ELAST..-(ERANGE+1) changes: success values, user
 * addresses and -1..-34 (identical in both numberings) pass through untouched.
 *
 * @param ret  The value about to be placed in the user's return register.
 * @return ret, with a FreeBSD -errno replaced by libc's -errno.
 */
register_t errno_to_user(register_t ret)
{
	if (ret < -ERANGE && ret >= -ELAST)
		return (-(register_t)errno_bsd_to_user((int)-ret));
	return (ret);
}

/**
 * Dispatch syscall @number against table @tbl (of @count entries) on thread
 * @td, with the raw argument words in @args (at least the entry's sc_args of
 * them).  Copies the args into a register-width uap buffer, invokes the handler,
 * and returns the value the handler left in td->td_retval[0].
 *
 * @return td_retval[0] from the handler, or -ENOSYS for an out-of-range / unset
 *         / invalid entry.
 */
register_t ksyscall_dispatch(
    struct thread *td, struct syscall_entry *tbl, int count, u_int32_t number, register_t *args)
{
	register_t uap[SYSCALL_MAX_ARGS];
	int nargs, i;

	if ((int)number < 0 || (int)number >= count)
	{
		kprintf("syscall: number %u out of range (max %d)\n", number, count);
		td->td_retval[0] = -ENOSYS;
		return (-ENOSYS);
	}
	if (tbl[number].sc_status != SYSCALL_VALID || tbl[number].sc_entry == 0)
	{
		kprintf("syscall: %u (%s) not implemented\n", number, tbl[number].sc_name ? tbl[number].sc_name : "?");
		td->td_retval[0] = -ENOSYS;
		return (-ENOSYS);
	}

	nargs = tbl[number].sc_args;
	if (nargs > SYSCALL_MAX_ARGS)
		nargs = SYSCALL_MAX_ARGS;
	for (i = 0; i < nargs; i++)
		uap[i] = args[i];

	td->td_retval[0] = 0;
	((int (*)(struct thread *, void *))tbl[number].sc_entry)(td, uap);
	return (td->td_retval[0]);
}
