#!/usr/bin/env bash
# Deploy and run testTpudnnActive -c 1 on bm1686 SoC.
#
# Expects build_testTpudnnActive_soc.sh to have been run first.
set -euo pipefail

SCRIPT_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)   # tpu-runtime/demo/scripts
RT_ROOT=$(cd "$SCRIPT_DIR/../.." && pwd)                    # tpu-runtime checkout
LIBSOPHON=${LIBSOPHON_TOP:-$(cd "$RT_ROOT/.." && pwd)}     # libsophon checkout that hosts tpu-runtime
WORK=${WORK:-$(cd "$LIBSOPHON/.." && pwd)}                 # parent holding libsophon + TPU1686
TPU=${TPU1686_TOP:-$WORK/TPU1686}
BOARD=${BOARD:-linaro@192.168.150.1}
REMOTE_DIR=${REMOTE_DIR:-/home/linaro/yingshi}
TIMEOUT=${TIMEOUT:-90}

TEST_BUILD=${TEST_BUILD:-$TPU/build_test_tpudnnActive_soc}
CACHE_BUILD=${CACHE_BUILD:-$RT_ROOT/demo/build_cache_tpudnnActive_soc}

TEST_BIN=$TEST_BUILD/tpuDNN/tests/testTpudnnActive
LIBBMLIB=$RT_ROOT/build_thirdparty/lib/libbmlib.so
CACHE_SO=$CACHE_BUILD/libcache_backend.so

for p in "$TEST_BIN" "$LIBBMLIB" "$CACHE_SO"; do
    if [ ! -f "$p" ]; then
        echo "missing $p; run build_testTpudnnActive_soc.sh first" >&2
        exit 1
    fi
done

ssh -o BatchMode=yes "$BOARD" "mkdir -p '$REMOTE_DIR'"
scp -O -q "$TEST_BIN" "$BOARD:$REMOTE_DIR/testTpudnnActive"
scp -O -q "$LIBBMLIB" "$BOARD:$REMOTE_DIR/libbmlib.so"
scp -O -q "$CACHE_SO" "$BOARD:$REMOTE_DIR/libcache_backend.so"

set +e
ssh -o BatchMode=yes "$BOARD" "cd '$REMOTE_DIR' && \
    ln -sfn libbmlib.so libbmlib.so.0 && \
    env -u TPU_KERNEL_MODULE_PATH -u TPU_GRAPH_HOST_REPLAY -u TPUKERNEL_FIRMWARE_PATH \
        LD_LIBRARY_PATH='$REMOTE_DIR' \
        TPU_CACHE_BACKEND='$REMOTE_DIR/libcache_backend.so' \
        timeout '$TIMEOUT' ./testTpudnnActive -c 1"
rc=$?
set -e

echo "testTpudnnActive -c 1 exit=$rc"
if [ "$rc" -eq 124 ]; then
    echo "timeout: firmware likely hung; reboot the board before the next run" >&2
    echo "  ssh $BOARD 'echo linaro | sudo -S -k reboot'" >&2
fi
exit "$rc"
