/**
 * LibreHaptics ABI v1.1 + LHFX v1.1 Unit & UDP Loopback Test Suite for CSVR
 * File: test_lh_csvr.cpp
 *
 * Build & run:
 *   g++ -std=c++17 -Wall -Wextra -Werror -O2 -DLH_STANDALONE_TEST \
 *       -Icl_dll test_lh_csvr.cpp cl_dll/VrLibreHaptics.cpp -lm -o test_lh_csvr
 *   ./test_lh_csvr
 */

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cmath>
#include <cstdint>
#include <vector>
#include <string>

#include <unistd.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <sys/time.h>

#include "VrLibreHaptics.h"

/* ============================================================================
 * Minimal Test Harness & Real Loopback UDP Capture
 * ============================================================================ */

static int g_pass = 0;
static int g_fail = 0;

#define CHECK(cond, msg) do { \
    if (cond) { \
        ++g_pass; \
    } else { \
        ++g_fail; \
        std::fprintf(stderr, "[FAIL] %s:%d: %s (%s)\n", __FILE__, __LINE__, (msg), #cond); \
    } \
} while (0)

#define CHECK_NEAR(a, b, eps, msg) CHECK(std::fabs((a) - (b)) <= (eps), msg)

struct UdpCapture {
    int      fd   = -1;
    uint16_t port = 0;

    bool open() {
        fd = socket(AF_INET, SOCK_DGRAM, 0);
        if (fd < 0) return false;

        struct sockaddr_in addr;
        std::memset(&addr, 0, sizeof(addr));
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = 0; /* ephemeral port */

        if (bind(fd, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)) != 0) {
            close(fd);
            fd = -1;
            return false;
        }

        socklen_t len = sizeof(addr);
        if (getsockname(fd, reinterpret_cast<struct sockaddr *>(&addr), &len) != 0) {
            close(fd);
            fd = -1;
            return false;
        }
        port = ntohs(addr.sin_port);

        struct timeval tv;
        tv.tv_sec = 0;
        tv.tv_usec = 30000; /* 30 ms poll timeout */
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        return true;
    }

    void close_socket() {
        if (fd >= 0) {
            close(fd);
            fd = -1;
        }
    }

    void drain() {
        uint8_t buf[1024];
        while (recv(fd, buf, sizeof(buf), MSG_DONTWAIT) > 0) {}
    }

    std::vector<LH_EventPacket> recv_one_datagram() {
        std::vector<LH_EventPacket> out;
        uint8_t buf[LH_UDP_MAX_BATCH_PACKETS * LH_PACKET_SIZE_BYTES];
        ssize_t n = recv(fd, buf, sizeof(buf), 0);
        if (n <= 0 || (n % LH_PACKET_SIZE_BYTES) != 0) {
            return out;
        }
        size_t count = static_cast<size_t>(n) / LH_PACKET_SIZE_BYTES;
        out.resize(count);
        std::memcpy(out.data(), buf, static_cast<size_t>(n));
        return out;
    }

    std::vector<LH_EventPacket> recv_all_available() {
        std::vector<LH_EventPacket> all;
        while (true) {
            auto dg = recv_one_datagram();
            if (dg.empty()) break;
            all.insert(all.end(), dg.begin(), dg.end());
        }
        return all;
    }
};

static bool has_explicit_ems_bit(uint16_t flags) {
    bool prefer   = (flags & LH_FLAG_PREFER_EMS) != 0;
    bool suppress = (flags & LH_FLAG_SUPPRESS_EMS) != 0;
    return (prefer != suppress); /* Strictly XOR: exactly one modality bit set */
}

/* ============================================================================
 * Tests
 * ============================================================================ */

static void test_abi_and_fnv1a() {
    CHECK(sizeof(LH_EventPacket) == 64, "LH_EventPacket size must be 64 bytes");
    CHECK(offsetof(LH_EventPacket, payload.synth.effect_hash) == 60, "effect_hash must be at offset 0x3C (60)");

    CHECK(lh_fnv1a_hash("Flashlight") == 0xE7060113u, "FNV-1a parity vector: Flashlight == 0xE7060113");
    CHECK(lh_fnv1a_hash("FLASHLIGHT") == 0xE7060113u, "FNV-1a must be case-insensitive ASCII");
    CHECK(lh_fnv1a_hash("Shotgun2x")  == 0x850757E7u, "FNV-1a parity vector: Shotgun2x == 0x850757E7");
    CHECK(lh_fnv1a_hash(nullptr) == 0u, "FNV-1a(NULL) == 0");
    CHECK(lh_fnv1a_hash("")      == 0u, "FNV-1a(\"\") == 0");
}

