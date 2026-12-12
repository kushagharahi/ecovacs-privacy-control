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
 * libldsbump.so - OZMO 930 LiDAR Turret Microswitch (LDSBump) One-Shot & Anti-Infinite-Reverse Guard
 *
 * Problem Solved:
 *   The top LiDAR turret cap floats on microswitches (MCU OnOff type 0 bit 0x20 -> BUMP bits 0x30
 *   -> pAdapterDeebot_9[0x11] / _alert_isLdsBump). When dust, hair, or cap binding causes that
 *   switch to stick closed (or chatter under brush vibration) in open floor:
 *     1. returnBackByBumpType4Erg (0x2181c, case 4) reverses straight back at (-15,-15) for 300mm/4s.
 *     2. bumpStuckCheckAndHandle (0x2119c) sees *bumpsignal latched at 1 and enters dtp_DeTrapInit.
 *     3. dtp_DeTrap Stage 3 (FUN_0001e27c at 0x1e27c) resets backTime = Clock20ms on every 20ms tick
 *        while pAdapterDeebot_9[0x0c] != 0 and commands adjustSpeed(-10,-10) forever; every 1000mm
 *        of open-floor reverse (FUN_0001bb64 at 0x1bb64) exits DeTrap and immediately re-triggers the
 *        entire reverse cycle until StandStill (isStandStillError = 1) aborts the cleaning task.
 *     4. MdsDealWithOnOffMsg (0x2b078) also leaves bytes [1..3] of its 4-byte stack BUMP payload
 *        uninitialized while downstream consumers dereference *(uint32_t *).
 *
 * Interception Mechanism:
 *   - Edge-triggers LDSBump as a bounded one-shot pulse (<= 1500ms and <= 200mm displacement):
 *     * Genuine low-clearance overhang (couch/bed rail at 7.5-10.2cm height): robot backs straight
 *       out cleanly (~20cm), physical switch releases, and the contact cell is reported to
 *       libdirectpath's A* heat-map so it avoids re-wedging under the overhang.
 *     * Sticky or jammed turret switch: once 1500ms or 200mm elapses with the switch still asserted,
 *       auto-masks LDSBump (bits 0x30 / pAdapterDeebot_9[0x11] / alert_elem+0x28 / task_elem+0xac)
 *       to 0 across all medusa consumers while preserving normal front left/right bumper operation,
 *       preventing infinite reverse loops and StandStill task aborts.
 *     * Re-arms only after the physical switch opens cleanly for >= 800ms (plus 2500ms re-fire
 *       cooldown and rapid vibration-chatter suppression).
 */

#define LOG_FILE        "/tmp/lds_bump.log"
#define MMI_PERIPH_LIB  "/usr/lib/medusa/plug_mmi_periph.so"
#define ERGODIC_PLUGIN  "/usr/lib/medusa/plug_medusa_plugin_task_ergodic.so"
#define UNDERERG_LIB    "/usr/lib/libUnderErg.so"

/* One-shot & anti-chatter thresholds */
#define LDSBUMP_MAX_HOLD_MS          1500ULL   /* Max duration a single turret press can command reverse */
#define LDSBUMP_MAX_BACK_MM          200.0f    /* Max displacement (20cm) needed to clear a real overhang */
#define LDSBUMP_RELEASE_DEBOUNCE_MS  800ULL    /* Switch must stay open >= 800ms before re-arming */
#define LDSBUMP_COOLDOWN_MS          2500ULL   /* Minimum interval after pulse end before next trigger */
#define LDSBUMP_CHATTER_WIN_MS       20000ULL  /* Window for detecting vibration switch chatter */
#define LDSBUMP_CHATTER_MUTE_MS      20000ULL  /* Mute duration when >= 4 rapid edges chatter in window */
#define LDSBUMP_CHATTER_CLEAR_MS     8000ULL   /* Clean open rest time that clears chatter lockout early */

