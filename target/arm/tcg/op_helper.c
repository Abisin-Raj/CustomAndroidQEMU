/*
 *  ARM helper routines
 *
 *  Copyright (c) 2005-2007 CodeSourcery, LLC
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, see <http://www.gnu.org/licenses/>.
 */
#include "qemu/osdep.h"
#include "qemu/guest-random.h"
#include "qemu/main-loop.h"
#include "cpu.h"
#include "exec/helper-proto.h"
#include "internals.h"
#include "cpu-features.h"
#include "exec/exec-all.h"
#include "exec/cpu_ldst.h"
#include "cpregs.h"
#include <zlib.h>
#ifdef CONFIG_LZ4
#include <lz4.h>
#endif
#ifdef CONFIG_VNC_JPEG
#include <jpeglib.h>
#include <setjmp.h>
#endif

#define SIGNBIT (uint32_t)0x80000000
#define SIGNBIT64 ((uint64_t)1 << 63)

int exception_target_el(CPUARMState *env)
{
    int target_el = MAX(1, arm_current_el(env));

    /*
     * No such thing as secure EL1 if EL3 is aarch32,
     * so update the target EL to EL3 in this case.
     */
    if (arm_is_secure(env) && !arm_el_is_aa64(env, 3) && target_el == 1) {
        target_el = 3;
    }

    return target_el;
}

void raise_exception(CPUARMState *env, uint32_t excp,
                     uint32_t syndrome, uint32_t target_el)
{
    CPUState *cs = env_cpu(env);

    if (target_el == 1 && (arm_hcr_el2_eff(env) & HCR_TGE)) {
        /*
         * Redirect NS EL1 exceptions to NS EL2. These are reported with
         * their original syndrome register value, with the exception of
         * SIMD/FP access traps, which are reported as uncategorized
         * (see DDI0478C.a D1.10.4)
         */
        target_el = 2;
        if (syn_get_ec(syndrome) == EC_ADVSIMDFPACCESSTRAP) {
            syndrome = syn_uncategorized();
        }
    }

    assert(!excp_is_internal(excp));
    cs->exception_index = excp;
    env->exception.syndrome = syndrome;
    env->exception.target_el = target_el;
    cpu_loop_exit(cs);
}

void raise_exception_ra(CPUARMState *env, uint32_t excp, uint32_t syndrome,
                        uint32_t target_el, uintptr_t ra)
{
    CPUState *cs = env_cpu(env);

    /*
     * restore_state_to_opc() will set env->exception.syndrome, so
     * we must restore CPU state here before setting the syndrome
     * the caller passed us, and cannot use cpu_loop_exit_restore().
     */
    cpu_restore_state(cs, ra);
    raise_exception(env, excp, syndrome, target_el);
}

uint64_t HELPER(neon_tbl)(CPUARMState *env, uint32_t desc,
                          uint64_t ireg, uint64_t def)
{
    uint64_t tmp, val = 0;
    uint32_t maxindex = ((desc & 3) + 1) * 8;
    uint32_t base_reg = desc >> 2;
    uint32_t shift, index, reg;

    for (shift = 0; shift < 64; shift += 8) {
        index = (ireg >> shift) & 0xff;
        if (index < maxindex) {
            reg = base_reg + (index >> 3);
            tmp = *aa32_vfp_dreg(env, reg);
            tmp = ((tmp >> ((index & 7) << 3)) & 0xff) << shift;
        } else {
            tmp = def & (0xffull << shift);
        }
        val |= tmp;
    }
    return val;
}

void HELPER(v8m_stackcheck)(CPUARMState *env, uint32_t newvalue)
{
    /*
     * Perform the v8M stack limit check for SP updates from translated code,
     * raising an exception if the limit is breached.
     */
    if (newvalue < v7m_sp_limit(env)) {
        /*
         * Stack limit exceptions are a rare case, so rather than syncing
         * PC/condbits before the call, we use raise_exception_ra() so
         * that cpu_restore_state() will sort them out.
         */
        raise_exception_ra(env, EXCP_STKOF, 0, 1, GETPC());
    }
}

/* Sign/zero extend */
uint32_t HELPER(sxtb16)(uint32_t x)
{
    uint32_t res;
    res = (uint16_t)(int8_t)x;
    res |= (uint32_t)(int8_t)(x >> 16) << 16;
    return res;
}

static void handle_possible_div0_trap(CPUARMState *env, uintptr_t ra)
{
    /*
     * Take a division-by-zero exception if necessary; otherwise return
     * to get the usual non-trapping division behaviour (result of 0)
     */
    if (arm_feature(env, ARM_FEATURE_M)
        && (env->v7m.ccr[env->v7m.secure] & R_V7M_CCR_DIV_0_TRP_MASK)) {
        raise_exception_ra(env, EXCP_DIVBYZERO, 0, 1, ra);
    }
}

uint32_t HELPER(uxtb16)(uint32_t x)
{
    uint32_t res;
    res = (uint16_t)(uint8_t)x;
    res |= (uint32_t)(uint8_t)(x >> 16) << 16;
    return res;
}

int32_t HELPER(sdiv)(CPUARMState *env, int32_t num, int32_t den)
{
    if (den == 0) {
        handle_possible_div0_trap(env, GETPC());
        return 0;
    }
    if (num == INT_MIN && den == -1) {
        return INT_MIN;
    }
    return num / den;
}

uint32_t HELPER(udiv)(CPUARMState *env, uint32_t num, uint32_t den)
{
    if (den == 0) {
        handle_possible_div0_trap(env, GETPC());
        return 0;
    }
    return num / den;
}

uint32_t HELPER(rbit)(uint32_t x)
{
    return revbit32(x);
}

uint32_t HELPER(add_setq)(CPUARMState *env, uint32_t a, uint32_t b)
{
    uint32_t res = a + b;
    if (((res ^ a) & SIGNBIT) && !((a ^ b) & SIGNBIT))
        env->QF = 1;
    return res;
}

uint32_t HELPER(add_saturate)(CPUARMState *env, uint32_t a, uint32_t b)
{
    uint32_t res = a + b;
    if (((res ^ a) & SIGNBIT) && !((a ^ b) & SIGNBIT)) {
        env->QF = 1;
        res = ~(((int32_t)a >> 31) ^ SIGNBIT);
    }
    return res;
}

uint32_t HELPER(sub_saturate)(CPUARMState *env, uint32_t a, uint32_t b)
{
    uint32_t res = a - b;
    if (((res ^ a) & SIGNBIT) && ((a ^ b) & SIGNBIT)) {
        env->QF = 1;
        res = ~(((int32_t)a >> 31) ^ SIGNBIT);
    }
    return res;
}

uint32_t HELPER(add_usaturate)(CPUARMState *env, uint32_t a, uint32_t b)
{
    uint32_t res = a + b;
    if (res < a) {
        env->QF = 1;
        res = ~0;
    }
    return res;
}

uint32_t HELPER(sub_usaturate)(CPUARMState *env, uint32_t a, uint32_t b)
{
    uint32_t res = a - b;
    if (res > a) {
        env->QF = 1;
        res = 0;
    }
    return res;
}

/* Signed saturation.  */
static inline uint32_t do_ssat(CPUARMState *env, int32_t val, int shift)
{
    int32_t top;
    uint32_t mask;

    top = val >> shift;
    mask = (1u << shift) - 1;
    if (top > 0) {
        env->QF = 1;
        return mask;
    } else if (top < -1) {
        env->QF = 1;
        return ~mask;
    }
    return val;
}

/* Unsigned saturation.  */
static inline uint32_t do_usat(CPUARMState *env, int32_t val, int shift)
{
    uint32_t max;

    max = (1u << shift) - 1;
    if (val < 0) {
        env->QF = 1;
        return 0;
    } else if (val > max) {
        env->QF = 1;
        return max;
    }
    return val;
}

/* Signed saturate.  */
uint32_t HELPER(ssat)(CPUARMState *env, uint32_t x, uint32_t shift)
{
    return do_ssat(env, x, shift);
}

/* Dual halfword signed saturate.  */
uint32_t HELPER(ssat16)(CPUARMState *env, uint32_t x, uint32_t shift)
{
    uint32_t res;

    res = (uint16_t)do_ssat(env, (int16_t)x, shift);
    res |= do_ssat(env, ((int32_t)x) >> 16, shift) << 16;
    return res;
}

/* Unsigned saturate.  */
uint32_t HELPER(usat)(CPUARMState *env, uint32_t x, uint32_t shift)
{
    return do_usat(env, x, shift);
}

/* Dual halfword unsigned saturate.  */
uint32_t HELPER(usat16)(CPUARMState *env, uint32_t x, uint32_t shift)
{
    uint32_t res;

    res = (uint16_t)do_usat(env, (int16_t)x, shift);
    res |= do_usat(env, ((int32_t)x) >> 16, shift) << 16;
    return res;
}

void HELPER(setend)(CPUARMState *env)
{
    env->uncached_cpsr ^= CPSR_E;
    arm_rebuild_hflags(env);
}

void HELPER(check_bxj_trap)(CPUARMState *env, uint32_t rm)
{
    /*
     * Only called if in NS EL0 or EL1 for a BXJ for a v7A CPU;
     * check if HSTR.TJDBX means we need to trap to EL2.
     */
    if (env->cp15.hstr_el2 & HSTR_TJDBX) {
        /*
         * We know the condition code check passed, so take the IMPDEF
         * choice to always report CV=1 COND 0xe
         */
        uint32_t syn = syn_bxjtrap(1, 0xe, rm);
        raise_exception_ra(env, EXCP_HYP_TRAP, syn, 2, GETPC());
    }
}

#ifndef CONFIG_USER_ONLY
/* Function checks whether WFx (WFI/WFE) instructions are set up to be trapped.
 * The function returns the target EL (1-3) if the instruction is to be trapped;
 * otherwise it returns 0 indicating it is not trapped.
 */
static inline int check_wfx_trap(CPUARMState *env, bool is_wfe)
{
    int cur_el = arm_current_el(env);
    uint64_t mask;

    if (arm_feature(env, ARM_FEATURE_M)) {
        /* M profile cores can never trap WFI/WFE. */
        return 0;
    }

    /* If we are currently in EL0 then we need to check if SCTLR is set up for
     * WFx instructions being trapped to EL1. These trap bits don't exist in v7.
     */
    if (cur_el < 1 && arm_feature(env, ARM_FEATURE_V8)) {
        int target_el;

        mask = is_wfe ? SCTLR_nTWE : SCTLR_nTWI;
        if (arm_is_secure_below_el3(env) && !arm_el_is_aa64(env, 3)) {
            /* Secure EL0 and Secure PL1 is at EL3 */
            target_el = 3;
        } else {
            target_el = 1;
        }

        if (!(env->cp15.sctlr_el[target_el] & mask)) {
            return target_el;
        }
    }

    /* We are not trapping to EL1; trap to EL2 if HCR_EL2 requires it
     * No need for ARM_FEATURE check as if HCR_EL2 doesn't exist the
     * bits will be zero indicating no trap.
     */
    if (cur_el < 2) {
        mask = is_wfe ? HCR_TWE : HCR_TWI;
        if (arm_hcr_el2_eff(env) & mask) {
            return 2;
        }
    }

    /* We are not trapping to EL1 or EL2; trap to EL3 if SCR_EL3 requires it */
    if (cur_el < 3) {
        mask = (is_wfe) ? SCR_TWE : SCR_TWI;
        if (env->cp15.scr_el3 & mask) {
            return 3;
        }
    }

    return 0;
}
#endif

void HELPER(wfi)(CPUARMState *env, uint32_t insn_len)
{
#ifdef CONFIG_USER_ONLY
    /*
     * WFI in the user-mode emulator is technically permitted but not
     * something any real-world code would do. AArch64 Linux kernels
     * trap it via SCTRL_EL1.nTWI and make it an (expensive) NOP;
     * AArch32 kernels don't trap it so it will delay a bit.
     * For QEMU, make it NOP here, because trying to raise EXCP_HLT
     * would trigger an abort.
     */
    return;
#else
    CPUState *cs = env_cpu(env);
    int target_el = check_wfx_trap(env, false);

    if (cpu_has_work(cs)) {
        /* Don't bother to go into our "low power state" if
         * we would just wake up immediately.
         */
        return;
    }

    if (target_el) {
        if (env->aarch64) {
            env->pc -= insn_len;
        } else {
            env->regs[15] -= insn_len;
        }

        raise_exception(env, EXCP_UDEF, syn_wfx(1, 0xe, 0, insn_len == 2),
                        target_el);
    }

    cs->exception_index = EXCP_HLT;
    cs->halted = 1;
    cpu_loop_exit(cs);
#endif
}

void HELPER(wfit)(CPUARMState *env, uint64_t timeout)
{
#ifdef CONFIG_USER_ONLY
    /*
     * WFI in the user-mode emulator is technically permitted but not
     * something any real-world code would do. AArch64 Linux kernels
     * trap it via SCTRL_EL1.nTWI and make it an (expensive) NOP;
     * AArch32 kernels don't trap it so it will delay a bit.
     * For QEMU, make it NOP here, because trying to raise EXCP_HLT
     * would trigger an abort.
     */
    return;
#else
    ARMCPU *cpu = env_archcpu(env);
    CPUState *cs = env_cpu(env);
    int target_el = check_wfx_trap(env, false);
    /* The WFIT should time out when CNTVCT_EL0 >= the specified value. */
    uint64_t cntval = gt_get_countervalue(env);
    uint64_t offset = gt_virt_cnt_offset(env);
    uint64_t cntvct = cntval - offset;
    uint64_t nexttick;

    if (cpu_has_work(cs) || cntvct >= timeout) {
        /*
         * Don't bother to go into our "low power state" if
         * we would just wake up immediately.
         */
        return;
    }

    if (target_el) {
        env->pc -= 4;
        raise_exception(env, EXCP_UDEF, syn_wfx(1, 0xe, 0, false),
                        target_el);
    }

    if (uadd64_overflow(timeout, offset, &nexttick)) {
        nexttick = UINT64_MAX;
    }
    if (nexttick > INT64_MAX / gt_cntfrq_period_ns(cpu)) {
        /*
         * If the timeout is too long for the signed 64-bit range
         * of a QEMUTimer, let it expire early.
         */
        timer_mod_ns(cpu->wfxt_timer, INT64_MAX);
    } else {
        timer_mod(cpu->wfxt_timer, nexttick);
    }
    cs->exception_index = EXCP_HLT;
    cs->halted = 1;
    cpu_loop_exit(cs);
#endif
}

void HELPER(wfe)(CPUARMState *env)
{
    /* This is a hint instruction that is semantically different
     * from YIELD even though we currently implement it identically.
     * Don't actually halt the CPU, just yield back to top
     * level loop. This is not going into a "low power state"
     * (ie halting until some event occurs), so we never take
     * a configurable trap to a different exception level.
     */
    HELPER(yield)(env);
}

void HELPER(yield)(CPUARMState *env)
{
    CPUState *cs = env_cpu(env);

    /* This is a non-trappable hint instruction that generally indicates
     * that the guest is currently busy-looping. Yield control back to the
     * top level loop so that a more deserving VCPU has a chance to run.
     */
    cs->exception_index = EXCP_YIELD;
    cpu_loop_exit(cs);
}

/* Raise an internal-to-QEMU exception. This is limited to only
 * those EXCP values which are special cases for QEMU to interrupt
 * execution and not to be used for exceptions which are passed to
 * the guest (those must all have syndrome information and thus should
 * use exception_with_syndrome*).
 */
void HELPER(exception_internal)(CPUARMState *env, uint32_t excp)
{
    CPUState *cs = env_cpu(env);

    assert(excp_is_internal(excp));
    cs->exception_index = excp;
    cpu_loop_exit(cs);
}

