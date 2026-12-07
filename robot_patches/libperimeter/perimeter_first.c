#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <string.h>
#include <stdint.h>
#include <math.h>
#include <time.h>
#include <unistd.h>
#include <dlfcn.h>
#include <pthread.h>

/*
 * libperimeter.so - Live LiDAR + Bumper 195mm Wall-Follower (Ozmo 930 1.9.9)
 *
 * Uses live 360-deg LiDAR (pRobotLdsPic) + virtual bump memory as the primary
 * tight wall-hugger (195mm from center, ~1.8cm from bumper) so newly cleared
 * walls are swept immediately regardless of stale saved maps.
 * Uses room_map (map_getGridMapRoomArrayFresh) ONLY as an open-doorway fence
 * (adjacent room marks >200 when LiDAR sees open space) and out-of-map guard.
 */

#define LOG_FILE         "/tmp/perimeter_first.log"
#define SILENT_GOTO_FILE "/tmp/silent_goto"
#define UNDERERG_LIB     "/usr/lib/libUnderErg.so"
#define ECOVACS_LIB      "/usr/lib/libEcovacs.so"
#define ERGODIC_PLUGIN   "/usr/lib/medusa/plug_medusa_plugin_task_ergodic.so"

/* Verified 1.9.9 plug_medusa_plugin_task_ergodic.so offsets */
#define OFF_ZIGZAG_TEST_INIT   0x2fc08U
#define OFF_GO_AHEAD_AT_END    0x41660U
#define OFF_FOLLOW_WALL_AT_END 0x417a8U
#define OFF_STATE_FN_PTR       0x5ff2cU

/* Verified pAdapterDeebot_9 & pRobotLdsPic offsets (libUnderErg.so) */
#define OFF_BUMP_ANY   0x000c
#define OFF_BUMP_LEFT  0x000e
#define OFF_BUMP_RIGHT 0x000f
#define OFF_POSE_X     0x2c08
#define OFF_POSE_Y     0x2c0c
#define OFF_POSE_THETA 0x2c10
#define OFF_LDS_PTS    0x0a28
#define OFF_LDS_COUNT  0x2be8

/* Tuning */
#define ROOM_MAX_MS        300000ULL
#define TARGET_WALL_MM      185.0f   /* ~0.8cm from 177mm bumper (tight side-brush sweep) */
#define FRONT_CLEAR_MM      192.0f   /* Tuck deep into corners/object bases before turning left */
#define FRONT_RESUME_MM     212.0f   /* Tight hysteresis so Mode 4 doesn't over-rotate away */
#define WALL_LOST_MM        340.0f   /* Right distance above which we wrap around an outer corner */
#define DOORWAY_GATE_MM     500.0f   /* Only apply room_map doorway fence when LiDAR >= 500mm */
#define MAX_BUMP_PTS        48
#define CRUMB_STEP_MM       300.0f
#define MAX_CRUMBS          512
#define CRUMB_MIN_GAP       8
#define CLOSE_DIST_MM       420.0f
#define CLOSE_HEAD_RAD      0.65f
#define CLOSE_MIN_SPAN_MM  1000.0f
#define CYCLE_ANGLE_RAD     3.49f    /* +/-200 deg */

typedef void  (*void_fn)(void);
typedef void  (*speed_fn)(float l, float r);
typedef int   (*int_void_fn)(void);
typedef int   (*int_int_fn)(int i);
typedef float (*ratio_fn)(int mark, int radius, void *map);
typedef void  (*btrace_fn)(float w, int dir);
typedef void *(*map_fn)(void);
typedef void *(*tlist_fn)(void);
typedef void  (*loc_fn)(float x, float y, float th, void *list, int type, int water, int dur, uint32_t clk);

typedef struct { float x, y, th, turn; } Crumb;
typedef struct { float x, y; } BumpPt;

static void_fn     real_zz_init, real_fw_end, real_fw_init, real_end_init, real_end_succ, real_common;
static speed_fn    real_speed, real_speed_bt;
static int_void_fn real_cur_room, real_end_room, real_clean_type, real_dock, real_water;
static int_int_fn  real_room_seq;
static ratio_fn    real_ratio;
static btrace_fn   real_btrace;
static map_fn      real_grid_map, real_room_map;
static tlist_fn    real_tlist;
static loc_fn      real_loc;
static uint32_t   *p_clk;
static void      **pp_adp, **pp_lds;
static void      (**pp_state)(void);

static pthread_mutex_t g_log_mtx = PTHREAD_MUTEX_INITIALIZER;
static int      g_ready = 0, g_active = 0;
static int      g_room_idx = -1, g_room_mark = -1, g_last_room = -1;
static uint64_t g_done_mask = 0, g_t_room = 0, g_t_diag = 0, g_t_act = 0, g_t_bump = 0;

