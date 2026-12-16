#!/bin/bash
 # Build script for demo_mixed_inference.
#
# Kernel module source: the device operators (gemm + binary) are built by the
# official TPU-KERNEL samples build (demo/SDKs/tpu-kernel-tpulv8_v3.1.7/
# samples, see doc/TPU-KERNEL快速入门指南.pdf section 1.3) into
#   soc:    libtpulv8_glibc_arm64_kernel_module.so  (+ libcache_backend.so)
#   cmodel: libcmodel.so (loaded via TPUKERNEL_FIRMWARE_PATH)
# The soc module is embedded into the demo as kernel_module_data.h and loaded
# from memory; no TPU1686 firmware build is involved. bmodel inference keeps
# its own firmware (BMRUNTIME_USING_FIRMWARE on soc, TPUKERNEL_FIRMWARE_PATH
# on cmodel).
#
# The build mode is gated on the branch of the libsophon checkout hosting this
# script (tpu-runtime is a submodule of libsophon):
#   branch mars3_dev -> soc only    (aarch64 cross build, runs on MARS3 board)
#   branch master    -> cmodel only (native x86 build, runs on this host);
#                         bm1684x cmodel/soc on master is a reserved extension
#                         point and is not wired up yet
#
# Usage:
#   ./demo/scripts/build_demo_mixed.sh soc
#   ./demo/scripts/build_demo_mixed.sh cmodel
#
# All resources are resolved relative to this script, nothing is hardcoded:
#   <libsophon>/tpu-runtime/demo/scripts/build_demo_mixed.sh
#   host-tools/ lives next to <libsophon>
#   cmodel/soc TPU-KERNEL SDKs live in <tpu-runtime>/demo/SDKs/
#   demo bmodel lives in <tpu-runtime>/demo/models/
#
# Environment overrides:
#   TPU_KERNEL_SDK       TPU-KERNEL SDK root, default
#                        <tpu-runtime>/demo/SDKs/tpu-kernel-tpulv8_v3.1.7
#   TPUDNN_SDK           alias of TPU_KERNEL_SDK (kept for old cmodel-only setups)
#   TPUDNN_SOC_SDK       alias of TPU_KERNEL_SDK (kept for old soc-only setups)
#   CROSS_COMPILE_PATH   aarch64 toolchain root, or its parent dir (soc mode;
#                        default <libsophon>/../bm_prebuilt_toolchains)
#
# The soc and cmodel halves of the SDK are merged into a single tree, so both
# modes build against tpu-kernel-tpulv8_v3.1.7: it carries the aarch64 device
# libs (lib/libtpulv8_*.a, tpudnn/lib/libtpudnn_<arch>.a, tpu_kernel_module/)
# for soc and the host libs (lib/libcmodel_firmware.so, lib/libbmlib*,
# tpudnn/lib/libtpudnn.so) plus the samples tree for cmodel.
set -e
export EXTRA_CONFIG="-DCMAKE_BUILD_TYPE=Debug"

MODE="${1:-}"
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
RT_ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"        # tpu-runtime submodule root
LIBSOPHON_TREE="$(cd "$RT_ROOT/.." && pwd)"       # hosting libsophon checkout
WORK_ROOT="$(cd "$LIBSOPHON_TREE/.." && pwd)"     # sibling resources: TPU1686, models, toolchains
BRANCH="$(git -C "$LIBSOPHON_TREE" rev-parse --abbrev-ref HEAD 2>/dev/null || echo unknown)"

# single merged TPU-KERNEL SDK for both modes (soc device libs + cmodel host
# libs + samples); the env aliases above all resolve to the same root
SDK_ROOT="${TPU_KERNEL_SDK:-${TPUDNN_SDK:-${TPUDNN_SOC_SDK:-$RT_ROOT/demo/SDKs/tpu-kernel-tpulv8_v3.1.7}}}"
# demo/src/CMakeLists.txt picks tpudnn include/lib by mode through these env
# vars; both point at the merged SDK so either mode resolves to the same tree
export TPUDNN_SDK="$SDK_ROOT"
export TPUDNN_SOC_SDK="$SDK_ROOT"
export DEMO_SOURCE_FILE=${DEMO_SOURCE_FILE:-demo_mixed_inference_mars3.cpp}

# Chip-aware SDK check/build. MODE can be soc or cmodel on either worktree;
# branch only controls the default when MODE was not supplied.
case "$MODE" in
  "") MODE=soc ;;
  soc|cmodel) ;;
  *) echo "[build] unsupported mode: $MODE (use soc|cmodel)"; exit 2 ;;
