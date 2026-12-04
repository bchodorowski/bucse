/*
 * encryption/encr_aesGcm.c
 *
 * The aes-gcm backend: a random master key, wrapped in repository.json with
 * a key derived from the passphrase by scrypt; every object encrypted with
 * AES-256-GCM under its own key, derived from the master key by HKDF. See
 * docs/design.md, "Encryption".
 */

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <limits.h>
#include <sys/mman.h>

#include <json.h>
#include <openssl/evp.h>
#include <openssl/kdf.h>
#include <openssl/rand.h>

#include "../log.h"
#include "../conf.h"

#include "encr.h"

#define KEY_LEN 32
#define SALT_LEN 32
#define NONCE_LEN 12
#define TAG_LEN 16
#define MAGIC "bucseGC1"
#define MAGIC_LEN 8
#define HEADER_LEN (MAGIC_LEN + SALT_LEN)
#define OVERHEAD (HEADER_LEN + TAG_LEN)
#define WRAPPED_KEY_LEN (NONCE_LEN + KEY_LEN + TAG_LEN)

#define SCRYPT_DEFAULT_N (1 << 17)
#define SCRYPT_DEFAULT_R 8
#define SCRYPT_DEFAULT_P 1
#define SCRYPT_MIN_N (1 << 10)
#define SCRYPT_MAX_N (1 << 20)
#define SCRYPT_MAX_R 32
#define SCRYPT_MAX_P 16
// 128 * N * r, the memory scrypt needs
#define SCRYPT_MAX_MEM ((uint64_t)1 << 30)

#define AAD_PREFIX "bucse-aes-gcm-v1 "

// secret, wiped by encrAesGcmClose()
static unsigned char masterKey[KEY_LEN];
static int opened = 0;

static void toHex(const unsigned char *in, size_t len, char *out)
{
	for (size_t i = 0; i < len; i++) {
		sprintf(out + 2 * i, "%02x", in[i]);
	}
}

// out gets len bytes; hex must be exactly 2 * len lowercase hex digits
static int fromHex(const char *hex, unsigned char *out, size_t len)
{
	if (strlen(hex) != 2 * len) {
		return 1;
	}
	for (size_t i = 0; i < 2 * len; i++) {
		char c = hex[i];
		int v;
		if (c >= '0' && c <= '9') {
			v = c - '0';
		} else if (c >= 'a' && c <= 'f') {
			v = c - 'a' + 10;
		} else {
			return 2;
		}
		if (i % 2 == 0) {
			out[i / 2] = (unsigned char)(v << 4);
		} else {
			out[i / 2] |= (unsigned char)v;
		}
	}
	return 0;
}

// repository.json comes from the untrusted server: the limits keep a
// malicious one from making the client use too much memory or time
static int checkScryptParams(uint64_t n, uint64_t r, uint64_t p)
{
	if (n < SCRYPT_MIN_N || n > SCRYPT_MAX_N || (n & (n - 1)) != 0
		|| r < 1 || r > SCRYPT_MAX_R || p < 1 || p > SCRYPT_MAX_P
		|| 128 * n * r > SCRYPT_MAX_MEM) {
		logPrintf(LOG_ERROR, "aes-gcm: unsupported scrypt parameters N=%llu r=%llu p=%llu "
			"(N must be a power of 2 from %d to %d, r at most %d, p at most %d, 128*N*r at most 1 GiB)\n",
			(unsigned long long)n, (unsigned long long)r, (unsigned long long)p,
			SCRYPT_MIN_N, SCRYPT_MAX_N, SCRYPT_MAX_R, SCRYPT_MAX_P);
		return 1;
	}
	return 0;
}

static int deriveKek(const char *passphrase, const unsigned char *salt,
	uint64_t n, uint64_t r, uint64_t p, unsigned char *kek)
{
	// 128 * r * (N + 2 + p) bytes, so a bit more than SCRYPT_MAX_MEM
	uint64_t maxMem = SCRYPT_MAX_MEM + (1 << 20);
	if (EVP_PBE_scrypt(passphrase, strlen(passphrase), salt, SALT_LEN,
		n, r, p, maxMem, kek, KEY_LEN) != 1) {
		logPrintf(LOG_ERROR, "aes-gcm: EVP_PBE_scrypt failed\n");
		return 1;
	}
	return 0;
}

