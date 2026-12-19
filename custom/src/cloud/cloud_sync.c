#include "cloud_sync.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <zlib.h>

#include "paths.h"
#include "platform.h"
#include "hle.h"
#include "rt.h"
#include "cloud_auth.h"
#include "cloud_http.h"
#include "cloud_util.h"

// Provided by runtime/services/fs.c
extern const char *g_save_dir;
bool fs_save_pending(void);
bool fs_save_lock(void);
void fs_save_unlock(void);

#define ZPAK_MAGIC "ZPAK"
#define ZPAK_VERSION 1u
#define ZPAK_MAX_ARCHIVE (64u << 20)

typedef struct {
    char rel[256];
    uint8_t *data;
    size_t size;
    uint64_t mtime_sec;
    uint8_t sha256[32];
} MemSaveFile;

typedef struct {
    MemSaveFile *files;
    int count;
    int cap;
    uint64_t total_bytes;
    uint64_t newest_mtime;
    char tree_hash[65];
} SaveSnapshot;

static pthread_mutex_t g_sync_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_sync_cond;
static bool g_cond_ready;
static bool g_worker_started;

static CloudSyncState g_sync_state = CLOUD_SYNC_IDLE;
static bool g_sync_dirty;
static bool g_pending_upload;
static bool g_pending_launch_check;
static bool g_pending_manual_sync;
static int g_pending_conflict_choice;  // 0 = none, 1 = use cloud, 2 = keep local

static uint64_t g_last_write_ns;  // (__atomic_*)
static bool g_need_persist_dirty;
static uint64_t g_last_sync_ok_ns;
static uint64_t g_last_attempt_ns;
static uint64_t g_next_retry_ns;
static int g_retry_step;

static char g_last_uploaded_hash[65];
static char g_last_synced_utc[64];
static char g_status_text[160] = "Idle";
static char g_error_text[256];
static CloudConflictInfo g_conflict;

// Cached cloud manifest info during conflict
static char g_cloud_tree_hash[65];
static char g_cloud_archive_sha[65];
static char g_cloud_updated_at[64];
static char g_cloud_device[128];

static void format_utc_time(time_t t, char *out, size_t cap) {
    if (t <= 0) {
        snprintf(out, cap, "Unknown");
        return;
    }
    struct tm tm;
    gmtime_r(&t, &tm);
    strftime(out, cap, "%Y-%m-%dT%H:%M:%SZ", &tm);
}

static void format_local_display_time(time_t t, char *out, size_t cap) {
    if (t <= 0) {
        snprintf(out, cap, "Unknown");
        return;
    }
    struct tm tm;
    localtime_r(&t, &tm);
    strftime(out, cap, "%Y-%m-%d %H:%M:%S", &tm);
}

static void save_root_path(char *out, size_t cap) {
    const char *base = (g_save_dir && g_save_dir[0]) ? g_save_dir : "save";
    if (base[0] == '/') snprintf(out, cap, "%s/save_0", base);
    else snprintf(out, cap, "%s/%s/save_0", rt_data_root(), base);
}

static void save_backup_path(char *out, size_t cap) {
    const char *base = (g_save_dir && g_save_dir[0]) ? g_save_dir : "save";
    if (base[0] == '/') snprintf(out, cap, "%s/save_0_pre_sync_bak", base);
    else snprintf(out, cap, "%s/%s/save_0_pre_sync_bak", rt_data_root(), base);
}

static void state_file_path(char *out, size_t cap) {
    char name[64];
    snprintf(name, sizeof name, "cloud_state_v%d.json", rt_game_version());
    cloud_auth_private_path(name, out, cap);
}

static void load_sync_state_locked(void) {
    char p[1100];
    state_file_path(p, sizeof p);
    size_t len = 0;
    uint8_t *raw = cloud_read_file(p, 32 * 1024, &len);
    if (!raw) return;
    const char *json = (const char *)raw;
    cloud_json_get_str(json, "last_uploaded_hash", g_last_uploaded_hash, sizeof g_last_uploaded_hash);
    cloud_json_get_str(json, "last_synced_utc", g_last_synced_utc, sizeof g_last_synced_utc);
    cloud_json_get_bool(json, "sync_dirty", &g_sync_dirty);
    free(raw);
    if (g_sync_dirty) g_pending_upload = true;
}

static void save_sync_state_locked(void) {
    char p[1100];
    state_file_path(p, sizeof p);
    char e_hash[160], e_utc[128];
    cloud_json_escape(g_last_uploaded_hash, e_hash, sizeof e_hash);
    cloud_json_escape(g_last_synced_utc, e_utc, sizeof e_utc);
    char buf[512];
    int n = snprintf(buf, sizeof buf,
                     "{\n"
                     "  \"last_uploaded_hash\": \"%s\",\n"
                     "  \"last_synced_utc\": \"%s\",\n"
                     "  \"sync_dirty\": %s\n"
                     "}\n",
                     e_hash, e_utc, g_sync_dirty ? "true" : "false");
    if (n > 0 && (size_t)n < sizeof buf) {
        cloud_write_file_atomic(p, buf, (size_t)n, 0600);
    }
}

static void snapshot_free(SaveSnapshot *s) {
    if (!s) return;
    for (int i = 0; i < s->count; ++i) free(s->files[i].data);
    free(s->files);
    memset(s, 0, sizeof *s);
}

static int cmp_mem_file(const void *a, const void *b) {
    const MemSaveFile *fa = (const MemSaveFile *)a;
    const MemSaveFile *fb = (const MemSaveFile *)b;
    return strcmp(fa->rel, fb->rel);
}

