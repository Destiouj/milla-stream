/* Post-Quantum (NIST FIPS 205 SLH-DSA-SHA2-128s) signature verification for
 * Milla's signed update build list and revocation blacklist.
 *
 * Pure portable C99 using Milla's built-in SHA-256 (src/core/hash.h).
 * Zero lattice arithmetic, zero third-party crypto dependencies. */
#ifndef AURA_BROWSER_PQ_SIGN_H
#define AURA_BROWSER_PQ_SIGN_H

#include "../core/core.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define AU_PQ_PK_BYTES  32u
#define AU_PQ_SIG_BYTES 7856u

/* Embedded 32-byte SLH-DSA-SHA2-128s public key (PK.seed || PK.root).
 * The matching 64-byte private key is kept strictly offline by the maintainer. */
extern const uint8_t AU_MILLA_PQ_PUBKEY[AU_PQ_PK_BYTES];

/* Verify a raw NIST FIPS 205 SLH-DSA-SHA2-128s signature (context "MILLA-UPDATES-V1"). */
bool au_slh_dsa_sha2_128s_verify(const uint8_t *msg, size_t msg_len,
                                 const uint8_t sig[AU_PQ_SIG_BYTES],
                                 const uint8_t pk[AU_PQ_PK_BYTES]);

/* Verify a complete signed build-list document (checks framing, key-start and
 * key-end matching pk, strict base64 decoding, and SLH-DSA-SHA2-128s signature).
 * On success returns an au_alloc'd LF-normalized copy of the verified signed body
 * in *out_body / *out_body_len (caller frees with au_free). */
bool au_pq_verify_signed_list(const char *text, size_t len, const uint8_t pk[AU_PQ_PK_BYTES],
                              char **out_body, size_t *out_body_len,
                              char *err_buf, size_t err_cap);

/* Parse 64 hex chars into 32 bytes. Returns false if malformed. */
bool au_pq_hex_to_bytes32(const char *hex, uint8_t out[32]);

#endif
