/* Host C99 cross-verification test: verifies tools/sign-updates.py output
 * (signed-updates.txt) against Milla's embedded SLH-DSA-SHA2-128s C verifier
 * (src/browser/pq_sign.c) and checks all tamper rejection cases. */
#include "browser/pq_sign.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Minimal standalone allocator shims matching core/core.h for host test. */
void *(au_alloc)(size_t n) { return malloc(n ? n : 1); }
void (au_free)(void *p) { free(p); }
unsigned au_heap_zone_set(unsigned z) { (void)z; return 0; }

int main(int argc, char **argv)
{
    const char *path = argc > 1 ? argv[1] : "signed-updates.txt";
    FILE *f = fopen(path, "rb");
    if (!f) {
        fprintf(stderr, "Cannot open %s\n", path);
        return 1;
    }
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *buf = malloc((size_t)sz + 16);
    if (!buf || fread(buf, 1, (size_t)sz, f) != (size_t)sz) {
        fprintf(stderr, "Read error\n");
        fclose(f);
        free(buf);
        return 1;
    }
    fclose(f);
    buf[sz] = 0;

    char *body = NULL;
    size_t body_len = 0;
    char err[160] = "";

    /* 1. Valid signed-updates.txt must verify cleanly */
    if (!au_pq_verify_signed_list(buf, (size_t)sz, AU_MILLA_PQ_PUBKEY, &body, &body_len, err, sizeof err)) {
        fprintf(stderr, "FAIL: valid %s rejected: %s\n", path, err);
        free(buf);
        return 1;
    }
    printf("PASS: valid %s verified (%zu-byte signed body)\n", path, body_len);
    free(body);

    /* 2. Flip 1 byte in body -> must reject */
    char *tamper = malloc((size_t)sz + 16);
    memcpy(tamper, buf, (size_t)sz + 1);
    char *seqp = strstr(tamper, "seq|");
    if (seqp)
        seqp[4] = (seqp[4] == '1') ? '2' : '1';
    if (au_pq_verify_signed_list(tamper, (size_t)sz, AU_MILLA_PQ_PUBKEY, NULL, NULL, err, sizeof err)) {
        fprintf(stderr, "FAIL: body tamper was accepted!\n");
        return 1;
    }
    printf("PASS: body tamper rejected (%s)\n", err);

    /* 3. Tamper key-end -> must reject */
    memcpy(tamper, buf, (size_t)sz + 1);
    char *ke = strstr(tamper, "key-end|");
    if (ke)
        ke[8] = (ke[8] == '0') ? '1' : '0';
    if (au_pq_verify_signed_list(tamper, (size_t)sz, AU_MILLA_PQ_PUBKEY, NULL, NULL, err, sizeof err)) {
        fprintf(stderr, "FAIL: key-end tamper was accepted!\n");
        return 1;
    }
    printf("PASS: key-end tamper rejected (%s)\n", err);

    /* 4. Append trailing text after signature footer -> must reject */
    memcpy(tamper, buf, (size_t)sz);
    memcpy(tamper + sz, "allow|evil\n", 12);
    if (au_pq_verify_signed_list(tamper, (size_t)sz + 11, AU_MILLA_PQ_PUBKEY, NULL, NULL, err, sizeof err)) {
        fprintf(stderr, "FAIL: trailing injection was accepted!\n");
        return 1;
    }
    printf("PASS: trailing injection rejected (%s)\n", err);

    /* 5. Wrong embedded public key -> must reject */
    uint8_t wrong_pk[32];
    memcpy(wrong_pk, AU_MILLA_PQ_PUBKEY, 32);
    wrong_pk[31] ^= 0x01u;
    if (au_pq_verify_signed_list(buf, (size_t)sz, wrong_pk, NULL, NULL, err, sizeof err)) {
        fprintf(stderr, "FAIL: wrong public key was accepted!\n");
        return 1;
    }
    printf("PASS: wrong public key rejected (%s)\n", err);

    free(tamper);
    free(buf);
    return 0;
}
