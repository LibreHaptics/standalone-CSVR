/**
 * LibreHaptics (Loom Engine) Spatial Telemetry & Synthesis Bridge for CSVR
 * File: VrLibreHaptics.cpp (ABI v1.1 + LHFX v1.1)
 *
 * Conforms strictly to LibreHaptics ABI v1.1 spatial & modality contract:
 *   - Transport: Non-blocking POSIX UDP 127.0.0.1:19800 (64B single or N*64B batch, max 8)
 *   - GoldSrc right-handed world (+Z up, yaw=0 -> +X forward, +Y left) projected onto
 *     pure normalized unit torso cylinder (ux, y, uz) without Z flattening or flank duplication
 *   - Calibrated TCS anchors: Head Y=+1.35, Feet Y=-1.25, Arms (+/-1.40, 0.35, 0.25),
 *     Hands (+/-1.80, 0.20, 0.50), Heart (-0.30, 0.65, 0.95), Shoulder (+/-0.68, 0.60, +0.92)
 *   - Explicit EMS modality flags (LH_FLAG_PREFER_EMS vs LH_FLAG_SUPPRESS_EMS) on every packet
 *   - Deterministic FNV-1a 32-bit effect_hash at byte offset 0x3C (unique per distinct effect,
 *     shared across packets belonging to a single batch)
 *   - Zero background threads, zero heap allocations on hot path
 */

#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#define LH_UDP_IMPLEMENTATION
#include "VrLibreHaptics.h"

#include <math.h>
#include <string.h>
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <mutex>

static std::recursive_mutex g_lh_mutex;

#ifndef LH_STANDALONE_TEST
#include "hud.h"
#include "cl_util.h"
#include "const.h"
#include "entity_state.h"
#include "cl_entity.h"
#include "event_api.h"
#include "pmtrace.h"
#include "com_weapons.h"
#include "screenfade.h"
#include "cvardef.h"
#endif

/* ============================================================================
 * Calibrated TCS Anchor Points & GoldSrc Damage Flags (ABI v1.1)
 * ============================================================================ */

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

static const float LH_TCS_ARM_X            =  1.40f;
static const float LH_TCS_ARM_Y            =  0.35f;
static const float LH_TCS_ARM_Z            =  0.25f;
static const float LH_TCS_HAND_X           =  1.80f;
static const float LH_TCS_HAND_Y           =  0.20f;
static const float LH_TCS_HAND_Z           =  0.50f;
static const float LH_TCS_SHOULDER_X       =  0.68f;
static const float LH_TCS_SHOULDER_Y       =  0.60f;
static const float LH_TCS_SHOULDER_FRONT_Z =  0.92f;
static const float LH_TCS_HEAD_Y           =  1.35f;
static const float LH_TCS_FEET_Y           = -1.25f;
static const float LH_TCS_HEART_X          = -0.30f;
static const float LH_TCS_HEART_Y          =  0.65f;
static const float LH_TCS_HEART_Z          =  0.95f;

/* GoldSrc / Counter-Strike 1.6 DMG_* bitmask constants */
#define LH_CS_DMG_GENERIC    0u
#define LH_CS_DMG_CRUSH      (1u << 0)
#define LH_CS_DMG_BULLET     (1u << 1)
#define LH_CS_DMG_SLASH      (1u << 2)
#define LH_CS_DMG_BURN       (1u << 3)
#define LH_CS_DMG_FALL       (1u << 5)
#define LH_CS_DMG_BLAST      (1u << 6)
#define LH_CS_DMG_CLUB       (1u << 7)
#define LH_CS_DMG_SHOCK      (1u << 8)
#define LH_CS_DMG_MORTAR     (1u << 23)
#define LH_CS_DMG_HEGRENADE  (1u << 24) /* CS 1.6 / ReGameDLL DMG_EXPLOSION */

/* ============================================================================
 * Runtime State (main thread only, zero background threads, independent timers)
 * ============================================================================ */

typedef struct {
    bool     initialized;
    bool     debug_logging;

    int      last_health;
    int      last_armor;
    bool     has_helmet;
    int      last_weapon_id;
    bool     is_dead;
    bool     was_stabilised;
    bool     elites_next_left;

    uint64_t last_damage_ms;
    uint64_t last_explosion_damage_ms;
    uint64_t last_fall_damage_ms;
    uint64_t last_kevlar_break_ms;
    uint64_t last_flashbang_ms;
    uint64_t last_explosion_ms;
    uint64_t last_c4_beep_ms;
    uint64_t last_c4_action_ms;
    uint64_t last_flashlight_ms;

    /* Independent pickup / equipment debouncers */
    uint64_t last_buy_ms;
    uint64_t last_pickup_armor_ms;
    uint64_t last_pickup_weapon_ms;
    uint64_t last_pickup_ammo_ms;

    uint64_t last_reload_ms;
    uint64_t last_switch_ms;
    uint64_t last_stabilise_ms;
    uint64_t last_round_start_ms;
    uint64_t last_landing_ms;
    uint64_t last_step_ms;
    uint64_t last_knife_ms;

    /* Global Anti-Tetanus EMS continuous burst tracking (tracks post-decay silence across both arms) */
    uint64_t ems_burst_start_ms;
    uint64_t ems_active_until_ms;
    uint64_t ems_cooldown_until_ms;

    /* Dynamic low-HP heartbeat (lub-dub) */
    uint64_t last_heartbeat_ms;
    uint64_t next_heartbeat_dub_ms;
    float    pending_dub_energy;

    /* ScreenFade flashbang edge tracking */
    float    last_fade_end;
} LH_CSVR_RuntimeState;

static LH_CSVR_RuntimeState g_lh = {};

#ifdef LH_STANDALONE_TEST
static uint64_t g_lh_test_now_ms = 0ULL;

void LH_CSVR_SetTestNowMs(uint64_t now_ms) {
    std::lock_guard<std::recursive_mutex> lh_lock(g_lh_mutex);
    g_lh_test_now_ms = now_ms;
}
#endif

#ifndef LH_STANDALONE_TEST
static cvar_t *g_lh_enable    = NULL;
static cvar_t *g_lh_host      = NULL;
static cvar_t *g_lh_port      = NULL;
static cvar_t *g_lh_intensity = NULL;
static cvar_t *g_lh_heartbeat = NULL;
static cvar_t *g_lh_flashbang = NULL;
static cvar_t *g_lh_footsteps = NULL;
static cvar_t *g_lh_debug     = NULL;

static char g_lh_synced_host[64] = "";
static int  g_lh_synced_port     = 0;
#endif

/* ============================================================================
 * Utility Helpers
 * ============================================================================ */

static inline float lh_clampf(float v, float lo, float hi) {
    if (!isfinite(v)) return lo;
    return (v < lo) ? lo : ((v > hi) ? hi : v);
}

static inline bool lh_vec3_finite(const float v[3]) {
    return (v != NULL) && isfinite(v[0]) && isfinite(v[1]) && isfinite(v[2]);
}

static uint64_t lh_now_ms(void) {
#ifdef LH_STANDALONE_TEST
    if (g_lh_test_now_ms > 0ULL) {
        return g_lh_test_now_ms;
    }
#endif
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000ULL);
}

static int lh_strcasecmp(const char *a, const char *b) {
    if (!a || !b) return (a == b) ? 0 : (a ? 1 : -1);
    while (*a && *b) {
        int ca = tolower((unsigned char)*a++);
        int cb = tolower((unsigned char)*b++);
        if (ca != cb) return ca - cb;
    }
    return tolower((unsigned char)*a) - tolower((unsigned char)*b);
}

static LH_EventPacket lh_make_packet(
    uint8_t  bus_id,
    uint8_t  zone_hint,
    uint16_t flags,
    float    x,
    float    y,
    float    z,
    float    spread,
    float    energy,
    float    sharpness,
    float    base_freq_hz,
    float    freq_glide_hz,
    float    decay_ms,
    uint8_t  wave_shape
) {
    LH_EventPacket pkt;
    memset(&pkt, 0, sizeof(pkt));
    pkt.target_display_time_ns = 0;
    pkt.sequence_id            = 0;
    pkt.bus_id                 = bus_id;
    pkt.payload_type           = (uint8_t)LH_PAYLOAD_PARAMETRIC;
    pkt.zone_hint              = zone_hint;
    pkt.flags                  = flags;
    pkt.entry_pos[0]           = lh_clampf(x, -2.0f, 2.0f);
    pkt.entry_pos[1]           = lh_clampf(y, -2.0f, 2.0f);
    pkt.entry_pos[2]           = lh_clampf(z, -2.0f, 2.0f);
    pkt.spread_radius          = lh_clampf(spread, 0.01f, 2.50f);

    pkt.payload.synth.energy           = lh_clampf(energy, 0.0f, 2.0f);
    pkt.payload.synth.attack_sharpness = lh_clampf(sharpness, 0.0f, 1.0f);
    pkt.payload.synth.base_freq_hz     = lh_clampf(base_freq_hz, 5.0f, 500.0f);
    pkt.payload.synth.freq_glide_hz    = lh_clampf(freq_glide_hz, -450.0f, 450.0f);
    pkt.payload.synth.decay_ms         = lh_clampf(decay_ms, 10.0f, 2000.0f);
    pkt.payload.synth.wave_shape       = wave_shape;
    pkt.payload.synth.effect_hash      = 0u;
    return pkt;
}

static void lh_log_debug(const char *tag, const LH_EventPacket *pkt) {
    if (!g_lh.debug_logging || !pkt) return;
#ifndef LH_STANDALONE_TEST
    if (gEngfuncs.Con_Printf) {
        gEngfuncs.Con_Printf(
            "[LH] %s hash=0x%08X bus=%u zone=%u flags=0x%04X pos=(%.2f,%.2f,%.2f) spread=%.2f E=%.2f sharp=%.2f f=%.0fHz d=%.0fms\n",
            tag ? tag : "(null)",
            (unsigned)pkt->payload.synth.effect_hash,
            (unsigned)pkt->bus_id,
            (unsigned)pkt->zone_hint,
            (unsigned)pkt->flags,
            pkt->entry_pos[0], pkt->entry_pos[1], pkt->entry_pos[2],
            pkt->spread_radius,
            pkt->payload.synth.energy,
            pkt->payload.synth.attack_sharpness,
            pkt->payload.synth.base_freq_hz,
            pkt->payload.synth.decay_ms
        );
    }
#else
    (void)tag;
#endif
}

static bool lh_emit_one(const char *tag, const LH_EventPacket *pkt) {
    if (!pkt) return false;
    LH_EventPacket stamped = *pkt;
    if (stamped.payload_type == (uint8_t)LH_PAYLOAD_PARAMETRIC &&
        (stamped.flags & (uint16_t)LH_FLAG_PENETRATION) == 0u &&
        stamped.payload.synth.effect_hash == 0u &&
        tag && tag[0]) {
        stamped.payload.synth.effect_hash = lh_fnv1a_hash(tag);
    }
    lh_log_debug(tag, &stamped);
    return lh_udp_send(&stamped);
}

static bool lh_emit_batch(const char *tag, const LH_EventPacket *pkts, size_t count) {
    if (!pkts || count == 0) return false;
    uint32_t tag_hash = (tag && tag[0]) ? lh_fnv1a_hash(tag) : 0u;
    if (tag_hash == 0u) {
        lh_log_debug(tag, &pkts[0]);
        return lh_udp_send_batch(pkts, count);
    }

    bool all_ok = true;
    size_t offset = 0;
    while (offset < count) {
        size_t chunk = count - offset;
        if (chunk > LH_UDP_MAX_BATCH_PACKETS) {
            chunk = LH_UDP_MAX_BATCH_PACKETS;
        }
        LH_EventPacket stamped[LH_UDP_MAX_BATCH_PACKETS];
        for (size_t i = 0; i < chunk; ++i) {
            stamped[i] = pkts[offset + i];
            if (stamped[i].payload_type == (uint8_t)LH_PAYLOAD_PARAMETRIC &&
                (stamped[i].flags & (uint16_t)LH_FLAG_PENETRATION) == 0u &&
                stamped[i].payload.synth.effect_hash == 0u) {
                stamped[i].payload.synth.effect_hash = tag_hash;
            }
        }
        if (offset == 0) {
            lh_log_debug(tag, &stamped[0]);
        }
        if (!lh_udp_send_batch(stamped, chunk)) {
            all_ok = false;
        }
        offset += chunk;
    }
    return all_ok;
}

/* ============================================================================
 * Spatial Projection: GoldSrc 3D (+Z Up, +X Fwd, +Y Left) -> LibreHaptics TCS
 * ============================================================================ */

LH_CSVR_TcsHitPoint LH_CSVR_ProjectWorldDelta(
    float dx,
    float dy,
    float dz,
    float torso_yaw_deg,
    bool  has_exact_height
) {
    std::lock_guard<std::recursive_mutex> lh_lock(g_lh_mutex);
    LH_CSVR_TcsHitPoint out;
    memset(&out, 0, sizeof(out));

    if (!isfinite(dx) || !isfinite(dy) || !isfinite(dz) || !isfinite(torso_yaw_deg)) {
        out.x = 0.0f;
        out.y = 0.15f;
        out.z = 1.0f;
        out.zone_hint = (uint8_t)LH_ZONE_TORSO;
        out.is_headshot = false;
        return out;
    }

    float yaw_rad = torso_yaw_deg * (float)(M_PI / 180.0);
    float cos_y = cosf(yaw_rad);
    float sin_y = sinf(yaw_rad);

    /* GoldSrc horizontal basis (+Z up, yaw=0 -> forward=+X, left=+Y):
     *   forward = ( cosYaw,  sinYaw, 0)
     *   left    = (-sinYaw,  cosYaw, 0)
     *   right   = ( sinYaw, -cosYaw, 0)
     */
    float local_forward = dx * cos_y + dy * sin_y;
    float local_right   = dx * sin_y - dy * cos_y;
    float horiz_len     = sqrtf(local_right * local_right + local_forward * local_forward);

    float ux = 0.0f;
    float uz = 1.0f;
    if (horiz_len > 0.01f) {
        ux = local_right / horiz_len;
        uz = local_forward / horiz_len;
    }

    float tcs_y = 0.15f;
    uint8_t zone = (uint8_t)LH_ZONE_TORSO;
    bool headshot = false;

    /* GoldSrc / CS 1.6 standing player: eye ~+17..28u, chest ~+8..10u above origin */
    if (has_exact_height && horiz_len < 160.0f) {
        if (dz > 18.0f) {
            tcs_y = LH_TCS_HEAD_Y;
            zone = (uint8_t)LH_ZONE_HEAD;
            headshot = true;
        } else if (dz < -24.0f) {
            tcs_y = LH_TCS_FEET_Y;
            zone = (uint8_t)LH_ZONE_FEET;
        } else {
            tcs_y = lh_clampf(dz / 20.0f, -0.82f, 0.82f);
        }
    } else {
        float total_dist = sqrtf(horiz_len * horiz_len + dz * dz);
        if (total_dist > 0.01f) {
            float sin_elev = dz / total_dist;
            if (sin_elev > 0.74f) {
                tcs_y = LH_TCS_HEAD_Y;
                zone = (uint8_t)LH_ZONE_HEAD;
                headshot = true;
            } else if (sin_elev < -0.74f) {
                tcs_y = LH_TCS_FEET_Y;
                zone = (uint8_t)LH_ZONE_FEET;
            } else {
                tcs_y = lh_clampf(sin_elev * 1.15f, -0.80f, 0.80f);
            }
        }
    }

    /* Pure normalized unit torso cylinder (ux, y, uz) — no Z flattening or flank duplication */
    float tcs_x = lh_clampf(ux, -1.0f, 1.0f);
    float tcs_z = lh_clampf(uz, -1.0f, 1.0f);

    if (zone == (uint8_t)LH_ZONE_HEAD) {
        tcs_x = lh_clampf(ux * 0.35f, -0.40f, 0.40f);
        tcs_z = lh_clampf(uz * 0.80f, -0.80f, 0.80f);
    } else if (zone == (uint8_t)LH_ZONE_FEET) {
        tcs_x = lh_clampf(ux * 0.30f, -0.35f, 0.35f);
        tcs_z = lh_clampf(uz * 0.40f, -0.45f, 0.45f);
    }

    out.x = tcs_x;
    out.y = tcs_y;
    out.z = tcs_z;
    out.zone_hint = zone;
    out.is_headshot = headshot;
    return out;
}

