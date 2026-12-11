#!/bin/python3

# For an ssh:// repository, bucse-mount reconnects when the connection is
# lost: reads and writes work again over a new connection, the watch for new
# action files is started again, and other clients' actions are found.

import bucseTests
import os
import subprocess
import time


bucseTests.parseArgs()

pid = bucseTests.pid

if not bucseTests.parseSshRepoPath():
    print("not an ssh repository, nothing to test")
    exit(0)

bucseTests.failOnError = True


def readLog():
    with open("tmp/mount_%d.txt" % pid, "rb") as f:
        return f.read().decode("utf-8", errors="replace")


# Waits until bucse-mount has logged text count times.
def waitForLog(text, count):
    deadline = time.time() + 30
    while readLog().count(text) < count:
        assert time.time() < deadline, readLog()
        time.sleep(0.2)


def remote(command):
    sshArgs, _ = bucseTests.parseSshRepoPath()
    return subprocess.run(sshArgs + [command], capture_output=True, check=True).stdout


# Closes the mount's ssh connection on the server: kills the sshd process of
# the newest sftp-server (bucse-mount's, started last)
def killConnection():
    remote("p=$(pgrep -n -u \"$(id -u)\" -x sftp-server) || exit 1; "
           "while ! ps -o comm= -p $p | grep -q '^sshd'; do "
           "p=$(ps -o ppid= -p $p | tr -d ' '); [ \"$p\" -gt 1 ] || exit 1; done; "
           "kill $p")


def writeFile(name, size):
    data = os.urandom(size)
    with open("test_%d/%s" % (pid, name), "wb") as f:
        f.write(data)
    return data


def readFile(name):
    with open("test_%d/%s" % (pid, name), "rb") as f:
        return f.read()


# the watch would find new files; listing only every 1000 s
bucseTests.mountDirs(["-I", "1000"])
canWatch = "[debug]: watching for new action files" in readLog()

# 1. A file written before the connection is lost is read over a new one (its
# blocks aren't cached, they were only written)
before = writeFile("before", 300 * 1024)
killConnection()
assert readFile("before") == before
assert "reconnected to" in readLog(), readLog()

# 2. Writing works over the new connection
after = writeFile("after", 200 * 1024)
assert readFile("after") == after

# 3. Other clients' actions are found, and the watch is started again
bucseTests.waitForActionsHandled()
if canWatch:
    waitForLog("watching for new action files again", 1)

# 4. Lost while idle: the tick reconnects, without an operation
killConnection()
bucseTests.waitForActionsHandled()
if canWatch:
    waitForLog("watching for new action files again", 2)
after2 = writeFile("after2", 1000)

# everything is in the repository
bucseTests.verifyFailOnError(allowedErrors=["sftp_read", "sftp_open", "sftp_readdir", "sftp_statvfs",
                                            "getStorageFile failed", "inotifywait"])
assert readFile("before") == before
assert readFile("after") == after
assert readFile("after2") == after2

bucseTests.testCleanup()
