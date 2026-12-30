// SPDX-License-Identifier: GPL-2.0-or-later
/*
 *   Copyright (C) 2019 Namjae Jeon <linkinjeon@kernel.org>
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <sys/types.h>
#include <sys/stat.h>
#include <sys/ioctl.h>
#include <sys/sysmacros.h>
#include <unistd.h>
#include <fcntl.h>
#ifdef _POSIX_MAPPED_FILES
#include <sys/mman.h>
#endif
#include <sys/utsname.h>
#include <dirent.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <errno.h>
#include <wchar.h>
#include <limits.h>
#ifndef EXFAT_NO_IOSTATS
#define EXFAT_NO_IOSTATS (1)
#endif
#if !EXFAT_NO_IOSTATS
#include <time.h>
#endif
#include <assert.h>

#include "exfat_ondisk.h"
#include "libexfat.h"
#include "version.h"
#include "exfat_fs.h"
#include "exfat_dir.h"

unsigned int print_level  = EXFAT_INFO;
static int fd_devzero = -1;

const char *exfat_part_table_type_str[] = {
	"none",
	"MBR",
	"GPT",
};

/* Copied from dosfstools */
const char *dummy_bootcode =
	"\x0e"			/* push cs */
	"\x1f"			/* pop ds */
	"\xbe\x00\x00"		/* mov si, offset message_txt (to be filled later) */
/* write_msg: */
	"\xac"			/* lodsb */
	"\x22\xc0"		/* and al, al */
	"\x74\x0b"		/* jz key_press */
	"\x56"			/* push si */
	"\xb4\x0e"		/* mov ah, 0eh */
	"\xbb\x07\x00"		/* mov bx, 0007h */
	"\xcd\x10"		/* int 10h */
	"\x5e"			/* pop si */
	"\xeb\xf0"		/* jmp write_msg */
/* key_press: */
	"\x32\xe4"		/* xor ah, ah */
	"\xcd\x16"		/* int 16h */
	"\xcd\x19"		/* int 19h */
	"\xeb\xfe";		/* foo: jmp foo */
/* message_txt: */
#define DEFAULT_DUMMY_BOOTCODE_MSG \
	"This exFAT/GPT volume is not bootable.\r\n"\
	"Please insert a bootable disk and press any key to try again.\r\n"
const char *dummy_bootcode_msg = DEFAULT_DUMMY_BOOTCODE_MSG;
/* static_assert(sizeof(DEFAULT_DUMMY_BOOTCODE_MSG) - 1 <= EXFAT_MAX_BOOTCODE_MSGLEN); */

/*
 * I/O statistics data collection facilities
 *
 * If the boolean env var EXFAT_PRINT_IOSTAT is set, the utils including dump,
 * fsck and mkfs print I/O stats before exiting.
 *
 * This feature is disabled by default and can be enabled by configuring the
 * project like so:
 *
 *   ./configure --enable-iostats
 *
 * The code required for data collection may have some performance impact on
 * embedded systems. Please use with care.
 */

#if !EXFAT_NO_IOSTATS
/*
 * Compile in the data collection code only when explicitly enabled. This
 * avoids adding any I/O statistics overhead to the default build.
 */
/* Bit flags for io_stat.err and io_stat.ovf */

#define EXFAT_IOSTAT_READ	(0x01)
#define EXFAT_IOSTAT_WRITE	(0x02)
#define EXFAT_IOSTAT_DISCARD	(0x04)
#define EXFAT_IOSTAT_SYNC	(0x08)
#define EXFAT_IOSTAT_ERRMASK	(0x0F)
#define EXFAT_IOSTAT_ZEROOUT	(0x10)
/* When set in err, BLKSECDISCARD was involved in discard stats */
#define EXFAT_IOSTAT_SECURE	(0x20)

static struct {
	/* --- cacheline #1 --- */
	struct {
		off_t read;
		off_t write;
	} len;
	struct {
		struct timespec read;
		struct timespec write;
		struct timespec sync;
	} time;
	/* --- cacheline #2 (use these only when necessary) --- */
	struct {
		off_t len;
		struct timespec time;
	} discard;
	struct {
		off_t len;
		struct timespec time;
	} zero;
	int err;
	int ovf;
} io_stat;

/* timespec functions from libbsd (see timeradd(3bsd)) */

static inline void exfat_tsadd(const struct timespec *a, const struct timespec *b,
		struct timespec *res)
{
	res->tv_sec = a->tv_sec + b->tv_sec;
	res->tv_nsec = a->tv_nsec + b->tv_nsec;
	if (res->tv_nsec >= 1000000000L) {
		res->tv_sec++;
		res->tv_nsec -= 1000000000L;
	}
}

static inline void exfat_tssub(const struct timespec *a, const struct timespec *b,
		struct timespec *res)
{
	res->tv_sec = a->tv_sec - b->tv_sec;
	res->tv_nsec = a->tv_nsec - b->tv_nsec;
	if (res->tv_nsec < 0) {
		res->tv_sec--;
		res->tv_nsec += 1000000000L;
	}
}

static inline void exfat_getts(struct timespec *res)
{
	clock_gettime(CLOCK_MONOTONIC, res);
}

static inline off_t exfat_iostat_ofsadd(off_t a, off_t b, int f)
{
	a += b;
	if (a < 0)
		io_stat.ovf |= f;
	return a;
}
#endif

/*
 * Do getenv(), parse the value as integer, return true if non-zero. Return -1
 * if the env var is non-existent or not an integer value.
 */
static int get_intbool_envvar(const char *name)
{
	const char *env = getenv(name);

	if (env != NULL) {
		long v = -1;

		if (exfat_parse_long(env, &v) == 0 && v >= 0)
			return v != 0;
	}

	return -1;
}

void exfat_bitmap_set_range(struct exfat *exfat, unsigned char *bitmap,
			    clus_t start_clus, clus_t count)
{
	clus_t clus;

	if (!exfat_heap_clus(exfat, start_clus) ||
	    !exfat_heap_clus(exfat, start_clus + count - 1))
		return;

	clus = start_clus;
	while (clus < start_clus + count) {
		exfat_bitmap_set(bitmap, clus);
		clus++;
	}
}

static int exfat_bitmap_find_bit(struct exfat *exfat, unsigned char *bmap,
				 clus_t start_clu, clus_t *next,
				 int bit)
{
	clus_t last_clu;

	last_clu = le32_to_cpu(exfat->bs->bsx.clu_count) +
		EXFAT_FIRST_CLUSTER;
	while (start_clu < last_clu) {
		if (!!exfat_bitmap_get(bmap, start_clu) == bit) {
			*next = start_clu;
			return 0;
		}
		start_clu++;
	}
	return 1;
}

int exfat_bitmap_find_zero(struct exfat *exfat, unsigned char *bmap,
			   clus_t start_clu, clus_t *next)
{
	return exfat_bitmap_find_bit(exfat, bmap,
				     start_clu, next, 0);
}

int exfat_bitmap_find_one(struct exfat *exfat, unsigned char *bmap,
			  clus_t start_clu, clus_t *next)
{
	return exfat_bitmap_find_bit(exfat, bmap,
				     start_clu, next, 1);
}

unsigned int exfat_count_used_clusters(const void *bitmap, const size_t size,
		const unsigned int total_clus)
{
	const size_t content_len = DIV_ROUND_UP(total_clus, 8);
	const size_t lb_index = content_len - 1;
	const size_t calc_len = MIN(size, content_len);
	const unsigned int last_bits = total_clus % CHAR_BIT;
	const size_t lc = calc_len / sizeof(unsigned long);
	unsigned int ret = 0;

	assert((uintptr_t)bitmap % sizeof(unsigned long) == 0);

	for (size_t i = 0; i < lc; i++)
		ret += __builtin_popcountl(((unsigned long *)bitmap)[i]);
	for (size_t i = lc * sizeof(unsigned long); i < calc_len; i++)
		ret += __builtin_popcountl(((unsigned char *)bitmap)[i]);

	/*
	 * Subtract the garbage ones in the last byte that might have been
	 * counted. This is much simpler than trying to mask the last byte on
	 * the fly.
	 */
	if (lb_index < calc_len && last_bits != 0) {
		const unsigned char gmask = (1 << last_bits) - 1;
		unsigned char lb = ((unsigned char *)bitmap)[lb_index];

		lb &= ~gmask;
		ret -= __builtin_popcountl(lb);
	}

	return ret;
}

void boot_calc_checksum(const unsigned char *sector, size_t size,
		bool is_boot_sec, __le32 *checksum)
{
	size_t index;

	if (is_boot_sec) {
		for (index = 0; index < size; index++) {
			if ((index == 106) || (index == 107) || (index == 112))
				continue;
			*checksum = ((*checksum & 1) ? 0x80000000 : 0) +
				(*checksum >> 1) + sector[index];
		}
	} else {
		for (index = 0; index < size; index++) {
			*checksum = ((*checksum & 1) ? 0x80000000 : 0) +
				(*checksum >> 1) + sector[index];
		}
	}
}

void show_version(FILE *stream)
{
	fprintf(stream, "exfatprogs version : %s (%s)\n",
			EXFAT_PROGS_VERSION, EXFAT_PROGS_RELEASE_DATE);
}

static inline unsigned int sector_size_bits(unsigned int size)
{
	unsigned int bits = 8;

	do {
		bits++;
		size >>= 1;
	} while (size > 256);

	return bits;
}

static void exfat_set_default_cluster_size(struct exfat_blk_dev *bd,
		struct exfat_user_input *ui)
{
	if (7ULL * MB > bd->size)
		ui->cluster_size = 512;
	else if (256ULL * MB >= bd->size)
		ui->cluster_size = 4 * KB;
	else if (32ULL * GB >= bd->size)
		ui->cluster_size = 32 * KB;
	else
		ui->cluster_size = 128 * KB;
}

void exfat_init_user_input(struct exfat_user_input *ui)
{
	memset(ui, 0, sizeof(struct exfat_user_input));
	ui->writeable = true;
	ui->quick = true;
	ui->discard = true;
	ui->part_table = PART_TABLE_AUTO;
	ui->bootcode_msg = dummy_bootcode_msg;
}

void exfat_deinit_user_input(struct exfat_user_input *ui)
{
	/* nothing, yet */
}

void exfat_init_blk_dev_info(struct exfat_blk_dev *bd)
{
	memset(bd, 0, sizeof(*bd));
	bd->dev_fd = -1;
}

void exfat_deinit_blk_dev_info(struct exfat_blk_dev *bd)
{
	if (bd->dev_fd >= 0) {
		close(bd->dev_fd);
		bd->dev_fd = -1;
	}
}

