/*
 * tests/bucseEncrypt.c
 *
 * Test helper: encrypts stdin to stdout the way bucse does for a repository.
 *
 * Usage: bucseEncrypt REPOSITORY_JSON PASSPHRASE_FILE TYPE [NAME]
 *   TYPE: repository, action or block (NAME: the storage file name)
 */

#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <json.h>

#include "../conf.h"
#include "../log.h"
#include "../passphrase.h"
#include "../encryption/encr.h"

#define MAX_INPUT (256 * 1024 * 1024)

int main(int argc, char *argv[])
{
	confInit();
	if (argc < 4 || argc > 5) {
		fprintf(stderr, "Usage: %s REPOSITORY_JSON PASSPHRASE_FILE TYPE [NAME]\n", argv[0]);
		return 2;
	}
	EncrType type;
	if (strcmp(argv[3], "repository") == 0) {
		type = EncrRepository;
	} else if (strcmp(argv[3], "action") == 0) {
		type = EncrAction;
	} else if (strcmp(argv[3], "block") == 0 && argc == 5) {
		type = EncrBlock;
	} else {
		fprintf(stderr, "invalid TYPE or NAME\n");
		return 2;
	}

	json_object *repositoryJson = json_object_from_file(argv[1]);
	json_object *field;
	if (repositoryJson == NULL
		|| !json_object_object_get_ex(repositoryJson, "encryption", &field)) {
		fprintf(stderr, "can't read the encryption of %s\n", argv[1]);
		return 1;
	}
	Encryption *encryption = getEncryptionByName(json_object_get_string(field));
	char *passphrase = readPassphraseFile(argv[2]);
	if (encryption == NULL || passphrase == NULL
		|| encryption->open(repositoryJson, passphrase) != 0) {
		return 1;
	}
	json_object_put(repositoryJson);
	wipeMemory(passphrase, strlen(passphrase));
	free(passphrase);

	char *in = malloc(MAX_INPUT);
	size_t outSize = getMaxEncryptedBlockSize(MAX_INPUT);
	char *out = malloc(outSize);
	if (in == NULL || out == NULL) {
		return 1;
	}
	size_t inSize = fread(in, 1, MAX_INPUT, stdin);
	if (ferror(stdin) || !feof(stdin)) {
		fprintf(stderr, "can't read stdin, or it's larger than %d bytes\n", MAX_INPUT);
		return 1;
	}
	if (encryption->encrypt(type, argc == 5 ? argv[4] : NULL,
		in, inSize, out, &outSize) != 0
		|| fwrite(out, 1, outSize, stdout) != outSize) {
		return 1;
	}
	encryption->close();
	free(in);
	free(out);
	return 0;
}