/* ============================================================================
 * Kevlar Break Helper (unique tag "KevlarBreak", debounced against duplicates)
 * ============================================================================ */

static bool lh_emit_kevlar_break(void) {
    uint64_t now = lh_now_ms();
    if (now - g_lh.last_kevlar_break_ms < 250ULL) {
        return false;
    }
    g_lh.last_kevlar_break_ms = now;

    LH_EventPacket pkt = lh_make_packet(
        (uint8_t)LH_BUS_CRITICAL_IMPACT,
        (uint8_t)LH_ZONE_TORSO,
        (uint16_t)(LH_FLAG_ACTIVE_BRAKING | LH_FLAG_SUPPRESS_EMS),
        0.0f, 0.25f, 1.0f,
        1.15f,
        1.35f,
        0.90f,
        290.0f,
        -165.0f,
        240.0f,
        (uint8_t)LH_WAVE_TRIANGLE
    );
    return lh_emit_one("KevlarBreak", &pkt);
}

/* ============================================================================
 * Damage, Kevlar/Helmet, Headshot, Flashbang & PlayerDeath
 * ============================================================================ */

bool LH_CSVR_ProcessDeath(void) {
    std::lock_guard<std::recursive_mutex> lh_lock(g_lh_mutex);
    if (g_lh.is_dead) {
        return false;
    }
    g_lh.is_dead = true;
    g_lh.last_health = 0;
    g_lh.next_heartbeat_dub_ms = 0;
    g_lh.pending_dub_energy = 0.0f;

    LH_EventPacket pkt = lh_make_packet(
        (uint8_t)LH_BUS_CRITICAL_IMPACT,
        (uint8_t)LH_ZONE_TORSO,
        (uint16_t)(LH_FLAG_BYPASS_LIMITER | LH_FLAG_SUPPRESS_EMS),
        0.0f, 0.15f, 0.0f,
        1.25f,
        1.35f,
        0.48f,
        30.0f,
        -14.0f,
        480.0f,
        (uint8_t)LH_WAVE_SINE
    );
    return lh_emit_one("PlayerDeath", &pkt);
}

bool LH_CSVR_ProcessDamage(
    int          armor_dmg,
    int          health_dmg,
    uint32_t     bits_damage,
    const float  vec_from[3],
    const float  player_origin[3],
    float        view_ofs_z,
    float        torso_yaw_deg,
    int          prev_armor_value,
    int          prev_health_value,
    bool         has_helmet,
    bool         force_headshot
) {
    std::lock_guard<std::recursive_mutex> lh_lock(g_lh_mutex);
    if (g_lh.is_dead) {
        /* Suppress redundant post-mortem damage packets until respawn / RoundStart */
        return false;
    }

    if (armor_dmg < 0) armor_dmg = 0;
    if (health_dmg < 0) health_dmg = 0;
    int total_dmg = armor_dmg + health_dmg;
    if (total_dmg <= 0) {
        return false;
    }

    uint64_t now = lh_now_ms();
    g_lh.last_damage_ms = now;

    /* Project 3D damage origin onto pure TCS unit cylinder */
    LH_CSVR_TcsHitPoint hit;
    hit.x = 0.0f;
    hit.y = 0.18f;
    hit.z = 1.0f;
    hit.zone_hint = (uint8_t)LH_ZONE_TORSO;
    hit.is_headshot = false;

    bool has_vec_from = lh_vec3_finite(vec_from) &&
                        (fabsf(vec_from[0]) > 0.01f || fabsf(vec_from[1]) > 0.01f || fabsf(vec_from[2]) > 0.01f);

    if (has_vec_from && lh_vec3_finite(player_origin)) {
        float chest_z = player_origin[2] + ((view_ofs_z > 4.0f) ? (view_ofs_z * 0.45f) : 9.0f);
        float dx = vec_from[0] - player_origin[0];
        float dy = vec_from[1] - player_origin[1];
        float dz = vec_from[2] - chest_z;
        hit = LH_CSVR_ProjectWorldDelta(dx, dy, dz, torso_yaw_deg, true);
    }

    bool is_fall      = (bits_damage & LH_CS_DMG_FALL) != 0u;
    bool is_explosion = (bits_damage & (LH_CS_DMG_BLAST | LH_CS_DMG_MORTAR | LH_CS_DMG_HEGRENADE)) != 0u;
    bool is_knife     = (bits_damage & (LH_CS_DMG_SLASH | LH_CS_DMG_CLUB)) != 0u;

    /* Headshot override (or vertical elevation headshot) */
    if (!is_fall && !is_explosion && (force_headshot || hit.is_headshot)) {
        hit.is_headshot = true;
        hit.zone_hint = (uint8_t)LH_ZONE_HEAD;
        hit.y = LH_TCS_HEAD_Y;
        hit.x = lh_clampf(hit.x * 0.35f, -0.40f, 0.40f);
        hit.z = lh_clampf(hit.z * 0.80f, -0.80f, 0.80f);
    }

    const char *tag = "DamageBullet";
    float    energy     = lh_clampf(0.32f + (float)total_dmg * 0.015f, 0.36f, 1.35f);
    float    sharpness  = 0.96f;
    float    base_freq  = 190.0f;
    float    glide      = -112.0f;
    float    decay_ms   = 115.0f;
    float    spread     = lh_clampf(0.30f + (float)total_dmg * 0.005f, 0.32f, 0.54f);
    uint8_t  wave       = (uint8_t)LH_WAVE_IMPULSE;
    uint16_t flags      = (uint16_t)LH_FLAG_ACTIVE_BRAKING;
    bool     prefer_ems = false;
    bool     emit_fall_waist = false;
    bool     emit_headshot_collar = false;
    bool     kevlar_modulatable = false;
    bool     is_bullet_hit = false;

    if (is_fall) {
        g_lh.last_fall_damage_ms = now;
        tag = "DamageFall";
        hit.x = 0.0f;
        hit.y = LH_TCS_FEET_Y;
        hit.z = 0.0f;
        hit.zone_hint = (uint8_t)LH_ZONE_FEET;
        hit.is_headshot = false;
        energy    = lh_clampf(0.38f + (float)total_dmg / 32.0f, 0.38f, 1.30f);
        sharpness = 0.55f;
        base_freq = 44.0f;
        glide     = -14.0f;
        decay_ms  = 210.0f;
        spread    = 0.72f;
        wave      = (uint8_t)LH_WAVE_SINE;
        prefer_ems = false;
        emit_fall_waist = true;
    } else if (is_explosion) {
        g_lh.last_explosion_damage_ms = now;
        tag = "DamageExplosion";
        energy    = lh_clampf(0.75f + (float)total_dmg / 60.0f, 0.75f, 1.35f);
        sharpness = 0.38f;
        base_freq = 28.0f;
        glide     = -10.0f;
        decay_ms  = 420.0f;
        spread    = 1.25f;
        wave      = (uint8_t)LH_WAVE_NOISE;
        flags    |= (uint16_t)LH_FLAG_BYPASS_LIMITER;
        prefer_ems = false;
    } else if (hit.is_headshot) {
        tag = "DamageHeadshot";
        flags    |= (uint16_t)LH_FLAG_HEADSHOT;
        if (total_dmg >= 65) {
            flags |= (uint16_t)LH_FLAG_BYPASS_LIMITER;
        }
        energy    = lh_clampf(0.55f + (float)total_dmg * 0.014f, 0.55f, 1.35f);
        sharpness = 0.98f;
        /* Helmet "dink" is brighter & metallic; unarmored headshot is sharper/deeper */
        base_freq = has_helmet ? 280.0f : 235.0f;
        glide     = has_helmet ? -120.0f : -135.0f;
        decay_ms  = has_helmet ? 125.0f : 110.0f;
        spread    = 0.28f;
        wave      = (uint8_t)LH_WAVE_TRIANGLE;
        prefer_ems = false;
        emit_headshot_collar = true;
    } else if (is_knife) {
        tag = "DamageKnife";
        energy    = lh_clampf(0.40f + (float)total_dmg * 0.015f, 0.40f, 1.25f);
        if (total_dmg >= 65) {
            flags |= (uint16_t)LH_FLAG_BYPASS_LIMITER;
        }
        sharpness = 0.94f;
        base_freq = 225.0f;
        glide     = -75.0f;
        decay_ms  = 120.0f;
        spread    = 0.36f;
        wave      = (uint8_t)LH_WAVE_TRIANGLE;
        prefer_ems = false;
        kevlar_modulatable = true;
    } else {
        is_bullet_hit = true;
        tag = "DamageBullet";
        energy    = lh_clampf(0.32f + (float)total_dmg * 0.015f, 0.36f, 1.35f);
        if (total_dmg >= 65) {
            flags |= (uint16_t)LH_FLAG_BYPASS_LIMITER;
        }
        sharpness = 0.96f;
        base_freq = 190.0f;
        glide     = -112.0f;
        decay_ms  = 115.0f;
        spread    = lh_clampf(0.30f + (float)total_dmg * 0.005f, 0.32f, 0.54f);
        wave      = (uint8_t)LH_WAVE_IMPULSE;
        prefer_ems = false;
        kevlar_modulatable = true;
    }

    /* Kevlar absorption modulation: stiffer, broader vest thump */
    bool kevlar_majority = (armor_dmg > 0 && armor_dmg >= health_dmg);
    bool kevlar_full     = (armor_dmg > 0 && health_dmg == 0);
    bool kevlar_shatter  = (armor_dmg > 0 && prev_armor_value > 0 && prev_armor_value <= armor_dmg);

    if (kevlar_modulatable && kevlar_majority) {
        tag       = "DamageKevlar";
        base_freq = lh_clampf(base_freq * 1.28f, 110.0f, 340.0f);
        spread    = lh_clampf(spread * 1.65f, 0.48f, 0.82f);
        decay_ms  = (decay_ms < 130.0f) ? 130.0f : decay_ms;
        sharpness = lh_clampf(sharpness * 0.78f, 0.40f, 0.82f);
        wave      = (uint8_t)LH_WAVE_TRIANGLE;
        if (kevlar_full) {
            prefer_ems = false;
        }
    }

    flags |= (uint16_t)(prefer_ems ? LH_FLAG_PREFER_EMS : LH_FLAG_SUPPRESS_EMS);

    LH_EventPacket batch[2];
    size_t count = 0;

    bool emit_c2_penetration = (is_bullet_hit && has_vec_from && !kevlar_majority &&
                                hit.zone_hint == (uint8_t)LH_ZONE_TORSO &&
                                (total_dmg >= 65 || (total_dmg >= 45 && health_dmg >= 40)));
    if (emit_c2_penetration) {
        float depth = lh_clampf(0.55f + ((float)total_dmg - 45.0f) / 60.0f * 0.45f, 0.55f, 1.0f);
        float exit_energy = lh_clampf(energy * 0.85f, 0.48f, 1.35f);
        float c2_spread = lh_clampf(spread * 0.55f, 0.16f, 0.36f);
        batch[count++] = lh_make_penetration_packet(
            hit.x, hit.y, hit.z,
            -hit.x, 0.0f, -hit.z,
            depth,
            exit_energy,
            c2_spread,
            LH_BUS_CRITICAL_IMPACT,
            LH_ZONE_TORSO,
            flags
        );
    } else {
        batch[count++] = lh_make_packet(
            (uint8_t)LH_BUS_CRITICAL_IMPACT,
            hit.zone_hint,
            flags,
            hit.x, hit.y, hit.z,
            spread,
            energy,
            sharpness,
            base_freq,
            glide,
            decay_ms,
            wave
        );
    }

    if (emit_fall_waist && count < 2) {
        batch[count++] = lh_make_packet(
            (uint8_t)LH_BUS_CRITICAL_IMPACT,
            (uint8_t)LH_ZONE_TORSO,
            (uint16_t)LH_FLAG_SUPPRESS_EMS,
            0.0f, -0.75f, 0.0f,
            0.78f,
            energy * 0.85f,
            0.45f,
            52.0f,
            -15.0f,
            180.0f,
            (uint8_t)LH_WAVE_SINE
        );
    } else if (emit_headshot_collar && count < 2) {
        /* Upper-chest / collarbone shockwave so vest-only players feel a crisp headshot punch */
        batch[count++] = lh_make_packet(
            (uint8_t)LH_BUS_CRITICAL_IMPACT,
            (uint8_t)LH_ZONE_TORSO,
            (uint16_t)(LH_FLAG_ACTIVE_BRAKING | LH_FLAG_SUPPRESS_EMS),
            hit.x, 0.78f, (hit.z < -0.15f) ? -0.92f : 0.92f,
            0.85f,
            lh_clampf(energy * 0.86f, 0.65f, 1.35f),
            0.92f,
            has_helmet ? 210.0f : 165.0f,
            -80.0f,
            140.0f,
            (uint8_t)LH_WAVE_TRIANGLE
        );
    }

    bool sent = lh_emit_batch(tag, batch, count);

    /* Emit KevlarBreak with its OWN dedicated effect_hash if Kevlar shattered */
    if (kevlar_shatter) {
        (void)lh_emit_kevlar_break();
    }

    /* Clean lethal ordering: directional impact -> PlayerDeath (blocking further post-mortem Damage) */
    if (prev_health_value > 0 && health_dmg >= prev_health_value) {
        (void)LH_CSVR_ProcessDeath();
    }

    return sent;
}

