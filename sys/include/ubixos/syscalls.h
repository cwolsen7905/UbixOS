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

#ifndef _SYSCALLS_H
#define _SYSCALLS_H

#include <ubixos/sched.h>
#include <fs/vfs/file.h>
#include <ubixos/syscall.h>

#define SYSCALLS_MAX 1024

#define PSL_C 0x00000001 /* carry bit */
#define EJUSTRETURN (-2) /* don't modify regs, just return */
#define ERESTART (-1)    /* restart syscall */

#define ARG_COUNT(name) (sizeof(struct name) / sizeof(register_t))

/* W-009 bridge: the kernel's errno is <sys/errno.h> (FreeBSD numbering); musl
 * still decodes Linux numbers.  These renumber at the userland boundary until
 * musl moves to FreeBSD values (docs/design/abi-layering.md §4.2, step E2). */
int errno_bsd_to_user(int e);
register_t errno_to_user(register_t ret);

/*
 #define SYSCALL_INVALID 0
 #define SYSCALL_VALID   1
 #define SYSCALL_DUMMY   2
 #define SYSCALL_NOTIMP  3
 #define SYSCALL_DEBUG   4
 */

/// This is all the types of systems calls
typedef enum
{
	SYSCALL_INVALID, ///< Invalid call
	SYSCALL_VALID,   ///< Valid call
	SYSCALL_DUMMY,   ///< Dummy call
	SYSCALL_NOTIMP,  ///< Call not implemented
	SYSCALL_DEBUG    ///< Turn on debugging for the call
} syscallType_t;

typedef int sys_call_t(struct thread *, void *);

struct syscall_entry
{
	int sc_args;
	char *sc_name;
	sys_call_t *sc_entry;
	syscallType_t sc_status;
};

/*
 *
 * Old Style Calls Need Updates
 *
 */
struct _UbixUser;
int sysAuth(struct _UbixUser *uu);
int sysPasswd(char *passwd);
int sysAddModule(void);
int sysRmModule(void);
int sysGetpid(int *pid);
int sysExit(int status);
int sysExec(void);

int sysCheckPid(int pid, int *ptr);
int sysGetFreePage(struct thread *, u_int32_t *count);

int sysFgetc(void);
int sysFopen(void);
int sysFclose(void);
int sysMkDir(void);
int sysRmDir(void);

int sysGetDrives(u_int32_t *ptr);
int sysGetCwd(void);
int sysChDir(void);
int sysGetUptime(u_int32_t *ptr);
int sysGetTime(u_int32_t *ptr);
int sysStartSDE(void);
int sysUnlink(const char *path, int *retVal);
int sysMpiCreateMbox(void);
int sysMpiDestroyMbox(void);
int sysMpiPostMessage(void);
int sysMpiFetchMessage(void);
int sysMpiSpam(void);

typedef int (*functionPTR)();

extern int totalCalls;
extern struct syscall_entry systemCalls[];

extern int totalCalls_posix;
extern struct syscall_entry systemCalls_posix[];

#endif