static size_t count_dots(const char *s, const size_t n)
{
	size_t ret = 0;

	for (size_t i = 0; s[i] != 0 && i < n; i++)
		if (s[i] == '.')
			ret++;

	return ret;
}

static FILE *exfat_fopenat_ro(const int at, const char *path)
{
	int fd;
	FILE *ret;

	fd = openat(at, path, O_RDONLY);
	if (fd < 0)
		return NULL;

	ret = fdopen(fd, "r");
	if (ret == NULL) {
		close(fd);
		return NULL;
	}

	return ret;
}

static DIR *exfat_opendirat(const int at, const char *path)
{
	int fd;
	DIR *ret;

	fd = openat(at, path, O_RDONLY|O_DIRECTORY);
	if (fd < 0)
		return NULL;

	ret = fdopendir(fd);
	if (ret == NULL) {
		close(fd);
		return NULL;
	}

	return ret;
}

/* Read an unsigned long long integer value from the text file */
static bool exfat_read_textfile_ull(const int at, const char *path, unsigned long long *out)
{
	bool ret = false;
	FILE *fp;

	fp = exfat_fopenat_ro(at, path);
	if (fp == NULL)
		return false;

	ret = fscanf(fp, "%llu", out) == 1;
	fclose(fp);

	if (!ret)
		errno = EINVAL;

	return ret;
}

static bool exfat_is_file_symlink(const int at, const char *path)
{
	struct stat st;

	return fstatat(at, path, &st, AT_SYMLINK_NOFOLLOW) == 0 &&
		S_ISLNK(st.st_mode) != 0;
}

/*
 * The function is used to traverse sysfs only, so errors are not handled.
 * If the function should be repurposed, definitely handle errors as VFS
 * can throw EIO at your face at any given moment!
 *
 * (POSIX not addressing this can be considered the defect in the spec
 * itself)
 */
static bool exfat_dir_has_child(const int at, const char *path)
{
	const struct dirent *ent;
	bool ret = false;
	DIR *dir;

	dir = exfat_opendirat(at, path);
	if (dir == NULL)
		return false;

	while ((ent = readdir(dir)) != NULL) {
		/* Skip dots */
		switch (count_dots(ent->d_name, 2)) {
		case 1:
			if (ent->d_name[0] == '.' && ent->d_name[1] == 0)
				/* "." */
				continue;
			/* "X." ".X" */
			break;
		case 2:
			if (ent->d_name[2] == 0)
				/* ".." */
				continue;
			/* "..XXX" */
			break;
		}

		ret = true;
		break;
	}

	closedir(dir);
	return ret;
}

static int exfat_cmp_kernel_ver(const unsigned short *req)
{
	struct utsname uts;
	unsigned short parsed[3];
	int ret;

	if (uname(&uts) || exfat_parse_swver(uts.release, parsed))
		return -1;

	exfat_debug("Kernel version: %u.%u.%u\n", parsed[0], parsed[1], parsed[2]);

	ret = exfat_cmp_swver(req, parsed);
	return ret > 0 ? 1 : 0;
}

int exfat_get_blk_dev_info(struct exfat_user_input *ui,
		struct exfat_blk_dev *bd)
{
	static const unsigned short MIN_KERNEL_VER[3] = { 2, 6, 0 };
	char *pathname = NULL;
	int fd, ret = -1;
	off_t blk_dev_size;
	struct stat st;
	unsigned long long blk_dev_offset = 0;

	/* Assert kernel version >= 2.6 since a lot of interfaces in /sys/dev/block/ is relied upon.
	 * Other fs utils written in pre-2.6 had to make a lot of "juggling" to figure out the
	 * characteristics of the target block device. As exFAT is developed in 2010's, we can enjoy
	 * the luxury of the relatively recent sysfs interfaces at our disposal.
	 */
	switch (exfat_cmp_kernel_ver(MIN_KERNEL_VER)) {
	case -1:
		exfat_err("failed to get kernel version.\n");
		return -1;
	case 1:
		exfat_err("pre-2.6 kernel version not supported\n");
		return -1;
	}

	/*
	 * Neat trick: the extra one character is for causing open() to
	 * ENAMETOOLONG on (strlen(pathname) >= PATH_MAX)
	 */
	pathname = calloc(PATH_MAX + 1, 1);
	if (pathname == NULL) {
		exfat_err("Cannot allocate path string: out of memory\n");
		return -1;
	}

	fd = open(ui->dev_name, ui->writeable ? O_RDWR|O_EXCL : O_RDONLY);
	if (fd < 0) {
		exfat_err("open failed : %s, %s\n", ui->dev_name,
			strerror(errno));
		goto out;
	}

	blk_dev_size = lseek(fd, 0, SEEK_END);
	if (blk_dev_size <= 0) {
		exfat_err("invalid block device size(%s)\n",
			ui->dev_name);
		goto out;
	}

	if (fstat(fd, &st) == 0 && S_ISBLK(st.st_mode)) {
		unsigned long long v;
		int dirfd;

		bd->isblk = true;

		/*
		 * Open and hold the dir to avoid the TOCTOU condition where the
		 * device goes away mid-op. O_EXCL should prevent this, but
		 * the blockdev is not opened with that flag in read-only mode.
		 */
		snprintf(pathname, PATH_MAX + 1, "/sys/dev/block/%u:%u/",
			 major(st.st_rdev), minor(st.st_rdev));
		dirfd = open(pathname, O_RDONLY|O_DIRECTORY);
		if (dirfd >= 0) {
			if (exfat_read_textfile_ull(dirfd, "start", &blk_dev_offset))
				/*
				 * Linux kernel always reports partition offset
				 * in 512-byte units, regardless of sector size
				 */
				blk_dev_offset <<= 9;

			if (exfat_read_textfile_ull(dirfd, "partition", &v) && v != 0)
				bd->ispart = true;

			/*
			 * Problems with the prior art, get_block_linux_info() in dosfstools:
			 *
			 *  - What a mess!
			 *  - The project is licenced GPLv2 whilst exfatprogs is GPLv3'd
			 *  - It's based on the assumption that only dm(device mapper) and loop are
			 *    the only "virtual" types whilst a new type of "virtual" blockdev can
			 *    be added to the kernel. Not so future proof
			 *
			 * So, we really shouldn't just copy and paste that code into exfatprogs'
			 * codebase.
			 *
			 * Our approach is to assume a block dev without a 'device' symlink is
			 * "virtual"(example at the end of this comment block). This feature has
			 * existed since pre-2.6, so we can safely rely on it:
			 *
			 * https://git.kernel.org/pub/scm/linux/kernel/git/tglx/history.git/tree/drivers/base/class.c#n429
			 *
			 * Example scan command for your comprehension:
			 */
			// find /sys/dev/block/*/ -regextype egrep -regex '.*/(subsystem|device)' -printf '%p: %l\n' | sort
			bd->isdev = exfat_is_file_symlink(dirfd, "device");
			/*
			 * Grandfather clause from dosfstools: just to be absolutely sure, overturn
			 * the ruling if the device turns out to have any child
			 *
			 * This is not wrapped around an if statement so that the code path won't be
			 * optimised out therefore always be tested.
			 */
			bd->isdev &= !exfat_dir_has_child(dirfd, "slaves");

			/*
			 * Note that this attribute is what the device advertise itself as through
			 * the underlying transport interface. It has nothing to do with the fact
			 * that the device is actually removable or not. For example, it can be 0
			 * for mmcblk.
			 */
			if (exfat_read_textfile_ull(dirfd, "removable", &v) && v != 0)
				bd->isremov = true;

			exfat_read_textfile_ull(dirfd, "alignment_offset", &bd->alignment_offset);

			close(dirfd);
		}
	}

	bd->dev_fd = fd;
	bd->offset = blk_dev_offset;
	bd->size = blk_dev_size;
	if (!ui->cluster_size)
		exfat_set_default_cluster_size(bd, ui);

	if (!ui->boundary_align)
		ui->boundary_align = DEFAULT_BOUNDARY_ALIGNMENT;

	bd->dev_sector_size = 0;
	if (ioctl(fd, BLKSSZGET, &bd->dev_sector_size) < 0)
		bd->dev_sector_size = 0;

	if (ui->sector_size)
		bd->sector_size = ui->sector_size;
	else if (bd->dev_sector_size == 0)
		bd->sector_size = DEFAULT_SECTOR_SIZE;
	else
		bd->sector_size = bd->dev_sector_size;
	bd->sector_size_bits = sector_size_bits(bd->sector_size);
	bd->num_sectors = blk_dev_size / bd->sector_size;
	bd->num_clusters = blk_dev_size / ui->cluster_size;

	exfat_debug("Block device name      : %s\n",   ui->dev_name);
	exfat_debug("Block device offset    : %llu\n", bd->offset);
	exfat_debug("Block device size      : %llu\n", bd->size);
	exfat_debug("Block sector size      : %u\n",   bd->sector_size);
	exfat_debug("Number of the sectors  : %llu\n", bd->num_sectors);
	exfat_debug("Number of the clusters : %u\n",   bd->num_clusters);
	exfat_debug("Is block device        : %d\n",   bd->isblk);
	exfat_debug("Is partition           : %d\n",   bd->ispart);
	exfat_debug("Is real device         : %d\n",   bd->isdev);
	exfat_debug("Is removable           : %d\n",   bd->isremov);

	ret = 0;
	bd->dev_fd = fd;
	fd = -1;
out:
	free(pathname);
	if (fd >= 0)
		close(fd);

	return ret;
}

static exfat_ioerror_callback_t ioerror_cb;
static void *ioerror_cb_ctx;
static bool ioerror_entered;

const char *exfat_what_ioerror_str(enum exfat_what_ioerror w)
{
	switch (w) {
	case EXFAT_IOERROR_READ:	return "read";
	case EXFAT_IOERROR_WRITE:	return "write";
	case EXFAT_IOERROR_ZERO:	return "zeroing";
	case EXFAT_IOERROR_DISCARD:	return "discard";
	case EXFAT_IOERROR_SYNC:	return "sync";
	}
	return NULL;
}

void exfat_set_ioerror_callback(exfat_ioerror_callback_t cb, void *ctx)
{
	ioerror_cb = cb;
	ioerror_cb_ctx = ctx;
}

