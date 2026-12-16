#!/bin/python3

# A copy as Windows Explorer makes it through WSL: the file's size is set on a
# second handle, which is closed while the first one is still open, and the
# data then arrives out of order. The size isn't stored as zeroes first,
# each block is stored once, and the file reads back the same, also after a
# remount.

import bucseTests
import os
import random


bucseTests.parseArgs()
bucseTests.mountDirs()

mnt = "test_%d" % bucseTests.pid
holder = bucseTests.FileHolder()

# 1 MiB blocks; 500-byte writes don't line up with them, and are enough for
# the pending writes' count limit (10240) to flush the file while it is
# written
SIZE = 6 * 1024 * 1024
BLOCKS = 6
data = random.randbytes(SIZE)
path = "%s/copied" % mnt

actionsBefore = set(bucseTests.listRepoDir("actions"))
storageBefore = bucseTests.storageSizes()

a = holder.open(path, os.O_CREAT | os.O_RDWR, 0o644)
b = holder.open(path, os.O_WRONLY)
holder.ftruncate(b, SIZE)
holder.close(b)

assert os.stat(path).st_size == SIZE
assert set(bucseTests.listRepoDir("actions")) == actionsBefore, "an action was written for the size"
bucseTests.checkNewBlocks(storageBefore, 0, 0, "size set")


def newActions():
    return len(set(bucseTests.listRepoDir("actions")) - actionsBefore)


# the count limit is reached at about 5 MB: the blocks before the one being
# written are complete and stored, the rest stays pending
holder.pwriteMany(a, bucseTests.outOfOrderWrites(data, 0, SIZE, 500, 64))
assert newActions() == 1, "while writing: %d actions" % newActions()
bucseTests.checkNewBlocks(storageBefore, 4, 4 * 1024 * 1024, "while writing")

holder.close(a)
assert newActions() == 2, "after closing: %d actions" % newActions()
bucseTests.checkNewBlocks(storageBefore, BLOCKS, SIZE, "after closing")


def check():
    assert os.stat(path).st_size == SIZE
    with open(path, "rb") as f:
        assert f.read() == data, "different content"


check()
bucseTests.remount()
check()

holder.stop()
bucseTests.testCleanup()
