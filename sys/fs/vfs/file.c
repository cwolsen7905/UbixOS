/*-
 * Copyright (c) 2002-2026 The UbixOS Project.
 * All rights reserved.
 *
 * This was developed by Christopher W. Olsen for the UbixOS Project.
 *
 * Redistribution and use in source and binary forms, with or without modification, are permitted
 * provided that the following conditions are met:
 *
 * 1) Redistributions of source code must retain the above copyright notice, this list of
 *    conditions, the following disclaimer and the list of authors.
 * 2) Redistributions in binary form must reproduce the above copyright notice, this list of
 *    conditions, the following disclaimer and the list of authors in the documentation and/or
 *    other materials provided with the distribution.
 * 3) Neither the name of the UbixOS Project nor the names of its contributors may be used to
 *    endorse or promote products derived from this software without specific prior written
 *    permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE AUTHOR AND CONTRIBUTORS "AS IS" AND ANY EXPRESS OR IMPLIED
 * WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS
 * FOR A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT OWNER OR CONTRIBUTORS
 * BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES
 * (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA,
 * OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
 * CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT
 * OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */

#include <ubixos/sched.h>
#include <sys/sysproto_posix.h>
#include <sys/sysproto.h>
#include <fs/vfs/vfs.h>
#include <fs/fat/fat_file.h>
#include <fs/fat/fat_dir.h>
#include <ubixos/vitals.h>
#include <ubixos/kpanic.h>
#include <ubixos/spinlock.h>
#include <lib/kmalloc.h>
#include <string.h>
#include <vmm/paging.h>
#include <lib/kprintf.h>
#include <assert.h>
#include <sys/klog.h>
#include <sys/errno.h>
#include <sys/descrip.h>
#include <sys/pipe.h>
#include <ubixos/uaccess.h>
/* fat_filelib.h removed — FAT now uses native driver via vfsClose */

static struct spinLock fdTable_lock = SPIN_LOCK_INITIALIZER;

/*
 * Coarse VFS I/O lock (smp-plan M4).  The filesystem read/write paths — notably
 * the UbixFS pool reader — keep shared per-driver state that is not re-entrant,
 * so two CPUs issuing fread()/fwrite() concurrently corrupt it (symptom under
 * SMP: a short read during exec -> "not loadable").  Serialise FS I/O across
 * CPUs with this lock.  spinLock() is a yielding mutex, so holding it across a
 * blocking read is fine.  Uniprocessor (the i386 default + parked-AP aarch64) is
 * always uncontended, so this is a no-op there.  A finer per-FS lock can replace
 * it once the drivers are individually audited for re-entrancy.
 */
static struct spinLock vfs_io_lock = SPIN_LOCK_INITIALIZER;

/*
 * Lookup cache (W-039).  Remembers two facts about a canonical absolute path on a
 * UbixFS mount, so the common probes skip the filesystem (and vfs_io_lock):
 *
 *   VNC_NOENT   nothing exists at the path (not even a dangling symlink);
 *   VNC_NOLINK  something exists at the path and it is not a symbolic link.
 *
 * musl's realpath() calls readlink() once per path component and clang
 * canonicalises every header, so an in-OS build issues tens of thousands of
 * readlink() calls on ordinary files and directories; each one used to cost up
 * to three full path walks from the root.  Neither fact depends on file
 * contents, size or times, so writes never invalidate an entry.  Only namespace
 * changes do, and every one of them goes through this file: create (fopen for
 * writing), mkdir, symlink, unlink, rmdir and rename here, and mount/unmount in
 * mount.c (vfs_lookup_cache_flush).  4-way set-associative, round-robin replacement;
 * paths longer than VNC_PATH_MAX - 1 are simply not cached.
 *
 * g_vnc_lock guards the table and g_vnc_seq.  Lock order: g_vnc_lock is a leaf;
 * it is never held across a filesystem call or another lock.
 */
#define VNC_SETS 512
#define VNC_WAYS 4
#define VNC_PATH_MAX 216
#define VNC_NOENT 1
#define VNC_NOLINK 2

struct vnc_entry
{
	u_int32_t hash;
	u_int32_t state; /* 0 (empty), VNC_NOENT or VNC_NOLINK */
	char path[VNC_PATH_MAX];
};

static struct spinLock g_vnc_lock = SPIN_LOCK_INITIALIZER;
static struct vnc_entry g_vnc[VNC_SETS][VNC_WAYS];
static u_int8_t g_vnc_victim[VNC_SETS];
/* Bumped by every invalidation.  A lookup that went to the filesystem records it
 * first and inserts its result only if it is unchanged, so a result read before
 * a concurrent namespace change can never be cached after that change. */
static u_int64_t g_vnc_seq;

int sysMkDir(const char *path);

fileDescriptor_t *fdTable = 0x0;

fileDescriptor_t *vfs_fileTable = 0x0;

int sys_fwrite(struct thread *td, struct sys_fwrite_args *uap)
{
	char *t = uap->buf;

	if (uap->fd == 0x0)
	{
		if (g_tty_print != NULL)
			g_tty_print((char *)uap->buf, _current->term);
	}
	else
	{

#ifdef DEBUG_VFS
		kprintf("uap->size: %i, FD: [0x%X], BUF: [0x%X][%c]\n", uap->nbytes, uap->fd, uap->buf, t[0]);
#endif

		fwrite(uap->buf, uap->nbytes, 1, uap->fd->fd);
	}

	td->td_retval[0] = 0x0;

	return (0);
}

/* USER */

void sysFwrite(char *ptr, int size, userFileDescriptor *userFd)
{
	if (userFd == 0x0)
	{
		if (g_tty_print != NULL)
			g_tty_print(ptr, _current->term);
	}
	else
	{
		fwrite(ptr, size, 1, userFd->fd);
	}
	return;
}

int sys_fgetc(struct thread *td, struct sys_fgetc_args *args)
{
	char c;

	if (args->FILE->fd == 0x0)
	{
		/* stdin: check if it has been redirected to a pipe */
		struct file *stdinf = (struct file *)td->o_files[0];
		if (stdinf != 0x0 && stdinf->fd_type == 3)
		{
			/* pipe-backed stdin: block until a byte arrives */
			struct pipeInfo *pFD = (struct pipeInfo *)stdinf->data;
			while (pFD->bCNT == 0)
				sched_yield();
			/* read one byte from the pipe */
			struct pipeBuf *pb = pFD->headPB;
			c = pb->buffer[pb->offset++];
			if (pb->offset >= pb->nbytes)
			{
				pFD->headPB = pb->next;
				kfree(pb->buffer);
				kfree(pb);
				pFD->bCNT--;
			}
			td->td_retval[0] = (unsigned char)c;
			return (0);
		}

		/* TTY-backed stdin: the tty layer blocks until a char is ready (path B
		 * hook); -1 on arches without a TTY layer. */
		if (g_tty_getchar != NULL)
		{
			td->td_retval[0] = g_tty_getchar();
			return (0);
		}
		td->td_retval[0] = -1;
		return (-1);
	}
	else
	{
		c = fgetc(args->FILE->fd);
		td->td_retval[0] = c;
		return (0);
	}
}

/**
 * Fold an absolute path in place: collapse repeated '/', drop "." components
 * and resolve ".." against the previous component ("/" stays "/").  A trailing
 * '/' is kept.  Relative paths are left alone.  The cwd is prefixed verbatim,
 * so without this "cd .." built "/usr/bin/../" and every ".." lookup failed.
 */
