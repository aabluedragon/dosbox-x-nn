/*
 *  WebAssembly backend for the recompiling core: floating point in regions.
 *
 *  Included by region_wasm.h. In a block's own function every FPU instruction
 *  is a call of its helper (fpu.cpp) with a check before and two after it. A
 *  region can do better, because nearly everything about the x87 unit is the
 *  same each time it runs:
 *
 *    - Where the top of the stack is, and which registers are in use, is known
 *      at every point once it is known at the entry (rgn_fpu_flow). So a stack
 *      register is one certain f64 local, and FXCH costs nothing.
 *    - Values are ordinary numbers: zero, or far away from the limits of a
 *      double. Then an operation is one instruction, with the same result and
 *      the same flags as its helper's.
 *
 *  Anything else (NaN, infinity, a denormal, division by zero, an overflow, a
 *  register that is empty or full, exceptions that are not masked) is left to
 *  the helpers: the region is left right before that instruction, with all
 *  state in memory (rgn_fpu_quit), and the block that begins there does it.
 *  Whether a value can have left the ordinary numbers is mostly known without
 *  looking, by keeping bounds for each register (RgnFpuRange).
 *
 *  The entry checks what was taken for granted (rgn_fpu_entry). A region that
 *  often finds it otherwise, or often has to be left, is made again, a third
 *  time without any of this (rgn_fpu_bad).
 *
 *  This program is free software; you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License as published by
 *  the Free Software Foundation; either version 2 of the License, or
 *  (at your option) any later version.
 */

#include "../../fpu/fpu_float80.h"

/* what a helper does, for the code below */
enum {
    FO_NONE = 0,
    FO_GEN, FO_GEN_PUSH, FO_GEN_POP,                    /* called as ever; the stack is as before, one more, one less */
    FO_LDF32, FO_LDF64, FO_LDI16, FO_LDI32, FO_LDI64,   /* push a number from memory */
    FO_EAF32, FO_EAF64, FO_EAI16, FO_EAI32,             /* read an operand */
    FO_ADD, FO_MUL, FO_SUB, FO_SUBR, FO_DIV, FO_DIVR,
    FO_ADD_EA, FO_MUL_EA, FO_SUB_EA, FO_SUBR_EA, FO_DIV_EA, FO_DIVR_EA,
    FO_COM, FO_COM_EA, FO_TST,
    FO_STF32, FO_STF64, FO_STI16, FO_STI32, FO_STI64,
    FO_POP, FO_XCH, FO_STR, FO_LDR, FO_LD1, FO_LDZ, FO_FREE, FO_INC, FO_DEC, FO_NOP,
    FO_CHS, FO_ABS, FO_SQRT, FO_RND,
    FO_LDCW, FO_STCW, FO_STSW,
    FO_BEGIN, FO_CHECK, FO_END, FO_WAIT                 /* the checks around each instruction */
};
static std::unordered_map<uint32_t,uint8_t> rgn_fpu_ops;

static void rgn_fpu_init_ops(void) {
#if C_FPU
    if (!rgn_fpu_ops.empty()) return;
    #define O(op, ...) do { const uint32_t f_[] = { __VA_ARGS__ }; for (uint32_t f : f_) rgn_fpu_ops[f] = op; } while (0)
    #define F(fn) (uint32_t)(uintptr_t)(fn)
    O(FO_GEN, F(FPU_FSIN), F(FPU_FCOS), F(FPU_F2XM1), F(FPU_FSCALE), F(FPU_FXAM), F(FPU_FPREM), F(FPU_FPREM1), F(FPU_FST_F80),
      F(FPU_FCOMI), F(FPU_FUCOMI), F(FPU_FCMOV_B), F(FPU_FCMOV_E), F(FPU_FCMOV_BE), F(FPU_FCMOV_U),
      F(FPU_FCMOV_NB), F(FPU_FCMOV_NE), F(FPU_FCMOV_NBE), F(FPU_FCMOV_NU));
    O(FO_GEN_PUSH, F(FPU_FLD_F80), F(FPU_FLDPI), F(FPU_FLDL2E), F(FPU_FLDL2T), F(FPU_FLDLG2), F(FPU_FLDLN2),
      F(FPU_FSINCOS), F(FPU_FPTAN), F(FPU_FXTRACT));
    O(FO_GEN_POP, F(FPU_FPATAN), F(FPU_FYL2X), F(FPU_FYL2XP1));
    O(FO_LDF32, F(FPU_FLD_F32)); O(FO_LDF64, F(FPU_FLD_F64));
    O(FO_LDI16, F(FPU_FLD_I16)); O(FO_LDI32, F(FPU_FLD_I32)); O(FO_LDI64, F(FPU_FLD_I64));
    O(FO_EAF32, F(FPU_FLD_F32_EA)); O(FO_EAF64, F(FPU_FLD_F64_EA)); O(FO_EAI16, F(FPU_FLD_I16_EA)); O(FO_EAI32, F(FPU_FLD_I32_EA));
    O(FO_ADD, F(FPU_FADD)); O(FO_MUL, F(FPU_FMUL)); O(FO_SUB, F(FPU_FSUB)); O(FO_SUBR, F(FPU_FSUBR)); O(FO_DIV, F(FPU_FDIV)); O(FO_DIVR, F(FPU_FDIVR));
    O(FO_ADD_EA, F(FPU_FADD_EA)); O(FO_MUL_EA, F(FPU_FMUL_EA)); O(FO_SUB_EA, F(FPU_FSUB_EA));
    O(FO_SUBR_EA, F(FPU_FSUBR_EA)); O(FO_DIV_EA, F(FPU_FDIV_EA)); O(FO_DIVR_EA, F(FPU_FDIVR_EA));
    O(FO_COM, F(FPU_FCOM), F(FPU_FUCOM)); O(FO_COM_EA, F(FPU_FCOM_EA)); O(FO_TST, F(FPU_FTST));
    O(FO_STF32, F(FPU_FST_F32)); O(FO_STF64, F(FPU_FST_F64));
    O(FO_STI16, F(FPU_FST_I16)); O(FO_STI32, F(FPU_FST_I32)); O(FO_STI64, F(FPU_FST_I64));
    O(FO_POP, F(FPU_FPOP)); O(FO_XCH, F(FPU_FXCH)); O(FO_STR, F(FPU_FST)); O(FO_LDR, F(FPU_FLD)); O(FO_LD1, F(FPU_FLD1)); O(FO_LDZ, F(FPU_FLDZ));
    O(FO_FREE, F(FPU_FFREE)); O(FO_INC, F(FPU_FINCSTP)); O(FO_DEC, F(FPU_FDECSTP)); O(FO_NOP, F(FPU_FNOP));
    O(FO_CHS, F(FPU_FCHS)); O(FO_ABS, F(FPU_FABS)); O(FO_SQRT, F(FPU_FSQRT)); O(FO_RND, F(FPU_FRNDINT));
    O(FO_LDCW, F(FPU_FLDCW)); O(FO_STCW, F(FPU_FNSTCW)); O(FO_STSW, F(static_cast<void(*)(PhysPt,uint16_t)>(mem_writew)));
    O(FO_BEGIN, F(FPU_CoprocessorException)); O(FO_CHECK, F(FPU_NumericExceptionWithContext), F(FPU_NumericException));
    O(FO_END, F(DynFpuInterruptPending)); O(FO_WAIT, F(FPU_WaitException));
    #undef O
    #undef F
#endif
}
static INLINE uint8_t rgn_fpu_op(uint32_t fn) {
    const auto it = rgn_fpu_ops.find(fn);
    return it == rgn_fpu_ops.end() ? (uint8_t)FO_NONE : it->second;
}
static INLINE bool rgn_fpu_generic(uint8_t op) { return op == FO_GEN || op == FO_GEN_PUSH || op == FO_GEN_POP; }