static int deriveObjectKey(const unsigned char *salt, unsigned char *key)
{
	static const char info[] = AAD_PREFIX "object key";
	int result = 0;
	size_t keyLen = KEY_LEN;
	EVP_PKEY_CTX *ctx = EVP_PKEY_CTX_new_id(EVP_PKEY_HKDF, NULL);
	if (ctx == NULL
		|| EVP_PKEY_derive_init(ctx) <= 0
		|| EVP_PKEY_CTX_set_hkdf_md(ctx, EVP_sha256()) <= 0
		|| EVP_PKEY_CTX_set1_hkdf_salt(ctx, salt, SALT_LEN) <= 0
		|| EVP_PKEY_CTX_set1_hkdf_key(ctx, masterKey, KEY_LEN) <= 0
		|| EVP_PKEY_CTX_add1_hkdf_info(ctx, (const unsigned char*)info, strlen(info)) <= 0
		|| EVP_PKEY_derive(ctx, key, &keyLen) <= 0
		|| keyLen != KEY_LEN) {
		logPrintf(LOG_ERROR, "aes-gcm: HKDF failed\n");
		result = 1;
	}
	// clears the context's copy of the key
	EVP_PKEY_CTX_free(ctx);
	return result;
}

// AES-256-GCM: out gets len bytes of ciphertext, tag TAG_LEN bytes
static int gcmSeal(const unsigned char *key, const unsigned char *nonce,
	const char *aad, const unsigned char *in, size_t len,
	unsigned char *out, unsigned char *tag)
{
	int result = 1;
	int outLen;
	if (len > INT_MAX) {
		return 1;
	}
	EVP_CIPHER_CTX *ctx = EVP_CIPHER_CTX_new();
	if (ctx != NULL
		&& EVP_EncryptInit_ex(ctx, EVP_aes_256_gcm(), NULL, key, nonce) == 1
		&& EVP_EncryptUpdate(ctx, NULL, &outLen, (const unsigned char*)aad, strlen(aad)) == 1
		&& EVP_EncryptUpdate(ctx, out, &outLen, in, (int)len) == 1
		&& EVP_EncryptFinal_ex(ctx, out + outLen, &outLen) == 1
		&& EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_GET_TAG, TAG_LEN, tag) == 1) {
		result = 0;
	} else {
		logPrintf(LOG_ERROR, "aes-gcm: encryption failed\n");
	}
	// clears the context's copy of the key
	EVP_CIPHER_CTX_free(ctx);
	return result;
}

// Fails if the tag doesn't match; out is then zeroed
static int gcmOpen(const unsigned char *key, const unsigned char *nonce,
	const char *aad, const unsigned char *in, size_t len,
	const unsigned char *tag, unsigned char *out)
{
	int result = 1;
	int outLen;
	if (len > INT_MAX) {
		return 1;
	}
	EVP_CIPHER_CTX *ctx = EVP_CIPHER_CTX_new();
	if (ctx != NULL
		&& EVP_DecryptInit_ex(ctx, EVP_aes_256_gcm(), NULL, key, nonce) == 1
		&& EVP_DecryptUpdate(ctx, NULL, &outLen, (const unsigned char*)aad, strlen(aad)) == 1
		&& EVP_DecryptUpdate(ctx, out, &outLen, in, (int)len) == 1
		&& EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_TAG, TAG_LEN, (void*)tag) == 1
		&& EVP_DecryptFinal_ex(ctx, out + outLen, &outLen) == 1) {
		result = 0;
	} else {
		// unauthenticated data must not be used
		memset(out, 0, len);
	}
	EVP_CIPHER_CTX_free(ctx);
	return result;
}

static int getAad(EncrType type, const char *name, char *aad, size_t size)
{
	int len;
	switch (type) {
		case EncrRepository:
			len = snprintf(aad, size, AAD_PREFIX "repository");
			break;
		case EncrAction:
			len = snprintf(aad, size, AAD_PREFIX "action");
			break;
		case EncrBlock:
			if (name == NULL) {
				return 1;
			}
			len = snprintf(aad, size, AAD_PREFIX "block %s", name);
			break;
		default:
			return 1;
	}
	return (len < 0 || (size_t)len >= size) ? 1 : 0;
}

static void lockMasterKey()
{
	// keeps it out of swap, if allowed (RLIMIT_MEMLOCK)
	if (mlock(masterKey, sizeof(masterKey)) != 0) {
		logPrintf(LOG_DEBUG, "aes-gcm: mlock() failed, the key may be swapped out\n");
	}
}

// adds value to obj, or puts it if that fails
static int addField(json_object *obj, const char *key, json_object *value)
{
	if (value == NULL) {
		return 1;
	}
	if (json_object_object_add(obj, key, value) != 0) {
		json_object_put(value);
		return 1;
	}
	return 0;
}

