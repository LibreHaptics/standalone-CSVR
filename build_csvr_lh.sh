#!/usr/bin/env bash
# =============================================================================
# Build & Verification Script for CSVR + LibreHaptics (Meta Quest arm64-v8a)
# Counter-Strike 1.6 VR (Team-Beef-Studios/CSVR)
# =============================================================================
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
BUILD_TYPE="${1:-Release}" # Release or Debug
VERSION_NAME="1.0.7.1"

export JAVA_HOME="${JAVA_HOME:-${HOME}/Android/Jdk17}"
export ANDROID_HOME="${ANDROID_HOME:-${HOME}/Android/Sdk}"
export ANDROID_SDK_ROOT="${ANDROID_HOME}"

if [[ ! -f "${ROOT_DIR}/3rdparty/xash3d-fwgs/waf" ]] || [[ ! -f "${ROOT_DIR}/3rdparty/SDL/CMakeLists.txt" ]]; then
    echo "=== Initializing missing CSVR git submodules recursively ==="
    git -C "${ROOT_DIR}" submodule update --init --recursive
fi

echo "=== [1/4] Compiling & running native C++17 unit + UDP loopback tests ==="
TEST_BIN="${ROOT_DIR}/build_test_lh_csvr"
g++ -std=c++17 -Wall -Wextra -Werror -O2 -DLH_STANDALONE_TEST \
    -I"${ROOT_DIR}/cl_dll" \
    "${ROOT_DIR}/test_lh_csvr.cpp" \
    "${ROOT_DIR}/cl_dll/VrLibreHaptics.cpp" \
    -lm -o "${TEST_BIN}"
"${TEST_BIN}"
rm -f "${TEST_BIN}"

echo ""
echo "=== [2/4] Building CSVR APK (${BUILD_TYPE}, arm64-v8a) ==="
pushd "${ROOT_DIR}/android" >/dev/null
chmod +x ./gradlew
./gradlew "assemble${BUILD_TYPE}" --no-daemon "${@:2}"
popd >/dev/null

APK_LOWER="$(echo "${BUILD_TYPE}" | tr '[:upper:]' '[:lower:]')"
BUILT_APK="${ROOT_DIR}/android/app/build/outputs/apk/${APK_LOWER}/app-${APK_LOWER}.apk"
if [[ ! -f "${BUILT_APK}" ]]; then
    BUILT_APK="$(find "${ROOT_DIR}/android/app/build/outputs/apk/${APK_LOWER}" -maxdepth 1 -name "*.apk" | head -n 1 || true)"
fi

if [[ -z "${BUILT_APK}" || ! -f "${BUILT_APK}" ]]; then
    echo "ERROR: Expected APK not found under ${ROOT_DIR}/android/app/build/outputs/apk/${APK_LOWER}" >&2
    find "${ROOT_DIR}/android/app/build/outputs/apk" -name "*.apk" 2>/dev/null || true
    exit 1
fi

echo ""
echo "=== [3/4] Staging release artifact ==="
FINAL_APK="${BUILT_APK}"
if [[ "${APK_LOWER}" == "release" ]]; then
    RELEASE_COPY="${ROOT_DIR}/CSVR-${VERSION_NAME}-arm64.apk"
    cp -f "${BUILT_APK}" "${RELEASE_COPY}"
    FINAL_APK="${RELEASE_COPY}"
    echo "Copied release APK to: ${RELEASE_COPY}"
fi

echo ""
echo "=== [4/4] Verifying APK contents, signature & LibreHaptics symbols in libclient.so ==="
ls -lh "${FINAL_APK}"

APK_LISTING="$(unzip -l "${FINAL_APK}")"

echo "Native arm64-v8a libraries:"
grep -E "lib/arm64-v8a/.*\.so$" <<< "${APK_LISTING}"
for solib in libclient.so libxash.so libSDL2.so; do
    grep -q "lib/arm64-v8a/${solib}" <<< "${APK_LISTING}" || { echo "ERROR: Missing lib/arm64-v8a/${solib} in APK!" >&2; exit 1; }
done

echo "Bundled VR assets count:"
ASSET_COUNT="$(grep -cE "[[:space:]]assets/" <<< "${APK_LISTING}" || true)"
echo "  ${ASSET_COUNT} files under assets/"
if [[ "${ASSET_COUNT}" -lt 5 ]]; then
    echo "ERROR: Expected bundled VR assets under assets/ in APK!" >&2
    exit 1
fi

APKSIGNER_BIN="${ANDROID_HOME}/build-tools/34.0.0/apksigner"
if [[ ! -x "${APKSIGNER_BIN}" ]]; then
    APKSIGNER_BIN="$(find "${ANDROID_HOME}/build-tools" -name apksigner | sort -V | tail -n 1)"
fi
echo "Verifying APK signature with ${APKSIGNER_BIN}:"
PATH="${JAVA_HOME}/bin:${PATH}" "${APKSIGNER_BIN}" verify --verbose --print-certs "${FINAL_APK}"

AAPT2_BIN="${ANDROID_HOME}/build-tools/34.0.0/aapt2"
if [[ ! -x "${AAPT2_BIN}" ]]; then
    AAPT2_BIN="$(find "${ANDROID_HOME}/build-tools" -name aapt2 | sort -V | tail -n 1)"
fi
echo "APK manifest metadata:"
AAPT2_BADGING="$("${AAPT2_BIN}" dump badging "${FINAL_APK}")"
printf '%s\n' "${AAPT2_BADGING}" | awk 'NR<=3'

TMP_SO_DIR="$(mktemp -d)"
trap 'rm -rf "${TMP_SO_DIR}"' EXIT
unzip -q -j "${FINAL_APK}" "lib/arm64-v8a/libclient.so" -d "${TMP_SO_DIR}"

NM_BIN="$(find "${ANDROID_HOME}/ndk" -path "*/toolchains/llvm/prebuilt/linux-x86_64/bin/llvm-nm" | sort -V | tail -n 1)"
echo "Checking LibreHaptics symbols in libclient.so (${NM_BIN}):"
LH_SYMS="$("${NM_BIN}" -D "${TMP_SO_DIR}/libclient.so" 2>/dev/null | grep -E "LH_CSVR_|lh_udp_" || true)"
if [[ -z "${LH_SYMS}" ]]; then
    LH_SYMS="$("${NM_BIN}" "${TMP_SO_DIR}/libclient.so" 2>/dev/null | grep -E "LH_CSVR_|lh_udp_" || true)"
fi
if [[ -z "${LH_SYMS}" ]]; then
    echo "ERROR: No LH_CSVR_* or lh_udp_* symbols found in libclient.so!" >&2
    exit 1
fi
printf '%s\n' "${LH_SYMS}" | awk 'NR<=25'
echo "Total matching LibreHaptics symbols in libclient.so: $(printf '%s\n' "${LH_SYMS}" | wc -l)"

echo ""
echo "[OK] CSVR + LibreHaptics APK ready at:"
echo "     ${FINAL_APK}"
