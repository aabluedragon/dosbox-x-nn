/* Drawing textured triangles of the software Voodoo card with SIMD.
 *
 * raster_generic() in voodoo_emu.cpp works out for every pixel what the registers say, although they stay the same
 * for a whole triangle. Here that is done once for a combination of registers (raster_plan, kept in its raster_info),
 * and a scanline is drawn in passes: depth test, texture coordinates, texels, iterated color, color math, fog, alpha
 * blending, output. Each pass is a short loop over the pixels that are still to be drawn, without the choices of the
 * others, and most do several pixels or all of a pixel's color values at once. Every "which value goes here" of the
 * card's color math is a byte shuffle whose indices the plan holds. (WebAssembly needs this most: one long loop has
 * more values than the processor has registers.)
 *
 * The pixels and the card's counters are exactly those of raster_generic(), which still draws the combinations that
 * raster_plan_make() refuses; tests/voodoo_raster_tests.py compares the two.
 *
 * Needs WASM SIMD, or SSE4.1 (asked at run time). Included by voodoo_emu.cpp only. */

#if defined(__wasm_simd128__)
# include <wasm_simd128.h>
# define VOODOO_RASTER_SIMD 1
# define RASTER_FN
typedef v128_t rvec;
#elif (defined(__x86_64__) || defined(__i386__)) && defined(__GNUC__)
# include <smmintrin.h>
# define VOODOO_RASTER_SIMD 1
# define RASTER_FN __attribute__((target("sse4.1")))
typedef __m128i rvec;
#endif
/* The way in from code compiled without SSE. A 32-bit Windows program's stack need not be aligned to 16 bytes, and GCC
 * realigns it by itself only when the whole file is compiled for SSE. */
#if defined(__i386__)
# define RASTER_ENTRY RASTER_FN __attribute__((force_align_arg_pointer))
#else
# define RASTER_ENTRY RASTER_FN
#endif

#ifdef VOODOO_RASTER_SIMD

#define RASTER_OP static inline __attribute__((always_inline)) RASTER_FN

#if defined(__wasm_simd128__)
static inline bool raster_simd_usable() { return true; }
RASTER_OP rvec rv_load(const void *p) { return wasm_v128_load(p); }
RASTER_OP void rv_store(void *p, rvec a) { wasm_v128_store(p, a); }
RASTER_OP rvec rv_load64(const void *p) { return wasm_v128_load64_zero(p); }
RASTER_OP void rv_store64(void *p, rvec a) { wasm_v128_store64_lane(p, a, 0); }
RASTER_OP rvec rv_set32(INT32 a, INT32 b, INT32 c, INT32 d) { return wasm_i32x4_make(a, b, c, d); }
RASTER_OP rvec rv_low32(UINT32 a) { return wasm_i32x4_replace_lane(wasm_i32x4_const_splat(0), 0, (INT32)a); }
RASTER_OP rvec rv_splat32(INT32 a) { return wasm_i32x4_splat(a); }
RASTER_OP rvec rv_splat16(int a) { return wasm_i16x8_splat((INT16)a); }
RASTER_OP UINT32 rv_get32(rvec a) { return (UINT32)wasm_i32x4_extract_lane(a, 0); }
RASTER_OP rvec rv_and(rvec a, rvec b) { return wasm_v128_and(a, b); }
RASTER_OP rvec rv_or(rvec a, rvec b) { return wasm_v128_or(a, b); }
RASTER_OP rvec rv_xor(rvec a, rvec b) { return wasm_v128_xor(a, b); }
RASTER_OP rvec rv_andnot(rvec a, rvec no) { return wasm_v128_andnot(a, no); }
RASTER_OP rvec rv_add32(rvec a, rvec b) { return wasm_i32x4_add(a, b); }
RASTER_OP rvec rv_sub32(rvec a, rvec b) { return wasm_i32x4_sub(a, b); }
RASTER_OP rvec rv_mul32(rvec a, rvec b) { return wasm_i32x4_mul(a, b); }
RASTER_OP rvec rv_mulpairs(rvec a, rvec b) { return wasm_i32x4_dot_i16x8(a, b); }
RASTER_OP rvec rv_eq32(rvec a, rvec b) { return wasm_i32x4_eq(a, b); }
RASTER_OP rvec rv_gt32(rvec a, rvec b) { return wasm_i32x4_gt(a, b); }
template <int N> RASTER_OP rvec rv_srl32(rvec a) { return wasm_u32x4_shr(a, N); }
template <int N> RASTER_OP rvec rv_sll32(rvec a) { return wasm_i32x4_shl(a, N); }
template <int N> RASTER_OP rvec rv_sra32(rvec a) { return wasm_i32x4_shr(a, N); }
RASTER_OP rvec rv_add16(rvec a, rvec b) { return wasm_i16x8_add(a, b); }
RASTER_OP rvec rv_sub16(rvec a, rvec b) { return wasm_i16x8_sub(a, b); }
RASTER_OP rvec rv_mul16(rvec a, rvec b) { return wasm_i16x8_mul(a, b); }
RASTER_OP rvec rv_eq16(rvec a, rvec b) { return wasm_i16x8_eq(a, b); }
RASTER_OP rvec rv_gt16(rvec a, rvec b) { return wasm_i16x8_gt(a, b); }
RASTER_OP rvec rv_maxu16(rvec a, rvec b) { return wasm_u16x8_max(a, b); }
template <int N> RASTER_OP rvec rv_srl16(rvec a) { return wasm_u16x8_shr(a, N); }
RASTER_OP rvec rv_pick(rvec a, rvec index) { return wasm_i8x16_swizzle(a, index); }
RASTER_OP rvec rv_wide16(rvec a) { return wasm_u16x8_extend_low_u8x16(a); }
RASTER_OP rvec rv_pack32(rvec a, rvec b) { return wasm_i16x8_narrow_i32x4(a, b); }
RASTER_OP rvec rv_packu32(rvec a, rvec b) { return wasm_u16x8_narrow_i32x4(a, b); }
RASTER_OP rvec rv_pack16(rvec a, rvec b) { return wasm_u8x16_narrow_i16x8(a, b); }
RASTER_OP rvec rv_zip32(rvec a, rvec b) { return wasm_i32x4_shuffle(a, b, 0, 4, 1, 5); }
RASTER_OP rvec rv_zip64(rvec a, rvec b) { return wasm_i64x2_shuffle(a, b, 0, 2); }
RASTER_OP rvec rv_high64(rvec a) { return wasm_i64x2_shuffle(a, a, 1, 1); }
RASTER_OP rvec rv_ziphigh64(rvec a, rvec b) { return wasm_i64x2_shuffle(a, b, 1, 3); }
RASTER_OP rvec rv_even32(rvec a, rvec b) { return wasm_i32x4_shuffle(a, b, 0, 2, 4, 6); }
RASTER_OP rvec rv_odd32(rvec a, rvec b) { return wasm_i32x4_shuffle(a, b, 1, 3, 5, 7); }
RASTER_OP UINT32 rv_bits16(rvec a) { return wasm_i16x8_bitmask(a); }
RASTER_OP UINT32 rv_bits32(rvec a) { return wasm_i32x4_bitmask(a); }
#else
static inline bool raster_simd_usable() { return __builtin_cpu_supports("sse4.1") != 0; }
RASTER_OP rvec rv_load(const void *p) { return _mm_loadu_si128((const __m128i *)p); }
RASTER_OP void rv_store(void *p, rvec a) { _mm_storeu_si128((__m128i *)p, a); }
RASTER_OP rvec rv_load64(const void *p) { return _mm_loadl_epi64((const __m128i *)p); }
RASTER_OP void rv_store64(void *p, rvec a) { _mm_storel_epi64((__m128i *)p, a); }
RASTER_OP rvec rv_set32(INT32 a, INT32 b, INT32 c, INT32 d) { return _mm_set_epi32(d, c, b, a); }
RASTER_OP rvec rv_low32(UINT32 a) { return _mm_cvtsi32_si128((int)a); }
RASTER_OP rvec rv_splat32(INT32 a) { return _mm_set1_epi32(a); }
RASTER_OP rvec rv_splat16(int a) { return _mm_set1_epi16((INT16)a); }
RASTER_OP UINT32 rv_get32(rvec a) { return (UINT32)_mm_cvtsi128_si32(a); }
RASTER_OP rvec rv_and(rvec a, rvec b) { return _mm_and_si128(a, b); }
RASTER_OP rvec rv_or(rvec a, rvec b) { return _mm_or_si128(a, b); }
RASTER_OP rvec rv_xor(rvec a, rvec b) { return _mm_xor_si128(a, b); }
RASTER_OP rvec rv_andnot(rvec a, rvec no) { return _mm_andnot_si128(no, a); }
RASTER_OP rvec rv_add32(rvec a, rvec b) { return _mm_add_epi32(a, b); }
RASTER_OP rvec rv_sub32(rvec a, rvec b) { return _mm_sub_epi32(a, b); }
RASTER_OP rvec rv_mul32(rvec a, rvec b) { return _mm_mullo_epi32(a, b); }
RASTER_OP rvec rv_mulpairs(rvec a, rvec b) { return _mm_madd_epi16(a, b); }
RASTER_OP rvec rv_eq32(rvec a, rvec b) { return _mm_cmpeq_epi32(a, b); }
RASTER_OP rvec rv_gt32(rvec a, rvec b) { return _mm_cmpgt_epi32(a, b); }
template <int N> RASTER_OP rvec rv_srl32(rvec a) { return _mm_srli_epi32(a, N); }
template <int N> RASTER_OP rvec rv_sll32(rvec a) { return _mm_slli_epi32(a, N); }
template <int N> RASTER_OP rvec rv_sra32(rvec a) { return _mm_srai_epi32(a, N); }
RASTER_OP rvec rv_add16(rvec a, rvec b) { return _mm_add_epi16(a, b); }
RASTER_OP rvec rv_sub16(rvec a, rvec b) { return _mm_sub_epi16(a, b); }
RASTER_OP rvec rv_mul16(rvec a, rvec b) { return _mm_mullo_epi16(a, b); }
RASTER_OP rvec rv_eq16(rvec a, rvec b) { return _mm_cmpeq_epi16(a, b); }
RASTER_OP rvec rv_gt16(rvec a, rvec b) { return _mm_cmpgt_epi16(a, b); }
RASTER_OP rvec rv_maxu16(rvec a, rvec b) { return _mm_max_epu16(a, b); }
template <int N> RASTER_OP rvec rv_srl16(rvec a) { return _mm_srli_epi16(a, N); }
RASTER_OP rvec rv_pick(rvec a, rvec index) { return _mm_shuffle_epi8(a, index); }
RASTER_OP rvec rv_wide16(rvec a) { return _mm_cvtepu8_epi16(a); }
RASTER_OP rvec rv_pack32(rvec a, rvec b) { return _mm_packs_epi32(a, b); }
RASTER_OP rvec rv_packu32(rvec a, rvec b) { return _mm_packus_epi32(a, b); }
RASTER_OP rvec rv_pack16(rvec a, rvec b) { return _mm_packus_epi16(a, b); }
RASTER_OP rvec rv_zip32(rvec a, rvec b) { return _mm_unpacklo_epi32(a, b); }
RASTER_OP rvec rv_zip64(rvec a, rvec b) { return _mm_unpacklo_epi64(a, b); }
RASTER_OP rvec rv_high64(rvec a) { return _mm_unpackhi_epi64(a, a); }
RASTER_OP rvec rv_ziphigh64(rvec a, rvec b) { return _mm_unpackhi_epi64(a, b); }
RASTER_OP rvec rv_even32(rvec a, rvec b) { return _mm_castps_si128(_mm_shuffle_ps(_mm_castsi128_ps(a), _mm_castsi128_ps(b), _MM_SHUFFLE(2, 0, 2, 0))); }
RASTER_OP rvec rv_odd32(rvec a, rvec b) { return _mm_castps_si128(_mm_shuffle_ps(_mm_castsi128_ps(a), _mm_castsi128_ps(b), _MM_SHUFFLE(3, 1, 3, 1))); }
RASTER_OP UINT32 rv_bits32(rvec a) { return (UINT32)_mm_movemask_ps(_mm_castsi128_ps(a)); }
RASTER_OP UINT32 rv_bits16(rvec a) { return (UINT32)_mm_movemask_epi8(_mm_packs_epi16(a, _mm_setzero_si128())); }
#endif


