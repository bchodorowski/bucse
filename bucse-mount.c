/*
 * bucse-mount.c
 *
 * Main file of the fuse application used to mount bucse filesystems.
 */

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <signal.h>
#include <unistd.h>
#include <sys/time.h>
#include <sys/prctl.h>
#include <sys/statvfs.h>

#include <fuse_lowlevel.h>
#include <fuse.h>

#include <json.h>

#include <pthread.h>

#include "dynarray.h"
#include "filesystem.h"
#include "actions.h"

#include "conf.h"
#include "passphrase.h"
#include "log.h"
#include "cache.h"
#include "tar.h"
#include "time.h"
#include "fuseLoop.h"

#include "destinations/dest.h"
#include "destinations/actionFiles.h"
#include "encryption/encr.h"

#include "operations/operations.h" // TODO: remove?
#include "operations/getattr.h"
#include "operations/flush.h"
#include "operations/readdir.h"
#include "operations/open.h"
#include "operations/create.h"
#include "operations/release.h"
#include "operations/read.h"
#include "operations/write.h"
#include "operations/unlink.h"
#include "operations/mkdir.h"
#include "operations/rmdir.h"
#include "operations/truncate.h"
#include "operations/utimens.h"
#include "operations/rename.h"
#include "operations/statfs.h"
#include "operations/init.h"

uid_t cachedUid;
gid_t cachedGid;

// Writes the changes that aren't written yet, e.g. because a flush failed.
static void recursivelyFlushFilesystem(FilesystemDir* dir) {
	for (int i=0; i<dir->dirs.len; i++) {
		recursivelyFlushFilesystem(dir->dirs.objects[i]);
	}
	for (int i=0; i<dir->files.len; i++) {
		flushFile((FilesystemFile*)dir->files.objects[i]);
	}
}

static void recursivelyFreeFilesystem(FilesystemDir* dir) {
	for (int i=0; i<dir->dirs.len; i++) {
		recursivelyFreeFilesystem(dir->dirs.objects[i]);
	}
	for (int i=0; i<dir->files.len; i++) {
		free(dir->files.objects[i]);
	}
	
	freeDynArray(&dir->dirs);
	freeDynArray(&dir->files);
	free(dir);
}

extern Destination destinationLocal;
extern Destination destinationSsh;

Destination *destination;
Encryption *encryption;
static pthread_t tickThread;
// set only once tickThread was created, so that it is joined only then
static int tickThreadStarted = 0;

static pthread_mutex_t shutdownMutex;
static int shutdownTicking = 0;

static int actionAddedDecryptOneAction(char* actionName, char* buf, size_t size)
{
	size_t decryptedBufLen = MAX_ACTION_LEN + DECRYPTED_BUFFER_MARGIN;
	char* decryptedBuf = malloc(decryptedBufLen);
	if (decryptedBuf == NULL) {
		logPrintf(LOG_ERROR, "actionAddedDecryptOneAction: malloc(): %s\n", strerror(errno));
		return ACTION_FILE_NO_MEMORY;
	}

	int result = encryption->decrypt(EncrAction, NULL, buf, size,
		decryptedBuf, &decryptedBufLen);

	if (result != 0) {
		logPrintf(LOG_ERROR, "actionAddedDecryptOneAction: decrypt failed: %d\n", result);
		free(decryptedBuf);
		return 2;
	}
	result = actionAdded(actionName, decryptedBuf, decryptedBufLen);
	free(decryptedBuf);
	return result;
}

static int actionAddedDecryptTarEntry(char* actionName, char* buf, size_t size)
{
	int result = actionAddedDecryptOneAction(actionName, buf, size);
	return result == ACTION_FILE_NO_MEMORY ? TAR_ENTRY_RETRY : result;
}

static int endsWithTar(const char* buf) {
    size_t lenBuf = strlen(buf);

    if (lenBuf < 4) {
        return 0;
    }
    // Compare the end of buf to suffix
    return strcmp(buf + lenBuf - 4, ".tar") == 0;
}

static int actionAddedDecrypt(char* actionName, char* buf, size_t size)
{
	if (endsWithTar(actionName)) {
		int result = forEveryFileInTar(buf, size, actionAddedDecryptTarEntry);
		if (result != 0) {
			logPrintf(LOG_ERROR, "actionAddedDecrypt: tar file handling failed: %d\n", result);
		}
		return result;
	} else {
		return actionAddedDecryptOneAction(actionName, buf, size);
	}
}