/* Raise an exception with the specified syndrome register value */
void HELPER(exception_with_syndrome_el)(CPUARMState *env, uint32_t excp,
                                        uint32_t syndrome, uint32_t target_el)
{
    raise_exception(env, excp, syndrome, target_el);
}

/*
 * Raise an exception with the specified syndrome register value
 * to the default target el.
 */
void HELPER(exception_with_syndrome)(CPUARMState *env, uint32_t excp,
                                     uint32_t syndrome)
{
    raise_exception(env, excp, syndrome, exception_target_el(env));
}

uint32_t HELPER(cpsr_read)(CPUARMState *env)
{
    return cpsr_read(env) & ~CPSR_EXEC;
}

void HELPER(cpsr_write)(CPUARMState *env, uint32_t val, uint32_t mask)
{
    cpsr_write(env, val, mask, CPSRWriteByInstr);
    /* TODO: Not all cpsr bits are relevant to hflags.  */
    arm_rebuild_hflags(env);
}

/* Write the CPSR for a 32-bit exception return */
void HELPER(cpsr_write_eret)(CPUARMState *env, uint32_t val)
{
    uint32_t mask;

    bql_lock();
    arm_call_pre_el_change_hook(env_archcpu(env));
    bql_unlock();

    mask = aarch32_cpsr_valid_mask(env->features, &env_archcpu(env)->isar);
    cpsr_write(env, val, mask, CPSRWriteExceptionReturn);

    /* Generated code has already stored the new PC value, but
     * without masking out its low bits, because which bits need
     * masking depends on whether we're returning to Thumb or ARM
     * state. Do the masking now.
     */
    env->regs[15] &= (env->thumb ? ~1 : ~3);
    arm_rebuild_hflags(env);

    bql_lock();
    arm_call_el_change_hook(env_archcpu(env));
    bql_unlock();
}

/* Access to user mode registers from privileged modes.  */
uint32_t HELPER(get_user_reg)(CPUARMState *env, uint32_t regno)
{
    uint32_t val;

    if (regno == 13) {
        val = env->banked_r13[BANK_USRSYS];
    } else if (regno == 14) {
        val = env->banked_r14[BANK_USRSYS];
    } else if (regno >= 8
               && (env->uncached_cpsr & 0x1f) == ARM_CPU_MODE_FIQ) {
        val = env->usr_regs[regno - 8];
    } else {
        val = env->regs[regno];
    }
    return val;
}

void HELPER(set_user_reg)(CPUARMState *env, uint32_t regno, uint32_t val)
{
    if (regno == 13) {
        env->banked_r13[BANK_USRSYS] = val;
    } else if (regno == 14) {
        env->banked_r14[BANK_USRSYS] = val;
    } else if (regno >= 8
               && (env->uncached_cpsr & 0x1f) == ARM_CPU_MODE_FIQ) {
        env->usr_regs[regno - 8] = val;
    } else {
        env->regs[regno] = val;
    }
}

void HELPER(set_r13_banked)(CPUARMState *env, uint32_t mode, uint32_t val)
{
    if ((env->uncached_cpsr & CPSR_M) == mode) {
        env->regs[13] = val;
    } else {
        env->banked_r13[bank_number(mode)] = val;
    }
}

uint32_t HELPER(get_r13_banked)(CPUARMState *env, uint32_t mode)
{
    if ((env->uncached_cpsr & CPSR_M) == ARM_CPU_MODE_SYS) {
        /* SRS instruction is UNPREDICTABLE from System mode; we UNDEF.
         * Other UNPREDICTABLE and UNDEF cases were caught at translate time.
         */
        raise_exception(env, EXCP_UDEF, syn_uncategorized(),
                        exception_target_el(env));
    }

    if ((env->uncached_cpsr & CPSR_M) == mode) {
        return env->regs[13];
    } else {
        return env->banked_r13[bank_number(mode)];
    }
}

static void msr_mrs_banked_exc_checks(CPUARMState *env, uint32_t tgtmode,
                                      uint32_t regno)
{
    /* Raise an exception if the requested access is one of the UNPREDICTABLE
     * cases; otherwise return. This broadly corresponds to the pseudocode
     * BankedRegisterAccessValid() and SPSRAccessValid(),
     * except that we have already handled some cases at translate time.
     */
    int curmode = env->uncached_cpsr & CPSR_M;

    if (tgtmode == ARM_CPU_MODE_HYP) {
        /*
         * Handle Hyp target regs first because some are special cases
         * which don't want the usual "not accessible from tgtmode" check.
         */
        switch (regno) {
        case 16 ... 17: /* ELR_Hyp, SPSR_Hyp */
            if (curmode != ARM_CPU_MODE_HYP && curmode != ARM_CPU_MODE_MON) {
                goto undef;
            }
            break;
        case 13:
            if (curmode != ARM_CPU_MODE_MON) {
                goto undef;
            }
            break;
        default:
            g_assert_not_reached();
        }
        return;
    }

    if (curmode == tgtmode) {
        goto undef;
    }

    if (tgtmode == ARM_CPU_MODE_USR) {
        switch (regno) {
        case 8 ... 12:
            if (curmode != ARM_CPU_MODE_FIQ) {
                goto undef;
            }
            break;
        case 13:
            if (curmode == ARM_CPU_MODE_SYS) {
                goto undef;
            }
            break;
        case 14:
            if (curmode == ARM_CPU_MODE_HYP || curmode == ARM_CPU_MODE_SYS) {
                goto undef;
            }
            break;
        default:
            break;
        }
    }

    return;

undef:
    raise_exception(env, EXCP_UDEF, syn_uncategorized(),
                    exception_target_el(env));
}

void HELPER(msr_banked)(CPUARMState *env, uint32_t value, uint32_t tgtmode,
                        uint32_t regno)
{
    msr_mrs_banked_exc_checks(env, tgtmode, regno);

    switch (regno) {
    case 16: /* SPSRs */
        if (tgtmode == (env->uncached_cpsr & CPSR_M)) {
            /* Only happens for SPSR_Hyp access in Hyp mode */
            env->spsr = value;
        } else {
            env->banked_spsr[bank_number(tgtmode)] = value;
        }
        break;
    case 17: /* ELR_Hyp */
        env->elr_el[2] = value;
        break;
    case 13:
        env->banked_r13[bank_number(tgtmode)] = value;
        break;
    case 14:
        env->banked_r14[r14_bank_number(tgtmode)] = value;
        break;
    case 8 ... 12:
        switch (tgtmode) {
        case ARM_CPU_MODE_USR:
            env->usr_regs[regno - 8] = value;
            break;
        case ARM_CPU_MODE_FIQ:
            env->fiq_regs[regno - 8] = value;
            break;
        default:
            g_assert_not_reached();
        }
        break;
    default:
        g_assert_not_reached();
    }
}

uint32_t HELPER(mrs_banked)(CPUARMState *env, uint32_t tgtmode, uint32_t regno)
{
    msr_mrs_banked_exc_checks(env, tgtmode, regno);

    switch (regno) {
    case 16: /* SPSRs */
        if (tgtmode == (env->uncached_cpsr & CPSR_M)) {
            /* Only happens for SPSR_Hyp access in Hyp mode */
            return env->spsr;
        } else {
            return env->banked_spsr[bank_number(tgtmode)];
        }
    case 17: /* ELR_Hyp */
        return env->elr_el[2];
    case 13:
        return env->banked_r13[bank_number(tgtmode)];
    case 14:
        return env->banked_r14[r14_bank_number(tgtmode)];
    case 8 ... 12:
        switch (tgtmode) {
        case ARM_CPU_MODE_USR:
            return env->usr_regs[regno - 8];
        case ARM_CPU_MODE_FIQ:
            return env->fiq_regs[regno - 8];
        default:
            g_assert_not_reached();
        }
    default:
        g_assert_not_reached();
    }
}

const void *HELPER(access_check_cp_reg)(CPUARMState *env, uint32_t key,
                                        uint32_t syndrome, uint32_t isread)
{
    ARMCPU *cpu = env_archcpu(env);
    const ARMCPRegInfo *ri = get_arm_cp_reginfo(cpu->cp_regs, key);
    CPAccessResult res = CP_ACCESS_OK;
    int target_el;

    assert(ri != NULL);

    if (arm_feature(env, ARM_FEATURE_XSCALE) && ri->cp < 14
        && extract32(env->cp15.c15_cpar, ri->cp, 1) == 0) {
        res = CP_ACCESS_TRAP;
        goto fail;
    }

    if (ri->accessfn) {
        res = ri->accessfn(env, ri, isread);
    }

    /*
     * If the access function indicates a trap from EL0 to EL1 then
     * that always takes priority over the HSTR_EL2 trap. (If it indicates
     * a trap to EL3, then the HSTR_EL2 trap takes priority; if it indicates
     * a trap to EL2, then the syndrome is the same either way so we don't
     * care whether technically the architecture says that HSTR_EL2 trap or
     * the other trap takes priority. So we take the "check HSTR_EL2" path
     * for all of those cases.)
     */
    if (res != CP_ACCESS_OK && ((res & CP_ACCESS_EL_MASK) == 0) &&
        arm_current_el(env) == 0) {
        goto fail;
    }

    /*
     * HSTR_EL2 traps from EL1 are checked earlier, in generated code;
     * we only need to check here for traps from EL0.
     */
    if (!is_a64(env) && arm_current_el(env) == 0 && ri->cp == 15 &&
        arm_is_el2_enabled(env) &&
        (arm_hcr_el2_eff(env) & (HCR_E2H | HCR_TGE)) != (HCR_E2H | HCR_TGE)) {
        uint32_t mask = 1 << ri->crn;

        if (ri->type & ARM_CP_64BIT) {
            mask = 1 << ri->crm;
        }

        /* T4 and T14 are RES0 */
        mask &= ~((1 << 4) | (1 << 14));

        if (env->cp15.hstr_el2 & mask) {
            res = CP_ACCESS_TRAP_EL2;
            goto fail;
        }
    }

    /*
     * Fine-grained traps also are lower priority than undef-to-EL1,
     * higher priority than trap-to-EL3, and we don't care about priority
     * order with other EL2 traps because the syndrome value is the same.
     */
    if (arm_fgt_active(env, arm_current_el(env))) {
        uint64_t trapword = 0;
        unsigned int idx = FIELD_EX32(ri->fgt, FGT, IDX);
        unsigned int bitpos = FIELD_EX32(ri->fgt, FGT, BITPOS);
        bool rev = FIELD_EX32(ri->fgt, FGT, REV);
        bool trapbit;

        if (ri->fgt & FGT_EXEC) {
            assert(idx < ARRAY_SIZE(env->cp15.fgt_exec));
            trapword = env->cp15.fgt_exec[idx];
        } else if (isread && (ri->fgt & FGT_R)) {
            assert(idx < ARRAY_SIZE(env->cp15.fgt_read));
            trapword = env->cp15.fgt_read[idx];
        } else if (!isread && (ri->fgt & FGT_W)) {
            assert(idx < ARRAY_SIZE(env->cp15.fgt_write));
            trapword = env->cp15.fgt_write[idx];
        }

        trapbit = extract64(trapword, bitpos, 1);
        if (trapbit != rev) {
            res = CP_ACCESS_TRAP_EL2;
            goto fail;
        }
    }

    if (likely(res == CP_ACCESS_OK)) {
        return ri;
    }

 fail:
    switch (res & ~CP_ACCESS_EL_MASK) {
    case CP_ACCESS_TRAP:
        break;
    case CP_ACCESS_TRAP_UNCATEGORIZED:
        /* Only CP_ACCESS_TRAP traps are direct to a specified EL */
        assert((res & CP_ACCESS_EL_MASK) == 0);
        if (cpu_isar_feature(aa64_ids, cpu) && isread &&
            arm_cpreg_in_idspace(ri)) {
            /*
             * FEAT_IDST says this should be reported as EC_SYSTEMREGISTERTRAP,
             * not EC_UNCATEGORIZED
             */
            break;
        }
        syndrome = syn_uncategorized();
        break;
    default:
        g_assert_not_reached();
    }

    target_el = res & CP_ACCESS_EL_MASK;
    switch (target_el) {
    case 0:
        target_el = exception_target_el(env);
        break;
    case 2:
        assert(arm_current_el(env) != 3);
        assert(arm_is_el2_enabled(env));
        break;
    case 3:
        assert(arm_feature(env, ARM_FEATURE_EL3));
        break;
    default:
        /* No "direct" traps to EL1 */
        g_assert_not_reached();
    }

    raise_exception(env, EXCP_UDEF, syndrome, target_el);
}

const void *HELPER(lookup_cp_reg)(CPUARMState *env, uint32_t key)
{
    ARMCPU *cpu = env_archcpu(env);
    const ARMCPRegInfo *ri = get_arm_cp_reginfo(cpu->cp_regs, key);

    assert(ri != NULL);
    return ri;
}

/*
 * Test for HCR_EL2.TIDCP at EL1.
 * Since implementation defined registers are rare, and within QEMU
 * most of them are no-op, do not waste HFLAGS space for this and
 * always use a helper.
 */
void HELPER(tidcp_el1)(CPUARMState *env, uint32_t syndrome)
{
    if (arm_hcr_el2_eff(env) & HCR_TIDCP) {
        raise_exception_ra(env, EXCP_UDEF, syndrome, 2, GETPC());
    }
}

/*
 * Similarly, for FEAT_TIDCP1 at EL0.
 * We have already checked for the presence of the feature.
 */
void HELPER(tidcp_el0)(CPUARMState *env, uint32_t syndrome)
{
    /* See arm_sctlr(), but we also need the sctlr el. */
    ARMMMUIdx mmu_idx = arm_mmu_idx_el(env, 0);
    int target_el = mmu_idx == ARMMMUIdx_E20_0 ? 2 : 1;

    /*
     * The bit is not valid unless the target el is aa64, but since the
     * bit test is simpler perform that first and check validity after.
     */
    if ((env->cp15.sctlr_el[target_el] & SCTLR_TIDCP)
        && arm_el_is_aa64(env, target_el)) {
        raise_exception_ra(env, EXCP_UDEF, syndrome, target_el, GETPC());
    }
}

void HELPER(set_cp_reg)(CPUARMState *env, const void *rip, uint32_t value)
{
    const ARMCPRegInfo *ri = rip;

    if (ri->type & ARM_CP_IO) {
        bql_lock();
        ri->writefn(env, ri, value);
        bql_unlock();
    } else {
        ri->writefn(env, ri, value);
    }
}

uint32_t HELPER(get_cp_reg)(CPUARMState *env, const void *rip)
{
    const ARMCPRegInfo *ri = rip;
    uint32_t res;

    if (ri->type & ARM_CP_IO) {
        bql_lock();
        res = ri->readfn(env, ri);
        bql_unlock();
    } else {
        res = ri->readfn(env, ri);
    }

    return res;
}

void HELPER(set_cp_reg64)(CPUARMState *env, const void *rip, uint64_t value)
{
    const ARMCPRegInfo *ri = rip;

    if (ri->type & ARM_CP_IO) {
        bql_lock();
        ri->writefn(env, ri, value);
        bql_unlock();
    } else {
        ri->writefn(env, ri, value);
    }
}

uint64_t HELPER(get_cp_reg64)(CPUARMState *env, const void *rip)
{
    const ARMCPRegInfo *ri = rip;
    uint64_t res;

    if (ri->type & ARM_CP_IO) {
        bql_lock();
        res = ri->readfn(env, ri);
        bql_unlock();
    } else {
        res = ri->readfn(env, ri);
    }

    return res;
}