/* Verified offsets */
#define OFF_ADP_BUMP_ARR    0x000c  /* pAdapterDeebot_9 + 0x0c: [0]=any, [1..4]=front L/R, [5]=LDSBump */
#define OFF_ADP_POSE_X      0x2c08  /* float x_mm */
#define OFF_ADP_POSE_Y      0x2c0c  /* float y_mm */
#define OFF_ALERT_BUMP_MASK 0x0028  /* MdsMmiAlertSystem + 0x28: cached uint32_t BUMP bitmask */
#define OFF_TASK_BUMP_MASK  0x00ac  /* Ergodic task elem + 0xac: cached uint32_t BUMP bitmask */

/* MCU OnOff & internal BUMP bitmasks */
#define ONOFF_BIT_FRONT_L   0x01U
#define ONOFF_BIT_FRONT_R   0x02U
#define ONOFF_BIT_LDS_BUMP  0x20U
#define BUMP_MASK_FRONT_L   0x03U
#define BUMP_MASK_FRONT_R   0x0cU
#define BUMP_MASK_LDS       0x30U

typedef uint32_t (*MdsDealWithOnOffMsg_fn)(void *elem, uint8_t msg_type, uint8_t val);
typedef void     (*mdsDealWithRobotBumpSignal_fn)(uint8_t *bump_arr, uint8_t *bits);
typedef void     (*mdsDealWithAlertMsg_fn)(void *alert_elem, uint32_t *req);
typedef int      (*MdsTaskUpdateAdapterParameters_fn)(void *task_elem, int full_sync);
typedef uint32_t (*MDSElemCastMsg_fn)(void *elem, const char *msg_type, void *payload);
typedef int      (*coord2idx_fn)(float v_m);
typedef void     (*nav_record_stuck_cell_fn)(int gx, int gy, uint8_t weight);

static MdsDealWithOnOffMsg_fn            real_MdsDealWithOnOffMsg            = NULL;
static mdsDealWithRobotBumpSignal_fn     real_mdsDealWithRobotBumpSignal     = NULL;
static mdsDealWithAlertMsg_fn            real_mdsDealWithAlertMsg            = NULL;
static MdsTaskUpdateAdapterParameters_fn real_MdsTaskUpdateAdapterParameters = NULL;
static MDSElemCastMsg_fn                 fn_MDSElemCastMsg                   = NULL;
static coord2idx_fn                      real_x2idx02                        = NULL;
static coord2idx_fn                      real_y2idx02                        = NULL;
static nav_record_stuck_cell_fn          fn_nav_record_stuck_cell            = NULL;
static void                            **pp_adapter_deebot9                  = NULL;

static void *g_mmi_handle      = NULL;
static void *g_ergodic_handle  = NULL;
static void *g_undererg_handle = NULL;

static pthread_mutex_t g_log_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_sym_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_lds_mutex = PTHREAD_MUTEX_INITIALIZER;

/* Runtime LDSBump state machine (protected by g_lds_mutex) */
static uint8_t *g_bump_arr              = NULL;
static int      g_raw_lds               = 0;
static int      g_lds_pulse_active      = 0;
static int      g_lds_masked            = 0;
static int      g_lds_was_stuck         = 0;
static int      g_lds_have_anchor       = 0;
static float    g_lds_anchor_x          = 0.0f;
static float    g_lds_anchor_y          = 0.0f;
static int      g_lds_anchor_gx         = -1;
static int      g_lds_anchor_gy         = -1;
static uint64_t g_lds_press_ms          = 0;
static uint64_t g_lds_release_ms        = 0;
static uint64_t g_lds_last_end_ms       = 0;
static uint64_t g_chatter_mute_until_ms = 0;
static uint64_t g_last_suppress_log_ms  = 0;
static uint64_t g_edge_ts[4]            = {0, 0, 0, 0};
static int      g_edge_wr               = 0;
static int      g_edge_cnt              = 0;