/* what is known about the unit at a point of the region */
struct RgnFpuState {
    uint8_t top, valid;                /* register numbers here are those in the unit, not relative to the top */
    bool rc;                           /* the rounding mode is still the entry's */
    bool operator==(const RgnFpuState& o) const { return top == o.top && valid == o.valid && rc == o.rc; }
};
/* a value is zero, or a multiple of 2^low and no larger than 2^high */
struct RgnFpuRange { int low, high; };
struct RgnFpuPoint {
    RgnFpuRange r[8];
    bool c1_clear;                     /* C1 is known to be 0 */
    bool switched;                     /* the guest may have switched tasks (rgn_fpu_may_fault) */
};

#define RGN_FPU_LIMIT   1000           /* bounds up to here need no look at the value */
#define RGN_FPU_NEAR    250            /* a value that was looked at is within this power of two */
static const RgnFpuRange RGN_FPU_ANY     = { -RGN_FPU_LIMIT, RGN_FPU_LIMIT };
static const RgnFpuRange RGN_FPU_CHECKED = { -RGN_FPU_NEAR - 52, RGN_FPU_NEAR + 1 };

static struct {
    bool on;                           /* this region does floating point itself */
    bool in_memory;                    /* around a helper: the state is where the helper has it */
    bool faults;                       /* helpers in it can run the guest's page fault handler (known after the first pass) */
    RgnFpuEntry entry;                 /* what it was made for */
    RgnFpuState now;
    RgnFpuPoint at;
    RgnFpuRange operand;               /* of RL_FM */
    uint8_t used, mod;                 /* registers with a local, and those that change (known after the first pass) */
    uint32_t ins_eip, ins_cycles;      /* the instruction: where it starts in its block, the block's cycles with it */
} rgn_fpu;
static std::vector<std::pair<bool,RgnFpuState>> rgn_fpu_in;    /* at every node, once it was reached */
static std::vector<RgnFpuPoint> rgn_fpu_out;                   /* at every node's end */

/* the operand a slow access passes, wider than an import's arguments */
static uint64_t rgn_fpu_wide;
static uint32_t rgn_fpu_skip;                                  /* the next entry takes the block's own function */

/* why a region was left, for Module.__drcRegions.why */
enum { FQ_LOAD, FQ_RESULT, FQ_ZERO, FQ_STORE, FQ_CONTROL, FQ_STACK, FQ_HELPER, FQ_PAGE, FQ_SWITCHED, FQ_ENTRY_CONTROL, FQ_ENTRY_TOP, FQ_ENTRY_STATE };

/* ------------------------------------------------------------------ */
/* called by generated code, off its fast path                         */
/* ------------------------------------------------------------------ */

/* an operand that is not in directly reachable memory; true if its page is not there */
template <unsigned width> static uint32_t rgn_fpu_slow_read(uint32_t addr, uint32_t eip, uint32_t cycles, const uint32_t* dead) {
    reg_eip = eip; CPU_Cycles = (cpu_cycles_count_t)(int32_t)cycles;
    uint32_t v = 0, high = 0; bool fault;
    if (width == 2) { fault = mem_readw_checked_drc(addr); v = *(uint16_t*)&core_dynrec.readdata; }
    else {
        fault = mem_readd_checked_drc(addr); v = *(uint32_t*)&core_dynrec.readdata;
        if (width == 8 && !fault) { fault = mem_readd_checked_drc(addr + 4); high = *(uint32_t*)&core_dynrec.readdata; }
    }
    rgn_fpu_wide = v | ((uint64_t)high << 32);
    if (*dead) rgn_leave();
    return fault;
}
template <unsigned width> static uint32_t rgn_fpu_slow_write(uint32_t addr, uint32_t eip, uint32_t cycles, const uint32_t* dead) {
    reg_eip = eip; CPU_Cycles = (cpu_cycles_count_t)(int32_t)cycles;
    const bool fault = width == 2 ? mem_writew_checked_drc(addr, (uint16_t)rgn_fpu_wide)
        : mem_writed_checked_drc(addr, (uint32_t)rgn_fpu_wide) || (width == 8 && mem_writed_checked_drc(addr + 4, (uint32_t)(rgn_fpu_wide >> 32)));
    if (*dead) rgn_leave();
    return fault;
}

#define RGN_FPU_TRIES    0x7Fu         /* in drc.fpu: how often a region that starts there was wrong */
#define RGN_FPU_ANY_RC   0x80u         /* and whether the rounding mode varies there */

/* The entry was refused, or the region was left. When that keeps happening
 * something is not as it was when the region was made. */
static void rgn_fpu_bad(DrcRegion* g, uint32_t why) {
    if (++g->fpu_bad & 1023u) return;
    const double now = emscripten_get_now();
    const bool often = now - g->fpu_since < 400;
    g->fpu_since = now;
    drc_note_region_why(20 + (int)why, (int)g->eip);
    if (!often || g->dead) return;
    /* a function that is called with the rounding mode set this way and that can take any */
    if (why == FQ_ENTRY_CONTROL && g->fpu.rc && ((fpu.cw.reg ^ g->fpu.cw) & 0xC00u)) g->seed->drc.fpu |= RGN_FPU_ANY_RC;
    else if ((g->seed->drc.fpu & RGN_FPU_TRIES) < RGN_FPU_TRIES) g->seed->drc.fpu++;
    rgn_kill(g);
}

/* Is the unit as a region expects it, in the registers of the mask? A value
 * that is there in 80 bits, though a double can hold it, becomes a double. */
static bool rgn_fpu_settle(unsigned top, unsigned valid, unsigned mask) {
    if (fpu.sw.top != top || FPU_UnmaskedExceptionPending()) return false;
    for (unsigned i = 0; i < 8; i++) {
        const bool full = (valid >> i) & 1;
        if (fpu.regvalid[i] != full) return false;
        if (!(mask & (1u << i))) continue;
        /* (first: what is refused stays as it is. A number can be denormal as a double and normal in 80 bits) */
        const int e = (int)((fpu.regs[i].raw >> 52) & 0x7FFu) - 1023;
        if (full && (e < -RGN_FPU_NEAR || e > RGN_FPU_NEAR) && (fpu.regs[i].raw << 1)) return false;
        if (fpu.use80[i]) {
            FPU_Reg_80 same;
            float80::convertFrom(same, fpu.regs[i]);
            if (full && (same.raw.l != fpu.regs_80[i].raw.l || same.raw.h != fpu.regs_80[i].raw.h)) return false;
            fpu.use80[i] = false;
        }
    }
    return true;
}
static bool rgn_fpu_control_ok(const RgnFpuEntry& e) {
    return !(e.rc && ((fpu.cw.reg ^ e.cw) & 0xC00u)) && (fpu.cw.reg & 0x20u) && !(e.inexact && !fpu.sw.PE)
        && !(cpu.cr0 & (CR0_FPUEMULATION | CR0_TASKSWITCH));
}
static uint32_t rgn_fpu_enter(DrcRegion* g) {
    if (rgn_fpu_skip) { rgn_fpu_skip = 0; return 0; }
    if (rgn_fpu_control_ok(g->fpu) && rgn_fpu_settle(g->fpu.top, g->fpu.valid, g->fpu_regs)) return 1;
    rgn_fpu_bad(g, !rgn_fpu_control_ok(g->fpu) ? FQ_ENTRY_CONTROL : fpu.sw.top != g->fpu.top ? FQ_ENTRY_TOP : FQ_ENTRY_STATE);
    return 0;
}
/* a helper has run: did it leave what the rest of the region expects? */
static uint32_t rgn_fpu_again(DrcRegion* g, uint32_t top, uint32_t valid) {
    if (!(cpu.cr0 & CR0_TASKSWITCH) && rgn_fpu_settle(top, valid, g->fpu_regs)) return 1;
    rgn_fpu_bad(g, FQ_HELPER);
    return 0;
}
static void rgn_fpu_left(DrcRegion* g, uint32_t why) {
    /* at a region's first instruction: do not come back at once */
    if (reg_eip == g->eip) rgn_fpu_skip = 1;
    rgn_fpu_bad(g, why);
}

