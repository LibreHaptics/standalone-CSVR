#!/usr/bin/env bash
# =============================================================================
# Quest Sideloading Helper for CSVR + LibreHaptics (Counter-Strike 1.6 VR)
#
# Installs the built APK as com.lvonasek.csvr.
# Optionally syncs retail Half-Life ('valve') and Counter-Strike ('cstrike')
# directories from Steam to /sdcard/xash/ when invoked with --sync-assets.
# =============================================================================
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
VERSION_NAME="1.0.7.1"
APK_STAGED="${ROOT_DIR}/CSVR-${VERSION_NAME}-arm64.apk"
APK_RELEASE="${ROOT_DIR}/android/app/build/outputs/apk/release/app-release.apk"
APK_DEBUG="${ROOT_DIR}/android/app/build/outputs/apk/debug/app-debug.apk"
HL_DIR="${HL_DIR:-${HOME}/.local/share/Steam/steamapps/common/Half-Life}"

SYNC_ASSETS=false
APK_PATH=""

for arg in "$@"; do
    case "$arg" in
        --sync-assets) SYNC_ASSETS=true ;;
        --debug)       APK_PATH="${APK_DEBUG}" ;;
        --release)
            if [[ -f "${APK_STAGED}" ]]; then
                APK_PATH="${APK_STAGED}"
            else
                APK_PATH="${APK_RELEASE}"
            fi
            ;;
        -h|--help)
            echo "Usage: $0 [--release|--debug] [--sync-assets]"
            echo ""
            echo "Environment variables:"
            echo "  HL_DIR   Path to Steam Half-Life/Counter-Strike install"
            echo "           (default: ~/.local/share/Steam/steamapps/common/Half-Life)"
            exit 0
            ;;
        *)
            echo "Unknown option: $arg" >&2
            exit 1
            ;;
    esac
done

if [[ -z "${APK_PATH}" ]]; then
    if [[ -f "${APK_STAGED}" ]]; then
        APK_PATH="${APK_STAGED}"
    elif [[ -f "${APK_RELEASE}" ]]; then
        APK_PATH="${APK_RELEASE}"
    elif [[ -f "${APK_DEBUG}" ]]; then
        APK_PATH="${APK_DEBUG}"
    else
        echo "ERROR: No built APK found. Run ./build_csvr_lh.sh first." >&2
        exit 1
    fi
fi

echo "Checking connected ADB device..."
if ! adb get-state >/dev/null 2>&1; then
    echo "ERROR: No Meta Quest detected over ADB. Connect USB and accept the RSA prompt." >&2
    exit 1
fi

echo "Installing ${APK_PATH} ..."
if ! adb install -r "${APK_PATH}"; then
    echo ""
    echo "NOTE: If stock CSVR from SideQuest is installed with a different signing key,"
    echo "uninstall it first (your game data in /sdcard/xash is preserved):"
    echo "  adb uninstall com.lvonasek.csvr && adb install \"${APK_PATH}\""
    exit 1
fi

if [[ "${SYNC_ASSETS}" == "true" ]]; then
    if [[ ! -d "${HL_DIR}/valve" ]] || [[ ! -d "${HL_DIR}/cstrike" ]]; then
        echo "ERROR: Expected both 'valve' and 'cstrike' directories under ${HL_DIR}" >&2
        echo "Set HL_DIR=/path/to/Half-Life and re-run with --sync-assets." >&2
        exit 1
    fi

    echo "Ensuring /sdcard/xash exists on Quest..."
    adb shell mkdir -p /sdcard/xash
    echo "Pushing 'valve' to /sdcard/xash/valve (this may take a few minutes)..."
    adb push "${HL_DIR}/valve" /sdcard/xash/
    echo "Pushing 'cstrike' to /sdcard/xash/cstrike..."
    adb push "${HL_DIR}/cstrike" /sdcard/xash/
fi

echo "[OK] Done! Start LibreHaptics Player Lite first, then launch CSVR on your Quest."