static uint64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000ULL);
}

static void log_lds(const char *fmt, ...) {
    pthread_mutex_lock(&g_log_mutex);
    FILE *f = fopen(LOG_FILE, "a");
    if (f) {
        va_list ap;
        va_start(ap, fmt);
        vfprintf(f, fmt, ap);
        va_end(ap);
        fclose(f);
    }
    pthread_mutex_unlock(&g_log_mutex);
}

static int is_medusa_process(void) {
    static int cached = -1;
    if (cached != -1) return cached;

    char buf[256] = {0};
    ssize_t len = readlink("/proc/self/exe", buf, sizeof(buf) - 1);
    if (len > 0) {
        buf[len] = '\0';
        if (strstr(buf, "medusa") != NULL && strstr(buf, ".sh") == NULL) {
            cached = 1;
            return 1;
        }
    }
    FILE *f = fopen("/proc/self/cmdline", "r");
    if (f) {
        size_t n = fread(buf, 1, sizeof(buf) - 1, f);
        fclose(f);
        if (n > 0) {
            buf[n] = '\0';
            if (strstr(buf, "medusa") != NULL && strstr(buf, ".sh") == NULL) {
                cached = 1;
                return 1;
            }
        }
    }
    cached = 0;
    return 0;
}

static void *resolve_plugin_sym(void **cache, const char *lib_path, const char *name, const void *self_fn) {
    pthread_mutex_lock(&g_sym_mutex);
    if (cache && !*cache && lib_path) {
        *cache = dlopen(lib_path, RTLD_NOLOAD | RTLD_NOW);
        if (!*cache) *cache = dlopen(lib_path, RTLD_NOW);
    }
    void *sym = (cache && *cache) ? dlsym(*cache, name) : NULL;
    if (!sym || sym == self_fn) {
        sym = dlsym(RTLD_NEXT, name);
    }
    if (sym == self_fn) {
        sym = NULL;
    }
    pthread_mutex_unlock(&g_sym_mutex);
    return sym;
}

static void ensure_undererg_syms(void) {
    if (pp_adapter_deebot9) return;
    pthread_mutex_lock(&g_sym_mutex);
    if (!g_undererg_handle) {
        g_undererg_handle = dlopen(UNDERERG_LIB, RTLD_NOLOAD | RTLD_NOW);
    }
    if (g_undererg_handle) {
        if (!pp_adapter_deebot9)
            pp_adapter_deebot9 = (void **)dlsym(g_undererg_handle, "pAdapterDeebot_9");
        if (!real_x2idx02)
            real_x2idx02 = (coord2idx_fn)dlsym(g_undererg_handle, "x2idx02");
        if (!real_y2idx02)
            real_y2idx02 = (coord2idx_fn)dlsym(g_undererg_handle, "y2idx02");
    }
    pthread_mutex_unlock(&g_sym_mutex);
}

static uint8_t *get_bump_array_locked(void) {
    if (g_bump_arr) return g_bump_arr;
    ensure_undererg_syms();
    if (pp_adapter_deebot9 && *pp_adapter_deebot9) {
        g_bump_arr = (uint8_t *)(*pp_adapter_deebot9) + OFF_ADP_BUMP_ARR;
        return g_bump_arr;
    }
    return NULL;
}

static void mm_to_grid400(float x_mm, float y_mm, int *out_gx, int *out_gy) {
    ensure_undererg_syms();
    float xm = x_mm * 0.001f;
    float ym = y_mm * 0.001f;
    if (out_gx) *out_gx = real_x2idx02 ? real_x2idx02(xm) : (int)floorf(xm * 10.0f + 200.0f);
    if (out_gy) *out_gy = real_y2idx02 ? real_y2idx02(ym) : (int)floorf(ym * 10.0f + 200.0f);
}

