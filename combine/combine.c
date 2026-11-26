// SPDX-License-Identifier: GPL-2.0-or-later
/*
 *   Copyright (C) 2026 Shaopei Zhu <shaopei_1012@163.com>
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <getopt.h>
#include <errno.h>
#include <fcntl.h>
#include <locale.h>
#include <stdint.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/vfs.h>
#include <linux/types.h>
#include <linux/ioctl.h>

#include "exfat_ondisk.h"
#include "libexfat.h"

/* From <linux/exfat.h>, which may not be installed yet. */
#ifndef EXFAT_IOC_COMBINE
struct exfat_combine_args {
	__s32 src_fd;
	__u32 flags;
};

#define EXFAT_IOC_COMBINE	_IOW(0xEF, 0x10, struct exfat_combine_args)
#endif

/* From <linux/magic.h>. */
#ifndef EXFAT_SUPER_MAGIC
#define EXFAT_SUPER_MAGIC	0x2011BAB0
#endif

static void usage(void)
{
	fprintf(stderr, "Usage: exfatcombine [-v] DST SRC\n");
	fprintf(stderr, "Append the clusters of SRC to DST without copying data,\n");
	fprintf(stderr, "then remove SRC.\n");
	fprintf(stderr, "If the size of DST is not a multiple of the cluster size,\n");
	fprintf(stderr, "DST is first padded with zeroes up to the next cluster boundary.\n\n");
	fprintf(stderr, "\t-v | --verbose  Print how much was appended and where\n");
	fprintf(stderr, "\t-V | --version  Show version\n");
	fprintf(stderr, "\t-h | --help     Show help\n");

	exit(EXIT_FAILURE);
}

static struct option opts[] = {
	{"verbose",	no_argument,	NULL,	'v' },
	{"version",	no_argument,	NULL,	'V' },
	{"help",	no_argument,	NULL,	'h' },
	{"?",		no_argument,	NULL,	'?' },
	{NULL,		0,		NULL,	 0  }
};

/*
 * Clusters can only be appended at a cluster boundary, and the kernel
 * refuses a destination that does not end at one: write zeroes up to the
 * next boundary.  They are ordinary file data, so that nothing but what
 * was written is ever read back from the file.
 */
static int pad_dst(int fd, off_t size, off_t end)
{
	static const char zero[4096];

	while (size < end) {
		size_t len = end - size < (off_t)sizeof(zero) ?
			     (size_t)(end - size) : sizeof(zero);
		ssize_t n = pwrite(fd, zero, len, size);

		if (n < 0 && errno == EINTR)
			continue;
		if (n == 0)
			errno = EIO;
		if (n <= 0)
			return -1;
		size += n;
	}
	return 0;
}

/*
 * Remove the padding again, all or the part of it that was written, if
 * the clusters were not appended: DST is larger than @padded if they were.
 */
static void unpad_dst(int fd, const char *path, off_t size, off_t padded)
{
	struct stat st;

	if (size == padded)
		return;
	if (fstat(fd, &st) || st.st_size <= size || st.st_size > padded)
		return;
	if (ftruncate(fd, size))
		exfat_err("%s: could not remove the padding again: %s\n",
			  path, strerror(errno));
}