/* Make sure errno is preserved before calling it! */
static void do_ioerror_callback(enum exfat_what_ioerror what, int fd, off_t ofs,
		off_t size, const void *buf)
{
	int saved_errno;

	if (ioerror_cb == NULL)
		return;
	/* prevent recursive callback */
	assert(!ioerror_entered);

	ioerror_entered = true;
	saved_errno = errno;
	ioerror_cb(what, saved_errno, fd, ofs, size, buf, ioerror_cb_ctx);
	errno = saved_errno;
	ioerror_entered = false;
}

ssize_t exfat_read(int fd, void *buf, size_t size_in, off_t offset)
{
	int ret;
	off_t size = size_in;

	if (size > SSIZE_MAX)
		size = SSIZE_MAX;

	ret = exfat_read2(fd, buf, &size, &offset);
	if (ret < 0)
		return ret;
	return size_in - (size_t)size;
}

int exfat_read2(int fd, void *buf, off_t *size, off_t *offset)
{
	uint8_t *m = buf;
	size_t rem;
	ssize_t size_read;
	int ret = 0;
#if !EXFAT_NO_IOSTATS
	struct timespec ts_a, ts_b;

	exfat_getts(&ts_a);
#endif

	while (*size > 0) {
		rem = (size_t)MIN(*size, SSIZE_MAX);

		size_read = *offset >= 0 ?
			pread(fd, m, rem, *offset) :
			read(fd, m, rem);
		if (size_read == 0) {
			ret = 1;
			goto out;
		}
		if (size_read < 0) {
#if !EXFAT_NO_IOSTATS
			io_stat.err |= EXFAT_IOSTAT_READ;
#endif
			ret = -errno;
			do_ioerror_callback(EXFAT_IOERROR_READ, fd, *offset, rem, m);
			goto out;
		}
		assert((size_t)size_read <= rem);

#if !EXFAT_NO_IOSTATS
		io_stat.len.read = exfat_iostat_ofsadd(io_stat.len.read,
							       size_read, EXFAT_IOSTAT_READ);
#endif
		m += size_read;
		*size -= size_read;
		if (*offset >= 0)
			*offset += size_read;
	}
out:
#if !EXFAT_NO_IOSTATS
	exfat_getts(&ts_b);

	exfat_tssub(&ts_b, &ts_a, &ts_b);
	exfat_tsadd(&ts_b, &io_stat.time.read, &io_stat.time.read);
#endif

	return ret;
}

bool exfat_read_full(int fd, void *buf, size_t size, off_t offset)
{
	const ssize_t ret = exfat_read(fd, buf, size, offset);

	return ret >= 0 && (size_t)ret == size;
}

ssize_t exfat_write(int fd, const void *buf, size_t size_in, off_t offset)
{
	int ret;
	off_t size = size_in;

	if (size > SSIZE_MAX)
		size = SSIZE_MAX;

	ret = exfat_write2(fd, buf, &size, &offset);
	if (ret)
		return ret;
	return size_in - (size_t)size;
}

int exfat_write2(int fd, const void *buf, off_t *size, off_t *offset)
{
	const uint8_t *m = buf;
	size_t rem;
	ssize_t size_written;
	int ret = 0;
#if !EXFAT_NO_IOSTATS
	struct timespec ts_a, ts_b;

	exfat_getts(&ts_a);
#endif

	while (*size > 0) {
		rem = (size_t)MIN(*size, SSIZE_MAX);

		size_written = *offset >= 0 ?
			pwrite(fd, m, rem, *offset) :
			write(fd, m, rem);
		if (size_written == 0) {
			/* the dark corner of POSIX: we mirror glibc's defence mechanism here */
			exfat_debug("pwrite() returned zero. This VFS is doing something fishy!");
			ret = -EIO;
			errno = EIO;
			goto callback;
		}
		if (size_written < 0) {
#if !EXFAT_NO_IOSTATS
			io_stat.err |= EXFAT_IOSTAT_WRITE;
#endif
			ret = -errno;
			goto callback;
		}
		assert((size_t)size_written <= rem);

#if !EXFAT_NO_IOSTATS
		io_stat.len.write = exfat_iostat_ofsadd(io_stat.len.write,
							 size_written, EXFAT_IOSTAT_WRITE);
#endif
		m += size_written;
		*size -= size_written;
		if (*offset >= 0)
			*offset += size_written;
	}
	goto out;

callback:
	do_ioerror_callback(EXFAT_IOERROR_WRITE, fd, *offset, rem, m);
out:
#if !EXFAT_NO_IOSTATS
	exfat_getts(&ts_b);

	exfat_tssub(&ts_b, &ts_a, &ts_b);
	exfat_tsadd(&ts_b, &io_stat.time.write, &io_stat.time.write);
#endif

	return ret;
}

bool exfat_write_full(int fd, const void *buf, size_t size, off_t offset)
{
	const ssize_t ret = exfat_write(fd, buf, size, offset);

	return ret >= 0 && (size_t)ret == size;
}

int exfat_write_zero(int fd, off_t size, off_t offset)
{
	return exfat_write_zero2(fd, size, offset, 0);
}

int exfat_write_zero2(int fd, off_t size, off_t offset, size_t bs)
{
	bool mapped = false;
	const void *zm;
	int ret = 0;
	size_t iter_size;
	ssize_t wsize;
#if !EXFAT_NO_IOSTATS
	struct timespec ts_a, ts_b;
#endif

	if (bs == 0)
		bs = 4 * KB;

	zm = exfat_map_zeromem(bs, &mapped);
	if (zm == NULL)
		return -errno;

#if !EXFAT_NO_IOSTATS
	exfat_getts(&ts_a);
#endif

	while (size > 0) {
		iter_size = (size_t)MIN(size, SSIZE_MAX);
		iter_size = MIN(iter_size, bs);

		wsize = offset >= 0 ?
			pwrite(fd, zm, iter_size, offset) :
			write(fd, zm, iter_size);

		if (wsize <= 0) {
#if !EXFAT_NO_IOSTATS
			io_stat.err |= EXFAT_IOSTAT_WRITE;
#endif
			ret = -EIO;
			/*
			 * The callback could see a different errno than EIO
			 * whilst the function returns -EIO...
			 */
			if (wsize == 0)
				errno = EIO;
			do_ioerror_callback(EXFAT_IOERROR_ZERO, fd, offset, size, NULL);
			goto out;
		}

#if !EXFAT_NO_IOSTATS
		io_stat.len.write = exfat_iostat_ofsadd(io_stat.len.write,
							wsize, EXFAT_IOSTAT_WRITE);
#endif
		size -= wsize;
		if (offset >= 0)
			offset += wsize;
	}

out:
#if !EXFAT_NO_IOSTATS
	exfat_getts(&ts_b);

	exfat_tssub(&ts_b, &ts_a, &ts_b);
	exfat_tsadd(&ts_b, &io_stat.time.write, &io_stat.time.write);
#endif

	exfat_unmap_mm(zm, bs, &mapped);
	return ret;
}

int exfat_fsync(int fd)
{
	int ret;
#if !EXFAT_NO_IOSTATS
	struct timespec ts_a, ts_b;

	exfat_getts(&ts_a);
#endif
	ret = fsync(fd);
	if (ret)
		do_ioerror_callback(EXFAT_IOERROR_SYNC, fd, -1, -1, NULL);
#if !EXFAT_NO_IOSTATS
	exfat_getts(&ts_b);

	exfat_tssub(&ts_b, &ts_a, &ts_b);
	exfat_tsadd(&ts_b, &io_stat.time.sync, &io_stat.time.sync);
	if (ret)
		io_stat.err |= EXFAT_IOSTAT_SYNC;
#endif

	return ret;
}

static int issue_blockrange_ioctl(int fd, int cmd, uint64_t start, uint64_t len)
{
	uint64_t range[2] = { start, len };
#if !EXFAT_NO_IOSTATS
	struct timespec ts_a, ts_b;

	exfat_getts(&ts_a);
#endif
	if (ioctl(fd, cmd, &range) < 0)
		return errno;
#if !EXFAT_NO_IOSTATS
	exfat_getts(&ts_b);
	exfat_tssub(&ts_b, &ts_a, &ts_b);

#if defined(BLKSECDISCARD) && defined(BLKDISCARD)
	if (cmd == BLKSECDISCARD) {
		io_stat.err |= EXFAT_IOSTAT_SECURE;
		cmd = BLKDISCARD;
	}
#endif
	switch (cmd) {
#ifdef BLKDISCARD
	case BLKDISCARD:
		exfat_tsadd(&ts_b, &io_stat.discard.time, &io_stat.discard.time);
		io_stat.discard.len = exfat_iostat_ofsadd(io_stat.discard.len,
							  len, EXFAT_IOSTAT_DISCARD);
		break;
#endif
#ifdef BLKZEROOUT
	case BLKZEROOUT:
		exfat_tsadd(&ts_b, &io_stat.zero.time, &io_stat.zero.time);
		io_stat.zero.len = exfat_iostat_ofsadd(io_stat.zero.len, len,
						       EXFAT_IOSTAT_ZEROOUT);
		break;
#endif
	}
#endif

	return 0;
}

int exfat_discard_blocks(int fd, uint64_t start, uint64_t len)
{
#ifdef BLKDISCARD
	int ret = issue_blockrange_ioctl(fd, BLKDISCARD, start, len);

	if (ret)
		do_ioerror_callback(EXFAT_IOERROR_DISCARD, fd, start, len, NULL);
	return ret;
#else
	return ENOSYS;
#endif
}

int exfat_secerase_blocks(int fd, uint64_t start, uint64_t len)
{
#ifdef BLKSECDISCARD
	int ret = issue_blockrange_ioctl(fd, BLKSECDISCARD, start, len);

	if (ret)
		do_ioerror_callback(EXFAT_IOERROR_DISCARD, fd, start, len, NULL);
	return ret;
#else
	return ENOSYS;
#endif
}

int exfat_zeroout_blocks(int fd, uint64_t start, uint64_t len)
{
#ifdef BLKZEROOUT
	int ret = issue_blockrange_ioctl(fd, BLKZEROOUT, start, len);

	if (ret)
		do_ioerror_callback(EXFAT_IOERROR_ZERO, fd, start, len, NULL);
	return ret;
#else
	return ENOSYS;
#endif
}

size_t exfat_utf16_len(const __le16 *str, size_t max_size)
{
	size_t i = 0;

	while (le16_to_cpu(str[i]) && i < max_size)
		i++;
	return i;
}

