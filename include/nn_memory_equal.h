/* Equality-only memory comparison for rollback's page scans. GPL-2.0-or-later. */
#ifndef DOSBOX_NN_MEMORY_EQUAL_H
#define DOSBOX_NN_MEMORY_EQUAL_H
#include <cstddef>
#include <cstdint>
#include <cstring>
#if defined(__wasm_simd128__)
#include <wasm_simd128.h>
#endif
static inline bool NN_MemoryEqual(const uint8_t *a, const uint8_t *b, size_t bytes) {
#if defined(__wasm_simd128__)
    // libc memcmp also determines byte ordering; rollback only needs equality.
    // Compare four vectors at once, including unaligned guest memory safely.
    while (bytes >= 64) {
        const v128_t d0 = wasm_v128_xor(wasm_v128_load(a), wasm_v128_load(b));
        const v128_t d1 = wasm_v128_xor(wasm_v128_load(a+16), wasm_v128_load(b+16));
        const v128_t d2 = wasm_v128_xor(wasm_v128_load(a+32), wasm_v128_load(b+32));
        const v128_t d3 = wasm_v128_xor(wasm_v128_load(a+48), wasm_v128_load(b+48));
        if (wasm_v128_any_true(wasm_v128_or(wasm_v128_or(d0,d1),wasm_v128_or(d2,d3)))) return false;
        a += 64; b += 64; bytes -= 64;
    }
#endif
    return std::memcmp(a,b,bytes) == 0;
}
#endif
