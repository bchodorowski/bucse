#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>
#include <stdio.h>
#include <errno.h>
#include <inttypes.h>
#include <string.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <fcntl.h>
#include <dirent.h>
#include <time.h>
#include <pthread.h>
#include <unistd.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <netinet/tcp.h>

#include <json.h>

#include <libssh/libssh.h>
#include <libssh/sftp.h>

#include "../conf.h"
#include "../log.h"

#include "dest.h"
#include "actionFiles.h"

static char* repositoryUser;
static char* repositoryHost;
static char* repositoryPort;
static char* repositoryPath;

static char* repositoryJsonFilePath;
static char* repositoryFilePath;
static char* repositoryActionsPath;
static char* repositoryStoragePath;

// how this destination finds new action files, defined below
static ActionFileSource sshSource;

// a lost connection is noticed within about this many seconds
#define CONNECTION_TIMEOUT 30
// a failed reconnect is tried again only after this many seconds
#define RECONNECT_INTERVAL 5
// returned when there is no connection
#define NOT_CONNECTED 100
// returned by destSshAddActionFile() when the action wasn't written because
// its blocks may be lost, or couldn't be synced
#define ACTION_BLOCKS_LOST 7
#define ACTION_SYNC_FAILED 5

static int sshPort;
// the ssh_identity key, kept for reconnecting
static ssh_key sshIdentity;
// conf.sshKnownHosts as an absolute path: the daemon runs in /
static char* sshKnownHosts;
// changes with every connection, 0 before the first one
static uint64_t connectionId;
// when the last reconnect failed (CLOCK_MONOTONIC seconds), 0 if it didn't
static time_t lastConnectFailure;
// a watch was running when the connection was lost
static int watchToRestart;

/*
 * copy-paste from https://api.libssh.org/stable/libssh_tutor_guided_tour.html
 */
static int verify_knownhost(ssh_session session, int interactive)
{
	enum ssh_known_hosts_e state;
	unsigned char *hash = NULL;
	ssh_key srv_pubkey = NULL;
	size_t hlen;
	char buf[10];
	char *hexa;
	char *p;
	int cmp;
	int rc;

	rc = ssh_get_server_publickey(session, &srv_pubkey);
	if (rc < 0) {
		return -1;
	}

	rc = ssh_get_publickey_hash(srv_pubkey,
			SSH_PUBLICKEY_HASH_SHA1,
			&hash,
			&hlen);
	ssh_key_free(srv_pubkey);
	if (rc < 0) {
		return -1;
	}

	state = ssh_session_is_known_server(session);
	switch (state) {
		case SSH_KNOWN_HOSTS_OK:
			/* OK */

			break;
		case SSH_KNOWN_HOSTS_CHANGED:
			logPrintf(LOG_ERROR, "Host key for server changed.\n");
			//logPrintf(LOG_ERROR, "Host key for server changed: it is now:\n");
			//ssh_print_hexa("Public key hash", hash, hlen);
			logPrintf(LOG_ERROR, "For security reasons, connection will be stopped\n");
			ssh_clean_pubkey_hash(&hash);

			return -1;
		case SSH_KNOWN_HOSTS_OTHER:
			logPrintf(LOG_ERROR, "The host key for this server was not found but another"
				"type of key exists.\n"
				"An attacker might change the default server key to"
				"confuse your client into thinking the key does not exist\n");
			ssh_clean_pubkey_hash(&hash);

			return -1;
		case SSH_KNOWN_HOSTS_NOT_FOUND:
			if (sshKnownHosts == NULL && interactive) {
				logPrintf(LOG_ERROR, "Could not find known host file.\n"
					"If you accept the host key here, the file will be"
					"automatically created.\n");
			}

			/* FALL THROUGH to SSH_SERVER_NOT_KNOWN behavior */

		case SSH_KNOWN_HOSTS_UNKNOWN:
			if (sshKnownHosts != NULL) {
				// not asked on stdin, which may hold the passphrase (-P -)
				logPrintf(LOG_ERROR, "the server's host key isn't in the known hosts "
					"file %s\n", sshKnownHosts);
				ssh_clean_pubkey_hash(&hash);
				return -1;
			}
			if (!interactive) {
				// reconnecting: the key was known when the repository was mounted
				logPrintf(LOG_ERROR, "the server's host key isn't in the known hosts "
					"file any more\n");
				ssh_clean_pubkey_hash(&hash);
				return -1;
			}
			hexa = ssh_get_hexa(hash, hlen);
			if (conf.sshNoAsk) {
				logPrintf(LOG_ERROR, "The server is unknown (public key hash: %s); "
					"add it to ~/.ssh/known_hosts (e.g. log in with ssh once), or "
					"give a known hosts file with -H\n", hexa);
				ssh_string_free_char(hexa);
				ssh_clean_pubkey_hash(&hash);
				return -1;
			}
			// asked only on a terminal: stdin may hold the passphrase (-P -)
			if (!isatty(STDIN_FILENO)) {
				logPrintf(LOG_ERROR, "The server is unknown (public key hash: %s), "
					"and stdin isn't a terminal to ask whether to trust it; add it "
					"to ~/.ssh/known_hosts (e.g. log in with ssh once), or give a "
					"known hosts file with -H\n", hexa);
				ssh_string_free_char(hexa);
				ssh_clean_pubkey_hash(&hash);
				return -1;
			}
			logPrintf(LOG_ERROR, "The server is unknown. Do you trust the host key?\n");
			logPrintf(LOG_ERROR, "Public key hash: %s\n", hexa);
			ssh_string_free_char(hexa);
			ssh_clean_pubkey_hash(&hash);
			p = fgets(buf, sizeof(buf), stdin);
			if (p == NULL) {
				return -1;
			}

			cmp = strncasecmp(buf, "yes", 3);
			if (cmp != 0) {
				return -1;
			}

			rc = ssh_session_update_known_hosts(session);
			if (rc < 0) {
				logPrintf(LOG_ERROR, "%s\n", strerror(errno));
				return -1;
			}

			break;
		case SSH_KNOWN_HOSTS_ERROR:
			logPrintf(LOG_ERROR, "%s", ssh_get_error(session));
			ssh_clean_pubkey_hash(&hash);
			return -1;
	}

	ssh_clean_pubkey_hash(&hash);
	return 0;
}

// Encrypted ssh_identity keys aren't supported (the ssh agent can hold
// one). Without a callback, OpenSSL would ask on the terminal itself.
static int keyPassphraseCallback(const char *prompt, char *buf, size_t len,
		int echo, int verify, void *userdata)
{
	logPrintf(LOG_ERROR, "the ssh key %s is encrypted, which ssh_identity doesn't "
		"support; use an unencrypted key, or the ssh agent without ssh_identity\n",
		conf.sshIdentity);
	return -1;
}

// libssh 0.11+ caps each request to the server's limit; older versions
// don't, so keep to 32 KB, which every server accepts
#if LIBSSH_VERSION_INT >= SSH_VERSION_INT(0, 11, 0)
#define MAX_SFTP_REQUEST SIZE_MAX
#else
#define MAX_SFTP_REQUEST 32768
#endif

// reads one request at a time, until size bytes or the end of the file
static ssize_t readSequentially(sftp_file file, void* buf, size_t size)
{
	size_t receivedBytes = 0;
	while (receivedBytes < size) {
		size_t bytesToReceive = size - receivedBytes;
		if (bytesToReceive > MAX_SFTP_REQUEST)
			bytesToReceive = MAX_SFTP_REQUEST;

		ssize_t res = sftp_read(file, (char*)buf+receivedBytes, bytesToReceive);
		if (res < 0)
			return -1;

		receivedBytes += (size_t)res;
		if (res == 0)
			return receivedBytes;
	}
	return receivedBytes;
}

#if LIBSSH_VERSION_INT >= SSH_VERSION_INT(0, 11, 0)

