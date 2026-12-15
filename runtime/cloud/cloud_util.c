#include "cloud_util.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

// ------------------------------------------------------------------ SHA-256 (FIPS 180-4)
static const uint32_t k_sha256[64] = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
    0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
    0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
    0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
    0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
    0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
    0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
    0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u
};

#define ROTR(x, n) (((x) >> (n)) | ((x) << (32 - (n))))

static void sha256_transform(CloudSha256Ctx *ctx, const uint8_t data[64]) {
    uint32_t m[64];
    for (int i = 0, j = 0; i < 16; ++i, j += 4)
        m[i] = ((uint32_t)data[j] << 24) | ((uint32_t)data[j + 1] << 16) |
               ((uint32_t)data[j + 2] << 8) | ((uint32_t)data[j + 3]);
    for (int i = 16; i < 64; ++i) {
        uint32_t s0 = ROTR(m[i - 15], 7) ^ ROTR(m[i - 15], 18) ^ (m[i - 15] >> 3);
        uint32_t s1 = ROTR(m[i - 2], 17) ^ ROTR(m[i - 2], 19) ^ (m[i - 2] >> 10);
        m[i] = m[i - 16] + s0 + m[i - 7] + s1;
    }
    uint32_t a = ctx->state[0], b = ctx->state[1], c = ctx->state[2], d = ctx->state[3];
    uint32_t e = ctx->state[4], f = ctx->state[5], g = ctx->state[6], h = ctx->state[7];
    for (int i = 0; i < 64; ++i) {
        uint32_t S1 = ROTR(e, 6) ^ ROTR(e, 11) ^ ROTR(e, 25);
        uint32_t ch = (e & f) ^ ((~e) & g);
        uint32_t t1 = h + S1 + ch + k_sha256[i] + m[i];
        uint32_t S0 = ROTR(a, 2) ^ ROTR(a, 13) ^ ROTR(a, 22);
        uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        uint32_t t2 = S0 + maj;
        h = g; g = f; f = e; e = d + t1;
        d = c; c = b; b = a; a = t1 + t2;
    }
    ctx->state[0] += a; ctx->state[1] += b; ctx->state[2] += c; ctx->state[3] += d;
    ctx->state[4] += e; ctx->state[5] += f; ctx->state[6] += g; ctx->state[7] += h;
}

void cloud_sha256_init(CloudSha256Ctx *ctx) {
    ctx->datalen = 0;
    ctx->bitlen = 0;
    ctx->state[0] = 0x6a09e667u; ctx->state[1] = 0xbb67ae85u;
    ctx->state[2] = 0x3c6ef372u; ctx->state[3] = 0xa54ff53au;
    ctx->state[4] = 0x510e527fu; ctx->state[5] = 0x9b05688cu;
    ctx->state[6] = 0x1f83d9abu; ctx->state[7] = 0x5be0cd19u;
}

void cloud_sha256_update(CloudSha256Ctx *ctx, const void *data, size_t len) {
    const uint8_t *p = (const uint8_t *)data;
    for (size_t i = 0; i < len; ++i) {
        ctx->data[ctx->datalen++] = p[i];
        if (ctx->datalen == 64) {
            sha256_transform(ctx, ctx->data);
            ctx->bitlen += 512;
            ctx->datalen = 0;
        }
    }
}

void cloud_sha256_final(CloudSha256Ctx *ctx, uint8_t hash[32]) {
    size_t i = ctx->datalen;
    if (ctx->datalen < 56) {
        ctx->data[i++] = 0x80;
        while (i < 56) ctx->data[i++] = 0x00;
    } else {
        ctx->data[i++] = 0x80;
        while (i < 64) ctx->data[i++] = 0x00;
        sha256_transform(ctx, ctx->data);
        memset(ctx->data, 0, 56);
    }
    ctx->bitlen += (uint64_t)ctx->datalen * 8u;
    for (int b = 0; b < 8; ++b)
        ctx->data[63 - b] = (uint8_t)((ctx->bitlen >> (b * 8)) & 0xffu);
    sha256_transform(ctx, ctx->data);
    for (int w = 0; w < 8; ++w) {
        hash[w * 4 + 0] = (uint8_t)((ctx->state[w] >> 24) & 0xffu);
        hash[w * 4 + 1] = (uint8_t)((ctx->state[w] >> 16) & 0xffu);
        hash[w * 4 + 2] = (uint8_t)((ctx->state[w] >> 8) & 0xffu);
        hash[w * 4 + 3] = (uint8_t)(ctx->state[w] & 0xffu);
    }
}

