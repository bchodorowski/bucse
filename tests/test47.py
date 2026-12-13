#!/bin/python3

# A flush writes its blocks without the global lock: while it waits for a
# slow ssh server (its sftp-server stopped with SIGSTOP), listing, stat and
# reading a cached file don't block, a write to the flushing file waits for
# it, and another client's action is applied after it. The tick thread waits
# for the server meanwhile too, reading an action file. With the local
# destination or --single-thread, the same steps run without stopping
# anything.

import bucseTests
import os
import subprocess
import threading


bucseTests.parseArgs()

bucseTests.mountDirs()
ssh = bucseTests.parseSshRepoPath()
stall = ssh and not bucseTests.argSingleThread

KB = 1024
mountDir = "test_%d" % bucseTests.pid
cachedPath = mountDir + "/cached"
flushedPath = mountDir + "/flushed"

cachedData = os.urandom(64 * KB)
with open(cachedPath, "wb") as f:
    f.write(cachedData)
# its blocks are in the cache now
with open(cachedPath, "rb") as f:
    assert f.read() == cachedData

dirName, dirAction = bucseTests.makeAddDirectoryAction("remoteDir")
dirName2, dirAction2 = bucseTests.makeAddDirectoryAction("remoteDir2")

# the files stay open in other processes, see CONTRIBUTING.md
holder1 = bucseTests.FileHolder()
holder2 = bucseTests.FileHolder()
data1 = os.urandom(1024 * KB)
data2 = os.urandom(100 * KB)
fd1 = holder1.open(flushedPath, os.O_WRONLY | os.O_CREAT)
holder1.write(fd1, data1)
fd2 = holder2.open(flushedPath, os.O_WRONLY)

if stall:
    sshArgs, _ = ssh
    # the newest sftp-server is the one of bucse-mount's connection
    PKILL = "pkill -%s -n -x sftp-server"
    subprocess.run(sshArgs + [PKILL % "STOP"], check=True)
    resumer = subprocess.Popen(sshArgs + ["read x; " + PKILL % "CONT"], stdin=subprocess.PIPE)

    # the tick thread reads this one meanwhile, and waits for the server too
    bucseTests.writeRepoFile("actions/" + dirName2, dirAction2)
    threading.Event().wait(3)

errors = []

def run(name, func):
    def wrapper():
        try:
            func()
        except Exception as e:
            errors.append("%s: %r" % (name, e))
    t = threading.Thread(target=wrapper)
    t.start()
    return t

def quickOps():
    # (remoteDir may be there already with the local destination)
    assert {"cached", "flushed"} <= set(os.listdir(mountDir))
    os.stat(flushedPath)
    with open(cachedPath, "rb") as f:
        assert f.read() == cachedData

try:
    closer = run("close", lambda: holder1.close(fd1))
    threading.Event().wait(2)
    writer = run("write", lambda: holder2.write(fd2, data2))
    # written with another connection
    bucseTests.writeRepoFile("actions/" + dirName, dirAction)
    quick = run("quick operations", quickOps)
    quick.join(10)
    quickBlocked = quick.is_alive()
    writerWaited = writer.is_alive()
finally:
    if stall:
        resumer.communicate(b"\n")

quick.join()
closer.join()
writer.join()
holder2.close(fd2)

assert not quickBlocked, "operations blocked while a flush waited for the server"
if stall:
    assert writerWaited, "a write didn't wait for the flush of its file"
assert not errors, errors

bucseTests.waitForFiles(["remoteDir"] + (["remoteDir2"] if stall else []))

expected = data2 + data1[len(data2):]

def verify():
    with open(flushedPath, "rb") as f:
        assert f.read() == expected
    with open(cachedPath, "rb") as f:
        assert f.read() == cachedData
    assert os.path.isdir(mountDir + "/remoteDir")

verify()
bucseTests.remount()
verify()

bucseTests.testCleanup()
