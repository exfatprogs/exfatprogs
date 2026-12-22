// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Small LD_PRELOAD helper for bench-fat-cache.sh.  Counts pread() calls and
 * bytes, and reports the final VmPeak/VmHWM of the process.
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/types.h>

static long calls;
static long long bytes;
static ssize_t (*real_pread)(int fd, void *buf, size_t count, off_t offset);

ssize_t pread(int fd, void *buf, size_t count, off_t offset)
{
	ssize_t ret;

	if (!real_pread)
		real_pread = dlsym(RTLD_NEXT, "pread");
	ret = real_pread(fd, buf, count, offset);
	calls++;
	if (ret > 0)
		bytes += ret;
	return ret;
}

__attribute__((destructor))
static void report(void)
{
	long vmpeak = 0, vmhwm = 0;
	FILE *f;

	if (!getenv("PREADCOUNT"))
		return;
	f = fopen("/proc/self/status", "r");
	if (f) {
		char line[256];

		while (fgets(line, sizeof(line), f)) {
			if (!strncmp(line, "VmPeak:", 7))
				sscanf(line + 7, "%ld", &vmpeak);
			if (!strncmp(line, "VmHWM:", 6))
				sscanf(line + 6, "%ld", &vmhwm);
		}
		fclose(f);
	}
	fprintf(stderr, "PREADCOUNT calls=%ld bytes=%lld vmpeak_kb=%ld vmhwm_kb=%ld\n",
		calls, bytes, vmpeak, vmhwm);
}
