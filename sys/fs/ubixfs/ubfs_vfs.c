/*-
 * Copyright (c) 2002-2026 The UbixOS Project.
 *
 * UbixFS kernel VFS driver (pooled copy-on-write / lite-ZFS) — step K2: a
 * read-only, file-backed (loopback) mount.  The portable core (lib/ubixfs_core)
 * does all pool/dataset/file work; this file is the thin VFS glue:
 *
 *   - a ubfs_vdev_io_t adapter that reads 4 KB pool blocks from a backing image
 *     file (an ordinary file on an already-mounted FS) via the kernel file API
 *     (fopen/fread), so no block-device or partition plumbing is needed yet;
 *   - vfsInitFS = open backing -> pool_open -> dsl_open -> lookup("root") ->
 *     open_dataset -> fs_init, with the handle stashed in mp->fsInfo;
 *   - vfsOpenFile/Read + vfsOpenDir/ReadDir/CloseDir mapped onto the core's
 *     ubfs_fs_lookup / ubfs_fs_read / ubfs_fs_getattr / ubfs_fs_readdir.
 *
 * Write (vfsWrite/MakeDir/RemDir/Sync) is K3.  See docs/design/ubixfs-pool-plan.md.
 */
#include <sys/types.h>
#include <ubixos/spinlock.h> /* g_ubfs_lock */
#include <ubixos/sched.h>    /* _current (lock owner) */
#include <string.h>
#include <sys/errno.h> /* vfsRename's -errno */
#include <lib/kprintf.h>
#include <lib/kmalloc.h>
#include <sys/bus.h>       /* struct ubx_device (raw block-device vdev) */
#include <ubixos/vitals.h> /* systemVitals->mountPoints (pool enumeration) */
#include <fs/vfs/vfs.h>
#include <fs/vfs/mount.h>
#include <fs/vfs/file.h>
#include <fs/vfs/bcache.h> /* bcache_read/write (raw vdev) */
#include <fs/ubixfs/ubfs_vfs.h>
#include <api/ubfs_pool.h>    /* struct ubix_pool_info (ubpool/ubfs query) */
#include <vmm/vm_filecache.h> /* vm_filecache_invalidate: the mmap cache keys on reusable object ids */

#include <ubfs_fs.h>
#include <ubfs_dsl.h>
#include <ubfs_spa.h> /* ubfs_pool_config / ubfs_pool_free_blocks */

/* The dataset every fresh pool carries (created by the host `ubfs mkpool`). */
#define ROOT_DS "root"

/* Backing-image path for the next mount (set via ubfs_vfs_set_backing). */
static char g_backing[256] = "/pool.img";

/* Vdev backend for the next mount: 0 = loopback file, 1 = raw block device.
 * Consumed + reset by vfsInitFS.  See ubfs_vfs_set_raw(). */
static int g_raw_next;

/* Sectors per 4 KB pool block on a 512-byte-sector device. */
#define UBFS_SECTORS_PER_BLOCK (UBFS_BLOCK_SIZE / 512u)

/* Per-mount state, stored in vfs_mountPoint::fsInfo. */
struct ubfs_mount
{
	fileDescriptor_t *backing; /* open backing image (loopback vdev); NULL if raw */
	struct ubx_device *rawdev; /* block device (raw vdev); NULL if loopback */
	int writable;              /* opened read-write (mount perms 'w') */
	ubfs_vdev_io_t io;
	ubfs_pool_t *pool;
	ubfs_dsl_t dsl;
	ubfs_dmu_os_t os;
	ubfs_dataset_phys_t dp;
	ubfs_fs_t fs;
	uint64_t ds_obj;
	void *vmp; /* our struct vfs_mountPoint: the mmap page cache's mount key */
};

/*
 * One lock for all of UbixFS.  The portable core (pool allocator, CoW block
 * trees, the transaction commit) has no locking of its own, so two CPUs inside
 * it at once corrupt or wedge it.  Every VFS entry point runs under this lock.
 * It is a spinlock (non-yielding) and recursive for the owning task, so a call
 * that re-enters UbixFS cannot deadlock.
 */
static struct spinLock g_ubfs_lock = SPIN_LOCK_INITIALIZER;
static void *volatile g_ubfs_owner; /* task holding g_ubfs_lock, NULL if free */
static int g_ubfs_depth;            /* recursion depth of the owner */

/*
 * Open-object table: how many handles each object has, and whether its last
 * name was unlinked while open.  POSIX keeps an unlinked file usable until its
 * last close (mkstemp + unlink scratch files: bmake -j job scripts, compiler
 * temporaries); UbixFS used to free it at unlink, so writes through the still-
 * open fd failed and bmake retried forever.  Guarded by the UbixFS lock, like
 * every entry point here.
 */
struct ubfs_openobj
{
	struct ubfs_mount *m;
	uint64_t obj;
	int count;
	int orphan; /* unlinked while open: free on last close */
	struct ubfs_openobj *next;
};
static struct ubfs_openobj *g_openobjs;

/** Take the UbixFS lock (recursive for the holding task). */
static void ubfs_lock(void)
{
	if (_current == 0)
		return; /* early boot: single-threaded, no scheduler to yield to yet */
	if (g_ubfs_owner == (void *)_current)
	{
		g_ubfs_depth++;
		return;
	}
	spinLock(&g_ubfs_lock);
	g_ubfs_owner = (void *)_current;
	g_ubfs_depth = 1;
}

/** Release one level of the UbixFS lock. */
static void ubfs_unlock(void)
{
	if (_current == 0)
		return;
	if (--g_ubfs_depth == 0)
	{
		g_ubfs_owner = 0;
		spinUnlock(&g_ubfs_lock);
	}
}

/* Per-open-file state, stored in fileDescriptor_t::res. */
struct ubfs_file
{
	struct ubfs_mount *m;
	uint64_t obj;
};

static int ubfs_commit(struct ubfs_mount *m); /* below: sync the txg */

