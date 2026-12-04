#!/bin/python3

# repository.json isn't authenticated: a server could change an encrypted
# repository's encryption to 'none' (with a plaintext repository file), so
# that new data would be written in plaintext. bucse-mount mounts a 'none'
# repository only with -o unencrypted (which the other tests use for 'none').

import bucseTests
import json
import os
import subprocess


bucseTests.parseArgs()

bucseTests.mountDirs()

repo = "%s/test_%d_repo" % (bucseTests.argRepoPath, bucseTests.pid)
mountpoint = "tmp/test49_mount_%d" % bucseTests.pid
os.mkdir(mountpoint)
originals = {name: bucseTests.readRepoFile(name) for name in ["repository.json", "repository"]}
try:
    repositoryJson = json.loads(originals["repository.json"])
    repositoryJson["encryption"] = "none"
    bucseTests.writeRepoFile("repository.json", json.dumps(repositoryJson).encode("utf-8"))
    bucseTests.writeRepoFile("repository", b"{\"time\": 1}")
    argsList = ["../bucse-mount"] + bucseTests.passphraseArgs() + ["-r", repo, "-f", mountpoint]
    if bucseTests.argValgrind:
        # only memory errors, a failed mount may leave things allocated
        argsList = ["valgrind", "--error-exitcode=99", "--leak-check=no"] + argsList
    p = subprocess.run(argsList, capture_output=True, timeout=60)
    output = (p.stdout + p.stderr).decode("utf-8", errors="replace")
    assert p.returncode != 0 and p.returncode != 99, \
        "bucse-mount returned %d: %s" % (p.returncode, output)
    assert "the repository isn't encrypted" in output, output
finally:
    for name, data in originals.items():
        bucseTests.writeRepoFile(name, data)
    os.rmdir(mountpoint)

bucseTests.testCleanup()