// requests sent before waiting for a reply, so that a transfer isn't one
// round trip per request
#define PIPELINE_DEPTH 16

typedef struct {
	sftp_aio aio;
	size_t offset;
	size_t len;
} SftpRequest;

static ssize_t sftp_write_multiple_calls(sftp_file file, const void* buf, size_t size)
{
	SftpRequest reqs[PIPELINE_DEPTH];
	int first = 0, count = 0, failed = 0;
	size_t requested = 0;
	// every request sent is waited for, also after an error
	while (count > 0 || (!failed && requested < size)) {
		while (!failed && count < PIPELINE_DEPTH && requested < size) {
			SftpRequest* r = &reqs[(first + count) % PIPELINE_DEPTH];
			ssize_t res = sftp_aio_begin_write(file, (const char*)buf + requested,
				size - requested, &r->aio);
			if (res <= 0) {
				failed = 1;
				break;
			}
			r->len = (size_t)res;
			requested += r->len;
			count++;
		}
		if (count == 0) {
			break;
		}
		SftpRequest* r = &reqs[first];
		if (sftp_aio_wait_write(&r->aio) != (ssize_t)r->len) {
			failed = 1;
		}
		first = (first + 1) % PIPELINE_DEPTH;
		count--;
	}
	return failed ? -1 : (ssize_t)size;
}

static ssize_t sftp_read_multiple_calls(sftp_file file, void* buf, size_t size)
{
	SftpRequest reqs[PIPELINE_DEPTH];
	int first = 0, count = 0, failed = 0;
	size_t requested = 0;
	// bytes received without a gap from the start
	size_t received = 0;
	// a reply was shorter than requested: usually the end of the file
	int shortRead = 0;
	// but a later reply had data
	int gap = 0;
	while (count > 0 || (!failed && !shortRead && requested < size)) {
		while (!failed && !shortRead && count < PIPELINE_DEPTH && requested < size) {
			SftpRequest* r = &reqs[(first + count) % PIPELINE_DEPTH];
			ssize_t res = sftp_aio_begin_read(file, size - requested, &r->aio);
			if (res <= 0) {
				failed = 1;
				break;
			}
			r->offset = requested;
			r->len = (size_t)res;
			requested += r->len;
			count++;
		}
		if (count == 0) {
			break;
		}
		SftpRequest* r = &reqs[first];
		ssize_t res = sftp_aio_wait_read(&r->aio, (char*)buf + r->offset, r->len);
		if (res < 0) {
			failed = 1;
		} else if (shortRead) {
			gap |= res > 0;
		} else {
			received += (size_t)res;
			shortRead = (size_t)res < r->len;
		}
		first = (first + 1) % PIPELINE_DEPTH;
		count--;
	}
	if (failed) {
		return -1;
	}
	if (gap) {
		// the server sent less than requested before the end of the file
		if (sftp_seek64(file, received) != 0) {
			return -1;
		}
		ssize_t res = readSequentially(file, (char*)buf + received, size - received);
		if (res < 0) {
			return -1;
		}
		received += (size_t)res;
	}
	return received;
}

#else

static ssize_t sftp_write_multiple_calls(sftp_file file, const void* buf, size_t size)
{
	size_t sentBytes = 0;
	while (sentBytes < size) {
		size_t bytesToSend = size - sentBytes;
		if (bytesToSend > MAX_SFTP_REQUEST)
			bytesToSend = MAX_SFTP_REQUEST;

		ssize_t res = sftp_write(file, (char*)buf+sentBytes, bytesToSend);
		if (res <= 0) // 0 would loop forever
			return -1;

		sentBytes += (size_t)res;
	}
	return sentBytes;
}

static ssize_t sftp_read_multiple_calls(sftp_file file, void* buf, size_t size)
{
	return readSequentially(file, buf, size);
}

#endif

static ssh_session bucseSshSession;
static sftp_session bucseSftpSession;

// whether the server supports fsync@openssh.com
static int fsyncSupported;
// whether the server supports statvfs@openssh.com
static int statvfsSupported;
// storage files written since the last action file, not fsync()ed yet
static ActionNames unsyncedStorageFiles;

// fsync()s an open file on the server, if the server can do it
static int syncFile(sftp_file file)
{
	if (!fsyncSupported) {
		return 0;
	}
	if (sftp_fsync(file) != 0) {
		logPrintf(LOG_ERROR, "syncFile: sftp_fsync(): %d\n",
			sftp_get_error(bucseSftpSession));
		return 1;
	}
	return 0;
}

// fsync()s the storage files written since the last call. Done once before an
// action file is written, not after each block, so that the server can write
// the blocks of a flush out while the next ones are being uploaded. SFTP can't
// sync a directory, so their directory entries rely on the server's filesystem
// (e.g. ext4 commits them together with the file's fsync()).
static int syncStorageFiles()
{
	int result = 0;
	char* storageFilePath = NULL;

	if (!fsyncSupported || unsyncedStorageFiles.len == 0) {
		goto out;
	}

	storageFilePath = malloc(MAX_FILEPATH_LEN);
	if (storageFilePath == NULL) {
		logPrintf(LOG_ERROR, "syncStorageFiles: malloc(): %s\n", strerror(errno));
		result = 1;
		goto out;
	}

	for (int i = 0; i < unsyncedStorageFiles.len; i++) {
		snprintf(storageFilePath, MAX_FILEPATH_LEN, "%s/%s", repositoryStoragePath,
			getActionName(&unsyncedStorageFiles, i));
		sftp_file file = sftp_open(bucseSftpSession, storageFilePath, O_RDONLY, 0);
		if (file == NULL) {
			logPrintf(LOG_ERROR, "syncStorageFiles: sftp_open(): %d\n",
				sftp_get_error(bucseSftpSession));
			result = 2;
			goto out;
		}
		int res = syncFile(file);
		sftp_close(file);
		if (res != 0) {
			result = 3;
			goto out;
		}
	}

out:
	free(storageFilePath);
	// kept on an error: they may be blocks of another flush, whose action
	// comes later
	if (result == 0) {
		freeActionNames(&unsyncedStorageFiles);
	}
	return result;
}
static void invalidDestination() {
	logPrintf(LOG_ERROR, "Invalid destination. Expected format ssh://[host]{:[port]}/[path]\n");
}
static void cleanupString(char **s) {
	if (*s != NULL) {
		free(*s);
		*s = NULL;
	}
}

static void cleanupStrings() {
	cleanupString(&repositoryUser);
	cleanupString(&repositoryHost);
	cleanupString(&repositoryPort);
	cleanupString(&repositoryPath);
	cleanupString(&repositoryJsonFilePath);
	cleanupString(&repositoryFilePath);
	cleanupString(&repositoryActionsPath);
	cleanupString(&repositoryStoragePath);
	cleanupString(&sshKnownHosts);
}

// Without these, an operation on a connection that silently stopped working
// (e.g. the network went down) would wait until TCP gives up, for minutes.
static void setSocketOptions(ssh_session session)
{
	int fd = ssh_get_fd(session);
	int on = 1;
	if (setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &on, sizeof(on)) != 0) {
		// e.g. a ProxyCommand, whose pipe isn't a socket
		logPrintf(LOG_DEBUG, "setSocketOptions: SO_KEEPALIVE: %s\n", strerror(errno));
		return;
	}
#ifdef TCP_KEEPIDLE
	// an idle connection is probed after half the timeout
	int idle = CONNECTION_TIMEOUT / 2, interval = 5, count = 3;
	if (setsockopt(fd, IPPROTO_TCP, TCP_KEEPIDLE, &idle, sizeof(idle)) != 0
			|| setsockopt(fd, IPPROTO_TCP, TCP_KEEPINTVL, &interval, sizeof(interval)) != 0
			|| setsockopt(fd, IPPROTO_TCP, TCP_KEEPCNT, &count, sizeof(count)) != 0) {
		logPrintf(LOG_DEBUG, "setSocketOptions: TCP keepalive: %s\n", strerror(errno));
	}