/* Modes: 0=seek_wall, 1=follow_pd, 2=bump_back, 3=bump_turn, 4=front_turn, 5=esc_back, 6=esc_turn */
static int      g_mode = 0;
static float    g_act_th0 = 0.0f, g_seek_ang = 0.0f, g_wrap_turn = 0.0f, g_wrap_dist = 0.0f;
static float    g_lx = 0.0f, g_ly = 0.0f, g_lth = 0.0f;
static float    g_turn_acc = 0.0f, g_dist_mm = 0.0f, g_last_c_mm = 0.0f;
static int      g_crumbs_n = 0, g_match_n = 0, g_match_idx[3] = { -1, -1, -1 }, g_escapes = 0;
static Crumb    g_crumbs[MAX_CRUMBS];
static BumpPt   g_bumps[MAX_BUMP_PTS];
static int      g_bumps_n = 0, g_bumps_wr = 0;

void followWallAtEnd(void);

static uint64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000ULL);
}

static void p_log(const char *fmt, ...) {
    pthread_mutex_lock(&g_log_mtx);
    FILE *f = fopen(LOG_FILE, "a");
    if (f) {
        va_list ap;
        va_start(ap, fmt);
        vfprintf(f, fmt, ap);
        va_end(ap);
        fclose(f);
    }
    pthread_mutex_unlock(&g_log_mtx);
}

static int is_medusa(void) {
    static int c = -1;
    if (c >= 0) return c;
    char b[256] = {0};
    ssize_t n = readlink("/proc/self/exe", b, sizeof(b) - 1);
    c = (n > 0 && strstr(b, "medusa") && !strstr(b, ".sh")) ? 1 : 0;
    return c;
}

static float wrap_pi(float a) {
    while (a >  3.14159265f) a -= 6.2831853f;
    while (a < -3.14159265f) a += 6.2831853f;
    return a;
}

static float clampf(float v, float lo, float hi) {
    return (v < lo) ? lo : ((v > hi) ? hi : v);
}

static void set_speed(float l, float r) {
    if (real_speed_bt) real_speed_bt(l, r);
    else if (real_speed) real_speed(l, r);
}

static int read_pose_bump(float *x, float *y, float *th, int *bump) {
    if (!pp_adp || !*pp_adp) return 0;
    const uint8_t *p = (const uint8_t *)(*pp_adp);
    float px = *(const float *)(p + OFF_POSE_X);
    float py = *(const float *)(p + OFF_POSE_Y);
    float pt = *(const float *)(p + OFF_POSE_THETA);
    if (!isfinite(px) || !isfinite(py) || !isfinite(pt)) return 0;
    if (fabsf(px) > 0.001f && fabsf(px) <= 50.0f && fabsf(py) <= 50.0f) {
        px *= 1000.0f;
        py *= 1000.0f;
    }
    if (x) *x = px;
    if (y) *y = py;
    if (th) *th = pt;
    if (bump) *bump = p[OFF_BUMP_ANY] ? 1 : 0;
    return 1;
}

static void record_bump_pt(float x_mm, float y_mm, float th_rad) {
    float ang_off = 0.0f;
    if (pp_adp && *pp_adp) {
        const uint8_t *p = (const uint8_t *)(*pp_adp);
        uint8_t bl = p[OFF_BUMP_LEFT], br = p[OFF_BUMP_RIGHT];
        if (br && !bl) ang_off = -0.60f;
        else if (bl && !br) ang_off = 0.60f;
    }
    float bx = x_mm + 185.0f * cosf(th_rad + ang_off);
    float by = y_mm + 185.0f * sinf(th_rad + ang_off);
    for (int i = 0; i < g_bumps_n; i++) {
        if (hypotf(bx - g_bumps[i].x, by - g_bumps[i].y) < 70.0f) return;
    }
    g_bumps[g_bumps_wr] = (BumpPt){ bx, by };
    g_bumps_wr = (g_bumps_wr + 1) % MAX_BUMP_PTS;
    if (g_bumps_n < MAX_BUMP_PTS) g_bumps_n++;
}

/*
 * Live 4-sector rangefinder:
 *   1. Live LiDAR (pRobotLdsPic) + virtual bump memory (g_bumps) are primary.
 *   2. room_map is consulted ONLY as an open-doorway fence (adjacent room mark >200
 *      and != g_room_mark) in sectors where live LiDAR sees open space (>= 500mm),
 *      so stale obstacles in the saved map never pull the robot off real walls.
 */
