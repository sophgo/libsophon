#!/usr/bin/env bash
###############################################################################
# Unified front-end for the mixed-inference demo build/run.
#
#   usage:
#     ./build_demo_mixed.sh soc    bm1688 [action]
#     ./build_demo_mixed.sh cmodel bm1688 [action]
#     ./build_demo_mixed.sh soc    mars3  [action]
#     ./build_demo_mixed.sh cmodel mars3  [action]
#
# The script chooses a stable SDK directory under tpu-runtime/demo/SDKs.
# If the SDK required by MODE/CHIP is missing, it calls:
#
#     scripts/build_kernel_sdk.sh MODE CHIP
#
# then dispatches to the chip-specific build implementation:
#
#     scripts/build_demo_mixed_<chip>.sh MODE ACTION
#
# Environment overrides:
#   TPU_KERNEL_SDK  use an explicit SDK root instead of the stable SDK name
#   TPU1686_TOP     path to TPU1686 (default: sibling of this libsophon tree)
#   DEMO_SOURCE_FILE override the selected demo source file
###############################################################################
set -euo pipefail

MODE="${1:-}"
CHIP="${2:-}"
ACTION="${3:-all}"

SCRIPT_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
DEMO_ROOT=$(cd "$SCRIPT_DIR/.." && pwd)
RT_ROOT=$(cd "$DEMO_ROOT/.." && pwd)
LIBSOPHON_TREE=$(cd "$RT_ROOT/.." && pwd)
WORK_ROOT=$(cd "$LIBSOPHON_TREE/.." && pwd)

usage() {
    cat <<EOF
usage: $0 {cmodel|soc} {bm1688|mars3} [build|deploy|all]

Examples:
  $0 soc    bm1688
  $0 cmodel bm1688
  $0 soc    mars3
  $0 cmodel mars3

The third argument is chip-specific:
  bm1688: build | deploy | all
  mars3:  all (deploy instructions are printed)
EOF
}

if [ -z "$MODE" ] || [ -z "$CHIP" ]; then
    usage
    exit 2
fi

case "$CHIP" in
    bm1688)
        SDK_NAME=tpu-kernel-tpulv6_v3.1.7
        DEFAULT_SOURCE=demo_mixed_inference_bm1688.cpp
        ;;
    mars3)
        SDK_NAME=tpu-kernel-tpulv8_v3.1.7
        DEFAULT_SOURCE=demo_mixed_inference_mars3.cpp
        ;;
    *)
        echo "unknown chip: $CHIP (expect bm1688|mars3)" >&2
        exit 2
        ;;
esac

SDK=${TPU_KERNEL_SDK:-$DEMO_ROOT/SDKs/$SDK_NAME}
export TPU_KERNEL_SDK="$SDK"
export DEMO_SOURCE_FILE=${DEMO_SOURCE_FILE:-$DEFAULT_SOURCE}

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
        echo "[demo] unsupported CHIP:MODE combination: $CHIP:$MODE" >&2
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
    echo "[demo] libsophon repo: $LIBSOPHON_REPO"
    echo "[demo] no branch info (detached or not a git checkout), expected one of '$EXPECTED_BRANCHES_DISPLAY' -- continuing"
    branch_ok=1
else
    for expected in $EXPECTED_BRANCHES; do
        if [ "$CURRENT_BRANCH" = "$expected" ]; then
            branch_ok=1
            break
        fi
    done
    if [ "$branch_ok" = 1 ]; then
        echo "[demo] libsophon repo: $LIBSOPHON_REPO (branch '$CURRENT_BRANCH', matches '$EXPECTED_BRANCHES_DISPLAY')"
    fi
fi
if [ "$branch_ok" != 1 ]; then
    echo "[demo] ERROR: libsophon repo '$LIBSOPHON_REPO' is on branch '$CURRENT_BRANCH'" >&2
    echo "[demo]        $CHIP:$MODE requires libsophon branch one of '$EXPECTED_BRANCHES_DISPLAY'." >&2
    echo "[demo]        check out one of those branches (or point ../libsophon at a matching worktree)." >&2
    exit 1
