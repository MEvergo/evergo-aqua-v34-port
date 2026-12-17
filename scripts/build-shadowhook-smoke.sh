#!/bin/bash
set -euo pipefail

if [[ ${GITHUB_ACTIONS:-} != true ]]; then
    echo "error: full smoke-kernel builds run in GitHub Actions only" >&2
    exit 2
fi

ROOT=$(cd -- "$(dirname -- "$0")/.." && pwd)
OUT=${SHADOWHOOK_OUT_DIR:-$HOME/.cache/evergo-kernel/shadowhook-out}
QEMU_ROOT=${SHADOWHOOK_QEMU_ROOT:-$HOME/.cache/evergo-kernel/shadowhook-qemu}
TC="$HOME/toolchains/ZyC-clang-22.0.0"
USER_CC="$HOME/toolchains/aarch64-linux-gnu/usr/bin/aarch64-linux-gnu-gcc"
export PATH="$TC/bin:$PATH"
export CCACHE_DIR=${CCACHE_DIR:-$HOME/.cache/evergo-kernel/ccache}
if [[ ! -x "$QEMU_ROOT/usr/bin/qemu-system-aarch64" || ! -x "$USER_CC" ]]; then
    echo "error: provision the private QEMU runtime and target libc compiler first" >&2
    exit 2
fi
mkdir -p "$OUT"

make -C "$ROOT/tools/testing/selftests/shadowhook" \
    CC="$USER_CC" OUTPUT="$OUT/" all
"$USER_CC" -static -Os -Wall -Wextra -Werror \
    "$ROOT/scripts/shadowhook-qemu-init.c" -o "$OUT/shadowhook-init"

KMAKE=(make -C "$ROOT" O="$OUT" ARCH=arm64
    CC="ccache $TC/bin/clang" HOSTCC="ccache $TC/bin/clang"
    LD="$TC/bin/ld.lld" LLVM=1 LLVM_IAS=1
    CROSS_COMPILE=aarch64-linux-gnu- CROSS_COMPILE_ARM32=arm-linux-gnueabi-
    KCFLAGS=-Wno-error=default-const-init-var-unsafe)
"${KMAKE[@]}" KCONFIG_ALLCONFIG="$ROOT/scripts/shadowhook-qemu.config" allnoconfig
"${KMAKE[@]}" -j"$("$ROOT/scripts/build-jobs.sh")" Image

cat > "$OUT/shadowhook-cpio.list" <<EOF
dir /dev 0755 0 0
nod /dev/console 0600 0 0 c 5 1
dir /proc 0555 0 0
dir /sys 0555 0 0
dir /tmp 01777 0 0
file /init $OUT/shadowhook-init 0755 0 0
file /shadowhook-test $OUT/shadowhook-test 0755 0 0
EOF
"$OUT/usr/gen_init_cpio" "$OUT/shadowhook-cpio.list" > "$OUT/shadowhook.cpio"
python3 "$ROOT/scripts/test-shadowhook-qemu.py" \
    --kernel "$OUT/arch/arm64/boot/Image" --initrd "$OUT/shadowhook.cpio" \
    --output "$OUT/runtime/$GITHUB_RUN_ID-$GITHUB_RUN_ATTEMPT" --qemu-root "$QEMU_ROOT"
