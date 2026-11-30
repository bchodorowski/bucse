#!/bin/python3

# Reads fetch blocks without the global lock: many threads reading the same
# and different files at once (with an empty cache, right after a remount),
# while another thread writes a file and lists directories, all get the
# right data.

import bucseTests
import os
import random
import threading


bucseTests.parseArgs()

bucseTests.mountDirs()

KB = 1024
MB = 1024 * KB
mountDir = "test_%d" % bucseTests.pid
os.mkdir(mountDir + "/a")
os.mkdir(mountDir + "/b")

files = {}
for i in range(6):
    path = "%s/%s/file%d" % (mountDir, "ab"[i % 2], i)
    data = os.urandom(random.randint(1, 3 * MB))
    with open(path, "wb") as f:
        f.write(data)
    files[path] = data

bucseTests.remount()

errors = []

def reader(seed):
    rnd = random.Random(seed)
    try:
        for _ in range(30):
            path = rnd.choice(list(files))
            data = files[path]
            offset = rnd.randint(0, len(data))
            size = rnd.randint(1, 512 * KB)
            fd = os.open(path, os.O_RDONLY)
            try:
                got = os.pread(fd, size, offset)
            finally:
                os.close(fd)
            if got != data[offset:offset + size]:
                errors.append("%s: wrong data at %d, size %d" % (path, offset, size))
    except Exception as e:
        errors.append("reader: %r" % e)

newData = os.urandom(2 * MB)

def writerAndLister():
    try:
        with open(mountDir + "/b/new", "wb") as f:
            for offset in range(0, len(newData), 256 * KB):
                f.write(newData[offset:offset + 256 * KB])
                os.listdir(mountDir + "/a")
                os.listdir(mountDir + "/b")
    except Exception as e:
        errors.append("writer: %r" % e)

threads = [threading.Thread(target=reader, args=(i,)) for i in range(8)]
threads.append(threading.Thread(target=writerAndLister))
for t in threads:
    t.start()
for t in threads:
    t.join()

assert not errors, errors

files[mountDir + "/b/new"] = newData

def verify():
    for path, data in files.items():
        with open(path, "rb") as f:
            assert f.read() == data, path

verify()
bucseTests.remount()
verify()

bucseTests.testCleanup()