/* ------------------------------------------------------------------ */
/* the state at every node                                             */
/* ------------------------------------------------------------------ */

/* what a call of a helper changes; op1 and op2 are its arguments */
static void rgn_fpu_after(uint8_t op, uint32_t op1, uint32_t op2, RgnFpuState& s) {
    const auto push = [&] { s.top = (s.top - 1) & 7; s.valid |= (uint8_t)(1u << s.top); };
    const auto pop = [&] { s.valid &= (uint8_t)~(1u << s.top); s.top = (s.top + 1) & 7; };
    switch (op) {
    case FO_LDF32: case FO_LDF64: case FO_LDI16: case FO_LDI32: case FO_LDI64:
    case FO_LDR: case FO_LD1: case FO_LDZ: case FO_GEN_PUSH: push(); break;
    case FO_POP: case FO_GEN_POP: pop(); break;
    case FO_STR: s.valid |= (uint8_t)(1u << (op2 & 7)); break;
    case FO_FREE: s.valid &= (uint8_t)~(1u << (op1 & 7)); break;
    case FO_INC: s.top = (s.top + 1) & 7; break;
    case FO_DEC: s.top = (s.top - 1) & 7; break;
    case FO_LDCW: s.rc = false; break;
    default: break;
    }
}

static INLINE bool rgn_fpu_takes_regs(uint8_t op) {
    return op == FO_XCH || op == FO_STR || op == FO_LDR || op == FO_FREE || (op >= FO_ADD && op <= FO_COM_EA);
}

/* the instruction a coprocessor check begins: its place, for leaving before it */
static bool rgn_fpu_begin(const DRCIRRec* r, const DRCIRRec* end) {
    const DRCIRRec* br = r + 1;
    if (br >= end || br->op != DRCIR_BR) return false;
    bool eip = false, cycles = false;
    for (const DRCIRRec* t = (const DRCIRRec*)(uintptr_t)br->x; t < end; t++) {
        if (t->op == DRCIR_CALL) return t->x == (uint32_t)(uintptr_t)DynRunException && eip && cycles;
        if (t->op != DRCIR_MOVI) return false;
        if (t->a == FC_OP1) { rgn_fpu.ins_eip = t->x; eip = true; }
        if (t->a == FC_OP2) { rgn_fpu.ins_cycles = t->x; cycles = true; }
    }
    return false;
}
/* is it one that calls a helper after all? -1: something unknown is in it */
static int rgn_fpu_calls_helper(const DRCIRRec* r, const DRCIRRec* end) {
    for (r++; r < end; r++) {
        if (r->op != DRCIR_CALL) continue;
        const uint8_t op = rgn_fpu_op(r->x);
        if (op == FO_CHECK) return 0;
        if (op == FO_NONE) return -1;
        if (rgn_fpu_generic(op)) {
            for (; r < end; r++) if (r->op == DRCIR_CALL && rgn_fpu_op(r->x) == FO_CHECK) return 1;
            return -1;
        }
    }
    return -1;
}

static bool rgn_fpu_flow_node(const RgnNode& n, RgnFpuState& s) {
    const DRCIRRec* end = rgn_ir_end(rgn_insts[n.inst].b);
    RgnConst c; memset(&c, 0, sizeof(c));
    for (const DRCIRRec* r = n.first; r < n.last; r++) {
        rgn_fpu.now = s;                                /* rgn_step takes the top from there */
        if (r->op == DRCIR_CALL) {
            const uint8_t op = rgn_fpu_op(r->x);
            if (op == FO_BEGIN && (!rgn_fpu_begin(r, end) || rgn_fpu_calls_helper(r, n.last) < 0)) return false;
            if (rgn_fpu_takes_regs(op) && (!c.known[FC_OP1] || (r->b > 1 && !c.known[FC_OP2]))) return false;
            rgn_fpu_after(op, c.val[FC_OP1], c.val[FC_OP2], s);
            rgn_fpu.now = s;
        }
        rgn_step(r, c, false, 0);
    }
    return true;
}

/* Every node with the state it is entered in. A place that is reached with one
 * number on the stack and with two (Quake draws its walls so) becomes two
 * nodes; where that would be too much, the way there leaves the region. */
#define RGN_FPU_COPIES 4u              /* of a node */
#define RGN_FPU_COPIED 1500            /* records, in all */
static bool rgn_fpu_flow(bool& changed) {
    static std::vector<int> work, of;                    /* of: which node it is a copy of */
    static std::vector<std::vector<int>> copies;
    const size_t count = rgn_nodes.size();
    of.resize(count); copies.assign(count, std::vector<int>());
    for (size_t i = 0; i < count; i++) { of[i] = (int)i; copies[i].push_back((int)i); }
    rgn_fpu_in.assign(count, std::make_pair(false, RgnFpuState{ 0, 0, false }));
    rgn_fpu_in[0] = std::make_pair(true, RgnFpuState{ rgn_fpu.entry.top, rgn_fpu.entry.valid, rgn_fpu.entry.rc });
    int copied = 0;
    work.assign(1, 0);
    while (!work.empty()) {
        const int i = work.back(); work.pop_back();
        RgnFpuState s = rgn_fpu_in[i].second;
        if (!rgn_fpu_flow_node(rgn_nodes[i], s)) { drc_note_region_why(6, 1); return false; }
        for (unsigned k = 0; k < rgn_nodes[i].Succs(); k++) {
            if (rgn_nodes[i].Succ(k) < 0) continue;
            const int o = of[rgn_nodes[i].Succ(k)];
            int to = -1;
            for (int c : copies[o]) {
                auto& in = rgn_fpu_in[c];
                if (!in.first) { in = std::make_pair(true, s); work.push_back(c); }
                else if (in.second.top != s.top || in.second.valid != s.valid) continue;
                else if (in.second.rc && !s.rc) { in.second.rc = false; work.push_back(c); }
                to = c;
                break;
            }
            if (to < 0) {
                const int size = (int)(rgn_nodes[o].last - rgn_nodes[o].first) + 1;
                const uint8_t term = rgn_nodes[i].term;
                changed = true;
                if (copies[o].size() < RGN_FPU_COPIES && copied + size <= RGN_FPU_COPIED) {
                    copied += size;
                    to = (int)rgn_nodes.size();
                    const RgnNode copy = rgn_nodes[o];
                    rgn_nodes.push_back(copy);
                    of.push_back(o); copies[o].push_back(to);
                    rgn_fpu_in.push_back(std::make_pair(true, s));
                    work.push_back(to);
                } else if (term != RT_JMP && term != RT_RETDISP) { drc_note_region_why(6, 2); return false; }
            }
            rgn_nodes[i].Succ(k) = to;
        }
    }
    return true;
}