static int encrAesGcmCreate(struct json_object *repositoryJson, const char *passphrase)
{
	unsigned char salt[SALT_LEN];
	unsigned char wrapped[WRAPPED_KEY_LEN];
	char saltHex[2 * SALT_LEN + 1];
	char wrappedHex[2 * WRAPPED_KEY_LEN + 1];
	// secret: wiped before returning
	unsigned char kek[KEY_LEN];
	uint64_t n = conf.scryptN ? (uint64_t)conf.scryptN : SCRYPT_DEFAULT_N;

	if (opened || passphrase == NULL
		|| checkScryptParams(n, SCRYPT_DEFAULT_R, SCRYPT_DEFAULT_P) != 0) {
		return 1;
	}
	lockMasterKey();
	if (RAND_bytes(masterKey, KEY_LEN) != 1 || RAND_bytes(salt, SALT_LEN) != 1
		|| RAND_bytes(wrapped, NONCE_LEN) != 1) {
		logPrintf(LOG_ERROR, "aes-gcm: RAND_bytes failed\n");
		wipeMemory(masterKey, KEY_LEN);
		return 2;
	}
	if (deriveKek(passphrase, salt, n, SCRYPT_DEFAULT_R, SCRYPT_DEFAULT_P, kek) != 0) {
		wipeMemory(kek, KEY_LEN);
		wipeMemory(masterKey, KEY_LEN);
		return 3;
	}
	int res = gcmSeal(kek, wrapped, AAD_PREFIX "wrapped key", masterKey, KEY_LEN,
		wrapped + NONCE_LEN, wrapped + NONCE_LEN + KEY_LEN);
	wipeMemory(kek, KEY_LEN);
	if (res != 0) {
		wipeMemory(masterKey, KEY_LEN);
		return 4;
	}

	toHex(salt, SALT_LEN, saltHex);
	toHex(wrapped, WRAPPED_KEY_LEN, wrappedHex);
	json_object *kdf = json_object_new_object();
	int err = kdf == NULL
		|| addField(kdf, "type", json_object_new_string("scrypt")) != 0
		|| addField(kdf, "salt", json_object_new_string(saltHex)) != 0
		|| addField(kdf, "N", json_object_new_int64((int64_t)n)) != 0
		|| addField(kdf, "r", json_object_new_int64(SCRYPT_DEFAULT_R)) != 0
		|| addField(kdf, "p", json_object_new_int64(SCRYPT_DEFAULT_P)) != 0;
	if (err) {
		json_object_put(kdf);
	}
	if (err || addField(repositoryJson, "kdf", kdf) != 0
		|| addField(repositoryJson, "wrappedKey", json_object_new_string(wrappedHex)) != 0) {
		logPrintf(LOG_ERROR, "aes-gcm: building repository.json failed\n");
		wipeMemory(masterKey, KEY_LEN);
		return 5;
	}
	opened = 1;
	return 0;
}

// a field of obj of the given type, or NULL
static json_object *getField(json_object *obj, const char *key, json_type type)
{
	json_object *field;
	if (obj == NULL || !json_object_object_get_ex(obj, key, &field)
		|| json_object_get_type(field) != type) {
		logPrintf(LOG_ERROR, "aes-gcm: repository.json has no valid '%s' field\n", key);
		return NULL;
	}
	return field;
}

static int getUint(json_object *obj, const char *key, uint64_t *value)
{
	json_object *field = getField(obj, key, json_type_int);
	if (field == NULL || json_object_get_int64(field) < 0) {
		return 1;
	}
	*value = (uint64_t)json_object_get_int64(field);
	return 0;
}

static int encrAesGcmOpen(struct json_object *repositoryJson, const char *passphrase)
{
	unsigned char salt[SALT_LEN];
	unsigned char wrapped[WRAPPED_KEY_LEN];
	// secret: wiped before returning
	unsigned char kek[KEY_LEN];
	uint64_t n, r, p;

	if (opened || passphrase == NULL) {
		return 1;
	}
	json_object *kdf = getField(repositoryJson, "kdf", json_type_object);
	json_object *type = getField(kdf, "type", json_type_string);
	json_object *saltField = getField(kdf, "salt", json_type_string);
	json_object *wrappedField = getField(repositoryJson, "wrappedKey", json_type_string);
	if (type == NULL || saltField == NULL || wrappedField == NULL
		|| getUint(kdf, "N", &n) != 0 || getUint(kdf, "r", &r) != 0
		|| getUint(kdf, "p", &p) != 0) {
		return 2;
	}
	if (strcmp(json_object_get_string(type), "scrypt") != 0) {
		logPrintf(LOG_ERROR, "aes-gcm: unsupported kdf: %s\n", json_object_get_string(type));
		return 3;
	}
	if (fromHex(json_object_get_string(saltField), salt, SALT_LEN) != 0
		|| fromHex(json_object_get_string(wrappedField), wrapped, WRAPPED_KEY_LEN) != 0) {
		logPrintf(LOG_ERROR, "aes-gcm: invalid kdf salt or wrappedKey in repository.json\n");
		return 4;
	}
	if (checkScryptParams(n, r, p) != 0) {
		return 5;
	}
	if (deriveKek(passphrase, salt, n, r, p, kek) != 0) {
		wipeMemory(kek, KEY_LEN);
		return 6;
	}
	lockMasterKey();
	int res = gcmOpen(kek, wrapped, AAD_PREFIX "wrapped key", wrapped + NONCE_LEN,
		KEY_LEN, wrapped + NONCE_LEN + KEY_LEN, masterKey);
	wipeMemory(kek, KEY_LEN);
	if (res != 0) {
		logPrintf(LOG_ERROR, "aes-gcm: the passphrase is wrong (or repository.json was modified)\n");
		return ENCR_WRONG_PASSPHRASE;
	}
	opened = 1;
	return 0;
}

