#!/bin/bash
# SPDX-License-Identifier: LGPL-2.1-or-later
# Verify that ARM64 call_user_mode_callback / user_mode_callback_return
# preserve both FPCR and FPSR without clobbering FPCR with FPSR.
set -euo pipefail

here=$(dirname -- "$(readlink -f -- "$0")")
tree=${1:?usage: test-arm64-callback-fpcr.sh WINE_TREE}
src=$tree/dlls/ntdll/unix/signal_arm64.c

if [[ ! -f "$src" ]]; then
    echo "missing $src" >&2
    exit 2
fi

tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

awk '/^__ASM_GLOBAL_FUNC\( call_user_mode_callback,/ { copy = 1 }
     /^__ASM_GLOBAL_FUNC\( user_mode_callback_return,/ { copy = 1 }
     copy { print }
     copy && /" \)[[:space:]]*$/ { copy = 0 }' "$src" > "$tmp/callback_asm.inc"

if ! grep -q 'call_user_mode_callback' "$tmp/callback_asm.inc" ||
   ! grep -q 'user_mode_callback_return' "$tmp/callback_asm.inc"; then
    echo "failed to extract callback assembly from $src" >&2
    exit 2
fi

if [[ $(uname -m) == aarch64 ]]; then
    cc=${CC:-cc}
    runner=()
    link_flags=()
else
    cc=${AARCH64_CC:-aarch64-linux-gnu-gcc}
    runner=(${QEMU_AARCH64:-qemu-aarch64} -cpu max)
    link_flags=(-static)
fi

"$cc" -std=c11 -O2 -Wall -Wextra -Werror -ffixed-x18 "${link_flags[@]}" \
    -I"$tmp" "$here/arm64-callback-fpcr-test.c" -o "$tmp/test"

"${runner[@]}" "$tmp/test"
