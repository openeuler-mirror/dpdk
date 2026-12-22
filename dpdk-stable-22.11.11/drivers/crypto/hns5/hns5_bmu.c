/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Huawei Technologies Co., Ltd
 *
 * HugeTLB pool and BMU ownership, adapted from the vendor SEC reference engine. A
 * single process owns a 32 MiB file-backed HugeTLB pool (whose physical
 * address is read from /proc/self/pagemap) and drives the BMU VF that hands
 * out DMA buffers from it. Owner lock + recovery markers preserve DMA
 * ownership: once hardware has been touched, the pool is retained unless every
 * teardown and reset step completes, so a later process can never reuse live
 * DMA memory.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "hns5_crypto_pmd_private.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/vfs.h>
#include <unistd.h>

#include <rte_common.h>

#include "hidrv_bmu_vf_api.h"
#include "hidrv_bmu_pf_api.h"
#include "hidrv_udev.h"
#include "hidrv_dev.h"
#include "hidrv_eth_api.h"
#include "ndrv_bmu_vf_api.h"

#define HNS5_POOL_ENV          "HNS5_ENGINE_POOL_FILE"
#define HNS5_DEFAULT_POOL_FILE "/mnt/huge32m/hns5-engine.pool"
#define HNS5_OWNER_LOCK_PATH   "/run/lock/hns5-bmu0.owner"
/*
 * The vendor OpenSSL engine reference claims BMU ownership under a fixed lock
 * path whose name embeds its SoC. This string must stay verbatim:
 * legacy_owner_check() can only see that holder if it opens the very same
 * file, so renaming it silently drops mutual exclusion with the vendor engine.
 * Do not "clean up" this path.
 */
#define HNS5_LEGACY_LOCK_PATH  "/run/lock/hi1231-bmu0.owner"
#define HUGETLBFS_MAGIC        0x958458f6UL
#define HUGE_DIR               "/sys/kernel/mm/hugepages/hugepages-32768kB"
/*
 * /proc/self/pagemap entry layout (kernel Documentation/admin-guide/mm/pagemap.rst
 * and fs/proc/task_mmu.c): bits 0-54 hold the page frame number when present,
 * bit 61 marks a file-page or shared-anon page, bit 62 marks a swapped-out page,
 * bit 63 marks the page present. Only the PFN and the present bit are used here:
 * a present page is never swapped, and hugetlbfs is file-backed so bit 61 is set
 * for the pool itself and cannot serve as a filter.
 */
#define HNS5_PAGEMAP_PFN_MASK    ((UINT64_C(1) << 55) - 1)
#define HNS5_PAGEMAP_PRESENT     (UINT64_C(1) << 63)

/* ---------------------------------------------------------------- config */

/*
 * Copy an already validated path into a fixed buffer. A path that does not fit
 * is rejected, never truncated: a truncated path is a different path, and this
 * one drives file creation and removal.
 */
static int
copy_path(char *dst, size_t dst_size, const char *src)
{
	int length = snprintf(dst, dst_size, "%s", src);

	if (length < 0 || (size_t)length >= dst_size)
		return -ENAMETOOLONG;
	return 0;
}

static int
hns5_config_pool(char *path, size_t size)
{
	const char *configured = getenv(HNS5_POOL_ENV);

	if (configured == NULL || *configured == '\0')
		configured = HNS5_DEFAULT_POOL_FILE;
	/*
	 * getenv() returns a pointer into the environment block; any later
	 * setenv()/putenv(), including one from a library we call, can invalidate
	 * it. Copy it once into the caller's buffer and never keep the raw
	 * pointer around.
	 */
	return copy_path(path, size, configured);
}

/* ---------------------------------------------------------------- hugepages */

static int
prep_error(const char *stage, const char *path)
{
	int error = errno;
	RTE_SET_USED(stage);
	RTE_SET_USED(path);
	return -error;
}

static int
parse_counter(const char *text, uint64_t *value)
{
	char *end;
	unsigned long long number;

	if (!isdigit((unsigned char)*text))
		return -EINVAL;
	errno = 0;
	number = strtoull(text, &end, 10);
	if (errno == ERANGE)
		return -ERANGE;
	while (isspace((unsigned char)*end))
		++end;
	if (*end != '\0')
		return -EINVAL;
	*value = (uint64_t)number;
	return 0;
}