/**
 * Look up the open-object entry for (@m, @obj).  Caller holds the UbixFS lock.
 *
 * @return the entry, or NULL if the object has no tracked open handles.
 */
static struct ubfs_openobj *openobj_find(struct ubfs_mount *m, uint64_t obj)
{
	struct ubfs_openobj *o;

	for (o = g_openobjs; o != NULL; o = o->next)
		if (o->m == m && o->obj == obj)
			return (o);
	return (NULL);
}

/**
 * Record one more open handle on (@m, @obj), creating its entry if needed.
 * On allocation failure the object is simply left untracked.
 */
static void openobj_ref(struct ubfs_mount *m, uint64_t obj)
{
	struct ubfs_openobj *o = openobj_find(m, obj);

	if (o == NULL)
	{
		o = (struct ubfs_openobj *)kmalloc(sizeof(*o));
		if (o == NULL)
			return; /* untracked: an unlink then frees it at once, as before */
		o->m = m;
		o->obj = obj;
		o->count = 0;
		o->orphan = 0;
		o->next = g_openobjs;
		g_openobjs = o;
	}
	o->count++;
}

/**
 * Free object @obj, first dropping any mmap-cached pages of it.
 *
 * The page cache is keyed by (mount, object id, offset) and object ids are
 * reused, so pages left cached here would be served to the next file that is
 * given this id (a stale archive member header broke the in-OS clang link).
 */
static void ubfs_free_object_uncached(struct ubfs_mount *m, uint64_t obj)
{
	ubfs_inode_t in;

	if (m->vmp != NULL && ubfs_fs_getattr(&m->fs, obj, &in) == 0)
		vm_filecache_invalidate(m->vmp, obj, 0, in.size);
	ubfs_fs_free_object(&m->fs, obj);
}

/**
 * Drop one open handle on (@m, @obj); on the last one free the object if it was
 * unlinked while open (orphaned) and commit.
 */
static void openobj_unref(struct ubfs_mount *m, uint64_t obj)
{
	struct ubfs_openobj **pp, *o;

	for (pp = &g_openobjs; (o = *pp) != NULL; pp = &o->next)
	{
		if (o->m != m || o->obj != obj)
			continue;
		if (--o->count > 0)
			return;
		*pp = o->next;
		if (o->orphan && m->writable)
		{
			ubfs_free_object_uncached(m, obj);
			ubfs_commit(m);
		}
		kfree(o);
		return;
	}
}

/**
 * Unlink @path: drop the name now, and free the object now or, if it is still
 * open, mark it orphaned so the last close frees it.
 *
 * @return 0 on success, -1 if the name could not be removed.
 */
static int ubfs_unlink_path(struct ubfs_mount *m, const char *path)
{
	uint64_t obj;
	struct ubfs_openobj *o;

	if (ubfs_fs_unlink_entry(&m->fs, path, &obj) < 0)
		return (-1);
	o = openobj_find(m, obj);
	if (o != NULL && o->count > 0)
		o->orphan = 1;
	else
		ubfs_free_object_uncached(m, obj);
	return (0);
}

/* Per-opendir streaming cursor, stored in kDIR_t::dirHandle.
 *
 * readdir STREAMS the on-disk directory one slot per call instead of
 * materialising every entry into a fixed array up front.  The old fixed
 * ents[UBFS_DIR_MAX=256] silently truncated any directory with more than 256
 * entries — a self-hosted build's obj dir holds 300+ (.o + .d per source), so
 * `ls`/glob saw a partial listing and the kernel link dropped objects.  The
 * on-disk layout is [uint64_t count][ubfs_dirent_t x count] (ubfs_dir.h); we
 * walk it with a raw-slot cursor, so any directory size works with O(1) memory. */
struct ubfs_dir
{
	struct ubfs_mount *m;
	uint64_t dirobj; /* the directory object being read */
	uint64_t parent; /* parent object, for ".." */
	uint64_t count;  /* high-water slot count (object header at offset 0) */
	uint64_t slot;   /* next raw slot to examine (0..count) */
	int dots;        /* 0 = emit ".", 1 = emit "..", 2 = emit on-disk entries */
};

/* The most-recently mounted instance, for the argument-less vfsSync hook. */
static struct ubfs_mount *g_mount;

/**
 * Commit the open transaction group: flush the dataset's dirty objects, update
 * the MOS, and advance the uberblock.  Non-destructive — the in-memory dataset
 * stays usable for the next operation (the open-txg model), so this is called
 * after every mutation so changes persist without an explicit sync().
 *
 * @return 0 on success, -1 on a backing-write failure.
 */
static int ubfs_commit(struct ubfs_mount *m)
{
	if (ubfs_dsl_sync_dataset(&m->dsl, m->ds_obj, &m->os) < 0)
		return (-1);
	return (ubfs_dsl_sync(&m->dsl));
}

/**
 * Stamp the mount's clock (ubfs_fs::now) with the current wall-clock seconds, so
 * objects created/modified in-OS get real timestamps.  The kernel passes now=0
 * to ubfs_fs_init at mount; without refreshing it here, every in-OS create/write
 * (e.g. automountd's mkdir of a mount point) records the 1970 epoch.
 */
static void ubfs_touch_clock(struct ubfs_mount *m)
{
	if (systemVitals != 0)
		m->fs.now = (uint64_t)(systemVitals->timeStart + systemVitals->sysUptime);
}

/**
 * Strip the mount-point prefix from @path so it is relative to the pool root.
 *
 * vfsMakeDir is handed the full path ("/pool/etc") while vfsUnlink/RemDir get an
 * already-relative one ("/etc"); stripping mp->mountPoint handles both.  The
 * prefix only matches on a path-component boundary: with a mount at "/pool",
 * "/pool" and "/pool/etc" are stripped but "/poolX" is returned unchanged.  A
 * path that does not start with the prefix, and a root mount "/", are returned
 * unchanged.
 */
