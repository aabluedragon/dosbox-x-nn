/*
 *  WebAssembly backend for the recompiling core, second stage: regions.
 *
 *  risc_wasm.h turns every basic block into a WebAssembly function of its own.
 *  That is quick to do and right for code that runs a few times, but a hot
 *  loop then jumps from module to module every few instructions, and all of
 *  the guest's registers live in memory, because no value survives a jump.
 *
 *  A block that keeps running is therefore compiled once more, together with
 *  the blocks it leads to, as one function (a "region"):
 *
 *    - The jumps between its blocks are WebAssembly loops, ifs and branches
 *      (dominator tree translation, Ramsey 2022, "Beyond Relooper"). A called
 *      routine is taken in at each place that calls it, so its return is a
 *      compare with the address the call left on the stack.
 *    - The guest's registers, the lazy flags and the cycle counter are locals,
 *      which the browser's optimiser keeps in machine registers. They go back
 *      to memory where the region is left, and around helpers that use them.
 *    - Branches that are hardly ever taken are marked as such for the optimiser.
 *    - What stays the same while the region runs (cs:eip at every point, the
 *      segment bases, the stack size) is a constant; the entry checks it.
 *
 *  The guest cannot tell the difference: the cycle check at every block's
 *  start, the order of memory accesses and the state at every exit are those
 *  of the single blocks. Only the first block's code address leads into a
 *  region (its cache.xstart); every block keeps its own function, used when it
 *  is entered from elsewhere. When one of a region's blocks is cleared
 *  (self-modifying code, code pages given back) the region is taken out of use
 *  at once, and if it is running it stops at the next block.
 *
 *  This program is free software; you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License as published by
 *  the Free Software Foundation; either version 2 of the License, or
 *  (at your option) any later version.
 */

#include <algorithm>
#include <unordered_map>

/* limits; Module.__drcTune can set others, to compare them */
static struct {
    uint32_t heat;         /* how often a block runs before it is compiled into a region */
    uint32_t cold_div;     /* a block that ran less than this share of the first is left out */
    uint32_t max_blocks;
    uint32_t max_recs;
    uint32_t max_depth;    /* calls taken in inside each other */
    uint32_t max_callee;   /* blocks of one such call */
    uint32_t max_grow;     /* times a region is made again with a block it left out */
    uint32_t small;        /* a region of up to this many blocks may be repeated inside others */
    uint32_t hint;         /* ask the browser to compile a region with its optimiser at once */
    uint32_t rare;         /* tell it which branches are hardly ever taken */
    uint32_t fpu;          /* floating point without its helpers (region_fpu_wasm.h) */
} rgn_tune = { 4000, 16, 64, 3000, 3, 12, 2, 6, 1, 1, 1 };
#define RGN_NEVER       0x40000000u

/* the floating point unit when a region was made (region_fpu_wasm.h) */
struct RgnFpuEntry {
    uint8_t top, valid;           /* the stack's top, and which registers are in use */
    uint16_t cw;
    bool inexact;                 /* PE is set, and stays so */
    bool rc;                      /* always entered with this rounding mode */
    bool ok;
};

struct DrcRegion {
    uint32_t dead;                /* first: generated code passes its address */
    CacheBlockDynRec* seed;
    uint32_t eip;                 /* of the seed */
    uint32_t slot;                /* table index of the function */
    uint32_t blocks;              /* block copies in it */
    uint32_t grown;
    uint32_t parked;              /* members that are put aside; dead meanwhile */
    RgnFpuEntry fpu;
    uint32_t fpu_regs;            /* the registers it has in locals */
    uint32_t fpu_bad;             /* times it found the unit otherwise, or was left for that */
    double fpu_since;
    uint32_t map_gen;             /* with paging: the mapping (drc_dispatch_gen) its pages were last looked at in */
    std::vector<std::pair<uint32_t,CacheBlockDynRec*>> pages;    /* and which: linear page, a block that has to be on it */
    std::vector<CacheBlockDynRec*> members;
    std::vector<uint32_t*> tables; /* the addresses its switches go to */
    void FreeTables() { for (uint32_t* t : tables) free(t); tables.clear(); }
    ~DrcRegion() { FreeTables(); }
};

/* off with Module.__drcNoRegions, for comparisons */
EM_JS(int, drc_regions_wanted, (), { return Module.__drcNoRegions ? 0 : 1; });
EM_JS(void, drc_note_region, (int blocks, int bytes, double ms), {
    const r = Module.__drcRegions || (Module.__drcRegions = { made: 0, blocks: 0, bytes: 0, ms: 0, dead: 0, why: {} });
    const h = r.sizes || (r.sizes = {}), q = blocks < 2 ? 1 : 1 << Math.ceil(Math.log2(blocks)); h[q] = (h[q] || 0) + 1;
    r.made++; r.blocks += blocks; r.bytes += bytes; r.ms += ms;
});
EM_JS(void, drc_note_region_dead, (), { if (Module.__drcRegions) Module.__drcRegions.dead++; });
/* why no region was made, or a block was left out of one */
EM_JS(void, drc_note_region_why, (int what, int detail), {
    const r = Module.__drcRegions || (Module.__drcRegions = { made: 0, blocks: 0, bytes: 0, ms: 0, dead: 0, why: {} });
    const k = what + ':' + detail.toString(16);
    r.why[k] = (r.why[k] || 0) + 1;
});

/* ------------------------------------------------------------------ */
/* what helpers do with the guest's state                              */
/* ------------------------------------------------------------------ */

enum {
    RC_NONE = 0,   /* not known: a block that calls it stays out of regions */
    RC_PURE,       /* only its arguments, or state no region keeps (FPU) */
    RC_FLAGR,      /* reads the flags */
    RC_FLAGW,      /* changes the flags, leaves the lazy type unknown */
    RC_FILL,       /* changes the flags and leaves them all in the flags word */
    RC_MULDIV,     /* eax and edx */
    RC_MULFILL,    /* eax, edx, and as RC_FILL */
    RC_MEM,        /* memory: may take cycles, stop the region */
    RC_ALL,        /* anything but eip and the segment registers */
    RC_SEG         /* those too, except cs */
};

static const uint32_t RGN_REGS  = 0xFFu;
static const uint32_t RGN_FLAGS = (1u<<SV_FLAGS)|(1u<<SV_TYPE)|(1u<<SV_VAR1)|(1u<<SV_VAR2)|(1u<<SV_RES)|(1u<<SV_OLDCF);
/* what has to be right in memory outside the region */
static const uint32_t RGN_STATE = RGN_REGS | RGN_FLAGS | (1u<<SV_CYCLES);

static std::unordered_map<uint32_t,uint8_t> rgn_class;

static void rgn_init_classes(void) {
    if (!rgn_class.empty()) return;
    #define C(cls, ...) do { const uint32_t f_[] = { __VA_ARGS__ }; for (uint32_t f : f_) rgn_class[f] = cls; } while (0)
    #define F(fn) (uint32_t)(uintptr_t)(fn)
    C(RC_PURE,
      F(dynrec_bit_addr_word), F(dynrec_bit_addr_dword),
      F(dynrec_shl_byte_simple), F(dynrec_shl_word_simple), F(dynrec_shl_dword_simple),
      F(dynrec_shr_byte_simple), F(dynrec_shr_word_simple), F(dynrec_shr_dword_simple),
      F(dynrec_sar_byte_simple), F(dynrec_sar_word_simple), F(dynrec_sar_dword_simple),
      F(dynrec_rol_byte_simple), F(dynrec_rol_word_simple), F(dynrec_rol_dword_simple),
      F(dynrec_ror_byte_simple), F(dynrec_ror_word_simple), F(dynrec_ror_dword_simple),
      F(dynrec_dshl_word_simple), F(dynrec_dshl_dword_simple),
      F(dynrec_dshr_word_simple), F(dynrec_dshr_dword_simple),
      F(dynrec_not_byte), F(dynrec_not_word), F(dynrec_not_dword),
      F(dynrec_cbw), F(dynrec_cwde), F(dynrec_cwd), F(dynrec_cdq),
      F(DynFpuInterruptPending), F(FPU_CoprocessorException), F(FPU_NumericExceptionWithContext), F(FPU_NumericException));
    C(RC_FLAGR,
      F(dynrec_adc_byte_simple), F(dynrec_adc_word_simple), F(dynrec_adc_dword_simple),
      F(dynrec_sbb_byte_simple), F(dynrec_sbb_word_simple), F(dynrec_sbb_dword_simple),
      F(dynrec_get_cf), F(dynrec_get_ncf), F(dynrec_get_zf), F(dynrec_get_nzf),
      F(dynrec_get_sf), F(dynrec_get_nsf), F(dynrec_get_of), F(dynrec_get_nof),
      F(dynrec_get_pf), F(dynrec_get_npf), F(dynrec_get_cf_or_zf), F(dynrec_get_ncf_and_nzf),
      F(dynrec_get_sf_eq_of), F(dynrec_get_sf_neq_of), F(dynrec_get_zf_or_sf_neq_of),
      F(dynrec_get_nzf_and_sf_eq_of));
    C(RC_FLAGW,
      F(dynrec_adc_byte), F(dynrec_adc_word), F(dynrec_adc_dword),
      F(dynrec_sbb_byte), F(dynrec_sbb_word), F(dynrec_sbb_dword),
      F(dynrec_inc_byte), F(dynrec_inc_word), F(dynrec_inc_dword),
      F(dynrec_dec_byte), F(dynrec_dec_word), F(dynrec_dec_dword),
      F(dynrec_shl_byte), F(dynrec_shl_word), F(dynrec_shl_dword),
      F(dynrec_shr_byte), F(dynrec_shr_word), F(dynrec_shr_dword),
      F(dynrec_sar_byte), F(dynrec_sar_word), F(dynrec_sar_dword),
      F(dynrec_rol_byte), F(dynrec_rol_word), F(dynrec_rol_dword),
      F(dynrec_ror_byte), F(dynrec_ror_word), F(dynrec_ror_dword),
      F(dynrec_rcl_byte), F(dynrec_rcl_word), F(dynrec_rcl_dword),
      F(dynrec_rcr_byte), F(dynrec_rcr_word), F(dynrec_rcr_dword),
      F(dynrec_dshl_word), F(dynrec_dshl_dword), F(dynrec_dshr_word), F(dynrec_dshr_dword),
      F(dynrec_cld), F(dynrec_std));
    C(RC_FILL,
      F(dynrec_dimul_word), F(dynrec_dimul_dword), F(dynrec_grp8_imm),
      F(dynrec_cmc), F(dynrec_clc), F(dynrec_stc), F(dynrec_sahf));
    C(RC_MULDIV,
      F(dynrec_div_byte), F(dynrec_div_word), F(dynrec_div_dword),
      F(dynrec_idiv_byte), F(dynrec_idiv_word), F(dynrec_idiv_dword));
    C(RC_MULFILL,
      F(dynrec_mul_byte), F(dynrec_mul_word), F(dynrec_mul_dword),
      F(dynrec_imul_byte), F(dynrec_imul_word), F(dynrec_imul_dword));
    C(RC_ALL,
      F(dynrec_movsb_word), F(dynrec_movsb_dword), F(dynrec_movsw_word), F(dynrec_movsw_dword),
      F(dynrec_movsd_word), F(dynrec_movsd_dword), F(dynrec_lodsb_word), F(dynrec_lodsb_dword),
      F(dynrec_lodsw_word), F(dynrec_lodsw_dword), F(dynrec_lodsd_word), F(dynrec_lodsd_dword),
      F(dynrec_stosb_word), F(dynrec_stosb_dword), F(dynrec_stosw_word), F(dynrec_stosw_dword),
      F(dynrec_stosd_word), F(dynrec_stosd_dword),
      F(dynrec_io_readB), F(dynrec_io_readW), F(dynrec_io_readD),
      F(dynrec_io_writeB), F(dynrec_io_writeW), F(dynrec_io_writeD),
      F(dynrec_push_word), F(dynrec_push_dword), F(dynrec_pop_word), F(dynrec_pop_dword),
      F(dynrec_leave_word), F(dynrec_leave_dword),
      F(dynrec_pusha_word), F(dynrec_pusha_dword), F(dynrec_popa_word), F(dynrec_popa_dword),
      F(dynrec_limit_direct), F(dynrec_limit_string), F(dynrec_code_segment),
      F(dynrec_lar), F(dynrec_lsl), F(CPU_VERR), F(CPU_VERW), F(CPU_ENTER),
      F(CPU_PUSHF), F(CPU_POPF), F(CPU_CLI), F(CPU_STI), F(CPU_READ_CRX), F(CPU_SMSW));
    C(RC_SEG, F(CPU_SetSegGeneral), F(CPU_PopSeg));
#if C_FPU
    C(RC_PURE,
      F(FPU_FPOP), F(FPU_FCOM), F(FPU_FUCOM), F(FPU_FST), F(FPU_FXCH), F(FPU_FADD), F(FPU_FSUB), F(FPU_FSUBR),
      F(FPU_FMUL), F(FPU_FDIV), F(FPU_FDIVR), F(FPU_FADD_EA), F(FPU_FSUB_EA), F(FPU_FSUBR_EA), F(FPU_FMUL_EA),
      F(FPU_FDIV_EA), F(FPU_FDIVR_EA), F(FPU_FCOM_EA), F(FPU_FFREE), F(FPU_FLD), F(FPU_FLD1), F(FPU_FLDZ),
      F(FPU_FLDPI), F(FPU_FLDL2E), F(FPU_FLDL2T), F(FPU_FLDLG2), F(FPU_FLDLN2), F(FPU_FABS), F(FPU_FCHS),
      F(FPU_FSQRT), F(FPU_FSIN), F(FPU_FCOS), F(FPU_FSINCOS), F(FPU_FPATAN), F(FPU_FPTAN), F(FPU_FYL2X),
      F(FPU_FYL2XP1), F(FPU_F2XM1), F(FPU_FRNDINT), F(FPU_FSCALE), F(FPU_FXTRACT), F(FPU_FXAM), F(FPU_FTST),
      F(FPU_FPREM), F(FPU_FPREM1), F(FPU_FINCSTP), F(FPU_FDECSTP), F(FPU_FNOP));
    C(RC_MEM,
      F(FPU_FLD_F32), F(FPU_FLD_F64), F(FPU_FLD_F80), F(FPU_FLD_I16), F(FPU_FLD_I32), F(FPU_FLD_I64),
      F(FPU_FLD_F32_EA), F(FPU_FLD_F64_EA), F(FPU_FLD_I16_EA), F(FPU_FLD_I32_EA),
      F(FPU_FST_F32), F(FPU_FST_F64), F(FPU_FST_F80), F(FPU_FST_I16), F(FPU_FST_I32), F(FPU_FST_I64),
      F(FPU_FLDCW), F(FPU_FNSTCW), F(FPU_WaitException));
    C(RC_ALL,
      F(FPU_FCOMI), F(FPU_FUCOMI), F(FPU_FCMOV_B), F(FPU_FCMOV_E), F(FPU_FCMOV_BE), F(FPU_FCMOV_U),
      F(FPU_FCMOV_NB), F(FPU_FCMOV_NE), F(FPU_FCMOV_NBE), F(FPU_FCMOV_NU),
      F(static_cast<void(*)(PhysPt,uint16_t)>(mem_writew)));
#endif
    #undef C
    #undef F
}