int main(int argc, char *argv[])
{
	struct exfat_combine_args args = { 0 };
	const char *dst_path, *src_path;
	bool verbose = false;
	struct stat dst_st, src_st;
	struct statfs sfs;
	off_t padded;
	int c, dst_fd, src_fd, err;
	int ret = EXIT_FAILURE;

	setlocale(LC_ALL, "");

	while ((c = getopt_long(argc, argv, "vVh?", opts, NULL)) != EOF) {
		switch (c) {
		case 'v':
			verbose = true;
			break;
		case 'V':
			show_version(stdout);
			exit(EXIT_SUCCESS);
		case 'h':
		case '?':
		default:
			usage();
		}
	}

	if (argc - optind != 2)
		usage();
	dst_path = argv[optind];
	src_path = argv[optind + 1];

	dst_fd = open(dst_path, O_WRONLY);
	if (dst_fd < 0) {
		exfat_err("open %s: %s\n", dst_path, strerror(errno));
		return EXIT_FAILURE;
	}

	/*
	 * The kernel requires SRC to be open for reading and writing, and
	 * leaves it as an empty file once its clusters belong to DST.
	 */
	src_fd = open(src_path, O_RDWR);
	if (src_fd < 0) {
		exfat_err("open %s: %s\n", src_path, strerror(errno));
		goto close_dst;
	}

	if (fstat(dst_fd, &dst_st) || fstat(src_fd, &src_st)) {
		exfat_err("stat: %s\n", strerror(errno));
		goto close_src;
	}

	if (!S_ISREG(dst_st.st_mode) || !S_ISREG(src_st.st_mode)) {
		exfat_err("%s and %s have to be regular files\n", dst_path,
			  src_path);
		goto close_src;
	}
	if (dst_st.st_dev == src_st.st_dev && dst_st.st_ino == src_st.st_ino) {
		exfat_err("%s and %s are the same file\n", dst_path, src_path);
		goto close_src;
	}

	/* Do not send the ioctl to another filesystem. */
	if (fstatfs(dst_fd, &sfs)) {
		exfat_err("statfs %s: %s\n", dst_path, strerror(errno));
		goto close_src;
	}
	if ((unsigned long)sfs.f_type != EXFAT_SUPER_MAGIC) {
		exfat_err("%s: not on an exFAT filesystem\n", dst_path);
		goto close_src;
	}
	if (dst_st.st_dev != src_st.st_dev) {
		exfat_err("%s and %s are not on the same filesystem\n",
			  dst_path, src_path);
		goto close_src;
	}

	args.src_fd = src_fd;
	padded = dst_st.st_size;
	err = ioctl(dst_fd, EXFAT_IOC_COMBINE, &args) ? errno : 0;

	/*
	 * The kernel refuses a DST that does not end at a cluster boundary
	 * with EINVAL, after everything else was checked and before anything
	 * was changed.  Only then pad DST and try again, so that nothing is
	 * written to DST for a request that fails for another reason.
	 * st_blksize is the cluster size on exFAT.
	 */
	if (err == EINVAL && dst_st.st_blksize &&
	    dst_st.st_size % dst_st.st_blksize) {
		padded += dst_st.st_blksize -
			  dst_st.st_size % dst_st.st_blksize;
		if (pad_dst(dst_fd, dst_st.st_size, padded)) {
			exfat_err("write padding to %s: %s\n", dst_path,
				  strerror(errno));
			unpad_dst(dst_fd, dst_path, dst_st.st_size, padded);
			goto close_src;
		}
		err = ioctl(dst_fd, EXFAT_IOC_COMBINE, &args) ? errno : 0;
	}

	if (err) {
		if (err == ENOTTY)
			exfat_err("%s: not supported by this kernel\n", dst_path);
		else if (err == EINVAL)
			/* the other causes were checked above */
			exfat_err("%s: has a range that was never written, write it first\n",
				  dst_path);
		else if (err == EUCLEAN)
			exfat_err("the filesystem was not unmounted cleanly, run fsck.exfat first\n");
		else
			exfat_err("combine %s into %s: %s\n", src_path, dst_path,
				  strerror(err));
		unpad_dst(dst_fd, dst_path, dst_st.st_size, padded);
		goto close_src;
	}

	if (verbose)
		printf("%s: appended %llu bytes at offset %llu, %llu zero bytes of padding\n",
		       dst_path, (unsigned long long)src_st.st_size,
		       (unsigned long long)padded,
		       (unsigned long long)(padded - dst_st.st_size));

	/* SRC is now empty; remove it. */
	if (unlink(src_path)) {
		exfat_err("remove %s: %s\n", src_path, strerror(errno));
		goto close_src;
	}

	ret = EXIT_SUCCESS;
close_src:
	close(src_fd);
close_dst:
	close(dst_fd);
	return ret;
}