struct fuse_operations bucse_oper = {
	.getattr = bucse_getattr_guarded,
	.open = bucse_open_guarded,
	.create = bucse_create_guarded,
	.release = bucse_release_guarded,
	.read = bucse_read_guarded,
	.readdir = bucse_readdir_guarded,
	.write = bucse_write_guarded,
	.unlink = bucse_unlink_guarded,
	.mkdir = bucse_mkdir_guarded,
	.rmdir = bucse_rmdir_guarded,
	.truncate = bucse_truncate_guarded,
	.utimens = bucse_utimens_guarded,
	.rename = bucse_rename_guarded,
	.flush = bucse_flush_guarded,
	.statfs = bucse_statfs,
	.init = bucse_init_guarded,
};

enum {
	KEY_HELP,
	KEY_VERSION,
};

#define BUCSE_OPT(t, p, v) { t, offsetof(struct bucse_config, p), v }

static struct fuse_opt bucse_opts[] = {
	BUCSE_OPT("repository=%s", repository, 0),
	BUCSE_OPT("-r %s", repository, 0),
	BUCSE_OPT("verbose=%d", verbose, 0),
	BUCSE_OPT("-v %d", verbose, 0),
	BUCSE_OPT("passphrase=%s", passphrase, 0),
	BUCSE_OPT("-p %s", passphrase, 0),
	BUCSE_OPT("passphrase_file=%s", passphraseFile, 0),
	BUCSE_OPT("-P %s", passphraseFile, 0),
	// not also "--passphrase-file %s": fuse_opt_parse() applies every
	// template that matches, and that one would take
	// "--passphrase-file=FILE" too, with "=FILE" as the value
	BUCSE_OPT("--passphrase-file=%s", passphraseFile, 0),
	BUCSE_OPT("ro", readOnly, 1),
	BUCSE_OPT("-R", readOnly, 1),
	BUCSE_OPT("--read_only", readOnly, 1),
	BUCSE_OPT("check_interval=%d", checkInterval, 0),
	BUCSE_OPT("-i %d", checkInterval, 0),
	BUCSE_OPT("full_check_interval=%d", fullCheckInterval, 0),
	BUCSE_OPT("-I %d", fullCheckInterval, 0),
	BUCSE_OPT("no_watch", noWatch, 1),
	BUCSE_OPT("-W", noWatch, 1),
	BUCSE_OPT("no_zone_identifier", noZoneIdentifier, 1),
	BUCSE_OPT("space_reserve=%s", spaceReserve, 0),
	BUCSE_OPT("snapshot=%s", snapshot, 0),
	BUCSE_OPT("-S %s", snapshot, 0),
	// see --passphrase-file=
	BUCSE_OPT("--snapshot=%s", snapshot, 0),
	BUCSE_OPT("encryption=%s", encryption, 0),
	BUCSE_OPT("-e %s", encryption, 0),
	// see --passphrase-file=
	BUCSE_OPT("--encryption=%s", encryption, 0),
	BUCSE_OPT("log_file=%s", logFile, 0),
	BUCSE_OPT("-l %s", logFile, 0),
	// see --passphrase-file=
	BUCSE_OPT("--log-file=%s", logFile, 0),
	BUCSE_OPT("ssh_identity=%s", sshIdentity, 0),
	BUCSE_OPT("-k %s", sshIdentity, 0),
	// see --passphrase-file=
	BUCSE_OPT("--ssh-identity=%s", sshIdentity, 0),
	BUCSE_OPT("ssh_known_hosts=%s", sshKnownHosts, 0),
	BUCSE_OPT("-H %s", sshKnownHosts, 0),
	// see --passphrase-file=
	BUCSE_OPT("--ssh-known-hosts=%s", sshKnownHosts, 0),

	FUSE_OPT_KEY("-V",             KEY_VERSION),
	FUSE_OPT_KEY("--version",      KEY_VERSION),
	FUSE_OPT_KEY("-h",             KEY_HELP),
	FUSE_OPT_KEY("--help",         KEY_HELP),
	FUSE_OPT_END
};