/*************************************
 *
 *  Making a plan
 *
 *************************************/

/* A color is four bytes in the order of rgb_union: blue, green, red, alpha. Where the colors of a pixel are: */
enum {
	PICK_NONE = 0x80,								/* 0 */
	/* color path: iterated color, texel; then color0 and color1, which stay the same */
	PICK_ITER = 0, PICK_TEXEL = 4, PICK_COLOR0 = 8, PICK_COLOR1 = 12,
	/* texture unit: the color of the unit before, this unit's texel; then the LOD values */
	PICK_OTHER = 0, PICK_LOCAL = 4, PICK_DETAIL = 8, PICK_LODFRAC = 9,
	/* alpha blending: source, destination, source before the fog */
	PICK_SRC = 0, PICK_DST = 4, PICK_PREFOG = 8
};

/* place of a value for channel c (0-2 color, 3 alpha): the same channel of a color, or its alpha for all */
static inline int pick_color(int base, int c) { return (base == PICK_NONE) ? PICK_NONE : base + c; }
static inline int pick_alpha(int base) { return (base == PICK_NONE) ? PICK_NONE : base + 3; }

static void pick_set(raster_pick *p, int c, int place)
{
	for (int pixel = 0; pixel < 2; pixel++)
	{
		UINT8 *varying = &p->varying[(pixel * 4 + c) * 2], *third = &p->third[(pixel * 4 + c) * 2];
		varying[0] = varying[1] = third[0] = third[1] = PICK_NONE;
		if (place < 8) varying[0] = (UINT8)(pixel * 8 + place);
		else if (place != PICK_NONE) third[0] = (UINT8)(pixel * 8 + place - 8);
	}
}

/* does p use the color at place (0 or 4)? */
static bool pick_uses(const raster_pick *p, int place)
{
	for (int i = 0; i < 8; i += 2)
		if ((p->varying[i] & ~3) == place) return true;
	return false;
}

static bool combine_uses(const raster_combine *m, int place)
{
	return pick_uses(&m->other, place) || pick_uses(&m->sub, place) || pick_uses(&m->factor, place) || pick_uses(&m->add, place);
}

static void combine_set(raster_combine *m, int c, int other, int sub, int blend, bool reverse, int add, bool invert)
{
	pick_set(&m->other, c, other);
	pick_set(&m->sub, c, sub);
	pick_set(&m->factor, c, blend);
	pick_set(&m->add, c, add);
	m->factor_xor[c] = m->factor_xor[c + 4] = reverse ? 0 : 0xff;	/* the card's "reverse" bit takes the factor as it is */
	((UINT8 *)&m->invert)[c] = invert ? 0xff : 0;
	if (c == 0) m->subtracts = false;
	if (sub != PICK_NONE) m->subtracts = true;
}