/* the unit as it is now, for a region that will be entered with it */
static RgnFpuEntry rgn_fpu_look(const CacheBlockDynRec* seed) {
    RgnFpuEntry e; memset(&e, 0, sizeof(e));
#if C_FPU
    e.top = (uint8_t)fpu.sw.top; e.cw = fpu.cw.reg; e.inexact = fpu.sw.PE != 0; e.rc = !(seed->drc.fpu & RGN_FPU_ANY_RC);
    for (unsigned i = 0; i < 8; i++) if (fpu.regvalid[i]) e.valid |= (uint8_t)(1u << i);
    e.ok = rgn_fpu_control_ok(e) && !FPU_UnmaskedExceptionPending();
#endif
    return e;
}

/* decide whether the region that was gathered does floating point itself */
static void rgn_fpu_prepare(const CacheBlockDynRec* seed, const RgnFpuEntry& entry) {
    rgn_fpu.on = false; rgn_fpu.in_memory = false; rgn_fpu.faults = false; rgn_fpu.used = rgn_fpu.mod = 0;
    rgn_fpu.entry = entry;
    if (!rgn_tune.fpu) return;
    rgn_fpu_init_ops();
    bool any = false;
    for (int i : rgn_order)
        for (const DRCIRRec* r = rgn_nodes[i].first; r < rgn_nodes[i].last && !any; r++)
            if (r->op == DRCIR_CALL) { const uint8_t op = rgn_fpu_op(r->x); any = op == FO_BEGIN || op == FO_WAIT; }
    if (!any) return;
    if (!entry.ok || (seed->drc.fpu & RGN_FPU_TRIES) >= 3) { drc_note_region_why(6, entry.ok ? 3 : 4); return; }
    static std::vector<RgnNode> before;
    before = rgn_nodes;
    bool changed = false;
    rgn_fpu.on = true;
    if (!rgn_fpu_flow(changed)) rgn_fpu.on = false;
    if (changed && !(rgn_fpu.on && rgn_order_nodes())) {
        rgn_fpu.on = false;
        rgn_nodes = before;
        rgn_order_nodes();
    }
}

/* ------------------------------------------------------------------ */
/* emitting                                                            */
/* ------------------------------------------------------------------ */

static void rgn_i64const(int64_t v) {
    drc_b(0x42);
    for (;;) {
        const uint8_t b = v & 0x7f;
        v >>= 7;
        if ((v == 0 && !(b & 0x40)) || (v == -1 && (b & 0x40))) { drc_b(b); return; }
        drc_b(b | 0x80);
    }
}
static void rgn_f64const(double v) {
    uint64_t raw; memcpy(&raw, &v, 8);
    drc_b(0x44);
    for (unsigned i = 0; i < 8; i++) drc_b((uint8_t)(raw >> (8 * i)));
}
static INLINE void rgn_ltee(uint32_t l) { drc_b(0x22); drc_uleb(l); }
static INLINE void rgn_fc(uint8_t op) { drc_b(0xFC); drc_b(op); }

static INLINE uint32_t rgn_fpu_reg_addr(unsigned i) { return (uint32_t)(uintptr_t)&fpu.regs[i]; }
static void rgn_fget(unsigned i) { rgn_fpu.used |= (uint8_t)(1u << i); rgn_lget(RL_F0 + i); }
static void rgn_fset(unsigned i, const RgnFpuRange& r) {
    rgn_fpu.used |= (uint8_t)(1u << i); rgn_fpu.mod |= (uint8_t)(1u << i);
    rgn_lset(RL_F0 + i);
    rgn_fpu.at.r[i] = r;
}

/* the state at a way out, for the code that writes it back there (rgn_fpu_write_back) */
static void rgn_fpu_describe(void) {
    if (!rgn_fpu.on) return;
    drc_iconst(rgn_fpu.in_memory ? 0xFFFFFFFFu : ((uint32_t)rgn_fpu.now.top << 11) | ((uint32_t)rgn_fpu.now.valid << 16));
    rgn_lset(RL_FST);
}

/* for each set of registers in use, the bytes of FPU::regvalid */
static uint64_t rgn_fpu_valid_bytes[256];
static uint64_t rgn_fpu_valid_of(unsigned valid) {
    uint64_t v = 0;
    for (unsigned i = 0; i < 8; i++) if (valid & (1u << i)) v |= 1ull << (8 * i);
    return v;
}

static void rgn_fpu_switched(void) { drc_iconst((uint32_t)(uintptr_t)&cpu.cr0); drc_load32(); drc_iconst(CR0_TASKSWITCH); drc_b(0x71); }

static void rgn_fpu_store_regs(void) {
    for (unsigned i = 0; i < 8; i++)
        if (rgn_fpu.mod & (1u << i)) { drc_iconst(rgn_fpu_reg_addr(i)); rgn_lget(RL_F0 + i); rgn_load(0x39, 3, 0); }
}
static void rgn_fpu_load_state(void) {
    drc_iconst((uint32_t)(uintptr_t)&fpu.sw.reg); drc_load16u(); rgn_lset(RL_FSW);
    for (unsigned i = 0; i < 8; i++)
        if ((rgn_fpu.used | rgn_fpu.mod) & (1u << i)) { drc_iconst(rgn_fpu_reg_addr(i)); rgn_load(0x2B, 3, 0); rgn_lset(RL_F0 + i); }
}
/* at the end of the region: what RL_FST says */
static void rgn_fpu_write_back(void) {
    if (!rgn_fpu.on) return;
    if (!rgn_fpu_valid_bytes[1]) for (unsigned i = 0; i < 256; i++) rgn_fpu_valid_bytes[i] = rgn_fpu_valid_of(i);
    rgn_lget(RL_FST); drc_iconst(0xFFFFFFFFu); drc_b(0x47);
    if (rgn_fpu.faults) { rgn_fpu_switched(); drc_b(0x45); drc_b(0x71); }     /* another task's by now */
    drc_b(0x04); drc_b(0x40);
    rgn_fpu_store_regs();
    drc_iconst((uint32_t)(uintptr_t)&fpu.sw.reg);
    rgn_lget(RL_FSW); drc_iconst(0xC7FF); drc_b(0x71); rgn_lget(RL_FST); drc_iconst(0x3800); drc_b(0x71); drc_b(0x72);
    drc_store16();
    drc_iconst((uint32_t)(uintptr_t)&fpu.regvalid[0]);
    rgn_lget(RL_FST); drc_iconst(16); drc_b(0x76); drc_iconst(3); drc_b(0x74);
    rgn_load(0x29, 3, (uint32_t)(uintptr_t)&rgn_fpu_valid_bytes[0]);
    rgn_load(0x37, 0, 0);
    drc_b(0x0B);
}
/* before a helper, at a point where everything is known */
static void rgn_fpu_give(void) {
    rgn_fpu_store_regs();
    drc_iconst((uint32_t)(uintptr_t)&fpu.sw.reg);
    rgn_lget(RL_FSW); drc_iconst(0xC7FF); drc_b(0x71); drc_iconst((uint32_t)rgn_fpu.now.top << 11); drc_b(0x72);
    drc_store16();
    drc_iconst((uint32_t)(uintptr_t)&fpu.regvalid[0]); rgn_i64const((int64_t)rgn_fpu_valid_of(rgn_fpu.now.valid)); rgn_load(0x37, 0, 0);
}