#endif
#ifdef TCP_USER_TIMEOUT
	// sent data not acknowledged for this long closes the connection
	unsigned int timeout = CONNECTION_TIMEOUT * 1000;
	if (setsockopt(fd, IPPROTO_TCP, TCP_USER_TIMEOUT, &timeout, sizeof(timeout)) != 0) {
		logPrintf(LOG_DEBUG, "setSocketOptions: TCP_USER_TIMEOUT: %s\n", strerror(errno));
	}
#endif
}

// Returns path as an absolute path, in a new malloc()ed string.
static char* absolutePath(const char* path)
{
	char* cwd = path[0] == '/' ? strdup("") : getcwd(NULL, 0);
	char* result = cwd ? malloc(strlen(cwd) + strlen(path) + 2) : NULL;
	if (result == NULL) {
		logPrintf(LOG_ERROR, "absolutePath: %s\n", strerror(errno));
		free(cwd);
		return NULL;
	}
	sprintf(result, "%s%s%s", cwd, cwd[0] ? "/" : "", path);
	free(cwd);
	return result;
}

// Connects, checks the host key, logs in and starts sftp. interactive: an
// unknown host may be asked about (only when mounting).
static int connectSession(int interactive)
{
	ssh_session session = ssh_new();
	if (session == NULL) {
		logPrintf(LOG_ERROR, "connectSession: ssh_new() failed\n");
		return 1;
	}
	long timeout = CONNECTION_TIMEOUT;
	if (repositoryUser) {
		ssh_options_set(session, SSH_OPTIONS_USER, repositoryUser);
	}
	ssh_options_set(session, SSH_OPTIONS_HOST, repositoryHost);
	ssh_options_set(session, SSH_OPTIONS_PORT, &sshPort);
	ssh_options_set(session, SSH_OPTIONS_TIMEOUT, &timeout);
	if (sshKnownHosts != NULL) {
		// ssh_connect() would read the ssh config only now, and its
		// UserKnownHostsFile would replace this one; the global file
		// (/etc/ssh/ssh_known_hosts) is replaced too
		if (ssh_options_parse_config(session, NULL) != 0
				|| ssh_options_set(session, SSH_OPTIONS_KNOWNHOSTS, sshKnownHosts) != 0
				|| ssh_options_set(session, SSH_OPTIONS_GLOBAL_KNOWNHOSTS,
					sshKnownHosts) != 0) {
			logPrintf(LOG_ERROR, "setting the known hosts file %s: %s\n",
				sshKnownHosts, ssh_get_error(session));
			ssh_free(session);
			return 2;
		}
	}

	int rc = ssh_connect(session);
	if (rc != SSH_OK) {
		logPrintf(LOG_ERROR, "Error connecting to %s: %s\n", repositoryHost,
			ssh_get_error(session));
		ssh_free(session);
		return 3;
	}
	setSocketOptions(session);

	if (verify_knownhost(session, interactive) < 0) {
		ssh_disconnect(session);
		ssh_free(session);
		return 4;
	}

	// Authenticate ourselves: with -o ssh_identity only with that key,
	// otherwise with the ssh agent and the default keys in ~/.ssh
	if (sshIdentity != NULL) {
		rc = ssh_userauth_publickey(session, NULL, sshIdentity);
	} else {
		rc = ssh_userauth_publickey_auto(session, NULL, NULL);
	}

	// SSH_AUTH_DENIED: no key was accepted; SSH_AUTH_PARTIAL: the server
	// wants another method too (e.g. a password), which bucse doesn't do.
	// Either way the session isn't authenticated, and sftp_new() would fail
	// with a misleading error.
	if (rc != SSH_AUTH_SUCCESS) {
		if (rc == SSH_AUTH_ERROR)
			logPrintf(LOG_ERROR, "Authentication failed: %s\n",
				ssh_get_error(session));
		else if (rc == SSH_AUTH_PARTIAL)
			logPrintf(LOG_ERROR, "Authentication failed: %s accepted the key, but "
				"requires another authentication method too, which bucse "
				"doesn't support\n", repositoryHost);
		else if (conf.sshIdentity != NULL)
			logPrintf(LOG_ERROR, "Authentication failed: %s didn't accept the key "
				"%s (is its public key in ~/.ssh/authorized_keys on the host?)\n",
				repositoryHost, conf.sshIdentity);
		else
			logPrintf(LOG_ERROR, "Authentication failed: %s accepted none of the "
				"public keys (is the key in ~/.ssh/authorized_keys on the "
				"host?)\n", repositoryHost);
		ssh_disconnect(session);
		ssh_free(session);
		return 5;
	}

	sftp_session sftp = sftp_new(session);
	if (sftp == NULL) {
		logPrintf(LOG_ERROR, "Error allocating SFTP session: %s\n",
			ssh_get_error(session));
		ssh_disconnect(session);
		ssh_free(session);
		return 6;
	}

	rc = sftp_init(sftp);
	if (rc != SSH_OK) {
		logPrintf(LOG_ERROR, "Error initializing SFTP session: code %d.\n",
			sftp_get_error(sftp));
		sftp_free(sftp);
		ssh_disconnect(session);
		ssh_free(session);
		return 7;
	}

	fsyncSupported = sftp_extension_supported(sftp, "fsync@openssh.com", "1");
	if (!fsyncSupported && connectionId == 0) {
		logPrintf(LOG_WARNING, "The server doesn't support fsync@openssh.com: "
			"after a power loss of the server, the last changes may be lost "
			"or an action may point to missing blocks\n");
	}
	statvfsSupported = sftp_extension_supported(sftp, "statvfs@openssh.com", "2");

	bucseSshSession = session;
	bucseSftpSession = sftp;
	connectionId++;
	return 0;
}