bool LH_CSVR_ProcessFlashbang(
    int   r,
    int   g,
    int   b,
    int   alpha,
    float duration_sec,
    float hold_sec,
    bool  flashbang_enabled
) {
    std::lock_guard<std::recursive_mutex> lh_lock(g_lh_mutex);
    if (!flashbang_enabled) {
        return false;
    }

    /* Counter-Strike flashbangs emit bright white ScreenFade (255,255,255, alpha 120..255) */
    if (r < 220 || g < 220 || b < 220 || alpha < 120) {
        return false;
    }

    uint64_t now = lh_now_ms();
    if (now - g_lh.last_flashbang_ms < 450ULL) {
        return false;
    }
    g_lh.last_flashbang_ms = now;

    float alpha_norm = lh_clampf((float)alpha / 255.0f, 0.45f, 1.0f);
    float total_sec  = (isfinite(duration_sec) && duration_sec > 0.0f ? duration_sec : 0.0f) +
                       (isfinite(hold_sec) && hold_sec > 0.0f ? hold_sec : 0.0f);
    float dur_scale  = lh_clampf(0.65f + total_sec * 0.12f, 0.65f, 1.25f);

    LH_EventPacket batch[3];
    /* 1. Concussive head bang on LH_ZONE_HEAD */
    batch[0] = lh_make_packet(
        (uint8_t)LH_BUS_CRITICAL_IMPACT,
        (uint8_t)LH_ZONE_HEAD,
        (uint16_t)(LH_FLAG_HEADSHOT | LH_FLAG_SUPPRESS_EMS),
        0.0f, LH_TCS_HEAD_Y, 0.72f,
        0.55f,
        lh_clampf(0.85f * alpha_norm * dur_scale, 0.42f, 1.28f),
        0.88f,
        92.0f,
        -35.0f,
        lh_clampf(180.0f * dur_scale, 130.0f, 320.0f),
        (uint8_t)LH_WAVE_NOISE
    );
    /* 2. High-pitched ringing resonance on LH_ZONE_HEAD */
    batch[1] = lh_make_packet(
        (uint8_t)LH_BUS_CRITICAL_IMPACT,
        (uint8_t)LH_ZONE_HEAD,
        (uint16_t)(LH_FLAG_HEADSHOT | LH_FLAG_SUPPRESS_EMS),
        0.0f, LH_TCS_HEAD_Y, 0.65f,
        0.48f,
        lh_clampf(0.62f * alpha_norm, 0.30f, 0.88f),
        0.55f,
        265.0f,
        -45.0f,
        lh_clampf(340.0f * dur_scale, 220.0f, 620.0f),
        (uint8_t)LH_WAVE_SINE
    );
    /* 3. Upper-chest / shoulder concussion wave so vest-only players feel the flashbang blast */
    batch[2] = lh_make_packet(
        (uint8_t)LH_BUS_CRITICAL_IMPACT,
        (uint8_t)LH_ZONE_TORSO,
        (uint16_t)LH_FLAG_SUPPRESS_EMS,
        0.0f, 0.72f, 0.0f,
        0.95f,
        lh_clampf(0.95f * alpha_norm * dur_scale, 0.50f, 1.32f),
        0.62f,
        58.0f,
        -22.0f,
        lh_clampf(280.0f * dur_scale, 220.0f, 440.0f),
        (uint8_t)LH_WAVE_NOISE
    );

    return lh_emit_batch("Flashbang", batch, 3);
}

/* ============================================================================
 * Weapon Recoil Helper (Dominant Arm + Shoulder Stock + Optional 2H Off-Hand)
 * ============================================================================ */

static bool lh_eval_arm_ems(bool requested_prefer_ems, uint64_t now_ms, float arm_decay_ms) {
    if (!requested_prefer_ems) {
        return false;
    }
    uint64_t decay_u64 = (uint64_t)ceilf(lh_clampf(arm_decay_ms, 10.0f, 2000.0f));

    if (g_lh.ems_cooldown_until_ms != 0ULL) {
        if (now_ms >= g_lh.ems_burst_start_ms && now_ms < g_lh.ems_cooldown_until_ms) {
            return false;
        }
        g_lh.ems_cooldown_until_ms = 0ULL;
        g_lh.ems_burst_start_ms = now_ms;
        g_lh.ems_active_until_ms = now_ms + decay_u64;
        return true;
    }
    if (g_lh.ems_active_until_ms == 0ULL ||
        now_ms < g_lh.ems_burst_start_ms ||
        now_ms >= g_lh.ems_active_until_ms + 220ULL) {
        g_lh.ems_burst_start_ms = now_ms;
        g_lh.ems_active_until_ms = now_ms + decay_u64;
        return true;
    }
    if ((now_ms - g_lh.ems_burst_start_ms) >= 1800ULL) {
        /* Anti-Tetanus pacing: force >= 230 ms post-decay EMS silence during sustained full-auto fire */
        g_lh.ems_cooldown_until_ms = g_lh.ems_active_until_ms + 230ULL;
        return false;
    }
    uint64_t end_ms = now_ms + decay_u64;
    if (end_ms > g_lh.ems_active_until_ms) {
        g_lh.ems_active_until_ms = end_ms;
    }
    return true;
}

static bool lh_emit_weapon_recoil(
    const char *tag,
    bool        is_left_hand,
    bool        is_stabilised,
    float       energy,
    float       sharpness,
    float       freq_hz,
    float       glide_hz,
    float       decay_ms,
    uint8_t     wave_shape,
    float       shoulder_ratio,
    float       offhand_ratio,
    bool        prefer_ems,
    float       shoulder_spread_override,
    bool        bypass_limiter_heavy
) {
    uint64_t now = lh_now_ms();
    bool right_hand = !is_left_hand;
    float dom_arm_x  = right_hand ? LH_TCS_ARM_X : -LH_TCS_ARM_X;
    float off_arm_x  = right_hand ? -LH_TCS_ARM_X : LH_TCS_ARM_X;
    float shoulder_x = right_hand ? LH_TCS_SHOULDER_X : -LH_TCS_SHOULDER_X;

    uint8_t dom_zone = right_hand ? (uint8_t)LH_ZONE_ARM_RIGHT : (uint8_t)LH_ZONE_ARM_LEFT;
    uint8_t off_zone = right_hand ? (uint8_t)LH_ZONE_ARM_LEFT  : (uint8_t)LH_ZONE_ARM_RIGHT;

    bool shot_ems = lh_eval_arm_ems(prefer_ems, now, decay_ms);
    bool dom_ems = shot_ems;
    bool off_ems = (is_stabilised && offhand_ratio > 0.05f) ? shot_ems : false;

    uint16_t arm_flags = (uint16_t)(
        LH_FLAG_ACTIVE_BRAKING |
        (dom_ems ? LH_FLAG_PREFER_EMS : LH_FLAG_SUPPRESS_EMS) |
        (bypass_limiter_heavy ? LH_FLAG_BYPASS_LIMITER : 0)
    );
    uint16_t off_arm_flags = (uint16_t)(
        LH_FLAG_ACTIVE_BRAKING |
        (off_ems ? LH_FLAG_PREFER_EMS : LH_FLAG_SUPPRESS_EMS) |
        (bypass_limiter_heavy ? LH_FLAG_BYPASS_LIMITER : 0)
    );
    uint16_t shoulder_flags = (uint16_t)(
        LH_FLAG_ACTIVE_BRAKING |
        LH_FLAG_SUPPRESS_EMS |
        (bypass_limiter_heavy ? LH_FLAG_BYPASS_LIMITER : 0)
    );

    LH_EventPacket batch[3];
    size_t count = 0;

    /* 1. Firing arm kick */
    batch[count++] = lh_make_packet(
        (uint8_t)LH_BUS_WEAPON_RECOIL,
        dom_zone,
        arm_flags,
        dom_arm_x, LH_TCS_ARM_Y, LH_TCS_ARM_Z,
        0.18f,
        energy,
        sharpness,
        freq_hz,
        glide_hz,
        decay_ms,
        wave_shape
    );

    /* 2. Shoulder stock kick on upper chest (vibro vest, suppresses EMS duplication) */
    float eff_shoulder = shoulder_ratio;
    if (is_stabilised && shoulder_ratio > 0.05f) {
        eff_shoulder = lh_clampf(eff_shoulder + 0.16f, 0.65f, 1.32f);
    }
    if (eff_shoulder > 0.05f) {
        /* ERM rotors need >= 92 ms to spin up solidly and differentiate pistols vs rifles vs shotguns */
        float torso_decay_ms = decay_ms * 1.75f;
        if (torso_decay_ms < 92.0f) {
            torso_decay_ms = 92.0f;
        }
        float torso_spread = (shoulder_spread_override > 0.01f)
            ? shoulder_spread_override
            : ((eff_shoulder >= 0.98f) ? 1.05f : 0.42f);

        batch[count++] = lh_make_packet(
            (uint8_t)LH_BUS_WEAPON_RECOIL,
            (uint8_t)LH_ZONE_TORSO,
            shoulder_flags,
            shoulder_x, LH_TCS_SHOULDER_Y, LH_TCS_SHOULDER_FRONT_Z,
            torso_spread,
            energy * eff_shoulder,
            lh_clampf(sharpness * 0.85f, 0.30f, 0.92f),
            lh_clampf(freq_hz * 0.82f, 25.0f, 220.0f),
            glide_hz * 0.60f,
            torso_decay_ms,
            wave_shape
        );
    }

    /* 3. Off-hand grip kick when two-handed weapon stabilisation is engaged */
    if (is_stabilised && offhand_ratio > 0.05f) {
        batch[count++] = lh_make_packet(
            (uint8_t)LH_BUS_WEAPON_RECOIL,
            off_zone,
            off_arm_flags,
            off_arm_x, LH_TCS_ARM_Y, LH_TCS_ARM_Z,
            0.18f,
            energy * offhand_ratio,
            lh_clampf(sharpness * 0.90f, 0.40f, 0.94f),
            freq_hz * 1.05f,
            glide_hz * 0.80f,
            decay_ms * 0.85f,
            wave_shape
        );
    }

    return lh_emit_batch(tag, batch, count);
}

/* ============================================================================
 * Full 27-Weapon Counter-Strike 1.6 Arsenal Synthesis
 * ============================================================================ */

