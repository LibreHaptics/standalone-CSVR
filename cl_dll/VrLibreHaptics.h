/**
 * LibreHaptics (Loom Engine) Spatial Telemetry & Synthesis Bridge for CSVR
 * File: VrLibreHaptics.h (ABI v1.1 + LHFX v1.1)
 *
 * Native client-side (libclient.so) integration for Counter-Strike 1.6 VR (CSVR):
 *   - Works seamlessly both offline with YAPB bots and on online CS 1.6 servers.
 *   - Streams strict 64-byte LH_EventPacket frames (single or batched N*64B)
 *     over non-blocking POSIX UDP (127.0.0.1:19800) to LibreHaptics Player Lite
 *     (:loom_service).
 *
 * Defensive modding guarantees:
 *   - Zero background threads (strictly synchronous main thread, monotonic rate-limited)
 *   - Zero heap allocations on hot path (stack-allocated LH_EventPacket batches)
 *   - Non-blocking UDP socket (O_NONBLOCK / MSG_DONTWAIT) with silent error isolation
 *   - Explicit EMS modality bits (LH_FLAG_PREFER_EMS vs LH_FLAG_SUPPRESS_EMS) on every packet
 */

#ifndef VR_LIBREHAPTICS_CSVR_H
#define VR_LIBREHAPTICS_CSVR_H

#include <stdint.h>
#include <stdbool.h>
#include "lh_udp_client.h"

#if defined(__GNUC__) || defined(__clang__)
#define LH_CSVR_API __attribute__((visibility("default")))
#else
#define LH_CSVR_API
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================================
 * Spatial Projection Types (GoldSrc +Z Up -> LibreHaptics TCS)
 * ============================================================================ */

typedef struct {
    float   x;
    float   y;
    float   z;
    uint8_t zone_hint;
    bool    is_headshot;
} LH_CSVR_TcsHitPoint;

/* ============================================================================
 * Counter-Strike 1.6 Arsenal & Event Enumerations
 * ============================================================================ */

typedef enum {
    LH_CSVR_WEAP_NONE = 0,

    /* Pistols (6) */
    LH_CSVR_WEAP_GLOCK18,
    LH_CSVR_WEAP_USP,
    LH_CSVR_WEAP_P228,
    LH_CSVR_WEAP_FIVESEVEN,
    LH_CSVR_WEAP_DEAGLE,
    LH_CSVR_WEAP_ELITES,

    /* Shotguns (2) */
    LH_CSVR_WEAP_M3,
    LH_CSVR_WEAP_XM1014,

    /* Submachine Guns (5) */
    LH_CSVR_WEAP_MAC10,
    LH_CSVR_WEAP_TMP,
    LH_CSVR_WEAP_MP5N,
    LH_CSVR_WEAP_UMP45,
    LH_CSVR_WEAP_P90,

    /* Assault Rifles (6) */
    LH_CSVR_WEAP_GALIL,
    LH_CSVR_WEAP_FAMAS,
    LH_CSVR_WEAP_AK47,
    LH_CSVR_WEAP_M4A1,
    LH_CSVR_WEAP_SG552,
    LH_CSVR_WEAP_AUG,

    /* Sniper Rifles & Heavy LMG (5) */
    LH_CSVR_WEAP_SCOUT,
    LH_CSVR_WEAP_AWP,
    LH_CSVR_WEAP_G3SG1,
    LH_CSVR_WEAP_SG550,
    LH_CSVR_WEAP_M249,

    /* Melee & Throwables (4) */
    LH_CSVR_WEAP_KNIFE_SWING,
    LH_CSVR_WEAP_KNIFE_SLASH,
    LH_CSVR_WEAP_KNIFE_STAB,
    LH_CSVR_WEAP_GRENADE_THROW
} LH_CSVR_WeaponId;

/* Dual Elites hand selector */
typedef enum {
    LH_CSVR_ELITES_AUTO  = -1, /* Auto-alternate Left / Right per shot */
    LH_CSVR_ELITES_LEFT  =  0,
    LH_CSVR_ELITES_RIGHT =  1
} LH_CSVR_ElitesHand;

