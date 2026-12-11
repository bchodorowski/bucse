/*
 * bucse-init.c
 *
 * The program for creating and initializing a bucse repository.
 */

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <getopt.h>
#include <unistd.h>
#include <ctype.h>
#include <string.h>
#include <errno.h>
#include <sys/prctl.h>

#include <json.h>

#include "conf.h"
#include "passphrase.h"
#include "log.h"
#include "time.h"

#include "destinations/dest.h"
#include "encryption/encr.h"

Destination *destination;
Encryption *encryption;

// shorter passphrases get a warning
#define MIN_PASSPHRASE_CHARS 12

// characters in a UTF-8 string: bytes that aren't continuation bytes
static size_t countCharacters(const char *s)
{
	size_t n = 0;
	for (; *s != 0; s++) {
		if (((unsigned char)*s & 0xC0) != 0x80) {
			n++;
		}
	}
	return n;
}

// the encrypted repository file
static int writeRepositoryFile()
{
	json_object* jsonRepository = json_object_new_object();
	if (!jsonRepository) {
		// TODO: remove dir?
		return 4;
	}
	json_object_object_add(jsonRepository,
		"time", json_object_new_int64(getCurrentTime()));
	char* repositoryData = (char*)json_object_to_json_string_ext(
		jsonRepository, JSON_C_TO_STRING_PRETTY);
	if (repositoryData == NULL) {
		logPrintf(LOG_ERROR, "initRepo: json_object_to_json_string_ext() failed\n");
		json_object_put(jsonRepository);
		return 4;
	}

	// prepare encryption buffers
	size_t maxEncryptedBufSize = getMaxEncryptedBlockSize(
		strlen(repositoryData));
	char* encryptedBuf = malloc(maxEncryptedBufSize);
	if (encryptedBuf == NULL) {
		logPrintf(LOG_ERROR, "initRepo: malloc(): %s\n", strerror(errno));
		json_object_put(jsonRepository);
		return 5;
	}
	size_t encryptedBufSize = maxEncryptedBufSize;

	// encrypt
	int res = encryption->encrypt(EncrRepository, NULL,
		repositoryData, strlen(repositoryData),
		encryptedBuf, &encryptedBufSize);
	if (res != 0) {
		logPrintf(LOG_ERROR, "initRepo: encrypt failed: %d\n", res);
		json_object_put(jsonRepository);
		free(encryptedBuf);
		return 6;
	}

	// save
	res = destination->putRepositoryFile(encryptedBuf, encryptedBufSize);
	if (res != 0) {
		logPrintf(LOG_ERROR, "initRepo: destination->putRepositoryFile(): %d\n", res);
		json_object_put(jsonRepository);
		free(encryptedBuf);
		return 6;
	}

	json_object_put(jsonRepository);
	free(encryptedBuf);
	return 0;
}

static int initRepo(char* repository, char* passphrase, char* encryptionStr,
	char* name, char* comment)
{
	// repository.json, with the encryption keys created first, so that
	// nothing is written if that fails
	json_object* jsonRepositoryJson = json_object_new_object();
	if (!jsonRepositoryJson) {
		return 3;
	}
	json_object_object_add(jsonRepositoryJson,
		"name", json_object_new_string(name ? name : "unnamed"));
	json_object_object_add(jsonRepositoryJson,
		"comment", json_object_new_string(comment ? comment : ""));
	json_object_object_add(jsonRepositoryJson,
		"encryption", json_object_new_string(encryptionStr));
	// e.g. the wrapped key of aes-gcm
	int err = encryption->create(jsonRepositoryJson, passphrase);
	if (err != 0) {
		logPrintf(LOG_ERROR, "initRepo: creating the encryption keys failed: %d\n", err);
		json_object_put(jsonRepositoryJson);
		return 3;
	}

	char* realPath = NULL;
	getDestinationByPathPrefix(&destination, &realPath, repository);
	err = destination->init(realPath);
	free(realPath);
	if (err == 0) {
		err = destination->createDirs();
		if (err != 0) {
			logPrintf(LOG_ERROR, "destination->createDirs(): %d\n", err);
		}
	} else {
		logPrintf(LOG_ERROR, "destination->init(): %d\n", err);
	}
	if (err != 0) {
		json_object_put(jsonRepositoryJson);
		encryption->close();
		return 1;
	}

	char* jsonData = (char*)json_object_to_json_string_ext(
		jsonRepositoryJson, JSON_C_TO_STRING_PRETTY);
	if (jsonData == NULL) {
		logPrintf(LOG_ERROR, "initRepo: json_object_to_json_string_ext() failed\n");
		json_object_put(jsonRepositoryJson);
		encryption->close();
		return 3;
	}

	err = destination->putRepositoryJsonFile(jsonData, strlen(jsonData));
	json_object_put(jsonRepositoryJson);
	if (err != 0) {
		logPrintf(LOG_ERROR, "initRepo: destination->putRepositoryJsonFile(): %d\n", err);
		encryption->close();
		return 3;
	}

	int res = writeRepositoryFile();
	encryption->close();
	return res;
}

