#!/bin/bash
###############################################################################
# build_demo_mixed.sh - build / run the mixed-inference demo on bm1686 (tpulv6)
#
#   demo_mixed_inference mixes three workload sources in one process:
#     * bmodel inference   (bmrt + board/emulator firmware)
#     * tpu-kernel gemm    (samples device operator tpu_device_gemm.c)
#     * tpu-kernel binary  (samples device operator tpu_device_binary.c)
#
# usage:
#   ./build_demo_mixed.sh cmodel          # x86: build samples firmware + demo, then run
#   ./build_demo_mixed.sh cmodel build    # build only
#   ./build_demo_mixed.sh soc             # aarch64: cross build samples module + demo
#   ./build_demo_mixed.sh soc deploy      # + scp binaries/bmodel to BOARD (BOARD=linaro@IP)
#
# note: this is the bm1686 port of the MARS3 (tpulv8) demo.
#   * binary mode a  : plain tpu_kernel_launch (always available)
#   * binary mode b/c: tpudnn instruction cache. Needs a tpudnn build with the
#     bm1688 instr-cache support (TPU1686 tree) plus a cache backend library:
#       - cmodel: TPU_CACHE_BACKEND=<samples-built libcmodel.so> (codegen + ops)
#       - soc:    TPU_CACHE_BACKEND=<libcache_backend.so> and the SOC tpudnn
#     The in-tree SDK copy demo/SDKs/tpu-kernel-tpulv6_v3.1.7/tpudnn/{include,lib}
#     is the bm1686 cmodel tpudnn assembled from TPU1686; the soc variant lives
#     in tpudnn/lib_soc. Set BINARY_MODE=b|c and TPU_CACHE_BACKEND to use it.
#
# env overrides: TPU_KERNEL_SDK, WORK_ROOT, BMODEL, BOARD, JOBS, CROSS_TOOLCHAINS
###############################################################################
set -e

HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
DEMO_ROOT=$(cd "$HERE/.." && pwd)
TR_ROOT=$(cd "$DEMO_ROOT/.." && pwd)
WORK_ROOT=${WORK_ROOT:-$(cd "$TR_ROOT/../.." && pwd)}

MODE=${1:-cmodel}
ACTION=${2:-all}

SDK_ROOT=${TPU_KERNEL_SDK:-$DEMO_ROOT/SDKs/tpu-kernel-tpulv6_v3.1.7}
if [ ! -d "$SDK_ROOT/samples" ] || [ ! -f "$SDK_ROOT/tpudnn/include/tpuDNNInterface.h" ]; then
  echo "TPU-KERNEL SDK missing/incomplete: $SDK_ROOT"
  echo "running $HERE/build_kernel_sdk.sh $MODE bm1688"
  "$HERE/build_kernel_sdk.sh" "$MODE" bm1688
fi
if [ ! -d "$SDK_ROOT/samples" ] || [ ! -f "$SDK_ROOT/tpudnn/include/tpuDNNInterface.h" ]; then
  echo "TPU-KERNEL SDK not found: $SDK_ROOT"
  echo "build_kernel_sdk.sh did not produce the required SDK"
  exit 1
fi

export DEMO_SOURCE_FILE=${DEMO_SOURCE_FILE:-demo_mixed_inference_bm1688.cpp}

JOBS=${JOBS:-$(($(nproc) - 1))}
[ "$JOBS" -lt 1 ] && JOBS=1

SAMPLES_BUILD_CMODEL=$DEMO_ROOT/build_samples_cmodel
SAMPLES_BUILD_SOC=$DEMO_ROOT/build_samples_soc
DEMO_BUILD_CMODEL=$TR_ROOT/build_cmodel
DEMO_BUILD_SOC=$TR_ROOT/build_soc
THIRDPARTY_DIR=$TR_ROOT/build_thirdparty
THIRDPARTY_BAK=$TR_ROOT/build_thirdparty_x86

BMODEL=${BMODEL:-$DEMO_ROOT/models/yolov5s_b40_bm1688_int8_sym_1c.bmodel}
if [ ! -f "$BMODEL" ]; then
  BMODEL=$WORK_ROOT/models/a2/yolov5s_b40_bm1688_3subnet_1c/yolov5s_b40_bm1688_int8_sym_1c.bmodel
fi

