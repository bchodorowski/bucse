#!/bin/python3

# Big files whose pending writes reach the size limit (128 MB) while they are
# written; each block is stored once:
# 1. a copy as Windows Explorer makes it through WSL: the size (1.5 GB, 128 MB
#    blocks) is set on a second handle first, then 1 MB pieces arrive out of
#    order; nothing is stored for the size, and the blocks are complete only
#    some time after the limit is reached;
# 2. a file written sequentially in pieces that don't line up with its 32 MB
#    blocks (as cp or dd write): the partial block at the end of each flush
#    isn't stored and then stored again.
# Both read back the same after a remount.
# The test writes directly, not through bucseTests.FileHolder (too slow for
# this much data), so it starts no subprocess while a file is open.

import bucseTests
import os
import random


bucseTests.parseArgs()

MB = 1024 * 1024
SIZE1 = 1500 * MB
SIZE2 = 600 * MB
bucseTests.requireFreeSpace(0, SIZE1 + SIZE2 + 100 * MB)

bucseTests.mountDirs()

mnt = "test_%d" % bucseTests.pid
seed = random.randrange(1 << 30)
local = bucseTests.parseSshRepoPath() is None


pieceCache = {}


# the data at offset (a multiple of MB), size bytes, the same every time
def piece(file, offset, size):
    key = (file, offset // MB)
    if key not in pieceCache:
        pieceCache.clear()
        pieceCache[key] = random.Random("%d %d %d" % (seed, file, offset // MB)).randbytes(MB)
    return pieceCache[key][:size]


def check(file, path, size):
    assert os.stat(path).st_size == size, path
    with open(path, "rb") as f:
        for offset in range(0, size, MB):
            assert f.read(MB) == piece(file, offset, min(MB, size - offset)), (path, offset)


# 1. windows of 8 MB, from 3 MB on, so that they don't line up with the blocks
path1 = "%s/copied" % mnt
before = bucseTests.storageSizes()
a = os.open(path1, os.O_CREAT | os.O_RDWR, 0o644)
b = os.open(path1, os.O_WRONLY)
os.ftruncate(b, SIZE1)
os.close(b)
if local:
    bucseTests.checkNewBlocks(before, 0, 0, "size set")
offsets = list(range(0, 3 * MB, MB))
for windowStart in range(3 * MB, SIZE1, 8 * MB):
    window = list(range(windowStart, min(windowStart + 8 * MB, SIZE1), MB))
    random.shuffle(window)
    offsets += window
for offset in offsets:
    os.pwrite(a, piece(1, offset, MB), offset)
os.close(a)
# 11 blocks of 128 MB and one of 92 MB
bucseTests.checkNewBlocks(before, 12, SIZE1, "copied")

# 2. 32 MB blocks (the size at the first flush is 128 MB), 19 of them
path2 = "%s/sequential" % mnt
before = bucseTests.storageSizes()
fd = os.open(path2, os.O_CREAT | os.O_WRONLY, 0o644)
offset = 0
while offset < SIZE2:
    data = piece(2, offset - offset % MB, MB)[offset % MB:]
    data = data[:min(65000, SIZE2 - offset)]
    os.pwrite(fd, data, offset)
    offset += len(data)
os.close(fd)
bucseTests.checkNewBlocks(before, 19, SIZE2, "sequential")

check(1, path1, SIZE1)
check(2, path2, SIZE2)
bucseTests.remount()
check(1, path1, SIZE1)
check(2, path2, SIZE2)

bucseTests.testCleanup()
