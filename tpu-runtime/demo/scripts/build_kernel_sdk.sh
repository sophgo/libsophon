#!/bin/bash
###############################################################################
# build_kernel_sdk.sh - build the TPU-KERNEL SDK used by demo_mixed_inference
#
#   usage:
#     ./build_kernel_sdk.sh cmodel bm1688
#     ./build_kernel_sdk.sh soc    bm1688
#     ./build_kernel_sdk.sh cmodel mars3
#     ./build_kernel_sdk.sh soc    mars3
#
# It builds only the parts requested by MODE:
#   cmodel: native x86 engine + tpudnn/lib/libtpudnn.so
#   soc:    aarch64 device libs/module/cache backend libs + tpudnn soc libs
#
# The SDK is written to a stable directory under tpu-runtime/demo/SDKs/:
#   bm1688 -> tpu-kernel-tpulv6_v3.1.7
#   mars3  -> tpu-kernel-tpulv8_v3.1.7
#
# Environment overrides:
#   TPU1686_TOP     path to TPU1686 checkout (default ../TPU1686 relative to
#                   the libsophon worktree hosting this script)
#   TPU_KERNEL_SDK  stable SDK output directory
#   JOBS            build jobs
###############################################################################
set -e

MODE="${1:-}"
CHIP="${2:-}"
SCRIPT_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
DEMO_ROOT=$(cd "$SCRIPT_DIR/.." && pwd)
RT_ROOT=$(cd "$DEMO_ROOT/.." && pwd)
LIBSOPHON_TREE=$(cd "$RT_ROOT/.." && pwd)
WORK_ROOT=$(cd "$LIBSOPHON_TREE/.." && pwd)
TPU=${TPU1686_TOP:-$WORK_ROOT/TPU1686}
JOBS=${JOBS:-$(nproc)}

usage() {
    echo "usage: $0 {cmodel|soc} {bm1688|mars3}"
    echo "  bm1688 maps to TPU1686 chip bm1686"
}

case "$MODE" in
    cmodel|soc) ;;
    *) usage; exit 2 ;;
esac
case "$CHIP" in
    bm1688|mars3) ;;
    *) usage; exit 2 ;;
esac
[ -d "$TPU/scripts" ] || { echo "TPU1686 not found: $TPU"; exit 1; }

if [ "$CHIP" = bm1688 ]; then
    TPU_CHIP=bm1686
    FW=tpulv6
    LIB=libtpulv6
    SDK_NAME=tpu-kernel-tpulv6_v3.1.7
else
    TPU_CHIP=mars3
    FW=tpulv8
    LIB=libtpulv8
    SDK_NAME=tpu-kernel-tpulv8_v3.1.7
fi

SDK=${TPU_KERNEL_SDK:-$DEMO_ROOT/SDKs/$SDK_NAME}
mkdir -p "$SDK"/{include/device,samples,lib,tpu_kernel_module,scripts,tpudnn/include,tpudnn/lib}

# TPU1686/scripts/envsetup.sh resolves the sibling ../libsophon checkout that
# the build actually uses.  The required libsophon *branch* depends on CHIP and
# MODE.  On this machine ../libsophon may be a symlink into a
# libsophon-<branch> worktree, but other people have only a plain 'libsophon'
# checkout, so verify the branch instead of a hard-coded directory name:
#   bm1688 soc/cmodel -> a2_dev or bm1688_ezviz_division5
#   mars3 soc          -> mars3_dev
#   mars3 cmodel       -> master
case "$CHIP:$MODE" in
    bm1688:*)
        EXPECTED_BRANCHES="a2_dev bm1688_ezviz_division5"
        ;;
    mars3:soc)
        EXPECTED_BRANCHES="mars3_dev"
        ;;
    mars3:cmodel)
        EXPECTED_BRANCHES="master"
        ;;
    *)
        echo "[sdk] unsupported CHIP:MODE combination: $CHIP:$MODE" >&2
        exit 2
        ;;
esac
EXPECTED_BRANCHES_DISPLAY="$(echo "$EXPECTED_BRANCHES" | tr ' ' ',')"

# Build uses the sibling ../libsophon checkout when present, otherwise the
# libsophon worktree that hosts this tpu-runtime.
if [ -e "$WORK_ROOT/libsophon" ]; then
    LIBSOPHON_REPO="$WORK_ROOT/libsophon"
else
    LIBSOPHON_REPO="$LIBSOPHON_TREE"
fi

