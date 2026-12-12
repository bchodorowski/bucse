#!/bin/python3

# A historic snapshot (-S TIME, --snapshot=TIME, -o snapshot=TIME) shows the
# repository as it was at TIME, a UTC time YYYY-MM-DDTHH:MM:SS[.ffffff]Z:
# - actions with a later time are ignored, an action at exactly TIME is
#   applied,
# - a rename (two actions in one action file) is either in the snapshot as a
#   whole or not at all,
# - the mount is read only (EROFS, mode 0555),
# - action files found while it is mounted are filtered the same way,
# - a snapshot before the repository's first action is empty,
# - an invalid time is an error.

import bucseTests
import datetime
import errno
import hashlib
import json
import os
import subprocess
import time


bucseTests.parseArgs()


bucseTests.failOnError = True


bucseTests.mountDirs()

pid = bucseTests.pid
mnt = "test_%d" % pid
repo = "%s/test_%d_repo" % (bucseTests.argRepoPath, pid)


def path(name):
    return "%s/%s" % (mnt, name)


def readFile(name):
    with open(path(name), "rb") as f:
        return f.read()


def writeFile(name, content):
    with open(path(name), "wb") as f:
        f.write(content)


# the current time as a snapshot time, and in microseconds (action times)
def now():
    t = datetime.datetime.now(datetime.timezone.utc)
    micros = int(t.timestamp()) * 1000000 + t.microsecond
    # make sure that actions written next get a later time
    time.sleep(0.01)
    return t.strftime("%Y-%m-%dT%H:%M:%S.%fZ"), micros


def entries():
    return sorted(os.listdir(mnt))


def addDirectoryAction(name, actionTime):
    data = json.dumps([{
        "time": actionTime,
        "action": "addDirectory",
        "path": name,
        "content": [],
        "size": 0,
        "blockSize": 0,
    }]).encode("utf-8")
    bucseTests.writeRepoFile("actions/%s" % hashlib.sha1(data).hexdigest(),
                             bucseTests.encryptForRepo(data))


time.sleep(0.01)
writeFile("a", b"version 1\n")
os.mkdir(path("d"))
writeFile("d/x", b"x\n")
snapshot1, _ = now()

writeFile("a", b"version 2\n")
writeFile("b", b"b\n")
os.rename(path("d/x"), path("d/y"))
os.mkdir(path("e"))
snapshot2, snapshot2Micros = now()

bucseTests.verifyFailOnError()

# before the changes
bucseTests.remount(["-S", snapshot1])
assert entries() == ["a", "d"], entries()
assert readFile("a") == b"version 1\n"
assert sorted(os.listdir(path("d"))) == ["x"]
assert readFile("d/x") == b"x\n"

# read only, for the kernel too
assert os.statvfs(mnt).f_flag & os.ST_RDONLY
assert not os.access(path("a"), os.W_OK)
assert os.stat(mnt).st_mode & 0o777 == 0o555
assert os.stat(path("a")).st_mode & 0o222 == 0
for f in [lambda: writeFile("a", b"changed\n"),
          lambda: writeFile("new", b"new\n"),
          lambda: os.mkdir(path("newDir")),
          lambda: os.unlink(path("a")),
          lambda: os.rename(path("d/x"), path("d/z"))]:
    try:
        f()
    except OSError as e:
        assert e.errno == errno.EROFS, "errno %d, expected EROFS" % e.errno
    else:
        raise Exception("a change succeeded in a snapshot")
assert readFile("a") == b"version 1\n"

# after the changes, with the other option spellings; then action files
# found while mounted: one after the snapshot time (ignored) and one at
# exactly the snapshot time (applied), written in this order, so that
# bucse-mount has read the first one by the time the second one shows up
bucseTests.remount(["--snapshot=%s" % snapshot2])
assert entries() == ["a", "b", "d", "e"], entries()
assert readFile("a") == b"version 2\n"
assert readFile("b") == b"b\n"
assert sorted(os.listdir(path("d"))) == ["y"]
addDirectoryAction("late", snapshot2Micros + 1)
addDirectoryAction("atSnapshot", snapshot2Micros)
bucseTests.waitForFiles(["atSnapshot"])
assert not os.path.exists(path("late"))

bucseTests.remount(["-o", "snapshot=%s" % snapshot2])
assert entries() == ["a", "atSnapshot", "b", "d", "e"], entries()

# before the repository was created
bucseTests.remount(["-S", "2000-01-01T00:00:00Z"])
assert entries() == [], entries()

# normal mode again: everything, also the action after the snapshots
bucseTests.remount()
assert entries() == ["a", "atSnapshot", "b", "d", "e", "late"], entries()

# invalid times: bucse-mount fails before it mounts anything
for invalid in ["2026-01-31T18:30:00", "2026-01-31 18:30:00Z", "2026-02-30T00:00:00Z",
                "2026-01-31T18:30:00.1234567Z", "yesterday"]:
    p = subprocess.run(["../bucse-mount"] + bucseTests.passphraseArgs()
                       + ["-r", repo, "-S", invalid, "tmp"], capture_output=True)
    assert p.returncode == 2, "%s: returned %d" % (invalid, p.returncode)
    assert b"invalid snapshot time" in p.stdout + p.stderr, invalid

bucseTests.testCleanup()
