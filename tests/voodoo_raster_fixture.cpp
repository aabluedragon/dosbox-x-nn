/* Draws random triangles with random settings of the software Voodoo card twice, with raster_generic() and with the
   drawing of voodoo_raster.h, and compares the frame buffer, the depth buffer and the counters. The same for direct
   writes to the frame buffer: lfb_w_any() and the short path lfb_w_plain().
   Arguments: number of settings, first seed. */
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <vector>
#include "../src/hardware/voodoo_emu.cpp"

void E_Exit(const char *format, ...) { va_list list; va_start(list, format); vfprintf(stderr, format, list); va_end(list); exit(2); }
void GFX_ShowMsg(const char *, ...) {}
void DEBUG_ShowMsg(const char *, ...) {}
void LOG::operator()(const char *, ...) {}
void Voodoo_UpdateScreenStart() {}
void Voodoo_Output_Enable(bool) {}
bool Voodoo_GetRetrace() { return false; }
double Voodoo_GetVRetracePosition() { return 0; }
double Voodoo_GetHRetracePosition() { return 0; }
void CPU_Core_Dyn_X86_SaveDHFPUState(void) {}
void CPU_Core_Dyn_X86_RestoreDHFPUState(void) {}
bool voodoo_ogl_init(voodoo_state *) { return false; }
void voodoo_ogl_leave(bool) {}
void voodoo_ogl_shutdown(voodoo_state *) {}
void voodoo_ogl_set_window(voodoo_state *) {}
void voodoo_ogl_swap_buffer(void) {}
void voodoo_ogl_vblank_flush(void) {}
void voodoo_ogl_update_dimensions(void) {}
void voodoo_ogl_clear(void) {}
void voodoo_ogl_fastfill(void) {}
void voodoo_ogl_clip_window(voodoo_state *) {}
void voodoo_ogl_texture_clear(UINT32, int) {}
void voodoo_ogl_invalidate_paltex(void) {}
void voodoo_ogl_draw_pixel(int, int, bool, bool, int, int, int, int) {}
void voodoo_ogl_draw_z(int, int, int) {}
void voodoo_ogl_draw_pixel_pipeline(int, int, int, int, int) {}
UINT32 voodoo_ogl_read_pixel(int, int) { return 0; }
void voodoo_ogl_draw_triangle(poly_extra_data *) {}

static uint64_t state;
static UINT32 rnd() { state ^= state << 13; state ^= state >> 7; state ^= state << 17; return (UINT32)(state >> 16); }
static UINT32 below(UINT32 n) { return rnd() % n; }
static bool chance(int percent) { return (int)below(100) < percent; }
static void maybe(UINT32 &value, int bit, int percent) { value = (value & ~(1u << bit)) | ((chance(percent) ? 1u : 0u) << bit); }

enum { ROWS = 96 };
struct picture {
	std::vector<UINT8> rgb, aux;
	stats_block stats;
	void take() {
		const size_t size = ROWS * v->fbi.rowpixels * 2;
		const UINT8 *from = v->fbi.ram + v->fbi.rgboffs[v->fbi.backbuf], *depth = v->fbi.ram + v->fbi.auxoffs;
		rgb.assign(from, from + size);
		aux.assign(depth, depth + size);
		stats = v->thread_stats[0];
	}
	void put() const {
		memcpy(v->fbi.ram + v->fbi.rgboffs[v->fbi.backbuf], rgb.data(), rgb.size());
		memcpy(v->fbi.ram + v->fbi.auxoffs, aux.data(), aux.size());
		v->thread_stats[0] = stats;
	}
};

static UINT32 texture_mode()
{
	UINT32 mode = rnd() & 0x7fffffff;
	maybe(mode, 0, 80);							/* perspective */
	maybe(mode, 4, 15);							/* LOD dither */
	if (chance(50)) mode = (mode & ~(0x3ffffu << 12)) | 0x08241000;		/* the texel as it is */
	while (!v->tmu[0].texel[TEXMODE_FORMAT(mode)]) mode = (mode & ~0xf00u) | (below(16) << 8);	/* formats 7 and 15 do not exist */
	return mode;
}