# git prints the branch name for a normal checkout, "HEAD" for a detached
# checkout, and nothing when this is not a git repo at all.  Treat "no branch
# info" as acceptable (print and continue); only a *wrong* branch is fatal.
CURRENT_BRANCH="$(git -C "$LIBSOPHON_REPO" rev-parse --abbrev-ref HEAD 2>/dev/null)"
branch_ok=0
if [ -z "$CURRENT_BRANCH" ] || [ "$CURRENT_BRANCH" = "HEAD" ]; then
    echo "[sdk] libsophon repo: $LIBSOPHON_REPO"
    echo "[sdk] no branch info (detached or not a git checkout), expected one of '$EXPECTED_BRANCHES_DISPLAY' -- continuing"
    branch_ok=1
else
    for expected in $EXPECTED_BRANCHES; do
        if [ "$CURRENT_BRANCH" = "$expected" ]; then
            branch_ok=1
            break
        fi
    done
    if [ "$branch_ok" = 1 ]; then
        echo "[sdk] libsophon repo: $LIBSOPHON_REPO (branch '$CURRENT_BRANCH', matches '$EXPECTED_BRANCHES_DISPLAY')"
    fi
fi
if [ "$branch_ok" != 1 ]; then
    echo "[sdk] ERROR: libsophon repo '$LIBSOPHON_REPO' is on branch '$CURRENT_BRANCH'" >&2
    echo "[sdk]        $CHIP:$MODE requires libsophon branch one of '$EXPECTED_BRANCHES_DISPLAY'." >&2
    echo "[sdk]        check out one of those branches (or point ../libsophon at a matching worktree)." >&2
    exit 1
