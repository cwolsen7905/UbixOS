/*-
 * Copyright (c) 2026 The UbixOS Project.  All rights reserved.
 *
 * errnotest — check that errno values reach userland under the right name.
 *
 * W-009 (docs/design/abi-layering.md §4.2, step E0).  Every case provokes an
 * error through a real system call and compares errno with the *symbolic*
 * constant from <errno.h>, so a kernel that hands back a number from the wrong
 * errno numbering shows up as a FAIL (e.g. EAGAIN arriving as EDEADLK).  The
 * values 1..34 are the same in every numbering; the cases above 34 are the
 * ones that catch a numbering mismatch, the low ones are sanity checks.
 *
 * A case listed with xfail = 1 is a known kernel gap (the call fails with the
 * wrong *kind* of error, not just the wrong number); it prints XFAIL and does
 * not fail the run.  An xfail case that starts passing prints XPASS: drop its
 * flag.  The last line is "errnotest: PASS" or "errnotest: FAIL (n)", for
 * scoring from a headless serial log.
 *
 * Run: errnotest
 */
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

/** One errno case: provoke() returns the call's result with errno set. */
struct errno_case
{
	const char *name;    /**< what is being provoked */
	int want;            /**< expected errno (symbolic constant) */
	const char *want_nm; /**< its name, for the report */
	int xfail;           /**< 1 = known kernel gap, does not fail the run */
	int (*provoke)(void);
};

static int case_ebadf(void);
static int case_enoent(void);
static int case_espipe(void);
static int case_eagain_pipe(void);
static int case_enosys(void);
static int case_enametoolong(void);
static int case_enotempty(void);
static int case_eafnosupport(void);
static int case_enotsock(void);
static int case_econnrefused(void);

static const struct errno_case g_cases[] = {
    {"read(-1)", EBADF, "EBADF", 0, case_ebadf},
    {"open(missing)", ENOENT, "ENOENT", 0, case_enoent},
    {"lseek(pipe)", ESPIPE, "ESPIPE", 0, case_espipe},
    {"read(empty O_NONBLOCK pipe)", EAGAIN, "EAGAIN", 0, case_eagain_pipe},
    {"syscall(1000)", ENOSYS, "ENOSYS", 0, case_enosys},
    {"open(path > PATH_MAX)", ENAMETOOLONG, "ENAMETOOLONG", 0, case_enametoolong},
    {"rmdir(non-empty)", ENOTEMPTY, "ENOTEMPTY", 0, case_enotempty},
    {"socket(AF_UNIX)", EAFNOSUPPORT, "EAFNOSUPPORT", 0, case_eafnosupport},
    {"send(regular file)", ENOTSOCK, "ENOTSOCK", 0, case_enotsock},
    {"connect(127.0.0.1:1)", ECONNREFUSED, "ECONNREFUSED", 0, case_econnrefused},
};

static char g_longpath[PATH_MAX + 64];
static const char g_dir[] = "/tmp/errnotest.d";
static const char g_file[] = "/tmp/errnotest.d/f";

/** read(2) on a bad descriptor: EBADF (a low, numbering-neutral value). */
static int case_ebadf(void)
{
	char c;

	return ((int)read(-1, &c, 1));
}

/** open(2) of a missing path: ENOENT. */
static int case_enoent(void)
{
	return (open("/nonexistent/errnotest", O_RDONLY));
}

/** lseek(2) on a pipe: ESPIPE. */
static int case_espipe(void)
{
	int fds[2], r;

	if (pipe(fds) != 0)
		return (0);
	r = (int)lseek(fds[0], 0, SEEK_SET);
	close(fds[0]);
	close(fds[1]);
	return (r);
}

/** Non-blocking read of an empty pipe: EAGAIN. */
static int case_eagain_pipe(void)
{
	int fds[2], r;
	char c;

	if (pipe(fds) != 0)
		return (0);
	fcntl(fds[0], F_SETFL, fcntl(fds[0], F_GETFL) | O_NONBLOCK);
	r = (int)read(fds[0], &c, 1);
	close(fds[0]);
	close(fds[1]);
	return (r);
}

/** A system call number past the end of the table: ENOSYS. */
static int case_enosys(void)
{
	return ((int)syscall(1000));
}

/** open(2) of a path longer than PATH_MAX: ENAMETOOLONG. */
static int case_enametoolong(void)
{
	size_t i;

	g_longpath[0] = '/';
	for (i = 1; i < sizeof(g_longpath) - 1; i++)
		g_longpath[i] = 'a';
	g_longpath[sizeof(g_longpath) - 1] = '\0';
	return (open(g_longpath, O_RDONLY));
}

/** rmdir(2) of a directory that still holds a file: ENOTEMPTY. */
static int case_enotempty(void)
{
	int fd, r;

	mkdir(g_dir, 0755);
	fd = open(g_file, O_CREAT | O_WRONLY, 0644);
	if (fd >= 0)
		close(fd);
	r = rmdir(g_dir);
	unlink(g_file);
	rmdir(g_dir);
	return (r);
}

/** socket(2) in a family lwIP does not serve: EAFNOSUPPORT. */
static int case_eafnosupport(void)
{
	return (socket(AF_UNIX, SOCK_STREAM, 0));
}

/** send(2) on a regular file: ENOTSOCK. */
static int case_enotsock(void)
{
	int fd, r;

	fd = open("/etc/passwd", O_RDONLY);
	if (fd < 0)
		fd = open("/bin/sh", O_RDONLY);
	r = (int)send(fd, "x", 1, 0);
	close(fd);
	return (r);
}

/** connect(2) to a closed local port: ECONNREFUSED. */
static int case_econnrefused(void)
{
	struct sockaddr_in sa;
	int s, r;

	s = socket(AF_INET, SOCK_STREAM, 0);
	if (s < 0)
		return (0);
	memset(&sa, 0, sizeof(sa));
	sa.sin_family = AF_INET;
	sa.sin_port = htons(1);
	sa.sin_addr.s_addr = htonl(0x7f000001); /* 127.0.0.1 */
	r = connect(s, (struct sockaddr *)&sa, sizeof(sa));
	close(s);
	return (r);
}

/**
 * Run every case and print one line per case plus a PASS/FAIL summary.
 *
 * @return 0 when no case failed unexpectedly, 1 otherwise.
 */
int main(void)
{
	size_t i;
	int fails = 0;

	printf("errnotest: start\n");
	for (i = 0; i < sizeof(g_cases) / sizeof(g_cases[0]); i++)
	{
		const struct errno_case *c = &g_cases[i];
		int r, got;

		errno = 0;
		r = c->provoke();
		got = errno;
		if (r == -1 && got == c->want)
			printf("errnotest: %s %s -> %s\n", c->xfail ? "XPASS" : "PASS ", c->name, c->want_nm);
		else
		{
			printf("errnotest: %s %s -> want %s (%d), got r=%d errno=%d (%s)\n",
			       c->xfail ? "XFAIL" : "FAIL ",
			       c->name,
			       c->want_nm,
			       c->want,
			       r,
			       got,
			       strerror(got));
			if (!c->xfail)
				fails++;
		}
	}
	if (fails == 0)
		printf("errnotest: PASS\n");
	else
		printf("errnotest: FAIL (%d)\n", fails);
	return (fails == 0 ? 0 : 1);
}