bool LH_CSVR_ProcessWeaponFire(
    LH_CSVR_WeaponId weapon,
    bool             is_left_hand,
    bool             is_stabilised,
    bool             alt_or_silenced,
    int              elites_hand_override
) {
    std::lock_guard<std::recursive_mutex> lh_lock(g_lh_mutex);
    switch (weapon) {
        /* ---------- Pistols (6) ---------- */
        case LH_CSVR_WEAP_GLOCK18:
            if (alt_or_silenced) {
                /* 3-round burst mode: brisk, snappy punch */
                return lh_emit_weapon_recoil(
                    "Glock18", is_left_hand, is_stabilised,
                    0.56f, 0.92f, 168.0f, -60.0f, 52.0f,
                    (uint8_t)LH_WAVE_IMPULSE, 0.68f, 0.44f, true, 0.36f, false
                );
            }
            return lh_emit_weapon_recoil(
                "Glock18", is_left_hand, is_stabilised,
                0.50f, 0.88f, 158.0f, -54.0f, 52.0f,
                (uint8_t)LH_WAVE_IMPULSE, 0.62f, 0.40f, true, 0.34f, false
            );

        case LH_CSVR_WEAP_USP:
            if (alt_or_silenced) {
                /* Silenced USP: shorter, quieter, crisper impulse */
                return lh_emit_weapon_recoil(
                    "USPSilenced", is_left_hand, is_stabilised,
                    0.42f, 0.78f, 198.0f, -68.0f, 42.0f,
                    (uint8_t)LH_WAVE_IMPULSE, 0.48f, 0.28f, true, 0.30f, false
                );
            }
            return lh_emit_weapon_recoil(
                "USP", is_left_hand, is_stabilised,
                0.56f, 0.90f, 145.0f, -55.0f, 54.0f,
                (uint8_t)LH_WAVE_IMPULSE, 0.66f, 0.44f, true, 0.34f, false
            );

        case LH_CSVR_WEAP_P228:
            return lh_emit_weapon_recoil(
                "P228", is_left_hand, is_stabilised,
                0.54f, 0.90f, 152.0f, -55.0f, 52.0f,
                (uint8_t)LH_WAVE_IMPULSE, 0.64f, 0.42f, true, 0.34f, false
            );

        case LH_CSVR_WEAP_FIVESEVEN:
            return lh_emit_weapon_recoil(
                "FiveSeven", is_left_hand, is_stabilised,
                0.52f, 0.92f, 174.0f, -62.0f, 50.0f,
                (uint8_t)LH_WAVE_IMPULSE, 0.62f, 0.40f, true, 0.34f, false
            );

        case LH_CSVR_WEAP_DEAGLE:
            /* .50 AE handcannon: heavy kick + strong shoulder recoil */
            return lh_emit_weapon_recoil(
                "DesertEagle", is_left_hand, is_stabilised,
                0.98f, 0.96f, 82.0f, -42.0f, 84.0f,
                (uint8_t)LH_WAVE_IMPULSE, 0.92f, 0.68f, true, 0.52f, false
            );

        case LH_CSVR_WEAP_ELITES: {
            /* Dual Berettas: alternate LEFT and RIGHT hand every shot */
            bool fire_left = false;
            if (elites_hand_override == (int)LH_CSVR_ELITES_LEFT) {
                fire_left = true;
                g_lh.elites_next_left = false;
            } else if (elites_hand_override == (int)LH_CSVR_ELITES_RIGHT) {
                fire_left = false;
                g_lh.elites_next_left = true;
            } else {
                fire_left = g_lh.elites_next_left;
                g_lh.elites_next_left = !g_lh.elites_next_left;
            }
            return lh_emit_weapon_recoil(
                "DualElites", fire_left, false,
                0.54f, 0.88f, 156.0f, -52.0f, 52.0f,
                (uint8_t)LH_WAVE_IMPULSE, 0.62f, 0.0f, true, 0.34f, false
            );
        }

        /* ---------- Shotguns (2) ---------- */
        case LH_CSVR_WEAP_M3:
            /* Heavy 12-gauge pump-action shotgun + wide chest/back kick */
            return lh_emit_weapon_recoil(
                "M3Shotgun", is_left_hand, is_stabilised,
                1.12f, 0.94f, 58.0f, -28.0f, 108.0f,
                (uint8_t)LH_WAVE_NOISE, 1.04f, 0.76f, true, 0.90f, true
            );

        case LH_CSVR_WEAP_XM1014:
            /* Fast semi-auto tactical shotgun */
            return lh_emit_weapon_recoil(
                "XM1014", is_left_hand, is_stabilised,
                0.95f, 0.92f, 68.0f, -30.0f, 92.0f,
                (uint8_t)LH_WAVE_NOISE, 0.94f, 0.70f, true, 0.86f, false
            );

        /* ---------- Submachine Guns (5) ---------- */
        case LH_CSVR_WEAP_MAC10:
            return lh_emit_weapon_recoil(
                "MAC10", is_left_hand, is_stabilised,
                0.52f, 0.84f, 162.0f, -48.0f, 52.0f,
                (uint8_t)LH_WAVE_IMPULSE, 0.66f, 0.42f, true, 0.44f, false
            );

        case LH_CSVR_WEAP_TMP:
            /* Integrally suppressed TMP */
            return lh_emit_weapon_recoil(
                "TMP", is_left_hand, is_stabilised,
                0.42f, 0.74f, 205.0f, -60.0f, 44.0f,
                (uint8_t)LH_WAVE_IMPULSE, 0.48f, 0.28f, true, 0.42f, false
            );

        case LH_CSVR_WEAP_MP5N:
            return lh_emit_weapon_recoil(
                "MP5Navy", is_left_hand, is_stabilised,
                0.64f, 0.86f, 138.0f, -45.0f, 56.0f,
                (uint8_t)LH_WAVE_IMPULSE, 0.78f, 0.56f, true, 0.46f, false
            );

        case LH_CSVR_WEAP_UMP45:
            return lh_emit_weapon_recoil(
                "UMP45", is_left_hand, is_stabilised,
                0.72f, 0.88f, 114.0f, -42.0f, 62.0f,
                (uint8_t)LH_WAVE_IMPULSE, 0.84f, 0.60f, true, 0.48f, false
            );

        case LH_CSVR_WEAP_P90:
            return lh_emit_weapon_recoil(
                "P90", is_left_hand, is_stabilised,
                0.58f, 0.88f, 158.0f, -50.0f, 52.0f,
                (uint8_t)LH_WAVE_IMPULSE, 0.74f, 0.52f, true, 0.46f, false
            );

        /* ---------- Assault Rifles (6) ---------- */
        case LH_CSVR_WEAP_GALIL:
            return lh_emit_weapon_recoil(
                "Galil", is_left_hand, is_stabilised,
                0.76f, 0.90f, 112.0f, -46.0f, 66.0f,
                (uint8_t)LH_WAVE_IMPULSE, 0.84f, 0.64f, true, 0.58f, false
            );

        case LH_CSVR_WEAP_FAMAS:
            return lh_emit_weapon_recoil(
                "FAMAS", is_left_hand, is_stabilised,
                0.74f, 0.90f, 122.0f, -48.0f, 62.0f,
                (uint8_t)LH_WAVE_IMPULSE, 0.82f, 0.60f, true, 0.56f, false
            );

        case LH_CSVR_WEAP_AK47:
            /* Heavy 7.62mm Kalashnikov kick + strong chest/shoulder stock punch */
            return lh_emit_weapon_recoil(
                "AK47", is_left_hand, is_stabilised,
                0.88f, 0.94f, 88.0f, -42.0f, 76.0f,
                (uint8_t)LH_WAVE_IMPULSE, 0.94f, 0.74f, true, 0.64f, false
            );

        case LH_CSVR_WEAP_M4A1:
            if (alt_or_silenced) {
                /* Silenced M4A1: tighter, quieter, faster decay */
                return lh_emit_weapon_recoil(
                    "M4A1Silenced", is_left_hand, is_stabilised,
                    0.58f, 0.80f, 165.0f, -58.0f, 52.0f,
                    (uint8_t)LH_WAVE_IMPULSE, 0.64f, 0.44f, true, 0.52f, false
                );
            }
            return lh_emit_weapon_recoil(
                "M4A1", is_left_hand, is_stabilised,
                0.78f, 0.92f, 118.0f, -50.0f, 66.0f,
                (uint8_t)LH_WAVE_IMPULSE, 0.86f, 0.66f, true, 0.58f, false
            );

        case LH_CSVR_WEAP_SG552:
            return lh_emit_weapon_recoil(
                "SG552", is_left_hand, is_stabilised,
                0.80f, 0.92f, 106.0f, -46.0f, 68.0f,
                (uint8_t)LH_WAVE_IMPULSE, 0.88f, 0.66f, true, 0.60f, false
            );

        case LH_CSVR_WEAP_AUG:
            return lh_emit_weapon_recoil(
                "AUG", is_left_hand, is_stabilised,
                0.78f, 0.92f, 110.0f, -48.0f, 66.0f,
                (uint8_t)LH_WAVE_IMPULSE, 0.88f, 0.66f, true, 0.60f, false
            );

        /* ---------- Snipers & Heavy LMG (5) ---------- */
        case LH_CSVR_WEAP_SCOUT:
            return lh_emit_weapon_recoil(
                "Scout", is_left_hand, is_stabilised,
                0.98f, 0.94f, 74.0f, -36.0f, 92.0f,
                (uint8_t)LH_WAVE_IMPULSE, 0.94f, 0.72f, true, 0.98f, false
            );

        case LH_CSVR_WEAP_AWP:
            /* .338 Lapua Magnum: heavy sniper kick + wide chest/back spread */
            return lh_emit_weapon_recoil(
                "AWP", is_left_hand, is_stabilised,
                1.30f, 0.98f, 40.0f, -18.0f, 145.0f,
                (uint8_t)LH_WAVE_NOISE, 1.14f, 0.90f, true, 1.05f, true
            );

        case LH_CSVR_WEAP_G3SG1:
            return lh_emit_weapon_recoil(
                "G3SG1", is_left_hand, is_stabilised,
                1.02f, 0.94f, 68.0f, -34.0f, 94.0f,
                (uint8_t)LH_WAVE_IMPULSE, 0.98f, 0.74f, true, 1.02f, false
            );

        case LH_CSVR_WEAP_SG550:
            return lh_emit_weapon_recoil(
                "SG550", is_left_hand, is_stabilised,
                0.90f, 0.92f, 88.0f, -40.0f, 78.0f,
                (uint8_t)LH_WAVE_IMPULSE, 0.90f, 0.68f, true, 0.95f, false
            );

        case LH_CSVR_WEAP_M249:
            return lh_emit_weapon_recoil(
                "M249", is_left_hand, is_stabilised,
                0.92f, 0.90f, 86.0f, -36.0f, 68.0f,
                (uint8_t)LH_WAVE_NOISE, 0.94f, 0.76f, true, 0.82f, false
            );

        /* ---------- Melee & Throwables (strictly separated unique tags!) ---------- */
        case LH_CSVR_WEAP_KNIFE_SWING:
            return lh_emit_weapon_recoil(
                "KnifeSwing", is_left_hand, false,
                0.30f, 0.38f, 78.0f, -20.0f, 48.0f,
                (uint8_t)LH_WAVE_SINE, 0.14f, 0.0f, false, 0.0f, false
            );

        case LH_CSVR_WEAP_KNIFE_SLASH:
            return lh_emit_weapon_recoil(
                "KnifeSlash", is_left_hand, false,
                0.72f, 0.94f, 185.0f, -70.0f, 62.0f,
                (uint8_t)LH_WAVE_TRIANGLE, 0.38f, 0.0f, true, 0.0f, false
            );

        case LH_CSVR_WEAP_KNIFE_STAB:
            return lh_emit_weapon_recoil(
                "KnifeStab", is_left_hand, false,
                0.98f, 0.96f, 110.0f, -55.0f, 92.0f,
                (uint8_t)LH_WAVE_TRIANGLE, 0.58f, 0.0f, true, 0.0f, false
            );

        case LH_CSVR_WEAP_GRENADE_THROW:
            return lh_emit_weapon_recoil(
                "GrenadeThrow", is_left_hand, false,
                0.44f, 0.52f, 92.0f, 28.0f, 58.0f,
                (uint8_t)LH_WAVE_SINE, 0.22f, 0.0f, false, 0.0f, false
            );

        case LH_CSVR_WEAP_NONE:
        default:
            return false;
    }
}

/* ============================================================================
 * 3D Explosions, C4, Flashlight, Pickups, Movement & Vitals
 * ============================================================================ */

bool LH_CSVR_ProcessExplosion3D(
    const float explo_pos[3],
    float       radius_scale,
    const float player_origin[3],
    float       view_ofs_z,
    float       torso_yaw_deg
) {
    std::lock_guard<std::recursive_mutex> lh_lock(g_lh_mutex);
    if (!lh_vec3_finite(explo_pos) || !lh_vec3_finite(player_origin)) {
        return false;
    }

    uint64_t now = lh_now_ms();
    /* Deduplicate when player already felt direct DamageExplosion in the same blast */
    if (g_lh.last_explosion_damage_ms != 0ULL &&
        now >= g_lh.last_explosion_damage_ms &&
        (now - g_lh.last_explosion_damage_ms) < 180ULL) {
        return false;
    }
    if (now - g_lh.last_explosion_ms < 120ULL) {
        return false;
    }

    float rscale = (isfinite(radius_scale) && radius_scale > 0.1f) ? lh_clampf(radius_scale, 0.4f, 3.0f) : 1.0f;
    float max_dist = 900.0f * rscale;

    float chest_z = player_origin[2] + ((view_ofs_z > 4.0f) ? (view_ofs_z * 0.45f) : 9.0f);
    float dx = explo_pos[0] - player_origin[0];
    float dy = explo_pos[1] - player_origin[1];
    float dz = explo_pos[2] - chest_z;
    float dist = sqrtf(dx * dx + dy * dy + dz * dz);

    if (!isfinite(dist) || dist >= max_dist) {
        return false;
    }

    /* Quadratic distance falloff */
    float norm = 1.0f - (dist / max_dist);
    float falloff = norm * norm;
    float energy = lh_clampf(falloff * 1.32f * lh_clampf(rscale, 0.8f, 1.4f), 0.14f, 1.42f);

    LH_CSVR_TcsHitPoint hit = LH_CSVR_ProjectWorldDelta(dx, dy, dz, torso_yaw_deg, false);
    g_lh.last_explosion_ms = now;

    uint16_t flags = (uint16_t)(LH_FLAG_SUPPRESS_EMS | ((energy >= 0.72f) ? LH_FLAG_BYPASS_LIMITER : 0));
    LH_EventPacket pkt = lh_make_packet(
        (uint8_t)LH_BUS_ENVIRONMENT,
        (uint8_t)LH_ZONE_TORSO,
        flags,
        hit.x, hit.y, hit.z,
        lh_clampf(0.65f + 0.65f * falloff, 0.65f, 1.30f),
        energy,
        0.34f,
        28.0f + 16.0f * (1.0f - falloff),
        -10.0f,
        lh_clampf(210.0f + 220.0f * falloff, 190.0f, 440.0f),
        (uint8_t)LH_WAVE_NOISE
    );
    return lh_emit_one("Explosion3D", &pkt);
}

bool LH_CSVR_ProcessC4(
    LH_CSVR_C4Event ev,
    const float     bomb_pos[3],
    const float     player_origin[3],
    float           torso_yaw_deg,
    bool            is_left_hand
) {
    std::lock_guard<std::recursive_mutex> lh_lock(g_lh_mutex);
    uint64_t now = lh_now_ms();
    bool right_hand = !is_left_hand;
    float hand_x = right_hand ? LH_TCS_HAND_X : -LH_TCS_HAND_X;
    uint8_t hand_zone = right_hand ? (uint8_t)LH_ZONE_HAND_RIGHT : (uint8_t)LH_ZONE_HAND_LEFT;

    if (ev == LH_CSVR_C4_PLANT) {
        if (now - g_lh.last_c4_action_ms < 250ULL) return false;
        g_lh.last_c4_action_ms = now;

        LH_EventPacket batch[2];
        batch[0] = lh_make_packet(
            (uint8_t)LH_BUS_UI_FEEDBACK, hand_zone,
            (uint16_t)(LH_FLAG_ACTIVE_BRAKING | LH_FLAG_SUPPRESS_EMS),
            hand_x, LH_TCS_HAND_Y, LH_TCS_HAND_Z, 0.20f,
            0.55f, 0.85f, 185.0f, -45.0f, 55.0f, (uint8_t)LH_WAVE_IMPULSE
        );
        batch[1] = lh_make_packet(
            (uint8_t)LH_BUS_UI_FEEDBACK, (uint8_t)LH_ZONE_TORSO,
            (uint16_t)LH_FLAG_SUPPRESS_EMS,
            0.0f, 0.25f, 0.95f, 0.55f,
            0.48f, 0.60f, 75.0f, -20.0f, 110.0f, (uint8_t)LH_WAVE_SINE
        );
        return lh_emit_batch("C4Plant", batch, 2);
    }

    if (ev == LH_CSVR_C4_DEFUSE) {
        if (now - g_lh.last_c4_action_ms < 250ULL) return false;
        g_lh.last_c4_action_ms = now;

        LH_EventPacket batch[2];
        batch[0] = lh_make_packet(
            (uint8_t)LH_BUS_UI_FEEDBACK, hand_zone,
            (uint16_t)(LH_FLAG_ACTIVE_BRAKING | LH_FLAG_SUPPRESS_EMS),
            hand_x, LH_TCS_HAND_Y, LH_TCS_HAND_Z, 0.20f,
            0.48f, 0.88f, 225.0f, 55.0f, 52.0f, (uint8_t)LH_WAVE_TRIANGLE
        );
        batch[1] = lh_make_packet(
            (uint8_t)LH_BUS_UI_FEEDBACK, (uint8_t)LH_ZONE_TORSO,
            (uint16_t)LH_FLAG_SUPPRESS_EMS,
            0.0f, 0.30f, 0.95f, 0.50f,
            0.40f, 0.55f, 130.0f, 45.0f, 95.0f, (uint8_t)LH_WAVE_SINE
        );
        return lh_emit_batch("C4Defuse", batch, 2);
    }

    /* LH_CSVR_C4_BEEP: subtle proximity/countdown pulse */
    if (now - g_lh.last_c4_beep_ms < 220ULL) {
        return false;
    }

    float px = 0.0f, py = 0.35f, pz = 0.95f;
    float energy = 0.26f;

    if (lh_vec3_finite(bomb_pos) && lh_vec3_finite(player_origin)) {
        float dx = bomb_pos[0] - player_origin[0];
        float dy = bomb_pos[1] - player_origin[1];
        float dz = bomb_pos[2] - (player_origin[2] + 9.0f);
        float dist = sqrtf(dx * dx + dy * dy + dz * dz);
        if (!isfinite(dist) || dist > 850.0f) {
            return false;
        }
        float prox = 1.0f - (dist / 850.0f);
        energy = lh_clampf(0.14f + 0.28f * prox * prox, 0.14f, 0.42f);
        LH_CSVR_TcsHitPoint hit = LH_CSVR_ProjectWorldDelta(dx, dy, dz, torso_yaw_deg, false);
        px = hit.x;
        py = hit.y;
        pz = hit.z;
    }

    g_lh.last_c4_beep_ms = now;
    LH_EventPacket pkt = lh_make_packet(
        (uint8_t)LH_BUS_ENVIRONMENT,
        (uint8_t)LH_ZONE_TORSO,
        (uint16_t)LH_FLAG_SUPPRESS_EMS,
        px, py, pz,
        0.42f,
        energy,
        0.72f,
        240.0f,
        0.0f,
        60.0f,
        (uint8_t)LH_WAVE_SINE
    );
    return lh_emit_one("C4Beep", &pkt);
}

bool LH_CSVR_ProcessFlashlight(bool is_on, bool is_left_hand) {
    std::lock_guard<std::recursive_mutex> lh_lock(g_lh_mutex);
    uint64_t now = lh_now_ms();
    if (now - g_lh.last_flashlight_ms < 80ULL) {
        return false;
    }
    g_lh.last_flashlight_ms = now;

    bool right_hand = !is_left_hand;
    LH_EventPacket pkt = lh_make_packet(
        (uint8_t)LH_BUS_UI_FEEDBACK,
        right_hand ? (uint8_t)LH_ZONE_HAND_RIGHT : (uint8_t)LH_ZONE_HAND_LEFT,
        (uint16_t)(LH_FLAG_ACTIVE_BRAKING | LH_FLAG_SUPPRESS_EMS),
        right_hand ? LH_TCS_HAND_X : -LH_TCS_HAND_X,
        LH_TCS_HAND_Y,
        LH_TCS_HAND_Z,
        0.16f,
        is_on ? 0.32f : 0.24f,
        0.90f,
        is_on ? 210.0f : 160.0f,
        is_on ? 35.0f : -35.0f,
        38.0f,
        (uint8_t)LH_WAVE_IMPULSE
    );
    /* Canonical tag "Flashlight" -> 0xE7060113 */
    return lh_emit_one("Flashlight", &pkt);
}