static const char *pool_relative(struct vfs_mountPoint *mp, const char *path)
{
	size_t mlen = strlen(mp->mountPoint);

	while (mlen > 1 && mp->mountPoint[mlen - 1] == '/')
		mlen--; /* tolerate a trailing slash on the mount point */

	if (mlen > 1 && strncmp(path, mp->mountPoint, mlen) == 0 && (path[mlen] == '/' || path[mlen] == '\0'))
	{
		path += mlen;
		if (path[0] == '\0')
			return ("/");
	}
	return (path);
}

/* ── file-backed vdev: read 4 KB pool blocks from the backing image ─────────── */

/**
 * Read one UBFS_BLOCK_SIZE pool block @blk from the backing file into @buf.
 *
 * @return 0 on success, -1 on a short read or missing backing file.
 */
static int backing_read(void *ctx, uint64_t blk, void *buf)
{
	struct ubfs_mount *m = g_mount;
	fileDescriptor_t *fd = (fileDescriptor_t *)ctx;

	if (fd == 0)
		return (-1);
	if (m != 0 && blk >= m->io.size_blocks)
	{
		kprintf("ubixfs: backing_read out of range blk=%u/%u\n", (u_int32_t)blk, (u_int32_t)m->io.size_blocks);
		return (-1);
	}
	fd->offset = (off_t)(blk * UBFS_BLOCK_SIZE);
	{
		size_t got = fread(buf, 1, UBFS_BLOCK_SIZE, fd);
		if (got != UBFS_BLOCK_SIZE)
		{
			kprintf("ubixfs: backing_read SHORT blk=%u got=%u\n", (u_int32_t)blk, (u_int32_t)got);
			return (-1);
		}
	}
	return (0);
}

/**
 * Write one block @blk to the backing file (K3 write path; unused at K2).
 *
 * @return 0 on success, -1 otherwise.
 */
static int backing_write(void *ctx, uint64_t blk, const void *buf)
{
	struct ubfs_mount *m = g_mount;
	fileDescriptor_t *fd = (fileDescriptor_t *)ctx;

	if (fd == 0)
		return (-1);
	if (m != 0 && blk >= m->io.size_blocks)
	{
		kprintf("ubixfs: backing_write out of range blk=%u/%u\n", (u_int32_t)blk, (u_int32_t)m->io.size_blocks);
		return (-1);
	}
	fd->offset = (off_t)(blk * UBFS_BLOCK_SIZE);
	if (fwrite((void *)buf, 1, UBFS_BLOCK_SIZE, fd) != UBFS_BLOCK_SIZE)
		return (-1);
	return (0);
}

/* ── raw vdev: read/write 4 KB pool blocks via the buffer cache (8 × 512 B) ──── */

/**
 * Read one pool block @blk (8 sectors) from the block device into @buf.  The LBA
 * is partition-relative; the block driver adds the partition offset (i386 hd.c).
 *
 * @return 0 on success, -1 on a device error.
 */
static int raw_read(void *ctx, uint64_t blk, void *buf)
{
	struct ubx_device *dev = (struct ubx_device *)ctx;

	/* One device request per block on a miss, not one per sector. */
	return (bcache_read_multi(dev, (u_int32_t)blk * UBFS_SECTORS_PER_BLOCK, UBFS_SECTORS_PER_BLOCK, buf));
}

/**
 * Write one pool block @blk (8 sectors) from @buf to the block device.
 *
 * @return 0 on success, -1 on a device error.
 */
static int raw_write(void *ctx, uint64_t blk, const void *buf)
{
	struct ubx_device *dev = (struct ubx_device *)ctx;

	return (bcache_write_multi(dev, (u_int32_t)blk * UBFS_SECTORS_PER_BLOCK, UBFS_SECTORS_PER_BLOCK, buf));
}

/* ── VFS operations ─────────────────────────────────────────────────────────── */

/**
 * vfsInitFS: open the backing image and import the pool's root filesystem.
 *
 * @return 1 on success, 0 on failure (the VFS treats 0 as a failed mount).
 */
static int ubfs_vfs_initfs_locked(struct vfs_mountPoint *mp)
{
	struct ubfs_mount *m;

	m = (struct ubfs_mount *)kmalloc(sizeof(*m));
	if (m == 0)
		return (0);
	memset(m, 0, sizeof(*m));
	m->writable = (mp->perms == 'w');

	if (g_raw_next)
	{
		/* Raw vdev: the pool lives on a block-device partition (the path toward a
		 * mountable root).  Read 4 KB blocks via bcache over mp->device; the core
		 * bounds its own reads to the pool's on-disk size, so size_blocks here is a
		 * generous safety cap. */
		g_raw_next = 0;
		if (mp->device == 0)
		{
			kprintf("ubixfs: raw mount has no block device\n");
			kfree(m);
			return (0);
		}
		m->rawdev = mp->device;
		m->io.ctx = mp->device;
		m->io.read = raw_read;
		m->io.write = raw_write;
		m->io.size_blocks = 0x10000000u; /* 1 TB cap; core bounds to pool asize */
	}
	else
	{
		/* Loopback vdev: the pool is a file ("r+" rw — no truncate; the pool is
		 * fixed-size and CoW-rewrites in place, so it never grows the file). */
		m->backing = fopen(g_backing, m->writable ? "r+" : "r");
		if (m->backing == 0)
		{
			kprintf("ubixfs: cannot open backing image %s\n", g_backing);
			kfree(m);
			return (0);
		}
		m->io.ctx = m->backing;
		m->io.read = backing_read;
		m->io.write = backing_write;
		m->io.size_blocks = (uint64_t)m->backing->size / UBFS_BLOCK_SIZE;
	}

	if (ubfs_pool_open(&m->io, &m->pool) < 0)
	{
		kprintf("ubixfs: not a UbixFS pool (%s)\n", m->rawdev ? "raw" : g_backing);
		if (m->backing)
			fclose(m->backing);
		kfree(m);
		return (0);
	}
	if (ubfs_dsl_open(m->pool, &m->dsl) < 0 || ubfs_dsl_lookup(&m->dsl, ROOT_DS, &m->ds_obj) < 0 ||
	    ubfs_dsl_open_dataset(&m->dsl, m->ds_obj, &m->dp, &m->os) < 0)
	{
		kprintf("ubixfs: no '%s' filesystem dataset\n", ROOT_DS);
		ubfs_pool_close(m->pool);
		if (m->backing)
			fclose(m->backing);
		kfree(m);
		return (0);
	}
	ubfs_fs_init(&m->fs, &m->os, 0);

	mp->fsInfo = m;
	m->vmp = mp;
	g_mount = m;
	kprintf("ubixfs: mounted %s pool (%s) at %s\n",
	        m->rawdev ? "raw" : "loopback",
	        m->writable ? "rw" : "ro",
	        mp->mountPoint);
	return (1);
}