static void scan_sectors(float x_mm, float y_mm, float th_rad,
                         float *d_front, float *d_fr, float *d_right, float *d_br) {
    float f = 9999.0f, fr = 9999.0f, r = 9999.0f, br = 9999.0f;

    const uint8_t *lds = (pp_lds && *pp_lds) ? (const uint8_t *)(*pp_lds) : NULL;
    if (lds) {
        int n = *(const int32_t *)(lds + OFF_LDS_COUNT);
        if (n < 0) n = 0;
        if (n > 400) n = 400;
        for (int i = 0; i < n; i++) {
            const uint8_t *pt = lds + OFF_LDS_PTS + i * 24;
            float ang = *(const float *)(pt + 0x04);
            float dist = *(const float *)(pt + 0x08);
            if (!isfinite(ang) || !isfinite(dist) || dist < 60.0f || dist > 2000.0f) continue;
            float deg = wrap_pi(ang) * 57.2957795f;
            if (deg >= -22.0f && deg <= 22.0f)        { if (dist < f)  f  = dist; }
            else if (deg >= -65.0f && deg <= -45.0f)  { if (dist < fr) fr = dist; }
            else if (deg >= -100.0f && deg <= -80.0f) { if (dist < r)  r  = dist; }
            else if (deg >= -135.0f && deg <= -115.0f){ if (dist < br) br = dist; }
        }
    }

    /* Live LiDAR only (virtual bump memory disabled so lifted carpet lips don't become fake walls) */

    /* Doorway-only room_map fence: fires only on adjacent room IDs when live LiDAR is open */
    const int32_t *rmap = (real_room_map && g_room_mark > 200) ? (const int32_t *)real_room_map() : NULL;
    if (rmap && (f >= DOORWAY_GATE_MM || fr >= DOORWAY_GATE_MM ||
                 r >= DOORWAY_GATE_MM || br >= DOORWAY_GATE_MM)) {
        static const int degs[11] = { -130, -120, -95, -90, -85, -60, -50, -20, 0, 20, 28 };
        float df = 9999.0f, dfr = 9999.0f, dr = 9999.0f, dbr = 9999.0f;
        for (int a = 0; a < 11; a++) {
            float ca = cosf(th_rad + (float)degs[a] * 0.0174533f);
            float sa = sinf(th_rad + (float)degs[a] * 0.0174533f);
            float hit = 9999.0f;
            for (float dist = 150.0f; dist <= 600.0f; dist += 25.0f) {
                int gx = (int)floorf((x_mm + ca * dist) / 50.0f + 400.0f);
                int gy = (int)floorf((y_mm + sa * dist) / 50.0f + 400.0f);
                if (gx < 0 || gx >= 800 || gy < 0 || gy >= 800) { hit = dist; break; }
                int32_t cell = rmap[gx * 800 + gy];
                if (cell > 200 && cell != g_room_mark) { hit = dist; break; }
            }
            int d = degs[a];
            if (d >= -28 && d <= 28)        { if (hit < df)  df  = hit; }
            else if (d >= -65 && d <= -45)  { if (hit < dfr) dfr = hit; }
            else if (d >= -100 && d <= -80) { if (hit < dr)  dr  = hit; }
            else if (d >= -135 && d <= -115){ if (hit < dbr) dbr = hit; }
        }
        if (f  >= DOORWAY_GATE_MM && df  < f)  f  = df;
        if (fr >= DOORWAY_GATE_MM && dfr < fr) fr = dfr;
        if (r  >= DOORWAY_GATE_MM && dr  < r)  r  = dr;
        if (br >= DOORWAY_GATE_MM && dbr < br) br = dbr;
    }

    *d_front = f;
    *d_fr    = fr;
    *d_right = r;
    *d_br    = br;
}