static void raster_plan_texture(raster_texture_plan *p, UINT32 mode)
{
	p->plain = true;
	p->lod_values = false;
	for (int c = 0; c < 4; c++)
	{
		const bool alpha = (c == 3);
		const int local = pick_color(PICK_LOCAL, c), alocal = pick_alpha(PICK_LOCAL);
		const int other = (alpha ? TEXMODE_TCA_ZERO_OTHER(mode) : TEXMODE_TC_ZERO_OTHER(mode)) ? (int)PICK_NONE : pick_color(PICK_OTHER, c);
		const int sub = (alpha ? TEXMODE_TCA_SUB_CLOCAL(mode) : TEXMODE_TC_SUB_CLOCAL(mode)) ? local : (int)PICK_NONE;
		const bool invert = alpha ? TEXMODE_TCA_INVERT_OUTPUT(mode) : TEXMODE_TC_INVERT_OUTPUT(mode);
		int blend = PICK_NONE, add = PICK_NONE;

		switch (alpha ? TEXMODE_TCA_MSELECT(mode) : TEXMODE_TC_MSELECT(mode))
		{
			case 1: blend = local; break;
			case 2: blend = pick_alpha(PICK_OTHER); break;
			case 3: blend = alocal; break;
			case 4: blend = PICK_DETAIL; break;
			case 5: blend = PICK_LODFRAC; break;
			default: break;
		}
		if (alpha) { if (TEXMODE_TCA_ADD_ACLOCAL(mode)) add = alocal; }
		else if (TEXMODE_TC_ADD_ACLOCAL(mode) == 1) add = local;
		else if (TEXMODE_TC_ADD_ACLOCAL(mode) == 2) add = alocal;

		combine_set(&p->math, c, other, sub, blend, alpha ? TEXMODE_TCA_REVERSE_BLEND(mode) : TEXMODE_TC_REVERSE_BLEND(mode), add, invert);
		if (blend == PICK_DETAIL || blend == PICK_LODFRAC) p->lod_values = true;
		if (other != PICK_NONE || sub != PICK_NONE || add != local || invert) p->plain = false;
	}
	if (p->plain) p->lod_values = false;
	p->uses_other = !p->plain && combine_uses(&p->math, PICK_OTHER);
}

/* what the color, alpha, fog, frame buffer and texture modes of a raster_info mean; false: draw it with raster_generic() */
static bool raster_plan_make(raster_plan *p, UINT32 cp, UINT32 am, UINT32 fog, UINT32 fbz, UINT32 tex0, UINT32 tex1, int texcount)
{
	/* rare on a card of this kind */
	if (FBZMODE_ENABLE_STIPPLE(fbz) || FBZMODE_ENABLE_ALPHA_PLANES(fbz) || FBZCP_CC_LOCALSELECT_OVERRIDE(cp) || FBZCP_CCA_LOCALSELECT(cp) > 1)
		return false;
	if (ALPHAMODE_ALPHABLEND(am) && ALPHAMODE_SRCRGBBLEND(am) == 15)
		return false;

	/* depth and output */
	p->rgbzw_clamp = FBZCP_RGBZW_CLAMP(cp);
	p->depth_from_w = FBZMODE_WBUFFER_SELECT(fbz) && !FBZMODE_DEPTH_FLOAT_SELECT(fbz);
	p->depth_from_float_z = FBZMODE_WBUFFER_SELECT(fbz) && FBZMODE_DEPTH_FLOAT_SELECT(fbz);
	p->depth_bias = FBZMODE_ENABLE_DEPTH_BIAS(fbz);
	p->depth_compare_constant = FBZMODE_DEPTH_SOURCE_COMPARE(fbz);
	p->depth_function = FBZMODE_ENABLE_DEPTHBUF(fbz) ? FBZMODE_DEPTH_FUNCTION(fbz) : 7;
	p->write_rgb = FBZMODE_RGB_BUFFER_MASK(fbz);
	p->write_depth = FBZMODE_AUX_BUFFER_MASK(fbz);
	p->dither = FBZMODE_ENABLE_DITHERING(fbz);
	p->dither_subtract = FBZMODE_ALPHA_DITHER_SUBTRACT(fbz);

	/* color path */
	const int others[4] = { PICK_ITER, PICK_TEXEL, PICK_COLOR1, PICK_NONE };
	const int cother = others[FBZCP_CC_RGBSELECT(cp)], aother = others[FBZCP_CC_ASELECT(cp)];
	const int clocal = FBZCP_CC_LOCALSELECT(cp) ? PICK_COLOR0 : PICK_ITER, alocal = FBZCP_CCA_LOCALSELECT(cp) ? PICK_COLOR0 : PICK_ITER;
	p->tested_color = FBZCP_CC_RGBSELECT(cp);
	p->tested_alpha = FBZCP_CC_ASELECT(cp);
	for (int c = 0; c < 4; c++)
	{
		const bool alpha = (c == 3);
		const int other = alpha ? pick_alpha(aother) : pick_color(cother, c);
		const int local = alpha ? pick_alpha(alocal) : pick_color(clocal, c);
		int blend = PICK_NONE, add = PICK_NONE;

		switch (alpha ? FBZCP_CCA_MSELECT(cp) : FBZCP_CC_MSELECT(cp))
		{
			case 1: blend = local; break;
			case 2: blend = pick_alpha(aother); break;
			case 3: blend = pick_alpha(alocal); break;
			case 4: blend = pick_alpha(PICK_TEXEL); break;
			case 5: if (!alpha) blend = pick_color(PICK_TEXEL, c); break;
			default: break;
		}
		if (alpha) { if (FBZCP_CCA_ADD_ACLOCAL(cp)) add = local; }
		else if (FBZCP_CC_ADD_ACLOCAL(cp) == 1) add = local;
		else if (FBZCP_CC_ADD_ACLOCAL(cp) == 2) add = pick_alpha(alocal);

		combine_set(&p->math, c,
			(alpha ? FBZCP_CCA_ZERO_OTHER(cp) : FBZCP_CC_ZERO_OTHER(cp)) ? (int)PICK_NONE : other,
			(alpha ? FBZCP_CCA_SUB_CLOCAL(cp) : FBZCP_CC_SUB_CLOCAL(cp)) ? local : (int)PICK_NONE,
			blend, alpha ? FBZCP_CCA_REVERSE_BLEND(cp) : FBZCP_CC_REVERSE_BLEND(cp), add,
			alpha ? FBZCP_CCA_INVERT_OUTPUT(cp) : FBZCP_CC_INVERT_OUTPUT(cp));
	}

	/* pixels that are not drawn */
	p->chroma_key = FBZMODE_ENABLE_CHROMAKEY(fbz);
	p->alpha_mask = FBZMODE_ENABLE_ALPHA_MASK(fbz);
	p->alpha_function = ALPHAMODE_ALPHATEST(am) ? ALPHAMODE_ALPHAFUNCTION(am) : 7;
	p->tests = p->chroma_key || p->alpha_mask || p->alpha_function != 7;

	/* fog */
	p->fog = FOGMODE_ENABLE_FOG(fog);
	p->fog_constant = FOGMODE_FOG_CONSTANT(fog);
	p->fog_source = FOGMODE_FOG_ZALPHA(fog);
	p->fog_zones = FOGMODE_FOG_ZONES(fog);
	p->fog_dither = FOGMODE_FOG_DITHER(fog);
	p->fog_no_color = FOGMODE_FOG_ADD(fog) && !p->fog_constant;
	p->fog_replaces = FOGMODE_FOG_MULT(fog);
	p->float_w = p->depth_from_w || (p->fog && !p->fog_constant && p->fog_source == 0);

	/* alpha blending: source * factor + destination * factor, for one pixel in 16-bit lanes */
	p->blend = ALPHAMODE_ALPHABLEND(am);
	if (p->blend)
		for (int i = 0; i < 8; i++)
		{
			const int c = i & 3;
			const bool dst = (i >= 4);
			int from = PICK_NONE, invert = 0;			/* the factor is (value ^ invert) + 1 */

			if (c == 3)									/* alpha is kept or not */
				invert = ((dst ? ALPHAMODE_DSTALPHABLEND(am) : ALPHAMODE_SRCALPHABLEND(am)) == 4) ? 0xff : 0;
			else
				switch (dst ? ALPHAMODE_DSTRGBBLEND(am) : ALPHAMODE_SRCRGBBLEND(am))
				{
					case 1: from = pick_alpha(PICK_SRC); break;
					case 2: from = pick_color(dst ? PICK_SRC : PICK_DST, c); break;
					case 3: from = pick_alpha(PICK_DST); break;
					case 4: invert = 0xff; break;
					case 5: from = pick_alpha(PICK_SRC); invert = 0xff; break;
					case 6: from = pick_color(dst ? PICK_SRC : PICK_DST, c); invert = 0xff; break;
					case 7: from = pick_alpha(PICK_DST); invert = 0xff; break;
					case 15: from = pick_color(PICK_PREFOG, c); break;
					default: break;
				}
			p->blend_factor[i * 2] = (UINT8)from;
			p->blend_factor[i * 2 + 1] = PICK_NONE;
			p->blend_xor[i] = (INT16)invert;
		}

	/* textures */
	if (texcount >= 1) raster_plan_texture(&p->texture[0], tex0);
	if (texcount >= 2) raster_plan_texture(&p->texture[1], tex1);
	p->uses_iterated = combine_uses(&p->math, PICK_ITER) || (p->fog && !p->fog_constant && p->fog_source == 1);
	p->uses_texel = combine_uses(&p->math, PICK_TEXEL);
	if (p->tests)
	{
		if (p->tested_color == 0 || p->tested_alpha == 0) p->uses_iterated = true;
		if (p->tested_color == 1 || p->tested_alpha == 1) p->uses_texel = true;
	}
	return true;
}