void cloud_sha256_bytes(const void *data, size_t len, uint8_t out_hash[32]) {
    CloudSha256Ctx ctx;
    cloud_sha256_init(&ctx);
    cloud_sha256_update(&ctx, data, len);
    cloud_sha256_final(&ctx, out_hash);
}

void cloud_sha256_to_hex(const uint8_t hash[32], char out_hex[65]) {
    static const char hex[] = "0123456789abcdef";
    for (int i = 0; i < 32; ++i) {
        out_hex[i * 2] = hex[(hash[i] >> 4) & 0xf];
        out_hex[i * 2 + 1] = hex[hash[i] & 0xf];
    }
    out_hex[64] = '\0';
}

void cloud_sha256_hex(const void *data, size_t len, char out_hex[65]) {
    uint8_t h[32];
    cloud_sha256_bytes(data, len, h);
    cloud_sha256_to_hex(h, out_hex);
}

// ------------------------------------------------------------------ Base64
static const char k_b64_enc[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

char *cloud_base64_encode(const uint8_t *data, size_t len, size_t *out_len) {
    size_t cap = ((len + 2) / 3) * 4 + 1;
    char *out = (char *)malloc(cap);
    if (!out) return NULL;
    size_t i = 0, j = 0;
    while (i < len) {
        uint32_t a = i < len ? data[i++] : 0;
        uint32_t b = i < len ? data[i++] : 0;
        uint32_t c = i < len ? data[i++] : 0;
        uint32_t triple = (a << 16) | (b << 8) | c;
        size_t rem = (i > len) ? (i - len) : 0;
        // Calculate padding accurately based on original index
        out[j++] = k_b64_enc[(triple >> 18) & 0x3F];
        out[j++] = k_b64_enc[(triple >> 12) & 0x3F];
        out[j++] = k_b64_enc[(triple >> 6) & 0x3F];
        out[j++] = k_b64_enc[triple & 0x3F];
        (void)rem;
    }
    size_t mod = len % 3;
    if (mod == 1) { out[j - 1] = '='; out[j - 2] = '='; }
    else if (mod == 2) { out[j - 1] = '='; }
    out[j] = '\0';
    if (out_len) *out_len = j;
    return out;
}

static int b64_val(unsigned char c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

uint8_t *cloud_base64_decode(const char *b64, size_t b64_len, size_t *out_len) {
    if (!b64) return NULL;
    size_t max_out = (b64_len / 4 + 1) * 3 + 4;
    uint8_t *out = (uint8_t *)malloc(max_out);
    if (!out) return NULL;
    uint32_t acc = 0;
    int bits = 0;
    size_t j = 0;
    for (size_t i = 0; i < b64_len; ++i) {
        unsigned char c = (unsigned char)b64[i];
        if (c == '=' || c == '\r' || c == '\n' || c == ' ' || c == '\t') continue;
        int v = b64_val(c);
        if (v < 0) continue;
        acc = (acc << 6) | (uint32_t)v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out[j++] = (uint8_t)((acc >> bits) & 0xFFu);
        }
    }
    out[j] = '\0';
    if (out_len) *out_len = j;
    return out;
}

// ------------------------------------------------------------------ JSON helpers
static const char *skip_ws(const char *p) {
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    return p;
}

static const char *skip_json_string(const char *p) {
    if (*p != '"') return p;
    p++;
    while (*p) {
        if (*p == '\\' && p[1]) { p += 2; continue; }
        if (*p == '"') return p + 1;
        p++;
    }
    return p;
}

// Finds key at brace depth 1 (top-level object properties) and returns pointer to value start.
static const char *json_find_top_val(const char *json, const char *key) {
    if (!json || !key) return NULL;
    const char *p = skip_ws(json);
    if (*p != '{') return NULL;
    size_t klen = strlen(key);
    int depth = 0;
    while (*p) {
        if (*p == '"') {
            const char *s0 = p + 1;
            const char *s1 = skip_json_string(p);
            const char *after = skip_ws(s1);
            if (depth == 1 && *after == ':') {
                size_t raw_len = (size_t)((s1 > s0 ? s1 - 1 : s1) - s0);
                if (raw_len == klen && strncmp(s0, key, klen) == 0) {
                    return skip_ws(after + 1);
                }
            }
            p = s1;
            continue;
        }
        if (*p == '{' || *p == '[') depth++;
        else if (*p == '}' || *p == ']') {
            depth--;
            if (depth <= 0) break;
        }
        p++;
    }
    return NULL;
}

static bool unescape_json_str(const char *p, char *out, size_t cap, size_t *out_len) {
    if (*p != '"') return false;
    p++;
    size_t j = 0;
    while (*p && *p != '"') {
        unsigned char ch = (unsigned char)*p++;
        if (ch == '\\' && *p) {
            char esc = *p++;
            switch (esc) {
            case '"': ch = '"'; break;
            case '\\': ch = '\\'; break;
            case '/': ch = '/'; break;
            case 'b': ch = '\b'; break;
            case 'f': ch = '\f'; break;
            case 'n': ch = '\n'; break;
            case 'r': ch = '\r'; break;
            case 't': ch = '\t'; break;
            case 'u': {
                unsigned int cp = 0;
                if (isxdigit((unsigned char)p[0]) && isxdigit((unsigned char)p[1]) &&
                    isxdigit((unsigned char)p[2]) && isxdigit((unsigned char)p[3])) {
                    sscanf(p, "%4x", &cp);
                    p += 4;
                    ch = cp < 0x80 ? (unsigned char)cp : '?';
                } else {
                    ch = 'u';
                }
                break;
            }
            default: ch = (unsigned char)esc; break;
            }
        }
        if (out && j + 1 < cap) out[j] = (char)ch;
        j++;
    }
    if (out && cap > 0) out[j < cap ? j : cap - 1] = '\0';
    if (out_len) *out_len = j;
    return *p == '"';
}

bool cloud_json_get_str(const char *json, const char *key, char *out, size_t out_cap) {
    if (!out || out_cap == 0) return false;
    out[0] = '\0';
    const char *v = json_find_top_val(json, key);
    if (!v || *v != '"') return false;
    return unescape_json_str(v, out, out_cap, NULL);
}

bool cloud_json_get_str_alloc(const char *json, const char *key, char **out_str, size_t *out_len) {
    if (out_str) *out_str = NULL;
    if (out_len) *out_len = 0;
    const char *v = json_find_top_val(json, key);
    if (!v || *v != '"') return false;
    size_t len = 0;
    if (!unescape_json_str(v, NULL, 0, &len)) return false;
    char *buf = (char *)malloc(len + 1);
    if (!buf) return false;
    unescape_json_str(v, buf, len + 1, &len);
    *out_str = buf;
    if (out_len) *out_len = len;
    return true;
}

bool cloud_json_get_int64(const char *json, const char *key, int64_t *out_val) {
    const char *v = json_find_top_val(json, key);
    if (!v) return false;
    char *end = NULL;
    long long n = strtoll(v, &end, 10);
    if (end == v) return false;
    *out_val = (int64_t)n;
    return true;
}

bool cloud_json_get_bool(const char *json, const char *key, bool *out_val) {
    const char *v = json_find_top_val(json, key);
    if (!v) return false;
    if (strncmp(v, "true", 4) == 0) { *out_val = true; return true; }
    if (strncmp(v, "false", 5) == 0) { *out_val = false; return true; }
    return false;
}

bool cloud_json_get_subobject(const char *json, const char *key, char *out, size_t out_cap) {
    if (!out || out_cap == 0) return false;
    out[0] = '\0';
    const char *v = json_find_top_val(json, key);
    if (!v || *v != '{') return false;
    const char *p = v;
    int depth = 0;
    while (*p) {
        if (*p == '"') { p = skip_json_string(p); continue; }
        if (*p == '{') depth++;
        else if (*p == '}') {
            depth--;
            if (depth == 0) {
                size_t len = (size_t)(p - v) + 1;
                if (len >= out_cap) len = out_cap - 1;
                memcpy(out, v, len);
                out[len] = '\0';
                return true;
            }
        }
        p++;
    }
    return false;
}

size_t cloud_json_escape(const char *src, char *dst, size_t dst_cap) {
    size_t j = 0;
    for (const unsigned char *p = (const unsigned char *)src; p && *p; ++p) {
        char buf[8];
        const char *add = NULL;
        size_t alen = 1;
        switch (*p) {
        case '"': add = "\\\""; alen = 2; break;
        case '\\': add = "\\\\"; alen = 2; break;
        case '\b': add = "\\b"; alen = 2; break;
        case '\f': add = "\\f"; alen = 2; break;
        case '\n': add = "\\n"; alen = 2; break;
        case '\r': add = "\\r"; alen = 2; break;
        case '\t': add = "\\t"; alen = 2; break;
        default:
            if (*p < 0x20) {
                snprintf(buf, sizeof buf, "\\u%04x", *p);
                add = buf;
                alen = 6;
            } else {
                buf[0] = (char)*p;
                add = buf;
                alen = 1;
            }
            break;
        }
        if (dst && j + alen < dst_cap) memcpy(dst + j, add, alen);
        j += alen;
    }
    if (dst && dst_cap > 0) dst[j < dst_cap ? j : dst_cap - 1] = '\0';
    return j;
}

size_t cloud_url_encode(const char *src, char *dst, size_t dst_cap) {
    static const char hex[] = "0123456789ABCDEF";
    size_t j = 0;
    for (const unsigned char *p = (const unsigned char *)src; p && *p; ++p) {
        unsigned char c = *p;
        if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
            if (dst && j + 1 < dst_cap) dst[j] = (char)c;
            j++;
        } else {
            if (dst && j + 3 < dst_cap) {
                dst[j] = '%';
                dst[j + 1] = hex[(c >> 4) & 0xf];
                dst[j + 2] = hex[c & 0xf];
            }
            j += 3;
        }
    }
    if (dst && dst_cap > 0) dst[j < dst_cap ? j : dst_cap - 1] = '\0';
    return j;
}