void HELPER(pre_hvc)(CPUARMState *env)
{
    ARMCPU *cpu = env_archcpu(env);
    int cur_el = arm_current_el(env);
    /* FIXME: Use actual secure state.  */
    bool secure = false;
    bool undef;

    if (arm_is_psci_call(cpu, EXCP_HVC)) {
        /* If PSCI is enabled and this looks like a valid PSCI call then
         * that overrides the architecturally mandated HVC behaviour.
         */
        return;
    }

    if (!arm_feature(env, ARM_FEATURE_EL2)) {
        /* If EL2 doesn't exist, HVC always UNDEFs */
        undef = true;
    } else if (arm_feature(env, ARM_FEATURE_EL3)) {
        /* EL3.HCE has priority over EL2.HCD. */
        undef = !(env->cp15.scr_el3 & SCR_HCE);
    } else {
        undef = env->cp15.hcr_el2 & HCR_HCD;
    }

    /* In ARMv7 and ARMv8/AArch32, HVC is undef in secure state.
     * For ARMv8/AArch64, HVC is allowed in EL3.
     * Note that we've already trapped HVC from EL0 at translation
     * time.
     */
    if (secure && (!is_a64(env) || cur_el == 1)) {
        undef = true;
    }

    if (undef) {
        raise_exception(env, EXCP_UDEF, syn_uncategorized(),
                        exception_target_el(env));
    }
}

void HELPER(pre_smc)(CPUARMState *env, uint32_t syndrome)
{
    ARMCPU *cpu = env_archcpu(env);
    int cur_el = arm_current_el(env);
    bool secure = arm_is_secure(env);
    bool smd_flag = env->cp15.scr_el3 & SCR_SMD;

    /*
     * SMC behaviour is summarized in the following table.
     * This helper handles the "Trap to EL2" and "Undef insn" cases.
     * The "Trap to EL3" and "PSCI call" cases are handled in the exception
     * helper.
     *
     *  -> ARM_FEATURE_EL3 and !SMD
     *                           HCR_TSC && NS EL1   !HCR_TSC || !NS EL1
     *
     *  Conduit SMC, valid call  Trap to EL2         PSCI Call
     *  Conduit SMC, inval call  Trap to EL2         Trap to EL3
     *  Conduit not SMC          Trap to EL2         Trap to EL3
     *
     *
     *  -> ARM_FEATURE_EL3 and SMD
     *                           HCR_TSC && NS EL1   !HCR_TSC || !NS EL1
     *
     *  Conduit SMC, valid call  Trap to EL2         PSCI Call
     *  Conduit SMC, inval call  Trap to EL2         Undef insn
     *  Conduit not SMC          Trap to EL2         Undef insn
     *
     *
     *  -> !ARM_FEATURE_EL3
     *                           HCR_TSC && NS EL1   !HCR_TSC || !NS EL1
     *
     *  Conduit SMC, valid call  Trap to EL2         PSCI Call
     *  Conduit SMC, inval call  Trap to EL2         Undef insn
     *  Conduit not SMC          Undef or trap[1]    Undef insn
     *
     * [1] In this case:
     *  - if HCR_EL2.NV == 1 we must trap to EL2
     *  - if HCR_EL2.NV == 0 then newer architecture revisions permit
     *    AArch64 (but not AArch32) to trap to EL2 as an IMPDEF choice
     *  - otherwise we must UNDEF
     * We take the IMPDEF choice to always UNDEF if HCR_EL2.NV == 0.
     */

    /* On ARMv8 with EL3 AArch64, SMD applies to both S and NS state.
     * On ARMv8 with EL3 AArch32, or ARMv7 with the Virtualization
     *  extensions, SMD only applies to NS state.
     * On ARMv7 without the Virtualization extensions, the SMD bit
     * doesn't exist, but we forbid the guest to set it to 1 in scr_write(),
     * so we need not special case this here.
     */
    bool smd = arm_feature(env, ARM_FEATURE_AARCH64) ? smd_flag
                                                     : smd_flag && !secure;

    if (!arm_feature(env, ARM_FEATURE_EL3) &&
        !(arm_hcr_el2_eff(env) & HCR_NV) &&
        !arm_is_psci_call(cpu, EXCP_SMC)) {
        /*
         * If we have no EL3 then traditionally SMC always UNDEFs and can't be
         * trapped to EL2. For nested virtualization, SMC can be trapped to
         * the outer hypervisor. PSCI-via-SMC is a sort of ersatz EL3
         * firmware within QEMU, and we want an EL2 guest to be able
         * to forbid its EL1 from making PSCI calls into QEMU's
         * "firmware" via HCR.TSC, so for these purposes treat
         * PSCI-via-SMC as implying an EL3.
         * This handles the very last line of the previous table.
         */
        raise_exception(env, EXCP_UDEF, syn_uncategorized(),
                        exception_target_el(env));
    }

    if (cur_el == 1 && (arm_hcr_el2_eff(env) & HCR_TSC)) {
        /* In NS EL1, HCR controlled routing to EL2 has priority over SMD.
         * We also want an EL2 guest to be able to forbid its EL1 from
         * making PSCI calls into QEMU's "firmware" via HCR.TSC.
         * This handles all the "Trap to EL2" cases of the previous table.
         */
        raise_exception(env, EXCP_HYP_TRAP, syndrome, 2);
    }

    /* Catch the two remaining "Undef insn" cases of the previous table:
     *    - PSCI conduit is SMC but we don't have a valid PCSI call,
     *    - We don't have EL3 or SMD is set.
     */
    if (!arm_is_psci_call(cpu, EXCP_SMC) &&
        (smd || !arm_feature(env, ARM_FEATURE_EL3))) {
        raise_exception(env, EXCP_UDEF, syn_uncategorized(),
                        exception_target_el(env));
    }
}

/* ??? Flag setting arithmetic is awkward because we need to do comparisons.
   The only way to do that in TCG is a conditional branch, which clobbers
   all our temporaries.  For now implement these as helper functions.  */

/* Similarly for variable shift instructions.  */

uint32_t HELPER(shl_cc)(CPUARMState *env, uint32_t x, uint32_t i)
{
    int shift = i & 0xff;
    if (shift >= 32) {
        if (shift == 32)
            env->CF = x & 1;
        else
            env->CF = 0;
        return 0;
    } else if (shift != 0) {
        env->CF = (x >> (32 - shift)) & 1;
        return x << shift;
    }
    return x;
}

uint32_t HELPER(shr_cc)(CPUARMState *env, uint32_t x, uint32_t i)
{
    int shift = i & 0xff;
    if (shift >= 32) {
        if (shift == 32)
            env->CF = (x >> 31) & 1;
        else
            env->CF = 0;
        return 0;
    } else if (shift != 0) {
        env->CF = (x >> (shift - 1)) & 1;
        return x >> shift;
    }
    return x;
}

uint32_t HELPER(sar_cc)(CPUARMState *env, uint32_t x, uint32_t i)
{
    int shift = i & 0xff;
    if (shift >= 32) {
        env->CF = (x >> 31) & 1;
        return (int32_t)x >> 31;
    } else if (shift != 0) {
        env->CF = (x >> (shift - 1)) & 1;
        return (int32_t)x >> shift;
    }
    return x;
}

uint32_t HELPER(ror_cc)(CPUARMState *env, uint32_t x, uint32_t i)
{
    int shift1, shift;
    shift1 = i & 0xff;
    shift = shift1 & 0x1f;
    if (shift == 0) {
        if (shift1 != 0)
            env->CF = (x >> 31) & 1;
        return x;
    } else {
        env->CF = (x >> (shift - 1)) & 1;
        return ((uint32_t)x >> shift) | (x << (32 - shift));
    }
}

void HELPER(probe_access)(CPUARMState *env, target_ulong ptr,
                          uint32_t access_type, uint32_t mmu_idx,
                          uint32_t size)
{
    uint32_t in_page = -((uint32_t)ptr | TARGET_PAGE_SIZE);
    uintptr_t ra = GETPC();

    if (likely(size <= in_page)) {
        probe_access(env, ptr, size, access_type, mmu_idx, ra);
    } else {
        probe_access(env, ptr, in_page, access_type, mmu_idx, ra);
        probe_access(env, ptr + in_page, size - in_page,
                     access_type, mmu_idx, ra);
    }
}

/*
 * This function corresponds to AArch64.vESBOperation().
 * Note that the AArch32 version is not functionally different.
 */
void HELPER(vesb)(CPUARMState *env)
{
    /*
     * The EL2Enabled() check is done inside arm_hcr_el2_eff,
     * and will return HCR_EL2.VSE == 0, so nothing happens.
     */
    uint64_t hcr = arm_hcr_el2_eff(env);
    bool enabled = !(hcr & HCR_TGE) && (hcr & HCR_AMO);
    bool pending = enabled && (hcr & HCR_VSE);
    bool masked  = (env->daif & PSTATE_A);

    /* If VSE pending and masked, defer the exception.  */
    if (pending && masked) {
        uint32_t syndrome;

        if (arm_el_is_aa64(env, 1)) {
            /* Copy across IDS and ISS from VSESR. */
            syndrome = env->cp15.vsesr_el2 & 0x1ffffff;
        } else {
            ARMMMUFaultInfo fi = { .type = ARMFault_AsyncExternal };

            if (extended_addresses_enabled(env)) {
                syndrome = arm_fi_to_lfsc(&fi);
            } else {
                syndrome = arm_fi_to_sfsc(&fi);
            }
            /* Copy across AET and ExT from VSESR. */
            syndrome |= env->cp15.vsesr_el2 & 0xd000;
        }

        /* Set VDISR_EL2.A along with the syndrome. */
        env->cp15.vdisr_el2 = syndrome | (1u << 31);

        /* Clear pending virtual SError */
        env->cp15.hcr_el2 &= ~HCR_VSE;
        cpu_reset_interrupt(env_cpu(env), CPU_INTERRUPT_VSERR);
    }
}

#define HLE_MAX_PAGES 256
#define HLE_MAX_BYTES (HLE_MAX_PAGES * TARGET_PAGE_SIZE)
#define HLE_Z_MAGIC 0x484C000000000000ULL
#define HLE_ZDEF_MAGIC 0x484D000000000000ULL
#define HLE_Z_SLOTS 512
#define HLE_ZDEF_SLOTS 256
#define HLE_COMP_MAX (16u * 1024u * 1024u)

typedef struct {
    bool in_use;
    z_stream strm;
} HleZSlot;

static HleZSlot hle_z_slots[HLE_Z_SLOTS];
static HleZSlot hle_zdef_slots[HLE_ZDEF_SLOTS];
static QemuMutex hle_z_lock;
static QemuMutex hle_zdef_lock;
static gsize hle_z_init_once;

static void hle_z_ensure_init(void)
{
    if (g_once_init_enter(&hle_z_init_once)) {
        qemu_mutex_init(&hle_z_lock);
        qemu_mutex_init(&hle_zdef_lock);
        g_once_init_leave(&hle_z_init_once, 1);
    }
}

static bool hle_z_run_stream(CPUARMState *env, uint32_t mmu_idx, z_stream *zs,
                             bool is_deflate, uint64_t in_addr, uint64_t in_len,
                             uint64_t out_addr, uint64_t out_len, int flush,
                             uint64_t *in_used_out, uint64_t *out_used_out,
                             int *zret_out)
{
    uint64_t in_off = 0, out_off = 0;
    int zret = Z_OK;
    bool did_any = false;

    while (true) {
        void *h_in = NULL;
        void *h_out = NULL;
        uInt s_chunk = 0, d_chunk = 0;
        if (in_off < in_len) {
            uint64_t cur_in = in_addr + in_off;
            uint32_t pg_off = (uint32_t)(cur_in & ~TARGET_PAGE_MASK);
            h_in = tlb_vaddr_to_host(env, cur_in & TARGET_PAGE_MASK,
                                     MMU_DATA_LOAD, (int)mmu_idx);
            if (!h_in) {
                break;
            }
            s_chunk = (uInt)MIN(in_len - in_off, (uint64_t)(TARGET_PAGE_SIZE - pg_off));
            h_in = (uint8_t *)h_in + pg_off;
        }
        if (out_off < out_len) {
            uint64_t cur_out = out_addr + out_off;
            uint32_t pg_off = (uint32_t)(cur_out & ~TARGET_PAGE_MASK);
            h_out = tlb_vaddr_to_host(env, cur_out & TARGET_PAGE_MASK,
                                      MMU_DATA_STORE, (int)mmu_idx);
            if (!h_out) {
                break;
            }
            d_chunk = (uInt)MIN(out_len - out_off, (uint64_t)(TARGET_PAGE_SIZE - pg_off));
            h_out = (uint8_t *)h_out + pg_off;
        }
        zs->next_in = (Bytef *)h_in;
        zs->avail_in = s_chunk;
        zs->next_out = (Bytef *)h_out;
        zs->avail_out = d_chunk;

        int step_flush;
        if (is_deflate) {
            step_flush = (in_off + s_chunk >= in_len) ? flush : Z_NO_FLUSH;
            zret = deflate(zs, step_flush);
        } else {
            step_flush = (in_off + s_chunk >= in_len && out_off + d_chunk >= out_len)
                             ? flush : Z_NO_FLUSH;
            zret = inflate(zs, step_flush);
        }
        did_any = true;
        in_off += (s_chunk - zs->avail_in);
        out_off += (d_chunk - zs->avail_out);
        if (zret != Z_OK && zret != Z_BUF_ERROR) {
            break;
        }
        if (is_deflate) {
            if (out_off >= out_len && zs->avail_out == 0) {
                break;
            }
            if (in_off >= in_len && zs->avail_in == 0 && zs->avail_out > 0) {
                break;
            }
        } else {
            if ((in_off >= in_len && zs->avail_in == 0) ||
                (out_off >= out_len && zs->avail_out == 0)) {
                if (zs->avail_out > 0 || out_off >= out_len) {
                    break;
                }
            }
        }
        if (s_chunk == 0 && d_chunk == 0) {
            break;
        }
    }

    if (!did_any && (in_len > 0 || out_len > 0)) {
        return false;
    }
    *in_used_out = in_off;
    *out_used_out = out_off;
    *zret_out = zret;
    return true;
}

#ifdef CONFIG_VNC_JPEG
#define HLE_J_MAGIC 0x484A000000000000ULL
#define HLE_J_SLOTS 128
#define HLE_J_MAX_SRC (64u * 1024u * 1024u)
#define HLE_J_MAX_BATCH 64u

typedef struct {
    uint32_t scale_num;
    uint32_t scale_denom;
    uint32_t out_color_space;
    uint32_t dct_method;
    uint32_t do_fancy_upsampling;
    uint32_t do_block_smoothing;
    uint32_t reserved0;
    uint32_t reserved1;
} HleJpegStartCfg;

typedef struct {
    struct jpeg_error_mgr pub;
    jmp_buf setjmp_buf;
} HleJpegErrMgr;

typedef struct {
    bool in_use;
    QemuMutex lock;
    struct jpeg_decompress_struct dinfo;
    HleJpegErrMgr jerr;
    uint8_t *src_buf;
    uint8_t *row_buf;
    size_t row_buf_cap;
} HleJpegSlot;

static HleJpegSlot hle_j_slots[HLE_J_SLOTS];
static QemuMutex hle_j_alloc_lock;
static gsize hle_j_init_once;

static void hle_j_ensure_init(void)
{
    if (g_once_init_enter(&hle_j_init_once)) {
        qemu_mutex_init(&hle_j_alloc_lock);
        for (int i = 0; i < HLE_J_SLOTS; i++) {
            qemu_mutex_init(&hle_j_slots[i].lock);
        }
        g_once_init_leave(&hle_j_init_once, 1);
    }
}