/*************************************
 *
 *  The passes
 *
 *************************************/

/* A scanline is drawn in pieces of this many pixels, so that everything stays in the first level cache. The loops
   work on up to 8 pixels at once and may go beyond the last one. */
#define RASTER_PIECE		256
#define RASTER_ROOM			(RASTER_PIECE + 8)

static struct {
	/* by position in the piece */
	UINT16 depth[RASTER_ROOM], wfloat[RASTER_ROOM];
	/* by number of the pixel among those that are still to be drawn; at is its position */
	UINT16 at[RASTER_ROOM];
	INT32 s[RASTER_ROOM], t[RASTER_ROOM], lod[RASTER_ROOM];
	UINT32 texel[RASTER_ROOM], texel1[RASTER_ROOM], lodvalues[RASTER_ROOM];
	UINT32 iterated[RASTER_ROOM], color[RASTER_ROOM], fogged[RASTER_ROOM];
} rspan;
static const UINT32 raster_nothing[RASTER_ROOM] = { 0 };

/* W (or Z) as the 4.12 floating point number the card keeps in its depth buffer */
RASTER_OP UINT16 raster_float_depth(UINT32 value)
{
	if ((value & 0xffff0000) == 0)
		return 0xffff;
	const int exp = count_leading_zeros(value);
	const UINT32 result = ((UINT32)exp << 12) | ((~value >> (19 - exp)) & 0xfff);
	return (UINT16)((result < 0xffff) ? result + 1 : result);
}

/* the depth of count pixels */
RASTER_FN static void raster_depth(const raster_plan *p, INT32 count, INT32 iterz, INT32 dzdx, INT64 iterw, INT64 dwdx, INT32 bias)
{
	if (p->float_w)
		for (INT32 i = 0; i < count; i++, iterw += dwdx)
			rspan.wfloat[i] = (iterw & LONGTYPE(0xffff00000000)) ? 0 : raster_float_depth((UINT32)iterw);

	if (p->depth_from_w)
		memcpy(rspan.depth, rspan.wfloat, (size_t)count * 2);
	else if (p->depth_from_float_z)
		for (INT32 i = 0; i < count; i++, iterz = (INT32)((UINT32)iterz + (UINT32)dzdx))
			rspan.depth[i] = (iterz & 0xf0000000) ? 0 : raster_float_depth((UINT32)iterz << 4);
	else
	{
		/* CLAMPED_Z for 8 pixels */
		const UINT32 dz = (UINT32)dzdx;
		const rvec step = rv_splat32((INT32)(dz * 8));
		rvec low = rv_add32(rv_splat32(iterz), rv_set32(0, dzdx, (INT32)(dz * 2), (INT32)(dz * 3)));
		rvec high = rv_add32(low, rv_splat32((INT32)(dz * 4)));
		for (INT32 i = 0; i < count; i += 8)
		{
			rvec a = rv_sra32<12>(low), b = rv_sra32<12>(high);
			if (!p->rgbzw_clamp)
			{
				const rvec bits = rv_splat32(0xfffff), one = rv_splat32(0x10000), keep = rv_splat32(0xffff);
				a = rv_and(a, bits);
				b = rv_and(b, bits);
				a = rv_or(rv_andnot(rv_and(a, keep), rv_eq32(a, bits)), rv_and(rv_eq32(a, one), keep));
				b = rv_or(rv_andnot(rv_and(b, keep), rv_eq32(b, bits)), rv_and(rv_eq32(b, one), keep));
			}
			rv_store(&rspan.depth[i], rv_packu32(a, b));
			low = rv_add32(low, step);
			high = rv_add32(high, step);
		}
	}
	if (p->depth_bias)
		for (INT32 i = 0; i < count; i++)
		{
			INT32 value = rspan.depth[i] + bias;
			CLAMP(value, 0, 0xffff);
			rspan.depth[i] = (UINT16)value;
		}
}

/* bit 0, 1 or 2 of a compare function of the card: less, equal, greater */
#define RASTER_PASSES(function, a, b) (((function) >> (((a) > (b)) + ((a) >= (b)))) & 1)

/* fills at with the pixels that pass the depth test, and says how many */
RASTER_FN static INT32 raster_depth_test(const raster_plan *p, INT32 count, const UINT16 *there, INT32 constant)
{
	const UINT32 function = p->depth_function;
	const rvec eight = rv_splat16(8);
	rvec places = rv_set32(0x10000, 0x30002, 0x50004, 0x70006);
	INT32 n = 0, i = 0;

	if (function == 7)
	{
		for (; i < count; i += 8, places = rv_add16(places, eight))
			rv_store(&rspan.at[i], places);
		return count;
	}
	if (function == 0)
		return 0;

	const rvec less = rv_splat16((function & 1) ? -1 : 0), equal = rv_splat16((function & 2) ? -1 : 0), greater = rv_splat16((function & 4) ? -1 : 0);
	const rvec fixed = rv_splat16(constant);
	for (; i + 8 <= count; i += 8, places = rv_add16(places, eight))
	{
		const rvec a = p->depth_compare_constant ? fixed : rv_load(&rspan.depth[i]), b = rv_load(&there[i]);
		const rvec top = rv_maxu16(a, b), ge = rv_eq16(top, a), le = rv_eq16(top, b);
		UINT32 passed = rv_bits16(rv_or(rv_or(rv_andnot(less, ge), rv_andnot(greater, le)), rv_and(equal, rv_and(ge, le))));
		if (passed == 0xff)
		{
			rv_store(&rspan.at[n], places);
			n += 8;
		}
		else
			for (; passed; passed &= passed - 1)
				rspan.at[n++] = (UINT16)(i + __builtin_ctz(passed));
	}
	for (; i < count; i++)
	{
		const INT32 a = p->depth_compare_constant ? constant : rspan.depth[i], b = there[i];
		rspan.at[n] = (UINT16)i;
		n += RASTER_PASSES(function, a, b);
	}
	return n;
}