static int read_pose_locked(float *out_x, float *out_y, int *out_gx, int *out_gy) {
    uint8_t *b = get_bump_array_locked();
    if (!b) return 0;
    const uint8_t *adp = b - OFF_ADP_BUMP_ARR;
    float px = *(const float *)(adp + OFF_ADP_POSE_X);
    float py = *(const float *)(adp + OFF_ADP_POSE_Y);
    if (!isfinite(px) || !isfinite(py)) return 0;
    if (fabsf(px) > 0.001f && fabsf(px) <= 50.0f && fabsf(py) <= 50.0f) {
        px *= 1000.0f;
        py *= 1000.0f;
    }
    if (out_x) *out_x = px;
    if (out_y) *out_y = py;
    if (out_gx || out_gy) mm_to_grid400(px, py, out_gx, out_gy);
    return 1;
}

static void clear_lds_in_adapter_locked(void) {
    uint8_t *b = get_bump_array_locked();
    if (!b) return;
    b[5] = 0;
    b[0] = (b[1] || b[2] || b[3] || b[4]) ? 1 : 0;
}

static void report_low_overhang_heat(int gx, int gy, uint8_t weight) {
    if (gx < 0 || gx >= 400 || gy < 0 || gy >= 400) return;
    if (!fn_nav_record_stuck_cell) {
        pthread_mutex_lock(&g_sym_mutex);
        if (!fn_nav_record_stuck_cell) {
            fn_nav_record_stuck_cell = (nav_record_stuck_cell_fn)dlsym(RTLD_DEFAULT, "nav_record_stuck_cell");
        }
        pthread_mutex_unlock(&g_sym_mutex);
    }
    if (fn_nav_record_stuck_cell) {
        fn_nav_record_stuck_cell(gx, gy, weight);
    }
}

/* Check whether an active one-shot LDSBump pulse has reached its 1500ms / 200mm cap (caller holds g_lds_mutex). */
static int check_pulse_expiry_locked(uint64_t t, float *out_x, float *out_y,
                                     uint64_t *out_elapsed, float *out_moved) {
    if (!g_lds_pulse_active) return 0;

    float px = 0.0f, py = 0.0f;
    int gx = -1, gy = -1;
    int have_pose = read_pose_locked(&px, &py, &gx, &gy);
    if (have_pose && !g_lds_have_anchor) {
        g_lds_have_anchor = 1;
        g_lds_anchor_x    = px;
        g_lds_anchor_y    = py;
        g_lds_anchor_gx   = gx;
        g_lds_anchor_gy   = gy;
    }

    uint64_t elapsed = (t >= g_lds_press_ms) ? (t - g_lds_press_ms) : 0;
    float moved = (have_pose && g_lds_have_anchor)
                  ? hypotf(px - g_lds_anchor_x, py - g_lds_anchor_y)
                  : 0.0f;

    if (elapsed >= LDSBUMP_MAX_HOLD_MS || moved >= LDSBUMP_MAX_BACK_MM) {
        g_lds_pulse_active = 0;
        g_lds_masked       = 1;
        g_lds_was_stuck    = 1;
        g_lds_last_end_ms  = t;
        clear_lds_in_adapter_locked();

        if (out_x)       *out_x       = have_pose ? px : g_lds_anchor_x;
        if (out_y)       *out_y       = have_pose ? py : g_lds_anchor_y;
        if (out_elapsed) *out_elapsed = elapsed;
        if (out_moved)   *out_moved   = moved;
        return 1;
    }
    return 0;
}

/*
 * 1. Primary MCU OnOff Switch Interceptor (plug_mmi_periph.so MdsDealWithOnOffMsg, 0x2b078)
 *    - Fixes stock uninitialized 4-byte local_c BUMP payload bug.
 *    - Allows genuine 0 -> 1 turret hits for <= 1.5s / <= 200mm while filtering sticky or chattering switches.
 */
