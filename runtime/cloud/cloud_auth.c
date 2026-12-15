#include "cloud_auth.h"

#include <SDL3/SDL.h>
#include <ctype.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#ifdef __ANDROID__
#include <sys/system_properties.h>
#endif

#include "../config_hot.h"
#include "../paths.h"
#include "../rt.h"
#include "cloud_http.h"
#include "cloud_sync.h"
#include "cloud_util.h"

static pthread_mutex_t g_auth_lock = PTHREAD_MUTEX_INITIALIZER;
static bool g_auth_inited;
static uint64_t g_flow_gen;

static CloudSyncConfig g_cfg;
static CloudAuthState g_state = CLOUD_AUTH_SIGNED_OUT;

static char g_access_token[512];
static char g_refresh_token[512];
static int64_t g_expires_at;
static char g_username[128];
static int64_t g_user_id;
static char g_avatar_url[512];
static char g_repo_owner[128];
static char g_repo_name[128] = "botw-recomp-saves";
static char g_device_id[64];
static char g_device_name[128];
static char g_auth_type[16];
static bool g_offline_mode;

static char g_user_code[32];
static char g_verification_uri[256];
static int g_expires_in;
static int64_t g_flow_deadline;
static bool g_open_browser_pending;
static char g_error_msg[256];

static void trim_copy(char *dst, size_t cap, const char *src) {
    if (!dst || cap == 0) return;
    dst[0] = '\0';
    if (!src) return;
    while (*src && isspace((unsigned char)*src)) src++;
    size_t len = strlen(src);
    while (len > 0 && isspace((unsigned char)src[len - 1])) len--;
    if (len >= cap) len = cap - 1;
    memcpy(dst, src, len);
    dst[len] = '\0';
}

static const char *k_builtin_github_client_id = CLOUD_DEFAULT_GITHUB_CLIENT_ID;

static bool is_placeholder_client_id(const char *id) {
    return !id || !id[0] || strcmp(id, "YOUR_GITHUB_OAUTH_CLIENT_ID") == 0;
}

void cloud_auth_private_path(const char *filename, char *out, size_t cap) {
#ifdef __ANDROID__
    const char *internal = SDL_GetAndroidInternalStoragePath();
    if (internal && internal[0]) {
        snprintf(out, cap, "%s/%s", internal, filename);
        return;
    }
#endif
    snprintf(out, cap, "%s/%s", rt_data_root(), filename);
}

static void init_device_identity_locked(void) {
    if (!g_device_id[0]) {
        uint8_t rnd[8] = {0};
        int fd = open("/dev/urandom", O_RDONLY);
        if (fd >= 0) {
            ssize_t n = read(fd, rnd, sizeof rnd);
            (void)n;
            close(fd);
        } else {
            uint64_t t = (uint64_t)time(NULL) ^ (uint64_t)getpid();
            memcpy(rnd, &t, sizeof rnd);
        }
        snprintf(g_device_id, sizeof g_device_id,
                 "%02x%02x%02x%02x%02x%02x%02x%02x",
                 rnd[0], rnd[1], rnd[2], rnd[3], rnd[4], rnd[5], rnd[6], rnd[7]);
    }
    if (!g_device_name[0]) {
#ifdef __ANDROID__
        char brand[PROP_VALUE_MAX] = {0}, model[PROP_VALUE_MAX] = {0};
        __system_property_get("ro.product.manufacturer", brand);
        __system_property_get("ro.product.model", model);
        if (brand[0] && model[0]) {
            if (strncasecmp(model, brand, strlen(brand)) == 0)
                snprintf(g_device_name, sizeof g_device_name, "%s", model);
            else
                snprintf(g_device_name, sizeof g_device_name, "%s %s", brand, model);
        } else if (model[0]) {
            snprintf(g_device_name, sizeof g_device_name, "%s", model);
        } else {
            snprintf(g_device_name, sizeof g_device_name, "Android Device");
        }
#else
        snprintf(g_device_name, sizeof g_device_name, "Desktop");
#endif
    }
}

static void parse_config_file(const char *path, CloudSyncConfig *cfg) {
    size_t len = 0;
    uint8_t *raw = cloud_read_file(path, 256 * 1024, &len);
    if (!raw) return;
    const char *json = (const char *)raw;
    char cid[128] = {0}, rname[128] = {0};
    if (cloud_json_get_str(json, "github_client_id", cid, sizeof cid) && cid[0]) {
        if (!is_placeholder_client_id(cid) || is_placeholder_client_id(cfg->github_client_id)) {
            snprintf(cfg->github_client_id, sizeof cfg->github_client_id, "%s", cid);
            snprintf(cfg->config_path, sizeof cfg->config_path, "%s", path);
        }
    }
    if (cloud_json_get_str(json, "repo_name", rname, sizeof rname) && rname[0]) {
        snprintf(cfg->repo_name, sizeof cfg->repo_name, "%s", rname);
    }
    bool bval = false;
    if (cloud_json_get_bool(json, "sync_album_photos", &bval)) cfg->sync_album_photos = bval;
    if (cloud_json_get_bool(json, "auto_sync_enabled", &bval)) cfg->auto_sync_enabled = bval;
    int64_t ival = 0;
    if (cloud_json_get_int64(json, "debounce_ms", &ival) && ival >= 200 && ival <= 10000) {
        cfg->debounce_ms = (int)ival;
    }
    free(raw);
}

