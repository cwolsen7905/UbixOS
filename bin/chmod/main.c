/*-
 * Copyright (c) 2026 The UbixOS Project.  All rights reserved.
 *
 * chmod — change file modes.
 *
 *   chmod [-R] [-v] MODE FILE...
 *
 * MODE is octal (755) or a comma-separated list of symbolic clauses in the
 * POSIX form [ugoa]*[+-=][rwxXst]* (u+x, go-w, a=r,u+w).  Without a who
 * letter, + and = are masked by the umask, as POSIX specifies.  -R descends
 * into directories (symbolic links are changed through, not followed while
 * walking); -v reports each change.
 */
#include <errno.h>
#include <ftw.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define WHO_U 04700
#define WHO_G 02070
#define WHO_O 00007
#define WHO_A (WHO_U | WHO_G | WHO_O)
#define NFTW_FDS 16

static const char *g_mode_arg;
static int g_verbose;
static int g_status;
static mode_t g_umask;

/**
 * Apply the symbolic clause list @spec to @old.
 *
 * @param isdir  Non-zero for a directory (X then means x).
 * @param out    Receives the new mode on success.
 * @return 0, or -1 if @spec is malformed.
 */
static int apply_symbolic(const char *spec, mode_t old, int isdir, mode_t *out)
{
	mode_t mode = old & 07777;
	const char *p = spec;

	for (;;)
	{
		mode_t who = 0;

		for (; *p == 'u' || *p == 'g' || *p == 'o' || *p == 'a'; p++)
			who |= (*p == 'u') ? WHO_U : (*p == 'g') ? WHO_G : (*p == 'o') ? WHO_O : WHO_A;
		if (*p != '+' && *p != '-' && *p != '=')
			return (-1);
		while (*p == '+' || *p == '-' || *p == '=')
		{
			char op = *p++;
			mode_t perm = 0;
			mode_t mask = who ? who : (WHO_A & ~g_umask);

			for (; *p != '\0' && *p != ',' && *p != '+' && *p != '-' && *p != '='; p++)
			{
				switch (*p)
				{
					case 'r':
						perm |= 0444;
						break;
					case 'w':
						perm |= 0222;
						break;
					case 'x':
						perm |= 0111;
						break;
					case 'X':
						if (isdir || (old & 0111))
							perm |= 0111;
						break;
					case 's':
						perm |= 06000;
						break;
					case 't':
						perm |= 01000;
						break;
					case 'u':
						perm |= ((mode & 0700) >> 6) * 0111;
						break;
					case 'g':
						perm |= ((mode & 0070) >> 3) * 0111;
						break;
					case 'o':
						perm |= (mode & 0007) * 0111;
						break;
					default:
						return (-1);
				}
			}
			/* The sticky bit belongs to no who-class; a bare or a+t sets it. */
			if ((perm & 01000) && (who == 0 || who == WHO_A))
				mask |= 01000;
			perm &= mask;
			if (op == '+')
				mode |= perm;
			else if (op == '-')
				mode &= ~perm;
			else
				mode = (mode & ~(who ? who : WHO_A)) | perm;
		}
		if (*p == '\0')
			break;
		if (*p++ != ',')
			return (-1);
	}
	*out = mode;
	return (0);
}

/**
 * Compute the new mode for a file whose current mode is @old.
 *
 * @return 0, or -1 if the MODE argument is invalid.
 */
static int new_mode(mode_t old, mode_t *out)
{
	const char *p = g_mode_arg;

	if (*p >= '0' && *p <= '7')
	{
		unsigned long v = 0;

		for (; *p >= '0' && *p <= '7'; p++)
			v = v * 8 + (unsigned long)(*p - '0');
		if (*p != '\0' || v > 07777)
			return (-1);
		*out = (mode_t)v;
		return (0);
	}
	return (apply_symbolic(g_mode_arg, old, S_ISDIR(old), out));
}

/**
 * Change one file's mode, reporting errors to stderr.
 *
 * @return 0 on success, 1 on failure.
 */
static int change_one(const char *path, const struct stat *st)
{
	mode_t mode;

	if (new_mode(st->st_mode, &mode) != 0)
	{
		fprintf(stderr, "chmod: invalid mode: %s\n", g_mode_arg);
		exit(1);
	}
	if (chmod(path, mode) != 0)
	{
		fprintf(stderr, "chmod: %s: %s\n", path, strerror(errno));
		return (1);
	}
	if (g_verbose)
		printf("mode of '%s' changed to %04o\n", path, (unsigned)mode);
	return (0);
}

/** nftw callback for -R: change every entry except unreadable ones. */
static int walk_cb(const char *path, const struct stat *st, int type, struct FTW *ftw)
{
	(void)ftw;
	if (type == FTW_NS || type == FTW_DNR)
	{
		fprintf(stderr, "chmod: %s: cannot access\n", path);
		g_status = 1;
		return (0);
	}
	if (type == FTW_SL)
		return (0); /* a link's own mode is meaningless; don't follow it while walking */
	if (change_one(path, st) != 0)
		g_status = 1;
	return (0);
}

/** Print usage and exit 1. */
static void usage(void)
{
	fprintf(stderr, "usage: chmod [-R] [-v] MODE FILE...\n");
	exit(1);
}

/**
 * Parse options, validate MODE once, then change each operand.
 *
 * @return 0 if every file was changed, 1 otherwise.
 */
int main(int argc, char **argv)
{
	int recursive = 0;
	int ch, i;
	mode_t probe;

	while ((ch = getopt(argc, argv, "Rv")) != -1)
	{
		if (ch == 'R')
			recursive = 1;
		else if (ch == 'v')
			g_verbose = 1;
		else
			usage();
	}
	if (argc - optind < 2)
		usage();
	g_mode_arg = argv[optind++];
	g_umask = umask(0);
	umask(g_umask);
	if (new_mode(0644, &probe) != 0)
	{
		fprintf(stderr, "chmod: invalid mode: %s\n", g_mode_arg);
		return (1);
	}

	for (i = optind; i < argc; i++)
	{
		struct stat st;

		if (stat(argv[i], &st) != 0)
		{
			fprintf(stderr, "chmod: %s: %s\n", argv[i], strerror(errno));
			g_status = 1;
			continue;
		}
		if (recursive && S_ISDIR(st.st_mode))
		{
			if (nftw(argv[i], walk_cb, NFTW_FDS, FTW_PHYS) != 0)
			{
				fprintf(stderr, "chmod: %s: %s\n", argv[i], strerror(errno));
				g_status = 1;
			}
		}
		else if (change_one(argv[i], &st) != 0)
		{
			g_status = 1;
		}
	}
	return (g_status);
}