/* the iterated color of n pixels: CLAMPED_ARGB */
RASTER_FN static void raster_iterate(bool clamp, INT32 n, bool all, rvec start, rvec step)
{
	const rvec twice = rv_add32(step, step);
	const rvec bits = rv_splat32(0xfff), top = rv_splat16(0xfff), one = rv_splat16(0x100), keep = rv_splat16(0xff);
	rvec a = start, b = rv_add32(start, step);
	for (INT32 k = 0; k < n; k += 2)
	{
		if (!all)
		{
			a = rv_add32(start, rv_mul32(step, rv_splat32(rspan.at[k])));
			b = rv_add32(start, rv_mul32(step, rv_splat32(rspan.at[k + 1])));
		}
		rvec both;
		if (clamp)
			both = rv_pack32(rv_sra32<12>(a), rv_sra32<12>(b));
		else
		{
			both = rv_pack32(rv_and(rv_sra32<12>(a), bits), rv_and(rv_sra32<12>(b), bits));
			both = rv_or(rv_andnot(rv_and(both, keep), rv_eq16(both, top)), rv_and(rv_eq16(both, one), keep));
		}
		rv_store64(&rspan.iterated[k], rv_pack16(both, both));
		if (all)
		{
			a = rv_add32(a, twice);
			b = rv_add32(b, twice);
		}
	}
}

/* (other - sub) * factor / 256 + add for n pixels from their colors a and b, and third: constants, or LOD values of each pixel */
template <bool SUBTRACTS, bool THIRD_VARIES>
RASTER_FN static void raster_combine_loop(const raster_combine *m, INT32 n, const UINT32 *a, const UINT32 *b, const UINT32 *third, UINT32 *out)
{
	const rvec fixed = THIRD_VARIES ? rv_splat32(0) : rv_zip64(rv_load64(third), rv_load64(third));
	const rvec other = rv_load(m->other.varying), other_fixed = rv_pick(fixed, rv_load(m->other.third));
	const rvec sub = rv_load(m->sub.varying), sub_fixed = rv_pick(fixed, rv_load(m->sub.third));
	const rvec factor = rv_load(m->factor.varying), factor_third = rv_load(m->factor.third), factor_fixed = rv_pick(fixed, factor_third);
	const rvec add = rv_load(m->add.varying), add_fixed = rv_pick(fixed, rv_load(m->add.third));
	const rvec flip = rv_load(m->factor_xor), one = rv_splat16(1), low = rv_splat16(0xff), invert = rv_splat32((INT32)m->invert);

	for (INT32 k = 0; k < n; k += 2)
	{
		const rvec from = rv_zip32(rv_load64(&a[k]), rv_load64(&b[k]));
		rvec f = rv_or(rv_pick(from, factor), factor_fixed);
		if (THIRD_VARIES) f = rv_or(f, rv_pick(rv_zip32(rv_load64(&third[k]), rv_splat32(0)), factor_third));
		f = rv_add16(rv_xor(f, flip), one);

		const rvec product = rv_mul16(rv_or(rv_pick(from, other), other_fixed), f);
		rvec sum = rv_add16(rv_srl16<8>(product), rv_or(rv_pick(from, add), add_fixed));
		if (SUBTRACTS)
		{
			/* (a - b) / 256 rounded down is a / 256 - b / 256, less one if the rest of a is the smaller one */
			const rvec minus = rv_mul16(rv_or(rv_pick(from, sub), sub_fixed), f);
			sum = rv_add16(rv_sub16(sum, rv_srl16<8>(minus)), rv_gt16(rv_and(minus, low), rv_and(product, low)));
		}
		rv_store64(&out[k], rv_xor(rv_pack16(sum, sum), invert));	/* packing clamps to 0-255 */
	}
}

/* A texture unit for one scanline. */
struct raster_sampler
{
	const raster_texture_plan *plan;
	const tmu_state *tmu;
	const UINT8 *lod_dither;
	UINT32 mode;
	INT32 lodbase, x;
	INT64 s, t, w, dsdx, dtdx, dwdx;
};

/* fast_reciplog() for a unit that has one LOD only, which needs no logarithm */
RASTER_OP INT64 raster_reciprocal(INT64 value)
{
	const bool neg = value < 0;
	UINT64 size = (UINT64)(neg ? -value : value);
	int exp = 0;
	if (size & LONGTYPE(0xffff00000000))
	{
		size >>= 16;
		exp = -16;
	}
	UINT32 temp = (UINT32)size;
	if (temp == 0)
		return neg ? 0x80000000 : 0x7fffffff;

	const int lz = count_leading_zeros(temp);
	temp <<= lz;
	const UINT32 *table = &voodoo_reciplog[(temp >> (31 - RECIPLOG_LOOKUP_BITS - 1)) & ((2 << RECIPLOG_LOOKUP_BITS) - 2)];
	const UINT32 interp = (temp >> (31 - RECIPLOG_LOOKUP_BITS - 8)) & 0xff;
	UINT64 recip = (table[0] * (0x100 - interp) + table[2] * interp) >> 8;
	exp += lz + (RECIP_OUTPUT_PREC - RECIPLOG_LOOKUP_PREC) - (31 - RECIPLOG_INPUT_PREC);
	if (exp < 0) recip >>= -exp;
	else recip <<= exp;
	return neg ? -(INT64)recip : (INT64)recip;
}

/* S, T and (unless there is only one) LOD of n pixels */
RASTER_FN static void raster_coordinates(const raster_sampler *u, INT32 n, bool one_lod)
{
	const UINT32 mode = u->mode;
	const tmu_state *tmu = u->tmu;
	const INT64 s0 = u->s, t0 = u->t, w0 = u->w, dsdx = u->dsdx, dtdx = u->dtdx, dwdx = u->dwdx;

	if (!TEXMODE_ENABLE_PERSPECTIVE(mode))
		for (INT32 k = 0; k < n; k++)
		{
			const INT64 i = rspan.at[k];
			rspan.s[k] = (INT32)((s0 + i * dsdx) >> 14);
			rspan.t[k] = (INT32)((t0 + i * dtdx) >> 14);
			rspan.lod[k] = 0;
		}
	else if (one_lod)
		for (INT32 k = 0; k < n; k++)
		{
			const INT64 i = rspan.at[k], oow = raster_reciprocal(w0 + i * dwdx);
			rspan.s[k] = (INT32)((oow * (s0 + i * dsdx)) >> 29);
			rspan.t[k] = (INT32)((oow * (t0 + i * dtdx)) >> 29);
		}
	else
		for (INT32 k = 0; k < n; k++)
		{
			const INT64 i = rspan.at[k], oow = fast_reciplog(w0 + i * dwdx, &rspan.lod[k]);
			rspan.s[k] = (INT32)((oow * (s0 + i * dsdx)) >> 29);
			rspan.t[k] = (INT32)((oow * (t0 + i * dtdx)) >> 29);
		}

	if (TEXMODE_CLAMP_NEG_W(mode))
		for (INT32 k = 0; k < n; k++)
			if (w0 + (INT64)rspan.at[k] * dwdx < 0)
				rspan.s[k] = rspan.t[k] = 0;

	if (one_lod)
		return;
	for (INT32 k = 0; k < n; k++)
	{
		INT32 lod = rspan.lod[k] + u->lodbase;
		if (u->lod_dither) lod += u->lod_dither[(u->x + rspan.at[k]) & 3] << 4;
		if (lod < tmu->lodmin) lod = tmu->lodmin;
		if (lod > tmu->lodmax) lod = tmu->lodmax;
		rspan.lod[k] = lod;
	}
}

/* texels: 8 bits, 16 bits looked up at once, 8 bits and alpha */
enum { TEXELS_8, TEXELS_16, TEXELS_8_ALPHA };

template <int KIND>
RASTER_OP UINT32 raster_texel(const UINT8 *ram, UINT32 mask, const rgb_t *lookup, UINT32 texbase, INT32 index)
{
	if (KIND == TEXELS_8)
		return lookup[ram[(texbase + (UINT32)index) & mask]];
	const UINT32 raw = *(const UINT16 *)&ram[(texbase + 2 * (UINT32)index) & mask];
	if (KIND == TEXELS_16)
		return lookup[raw];
	return (lookup[raw & 0xff] & 0xffffff) | ((raw & 0xff00) << 16);
}

