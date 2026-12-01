#!/bin/sh
set -eu

HERE=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
cd "$HERE"

export LD_LIBRARY_PATH="$HERE${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
export TPU_CACHE_BACKEND="$HERE/libcache_backend.so"

# Device replay is the default; do not inherit host-replay/debug settings.
unset TPU_GRAPH_HOST_REPLAY TPUDNN_BATCH_HEX_DUMP
unset TPUKERNEL_FIRMWARE_PATH BMRUNTIME_USING_FIRMWARE

usage() {
    cat <<'USAGE'
Usage:
  ./run.sh test
  ./run.sh demo --gemm-threads 0 --binary-threads 1 --binary-tasks 3 --binary-mode b
  ./run.sh all
  ./run.sh bmodel /path/to/model.bmodel

  test   : run testTpudnnActive -c 1
  demo   : run demo_mixed_inference with the remaining arguments
  all    : run test -c 1, then demo modes a/b/c
  bmodel : run demo with one bmodel (binary off)
USAGE
}

case "${1:-}" in
    test)
        shift
        # testTpudnnActive embeds the firmware core; do not override it with
        # the samples module (which is only needed for demo custom ops).
        unset TPU_KERNEL_MODULE_PATH
        exec ./testTpudnnActive -c 1 "$@"
        ;;
    demo)
        shift
        [ "$#" -gt 0 ] || { usage; exit 2; }
        export TPU_KERNEL_MODULE_PATH="$HERE/libtpulv6_kernel_module.so"
        exec ./demo_mixed_inference "$@"
        ;;
    all)
        unset TPU_KERNEL_MODULE_PATH
        ./testTpudnnActive -c 1
        export TPU_KERNEL_MODULE_PATH="$HERE/libtpulv6_kernel_module.so"
        for mode in a b c; do
            ./demo_mixed_inference --gemm-threads 0 \
                --binary-threads 1 --binary-tasks 3 --binary-mode "$mode"
        done
        ;;
    bmodel)
        shift
        [ "$#" -eq 1 ] || { usage; exit 2; }
        exec ./demo_mixed_inference --bmodel "$1" --loops 1 \
            --gemm-threads 0 --binary-threads 0
        ;;
    *)
        usage
        exit 2
        ;;
esac