uint32_t MdsDealWithOnOffMsg(void *elem, uint8_t msg_type, uint8_t val) {
    if (!real_MdsDealWithOnOffMsg) {
        real_MdsDealWithOnOffMsg = (MdsDealWithOnOffMsg_fn)resolve_plugin_sym(
            &g_mmi_handle, MMI_PERIPH_LIB, "MdsDealWithOnOffMsg", (const void *)MdsDealWithOnOffMsg);
    }
    if (!is_medusa_process() || msg_type != 0) {
        return real_MdsDealWithOnOffMsg ? real_MdsDealWithOnOffMsg(elem, msg_type, val) : 0;
    }

    if (!fn_MDSElemCastMsg) {
        pthread_mutex_lock(&g_sym_mutex);
        if (!fn_MDSElemCastMsg) {
            fn_MDSElemCastMsg = (MDSElemCastMsg_fn)dlsym(RTLD_DEFAULT, "MDSElemCastMsg");
            if (!fn_MDSElemCastMsg) {
                fn_MDSElemCastMsg = (MDSElemCastMsg_fn)dlsym(RTLD_NEXT, "MDSElemCastMsg");
            }
        }
        pthread_mutex_unlock(&g_sym_mutex);
    }

    uint64_t t = now_ms();
    int raw_lds = (val & ONOFF_BIT_LDS_BUMP) ? 1 : 0;

    int log_kind = 0; /* 1=pressed, 2=released_clean, 3=released_stuck, 4=suppressed, 5=auto_masked, 6=chatter_lock */
    float lx = 0.0f, ly = 0.0f, lmoved = 0.0f;
    uint64_t lelapsed = 0, lrel = 0, lend = 0;
    int heat_gx = -1, heat_gy = -1;
    uint32_t bump_bits = 0;

    pthread_mutex_lock(&g_lds_mutex);

    if (!raw_lds) {
        if (g_raw_lds) {
            uint64_t held_ms  = (g_lds_press_ms > 0 && t >= g_lds_press_ms) ? (t - g_lds_press_ms) : 0;
            int was_stuck     = g_lds_was_stuck;
            int was_active    = g_lds_pulse_active;
            int agx           = g_lds_anchor_gx;
            int agy           = g_lds_anchor_gy;

            g_raw_lds          = 0;
            g_lds_pulse_active = 0;
            g_lds_masked       = 0;
            g_lds_was_stuck    = 0;
            g_lds_release_ms   = t;
            if (was_active) {
                g_lds_last_end_ms = t;
            }

            lelapsed = held_ms;
            if (was_stuck) {
                log_kind = 3;
            } else if (was_active) {
                log_kind = 2;
                heat_gx  = agx;
                heat_gy  = agy;
            }
        }
    } else {
        if (!g_raw_lds) {
            /* 0 -> 1 edge on physical LDS turret switch */
            g_raw_lds = 1;

            /* Clear chatter lockout early if switch rested open cleanly for >= 8s */
            if (g_chatter_mute_until_ms > 0 && g_lds_release_ms > 0 &&
                (t - g_lds_release_ms) >= LDSBUMP_CHATTER_CLEAR_MS) {
                g_chatter_mute_until_ms = 0;
                g_edge_cnt = 0;
            }

            /* Record edge timestamp for vibration-chatter detection */
            g_edge_ts[g_edge_wr] = t;
            g_edge_wr = (g_edge_wr + 1) % 4;
            if (g_edge_cnt < 4) g_edge_cnt++;
            int newly_chattered = 0;
            if (g_edge_cnt == 4) {
                uint64_t oldest = g_edge_ts[g_edge_wr]; /* oldest of 4 */
                if (t >= oldest && (t - oldest) <= LDSBUMP_CHATTER_WIN_MS) {
                    g_chatter_mute_until_ms = t + LDSBUMP_CHATTER_MUTE_MS;
                    newly_chattered = 1;
                }
            }

            uint64_t since_rel = (g_lds_release_ms > 0 && t >= g_lds_release_ms) ? (t - g_lds_release_ms) : 999999ULL;
            uint64_t since_end = (g_lds_last_end_ms > 0 && t >= g_lds_last_end_ms) ? (t - g_lds_last_end_ms) : 999999ULL;

            if (newly_chattered ||
                (g_chatter_mute_until_ms > t) ||
                since_rel < LDSBUMP_RELEASE_DEBOUNCE_MS ||
                since_end < LDSBUMP_COOLDOWN_MS) {
                g_lds_pulse_active = 0;
                g_lds_masked       = 1;
                g_lds_was_stuck    = 1;
                clear_lds_in_adapter_locked();

                if (newly_chattered) {
                    log_kind = 6;
                } else if (g_last_suppress_log_ms == 0 || (t - g_last_suppress_log_ms) >= 3000ULL) {
                    g_last_suppress_log_ms = t;
                    log_kind = 4;
                    lrel = since_rel;
                    lend = since_end;
                }
            } else {
                float px = 0.0f, py = 0.0f;
                int gx = -1, gy = -1;
                int have_pose = read_pose_locked(&px, &py, &gx, &gy);

                g_lds_press_ms     = t;
                g_lds_have_anchor  = have_pose;
                g_lds_anchor_x     = px;
                g_lds_anchor_y     = py;
                g_lds_anchor_gx    = gx;
                g_lds_anchor_gy    = gy;
                g_lds_pulse_active = 1;
                g_lds_masked       = 0;
                g_lds_was_stuck    = 0;

                lx = px;
                ly = py;
                log_kind = 1;
            }
        } else if (check_pulse_expiry_locked(t, &lx, &ly, &lelapsed, &lmoved)) {
            log_kind = 5;
        }
    }

    if (val & ONOFF_BIT_FRONT_L) bump_bits |= BUMP_MASK_FRONT_L;
    if (val & ONOFF_BIT_FRONT_R) bump_bits |= BUMP_MASK_FRONT_R;
    if (raw_lds && g_lds_pulse_active && !g_lds_masked) {
        bump_bits |= BUMP_MASK_LDS;
    }

    pthread_mutex_unlock(&g_lds_mutex);

    if (log_kind == 1) {
        log_lds("[LDS-BUMP] Turret switch pressed at (%.0f,%.0f)mm -> allowing <=%llums / <=%.0fmm backup\n",
                lx, ly, (unsigned long long)LDSBUMP_MAX_HOLD_MS, LDSBUMP_MAX_BACK_MM);
    } else if (log_kind == 2) {
        log_lds("[LDS-BUMP] Overhang cleared cleanly in %llums -> marking low-clearance cell (%d,%d)\n",
                (unsigned long long)lelapsed, heat_gx, heat_gy);
        report_low_overhang_heat(heat_gx, heat_gy, 3);
    } else if (log_kind == 3) {
        log_lds("[LDS-BUMP] Stuck turret microswitch physically released after %llums\n",
                (unsigned long long)lelapsed);
    } else if (log_kind == 4) {
        log_lds("[LDS-BUMP] Suppressed turret bounce/re-fire (since_release=%llums, since_end=%llums)\n",
                (unsigned long long)lrel, (unsigned long long)lend);
    } else if (log_kind == 5) {
        log_lds("[LDS-BUMP] Auto-masked stuck turret switch after %llums / %.0fmm at (%.0f,%.0f)mm\n",
                (unsigned long long)lelapsed, lmoved, lx, ly);
    } else if (log_kind == 6) {
        log_lds("[LDS-BUMP] Vibration chatter detected (>=4 turret edges in %llus) -> muting LDSBump for %llus\n",
                (unsigned long long)(LDSBUMP_CHATTER_WIN_MS / 1000ULL),
                (unsigned long long)(LDSBUMP_CHATTER_MUTE_MS / 1000ULL));
    }

    if (fn_MDSElemCastMsg) {
        return fn_MDSElemCastMsg(elem, "BUMP", &bump_bits);
    }
    return real_MdsDealWithOnOffMsg ? real_MdsDealWithOnOffMsg(elem, msg_type, (uint8_t)(bump_bits ? val : (val & ~ONOFF_BIT_LDS_BUMP))) : 0;
}