static void random_registers(bool textured)
{
	UINT32 fbz = rnd() & 0x1fffff, cp = rnd() & 0x03ffffff, am = rnd(), fog = rnd() & 0x7f;
	fbz = (fbz & ~(3u << 14)) | (1 << 14);		/* back buffer */
	maybe(fbz, 1, 25); maybe(fbz, 2, 3); maybe(fbz, 9, 90); maybe(fbz, 13, 10);
	maybe(fbz, 16, 20); maybe(fbz, 18, 3); maybe(fbz, 20, 10); maybe(fbz, 21, 10);
	if (chance(40)) fbz |= 7 << 5;				/* depth test: always */
	maybe(cp, 6, 5); maybe(cp, 7, 5); maybe(cp, 28, 30);
	if (textured) cp |= 1 << 27;
	maybe(am, 0, 30); maybe(am, 4, 50);
	maybe(fog, 0, 40); maybe(fog, 7, 20);
	v->reg[fbzMode].u = fbz;
	v->reg[fbzColorPath].u = cp;
	v->reg[alphaMode].u = am;
	v->reg[fogMode].u = fog;
	v->reg[fogColor].u = rnd();
	v->reg[color0].u = rnd();
	v->reg[color1].u = rnd();
	v->reg[zaColor].u = chance(50) ? rnd() : rnd() & 0xff0000ff;
	v->reg[chromaKey].u = chance(50) ? 0 : rnd();
	v->reg[chromaRange].u = chance(70) ? 0 : (rnd() | (1u << 28));
	v->reg[stipple].u = rnd();
	const UINT32 left = below(200), top = below(ROWS / 2);
	v->reg[clipLeftRight].u = (left << 16) | (left + below(640 - left));
	v->reg[clipLowYHighY].u = (top << 16) | (top + below(ROWS - top));
	v->fbi.yorigin = ROWS - 1;
	for (int i = 0; i < 64; i++) { v->fbi.fogblend[i] = (UINT8)rnd(); v->fbi.fogdelta[i] = (UINT8)rnd(); }

	for (int unit = 0; unit < 2; unit++)
	{
		tmu_state *t = &v->tmu[unit];
		UINT32 low = below(9), high = below(9);
		if (low > high && chance(90)) std::swap(low, high);
		if (chance(30)) high = low;
		t->reg[textureMode].u = texture_mode();
		t->reg[tLOD].u = (low << 2) | (high << 8) | (chance(50) ? 0 : below(64) << 12) | (chance(80) ? 0 : 1 << 19) | (below(2) << 18) | (below(2) << 20) | (below(4) << 21);
		if (chance(8)) t->reg[tLOD].u |= 8 << 2;		/* turned off */
		t->reg[tDetail].u = rnd() & 0x1ffff;
		t->reg[texBaseAddr].u = below(0x10000);
		t->regdirty = true;
	}
}

static INT64 random_size(int bits) { const INT64 value = (INT64)(((uint64_t)rnd() << 32 | rnd()) >> (64 - 1 - below(bits))); return chance(50) ? value : -value; }

static void random_triangle()
{
	fbi_state *f = &v->fbi;
	f->ax = (INT16)(below(640 * 16)); f->ay = (INT16)below(ROWS * 16);
	f->bx = chance(50) ? (INT16)(below(640 * 16)) : (INT16)(f->ax + below(200)); f->by = (INT16)below(ROWS * 16);
	f->cx = chance(50) ? (INT16)(below(640 * 16)) : (INT16)(f->ax + below(200)); f->cy = (INT16)below(ROWS * 16);
	/* colors: mostly within 0-255, with steps that cross its ends */
	const int steps = chance(50) ? 1 : chance(70) ? 13 : 24;
	INT32 *const colors[4][3] = { { &f->startr, &f->drdx, &f->drdy }, { &f->startg, &f->dgdx, &f->dgdy }, { &f->startb, &f->dbdx, &f->dbdy }, { &f->starta, &f->dadx, &f->dady } };
	for (auto &c : colors)
	{
		*c[0] = (INT32)(rnd() & 0xfffff);
		*c[1] = (INT32)random_size(steps);
		*c[2] = (INT32)random_size(steps);
	}
	f->startz = (INT32)(rnd() >> below(8)); f->dzdx = (INT32)random_size(26); f->dzdy = (INT32)random_size(26);
	f->startw = random_size(46); f->dwdx = random_size(38); f->dwdy = random_size(38);
	for (int unit = 0; unit < 2; unit++)
	{
		tmu_state *t = &v->tmu[unit];
		const int size = 20 + (int)below(20);
		t->startw = random_size(34); t->dwdx = random_size(26); t->dwdy = random_size(26);
		if (chance(80)) { t->startw = 1 << 24 | rnd() >> 4; t->dwdx = random_size(16); t->dwdy = random_size(16); }
		t->starts = random_size(size); t->dsdx = random_size(size - 8); t->dsdy = random_size(size - 8);
		t->startt = random_size(size); t->dtdx = random_size(size - 8); t->dtdy = random_size(size - 8);
	}
}

