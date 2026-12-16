# bucse design

This document describes how bucse works and why. For how to build, test
and contribute, see [CONTRIBUTING.md](../CONTRIBUTING.md).

## Philosophy and priorities

Ranked: when goals conflict, the higher one wins.

1. Never lose or corrupt user data.
2. Never leak plaintext or keys to the destination, or anywhere else
   (unless the `none` encryption backend is used), and leak as little
   metadata as possible (see "Encryption" for what does leak).
3. Simplicity and auditability of code over features.
4. Proven technology (C99 for the code, Python for tests).
5. A small number of dependencies.
6. Performance.
7. A test suite that lets us verify that features work well.

## Core concepts (glossary)

- **Repository** - a directory containing encrypted data in the bucse
  format, mounted with `bucse-mount`.
- **Destination** - a storage backend that gives access to a repository in
  a specific way, e.g. local, ssh.
- **Action** - an operation the user performs on their files that needs to
  be saved in the repository, e.g. create file, edit file, delete file,
  create directory, set times.
- **Action file** - a file in the `$repository/actions/` directory that
  holds a JSON array of actions. Usually it holds one, but it can hold
  several, which every client applies together: an operation that must
  never be seen half done (a rename of a file, RENAME_EXCHANGE) writes all
  of its actions in one file. Each action in the array is handled on its own (sorted,
  deduplicated, applied or rejected), as if it came from a file of its own.
- **actionsPending** - an in-memory dynamic array of actions, either just
  performed by the user or just read from action files. They are sorted by
  time (actions with the same time, e.g. the two actions of a rename, by
  their other fields, so every client applies them in the same order and
  identical ones are adjacent), deduplicated, executed (handling
  out-of-order actions, see below) and moved to the `actions` dynamic array.
- **Action time** - a new local action gets the current time, but always
  later than every action already applied (a Lamport clock), so it is
  ordered after everything the client has seen, even if the client's clock
  steps back or another client's clock is ahead. Actions of clients that
  haven't seen each other keep an arbitrary but consistent order. A client
  whose clock is far ahead pushes the times (and mtimes, unless set
  explicitly, see "Times") of everyone's later actions after its own.
- **Packing (tar) of actions** - an optimisation: many action files are
  packed into one tar file, so they can be handled as one big pack instead
  of one by one.
- **Encryption backend** - the encryption method of a repository:
  `aes-gcm` (the default), `aes` (older and weaker, kept for existing
  repositories) or `none`. See "Encryption".
- **Cache** - a simple, generic mechanism that keeps data in memory to
  speed things up.

## Architecture in brief

