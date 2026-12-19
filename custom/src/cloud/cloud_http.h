#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    const char *name;
    const char *value;
} CloudHttpHeader;

typedef struct {
    int status_code;      // HTTP status (e.g. 200, 201, 401, 404, 409) or 0 on transport error
    uint8_t *body;        // heap-allocated, NUL-terminated at body[body_len]
    size_t body_len;
    char error[256];      // transport/JNI error description if status_code == 0
    char retry_after[32]; // Retry-After header value if present
} CloudHttpResponse;

bool cloud_http_request(const char *method,
                        const char *url,
                        const CloudHttpHeader *headers,
                        size_t num_headers,
                        const uint8_t *req_body,
                        size_t req_body_len,
                        int connect_timeout_ms,
                        int read_timeout_ms,
                        size_t max_resp_bytes,
                        CloudHttpResponse *out_resp);

void cloud_http_free(CloudHttpResponse *resp);

#ifdef __cplusplus
}
#endif
