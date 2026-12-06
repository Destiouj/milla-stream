/* Post-Quantum (NIST FIPS 205 SLH-DSA-SHA2-128s) verifier for Milla updates.
 * See pq_sign.h and tools/sign-updates.py. */
#include "pq_sign.h"

#include "../core/hash.h"

#include <stdio.h>
#include <string.h>

/* Embedded 32-byte SLH-DSA-SHA2-128s public key:
 * 6812262832cac28352702bdcbea47c0557533ebec0207a0c2ff1d8fea9c049cf */
const uint8_t AU_MILLA_PQ_PUBKEY[AU_PQ_PK_BYTES] = {
    0x68u, 0x12u, 0x26u, 0x28u, 0x32u, 0xCAu, 0xC2u, 0x83u,
    0x52u, 0x70u, 0x2Bu, 0xDCu, 0xBEu, 0xA4u, 0x7Cu, 0x05u,
    0x57u, 0x53u, 0x3Eu, 0xBEu, 0xC0u, 0x20u, 0x7Au, 0x0Cu,
    0x2Fu, 0xF1u, 0xD8u, 0xFEu, 0xA9u, 0xC0u, 0x49u, 0xCFu
};

/* ---- FIPS 205 SLH-DSA-SHA2-128s constants ---- */
enum {
    PQ_N = 16,
    PQ_H = 63,
    PQ_D = 7,
    PQ_HP = 9,
    PQ_A = 12,
    PQ_K = 14,
    PQ_W = 16,
    PQ_LEN = 35,
    PQ_M = 30,

    ADRS_WOTS_HASH = 0,
    ADRS_WOTS_PK = 1,
    ADRS_TREE = 2,
    ADRS_FORS_TREE = 3,
    ADRS_FORS_ROOTS = 4
};

static const uint8_t kDomainPrefix[18] = {
    0x00u, 0x10u,
    'M', 'I', 'L', 'L', 'A', '-', 'U', 'P', 'D', 'A', 'T', 'E', 'S', '-', 'V', '1'
};

static void wr_be32(uint8_t out[4], uint32_t v)
{
    out[0] = (uint8_t)(v >> 24);
    out[1] = (uint8_t)(v >> 16);
    out[2] = (uint8_t)(v >> 8);
    out[3] = (uint8_t)v;
}

static void wr_be64(uint8_t out[8], uint64_t v)
{
    out[0] = (uint8_t)(v >> 56);
    out[1] = (uint8_t)(v >> 48);
    out[2] = (uint8_t)(v >> 40);
    out[3] = (uint8_t)(v >> 32);
    out[4] = (uint8_t)(v >> 24);
    out[5] = (uint8_t)(v >> 16);
    out[6] = (uint8_t)(v >> 8);
    out[7] = (uint8_t)v;
}

static void make_adrs_c(uint8_t adrs[22], uint8_t layer, uint64_t tree, uint8_t type,
                        uint32_t kp, uint32_t w6, uint32_t w7)
{
    adrs[0] = layer;
    wr_be64(adrs + 1, tree);
    adrs[9] = type;
    wr_be32(adrs + 10, kp);
    wr_be32(adrs + 14, w6);
    wr_be32(adrs + 18, w7);
}

static void th_sha256(const AuSha256 *pk_seed_state, const uint8_t adrs[22],
                      const uint8_t *msg, size_t msg_len, uint8_t out[PQ_N])
{
    AuSha256 c = *pk_seed_state;
    uint8_t full[32];
    au_sha256_update(&c, adrs, 22);
    au_sha256_update(&c, msg, msg_len);
    au_sha256_out(&c, full);
    memcpy(out, full, PQ_N);
}

