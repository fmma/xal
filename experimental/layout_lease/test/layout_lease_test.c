// SPDX-License-Identifier: BSD-3-Clause
/*
 * What a layout lease from /dev/layout_lease does on XFS, as observed: which operations by another
 * process break it and wait for its release, and how the device behaves.
 *
 *   layout_lease_test <directory on XFS> [reflink-only]
 *
 * Run as root with the module loaded. The timeout case runs only with
 * /proc/sys/fs/lease-break-time at 5 or less. With reflink-only the test expects what a kernel
 * without CONFIG_EXPORTFS_BLOCK_OPS does, where the module has to be loaded with force=1.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/falloc.h>
#include <linux/fiemap.h>
#include <linux/fs.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "layout_lease.h"

#define FILE_SIZE (1 << 20)
#define BLOCK 4096

/* How long a break may take to arrive, and how long a breaker is watched for waiting */
#define BREAK_MS 500
#define WAIT_MS 300
/* How long an operation may take once nothing holds it up */
#define DONE_MS 5000

static const char *g_dir;
static bool g_block_ops = true; ///< XFS breaks the lease on a write, not on a reflink alone
static int g_dev = -1;
static int g_sig;
static int g_fails;
static int g_checks;

struct op_ctx {
	char path[512];
	char other[512];
	int fd; ///< The leased descriptor, which the child inherits
};

struct op_result {
	int err;
	int ms;
};

static void
check(bool ok, const char *what)
{
	g_checks++;
	if (!ok) {
		g_fails++;
	}
	printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
	fflush(stdout);
}

static int
now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);

	return (int)(ts.tv_sec * 1000 + ts.tv_nsec / 1000000);
}

static int
ll_set(int dev, int fd, int type)
{
	struct layout_lease_arg arg = {.fd = fd, .type = type};
	int err;

	err = ioctl(dev, LAYOUT_LEASE_IOC_SET, &arg);

	return err ? -errno : 0;
}

/* What F_GETLEASE would say, were the lease one of its kind */
static int
ll_get(int dev, int fd)
{
	struct layout_lease_arg arg = {.fd = fd, .type = -1};
	int err;

	err = ioctl(dev, LAYOUT_LEASE_IOC_GET, &arg);

	return err ? -errno : arg.type;
}

/* Fills ext with up to n extents of the range; the number of extents, or -errno */
static int
ll_map(int dev, int fd, int flags, uint64_t offset, uint64_t length,
       struct layout_lease_extent *ext, int n)
{
	struct layout_lease_map arg = {
	    .fd = fd,
	    .flags = flags,
	    .offset = offset,
	    .length = length,
	    .count = n,
	    .extents = (uintptr_t)ext,
	};
	int err;

	err = ioctl(dev, LAYOUT_LEASE_IOC_MAP, &arg);

	return err ? -errno : (int)arg.count;
}

static int
ll_commit(int dev, int fd, uint64_t offset, uint64_t length, uint64_t size)
{
	struct layout_lease_commit arg = {
	    .fd = fd, .offset = offset, .length = length, .size = size};
	int err;

	err = ioctl(dev, LAYOUT_LEASE_IOC_COMMIT, &arg);

	return err ? -errno : 0;
}

static void
die(const char *what)
{
	perror(what);
	exit(2);
}

/* A file of FILE_SIZE written blocks, on disk */
static void
make_file(const char *path)
{
	char *buf = malloc(FILE_SIZE);
	int fd;

	memset(buf, 0x5a, FILE_SIZE);
	fd = open(path, O_CREAT | O_TRUNC | O_WRONLY, 0644);
	if (fd < 0 || pwrite(fd, buf, FILE_SIZE, 0) != FILE_SIZE || fsync(fd)) {
		die(path);
	}
	close(fd);
	free(buf);
}

/* Break signals go to this process and carry fd */
static void
arm(int fd)
{
	if (fcntl(fd, F_SETSIG, g_sig) || fcntl(fd, F_SETOWN, getpid())) {
		die("F_SETSIG");
	}
}