int destSshInit(char* repository)
{
	char* firstSlash = strstr(repository, "/");
	char* firstColon = strstr(repository, ":");
	int port = 22;

	if (firstSlash == NULL) {
		invalidDestination();
		return 1;
	}
	if (firstColon && firstColon < firstSlash) {
		repositoryPort = malloc(firstSlash - firstColon);
		if (repositoryPort == NULL) {
			logPrintf(LOG_ERROR, "destSshInit: malloc(): %s\n", strerror(errno));
			cleanupStrings();
			return 2;
		}
		memcpy(repositoryPort, firstColon+1, firstSlash - firstColon - 1);
		repositoryPort[firstSlash - firstColon - 1] = 0;

		repositoryHost = malloc(firstColon - repository + 1);
		if (repositoryHost == NULL) {
			logPrintf(LOG_ERROR, "destSshInit: malloc(): %s\n", strerror(errno));
			cleanupStrings();
			return 3;
		}
		memcpy(repositoryHost, repository, firstColon - repository);
		repositoryHost[firstColon - repository] = 0;
	} else {
		repositoryHost = malloc(firstSlash - repository + 1);
		if (repositoryHost == NULL) {
			logPrintf(LOG_ERROR, "destSshInit: malloc(): %s\n", strerror(errno));
			cleanupStrings();
			return 4;
		}
		memcpy(repositoryHost, repository, firstSlash - repository);
		repositoryHost[firstSlash - repository] = 0;
	}

	// handle username@
	char* firstAt = strstr(repositoryHost, "@");
	if (firstAt) {
		repositoryUser = malloc(firstAt - repositoryHost + 1);
		if (repositoryUser == NULL) {
			logPrintf(LOG_ERROR, "destSshInit: malloc(): %s\n", strerror(errno));
			cleanupStrings();
			return 5;
		}
		memcpy(repositoryUser, repositoryHost, firstAt - repositoryHost);
		repositoryUser[firstAt - repositoryHost] = 0;

		memmove(repositoryHost, firstAt+1, strlen(firstAt+1)+1);
	}

	// handle path relative to home
	if (strncmp(firstSlash, "/~/", 3) == 0) {
		firstSlash += 3;
	}

	repositoryPath = malloc(strlen(firstSlash)+1);
	if (repositoryPath == NULL) {
		invalidDestination();
		cleanupStrings();
		return 6;
	}
	memcpy(repositoryPath, firstSlash, strlen(firstSlash));
	repositoryPath[strlen(firstSlash)] = 0;

	if (repositoryPort != NULL) {
		if (sscanf(repositoryPort, "%d", &port) <= 0) {
			invalidDestination();
			cleanupStrings();
			return 7;
		}
	}

	if (port <= 0 || port > 0xffff) {
		invalidDestination();
		cleanupStrings();
		return 8;
	}

	// construct file path of repository.json file
	repositoryJsonFilePath = malloc(MAX_FILEPATH_LEN);
	if (repositoryJsonFilePath == NULL) {
		logPrintf(LOG_ERROR, "destSshInit: malloc(): %s\n", strerror(errno));

		cleanupStrings();
		return 9;
	}
	repositoryFilePath = malloc(MAX_FILEPATH_LEN);
	if (repositoryFilePath == NULL) {
		logPrintf(LOG_ERROR, "destSshInit: malloc(): %s\n", strerror(errno));

		cleanupStrings();
		return 10;
	}
	repositoryActionsPath = malloc(MAX_FILEPATH_LEN);
	if (repositoryActionsPath == NULL) {
		logPrintf(LOG_ERROR, "destSshInit: malloc(): %s\n", strerror(errno));

		cleanupStrings();
		return 11;
	}
	repositoryStoragePath = malloc(MAX_FILEPATH_LEN);
	if (repositoryStoragePath == NULL) {
		logPrintf(LOG_ERROR, "destSshInit: malloc(): %s\n", strerror(errno));

		cleanupStrings();
		return 12;
	}

	snprintf(repositoryJsonFilePath, MAX_FILEPATH_LEN, "%s/repository.json", repositoryPath);
	snprintf(repositoryFilePath, MAX_FILEPATH_LEN, "%s/repository", repositoryPath);
	snprintf(repositoryActionsPath, MAX_FILEPATH_LEN, "%s/actions", repositoryPath);
	snprintf(repositoryStoragePath, MAX_FILEPATH_LEN, "%s/storage", repositoryPath);

	sshPort = port;
	if (conf.sshKnownHosts != NULL) {
		sshKnownHosts = absolutePath(conf.sshKnownHosts);
		if (sshKnownHosts == NULL) {
			cleanupStrings();
			return 20;
		}
	}

	// read before connecting, so that a bad key fails without waiting for
	// the server
	if (conf.sshIdentity != NULL) {
		int rc = ssh_pki_import_privkey_file(conf.sshIdentity, NULL,
			keyPassphraseCallback, NULL, &sshIdentity);
		if (rc != SSH_OK) {
			logPrintf(LOG_ERROR, "can't read the ssh key %s%s\n", conf.sshIdentity,
				rc == SSH_EOF ? ": no such file, or it can't be read" : "");
			sshIdentity = NULL;
			cleanupStrings();
			return 19;
		}
	}

	if (connectSession(1) != 0) {
		ssh_key_free(sshIdentity);
		sshIdentity = NULL;
		cleanupStrings();
		return 14;
	}

	return 0;
}

void destSshShutdown()
{
	cleanupStrings();
	ssh_key_free(sshIdentity);
	sshIdentity = NULL;

	actionFilesShutdown(&sshSource);
	freeActionNames(&unsyncedStorageFiles);

	if (bucseSftpSession != NULL) {
		sftp_free(bucseSftpSession);
		bucseSftpSession = NULL;
	}
	if (bucseSshSession != NULL) {
		ssh_disconnect(bucseSshSession);
		ssh_free(bucseSshSession);	
		bucseSshSession = NULL;
	}
}

int destSshCreateDirs()
{
	if (sftp_mkdir(bucseSftpSession, repositoryPath, S_IRUSR | S_IWUSR | S_IXUSR
		| S_IRGRP | S_IXGRP
		| S_IROTH | S_IXOTH) != 0) {
		logPrintf(LOG_ERROR, "destSshCreateDirs: sftp_mkdir(): %d\n", sftp_get_error(bucseSftpSession));
		return 1;
	}

	if (sftp_mkdir(bucseSftpSession, repositoryActionsPath, S_IRUSR | S_IWUSR | S_IXUSR
		| S_IRGRP | S_IXGRP
		| S_IROTH | S_IXOTH) != 0) {
		logPrintf(LOG_ERROR, "destSshCreateDirs: sftp_mkdir(): %d\n", sftp_get_error(bucseSftpSession));
		return 2;
	}

	if (sftp_mkdir(bucseSftpSession, repositoryStoragePath, S_IRUSR | S_IWUSR | S_IXUSR
		| S_IRGRP | S_IXGRP
		| S_IROTH | S_IXOTH) != 0) {
		logPrintf(LOG_ERROR, "destSshCreateDirs: sftp_mkdir(): %d\n", sftp_get_error(bucseSftpSession));
		return 3;
	}

	sftp_attributes s;
	int err;

	// check if repository json file already exists
	s = sftp_stat(bucseSftpSession, repositoryJsonFilePath);
	err = sftp_get_error(bucseSftpSession);
	if (s == NULL && err != SSH_FX_NO_SUCH_FILE) {
		logPrintf(LOG_ERROR, "destSshCreateDirs: sftp_stat(): %d\n", err);
		return 4;
	} else if (s == NULL && err == SSH_FX_NO_SUCH_FILE) {
		// OK
	} else {
		logPrintf(LOG_ERROR, "destSshCreateDirs: repository.json file already exists\n");
		return 5;
	}

	// check if repository file already exists
	s = sftp_stat(bucseSftpSession, repositoryFilePath);
	err = sftp_get_error(bucseSftpSession);
	if (s == NULL && err != SSH_FX_NO_SUCH_FILE ) {
		logPrintf(LOG_ERROR, "destSshCreateDirs: sftp_stat(): %d\n", err);
		return 6;
	} else if (s == NULL && err == SSH_FX_NO_SUCH_FILE) {
		// OK
	} else {
		logPrintf(LOG_ERROR, "destSshCreateDirs: repository file already exists\n");
		return 7;
	}

	return 0;
}

static int destSshCheckRepository()
{
	sftp_attributes s = sftp_stat(bucseSftpSession, repositoryJsonFilePath);
	if (s != NULL) {
		sftp_attributes_free(s);
		return 0;
	}
	// the server reports a missing directory on the path (ENOTDIR) the same way
	int err = sftp_get_error(bucseSftpSession);
	if (err == SSH_FX_NO_SUCH_FILE) {
		return DEST_NO_REPOSITORY;
	}
	logPrintf(LOG_ERROR, "can't check %s: sftp error %d\n", repositoryJsonFilePath, err);
	return 2;
}