/* Find nearest real wall from live 360-deg LiDAR (world angle), falling back to room_map if clear */
static int find_nearest_wall_angle(float x_mm, float y_mm, float th_rad,
                                   float *out_ang, float *out_dist) {
    const uint8_t *lds = (pp_lds && *pp_lds) ? (const uint8_t *)(*pp_lds) : NULL;
    if (lds) {
        int n = *(const int32_t *)(lds + OFF_LDS_COUNT);
        if (n < 0) n = 0;
        if (n > 400) n = 400;
        float best_d = 9999.0f, best_a = 0.0f;
        for (int i = 0; i < n; i++) {
            const uint8_t *pt = lds + OFF_LDS_PTS + i * 24;
            float ang = *(const float *)(pt + 0x04);
            float dist = *(const float *)(pt + 0x08);
            if (!isfinite(ang) || !isfinite(dist) || dist < 120.0f || dist > 3500.0f) continue;
            if (dist < best_d) { best_d = dist; best_a = ang; }
        }
        if (best_d < 3500.0f) {
            if (out_ang)  *out_ang  = wrap_pi(th_rad + best_a);
            if (out_dist) *out_dist = best_d;
            return 1;
        }
    }

    const int32_t *rmap = (real_room_map && g_room_mark > 200) ? (const int32_t *)real_room_map() : NULL;
    if (!rmap) return 0;
    int rx = (int)floorf(x_mm / 50.0f + 400.0f);
    int ry = (int)floorf(y_mm / 50.0f + 400.0f);
    int best_d2 = 1 << 30, bx = -1, by = -1;
    for (int dx = -60; dx <= 60; dx += 2) {
        int gx = rx + dx;
        if (gx < 0 || gx >= 800) continue;
        const int32_t *row = rmap + gx * 800;
        for (int dy = -60; dy <= 60; dy += 2) {
            int gy = ry + dy;
            if (gy < 0 || gy >= 800 || row[gy] != g_room_mark) {
                int d2 = dx * dx + dy * dy;
                if (d2 > 4 && d2 < best_d2) { best_d2 = d2; bx = gx; by = gy; }
            }
        }
    }
    if (bx < 0) return 0;
    float wx = ((float)bx - 400.0f) * 50.0f + 25.0f;
    float wy = ((float)by - 400.0f) * 50.0f + 25.0f;
    if (out_ang)  *out_ang  = atan2f(wy - y_mm, wx - x_mm);
    if (out_dist) *out_dist = hypotf(wx - x_mm, wy - y_mm);
    return 1;
}

/* Prefer forward-right (-115..+35 deg) wall on lost-wall bailout so we don't snap back to the wall we just left */
static int find_fwd_right_wall_angle(float x_mm, float y_mm, float th_rad,
                                     float *out_ang, float *out_dist) {
    const uint8_t *lds = (pp_lds && *pp_lds) ? (const uint8_t *)(*pp_lds) : NULL;
    if (lds) {
        int n = *(const int32_t *)(lds + OFF_LDS_COUNT);
        if (n < 0) n = 0;
        if (n > 400) n = 400;
        float best_d = 9999.0f, best_a = 0.0f;
        for (int i = 0; i < n; i++) {
            const uint8_t *pt = lds + OFF_LDS_PTS + i * 24;
            float ang = *(const float *)(pt + 0x04);
            float dist = *(const float *)(pt + 0x08);
            if (!isfinite(ang) || !isfinite(dist) || dist < 120.0f || dist > 3500.0f) continue;
            float deg = wrap_pi(ang) * 57.2957795f;
            if (deg < -115.0f || deg > 35.0f) continue;
            if (dist < best_d) { best_d = dist; best_a = ang; }
        }
        if (best_d < 3500.0f) {
            if (out_ang)  *out_ang  = wrap_pi(th_rad + best_a);
            if (out_dist) *out_dist = best_d;
            return 1;
        }
    }
    return find_nearest_wall_angle(x_mm, y_mm, th_rad, out_ang, out_dist);
}