static void vfs_canon_path(char *path)
{
	char out[1024];
	size_t o = 0, n;
	const char *p = path;
	int trailing;

	if (path == NULL || path[0] != '/')
		return;
	n = strlen(path);
	trailing = (n > 1 && path[n - 1] == '/');

	out[o++] = '/';
	while (*p != '\0')
	{
		const char *seg;
		size_t len;

		while (*p == '/')
			p++;
		if (*p == '\0')
			break;
		seg = p;
		while (*p != '\0' && *p != '/')
			p++;
		len = (size_t)(p - seg);

		if (len == 1 && seg[0] == '.')
			continue;
		if (len == 2 && seg[0] == '.' && seg[1] == '.')
		{
			/* Back up over the previous component (never above "/"). */
			if (o > 1)
			{
				o--; /* the '/' after the component */
				while (o > 1 && out[o - 1] != '/')
					o--;
			}
			if (*p == '\0')
				trailing = 1;
			continue;
		}
		if (o + len + 2 >= sizeof(out))
			return; /* too long to fold: leave the path as given */
		memcpy(out + o, seg, len);
		o += len;
		out[o++] = '/';
	}
	if (o > 1 && !trailing)
		o--; /* drop the separator after the last component */
	out[o] = '\0';
	memcpy(path, out, o + 1);
}

/**
 * Hash @path (FNV-1a), stopping before a trailing '/' so "/a/b/" and "/a/b" share
 * a slot.
 *
 * @param len  set to the hashed length (the path without its trailing '/').
 * @return the hash.
 */
static u_int32_t vnc_hash(const char *path, size_t *len)
{
	u_int32_t h = 2166136261u;
	size_t n = strlen(path);

	while (n > 1 && path[n - 1] == '/')
		n--;
	for (size_t i = 0; i < n; i++)
		h = (h ^ (u_int8_t)path[i]) * 16777619u;
	*len = n;
	return (h);
}

/**
 * Whether lookups of @fullpath may use the cache: only UbixFS mounts.  devfs and
 * procfs change behind the VFS's back (devices attach, processes come and go),
 * and FAT reports directories as missing to fopen.
 */
static int vnc_cacheable(const struct vfs_mountPoint *mp, const char *fullpath)
{
	return (mp != 0x0 && mp->fs != 0x0 && mp->fs->vfsType == VFS_TYPE_UBIXFS && fullpath[0] == '/' &&
	        strlen(fullpath) < VNC_PATH_MAX);
}

/**
 * Look @fullpath up in the cache.  Takes g_vnc_lock.
 *
 * @return VNC_NOENT, VNC_NOLINK, or 0 if nothing is cached.
 */
static int vnc_lookup(const char *fullpath)
{
	size_t len;
	u_int32_t h = vnc_hash(fullpath, &len);
	struct vnc_entry *set = g_vnc[h % VNC_SETS];
	int state = 0;

	spinLock(&g_vnc_lock);
	for (int w = 0; w < VNC_WAYS; w++)
	{
		if (set[w].state != 0 && set[w].hash == h && strncmp(set[w].path, fullpath, len) == 0 &&
		    set[w].path[len] == '\0')
		{
			state = (int)set[w].state;
			break;
		}
	}
	spinUnlock(&g_vnc_lock);
	return (state);
}

/**
 * Read the invalidation sequence before a filesystem lookup whose result may be
 * cached with vnc_insert.  Takes g_vnc_lock.
 */
static u_int64_t vnc_seq(void)
{
	u_int64_t seq;

	spinLock(&g_vnc_lock);
	seq = g_vnc_seq;
	spinUnlock(&g_vnc_lock);
	return (seq);
}

/**
 * Cache @state for @fullpath, unless the namespace changed since @seq was read
 * (the result may then be stale).  Takes g_vnc_lock.
 */
static void vnc_insert(const char *fullpath, int state, u_int64_t seq)
{
	size_t len;
	u_int32_t h = vnc_hash(fullpath, &len);
	u_int32_t si = h % VNC_SETS;
	struct vnc_entry *set = g_vnc[si];
	struct vnc_entry *e = 0x0;

	spinLock(&g_vnc_lock);
	if (seq == g_vnc_seq)
	{
		for (int w = 0; w < VNC_WAYS && e == 0x0; w++)
			if (set[w].state != 0 && set[w].hash == h && strncmp(set[w].path, fullpath, len) == 0 &&
			    set[w].path[len] == '\0')
				e = &set[w];
		for (int w = 0; w < VNC_WAYS && e == 0x0; w++)
			if (set[w].state == 0)
				e = &set[w];
		if (e == 0x0)
		{
			e = &set[g_vnc_victim[si]];
			g_vnc_victim[si] = (u_int8_t)((g_vnc_victim[si] + 1) % VNC_WAYS);
		}
		memcpy(e->path, fullpath, len);
		e->path[len] = '\0';
		e->hash = h;
		e->state = (u_int32_t)state;
	}
	spinUnlock(&g_vnc_lock);
}

/**
 * Forget @fullpath, and with @subtree everything below it too (a removed or
 * replaced directory).  Call after the filesystem change is complete.  Takes
 * g_vnc_lock.
 */
static void vnc_invalidate(const char *fullpath, int subtree)
{
	size_t len;
	u_int32_t h = vnc_hash(fullpath, &len);
	struct vnc_entry *set = g_vnc[h % VNC_SETS];

	spinLock(&g_vnc_lock);
	g_vnc_seq++;
	for (int w = 0; w < VNC_WAYS; w++)
		if (set[w].state != 0 && set[w].hash == h && strncmp(set[w].path, fullpath, len) == 0 &&
		    set[w].path[len] == '\0')
			set[w].state = 0;
	if (subtree)
	{
		for (int i = 0; i < VNC_SETS; i++)
			for (int w = 0; w < VNC_WAYS; w++)
				if (g_vnc[i][w].state != 0 && strncmp(g_vnc[i][w].path, fullpath, len) == 0 &&
				    (g_vnc[i][w].path[len] == '/' || len == 1))
					g_vnc[i][w].state = 0;
	}
	spinUnlock(&g_vnc_lock);
}

/**
 * Empty the lookup cache.  Called for namespace changes the cache cannot track
 * path by path: rename (it moves whole subtrees) and mount/unmount (they change
 * which filesystem a path reaches).  Takes g_vnc_lock.
 */
void vfs_lookup_cache_flush(void)
{
	spinLock(&g_vnc_lock);
	g_vnc_seq++;
	memset(g_vnc, 0, sizeof(g_vnc));
	spinUnlock(&g_vnc_lock);
}

/**
 * Resolve @path against the cwd into the canonical absolute @out, as every VFS
 * entry point does.
 */
static void vfs_full_path(const char *path, char *out, size_t outsz)
{
	if (path[0] != '/')
		snprintf(out, outsz, "%s%s", _current->oInfo.cwd, path);
	else
		strncpy(out, path, outsz - 1);
	out[outsz - 1] = '\0';
	vfs_canon_path(out);
}

/**
 * Remove the directory @path through its filesystem's vfsRemDir hook.
 *
 * Emptiness is checked by the caller (sys_rmdir); this only reports whether
 * the filesystem removed the entry.
 *
 * @return 0 on success, -EROFS if the filesystem cannot remove directories,
 *         -EIO if the filesystem refused.
 */
static int vfs_rmdir_path(const char *path)
{
	int r;
	char fullpath[1024];
	const char *dir_path = 0x0;
	struct vfs_mountPoint *mp = 0x0;

	if (path[0] != '/')
		snprintf(fullpath, sizeof(fullpath), "%s%s", _current->oInfo.cwd, path);
	else
		strncpy(fullpath, path, sizeof(fullpath) - 1);
	fullpath[sizeof(fullpath) - 1] = '\0';
	vfs_canon_path(fullpath);

	mp = vfs_findMount(fullpath);
	if (mp == 0x0 || mp->fs == 0x0 || mp->fs->vfsRemDir == 0x0)
		return (-EROFS);

	size_t mlen = strlen(mp->mountPoint);
	dir_path = (mlen > 1) ? fullpath + mlen : fullpath;
	if (dir_path[0] == '\0')
		dir_path = "/";

	spinLock(&vfs_io_lock);
	r = mp->fs->vfsRemDir(dir_path, mp);
	spinUnlock(&vfs_io_lock);
	vnc_invalidate(fullpath, 1);
	return (r < 0 ? -EIO : 0);
}