static bool walk_save_dir(const char *root, const char *rel_prefix, bool sync_album, SaveSnapshot *out) {
    char dir_path[1100];
    if (rel_prefix[0]) snprintf(dir_path, sizeof dir_path, "%s/%s", root, rel_prefix);
    else snprintf(dir_path, sizeof dir_path, "%s", root);

    DIR *d = opendir(dir_path);
    if (!d) return false;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (e->d_name[0] == '.') continue;
        size_t nlen = strlen(e->d_name);
        if (nlen > 4 && strcmp(e->d_name + nlen - 4, ".tmp") == 0) continue;
        if (strstr(e->d_name, ".before-import") != NULL) continue;
        if ((nlen > 8 && strcmp(e->d_name + nlen - 8, ".journal") == 0) ||
            (nlen > 13 && strcmp(e->d_name + nlen - 13, ".journal.done") == 0)) continue;

        char rel[256], full[1100];
        if (rel_prefix[0]) snprintf(rel, sizeof rel, "%s/%s", rel_prefix, e->d_name);
        else snprintf(rel, sizeof rel, "%s", e->d_name);
        snprintf(full, sizeof full, "%s/%s", root, rel);

        struct stat sb;
        if (stat(full, &sb) != 0) continue;
        if (S_ISDIR(sb.st_mode)) {
            if (!sync_album && strcmp(rel, "album") == 0) continue;
            walk_save_dir(root, rel, sync_album, out);
            continue;
        }
        if (!S_ISREG(sb.st_mode)) continue;
        if ((uint64_t)sb.st_size > 16u * 1024u * 1024u) continue;

        size_t flen = 0;
        uint8_t *fdata = cloud_read_file(full, 16u * 1024u * 1024u, &flen);
        if (!fdata) continue;

        if (out->count == out->cap) {
            int ncap = out->cap ? out->cap * 2 : 32;
            MemSaveFile *nf = (MemSaveFile *)realloc(out->files, (size_t)ncap * sizeof(MemSaveFile));
            if (!nf) { free(fdata); continue; }
            out->files = nf;
            out->cap = ncap;
        }
        MemSaveFile *mf = &out->files[out->count++];
        memset(mf, 0, sizeof *mf);
        snprintf(mf->rel, sizeof mf->rel, "%s", rel);
        mf->data = fdata;
        mf->size = flen;
        mf->mtime_sec = (uint64_t)(sb.st_mtime > 0 ? sb.st_mtime : 0);
        cloud_sha256_bytes(fdata, flen, mf->sha256);

        out->total_bytes += flen;
        if (mf->mtime_sec > out->newest_mtime) out->newest_mtime = mf->mtime_sec;
    }
    closedir(d);
    return true;
}

static bool capture_local_snapshot(SaveSnapshot *out) {
    memset(out, 0, sizeof *out);
    CloudSyncConfig cfg;
    cloud_auth_get_config(&cfg);

    char root[1100];
    save_root_path(root, sizeof root);

    // Wait briefly if the game is mid-save before Commit so we never tear a save file.
    for (int tries = 0; tries < 20; ++tries) {
        if (fs_save_lock()) {
            walk_save_dir(root, "", cfg.sync_album_photos, out);
            fs_save_unlock();
            break;
        }
        usleep(100000);
    }

    if (out->count > 1) qsort(out->files, (size_t)out->count, sizeof(MemSaveFile), cmp_mem_file);

    CloudSha256Ctx tctx;
    cloud_sha256_init(&tctx);
    for (int i = 0; i < out->count; ++i) {
        cloud_sha256_update(&tctx, out->files[i].rel, strlen(out->files[i].rel) + 1);
        uint64_t sz = (uint64_t)out->files[i].size;
        cloud_sha256_update(&tctx, &sz, sizeof sz);
        cloud_sha256_update(&tctx, out->files[i].sha256, 32);
    }
    uint8_t th[32];
    cloud_sha256_final(&tctx, th);
    cloud_sha256_to_hex(th, out->tree_hash);
    return true;
}