esac
if [ ! -d "$SDK_ROOT/samples" ] || [ ! -f "$SDK_ROOT/tpudnn/include/tpuDNNInterface.h" ]; then
  echo "[build] SDK missing/incomplete, running build_kernel_sdk.sh $MODE mars3"
  "$SCRIPT_DIR/build_kernel_sdk.sh" "$MODE" mars3
fi
if [ ! -d "$SDK_ROOT/samples" ] || [ ! -f "$SDK_ROOT/tpudnn/include/tpuDNNInterface.h" ]; then
  echo "[build] TPU-KERNEL SDK not found: $SDK_ROOT"
  exit 1
fi
BMODEL_DEFAULT="$RT_ROOT/demo/models/yolov5s_bf16.bmodel"
SAMPLES_SRC="$SDK_ROOT/samples"
KERNEL_MODULE_NAME="libtpulv8_glibc_arm64_kernel_module.so"
BMODEL_FIRMWARE="$LIBSOPHON_TREE/tpu-kernel/lib/glibc_arm64/libtpu_kernel_module.so"

# Official samples build (TPU-KERNEL快速入门指南 1.3): builds the device
# operators only, host sample apps are skipped.
#   soc:    TPUKERNEL_TOP=merged sdk (lib/libtpulv8_glibc_arm64.a), SOC_SDK=soc
#           libsophon install for the host apps (not built, but configure
#           wants the path)
#   cmodel: TPUKERNEL_TOP=merged sdk, firmware links BMLIB_CMODEL_PATH
build_samples_device() {
  local mode="$1"
  local build="$RT_ROOT/demo/build_samples_$mode"
  local hosttc="$WORK_ROOT/host-tools/gcc/arm-gnu-toolchain-11.3.rel1-x86_64-aarch64-none-linux-gnu/bin/aarch64-none-linux-gnu-gcc"
  if [ ! -x "$hosttc" ]; then
    echo "[$mode] missing host-tools 11.3 aarch64 gcc under $WORK_ROOT/host-tools"
    exit 1
  fi

  export SDK_VER=glibc_arm64
  export FIRMWARE_CHIPID=tpulv8
  export TPUKERNEL_DEV_MODE="$mode"
  export DEVICE_TOOLCHAIN_PREFIX="$WORK_ROOT/host-tools/gcc/"
  # both modes configure the samples against the same merged SDK tree
  export TPUKERNEL_TOP="$SDK_ROOT"

  local targets
  if [ "$mode" = "soc" ]; then
    unset BMLIB_CMODEL_PATH TPUKERNEL_FIRMWARE_PATH
    export SOC_SDK="$2"
    targets="libtpulv8_glibc_arm64_kernel_module libcache_backend gen_kernel_module_data_target"
  else
    # the samples firmware links the TPU1686 mars3 cmodel engine (pure
    # simulator + fullnet + CV184X chip id); the SDK's stock engine reports
    # chip 0x1686, which rejects CV184X bmodels. the engine's SONAME is
    # libcmodel_firmware.so, so it is stored under that name in demo/
    # cmodel_engine to win the runtime search over the stock engine
    export BMLIB_CMODEL_PATH="$RT_ROOT/demo/cmodel_engine/libcmodel_firmware.so"
    targets="firmware gen_kernel_module_data_target"
  fi

  # full rebuild each time: the firmware DT_NEEDED embeds
  # BMLIB_CMODEL_PATH/TPUKERNEL_TOP absolute paths, env changes must not be
  # masked by a stale build tree
  rm -rf "$build"
  mkdir -p "$build"
  (cd "$build" && cmake "$SAMPLES_SRC") || exit 1
  (cd "$build" && cmake --build . --target $targets -j$(nproc)) || exit 1

  if [ "$mode" = "soc" ]; then
    local module="$build/$KERNEL_MODULE_NAME"
    if [ "$(readelf -h "$module" | grep -c 'Machine:.*AArch64')" -ne 1 ] || \
       [ "$(nm -D "$module" | grep -cE ' tpu_kernel_(api_gemm|binary_entry)$')" -ne 2 ]; then
      echo "[soc] kernel module check FAILED (arch or tpu_kernel_api_gemm/tpu_kernel_binary_entry): $module"
      exit 1
    fi
    echo "[soc] kernel module ok: $module"
  else
    local fw="$build/libcmodel.so"
    if [ "$(nm -D "$fw" | grep -cE ' tpu_kernel_(api_gemm|binary_entry)$')" -ne 2 ] || \
       ! ldd "$fw" | grep -q libcmodel_firmware; then
      echo "[cmodel] firmware check FAILED (operators or libcmodel_firmware dependency): $fw"
      exit 1
    fi
    echo "[cmodel] firmware ok: $fw (gemm/binary + fullnet via libcmodel_firmware)"
  fi
}

