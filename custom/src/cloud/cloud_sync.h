#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    CLOUD_SYNC_IDLE = 0,
    CLOUD_SYNC_CHECKING,
    CLOUD_SYNC_DOWNLOADING,
    CLOUD_SYNC_UPLOADING,
    CLOUD_SYNC_UP_TO_DATE,
    CLOUD_SYNC_OFFLINE_QUEUED,
    CLOUD_SYNC_CONFLICT,
    CLOUD_SYNC_ERROR
} CloudSyncState;

typedef struct {
    char local_timestamp[64];
    char local_device[128];
    int local_file_count;
    uint64_t local_bytes;

    char cloud_timestamp[64];
    char cloud_device[128];
    int cloud_file_count;
    uint64_t cloud_bytes;
} CloudConflictInfo;

typedef struct {
    CloudSyncState state;
    bool sync_dirty;
    bool busy;                 // true while checking/downloading/uploading
    uint64_t last_sync_ok_ns;  // monotonic timestamp of last completed upload/download
    uint64_t last_attempt_ns;
    char last_synced_utc[64];
    char status_text[160];
    char error_text[256];
    CloudConflictInfo conflict;
} CloudSyncStatus;

void cloud_sync_init(void);
void cloud_sync_on_signed_in(void);
void cloud_sync_on_signed_out(void);

// Called from runtime/services/fs.c on save_0 Commit or write-handle close (<0.1ms, non-blocking).
void cloud_sync_note_write(void);
void cloud_sync_notify_save_activity(bool is_commit);

// Manual / launch triggers (non-blocking; run on dedicated background worker thread).
void cloud_sync_trigger_launch_check(void);
void cloud_sync_trigger_manual_sync(void);
void cloud_sync_resolve_conflict(bool use_cloud);

void cloud_sync_get_status(CloudSyncStatus *out_status);
bool cloud_sync_is_launch_blocking(void);

#ifdef __cplusplus
}
#endif
