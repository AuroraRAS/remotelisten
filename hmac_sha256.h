#ifndef REMOTELISTEN_HMAC_SHA256_H
#define REMOTELISTEN_HMAC_SHA256_H

#include <stddef.h>
#include <stdint.h>

#define SHA256_DIGEST_LEN 32
#define SHA256_BLOCK_LEN  64

typedef struct {
    uint32_t state[8];
    uint64_t bitlen;
    uint8_t  data[SHA256_BLOCK_LEN];
    size_t   datalen;
} sha256_ctx_t;

typedef struct {
    sha256_ctx_t inner;
    uint8_t      opad[SHA256_BLOCK_LEN];
} hmac_sha256_ctx_t;

void sha256_init(sha256_ctx_t *ctx);
void sha256_update(sha256_ctx_t *ctx, const uint8_t *data, size_t len);
void sha256_final(sha256_ctx_t *ctx, uint8_t out[SHA256_DIGEST_LEN]);

void hmac_sha256_init(hmac_sha256_ctx_t *ctx, const uint8_t *key, size_t key_len);
void hmac_sha256_update(hmac_sha256_ctx_t *ctx, const uint8_t *data, size_t len);
void hmac_sha256_final(hmac_sha256_ctx_t *ctx, uint8_t out[SHA256_DIGEST_LEN]);
void hmac_sha256(const uint8_t *key, size_t key_len,
                 const uint8_t *data, size_t data_len,
                 uint8_t out[SHA256_DIGEST_LEN]);

int ct_memcmp(const uint8_t *a, const uint8_t *b, size_t len);
void secure_zero(void *ptr, size_t len);

#endif /* REMOTELISTEN_HMAC_SHA256_H */