# aarch64 host toolchain for the soc demo. gcc-arm-10.3 is the one the
# libtpudnn/libcache_backend soc artifacts are built with; linking them with
# linaro 6.3.1 fails on log2@GLIBC_2.29. Fall back to linaro if 10.3 is absent.
AARCH64_TOOLCHAIN=$WORK_ROOT/bm_prebuilt_toolchains/gcc-arm-10.3-2021.07-x86_64-aarch64-none-linux-gnu
AARCH64_PREFIX=aarch64-none-linux-gnu-
if [ ! -x "$AARCH64_TOOLCHAIN/bin/${AARCH64_PREFIX}gcc" ]; then
  AARCH64_TOOLCHAIN=$WORK_ROOT/bm_prebuilt_toolchains/gcc-linaro-6.3.1-2017.05-x86_64_aarch64-linux-gnu
  AARCH64_PREFIX=aarch64-linux-gnu-
fi
AARCH64_GCC=$AARCH64_TOOLCHAIN/bin/${AARCH64_PREFIX}gcc
AARCH64_GXX=$AARCH64_TOOLCHAIN/bin/${AARCH64_PREFIX}g++

# every child cmake/make must see the SDK identity of the requested mode
export TPUKERNEL_TOP="$SDK_ROOT"
export FIRMWARE_CHIPID=tpulv6
export SDK_VER=glibc_arm64

arch_of() { file -b "$1" 2>/dev/null | grep -q "aarch64" && echo aarch64 || echo x86; }

ensure_bmlib_so0() {
  if [ -f "$THIRDPARTY_DIR/lib/libbmlib.so" ] &&
     [ ! -e "$THIRDPARTY_DIR/lib/libbmlib.so.0" ]; then
    # libtpudnn.so has NEEDED libbmlib.so.0 even when the local thirdparty
    # build was configured without SOVERSION.
    ln -sf libbmlib.so "$THIRDPARTY_DIR/lib/libbmlib.so.0"
  fi
}

ensure_thirdparty() {
  local want=$1   # x86 | aarch64
  if [ -f "$THIRDPARTY_DIR/lib/libbmlib.so" ]; then
    local have=$(arch_of "$THIRDPARTY_DIR/lib/libbmlib.so")
    if [ "$have" = "$want" ]; then
      echo "thirdparty already $want"
      ensure_bmlib_so0
      return 0
    fi
  fi

  if [ "$want" = "aarch64" ]; then
    # Preserve any existing x86 thirdparty before replacing it with aarch64.
    if [ -d "$THIRDPARTY_DIR" ] && [ ! -d "$THIRDPARTY_BAK" ] &&
       [ -f "$THIRDPARTY_DIR/lib/libbmlib.so" ] &&
       [ "$(arch_of "$THIRDPARTY_DIR/lib/libbmlib.so")" = "x86" ]; then
      echo "backing up x86 thirdparty -> build_thirdparty_x86"
      mv "$THIRDPARTY_DIR" "$THIRDPARTY_BAK"
    fi
    echo "building aarch64 thirdparty (bmlib/tpu-bmodel/tpu-cpuop)"
    CROSS_TOOLCHAINS=${CROSS_TOOLCHAINS:-$WORK_ROOT/bm_prebuilt_toolchains}       "$TR_ROOT/scripts/build_thirdparty_soc.sh"
  else
    # x86 cmodel needs host bmlib. If an x86 backup exists restore it; if no
    # backup exists (for example, after a soc build), rebuild host thirdparty
    # instead of failing with a misleading no-backup error.
    if [ -d "$THIRDPARTY_BAK" ] && [ -f "$THIRDPARTY_BAK/lib/libbmlib.so" ]; then
      echo "restoring x86 thirdparty from build_thirdparty_x86"
      rm -rf "$THIRDPARTY_DIR"
      mv "$THIRDPARTY_BAK" "$THIRDPARTY_DIR"
    else
      if [ -d "$THIRDPARTY_DIR" ]; then
        echo "backing up non-x86 thirdparty -> build_thirdparty_soc_backup"
        rm -rf "$TR_ROOT/build_thirdparty_soc_backup"
        mv "$THIRDPARTY_DIR" "$TR_ROOT/build_thirdparty_soc_backup"
      fi
      echo "building x86 thirdparty for cmodel"
      "$TR_ROOT/scripts/build_thirdparty.sh"
    fi
  fi
  if [ ! -f "$THIRDPARTY_DIR/lib/libbmlib.so" ] ||
     [ "$(arch_of "$THIRDPARTY_DIR/lib/libbmlib.so")" != "$want" ]; then
    echo "ERROR: thirdparty does not match requested arch $want" >&2
    exit 1
  fi
  ensure_bmlib_so0
}