static int
read_counter(int directory, const char *name, uint64_t *value)
{
	char text[64];
	size_t used = 0;
	int rc = 0;
	int fd = openat(directory, name, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
	ssize_t count;

	if (fd < 0)
		return prep_error("hugepages.read", name);
	while (used < sizeof(text) - 1) {
		count = read(fd, text + used, sizeof(text) - 1 - used);
		if (count < 0) {
			rc = -errno;
			break;
		}
		if (count == 0)
			break;
		used += (size_t)count;
	}
	if (close(fd) != 0 && !rc)
		rc = -errno;
	text[used] = '\0';
	if (!rc)
		rc = (used == sizeof(text) - 1) ? -EOVERFLOW : parse_counter(text, value);
	return rc;
}

static int
read_availability(int directory, uint64_t *total, uint64_t *free_pages,
		  uint64_t *reserved)
{
	int rc = read_counter(directory, "nr_hugepages", total);

	if (!rc)
		rc = read_counter(directory, "free_hugepages", free_pages);
	if (!rc)
		rc = read_counter(directory, "resv_hugepages", reserved);
	return rc;
}

static int
hns5_hugepage_reserve(uint64_t need_pages)
{
	uint64_t total = 0, free_pages = 0, reserved = 0;
	int directory = open(HUGE_DIR, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
	int rc;

	if (directory < 0)
		return prep_error("hugepages.support", HUGE_DIR);
	rc = read_availability(directory, &total, &free_pages, &reserved);
	if (rc)
		goto out;
	/* Reserved pages are already promised to other mappings. */
	uint64_t available = (free_pages > reserved) ? free_pages - reserved : 0;

	if (available >= need_pages)
		goto out;
	uint64_t missing = need_pages - available;

	if (total > UINT64_MAX - missing) {
		rc = -EOVERFLOW;
		goto out;
	}
	uint64_t target = total + missing;
	char text[32];
	int length = snprintf(text, sizeof(text), "%" PRIu64 "\n", target);
	int fd;
	ssize_t written;

	if (length < 0 || (size_t)length >= sizeof(text)) {
		rc = -EOVERFLOW;
		goto out;
	}
	fd = openat(directory, "nr_hugepages", O_WRONLY | O_CLOEXEC | O_NOFOLLOW);
	if (fd < 0) {
		rc = prep_error("hugepages.open", "nr_hugepages");
		goto out;
	}
	written = write(fd, text, (size_t)length);
	if (written < 0)
		rc = -errno;
	else if (written != length)
		rc = -EIO;
	if (close(fd) != 0 && !rc)
		rc = -errno;
	/*
	 * Either the write above failed, or it succeeded and the free-page count
	 * has to be re-read to prove it: if the re-read itself fails there is no
	 * proof, so report that instead of falling back on the stale values.
	 */
	int reread = read_availability(directory, &total, &free_pages, &reserved);

	if (!rc)
		rc = reread;
	if (!rc && free_pages <= reserved)
		rc = -ENOMEM;
out:
	if (close(directory) != 0 && !rc)
		rc = -errno;
	return rc;
}

/* Length of a leading page-size token ("<digits><unit>", as in "32m" or "1g"),
 * or 0 when the text does not start with one.
 */
static size_t
page_size_prefix(const char *text)
{
	size_t digits = 0;

	while (digits < 4 && isdigit((unsigned char)text[digits]) != 0)
		++digits;
	if (digits == 0)
		return 0;
	switch (text[digits]) {
	case 'k':
	case 'K':
	case 'm':
	case 'M':
	case 'g':
	case 'G':
		return digits + 1;
	default:
		return 0;
	}
}

/* The first component of a pool path has to name a hugetlbfs mount. Accepted
 * spellings, each ending at a component boundary:
 *
 *   /mnt/huge[/...]             generic mount (default system page size)
 *   /mnt/huge<size>[/...]       sized mount, e.g. /mnt/huge32m for 32 MiB pages,
 *                               which is what the pool itself requires
 *   /dev/hugepages[/...]        DPDK's standard mount point
 *   /dev/hugepages-<size>[/...] sized mount, as libhugetlbfs names them
 *
 * The boundary matters: /mnt/huge32m is a mount, but /mnt/hugeevil and
 * /dev/hugepagesXYZ are ordinary directories that merely share the prefix, and
 * the pool must not create files in, or mount hugetlbfs over, those.
 *
 * @path is never NULL here: validate_pool_path() rejects NULL before calling.
 */
static bool
hugepage_mount_path(const char *path)
{
	const char *rest;
	size_t size;

	if (strncmp(path, "/dev/hugepages", 14) == 0) {
		rest = path + 14;
		if (*rest == '/' || *rest == '\0')
			return true;
		if (*rest != '-')
			return false;
		size = page_size_prefix(rest + 1);
		if (size == 0)
			return false;
		rest += size + 1;
		return *rest == '/' || *rest == '\0';
	}
	if (strncmp(path, "/mnt/huge", 9) != 0)
		return false;
	rest = path + 9;
	if (*rest == '/' || *rest == '\0')
		return true;
	size = page_size_prefix(rest);
	if (size == 0)
		return false;
	rest += size;
	return *rest == '/' || *rest == '\0';
}

static int
validate_pool_path(const char *path)
{
	size_t length;
	const char *component;

	if (path == NULL)
		return -EINVAL;
	length = strnlen(path, PATH_MAX);
	if (path[0] != '/' || length == PATH_MAX || length < 2 ||
	    path[length - 1] == '/')
		return -EINVAL;
	component = path + 1;
	for (const char *p = component;; ++p) {
		if (*p && ((unsigned char)*p < 32 || (unsigned char)*p == 127))
			return -EINVAL;
		if (*p != '/' && *p != '\0')
			continue;
		if ((size_t)(p - component) > NAME_MAX)
			return -ENAMETOOLONG;
		if ((size_t)(p - component) == 1 && component[0] == '.')
			return -EINVAL;
		if ((size_t)(p - component) == 2 && component[0] == '.' &&
		    component[1] == '.')
			return -EINVAL;
		if (*p == '\0')
			break;
		component = p + 1;
	}
	/*
	 * The pool file is created, replaced (unlinkat) and possibly used as a
	 * hugetlbfs mount point, all with this process' privileges. Keep that
	 * power inside the hugepage mounts: a typo in HNS5_ENGINE_POOL_FILE
	 * must not be able to delete an unrelated file or mount over an
	 * unrelated directory.
	 */
	if (!hugepage_mount_path(path)) {
		HNS5_LOG(ERR, "pool path is outside the hugepage mounts "
			 "(/mnt/huge[<size>]*, /dev/hugepages[-<size>]*): %s", path);
		return -EACCES;
	}
	return 0;
}

/* Last path component. validate_pool_path() requires a leading '/' and a
 * non-empty final component, so every caller that reaches here gets a real
 * name; the fallback keeps the pattern safe if that ever changes.
 */
static const char *
pool_file_name(const char *path)
{
	const char *slash = strrchr(path, '/');

	return (slash != NULL) ? slash + 1 : path;
}

static int
open_directory(const char *path, int create)
{
	char components[PATH_MAX];
	char *save = NULL;
	int rc;
	int fd;

	rc = copy_path(components, sizeof(components), path);
	if (rc != 0)
		return rc;
	fd = open("/", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (fd < 0)
		return -errno;
	for (char *part = strtok_r(components, "/", &save); part != NULL;
	     part = strtok_r(NULL, "/", &save)) {
		int next = openat(fd, part, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
		int error;

		if (next < 0 && errno == ENOENT && create) {
			if (mkdirat(fd, part, 0700) != 0 && errno != EEXIST) {
				error = errno;
				(void)close(fd);
				return -error;
			}
			next = openat(fd, part, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
		}
		error = errno;
		(void)close(fd);
		if (next < 0)
			return -error;
		fd = next;
	}
	return fd;
}

static int
mount_id(int fd, uint64_t *id)
{
	char path[64];
	char line[256];
	FILE *info;
	int rc;

	if (snprintf(path, sizeof(path), "/proc/self/fdinfo/%d", fd) < 0)
		return -errno;
	info = fopen(path, "re");
	if (info == NULL)
		return -errno;
	rc = -ENOTSUP;
	while (fgets(line, sizeof(line), info) != NULL) {
		if (strncmp(line, "mnt_id:", 7) != 0)
			continue;
		const char *number = line + 7;
		while (isspace((unsigned char)*number))
			++number;
		rc = parse_counter(number, id);
		break;
	}
	if (ferror(info))
		rc = errno ? -errno : -EIO;
	if (fclose(info) != 0 && !rc)
		rc = -errno;
	return rc;
}

static int
directory_empty(int fd)
{
	int copy = fcntl(fd, F_DUPFD_CLOEXEC, 0);
	DIR *directory;
	int rc = 0;
	struct dirent *entry;

	if (copy < 0)
		return -errno;
	directory = fdopendir(copy);
	if (directory == NULL) {
		int e = errno;
		(void)close(copy);
		return -e;
	}
	errno = 0;
	while ((entry = readdir(directory)) != NULL) {
		if (strcmp(entry->d_name, ".") == 0 ||
		    strcmp(entry->d_name, "..") == 0)
			continue;
		rc = -ENOTEMPTY;
		break;
	}
	if (!rc && errno)
		rc = -errno;
	if (closedir(directory) != 0 && !rc)
		rc = -errno;
	return rc;
}

static int
persistent_mount_namespace(void)
{
	struct stat current, init;

	if (stat("/proc/self/ns/mnt", &current) != 0 || stat("/proc/1/ns/mnt", &init) != 0)
		return -errno;
	if (getpid() == 1 || current.st_dev != init.st_dev ||
	    current.st_ino != init.st_ino)
		return -ENOTSUP;
	return 0;
}

static int
check_hugetlbfs(int fd)
{
	struct statfs fs;

	if (fstatfs(fd, &fs) != 0)
		return -errno;
	if ((unsigned long)fs.f_type != HUGETLBFS_MAGIC)
		return -ENODEV;
	if ((uint64_t)fs.f_bsize != HNS5_HUGE_BLOCK_BYTES)
		return -EINVAL;
	if (fs.f_flags & ST_RDONLY)
		return -EROFS;
	return 0;
}

static int
hns5_hugepage_open_directory(const char *pool_path, uint64_t pool_bytes,
			     bool *reuse)
{
	char directory[PATH_MAX];
	char target[64];
	struct stat st;
	int rc = validate_pool_path(pool_path);
	int fd;

	if (rc)
		return rc;
	rc = copy_path(directory, sizeof(directory), pool_path);
	if (rc != 0)
		return rc;
	char *slash = strrchr(directory, '/');
	const char *name = pool_file_name(pool_path);

	if (slash == directory)
		directory[1] = '\0';
	else
		*slash = '\0';
	fd = open_directory(directory, 1);
	if (fd < 0) {
		rc = fd;
		goto fail;
	}
	*reuse = false;
	if (fstatat(fd, name, &st, AT_SYMLINK_NOFOLLOW) == 0) {
		/*
		 * Reuse: on hugetlbfs an existing file maps the very same physical
		 * hugepages, so keeping it pins the pool's physical layout across
		 * runs. Only a regular file of exactly the expected size qualifies.
		 *
		 * Anything else is dropped here, through this directory handle and
		 * this component name: the path is never re-resolved, so an
		 * intermediate directory cannot be swapped or pointed somewhere
		 * else between checking and removing it.
		 */
		if (S_ISREG(st.st_mode) && (uint64_t)st.st_size == pool_bytes) {
			*reuse = true;
		} else {
			unsigned int tries;
			int err = 0;

			for (tries = 0; tries < 3; tries++) {
				err = (unlinkat(fd, name, 0) == 0) ? 0 : errno;
				if (err == 0 || err != EAGAIN)
					break;
				usleep(1000);	/* hugetlbfs can be busy */
			}
			if (err != 0 && err != ENOENT) {
				rc = -err;
				goto fail;
			}
			HNS5_LOG(WARNING, "removed unusable SEC pool file %s",
				 pool_path);
		}
	} else if (errno != ENOENT) {
		rc = -errno;
		goto fail;
	}
	if (fstat(fd, &st) != 0) {
		rc = -errno;
		goto fail;
	}
	if ((st.st_uid != 0 && st.st_uid != geteuid()) ||
	    ((st.st_mode & 0022) && !(st.st_mode & S_ISVTX))) {
		rc = -EACCES;
		goto fail;
	}
	rc = check_hugetlbfs(fd);
	if (!rc)
		return fd;
	if (rc != -ENODEV)
		goto fail;
	if (st.st_mode & 0022) {
		rc = -EACCES;
		goto fail;
	}
	int parent = openat(fd, "..", O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);

	if (parent < 0) {
		rc = -errno;
		goto fail;
	}
	uint64_t here = 0, above = 0;
	struct stat parent_stat;

	rc = mount_id(fd, &here);
	if (!rc)
		rc = mount_id(parent, &above);
	if (!rc)
		rc = fstat(parent, &parent_stat) ? -errno : 0;
	(void)close(parent);
	if (rc)
		goto fail;
	if (here != above ||
	    (st.st_dev == parent_stat.st_dev && st.st_ino == parent_stat.st_ino)) {
		rc = -EBUSY;
		goto fail;
	}
	rc = directory_empty(fd);
	if (rc)
		goto fail;
	rc = persistent_mount_namespace();
	if (rc)
		goto fail;
	if (snprintf(target, sizeof(target), "/proc/self/fd/%d", fd) < 0) {
		rc = -errno;
		goto fail;
	}
	if (mount("hns5", target, "hugetlbfs",
		  MS_NOSUID | MS_NODEV | MS_NOEXEC, "pagesize=32M,mode=0700") != 0) {
		rc = -errno;
		goto fail;
	}
	(void)close(fd);
	fd = open_directory(directory, 0);
	if (fd < 0) {
		rc = fd;
		goto fail;
	}
	rc = check_hugetlbfs(fd);
	if (rc)
		goto fail;
	return fd;
fail:
	if (fd >= 0)
		(void)close(fd);
	return rc;
}

/* ---------------------------------------------------------------- pool */

static int
legacy_owner_check(void)
{
	struct stat st;
	int fd = open(HNS5_LEGACY_LOCK_PATH, O_RDWR | O_CLOEXEC | O_NOFOLLOW);
	int rc = 0;

	if (fd < 0)
		return (errno == ENOENT) ? 0 : -errno;
	if (flock(fd, LOCK_EX | LOCK_NB) != 0 || fstat(fd, &st) != 0 ||
	    !S_ISREG(st.st_mode) || st.st_size != 0)
		rc = -EBUSY;
	(void)close(fd);
	return rc;
}

static int
system_failure(const char *stage)
{
	RTE_SET_USED(stage);
	return -errno;
}

static int
map_pool(struct hns5_pool *pool, bool reuse)
{
	struct statfs fs;
	uint64_t pagemap_entry;
	uint64_t pagemap_offset;
	uint64_t pfn;
	long page_size = sysconf(_SC_PAGESIZE);
	int pagemap_fd;
	int saved_errno;
	ssize_t count;

	if (fstatfs(pool->file_fd, &fs) != 0)
		return system_failure("pool.fstatfs");
	if ((unsigned long)fs.f_type != HUGETLBFS_MAGIC ||
	    (uint64_t)fs.f_bsize != HNS5_HUGE_BLOCK_BYTES || page_size <= 0) {
		HNS5_LOG(ERR, "pool map: f_type=0x%lx f_bsize=%llu (expect %llu) "
			 "page_size=%ld", (unsigned long)fs.f_type,
			 (unsigned long long)fs.f_bsize,
			 (unsigned long long)HNS5_HUGE_BLOCK_BYTES, page_size);
		return -EINVAL;
	}
	if (ftruncate(pool->file_fd, (off_t)pool->bytes) != 0)
		return system_failure("pool.ftruncate");
	/*
	 * When the file is reused its hugepages are already allocated, so neither
	 * the reservation bump nor fallocate() is needed - and asking for more free
	 * pages here would fail on a box that already handed them to the existing
	 * file (that is exactly the point of reusing it).
	 */
	if (!reuse) {
		if (hns5_hugepage_reserve((pool->bytes +
					  HNS5_HUGE_BLOCK_BYTES - 1U) /
					 HNS5_HUGE_BLOCK_BYTES))
			return -EIO;
		if (fallocate(pool->file_fd, 0, 0, (off_t)pool->bytes) != 0)
			return system_failure("pool.fallocate");
	}
	pool->va = mmap(NULL, pool->bytes, PROT_READ | PROT_WRITE,
		       MAP_SHARED | MAP_POPULATE, pool->file_fd, 0);
	if (pool->va == MAP_FAILED) {
		pool->va = NULL;
		return system_failure("pool.mmap");
	}
	*(volatile unsigned char *)pool->va = 0;
	pagemap_offset = ((uint64_t)(uintptr_t)pool->va / (uint64_t)page_size) *
			sizeof(pagemap_entry);
	if (pagemap_offset > INT64_MAX)
		return -EOVERFLOW;
	pagemap_fd = open("/proc/self/pagemap", O_RDONLY | O_CLOEXEC);
	if (pagemap_fd < 0)
		return system_failure("pool.pagemap.open");
	count = pread(pagemap_fd, &pagemap_entry, sizeof(pagemap_entry),
		      (off_t)pagemap_offset);
	saved_errno = errno;
	(void)close(pagemap_fd);
	if (count != (ssize_t)sizeof(pagemap_entry))
		return (count < 0) ? -saved_errno : -EIO;
	/*
	 * The mapping was verified to be hugetlbfs above (HUGETLBFS_MAGIC), so
	 * the PFN describes a huge page the BMU can consume. Only the present
	 * bit and a non-zero PFN are checked: a present page is never swapped,
	 * and the file-page bit is set for hugetlbfs too, so neither of the
	 * upper bits can distinguish a foreign mapping here.
	 */
	pfn = pagemap_entry & HNS5_PAGEMAP_PFN_MASK;
	if ((pagemap_entry & HNS5_PAGEMAP_PRESENT) == 0 || pfn == 0)
		return -EACCES;
	if (pfn > UINT64_MAX / (uint64_t)page_size)
		return -EOVERFLOW;
	pool->pa = pfn * (uint64_t)page_size +
		   (uintptr_t)pool->va % (uint64_t)page_size;
	if (pool->pa % HNS5_HUGE_BLOCK_BYTES != 0 ||
	    pool->pa > (UINT64_C(1) << HNS5_BMU_PA_BITS) - pool->bytes)
		return -EINVAL;
	return 0;
}

static int
pool_file_identity(struct hns5_pool *pool)
{
	struct stat opened, named;
	const char *name = (pool->path != NULL) ? strrchr(pool->path, '/') : NULL;

	if (name == NULL || pool->dir_fd < 0 || pool->file_fd < 0)
		return -EINVAL;
	if (fstat(pool->file_fd, &opened) != 0 ||
	    fstatat(pool->dir_fd, name + 1, &named, AT_SYMLINK_NOFOLLOW) != 0)
		return system_failure("pool.file.identity");
	if (!S_ISREG(named.st_mode) || named.st_dev != opened.st_dev ||
	    named.st_ino != opened.st_ino || opened.st_nlink != 1)
		return -ESTALE;
	return 0;
}

int
hns5_pool_mark_hardware(struct hns5_pool *pool)
{
	static const char marker[] =
		"NEEDS_BSP_RESET: COMMON BMU VF0 PP0/LP0; stages follow\n";
	ssize_t count;
	int rc = pool_file_identity(pool);

	if (rc)
		return rc;
	count = pwrite(pool->lock_fd, marker, sizeof(marker) - 1, 0);
	if (count != (ssize_t)(sizeof(marker) - 1))
		return -EIO;
	if (fsync(pool->lock_fd) != 0)
		return system_failure("pool.marker.fsync");
	pool->touched = true;
	return 0;
}

static int
hns5_pool_open(struct hns5_pool *pool, const char *path)
{
	struct stat lock_stat;
	uint64_t bytes;
	int rc;

	if (pool == NULL)
		return -EINVAL;
	/* The caller picks the pool size before opening; memset() below must not
	 * wipe it (that used to leave bytes=0 and fail the hugetlbfs checks). */
	bytes = pool->bytes ? pool->bytes : HNS5_POOL_BYTES_DEFAULT;
	memset(pool, 0, sizeof(*pool));
	pool->bytes = bytes;
	pool->file_fd = -1;
	pool->lock_fd = -1;
	pool->dir_fd = -1;
	if (path == NULL || *path == '\0')
		return -EINVAL;
	rc = legacy_owner_check();
	if (rc)
		return rc;
	pool->lock_fd = open(HNS5_OWNER_LOCK_PATH,
			O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
	if (pool->lock_fd < 0)
		return system_failure("pool.lock.open");
	if (flock(pool->lock_fd, LOCK_EX | LOCK_NB) != 0) {
		rc = system_failure("pool.lock.flock");
		(void)close(pool->lock_fd);
		pool->lock_fd = -1;
		return rc;
	}
	if (fstat(pool->lock_fd, &lock_stat) != 0) {
		rc = system_failure("pool.lock.stat");
		goto fail;
	}
	if (!S_ISREG(lock_stat.st_mode)) {
		rc = -EBUSY;
		goto fail;
	}
	if (lock_stat.st_size != 0) {
		/*
		 * A previous run left the "needs BSP reset" marker behind because it
		 * exited without releasing the BMU (SIGKILL, or an app that closes
		 * the cryptodev without stopping it). We already hold the exclusive
		 * lock, so nobody else owns the BMU, and start_bmu() resets the whole
		 * BMU (VF unsetup + reset + setup) before any transfer. Recover here
		 * instead of failing with EBUSY and requiring a manual
		 * hns5_clean.sh run.
		 */
		HNS5_LOG(WARNING, "recovering stale BMU marker in %s",
			 HNS5_OWNER_LOCK_PATH);
		if (ftruncate(pool->lock_fd, 0) != 0 || fsync(pool->lock_fd) != 0) {
			rc = system_failure("pool.marker.recover");
			goto fail;
		}
	}
	/*
	 * path comes from HNS5_ENGINE_POOL_FILE (or the built-in default). It has
	 * to be validated before anything in this function touches the
	 * filesystem: the helper below opens the directory it validated and
	 * removes an unfit file through that handle, never by path again.
	 */
	rc = validate_pool_path(path);
	if (rc != 0)
		return rc;
	pool->path = strdup(path);
	if (pool->path == NULL) {
		rc = -ENOMEM;
		goto fail;
	}
	/*
	 * Pool file policy (we hold the exclusive BMU lock, so nothing alive can
	 * own it):
	 *
	 *  - a regular file of exactly pool->bytes is *reused*. On hugetlbfs that
	 *    maps the very same physical hugepages as the previous run, which pins
	 *    the pool's physical address. The net pool is allocated from the same
	 *    hugepage pool right after this one, so keeping this block fixed also
	 *    stops net's memzone from alternating between two placements, which
	 *    was what pushed the PPE's pre-requested buffers out of reach on every
	 *    other start.
	 *  - anything else (wrong size, wrong type, leftovers of an old build) is
	 *    removed by the helper above and a fresh file is created here. Both the
	 *    check and the removal happen through the validated directory handle.
	 */
	{
		bool reuse = false;

		rc = hns5_hugepage_open_directory(path, pool->bytes, &reuse);
		if (rc < 0) {
			goto fail;
		}
		pool->dir_fd = rc;
		if (reuse) {
			HNS5_LOG(DEBUG, "reusing SEC pool file %s: physical layout "
				 "is pinned across runs", path);
			pool->file_fd = openat(pool->dir_fd,
					pool_file_name(path),
					O_RDWR | O_CLOEXEC | O_NOFOLLOW);
			if (pool->file_fd < 0) {
				rc = -errno;
				goto fail;
			}
			rc = map_pool(pool, true);
			if (rc != 0) {
				goto fail;
			}
			return 0;
		}
	}
	pool->file_fd = openat(pool->dir_fd, pool_file_name(path),
			O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
	if (pool->file_fd < 0 && errno == EEXIST) {
		/*
		 * Stale pool file from a run that never got to hns5_pool_close().
		 * We hold the exclusive BMU lock, so it cannot belong to a live
		 * process: drop it and create a fresh one instead of requiring a
		 * manual hns5_clean.sh run.
		 */
		HNS5_LOG(WARNING, "removing stale BMU pool file %s", path);
		if (unlinkat(pool->dir_fd, pool_file_name(path), 0) != 0) {
			rc = system_failure("pool.file.unlink_stale");
			goto fail;
		}
		pool->file_fd = openat(pool->dir_fd, pool_file_name(path),
				O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
	}
	if (pool->file_fd < 0) {
		rc = system_failure("pool.file.create");
		goto fail;
	}
	rc = map_pool(pool, false);
	if (rc != 0)
		goto fail;
	return 0;
fail:
	HNS5_LOG(ERR, "pool open failed: rc=%d bytes=%llu path=%s", rc,
		 (unsigned long long)pool->bytes,
		 (pool->path != NULL) ? pool->path : "(unknown)");
	if (pool->path != NULL) {
		free(pool->path);
		pool->path = NULL;
	}
	if (pool->file_fd >= 0) {
		(void)close(pool->file_fd);
		pool->file_fd = -1;
	}
	if (pool->dir_fd >= 0) {
		(void)close(pool->dir_fd);
		pool->dir_fd = -1;
	}
	if (pool->lock_fd >= 0) {
		(void)close(pool->lock_fd);
		pool->lock_fd = -1;
	}
	return rc;
}

static int
hns5_pool_close(struct hns5_pool *pool)
{
	int rc = 0;

	if (pool->touched && !pool->recovered) {
		HNS5_LOG(ERR, "pool retained with recovery marker; BSP reset required");
		return -EIO;
	}
	if (pool->va != NULL && munmap(pool->va, pool->bytes) != 0)
		rc = system_failure("pool.munmap");
	/*
	 * Keep the file so the next run maps the same physical pages; only drop it
	 * when its identity check fails (the file was replaced behind our back).
	 */
	if (rc == 0 && pool->file_fd >= 0) {
		if (pool_file_identity(pool) != 0 && pool->dir_fd >= 0 &&
		    pool->path != NULL &&
		    unlinkat(pool->dir_fd, pool_file_name(pool->path), 0) != 0)
			rc = system_failure("pool.file.unlink");
	}
	if (pool->file_fd >= 0 && close(pool->file_fd) != 0 && !rc)
		rc = system_failure("pool.file.close");
	if (pool->dir_fd >= 0 && close(pool->dir_fd) != 0 && !rc)
		rc = system_failure("pool.directory.close");
	if (rc == 0 && pool->recovered && pool->lock_fd >= 0) {
		if (ftruncate(pool->lock_fd, 0) != 0)
			rc = system_failure("pool.marker.clear");
		else if (fsync(pool->lock_fd) != 0)
			rc = system_failure("pool.marker.sync");
	}
	if (pool->lock_fd >= 0 && close(pool->lock_fd) != 0 && !rc)
		rc = system_failure("pool.lock.close");
	free(pool->path);
	pool->path = NULL;
	pool->va = NULL;
	pool->file_fd = -1;
	pool->lock_fd = -1;
	pool->dir_fd = -1;
	return rc;
}

/* ---------------------------------------------------------------- bmu reset */

int
hns5_bmu_reset(void)
{
	struct hidrv_urm_dev_info info = {
		.dev_base_name = "bmu_vf",
		.module_id = URM_BMU,
		.dev_type = HIDRV_URM_VF_DEV,
		.die_id = 0,
		.vf = { .pf_id = 0, .vf_id = 0 }
	};
	struct hidrv_urm_res registers = { 0 };
	struct ndrv_bmu_vf_open_cfg config = { 0 };
	unsigned int reset_rc;
	unsigned int close_rc;
	handle native_handle;
	int rc;

	rc = hidrv_udev_map_res(&info, "reg", &registers);
	if (rc != 0)
		return -EIO;
	if (registers.vaddr == NULL || registers.size == 0 ||
	    registers.size > UINT32_MAX) {
		hidrv_udev_unmap_res(&registers);
		return -EIO;
	}
	config.reg.io_base = registers.vaddr;
	config.reg.io_size = (unsigned int)registers.size;
	native_handle = ndrv_bmu_vf_open(&config);
	if (native_handle == NULL) {
		hidrv_udev_unmap_res(&registers);
		return -EIO;
	}
	reset_rc = ndrv_bmu_vf_reset(native_handle);
	close_rc = ndrv_bmu_vf_close(native_handle);
	hidrv_udev_unmap_res(&registers);
	return (reset_rc != 0 || close_rc != 0) ? -EIO : 0;
}

/* ---------------------------------------------------------------- lifecycle */

static pthread_mutex_t lifecycle = PTHREAD_MUTEX_INITIALIZER;
static struct hns5_bmu *shared;
static unsigned int users;
static _Atomic pid_t process_pid;

void
hns5_bmu_poison(struct hns5_bmu *r, const char *reason)
{
	/*
	 * Report the cause once: once poisoned, every enqueue/dequeue silently
	 * returns 0, so without this line the only visible symptom is a crypto
	 * device that stops working with no explanation.
	 */
	if (r == NULL) {
		HNS5_LOG(ERR, "BMU poison requested with no BMU: %s\n",
			 (reason != NULL) ? reason : "unknown");
		return;
	}
	if (!HNS5_BMU_POISONED(r))
		HNS5_LOG(ERR, "BMU poisoned: %s\n",
			 (reason != NULL) ? reason : "unknown");
	HNS5_BMU_SET_POISONED(r);
}

/*
 * Translate a VA inside the pool mapping to its physical address. The range is
 * checked against the mapping the caller registered: pagemap alone cannot tell
 * a huge page from any other present page, so translating an address outside
 * the pool would hand the BMU a physical address it must not DMA to.
 */
static int
hns5_va_to_pa(uint64_t va, uint64_t base, uint64_t bytes, uint64_t *pa)
{
	long page_size = sysconf(_SC_PAGESIZE);
	uint64_t entry = 0;
	uint64_t off;
	uint64_t pfn;
	int fd;
	ssize_t n;
	int saved;

	if (page_size <= 0 || pa == NULL)
		return -EINVAL;
	if (va < base || va - base >= bytes)
		return -EINVAL;
	off = (va / (uint64_t)page_size) * sizeof(entry);
	fd = open("/proc/self/pagemap", O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return -errno;
	n = pread(fd, &entry, sizeof(entry), (off_t)off);
	saved = errno;
	(void)close(fd);
	if (n != (ssize_t)sizeof(entry))
		return (n < 0) ? -saved : -EIO;
	/* See map_pool(): only the present bit and the PFN are meaningful here. */
	pfn = entry & HNS5_PAGEMAP_PFN_MASK;
	if ((entry & HNS5_PAGEMAP_PRESENT) == 0 || pfn == 0)
		return -EACCES;
	if (pfn > UINT64_MAX / (uint64_t)page_size)
		return -EOVERFLOW;
	*pa = pfn * (uint64_t)page_size + (va % (uint64_t)page_size);
	return 0;
}

static int
start_bmu(struct hns5_bmu *r)
{
	struct hidrv_bmu_vf_cfg cfg = { .endian = HIDRV_BMU_VF_ENDIAN_LITTLE };
	if (r->pool.bytes - HNS5_QUEUE_RESERVE_BYTES > UINT32_MAX) {
		HNS5_LOG(ERR, "start_bmu: data region %llu B does not fit the "
			 "u32 size field of hidrv_bmu_pp_cfg\n",
			 (unsigned long long)(r->pool.bytes -
					      HNS5_QUEUE_RESERVE_BYTES));
		return -EOVERFLOW;
	}
	struct hidrv_bmu_pp_cfg pp = {
		.phys_addr = r->pool.pa + HNS5_QUEUE_RESERVE_BYTES,
		.addr = (unsigned char *)r->pool.va + HNS5_QUEUE_RESERVE_BYTES,
		.size = (uint32_t)(r->pool.bytes - HNS5_QUEUE_RESERVE_BYTES)
	};
	/*
	 * The logical pool may only occupy the blocks the data region actually
	 * spans. Deriving this keeps min/max in step with pp.size above: a fixed
	 * count would either leave a larger pool_mb unusable or demand blocks a
	 * smaller pool does not have.
	 */
	uint32_t blocks = (uint32_t)((r->pool.bytes - HNS5_QUEUE_RESERVE_BYTES) /
				     HNS5_BMU_BLOCK_BYTES);

	if (blocks == 0U || blocks > HNS5_BMU_BLOCK_MAX) {
		HNS5_LOG(ERR, "start_bmu: data region spans %u blocks, outside "
			 "1..%u - adjust pool_mb", blocks, HNS5_BMU_BLOCK_MAX);
		return -EINVAL;
	}
	struct hidrv_bmu_hard_mng_lp_cfg lp = {
		.buffer_size = HNS5_BUFFER_BYTES,
		.buffer_max = 0xffffff,
		.buffer_min = 0xffffff,
		.max_block_num = blocks,
		.min_block_num = blocks
	};
	int eth = hidrv_eth_get_devid(0, 0);
	int pf_devid;
	int rc;

	/* Size plan of the SEC pool. Memory addresses are never logged at any
	 * level: the pool file is reused across runs, so its layout is stable by
	 * design and publishing it would describe this board's memory map. */
	HNS5_LOG(NOTICE, "SEC pool: size=%uMB (buffers %uMB, "
		 "queue reserve %uMB, buffer %uB)\n",
		 (unsigned int)(r->pool.bytes >> HNS5_MIB_SHIFT),
		 (unsigned int)((r->pool.bytes - HNS5_QUEUE_RESERVE_BYTES) >> HNS5_MIB_SHIFT),
		 HNS5_QUEUE_RESERVE_BYTES >> HNS5_MIB_SHIFT, HNS5_BUFFER_BYTES);

	if (eth < 0 ||
	    hidrv_eth_set_init_mode((unsigned)eth, HIDRV_INIT_HARD_MODE, 0))
		return -EIO;
	/*
	 * Re-initialize the BMU PF before touching the VF. The VF-level reset
	 * below does not clear the physical-pool block list nor the logical pool
	 * free lists, so the buffers a previous process left there stay at the top
	 * of the free list: the PPE would hand them out for the first packets of
	 * this run, but their memory is gone, so every one of those packets is
	 * lost. This is the same step the vendor driver performs at start; doing it
	 * here (before this process creates any pool) is safe because no pool is
	 * configured yet.
	 */
	pf_devid = hidrv_bmu_get_pf_devid(0, 0);
	if (pf_devid < 0) {
		HNS5_LOG(NOTICE, "BMU PF devid unavailable (%d); skipping PF re-init\n",
			 pf_devid);
	}
	if (pf_devid >= 0) {
		struct hidrv_bmu_pf_cfg pf_cfg = {
			.blk_size = HIDRV_BMU_BLKSIZE_4M,
			.endian = HIDRV_BMU_PF_ENDIAN_LITTLE,
			.mb_buf_rls_overflow_addr = 0,
			.vf_num = 1,
		};

		pf_cfg.pool[0].vf_id = 0;
		pf_cfg.pool[0].lp_num = HNS5_BMU_POOL_MAX;
		pf_cfg.pool[0].pp_num = HNS5_BMU_POOL_MAX;
		rc = hidrv_bmu_pf_setup((uint32_t)pf_devid, &pf_cfg, NULL);
		if (rc != 0) {
			/* Not fatal: continue with the VF-level reset below. */
			HNS5_LOG(NOTICE, "BMU PF re-init failed (%d); stale buffers "
				 "of a previous run may be handed to the PPE\n", rc);
		} else {
			HNS5_LOG(DEBUG, "BMU PF re-initialized (drops stale pool state)\n");
		}
	}

	/*
	 * Every step is reported individually: a bare -EIO here makes the failure
	 * indistinguishable between "the BSP device layer is wedged" (all opens
	 * fail afterwards) and a genuine configuration problem.
	 */
	r->bmu_vf = hidrv_bmu_get_vf_devid(0, 0, 0);
	if (r->bmu_vf < 0) {
		HNS5_LOG(ERR, "start_bmu: get_vf_devid failed (%d)\n", r->bmu_vf);
		return -EIO;
	}
	if (hns5_pool_mark_hardware(&r->pool)) {
		HNS5_LOG(ERR, "start_bmu: mark_hardware failed\n");
		return -EIO;
	}
	if (hidrv_bmu_vf_unsetup((unsigned)r->bmu_vf)) {
		HNS5_LOG(ERR, "start_bmu: hidrv_bmu_vf_unsetup failed\n");
		return -EIO;
	}
	if (hns5_bmu_reset()) {
		HNS5_LOG(ERR, "start_bmu: hns5_bmu_reset failed (udev map / "
			 "ndrv_bmu_vf_open / reset); the BSP device layer may be "
			 "wedged - a board reboot is the reliable recovery\n");
		return -EIO;
	}
	r->bmu_vf = hidrv_bmu_get_vf_devid(0, 0, 0);
	if (r->bmu_vf < 0) {
		HNS5_LOG(ERR, "start_bmu: re-get vf devid failed (%d)\n", r->bmu_vf);
		return -EIO;
	}
	if (hidrv_bmu_vf_setup((unsigned)r->bmu_vf, &cfg, NULL)) {
		HNS5_LOG(ERR, "start_bmu: hidrv_bmu_vf_setup failed\n");
		return -EIO;
	}
	/*
	 * Register the pool in 32 MiB chunks. A single init_pp() over the
	 * whole region assumes the hugetlbfs pages are physically
	 * contiguous, which is not guaranteed: a large pool then fails
	 * (rc -18) and the whole PMD cannot start. init_pp() replaces the
	 * block list with the first chunk, add_vpp_blk() appends the rest,
	 * so each chunk only has to be contiguous within one hugepage.
	 * Base the chunk boundaries on the hugepage base, not on the data
	 * start (data begins HNS5_QUEUE_RESERVE_BYTES into the first page).
	 */
	{
		struct hidrv_urm_dev_info vfinfo = { 0 };
		struct hidrv_urm_res vfreg = { 0 };
		struct ndrv_bmu_vf_open_cfg open_cfg = { 0 };
		union hidrv_dev_id vid = { .dev_id = (uint32_t)r->bmu_vf };
		uint64_t pool_va = (uint64_t)(uintptr_t)r->pool.va;
		uint64_t data_end = r->pool.bytes;
		uint64_t cur = HNS5_QUEUE_RESERVE_BYTES;
		handle vfhandle;
		bool first = true;

		vfinfo.dev_base_name = "bmu_vf";
		vfinfo.module_id = URM_BMU;
		vfinfo.dev_type = HIDRV_URM_VF_DEV;
		vfinfo.die_id = vid.die_id;
		vfinfo.vf.pf_id = vid.pf_id;
		vfinfo.vf.vf_id = vid.vf_id;
		if (hidrv_udev_map_res(&vfinfo, "reg", &vfreg) != 0 ||
		    vfreg.vaddr == NULL) {
			HNS5_LOG(ERR, "start_bmu: cannot map BMU VF registers\n");
			return -EIO;
		}
		open_cfg.reg.io_base = vfreg.vaddr;
		open_cfg.reg.io_size = (uint32_t)vfreg.size;
		vfhandle = ndrv_bmu_vf_open(&open_cfg);
		if (vfhandle == NULL) {
			HNS5_LOG(ERR, "start_bmu: cannot open BMU VF handle\n");
			return -EIO;
		}
		/* bmudrv_open_vf reuses the driver by io_base, so the mempool
		 * gets the same handle later. Never close it here. */

		while (cur < data_end) {
			uint64_t page_end = ((cur / HNS5_HUGE_BLOCK_BYTES) + 1U) *
					    (uint64_t)HNS5_HUGE_BLOCK_BYTES;
			uint64_t end = (page_end < data_end) ? page_end : data_end;
			uint32_t size = (uint32_t)(end - cur);
			uint64_t pa = 0;

			if (hns5_va_to_pa(pool_va + cur, pool_va, data_end, &pa) != 0) {
				HNS5_LOG(ERR, "start_bmu: cannot resolve PA at +%llu\n",
					 (unsigned long long)cur);
				return -EIO;
			}
			if (first) {
				pp.phys_addr = pa;
				pp.addr = (unsigned char *)(uintptr_t)(pool_va + cur);
				pp.size = size;
				if (hidrv_bmu_init_pp((unsigned)r->bmu_vf, HNS5_SEC_BMU_POOL_ID, &pp)) {
					HNS5_LOG(ERR, "start_bmu: init_pp(%u) failed "
						 "(size=%u)\n",
						 HNS5_SEC_BMU_POOL_ID, pp.size);
					return -EIO;
				}
				first = false;
			} else if (ndrv_bmu_vf_add_vpp_blk(vfhandle, HNS5_SEC_BMU_POOL_ID, pa, size) != 0) {
				HNS5_LOG(ERR, "start_bmu: add_vpp_blk failed at +%llu "
					 "(size=%u)\n", (unsigned long long)cur, size);
				return -EIO;
			}
			cur = end;
		}
	}
	if (hidrv_bmu_init_hard_mng_lp((unsigned)r->bmu_vf, HNS5_SEC_BMU_POOL_ID, &lp)) {
		HNS5_LOG(ERR, "start_bmu: init_hard_mng_lp(%u) failed\n",
			 HNS5_SEC_BMU_POOL_ID);
		return -EIO;
	}
	if (hidrv_bmu_virt2phys((unsigned)r->bmu_vf, pp.addr) != pp.phys_addr) {
		HNS5_LOG(ERR, "start_bmu: virt2phys of the pool base "
			 "disagrees with the registered physical address\n");
		return -EIO;
	}
	return 0;
}

int
hns5_bmu_acquire(struct hns5_bmu **out, const char *path,
		     uint64_t pool_bytes)
{
	struct hns5_bmu *r;
	char configured[PATH_MAX];
	int rc;

	if (out == NULL || (process_pid && process_pid != getpid()))
		return -EINVAL;
	*out = NULL;
	if (pthread_mutex_lock(&lifecycle))
		return -EIO;
	if (shared != NULL) {
		if (HNS5_BMU_POISONED(shared) || users == UINT_MAX)
			rc = -EIO;
		else {
			++users;
			*out = shared;
			rc = 0;
		}
		goto done;
	}
	rc = hns5_config_pool(configured, sizeof(configured));
	if (rc)
		goto done;
	if (path == NULL)
		path = configured;
	r = calloc(1, sizeof(*r));
	if (r == NULL) {
		rc = -ENOMEM;
		goto done;
	}
	r->owner_pid = getpid();
	r->bmu_vf = -1;
	if (pthread_mutex_init(&r->queue_lock, NULL)) {
		free(r);
		rc = -EIO;
		goto done;
	}
	r->pool.bytes = pool_bytes ? pool_bytes : HNS5_POOL_BYTES_DEFAULT;
	rc = hns5_pool_open(&r->pool, path);
	if (rc) {
		if (r->pool.touched) {
			hns5_bmu_poison(r, "partial common initialization");
			hns5_pool_close(&r->pool);
			shared = r;
			process_pid = getpid();
		} else {
			hns5_pool_close(&r->pool);
			pthread_mutex_destroy(&r->queue_lock);
			free(r);
		}
		goto done;
	}
	rc = start_bmu(r);
	if (rc) {
		if (r->pool.touched) {
			hns5_bmu_poison(r, "partial common initialization");
			hns5_pool_close(&r->pool);
			shared = r;
			process_pid = getpid();
		} else {
			hns5_pool_close(&r->pool);
			pthread_mutex_destroy(&r->queue_lock);
			free(r);
		}
		goto done;
	}
	shared = r;
	users = 1;
	process_pid = getpid();
	*out = r;
done:
	pthread_mutex_unlock(&lifecycle);
	return rc;
}

int
hns5_bmu_release(struct hns5_bmu *r)
{
	int rc = 0;

	/* Only the pointer comparison happens outside the lock: callers may hold
	 * a stale BMU pointer after it was released (a second hns5_dev_close()
	 * during teardown), and dereferencing it would be a use-after-free.
	 * shared is cleared under the same lock that frees it, so once the lock
	 * is held, r == shared implies r is still alive - every read of r below
	 * relies on that. */
	if (r == NULL || r != shared)
		return -EINVAL;
	if (pthread_mutex_lock(&lifecycle))
		return -EIO;
	if (r != shared || r->owner_pid != getpid()) {
		rc = -EINVAL;
		goto done;
	}
	if (!users) {
		rc = -EINVAL;
		goto done;
	}
	if (--users)
		goto done;
	if (pthread_mutex_lock(&r->queue_lock)) {
		rc = -EIO;
		goto done;
	}
	if (HNS5_BMU_POISONED(r))
		rc = -EIO;
	if (!rc && hidrv_bmu_vf_unsetup((unsigned)r->bmu_vf))
		rc = -EIO;
	if (!rc)
		rc = hns5_bmu_reset();
	if (!rc)
		r->pool.recovered = true;
	else
		hns5_bmu_poison(r, "common close/reset incomplete");
	if (hns5_pool_close(&r->pool) != 0)
		rc = -EIO;
	pthread_mutex_unlock(&r->queue_lock);
	if (!rc) {
		pthread_mutex_destroy(&r->queue_lock);
		free(r);
		shared = NULL;
	} else
		hns5_bmu_poison(r, "close incomplete");
done:
	pthread_mutex_unlock(&lifecycle);
	return rc;
}

/*
 * Last-chance release at process exit.
 *
 * Apps such as examples/l2fwd-crypto call rte_cryptodev_close() on a device
 * that was never stopped; libcryptodev rejects that ("Device must be stopped
 * before closing"), so hns5_dev_close() - and therefore
 * hns5_bmu_release() - never run. The BMU pool file and the "needs BSP
 * reset" marker then survive the process, and the next start used to need a
 * manual hns5_clean.sh. Release whatever is still held here so that a normal
 * exit leaves nothing behind.
 */
RTE_FINI(hns5_bmu_exit_release)
{
	if (shared == NULL || shared->owner_pid != getpid())
		return;
	/* The process is going away: force a full release even if several
	 * cryptodevs still reference the shared BMU state. */
	users = 1;
	(void)hns5_bmu_release(shared);
}

int
hns5_bmu_lock(struct hns5_bmu *r, int *cancel_state)
{
	int rc;

	if (r == NULL || r->owner_pid != getpid())
		return -EINVAL;
	rc = pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, cancel_state);
	if (rc)
		return -rc;
	rc = pthread_mutex_lock(&r->queue_lock);
	if (rc) {
		pthread_setcancelstate(*cancel_state, NULL);
		return -rc;
	}
	if (HNS5_BMU_POISONED(r)) {
		hns5_bmu_unlock(r, *cancel_state);
		return -EIO;
	}
	return 0;
}

void
hns5_bmu_unlock(struct hns5_bmu *r, int cancel_state)
{
	pthread_mutex_unlock(&r->queue_lock);
	pthread_setcancelstate(cancel_state, NULL);
}

void *
hns5_bmu_alloc(struct hns5_bmu *r, uint64_t *pa)
{
	void *p;
	uintptr_t offset;

	if (r == NULL || pa == NULL)
		return NULL;
	if (HNS5_BMU_POISONED(r))
		return NULL;
	p = hidrv_bmu_pool_alloc((unsigned)r->bmu_vf, 0);
	if (p == NULL)
		return NULL;
	offset = (uintptr_t)p - (uintptr_t)r->pool.va;
	*pa = hidrv_bmu_virt2phys((unsigned)r->bmu_vf, p);
	if (offset < HNS5_QUEUE_RESERVE_BYTES ||
	    offset > r->pool.bytes - HNS5_BUFFER_BYTES ||
	    (offset - HNS5_QUEUE_RESERVE_BYTES) % HNS5_BUFFER_BYTES ||
	    ((uintptr_t)p & 63) || (*pa & 63) ||
	    *pa != r->pool.pa + offset ||
	    hidrv_bmu_virt2phys((unsigned)r->bmu_vf,
			(unsigned char *)p + HNS5_BUFFER_BYTES - 1) !=
			    *pa + HNS5_BUFFER_BYTES - 1) {
		/* Return the segment before poisoning: the free list belongs to
		 * the BSP, and a buffer we never handed back is lost to every
		 * later process, not just to this one. */
		(void)hidrv_bmu_pool_free((unsigned)r->bmu_vf, p);
		hns5_bmu_poison(r, "invalid BMU allocation/address");
		return NULL;
	}
	return p;
}

int
hns5_bmu_free(struct hns5_bmu *r, void *p)
{
	/* Defensive only: every caller today passes a live BMU and a real
	 * segment. Handing NULL to the BSP would be a driver bug, and it is
	 * cheaper to refuse than to find out through the BSP's error path.
	 */
	if (r == NULL || p == NULL)
		return -EINVAL;
	if (HNS5_BMU_POISONED(r))
		return -EIO;
	if (hidrv_bmu_pool_free((unsigned)r->bmu_vf, p)) {
		hns5_bmu_poison(r, "BMU free failed");
		return -EIO;
	}
	return 0;
}
