#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <limits.h>
#include <sys/mman.h>

#include <openssl/evp.h>
#include <openssl/rand.h>

#include "../log.h"
#include "../conf.h"

#include "encr.h"

// The older backend, kept for existing repositories: weak passphrase
// derivation and no integrity check, see aes-gcm. Compatible with
// openssl enc -aes-256-cbc -pbkdf2 -md sha1 -iter 1

// a copy of the passphrase, wiped by encrAesClose()
static char *passphrase = NULL;

// Derives the key and the IV from the passphrase and the salt, like
// openssl enc -md sha1 -iter 1 does.
static void deriveKeyIv(const char *pass, const unsigned char *salt,
	unsigned char *key, unsigned char *iv)
{
	unsigned char keyiv[48];
	PKCS5_PBKDF2_HMAC_SHA1(pass, strlen(pass),
		salt, 8, 1, sizeof(keyiv), keyiv);
	memcpy(key, keyiv, 32);
	memcpy(iv, keyiv + 32, 16);
	wipeMemory(keyiv, sizeof(keyiv));
}

static void encrAesLock()
{
	// keeps it out of swap, if allowed (RLIMIT_MEMLOCK)
	if (passphrase != NULL && mlock(passphrase, strlen(passphrase) + 1) != 0) {
		logPrintf(LOG_DEBUG, "aes: mlock() failed, the passphrase may be swapped out\n");
	}
}

static int encrAesOpen(struct json_object *repositoryJson, const char *pass)
{
	(void) repositoryJson;
	if (passphrase != NULL || pass == NULL) {
		return 1;
	}
	passphrase = strdup(pass);
	if (passphrase == NULL) {
		return 2;
	}
	encrAesLock();
	return 0;
}

static void encrAesClose()
{
	if (passphrase != NULL) {
		wipeMemory(passphrase, strlen(passphrase));
		free(passphrase);
		passphrase = NULL;
	}
}

static int encrAesEncrypt(EncrType type, const char *name,
	const char *inBuf, size_t inSize, char *outBuf, size_t *outSize)
{
	(void) type;
	(void) name;
	EVP_CIPHER_CTX *ctx;
	if (passphrase == NULL) {
		return 1;
	}
	unsigned char salt[8];
	// secret (derived from the passphrase): wiped before returning
	unsigned char key[32];
	unsigned char iv[16];
	int result = 0;
	int len1 = 0, len2 = 0;

	// salt header (16) and up to a block (16) of padding
	if (inSize > INT_MAX - 32 || *outSize < inSize + 32) {
		logPrintf(LOG_ERROR, "encrAesEncrypt: output buffer too small\n");
		return 1;
	}
	if (RAND_bytes(salt, sizeof(salt)) != 1) {
		logPrintf(LOG_ERROR, "encrAesEncrypt: RAND_bytes failed\n");
		return 2;
	}
	if (!(ctx = EVP_CIPHER_CTX_new())) {
		logPrintf(LOG_ERROR, "encrAesEncrypt: EVP_CIPHER_CTX_new failed\n");
		return 3;
	}

	deriveKeyIv(passphrase, salt, key, iv);

	unsigned char *out = (unsigned char*)outBuf;
	if (EVP_EncryptInit(ctx, EVP_aes_256_cbc(), key, iv) != 1
		|| EVP_EncryptUpdate(ctx, out + 16, &len1, (const unsigned char*)inBuf, (int)inSize) != 1
		|| EVP_EncryptFinal(ctx, out + 16 + len1, &len2) != 1) {
		logPrintf(LOG_ERROR, "encrAesEncrypt: encryption failed\n");
		result = 4;
		goto out;
	}
	memcpy(out, "Salted__", 8);
	memcpy(out + 8, salt, 8);
	*outSize = 16 + (size_t)len1 + (size_t)len2;

out:
	// EVP_CIPHER_CTX_free() clears the context's own copy of the key
	EVP_CIPHER_CTX_free(ctx);
	wipeMemory(key, sizeof(key));
	wipeMemory(iv, sizeof(iv));
	return result;
}

static int encrAesDecrypt(EncrType type, const char *name,
	const char *inBuf, size_t inSize, char *outBuf, size_t *outSize)
{
	(void) type;
	(void) name;
	EVP_CIPHER_CTX *ctx;
	if (passphrase == NULL) {
		return 1;
	}
	unsigned char salt[8];
	// secret (derived from the passphrase): wiped before returning
	unsigned char key[32];
	unsigned char iv[16];
	int result = 0;

	if (!(ctx = EVP_CIPHER_CTX_new())) {
		logPrintf(LOG_ERROR, "encrAesDecrypt: EVP_CIPHER_CTX_new failed\n");
		return 1;
	}

	if (inSize >= 16 && strncmp((const char*)inBuf, "Salted__", 8) == 0) {
		memcpy(salt, &inBuf[8], 8);
		inBuf += 16;
		inSize -= 16;
	} else {
		EVP_CIPHER_CTX_free(ctx);
		return 2;
	}

	// The data comes from the untrusted server: it must fit in outBuf.
	// A single EVP_DecryptUpdate() and EVP_DecryptFinal() together never
	// write more than inSize bytes (the padding is removed).
	if (inSize > *outSize || inSize > INT_MAX) {
		logPrintf(LOG_ERROR, "encrAesDecrypt: encrypted data too large for the buffer\n");
		EVP_CIPHER_CTX_free(ctx);
		return 6;
	}

	deriveKeyIv(passphrase, salt, key, iv);

	if (EVP_DecryptInit(ctx, EVP_aes_256_cbc(), key, iv) != 1) {
		logPrintf(LOG_ERROR, "encrAesDecrypt: EVP_DecryptInit failed\n");
		result = 3;
		goto out;
	}

	int updateLen = 0;
	if (EVP_DecryptUpdate(ctx, (unsigned char*)outBuf, &updateLen, (const unsigned char*)inBuf, (int)inSize) != 1) {
		logPrintf(LOG_ERROR, "encrAesDecrypt: EVP_DecryptUpdate failed\n");
		result = 4;
		goto out;
	}

	int tmpLen = 0;

	if (!EVP_DecryptFinal(ctx, (unsigned  char*)(outBuf + updateLen), &tmpLen)) {
		logPrintf(LOG_ERROR, "encrAesDecrypt: EVP_DecryptFinal failed\n");
		result = 5;
		goto out;
	}
	*outSize = (size_t)updateLen + tmpLen;

out:
	// EVP_CIPHER_CTX_free() clears the context's own copy of the key
	EVP_CIPHER_CTX_free(ctx);
	wipeMemory(key, sizeof(key));
	wipeMemory(iv, sizeof(iv));
	return result;
}

static int encrAesNeedsPassphrase()
{
	return 1;
}

Encryption encryptionAes = {
	.create = encrAesOpen,
	.open = encrAesOpen,
	.lock = encrAesLock,
	.close = encrAesClose,
	.encrypt = encrAesEncrypt,
	.decrypt = encrAesDecrypt,
	.needsPassphrase = encrAesNeedsPassphrase
};