/**
 * Report whether the open directory @dir holds anything besides "." and "..".
 *
 * @return 1 if it has another entry, 0 if empty, -ENOMEM on allocation failure.
 */
static int vfs_dir_has_entries(kDIR_t *dir)
{
	struct kdirent *ent;
	int found = 0;

	ent = kmalloc(sizeof(*ent)); /* ~270 bytes: keep it off the kernel stack (K-10) */
	if (ent == 0x0)
		return (-ENOMEM);
	while (vfs_readdir(dir, ent) == 0)
	{
		if (strcmp(ent->d_name, ".") != 0 && strcmp(ent->d_name, "..") != 0)
		{
			found = 1;
			break;
		}
	}
	kfree(ent);
	return (found);
}

/**
 * mkdir(path, mode): create a directory with permission bits mode & ~umask.
 *
 * The filesystem creates it with its default mode; the requested bits are
 * then applied through vfs_fchmod, as open(O_CREAT) does.  FAT stores no
 * mode, so there the mode is ignored.
 *
 * @return 0, or EFAULT / ENAMETOOLONG / ENOMEM / EEXIST / EIO (td_retval -errno).
 */
int sys_mkdir(struct thread *td, struct sys_mkdir_args *args)
{
	fileDescriptor_t *fd;
	char *kpath;
	int r;

	kpath = (char *)kmalloc(1024);
	if (kpath == NULL)
	{
		td->td_retval[0] = -ENOMEM;
		return (ENOMEM);
	}
	r = copyinstr(args->path, kpath, 1024);
	if (r < 0)
	{
		kfree(kpath);
		r = (r == -EFAULT) ? EFAULT : ENAMETOOLONG;
		td->td_retval[0] = -r;
		return (r);
	}
	/* sysMkDir returns 0 on success, -EEXIST when the path already names
	 * a directory, -EIO on filesystem failure.  busybox's mkdir -p relies
	 * on EEXIST being distinguishable so it can walk through interior
	 * components that already exist. */
	r = sysMkDir(kpath);
	if (r == 0)
	{
		fd = fopen(kpath, "r");
		if (fd != NULL)
		{
			vfs_fchmod(fd, (int)((u_int)args->mode & ~(u_int)_current->cmask & 07777u));
			fclose(fd);
		}
	}
	kfree(kpath);
	td->td_retval[0] = r;
	return (r == 0 ? 0 : -r);
}

int sys_rmdir(struct thread *td, struct sys_rmdir_args *args)
{
	kDIR_t *dir;
	int r;

	if (args->path == 0x0)
	{
		td->td_retval[0] = -EFAULT;
		return (EFAULT);
	}
	/* Probe first: a missing path must return -ENOENT (not a
	 * blanket -1, which musl decodes as EPERM).  vfs_opendir also fails for a
	 * non-directory, which is close enough for the common "no such dir" case. */
	dir = vfs_opendir(args->path);
	if (dir == 0x0)
	{
		td->td_retval[0] = -ENOENT;
		return (ENOENT);
	}
	/* The filesystem refuses a non-empty directory too, but its failure only
	 * says "refused"; check here so the caller gets ENOTEMPTY. */
	r = vfs_dir_has_entries(dir);
	vfs_closedir(dir);
	if (r != 0)
	{
		td->td_retval[0] = (r < 0) ? r : -ENOTEMPTY;
		return (r < 0 ? -r : ENOTEMPTY);
	}
	r = vfs_rmdir_path(args->path);
	td->td_retval[0] = r;
	return (-r);
}

int sys_fseek(struct thread *td, struct sys_fseek_args *args)
{
	// TODO : coredump?
	if (args->FILE == NULL)
	{
		td->td_retval[0] = -1;
		return (-1);
	}

	if (args->FILE->fd == NULL)
	{
		td->td_retval[0] = -1;
		return (-1);
	}

	switch (args->whence)
	{
		case 0:
			args->FILE->fd->offset = args->offset;
			break;
		case 1:
			args->FILE->fd->offset += args->offset;
			break;
		default:
			kprintf("seek-whence: %i", args->whence);
			break;
	}

	td->td_retval[0] = args->FILE->fd->offset & 0xFFFFFFFF;
	return (0);
}

int sys_lseek(struct thread *td, struct sys_lseek_args *args)
{
	struct file *fdd = 0x0;
	fileDescriptor_t *fd = 0x0;
	off_t newpos = 0;

	getfd(td, &fdd, args->fd);

	if (fdd == 0x0)
	{
		td->td_retval[0] = -EBADF;
		return (-1);
	}
	if (fdd->fd == 0x0)
	{
		/* A pipe, socket or terminal: not seekable.  ESPIPE is how callers
		 * (tail, cat, stdio) tell a stream from a file; -1 read as EPERM. */
		td->td_retval[0] = -ESPIPE;
		return (-1);
	}

	fd = fdd->fd;

	switch (args->whence)
	{
		case SEEK_SET:
			fd->offset = args->offset;
			break;
		case SEEK_CUR:
			fd->offset += args->offset;
			break;
		case SEEK_END:
			fd->offset = (off_t)fd->size + args->offset;
			break;
		default:
			kprintf("lseek: unknown whence %d\n", args->whence);
			td->td_retval[0] = -EINVAL;
			return (-1);
	}

	if (fd->offset < 0)
		fd->offset = 0;

	/* LP64: the whole offset goes back in one register.  The old i386 split
	 * into two int32 halves made any offset from 2 GiB to 4 GiB arrive as a
	 * negative value, which libc reads as -errno. */
	newpos = fd->offset;
	td->td_retval[0] = (register_t)newpos;
	return (0);
}

/**
 * sys_ftruncate — POSIX ftruncate(2), FreeBSD ABI syscall 480.
 *
 * Resizes the on-disk file plus the in-kernel tracked size.  Shrinking
 * frees the cluster chain beyond the new length and updates the FAT
 * directory entry; growing produces a sparse-style file (size bumped,
 * gap filled by subsequent writes).
 *
 * Implementation currently calls fat_file_truncate directly via fd->res —
 * UbixOS's only writable filesystem is FAT, and we don't yet have a
 * per-FS truncate hook in the vfs op table.  When a second writable FS
 * lands we should switch to dispatching through the mount's fs vector.
 *
 * @return 0 on success, -EBADF if fd does not refer to an open writable
 *         file, -EINVAL for negative length, -EIO on FS failure.
 */
int sys_ftruncate(struct thread *td, struct sys_ftruncate_args *args)
{
	struct file *fdd = 0x0;
	fileDescriptor_t *fd = 0x0;

	getfd(td, &fdd, args->fd);
	if (fdd == 0x0 || fdd->fd == 0x0)
	{
		td->td_retval[0] = -EBADF;
		return (EBADF);
	}
	fd = fdd->fd;

	if (args->length < 0)
	{
		td->td_retval[0] = -EINVAL;
		return (EINVAL);
	}

	/* FAT: ask the driver to resize the chain.  Other FSes (ufs/ubixfs)
	 * land in the in-memory-only fallback below since they're read-only
	 * for our current workloads. */
	if (fd->res != NULL && fd->mp != NULL && fd->mp->fs != NULL && fd->mp->fs->vfsType == 0xFA)
	{
		if (g_fs_truncate == NULL || g_fs_truncate(fd->res, (u_int32_t)args->length) != 0)
		{
			td->td_retval[0] = -EIO;
			return (EIO);
		}
	}

	fd->size = (u_int32_t)args->length;
	if (fd->offset > args->length)
		fd->offset = args->length;

	td->td_retval[0] = 0;
	return (0);
}

/**
 * sys_umask — POSIX umask(2), FreeBSD ABI syscall 60.
 *
 * Sets the calling process's file-creation mask and returns the old one.  The
 * mask is per process: fork copies it, exec keeps it, and open(O_CREAT) clears
 * its bits from the mode of the file it creates.
 *
 * @param td   calling thread
 * @param args newmask — the new mask (only the 0777 bits are kept)
 * @return 0; td_retval[0] holds the previous mask.
 */