void cloud_auth_reload_config(void) {
    CloudSyncConfig cfg;
    memset(&cfg, 0, sizeof cfg);
    snprintf(cfg.github_client_id, sizeof cfg.github_client_id, "%s", k_builtin_github_client_id);
    snprintf(cfg.repo_name, sizeof cfg.repo_name, "botw-recomp-saves");
    cfg.sync_album_photos = true;
    cfg.auto_sync_enabled = true;
    cfg.debounce_ms = 1200;
    snprintf(cfg.config_path, sizeof cfg.config_path, "config/cloud_sync.json");

    char hot_cfg[1100];
    snprintf(hot_cfg, sizeof hot_cfg, "%s/config/cloud_sync.json", config_hotfix_dir());
    parse_config_file("config/cloud_sync.json", &cfg);
    parse_config_file(hot_cfg, &cfg);

    pthread_mutex_lock(&g_auth_lock);
    g_cfg = cfg;
    snprintf(g_repo_name, sizeof g_repo_name, "%s", cfg.repo_name);
    pthread_mutex_unlock(&g_auth_lock);
}

static bool save_auth_locked(void) {
    init_device_identity_locked();
    char path[1100];
    cloud_auth_private_path("cloud_auth.json", path, sizeof path);

    char e_at[1024], e_rt[1024], e_user[256], e_av[1024], e_ro[256], e_rn[256], e_did[128], e_dname[256], e_type[64];
    cloud_json_escape(g_access_token, e_at, sizeof e_at);
    cloud_json_escape(g_refresh_token, e_rt, sizeof e_rt);
    cloud_json_escape(g_username, e_user, sizeof e_user);
    cloud_json_escape(g_avatar_url, e_av, sizeof e_av);
    cloud_json_escape(g_repo_owner, e_ro, sizeof e_ro);
    cloud_json_escape(g_repo_name, e_rn, sizeof e_rn);
    cloud_json_escape(g_device_id, e_did, sizeof e_did);
    cloud_json_escape(g_device_name, e_dname, sizeof e_dname);
    cloud_json_escape(g_auth_type, e_type, sizeof e_type);

    char buf[4096];
    int n = snprintf(buf, sizeof buf,
                     "{\n"
                     "  \"access_token\": \"%s\",\n"
                     "  \"refresh_token\": \"%s\",\n"
                     "  \"expires_at\": %lld,\n"
                     "  \"username\": \"%s\",\n"
                     "  \"user_id\": %lld,\n"
                     "  \"avatar_url\": \"%s\",\n"
                     "  \"repo_owner\": \"%s\",\n"
                     "  \"repo_name\": \"%s\",\n"
                     "  \"device_id\": \"%s\",\n"
                     "  \"device_name\": \"%s\",\n"
                     "  \"auth_type\": \"%s\",\n"
                     "  \"offline_mode\": %s\n"
                     "}\n",
                     e_at, e_rt, (long long)g_expires_at, e_user, (long long)g_user_id,
                     e_av, e_ro, e_rn, e_did, e_dname, e_type,
                     g_offline_mode ? "true" : "false");
    if (n <= 0 || (size_t)n >= sizeof buf) return false;
    bool ok = cloud_write_file_atomic(path, buf, (size_t)n, 0600);
    if (!ok) LOG("[cloud-auth] failed to persist %s\n", path);
    return ok;
}

static void load_auth_locked(void) {
    char path[1100];
    cloud_auth_private_path("cloud_auth.json", path, sizeof path);
    size_t len = 0;
    uint8_t *raw = cloud_read_file(path, 64 * 1024, &len);
    if (raw) {
        chmod(path, 0600);
        const char *json = (const char *)raw;
        cloud_json_get_str(json, "access_token", g_access_token, sizeof g_access_token);
        cloud_json_get_str(json, "refresh_token", g_refresh_token, sizeof g_refresh_token);
        cloud_json_get_int64(json, "expires_at", &g_expires_at);
        cloud_json_get_str(json, "username", g_username, sizeof g_username);
        cloud_json_get_int64(json, "user_id", &g_user_id);
        cloud_json_get_str(json, "avatar_url", g_avatar_url, sizeof g_avatar_url);
        cloud_json_get_str(json, "repo_owner", g_repo_owner, sizeof g_repo_owner);
        char rname[128] = {0};
        if (cloud_json_get_str(json, "repo_name", rname, sizeof rname) && rname[0]) {
            snprintf(g_repo_name, sizeof g_repo_name, "%s", rname);
        }
        cloud_json_get_str(json, "device_id", g_device_id, sizeof g_device_id);
        cloud_json_get_str(json, "device_name", g_device_name, sizeof g_device_name);
        cloud_json_get_str(json, "auth_type", g_auth_type, sizeof g_auth_type);
        cloud_json_get_bool(json, "offline_mode", &g_offline_mode);
        free(raw);
    }
    init_device_identity_locked();

    if (g_access_token[0] && g_username[0] && !g_offline_mode) {
        g_state = CLOUD_AUTH_SIGNED_IN;
        if (!g_repo_owner[0]) snprintf(g_repo_owner, sizeof g_repo_owner, "%s", g_username);
        LOG("[cloud-auth] restored session for @%s (%s)\n", g_username, g_auth_type[0] ? g_auth_type : "oauth");
    } else if (g_offline_mode) {
        g_state = CLOUD_AUTH_OFFLINE;
        LOG("[cloud-auth] offline mode enabled\n");
    } else {
        g_state = CLOUD_AUTH_SIGNED_OUT;
        LOG("[cloud-auth] no active session; login screen ready\n");
    }
}