int destSshPutStorageFile(const char* filename, char *buf, size_t size)
{
	char* storageFilePath = malloc(MAX_FILEPATH_LEN);
	if (storageFilePath == NULL) {
		logPrintf(LOG_ERROR, "destSshPutStorageFile: malloc(): %s\n", strerror(errno));

		return 1;
	}

	snprintf(storageFilePath, MAX_FILEPATH_LEN, "%s/%s", repositoryStoragePath, filename);

	sftp_file file = sftp_open(bucseSftpSession, storageFilePath, O_WRONLY | O_CREAT | O_EXCL, 0644);
	free(storageFilePath);
	if (file == NULL) {
		logPrintf(LOG_ERROR, "destSshPutStorageFile: sftp_open(): %d\n",
			sftp_get_error(bucseSftpSession));
		return 2;
	}

	ssize_t bytesWritten = sftp_write_multiple_calls(file, buf, size);
	if (bytesWritten < 0) {
		logPrintf(LOG_ERROR, "destSshPutStorageFile: sftp_write_multiple_calls(): %d\n",
			sftp_get_error(bucseSftpSession));
		sftp_close(file);
		return 3;
	}
	if (sftp_close(file) != SSH_OK) {
		logPrintf(LOG_ERROR, "destSshPutStorageFile: sftp_close(): %d\n",
			sftp_get_error(bucseSftpSession));
		return 4;
	}

	// fsync()ed by syncStorageFiles() before the action that uses it
	if (addActionName(&unsyncedStorageFiles, filename) != 0) {
		return 5;
	}

	return 0;
}

int destSshGetStorageFile(const char* filename, char *buf, size_t *size)
{
	char* storageFilePath = malloc(MAX_FILEPATH_LEN);
	if (storageFilePath == NULL) {
		logPrintf(LOG_ERROR, "destSshGetStorageFile: malloc(): %s\n", strerror(errno));

		return 1;
	}

	snprintf(storageFilePath, MAX_FILEPATH_LEN, "%s/%s", repositoryStoragePath, filename);

	sftp_file file = sftp_open(bucseSftpSession, storageFilePath, O_RDONLY, 0);
	free(storageFilePath);

	if (file == NULL) {
		logPrintf(LOG_ERROR, "destSshGetStorageFile: sftp_open(): %d\n",
			sftp_get_error(bucseSftpSession));

		return 2;
	}

	ssize_t bytesRead = sftp_read_multiple_calls(file, buf, *size);
	sftp_close(file);

	if (bytesRead < 0) {
		logPrintf(LOG_ERROR, "destSshGetStorageFile: sftp_read() failed\n");
		return 2;
	}
	if ((size_t)bytesRead >= *size) {
		logPrintf(LOG_ERROR, "destSshGetStorageFile: the file is too large for given buffer\n");

		return 2;
	}

	buf[bytesRead] = 0; // null termination
	*size = bytesRead;
	return 0;
}

// Removes an action file whose write failed if the server holds less than all
// of it: no client accepts a part of one, and it would be read again forever.
// The server handles requests in order, so the size includes every write.
static void removeIfIncomplete(const char* path, size_t size)
{
	sftp_attributes s = sftp_stat(bucseSftpSession, path);
	if (s == NULL) {
		// e.g. the connection was lost: a retry writes over it
		return;
	}
	int incomplete = (s->flags & SSH_FILEXFER_ATTR_SIZE) && s->size < size;
	sftp_attributes_free(s);
	if (!incomplete) {
		return;
	}
	if (sftp_unlink(bucseSftpSession, path) != 0) {
		logPrintf(LOG_ERROR, "removeIfIncomplete: sftp_unlink(): %d\n",
			sftp_get_error(bucseSftpSession));
		return;
	}
	logPrintf(LOG_WARNING, "the incompletely written action file %s was removed\n", path);
}

// overwrite: write over a file left by an attempt that lost the connection
static int destSshAddActionFile(char* filename, char *buf, size_t size,
	uint64_t blocksConnection, int overwrite)
{
	// blocks written over an earlier connection weren't synced, and may
	// have been lost (e.g. the server crashed)
	if (blocksConnection != 0 && blocksConnection != connectionId) {
		logPrintf(LOG_ERROR, "destSshAddActionFile: reconnected since the blocks "
			"were written, they may be lost\n");
		return ACTION_BLOCKS_LOST;
	}

	// the blocks the action uses are on disk before the action file is
	// written, so that after a power loss a valid action never points to
	// missing blocks
	if (syncStorageFiles() != 0) {
		logPrintf(LOG_ERROR, "destSshAddActionFile: syncStorageFiles() failed\n");
		return ACTION_SYNC_FAILED;
	}

	char* actionFilePath = malloc(MAX_FILEPATH_LEN);
	if (actionFilePath == NULL) {
		logPrintf(LOG_ERROR, "destSshAddActionFile: malloc(): %s\n", strerror(errno));

		return 1;
	}

	snprintf(actionFilePath, MAX_FILEPATH_LEN, "%s/%s", repositoryActionsPath, filename);

	sftp_file file = sftp_open(bucseSftpSession, actionFilePath,
		O_WRONLY | O_CREAT | (overwrite ? O_TRUNC : O_EXCL), 0644);
	if (file == NULL) {
		logPrintf(LOG_ERROR, "destSshAddActionFile: sftp_open(): %d\n",
			sftp_get_error(bucseSftpSession));
		free(actionFilePath);
		return 2;
	}

	int result = 0;
	ssize_t bytesWritten = sftp_write_multiple_calls(file, buf, size);
	if (bytesWritten < 0) {
		logPrintf(LOG_ERROR, "destSshAddActionFile: sftp_write_multiple_calls(): %d\n",
			sftp_get_error(bucseSftpSession));
		sftp_close(file);
		result = 3;
	} else if (syncFile(file) != 0) {
		sftp_close(file);
		result = 6;
	} else if (sftp_close(file) != SSH_OK) {
		logPrintf(LOG_ERROR, "destSshAddActionFile: sftp_close(): %d\n",
			sftp_get_error(bucseSftpSession));
		result = 4;
	}
	if (result != 0) {
		removeIfIncomplete(actionFilePath, size);
	}
	free(actionFilePath);
	if (result != 0) {
		return result;
	}

	actionFilesMarkHandled(filename);
	return 0;
}

int destSshPutRepositoryJsonFile(char *buf, size_t size)
{
	sftp_file file = sftp_open(bucseSftpSession, repositoryJsonFilePath, O_WRONLY | O_CREAT | O_EXCL, 0644);
	if (file == NULL) {
		logPrintf(LOG_ERROR, "destSshPutRepositoryJsonFile: sftp_open(): %d\n",
			sftp_get_error(bucseSftpSession));
		return 1;
	}

	ssize_t bytesWritten = sftp_write_multiple_calls(file, buf, size);
	if (bytesWritten < 0) {
		logPrintf(LOG_ERROR, "destSshPutRepositoryJsonFile: sftp_write_multiple_calls(): %d\n",
			sftp_get_error(bucseSftpSession));
		sftp_close(file);
		return 2;
	}
	if (syncFile(file) != 0) {
		sftp_close(file);
		return 5;
	}
	if (sftp_close(file) != SSH_OK) {
		logPrintf(LOG_ERROR, "destSshPutRepositoryJsonFile: sftp_close(): %d\n",
			sftp_get_error(bucseSftpSession));
		return 3;
	}

	return 0;
}

int destSshGetRepositoryJsonFile(char *buf, size_t *size)
{
	sftp_file file = sftp_open(bucseSftpSession, repositoryJsonFilePath, O_RDONLY, 0);
	if (file == NULL) {
		logPrintf(LOG_ERROR, "destSshGetRepositoryJsonFile: sftp_open(): %d\n",
			sftp_get_error(bucseSftpSession));

		return 1;
	}

	ssize_t bytesRead = sftp_read_multiple_calls(file, buf, *size);
	sftp_close(file);

	if (bytesRead < 0) {
		logPrintf(LOG_ERROR, "destSshGetRepositoryJsonFile: sftp_read() failed\n");
		return 2;
	}
	if ((size_t)bytesRead >= *size) {
		logPrintf(LOG_ERROR, "destSshGetRepositoryJsonFile: repository.json file is too large\n");

		return 2;
	}

	buf[bytesRead] = 0; // null termination
	*size = bytesRead;
	return 0;
}