static void init_syms(void) {
    if (g_ready) return;
    void *hu = dlopen(UNDERERG_LIB, RTLD_NOLOAD | RTLD_NOW);
    if (!hu) hu = dlopen(UNDERERG_LIB, RTLD_NOW);
    if (hu) {
        real_speed    = (speed_fn)dlsym(hu, "adjustSpeed");
        real_speed_bt = (speed_fn)dlsym(hu, "adjustSpeedInBT");
        real_dock     = (int_void_fn)dlsym(hu, "_alert_isFrontDectDockVirtual");
        real_water    = (int_void_fn)dlsym(hu, "_alert_isHasWaterBox");
        real_grid_map = (map_fn)dlsym(hu, "map_getGridMap");
        real_room_map = (map_fn)dlsym(hu, "map_getGridMapRoomArrayFresh");
        real_tlist    = (tlist_fn)dlsym(hu, "pAdpMdsToDr9GetZigzagTraceList");
        p_clk         = (uint32_t *)dlsym(hu, "Clock20ms");
        pp_adp        = (void **)dlsym(hu, "pAdapterDeebot_9");
        pp_lds        = (void **)dlsym(hu, "pRobotLdsPic");
    }
    void *he = dlopen(ECOVACS_LIB, RTLD_NOLOAD | RTLD_NOW);
    if (!he) he = dlopen(ECOVACS_LIB, RTLD_NOW);
    real_loc = (loc_fn)dlsym(he ? he : RTLD_DEFAULT, "addLocationWithDuration");
    if (!real_loc) real_loc = (loc_fn)dlsym(RTLD_DEFAULT, "addLocationWithDuration");

    void *hp = dlopen(ERGODIC_PLUGIN, RTLD_NOLOAD | RTLD_NOW);
    if (hp) {
        real_zz_init    = (void_fn)dlsym(hp, "zigzagTestInit");
        void_fn ga      = (void_fn)dlsym(hp, "goAheadAtEnd");
        real_fw_end     = (void_fn)dlsym(hp, "followWallAtEnd");
        real_fw_init    = (void_fn)dlsym(hp, "followWallAtEndInit");
        real_end_init   = (void_fn)dlsym(hp, "erg_ergodicEndInit");
        real_end_succ   = (void_fn)dlsym(hp, "erg_ergodicEndInitSuccess");
        real_common     = (void_fn)dlsym(hp, "erg_ergodicTaskCommonHandler");
        real_cur_room   = (int_void_fn)dlsym(hp, "rma_getCurVisitRoomInd");
        real_end_room   = (int_void_fn)dlsym(hp, "rma_getEndVisitRoomInd");
        real_room_seq   = (int_int_fn)dlsym(hp, "rma_getVisitRoomSeqByIndex");
        real_clean_type = (int_void_fn)dlsym(hp, "erg_getCleanType");
        real_ratio      = (ratio_fn)dlsym(hp, "aroundTargetMarkRatio");
        real_btrace     = (btrace_fn)dlsym(hp, "erg_updateBoundarySideTraceByCurrentLocation");
        if (real_zz_init && ga && real_fw_end) {
            uintptr_t base = (((uintptr_t)real_zz_init) & ~1U) - OFF_ZIGZAG_TEST_INIT;
            if (((((uintptr_t)ga) & ~1U) - base) == OFF_GO_AHEAD_AT_END &&
                ((((uintptr_t)real_fw_end) & ~1U) - base) == OFF_FOLLOW_WALL_AT_END) {
                pp_state = (void (**)(void))(base + OFF_STATE_FN_PTR);
            }
        }
    }
    if (!real_zz_init)  real_zz_init  = (void_fn)dlsym(RTLD_NEXT, "zigzagTestInit");
    if (!real_fw_end)   real_fw_end   = (void_fn)dlsym(RTLD_NEXT, "followWallAtEnd");
    if (!real_fw_init)  real_fw_init  = (void_fn)dlsym(RTLD_NEXT, "followWallAtEndInit");
    if (!real_end_init) real_end_init = (void_fn)dlsym(RTLD_NEXT, "erg_ergodicEndInit");
    if (!real_end_succ) real_end_succ = (void_fn)dlsym(RTLD_NEXT, "erg_ergodicEndInitSuccess");
    if (!real_common)   real_common   = (void_fn)dlsym(RTLD_NEXT, "erg_ergodicTaskCommonHandler");
    p_log("[PERIMETER] Live LiDAR 195mm PD + Doorway-Fence init OK (statePtr=%p)\n", (void *)pp_state);
    g_ready = 1;
}

static void trace_pt(int dur) {
    float x, y, th;
    void **s = (real_tlist && real_loc) ? (void **)real_tlist() : NULL;
    if (!s || !*s || !read_pose_bump(&x, &y, &th, NULL)) return;
    real_loc(x, y, th, *s, 0xe, real_water ? real_water() : 0, dur,
             p_clk ? *p_clk : (uint32_t)(now_ms() / 20ULL));
}

static void to_zigzag(const char *why) {
    trace_pt(0);
    p_log("[PERIMETER] Room %d -> zigzag (%s, dist=%.2fm, turn=%.2frad, crumbs=%d, esc=%d, dur=%llums)\n",
          g_room_idx, why, g_dist_mm * 0.001f, g_turn_acc, g_crumbs_n, g_escapes,
          (unsigned long long)(g_t_room ? now_ms() - g_t_room : 0));
    if (g_room_idx >= 0 && g_room_idx < 64) g_done_mask |= (1ULL << g_room_idx);
    g_active = 0;
    if (real_speed) real_speed(0.0f, 0.0f);
    if (real_zz_init) real_zz_init();
}

static void reset_crumbs(float x, float y, float th) {
    g_lx = x; g_ly = y; g_lth = th;
    g_turn_acc = 0.0f; g_dist_mm = 0.0f; g_last_c_mm = 0.0f;
    g_crumbs_n = 0; g_match_n = 0; g_wrap_turn = 0.0f; g_wrap_dist = 0.0f;
    g_crumbs[g_crumbs_n++] = (Crumb){ x, y, th, 0.0f };
}