void cloud_auth_init(void) {
    cloud_auth_reload_config();
    pthread_mutex_lock(&g_auth_lock);
    if (!g_auth_inited) {
        g_auth_inited = true;
        load_auth_locked();
    }
    pthread_mutex_unlock(&g_auth_lock);
}

void cloud_auth_get_config(CloudSyncConfig *out_cfg) {
    if (!out_cfg) return;
    pthread_mutex_lock(&g_auth_lock);
    *out_cfg = g_cfg;
    pthread_mutex_unlock(&g_auth_lock);
}

void cloud_auth_get_status(CloudAuthStatus *out) {
    if (!out) return;
    memset(out, 0, sizeof *out);
    pthread_mutex_lock(&g_auth_lock);
    out->state = g_state;
    snprintf(out->username, sizeof out->username, "%s", g_username);
    out->user_id = g_user_id;
    snprintf(out->avatar_url, sizeof out->avatar_url, "%s", g_avatar_url);
    snprintf(out->repo_owner, sizeof out->repo_owner, "%s", g_repo_owner);
    snprintf(out->repo_name, sizeof out->repo_name, "%s", g_repo_name);
    snprintf(out->device_id, sizeof out->device_id, "%s", g_device_id);
    snprintf(out->device_name, sizeof out->device_name, "%s", g_device_name);
    snprintf(out->auth_type, sizeof out->auth_type, "%s", g_auth_type);
    out->offline_mode = g_offline_mode;
    snprintf(out->user_code, sizeof out->user_code, "%s", g_user_code);
    snprintf(out->verification_uri, sizeof out->verification_uri, "%s", g_verification_uri);
    out->expires_in = g_expires_in;
    if (g_flow_deadline > 0) {
        int64_t rem = g_flow_deadline - (int64_t)time(NULL);
        out->seconds_left = rem > 0 ? (int)rem : 0;
    }
    out->open_browser_pending = g_open_browser_pending;
    snprintf(out->error_msg, sizeof out->error_msg, "%s", g_error_msg);
    out->has_client_id = !is_placeholder_client_id(g_cfg.github_client_id);
    pthread_mutex_unlock(&g_auth_lock);
}

bool cloud_auth_is_signed_in(void) {
    pthread_mutex_lock(&g_auth_lock);
    bool ok = (g_state == CLOUD_AUTH_SIGNED_IN && g_access_token[0] != '\0' && !g_offline_mode);
    pthread_mutex_unlock(&g_auth_lock);
    return ok;
}

bool cloud_auth_is_offline_mode(void) {
    pthread_mutex_lock(&g_auth_lock);
    bool off = (g_state == CLOUD_AUTH_OFFLINE || g_offline_mode);
    pthread_mutex_unlock(&g_auth_lock);
    return off;
}

bool cloud_auth_consume_open_browser_request(char *out_user_code, size_t code_cap,
                                             char *out_uri, size_t uri_cap) {
    bool consumed = false;
    pthread_mutex_lock(&g_auth_lock);
    if (g_open_browser_pending && g_user_code[0] && g_verification_uri[0]) {
        g_open_browser_pending = false;
        if (out_user_code && code_cap > 0) snprintf(out_user_code, code_cap, "%s", g_user_code);
        if (out_uri && uri_cap > 0) snprintf(out_uri, uri_cap, "%s", g_verification_uri);
        consumed = true;
    }
    pthread_mutex_unlock(&g_auth_lock);
    return consumed;
}

