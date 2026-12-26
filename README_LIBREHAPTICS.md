# CSVR + LibreHaptics (Counter-Strike 1.6 VR for Meta Quest)

Native **LibreHaptics (ABI v1.1 + LHFX v1.1)** integration for [Team-Beef-Studios/CSVR](https://github.com/Team-Beef-Studios/CSVR) (Counter-Strike 1.6 VR on Xash3D-FWGS + OpenXR, `arm64-v8a`), streaming strict 64-byte `LH_EventPacket` frames directly to **LibreHaptics Player Lite** (`org.librehaptics.player.quest`) over non-blocking local UDP (`127.0.0.1:19800`) with `:loom_service` OOM protection (`BIND_AUTO_CREATE | BIND_IMPORTANT`).

Because the entire native bridge runs cleanly inside **`libclient.so`** (with zero modifications to upstream engine/server submodules under `3rdparty/*`), full spatial haptics work seamlessly both **offline with YAPB bots** and on **online Counter-Strike 1.6 multiplayer servers**!

---

## Architecture Highlights

- **Pure Client-Side (`libclient.so`):** No server-side patches or engine submodule forks required. Full online compatibility + offline YAPB bot compatibility out of the box.
- **Zero Background Threads & Zero Hot-Path Heap Allocations:** All telemetry is synthesized synchronously on the main client thread with stack-allocated `LH_EventPacket` batches and independent monotonic rate limiters.
- **Non-Blocking POSIX UDP (`O_NONBLOCK` / `MSG_DONTWAIT`):** Missing or restarting LibreHaptics Player Lite never stalls VR frame pacing or spams console errors.
- **Pure GoldSrc -> TCS Unit Cylinder Projection:** Right-handed GoldSrc 3D world vectors (`+Z` up, `yaw = 0°` -> `+X` forward, `+Y` left) are projected relative to live HMD/torso yaw onto the normalized unit torso cylinder `(ux, y, uz)` without Z flattening or lateral packet duplication.
- **Explicit EMS Modality Control (`ABI v1.1`):** Sharp ballistic hits, headshots, knife hits, and firearm recoil kicks explicitly set `LH_FLAG_PREFER_EMS`; explosions, Kevlar shatters, Flashbang concussion/ringing, falls, death, knife air swings, grenade throws, C4 cues, heartbeat, pickups, reloads, and UI cues explicitly set `LH_FLAG_SUPPRESS_EMS`.
- **Full CS 1.6 Arsenal, ERM Vest Tuning & Dual-Hand Fidelity:** All 27 Counter-Strike 1.6 weapons tuned individually with ERM-ready torso decay (`>= 92 ms`) and weapon-class spatial spread progression (`Pistols < SMGs < Rifles < Shotguns & Snipers`, including **AWP** wide-wrap `spread = 1.22`, **Dual Elites** alternating Left/Right hand per shot, **USP / USPSilenced** & **M4A1 / M4A1Silenced**, **Glock-18** single vs burst, and two-handed stabilisation `vr_hand_active`). **DamageBullet** (`115 ms`), **KevlarBreak**, and equipment cues are tuned for clear ERM spin-up, while **DamageHeadshot** and **Flashbang** include an upper-chest/collarbone `LH_ZONE_TORSO` layer for vest-only setups.
- **Automatic Per-Game Pack Switching & Game Data Check:** `XashActivity.bindLibreHapticsService()` passes `game_id="standalone-CSVR"` and `package_name` to `:loom_service` (enabling automatic `packs/standalone-CSVR` activation and instant cleanup on exit), while `librehaptics-mod.json` declares `requiredGameDataPaths` (`/sdcard/xash/valve`, `/sdcard/xash/cstrike`) so Player Lite warns if retail CS 1.6 data is missing.
- **Backwards Compatibility Preserved:** Upstream `HapticsAPI` / `haptic_service.aar` remains intact.

---

## Installation on Meta Quest

### Option A — 1-Click via LibreHaptics Player Lite (Recommended)
1. Open **LibreHaptics Player Lite** on your Meta Quest and refresh the game catalog (`↻ GitHub`).
2. Select **CSVR (Counter-Strike 1.6 VR)** and tap **Install**.
   *(If stock CSVR from SideQuest is installed with a different signing key, uninstall it first — your `valve` and `cstrike` data in `/sdcard/xash/` are preserved.)*

### Option B — Manual Sideload (SideQuest / ADB)
1. Uninstall stock CSVR if installed with a different signing key (`adb uninstall com.lvonasek.csvr` — `/sdcard/xash/` is kept untouched).
2. Download `CSVR-1.0.7.1-arm64.apk` from **GitHub Releases** (or build locally) and install via SideQuest or ADB:
   ```bash
   ./install_to_quest.sh
   ```
3. Copy your retail Steam Counter-Strike 1.6 **`valve/`** and **`cstrike/`** folders to **`/sdcard/xash/`** on the Quest (or run `./install_to_quest.sh --sync-assets` with `$HL_DIR` pointing to your Steam Half-Life install).

### Running on Headset
1. Launch **LibreHaptics Player Lite** and connect your haptic vest/arms (TrueGear / bHaptics / OWO / DIY).
2. Launch **CSVR** — `XashActivity` automatically binds `:loom_service` (OOM protection) and `libclient.so` streams 64-byte `LH_EventPacket` frames to `127.0.0.1:19800`.

---

## Counter-Strike Console Variables & Commands (`config.cfg`)

| Cvar / Command | Default | Description |
|---|---|---|
| `lh_enable` | `"1"` | Enables / disables LibreHaptics UDP telemetry |
| `lh_host` | `"127.0.0.1"` | `UdpEventReceiver` target IP address |
| `lh_port` | `"19800"` | `UdpEventReceiver` target UDP port |
| `lh_intensity` | `"1.0"` | Global intensity multiplier (`0.0 .. 2.0`) |
| `lh_heartbeat` | `"1"` | Dynamic low-HP heartbeat (*lub-dub*, 72–126 BPM) when HP ≤ 30 (paused in spectator/dead/menu) |
| `lh_flashbang` | `"1"` | Head-zone concussion & ringing pulse on Flashbang whiteout |
| `lh_footsteps` | `"0"` | Optional subtle footstep pulses on the feet zone (off by default) |
| `lh_debug` | `"0"` | Logs outgoing packets and `hash=0x...` tags to console / `logcat` |
| `lh_status` | *(command)* | Prints socket state, endpoint, TX/error counts, active hand, stabilisation, HP/Kevlar/Helmet |
| `lh_test <effect>` | *(command)* | Triggers a diagnostic pulse: `front`, `back`, `left`, `right`, `headshot`, `kevlar`, `kevlar_break`, `flashbang`, `explosion`, `glock`, `usp`, `usp_silenced`, `deagle`, `elites`, `m3`, `xm1014`, `mp5`, `p90`, `ak47`, `m4a1`, `m4a1_silenced`, `awp`, `m249`, `knife_swing`, `knife_stab`, `c4_plant`, `c4_defuse`, `flashlight`, `heartbeat`, `death` *(plus `glock_burst`, `p228`, `fiveseven`, `mac10`, `tmp`, `ump45`, `galil`, `famas`, `sg552`, `aug`, `scout`, `g3sg1`, `sg550`, `knife_slash`, `grenade`, `c4_beep`, `buy`, `armor`, `weapon`, `ammo`, `reload`, `switch`, `stabilise`, `roundstart`, `landing`, `footstep`, `fall`)* |

---

## Custom `.lhfx` Overrides & Muting (`effect_hash`)

Every outgoing parametric `LH_EventPacket` stamps a deterministic 32-bit **FNV-1a (lowercase ASCII)** `effect_hash` at byte offset `0x3C`. Multi-packet batches (e.g. `AWP`, `AK47`, `Flashbang`, `DamageFall`, `C4Plant`) share the same `effect_hash` so `UdpEventReceiver` deduplicates `.lhfx` overrides cleanly, while distinct events (`KevlarBreak` vs `DamageKevlar`, `KnifeSwing` vs `KnifeSlash` vs `KnifeStab`, `USP` vs `USPSilenced`, `M4A1` vs `M4A1Silenced`) each carry their own unique hash.

| Category | Effect Tags (`metadata.id`, case-insensitive) |
|---|---|
| **3D Damage & Critical** | `DamageBullet`, `DamageKevlar`, `KevlarBreak`, `DamageHeadshot`, `DamageKnife`, `DamageExplosion`, `DamageFall`, `Flashbang`, `PlayerDeath` |
| **Pistols** | `Glock18`, `USP`, `USPSilenced`, `P228`, `FiveSeven`, `DesertEagle`, `DualElites` |
| **Shotguns** | `M3Shotgun`, `XM1014` |
| **SMGs** | `MAC10`, `TMP`, `MP5Navy`, `UMP45`, `P90` |
| **Assault Rifles** | `Galil`, `FAMAS`, `AK47`, `M4A1`, `M4A1Silenced`, `SG552`, `AUG` |
| **Snipers & LMG** | `Scout`, `AWP`, `G3SG1`, `SG550`, `M249` |
| **Melee & Throwables** | `KnifeSwing`, `KnifeSlash`, `KnifeStab`, `GrenadeThrow` |
| **C4, Environment & Movement** | `Explosion3D`, `C4Plant`, `C4Defuse`, `C4Beep`, `Landing`, `Footstep` |
| **Vitals & Equipment UI** | `HeartbeatLub`, `HeartbeatDub`, `Flashlight` *(canonical `0xE7060113`)*, `BuyEquip`, `PickupArmor`, `PickupWeapon`, `PickupAmmo`, `WeaponReload`, `WeaponSwitch`, `StabiliseLock`, `RoundStart` |

- **Zero setup required:** Without custom `.lhfx` packs installed, Player Lite renders built-in procedural synthesis automatically.
- **Inherit live 3D hit coordinates:** Set `spatial.default_position: null` with `spatial.mode: "tcs_point"` in your `.lhfx` asset to inherit live 3D impact coordinates from Counter-Strike 1.6.
- **Mute any effect:** Provide a matching `.lhfx` asset with all layers disabled (`"enabled": false`) or muted (`"is_muted": true`).

---

## Building & Running Tests

```bash
./build_csvr_lh.sh          # runs 486 C++17 unit + UDP loopback tests & builds signed Release APK
./build_csvr_lh.sh Debug    # builds Debug APK
```

### Release Signing
- Place a gitignored `keystore.properties` (`storeFile`, `storePassword`, `keyAlias`, `keyPassword`) at the repository root, or pass `-Pkey.store=... -Pkey.store.password=... -Pkey.alias=... -Pkey.alias.password=...` after `Release`.
- If omitted, release builds fall back to the local debug signing config so the APK remains installable and passes `apksigner verify`.

### Build Outputs
- `CSVR-1.0.7.1-arm64.apk` (staged at repository root for Release builds)
- `android/app/build/outputs/apk/release/app-release.apk`

---

## Disclaimer

This is an unofficial community integration and is not affiliated with, endorsed by, or sponsored by Valve Corporation. All trademarks belong to their respective owners.