/*
 * 2. Adapter Bump Array Hook (plug_mmi_periph.so mdsDealWithRobotBumpSignal, 0x2d6a0)
 *    Captures live pAdapterDeebot_9+0x0c pointer and strips masked 0x30 turret bits.
 */
void mdsDealWithRobotBumpSignal(uint8_t *bump_arr, uint8_t *bits) {
    if (!real_mdsDealWithRobotBumpSignal) {
        real_mdsDealWithRobotBumpSignal = (mdsDealWithRobotBumpSignal_fn)resolve_plugin_sym(
            &g_mmi_handle, MMI_PERIPH_LIB, "mdsDealWithRobotBumpSignal", (const void *)mdsDealWithRobotBumpSignal);
    }
    if (!real_mdsDealWithRobotBumpSignal) return;

    if (!is_medusa_process() || !bits) {
        real_mdsDealWithRobotBumpSignal(bump_arr, bits);
        return;
    }

    uint8_t filtered[4] = { bits[0], 0, 0, 0 };
    pthread_mutex_lock(&g_lds_mutex);
    if (bump_arr) {
        g_bump_arr = bump_arr;
    }
    if (g_lds_masked || !g_lds_pulse_active) {
        filtered[0] = (uint8_t)(filtered[0] & ~BUMP_MASK_LDS);
    }
    pthread_mutex_unlock(&g_lds_mutex);

    real_mdsDealWithRobotBumpSignal(bump_arr, filtered);
}

