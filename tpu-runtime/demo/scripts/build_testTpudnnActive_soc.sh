#!/usr/bin/env bash
# Build bm1686 SoC firmware + testTpudnnActive + libcache_backend.
#
# Outputs:
#   $TPU/$FW_BUILD/firmware_core/libfirmware_core.so
#   $TEST_BUILD/tpuDNN/tests/testTpudnnActive
#   $CACHE_BUILD/libcache_backend.so
set -eo pipefail

SCRIPT_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)   # tpu-runtime/demo/scripts
RT_ROOT=$(cd "$SCRIPT_DIR/../.." && pwd)                    # tpu-runtime checkout
LIBSOPHON=${LIBSOPHON_TOP:-$(cd "$RT_ROOT/.." && pwd)}     # libsophon checkout that hosts tpu-runtime
WORK=${WORK:-$(cd "$LIBSOPHON/.." && pwd)}                 # parent holding libsophon + TPU1686 + toolchains
TPU=${TPU1686_TOP:-$WORK/TPU1686}
SDK=${TPU_KERNEL_SDK:-$RT_ROOT/demo/SDKs/tpu-kernel-tpulv6_v3.1.7}
TOOLCHAINS=${CROSS_TOOLCHAINS:-$WORK/bm_prebuilt_toolchains}
AARCH64_BIN=$TOOLCHAINS/gcc-arm-10.3-2021.07-x86_64-aarch64-none-linux-gnu/bin
AARCH64_PREFIX=$AARCH64_BIN/aarch64-none-linux-gnu-
RISCV_PREFIX=$TOOLCHAINS/Xuantie-900-gcc-linux-5.10.4-glibc-x86_64-V2.6.1/bin/riscv64-unknown-linux-gnu-

FW_BUILD=${FW_BUILD:-build_fw_tpudnnActive_soc}
TEST_BUILD=${TEST_BUILD:-$TPU/build_test_tpudnnActive_soc}
CACHE_BUILD=${CACHE_BUILD:-$RT_ROOT/demo/build_cache_tpudnnActive_soc}
BMLIB_STAGE=${BMLIB_STAGE:-/tmp/bmlib_soc_stage}
JOBS=${JOBS:-16}

for p in "$TPU" "$SDK" "$AARCH64_BIN/aarch64-none-linux-gnu-gcc" \
         "$TOOLCHAINS/Xuantie-900-gcc-linux-5.10.4-glibc-x86_64-V2.6.1/bin/riscv64-unknown-linux-gnu-gcc"; do
    if [ ! -e "$p" ]; then
        echo "missing required path: $p" >&2
        exit 1
    fi
done

# ---- aarch64 bmlib stage -------------------------------------------------
mkdir -p "$BMLIB_STAGE/lib" "$BMLIB_STAGE/include"
cp -a "$LIBSOPHON"/tpu-runtime/build_thirdparty/lib/libbmlib.so* "$BMLIB_STAGE/lib/"
cp -a "$LIBSOPHON"/tpu-runtime/build_thirdparty/include/*.h "$BMLIB_STAGE/include/"

# ---- firmware core -------------------------------------------------------
cd "$TPU"
# shellcheck disable=SC1091
source scripts/envsetup.sh bm1686

# rebuild_firmware prepends $SG1684X_TOP, so keep FW_BINARY_DIR relative.
export FW_BINARY_DIR="$FW_BUILD"
rebuild_firmware

FW_SO=$TPU/$FW_BUILD/firmware_core/libfirmware_core.so
if [ ! -f "$FW_SO" ]; then
    echo "firmware build did not produce $FW_SO" >&2
    exit 1
fi

# ---- testTpudnnActive ----------------------------------------------------
export CROSS_COMPILE="$AARCH64_PREFIX"
export SOC_CROSS_COMPILE=ON
export SDK_VER=glibc_arm64
export MARS3_BMLIB_PATH="$BMLIB_STAGE"
export MINIMAL_BUILD_TPUDNN=1
export KERNEL_MODULE_PATH="$FW_SO"

rm -rf "$TEST_BUILD"
cmake -S "$TPU" -B "$TEST_BUILD" \
    -DCMAKE_BUILD_TYPE=Release \
    -DUSING_CMODEL=OFF \
    -DSOC_MODE=ON \
    -DUSING_TPUDNN=ON \
    -DNO_TEST=ON \
    -DUSING_BACKEND_API=OFF \
    -DUSING_MULTI_THREAD_ENGINE=ON \
    -DUSING_TPUDNN_TESTS=ON \
    -DCMAKE_TOOLCHAIN_FILE="$TPU/toolchain-host.cmake"
cmake --build "$TEST_BUILD" --target testTpudnnActive -j "$JOBS"

# ---- libcache_backend.so -------------------------------------------------
export TPUKERNEL_TOP="$SDK"
export FIRMWARE_CHIPID=tpulv6
export TPUKERNEL_DEV_MODE=soc
export CROSS_TOOLCHAINS="$TOOLCHAINS"
export SOC_HOST_TOOLCHAIN_PREFIX=aarch64-none-linux-gnu-
export DEVICE_TOOLCHAIN_PREFIX="$RISCV_PREFIX"
export PATH="$AARCH64_BIN:$PATH"
export SOC_SDK="$RT_ROOT/build_thirdparty"

rm -rf "$CACHE_BUILD"
cmake -S "$SDK/samples" -B "$CACHE_BUILD" -DCMAKE_BUILD_TYPE=Release
cmake --build "$CACHE_BUILD" --target libcache_backend -j "$JOBS"

echo
echo "build done:"
echo "  firmware : $FW_SO"
echo "  test     : $TEST_BUILD/tpuDNN/tests/testTpudnnActive"
echo "  cache    : $CACHE_BUILD/libcache_backend.so"