- `bucse-init` - the program that initialises a repository. With
  `--check` it only tells whether there is one (see "Checking for a
  repository").
- `bucse-mount` - the program that mounts a repository.
- `bucse-archive REPOSITORY` - a maintenance tool that packs the action
  files of a repository (a local path, `file://` or `ssh://`, as for
  `bucse-mount -r`) into one tar file and removes them. Only files last
  modified more than 5 minutes ago are packed, since a newer one may still be
  being uploaded (action files are written under their final name), and only
  if there are at least `-m N` (`--min-files=N`, default 500) of them;
  otherwise it does nothing, since a small tar file gains little. The tar
  file is written under a name that starts with a dot (bucse-mount ignores
  such files) and renamed when complete, and it is read-only from the start,
  as it never changes. A client that has the repository
  mounted meanwhile already has the packed actions: when it reads the tar
  file, they are dropped as duplicates (found by their contents, not by the
  file name), and a file removed after it listed the directory is skipped.
  For `ssh://` it runs itself on the remote host through ssh.
- `operations/` - FUSE callbacks.
- `destinations/` - storage backends. How new action files are found is
  shared (`destinations/actionFiles.c`, its tick is called about once a
  second); each destination only lists the actions directory, reads an
  action file, and, if it can, watches the directory (see "Finding new
  action files").
- `encryption/` - encryption backends.

## Repository layout

A repository is a directory with the following contents:

- `actions/` - encrypted action files.
- `storage/` - encrypted data blocks.
- `repository.json` - basic information about the repository, such as its
  name, the encryption backend it uses, and for `aes-gcm` the scrypt
  parameters and the wrapped master key (see "Encryption"). This file is
  never encrypted.
- `repository` - an encrypted file with metadata about the whole
  repository. For now it only contains the repository creation time.

## Invariants and assumptions

These must ALWAYS hold. Breaking any of them is a bug.

- **Threat model:** only clients with the password can access the data.
  The server that stores the repository is not trusted.
- Nothing unencrypted ever leaves the client (unless the `none` backend is
  used).
- Everything read from the destination is untrusted input: sizes are
  checked before data is copied or decrypted into a buffer. An action file
  (or a tar entry) larger than 1 MB (`MAX_ACTION_LEN`) or a block larger
  than its file's block size is rejected. So is an addFile or editFile
  action whose block size isn't 0 or a power of 2 from 512 B to 128 MB (the
  only ones bucse writes), whose size is negative, or whose content has fewer
  blocks than its size needs, or a block name that isn't 40 lowercase hex
  digits (the names bucse writes; they are file names in `storage/`).
- Action files are immutable once written: new actions only add new files.
  The only exception is dedicated maintenance tools, e.g. for packing action
  files or cleaning up redundant sequences of actions.
- **Concurrency:** several clients can mount the same repository at once.
- **Compatibility:** the repository format must always stay backwards
  compatible.

## Passphrase

The passphrase is given to `bucse-init` and `bucse-mount` in a way that
other local users can't see:

- typed on the terminal, with echo off (the default when stdin and stdout
  are a terminal and no passphrase option is given; `bucse-init` asks twice,
  since a typo would make the repository unreadable), or
- read from a file with `-P FILE` (`--passphrase-file=FILE`, and
  `-o passphrase_file=FILE` for `bucse-mount`): its first line, without the
  newline; `-` is stdin. It's read with `read()`, not stdio, so no copy is
  left in a buffer that can't be wiped.

Stdin is read only when asked for with `-P -`, never just because it isn't a
terminal. `-p` (`-o passphrase=`) still works for compatibility, with a
warning: a command line can be read by every local user from
`/proc/<pid>/cmdline` and `ps`, and stays in the shell history. Right after
parsing, both programs zero the passphrase in their original argv, so it's
visible only until then (on Linux; other systems may keep their own copy).

bucse-mount wipes the passphrase once the encryption backend is opened:
`aes-gcm` keeps only the master key, `aes` its own copy of the passphrase,
which it needs for every object. Either is `mlock()`ed, if allowed
(`RLIMIT_MEMLOCK`), and again after bucse-mount forks into the background,
since a child doesn't keep the parent's locks. bucse-init and bucse-mount
turn off core dumps (`PR_SET_DUMPABLE`), since their memory holds keys and
plaintext; this also keeps other processes of the user from attaching with
ptrace. Plaintext in memory (the block cache, decrypted actions, buffers)
isn't locked, so it can be swapped out or written to disk on hibernation:
use encrypted swap.

bucse-init warns about a passphrase under 12 characters; it doesn't check
the passphrase any further.

The passphrase is used as the bytes typed, without Unicode normalization:
the same visible passphrase entered as other bytes (e.g. an accented letter
as one code point or as a letter and a combining accent) doesn't open the
repository.

## ssh login

For an `ssh://` repository, bucse-mount and bucse-init log in with a public
key: the ssh agent's keys and the default ones in `~/.ssh`, or with `-k FILE`
(`--ssh-identity=FILE`, `-o ssh_identity=FILE` for bucse-mount) only the
private key FILE. That key must be unencrypted: bucse doesn't ask for a key's
passphrase (an encrypted key can be used through the ssh agent).

The server's host key is checked against `~/.ssh/known_hosts` (and
`/etc/ssh/ssh_known_hosts`); an unknown host is asked about if stdin is a
terminal, and added to `~/.ssh/known_hosts` if accepted, and fails otherwise
(stdin may hold the passphrase, with `-P -`); with `bucse-init --ssh-no-ask`
it always fails. With `-H FILE`
(`--ssh-known-hosts=FILE`, `-o ssh_known_hosts=FILE` for bucse-mount) it is
checked against FILE only, and an unknown host always fails; FILE is never
written.

## Checking for a repository (stable)

`bucse-init --check REPOSITORY` tells whether there is a repository at
REPOSITORY (a local path, `file://` or `ssh://`), e.g. for a setup tool that
decides whether to create one or mount it. Other programs rely on it, so it
is a stable interface: change it only in a backwards compatible way, and
note the change in the release notes.

- It only checks whether `repository.json` exists (a `stat`, over sftp for
  `ssh://`): it reads nothing, writes nothing, and needs no passphrase.
- It takes only `-k`, `-H` and `--ssh-no-ask` (see "ssh login") and exactly
  one repository. A program without a terminal for the user should give
  `--ssh-no-ask`, so that an unknown host fails (exit code 2) instead of
  being asked about.
