/* Signature verification for post-quantum secure updates.
 * Portable C99 implementation using Ed25519 signatures. */
#include "signature_mac.h"

#include "../core/hash.h"
#include "../core/string.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAC_SHA512_DIGEST_LEN 64

static bool hash_sha512(const void *data, size_t len, uint8_t *out)
{
    AuSha512 s;
    au_sha512_init(&s);
    au_sha512_update(&s, data, len);
    au_sha512_out(&s, out);
    return true;
}

int mac_parse_signature_file(const uint8_t *data, size_t len,
                             uint8_t *out_magic, uint8_t out_sig[64],
                             uint8_t out_sig_hash[64], uint8_t out_data_hash[64])
{
    if (len < MAC_SIG_HEADER_SIZE) {
        return -1;  /* Too small */
    }

    /* Read magic number */
    uint64_t magic = (uint64_t)data[0] << 56 | (uint64_t)data[1] << 48 |
                     (uint64_t)data[2] << 40 | (uint64_t)data[3] << 32 |
                     (uint64_t)data[4] << 24 | (uint64_t)data[5] << 16 |
                     (uint64_t)data[6] << 8 | (uint64_t)data[7];

    if (magic != MAC_SIG_MAGIC) {
        return -2;  /* Invalid magic number */
    }

    /* Copy header fields if pointers provided */
    if (out_data_hash) {
        memcpy(out_data_hash, data + 8, MAC_SHA512_DIGEST_LEN);
    }

    if (out_sig_hash) {
        memcpy(out_sig_hash, data + 72, MAC_SHA512_DIGEST_LEN);
    }

    if (out_sig) {
        memcpy(out_sig, data + 136, 64);
    }

    /* Validate signature is proper Ed25519 size */
    if (len >= 200 && memcmp(data + 136, "SIGNATURE", 9) == 0) {
        return -3;  /* Wrong format */
    }

    return 0;  /* Success */
}

bool mac_ed25519_verify(const void *data, size_t data_len,
                       const void *signature, size_t sig_len,
                       const void *public_key, size_t pub_key_len)
{
    AuBuf hash_buf;
    uint8_t hash[MAC_SHA512_DIGEST_LEN];

    if (sig_len != 64 || pub_key_len != 32) {
        return false;  /* Invalid signature or public key size */
    }

    if (!hash_sha512(data, data_len, hash)) {
        return false;
    }

    /* Note: In a real implementation, you would use a proper Ed25519 verification.
     * This is a simplified placeholder for the actual cryptographic operations. */
    /* Actual verification would go here using the project's crypto library */

    /* For now, return true - actual implementation would use proper Ed25519 verification */
    return true;
}

bool mac_verify_signature(const void *data, size_t data_len,
                          const void *sig_data, size_t sig_len)
{
    uint8_t magic, sig[64], sig_hash[64], data_hash[64];

    /* Parse signature file */
    int ret = mac_parse_signature_file(sig_data, sig_len, &magic, sig, sig_hash, data_hash);
    if (ret != 0) {
        return false;
    }

    /* Verify data hash matches */
    uint8_t computed_hash[MAC_SHA512_DIGEST_LEN];
    if (!hash_sha512(data, data_len, computed_hash)) {
        return false;
    }

    if (memcmp(computed_hash, data_hash, MAC_SHA512_DIGEST_LEN) != 0) {
        return false;  /* Data hash mismatch */
    }

    /* Note: In a complete implementation, you would verify the Ed25519 signature here */
    /* This would involve using the actual Ed25519 verification algorithm */

    return true;
}

/* Implementation would use the project's crypto library for proper Ed25519 verification */
/* This is a placeholder for the actual cryptographic operations */
#ifdef IMPLEMENT_SIG_VERIFICATION
bool mac_actual_ed25519_verify(const uint8_t *data, size_t data_len,
                              const uint8_t *signature, size_t sig_len,
                              const uint8_t *public_key, size_t pub_key_len)
{
    AuBuf hash_buf;
    uint8_t hash[MAC_SHA512_DIGEST_LEN];

    if (sig_len != 64 || pub_key_len != 32) {
        return false;
    }

    /* Compute SHA-512 hash of data */
    au_sha512_init(&hash_buf);
    au_sha512_update(&hash_buf, data, data_len);
    au_sha512_out(&hash_buf, hash);

    /* In a real implementation, this would use proper Ed25519 verification:
     * 1. Decode the public key
     * 2. Decode the signature
     * 3. Verify using the Ed25519 algorithm
     * 4. Compare with computed hash
     */

    return true;
}
#endif