template <int KIND, bool ONE_LOD>
RASTER_FN static void raster_texels(const raster_sampler *u, INT32 n, UINT32 *out)
{
	const tmu_state *tmu = u->tmu;
	const UINT8 *ram = tmu->ram;
	const rgb_t *lookup = tmu->lookup;
	const UINT32 mask = tmu->mask, wmask = tmu->wmask, hmask = tmu->hmask, missing = ~tmu->lodmask;
	const bool clamp_s = TEXMODE_CLAMP_S(u->mode), clamp_t = TEXMODE_CLAMP_T(u->mode);
	const bool point_at_lodmin = !TEXMODE_MAGNIFICATION_FILTER(u->mode), point_else = !TEXMODE_MINIFICATION_FILTER(u->mode);
	const INT32 lodmin = tmu->lodmin, fraction = tmu->bilinear_mask;

	INT32 ilod = 0, smax = 0, tmax = 0;
	UINT32 texbase = 0;
	bool point = false;
	for (INT32 k = 0; k < n; k++)
	{
		if (!ONE_LOD || k == 0)
		{
			const INT32 lod = ONE_LOD ? tmu->lodmax : rspan.lod[k];
			ilod = lod >> 8;
			ilod += (missing >> ilod) & 1;				/* if the unit does not own this LOD, it takes the next one */
			texbase = tmu->lodoffset[ilod];
			smax = (INT32)(wmask >> ilod);
			tmax = (INT32)(hmask >> ilod);
			point = (lod == lodmin) ? point_at_lodmin : point_else;
		}
		INT32 s = rspan.s[k], t = rspan.t[k];
		if (point)
		{
			s >>= ilod + 18;
			t >>= ilod + 18;
			if (clamp_s) CLAMP(s, 0, smax);
			if (clamp_t) CLAMP(t, 0, tmax);
			out[k] = raster_texel<KIND>(ram, mask, lookup, texbase, (t & tmax) * (smax + 1) + (s & smax));
			continue;
		}

		s = (s >> (ilod + 10)) - 0x80;
		t = (t >> (ilod + 10)) - 0x80;
		const int sfrac = s & fraction, tfrac = t & fraction;
		s >>= 8;
		t >>= 8;
		INT32 s1 = s + 1, t1 = t + 1;
		if (clamp_s)
		{
			CLAMP(s, 0, smax);
			CLAMP(s1, 0, smax);
		}
		if (clamp_t)
		{
			CLAMP(t, 0, tmax);
			CLAMP(t1, 0, tmax);
		}
		s &= smax;
		s1 &= smax;
		t = (t & tmax) * (smax + 1);
		t1 = (t1 & tmax) * (smax + 1);

		/* rgba_bilinear_filter: a + (b - a) * f / 256 is (a * (256 - f) + b * f) / 256; left and right first */
		const rvec left = rv_wide16(rv_zip32(rv_low32(raster_texel<KIND>(ram, mask, lookup, texbase, t + s)), rv_low32(raster_texel<KIND>(ram, mask, lookup, texbase, t1 + s))));
		const rvec right = rv_wide16(rv_zip32(rv_low32(raster_texel<KIND>(ram, mask, lookup, texbase, t + s1)), rv_low32(raster_texel<KIND>(ram, mask, lookup, texbase, t1 + s1))));
		const rvec rows = rv_srl16<8>(rv_add16(rv_mul16(left, rv_splat16(256 - sfrac)), rv_mul16(right, rv_splat16(sfrac))));
		const rvec mixed = rv_srl16<8>(rv_add16(rv_mul16(rows, rv_splat16(256 - tfrac)), rv_mul16(rv_high64(rows), rv_splat16(tfrac))));
		out[k] = rv_get32(rv_pack16(mixed, mixed));
	}
}

/* TEXTURE_PIPELINE for n pixels: from the texture and the colors of the unit before (other) to out */
RASTER_FN static void raster_texture(const raster_sampler *u, INT32 n, const UINT32 *other, UINT32 *out)
{
	const raster_texture_plan *plan = u->plan;
	const tmu_state *tmu = u->tmu;
	const UINT32 format = TEXMODE_FORMAT(u->mode);
	const bool one_lod = tmu->lodmin >= tmu->lodmax;	/* the limits leave lodmax */

	raster_coordinates(u, n, one_lod);
	if (format < 8)
		(one_lod ? raster_texels<TEXELS_8, true> : raster_texels<TEXELS_8, false>)(u, n, out);
	else if (format >= 10 && format <= 12)
		(one_lod ? raster_texels<TEXELS_16, true> : raster_texels<TEXELS_16, false>)(u, n, out);
	else
		(one_lod ? raster_texels<TEXELS_8_ALPHA, true> : raster_texels<TEXELS_8_ALPHA, false>)(u, n, out);
	if (plan->plain)
		return;

	if (!plan->lod_values)
	{
		(plan->math.subtracts ? raster_combine_loop<true, false> : raster_combine_loop<false, false>)(&plan->math, n, other, out, raster_nothing, out);
		return;
	}
	for (INT32 k = 0; k < n; k++)
	{
		const INT32 lod = one_lod ? tmu->lodmax : rspan.lod[k];
		INT32 detail = 0;
		if (tmu->detailbias > lod)
		{
			detail = ((tmu->detailbias - lod) << tmu->detailscale) >> 8;
			if (detail > tmu->detailmax) detail = tmu->detailmax;
		}
		rspan.lodvalues[k] = (UINT32)(detail | ((lod & 0xff) << 8));
	}
	(plan->math.subtracts ? raster_combine_loop<true, true> : raster_combine_loop<false, true>)(&plan->math, n, other, out, rspan.lodvalues, out);
}

/* APPLY_CHROMAKEY for a range of colors */
static bool raster_in_key_range(voodoo_state *v, UINT32 value)
{
	stats_block unused;
	rgb_union color;
	unused.chroma_fail = 0;
	color.u = value;
	APPLY_CHROMAKEY(v, &unused, 1 << 1, color);
	return false;
skipdrawdepth:
	return true;
}

/* chroma key, alpha mask and alpha test: leaves the pixels that pass, and says how many */
RASTER_FN static INT32 raster_tests(const raster_plan *p, voodoo_state *v, stats_block *stats, INT32 n, UINT32 *texel)
{
	/* the color and the alpha that are looked at: of the iterated color or the texel, or the same for all */
	const UINT32 *const from[2] = { rspan.iterated, texel };
	const UINT32 *const colors = (p->tested_color < 2) ? from[p->tested_color] : NULL, *const alphas = (p->tested_alpha < 2) ? from[p->tested_alpha] : NULL;
	const rvec color = rv_splat32((p->tested_color == 2) ? (INT32)v->reg[color1].u : 0), alpha = rv_splat32((p->tested_alpha == 2) ? (INT32)v->reg[color1].u : 0);

	const bool single_key = p->chroma_key && !CHROMARANGE_ENABLE(v->reg[chromaRange].u), range_key = p->chroma_key && !single_key;
	const rvec rgb = rv_splat32(0xffffff), key = rv_and(rv_splat32((INT32)v->reg[chromaKey].u), rgb), keyed = rv_splat32(single_key ? -1 : 0);
	const rvec reference = rv_splat32(v->reg[alphaMode].rgb.a), odd = rv_splat32(p->alpha_mask ? 1 : 0);
	const rvec fails_less = rv_splat32((p->alpha_function & 1) ? 0 : -1), fails_equal = rv_splat32((p->alpha_function & 2) ? 0 : -1), fails_greater = rv_splat32((p->alpha_function & 4) ? 0 : -1);
	INT32 left = 0;

	for (INT32 k = 0; k < n; k += 4)
	{
		const UINT32 here = (n - k >= 4) ? 0xf : (1u << (n - k)) - 1;
		const rvec c = colors ? rv_load(&colors[k]) : color, a = rv_srl32<24>(alphas ? rv_load(&alphas[k]) : alpha);
		UINT32 key_fails = rv_bits32(rv_and(rv_eq32(rv_and(c, rgb), key), keyed)) & here;
		if (range_key)
		{
			UINT32 four[4];
			rv_store(four, c);
			for (UINT32 bits = here; bits; bits &= bits - 1)
				if (raster_in_key_range(v, four[__builtin_ctz(bits)])) key_fails |= bits & (0 - bits);
		}
		const rvec alpha_wrong = rv_or(rv_or(rv_and(rv_gt32(reference, a), fails_less), rv_and(rv_eq32(reference, a), fails_equal)), rv_and(rv_gt32(a, reference), fails_greater));
		const rvec mask_wrong = rv_gt32(odd, rv_and(a, rv_splat32(1)));
		const UINT32 alpha_fails = rv_bits32(rv_or(alpha_wrong, mask_wrong)) & here & ~key_fails;

		if (key_fails) stats->chroma_fail += __builtin_popcount(key_fails);
		if (alpha_fails) stats->afunc_fail += __builtin_popcount(alpha_fails);
		UINT32 passed = here & ~(key_fails | alpha_fails);
		if (passed == 0xf)
		{
			if (left != k)
			{
				rv_store64(&rspan.at[left], rv_load64(&rspan.at[k]));
				rv_store(&rspan.iterated[left], rv_load(&rspan.iterated[k]));
				rv_store(&texel[left], rv_load(&texel[k]));
			}
			left += 4;
			continue;
		}
		for (; passed; passed &= passed - 1, left++)
		{
			const INT32 one = k + __builtin_ctz(passed);
			rspan.at[left] = rspan.at[one];
			rspan.iterated[left] = rspan.iterated[one];
			texel[left] = texel[one];
		}
	}
	return left;
}

