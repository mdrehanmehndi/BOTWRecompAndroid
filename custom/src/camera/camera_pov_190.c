#include "camera_pov_190.h"

#include <math.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <time.h>

#include "custom_settings.h"
#include "fsr4_bridge.h"
#include "hle.h"

extern int g_game_version;
extern uint64_t vk_scene_frame(void);
extern uint64_t renderer_present_count(void);
extern uint32_t framepace_pause_mask(void);
extern bool framepace_on_title(void);
extern bool framepace_is_movie_state(void);
extern bool framepace_screen_active_190(int sid);
extern bool widescreen_in_cutscene(void);
extern bool widescreen_is_scope_active(void);
extern bool widescreen_is_pause_menu_active(void);
extern bool widescreen_is_map_active(void);
extern bool widescreen_is_title_active(void);
extern bool widescreen_talk(void);

enum { CAM_POSE_RING = 3 };

typedef struct {
    bool valid;
    float eye[3];
    float at[3];
    float up[3];
} CamPoseEntry;

static pthread_mutex_t g_cam_state_mu = PTHREAD_MUTEX_INITIALIZER;
static struct {
    bool prev_link_valid;
    double prev_link_sec;
    float prev_link[3];
    double last_sec;
    uint64_t last_scene_frame;
    uint64_t fallback_cam;
    uint64_t fallback_scene_frame;
    float speed_smooth;
    float dyn_boost;
    float dyn_vel;
    float bow_blend;
    bool bow_latched;
    float shoulder_blend;
    float shoulder_target;
    float last_main_fovy;
    bool view_valid;
    uint64_t view_scene_frame;
    float view_mat[12];
    float link_pos[3];
    bool have_link;
    float dist_mul;
    float shoulder_off;
    float pitch_off;
    float height_off;
    float forward_y;
    float proj_tan_half;
    float proj_aspect;
    bool proj_valid;
    CamPoseEntry pose_ring[CAM_POSE_RING];
    int pose_ring_next;
} g_cam_state = {
    .shoulder_blend = 1.0f,
    .shoulder_target = 1.0f,
    .last_main_fovy = 0.87266f,
    .dist_mul = 1.0f,
    .proj_tan_half = 0.46630766f,
    .proj_aspect = 16.0f / 9.0f,
};

static float camera_fov_setting(void) {
    float f = custom_settings_get()->camera_fov;
    if (!isfinite(f) || f <= 0.0f) return 1.0f;
    if (f < 0.75f) f = 0.75f;
    if (f > 1.55f) f = 1.55f;
    return fabsf(f - 1.0f) <= 0.002f ? 1.0f : f;
}

static float camera_dist_setting(void) {
    float d = custom_settings_get()->camera_dist;
    if (!isfinite(d) || d <= 0.0f) return 1.0f;
    if (d < 0.45f) d = 0.45f;
    if (d > 1.60f) d = 1.60f;
    return fabsf(d - 1.0f) <= 0.002f ? 1.0f : d;
}

static float camera_shoulder_setting(void) {
    float s = custom_settings_get()->camera_shoulder;
    if (!isfinite(s)) return 0.0f;
    if (s < -1.00f) s = -1.00f;
    if (s > 1.00f) s = 1.00f;
    return fabsf(s) <= 0.002f ? 0.0f : s;
}

static float camera_height_setting(void) {
    float h = custom_settings_get()->camera_height;
    if (!isfinite(h)) return 0.0f;
    if (h < -0.80f) h = -0.80f;
    if (h > 0.60f) h = 0.60f;
    return fabsf(h) <= 0.002f ? 0.0f : h;
}

static float camera_pitch_setting(void) {
    float p = custom_settings_get()->camera_pitch_offset;
    if (!isfinite(p)) return 0.0f;
    if (p < -0.60f) p = -0.60f;
    if (p > 0.60f) p = 0.60f;
    return fabsf(p) <= 0.002f ? 0.0f : p;
}

static int camera_bow_setting(void) {
    int b = custom_settings_get()->camera_bow_fov;
    return (b >= 0 && b < CAM_BOW_COUNT) ? b : CAM_BOW_VANILLA;
}

static int camera_dyn_setting(void) {
    int d = custom_settings_get()->camera_dyn_fov;
    return (d >= 0 && d < CAM_DYN_COUNT) ? d : CAM_DYN_OFF;
}

static int camera_cutscene_setting(void) {
    int c = custom_settings_get()->camera_cutscene_fov;
    return (c >= 0 && c < CAM_CUTSCENE_COUNT) ? c : CAM_CUTSCENE_VANILLA;
}

static float cam_smoothstep(float lo, float hi, float x) {
    if (x <= lo) return 0.0f;
    if (x >= hi) return 1.0f;
    float t = (x - lo) / (hi - lo);
    return t * t * (3.0f - 2.0f * t);
}

