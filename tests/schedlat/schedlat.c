/*-
 * Copyright (c) 2002-2026 The UbixOS Project.
 * All rights reserved.
 *
 * schedlat: measure scheduling (wakeup) latency.
 *
 * Sleeps for a fixed period in a loop and records how late each wakeup is
 * (actual sleep minus requested).  With -l it first forks load workers, so the
 * numbers show how long a sleeping task waits for a CPU while others are busy:
 *
 *   -l user     CPU-bound workers in user space (preemptible today)
 *   -l kernel   workers that live in the kernel: they re-read a large file,
 *               so most of their time is in read(2) (not preemptible until the
 *               kernel is)
 *
 *   schedlat [-n samples] [-p period_us] [-l user|kernel] [-w workers] [-f file]
 *
 * Prints min / avg / p50 / p99 / max lateness in microseconds.
 */

#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <unistd.h>

#define MAX_SAMPLES 10000
#define MAX_WORKERS 16

static long g_late[MAX_SAMPLES];
static char g_buf[65536];

/**
 * Return the current time in microseconds.
 *
 * @return microseconds since the epoch.
 */
static long long now_us(void)
{
	struct timeval tv;

	gettimeofday(&tv, NULL);
	return ((long long)tv.tv_sec * 1000000LL + tv.tv_usec);
}

/**
 * Spin in user space forever (a CPU-bound load worker).
 */
static void load_user(void)
{
	volatile unsigned long x = 0;

	for (;;)
		x++;
}

/**
 * Re-read a file forever, so the worker spends its time inside read(2).
 *
 * @param path  the file to read (should be large, e.g. /usr/bin/clang).
 */
static void load_kernel(const char *path)
{
	for (;;)
	{
		int fd = open(path, O_RDONLY);

		if (fd < 0)
		{
			perror(path);
			_exit(1);
		}
		while (read(fd, g_buf, sizeof(g_buf)) > 0)
			;
		close(fd);
	}
}

/**
 * Order two longs for qsort.
 *
 * @return negative, zero or positive as a is less than, equal to or greater than b.
 */
static int cmp_long(const void *a, const void *b)
{
	long x = *(const long *)a;
	long y = *(const long *)b;

	return ((x > y) - (x < y));
}

/**
 * Parse options, start the load, sample the wakeup lateness and report it.
 *
 * @return 0 on success, 1 on a usage error.
 */
int main(int argc, char **argv)
{
	int samples = 500;
	long period = 10000;
	const char *load = NULL;
	const char *file = "/usr/bin/clang";
	int workers = 0;
	pid_t pids[MAX_WORKERS];
	long long sum = 0;
	int ch;

	while ((ch = getopt(argc, argv, "n:p:l:w:f:")) != -1)
	{
		switch (ch)
		{
			case 'n':
				samples = atoi(optarg);
				break;
			case 'p':
				period = atol(optarg);
				break;
			case 'l':
				load = optarg;
				break;
			case 'w':
				workers = atoi(optarg);
				break;
			case 'f':
				file = optarg;
				break;
			default:
				fprintf(stderr,
				        "usage: schedlat [-n samples] [-p period_us] [-l user|kernel] [-w workers] [-f "
				        "file]\n");
				return (1);
		}
	}
	if (samples < 1 || samples > MAX_SAMPLES || period < 1)
	{
		fprintf(stderr, "schedlat: bad -n or -p\n");
		return (1);
	}
	if (load != NULL && workers == 0)
		workers = 1;
	if (workers > MAX_WORKERS)
		workers = MAX_WORKERS;
	if (load != NULL && strcmp(load, "user") != 0 && strcmp(load, "kernel") != 0)
	{
		fprintf(stderr, "schedlat: -l takes user or kernel\n");
		return (1);
	}

	for (int i = 0; load != NULL && i < workers; i++)
	{
		pids[i] = fork();
		if (pids[i] == 0)
		{
			if (strcmp(load, "user") == 0)
				load_user();
			load_kernel(file);
		}
	}
	if (workers > 0)
		usleep(200000); /* let the load get going */

	for (int i = 0; i < samples; i++)
	{
		long long t0 = now_us();

		usleep((useconds_t)period);
		g_late[i] = (long)(now_us() - t0 - period);
		sum += g_late[i];
	}

	for (int i = 0; load != NULL && i < workers; i++)
	{
		kill(pids[i], SIGKILL);
		waitpid(pids[i], NULL, 0);
	}

	qsort(g_late, (size_t)samples, sizeof(g_late[0]), cmp_long);
	printf(
	    "schedlat: load=%s workers=%d period=%ldus samples=%d\n", load ? load : "none", workers, period, samples);
	printf("schedlat: late_us min=%ld avg=%lld p50=%ld p99=%ld max=%ld\n",
	       g_late[0],
	       sum / samples,
	       g_late[samples / 2],
	       g_late[(samples * 99) / 100],
	       g_late[samples - 1]);
	return (0);
}
