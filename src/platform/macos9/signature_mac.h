/* Signature verification for post-quantum secure updates.
 * Uses Ed25519 signatures with SHA-512 hashing.
 * Portable C99. */
#ifndef AURA_MACOS9_SIGNATURE_MAC_H
#define AURA_MACOS9_SIGNATURE_MAC_H

#include <stdbool.h>
#include <stddef.h>

/* Verify a signature block for a downloaded binary.
 * Returns true if signature is valid, false otherwise. */
bool mac_verify_signature(const uint8_t *data, size_t data_len,
                          const uint8_t *sig_data, size_t sig_len);

/* Parse a signature file format and return signature block structure.
 * Returns 0 on success, error code on failure. */
int mac_parse_signature_file(const uint8_t *data, size_t len,
                             uint8_t *out_magic, uint8_t out_sig[64],
                             uint8_t out_sig_hash[64], uint8_t out_data_hash[64]);

/* Verify Ed25519 signature against data.
 * Returns true if valid. */
bool mac_ed25519_verify(const uint8_t *data, size_t data_len,
                       const uint8_t *signature, size_t sig_len,
                       const uint8_t *public_key, size_t pub_key_len);

/* Get signature file size (should match signature data). */
#define MAC_SIG_MAGIC 0x53474F43ULL
#define MAC_SIG_VERSION 1
#define MAC_SIG_HEADER_SIZE 128
#define MAC_SIG_FULL_SIZE 640

#endif