/* C4 objective events */
typedef enum {
    LH_CSVR_C4_PLANT  = 0,
    LH_CSVR_C4_DEFUSE = 1,
    LH_CSVR_C4_BEEP   = 2
} LH_CSVR_C4Event;

/* Pickup / Equipment categories (each with its own independent debouncer) */
typedef enum {
    LH_CSVR_PICKUP_BUY_EQUIP = 0,
    LH_CSVR_PICKUP_ARMOR     = 1,
    LH_CSVR_PICKUP_WEAPON    = 2,
    LH_CSVR_PICKUP_AMMO      = 3
} LH_CSVR_PickupKind;

/* ============================================================================
 * Engine Lifecycle & Thin Client-DLL Hook Entry Points (libclient.so)
 * ============================================================================ */

LH_CSVR_API void LH_CSVR_Init(void);
LH_CSVR_API void LH_CSVR_Shutdown(void);
LH_CSVR_API void LH_CSVR_ResetState(void);
LH_CSVR_API void LH_CSVR_OnFrame(void);
LH_CSVR_API void LH_CSVR_OnRoundStart(void);

/* HUD & Message Hooks (called from cl_dll sources) */
LH_CSVR_API void LH_CSVR_OnHealthChanged(int new_health);
LH_CSVR_API void LH_CSVR_OnBatteryChanged(int new_armor, bool has_helmet);
LH_CSVR_API void LH_CSVR_OnDamageMsg(int armor_dmg, int health_dmg, uint32_t bits_damage, const float vec_from[3]);
LH_CSVR_API void LH_CSVR_OnScreenFadeMsg(int r, int g, int b, int alpha, float duration_sec, float hold_sec);
LH_CSVR_API void LH_CSVR_OnFlashlightToggle(bool is_on);
LH_CSVR_API void LH_CSVR_OnWeaponFire(LH_CSVR_WeaponId weapon, bool alt_or_silenced, int elites_hand_override);
LH_CSVR_API void LH_CSVR_OnKnifeAttack(bool is_stab, const float vec_src[3], const float vec_end[3]);
LH_CSVR_API void LH_CSVR_OnGrenadeThrow(void);
LH_CSVR_API void LH_CSVR_OnExplosionEvent(const float explo_pos[3], float radius_scale);
LH_CSVR_API void LH_CSVR_OnC4Event(LH_CSVR_C4Event ev, const float bomb_pos[3]);
LH_CSVR_API void LH_CSVR_OnPickupEvent(LH_CSVR_PickupKind kind);
LH_CSVR_API void LH_CSVR_OnWeaponReload(void);
LH_CSVR_API void LH_CSVR_OnWeaponSwitch(int new_weapon_id);
LH_CSVR_API void LH_CSVR_OnLanding(float fall_velocity);
LH_CSVR_API void LH_CSVR_OnFootstep(bool is_left_foot, float volume);
LH_CSVR_API void LH_CSVR_OnDeathNoticeLocal(bool was_headshot, const char *weapon_name);
LH_CSVR_API void LH_CSVR_OnMoneyChanged(int old_money, int new_money);

/* ============================================================================
 * Pure Testable Entry Points (shared by hooks & host -DLH_STANDALONE_TEST)
 * ============================================================================ */

/**
 * Projects a GoldSrc world-space delta (sourcePos - playerChestPos, +Z up,
 * yaw=0 -> forward=+X, left=+Y) onto the pure LibreHaptics TCS unit cylinder
 * (-X Left / +X Right, -Y Waist / +Y Head, -Z Back / +Z Front).
 */
LH_CSVR_API LH_CSVR_TcsHitPoint LH_CSVR_ProjectWorldDelta(
    float dx,
    float dy,
    float dz,
    float torso_yaw_deg,
    bool  has_exact_height
);

/**
 * Processes CS 1.6 directional damage, Kevlar/Helmet absorption, KevlarBreak,
 * headshots, knife slashes, explosions, and falls.
 */
LH_CSVR_API bool LH_CSVR_ProcessDamage(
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
);

/**
 * Processes Flashbang whiteout blind pulse on LH_ZONE_HEAD (LH_FLAG_HEADSHOT | LH_FLAG_SUPPRESS_EMS).
 */