static double cam_now_sec(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0.0;
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static uint64_t cam_mgr_lookat_ptrs(uint64_t out_buf[2]) {
    if (out_buf) { out_buf[0] = 0; out_buf[1] = 0; }
    if (g_game_version != 190 || !GUEST_LO) return 0;
    uint64_t slot = (uint64_t)(0x7001e39d10ull - 0x7000000000ull + GUEST_LO);
    if (slot + 8 >= GUEST_HI) return 0;
    uint64_t cm = *(const uint64_t *)(uintptr_t)slot;
    if (cm < GUEST_LO || (cm & 7) || cm + 0x120 >= GUEST_HI) return 0;
    uint64_t b = cm + 0x28 + 0xd0;
    if (b + 0x20 >= GUEST_HI) return 0;
    uint64_t b0 = *(const uint64_t *)(uintptr_t)(b + 0x10);
    uint64_t b1 = *(const uint64_t *)(uintptr_t)(b + 0x18);
    if (b0 < GUEST_LO || (b0 & 7) || b0 + 0x5c > GUEST_HI) b0 = 0;
    if (b1 < GUEST_LO || (b1 & 7) || b1 + 0x5c > GUEST_HI) b1 = 0;
    if (out_buf) { out_buf[0] = b0; out_buf[1] = b1; }
    uint32_t idx = *(const uint32_t *)(uintptr_t)(b + 0xc);
    if (idx == 0xffffffffu) return 0;
    return (idx == 1) ? b1 : b0;
}

static bool cam_pose_vecs_match(const float ref_eye[3], const float ref_at[3], const float ref_up[3],
                                const float eye[3], const float at[3], const float up[3], float max_dist) {
    float de_x = ref_eye[0] - eye[0], de_y = ref_eye[1] - eye[1], de_z = ref_eye[2] - eye[2];
    float da_x = ref_at[0] - at[0],  da_y = ref_at[1] - at[1],  da_z = ref_at[2] - at[2];
    float d2 = max_dist * max_dist;
    if ((de_x * de_x + de_y * de_y + de_z * de_z) > d2) return false;
    if ((da_x * da_x + da_y * da_y + da_z * da_z) > d2) return false;
    float ru_len = sqrtf(ref_up[0] * ref_up[0] + ref_up[1] * ref_up[1] + ref_up[2] * ref_up[2]);
    float u_len = sqrtf(up[0] * up[0] + up[1] * up[1] + up[2] * up[2]);
    if (!(ru_len > 1e-4f && u_len > 1e-4f)) return false;
    float dot = (ref_up[0] * up[0] + ref_up[1] * up[1] + ref_up[2] * up[2]) / (ru_len * u_len);
    return dot > 0.94f;
}

static bool cam_matches_pose(uint64_t ref_cam, const float eye[3], const float at[3], const float up[3]) {
    if (!ref_cam || ref_cam < GUEST_LO || ref_cam + 0x5c > GUEST_HI) return false;
    float r[9];
    memcpy(r, (const void *)(uintptr_t)(ref_cam + 0x38), sizeof r);
    for (int i = 0; i < 9; i++) {
        if (!isfinite(r[i])) return false;
    }
    return cam_pose_vecs_match(&r[0], &r[3], &r[6], eye, at, up, 0.35f);
}

static bool cam_matches_pose_ring_locked(const float eye[3], const float at[3], const float up[3]) {
    for (int i = 0; i < CAM_POSE_RING; i++) {
        const CamPoseEntry *e = &g_cam_state.pose_ring[i];
        if (!e->valid) continue;
        if (cam_pose_vecs_match(e->eye, e->at, e->up, eye, at, up, 0.45f)) return true;
    }
    return false;
}

static bool cam_read_player_pos_checked(float out[3]) {
    if (g_game_version != 190 || !GUEST_LO) return false;
    uint64_t slot = (uint64_t)(0x7001e13ed0ull - 0x7000000000ull + GUEST_LO);
    if (slot + 8 >= GUEST_HI) return false;
    uint64_t pinfo = *(const uint64_t *)(uintptr_t)slot;
    if (pinfo < GUEST_LO || (pinfo & 7) || pinfo + 0x98 >= GUEST_HI) return false;
    float p[3];
    memcpy(p, (const void *)(uintptr_t)(pinfo + 0x88), sizeof p);
    if (!isfinite(p[0]) || !isfinite(p[1]) || !isfinite(p[2])) return false;
    if (p[0] == 0.0f && p[1] == 0.0f && p[2] == 0.0f) return false;
    out[0] = p[0]; out[1] = p[1]; out[2] = p[2];
    return true;
}

static bool fov_scene_active(bool map3d_open, bool *out_cutscene) {
    if (out_cutscene) *out_cutscene = false;
    if (map3d_open) return false;
    if (framepace_on_title() || widescreen_is_title_active() || framepace_is_movie_state()) return false;
    uint32_t pmask = framepace_pause_mask();
    if ((pmask != 0u && pmask != 4u) || widescreen_is_map_active() || widescreen_is_pause_menu_active()) return false;
    if (g_game_version >= 190) {
        if (framepace_screen_active_190(44) || framepace_screen_active_190(4)) return false;
    }
    if (widescreen_is_scope_active()) return false;
    uint64_t seen = vk_scene_frame(), now = renderer_present_count();
    if (!(seen && (now <= seen || now - seen < 20))) return false;
    bool in_cut = widescreen_in_cutscene();
    if (out_cutscene) *out_cutscene = in_cut;
    if (in_cut && camera_cutscene_setting() != CAM_CUTSCENE_CUSTOM) return false;
    return true;
}

static bool camera_third_person_active(void) {
    bool in_cut = false;
    bool map3d_open = g_game_version >= 190 && framepace_screen_active_190(34) && framepace_screen_active_190(44);
    if (!fov_scene_active(map3d_open, &in_cut)) return false;
    return !in_cut && !widescreen_talk();
}

static void camera_state_tick(bool active_3p, float main_fovy_opt, bool is_main_fovy) {
    uint64_t sf = vk_scene_frame();
    double now = cam_now_sec();
    float cur_link[3] = {0.0f, 0.0f, 0.0f};
    bool have_link = cam_read_player_pos_checked(cur_link);

    pthread_mutex_lock(&g_cam_state_mu);
    if (is_main_fovy && main_fovy_opt > 0.01f && main_fovy_opt < 3.0f) {
        g_cam_state.last_main_fovy = main_fovy_opt;
    }
    if (sf != 0 && sf != g_cam_state.last_scene_frame) {
        double dt = (g_cam_state.last_sec > 0.0 && now > g_cam_state.last_sec) ? (now - g_cam_state.last_sec) : (1.0 / 30.0);
        if (dt < 0.008) dt = 0.008;
        if (dt > 0.05) dt = 0.05;
        g_cam_state.last_sec = now;
        g_cam_state.last_scene_frame = sf;

        if (!active_3p) {
            g_cam_state.bow_latched = false;
        } else if (g_cam_state.last_main_fovy < 0.72f) {
            g_cam_state.bow_latched = true;
        } else if (g_cam_state.last_main_fovy > 0.76f) {
            g_cam_state.bow_latched = false;
        }
        float bow_raw = (active_3p && g_cam_state.bow_latched)
                            ? (1.0f - cam_smoothstep(0.58f, 0.77f, g_cam_state.last_main_fovy))
                            : 0.0f;
        if (!active_3p && bow_raw == 0.0f) {
            g_cam_state.bow_blend = 0.0f;
        } else {
            g_cam_state.bow_blend += (bow_raw - g_cam_state.bow_blend) * (1.0f - expf(-(float)dt * 18.0f));
            if (bow_raw == 0.0f && fabsf(g_cam_state.bow_blend) < 0.001f) g_cam_state.bow_blend = 0.0f;
        }

        float stgt = active_3p ? g_cam_state.shoulder_target : 0.0f;
        g_cam_state.shoulder_blend += (stgt - g_cam_state.shoulder_blend) * (1.0f - expf(-(float)dt * 12.0f));

        int dyn_mode = camera_dyn_setting();
        if (dyn_mode == CAM_DYN_OFF || !active_3p) {
            g_cam_state.prev_link_valid = false;
            g_cam_state.speed_smooth = 0.0f;
            if (dyn_mode == CAM_DYN_OFF) {
                g_cam_state.dyn_boost = 0.0f;
                g_cam_state.dyn_vel = 0.0f;
            } else {
                float omega = 2.0f / 0.35f;
                float f = omega * (float)dt;
                float e = expf(-f);
                float temp = (g_cam_state.dyn_vel + omega * g_cam_state.dyn_boost) * (float)dt;
                g_cam_state.dyn_vel = (g_cam_state.dyn_vel - omega * temp) * e;
                g_cam_state.dyn_boost = (g_cam_state.dyn_boost + temp) * e;
                if (fabsf(g_cam_state.dyn_boost) < 0.0005f && fabsf(g_cam_state.dyn_vel) < 0.0005f) {
                    g_cam_state.dyn_boost = 0.0f;
                    g_cam_state.dyn_vel = 0.0f;
                }
            }
        } else {
            // Gate Dynamic Motion FOV strictly on Link's XZ world position (0x7001e13ed0) so pure in-place
            // camera rotation while Link stands still always yields strictly 0.0f boost with zero vibration.
            if (have_link) {
                float inst_speed = 0.0f;
                bool reset_sample = false;
                if (g_cam_state.prev_link_valid) {
                    double dt_lp = (g_cam_state.prev_link_sec > 0.0 && now > g_cam_state.prev_link_sec)
                                       ? (now - g_cam_state.prev_link_sec)
                                       : dt;
                    if (dt_lp < 0.008) dt_lp = 0.008;
                    if (dt_lp > 0.05) dt_lp = 0.05;
                    float dx = cur_link[0] - g_cam_state.prev_link[0];
                    float dz = cur_link[2] - g_cam_state.prev_link[2];
                    float dist_xz = hypotf(dx, dz);
                    if (dist_xz > 2.5f) {
                        g_cam_state.speed_smooth = 0.0f;
                        reset_sample = true;
                    } else {
                        inst_speed = dist_xz / (float)dt_lp;
                    }
                }
                g_cam_state.prev_link[0] = cur_link[0];
                g_cam_state.prev_link[1] = cur_link[1];
                g_cam_state.prev_link[2] = cur_link[2];
                g_cam_state.prev_link_sec = now;
                g_cam_state.prev_link_valid = true;

                if (!reset_sample) {
                    if (inst_speed < 1.5f) inst_speed = 0.0f;
                    g_cam_state.speed_smooth += (inst_speed - g_cam_state.speed_smooth) * (1.0f - expf(-(float)dt / 0.12f));
                    if (inst_speed == 0.0f && g_cam_state.speed_smooth < 0.05f) g_cam_state.speed_smooth = 0.0f;
                }
            } else {
                g_cam_state.prev_link_valid = false;
                g_cam_state.speed_smooth = 0.0f;
            }

            float max_boost = (dyn_mode == CAM_DYN_SUBTLE) ? 0.06f : 0.14f;
            float target_boost = (g_cam_state.bow_blend > 0.45f || g_cam_state.speed_smooth <= 6.2f)
                                     ? 0.0f
                                     : max_boost * cam_smoothstep(6.2f, 14.5f, g_cam_state.speed_smooth);
            float tau = (target_boost > g_cam_state.dyn_boost) ? 0.25f : 0.35f;
            float omega = 2.0f / tau;
            float f = omega * (float)dt;
            float e = expf(-f);
            float d = g_cam_state.dyn_boost - target_boost;
            float temp = (g_cam_state.dyn_vel + omega * d) * (float)dt;
            g_cam_state.dyn_vel = (g_cam_state.dyn_vel - omega * temp) * e;
            g_cam_state.dyn_boost = target_boost + (d + temp) * e;
            if (target_boost == 0.0f && fabsf(g_cam_state.dyn_boost) < 0.0005f && fabsf(g_cam_state.dyn_vel) < 0.0005f) {
                g_cam_state.dyn_boost = 0.0f;
                g_cam_state.dyn_vel = 0.0f;
            }
        }
    }
    pthread_mutex_unlock(&g_cam_state_mu);
}

bool cam_pov_190_any_fov_feature_enabled(void) {
    return fabsf(camera_fov_setting() - 1.0f) > 0.002f ||
           camera_bow_setting() != CAM_BOW_VANILLA ||
           camera_dyn_setting() != CAM_DYN_OFF;
}

bool cam_pov_190_any_pose_feature_enabled(void) {
    return fabsf(camera_dist_setting() - 1.0f) > 0.002f ||
           fabsf(camera_shoulder_setting()) > 0.002f ||
           fabsf(camera_height_setting()) > 0.002f ||
           fabsf(camera_pitch_setting()) > 0.002f;
}

float cam_pov_190_effective_fov_mul(float orig_fovy, bool is_169_proj, float far_z, bool map3d_open, bool advance_tick) {
    bool in_cut = false;
    bool active = fov_scene_active(map3d_open, &in_cut);
    float base_fov = camera_fov_setting();
    bool is_main_world = is_169_proj && far_z > 1000.0f;
    if (advance_tick && is_main_world) camera_state_tick(active && !in_cut, orig_fovy, true);
    if (!active || !is_169_proj) return 1.0f;
    if (in_cut) return camera_cutscene_setting() == CAM_CUTSCENE_CUSTOM ? base_fov : 1.0f;

    pthread_mutex_lock(&g_cam_state_mu);
    float dyn_boost = g_cam_state.dyn_boost;
    float bow_t = g_cam_state.bow_blend;
    pthread_mutex_unlock(&g_cam_state_mu);

    float explore_mul = base_fov * (1.0f + dyn_boost);
    if (explore_mul < 0.75f) explore_mul = 0.75f;
    int bow_mode = camera_bow_setting();
    float aim_mul = (bow_mode == CAM_BOW_VANILLA) ? 1.0f : (bow_mode == CAM_BOW_KEEP) ? base_fov : 0.85f;
    return explore_mul * (1.0f - bow_t) + aim_mul * bow_t;
}

void cam_pov_190_record_proj(float tan_half, float aspect) {
    if (!isfinite(tan_half) || !isfinite(aspect) || !(tan_half > 0.05f) || !(aspect > 0.40f)) return;
    pthread_mutex_lock(&g_cam_state_mu);
    g_cam_state.proj_tan_half = tan_half;
    g_cam_state.proj_aspect = aspect;
    g_cam_state.proj_valid = true;
    pthread_mutex_unlock(&g_cam_state_mu);
}

bool cam_pov_190_lookat(uint64_t cam, uint64_t dst, float out_eye[3], float out_at[3]) {
    if (!cam) return false;
    if (g_game_version >= 182 && GUEST_LO && (cam < GUEST_LO || cam + 0x5c > GUEST_HI)) return false;

    bool user_wants_offset = cam_pov_190_any_pose_feature_enabled();
    bool need_fsr4_view = fsr4_bridge_is_enabled();
    if (!user_wants_offset && !need_fsr4_view) return false;

    float f[9];
    memcpy(f, (const void *)(uintptr_t)(cam + 0x38), sizeof f);
    for (int i = 0; i < 9; i++) {
        if (!isfinite(f[i])) return false;
    }

    float orig_eye[3] = {f[0], f[1], f[2]};
    float orig_at[3] = {f[3], f[4], f[5]};
    float orig_up[3] = {f[6], f[7], f[8]};

    uint64_t mgr_bufs[2] = {0, 0};
    uint64_t main_cam = cam_mgr_lookat_ptrs(mgr_bufs);
    bool is_mgr_cam = (main_cam == 0) || (cam == mgr_bufs[0]) || (cam == mgr_bufs[1]);
    if (main_cam != 0 && !is_mgr_cam) {
        uint64_t alt_cam = (mgr_bufs[0] == main_cam) ? mgr_bufs[1] : mgr_bufs[0];
        bool matched = cam_matches_pose(main_cam, orig_eye, orig_at, orig_up) ||
                       cam_matches_pose(alt_cam, orig_eye, orig_at, orig_up);
        if (!matched) {
            pthread_mutex_lock(&g_cam_state_mu);
            matched = cam_matches_pose_ring_locked(orig_eye, orig_at, orig_up);
            pthread_mutex_unlock(&g_cam_state_mu);
        }
        if (!matched) return false;
    }

    float dx = orig_eye[0] - orig_at[0], dy = orig_eye[1] - orig_at[1], dz = orig_eye[2] - orig_at[2];
    float orig_dist = sqrtf(dx * dx + dy * dy + dz * dz);

    bool is_world_cam = (fabsf(orig_eye[0]) + fabsf(orig_eye[1]) + fabsf(orig_eye[2])) > 1.0f &&
                        orig_up[1] > 0.35f && orig_dist >= 0.85f && orig_dist <= 30.0f;
    if (!is_world_cam) return false;

    if (!user_wants_offset) {
        // Vanilla camera (cam_preset 1): capture canonical 3x4 view matrix WITHOUT modifying guest camera!
        if (is_mgr_cam && need_fsr4_view) {
            double zx = (double)orig_eye[0] - (double)orig_at[0];
            double zy = (double)orig_eye[1] - (double)orig_at[1];
            double zz = (double)orig_eye[2] - (double)orig_at[2];
            double zlen = sqrt(zx * zx + zy * zy + zz * zz);
            if (zlen > 1e-5) {
                zx /= zlen; zy /= zlen; zz /= zlen;
                double ulen = sqrt((double)orig_up[0]*orig_up[0] + (double)orig_up[1]*orig_up[1] + (double)orig_up[2]*orig_up[2]);
                double ux = (ulen > 1e-5) ? orig_up[0] / ulen : 0.0;
                double uy = (ulen > 1e-5) ? orig_up[1] / ulen : 1.0;
                double uz = (ulen > 1e-5) ? orig_up[2] / ulen : 0.0;
                double xx = uy * zz - uz * zy, xy = uz * zx - ux * zz, xz = ux * zy - uy * zx;
                double xlen = sqrt(xx * xx + xy * xy + xz * xz);
                if (xlen > 1e-5) {
                    xx /= xlen; xy /= xlen; xz /= xlen;
                    double yx = zy * xz - zz * xy, yy = zz * xx - zx * xz, yz = zx * xy - zy * xx;
                    double tx = -(xx * orig_eye[0] + xy * orig_eye[1] + xz * orig_eye[2]);
                    double ty = -(yx * orig_eye[0] + yy * orig_eye[1] + yz * orig_eye[2]);
                    double tz = -(zx * orig_eye[0] + zy * orig_eye[1] + zz * orig_eye[2]);
                    float vmat[12] = {
                        (float)xx, (float)xy, (float)xz, (float)tx,
                        (float)yx, (float)yy, (float)yz, (float)ty,
                        (float)zx, (float)zy, (float)zz, (float)tz,
                    };
                    fsr4_bridge_push_cpu_view(0, vmat);
                }
            }
        }
        return false;
    }

    float link_pos[3] = {0.0f, 0.0f, 0.0f};
    bool have_link = cam_read_player_pos_checked(link_pos);
    bool link_near = !have_link;
    float hz_at_link = 0.0f;
    if (have_link) {
        float ax = orig_at[0] - link_pos[0], ay = orig_at[1] - link_pos[1], az = orig_at[2] - link_pos[2];
        float ex = orig_eye[0] - link_pos[0], ey = orig_eye[1] - link_pos[1], ez = orig_eye[2] - link_pos[2];
        hz_at_link = hypotf(ax, az);
        link_near = (ax * ax + ay * ay + az * az) <= (7.5f * 7.5f) &&
                    (ex * ex + ey * ey + ez * ez) <= (35.0f * 35.0f);
    }
    if (main_cam == 0 && !link_near) return false;

    bool active_3p = camera_third_person_active();
    if (!active_3p) return false;

    if (main_cam == 0) {
        uint64_t sf = vk_scene_frame();
        pthread_mutex_lock(&g_cam_state_mu);
        if (sf != g_cam_state.fallback_scene_frame || g_cam_state.fallback_cam == 0) {
            g_cam_state.fallback_cam = cam;
            g_cam_state.fallback_scene_frame = sf;
        }
        bool same_cam = (g_cam_state.fallback_cam == cam);
        pthread_mutex_unlock(&g_cam_state_mu);
        if (!same_cam) return false;
    }

    if (!link_near) return false;

    uint64_t target_dst = (dst && !(dst & 3) && dst >= 0x10000ull) ? dst : (cam + 0x08ull);

    float dist_mul = camera_dist_setting();
    float shoulder_off = camera_shoulder_setting();
    float height_off = camera_height_setting();
    float pitch_off = camera_pitch_setting();

    float lock_t = have_link ? (1.0f - cam_smoothstep(1.25f, 2.50f, hz_at_link)) : 1.0f;
    float sh_wall_t = cam_smoothstep(1.35f, 3.20f, orig_dist);
    pthread_mutex_lock(&g_cam_state_mu);
    if (is_mgr_cam) {
        g_cam_state.shoulder_target = lock_t * sh_wall_t;
        int slot_i = g_cam_state.pose_ring_next;
        memcpy(g_cam_state.pose_ring[slot_i].eye, orig_eye, sizeof orig_eye);
        memcpy(g_cam_state.pose_ring[slot_i].at, orig_at, sizeof orig_at);
        memcpy(g_cam_state.pose_ring[slot_i].up, orig_up, sizeof orig_up);
        g_cam_state.pose_ring[slot_i].valid = true;
        g_cam_state.pose_ring_next = (slot_i + 1) % CAM_POSE_RING;
    }
    float bow_t = g_cam_state.bow_blend;
    float sh_scale = g_cam_state.shoulder_blend;
    pthread_mutex_unlock(&g_cam_state_mu);

    float eff_shoulder = shoulder_off * sh_scale * (1.0f - 0.50f * bow_t);

    float inv_d = (orig_dist > 1e-4f) ? (1.0f / orig_dist) : 0.0f;
    float fx = -dx * inv_d, fy = -dy * inv_d, fz = -dz * inv_d;
    float ux = orig_up[0], uy = orig_up[1], uz = orig_up[2];
    float ulen = sqrtf(ux * ux + uy * uy + uz * uz);
    if (ulen > 1e-4f) { ux /= ulen; uy /= ulen; uz /= ulen; }
    else { ux = 0.0f; uy = 1.0f; uz = 0.0f; }
    float rx = fy * uz - fz * uy;
    float ry = fz * ux - fx * uz;
    float rz = fx * uy - fy * ux;
    float rlen = sqrtf(rx * rx + ry * ry + rz * rz);
    if (rlen > 1e-4f) { rx /= rlen; ry /= rlen; rz /= rlen; }
    else { rx = ry = rz = 0.0f; }

    float new_dist = orig_dist;
    if (dist_mul >= 1.0f) {
        float wall_t = cam_smoothstep(1.35f, 3.60f, orig_dist);
        float aim_atten = 1.0f - bow_t * 0.65f;
        float extra = orig_dist * (dist_mul - 1.0f) * wall_t * aim_atten;
        float max_extra = fmaxf(0.0f, (orig_dist - 1.25f) * 0.85f);
        new_dist = orig_dist + fminf(extra, max_extra);
    } else {
        float ots_clear = 0.20f * fminf(1.0f, fabsf(eff_shoulder) / 0.35f);
        float safe_min = fminf(orig_dist, 1.05f - ots_clear);
        new_dist = fmaxf(safe_min, orig_dist * dist_mul);
    }

    float ceil_t = cam_smoothstep(1.20f, 3.00f, orig_dist);
    float max_h = orig_dist * 0.30f;
    float eff_h = height_off * ceil_t;
    if (eff_h > max_h) eff_h = max_h;
    if (eff_h < -max_h) eff_h = -max_h;

    float bow_pitch_atten = (camera_bow_setting() != CAM_BOW_KEEP) ? (1.0f - bow_t) : 1.0f;
    float max_pitch = orig_dist * 0.45f;
    float eff_pitch = pitch_off * ceil_t * bow_pitch_atten;
    if (eff_pitch > max_pitch) eff_pitch = max_pitch;
    if (eff_pitch < -max_pitch) eff_pitch = -max_pitch;

    float s = orig_dist > 1e-4f ? (new_dist / orig_dist) : 1.0f;
    float new_at[3] = {
        orig_at[0] + rx * eff_shoulder,
        orig_at[1] + ry * eff_shoulder + eff_h + eff_pitch,
        orig_at[2] + rz * eff_shoulder
    };
    float new_eye[3] = {
        orig_at[0] + rx * eff_shoulder + dx * s,
        orig_at[1] + ry * eff_shoulder + eff_h + dy * s,
        orig_at[2] + rz * eff_shoulder + dz * s
    };

    float floor_y = have_link ? fmaxf(link_pos[1] + 0.30f, orig_at[1] - 1.15f) : (orig_at[1] - 1.05f);
    floor_y = fminf(floor_y, orig_eye[1]);
    if (new_eye[1] < floor_y) new_eye[1] = floor_y;

    double zx = (double)new_eye[0] - (double)new_at[0];
    double zy = (double)new_eye[1] - (double)new_at[1];
    double zz = (double)new_eye[2] - (double)new_at[2];
    double zlen = sqrt(zx * zx + zy * zy + zz * zz);
    if (!(zlen > 1e-5)) return false;
    zx /= zlen; zy /= zlen; zz /= zlen;

    double xx = (double)uy * zz - (double)uz * zy;
    double xy = (double)uz * zx - (double)ux * zz;
    double xz = (double)ux * zy - (double)uy * zx;
    double xlen = sqrt(xx * xx + xy * xy + xz * xz);
    if (!(xlen > 1e-5)) return false;
    xx /= xlen; xy /= xlen; xz /= xlen;

    double yx = zy * xz - zz * xy;
    double yy = zz * xx - zx * xz;
    double yz = zx * xy - zy * xx;
    double ylen = sqrt(yx * yx + yy * yy + yz * yz);
    if (!(ylen > 1e-5)) return false;
    yx /= ylen; yy /= ylen; yz /= ylen;

    double tx = -(xx * (double)new_eye[0] + xy * (double)new_eye[1] + xz * (double)new_eye[2]);
    double ty = -(yx * (double)new_eye[0] + yy * (double)new_eye[1] + yz * (double)new_eye[2]);
    double tz = -(zx * (double)new_eye[0] + zy * (double)new_eye[1] + zz * (double)new_eye[2]);

    float mat[12] = {
        (float)xx, (float)xy, (float)xz, (float)tx,
        (float)yx, (float)yy, (float)yz, (float)ty,
        (float)zx, (float)zy, (float)zz, (float)tz,
    };
    for (int i = 0; i < 12; i++) {
        if (!isfinite(mat[i])) return false;
    }

    memcpy((void *)(uintptr_t)target_dst, mat, sizeof mat);
    uint64_t cam_mtx = cam + 0x08ull;
    if (cam_mtx != target_dst && !(cam & 3ull)) {
        memcpy((void *)(uintptr_t)cam_mtx, mat, sizeof mat);
    }
    if (is_mgr_cam) {
        uint64_t sf_snap = vk_scene_frame();
        fsr4_bridge_push_cpu_view(sf_snap, mat);
        pthread_mutex_lock(&g_cam_state_mu);
        memcpy(g_cam_state.view_mat, mat, sizeof mat);
        if (have_link) memcpy(g_cam_state.link_pos, link_pos, sizeof link_pos);
        g_cam_state.have_link = have_link;
        g_cam_state.dist_mul = dist_mul;
        g_cam_state.shoulder_off = shoulder_off;
        g_cam_state.pitch_off = pitch_off;
        g_cam_state.height_off = height_off;
        g_cam_state.forward_y = (float)(-zy);
        g_cam_state.view_scene_frame = sf_snap;
        g_cam_state.view_valid = true;
        pthread_mutex_unlock(&g_cam_state_mu);
    }
    if (out_eye) { out_eye[0] = new_eye[0]; out_eye[1] = new_eye[1]; out_eye[2] = new_eye[2]; }
    if (out_at)  { out_at[0]  = new_at[0];  out_at[1]  = new_at[1];  out_at[2]  = new_at[2];  }
    return true;
}

bool cam_pov_190_stamina_clearance_wanted(void) {
    if (!camera_third_person_active()) return false;
    return fabsf(camera_dist_setting() - 1.0f) > 0.002f ||
           fabsf(camera_fov_setting() - 1.0f) > 0.002f ||
           fabsf(camera_shoulder_setting()) > 0.002f ||
           fabsf(camera_height_setting()) > 0.002f ||
           fabsf(camera_pitch_setting()) > 0.002f;
}

bool cam_pov_190_stamina_clearance(float gauge_lx, float gauge_ly, float *out_dx, float *out_dy) {
    if (!out_dx || !out_dy) return false;
    *out_dx = 0.0f;
    *out_dy = 0.0f;
    if (!isfinite(gauge_lx) || !isfinite(gauge_ly)) return false;
    if (!camera_third_person_active()) return false;

    float fov_user = camera_fov_setting();
    float dist_cfg = camera_dist_setting();
    float sh_cfg = camera_shoulder_setting();
    float h_cfg = camera_height_setting();
    float p_cfg = camera_pitch_setting();
    if (fabsf(dist_cfg - 1.0f) <= 0.002f && fabsf(fov_user - 1.0f) <= 0.002f &&
        fabsf(sh_cfg) <= 0.002f && fabsf(h_cfg) <= 0.002f && fabsf(p_cfg) <= 0.002f) {
        return false;
    }

    float vm[12], lp[3], tan_half, proj_asp, dist_mul, sh_off, h_off, p_off, fwd_y;
    bool view_ok, link_ok, proj_ok;
    uint64_t view_sf;
    pthread_mutex_lock(&g_cam_state_mu);
    view_ok = g_cam_state.view_valid;
    link_ok = g_cam_state.have_link;
    proj_ok = g_cam_state.proj_valid;
    view_sf = g_cam_state.view_scene_frame;
    memcpy(vm, g_cam_state.view_mat, sizeof vm);
    memcpy(lp, g_cam_state.link_pos, sizeof lp);
    dist_mul = g_cam_state.dist_mul;
    sh_off = g_cam_state.shoulder_off;
    h_off = g_cam_state.height_off;
    p_off = g_cam_state.pitch_off;
    fwd_y = g_cam_state.forward_y;
    tan_half = g_cam_state.proj_tan_half;
    proj_asp = g_cam_state.proj_aspect;
    pthread_mutex_unlock(&g_cam_state_mu);

    if (!view_ok || !link_ok || !proj_ok || !(tan_half > 0.05f) || !(proj_asp > 0.40f)) return false;
    uint64_t sf_now = vk_scene_frame();
    if (sf_now > view_sf + 6ull) return false;

    float close_dist = fmaxf(0.0f, (1.0f - dist_mul) / 0.55f);
    float close_fov = fmaxf(0.0f, (1.0f - fov_user) / 0.25f);
    float upward_pose = fmaxf(0.0f, p_off / 0.40f) * 0.55f + fmaxf(0.0f, h_off / 0.40f) * 0.45f;
    float custom_close = fminf(1.35f, close_dist + close_fov * 0.65f + upward_pose * 0.55f);
    if (custom_close <= 0.01f) return false;

    float low_angle = cam_smoothstep(-0.34f, 0.22f, fwd_y);
    float angle_w = fminf(1.0f, 0.12f * close_dist + 0.88f * low_angle);
    float blend = fminf(1.0f, custom_close) * angle_w;
    if (blend <= 0.01f) return false;

    float px = lp[0], py = lp[1] + 1.66f, pz = lp[2];
    float vx = vm[0] * px + vm[1] * py + vm[2] * pz + vm[3];
    float vy = vm[4] * px + vm[5] * py + vm[6] * pz + vm[7];
    float vz = vm[8] * px + vm[9] * py + vm[10] * pz + vm[11];
    float depth = -vz;
    if (!(depth > 0.30f && depth < 25.0f)) return false;

    float inv_tan_d = 360.0f / (depth * tan_half);
    float head_lx = vx * inv_tan_d;
    float head_ly = vy * inv_tan_d;
    if (!isfinite(head_lx) || !isfinite(head_ly)) return false;

    float head_rad = 0.44f * inv_tan_d;
    if (head_rad < 32.0f) head_rad = 32.0f;
    if (head_rad > 155.0f) head_rad = 155.0f;
    float safe_r = head_rad + 44.0f;

    float dlx = gauge_lx - head_lx;
    float dly = gauge_ly - head_ly;
    float ell_dist = hypotf(dlx, dly * 0.90f);
    if (ell_dist >= safe_r * 1.25f) return false;

    float pref_dir = (sh_off < -0.15f) ? -1.0f : 1.0f;
    float ux = dlx * 0.045f + pref_dir * 0.72f;
    float uy = fmaxf(0.55f, (dly > 0.0f ? dly * 0.035f : 0.0f) + 0.85f);
    float ulen = hypotf(ux, uy);
    if (!(ulen > 1e-4f)) return false;
    ux /= ulen;
    uy /= ulen;

    float prox = cam_smoothstep(safe_r * 1.25f, safe_r * 0.25f, ell_dist);
    float push = fmaxf(0.0f, safe_r - ell_dist * 0.70f) * prox * blend;
    if (push > 160.0f) push = 160.0f;
    if (push <= 0.25f) return false;

    float dx_out = ux * push;
    float dy_out = uy * push;
    float half_w_safe = 540.0f * fmaxf(0.75f, proj_asp / (16.0f / 9.0f));
    if (gauge_lx + dx_out > half_w_safe) dx_out = fmaxf(0.0f, half_w_safe - gauge_lx);
    if (gauge_lx + dx_out < -half_w_safe) dx_out = fminf(0.0f, -half_w_safe - gauge_lx);
    if (gauge_ly + dy_out > 290.0f) dy_out = fmaxf(0.0f, 290.0f - gauge_ly);

    *out_dx = dx_out;
    *out_dy = dy_out;
    return true;
}

float cam_pov_190_fov_sens_scale(void) {
    if (!cam_pov_190_any_fov_feature_enabled()) return 1.0f;
    bool map3d_open = g_game_version >= 190 && framepace_screen_active_190(34) && framepace_screen_active_190(44);
    bool in_cut = false;
    if (!fov_scene_active(map3d_open, &in_cut)) return 1.0f;

    pthread_mutex_lock(&g_cam_state_mu);
    float base_fovy = g_cam_state.last_main_fovy;
    pthread_mutex_unlock(&g_cam_state_mu);
    if (!isfinite(base_fovy) || base_fovy <= 0.10f || base_fovy >= 2.80f) base_fovy = 0.87266f;

    float fov_mul = cam_pov_190_effective_fov_mul(base_fovy, true, 25000.0f, map3d_open, false);
    if (!isfinite(fov_mul) || fabsf(fov_mul - 1.0f) <= 0.002f) return 1.0f;

    float van_tan = tanf(base_fovy * 0.5f);
    if (!(van_tan > 1e-4f)) return 1.0f;
    float eff_tan = van_tan * fov_mul;
    float eff_half = atanf(eff_tan);
    if (fov_mul > 1.0f && eff_half > CAMERA_FOV_MAX_HALF) eff_tan = tanf(CAMERA_FOV_MAX_HALF);
    float scale = eff_tan / van_tan;
    if (!isfinite(scale)) return 1.0f;
    if (scale < 0.60f) scale = 0.60f;
    if (scale > 1.40f) scale = 1.40f;
    return scale;
}

void cam_pov_190_reset(void) {
    pthread_mutex_lock(&g_cam_state_mu);
    g_cam_state.prev_link_valid = false;
    g_cam_state.prev_link_sec = 0.0;
    g_cam_state.last_sec = 0.0;
    g_cam_state.last_scene_frame = 0;
    g_cam_state.fallback_cam = 0;
    g_cam_state.fallback_scene_frame = 0;
    g_cam_state.speed_smooth = 0.0f;
    g_cam_state.dyn_boost = 0.0f;
    g_cam_state.dyn_vel = 0.0f;
    g_cam_state.bow_blend = 0.0f;
    g_cam_state.bow_latched = false;
    g_cam_state.shoulder_blend = 1.0f;
    g_cam_state.shoulder_target = 1.0f;
    g_cam_state.last_main_fovy = 0.87266f;
    g_cam_state.view_valid = false;
    g_cam_state.view_scene_frame = 0;
    g_cam_state.have_link = false;
    g_cam_state.dist_mul = 1.0f;
    g_cam_state.shoulder_off = 0.0f;
    g_cam_state.pitch_off = 0.0f;
    g_cam_state.height_off = 0.0f;
    g_cam_state.forward_y = 0.0f;
    g_cam_state.proj_tan_half = 0.46630766f;
    g_cam_state.proj_aspect = 16.0f / 9.0f;
    g_cam_state.proj_valid = false;
    memset(g_cam_state.pose_ring, 0, sizeof g_cam_state.pose_ring);
    g_cam_state.pose_ring_next = 0;
    pthread_mutex_unlock(&g_cam_state_mu);
}