static void h_msg_sha256(const uint8_t r[PQ_N], const uint8_t pk_seed[PQ_N], const uint8_t pk_root[PQ_N],
                         const uint8_t *msg, size_t msg_len, uint8_t out[PQ_M])
{
    AuSha256 c;
    uint8_t d[32];
    au_sha256_init(&c);
    au_sha256_update(&c, r, PQ_N);
    au_sha256_update(&c, pk_seed, PQ_N);
    au_sha256_update(&c, pk_root, PQ_N);
    au_sha256_update(&c, kDomainPrefix, sizeof kDomainPrefix);
    if (msg_len > 0)
        au_sha256_update(&c, msg, msg_len);
    au_sha256_out(&c, d);

    /* MGF1-SHA-256 with m=30 <= 32 needs only counter 0x00000000 */
    static const uint8_t kCtr0[4] = {0, 0, 0, 0};
    uint8_t mgf[32];
    au_sha256_init(&c);
    au_sha256_update(&c, r, PQ_N);
    au_sha256_update(&c, pk_seed, PQ_N);
    au_sha256_update(&c, d, 32);
    au_sha256_update(&c, kCtr0, 4);
    au_sha256_out(&c, mgf);
    memcpy(out, mgf, PQ_M);
}

static void wots_pk_from_sig(const AuSha256 *seed_st, const uint8_t *sig, const uint8_t msg[PQ_N],
                             uint8_t layer, uint64_t tree, uint32_t kp, uint8_t out[PQ_N])
{
    uint8_t nibs[PQ_LEN];
    uint32_t csum = 0;
    for (int i = 0; i < PQ_N; i++) {
        uint8_t hi = (uint8_t)(msg[i] >> 4);
        uint8_t lo = (uint8_t)(msg[i] & 0x0Fu);
        nibs[2 * i] = hi;
        nibs[2 * i + 1] = lo;
        csum += (uint32_t)(15u - hi) + (uint32_t)(15u - lo);
    }
    nibs[32] = (uint8_t)((csum >> 8) & 0x0Fu);
    nibs[33] = (uint8_t)((csum >> 4) & 0x0Fu);
    nibs[34] = (uint8_t)(csum & 0x0Fu);

    uint8_t tmp[PQ_LEN * PQ_N];
    uint8_t adrs[22];
    for (uint32_t i = 0; i < PQ_LEN; i++) {
        uint8_t *cur = tmp + i * PQ_N;
        memcpy(cur, sig + i * PQ_N, PQ_N);
        for (uint32_t s = nibs[i]; s < PQ_W - 1; s++) {
            make_adrs_c(adrs, layer, tree, ADRS_WOTS_HASH, kp, i, s);
            th_sha256(seed_st, adrs, cur, PQ_N, cur);
        }
    }
    make_adrs_c(adrs, layer, tree, ADRS_WOTS_PK, kp, 0, 0);
    th_sha256(seed_st, adrs, tmp, sizeof tmp, out);
}

static void xmss_pk_from_sig(const AuSha256 *seed_st, uint32_t idx, const uint8_t *sig_xmss,
                             const uint8_t msg[PQ_N], uint8_t layer, uint64_t tree, uint8_t out[PQ_N])
{
    uint8_t node[PQ_N];
    uint8_t pair[2 * PQ_N];
    uint8_t adrs[22];
    const uint8_t *auth = sig_xmss + PQ_LEN * PQ_N;

    wots_pk_from_sig(seed_st, sig_xmss, msg, layer, tree, idx, node);
    for (uint32_t k = 0; k < PQ_HP; k++) {
        const uint8_t *ak = auth + k * PQ_N;
        uint32_t tidx = idx >> (k + 1u);
        if (((idx >> k) & 1u) == 0) {
            memcpy(pair, node, PQ_N);
            memcpy(pair + PQ_N, ak, PQ_N);
        } else {
            memcpy(pair, ak, PQ_N);
            memcpy(pair + PQ_N, node, PQ_N);
        }
        make_adrs_c(adrs, layer, tree, ADRS_TREE, 0, k + 1u, tidx);
        th_sha256(seed_st, adrs, pair, sizeof pair, node);
    }
    memcpy(out, node, PQ_N);
}