/* a checked memory access: its width, 0 if it is not one */
static unsigned rgn_mem_width(uint32_t fn, bool& is_write) {
    is_write = false;
    if (fn == (uint32_t)(uintptr_t)mem_readb_checked_drc) return 1;
    if (fn == (uint32_t)(uintptr_t)mem_readw_checked_drc) return 2;
    if (fn == (uint32_t)(uintptr_t)mem_readd_checked_drc) return 4;
    is_write = true;
    if (fn == (uint32_t)(uintptr_t)mem_writeb_checked_drc) return 1;
    if (fn == (uint32_t)(uintptr_t)mem_writew_checked_drc) return 2;
    if (fn == (uint32_t)(uintptr_t)mem_writed_checked_drc) return 4;
    return 0;
}
static unsigned rgn_stack_width(uint32_t fn, bool& is_push) {
    is_push = true;
    if (fn == (uint32_t)(uintptr_t)dynrec_push_word)  return 2;
    if (fn == (uint32_t)(uintptr_t)dynrec_push_dword) return 4;
    is_push = false;
    if (fn == (uint32_t)(uintptr_t)dynrec_pop_word)   return 2;
    if (fn == (uint32_t)(uintptr_t)dynrec_pop_dword)  return 4;
    return 0;
}

/* shifts by a number known when the region is made */
struct RgnShift { uint32_t fn; uint8_t kind; uint8_t bits; int type; };   /* 0 shl 1 shr 2 sar 3 rotl 4 rotr 5 shld 6 shrd */
static const RgnShift rgn_shifts[] = {
    { (uint32_t)(uintptr_t)dynrec_shl_byte,  0,  8, t_SHLb }, { (uint32_t)(uintptr_t)dynrec_shl_word,  0, 16, t_SHLw },
    { (uint32_t)(uintptr_t)dynrec_shl_dword, 0, 32, t_SHLd }, { (uint32_t)(uintptr_t)dynrec_shr_byte,  1,  8, t_SHRb },
    { (uint32_t)(uintptr_t)dynrec_shr_word,  1, 16, t_SHRw }, { (uint32_t)(uintptr_t)dynrec_shr_dword, 1, 32, t_SHRd },
    { (uint32_t)(uintptr_t)dynrec_sar_byte,  2,  8, t_SARb }, { (uint32_t)(uintptr_t)dynrec_sar_word,  2, 16, t_SARw },
    { (uint32_t)(uintptr_t)dynrec_sar_dword, 2, 32, t_SARd },
    { (uint32_t)(uintptr_t)dynrec_dshl_dword, 5, 32, t_DSHLd }, { (uint32_t)(uintptr_t)dynrec_dshr_dword, 6, 32, t_DSHRd },
    /* without flags; these also take a count known only when they run */
    { (uint32_t)(uintptr_t)dynrec_shl_byte_simple,  0,  8, -1 }, { (uint32_t)(uintptr_t)dynrec_shl_word_simple,  0, 16, -1 },
    { (uint32_t)(uintptr_t)dynrec_shl_dword_simple, 0, 32, -1 }, { (uint32_t)(uintptr_t)dynrec_shr_byte_simple,  1,  8, -1 },
    { (uint32_t)(uintptr_t)dynrec_shr_word_simple,  1, 16, -1 }, { (uint32_t)(uintptr_t)dynrec_shr_dword_simple, 1, 32, -1 },
    { (uint32_t)(uintptr_t)dynrec_sar_byte_simple,  2,  8, -1 }, { (uint32_t)(uintptr_t)dynrec_sar_word_simple,  2, 16, -1 },
    { (uint32_t)(uintptr_t)dynrec_sar_dword_simple, 2, 32, -1 },
    { (uint32_t)(uintptr_t)dynrec_rol_dword_simple, 3, 32, -1 }, { (uint32_t)(uintptr_t)dynrec_ror_dword_simple, 4, 32, -1 },
    { (uint32_t)(uintptr_t)dynrec_dshl_dword_simple, 5, 32, -1 }, { (uint32_t)(uintptr_t)dynrec_dshr_dword_simple, 6, 32, -1 },
};
static const RgnShift* rgn_shift_of(uint32_t fn) {
    for (const RgnShift& s : rgn_shifts) if (s.fn == fn) return &s;
    return NULL;
}

/* ------------------------------------------------------------------ */
/* called by generated code, off its fast path                         */
/* ------------------------------------------------------------------ */

/* stop a running region: its next cycle check fails, and the cycles it had
 * left are counted as not yet used */
static void rgn_leave(void) {
    if (CPU_Cycles > 0) { CPU_CycleLeft += CPU_Cycles; CPU_Cycles = 0; }
}
/* a helper that may do anything has run */
static void rgn_after_helper(const uint32_t* dead) {
    if (*dead || ((reg_flags & FLAG_IF) && PIC_IRQCheck)) rgn_leave();
}
#define RGN_SLOW_READ(name, fn) \
static uint32_t name(uint32_t addr, uint32_t eip, uint32_t cycles, const uint32_t* dead) { \
    reg_eip = eip; CPU_Cycles = (cpu_cycles_count_t)(int32_t)cycles; \
    const bool fault = fn(addr); if (*dead) rgn_leave(); return fault; }
#define RGN_SLOW_WRITE(name, fn, type) \
static uint32_t name(uint32_t addr, uint32_t val, uint32_t eip, uint32_t cycles, const uint32_t* dead) { \
    reg_eip = eip; CPU_Cycles = (cpu_cycles_count_t)(int32_t)cycles; \
    const bool fault = fn(addr, (type)val); if (*dead) rgn_leave(); return fault; }
RGN_SLOW_READ(rgn_slow_readb, mem_readb_checked_drc)
RGN_SLOW_READ(rgn_slow_readw, mem_readw_checked_drc)
RGN_SLOW_READ(rgn_slow_readd, mem_readd_checked_drc)
RGN_SLOW_WRITE(rgn_slow_writeb, mem_writeb_checked_drc, uint8_t)
RGN_SLOW_WRITE(rgn_slow_writew, mem_writew_checked_drc, uint16_t)
RGN_SLOW_WRITE(rgn_slow_writed, mem_writed_checked_drc, uint32_t)
/* the stack helpers' accesses are the unchecked ones */
static uint32_t rgn_slow_popw(uint32_t addr, uint32_t eip, uint32_t cycles, const uint32_t* dead) {
    reg_eip = eip; CPU_Cycles = (cpu_cycles_count_t)(int32_t)cycles;
    const uint32_t v = mem_readw(addr); if (*dead) rgn_leave(); return v;
}
static uint32_t rgn_slow_popd(uint32_t addr, uint32_t eip, uint32_t cycles, const uint32_t* dead) {
    reg_eip = eip; CPU_Cycles = (cpu_cycles_count_t)(int32_t)cycles;
    const uint32_t v = mem_readd(addr); if (*dead) rgn_leave(); return v;
}
static void rgn_slow_pushw(uint32_t addr, uint32_t val, uint32_t eip, uint32_t cycles, const uint32_t* dead) {
    reg_eip = eip; CPU_Cycles = (cpu_cycles_count_t)(int32_t)cycles;
    mem_writew(addr, (uint16_t)val); if (*dead) rgn_leave();
}
static void rgn_slow_pushd(uint32_t addr, uint32_t val, uint32_t eip, uint32_t cycles, const uint32_t* dead) {
    reg_eip = eip; CPU_Cycles = (cpu_cycles_count_t)(int32_t)cycles;
    mem_writed(addr, val); if (*dead) rgn_leave();
}

/* ------------------------------------------------------------------ */
/* the graph                                                           */
/* ------------------------------------------------------------------ */

/* one block, in one place: a routine called from two places is there twice */
struct RgnInst {
    CacheBlockDynRec* b;
    uint32_t eip;      /* at its start */
    uint32_t ctx;      /* the call it runs under, 0 for the region's own level */
};
struct RgnCtx { uint32_t parent, ret_eip, depth, blocks; };

enum { RT_FALL, RT_BR, RT_JMP, RT_RET, RT_RETDISP };

/* a stretch of a block's records without a jump inside */
struct RgnNode {
    const DRCIRRec *first, *last;      /* last: the jump that ends it (RT_FALL: one past the end) */
    uint32_t inst;
    uint8_t term;
    int succ[2];                       /* BR: taken, not taken; others: succ[0]; -1 leaves the region */
    uint32_t eip;                      /* when it starts */
    uint32_t ret_eip;                  /* RT_RETDISP: where succ[0] starts */
    std::vector<std::pair<uint32_t,int>> sw;     /* a computed jump: addresses, and the nodes there */
    int flag_in;                       /* the lazy flag type, -1 unknown, -2 not reached yet */
    int rpo, idom, nfwd;
    bool loop;
    std::vector<int> kids;             /* nodes with several ways in that it dominates directly */

    unsigned Succs() const { return 2 + (unsigned)sw.size(); }
    int& Succ(unsigned k) { return k < 2 ? succ[k] : sw[k - 2].second; }
};

struct RgnCand { int node; CacheBlockDynRec* b; uint32_t eip, ctx, runs; };

static std::vector<RgnInst> rgn_insts;
static std::vector<RgnCtx>  rgn_ctxs;
static std::vector<RgnNode> rgn_nodes;
static std::vector<RgnCand> rgn_cands;
static std::vector<int>     rgn_order;       /* nodes in reverse postorder */
static bool     rgn_segs_dyn;                /* the region loads segment registers */
static bool     rgn_paging;
static uint32_t rgn_cs;                      /* the code segment's base */
static std::vector<std::pair<uint32_t,CacheBlockDynRec*>> rgn_pages;     /* with paging, for DrcRegion */
static uint32_t rgn_recs;

/* the decoder's registers with a value known now */
struct RgnConst { bool known[8]; uint32_t val[8]; bool ret_addr; /* OP1 came from eip */ };

static INLINE bool rgn_is(uint32_t addr, const void* p, uint32_t size) {
    return addr - (uint32_t)(uintptr_t)p < size;
}
static INLINE bool rgn_is_eip(uint32_t addr) { return rgn_is(addr, &reg_eip, 4); }

/* segment base an address is, or -1 */
static INLINE int rgn_seg_of(uint32_t addr) {
    if (!rgn_is(addr, &Segs.phys[0], 6 * sizeof(Segs.phys[0]))) return -1;
    return (int)((addr - (uint32_t)(uintptr_t)&Segs.phys[0]) / sizeof(Segs.phys[0]));
}

static int rgn_fpu_known_top(void);          /* of the FPU's stack at this point, -1 unknown */
static bool rgn_fpu_no_call(uint32_t fn);    /* a helper that is not called, and changes no flags */

/* follow what a record does to the decoder's registers; eip is the value of
 * reg_eip (eip_known false once a return address was popped into it) */
static void rgn_step(const DRCIRRec* r, RgnConst& c, bool eip_known, uint32_t eip) {
    #define KV(l) (c.known[l])
    #define SET(l, v) do { const uint32_t v_ = (v); c.known[l] = true; c.val[l] = v_; } while (0)
    #define DROP(l) do { if ((l) < 8) c.known[l] = false; } while (0)
    const uint8_t a = r->a;
    switch (r->op) {
    case DRCIR_MOVRR:
        if (a == FC_OP1) c.ret_addr = false;
        if (r->b < 8 && KV(r->b)) SET(a, c.val[r->b]); else DROP(a);
        break;
    case DRCIR_MOVI: if (a == FC_OP1) c.ret_addr = false; SET(a, r->x); break;
    case DRCIR_LOADW:
        if (a == FC_OP1) c.ret_addr = false;
        if (rgn_is_eip(r->x) && eip_known) {
            SET(a, r->b ? eip : (eip & 0xFFFFu));
            if (a == FC_OP1) c.ret_addr = true;
        } else if (r->b && !rgn_segs_dyn && rgn_seg_of(r->x) >= 0) SET(a, (uint32_t)Segs.phys[rgn_seg_of(r->x)]);
        /* loaded as 32 bits only to take the top out of it; FNSTSW loads 16 */
        else if (r->b && r->x == (uint32_t)(uintptr_t)&FPUSW && rgn_fpu_known_top() >= 0) SET(a, (uint32_t)rgn_fpu_known_top() << 11);
        else DROP(a);
        break;
    case DRCIR_LOADB: if (a == FC_OP1) c.ret_addr = false; DROP(a); break;
    case DRCIR_EXT:
        if (KV(a)) {
            const uint32_t v = c.val[a];
            if (r->b) SET(a, r->c == 8 ? (uint32_t)(int32_t)(int8_t)v : (uint32_t)(int32_t)(int16_t)v);
            else SET(a, r->c == 8 ? (v & 0xFFu) : (v & 0xFFFFu));
        }
        break;
    case DRCIR_ADDMEM:
        if (KV(a) && !rgn_segs_dyn && rgn_seg_of(r->x) >= 0) SET(a, c.val[a] + (uint32_t)Segs.phys[rgn_seg_of(r->x)]);
        else DROP(a);
        break;
    case DRCIR_ADDI: if (KV(a)) SET(a, c.val[a] + r->x); break;
    case DRCIR_ANDI: if (KV(a)) SET(a, c.val[a] & r->x); break;
    case DRCIR_BOOL: if (KV(a)) SET(a, c.val[a] ? 1u : 0u); break;
    case DRCIR_SHRI: if (KV(a)) SET(a, c.val[a] >> (r->b & 31)); break;
    case DRCIR_LEA2:
        if (KV(a) && KV(r->b)) SET(a, c.val[a] + (c.val[r->b] << (r->c & 31)) + r->x); else DROP(a);
        break;
    case DRCIR_LEA1: if (KV(a)) SET(a, (c.val[a] << (r->c & 31)) + r->x); break;
    case DRCIR_SIMPLE: DROP(FC_RETOP); break;
    case DRCIR_CALL: DROP(FC_RETOP); break;
    default: break;
    }
    #undef KV
    #undef SET
    #undef DROP
}

/* a branch target that is only a way out: straight to a return. It is emitted
 * at the branch and is no node of its own */
static bool rgn_way_out(const DRCIRRec* t, const DRCIRRec* end) {
    for (unsigned n = 0; t < end && n < 8; t++, n++) {
        switch (t->op) {
        case DRCIR_RET: return true;
        case DRCIR_MOVI: case DRCIR_MOVRR: case DRCIR_ADDDIR: break;
        case DRCIR_CALL: if (t->x != (uint32_t)(uintptr_t)DynRunException) return false; break;
        default: return false;
        }
    }
    return false;
}

static INLINE const DRCIRRec* rgn_ir(const CacheBlockDynRec* b) { return (const DRCIRRec*)b->cache.start; }
static INLINE const DRCIRRec* rgn_ir_end(const CacheBlockDynRec* b) { return (const DRCIRRec*)(b->cache.start + b->drc.ir_len); }

/* can this block be part of a region? */
static bool rgn_block_ok(CacheBlockDynRec* b) {
    if (b->drc.fit) return b->drc.fit == 1;
    b->drc.fit = 2;
    if (!b->drc.ir_len || !(b->drc.fn & 0x7FFFFFFFu)) return false;
    const DRCIRRec* end = rgn_ir_end(b);
    for (const DRCIRRec* r = rgn_ir(b); r < end; r++) {
        if (r->op == DRCIR_BR) {
            const DRCIRRec* t = (const DRCIRRec*)(uintptr_t)r->x;
            if (t <= r || t >= end) return false;
        }
        if (r->op != DRCIR_CALL || r->x == (uint32_t)(uintptr_t)DynRunException) continue;
        bool w;
        if (rgn_mem_width(r->x, w) || rgn_stack_width(r->x, w) || rgn_shift_of(r->x)) continue;
        bool known = false;
        for (const DrcFlagOp& f : drc_flag_ops) if (f.fn == r->x) known = true;
        for (const DrcUnOp& f : drc_un_ops) if (f.fn == r->x) known = true;
        if (known) continue;
        const auto it = rgn_class.find(r->x);
        if (it == rgn_class.end()) { drc_note_region_why(1, (int)r->x); return false; }
    }
    b->drc.fit = 1;
    return true;
}