static bool fetch_github_user(const char *token, char *out_login, size_t login_cap,
                              int64_t *out_id, char *out_avatar, size_t avatar_cap,
                              int *out_status, char *out_err, size_t err_cap) {
    char auth_hdr[600];
    snprintf(auth_hdr, sizeof auth_hdr, "Bearer %s", token);
    const CloudHttpHeader hdrs[] = {
        {"Authorization", auth_hdr},
        {"Accept", "application/vnd.github+json"},
        {"X-GitHub-Api-Version", "2022-11-28"},
        {"User-Agent", "BOTWRecompAndroid/1.0"}
    };
    CloudHttpResponse resp;
    if (!cloud_http_request("GET", "https://api.github.com/user", hdrs, 4, NULL, 0,
                            10000, 15000, 1024 * 1024, &resp)) {
        if (out_status) *out_status = 0;
        snprintf(out_err, err_cap, "Network error: %s", resp.error[0] ? resp.error : "request failed");
        cloud_http_free(&resp);
        return false;
    }
    if (out_status) *out_status = resp.status_code;
    if (resp.status_code != 200 || !resp.body) {
        char msg[160] = {0};
        if (resp.body) cloud_json_get_str((const char *)resp.body, "message", msg, sizeof msg);
        snprintf(out_err, err_cap, "GitHub auth failed (HTTP %d%s%s)",
                 resp.status_code, msg[0] ? ": " : "", msg);
        cloud_http_free(&resp);
        return false;
    }
    const char *json = (const char *)resp.body;
    bool got_login = cloud_json_get_str(json, "login", out_login, login_cap) && out_login[0] != '\0';
    if (out_id) cloud_json_get_int64(json, "id", out_id);
    if (out_avatar) cloud_json_get_str(json, "avatar_url", out_avatar, avatar_cap);
    cloud_http_free(&resp);
    if (!got_login) {
        snprintf(out_err, err_cap, "Invalid response from GitHub /user");
        return false;
    }
    return true;
}

static bool sleep_interruptible(uint64_t gen, int seconds) {
    int steps = seconds * 5;
    for (int i = 0; i < steps; ++i) {
        usleep(200000);
        pthread_mutex_lock(&g_auth_lock);
        bool cancelled = (g_flow_gen != gen);
        pthread_mutex_unlock(&g_auth_lock);
        if (cancelled) return false;
    }
    return true;
}

