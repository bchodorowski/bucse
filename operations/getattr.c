#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fuse.h>
#include <pthread.h>

#include "../dynarray.h"
#include "../filesystem.h"
#include "../actions.h"
#include "../log.h"
#include "../conf.h"

#include "operations.h"
#include "getattr.h"

extern uid_t cachedUid;
extern gid_t cachedGid;

static struct timespec toTimespec(int64_t t)
{
	struct timespec ts;
	ts.tv_sec = t / 1000000000L;
	ts.tv_nsec = t % 1000000000L;
	// a time before the epoch: tv_nsec must not be negative
	if (ts.tv_nsec < 0) {
		ts.tv_sec--;
		ts.tv_nsec += 1000000000L;
	}
	return ts;
}

// for files and directories alike
static mode_t permissions()
{
	return confIsReadOnly() ? 0555 : 0755;
}

static void fillDirStat(struct stat *stbuf, FilesystemDir *dir, nlink_t nlink)
{
	stbuf->st_mode = S_IFDIR | permissions();
	stbuf->st_nlink = nlink;
	stbuf->st_atim = toTimespec(dir->atime);
	stbuf->st_mtim = toTimespec(dir->mtime);
	stbuf->st_ctim = toTimespec(dir->mtime);
	stbuf->st_uid = cachedUid;
	stbuf->st_gid = cachedGid;
}

static void fillFileStat(struct stat *stbuf, FilesystemFile *file)
{
	// pending writes aren't flushed here: anything that stats a file while
	// it's being written (ls -l, a file manager, the kernel itself) would
	// flush it, and every flush rewrites the partial block at the end. They
	// are shown instead: the size they extend the file to, and the time of
	// the last one.
	size_t size = (file->dirtyFlags & DirtyFlagPendingTrunc)
		? file->truncSize
		: file->size;
	int64_t mtime = file->mtime;
	if (file->dirtyFlags & DirtyFlagPendingWrite) {
		for (int i = 0; i < file->pendingWrites.len; i++) {
			PendingWrite* pw = file->pendingWrites.objects[i];
			if (size < (size_t)pw->offset + pw->size) {
				size = (size_t)pw->offset + pw->size;
			}
		}
		mtime = file->pendingWriteMtime;
	}

	stbuf->st_mode = S_IFREG | permissions();
	stbuf->st_nlink = 1;
	stbuf->st_size = size;
	// for du: the logical size in 512-byte units, not the space in the repository
	stbuf->st_blocks = (size + 511) / 512;
	stbuf->st_atim = toTimespec(file->atime);
	stbuf->st_mtim = toTimespec(mtime);
	stbuf->st_ctim = toTimespec(mtime);
	stbuf->st_uid = cachedUid;
	stbuf->st_gid = cachedGid;
}

static int bucse_getattr(const char *path, struct stat *stbuf, struct fuse_file_info *fi)
{
	(void) fi;

	memset(stbuf, 0, sizeof(struct stat));
	if (path != NULL && strcmp(path, "/") == 0) {
		fillDirStat(stbuf, root, 2);
		return 0;
	}

	FilesystemDir *containingDir;
	const char *name;
	int res = lookupPath(path, &containingDir, &name);
	if (res != 0) {
		return res;
	}
	FilesystemFile *file = findFile(containingDir, name);
	if (file) {
		fillFileStat(stbuf, file);
		return 0;
	}
	FilesystemDir *dir = findDir(containingDir, name);
	if (dir) {
		fillDirStat(stbuf, dir, 1);
		return 0;
	}
	return -ENOENT;
}

int bucse_getattr_guarded(const char *path, struct stat *stbuf, struct fuse_file_info *fi)
{
	pthread_mutex_lock(&bucseMutex);
	int result = bucse_getattr(path, stbuf, fi);
	pthread_mutex_unlock(&bucseMutex);
	return result;
}