/* how often a block has run, as far as it was counted */
static uint32_t rgn_runs(const CacheBlockDynRec* b) {
    if (b->drc.hot) return b->drc.heat0 + (RGN_NEVER - b->drc.heat);
    return b->drc.heat <= b->drc.heat0 ? b->drc.heat0 - b->drc.heat : b->drc.heat0;
}

/* the translated block at a guest address, if there is one */
static CacheBlockDynRec* rgn_find_block(uint32_t linear) {
    CodePageHandlerDynRec* h = (CodePageHandlerDynRec*)get_tlb_readhandler(linear);
    if (!h || !(h->flags & PFLAG_HASCODE)) return NULL;
    return h->FindCacheBlock(linear & 4095);
}

/* split a block into nodes and note where it leads. Returns its first node, -1 if it cannot be used */
static int rgn_add_block(CacheBlockDynRec* b, uint32_t eip, uint32_t ctx) {
    const uint32_t inst = (uint32_t)rgn_insts.size();
    rgn_insts.push_back(RgnInst{ b, eip, ctx });
    const DRCIRRec* const ir = rgn_ir(b);
    const DRCIRRec* const end = rgn_ir_end(b);
    const unsigned len = (unsigned)(end - ir);
    rgn_recs += len;

    static std::vector<int> node_at;       /* record -> node that starts there: -1 none, -2 wanted */
    node_at.assign(len, -1);
    for (const DRCIRRec* r = ir; r < end; r++)
        if (r->op == DRCIR_BR && !rgn_way_out((const DRCIRRec*)(uintptr_t)r->x, end))
            node_at[(const DRCIRRec*)(uintptr_t)r->x - ir] = -2;

    struct Todo { unsigned pos; uint32_t eip; };
    std::vector<Todo> todo;
    auto want = [&](unsigned pos, uint32_t e) -> int {
        if (pos >= len) return -1;
        if (node_at[pos] >= 0) return rgn_nodes[node_at[pos]].eip == e ? node_at[pos] : -1;
        RgnNode n;
        n.first = ir + pos; n.last = NULL; n.inst = inst; n.term = RT_RET;
        n.succ[0] = n.succ[1] = -1; n.eip = e; n.ret_eip = 0; n.flag_in = -2;
        n.rpo = -1; n.idom = -1; n.nfwd = 0; n.loop = false;
        node_at[pos] = (int)rgn_nodes.size();
        rgn_nodes.push_back(n);
        todo.push_back(Todo{ pos, e });
        return node_at[pos];
    };
    const int first = want(0, eip);
    bool called = false; uint32_t ret_eip = 0;     /* the return address this block pushes */
    /* the call its jump leads into, or this one; -1: too deep */
    const auto target_ctx = [&]() -> int {
        if (!called) return (int)ctx;
        if (rgn_ctxs[ctx].depth >= rgn_tune.max_depth) return -1;
        for (uint32_t k = 1; k < rgn_ctxs.size(); k++)
            if (rgn_ctxs[k].parent == ctx && rgn_ctxs[k].ret_eip == ret_eip) return (int)k;
        rgn_ctxs.push_back(RgnCtx{ ctx, ret_eip, rgn_ctxs[ctx].depth + 1, 0 });
        return (int)rgn_ctxs.size() - 1;
    };

    while (!todo.empty()) {
        const Todo t = todo.back(); todo.pop_back();
        const int me = node_at[t.pos];
        RgnConst c; memset(&c, 0, sizeof(c));
        uint32_t e = t.eip; bool e_known = true;
        bool done = false;
        for (unsigned i = t.pos; i < len && !done; i++) {
            const DRCIRRec* r = ir + i;
            if (i != t.pos && node_at[i] != -1) {        /* runs into the start of another */
                if (!e_known) return -1;
                const int s = want(i, e);
                if (s < 0) return -1;
                RgnNode& n = rgn_nodes[me];
                n.term = RT_FALL; n.last = r; n.succ[0] = s;
                done = true;
                break;
            }
            switch (r->op) {
            case DRCIR_STOREW:
                if (rgn_is_eip(r->x)) {
                    if (r->x != (uint32_t)(uintptr_t)&reg_eip) return -1;
                    if (r->a < 8 && c.known[r->a] && e_known)
                        e = r->b ? c.val[r->a] : ((e & 0xFFFF0000u) | (c.val[r->a] & 0xFFFFu));
                    else e_known = false;
                }
                break;
            case DRCIR_STOREB: if (rgn_is_eip(r->x)) return -1; break;
            case DRCIR_STOREI: if (rgn_is_eip(r->x)) { e = r->y; e_known = true; } break;
            case DRCIR_ADDDIR:
                if (rgn_is_eip(r->x)) {
                    if (!e_known) return -1;
                    e = r->b ? e + r->y : ((e & 0xFFFF0000u) | ((e + r->y) & 0xFFFFu));
                }
                break;
            case DRCIR_CALL: {
                bool push;
                if (rgn_stack_width(r->x, push) && push && c.known[FC_OP1] && c.ret_addr) {
                    called = true;
                    ret_eip = r->x == (uint32_t)(uintptr_t)dynrec_push_word ? (c.val[FC_OP1] & 0xFFFFu) : c.val[FC_OP1];
                }
                break;
            }
            case DRCIR_BR: {
                const DRCIRRec* t2 = (const DRCIRRec*)(uintptr_t)r->x;
                if (rgn_way_out(t2, end)) break;
                if (!e_known) return -1;
                const int yes = want((unsigned)(t2 - ir), e), no = want(i + 1, e);
                if (yes < 0 || no < 0) return -1;
                RgnNode& n = rgn_nodes[me];
                n.term = RT_BR; n.last = r; n.succ[0] = yes; n.succ[1] = no;
                done = true;
                break;
            }
            case DRCIR_JMPPTR: {
                if (!e_known) return -1;
                RgnNode& n = rgn_nodes[me];
                n.term = RT_JMP; n.last = r;
                done = true;
                const uint32_t which = (r->x - (uint32_t)(uintptr_t)&b->link[0].to) / (uint32_t)sizeof(b->link[0]);
                if (which > 1) return -1;
                CacheBlockDynRec* to = b->link[which].to;
                if (!to || to == &link_blocks[which]) break;       /* never went there */
                const int to_ctx = target_ctx();
                if (to_ctx >= 0) rgn_cands.push_back(RgnCand{ me, to, e, (uint32_t)to_ctx, rgn_runs(to) });
                break;
            }
            case DRCIR_RETDISP: {
                RgnNode& n = rgn_nodes[me];
                n.term = RT_RETDISP; n.last = r;
                done = true;
                if (b->drc.targets) {
                    std::vector<uint32_t> seen;
                    const uint32_t count = std::min(b->drc.targets[0], DRC_TARGETS);
                    for (uint32_t i2 = 0; i2 < count && seen.size() < 24; i2++) {
                        const uint32_t to_eip = b->drc.targets[1 + i2], lin = rgn_cs + to_eip;
                        if (std::find(seen.begin(), seen.end(), to_eip) != seen.end()) continue;
                        seen.push_back(to_eip);
                        CacheBlockDynRec* to = lin >= 0xA0000u && lin < 0x110000u ? NULL : rgn_find_block(lin);
                        const int to_ctx = to ? target_ctx() : -1;
                        if (to_ctx >= 0) rgn_cands.push_back(RgnCand{ me, to, to_eip, (uint32_t)to_ctx, rgn_runs(to) });
                    }
                } else if (ctx) {
                    const RgnCtx& k = rgn_ctxs[ctx];
                    const uint32_t lin = rgn_cs + k.ret_eip;
                    /* not in memory that is mapped anew all the time (EMS frames, the HMA) */
                    CacheBlockDynRec* to = lin >= 0xA0000u && lin < 0x110000u ? NULL : rgn_find_block(lin);
                    n.ret_eip = k.ret_eip;
                    if (to) rgn_cands.push_back(RgnCand{ me, to, k.ret_eip, k.parent, rgn_runs(to) });
                }
                break;
            }
            case DRCIR_RET: {
                RgnNode& n = rgn_nodes[me];
                n.term = RT_RET; n.last = r;
                done = true;
                break;
            }
            default: break;
            }
            if (!done) rgn_step(r, c, e_known, e);
        }
        if (!done) return -1;
    }
    return first;
}

/* number the nodes, find their dominators and how each is entered; an edge
 * back to a node that does not dominate its source leaves the region instead */
static bool rgn_order_nodes(void) {
    for (unsigned round = 0; round < 64; round++) {
        for (RgnNode& n : rgn_nodes) { n.rpo = -1; n.idom = -1; n.nfwd = 0; n.loop = false; n.kids.clear(); }
        rgn_order.clear();
        static std::vector<std::pair<int,int>> st;       /* node, next successor */
        static std::vector<uint8_t> seen;
        seen.assign(rgn_nodes.size(), 0);
        st.clear(); st.push_back({ 0, 0 }); seen[0] = 1;
        while (!st.empty()) {
            auto& top = st.back();
            RgnNode& n = rgn_nodes[top.first];
            int go = -1;
            while (top.second < (int)n.Succs()) {
                const int s = n.Succ((unsigned)top.second++);
                if (s >= 0 && !seen[s]) { go = s; break; }
            }
            if (go >= 0) { seen[go] = 1; st.push_back({ go, 0 }); }
            else { rgn_order.push_back(top.first); st.pop_back(); }
        }
        std::reverse(rgn_order.begin(), rgn_order.end());
        for (unsigned i = 0; i < rgn_order.size(); i++) rgn_nodes[rgn_order[i]].rpo = (int)i;

        static std::vector<std::vector<int>> preds;
        preds.assign(rgn_nodes.size(), std::vector<int>());
        for (int i : rgn_order) for (unsigned k = 0; k < rgn_nodes[i].Succs(); k++) if (rgn_nodes[i].Succ(k) >= 0) preds[rgn_nodes[i].Succ(k)].push_back(i);
        rgn_nodes[0].idom = 0;
        for (bool changed = true; changed;) {
            changed = false;
            for (int i : rgn_order) {
                if (i == 0) continue;
                int d = -1;
                for (int p : preds[i]) {
                    if (rgn_nodes[p].idom < 0) continue;
                    if (d < 0) { d = p; continue; }
                    int x = p, y = d;
                    while (x != y) {
                        while (rgn_nodes[x].rpo > rgn_nodes[y].rpo) x = rgn_nodes[x].idom;
                        while (rgn_nodes[y].rpo > rgn_nodes[x].rpo) y = rgn_nodes[y].idom;
                    }
                    d = x;
                }
                if (rgn_nodes[i].idom != d) { rgn_nodes[i].idom = d; changed = true; }
            }
        }
        bool cut = false;
        for (int i : rgn_order) {
            RgnNode& n = rgn_nodes[i];
            for (unsigned k = 0; k < n.Succs(); k++) {
                const int s = n.Succ(k);
                if (s < 0) continue;
                if (rgn_nodes[s].rpo > n.rpo) { rgn_nodes[s].nfwd += k < 2 ? 1 : 2; continue; }   /* a switch needs labels */
                int x = i;
                while (x != s && x != 0) x = rgn_nodes[x].idom;
                if (x == s) { rgn_nodes[s].loop = true; continue; }
                if (n.term != RT_JMP && n.term != RT_RETDISP) return false;
                n.Succ(k) = -1; cut = true;
            }
        }
        if (cut) continue;
        for (int i : rgn_order)
            if (i != 0 && rgn_nodes[i].nfwd >= 2) rgn_nodes[rgn_nodes[i].idom].kids.push_back(i);   /* ascending */
        return true;
    }
    return false;
}

/* ------------------------------------------------------------------ */
/* the lazy flag type at every node                                    */
/* ------------------------------------------------------------------ */

/* the type a call leaves, given the one before it and the count, if known */
static int rgn_flag_after_call(uint32_t fn, const RgnConst& c, int in) {
    bool w;
    if (rgn_mem_width(fn, w)) return in;
    if (rgn_stack_width(fn, w)) return in;
    for (const DrcFlagOp& f : drc_flag_ops) if (f.fn == fn) return f.type;
    for (const DrcUnOp& f : drc_un_ops) if (f.fn == fn) return f.type;
    if (fn == (uint32_t)(uintptr_t)dynrec_adc_byte)  return t_ADCb;
    if (fn == (uint32_t)(uintptr_t)dynrec_adc_word)  return t_ADCw;
    if (fn == (uint32_t)(uintptr_t)dynrec_adc_dword) return t_ADCd;
    if (fn == (uint32_t)(uintptr_t)dynrec_sbb_byte)  return t_SBBb;
    if (fn == (uint32_t)(uintptr_t)dynrec_sbb_word)  return t_SBBw;
    if (fn == (uint32_t)(uintptr_t)dynrec_sbb_dword) return t_SBBd;
    if (const RgnShift* s = rgn_shift_of(fn)) {
        if (s->type < 0) return in;
        const unsigned l = s->kind >= 5 ? FC_OP3 : FC_OP2;
        if (!c.known[l]) return -1;
        return (c.val[l] & 31u) ? s->type : in;
    }
    if (fn == (uint32_t)(uintptr_t)dynrec_cld || fn == (uint32_t)(uintptr_t)dynrec_std) return in;
    if (fn == (uint32_t)(uintptr_t)dynrec_limit_direct || fn == (uint32_t)(uintptr_t)dynrec_limit_string) return in;
    const auto it = rgn_class.find(fn);
    if (rgn_fpu_no_call(fn)) return in;
    switch (it == rgn_class.end() ? (uint8_t)RC_ALL : it->second) {
    case RC_PURE: case RC_FLAGR: case RC_MULDIV: return in;
    case RC_MEM: return in;                               /* the page fault handler it can run gives them back */
    case RC_FILL: case RC_MULFILL: return t_UNKNOWN;
    default: return -1;
    }
}

static int rgn_flag_after(const DRCIRRec* r, const RgnConst& c, int in) {
    switch (r->op) {
    case DRCIR_CALL: return rgn_flag_after_call(r->x, c, in);
    case DRCIR_STOREI:
        if (r->x == (uint32_t)(uintptr_t)&lflags.type) return r->y < (uint32_t)t_LASTFLAG ? (int)r->y : -1;
        return in;
    case DRCIR_STOREW: case DRCIR_STOREB: case DRCIR_ADDDIR:
        return drc_touches_lflags(r->x, 4) ? -1 : in;
    default: return in;
    }
}

static int rgn_node_flag_out(const RgnNode& n) {
    RgnConst c; memset(&c, 0, sizeof(c));
    int t = n.flag_in;
    for (const DRCIRRec* r = n.first; r < n.last; r++) {
        t = rgn_flag_after(r, c, t);
        rgn_step(r, c, false, 0);
    }
    return t;
}

static void rgn_flow_flags(void) {
    rgn_nodes[0].flag_in = -1;
    for (bool changed = true; changed;) {
        changed = false;
        for (int i : rgn_order) {
            RgnNode& n = rgn_nodes[i];
            if (n.flag_in == -2) continue;
            const int out = rgn_node_flag_out(n);
            for (unsigned k = 0; k < n.Succs(); k++) {
                if (n.Succ(k) < 0) continue;
                int& f = rgn_nodes[n.Succ(k)].flag_in;
                const int m = f == -2 ? out : (f == out ? f : -1);
                if (m != f) { f = m; changed = true; }
            }
        }
    }
}