// ------------------------------------------------------------------ ZPAK Pack / Unpack
static void write_u16_le(uint8_t *p, uint16_t v) { p[0] = (uint8_t)(v & 0xff); p[1] = (uint8_t)(v >> 8); }
static void write_u32_le(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xff); p[1] = (uint8_t)((v >> 8) & 0xff);
    p[2] = (uint8_t)((v >> 16) & 0xff); p[3] = (uint8_t)((v >> 24) & 0xff);
}
static void write_u64_le(uint8_t *p, uint64_t v) {
    for (int i = 0; i < 8; ++i) p[i] = (uint8_t)((v >> (i * 8)) & 0xff);
}
static uint16_t read_u16_le(const uint8_t *p) { return (uint16_t)p[0] | ((uint16_t)p[1] << 8); }
static uint32_t read_u32_le(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static uint64_t read_u64_le(const uint8_t *p) {
    uint64_t v = 0;
    for (int i = 0; i < 8; ++i) v |= ((uint64_t)p[i] << (i * 8));
    return v;
}

typedef struct { uint8_t *buf; size_t len; size_t cap; } DynBuf;

static bool dyn_append(DynBuf *db, const void *src, size_t n) {
    if (db->len + n > db->cap) {
        size_t ncap = db->cap ? db->cap * 2 : 65536;
        while (ncap < db->len + n) ncap *= 2;
        uint8_t *nb = (uint8_t *)realloc(db->buf, ncap);
        if (!nb) return false;
        db->buf = nb;
        db->cap = ncap;
    }
    memcpy(db->buf + db->len, src, n);
    db->len += n;
    return true;
}

static bool pack_zpak(const SaveSnapshot *snap, uint8_t **out_buf, size_t *out_len) {
    DynBuf db = {0};
    uint8_t hdr[16];
    memcpy(hdr, ZPAK_MAGIC, 4);
    write_u32_le(hdr + 4, ZPAK_VERSION);
    write_u32_le(hdr + 8, (uint32_t)snap->count);
    write_u32_le(hdr + 12, 0);
    if (!dyn_append(&db, hdr, sizeof hdr)) { free(db.buf); return false; }

    for (int i = 0; i < snap->count; ++i) {
        const MemSaveFile *mf = &snap->files[i];
        uint16_t plen = (uint16_t)strlen(mf->rel);
        uLongf cbound = compressBound((uLong)mf->size);
        uint8_t *cbuf = (uint8_t *)malloc((size_t)cbound + 1);
        if (!cbuf) { free(db.buf); return false; }
        uLongf csize = cbound;
        int zrc = compress2(cbuf, &csize, mf->data, (uLong)mf->size, 5);
        if (zrc != Z_OK) { free(cbuf); free(db.buf); return false; }

        uint8_t fh[2 + 24 + 32];
        write_u16_le(fh, plen);
        write_u64_le(fh + 2, (uint64_t)mf->size);
        write_u64_le(fh + 10, (uint64_t)csize);
        write_u64_le(fh + 18, mf->mtime_sec);
        memcpy(fh + 26, mf->sha256, 32);

        if (!dyn_append(&db, fh, 2) ||
            !dyn_append(&db, mf->rel, plen) ||
            !dyn_append(&db, fh + 2, 24 + 32) ||
            !dyn_append(&db, cbuf, (size_t)csize)) {
            free(cbuf);
            free(db.buf);
            return false;
        }
        free(cbuf);
    }

    *out_buf = db.buf;
    *out_len = db.len;
    return true;
}

static bool unpack_zpak_to_dir(const uint8_t *zbuf, size_t zlen, const char *dst_dir, char *out_tree_hash, size_t th_cap) {
    if (!zbuf || zlen < 16 || memcmp(zbuf, ZPAK_MAGIC, 4) != 0) return false;
    uint32_t ver = read_u32_le(zbuf + 4);
    uint32_t count = read_u32_le(zbuf + 8);
    if (ver != ZPAK_VERSION || count > 4096) return false;

    cloud_mkdirs(dst_dir, 0755);
    size_t off = 16;

    CloudSha256Ctx tctx;
    cloud_sha256_init(&tctx);

    for (uint32_t i = 0; i < count; ++i) {
        if (off + 2 > zlen) return false;
        uint16_t plen = read_u16_le(zbuf + off);
        off += 2;
        if (plen == 0 || plen >= 256 || off + plen + 56 > zlen) return false;
        char rel[256];
        memcpy(rel, zbuf + off, plen);
        rel[plen] = '\0';
        off += plen;

        if (rel[0] == '/' || strstr(rel, "..") != NULL) return false;

        uint64_t raw_size = read_u64_le(zbuf + off);
        uint64_t comp_size = read_u64_le(zbuf + off + 8);
        uint64_t mtime_sec = read_u64_le(zbuf + off + 16);
        (void)mtime_sec;
        const uint8_t *expected_sha = zbuf + off + 24;
        off += 56;

        if (raw_size > (32u << 20) || comp_size > zlen - off) return false;
        uint8_t *raw = (uint8_t *)malloc((size_t)(raw_size ? raw_size : 1));
        if (!raw) return false;
        uLongf dest_len = (uLongf)raw_size;
        int zrc = uncompress(raw, &dest_len, zbuf + off, (uLong)comp_size);
        off += (size_t)comp_size;
        if (zrc != Z_OK || dest_len != raw_size) { free(raw); return false; }

        uint8_t actual_sha[32];
        cloud_sha256_bytes(raw, (size_t)raw_size, actual_sha);
        if (memcmp(actual_sha, expected_sha, 32) != 0) {
            LOG("[cloud-sync] SHA-256 mismatch on %s\n", rel);
            free(raw);
            return false;
        }

        char full[1100], parent[1100];
        snprintf(full, sizeof full, "%s/%s", dst_dir, rel);
        snprintf(parent, sizeof parent, "%s", full);
        char *slash = strrchr(parent, '/');
        if (slash) {
            *slash = '\0';
            cloud_mkdirs(parent, 0755);
        }

        if (!cloud_write_file_atomic(full, raw, (size_t)raw_size, 0644)) {
            free(raw);
            return false;
        }
        free(raw);

        cloud_sha256_update(&tctx, rel, strlen(rel) + 1);
        cloud_sha256_update(&tctx, &raw_size, sizeof raw_size);
        cloud_sha256_update(&tctx, actual_sha, 32);
    }

    if (out_tree_hash && th_cap >= 65) {
        uint8_t th[32];
        cloud_sha256_final(&tctx, th);
        cloud_sha256_to_hex(th, out_tree_hash);
    }
    return true;
}

static void rm_rf_dir(const char *path) {
    struct stat st;
    if (lstat(path, &st) != 0) return;
    if (S_ISDIR(st.st_mode)) {
        DIR *d = opendir(path);
        if (d) {
            struct dirent *e;
            while ((e = readdir(d))) {
                if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
                char c[1100];
                snprintf(c, sizeof c, "%s/%s", path, e->d_name);
                rm_rf_dir(c);
            }
            closedir(d);
        }
        rmdir(path);
    } else {
        unlink(path);
    }
}

static void copy_dir_recursive(const char *src, const char *dst) {
    DIR *d = opendir(src);
    if (!d) return;
    cloud_mkdirs(dst, 0755);
    struct dirent *e;
    while ((e = readdir(d))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        char a[1100], b[1100];
        snprintf(a, sizeof a, "%s/%s", src, e->d_name);
        snprintf(b, sizeof b, "%s/%s", dst, e->d_name);
        struct stat sb;
        if (stat(a, &sb) != 0) continue;
        if (S_ISDIR(sb.st_mode)) { copy_dir_recursive(a, b); continue; }
        size_t flen = 0;
        uint8_t *buf = cloud_read_file(a, 32u << 20, &flen);
        if (buf) {
            cloud_write_file_atomic(b, buf, flen, 0644);
            free(buf);
        }
    }
    closedir(d);
}

static void backup_local_save_dir(void) {
    char src[1100], bak[1100], bak_tmp[1100];
    save_root_path(src, sizeof src);
    save_backup_path(bak, sizeof bak);
    struct stat sb;
    if (stat(src, &sb) != 0 || !S_ISDIR(sb.st_mode)) return;
    snprintf(bak_tmp, sizeof bak_tmp, "%s.tmp", bak);
    rm_rf_dir(bak_tmp);
    copy_dir_recursive(src, bak_tmp);
    rm_rf_dir(bak);
    rename(bak_tmp, bak);
    LOG("[cloud-sync] backed up local save to %s\n", bak);
}

// ------------------------------------------------------------------ GitHub API Helpers
static bool github_api_call(const char *method, const char *url, const char *accept,
                            const uint8_t *body, size_t body_len,
                            size_t max_resp, CloudHttpResponse *out_resp) {
    char token[512], owner[128], repo[128];
    if (!cloud_auth_ensure_valid_token(token, sizeof token, owner, sizeof owner, repo, sizeof repo, false)) {
        memset(out_resp, 0, sizeof *out_resp);
        snprintf(out_resp->error, sizeof out_resp->error, "Not signed in");
        return false;
    }

    for (int attempt = 0; attempt < 2; ++attempt) {
        char auth_hdr[600];
        snprintf(auth_hdr, sizeof auth_hdr, "Bearer %s", token);
        const CloudHttpHeader hdrs[] = {
            {"Authorization", auth_hdr},
            {"Accept", accept ? accept : "application/vnd.github+json"},
            {"Content-Type", "application/json"},
            {"X-GitHub-Api-Version", "2022-11-28"},
            {"User-Agent", "BOTWRecompAndroid/1.0"}
        };
        if (!cloud_http_request(method, url, hdrs, body ? 5 : 4, body, body_len, 10000, 30000, max_resp, out_resp)) {
            memset(token, 0, sizeof token);
            return false;
        }
        if (out_resp->status_code == 401 && attempt == 0) {
            cloud_http_free(out_resp);
            if (cloud_auth_ensure_valid_token(token, sizeof token, owner, sizeof owner, repo, sizeof repo, true)) {
                continue;
            }
        }
        break;
    }
    memset(token, 0, sizeof token);
    return true;
}

static bool ensure_private_repo(const char *owner, const char *repo, char *err_out, size_t err_cap) {
    char url[512];
    snprintf(url, sizeof url, "https://api.github.com/repos/%s/%s", owner, repo);
    CloudHttpResponse resp;
    if (!github_api_call("GET", url, NULL, NULL, 0, 512 * 1024, &resp)) {
        snprintf(err_out, err_cap, "%s", resp.error[0] ? resp.error : "Network error checking repository");
        cloud_http_free(&resp);
        return false;
    }

    if (resp.status_code == 200 && resp.body) {
        bool is_priv = false;
        cloud_json_get_bool((const char *)resp.body, "private", &is_priv);
        cloud_http_free(&resp);
        if (!is_priv) {
            snprintf(err_out, err_cap, "Refused: %s/%s is PUBLIC! Make it private on GitHub.", owner, repo);
            LOG("[cloud-sync] ERROR: %s\n", err_out);
            return false;
        }
        return true;
    }

    int st = resp.status_code;
    cloud_http_free(&resp);
    if (st != 404) {
        snprintf(err_out, err_cap, "GitHub repo check failed (HTTP %d)", st);
        return false;
    }

    // Create private repository automatically
    LOG("[cloud-sync] provisioning private repo %s/%s\n", owner, repo);
    char e_repo[256], cbody[512];
    cloud_json_escape(repo, e_repo, sizeof e_repo);
    int cblen = snprintf(cbody, sizeof cbody,
                         "{\"name\":\"%s\",\"private\":true,\"auto_init\":true,"
                         "\"description\":\"BOTWRecompAndroid Cloud Saves\"}",
                         e_repo);
    CloudHttpResponse cresp;
    if (!github_api_call("POST", "https://api.github.com/user/repos", NULL,
                         (const uint8_t *)cbody, (size_t)cblen, 512 * 1024, &cresp)) {
        snprintf(err_out, err_cap, "%s", cresp.error[0] ? cresp.error : "Failed to create private repo");
        cloud_http_free(&cresp);
        return false;
    }
    bool created_priv = false;
    if ((cresp.status_code == 201 || cresp.status_code == 200) && cresp.body) {
        cloud_json_get_bool((const char *)cresp.body, "private", &created_priv);
    }
    int cst = cresp.status_code;
    cloud_http_free(&cresp);
    if (cst != 201 && cst != 200) {
        snprintf(err_out, err_cap, "Could not create private repo (HTTP %d)", cst);
        return false;
    }
    if (!created_priv) {
        snprintf(err_out, err_cap, "Repository was not created as private; aborting upload.");
        return false;
    }
    LOG("[cloud-sync] created private repo %s/%s\n", owner, repo);
    return true;
}

static bool get_remote_file_sha(const char *owner, const char *repo, const char *path,
                                char *out_sha, size_t sha_cap, int *out_status) {
    out_sha[0] = '\0';
    char url[512];
    snprintf(url, sizeof url, "https://api.github.com/repos/%s/%s/contents/%s", owner, repo, path);
    CloudHttpResponse resp;
    if (!github_api_call("GET", url, NULL, NULL, 0, 2 * 1024 * 1024, &resp)) {
        if (out_status) *out_status = 0;
        cloud_http_free(&resp);
        return false;
    }
    if (out_status) *out_status = resp.status_code;
    if (resp.status_code == 200 && resp.body) {
        cloud_json_get_str((const char *)resp.body, "sha", out_sha, sha_cap);
    }
    cloud_http_free(&resp);
    return resp.status_code == 200;
}

static bool put_remote_file(const char *owner, const char *repo, const char *path,
                            const uint8_t *data, size_t len, const char *commit_msg,
                            char *err_out, size_t err_cap) {
    size_t b64_len = 0;
    char *b64 = cloud_base64_encode(data, len, &b64_len);
    if (!b64) {
        snprintf(err_out, err_cap, "Out of memory encoding upload");
        return false;
    }

    char url[512], e_msg[256];
    snprintf(url, sizeof url, "https://api.github.com/repos/%s/%s/contents/%s", owner, repo, path);
    cloud_json_escape(commit_msg, e_msg, sizeof e_msg);

    for (int attempt = 0; attempt < 2; ++attempt) {
        char sha[80] = {0};
        int gstatus = 0;
        get_remote_file_sha(owner, repo, path, sha, sizeof sha, &gstatus);

        size_t jcap = b64_len + 512;
        char *jbuf = (char *)malloc(jcap);
        if (!jbuf) {
            free(b64);
            snprintf(err_out, err_cap, "Out of memory building upload JSON");
            return false;
        }
        int jlen;
        if (sha[0]) {
            jlen = snprintf(jbuf, jcap, "{\"message\":\"%s\",\"content\":\"%s\",\"sha\":\"%s\"}",
                            e_msg, b64, sha);
        } else {
            jlen = snprintf(jbuf, jcap, "{\"message\":\"%s\",\"content\":\"%s\"}",
                            e_msg, b64);
        }

        CloudHttpResponse presp;
        bool req_ok = github_api_call("PUT", url, NULL, (const uint8_t *)jbuf, (size_t)jlen, 512 * 1024, &presp);
        free(jbuf);
        if (!req_ok) {
            snprintf(err_out, err_cap, "%s", presp.error[0] ? presp.error : "Upload failed");
            cloud_http_free(&presp);
            free(b64);
            return false;
        }
        int code = presp.status_code;
        cloud_http_free(&presp);
        if (code == 200 || code == 201) {
            free(b64);
            return true;
        }
        if (code == 409 && attempt == 0) {
            LOG("[cloud-sync] HTTP 409 SHA conflict on %s; refreshing SHA and retrying\n", path);
            continue;
        }
        snprintf(err_out, err_cap, "GitHub upload failed on %s (HTTP %d)", path, code);
        free(b64);
        return false;
    }

    free(b64);
    return false;
}

static bool fetch_remote_manifest(const char *owner, const char *repo,
                                  bool *out_exists,
                                  char *out_tree_hash, size_t th_cap,
                                  char *out_arch_sha, size_t as_cap,
                                  char *out_updated_at, size_t ua_cap,
                                  char *out_device, size_t dev_cap,
                                  int *out_files, uint64_t *out_bytes,
                                  char *err_out, size_t err_cap) {
    *out_exists = false;
    char url[512];
    snprintf(url, sizeof url, "https://api.github.com/repos/%s/%s/contents/manifest.json", owner, repo);
    CloudHttpResponse resp;
    if (!github_api_call("GET", url, "application/vnd.github.raw+json", NULL, 0, 512 * 1024, &resp)) {
        snprintf(err_out, err_cap, "%s", resp.error[0] ? resp.error : "Network error");
        cloud_http_free(&resp);
        return false;
    }
    if (resp.status_code == 404) {
        cloud_http_free(&resp);
        return true;
    }
    if (resp.status_code != 200 || !resp.body) {
        snprintf(err_out, err_cap, "Failed to read manifest.json (HTTP %d)", resp.status_code);
        cloud_http_free(&resp);
        return false;
    }
    const char *json = (const char *)resp.body;
    int64_t fc = 0, sz = 0;
    cloud_json_get_str(json, "tree_hash", out_tree_hash, th_cap);
    cloud_json_get_str(json, "archive_sha256", out_arch_sha, as_cap);
    cloud_json_get_str(json, "updated_at", out_updated_at, ua_cap);
    cloud_json_get_str(json, "device_name", out_device, dev_cap);
    cloud_json_get_int64(json, "file_count", &fc);
    cloud_json_get_int64(json, "archive_size", &sz);
    *out_files = (int)fc;
    *out_bytes = (uint64_t)(sz > 0 ? sz : 0);
    *out_exists = (out_tree_hash[0] != '\0');
    cloud_http_free(&resp);
    return true;
}

static bool upload_snapshot(const SaveSnapshot *snap, bool force, char *err_out, size_t err_cap) {
    if (snap->count == 0) {
        pthread_mutex_lock(&g_sync_lock);
        g_sync_dirty = false;
        g_sync_state = CLOUD_SYNC_UP_TO_DATE;
        snprintf(g_status_text, sizeof g_status_text, "Synced just now");
        save_sync_state_locked();
        pthread_mutex_unlock(&g_sync_lock);
        return true;
    }

    pthread_mutex_lock(&g_sync_lock);
    bool unchanged = (!force && g_last_uploaded_hash[0] && strcmp(g_last_uploaded_hash, snap->tree_hash) == 0);
    pthread_mutex_unlock(&g_sync_lock);
    if (unchanged) {
        LOG("[cloud-sync] save tree unchanged (%s); skipping upload\n", snap->tree_hash);
        pthread_mutex_lock(&g_sync_lock);
        g_sync_dirty = false;
        g_sync_state = CLOUD_SYNC_UP_TO_DATE;
        snprintf(g_status_text, sizeof g_status_text, "Synced just now");
        save_sync_state_locked();
        pthread_mutex_unlock(&g_sync_lock);
        return true;
    }

    char token[512], owner[128], repo[128];
    if (!cloud_auth_ensure_valid_token(token, sizeof token, owner, sizeof owner, repo, sizeof repo, false)) {
        snprintf(err_out, err_cap, "Not signed in");
        return false;
    }
    memset(token, 0, sizeof token);

    if (!ensure_private_repo(owner, repo, err_out, err_cap)) return false;

    uint8_t *zbuf = NULL;
    size_t zlen = 0;
    if (!pack_zpak(snap, &zbuf, &zlen)) {
        snprintf(err_out, err_cap, "Failed to compress save_0 archive");
        return false;
    }

    char arch_sha[65];
    cloud_sha256_hex(zbuf, zlen, arch_sha);

    CloudAuthStatus ast;
    cloud_auth_get_status(&ast);
    char utc[64];
    time_t now_t = time(NULL);
    format_utc_time(now_t, utc, sizeof utc);

    char msg[160];
    snprintf(msg, sizeof msg, "Sync save_0 (%s, %d files)", ast.device_name[0] ? ast.device_name : "Android", snap->count);

    LOG("[cloud-sync] uploading save_0.zpak (%zu bytes, %d files, tree %.12s)\n", zlen, snap->count, snap->tree_hash);
    if (!put_remote_file(owner, repo, "save_0.zpak", zbuf, zlen, msg, err_out, err_cap)) {
        free(zbuf);
        return false;
    }
    free(zbuf);

    char e_did[128], e_dname[256];
    cloud_json_escape(ast.device_id, e_did, sizeof e_did);
    cloud_json_escape(ast.device_name, e_dname, sizeof e_dname);
    char manifest[1024];
    int mlen = snprintf(manifest, sizeof manifest,
                        "{\n"
                        "  \"format\": 1,\n"
                        "  \"archive\": \"save_0.zpak\",\n"
                        "  \"tree_hash\": \"%s\",\n"
                        "  \"archive_sha256\": \"%s\",\n"
                        "  \"archive_size\": %zu,\n"
                        "  \"file_count\": %d,\n"
                        "  \"updated_at\": \"%s\",\n"
                        "  \"updated_epoch\": %lld,\n"
                        "  \"device_id\": \"%s\",\n"
                        "  \"device_name\": \"%s\",\n"
                        "  \"game_version\": %d\n"
                        "}\n",
                        snap->tree_hash, arch_sha, zlen, snap->count, utc, (long long)now_t,
                        e_did, e_dname, rt_game_version());
    if (!put_remote_file(owner, repo, "manifest.json", (const uint8_t *)manifest, (size_t)mlen, msg, err_out, err_cap)) {
        return false;
    }

    pthread_mutex_lock(&g_sync_lock);
    snprintf(g_last_uploaded_hash, sizeof g_last_uploaded_hash, "%s", snap->tree_hash);
    snprintf(g_last_synced_utc, sizeof g_last_synced_utc, "%s", utc);
    g_sync_dirty = false;
    g_last_sync_ok_ns = plat_now_ns();
    g_retry_step = 0;
    g_next_retry_ns = 0;
    g_error_text[0] = '\0';
    g_sync_state = CLOUD_SYNC_UP_TO_DATE;
    snprintf(g_status_text, sizeof g_status_text, "Synced just now");
    save_sync_state_locked();
    pthread_mutex_unlock(&g_sync_lock);

    LOG("[cloud-sync] upload complete (tree %.12s)\n", snap->tree_hash);
    return true;
}

static bool download_and_install_cloud_save(const char *owner, const char *repo,
                                            const char *expected_arch_sha, const char *expected_tree_hash,
                                            const char *cloud_utc, char *err_out, size_t err_cap) {
    pthread_mutex_lock(&g_sync_lock);
    g_sync_state = CLOUD_SYNC_DOWNLOADING;
    snprintf(g_status_text, sizeof g_status_text, "Restoring cloud save...");
    pthread_mutex_unlock(&g_sync_lock);

    char url[512];
    snprintf(url, sizeof url, "https://api.github.com/repos/%s/%s/contents/save_0.zpak", owner, repo);
    CloudHttpResponse resp;
    if (!github_api_call("GET", url, "application/vnd.github.raw+json", NULL, 0, ZPAK_MAX_ARCHIVE, &resp)) {
        snprintf(err_out, err_cap, "%s", resp.error[0] ? resp.error : "Download failed");
        cloud_http_free(&resp);
        return false;
    }
    if (resp.status_code != 200 || !resp.body || resp.body_len < 16) {
        snprintf(err_out, err_cap, "Failed to download save_0.zpak (HTTP %d)", resp.status_code);
        cloud_http_free(&resp);
        return false;
    }

    char actual_arch_sha[65];
    cloud_sha256_hex(resp.body, resp.body_len, actual_arch_sha);
    if (expected_arch_sha[0] && strcmp(actual_arch_sha, expected_arch_sha) != 0) {
        snprintf(err_out, err_cap, "Cloud archive SHA-256 verification failed");
        cloud_http_free(&resp);
        return false;
    }

    char save_dir[1100], stage_dir[1100], old_dir[1100];
    save_root_path(save_dir, sizeof save_dir);
    snprintf(stage_dir, sizeof stage_dir, "%s.sync_tmp", save_dir);
    snprintf(old_dir, sizeof old_dir, "%s.old_tmp", save_dir);
    rm_rf_dir(stage_dir);

    char unpacked_tree[65] = {0};
    bool ok = unpack_zpak_to_dir(resp.body, resp.body_len, stage_dir, unpacked_tree, sizeof unpacked_tree);
    cloud_http_free(&resp);
    if (!ok) {
        rm_rf_dir(stage_dir);
        snprintf(err_out, err_cap, "Failed to verify or extract save_0.zpak");
        return false;
    }

    // Back up local save before touching save_0
    backup_local_save_dir();

    // Ensure parent save/ directory exists
    char parent[1100];
    snprintf(parent, sizeof parent, "%s", save_dir);
    char *sl = strrchr(parent, '/');
    if (sl) { *sl = '\0'; cloud_mkdirs(parent, 0755); }

    rm_rf_dir(old_dir);
    struct stat sb;
    bool had_old = (stat(save_dir, &sb) == 0);
    if (had_old && rename(save_dir, old_dir) != 0) {
        rm_rf_dir(stage_dir);
        snprintf(err_out, err_cap, "Failed to replace local save_0 directory");
        return false;
    }
    if (rename(stage_dir, save_dir) != 0) {
        if (had_old) rename(old_dir, save_dir);
        rm_rf_dir(stage_dir);
        snprintf(err_out, err_cap, "Failed to activate downloaded save_0");
        return false;
    }
    if (had_old) rm_rf_dir(old_dir);

    pthread_mutex_lock(&g_sync_lock);
    snprintf(g_last_uploaded_hash, sizeof g_last_uploaded_hash, "%s",
             expected_tree_hash[0] ? expected_tree_hash : unpacked_tree);
    snprintf(g_last_synced_utc, sizeof g_last_synced_utc, "%s", cloud_utc);
    g_sync_dirty = false;
    g_pending_upload = false;
    g_last_sync_ok_ns = plat_now_ns();
    g_retry_step = 0;
    g_next_retry_ns = 0;
    g_error_text[0] = '\0';
    g_sync_state = CLOUD_SYNC_UP_TO_DATE;
    snprintf(g_status_text, sizeof g_status_text, "Synced just now");
    save_sync_state_locked();
    pthread_mutex_unlock(&g_sync_lock);

    LOG("[cloud-sync] cloud save installed cleanly (tree %.12s)\n", g_last_uploaded_hash);
    return true;
}

static void record_failure_locked(const char *err) {
    static const int k_backoff_s[3] = {15, 60, 180};
    int idx = g_retry_step < 3 ? g_retry_step : 2;
    int wait_s = k_backoff_s[idx];
    if (g_retry_step < 2) g_retry_step++;
    uint64_t now = plat_now_ns();
    g_last_attempt_ns = now;
    g_next_retry_ns = now + (uint64_t)wait_s * 1000000000ull;
    g_sync_state = g_sync_dirty ? CLOUD_SYNC_OFFLINE_QUEUED : CLOUD_SYNC_ERROR;
    snprintf(g_error_text, sizeof g_error_text, "%s", err && err[0] ? err : "Offline — will sync automatically");
    snprintf(g_status_text, sizeof g_status_text, g_sync_dirty ? "Offline — will sync automatically" : "Offline — will retry automatically");
    LOG("[cloud-sync] failure (%s); retry in %ds\n", g_error_text, wait_s);
}

static void run_launch_or_manual_check(void) {
    char token[512], owner[128], repo[128];
    if (!cloud_auth_ensure_valid_token(token, sizeof token, owner, sizeof owner, repo, sizeof repo, false)) return;
    memset(token, 0, sizeof token);

    pthread_mutex_lock(&g_sync_lock);
    g_sync_state = CLOUD_SYNC_CHECKING;
    snprintf(g_status_text, sizeof g_status_text, "Syncing saves...");
    g_error_text[0] = '\0';
    pthread_mutex_unlock(&g_sync_lock);

    char err[256] = {0};
    if (!ensure_private_repo(owner, repo, err, sizeof err)) {
        pthread_mutex_lock(&g_sync_lock);
        record_failure_locked(err);
        pthread_mutex_unlock(&g_sync_lock);
        return;
    }

    bool cloud_exists = false;
    char c_tree[65] = {0}, c_arch_sha[65] = {0}, c_utc[64] = {0}, c_dev[128] = {0};
    int c_files = 0;
    uint64_t c_bytes = 0;
    if (!fetch_remote_manifest(owner, repo, &cloud_exists, c_tree, sizeof c_tree,
                               c_arch_sha, sizeof c_arch_sha, c_utc, sizeof c_utc,
                               c_dev, sizeof c_dev, &c_files, &c_bytes, err, sizeof err)) {
        pthread_mutex_lock(&g_sync_lock);
        record_failure_locked(err);
        pthread_mutex_unlock(&g_sync_lock);
        return;
    }

    SaveSnapshot local;
    capture_local_snapshot(&local);

    if (!cloud_exists) {
        LOG("[cloud-sync] cloud repo empty; %s\n", local.count > 0 ? "uploading local save_0" : "no local save yet");
        if (!upload_snapshot(&local, true, err, sizeof err)) {
            pthread_mutex_lock(&g_sync_lock);
            record_failure_locked(err);
            pthread_mutex_unlock(&g_sync_lock);
        }
        snapshot_free(&local);
        return;
    }

    pthread_mutex_lock(&g_sync_lock);
    char last_hash[65];
    snprintf(last_hash, sizeof last_hash, "%s", g_last_uploaded_hash);
    bool dirty = g_sync_dirty;
    pthread_mutex_unlock(&g_sync_lock);

    if (local.count == 0) {
        LOG("[cloud-sync] local save_0 empty; downloading cloud save\n");
        if (!download_and_install_cloud_save(owner, repo, c_arch_sha, c_tree, c_utc, err, sizeof err)) {
            pthread_mutex_lock(&g_sync_lock);
            record_failure_locked(err);
            pthread_mutex_unlock(&g_sync_lock);
        }
    } else if (strcmp(local.tree_hash, c_tree) == 0) {
        LOG("[cloud-sync] local and cloud match (%.12s)\n", c_tree);
        pthread_mutex_lock(&g_sync_lock);
        snprintf(g_last_uploaded_hash, sizeof g_last_uploaded_hash, "%s", c_tree);
        snprintf(g_last_synced_utc, sizeof g_last_synced_utc, "%s", c_utc);
        g_sync_dirty = false;
        g_pending_upload = false;
        g_last_sync_ok_ns = plat_now_ns();
        g_sync_state = CLOUD_SYNC_UP_TO_DATE;
        snprintf(g_status_text, sizeof g_status_text, "Synced just now");
        save_sync_state_locked();
        pthread_mutex_unlock(&g_sync_lock);
    } else if (!dirty && last_hash[0] && strcmp(local.tree_hash, last_hash) == 0) {
        LOG("[cloud-sync] cloud newer & local clean; updating local save\n");
        if (!download_and_install_cloud_save(owner, repo, c_arch_sha, c_tree, c_utc, err, sizeof err)) {
            pthread_mutex_lock(&g_sync_lock);
            record_failure_locked(err);
            pthread_mutex_unlock(&g_sync_lock);
        }
    } else if (last_hash[0] && strcmp(c_tree, last_hash) == 0) {
        LOG("[cloud-sync] local newer & cloud unchanged; uploading local save\n");
        pthread_mutex_lock(&g_sync_lock);
        g_sync_state = CLOUD_SYNC_UPLOADING;
        snprintf(g_status_text, sizeof g_status_text, "Syncing saves...");
        pthread_mutex_unlock(&g_sync_lock);
        if (!upload_snapshot(&local, true, err, sizeof err)) {
            pthread_mutex_lock(&g_sync_lock);
            record_failure_locked(err);
            pthread_mutex_unlock(&g_sync_lock);
        }
    } else {
        // True conflict: both sides differ independently
        LOG("[cloud-sync] conflict detected: local=%.12s cloud=%.12s last=%.12s\n",
            local.tree_hash, c_tree, last_hash[0] ? last_hash : "none");
        CloudAuthStatus ast;
        cloud_auth_get_status(&ast);

        pthread_mutex_lock(&g_sync_lock);
        snprintf(g_cloud_tree_hash, sizeof g_cloud_tree_hash, "%s", c_tree);
        snprintf(g_cloud_archive_sha, sizeof g_cloud_archive_sha, "%s", c_arch_sha);
        snprintf(g_cloud_updated_at, sizeof g_cloud_updated_at, "%s", c_utc);
        snprintf(g_cloud_device, sizeof g_cloud_device, "%s", c_dev);

        format_local_display_time((time_t)local.newest_mtime, g_conflict.local_timestamp, sizeof g_conflict.local_timestamp);
        snprintf(g_conflict.local_device, sizeof g_conflict.local_device, "%s",
                 ast.device_name[0] ? ast.device_name : "This Device");
        g_conflict.local_file_count = local.count;
        g_conflict.local_bytes = local.total_bytes;

        snprintf(g_conflict.cloud_timestamp, sizeof g_conflict.cloud_timestamp, "%s", c_utc[0] ? c_utc : "Unknown");
        snprintf(g_conflict.cloud_device, sizeof g_conflict.cloud_device, "%s", c_dev[0] ? c_dev : "Remote Device");
        g_conflict.cloud_file_count = c_files;
        g_conflict.cloud_bytes = c_bytes;

        g_sync_state = CLOUD_SYNC_CONFLICT;
        snprintf(g_status_text, sizeof g_status_text, "Save conflict");
        pthread_mutex_unlock(&g_sync_lock);
    }

    snapshot_free(&local);
}

static void *sync_worker_thread(void *arg) {
    (void)arg;
    for (;;) {
        bool do_launch = false, do_upload = false;
        int conflict_choice = 0;

        pthread_mutex_lock(&g_sync_lock);
        for (;;) {
            if (!cloud_auth_is_signed_in()) {
                pthread_cond_wait(&g_sync_cond, &g_sync_lock);
                continue;
            }
            if (g_pending_conflict_choice != 0) {
                conflict_choice = g_pending_conflict_choice;
                g_pending_conflict_choice = 0;
                break;
            }
            if (g_pending_launch_check || g_pending_manual_sync) {
                do_launch = true;
                g_pending_launch_check = false;
                g_pending_manual_sync = false;
                break;
            }
            if (g_sync_state == CLOUD_SYNC_CONFLICT) {
                pthread_cond_wait(&g_sync_cond, &g_sync_lock);
                continue;
            }

            uint64_t now = plat_now_ns();
            if (g_need_persist_dirty) {
                g_need_persist_dirty = false;
                save_sync_state_locked();
            }
            if (g_pending_upload || g_sync_dirty) {
                CloudSyncConfig cfg;
                cloud_auth_get_config(&cfg);
                if (!cfg.auto_sync_enabled && !g_pending_manual_sync) {
                    pthread_cond_wait(&g_sync_cond, &g_sync_lock);
                    continue;
                }
                uint64_t deb_ns = (uint64_t)(cfg.debounce_ms > 0 ? cfg.debounce_ms : 1200) * 1000000ull;
                uint64_t last_w = __atomic_load_n(&g_last_write_ns, __ATOMIC_RELAXED);
                uint64_t ready_at = last_w + deb_ns;
                if (g_next_retry_ns > ready_at) ready_at = g_next_retry_ns;

                if (now >= ready_at && !fs_save_pending()) {
                    do_upload = true;
                    g_pending_upload = false;
                    break;
                }

                uint64_t wake_ns = (now < ready_at) ? ready_at : (now + 250000000ull);
                uint64_t diff_ns = wake_ns - now;
                struct timespec ts;
                clock_gettime(CLOCK_MONOTONIC, &ts);
                ts.tv_sec += (time_t)(diff_ns / 1000000000ull);
                ts.tv_nsec += (long)(diff_ns % 1000000000ull);
                if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
                pthread_cond_timedwait(&g_sync_cond, &g_sync_lock, &ts);
                continue;
            }
            pthread_cond_wait(&g_sync_cond, &g_sync_lock);
        }
        pthread_mutex_unlock(&g_sync_lock);

        if (conflict_choice == 1) {
            char token[512], owner[128], repo[128], err[256] = {0};
            if (cloud_auth_ensure_valid_token(token, sizeof token, owner, sizeof owner, repo, sizeof repo, false)) {
                memset(token, 0, sizeof token);
                char arch_sha[65], tree_h[65], utc[64];
                pthread_mutex_lock(&g_sync_lock);
                snprintf(arch_sha, sizeof arch_sha, "%s", g_cloud_archive_sha);
                snprintf(tree_h, sizeof tree_h, "%s", g_cloud_tree_hash);
                snprintf(utc, sizeof utc, "%s", g_cloud_updated_at);
                pthread_mutex_unlock(&g_sync_lock);
                if (!download_and_install_cloud_save(owner, repo, arch_sha, tree_h, utc, err, sizeof err)) {
                    pthread_mutex_lock(&g_sync_lock);
                    record_failure_locked(err);
                    pthread_mutex_unlock(&g_sync_lock);
                }
            }
        } else if (conflict_choice == 2) {
            backup_local_save_dir();
            SaveSnapshot local;
            capture_local_snapshot(&local);
            pthread_mutex_lock(&g_sync_lock);
            g_sync_state = CLOUD_SYNC_UPLOADING;
            snprintf(g_status_text, sizeof g_status_text, "Syncing saves...");
            pthread_mutex_unlock(&g_sync_lock);
            char err[256] = {0};
            if (!upload_snapshot(&local, true, err, sizeof err)) {
                pthread_mutex_lock(&g_sync_lock);
                record_failure_locked(err);
                pthread_mutex_unlock(&g_sync_lock);
            }
            snapshot_free(&local);
        } else if (do_launch) {
            run_launch_or_manual_check();
        } else if (do_upload) {
            pthread_mutex_lock(&g_sync_lock);
            g_sync_state = CLOUD_SYNC_UPLOADING;
            snprintf(g_status_text, sizeof g_status_text, "Syncing saves...");
            pthread_mutex_unlock(&g_sync_lock);

            SaveSnapshot local;
            capture_local_snapshot(&local);
            char err[256] = {0};
            if (!upload_snapshot(&local, false, err, sizeof err)) {
                pthread_mutex_lock(&g_sync_lock);
                record_failure_locked(err);
                save_sync_state_locked();
                pthread_mutex_unlock(&g_sync_lock);
            }
            snapshot_free(&local);
        }
    }
    return NULL;
}

void cloud_sync_init(void) {
    pthread_mutex_lock(&g_sync_lock);
    if (!g_cond_ready) {
        pthread_condattr_t attr;
        pthread_condattr_init(&attr);
        pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
        pthread_cond_init(&g_sync_cond, &attr);
        pthread_condattr_destroy(&attr);
        g_cond_ready = true;
    }
    load_sync_state_locked();
    if (!g_worker_started) {
        g_worker_started = true;
        pthread_t th;
        if (pthread_create(&th, NULL, sync_worker_thread, NULL) == 0) pthread_detach(th);
    }
    pthread_mutex_unlock(&g_sync_lock);

    if (cloud_auth_is_signed_in()) {
        cloud_sync_trigger_launch_check();
    }
}

void cloud_sync_on_signed_in(void) {
    pthread_mutex_lock(&g_sync_lock);
    g_retry_step = 0;
    g_next_retry_ns = 0;
    g_pending_launch_check = true;
    if (g_cond_ready) pthread_cond_signal(&g_sync_cond);
    pthread_mutex_unlock(&g_sync_lock);
}

void cloud_sync_on_signed_out(void) {
    pthread_mutex_lock(&g_sync_lock);
    g_sync_state = CLOUD_SYNC_IDLE;
    g_pending_upload = false;
    g_pending_launch_check = false;
    g_pending_manual_sync = false;
    g_pending_conflict_choice = 0;
    g_sync_dirty = false;
    g_error_text[0] = '\0';
    snprintf(g_status_text, sizeof g_status_text, "Signed out");
    pthread_mutex_unlock(&g_sync_lock);
}

void cloud_sync_note_write(void) {
    uint64_t now = plat_now_ns();
    __atomic_store_n(&g_last_write_ns, now, __ATOMIC_RELAXED);
}

void cloud_sync_notify_save_activity(bool is_commit) {
    if (!cloud_auth_is_signed_in()) return;
    uint64_t now = plat_now_ns();
    __atomic_store_n(&g_last_write_ns, now, __ATOMIC_RELAXED);
    pthread_mutex_lock(&g_sync_lock);
    g_sync_dirty = true;
    g_pending_upload = true;
    g_need_persist_dirty = true;
    if (is_commit) {
        g_retry_step = 0;
        g_next_retry_ns = 0;
    }
    if (g_cond_ready) pthread_cond_signal(&g_sync_cond);
    pthread_mutex_unlock(&g_sync_lock);
}

void cloud_sync_trigger_launch_check(void) {
    if (!cloud_auth_is_signed_in()) return;
    pthread_mutex_lock(&g_sync_lock);
    g_pending_launch_check = true;
    if (g_cond_ready) pthread_cond_signal(&g_sync_cond);
    pthread_mutex_unlock(&g_sync_lock);
}

void cloud_sync_trigger_manual_sync(void) {
    if (!cloud_auth_is_signed_in()) return;
    pthread_mutex_lock(&g_sync_lock);
    g_retry_step = 0;
    g_next_retry_ns = 0;
    g_pending_manual_sync = true;
    if (g_cond_ready) pthread_cond_signal(&g_sync_cond);
    pthread_mutex_unlock(&g_sync_lock);
}

void cloud_sync_resolve_conflict(bool use_cloud) {
    pthread_mutex_lock(&g_sync_lock);
    if (g_sync_state == CLOUD_SYNC_CONFLICT) {
        g_pending_conflict_choice = use_cloud ? 1 : 2;
        if (g_cond_ready) pthread_cond_signal(&g_sync_cond);
    }
    pthread_mutex_unlock(&g_sync_lock);
}

void cloud_sync_get_status(CloudSyncStatus *out) {
    if (!out) return;
    memset(out, 0, sizeof *out);
    pthread_mutex_lock(&g_sync_lock);
    out->state = g_sync_state;
    out->sync_dirty = g_sync_dirty;
    out->busy = (g_sync_state == CLOUD_SYNC_CHECKING ||
                 g_sync_state == CLOUD_SYNC_DOWNLOADING ||
                 g_sync_state == CLOUD_SYNC_UPLOADING ||
                 g_pending_launch_check || g_pending_manual_sync);
    out->last_sync_ok_ns = g_last_sync_ok_ns;
    out->last_attempt_ns = g_last_attempt_ns;
    snprintf(out->last_synced_utc, sizeof out->last_synced_utc, "%s", g_last_synced_utc);
    snprintf(out->status_text, sizeof out->status_text, "%s", g_status_text);
    snprintf(out->error_text, sizeof out->error_text, "%s", g_error_text);
    out->conflict = g_conflict;
    pthread_mutex_unlock(&g_sync_lock);
}

bool cloud_sync_is_launch_blocking(void) {
    pthread_mutex_lock(&g_sync_lock);
    bool b = (g_sync_state == CLOUD_SYNC_CHECKING ||
              g_sync_state == CLOUD_SYNC_DOWNLOADING ||
              g_sync_state == CLOUD_SYNC_CONFLICT ||
              g_pending_launch_check);
    pthread_mutex_unlock(&g_sync_lock);
    return b;
}

RT_ON_RESET(cloud_sync_reset) {
    pthread_mutex_lock(&g_sync_lock);
    g_pending_upload = false;
    g_pending_launch_check = false;
    g_pending_manual_sync = false;
    g_pending_conflict_choice = 0;
    __atomic_store_n(&g_last_write_ns, 0, __ATOMIC_RELAXED);
    pthread_mutex_unlock(&g_sync_lock);
}
