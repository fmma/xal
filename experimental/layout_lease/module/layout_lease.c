// SPDX-License-Identifier: GPL-2.0
/*
 * layout_lease - the layout lease, the map and the commit of a pNFS block server, for user space
 *
 * Only kernel code can take a layout lease (FL_LAYOUT) or call the map and commit functions of a
 * file system, and nfsd is the one that does. This module does the three for the caller of an
 * ioctl, the way nfsd does them for a pNFS client. See layout_lease.h.
 */
#include <linux/exportfs.h>
#include <linux/fcntl.h>
#include <linux/file.h>
#include <linux/filelock.h>
#include <linux/fs.h>
#include <linux/hashtable.h>
#include <linux/iomap.h>
#include <linux/magic.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/pid.h>
#include <linux/sched.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/version.h>
#if LINUX_VERSION_CODE >= KERNEL_VERSION(7, 2, 0)
#include <linux/exportfs_block.h>
#endif

#include "layout_lease.h"

/* Until 6.9 a lease is a struct file_lock, and its fields are not in fl->c */
#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 9, 0)
#define file_lease file_lock
#define lease_manager_operations lock_manager_operations
#define locks_alloc_lease locks_alloc_lock
#define locks_init_lease locks_init_lock
#define locks_free_lease locks_free_lock
#define ll_file(fl) ((fl)->fl_file)
#define ll_flags(fl) ((fl)->fl_flags)
#define ll_list fl_list
#else
#define ll_file(fl) ((fl)->c.flc_file)
#define ll_flags(fl) ((fl)->c.flc_flags)
#define ll_list c.flc_list
#endif

/* The map and commit calls of the file system, which nfsd reaches the same way */
#if LINUX_VERSION_CODE < KERNEL_VERSION(7, 2, 0)
#define ll_bops(sb) ((sb)->s_export_op)
#else
#define ll_bops(sb) ((sb)->s_export_op ? (sb)->s_export_op->block_ops : NULL)
#endif

#define LL_HASH_BITS 10

enum ll_state {
	LL_NONE,
	LL_BREAKING,
	LL_HELD,
};

/* Without the option XFS compiles its breaks out, and only a reflink breaks a layout lease */
static bool ll_force;
module_param_named(force, ll_force, bool, 0444);
MODULE_PARM_DESC(force, "Hand out leases on a kernel without CONFIG_EXPORTFS_BLOCK_OPS");

/* A lease taken through one open of the device, which keeps the leased file open */
struct ll_held {
	struct hlist_node node;
	struct file *file;
	void *owner;
};

struct ll_ctx {
	struct mutex lock;
	DECLARE_HASHTABLE(held, LL_HASH_BITS);
};

static bool
ll_lm_break(struct file_lease *fl)
{
	kill_fasync(&fl->fl_fasync, SIGIO, POLL_MSG);

	return false;
}

/* As F_SETLEASE does: the taker becomes the owner of a file that has none */
static void
ll_lm_setup(struct file_lease *fl, void **priv)
{
	__f_setown(ll_file(fl), task_pid(current), PIDTYPE_TGID, 0);
}

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 19, 0)
static int
ll_lm_open_conflict(struct file *file, int arg)
{
	return 0;
}
#endif

static const struct lease_manager_operations ll_lm_ops = {
    .lm_break = ll_lm_break,
    .lm_change = lease_modify,
    .lm_setup = ll_lm_setup,
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 19, 0)
    .lm_open_conflict = ll_lm_open_conflict,
#endif
};

/*
 * The owner is the taker's files_struct: fdinfo lists a lease so owned, and no lease from
 * F_SETLEASE, which the open file owns, is taken for this one when it is set or released.
 */
static void
ll_fill(struct file_lease *fl, struct file *file, void *owner)
{
	locks_init_lease(fl);
	fl->fl_lmops = &ll_lm_ops;
#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 9, 0)
	fl->fl_flags = FL_LAYOUT;
	fl->fl_type = F_RDLCK;
	fl->fl_end = OFFSET_MAX;
	fl->fl_owner = owner;
	fl->fl_pid = current->tgid;
	fl->fl_file = file;
#else
	fl->c.flc_flags = FL_LAYOUT;
	fl->c.flc_type = F_RDLCK;
	fl->c.flc_owner = owner;
	fl->c.flc_pid = current->tgid;
	fl->c.flc_file = file;
#endif
}