/* ------------------------------------------------------------------ */
/* emitting                                                            */
/* ------------------------------------------------------------------ */

enum {
    RL_EIP = DRC_LOCAL_SV + SV_COUNT,    /* where the guest is, for the way out */
    RL_RET, RL_X1, RL_X2, RL_LINK, RL_RUN,
    RL_FSW, RL_FCW, RL_FST,              /* the FPU's status word but for the top, its control word, and what to write back */
    RL_COUNT,
    RL_I64 = RL_COUNT,                   /* one i64 */
    RL_F0, RL_FM = RL_F0 + 8, RL_FR,     /* the FPU's registers, an operand from memory, a result (f64) */
    RL_END
};

/* what a branch can go to */
enum { LK_TMP, LK_BLOCK, LK_LOOP, LK_EXC, LK_DISP, LK_LINK, LK_RET, LK_QUIT };
static std::vector<uint32_t> rgn_labels;
static INLINE void rgn_push(uint32_t kind, uint32_t node = 0) { rgn_labels.push_back((kind << 24) | node); }
static INLINE void rgn_open(uint8_t op, uint32_t kind, uint32_t node = 0) { drc_b(op); drc_b(0x40); rgn_push(kind, node); }
static INLINE void rgn_end(void) { drc_b(0x0B); rgn_labels.pop_back(); }

static bool rgn_failed;
static int  rgn_fail_why;
static INLINE void rgn_fail(int why) { if (!rgn_failed) { rgn_failed = true; rgn_fail_why = why; } }

static uint32_t rgn_depth(uint32_t kind, uint32_t node = 0) {
    const uint32_t want = (kind << 24) | node;
    for (size_t i = rgn_labels.size(); i-- > 0;)
        if (rgn_labels[i] == want) return (uint32_t)(rgn_labels.size() - 1 - i);
    rgn_fail(2);
    return 0;
}
static void rgn_br(uint8_t op, uint32_t kind, uint32_t node = 0) {
    const uint32_t d = rgn_depth(kind, node);
    drc_b(op); drc_uleb(d);
}

/* Branches that are hardly ever taken (faults, a page without an entry, an interrupt waiting): where they are in the
 * function. Told to the browser (branch hints), its optimiser keeps their code, and the saving of registers around
 * the calls there, out of the way of everything else. Said right before the instruction is emitted. */
static std::vector<uint32_t> rgn_unlikely;
static INLINE void rgn_rare(void) { if (rgn_tune.rare) rgn_unlikely.push_back((uint32_t)drc_buf.size()); }

struct RgnImport { uint32_t fn; uint8_t nargs, hasret; };
static std::vector<RgnImport> rgn_imports;
static void rgn_call(uint32_t fn, unsigned nargs, unsigned hasret) {
    unsigned i = 0;
    while (i < rgn_imports.size() && rgn_imports[i].fn != fn) i++;
    if (i == rgn_imports.size()) rgn_imports.push_back(RgnImport{ fn, (uint8_t)nargs, (uint8_t)hasret });
    drc_b(0x10); drc_uleb(i);
}
#define RGN_CALL(fn, nargs, hasret) rgn_call((uint32_t)(uintptr_t)(fn), nargs, hasret)

static DrcRegion* rgn_now;               /* being made */
static uint32_t   rgn_mod;               /* state the region changes (known after the first pass) */
static uint32_t   rgn_seg_used;          /* segment bases taken as constants */
static bool       rgn_stack_used;        /* the stack's size as well */
static uint32_t   rgn_eip; static bool rgn_eip_known;
static unsigned   rgn_rd_width;          /* bytes of the read-data local that can be other than zero */
static RgnConst   rgn_c;                 /* mirrored in drc_cv_* */
static uint32_t   rgn_cur_fn; static unsigned rgn_cur_nargs, rgn_cur_ret;   /* for drc_region_flag_call */

static INLINE void rgn_lget(uint32_t l) { drc_b(0x20); drc_uleb(l); }
static INLINE void rgn_lset(uint32_t l) { drc_b(0x21); drc_uleb(l); }
static INLINE void rgn_load(uint8_t op, uint32_t align, uint32_t offset) { drc_b(op); drc_uleb(align); drc_uleb(offset); }

static void rgn_known(unsigned l, uint32_t v) { drc_cv_known[l] = true; drc_cv_val[l] = v; }

/* state -> memory, of what this region changes */
static void rgn_spill(uint32_t mask) {
    mask &= rgn_mod;
    for (unsigned sv = 0; sv < SV_COUNT; sv++) {
        if (!(mask & (1u << sv))) continue;
        drc_iconst(drc_sv_addr(sv));
        rgn_lget(DRC_LOCAL_SV + sv);
        if (sv == SV_OLDCF) drc_store8(); else drc_store32();
    }
}
/* memory -> state, of what this region uses at all (all of it, during the first pass) */
static uint32_t rgn_live;
static void rgn_reload(uint32_t mask) {
    mask &= rgn_live;
    for (unsigned sv = 0; sv < SV_COUNT; sv++) {
        if (!(mask & (1u << sv))) continue;
        drc_iconst(drc_sv_addr(sv));
        if (sv == SV_OLDCF) drc_load8u(); else drc_load32();
        rgn_lset(DRC_LOCAL_SV + sv);
    }
}
static void rgn_store_eip(void) {
    drc_iconst((uint32_t)(uintptr_t)&reg_eip);
    if (rgn_eip_known) drc_iconst(rgn_eip); else rgn_lget(RL_EIP);
    drc_store32();
}

/* a flag emitter's fallback (see drc_flag_helper) */
static void drc_region_flag_call(bool writes) {
    rgn_spill(RGN_FLAGS);
    rgn_call(rgn_cur_fn, rgn_cur_nargs, rgn_cur_ret);
    if (writes) rgn_reload(RGN_FLAGS);
}

/* where the guest is goes with every way out */
static void rgn_set_eip(void) { if (rgn_eip_known) { drc_iconst(rgn_eip); rgn_lset(RL_EIP); } }

static int rgn_rec(const DRCIRRec* r, const DRCIRRec* end);
static void rgn_fpu_describe(void);
static void rgn_fpu_may_fault(void);

/* a way out (rgn_way_out), at the branch to it: inside an open if */
static void rgn_leave_by(const DRCIRRec* t, const DRCIRRec* end) {
    bool known[8]; uint32_t val[8];
    memcpy(known, drc_cv_known, sizeof(known)); memcpy(val, drc_cv_val, sizeof(val));
    const uint32_t eip = rgn_eip; const bool eip_known = rgn_eip_known;
    const int type = drc_flag_type;
    for (; t < end && t->op != DRCIR_RET; t++) {
        if (t->op == DRCIR_CALL) {        /* DynRunException(eip offset, cycles) */
            drc_getl(FC_OP1); rgn_lset(RL_X1);
            drc_getl(FC_OP2); rgn_lset(RL_X2);
            rgn_set_eip(); rgn_fpu_describe();
            rgn_br(0x0C, LK_EXC);
            break;
        }
        rgn_rec(t, end);
    }
    if (t < end && t->op == DRCIR_RET) {
        drc_getl(FC_RETOP); rgn_lset(RL_RET);
        rgn_set_eip(); rgn_fpu_describe();
        rgn_br(0x0C, LK_RET);
    }
    memcpy(drc_cv_known, known, sizeof(known)); memcpy(drc_cv_val, val, sizeof(val));
    rgn_eip = eip; rgn_eip_known = eip_known; drc_flag_type = type;
}

/* push the branch's condition */
static void rgn_cond(const DRCIRRec* r) {
    drc_getl(r->b);
    if (r->c == 8)  { drc_iconst(0xFF); drc_b(0x71); }
    else if (r->c == 16) { drc_iconst(0xFFFF); drc_b(0x71); }
    if (r->a == 0) drc_b(0x45);
    else if (r->a == 2) { drc_iconst(0); drc_b(0x4C); }
}

/* state variable at an address: false if the address is something else */
static bool rgn_state_at(uint32_t addr, unsigned width, unsigned& sv, unsigned& shift) {
    static const uint8_t others[] = { SV_FLAGS, SV_TYPE, SV_VAR1, SV_VAR2, SV_RES, SV_CYCLES, SV_READDATA };
    if (rgn_is(addr, &cpu_regs.regs[0], 32)) {
        const uint32_t o = addr - (uint32_t)(uintptr_t)&cpu_regs.regs[0];
        sv = o >> 2; shift = (o & 3) * 8;
        if ((o & 3) + width > 4) rgn_fail(3);
        return true;
    }
    if (rgn_is(addr, &core_dynrec.protected_regs[0], 32)) {
        const uint32_t o = addr - (uint32_t)(uintptr_t)&core_dynrec.protected_regs[0];
        sv = SV_PROT0 + (o >> 2); shift = (o & 3) * 8;
        if ((o & 3) + width > 4) rgn_fail(3);
        return true;
    }
    for (uint8_t s : others)
        if (addr - drc_sv_addr(s) < 4u) {
            sv = s; shift = (addr - drc_sv_addr(s)) * 8;
            if (shift / 8 + width > 4) rgn_fail(3);
            return true;
        }
    if (rgn_is(addr, &lflags, sizeof(lflags))) rgn_fail(4);
    return false;
}

static void rgn_get_state(unsigned sv, unsigned shift, unsigned width) {
    drc_sget(sv);
    if (shift) { drc_iconst(shift); drc_b(0x76); }
    if (width < 4 && !(sv == SV_READDATA && !shift && rgn_rd_width <= width) && shift + width * 8 < 32) {
        drc_iconst(width == 1 ? 0xFFu : 0xFFFFu); drc_b(0x71);
    } else if (width < 4 && !shift && sv != SV_READDATA) {
        drc_iconst(width == 1 ? 0xFFu : 0xFFFFu); drc_b(0x71);
    }
}
/* the value to write is in a decoder's register */
static void rgn_put_state(unsigned sv, unsigned shift, unsigned width, unsigned from) {
    if (width == 4) drc_getl(from);
    else {
        const uint32_t m = (width == 1 ? 0xFFu : 0xFFFFu);
        drc_sget(sv); drc_iconst(~(m << shift)); drc_b(0x71);
        if (from < 8 && drc_cv_known[from]) drc_iconst((drc_cv_val[from] & m) << shift);
        else {
            drc_getl(from); drc_iconst(m); drc_b(0x71);
            if (shift) { drc_iconst(shift); drc_b(0x74); }
        }
        drc_b(0x72);
    }
    drc_sput_end(sv);
    if (sv == SV_READDATA) rgn_rd_width = 4;
    if (sv == SV_TYPE) drc_flag_type = -1;
}

/* push a segment's base */
static void rgn_seg_base(unsigned seg) {
    if (rgn_segs_dyn && seg != (unsigned)cs) { drc_iconst((uint32_t)(uintptr_t)&Segs.phys[seg]); drc_load32(); }
    else { rgn_seg_used |= 1u << seg; drc_iconst((uint32_t)Segs.phys[seg]); }
}

/* Push the entry of the page an address (on the stack, or the constant) is on;
 * branch to the slow path, the innermost label, when it has none or when the
 * access reaches into the next page. `addr` pushes the address again. */
template <typename A> static void rgn_page(const A& addr, bool is_const, uint32_t val, unsigned width, bool is_write) {
    const uint32_t tlb = is_write ? (uint32_t)(uintptr_t)&paging.tlb.write[0] : (uint32_t)(uintptr_t)&paging.tlb.read[0];
    if (width > 1) {
        const uint32_t limit = 0x1001u - width;
        if (is_const) { if ((val & 0xFFFu) >= limit) { drc_b(0x0C); drc_uleb(0); } }
        else { addr(); drc_iconst(0xFFF); drc_b(0x71); drc_iconst(limit); drc_b(0x4F); rgn_rare(); drc_b(0x0D); drc_uleb(0); }
    }
    if (is_const) drc_iconst((val >> 12) << 2);
    else { addr(); drc_iconst(12); drc_b(0x76); drc_iconst(2); drc_b(0x74); }
    rgn_load(0x28, 2, tlb);
    drc_teel(DRC_LOCAL_SCRATCH);
    drc_b(0x45); rgn_rare(); drc_b(0x0D); drc_uleb(0);
}
static void rgn_host_load(unsigned width)  { if (width == 1) drc_load8u(); else if (width == 2) drc_load16u(); else drc_load32(); }
static void rgn_host_store(unsigned width) { if (width == 1) drc_store8(); else if (width == 2) drc_store16(); else drc_store32(); }

static void rgn_slow_tail(void) {     /* arguments every slow path takes */
    if (!rgn_eip_known) rgn_fail(5);
    drc_iconst(rgn_eip);
    drc_sget(SV_CYCLES);
    drc_iconst((uint32_t)(uintptr_t)&rgn_now->dead);
}
static void rgn_take_cycles(void) {
    drc_iconst(drc_sv_addr(SV_CYCLES)); drc_load32();
    drc_sput_end(SV_CYCLES);
}

/* a checked memory access, with the branch to its fault taken in when it follows */
static int rgn_mem(const DRCIRRec* r, const DRCIRRec* end, unsigned width, bool is_write) {
    const DRCIRRec* br = r + 1;
    const bool fused = br < end && br->op == DRCIR_BR && br->a == 1 && br->b == FC_RETOP
                    && rgn_way_out((const DRCIRRec*)(uintptr_t)br->x, end);
    const bool k = drc_cv_known[FC_OP1]; const uint32_t v = drc_cv_val[FC_OP1];
    const auto addr = [] { drc_getl(FC_OP1); };
    rgn_open(0x02, LK_TMP);                 /* done */
    rgn_open(0x02, LK_TMP);                 /* slow */
    rgn_page(addr, k, v, width, is_write);
    drc_getl(DRC_LOCAL_SCRATCH); addr(); drc_b(0x6A);
    if (is_write) { drc_getl(FC_OP2); rgn_host_store(width); }
    else { rgn_host_load(width); drc_sput_end(SV_READDATA); }
    if (!fused) { drc_iconst(0); rgn_lset(FC_RETOP); }
    drc_b(0x0C); drc_uleb(1);
    rgn_end();
    addr();
    if (is_write) {
        drc_getl(FC_OP2);
        rgn_slow_tail();
        if (width == 1) RGN_CALL(rgn_slow_writeb, 5, 1); else if (width == 2) RGN_CALL(rgn_slow_writew, 5, 1); else RGN_CALL(rgn_slow_writed, 5, 1);
    } else {
        rgn_slow_tail();
        if (width == 1) RGN_CALL(rgn_slow_readb, 4, 1); else if (width == 2) RGN_CALL(rgn_slow_readw, 4, 1); else RGN_CALL(rgn_slow_readd, 4, 1);
        drc_iconst(drc_sv_addr(SV_READDATA)); rgn_host_load(width); drc_sput_end(SV_READDATA);
    }
    rgn_take_cycles();
    if (fused) {
        rgn_rare(); rgn_open(0x04, LK_TMP);
        rgn_leave_by((const DRCIRRec*)(uintptr_t)br->x, end);
        rgn_end();
    } else rgn_lset(FC_RETOP);
    rgn_end();
    if (!is_write) rgn_rd_width = width;
    drc_cv_known[FC_RETOP] = false;
    return fused ? 2 : 1;
}

static void rgn_call_class(uint32_t fn, unsigned nargs, unsigned hasret, uint8_t cls);