int sys_umask(struct thread *td, struct sys_umask_args *args)
{
	td->td_retval[0] = _current->cmask;
	_current->cmask = (u_int16_t)((u_int)args->newmask & 0777u);
	return (0);
}

/**
 * sys_utimensat — POSIX utimensat(2), FreeBSD ABI syscall 547.
 *
 * Set access + modification times on a file.  UbixOS doesn't track
 * per-file timestamps yet (stat synthesises 1970-01-01 for everything),
 * so the actual set is a no-op for paths that resolve.
 *
 * The path-existence check matters even though we don't store the
 * times — busybox touch calls utimensat first to detect "no such
 * file" and falls back to open(O_CREAT) only when this returns
 * ENOENT.  Returning 0 unconditionally would make touch think the
 * file already existed and skip the create.
 *
 * @return 0 if the path resolves, -ENOENT otherwise.  AT_FDCWD only
 *         today; non-zero fd arguments are not yet supported.
 */
int sys_utimensat(struct thread *td, struct sys_utimensat_args *args)
{
	if (args->path == NULL)
	{
		td->td_retval[0] = -EFAULT;
		return (EFAULT);
	}
	/* Probe existence: open for read.  fopen returns NULL when the
	 * path doesn't resolve — exactly the signal busybox touch needs. */
	fileDescriptor_t *fp = fopen(args->path, "r");
	if (fp == NULL)
	{
		td->td_retval[0] = -ENOENT;
		return (ENOENT);
	}
	fclose(fp);
	td->td_retval[0] = 0;
	return (0);
}

int sys_chdir(struct thread *td, struct sys_chdir_args *args)
{
	char newcwd[1024];
	size_t len;
	kDIR_t *dir = 0x0;

	/* Build the candidate path without touching cwd yet.
	 * Absolute path: use as-is.  Relative path: prepend CWD. */
	if (args->path[0] == '/')
	{
		snprintf(newcwd, sizeof(newcwd), "%s", args->path);
	}
	else
	{
		snprintf(newcwd, sizeof(newcwd), "%s%s", _current->oInfo.cwd, args->path);
	}

	vfs_canon_path(newcwd); /* fold "." / ".." ("cd .." from /usr/bin -> /usr) */

	/* ensure trailing '/' */
	len = strlen(newcwd);
	if (len > 0 && newcwd[len - 1] != '/' && len + 1 < sizeof(newcwd))
	{
		newcwd[len] = '/';
		newcwd[len + 1] = '\0';
	}

	/* Validate the path exists as a directory.  vfs_opendir fails for both a
	 * missing path and a non-directory; report -ENOENT (the common case) rather
	 * than a blanket -1, which musl decodes as EPERM ("Operation not permitted")
	 * instead of "No such file or directory". */
	dir = vfs_opendir(newcwd);
	if (dir == 0x0)
	{
		td->td_retval[0] = -ENOENT;
		return (-ENOENT);
	}
	vfs_closedir(dir);

	memcpy(_current->oInfo.cwd, newcwd, sizeof(newcwd));
	td->td_retval[0] = 0;
	return (0);
}

int sys_fchdir(struct thread *td, struct sys_fchdir_args *args)
{
	int error = 0;
	struct file *fdd = 0x0;
	fileDescriptor_t *fd = 0x0;

	getfd(td, &fdd, args->fd);

	if (fdd == 0x0 || fdd->fd == 0x0)
	{
		td->td_retval[0] = -EBADF; /* bad fd, not a blanket -1 (musl decodes -1 as EPERM) */
		return (-EBADF);
	}

	fd = fdd->fd;

	snprintf(_current->oInfo.cwd, sizeof(_current->oInfo.cwd), "%s", fd->fileName);
	td->td_retval[0] = 0; /* set the result register (bare return left it stale) */
	return (error);
}

/**
 * sys_rename — POSIX rename(2), FreeBSD ABI syscall 128.
 *
 * Same-FS rename only.  Both paths must live under the same mount;
 * cross-mount renames return -EXDEV so userland (mv) falls back to
 * the copy + unlink dance.  FAT uses its native hook (g_fs_rename), a
 * filesystem with a vfsRename (UbixFS) moves the entry, and anything
 * else copies the file and unlinks the source.
 */
int sys_rename(struct thread *td, struct sys_rename_args *args)
{
	char src_full[1024], dst_full[1024];
	const char *src_fs, *dst_fs;
	struct vfs_mountPoint *src_mp, *dst_mp;
	size_t mlen;

	if (args->from == NULL || args->to == NULL)
	{
		td->td_retval[0] = -EFAULT;
		return (EFAULT);
	}

	/* Resolve both paths against CWD if relative. */
	if (args->from[0] != '/')
		snprintf(src_full, sizeof(src_full), "%s%s", _current->oInfo.cwd, args->from);
	else
		strncpy(src_full, args->from, sizeof(src_full) - 1);
	src_full[sizeof(src_full) - 1] = '\0';
	vfs_canon_path(src_full);

	if (args->to[0] != '/')
		snprintf(dst_full, sizeof(dst_full), "%s%s", _current->oInfo.cwd, args->to);
	else
		strncpy(dst_full, args->to, sizeof(dst_full) - 1);
	dst_full[sizeof(dst_full) - 1] = '\0';
	vfs_canon_path(dst_full);

	src_mp = vfs_findMount(src_full);
	dst_mp = vfs_findMount(dst_full);
	if (src_mp == NULL || dst_mp == NULL)
	{
		td->td_retval[0] = -ENOENT;
		return (ENOENT);
	}
	if (src_mp != dst_mp)
	{
		td->td_retval[0] = -EXDEV;
		return (EXDEV);
	}

	/* Strip the mount prefix to hand the FS a relative path. */
	mlen = strlen(src_mp->mountPoint);
	src_fs = (mlen > 1) ? src_full + mlen : src_full;
	dst_fs = (mlen > 1) ? dst_full + mlen : dst_full;
	if (src_fs[0] == '\0')
		src_fs = "/";
	if (dst_fs[0] == '\0')
		dst_fs = "/";

	if (src_mp->fs->vfsType == 0xFA)
	{
		/* FAT has a native rename hook (path B). */
		if (g_fs_rename == NULL || g_fs_rename(src_mp->fsInfo, src_fs, dst_fs) != 0)
		{
			td->td_retval[0] = -EIO;
			return (EIO);
		}
	}
	else if (src_mp->fs->vfsRename != NULL)
	{
		int rc;

		spinLock(&vfs_io_lock);
		rc = src_mp->fs->vfsRename(src_full, dst_full, src_mp);
		spinUnlock(&vfs_io_lock);
		vfs_lookup_cache_flush(); /* a renamed directory moves everything below it */
		if (rc < 0)
		{
			td->td_retval[0] = rc;
			return (-rc);
		}
	}
	else
	{
		/* No rename primitive: copy the file and unlink the source.  Not atomic
		 * and file-only (fopen rejects directories), but rename(2) works for the
		 * common case (build tools, mv's non-EXDEV path).  src/dst are on the
		 * same mount (checked above), so this never crosses devices. */
		fileDescriptor_t *in = fopen(src_full, "rb");
		fileDescriptor_t *out;
		char *buf;
		size_t n;

		if (in == NULL)
		{
			/* Missing source, or a directory (fopen rejects dirs). */
			td->td_retval[0] = -ENOENT;
			return (ENOENT);
		}
		out = fopen(dst_full, "wb");
		if (out == NULL)
		{
			fclose(in);
			td->td_retval[0] = -EIO;
			return (EIO);
		}
		buf = (char *)kmalloc(4096);
		if (buf == NULL)
		{
			fclose(out);
			fclose(in);
			td->td_retval[0] = -ENOMEM;
			return (ENOMEM);
		}
		while ((n = fread(buf, 1, 4096, in)) > 0)
			fwrite(buf, (int)n, 1, out);
		kfree(buf);
		vfs_fchmod(out, in->inode.u.ufs2_i.di_mode); /* keep the mode (e.g. +x) */
		fclose(out);
		fclose(in);

		if (unlink(src_full) < 0)
		{
			td->td_retval[0] = -EIO;
			return (EIO);
		}
	}

	td->td_retval[0] = 0;
	return (0);
}