int destSshPutRepositoryFile(char *buf, size_t size)
{
	sftp_file file = sftp_open(bucseSftpSession, repositoryFilePath, O_WRONLY | O_CREAT | O_EXCL, 0644);
	if (file == NULL) {
		logPrintf(LOG_ERROR, "destSshPutRepositoryFile: sftp_open(): %d\n",
			sftp_get_error(bucseSftpSession));
		return 1;
	}

	ssize_t bytesWritten = sftp_write_multiple_calls(file, buf, size);
	if (bytesWritten < 0) {
		logPrintf(LOG_ERROR, "destSshPutRepositoryFile: sftp_write_multiple_calls(): %d\n",
			sftp_get_error(bucseSftpSession));
		sftp_close(file);
		return 2;
	}
	if (syncFile(file) != 0) {
		sftp_close(file);
		return 5;
	}
	if (sftp_close(file) != SSH_OK) {
		logPrintf(LOG_ERROR, "destSshPutRepositoryFile: sftp_close(): %d\n",
			sftp_get_error(bucseSftpSession));
		return 3;
	}

	return 0;
}

int destSshGetRepositoryFile(char *buf, size_t *size)
{
	sftp_file file = sftp_open(bucseSftpSession, repositoryFilePath, O_RDONLY, 0);
	if (file == NULL) {
		logPrintf(LOG_ERROR, "destSshGetRepositoryFile: sftp_open(): %d\n",
			sftp_get_error(bucseSftpSession));

		return 1;
	}

	ssize_t bytesRead = sftp_read_multiple_calls(file, buf, *size);
	sftp_close(file);

	if (bytesRead < 0) {
		logPrintf(LOG_ERROR, "destSshGetRepositoryFile: sftp_read() failed\n");
		return 2;
	}
	if ((size_t)bytesRead >= *size) {
		logPrintf(LOG_ERROR, "destSshGetRepositoryFile: repository file is too large\n");

		return 2;
	}

	buf[bytesRead] = 0; // null termination
	*size = bytesRead;
	return 0;
}

static int destSshStatfs(struct statvfs* stbuf)
{
	if (!statvfsSupported) {
		return DEST_STATFS_UNKNOWN;
	}
	sftp_statvfs_t st = sftp_statvfs(bucseSftpSession, repositoryPath);
	if (st == NULL) {
		logPrintf(LOG_ERROR, "destSshStatfs: sftp_statvfs(): %d\n",
			sftp_get_error(bucseSftpSession));
		return 1;
	}
	stbuf->f_bsize = st->f_bsize;
	stbuf->f_frsize = st->f_frsize;
	stbuf->f_blocks = st->f_blocks;
	stbuf->f_bfree = st->f_bfree;
	stbuf->f_bavail = st->f_bavail;
	stbuf->f_files = st->f_files;
	stbuf->f_ffree = st->f_ffree;
	stbuf->f_favail = st->f_favail;
	stbuf->f_namemax = st->f_namemax;
	sftp_statvfs_free(st);
	return 0;
}

int destSshIsTickable()
{
	return 1;
}

static int destSshListActionFiles(ActionNames* names)
{
	sftp_dir actionsDir = sftp_opendir(bucseSftpSession, repositoryActionsPath);
	if (actionsDir == NULL) {
		logPrintf(LOG_WARNING, "destSshListActionFiles: sftp_opendir(): %s\n",
			ssh_get_error(bucseSshSession));
		return 1;
	}

	int result = 0;
	for (;;) {
		sftp_attributes actionDir = sftp_readdir(bucseSftpSession, actionsDir);
		if (actionDir == NULL) {
			break;
		}
		if (actionDir->name && actionDir->name[0] != '.'
			&& addActionName(names, actionDir->name) != 0) {
			result = 2;
		}
		sftp_attributes_free(actionDir);
		if (result != 0) {
			break;
		}
	}
	if (result == 0 && !sftp_dir_eof(actionsDir)) {
		logPrintf(LOG_WARNING, "destSshListActionFiles: sftp_readdir(): %s\n",
			ssh_get_error(bucseSshSession));
		result = 3;
	}
	sftp_closedir(actionsDir);

	return result;
}

static int destSshReadActionFile(const char* name, char** buf, size_t* size)
{
	char* actionFilePath = malloc(MAX_FILEPATH_LEN);
	if (actionFilePath == NULL) {
		logPrintf(LOG_ERROR, "destSshReadActionFile: malloc(): %s\n", strerror(errno));
		return 2;
	}
	snprintf(actionFilePath, MAX_FILEPATH_LEN, "%s/%s", repositoryActionsPath, name);

	sftp_file file = sftp_open(bucseSftpSession, actionFilePath, O_RDONLY, 0);
	free(actionFilePath);
	if (file == NULL) {
		if (sftp_get_error(bucseSftpSession) == SSH_FX_NO_SUCH_FILE) {
			return ACTION_FILE_MISSING;
		}
		logPrintf(LOG_ERROR, "destSshReadActionFile: sftp_open(): %s\n",
			ssh_get_error(bucseSshSession));
		return 3;
	}

	// get file size, handle errors if any
	sftp_attributes attr = sftp_fstat(file);
	if (attr == NULL) {
		logPrintf(LOG_ERROR, "destSshReadActionFile: sftp_fstat(): %s\n",
			ssh_get_error(bucseSshSession));
		sftp_close(file);
		return 4;
	}
	size_t actionFileSize = attr->size;
	sftp_attributes_free(attr);

	// at least 1 byte, so that an empty file doesn't look like a failure
	char* actionFileBuf = malloc(actionFileSize > 0 ? actionFileSize : 1);
	if (actionFileBuf == NULL) {
		logPrintf(LOG_ERROR, "destSshReadActionFile: malloc(): %s\n", strerror(errno));
		sftp_close(file);
		return 5;
	}

	ssize_t bytesRead = sftp_read_multiple_calls(file, actionFileBuf, actionFileSize);
	sftp_close(file);
	if (bytesRead < 0) {
		logPrintf(LOG_ERROR, "destSshReadActionFile: sftp_read(): %s\n",
			ssh_get_error(bucseSshSession));
		free(actionFileBuf);
		return 6;
	}

	*buf = actionFileBuf;
	*size = bytesRead;
	return 0;
}

/*
 * Watching the actions directory: inotifywait (inotify-tools) runs on the
 * server, in an exec channel of the same ssh session, and prints a line
 * "EVENTS NAME" for every file completed in actions/. This needs a Linux
 * server with inotify-tools and a shell (not sftp-only).
 *
 * The command runs in the user's login shell, so it starts sh explicitly
 * (the script has no '!', which csh would expand even in single quotes). It
 * ends when the channel's stdin is closed (bucse-mount exits, or the
 * connection is lost) or when inotifywait exits (e.g. not installed):
 * either way "kill 0" kills the process group, which sshd made for the
 * command, so inotifywait doesn't stay behind on the server, and the
 * channel is closed, which pollWatch() sees.
 */

#define WATCH_START_TIMEOUT 5
// A stable interface: servers may allow exactly this command (see docs/design.md).
// delete_self and move_self: inotifywait doesn't report IGNORED when the
// watched directory is removed, and keeps running without a watch
#define WATCH_SCRIPT "{ inotifywait -m -e close_write -e moved_to -e delete_self -e move_self " \
	"--format \"%e %f\" -- \"$1\"; kill 0; } & read x; kill 0"
// one line of inotifywait's output: the events, a space and a file name
#define WATCH_LINE_LEN (MAX_ACTION_NAME_LEN + 128)

static ssh_channel watchChannel;
static char watchLine[WATCH_LINE_LEN];
static size_t watchLineLen;
// the line being read is longer than watchLine
static int watchLineTooLong;