static int encrAesGcmEncrypt(EncrType type, const char *name,
	const char *inBuf, size_t inSize, char *outBuf, size_t *outSize)
{
	unsigned char nonce[NONCE_LEN] = {0};
	char aad[128];
	// secret: wiped before returning
	unsigned char key[KEY_LEN];

	if (!opened || getAad(type, name, aad, sizeof(aad)) != 0) {
		logPrintf(LOG_ERROR, "encrAesGcmEncrypt: not opened, or invalid name\n");
		return 1;
	}
	if (inSize > *outSize || *outSize - inSize < OVERHEAD) {
		logPrintf(LOG_ERROR, "encrAesGcmEncrypt: output buffer too small\n");
		return 2;
	}
	unsigned char *out = (unsigned char*)outBuf;
	memcpy(out, MAGIC, MAGIC_LEN);
	if (RAND_bytes(out + MAGIC_LEN, SALT_LEN) != 1) {
		logPrintf(LOG_ERROR, "encrAesGcmEncrypt: RAND_bytes failed\n");
		return 3;
	}
	if (deriveObjectKey(out + MAGIC_LEN, key) != 0) {
		wipeMemory(key, KEY_LEN);
		return 4;
	}
	// every object has its own key, so the nonce can be fixed
	int res = gcmSeal(key, nonce, aad, (const unsigned char*)inBuf, inSize,
		out + HEADER_LEN, out + HEADER_LEN + inSize);
	wipeMemory(key, KEY_LEN);
	if (res != 0) {
		return 5;
	}
	*outSize = inSize + OVERHEAD;
	return 0;
}

static int encrAesGcmDecrypt(EncrType type, const char *name,
	const char *inBuf, size_t inSize, char *outBuf, size_t *outSize)
{
	unsigned char nonce[NONCE_LEN] = {0};
	char aad[128];
	// secret: wiped before returning
	unsigned char key[KEY_LEN];

	if (!opened || getAad(type, name, aad, sizeof(aad)) != 0) {
		logPrintf(LOG_ERROR, "encrAesGcmDecrypt: not opened, or invalid name\n");
		return 1;
	}
	// the data comes from the untrusted server
	const unsigned char *in = (const unsigned char*)inBuf;
	if (inSize < OVERHEAD || memcmp(in, MAGIC, MAGIC_LEN) != 0) {
		logPrintf(LOG_ERROR, "encrAesGcmDecrypt: not in the aes-gcm format\n");
		return 2;
	}
	size_t len = inSize - OVERHEAD;
	if (len > *outSize) {
		logPrintf(LOG_ERROR, "encrAesGcmDecrypt: encrypted data too large for the buffer\n");
		return 3;
	}
	if (deriveObjectKey(in + MAGIC_LEN, key) != 0) {
		wipeMemory(key, KEY_LEN);
		return 4;
	}
	int res = gcmOpen(key, nonce, aad, in + HEADER_LEN, len,
		in + HEADER_LEN + len, (unsigned char*)outBuf);
	wipeMemory(key, KEY_LEN);
	if (res != 0) {
		logPrintf(LOG_ERROR, "encrAesGcmDecrypt: authentication failed (modified, truncated or misplaced data)\n");
		return 5;
	}
	*outSize = len;
	return 0;
}

static void encrAesGcmClose()
{
	wipeMemory(masterKey, KEY_LEN);
	opened = 0;
}

static int encrAesGcmNeedsPassphrase()
{
	return 1;
}

Encryption encryptionAesGcm = {
	.create = encrAesGcmCreate,
	.open = encrAesGcmOpen,
	.encrypt = encrAesGcmEncrypt,
	.decrypt = encrAesGcmDecrypt,
	.lock = lockMasterKey,
	.close = encrAesGcmClose,
	.needsPassphrase = encrAesGcmNeedsPassphrase
};