int sysUnlink(const char *path, int *retVal)
{
	*retVal = 0;
	return (*retVal);
}

int sys_ttyctrl(struct thread *td, struct sys_ttyctrl_args *args)
{
	tty_term *t = _current->term;
	if (t == NULL)
	{
		td->td_retval[0] = -1;
		return (-1);
	}
	switch (args->cmd)
	{
		case TTY_SETRAW:
			t->t_raw = args->val ? 1 : 0;
			break;
		case TTY_SETECHO:
			t->t_echo = args->val ? 1 : 0;
			break;
		default:
			td->td_retval[0] = -1;
			return (-1);
	}
	td->td_retval[0] = 0;
	return (0);
}

/************************************************************************

 Function: void sysFopen();
 Description: Opens A File Descriptor For A User Task
 Notes:

 ************************************************************************/
// void sysFopen(const char *file,char *flags,userFileDescriptor *userFd) {
int sys_fopen(struct thread *td, struct sys_fopen_args *args)
{
	if (args->FILE == NULL)
	{
		kprintf("Error: userFd == NULL, File: %s, Line: %i\n", __FILE__, __LINE__);
		return (-1);
	}

	args->FILE->fd = fopen(args->path, args->mode);
	if (args->FILE->fd != 0x0)
	{
		args->FILE->fdSize = args->FILE->fd->size;
	}
	/* Return */
	return (0);
}

/************************************************************************

 Function: void sysFread();
 Description: Reads SIZE Bytes From The userFd Into DATA
 Notes:

 ************************************************************************/
int sys_fread(struct thread *td, struct sys_fread_args *args)
{

	/* TODO : coredump? */
	if (args->FILE == NULL)
		return (-1);

	if (args->FILE->fd == NULL)
		return (-1);

	td->td_retval[0] = fread(args->ptr, args->size, args->nmemb, args->FILE->fd);
	return (0);
}

/************************************************************************

 Function: void sysFclse();
 Description: Closes A File Descriptor For A User Task
 Notes:

 ************************************************************************/
int sys_fclose(struct thread *td, struct sys_fclose_args *args)
{
	if (args->FILE == NULL)
	{
		return (-1);
	}

	/* Return */
	return (fclose(args->FILE->fd));
}

/* KERNEL */

size_t fread(void *ptr, size_t size, size_t nmemb, fileDescriptor_t *fd)
{
	size_t i = 0x0;

	if (fd == 0x0)
		return (0x0);

	/* A zero-length read reads nothing.  (It used to be bumped to one
	 * element, so read(fd, buf, 0) — sys_read passes the count as nmemb —
	 * stored a byte into the caller's buffer and returned 1.) */
	if (size == 0 || nmemb == 0)
		return (0x0);

	assert(fd);
	assert(fd->mp);
	assert(fd->mp->fs);

	spinLock(&vfs_io_lock); /* serialise FS reads across CPUs (smp-plan M4) */
	i = fd->mp->fs->vfsRead(fd, ptr, fd->offset, size * nmemb);
	if ((ssize_t)i > 0)
		fd->offset += i; /* a failed read (negative) must not move the offset */
	spinUnlock(&vfs_io_lock);

	return (i);
}

/**
 * Positional file read under vfs_io_lock: read @len bytes at absolute file offset
 * @off into @buf, WITHOUT touching fd->offset.
 *
 * The demand-pager (vmm_page_fault) and aarch64 file-backed mmap fault each read a
 * page at a specific offset.  Doing that as "fd->offset = foff; fread(...)" races on
 * SMP: fd->offset is shared mutable state and the assignment sits outside the lock, so
 * two CPUs faulting pages of the same mmap'd file (e.g. a shared library) clobber each
 * other's offset and read the wrong page — the intermittent "not loadable" / wrong
 * data.  Passing the offset explicitly removes the shared scratch entirely; the lock
 * serialises the FS/device access exactly as fread() does.
 *
 * @return bytes read.
 */
size_t vfs_pread_locked(fileDescriptor_t *fd, void *buf, off_t off, size_t len)
{
	size_t i;

	if (fd == 0x0 || fd->mp == 0x0 || fd->mp->fs == 0x0 || fd->mp->fs->vfsRead == 0x0)
		return (0x0);

	spinLock(&vfs_io_lock);
	i = fd->mp->fs->vfsRead(fd, buf, off, len);
	spinUnlock(&vfs_io_lock);

	return (i);
}

size_t fwrite(void *ptr, int size, int nmemb, fileDescriptor_t *fd)
{
	int res = 0x0;
	/*
	 kprintf("fd[0x%X]\m", fd);
	 kprintf("fd->mp[0x%X]\m", fd->mp);
	 kprintf("fd->mp->fs[0x%X]\m", fd->mp->fs);
	 */

	if (fd != 0x0 && fd->mp->fs->vfsWrite != NULL)
	{
		spinLock(&vfs_io_lock); /* serialise FS writes across CPUs (smp-plan M4) */
		/* O_APPEND: every write goes to the current end of file, not just the
		 * first — another writer (or a forked child sharing nothing but the
		 * file) may have grown it since open. */
		if (fd->mode & fileAppend)
			fd->offset = (off_t)fd->size;
		res = fd->mp->fs->vfsWrite(fd, ptr, fd->offset, size * nmemb);
		fd->offset += size * nmemb;
		spinUnlock(&vfs_io_lock);
	}
	return (res);
}

int kern_fseek(fileDescriptor_t *tmpFd, u_int32_t offset, int whence)
{
	switch (whence)
	{
		case 0: /* SEEK_SET */
			tmpFd->offset = offset;
			break;
		case 1: /* SEEK_CUR */
			tmpFd->offset += offset;
			break;
		default:
			kprintf("kern_fseek: unsupported whence %i\n", whence);
			break;
	}
	return (tmpFd->offset);
}

/************************************************************************

 Function: int feof(fileDescriptor_t *fd)
 Description: Check A File Descriptor For EOF And Return Result
 Notes:

 ************************************************************************/
int feof(fileDescriptor_t *fd)
{
	if (fd->status == fdEof)
	{
		return (-1);
	}
	return (0);
}

/************************************************************************

 Function: int fputc(int ch,fileDescriptor_t *fd)
 Description: This Will Write Character To FD
 Notes:

 ************************************************************************/
int fputc(int ch, fileDescriptor_t *fd)
{
	if (fd != 0x0 && fd->mp->fs->vfsWrite != NULL)
	{
		char c = (char)ch;
		spinLock(&vfs_io_lock);
		fd->mp->fs->vfsWrite(fd, &c, fd->offset, 1);
		fd->offset++;
		spinUnlock(&vfs_io_lock);
		return (unsigned char)ch;
	}
	/* Return NULL If FD Is Not Found */
	return (0x0);
}

/************************************************************************

 Function: int fgetc(fileDescriptor_T *fd)
 Description: This Will Return The Next Character In A FD Stream
 Notes:

 ************************************************************************/
int fgetc(fileDescriptor_t *fd)
{
	unsigned char ch = 0x0;
	if (fd != 0x0)
	{
		size_t got;
		spinLock(&vfs_io_lock);
		got = fd->mp->fs->vfsRead(fd, (char *)&ch, fd->offset, 1);
		if (got != 0)
			fd->offset++;
		spinUnlock(&vfs_io_lock);
		if (got == 0)
			return (-1); /* EOF */
		return (int)ch;
	}
	return (-1);
}

/************************************************************************

 Function: fileDescriptor_t *fopen(const char *file,cont char *flags)
 Description: This Will Open A File And Return A File Descriptor
 Notes:

 08/05/02 - Just Started A Rewrite Of This Function Should Work Out Well

 ************************************************************************/