/* 1 when a break of the lease on fd arrives within ms, 0 when none does; fd -1 only drains */
static int
wait_break(int fd, int ms)
{
	int deadline = now_ms() + ms;
	sigset_t set;
	siginfo_t si;

	sigemptyset(&set);
	sigaddset(&set, g_sig);
	sigaddset(&set, SIGIO);

	for (;;) {
		int left = deadline - now_ms();
		struct timespec timeout = {0};
		int sig;

		if (left > 0) {
			timeout.tv_sec = left / 1000;
			timeout.tv_nsec = (left % 1000) * 1000000L;
		}
		sig = sigtimedwait(&set, &si, &timeout);
		if (sig < 0) {
			return 0;
		}
		if (fd >= 0 && sig == g_sig && si.si_code == POLL_MSG && si.si_fd == fd) {
			return 1;
		}
	}
}

static bool
fdinfo_has_lease(int fd)
{
	char path[64], line[256];
	bool found = false;
	FILE *f;

	snprintf(path, sizeof(path), "/proc/self/fdinfo/%d", fd);
	f = fopen(path, "r");
	if (!f) {
		return false;
	}
	while (!found && fgets(line, sizeof(line), f)) {
		found = !strncmp(line, "lock:", 5) && strstr(line, " LEASE ");
	}
	fclose(f);

	return found;
}

static int
op_open_wronly(struct op_ctx *c)
{
	int fd = open(c->path, O_WRONLY);

	if (fd < 0) {
		return -errno;
	}
	close(fd);

	return 0;
}

static int
op_open_trunc(struct op_ctx *c)
{
	int fd = open(c->path, O_WRONLY | O_TRUNC);

	if (fd < 0) {
		return -errno;
	}
	close(fd);

	return 0;
}

static int
do_pwrite(const char *path, int flags, off_t off)
{
	void *buf;
	ssize_t n;
	int fd;

	if (posix_memalign(&buf, BLOCK, BLOCK)) {
		return -ENOMEM;
	}
	memset(buf, 0xa5, BLOCK);
	fd = open(path, O_WRONLY | flags);
	if (fd < 0) {
		return -errno;
	}
	n = pwrite(fd, buf, BLOCK, off);
	if (n != BLOCK) {
		return n < 0 ? -errno : -EIO;
	}
	close(fd);
	free(buf);

	return 0;
}

static int
op_pread(struct op_ctx *c)
{
	char buf[BLOCK];
	int fd = open(c->path, O_RDONLY);

	if (fd < 0) {
		return -errno;
	}
	if (pread(fd, buf, sizeof(buf), 0) != sizeof(buf)) {
		return -EIO;
	}
	close(fd);

	return 0;
}

static int
op_pwrite(struct op_ctx *c)
{
	return do_pwrite(c->path, 0, 0);
}

static int
op_pwrite_direct(struct op_ctx *c)
{
	return do_pwrite(c->path, O_DIRECT, 0);
}

static int
op_pwrite_append(struct op_ctx *c)
{
	return do_pwrite(c->path, 0, FILE_SIZE);
}

/* Through the open file that holds the lease */
static int
op_pwrite_own(struct op_ctx *c)
{
	char buf[BLOCK];

	memset(buf, 0xa5, sizeof(buf));
	if (pwrite(c->fd, buf, sizeof(buf), 0) != sizeof(buf)) {
		return -errno;
	}

	return 0;
}

static int
op_truncate_shrink(struct op_ctx *c)
{
	return truncate(c->path, FILE_SIZE / 2) ? -errno : 0;
}

static int
op_truncate_grow(struct op_ctx *c)
{
	return truncate(c->path, FILE_SIZE * 2) ? -errno : 0;
}

static int
do_fallocate(const char *path, int mode, off_t off)
{
	int fd = open(path, O_WRONLY);
	int err;

	if (fd < 0) {
		return -errno;
	}
	err = fallocate(fd, mode, off, BLOCK * 4) ? -errno : 0;
	close(fd);

	return err;
}

static int
op_fallocate_prealloc(struct op_ctx *c)
{
	return do_fallocate(c->path, 0, FILE_SIZE);
}

static int
op_fallocate_punch(struct op_ctx *c)
{
	return do_fallocate(c->path, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, 0);
}