ssize_t exfat_utf16_enc(const char *in_str, __u16 *out_str, size_t out_size)
{
	size_t mbs_len, out_len, i;
	wchar_t *wcs;

	mbs_len = mbstowcs(NULL, in_str, 0);
	if (mbs_len == (size_t)-1) {
		if (errno == EINVAL || errno == EILSEQ)
			exfat_err("invalid character sequence in current locale\n");
		return -errno;
	}

	wcs = calloc(mbs_len+1, sizeof(wchar_t));
	if (!wcs)
		return -ENOMEM;

	/* First convert multibyte char* string to wchar_t* string */
	if (mbstowcs(wcs, in_str, mbs_len+1) == (size_t)-1) {
		if (errno == EINVAL || errno == EILSEQ)
			exfat_err("invalid character sequence in current locale\n");
		free(wcs);
		return -errno;
	}

	/* Convert wchar_t* string (sequence of code points) to UTF-16 string */
	for (i = 0, out_len = 0; i < mbs_len; i++) {
		if (2*(out_len+1) > out_size ||
		    (wcs[i] >= 0x10000 && 2*(out_len+2) > out_size)) {
			exfat_err("input string is too long\n");
			free(wcs);
			return -E2BIG;
		}

		/* Encode code point above Plane0 as UTF-16 surrogate pair */
		if (wcs[i] >= 0x10000) {
			out_str[out_len++] =
			  cpu_to_le16(((wcs[i] - 0x10000) >> 10) + 0xD800);
			wcs[i] = ((wcs[i] - 0x10000) & 0x3FF) + 0xDC00;
		}

		out_str[out_len++] = cpu_to_le16(wcs[i]);
	}

	free(wcs);
	return 2*out_len;
}

ssize_t exfat_utf16_dec(const __u16 *in_str, size_t in_len,
			char *out_str, size_t out_size)
{
	size_t wcs_len, out_len, c_len, i;
	char c_str[MB_LEN_MAX];
	wchar_t *wcs;
	mbstate_t ps;
	wchar_t w;

	wcs = calloc(in_len/2+1, sizeof(wchar_t));
	if (!wcs)
		return -ENOMEM;

	/* First convert UTF-16 string to wchar_t* string */
	for (i = 0, wcs_len = 0; i < in_len/2; i++, wcs_len++) {
		wcs[wcs_len] = le16_to_cpu(in_str[i]);
		/*
		 * If wchar_t can store code point above Plane0
		 * then unpack UTF-16 surrogate pair to code point
		 */
#if WCHAR_MAX >= 0x10FFFF
		if (wcs[wcs_len] >= 0xD800 && wcs[wcs_len] <= 0xDBFF &&
		    i+1 < in_len/2) {
			w = le16_to_cpu(in_str[i+1]);
			if (w >= 0xDC00 && w <= 0xDFFF) {
				wcs[wcs_len] = 0x10000 +
					       ((wcs[wcs_len] - 0xD800) << 10) +
					       (w - 0xDC00);
				i++;
			}
		}
#endif
	}

	memset(&ps, 0, sizeof(ps));

	/* And then convert wchar_t* string to multibyte char* string */
	for (i = 0, out_len = 0, c_len = 0; i <= wcs_len; i++) {
		c_len = wcrtomb(c_str, wcs[i], &ps);
		/*
		 * If character is non-representable in current locale then
		 * try to store it as Unicode replacement code point U+FFFD
		 */
		if (c_len == (size_t)-1 && errno == EILSEQ)
			c_len = wcrtomb(c_str, 0xFFFD, &ps);
		/* If U+FFFD is also non-representable, try question mark */
		if (c_len == (size_t)-1 && errno == EILSEQ)
			c_len = wcrtomb(c_str, L'?', &ps);
		/* If also (7bit) question mark fails then we cannot do more */
		if (c_len == (size_t)-1) {
			exfat_err("invalid UTF-16 sequence\n");
			free(wcs);
			return -errno;
		}
		if (out_len+c_len > out_size) {
			exfat_err("input string is too long\n");
			free(wcs);
			return -E2BIG;
		}
		memcpy(out_str+out_len, c_str, c_len);
		out_len += c_len;
	}

	free(wcs);

	/* Last iteration of above loop should have produced null byte */
	if (c_len == 0 || out_str[out_len-1] != 0) {
		exfat_err("invalid UTF-16 sequence\n");
		return -errno;
	}

	return out_len-1;
}

/* 512 B..4 KiB sectors, clusters up to 32 MiB: bounds both shift counts. */
static bool valid_boot_size_bits(unsigned char sect_size_bits,
		unsigned char sect_per_clus_bits)
{
	return sect_size_bits >= 9 && sect_size_bits <= 12 &&
		sect_per_clus_bits <= 25 - sect_size_bits;
}

off_t exfat_get_root_entry_offset(struct exfat_blk_dev *bd)
{
	struct pbr *bs;
	bool ret;
	unsigned int cluster_size, sector_size;
	off_t root_clu_off;

	bs = malloc(EXFAT_MAX_SECTOR_SIZE);
	if (!bs) {
		exfat_err("failed to allocate memory\n");
		return -ENOMEM;
	}

	ret = exfat_read_full(bd->dev_fd, bs, EXFAT_MAX_SECTOR_SIZE, 0);
	if (!ret) {
		exfat_err("boot sector read failed: %d\n", errno);
		free(bs);
		return -1;
	}

	if (memcmp(bs->bpb.oem_name, "EXFAT   ", 8) != 0) {
		exfat_err("Bad fs_name in boot sector, which does not describe a valid exfat filesystem\n");
		free(bs);
		return -1;
	}

	if (!valid_boot_size_bits(bs->bsx.sect_size_bits,
				  bs->bsx.sect_per_clus_bits)) {
		exfat_err("bogus sector or cluster size bits: %u, %u\n",
			  bs->bsx.sect_size_bits, bs->bsx.sect_per_clus_bits);
		free(bs);
		return -1;
	}

	sector_size = 1 << bs->bsx.sect_size_bits;
	cluster_size = (1 << bs->bsx.sect_per_clus_bits) * sector_size;
	root_clu_off = le32_to_cpu(bs->bsx.clu_offset) * sector_size +
		(le32_to_cpu(bs->bsx.root_cluster) - EXFAT_RESERVED_CLUSTERS) *
		cluster_size;
	free(bs);

	return root_clu_off;
}

char *exfat_conv_volume_label(struct exfat_dentry *vol_entry)
{
	char *volume_label;
	__le16 disk_label[VOLUME_LABEL_MAX_LEN];

	volume_label = malloc(VOLUME_LABEL_BUFFER_SIZE);
	if (!volume_label) {
		exfat_err("Cannot allocate volume_label: out of memory\n");
		return NULL;
	}

	if (vol_entry->vol_char_cnt > VOLUME_LABEL_MAX_LEN) {
		exfat_err("too long label. %d\n", vol_entry->vol_char_cnt);
		free(volume_label);
		return NULL;
	}

	memcpy(disk_label, vol_entry->vol_label, sizeof(disk_label));
	memset(volume_label, 0, VOLUME_LABEL_BUFFER_SIZE);
	if (exfat_utf16_dec(disk_label, vol_entry->vol_char_cnt*2,
		volume_label, VOLUME_LABEL_BUFFER_SIZE) < 0) {
		exfat_err("failed to decode volume label\n");
		free(volume_label);
		return NULL;
	}

	return volume_label;
}

int exfat_read_volume_label(struct exfat *exfat)
{
	struct exfat_dentry *dentry;
	int err;
	__le16 disk_label[VOLUME_LABEL_MAX_LEN];
	struct exfat_lookup_filter filter = {
		.in.type = EXFAT_VOLUME,
		.in.dentry_count = 0,
		.in.filter = NULL,
	};

	err = exfat_lookup_dentry_set(exfat, exfat->root, &filter);
	if (err)
		return err;

	dentry = filter.out.dentry_set;

	if (dentry->vol_char_cnt == 0)
		goto out;

	if (dentry->vol_char_cnt > VOLUME_LABEL_MAX_LEN) {
		exfat_err("too long label. %d\n", dentry->vol_char_cnt);
		err = -EINVAL;
		goto out;
	}

	memcpy(disk_label, dentry->vol_label, sizeof(disk_label));
	if (exfat_utf16_dec(disk_label, dentry->vol_char_cnt*2,
		exfat->volume_label, sizeof(exfat->volume_label)) < 0) {
		exfat_err("failed to decode volume label\n");
		err = -EINVAL;
		goto out;
	}

	exfat_info("label: %s\n", exfat->volume_label);
out:
	free(filter.out.dentry_set);
	return err;
}

int exfat_set_volume_label(struct exfat *exfat, char *label_input)
{
	struct exfat_dentry *pvol;
	struct exfat_dentry_loc loc;
	__u16 volume_label[VOLUME_LABEL_MAX_LEN];
	int volume_label_len, dcount, err;

	struct exfat_lookup_filter filter = {
		.in.type = EXFAT_VOLUME,
		.in.dentry_count = 1,
		.in.filter = NULL,
	};

	err = exfat_lookup_dentry_set(exfat, exfat->root, &filter);
	if (!err) {
		pvol = filter.out.dentry_set;
		dcount = filter.out.dentry_count;
		memset(pvol->vol_label, 0, sizeof(pvol->vol_label));
	} else {
		pvol = calloc(1, sizeof(struct exfat_dentry));
		if (!pvol)
			return -ENOMEM;

		dcount = 1;
		pvol->type = EXFAT_VOLUME;
	}

	volume_label_len = exfat_utf16_enc(label_input,
			volume_label, sizeof(volume_label));
	if (volume_label_len < 0) {
		exfat_err("failed to encode volume label\n");
		err = -1;
		goto out;
	}

	pvol->vol_char_cnt = volume_label_len/2;
	err = exfat_check_name(volume_label, pvol->vol_char_cnt);
	if (err != pvol->vol_char_cnt) {
		exfat_err("volume label contain invalid character(%c)\n",
				le16_to_cpu(label_input[err]));
		err = -1;
		goto out;
	}

	memcpy(pvol->vol_label, volume_label, volume_label_len);

	loc.parent = exfat->root;
	loc.file_offset = filter.out.file_offset;
	loc.dev_offset = filter.out.dev_offset;
	err = exfat_add_dentry_set(exfat, &loc, pvol, dcount, false);
	exfat_info("new label: %s\n", label_input);

out:
	free(pvol);

	return err;
}

