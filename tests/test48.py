#!/bin/python3

# The aes-gcm backend rejects what the (untrusted) server changed:
# 1. a modified storage block, and a block stored under another block's name
#    (reading them fails with EIO);
# 2. a storage block (whose content is a valid action) and the repository
#    file copied into actions/ (never applied);
# 3. repository.json with out-of-range scrypt parameters, or a modified
#    wrapped key (bucse-mount refuses to mount).
# The aes backend has no integrity check, so this runs only for aes-gcm.

import bucseTests
import errno
import hashlib
import json
import os
import subprocess
import time


bucseTests.parseArgs()

if bucseTests.argEncryption != "aes-gcm":
    exit(0)

bucseTests.failOnError = True

bucseTests.mountDirs()

BLOCK_SIZE = 512


def mountPath(path):
    return "test_%d/%s" % (bucseTests.pid, path)


def blockName(label):
    return hashlib.sha1(b"test48 %s %d" % (label, bucseTests.pid)).hexdigest()


def writeAction(action):
    data = json.dumps([action]).encode("utf-8")
    name = hashlib.sha1(data).hexdigest()
    bucseTests.writeRepoFile("actions/%s" % name, bucseTests.encryptForRepo(data))


def addFile(path, block, size):
    writeAction({
        "time": int(time.time() * 1000000),
        "action": "addFile",
        "path": path,
        "content": [block],
        "size": size,
        "blockSize": BLOCK_SIZE,
    })


# 1. A good block, a modified one, and one stored under another name
good = os.urandom(BLOCK_SIZE)
bucseTests.writeRepoFile("storage/%s" % blockName(b"good"),
    bucseTests.encryptForRepo(good, "block", blockName(b"good")))
addFile("good", blockName(b"good"), BLOCK_SIZE)

modified = bytearray(bucseTests.encryptForRepo(os.urandom(BLOCK_SIZE), "block", blockName(b"modified")))
modified[100] ^= 1
bucseTests.writeRepoFile("storage/%s" % blockName(b"modified"), bytes(modified))
addFile("modified", blockName(b"modified"), BLOCK_SIZE)

bucseTests.writeRepoFile("storage/%s" % blockName(b"swapped"),
    bucseTests.encryptForRepo(os.urandom(BLOCK_SIZE), "block", blockName(b"other")))
addFile("swapped", blockName(b"swapped"), BLOCK_SIZE)

# 2. A block whose content is a valid action, as a file a user stored may be,
# also copied into actions/; and the repository file copied into actions/
injected = json.dumps([{
    "time": int(time.time() * 1000000),
    "action": "addDirectory",
    "path": "injected",
    "content": [],
    "size": 0,
    "blockSize": 0,
}]).encode("utf-8")
injectedBlock = bucseTests.encryptForRepo(injected, "block", blockName(b"injected"))
bucseTests.writeRepoFile("storage/%s" % blockName(b"injected"), injectedBlock)
addFile("injectedFile", blockName(b"injected"), len(injected))
bucseTests.writeRepoFile("actions/%s" % blockName(b"injected"), injectedBlock)
bucseTests.writeRepoFile("actions/%s" % blockName(b"repository"),
    bucseTests.readRepoFile("repository"))

bucseTests.waitForActionsHandled()

with open(mountPath("good"), "rb") as f:
    assert f.read() == good
with open(mountPath("injectedFile"), "rb") as f:
    assert f.read() == injected
assert not os.path.exists(mountPath("injected"))
for path in ["modified", "swapped"]:
    try:
        with open(mountPath(path), "rb") as f:
            f.read()
        assert False, "%s was read" % path
    except OSError as e:
        assert e.errno == errno.EIO, "%s: %s" % (path, e)

# 3. A modified repository.json: a second mount fails
mountpoint = "tmp/test48_mount_%d" % bucseTests.pid
os.mkdir(mountpoint)
original = bucseTests.readRepoFile("repository.json")
try:
    tooLarge = json.loads(original)
    tooLarge["kdf"]["N"] = 1 << 21
    wrongKey = json.loads(original)
    wrongKey["wrappedKey"] = ("0" if wrongKey["wrappedKey"][0] != "0" else "1") \
        + wrongKey["wrappedKey"][1:]
    for repositoryJson, expectedError in [
            (tooLarge, "unsupported scrypt parameters"),
            (wrongKey, bucseTests.wrongPassphraseError())]:
        bucseTests.writeRepoFile("repository.json", json.dumps(repositoryJson).encode("utf-8"))
        argsList = ["../bucse-mount"] + bucseTests.passphraseArgs() \
            + ["-r", "%s/test_%d_repo" % (bucseTests.argRepoPath, bucseTests.pid), "-f", mountpoint]
        if bucseTests.argValgrind:
            # only memory errors, a failed mount may leave things allocated
            argsList = ["valgrind", "--error-exitcode=99", "--leak-check=no"] + argsList
        p = subprocess.run(argsList, capture_output=True, timeout=60)
        output = (p.stdout + p.stderr).decode("utf-8", errors="replace")
        assert p.returncode != 0 and p.returncode != 99, \
            "bucse-mount returned %d: %s" % (p.returncode, output)
        assert expectedError in output, output
finally:
    bucseTests.writeRepoFile("repository.json", original)
    os.rmdir(mountpoint)

bucseTests.verifyFailOnError(True, allowedErrors = [
    # the modified and swapped blocks
    "encrAesGcmDecrypt: authentication failed",
    "decryptBlock: decrypt failed",
    # the block and the repository file in actions/
    "actionAddedDecryptOneAction: decrypt failed",
])
bucseTests.testCleanup()