- The exit code: 0 if `repository.json` exists, 1 if it doesn't (also when a
  directory on the path doesn't exist, or is a file), 2 if that can't be
  told (e.g. the ssh login fails, the host key is unknown or a directory
  can't be read) or the options are wrong.
- What it prints (errors, on stdout) is for people, not part of the
  interface.

## Lost ssh connection

bucse-mount reconnects when the ssh connection is lost (e.g. a network
failure, or the server restarted), with the same login: the `-k` key is kept
in memory for that, and the ssh agent must still be running. On a reconnect
an unknown host key is never asked about: it fails, like a changed one.

- **Noticing it:** the TCP connection has keepalives and a 30-second
  `TCP_USER_TIMEOUT`, so a connection that silently stopped working (no
  reply, no reset) is closed within about 30 seconds instead of minutes,
  and so is the connect timeout. An operation waits for it meanwhile (and so
  does every other one that needs the server, since transfers go one at a
  time; with `bucseMutex` held, if it writes an action file). Through a
  `ProxyCommand` the options can't be set.
- **Reconnecting:** after a call fails, if the connection (or the sftp
  channel) was closed, it is dropped, and a new one is made at once. A call
  that changes nothing (reading a block or an action file, listing,
  `statfs`) is then run again, so the operation doesn't fail. If connecting
  fails, the next operation or tick tries again, but not within 5 seconds of
  the last try; until then operations that need the server fail with `EIO`
  at once. Operations that need only the tree (`stat`, `readdir`, reads of
  cached blocks) work all along.
- **Action files:** the connection may be lost after the server has received
  part of an action file, or all of it. It is then written again under the
  same name, over a new connection, so that no truncated file is left behind
  (other clients reject a truncated one, and read it again later; one that
  already applied it drops the copy as a duplicate).
- **Blocks:** blocks are synced only just before the action file that uses
  them (see "Durability"), so blocks written over a lost connection may be
  lost too, e.g. if the server crashed. A flush notes the connection before
  writing its blocks, and its action file is refused if bucse-mount
  reconnected since: the flush fails (`close()` returns `EIO`) and its data
  stays in memory, to be written by the file's next flush. A block
  written during an action file write that is retried was synced before.
- **Watch:** a watch that was running is started again after a reconnect,
  and `actions/` is listed, for the files written meanwhile.

A local change whose flush failed is written only by the file's next flush
(e.g. the next `close()` after writing to it) or on unmount; if that fails
too, it is lost.

## Encryption

`repository.json` names the backend, and it isn't authenticated (nor are
its `name` and `comment`): the server can change it. So that a server can't
switch a repository to a weaker backend (`none`, to get new data in
plaintext, or `aes`, with a `repository` file from an old `aes` repository
with the same passphrase), bucse-mount mounts only a repository that uses
the backend given with `-e` (`-o encryption=`), `aes-gcm` without it.