/* writes with random settings; says how many the short path took, and counts the wrong ones */
static long random_writes(long &wrong)
{
	long plain = 0;
	UINT32 mode = rnd() & 0xffff, fbz = v->reg[fbzMode].u;
	if (chance(85)) mode &= ~0x1a2fu;				/* what the short path takes */
	mode &= ~0x20u;									/* buffers 2 and 3 do not exist */
	while ((mode & 15) == 3 || ((mode & 15) > 5 && (mode & 15) < 12)) mode = (mode & ~15u) | below(16);
	maybe(fbz, 0, 50); maybe(fbz, 1, 50);
	if (chance(85)) { fbz &= ~((1u << 2) | (1 << 4) | (1 << 10) | (1 << 13)); v->reg[alphaMode].u &= ~0x11u; v->reg[fogMode].u &= ~1u; }
	if (chance(85)) v->reg[fbzColorPath].u &= ~0x1ff80u;
	v->reg[fbzColorPath].u &= ~((7u << 10) | (7u << 19) | (1 << 7));	/* these only fill the log */
	v->reg[lfbMode].u = mode;
	v->reg[fbzMode].u = fbz;
	const UINT32 key = rnd() & 0xffff, wide = ((key >> 8) & 0xf8) << 16 | ((key >> 13) & 7) << 16 | ((key >> 3) & 0xfc) << 8 | ((key >> 9) & 3) << 8 | ((key << 3) & 0xf8) | ((key >> 2) & 7);
	if (chance(80)) v->reg[chromaKey].u = (rnd() & 0xff000000) | wide;

	for (int i = 0; i < 200; i++)
	{
		const UINT32 offset = below(ROWS) << 9 | below(320), masks[4] = { 0xffffffff, 0xffff, 0xffff0000, 0xff00 }, mask = masks[chance(70) ? 0 : below(4)];
		UINT32 data = rnd();
		if (chance(30)) data = (data & 0xffff0000) | key;
		if (chance(30)) data = (data & 0xffff) | (key << 16);
		/* (the short path takes two pixels of 16 bits) the two places in the front and in the back buffer, and the depth buffer */
		UINT16 *places[3][2];
		UINT16 before[3][2], result[3][2];
		const UINT32 bases[3] = { v->fbi.rgboffs[v->fbi.frontbuf], v->fbi.rgboffs[v->fbi.backbuf], v->fbi.auxoffs };
		const UINT32 y = (offset >> 9) & 0x3ff, x = (offset << 1) & 0x3ff;
		const bool up = (mode & 0x100) ? FBZMODE_Y_ORIGIN(fbz) : LFBMODE_Y_ORIGIN(mode);
		const UINT32 row = up ? (v->fbi.yorigin - y) & 0x3ff : y;
		const stats_block stats = v->fbi.lfb_stats;
		const UINT32 out = v->reg[fbiPixelsOut].u;
		for (int b = 0; b < 3; b++) for (int k = 0; k < 2; k++)
		{
			places[b][k] = (UINT16 *)(v->fbi.ram + bases[b]) + row * v->fbi.rowpixels + x + k;
			before[b][k] = *places[b][k];
		}
		if (!lfb_w_plain(offset, data, mask)) continue;
		plain++;
		const stats_block after = v->fbi.lfb_stats;
		const UINT32 out_after = v->reg[fbiPixelsOut].u;
		for (int b = 0; b < 3; b++) for (int k = 0; k < 2; k++) { result[b][k] = *places[b][k]; *places[b][k] = before[b][k]; }
		v->fbi.lfb_stats = stats;
		v->reg[fbiPixelsOut].u = out;
		lfb_w_any(offset, data, mask);
		bool same = !memcmp(&after, &v->fbi.lfb_stats, 7 * sizeof(INT32)) && out_after == v->reg[fbiPixelsOut].u;
		for (int b = 0; b < 3; b++) for (int k = 0; k < 2; k++) if (result[b][k] != *places[b][k]) same = false;
		if (same) continue;
		if (++wrong <= 10) printf("write %08x to %u,%u mask %08x: lfb mode %x frame buffer %08x color path %08x alpha %08x fog %08x key %08x\n", data, x, row, mask, mode, fbz,
			v->reg[fbzColorPath].u, v->reg[alphaMode].u, v->reg[fogMode].u, v->reg[chromaKey].u);
	}
	return plain;
}