bool LH_CSVR_ProcessPickup(LH_CSVR_PickupKind kind, bool is_left_hand) {
    std::lock_guard<std::recursive_mutex> lh_lock(g_lh_mutex);
    uint64_t now = lh_now_ms();
    bool right_hand = !is_left_hand;
    float arm_x = right_hand ? LH_TCS_ARM_X : -LH_TCS_ARM_X;
    uint8_t arm_zone = right_hand ? (uint8_t)LH_ZONE_ARM_RIGHT : (uint8_t)LH_ZONE_ARM_LEFT;

    switch (kind) {
        case LH_CSVR_PICKUP_BUY_EQUIP: {
            if (now - g_lh.last_buy_ms < 140ULL) return false;
            g_lh.last_buy_ms = now;
            LH_EventPacket pkt = lh_make_packet(
                (uint8_t)LH_BUS_UI_FEEDBACK, (uint8_t)LH_ZONE_TORSO,
                (uint16_t)LH_FLAG_SUPPRESS_EMS,
                0.0f, 0.30f, 0.95f, 0.62f,
                0.50f, 0.72f, 165.0f, 55.0f, 92.0f, (uint8_t)LH_WAVE_TRIANGLE
            );
            return lh_emit_one("BuyEquip", &pkt);
        }

        case LH_CSVR_PICKUP_ARMOR: {
            if (now - g_lh.last_pickup_armor_ms < 180ULL) return false;
            g_lh.last_pickup_armor_ms = now;
            LH_EventPacket pkt = lh_make_packet(
                (uint8_t)LH_BUS_UI_FEEDBACK, (uint8_t)LH_ZONE_TORSO,
                (uint16_t)LH_FLAG_SUPPRESS_EMS,
                0.0f, 0.20f, 0.95f, 0.90f,
                0.72f, 0.65f, 115.0f, 65.0f, 145.0f, (uint8_t)LH_WAVE_TRIANGLE
            );
            return lh_emit_one("PickupArmor", &pkt);
        }

        case LH_CSVR_PICKUP_WEAPON: {
            if (now - g_lh.last_pickup_weapon_ms < 150ULL) return false;
            g_lh.last_pickup_weapon_ms = now;
            LH_EventPacket pkt = lh_make_packet(
                (uint8_t)LH_BUS_UI_FEEDBACK, arm_zone,
                (uint16_t)(LH_FLAG_ACTIVE_BRAKING | LH_FLAG_SUPPRESS_EMS),
                arm_x, LH_TCS_ARM_Y, LH_TCS_ARM_Z, 0.28f,
                0.56f, 0.80f, 140.0f, 30.0f, 90.0f, (uint8_t)LH_WAVE_SINE
            );
            return lh_emit_one("PickupWeapon", &pkt);
        }

        case LH_CSVR_PICKUP_AMMO: {
            if (now - g_lh.last_pickup_ammo_ms < 120ULL) return false;
            g_lh.last_pickup_ammo_ms = now;
            LH_EventPacket pkt = lh_make_packet(
                (uint8_t)LH_BUS_UI_FEEDBACK, (uint8_t)LH_ZONE_TORSO,
                (uint16_t)LH_FLAG_SUPPRESS_EMS,
                0.0f, -0.45f, 0.90f, 0.54f,
                0.46f, 0.75f, 175.0f, -35.0f, 88.0f, (uint8_t)LH_WAVE_IMPULSE
            );
            return lh_emit_one("PickupAmmo", &pkt);
        }

        default:
            return false;
    }
}

bool LH_CSVR_ProcessWeaponReload(bool is_left_hand) {
    std::lock_guard<std::recursive_mutex> lh_lock(g_lh_mutex);
    uint64_t now = lh_now_ms();
    if (now - g_lh.last_reload_ms < 250ULL) {
        return false;
    }
    g_lh.last_reload_ms = now;

    bool right_hand = !is_left_hand;
    LH_EventPacket pkt = lh_make_packet(
        (uint8_t)LH_BUS_UI_FEEDBACK,
        right_hand ? (uint8_t)LH_ZONE_ARM_RIGHT : (uint8_t)LH_ZONE_ARM_LEFT,
        (uint16_t)(LH_FLAG_ACTIVE_BRAKING | LH_FLAG_SUPPRESS_EMS),
        right_hand ? LH_TCS_ARM_X : -LH_TCS_ARM_X,
        LH_TCS_ARM_Y,
        LH_TCS_ARM_Z,
        0.24f,
        0.54f,
        0.84f,
        155.0f,
        -40.0f,
        92.0f,
        (uint8_t)LH_WAVE_TRIANGLE
    );
    return lh_emit_one("WeaponReload", &pkt);
}

bool LH_CSVR_ProcessWeaponSwitch(bool is_left_hand) {
    std::lock_guard<std::recursive_mutex> lh_lock(g_lh_mutex);
    uint64_t now = lh_now_ms();
    if (now - g_lh.last_switch_ms < 120ULL) {
        return false;
    }
    g_lh.last_switch_ms = now;

    bool right_hand = !is_left_hand;
    LH_EventPacket pkt = lh_make_packet(
        (uint8_t)LH_BUS_UI_FEEDBACK,
        right_hand ? (uint8_t)LH_ZONE_HAND_RIGHT : (uint8_t)LH_ZONE_HAND_LEFT,
        (uint16_t)(LH_FLAG_ACTIVE_BRAKING | LH_FLAG_SUPPRESS_EMS),
        right_hand ? LH_TCS_HAND_X : -LH_TCS_HAND_X,
        LH_TCS_HAND_Y,
        LH_TCS_HAND_Z,
        0.16f,
        0.26f,
        0.82f,
        185.0f,
        -30.0f,
        40.0f,
        (uint8_t)LH_WAVE_IMPULSE
    );
    return lh_emit_one("WeaponSwitch", &pkt);
}

bool LH_CSVR_ProcessStabiliseLock(bool locked, bool is_left_hand) {
    std::lock_guard<std::recursive_mutex> lh_lock(g_lh_mutex);
    uint64_t now = lh_now_ms();
    if (now - g_lh.last_stabilise_ms < 120ULL) {
        return false;
    }
    g_lh.last_stabilise_ms = now;

    /* Off-hand snaps onto foregrip */
    bool right_hand = !is_left_hand;
    float off_x = right_hand ? -LH_TCS_HAND_X : LH_TCS_HAND_X;
    uint8_t off_zone = right_hand ? (uint8_t)LH_ZONE_HAND_LEFT : (uint8_t)LH_ZONE_HAND_RIGHT;

    LH_EventPacket pkt = lh_make_packet(
        (uint8_t)LH_BUS_UI_FEEDBACK,
        off_zone,
        (uint16_t)(LH_FLAG_ACTIVE_BRAKING | LH_FLAG_SUPPRESS_EMS),
        off_x, LH_TCS_HAND_Y, LH_TCS_HAND_Z,
        0.18f,
        locked ? 0.30f : 0.18f,
        0.86f,
        locked ? 195.0f : 140.0f,
        locked ? 30.0f : -25.0f,
        38.0f,
        (uint8_t)LH_WAVE_IMPULSE
    );
    return lh_emit_one("StabiliseLock", &pkt);
}

bool LH_CSVR_ProcessRoundStart(void) {
    std::lock_guard<std::recursive_mutex> lh_lock(g_lh_mutex);
    uint64_t now = lh_now_ms();
    g_lh.is_dead = false;
    g_lh.last_health = 100;
    g_lh.next_heartbeat_dub_ms = 0;
    g_lh.pending_dub_energy = 0.0f;
    g_lh.elites_next_left = false;
    g_lh.last_damage_ms = 0;
    g_lh.last_explosion_damage_ms = 0;
    g_lh.last_fall_damage_ms = 0;
    g_lh.ems_burst_start_ms = 0ULL;
    g_lh.ems_active_until_ms = 0ULL;
    g_lh.ems_cooldown_until_ms = 0ULL;

    if (now - g_lh.last_round_start_ms < 600ULL) {
        return false;
    }
    g_lh.last_round_start_ms = now;

    LH_EventPacket pkt = lh_make_packet(
        (uint8_t)LH_BUS_UI_FEEDBACK,
        (uint8_t)LH_ZONE_TORSO,
        (uint16_t)LH_FLAG_SUPPRESS_EMS,
        0.0f, 0.25f, 0.95f,
        0.60f,
        0.32f,
        0.55f,
        90.0f,
        35.0f,
        95.0f,
        (uint8_t)LH_WAVE_SINE
    );
    return lh_emit_one("RoundStart", &pkt);
}

bool LH_CSVR_ProcessLanding(float fall_velocity) {
    std::lock_guard<std::recursive_mutex> lh_lock(g_lh_mutex);
    if (!isfinite(fall_velocity) || fall_velocity < 180.0f) {
        return false;
    }

    uint64_t now = lh_now_ms();
    /* Skip non-damaging landing thud if fall damage already fired */
    if (now - g_lh.last_fall_damage_ms < 250ULL) {
        return false;
    }
    if (now - g_lh.last_landing_ms < 240ULL) {
        return false;
    }
    g_lh.last_landing_ms = now;

    float norm = lh_clampf((fall_velocity - 180.0f) / 380.0f, 0.0f, 1.0f);
    LH_EventPacket pkt = lh_make_packet(
        (uint8_t)LH_BUS_ENVIRONMENT,
        (uint8_t)LH_ZONE_FEET,
        (uint16_t)LH_FLAG_SUPPRESS_EMS,
        0.0f, LH_TCS_FEET_Y, 0.0f,
        0.55f,
        0.24f + 0.44f * norm,
        0.48f,
        46.0f,
        -12.0f,
        115.0f + 55.0f * norm,
        (uint8_t)LH_WAVE_SINE
    );
    return lh_emit_one("Landing", &pkt);
}

bool LH_CSVR_ProcessFootstep(bool is_left_foot, float volume, bool footsteps_enabled) {
    std::lock_guard<std::recursive_mutex> lh_lock(g_lh_mutex);
    if (!footsteps_enabled) {
        return false;
    }
    uint64_t now = lh_now_ms();
    if (now - g_lh.last_step_ms < 220ULL) {
        return false;
    }
    g_lh.last_step_ms = now;

    float vol = isfinite(volume) ? lh_clampf(volume, 0.2f, 1.0f) : 0.6f;
    LH_EventPacket pkt = lh_make_packet(
        (uint8_t)LH_BUS_ENVIRONMENT,
        (uint8_t)LH_ZONE_FEET,
        (uint16_t)LH_FLAG_SUPPRESS_EMS,
        is_left_foot ? -0.22f : 0.22f,
        LH_TCS_FEET_Y,
        0.10f,
        0.30f,
        0.12f + 0.10f * vol,
        0.45f,
        54.0f,
        -10.0f,
        65.0f,
        (uint8_t)LH_WAVE_SINE
    );
    return lh_emit_one("Footstep", &pkt);
}

void LH_CSVR_ProcessFrameState(
    uint64_t now_ms,
    bool     in_game,
    bool     is_dead,
    bool     is_spectator,
    int      health,
    int      armor,
    bool     is_left_hand,
    bool     is_stabilised,
    bool     heartbeat_enabled
) {
    std::lock_guard<std::recursive_mutex> lh_lock(g_lh_mutex);
    g_lh.last_armor = (armor >= 0) ? armor : 0;

    if (!in_game || is_dead || is_spectator || health <= 0) {
        g_lh.next_heartbeat_dub_ms = 0;
        g_lh.pending_dub_energy = 0.0f;
        g_lh.was_stabilised = false;
        return;
    }

    g_lh.last_health = health;

    /* Two-handed weapon stabilisation lock edge detection */
    if (is_stabilised != g_lh.was_stabilised) {
        g_lh.was_stabilised = is_stabilised;
        (void)LH_CSVR_ProcessStabiliseLock(is_stabilised, is_left_hand);
    }

    /* Dynamic low-HP heartbeat (HP <= 30, 72..126 BPM, TCS heart anchor (-0.30, 0.65, 0.95)) */
    if (!heartbeat_enabled || health > 30) {
        g_lh.next_heartbeat_dub_ms = 0;
        g_lh.pending_dub_energy = 0.0f;
        return;
    }

    /* Emit delayed "dub" beat */
    if (g_lh.next_heartbeat_dub_ms > 0ULL && now_ms >= g_lh.next_heartbeat_dub_ms) {
        float dub_e = g_lh.pending_dub_energy;
        g_lh.next_heartbeat_dub_ms = 0;
        g_lh.pending_dub_energy = 0.0f;

        LH_EventPacket dub = lh_make_packet(
            (uint8_t)LH_BUS_PLAYER_VITALS,
            (uint8_t)LH_ZONE_TORSO,
            (uint16_t)LH_FLAG_SUPPRESS_EMS,
            LH_TCS_HEART_X, LH_TCS_HEART_Y, LH_TCS_HEART_Z,
            0.28f,
            dub_e,
            0.30f,
            52.0f,
            -12.0f,
            78.0f,
            (uint8_t)LH_WAVE_SINE
        );
        (void)lh_emit_one("HeartbeatDub", &dub);
        return;
    }

    /* Severity 0.0 (HP=30 -> 72 BPM) .. 1.0 (HP=1 -> 126 BPM) */
    float severity = lh_clampf((float)(30 - health) / 29.0f, 0.0f, 1.0f);
    float bpm = 72.0f + 54.0f * severity;
    uint64_t period_ms = (uint64_t)(60000.0f / bpm);

    if (g_lh.last_heartbeat_ms == 0ULL || (now_ms >= g_lh.last_heartbeat_ms && (now_ms - g_lh.last_heartbeat_ms) >= period_ms)) {
        g_lh.last_heartbeat_ms = now_ms;
        float lub_energy = 0.24f + 0.24f * severity;
        g_lh.pending_dub_energy = lub_energy * 0.72f;
        g_lh.next_heartbeat_dub_ms = now_ms + (uint64_t)(165.0f - 45.0f * severity);

        LH_EventPacket lub = lh_make_packet(
            (uint8_t)LH_BUS_PLAYER_VITALS,
            (uint8_t)LH_ZONE_TORSO,
            (uint16_t)LH_FLAG_SUPPRESS_EMS,
            LH_TCS_HEART_X, LH_TCS_HEART_Y, LH_TCS_HEART_Z,
            0.30f,
            lub_energy,
            0.36f,
            42.0f,
            -10.0f,
            92.0f,
            (uint8_t)LH_WAVE_SINE
        );
        (void)lh_emit_one("HeartbeatLub", &lub);
    }
}

/* ============================================================================
 * Console Diagnostic Test Trigger (`lh_test <effect>`)
 * ============================================================================ */

