#!/bin/python3

# bucse-init --check REPOSITORY tells whether there is a repository
# (repository.json) there, without a passphrase and without changing
# anything: exit code 0 if there is, 1 if there isn't, 2 if that can't be told
# (e.g. the ssh host key is unknown) or the options are wrong. With
# --ssh-no-ask, an unknown ssh host fails without being asked about, also on a
# terminal.

import bucseTests
import os
import re
import subprocess


bucseTests.parseArgs()

pid = bucseTests.pid
repo = "%s/test_%d_repo" % (bucseTests.argRepoPath, pid)
ssh = bucseTests.parseSshRepoPath()


# stdin: a terminal with "yes" typed, instead of nothing
def check(args, terminal = False):
    args = ["../bucse-init", "--check"] + args
    if bucseTests.argValgrind:
        args = ["valgrind", "--error-exitcode=99", "--leak-check=full",
            "--errors-for-leak-kinds=all"] + args
    stdin = subprocess.DEVNULL
    if terminal:
        master, stdin = os.openpty()
        os.write(master, b"yes\n")
    try:
        p = subprocess.run(args, capture_output=True, stdin=stdin, timeout=60)
    finally:
        if terminal:
            os.close(stdin)
            os.close(master)
    output = (p.stdout + p.stderr).decode("utf-8", errors="replace")
    assert p.returncode != 99, output
    return p.returncode, output


def tmpFile(name, content):
    bucseTests.tmpFiles.append("test57_%s_%d" % (name, pid))
    path = "tmp/test57_%s_%d" % (name, pid)
    with open(path, "w") as f:
        f.write(content)
    return path


def repoExists():
    if ssh:
        sshArgs, repoPath = ssh
        path = bucseTests.remoteShellPath("%s/test_%d_repo" % (repoPath, pid))
        return subprocess.run(sshArgs + ["test -e %s" % path]).returncode == 0
    return os.path.exists(repo)


try:
    # no repository: nothing is created
    rc, output = check([repo])
    assert rc == 1, output
    assert not repoExists()
    rc, output = check([repo + "/a/b"])
    assert rc == 1, output

    if ssh:
        sshArgs, repoPath = ssh
        subprocess.run(sshArgs + ["mkdir -p %s" % bucseTests.remoteShellPath(repoPath)], check=True)
    subprocess.run(["../bucse-init"] + bucseTests.initArgs() + bucseTests.passphraseArgs() + [repo],
        check=True, stdin=subprocess.DEVNULL)

    rc, output = check([repo])
    assert rc == 0, output
    if not ssh:
        rc, output = check(["file://" + os.path.abspath(repo)])
        assert rc == 0, output
    # under a file, not a directory
    rc, output = check([repo + "/repository.json/x"])
    assert rc == 1, output

    # a directory without repository.json
    bucseTests.deleteRepoFile("repository.json")
    rc, output = check([repo])
    assert rc == 1, output

    # can't tell
    if ssh:
        rc, output = check(["-H", tmpFile("empty", ""), repo])
        assert rc == 2 and "the server's host key isn't in the known hosts file" in output, output

        # an unknown host (another address of localhost) on a terminal
        knownHosts = os.path.expanduser("~/.ssh/known_hosts")
        unknown = None
        if re.match(r'ssh://(?:[^@/]*@)?localhost[:/]', bucseTests.argRepoPath):
            for address in ["127.0.0.1", "127.0.0.2"]:
                if subprocess.run(["ssh-keygen", "-F", address, "-f", knownHosts],
                        capture_output=True).returncode != 0:
                    unknown = address
                    break
        if unknown is None:
            print("no unknown address of the ssh host, not testing --ssh-no-ask")
        else:
            with open(knownHosts, "rb") as f:
                knownBefore = f.read()
            unknownRepo = repo.replace("localhost", unknown, 1)
            rc, output = check(["--ssh-no-ask", unknownRepo], terminal = True)
            assert rc == 2 and "The server is unknown" in output, output
            with open(knownHosts, "rb") as f:
                assert f.read() == knownBefore
    elif os.geteuid() != 0:
        os.chmod(repo, 0)
        try:
            rc, output = check([repo + "/x"])
        finally:
            os.chmod(repo, 0o755)
        assert rc == 2 and "Permission denied" in output, output

    # wrong options
    for args in [[], [repo, repo], ["-x", repo], ["-n", "name", repo],
            ["-e", "none", repo], bucseTests.passphraseArgs() + [repo]]:
        rc, output = check(args)
        assert rc == 2, (args, output)
finally:
    bucseTests.removeRepo()
    bucseTests.removeTmpFiles()
