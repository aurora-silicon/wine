#!/bin/bash
# SPDX-License-Identifier: MIT
# Extract and test kernel_stack_guard_size, virtual_alloc_thread_stack guard
# setup, ARM64EC ChpeV2CpuAreaInfo alloc/free, and kernel_stack_size sizing
# directly from dlls/ntdll/unix/.
set -euo pipefail

here=$(dirname -- "$(readlink -f -- "$0")")
tree=${1:?usage: test-syscall-stack-guard.sh WINE_TREE}
shift

priv_h="$tree/dlls/ntdll/unix/unix_private.h"
virt_c="$tree/dlls/ntdll/unix/virtual.c"
thread_c="$tree/dlls/ntdll/unix/thread.c"
loader_c="$tree/dlls/ntdll/unix/loader.c"

tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

# Extract get_min_kernel_stack() and is_inside_syscall_stack_guard() from unix_private.h
awk '
    /^static inline SIZE_T get_min_kernel_stack\(void\)/ { copy = 1 }
    copy { print }
    copy && /^}$/ { copy = 0 }
    /^static inline BOOL is_inside_syscall_stack_guard\(/ { copy2 = 1 }
    copy2 { print }
    copy2 && /^}$/ { copy2 = 0 }
' "$priv_h" > "$tmp/unix_private_extract.inc"
test -s "$tmp/unix_private_extract.inc"

# Extract kernel_stack_guard_size initialization line from virtual_init() in virtual.c
awk '
    /^void virtual_init\(void\)/ { in_fn = 1 }
    in_fn && /kernel_stack_guard_size = / { print; exit }
' "$virt_c" > "$tmp/virtual_init_guard.inc"
test -s "$tmp/virtual_init_guard.inc"

# Extract get_unix_prot() and virtual_alloc_thread_stack() from virtual.c
awk '
    /^static int get_unix_prot\( BYTE vprot \)/ { copy = 1 }
    copy { print }
    copy && /^}$/ { exit }
' "$virt_c" > "$tmp/get_unix_prot.inc"
test -s "$tmp/get_unix_prot.inc"

awk '
    /^NTSTATUS virtual_alloc_thread_stack\(/ { copy = 1 }
    copy { print }
    copy && /^}$/ { exit }
' "$virt_c" > "$tmp/virtual_alloc_thread_stack.inc"
test -s "$tmp/virtual_alloc_thread_stack.inc"

# Extract the ARM64EC ChpeV2CpuAreaInfo setup block from init_thread_stack() in thread.c
awk '
    /if \(is_arm64ec\(\)\)/ { copy = 1 }
    copy { print }
    copy && /^    \}$/ { exit }
' "$thread_c" > "$tmp/thread_arm64ec_setup.inc"
test -s "$tmp/thread_arm64ec_setup.inc"

# Extract the ARM64EC ChpeV2CpuAreaInfo free block from virtual_free_teb() in virtual.c
awk '
    /^void virtual_free_teb\(/ { in_fn = 1 }
    in_fn && /if \(teb->ChpeV2CpuAreaInfo\)/ { copy = 1 }
    copy { print }
    copy && /^    \}$/ { exit }
' "$virt_c" > "$tmp/virtual_free_chpev2.inc"
test -s "$tmp/virtual_free_chpev2.inc"

# Extract DEFAULT_KERNEL_STACK_SIZE / MAX_KERNEL_STACK_SIZE / sanitize_kernel_stack_size from loader.c
awk '
    /^#ifdef _WIN64$/ { buf = $0 "\n"; in_blk = 1; next }
    in_blk {
        buf = buf $0 "\n"
        if (/^SIZE_T kernel_stack_size = DEFAULT_KERNEL_STACK_SIZE;$/) {
            printf "%s", buf
            in_blk = 0
            copy_fn = 1
            next
        }
        if (/^#endif$/ && buf !~ /DEFAULT_KERNEL_STACK_SIZE/) {
            in_blk = 0
            buf = ""
        }
        next
    }
    copy_fn {
        print
        if (/^}$/) exit
    }
' "$loader_c" > "$tmp/loader_stack_size.inc"
test -s "$tmp/loader_stack_size.inc"

# Extract the WINE_KERNEL_STACK_SIZE parsing block from hacks_init() in loader.c
awk '
    /if \(\(env_str = getenv\( "WINE_KERNEL_STACK_SIZE" \)\)\)/ { copy = 1 }
    copy { print }
    copy && /HACK: setting kernel_stack_size/ { exit }
' "$loader_c" > "$tmp/loader_env_parse.inc"
test -s "$tmp/loader_env_parse.inc"

# Build & run 64-bit (_WIN64) test
"${CC:-cc}" -std=gnu11 -O2 -Wall -Wextra -Werror -pthread -D_WIN64 \
    -I"$tmp" "$here/syscall-stack-guard-test.c" -o "$tmp/test_win64"
"$tmp/test_win64" "$@"

# Build & run !_WIN64 macro-path test (verifies 32-bit default/max sizing logic)
"${CC:-cc}" -std=gnu11 -O2 -Wall -Wextra -Werror -pthread -U_WIN64 \
    -I"$tmp" "$here/syscall-stack-guard-test.c" -o "$tmp/test_nowin64"
"$tmp/test_nowin64" "$@"