static void *device_flow_thread(void *arg) {
    uint64_t gen = (uint64_t)(uintptr_t)arg;

    char client_id[128], repo_name[128];
    pthread_mutex_lock(&g_auth_lock);
    snprintf(client_id, sizeof client_id, "%s", g_cfg.github_client_id);
    snprintf(repo_name, sizeof repo_name, "%s", g_cfg.repo_name);
    pthread_mutex_unlock(&g_auth_lock);

    char enc_cid[384], body[512];
    cloud_url_encode(client_id, enc_cid, sizeof enc_cid);
    int blen = snprintf(body, sizeof body, "client_id=%s&scope=repo%%20read%%3Auser", enc_cid);

    const CloudHttpHeader hdrs[] = {
        {"Accept", "application/json"},
        {"Content-Type", "application/x-www-form-urlencoded"},
        {"User-Agent", "BOTWRecompAndroid/1.0"}
    };
    LOG("[cloud-auth] requesting GitHub device code\n");
    CloudHttpResponse resp;
    if (!cloud_http_request("POST", "https://github.com/login/device/code", hdrs, 3,
                            (const uint8_t *)body, (size_t)blen, 10000, 15000, 256 * 1024, &resp)) {
        pthread_mutex_lock(&g_auth_lock);
        if (g_flow_gen == gen) {
            g_state = CLOUD_AUTH_ERROR;
            snprintf(g_error_msg, sizeof g_error_msg, "Network error: %s", resp.error);
        }
        pthread_mutex_unlock(&g_auth_lock);
        cloud_http_free(&resp);
        return NULL;
    }
    if (resp.status_code != 200 || !resp.body) {
        char err_desc[160] = {0};
        if (resp.body) {
            cloud_json_get_str((const char *)resp.body, "error_description", err_desc, sizeof err_desc);
            if (!err_desc[0]) cloud_json_get_str((const char *)resp.body, "error", err_desc, sizeof err_desc);
        }
        LOG("[cloud-auth] device code HTTP %d: %s\n", resp.status_code, err_desc);
        pthread_mutex_lock(&g_auth_lock);
        if (g_flow_gen == gen) {
            g_state = CLOUD_AUTH_ERROR;
            snprintf(g_error_msg, sizeof g_error_msg, "GitHub sign-in unavailable right now (HTTP %d).", resp.status_code);
        }
        pthread_mutex_unlock(&g_auth_lock);
        cloud_http_free(&resp);
        return NULL;
    }

    char device_code[256] = {0}, user_code[32] = {0}, ver_uri[256] = {0};
    int64_t expires_in = 900, interval = 5;
    const char *rjson = (const char *)resp.body;
    cloud_json_get_str(rjson, "device_code", device_code, sizeof device_code);
    cloud_json_get_str(rjson, "user_code", user_code, sizeof user_code);
    cloud_json_get_str(rjson, "verification_uri", ver_uri, sizeof ver_uri);
    cloud_json_get_int64(rjson, "expires_in", &expires_in);
    cloud_json_get_int64(rjson, "interval", &interval);
    cloud_http_free(&resp);

    if (!ver_uri[0]) snprintf(ver_uri, sizeof ver_uri, "https://github.com/login/device");
    if (interval < 5) interval = 5;
    if (expires_in < 60) expires_in = 900;

    if (!device_code[0] || !user_code[0]) {
        pthread_mutex_lock(&g_auth_lock);
        if (g_flow_gen == gen) {
            g_state = CLOUD_AUTH_ERROR;
            snprintf(g_error_msg, sizeof g_error_msg, "Invalid device flow response from GitHub.");
        }
        pthread_mutex_unlock(&g_auth_lock);
        return NULL;
    }

    int64_t deadline = (int64_t)time(NULL) + expires_in;
    pthread_mutex_lock(&g_auth_lock);
    if (g_flow_gen != gen) { pthread_mutex_unlock(&g_auth_lock); return NULL; }
    snprintf(g_user_code, sizeof g_user_code, "%s", user_code);
    snprintf(g_verification_uri, sizeof g_verification_uri, "%s", ver_uri);
    g_expires_in = (int)expires_in;
    g_flow_deadline = deadline;
    g_open_browser_pending = true;
    g_state = CLOUD_AUTH_AWAITING_USER;
    g_error_msg[0] = '\0';
    pthread_mutex_unlock(&g_auth_lock);

    LOG("[cloud-auth] device code issued (%s), polling every %llds\n", user_code, (long long)interval);

    char enc_dc[768], poll_body[1280];
    cloud_url_encode(device_code, enc_dc, sizeof enc_dc);
    int pblen = snprintf(poll_body, sizeof poll_body,
                         "client_id=%s&device_code=%s&grant_type=urn%%3Aietf%%3Aparams%%3Aoauth%%3Agrant-type%%3Adevice_code",
                         enc_cid, enc_dc);

    char access_tok[512] = {0}, refresh_tok[512] = {0};
    int64_t tok_expires_in = 0;

    while ((int64_t)time(NULL) < deadline) {
        if (!sleep_interruptible(gen, (int)interval)) return NULL;

        CloudHttpResponse presp;
        if (!cloud_http_request("POST", "https://github.com/login/oauth/access_token", hdrs, 3,
                                (const uint8_t *)poll_body, (size_t)pblen, 10000, 15000, 256 * 1024, &presp)) {
            cloud_http_free(&presp);
            continue;  // transient network blip; keep polling until deadline
        }

        if (presp.body) {
            const char *pjson = (const char *)presp.body;
            if (cloud_json_get_str(pjson, "access_token", access_tok, sizeof access_tok) && access_tok[0]) {
                cloud_json_get_str(pjson, "refresh_token", refresh_tok, sizeof refresh_tok);
                cloud_json_get_int64(pjson, "expires_in", &tok_expires_in);
                cloud_http_free(&presp);
                break;
            }
            char err_code[64] = {0};
            cloud_json_get_str(pjson, "error", err_code, sizeof err_code);
            if (strcmp(err_code, "authorization_pending") == 0) {
                cloud_http_free(&presp);
                continue;
            } else if (strcmp(err_code, "slow_down") == 0) {
                int64_t srv_int = 0;
                if (cloud_json_get_int64(pjson, "interval", &srv_int) && srv_int > interval)
                    interval = srv_int;
                else
                    interval += 5;
                cloud_http_free(&presp);
                continue;
            } else if (err_code[0]) {
                char desc[160] = {0};
                cloud_json_get_str(pjson, "error_description", desc, sizeof desc);
                LOG("[cloud-auth] device flow ended: %s\n", err_code);
                pthread_mutex_lock(&g_auth_lock);
                if (g_flow_gen == gen) {
                    g_state = CLOUD_AUTH_ERROR;
                    snprintf(g_error_msg, sizeof g_error_msg, "%s",
                             strcmp(err_code, "access_denied") == 0 ? "Authorization cancelled on GitHub." :
                             strcmp(err_code, "expired_token") == 0 ? "Device code expired. Please try again." :
                             (desc[0] ? desc : err_code));
                }
                pthread_mutex_unlock(&g_auth_lock);
                cloud_http_free(&presp);
                return NULL;
            }
        }
        cloud_http_free(&presp);
    }

    if (!access_tok[0]) {
        pthread_mutex_lock(&g_auth_lock);
        if (g_flow_gen == gen) {
            g_state = CLOUD_AUTH_ERROR;
            snprintf(g_error_msg, sizeof g_error_msg, "Timed out waiting for GitHub authorization.");
        }
        pthread_mutex_unlock(&g_auth_lock);
        return NULL;
    }

    pthread_mutex_lock(&g_auth_lock);
    if (g_flow_gen != gen) { pthread_mutex_unlock(&g_auth_lock); return NULL; }
    g_state = CLOUD_AUTH_VERIFYING;
    pthread_mutex_unlock(&g_auth_lock);

    char login[128] = {0}, avatar[512] = {0}, uerr[256] = {0};
    int64_t uid = 0;
    int ustatus = 0;
    if (!fetch_github_user(access_tok, login, sizeof login, &uid, avatar, sizeof avatar, &ustatus, uerr, sizeof uerr)) {
        pthread_mutex_lock(&g_auth_lock);
        if (g_flow_gen == gen) {
            g_state = CLOUD_AUTH_ERROR;
            snprintf(g_error_msg, sizeof g_error_msg, "%s", uerr);
        }
        pthread_mutex_unlock(&g_auth_lock);
        return NULL;
    }

    pthread_mutex_lock(&g_auth_lock);
    if (g_flow_gen != gen) { pthread_mutex_unlock(&g_auth_lock); return NULL; }
    snprintf(g_access_token, sizeof g_access_token, "%s", access_tok);
    snprintf(g_refresh_token, sizeof g_refresh_token, "%s", refresh_tok);
    g_expires_at = tok_expires_in > 0 ? (int64_t)time(NULL) + tok_expires_in : 0;
    snprintf(g_username, sizeof g_username, "%s", login);
    g_user_id = uid;
    snprintf(g_avatar_url, sizeof g_avatar_url, "%s", avatar);
    snprintf(g_repo_owner, sizeof g_repo_owner, "%s", login);
    snprintf(g_repo_name, sizeof g_repo_name, "%s", repo_name);
    snprintf(g_auth_type, sizeof g_auth_type, "oauth");
    g_offline_mode = false;
    g_user_code[0] = '\0';
    g_flow_deadline = 0;
    g_error_msg[0] = '\0';
    g_state = CLOUD_AUTH_SIGNED_IN;
    save_auth_locked();
    pthread_mutex_unlock(&g_auth_lock);

    LOG("[cloud-auth] signed in via GitHub OAuth as @%s\n", login);
    cloud_sync_on_signed_in();
    return NULL;
}