/* With paging a helper can run the guest's page fault handler, and that
 * another task, before it returns. The unit's state has to be in memory for
 * it to be saved, and is not this task's while CR0.TS is set: then the next
 * instruction has to fault, so the region is left before it. */
static void rgn_fpu_may_fault(void) {
    if (!rgn_fpu.on || rgn_fpu.in_memory || !rgn_paging) return;
    const bool gone = rgn_fpu.at.switched;               /* an earlier helper may have done so already */
    if (gone) { rgn_fpu_switched(); drc_b(0x45); drc_b(0x04); drc_b(0x40); }
    rgn_fpu_give();
    if (gone) drc_b(0x0B);
    rgn_fpu.faults = rgn_fpu.at.switched = true;
}

/* leave the region right before the instruction */
static void rgn_fpu_quit(uint32_t why) {
    if (!rgn_eip_known) rgn_fail(5);
    drc_iconst(rgn_eip + rgn_fpu.ins_eip); rgn_lset(RL_EIP);
    if (rgn_fpu.ins_cycles > 1) { drc_sget(SV_CYCLES); drc_iconst(rgn_fpu.ins_cycles - 1); drc_b(0x6B); drc_sput_end(SV_CYCLES); }
    rgn_fpu_describe();
    drc_iconst(why); rgn_lset(RL_X1);
    rgn_br(0x0C, LK_QUIT);
}
/* ... if the condition on the stack says so */
static void rgn_fpu_quit_if(uint32_t why) {
    rgn_rare(); rgn_open(0x04, LK_TMP);
    rgn_fpu_quit(why);
    rgn_end();
}
/* it has to be left in any case; what follows is emitted for its shape only */
static void rgn_fpu_quit_now(uint32_t why) { drc_iconst(1); rgn_fpu_quit_if(why); }

/* a double's bits are on the stack: is it neither zero nor near enough to 1? */
static void rgn_fpu_far(void) {
    rgn_i64const(1); drc_b(0x86); rgn_ltee(RL_I64);
    rgn_i64const((int64_t)((uint64_t)(1023 - RGN_FPU_NEAR) << 53)); drc_b(0x7D);
    rgn_i64const((int64_t)((uint64_t)(2 * RGN_FPU_NEAR + 1) << 53)); drc_b(0x5A);
    rgn_lget(RL_I64); drc_b(0x50); drc_b(0x45);
    drc_b(0x71);
}

/* read guest memory: up to 4 bytes into RL_X1, 8 into RL_I64 */
static void rgn_fpu_read(unsigned from, unsigned width) {
    const auto addr = [from] { drc_getl(from); };
    const uint32_t to = width == 8 ? (uint32_t)RL_I64 : (uint32_t)RL_X1;
    rgn_open(0x02, LK_TMP);
    rgn_open(0x02, LK_TMP);
    rgn_page(addr, drc_cv_known[from], drc_cv_val[from], width, false);
    drc_getl(DRC_LOCAL_SCRATCH); addr(); drc_b(0x6A);
    if (width == 8) rgn_load(0x29, 0, 0); else rgn_host_load(width);
    rgn_lset(to);
    drc_b(0x0C); drc_uleb(1);
    rgn_end();
    addr();
    rgn_slow_tail();
    if (width == 8) RGN_CALL(rgn_fpu_slow_read<8>, 4, 1); else if (width == 2) RGN_CALL(rgn_fpu_slow_read<2>, 4, 1); else RGN_CALL(rgn_fpu_slow_read<4>, 4, 1);
    rgn_take_cycles();
    rgn_fpu_quit_if(FQ_PAGE);
    drc_iconst((uint32_t)(uintptr_t)&rgn_fpu_wide); rgn_load(width == 8 ? 0x29 : 0x28, width == 8 ? 3 : 2, 0); rgn_lset(to);
    rgn_end();
}
/* write it: value() pushes an i32, or an i64 for 8 bytes */
template <typename V> static void rgn_fpu_write(unsigned to, unsigned width, const V& value) {
    const auto addr = [to] { drc_getl(to); };
    rgn_open(0x02, LK_TMP);
    rgn_open(0x02, LK_TMP);
    rgn_page(addr, drc_cv_known[to], drc_cv_val[to], width, true);
    drc_getl(DRC_LOCAL_SCRATCH); addr(); drc_b(0x6A);
    value();
    if (width == 8) rgn_load(0x37, 0, 0); else rgn_host_store(width);
    drc_b(0x0C); drc_uleb(1);
    rgn_end();
    drc_iconst((uint32_t)(uintptr_t)&rgn_fpu_wide); value(); if (width == 8) rgn_load(0x37, 3, 0); else drc_store32();
    addr();
    rgn_slow_tail();
    if (width == 8) RGN_CALL(rgn_fpu_slow_write<8>, 4, 1); else if (width == 2) RGN_CALL(rgn_fpu_slow_write<2>, 4, 1); else RGN_CALL(rgn_fpu_slow_write<4>, 4, 1);
    rgn_take_cycles();
    rgn_fpu_quit_if(FQ_PAGE);
    rgn_end();
}

/* a number from memory becomes the local `to`; its bounds */
static RgnFpuRange rgn_fpu_fetch(uint8_t kind, unsigned from, uint32_t to) {
    switch (kind) {
    case FO_LDF32:
        rgn_fpu_read(from, 4);
        rgn_lget(RL_X1); drc_iconst(1); drc_b(0x74); rgn_ltee(RL_X2);
        drc_iconst(0x01000000u); drc_b(0x6B); drc_iconst(0xFE000000u); drc_b(0x4F);     /* exponent 0 or 255 */
        rgn_lget(RL_X2); drc_iconst(0); drc_b(0x47); drc_b(0x71);
        rgn_fpu_quit_if(FQ_LOAD);
        rgn_lget(RL_X1); drc_b(0xBE); drc_b(0xBB); rgn_lset(to);
        return RgnFpuRange{ -149, 128 };
    case FO_LDF64:
        rgn_fpu_read(from, 8);
        rgn_lget(RL_I64); drc_b(0xBF); rgn_lset(to);
        rgn_lget(RL_I64); rgn_fpu_far();
        rgn_fpu_quit_if(FQ_LOAD);
        return RGN_FPU_CHECKED;
    case FO_LDI16:
        rgn_fpu_read(from, 2);
        rgn_lget(RL_X1); drc_b(0xC1); drc_b(0xB7); rgn_lset(to);
        return RgnFpuRange{ 0, 15 };
    case FO_LDI32:
        rgn_fpu_read(from, 4);
        rgn_lget(RL_X1); drc_b(0xB7); rgn_lset(to);
        return RgnFpuRange{ 0, 31 };
    default:
        rgn_fpu_read(from, 8);
        rgn_lget(RL_I64); rgn_i64const(1ll << 53); drc_b(0x7C); rgn_i64const(1ll << 54); drc_b(0x56);
        rgn_fpu_quit_if(FQ_LOAD);
        rgn_lget(RL_I64); drc_b(0xB9); rgn_lset(to);
        return RgnFpuRange{ 0, 53 };
    }
}