static void rgn_stack(const DRCIRRec* r, unsigned width, bool is_push) {
    const bool dyn = rgn_segs_dyn;
    if (!dyn) rgn_stack_used = true;
    const uint32_t mask = (uint32_t)cpu.stack.mask;
    const bool flat = !dyn && mask == 0xFFFFFFFFu;
    const auto push_mask = [&](bool inv) {
        if (dyn) { drc_iconst((uint32_t)(uintptr_t)(inv ? &cpu.stack.notmask : &cpu.stack.mask)); drc_load32(); }
        else drc_iconst(inv ? (uint32_t)cpu.stack.notmask : mask);
    };
    const auto moved = [&] {                 /* esp after the instruction */
        if (flat) { drc_sget(SV_REG0 + 4); drc_iconst(width); drc_b(is_push ? 0x6B : 0x6A); return; }
        drc_sget(SV_REG0 + 4); push_mask(true); drc_b(0x71);
        drc_sget(SV_REG0 + 4); drc_iconst(width); drc_b(is_push ? 0x6B : 0x6A); push_mask(false); drc_b(0x71);
        drc_b(0x72);
    };
    if (is_push) { moved(); drc_setl(DRC_LOCAL_V1); drc_getl(DRC_LOCAL_V1); }
    else drc_sget(SV_REG0 + 4);
    if (!flat) { push_mask(false); drc_b(0x71); }
    if (dyn || Segs.phys[ss]) { rgn_seg_base(ss); drc_b(0x6A); } else rgn_seg_used |= 1u << ss;
    drc_setl(DRC_LOCAL_V2);

    const auto addr = [] { drc_getl(DRC_LOCAL_V2); };
    rgn_open(0x02, LK_TMP);
    rgn_open(0x02, LK_TMP);
    rgn_page(addr, false, 0, width, is_push);
    drc_getl(DRC_LOCAL_SCRATCH); addr(); drc_b(0x6A);
    if (is_push) { drc_getl(FC_OP1); rgn_host_store(width); }
    else { rgn_host_load(width); rgn_lset(FC_RETOP); }
    if (rgn_paging) {
        /* the page may be missing: the helper does it all, for the guest's page fault handler can run in between */
        if (is_push) drc_getl(DRC_LOCAL_V1); else moved();
        drc_sput_end(SV_REG0 + 4);
        drc_b(0x0C); drc_uleb(1);
        rgn_end();
        const unsigned read = rgn_rd_width;
        rgn_call_class(r->x, r->b, r->c, RC_ALL);
        rgn_rd_width = std::max(read, rgn_rd_width);
        rgn_end();
        if (!is_push) drc_cv_known[FC_RETOP] = false;
        return;
    }
    drc_b(0x0C); drc_uleb(1);
    rgn_end();
    addr();
    if (is_push) drc_getl(FC_OP1);
    rgn_slow_tail();
    if (is_push) { if (width == 2) RGN_CALL(rgn_slow_pushw, 5, 0); else RGN_CALL(rgn_slow_pushd, 5, 0); }
    else { if (width == 2) RGN_CALL(rgn_slow_popw, 4, 1); else RGN_CALL(rgn_slow_popd, 4, 1); rgn_lset(FC_RETOP); }
    rgn_take_cycles();
    rgn_end();
    if (is_push) drc_getl(DRC_LOCAL_V1); else { moved(); drc_cv_known[FC_RETOP] = false; }
    drc_sput_end(SV_REG0 + 4);
}

/* a helper that is not emitted inline */
/* can it find a page of the guest's missing, and throw? (The checked accesses say so instead.) */
static bool drc_may_fault(uint32_t fn) {
    bool w;
    if (rgn_mem_width(fn, w)) return false;
    rgn_init_classes();
    const auto it = rgn_class.find(fn);
    return it == rgn_class.end() || it->second >= RC_MEM;
}

static uint32_t rgn_cur_op = 0;        /* drc_op_start of the instruction */
static void rgn_call_class(uint32_t fn, unsigned nargs, unsigned hasret, uint8_t cls) {
    uint32_t give = 0, take = 0; bool mem = false, all = false;
    if (cls == RC_MEM && rgn_paging) cls = RC_ALL;       /* an unchecked access can run the guest's page fault handler */
    switch (cls) {
    case RC_PURE: break;
    case RC_FLAGR: give = RGN_FLAGS; break;
    case RC_FLAGW: case RC_FILL: give = take = RGN_FLAGS; break;
    case RC_MULDIV: give = take = 0x5u; break;
    case RC_MULFILL: give = take = 0x5u | RGN_FLAGS; break;
    case RC_MEM: give = take = 1u << SV_CYCLES; mem = true; break;
    default: give = take = RGN_STATE | (1u << SV_READDATA); mem = all = true; break;
    }
    if (mem) {
        if (!rgn_eip_known) rgn_fail(5);
        rgn_store_eip();
        if (rgn_paging) drc_emit_op_start(rgn_cur_op);
    }
    /* the read-data word is only ever a helper's argument here */
    if (give & (1u << SV_READDATA)) { drc_sv_used |= 1u << SV_READDATA; drc_iconst(drc_sv_addr(SV_READDATA)); rgn_lget(DRC_LOCAL_SV + SV_READDATA); drc_store32(); give &= ~(1u << SV_READDATA); }
    rgn_spill(give);
    if (all) rgn_fpu_may_fault();
    for (unsigned i = 0; i < nargs; i++) drc_getl(FC_OP1 + i);
    rgn_call(fn, nargs, hasret);
    if (hasret) drc_setl(FC_RETOP);
    if (mem) {
        /* rgn_after_helper does nothing in nearly every case: only when one of its two reasons is there */
        drc_iconst((uint32_t)(uintptr_t)&rgn_now->dead); drc_load32();
        drc_iconst((uint32_t)(uintptr_t)&PIC_IRQCheck); drc_load32(); drc_b(0x72);
        rgn_rare(); drc_b(0x04); drc_b(0x40);
        drc_iconst((uint32_t)(uintptr_t)&rgn_now->dead); RGN_CALL(rgn_after_helper, 1, 0);
        drc_b(0x0B);
    }
    rgn_reload(take);
    if (all) { drc_sv_used |= 1u << SV_READDATA; rgn_rd_width = 4; }
}

/* lf_var1, lf_var2, the result and the type of a shift */
static void rgn_shift_flags(int type, uint32_t count, bool count_local) {
    drc_getl(DRC_LOCAL_V1); drc_sput_end(SV_VAR1);
    if (count_local) drc_getl(DRC_LOCAL_V2); else drc_iconst(count);
    drc_sput_end(SV_VAR2);
    drc_getl(FC_RETOP); drc_sput_end(SV_RES);
    drc_iconst((uint32_t)type); drc_sput_end(SV_TYPE);
}

static bool rgn_shift(const DRCIRRec* r) {
    const RgnShift* s = rgn_shift_of(r->x);
    if (!s) return false;
    const unsigned cl = s->kind >= 5 ? FC_OP3 : FC_OP2;
    const uint32_t m = s->bits == 32 ? 0xFFFFFFFFu : ((1u << s->bits) - 1);
    const auto masked = [&] { if (m != 0xFFFFFFFFu) { drc_iconst(m); drc_b(0x71); } };
    if (!drc_cv_known[cl]) {
        if (s->kind >= 5) return false;
        /* count & 31 is what the decoder passes; none leaves value and flags alone */
        const uint8_t op = s->kind == 0 ? 0x74 : s->kind == 1 ? 0x76 : s->kind == 2 ? 0x75 : s->kind == 3 ? 0x77 : 0x78;
        if (s->type < 0 && (s->bits == 32 || s->kind == 1)) {
            drc_getl(FC_OP1); masked(); drc_getl(FC_OP2); drc_b(op); drc_setl(FC_RETOP);
            return true;
        }
        if (s->bits != 32) return false;
        drc_getl(FC_OP1); drc_setl(DRC_LOCAL_V1);
        drc_getl(FC_OP2); drc_iconst(0xFF); drc_b(0x71); drc_setl(DRC_LOCAL_V2);
        drc_getl(DRC_LOCAL_V1); drc_getl(DRC_LOCAL_V2); drc_b(op); drc_setl(FC_RETOP);
        drc_getl(DRC_LOCAL_V2);
        rgn_open(0x04, LK_TMP);
        rgn_shift_flags(s->type, 0, true);
        rgn_end();
        drc_flag_type = -1;
        return true;
    }
    const uint32_t c = drc_cv_val[cl] & 31u;
    if (!c) { drc_getl(FC_OP1); masked(); drc_setl(FC_RETOP); return true; }
    uint32_t n = c;
    if (s->kind == 2 && s->bits != 32) {                  /* sign extended, at most the width */
        if (n > s->bits) n = s->bits;
        drc_getl(FC_OP1); drc_b(s->bits == 8 ? 0xC0 : 0xC1); drc_iconst(n); drc_b(0x75); masked();
    } else if (s->kind >= 5) {
        drc_getl(FC_OP1); drc_iconst(n); drc_b(s->kind == 5 ? 0x74 : 0x76);
        drc_getl(FC_OP2); drc_iconst(32 - n); drc_b(s->kind == 5 ? 0x76 : 0x74);
        drc_b(0x72);
    } else {
        static const uint8_t op[] = { 0x74, 0x76, 0x75, 0x77, 0x78 };
        drc_getl(FC_OP1); if (s->kind) masked();
        drc_iconst(n); drc_b(op[s->kind]); if (!s->kind) masked();
    }
    if (s->type < 0) { drc_setl(FC_RETOP); return true; }
    /* the result may share its register with the operand: keep both */
    drc_setl(DRC_LOCAL_RES);
    drc_getl(FC_OP1); masked(); drc_setl(DRC_LOCAL_V1);
    drc_getl(DRC_LOCAL_RES); drc_setl(FC_RETOP);
    rgn_shift_flags(s->type, n, false);
    drc_flag_type = s->type;
    return true;
}

/* every flag but carry and overflow into the flags word, as FillFlagsNoCFOF */
static void rgn_fill_flags(void) {
    if (drc_flag_type == t_UNKNOWN) return;
    rgn_spill(RGN_FLAGS);
    RGN_CALL(FillFlagsNoCFOF, 0, 0);
    rgn_reload(RGN_FLAGS);
}

/* 32-bit multiplications; the others go to their helpers */
static bool rgn_mul(const DRCIRRec* r) {
    const bool two = r->x == (uint32_t)(uintptr_t)dynrec_dimul_dword;
    const bool sig = r->x == (uint32_t)(uintptr_t)dynrec_imul_dword;
    if (!two && !sig && r->x != (uint32_t)(uintptr_t)dynrec_mul_dword) return false;
    rgn_fill_flags();
    const uint8_t ext = two || sig ? 0xAC : 0xAD;          /* i64.extend_i32_s / _u */
    if (two) drc_getl(FC_OP1); else drc_sget(SV_REG0);
    drc_b(ext);
    drc_getl(two ? FC_OP2 : FC_OP1);
    drc_b(ext);
    drc_b(0x7E); rgn_lset(RL_I64);                         /* i64.mul */
    rgn_lget(RL_I64); drc_b(0xA7);                         /* i32.wrap_i64 */
    if (two) drc_setl(FC_RETOP); else drc_sput_end(SV_REG0);
    if (!two) { rgn_lget(RL_I64); drc_b(0x42); drc_b(0x20); drc_b(0x88); drc_b(0xA7); drc_sput_end(SV_REG0 + 2); }   /* >> 32 */
    /* carry and overflow: does the product need more than the low half? */
    if (two) {          /* the helper's own bounds, which leave out both ends */
        rgn_lget(RL_I64); drc_b(0x42); drc_sleb((int32_t)0x80000000); drc_b(0x57);     /* i64.le_s */
        rgn_lget(RL_I64); drc_b(0x42); drc_sleb(0x7FFFFFFF); drc_b(0x59);              /* i64.ge_s */
        drc_b(0x72);
    } else if (sig) { rgn_lget(RL_I64); drc_sget(SV_REG0); drc_b(0xAC); drc_b(0x52); }     /* i64.ne */
    else { drc_sget(SV_REG0 + 2); drc_iconst(0); drc_b(0x47); }
    drc_iconst(FLAG_CF | FLAG_OF); drc_b(0x6C);
    drc_sget(SV_FLAGS);
    if (!two && !sig) {                                    /* mul sets zero by the low half */
        drc_iconst(~(FLAG_CF | FLAG_OF | FLAG_ZF)); drc_b(0x71); drc_b(0x72);
        drc_sget(SV_REG0); drc_b(0x45); drc_iconst(6); drc_b(0x74);
    } else { drc_iconst(~(FLAG_CF | FLAG_OF)); drc_b(0x71); }
    drc_b(0x72);
    drc_sput_end(SV_FLAGS);
    drc_iconst(t_UNKNOWN); drc_sput_end(SV_TYPE);
    drc_flag_type = t_UNKNOWN;
    return true;
}

static void rgn_kill(DrcRegion* g);
static uint32_t rgn_same_pages(DrcRegion* g);
#include "region_fpu_wasm.h"
static int rgn_fpu_known_top(void) { return rgn_fpu.on ? rgn_fpu.now.top : -1; }
static bool rgn_fpu_no_call(uint32_t fn) {
    if (!rgn_fpu.on) return false;
    const uint8_t op = rgn_fpu_op(fn);
    return op != FO_NONE && !rgn_fpu_generic(op);
}

static int rgn_emit_call(const DRCIRRec* r, const DRCIRRec* end) {
    bool w;
    rgn_cur_op = r->y;
    if (rgn_fpu_emit(r, end)) return 1;
    if (const unsigned width = rgn_mem_width(r->x, w)) return rgn_mem(r, end, width, w);
    if (const unsigned width = rgn_stack_width(r->x, w)) { rgn_stack(r, width, w); return 1; }
    rgn_cur_fn = r->x; rgn_cur_nargs = r->b; rgn_cur_ret = r->c;
    if (drc_emit_zf_inline(r->x, 0) || drc_emit_cf_inline(r->x, 0) || drc_emit_cond_inline(r->x, 0)
     || drc_emit_adcsbb_inline(r->x, 0) || drc_emit_flagop_inline(r->x, 0) || drc_emit_unop_inline(r->x, 0)) {
        return 1;
    }
    if (rgn_shift(r) || rgn_mul(r)) return 1;
    if (r->x == (uint32_t)(uintptr_t)dynrec_cwde) { drc_getl(FC_OP1); drc_b(0xC1); drc_setl(FC_RETOP); return 1; }
    if (r->x == (uint32_t)(uintptr_t)dynrec_cbw)  { drc_getl(FC_OP1); drc_b(0xC0); drc_iconst(0xFFFF); drc_b(0x71); drc_setl(FC_RETOP); return 1; }
    if (r->x == (uint32_t)(uintptr_t)dynrec_cdq)  { drc_getl(FC_OP1); drc_iconst(31); drc_b(0x75); drc_setl(FC_RETOP); return 1; }
    if (r->x == (uint32_t)(uintptr_t)dynrec_not_dword) { drc_getl(FC_OP1); drc_iconst(0xFFFFFFFFu); drc_b(0x73); drc_setl(FC_RETOP); return 1; }
    if (const int check = drc_push_fpu_check(r->x)) {
        if (check == 2) {
            rgn_rare(); drc_b(0x04); drc_b(0x7F);
            if (!rgn_eip_known) rgn_fail(5);
            /* it notes the instruction and its operand's address (FPU_RecordExceptionContextFromDynCPU) */
            rgn_store_eip(); rgn_spill(RGN_REGS);
            for (unsigned i = 0; i < r->b; i++) drc_getl(FC_OP1 + i);
            rgn_call(r->x, r->b, r->c);
            drc_b(0x05); drc_iconst(0); drc_b(0x0B);
        }
        drc_setl(FC_RETOP);
        return 1;
    }
    if (drc_push_limit_check(r)) {
        rgn_rare(); rgn_open(0x04, LK_TMP);
        const unsigned read = rgn_rd_width;
        rgn_call_class(r->x, r->b, r->c, RC_ALL);
        rgn_rd_width = std::max(read, rgn_rd_width);
        drc_b(0x05); drc_iconst(0); drc_setl(FC_RETOP);
        rgn_end();
        drc_cv_known[FC_RETOP] = false;
        return 1;
    }
    const auto it = rgn_class.find(r->x);
    if (it == rgn_class.end()) { rgn_fail(6); return 1; }
    const int after = rgn_flag_after_call(r->x, rgn_c, drc_flag_type);
    rgn_call_class(r->x, r->b, r->c, it->second);
    drc_flag_type = after;
    return 1;
}