/** ubfs_vfs_initfs with the UbixFS lock held (see ubfs_lock). */
static int ubfs_vfs_initfs(struct vfs_mountPoint *mp)
{
	int r;

	ubfs_lock();
	r = ubfs_vfs_initfs_locked(mp);
	ubfs_unlock();
	return (r);
}

/** Size of each path buffer used while following a symlink. */
#define UBFS_SYMLINK_BUF 1024

/**
 * If @obj is a symlink, resolve it to the object it ultimately points at,
 * updating @obj in place.  @path is the (pool-relative) path @obj was reached
 * by — used as the base for relative link targets.  Bounded to 8 hops so a
 * symlink cycle returns an error instead of looping forever.
 *
 * @return 0 on success (obj is a non-link, possibly after following), -1 on a
 *         dangling or looping link.
 */
static int ubfs_follow_symlink(struct ubfs_mount *m, uint64_t *obj, const char *path)
{
	char *cur;
	char *target;
	char *dir;
	char *buf;
	int hops;
	int ret = -1; /* falling out of the loop means a cycle */

	/* One allocation for the three path buffers: a kernel stack is 8 KB. */
	buf = (char *)kmalloc((size_t)3 * UBFS_SYMLINK_BUF);
	if (buf == 0)
		return (-1);
	cur = buf;
	target = buf + (size_t)UBFS_SYMLINK_BUF;
	dir = buf + (size_t)2 * UBFS_SYMLINK_BUF;

	snprintf(cur, UBFS_SYMLINK_BUF, "%s", path);
	for (hops = 0; hops < 8; hops++)
	{
		ubfs_inode_t in;
		int n;

		if (ubfs_fs_getattr(&m->fs, *obj, &in) < 0)
		{
			ret = 0;
			break;
		}
		if ((in.mode & UBFS_S_IFMT) != UBFS_S_IFLNK)
		{
			ret = 0; /* not (or no longer) a link: done */
			break;
		}

		n = ubfs_fs_readlink(&m->fs, *obj, target, UBFS_SYMLINK_BUF - 1);
		if (n <= 0)
			break;
		target[n] = '\0';

		if (target[0] == '/')
		{
			snprintf(cur, UBFS_SYMLINK_BUF, "%s", target); /* absolute (pool-relative) */
		}
		else
		{
			/* relative: resolve against the directory holding the link */
			int i, slash = -1;
			snprintf(dir, UBFS_SYMLINK_BUF, "%s", cur);
			for (i = 0; dir[i] != '\0'; i++)
				if (dir[i] == '/')
					slash = i;
			dir[slash + 1] = '\0'; /* keep through the final slash (or empty) */
			snprintf(cur, UBFS_SYMLINK_BUF, "%s%s", dir, target);
		}

		if (ubfs_fs_lookup(&m->fs, cur, obj) < 0)
			break; /* dangling */
	}
	kfree(buf);
	return (ret);
}

/**
 * vfsSymlink: create @linkpath (full path) as a symlink containing @target.
 *
 * @return 0 on success, -1 on failure.
 */
static int ubfs_vfs_symlink_locked(const char *target, const char *linkpath, void *vmp)
{
	struct vfs_mountPoint *mp = (struct vfs_mountPoint *)vmp;
	struct ubfs_mount *m;
	uint64_t obj;

	if (mp == 0 || mp->fsInfo == 0 || target == 0)
		return (-1);
	m = (struct ubfs_mount *)mp->fsInfo;
	if (!m->writable)
		return (-1);

	ubfs_touch_clock(m);
	if (ubfs_fs_symlink(&m->fs, pool_relative(mp, linkpath), target, 0, 0, &obj) < 0)
		return (-1);
	return (ubfs_commit(m));
}

/** ubfs_vfs_symlink with the UbixFS lock held (see ubfs_lock). */
static int ubfs_vfs_symlink(const char *target, const char *linkpath, void *vmp)
{
	int r;

	ubfs_lock();
	r = ubfs_vfs_symlink_locked(target, linkpath, vmp);
	ubfs_unlock();
	return (r);
}

/**
 * vfsReadlink: read @path's symlink target into @buf.
 *
 * @return the target length on success, -1 if @path is missing or not a link.
 */
static int ubfs_vfs_readlink_locked(const char *path, char *buf, int bufsz, void *vmp)
{
	struct vfs_mountPoint *mp = (struct vfs_mountPoint *)vmp;
	struct ubfs_mount *m;
	uint64_t obj;
	ubfs_inode_t in;

	if (mp == 0 || mp->fsInfo == 0 || buf == 0 || bufsz <= 0)
		return (-1);
	m = (struct ubfs_mount *)mp->fsInfo;
	if (ubfs_fs_lookup(&m->fs, pool_relative(mp, path), &obj) < 0)
		return (-1);
	if (ubfs_fs_getattr(&m->fs, obj, &in) < 0)
		return (-1);
	if ((in.mode & UBFS_S_IFMT) != UBFS_S_IFLNK)
		return (-1); /* not a symlink (EINVAL) */
	return (ubfs_fs_readlink(&m->fs, obj, buf, (uint64_t)bufsz));
}