/* The state of the lease of this module on the open file */
static enum ll_state
ll_state(struct file *file)
{
	struct file_lock_context *flctx = locks_inode_context(file_inode(file));
	enum ll_state state = LL_NONE;
	struct file_lease *fl;

	if (!flctx) {
		return state;
	}

	spin_lock(&flctx->flc_lock);
	list_for_each_entry(fl, &flctx->flc_lease, ll_list) {
		if (ll_file(fl) == file && fl->fl_lmops == &ll_lm_ops) {
			state = ll_flags(fl) & FL_UNLOCK_PENDING ? LL_BREAKING : LL_HELD;
			break;
		}
	}
	spin_unlock(&flctx->flc_lock);

	return state;
}

/* Called with ctx->lock held */
static struct ll_held *
ll_find(struct ll_ctx *ctx, struct file *file)
{
	struct ll_held *held;

	hash_for_each_possible(ctx->held, held, node, (unsigned long)file) {
		if (held->file == file) {
			return held;
		}
	}

	return NULL;
}

/* Called with ctx->lock held */
static int
ll_take(struct ll_ctx *ctx, int fd, struct file *file)
{
	struct inode *inode = file_inode(file);
	struct file_lease *fl;
	struct ll_held *held;
	int err;

	if (!S_ISREG(inode->i_mode)) {
		return -EINVAL;
	}
	/* Only XFS breaks a layout lease; elsewhere it would promise nothing */
	if (inode->i_sb->s_magic != XFS_SUPER_MAGIC) {
		return -EOPNOTSUPP;
	}
	if (!IS_ENABLED(CONFIG_EXPORTFS_BLOCK_OPS) && !ll_force) {
		return -EOPNOTSUPP;
	}
	if (ll_find(ctx, file)) {
		return -EEXIST;
	}

	held = kzalloc(sizeof(*held), GFP_KERNEL);
	if (!held) {
		return -ENOMEM;
	}
	fl = locks_alloc_lease();
	if (!fl) {
		err = -ENOMEM;
		goto free_held;
	}
	held->owner = current->files;
	ll_fill(fl, file, held->owner);

	/* Before the lease is in the list, where a break finds it */
	err = fasync_helper(fd, file, 1, &fl->fl_fasync);
	if (err < 0) {
		goto free_lease;
	}

	err = vfs_setlease(file, F_RDLCK, &fl, NULL);
	/* Left with fl: another open of the device, by this process, holds the lease already */
	if (!err && fl) {
		err = -EEXIST;
	}
	if (err) {
		goto remove_fasync;
	}

	held->file = get_file(file);
	hash_add(ctx->held, &held->node, (unsigned long)file);

	return 0;

remove_fasync:
	fasync_helper(fd, file, 0, &fl->fl_fasync);
free_lease:
	locks_free_lease(fl);
free_held:
	kfree(held);

	return err;
}

/* Called with ctx->lock held */
static void
ll_drop(struct ll_held *held)
{
	void *owner = held->owner;
	int err;

#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 9, 0)
	err = vfs_setlease(held->file, F_UNLCK, NULL, &owner);
#else
	err = kernel_setlease(held->file, F_UNLCK, NULL, &owner);
#endif
	/* -EAGAIN: none found, as lease-break-time after a break */
	if (err && err != -EAGAIN) {
		/* A lease that stays points at ll_lm_ops, so the module must stay too */
		pr_warn("layout_lease: release failed; err(%d), module stays loaded\n", err);
		__module_get(THIS_MODULE);
	}

	hash_del(&held->node);
	fput(held->file);
	kfree(held);
}

static long
ll_ioctl_lease(struct ll_ctx *ctx, unsigned int cmd, void __user *uarg)
{
	struct layout_lease_arg a;
	struct ll_held *held;
	struct file *file;
	int err = 0;

	if (copy_from_user(&a, uarg, sizeof(a))) {
		return -EFAULT;
	}
	if (cmd == LAYOUT_LEASE_IOC_SET && a.type != F_RDLCK && a.type != F_UNLCK) {
		return -EINVAL;
	}

	file = fget(a.fd);
	if (!file) {
		return -EBADF;
	}

	mutex_lock(&ctx->lock);
	held = ll_find(ctx, file);
	if (cmd == LAYOUT_LEASE_IOC_GET) {
		a.type = held && ll_state(file) == LL_HELD ? F_RDLCK : F_UNLCK;
	} else if (a.type == F_RDLCK) {
		err = ll_take(ctx, a.fd, file);
	} else if (held) {
		ll_drop(held);
	} else {
		err = -ENOLCK;
	}
	mutex_unlock(&ctx->lock);

	fput(file);

	if (!err && cmd == LAYOUT_LEASE_IOC_GET) {
		err = copy_to_user(uarg, &a, sizeof(a)) ? -EFAULT : 0;
	}

	return err;
}

