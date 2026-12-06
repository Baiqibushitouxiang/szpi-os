/* 主机以系统 SHA-256 实现同一套 PSA 流式校验接口。 */
#pragma once
#include <stdint.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
#include <bcrypt.h>
typedef BCRYPT_HASH_HANDLE psa_hash_operation_t;
#else
#include <openssl/evp.h>
typedef EVP_MD_CTX *psa_hash_operation_t;
#endif
typedef int psa_status_t;
#define PSA_HASH_OPERATION_INIT NULL
enum { PSA_ALG_SHA_256 = 1, PSA_SUCCESS = 0, PSA_ERROR_INVALID_SIGNATURE = -1 };
static int psa_crypto_init(void) { return PSA_SUCCESS; }
static int psa_hash_setup(psa_hash_operation_t *h, int alg)
{
    assert(alg == PSA_ALG_SHA_256);
#ifdef _WIN32
    return BCryptCreateHash(BCRYPT_SHA256_ALG_HANDLE, h, NULL, 0, NULL, 0, 0);
#else
    *h = EVP_MD_CTX_new();
    return *h && EVP_DigestInit_ex(*h, EVP_sha256(), NULL) ? 0 : -2;
#endif
}
static int psa_hash_update(psa_hash_operation_t *h, const unsigned char *p, size_t n)
{
#ifdef _WIN32
    return BCryptHashData(*h, (PUCHAR)p, (ULONG)n, 0);
#else
    return EVP_DigestUpdate(*h, p, n) ? 0 : -2;
#endif
}
static int psa_hash_verify(psa_hash_operation_t *h, const unsigned char *expected, size_t n)
{
    unsigned char digest[32];
#ifdef _WIN32
    if (BCryptFinishHash(*h, digest, sizeof(digest), 0)) return -2;
#else
    unsigned int length;
    if (!EVP_DigestFinal_ex(*h, digest, &length) || length != sizeof(digest)) return -2;
#endif
    return n == sizeof(digest) && !memcmp(digest, expected, n) ? 0 : PSA_ERROR_INVALID_SIGNATURE;
}
static void psa_hash_abort(psa_hash_operation_t *h)
{
#ifdef _WIN32
    if (*h) BCryptDestroyHash(*h);
#else
    EVP_MD_CTX_free(*h);
#endif
    *h = NULL;
}
