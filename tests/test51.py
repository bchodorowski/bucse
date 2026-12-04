#!/bin/python3

# A file's st_blocks (what du adds up) is its size rounded up to 512 bytes,
# also while it has pending writes or a pending truncate, and after a remount.

import bucseTests
import os
import subprocess


bucseTests.parseArgs()

bucseTests.failOnError = True

bucseTests.mountDirs()


def mountPath(path):
    return "test_%d/%s" % (bucseTests.pid, path)


def checkBlocks(name, size):
    st = os.stat(mountPath(name))
    assert st.st_size == size, "%s: size %d" % (name, st.st_size)
    assert st.st_blocks == (size + 511) // 512, \
        "%s: %d blocks" % (name, st.st_blocks)


sizes = {"file%d" % size: size for size in [0, 1, 511, 512, 513, 5000]}
for name, size in sizes.items():
    with open(mountPath(name), "wb") as f:
        f.write(os.urandom(size))
for name, size in sizes.items():
    checkBlocks(name, size)

total = sum((size + 511) // 512 for size in sizes.values())
out = subprocess.run(["du", "-s", "-B", "512", mountPath("")],
    check=True, capture_output=True, text=True).stdout
assert int(out.split()[0]) == total, out

holder = bucseTests.FileHolder()
fdWritten = holder.open(mountPath("file1"), os.O_WRONLY)
holder.write(fdWritten, b"x" * 1500)
fdTruncated = holder.open(mountPath("file5000"), os.O_WRONLY)
holder.ftruncate(fdTruncated, 1025)
checkBlocks("file1", 1500)
checkBlocks("file5000", 1025)
holder.stop()
sizes["file1"] = 1500
sizes["file5000"] = 1025

bucseTests.remount()
for name, size in sizes.items():
    checkBlocks(name, size)

bucseTests.verifyFailOnError()
bucseTests.testCleanup()