// Returns s in single quotes for a shell, in a new malloc()ed string.
static char* shellQuote(const char* s)
{
	// each ' becomes '\'' (4 characters)
	char* quoted = malloc(strlen(s) * 4 + 3);
	if (quoted == NULL) {
		logPrintf(LOG_ERROR, "shellQuote: malloc(): %s\n", strerror(errno));
		return NULL;
	}
	char* q = quoted;
	*q++ = '\'';
	for (; *s; s++) {
		if (*s == '\'') {
			memcpy(q, "'\\''", 4);
			q += 4;
		} else {
			*q++ = *s;
		}
	}
	*q++ = '\'';
	*q = 0;
	return quoted;
}

// Logs what the server wrote to stderr, e.g. "inotifywait: not found", with
// anything unprintable replaced (it's untrusted).
static void logWatchStderr(char* buf, size_t len)
{
	if (len == 0) {
		return;
	}
	for (size_t i = 0; i < len; i++) {
		if (buf[i] == '\n') {
			buf[i] = ' ';
		} else if (buf[i] < 32 || buf[i] > 126) {
			buf[i] = '?';
		}
	}
	buf[len] = 0;
	logPrintf(LOG_WARNING, "watching for new action files on the server: %s\n", buf);
}

static void destSshStopWatch()
{
	if (watchChannel != NULL) {
		if (ssh_channel_is_open(watchChannel)) {
			ssh_channel_send_eof(watchChannel);
			ssh_channel_close(watchChannel);
		}
		ssh_channel_free(watchChannel);
		watchChannel = NULL;
	}
	watchLineLen = 0;
	watchLineTooLong = 0;
}

static int destSshStartWatch()
{
	char* quotedPath = shellQuote(repositoryActionsPath);
	if (quotedPath == NULL) {
		return 1;
	}
	size_t commandSize = strlen(WATCH_SCRIPT) + strlen(quotedPath) + 64;
	char* command = malloc(commandSize);
	if (command == NULL) {
		logPrintf(LOG_ERROR, "destSshStartWatch: malloc(): %s\n", strerror(errno));
		free(quotedPath);
		return 2;
	}
	snprintf(command, commandSize, "exec sh -c '%s' sh %s", WATCH_SCRIPT, quotedPath);
	free(quotedPath);

	watchChannel = ssh_channel_new(bucseSshSession);
	if (watchChannel == NULL) {
		logPrintf(LOG_WARNING, "destSshStartWatch: ssh_channel_new(): %s\n",
			ssh_get_error(bucseSshSession));
		free(command);
		return 3;
	}
	if (ssh_channel_open_session(watchChannel) != SSH_OK) {
		logPrintf(LOG_WARNING, "destSshStartWatch: ssh_channel_open_session(): %s\n",
			ssh_get_error(bucseSshSession));
		free(command);
		destSshStopWatch();
		return 4;
	}
	int rc = ssh_channel_request_exec(watchChannel, command);
	free(command);
	if (rc != SSH_OK) {
		logPrintf(LOG_WARNING, "destSshStartWatch: ssh_channel_request_exec(): %s\n",
			ssh_get_error(bucseSshSession));
		destSshStopWatch();
		return 5;
	}

	// inotifywait reports on stderr when the watch is set up; files
	// completed before that are found by the first listing, which comes
	// after this
	char err[1024];
	size_t errLen = 0;
	time_t deadline = time(NULL) + WATCH_START_TIMEOUT;
	for (;;) {
		if (errLen == sizeof(err) - 1) {
			// keep the end, where the message is
			memmove(err, err + sizeof(err) / 2, errLen - sizeof(err) / 2);
			errLen -= sizeof(err) / 2;
		}
		int n = ssh_channel_read_timeout(watchChannel, err + errLen,
			sizeof(err) - 1 - errLen, 1, 1000);
		if (n < 0 && n != SSH_AGAIN) {
			logPrintf(LOG_WARNING, "destSshStartWatch: ssh_channel_read_timeout(): %s\n",
				ssh_get_error(bucseSshSession));
			break;
		}
		if (n > 0) {
			errLen += n;
			err[errLen] = 0;
			if (strstr(err, "Watches established.") != NULL) {
				return 0;
			}
		}
		if (ssh_channel_is_eof(watchChannel) || ssh_channel_is_closed(watchChannel)) {
			break;
		}
		if (time(NULL) >= deadline) {
			logPrintf(LOG_WARNING, "destSshStartWatch: inotifywait didn't start in %d "
				"seconds (an sftp-only server? -o no_watch skips trying)\n",
				WATCH_START_TIMEOUT);
			break;
		}
	}

	logWatchStderr(err, errLen);
	destSshStopWatch();
	return 6;
}

// Handles one line of inotifywait's output.
static int handleWatchLine(ActionNames* names, char* line)
{
	char* name = strchr(line, ' ');
	if (name == NULL) {
		return WATCH_LIST;
	}
	*name++ = 0;

	// the events, e.g. "CLOSE_WRITE,CLOSE", with commas around for strstr()
	char events[WATCH_LINE_LEN + 2];
	snprintf(events, sizeof(events), ",%s,", line);

	if (strstr(events, ",IGNORED,") || strstr(events, ",UNMOUNT,")
		|| strstr(events, ",DELETE_SELF,") || strstr(events, ",MOVE_SELF,")) {
		logPrintf(LOG_WARNING, "handleWatchLine: %s was removed, moved or unmounted\n",
			repositoryActionsPath);
		return WATCH_FAILED;
	}
	if (!strstr(events, ",CLOSE_WRITE,") && !strstr(events, ",MOVED_TO,")) {
		// e.g. Q_OVERFLOW: events were dropped
		return WATCH_LIST;
	}
	if (strstr(events, ",ISDIR,") || name[0] == 0 || name[0] == '.') {
		return WATCH_OK;
	}
	if (addActionName(names, name) != 0) {
		return WATCH_LIST;
	}
	return WATCH_OK;
}

static int destSshPollWatch(ActionNames* names)
{
	int result = WATCH_OK;
	char buf[4096];

	// the connection was lost
	if (watchChannel == NULL) {
		return WATCH_FAILED;
	}

	for (;;) {
		int n = ssh_channel_read_nonblocking(watchChannel, buf, sizeof(buf), 0);
		if (n <= 0) {
			if (n < 0 || ssh_channel_is_eof(watchChannel) || ssh_channel_is_closed(watchChannel)) {
				logPrintf(LOG_WARNING, "destSshPollWatch: inotifywait on the server exited\n");
				return WATCH_FAILED;
			}
			break;
		}
		for (int i = 0; i < n; i++) {
			if (buf[i] != '\n') {
				if (watchLineLen < sizeof(watchLine) - 1) {
					watchLine[watchLineLen++] = buf[i];
				} else {
					watchLineTooLong = 1;
				}
				continue;
			}
			int res;
			if (watchLineTooLong) {
				res = WATCH_LIST;
			} else {
				watchLine[watchLineLen] = 0;
				res = handleWatchLine(names, watchLine);
			}
			watchLineLen = 0;
			watchLineTooLong = 0;
			if (res == WATCH_FAILED) {
				return WATCH_FAILED;
			}
			if (res == WATCH_LIST) {
				result = WATCH_LIST;
			}
		}
	}

	// stderr isn't expected after the start; read it so that it can't fill
	// the channel's window
	for (;;) {
		int n = ssh_channel_read_nonblocking(watchChannel, buf, sizeof(buf) - 1, 1);
		if (n <= 0) {
			break;
		}
		logWatchStderr(buf, n);
	}

	return result;
}

// Whether the connection (or the sftp channel) is closed.
static int connectionLost()
{
	return (ssh_get_status(bucseSshSession) & (SSH_CLOSED | SSH_CLOSED_ERROR)) != 0
		|| !ssh_is_connected(bucseSshSession)
		|| !ssh_channel_is_open(bucseSftpSession->channel)
		|| ssh_channel_is_eof(bucseSftpSession->channel);
}