bool LH_CSVR_TriggerTestEffect(
    const char *effect_name,
    bool        is_left_hand,
    bool        is_stabilised
) {
    std::lock_guard<std::recursive_mutex> lh_lock(g_lh_mutex);
    if (!effect_name || !effect_name[0]) {
        return false;
    }

    const float origin[3] = { 0.0f, 0.0f, 0.0f };
    bool saved_dead = g_lh.is_dead;
    g_lh.is_dead = false;

    bool ok = false;

    /* Directional damage & critical impacts */
    if (lh_strcasecmp(effect_name, "front") == 0) {
        const float src[3] = { 100.0f, 0.0f, 10.0f };
        ok = LH_CSVR_ProcessDamage(0, 22, LH_CS_DMG_BULLET, src, origin, 17.0f, 0.0f, 0, 100, false, false);
    } else if (lh_strcasecmp(effect_name, "back") == 0) {
        const float src[3] = { -100.0f, 0.0f, 10.0f };
        ok = LH_CSVR_ProcessDamage(0, 22, LH_CS_DMG_BULLET, src, origin, 17.0f, 0.0f, 0, 100, false, false);
    } else if (lh_strcasecmp(effect_name, "left") == 0) {
        const float src[3] = { 0.0f, 100.0f, 10.0f };
        ok = LH_CSVR_ProcessDamage(0, 22, LH_CS_DMG_BULLET, src, origin, 17.0f, 0.0f, 0, 100, false, false);
    } else if (lh_strcasecmp(effect_name, "right") == 0) {
        const float src[3] = { 0.0f, -100.0f, 10.0f };
        ok = LH_CSVR_ProcessDamage(0, 22, LH_CS_DMG_BULLET, src, origin, 17.0f, 0.0f, 0, 100, false, false);
    } else if (lh_strcasecmp(effect_name, "headshot") == 0) {
        const float src[3] = { 80.0f, 0.0f, 34.0f };
        ok = LH_CSVR_ProcessDamage(12, 48, LH_CS_DMG_BULLET, src, origin, 17.0f, 0.0f, 80, 100, true, true);
    } else if (lh_strcasecmp(effect_name, "kevlar") == 0) {
        const float src[3] = { 100.0f, 0.0f, 10.0f };
        ok = LH_CSVR_ProcessDamage(18, 6, LH_CS_DMG_BULLET, src, origin, 17.0f, 0.0f, 100, 100, true, false);
    } else if (lh_strcasecmp(effect_name, "kevlar_break") == 0) {
        g_lh.last_kevlar_break_ms = 0;
        const float src[3] = { 100.0f, 0.0f, 10.0f };
        ok = LH_CSVR_ProcessDamage(15, 10, LH_CS_DMG_BULLET, src, origin, 17.0f, 0.0f, 15, 100, true, false);
    } else if (lh_strcasecmp(effect_name, "flashbang") == 0) {
        g_lh.last_flashbang_ms = 0;
        ok = LH_CSVR_ProcessFlashbang(255, 255, 255, 255, 3.0f, 2.0f, true);
    } else if (lh_strcasecmp(effect_name, "explosion") == 0) {
        g_lh.last_damage_ms = 0;
        g_lh.last_explosion_damage_ms = 0;
        g_lh.last_explosion_ms = 0;
        const float src[3] = { 180.0f, 60.0f, 12.0f };
        ok = LH_CSVR_ProcessExplosion3D(src, 1.0f, origin, 17.0f, 0.0f);
    } else if (lh_strcasecmp(effect_name, "fall") == 0) {
        ok = LH_CSVR_ProcessDamage(0, 24, LH_CS_DMG_FALL, NULL, origin, 17.0f, 0.0f, 0, 100, false, false);
    } else if (lh_strcasecmp(effect_name, "knife_dmg") == 0) {
        const float src[3] = { 40.0f, 10.0f, 10.0f };
        ok = LH_CSVR_ProcessDamage(0, 35, LH_CS_DMG_SLASH, src, origin, 17.0f, 0.0f, 0, 100, false, false);
    } else if (lh_strcasecmp(effect_name, "death") == 0) {
        ok = LH_CSVR_ProcessDeath();
        saved_dead = false; /* Keep diagnostic session usable */
    }
    /* Pistols */
    else if (lh_strcasecmp(effect_name, "glock") == 0 || lh_strcasecmp(effect_name, "glock18") == 0) {
        ok = LH_CSVR_ProcessWeaponFire(LH_CSVR_WEAP_GLOCK18, is_left_hand, is_stabilised, false, LH_CSVR_ELITES_AUTO);
    } else if (lh_strcasecmp(effect_name, "glock_burst") == 0) {
        ok = LH_CSVR_ProcessWeaponFire(LH_CSVR_WEAP_GLOCK18, is_left_hand, is_stabilised, true, LH_CSVR_ELITES_AUTO);
    } else if (lh_strcasecmp(effect_name, "usp") == 0) {
        ok = LH_CSVR_ProcessWeaponFire(LH_CSVR_WEAP_USP, is_left_hand, is_stabilised, false, LH_CSVR_ELITES_AUTO);
    } else if (lh_strcasecmp(effect_name, "usp_silenced") == 0) {
        ok = LH_CSVR_ProcessWeaponFire(LH_CSVR_WEAP_USP, is_left_hand, is_stabilised, true, LH_CSVR_ELITES_AUTO);
    } else if (lh_strcasecmp(effect_name, "p228") == 0) {
        ok = LH_CSVR_ProcessWeaponFire(LH_CSVR_WEAP_P228, is_left_hand, is_stabilised, false, LH_CSVR_ELITES_AUTO);
    } else if (lh_strcasecmp(effect_name, "fiveseven") == 0) {
        ok = LH_CSVR_ProcessWeaponFire(LH_CSVR_WEAP_FIVESEVEN, is_left_hand, is_stabilised, false, LH_CSVR_ELITES_AUTO);
    } else if (lh_strcasecmp(effect_name, "deagle") == 0) {
        ok = LH_CSVR_ProcessWeaponFire(LH_CSVR_WEAP_DEAGLE, is_left_hand, is_stabilised, false, LH_CSVR_ELITES_AUTO);
    } else if (lh_strcasecmp(effect_name, "elites") == 0) {
        ok = LH_CSVR_ProcessWeaponFire(LH_CSVR_WEAP_ELITES, is_left_hand, false, false, LH_CSVR_ELITES_AUTO);
    }
    /* Shotguns */
    else if (lh_strcasecmp(effect_name, "m3") == 0) {
        ok = LH_CSVR_ProcessWeaponFire(LH_CSVR_WEAP_M3, is_left_hand, is_stabilised, false, LH_CSVR_ELITES_AUTO);
    } else if (lh_strcasecmp(effect_name, "xm1014") == 0) {
        ok = LH_CSVR_ProcessWeaponFire(LH_CSVR_WEAP_XM1014, is_left_hand, is_stabilised, false, LH_CSVR_ELITES_AUTO);
    }
    /* SMGs */
    else if (lh_strcasecmp(effect_name, "mac10") == 0) {
        ok = LH_CSVR_ProcessWeaponFire(LH_CSVR_WEAP_MAC10, is_left_hand, is_stabilised, false, LH_CSVR_ELITES_AUTO);
    } else if (lh_strcasecmp(effect_name, "tmp") == 0) {
        ok = LH_CSVR_ProcessWeaponFire(LH_CSVR_WEAP_TMP, is_left_hand, is_stabilised, false, LH_CSVR_ELITES_AUTO);
    } else if (lh_strcasecmp(effect_name, "mp5") == 0 || lh_strcasecmp(effect_name, "mp5n") == 0) {
        ok = LH_CSVR_ProcessWeaponFire(LH_CSVR_WEAP_MP5N, is_left_hand, is_stabilised, false, LH_CSVR_ELITES_AUTO);
    } else if (lh_strcasecmp(effect_name, "ump45") == 0) {
        ok = LH_CSVR_ProcessWeaponFire(LH_CSVR_WEAP_UMP45, is_left_hand, is_stabilised, false, LH_CSVR_ELITES_AUTO);
    } else if (lh_strcasecmp(effect_name, "p90") == 0) {
        ok = LH_CSVR_ProcessWeaponFire(LH_CSVR_WEAP_P90, is_left_hand, is_stabilised, false, LH_CSVR_ELITES_AUTO);
    }
    /* Rifles */
    else if (lh_strcasecmp(effect_name, "galil") == 0) {
        ok = LH_CSVR_ProcessWeaponFire(LH_CSVR_WEAP_GALIL, is_left_hand, is_stabilised, false, LH_CSVR_ELITES_AUTO);
    } else if (lh_strcasecmp(effect_name, "famas") == 0) {
        ok = LH_CSVR_ProcessWeaponFire(LH_CSVR_WEAP_FAMAS, is_left_hand, is_stabilised, false, LH_CSVR_ELITES_AUTO);
    } else if (lh_strcasecmp(effect_name, "ak47") == 0) {
        ok = LH_CSVR_ProcessWeaponFire(LH_CSVR_WEAP_AK47, is_left_hand, is_stabilised, false, LH_CSVR_ELITES_AUTO);
    } else if (lh_strcasecmp(effect_name, "m4a1") == 0) {
        ok = LH_CSVR_ProcessWeaponFire(LH_CSVR_WEAP_M4A1, is_left_hand, is_stabilised, false, LH_CSVR_ELITES_AUTO);
    } else if (lh_strcasecmp(effect_name, "m4a1_silenced") == 0) {
        ok = LH_CSVR_ProcessWeaponFire(LH_CSVR_WEAP_M4A1, is_left_hand, is_stabilised, true, LH_CSVR_ELITES_AUTO);
    } else if (lh_strcasecmp(effect_name, "sg552") == 0) {
        ok = LH_CSVR_ProcessWeaponFire(LH_CSVR_WEAP_SG552, is_left_hand, is_stabilised, false, LH_CSVR_ELITES_AUTO);
    } else if (lh_strcasecmp(effect_name, "aug") == 0) {
        ok = LH_CSVR_ProcessWeaponFire(LH_CSVR_WEAP_AUG, is_left_hand, is_stabilised, false, LH_CSVR_ELITES_AUTO);
    }
    /* Snipers & LMG */
    else if (lh_strcasecmp(effect_name, "scout") == 0) {
        ok = LH_CSVR_ProcessWeaponFire(LH_CSVR_WEAP_SCOUT, is_left_hand, is_stabilised, false, LH_CSVR_ELITES_AUTO);
    } else if (lh_strcasecmp(effect_name, "awp") == 0) {
        ok = LH_CSVR_ProcessWeaponFire(LH_CSVR_WEAP_AWP, is_left_hand, is_stabilised, false, LH_CSVR_ELITES_AUTO);
    } else if (lh_strcasecmp(effect_name, "g3sg1") == 0) {
        ok = LH_CSVR_ProcessWeaponFire(LH_CSVR_WEAP_G3SG1, is_left_hand, is_stabilised, false, LH_CSVR_ELITES_AUTO);
    } else if (lh_strcasecmp(effect_name, "sg550") == 0) {
        ok = LH_CSVR_ProcessWeaponFire(LH_CSVR_WEAP_SG550, is_left_hand, is_stabilised, false, LH_CSVR_ELITES_AUTO);
    } else if (lh_strcasecmp(effect_name, "m249") == 0) {
        ok = LH_CSVR_ProcessWeaponFire(LH_CSVR_WEAP_M249, is_left_hand, is_stabilised, false, LH_CSVR_ELITES_AUTO);
    }
    /* Melee & Grenade */
    else if (lh_strcasecmp(effect_name, "knife_swing") == 0) {
        ok = LH_CSVR_ProcessWeaponFire(LH_CSVR_WEAP_KNIFE_SWING, is_left_hand, false, false, LH_CSVR_ELITES_AUTO);
    } else if (lh_strcasecmp(effect_name, "knife_slash") == 0) {
        ok = LH_CSVR_ProcessWeaponFire(LH_CSVR_WEAP_KNIFE_SLASH, is_left_hand, false, false, LH_CSVR_ELITES_AUTO);
    } else if (lh_strcasecmp(effect_name, "knife_stab") == 0) {
        ok = LH_CSVR_ProcessWeaponFire(LH_CSVR_WEAP_KNIFE_STAB, is_left_hand, false, false, LH_CSVR_ELITES_AUTO);
    } else if (lh_strcasecmp(effect_name, "grenade") == 0) {
        ok = LH_CSVR_ProcessWeaponFire(LH_CSVR_WEAP_GRENADE_THROW, is_left_hand, false, false, LH_CSVR_ELITES_AUTO);
    }
    /* C4, Flashlight, Vitals & UI */
    else if (lh_strcasecmp(effect_name, "c4_plant") == 0) {
        g_lh.last_c4_action_ms = 0;
        ok = LH_CSVR_ProcessC4(LH_CSVR_C4_PLANT, NULL, NULL, 0.0f, is_left_hand);
    } else if (lh_strcasecmp(effect_name, "c4_defuse") == 0) {
        g_lh.last_c4_action_ms = 0;
        ok = LH_CSVR_ProcessC4(LH_CSVR_C4_DEFUSE, NULL, NULL, 0.0f, is_left_hand);
    } else if (lh_strcasecmp(effect_name, "c4_beep") == 0) {
        g_lh.last_c4_beep_ms = 0;
        ok = LH_CSVR_ProcessC4(LH_CSVR_C4_BEEP, NULL, NULL, 0.0f, is_left_hand);
    } else if (lh_strcasecmp(effect_name, "flashlight") == 0) {
        g_lh.last_flashlight_ms = 0;
        ok = LH_CSVR_ProcessFlashlight(true, is_left_hand);
    } else if (lh_strcasecmp(effect_name, "heartbeat") == 0) {
        LH_EventPacket lub = lh_make_packet(
            (uint8_t)LH_BUS_PLAYER_VITALS, (uint8_t)LH_ZONE_TORSO, (uint16_t)LH_FLAG_SUPPRESS_EMS,
            LH_TCS_HEART_X, LH_TCS_HEART_Y, LH_TCS_HEART_Z, 0.30f,
            0.44f, 0.36f, 42.0f, -10.0f, 92.0f, (uint8_t)LH_WAVE_SINE
        );
        ok = lh_emit_one("HeartbeatLub", &lub);
    } else if (lh_strcasecmp(effect_name, "buy") == 0) {
        g_lh.last_buy_ms = 0;
        ok = LH_CSVR_ProcessPickup(LH_CSVR_PICKUP_BUY_EQUIP, is_left_hand);
    } else if (lh_strcasecmp(effect_name, "armor") == 0) {
        g_lh.last_pickup_armor_ms = 0;
        ok = LH_CSVR_ProcessPickup(LH_CSVR_PICKUP_ARMOR, is_left_hand);
    } else if (lh_strcasecmp(effect_name, "weapon") == 0) {
        g_lh.last_pickup_weapon_ms = 0;
        ok = LH_CSVR_ProcessPickup(LH_CSVR_PICKUP_WEAPON, is_left_hand);
    } else if (lh_strcasecmp(effect_name, "ammo") == 0) {
        g_lh.last_pickup_ammo_ms = 0;
        ok = LH_CSVR_ProcessPickup(LH_CSVR_PICKUP_AMMO, is_left_hand);
    } else if (lh_strcasecmp(effect_name, "reload") == 0) {
        g_lh.last_reload_ms = 0;
        ok = LH_CSVR_ProcessWeaponReload(is_left_hand);
    } else if (lh_strcasecmp(effect_name, "switch") == 0) {
        g_lh.last_switch_ms = 0;
        ok = LH_CSVR_ProcessWeaponSwitch(is_left_hand);
    } else if (lh_strcasecmp(effect_name, "stabilise") == 0) {
        g_lh.last_stabilise_ms = 0;
        ok = LH_CSVR_ProcessStabiliseLock(true, is_left_hand);
    } else if (lh_strcasecmp(effect_name, "roundstart") == 0) {
        g_lh.last_round_start_ms = 0;
        ok = LH_CSVR_ProcessRoundStart();
    } else if (lh_strcasecmp(effect_name, "landing") == 0) {
        g_lh.last_fall_damage_ms = 0;
        g_lh.last_landing_ms = 0;
        ok = LH_CSVR_ProcessLanding(380.0f);
    } else if (lh_strcasecmp(effect_name, "footstep") == 0) {
        g_lh.last_step_ms = 0;
        ok = LH_CSVR_ProcessFootstep(false, 0.8f, true);
    }

    g_lh.is_dead = saved_dead;
    return ok;
}