static int bucse_opt_proc(void *data, const char *arg, int key, struct fuse_args *outargs)
{
	switch (key) {
	case KEY_HELP:
		fuse_opt_add_arg(outargs, "-h");
		fuse_main(outargs->argc, outargs->argv, &bucse_oper, NULL);
		fprintf(stdout,
				"\n"
				"bucse options:\n"
				"    -o repository=STRING   target repository address\n"
				"                           can be a directory for local repositories\n"
				"                           use URL starting with ssh:// for ssh repositories\n"
				"    -r STRING              same as '-orepository=STRING'\n"
				"    -o verbose=INTEGER     verbosity level (default: 2)\n"
				"                           0 -- errors\n"
				"                           1 -- all the above + warnings\n"
				"                           2 -- all the above + notes\n"
				"                           3 -- all the above + debug messages\n"
				"                           4 -- all the above + verbose debug messages\n"
				"    -v INTEGER             same as '-overbose=INTEGER'\n"
				"    -o passphrase_file=FILE\n"
				"                           read the passphrase from the first line of FILE\n"
				"                           ('-' for stdin); without a passphrase option it's\n"
				"                           asked for on the terminal\n"
				"    -P FILE                same as '-opassphrase_file=FILE'\n"
				"    --passphrase-file=FILE same as '-opassphrase_file=FILE'\n"
				"    -o passphrase=STRING   target repository passphrase; insecure: other\n"
				"                           local users can see it, and it stays in the\n"
				"                           shell history\n"
				"    -p STRING              same as '-opassphrase=STRING'\n"
				"    -o ro                  read only mode\n"
				"    -R                     same as '-oro'\n"
				"    --read_only            same as '-oro'\n"
				"    -o check_interval=INTEGER\n"
				"                           how often to list the repository's action\n"
				"                           files to find new ones, in seconds, when they\n"
				"                           aren't watched (default: 10); also how often\n"
				"                           files that couldn't be read are read again\n"
				"    -i INTEGER             same as '-ocheck_interval=INTEGER'\n"
				"    -o full_check_interval=INTEGER\n"
				"                           how often to list them when they are watched\n"
				"                           (inotify; for ssh, inotifywait on the server),\n"
				"                           in case the watch missed something, in seconds\n"
				"                           (default: 300)\n"
				"    -I INTEGER             same as '-ofull_check_interval=INTEGER'\n"
				"    -o no_watch            don't watch for new action files, only list\n"
				"                           them every check_interval seconds (e.g. when\n"
				"                           other clients write to the repository over a\n"
				"                           network filesystem, which inotify doesn't see)\n"
				"    -W                     same as '-ono_watch'\n"
				"    -o snapshot=TIME       mount the repository read only, as it was at\n"
				"                           TIME: a UTC time YYYY-MM-DDTHH:MM:SS[.ffffff]Z,\n"
				"                           e.g. 2026-01-31T18:30:00Z (date -u +%%FT%%TZ\n"
				"                           prints the current one); actions with a later\n"
				"                           time are ignored\n"
				"    -S TIME                same as '-osnapshot=TIME'\n"
				"    --snapshot=TIME        same as '-osnapshot=TIME'\n"
				"    -o encryption=STRING   the encryption the repository must use: aes-gcm\n"
				"                           (the default), aes or none; bucse-mount refuses\n"
				"                           a repository with another one, since the server\n"
				"                           could change it to a weaker one\n"
				"    -e STRING              same as '-oencryption=STRING'\n"
				"    --encryption=STRING    same as '-oencryption=STRING'\n");
		// two strings: C99 compilers needn't support longer ones
		fprintf(stdout,
				"    -o log_file=FILE       log to FILE (appended to) instead of stdout,\n"
				"                           also when running in the background\n"
				"    -l FILE                same as '-olog_file=FILE'\n"
				"    --log-file=FILE        same as '-olog_file=FILE'\n"
				"    -o no_zone_identifier  refuse new files named *:Zone.Identifier, which\n"
				"                           Windows adds to files copied into a mount in WSL\n"
				"    -o space_reserve=P%%+SIZE\n"
				"                           report P%% of the space plus SIZE (K, M, G or\n"
				"                           T) less free than there is, e.g. 2%%+256M, so\n"
				"                           that programs that check the free space don't\n"
				"                           start a copy that bucse's own files (actions,\n"
				"                           encryption) would make too large; P%% or SIZE\n"
				"                           alone is fine too\n"
				"    -o ssh_identity=FILE   for an ssh:// repository: log in with the\n"
				"                           private key FILE only (unencrypted), instead of\n"
				"                           the ssh agent and the default keys in ~/.ssh\n"
				"    -k FILE                same as '-ossh_identity=FILE'\n"
				"    --ssh-identity=FILE    same as '-ossh_identity=FILE'\n"
				"    -o ssh_known_hosts=FILE\n"
				"                           for an ssh:// repository: check the server's\n"
				"                           host key against FILE only, instead of\n"
				"                           ~/.ssh/known_hosts; an unknown host fails\n"
				"                           instead of being asked about\n"
				"    -H FILE                same as '-ossh_known_hosts=FILE'\n"
				"    --ssh-known-hosts=FILE same as '-ossh_known_hosts=FILE'\n");
		exit(0);

	case KEY_VERSION:
		fprintf(stdout, "bucse version %s\n", PACKAGE_VERSION);
		fuse_opt_add_arg(outargs, "--version");
		fuse_main(outargs->argc, outargs->argv, &bucse_oper, NULL);
		exit(0);
	}
	return 1;
}