/** ubfs_vfs_readlink with the UbixFS lock held (see ubfs_lock). */
static int ubfs_vfs_readlink(const char *path, char *buf, int bufsz, void *vmp)
{
	int r;

	ubfs_lock();
	r = ubfs_vfs_readlink_locked(path, buf, bufsz, vmp);
	ubfs_unlock();
	return (r);
}

/**
 * vfsOpenFile: resolve @path within the pool and attach an open-file handle.
 *
 * @return 1 on success, 0 if the path does not exist.
 */
static int ubfs_vfs_open_locked(const char *path, fileDescriptor_t *fd)
{
	struct ubfs_mount *m;
	struct ubfs_file *f;
	ubfs_inode_t in;
	uint64_t obj;

	if (fd == 0)
		return (0);
	/* Zero the per-open handle up front: a freshly allocated fileDescriptor holds
	 * poison (0xBE…) in ->res, and the VFS calls vfsClose even when vfsOpen fails
	 * (e.g. a read-only open of a missing optional file).  Leaving ->res poisoned
	 * makes that close kfree a wild pointer ("descriptor not found").  Every failure
	 * path below now leaves ->res == NULL, which vfsClose skips. */
	fd->res = 0;
	if (fd->mp == 0 || fd->mp->fsInfo == 0)
		return (0);
	m = (struct ubfs_mount *)fd->mp->fsInfo;
	ubfs_touch_clock(m); /* real timestamps on any create below */

	if (ubfs_fs_lookup(&m->fs, path, &obj) < 0)
	{
		/* Not found: create it if this is a writable open ("w"/"a"/"r+" on a
		 * writable mount); otherwise the open fails. */
		if (!m->writable || (fd->mode & (fileWrite | fileTrunc)) == 0)
			return (0);
		if (ubfs_fs_create(&m->fs, path, 0644, 0, 0, &obj) < 0)
			return (0);
		ubfs_commit(m);
	}
	else if (m->writable && (fd->mode & fileTrunc))
	{
		/* Exists + "w" (truncate): the core has no truncate primitive, so drop
		 * and recreate — matches how the host `ubfs cp` overwrites. */
		ubfs_unlink_path(m, path); /* an open copy keeps the old contents */
		if (ubfs_fs_create(&m->fs, path, 0644, 0, 0, &obj) < 0)
			return (0);
		ubfs_commit(m);
	}

	/* If @obj is a symlink, open what it points at (bounded follow). */
	if (ubfs_follow_symlink(m, &obj, path) < 0)
		return (0); /* dangling or looping link */

	f = (struct ubfs_file *)kmalloc(sizeof(*f));
	if (f == 0)
		return (0);
	f->m = m;
	f->obj = obj;
	openobj_ref(m, obj);

	fd->res = f;
	fd->ino = obj;
	fd->perms = 0x1;

	/* Populate fd->inode from the on-disk attributes.  The kernel stat path
	 * (sys/fs/vfs/stat.c) reads st_mode/size/uid/gid/nlink/times straight from
	 * fd->inode.u.ufs2_i — without this it sees mode 0 and falls back to
	 * S_IFREG|0755, so every UbixFS object (directories included) would stat as a
	 * regular file and `ls DIR` would list the dir as a single file. */
	if (ubfs_fs_getattr(&m->fs, obj, &in) == 0)
	{
		fd->size = (in.size > 0xFFFFFFFFu) ? 0xFFFFFFFFu : (u_int32_t)in.size;
		fd->inode.u.ufs2_i.di_mode = (u_int16_t)in.mode;
		fd->inode.u.ufs2_i.di_nlink = (int16_t)in.nlink;
		fd->inode.u.ufs2_i.di_uid = (u_int32_t)in.uid;
		fd->inode.u.ufs2_i.di_gid = (u_int32_t)in.gid;
		fd->inode.u.ufs2_i.di_size = (u_int64_t)in.size;
		fd->inode.u.ufs2_i.di_atime = (ufs_time_t)in.atime;
		fd->inode.u.ufs2_i.di_mtime = (ufs_time_t)in.mtime;
		fd->inode.u.ufs2_i.di_ctime = (ufs_time_t)in.ctime;
	}
	else
	{
		fd->size = 0;
	}
	return (1);
}

/** ubfs_vfs_open with the UbixFS lock held (see ubfs_lock). */
static int ubfs_vfs_open(const char *path, fileDescriptor_t *fd)
{
	int r;

	ubfs_lock();
	r = ubfs_vfs_open_locked(path, fd);
	ubfs_unlock();
	return (r);
}

/**
 * vfsRead: read @size bytes at @offset from the open file into @data.
 *
 * @return the number of bytes read (clamped to file size), or a negative error.
 */
static int ubfs_vfs_read_locked(fileDescriptor_t *fd, char *data, off_t offset, long size)
{
	struct ubfs_file *f;

	if (fd == 0 || fd->res == 0)
		return (-1);
	f = (struct ubfs_file *)fd->res;
	return ((int)ubfs_fs_read(&f->m->fs, f->obj, (uint64_t)offset, data, (uint64_t)size));
}

/** ubfs_vfs_read with the UbixFS lock held (see ubfs_lock). */
static int ubfs_vfs_read(fileDescriptor_t *fd, char *data, off_t offset, long size)
{
	int r;

	ubfs_lock();
	r = ubfs_vfs_read_locked(fd, data, offset, size);
	ubfs_unlock();
	return (r);
}

/**
 * vfsWrite: write @size bytes at @offset from @data into the open file, then
 * commit the transaction group so the change persists.
 *
 * @return the number of bytes written, or a negative error.
 */
