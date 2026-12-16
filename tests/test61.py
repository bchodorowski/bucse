#!/bin/python3

# While another handle that can write is open, closing a handle leaves a
# pending create or extending truncate to it (so that a size set before the
# data is written isn't stored as zeroes). Everything else is still written
# when it was before:
# 1. the last handle's close writes the create and the size;
# 2. writes are written when their handle is closed;
# 3. ... also when a read-only handle is closed;
# 4. truncate() by path is written at once;
# 5. handles are counted again from 0 once all are closed;
# 6. a rename keeps the count of the file's handles: 6a. to a new name,
#    6b. over an existing file, 6c. exchanged with another file;
# 7. a size set again before the data is written isn't stored either;
# 8. a shrink followed by an extend still makes the bytes between zeroes;
# 9. a read writes the deferred size first;
# 10. utimens writes it first too, so the times it sets are kept.
# Every step stores only the blocks it should (a deferred size: none until
# it is written). Everything reads back the same after a remount.

import bucseTests
import ctypes
import os
import time


bucseTests.parseArgs()
bucseTests.mountDirs()

mnt = "test_%d" % bucseTests.pid
holder = bucseTests.FileHolder()
expected = {}


def path(name):
    return "%s/%s" % (mnt, name)


def actionCount():
    return len(bucseTests.listRepoDir("actions"))


class NewFiles:
    def __init__(self):
        self.actions, self.storage = actionCount(), bucseTests.storageSizes()

    # asserts the number of action files written since (and, when given, of
    # blocks and the bytes in them), and starts again; waits for the actions,
    # as a release (the last one may write) is asynchronous
    def check(self, actions, step, blocks = None, dataSize = 0):
        deadline = time.time() + 10
        nowActions = actionCount()
        while nowActions - self.actions < actions and time.time() < deadline:
            time.sleep(0.1)
            nowActions = actionCount()
        assert nowActions - self.actions == actions, "%s: %d actions, expected %d" % (
            step, nowActions - self.actions, actions)
        if blocks is not None:
            bucseTests.checkNewBlocks(self.storage, blocks, dataSize, step)
        self.actions, self.storage = nowActions, bucseTests.storageSizes()


def openNew(name):
    return holder.open(path(name), os.O_CREAT | os.O_RDWR, 0o644)


def setSizeOnOtherHandle(name, size):
    b = holder.open(path(name), os.O_WRONLY)
    holder.ftruncate(b, size)
    holder.close(b)


def writeFile(name, data):
    with open(path(name), "wb") as f:
        f.write(data)
    expected[name] = data


# 1.
n = NewFiles()
a = openNew("1")
setSizeOnOtherHandle("1", 3000)
n.check(0, "1. size set", 0, 0)
holder.close(a)
n.check(1, "1. closed", 6, 3000)
expected["1"] = bytes(3000)

# 2.
a = openNew("2")
b = holder.open(path("2"), os.O_WRONLY)
holder.pwrite(b, b"written on b", 0)
holder.close(b)
n.check(1, "2. b closed", 1, 12)
holder.close(a)
n.check(0, "2. a closed", 0, 0)
expected["2"] = b"written on b"

# 3.
a = openNew("3")
holder.write(a, b"written on a")
r = holder.open(path("3"), os.O_RDONLY)
holder.close(r)
n.check(1, "3. reader closed", 1, 12)
holder.close(a)
n.check(0, "3. a closed", 0, 0)
expected["3"] = b"written on a"

# 4.
a = openNew("4")
os.truncate(path("4"), 5000)
n.check(1, "4. truncate()", 5, 5000)
holder.close(a)
n.check(0, "4. a closed", 0, 0)
expected["4"] = bytes(5000)

# 5.
c = openNew("5")
holder.ftruncate(c, 4000)
holder.close(c)
n.check(1, "5. first handle closed", 8, 4000)
setSizeOnOtherHandle("5", 8000)
# the last block (416 bytes) is stored again, now full, with the new ones
n.check(1, "5. second handle closed", 9, 4416)
expected["5"] = bytes(8000)

# 6a.
a = openNew("6a")
holder.write(a, b"6a")
os.rename(path("6a"), path("6a renamed"))
n.check(2, "6a. renamed", 1, 2)
setSizeOnOtherHandle("6a renamed", 10000)
n.check(0, "6a. size set", 0, 0)
holder.close(a)
n.check(1, "6a. a closed", 20, 10000)
expected["6a renamed"] = b"6a" + bytes(9998)

# 6b.
writeFile("6b existing", b"replaced")
n = NewFiles()
a = openNew("6b")
holder.write(a, b"6b")
os.rename(path("6b"), path("6b existing"))
n.check(2, "6b. renamed", 1, 2)
setSizeOnOtherHandle("6b existing", 10000)
n.check(0, "6b. size set", 0, 0)
holder.close(a)
n.check(1, "6b. a closed", 20, 10000)
expected["6b existing"] = b"6b" + bytes(9998)

# 6c.
AT_FDCWD = -100
RENAME_EXCHANGE = 1 << 1
libc = ctypes.CDLL(None, use_errno=True)
libc.renameat2.argtypes = [ctypes.c_int, ctypes.c_char_p, ctypes.c_int, ctypes.c_char_p, ctypes.c_uint]
writeFile("6c other", b"other")
n = NewFiles()
a = openNew("6c")
holder.write(a, b"6c")
if libc.renameat2(AT_FDCWD, path("6c").encode(), AT_FDCWD, path("6c other").encode(),
                  RENAME_EXCHANGE) != 0:
    raise OSError(ctypes.get_errno(), "renameat2")
n.check(2, "6c. exchanged", 1, 2)
# a now refers to "6c other", which has its data
setSizeOnOtherHandle("6c other", 10000)
n.check(0, "6c. size set", 0, 0)
holder.close(a)
n.check(1, "6c. a closed", 20, 10000)
expected["6c"] = b"other"
expected["6c other"] = b"6c" + bytes(9998)

# 7.
a = openNew("7")
setSizeOnOtherHandle("7", 10 * 1024 * 1024)
holder.ftruncate(a, 100)
holder.pwrite(a, b"7", 0)
holder.close(a)
n.check(1, "7. a closed", 1, 100)
expected["7"] = b"7" + bytes(99)

# 8.
writeFile("8", b"x" * 1000)
a = holder.open(path("8"), os.O_RDWR)
holder.ftruncate(a, 10)
holder.ftruncate(a, 1000)
holder.close(a)
expected["8"] = b"x" * 10 + bytes(990)

# 9.
a = openNew("9")
holder.write(a, b"9")
setSizeOnOtherHandle("9", 5000)
with open(path("9"), "rb") as f:
    assert f.read() == b"9" + bytes(4999), "9. read"
holder.close(a)
expected["9"] = b"9" + bytes(4999)

# 10.
a = openNew("10")
setSizeOnOtherHandle("10", 7000)
mtime = 1500000000123456789
os.utime(path("10"), ns=(mtime, mtime))
holder.close(a)
expected["10"] = bytes(7000)

holder.stop()


def check():
    assert sorted(os.listdir(mnt)) == sorted(expected), sorted(os.listdir(mnt))
    for name, data in expected.items():
        with open(path(name), "rb") as f:
            assert f.read() == data, name
    assert os.stat(path("10")).st_mtime_ns == mtime, os.stat(path("10")).st_mtime_ns


check()
bucseTests.remount()
check()

bucseTests.testCleanup()
