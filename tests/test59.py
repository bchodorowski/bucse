#!/bin/python3

# Changes whose flush failed (e.g. the disk was full) are written on unmount,
# if that works by then: every one of them, with clean files before them in
# the tree, and in subdirectories too.

import bucseTests
import errno
import os
import sys


bucseTests.parseArgs()


if os.getuid() == 0:
    print("skipped: root can write to a read-only directory")
    sys.exit(0)

bucseTests.failOnError = True


bucseTests.mountDirs()

mnt = "test_%d" % bucseTests.pid


def write(name, content):
    with open("%s/%s" % (mnt, name), "w") as f:
        f.write(content)


def writeFails(name, content):
    try:
        write(name, content)
    except OSError as e:
        assert e.errno == errno.EIO, "%s: errno %d" % (name, e.errno)
        return
    raise Exception("writing %s succeeded" % name)


os.mkdir("%s/dir" % mnt)
expected = {}
for name in ["clean", "edited", "dir/clean", "dir/edited"]:
    expected[name] = "old " + name
    write(name, expected[name])

bucseTests.chmodRepoFile("storage", 0o555)
for name in ["edited", "new1", "new2", "dir/edited", "dir/new"]:
    expected[name] = "new content of " + name
    writeFails(name, expected[name])
bucseTests.chmodRepoFile("storage", 0o755)

# unmounts, and checks bucse-mount's exit code (valgrind's, with valgrind)
bucseTests.verifyFailOnError(allowedErrors = [
    "Permission denied",
    "putStorageFile failed",
    "destLocalPutStorageFile: writeWholeFile() failed",
    "destSshPutStorageFile: sftp_open()",
])

for name, content in expected.items():
    with open("%s/%s" % (mnt, name)) as f:
        assert f.read() == content, name
assert sorted(os.listdir(mnt)) == ["clean", "dir", "edited", "new1", "new2"]
assert sorted(os.listdir("%s/dir" % mnt)) == ["clean", "edited", "new"]

bucseTests.testCleanup()