fi
export LIBSOPHON_TOP="$LIBSOPHON_REPO"

# Guard against building the wrong chip in the wrong libsophon checkout.
# Each CHIP requires its matching libsophon branch and default model assets.
case "$CHIP" in
    bm1688)
        REQUIRED_MODEL="$DEMO_ROOT/models/yolov5s_b40_bm1688_int8_sym_1c.bmodel"
        EXPECTED_HINT="libsophon/tpu-runtime (branch a2_dev or bm1688_ezviz_division5)"
        ;;
    mars3)
        REQUIRED_MODEL="$DEMO_ROOT/models/yolov5s_bf16.bmodel"
        EXPECTED_HINT="libsophon/tpu-runtime (branch mars3_dev)"
        ;;
esac

if [ ! -f "$DEMO_ROOT/src/$DEMO_SOURCE_FILE" ]; then
    echo "[demo] missing source: $DEMO_ROOT/src/$DEMO_SOURCE_FILE" >&2
    echo "[demo] please build '$CHIP' under $EXPECTED_HINT" >&2
    exit 1
fi
if [ ! -f "$REQUIRED_MODEL" ]; then
    echo "[demo] missing default model for CHIP=$CHIP: $REQUIRED_MODEL" >&2
    echo "[demo] please build '$CHIP' under $EXPECTED_HINT" >&2
    exit 1
fi

have() { [ -e "$SDK/$1" ]; }

need_files() {
    local missing=0 f
    for f in "$@"; do
        if ! have "$f"; then
            echo "[sdk] missing $f" >&2
            missing=1
        fi
    done
    return $missing
}

case "$MODE" in
    soc|cmodel) ;;
    *) usage; exit 2 ;;
esac

sdk_complete() {
    case "$CHIP:$MODE" in
        bm1688:soc)
            need_files \
                samples/CMakeLists.txt samples/cache_backend/CMakeLists.txt \
                include/tpu_defs.h include/device/tpu_kernel.h \
                lib/libtpulv6.a lib/libtpulv6_cache.a \
                tpu_kernel_module/libtpulv6_kernel_module.so \
                tpudnn/include/tpuDNNInterface.h \
                tpudnn/lib_soc/libtpudnn.so
            ;;
        bm1688:cmodel)
            need_files \
                samples/CMakeLists.txt \
                include/tpu_defs.h include/device/tpu_kernel.h \
                lib/libcmodel_firmware.so \
                tpudnn/include/tpuDNNInterface.h \
                tpudnn/lib/libtpudnn.so
            ;;
        mars3:soc)
            need_files \
                samples/CMakeLists.txt samples/soc.cmake \
                include/tpu_defs.h include/device/tpu_kernel.h \
                lib/libtpulv8_glibc_arm64.a lib/libtpulv8_glibc_arm64_cache.a \
                tpu_kernel_module/libtpulv8_glibc_arm64_kernel_module.so \
                tpudnn/include/tpuDNNInterface.h \
                tpudnn/lib/libtpudnn_glibc_arm64.a
            ;;
        mars3:cmodel)
            need_files \
                samples/CMakeLists.txt \
                include/tpu_defs.h include/device/tpu_kernel.h \
                lib/libcmodel_firmware.so \
                tpudnn/include/tpuDNNInterface.h \
                tpudnn/lib/libtpudnn.so
            ;;
    esac
}

if ! sdk_complete >/dev/null 2>&1; then
    echo "[sdk] preparing SDK: $SDK ($MODE/$CHIP)"
    "$SCRIPT_DIR/build_kernel_sdk.sh" "$MODE" "$CHIP"
    sdk_complete
fi

if [ ! -x "$SCRIPT_DIR/build_demo_mixed_${CHIP}.sh" ]; then
    echo "missing chip implementation script: $SCRIPT_DIR/build_demo_mixed_${CHIP}.sh" >&2
    exit 1
fi

exec "$SCRIPT_DIR/build_demo_mixed_${CHIP}.sh" "$MODE" "$ACTION"