static void fors_pk_from_sig(const AuSha256 *seed_st, const uint8_t *sig_fors, const uint8_t md[21],
                             uint64_t tree, uint32_t kp, uint8_t out[PQ_N])
{
    uint8_t roots[PQ_K * PQ_N];
    uint8_t pair[2 * PQ_N];
    uint8_t adrs[22];
    uint32_t bit_pos = 0;
    const size_t stride = (size_t)(1 + PQ_A) * PQ_N;
    const uint32_t t_leaves = 1u << PQ_A;

    for (uint32_t i = 0; i < PQ_K; i++) {
        uint32_t idx = 0;
        for (int b = 0; b < PQ_A; b++) {
            uint8_t byte = md[bit_pos >> 3];
            uint32_t bit = (uint32_t)((byte >> (7u - (bit_pos & 7u))) & 1u);
            idx = (idx << 1) | bit;
            bit_pos++;
        }
        const uint8_t *chunk = sig_fors + (size_t)i * stride;
        const uint8_t *sk_val = chunk;
        const uint8_t *auth = chunk + PQ_N;
        uint32_t tidx = i * t_leaves + idx;
        uint8_t node[PQ_N];

        make_adrs_c(adrs, 0, tree, ADRS_FORS_TREE, kp, 0, tidx);
        th_sha256(seed_st, adrs, sk_val, PQ_N, node);

        for (uint32_t j = 0; j < PQ_A; j++) {
            const uint8_t *aj = auth + j * PQ_N;
            tidx >>= 1;
            if (((idx >> j) & 1u) == 0) {
                memcpy(pair, node, PQ_N);
                memcpy(pair + PQ_N, aj, PQ_N);
            } else {
                memcpy(pair, aj, PQ_N);
                memcpy(pair + PQ_N, node, PQ_N);
            }
            make_adrs_c(adrs, 0, tree, ADRS_FORS_TREE, kp, j + 1u, tidx);
            th_sha256(seed_st, adrs, pair, sizeof pair, node);
        }
        memcpy(roots + i * PQ_N, node, PQ_N);
    }
    make_adrs_c(adrs, 0, tree, ADRS_FORS_ROOTS, kp, 0, 0);
    th_sha256(seed_st, adrs, roots, sizeof roots, out);
}

bool au_slh_dsa_sha2_128s_verify(const uint8_t *msg, size_t msg_len,
                                 const uint8_t sig[AU_PQ_SIG_BYTES],
                                 const uint8_t pk[AU_PQ_PK_BYTES])
{
    if (!sig || !pk || (!msg && msg_len > 0))
        return false;

    const uint8_t *pk_seed = pk;
    const uint8_t *pk_root = pk + PQ_N;

    /* Precompute SHA-256 state for PK.seed || 0^48 (one 64-byte block) */
    uint8_t pad_block[64];
    memset(pad_block, 0, sizeof pad_block);
    memcpy(pad_block, pk_seed, PQ_N);
    AuSha256 seed_st;
    au_sha256_init(&seed_st);
    au_sha256_update(&seed_st, pad_block, 64);

    const uint8_t *r = sig;
    const uint8_t *sig_fors = sig + PQ_N;
    const size_t fors_len = (size_t)PQ_K * (1u + PQ_A) * PQ_N;
    const uint8_t *sig_ht = sig_fors + fors_len;

    uint8_t digest[PQ_M];
    h_msg_sha256(r, pk_seed, pk_root, msg, msg_len, digest);

    uint64_t idx_tree = 0;
    for (int i = 0; i < 7; i++)
        idx_tree = (idx_tree << 8) | (uint64_t)digest[21 + i];
    idx_tree &= ((1ULL << (PQ_H - PQ_HP)) - 1ULL);

    uint32_t idx_leaf = (((uint32_t)digest[28] << 8) | (uint32_t)digest[29]) & ((1u << PQ_HP) - 1u);

    uint8_t node[PQ_N];
    fors_pk_from_sig(&seed_st, sig_fors, digest, idx_tree, idx_leaf, node);

    const size_t xmss_len = (size_t)(PQ_LEN + PQ_HP) * PQ_N;
    for (uint8_t layer = 0; layer < PQ_D; layer++) {
        const uint8_t *s_xmss = sig_ht + (size_t)layer * xmss_len;
        xmss_pk_from_sig(&seed_st, idx_leaf, s_xmss, node, layer, idx_tree, node);
        idx_leaf = (uint32_t)(idx_tree & ((1u << PQ_HP) - 1u));
        idx_tree >>= PQ_HP;
    }

    uint8_t diff = 0;
    for (int i = 0; i < PQ_N; i++)
        diff |= (uint8_t)(node[i] ^ pk_root[i]);
    return diff == 0;
}

