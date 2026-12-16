#!/bin/python3

# When a file's pending writes reach their limit, the blocks from the first
# one whose data isn't complete stay pending. The data is still right when:
# 1. the file is read meanwhile (which writes everything);
# 2. it is renamed and gets utimens meanwhile, and the handle goes on writing;
# 3. pending writes overlap, also across where the held blocks start (a
#    later write wins);
# 4. an existing file gets scattered writes inside its data, and out-of-order
#    ones past its end, where the block with the old end is completed last
#    (the held blocks start inside the old data);
# 5. a file is written backwards (too much would stay pending: everything is
#    written).
# Every case but 1, 2 and 5 stores each block once; there, what is written
# before a block is complete is stored again. Everything reads back the same
# after a remount.
# 500-byte writes reach the count limit (10240) within a few MB, and don't
# line up with the 1 MB blocks of these files.

import bucseTests
import os
import random


bucseTests.parseArgs()
bucseTests.mountDirs()

mnt = "test_%d" % bucseTests.pid
holder = bucseTests.FileHolder()
expected = {}
SIZE = 6 * 1024 * 1024
MB = 1024 * 1024


def path(name):
    return "%s/%s" % (mnt, name)


# writes (offset, bytes) to a handle and to the expected content
def write(fd, name, writes):
    content = expected.setdefault(name, bytearray())
    for offset, data in writes:
        if len(content) < offset + len(data):
            content.extend(bytes(offset + len(data) - len(content)))
        content[offset:offset + len(data)] = data
    holder.pwriteMany(fd, writes)


def readBack(name):
    with open(path(name), "rb") as f:
        assert f.read() == expected[name], name


def openNew(name):
    return holder.open(path(name), os.O_CREAT | os.O_RDWR, 0o644)


def writeExisting(name, data):
    with open(path(name), "wb") as f:
        f.write(data)
    expected[name] = bytearray(data)


# 1., 2.: the first 11000 writes reach the limit, the rest come after
def renameAndUtime():
    os.rename(path("2"), path("2 renamed"))
    expected["2 renamed"] = expected.pop("2")
    os.utime(path("2 renamed"), ns=(1, 1))


# the limit stores 4 blocks; the read or utimens then stores the 5th and the
# 6th, which isn't complete yet, and the close stores the 6th again
for name, newName, between in [
        ("1", "1", lambda: readBack("1")),
        ("2", "2 renamed", renameAndUtime)]:
    writes = bucseTests.outOfOrderWrites(random.randbytes(SIZE), 0, SIZE, 500, 64)
    before = bucseTests.storageSizes()
    fd = openNew(name)
    write(fd, name, writes[:11000])
    between()
    write(fd, newName, writes[11000:])
    holder.close(fd)
    bucseTests.checkNewBlocks(before, 7, SIZE, name, extra=MB)

# 3.
data = random.randbytes(SIZE)
junk = [(o, random.randbytes(700)) for o in range(4 * MB - 3500, 4 * MB + 3500, 700)]
junk += [(o, random.randbytes(700)) for o in range(5 * MB - 3500, 5 * MB + 3500, 700)]
before = bucseTests.storageSizes()
fd = openNew("3")
write(fd, "3", junk + bucseTests.outOfOrderWrites(data, 0, SIZE, 500, 64))
holder.close(fd)
bucseTests.checkNewBlocks(before, 6, SIZE, "3")
assert expected["3"] == data

# 4. 1 MB blocks, the last one 100 bytes long; the limit is reached at about
# 5 MB
writeExisting("4", random.randbytes(4 * MB + 100))
before = bucseTests.storageSizes()
fd = holder.open(path("4"), os.O_RDWR)
data = random.randbytes(SIZE)
inside = [(o, data[o:o + 500]) for o in (random.randrange(4 * MB - 500) for _ in range(8000))]
past = bucseTests.outOfOrderWrites(data, 4 * MB + 100, SIZE, 500, 64)
write(fd, "4", inside + past[50:] + past[:50])
holder.close(fd)
# the inside writes change every old block, so all 6 are stored
bucseTests.checkNewBlocks(before, 6, SIZE, "4")

# 5. the limit is reached with about 1.1 MB still to write: everything is
# stored, and the close stores the first 2 blocks again
data = random.randbytes(SIZE)
before = bucseTests.storageSizes()
fd = openNew("5")
write(fd, "5", [(o, data[o:o + 500]) for o in reversed(range(0, SIZE, 500))])
holder.close(fd)
bucseTests.checkNewBlocks(before, 8, SIZE, "5", extra=2 * MB)
assert expected["5"] == data

holder.stop()


def check():
    assert sorted(os.listdir(mnt)) == sorted(expected), sorted(os.listdir(mnt))
    for name in expected:
        readBack(name)


check()
bucseTests.remount()
check()

bucseTests.testCleanup()