// Applies the actions waiting in actionsPending, unless a flush is writing
// blocks without bucseMutex: its file must not change meanwhile.
static void applyActionsAdded()
{
	if (flushesRunning == 0) {
		flushActionsAdded();
	}
}

void* tickThreadFunc(void* param)
{
	for (;;) {
		pthread_mutex_lock(&shutdownMutex);
		if (shutdownTicking) {
			pthread_mutex_unlock(&shutdownMutex);
			break;
		}
		pthread_mutex_unlock(&shutdownMutex);

		// takes bucseMutex itself, only while it changes the tree
		int tickResult = destination->tick();
		// actions that couldn't be applied yet (out of memory, or a flush
		// was running)
		pthread_mutex_lock(&bucseMutex);
		applyActionsAdded();
		pthread_mutex_unlock(&bucseMutex);

		if (tickResult != 0) {
			break;
		}
		sleep(1);
	}
	return 0;
}

// libfuse's messages, into the log file; libfuse writes a line in pieces,
// so they are collected until its newline
static pthread_mutex_t fuseLogMutex = PTHREAD_MUTEX_INITIALIZER;
static char fuseLogLine[1024];
static size_t fuseLogLineLen = 0;

static void fuseLogFunc(enum fuse_log_level level, const char *fmt, va_list ap)
{
	pthread_mutex_lock(&fuseLogMutex);
	size_t room = sizeof(fuseLogLine) - fuseLogLineLen;
	int n = vsnprintf(fuseLogLine + fuseLogLineLen, room, fmt, ap);
	if (n > 0) {
		fuseLogLineLen += (size_t)n < room ? (size_t)n : room - 1;
	}
	if (fuseLogLineLen > 0 && (fuseLogLine[fuseLogLineLen - 1] == '\n'
			|| fuseLogLineLen == sizeof(fuseLogLine) - 1)) {
		int verbosity = LOG_DEBUG;
		if (level <= FUSE_LOG_ERR) {
			verbosity = LOG_ERROR;
		} else if (level == FUSE_LOG_WARNING) {
			verbosity = LOG_WARNING;
		} else if (level <= FUSE_LOG_INFO) {
			verbosity = LOG_NOTE;
		}
		logPrintf(verbosity, "%s%s", fuseLogLine,
			fuseLogLine[fuseLogLineLen - 1] == '\n' ? "" : "\n");
		fuseLogLineLen = 0;
	}
	pthread_mutex_unlock(&fuseLogMutex);
}