int exfat_parse_guid(__u8 *guid, const char *input, const char *type)
{
	__u8 buf[EXFAT_GUID_LEN];
	int i, j, zero_len = 0;
	int len = strlen(input);

	if (type == NULL)
		type = "GUID";

	if (len != EXFAT_GUID_LEN * 2 && len != EXFAT_GUID_LEN * 2 + 4) {
		exfat_err("invalid format for %s\n", type);
		return -EINVAL;
	}

	for (i = 0, j = 0; i < len; i++) {
		unsigned char ch = input[i];

		if (ch >= '0' && ch <= '9')
			ch -= '0';
		else if (ch >= 'a' && ch <= 'f')
			ch -= 'a' - 0xA;
		else if (ch >= 'A' && ch <= 'F')
			ch -= 'A' - 0xA;
		else if (ch == '-' && len == EXFAT_GUID_LEN * 2 + 4 &&
			 (i == 8 || i == 13 || i == 18 || i == 23))
			continue;
		else {
			exfat_err("invalid character '%c' for %s\n", ch, type);
			return -EINVAL;
		}

		if (j & 1)
			buf[j >> 1] |= ch;
		else
			buf[j >> 1] = ch << 4;

		j++;

		if (ch == 0)
			zero_len++;
	}

	if (zero_len == EXFAT_GUID_LEN * 2) {
		exfat_err("%s is invalid for %s\n", input, type);
		return -EINVAL;
	}

	guid[0] = buf[3];
	guid[1] = buf[2];
	guid[2] = buf[1];
	guid[3] = buf[0];

	guid[4] = buf[5];
	guid[5] = buf[4];

	guid[6] = buf[7];
	guid[7] = buf[6];

	guid[8] = buf[8];
	guid[9] = buf[9];

	guid[10] = buf[10];
	guid[11] = buf[11];
	guid[12] = buf[12];
	guid[13] = buf[13];
	guid[14] = buf[14];
	guid[15] = buf[15];

	return 0;
}

int exfat_read_volume_guid(struct exfat *exfat)
{
	int err;
	uint16_t checksum = 0;
	struct exfat_dentry *dentry;
	struct exfat_lookup_filter filter = {
		.in.type = EXFAT_GUID,
		.in.dentry_count = 1,
		.in.filter = NULL,
	};

	err = exfat_lookup_dentry_set(exfat, exfat->root, &filter);
	if (err)
		return err;

	dentry = filter.out.dentry_set;
	exfat_calc_dentry_checksum(dentry, &checksum, true);

	if (cpu_to_le16(checksum) == dentry->dentry.guid.checksum)
		exfat_print_guid(exfat_info, "GUID", dentry->dentry.guid.guid);
	else
		exfat_info("GUID is corrupted, please delete it or set a new one\n");

	free(dentry);

	return err;
}

int __exfat_set_volume_guid(struct exfat_dentry *dentry, const char *guid)
{
	int err;
	uint16_t checksum = 0;

	memset(dentry, 0, sizeof(*dentry));
	dentry->type = EXFAT_GUID;

	err = exfat_parse_guid(dentry->dentry.guid.guid, guid, "volume GUID");
	if (err)
		return err;

	exfat_calc_dentry_checksum(dentry, &checksum, true);
	dentry->dentry.guid.checksum = cpu_to_le16(checksum);

	return 0;
}

/*
 * Create/Update/Delete GUID dentry in root directory
 *
 * create/update GUID if @guid is not NULL.
 * delete GUID if @guid is NULL.
 */
int exfat_set_volume_guid(struct exfat *exfat, const char *guid)
{
	struct exfat_dentry *dentry;
	struct exfat_dentry_loc loc;
	int err;

	struct exfat_lookup_filter filter = {
		.in.type = EXFAT_GUID,
		.in.dentry_count = 1,
		.in.filter = NULL,
	};

	err = exfat_lookup_dentry_set(exfat, exfat->root, &filter);
	if (!err) {
		/* GUID entry is found */
		dentry = filter.out.dentry_set;
	} else {
		/* no GUID to delete */
		if (guid == NULL)
			return 0;

		dentry = calloc(1, sizeof(*dentry));
		if (!dentry)
			return -ENOMEM;
	}

	if (guid) {
		/* Set GUID */
		err = __exfat_set_volume_guid(dentry, guid);
		if (err)
			goto out;
	} else {
		/* Delete GUID */
		dentry->type &= ~EXFAT_INVAL;
	}

	loc.parent = exfat->root;
	loc.file_offset = filter.out.file_offset;
	loc.dev_offset = filter.out.dev_offset;
	err = exfat_add_dentry_set(exfat, &loc, dentry, 1, false);
	if (!err) {
		if (guid)
			exfat_print_guid(exfat_info, "new GUID", dentry->dentry.guid.guid);
		else
			exfat_info("GUID is deleted\n");
	}

out:
	free(dentry);

	return err;
}

static inline void exfat_report_verify_mismatch(const uint8_t *w, const uint8_t *r,
		const off_t off, const size_t len, const char *what)
{
	for (size_t i = 0; i < len; i++) {
		if (w[i] == r[i])
			continue;

		exfat_debug("%s verify mismatch (off=%llu, written=%02X, readback=%02X)\n",
			what, (unsigned long long)off + i, w[i], r[i]);
	}
}

int exfat_check_written_data(struct exfat_blk_dev *bd,
				const void *buf, size_t len,
				off_t off, const char *what)
{
	const size_t sector = bd->sector_size;
	void *verify = NULL;
	const void *zm = NULL;
	bool zmapped = false;
	int ret = 0;
	int flags;

	assert(sector > 0);

	if (len == 0)
		return 0;

	ret = exfat_fsync(bd->dev_fd);
	if (ret)
		return ret;

	flags = fcntl(bd->dev_fd, F_GETFL);

	off_t aligned_off = off & ~((off_t)sector - 1); /* this is evil */
	off_t head = off - aligned_off;
	off_t aligned_len = ((head + len + sector - 1) / sector) * sector;

	assert(head >= 0 && head < (off_t)sector);
	assert(aligned_len > 0 && aligned_len >= (off_t)len);

	if (posix_memalign(&verify, sector, (size_t)aligned_len))
		return -errno;
	memset(verify, 0, (size_t)aligned_len);

	if (buf == NULL) {
		zm = exfat_map_zeromem(len, &zmapped);
		if (zm == NULL) {
			ret = -errno;
			goto out;
		}

		buf = zm;
	}

	fcntl(bd->dev_fd, F_SETFL, flags|O_DIRECT);
	ret = exfat_read2(bd->dev_fd, verify, &aligned_len, &aligned_off);
	if (ret) {
		exfat_debug("%s verify read failed (off=%llu, len=%llu)\n", what,
				(unsigned long long)aligned_off,
				(unsigned long long)aligned_len);
		ret = -EIO;
		goto out;
	}

	if (memcmp(buf, (const uint8_t *)verify + (size_t)head, len) != 0) {
		exfat_report_verify_mismatch(buf,
				(const uint8_t *)verify + (size_t)head, off, len, what);
		ret = -EIO;
		goto out;
	}

out:
	free(verify);
	exfat_unmap_mm(zm, len, &zmapped);
	fcntl(bd->dev_fd, F_SETFL, flags);

	return ret;
}

int exfat_open_fd_devzero(void)
{
#ifdef _POSIX_MAPPED_FILES
	if (fd_devzero < 0) {
		fd_devzero = open("/dev/zero", O_RDONLY);
		if (fd_devzero < 0)
			return -errno;
	}
#else
	return -ENOSYS;
#endif
	return 0;
}

void exfat_close_fd_devzero(void)
{
	if (fd_devzero < 0)
		return;
	close(fd_devzero);
	fd_devzero = -1;
}

static void *exfat_do_map_zerodev(const size_t len, bool *mapped, int prot, int flags)
{
	void *ret;

	if (len == 0)
		return NULL;

#ifdef _POSIX_MAPPED_FILES
	if (fd_devzero >= 0) {
		assert(prot > 0 && flags > 0);
		ret = mmap(NULL, len, prot, flags, fd_devzero, 0);

		assert(ret != NULL);
		if (ret != MAP_FAILED) {
			*mapped = true;
			return ret;
		}
	} else if (*mapped) {
		errno = EBADFD;
		return NULL;
	}
#else
	if (*mapped) {
		errno = ENOSYS;
		return NULL;
	}
#endif
	ret = calloc(len, 1);
	if (ret != NULL)
		*mapped = false;

	return ret;
}

const void *exfat_map_zeromem(const size_t len, bool *mapped)
{
	int prot = -1;
	int flags = -1;

#ifdef _POSIX_MAPPED_FILES
	prot = PROT_READ;
	flags = MAP_SHARED;
#endif
	return exfat_do_map_zerodev(len, mapped, prot, flags);
}

void *exfat_map_blankmem(const size_t len, bool *mapped)
{
	int prot = -1;
	int flags = -1;

#if defined(_POSIX_MAPPED_FILES) && defined(MAP_NORESERVE)
	prot = PROT_READ|PROT_WRITE;
	flags = MAP_PRIVATE|MAP_NORESERVE;
#endif
	return exfat_do_map_zerodev(len, mapped, prot, flags);
}

int exfat_unmap_mm(const void *m, const size_t len, bool *mapped)
{
	if (m == NULL)
		return 0;

#ifdef _POSIX_MAPPED_FILES
	if (*mapped) {
		*mapped = false;
		if (len > 0)
			return munmap((void *)m, len);
		return 0;
	}
#else
	(void)mapped;
#endif
	free((void *)m);
	(void)len;

	return 0;
}

int exfat_read_sector(struct exfat_blk_dev *bd, void *buf, unsigned long long sec_off)
{
	const unsigned long long offset = sec_off * bd->sector_size;

	/* integer overflow check */
	assert(bd->sector_size < UINT_MAX);

	if (!exfat_read_full(bd->dev_fd, buf, bd->sector_size, offset)) {
		exfat_err("read failed, sec_off : %llu\n", sec_off);
		return -1;
	}
	return 0;
}

int exfat_write_sector(struct exfat_blk_dev *bd, void *buf, unsigned long long sec_off)
{
	const unsigned long long offset = sec_off * bd->sector_size;

	/* integer overflow check */
	assert(bd->sector_size < UINT_MAX);

	if (!exfat_write_full(bd->dev_fd, buf, bd->sector_size, offset)) {
		exfat_err("write failed, sec_off : %llu\n", sec_off);
		return -1;
	}
	return 0;
}