Every backend pads an action file's JSON with spaces to a multiple of 256
bytes (`ACTION_PADDING`; JSON parsers, also of older versions, skip them),
so that its size tells less about the paths in it, and the plaintext of a
storage block with zeroes to a multiple of 16 bytes (`BLOCK_PADDING`, as
much as AES-CBC rounded sizes up; readers, also of older versions, take only
as much of a block as the file's size needs).

### aes-gcm

```
passphrase --scrypt(salt, N, r, p)--> KEK            (once per mount)
KEK --AES-256-GCM--> master key (32 random bytes, made by bucse-init)
master key --HKDF-SHA256(object salt)--> object key   (per object)
object key --AES-256-GCM(nonce 0, AAD)--> object
```

`repository.json` holds what is needed to get the master key; it isn't
secret:

```json
"encryption": "aes-gcm",
"kdf": { "type": "scrypt", "salt": "<32 bytes, hex>", "N": 131072, "r": 8, "p": 1 },
"wrappedKey": "<60 bytes, hex>"
```

- **KEK** = scrypt(passphrase, salt, N, r, p), 32 bytes. bucse-init uses
  N = 2^17, r = 8, p = 1 (128 MiB, about 0.5 s; `--scrypt-n` sets N, the
  tests use 1024). The parameters come from the untrusted server, so
  bucse-mount refuses N that isn't a power of 2 from 2^10 to 2^20, r over 32,
  p over 16, or 128*N*r over 1 GiB. Weaker parameters give the server
  nothing: the KEK changes and the unwrap fails.
- **wrappedKey** = nonce (12, random) | AES-256-GCM(KEK, nonce, master key)
  | tag (16), with the AAD `bucse-aes-gcm-v1 wrapped key`. A failed tag
  check means a wrong passphrase (or a modified repository.json), and
  bucse-mount says so.
- **Objects** (action files, tar entries, storage blocks, `repository`):
  `"bucseGC1"` (8) | salt (32, random) | ciphertext (as long as the
  plaintext) | tag (16), 56 bytes of overhead. The object key is
  HKDF-SHA256(master key, salt, info `bucse-aes-gcm-v1 object key`). Every
  object has its own key, so the nonce is fixed (12 zero bytes), and GCM's
  limit of about 2^32 random nonces per key doesn't apply.
- **AAD** says what the object is, so that the server can't pass one off
  as another: `bucse-aes-gcm-v1 repository`, `bucse-aes-gcm-v1 action`, or
  `bucse-aes-gcm-v1 block NAME` with the storage file name. A block's place
  in a file is protected by the action, which lists its blocks in order.
  Action file names aren't bound: actions are deduplicated by their
  contents anyway, and a renamed one changes nothing.

Any modified, truncated, swapped or misplaced object fails the tag check and
is rejected (a read of a block gives `EIO`). What encryption can't detect:
the server deleting, withholding or delaying files. It can drop any single
action file, so it can serve not only an older state of the repository but
also one that never existed (e.g. a later edit of one file without an
earlier edit of another), show different clients different sets of action
files, and release a delayed one later, which is then applied at its own
time (see "Out-of-order actions").

What leaks to the server (metadata):

- the number, sizes and times of objects. Every block but the last of a
  file is exactly the block size (plus the overhead) and the last is padded
  only to 16 bytes, so a file's size is known to within 16 bytes.
- which blocks belong together: a flush uploads its blocks just before its
  action file, and a read fetches the blocks of one file. So the server can
  tell which files are read, and which blocks of a file an edit replaced.
- `repository.json` holds the scrypt salt and `wrappedKey`, so the server can
  guess the passphrase offline, at scrypt's cost per guess (about 0.5 s with
  the defaults). A long passphrase is the only protection against that.

Changing the passphrase would mean only rewriting `wrappedKey`
(not implemented yet); it doesn't lock out someone who knew the old one and
kept the master key.

Only OpenSSL >= 1.1.0 is needed (`EVP_PBE_scrypt`, HKDF, AES-GCM).

### aes

`"Salted__"` | salt (8) | AES-256-CBC, with key and IV from
PBKDF2-HMAC-SHA1(passphrase, salt, 1 iteration), as `openssl enc
-aes-256-cbc -pbkdf2 -md sha1 -iter 1`. It is kept so existing repositories
can still be read, but new ones shouldn't use it: one iteration makes
guessing the passphrase from any file cheap, and there's no integrity check,
so the server can modify blocks, swap them, or copy a block whose content is
a valid action into `actions/`, where it is applied. Two repositories with
the same passphrase also share their keys, so files of one can be copied
into the other. A repository can't be converted: mount it and a new `aes-gcm` repository, and copy the files.

## Durability

A crash or a network failure must not leave the repository in an
inconsistent state. This rests on two rules:

- **A partially written action file is ignored until it is complete.** An
  action file is a JSON document (encrypted, unless the `none` backend is
  used). A truncated file is never valid: the document is a single JSON
  array (followed only by padding spaces), and any prefix of it that is cut
  before the closing `]` is not valid JSON (one cut in the padding holds the
  whole array). With `aes-gcm`, a truncated file also fails the tag check. With
  `aes` (AES-CBC), a file cut off at a 16-byte block boundary can pass the
  padding check by chance, but it then decrypts to a prefix of the
  plaintext, which the JSON parser rejects (the same holds for the
  `repository` file, a single JSON object); this protects against accidental
  truncation only, not against a server that modifies files on purpose. A
  truncated file is rejected as a whole, so a half-written action is never
  applied. A rejected file, or one that can't
  be read, is not marked as handled: bucse-mount reads it again every
  `check_interval` seconds (and when it is completed later, see "Finding new
  action files"), so an upload that was still in progress is picked up when it
  completes. An action file whose write failed (e.g. the disk or the quota
  is full) is removed by its writer if the destination then holds fewer
  bytes than were written, so it isn't read again forever. One that may
  be complete (the write failed later, at the sync or close, or the
  connection was lost) is kept: another client may have applied it already.
  bucse-mount ignores SIGXFSZ, so a file size limit (`ulimit -f`) fails the
  write instead of killing it.
  A tar file of packed actions is rejected if it can't be
  unpacked or doesn't end with the end-of-archive marker (two 512-byte
  blocks of zeros, which tar files must have); the entries read before the error are applied, and are removed
  as duplicates on the retry. Once a tar file is unpacked, an entry inside it
  that is rejected is ignored, unless it couldn't be handled for lack of
  memory: then the tar file is read again, like one that can't be unpacked.
  An action file that can't be handled for lack of memory is not applied in
  part: none of its actions is taken, and it is read again.