static int check_loop(float x, float y, float th) {
    if (g_crumbs_n < CRUMB_MIN_GAP + 2) return 0;
    int hit = -1;
    for (int i = 0; i < g_crumbs_n - CRUMB_MIN_GAP; i++) {
        if (hypotf(x - g_crumbs[i].x, y - g_crumbs[i].y) <= CLOSE_DIST_MM &&
            fabsf(wrap_pi(th - g_crumbs[i].th)) <= CLOSE_HEAD_RAD) {
            hit = i;
            break;
        }
    }
    if (hit < 0) return 0;

    if (g_match_n == 0) {
        g_match_idx[0] = hit; g_match_n = 1;
    } else {
        int prev = g_match_idx[g_match_n - 1];
        if (hit > prev && (hit - prev) <= 4) {
            if (g_match_n < 3) g_match_idx[g_match_n++] = hit;
            else { g_match_idx[0] = g_match_idx[1]; g_match_idx[1] = g_match_idx[2]; g_match_idx[2] = hit; }
        } else if (hit < prev - 5) {
            g_match_idx[0] = hit; g_match_n = 1;
        }
    }
    if (g_match_n < 2 && !(hit <= 3 && g_crumbs_n >= 16)) return 0;

    float ang = g_turn_acc - g_crumbs[hit].turn;
    float minx = x, maxx = x, miny = y, maxy = y;
    for (int i = hit; i < g_crumbs_n; i++) {
        if (g_crumbs[i].x < minx) minx = g_crumbs[i].x;
        if (g_crumbs[i].x > maxx) maxx = g_crumbs[i].x;
        if (g_crumbs[i].y < miny) miny = g_crumbs[i].y;
        if (g_crumbs[i].y > maxy) maxy = g_crumbs[i].y;
    }
    if (ang >= CYCLE_ANGLE_RAD) {
        if ((maxx - minx) >= CLOSE_MIN_SPAN_MM && (maxy - miny) >= CLOSE_MIN_SPAN_MM) return 1;
        g_match_n = 0;
        return 0;
    }
    if (ang <= -CYCLE_ANGLE_RAD) return 2;
    return 0;
}

void zigzagTestInit(void) {
    init_syms();
    if (!real_zz_init) return;
    if (!is_medusa() || !pp_state || !real_speed || !real_cur_room || !real_end_room) {
        real_zz_init(); return;
    }
    if (access(SILENT_GOTO_FILE, F_OK) == 0) { real_zz_init(); return; }
    int ct = real_clean_type ? real_clean_type() : 2;
    if (ct != 1 && ct != 2) { real_zz_init(); return; }
    int cur = real_cur_room(), end = real_end_room();
    if (cur < g_last_room) g_done_mask = 0;
    g_last_room = cur;
    if (cur < 0 || cur >= 64 || cur >= end || (g_done_mask & (1ULL << cur))) { real_zz_init(); return; }

    real_zz_init();
    float x = 0.0f, y = 0.0f, th = 0.0f;
    if (!read_pose_bump(&x, &y, &th, NULL)) return;

    uint64_t t = now_ms();
    int seq = real_room_seq ? real_room_seq(cur) : -1;
    g_active = 1; g_escapes = 0; g_bumps_n = 0; g_bumps_wr = 0; g_t_bump = 0;
    g_room_idx = cur; g_room_mark = (seq >= 0) ? seq + 200 : -1;
    g_t_room = t; g_t_diag = t; g_t_act = t;
    reset_crumbs(x, y, th);

    float wang = th, wdist = 0.0f;
    if (find_nearest_wall_angle(x, y, th, &wang, &wdist) && wdist > 300.0f) {
        g_mode = 0; g_seek_ang = wang;
    } else {
        g_mode = 1;
    }

    *pp_state = followWallAtEnd;
    trace_pt(0);
    p_log("[PERIMETER] Start live-PD room %d (mark=%d) at (%.0f,%.0f)mm wall=%.0fmm mode=%d\n",
          g_room_idx, g_room_mark, x, y, wdist, g_mode);
}

