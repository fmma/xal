# layout_lease

A kernel module that gives user space the three calls a pNFS block server has: the layout lease,
the map and the commit. It is a prototype, so that the model can be tried on a stock kernel.

A pNFS block server hands a client the extent map of a file, and the client reads and writes the
blocks on the device itself. The server does three things for that, all in the kernel:

1. It takes a layout lease (`FL_LAYOUT`) on the file. XFS breaks the lease, and waits for the
   server to give it up, before it changes where the file's data is.
2. It asks XFS for the map (`xfs_fs_map_blocks()`). XFS locks other I/O out and writes cached data
   to the device first. For a write it also allocates the blocks the range lacks, as unwritten.
3. After a write by the client it commits (`xfs_fs_commit_blocks()`). XFS turns the unwritten
   blocks to written, and sets the size and the time stamps of the file.

Only kernel code can take the lease, and nfsd is the one taker. XFS publishes the other two calls
in its export operations, which is how nfsd, a module itself, reaches them. This module takes the
lease the way nfsd does and calls the same two functions. xal does the server's part for a caller
that goes to the device, so `xal_opts.lease_layout` works through this module:
`xal_extents_map_write()` is the map for a write and `xal_extents_commit()` the commit.

## Interface

The module makes `/dev/layout_lease`, root only, with four ioctls. `module/layout_lease.h` declares
them.

`LAYOUT_LEASE_IOC_SET` with `F_RDLCK` takes a layout lease on the open file of a descriptor, and
with `F_UNLCK` releases it. `LAYOUT_LEASE_IOC_GET` returns `F_RDLCK` while the lease holds and
`F_UNLCK` from its break on.

`LAYOUT_LEASE_IOC_MAP` returns the extents of a range of the file, under the lease. Before XFS
reads the map the module also waits for direct I/O in flight, which nfsd does not. With
`LAYOUT_LEASE_MAP_WRITE` the call allocates what the range lacks, and that allocation breaks no
lease, where an `fallocate()` would. `LAYOUT_LEASE_IOC_COMMIT` makes blocks the caller wrote on the
device the file's data, and can make the file longer.

The lease is made to behave as one from `F_SETLEASE` does. A break sends a signal to the owner of
the descriptor (`F_SETOWN`, `F_SETSIG`) with `si_code` `POLL_MSG` and the descriptor in `si_fd`.
The breaker then waits until the lease is released, or for `/proc/sys/fs/lease-break-time` seconds,
after which the kernel removes the lease. The `fdinfo` of the taking process lists the lease. The
caller has to own the file or hold `CAP_LEASE`.

It differs in three ways. The lease is a read lease, whatever the descriptor is open for.
`F_SETLEASE` and `F_GETLEASE` do not act on it. And the module keeps the leased file open until
the release through the device or the close of the device, so closing the leased descriptor
releases nothing. That last one is what lets the module unload safely: a lease points at the
module's callbacks, the kernel tells nobody when it frees a lease, and so the module must know
that none of its leases is left when the last open of the device is gone.

## What breaks the lease

Observed with `test/layout_lease_test` on Ubuntu's 6.8.0-117 kernel. The test holds a lease on a
file while another process works on that file. "Breaks" means that the holder got the signal and
the other process waited until the release.

| Operation by another process                                  | Breaks |
| ------------------------------------------------------------- | ------ |
| `pwrite`: buffered, `O_DIRECT`, past the end of the file      | Yes    |
| `pwrite` through the leased descriptor itself                 | Yes    |
| `open(O_TRUNC)`, `truncate` to a smaller or a larger size     | Yes    |
| `fallocate`: preallocation, hole punch                        | Yes    |
| Reflink from the file, reflink into the file                  | Yes    |
| `open(O_WRONLY)`, `pread`, `fsync`, FIEMAP                    | No     |
| `chmod`, `rename`, `unlink`                                   | No     |
| A write through a shared mapping                              | No     |

That kernel is built with `CONFIG_EXPORTFS_BLOCK_OPS`, which compiles the breaks of XFS's write,
truncate and fallocate paths in. On a kernel without the option only the two reflinks break the
lease (observed on the 6.6, 6.12, 6.18 and 7.3 kernels of nixpkgs), and a lease then protects
nothing. The module refuses to hand out a lease (`EOPNOTSUPP`) on such a kernel, unless loaded with
`force=1`, which is for tests.

## Map and commit

Observed with the same test on that kernel:

- A write map of a hole, and of a range past the end of the file, returns unwritten blocks, and
  the lease is not broken.
- Blocks written on the device read as zeros through the kernel until the commit, and as the
  written data after it.
- A write map, a write on the device and a commit with a size make a file longer, with no write
  through the kernel.
- The map of a file with shared blocks fails with `ENXIO`. XFS refuses it, as it refuses a file on
  a realtime device.
- A map fails with `EAGAIN` while the lease is being broken and with `ESTALE` once the kernel has
  timed the lease out.

The commit takes the caller's word that it wrote the blocks, as nfsd takes a client's. It works on
whole file system blocks.

## Limits

A lease says that the blocks of the file do not move without notice. A map read under it is
current until the lease breaks, within these limits. It is not a lock.

- A write through a shared mapping breaks nothing, as the table shows. It can add blocks that the
  map lacks.
- The holder's own write through the kernel breaks its lease. A holder that writes while it relies
  on the lease waits for itself, until lease-break-time.
- `xfs_fsr` breaks a layout lease from Linux 7.4 on only. Read from the kernel source, not run.
- The wait for I/O in flight is not tested. The test has no write in flight when it maps.

## Build and load

```sh
make -C module
insmod module/layout_lease.ko
```

The module builds against Linux 6.6 and later.

## Test

```sh
gcc -O2 -Wall -Imodule -o test/layout_lease_test test/layout_lease_test.c
echo 2 > /proc/sys/fs/lease-break-time    # so that the timeout case runs
test/layout_lease_test <directory on XFS>
```

`test/vm_ubuntu.sh` builds the module for a kernel that Ubuntu ships and runs the test on it in
QEMU, inside a container. `test/vm.nix` does the same in a NixOS test VM for a kernel of nixpkgs,
where the test expects a reflink alone to break the lease.