LH_CSVR_API bool LH_CSVR_ProcessFlashbang(
    int   r,
    int   g,
    int   b,
    int   alpha,
    float duration_sec,
    float hold_sec,
    bool  flashbang_enabled
);

/**
 * Processes local player death pulse (central torso, BYPASS_LIMITER | SUPPRESS_EMS).
 * Guards against duplicate death pulses and subsequent post-mortem Damage packets.
 */
LH_CSVR_API bool LH_CSVR_ProcessDeath(void);

/**
 * Processes weapon recoil / melee / grenade throw for all 27 CS 1.6 weapons.
 * - alt_or_silenced:
 *     * Glock18: true = 3-round burst mode, false = semi-auto
 *     * USP / M4A1: true = silencer attached, false = unsilenced
 * - elites_hand_override:
 *     * For LH_CSVR_WEAP_ELITES: LH_CSVR_ELITES_LEFT (0), LH_CSVR_ELITES_RIGHT (1),
 *       or LH_CSVR_ELITES_AUTO (-1) to auto-alternate left/right on every shot.
 */
LH_CSVR_API bool LH_CSVR_ProcessWeaponFire(
    LH_CSVR_WeaponId weapon,
    bool             is_left_hand,
    bool             is_stabilised,
    bool             alt_or_silenced,
    int              elites_hand_override
);

/**
 * Processes a nearby 3D HE grenade / C4 explosion with quadratic distance falloff
 * and automatic deduplication when the player already took direct Damage.
 */
LH_CSVR_API bool LH_CSVR_ProcessExplosion3D(
    const float explo_pos[3],
    float       radius_scale,
    const float player_origin[3],
    float       view_ofs_z,
    float       torso_yaw_deg
);

/**
 * Processes C4 plant, defuse, or proximity countdown beep.
 */
LH_CSVR_API bool LH_CSVR_ProcessC4(
    LH_CSVR_C4Event ev,
    const float     bomb_pos[3],
    const float     player_origin[3],
    float           torso_yaw_deg,
    bool            is_left_hand
);

/**
 * Processes canonical Flashlight toggle (tag "Flashlight" -> 0xE7060113).
 */
LH_CSVR_API bool LH_CSVR_ProcessFlashlight(bool is_on, bool is_left_hand);

/**
 * Processes BuyEquip / PickupArmor / PickupWeapon / PickupAmmo with independent debouncers.
 */
LH_CSVR_API bool LH_CSVR_ProcessPickup(LH_CSVR_PickupKind kind, bool is_left_hand);

/**
 * Processes WeaponReload / WeaponSwitch / StabiliseLock / RoundStart / Landing / Footstep.
 */
LH_CSVR_API bool LH_CSVR_ProcessWeaponReload(bool is_left_hand);
LH_CSVR_API bool LH_CSVR_ProcessWeaponSwitch(bool is_left_hand);
LH_CSVR_API bool LH_CSVR_ProcessStabiliseLock(bool locked, bool is_left_hand);
LH_CSVR_API bool LH_CSVR_ProcessRoundStart(void);
LH_CSVR_API bool LH_CSVR_ProcessLanding(float fall_velocity);
LH_CSVR_API bool LH_CSVR_ProcessFootstep(bool is_left_foot, float volume, bool footsteps_enabled);

/**
 * Per-frame vitals & VR state processor (dynamic low-HP heartbeat 72..126 BPM,
 * paused in spectator/menu/dead state, plus 2H stabilisation lock edge detection).
 */
LH_CSVR_API void LH_CSVR_ProcessFrameState(
    uint64_t now_ms,
    bool     in_game,
    bool     is_dead,
    bool     is_spectator,
    int      health,
    int      armor,
    bool     is_left_hand,
    bool     is_stabilised,
    bool     heartbeat_enabled
);

/**
 * Console diagnostic test trigger (`lh_test <effect>`).
 */
LH_CSVR_API bool LH_CSVR_TriggerTestEffect(
    const char *effect_name,
    bool        is_left_hand,
    bool        is_stabilised
);

#ifdef LH_STANDALONE_TEST
LH_CSVR_API void LH_CSVR_SetTestNowMs(uint64_t now_ms);
#endif

#ifdef __cplusplus
}
#endif

#endif /* VR_LIBREHAPTICS_CSVR_H */