build_cmodel() {
  local rt="$RT_ROOT"
  local build="$rt/build"
  local thirdparty="$rt/build_thirdparty"
  if [ ! -d "$thirdparty" ]; then
    echo "[cmodel] build_thirdparty missing under $rt, run scripts/build_thirdparty.sh first"
    exit 1
  fi

  # samples host apps configure against this; the demo links the freshly
  # built bmrt in $build instead
  export SOC_SDK="$thirdparty"
  build_samples_device cmodel

  # Fresh native configure every run. Reusing a prior build/ CMakeCache can
  # keep an aarch64 compiler and then fail while linking the x86 tpudnn SDK.
  rm -rf "$build"
  mkdir -p "$build"
  cd "$build"
  ONLY_TEST=1 THIRDPARTY_DIR="$thirdparty"     cmake -DCMAKE_BUILD_TYPE=Debug -G Ninja           -DLIB_DIR="$LIBSOPHON_TREE/3rdparty/x86"           -DLIBRARY_PATH="$SDK_ROOT/lib"           -DCMAKE_INSTALL_PREFIX="$PWD/install"           -DCMAKE_LIBRARY_PATH="$SDK_ROOT/lib"           "$LIBSOPHON_TREE" > /dev/null
  cmake --build . --target demo_mixed_inference -j$(nproc)

  cat <<EOF

[cmodel] build ok:
  $build/demo_mixed_inference
  samples firmware: $rt/demo/build_samples_cmodel/libcmodel.so

[cmodel] run:
  cd $build
  export TPUKERNEL_FIRMWARE_PATH=$rt/demo/build_samples_cmodel/libcmodel.so
  # demo/cmodel_engine must precede build_thirdparty/lib: both carry a file
  # named libcmodel_firmware.so (mars3 engine vs stock 1686 engine)
  export LD_LIBRARY_PATH=$build:$rt/demo/cmodel_engine:$thirdparty/lib:\$LD_LIBRARY_PATH
  # gemm/binary (kernel module data is embedded; firmware resolves functions);
  # gemm defaults to int8: mars3 has no fp32 mm (cmodel engine and soc device
  # both reject/hang the bfp16/fp32 gemm paths)
  ./demo_mixed_inference --gemm-threads 1 --binary-threads 0            # gemm only (int8)
  ./demo_mixed_inference --gemm-threads 0 --binary-threads 2 --binary-mode a
  # bmodel + gemm + binary full mix (fullnet comes from libcmodel_firmware.so):
  ./demo_mixed_inference --bmodel $BMODEL_DEFAULT --loops 3 --gemm-tasks 8 \\
      --gemm-threads 1 --binary-threads 1 --binary-tasks 8 --binary-mode b
EOF
}

resolve_aarch64_toolchain() {
  local tc=""
  tc=$(ls -d "$WORK_ROOT"/host-tools/gcc/arm-gnu-toolchain-*aarch64-none-linux-gnu 2>/dev/null | head -1)
  if [ -z "$tc" ]; then
    local search="${CROSS_COMPILE_PATH:-$WORK_ROOT/bm_prebuilt_toolchains}"
    if ls "$search"/bin/aarch64*-gcc >/dev/null 2>&1; then
      tc="$search"
    else
      tc=$(ls -d "$search"/gcc-linaro-*aarch64*linux-gnu* "$search"/arm-gnu-toolchain-*aarch64*linux-gnu* 2>/dev/null | head -1)
    fi
  fi
  if [ -z "$tc" ] && [ -x /usr/bin/aarch64-linux-gnu-gcc ]; then
    echo "[soc] WARNING: no aarch64 toolchain dir found under $search, falling back to system /usr/bin/aarch64-linux-gnu-gcc (binaries may need newer glibc on the board)" >&2
    TC_PREFIX="/usr/bin/aarch64-linux-gnu-"
    TC_ROOT=""
    return
  fi
  if [ -z "$tc" ]; then
    echo "[soc] no aarch64 cross compiler found, set CROSS_COMPILE_PATH=<toolchain-root-or-parent>"
    exit 1
  fi
  local gcc_bin=$(ls "$tc"/bin/aarch64*-gcc 2>/dev/null | head -1)
  TC_ROOT="$tc"
  TC_PREFIX="${gcc_bin%gcc}"
}