// Frees a lost connection. The blocks written over it that weren't synced
// are forgotten: the actions that use them fail (see destSshAddActionFile()).
static void disconnectSession()
{
	if (watchChannel != NULL) {
		watchToRestart = 1;
	}
	destSshStopWatch();
	freeActionNames(&unsyncedStorageFiles);
	sftp_free(bucseSftpSession);
	bucseSftpSession = NULL;
	ssh_disconnect(bucseSshSession);
	ssh_free(bucseSshSession);
	bucseSshSession = NULL;
}

static time_t monotonicSeconds()
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec;
}

// Reconnects if the connection was lost, at most every RECONNECT_INTERVAL
// seconds. Returns 0 or NOT_CONNECTED.
static int ensureConnected()
{
	if (bucseSshSession != NULL) {
		return 0;
	}
	if (lastConnectFailure != 0
			&& monotonicSeconds() - lastConnectFailure < RECONNECT_INTERVAL) {
		return NOT_CONNECTED;
	}
	if (connectSession(0) != 0) {
		lastConnectFailure = monotonicSeconds();
		if (lastConnectFailure == 0) {
			lastConnectFailure = 1;
		}
		logPrintf(LOG_WARNING, "can't reconnect to %s, trying again in %d seconds "
			"at the earliest\n", repositoryHost, RECONNECT_INTERVAL);
		return NOT_CONNECTED;
	}
	lastConnectFailure = 0;
	logPrintf(LOG_NOTE, "reconnected to %s\n", repositoryHost);
	return 0;
}

// Called after a call failed: if the connection was lost, frees it and
// returns 1.
static int dropIfLost()
{
	if (bucseSshSession == NULL || !connectionLost()) {
		return 0;
	}
	logPrintf(LOG_WARNING, "the connection to %s was lost, reconnecting\n",
		repositoryHost);
	disconnectSession();
	return 1;
}

// a libssh session must not be used by two threads at once: the functions
// in the tables below hold sshMutex, the ones they call don't take it again
static pthread_mutex_t sshMutex = PTHREAD_MUTEX_INITIALIZER;

// call runs only with a connection; a lost one is dropped
#define LOCKED(call) \
	pthread_mutex_lock(&sshMutex); \
	int result = ensureConnected(); \
	if (result == 0) { \
		result = call; \
		if (result != 0) { \
			dropIfLost(); \
		} \
	} \
	pthread_mutex_unlock(&sshMutex); \
	return result;

// as LOCKED, and if the connection was lost, call runs again over a new one
// (only for calls that change nothing)
#define LOCKED_RETRY(call) \
	pthread_mutex_lock(&sshMutex); \
	int result = ensureConnected(); \
	if (result == 0) { \
		result = call; \
		if (result != 0 && dropIfLost() && ensureConnected() == 0) { \
			result = call; \
		} \
	} \
	pthread_mutex_unlock(&sshMutex); \
	return result;

static int lockedListActionFiles(ActionNames* names)
	{ LOCKED_RETRY(destSshListActionFiles(names)) }
static int lockedReadActionFile(const char* name, char** buf, size_t* size)
	{ LOCKED_RETRY(destSshReadActionFile(name, buf, size)) }
static int lockedStartWatch()
	{ LOCKED(destSshStartWatch()) }
static int lockedPollWatch(ActionNames* names)
{
	pthread_mutex_lock(&sshMutex);
	int result = destSshPollWatch(names);
	// so that the watch is started again after reconnecting
	if (result == WATCH_FAILED) {
		dropIfLost();
	}
	pthread_mutex_unlock(&sshMutex);
	return result;
}
static void lockedStopWatch()
{
	pthread_mutex_lock(&sshMutex);
	destSshStopWatch();
	pthread_mutex_unlock(&sshMutex);
}
static int lockedWatchAgain()
{
	pthread_mutex_lock(&sshMutex);
	int result = watchToRestart && bucseSshSession != NULL;
	if (result) {
		watchToRestart = 0;
	}
	pthread_mutex_unlock(&sshMutex);
	return result;
}
static int lockedCreateDirs()
	{ LOCKED(destSshCreateDirs()) }
static int lockedCheckRepository()
	{ LOCKED_RETRY(destSshCheckRepository()) }
static int lockedPutStorageFile(const char* filename, char *buf, size_t size)
	{ LOCKED(destSshPutStorageFile(filename, buf, size)) }
static int lockedGetStorageFile(const char* filename, char *buf, size_t *size)
	{ LOCKED_RETRY(destSshGetStorageFile(filename, buf, size)) }
static int lockedPutRepositoryJsonFile(char *buf, size_t size)
	{ LOCKED(destSshPutRepositoryJsonFile(buf, size)) }
static int lockedGetRepositoryJsonFile(char *buf, size_t *size)
	{ LOCKED_RETRY(destSshGetRepositoryJsonFile(buf, size)) }
static int lockedPutRepositoryFile(char *buf, size_t size)
	{ LOCKED(destSshPutRepositoryFile(buf, size)) }
static int lockedGetRepositoryFile(char *buf, size_t *size)
	{ LOCKED_RETRY(destSshGetRepositoryFile(buf, size)) }
static int lockedStatfs(struct statvfs* stbuf)
	{ LOCKED_RETRY(destSshStatfs(stbuf)) }

// If the connection is lost while the action file is written, the file is
// written again over a new one (the server may hold a part of it, or all of
// it), but only if the blocks were synced before.
static int lockedAddActionFile(char* filename, char *buf, size_t size,
	uint64_t blocksConnection)
{
	pthread_mutex_lock(&sshMutex);
	int result = ensureConnected();
	if (result == 0) {
		result = destSshAddActionFile(filename, buf, size, blocksConnection, 0);
		// the action's blocks were synced (if it has any)
		int synced = result != ACTION_BLOCKS_LOST
			&& (result != ACTION_SYNC_FAILED || blocksConnection == 0);
		if (result != 0 && dropIfLost() && synced && ensureConnected() == 0) {
			result = destSshAddActionFile(filename, buf, size, 0, 1);
		}
	}
	pthread_mutex_unlock(&sshMutex);
	return result;
}

// Reconnects first if needed, so that a flush's blocks go over the
// connection it gets.
static uint64_t lockedGetConnectionId()
{
	pthread_mutex_lock(&sshMutex);
	ensureConnected();
	uint64_t result = connectionId;
	pthread_mutex_unlock(&sshMutex);
	return result;
}

static ActionFileSource sshSource = {
	.listActionFiles = lockedListActionFiles,
	.readActionFile = lockedReadActionFile,
	.startWatch = lockedStartWatch,
	.pollWatch = lockedPollWatch,
	.stopWatch = lockedStopWatch,
	.watchAgain = lockedWatchAgain,
};

int destSshTick()
{
	return actionFilesTick(&sshSource);
}

int destSshPostInit()
{
	return actionFilesPostInit(&sshSource);
}

Destination destinationSsh = {
	.init = destSshInit,
	.postInit = destSshPostInit,
	.shutdown = destSshShutdown,
	.createDirs = lockedCreateDirs,
	.checkRepository = lockedCheckRepository,
	.putStorageFile = lockedPutStorageFile,
	.getStorageFile = lockedGetStorageFile,
	.addActionFile = lockedAddActionFile,
	.putRepositoryJsonFile = lockedPutRepositoryJsonFile,
	.getRepositoryJsonFile = lockedGetRepositoryJsonFile,
	.putRepositoryFile = lockedPutRepositoryFile,
	.getRepositoryFile = lockedGetRepositoryFile,
	.setCallbackActionAdded = actionFilesSetCallbackActionAdded,
	.setCallbackFlushActionsAdded = actionFilesSetCallbackFlushActionsAdded,
	.isTickable = destSshIsTickable,
	.tick = destSshTick,
	.statfs = lockedStatfs,
	.getConnectionId = lockedGetConnectionId,
};