/* APPLY_FOGGING */
RASTER_FN static void raster_fog(const raster_plan *p, const voodoo_state *v, INT32 n, INT32 x, const UINT8 *dither4, INT32 iterz, INT32 dzdx, INT64 iterw, INT64 dwdx)
{
	const rgb_union color = v->reg[fogColor];
	const rvec start = p->fog_no_color ? rv_splat32(0) : rv_set32(color.rgb.b, color.rgb.g, color.rgb.r, 0);
	const rvec keeps = p->fog_replaces ? rv_splat32(0) : rv_set32(-1, -1, -1, 0), alpha = rv_set32(0, 0, 0, -1);
	const rvec widen = rv_set32((INT32)0x80808000, (INT32)0x80808001, (INT32)0x80808002, (INT32)0x80808003);
	const UINT32 clamped = (UINT32)p->rgbzw_clamp << 28;

	for (INT32 k = 0; k < n; k++)
	{
		const INT32 i = rspan.at[k];
		const rvec wide = rv_pick(rv_low32(rspan.color[k]), widen), kept = rv_and(wide, keeps);
		rvec fog = start;
		if (!p->fog_constant)
		{
			INT32 blend;
			switch (p->fog_source)
			{
				case 0:		/* the fog table */
				{
					const INT32 wfloat = rspan.wfloat[i], delta = v->fbi.fogdelta[wfloat >> 10];
					blend = (delta & v->fbi.fogdelta_mask) * ((wfloat >> 2) & 0xff);
					if (p->fog_zones && (delta & 2)) blend = -blend;
					blend >>= 6;
					if (p->fog_dither && dither4) blend += dither4[(x + i) & 3];
					blend = v->fbi.fogblend[wfloat >> 10] + (blend >> 4);
					break;
				}
				case 1:		/* iterated alpha */
					blend = (INT32)(rspan.iterated[k] >> 24);
					break;
				case 2:		/* iterated Z */
					CLAMPED_Z((UINT32)iterz + (UINT32)i * (UINT32)dzdx, clamped, blend);
					blend >>= 8;
					break;
				default:	/* iterated W */
					CLAMPED_W(iterw + i * dwdx, clamped, blend);
					break;
			}
			fog = rv_sra32<8>(rv_mul32(rv_sub32(fog, kept), rv_splat32(blend + 1)));
		}
		rvec out = rv_add32(rv_add32(fog, kept), rv_and(wide, alpha));
		out = rv_pack32(out, out);
		rspan.fogged[k] = rv_get32(rv_pack16(out, out));
	}
}

/* APPLY_ALPHA_BLEND; before are the colors before the fog */
RASTER_FN static void raster_blend(const raster_plan *p, INT32 n, INT32 x, const UINT16 *dest, const UINT8 *dither, const UINT32 *before, UINT32 *colors)
{
	const rvec factors = rv_load(p->blend_factor), flip = rv_load(p->blend_xor), one = rv_splat16(1);
	const bool subtract = p->dither_subtract && dither;

	for (INT32 k = 0; k < n; k++)
	{
		const INT32 i = rspan.at[k];
		const UINT32 there = dest[i];
		UINT32 b = (there << 3) & 0xf8, g = (there >> 3) & 0xfc, r = (there >> 8) & 0xf8;
		if (subtract)
		{
			const UINT32 dith = 15 - dither[(x + i) & 3];
			b = ((b << 1) + dith) >> 1;
			g = ((g << 2) + dith) >> 2;
			r = ((r << 1) + dith) >> 1;
		}
		const rvec from = rv_zip64(rv_zip32(rv_low32(colors[k]), rv_low32(0xff000000 | (r << 16) | (g << 8) | b)), rv_low32(before[k]));
		const rvec factor = rv_add16(rv_xor(rv_pick(from, factors), flip), one);
		const rvec parts = rv_srl16<8>(rv_mul16(rv_wide16(from), factor)), sum = rv_add16(parts, rv_high64(parts));
		colors[k] = rv_get32(rv_pack16(sum, sum));
	}
}

/* the last part: PIXEL_PIPELINE_FINISH; all: every pixel of the piece is drawn */
RASTER_FN static void raster_output(const raster_plan *p, INT32 n, bool all, INT32 x, UINT16 *dest, UINT16 *depth, const raster_line *line, const UINT32 *colors)
{
	INT32 k = 0;
	if (p->write_rgb && all && p->dither)
	{
		/* What dither_lookup holds: for blue and red (v * 2 - v / 16 + v / 128 + dither) / 16, for green
		   (v * 4 - v / 16 + v / 64 + dither) / 16. */
		const rvec scale = rv_set32(0x40002, 2, 0x40002, 2), place = rv_set32(0x200001, 0x800, 0x200001, 0x800);
		const UINT8 *d = line->dither;
		const int a = d[x & 3] * 0x10001, b = d[(x + 1) & 3] * 0x10001, c = d[(x + 2) & 3] * 0x10001, e = d[(x + 3) & 3] * 0x10001;
		const rvec dither1 = rv_set32(a, a, b, b), dither2 = rv_set32(c, c, e, e);
		for (; k + 4 <= n; k += 4)
		{
			const rvec four = rv_load(&colors[k]);
			const rvec v1 = rv_wide16(four), v2 = rv_wide16(rv_high64(four)), m1 = rv_mul16(v1, scale), m2 = rv_mul16(v2, scale);
			const rvec o1 = rv_srl16<4>(rv_add16(rv_add16(rv_sub16(m1, rv_srl16<4>(v1)), rv_srl16<8>(m1)), dither1));
			const rvec o2 = rv_srl16<4>(rv_add16(rv_add16(rv_sub16(m2, rv_srl16<4>(v2)), rv_srl16<8>(m2)), dither2));
			const rvec bg_r1 = rv_mulpairs(o1, place), bg_r2 = rv_mulpairs(o2, place);
			const rvec out = rv_or(rv_even32(bg_r1, bg_r2), rv_odd32(bg_r1, bg_r2));
			rv_store64(&dest[k], rv_packu32(out, out));
		}
	}
	else if (p->write_rgb && all)
		for (; k + 4 <= n; k += 4)
		{
			const rvec four = rv_load(&colors[k]);
			const rvec out = rv_or(rv_or(rv_and(rv_srl32<8>(four), rv_splat32(0xf800)), rv_and(rv_srl32<5>(four), rv_splat32(0x07e0))), rv_and(rv_srl32<3>(four), rv_splat32(0x001f)));
			rv_store64(&dest[k], rv_packu32(out, out));
		}

	if (p->write_rgb && p->dither)
		for (; k < n; k++)
		{
			const UINT32 i = rspan.at[k], color = colors[k];
			const UINT8 *dith = &line->dither_lookup[((UINT32)x + i) % 4 * 2];
			dest[i] = (UINT16)((dith[(color >> 13) & 0x7f8] << 11) | (dith[((color >> 5) & 0x7f8) + 1] << 5) | dith[(color << 3) & 0x7f8]);
		}
	else if (p->write_rgb)
		for (; k < n; k++)
		{
			const UINT32 color = colors[k];
			dest[rspan.at[k]] = (UINT16)(((color >> 8) & 0xf800) | ((color >> 5) & 0x07e0) | ((color >> 3) & 0x001f));
		}

	if (p->write_depth && all)
		memcpy(depth, rspan.depth, (size_t)n * 2);
	else if (p->write_depth)
		for (k = 0; k < n; k++)
			depth[rspan.at[k]] = rspan.depth[rspan.at[k]];
}