static int ubfs_vfs_write_locked(fileDescriptor_t *fd, char *data, off_t offset, long size)
{
	struct ubfs_file *f;
	uint64_t end;

	if (fd == 0 || fd->res == 0)
		return (-1);
	f = (struct ubfs_file *)fd->res;
	if (!f->m->writable)
		return (-1);

	ubfs_touch_clock(f->m); /* stamp mtime/ctime with the wall clock */
	if (ubfs_fs_write(&f->m->fs, f->obj, (uint64_t)offset, data, (uint64_t)size) < 0)
		return (-1);
	/* Pages an earlier mmap cached for this range now hold old bytes. */
	if (f->m->vmp != NULL)
		vm_filecache_invalidate(f->m->vmp, f->obj, offset, (u_int64_t)size);
	if (ubfs_commit(f->m) < 0)
		return (-1);

	/* fd->size is 32-bit by VFS contract: compare in 64 bits, saturate on store. */
	end = (uint64_t)offset + (uint64_t)size;
	if (end > fd->size)
		fd->size = (end > 0xFFFFFFFFu) ? 0xFFFFFFFFu : (u_int32_t)end;
	return ((int)size);
}

/** ubfs_vfs_write with the UbixFS lock held (see ubfs_lock). */
static int ubfs_vfs_write(fileDescriptor_t *fd, char *data, off_t offset, long size)
{
	int r;

	ubfs_lock();
	r = ubfs_vfs_write_locked(fd, data, offset, size);
	ubfs_unlock();
	return (r);
}

/**
 * vfsClose: release the open-file handle.
 *
 * The uBixOS VFS defines this entry point as int vfsClose(void *) (see the
 * fileSystem struct in <fs/vfs/vfs.h>), and fclose() invokes it with fd->res —
 * the per-open handle a driver stashed there, here our struct ubfs_file *.  So
 * the argument is the handle, not the fileDescriptor_t.  Treating it as a
 * fileDescriptor_t and freeing its ->res reads past the small ubfs_file
 * allocation and frees a stray pointer (poison, or — worse — a valid adjacent
 * block).  Free the handle directly, per the VFS contract.
 */
static int ubfs_vfs_close_locked(void *res)
{
	if (res != 0)
	{
		struct ubfs_file *f = (struct ubfs_file *)res;
		openobj_unref(f->m, f->obj); /* frees an unlinked file on last close */
		kfree(res);
	}
	return (0);
}

/** ubfs_vfs_close with the UbixFS lock held (see ubfs_lock). */
static int ubfs_vfs_close(void *res)
{
	int r;

	ubfs_lock();
	r = ubfs_vfs_close_locked(res);
	ubfs_unlock();
	return (r);
}

/**
 * vfsChmod: set the permission bits of the open file @res to @mode & 07777 and
 * commit.
 *
 * @return 0 on success, -1 on a read-only mount or a missing object.
 */
static int ubfs_vfs_chmod_locked(void *res, int mode)
{
	struct ubfs_file *f = (struct ubfs_file *)res;
	u_int perm = (u_int)mode & 07777u;

	if (f == 0 || f->m == 0 || !f->m->writable)
		return (-1);
	ubfs_touch_clock(f->m);
	if (ubfs_fs_chmod(&f->m->fs, f->obj, (uint32_t)perm) < 0)
		return (-1);
	return (ubfs_commit(f->m));
}

/** ubfs_vfs_chmod with the UbixFS lock held (see ubfs_lock). */
static int ubfs_vfs_chmod(void *res, int mode)
{
	int r;

	ubfs_lock();
	r = ubfs_vfs_chmod_locked(res, mode);
	ubfs_unlock();
	return (r);
}

/**
 * vfsRename: move @src to @dst (full paths on mount @vmp) and commit.  An
 * existing regular file or symlink at @dst is replaced (it lives on while open,
 * as with unlink); an existing directory is not.
 *
 * @return 0 on success, -ENOENT, -EISDIR, -EINVAL (into own subtree), -EROFS or
 *         -EIO.
 */
static int ubfs_vfs_rename_locked(const char *src, const char *dst, void *vmp)
{
	struct vfs_mountPoint *mp = (struct vfs_mountPoint *)vmp;
	struct ubfs_mount *m;
	const char *s, *d;
	uint64_t sobj, dobj;
	ubfs_inode_t in;
	int r;

	if (mp == 0 || mp->fsInfo == 0)
		return (-EIO);
	m = (struct ubfs_mount *)mp->fsInfo;
	if (!m->writable)
		return (-EROFS);
	s = pool_relative(mp, src);
	d = pool_relative(mp, dst);
	if (ubfs_fs_lookup(&m->fs, s, &sobj) < 0)
		return (-ENOENT);
	if (ubfs_fs_lookup(&m->fs, d, &dobj) == 0)
	{
		if (dobj == sobj)
			return (0); /* both names already refer to the same file */
		if (ubfs_fs_getattr(&m->fs, dobj, &in) < 0 || (in.mode & UBFS_S_IFMT) == UBFS_S_IFDIR)
			return (-EISDIR);
		if (ubfs_unlink_path(m, d) < 0)
			return (-EIO);
	}
	ubfs_touch_clock(m);
	r = ubfs_fs_rename(&m->fs, s, d);
	if (r == -1)
		return (-ENOENT);
	if (r == -2)
		return (-ENOENT);
	if (r == -4)
		return (-EINVAL);
	if (r < 0)
		return (-EIO);
	return (ubfs_commit(m) < 0 ? -EIO : 0);
}

/** ubfs_vfs_rename with the UbixFS lock held (see ubfs_lock). */
static int ubfs_vfs_rename(const char *src, const char *dst, void *vmp)
{
	int r;

	ubfs_lock();
	r = ubfs_vfs_rename_locked(src, dst, vmp);
	ubfs_unlock();
	return (r);
}

/**
 * vfsOpenDir: resolve @path to a directory and set up a streaming read cursor.
 *
 * @return 1 on success, 0 if @path is not a directory in the pool.
 */