static void test_tcs_projection() {
    /* Yaw 0 deg: GoldSrc +X forward, +Y left, -Y right, +Z up */
    LH_CSVR_TcsHitPoint front = LH_CSVR_ProjectWorldDelta(100.0f, 0.0f, 0.0f, 0.0f, true);
    CHECK_NEAR(front.x, 0.0f, 0.02f, "Front X ~ 0");
    CHECK_NEAR(front.z, 1.0f, 0.02f, "Front Z ~ +1");
    CHECK(front.zone_hint == LH_ZONE_TORSO, "Front zone Torso");

    LH_CSVR_TcsHitPoint back = LH_CSVR_ProjectWorldDelta(-100.0f, 0.0f, 0.0f, 0.0f, true);
    CHECK_NEAR(back.x, 0.0f, 0.02f, "Back X ~ 0");
    CHECK_NEAR(back.z, -1.0f, 0.02f, "Back Z ~ -1");

    LH_CSVR_TcsHitPoint left = LH_CSVR_ProjectWorldDelta(0.0f, 100.0f, 0.0f, 0.0f, true);
    CHECK_NEAR(left.x, -1.0f, 0.02f, "Left X ~ -1");
    CHECK_NEAR(left.z,  0.0f, 0.02f, "Pure unit cylinder: Left Z ~ 0 (no Z flattening)");

    LH_CSVR_TcsHitPoint right = LH_CSVR_ProjectWorldDelta(0.0f, -100.0f, 0.0f, 0.0f, true);
    CHECK_NEAR(right.x, 1.0f, 0.02f, "Right X ~ +1");
    CHECK_NEAR(right.z, 0.0f, 0.02f, "Pure unit cylinder: Right Z ~ 0");

    /* Yaw 90 deg: facing +Y; +Y is Front (+Z TCS), +X is Right (+X TCS) */
    LH_CSVR_TcsHitPoint yaw90_front = LH_CSVR_ProjectWorldDelta(0.0f, 100.0f, 0.0f, 90.0f, true);
    CHECK_NEAR(yaw90_front.x, 0.0f, 0.02f, "Yaw 90 Front X ~ 0");
    CHECK_NEAR(yaw90_front.z, 1.0f, 0.02f, "Yaw 90 Front Z ~ +1");

    LH_CSVR_TcsHitPoint yaw90_right = LH_CSVR_ProjectWorldDelta(100.0f, 0.0f, 0.0f, 90.0f, true);
    CHECK_NEAR(yaw90_right.x, 1.0f, 0.02f, "Yaw 90 Right X ~ +1");
    CHECK_NEAR(yaw90_right.z, 0.0f, 0.02f, "Yaw 90 Right Z ~ 0");

    /* Head & Feet anchors */
    LH_CSVR_TcsHitPoint head = LH_CSVR_ProjectWorldDelta(50.0f, 0.0f, 24.0f, 0.0f, true);
    CHECK(head.zone_hint == LH_ZONE_HEAD && head.is_headshot, "High delta maps to LH_ZONE_HEAD");
    CHECK_NEAR(head.y, 1.35f, 0.01f, "Head Y == +1.35");

    LH_CSVR_TcsHitPoint feet = LH_CSVR_ProjectWorldDelta(50.0f, 0.0f, -30.0f, 0.0f, true);
    CHECK(feet.zone_hint == LH_ZONE_FEET, "Low delta maps to LH_ZONE_FEET");
    CHECK_NEAR(feet.y, -1.25f, 0.01f, "Feet Y == -1.25");

    /* NaN safety */
    LH_CSVR_TcsHitPoint nan_pt = LH_CSVR_ProjectWorldDelta(NAN, INFINITY, -NAN, 0.0f, true);
    CHECK(std::isfinite(nan_pt.x) && std::isfinite(nan_pt.y) && std::isfinite(nan_pt.z), "NaN inputs stay finite");
}