void followWallAtEnd(void) {
    init_syms();
    if (!g_active) { if (real_fw_end) real_fw_end(); return; }

    uint64_t t = now_ms();
    if (t - g_t_room >= ROOM_MAX_MS) { to_zigzag("timeout"); return; }

    float x = g_lx, y = g_ly, th = g_lth;
    int bump = 0;
    if (!read_pose_bump(&x, &y, &th, &bump)) { set_speed(0.0f, 0.0f); return; }

    void *rm = real_room_map ? real_room_map() : NULL;
    void *gm = real_grid_map ? real_grid_map() : NULL;
    if (real_ratio && rm && real_ratio(200, 4, rm) >= 0.70f) { to_zigzag("out_of_map"); return; }
    int vwall = (real_ratio && gm && real_ratio(0xc1, 2, gm) >= 0.18f) ? 1 : 0;
    int dock  = (real_dock && real_dock()) ? 1 : 0;

    float d_f, d_fr, d_r, d_br;
    scan_sectors(x, y, th, &d_f, &d_fr, &d_r, &d_br);

    /* Mode 0: Drive straight to nearest live-LiDAR wall */
    if (g_mode == 0) {
        if (bump || d_f < FRONT_CLEAR_MM || d_r < 280.0f || vwall || dock ||
            t - g_t_act >= 9000ULL) {
            if (g_crumbs_n <= 2) reset_crumbs(x, y, th);
            else {
                g_lx = x; g_ly = y; g_lth = th;
                g_last_c_mm = g_dist_mm; g_wrap_turn = 0.0f; g_wrap_dist = 0.0f;
            }
            if (bump) {
                g_mode = 2; g_t_act = t; g_t_bump = t;
            } else if (d_f < FRONT_CLEAR_MM) {
                g_mode = 4; g_t_act = t; g_act_th0 = th;
            } else {
                g_mode = 1;
            }
            p_log("[PERIMETER] Room %d wall acquired at (%.0f,%.0f)mm f=%.0f r=%.0f -> mode=%d\n",
                  g_room_idx, x, y, d_f, d_r, g_mode);
        } else {
            float err = wrap_pi(g_seek_ang - th);
            if (fabsf(err) > 0.30f) {
                float s = (err > 0.0f) ? 8.0f : -8.0f;
                set_speed(-s, s);
            } else {
                set_speed(13.0f, 13.0f);
            }
            trace_pt(0x50);
            return;
        }
    }

    /* Update path distance, signed turn, and breadcrumbs */
    float step = hypotf(x - g_lx, y - g_ly);
    float dth  = wrap_pi(th - g_lth);
    if (step < 500.0f) g_dist_mm += step;
    g_turn_acc += dth;
    g_lx = x; g_ly = y; g_lth = th;

    if (g_dist_mm - g_last_c_mm >= CRUMB_STEP_MM && g_crumbs_n < MAX_CRUMBS) {
        g_crumbs[g_crumbs_n++] = (Crumb){ x, y, th, g_turn_acc };
        g_last_c_mm = g_dist_mm;
    }

    /* Loop closure & CW island escape */
    int loop = check_loop(x, y, th);
    if (loop == 1) { to_zigzag("cycle_region_success"); return; }
    if (g_mode != 5 && g_mode != 6 && (loop == 2 || (g_turn_acc <= -5.50f && g_crumbs_n < 12))) {
        g_escapes++;
        g_mode = 5; g_t_act = t;
        p_log("[PERIMETER] Room %d island escape #%d at (%.0f,%.0f)mm turn=%.2f\n",
              g_room_idx, g_escapes, x, y, g_turn_acc);
    }

    float cmd_l = 0.0f, cmd_r = 0.0f;

    if (g_mode == 5) { /* Island escape backup */
        if (t - g_t_act >= 350ULL) { g_mode = 6; g_t_act = t; g_act_th0 = th; }
        cmd_l = -8.0f; cmd_r = -8.0f;
    } else if (g_mode == 6) { /* Island escape left turn -> seek nearest wall */
        if (fabsf(wrap_pi(th - g_act_th0)) >= 1.75f || t - g_t_act >= 1800ULL) {
            float wang = th;
            find_nearest_wall_angle(x, y, th, &wang, NULL);
            g_mode = 0; g_seek_ang = wang; g_t_act = t;
            reset_crumbs(x, y, th);
        }
        cmd_l = -8.0f; cmd_r = 8.0f;
    } else if (g_mode == 2) { /* Short bumper backup (140ms) to stay tight against object */
        if (t - g_t_act >= 140ULL) { g_mode = 3; g_t_act = t; g_act_th0 = th; }
        cmd_l = -7.0f; cmd_r = -7.0f;
    } else if (g_mode == 3) { /* Bumper ~18 deg left nudge */
        if (fabsf(wrap_pi(th - g_act_th0)) >= 0.31f || t - g_t_act >= 550ULL) {
            g_mode = 1;
        }
        cmd_l = -7.0f; cmd_r = 7.0f;
    } else if (g_mode == 4) { /* In-place left pivot to clear front obstacle without swinging wide */
        if (bump) {
            g_mode = 2; g_t_act = t; g_t_bump = t;
            cmd_l = -7.0f; cmd_r = -7.0f;
        } else if (d_f >= FRONT_RESUME_MM ||
                   fabsf(wrap_pi(th - g_act_th0)) >= 1.85f ||
                   t - g_t_act >= 1800ULL) {
            g_mode = 1; g_wrap_turn = 0.0f; g_wrap_dist = 0.0f;
            cmd_l = 8.0f; cmd_r = 8.0f;
        } else {
            cmd_l = -7.0f; cmd_r = 7.0f;
        }
    } else { /* Mode 1: Direct live-LiDAR 185mm PD right-hand wall hugger */
        if (bump) {
            g_mode = 2; g_t_act = t; g_t_bump = t;
            cmd_l = -7.0f; cmd_r = -7.0f;
        } else if (d_f < FRONT_CLEAR_MM) {
            g_mode = 4; g_t_act = t; g_act_th0 = th;
            cmd_l = -7.0f; cmd_r = 7.0f;
        } else if (d_r < WALL_LOST_MM) {
            g_wrap_turn = 0.0f; g_wrap_dist = 0.0f;
            float dist_err = clampf((TARGET_WALL_MM - d_r) / 80.0f, -1.0f, 1.0f);
            float ang_err  = 0.0f;
            if (d_fr < 550.0f && d_br < 550.0f) {
                ang_err = clampf((d_br - d_fr) / 140.0f, -1.0f, 1.0f);
            } else if (d_fr >= 420.0f && d_br < 320.0f) {
                /* Front-right just cleared the end of an object: start curving right early */
                ang_err = -0.75f;
            }
            float steer = clampf(4.8f * dist_err + 2.0f * ang_err, -6.2f, 6.2f);
            cmd_l = 9.0f - steer;
            cmd_r = 9.0f + steer;
        } else {
            /* Tight corner pivot (8.5, -0.5) ONLY when a visible corner is right behind us
             * (d_br < 350mm); don't count that pivot toward open-floor lost-wall bailout.
             * In true open space (d_br >= 350mm), arc gently and bail after 125 deg or 900mm. */
            if (d_br < 350.0f) {
                g_wrap_turn = 0.0f; g_wrap_dist = 0.0f;
                cmd_l = 8.5f; cmd_r = -0.5f;
            } else {
                g_wrap_turn += -dth;
                if (step < 500.0f) g_wrap_dist += step;
                if (g_wrap_turn > 2.20f || g_wrap_dist > 900.0f) {
                    float wang = th;
                    if (find_fwd_right_wall_angle(x, y, th, &wang, NULL)) {
                        p_log("[PERIMETER] Room %d lost wall (wrap=%.2frad/%.0fmm) -> seek nearest wall\n",
                              g_room_idx, g_wrap_turn, g_wrap_dist);
                        g_mode = 0; g_seek_ang = wang; g_t_act = t; g_wrap_turn = 0.0f; g_wrap_dist = 0.0f;
                    }
                }
                if (g_t_bump && (t - g_t_bump) < 1500ULL) {
                    cmd_l = 11.0f; cmd_r = 6.5f;
                } else {
                    cmd_l = 11.0f; cmd_r = 4.0f;
                }
            }
        }
    }

    if (t - g_t_diag >= 10000ULL) {
        g_t_diag = t;
        int fi  = (d_f  > 999.0f) ? 999 : (int)d_f;
        int fri = (d_fr > 999.0f) ? 999 : (int)d_fr;
        int ri  = (d_r  > 999.0f) ? 999 : (int)d_r;
        int bri = (d_br > 999.0f) ? 999 : (int)d_br;
        p_log("[PERIMETER] Room %d m=%d pos=(%.0f,%.0f) dist=%.2fm turn=%.2f f=%d fr=%d r=%d br=%d cmd=(%.1f,%.1f) c=%d\n",
              g_room_idx, g_mode, x, y, g_dist_mm * 0.001f, g_turn_acc, fi, fri, ri, bri, cmd_l, cmd_r, g_crumbs_n);
    }

    set_speed(cmd_l, cmd_r);
    if (real_btrace) real_btrace(2.0f, 1);
    trace_pt(0x50);
}