fileDescriptor_t *fopen(const char *file, const char *flags)
{

	int i = 0x0;
	const char *path = 0x0;
	char fileName[1024];
	fileDescriptor_t *tmpFd = 0x0;

	/* Allocate Memory For File Descriptor */
	if ((tmpFd = (fileDescriptor_t *)kmalloc(sizeof(fileDescriptor_t))) == 0x0)
	{
		kprintf("Error: tmpFd == NULL, File: %s, Line: %i\n", __FILE__, __LINE__);
		return (NULL);
	}

	memset(tmpFd, 0x0, sizeof(fileDescriptor_t));

	if (file == 0x0 || file[0] == '\0')
	{
		kfree(tmpFd);
		return (NULL);
	}

	/* Resolve the path against the current working directory: a bare "." is the
	 * cwd, and any other relative path (not starting with '/') is taken relative
	 * to the cwd; absolute paths pass through unchanged.  This mirrors
	 * vfs_opendir/sysMkDir/sys_rename/unlink, which already prepend the cwd —
	 * fopen was the lone VFS entry point that took a relative path verbatim, so a
	 * bare name (e.g. "Makefile") resolved against the mount root instead of the
	 * cwd.  That broke every on-device tool that opens a file by relative name
	 * (ls Makefile, bmake reading ./Makefile, cc foo.c) once the process had
	 * chdir'd out of "/".  cwd is kept with a trailing '/', and at cwd "/" this is
	 * a no-op ("/" + "foo" == "/foo"), so only chdir'd processes change behaviour. */
	if (file[0] == '.' && file[1] == '\0')
	{
		strncpy(fileName, _current->oInfo.cwd, sizeof(fileName) - 1);
	}
	else if (file[0] != '/' && _current != 0x0 && _current->oInfo.cwd[0] != '\0')
	{
		snprintf(fileName, sizeof(fileName), "%s%s", _current->oInfo.cwd, file);
	}
	else
	{
		strncpy(fileName, file, sizeof(fileName) - 1);
	}
	fileName[sizeof(fileName) - 1] = '\0';
	vfs_canon_path(fileName);
	path = fileName;

	/* Find mount by longest POSIX prefix match. */
	tmpFd->mp = vfs_findMount(path);
	if (tmpFd->mp == 0x0)
	{
		kfree(tmpFd);
		return (0x0);
	}

	/* Compute FS-relative path by stripping the mount prefix.
	 * Root mount "/" passes the full path through unchanged. */
	{
		size_t mlen = strlen(tmpFd->mp->mountPoint);
		if (mlen > 1)
		{
			path = fileName + mlen;
			if (path[0] == '\0')
				path = "/";
		}
	}

	if (path[0] == '/')
		strncpy(tmpFd->fileName, path, sizeof(tmpFd->fileName) - 1);
	else
		snprintf(tmpFd->fileName, sizeof(tmpFd->fileName), "/%s", path);
	tmpFd->fileName[sizeof(tmpFd->fileName) - 1] = '\0';

	/* This Will Set Up The Descriptor Modes */
	tmpFd->mode = 0;
	for (i = 0; '\0' != flags[i]; i++)
	{
		switch (flags[i])
		{
			case 'w':
			case 'W':
				/* "w" opens for writing and truncates the file. */
				tmpFd->mode |= fileWrite | fileTrunc;
				break;
			case 'r':
			case 'R':
				tmpFd->mode |= fileRead;
				break;
			case 'b':
			case 'B':
				tmpFd->mode |= fileBinary;
				break;
			case 'a':
			case 'A':
				tmpFd->mode |= fileWrite;
				tmpFd->mode |= fileAppend;
				break;
			case '+':
				/* "r+"/"w+": add read+write without implying truncation; the
				 * base mode char ('w') still carries fileTrunc when present. */
				tmpFd->mode |= fileRead | fileWrite;
				break;
			default:
				kprintf("Invalid mode '%c' for fopen\n", flags[i]);
				break;
		}
	}

	/* A read-only open of a path the lookup cache knows is missing fails
	 * without touching the filesystem (clang's header search probes many). */
	int cacheable = vnc_cacheable(tmpFd->mp, fileName);
	int writing = ((u_int)tmpFd->mode & ((u_int)fileWrite | (u_int)fileTrunc)) != 0u;
	if (cacheable && !writing && vnc_lookup(fileName) == VNC_NOENT)
	{
		kfree(tmpFd);
		return (0x0);
	}
	u_int64_t seq = vnc_seq();

	/* Search For The File.  The lookup reads FS metadata (the UbixFS pool
	 * directory/dataset blocks) through the same non-re-entrant reader as fread,
	 * so serialise it across CPUs too (smp-plan M4). */
	spinLock(&vfs_io_lock);
	int found = (tmpFd->mp->fs->vfsOpenFile(tmpFd->fileName, tmpFd) == 0x1);
	/* A failed open also fails for a dangling symlink; only remember the path as
	 * missing when there is no link there either. */
	int learn_noent = 0;
	if (!found && cacheable && !writing && tmpFd->mp->fs->vfsReadlink != NULL)
	{
		char probe[8];
		learn_noent = (tmpFd->mp->fs->vfsReadlink(fileName, probe, (int)sizeof(probe), tmpFd->mp) < 0);
	}
	spinUnlock(&vfs_io_lock);
	if (writing && cacheable)
		vnc_invalidate(fileName, 0); /* the open may have created the file */
	else if (learn_noent)
		vnc_insert(fileName, VNC_NOENT, seq);
	if (found)
	{
		/* If The File Is Found Then Set Up The Descriptor */

		/* in order to save resources we will allocate the buffer later when it is needed */

		tmpFd->buffer = (char *)kmalloc(4096);

		if (tmpFd->buffer == 0x0)
		{
			kfree(tmpFd);
			kprintf("Error: tmpFd->buffer == NULL, File: %s, Line: %i\n", __FILE__, __LINE__);
			return (0x0);
		}

		/* Set Its Status To Open */
		tmpFd->status = fdOpen;

		/* Initial file offset: append mode ("a") starts at EOF so writes
		 * extend the file; everything else starts at zero.  vfsOpenFile
		 * filled fd->size above.  Only FAT honoured fileAppend internally —
		 * on UbixFS an append-opened fd wrote at offset 0, so every `>>`
		 * redirect overwrote the file head instead of appending. */
		tmpFd->offset = (tmpFd->mode & fileAppend) ? (off_t)tmpFd->size : 0;
		tmpFd->prev = 0x0;

		/* we do not want to be in a spinlock longer than we need to, so
		 it has been moved to here. */
		spinLock(&fdTable_lock);

		/* Increment Number Of Open Files */
		systemVitals->openFiles++;

		tmpFd->next = fdTable;

		if (fdTable != 0x0)
			fdTable->prev = tmpFd;

		fdTable = tmpFd;

		spinUnlock(&fdTable_lock);

		/* Return The FD */
		return (tmpFd);
	}
	else
	{
		kfree(tmpFd);
		return (0x0);
	}

	/* Return NULL */
	return (0x0);
}

/************************************************************************

 Function: int fclose(fileDescriptor_t *fd);
 Description: This Will Close And Free A File Descriptor
 Notes:

 ************************************************************************/
int fclose(fileDescriptor_t *fd)
{
	fileDescriptor_t *tmpFd = 0x0;

	if (fd == 0)
		return (0x0);

	spinLock(&fdTable_lock);

	for (tmpFd = fdTable; tmpFd != 0x0; tmpFd = tmpFd->next)
	{

		if (tmpFd == fd)
		{

			if (fd->dup > 0)
			{
				fd->dup--;
			}
			else
			{
				if (fd->res != 0x0 && fd->mp != 0x0 && fd->mp->fs != 0x0 && fd->mp->fs->vfsClose != 0x0)
					fd->mp->fs->vfsClose(fd->res);

				if (tmpFd->prev)
					tmpFd->prev->next = tmpFd->next;
				if (tmpFd->next)
					tmpFd->next->prev = tmpFd->prev;

				if (tmpFd == fdTable)
					fdTable = tmpFd->next;

				systemVitals->openFiles--;

				spinUnlock(&fdTable_lock);

				if (tmpFd->buffer != NULL)
				{
					kfree(tmpFd->buffer);
				}

				kfree(tmpFd);
				return (0x0);
			}
		}
	}

	spinUnlock(&fdTable_lock);
	return (0x1);
}