static void test_damage_kevlar_headshot_death(UdpCapture &cap) {
    LH_CSVR_ResetState();
    cap.drain();
    const float origin[3] = { 0.0f, 0.0f, 0.0f };

    /* 1. Side bullet hit -> single packet on pure unit cylinder (no flank duplication!) */
    const float left_src[3] = { 0.0f, 100.0f, 10.0f };
    CHECK(LH_CSVR_ProcessDamage(0, 20, (1u << 1), left_src, origin, 17.0f, 0.0f, 0, 100, false, false), "Left bullet damage sent");
    auto pkts = cap.recv_one_datagram();
    CHECK(pkts.size() == 1, "Side hit emits exactly 1 packet (no flank duplication)");
    if (pkts.size() == 1) {
        CHECK(pkts[0].bus_id == LH_BUS_CRITICAL_IMPACT, "Damage bus CriticalImpact");
        CHECK(pkts[0].payload.synth.effect_hash == lh_fnv1a_hash("DamageBullet"), "Tag DamageBullet");
        CHECK((pkts[0].flags & LH_FLAG_PENETRATION) == 0, "Normal C.1 DamageBullet must NOT set LH_FLAG_PENETRATION");
        CHECK_NEAR(pkts[0].entry_pos[0], -1.0f, 0.05f, "Left hit X ~ -1.0");
        CHECK_NEAR(pkts[0].entry_pos[2],  0.0f, 0.05f, "Left hit Z ~ 0.0");
        CHECK((pkts[0].flags & LH_FLAG_SUPPRESS_EMS) != 0 && has_explicit_ems_bit(pkts[0].flags), "DamageBullet torso packet suppresses EMS");
    }

    /* 2. Kevlar majority + KevlarBreak (must have distinct hashes!) */
    cap.drain();
    const float front_src[3] = { 100.0f, 0.0f, 10.0f };
    CHECK(LH_CSVR_ProcessDamage(15, 5, (1u << 1), front_src, origin, 17.0f, 0.0f, 15, 100, true, false), "Kevlar break damage sent");
    auto dg1 = cap.recv_one_datagram();
    auto dg2 = cap.recv_one_datagram();
    CHECK(dg1.size() == 1, "DamageKevlar datagram received");
    CHECK(dg2.size() == 1, "KevlarBreak separate datagram received");
    if (dg1.size() == 1 && dg2.size() == 1) {
        CHECK(dg1[0].payload.synth.effect_hash == lh_fnv1a_hash("DamageKevlar"), "First packet is DamageKevlar");
        CHECK((dg1[0].flags & LH_FLAG_PENETRATION) == 0, "DamageKevlar must NOT set LH_FLAG_PENETRATION");
        CHECK(dg2[0].payload.synth.effect_hash == lh_fnv1a_hash("KevlarBreak"), "Second packet is KevlarBreak");
        CHECK(dg1[0].payload.synth.effect_hash != dg2[0].payload.synth.effect_hash, "DamageKevlar and KevlarBreak have distinct hashes");
        CHECK((dg2[0].flags & LH_FLAG_SUPPRESS_EMS) != 0 && has_explicit_ems_bit(dg2[0].flags), "KevlarBreak suppresses EMS");
    }

    /* 3. Headshot (Head + Upper-Chest collarbone batch for vest-only players) */
    cap.drain();
    const float head_src[3] = { 80.0f, 0.0f, 35.0f };
    CHECK(LH_CSVR_ProcessDamage(10, 40, (1u << 1), head_src, origin, 17.0f, 0.0f, 80, 100, true, false), "Headshot sent");
    pkts = cap.recv_one_datagram();
    CHECK(pkts.size() == 2, "Headshot emits Head + Torso collar batch");
    if (pkts.size() == 2) {
        CHECK(pkts[0].zone_hint == LH_ZONE_HEAD, "Headshot[0] zone LH_ZONE_HEAD");
        CHECK((pkts[0].flags & LH_FLAG_HEADSHOT) != 0, "Headshot[0] flag set");
        CHECK((pkts[0].flags & LH_FLAG_SUPPRESS_EMS) != 0 && has_explicit_ems_bit(pkts[0].flags), "Headshot[0] suppresses EMS");
        CHECK(pkts[1].zone_hint == LH_ZONE_TORSO, "Headshot[1] collar punch on LH_ZONE_TORSO");
        CHECK((pkts[1].flags & LH_FLAG_SUPPRESS_EMS) != 0 && has_explicit_ems_bit(pkts[1].flags), "Headshot[1] suppresses EMS");
        CHECK(pkts[0].payload.synth.effect_hash == lh_fnv1a_hash("DamageHeadshot"), "Tag DamageHeadshot");
        CHECK(pkts[0].payload.synth.effect_hash == pkts[1].payload.synth.effect_hash, "Headshot batch shares hash");
    }

    /* 4. Knife damage */
    cap.drain();
    CHECK(LH_CSVR_ProcessDamage(0, 35, (1u << 2), front_src, origin, 17.0f, 0.0f, 0, 100, false, false), "Knife damage sent");
    pkts = cap.recv_one_datagram();
    CHECK(pkts.size() == 1 && pkts[0].payload.synth.effect_hash == lh_fnv1a_hash("DamageKnife"), "Tag DamageKnife");
    if (pkts.size() == 1) {
        CHECK((pkts[0].flags & LH_FLAG_SUPPRESS_EMS) != 0 && has_explicit_ems_bit(pkts[0].flags), "DamageKnife torso packet suppresses EMS");
    }

    /* 5. Explosion damage (BYPASS_LIMITER | SUPPRESS_EMS) */
    cap.drain();
    CHECK(LH_CSVR_ProcessDamage(10, 45, (1u << 6), front_src, origin, 17.0f, 0.0f, 50, 100, false, false), "Explosion damage sent");
    pkts = cap.recv_one_datagram();
    CHECK(pkts.size() == 1 && pkts[0].payload.synth.effect_hash == lh_fnv1a_hash("DamageExplosion"), "Tag DamageExplosion");
    if (pkts.size() == 1) {
        CHECK((pkts[0].flags & LH_FLAG_BYPASS_LIMITER) != 0, "DamageExplosion bypasses limiter");
        CHECK((pkts[0].flags & LH_FLAG_SUPPRESS_EMS) != 0 && has_explicit_ems_bit(pkts[0].flags), "DamageExplosion suppresses EMS");
    }

    /* 6. Fall damage (Feet + Waist, SUPPRESS_EMS) */
    cap.drain();
    CHECK(LH_CSVR_ProcessDamage(0, 24, (1u << 5), nullptr, origin, 17.0f, 0.0f, 0, 100, false, false), "Fall damage sent");
    pkts = cap.recv_one_datagram();
    CHECK(pkts.size() == 2, "Fall damage emits Feet + Waist batch");
    if (pkts.size() == 2) {
        CHECK(pkts[0].zone_hint == LH_ZONE_FEET && pkts[1].zone_hint == LH_ZONE_TORSO, "Fall damage zones Feet + Torso");
        CHECK(pkts[0].payload.synth.effect_hash == lh_fnv1a_hash("DamageFall"), "Fall hash matches");
        CHECK(pkts[0].payload.synth.effect_hash == pkts[1].payload.synth.effect_hash, "Fall batch shares hash");
        CHECK((pkts[0].flags & LH_FLAG_SUPPRESS_EMS) != 0 && (pkts[1].flags & LH_FLAG_SUPPRESS_EMS) != 0, "Fall suppresses EMS");
    }

    /* 7. Clean lethal death ordering & post-mortem Damage suppression */
    cap.drain();
    CHECK(LH_CSVR_ProcessDamage(0, 30, (1u << 1), front_src, origin, 17.0f, 0.0f, 0, 25, false, false), "Lethal hit sent");
    auto lethal_hit = cap.recv_one_datagram();
    auto death_dg   = cap.recv_one_datagram();
    CHECK(lethal_hit.size() == 1 && lethal_hit[0].payload.synth.effect_hash == lh_fnv1a_hash("DamageBullet"), "Lethal hit arrives first");
    CHECK(death_dg.size() == 1 && death_dg[0].payload.synth.effect_hash == lh_fnv1a_hash("PlayerDeath"), "PlayerDeath arrives second");
    if (death_dg.size() == 1) {
        CHECK((death_dg[0].flags & LH_FLAG_BYPASS_LIMITER) != 0, "PlayerDeath sets BYPASS_LIMITER");
        CHECK((death_dg[0].flags & LH_FLAG_SUPPRESS_EMS) != 0 && has_explicit_ems_bit(death_dg[0].flags), "PlayerDeath sets SUPPRESS_EMS");
        CHECK_NEAR(death_dg[0].entry_pos[2], 0.0f, 0.01f, "PlayerDeath is central torso (z=0)");
    }

    /* Post-mortem damage must be suppressed until RoundStart */
    CHECK(!LH_CSVR_ProcessDamage(0, 15, (1u << 1), front_src, origin, 17.0f, 0.0f, 0, 0, false, false), "Post-mortem Damage suppressed");
    CHECK(!LH_CSVR_ProcessDeath(), "Duplicate PlayerDeath suppressed");

    /* RoundStart resets dead flag */
    cap.drain();
    CHECK(LH_CSVR_ProcessRoundStart(), "RoundStart emitted");
    auto rs = cap.recv_one_datagram();
    CHECK(rs.size() == 1 && rs[0].payload.synth.effect_hash == lh_fnv1a_hash("RoundStart"), "RoundStart tag verified");
    CHECK(LH_CSVR_ProcessDamage(0, 10, (1u << 1), front_src, origin, 17.0f, 0.0f, 0, 100, false, false), "Damage re-enabled after RoundStart");
    cap.drain();
}