void erg_ergodicTaskCommonHandler(void) {
    init_syms();
    if (g_active && pp_state) {
        float x = g_lx, y = g_ly, th = g_lth;
        float d_f = 9999.0f, d_fr = 9999.0f, d_r = 9999.0f, d_br = 9999.0f;
        g_mode = 1;
        if (read_pose_bump(&x, &y, &th, NULL)) {
            scan_sectors(x, y, th, &d_f, &d_fr, &d_r, &d_br);
            if (d_r >= WALL_LOST_MM) {
                float wang = th;
                if (find_nearest_wall_angle(x, y, th, &wang, NULL)) {
                    g_mode = 0; g_seek_ang = wang; g_t_act = now_ms();
                }
            }
        }
        p_log("[PERIMETER] Room %d reclaimed from stock zigzag (r=%.0f -> mode=%d)\n",
              g_room_idx, d_r > 999.0f ? 999.0f : d_r, g_mode);
        *pp_state = followWallAtEnd;
        followWallAtEnd();
        return;
    }
    if (real_common) real_common();
}

void followWallAtEndInit(void) { init_syms(); g_active = 0; if (real_fw_init) real_fw_init(); }
void erg_ergodicEndInit(void) { init_syms(); g_active = 0; g_done_mask = 0; if (real_end_init) real_end_init(); }
void erg_ergodicEndInitSuccess(void) { init_syms(); g_active = 0; g_done_mask = 0; if (real_end_succ) real_end_succ(); }