int exfat_write_checksum_sector(struct exfat_blk_dev *bd,
	struct exfat_user_input *ui, unsigned long long sec_off,
	unsigned int checksum, bool is_backup)
{
	__le32 *checksum_buf;
	int ret = 0;
	unsigned int i;

	sec_off += CHECKSUM_SEC_IDX;

	checksum_buf = malloc(bd->sector_size);
	if (!checksum_buf) {
		exfat_err("Cannot allocate checksum_buf: out of memory\n");
		return -1;
	}

	if (is_backup)
		sec_off += BACKUP_BOOT_SEC_IDX;

	for (i = 0; i < bd->sector_size / sizeof(int); i++)
		checksum_buf[i] = cpu_to_le32(checksum);

	ret = exfat_write_sector(bd, checksum_buf, sec_off);
	if (ret) {
		exfat_err("checksum sector write failed\n");
		goto free;
	}

	if (ui && ui->verify) {
		ret = exfat_check_written_data(bd,
				checksum_buf, bd->sector_size,
				sec_off * bd->sector_size,
				"checksum sector");
		if (ret) {
			exfat_err("checksum sector verification failed (read-back mismatch)\n");
			goto free;
		}
	}

free:
	free(checksum_buf);
	return ret;
}

int exfat_show_volume_serial(int fd)
{
	struct pbr *ppbr;
	int ret = 0;

	ppbr = malloc(EXFAT_MAX_SECTOR_SIZE);
	if (!ppbr) {
		exfat_err("Cannot allocate pbr: out of memory\n");
		return -1;
	}

	/* read main boot sector */
	if (!exfat_read_full(fd, (char *)ppbr, EXFAT_MAX_SECTOR_SIZE, 0)) {
		exfat_err("main boot sector read failed\n");
		ret = -1;
		goto free_ppbr;
	}

	if (memcmp(ppbr->bpb.oem_name, "EXFAT   ", 8) != 0) {
		exfat_err("Bad fs_name in boot sector, which does not describe a valid exfat filesystem\n");
		ret = -1;
		goto free_ppbr;
	}

	exfat_info("volume serial : 0x%x\n", le32_to_cpu(ppbr->bsx.vol_serial));

free_ppbr:
	free(ppbr);
	return ret;
}

static int exfat_update_boot_checksum(struct exfat_blk_dev *bd,
	struct exfat_user_input *ui, bool is_backup)
{
	unsigned int checksum = 0;
	int ret, sec_idx, backup_sec_idx = 0;
	unsigned char *buf;

	buf = malloc(bd->sector_size);
	if (!buf) {
		exfat_err("Cannot allocate pbr: out of memory\n");
		return -1;
	}

	if (is_backup)
		backup_sec_idx = BACKUP_BOOT_SEC_IDX;

	for (sec_idx = BOOT_SEC_IDX; sec_idx < CHECKSUM_SEC_IDX; sec_idx++) {
		bool is_boot_sec = false;

		ret = exfat_read_sector(bd, buf, sec_idx + backup_sec_idx);
		if (ret < 0) {
			exfat_err("sector(%d) read failed\n", sec_idx);
			ret = -1;
			goto free_buf;
		}

		if (sec_idx == BOOT_SEC_IDX)
			is_boot_sec = true;

		boot_calc_checksum(buf, bd->sector_size, is_boot_sec,
			&checksum);
	}

	ret = exfat_write_checksum_sector(bd, ui, 0, checksum, is_backup);

free_buf:
	free(buf);

	return ret;
}

int exfat_set_volume_serial(struct exfat_blk_dev *bd,
		struct exfat_user_input *ui)
{
	int ret;
	struct pbr *ppbr;

	ppbr = malloc(EXFAT_MAX_SECTOR_SIZE);
	if (!ppbr) {
		exfat_err("Cannot allocate pbr: out of memory\n");
		return -1;
	}

	/* read main boot sector */
	if (!exfat_read_full(bd->dev_fd, (char *)ppbr, EXFAT_MAX_SECTOR_SIZE, BOOT_SEC_IDX)) {
		exfat_err("main boot sector read failed\n");
		ret = -1;
		goto free_ppbr;
	}

	if (memcmp(ppbr->bpb.oem_name, "EXFAT   ", 8) != 0) {
		exfat_err("Bad fs_name in boot sector, which does not describe a valid exfat filesystem\n");
		ret = -1;
		goto free_ppbr;
	}

	if (!valid_boot_size_bits(ppbr->bsx.sect_size_bits,
				  ppbr->bsx.sect_per_clus_bits)) {
		exfat_err("bogus sector or cluster size bits: %u, %u\n",
			  ppbr->bsx.sect_size_bits, ppbr->bsx.sect_per_clus_bits);
		ret = -1;
		goto free_ppbr;
	}

	bd->sector_size = 1 << ppbr->bsx.sect_size_bits;
	ppbr->bsx.vol_serial = cpu_to_le32(ui->volume_serial);

	/* update main boot sector */
	ret = exfat_write_sector(bd, (char *)ppbr, BOOT_SEC_IDX);
	if (ret < 0) {
		exfat_err("main boot sector write failed\n");
		ret = -1;
		goto free_ppbr;
	}

	/* update backup boot sector */
	ret = exfat_write_sector(bd, (char *)ppbr, BACKUP_BOOT_SEC_IDX);
	if (ret < 0) {
		exfat_err("backup boot sector write failed\n");
		ret = -1;
		goto free_ppbr;
	}

	ret = exfat_update_boot_checksum(bd, ui, 0);
	if (ret < 0) {
		exfat_err("main checksum update failed\n");
		goto free_ppbr;
	}

	ret = exfat_update_boot_checksum(bd, ui, 1);
	if (ret < 0)
		exfat_err("backup checksum update failed\n");
free_ppbr:
	free(ppbr);

	exfat_info("New volume serial : 0x%x\n", ui->volume_serial);

	return ret;
}

unsigned int exfat_clus_to_blk_dev_off(struct exfat_blk_dev *bd,
		unsigned int clu_off_sectnr, unsigned int clu)
{
	return clu_off_sectnr * bd->sector_size +
		(clu - EXFAT_RESERVED_CLUSTERS) * bd->cluster_size;
}

/*
 * FAT entries are cached in 4KB blocks.  If the FAT fits in the configured
 * budget (default 1024 slots, 4MB), one slot is allocated per FAT block.
 * Otherwise the cache uses EXFAT_FAT_CACHE_MAX_SLOTS direct-mapped slots.
 */
#ifndef EXFAT_FAT_CACHE_BLOCK_SHIFT
#define EXFAT_FAT_CACHE_BLOCK_SHIFT	12
#endif
#if EXFAT_FAT_CACHE_BLOCK_SHIFT < 2 || EXFAT_FAT_CACHE_BLOCK_SHIFT > 20
#error "EXFAT_FAT_CACHE_BLOCK_SHIFT must be between 2 and 20"
#endif
#define EXFAT_FAT_CACHE_BLOCK_SIZE	(1U << EXFAT_FAT_CACHE_BLOCK_SHIFT)
#ifndef EXFAT_FAT_CACHE_MAX_SLOTS
#define EXFAT_FAT_CACHE_MAX_SLOTS	1024U
#endif
#if (EXFAT_FAT_CACHE_MAX_SLOTS & (EXFAT_FAT_CACHE_MAX_SLOTS - 1)) != 0
#error "EXFAT_FAT_CACHE_MAX_SLOTS must be a power of two"
#endif
#define EXFAT_FAT_CACHE_MASK		(EXFAT_FAT_CACHE_MAX_SLOTS - 1)
#define EXFAT_FAT_CACHE_INVALID		0xFFFFFFFFU

static int exfat_fat_cache_alloc(struct exfat *exfat)
{
	unsigned char *cache;
	uint32_t *tags;
	uint64_t fat_blocks;
	unsigned int slots, i;
	uint32_t mask;

	if (exfat->fat_cache)
		return 0;

	fat_blocks = ((uint64_t)exfat->fat_length +
		      EXFAT_FAT_CACHE_BLOCK_SIZE - 1) >>
		     EXFAT_FAT_CACHE_BLOCK_SHIFT;
	if (fat_blocks <= EXFAT_FAT_CACHE_MAX_SLOTS) {
		slots = (unsigned int)fat_blocks;
		mask = ~0U;
	} else {
		slots = EXFAT_FAT_CACHE_MAX_SLOTS;
		mask = EXFAT_FAT_CACHE_MASK;
	}
	if (!slots)
		return -EINVAL;

	cache = malloc((size_t)slots * EXFAT_FAT_CACHE_BLOCK_SIZE);
	tags = malloc((size_t)slots * sizeof(*tags));
	if (!cache || !tags) {
		free(cache);
		free(tags);
		return -ENOMEM;
	}
	for (i = 0; i < slots; i++)
		tags[i] = EXFAT_FAT_CACHE_INVALID;

	exfat->fat_cache = cache;
	exfat->fat_cache_tag = tags;
	exfat->fat_cache_mask = mask;
	return 0;
}

static int exfat_get_next_clus_slow(struct exfat *exfat, uint64_t byte_offset,
				    clus_t *next)
{
	uint32_t block;
	unsigned int slot, block_off, read_len;
	off_t block_start;

	if (exfat_fat_cache_alloc(exfat))
		goto direct_read;

	block = (uint32_t)(byte_offset >> EXFAT_FAT_CACHE_BLOCK_SHIFT);
	slot = block & exfat->fat_cache_mask;
	block_off = (unsigned int)(byte_offset &
				   (EXFAT_FAT_CACHE_BLOCK_SIZE - 1));
	block_start = (off_t)block << EXFAT_FAT_CACHE_BLOCK_SHIFT;
	read_len = EXFAT_FAT_CACHE_BLOCK_SIZE;
	if ((uint64_t)block_start + read_len > (uint64_t)exfat->fat_length)
		read_len = (unsigned int)(exfat->fat_length - block_start);

	exfat->fat_cache_tag[slot] = EXFAT_FAT_CACHE_INVALID;
	if (!exfat_read_full(exfat->blk_dev->dev_fd,
			     exfat->fat_cache +
			     (size_t)slot * EXFAT_FAT_CACHE_BLOCK_SIZE,
			     read_len, exfat->fat_start + block_start))
		goto direct_read;
	exfat->fat_cache_tag[slot] = block;

	memcpy(next, exfat->fat_cache +
	       (size_t)slot * EXFAT_FAT_CACHE_BLOCK_SIZE + block_off,
	       sizeof(*next));
	*next = le32_to_cpu(*next);
	return 0;

direct_read:
	if (!exfat_read_full(exfat->blk_dev->dev_fd, next, sizeof(*next),
			     exfat->fat_start + (off_t)byte_offset))
		return -EIO;
	*next = le32_to_cpu(*next);
	return 0;
}