static void test_flashbang(UdpCapture &cap) {
    LH_CSVR_ResetState();
    cap.drain();

    /* Non-white fade (red blood tint) must NOT trigger Flashbang */
    CHECK(!LH_CSVR_ProcessFlashbang(255, 20, 20, 200, 1.5f, 0.5f, true), "Non-white fade ignored");
    /* Disabled cvar must NOT trigger Flashbang */
    CHECK(!LH_CSVR_ProcessFlashbang(255, 255, 255, 255, 3.0f, 2.0f, false), "Flashbang disabled respected");

    /* Full white flashbang -> 2x LH_ZONE_HEAD + 1x LH_ZONE_TORSO upper chest wave */
    CHECK(LH_CSVR_ProcessFlashbang(255, 255, 255, 255, 3.5f, 2.0f, true), "White flashbang emitted");
    auto pkts = cap.recv_one_datagram();
    CHECK(pkts.size() == 3, "Flashbang batch has 3 packets (2 Head + 1 Torso wave)");
    if (pkts.size() == 3) {
        for (size_t i = 0; i < 2; i++) {
            CHECK(pkts[i].zone_hint == LH_ZONE_HEAD, "Flashbang[0..1] on LH_ZONE_HEAD");
            CHECK_NEAR(pkts[i].entry_pos[1], 1.35f, 0.01f, "Flashbang Head Y=+1.35");
            CHECK((pkts[i].flags & LH_FLAG_HEADSHOT) != 0, "Flashbang Head sets LH_FLAG_HEADSHOT");
        }
        CHECK(pkts[2].zone_hint == LH_ZONE_TORSO, "Flashbang[2] upper-chest shockwave on LH_ZONE_TORSO");
        for (const auto &p : pkts) {
            CHECK((p.flags & LH_FLAG_SUPPRESS_EMS) != 0 && has_explicit_ems_bit(p.flags), "Flashbang sets SUPPRESS_EMS");
            CHECK(p.payload.synth.effect_hash == lh_fnv1a_hash("Flashbang"), "Flashbang hash matches");
        }
    }
}