static void hle_j_error_exit(j_common_ptr cinfo)
{
    HleJpegErrMgr *err = (HleJpegErrMgr *)cinfo->err;
    longjmp(err->setjmp_buf, 1);
}

static void hle_j_emit_message(j_common_ptr cinfo, int msg_level)
{
    (void)cinfo;
    (void)msg_level;
}

static bool hle_copy_from_guest(CPUARMState *env, uint32_t mmu_idx,
                                void *host_dst, uint64_t guest_src, uint64_t len)
{
    if ((guest_src >> 56) != 0) {
        return false;
    }
    uint64_t off = 0;
    while (off < len) {
        uint64_t cur = guest_src + off;
        uint32_t pg_off = (uint32_t)(cur & ~TARGET_PAGE_MASK);
        void *h = tlb_vaddr_to_host(env, cur & TARGET_PAGE_MASK, MMU_DATA_LOAD, (int)mmu_idx);
        if (!h) {
            return false;
        }
        uint64_t chunk = MIN(len - off, (uint64_t)(TARGET_PAGE_SIZE - pg_off));
        memcpy((uint8_t *)host_dst + off, (const uint8_t *)h + pg_off, chunk);
        off += chunk;
    }
    return true;
}

static bool hle_copy_to_guest(CPUARMState *env, uint32_t mmu_idx,
                              uint64_t guest_dst, const void *host_src, uint64_t len)
{
    if ((guest_dst >> 56) != 0) {
        return false;
    }
    uint64_t off = 0;
    while (off < len) {
        uint64_t cur = guest_dst + off;
        uint32_t pg_off = (uint32_t)(cur & ~TARGET_PAGE_MASK);
        void *h = tlb_vaddr_to_host(env, cur & TARGET_PAGE_MASK, MMU_DATA_STORE, (int)mmu_idx);
        if (!h) {
            return false;
        }
        uint64_t chunk = MIN(len - off, (uint64_t)(TARGET_PAGE_SIZE - pg_off));
        memcpy((uint8_t *)h + pg_off, (const uint8_t *)host_src + off, chunk);
        off += chunk;
    }
    return true;
}

static void hle_j_free_slot_locked(HleJpegSlot *slot)
{
    jpeg_destroy_decompress(&slot->dinfo);
    g_free(slot->src_buf);
    slot->src_buf = NULL;
    g_free(slot->row_buf);
    slot->row_buf = NULL;
    slot->row_buf_cap = 0;
    slot->in_use = false;
}

static HleJpegSlot *hle_j_lookup(uint64_t h)
{
    if ((h & 0xFFFF000000000000ULL) != HLE_J_MAGIC) {
        return NULL;
    }
    uint32_t idx = (uint32_t)(h & 0xFFFFFFFFULL);
    if (idx >= HLE_J_SLOTS) {
        return NULL;
    }
    return &hle_j_slots[idx];
}

static void hle_jpeg_dispatch(CPUARMState *env, uint32_t mmu_idx, uint64_t op)
{
    hle_j_ensure_init();
    switch (op) {
    case 14: /* hle_jpeg_start(jpg_buf=x0, jpg_len=x1, cfg_ptr=x2) */ {
        uint64_t jpg_addr = env->xregs[0];
        uint64_t jpg_len = env->xregs[1];
        uint64_t cfg_addr = env->xregs[2];
        HleJpegStartCfg cfg;

        if (jpg_len == 0 || jpg_len > HLE_J_MAX_SRC ||
            !hle_copy_from_guest(env, mmu_idx, &cfg, cfg_addr, sizeof(cfg))) {
            env->xregs[8] = 1;
            return;
        }
        if (cfg.out_color_space > JCS_RGB565 || cfg.dct_method > JDCT_FLOAT) {
            env->xregs[8] = 1;
            return;
        }

        uint8_t *src_copy = g_try_malloc((size_t)jpg_len);
        if (!src_copy) {
            env->xregs[8] = 1;
            return;
        }
        if (!hle_copy_from_guest(env, mmu_idx, src_copy, jpg_addr, jpg_len)) {
            g_free(src_copy);
            env->xregs[8] = 1;
            return;
        }

        int idx = -1;
        qemu_mutex_lock(&hle_j_alloc_lock);
        for (int i = 0; i < HLE_J_SLOTS; i++) {
            if (!hle_j_slots[i].in_use) {
                hle_j_slots[i].in_use = true;
                idx = i;
                break;
            }
        }
        qemu_mutex_unlock(&hle_j_alloc_lock);

        if (idx < 0) {
            g_free(src_copy);
            env->xregs[8] = 1;
            return;
        }

        HleJpegSlot *slot = &hle_j_slots[idx];
        qemu_mutex_lock(&slot->lock);
        memset(&slot->dinfo, 0, sizeof(slot->dinfo));
        slot->src_buf = src_copy;
        slot->row_buf = NULL;
        slot->row_buf_cap = 0;

        slot->dinfo.err = jpeg_std_error(&slot->jerr.pub);
        slot->jerr.pub.error_exit = hle_j_error_exit;
        slot->jerr.pub.emit_message = hle_j_emit_message;

        if (setjmp(slot->jerr.setjmp_buf) != 0) {
            hle_j_free_slot_locked(slot);
            qemu_mutex_unlock(&slot->lock);
            env->xregs[8] = 1;
            return;
        }

        jpeg_create_decompress(&slot->dinfo);
        jpeg_mem_src(&slot->dinfo, slot->src_buf, (unsigned long)jpg_len);
        if (jpeg_read_header(&slot->dinfo, TRUE) != JPEG_HEADER_OK) {
            hle_j_free_slot_locked(slot);
            qemu_mutex_unlock(&slot->lock);
            env->xregs[8] = 1;
            return;
        }

        if (cfg.scale_num > 0 && cfg.scale_denom > 0) {
            slot->dinfo.scale_num = cfg.scale_num;
            slot->dinfo.scale_denom = cfg.scale_denom;
        }
        slot->dinfo.out_color_space = (J_COLOR_SPACE)cfg.out_color_space;
        slot->dinfo.dct_method = (J_DCT_METHOD)cfg.dct_method;
        slot->dinfo.do_fancy_upsampling = cfg.do_fancy_upsampling ? TRUE : FALSE;
        slot->dinfo.do_block_smoothing = cfg.do_block_smoothing ? TRUE : FALSE;
        slot->dinfo.quantize_colors = FALSE;

        (void)jpeg_start_decompress(&slot->dinfo);

        env->xregs[0] = HLE_J_MAGIC | (uint64_t)idx;
        env->xregs[1] = ((uint64_t)slot->dinfo.output_width << 32) |
                        (uint64_t)slot->dinfo.output_height;
        env->xregs[2] = ((uint64_t)slot->dinfo.out_color_components << 32) |
                        (uint64_t)slot->dinfo.output_components;
        env->xregs[3] = (uint64_t)slot->dinfo.rec_outbuf_height;
        qemu_mutex_unlock(&slot->lock);
        env->xregs[8] = 0;
        return;
    }
    case 15: /* hle_jpeg_read_scanlines(handle=x0, scanlines=x1, max_lines=x2) */ {
        HleJpegSlot *slot = hle_j_lookup(env->xregs[0]);
        uint64_t scanlines_addr = env->xregs[1];
        uint32_t max_lines = (uint32_t)env->xregs[2];
        if (!slot || max_lines == 0) {
            env->xregs[8] = 1;
            return;
        }
        uint32_t batch = MIN(max_lines, HLE_J_MAX_BATCH);
        uint64_t row_ptrs[HLE_J_MAX_BATCH];
        if (!hle_copy_from_guest(env, mmu_idx, row_ptrs, scanlines_addr,
                                 (uint64_t)batch * sizeof(uint64_t))) {
            env->xregs[8] = 1;
            return;
        }

        qemu_mutex_lock(&slot->lock);
        if (!slot->in_use) {
            qemu_mutex_unlock(&slot->lock);
            env->xregs[8] = 1;
            return;
        }
        if (setjmp(slot->jerr.setjmp_buf) != 0) {
            qemu_mutex_unlock(&slot->lock);
            env->xregs[8] = 2;
            return;
        }

        size_t stride = (size_t)slot->dinfo.output_width *
                        (size_t)slot->dinfo.output_components;
        size_t need = stride * (size_t)batch;
        if (need > slot->row_buf_cap) {
            uint8_t *nb = g_try_realloc(slot->row_buf, need);
            if (!nb) {
                qemu_mutex_unlock(&slot->lock);
                env->xregs[8] = 1;
                return;
            }
            slot->row_buf = nb;
            slot->row_buf_cap = need;
        }

        JSAMPROW host_rows[HLE_J_MAX_BATCH];
        for (uint32_t i = 0; i < batch; i++) {
            host_rows[i] = slot->row_buf + ((size_t)i * stride);
        }

        JDIMENSION read_n = jpeg_read_scanlines(&slot->dinfo, host_rows, batch);
        for (JDIMENSION i = 0; i < read_n; i++) {
            if (!hle_copy_to_guest(env, mmu_idx, row_ptrs[i], host_rows[i], stride)) {
                qemu_mutex_unlock(&slot->lock);
                env->xregs[8] = 1;
                return;
            }
        }
        env->xregs[0] = (uint64_t)read_n;
        env->xregs[1] = (uint64_t)slot->dinfo.output_scanline;
        qemu_mutex_unlock(&slot->lock);
        env->xregs[8] = 0;
        return;
    }
    case 16: /* hle_jpeg_skip_scanlines(handle=x0, num_lines=x1) */ {
        HleJpegSlot *slot = hle_j_lookup(env->xregs[0]);
        uint32_t num_lines = (uint32_t)env->xregs[1];
        if (!slot) {
            env->xregs[8] = 1;
            return;
        }
        qemu_mutex_lock(&slot->lock);
        if (!slot->in_use) {
            qemu_mutex_unlock(&slot->lock);
            env->xregs[8] = 1;
            return;
        }
        if (setjmp(slot->jerr.setjmp_buf) != 0) {
            qemu_mutex_unlock(&slot->lock);
            env->xregs[8] = 2;
            return;
        }
        JDIMENSION skipped = jpeg_skip_scanlines(&slot->dinfo, num_lines);
        env->xregs[0] = (uint64_t)skipped;
        env->xregs[1] = (uint64_t)slot->dinfo.output_scanline;
        qemu_mutex_unlock(&slot->lock);
        env->xregs[8] = 0;
        return;
    }
    case 17: /* hle_jpeg_crop_scanline(handle=x0, xoffset=x1, width=x2) */ {
        HleJpegSlot *slot = hle_j_lookup(env->xregs[0]);
        JDIMENSION xoff = (JDIMENSION)env->xregs[1];
        JDIMENSION w = (JDIMENSION)env->xregs[2];
        if (!slot) {
            env->xregs[8] = 1;
            return;
        }
        qemu_mutex_lock(&slot->lock);
        if (!slot->in_use) {
            qemu_mutex_unlock(&slot->lock);
            env->xregs[8] = 1;
            return;
        }
        if (setjmp(slot->jerr.setjmp_buf) != 0) {
            qemu_mutex_unlock(&slot->lock);
            env->xregs[8] = 2;
            return;
        }
        jpeg_crop_scanline(&slot->dinfo, &xoff, &w);
        env->xregs[0] = (uint64_t)xoff;
        env->xregs[1] = (uint64_t)w;
        qemu_mutex_unlock(&slot->lock);
        env->xregs[8] = 0;
        return;
    }
    case 18: /* hle_jpeg_destroy(handle=x0) */ {
        HleJpegSlot *slot = hle_j_lookup(env->xregs[0]);
        if (!slot) {
            env->xregs[8] = 1;
            return;
        }
        qemu_mutex_lock(&slot->lock);
        if (slot->in_use) {
            hle_j_free_slot_locked(slot);
        }
        qemu_mutex_unlock(&slot->lock);
        env->xregs[8] = 0;
        return;
    }
    default:
        env->xregs[8] = 1;
        return;
    }
}
#endif

static bool hle_resolve_pages(CPUARMState *env, uint64_t addr, uint64_t len,
                              MMUAccessType acc, uint32_t mmu_idx,
                              uint8_t **pages, uint32_t *num_pages)
{
    if ((addr >> 56) != 0 || len > HLE_MAX_BYTES) {
        return false;
    }
    if (len == 0) {
        *num_pages = 0;
        return true;
    }
    uint64_t start_page = addr & TARGET_PAGE_MASK;
    uint64_t end_page = (addr + len - 1) & TARGET_PAGE_MASK;
    if (end_page < start_page) {
        return false; /* overflow */
    }
    uint32_t count = (uint32_t)(((end_page - start_page) >> TARGET_PAGE_BITS) + 1);
    if (count > HLE_MAX_PAGES + 1) {
        return false;
    }
    for (uint32_t i = 0; i < count; i++) {
        uint64_t v = start_page + ((uint64_t)i << TARGET_PAGE_BITS);
        void *h = tlb_vaddr_to_host(env, v, acc, (int)mmu_idx);
        if (!h) {
            return false;
        }
        pages[i] = (uint8_t *)h;
    }
    *num_pages = count;
    return true;
}

#ifdef _WIN32
#include <windows.h>
#include <bcrypt.h>
#include <libpng16/png.h>

typedef struct {
    uint64_t key_addr;
    uint64_t key_len;
    uint64_t nonce_addr;
    uint64_t nonce_len;
    uint64_t aad_addr;
    uint64_t aad_len;
    uint64_t in_addr;
    uint64_t in_len;
    uint64_t out_addr;
    uint64_t tag_addr;
    uint64_t tag_len;
} HleAesGcmReq;

typedef NTSTATUS (WINAPI *pfn_BCryptOpenAlgorithmProvider)(BCRYPT_ALG_HANDLE *, LPCWSTR, LPCWSTR, ULONG);
typedef NTSTATUS (WINAPI *pfn_BCryptCloseAlgorithmProvider)(BCRYPT_ALG_HANDLE, ULONG);
typedef NTSTATUS (WINAPI *pfn_BCryptSetProperty)(BCRYPT_HANDLE, LPCWSTR, PUCHAR, ULONG, ULONG);
typedef NTSTATUS (WINAPI *pfn_BCryptGenerateSymmetricKey)(BCRYPT_ALG_HANDLE, BCRYPT_KEY_HANDLE *, PUCHAR, ULONG, PUCHAR, ULONG, ULONG);
typedef NTSTATUS (WINAPI *pfn_BCryptDestroyKey)(BCRYPT_KEY_HANDLE);
typedef NTSTATUS (WINAPI *pfn_BCryptEncrypt)(BCRYPT_KEY_HANDLE, PUCHAR, ULONG, VOID *, PUCHAR, ULONG, PUCHAR, ULONG, ULONG *, ULONG);
typedef NTSTATUS (WINAPI *pfn_BCryptDecrypt)(BCRYPT_KEY_HANDLE, PUCHAR, ULONG, VOID *, PUCHAR, ULONG, PUCHAR, ULONG, ULONG *, ULONG);