build_samples_cmodel() {
  if [ ! -f "$SDK_ROOT/lib/libcmodel_firmware.so" ]; then
    "$HERE/build_kernel_sdk.sh" cmodel bm1688
  fi
  export TPUKERNEL_DEV_MODE=cmodel
  export BMLIB_CMODEL_PATH="$SDK_ROOT/lib/libcmodel_firmware.so"
  export SOC_SDK="$THIRDPARTY_DIR"
  rm -rf "$SAMPLES_BUILD_CMODEL"
  mkdir -p "$SAMPLES_BUILD_CMODEL"
  ( cd "$SAMPLES_BUILD_CMODEL" &&
    cmake "$SDK_ROOT/samples" -DCMAKE_BUILD_TYPE=Release >/dev/null &&
    cmake --build . --target gen_kernel_module_data_target firmware -j "$JOBS" )
  echo "samples cmodel firmware: $SAMPLES_BUILD_CMODEL/libcmodel.so"
}

build_demo_cmodel() {
  rm -rf "$DEMO_BUILD_CMODEL"
  ONLY_TEST=1 THIRDPARTY_DIR="$THIRDPARTY_DIR" \
    cmake -S "$TR_ROOT" -B "$DEMO_BUILD_CMODEL" -DCMAKE_BUILD_TYPE=Release >/dev/null
  cmake --build "$DEMO_BUILD_CMODEL" --target demo_mixed_inference -j "$JOBS"
}

run_cmodel() {
  local bin=$DEMO_BUILD_CMODEL/demo_mixed_inference
  [ -x "$bin" ] || { echo "missing $bin"; exit 1; }
  local fw=$SAMPLES_BUILD_CMODEL/libcmodel.so
  [ -f "$fw" ] || fw=$THIRDPARTY_DIR/lib/libcmodel_bm1686.so
  local bin_mode=${BINARY_MODE:-a}
  # instruction cache: the samples firmware doubles as the codegen backend
  # (it exports set_output_buffer/sg_api_batch_kernel_entry through the engine)
  if [ "$bin_mode" != "a" ]; then
    export TPU_CACHE_BACKEND=${TPU_CACHE_BACKEND:-$fw}
  fi
  echo "=== cmodel run (firmware: $fw, binary mode: $bin_mode) ==="
  TPUKERNEL_FIRMWARE_PATH="$fw" \
  LD_LIBRARY_PATH="$DEMO_BUILD_CMODEL:$THIRDPARTY_DIR/lib:$SDK_ROOT/tpudnn/lib:$LD_LIBRARY_PATH" \
    "$bin" --bmodel "$BMODEL" --loops 1 \
           --gemm-threads 1 --gemm-tasks 8 --binary-threads 2 --binary-tasks 8 \
           --binary-mode "$bin_mode" "$@"
}

build_samples_soc() {
  if [ ! -f "$SDK_ROOT/lib/libtpulv6_cache.a" ]; then
    "$HERE/build_kernel_sdk.sh" soc bm1688
  fi
  export TPUKERNEL_DEV_MODE=soc
  unset BMLIB_CMODEL_PATH
  export CROSS_TOOLCHAINS=${CROSS_TOOLCHAINS:-$WORK_ROOT/bm_prebuilt_toolchains}
  # tpulv6 is a mixed-toolchain build: samples/soc.cmake compiles device/ with
  # the Xuantie riscv64 compiler and host/ with aarch64, reading both prefixes
  # from the environment. They are derived here on purpose instead of sourcing
  # scripts/envsetup.sh, which would try to download toolchains when
  # CROSS_TOOLCHAINS is not already populated.
  export SOC_HOST_TOOLCHAIN_PREFIX=$AARCH64_PREFIX
  export DEVICE_TOOLCHAIN_PREFIX=$CROSS_TOOLCHAINS/Xuantie-900-gcc-linux-5.10.4-glibc-x86_64-V2.6.1/bin/riscv64-unknown-linux-gnu-
  export PATH=$AARCH64_TOOLCHAIN/bin:$PATH
  export SOC_SDK=${SOC_SDK:-$THIRDPARTY_DIR}
  for tool in "${DEVICE_TOOLCHAIN_PREFIX}gcc" "${SOC_HOST_TOOLCHAIN_PREFIX}gcc"; do
    command -v "$tool" >/dev/null || { echo "toolchain not found: $tool"; exit 1; }
  done
  rm -rf "$SAMPLES_BUILD_SOC"
  mkdir -p "$SAMPLES_BUILD_SOC"
  ( cd "$SAMPLES_BUILD_SOC" &&
    cmake "$SDK_ROOT/samples" -DCMAKE_BUILD_TYPE=Release >/dev/null &&
    cmake --build . --target libtpulv6_kernel_module gen_kernel_module_data_target libcache_backend -j "$JOBS" )
  echo "samples soc kernel module: $SAMPLES_BUILD_SOC/libtpulv6_kernel_module.so"
  echo "samples soc cache backend: $SAMPLES_BUILD_SOC/libcache_backend.so"
}