static void test_weapons_arsenal(UdpCapture &cap) {
    LH_CSVR_ResetState();
    cap.drain();

    /* 1. DualElites alternation L / R */
    CHECK(LH_CSVR_ProcessWeaponFire(LH_CSVR_WEAP_ELITES, false, false, false, LH_CSVR_ELITES_AUTO), "Elites shot 1");
    auto e1 = cap.recv_one_datagram();
    CHECK(LH_CSVR_ProcessWeaponFire(LH_CSVR_WEAP_ELITES, false, false, false, LH_CSVR_ELITES_AUTO), "Elites shot 2");
    auto e2 = cap.recv_one_datagram();
    CHECK(e1.size() == 2 && e2.size() == 2, "DualElites emits arm + shoulder batch");
    if (e1.size() == 2 && e2.size() == 2) {
        CHECK(e1[0].zone_hint != e2[0].zone_hint, "DualElites alternates hand zones");
        CHECK(
            (e1[0].zone_hint == LH_ZONE_ARM_RIGHT && e2[0].zone_hint == LH_ZONE_ARM_LEFT) ||
            (e1[0].zone_hint == LH_ZONE_ARM_LEFT  && e2[0].zone_hint == LH_ZONE_ARM_RIGHT),
            "DualElites alternates ARM_LEFT <-> ARM_RIGHT"
        );
        CHECK(e1[0].entry_pos[0] * e2[0].entry_pos[0] < 0.0f, "DualElites alternates arm X sign");
        CHECK(e1[0].payload.synth.effect_hash == lh_fnv1a_hash("DualElites"), "DualElites hash");
    }

    /* 2. USP vs USPSilenced */
    CHECK(LH_CSVR_ProcessWeaponFire(LH_CSVR_WEAP_USP, false, false, false, LH_CSVR_ELITES_AUTO), "USP unsilenced");
    auto usp_loud = cap.recv_one_datagram();
    CHECK(LH_CSVR_ProcessWeaponFire(LH_CSVR_WEAP_USP, false, false, true, LH_CSVR_ELITES_AUTO), "USP silenced");
    auto usp_sil = cap.recv_one_datagram();
    CHECK(usp_loud.size() >= 2 && usp_sil.size() >= 2, "USP emits arm + shoulder");
    if (usp_loud.size() >= 2 && usp_sil.size() >= 2) {
        CHECK(usp_loud[0].payload.synth.effect_hash == lh_fnv1a_hash("USP"), "USP hash");
        CHECK(usp_sil[0].payload.synth.effect_hash == lh_fnv1a_hash("USPSilenced"), "USPSilenced hash");
        CHECK(usp_sil[0].payload.synth.energy < usp_loud[0].payload.synth.energy, "USPSilenced has lower energy");
        CHECK(usp_sil[0].payload.synth.decay_ms < usp_loud[0].payload.synth.decay_ms, "USPSilenced has shorter decay");
    }

    /* 3. M4A1 vs M4A1Silenced */
    CHECK(LH_CSVR_ProcessWeaponFire(LH_CSVR_WEAP_M4A1, false, true, false, LH_CSVR_ELITES_AUTO), "M4A1 unsilenced 2H");
    auto m4_loud = cap.recv_one_datagram();
    CHECK(LH_CSVR_ProcessWeaponFire(LH_CSVR_WEAP_M4A1, false, true, true, LH_CSVR_ELITES_AUTO), "M4A1 silenced 2H");
    auto m4_sil = cap.recv_one_datagram();
    CHECK(m4_loud.size() == 3 && m4_sil.size() == 3, "2H stabilised M4A1 emits 3-packet batch (dom arm + shoulder + offhand)");
    if (m4_loud.size() == 3 && m4_sil.size() == 3) {
        CHECK(m4_loud[0].payload.synth.effect_hash == lh_fnv1a_hash("M4A1"), "M4A1 hash");
        CHECK(m4_sil[0].payload.synth.effect_hash == lh_fnv1a_hash("M4A1Silenced"), "M4A1Silenced hash");
        CHECK(m4_loud[0].payload.synth.effect_hash == m4_loud[1].payload.synth.effect_hash &&
              m4_loud[0].payload.synth.effect_hash == m4_loud[2].payload.synth.effect_hash,
              "M4A1 3-packet batch shares single effect_hash");
        CHECK(m4_sil[0].payload.synth.energy < m4_loud[0].payload.synth.energy, "M4A1Silenced quieter than M4A1");
        CHECK((m4_loud[0].flags & LH_FLAG_PREFER_EMS) != 0, "Dominant arm prefers EMS");
        CHECK((m4_loud[1].flags & LH_FLAG_SUPPRESS_EMS) != 0, "Shoulder stock suppresses EMS");
        CHECK(m4_loud[1].payload.synth.decay_ms >= 92.0f, "Shoulder torso_decay >= 92 ms (ERM spin-up)");
    }

    /* 4. AWP monster recoil with wide shoulder spread = 1.05 */
    CHECK(LH_CSVR_ProcessWeaponFire(LH_CSVR_WEAP_AWP, false, true, false, LH_CSVR_ELITES_AUTO), "AWP shot");
    auto awp = cap.recv_one_datagram();
    CHECK(awp.size() == 3, "AWP 2H emits 3-packet batch");
    if (awp.size() == 3) {
        CHECK(awp[0].payload.synth.effect_hash == lh_fnv1a_hash("AWP"), "AWP hash");
        CHECK(awp[1].zone_hint == LH_ZONE_TORSO, "AWP packet[1] is shoulder torso");
        CHECK_NEAR(awp[1].spread_radius, 1.05f, 0.01f, "AWP shoulder spread == 1.05 (wraps chest & back)");
        CHECK(awp[1].payload.synth.decay_ms >= 92.0f, "AWP shoulder decay >= 92 ms");
    }

    /* 4b. Weapon-class spatial spread differentiation on vest (Glock < MP5 < AK47 < AWP) */
    CHECK(LH_CSVR_ProcessWeaponFire(LH_CSVR_WEAP_GLOCK18, false, false, false, LH_CSVR_ELITES_AUTO), "Glock shot");
    auto glock = cap.recv_one_datagram();
    CHECK(LH_CSVR_ProcessWeaponFire(LH_CSVR_WEAP_MP5N, false, true, false, LH_CSVR_ELITES_AUTO), "MP5 shot");
    auto mp5 = cap.recv_one_datagram();
    CHECK(LH_CSVR_ProcessWeaponFire(LH_CSVR_WEAP_AK47, false, true, false, LH_CSVR_ELITES_AUTO), "AK47 shot");
    auto ak47 = cap.recv_one_datagram();
    if (glock.size() >= 2 && mp5.size() >= 2 && ak47.size() >= 2 && awp.size() >= 2) {
        CHECK(glock[1].spread_radius < mp5[1].spread_radius &&
              mp5[1].spread_radius < ak47[1].spread_radius &&
              ak47[1].spread_radius < awp[1].spread_radius,
              "Vest shoulder spread scales cleanly by weapon class: Glock < MP5 < AK47 < AWP");
    }

    /* 5. Separated unique tags for KnifeSwing vs KnifeSlash vs KnifeStab vs GrenadeThrow */
    CHECK(LH_CSVR_ProcessWeaponFire(LH_CSVR_WEAP_KNIFE_SWING, false, false, false, -1), "KnifeSwing");
    auto ks = cap.recv_one_datagram();
    CHECK(LH_CSVR_ProcessWeaponFire(LH_CSVR_WEAP_KNIFE_SLASH, false, false, false, -1), "KnifeSlash");
    auto ksl = cap.recv_one_datagram();
    CHECK(LH_CSVR_ProcessWeaponFire(LH_CSVR_WEAP_KNIFE_STAB, false, false, false, -1), "KnifeStab");
    auto kst = cap.recv_one_datagram();
    CHECK(LH_CSVR_ProcessWeaponFire(LH_CSVR_WEAP_GRENADE_THROW, false, false, false, -1), "GrenadeThrow");
    auto gt = cap.recv_one_datagram();

    CHECK(!ks.empty() && !ksl.empty() && !kst.empty() && !gt.empty(), "Knife & Grenade packets received");
    if (!ks.empty() && !ksl.empty() && !kst.empty() && !gt.empty()) {
        uint32_t h_swing = ks[0].payload.synth.effect_hash;
        uint32_t h_slash = ksl[0].payload.synth.effect_hash;
        uint32_t h_stab  = kst[0].payload.synth.effect_hash;
        uint32_t h_gren  = gt[0].payload.synth.effect_hash;
        CHECK(h_swing == lh_fnv1a_hash("KnifeSwing"), "KnifeSwing hash");
        CHECK(h_slash == lh_fnv1a_hash("KnifeSlash"), "KnifeSlash hash");
        CHECK(h_stab  == lh_fnv1a_hash("KnifeStab"),  "KnifeStab hash");
        CHECK(h_gren  == lh_fnv1a_hash("GrenadeThrow"), "GrenadeThrow hash");
        CHECK(h_swing != h_slash && h_swing != h_stab && h_slash != h_stab && h_gren != h_swing,
              "KnifeSwing / KnifeSlash / KnifeStab / GrenadeThrow all have distinct hashes");
        CHECK((ks[0].flags & LH_FLAG_SUPPRESS_EMS) != 0, "KnifeSwing suppresses EMS");
        CHECK((ksl[0].flags & LH_FLAG_PREFER_EMS) != 0, "KnifeSlash prefers EMS");
        CHECK((kst[0].flags & LH_FLAG_PREFER_EMS) != 0, "KnifeStab prefers EMS");
        CHECK((gt[0].flags & LH_FLAG_SUPPRESS_EMS) != 0, "GrenadeThrow suppresses EMS");
    }
}

