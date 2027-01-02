/*
 * Regression test for ARM64 call_user_mode_callback / user_mode_callback_return
 * FPCR and FPSR preservation.
 *
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */

#include <float.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef uint32_t ULONG;
typedef uint64_t ULONG64;
typedef uint32_t NTSTATUS;
typedef void TEB;

#define __ASM_NAME(name) name
#define __ASM_CFI(str) str
#define __ASM_GLOBAL_FUNC(name, code) \
    __asm__(".text\n\t.align 4\n\t.globl " #name "\n\t" \
            ".type " #name ", @function\n" \
            #name ":\n\t.cfi_startproc\n\t" code \
            "\n\t.cfi_endproc\n\t.size " #name ", .-" #name "\n");

extern NTSTATUS call_user_mode_callback(ULONG64 user_sp, void **ret_ptr,
                                        ULONG *ret_len, void *func, TEB *teb);
extern void user_mode_callback_return(void *ret_ptr, ULONG ret_len,
                                      NTSTATUS status, TEB *teb)
    __attribute__((noreturn));

void trace_usercall(void) {}
void trace_userret(void) {}

#include "callback_asm.inc"

static inline uint64_t read_fpcr(void)
{
    uint64_t v;
    __asm__ volatile("mrs %0, fpcr" : "=r"(v));
    return v;
}

static inline void write_fpcr(uint64_t v)
{
    __asm__ volatile("msr fpcr, %0" :: "r"(v));
}

static inline uint64_t read_fpsr(void)
{
    uint64_t v;
    __asm__ volatile("mrs %0, fpsr" : "=r"(v));
    return v;
}

static inline void write_fpsr(uint64_t v)
{
    __asm__ volatile("msr fpsr, %0" :: "r"(v));
}

static uint8_t fake_teb[0x1000] __attribute__((aligned(16)));
static uint8_t fake_prev_frame[0x400] __attribute__((aligned(16)));
static uint8_t user_stack[65536] __attribute__((aligned(16)));
static char ret_payload[64];

static const uint64_t SENTINEL_EXLIST = 0x1122334455667788ULL;
static const uint64_t DIRTY_EXLIST = 0xdeadbeefcafebabeULL;
static const NTSTATUS EXPECTED_STATUS = 0x00000103u;
static const ULONG EXPECTED_RETLEN = 42u;

static void callback_entry(void)
{
    uint64_t teb_reg = 0;
    __asm__ volatile("mov %0, x18" : "=r"(teb_reg));
    if (teb_reg != (uintptr_t)fake_teb) {
        fprintf(stderr, "FAIL: callback saw x18=%#lx expected %#lx\n",
                (unsigned long)teb_reg, (unsigned long)(uintptr_t)fake_teb);
        _Exit(1);
    }

    /* Clobber ExceptionList, FPCR, and FPSR inside the callback. */
    *(uint64_t *)(fake_teb + 0x0) = DIRTY_EXLIST;
    write_fpcr((1ULL << 24) | (2ULL << 22)); /* FZ | RMode=RM */
    write_fpsr(0x1fULL);

    user_mode_callback_return(ret_payload, EXPECTED_RETLEN, EXPECTED_STATUS, fake_teb);
}

static int run_case(const char *name, uint64_t want_fpcr, uint64_t want_fpsr,
                    int check_subnormal)
{
    void *ret_ptr = NULL;
    ULONG ret_len = 0;
    uint64_t prev_frame_addr = (uintptr_t)fake_prev_frame;
    int fails = 0;

    memset(fake_teb, 0, sizeof(fake_teb));
    *(uint64_t *)(fake_teb + 0x0) = SENTINEL_EXLIST;
    *(uint64_t *)(fake_teb + 0x378) = prev_frame_addr;
    *(uint32_t *)(fake_teb + 0x380) = 0; /* syscall_trace = 0 */

    write_fpcr(want_fpcr);
    write_fpsr(want_fpsr);
    /* Re-read what hardware/emulator actually latched for these bits. */
    uint64_t before_fpcr = read_fpcr();
    uint64_t before_fpsr = read_fpsr();

    ULONG64 user_sp = (uintptr_t)(user_stack + sizeof(user_stack) - 64);
    NTSTATUS st = call_user_mode_callback(user_sp, &ret_ptr, &ret_len,
                                          (void *)callback_entry, fake_teb);

    uint64_t after_fpcr = read_fpcr();
    uint64_t after_fpsr = read_fpsr();

    /* Reset FPCR/FPSR before calling stdio. */
    write_fpcr(0);
    write_fpsr(0);

    if (after_fpcr != before_fpcr) {
        fprintf(stderr, "FAIL [%s]: FPCR corrupted: before=%#lx after=%#lx (before FPSR=%#lx)\n",
                name, (unsigned long)before_fpcr, (unsigned long)after_fpcr,
                (unsigned long)before_fpsr);
        fails++;
    }
    if (after_fpsr != before_fpsr) {
        fprintf(stderr, "FAIL [%s]: FPSR corrupted: before=%#lx after=%#lx\n",
                name, (unsigned long)before_fpsr, (unsigned long)after_fpsr);
        fails++;
    }
    if (check_subnormal) {
        write_fpcr(after_fpcr);
        volatile float eps = FLT_TRUE_MIN;
        volatile float zero = 0.0f;
        /* Subtracting zero forces an FP instruction that respects FPCR.FIZ. */
        volatile float diff = eps - zero;
        int ok = (diff > 0.0f);
        write_fpcr(0);
        if (!ok) {
            fprintf(stderr, "FAIL [%s]: subnormal FLT_TRUE_MIN flushed to zero (FPCR=%#lx)\n",
                    name, (unsigned long)after_fpcr);
            fails++;
        }
    }
    if (st != EXPECTED_STATUS || ret_ptr != ret_payload || ret_len != EXPECTED_RETLEN) {
        fprintf(stderr, "FAIL [%s]: callback return mismatch st=%#x ptr=%p len=%u\n",
                name, st, ret_ptr, ret_len);
        fails++;
    }
    if (*(uint64_t *)(fake_teb + 0x0) != SENTINEL_EXLIST) {
        fprintf(stderr, "FAIL [%s]: ExceptionList not restored: %#lx\n",
                name, (unsigned long)*(uint64_t *)(fake_teb + 0x0));
        fails++;
    }
    if (*(uint64_t *)(fake_teb + 0x378) != prev_frame_addr) {
        fprintf(stderr, "FAIL [%s]: syscall_frame not restored\n", name);
        fails++;
    }

    if (fails == 0) {
        printf("PASS [%s]: FPCR=%#lx FPSR=%#lx\n",
               name, (unsigned long)after_fpcr, (unsigned long)after_fpsr);
    }
    return fails;
}

int main(void)
{
    int fails = 0;

    /* Case 1: Default FPCR (0) with FPSR.IOC (bit 0) set.
     * With the bug (bfi x1, x2, #0, #32), FPSR.IOC overwrites FPCR bit 0
     * (FPCR.FIZ on FEAT_AFP CPUs such as Apple Silicon), flushing subnormal
     * inputs like Unity's Mathf.Epsilon (FLT_TRUE_MIN) to zero. */
    fails += run_case("ioc_does_not_enable_fiz", 0ULL, 0x1ULL, 1);

    /* Case 2: Non-default FPCR (FZ | DN | RMode=RP) with all IEEE FPSR flags. */
    fails += run_case("nonzero_fpcr_and_fpsr",
                      (1ULL << 24) | (1ULL << 25) | (1ULL << 22),
                      0x1fULL, 0);

    /* Case 3: Non-default rounding mode (RMode=RZ) with zero FPSR. */
    fails += run_case("rmode_rz_with_zero_fpsr", (3ULL << 22), 0ULL, 0);

    /* Case 4: Zero FPCR with DZC | OFC | UFC | IXC set in FPSR. */
    fails += run_case("zero_fpcr_with_fpsr_flags", 0ULL, 0x1eULL, 1);

    if (fails != 0) {
        fprintf(stderr, "TOTAL FAILURES: %d\n", fails);
        return 1;
    }
    printf("ALL PASS\n");
    return 0;
}
