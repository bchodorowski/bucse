# Contributing to bucse

Before changing the code, read [docs/design.md](docs/design.md). It
explains the core concepts and the invariants that every change must keep.

## Build, test, run

- Install the requirements and build: see [README.md](README.md#compilation).
- Build: `make`
- Tests: `tests/allTests.sh` runs every `tests/test*.py` (Python) for all
  three encryption backends (`none`, `aes`, `aes-gcm`) and the local
  destination, with bucse-mount under valgrind. Options: `--no-valgrind` (faster),
  `--single-thread` (mount with `-s`, so FUSE runs one operation at a time;
  run it from time to time, not for every commit), or test file names to run
  only those. Tests that start bucse-mount themselves (e.g. to check its
  options) don't use `-s`. Set `BUCSE_TEST_SSH=ssh://host/~/bucseTests` to
  also test the ssh destination (needs key-based ssh login to the host;
  test53 also logs in with an unencrypted key from `~/.ssh`, if there is one;
  test56 closes bucse-mount's connection by killing, on the host, the sshd
  process of your newest sftp-server, so don't use the host for other sftp
  sessions meanwhile).
  Outputs go to `tests/logs/`. The log of a failed test also contains the
  running processes, the test's pid, bucse-mount's valgrind log and its
  output (kept in `tests/tmp/` too). A run can be stopped with Ctrl+C (or SIGTERM):
  the running test is unmounted and its directories and repository removed.
  Test requirements: python3, valgrind, openssl (the command, to encrypt test
  data for `aes`, which checks that backend's format independently), and
  `tests/bucseEncrypt` (built by `make`, to encrypt test data for
  `aes-gcm`). For the ssh destination, the host should have
  inotify-tools (`sudo apt install inotify-tools`): without it, test43 tests
  only the fallback to listing.
- Keep the regular tests quick and light: the whole `allTests.sh` run should
  take minutes on a low-end machine, also under valgrind. Wait for bucse-mount
  with `waitForFiles()` / `waitForActionsHandled()` from `bucseTests.py`, not
  with fixed sleeps. The tests mount with `-i 1`, so without a watch (e.g.
  ssh to a server without inotifywait) bucse-mount lists new action files
  every second instead of every 10 seconds, and rejected files are read again
  every second; still, write
  everything a test step needs first and wait once, not after every file.
- A test that needs local changes to stay unflushed while a file is open
  must keep it open with `bucseTests.FileHolder`, not `os.open()`: FUSE
  flushes a file whenever any descriptor of it is closed, also a forked
  child's copy, and the tests fork (openssl for `aes`, ssh for the ssh
  destination).
- Stress tests: `tests/stressTests.sh` runs `tests/stressTest*.py` (bigger
  versions of some regular tests, e.g. with multi-gigabyte files, or with a
  file downloaded from the internet). They need a lot of time, RAM and about
  18 GB of disk space (each checks that there is enough before it
  starts), so run them from time to time, not for every commit.
- The tests give bucse-init and bucse-mount the passphrase with
  `bucseTests.passphraseArgs()` (`-P` with a file in `tests/tmp/`), not with
  `-p`, which only test36 uses. bucse-init gets `bucseTests.initArgs()`, which
  sets a low scrypt cost for `aes-gcm` (the default takes long under
  valgrind). bucse-mount gets `bucseTests.mountArgs()`: the passphrase and,
  for `none` and `aes`, `-e` with the backend (`encryptionArgs()`).
- Action files in `tests/data/` are plain JSON; the tests encrypt them for the
  repository's backend when copying them into it, with
  `bucseTests.encryptForRepo()` (a storage block or the `repository` file
  needs its type, and a block its name, see "Encryption" in design.md).
- Sample repositories for quickly trying out code changes:
  `testRepoAesGcm/`, `testRepoAes/` (passphrase `12345`; mount it with
  `-e aes`), `testRepoUnencrypted/` (`-e none`)
- Debugging: mount in the foreground with verbose logging, then work with
  the files in `mountpoint`:

  ```
  ./bucse-mount -f -v 4 -r testRepoAesGcm mountpoint
  ```

  A mount in the background can log to a file with `-l FILE` (`-o log_file=FILE`)
  (libfuse's messages go there too).

## Coding conventions

- Language: C99.
- Naming: camelCase functions (e.g. `addToDynArray`).
- File names: camelCase too (e.g. `actionFiles.c`, `bucseTests.py`). An
  implementation of an abstraction is named `abstraction_implementation`,
  with an underscore between the two: `destinations/dest_local.c` and
  `dest_ssh.c` implement `dest.h`, `encryption/encr_aes.c` and `encr_none.c`
  implement `encr.h`.
- Headers: no include guards (`#ifndef X_H` / `#define X_H`), and a `.h`
  file includes nothing, not even system headers. Each `.c` file includes
  every header it needs itself, once, in an order where each header comes
  after the ones it depends on (system headers first, then e.g. `dest.h`
  before `actionFiles.h`). A header that needs others says so in a comment
  at its top, e.g. `// needs <stdint.h>`.
- Error handling: return non-zero on error; failures must propagate to
  FUSE. Check every allocation, also `addToDynArray()`. Once an operation
  has written its action file, it can't fail any more: it allocates
  everything it needs before, and makes room in a `DynArray` with
  `reserveDynArray()` (`encryptAndAddActionFiles()` does that for
  `addAction()`).
- Logging: use `log.h`; never log secrets or plaintext.
- Secrets (e.g. the passphrase): wipe a buffer with `wipeMemory()` (`conf.h`)
  once it's no longer needed, not with `memset()`, which the compiler may
  drop.
- Dependencies: libfuse3, json-c, libssh, libarchive, OpenSSL (libcrypto) -
  avoid adding more.
- Keep the Makefile simple.

## Rules for changes

- Discuss any change to the repository format or anything crypto-related
  before implementing it.
- Add or update a test in `tests/` for every behaviour change.
- Keep commits small, one topic each.