static void test_pickups_c4_explosion_heartbeat_and_all_test_cmds(UdpCapture &cap) {
    LH_CSVR_ResetState();
    cap.drain();

    /* 1. Independent pickup debouncers: firing all 4 immediately back-to-back must emit ALL 4 */
    CHECK(LH_CSVR_ProcessPickup(LH_CSVR_PICKUP_BUY_EQUIP, false), "BuyEquip emitted");
    CHECK(LH_CSVR_ProcessPickup(LH_CSVR_PICKUP_ARMOR,     false), "PickupArmor emitted immediately after BuyEquip");
    CHECK(LH_CSVR_ProcessPickup(LH_CSVR_PICKUP_WEAPON,    false), "PickupWeapon emitted immediately after PickupArmor");
    CHECK(LH_CSVR_ProcessPickup(LH_CSVR_PICKUP_AMMO,      false), "PickupAmmo emitted immediately after PickupWeapon");
    auto all_pickups = cap.recv_all_available();
    CHECK(all_pickups.size() == 4, "All 4 independent pickups received over UDP without cross-debounce");
    if (all_pickups.size() == 4) {
        CHECK(all_pickups[0].payload.synth.effect_hash == lh_fnv1a_hash("BuyEquip"),     "Pickup[0] BuyEquip");
        CHECK(all_pickups[1].payload.synth.effect_hash == lh_fnv1a_hash("PickupArmor"),  "Pickup[1] PickupArmor");
        CHECK(all_pickups[2].payload.synth.effect_hash == lh_fnv1a_hash("PickupWeapon"), "Pickup[2] PickupWeapon");
        CHECK(all_pickups[3].payload.synth.effect_hash == lh_fnv1a_hash("PickupAmmo"),   "Pickup[3] PickupAmmo");
        for (const auto &p : all_pickups) {
            CHECK((p.flags & LH_FLAG_SUPPRESS_EMS) != 0 && has_explicit_ems_bit(p.flags), "Pickups suppress EMS");
        }
    }

    /* 2. Canonical Flashlight hash 0xE7060113 */
    CHECK(LH_CSVR_ProcessFlashlight(true, false), "Flashlight emitted");
    auto fl = cap.recv_one_datagram();
    CHECK(fl.size() == 1 && fl[0].payload.synth.effect_hash == 0xE7060113u, "Flashlight hash == 0xE7060113");

    /* 3. Explosion3D quadratic falloff & Damage deduplication */
    const float origin[3] = { 0.0f, 0.0f, 0.0f };
    const float near_exp[3] = { 150.0f, 0.0f, 10.0f };
    const float far_exp[3]  = { 1500.0f, 0.0f, 10.0f };
    CHECK(!LH_CSVR_ProcessExplosion3D(far_exp, 1.0f, origin, 17.0f, 0.0f), "Out-of-range explosion ignored");
    CHECK(LH_CSVR_ProcessExplosion3D(near_exp, 1.0f, origin, 17.0f, 0.0f), "Near 3D explosion emitted");
    auto ex = cap.recv_one_datagram();
    CHECK(ex.size() == 1 && ex[0].payload.synth.effect_hash == lh_fnv1a_hash("Explosion3D"), "Explosion3D tag");
    if (ex.size() == 1) {
        CHECK((ex[0].flags & LH_FLAG_SUPPRESS_EMS) != 0 && has_explicit_ems_bit(ex[0].flags), "Explosion3D suppresses EMS");
    }

    /* 4. Dynamic Heartbeat Lub/Dub at (-0.30, 0.65, 0.95) & spectator pause */
    LH_CSVR_ResetState();
    cap.drain();
    /* Spectator must NOT beat */
    LH_CSVR_ProcessFrameState(1000, true, false, true, 15, 0, false, false, true);
    CHECK(cap.recv_all_available().empty(), "Heartbeat paused in spectator mode");

    /* Alive with HP=15 -> HeartbeatLub then HeartbeatDub */
    LH_CSVR_ProcessFrameState(2000, true, false, false, 15, 0, false, false, true);
    auto hb_lub = cap.recv_one_datagram();
    CHECK(hb_lub.size() == 1 && hb_lub[0].payload.synth.effect_hash == lh_fnv1a_hash("HeartbeatLub"), "HeartbeatLub emitted");
    if (hb_lub.size() == 1) {
        CHECK_NEAR(hb_lub[0].entry_pos[0], -0.30f, 0.01f, "Heart X == -0.30");
        CHECK_NEAR(hb_lub[0].entry_pos[1],  0.65f, 0.01f, "Heart Y == +0.65");
        CHECK_NEAR(hb_lub[0].entry_pos[2],  0.95f, 0.01f, "Heart Z == +0.95");
        CHECK((hb_lub[0].flags & LH_FLAG_SUPPRESS_EMS) != 0, "HeartbeatLub suppresses EMS");
    }

    LH_CSVR_ProcessFrameState(2200, true, false, false, 15, 0, false, false, true);
    auto hb_dub = cap.recv_one_datagram();
    CHECK(hb_dub.size() == 1 && hb_dub[0].payload.synth.effect_hash == lh_fnv1a_hash("HeartbeatDub"), "HeartbeatDub emitted");

    /* 5. All 30 documented lh_test effects transmit valid 64B frames with explicit EMS bits */
    const char *effects[] = {
        "front", "back", "left", "right", "headshot", "kevlar", "kevlar_break",
        "flashbang", "explosion", "glock", "usp", "usp_silenced", "deagle",
        "elites", "m3", "xm1014", "mp5", "p90", "ak47", "m4a1", "m4a1_silenced",
        "awp", "m249", "knife_swing", "knife_stab", "c4_plant", "c4_defuse",
        "flashlight", "heartbeat", "death"
    };

    for (const char *eff : effects) {
        cap.drain();
        CHECK(LH_CSVR_TriggerTestEffect(eff, false, true), eff);
        auto received = cap.recv_all_available();
        CHECK(!received.empty(), eff);
        for (const auto &p : received) {
            CHECK(has_explicit_ems_bit(p.flags), eff);
            if ((p.flags & LH_FLAG_PENETRATION) == 0u) {
                CHECK(p.payload.synth.effect_hash != 0u, eff);
                CHECK(p.payload.synth.energy >= 0.0f && p.payload.synth.energy <= 2.0f, eff);
            }
            CHECK(p.spread_radius >= 0.01f && p.spread_radius <= 2.50f, eff);
        }
    }
}