static void rgn_fpu_clear_c1(void) {
    if (rgn_fpu.at.c1_clear) return;
    rgn_lget(RL_FSW); drc_iconst(0xFDFF); drc_b(0x71); rgn_lset(RL_FSW);
    rgn_fpu.at.c1_clear = true;
}
/* C1 and PE from a value and RL_FR, what it was rounded to; C1 when that is larger, or larger in magnitude */
static void rgn_fpu_rounding_flags(uint32_t value, bool magnitude) {
    rgn_lget(RL_FSW);
    if (!rgn_fpu.at.c1_clear) { drc_iconst(0xFDFF); drc_b(0x71); }
    rgn_lget(RL_FR); if (magnitude) drc_b(0x99);
    rgn_lget(value); if (magnitude) drc_b(0x99);
    drc_b(0x64); drc_iconst(9); drc_b(0x74); drc_b(0x72);
    if (!rgn_fpu.entry.inexact) { rgn_lget(RL_FR); rgn_lget(value); drc_b(0x62); drc_iconst(5); drc_b(0x74); drc_b(0x72); }
    rgn_lset(RL_FSW);
    rgn_fpu.at.c1_clear = false;
}

/* push a value rounded to an integer, by the rounding mode */
static void rgn_fpu_round(uint32_t value) {
    static const uint8_t how[4] = { 0x9E, 0x9C, 0x9B, 0x9D };      /* nearest, floor, ceil, trunc */
    if (rgn_fpu.now.rc) { rgn_lget(value); drc_b(how[(rgn_fpu.entry.cw >> 10) & 3]); return; }
    const auto is = [](uint32_t rc) { rgn_lget(RL_FCW); drc_iconst(0xC00); drc_b(0x71); drc_iconst(rc << 10); drc_b(0x46); drc_b(0x04); drc_b(0x7C); };
    is(3); rgn_lget(value); drc_b(how[3]); drc_b(0x05);
    is(0); rgn_lget(value); drc_b(how[0]); drc_b(0x05);
    is(1); rgn_lget(value); drc_b(how[1]); drc_b(0x05);
    rgn_lget(value); drc_b(how[2]);
    drc_b(0x0B); drc_b(0x0B); drc_b(0x0B);
}

/* FST m32: the value rounded to single precision, its bits in RL_X1 and itself in RL_FR */
static void rgn_fpu_to_f32(uint32_t value) {
    rgn_lget(value); drc_b(0xB6); drc_b(0xBC); rgn_ltee(RL_X1);
    drc_iconst(1); drc_b(0x74); drc_iconst(0x02000000u); drc_b(0x6B); drc_iconst(0xFC000000u); drc_b(0x4F);   /* exponent 0, 1, 254, 255 */
    rgn_lget(value); rgn_f64const(0); drc_b(0x62); drc_b(0x71);
    rgn_fpu_quit_if(FQ_STORE);
    rgn_lget(RL_X1); drc_b(0xBE); drc_b(0xBB); rgn_lset(RL_FR);
    /* that was to the nearest: one step back where it was the wrong way */
    const auto directed = [value](unsigned rc) {
        const auto sign = [] { rgn_lget(RL_X1); drc_iconst(31); drc_b(0x75); drc_iconst(1); drc_b(0x74); };      /* -2 for a negative one */
        rgn_lget(RL_X1);
        if (rc == 3) { rgn_lget(RL_FR); drc_b(0x99); rgn_lget(value); drc_b(0x99); drc_b(0x64); drc_b(0x6B); }
        else {
            rgn_lget(RL_FR); rgn_lget(value); drc_b(rc == 1 ? 0x64 : 0x63);
            if (rc == 1) { drc_iconst(0xFFFFFFFFu); sign(); drc_b(0x6B); } else { drc_iconst(1); sign(); drc_b(0x6A); }
            drc_b(0x6C); drc_b(0x6A);
        }
        rgn_lset(RL_X1);
        rgn_lget(RL_X1); drc_b(0xBE); drc_b(0xBB); rgn_lset(RL_FR);
    };
    if (rgn_fpu.now.rc) {
        const unsigned rc = (rgn_fpu.entry.cw >> 10) & 3;
        if (rc) directed(rc);
        return;
    }
    const auto is = [](uint32_t rc) { rgn_lget(RL_FCW); drc_iconst(0xC00); drc_b(0x71); drc_iconst(rc << 10); drc_b(0x46); drc_b(0x04); drc_b(0x40); };
    rgn_lget(RL_FCW); drc_iconst(0xC00); drc_b(0x71); drc_b(0x04); drc_b(0x40);
    is(3); directed(3); drc_b(0x05);
    is(1); directed(1); drc_b(0x05); directed(2); drc_b(0x0B);
    drc_b(0x0B); drc_b(0x0B);
}

static void rgn_fpu_compare(uint32_t a, uint32_t b, bool with_zero) {
    const auto other = [&] { if (with_zero) rgn_f64const(0); else rgn_lget(b); };
    rgn_lget(RL_FSW); drc_iconst(0xB8FF); drc_b(0x71);
    rgn_lget(a); other(); drc_b(0x61); drc_iconst(14); drc_b(0x74); drc_b(0x72);
    rgn_lget(a); other(); drc_b(0x63); drc_iconst(8); drc_b(0x74); drc_b(0x72);
    rgn_lset(RL_FSW);
    rgn_fpu.at.c1_clear = true;
}

/* st(i) = st(i) op value, or the other way around */
static void rgn_fpu_arith(uint8_t op, unsigned dst, uint32_t value, const RgnFpuRange& rv) {
    const RgnFpuRange rd = rgn_fpu.at.r[dst];
    const uint32_t d = RL_F0 + dst;
    RgnFpuRange r;
    const bool div = op == FO_DIV || op == FO_DIVR, swap = op == FO_SUBR || op == FO_DIVR;
    if (op == FO_MUL) r = RgnFpuRange{ rd.low + rv.low, rd.high + rv.high };
    else if (div) {
        const RgnFpuRange& n = swap ? rv : rd; const RgnFpuRange& by = swap ? rd : rv;
        r = RgnFpuRange{ n.low - by.high - 53, n.high - by.low + 1 };
        rgn_lget(swap ? d : value); rgn_f64const(0); drc_b(0x61);
        rgn_fpu_quit_if(FQ_ZERO);
    } else r = RgnFpuRange{ std::min(rd.low, rv.low), std::max(rd.high, rv.high) + 1 };
    rgn_fpu.used |= (uint8_t)(1u << dst);
    rgn_lget(swap ? value : d); rgn_lget(swap ? d : value);
    drc_b(op == FO_ADD ? 0xA0 : op == FO_MUL ? 0xA2 : div ? 0xA3 : 0xA1);
    if (r.low < -RGN_FPU_LIMIT || r.high > RGN_FPU_LIMIT) {
        rgn_ltee(RL_FR); drc_b(0xBD); rgn_fpu_far();
        rgn_fpu_quit_if(FQ_RESULT);
        rgn_lget(RL_FR);
        r = RGN_FPU_CHECKED;
    }
    rgn_fset(dst, r);
}