void cloud_auth_start_device_flow(void) {
    cloud_auth_reload_config();
    pthread_mutex_lock(&g_auth_lock);
    if (is_placeholder_client_id(g_cfg.github_client_id)) {
        g_state = CLOUD_AUTH_ERROR;
        snprintf(g_error_msg, sizeof g_error_msg, "Could not connect to GitHub. Please try again.");
        pthread_mutex_unlock(&g_auth_lock);
        LOG("[cloud-auth] device flow blocked: github_client_id not configured\n");
        return;
    }
    uint64_t gen = ++g_flow_gen;
    g_state = CLOUD_AUTH_REQUESTING_CODE;
    g_user_code[0] = '\0';
    g_verification_uri[0] = '\0';
    g_open_browser_pending = false;
    g_flow_deadline = 0;
    g_error_msg[0] = '\0';
    pthread_mutex_unlock(&g_auth_lock);

    pthread_t t;
    if (pthread_create(&t, NULL, device_flow_thread, (void *)(uintptr_t)gen) == 0) {
        pthread_detach(t);
    } else {
        pthread_mutex_lock(&g_auth_lock);
        if (g_flow_gen == gen) {
            g_state = CLOUD_AUTH_ERROR;
            snprintf(g_error_msg, sizeof g_error_msg, "Failed to start background auth thread.");
        }
        pthread_mutex_unlock(&g_auth_lock);
    }
}

void cloud_auth_cancel_device_flow(void) {
    pthread_mutex_lock(&g_auth_lock);
    g_flow_gen++;
    g_user_code[0] = '\0';
    g_verification_uri[0] = '\0';
    g_open_browser_pending = false;
    g_flow_deadline = 0;
    g_error_msg[0] = '\0';
    if (g_access_token[0] && g_username[0] && !g_offline_mode) g_state = CLOUD_AUTH_SIGNED_IN;
    else if (g_offline_mode) g_state = CLOUD_AUTH_OFFLINE;
    else g_state = CLOUD_AUTH_SIGNED_OUT;
    pthread_mutex_unlock(&g_auth_lock);
}

typedef struct {
    uint64_t gen;
    char pat[512];
} PatArgs;