int exfat_get_next_clus(struct exfat *exfat, clus_t clus, clus_t *next)
{
	uint64_t byte_offset;
	uint32_t block;
	unsigned int slot, block_off;

	*next = EXFAT_EOF_CLUSTER;

	if (!exfat_heap_clus(exfat, clus))
		return -EINVAL;

	byte_offset = (uint64_t)clus * sizeof(clus_t);
	if (byte_offset + sizeof(clus_t) > (uint64_t)exfat->fat_length)
		return -EIO;

	if (exfat->fat_cache) {
		block = (uint32_t)(byte_offset >> EXFAT_FAT_CACHE_BLOCK_SHIFT);
		slot = block & exfat->fat_cache_mask;
		if (exfat->fat_cache_tag[slot] == block) {
			block_off = (unsigned int)(byte_offset &
					(EXFAT_FAT_CACHE_BLOCK_SIZE - 1));
			memcpy(next, exfat->fat_cache +
			       (size_t)slot * EXFAT_FAT_CACHE_BLOCK_SIZE +
			       block_off, sizeof(*next));
			*next = le32_to_cpu(*next);
			return 0;
		}
	}

	return exfat_get_next_clus_slow(exfat, byte_offset, next);
}

int exfat_get_clus(struct exfat *exfat, struct exfat_inode *node,
		clus_t index, clus_t *ret_clu)
{
	int ret;
	clus_t clu = node->first_clus;

	if (node->is_contiguous) {
		*ret_clu = clu + index;
		return 0;
	}

	while (index) {
		ret = exfat_get_next_clus(exfat, clu, &clu);
		if (ret)
			return ret;

		index--;
	}

	*ret_clu = clu;

	return 0;
}

int exfat_get_inode_next_clus(struct exfat *exfat, struct exfat_inode *node,
			      clus_t clus, clus_t *next)
{
	*next = EXFAT_EOF_CLUSTER;

	if (node->is_contiguous) {
		if (!exfat_heap_clus(exfat, clus))
			return -EINVAL;
		*next = clus + 1;
		return 0;
	}

	return exfat_get_next_clus(exfat, clus, next);
}

int exfat_set_fat(struct exfat *exfat, clus_t clus, clus_t next_clus)
{
	off_t offset;
	uint64_t byte_offset;
	__le32 next_le;
	uint32_t block;
	unsigned int slot, block_off;

	byte_offset = (uint64_t)clus * sizeof(clus_t);
	if (byte_offset + sizeof(clus_t) > (uint64_t)exfat->fat_length)
		return -EIO;
	offset = exfat->fat_start + (off_t)byte_offset;

	next_le = cpu_to_le32(next_clus);

	if (!exfat_write_full(exfat->blk_dev->dev_fd, &next_le,
			      sizeof(next_le), offset))
		return -EIO;

	if (exfat->fat_cache) {
		block = (uint32_t)(byte_offset >>
				   EXFAT_FAT_CACHE_BLOCK_SHIFT);
		slot = block & exfat->fat_cache_mask;
		if (exfat->fat_cache_tag[slot] == block) {
			block_off = (unsigned int)(byte_offset &
					(EXFAT_FAT_CACHE_BLOCK_SIZE - 1));
			memcpy(exfat->fat_cache +
			       (size_t)slot * EXFAT_FAT_CACHE_BLOCK_SIZE +
			       block_off, &next_le, sizeof(next_le));
		}
	}
	return 0;
}

off_t exfat_s2o(struct exfat *exfat, off_t sect)
{
	return sect << exfat->bs->bsx.sect_size_bits;
}

off_t exfat_c2o(struct exfat *exfat, unsigned int clus)
{
	assert(clus >= EXFAT_FIRST_CLUSTER);

	return exfat_s2o(exfat, le32_to_cpu(exfat->bs->bsx.clu_offset) +
				((off_t)(clus - EXFAT_FIRST_CLUSTER) <<
				 exfat->bs->bsx.sect_per_clus_bits));
}

int exfat_o2c(struct exfat *exfat, off_t device_offset,
	      unsigned int *clu, unsigned int *offset)
{
	off_t heap_offset;

	heap_offset = exfat_s2o(exfat, le32_to_cpu(exfat->bs->bsx.clu_offset));
	if (device_offset < heap_offset)
		return -ERANGE;

	*clu = (unsigned int)((device_offset - heap_offset) /
			      exfat->clus_size) + EXFAT_FIRST_CLUSTER;
	if (!exfat_heap_clus(exfat, *clu))
		return -ERANGE;
	*offset = (device_offset - heap_offset) % exfat->clus_size;
	return 0;
}

bool exfat_heap_clus(struct exfat *exfat, clus_t clus)
{
	return clus >= EXFAT_FIRST_CLUSTER &&
		(clus - EXFAT_FIRST_CLUSTER) < exfat->clus_count;
}

int exfat_root_clus_count(struct exfat *exfat)
{
	struct exfat_inode *node = exfat->root;
	clus_t clus, next;
	int clus_count = 0;

	if (!exfat_heap_clus(exfat, node->first_clus))
		return -EIO;

	clus = node->first_clus;
	do {
		if (exfat_bitmap_get(exfat->alloc_bitmap, clus))
			return -EINVAL;

		exfat_bitmap_set(exfat->alloc_bitmap, clus);

		if (exfat_get_inode_next_clus(exfat, node, clus, &next)) {
			exfat_err("ERROR: failed to read the fat entry of root\n");
			return -EIO;
		}

		if (next != EXFAT_EOF_CLUSTER && !exfat_heap_clus(exfat, next))
			return -EINVAL;

		clus = next;
		clus_count++;
	} while (clus != EXFAT_EOF_CLUSTER);

	node->size = clus_count * exfat->clus_size;
	return 0;
}

int read_boot_sect(struct exfat_blk_dev *bdev, struct pbr **bs)
{
	struct pbr *pbr;
	int err = 0;
	unsigned int sect_size, clu_size;

	pbr = malloc(sizeof(struct pbr));
	if (!pbr) {
		exfat_err("failed to allocate memory\n");
		return -ENOMEM;
	}

	if (!exfat_read_full(bdev->dev_fd, pbr, sizeof(*pbr), 0)) {
		exfat_err("failed to read a boot sector\n");
		err = -EIO;
		goto err;
	}

	err = -EINVAL;
	if (memcmp(pbr->bpb.oem_name, "EXFAT   ", 8) != 0) {
		exfat_err("failed to find exfat file system\n");
		goto err;
	}

	if (le32_to_cpu(pbr->bsx.clu_count) > EXFAT_MAX_NUM_CLUSTER) {
		exfat_err("too large cluster count: %u, max allowed: %u\n",
			  le32_to_cpu(pbr->bsx.clu_count), EXFAT_MAX_NUM_CLUSTER);
		goto err;
	}

	if (!valid_boot_size_bits(pbr->bsx.sect_size_bits,
				  pbr->bsx.sect_per_clus_bits)) {
		exfat_err("bogus sector or cluster size bits: %u, %u\n",
			  pbr->bsx.sect_size_bits, pbr->bsx.sect_per_clus_bits);
		goto err;
	}

	sect_size = 1 << pbr->bsx.sect_size_bits;
	clu_size = 1 << (pbr->bsx.sect_size_bits +
			 pbr->bsx.sect_per_clus_bits);

	if (sect_size < 512 || sect_size > 4 * KB) {
		exfat_err("too small or big sector size: %d\n",
			  sect_size);
		goto err;
	}

	if (clu_size < sect_size || clu_size > 32 * MB) {
		exfat_err("too small or big cluster size: %d\n",
			  clu_size);
		goto err;
	}

	*bs = pbr;
	return 0;
err:
	free(pbr);
	return err;
}

/* Abstraction for exfat_parse_*() */
#define DEFINE_PARSE_NUM(OUT_T, NAME, STRTO_F)		\
	int NAME(const char *s, OUT_T *out)		\
	{						\
		const int saved_errno = errno;		\
		int ret = 0;				\
		char *endptr = NULL;			\
							\
		errno = 0;				\
		*out = STRTO_F(s, &endptr, 0);		\
		if (errno)				\
			ret = -errno;			\
		if (s == endptr || *endptr != '\0')	\
			ret = -EINVAL;			\
							\
		errno = saved_errno;			\
		return ret;				\
	}

DEFINE_PARSE_NUM(unsigned long, exfat_parse_ulong, strtoul)
DEFINE_PARSE_NUM(unsigned long long, exfat_parse_ulonglong, strtoull)
DEFINE_PARSE_NUM(long, exfat_parse_long, strtol)
DEFINE_PARSE_NUM(long long, exfat_parse_longlong, strtoll)

#undef DEFINE_PARSE_NUM

int exfat_parse_swver(const char *in, unsigned short *out)
{
	const int saved_errno = errno;
	char *endptr = NULL;
	unsigned long v;
	unsigned short ret[3] = {0};

	if (*in == 0)
		goto inval;

	for (size_t i = 0; i < 3 && *in != 0; i++) {
		errno = 0;
		v = strtoul(in, &endptr, 10);
		if (errno != 0 || in == endptr || v > UINT16_MAX)
			goto inval;
		ret[i] = (unsigned short)v;

		if (*endptr == '.')
			in = endptr + 1;
		else
			break;
	}

	out[0] = ret[0];
	out[1] = ret[1];
	out[2] = ret[2];
	errno = saved_errno;
	return 0;
inval:
	errno = EINVAL;
	return -1;
}

int exfat_cmp_swver(const unsigned short *in_a, const unsigned short *in_b)
{
	uint64_t a = 0, b = 0;

	a |= (uint64_t)in_a[0] << 32;
	a |= (uint64_t)in_a[1] << 16;
	a |= (uint64_t)in_a[2];
	b |= (uint64_t)in_b[0] << 32;
	b |= (uint64_t)in_b[1] << 16;
	b |= (uint64_t)in_b[2];

	if (a < b)
		return -1;
	else if (a > b)
		return 1;
	return 0;
}

int exfat_check_name(__le16 *utf16_name, int len)
{
	int i;

	for (i = 0; i < len; i++) {
		if (exfat_bad_char(le16_to_cpu(utf16_name[i])))
			break;
	}

	return i;
}