static void test_c2_penetration_wave6_explosion_and_anti_tetanus(UdpCapture &cap) {
    LH_CSVR_ResetState();
    LH_CSVR_SetTestNowMs(0ULL);
    cap.drain();
    const float origin[3] = { 0.0f, 0.0f, 0.0f };
    const float front_src[3] = { 120.0f, 0.0f, 10.0f };

    /* 1. Wave 6 SetActiveGame on OnRoundStart */
    LH_CSVR_OnRoundStart();
    auto rs_pkts = cap.recv_all_available();
    CHECK(rs_pkts.size() >= 2, "OnRoundStart emits SetActiveGame + RoundStart");
    if (!rs_pkts.empty()) {
        CHECK(rs_pkts[0].payload_type == LH_PAYLOAD_CONTROL, "SetActiveGame uses LH_PAYLOAD_CONTROL");
        CHECK(rs_pkts[0].payload.control.control_op == LH_CONTROL_SET_ACTIVE_GAME, "SetActiveGame control_op");
        CHECK(std::strncmp(rs_pkts[0].payload.control.data.game_id, "standalone-CSVR", 15) == 0,
              "SetActiveGame carries standalone-CSVR");
    }

    /* 2. Heavy piercing sniper hit -> genuine C.2 Penetration with zeroed bytes 0x38..0x3F & safe scaling */
    cap.drain();
    lh_udp_set_intensity(0.5f);
    CHECK(LH_CSVR_ProcessDamage(0, 75, (1u << 1), front_src, origin, 17.0f, 0.0f, 0, 100, false, false),
          "Heavy piercing hit emits C.2 Penetration");
    auto c2 = cap.recv_one_datagram();
    lh_udp_set_intensity(1.0f);
    CHECK(c2.size() == 1, "C.2 penetration emits 1 packet");
    if (c2.size() == 1) {
        CHECK((c2[0].flags & LH_FLAG_PENETRATION) != 0, "Heavy piercing bullet sets LH_FLAG_PENETRATION");
        CHECK_NEAR(c2[0].payload.trajectory.exit_dir[0], 0.0f, 0.02f, "C.2 exit_dir.x == 0");
        CHECK_NEAR(c2[0].payload.trajectory.exit_dir[2], -1.0f, 0.02f, "C.2 exit_dir.z == -1 (exit back)");
        CHECK(c2[0].payload.trajectory.penetration_depth >= 0.50f, "C.2 penetration_depth >= 0.50");
        CHECK(c2[0].payload.trajectory.exit_energy > 0.10f && c2[0].payload.trajectory.exit_energy <= 0.70f,
              "Intensity 0.5x scales C.2 exit_energy without corrupting exit_dir");
        for (int i = 0; i < 8; ++i) {
            CHECK(c2[0].payload.trajectory.reserved[i] == 0u, "C.2 reserved bytes 0x38..0x3F strictly zero");
        }
    }

    /* 3. Fatal headshot via OnDeathNoticeLocal includes Head + Collarbone Torso layer before PlayerDeath */
    LH_CSVR_ResetState();
    cap.drain();
    LH_CSVR_OnDeathNoticeLocal(true, "ak47");
    auto hs_batch = cap.recv_one_datagram();
    auto death_pkt = cap.recv_one_datagram();
    CHECK(hs_batch.size() == 2, "OnDeathNoticeLocal fatal headshot emits Head + Torso collar batch");
    if (hs_batch.size() == 2) {
        CHECK(hs_batch[0].zone_hint == LH_ZONE_HEAD && (hs_batch[0].flags & LH_FLAG_HEADSHOT) != 0,
              "Notice[0] is Head headshot");
        CHECK(hs_batch[1].zone_hint == LH_ZONE_TORSO && hs_batch[1].entry_pos[1] > 0.5f,
              "Notice[1] is collarbone Torso layer");
        CHECK(hs_batch[0].payload.synth.effect_hash == lh_fnv1a_hash("DamageHeadshot"),
              "Notice shares DamageHeadshot hash");
    }
    CHECK(death_pkt.size() == 1 && death_pkt[0].payload.synth.effect_hash == lh_fnv1a_hash("PlayerDeath"),
          "PlayerDeath arrives after lethal headshot notice");

    /* 4. ProcessExplosion3D NOT suppressed by bullet damage, but IS suppressed by explosion damage */
    LH_CSVR_ResetState();
    LH_CSVR_SetTestNowMs(5000ULL);
    cap.drain();
    CHECK(LH_CSVR_ProcessDamage(0, 18, (1u << 1), front_src, origin, 17.0f, 0.0f, 0, 100, false, false),
          "Bullet damage first");
    cap.drain();
    const float explo_pos[3] = { 160.0f, 0.0f, 10.0f };
    CHECK(LH_CSVR_ProcessExplosion3D(explo_pos, 1.0f, origin, 17.0f, 0.0f),
          "Explosion3D must NOT be suppressed by recent bullet damage");
    cap.drain();
    LH_CSVR_SetTestNowMs(6000ULL);
    CHECK(LH_CSVR_ProcessDamage(0, 30, (1u << 24), front_src, origin, 17.0f, 0.0f, 0, 100, false, false),
          "Direct HE grenade damage stamps explosion timer");
    LH_CSVR_SetTestNowMs(6050ULL);
    CHECK(!LH_CSVR_ProcessExplosion3D(explo_pos, 1.0f, origin, 17.0f, 0.0f),
          "Duplicate Explosion3D within 180 ms of explosion damage is suppressed");

    /* 5. Full-auto Anti-Tetanus EMS pacing: > 1.8 s continuous P90 burst inserts >= 220 ms EMS pause */
    LH_CSVR_ResetState();
    cap.drain();
    uint64_t first_suppressed_ms = 0ULL;
    uint64_t last_ems_active_until_ms = 0ULL;
    uint64_t resumed_ems_ms = 0ULL;
    bool saw_initial_ems = false;
    bool saw_ems_pause = false;
    for (uint64_t t = 10000ULL; t <= 12500ULL; t += 90ULL) {
        LH_CSVR_SetTestNowMs(t);
        cap.drain();
        CHECK(LH_CSVR_ProcessWeaponFire(LH_CSVR_WEAP_P90, false, true, false, LH_CSVR_ELITES_AUTO),
              "P90 shot emitted during full-auto burst");
        auto shot = cap.recv_one_datagram();
        CHECK(shot.size() == 3, "P90 2H emits 3 packets");
        if (shot.size() == 3) {
            CHECK((shot[1].flags & LH_FLAG_SUPPRESS_EMS) != 0, "Torso shoulder packet always suppresses EMS");
            bool arm_has_ems = (shot[0].flags & LH_FLAG_PREFER_EMS) != 0;
            if (t == 10000ULL && arm_has_ems) {
                saw_initial_ems = true;
            }
            if (!saw_ems_pause && arm_has_ems) {
                last_ems_active_until_ms = t + 52ULL;
            }
            if (saw_initial_ems && !saw_ems_pause && !arm_has_ems) {
                saw_ems_pause = true;
                first_suppressed_ms = t;
            } else if (saw_ems_pause && resumed_ems_ms == 0ULL && arm_has_ems) {
                resumed_ems_ms = t;
            }
        }
    }
    CHECK(saw_initial_ems && saw_ems_pause && resumed_ems_ms > first_suppressed_ms,
          "Full-auto burst triggered Anti-Tetanus EMS rest and cleanly resumed");
    CHECK((resumed_ems_ms - first_suppressed_ms) >= 220ULL,
          "Full-auto Anti-Tetanus EMS pause >= 220 ms");
    CHECK(resumed_ems_ms >= last_ems_active_until_ms + 220ULL,
          "Full-auto Anti-Tetanus real post-decay EMS silence >= 220 ms");

    /* 6. Global Anti-Tetanus post-decay silence & alternating DualElites tracking */
    LH_CSVR_ResetState();
    cap.drain();
    // P90 decay is 52 ms: shots spaced 230 ms apart have only 178 ms (< 220 ms) real EMS silence, so burst continues and triggers rest after 1800 ms
    bool saw_230ms_pause = false;
    for (uint64_t t = 20000ULL; t <= 22300ULL; t += 230ULL) {
        LH_CSVR_SetTestNowMs(t);
        cap.drain();
        CHECK(LH_CSVR_ProcessWeaponFire(LH_CSVR_WEAP_P90, false, true, false, LH_CSVR_ELITES_AUTO),
              "P90 shot at 230 ms cadence emitted");
        auto shot = cap.recv_one_datagram();
        if (t >= 21800ULL && !shot.empty() && (shot[0].flags & LH_FLAG_PREFER_EMS) == 0u) {
            saw_230ms_pause = true;
            break;
        }
    }
    CHECK(saw_230ms_pause, "Post-decay silence < 220 ms does not falsely reset Anti-Tetanus burst");

    // Alternating DualElites (L/R) at 160 ms cadence: each arm fires every 320 ms (268 ms >= 220 ms per-arm silence),
    // while global alternation has only 108 ms < 220 ms silence, proving global Anti-Tetanus tracking triggers rest after 1800 ms
    LH_CSVR_ResetState();
    cap.drain();
    bool saw_elites_pause = false;
    for (uint64_t t = 30000ULL; t <= 32600ULL; t += 160ULL) {
        LH_CSVR_SetTestNowMs(t);
        cap.drain();
        CHECK(LH_CSVR_ProcessWeaponFire(LH_CSVR_WEAP_ELITES, false, false, false, LH_CSVR_ELITES_AUTO),
              "DualElites shot emitted");
        auto shot = cap.recv_one_datagram();
        if (t >= 31800ULL && !shot.empty() && (shot[0].flags & LH_FLAG_PREFER_EMS) == 0u) {
            saw_elites_pause = true;
            break;
        }
    }
    CHECK(saw_elites_pause, "Alternating DualElites trigger global Anti-Tetanus rest after 1800 ms");

    /* 7. Heavy sniper hit to feet stays LH_ZONE_FEET without C.2 Torso promotion */
    LH_CSVR_ResetState();
    cap.drain();
    const float foot_src[3] = { 120.0f, 0.0f, -20.0f };
    CHECK(LH_CSVR_ProcessDamage(0, 75, (1u << 1), foot_src, origin, 17.0f, 0.0f, 0, 100, false, false),
          "Heavy foot bullet damage");
    auto foot_pkts = cap.recv_one_datagram();
    CHECK(foot_pkts.size() == 1 && foot_pkts[0].zone_hint == LH_ZONE_FEET &&
          (foot_pkts[0].flags & LH_FLAG_PENETRATION) == 0u,
          "Heavy bullet to feet stays LH_ZONE_FEET without C.2 promotion");

    LH_CSVR_SetTestNowMs(0ULL);
}