// --check: 0 if there is a repository, 1 if there isn't, 2 if that can't be
// told (a stable interface, see design.md)
static int checkRepo(char* repository)
{
	char* realPath = NULL;
	getDestinationByPathPrefix(&destination, &realPath, repository);
	if (realPath == NULL) {
		logPrintf(LOG_ERROR, "checkRepo: %s\n", strerror(errno));
		return 2;
	}
	int err = destination->init(realPath);
	free(realPath);
	if (err != 0) {
		logPrintf(LOG_ERROR, "destination->init(): %d\n", err);
		return 2;
	}
	err = destination->checkRepository();
	destination->shutdown();
	if (err == 0) {
		return 0;
	}
	return err == DEST_NO_REPOSITORY ? 1 : 2;
}

int main(int argc, char *argv[])
{
	char *encryptionStr = "aes-gcm";
	char *name = NULL;
	char *comment = NULL;
	int ret = 0;
	int check = 0;
	// an option error, or options --check doesn't take
	int badOptions = 0;
	int initOptions = 0;

	// no core dumps (nor ptrace by other processes of the user): memory
	// holds the passphrase and the keys
	prctl(PR_SET_DUMPABLE, 0);

	static struct option longOptions[] = {
		{"passphrase-file", required_argument, NULL, 'P'},
		// long only
		{"scrypt-n", required_argument, NULL, 'N'},
		{"ssh-identity", required_argument, NULL, 'k'},
		{"ssh-known-hosts", required_argument, NULL, 'H'},
		{"check", no_argument, NULL, 'C'},
		{"ssh-no-ask", no_argument, NULL, 'A'},
		{NULL, 0, NULL, 0}
	};

	opterr = 0;
	
	confInit();

	int c;
	while ((c = getopt_long(argc, argv, ":Vhp:P:e:k:H:n:c:", longOptions, NULL)) != -1) {
		switch (c) {
			case 'V':
				fprintf(stdout, "bucse version %s\n", PACKAGE_VERSION);
				confCleanup();
				exit(0);
			case 'h':
				fprintf(stdout,
						"Initialize bucse repository\n"
						"\n"
						"Usage: bucse-init [options] <repository>\n"
						"\n"
						"Possible options:\n"
						"    -V                     print version\n"
						"    -h                     print help\n"
						"    -P FILE                read the passphrase from the first line of\n"
						"                           FILE ('-' for stdin); without -P or -p it's\n"
						"                           asked for on the terminal\n"
						"    --passphrase-file=FILE same as -P FILE\n"
						"    -p STRING              target repository passphrase; insecure:\n"
						"                           other local users can see it, and it stays\n"
						"                           in the shell history\n"
						"    -e STRING              encryption: 'aes-gcm' (the default), 'none',\n"
						"                           or 'aes' (older and weaker, only for\n"
						"                           compatibility)\n"
						"    --scrypt-n=N           aes-gcm: scrypt cost N, a power of 2 from 1024\n"
						"                           to 1048576 (default 131072: 128 MiB, about\n"
						"                           0.5 s per mount); lower is faster but makes\n"
						"                           guessing the passphrase easier\n"
						"    -k FILE                for an ssh:// repository: log in with the\n"
						"                           private key FILE only (unencrypted), instead\n"
						"                           of the ssh agent and the default keys in ~/.ssh\n"
						"    --ssh-identity=FILE    same as -k FILE\n"
						"    -H FILE                for an ssh:// repository: check the server's\n"
						"                           host key against FILE only, instead of\n"
						"                           ~/.ssh/known_hosts; an unknown host fails\n"
						"                           instead of being asked about\n"
						"    --ssh-known-hosts=FILE same as -H FILE\n"
						"    --ssh-no-ask           for an ssh:// repository: an unknown host\n"
						"                           fails instead of being asked about\n"
						"    -n STRING              repository name (default: 'unnamed')\n"
						"    -c STRING              comment about repository\n"
						"    --check                only check whether there is a repository\n"
						"                           (repository.json) at <repository>: exit\n"
						"                           code 0 if there is, 1 if there isn't, 2 if\n"
						"                           that can't be told (e.g. ssh fails); takes\n"
						"                           only -k, -H and --ssh-no-ask, and one\n"
						"                           repository\n"
				       );
				confCleanup();
				exit(0);
				break;
			case 'p':
				initOptions = 1;
				if (conf.passphrase != NULL) {
					wipeMemory(conf.passphrase, strlen(conf.passphrase));
					free(conf.passphrase);
				}
				conf.passphrase = strdup(optarg);
				// hide it from /proc/<pid>/cmdline and ps
				wipeMemory(optarg, strlen(optarg));
				if (conf.passphrase == NULL) {
					logPrintf(LOG_ERROR, "strdup(): %s\n", strerror(errno));
					badOptions = 1;
				}
				break;
			case 'P':
				initOptions = 1;
				free(conf.passphraseFile);
				conf.passphraseFile = strdup(optarg);
				if (conf.passphraseFile == NULL) {
					logPrintf(LOG_ERROR, "strdup(): %s\n", strerror(errno));
					badOptions = 1;
				}
				break;
			case 'e':
				initOptions = 1;
				encryptionStr = optarg;
				break;
			case 'N': {
				initOptions = 1;
				char* end;
				errno = 0;
				conf.scryptN = strtol(optarg, &end, 10);
				// the range is checked when the keys are created
				if (errno != 0 || *end != 0 || end == optarg || conf.scryptN <= 0) {
					logPrintf(LOG_ERROR, "Invalid --scrypt-n: %s\n", optarg);
					badOptions = 1;
				}
				break;
			}
			case 'k':
				free(conf.sshIdentity);
				conf.sshIdentity = strdup(optarg);
				if (conf.sshIdentity == NULL) {
					logPrintf(LOG_ERROR, "strdup(): %s\n", strerror(errno));
					badOptions = 1;
				}
				break;
			case 'H':
				free(conf.sshKnownHosts);
				conf.sshKnownHosts = strdup(optarg);
				if (conf.sshKnownHosts == NULL) {
					logPrintf(LOG_ERROR, "strdup(): %s\n", strerror(errno));
					badOptions = 1;
				}
				break;
			case 'n':
				initOptions = 1;
				name = optarg;
				break;
			case 'c':
				initOptions = 1;
				comment = optarg;
				break;
			case 'C':
				check = 1;
				break;
			case 'A':
				conf.sshNoAsk = 1;
				break;
			case ':':
				if (optopt == 0)
					logPrintf(LOG_ERROR, "Option %s requires an argument.\n", argv[optind - 1]);
				else
					logPrintf(LOG_ERROR, "Option -%c requires an argument.\n", optopt);
				badOptions = 1;
				break;
			case '?':
				if (optopt == 0)
					logPrintf(LOG_ERROR, "Unknown option `%s'.\n", argv[optind - 1]);
				else if (isprint(optopt))
					logPrintf(LOG_ERROR, "Unknown option `-%c'.\n", optopt);
				else
					logPrintf(LOG_ERROR, "Unknown option character `\\x%x'.\n", optopt);
				badOptions = 1;
				break;
			default:
				abort ();
		}
	}

	if (check) {
		if (badOptions || initOptions || argc - optind != 1) {
			if (!badOptions) {
				logPrintf(LOG_ERROR, "--check takes only -k, -H and --ssh-no-ask, and one "
					"repository\n");
			}
			ret = 2;
		} else {
			ret = checkRepo(argv[optind]);
		}
		goto out;
	}
	if (badOptions) {
		ret = 1;
		goto out;
	}

	if (conf.passphrase != NULL && conf.passphraseFile != NULL) {
		logPrintf(LOG_ERROR, "Give either -p or -P, not both.\n");
		ret = 1;
		goto out;
	}
	if (conf.passphrase != NULL) {
		logPrintf(LOG_WARNING, "a passphrase given on the command line can be seen "
			"by other local users, and stays in the shell history; leave it out to "
			"be asked for it, or use -P FILE\n");
	}

	if (optind >= argc) {
		logPrintf(LOG_ERROR, "No repository given, see bucse-init -h\n");
		ret = 1;
		goto out;
	}

	encryption = getEncryptionByName(encryptionStr);
	if (encryption == NULL ) {
		ret = 2;
		goto out;
	}
	if (strcmp(encryptionStr, "aes") == 0) {
		logPrintf(LOG_WARNING, "the aes encryption is weak (a cheap passphrase "
			"derivation, no integrity check); use aes-gcm for new repositories\n");
	}
	if (strcmp(encryptionStr, "aes-gcm") != 0) {
		logPrintf(LOG_NOTE, "bucse-mount needs -e %s to mount the repository\n",
			encryptionStr);
	}
	if (encryption->needsPassphrase() && conf.passphrase == NULL) {
		if (conf.passphraseFile != NULL) {
			conf.passphrase = readPassphraseFile(conf.passphraseFile);
		} else if (passphraseTerminalAvailable()) {
			// a typo here would make the repository unreadable
			conf.passphrase = readPassphraseTerminal(1);
		}
		if (conf.passphrase == NULL) {
			logPrintf(LOG_ERROR, "Password is necessary for %s encryption\n",
				encryptionStr);
			ret = 3;
			goto out;
		}
	}
	if (encryption->needsPassphrase() && countCharacters(conf.passphrase) < MIN_PASSPHRASE_CHARS) {
		logPrintf(LOG_WARNING, "the passphrase is shorter than %d characters: it may "
			"be guessed\n", MIN_PASSPHRASE_CHARS);
	}

	int index;
	for (index = optind; index < argc; index++) {
		// not a sum of the results: it could wrap around to 0 as an exit code
		if (initRepo(argv[index], conf.passphrase, encryptionStr,
			name, comment) != 0)
			ret = 4;
	}

out:
	confCleanup();
	return ret;
}