/*
 * 3. Continuous 20ms Alert Polling Hook (plug_mmi_periph.so mdsDealWithAlertMsg, 0x2c118)
 *    Runs every 20ms tick during cleaning AND return-to-dock, so a jammed turret switch
 *    auto-masks right at 1500ms / 200mm even when the MCU sends zero further OnOff packets.
 */
void mdsDealWithAlertMsg(void *alert_elem, uint32_t *req) {
    if (!real_mdsDealWithAlertMsg) {
        real_mdsDealWithAlertMsg = (mdsDealWithAlertMsg_fn)resolve_plugin_sym(
            &g_mmi_handle, MMI_PERIPH_LIB, "mdsDealWithAlertMsg", (const void *)mdsDealWithAlertMsg);
    }
    if (!real_mdsDealWithAlertMsg) return;

    if (!is_medusa_process()) {
        real_mdsDealWithAlertMsg(alert_elem, req);
        return;
    }

    uint64_t t = now_ms();
    int expired = 0, prelatched = 0, masked_now = 0;
    float lx = 0.0f, ly = 0.0f, lmoved = 0.0f;
    uint64_t lelapsed = 0;

    pthread_mutex_lock(&g_lds_mutex);

    uint8_t *b = get_bump_array_locked();
    uint32_t *alert_bump_p = alert_elem ? (uint32_t *)((uint8_t *)alert_elem + OFF_ALERT_BUMP_MASK) : NULL;

    /* Catch turret switch already latched prior to task start / missed boot edge */
    int hw_asserted = ((b && b[5] != 0) || (alert_bump_p && (*alert_bump_p & BUMP_MASK_LDS) != 0));
    if (hw_asserted && !g_raw_lds && !g_lds_pulse_active && !g_lds_masked) {
        float px = 0.0f, py = 0.0f;
        int gx = -1, gy = -1;
        int have_pose = read_pose_locked(&px, &py, &gx, &gy);
        g_raw_lds          = 1;
        g_lds_press_ms     = t;
        g_lds_have_anchor  = have_pose;
        g_lds_anchor_x     = px;
        g_lds_anchor_y     = py;
        g_lds_anchor_gx    = gx;
        g_lds_anchor_gy    = gy;
        g_lds_pulse_active = 1;
        g_lds_was_stuck    = 0;
        lx = px;
        ly = py;
        prelatched = 1;
    }

    if (check_pulse_expiry_locked(t, &lx, &ly, &lelapsed, &lmoved)) {
        expired = 1;
    }

    masked_now = (g_lds_masked || !g_lds_pulse_active);
    if (masked_now) {
        if (alert_bump_p) {
            *alert_bump_p &= ~BUMP_MASK_LDS;
        }
        if (g_lds_masked) {
            clear_lds_in_adapter_locked();
        }
    }

    pthread_mutex_unlock(&g_lds_mutex);

    if (prelatched) {
        log_lds("[LDS-BUMP] Pre-latched turret switch detected at (%.0f,%.0f)mm -> starting %llums / %.0fmm timer\n",
                lx, ly, (unsigned long long)LDSBUMP_MAX_HOLD_MS, LDSBUMP_MAX_BACK_MM);
    }
    if (expired) {
        log_lds("[LDS-BUMP] Auto-masked stuck turret switch after %llums / %.0fmm at (%.0f,%.0f)mm — stopping infinite reverse!\n",
                (unsigned long long)lelapsed, lmoved, lx, ly);
    }

    real_mdsDealWithAlertMsg(alert_elem, req);

    if (masked_now && req && req[0] == 0 && req[1] != 0) {
        *(uint32_t *)(uintptr_t)req[1] = 0;
    }
}