static void raster_sampler_start(raster_sampler *u, const raster_texture_plan *plan, const tmu_state *tmu, INT32 lodbase, const UINT8 *dither4)
{
	u->plan = plan;
	u->tmu = tmu;
	u->mode = tmu->reg[textureMode].u;
	u->lodbase = lodbase + tmu->lodbias;
	u->lod_dither = TEXMODE_ENABLE_LOD_DITHER(u->mode) ? dither4 : NULL;
}

RASTER_ENTRY static void raster_planned(void *destbase, INT32 y, const poly_extent *extent, const void *extradata)
{
	const poly_extra_data *extra = (const poly_extra_data *)extradata;
	voodoo_state *v = extra->state;
	const raster_plan *p = &extra->info->plan;
	const int texcount = (int)extra->texcount;
	stats_block *stats = &v->thread_stats[0];
	raster_line line;

	if (v->send_config || v->fbi.auxoffs == (UINT32)(~0))		/* a program looking at what the card is */
	{
		(texcount == 0 ? raster_generic_0tmu : texcount == 1 ? raster_generic_1tmu : raster_generic_2tmu)(destbase, y, extent, extradata);
		return;
	}
	if (!raster_line_start(&line, v, destbase, y, extent))
		return;

	const INT32 dx = line.startx - (extra->ax >> 4), dy = y - (extra->ay >> 4);

	/* blue, green, red, alpha */
	const rvec dcdx = rv_set32(extra->dbdx, extra->dgdx, extra->drdx, extra->dadx);
	rvec color = rv_add32(rv_set32(extra->startb, extra->startg, extra->startr, extra->starta), rv_add32(
		rv_mul32(rv_splat32(dy), rv_set32(extra->dbdy, extra->dgdy, extra->drdy, extra->dady)), rv_mul32(rv_splat32(dx), dcdx)));
	UINT32 iterz = (UINT32)extra->startz + (UINT32)dy * (UINT32)extra->dzdy + (UINT32)dx * (UINT32)extra->dzdx;
	INT64 iterw = extra->startw + dy * extra->dwdy + dx * extra->dwdx;

	/* a program sets the lowest LOD to 8 to turn a unit off; and often the color of unit 1 is not used by unit 0 */
	const bool textured0 = texcount >= 1 && p->uses_texel && v->tmu[0].lodmin < (8 << 8);
	const bool textured1 = texcount >= 2 && p->uses_texel && v->tmu[1].lodmin < (8 << 8) && (!textured0 || p->texture[0].uses_other);
	raster_sampler tmu0, tmu1;
	if (textured0)
	{
		raster_sampler_start(&tmu0, &p->texture[0], &v->tmu[0], extra->lodbase0, line.dither4);
		tmu0.w = extra->startw0 + dy * extra->dw0dy + dx * extra->dw0dx;
		tmu0.s = extra->starts0 + dy * extra->ds0dy + dx * extra->ds0dx;
		tmu0.t = extra->startt0 + dy * extra->dt0dy + dx * extra->dt0dx;
		tmu0.dwdx = extra->dw0dx;
		tmu0.dsdx = extra->ds0dx;
		tmu0.dtdx = extra->dt0dx;
	}
	if (textured1)
	{
		raster_sampler_start(&tmu1, &p->texture[1], &v->tmu[1], extra->lodbase1, line.dither4);
		tmu1.w = extra->startw1 + dy * extra->dw1dy + dx * extra->dw1dx;
		tmu1.s = extra->starts1 + dy * extra->ds1dy + dx * extra->ds1dx;
		tmu1.t = extra->startt1 + dy * extra->dt1dy + dx * extra->dt1dx;
		tmu1.dwdx = extra->dw1dx;
		tmu1.dsdx = extra->ds1dx;
		tmu1.dtdx = extra->dt1dx;
	}

	const UINT32 constants[2] = { v->reg[color0].u, v->reg[color1].u };
	for (INT32 x = line.startx; x < line.stopx; x += RASTER_PIECE)
	{
		const INT32 count = (line.stopx - x < RASTER_PIECE) ? line.stopx - x : RASTER_PIECE;
		UINT16 *const dest = line.dest + x, *const depth = line.depth + x;

		raster_depth(p, count, (INT32)iterz, extra->dzdx, iterw, extra->dwdx, (INT16)v->reg[zaColor].u);
		INT32 n = raster_depth_test(p, count, depth, (UINT16)v->reg[zaColor].u);
		if (n)
		{
			UINT32 *texel = rspan.texel;
			if (textured1)
			{
				tmu1.x = x;
				raster_texture(&tmu1, n, raster_nothing, rspan.texel1);
				if (!textured0) texel = rspan.texel1;
			}
			if (textured0)
			{
				tmu0.x = x;
				raster_texture(&tmu0, n, textured1 ? rspan.texel1 : raster_nothing, rspan.texel);
			}
			else if (!textured1)
				memset(rspan.texel, 0, (size_t)n * 4);
			if (p->uses_iterated)
				raster_iterate(p->rgbzw_clamp, n, n == count, color, dcdx);
			if (p->tests)
				n = raster_tests(p, v, stats, n, texel);

			(p->math.subtracts ? raster_combine_loop<true, false> : raster_combine_loop<false, false>)(&p->math, n, rspan.iterated, texel, constants, rspan.color);
			UINT32 *colors = rspan.color;
			if (p->fog)
			{
				raster_fog(p, v, n, x, line.dither4, (INT32)iterz, extra->dzdx, iterw, extra->dwdx);
				colors = rspan.fogged;
			}
			if (p->blend)
				raster_blend(p, n, x, dest, line.dither, rspan.color, colors);
			raster_output(p, n, n == count, x, dest, depth, &line, colors);
			stats->pixels_out += n;
		}

		color = rv_add32(color, rv_mul32(dcdx, rv_splat32(RASTER_PIECE)));
		iterz += (UINT32)extra->dzdx * RASTER_PIECE;
		iterw += extra->dwdx * RASTER_PIECE;
		if (textured0)
		{
			tmu0.w += tmu0.dwdx * RASTER_PIECE;
			tmu0.s += tmu0.dsdx * RASTER_PIECE;
			tmu0.t += tmu0.dtdx * RASTER_PIECE;
		}
		if (textured1)
		{
			tmu1.w += tmu1.dwdx * RASTER_PIECE;
			tmu1.s += tmu1.dsdx * RASTER_PIECE;
			tmu1.t += tmu1.dtdx * RASTER_PIECE;
		}
	}
}

#endif /* VOODOO_RASTER_SIMD */
