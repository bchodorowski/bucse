#!/bin/python3

# The server sees the sizes of the stored files, so bucse-mount pads the
# plaintext of a storage block to a multiple of 16 bytes and that of an
# action file to a multiple of 256 bytes. The files still read back with
# their exact sizes, also after a remount.

import bucseTests
import os


bucseTests.parseArgs()

bucseTests.failOnError = True

bucseTests.mountDirs()


def mountPath(path):
    return "test_%d/%s" % (bucseTests.pid, path)


files = {}
for size in [1, 15, 16, 17, 1000, 5000]:
    files["file%d" % size] = os.urandom(size)
os.mkdir(mountPath("a directory with a longer name"))
for name, data in files.items():
    with open(mountPath(name), "wb") as f:
        f.write(data)
os.rename(mountPath("file1"), mountPath("a directory with a longer name/file1"))
files["a directory with a longer name/file1"] = files.pop("file1")

# what the backend adds to the padded plaintext: aes the "Salted__" header
# and a block of padding (the plaintext is a multiple of 16)
overhead = {"none": 0, "aes": 32, "aes-gcm": 56}[bucseTests.argEncryption]
for directory, padding in [("storage", 16), ("actions", 256)]:
    names = bucseTests.listRepoDir(directory)
    assert len(names) > 0, directory
    for name in names:
        size = len(bucseTests.readRepoFile("%s/%s" % (directory, name)))
        assert size >= overhead and (size - overhead) % padding == 0, \
            "%s/%s: %d bytes" % (directory, name, size)

bucseTests.remount()
for name, data in files.items():
    with open(mountPath(name), "rb") as f:
        assert f.read() == data, name
    assert os.path.getsize(mountPath(name)) == len(data), name

bucseTests.verifyFailOnError()
bucseTests.testCleanup()