/* emit one record (never a node's last); returns how many it took */
static int rgn_rec(const DRCIRRec* r, const DRCIRRec* end) {
    unsigned sv, shift;
    /* what becomes a constant needs no code */
    memcpy(rgn_c.known, drc_cv_known, sizeof(rgn_c.known)); memcpy(rgn_c.val, drc_cv_val, sizeof(rgn_c.val));
    RgnConst next = rgn_c;
    rgn_step(r, next, rgn_eip_known, rgn_eip);
    const auto fold = [&]() -> bool {
        if (!next.known[r->a]) return false;
        const int seg = r->op == DRCIR_LOADW || r->op == DRCIR_ADDMEM ? rgn_seg_of(r->x) : -1;
        if (seg >= 0) rgn_seg_used |= 1u << seg;
        rgn_known(r->a, next.val[r->a]);
        return true;
    };
    switch (r->op) {
    case DRCIR_MOVRR: if (!fold()) { drc_getl(r->b); drc_setl(r->a); } break;
    case DRCIR_MOVI: fold(); break;
    case DRCIR_LOADW:
        if (fold()) break;
        if (rgn_is_eip(r->x)) { rgn_lget(RL_EIP); if (!r->b) { drc_iconst(0xFFFF); drc_b(0x71); } }
        else if (rgn_fpu_status(r)) {}
        else if (rgn_state_at(r->x, r->b ? 4 : 2, sv, shift)) rgn_get_state(sv, shift, r->b ? 4 : 2);
        else { drc_iconst(r->x); if (r->b) drc_load32(); else drc_load16u(); }
        drc_setl(r->a);
        break;
    case DRCIR_LOADB:
        if (rgn_state_at(r->x, 1, sv, shift)) rgn_get_state(sv, shift, 1);
        else { drc_iconst(r->x); drc_load8u(); }
        drc_setl(r->a);
        break;
    case DRCIR_STOREW:
        if (rgn_is_eip(r->x)) {
            const bool k = drc_cv_known[r->a]; const uint32_t v = drc_cv_val[r->a];
            if (k && (r->b || rgn_eip_known)) { rgn_eip = r->b ? v : ((rgn_eip & 0xFFFF0000u) | (v & 0xFFFFu)); rgn_eip_known = true; break; }
            if (!r->b) {
                if (rgn_eip_known) drc_iconst(rgn_eip); else rgn_lget(RL_EIP);
                drc_iconst(0xFFFF0000u); drc_b(0x71); drc_getl(r->a); drc_iconst(0xFFFF); drc_b(0x71); drc_b(0x72);
            } else drc_getl(r->a);
            rgn_lset(RL_EIP); rgn_eip_known = false;
            break;
        }
        if (rgn_seg_of(r->x) >= 0) { rgn_fail(7); break; }
        if (rgn_state_at(r->x, r->b ? 4 : 2, sv, shift)) { rgn_put_state(sv, shift, r->b ? 4 : 2, r->a); break; }
        drc_iconst(r->x); drc_getl(r->a);
        if (r->b) drc_store32(); else drc_store16();
        break;
    case DRCIR_STOREB:
        if (rgn_state_at(r->x, 1, sv, shift)) { rgn_put_state(sv, shift, 1, r->a); break; }
        drc_iconst(r->x); drc_getl(r->a); drc_store8();
        break;
    case DRCIR_EXT:
        if (fold()) break;
        drc_getl(r->a);
        if (r->b) drc_b(r->c == 8 ? 0xC0 : 0xC1);
        else { drc_iconst(r->c == 8 ? 0xFF : 0xFFFF); drc_b(0x71); }
        drc_setl(r->a);
        break;
    case DRCIR_ADDMEM: {
        if (fold()) break;
        const int seg = rgn_seg_of(r->x);
        if (seg >= 0 && !rgn_segs_dyn && !Segs.phys[seg]) { rgn_seg_used |= 1u << seg; break; }
        drc_getl(r->a);
        if (seg >= 0) rgn_seg_base((unsigned)seg);
        else if (rgn_is_eip(r->x)) { rgn_fail(12); break; }
        else if (rgn_state_at(r->x, 4, sv, shift)) drc_sget(sv);
        else { drc_iconst(r->x); drc_load32(); }
        drc_b(0x6A); drc_setl(r->a);
        break;
    }
    case DRCIR_ADDI: if (fold()) break; drc_getl(r->a); drc_iconst(r->x); drc_b(0x6A); drc_setl(r->a); break;
    case DRCIR_ANDI: if (fold()) break; drc_getl(r->a); drc_iconst(r->x); drc_b(0x71); drc_setl(r->a); break;
    case DRCIR_BOOL: if (fold()) break; drc_getl(r->a); drc_b(0x45); drc_b(0x45); drc_setl(r->a); break;
    case DRCIR_SHRI: if (fold()) break; drc_getl(r->a); drc_iconst(r->b); drc_b(0x76); drc_setl(r->a); break;
    case DRCIR_LEA2:
        if (fold()) break;
        if (drc_cv_known[r->a]) {                 /* a flat segment's base, usually zero */
            const uint32_t k = drc_cv_val[r->a] + r->x;
            drc_getl(r->b); if (r->c) { drc_iconst(r->c); drc_b(0x74); }
            if (k) { drc_iconst(k); drc_b(0x6A); }
        } else {
            drc_getl(r->a); drc_getl(r->b); if (r->c) { drc_iconst(r->c); drc_b(0x74); }
            drc_b(0x6A);
            if (r->x) { drc_iconst(r->x); drc_b(0x6A); }
        }
        drc_setl(r->a);
        break;
    case DRCIR_LEA1:
        if (fold()) break;
        drc_getl(r->a);
        if (r->c) { drc_iconst(r->c); drc_b(0x74); }
        if (r->x) { drc_iconst(r->x); drc_b(0x6A); }
        drc_setl(r->a);
        break;
    case DRCIR_STOREI:
        if (r->x == (uint32_t)(uintptr_t)&cache.block.running) break;   /* told at the ways out that need it */
        if (rgn_is_eip(r->x)) { rgn_eip = r->y; rgn_eip_known = true; break; }
        if (rgn_seg_of(r->x) >= 0) { rgn_fail(7); break; }
        if (rgn_state_at(r->x, 4, sv, shift)) {
            drc_iconst(r->y); drc_sput_end(sv);
            if (sv == SV_TYPE) drc_flag_type = r->y < (uint32_t)t_LASTFLAG ? (int)r->y : -1;
            if (sv == SV_READDATA) rgn_rd_width = 4;
            break;
        }
        drc_iconst(r->x); drc_iconst(r->y); drc_store32();
        break;
    case DRCIR_ADDDIR:
        if (rgn_is_eip(r->x)) {
            if (!rgn_eip_known) { rgn_fail(8); break; }
            rgn_eip = r->b ? rgn_eip + r->y : ((rgn_eip & 0xFFFF0000u) | ((rgn_eip + r->y) & 0xFFFFu));
            break;
        }
        if (rgn_state_at(r->x, r->b ? 4 : 2, sv, shift)) {
            drc_sget(sv);
            if (r->b) { drc_iconst(r->y); drc_b(0x6A); }
            else {                                    /* only that half moves */
                if (shift) { rgn_fail(9); break; }
                drc_iconst(0xFFFF0000u); drc_b(0x71);
                drc_sget(sv); drc_iconst(r->y); drc_b(0x6A); drc_iconst(0xFFFF); drc_b(0x71);
                drc_b(0x72);
            }
            drc_sput_end(sv);
            if (sv == SV_TYPE) drc_flag_type = -1;
            break;
        }
        drc_iconst(r->x); drc_iconst(r->x);
        if (r->b) drc_load32(); else drc_load16u();
        drc_iconst(r->y); drc_b(0x6A);
        if (r->b) drc_store32(); else drc_store16();
        break;
    case DRCIR_CALL: return rgn_emit_call(r, end);
    case DRCIR_SIMPLE: drc_emit_simple(r->x); break;
    case DRCIR_BR:                                    /* to a way out; others end their node */
        if (r->a == 1 && drc_cv_known[r->b] && !drc_cv_val[r->b]) break;
        rgn_cond(r);
        rgn_rare(); rgn_open(0x04, LK_TMP);
        rgn_leave_by((const DRCIRRec*)(uintptr_t)r->x, end);
        rgn_end();
        break;
    default: rgn_fail(10); break;
    }
    return 1;
}

/* the decoder's registers that are constants, for the next node */
static void rgn_flush_consts(void) {
    for (unsigned l = 0; l < 8; l++)
        if (drc_cv_known[l]) { drc_iconst(drc_cv_val[l]); drc_cv_known[l] = false; rgn_lset(l); }
}

/* what is still to be emitted, last first */
enum { RA_TREE, RA_GOTO, RA_END, RA_DISP };
struct RgnAct { uint8_t kind; int node, to; };
static std::vector<RgnAct> rgn_acts;

/* is s emitted right where it is entered (its only way in, and forward)? */
static INLINE bool rgn_inline(int from, int s) {
    return rgn_nodes[s].rpo > rgn_nodes[from].rpo && rgn_nodes[s].nfwd < 2;
}
static void rgn_jump(uint8_t op, int from, int s) {
    if (rgn_nodes[s].rpo <= rgn_nodes[from].rpo) rgn_br(op, LK_LOOP, (uint32_t)s);
    else rgn_br(op, LK_BLOCK, (uint32_t)s);
}

static uint32_t rgn_jump_depth(int from, int s) {
    return rgn_depth(rgn_nodes[s].rpo <= rgn_nodes[from].rpo ? LK_LOOP : LK_BLOCK, (uint32_t)s);
}

/* a computed jump (the address is in RL_EIP) to the nodes known for it */
static void rgn_switch(int i) {
    std::vector<std::pair<uint32_t,int>> to;
    for (const auto& t : rgn_nodes[i].sw) if (t.second >= 0) to.push_back(t);
    if (to.size() > 3)
        for (unsigned bits = 2; bits <= 7; bits++) for (unsigned shift = 0; shift < 12; shift++) {
            const uint32_t mask = (1u << bits) - 1;
            if (to.size() > mask + 1) continue;
            std::vector<int> at(mask + 1, -1);
            bool ok = true;
            for (const auto& t : to) { int& a = at[(t.first >> shift) & mask]; if (a >= 0) { ok = false; break; } a = (int)(&t - &to[0]); }
            if (!ok) continue;
            /* these bits tell them apart: check the address, then branch */
            uint32_t* table = (uint32_t*)malloc((mask + 1) * 4);
            if (!table) { rgn_fail(13); return; }
            rgn_now->tables.push_back(table);
            for (uint32_t k = 0; k <= mask; k++) table[k] = at[k] >= 0 ? to[(size_t)at[k]].first : 0xFFFFFFFFu;
            rgn_lget(RL_EIP); if (shift) { drc_iconst(shift); drc_b(0x76); }
            drc_iconst(mask); drc_b(0x71); drc_teel(DRC_LOCAL_SCRATCH);
            drc_iconst(2); drc_b(0x74); rgn_load(0x28, 2, (uint32_t)(uintptr_t)table);
            rgn_lget(RL_EIP); drc_b(0x47);
            rgn_br(0x0D, LK_DISP);
            drc_getl(DRC_LOCAL_SCRATCH);
            drc_b(0x0E); drc_uleb(mask + 1);
            for (uint32_t k = 0; k <= mask; k++) drc_uleb(at[k] >= 0 ? rgn_jump_depth(i, to[(size_t)at[k]].second) : rgn_depth(LK_DISP));
            drc_uleb(rgn_depth(LK_DISP));
            return;
        }
    for (const auto& t : to) {
        rgn_lget(RL_EIP); drc_iconst(t.first); drc_b(0x46);
        rgn_jump(0x0D, i, t.second);
    }
    rgn_br(0x0C, LK_DISP);
}

static void rgn_emit_node(int i) {
    const RgnNode& n = rgn_nodes[i];
    const CacheBlockDynRec* b = rgn_insts[n.inst].b;
    const DRCIRRec* end = rgn_ir_end(b);
    if (n.loop) { rgn_open(0x03, LK_LOOP, (uint32_t)i); rgn_acts.push_back(RgnAct{ RA_END, 0, 0 }); }
    for (size_t k = n.kids.size(); k-- > 0;) {
        rgn_open(0x02, LK_BLOCK, (uint32_t)n.kids[k]);
        rgn_acts.push_back(RgnAct{ RA_TREE, n.kids[k], 0 });
        rgn_acts.push_back(RgnAct{ RA_END, 0, 0 });
    }
    memset(drc_cv_known, 0, sizeof(drc_cv_known));
    rgn_eip = n.eip; rgn_eip_known = true;
    rgn_rd_width = 4;
    drc_flag_type = n.flag_in < 0 ? -1 : n.flag_in;
    rgn_fpu_node_begins(i);
    const DRCIRRec* r = n.first;
    while (r < n.last && !rgn_failed) r += rgn_rec(r, end);
    rgn_fpu_node_ends(i);
    if (rgn_failed) return;
    if (drc_flag_type != rgn_node_flag_out(n)) { rgn_fail(11); return; }

    switch (n.term) {
    case RT_FALL:
        rgn_flush_consts();
        rgn_acts.push_back(RgnAct{ RA_GOTO, i, n.succ[0] });
        break;
    case RT_BR: {
        rgn_cond(n.last); drc_setl(DRC_LOCAL_SCRATCH);
        rgn_flush_consts();
        int yes = n.succ[0], no = n.succ[1];
        drc_getl(DRC_LOCAL_SCRATCH);
        if (rgn_inline(i, yes) && !rgn_inline(i, no)) { drc_b(0x45); std::swap(yes, no); }
        rgn_acts.push_back(RgnAct{ RA_GOTO, i, no });
        if (!rgn_inline(i, yes)) rgn_jump(0x0D, i, yes);
        else {
            rgn_open(0x04, LK_TMP);
            rgn_acts.push_back(RgnAct{ RA_END, 0, 0 });
            rgn_acts.push_back(RgnAct{ RA_TREE, yes, 0 });
        }
        break;
    }
    case RT_JMP:
        if (n.succ[0] >= 0) { rgn_flush_consts(); rgn_acts.push_back(RgnAct{ RA_GOTO, i, n.succ[0] }); break; }
        /* bit 0: it leads into another page, so the link may be out of date */
        drc_iconst(n.last->x | (drc_leaves_page(b, rgn_ir(b), n.last) ? 1u : 0u)); rgn_lset(RL_LINK);
        drc_iconst((uint32_t)(uintptr_t)b); rgn_lset(RL_RUN);
        rgn_set_eip(); rgn_fpu_describe();
        rgn_br(0x0C, LK_LINK);
        break;
    case RT_RETDISP:
        rgn_set_eip(); rgn_fpu_describe();
        if (!n.sw.empty()) { rgn_flush_consts(); rgn_switch(i); break; }
        if (n.succ[0] < 0) { rgn_br(0x0C, LK_DISP); break; }
        rgn_flush_consts();
        rgn_lget(RL_EIP); drc_iconst(n.ret_eip); drc_b(0x46);
        rgn_acts.push_back(RgnAct{ RA_DISP, 0, 0 });
        if (!rgn_inline(i, n.succ[0])) rgn_jump(0x0D, i, n.succ[0]);
        else {
            rgn_open(0x04, LK_TMP);
            rgn_acts.push_back(RgnAct{ RA_END, 0, 0 });
            rgn_acts.push_back(RgnAct{ RA_TREE, n.succ[0], 0 });
        }
        break;
    case RT_RET:
        drc_getl(FC_RETOP); rgn_lset(RL_RET);
        rgn_set_eip(); rgn_fpu_describe();
        rgn_br(0x0C, LK_RET);
        break;
    }
}

