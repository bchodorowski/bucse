#!/bin/python3

# With -o no_zone_identifier, new files named *:Zone.Identifier are refused
# with EINVAL, also as a rename target; similar names aren't. Such files that
# are already in the repository still work, also when their directory is
# renamed. Without the option nothing is refused.

import bucseTests
import errno
import os


bucseTests.parseArgs()


bucseTests.failOnError = True


bucseTests.mountDirs()

mnt = "test_%d" % bucseTests.pid
mark = ":Zone.Identifier"


def path(name):
    return "%s/%s" % (mnt, name)


def write(name, content):
    with open(path(name), "w") as f:
        f.write(content)


def read(name):
    with open(path(name)) as f:
        return f.read()


def expectRefused(func, *args):
    try:
        func(*args)
    except OSError as e:
        assert e.errno == errno.EINVAL, "%s: errno %d" % (args, e.errno)
        return
    raise Exception("%s succeeded" % (args,))


# without the option
os.mkdir(path("dir"))
write("dir/old" + mark, "old")
write("a", "a")
os.rename(path("a"), path("a" + mark))
os.rename(path("a" + mark), path("a"))

bucseTests.verifyFailOnError()

bucseTests.remount(["-o", "no_zone_identifier"])

actionsBefore = len(bucseTests.listRepoDir("actions"))
expectRefused(write, "a" + mark, "x")
expectRefused(write, "dir/a" + mark, "x")
expectRefused(write, mark, "x")
expectRefused(os.rename, path("a"), path("b" + mark))
assert sorted(os.listdir(mnt)) == ["a", "dir"]
assert os.listdir(path("dir")) == ["old" + mark]
assert read("a") == "a"
assert len(bucseTests.listRepoDir("actions")) == actionsBefore

# only the exact ending is refused
for name in ["Zone.Identifier", "a:Zone.Identifier.txt", "a:b"]:
    write(name, name)
    assert read(name) == name

# existing ones work
write("dir/old" + mark, "new")
os.rename(path("dir"), path("dir2"))
assert read("dir2/old" + mark) == "new"
os.rename(path("dir2/old" + mark), path("plain"))
assert read("plain") == "new"

bucseTests.remount()
assert sorted(os.listdir(mnt)) == sorted(["Zone.Identifier", "a",
    "a:Zone.Identifier.txt", "a:b", "dir2", "plain"])
assert os.listdir(path("dir2")) == []
assert read("plain") == "new"

bucseTests.testCleanup()