int bucse_fuse_main(int argc, char *argv[], const struct fuse_operations *op,
		size_t op_size, void *user_data)
{
	struct fuse_args args = FUSE_ARGS_INIT(argc, argv);
	struct fuse *fuse;
	struct fuse_cmdline_opts opts;
	int res;

	// -h/--help and -V/--version never get here: bucse_opt_proc() handles
	// them (with libfuse's fuse_main()) and exits
	if (fuse_parse_cmdline(&args, &opts) != 0)
		return 1;

	if (!opts.mountpoint) {
		fuse_log(FUSE_LOG_ERR, "no mountpoint specified\n");
		res = 2;
		goto out1;
	}

	// libfuse leaves a "--" in args if there is also a "-o" option, and
	// fuse_new() then rejects the options after it. The mountpoint is
	// already taken out, so it isn't needed any more.
	for (int i = 1; i < args.argc; i++) {
		if (strcmp(args.argv[i], "--") == 0) {
			free(args.argv[i]);
			// with the NULL at the end
			memmove(&args.argv[i], &args.argv[i + 1],
				(args.argc - i) * sizeof(char*));
			args.argc--;
			break;
		}
	}

	// the kernel's read-only flag, so that e.g. access(W_OK) fails too. Added
	// here, where the mountpoint (and a "--" before it) is already parsed;
	// as the last option it overrides "-o rw".
	if (confIsReadOnly() && fuse_opt_add_arg(&args, "-oro") != 0) {
		res = 3;
		goto out1;
	}

	fuse = fuse_new(&args, op, op_size, user_data);
	if (fuse == NULL) {
		res = 3;
		goto out1;
	}

	if (fuse_mount(fuse,opts.mountpoint) != 0) {
		res = 4;
		goto out2;
	}

	
	// call postInit()
	{
		int tickResult = destination->postInit();
		if (tickResult != 0) {
			res = 5;
			goto out3;
		}
	}

	if (fuse_daemonize(opts.foreground) != 0) {
		res = 6;
		goto out3;
	}
	// the daemon is a forked child, which doesn't keep the parent's mlock()
	encryption->lock();

	// initialize destination thread
	if (destination->isTickable()) {
		int ret = pthread_create(&tickThread, NULL, tickThreadFunc, NULL);
		if (ret != 0) {
			fuse_log(FUSE_LOG_ERR, "bucse_fuse_main: pthread_create: %d\n", ret);
			res = 7;
			goto out3;
		}
		tickThreadStarted = 1;
	}

	struct fuse_session *se = fuse_get_session(fuse);
	if (fuse_set_signal_handlers(se) != 0) {
		res = 8;
		goto out3;
	}

	if (opts.singlethread)
		res = fuse_loop(fuse);
	else
		res = fuseLoopMt(se, opts.clone_fd, opts.max_idle_threads);
	if (res)
		res = 9;

	fuse_remove_signal_handlers(se);
out3:
	fuse_unmount(fuse);
out2:
	fuse_destroy(fuse);
out1:
	free(opts.mountpoint);
	fuse_opt_free_args(&args);
	return res;
}

#define MAX_REPOSITORY_JSON_LEN (1024 * 1024)
// Sets encryption; the caller opens it with *repositoryJsonPtr and puts it.
int parseRepositoryJsonFile(json_object** repositoryJsonPtr) {
	char* repositoryJsonFileContents = malloc(MAX_REPOSITORY_JSON_LEN);
	if (repositoryJsonFileContents == NULL) {
		logPrintf(LOG_ERROR, "malloc(): %s\n", strerror(errno));
		return 1;
	}
	size_t repositoryJsonFileLen = MAX_REPOSITORY_JSON_LEN;

	int err = destination->getRepositoryJsonFile(repositoryJsonFileContents, &repositoryJsonFileLen);
	if (err != 0) {
		logPrintf(LOG_ERROR, "destination->getRepositoryJsonFile(): %d\n", err);

		free(repositoryJsonFileContents);
		return 2;
	}

	json_tokener* tokener = json_tokener_new();
	json_object* repositoryJson = json_tokener_parse_ex(tokener, repositoryJsonFileContents, repositoryJsonFileLen);

	free(repositoryJsonFileContents);

	if (repositoryJson == NULL) {
		logPrintf(LOG_ERROR, "json_tokener_parse_ex(): %s\n", json_tokener_error_desc(json_tokener_get_error(tokener)));
		json_tokener_free(tokener);
		return 3;
	}
	json_tokener_free(tokener);

	json_object* encryptionField;
	if (json_object_object_get_ex(repositoryJson, "encryption", &encryptionField) == 0) {
		logPrintf(LOG_ERROR, "repository object doesn't have 'encryption' field\n");
		json_object_put(repositoryJson);
		return 4;
	}

	if (json_object_get_type(encryptionField) != json_type_string) {
		logPrintf(LOG_ERROR, "'encryption' field is not a string\n");
		json_object_put(repositoryJson);
		return 5;
	}

	encryption = getEncryptionByName(json_object_get_string(encryptionField));
	if (encryption == NULL) {
		json_object_put(repositoryJson);
		return 6;
	}

	*repositoryJsonPtr = repositoryJson;
	return 0;
}

