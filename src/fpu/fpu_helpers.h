#ifndef DOSBOX_FPU_HELPERS_H
#define DOSBOX_FPU_HELPERS_H

#include "fpu_state.h"

/* Registers whose value a double holds exactly are kept as only that. For the
 * builds that compute with doubles anyway and have no other way to be quick. */
#ifndef FPU_EXACT_F64
#if defined(__EMSCRIPTEN__) && !defined(HAS_LONG_DOUBLE) && !C_FPU_X86
#define FPU_EXACT_F64 1
#else
#define FPU_EXACT_F64 0
#endif
#endif

namespace fpu_detail {

enum class InputClass {
    Unsupported,
    NaN,
    Normal,
    Infinity,
    Zero,
    Denormal,
};

enum class RemainderMode {
    Truncate,
    Nearest,
};

bool CheckException();
bool IsRealMode();
bool UsesPacked16BitRealEnvironment();
bool UsesLinearRealModePointers();
void SetStatusFromHostExceptions();
uint16_t GetTag();
InputClass ClassifyInput(int op);
bool StackValid(int pos);
void SetQNaN(int pos);
void SetInfinity(int pos, bool negative);
bool InputIsInfinity(int op);
bool InputIsNegative(int op);
bool InputIsNaN(int op);
bool InputIsZero(int op);
bool CheckInputDenormals(int op);
bool CheckInputDenormals(int op1, int op2);
bool CheckInputs(int op);
bool CheckInputs(int op1, int op2, bool propagate_nan = true);
void PartialRemainder(double& dividend, double divisor, RemainderMode mode);
#ifdef HAS_LONG_DOUBLE
void PartialRemainder(long double& dividend,
                      long double divisor,
                      RemainderMode mode);
#endif
void RaiseLoadExceptions(bool denormal, bool signaling_nan);
bool Compare(int op1, int op2, bool ordered);
void CompareToCpuFlags(int op1, int op2, bool ordered);


#if FPU_EXACT_F64
/* zero or normal: no NaN, infinity or denormal */
inline bool IsOrdinary(const FPU_Reg_64& value)
{
    const auto exponent = static_cast<uint32_t>(value.raw >> 52u) & 0x7ffu;
    return exponent - 1u < 0x7feu || (value.raw << 1u) == 0;
}

/* a register (8: the operand from memory) with such a value and nothing else to it */
inline bool IsPlain(int op)
{
    return fpu.regvalid[op] && !fpu.use80[op] && !(op == 8 && fpu.ea_denormal) &&
           IsOrdinary(fpu.regs[op]);
}
#endif

} // namespace fpu_detail

#endif