/* ---- Hex & Base64 helpers + Signed Build List Envelope Verifier ---- */

static int hex_nibble(char c)
{
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}

bool au_pq_hex_to_bytes32(const char *hex, uint8_t out[32])
{
    if (!hex || !out)
        return false;
    for (int i = 0; i < 32; i++) {
        int hi = hex_nibble(hex[2 * i]);
        int lo = hex_nibble(hex[2 * i + 1]);
        if (hi < 0 || lo < 0)
            return false;
        out[i] = (uint8_t)((hi << 4) | lo);
    }
    return hex[64] == 0;
}

static int b64_val(unsigned char c)
{
    if (c >= 'A' && c <= 'Z')
        return c - 'A';
    if (c >= 'a' && c <= 'z')
        return c - 'a' + 26;
    if (c >= '0' && c <= '9')
        return c - '0' + 52;
    if (c == '+')
        return 62;
    if (c == '/')
        return 63;
    return -1;
}

static bool b64_decode_exact(const char *src, size_t len, uint8_t *out, size_t expected_len)
{
    uint32_t acc = 0;
    int bits = 0;
    size_t out_n = 0;
    int pads = 0;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)src[i];
        if (c == '\n' || c == '\r' || c == ' ' || c == '\t')
            continue;
        if (c == '=') {
            pads++;
            if (pads > 2)
                return false;
            continue;
        }
        if (pads > 0)
            return false;
        int v = b64_val(c);
        if (v < 0)
            return false;
        acc = (acc << 6) | (uint32_t)v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            if (out_n >= expected_len)
                return false;
            out[out_n++] = (uint8_t)((acc >> bits) & 0xFFu);
        }
    }
    return out_n == expected_len;
}

static void set_err(char *err_buf, size_t err_cap, const char *msg)
{
    if (err_buf && err_cap > 0)
        snprintf(err_buf, err_cap, "%s", msg);
}