static void *pat_verify_thread(void *arg) {
    PatArgs *pa = (PatArgs *)arg;
    uint64_t gen = pa->gen;
    char pat[512];
    snprintf(pat, sizeof pat, "%s", pa->pat);
    memset(pa->pat, 0, sizeof pa->pat);
    free(pa);

    char login[128] = {0}, avatar[512] = {0}, uerr[256] = {0};
    int64_t uid = 0;
    int ustatus = 0;
    if (!fetch_github_user(pat, login, sizeof login, &uid, avatar, sizeof avatar, &ustatus, uerr, sizeof uerr)) {
        pthread_mutex_lock(&g_auth_lock);
        if (g_flow_gen == gen) {
            g_state = CLOUD_AUTH_ERROR;
            snprintf(g_error_msg, sizeof g_error_msg, "%s", uerr);
        }
        pthread_mutex_unlock(&g_auth_lock);
        memset(pat, 0, sizeof pat);
        return NULL;
    }

    // Verify private repository read/write scope live against GitHub.
    char auth_hdr[600], repo_url[512], repo_name[128];
    pthread_mutex_lock(&g_auth_lock);
    snprintf(repo_name, sizeof repo_name, "%s", g_cfg.repo_name);
    pthread_mutex_unlock(&g_auth_lock);

    snprintf(auth_hdr, sizeof auth_hdr, "Bearer %s", pat);
    const CloudHttpHeader hdrs[] = {
        {"Authorization", auth_hdr},
        {"Accept", "application/vnd.github+json"},
        {"X-GitHub-Api-Version", "2022-11-28"},
        {"User-Agent", "BOTWRecompAndroid/1.0"}
    };

    snprintf(repo_url, sizeof repo_url, "https://api.github.com/repos/%s/%s", login, repo_name);
    CloudHttpResponse rresp;
    bool scope_ok = false;
    if (cloud_http_request("GET", repo_url, hdrs, 4, NULL, 0, 10000, 15000, 512 * 1024, &rresp)) {
        if (rresp.status_code == 200 && rresp.body) {
            char perms[256] = {0};
            bool push_ok = false;
            if (cloud_json_get_subobject((const char *)rresp.body, "permissions", perms, sizeof perms))
                cloud_json_get_bool(perms, "push", &push_ok);
            scope_ok = push_ok;
        } else if (rresp.status_code == 404) {
            // Repo not created yet: verify token can access private repos list (or create repo).
            CloudHttpResponse lresp;
            if (cloud_http_request("GET", "https://api.github.com/user/repos?per_page=1&visibility=private",
                                   hdrs, 4, NULL, 0, 10000, 15000, 256 * 1024, &lresp)) {
                scope_ok = (lresp.status_code == 200);
            }
            cloud_http_free(&lresp);
        }
    }
    cloud_http_free(&rresp);

    if (!scope_ok) {
        pthread_mutex_lock(&g_auth_lock);
        if (g_flow_gen == gen) {
            g_state = CLOUD_AUTH_ERROR;
            snprintf(g_error_msg, sizeof g_error_msg, "Token lacks private repository write permission ('repo' scope).");
        }
        pthread_mutex_unlock(&g_auth_lock);
        memset(pat, 0, sizeof pat);
        return NULL;
    }

    pthread_mutex_lock(&g_auth_lock);
    if (g_flow_gen != gen) {
        pthread_mutex_unlock(&g_auth_lock);
        memset(pat, 0, sizeof pat);
        return NULL;
    }
    snprintf(g_access_token, sizeof g_access_token, "%s", pat);
    g_refresh_token[0] = '\0';
    g_expires_at = 0;
    snprintf(g_username, sizeof g_username, "%s", login);
    g_user_id = uid;
    snprintf(g_avatar_url, sizeof g_avatar_url, "%s", avatar);
    snprintf(g_repo_owner, sizeof g_repo_owner, "%s", login);
    snprintf(g_repo_name, sizeof g_repo_name, "%s", repo_name);
    snprintf(g_auth_type, sizeof g_auth_type, "pat");
    g_offline_mode = false;
    g_error_msg[0] = '\0';
    g_state = CLOUD_AUTH_SIGNED_IN;
    save_auth_locked();
    pthread_mutex_unlock(&g_auth_lock);
    memset(pat, 0, sizeof pat);

    LOG("[cloud-auth] signed in via PAT as @%s\n", login);
    cloud_sync_on_signed_in();
    return NULL;
}

void cloud_auth_sign_in_with_pat(const char *pat) {
    cloud_auth_reload_config();
    char clean[512];
    trim_copy(clean, sizeof clean, pat);
    if (!clean[0]) {
        pthread_mutex_lock(&g_auth_lock);
        g_state = CLOUD_AUTH_ERROR;
        snprintf(g_error_msg, sizeof g_error_msg, "Paste a valid GitHub Personal Access Token.");
        pthread_mutex_unlock(&g_auth_lock);
        return;
    }

    PatArgs *pa = (PatArgs *)calloc(1, sizeof *pa);
    if (!pa) return;

    pthread_mutex_lock(&g_auth_lock);
    uint64_t gen = ++g_flow_gen;
    g_state = CLOUD_AUTH_VERIFYING;
    g_error_msg[0] = '\0';
    pthread_mutex_unlock(&g_auth_lock);

    pa->gen = gen;
    snprintf(pa->pat, sizeof pa->pat, "%s", clean);
    memset(clean, 0, sizeof clean);

    pthread_t t;
    if (pthread_create(&t, NULL, pat_verify_thread, pa) == 0) {
        pthread_detach(t);
    } else {
        memset(pa->pat, 0, sizeof pa->pat);
        free(pa);
        pthread_mutex_lock(&g_auth_lock);
        if (g_flow_gen == gen) {
            g_state = CLOUD_AUTH_ERROR;
            snprintf(g_error_msg, sizeof g_error_msg, "Failed to start PAT verification thread.");
        }
        pthread_mutex_unlock(&g_auth_lock);
    }
}

void cloud_auth_set_offline_mode(bool offline) {
    pthread_mutex_lock(&g_auth_lock);
    g_flow_gen++;
    g_offline_mode = offline;
    g_user_code[0] = '\0';
    g_open_browser_pending = false;
    g_error_msg[0] = '\0';
    if (offline) {
        g_state = CLOUD_AUTH_OFFLINE;
    } else if (g_access_token[0] && g_username[0]) {
        g_state = CLOUD_AUTH_SIGNED_IN;
    } else {
        g_state = CLOUD_AUTH_SIGNED_OUT;
    }
    save_auth_locked();
    pthread_mutex_unlock(&g_auth_lock);
    LOG("[cloud-auth] offline_mode=%s\n", offline ? "true" : "false");
}