static void rgn_emit_body(void) {
    rgn_labels.clear(); rgn_acts.clear(); rgn_unlikely.clear();
    drc_buf.clear();
    rgn_open(0x02, LK_RET); rgn_open(0x02, LK_LINK); rgn_open(0x02, LK_DISP);
    if (rgn_fpu.on) rgn_open(0x02, LK_QUIT);
    rgn_open(0x02, LK_EXC);
    rgn_acts.push_back(RgnAct{ RA_TREE, 0, 0 });
    while (!rgn_acts.empty() && !rgn_failed) {
        const RgnAct a = rgn_acts.back(); rgn_acts.pop_back();
        switch (a.kind) {
        case RA_TREE: rgn_emit_node(a.node); break;
        case RA_END: rgn_end(); break;
        case RA_DISP: rgn_br(0x0C, LK_DISP); break;
        case RA_GOTO:
            if (rgn_inline(a.node, a.to)) rgn_acts.push_back(RgnAct{ RA_TREE, a.to, 0 });
            else rgn_jump(0x0C, a.node, a.to);
            break;
        }
    }
    if (rgn_failed) return;
    drc_b(0x00);                                      /* unreachable */
    rgn_eip_known = false;

    rgn_end();                                        /* a fault or an exception */
    rgn_spill(RGN_STATE); rgn_store_eip(); rgn_fpu_write_back();
    rgn_lget(RL_X1); rgn_lget(RL_X2);
    RGN_CALL(DynRunException, 2, 1);
    drc_b(0x0F);

    if (rgn_fpu.on) {
        rgn_end();                                    /* a floating point instruction for its helper */
        rgn_spill(RGN_STATE); rgn_store_eip(); rgn_fpu_write_back();
        drc_iconst((uint32_t)(uintptr_t)rgn_now); rgn_lget(RL_X1);
        RGN_CALL(rgn_fpu_left, 2, 0);
        drc_emit_ret_dispatch();
        drc_b(0x0F);
    }

    rgn_end();                                        /* a return to somewhere outside */
    rgn_spill(RGN_STATE); rgn_store_eip(); rgn_fpu_write_back();
    drc_emit_ret_dispatch();
    drc_b(0x0F);

    rgn_end();                                        /* a jump to a block outside */
    rgn_spill(RGN_STATE); rgn_store_eip(); rgn_fpu_write_back();
    drc_iconst((uint32_t)(uintptr_t)&cache.block.running); rgn_lget(RL_RUN); drc_store32();
    rgn_lget(RL_LINK); drc_iconst(1); drc_b(0x71);
    drc_b(0x04); drc_b(0x40);
    rgn_lget(RL_LINK); drc_iconst(1); drc_b(0x6B); drc_teel(DRC_LOCAL_SCRATCH);
    rgn_load(0x28, 2, (uint32_t)(offsetof(CacheBlockDynRec, link[0].gen) - offsetof(CacheBlockDynRec, link[0].to)));
    drc_iconst((uint32_t)(uintptr_t)&drc_dispatch_gen); drc_load32(); drc_b(0x47);
    drc_b(0x04); drc_b(0x40);
    drc_getl(DRC_LOCAL_SCRATCH); rgn_lget(RL_RUN); drc_b(0x6B); drc_iconst((uint32_t)offsetof(CacheBlockDynRec, link[0].to)); drc_b(0x47);
    drc_iconst(BR_Link1); drc_b(0x6A); drc_b(0x0F);
    drc_b(0x0B); drc_b(0x0B);
    rgn_lget(RL_LINK); drc_iconst(0xFFFFFFFEu); drc_b(0x71); drc_load32();
    rgn_load(0x28, 2, (uint32_t)offsetof(CacheBlockDynRec, cache.xstart));
    drc_iconst(0x7FFFFFFF); drc_b(0x71);
    drc_teel(DRC_LOCAL_SCRATCH); drc_b(0x45);
    drc_b(0x04); drc_b(0x40); drc_iconst(BR_Normal); drc_b(0x0F); drc_b(0x0B);
    drc_getl(DRC_LOCAL_SCRATCH);
    drc_b(0x13); drc_uleb(DRC_TYPE_BLOCK); drc_b(0x00);

    rgn_end();                                        /* back to the core */
    rgn_spill(RGN_STATE); rgn_store_eip(); rgn_fpu_write_back();
    rgn_lget(RL_RET);
    drc_b(0x0B);
}

/* the entry: is everything the region takes for granted so? then load its state */
static void rgn_emit_entry(std::vector<uint8_t>& out, uint32_t eip, uint32_t own) {
    std::vector<uint8_t> save; save.swap(drc_buf);
    drc_emit_irq_check();
    const auto differs = [](uint32_t addr, uint32_t v, bool first) {
        drc_iconst(addr); drc_load32(); drc_iconst(v); drc_b(0x73);
        if (!first) drc_b(0x72);
    };
    differs((uint32_t)(uintptr_t)&reg_eip, eip, true);
    rgn_seg_used |= 1u << cs;
    for (unsigned s = 0; s < 6; s++)
        if (rgn_seg_used & (1u << s)) differs((uint32_t)(uintptr_t)&Segs.phys[s], (uint32_t)Segs.phys[s], false);
    if (rgn_stack_used) differs((uint32_t)(uintptr_t)&cpu.stack.mask, (uint32_t)cpu.stack.mask, false);
    drc_iconst((uint32_t)(uintptr_t)&paging.enabled); drc_load8u(); drc_iconst(rgn_paging ? 1 : 0); drc_b(0x73); drc_b(0x72);
    drc_b(0x04); drc_b(0x40);
    drc_iconst(own & 0x7FFFFFFFu);
    drc_b(0x13); drc_uleb(DRC_TYPE_BLOCK); drc_b(0x00);
    drc_b(0x0B);
    if (rgn_paging) {
        drc_iconst((uint32_t)(uintptr_t)&drc_dispatch_gen); drc_load32();
        drc_iconst((uint32_t)(uintptr_t)&rgn_now->map_gen); drc_load32(); drc_b(0x47);
        drc_b(0x04); drc_b(0x40);
        drc_iconst((uint32_t)(uintptr_t)rgn_now); RGN_CALL(rgn_same_pages, 1, 1); drc_b(0x45);
        drc_b(0x04); drc_b(0x40);
        drc_iconst(own & 0x7FFFFFFFu);
        drc_b(0x13); drc_uleb(DRC_TYPE_BLOCK); drc_b(0x00);
        drc_b(0x0B);
        drc_b(0x0B);
    }
    rgn_fpu_entry(own);
    rgn_reload(RGN_STATE);
    out.swap(drc_buf);
    drc_buf.swap(save);
}

static void rgn_uleb(std::vector<uint8_t>& s, uint32_t v) { do { uint8_t b = v & 0x7f; v >>= 7; if (v) b |= 0x80; s.push_back(b); } while (v); }
static void rgn_section(uint8_t id, const std::vector<uint8_t>& s) { drc_b(id); drc_uleb((uint32_t)s.size()); drc_buf.insert(drc_buf.end(), s.begin(), s.end()); }

/* wrap entry and body (in drc_buf) into a module */
static void rgn_module(const std::vector<uint8_t>& entry, uint32_t eip) {
    std::vector<uint8_t> body; body.swap(drc_buf);
    drc_buf.clear();
    static const uint8_t hdr[8] = {0x00,0x61,0x73,0x6D,0x01,0x00,0x00,0x00};
    drc_buf.insert(drc_buf.end(), hdr, hdr + 8);
    std::vector<uint8_t> s;
    /* types: 0 the block's, then 0..5 arguments with a result, 0..5 without */
    s.push_back(13);
    for (int v = 0; v < 13; v++) {
        const unsigned nargs = v == 0 ? 0 : (unsigned)(v - 1) % 6, ret = v < 7 ? 1 : 0;
        s.push_back(0x60); s.push_back((uint8_t)nargs);
        for (unsigned i = 0; i < nargs; i++) s.push_back(0x7F);
        s.push_back((uint8_t)ret); if (ret) s.push_back(0x7F);
    }
    rgn_section(0x01, s);
    s.clear();
    rgn_uleb(s, (uint32_t)(2 + rgn_imports.size()));
    static const uint8_t env[] = { 1,'e',1,'t',0x01,0x70,0x00,0x00, 1,'e',1,'m',0x02,0x00,0x00 };
    s.insert(s.end(), env, env + sizeof(env));
    for (const RgnImport& im : rgn_imports) {
        char name[16];
        const int n = snprintf(name, sizeof(name), "%u", (unsigned)im.fn);
        s.push_back(1); s.push_back('f'); s.push_back((uint8_t)n);
        s.insert(s.end(), name, name + n);
        s.push_back(0x00); s.push_back((uint8_t)((im.hasret ? 1 : 7) + im.nargs));
    }
    rgn_section(0x02, s);
    s.clear(); s.push_back(1); s.push_back(DRC_TYPE_BLOCK);
    rgn_section(0x03, s);
    s.clear(); s.push_back(1); s.push_back(1); s.push_back('f'); s.push_back(0x00); rgn_uleb(s, (uint32_t)rgn_imports.size());
    rgn_section(0x07, s);
    std::vector<uint8_t> f;
    f.push_back(rgn_fpu.on ? 3 : 2); rgn_uleb(f, RL_COUNT); f.push_back(0x7F); f.push_back(1); f.push_back(0x7E);
    if (rgn_fpu.on) { rgn_uleb(f, RL_END - RL_F0); f.push_back(0x7C); }
    f.insert(f.end(), entry.begin(), entry.end());
    f.insert(f.end(), body.begin(), body.end());
    if (rgn_tune.hint) {       /* compile it with the optimiser at once */
        static const char nm[] = "metadata.code.compilation_priority";
        s.clear(); s.push_back((uint8_t)(sizeof(nm) - 1)); s.insert(s.end(), nm, nm + sizeof(nm) - 1);
        s.push_back(1); rgn_uleb(s, (uint32_t)rgn_imports.size()); s.push_back(0); s.push_back(2); s.push_back(0); s.push_back(0);
        rgn_section(0x00, s);
    }
    if (!rgn_unlikely.empty()) {
        static const char nm[] = "metadata.code.branch_hint";
        s.clear(); s.push_back((uint8_t)(sizeof(nm) - 1)); s.insert(s.end(), nm, nm + sizeof(nm) - 1);
        s.push_back(1); rgn_uleb(s, (uint32_t)rgn_imports.size()); rgn_uleb(s, (uint32_t)rgn_unlikely.size());
        const uint32_t at = (uint32_t)(f.size() - body.size());
        for (const uint32_t u : rgn_unlikely) { rgn_uleb(s, at + u); s.push_back(1); s.push_back(0); }
        rgn_section(0x00, s);
    }
    s.clear(); s.push_back(1); rgn_uleb(s, (uint32_t)f.size());
    s.insert(s.end(), f.begin(), f.end());
    rgn_section(0x0A, s);
    /* a name, for the browser's profiler: r<eip> */
    char name[24];
    const int n = snprintf(name, sizeof(name), "r%x", (unsigned)eip);
    s.clear(); s.push_back(4); s.insert(s.end(), { 'n','a','m','e' });
    std::vector<uint8_t> m; m.push_back(1); rgn_uleb(m, (uint32_t)rgn_imports.size()); m.push_back((uint8_t)n); m.insert(m.end(), name, name + n);
    s.push_back(1); rgn_uleb(s, (uint32_t)m.size()); s.insert(s.end(), m.begin(), m.end());
    rgn_section(0x00, s);
}

/* ------------------------------------------------------------------ */
/* making regions and taking them out of use                           */
/* ------------------------------------------------------------------ */

/* Blocks that get cleared while they are in regions are waited for longer the
 * next time: code that is patched all the time is not worth compiling twice. */
static uint8_t rgn_kills[4096];
static INLINE uint8_t& rgn_kills_of(uint32_t ip) { return rgn_kills[(ip ^ (ip >> 12)) & 4095]; }
static uint32_t drc_region_heat(uint32_t ip) {
    static bool asked = false;
    if (!asked) {
        asked = true;
        #define T(n) rgn_tune.n = (uint32_t)drc_tune(#n, (int)rgn_tune.n)
        T(heat); T(cold_div); T(max_blocks); T(max_recs); T(max_depth); T(max_callee); T(max_grow); T(small); T(hint); T(rare); T(fpu);
        #undef T
    }
    return rgn_tune.heat << rgn_kills_of(ip); }
/* a block that ran less is left out of regions */
static INLINE uint32_t rgn_cold(const CacheBlockDynRec* b) { return b->drc.heat0 / 64; }

/* regions out of use whose code may still be running */
static std::vector<DrcRegion*> rgn_graves;

/* the seed's address leads into the region, or to the seed's own function */
static void rgn_attach(DrcRegion* g) {
    CacheBlockDynRec* s = g->seed;
    g->map_gen = 0;
    s->drc.own = g;
    s->drc.hot = 1; s->drc.heat = RGN_NEVER;
    s->cache.xstart = (uint8_t*)(uintptr_t)(DRC_XSTART_TAG | g->slot);
    drc_dispatch_update(s);
}
static void rgn_detach(DrcRegion* g) {
    g->dead = 1;
    CacheBlockDynRec* s = g->seed;
    if (s->drc.own != g) return;
    s->drc.own = NULL;
    s->drc.hot = 0; s->drc.heat = s->drc.heat0;
    s->cache.xstart = (uint8_t*)(uintptr_t)s->drc.fn;
    drc_dispatch_update(s);
}

static void rgn_kill(DrcRegion* g) {
    rgn_detach(g);
    for (CacheBlockDynRec* b : g->members) {
        std::vector<DrcRegion*>& v = *b->drc.regions;
        for (size_t i = 0; i < v.size(); i++) if (v[i] == g) { v[i] = v.back(); v.pop_back(); break; }
    }
    g->members.clear();
    drc_wasm_release((int)g->slot);
    drc_note_region_dead();
    rgn_graves.push_back(g);
}

static void drc_regions_forget(CacheBlockDynRec* b) {
    if (b->drc.regions) {
        while (!b->drc.regions->empty()) rgn_kill(b->drc.regions->back());
        delete b->drc.regions;
        b->drc.regions = NULL;
    }
}

/* Patched code. Games switch a few instructions between two forms again and
 * again (the Build engine does for translucent walls, a hundred times a
 * second). A block whose code changed is put aside with its function and its
 * regions, and taken back when its bytes are there again. */
static std::unordered_map<uint32_t, std::vector<CacheBlockDynRec*>> drc_parked;
static size_t   drc_parked_count = 0;
static uint32_t drc_serial = 0;
#define DRC_PARK_VERSIONS 4u
#define DRC_PARK_MAX      2048u