bool au_pq_verify_signed_list(const char *text, size_t len, const uint8_t pk[AU_PQ_PK_BYTES],
                              char **out_body, size_t *out_body_len,
                              char *err_buf, size_t err_cap)
{
    if (out_body)
        *out_body = NULL;
    if (out_body_len)
        *out_body_len = 0;
    if (!text || len < 128 || !pk) {
        set_err(err_buf, err_cap, "Signed build list is empty or truncated.");
        return false;
    }

    /* Normalize CRLF -> LF into a temporary NUL-terminated buffer */
    char *norm = au_alloc(len + 1);
    size_t nlen = 0;
    for (size_t i = 0; i < len; i++) {
        if (text[i] == '\r')
            continue;
        norm[nlen++] = text[i];
    }
    norm[nlen] = 0;

    static const char kBeginList[] = "-----BEGIN MILLA PQ-SIGNED BUILD LIST V1-----\n";
    static const char kBeginSig[] = "\n-----BEGIN MILLA PQ SIGNATURE-----\n";
    static const char kEndSig[] = "\n-----END MILLA PQ SIGNATURE-----";

    if (nlen < sizeof(kBeginList) - 1 || memcmp(norm, kBeginList, sizeof(kBeginList) - 1) != 0) {
        au_free(norm);
        set_err(err_buf, err_cap, "Build list missing PQ header (untrusted).");
        return false;
    }

    const char *sig_hdr = strstr(norm, kBeginSig);
    if (!sig_hdr) {
        au_free(norm);
        set_err(err_buf, err_cap, "Build list missing PQ signature block.");
        return false;
    }

    /* Signed body runs from byte 0 through the '\n' right before BEGIN SIGNATURE */
    size_t body_len = (size_t)(sig_hdr - norm) + 1u;
    const char *b64_start = sig_hdr + sizeof(kBeginSig) - 1u;
    const char *sig_end = strstr(b64_start, kEndSig);
    if (!sig_end) {
        au_free(norm);
        set_err(err_buf, err_cap, "Build list missing PQ signature footer.");
        return false;
    }

    /* Reject any stray non-whitespace trailing bytes after END SIGNATURE */
    const char *trail = sig_end + sizeof(kEndSig) - 1u;
    while (*trail) {
        if (*trail != '\n' && *trail != ' ' && *trail != '\t') {
            au_free(norm);
            set_err(err_buf, err_cap, "Build list has unexpected trailing data.");
            return false;
        }
        trail++;
    }

    /* Require alg|SLH-DSA-SHA2-128s, key-start|<pk>, and key-end|<pk> as last body line */
    bool have_alg = false, have_kstart = false, have_kend = false;
    uint8_t kstart[32], kend[32];
    size_t pos = 0;
    size_t last_line_start = 0, last_line_len = 0;
    while (pos < body_len) {
        size_t eol = pos;
        while (eol < body_len && norm[eol] != '\n')
            eol++;
        size_t ll = eol - pos;
        if (ll > 0) {
            last_line_start = pos;
            last_line_len = ll;
            if (ll == 21 && memcmp(norm + pos, "alg|SLH-DSA-SHA2-128s", 21) == 0) {
                have_alg = true;
            } else if (ll == 10 + 64 && memcmp(norm + pos, "key-start|", 10) == 0) {
                char hex[65];
                memcpy(hex, norm + pos + 10, 64);
                hex[64] = 0;
                if (au_pq_hex_to_bytes32(hex, kstart))
                    have_kstart = true;
            } else if (ll == 8 + 64 && memcmp(norm + pos, "key-end|", 8) == 0) {
                char hex[65];
                memcpy(hex, norm + pos + 8, 64);
                hex[64] = 0;
                if (au_pq_hex_to_bytes32(hex, kend))
                    have_kend = true;
            }
        }
        pos = eol + 1u;
    }

    /* Enforce key-end is the final line of the signed body */
    if (!have_alg || !have_kstart || !have_kend || last_line_len != 8 + 64 ||
        memcmp(norm + last_line_start, "key-end|", 8) != 0) {
        au_free(norm);
        set_err(err_buf, err_cap, "Build list missing key-start or key-end anchor.");
        return false;
    }

    uint8_t kdiff = 0;
    for (int i = 0; i < 32; i++)
        kdiff |= (uint8_t)((kstart[i] ^ pk[i]) | (kend[i] ^ pk[i]));
    if (kdiff != 0) {
        au_free(norm);
        set_err(err_buf, err_cap, "Build list public key does not match Milla.");
        return false;
    }

    /* Decode 7856-byte SLH-DSA-SHA2-128s signature */
    uint8_t *sig = au_alloc(AU_PQ_SIG_BYTES);
    bool b64_ok = b64_decode_exact(b64_start, (size_t)(sig_end - b64_start), sig, AU_PQ_SIG_BYTES);
    if (!b64_ok) {
        au_free(sig);
        au_free(norm);
        set_err(err_buf, err_cap, "Build list PQ signature is malformed.");
        return false;
    }

    bool verified = au_slh_dsa_sha2_128s_verify((const uint8_t *)norm, body_len, sig, pk);
    au_free(sig);
    if (!verified) {
        au_free(norm);
        set_err(err_buf, err_cap, "PQ signature FAILED! Build list was tampered with.");
        return false;
    }

    if (out_body) {
        char *ret = au_alloc(body_len + 1u);
        memcpy(ret, norm, body_len);
        ret[body_len] = 0;
        *out_body = ret;
    }
    if (out_body_len)
        *out_body_len = body_len;
    au_free(norm);
    return true;
}