static int
do_clone(const char *from, const char *to)
{
	int src = open(from, O_RDONLY);
	int dst = open(to, O_WRONLY | O_CREAT, 0644);
	int err;

	if (src < 0 || dst < 0) {
		return -errno;
	}
	err = ioctl(dst, FICLONE, src) ? -errno : 0;
	close(src);
	close(dst);

	return err;
}

static int
op_reflink_from(struct op_ctx *c)
{
	return do_clone(c->path, c->other);
}

static int
op_reflink_into(struct op_ctx *c)
{
	return do_clone(c->other, c->path);
}

static int
op_mmap_write(struct op_ctx *c)
{
	int fd = open(c->path, O_RDWR);
	char *map;

	if (fd < 0) {
		return -errno;
	}
	map = mmap(NULL, BLOCK, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (map == MAP_FAILED) {
		return -errno;
	}
	map[0] = 0x11;
	if (msync(map, BLOCK, MS_SYNC)) {
		return -errno;
	}
	munmap(map, BLOCK);
	close(fd);

	return 0;
}

static int
op_fsync(struct op_ctx *c)
{
	int fd = open(c->path, O_RDONLY);
	int err;

	if (fd < 0) {
		return -errno;
	}
	err = fsync(fd) ? -errno : 0;
	close(fd);

	return err;
}

static int
op_fiemap(struct op_ctx *c)
{
	struct fiemap fm = {.fm_length = FILE_SIZE};
	int fd = open(c->path, O_RDONLY);
	int err;

	if (fd < 0) {
		return -errno;
	}
	err = ioctl(fd, FS_IOC_FIEMAP, &fm) ? -errno : 0;
	close(fd);

	return err;
}

static int
op_chmod(struct op_ctx *c)
{
	return chmod(c->path, 0600) ? -errno : 0;
}

static int
op_rename(struct op_ctx *c)
{
	return rename(c->path, c->other) ? -errno : 0;
}

static int
op_unlink(struct op_ctx *c)
{
	return unlink(c->path) ? -errno : 0;
}

/* Starts op in a child that waits for a byte on *go, and reports on *res */
static pid_t
spawn(int (*op)(struct op_ctx *), struct op_ctx *c, int *go, int *res)
{
	int gop[2], resp[2];
	struct op_result r;
	pid_t pid;
	char b;
	int t0;

	if (pipe(gop) || pipe(resp)) {
		die("pipe");
	}
	pid = fork();
	if (pid < 0) {
		die("fork");
	}
	if (!pid) {
		/* The child's copy would keep the device, and with it every lease, open */
		close(g_dev);
		close(gop[1]);
		close(resp[0]);
		if (read(gop[0], &b, 1) != 1) {
			_exit(2);
		}
		t0 = now_ms();
		r.err = op(c);
		r.ms = now_ms() - t0;
		if (write(resp[1], &r, sizeof(r)) != sizeof(r)) {
			_exit(2);
		}
		_exit(0);
	}
	close(gop[0]);
	close(resp[1]);
	*go = gop[1];
	*res = resp[0];

	return pid;
}

/* 1 with *r filled when the child reports within ms, 0 when it does not */
static int
reap(pid_t pid, int res, int ms, struct op_result *r)
{
	struct pollfd pfd = {.fd = res, .events = POLLIN};

	if (poll(&pfd, 1, ms) != 1) {
		return 0;
	}
	if (read(res, r, sizeof(*r)) != sizeof(*r)) {
		r->err = -ECHILD;
	}
	close(res);
	waitpid(pid, NULL, 0);

	return 1;
}

static void
paths(struct op_ctx *c, const char *name)
{
	snprintf(c->path, sizeof(c->path), "%s/ll_%s", g_dir, name);
	snprintf(c->other, sizeof(c->other), "%s/ll_%s.other", g_dir, name);
	unlink(c->path);
	unlink(c->other);
}

/*
 * Runs op in another process while this one holds the lease, and checks that the lease breaks
 * when expected. On a break the other process has to wait until the release.
 */
static void
breaks(const char *name, int (*op)(struct op_ctx *), bool expect, bool with_other, int oflags)
{
	struct op_result r = {0};
	struct op_ctx c = {0};
	int go, res, broke, waited = 0, done = 0;
	char what[256];
	pid_t pid;

	wait_break(-1, 0);
	paths(&c, name);
	make_file(c.path);
	if (with_other) {
		make_file(c.other);
	}

	c.fd = open(c.path, oflags);
	if (c.fd < 0) {
		die(c.path);
	}
	arm(c.fd);
	if (ll_set(g_dev, c.fd, F_RDLCK)) {
		die("LAYOUT_LEASE_IOC_SET");
	}

	pid = spawn(op, &c, &go, &res);
	if (write(go, "g", 1) != 1) {
		die("go");
	}
	close(go);

	broke = wait_break(c.fd, BREAK_MS);
	if (broke) {
		/* It stays broken until the release */
		done = reap(pid, res, WAIT_MS, &r);
		waited = !done && ll_get(g_dev, c.fd) == F_UNLCK;
	}
	ll_set(g_dev, c.fd, F_UNLCK);
	if (!done) {
		done = reap(pid, res, DONE_MS, &r);
	}
	if (!done) {
		kill(pid, SIGKILL);
		waitpid(pid, NULL, 0);
	}

	snprintf(what, sizeof(what), "%-18s %s%s; op %s (%d ms)", name,
		 broke ? "breaks the lease" : "does not break the lease",
		 broke ? (waited ? " and waits for the release" : " and does NOT wait") : "",
		 !done	 ? "hung"
		 : r.err ? strerror(-r.err)
			 : "ok",
		 r.ms);
	check(broke == expect && (!broke || waited) && done && !r.err, what);

	close(c.fd);
	unlink(c.path);
	unlink(c.other);
}

static void
test_device(void)
{
	struct op_ctx c = {0};
	int fd, wfd, dirfd, shmfd, dev2, err;

	paths(&c, "device");
	make_file(c.path);

	fd = open(c.path, O_RDONLY);
	wfd = open(c.path, O_WRONLY);
	if (fd < 0 || wfd < 0) {
		die(c.path);
	}

	check(ll_get(g_dev, fd) == F_UNLCK, "no lease before the take");
	err = fcntl(fd, F_SETLEASE, F_RDLCK);
	check(err && errno == EAGAIN, "F_SETLEASE refuses a file open for writing");
	check(!ll_set(g_dev, fd, F_RDLCK), "the layout lease is taken on a file open for writing");
	check(ll_get(g_dev, fd) == F_RDLCK, "LAYOUT_LEASE_IOC_GET reports F_RDLCK");
	check(fdinfo_has_lease(fd), "fdinfo lists the lease");
	check(ll_set(g_dev, fd, F_RDLCK) == -EEXIST, "a second take is EEXIST");
	check(!ll_set(g_dev, fd, F_UNLCK), "the release");
	check(ll_get(g_dev, fd) == F_UNLCK, "and F_UNLCK after it");
	check(ll_set(g_dev, fd, F_UNLCK) == -ENOLCK, "a second release is ENOLCK");

	check(!ll_set(g_dev, fd, F_RDLCK) && fcntl(fd, F_SETLEASE, F_UNLCK) &&
		  ll_get(g_dev, fd) == F_RDLCK,
	      "F_SETLEASE(F_UNLCK) leaves the layout lease");
	check(!ll_set(g_dev, fd, F_UNLCK), "the release");
	check(ll_set(g_dev, fd, F_WRLCK) == -EINVAL, "F_WRLCK is EINVAL");
	check(ll_set(g_dev, -1, F_RDLCK) == -EBADF, "a bad descriptor is EBADF");

	dirfd = open(g_dir, O_RDONLY | O_DIRECTORY);
	check(ll_set(g_dev, dirfd, F_RDLCK) == -EINVAL, "a directory is EINVAL");
	close(dirfd);

	shmfd = open("/dev/shm", O_TMPFILE | O_RDWR, 0600);
	if (shmfd >= 0) {
		check(ll_set(g_dev, shmfd, F_RDLCK) == -EOPNOTSUPP,
		      "a file not on XFS is EOPNOTSUPP");
		close(shmfd);
	} else {
		printf("SKIP: no /dev/shm for the file not on XFS\n");
	}

	/* A lease for each open of the device, and the close of one releases its own only */
	dev2 = open(LAYOUT_LEASE_DEV, O_RDWR | O_CLOEXEC);
	if (dev2 < 0) {
		die(LAYOUT_LEASE_DEV);
	}
	check(!ll_set(g_dev, fd, F_RDLCK) && !ll_set(dev2, wfd, F_RDLCK),
	      "two opens of the device hold a lease each on the file");
	check(ll_set(dev2, fd, F_RDLCK) == -EEXIST && ll_get(g_dev, fd) == F_RDLCK,
	      "a lease held through one open of the device is EEXIST through another");
	close(dev2);
	check(ll_get(g_dev, wfd) == F_UNLCK && ll_get(g_dev, fd) == F_RDLCK,
	      "closing the device releases its leases and no others");
	check(!ll_set(g_dev, fd, F_UNLCK), "the other lease is released");

	close(fd);
	close(wfd);

	/* A lease from F_SETLEASE on the same open file is another lease */
	fd = open(c.path, O_RDONLY);
	check(fd >= 0 && !fcntl(fd, F_SETLEASE, F_RDLCK) && !ll_set(g_dev, fd, F_RDLCK) &&
		  !ll_set(g_dev, fd, F_UNLCK) && fcntl(fd, F_GETLEASE) == F_RDLCK,
	      "a layout lease comes and goes next to a lease from F_SETLEASE");
	check(!ll_set(g_dev, fd, F_RDLCK) && !fcntl(fd, F_SETLEASE, F_UNLCK) &&
		  ll_get(g_dev, fd) == F_RDLCK && !ll_set(g_dev, fd, F_UNLCK),
	      "and stays when that lease goes");
	close(fd);
	unlink(c.path);
}

/* What breaks the lease on every kernel: a write, or a reflink where XFS has no other breaks */
static int
op_breaker(struct op_ctx *c)
{
	return g_block_ops ? op_pwrite(c) : op_reflink_from(c);
}

/* The block device under the file system, opened as a holder that goes to the blocks itself */
static int
open_bdev(void)
{
	char path[128], line[128], name[64] = "";
	struct stat st;
	FILE *f;

	if (stat(g_dir, &st)) {
		return -1;
	}
	snprintf(path, sizeof(path), "/sys/dev/block/%u:%u/uevent", major(st.st_dev),
		 minor(st.st_dev));
	f = fopen(path, "r");
	if (!f) {
		return -1;
	}
	while (fgets(line, sizeof(line), f)) {
		sscanf(line, "DEVNAME=%63s", name);
	}
	fclose(f);
	snprintf(path, sizeof(path), "/dev/%s", name);

	return open(path, O_RDWR | O_DIRECT);
}

/* Whether the n bytes at offset of fd, read past the page cache, are all byte */
static bool
all_bytes(int fd, uint64_t offset, size_t n, int byte)
{
	bool same = true;
	uint8_t *buf;

	if (posix_memalign((void **)&buf, BLOCK, n)) {
		return false;
	}
	if (pread(fd, buf, n, offset) != (ssize_t)n) {
		same = false;
	}
	for (size_t i = 0; same && i < n; ++i) {
		same = buf[i] == byte;
	}
	free(buf);

	return same;
}

/* The first extent of ext[0..n) that holds offset, or NULL */
static struct layout_lease_extent *
extent_at(struct layout_lease_extent *ext, int n, uint64_t offset)
{
	for (int i = 0; i < n; ++i) {
		if (ext[i].offset <= offset && offset < ext[i].offset + ext[i].length) {
			return &ext[i];
		}
	}

	return NULL;
}

/*
 * The other two parts of the pNFS model: the map call, which allocates for a write without a
 * break of the lease, and the commit call, which makes blocks the holder wrote on the device the
 * file's data.
 */
static void
test_map_commit(void)
{
	struct layout_lease_extent ext[64], *e;
	uint64_t tail = FILE_SIZE, grown = FILE_SIZE + 16 * BLOCK;
	struct op_ctx c = {0};
	int bdev, fd, rfd, dfd, n, covered = 1;
	struct stat st;
	uint8_t *buf;

	wait_break(-1, 0);
	paths(&c, "map");

	if (!g_block_ops) {
		make_file(c.path);
		fd = open(c.path, O_RDWR);
		check(fd >= 0 && !ll_set(g_dev, fd, F_RDLCK) &&
			  ll_map(g_dev, fd, 0, 0, FILE_SIZE, ext, 64) == -EOPNOTSUPP,
		      "the map is EOPNOTSUPP on a kernel without the block operations");
		ll_set(g_dev, fd, F_UNLCK);
		close(fd);
		unlink(c.path);
		return;
	}

	bdev = open_bdev();
	if (bdev < 0 || posix_memalign((void **)&buf, BLOCK, 16 * BLOCK)) {
		die("the block device under the directory");
	}

	/* 1 MiB of data, then a hole to 3 MiB */
	make_file(c.path);
	if (truncate(c.path, 3 * FILE_SIZE)) {
		die("truncate");
	}
	fd = open(c.path, O_RDWR);
	rfd = open(c.path, O_RDONLY);
	dfd = open(c.path, O_RDONLY | O_DIRECT);
	if (fd < 0 || rfd < 0 || dfd < 0) {
		die(c.path);
	}

	check(ll_map(g_dev, fd, 0, 0, FILE_SIZE, ext, 64) == -ENOLCK,
	      "a map without the lease is ENOLCK");
	arm(fd);
	if (ll_set(g_dev, fd, F_RDLCK) || ll_set(g_dev, rfd, F_RDLCK)) {
		die("LAYOUT_LEASE_IOC_SET");
	}

	n = ll_map(g_dev, fd, 0, 0, 3 * FILE_SIZE, ext, 64);
	for (uint64_t off = 0; off < FILE_SIZE; off += BLOCK) {
		e = extent_at(ext, n, off);
		covered = covered && e && e->type == LAYOUT_LEASE_EXTENT_DATA;
	}
	check(n > 0 && covered, "the map has the written megabyte as data");
	e = extent_at(ext, n, 0);
	check(e && all_bytes(bdev, e->addr - e->offset, BLOCK, 0x5a),
	      "and the device holds the file's data at the address it gives");
	e = extent_at(ext, n, tail);
	check(e && e->type != LAYOUT_LEASE_EXTENT_DATA, "and no data where the file has a hole");

	check(ll_map(g_dev, rfd, LAYOUT_LEASE_MAP_WRITE, tail, 16 * BLOCK, ext, 64) == -EBADF,
	      "a write map through a descriptor open for reading is EBADF");
	n = ll_map(g_dev, fd, LAYOUT_LEASE_MAP_WRITE, tail, 16 * BLOCK, ext, 64);
	e = extent_at(ext, n, tail);
	check(n > 0 && e && e->type == LAYOUT_LEASE_EXTENT_UNWRITTEN &&
		  e->offset + e->length >= tail + 16 * BLOCK,
	      "a write map allocates the blocks of a hole, as unwritten");
	check(!wait_break(fd, 100) && ll_get(g_dev, fd) == F_RDLCK,
	      "and that allocation breaks no lease");

	/* What a holder does: write the blocks on the device, then commit */
	memset(buf, 0xc3, 16 * BLOCK);
	if (!e || pwrite(bdev, buf, 16 * BLOCK, e->addr + (tail - e->offset)) != 16 * BLOCK) {
		die("write to the device");
	}
	check(all_bytes(dfd, tail, 16 * BLOCK, 0),
	      "blocks written on the device read as zeros before the commit");
	check(ll_commit(g_dev, rfd, tail, 16 * BLOCK, 0) == -EBADF,
	      "a commit through a descriptor open for reading is EBADF");
	check(ll_commit(g_dev, fd, tail + 1, BLOCK, 0) == -EINVAL,
	      "a commit of part of a block is EINVAL");
	check(!ll_commit(g_dev, fd, tail, 16 * BLOCK, 0), "the commit");
	check(all_bytes(dfd, tail, 16 * BLOCK, 0xc3),
	      "and they read as the holder's data after it");
	check(!wait_break(fd, 100) && ll_get(g_dev, fd) == F_RDLCK,
	      "the commit breaks no lease either");
	n = ll_map(g_dev, fd, 0, tail, 16 * BLOCK, ext, 64);
	e = extent_at(ext, n, tail);
	check(e && e->type == LAYOUT_LEASE_EXTENT_DATA, "and the map has them as data now");

	ll_set(g_dev, fd, F_UNLCK);
	ll_set(g_dev, rfd, F_UNLCK);
	close(fd);
	close(rfd);
	close(dfd);
	unlink(c.path);

	/* A write past the end of the file, with no write through the kernel */
	make_file(c.path);
	fd = open(c.path, O_RDWR);
	dfd = open(c.path, O_RDONLY | O_DIRECT);
	if (fd < 0 || dfd < 0 || ll_set(g_dev, fd, F_RDLCK)) {
		die(c.path);
	}
	n = ll_map(g_dev, fd, LAYOUT_LEASE_MAP_WRITE, tail, 16 * BLOCK, ext, 64);
	e = extent_at(ext, n, tail);
	if (!e || e->type != LAYOUT_LEASE_EXTENT_UNWRITTEN ||
	    pwrite(bdev, buf, 16 * BLOCK, e->addr + (tail - e->offset)) != 16 * BLOCK) {
		die("write map past the end");
	}
	check(!ll_commit(g_dev, fd, tail, 16 * BLOCK, grown) && !fstat(fd, &st) &&
		  (uint64_t)st.st_size == grown && all_bytes(dfd, tail, 16 * BLOCK, 0xc3),
	      "a write map, a write on the device and a commit make the file longer");
	ll_set(g_dev, fd, F_UNLCK);
	check(ll_commit(g_dev, fd, tail, BLOCK, 0) == -ENOLCK,
	      "a commit without the lease is ENOLCK");
	close(fd);
	close(dfd);

	/* XFS hands out no map of a file that shares blocks */
	if (do_clone(c.path, c.other)) {
		die("FICLONE");
	}
	fd = open(c.path, O_RDONLY);
	check(fd >= 0 && !ll_set(g_dev, fd, F_RDLCK) &&
		  ll_map(g_dev, fd, 0, 0, FILE_SIZE, ext, 64) == -ENXIO,
	      "the map of a reflinked file is ENXIO");
	ll_set(g_dev, fd, F_UNLCK);
	close(fd);

	close(bdev);
	free(buf);
	unlink(c.path);
	unlink(c.other);
}

/* The module keeps the leased file open, so closing the descriptor releases nothing */
static void
test_close_keeps_lease(void)
{
	struct op_result r = {0};
	struct op_ctx c = {0};
	int go, res, fd, waited;
	pid_t pid;

	wait_break(-1, 0);
	paths(&c, "close");
	make_file(c.path);
	fd = open(c.path, O_RDONLY);
	if (fd < 0 || ll_set(g_dev, fd, F_RDLCK)) {
		die(c.path);
	}
	close(fd);

	pid = spawn(op_breaker, &c, &go, &res);
	if (write(go, "g", 1) != 1) {
		die("go");
	}
	close(go);
	waited = !reap(pid, res, WAIT_MS, &r);
	check(waited, "a breaker waits on a lease whose descriptor was closed");

	/* The one way left to release it */
	close(g_dev);
	g_dev = open(LAYOUT_LEASE_DEV, O_RDWR | O_CLOEXEC);
	if (g_dev < 0) {
		die(LAYOUT_LEASE_DEV);
	}
	check((!waited || reap(pid, res, DONE_MS, &r)) && !r.err,
	      "closing the device releases it and the breaker goes on");
	unlink(c.path);
	unlink(c.other);
}

/* A holder that does not release is passed lease-break-time after the break */
static void
test_timeout(void)
{
	struct layout_lease_extent ext;
	struct op_result r = {0};
	struct op_ctx c = {0};
	int go, res, secs = 0, done;
	char what[128];
	pid_t pid;
	FILE *f;

	f = fopen("/proc/sys/fs/lease-break-time", "r");
	if (!f || fscanf(f, "%d", &secs) != 1 || secs < 1 || secs > 5) {
		printf("SKIP: timeout case, lease-break-time is %d s\n", secs);
		if (f) {
			fclose(f);
		}
		return;
	}
	fclose(f);

	wait_break(-1, 0);
	paths(&c, "timeout");
	make_file(c.path);
	c.fd = open(c.path, O_RDONLY);
	if (c.fd < 0) {
		die(c.path);
	}
	arm(c.fd);
	if (ll_set(g_dev, c.fd, F_RDLCK)) {
		die("LAYOUT_LEASE_IOC_SET");
	}

	pid = spawn(op_breaker, &c, &go, &res);
	if (write(go, "g", 1) != 1) {
		die("go");
	}
	close(go);

	check(wait_break(c.fd, BREAK_MS), "the break arrives");
	if (g_block_ops) {
		check(ll_map(g_dev, c.fd, 0, 0, FILE_SIZE, &ext, 1) == -EAGAIN,
		      "a map is EAGAIN while the lease is being broken");
	}
	done = reap(pid, res, secs * 1000 + DONE_MS, &r);
	snprintf(what, sizeof(what), "the breaker goes on after %d ms, lease-break-time is %d s",
		 r.ms, secs);
	check(done && !r.err && r.ms >= secs * 1000 - 200, what);
	check(ll_get(g_dev, c.fd) == F_UNLCK, "the lease is gone then");
	if (g_block_ops) {
		check(ll_map(g_dev, c.fd, 0, 0, FILE_SIZE, &ext, 1) == -ESTALE,
		      "and a map is ESTALE");
	}
	check(!ll_set(g_dev, c.fd, F_UNLCK), "and the release still succeeds");

	close(c.fd);
	unlink(c.path);
	unlink(c.other);
}

int
main(int argc, char **argv)
{
	bool w;
	sigset_t set;

	if (argc < 2 || argc > 3 || (argc == 3 && strcmp(argv[2], "reflink-only"))) {
		fprintf(stderr, "usage: %s <directory on XFS> [reflink-only]\n", argv[0]);
		return 2;
	}
	g_dir = argv[1];
	g_block_ops = argc == 2;
	w = g_block_ops;
	g_sig = SIGRTMIN + 3;

	sigemptyset(&set);
	sigaddset(&set, g_sig);
	sigaddset(&set, SIGIO);
	sigprocmask(SIG_BLOCK, &set, NULL);

	g_dev = open(LAYOUT_LEASE_DEV, O_RDWR | O_CLOEXEC);
	if (g_dev < 0) {
		die(LAYOUT_LEASE_DEV);
	}

	test_device();

	breaks("open(O_WRONLY)", op_open_wronly, false, false, O_RDONLY);
	breaks("pread", op_pread, false, false, O_RDONLY);
	breaks("fsync", op_fsync, false, false, O_RDONLY);
	breaks("FIEMAP", op_fiemap, false, false, O_RDONLY);
	breaks("chmod", op_chmod, false, false, O_RDONLY);
	breaks("rename", op_rename, false, false, O_RDONLY);
	breaks("unlink", op_unlink, false, false, O_RDONLY);
	breaks("mmap write", op_mmap_write, false, false, O_RDONLY);

	breaks("pwrite", op_pwrite, w, false, O_RDONLY);
	breaks("pwrite O_DIRECT", op_pwrite_direct, w, false, O_RDONLY);
	breaks("pwrite past EOF", op_pwrite_append, w, false, O_RDONLY);
	breaks("pwrite, own fd", op_pwrite_own, w, false, O_RDWR);
	breaks("open(O_TRUNC)", op_open_trunc, w, false, O_RDONLY);
	breaks("truncate, shrink", op_truncate_shrink, w, false, O_RDONLY);
	breaks("truncate, grow", op_truncate_grow, w, false, O_RDONLY);
	breaks("fallocate", op_fallocate_prealloc, w, false, O_RDONLY);
	breaks("fallocate, punch", op_fallocate_punch, w, false, O_RDONLY);
	breaks("reflink from it", op_reflink_from, true, false, O_RDONLY);
	breaks("reflink into it", op_reflink_into, true, true, O_RDONLY);

	test_map_commit();
	test_close_keeps_lease();
	test_timeout();

	close(g_dev);

	printf("%d checks, %d failed\n", g_checks, g_fails);

	return g_fails ? 1 : 0;
}
