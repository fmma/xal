/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
#ifndef _UAPI_LINUX_LAYOUT_LEASE_H
#define _UAPI_LINUX_LAYOUT_LEASE_H

#include <linux/ioctl.h>
#include <linux/types.h>

#define LAYOUT_LEASE_DEV "/dev/layout_lease"

/**
 * struct layout_lease_arg - argument of LAYOUT_LEASE_IOC_SET and LAYOUT_LEASE_IOC_GET
 * @fd:   descriptor of a regular file on XFS
 * @type: for SET, F_RDLCK to take a layout lease on the open file of fd and F_UNLCK to release
 *        it; from GET, F_RDLCK while the lease holds and F_UNLCK from its break on
 */
struct layout_lease_arg {
	__s32 fd;
	__s32 type;
};

/*
 * Stands in for fcntl(fd, F_SETLEASE, F_LAYOUT). The lease is reported as one from F_SETLEASE is:
 * a break signals the owner of fd (F_SETOWN, F_SETSIG) with si_code POLL_MSG, and the fdinfo of
 * the taking process lists the lease. F_GETLEASE does not answer for it on every kernel, and
 * F_SETLEASE does not release it; a lease from F_SETLEASE on the same open file is another lease.
 *
 * The module keeps the leased file open until F_UNLCK here or the close of the device, so closing
 * fd releases nothing.
 *
 * Fails with EEXIST when the process holds the lease of the open file already, ENOLCK when F_UNLCK
 * finds none taken here, EOPNOTSUPP when the file is not on XFS or the kernel was built without
 * CONFIG_EXPORTFS_BLOCK_OPS (XFS then breaks no layout lease but on a reflink; the module
 * parameter force=1 hands leases out anyway), and as F_SETLEASE does otherwise.
 */
#define LAYOUT_LEASE_IOC_SET _IOW('L', 0x80, struct layout_lease_arg)

/* Stands in for F_GETLEASE: the state of the lease taken here on the open file of fd */
#define LAYOUT_LEASE_IOC_GET _IOWR('L', 0x81, struct layout_lease_arg)

#define LAYOUT_LEASE_EXTENT_HOLE 0	/* no blocks; @addr is not valid */
#define LAYOUT_LEASE_EXTENT_DATA 1	/* blocks that hold the file's data */
#define LAYOUT_LEASE_EXTENT_UNWRITTEN 2 /* blocks of the file that read as zeros until a commit */

/**
 * struct layout_lease_extent - one extent of a map
 * @offset: where it starts in the file, in bytes
 * @length: in bytes
 * @addr:   where it starts on the device, in bytes
 * @type:   LAYOUT_LEASE_EXTENT_*
 */
struct layout_lease_extent {
	__u64 offset;
	__u64 length;
	__u64 addr;
	__u32 type;
	__u32 reserved;
};

#define LAYOUT_LEASE_MAP_WRITE 1 /* allocate the blocks the range lacks, as unwritten */

/**
 * struct layout_lease_map - argument of LAYOUT_LEASE_IOC_MAP
 * @fd:      descriptor whose open file holds a lease taken here
 * @flags:   LAYOUT_LEASE_MAP_WRITE or 0
 * @offset:  start of the range, in bytes
 * @length:  of the range, in bytes
 * @count:   in, the extents @extents has room for; out, the extents written there
 * @extents: pointer to an array of struct layout_lease_extent
 */
struct layout_lease_map {
	__s32 fd;
	__u32 flags;
	__u64 offset;
	__u64 length;
	__u32 count;
	__u32 reserved;
	__u64 extents;
};

/*
 * The map call of a pNFS block server (xfs_fs_map_blocks() on XFS), under the lease. It returns
 * the extents of the range in order, starting with the one that holds @offset, until the range or
 * the array ends; an extent may start before the range and end after it. Before it reads the map
 * the file system locks other I/O out and writes cached data to the device, and the module waits
 * for direct I/O in flight. With LAYOUT_LEASE_MAP_WRITE, on a descriptor open for writing, it
 * also allocates the blocks the range lacks. The lease stays: this allocation breaks none.
 *
 * Fails with ENOLCK without a lease taken here, EAGAIN while that lease is being broken, ESTALE
 * once the kernel has timed it out, and ENXIO for a file with shared blocks or on a realtime
 * device, which XFS refuses.
 */
#define LAYOUT_LEASE_IOC_MAP _IOWR('L', 0x82, struct layout_lease_map)

/**
 * struct layout_lease_commit - argument of LAYOUT_LEASE_IOC_COMMIT
 * @fd:     descriptor open for writing whose open file holds a lease taken here
 * @offset: start of the range the caller wrote on the device, in bytes
 * @length: of that range, in bytes
 * @size:   the size of the file if the write made it longer, else 0
 */
struct layout_lease_commit {
	__s32 fd;
	__u32 reserved;
	__u64 offset;
	__u64 length;
	__u64 size;
};

/*
 * The commit call of a pNFS block server (xfs_fs_commit_blocks() on XFS): turns the unwritten
 * blocks of the range to written, makes the file @size long if that is longer, and sets its time
 * stamps. The range is whole file system blocks, and the caller has written every one of them on
 * the device: the file system takes its word for it. Works while the lease is being broken too,
 * so that a holder commits what it wrote before it gives the lease up.
 */
#define LAYOUT_LEASE_IOC_COMMIT _IOW('L', 0x83, struct layout_lease_commit)

#endif /* _UAPI_LINUX_LAYOUT_LEASE_H */