void cloud_auth_sign_out(void) {
    pthread_mutex_lock(&g_auth_lock);
    g_flow_gen++;
    memset(g_access_token, 0, sizeof g_access_token);
    memset(g_refresh_token, 0, sizeof g_refresh_token);
    g_expires_at = 0;
    g_username[0] = '\0';
    g_user_id = 0;
    g_avatar_url[0] = '\0';
    g_repo_owner[0] = '\0';
    g_auth_type[0] = '\0';
    g_offline_mode = false;
    g_user_code[0] = '\0';
    g_verification_uri[0] = '\0';
    g_open_browser_pending = false;
    g_error_msg[0] = '\0';
    g_state = CLOUD_AUTH_SIGNED_OUT;
    save_auth_locked();
    pthread_mutex_unlock(&g_auth_lock);
    cloud_sync_on_signed_out();
    LOG("[cloud-auth] signed out\n");
}

bool cloud_auth_ensure_valid_token(char *out_token, size_t cap,
                                   char *out_owner, size_t owner_cap,
                                   char *out_repo, size_t repo_cap,
                                   bool force_refresh) {
    if (!out_token || cap == 0) return false;
    out_token[0] = '\0';

    char rt[512] = {0}, cid[128] = {0};
    bool need_refresh = false;

    pthread_mutex_lock(&g_auth_lock);
    if (g_offline_mode || !g_access_token[0] || !g_username[0]) {
        pthread_mutex_unlock(&g_auth_lock);
        return false;
    }
    int64_t now = (int64_t)time(NULL);
    if (g_refresh_token[0] && (force_refresh || (g_expires_at > 0 && now >= g_expires_at - 60))) {
        need_refresh = true;
        snprintf(rt, sizeof rt, "%s", g_refresh_token);
        snprintf(cid, sizeof cid, "%s", g_cfg.github_client_id);
    } else if (!force_refresh) {
        snprintf(out_token, cap, "%s", g_access_token);
        if (out_owner && owner_cap > 0) snprintf(out_owner, owner_cap, "%s", g_repo_owner[0] ? g_repo_owner : g_username);
        if (out_repo && repo_cap > 0) snprintf(out_repo, repo_cap, "%s", g_repo_name[0] ? g_repo_name : g_cfg.repo_name);
        pthread_mutex_unlock(&g_auth_lock);
        return true;
    }
    pthread_mutex_unlock(&g_auth_lock);

    if (!need_refresh || is_placeholder_client_id(cid)) return false;

    char enc_cid[384], enc_rt[1024], body[1600];
    cloud_url_encode(cid, enc_cid, sizeof enc_cid);
    cloud_url_encode(rt, enc_rt, sizeof enc_rt);
    int blen = snprintf(body, sizeof body,
                        "client_id=%s&grant_type=refresh_token&refresh_token=%s",
                        enc_cid, enc_rt);
    const CloudHttpHeader hdrs[] = {
        {"Accept", "application/json"},
        {"Content-Type", "application/x-www-form-urlencoded"},
        {"User-Agent", "BOTWRecompAndroid/1.0"}
    };
    LOG("[cloud-auth] refreshing OAuth access token\n");
    CloudHttpResponse resp;
    if (!cloud_http_request("POST", "https://github.com/login/oauth/access_token", hdrs, 3,
                            (const uint8_t *)body, (size_t)blen, 10000, 15000, 256 * 1024, &resp)) {
        cloud_http_free(&resp);
        return false;
    }

    char new_at[512] = {0}, new_rt[512] = {0}, err[64] = {0};
    int64_t new_exp = 0;
    if (resp.status_code == 200 && resp.body) {
        const char *json = (const char *)resp.body;
        cloud_json_get_str(json, "access_token", new_at, sizeof new_at);
        cloud_json_get_str(json, "refresh_token", new_rt, sizeof new_rt);
        cloud_json_get_int64(json, "expires_in", &new_exp);
        cloud_json_get_str(json, "error", err, sizeof err);
    }
    cloud_http_free(&resp);

    if (!new_at[0]) {
        LOG("[cloud-auth] token refresh failed (%s)\n", err[0] ? err : "no token");
        return false;
    }

    pthread_mutex_lock(&g_auth_lock);
    snprintf(g_access_token, sizeof g_access_token, "%s", new_at);
    if (new_rt[0]) snprintf(g_refresh_token, sizeof g_refresh_token, "%s", new_rt);
    g_expires_at = new_exp > 0 ? (int64_t)time(NULL) + new_exp : 0;
    save_auth_locked();
    snprintf(out_token, cap, "%s", g_access_token);
    if (out_owner && owner_cap > 0) snprintf(out_owner, owner_cap, "%s", g_repo_owner[0] ? g_repo_owner : g_username);
    if (out_repo && repo_cap > 0) snprintf(out_repo, repo_cap, "%s", g_repo_name[0] ? g_repo_name : g_cfg.repo_name);
    pthread_mutex_unlock(&g_auth_lock);
    return true;
}