/* Without the option a file system has no map and no commit call, and from 7.2 no place for one */
#if !IS_ENABLED(CONFIG_EXPORTFS_BLOCK_OPS)

static long
ll_ioctl_map(struct ll_ctx *ctx, void __user *uarg)
{
	return -EOPNOTSUPP;
}

static long
ll_ioctl_commit(struct ll_ctx *ctx, void __user *uarg)
{
	return -EOPNOTSUPP;
}

#else

/* The state of the lease taken on the open file through this open of the device */
static enum ll_state
ll_held_state(struct ll_ctx *ctx, struct file *file, bool *taken)
{
	enum ll_state state;

	mutex_lock(&ctx->lock);
	*taken = ll_find(ctx, file);
	state = *taken ? ll_state(file) : LL_NONE;
	mutex_unlock(&ctx->lock);

	return state;
}

static long
ll_ioctl_map(struct ll_ctx *ctx, void __user *uarg)
{
	struct layout_lease_extent __user *uext;
	struct layout_lease_extent ext = {0};
	struct layout_lease_map m;
	struct iomap iomap;
	struct inode *inode;
	struct file *file;
	u64 pos, end;
	u32 n = 0;
	bool write, taken;
	u32 gen;
	int err;

	if (copy_from_user(&m, uarg, sizeof(m))) {
		return -EFAULT;
	}
	if ((m.flags & ~LAYOUT_LEASE_MAP_WRITE) || !m.count || !m.length ||
	    m.offset + m.length < m.offset) {
		return -EINVAL;
	}
	write = m.flags & LAYOUT_LEASE_MAP_WRITE;
	uext = u64_to_user_ptr(m.extents);

	file = fget(m.fd);
	if (!file) {
		return -EBADF;
	}
	inode = file_inode(file);

	/* A map is good for as long as the lease taken before it holds */
	switch (ll_held_state(ctx, file, &taken)) {
	case LL_HELD:
		err = 0;
		break;
	case LL_BREAKING:
		err = -EAGAIN;
		break;
	default:
		err = taken ? -ESTALE : -ENOLCK;
		break;
	}
	if (!err && write && !(file->f_mode & FMODE_WRITE)) {
		err = -EBADF;
	}
	if (!err && (!ll_bops(inode->i_sb) || !ll_bops(inode->i_sb)->map_blocks)) {
		err = -EOPNOTSUPP;
	}
	if (err) {
		goto out;
	}

	/*
	 * A write that passed its break before the lease was taken may still be in flight. The map
	 * call waits for what holds the I/O lock; direct I/O already submitted holds none.
	 */
	inode_lock(inode);
	inode_dio_wait(inode);
	inode_unlock(inode);

	if (write) {
		file_start_write(file);
	}
	pos = m.offset;
	end = m.offset + m.length;
	while (pos < end && n < m.count) {
		memset(&iomap, 0, sizeof(iomap));
		err = ll_bops(inode->i_sb)->map_blocks(inode, pos, end - pos, &iomap, write, &gen);
		if (err) {
			break;
		}
		if (iomap.offset + iomap.length <= pos) {
			err = -EIO;
			break;
		}

		ext.offset = iomap.offset;
		ext.length = iomap.length;
		ext.addr = iomap.addr;
		if (iomap.type == IOMAP_HOLE) {
			ext.type = LAYOUT_LEASE_EXTENT_HOLE;
			ext.addr = 0;
		} else if (iomap.type == IOMAP_MAPPED) {
			ext.type = LAYOUT_LEASE_EXTENT_DATA;
		} else if (iomap.type == IOMAP_UNWRITTEN) {
			ext.type = LAYOUT_LEASE_EXTENT_UNWRITTEN;
		} else {
			err = -EIO;
			break;
		}
		if (copy_to_user(&uext[n], &ext, sizeof(ext))) {
			err = -EFAULT;
			break;
		}
		n++;
		pos = iomap.offset + iomap.length;
	}
	if (write) {
		file_end_write(file);
	}

	if (!err) {
		m.count = n;
		err = copy_to_user(uarg, &m, sizeof(m)) ? -EFAULT : 0;
	}
out:
	fput(file);

	return err;
}