int exfat_select_part_type(const struct exfat_blk_dev *bd,
		enum exfat_part_table_type *pt, const bool quiet)
{
	if (bd->isblk && !bd->ispart && bd->isdev && !bd->isremov) {
		/*
		 * If the target volume:
		 *
		 *  - is a block device AND
		 *  - is not a partition AND
		 *  - is a real device (not "virtual" like loopdev, dm, nbd or anything) AND
		 *  - hasn't got "removable" USB attribute
		 *
		 * , it needs a partition table for MS Windows to be able to recognise it. Go
		 * through fairly straightforward heuristics to determine the type of partition
		 * table suitable for this device.
		 */
		if (*pt == PART_TABLE_NONE) {
			/* The user says no... Well, we could at least warn them. */
			if (!quiet) {
				exfat_info("!!! A partition table is required for MS Windows to recognise this volume !!!\n");
				exfat_info("But one will not be created because it's been overridden with -P option.\n");
			}
			return 0;
		}

		if (*pt == PART_TABLE_AUTO) {
			if (bd->size >= 2ULL * TB)
				/*
				 * no, we don't determine based on the sector count because it
				 * doesn't matter for Windows. 4K-bs or not, it just can't do MBR on
				 * >= 2TiB devices.
				 */
				*pt = PART_TABLE_GPT;
			else
				*pt = PART_TABLE_MBR;
		}
	} else if (*pt == PART_TABLE_AUTO)
		/* For any other type of blockdev, don't worry about it */
		*pt = PART_TABLE_NONE;

	/*
	 * There's a classic off-by-one limitation common in many implementations where the size of
	 * the partition in the recursive(fake) MBR may be calculated off by one. Let's just not
	 * deal with that case by imposing the hard limit of 2 TiB, inclusive.
	 *
	 * See exfat_put_mbr_partition().
	 */
	if (bd->size >= 2ULL * TB && *pt == PART_TABLE_MBR) {
		exfat_err("Refusing to create an MBR partition table on a device that's 2 TiB or larger!\n");
		return -1;
	}

	if (bd->ispart && *pt != PART_TABLE_NONE) {
		/* bro... */
		exfat_err("Refusing to create a partition table within a partition!\n");
		return -1;
	}

	return 0;
}

static void lba_to_chs(const uint32_t lba, const uint32_t sec_per_track, const uint32_t heads,
		uint8_t *a, uint8_t *b, uint8_t *c)
{
	unsigned int head_low, head_high;

	head_low = (1 + lba % sec_per_track) & 0x3F;
	head_high = ((lba / (heads * sec_per_track)) >> 8) << 6;

	*a = (uint8_t)((lba / sec_per_track) % heads);
	*b = (uint8_t)(head_low | head_high);
	*c = (uint8_t)((lba / (heads * sec_per_track)) & 255);
}

void exfat_put_mbr_partition(const struct exfat_blk_dev *bd, void *dst,
		uint32_t serial, uint32_t offset_sector, const bool active,
		const uint8_t ptype, uint32_t chs_limit)
{
	struct pbr *out = dst;
	uint32_t heads, sec_per_track;
	uint32_t nb_secs, last_sect;

	/*
	 * Now, we're entering the fictional land of CHS.
	 * Refer to mkfs.fat.c in dosfstools in order to make sense of all this.
	 *
	 * It really doesn't matter for implementations that understand exFAT.
	 *
	 * CHS Recommendations from SD Card Part 2 File System Specification
	 * Version 3.00 (April 16, 2009)
	 */
	if (bd->num_sectors >= 67371008) { /* 32896MB */
		/* Appendix C.5.2 */
		heads = 255;
		sec_per_track = 63;
	} else if (bd->num_sectors <= 524288) { /* 256MB */
		heads = bd->num_sectors <=  32768 ? 2 :
			bd->num_sectors <=  65536 ? 4 :
			bd->num_sectors <= 262144 ? 8 : 16;
		sec_per_track = bd->num_sectors <= 4096 ? 16 : 32;
	} else {
		heads = bd->num_sectors <=  16*63*1024 ? 16 :
			bd->num_sectors <=  32*63*1024 ? 32 :
			bd->num_sectors <=  64*63*1024 ? 64 :
			bd->num_sectors <= 128*63*1024 ? 128 : 255;
		sec_per_track = 63;
	}

	/*
	 * Careful, some arches like IBM z, MIPS, older ARMv4 can't do unaligned
	 * memory access. Access byte-by-byte or use memcpy()/memset() or the
	 * process will crash with SIGBUS.
	 */

	/* 0x01B8: 32-bit disk signature */
	serial = cpu_to_le32(serial);
	memcpy(&out->mbr.disk_signature, &serial, 4);
	/* 0x01BC: copy-protected? (nope) */
	memset(&out->mbr.copy_protected, 0, 2);

	/* start with a clean slate */
	memset(&out->mbr.part_entries, 0, sizeof(out->mbr.part_entries));

	/* Partition entry #1 */
	/* is active (boot flag)? */
	if (active)
		out->mbr.part_entries[0].active = 0x80;

	/* CHS address of the first sector */
	lba_to_chs(offset_sector, sec_per_track, heads,
			&out->mbr.part_entries[0].chs_ofs[0],
			&out->mbr.part_entries[0].chs_ofs[1],
			&out->mbr.part_entries[0].chs_ofs[2]);

	/* Partition type */
	out->mbr.part_entries[0].type = ptype;

	/* Demote sectors to 32 bit for calculations, clamp to 0xFFFFFFFF as per UEFI spec */

	if (bd->num_sectors - offset_sector > UINT32_MAX)
		nb_secs = UINT32_MAX;
	else
		nb_secs = (uint32_t)(bd->num_sectors - offset_sector);
	if (bd->num_sectors > UINT32_MAX)
		last_sect = UINT32_MAX;
	else
		last_sect = (uint32_t)bd->num_sectors;

	/* CHS address of the last sector */
	if (bd->num_sectors >= sec_per_track * heads * 1024) {
		/* CHS address is too large use tuple supplied */
		chs_limit = cpu_to_le32(chs_limit);
		memcpy(&out->mbr.part_entries[0].chs_end, &chs_limit, 3);
	} else
		lba_to_chs(last_sect, sec_per_track, heads,
				&out->mbr.part_entries[0].chs_end[0],
				&out->mbr.part_entries[0].chs_end[1],
				&out->mbr.part_entries[0].chs_end[2]);


	/* LBA of the first sector */
	offset_sector = cpu_to_le32(offset_sector);
	memcpy(&out->mbr.part_entries[0].ofs_lba, &offset_sector, 4);

	/* Number of sectors */
	nb_secs = cpu_to_le32(nb_secs);
	memcpy(&out->mbr.part_entries[0].len_lba, &nb_secs, 4);
}

void exfat_put_bootstrap_code(const char *user_msg, void *dst, unsigned int code_offset)
{
	char *p = dst;
	size_t msglen = strlen(user_msg);
	uint16_t jump_ofs;

	msglen = MIN(msglen, (size_t)EXFAT_MAX_BOOTCODE_MSGLEN);

	jump_ofs = 0x7C00 + code_offset + EXFAT_DUMMY_BOOTCODE_SIZE;
	jump_ofs = cpu_to_le16(jump_ofs);

	memcpy(p, dummy_bootcode, EXFAT_DUMMY_BOOTCODE_SIZE);
	memcpy(p + EXFAT_BOOTCODE_MSG_JMP_OFFSET, &jump_ofs, 2);
	p += EXFAT_DUMMY_BOOTCODE_SIZE;
	memcpy(p, user_msg, msglen);
	p += msglen;
	if (msglen > 1 && strncmp(p - 2, "\r\n", 2) != 0) {
		/* Terminate the message with CrLF if possible */
		if (msglen + 2 <= EXFAT_MAX_BOOTCODE_MSGLEN) {
			p[0] = '\r';
			p[1] = '\n';
			p += 2;
		} else if (msglen + 1 <= EXFAT_MAX_BOOTCODE_MSGLEN) {
			p[0] = '\n';
			p += 1;
		}
	}
	/* *p = 0; */
}

bool exfat_isatty_stdio(void)
{
	const int ev = get_intbool_envvar("EXFAT_TTY_OVERRIDE");

	if (ev >= 0)
		return ev;

	return isatty(STDIN_FILENO) && isatty(STDOUT_FILENO);
}

void exfat_print_iostat(void)
{
#if !EXFAT_NO_IOSTATS
	struct timespec total = {0};
	bool invalid;

	if (get_intbool_envvar("EXFAT_PRINT_IOSTAT") <= 0)
		return;

	invalid = (io_stat.err & EXFAT_IOSTAT_ERRMASK) | io_stat.ovf;
	exfat_tsadd(&total, &io_stat.time.read, &total);
	exfat_tsadd(&total, &io_stat.time.write, &total);
	exfat_tsadd(&total, &io_stat.time.sync, &total);
	exfat_tsadd(&total, &io_stat.discard.time, &total);
	exfat_tsadd(&total, &io_stat.zero.time, &total);

	fprintf(stderr, "IO stats:\n"
			"  read:    %ld.%06lds %lld%s%s\n"
			"  write:   %ld.%06lds %lld%s%s\n"
			"  discard: %ld.%06lds %lld%s%s\n"
			"  zero:    %ld.%06lds %lld%s\n"
			"  sync:    %ld.%06lds%s\n"
			"  total:   %ld.%06lds\n"
			"  valid:   %s\n",
			(long)io_stat.time.read.tv_sec,
			(long)io_stat.time.read.tv_nsec / 1000,
			(long long)io_stat.len.read,
			io_stat.err & EXFAT_IOSTAT_READ ? " ERR" : "",
			io_stat.ovf & EXFAT_IOSTAT_READ ? " OVF" : "",
			(long)io_stat.time.write.tv_sec,
			(long)io_stat.time.write.tv_nsec / 1000,
			(long long)io_stat.len.write,
			io_stat.err & EXFAT_IOSTAT_WRITE ? " ERR" : "",
			io_stat.ovf & EXFAT_IOSTAT_WRITE ? " OVF" : "",
			(long)io_stat.discard.time.tv_sec,
			(long)io_stat.discard.time.tv_nsec / 1000,
			(long long)io_stat.discard.len,
			io_stat.err & EXFAT_IOSTAT_SECURE ? " SEC" : "",
			io_stat.ovf & EXFAT_IOSTAT_DISCARD ? " OVF" : "",
			(long)io_stat.zero.time.tv_sec,
			(long)io_stat.zero.time.tv_nsec / 1000,
			(long long)io_stat.zero.len,
			io_stat.ovf & EXFAT_IOSTAT_ZEROOUT ? " OVF" : "",
			(long)io_stat.time.sync.tv_sec,
			(long)io_stat.time.sync.tv_nsec / 1000,
			io_stat.err & EXFAT_IOSTAT_SYNC ? " ERR" : "",
			(long)total.tv_sec,
			(long)total.tv_nsec / 1000,
			invalid ? "false" : "true");
#endif
}