build_demo_soc() {
  local km=$SAMPLES_BUILD_SOC/libtpulv6_kernel_module.so
  [ -f "$km" ] || { echo "missing $km (run samples soc build first)"; exit 1; }
  rm -rf "$DEMO_BUILD_SOC"
  ONLY_TEST=1 THIRDPARTY_DIR="$THIRDPARTY_DIR" \
    cmake -S "$TR_ROOT" -B "$DEMO_BUILD_SOC" -DCMAKE_BUILD_TYPE=Release -DSOC_MODE=ON \
          -DCMAKE_C_COMPILER="$AARCH64_GCC" -DCMAKE_CXX_COMPILER="$AARCH64_GXX" \
          -DSAMPLES_KERNEL_MODULE="$km" >/dev/null
  cmake --build "$DEMO_BUILD_SOC" --target demo_mixed_inference -j "$JOBS"
}

deploy_soc() {
  local BOARD=${BOARD:-linaro@192.168.150.1}
  local REMOTE_DIR=${REMOTE_DIR:-/home/linaro/yingshi}
  ssh -o BatchMode=yes "$BOARD" "mkdir -p $REMOTE_DIR"
  scp -O "$DEMO_BUILD_SOC/demo_mixed_inference" \
         "$DEMO_BUILD_SOC/libbmrt.so" \
         "$THIRDPARTY_DIR/lib/libbmlib.so" \
         "$SAMPLES_BUILD_SOC/libtpulv6_kernel_module.so" \
         "$SAMPLES_BUILD_SOC/libcache_backend.so" \
         "$SDK_ROOT/tpudnn/lib_soc/libtpudnn.so" \
         "$BMODEL" "$BOARD:$REMOTE_DIR/"
  # libtpudnn.so NEEDs libbmlib.so.0 (SOVERSION of the SDK bmlib) while the
  # demo/libbmrt link libbmlib.so; point both names at the same file so the
  # process keeps a single bmlib instance.
  ssh -o BatchMode=yes "$BOARD" "cd $REMOTE_DIR && ln -sf libbmlib.so libbmlib.so.0"
  echo "deployed to $BOARD:$REMOTE_DIR"
  cat <<EOF

on the board:
  cd $REMOTE_DIR
  export LD_LIBRARY_PATH=\$PWD:\$LD_LIBRARY_PATH
  export BMRUNTIME_USING_FIRMWARE=<board bmodel firmware, e.g. /opt/sophon/libsophon-current/lib/libbmtpulv60_kernel_module.so>
  ./demo_mixed_inference --bmodel $(basename "$BMODEL") --loops 1 \\
      --gemm-threads 1 --binary-threads 2 --binary-mode a
  # instruction cache (mode b/c) additionally needs the soc cache backend:
  #   export TPU_KERNEL_MODULE_PATH=\$PWD/libtpulv6_kernel_module.so
  #   export TPU_CACHE_BACKEND=\$PWD/libcache_backend.so
  #   ./demo_mixed_inference --binary-threads 1 --binary-tasks 3 --binary-mode c
  # mode b needs host-side graph replay on bm1686 SoC (device replay hangs the
  # C906: bmdrv_thread_sync_api timeout), tpuDNN opt-in switch:
  #   export TPU_GRAPH_HOST_REPLAY=1
  #   ./demo_mixed_inference --binary-threads 1 --binary-tasks 3 --binary-mode b
EOF
}

echo "mode=$MODE sdk=$SDK_ROOT demo=$DEMO_ROOT"
case "$MODE" in
  cmodel)
    ensure_thirdparty x86
    case "$ACTION" in
      build) build_samples_cmodel; build_demo_cmodel ;;
      all|*) build_samples_cmodel; build_demo_cmodel; run_cmodel ;;
    esac
    ;;
  soc)
    ensure_thirdparty aarch64
    build_samples_soc
    build_demo_soc
    echo "built: $DEMO_BUILD_SOC/demo_mixed_inference"
    if [ "$ACTION" = "deploy" ]; then deploy_soc; fi
    ;;
  *) echo "usage: $0 {cmodel|soc} [build|deploy]"; exit 1 ;;
esac