#define MAX_REPOSITORY_LEN (1024 * 1024)
int parseRepositoryFile() {
	char* repositoryFileContents = malloc(MAX_REPOSITORY_LEN);
	if (repositoryFileContents == NULL) {
		logPrintf(LOG_ERROR, "malloc(): %s\n", strerror(errno));
		return 1;
	}
	size_t repositoryFileLen = MAX_REPOSITORY_LEN;

	int err = destination->getRepositoryFile(repositoryFileContents, &repositoryFileLen);
	if (err != 0) {
		logPrintf(LOG_ERROR, "destination->getRepositoryFile(): %d\n", err);

		free(repositoryFileContents);
		return 2;
	}

	size_t decryptedBufLen = MAX_REPOSITORY_LEN + DECRYPTED_BUFFER_MARGIN;
	char* decryptedBuf = malloc(decryptedBufLen);
	if (decryptedBuf == NULL) {
		logPrintf(LOG_ERROR, "parseRepositoryFile: malloc(): %s\n", strerror(errno));

		free(repositoryFileContents);
		return 3;
	}

	int result = encryption->decrypt(EncrRepository, NULL,
		repositoryFileContents, repositoryFileLen,
		decryptedBuf, &decryptedBufLen);

	if (result != 0) {
		logPrintf(LOG_ERROR, "parseRepositoryFile: decrypt failed: %d\n", result);

		free(repositoryFileContents);
		free(decryptedBuf);
		return 4;
	}

	json_tokener* tokener = json_tokener_new();
	json_object* repository = json_tokener_parse_ex(tokener, decryptedBuf, decryptedBufLen);

	free(repositoryFileContents);
	free(decryptedBuf);

	if (repository == NULL) {
		logPrintf(LOG_ERROR, "json_tokener_parse_ex(): %s\n", json_tokener_error_desc(json_tokener_get_error(tokener)));
		json_tokener_free(tokener);
		return 5;
	}
	json_tokener_free(tokener);

	json_object* timeField;
	if (json_object_object_get_ex(repository, "time", &timeField) == 0) {
		logPrintf(LOG_ERROR, "repository object doesn't have 'time' field\n");
		json_object_put(repository);
		return 6;
	}

	if (json_object_get_type(timeField) != json_type_int) {
		logPrintf(LOG_ERROR, "'time' field is not an integer\n");
		json_object_put(repository);
		return 7;
	}
	int64_t time = json_object_get_int64(timeField);

	root->mtime = root->atime = microsecondsToNanoseconds(time);

	json_object_put(repository);
	return 0;
}

// Zeroes the values of passphrase= in a -o option group, e.g.
// "ro,passphrase=secret". Like fuse_opt_parse(), takes "\," as an escaped
// comma, not as the end of an option.
static void hideOptionGroupPassphrase(char* p)
{
	while (*p) {
		int secret = (strncmp(p, "passphrase=", strlen("passphrase=")) == 0);
		if (secret) {
			p += strlen("passphrase=");
		}
		while (*p && *p != ',') {
			if (*p == '\\' && p[1] != '\0') {
				if (secret) {
					*p = 0;
				}
				p++;
			}
			if (secret) {
				*p = 0;
			}
			p++;
		}
		if (*p == ',') {
			p++;
		}
	}
}

// Zeroes a passphrase given with -p or -o passphrase= in the original argv
// strings, which /proc/<pid>/cmdline (and ps) shows to every local user for
// as long as the process runs. fuse_opt_parse() has already copied the
// passphrase. It's visible until this runs, and stays in the shell history,
// so this only limits the damage.
static void hideCommandLinePassphrase(int argc, char** argv)
{
	int i;
	for (i = 1; i < argc; i++) {
		char* arg = argv[i];
		if (strcmp(arg, "--") == 0) {
			// the rest aren't options
			return;
		}
		if (strcmp(arg, "-p") == 0) {
			if (i + 1 < argc) {
				wipeMemory(argv[i + 1], strlen(argv[i + 1]));
				i++;
			}
		} else if (strncmp(arg, "-p", 2) == 0) {
			wipeMemory(arg + 2, strlen(arg + 2));
		} else if (strcmp(arg, "-o") == 0) {
			if (i + 1 < argc) {
				hideOptionGroupPassphrase(argv[i + 1]);
				i++;
			}
		} else if (strncmp(arg, "-o", 2) == 0) {
			hideOptionGroupPassphrase(arg + 2);
		} else if (strcmp(arg, "-r") == 0 || strcmp(arg, "-v") == 0
				|| strcmp(arg, "-i") == 0 || strcmp(arg, "-P") == 0
				|| strcmp(arg, "-S") == 0 || strcmp(arg, "-e") == 0
				|| strcmp(arg, "-l") == 0 || strcmp(arg, "-k") == 0
				|| strcmp(arg, "-H") == 0) {
			// the next argument is this option's value, not an option
			i++;
		}
	}
}

