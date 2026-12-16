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

static unsigned reservePercent;
static uint64_t reserveBytes;

// one decimal number, with an optional suffix; *end is after it
static int parseNumber(const char *text, uint64_t *value, const char **end)
{
	uint64_t v = 0;
	const char *p = text;
	if (*p < '0' || *p > '9') {
		return 1;
	}
	for (; *p >= '0' && *p <= '9'; p++) {
		if (v > (UINT64_MAX - 9) / 10) {
			return 1;
		}
		v = v * 10 + (uint64_t)(*p - '0');
	}
	*value = v;
	*end = p;
	return 0;
}

int parseSpaceReserve(const char *text, unsigned *percent, uint64_t *bytes)
{
	int havePercent = 0, haveBytes = 0;
	const char *p = text;
	*percent = 0;
	*bytes = 0;
	for (;;) {
		uint64_t v;
		if (parseNumber(p, &v, &p) != 0) {
			return 1;
		}
		if (*p == '%') {
			if (havePercent || haveBytes || v > 50) {
				return 1;
			}
			havePercent = 1;
			*percent = (unsigned)v;
			p++;
		} else {
			int shift = 0;
			switch (*p) {
			case 'K': shift = 10; p++; break;
			case 'M': shift = 20; p++; break;
			case 'G': shift = 30; p++; break;
			case 'T': shift = 40; p++; break;
			}
			if (haveBytes || (shift && v > (UINT64_MAX >> shift))) {
				return 1;
			}
			haveBytes = 1;
			*bytes = v << shift;
		}
		if (*p == '\0') {
			return 0;
		}
		if (*p != '+') {
			return 1;
		}
		p++;
	}
}

void setSpaceReserve(unsigned percent, uint64_t bytes)
{
	reservePercent = percent;
	reserveBytes = bytes;
}

// Reports the reserve as used: removed from the free and available blocks.
static void applySpaceReserve(struct statvfs *stbuf)
{
	if ((reservePercent == 0 && reserveBytes == 0) || stbuf->f_frsize == 0) {
		return;
	}
	// percent of the blocks (exact up to 2^57 blocks), then bytes as blocks,
	// rounded up
	uint64_t blocks = stbuf->f_blocks;
	uint64_t reserve = blocks / 100 * reservePercent
		+ (blocks % 100 * reservePercent + 99) / 100;
	uint64_t extra = reserveBytes / stbuf->f_frsize
		+ (reserveBytes % stbuf->f_frsize != 0);
	reserve = reserve > UINT64_MAX - extra ? UINT64_MAX : reserve + extra;
	stbuf->f_bfree = stbuf->f_bfree > reserve ? stbuf->f_bfree - reserve : 0;
	stbuf->f_bavail = stbuf->f_bavail > reserve ? stbuf->f_bavail - reserve : 0;
}

// The space of the destination's filesystem, without the encryption overhead,
// less the reserve (-o space_reserve). Doesn't use the tree, so it doesn't
// take bucseMutex.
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
	applySpaceReserve(stbuf);
	return 0;
}