/*
 * 4. Ergodic Task Sync Hook (plug_medusa_plugin_task_ergodic.so MdsTaskUpdateAdapterParameters, 0x20134)
 *    Clears cached BUMP bits 0x30 in task_elem + 0xac whenever LDSBump is masked.
 */
int MdsTaskUpdateAdapterParameters(void *task_elem, int full_sync) {
    if (!real_MdsTaskUpdateAdapterParameters) {
        real_MdsTaskUpdateAdapterParameters = (MdsTaskUpdateAdapterParameters_fn)resolve_plugin_sym(
            &g_ergodic_handle, ERGODIC_PLUGIN, "MdsTaskUpdateAdapterParameters",
            (const void *)MdsTaskUpdateAdapterParameters);
    }
    if (!real_MdsTaskUpdateAdapterParameters) return 0;

    if (!is_medusa_process()) {
        return real_MdsTaskUpdateAdapterParameters(task_elem, full_sync);
    }

    pthread_mutex_lock(&g_lds_mutex);
    int masked_before = g_lds_masked;
    pthread_mutex_unlock(&g_lds_mutex);

    if (masked_before && task_elem) {
        *(uint32_t *)((uint8_t *)task_elem + OFF_TASK_BUMP_MASK) &= ~BUMP_MASK_LDS;
    }

    int ret = real_MdsTaskUpdateAdapterParameters(task_elem, full_sync);

    pthread_mutex_lock(&g_lds_mutex);
    int masked_after = g_lds_masked;
    if (masked_after) {
        clear_lds_in_adapter_locked();
    }
    pthread_mutex_unlock(&g_lds_mutex);

    if (masked_after && task_elem) {
        *(uint32_t *)((uint8_t *)task_elem + OFF_TASK_BUMP_MASK) &= ~BUMP_MASK_LDS;
    }

    return ret;
}

__attribute__((constructor))
static void lds_bump_guard_init(void) {
    if (is_medusa_process()) {
        log_lds("[LDS-BUMP] Initialized libldsbump (<=%llums / <=%.0fmm one-shot turret guard) in PID %d\n",
                (unsigned long long)LDSBUMP_MAX_HOLD_MS, LDSBUMP_MAX_BACK_MM, getpid());
    }
}