/* a helper's call that needs none. False: it is one that is called */
static bool rgn_fpu_emit(const DRCIRRec* r, const DRCIRRec* end) {
    if (!rgn_fpu.on) return false;
    uint8_t op = rgn_fpu_op(r->x);
    if (op == FO_NONE) return false;
    RgnFpuState& s = rgn_fpu.now;
    if (op == FO_BEGIN) {
        if (!rgn_fpu_begin(r, end)) { rgn_fail(14); return true; }
        if (rgn_fpu.at.switched) {
            rgn_fpu_switched();
            rgn_fpu_quit_if(FQ_SWITCHED);
            rgn_fpu.at.switched = false;
        }
        if (rgn_fpu_calls_helper(r, end) == 1) { rgn_fpu_give(); rgn_fpu.in_memory = true; return false; }
        rgn_known(FC_RETOP, 0);
        return true;
    }
    const uint32_t op1 = drc_cv_val[FC_OP1] & 7, op2 = drc_cv_val[FC_OP2] & 7;
    if (rgn_fpu.in_memory) {
        if (op == FO_END) {                              /* done: take the state back, or leave here */
            drc_iconst((uint32_t)(uintptr_t)rgn_now); drc_iconst(s.top); drc_iconst(s.valid);
            RGN_CALL(rgn_fpu_again, 3, 1); drc_b(0x45);
            const DRCIRRec* br = r + 1;
            if (br >= end || br->op != DRCIR_BR) { rgn_fail(15); return true; }
            rgn_rare(); rgn_open(0x04, LK_TMP);
            rgn_leave_by((const DRCIRRec*)(uintptr_t)br->x, end);
            rgn_end();
            rgn_fpu.in_memory = false;
            rgn_fpu_load_state();
            for (RgnFpuRange& q : rgn_fpu.at.r) q = RGN_FPU_CHECKED;
            rgn_fpu.at.c1_clear = rgn_fpu.at.switched = false;
            rgn_known(FC_RETOP, 0);
            return true;
        }
        rgn_fpu_after(op, op1, op2, s);
        return false;
    }
    if (op == FO_CHECK || op == FO_END || op == FO_WAIT) { rgn_known(FC_RETOP, 0); return true; }

    const unsigned top = s.top;
    const uint32_t st = RL_F0 + top;
    const auto full = [&](unsigned i) { return (s.valid >> i) & 1; };
    /* every register it takes has to have a value, and one it fills must not */
    const auto need = [&](bool ok) { if (!ok) rgn_fpu_quit_now(FQ_STACK); };
    const unsigned next = (top - 1) & 7;
    switch (op) {
    case FO_LDF32: case FO_LDF64: case FO_LDI16: case FO_LDI32: case FO_LDI64: {
        need(!full(next));
        const RgnFpuRange q = rgn_fpu_fetch(op, FC_OP1, RL_FR);
        rgn_lget(RL_FR); rgn_fset(next, q);
        rgn_fpu_clear_c1();
        break;
    }
    case FO_EAF32: case FO_EAF64: case FO_EAI16: case FO_EAI32:
        rgn_fpu.operand = rgn_fpu_fetch((uint8_t)(op - FO_EAF32 + FO_LDF32), FC_ADDR, RL_FM);
        break;
    case FO_ADD: case FO_MUL: case FO_SUB: case FO_SUBR: case FO_DIV: case FO_DIVR:
        need(full(op1) && full(op2));
        rgn_fpu.used |= (uint8_t)(1u << op2);
        rgn_fpu_arith(op, op1, RL_F0 + op2, rgn_fpu.at.r[op2]);
        break;
    case FO_ADD_EA: case FO_MUL_EA: case FO_SUB_EA: case FO_SUBR_EA: case FO_DIV_EA: case FO_DIVR_EA:
        need(full(op1));
        rgn_fpu_arith((uint8_t)(op - FO_ADD_EA + FO_ADD), op1, RL_FM, rgn_fpu.operand);
        break;
    case FO_COM:
        need(full(op1) && full(op2));
        rgn_fpu.used |= (uint8_t)((1u << op1) | (1u << op2));
        rgn_fpu_compare(RL_F0 + op1, RL_F0 + op2, false);
        break;
    case FO_COM_EA:
        need(full(op1));
        rgn_fpu.used |= (uint8_t)(1u << op1);
        rgn_fpu_compare(RL_F0 + op1, RL_FM, false);
        break;
    case FO_TST:
        need(full(top));
        rgn_fpu.used |= (uint8_t)(1u << top);
        rgn_fpu_compare(st, 0, true);
        break;
    case FO_STF32:
        need(full(top));
        rgn_fpu.used |= (uint8_t)(1u << top);
        rgn_fpu_to_f32(st);
        rgn_fpu_write(FC_ADDR, 4, [] { rgn_lget(RL_X1); });
        rgn_fpu_rounding_flags(st, true);
        break;
    case FO_STF64:
        need(full(top));
        rgn_fpu.used |= (uint8_t)(1u << top);
        rgn_fpu_write(FC_ADDR, 8, [st] { rgn_lget(st); drc_b(0xBD); });
        rgn_fpu_clear_c1();
        break;
    case FO_STI16: case FO_STI32: case FO_STI64: {
        need(full(top));
        rgn_fpu.used |= (uint8_t)(1u << top);
        rgn_fpu_round(st); rgn_ltee(RL_FR);
        const double low = op == FO_STI16 ? -32768.0 : op == FO_STI32 ? -2147483648.0 : -9223372036854775808.0;
        rgn_f64const(low); drc_b(0x66);
        rgn_lget(RL_FR); rgn_f64const(-low); drc_b(0x63);
        drc_b(0x71); drc_b(0x45);
        rgn_fpu_quit_if(FQ_STORE);
        rgn_lget(RL_FR);
        if (op == FO_STI64) { rgn_fc(0x06); rgn_lset(RL_I64); rgn_fpu_write(FC_ADDR, 8, [] { rgn_lget(RL_I64); }); }
        else { rgn_fc(0x02); rgn_lset(RL_X1); rgn_fpu_write(FC_ADDR, op == FO_STI16 ? 2 : 4, [] { rgn_lget(RL_X1); }); }
        rgn_fpu_rounding_flags(st, true);
        break;
    }
    case FO_POP: need(full(top)); break;
    case FO_XCH: {
        need(full(op1) && full(op2));
        const RgnFpuRange a = rgn_fpu.at.r[op1], b = rgn_fpu.at.r[op2];
        if (op1 != op2) { rgn_fget(op1); rgn_fget(op2); rgn_fset(op1, b); rgn_fset(op2, a); }
        rgn_fpu_clear_c1();
        break;
    }
    case FO_STR:
        need(full(op1));
        if (op1 != op2) { const RgnFpuRange q = rgn_fpu.at.r[op1]; rgn_fget(op1); rgn_fset(op2, q); }
        rgn_fpu_clear_c1();
        break;
    case FO_LDR: {
        need(full(op1) && !full(next));
        const RgnFpuRange q = rgn_fpu.at.r[op1];
        rgn_fget(op1); rgn_fset(next, q);
        rgn_fpu_clear_c1();
        break;
    }
    case FO_LD1: case FO_LDZ:
        need(!full(next));
        rgn_f64const(op == FO_LD1 ? 1.0 : 0.0); rgn_fset(next, RgnFpuRange{ 0, 0 });
        rgn_fpu_clear_c1();
        break;
    case FO_FREE: case FO_INC: case FO_DEC: case FO_NOP: break;
    case FO_CHS: case FO_ABS: {
        need(full(top));
        const RgnFpuRange q = rgn_fpu.at.r[top];
        rgn_fget(top); drc_b(op == FO_CHS ? 0x9A : 0x99); rgn_fset(top, q);
        rgn_fpu_clear_c1();
        break;
    }
    case FO_SQRT: {
        need(full(top));
        const RgnFpuRange q = rgn_fpu.at.r[top];
        rgn_fget(top); rgn_f64const(0); drc_b(0x63);
        rgn_fpu_quit_if(FQ_RESULT);
        rgn_fget(top); drc_b(0x9F); rgn_fset(top, RgnFpuRange{ q.low / 2 - 54, std::max(q.high, 0) / 2 + 1 });
        rgn_fpu_clear_c1();
        break;
    }
    case FO_RND: {
        need(full(top));
        const RgnFpuRange q = rgn_fpu.at.r[top];
        rgn_fpu.used |= (uint8_t)(1u << top);
        rgn_fpu_round(st); rgn_lset(RL_FR);
        rgn_fpu_rounding_flags(st, false);
        rgn_lget(RL_FR); rgn_fset(top, RgnFpuRange{ std::max(q.low, 0), std::max(q.high, 0) + 1 });
        break;
    }
    case FO_LDCW:
        rgn_fpu_read(FC_ADDR, 2);
        rgn_lget(RL_X1); drc_iconst(FPU_ArchitectureType <= FPU_ARCHTYPE_8087 ? (uint32_t)FPUControlWord::mask8087 : (uint32_t)FPUControlWord::maskNon8087);
        drc_b(0x71); drc_iconst(FPUControlWord::reservedMask); drc_b(0x72); rgn_lset(RL_X1);
        /* rounding must stay masked, and nothing that is pending may stop to be */
        rgn_lget(RL_FSW); drc_iconst(0x20); drc_b(0x72);
        rgn_lget(RL_X1); drc_iconst(0xFFFFFFFFu); drc_b(0x73); drc_b(0x71); drc_iconst(0x3F); drc_b(0x71);
        rgn_fpu_quit_if(FQ_CONTROL);
        drc_iconst((uint32_t)(uintptr_t)&fpu.cw.reg); rgn_lget(RL_X1); rgn_ltee(RL_FCW); drc_store16();
        break;
    case FO_STCW: rgn_fpu_write(FC_ADDR, 2, [] { rgn_lget(RL_FCW); }); break;
    case FO_STSW: rgn_fpu_write(FC_OP1, 2, [] { drc_getl(FC_OP2); }); break;
    default: rgn_fail(16); break;
    }
    rgn_fpu_after(op, op1, op2, s);
    return true;
}