static int ubfs_vfs_opendir_locked(const char *path, kDIR_t *dir)
{
	struct ubfs_mount *m;
	struct ubfs_dir *d;
	ubfs_inode_t in;
	uint64_t obj, count = 0;

	if (dir == 0 || dir->mp == 0 || dir->mp->fsInfo == 0)
		return (0);
	m = (struct ubfs_mount *)dir->mp->fsInfo;

	if (ubfs_fs_lookup(&m->fs, path, &obj) < 0)
		return (0);
	if (ubfs_fs_getattr(&m->fs, obj, &in) < 0 || (in.mode & UBFS_S_IFMT) != UBFS_S_IFDIR)
		return (0);

	/* The directory object's first 8 bytes are its high-water slot count (a fresh
	 * or empty directory reads back 0 — the object is zero-filled).  Read it with
	 * ubfs_dmu_read, exactly as the core ubfs_dir_* helpers do, so the streamed view
	 * matches lookup's. */
	if (ubfs_dmu_read(m->fs.os, obj, 0, &count, sizeof(count)) < 0)
		count = 0;

	d = (struct ubfs_dir *)kmalloc(sizeof(*d));
	if (d == 0)
		return (0);
	d->m = m;
	d->dirobj = obj;
	/* UbixFS (ZFS-style) stores no dot entries on disk, but POSIX readdir() and
	 * tools expect them; "." is the directory, ".." its parent (self for the root). */
	d->parent = (in.parent != 0) ? in.parent : obj;
	d->count = count;
	d->slot = 0;
	d->dots = 0;

	dir->dirHandle = d;
	return (1);
}

/** ubfs_vfs_opendir with the UbixFS lock held (see ubfs_lock). */
static int ubfs_vfs_opendir(const char *path, kDIR_t *dir)
{
	int r;

	ubfs_lock();
	r = ubfs_vfs_opendir_locked(path, dir);
	ubfs_unlock();
	return (r);
}

/**
 * vfsReadDir: hand back the next entry, streamed one on-disk slot per call.
 * Emits "." then ".." first, then walks the raw dirent slots, skipping freed
 * ones (obj == 0).  No fixed cap — any directory size works.
 *
 * @return 0 on a returned entry, -1 at end of directory.
 */
static int ubfs_vfs_readdir_locked(kDIR_t *dir, struct kdirent *ent)
{
	struct ubfs_dir *d;

	if (dir == 0 || dir->dirHandle == 0)
		return (-1);
	d = (struct ubfs_dir *)dir->dirHandle;

	if (d->dots == 0)
	{
		d->dots = 1;
		ent->d_ino = d->dirobj;
		ent->d_type = KDT_DIR;
		strncpy(ent->d_name, ".", sizeof(ent->d_name) - 1);
		ent->d_name[sizeof(ent->d_name) - 1] = '\0';
		return (0);
	}
	if (d->dots == 1)
	{
		d->dots = 2;
		ent->d_ino = d->parent;
		ent->d_type = KDT_DIR;
		strncpy(ent->d_name, "..", sizeof(ent->d_name) - 1);
		ent->d_name[sizeof(ent->d_name) - 1] = '\0';
		return (0);
	}

	while (d->slot < d->count)
	{
		ubfs_dirent_t de;
		uint64_t off = sizeof(uint64_t) + d->slot * UBFS_DIRENT_SIZE;

		d->slot++;
		memset(&de, 0, sizeof(de));
		if (ubfs_dmu_read(d->m->fs.os, d->dirobj, off, &de, sizeof(de)) < 0)
			return (-1);
		if (de.obj == 0)
			continue; /* freed slot */
		ent->d_ino = de.obj;
		ent->d_type = (de.type == UBFS_DT_DIR) ? KDT_DIR : KDT_REG;
		strncpy(ent->d_name, de.name, sizeof(ent->d_name) - 1);
		ent->d_name[sizeof(ent->d_name) - 1] = '\0';
		return (0);
	}
	return (-1);
}

/** ubfs_vfs_readdir with the UbixFS lock held (see ubfs_lock). */
static int ubfs_vfs_readdir(kDIR_t *dir, struct kdirent *ent)
{
	int r;

	ubfs_lock();
	r = ubfs_vfs_readdir_locked(dir, ent);
	ubfs_unlock();
	return (r);
}

/**
 * vfsCloseDir: free the materialised entry list.
 */
static int ubfs_vfs_closedir_locked(kDIR_t *dir)
{
	if (dir != 0 && dir->dirHandle != 0)
	{
		kfree(dir->dirHandle);
		dir->dirHandle = 0;
	}
	return (0);
}

/** ubfs_vfs_closedir with the UbixFS lock held (see ubfs_lock). */
static int ubfs_vfs_closedir(kDIR_t *dir)
{
	int r;

	ubfs_lock();
	r = ubfs_vfs_closedir_locked(dir);
	ubfs_unlock();
	return (r);
}

/**
 * vfsMakeDir: create directory @path (handed the full path) and commit.
 *
 * @return 0 on success, -1 on failure.
 */
static int ubfs_vfs_mkdir_locked(char *path, void *vfd)
{
	fileDescriptor_t *fd = (fileDescriptor_t *)vfd;
	struct ubfs_mount *m;
	uint64_t obj;

	if (fd == 0 || fd->mp == 0 || fd->mp->fsInfo == 0)
		return (-1);
	m = (struct ubfs_mount *)fd->mp->fsInfo;
	if (!m->writable)
		return (-1);

	ubfs_touch_clock(m); /* real ctime/mtime on the new directory */
	if (ubfs_fs_mkdir(&m->fs, pool_relative(fd->mp, path), 0755, 0, 0, &obj) < 0)
		return (-1);
	return (ubfs_commit(m));
}

/** ubfs_vfs_mkdir with the UbixFS lock held (see ubfs_lock). */
static int ubfs_vfs_mkdir(char *path, void *vfd)
{
	int r;

	ubfs_lock();
	r = ubfs_vfs_mkdir_locked(path, vfd);
	ubfs_unlock();
	return (r);
}

/**
 * vfsUnlink / vfsRemDir: remove @path (a mount-relative path) and commit.  The
 * core's unlink handles both files and empty directories.
 *
 * @return 0 on success, -1 on failure.
 */