static bool hle_aes_gcm_cng(bool is_seal,
                            const uint8_t *key, ULONG key_len,
                            const uint8_t *nonce, ULONG nonce_len,
                            const uint8_t *aad, ULONG aad_len,
                            const uint8_t *in_buf, ULONG in_len,
                            uint8_t *out_buf, uint8_t *tag, ULONG tag_len)
{
    static gsize init_once = 0;
    static pfn_BCryptOpenAlgorithmProvider fn_open;
    static pfn_BCryptCloseAlgorithmProvider fn_close;
    static pfn_BCryptSetProperty fn_setprop;
    static pfn_BCryptGenerateSymmetricKey fn_genkey;
    static pfn_BCryptDestroyKey fn_destroy;
    static pfn_BCryptEncrypt fn_encrypt;
    static pfn_BCryptDecrypt fn_decrypt;
    static bool cng_ok = false;

    if (g_once_init_enter(&init_once)) {
        HMODULE mod = LoadLibraryW(L"bcrypt.dll");
        if (mod) {
            fn_open = (pfn_BCryptOpenAlgorithmProvider)GetProcAddress(mod, "BCryptOpenAlgorithmProvider");
            fn_close = (pfn_BCryptCloseAlgorithmProvider)GetProcAddress(mod, "BCryptCloseAlgorithmProvider");
            fn_setprop = (pfn_BCryptSetProperty)GetProcAddress(mod, "BCryptSetProperty");
            fn_genkey = (pfn_BCryptGenerateSymmetricKey)GetProcAddress(mod, "BCryptGenerateSymmetricKey");
            fn_destroy = (pfn_BCryptDestroyKey)GetProcAddress(mod, "BCryptDestroyKey");
            fn_encrypt = (pfn_BCryptEncrypt)GetProcAddress(mod, "BCryptEncrypt");
            fn_decrypt = (pfn_BCryptDecrypt)GetProcAddress(mod, "BCryptDecrypt");
            cng_ok = fn_open && fn_close && fn_setprop && fn_genkey &&
                     fn_destroy && fn_encrypt && fn_decrypt;
        }
        g_once_init_leave(&init_once, 1);
    }
    if (!cng_ok) {
        return false;
    }

    BCRYPT_ALG_HANDLE alg = NULL;
    BCRYPT_KEY_HANDLE hkey = NULL;
    bool ok = false;
    if (fn_open(&alg, BCRYPT_AES_ALGORITHM, NULL, 0) != 0) {
        return false;
    }
    if (fn_setprop(alg, BCRYPT_CHAINING_MODE,
                   (PUCHAR)BCRYPT_CHAIN_MODE_GCM,
                   sizeof(BCRYPT_CHAIN_MODE_GCM), 0) != 0) {
        fn_close(alg, 0);
        return false;
    }
    if (fn_genkey(alg, &hkey, NULL, 0, (PUCHAR)key, key_len, 0) != 0) {
        fn_close(alg, 0);
        return false;
    }

    BCRYPT_AUTHENTICATED_CIPHER_MODE_INFO info;
    BCRYPT_INIT_AUTH_MODE_INFO(info);
    info.pbNonce = (PUCHAR)nonce;
    info.cbNonce = nonce_len;
    info.pbAuthData = (PUCHAR)aad;
    info.cbAuthData = aad_len;
    info.pbTag = tag;
    info.cbTag = tag_len;

    ULONG result_len = 0;
    NTSTATUS st = is_seal
        ? fn_encrypt(hkey, (PUCHAR)in_buf, in_len, &info, NULL, 0,
                     out_buf, in_len, &result_len, 0)
        : fn_decrypt(hkey, (PUCHAR)in_buf, in_len, &info, NULL, 0,
                     out_buf, in_len, &result_len, 0);
    if (st == 0 && result_len == in_len) {
        ok = true;
    }

    fn_destroy(hkey);
    fn_close(alg, 0);
    return ok;
}

typedef int (*pfn_WebPGetInfo)(const uint8_t *data, size_t data_size,
                               int *width, int *height);
typedef uint8_t *(*pfn_WebPDecodeRGBA)(const uint8_t *data, size_t data_size,
                                       int *width, int *height);
typedef void (*pfn_WebPFree)(void *ptr);

/* Returns 0 on success, 2 if out_cap is too small (still writes w/h), 1 on error/fallback. */
static int hle_webp_decode_rgba_win32(const uint8_t *in_data, size_t in_len,
                                      uint8_t *out_rgba, size_t out_cap,
                                      uint32_t *out_w, uint32_t *out_h)
{
    static gsize init_once = 0;
    static pfn_WebPGetInfo fn_get_info;
    static pfn_WebPDecodeRGBA fn_decode_rgba;
    static pfn_WebPFree fn_free;
    static bool webp_ok = false;

    if (g_once_init_enter(&init_once)) {
        HMODULE mod = LoadLibraryW(L"libwebp-7.dll");
        if (mod) {
            fn_get_info = (pfn_WebPGetInfo)GetProcAddress(mod, "WebPGetInfo");
            fn_decode_rgba = (pfn_WebPDecodeRGBA)GetProcAddress(mod, "WebPDecodeRGBA");
            fn_free = (pfn_WebPFree)GetProcAddress(mod, "WebPFree");
            webp_ok = fn_get_info && fn_decode_rgba && fn_free;
        }
        g_once_init_leave(&init_once, 1);
    }
    if (!webp_ok) {
        return 1;
    }

    int w = 0, h = 0;
    if (!fn_get_info(in_data, in_len, &w, &h) || w <= 0 || h <= 0) {
        return 1;
    }
    if (out_w) {
        *out_w = (uint32_t)w;
    }
    if (out_h) {
        *out_h = (uint32_t)h;
    }
    uint64_t needed = (uint64_t)w * (uint64_t)h * 4ULL;
    if (needed == 0 || needed > 64ULL * 1024ULL * 1024ULL) {
        return 1;
    }
    if (!out_rgba || out_cap < needed) {
        return 2;
    }

    int dec_w = 0, dec_h = 0;
    uint8_t *rgba = fn_decode_rgba(in_data, in_len, &dec_w, &dec_h);
    if (!rgba || dec_w != w || dec_h != h) {
        if (rgba) {
            fn_free(rgba);
        }
        return 1;
    }
    memcpy(out_rgba, rgba, (size_t)needed);
    fn_free(rgba);
    return 0;
}

typedef int (*pfn_png_image_begin_read_from_memory)(png_imagep image,
                                                    png_const_voidp memory,
                                                    size_t size);
typedef int (*pfn_png_image_finish_read)(png_imagep image,
                                         png_const_colorp background,
                                         void *buffer,
                                         png_int_32 row_stride,
                                         void *colormap);
typedef void (*pfn_png_image_free)(png_imagep image);

/* Returns 0 on success, 2 if out_cap is too small (still writes w/h), 1 on error/fallback. */
static int hle_png_decode_rgba_win32(const uint8_t *in_data, size_t in_len,
                                     uint8_t *out_rgba, size_t out_cap,
                                     uint32_t *out_w, uint32_t *out_h)
{
    static gsize init_once = 0;
    static pfn_png_image_begin_read_from_memory fn_begin;
    static pfn_png_image_finish_read fn_finish;
    static pfn_png_image_free fn_free;
    static bool png_ok = false;

    if (g_once_init_enter(&init_once)) {
        HMODULE mod = LoadLibraryW(L"libpng16-16.dll");
        if (mod) {
            fn_begin = (pfn_png_image_begin_read_from_memory)GetProcAddress(
                mod, "png_image_begin_read_from_memory");
            fn_finish = (pfn_png_image_finish_read)GetProcAddress(
                mod, "png_image_finish_read");
            fn_free = (pfn_png_image_free)GetProcAddress(mod, "png_image_free");
            png_ok = fn_begin && fn_finish && fn_free;
        }
        g_once_init_leave(&init_once, 1);
    }
    if (!png_ok) {
        return 1;
    }

    png_image image;
    memset(&image, 0, sizeof(image));
    image.version = PNG_IMAGE_VERSION;
    if (!fn_begin(&image, in_data, in_len) || image.width == 0 || image.height == 0) {
        fn_free(&image);
        return 1;
    }

    image.format = PNG_FORMAT_RGBA;
    if (out_w) {
        *out_w = (uint32_t)image.width;
    }
    if (out_h) {
        *out_h = (uint32_t)image.height;
    }
    uint64_t needed = (uint64_t)image.width * (uint64_t)image.height * 4ULL;
    if (needed == 0 || needed > 64ULL * 1024ULL * 1024ULL) {
        fn_free(&image);
        return 1;
    }
    if (!out_rgba || out_cap < needed) {
        fn_free(&image);
        return 2;
    }

    int ok = fn_finish(&image, NULL, out_rgba, 0, NULL);
    fn_free(&image);
    return ok ? 0 : 1;
}

typedef struct {
    uint64_t in_addr;
    uint64_t out_addr;
    uint32_t in_frames;
    uint32_t out_frames;
    uint32_t channels;
    uint32_t format; /* 0 = int16 interleaved, 1 = float32 interleaved */
} HleAudioResampleReq;

static bool hle_audio_resample_s16(const int16_t *in, uint32_t in_frames,
                                   int16_t *out, uint32_t out_frames,
                                   uint32_t channels)
{
    if (in_frames == 0 || out_frames == 0 || channels == 0) {
        return false;
    }
    if (out_frames == 1 || in_frames == 1) {
        for (uint32_t o = 0; o < out_frames; o++) {
            memcpy(out + (size_t)o * channels, in, channels * sizeof(int16_t));
        }
        return true;
    }
    double scale = (double)(in_frames - 1) / (double)(out_frames - 1);
    for (uint32_t o = 0; o < out_frames; o++) {
        double pos = (double)o * scale;
        uint32_t i0 = (uint32_t)pos;
        uint32_t i1 = (i0 + 1 < in_frames) ? i0 + 1 : i0;
        double frac = pos - (double)i0;
        for (uint32_t c = 0; c < channels; c++) {
            double v0 = (double)in[(size_t)i0 * channels + c];
            double v1 = (double)in[(size_t)i1 * channels + c];
            int32_t s = (int32_t)(v0 + (v1 - v0) * frac);
            if (s > 32767) {
                s = 32767;
            } else if (s < -32768) {
                s = -32768;
            }
            out[(size_t)o * channels + c] = (int16_t)s;
        }
    }
    return true;
}

static bool hle_audio_resample_f32(const float *in, uint32_t in_frames,
                                   float *out, uint32_t out_frames,
                                   uint32_t channels)
{
    if (in_frames == 0 || out_frames == 0 || channels == 0) {
        return false;
    }
    if (out_frames == 1 || in_frames == 1) {
        for (uint32_t o = 0; o < out_frames; o++) {
            memcpy(out + (size_t)o * channels, in, channels * sizeof(float));
        }
        return true;
    }
    double scale = (double)(in_frames - 1) / (double)(out_frames - 1);
    for (uint32_t o = 0; o < out_frames; o++) {
        double pos = (double)o * scale;
        uint32_t i0 = (uint32_t)pos;
        uint32_t i1 = (i0 + 1 < in_frames) ? i0 + 1 : i0;
        float frac = (float)(pos - (double)i0);
        for (uint32_t c = 0; c < channels; c++) {
            float v0 = in[(size_t)i0 * channels + c];
            float v1 = in[(size_t)i1 * channels + c];
            out[(size_t)o * channels + c] = v0 + (v1 - v0) * frac;
        }
    }
    return true;
}

typedef struct {
    uint64_t model_addr;
    uint64_t model_len;
    uint64_t input_addr;
    uint64_t input_len;
    uint64_t output_addr;
    uint64_t output_len;
    uint32_t num_threads;
    uint32_t flags;
} HleTfliteInvokeReq;

typedef void *(*pfn_TfLiteModelCreate)(const void *model_data, size_t model_size);
typedef void (*pfn_TfLiteModelDelete)(void *model);
typedef void *(*pfn_TfLiteInterpreterOptionsCreate)(void);
typedef void (*pfn_TfLiteInterpreterOptionsDelete)(void *options);
typedef void (*pfn_TfLiteInterpreterOptionsSetNumThreads)(void *options, int32_t num_threads);
typedef void *(*pfn_TfLiteInterpreterCreate)(const void *model, const void *options);
typedef void (*pfn_TfLiteInterpreterDelete)(void *interpreter);
typedef int (*pfn_TfLiteInterpreterAllocateTensors)(void *interpreter);
typedef void *(*pfn_TfLiteInterpreterGetInputTensor)(const void *interpreter, int32_t input_index);
typedef const void *(*pfn_TfLiteInterpreterGetOutputTensor)(const void *interpreter, int32_t output_index);
typedef int (*pfn_TfLiteTensorCopyFromBuffer)(void *tensor, const void *input_data, size_t input_data_size);
typedef int (*pfn_TfLiteTensorCopyToBuffer)(const void *tensor, void *output_data, size_t output_data_size);
typedef int (*pfn_TfLiteInterpreterInvoke)(void *interpreter);

static bool hle_tflite_invoke_win32(const uint8_t *model_buf, size_t model_len,
                                    const uint8_t *in_buf, size_t in_len,
                                    uint8_t *out_buf, size_t out_len,
                                    uint32_t num_threads)
{
    static gsize init_once = 0;
    static pfn_TfLiteModelCreate fn_model_create;
    static pfn_TfLiteModelDelete fn_model_delete;
    static pfn_TfLiteInterpreterOptionsCreate fn_opts_create;
    static pfn_TfLiteInterpreterOptionsDelete fn_opts_delete;
    static pfn_TfLiteInterpreterOptionsSetNumThreads fn_opts_threads;
    static pfn_TfLiteInterpreterCreate fn_interp_create;
    static pfn_TfLiteInterpreterDelete fn_interp_delete;
    static pfn_TfLiteInterpreterAllocateTensors fn_alloc;
    static pfn_TfLiteInterpreterGetInputTensor fn_get_in;
    static pfn_TfLiteInterpreterGetOutputTensor fn_get_out;
    static pfn_TfLiteTensorCopyFromBuffer fn_copy_in;
    static pfn_TfLiteTensorCopyToBuffer fn_copy_out;
    static pfn_TfLiteInterpreterInvoke fn_invoke;
    static bool tfl_ok = false;

    if (g_once_init_enter(&init_once)) {
        HMODULE mod = LoadLibraryW(L"tensorflowlite_c.dll");
        if (mod) {
            fn_model_create = (pfn_TfLiteModelCreate)GetProcAddress(mod, "TfLiteModelCreate");
            fn_model_delete = (pfn_TfLiteModelDelete)GetProcAddress(mod, "TfLiteModelDelete");
            fn_opts_create = (pfn_TfLiteInterpreterOptionsCreate)GetProcAddress(mod, "TfLiteInterpreterOptionsCreate");
            fn_opts_delete = (pfn_TfLiteInterpreterOptionsDelete)GetProcAddress(mod, "TfLiteInterpreterOptionsDelete");
            fn_opts_threads = (pfn_TfLiteInterpreterOptionsSetNumThreads)GetProcAddress(mod, "TfLiteInterpreterOptionsSetNumThreads");
            fn_interp_create = (pfn_TfLiteInterpreterCreate)GetProcAddress(mod, "TfLiteInterpreterCreate");
            fn_interp_delete = (pfn_TfLiteInterpreterDelete)GetProcAddress(mod, "TfLiteInterpreterDelete");
            fn_alloc = (pfn_TfLiteInterpreterAllocateTensors)GetProcAddress(mod, "TfLiteInterpreterAllocateTensors");
            fn_get_in = (pfn_TfLiteInterpreterGetInputTensor)GetProcAddress(mod, "TfLiteInterpreterGetInputTensor");
            fn_get_out = (pfn_TfLiteInterpreterGetOutputTensor)GetProcAddress(mod, "TfLiteInterpreterGetOutputTensor");
            fn_copy_in = (pfn_TfLiteTensorCopyFromBuffer)GetProcAddress(mod, "TfLiteTensorCopyFromBuffer");
            fn_copy_out = (pfn_TfLiteTensorCopyToBuffer)GetProcAddress(mod, "TfLiteTensorCopyToBuffer");
            fn_invoke = (pfn_TfLiteInterpreterInvoke)GetProcAddress(mod, "TfLiteInterpreterInvoke");
            tfl_ok = fn_model_create && fn_model_delete && fn_opts_create &&
                     fn_opts_delete && fn_opts_threads && fn_interp_create &&
                     fn_interp_delete && fn_alloc && fn_get_in && fn_get_out &&
                     fn_copy_in && fn_copy_out && fn_invoke;
        }
        g_once_init_leave(&init_once, 1);
    }
    if (!tfl_ok) {
        return false;
    }

    void *model = fn_model_create(model_buf, model_len);
    if (!model) {
        return false;
    }
    void *opts = fn_opts_create();
    if (!opts) {
        fn_model_delete(model);
        return false;
    }
    fn_opts_threads(opts, (num_threads > 0 && num_threads <= 16) ? (int32_t)num_threads : 4);
    void *interp = fn_interp_create(model, opts);
    fn_opts_delete(opts);
    if (!interp) {
        fn_model_delete(model);
        return false;
    }

    bool ok = false;
    if (fn_alloc(interp) == 0) {
        void *in_t = fn_get_in(interp, 0);
        const void *out_t = fn_get_out(interp, 0);
        if (in_t && out_t &&
            fn_copy_in(in_t, in_buf, in_len) == 0 &&
            fn_invoke(interp) == 0 &&
            fn_copy_out(out_t, out_buf, out_len) == 0) {
            ok = true;
        }
    }
    fn_interp_delete(interp);
    fn_model_delete(model);
    return ok;
}
#endif