/* ============================================================================
 * Reset / Lifecycle (shared + CS16Client engine glue)
 * ============================================================================ */

static void lh_emit_lethal_headshot_notice(void) {
    if (g_lh.is_dead) {
        return;
    }
    /* Shared lethal headshot batch: Head + upper-chest collarbone punch so vest-only players feel fatal headshots */
    LH_EventPacket batch[2];
    batch[0] = lh_make_packet(
        (uint8_t)LH_BUS_CRITICAL_IMPACT,
        (uint8_t)LH_ZONE_HEAD,
        (uint16_t)(LH_FLAG_ACTIVE_BRAKING | LH_FLAG_BYPASS_LIMITER | LH_FLAG_HEADSHOT | LH_FLAG_SUPPRESS_EMS),
        0.0f, LH_TCS_HEAD_Y, 0.78f,
        0.28f,
        1.28f, 0.98f, 265.0f, -130.0f, 95.0f,
        (uint8_t)LH_WAVE_TRIANGLE
    );
    batch[1] = lh_make_packet(
        (uint8_t)LH_BUS_CRITICAL_IMPACT,
        (uint8_t)LH_ZONE_TORSO,
        (uint16_t)(LH_FLAG_ACTIVE_BRAKING | LH_FLAG_BYPASS_LIMITER | LH_FLAG_SUPPRESS_EMS),
        0.0f, 0.78f, 0.92f,
        0.48f,
        1.05f, 0.92f, 195.0f, -80.0f, 118.0f,
        (uint8_t)LH_WAVE_TRIANGLE
    );
    (void)lh_emit_batch("DamageHeadshot", batch, 2);
}

void LH_CSVR_ResetState(void) {
    std::lock_guard<std::recursive_mutex> lh_lock(g_lh_mutex);
    bool was_init = g_lh.initialized;
    bool was_dbg  = g_lh.debug_logging;
    memset(&g_lh, 0, sizeof(g_lh));
    g_lh.initialized   = was_init;
    g_lh.debug_logging = was_dbg;
    g_lh.last_health   = 100;
}

#ifndef LH_STANDALONE_TEST

static bool lh_csvr_is_left_handed(void) {
    if (gHUD.cl_righthand) {
        return gHUD.cl_righthand->value < 0.5f;
    }
    return gEngfuncs.pfnGetCvarFloat("cl_righthand") < 0.5f;
}

static bool lh_csvr_is_stabilised(void) {
    /* CSVR sets vr_hand_active when off-hand stabilises/grips the weapon */
    if (gEngfuncs.pfnGetCvarFloat("vr_hand_active") > 0.5f) {
        return true;
    }
    return gEngfuncs.pfnGetCvarFloat("vr_weapon_stabilised") > 0.5f;
}

static float lh_csvr_get_torso_yaw(void) {
    vec3_t angles;
    angles[0] = gHUD.m_vecAngles.x;
    angles[1] = gHUD.m_vecAngles.y;
    angles[2] = gHUD.m_vecAngles.z;
    if (!isfinite(angles[1])) {
        gEngfuncs.GetViewAngles(angles);
    }
    return isfinite(angles[1]) ? angles[1] : 0.0f;
}

static void lh_csvr_get_player_origin(float out_origin[3], float *out_view_ofs_z) {
    out_origin[0] = gHUD.m_vecOrigin.x;
    out_origin[1] = gHUD.m_vecOrigin.y;
    out_origin[2] = gHUD.m_vecOrigin.z;

    float vz = 17.0f;
    if (gEngfuncs.pEventAPI && gEngfuncs.pEventAPI->EV_LocalPlayerViewheight) {
        vec3_t vofs(0.0f, 0.0f, 17.0f);
        gEngfuncs.pEventAPI->EV_LocalPlayerViewheight(vofs);
        if (isfinite(vofs.z) && vofs.z > 0.0f) {
            vz = vofs.z;
        }
    }
    if (out_view_ofs_z) {
        *out_view_ofs_z = vz;
    }
}

static void lh_csvr_sync_cvars(void) {
    if (!g_lh.initialized) return;

    bool enabled = (!g_lh_enable || g_lh_enable->value > 0.5f);
    lh_udp_set_enabled(enabled);

    float intensity = g_lh_intensity ? g_lh_intensity->value : 1.0f;
    lh_udp_set_intensity(intensity);

    g_lh.debug_logging = (g_lh_debug && g_lh_debug->value > 0.5f);

    const char *host = (g_lh_host && g_lh_host->string && g_lh_host->string[0])
        ? g_lh_host->string
        : LH_UDP_DEFAULT_HOST;
    int port = (g_lh_port && g_lh_port->value >= 1.0f && g_lh_port->value <= 65535.0f)
        ? (int)g_lh_port->value
        : LH_UDP_DEFAULT_PORT;

    if (port != g_lh_synced_port || strcmp(host, g_lh_synced_host) != 0) {
        (void)lh_udp_configure(host, (uint16_t)port);
        snprintf(g_lh_synced_host, sizeof(g_lh_synced_host), "%s", host);
        g_lh_synced_port = port;
        if (enabled) {
            (void)lh_udp_send_set_active_game("standalone-CSVR");
        }
    }
}

static void LH_CSVR_CmdStatus(void) {
    lh_csvr_sync_cvars();
    LH_UdpStats stats;
    memset(&stats, 0, sizeof(stats));
    lh_udp_get_stats(&stats);

    gEngfuncs.Con_Printf(
        "[LibreHaptics CSVR] enabled=%d socket=%s endpoint=%s:%u intensity=%.2f tx=%llu err=%llu "
        "hand=%s stabilised=%d hp=%d kevlar=%d helmet=%d\n",
        stats.enabled ? 1 : 0,
        stats.socket_ready ? "ready" : "closed",
        stats.host,
        (unsigned)stats.port,
        stats.intensity_scale,
        (unsigned long long)stats.packets_sent,
        (unsigned long long)stats.send_errors,
        lh_csvr_is_left_handed() ? "left" : "right",
        lh_csvr_is_stabilised() ? 1 : 0,
        g_lh.last_health,
        g_lh.last_armor,
        g_lh.has_helmet ? 1 : 0
    );
}

static void LH_CSVR_CmdTest(void) {
    lh_csvr_sync_cvars();
    if (gEngfuncs.Cmd_Argc() < 2) {
        gEngfuncs.Con_Printf(
            "Usage: lh_test <effect>\n"
            "Effects: front back left right headshot kevlar kevlar_break flashbang explosion "
            "glock glock_burst usp usp_silenced p228 fiveseven deagle elites m3 xm1014 "
            "mac10 tmp mp5 ump45 p90 galil famas ak47 m4a1 m4a1_silenced sg552 aug "
            "scout awp g3sg1 sg550 m249 knife_swing knife_slash knife_stab grenade "
            "c4_plant c4_defuse c4_beep flashlight heartbeat buy armor weapon ammo "
            "reload switch stabilise roundstart landing footstep fall death\n"
        );
        return;
    }

    const char *effect = gEngfuncs.Cmd_Argv(1);
    bool ok = LH_CSVR_TriggerTestEffect(effect, lh_csvr_is_left_handed(), lh_csvr_is_stabilised());
    gEngfuncs.Con_Printf("[LibreHaptics CSVR] lh_test '%s' -> %s\n", effect ? effect : "", ok ? "sent" : "unknown/disabled");
}

void LH_CSVR_Init(void) {
    std::lock_guard<std::recursive_mutex> lh_lock(g_lh_mutex);
    if (g_lh.initialized) {
        return;
    }

    LH_CSVR_ResetState();

    g_lh_enable    = gEngfuncs.pfnRegisterVariable("lh_enable",    "1",         FCVAR_ARCHIVE);
    g_lh_host      = gEngfuncs.pfnRegisterVariable("lh_host",      "127.0.0.1", FCVAR_ARCHIVE);
    g_lh_port      = gEngfuncs.pfnRegisterVariable("lh_port",      "19800",     FCVAR_ARCHIVE);
    g_lh_intensity = gEngfuncs.pfnRegisterVariable("lh_intensity", "1.0",       FCVAR_ARCHIVE);
    g_lh_heartbeat = gEngfuncs.pfnRegisterVariable("lh_heartbeat", "1",         FCVAR_ARCHIVE);
    g_lh_flashbang = gEngfuncs.pfnRegisterVariable("lh_flashbang", "1",         FCVAR_ARCHIVE);
    g_lh_footsteps = gEngfuncs.pfnRegisterVariable("lh_footsteps", "0",         FCVAR_ARCHIVE);
    g_lh_debug     = gEngfuncs.pfnRegisterVariable("lh_debug",     "0",         FCVAR_ARCHIVE);

    gEngfuncs.pfnAddCommand("lh_status", LH_CSVR_CmdStatus);
    gEngfuncs.pfnAddCommand("lh_test",   LH_CSVR_CmdTest);

    g_lh.initialized = true;
    g_lh_synced_host[0] = '\0';
    g_lh_synced_port = 0;

    lh_csvr_sync_cvars();
    (void)lh_udp_send_set_active_game("standalone-CSVR");
    gEngfuncs.Con_Printf("[LibreHaptics CSVR] Native ABI v1.1 initialized (%s:%d)\n",
                         g_lh_synced_host, g_lh_synced_port);
}

void LH_CSVR_Shutdown(void) {
    std::lock_guard<std::recursive_mutex> lh_lock(g_lh_mutex);
    lh_udp_shutdown();
    g_lh.initialized = false;
    g_lh_synced_host[0] = '\0';
    g_lh_synced_port = 0;
}

void LH_CSVR_OnRoundStart(void) {
    std::lock_guard<std::recursive_mutex> lh_lock(g_lh_mutex);
    if (!g_lh.initialized) return;
    lh_csvr_sync_cvars();
    (void)lh_udp_send_set_active_game("standalone-CSVR");
    (void)LH_CSVR_ProcessRoundStart();
}

void LH_CSVR_OnFrame(void) {
    std::lock_guard<std::recursive_mutex> lh_lock(g_lh_mutex);
    if (!g_lh.initialized) return;
    lh_csvr_sync_cvars();

    const char *level = gEngfuncs.pfnGetLevelName ? gEngfuncs.pfnGetLevelName() : NULL;
    bool in_game = (level && level[0] != '\0' && gEngfuncs.GetLocalPlayer() != NULL);
    bool is_spec = (gEngfuncs.IsSpectateOnly() != 0) ||
                   (g_iUser1 != 0) ||
                   (gEngfuncs.pfnGetCvarFloat("vr_spectator") > 0.5f);
    bool is_dead = g_lh.is_dead || (gHUD.m_fPlayerDead != 0) || (gHUD.m_Health.m_iHealth <= 0);
    bool hb_on   = (!g_lh_heartbeat || g_lh_heartbeat->value > 0.5f);

    /* Non-invasive Flashbang detection via engine's live screenfade_t state */
    if (in_game && !is_spec && !is_dead && gEngfuncs.pfnGetScreenFade) {
        screenfade_t sf;
        memset(&sf, 0, sizeof(sf));
        gEngfuncs.pfnGetScreenFade(&sf);
        if (sf.fadealpha >= 120 &&
            sf.fader >= 220 && sf.fadeg >= 220 && sf.fadeb >= 220 &&
            sf.fadeEnd > gHUD.m_flTime &&
            fabsf(sf.fadeEnd - g_lh.last_fade_end) > 0.05f) {
            g_lh.last_fade_end = sf.fadeEnd;
            float dur = sf.fadeEnd - gHUD.m_flTime;
            float hold = (sf.fadeReset > gHUD.m_flTime) ? (sf.fadeReset - gHUD.m_flTime) : 0.0f;
            bool fb_on = (!g_lh_flashbang || g_lh_flashbang->value > 0.5f);
            (void)LH_CSVR_ProcessFlashbang(sf.fader, sf.fadeg, sf.fadeb, sf.fadealpha, dur, hold, fb_on);
        }
    }

    LH_CSVR_ProcessFrameState(
        lh_now_ms(),
        in_game,
        is_dead,
        is_spec,
        gHUD.m_Health.m_iHealth,
        g_lh.last_armor,
        lh_csvr_is_left_handed(),
        lh_csvr_is_stabilised(),
        hb_on
    );
}

void LH_CSVR_OnHealthChanged(int new_health) {
    std::lock_guard<std::recursive_mutex> lh_lock(g_lh_mutex);
    if (!g_lh.initialized) return;
    lh_csvr_sync_cvars();

    if (new_health <= 0 && g_lh.last_health > 0) {
        (void)LH_CSVR_ProcessDeath();
    } else if (new_health > 0 && g_lh.is_dead) {
        g_lh.is_dead = false;
    }
    g_lh.last_health = new_health;
}

void LH_CSVR_OnBatteryChanged(int new_armor, bool has_helmet) {
    std::lock_guard<std::recursive_mutex> lh_lock(g_lh_mutex);
    if (!g_lh.initialized) return;
    lh_csvr_sync_cvars();

    int prev = g_lh.last_armor;
    g_lh.last_armor = (new_armor >= 0) ? new_armor : 0;
    g_lh.has_helmet = has_helmet;

    if (new_armor > prev && new_armor > 0) {
        (void)LH_CSVR_ProcessPickup(LH_CSVR_PICKUP_ARMOR, lh_csvr_is_left_handed());
    } else if (prev > 0 && new_armor == 0 && (lh_now_ms() - g_lh.last_damage_ms < 200ULL)) {
        (void)lh_emit_kevlar_break();
    }
}

void LH_CSVR_OnDamageMsg(int armor_dmg, int health_dmg, uint32_t bits_damage, const float vec_from[3]) {
    std::lock_guard<std::recursive_mutex> lh_lock(g_lh_mutex);
    if (!g_lh.initialized) return;
    lh_csvr_sync_cvars();

    float origin[3];
    float view_ofs_z = 17.0f;
    lh_csvr_get_player_origin(origin, &view_ofs_z);

    (void)LH_CSVR_ProcessDamage(
        armor_dmg,
        health_dmg,
        bits_damage,
        vec_from,
        origin,
        view_ofs_z,
        lh_csvr_get_torso_yaw(),
        g_lh.last_armor,
        g_lh.last_health,
        g_lh.has_helmet,
        false
    );
}