- **Blocks are written before the action that uses them.** When a file is
  flushed, all its new blocks are stored in `storage/` first. The action file
  is written only if every block was stored successfully, so a valid action
  never points to missing blocks. A failed flush can leave unused blocks in
  `storage/`, but they don't affect the repository's contents. The blocks
  are also on disk before the action file is written, so this holds after a
  power loss too. They aren't synced one by one: the local destination calls
  `syncfs()` on `storage/` once before the action file is written, and the
  ssh destination fsyncs all the blocks written since the last action at
  that point (`fsync@openssh.com`).

As a result, an interrupted operation is either fully applied or not
applied at all. The worst case is that the last action is lost.

A file's local changes (writes, a truncate, a create) are written to the
repository when the file is closed, before `close()` returns, and a truncate
by path (`truncate()`, with no open file) before it returns. One exception:
while another handle that can write to the file is open, a create or a
size extension is written when that handle is closed (see "Flushes while a
file is written"). Every action
file is fsynced (and, for the local destination, so is `actions/`) before
the operation returns, so an operation that has returned survives a power
loss. The same goes for `repository.json` and `repository` in `bucse-init`.
SFTP can't sync a directory, so with the ssh destination the new files'
directory entries depend on the server's filesystem (ext4, for example,
commits them with the file's fsync). If the server doesn't support
`fsync@openssh.com`, bucse-mount warns and nothing is synced.

## Flushes while a file is written

A file's local changes are flushed (written to the repository) when it is
closed, read, renamed, given times (utimens), removed, truncated, on unmount,
and while it is written, when its pending writes reach 128 MiB or 10240
writes, so that a big file isn't kept in memory whole. Every flush stores
each block it changes anew, and bucse never removes a block, so a block
flushed again while it is still being written takes space in the repository
twice. Two rules keep a file being written from being stored more than once:

- **Complete blocks only.** A flush because of the limits doesn't store the
  blocks from the first one whose data isn't complete yet: they stay
  pending, and are stored once complete (or by the next other flush). A
  block is complete when the kept data and the pending writes fill it, up to
  its end or the file's final size, if a pending truncate tells it. Copies
  that send several writes at once (Windows Explorer copying into WSL sends
  1 MB pieces in parallel, which arrive out of order) would otherwise
  store each block two or three times, and a file written sequentially the
  partial block at the end of each such flush. If more than the block
  size plus 64 MiB, or more than 5120 writes, would stay pending (e.g.
  scattered writes), everything is flushed. So a file being
  written keeps up to its block size plus 64 MiB (192 MiB with 128 MiB
  blocks) in memory instead of 128 MiB. After a flush that could store
  nothing, the next one is tried once 1 MiB more is pending. Not used with
  a pending truncate that shrinks the file, or when the block size changes.
- **A size set before the data is written isn't stored as zeroes.** Windows
  Explorer (through WSL) creates a file, sets its size on a second handle
  and closes that, and only then writes the data on the first one. A flush
  while another handle that can write to the file is open (its close, or
  the close of a read-only handle) doesn't write a pending create or a
  pending extending truncate on its own, and doesn't extend the file past
  its data: the last such handle's close writes them. Neither does a flush
  because of the limits. Pending writes are still written by every close,
  so a file kept open (e.g. a log) doesn't hold back other programs'
  changes. A truncate on a file whose only local changes
  create or extend it replaces the pending size without a flush. A read,
  rename, utimens (so that the times it sets come after the file's content),
  truncate by path and the unmount write everything.

Each file counts its open handles that can write (`writeHandles`). The
count is a hint: it moves with the file on a rename (and RENAME_EXCHANGE),
but a handle opened before another client's action replaced the file in
the tree is counted on the replaced one. Too low a count only means that a
create or an extension is written at once; too high a count
(when the file was out of the tree while a handle was closed: put aside
during out-of-order actions, or renamed after a conflict, see "Concurrent
changes") means that they are written by the file's next flush or on
unmount, not when the last handle is closed. Data written to the file is
never held back by the count.

## Finding new action files

Listing `actions/` is expensive in a big repository, especially over ssh, so
bucse-mount watches the directory and reads a file as soon as it is complete
(on the next tick, about once a second):

- **local:** inotify on `actions/`. An action file is written under its final
  name, so it is complete when it's closed after writing (`IN_CLOSE_WRITE`);
  a tar file of packed actions is renamed when complete (`IN_MOVED_TO`).
- **ssh:** `inotifywait` (inotify-tools) runs on the server, in an exec
  channel of the same ssh session, and reports the same events (and the
  removal or move of `actions/` itself, which it doesn't report otherwise). This needs a
  Linux server with inotify-tools and a shell; on an sftp-only server, or
  without inotifywait, starting the watch fails (after up to 5 seconds) and
  listing is used. The command ends when the channel's stdin is closed or
  inotifywait exits, killing its process group, so nothing stays behind on
  the server.

The watch is started before the first listing, so a file written in between
is either listed or reported. While it works, `actions/` is listed only
every `full_check_interval` seconds (`-I`, default 300), in case it missed
something; after an event queue overflow it is listed at once. Without a
watch (`-o no_watch`, the destination can't watch, or starting it failed) it
is listed every `check_interval` seconds (`-i`, default 10). If the watch
fails later (e.g. `actions/` was removed or moved, or inotifywait exited),
bucse-mount lists at once and then every `check_interval` seconds, until it is
remounted, or, for ssh, until it reconnects after a lost connection (see
"Lost ssh connection").

inotify only sees changes made through the local kernel: when other clients
write to the repository over a network filesystem (NFS, SMB, sshfs, ...),
use `-o no_watch`, or their actions are found only by the listing every
`full_check_interval` seconds.

A rejected file, or one that can't be read, is kept in a list and read again
every `check_interval` seconds without a listing, until it is accepted or
removed.

### The ssh watch command (stable)

Servers may allow this command and nothing else (a login shell that compares
the command and runs its own copy), so it is a stable interface: change it only
together with such servers, and note the change in the release notes.
bucse-mount sends, as an exec request on its ssh session:

```
exec sh -c '{ inotifywait -m -e close_write -e moved_to -e delete_self -e move_self --format "%e %f" -- "$1"; kill 0; } & read x; kill 0' sh PATH
```

- `PATH` is the repository's path from the URL followed by `/actions`
  (`ssh://HOST/data/repo` -> `/data/repo/actions`; after `/~/` it is
  relative, e.g. `repo/actions`), in single quotes, each `'` written as
  `'\''`.
- bucse-mount expects on stderr, within 5 seconds, `Watches established.`
  (as inotifywait writes it); otherwise, or if the channel closes, it lists
  instead. Anything else on stderr is logged.
- On stdout, a line `EVENTS NAME` per event: inotifywait's comma-separated
  event names (`CLOSE_WRITE,CLOSE`, `MOVED_TO`, `DELETE_SELF`, ...) and the
  file name.
- The command must end, with everything it started, when the channel's
  stdin is closed (bucse-mount exits or the connection is lost).

## Concurrent changes

Another client's action never drops local changes that haven't been flushed
yet (pending writes, a pending truncate, a file created but not flushed):

- **editFile:** the new content becomes the base, the local changes are
  applied on top of it when the file is flushed (a pending truncate sets its
  size: it cuts the new content, or extends it with zeroes).
- **addFile** of a file that was created locally but not flushed yet: if
  nothing was written to it, the added file is taken; otherwise the local one
  is kept and its flush writes an editFile.
- **removeFile:** the file is kept, and its flush adds it again.
- **removeDirectory** of a directory that isn't empty: the directory is kept.
  If it holds something that is in the repository (the other client hadn't
  seen it yet), every client keeps it. If it holds only local data, it is
  marked, and before the next action inside it an addDirectory is written
  for it (and for its marked parents).
- **addFile** of a path where a directory exists, or **addDirectory** where
  a file exists: if the existing entry is in the repository, the action is
  rejected (every client applies actions in the same order, so they all
  reject the same one). If it holds only local data (a file not flushed yet,
  or a directory marked as above), the local entry is renamed to
  `name.conflict` (`name.conflict2`, ... if that is taken), and its flush or
  next action writes it under the new name. FUSE operations are path based,
  so a file still open under the old name can't be written through that
  handle any more; its data is kept under the new name.
- An **addDirectory** of a directory that already exists keeps the existing
  one and its contents.
- An action inside a directory that is kept only for local data (marked, as
  above) is rejected, as on every other client, where the directory doesn't
  exist. Local entries in it are kept, so a file whose addFile is rejected
  stays unflushed, and its flush adds the directory and the file again.

The kernel keeps the attributes and directory entries bucse-mount returned
for 1 second (the FUSE defaults), and bucse-mount doesn't invalidate them
when it applies another client's action, so e.g. a `stat` can show the old
times or size for up to a second after the action is applied.

## Times

Each file and directory has an mtime and an atime, in nanoseconds since the
epoch (action times are in microseconds). An action that adds an entry sets
both to its time, an editFile sets the mtime. An action can carry `mtime` and
`atime` fields (in nanoseconds) to set them instead; older versions ignore
the fields, and skip a `setTimes` action, so they show the action times.

- **setTimes** is written by `utimens` (`touch`, `cp -p`, `tar x`,
  `rsync -t`). It sets only the times it carries, of a file or a directory
  (the path `""` is the root). A file with local changes is flushed first, so
  its editFile or addFile (which sets the mtime to the action time) comes
  before the setTimes. Like any action, a setTimes of an entry that isn't in
  the repository is rejected. `UTIME_NOW` is the action time.
- **rename** writes the addFile or editFile of the destination, and the
  addDirectory of a renamed directory, with the mtime of the source, so it is
  kept. A renamed file's addFile or editFile and the removeFile of the source
  are in one action file, so the file is never seen under both names (a
  renamed directory is moved file by file). A rename with `RENAME_EXCHANGE` of two files writes an editFile for
  each path, with the other file's content and mtime, both in one action
  file (pending writes of either file are flushed first); the atimes are
  swapped in memory only.

While a file has pending writes, its mtime is shown as the time of the last
one, in memory only; the flush then sets it to the action time. A stat doesn't
flush the file, since every flush rewrites the partial block at the end of the
file (a stat shows the size the pending writes extend the file to). A
stat gives a file's size in 512-byte blocks too (`st_blocks`, which `du`
adds up), rounded up: not the space the file takes in the repository.

The atime is saved only when `utimens` sets it: a read or a readdir updates it
in memory only, and a renamed entry keeps it until a remount. The ctime is
shown as the mtime. A directory's mtime doesn't change when entries are added
to it or removed from it.

## Free space

`statfs` (`df`) reports the space of the filesystem the repository is on:
`statvfs()` of the repository directory for the local destination,
`statvfs@openssh.com` for ssh. A server that doesn't support that extension
gives 1 PiB free, so that programs that check the free space before writing
don't refuse to. It doesn't account for bucse's own overhead.

That overhead is small for large files (56 bytes and up to 15 of padding
per block) but large for small ones: each file saved adds at least one
action file, and on the server each file takes whole filesystem blocks
(e.g. a 100-byte file copied by Windows Explorer through WSL takes 2
action files and a block, about 12 KiB on ext4). So a program that checks
the free space before a copy of many small files (Explorer does) can start
one that doesn't fit. `-o space_reserve=P%+SIZE` (e.g. `2%+256M`; `P%` or
`SIZE` alone also work, P is at most 50) reports P% of the total plus SIZE
less free and available than there is (at least 0), the total unchanged,
so the reserve counts as used. 2%+256M covers a copy of about 110000 small
files with a 50 GB limit. It only changes what statfs reports: writes can
still use the reserve. The 1 PiB of a destination that can't tell isn't
reduced.

## Out-of-order actions

An action file can arrive after actions with later times (a slow upload, a
client whose clock is behind, a tar file of packed actions). bucse-mount
then undoes every applied action ordered after the first new one, from the
last one, and applies them again together with the new ones, in the order of
their times. The result is the same as after a remount, which applies all the
actions in that order. This happens with the mutex held, so no operation sees
the tree in between.

Each action remembers, in memory only (not in the action file), how it
changed the tree and the state it replaced: e.g. an editFile the previous
content, a setTimes the previous times, a removeFile the removed file, a removeDirectory whether the
directory was removed or only kept for local data. A rejected action, or one
that changed nothing, is not undone. Undoing a local action works the same
way: the operation records it when it adds the action.

Since actions are undone from the last one, the tree is exactly as the action
left it, except for local changes that haven't been written yet. They are
kept, by the same rules as in "Concurrent changes": e.g. a file added by the
undone action that has unflushed changes is kept as a local file, which the
action takes again when it's applied again. A file created locally (not
flushed yet) where the undone action had removed a file or a directory is put
aside, and put back once all actions are applied again (taking the file
that is there then, if nothing was written to the local one).

## Threads and locking

libfuse runs operations in several threads (up to 64 with libfuse 3.12 or
newer, otherwise its default 10, so operations waiting for the network can
take them all), and a tick thread finds new action files. The tree and the
actions are guarded by one mutex, `bucseMutex`. A read holds it only to
find the blocks it needs; it fetches and decrypts them without it, so a
slow read doesn't block other operations. The tick thread lists, watches
and reads action files without it, and takes it to add each file's actions
and, once at the end of the tick, to apply them; meanwhile, actions can
wait in actionsPending while operations run.

A flush on close, on a read or when pending writes reach their limit
writes its blocks without `bucseMutex` too (and takes it again to write the
action file). Meanwhile, its file is marked as being flushed: an operation
that would change it, flush it or rename it (or a directory above it) waits
until the flush ends and runs again, and actions from other clients aren't
applied (they wait in actionsPending), so the file and its path don't change
under the flush. Operations that flush a file as one step of several
(truncate, unlink, utimens, rename) keep `bucseMutex` while they flush.
Action files are still written with `bucseMutex` held, so an operation that
writes one waits for a slow server with it.

Other locks, always taken after `bucseMutex`, never the other way round:

- the block mutex (`operations.c`): the cache, and the blocks being fetched.
  A block is fetched once; other threads that need it wait for it.
- the ssh mutex (`dest_ssh.c`): a libssh session must not be used by two
  threads at once, so ssh transfers still go one at a time. A reconnect is
  done with it held. With libssh
  0.11 or newer, a transfer sends up to 16 sftp requests before it waits for
  a reply, so it takes about one round trip instead of one per request
  (older versions send one 32 KB request at a time).
- the sync mutex (`dest_local.c`): whether blocks were written since
  `storage/` was last synced, held during the sync, since flushes write
  blocks in parallel.
- the handled mutex (`actionFiles.c`): the names of the action files
  already handled. A file written by this client is marked handled with
  `bucseMutex` held, so the tick checks again with it held before it adds a
  file's actions.

## Read-only mounts

With `-R` (`--read_only`, `-o ro`) or a snapshot (see below), the kernel
mounts the filesystem read only too, so `access(W_OK)` fails and
`/proc/mounts` shows `ro`. The operations still check it themselves, since root
can remount it `rw`.

## Zone.Identifier files

When Windows Explorer copies a file downloaded from the internet into a
mount in WSL, WSL's file server stores its "downloaded from the internet"
mark as another file, `NAME:Zone.Identifier`. With `-o no_zone_identifier`
(off by default) bucse-mount refuses to create a file with such a name, or
to rename one to it, with `EINVAL` (tested on Windows: Explorer then skips
the mark silently and copies the file). Only new names are refused: files that
are already in the repository, or that other clients add, work as usual, also
when a directory that holds them is renamed.

## Historic snapshots

`bucse-mount -S TIME` (`--snapshot=TIME`, `-o snapshot=TIME`) mounts the
repository as it was at TIME, a UTC time in the ISO 8601 format
`YYYY-MM-DDTHH:MM:SS[.ffffff]Z` (e.g. `2026-01-31T18:30:00Z`; `date -u
+%FT%TZ` prints the current one). Every action with a later time is ignored,
also one found while it is mounted; an action at exactly TIME is applied.
bucse writes all the actions of an action file with the same time, so an
operation that writes several (a rename) is in the snapshot as a whole or not
at all. A snapshot is always read only, like `-R`.

The snapshot follows action times, not when the actions were uploaded: an
action that arrives later with an earlier time (e.g. from a client that was
offline) is in it, so the same snapshot can show more after it does. Action
times come from the clients' clocks, pushed forward by the Lamport clock (see
"Action time"), so with a client whose clock is far ahead they can be later
than when the actions were done, and a snapshot then misses them.

## Non-goals

- `RENAME_EXCHANGE` of a directory (with another directory or with a file)
  is not supported, it fails with `EINVAL` (what `renameat2()` returns when a
  filesystem doesn't support a flag). Entries are identified by their paths, so swapping a directory would
  mean rewriting every entry under both directories, and all of it would
  have to fit in one action file. Local filesystems swap two directory
  entries instead; most network and FUSE filesystems don't support
  `RENAME_EXCHANGE` at all. `RENAME_WHITEOUT` and unknown flags fail with
  `EINVAL` too.
- bucse is not meant to be a general-purpose network filesystem. Still,
  using it like one is a good way to test how robust it is.