/* called with every new block: note the code it was made from */
static void drc_block_made(CodePageHandlerDynRec* h, CacheBlockDynRec* b, uint32_t ip) {
    b->drc.big = cpu.code.big ? 1 : 0;
    b->drc.serial = ++drc_serial;
    const HostPt mem = get_tlb_read(ip);
    if (b->crossblock || !mem || b->page.end < b->page.start) return;
    const size_t n = (size_t)(b->page.end - b->page.start) + 1;
    b->drc.bytes = (uint8_t*)malloc(n * 2);
    if (!b->drc.bytes) return;
    memcpy(b->drc.bytes, mem + ip, n);
    for (size_t i = 0; i < n; i++) b->drc.bytes[n + i] = h->invalidation_map && h->invalidation_map[b->page.start + i];
}

static void drc_drop_parked(CacheBlockDynRec* b) {
    if (!b->drc.parked) return;
    const auto it = drc_parked.find(b->drc.ip);
    if (it != drc_parked.end()) {
        std::vector<CacheBlockDynRec*>& v = it->second;
        const auto at = std::find(v.begin(), v.end(), b);
        if (at != v.end()) { v.erase(at); drc_parked_count--; }
        if (v.empty()) drc_parked.erase(it);
    }
    b->drc.parked = 0;
    free(b->drc.mask); b->drc.mask = NULL;
    drc_release_block_code(b);
}

static void drc_park_block(CacheBlockDynRec* b) {
    if (drc_parked_count >= DRC_PARK_MAX) {       /* a new program, most likely */
        std::vector<CacheBlockDynRec*> all;
        for (const auto& e : drc_parked) all.insert(all.end(), e.second.begin(), e.second.end());
        for (CacheBlockDynRec* o : all) drc_drop_parked(o);
    }
    const size_t n = (size_t)(b->page.end - b->page.start) + 1;
    if (b->cache.wmapmask) {
        b->drc.mask = (uint8_t*)calloc(1, n);
        if (b->drc.mask) for (size_t i = 0; i < b->cache.masklen; i++) {
            const size_t at = (size_t)b->cache.maskstart - b->page.start + i;
            if (at < n) b->drc.mask[at] = b->cache.wmapmask[i];
        }
    }
    b->drc.parked = 1;
    uint8_t& k = rgn_kills_of(b->drc.ip); if (k < 7) k++;
    if (b->drc.regions) for (DrcRegion* g : *b->drc.regions) { g->parked++; rgn_detach(g); }
    std::vector<CacheBlockDynRec*>& v = drc_parked[b->drc.ip];
    v.push_back(b); drc_parked_count++;
    if (v.size() > DRC_PARK_VERSIONS) {
        CacheBlockDynRec* oldest = v[0];
        for (CacheBlockDynRec* o : v) if (o->drc.serial < oldest->drc.serial) oldest = o;
        if (oldest != b) drc_drop_parked(oldest);
    }
}

/* the block for this address that was made from just the code that is there now */
static CacheBlockDynRec* drc_revive_block(CodePageHandlerDynRec* h, uint32_t ip) {
    if (drc_parked.empty()) return NULL;
    const auto it = drc_parked.find(ip);
    const HostPt mem = get_tlb_read(ip);
    if (it == drc_parked.end() || !mem) return NULL;
    CacheBlockDynRec* b = NULL;
    for (CacheBlockDynRec* o : it->second) {
        if (o->drc.big != (cpu.code.big ? 1 : 0) || (b && b->drc.serial > o->drc.serial)) continue;
        const size_t n = (size_t)(o->page.end - o->page.start) + 1;
        size_t i = 0;
        while (i < n && (mem[ip + i] == o->drc.bytes[i] || (o->drc.mask && o->drc.mask[i]))) i++;
        if (i == n) b = o;
    }
    if (!b) return NULL;
    /* An operand that has begun to change since would be read when the block
     * runs if it were translated now: do that, it will not need patching again. */
    if (h->invalidation_map) {
        const size_t n = (size_t)(b->page.end - b->page.start) + 1;
        for (size_t i = 0; i < n; i++)
            if (h->invalidation_map[b->page.start + i] && !b->drc.bytes[n + i] && !(b->drc.mask && b->drc.mask[i])) {
                drc_drop_parked(b);
                return NULL;
            }
    }
    std::vector<CacheBlockDynRec*>& v = it->second;
    v.erase(std::find(v.begin(), v.end(), b)); drc_parked_count--;
    if (v.empty()) drc_parked.erase(it);
    b->drc.parked = 0;
    const size_t n = (size_t)(b->page.end - b->page.start) + 1;
    h->AddCacheBlock(b);
    for (size_t i = 0; i < n; i++) if (!b->drc.mask || !b->drc.mask[i]) h->write_map[b->page.start + i]++;
    if (b->drc.mask) {
        b->cache.wmapmask = b->drc.mask; b->drc.mask = NULL;
        b->cache.maskstart = b->page.start; b->cache.masklen = (uint16_t)n;
    }
    for (int i = 0; i < 2; i++) { b->link[i].to = &link_blocks[i]; b->link[i].next = b->link[i].from = NULL; }
    uint8_t& k = rgn_kills_of(b->drc.ip); if (k) k--;
    if (b->drc.regions) for (DrcRegion* g : *b->drc.regions)
        if (!--g->parked) { g->dead = 0; if (!g->seed->drc.own) rgn_attach(g); }
    return b;
}

static void drc_regions_bury(void) {
    for (DrcRegion* g : rgn_graves) delete g;
    rgn_graves.clear();
}

/* Is the block's page the one that is mapped at this address? Notes it for the region. */
static bool rgn_page_is(uint32_t page, const CacheBlockDynRec* b) {
    const uint32_t linear = page << 12;
    uint8_t v;
    if (get_tlb_readhandler(linear) != b->page.handler && mem_readb_checked(linear, &v)) return false;
    return get_tlb_readhandler(linear) == b->page.handler;
}
static bool rgn_on_page(CacheBlockDynRec* b, uint32_t linear) {
    const uint32_t page = linear >> 12;
    if (!rgn_page_is(page, b)) return false;
    if (b->crossblock && !rgn_page_is(page + 1, b->crossblock)) return false;
    rgn_pages.push_back(std::make_pair(page, b));
    if (b->crossblock) rgn_pages.push_back(std::make_pair(page + 1, b->crossblock));
    return true;
}
/* The mapping has changed since a region was entered last: are its pages where they were? */
static uint32_t rgn_same_pages(DrcRegion* g) {
    for (const auto& p : g->pages) if (!rgn_page_is(p.first, p.second)) return 0;
    g->map_gen = drc_dispatch_gen;
    return 1;
}

/* compile the region that starts at a block, entered with the floating point
 * unit in this state. NULL if there is nothing to gain */
static DrcRegion* rgn_make(CacheBlockDynRec* seed, uint32_t eip, const RgnFpuEntry fpu_entry) {
    if (!rgn_block_ok(seed)) return NULL;
    rgn_fpu.on = false;
    rgn_insts.clear(); rgn_ctxs.clear(); rgn_nodes.clear(); rgn_cands.clear();
    rgn_recs = 0;
    rgn_paging = paging.enabled;
    rgn_cs = (uint32_t)Segs.phys[cs];
    rgn_pages.clear();
    if (rgn_paging && !rgn_on_page(seed, rgn_cs + eip)) return NULL;
    drc_compile_cold(seed);        /* its own function is where the region leads when it does not fit */
    rgn_segs_dyn = true;           /* while blocks are gathered no base is taken for constant */
    rgn_ctxs.push_back(RgnCtx{ 0, 0, 0, 0 });
    const uint32_t cold = rgn_runs(seed) / rgn_tune.cold_div;
    if (rgn_add_block(seed, eip, 0) != 0) { seed->drc.fit = 2; return NULL; }
    std::vector<int> starts; starts.push_back(0);     /* first node of each inst */

    while (!rgn_cands.empty()) {
        size_t best = 0;
        for (size_t i = 1; i < rgn_cands.size(); i++) if (rgn_cands[i].runs > rgn_cands[best].runs) best = i;
        const RgnCand c = rgn_cands[best];
        rgn_cands.erase(rgn_cands.begin() + (long)best);
        int to = -1;
        for (size_t i = 0; i < rgn_insts.size(); i++)
            if (rgn_insts[i].b == c.b && rgn_insts[i].eip == c.eip && rgn_insts[i].ctx == c.ctx) { to = starts[i]; break; }
        if (to < 0) {
            if (c.runs < cold || c.runs < rgn_cold(c.b) || rgn_insts.size() >= rgn_tune.max_blocks) continue;
            if (!rgn_block_ok(c.b) || rgn_recs + c.b->drc.ir_len / sizeof(DRCIRRec) > rgn_tune.max_recs) continue;
            /* it has a region of its own: go there */
            if (c.b->drc.own && c.b != seed && c.b->drc.own->blocks > rgn_tune.small) continue;
            if (c.ctx && rgn_ctxs[c.ctx].blocks >= rgn_tune.max_callee) continue;
            /* with paging, a link can lead to where the page was once */
            if (rgn_paging && !rgn_on_page(c.b, rgn_cs + c.eip)) continue;
            const size_t nodes = rgn_nodes.size(), cands = rgn_cands.size();
            to = rgn_add_block(c.b, c.eip, c.ctx);
            if (to < 0) {
                rgn_nodes.erase(rgn_nodes.begin() + (long)nodes, rgn_nodes.end());
                rgn_cands.resize(cands); rgn_insts.pop_back();
                c.b->drc.fit = 2; drc_note_region_why(2, 0);
                continue;
            }
            starts.push_back(to);
            rgn_ctxs[c.ctx].blocks++;
        }
        RgnNode& from = rgn_nodes[c.node];
        if (from.term == RT_RETDISP && rgn_insts[from.inst].b->drc.targets) from.sw.push_back(std::make_pair(c.eip, to));
        else from.succ[0] = to;
    }

    if (!rgn_order_nodes()) { drc_note_region_why(3, 0); return NULL; }
    bool loops = false;
    for (int i : rgn_order) loops |= rgn_nodes[i].loop;
    if (rgn_insts.size() < 2 && !loops) return NULL;

    rgn_segs_dyn = false;
    for (const RgnInst& in : rgn_insts)
        for (const DRCIRRec* r = rgn_ir(in.b); r < rgn_ir_end(in.b); r++)
            if (r->op == DRCIR_CALL) { const auto it = rgn_class.find(r->x); if (it != rgn_class.end() && it->second == RC_SEG) rgn_segs_dyn = true; }
    rgn_fpu_prepare(seed, fpu_entry);
    rgn_flow_flags();

    DrcRegion* g = new DrcRegion();
    g->map_gen = drc_dispatch_gen; g->pages.swap(rgn_pages);
    g->fpu = fpu_entry; g->fpu_regs = 0; g->fpu_bad = 0; g->fpu_since = 0;
    g->dead = 0; g->parked = 0; g->seed = seed; g->eip = eip; g->blocks = (uint32_t)rgn_insts.size(); g->grown = 0;
    rgn_now = g;
    rgn_failed = false;
    drc_rgn = true;
    for (;;) {
        /* the first pass only finds out which state the region uses and changes */
        drc_sv_used = drc_sv_mod = 0; rgn_mod = 0; rgn_live = 0; rgn_seg_used = 0; rgn_stack_used = false;
        rgn_fpu_out.resize(rgn_nodes.size());
        rgn_imports.clear();
        rgn_emit_body();
        if (!rgn_failed) {
            rgn_mod = drc_sv_mod; rgn_live = drc_sv_used | drc_sv_mod;
            g->fpu_regs = rgn_fpu.used | rgn_fpu.mod;
            rgn_imports.clear();
            g->FreeTables();
            rgn_emit_body();
        }
        if (!rgn_failed || !rgn_fpu.on) break;
        drc_note_region_why(7, rgn_fail_why);             /* then with the helpers */
        rgn_fpu.on = false; rgn_failed = false;
        for (RgnNode& n : rgn_nodes) n.flag_in = -2;
        rgn_flow_flags();
        g->FreeTables();
    }
    std::vector<uint8_t> entry;
    if (!rgn_failed) rgn_emit_entry(entry, eip, seed->drc.fn);
    drc_rgn = false;
    memset(drc_cv_known, 0, sizeof(drc_cv_known));
    if (rgn_failed) { drc_note_region_why(4, rgn_fail_why); delete g; return NULL; }
    rgn_module(entry, rgn_cs + eip);
    const double t0 = emscripten_get_now();
    g->slot = (uint32_t)drc_wasm_compile(drc_buf.data(), (int)drc_buf.size());
    if (!g->slot) { drc_note_region_why(5, 0); delete g; return NULL; }
    drc_note_region((int)g->blocks, (int)drc_buf.size(), emscripten_get_now() - t0);

    for (const RgnInst& in : rgn_insts) {
        if (!in.b->drc.regions) in.b->drc.regions = new std::vector<DrcRegion*>();
        std::vector<DrcRegion*>& v = *in.b->drc.regions;
        if (std::find(v.begin(), v.end(), g) != v.end()) continue;
        v.push_back(g); g->members.push_back(in.b);
    }
    /* a few of this block's regions can be put aside; forget the first */
    std::vector<DrcRegion*> mine;
    for (DrcRegion* o : *seed->drc.regions) if (o->seed == seed && o != g) mine.push_back(o);
    if (mine.size() >= DRC_PARK_VERSIONS) rgn_kill(mine[0]);
    rgn_attach(g);
    return g;
}

/* a block's own function calls this once it has run often enough */
static void drc_region_promote(CacheBlockDynRec* b) {
    static int wanted = -1;
    static double window = 0, spent = 0;
    if (wanted < 0) { wanted = drc_regions_wanted(); rgn_init_classes(); }
    if (!wanted) { b->drc.heat = RGN_NEVER; return; }
    /* at most a quarter of the time, however much there is to do */
    const double t0 = emscripten_get_now();
    if (t0 - window > 100) { window = t0; spent = 0; }
    if (spent > 25) { b->drc.heat = b->drc.heat0 / 2 + 1; return; }

    b->drc.hot = 1; b->drc.heat = RGN_NEVER;
    /* a region that jumps here is made again with this block in it */
    DrcRegion* from = NULL;
    for (unsigned k = 0; k < 2 && !from; k++)
        for (CacheBlockDynRec* p = b->link[k].from; p && !from; p = p->link[k].next)
            if (p->drc.regions) for (DrcRegion* g : *p->drc.regions)
                if (!g->dead && g->grown < rgn_tune.max_grow && g->blocks < rgn_tune.max_blocks / 2 && g->seed != b) { from = g; break; }
    bool in = false;
    if (from) {
        CacheBlockDynRec* seed = from->seed; const uint32_t eip = from->eip, grown = from->grown + 1;
        const RgnFpuEntry fpu_entry = from->fpu;
        rgn_kill(from);
        seed->drc.hot = 1; seed->drc.heat = RGN_NEVER;
        if (DrcRegion* g = rgn_make(seed, eip, fpu_entry)) {
            g->grown = grown;
            in = std::find(g->members.begin(), g->members.end(), b) != g->members.end();
        }
    }
    if (in) { b->drc.hot = 0; b->drc.heat = b->drc.heat0; }     /* still entered from elsewhere? then its own */
    else if (!b->drc.own) rgn_make(b, reg_eip, rgn_fpu_look(b));
    const double took = emscripten_get_now() - t0;
    spent += took;
    CPU_TranslateMs += took;        /* as for blocks */
}