int main() {
    UdpCapture cap;
    if (!cap.open()) {
        std::fprintf(stderr, "[ERROR] Failed to bind UDP loopback test socket!\n");
        return 1;
    }

    LH_CSVR_Init();
    CHECK(lh_udp_configure("127.0.0.1", cap.port), "Configured UDP loopback client");
    lh_udp_set_enabled(true);
    lh_udp_set_intensity(1.0f);

    test_abi_and_fnv1a();
    test_tcs_projection();
    test_damage_kevlar_headshot_death(cap);
    test_flashbang(cap);
    test_weapons_arsenal(cap);
    test_pickups_c4_explosion_heartbeat_and_all_test_cmds(cap);
    test_c2_penetration_wave6_explosion_and_anti_tetanus(cap);

    LH_UdpStats stats;
    std::memset(&stats, 0, sizeof(stats));
    lh_udp_get_stats(&stats);
    CHECK(stats.packets_sent > 50, "Real UDP loopback transmitted > 50 packets");
    CHECK(stats.send_errors == 0, "Zero UDP send errors on loopback");

    LH_CSVR_Shutdown();
    cap.close_socket();

    std::printf("[TEST SUMMARY] passed=%d failed=%d tx=%llu err=%llu\n",
                g_pass, g_fail,
                static_cast<unsigned long long>(stats.packets_sent),
                static_cast<unsigned long long>(stats.send_errors));
    return (g_fail == 0) ? 0 : 1;
}