/* UBU */

/************************************************************************

 Function: void sysMkDir(const char *path)
 Description: This Will Create A New Directory
 Notes:

 ************************************************************************/
/**
 * sysMkDir — Create a directory at `path`.
 *
 * The previous version split the path into parent + basename and tried to
 * fopen() the parent — but the parent is a directory, not a regular file,
 * so fopen() always failed and the error path fired ("invalid mount point
 * for ...") for every interior component on a "mkdir -p /a/b/c" call.
 *
 * The right shape: resolve the mount via vfs_findMount, build a stack-
 * allocated fileDescriptor_t with just the mount pointer set, and hand
 * the full path off to the filesystem's vfsMakeDir.  FAT's mkdir_fat
 * already splits the path and walks parent_cluster internally, so
 * passing the whole path is what it actually expects.
 */
/**
 * sysMkDir — Create a directory at `path`.
 *
 * Returns 0 on success, -EEXIST if the path already names a directory,
 * -EIO on filesystem failure.  The EEXIST signal matters: busybox's
 * mkdir -p walks the path and tolerates EEXIST for each interior
 * level, so without it "mkdir -p /a/b/c" gets -EIO on "/" or "/tmp"
 * and bails out before ever creating the leaves.
 */
int sysMkDir(const char *path)
{
	char fullpath[1024];
	fileDescriptor_t mkdir_fd;
	kDIR_t *existing;

	/* Resolve relative paths against CWD. */
	if (path[0] != '/')
		snprintf(fullpath, sizeof(fullpath), "%s%s", _current->oInfo.cwd, path);
	else
		strncpy(fullpath, path, sizeof(fullpath) - 1);
	fullpath[sizeof(fullpath) - 1] = '\0';
	vfs_canon_path(fullpath);

	/* busybox mkdir -p passes paths with trailing slashes; fat_dir_mkdir's
	 * basename extraction sees "" and the call fails.  Strip them here,
	 * but leave a bare "/" alone — mkdir_fat's own basename parser also
	 * strips trailing slashes defensively, but doing it here keeps the
	 * EEXIST probe below working off the canonical form. */
	{
		size_t n = strlen(fullpath);
		while (n > 1 && fullpath[n - 1] == '/')
			fullpath[--n] = '\0';
	}

	/* If the path already names a directory, report EEXIST and skip the
	 * actual create — keeps fat_dir_create_entry from silently writing a
	 * duplicate directory entry, and lets mkdir -p walk through existing
	 * interior components. */
	existing = vfs_opendir(fullpath);
	if (existing != NULL)
	{
		vfs_closedir(existing);
		return (-EEXIST);
	}

	struct vfs_mountPoint *mp = vfs_findMount(fullpath);
	if (mp == NULL || mp->fs == NULL)
	{
		klog(KLOG_ERR, "sysMkDir: no mount for %s", fullpath);
		return (-EIO);
	}
	if (mp->fs->vfsMakeDir == NULL)
	{
		klog(KLOG_ERR, "sysMkDir: %s: filesystem does not support mkdir", fullpath);
		return (-EIO);
	}

	memset(&mkdir_fd, 0, sizeof(mkdir_fd));
	mkdir_fd.mp = mp;
	spinLock(&vfs_io_lock);
	int rc = mp->fs->vfsMakeDir(fullpath, &mkdir_fd);
	spinUnlock(&vfs_io_lock);
	vnc_invalidate(fullpath, 0);
	if (rc != 0)
		return (-EIO);
	return (0);
}

/************************************************************************

 Function: int unlink(const char *node)
 Description: This will unlink a file
 Notes:

 ************************************************************************/

int unlink(const char *node)
{
	char fullpath[1024];
	const char *fs_path = 0x0;
	struct vfs_mountPoint *mp = 0x0;

	if (node == NULL || node[0] == '\0')
		return (-EINVAL);

	if (node[0] != '/')
		snprintf(fullpath, sizeof(fullpath), "%s%s", _current->oInfo.cwd, node);
	else
		strncpy(fullpath, node, sizeof(fullpath) - 1);
	fullpath[sizeof(fullpath) - 1] = '\0';
	vfs_canon_path(fullpath);

	mp = vfs_findMount(fullpath);
	if (mp == 0x0)
		return (-ENOENT);

	size_t mlen = strlen(mp->mountPoint);
	fs_path = (mlen > 1) ? fullpath + mlen : fullpath;
	if (fs_path[0] == '\0')
		fs_path = "/";

	if (mp->fs->vfsUnlink == NULL)
	{
		klog(KLOG_ERR, "unlink: filesystem does not support unlink for %s", fs_path);
		return (-ENOSYS);
	}
	/* Distinguish "no such file" from other failures so rm reports a
	 * sensible errno.  Probe with fopen first — FAT's unlink path
	 * collapses both cases to -1, and busybox rm wants to see ENOENT
	 * specifically for the "cannot remove '...': No such file" message. */
	{
		fileDescriptor_t *probe = fopen(fullpath, "r");
		if (probe == NULL)
			return (-ENOENT);
		fclose(probe);
	}
	/* Propagate the FS result — callers like mv's copy+unlink fallback
	 * and rm need to know whether the entry actually went away. */
	spinLock(&vfs_io_lock);
	int urc = mp->fs->vfsUnlink(fs_path, mp);
	spinUnlock(&vfs_io_lock);
	vnc_invalidate(fullpath, 1); /* a removed directory takes its subtree with it */
	if (urc != 0)
		return (-EIO);

	return (0);
}

/**
 * Create @linkpath as a symbolic link containing @target.  Routes to the
 * filesystem's vfsSymlink op (full path, like vfsMakeDir).
 *
 * @return 0 on success, -errno on failure.
 */
int vfs_symlink(const char *target, const char *linkpath)
{
	char fullpath[1024];
	struct vfs_mountPoint *mp = 0x0;

	if (target == NULL || linkpath == NULL || linkpath[0] == '\0')
		return (-EINVAL);

	if (linkpath[0] != '/')
		snprintf(fullpath, sizeof(fullpath), "%s%s", _current->oInfo.cwd, linkpath);
	else
		strncpy(fullpath, linkpath, sizeof(fullpath) - 1);
	fullpath[sizeof(fullpath) - 1] = '\0';
	vfs_canon_path(fullpath);

	mp = vfs_findMount(fullpath);
	if (mp == 0x0 || mp->fs == 0x0)
		return (-ENOENT);
	if (mp->fs->vfsSymlink == NULL)
		return (-ENOSYS);

	spinLock(&vfs_io_lock);
	int rc = mp->fs->vfsSymlink(target, fullpath, mp);
	spinUnlock(&vfs_io_lock);
	vnc_invalidate(fullpath, 0);
	return (rc == 0) ? 0 : -EIO;
}

/**
 * Read the target of the symlink at @path into @buf (not NUL-terminated).
 *
 * When @path is not a symlink, tell "nothing there" from "not a link", as
 * readlink(2) must: musl's realpath() treats EINVAL as "use the component as it
 * is" and gives up on any other errno.  Both answers are remembered in the
 * lookup cache, because realpath() asks again for every component of every path
 * it resolves.
 *
 * @return the target length on success; -EINVAL if @path exists and is not a
 *         symlink; -ENOENT if nothing exists at @path.
 */