static long
ll_ioctl_commit(struct ll_ctx *ctx, void __user *uarg)
{
	struct layout_lease_commit c;
	struct iomap iomap = {0};
	struct inode *inode;
	struct file *file;
	bool taken;
	int err = 0;
#if LINUX_VERSION_CODE < KERNEL_VERSION(7, 2, 0)
	struct iattr iattr = {0};
#endif

	if (copy_from_user(&c, uarg, sizeof(c))) {
		return -EFAULT;
	}
	if (!c.length || c.offset + c.length < c.offset) {
		return -EINVAL;
	}

	file = fget(c.fd);
	if (!file) {
		return -EBADF;
	}
	inode = file_inode(file);

	/* The file system turns whole blocks to written, so the caller has to have written them */
	if ((c.offset | c.length) & (i_blocksize(inode) - 1)) {
		err = -EINVAL;
	} else if (!(file->f_mode & FMODE_WRITE)) {
		err = -EBADF;
	} else if (ll_held_state(ctx, file, &taken) == LL_NONE) {
		/* A lease the kernel timed out no longer keeps the blocks with the file */
		err = taken ? -ESTALE : -ENOLCK;
	} else if (!ll_bops(inode->i_sb) || !ll_bops(inode->i_sb)->commit_blocks) {
		err = -EOPNOTSUPP;
	}
	if (err) {
		goto out;
	}

	iomap.offset = c.offset;
	iomap.length = c.length;

	file_start_write(file);
#if LINUX_VERSION_CODE < KERNEL_VERSION(7, 2, 0)
	iattr.ia_valid = ATTR_ATIME | ATTR_CTIME | ATTR_MTIME;
	iattr.ia_atime = current_time(inode);
	iattr.ia_ctime = iattr.ia_atime;
	iattr.ia_mtime = iattr.ia_atime;
	if (c.size) {
		iattr.ia_valid |= ATTR_SIZE;
		iattr.ia_size = c.size;
	}
	err = ll_bops(inode->i_sb)->commit_blocks(inode, &iomap, 1, &iattr);
#else
	err = ll_bops(inode->i_sb)->commit_blocks(inode, &iomap, 1, c.size);
#endif
	file_end_write(file);
out:
	fput(file);

	return err;
}

#endif /* CONFIG_EXPORTFS_BLOCK_OPS */

static long
ll_ioctl(struct file *filp, unsigned int cmd, unsigned long arg)
{
	void __user *uarg = (void __user *)arg;

	switch (cmd) {
	case LAYOUT_LEASE_IOC_SET:
	case LAYOUT_LEASE_IOC_GET:
		return ll_ioctl_lease(filp->private_data, cmd, uarg);
	case LAYOUT_LEASE_IOC_MAP:
		return ll_ioctl_map(filp->private_data, uarg);
	case LAYOUT_LEASE_IOC_COMMIT:
		return ll_ioctl_commit(filp->private_data, uarg);
	default:
		return -ENOTTY;
	}
}

static int
ll_open(struct inode *inode, struct file *filp)
{
	struct ll_ctx *ctx;

	ctx = kvzalloc(sizeof(*ctx), GFP_KERNEL);
	if (!ctx) {
		return -ENOMEM;
	}
	mutex_init(&ctx->lock);
	hash_init(ctx->held);
	filp->private_data = ctx;

	return 0;
}

static int
ll_release(struct inode *inode, struct file *filp)
{
	struct ll_ctx *ctx = filp->private_data;
	struct hlist_node *tmp;
	struct ll_held *held;
	int bkt;

	mutex_lock(&ctx->lock);
	hash_for_each_safe(ctx->held, bkt, tmp, held, node) {
		ll_drop(held);
	}
	mutex_unlock(&ctx->lock);

	mutex_destroy(&ctx->lock);
	kvfree(ctx);

	return 0;
}

static const struct file_operations ll_fops = {
    .owner = THIS_MODULE,
    .open = ll_open,
    .release = ll_release,
    .unlocked_ioctl = ll_ioctl,
    .compat_ioctl = compat_ptr_ioctl,
    .llseek = noop_llseek,
};

static struct miscdevice ll_misc = {
    .minor = MISC_DYNAMIC_MINOR,
    .name = "layout_lease",
    .fops = &ll_fops,
    .mode = 0600,
};

static int __init
ll_init(void)
{
	if (!IS_ENABLED(CONFIG_EXPORTFS_BLOCK_OPS)) {
		pr_warn("layout_lease: no CONFIG_EXPORTFS_BLOCK_OPS; XFS breaks a lease on reflink "
			"only, so none is handed out%s\n",
			ll_force ? ", but for force=1" : "");
	}

	return misc_register(&ll_misc);
}

static void __exit
ll_exit(void)
{
	misc_deregister(&ll_misc);
}

module_init(ll_init);
module_exit(ll_exit);

MODULE_DESCRIPTION("Layout lease, map and commit of a pNFS block server, for user space");
MODULE_LICENSE("GPL");
