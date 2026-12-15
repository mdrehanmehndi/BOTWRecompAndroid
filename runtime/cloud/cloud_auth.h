#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#ifndef CLOUD_DEFAULT_GITHUB_CLIENT_ID
#define CLOUD_DEFAULT_GITHUB_CLIENT_ID "Ov23li0J5hKHEVWbt9CR"
#endif

typedef enum {
    CLOUD_AUTH_SIGNED_OUT = 0,
    CLOUD_AUTH_OFFLINE,
    CLOUD_AUTH_REQUESTING_CODE,
    CLOUD_AUTH_AWAITING_USER,
    CLOUD_AUTH_VERIFYING,
    CLOUD_AUTH_SIGNED_IN,
    CLOUD_AUTH_ERROR
} CloudAuthState;

typedef struct {
    char github_client_id[128];
    char repo_name[128];
    bool sync_album_photos;
    bool auto_sync_enabled;
    int debounce_ms;
    char config_path[1024];
} CloudSyncConfig;

typedef struct {
    CloudAuthState state;
    char username[128];
    int64_t user_id;
    char avatar_url[512];
    char repo_owner[128];
    char repo_name[128];
    char device_id[64];
    char device_name[128];
    char auth_type[16];  // "oauth" or "pat"
    bool offline_mode;

    // Device flow status for UI
    char user_code[32];
    char verification_uri[256];
    int expires_in;
    int seconds_left;
    bool open_browser_pending;  // UI thread should copy user_code + open verification_uri once

    char error_msg[256];
    bool has_client_id;
} CloudAuthStatus;

void cloud_auth_init(void);
void cloud_auth_reload_config(void);
void cloud_auth_get_config(CloudSyncConfig *out_cfg);
void cloud_auth_get_status(CloudAuthStatus *out_status);

bool cloud_auth_is_signed_in(void);
bool cloud_auth_is_offline_mode(void);

// Start GitHub OAuth 2.0 Device Flow in background.
void cloud_auth_start_device_flow(void);
void cloud_auth_cancel_device_flow(void);
bool cloud_auth_consume_open_browser_request(char *out_user_code, size_t code_cap,
                                             char *out_uri, size_t uri_cap);

// Sign in directly with a Personal Access Token (validated live against GitHub).
void cloud_auth_sign_in_with_pat(const char *pat);

// Offline mode / sign out.
void cloud_auth_set_offline_mode(bool offline);
void cloud_auth_sign_out(void);

// Thread-safe token retrieval & automatic refresh for cloud_sync.
bool cloud_auth_ensure_valid_token(char *out_token, size_t cap,
                                   char *out_owner, size_t owner_cap,
                                   char *out_repo, size_t repo_cap,
                                   bool force_refresh);

// Internal helper for persistent paths in private app storage.
void cloud_auth_private_path(const char *filename, char *out, size_t cap);

#ifdef __cplusplus
}
#endif