int vfs_readlink(const char *path, char *buf, int bufsz)
{
	char fullpath[1024];
	struct vfs_mountPoint *mp = 0x0;
	fileDescriptor_t *fd;
	kDIR_t *dir;
	u_int64_t seq;
	int cacheable;
	int exists = 0;

	if (path == NULL || path[0] == '\0' || buf == NULL || bufsz <= 0)
		return (-EINVAL);

	vfs_full_path(path, fullpath, sizeof(fullpath));

	mp = vfs_findMount(fullpath);
	if (mp == 0x0 || mp->fs == 0x0)
		return (-ENOENT);

	cacheable = vnc_cacheable(mp, fullpath);
	if (cacheable)
	{
		int state = vnc_lookup(fullpath);
		if (state == VNC_NOENT)
			return (-ENOENT);
		if (state == VNC_NOLINK)
			return (-EINVAL);
	}
	seq = vnc_seq();

	if (mp->fs->vfsReadlink != NULL)
	{
		spinLock(&vfs_io_lock);
		int rc = mp->fs->vfsReadlink(fullpath, buf, bufsz, mp);
		spinUnlock(&vfs_io_lock);
		if (rc >= 0)
			return (rc);
	}

	/* Not a symlink, or nothing there.  fopen rejects directories on some
	 * filesystems, so fall back to vfs_opendir. */
	fd = fopen(fullpath, "rb");
	if (fd != 0x0)
	{
		fclose(fd);
		exists = 1;
	}
	else if ((dir = vfs_opendir(fullpath)) != 0x0)
	{
		vfs_closedir(dir);
		exists = 1;
	}
	if (cacheable)
		vnc_insert(fullpath, exists ? VNC_NOLINK : VNC_NOENT, seq);
	return (exists ? -EINVAL : -ENOENT);
}

/**
 * Set the permission bits of the open file @fd to @mode & 07777.  A filesystem
 * that stores no permission bits (FAT, devfs) has no vfsChmod; that succeeds
 * and changes nothing, as chmod always did there.
 *
 * @return 0 on success, -EBADF for a non-file descriptor, -EROFS if the
 *         filesystem refused (e.g. a read-only mount).
 */
int vfs_fchmod(fileDescriptor_t *fd, int mode)
{
	int rc;

	if (fd == 0x0 || fd->mp == 0x0 || fd->mp->fs == 0x0)
		return (-EBADF);
	if (fd->mp->fs->vfsChmod == NULL || fd->res == 0x0)
		return (0);

	spinLock(&vfs_io_lock);
	rc = fd->mp->fs->vfsChmod(fd->res, mode);
	spinUnlock(&vfs_io_lock);
	if (rc < 0)
		return (-EROFS);
	/* stat on this descriptor reads the cached inode (sys/fs/vfs/stat.c). */
	fd->inode.u.ufs2_i.di_mode =
	    (u_int16_t)(((u_int)fd->inode.u.ufs2_i.di_mode & ~07777u) | ((u_int)mode & 07777u));
	return (0);
}

kDIR_t *vfs_opendir(const char *path)
{
	char fileName[1024];
	const char *dirPath = 0x0;
	struct vfs_mountPoint *mp = 0x0;
	kDIR_t *dir = 0x0;

	if (path == 0x0 || path[0] == '\0')
		return (0x0);

	/* Resolve relative paths (including '.') against CWD. */
	if (path[0] != '/')
	{
		snprintf(fileName,
		         sizeof(fileName),
		         "%s%s",
		         _current->oInfo.cwd,
		         (path[0] == '.' && path[1] == '\0') ? "" : path);
	}
	else
	{
		strncpy(fileName, path, sizeof(fileName) - 1);
	}
	fileName[sizeof(fileName) - 1] = '\0';
	vfs_canon_path(fileName);

	/* Find mount by longest POSIX prefix match. */
	mp = vfs_findMount(fileName);
	if (mp == 0x0)
		return (0x0);
	if (vnc_cacheable(mp, fileName) && vnc_lookup(fileName) == VNC_NOENT)
		return (0x0);

	/* Strip mount prefix for the FS-relative path. */
	{
		size_t mlen = strlen(mp->mountPoint);
		dirPath = (mlen > 1) ? fileName + mlen : fileName;
		if (dirPath[0] == '\0')
			dirPath = "/";
	}

	if (dirPath[0] != '/')
	{
		char tmp[1024];
		snprintf(tmp, sizeof(tmp), "/%s", dirPath);
		strncpy(fileName, tmp, sizeof(fileName) - 1);
		fileName[sizeof(fileName) - 1] = '\0';
		vfs_canon_path(fileName);
		dirPath = fileName;
	}

	if (mp == 0x0 || mp->fs->vfsOpenDir == 0x0)
		return (0x0);

	dir = (kDIR_t *)kmalloc(sizeof(kDIR_t));
	if (dir == 0x0)
		return (0x0);

	memset(dir, 0x0, sizeof(kDIR_t));
	dir->refs = 1;
	dir->mp = mp;

	/* Directory metadata hits the same non-re-entrant pool reader as fread/fopen, so
	 * serialise it across CPUs under vfs_io_lock too — otherwise a concurrent exec's
	 * lookup races a readdir and corrupts the reader (the intermittent boot-time
	 * "cannot load interp" failure). */
	spinLock(&vfs_io_lock);
	int opened = (mp->fs->vfsOpenDir(dirPath, dir) == 0x1);
	spinUnlock(&vfs_io_lock);
	if (!opened)
	{
		kfree(dir);
		return (0x0);
	}

	return (dir);
}

int vfs_readdir(kDIR_t *dir, struct kdirent *ent)
{
	int ret;

	if (dir == 0x0 || ent == 0x0 || dir->mp == 0x0 || dir->mp->fs->vfsReadDir == 0x0)
		return (-1);
	spinLock(&vfs_io_lock);
	ret = dir->mp->fs->vfsReadDir(dir, ent);
	spinUnlock(&vfs_io_lock);
	return (ret);
}

/**
 * Take another reference on a directory handle, for an fd that fork or dup
 * copies: both copies then share it, and vfs_closedir frees it on the last
 * close.  Without this the child and parent each freed the same handle (a
 * kfree double-free once exit began closing directory fds).
 *
 * @param dir the handle (NULL is ignored)
 */
void vfs_dir_ref(kDIR_t *dir)
{
	if (dir != 0x0)
		__atomic_add_fetch(&dir->refs, 1, __ATOMIC_ACQ_REL);
}

/**
 * Drop a reference on a directory handle; the last one closes it in the
 * filesystem and frees it.
 *
 * @param dir the handle
 * @return the filesystem's close result, 0 if other references remain, or -1
 *         for a NULL handle
 */
int vfs_closedir(kDIR_t *dir)
{
	int ret = 0;
	if (dir == 0x0)
		return (-1);
	if (__atomic_sub_fetch(&dir->refs, 1, __ATOMIC_ACQ_REL) > 0)
		return (0);
	if (dir->mp != 0x0 && dir->mp->fs->vfsCloseDir != 0x0)
	{
		spinLock(&vfs_io_lock);
		ret = dir->mp->fs->vfsCloseDir(dir);
		spinUnlock(&vfs_io_lock);
	}
	kfree(dir);
	return (ret);
}

int sys_opendir(struct thread *td, struct sys_opendir_args *args)
{
	kDIR_t *kdir = vfs_opendir(args->path);
	args->dir->dd_handle = kdir;
	td->td_retval[0] = (kdir == 0x0) ? -1 : 0;
	return (0);
}

int sys_readdir(struct thread *td, struct sys_readdir_args *args)
{
	if (args->dir == 0x0 || args->dir->dd_handle == 0x0)
	{
		td->td_retval[0] = -1;
		return (0);
	}
	td->td_retval[0] = vfs_readdir(args->dir->dd_handle, &args->dir->dd_ent);
	return (0);
}

int sys_closedir(struct thread *td, struct sys_closedir_args *args)
{
	if (args->dir == 0x0 || args->dir->dd_handle == 0x0)
	{
		td->td_retval[0] = -1;
		return (0);
	}
	td->td_retval[0] = vfs_closedir(args->dir->dd_handle);
	args->dir->dd_handle = 0x0;
	return (0);
}
