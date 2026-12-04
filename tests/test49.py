#!/bin/python3

# repository.json isn't authenticated: a server could switch a repository to
# a weaker encryption ('none', so that new data is written in plaintext, or
# 'aes'). bucse-mount mounts only a repository that uses the encryption given
# with -e, aes-gcm without it (the other tests give -e for none and aes).

import bucseTests
import json
import os
import subprocess


bucseTests.parseArgs()

bucseTests.mountDirs()

repo = "%s/test_%d_repo" % (bucseTests.argRepoPath, bucseTests.pid)
mountpoint = "tmp/test49_mount_%d" % bucseTests.pid
os.mkdir(mountpoint)
original = bucseTests.readRepoFile("repository.json")


def mountFails(args, expectedError):
    argsList = ["../bucse-mount"] + bucseTests.passphraseArgs() + args + ["-r", repo, "-f", mountpoint]
    if bucseTests.argValgrind:
        # only memory errors, a failed mount may leave things allocated
        argsList = ["valgrind", "--error-exitcode=99", "--leak-check=no"] + argsList
    p = subprocess.run(argsList, capture_output=True, timeout=60)
    output = (p.stdout + p.stderr).decode("utf-8", errors="replace")
    assert p.returncode != 0 and p.returncode != 99, \
        "%r: bucse-mount returned %d: %s" % (args, p.returncode, output)
    assert expectedError in output, (args, output)


try:
    # the repository's own encryption, without -e (unless it's aes-gcm)
    if bucseTests.argEncryption != "aes-gcm":
        mountFails([], "the repository doesn't use the aes-gcm encryption")
    # switched to another one
    for other in ["none", "aes", "aes-gcm"]:
        if other == bucseTests.argEncryption:
            continue
        repositoryJson = json.loads(original)
        repositoryJson["encryption"] = other
        bucseTests.writeRepoFile("repository.json", json.dumps(repositoryJson).encode("utf-8"))
        mountFails(bucseTests.encryptionArgs(), "the repository doesn't use the %s encryption"
            % bucseTests.argEncryption)
    # an unknown -e
    mountFails(["-e", "rot13"], "Unsupported encryption: rot13")
finally:
    bucseTests.writeRepoFile("repository.json", original)
    os.rmdir(mountpoint)

bucseTests.testCleanup()