// ------------------------------------------------------------------ Atomic File I/O
bool cloud_mkdirs(const char *path, mode_t mode) {
    char tmp[1024];
    snprintf(tmp, sizeof tmp, "%s", path);
    for (char *c = tmp + 1; *c; ++c) {
        if (*c == '/') {
            *c = '\0';
            mkdir(tmp, mode);
            *c = '/';
        }
    }
    return mkdir(tmp, mode) == 0 || errno == EEXIST;
}

bool cloud_write_file_atomic(const char *path, const void *data, size_t len, mode_t mode) {
    char tmp[1100];
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, mode);
    if (fd < 0) return false;
    const uint8_t *p = (const uint8_t *)data;
    size_t rem = len;
    while (rem > 0) {
        ssize_t w = write(fd, p, rem);
        if (w < 0) {
            if (errno == EINTR) continue;
            close(fd);
            unlink(tmp);
            return false;
        }
        p += w;
        rem -= (size_t)w;
    }
    fsync(fd);
    close(fd);
    chmod(tmp, mode);
    if (rename(tmp, path) != 0) {
        unlink(tmp);
        return false;
    }
    return true;
}

uint8_t *cloud_read_file(const char *path, size_t max_bytes, size_t *out_len) {
    if (out_len) *out_len = 0;
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return NULL; }
    long sz = ftell(f);
    if (sz < 0 || (size_t)sz > max_bytes) { fclose(f); return NULL; }
    fseek(f, 0, SEEK_SET);
    uint8_t *buf = (uint8_t *)malloc((size_t)sz + 1);
    if (!buf) { fclose(f); return NULL; }
    size_t rd = sz > 0 ? fread(buf, 1, (size_t)sz, f) : 0;
    fclose(f);
    if (rd != (size_t)sz) { free(buf); return NULL; }
    buf[rd] = '\0';
    if (out_len) *out_len = rd;
    return buf;
}