static int ubfs_vfs_unlink_locked(const char *path, void *vmp)
{
	struct vfs_mountPoint *mp = (struct vfs_mountPoint *)vmp;
	struct ubfs_mount *m;

	if (mp == 0 || mp->fsInfo == 0)
		return (-1);
	m = (struct ubfs_mount *)mp->fsInfo;
	if (!m->writable)
		return (-1);

	if (ubfs_unlink_path(m, pool_relative(mp, path)) < 0)
		return (-1);
	return (ubfs_commit(m));
}

/** ubfs_vfs_unlink with the UbixFS lock held (see ubfs_lock). */
static int ubfs_vfs_unlink(const char *path, void *vmp)
{
	int r;

	ubfs_lock();
	r = ubfs_vfs_unlink_locked(path, vmp);
	ubfs_unlock();
	return (r);
}

/**
 * vfsSync: commit the most-recently mounted pool (the hook takes no mount arg).
 * Mutations already commit eagerly, so this is a belt-and-braces flush.
 *
 * @return 0 on success or if nothing is mounted, -1 on a commit failure.
 */
static int ubfs_vfs_sync_locked(void)
{
	if (g_mount == 0 || !g_mount->writable)
		return (0);
	return (ubfs_commit(g_mount));
}

/** ubfs_vfs_sync with the UbixFS lock held (see ubfs_lock). */
static int ubfs_vfs_sync(void)
{
	int r;

	ubfs_lock();
	r = ubfs_vfs_sync_locked();
	ubfs_unlock();
	return (r);
}

/**
 * Set the backing-image path used by the next UbixFS mount.
 */
void ubfs_vfs_set_backing(const char *path)
{
	if (path == 0)
		return;
	strncpy(g_backing, path, sizeof(g_backing) - 1);
	g_backing[sizeof(g_backing) - 1] = '\0';
}

/**
 * Select the vdev backend (raw block device vs loopback file) for the next mount.
 */
void ubfs_vfs_set_raw(int on)
{
	g_raw_next = (on != 0);
}

/**
 * Fill @buf (a struct ubix_pool_info[]) with up to @max mounted-pool records by
 * walking the VFS mount list for UbixFS mounts.  Backs the native pool-query
 * syscall (the in-OS `ubpool`/`ubfs` commands).  @buf is a userland pointer the
 * thread's address space maps (the uBixOS native-syscall convention).
 *
 * @return the number of pools written.
 */
static int ubfs_vfs_query_locked(void *buf, int max)
{
	struct ubix_pool_info *out = (struct ubix_pool_info *)buf;
	struct vfs_mountPoint *mp;
	int n = 0;

	if (out == 0 || max <= 0 || systemVitals == 0)
		return (0);

	for (mp = systemVitals->mountPoints; mp != 0 && n < max; mp = mp->next)
	{
		struct ubfs_mount *m;
		const ubfs_vdev_config_t *cfg;

		if (mp->fs == 0 || mp->fs->vfsType != VFS_TYPE_UBIXFS || mp->fsInfo == 0)
			continue;
		m = (struct ubfs_mount *)mp->fsInfo;
		cfg = ubfs_pool_config(m->pool);

		memset(&out[n], 0, sizeof(out[n]));
		if (cfg != 0)
		{
			strncpy(out[n].pool, cfg->name, sizeof(out[n].pool) - 1);
			out[n].total_blocks = cfg->asize;
		}
		strncpy(out[n].mountpoint, mp->mountPoint, sizeof(out[n].mountpoint) - 1);
		strncpy(out[n].dataset, m->dp.name, sizeof(out[n].dataset) - 1);
		out[n].free_blocks = ubfs_pool_free_blocks(m->pool);
		out[n].dataset_used = m->dp.used;
		out[n].block_size = UBFS_BLOCK_SIZE;
		out[n].flags = (uint32_t)((m->rawdev ? UBIX_POOL_RAW : 0) | (m->writable ? UBIX_POOL_RW : 0));
		n++;
	}
	return (n);
}

/** ubfs_vfs_query with the UbixFS lock held (see ubfs_lock). */
int ubfs_vfs_query(void *buf, int max)
{
	int r;

	ubfs_lock();
	r = ubfs_vfs_query_locked(buf, max);
	ubfs_unlock();
	return (r);
}

/**
 * Register the UbixFS driver (VFS_TYPE_UBIXFS) with the VFS.
 *
 * @return 0 on success, 1 if registration failed.
 */
int ubfs_vfs_init(void)
{
	struct fileSystem fs = {
	    0,                         /* prev */
	    0,                         /* next */
	    (void *)ubfs_vfs_initfs,   /* vfsInitFS */
	    (void *)ubfs_vfs_read,     /* vfsRead */
	    (void *)ubfs_vfs_write,    /* vfsWrite */
	    (void *)ubfs_vfs_open,     /* vfsOpenFile */
	    (void *)ubfs_vfs_unlink,   /* vfsUnlink */
	    (void *)ubfs_vfs_mkdir,    /* vfsMakeDir */
	    (void *)ubfs_vfs_unlink,   /* vfsRemDir (unlink handles empty dirs) */
	    (void *)ubfs_vfs_sync,     /* vfsSync */
	    VFS_TYPE_UBIXFS,           /* vfsType */
	    (void *)ubfs_vfs_opendir,  /* vfsOpenDir */
	    (void *)ubfs_vfs_readdir,  /* vfsReadDir */
	    (void *)ubfs_vfs_closedir, /* vfsCloseDir */
	    (void *)ubfs_vfs_close,    /* vfsClose */
	    (void *)ubfs_vfs_symlink,  /* vfsSymlink */
	    (void *)ubfs_vfs_readlink, /* vfsReadlink */
	    (void *)ubfs_vfs_chmod,    /* vfsChmod */
	    (void *)ubfs_vfs_rename,   /* vfsRename */
	};

	if (vfsRegisterFS(fs) != 0)
	{
		kprintf("ubixfs: failed to register VFS driver\n");
		return (1);
	}
	return (0);
}