void LH_CSVR_OnScreenFadeMsg(int r, int g, int b, int alpha, float duration_sec, float hold_sec) {
    std::lock_guard<std::recursive_mutex> lh_lock(g_lh_mutex);
    if (!g_lh.initialized) return;
    lh_csvr_sync_cvars();
    bool fb_on = (!g_lh_flashbang || g_lh_flashbang->value > 0.5f);
    (void)LH_CSVR_ProcessFlashbang(r, g, b, alpha, duration_sec, hold_sec, fb_on);
}

void LH_CSVR_OnFlashlightToggle(bool is_on) {
    std::lock_guard<std::recursive_mutex> lh_lock(g_lh_mutex);
    if (!g_lh.initialized) return;
    lh_csvr_sync_cvars();
    (void)LH_CSVR_ProcessFlashlight(is_on, lh_csvr_is_left_handed());
}

void LH_CSVR_OnWeaponFire(LH_CSVR_WeaponId weapon, bool alt_or_silenced, int elites_hand_override) {
    std::lock_guard<std::recursive_mutex> lh_lock(g_lh_mutex);
    if (!g_lh.initialized) return;
    if (weapon == LH_CSVR_WEAP_KNIFE_SWING ||
        weapon == LH_CSVR_WEAP_KNIFE_SLASH ||
        weapon == LH_CSVR_WEAP_KNIFE_STAB) {
        uint64_t now = lh_now_ms();
        if (now - g_lh.last_knife_ms < 80ULL) {
            return;
        }
        g_lh.last_knife_ms = now;
    }
    lh_csvr_sync_cvars();
    (void)LH_CSVR_ProcessWeaponFire(
        weapon,
        lh_csvr_is_left_handed(),
        lh_csvr_is_stabilised(),
        alt_or_silenced,
        elites_hand_override
    );
}

void LH_CSVR_OnKnifeAttack(bool is_stab, const float vec_src[3], const float vec_end[3]) {
    std::lock_guard<std::recursive_mutex> lh_lock(g_lh_mutex);
    if (!g_lh.initialized || !g_runfuncs) return;
    bool did_hit = false;
    if (lh_vec3_finite(vec_src) && lh_vec3_finite(vec_end) &&
        gEngfuncs.pEventAPI && gEngfuncs.pEventAPI->EV_PlayerTrace) {
        pmtrace_t tr;
        memset(&tr, 0, sizeof(tr));
        tr.fraction = 1.0f;
        cl_entity_t *local = gEngfuncs.GetLocalPlayer();
        int ignore_ent = local ? (local->index - 1) : -1;
        gEngfuncs.pEventAPI->EV_SetUpPlayerPrediction(false, true);
        gEngfuncs.pEventAPI->EV_PushPMStates();
        if (ignore_ent >= 0) {
            gEngfuncs.pEventAPI->EV_SetSolidPlayers(ignore_ent);
        }
        gEngfuncs.pEventAPI->EV_SetTraceHull(2);
        float src[3] = { vec_src[0], vec_src[1], vec_src[2] };
        float dst[3] = { vec_end[0], vec_end[1], vec_end[2] };
        gEngfuncs.pEventAPI->EV_PlayerTrace(src, dst, 0, -1, &tr);
        gEngfuncs.pEventAPI->EV_PopPMStates();
        did_hit = (tr.fraction < 1.0f);
    }
    LH_CSVR_WeaponId weap = LH_CSVR_WEAP_KNIFE_SWING;
    if (did_hit) {
        weap = is_stab ? LH_CSVR_WEAP_KNIFE_STAB : LH_CSVR_WEAP_KNIFE_SLASH;
    }
    LH_CSVR_OnWeaponFire(weap, false, LH_CSVR_ELITES_AUTO);
}

void LH_CSVR_OnGrenadeThrow(void) {
    std::lock_guard<std::recursive_mutex> lh_lock(g_lh_mutex);
    if (!g_lh.initialized || !g_runfuncs) return;
    LH_CSVR_OnWeaponFire(LH_CSVR_WEAP_GRENADE_THROW, false, LH_CSVR_ELITES_AUTO);
}

void LH_CSVR_OnExplosionEvent(const float explo_pos[3], float radius_scale) {
    std::lock_guard<std::recursive_mutex> lh_lock(g_lh_mutex);
    if (!g_lh.initialized) return;
    lh_csvr_sync_cvars();

    float origin[3];
    float view_ofs_z = 17.0f;
    lh_csvr_get_player_origin(origin, &view_ofs_z);

    (void)LH_CSVR_ProcessExplosion3D(
        explo_pos,
        radius_scale,
        origin,
        view_ofs_z,
        lh_csvr_get_torso_yaw()
    );
}

void LH_CSVR_OnC4Event(LH_CSVR_C4Event ev, const float bomb_pos[3]) {
    std::lock_guard<std::recursive_mutex> lh_lock(g_lh_mutex);
    if (!g_lh.initialized) return;
    lh_csvr_sync_cvars();

    float origin[3];
    lh_csvr_get_player_origin(origin, NULL);

    (void)LH_CSVR_ProcessC4(
        ev,
        bomb_pos,
        origin,
        lh_csvr_get_torso_yaw(),
        lh_csvr_is_left_handed()
    );
}

void LH_CSVR_OnPickupEvent(LH_CSVR_PickupKind kind) {
    std::lock_guard<std::recursive_mutex> lh_lock(g_lh_mutex);
    if (!g_lh.initialized) return;
    lh_csvr_sync_cvars();
    (void)LH_CSVR_ProcessPickup(kind, lh_csvr_is_left_handed());
}

void LH_CSVR_OnWeaponReload(void) {
    std::lock_guard<std::recursive_mutex> lh_lock(g_lh_mutex);
    if (!g_lh.initialized) return;
    lh_csvr_sync_cvars();
    (void)LH_CSVR_ProcessWeaponReload(lh_csvr_is_left_handed());
}

void LH_CSVR_OnWeaponSwitch(int new_weapon_id) {
    std::lock_guard<std::recursive_mutex> lh_lock(g_lh_mutex);
    if (!g_lh.initialized) return;
    if (new_weapon_id <= 0 || new_weapon_id == g_lh.last_weapon_id) {
        return;
    }
    int prev = g_lh.last_weapon_id;
    g_lh.last_weapon_id = new_weapon_id;
    if (prev == 0) {
        /* Initial spawn weapon assignment — avoid spurious switch click */
        return;
    }
    lh_csvr_sync_cvars();
    (void)LH_CSVR_ProcessWeaponSwitch(lh_csvr_is_left_handed());
}

void LH_CSVR_OnLanding(float fall_velocity) {
    std::lock_guard<std::recursive_mutex> lh_lock(g_lh_mutex);
    if (!g_lh.initialized) return;
    lh_csvr_sync_cvars();
    (void)LH_CSVR_ProcessLanding(fall_velocity);
}

void LH_CSVR_OnFootstep(bool is_left_foot, float volume) {
    std::lock_guard<std::recursive_mutex> lh_lock(g_lh_mutex);
    if (!g_lh.initialized) return;
    lh_csvr_sync_cvars();
    bool enabled = (g_lh_footsteps && g_lh_footsteps->value > 0.5f);
    (void)LH_CSVR_ProcessFootstep(is_left_foot, volume, enabled);
}

void LH_CSVR_OnDeathNoticeLocal(bool was_headshot, const char *weapon_name) {
    std::lock_guard<std::recursive_mutex> lh_lock(g_lh_mutex);
    (void)weapon_name;
    if (!g_lh.initialized) return;
    lh_csvr_sync_cvars();

    if (was_headshot) {
        lh_emit_lethal_headshot_notice();
    }
    (void)LH_CSVR_ProcessDeath();
}

void LH_CSVR_OnMoneyChanged(int old_money, int new_money) {
    std::lock_guard<std::recursive_mutex> lh_lock(g_lh_mutex);
    if (!g_lh.initialized) return;
    if (old_money > 0 && new_money < old_money && (old_money - new_money) >= 50) {
        lh_csvr_sync_cvars();
        (void)LH_CSVR_ProcessPickup(LH_CSVR_PICKUP_BUY_EQUIP, lh_csvr_is_left_handed());
    }
}

#else /* LH_STANDALONE_TEST */

void LH_CSVR_Init(void) {
    std::lock_guard<std::recursive_mutex> lh_lock(g_lh_mutex);
    LH_CSVR_ResetState();
    g_lh.initialized = true;
    (void)lh_udp_send_set_active_game("standalone-CSVR");
}

void LH_CSVR_Shutdown(void) {
    std::lock_guard<std::recursive_mutex> lh_lock(g_lh_mutex);
    lh_udp_shutdown();
    g_lh.initialized = false;
}

void LH_CSVR_OnFrame(void) {
    std::lock_guard<std::recursive_mutex> lh_lock(g_lh_mutex);}
void LH_CSVR_OnRoundStart(void) {
    std::lock_guard<std::recursive_mutex> lh_lock(g_lh_mutex);
    (void)lh_udp_send_set_active_game("standalone-CSVR");
    (void)LH_CSVR_ProcessRoundStart();
}
void LH_CSVR_OnHealthChanged(int new_health) {
    std::lock_guard<std::recursive_mutex> lh_lock(g_lh_mutex);
    if (new_health <= 0 && g_lh.last_health > 0) (void)LH_CSVR_ProcessDeath();
    else if (new_health > 0 && g_lh.is_dead) g_lh.is_dead = false;
    g_lh.last_health = new_health;
}
void LH_CSVR_OnBatteryChanged(int new_armor, bool has_helmet) {
    std::lock_guard<std::recursive_mutex> lh_lock(g_lh_mutex);
    int prev = g_lh.last_armor;
    g_lh.last_armor = (new_armor >= 0) ? new_armor : 0;
    g_lh.has_helmet = has_helmet;
    if (new_armor > prev && new_armor > 0) (void)LH_CSVR_ProcessPickup(LH_CSVR_PICKUP_ARMOR, false);
    else if (prev > 0 && new_armor == 0 && (lh_now_ms() - g_lh.last_damage_ms < 200ULL)) (void)lh_emit_kevlar_break();
}
void LH_CSVR_OnDamageMsg(int armor_dmg, int health_dmg, uint32_t bits_damage, const float vec_from[3]) {
    std::lock_guard<std::recursive_mutex> lh_lock(g_lh_mutex);
    const float origin[3] = { 0.0f, 0.0f, 0.0f };
    (void)LH_CSVR_ProcessDamage(armor_dmg, health_dmg, bits_damage, vec_from, origin, 17.0f, 0.0f, g_lh.last_armor, g_lh.last_health, g_lh.has_helmet, false);
}
void LH_CSVR_OnScreenFadeMsg(int r, int g, int b, int alpha, float duration_sec, float hold_sec) {
    std::lock_guard<std::recursive_mutex> lh_lock(g_lh_mutex);
    (void)LH_CSVR_ProcessFlashbang(r, g, b, alpha, duration_sec, hold_sec, true);
}
void LH_CSVR_OnFlashlightToggle(bool is_on) {
    std::lock_guard<std::recursive_mutex> lh_lock(g_lh_mutex); (void)LH_CSVR_ProcessFlashlight(is_on, false); }
void LH_CSVR_OnWeaponFire(LH_CSVR_WeaponId weapon, bool alt_or_silenced, int elites_hand_override) {
    std::lock_guard<std::recursive_mutex> lh_lock(g_lh_mutex);
    (void)LH_CSVR_ProcessWeaponFire(weapon, false, false, alt_or_silenced, elites_hand_override);
}
void LH_CSVR_OnKnifeAttack(bool is_stab, const float vec_src[3], const float vec_end[3]) {
    std::lock_guard<std::recursive_mutex> lh_lock(g_lh_mutex);
    (void)vec_src; (void)vec_end;
    (void)LH_CSVR_ProcessWeaponFire(is_stab ? LH_CSVR_WEAP_KNIFE_STAB : LH_CSVR_WEAP_KNIFE_SLASH, false, false, false, LH_CSVR_ELITES_AUTO);
}
void LH_CSVR_OnGrenadeThrow(void) {
    std::lock_guard<std::recursive_mutex> lh_lock(g_lh_mutex);
    (void)LH_CSVR_ProcessWeaponFire(LH_CSVR_WEAP_GRENADE_THROW, false, false, false, LH_CSVR_ELITES_AUTO);
}
void LH_CSVR_OnExplosionEvent(const float explo_pos[3], float radius_scale) {
    std::lock_guard<std::recursive_mutex> lh_lock(g_lh_mutex);
    const float origin[3] = { 0.0f, 0.0f, 0.0f };
    (void)LH_CSVR_ProcessExplosion3D(explo_pos, radius_scale, origin, 17.0f, 0.0f);
}
void LH_CSVR_OnC4Event(LH_CSVR_C4Event ev, const float bomb_pos[3]) {
    std::lock_guard<std::recursive_mutex> lh_lock(g_lh_mutex);
    const float origin[3] = { 0.0f, 0.0f, 0.0f };
    (void)LH_CSVR_ProcessC4(ev, bomb_pos, origin, 0.0f, false);
}
void LH_CSVR_OnPickupEvent(LH_CSVR_PickupKind kind) {
    std::lock_guard<std::recursive_mutex> lh_lock(g_lh_mutex); (void)LH_CSVR_ProcessPickup(kind, false); }
void LH_CSVR_OnWeaponReload(void) {
    std::lock_guard<std::recursive_mutex> lh_lock(g_lh_mutex); (void)LH_CSVR_ProcessWeaponReload(false); }
void LH_CSVR_OnWeaponSwitch(int new_weapon_id) {
    std::lock_guard<std::recursive_mutex> lh_lock(g_lh_mutex);
    if (new_weapon_id <= 0 || new_weapon_id == g_lh.last_weapon_id) return;
    int prev = g_lh.last_weapon_id;
    g_lh.last_weapon_id = new_weapon_id;
    if (prev != 0) (void)LH_CSVR_ProcessWeaponSwitch(false);
}
void LH_CSVR_OnLanding(float fall_velocity) {
    std::lock_guard<std::recursive_mutex> lh_lock(g_lh_mutex); (void)LH_CSVR_ProcessLanding(fall_velocity); }
void LH_CSVR_OnFootstep(bool is_left_foot, float volume) {
    std::lock_guard<std::recursive_mutex> lh_lock(g_lh_mutex); (void)LH_CSVR_ProcessFootstep(is_left_foot, volume, true); }
void LH_CSVR_OnDeathNoticeLocal(bool was_headshot, const char *weapon_name) {
    std::lock_guard<std::recursive_mutex> lh_lock(g_lh_mutex);
    (void)weapon_name;
    if (was_headshot) {
        lh_emit_lethal_headshot_notice();
    }
    (void)LH_CSVR_ProcessDeath();
}
void LH_CSVR_OnMoneyChanged(int old_money, int new_money) {
    std::lock_guard<std::recursive_mutex> lh_lock(g_lh_mutex);
    if (old_money > 0 && new_money < old_money && (old_money - new_money) >= 50)
        (void)LH_CSVR_ProcessPickup(LH_CSVR_PICKUP_BUY_EQUIP, false);
}

#endif /* LH_STANDALONE_TEST */