int main(int argc, char **argv)
{
	const long count = argc > 1 ? atol(argv[1]) : 2000, first = argc > 2 ? atol(argv[2]) : 1;
	v = new voodoo_state;
	memset((void *)v, 0, sizeof(*v));
	voodoo_init(VOODOO_1_DTMU);
	v->reg[fbiInit1].u |= 10 << 4;				/* rows of 640 pixels */
	v->reg[fbiInit2].u |= 150 << 11;			/* 640x480 for each buffer, in pages */
	recompute_video_memory(v);
	v->fbi.width = v->fbi.rowpixels = 640;
	v->fbi.height = 480;
	v->fbi.frontbuf = 0;
	v->fbi.backbuf = 1;
	if (v->fbi.rgboffs[1] != 614400 || v->fbi.auxoffs != 2 * 614400) { puts("the buffers are not where they should be"); return 2; }

	state = 88172645463325252ull;
	for (int unit = 0; unit < 2; unit++)
	{
		for (UINT32 i = 0; i <= v->tmu[unit].mask; i++) v->tmu[unit].ram[i] = (UINT8)rnd();
		for (int i = 0; i < 256; i++) { v->tmu[unit].palette[i] = rnd(); v->tmu[unit].palettea[i] = rnd(); }
		for (auto &table : v->tmu[unit].ncc) { for (auto &color : table.texel) color = rnd(); table.dirty = false; }
	}

	long planned = 0, drawn = 0, wrong = 0, plain = 0, wrong_writes = 0;
	for (long seed = first; seed < first + count; seed++)
	{
		state = 88172645463325252ull + (uint64_t)seed * 0x9e3779b97f4a7c15ull;
		for (int i = 0; i < 8; i++) rnd();
		const int texcount = (int)below(3);
		random_registers(texcount > 0);
		UINT16 *const screen = (UINT16 *)(v->fbi.ram + v->fbi.rgboffs[v->fbi.backbuf]), *const depth = (UINT16 *)(v->fbi.ram + v->fbi.auxoffs);
		const UINT32 pixels = ROWS * v->fbi.rowpixels;
		for (UINT32 i = 0; i < pixels; i++) { screen[i] = (UINT16)rnd(); depth[i] = (UINT16)(rnd() >> (i & 7)); }

		/* the settings may be known from an earlier seed: 1024 different ones is the limit of the card's list */
		if (v->next_rasterizer >= MAX_RASTERIZERS - 1)
		{
			v->next_rasterizer = 0;
			memset(v->raster_hash, 0, sizeof(v->raster_hash));
		}
		raster_info *info = find_rasterizer(v, texcount);
		if (!info->is_generic) planned++;
		const poly_draw_scanline_func fast = info->callback, slow = (texcount == 0) ? raster_generic_0tmu : (texcount == 1) ? raster_generic_1tmu : raster_generic_2tmu;
		for (int triangle = 0; triangle < 4 && !info->is_generic; triangle++)
		{
			picture before, a, b;
			random_triangle();
			before.take();
			info->callback = slow;
			triangle_create_work_item(v, screen, texcount);
			a.take();
			before.put();
			info->callback = fast;
			triangle_create_work_item(v, screen, texcount);
			b.take();
			drawn += a.stats.pixels_out - before.stats.pixels_out;
			if (a.rgb == b.rgb && a.aux == b.aux && !memcmp(&a.stats, &b.stats, 7 * sizeof(INT32))) continue;
			wrong++;
			if (wrong > 10) break;
			const UINT16 *x = (const UINT16 *)a.rgb.data(), *y = (const UINT16 *)b.rgb.data(), *z = (const UINT16 *)a.aux.data(), *w = (const UINT16 *)b.aux.data();
			UINT32 at = 0;
			while (at < pixels && x[at] == y[at] && z[at] == w[at]) at++;
			printf("seed %ld triangle %d, %d units: color path %08x alpha %08x fog %08x frame buffer %08x textures %08x %08x: ", seed, triangle, texcount,
				info->eff_color_path, info->eff_alpha_mode, info->eff_fog_mode, info->eff_fbz_mode, info->eff_tex_mode_0, info->eff_tex_mode_1);
			if (at < pixels) printf("at %u,%u color %04x is %04x, depth %04x is %04x", at % 640, at / 640, x[at], y[at], z[at], w[at]);
			printf(" (pixels %d is %d, chroma %d is %d, alpha %d is %d)\n", a.stats.pixels_out, b.stats.pixels_out, a.stats.chroma_fail, b.stats.chroma_fail, a.stats.afunc_fail, b.stats.afunc_fail);
		}
		plain += random_writes(wrong_writes);
	}
	printf("%ld of %ld settings drawn with SIMD, %ld pixels, %ld triangles wrong; %ld of %ld writes on the short path, %ld wrong\n",
		planned, count, drawn, wrong, plain, count * 200, wrong_writes);
	return wrong || wrong_writes || !plain ? 1 : 0;
}
