#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <errno.h>
#include <sys/statvfs.h>

#include "../log.h"
#include "../destinations/dest.h"

#include "statfs.h"

extern Destination *destination;

// reported when the destination can't tell its free space: 1 PiB, so that
// programs that check the free space before writing don't refuse to
#define UNKNOWN_BLOCK_SIZE 4096
#define UNKNOWN_BLOCKS ((fsblkcnt_t)1 << 38)

// The space of the destination's filesystem, without the encryption overhead.
// Doesn't use the tree, so it doesn't take bucseMutex.
int bucse_statfs(const char *path, struct statvfs *stbuf)
{
	(void) path;

	memset(stbuf, 0, sizeof(struct statvfs));
	int res = destination->statfs(stbuf);
	if (res == DEST_STATFS_UNKNOWN) {
		memset(stbuf, 0, sizeof(struct statvfs));
		stbuf->f_bsize = UNKNOWN_BLOCK_SIZE;
		stbuf->f_frsize = UNKNOWN_BLOCK_SIZE;
		stbuf->f_blocks = UNKNOWN_BLOCKS;
		stbuf->f_bfree = UNKNOWN_BLOCKS;
		stbuf->f_bavail = UNKNOWN_BLOCKS;
		stbuf->f_namemax = 255;
		return 0;
	}
	if (res != 0) {
		logPrintf(LOG_ERROR, "bucse_statfs: the destination failed: %d\n", res);
		return -EIO;
	}
	return 0;
}