int main(int argc, char** argv)
{
	// no core dumps (nor ptrace by other processes of the user): memory
	// holds the keys and plaintext
	prctl(PR_SET_DUMPABLE, 0);
	// past a file size limit (ulimit -f) a write fails with EFBIG instead of
	// killing bucse-mount
	signal(SIGXFSZ, SIG_IGN);

	cachedUid = geteuid();
	cachedGid = getegid();

	root = malloc(sizeof(FilesystemDir));
	if (root == NULL) {
		logPrintf(LOG_ERROR, "malloc(): %s\n", strerror(errno));
		return 1;
	}
	memset(root, 0, sizeof(FilesystemDir));

	struct fuse_args args = FUSE_ARGS_INIT(argc, argv);

	confInit();

	fuse_opt_parse(&args, &conf, bucse_opts, bucse_opt_proc);

	// fuse_opt_parse() copied every argument it keeps, so the originals
	// can be overwritten
	hideCommandLinePassphrase(argc, argv);

	// before fuse_daemonize(), which sends stdout to /dev/null and changes
	// the working directory
	if (conf.logFile != NULL) {
		if (logOpenFile(conf.logFile) != 0) {
			recursivelyFreeFilesystem(root);
			fuse_opt_free_args(&args);
			confCleanup();
			return 2;
		}
		fuse_set_log_func(fuseLogFunc);
	}

	if (conf.passphrase != NULL && conf.passphraseFile != NULL) {
		logPrintf(LOG_ERROR, "give either a passphrase or a passphrase file, not both\n");
		recursivelyFreeFilesystem(root);
		fuse_opt_free_args(&args);
		confCleanup();
		return 2;
	}
	if (conf.passphrase != NULL) {
		logPrintf(LOG_WARNING, "a passphrase given on the command line can be seen "
			"by other local users, and stays in the shell history; leave it out to "
			"be asked for it, or use -P FILE\n");
	}

	if (conf.repository == NULL) {
		logPrintf(LOG_ERROR, "no repository specified\n");
		recursivelyFreeFilesystem(root);
		fuse_opt_free_args(&args);
		confCleanup();
		return 2;
	}
	if (conf.checkInterval < 1) {
		logPrintf(LOG_ERROR, "check interval must be at least 1 second\n");
		recursivelyFreeFilesystem(root);
		fuse_opt_free_args(&args);
		confCleanup();
		return 2;
	}
	if (conf.fullCheckInterval < 1) {
		logPrintf(LOG_ERROR, "full check interval must be at least 1 second\n");
		recursivelyFreeFilesystem(root);
		fuse_opt_free_args(&args);
		confCleanup();
		return 2;
	}
	if (conf.snapshot != NULL) {
		int64_t snapshotTime;
		if (parseUtcTime(conf.snapshot, &snapshotTime) != 0) {
			logPrintf(LOG_ERROR, "invalid snapshot time '%s', expected a UTC time "
				"YYYY-MM-DDTHH:MM:SS[.ffffff]Z, e.g. 2026-01-31T18:30:00Z\n", conf.snapshot);
			recursivelyFreeFilesystem(root);
			fuse_opt_free_args(&args);
			confCleanup();
			return 2;
		}
		setSnapshotTime(snapshotTime);
		logPrintf(LOG_NOTE, "mounting a read-only snapshot of the repository at %s\n",
			conf.snapshot);
	}
	if (conf.spaceReserve != NULL) {
		unsigned percent;
		uint64_t bytes;
		if (parseSpaceReserve(conf.spaceReserve, &percent, &bytes) != 0) {
			logPrintf(LOG_ERROR, "invalid space reserve '%s', expected P%%, SIZE or "
				"P%%+SIZE with P from 0 to 50 and SIZE in bytes or with K, M, G or T, "
				"e.g. 2%%+256M\n", conf.spaceReserve);
			recursivelyFreeFilesystem(root);
			fuse_opt_free_args(&args);
			confCleanup();
			return 2;
		}
		setSpaceReserve(percent, bytes);
	}
	if (conf.encryption != NULL && getEncryptionByName(conf.encryption) == NULL) {
		recursivelyFreeFilesystem(root);
		fuse_opt_free_args(&args);
		confCleanup();
		return 2;
	}
	if (cacheInit() != 0) {
		logPrintf(LOG_ERROR, "cache initialization failed\n");
		recursivelyFreeFilesystem(root);
		fuse_opt_free_args(&args);
		confCleanup();
		return 3;
	}

	getDestinationByPathPrefix(&destination,
		&conf.repositoryRealPath, conf.repository);
	int err = destination->init(conf.repositoryRealPath);

	if (err != 0) {
		logPrintf(LOG_ERROR, "destination->init(): %d\n", err);
		cacheCleanup();
		recursivelyFreeFilesystem(root);
		actionsCleanup();
		fuse_opt_free_args(&args);
		confCleanup();
		return 4;
	}
	destination->setCallbackActionAdded(&actionAddedDecrypt);
	destination->setCallbackFlushActionsAdded(&applyActionsAdded);
	actionFilesSetTreeMutex(&bucseMutex);

	json_object* repositoryJson = NULL;
	if (parseRepositoryJsonFile(&repositoryJson) != 0) {
		logPrintf(LOG_ERROR, "parseRepositoryJsonFile() failed\n");

		cacheCleanup();
		recursivelyFreeFilesystem(root);
		destination->shutdown();
		actionsCleanup();
		fuse_opt_free_args(&args);
		confCleanup();
		return 5;
	}

	// repository.json isn't authenticated: a server could switch the
	// repository to a weaker encryption, to get new data in plaintext or
	// encrypted with aes
	const char* expected = conf.encryption != NULL ? conf.encryption : "aes-gcm";
	if (encryption != getEncryptionByName(expected)) {
		logPrintf(LOG_ERROR, "the repository doesn't use the %s encryption "
			"(see repository.json); if that's expected, give its encryption with "
			"-e\n", expected);

		json_object_put(repositoryJson);
		cacheCleanup();
		recursivelyFreeFilesystem(root);
		destination->shutdown();
		actionsCleanup();
		fuse_opt_free_args(&args);
		confCleanup();
		return 6;
	}

	if (encryption->needsPassphrase() && conf.passphrase == NULL) {
		if (conf.passphraseFile != NULL) {
			conf.passphrase = readPassphraseFile(conf.passphraseFile);
		} else if (passphraseTerminalAvailable()) {
			conf.passphrase = readPassphraseTerminal(0);
		}

		if (conf.passphrase == NULL) {
			logPrintf(LOG_ERROR, "Encryption needs a passphrase\n");

			json_object_put(repositoryJson);
			cacheCleanup();
			recursivelyFreeFilesystem(root);
			destination->shutdown();
			actionsCleanup();
			fuse_opt_free_args(&args);
			confCleanup();
			return 7;
		}
	}

	err = encryption->open(repositoryJson, conf.passphrase);
	json_object_put(repositoryJson);
	// not needed any more: the backend keeps what it needs
	if (conf.passphrase != NULL) {
		wipeMemory(conf.passphrase, strlen(conf.passphrase));
		free(conf.passphrase);
		conf.passphrase = NULL;
	}
	if (err != 0) {
		logPrintf(LOG_ERROR, "opening the encryption failed: %d\n", err);

		encryption->close();
		cacheCleanup();
		recursivelyFreeFilesystem(root);
		destination->shutdown();
		actionsCleanup();
		fuse_opt_free_args(&args);
		confCleanup();
		return 9;
	}

	err = parseRepositoryFile();
	if (err != 0) {
		logPrintf(LOG_ERROR, "parseRepositoryFile() failed\n");
		if (err == 4) {
			logPrintf(LOG_ERROR, "Is the passphrase correct?\n");
		}

		encryption->close();
		cacheCleanup();
		recursivelyFreeFilesystem(root);
		destination->shutdown();
		actionsCleanup();
		fuse_opt_free_args(&args);
		confCleanup();
		return 8;
	}

	int fuse_stat;
	fuse_stat = bucse_fuse_main(args.argc, args.argv, &bucse_oper, sizeof(bucse_oper), NULL);
	logPrintf(LOG_DEBUG, "fuse_main returned %d\n", fuse_stat);
	pthread_mutex_lock(&shutdownMutex);
	shutdownTicking = 1;
	pthread_mutex_unlock(&shutdownMutex);

	// bucse_fuse_main() may return before creating the thread (e.g. the
	// mount failed), or the destination may not be tickable
	if (tickThreadStarted) {
		int ret = pthread_join(tickThread, NULL);
		if (ret != 0) {
			logPrintf(LOG_ERROR, "pthread_join: %d\n", ret);
		}
	}

	// a flush looks paths up in the tree, so the whole tree is flushed before
	// any of it is freed; it may also read blocks through the cache
	recursivelyFlushFilesystem(root);
	recursivelyFreeFilesystem(root);
	cacheCleanup();
	destination->shutdown();
	encryption->close();

	actionsCleanup();

	fuse_opt_free_args(&args);
	confCleanup();
	logCloseFile();
	return fuse_stat;
}