void HELPER(arm64_hle_call)(CPUARMState *env, uint32_t mmu_idx)
{
    uint64_t op = env->xregs[8];
    uint8_t *dst_p[HLE_MAX_PAGES + 1];
    uint8_t *src_p[HLE_MAX_PAGES + 1];
    uint32_t nd = 0, ns = 0;

    switch (op) {
    case 1: /* memcpy(dst=x0, src=x1, len=x2) */
    case 2: /* memmove(dst=x0, src=x1, len=x2) */ {
        uint64_t dst = env->xregs[0];
        uint64_t src = env->xregs[1];
        uint64_t len = env->xregs[2];
        if (len == 0) {
            env->xregs[8] = 0;
            return;
        }
        if (op == 1 && ((dst < src && dst + len > src) ||
                        (src < dst && src + len > dst))) {
            env->xregs[8] = 1;
            return;
        }
        if (!hle_resolve_pages(env, dst, len, MMU_DATA_STORE, mmu_idx, dst_p, &nd) ||
            !hle_resolve_pages(env, src, len, MMU_DATA_LOAD, mmu_idx, src_p, &ns)) {
            env->xregs[8] = 1;
            return;
        }
        if (dst == src) {
            env->xregs[8] = 0;
            return;
        }
        if (dst > src && dst < src + len) {
            /* Backward copy */
            uint64_t rem = len;
            while (rem > 0) {
                uint64_t d_pos = dst + rem - 1;
                uint64_t s_pos = src + rem - 1;
                uint32_t d_off = (uint32_t)(d_pos & ~TARGET_PAGE_MASK);
                uint32_t s_off = (uint32_t)(s_pos & ~TARGET_PAGE_MASK);
                uint64_t chunk = d_off + 1;
                if ((uint64_t)(s_off + 1) < chunk) chunk = s_off + 1;
                if (rem < chunk) chunk = rem;
                uint32_t di = (uint32_t)(((d_pos & TARGET_PAGE_MASK) - (dst & TARGET_PAGE_MASK)) >> TARGET_PAGE_BITS);
                uint32_t si = (uint32_t)(((s_pos & TARGET_PAGE_MASK) - (src & TARGET_PAGE_MASK)) >> TARGET_PAGE_BITS);
                memmove(dst_p[di] + d_off + 1 - chunk,
                        src_p[si] + s_off + 1 - chunk, (size_t)chunk);
                rem -= chunk;
            }
        } else {
            /* Forward copy */
            uint64_t off = 0;
            while (off < len) {
                uint64_t d_pos = dst + off;
                uint64_t s_pos = src + off;
                uint32_t d_off = (uint32_t)(d_pos & ~TARGET_PAGE_MASK);
                uint32_t s_off = (uint32_t)(s_pos & ~TARGET_PAGE_MASK);
                uint64_t chunk = TARGET_PAGE_SIZE - d_off;
                if ((uint64_t)(TARGET_PAGE_SIZE - s_off) < chunk) chunk = TARGET_PAGE_SIZE - s_off;
                if (len - off < chunk) chunk = len - off;
                uint32_t di = (uint32_t)(((d_pos & TARGET_PAGE_MASK) - (dst & TARGET_PAGE_MASK)) >> TARGET_PAGE_BITS);
                uint32_t si = (uint32_t)(((s_pos & TARGET_PAGE_MASK) - (src & TARGET_PAGE_MASK)) >> TARGET_PAGE_BITS);
                memcpy(dst_p[di] + d_off, src_p[si] + s_off, (size_t)chunk);
                off += chunk;
            }
        }
        env->xregs[0] = dst;
        env->xregs[8] = 0;
        return;
    }
    case 3: /* memset(dst=x0, c=x1, len=x2) */ {
        uint64_t dst = env->xregs[0];
        int c = (int)(env->xregs[1] & 0xff);
        uint64_t len = env->xregs[2];
        if (len == 0) {
            env->xregs[8] = 0;
            return;
        }
        if (!hle_resolve_pages(env, dst, len, MMU_DATA_STORE, mmu_idx, dst_p, &nd)) {
            env->xregs[8] = 1;
            return;
        }
        uint64_t off = 0;
        while (off < len) {
            uint64_t d_pos = dst + off;
            uint32_t d_off = (uint32_t)(d_pos & ~TARGET_PAGE_MASK);
            uint64_t chunk = TARGET_PAGE_SIZE - d_off;
            if (len - off < chunk) chunk = len - off;
            uint32_t di = (uint32_t)(((d_pos & TARGET_PAGE_MASK) - (dst & TARGET_PAGE_MASK)) >> TARGET_PAGE_BITS);
            memset(dst_p[di] + d_off, c, (size_t)chunk);
            off += chunk;
        }
        env->xregs[0] = dst;
        env->xregs[8] = 0;
        return;
    }
    case 4: /* strlen(s=x0) */ {
        uint64_t s = env->xregs[0];
        if ((s >> 56) != 0) {
            env->xregs[8] = 1;
            return;
        }
        uint64_t total = 0;
        while (total < HLE_MAX_BYTES) {
            uint64_t cur = s + total;
            uint32_t p_off = (uint32_t)(cur & ~TARGET_PAGE_MASK);
            uint32_t rem = TARGET_PAGE_SIZE - p_off;
            uint8_t *h = (uint8_t *)tlb_vaddr_to_host(env, cur & TARGET_PAGE_MASK,
                                                      MMU_DATA_LOAD, (int)mmu_idx);
            if (!h) {
                env->xregs[8] = 1;
                return;
            }
            const uint8_t *z = (const uint8_t *)memchr(h + p_off, 0, rem);
            if (z) {
                env->xregs[0] = total + (uint64_t)(z - (h + p_off));
                env->xregs[8] = 0;
                return;
            }
            total += rem;
        }
        env->xregs[8] = 1;
        return;
    }
    case 5: /* memcmp(s1=x0, s2=x1, len=x2) */ {
        uint64_t s1 = env->xregs[0];
        uint64_t s2 = env->xregs[1];
        uint64_t len = env->xregs[2];
        if (len == 0 || s1 == s2) {
            env->xregs[0] = 0;
            env->xregs[8] = 0;
            return;
        }
        if (!hle_resolve_pages(env, s1, len, MMU_DATA_LOAD, mmu_idx, dst_p, &nd) ||
            !hle_resolve_pages(env, s2, len, MMU_DATA_LOAD, mmu_idx, src_p, &ns)) {
            env->xregs[8] = 1;
            return;
        }
        uint64_t off = 0;
        while (off < len) {
            uint64_t p1 = s1 + off;
            uint64_t p2 = s2 + off;
            uint32_t o1 = (uint32_t)(p1 & ~TARGET_PAGE_MASK);
            uint32_t o2 = (uint32_t)(p2 & ~TARGET_PAGE_MASK);
            uint64_t chunk = TARGET_PAGE_SIZE - o1;
            if ((uint64_t)(TARGET_PAGE_SIZE - o2) < chunk) chunk = TARGET_PAGE_SIZE - o2;
            if (len - off < chunk) chunk = len - off;
            uint32_t i1 = (uint32_t)(((p1 & TARGET_PAGE_MASK) - (s1 & TARGET_PAGE_MASK)) >> TARGET_PAGE_BITS);
            uint32_t i2 = (uint32_t)(((p2 & TARGET_PAGE_MASK) - (s2 & TARGET_PAGE_MASK)) >> TARGET_PAGE_BITS);
            int r = memcmp(dst_p[i1] + o1, src_p[i2] + o2, (size_t)chunk);
            if (r != 0) {
                env->xregs[0] = (uint64_t)(int64_t)r;
                env->xregs[8] = 0;
                return;
            }
            off += chunk;
        }
        env->xregs[0] = 0;
        env->xregs[8] = 0;
        return;
    }
    case 6: /* strcmp(s1=x0, s2=x1) */ {
        uint64_t s1 = env->xregs[0];
        uint64_t s2 = env->xregs[1];
        if (s1 == s2) {
            env->xregs[0] = 0;
            env->xregs[8] = 0;
            return;
        }
        if ((s1 >> 56) != 0 || (s2 >> 56) != 0) {
            env->xregs[8] = 1;
            return;
        }
        uint64_t off = 0;
        while (off < HLE_MAX_BYTES) {
            uint64_t p1 = s1 + off;
            uint64_t p2 = s2 + off;
            uint32_t o1 = (uint32_t)(p1 & ~TARGET_PAGE_MASK);
            uint32_t o2 = (uint32_t)(p2 & ~TARGET_PAGE_MASK);
            uint32_t chunk = TARGET_PAGE_SIZE - o1;
            if ((TARGET_PAGE_SIZE - o2) < chunk) chunk = TARGET_PAGE_SIZE - o2;
            uint8_t *h1 = (uint8_t *)tlb_vaddr_to_host(env, p1 & TARGET_PAGE_MASK,
                                                       MMU_DATA_LOAD, (int)mmu_idx);
            uint8_t *h2 = (uint8_t *)tlb_vaddr_to_host(env, p2 & TARGET_PAGE_MASK,
                                                       MMU_DATA_LOAD, (int)mmu_idx);
            if (!h1 || !h2) {
                env->xregs[8] = 1;
                return;
            }
            const uint8_t *b1 = h1 + o1;
            const uint8_t *b2 = h2 + o2;
            for (uint32_t i = 0; i < chunk; i++) {
                uint8_t c1 = b1[i];
                uint8_t c2 = b2[i];
                if (c1 != c2 || c1 == 0) {
                    env->xregs[0] = (uint64_t)(int64_t)((int)c1 - (int)c2);
                    env->xregs[8] = 0;
                    return;
                }
            }
            off += chunk;
        }
        env->xregs[8] = 1;
        return;
    }
    case 7: /* uncompress(dst=x0, dstLen=x1, src=x2, srcLen=x3) -> x0=zret, x1=written */ {
        uint64_t dst = env->xregs[0];
        uint64_t dst_len = env->xregs[1];
        uint64_t src = env->xregs[2];
        uint64_t src_len = env->xregs[3];
        if (!hle_resolve_pages(env, dst, dst_len, MMU_DATA_STORE, mmu_idx, dst_p, &nd) ||
            !hle_resolve_pages(env, src, src_len, MMU_DATA_LOAD, mmu_idx, src_p, &ns)) {
            env->xregs[8] = 1;
            return;
        }
        z_stream zs;
        memset(&zs, 0, sizeof(zs));
        int zret = inflateInit(&zs);
        if (zret != Z_OK) {
            env->xregs[0] = (uint64_t)(int64_t)zret;
            env->xregs[1] = 0;
            env->xregs[8] = 0;
            return;
        }
        uint64_t in_off = 0, out_off = 0;
        while (true) {
            uint64_t s_pos = src + in_off;
            uint64_t d_pos = dst + out_off;
            uint32_t s_pg_off = (uint32_t)(s_pos & ~TARGET_PAGE_MASK);
            uint32_t d_pg_off = (uint32_t)(d_pos & ~TARGET_PAGE_MASK);
            uInt s_chunk = (in_off < src_len) ? (uInt)MIN(src_len - in_off, (uint64_t)(TARGET_PAGE_SIZE - s_pg_off)) : 0;
            uInt d_chunk = (out_off < dst_len) ? (uInt)MIN(dst_len - out_off, (uint64_t)(TARGET_PAGE_SIZE - d_pg_off)) : 0;
            uint32_t si = (in_off < src_len) ? (uint32_t)(((s_pos & TARGET_PAGE_MASK) - (src & TARGET_PAGE_MASK)) >> TARGET_PAGE_BITS) : 0;
            uint32_t di = (out_off < dst_len) ? (uint32_t)(((d_pos & TARGET_PAGE_MASK) - (dst & TARGET_PAGE_MASK)) >> TARGET_PAGE_BITS) : 0;
            zs.next_in = s_chunk ? (Bytef *)(src_p[si] + s_pg_off) : Z_NULL;
            zs.avail_in = s_chunk;
            zs.next_out = d_chunk ? (Bytef *)(dst_p[di] + d_pg_off) : Z_NULL;
            zs.avail_out = d_chunk;
            zret = inflate(&zs, Z_FINISH);
            in_off += (s_chunk - zs.avail_in);
            out_off += (d_chunk - zs.avail_out);
            if (zret == Z_STREAM_END) {
                zret = Z_OK;
                break;
            }
            if (zret == Z_OK || zret == Z_BUF_ERROR) {
                if (in_off >= src_len && out_off >= dst_len) {
                    zret = Z_BUF_ERROR;
                    break;
                }
                if (zs.avail_out == 0 && out_off >= dst_len) {
                    zret = Z_BUF_ERROR;
                    break;
                }
                if (zs.avail_in == 0 && in_off >= src_len && zret == Z_BUF_ERROR) {
                    zret = Z_DATA_ERROR;
                    break;
                }
                continue;
            }
            break;
        }
        inflateEnd(&zs);
        env->xregs[0] = (uint64_t)(int64_t)zret;
        env->xregs[1] = out_off;
        env->xregs[8] = 0;
        return;
    }
    case 8: /* hle_inflate_init2(windowBits=x0) -> x0=handle */ {
        int wb = (int)(int64_t)env->xregs[0];
        hle_z_ensure_init();
        int idx = -1;
        qemu_mutex_lock(&hle_z_lock);
        for (int i = 0; i < HLE_Z_SLOTS; i++) {
            if (!hle_z_slots[i].in_use) {
                memset(&hle_z_slots[i].strm, 0, sizeof(z_stream));
                if (inflateInit2(&hle_z_slots[i].strm, wb) == Z_OK) {
                    hle_z_slots[i].in_use = true;
                    idx = i;
                }
                break;
            }
        }
        qemu_mutex_unlock(&hle_z_lock);
        if (idx < 0) {
            env->xregs[8] = 1;
            return;
        }
        env->xregs[0] = HLE_Z_MAGIC | (uint64_t)idx;
        env->xregs[8] = 0;
        return;
    }
    case 9: /* hle_inflate(handle=x0, in=x1, in_len=x2, out=x3, out_len=x4, flush=x5) -> x0=in_used, x1=out_used, x2=zret */ {
        uint64_t h = env->xregs[0];
        if ((h & 0xFFFF000000000000ULL) != HLE_Z_MAGIC) {
            env->xregs[8] = 1;
            return;
        }
        uint32_t idx = (uint32_t)(h & 0xFFFFFFFFULL);
        if (idx >= HLE_Z_SLOTS) {
            env->xregs[8] = 1;
            return;
        }
        uint64_t in_addr = env->xregs[1];
        uint64_t in_len = env->xregs[2];
        uint64_t out_addr = env->xregs[3];
        uint64_t out_len = env->xregs[4];
        int flush = (int)(int64_t)env->xregs[5];
        if ((in_addr >> 56) != 0 || (out_addr >> 56) != 0) {
            env->xregs[8] = 1;
            return;
        }
        hle_z_ensure_init();
        qemu_mutex_lock(&hle_z_lock);
        if (!hle_z_slots[idx].in_use) {
            qemu_mutex_unlock(&hle_z_lock);
            env->xregs[8] = 1;
            return;
        }
        z_stream *zs = &hle_z_slots[idx].strm;
        uint64_t in_off = 0, out_off = 0;
        int zret = Z_OK;
        bool ok = hle_z_run_stream(env, mmu_idx, zs, false, in_addr, in_len,
                                   out_addr, out_len, flush,
                                   &in_off, &out_off, &zret);
        uLong adler_val = zs->adler;
        qemu_mutex_unlock(&hle_z_lock);
        if (!ok) {
            env->xregs[8] = 1;
            return;
        }
        env->xregs[0] = in_off;
        env->xregs[1] = out_off;
        env->xregs[2] = (uint64_t)(int64_t)zret;
        env->xregs[3] = (uint64_t)adler_val;
        env->xregs[8] = 0;
        return;
    }
    case 10: /* hle_inflate_end(handle=x0) -> x0=zret */ {
        uint64_t h = env->xregs[0];
        if ((h & 0xFFFF000000000000ULL) != HLE_Z_MAGIC) {
            env->xregs[8] = 1;
            return;
        }
        uint32_t idx = (uint32_t)(h & 0xFFFFFFFFULL);
        if (idx >= HLE_Z_SLOTS) {
            env->xregs[8] = 1;
            return;
        }
        hle_z_ensure_init();
        qemu_mutex_lock(&hle_z_lock);
        int zret = Z_STREAM_ERROR;
        if (hle_z_slots[idx].in_use) {
            zret = inflateEnd(&hle_z_slots[idx].strm);
            hle_z_slots[idx].in_use = false;
        }
        qemu_mutex_unlock(&hle_z_lock);
        env->xregs[0] = (uint64_t)(int64_t)zret;
        env->xregs[8] = 0;
        return;
    }
    case 11: /* hle_inflate_reset2(handle=x0, wb=x1, has_wb=x2) -> x0=zret */ {
        uint64_t h = env->xregs[0];
        if ((h & 0xFFFF000000000000ULL) != HLE_Z_MAGIC) {
            env->xregs[8] = 1;
            return;
        }
        uint32_t idx = (uint32_t)(h & 0xFFFFFFFFULL);
        if (idx >= HLE_Z_SLOTS) {
            env->xregs[8] = 1;
            return;
        }
        int wb = (int)(int64_t)env->xregs[1];
        int has_wb = (int)env->xregs[2];
        hle_z_ensure_init();
        qemu_mutex_lock(&hle_z_lock);
        int zret = Z_STREAM_ERROR;
        if (hle_z_slots[idx].in_use) {
            zret = has_wb ? inflateReset2(&hle_z_slots[idx].strm, wb)
                          : inflateReset(&hle_z_slots[idx].strm);
        }
        qemu_mutex_unlock(&hle_z_lock);
        env->xregs[0] = (uint64_t)(int64_t)zret;
        env->xregs[8] = 0;
        return;
    }
    case 12: /* crc32(crc=x0, buf=x1, len=x2) -> x0=crc */
    case 13: /* adler32(adler=x0, buf=x1, len=x2) -> x0=adler */ {
        uLong val = (uLong)env->xregs[0];
        uint64_t buf = env->xregs[1];
        uint64_t len = env->xregs[2];
        if (buf == 0 || len == 0) {
            env->xregs[0] = (uint64_t)(op == 12 ? crc32(val, Z_NULL, 0) : adler32(val, Z_NULL, 0));
            env->xregs[8] = 0;
            return;
        }
        if (!hle_resolve_pages(env, buf, len, MMU_DATA_LOAD, mmu_idx, src_p, &ns)) {
            env->xregs[8] = 1;
            return;
        }
        uint64_t off = 0;
        while (off < len) {
            uint64_t pos = buf + off;
            uint32_t pg_off = (uint32_t)(pos & ~TARGET_PAGE_MASK);
            uInt chunk = (uInt)MIN(len - off, (uint64_t)(TARGET_PAGE_SIZE - pg_off));
            uint32_t si = (uint32_t)(((pos & TARGET_PAGE_MASK) - (buf & TARGET_PAGE_MASK)) >> TARGET_PAGE_BITS);
            val = (op == 12) ? crc32(val, src_p[si] + pg_off, chunk)
                             : adler32(val, src_p[si] + pg_off, chunk);
            off += chunk;
        }
        env->xregs[0] = (uint64_t)val;
        env->xregs[8] = 0;
        return;
    }
#ifdef CONFIG_VNC_JPEG
    case 14: /* hle_jpeg_start(jpg_buf=x0, jpg_len=x1, cfg_ptr=x2) */
    case 15: /* hle_jpeg_read_scanlines(handle=x0, scanlines=x1, max_lines=x2) */
    case 16: /* hle_jpeg_skip_scanlines(handle=x0, num_lines=x1) */
    case 17: /* hle_jpeg_crop_scanline(handle=x0, xoffset=x1, width=x2) */
    case 18: /* hle_jpeg_destroy(handle=x0) */
        hle_jpeg_dispatch(env, mmu_idx, op);
        return;
#endif
    case 19: /* hle_deflate_init2(level=x0, method=x1, wb=x2, mem=x3, strat=x4) -> x0=handle */ {
        int level = (int)(int64_t)env->xregs[0];
        int method = (int)(int64_t)env->xregs[1];
        int wb = (int)(int64_t)env->xregs[2];
        int mem = (int)(int64_t)env->xregs[3];
        int strat = (int)(int64_t)env->xregs[4];
        hle_z_ensure_init();
        int idx = -1;
        qemu_mutex_lock(&hle_zdef_lock);
        for (int i = 0; i < HLE_ZDEF_SLOTS; i++) {
            if (!hle_zdef_slots[i].in_use) {
                memset(&hle_zdef_slots[i].strm, 0, sizeof(z_stream));
                if (deflateInit2(&hle_zdef_slots[i].strm, level, method, wb, mem, strat) == Z_OK) {
                    hle_zdef_slots[i].in_use = true;
                    idx = i;
                }
                break;
            }
        }
        qemu_mutex_unlock(&hle_zdef_lock);
        if (idx < 0) {
            env->xregs[8] = 1;
            return;
        }
        env->xregs[0] = HLE_ZDEF_MAGIC | (uint64_t)idx;
        env->xregs[8] = 0;
        return;
    }
    case 20: /* hle_deflate(handle=x0, in=x1, in_len=x2, out=x3, out_len=x4, flush=x5) */ {
        uint64_t h = env->xregs[0];
        if ((h & 0xFFFF000000000000ULL) != HLE_ZDEF_MAGIC) {
            env->xregs[8] = 1;
            return;
        }
        uint32_t idx = (uint32_t)(h & 0xFFFFFFFFULL);
        if (idx >= HLE_ZDEF_SLOTS) {
            env->xregs[8] = 1;
            return;
        }
        uint64_t in_addr = env->xregs[1];
        uint64_t in_len = env->xregs[2];
        uint64_t out_addr = env->xregs[3];
        uint64_t out_len = env->xregs[4];
        int flush = (int)(int64_t)env->xregs[5];
        if ((in_addr >> 56) != 0 || (out_addr >> 56) != 0) {
            env->xregs[8] = 1;
            return;
        }
        hle_z_ensure_init();
        qemu_mutex_lock(&hle_zdef_lock);
        if (!hle_zdef_slots[idx].in_use) {
            qemu_mutex_unlock(&hle_zdef_lock);
            env->xregs[8] = 1;
            return;
        }
        z_stream *zs = &hle_zdef_slots[idx].strm;
        uint64_t in_off = 0, out_off = 0;
        int zret = Z_OK;
        bool ok = hle_z_run_stream(env, mmu_idx, zs, true, in_addr, in_len,
                                   out_addr, out_len, flush,
                                   &in_off, &out_off, &zret);
        uLong adler_val = zs->adler;
        qemu_mutex_unlock(&hle_zdef_lock);
        if (!ok) {
            env->xregs[8] = 1;
            return;
        }
        env->xregs[0] = in_off;
        env->xregs[1] = out_off;
        env->xregs[2] = (uint64_t)(int64_t)zret;
        env->xregs[3] = (uint64_t)adler_val;
        env->xregs[8] = 0;
        return;
    }
    case 21: /* hle_deflate_end(handle=x0) -> x0=zret */ {
        uint64_t h = env->xregs[0];
        if ((h & 0xFFFF000000000000ULL) != HLE_ZDEF_MAGIC) {
            env->xregs[8] = 1;
            return;
        }
        uint32_t idx = (uint32_t)(h & 0xFFFFFFFFULL);
        if (idx >= HLE_ZDEF_SLOTS) {
            env->xregs[8] = 1;
            return;
        }
        hle_z_ensure_init();
        qemu_mutex_lock(&hle_zdef_lock);
        int zret = Z_STREAM_ERROR;
        if (hle_zdef_slots[idx].in_use) {
            zret = deflateEnd(&hle_zdef_slots[idx].strm);
            hle_zdef_slots[idx].in_use = false;
        }
        qemu_mutex_unlock(&hle_zdef_lock);
        env->xregs[0] = (uint64_t)(int64_t)zret;
        env->xregs[8] = 0;
        return;
    }
    case 22: /* hle_deflate_reset(handle=x0) -> x0=zret */ {
        uint64_t h = env->xregs[0];
        if ((h & 0xFFFF000000000000ULL) != HLE_ZDEF_MAGIC) {
            env->xregs[8] = 1;
            return;
        }
        uint32_t idx = (uint32_t)(h & 0xFFFFFFFFULL);
        if (idx >= HLE_ZDEF_SLOTS) {
            env->xregs[8] = 1;
            return;
        }
        hle_z_ensure_init();
        qemu_mutex_lock(&hle_zdef_lock);
        int zret = Z_STREAM_ERROR;
        if (hle_zdef_slots[idx].in_use) {
            zret = deflateReset(&hle_zdef_slots[idx].strm);
        }
        qemu_mutex_unlock(&hle_zdef_lock);
        env->xregs[0] = (uint64_t)(int64_t)zret;
        env->xregs[8] = 0;
        return;
    }
    case 23: /* hle_compress2(dst=x0, dstLen=x1, src=x2, srcLen=x3, level=x4) -> x0=zret, x1=written */ {
        uint64_t dst = env->xregs[0];
        uint64_t dst_len = env->xregs[1];
        uint64_t src = env->xregs[2];
        uint64_t src_len = env->xregs[3];
        int level = (int)(int64_t)env->xregs[4];
        if (dst_len == 0 || src_len > HLE_COMP_MAX || dst_len > HLE_COMP_MAX) {
            env->xregs[8] = 1;
            return;
        }
        uint8_t *sbuf = src_len ? g_try_malloc((size_t)src_len) : NULL;
        uint8_t *dbuf = g_try_malloc((size_t)dst_len);
        if ((src_len && !sbuf) || !dbuf) {
            g_free(sbuf);
            g_free(dbuf);
            env->xregs[8] = 1;
            return;
        }
        if (src_len && !hle_copy_from_guest(env, mmu_idx, sbuf, src, src_len)) {
            g_free(sbuf);
            g_free(dbuf);
            env->xregs[8] = 1;
            return;
        }
        uLongf out_len = (uLongf)dst_len;
        int zret = compress2(dbuf, &out_len, sbuf ? sbuf : (const Bytef *)"", (uLong)src_len, level);
        g_free(sbuf);
        if (out_len > 0 && !hle_copy_to_guest(env, mmu_idx, dst, dbuf, (uint64_t)out_len)) {
            g_free(dbuf);
            env->xregs[1] = (uint64_t)out_len;
            env->xregs[8] = 1;
            return;
        }
        g_free(dbuf);
        env->xregs[0] = (uint64_t)(int64_t)zret;
        env->xregs[1] = (uint64_t)out_len;
        env->xregs[8] = 0;
        return;
    }
#ifdef CONFIG_LZ4
    case 24: /* hle_lz4_compress_fast(src=x0, dst=x1, srcSize=x2, dstCap=x3, accel=x4) -> x0=res */
    case 25: /* hle_lz4_decompress_safe(src=x0, dst=x1, compSize=x2, maxOut=x3) -> x0=res */ {
        uint64_t src = env->xregs[0];
        uint64_t dst = env->xregs[1];
        uint64_t s_len = env->xregs[2];
        uint64_t d_cap = env->xregs[3];
        if (s_len == 0 || d_cap == 0 || s_len > HLE_COMP_MAX || d_cap > HLE_COMP_MAX) {
            env->xregs[8] = 1;
            return;
        }
        char *sbuf = g_try_malloc((size_t)s_len);
        char *dbuf = g_try_malloc((size_t)d_cap);
        if (!sbuf || !dbuf || !hle_copy_from_guest(env, mmu_idx, sbuf, src, s_len)) {
            g_free(sbuf);
            g_free(dbuf);
            env->xregs[8] = 1;
            return;
        }
        int res;
        if (op == 24) {
            int accel = (int)(int64_t)env->xregs[4];
            res = LZ4_compress_fast(sbuf, dbuf, (int)s_len, (int)d_cap, accel);
        } else {
            res = LZ4_decompress_safe(sbuf, dbuf, (int)s_len, (int)d_cap);
        }
        g_free(sbuf);
        if (res > 0 && !hle_copy_to_guest(env, mmu_idx, dst, dbuf, (uint64_t)res)) {
            g_free(dbuf);
            env->xregs[1] = (uint64_t)res;
            env->xregs[8] = 1;
            return;
        }
        g_free(dbuf);
        env->xregs[0] = (uint64_t)(int64_t)res;
        env->xregs[1] = (uint64_t)(res > 0 ? res : 0);
        env->xregs[8] = 0;
        return;
    }
#endif
    case 26: /* hle_memchr(s=x0, c=x1, n=x2) -> x0=ptr_or_0 */ {
        uint64_t s = env->xregs[0];
        int c = (int)(env->xregs[1] & 0xff);
        uint64_t len = env->xregs[2];
        if (len == 0) {
            env->xregs[0] = 0;
            env->xregs[8] = 0;
            return;
        }
        if ((s >> 56) != 0 || len > HLE_MAX_BYTES) {
            env->xregs[8] = 1;
            return;
        }
        if (!hle_resolve_pages(env, s, len, MMU_DATA_LOAD, mmu_idx, src_p, &ns)) {
            env->xregs[8] = 1;
            return;
        }
        uint64_t off = 0;
        while (off < len) {
            uint64_t pos = s + off;
            uint32_t pg_off = (uint32_t)(pos & ~TARGET_PAGE_MASK);
            uint64_t chunk = MIN(len - off, (uint64_t)(TARGET_PAGE_SIZE - pg_off));
            uint32_t si = (uint32_t)(((pos & TARGET_PAGE_MASK) - (s & TARGET_PAGE_MASK)) >> TARGET_PAGE_BITS);
            const void *hit = memchr(src_p[si] + pg_off, c, (size_t)chunk);
            if (hit) {
                env->xregs[0] = pos + (uint64_t)((const uint8_t *)hit - (src_p[si] + pg_off));
                env->xregs[8] = 0;
                return;
            }
            off += chunk;
        }
        env->xregs[0] = 0;
        env->xregs[8] = 0;
        return;
    }
    case 27: /* hle_sha1(buf=x0, len=x1, out_20=x2) -> x8=0 on ok */
    case 28: /* hle_sha256(buf=x0, len=x1, out_32=x2) -> x8=0 on ok */ {
        uint64_t src = env->xregs[0];
        uint64_t len = env->xregs[1];
        uint64_t out_addr = env->xregs[2];
        bool is_sha256 = (op == 28);
        gsize digest_len = is_sha256 ? 32 : 20;
        uint8_t digest[32];

        if ((src >> 56) != 0 || (out_addr >> 56) != 0 ||
            len > HLE_COMP_MAX || out_addr == 0) {
            env->xregs[8] = 1;
            return;
        }
        if (!hle_resolve_pages(env, out_addr, digest_len, MMU_DATA_STORE,
                               mmu_idx, dst_p, &nd)) {
            env->xregs[8] = 1;
            return;
        }

        GChecksum *ck = g_checksum_new(is_sha256 ? G_CHECKSUM_SHA256 : G_CHECKSUM_SHA1);
        if (!ck) {
            env->xregs[8] = 1;
            return;
        }

        uint64_t off = 0;
        bool ok = true;
        while (off < len) {
            uint64_t cur = src + off;
            uint32_t pg_off = (uint32_t)(cur & ~TARGET_PAGE_MASK);
            uint64_t chunk = MIN(len - off, (uint64_t)(TARGET_PAGE_SIZE - pg_off));
            void *h_src = tlb_vaddr_to_host(env, cur & TARGET_PAGE_MASK,
                                            MMU_DATA_LOAD, (int)mmu_idx);
            if (!h_src) {
                ok = false;
                break;
            }
            g_checksum_update(ck, (const guchar *)((const uint8_t *)h_src + pg_off),
                              (gssize)chunk);
            off += chunk;
        }

        if (!ok) {
            g_checksum_free(ck);
            env->xregs[8] = 1;
            return;
        }

        g_checksum_get_digest(ck, digest, &digest_len);
        g_checksum_free(ck);

        /* Write digest back to guest (may cross a page boundary). */
        uint64_t woff = 0;
        while (woff < digest_len) {
            uint64_t pos = out_addr + woff;
            uint32_t pg_off = (uint32_t)(pos & ~TARGET_PAGE_MASK);
            uint64_t chunk = MIN(digest_len - woff, (uint64_t)(TARGET_PAGE_SIZE - pg_off));
            uint32_t di = (uint32_t)(((pos & TARGET_PAGE_MASK) - (out_addr & TARGET_PAGE_MASK)) >> TARGET_PAGE_BITS);
            memcpy(dst_p[di] + pg_off, digest + woff, (size_t)chunk);
            woff += chunk;
        }
        env->xregs[0] = out_addr;
        env->xregs[8] = 0;
        return;
    }
    case 29: /* hle_getrandom(buf=x0, len=x1) -> x0=bytes_written, x8=0 on ok */ {
        uint64_t dst = env->xregs[0];
        uint64_t len = env->xregs[1];
        if ((dst >> 56) != 0 || dst == 0 || len == 0 || len > HLE_MAX_BYTES) {
            env->xregs[8] = 1;
            return;
        }
        if (!hle_resolve_pages(env, dst, len, MMU_DATA_STORE,
                               mmu_idx, dst_p, &nd)) {
            env->xregs[8] = 1;
            return;
        }
        uint64_t off = 0;
        while (off < len) {
            uint64_t pos = dst + off;
            uint32_t pg_off = (uint32_t)(pos & ~TARGET_PAGE_MASK);
            uint64_t chunk = MIN(len - off, (uint64_t)(TARGET_PAGE_SIZE - pg_off));
            uint32_t di = (uint32_t)(((pos & TARGET_PAGE_MASK) - (dst & TARGET_PAGE_MASK)) >> TARGET_PAGE_BITS);
            if (qemu_guest_getrandom(dst_p[di] + pg_off, (size_t)chunk, NULL) != 0) {
                env->xregs[8] = 1;
                return;
            }
            off += chunk;
        }
        env->xregs[0] = len;
        env->xregs[8] = 0;
        return;
    }
    case 30: /* hle_aes_gcm_seal(req_ptr=x0) -> x8=0 on ok */
    case 31: /* hle_aes_gcm_open(req_ptr=x0) -> x8=0 on ok */ {
#ifdef _WIN32
        uint64_t req_addr = env->xregs[0];
        HleAesGcmReq req;
        if ((req_addr >> 56) != 0 || req_addr == 0 ||
            !hle_copy_from_guest(env, mmu_idx, (uint8_t *)&req, req_addr, sizeof(req))) {
            env->xregs[8] = 1;
            return;
        }
        if ((req.key_len != 16 && req.key_len != 32) ||
            req.nonce_len != 12 || req.tag_len != 16 ||
            req.in_len > HLE_COMP_MAX || req.aad_len > 65536) {
            env->xregs[8] = 1;
            return;
        }
        uint8_t key[32], nonce[12], tag[16];
        if (!hle_copy_from_guest(env, mmu_idx, key, req.key_addr, req.key_len) ||
            !hle_copy_from_guest(env, mmu_idx, nonce, req.nonce_addr, req.nonce_len)) {
            env->xregs[8] = 1;
            return;
        }
        uint8_t *aad = req.aad_len ? g_malloc((gsize)req.aad_len) : NULL;
        uint8_t *in_buf = req.in_len ? g_malloc((gsize)req.in_len) : NULL;
        uint8_t *out_buf = req.in_len ? g_malloc((gsize)req.in_len) : NULL;
        bool ok = true;
        if (req.aad_len && !hle_copy_from_guest(env, mmu_idx, aad, req.aad_addr, req.aad_len)) {
            ok = false;
        }
        if (ok && req.in_len && !hle_copy_from_guest(env, mmu_idx, in_buf, req.in_addr, req.in_len)) {
            ok = false;
        }
        if (ok && op == 31 && !hle_copy_from_guest(env, mmu_idx, tag, req.tag_addr, req.tag_len)) {
            ok = false;
        }
        if (ok) {
            ok = hle_aes_gcm_cng(op == 30, key, (ULONG)req.key_len,
                                 nonce, (ULONG)req.nonce_len,
                                 aad, (ULONG)req.aad_len,
                                 in_buf, (ULONG)req.in_len,
                                 out_buf, tag, (ULONG)req.tag_len);
        }
        if (ok && req.in_len && !hle_copy_to_guest(env, mmu_idx, req.out_addr, out_buf, req.in_len)) {
            ok = false;
        }
        if (ok && op == 30 && !hle_copy_to_guest(env, mmu_idx, req.tag_addr, tag, req.tag_len)) {
            ok = false;
        }
        g_free(aad);
        g_free(in_buf);
        g_free(out_buf);
        env->xregs[8] = ok ? 0 : 1;
        return;
#else
        env->xregs[8] = 1;
        return;
#endif
    }
    case 32: { /* hle_webp_decode_rgba: x0=in, x1=in_len, x2=out_rgba, x3=out_cap, x4=out_w*, x5=out_h* */
#ifndef _WIN32
        env->xregs[8] = 1;
        return;
#else
        uint64_t in_addr = env->xregs[0];
        uint64_t in_len = env->xregs[1];
        uint64_t out_addr = env->xregs[2];
        uint64_t out_cap = env->xregs[3];
        uint64_t out_w_addr = env->xregs[4];
        uint64_t out_h_addr = env->xregs[5];
        if (in_addr == 0 || in_len == 0 || in_len > 16ULL * 1024ULL * 1024ULL ||
            out_cap > 64ULL * 1024ULL * 1024ULL) {
            env->xregs[8] = 1;
            return;
        }
        uint8_t *in_buf = g_malloc((size_t)in_len);
        if (!hle_copy_from_guest(env, mmu_idx, in_buf, in_addr, (size_t)in_len)) {
            g_free(in_buf);
            env->xregs[8] = 1;
            return;
        }
        uint32_t w = 0, h = 0;
        uint8_t *out_buf = (out_addr != 0 && out_cap > 0) ? g_malloc((size_t)out_cap) : NULL;
        int rc = hle_webp_decode_rgba_win32(in_buf, (size_t)in_len,
                                            out_buf, (size_t)out_cap, &w, &h);
        g_free(in_buf);
        if (rc == 0 || rc == 2) {
            if (out_w_addr != 0 &&
                !hle_copy_to_guest(env, mmu_idx, out_w_addr, &w, sizeof(w))) {
                g_free(out_buf);
                env->xregs[8] = 1;
                return;
            }
            if (out_h_addr != 0 &&
                !hle_copy_to_guest(env, mmu_idx, out_h_addr, &h, sizeof(h))) {
                g_free(out_buf);
                env->xregs[8] = 1;
                return;
            }
        }
        if (rc == 0) {
            size_t out_bytes = (size_t)w * (size_t)h * 4U;
            if (!out_buf ||
                !hle_copy_to_guest(env, mmu_idx, out_addr, out_buf, out_bytes)) {
                g_free(out_buf);
                env->xregs[8] = 1;
                return;
            }
        }
        g_free(out_buf);
        env->xregs[8] = (uint64_t)rc;
        return;
#endif
    }
    case 33: { /* hle_png_decode_rgba: x0=in, x1=in_len, x2=out_rgba, x3=out_cap, x4=out_w*, x5=out_h* */
#ifndef _WIN32
        env->xregs[8] = 1;
        return;
#else
        uint64_t in_addr = env->xregs[0];
        uint64_t in_len = env->xregs[1];
        uint64_t out_addr = env->xregs[2];
        uint64_t out_cap = env->xregs[3];
        uint64_t out_w_addr = env->xregs[4];
        uint64_t out_h_addr = env->xregs[5];
        if (in_addr == 0 || in_len == 0 || in_len > 16ULL * 1024ULL * 1024ULL ||
            out_cap > 64ULL * 1024ULL * 1024ULL) {
            env->xregs[8] = 1;
            return;
        }
        uint8_t *in_buf = g_malloc((size_t)in_len);
        if (!hle_copy_from_guest(env, mmu_idx, in_buf, in_addr, (size_t)in_len)) {
            g_free(in_buf);
            env->xregs[8] = 1;
            return;
        }
        uint32_t w = 0, h = 0;
        uint8_t *out_buf = (out_addr != 0 && out_cap > 0) ? g_malloc((size_t)out_cap) : NULL;
        int rc = hle_png_decode_rgba_win32(in_buf, (size_t)in_len,
                                           out_buf, (size_t)out_cap, &w, &h);
        g_free(in_buf);
        if (rc == 0 || rc == 2) {
            if (out_w_addr != 0 &&
                !hle_copy_to_guest(env, mmu_idx, out_w_addr, &w, sizeof(w))) {
                g_free(out_buf);
                env->xregs[8] = 1;
                return;
            }
            if (out_h_addr != 0 &&
                !hle_copy_to_guest(env, mmu_idx, out_h_addr, &h, sizeof(h))) {
                g_free(out_buf);
                env->xregs[8] = 1;
                return;
            }
        }
        if (rc == 0) {
            size_t out_bytes = (size_t)w * (size_t)h * 4U;
            if (!out_buf ||
                !hle_copy_to_guest(env, mmu_idx, out_addr, out_buf, out_bytes)) {
                g_free(out_buf);
                env->xregs[8] = 1;
                return;
            }
        }
        g_free(out_buf);
        env->xregs[8] = (uint64_t)rc;
        return;
#endif
    }
    case 34: { /* hle_audio_decode_batch (linear PCM resampler): x0=HleAudioResampleReq* */
#ifndef _WIN32
        env->xregs[8] = 1;
        return;
#else
        uint64_t req_addr = env->xregs[0];
        if (req_addr == 0) {
            env->xregs[8] = 1;
            return;
        }
        HleAudioResampleReq req;
        if (!hle_copy_from_guest(env, mmu_idx, &req, req_addr, sizeof(req))) {
            env->xregs[8] = 1;
            return;
        }
        if (req.in_addr == 0 || req.out_addr == 0 ||
            req.in_frames == 0 || req.out_frames == 0 ||
            req.in_frames > (1U << 20) || req.out_frames > (1U << 20) ||
            req.channels == 0 || req.channels > 8 ||
            req.format > 1) {
            env->xregs[8] = 1;
            return;
        }
        size_t elem_size = (req.format == 0) ? sizeof(int16_t) : sizeof(float);
        size_t in_bytes = (size_t)req.in_frames * req.channels * elem_size;
        size_t out_bytes = (size_t)req.out_frames * req.channels * elem_size;
        if (in_bytes > 16ULL * 1024ULL * 1024ULL ||
            out_bytes > 16ULL * 1024ULL * 1024ULL) {
            env->xregs[8] = 1;
            return;
        }
        uint8_t *in_buf = g_malloc(in_bytes);
        uint8_t *out_buf = g_malloc(out_bytes);
        if (!hle_copy_from_guest(env, mmu_idx, in_buf, req.in_addr, in_bytes)) {
            g_free(in_buf);
            g_free(out_buf);
            env->xregs[8] = 1;
            return;
        }
        bool ok = (req.format == 0)
            ? hle_audio_resample_s16((const int16_t *)in_buf, req.in_frames,
                                     (int16_t *)out_buf, req.out_frames, req.channels)
            : hle_audio_resample_f32((const float *)in_buf, req.in_frames,
                                     (float *)out_buf, req.out_frames, req.channels);
        if (ok) {
            ok = hle_copy_to_guest(env, mmu_idx, req.out_addr, out_buf, out_bytes);
        }
        g_free(in_buf);
        g_free(out_buf);
        env->xregs[8] = ok ? 0 : 1;
        return;
#endif
    }
    case 35: { /* hle_tflite_invoke: x0=HleTfliteInvokeReq* */
#ifndef _WIN32
        env->xregs[8] = 1;
        return;
#else
        uint64_t req_addr = env->xregs[0];
        if (req_addr == 0) {
            env->xregs[8] = 1;
            return;
        }
        HleTfliteInvokeReq req;
        if (!hle_copy_from_guest(env, mmu_idx, &req, req_addr, sizeof(req))) {
            env->xregs[8] = 1;
            return;
        }
        if (req.model_addr == 0 || req.model_len == 0 || req.model_len > 64ULL * 1024ULL * 1024ULL ||
            req.input_addr == 0 || req.input_len == 0 || req.input_len > 32ULL * 1024ULL * 1024ULL ||
            req.output_addr == 0 || req.output_len == 0 || req.output_len > 32ULL * 1024ULL * 1024ULL) {
            env->xregs[8] = 1;
            return;
        }
        uint8_t *model_buf = g_malloc((size_t)req.model_len);
        uint8_t *in_buf = g_malloc((size_t)req.input_len);
        uint8_t *out_buf = g_malloc((size_t)req.output_len);
        bool ok = hle_copy_from_guest(env, mmu_idx, model_buf, req.model_addr, (size_t)req.model_len) &&
                  hle_copy_from_guest(env, mmu_idx, in_buf, req.input_addr, (size_t)req.input_len) &&
                  hle_tflite_invoke_win32(model_buf, (size_t)req.model_len,
                                          in_buf, (size_t)req.input_len,
                                          out_buf, (size_t)req.output_len,
                                          req.num_threads) &&
                  hle_copy_to_guest(env, mmu_idx, req.output_addr, out_buf, (size_t)req.output_len);
        g_free(model_buf);
        g_free(in_buf);
        g_free(out_buf);
        env->xregs[8] = ok ? 0 : 1;
        return;
#endif
    }
    default:
        env->xregs[8] = 1;
        return;
    }
}