build_soc() {
  local tree="$LIBSOPHON_TREE"
  local build="$tree/build_soc"
  resolve_aarch64_toolchain
  echo "[soc] toolchain prefix: $TC_PREFIX"

  mkdir -p "$build"
  cd "$build"
  if [ -f CMakeCache.txt ] && ! grep -q "CMAKE_CXX_COMPILER:.*${TC_PREFIX}g++" CMakeCache.txt; then
    echo "[soc] compiler changed, reconfiguring from scratch"
    rm -rf CMakeCache.txt CMakeFiles
  fi
  cmake -DPLATFORM=soc \
    -DCROSS_COMPILE="$TC_PREFIX" \
    -DCROSS_COMPILE_PATH="$TC_ROOT" \
    -DCMAKE_TOOLCHAIN_FILE="$tree/toolchain-aarch64-linux.cmake" \
    -DLIB_DIR="$tree/3rdparty/arm64/soc" \
    -DCMAKE_BUILD_TYPE=Debug \
    -DSAMPLES_KERNEL_MODULE="$RT_ROOT/demo/build_samples_soc/$KERNEL_MODULE_NAME" \
    -DCMAKE_INSTALL_PREFIX="$PWD/install" "$tree" > /dev/null
  cmake --build . --target bmlib -j$(nproc)

  # minimal soc libsophon layout (SOC_SDK) for the samples configure: the
  # freshly built libbmlib.so plus its headers; samples host apps are not built
  local soc_sdk="$RT_ROOT/demo/build_samples_soc/libsophon"
  mkdir -p "$soc_sdk/lib" "$soc_sdk/include"
  cp -f "$build"/bmlib/libbmlib.so* "$soc_sdk/lib/"
  cp -f "$tree"/bmlib/include/bmlib_runtime.h "$soc_sdk/include/"
  build_samples_device soc "$soc_sdk"

  cmake --build . --target demo_mixed_inference -j$(nproc)

  local samples="$RT_ROOT/demo/build_samples_soc"
  local yield_bin="$build/tpu-runtime/demo_mixed_inference"
  cat <<EOF

[soc] build ok:
  $yield_bin (kernel module embedded as kernel_module_data)
  samples artifacts: $samples/{$KERNEL_MODULE_NAME,libcache_backend.so}

[soc] deploy to board:
  scp $yield_bin root@<board>:/root/
  scp $samples/libcache_backend.so root@<board>:/root/    # binary modes b/c
  scp $samples/$KERNEL_MODULE_NAME root@<board>:/root/    # optional: file mode via TPU_KERNEL_MODULE_PATH
  scp $BMODEL_FIRMWARE root@<board>:/root/libtpu_kernel_module.so   # bmodel firmware
  scp $BMODEL_DEFAULT root@<board>:/root/yolov5s_bf16.bmodel

[soc] run on board:
  # gemm (int8 only: mars3 has no fp32 mm, bfp16/fp32 gemm hangs) / binary
  # mode a: nothing to export, the module is embedded
  ./demo_mixed_inference --gemm-threads 1 --binary-threads 0            # gemm only
  ./demo_mixed_inference --gemm-threads 0 --binary-threads 2 --binary-mode a
  # binary modes b/c additionally need (tpudnn resolves the module by file):
  export TPU_KERNEL_MODULE_PATH=/root/$KERNEL_MODULE_NAME
  export SOC_DDR_START_ADDR=0x8b500000   # confirm via: dmesg | grep "platform carveout"
  export TPU_CACHE_BACKEND=/root/libcache_backend.so
  export CMODEL_MEMORY_SIZE=0x1
  # bmodel keeps its own firmware:
  export BMRUNTIME_USING_FIRMWARE=/root/libtpu_kernel_module.so
  ./demo_mixed_inference --bmodel /root/yolov5s_bf16.bmodel --loops 3 \\
      --gemm-tasks 8 --gemm-threads 1 --binary-tasks 8 --binary-threads 1 --binary-mode b
EOF
}

case "$MODE" in
  cmodel) build_cmodel ;;
  soc)    build_soc ;;
  *) echo "unknown mode: $MODE (use cmodel|soc)"; exit 1 ;;
esac