/* a word of the unit that is loaded: the status word, for FNSTSW */
static bool rgn_fpu_status(const DRCIRRec* r) {
    if (!rgn_fpu.on || rgn_fpu.in_memory || r->b || r->x != (uint32_t)(uintptr_t)&fpu.sw.reg) return false;
    rgn_lget(RL_FSW); drc_iconst(0xC7FF); drc_b(0x71); drc_iconst((uint32_t)rgn_fpu.now.top << 11); drc_b(0x72);
    return true;
}

static void rgn_fpu_node_begins(int i) {
    if (!rgn_fpu.on) return;
    const RgnNode& n = rgn_nodes[i];
    rgn_fpu.now = rgn_fpu_in[i].second;
    rgn_fpu.in_memory = false;
    if (i != 0 && !n.loop && n.nfwd < 2) rgn_fpu.at = rgn_fpu_out[n.idom];       /* its only way in */
    else {
        for (RgnFpuRange& q : rgn_fpu.at.r) q = i == 0 && !n.loop ? RGN_FPU_CHECKED : RGN_FPU_ANY;
        rgn_fpu.at.c1_clear = false;
        rgn_fpu.at.switched = rgn_fpu.faults && (i != 0 || n.loop);
    }
}
static void rgn_fpu_node_ends(int i) {
    if (!rgn_fpu.on) return;
    if (rgn_fpu.in_memory) { rgn_fail(17); return; }
    rgn_fpu_out[i] = rgn_fpu.at;
}

/* the entry's part: the block's own function when the unit is not as it was */
static void rgn_fpu_entry(uint32_t own) {
    if (!rgn_fpu.on) return;
    const RgnFpuEntry& e = rgn_fpu.entry;
    const unsigned mask = rgn_fpu.used | rgn_fpu.mod;
    const auto at = [](const void* p) { drc_iconst((uint32_t)(uintptr_t)p); };
    at(&fpu.regvalid[0]); rgn_load(0x29, 0, 0); rgn_i64const((int64_t)rgn_fpu_valid_of(e.valid)); drc_b(0x52);
    if (mask) {
        at(&fpu.use80[0]); rgn_load(0x29, 0, 0); rgn_i64const((int64_t)rgn_fpu_valid_of(mask)); drc_b(0x83);
        drc_b(0x50); drc_b(0x45); drc_b(0x72);
    }
    /* the top, PE when it was set, and nothing pending that is not masked */
    at(&fpu.sw.reg); drc_load16u(); rgn_lset(RL_FSW);
    at(&fpu.cw.reg); drc_load16u(); rgn_lset(RL_FCW);
    rgn_lget(RL_FSW); drc_iconst(0x3800u | (e.inexact ? 0x20u : 0u)); drc_b(0x71);
    drc_iconst(((uint32_t)e.top << 11) | (e.inexact ? 0x20u : 0u)); drc_b(0x73); drc_b(0x72);
    rgn_lget(RL_FSW); rgn_lget(RL_FCW); drc_iconst(0xFFFFFFFFu); drc_b(0x73); drc_b(0x71); drc_iconst(0x3F); drc_b(0x71); drc_b(0x72);
    const uint32_t rc = e.rc ? 0xC00u : 0;
    rgn_lget(RL_FCW); drc_iconst(rc | 0x20u); drc_b(0x71); drc_iconst((e.cw & rc) | 0x20u); drc_b(0x73); drc_b(0x72);
    at(&cpu.cr0); drc_load32(); drc_iconst(CR0_FPUEMULATION | CR0_TASKSWITCH); drc_b(0x71); drc_b(0x72);
    at(&rgn_fpu_skip); drc_load32(); drc_b(0x72);
    for (unsigned i = 0; i < 8; i++)
        if (mask & e.valid & (1u << i)) { at(&fpu.regs[i]); rgn_load(0x29, 3, 0); rgn_fpu_far(); drc_b(0x72); }
    drc_b(0x04); drc_b(0x40);
    at(rgn_now); RGN_CALL(rgn_fpu_enter, 1, 1); drc_b(0x45);
    drc_b(0x04); drc_b(0x40);
    drc_iconst(own & 0x7FFFFFFFu);
    drc_b(0x13); drc_uleb(DRC_TYPE_BLOCK); drc_b(0x00);
    drc_b(0x0B);
    drc_b(0x0B);
    rgn_fpu_load_state();
}
