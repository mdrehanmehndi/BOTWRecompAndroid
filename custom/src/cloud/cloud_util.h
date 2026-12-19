#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint32_t state[8];
    uint64_t bitlen;
    uint8_t data[64];
    size_t datalen;
} CloudSha256Ctx;

void cloud_sha256_init(CloudSha256Ctx *ctx);
void cloud_sha256_update(CloudSha256Ctx *ctx, const void *data, size_t len);
void cloud_sha256_final(CloudSha256Ctx *ctx, uint8_t hash[32]);
void cloud_sha256_bytes(const void *data, size_t len, uint8_t out_hash[32]);
void cloud_sha256_to_hex(const uint8_t hash[32], char out_hex[65]);
void cloud_sha256_hex(const void *data, size_t len, char out_hex[65]);

char *cloud_base64_encode(const uint8_t *data, size_t len, size_t *out_len);
uint8_t *cloud_base64_decode(const char *b64, size_t b64_len, size_t *out_len);

// Top-level JSON object parsers (depth-aware, skip string literals & nested objects).
bool cloud_json_get_str(const char *json, const char *key, char *out, size_t out_cap);
bool cloud_json_get_str_alloc(const char *json, const char *key, char **out_str, size_t *out_len);
bool cloud_json_get_int64(const char *json, const char *key, int64_t *out_val);
bool cloud_json_get_bool(const char *json, const char *key, bool *out_val);
bool cloud_json_get_subobject(const char *json, const char *key, char *out, size_t out_cap);

// Append JSON-escaped string (without surrounding quotes) into dst.
size_t cloud_json_escape(const char *src, char *dst, size_t dst_cap);

// Append URL-encoded string into dst.
size_t cloud_url_encode(const char *src, char *dst, size_t dst_cap);

// Atomic file I/O helpers.
bool cloud_mkdirs(const char *path, mode_t mode);
bool cloud_write_file_atomic(const char *path, const void *data, size_t len, mode_t mode);
uint8_t *cloud_read_file(const char *path, size_t max_bytes, size_t *out_len);

#ifdef __cplusplus
}
#endif