fi
export LIBSOPHON_TOP="$LIBSOPHON_REPO"
X86_BMLIB_STAGE=""
is_x86_bmlib() {
    local so="$1/lib/libbmlib.so"
    [ -f "$so" ] && file -b "$so" | grep -q "x86-64"
}
stage_x86_bmlib() {
    local src_dir="$1"
    X86_BMLIB_STAGE=/tmp/bmlib_x86_stage
    mkdir -p "$X86_BMLIB_STAGE/lib" "$X86_BMLIB_STAGE/include"
    cp -a "$src_dir"/lib/libbmlib* "$X86_BMLIB_STAGE/lib/"
    if [ -f "$src_dir/include/bmlib_runtime.h" ]; then
        cp -a "$src_dir"/include/*.h "$X86_BMLIB_STAGE/include/"
    fi
    if [ ! -f "$X86_BMLIB_STAGE/include/bmlib_runtime.h" ]; then
        cp -a "$LIBSOPHON_TREE"/bmlib/include/*.h "$X86_BMLIB_STAGE/include/"
    fi
}
ensure_x86_bmlib_stage() {
    local candidate
    for candidate in "${SOC_SDK_X86:-}" "$RT_ROOT/build_thirdparty" "$RT_ROOT/build_thirdparty_x86" "$LIBSOPHON_TOP/build_thirdparty" /tmp/bmlib_x86_stage; do
        [ -n "$candidate" ] || continue
        if is_x86_bmlib "$candidate"; then
            X86_BMLIB_STAGE="$candidate"
            return 0
        fi
    done
    if [ -f "$LIBSOPHON_TOP/build/bmlib/libbmlib.so" ] && file -b "$LIBSOPHON_TOP/build/bmlib/libbmlib.so" | grep -q x86-64; then
        stage_x86_bmlib "$LIBSOPHON_TOP/build/bmlib"
        # stage_x86_bmlib expects include next to lib; build/bmlib may not have
        # headers, so fall back to the libsophon source include dir.
        if [ ! -f "$X86_BMLIB_STAGE/include/bmlib_runtime.h" ]; then
            cp -a "$LIBSOPHON_TOP"/bmlib/include/*.h "$X86_BMLIB_STAGE/include/"
        fi
        return 0
    fi
    echo "[sdk] no x86 bmlib found, building runtime in $LIBSOPHON_TOP"
    ( cd "$LIBSOPHON_TOP" && mkdir -p build && cd build &&
      cmake -DPLATFORM=cmodel -DCMAKE_BUILD_TYPE=Release .. &&
      cmake --build . --target bmlib -j "$JOBS" )
    [ -f "$LIBSOPHON_TOP/build/bmlib/libbmlib.so" ] || {
        echo "[sdk] failed to build x86 bmlib from $LIBSOPHON_TOP" >&2
        return 1
    }
    stage_x86_bmlib "$LIBSOPHON_TOP/build/bmlib"
    if [ ! -f "$X86_BMLIB_STAGE/include/bmlib_runtime.h" ]; then
        cp -a "$LIBSOPHON_TOP"/bmlib/include/*.h "$X86_BMLIB_STAGE/include/"
    fi
    is_x86_bmlib "$RT_ROOT/build_thirdparty" || {
        echo "[sdk] build_thirdparty.sh did not produce x86 bmlib" >&2
        return 1
    }
    X86_BMLIB_STAGE="$RT_ROOT/build_thirdparty"
}

echo "build_kernel_sdk mode=$MODE chip=$CHIP sdk=$SDK"

copy_sdk_static() {
    mkdir -p "$SDK/include/device" "$SDK/samples" "$SDK/scripts" \
             "$SDK/tpudnn/include/rt" "$SDK/tpudnn/include/arch" "$SDK/tpudnn/include/platform"

    cp -f "$TPU/kernel/include/tpu_kernel.h" "$SDK/include/device/" 2>/dev/null || true
    cp -f "$TPU/kernel/include/tpu_defs.h" "$SDK/include/" 2>/dev/null || true

    rm -rf "$SDK/samples"
    cp -a "$TPU/samples/$TPU_CHIP" "$SDK/samples"

    # Match the release.sh layout: samples/include carries protocol headers,
    # SDK/include carries device headers.
    if [ -f "$SDK/samples/include/tpu_api_protocol.h" ]; then
        :
    fi

    for hdr in "$TPU/tpuDNN/include"/*.h "$TPU/tpuDNN/src"/*.h                "$TPU/common/include"/*.h "$TPU/kernel/include"/*.h; do
        [ -f "$hdr" ] && cp -f "$hdr" "$SDK/tpudnn/include/"
    done
    for sub in rt arch platform; do
        if [ -d "$TPU/tpuDNN/src/$sub" ]; then
            mkdir -p "$SDK/tpudnn/include/$sub"
            cp -f "$TPU/tpuDNN/src/$sub"/*.h "$SDK/tpudnn/include/$sub/" 2>/dev/null || true
        fi
    done
    # Some local SDKs use include_soc for aarch64 headers; keep it in sync.
    rm -rf "$SDK/tpudnn/include_soc"
    cp -a "$SDK/tpudnn/include" "$SDK/tpudnn/include_soc"
}

copy_sdk_static

if [ "$MODE" = soc ]; then
    if [ "$CHIP" = bm1688 ]; then
        AARCH_BIN=$WORK_ROOT/bm_prebuilt_toolchains/gcc-arm-10.3-2021.07-x86_64-aarch64-none-linux-gnu/bin
        AARCH_PREFIX=aarch64-none-linux-gnu-
        RISCV_PREFIX=$WORK_ROOT/bm_prebuilt_toolchains/Xuantie-900-gcc-linux-5.10.4-glibc-x86_64-V2.6.1/bin/riscv64-unknown-linux-gnu-
        if [ ! -x "$AARCH_BIN/${AARCH_PREFIX}gcc" ]; then
            AARCH_BIN=$WORK_ROOT/bm_prebuilt_toolchains/gcc-linaro-6.3.1-2017.05-x86_64_aarch64-linux-gnu/bin
            AARCH_PREFIX=aarch64-linux-gnu-
        fi
        if [ ! -x "$AARCH_BIN/${AARCH_PREFIX}gcc" ]; then
            echo "missing aarch64 toolchain: $AARCH_BIN"; exit 1;
        fi

        THIRD=${SOC_SDK:-$RT_ROOT/build_thirdparty}
        if [ ! -f "$THIRD/lib/libbmlib.so" ] || ! file -b "$THIRD/lib/libbmlib.so" | grep -q aarch64; then
            echo "[sdk] building aarch64 build_thirdparty"
            CROSS_TOOLCHAINS=${CROSS_TOOLCHAINS:-$WORK_ROOT/bm_prebuilt_toolchains} \
                "$RT_ROOT/scripts/build_thirdparty_soc.sh"
            THIRD=${SOC_SDK:-$RT_ROOT/build_thirdparty}
        fi
        export MARS3_BMLIB_PATH="$THIRD"

        cd "$TPU"
        source scripts/envsetup.sh bm1686 >/dev/null
        export CROSS_TOOLCHAINS=${CROSS_TOOLCHAINS:-$WORK_ROOT/bm_prebuilt_toolchains}
        export SOC_HOST_TOOLCHAIN_PREFIX=$AARCH_PREFIX
        export DEVICE_TOOLCHAIN_PREFIX=$RISCV_PREFIX
        export FW_BINARY_DIR=build_sdk_dev
        unset SOC_CROSS_COMPILE SDK_VER
        rebuild_firmware

        FW_DIR=$TPU/build_sdk_dev/firmware_core
        cp -f "$FW_DIR/libfirmware_core.so" "$SDK/tpu_kernel_module/${LIB}_kernel_module.so"
        cp -f "$FW_DIR/libfirmware_core.a" "$SDK/lib/${LIB}.a"

        export CMODEL_FW_BINARY_DIR=build_sdk_cache
        export SOC_CROSS_COMPILE=ON SDK_VER=glibc_arm64
        unset FW_BINARY_DIR
        rebuild_firmware_cmodel
        cp -f "$TPU/build_sdk_cache/firmware_core/libcmodel_firmware.a" "$SDK/lib/${LIB}_cache.a"
        cp -f "$TPU/build_sdk_cache/firmware_core/libcmodel_firmware.so" "$SDK/lib/libcmodel_firmware_soc_cache.so" || true

        export KERNEL_MODULE_PATH="$SDK/tpu_kernel_module/${LIB}_kernel_module.so"
        BMLIB_STAGE=${MARS3_BMLIB_PATH:-$THIRD}
        export MARS3_BMLIB_PATH="$BMLIB_STAGE"
        BUILD=$TPU/build_sdk_tpudnn_soc
        rm -rf "$BUILD"
        export CHIP_ARCH=bm1686
        export CROSS_COMPILE="$AARCH_BIN/$AARCH_PREFIX"
        export SOC_CROSS_COMPILE=ON SDK_VER=glibc_arm64
        cmake -S "$TPU" -B "$BUILD" \
            -DCMAKE_BUILD_TYPE=Release -DUSING_CMODEL=OFF -DSOC_MODE=ON \
            -DUSING_TPUDNN=ON -DNO_TEST=ON -DUSING_BACKEND_API=OFF \
            -DUSING_MULTI_THREAD_ENGINE=ON \
            -DCMAKE_TOOLCHAIN_FILE="$TPU/toolchain-host.cmake" >/dev/null
        cmake --build "$BUILD" --target tpudnn_dynamic tpudnn -j "$JOBS" >/dev/null

        mkdir -p "$SDK/tpudnn/lib_soc"
        cp -f "$BUILD/tpuDNN/src/libtpudnn.so" "$SDK/tpudnn/lib_soc/libtpudnn.so"
        cp -f "$BUILD/tpuDNN/src/libtpudnn.a" "$SDK/tpudnn/lib_soc/libtpudnn.a"
    else
        cd "$TPU"
        source scripts/envsetup.sh mars3 >/dev/null
        export SOC_CROSS_COMPILE=ON
        export SDK_VER=glibc_arm64
        export MARS3_BMLIB_PATH=$TPU/samples/mars3/third_part/libsophon_glibc64
        unset FW_BINARY_DIR CMODEL_FW_BINARY_DIR
        export JOBS
        rebuild_firmware_and_tpudnn_lite

        FW_DIR=$TPU/build/firmware_core
        cp -f "$FW_DIR/libfirmware_core_lite.a" "$SDK/lib/${LIB}_glibc_arm64.a"
        cp -f "$FW_DIR/libfirmware_core_lite.so" "$SDK/tpu_kernel_module/${LIB}_glibc_arm64_kernel_module.so"
        # Copy tpuDNN before the cache helper wipes/reconfigures build/.
        mkdir -p "$SDK/tpudnn/lib"
        cp -f "$TPU/build/tpuDNN/src/libtpudnn.a" "$SDK/tpudnn/lib/libtpudnn_glibc_arm64.a"
        cp -f "$TPU/build/tpuDNN/src/libtpudnn.so" "$SDK/tpudnn/lib/libtpudnn_glibc_arm64.so"
        cp -f "$SDK/tpudnn/lib/libtpudnn_glibc_arm64.a" "$SDK/tpudnn/lib/libtpudnn.a"
        cp -f "$SDK/tpudnn/lib/libtpudnn_glibc_arm64.so" "$SDK/tpudnn/lib/libtpudnn.so"

        # Same cache-engine build as release.sh: required by samples' libcache_backend.
        export EXTRA_CONFIG="-DCMODEL_CACHE=ON -DUSING_OMP=OFF -DUSING_SRCMAP=OFF -DUSING_MULTI_THREAD_ENGINE=OFF"
        SOC_CROSS_COMPILE=ON SDK_VER=glibc_arm64 MARS3_BMLIB_PATH=$TPU/samples/mars3/third_part/libsophon_glibc64 rebuild_firmware_cmodel_lite
        cp -f "$TPU/build/firmware_core/libcmodel_firmware.a" "$SDK/lib/${LIB}_glibc_arm64_cache.a"
    fi
fi

if [ "$MODE" = cmodel ]; then
    cd "$TPU"
    if [ "$CHIP" = bm1688 ]; then
        source scripts/envsetup.sh bm1686 >/dev/null
        export CMODEL_FW_BINARY_DIR=build_sdk_cmodel
        unset SOC_CROSS_COMPILE SDK_VER FW_BINARY_DIR
        rebuild_firmware_cmodel
        cp -f "$TPU/build_sdk_cmodel/firmware_core/libcmodel_firmware.so" "$SDK/lib/libcmodel_firmware.so"
        [ -f "$TPU/build_sdk_cmodel/firmware_core/libcmodel_firmware.a" ] &&
          cp -f "$TPU/build_sdk_cmodel/firmware_core/libcmodel_firmware.a" "$SDK/lib/${LIB}_cache.a"

        BUILD=$TPU/build_sdk_tpudnn_cmodel
        rm -rf "$BUILD"
        unset SOC_CROSS_COMPILE SDK_VER CROSS_COMPILE KERNEL_MODULE_PATH
        export KERNEL_MODULE_PATH="$SDK/lib/libcmodel_firmware.so"
        ensure_x86_bmlib_stage
        export MARS3_BMLIB_PATH=$X86_BMLIB_STAGE
        cmake -S "$TPU" -B "$BUILD" \
            -DCMAKE_BUILD_TYPE=Release -DUSING_CMODEL=ON -DSOC_MODE=OFF \
            -DUSING_TPUDNN=ON -DNO_TEST=ON -DUSING_BACKEND_API=OFF \
            -DUSING_MULTI_THREAD_ENGINE=ON >/dev/null
        cmake --build "$BUILD" --target tpudnn_dynamic tpudnn -j "$JOBS" >/dev/null
        mkdir -p "$SDK/tpudnn/lib"
        cp -f "$BUILD/tpuDNN/src/libtpudnn.so" "$SDK/tpudnn/lib/libtpudnn.so"
        cp -f "$BUILD/tpuDNN/src/libtpudnn.a" "$SDK/tpudnn/lib/libtpudnn.a"
    else
        source scripts/envsetup.sh mars3 >/dev/null
        # cmodel must use the x86 libsophon runtime built by build_runtime_cmodel;
        # do not force MARS3_BMLIB_PATH to the aarch64 samples thirdpart here.
        unset MARS3_BMLIB_PATH
        unset SOC_CROSS_COMPILE SDK_VER FW_BINARY_DIR CMODEL_FW_BINARY_DIR
        rebuild_firmware_cmodel_and_tpudnn_lite
        OUT=$TPU/build
        cp -f "$OUT/firmware_core/libcmodel_firmware.so" "$SDK/lib/libcmodel_firmware.so" || true
        mkdir -p "$SDK/tpudnn/lib"
        [ -f "$OUT/tpuDNN/src/libtpudnn.so" ] &&
          cp -f "$OUT/tpuDNN/src/libtpudnn.so" "$SDK/tpudnn/lib/libtpudnn.so"
        [ -f "$OUT/tpuDNN/src/libtpudnn.a" ] &&
          cp -f "$OUT/tpuDNN/src/libtpudnn.a" "$SDK/tpudnn/lib/libtpudnn.a"
    fi
fi

# Version record for the stable directory, without making the path depend on it.
GIT_HASH=$(git -C "$TPU" rev-parse HEAD 2>/dev/null || echo unknown)
cat > "$SDK/scripts/version_info.sh" <<EOF
# generated by build_kernel_sdk.sh
export FIRMWARE_DATE=$(date +"%y%m%d")
export FIRMWARE_CHIPID=$FW
export FIRMWARE_COMMIT=${GIT_HASH:0:8}
export FIRMWARE_VERSION=3.1.7
EOF

echo "SDK ready: $SDK"
