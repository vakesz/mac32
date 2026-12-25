// patches/goldsrc_x87_exact.c may not change one bit. This runs whole series of
// movement commands through the shipped client.dylib, cs.dylib and hw.dylib, in
// small random maps, then every patched function by itself, also on the worst
// input there is. It installs the patches as the game gets them and runs it all
// again: everything written, returned or passed on must be the same.
//
//   mac32-test-goldsrc-x87-exact <Half-Life folder> [size, default 100] [--damage n]
//
// --damage n makes a copy with one wrong operation (n < 0: takes away the checks'
// margin) and reports whether the test notices; without it the test runs itself
// that way a few times.
#define main render_main
#define low_pages render_low_pages
#define hfn_stub render_hfn_stub
#include "test-x87-render.c"
#undef main
#undef low_pages
#undef hfn_stub
#include <ctype.h>
#include <fcntl.h>
#include <mach-o/dyld.h>
#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>

g32 low_pages(uint32_t size, int prot);
g32 hfn_stub(struct hfn *h);

// ---- the patches, in the order src/patches.c applies them ----
#define install exact_install
#define branch exact_branch
#define axes exact_axes_native
#define per_degree exact_per_degree
#include "../patches/goldsrc_exact.c"
#undef install
#undef branch
#undef axes
#undef per_degree
#define install weapons_install
#define get weapons_get
#define put weapons_put
#define DATA WEAPONS_DATA
#include "../patches/goldsrc_weapons.c"
#undef install
#undef get
#undef put
#undef DATA
#define install math_install
#define branch math_branch
#define axes math_axes
#define per_degree math_per_degree
#define at math_at
#include "../patches/goldsrc_move_math.c"
#undef install
#undef branch
#undef axes
#undef per_degree
#undef at
#include "../patches/goldsrc_copies.c"
#pragma push_macro("F")
#undef F
#define function exact_function
#define engine exact_engine
#define client exact_client
#define server exact_server
#define translate exact_translate
#define apply_engine exact_apply_engine
#define apply_client exact_apply_client
#include "../patches/goldsrc_x87_exact.c"
#pragma pop_macro("F")
#undef function
#undef engine
#undef client
#undef server
#undef translate
#undef apply_engine
#undef apply_client
#include "../src/fastlibc.h"

static struct image cs = { .base = 0x78000000 };
static struct image *const libraries[] = { &hw, &cl, &cs };
enum { LIBRARIES = 3 };

// ---- memory for the copies and the patches ----
enum { RING = 0x10000000, RING_SIZE = 0x10000000 };
static g32 ring = RING;
g32 low_pages(uint32_t size, int prot)
{
	(void)prot;
	g32 at = ring;
	ring += (size + 4095) & ~4095u;
	assert(ring <= RING + RING_SIZE);
	return at;
}
g32 fastlibc_code_for(const char *name, g32 (*stub)(struct hfn *))
{
	(void)stub;
	static g32 base;
	if (!base) {
		base = low_pages(sizeof fastlibc_code, 0);
		memcpy(G2H(base), fastlibc_code, sizeof fastlibc_code);
		for (unsigned k = 0; k < sizeof fastlibc_fixups / sizeof *fastlibc_fixups; k++) *U(base + fastlibc_fixups[k]) += base;
	}
	for (unsigned i = 0; i < sizeof fastlibc_syms / sizeof *fastlibc_syms; i++)
		if (!strcmp(name, fastlibc_syms[i].name)) return base + fastlibc_syms[i].offset;
	return 0;
}

// ---- host code the guest calls ----
extern const uint8_t t_hostcall32[], t_dispatch[];
enum { STUBS = IMPORTS + 0xa000 };
static struct hfn *native[256];
static unsigned nnative;
static void dispatch(uint32_t i, uint32_t *a, struct hres *r) { ((rawfn)native[i]->fn)(a, r); }
g32 hfn_stub(struct hfn *h)
{
	if (h->addr) return h->addr;
	assert(nnative < 256);
	uint8_t *p = B(STUBS + 10 * nnative);
	uint32_t rel = TRAMPOLINE + (g32)(t_hostcall32 - t_start) - (H2G(p) + 10);
	p[0] = 0x68, memcpy(p + 1, &nnative, 4), p[5] = 0xe9, memcpy(p + 6, &rel, 4);
	native[nnative++] = h;
	return h->addr = H2G(p);
}
static g32 host(const char *name, rawfn fn)
{
	struct hfn *h = calloc(1, sizeof *h);
	*h = (struct hfn)R(name, fn);
	return hfn_stub(h);
}

// ---- a fixed place for everything the tests write ----
enum {
	WORLDS = 0x30000000, WORLD_SIZE = 0x40000, WORLDS_COUNT = 12,
	SPACE = 0x34000000, SPACE_SIZE = 0x400000,		// hashed after every call of a function
	LOG = SPACE, LOG_SIZE = 0x400,				// what was passed to the engine: count, then words
	RESULT = SPACE + LOG_SIZE,				// st0 to 80 bits, then ebx esi edi ebp
	THUNKS = 0x35000000, THUNK_CODE = THUNKS + 0x8000,	// apart: Rosetta translates anew after a write to a page with code
	MOVE = SPACE + 0x1000, MOVE_SIZE = 0x4f5cc,		// the playermove_t
	SPARE = SPACE + 0x60000,				// everything else
};
static uint64_t chance;		// the engine's random numbers
static void note(uint32_t v) { uint32_t n = U(LOG)[0]++; if (n < LOG_SIZE / 4 - 1) U(LOG)[1 + n] = v; else U(LOG)[LOG_SIZE / 4 - 1] = U(LOG)[LOG_SIZE / 4 - 1] * 31 + v; }
static uint32_t chance_next(void) { chance = chance * 0x5851f42d4c957f2du + 0x14057b7ef767814fu; return (uint32_t)(chance >> 33); }
static void h_nothing(uint32_t *a, struct hres *r) { (void)a, r->rax = 0; }
static void h_random_long(uint32_t *a, struct hres *r) { r->rax = a[0] + chance_next() % (a[1] - a[0] + 1); }
static void h_random_float(uint32_t *a, struct hres *r)
{
	float lo, hi;
	memcpy(&lo, a, 4), memcpy(&hi, a + 1, 4);
	r->st0 = lo + (hi - lo) * (chance_next() * 0x1p-31), r->flags = F_ST0;
}
static void h_time(uint32_t *a, struct hres *r) { (void)a, r->st0 = 1000 + (double)(chance_next() % 4096) / 64, r->flags = F_ST0; }
static void h_sound(uint32_t *a, struct hres *r) { r->rax = 0, note(1), note(a[0]), note(a[2]), note(a[3]), note(a[4]), note(a[5]); }
static void h_texture(uint32_t *a, struct hres *r)
{
	static const char *const names[] = { "crete1", "+0metal", "-1wood~", "{ladder", "!water", "" };
	uint32_t i = chance_next() % 6;
	strcpy(G2H(THUNKS + 0x800 + 32 * i), names[i]);
	note(2), note(a[0]);
	for (int v = 1; v < 3; v++) for (int k = 0; k < 3; k++) note(U(a[v])[k]);
	r->rax = THUNKS + 0x800 + 32 * i;
}
static void h_empty(uint32_t *a, struct hres *r) { (void)a, r->rax = THUNKS + 0x7f0; }
static void h_bzero(uint32_t *a, struct hres *r) { memset(G2H(a[0]), 0, a[1]), r->rax = 0; }
static void h_strcpy(uint32_t *a, struct hres *r) { strcpy(G2H(a[0]), G2H(a[1])), r->rax = a[0]; }
static void h_strcmp(uint32_t *a, struct hres *r) { r->rax = (uint32_t)strcmp(G2H(a[0]), G2H(a[1])); }
static void h_strncasecmp(uint32_t *a, struct hres *r) { r->rax = (uint32_t)strncasecmp(G2H(a[0]), G2H(a[1]), a[2]); }
static void h_event(uint32_t *a, struct hres *r) { r->rax = 0, note(3); for (int i = 0; i < 4; i++) note(a[i]); }

// Sends an import of a library to our code
static void provide(struct image *img, const char *name, g32 to)
{
	struct mach_header *h = (void *)img->file;
	const uint8_t *lc = (void *)(h + 1);
	const struct dysymtab_command *dy = NULL;
	for (int pass = 0; pass < 2; pass++) {
		lc = (void *)(h + 1);
		for (uint32_t i = 0; i < h->ncmds; i++, lc += ((const struct load_command *)lc)->cmdsize) {
			if (((const struct load_command *)lc)->cmd == LC_DYSYMTAB) dy = (const void *)lc;
			if (!pass || ((const struct load_command *)lc)->cmd != LC_SEGMENT) continue;
			const uint32_t *indirect = (const void *)(img->file + dy->indirectsymoff);
			const struct segment_command *seg = (const void *)lc;
			const struct section *x = (const void *)(seg + 1);
			for (uint32_t s = 0; s < seg->nsects; s++, x++) {
				uint32_t type = x->flags & SECTION_TYPE, size = type == S_SYMBOL_STUBS ? x->reserved2 : 4;
				if (type != S_SYMBOL_STUBS && type != S_NON_LAZY_SYMBOL_POINTERS) continue;
				for (uint32_t k = 0; k < x->size / size; k++) {
					uint32_t n = indirect[x->reserved1 + k];
					if (n & (INDIRECT_SYMBOL_LOCAL | INDIRECT_SYMBOL_ABS) || strcmp(img->names + img->syms[n].n_un.n_strx, name)) continue;
					g32 at = img->base + x->addr + k * size;
					if (type == S_SYMBOL_STUBS) *B(at) = 0xe9, *U(at + 1) = to - at - 5;
					else *U(at) = to;
				}
			}
		}
	}
}

// ---- running a function ----
// Keeps all 80 bits of a float returned, and shows that the caller's registers survive.
static g32 thunks[2];			// for functions that return nothing or an int, and for floats
static void make_thunks(void)
{
	uint8_t *p = B(THUNK_CODE + 0x100);
	for (int k = 0; k < 2; k++) {
		thunks[k] = H2G(p);
#define PUT4(v) (memcpy(p, &(uint32_t){ v }, 4), p += 4)
#define CODE(...) (memcpy(p, (uint8_t[]){ __VA_ARGS__ }, sizeof (uint8_t[]){ __VA_ARGS__ }), p += sizeof (uint8_t[]){ __VA_ARGS__ })
		CODE(0x8f, 0x05), PUT4(THUNKS + 0x80);				// popl return address
		for (int r = 3; r < 8; r++) if (r != 4) CODE((uint8_t)(0xb8 | r)), PUT4(0x11111111u * (uint32_t)r);	// movl $, %ebx %ebp %esi %edi
		CODE(0x8b, 0x0d), PUT4(THUNKS + 0x88);				// movl argument, %ecx
		CODE(0xff, 0x15), PUT4(THUNKS + 0x84);				// call *target
		if (k) CODE(0xdb, 0x3d), PUT4(RESULT);				// fstpt
		for (uint32_t r = 3, i = 0; r < 8; r++) if (r != 4) CODE(0x89, (uint8_t)(0x05 | r << 3)), PUT4(RESULT + 16 + 4 * i++);
		CODE(0xff, 0x35), PUT4(THUNKS + 0x80), CODE(0xc3);
	}
}
static uint32_t call(g32 fn, int floats, int n, const uint32_t *a)
{
	*U(THUNKS + 0x84) = fn;
	return (uint32_t)run(thunks[floats], n, a, NULL);
}

static uint64_t hash(uint64_t h, const void *p, size_t n)
{
	const uint64_t *w = p;
	for (size_t i = 0; i < n / 8; i++) h = (h ^ w[i]) * 0x9e3779b97f4a7c15u, h ^= h >> 32;
	if (n & 7) { uint64_t v = 0; memcpy(&v, (const uint8_t *)p + (n & ~(size_t)7), n & 7), h = (h ^ v) * 0x9e3779b97f4a7c15u, h ^= h >> 32; }
	return h;
}

// ---- small maps ----
enum { MODEL_AT = 0x100, PLANES_AT = 0x1000, NODES_AT = 0x11000 };		// in a world
static const float hull_sizes[4][6] = { { 0, 0, 0, 0, 0, 0 }, { -16, -16, -36, 16, 16, 36 }, { -32, -32, -32, 32, 32, 32 }, { -16, -16, -18, 16, 16, 18 } };
static g32 planes_at, nodes_at;
static uint32_t nplanes, nnodes;
static int node(const float *p, float dist, int front, int back)	// a clipnode; axial planes point up the axis, as in a map
{
	float n[3] = { p[0], p[1], p[2] };
	int axis = -1;
	for (int k = 0; k < 3; k++) if (fabsf(n[k]) == 1) axis = k;
	if (axis >= 0 && n[axis] < 0) { int t = front; front = back, back = t, n[axis] = 1, dist = -dist; }
	g32 at = planes_at + 0x14 * nplanes;
	for (int k = 0; k < 3; k++) F(at)[k] = axis >= 0 ? k == axis : n[k];
	F(at)[3] = dist, U(at)[4] = axis >= 0 ? (uint32_t)axis : 3;
	U(nodes_at + 8 * --nnodes)[0] = nplanes++;
	H(nodes_at + 8 * nnodes + 4)[0] = (int16_t)front, H(nodes_at + 8 * nnodes + 4)[1] = (int16_t)back;
	return (int)nnodes;
}
static float reach(const float *n, const float *size) { float d = 0; for (int k = 0; k < 3; k++) d += fabsf(n[k]) * size[3 + k]; return d; }
struct brush { int n; float plane[8][4]; };
static struct brush box_brush(float x, float y, float z, float dx, float dy, float dz)
{
	return (struct brush){ 6, { { 1, 0, 0, x + dx }, { -1, 0, 0, -x }, { 0, 1, 0, y + dy }, { 0, -1, 0, -y }, { 0, 0, 1, z + dz }, { 0, 0, -1, -z } } };
}
// Outside the first brush, if room: solid. Inside another one: solid, or what is given
static void build_hull(g32 hull, const struct brush *b, int count, int room, int inside, const float *size, const float *water)
{
	U(hull)[0] = nodes_at, U(hull)[1] = planes_at;
	enum { ROOM = 200 };
	int next = -1;							// built from the end: the engine wants the first node to have the lowest number
	uint32_t last = nnodes += ROOM;
	if (water) next = node((float[]){ 0, 0, 1 }, water[1], -1, node((float[]){ 1, 0, 0 }, water[0], -1, -3));
	for (int i = count; i-- > room;) {
		int back = inside;
		for (int k = b[i].n; k--;) back = node(b[i].plane[k], b[i].plane[k][3] + reach(b[i].plane[k], size), next, back);
		next = back;
	}
	if (room) for (int k = b[0].n; k--;) next = node((float[]){ -b[0].plane[k][0], -b[0].plane[k][1], -b[0].plane[k][2] }, -b[0].plane[k][3] + reach(b[0].plane[k], size), next, -2);
	U(hull)[2] = (uint32_t)next, U(hull)[3] = last - 1;
	assert(last - nnodes <= ROOM && next == (int)nnodes);
	nnodes = last;
	memcpy(G2H(hull + 16), size, 24);
}
static void build_model(g32 model, const struct brush *b, int count, int room, int inside, const float *water)
{
	static const uint32_t hull_at[4] = { 0xd0, 0xf8, 0x120, 0x148 };
	memset(G2H(model), 0, 0x200);
	for (int h = 0; h < 4; h++) build_hull(model + hull_at[h], b, count, room, inside, hull_sizes[h], h ? NULL : water);
}
static float grid(float lo, float hi, float step) { return roundf(uniform(lo, hi) / step) * step; }
static struct brush ramp(void)
{
	float x = grid(-400, 400, 16), y = grid(-400, 400, 16), w = grid(64, 256, 16), slope = uniform(15, 70) * 0.017453293f, turn = below(3) ? (float)below(4) * 1.5707963f : uniform(0, 6.28f);
	struct brush b = box_brush(x, y, 0, w, w, grid(64, 300, 16));
	float n[3] = { sinf(slope) * cosf(turn), sinf(slope) * sinf(turn), cosf(slope) };
	for (int k = 0; k < 3; k++) if (fabsf(n[k]) < 1e-3f) n[k] = 0;
	float l = 1 / sqrtf(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
	for (int k = 0; k < 3; k++) b.plane[6][k] = n[k] * l;
	b.plane[6][3] = b.plane[6][0] * (x + w / 2) + b.plane[6][1] * (y + w / 2) + b.plane[6][2] * grid(8, 100, 1);
	b.n = 7;
	return b;
}
// playermove_t
enum {
	SERVER = 4, FRAMETIME = 0x10, FORWARD = 0x14, ORIGIN = 0x38, ANGLES = 0x44, VELOCITY = 0x5c, BASEVELOCITY = 0x74, VIEW = 0x80, DUCKTIME = 0x8c, INDUCK = 0x90, PUNCH = 0xa0,
	FLAGS = 0xb8, HULL_USED = 0xbc, GRAVITY = 0xc0, FRICTION = 0xc4, OLDBUTTONS = 0xc8, WATERJUMP = 0xcc, DEAD = 0xd0, SPECTATOR = 0xd8, MOVETYPE = 0xdc, ONGROUND = 0xe0, WATERLEVEL = 0xe4,
	MAXSPEED = 0x1f4, SPECTATING = 0x1fc, FUSER = 0x20c, THINGS_COUNT = 0x24c, THINGS_LIST = 0x250, LADDERS = 0x20f50, CMD_AT = 0x45458, CMD_LENGTH = 0x34, TOUCHES = 0x4548c, SETTINGS_AT = 0x4f4f0,
	FUNCTIONS = 0x4f554, THING_SIZE = 0xe0, PHYSENTS_MOST = 16,
	SETTINGS = 0x80,						// in a world, with the models
	SAVED = THINGS_LIST + PHYSENTS_MOST * THING_SIZE, STATE_SIZE = SAVED + 4 + 2 * THING_SIZE + CMD_LENGTH + 4,
};
static const struct { uint32_t button; } keys[] = { { 1 }, { 2 }, { 4 }, { 8 }, { 16 }, { 0x200 }, { 0x400 } };	// attack jump duck forward back left right

static void build_world(uint32_t w)
{
	rng = (w + 11) * 0x9e3779b97f4a7c15u;
	g32 at = WORLDS + w * WORLD_SIZE;
	memset(G2H(at), 0, WORLD_SIZE);
	planes_at = at + PLANES_AT, nodes_at = at + NODES_AT, nplanes = nnodes = 0;
	const float gravity = below(4) ? 800 : uniform(100, 1000);
	const float settings[] = { gravity, 75, 320, 500, below(3) ? 5 : 10, below(3) ? 10 : 100, 10, 4, 2, 1, 1, 1, 18, below(3) ? 2000 : 350, 4096, 0 };
	memcpy(G2H(at + SETTINGS), settings, sizeof settings);
	U(at + SETTINGS)[0x40 / 4] = 1, F(at + SETTINGS)[0x64 / 4] = below(2) ? 0 : 2, F(at + SETTINGS)[0x68 / 4] = 200;
	struct brush b[24];
	int n = 0;
	b[n++] = box_brush(-640, -640, 0, 1280, 1280, below(3) ? 512 : 300);
	if (w) {
		float x = grid(-300, 200, 8), y = grid(-300, 200, 8), h = grid(6, 22, 1);			// stairs
		for (int i = 0; i < 5; i++) b[n++] = box_brush(x + 32 * (float)i, y, 0, 32, 160, h * (float)(i + 1));
		for (int i = 0; i < 3; i++) b[n++] = ramp();
		for (int i = 0; i < 4; i++) b[n++] = box_brush(grid(-600, 500, below(2) ? 1 : 0.125f), grid(-600, 500, 1), below(3) ? 0 : grid(20, 60, 1), grid(32, 128, 1), grid(32, 200, 1), grid(16, 80, 1));
		b[n++] = box_brush(grid(-600, 300, 1), grid(-600, 300, 1), grid(38, 80, 1), 260, 260, 64);	// to duck under
	}
	float water[2] = { grid(-300, 100, 1), w % 3 ? grid(10, 120, 1) : -100 };
	build_model(at + MODEL_AT, b, n, 1, -2, water);
	struct brush thing = box_brush(-32, -32, -40, 64, 64, 80), ladder = box_brush(-24, -4, 0, 48, 8, 256);
	build_model(at + MODEL_AT + 0x200, &thing, 1, 0, -2, NULL);					// a door
	build_model(at + MODEL_AT + 0x400, &ladder, 1, 0, -16, NULL);
	const float bounds[6] = { -24, -4 - (float)w, 0, 24 + (float)(w % 5), 4, 256 };
	memcpy(G2H(at + MODEL_AT + 0x400 + 0x54), bounds, sizeof bounds);
	U(at + MODEL_AT + 0x600)[0x44 / 4] = 3;								// a player's model: studio
	assert(nplanes * 0x14 < 0x10000 && nnodes < 0x7000);
}

static void physents(uint32_t w, g32 move)
{
	g32 models = WORLDS + w * WORLD_SIZE + MODEL_AT;
	uint32_t n = 1 + (w ? below(8) : 0);
	memset(G2H(move + THINGS_LIST), 0, PHYSENTS_MOST * THING_SIZE);
	for (uint32_t i = 0; i < n; i++) {
		g32 t = move + THINGS_LIST + i * THING_SIZE;
		strcpy(G2H(t), i ? "thing" : "world");
		U(t)[0x50 / 4] = i;
		if (!i) { *U(t + 0x30) = models, *U(t + 0x60) = 4; continue; }
		coords(t + 0x24, 3, 500), F(t + 0x24)[2] = below(2) ? 36 : grid(0, 100, 1);
		if (below(2)) {
			*U(t + 0x30) = models + 0x200, *U(t + 0x60) = 4;
			if (!below(3)) for (int k = 0; k < 3; k++) F(t + 0x54)[k] = angle();
		} else {
			U(t)[0x20 / 4] = i, *U(t + 0x34) = below(3) ? models + 0x600 : 0, *U(t + 0x60) = 3;
			for (int k = 0; k < 3; k++) F(t + 0x38)[k] = hull_sizes[1][k], F(t + 0x44)[k] = hull_sizes[1][3 + k];
		}
	}
	U(move)[THINGS_COUNT / 4] = n;
	uint32_t ladders = w ? below(3) : 0;
	*U(move + LADDERS) = ladders;
	memset(G2H(move + LADDERS + 4), 0, 2 * THING_SIZE);
	for (uint32_t i = 0; i < ladders; i++) {
		g32 t = move + LADDERS + 4 + i * THING_SIZE;
		coords(t + 0x24, 3, 300), F(t + 0x24)[2] = 0;
		*U(t + 0x30) = models + 0x400, *U(t + 0x60) = 0, *I(t + 0x64) = -16;
	}
}

// A point is tested against a player's limbs, which takes a real model and its animation.
// Three turned boxes stand in for what _R_StudioHull makes of that.
static void h_limbs(uint32_t *a, struct hres *r)	// (model, frame, sequence, angles, origin, size, controller, blending, int *count, ...)
{
	enum { LIMBS = SPARE + 0x3000, LIMB_NODES = LIMBS + 0x100, SIDES = LIMBS + 0x200 };
	const float *angles = G2H(a[3]), *origin = G2H(a[4]), *size = G2H(a[5]);
	float c = cosf(angles[1] * 0.017453293f), s = sinf(angles[1] * 0.017453293f);
	for (uint32_t i = 0; i < 6; i++) U(LIMB_NODES + 8 * i)[0] = i, H(LIMB_NODES + 8 * i + 4)[i & 1] = i < 5 ? (int16_t)(i + 1) : -2, H(LIMB_NODES + 8 * i + 4)[!(i & 1)] = -1;
	for (uint32_t l = 0; l < 3; l++) {
		U(LIMBS + 0x28 * l)[0] = LIMB_NODES, U(LIMBS + 0x28 * l)[1] = SIDES + 0x80 * l, U(LIMBS + 0x28 * l)[2] = 0, U(LIMBS + 0x28 * l)[3] = 5;
		const float axes_[3][3] = { { c, s, 0 }, { -s, c, 0 }, { 0, 0, 1 } }, half[3] = { 6, l ? 10 : 6, l ? 14 : 6 }, middle = (float)(int)(30 - 22 * l);
		for (uint32_t i = 0; i < 6; i++) {
			const float *n = axes_[i / 2];
			float d = n[0] * origin[0] + n[1] * origin[1] + n[2] * (origin[2] + middle), out = half[i / 2] + fabsf(n[0]) * size[0] + fabsf(n[1]) * size[1] + fabsf(n[2]) * size[2];
			for (int k = 0; k < 3; k++) F(SIDES + 0x80 * l + 0x14 * i)[k] = n[k];
			F(SIDES + 0x80 * l + 0x14 * i)[3] = i & 1 ? d - out : d + out, U(SIDES + 0x80 * l + 0x14 * i)[4] = 3;
		}
	}
	U(a[8])[0] = 3, r->rax = LIMBS;
}

// ---- movement ----
static struct mover { struct image *img; const char *name; g32 move, pmove; } movers[2] = { { &cl, "client.dylib", 0, 0 }, { &cs, "cs.dylib", 0, 0 } };
static g32 hw_pmove;
static uint8_t functions[MOVE_SIZE - SETTINGS_AT];		// the end of a playermove_t
static uint32_t *times;						// ns of each command, the shortest
static int timed;

static void start_moving(uint32_t w, int server)
{
	memset(G2H(MOVE), 0, THINGS_LIST);
	memcpy(G2H(MOVE + SETTINGS_AT), functions, sizeof functions);
	*U(MOVE + SETTINGS_AT) = WORLDS + w * WORLD_SIZE + SETTINGS;
	U(MOVE)[0] = below(3), U(MOVE)[SERVER / 4] = (uint32_t)server, U(MOVE)[2] = 1;
	physents(w, MOVE);
	coords(MOVE + ORIGIN, 3, 560), F(MOVE + ORIGIN)[2] = below(2) ? 36.03125f : uniform(40, 200);
	for (int k = 0; k < 3; k++) F(MOVE + VELOCITY)[k] = below(2) ? 0 : uniform(-300, 300);
	F(MOVE + VIEW)[2] = 17;
	F(MOVE)[GRAVITY / 4] = F(MOVE)[FRICTION / 4] = 1;
	F(MOVE)[MAXSPEED / 4] = F(MOVE)[MAXSPEED / 4 + 1] = (float[]){ 250, 320, 221, 0 }[below(4)];
	*I(MOVE + ONGROUND) = -1, U(MOVE)[MOVETYPE / 4] = below(30) ? 3 : (uint32_t[]){ 5, 8, 6, 0 }[below(4)];
	if (!below(60)) U(MOVE)[SPECTATOR / 4] = 1, U(MOVE)[SPECTATING / 4] = below(5);
	U(MOVE)[TOUCHES / 4] = 0;
	memset(G2H(MOVE + CMD_AT), 0, CMD_LENGTH);
	F(MOVE + CMD_AT)[2] = angle();
	memset(G2H(LOG), 0, LOG_SIZE + 64);
	chance = rng;
}
static uint32_t held;
static void next_command(void)
{
	g32 cmd = MOVE + CMD_AT;
	if (!below(6)) held ^= keys[below(7)].button;
	if (!below(20)) held = 0;
	if (!below(3)) held |= 8;
	uint32_t msec = below(40) ? 5 + below(12) : below(256);
	B(cmd)[2] = (uint8_t)msec;
	if (below(3)) F(cmd)[2] += uniform(-8, 8), F(cmd)[1] = below(3) ? F(cmd)[1] : uniform(-89, 89);
	F(cmd)[4] = held & 8 ? 400 : held & 16 ? -400 : 0, F(cmd)[5] = held & 0x400 ? 400 : held & 0x200 ? -400 : 0, F(cmd)[6] = below(20) ? 0 : 200;
	if (!below(8)) F(cmd)[4] = uniform(-250, 250);
	H(cmd)[15] = (int16_t)held;
	*F(MOVE + 0xc) += (float)msec;					// time, in ms
	F(MOVE)[FRAMETIME / 4] = (float)(msec * 0.001);
	*U(MOVE + TOUCHES) = 0;
	if (!below(30)) for (int k = 0; k < 3; k++) F(MOVE + VELOCITY)[k] += uniform(-400, 400);	// hit by something
	if (!below(50)) for (int k = 0; k < 3; k++) F(MOVE + PUNCH)[k] = uniform(-5, 5);
	if (!below(60)) F(MOVE + BASEVELOCITY)[below(3)] = uniform(-100, 100);
	if (!below(40)) F(MOVE)[FUSER / 4 + 1] = uniform(0, 1500);		// tired from a jump
}

static g32 mover_fn[2];
static void move_once(int m)
{
	uint64_t t = timed ? clock_gettime_nsec_np(CLOCK_UPTIME_RAW) : 0;
	uint32_t a[2] = { MOVE, (uint32_t)m };
	run(mover_fn[m], 2, a, NULL);
	if (timed && (t = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t) < *times) *times = (uint32_t)t;
	if (timed) times++;
}

static uint64_t small_state(uint64_t h)		// what a command normally changes
{
	h = hash(h, G2H(MOVE), THINGS_LIST);
	return hash(hash(h, G2H(MOVE + CMD_AT), CMD_LENGTH + 4 + 4 * 0x44), G2H(LOG), LOG_SIZE);
}

enum { POOL = 512 };
static int keeping;
static uint8_t pool[POOL][STATE_SIZE];		// states met while moving, with the number of their map
static unsigned npool;
static void keep_state(uint32_t w)
{
	uint8_t *p = pool[npool++ % POOL];
	memcpy(p, G2H(MOVE), SAVED);
	memcpy(p + SAVED, G2H(MOVE + LADDERS), 4 + 2 * THING_SIZE);
	memcpy(p + SAVED + 4 + 2 * THING_SIZE, G2H(MOVE + CMD_AT), CMD_LENGTH);
	memcpy(p + STATE_SIZE - 4, &w, 4);
}

struct data { g32 at; uint32_t size; uint8_t *first; };
static struct data datas[LIBRARIES];		// their writable segments
static uint8_t *texts[3][LIBRARIES];
static uint32_t text_sizes[LIBRARIES];

static uint64_t hash_client_data(uint64_t h, int m) { const struct data *d = &datas[1 + m]; return hash(h, G2H(d->at), d->size); }

// One series of commands; out gets a hash after each, and one of everything at the end
static void series(unsigned s, unsigned length, int m, uint64_t *out)
{
	rng = (s + 1) * 0xd1342543de82ef95u;
	start_moving(s % WORLDS_COUNT, m);
	*U(movers[m].pmove) = MOVE;
	held = 0;
	for (unsigned c = 0; c < length; c++) {
		next_command();
		move_once(m);
		if (keeping && c % 9 == s % 9) keep_state(s % WORLDS_COUNT);
		out[c] = small_state(1);
	}
	out[length] = hash_client_data(hash(1, G2H(SPACE), SPARE - SPACE), m);
}

// ---- one function at a time ----
static uint32_t given[20];
static int ngiven;
#define GIVE(...) (memcpy(given, (uint32_t[]){ __VA_ARGS__ }, sizeof (uint32_t[]){ __VA_ARGS__ }), ngiven = sizeof (uint32_t[]){ __VA_ARGS__ } / 4)
enum { INPUT = SPARE, WRITTEN = 0x1000, OWN_SETTINGS = SPARE + 0x2000 };	// arguments and what they point to
static uint32_t world_now;
static void load_state(uint32_t i)
{
	const uint8_t *p = pool[i % (npool < POOL ? npool : POOL)];
	memcpy(G2H(MOVE), p, SAVED);
	memcpy(G2H(MOVE + LADDERS), p + SAVED, 4 + 2 * THING_SIZE);
	memcpy(G2H(MOVE + CMD_AT), p + SAVED + 4 + 2 * THING_SIZE, CMD_LENGTH);
	memcpy(&world_now, p + STATE_SIZE - 4, 4);
	memcpy(G2H(MOVE + SETTINGS_AT), functions, sizeof functions);
	memcpy(G2H(OWN_SETTINGS), G2H(WORLDS + world_now * WORLD_SIZE + SETTINGS), 0x84);
	*U(MOVE + SETTINGS_AT) = OWN_SETTINGS;
	memset(G2H(MOVE + TOUCHES), 0, 4 + 4 * 0x44);
	memset(G2H(LOG), 0, LOG_SIZE + 64);
	*U(cl.base + 0x1661a8) = *U(movers[1].pmove) = *U(hw_pmove) = MOVE;
}
static uint32_t awkward(int any)
{
	static const uint32_t odd[] = { 0, 0x80000000, 1, 0x80000001, 0x007fffff, 0x00800000, 0x3f800000, 0xbf800000, 0x3f800001, 0x33800000, 0xb3800000, 0x43960000, 0xc3960000,
					0x7f7fffff, 0xff7fffff, 0x7f800000, 0xff800000, 0x7fc00000, 0x7f800001, 0xffc12345 };
	switch (below(any ? 8 : 5)) {
	case 0: case 1: return odd[below(13)];
	case 2: return bits(uniform(-1, 1) * ldexpf(1, (int)below(30) - 15));
	case 3: return bits(coord());
	case 4: return bits((float)((int)below(65) - 32) / 8);
	case 5: return rnd();
	default: return odd[below(sizeof odd / 4)];
	}
}
enum { VOID, REAL, NUMBER };			// returns
enum { FINITE, ANY };				// what it stands: a trace of a NaN never ends
static int calm;				// ordinary input only: to measure
static void disturb(int any)
{
	static const struct { uint32_t at; int count; } places[] = {
		{ MOVE + ORIGIN, 3 }, { MOVE + VELOCITY, 3 }, { MOVE + VELOCITY, 3 }, { MOVE + VELOCITY, 3 }, { MOVE + BASEVELOCITY, 3 }, { MOVE + ANGLES, 3 }, { MOVE + FORWARD, 9 }, { MOVE + PUNCH, 3 }, { MOVE + 0x68, 3 }, { MOVE + VIEW, 3 },
		{ MOVE + FRAMETIME, 1 }, { MOVE + GRAVITY, 1 }, { MOVE + FRICTION, 1 }, { MOVE + WATERJUMP, 1 }, { MOVE + 0x8c, 1 }, { MOVE + 0x94, 1 }, { MOVE + 0x9c, 1 }, { MOVE + MAXSPEED, 2 }, { MOVE + FUSER, 4 },
		{ MOVE + CMD_AT + 4, 6 }, { OWN_SETTINGS, 12 }, { OWN_SETTINGS + 0x64, 2 },
	};
	uint32_t n = calm || below(3) == 0 ? 0 : 1 + below(4);
	while (n--) {
		uint32_t p = below(sizeof places / sizeof *places);
		if (places[p].at == OWN_SETTINGS && !any) continue;		// the step height goes into traces
		U(places[p].at)[below((uint32_t)places[p].count)] = awkward(any);
	}
	if (calm) return;
	if (!below(4)) *I(MOVE + ONGROUND) = (int)below(3) - 1;
	if (!below(4)) U(MOVE)[WATERLEVEL / 4] = below(4);
	if (!below(4)) H(MOVE + CMD_AT)[15] = (int16_t)rnd();
	if (!below(10)) U(MOVE)[FLAGS / 4] ^= 1u << below(32);
	if (!below(20)) U(MOVE)[DEAD / 4] ^= 1;
}
static void m_none(int any)
{
	load_state(rnd()), disturb(any), GIVE(0);
	// the player's box is even in the game, which would hide mistakes
	if (!calm && !below(3)) for (int k = 0; k < 24; k++) if (!below(3)) F(MOVE + 0x4f4f4)[k] += (float)((int)below(17) - 8) / 8;
}
static void m_stuck(int any)
{
	m_none(any);
	for (int k = 0; k < 3; k++) F(MOVE + ORIGIN)[k] += coord_in(k < 2 ? 20 : 40);
	if (below(3)) U(MOVE)[SERVER / 4] = 1;
}
static void vectors(int n, int any) { for (int i = 0; i < n; i++) U(INPUT)[i] = calm || below(4) ? bits(uniform(-300, 300)) : awkward(any); }
static uint32_t number(float lo, float hi, int any) { return calm || below(5) ? bits(uniform(lo, hi)) : awkward(any); }
static void m_length(int any) { vectors(3, any), GIVE(INPUT); }
static void m_scale(int any) { vectors(3, any), GIVE(INPUT, number(-2, 2, any), below(3) ? INPUT + 16 : INPUT); }
static void m_ma(int any) { vectors(6, any), GIVE(INPUT, number(-2, 2, any), INPUT + 12, below(3) ? INPUT + 32 : INPUT); }
static void m_angles(int any)
{
	for (int i = 0; i < 3; i++) U(INPUT)[i] = calm || below(5) ? bits(angle()) : below(3) ? bits(90 * (float)((int)below(9) - 4)) : awkward(any);
	GIVE(INPUT, below(9) ? INPUT + 16 : 0, below(9) ? INPUT + 32 : 0, below(9) ? INPUT + 48 : 0);
}
static void m_step_sound(int any) { m_none(any), GIVE(below(10), number(0, 1, any)); }
static void m_touched(int any)		// (pmtrace_t, vec3_t)
{
	m_none(any), vectors(3, any);
	for (int i = 0; i < 17; i++) given[i] = i < 3 || i == 12 ? below(3) : awkward(any);
	given[17] = INPUT, ngiven = 18;
}
static void m_clip(int any)
{
	vectors(3, any), direction(INPUT + 16);
	if (!below(3)) for (int k = 0; k < 3; k++) F(INPUT + 16)[k] = (uint32_t)k == below(3);
	if (!calm && !below(4)) U(INPUT + 16)[below(3)] = awkward(any);
	GIVE(INPUT, INPUT + 16, below(3) ? INPUT + 32 : INPUT, below(2) ? bits(1) : number(1, 2, any));
}
static void m_accelerate(int any) { m_none(any), direction(INPUT); if (!calm && !below(4)) U(INPUT)[below(3)] = awkward(any); GIVE(INPUT, number(0, 320, any), below(2) ? bits(5) : number(0, 100, any)); }
static void m_stuck_offsets(int any) { (void)any, GIVE(below(3), below(2), INPUT + 16); }
static void m_two(int any) { GIVE(number(0, 1, any), number(0, 3, any)); }
static void m_direction(int any) { m_none(any), GIVE(below(2)); }
static void m_ladder(int any)
{
	m_none(any), U(MOVE)[LADDERS / 4] = 1;
	g32 t = MOVE + LADDERS + 4;
	for (int k = 0; k < 3; k++) F(t + 0x24)[k] = F(MOVE + ORIGIN)[k] - (k == 2 ? 100 : grid(-24, 24, 1));
	*U(t + 0x30) = WORLDS + world_now * WORLD_SIZE + MODEL_AT + 0x400, *I(t + 0x64) = -16;
	GIVE(t);
}
static void m_push(int any) { m_none(any), vectors(3, any), GIVE(INPUT + 0x100, INPUT); }
static void m_roll(int any) { vectors(6, any); for (int i = 0; i < 3; i++) F(INPUT)[i] = angle(); GIVE(INPUT, INPUT + 12, number(0, 3, any), number(0, 300, any)); }
static void m_punch(int any) { m_none(any); for (int k = 0; k < 3; k++) U(INPUT)[k] = number(-8, 8, any); GIVE(INPUT); }
static void other_hull(void) { if (!below(3)) U(MOVE)[HULL_USED / 4] = below(4); }
static void m_spectator(int any) { m_none(any), U(MOVE)[SPECTATOR / 4] = 1, U(MOVE)[SPECTATING / 4] = below(5); }
static void m_trace(int any)
{
	m_none(any);
	for (int k = 0; k < 3; k++) F(INPUT)[k] = F(MOVE + ORIGIN)[k], F(INPUT)[3 + k] = F(INPUT)[k] + (below(3) ? coord_in(below(2) ? 16 : 300) : 0);
	if (!calm && !below(4)) U(INPUT)[below(6)] = awkward(0);
	other_hull();
	GIVE(INPUT + 0x100, INPUT, INPUT + 12, below(3) ? 0 : below(16), U(MOVE)[THINGS_COUNT / 4], MOVE + THINGS_LIST, below(3) ? ~0u : below(6), 0);
}
static void m_position(int any)
{
	m_none(any);
	for (int k = 0; k < 3; k++) F(INPUT)[k] = F(MOVE + ORIGIN)[k] + (below(2) ? coord_in(24) : 0);
	other_hull();
	GIVE(INPUT, below(2) ? INPUT + 0x100 : 0, 0);
}

// ---- weapons, the server's frame, prediction ----
// What these functions call is replaced, in all three runs, by host code that notes what
// it is given and does some of what the real one does.
enum { ROOM_FOR = SPARE + 0x10000 };		// where these put their things; 3 MB
static struct { g32 at; uint32_t size; } watched[8];		// memory they write
static int nwatched;
static void watch(g32 at, uint32_t size) { assert(nwatched < 8), watched[nwatched].at = at, watched[nwatched++].size = size; }
static uint32_t scramble(uint32_t i, int any)		// a number for a callee to write
{
	uint64_t keep = rng;
	rng = chance_next() + i * 0x9e3779b97f4a7c15ull;
	uint32_t v = below(3) ? bits(uniform(-300, 300)) : awkward(any);
	rng = keep;
	return v;
}
#define NOTED(name, n, ...) static void name(uint32_t *a, struct hres *r) { note(0x100 + __COUNTER__); for (int i = 0; i < n; i++) note(a[i]); r->rax = 0; __VA_ARGS__; }
NOTED(h_note0, 0)
NOTED(h_note1, 1)
NOTED(h_note2, 2)
NOTED(h_note4, 4)
NOTED(h_yes_or_no, 0, r->rax = chance_next() % 4 != 0)
NOTED(h_seldom, 0, r->rax = chance_next() % 8 == 0)
NOTED(h_number, 1, r->rax = 1 + chance_next() % 32)
NOTED(h_weapon, 0, r->rax = 1 + chance_next() % 32)
NOTED(h_push, 2, F(a[0] + 0x180)[0] += *(float *)(a + 1), r->rax = chance_next() & 1)
NOTED(h_think, 1, if (chance_next() % 8 == 0) U(a[0])[0x224 / 4] |= 0x40000000)
enum { VISIBLE = ROOM_FOR + 0x200000 };
NOTED(h_visible, 1, for (uint32_t i = 0; i < 64; i++) U(VISIBLE)[i] = chance_next(); r->rax = VISIBLE)
// Moving changes these
static void h_client_move(uint32_t *a, struct hres *r)
{
	static const uint16_t changed[] = { 0x38, 0x3c, 0x40, 0x5c, 0x60, 0x64, 0x74, 0x78, 0x7c, 0x80, 0x88, 0x8c, 0xa0, 0xa4, 0xa8, 0xac, 0xc4, 0xcc, 0x1f8, 0x20c, 0x210, 0x240 };
	note(3), note(a[0]);
	int still = chance_next() & 1;			// a short way
	for (uint32_t i = 0; i < 22; i++) {
		uint32_t v = U(a[0] + changed[i])[0];
		note(v);
		if (still && i < 3) F(a[0] + changed[i])[0] += (float)(chance_next() % 1000) / 200;
		else U(a[0] + changed[i])[0] = scramble(i, 1);
	}
	U(a[0])[0xe0 / 4] = chance_next() % 4 - 1, U(a[0])[0xb8 / 4] = chance_next(), r->rax = 0;
}
static void h_after_cmd(uint32_t *a, struct hres *r)		// (from, to, cmd, runfuncs, double time, seed)
{
	note(4), note(a[0]), note(a[1]), note(a[3]), note(a[4]), note(a[5]), note(a[6]);
	for (int i = 0; i < 13; i++) note(U(a[2])[i]);
	for (uint32_t i = 0; i < 8; i++) U(a[1] + 0x2f0 + 4 * i)[0] = scramble(i, 1);
	r->rax = 0;
}
NOTED(h_bits, 1, r->rax = chance_next() & (a[0] < 31 ? (1u << a[0]) - 1 : ~0u); if (a[0] == 8 && chance_next() % 6 == 0) r->rax = 0)
NOTED(h_signed_bits, 1, r->rax = (uint32_t)((int)(chance_next() << 1) >> (32 - (a[0] & 31 ? a[0] & 31 : 31))))
NOTED(h_angle, 1, r->st0 = chance_next() % 65536 * (360. / 65536), r->flags = F_ST0)
NOTED(h_colours, 0, for (int i = 0; i < 4; i++) note(U(a[i])[0]); if (chance_next() % 4 == 0) U(a[1])[0] = chance_next() % 256)
NOTED(h_note3, 3)
NOTED(h_trail, 0, for (int i = 0; i < 6; i++) note(U(a[i / 3])[i % 3]); note(a[2]))
NOTED(h_volume, 1, note(U(a[0])[1]), note(U(a[0])[2]))
static void h_tolower(uint32_t *a, struct hres *r) { r->rax = (uint32_t)tolower((int)a[0]); }
static const struct { uint8_t library; const char *name; rawfn fn; } replaced[] = {
	{ 0, "_MSG_CurrentBit", h_yes_or_no }, { 0, "_MSG_ReadBits", h_bits }, { 0, "_MSG_ReadSBits", h_signed_bits }, { 0, "_MSG_ReadBitAngle", h_angle }, { 0, "_VOX_SetChanVol", h_volume },
	{ 0, "_SV_LinkEdict", h_note2 }, { 0, "_ED_Free", h_note1 }, { 0, "_SV_Physics_Step", h_note1 }, { 0, "_SV_Physics_Toss", h_note1 }, { 0, "_SV_Physics_Noclip", h_note1 }, { 0, "_SV_Physics_Follow", h_note1 },
	{ 0, "_SV_PushMove", h_push }, { 0, "_SV_PushRotate", h_push }, { 0, "_SV_WriteMovevarsToClient", h_note1 }, { 0, "_Mod_LeafPVS", h_visible }, { 0, "_CM_LeafPAS", h_visible },
	{ 0, "_ClientDLL_MoveClient", h_client_move }, { 0, "_ClientDLL_PostRunCmd", h_after_cmd }, { 0, "_CL_SetUpPlayerPrediction", h_note2 }, { 0, "_CL_SetSolidPlayers", h_note1 }, { 0, "_CL_SetIdealPitch", h_note0 },
	{ 0, "_ClientDLL_IsThirdPerson", h_seldom }, { 0, "_R_ResetLatched", h_note2 }, { 0, "_CL_ResetPositions", h_note1 }, { 0, "_RandomFloat", h_random_float }, { 0, "_ClientDLL_AddEntity", h_note2 }, { 0, "_CL_PlayerFlashlight", h_note0 },
	{ 0, "_Cvar_DirectSet", h_note1 }, { 0, "_Cvar_SetValue", h_note2 }, { 0, "_Con_Printf", h_note0 }, { 0, "_Con_DPrintf", h_note0 },
	{ 1, "__Z21HUD_InitClientWeaponsv", h_note0 }, { 1, "__Z9CL_IsDeadv", h_seldom }, { 1, "__Z17HUD_GetWeaponAnimv", h_yes_or_no }, { 1, "__Z13HUD_GetWeaponv", h_weapon }, { 1, "__Z18HUD_SendWeaponAnimiiii", h_note4 },
	{ 2, "__Z18UTIL_SetGroupTraceii", h_note2 }, { 2, "__Z20UTIL_UnsetGroupTracev", h_note0 },
};
NOTED(h_method, 1, r->rax = chance_next() % 3)
static g32 them;
static void h_entity(uint32_t *a, struct hres *r) { (void)a, r->rax = them; }
enum { LIGHT = ROOM_FOR + 0x210000 };
NOTED(h_light, 1, r->rax = LIGHT)
static g32 h_methods, h_methods_first, host_light, host_gl[5], host_colours, host_entity, host_yes_or_no, host_number, host_trail;		// h_methods: a table of them
static void replace_callees(void)
{
	for (size_t i = 0; i < sizeof replaced / sizeof *replaced; i++) {
		g32 fn = sym(libraries[replaced[i].library], replaced[i].name);
		*B(fn) = 0xe9, *U(fn + 1) = host(replaced[i].name, replaced[i].fn) - fn - 5;
	}
	g32 game = *U(sym(&hw, "_SV_Physics") + 0xe + 0x124342);			// gEntityInterface
	U(game)[0x64 / 4] = host("frame", h_note0), U(game)[0x8 / 4] = host("think", h_think);
	host_light = host("light", h_light), host_entity = host("entity", h_entity), host_yes_or_no = host("yes", h_yes_or_no), host_number = host("number", h_number), h_methods = THUNKS + 0x1000;
	g32 method = h_methods_first = host("method", h_method);
	host_gl[0] = host("gl0", h_note0), host_gl[1] = host("gl1", h_note1), host_gl[2] = host("gl2", h_note2), host_gl[3] = host("gl3", h_note3), host_gl[4] = host("gl4", h_note4), host_colours = host("colours", h_colours);
	for (uint32_t i = 0; i < 0x60; i++) U(h_methods)[i] = method;
	host_trail = host("trail", h_trail);
}

static uint32_t a_timer(int any)		// weapon timers and the like
{
	if (calm) return bits(uniform(-1, 5));
	switch (below(6)) {
	case 0: return awkward(any);
	case 1: return bits((float)below(3000) / 1000);
	case 2: return bits((float)below(256) / 1000) + below(5) - 2;
	case 3: return bits(-0.001f) + below(5) - 2;
	default: return bits(uniform(-1.1f, 10));
	}
}
static void fill_with(g32 at, uint32_t size, uint32_t (*v)(int), int any) { for (uint32_t i = 0; i < size / 4; i++) U(at)[i] = v(any); }
static uint32_t field(int any) { return calm || below(3) ? bits(uniform(-500, 500)) : below(3) ? awkward(any) : below(3); }

static void m_weapons(int any)		// (from, to, cmd, double time, seed)
{
	enum { FROM = ROOM_FOR, TO = ROOM_FOR + 0x2000, PEV = ROOM_FOR + 0x4000, THEM = ROOM_FOR + 0x5000, GLOBALS = ROOM_FOR + 0x6000, STATE = 0x330 + 32 * 0x58 };
	const g32 p = sym(&cl, "__Z20HUD_WeaponsPostThinkP13local_state_sS0_P9usercmd_sdj") + 0x11, table = p + 0x10c7bf;
	fill_with(FROM, STATE, a_timer, any), fill_with(TO, STATE, a_timer, any), fill_with(PEV, 0x324, a_timer, any), fill_with(THEM, 0xb80, a_timer, any), fill_with(GLOBALS, 0x100, a_timer, any);
	fill_with(INPUT, 0x34, a_timer, any);
	uint32_t id;
	do id = 1 + below(30); while (!U(p + 0xeec0b)[id]);
	U(FROM)[0x1bc / 4] = below(12) ? id : below(3), B(INPUT)[2] = (uint8_t)below(256);
	static const uint16_t whole[] = { 0x30c, 0x310, 0x314, 0x318, 0x31c, 0x320, 0x324, 0x328 };
	for (int i = 0; i < 8; i++) if (below(4)) F(FROM + whole[i])[0] = (float)((int)below(40) - 4);
	for (uint32_t i = 1; i <= 30; i++) if (U(p + 0xeec0b)[i]) fill_with(U(p + 0xeec0b)[i] + 4, 0x13c, a_timer, any);	// some are the same
	for (uint32_t i = 0; i < 32; i++) {
		g32 gun = U(p + 0xeec0b)[i];
		if (i == 0 || i > 30 || !gun) { U(table)[i] = 0; continue; }
		U(table)[i] = below(6) ? gun : 0;
		*U(gun) = h_methods, U(gun)[0xbc / 4] = below(5) ? i : 29, U(gun)[0xd4 / 4] = below(40), U(gun)[0xe8 / 4] = below(2);
		if (!below(2)) U(FROM + 0x330 + 0x58 * i)[0] = i;
	}
	B(INPUT)[0x21] = below(2) ? (uint8_t)id : (uint8_t)below(32);
	*U(p + 0x10b92b) = PEV, *U(*U(p + 0xedc1f)) = GLOBALS;
	U(*U(p + 0xedab7))[0xcc / 4] = host_entity;
	*U(*U(p + 0xedac3)) = !below(8), *U(*U(p + 0xedc17)) = below(3) != 0, *U(p + 0x10c843) = below(3) - 1, *U(p + 0x10bf0f) = 0, them = below(8) ? THEM : 0;
	const uint64_t time = (uint64_t)rnd() << 32 | rnd();
	double now;
	memcpy(&now, &time, 8);
	if (calm || below(3)) now = uniform(0, 5000);
	uint32_t half[2];
	memcpy(half, &now, 8);
	GIVE(FROM, TO, INPUT, half[0], half[1], rnd());
	watch(TO, STATE), watch(PEV, 0x324), watch(p + 0x10b920, 0x1000), watch(p + 0x133090, 0x40), watch(cl.base + 0x1000 * (table / 0x1000 - cl.base / 0x1000), 0x4000);
}

// The server: sv, svs, edicts
enum { EDICT = 0x324, EDICTS = ROOM_FOR + 0x20000, EDICTS_COUNT = 40, PLAYER = 0x4ef8, CLIENTS = ROOM_FOR + 0x40000 };
static uint32_t movement_field(int any) { return calm || below(4) ? bits(below(4) ? uniform(-300, 300) : 0) : awkward(any); }
static void edicts(int any)
{
	for (uint32_t i = 0; i < EDICTS_COUNT; i++) {
		g32 e = EDICTS + i * EDICT;
		fill_with(e, EDICT, movement_field, any);
		U(e)[0] = !below(6), U(e)[0x224 / 4] = below(3) ? below(2) << 22 | below(2) << 9 | below(2) << 30 : rnd(), U(e)[0x21c / 4] = below(2) ? EDICTS + below(EDICTS_COUNT) * EDICT : 0;
	}
}
static double clock_now(int any) { double t = uniform(0, 3000); return calm || below(5) ? t : any && !below(3) ? *(double *)&(uint64_t){ (uint64_t)rnd() << 32 | rnd() } : (double)(float)t; }
static void m_physics(int any)
{
	const g32 p = sym(&hw, "_SV_Physics") + 0xe, sv = *U(p + 0x12429e);
	static const uint8_t kinds[] = { 0, 0, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 7, 7 };
	edicts(any);
	double now = clock_now(any), frame = below(5) ? uniform(0, 0.1f) : clock_now(any);
	for (uint32_t i = 0; i < EDICTS_COUNT; i++) {
		g32 e = EDICTS + i * EDICT;
		U(e)[0x188 / 4] = kinds[below(sizeof kinds)];
		if (below(3)) F(e)[0x184 / 4] = below(3) ? (float)(now + uniform(-0.1f, 0.2f)) : below(2) ? (float)(now + frame) : 0;
		F(e)[0x180 / 4] = F(e)[0x184 / 4] - uniform(-0.1f, 0.2f);
	}
	D(sv + 0xc)[0] = now, U(sv + 0x3bc50)[0] = below(8) ? EDICTS_COUNT : below(3), U(sv + 0x3bc58)[0] = EDICTS;
	D(*U(p + 0x1243c6))[0] = frame, U(*U(p + 0x1243a6))[2] = below(33);
	F(*U(p + 0x124406))[2] = (float)below(3);
	GIVE(0), ngiven = 0;
	watch(EDICTS, EDICTS_COUNT * EDICT), watch(*U(p + 0x124406), 0x40);
}
static void m_pusher(int any)
{
	const g32 p = sym(&hw, "_SV_Physics_Pusher") + 0xd, sv = *U(p + 0x125edf);
	double now = clock_now(any), frame = below(5) ? uniform(0, 0.1f) : clock_now(any);
	fill_with(EDICTS, EDICT, movement_field, any);
	for (int k = 0; k < 6; k++) if (!calm && !below(2)) U(EDICTS)[(k < 3 ? 0xdc : 0xa0) / 4 + k % 3] = below(6) ? 0 : 0x80000000;
	for (int k = 0; k < 3; k++) if (!below(4)) F(EDICTS + 0xd0)[k] = (float[]){ 3600, -3600, 7201, -9000.5f }[below(4)];
	F(EDICTS)[0x180 / 4] = below(4) ? (float)now : 0, F(EDICTS)[0x184 / 4] = F(EDICTS)[0x180 / 4] + (below(3) ? uniform(-0.05f, 0.15f) : (float)frame);
	U(EDICTS)[0x224 / 4] = below(2) ? 0 : 0x200000;
	D(*U(p + 0x126007))[0] = frame, D(sv + 0xc)[0] = now;
	GIVE(EDICTS), watch(EDICTS, EDICT), watch(*U(p + 0x126047), 0x40);
}
static void m_setup_move(int any)
{
	enum { FRAMES = ROOM_FOR + 0x100000, FRAME = 0x1810, THINGS_AT = ROOM_FOR + 0x1c0000, THING = 0x154, PER_FRAME = 5, SLOTS = 32 };
	const g32 p = sym(&hw, "_SV_SetupMove") + 0x11, svs = *U(p + 0x11fef3);
	uint32_t players = 2 + below(5);
	U(svs)[1] = CLIENTS, U(svs)[2] = below(10) ? players : below(2);
	edicts(any);
	double now = clock_now(0);
	D(*U(p + 0x11ff1f))[0] = now, U(*U(p + 0x11fe7b))[0] = SLOTS, U(*U(p + 0x120333))[0] = SLOTS - 1;
	U(p + 0x12b277)[0] = below(12) ? bits(1) : 0;						// sv_unlag, sv_maxunlag, sv_unlagpush
	U(p + 0x12b28b)[0] = below(3) ? bits(0.5f) : number(-0.5f, 1, any), U(p + 0x12b29f)[0] = below(3) ? 0 : number(-0.1f, 0.1f, any);
	U(*U(p + 0x11fe8f))[0xc4 / 4] = host_yes_or_no;
	for (uint32_t i = 0; i < players; i++) {
		g32 c = CLIENTS + i * PLAYER;
		U(c)[0] = below(8) != 0, U(c + 0x4a84)[0] = EDICTS + (i + 1) * EDICT;
		U(c + 0x4dd4)[0] = U(c + 0x4dd8)[0] = below(10) != 0;
	}
	uint32_t me = below(players);
	g32 c = CLIENTS + me * PLAYER;
	*(int16_t *)G2H(c + 0x2440) = (int16_t)(below(3) ? below(101) : below(3000)), F(c + 0x248c)[0] = below(5) ? uniform(0, 0.3f) : F(c + 0x248c)[0];
	U(c + 0x248c)[0] = below(8) ? U(c + 0x248c)[0] : awkward(any);
	D(c + 0x3470)[0] = below(4) ? uniform(0, 0.6f) : clock_now(any);
	uint32_t sequence = 100 + below(1000), counts[SLOTS];
	U(c + 0x60)[0] = sequence, U(c + 0x3480)[0] = FRAMES;
	if (!calm && !below(6)) U(p + 0x12b28b)[0] = 0;
	double step = uniform(0.005f, 0.05f), sent = now;
	for (uint32_t back = 0; back < SLOTS; back++) {
		uint32_t slot = (sequence - 1 - back) & (SLOTS - 1);
		g32 f = FRAMES + slot * FRAME;
		D(f)[0] = sent -= below(9) ? step : 0;
		U(f + 0x17e8)[0] = counts[slot] = below(9) ? PER_FRAME : 0, U(f + 0x180c)[0] = THINGS_AT + slot * PER_FRAME * THING;
		for (uint32_t i = 0; i < PER_FRAME; i++) {
			g32 t = THINGS_AT + (slot * PER_FRAME + i) * THING;
			U(t)[1] = below(8) ? 1 + (i + (below(6) ? 0 : 1)) % players : below(40);
			for (int k = 0; k < 3; k++) F(t + 0x10)[k] = (float)U(t)[1] * 50 + (below(300) ? 0 : 100) + uniform(-1, 1) * (float)back;
			if (!calm && !below(60)) U(t + 0x10)[below(3)] = awkward(any);
			U(t + 0xac)[0] = below(20) != 0, U(t + 0x3c)[0] = below(60) ? 0 : 0x20;
		}
	}
	GIVE(c), watch(EDICTS, 40 * EDICT), watch(p + 0x1b206b, 32 * 0x58), watch(p + 0x79a0bb, 4);
}

static void local_state(g32 at, int any) { fill_with(at, 0x1930, field, any), U(at)[1] = 1 + below(32); }
static void m_run_cmd(int any)		// (from, to, cmd, runfuncs, double *elapsed, seed)
{
	enum { FROM = ROOM_FOR, TO = ROOM_FOR + 0x2000 };
	const g32 p = sym(&hw, "_CL_RunUsercmd") + 0x11;
	load_state(rnd());
	*U(*U(p + 0xfcfb7)) = MOVE;
	local_state(FROM, any), fill_with(TO, 0x1930, field, any), fill_with(INPUT, 0x34, field, any);
	B(INPUT)[2] = below(5) ? (uint8_t)below(51) : (uint8_t)below(256);
	D(INPUT + 0x40)[0] = clock_now(any);
	U(*U(p + 0xfcd0b) + 0x1a34e0)[0] = 1 + below(2), U(*U(p + 0xfcd0b) + 0x2ab2c)[0] = below(2) * 100, U(*U(p + 0xfcd0f) + 0x4384)[0] = below(2), U(*U(p + 0xfcfb3))[2] = number(0, 900, any);
	GIVE(FROM, TO, INPUT, below(2), INPUT + 0x40, rnd());
	watch(TO, 0x1930), watch(p + 0x108787, 4);
}
static void m_predict(int any)
{
	const g32 p = sym(&hw, "_CL_PredictMove") + 0xe, cls = *U(p + 0xfc0d2), now = *U(p + 0xfc0ce);
	enum { MASK = 63 };
	load_state(rnd());
	*U(*U(p + 0xfc37a)) = MOVE;
	uint32_t acknowledged = 1000 + below(64), waiting = below(6), parse = below(64);
	U(cls)[0] = below(30) ? 5 : 4, U(cls + 0x4384)[0] = 0, U(cls + 0x4060)[0] = !below(30), U(cls + 0x3c)[0] = acknowledged, U(cls + 0x48)[0] = acknowledged + waiting;
	U(*U(p + 0xfc3b6))[0] = MASK, U(*U(p + 0xfc696))[0] = MASK + 1;
	double at = clock_now(0), frame = uniform(0.001f, 0.05f);
	D(*U(p + 0xfc242))[0] = at, D(*U(p + 0xfc236))[0] = frame;
	U(now + 0x2af80)[0] = 0, U(now + 0x2ab20)[0] = 1, U(now + 0x2ab28)[0] = parse, U(now + 0x2ab2c)[0] = 100, U(now + 0x19bca8)[0] = below(32), U(now + 0x1a34e0)[0] = 1 + below(2), U(now + 0x1a34f4)[0] = 32;
	for (int k = 0; k < 3; k++) U(now + 0x2abe4)[k] = number(-5, 5, any);
	g32 received = now + parse * 0x42b8;
	// the frame from the server: time, my entity, client data, weapons
	U(received + 0x2afb4)[0] = !below(30), D(received + 0x2da3c)[0] = at - uniform(0, 0.2f);
	fill_with(received + 0x2afbc + U(now + 0x19bca8)[0] * 0x154, 0x154, field, any), fill_with(received + 0x2da44, 0x1dc, field, any), fill_with(received + 0x2dc20, 0x1600, field, any);
	double sent = at - (double)waiting * frame;
	for (uint32_t i = 0; i <= waiting + 1; i++, sent += frame) {
		g32 c = now + 0x135da4 + (acknowledged + i & MASK) * 0x4c;
		fill_with(c, 0x34, field, any), B(c)[2] = (uint8_t)below(51);
		F(c + 0x34)[0] = (float)sent, U(c + 0x40)[0] = below(2);
	}
	uint32_t ground = below(4) ? 1 + below(20) : 0;
	U(MOVE)[0xe0 / 4] = ground;
	g32 entities = ROOM_FOR + 0x40000;
	U(*U(p + 0xfc38a))[0] = entities;
	for (uint32_t i = 0; i < 32; i++) for (int k = 0; k < 3; k++) F(entities + i * 0xbb8 + 0x2c0)[k] = (float)below(2), F(entities + i * 0xbb8 + 0x16c)[k] = below(2);
	U(p + 0x1a23de)[0] = !below(3), U(p + 0x107b2e)[0] = below(6) ? 0 : bits(1), U(p + 0x107b42)[0] = below(6) ? bits(0.1f) : number(-0.1f, 0.2f, any);
	D(p + 0x1a23ca)[0] = below(3) ? uniform(-0.01f, 0.15f) : 0;
	GIVE(below(4) == 0);
	watch(now + 0x2ab20, 0x480), watch(now + 0x1370a4, 64 * 0x1930), watch(p + 0x1a23c0, 0x40), watch(p + 0x107b36, 0x20);
}

// A tree of planes; node: contents, ..., plane, two children
static void tree(int any, uint32_t node_size)
{
	enum { SPLITS = 63 };
	for (uint32_t i = 0; i < 2 * SPLITS + 1; i++) {
		g32 n = ROOM_FOR + 0x1000 + i * node_size, plane = ROOM_FOR + 0x8000 + i * 0x14;
		if (i >= SPLITS) { *I(n) = -1 - (int)below(3); continue; }
		U(n)[0] = 0, U(n + 0x24)[0] = plane, U(n + 0x28)[0] = ROOM_FOR + 0x1000 + (2 * i + 1) * node_size, U(n + 0x2c)[0] = ROOM_FOR + 0x1000 + (2 * i + 2) * node_size;
		if (below(2)) { uint32_t axis = below(3); for (uint32_t k = 0; k < 3; k++) F(plane)[k] = k == axis; } else direction(plane);
		F(plane)[3] = 0;
		for (int k = 0; k < 3; k++) F(plane)[3] += F(plane)[k] * F(INPUT)[k];
		F(plane)[3] += below(3) ? uniform(-100, 100) : below(2) ? 0 : (float[]){ 8, -8 }[below(2)];
		if (!calm && !below(20)) U(plane)[below(4)] = awkward(any);
	}
}
static void m_leaf(int any)
{
	vectors(3, any), tree(any, 0x30), U(ROOM_FOR)[0xa4 / 4] = ROOM_FOR + 0x1000;
	GIVE(INPUT, ROOM_FOR);
}
static void fat(const char *name, uint32_t world, uint32_t bytes, uint32_t out)
{
	const g32 p = sym(&hw, name) + 0xe;
	U(*U(p + world))[0x128 / 4] = ROOM_FOR, U(ROOM_FOR)[0x8c / 4] = ROOM_FOR + 0x1000;
	U(*U(p + bytes))[0] = 32, memset(G2H(*U(p + out)), 0, 64);
	GIVE(INPUT, ROOM_FOR + 0x1000), watch(*U(p + out), 64);
}
static void m_fat_pvs(int any) { vectors(3, any), tree(any, 0x3c), fat("_SV_AddToFatPVS", 0x133efe, 0x1343ee, 0x1343fa); }
static void m_fat_pas(int any) { vectors(3, any), tree(any, 0x3c), fat("_SV_AddToFatPAS", 0x133dae, 0x1342a6, 0x1342a2); }
static void m_lights(int any)
{
	const g32 p = sym(&hw, "_CL_DecayLights") + 0xa, now = *U(p + 0xee892), lights = *U(p + 0xeeb8a), small_lights = *U(p + 0xeeb8e);
	double at = clock_now(any);
	U(*U(p + 0xee896) + 0x3408)[0] = below(20) ? 2 : 1;
	D(now + 0x2af94)[0] = at, D(now + 0x2af9c)[0] = at - (below(4) ? uniform(0, 0.05f) : 0);
	for (uint32_t i = 0; i < 96; i++) {
		g32 l = i < 32 ? lights + 0x28 * i : small_lights + 0x28 * (i - 32);
		U(l)[3] = below(2) ? 0 : number(0, 300, any), F(l)[5] = (float)at + (below(3) ? uniform(-0.1f, 1) : 0), U(l)[6] = below(2) ? 0 : number(0, 8000, any);
	}
	GIVE(0), ngiven = 0;
	watch(lights, 32 * 0x28), watch(small_lights, 64 * 0x28), watch(*U(p + 0xeeeee), 4), watch(*U(p + 0xeefb2), 4);
}
static void m_movevars(int any)
{
	static const uint32_t cvars[] = { 0x13c972, 0x13c976, 0x13c97a, 0x13c97e, 0x13c982, 0x13c986, 0x13c98a, 0x13c98e, 0x13c996, 0x13c99a, 0x13c99e, 0x13c9a2, 0x13c9a6, 0x13c9aa, 0x13c9be, 0x13c9c2, 0x13c9c6, 0x13c9ca };
	const g32 p = sym(&hw, "_SV_QueryMovevarsChanged") + 0xe, vars = *U(p + 0x13c746), svs = *U(p + 0x13c5e6), sky = ROOM_FOR + 0x1e0000;
	static const uint8_t of[] = { 0x10, 0x14, 0x2c, 0x20, 0x40, 0x1c, 0x00, 0x08, 0x34, 0x64, 0x68, 0x0c, 0x30, 0x04, 0x18, 0x3c, 0x24, 0x38 };	// their places in movevars_t
	strcpy(G2H(sky), "desert"), U(*U(p + 0x13c6b6))[1] = sky, F(vars)[0x28 / 4] = 1;
	for (uint32_t i = 0; i < 18; i++) {
		U(*U(p + cvars[i]))[3] = of[i] == 0x40 ? bits((float)below(3)) : calm || below(9) ? bits((float)below(1000) / 4) : awkward(any);
		if (of[i] == 0x40) I(vars)[of[i] / 4] = (int)F(*U(p + cvars[i]))[3]; else U(vars)[of[i] / 4] = U(*U(p + cvars[i]))[3];
	}
	for (int i = 0; i < 6; i++) U(vars)[0x6c / 4 + i] = U(p + 0x14753e + 0x14 * (uint32_t)i)[0] = number(-1, 1, any);
	if (!below(2)) U(vars)[below(0x21)] ^= 1u << below(32);
	strcpy(G2H(vars + 0x44), below(5) ? "desert" : "space");
	U(svs)[1] = CLIENTS, U(svs)[2] = 3;
	for (uint32_t i = 0; i < 3; i++) U(CLIENTS + i * PLAYER)[0] = below(2), U(CLIENTS + i * PLAYER)[0x2438 / 4] = !below(4);
	GIVE(0), ngiven = 0;
	watch(vars, 0x84);
}
static void m_full_pack(int any)		// (state, e, ent, host, hostflags, player, pSet)
{
	enum { GLOBALS = ROOM_FOR + 0x3000, STRINGS = ROOM_FOR + 0x3400 };
	const g32 p = sym(&cs, "__Z13AddToFullPackP14entity_state_siP7edict_sS2_iiPh") + 0xe, engfuncs = *U(p + 0x10c0da);
	edicts(any);
	*U(*U(p + 0x10c0e2)) = GLOBALS, F(GLOBALS)[0] = below(8) ? uniform(0, 3000) : below(2) ? 0 : F(GLOBALS)[0], U(GLOBALS)[0x98 / 4] = STRINGS, U(GLOBALS)[0x90 / 4] = 32;
	strcpy(G2H(STRINGS + 16), "models/player.mdl");
	U(engfuncs)[0x11c / 4] = host_number, U(engfuncs)[0x1f8 / 4] = host_yes_or_no, U(engfuncs)[0xc / 4] = host_number;
	g32 e = EDICTS + below(3) * EDICT, viewer = EDICTS + below(3) * EDICT;
	U(viewer)[4] = below(2), U(viewer)[5] = below(6);
	for (uint32_t i = 0; i < 48; i++) *(uint16_t *)G2H(viewer + 0x18 + 2 * i) = (uint16_t)below(3);
	U(e)[0x198 / 4] = below(3) ? 0 : below(256), U(e)[0x134 / 4] = below(20) != 0, U(e)[0x138 / 4] = below(20) ? 16 : 0, U(e)[0x140 / 4] = 16;
	U(e)[0x224 / 4] = below(2) ? 0 : rnd(), U(e)[0x214 / 4] = below(2) * e, U(e)[0x218 / 4] = below(2) * viewer, U(e)[0x2c0 / 4] = below(4), U(viewer)[0x2c0 / 4] = below(4);
	U(e)[0x7c / 4] = below(4) ? INPUT + 0x200 : 0, *U(INPUT + 0x200) = h_methods;
	if (below(2)) F(e)[0x1b4 / 4] = below(2) ? 0 : (float)below(256) / 60;
	GIVE(ROOM_FOR, below(900), e, viewer, below(4), below(2), INPUT + 0x300);
	watch(ROOM_FOR, 0x154), watch(p + 0x125a12, 32 * 0x15f8);
}
static void m_collision_box(int any)		// entvars_t in %ecx
{
	fill_with(EDICTS, EDICT, movement_field, any);
	U(EDICTS + 0x80)[0x10c / 4] = below(4) ? 4 : 2;
	if (!below(3)) for (int k = 0; k < 3; k++) U(EDICTS + 0x80 + 0x50)[k] = below(9) ? 0 : 0x80000000;
	*U(THUNKS + 0x88) = EDICTS + 0x80;
	GIVE(0), ngiven = 0;
	watch(EDICTS, EDICT);
}

// Network deltas: field types byte, short, float, integer, angle, time (1/100 s), time (big), string
enum { DELTA_FIELDS = 40, DELTA_SIZE = 0x300 };
static const uint32_t delta_types[] = { 1, 2, 4, 8, 0x10, 0x20, 0x40, 0x80 };
static void delta(int any)
{
	enum { DELTA = ROOM_FOR + 0x4000, FIELDS = ROOM_FOR + 0x4100 };
	uint32_t n = 1 + below(DELTA_FIELDS);
	U(DELTA)[1] = n, U(DELTA)[0x28 / 4] = below(2) ? h_methods_first : 0, U(DELTA)[0x2c / 4] = FIELDS;
	fill_with(ROOM_FOR, DELTA_SIZE, field, any), fill_with(ROOM_FOR + 0x1000, DELTA_SIZE, field, any);
	for (uint32_t i = 0; i < n; i++) {
		g32 f = FIELDS + i * 0x44;
		static const float scales[] = { 1, 1, 8, 128, 0.125f, 100, 0.1f, 1.0001f, 0.9999f, 32 };
		U(f)[0] = delta_types[below(8)] | (below(2) << 31), U(f)[0x24 / 4] = i * 0x10, U(f)[0x2c / 4] = 1 + below(24), U(f)[0x38 / 4] = below(2) << 1, U(f)[0x40 / 4] = 0;
		F(f)[0x30 / 4] = scales[below(10)], F(f)[0x34 / 4] = scales[below(10)];
		if (!calm && !below(20)) U(f)[0x30 / 4 + below(2)] = awkward(any);
		if ((U(f)[0] & 0x7fffffff) == 0x80 || !below(3)) for (int k = 0; k < 2; k++) strcpy(G2H(ROOM_FOR + (g32)k * 0x1000 + i * 0x10), (const char *[]){ "", "player", "Player", "models/p_ak" }[below(4)]);
		else if (!below(2)) U(ROOM_FOR + 0x1000)[i * 4] = below(2) ? U(ROOM_FOR)[i * 4] : U(ROOM_FOR)[i * 4] + below(9) - 4;
	}
	watch(FIELDS, n * 0x44), watch(ROOM_FOR + 0x1000, DELTA_SIZE), watch(ROOM_FOR, DELTA_SIZE);
	GIVE(ROOM_FOR, ROOM_FOR + 0x1000, DELTA, below(8) ? DELTA_SIZE : below(DELTA_SIZE));
}
static void m_mark(int any) { delta(any); }
static void m_parse(int any) { delta(any), D(*U(sym(&hw, "_DELTA_ParseDelta") + 0x11 + 0x1775cb) + 0x2af84)[0] = clock_now(any); }

static void m_sprite(int any)		// (sprite, red, green, blue)
{
	const g32 p = sym(&hw, "_SPR_Set") + 0xd;
	(void)any;
	U(*U(p + 0x1004d3))[4] = host_colours, *U(p + 0x1a6787) = 1, *U(p + 0x1a6783) = ROOM_FOR;
	for (uint32_t i = 0; i < 256; i++) U(ROOM_FOR)[3 * i] = ROOM_FOR + 0x1000 + 0x10 * below(16);
	for (uint32_t i = 0; i < 256; i++) U(ROOM_FOR + 0x1184)[i] = below(5) ? ROOM_FOR + 0x2000 : 0;
	U(*U(p + 0x10080f))[0] = host_gl[4];
	GIVE(below(20) ? 1 + below(255) : rnd(), below(9) ? below(256) : rnd(), below(9) ? below(256) : rnd(), below(9) ? below(256) : rnd());
	watch(p + 0x1a678b, 4);
}
static void m_blend(int any)		// (x, y, width, height, red, green, blue, alpha)
{
	const g32 p = sym(&hw, "_Draw_FillRGBABlend") + 0xe;
	static const struct { uint32_t at; int words; } gl[] = { { 0xdc99e, 1 }, { 0xdc9a2, 1 }, { 0xdc9be, 3 }, { 0xdc98a, 2 }, { 0xdc98e, 4 }, { 0xdc986, 1 }, { 0xdceca, 2 }, { 0xdc9a6, 0 }, { 0xdcea2, 3 } };
	(void)any;
	for (int i = 0; i < 9; i++) U(*U(p + gl[i].at))[0] = host_gl[gl[i].words];
	U(*U(p + 0xdc652))[0x2c / 4] = host_colours;
	for (int i = 0; i < 8; i++) given[i] = below(9) ? below(i < 4 ? 2000 : 256) : rnd();
	ngiven = 8;
}
static void m_spatialize(int any)	// (channel)
{
	enum { ENTITIES = ROOM_FOR + 0x1000, ENTITY = 0xbb8, MODELS = ROOM_FOR + 0x10000 };
	const g32 p = sym(&hw, "_SND_Spatialize") + 0xe, now = *U(p + 0x9b18e);
	fill_with(INPUT, 0x40, movement_field, any);
	U(INPUT)[0x18 / 4] = below(9), U(INPUT)[0x30 / 4] = below(9) ? below(256) : rnd(), F(INPUT)[0x2c / 4] = below(4) ? uniform(0, 0.002f) : F(INPUT)[0x2c / 4];
	U(now + 0x1a34e8)[0] = 1, U(now + 0x1a34f4)[0] = 8, U(now + 0x2ab24)[0] = 77, U(*U(p + 0x9b44a))[0] = ENTITIES;
	for (uint32_t i = 0; i < 8; i++) {
		g32 e = ENTITIES + i * ENTITY, model = MODELS + i * 0x100;
		U(e)[0xb94 / 4] = below(5) ? model : 0, U(e)[0x2bc / 4] = 77 - !below(6), U(model)[0x44 / 4] = below(2) * 3;
		fill_with(e + 0xb48, 12, movement_field, any), fill_with(model + 0x54, 24, movement_field, any);
	}
	fill_with(*U(p + 0x9c832), 12, movement_field, any), direction(*U(p + 0x9c836));
	*U(p + 0x715736) = below(8) ? ROOM_FOR : 0, U(ROOM_FOR)[3] = 1 + (below(5) != 0);
	GIVE(INPUT);
}

// Other players: an entity's last 64 places, each with its time
enum { ENTITY = 0xbb8 };
static void places_of(g32 e, double at, int any)
{
	uint32_t newest = below(1000);
	float time = (float)(at - uniform(-0.02f, 0.1f)), step = below(4) ? 0.05f : uniform(0, 0.1f);
	U(e)[0x404 / 4] = newest;
	for (uint32_t i = 0; i < 64; i++) {
		g32 h = e + 0x408 + 28 * (newest - i & 63);
		U(h)[0] = calm || below(30) ? bits(time) : below(3) ? 0 : awkward(any);
		if (calm || below(12)) time -= step;
		for (int k = 1; k < 4; k++) U(h)[k] = number(-4096, 4096, any);
		for (int k = 4; k < 7; k++) U(h)[k] = number(-540, 540, any);
	}
}
static void m_interpolate(int any)	// (from, to, out, how far)
{
	for (int i = 0; i < 6; i++) U(INPUT)[i] = number(-540, 540, any);
	GIVE(INPUT, INPUT + 16, INPUT + 48, number(0, 1, any));
}
static void m_pure_origin(int any)	// (entity, time, origin, angles)
{
	double at = clock_now(any);
	places_of(ROOM_FOR, at, any);
	GIVE(ROOM_FOR, below(9) ? bits((float)at - uniform(0, 0.3f)) : U(ROOM_FOR)[0x408 / 4 + 7 * below(64)], INPUT, INPUT + 16);
	watch(ROOM_FOR, ENTITY);
}
static void player_time(double at, int any)
{
	const g32 p = sym(&hw, "_CL_ComputePlayerOrigin") + 0xd;
	D(*U(p + 0xfb08f) + 0x2af94)[0] = at, U(p + 0x106b1f)[0] = below(3) ? bits(0.1f) : number(0, 0.2f, any);
}
static void m_player_origin(int any)	// (entity)
{
	double at = clock_now(any);
	player_time(at, any), places_of(ROOM_FOR, at, any);
	U(*U(sym(&hw, "_CL_ComputePlayerOrigin") + 0xd + 0xfb08f) + 0x19bca8)[0] = 3;
	U(ROOM_FOR)[0] = below(9) ? 1 : 4, U(ROOM_FOR)[1] = below(9) != 0;
	GIVE(ROOM_FOR);
	watch(ROOM_FOR, ENTITY);
}
static void m_link_players(int any)
{
	enum { ENTITIES = ROOM_FOR + 0x40000, PARSE_NUMBER = 77 };
	const g32 p = sym(&hw, "_CL_LinkPlayers") + 0xe, now = *U(p + 0x101e4e);
	uint32_t parse = below(64);
	double at = clock_now(any);
	player_time(at, any);
	U(now + 0x2ab28)[0] = parse, U(now + 0x2ab24)[0] = PARSE_NUMBER, U(now + 0x19bca8)[0] = below(32), U(now + 0x1a34e8)[0] = 1 + below(33);
	for (int k = 0; k < 3; k++) U(now + 0x2ac08)[k] = number(-4096, 4096, any);
	U(*U(p + 0x10247e))[3] = below(2) ? 0 : below(3) ? bits(1) : awkward(any);
	*U(*U(p + 0x10248a)) = below(20) ? 10 : 512, *U(*U(p + 0x10210a)) = ENTITIES;
	U(*U(p + 0x102496) + 0x100)[0] = host_light;
	for (uint32_t i = 0; i < 32; i++) {
		g32 state = now + parse * 0x42b8 + 0x2afbc + i * 0x154, e = ENTITIES + (i + 1) * ENTITY;
		fill_with(state, 0x154, movement_field, any);
		U(state)[3] = PARSE_NUMBER - !below(5), U(state)[0x28 / 4] = below(6), B(state)[0x3c] &= below(5) ? 0x7f : 0xff;
		fill_with(e, 0x404, movement_field, any), fill_with(e + 0xb18, 0xa0, movement_field, any), places_of(e, at, any);
		U(e)[0] = below(9) ? i + 1 : below(40), U(e)[1] = below(9) != 0, U(e)[0x2ec / 4] = below(3) ? 0 : below(256);
		if (below(3)) for (int k = 0; k < 3; k++) F(e + 0x2c0)[k] = F(e + 0x16c)[k] + uniform(-70, 70);
	}
	GIVE(0), ngiven = 0;
	watch(ENTITIES, 33 * ENTITY), watch(LIGHT, 0x28);
}
// Everything else: entities, their models, and what the server last said of them
enum { ENTITIES = ROOM_FOR + 0x40000, ENTITIES_COUNT = 24, MODELS = ROOM_FOR + 0x20000, MODELS_COUNT = 12, STATES = ROOM_FOR + 0x30000, STATE_BYTES = 0x154 };
static g32 the_client(void) { return *U(sym(&hw, "_CL_InterpolateModel") + 0xe + 0x1042fe); }
static void some_models(int any)
{
	for (uint32_t i = 0; i < MODELS_COUNT; i++) {
		g32 m = MODELS + i * 0x200;
		fill_with(m, 0x200, movement_field, any);
		strcpy(G2H(m), i % 3 ? "models/w_ak47.mdl" : "*12");
		U(m)[0x40 / 4] = 0, U(m)[0x44 / 4] = i < 4 ? 1 : i % 3 ? 3 : 0, U(m)[0x50 / 4] = below(3) ? 0 : 1u << below(9), U(m)[0x100 / 4] = below(3) == 0;
		U(the_client() + 0x19ccac)[i + 1] = m;
	}
	U(the_client() + 0x19ccac)[0] = U(the_client() + 0x19ccac)[MODELS_COUNT + 1] = 0;
}
static void a_state(g32 at, uint32_t number, uint32_t model, int any)		// entity_state_t
{
	fill_with(at, STATE_BYTES, movement_field, any);
	U(at)[0] = 1, U(at)[1] = number, U(at)[0x28 / 4] = model, U(at)[0x3c / 4] = below(3) ? 0 : 1u << below(8);
	for (int k = 3; k < 9; k++) if (below(4)) U(at)[4 + k - 3] = bits(k < 6 ? uniform(-4096, 4096) : uniform(-540, 540));
	U(at)[0x38 / 4] = below(3) ? below(3) : below(2) ? 0xfff0 : below(6) << 16, U(at)[0x44 / 4] = below(3) ? 0 : 1;
	if (below(3)) for (int k = 0; k < 6; k++) F(at)[0x7c / 4 + k] = below(2) ? (float)((int)below(33) - 16) : k < 3 ? F(at)[0x7c / 4 + k] : F(at)[0x7c / 4 + k - 3];
	if (!below(9)) U(at)[0x90 / 4] = bits(1), U(at)[0x84 / 4] = 0;
	U(at)[0x58 / 4] = below(3) ? below(6) : below(14);			// movetype
}
static void an_entity(g32 e, uint32_t number, double at, int any)
{
	fill_with(e, ENTITY, movement_field, any), places_of(e, at, any);
	a_state(e + 0x2b0, number, below(MODELS_COUNT) + 1, any);
	U(e)[0] = number, U(e)[1] = below(2), U(e)[0xb94 / 4] = below(12) ? MODELS + below(MODELS_COUNT) * 0x200 : 0;
	if (below(3)) memcpy(G2H(e + 0x15c), G2H(e + 0x2b0), STATE_BYTES);		// the last but one
	if (below(3)) F(e)[0x30c / 4] = (float)at - uniform(-0.05f, 0.2f);
	if (below(2)) U(e)[0x1b8 / 4] = U(e)[0x30c / 4];
	if (!below(3)) for (uint32_t k = 0; k < 3; k++) F(e + 0x2c0)[k] = F(e + 0x16c)[k] + uniform(-70, 70);
	if (below(4)) U(e)[0x3ac / 4] = 0;						// moves by itself from start to impact
	else F(e)[0x3ac / 4] = (float)at - uniform(-0.2f, 2);
	F(e)[0x3b0 / 4] = below(3) ? (float)at + uniform(-0.5f, 2) : 0;
	F(e)[0xb44 / 4] = below(4) ? (float)at + uniform(-0.3f, 0.3f) : F(e)[0xb44 / 4];
}
static double some_time(int any)
{
	const g32 p = sym(&hw, "_CL_InterpolateModel") + 0xe, now = the_client();
	double at = clock_now(any);
	D(now + 0x2af94)[0] = D(now + 0x2af84)[0] = at;
	U(*U(p + 0x10494a))[3] = below(3) ? bits(0.1f) : number(0, 0.2f, any), U(*U(p + 0x104956))[3] = below(3) ? bits(1) : 0;
	U(*U(p + 0x104302) + 0x4064)[0] = !below(20), U(now + 0x1a34e0)[0] = 1 + below(3), U(now + 0x2af68)[0] = !below(5), U(now + 0x2af64)[0] = 9 + below(3);
	return at;
}
static void one_entity(int any)
{
	double at = some_time(any);
	some_models(any), an_entity(ENTITIES, below(4) ? 9 + below(3) : 1, at, any);
	GIVE(ENTITIES), watch(ENTITIES, ENTITY);
}
static void effects(void)
{
	g32 table = *U(sym(&hw, "_CL_LinkPacketEntities") + 0xe + 0x102d06);
	U(table + 0x24)[0] = U(table + 0x74)[0] = host_gl[1], U(table + 0x78)[0] = host_trail, U(table + 0x100)[0] = host_light;
	watch(LIGHT, 0x28);
}
static void m_model_effects(int any)		// (number, entity, model)
{
	one_entity(any), effects();
	if (!U(ENTITIES)[0xb94 / 4]) U(ENTITIES)[0xb94 / 4] = MODELS;
	GIVE(U(ENTITIES)[0], ENTITIES, below(20) ? U(ENTITIES)[0xb94 / 4] : 0);
}
static void seen_from(int any)		// a tree of the leaves that can be seen, under the world
{
	const g32 world = ROOM_FOR, frame = *U(sym(&hw, "_PVSNode") + 0xe + 0x1589ee);
	vectors(3, 0), tree(any, 0x3c);
	U(frame)[0] = 7, U(world)[0xa4 / 4] = ROOM_FOR + 0x1000, U(the_client() + 0x1a34ec)[0] = world, strcpy(G2H(world), "maps/fy.bsp");
	for (uint32_t i = 0; i < 127; i++) {
		U(ROOM_FOR + 0x1000 + i * 0x3c)[1] = below(12) ? 7 : 6;
		if (i < 63) B(ROOM_FOR + 0x8000 + i * 0x14)[16] = F(ROOM_FOR + 0x8000 + i * 0x14)[0] == 1 ? 0 : F(ROOM_FOR + 0x8000 + i * 0x14)[1] == 1 ? 1 : F(ROOM_FOR + 0x8000 + i * 0x14)[2] == 1 ? 2 : 3, B(ROOM_FOR + 0x8000 + i * 0x14)[17] = (uint8_t)below(8);
	}
}
static void m_add_visible(int any)
{
	seen_from(any), one_entity(any);
	if (below(6)) for (int k = 0; k < 3; k++) F(ENTITIES + 0xb48)[k] = F(INPUT)[k] + uniform(-60, 60);
	for (uint32_t i = 0; i < MODELS_COUNT; i++) for (int k = 0; k < 3; k++) if (calm || below(9)) F(MODELS + i * 0x200 + 0x54)[k] = uniform(-40, 0), F(MODELS + i * 0x200 + 0x60)[k] = uniform(0, 40);
}
static uint32_t the_packet(int any)		// what the server sent; returns how many entities
{
	const g32 now = the_client();
	uint32_t parse = below(64), n = below(20) ? 1 + below(ENTITIES_COUNT - 1) : 0;
	U(now + 0x2ab28)[0] = parse, U(now + parse * 0x42b8 + 0x2f220)[0] = n, U(now + parse * 0x42b8 + 0x2f244)[0] = STATES;
	for (uint32_t i = 0; i < n; i++) a_state(STATES + i * STATE_BYTES, i + 1, below(9) ? below(MODELS_COUNT) + 1 : 0, any);
	return n;
}
static void m_link_things(int any)
{
	const g32 p = sym(&hw, "_CL_LinkPacketEntities") + 0xe, count = *U(p + 0x102cfa);
	double at = some_time(any);
	some_models(any), effects();
	uint32_t n = the_packet(any);
	U(*U(p + 0x10297a))[0] = ENTITIES, U(*U(p + 0x1026d2))[0] = !below(4), U(*U(p + 0x1026d6))[0] = !below(4), U(*U(p + 0x1026c2) + 8)[0] = 1 + below(2), U(count)[0] = below(20) ? below(500) : 512;
	for (uint32_t i = 0; i < n; i++) {
		g32 e = ENTITIES + (i + 1) * ENTITY, state = STATES + i * STATE_BYTES, model = U(state)[0x28 / 4];
		an_entity(e, i + 1, at, any);
		if (model && U(e)[0xb94 / 4]) U(e)[0xb94 / 4] = MODELS + (model - 1) * 0x200;
		if (model && model < 5 && !below(2)) U(state)[0] = 2;		// a beam or the like, which only a sprite can be
		if (below(3)) for (int k = 0; k < 3; k++) U(state + 0x10)[k] = U(e + 0x16c)[k];
		if (below(3)) U(state)[0x5c / 4] = below(2) ? bits((float)at - uniform(-0.05f, 0.2f)) : U(e)[0x1b8 / 4];
		if (below(4)) U(state)[0xfc / 4] = 0;
		F(state)[0x100 / 4] = below(3) ? 0 : (float)at + uniform(-0.5f, 2);
	}
	GIVE(0), ngiven = 0;
	watch(ENTITIES, (n + 1) * ENTITY);
}
static void m_solid_things(int any)
{
	const g32 p = sym(&hw, "_CL_SetSolidEntities") + 0xe, now = the_client(), move = *U(p + 0x101746);
	some_time(any), seen_from(any), some_models(any);
	uint32_t n = the_packet(any);
	for (int k = 0; k < 3; k++) U(*U(p + 0x1017aa))[k] = number(-32, 0, any);
	U(now + 0x19bca8)[0] = below(8);
	for (uint32_t i = 0; i < n; i++) if (below(3)) U(STATES + i * STATE_BYTES)[0x98 / 4] = below(12);
	memset(G2H(move + 0x24c), 0, 0x50000 - 0x2ce00 + 0x100);
	GIVE(0), ngiven = 0;
	watch(move + 0x24c, 0x24754 - 0x24c + 4 + 30 * 0xe0), watch(move + 0x20f50, 4 + 30 * 0xe0);
}
// (origin, direction, color, speed): takes a hundred particles from the free ones, and more for a fast stream
static void m_blood(int any)
{
	enum { PARTICLE = 0x40, NEXT = 0x10 };
	const g32 p = sym(&hw, "_R_BloodStream") + 0x11, unused = *U(p + 0xa762b), used = *U(p + 0xa7607), now = *U(p + 0xa6fdb);
	const uint32_t n = calm || below(3) ? 500 : below(300);
	vectors(6, any);
	for (uint32_t i = 0; i < n; i++) U(ROOM_FOR + i * PARTICLE)[NEXT / 4] = i + 1 < n ? ROOM_FOR + (i + 1) * PARTICLE : 0;
	U(unused)[0] = n ? ROOM_FOR : 0, U(used)[0] = 0;
	D(now + 0x2af94)[0] = clock_now(any);
	GIVE(INPUT, INPUT + 12, below(256), calm ? 200 : below(8) ? below(400) : (uint32_t)-(int)below(50));
	watch(ROOM_FOR, 500 * PARTICLE), watch(unused, 4), watch(used, 4);
}
static void m_transform(int any) { vectors(15, any), GIVE(INPUT, INPUT + 12, INPUT + 80); }

static struct trial { const char *name; int library, returns, stands; void (*setup)(int any); unsigned hits; } trials[] = {
#define MOVEMENT(lib) \
	{ "_Length", lib, REAL, ANY, m_length, 0 }, { "_VectorScale", lib, VOID, ANY, m_scale, 0 }, { "_VectorMA", lib, VOID, ANY, m_ma, 0 }, { "_VectorNormalize", lib, REAL, ANY, m_length, 0 }, \
	{ "_AngleVectors", lib, VOID, FINITE, m_angles, 0 }, { "_PM_PlayStepSound", lib, VOID, ANY, m_step_sound, 0 }, { "_PM_CatagorizeTextureType", lib, VOID, FINITE, m_none, 0 }, \
	{ "_PM_UpdateStepSound", lib, VOID, FINITE, m_none, 0 }, { "_PM_AddToTouched", lib, NUMBER, ANY, m_touched, 0 }, { "_PM_CheckVelocity", lib, VOID, ANY, m_none, 0 }, \
	{ "_PM_ClipVelocity", lib, NUMBER, ANY, m_clip, 0 }, { "_PM_AddCorrectGravity", lib, VOID, ANY, m_none, 0 }, { "_PM_FixupGravityVelocity", lib, VOID, ANY, m_none, 0 }, \
	{ "_PM_FlyMove", lib, NUMBER, FINITE, m_none, 0 }, { "_PM_Accelerate", lib, VOID, ANY, m_accelerate, 0 }, { "_PM_WalkMove", lib, VOID, FINITE, m_none, 0 }, \
	{ "_PM_Friction", lib, VOID, FINITE, m_none, 0 }, { "_PM_AirAccelerate", lib, VOID, ANY, m_accelerate, 0 }, { "_PM_WaterMove", lib, VOID, FINITE, m_none, 0 }, \
	{ "_PM_AirMove", lib, VOID, FINITE, m_none, 0 }, { "_PM_CheckWater", lib, NUMBER, FINITE, m_none, 0 }, { "_PM_CatagorizePosition", lib, VOID, FINITE, m_none, 0 }, \
	{ "_PM_GetRandomStuckOffsets", lib, VOID, ANY, m_stuck_offsets, 0 }, { "_PM_CheckStuck", lib, NUMBER, FINITE, m_stuck, 0 }, { "_PM_SpectatorMove", lib, VOID, FINITE, m_spectator, 0 }, \
	{ "_PM_SplineFraction", lib, REAL, ANY, m_two, 0 }, { "_PM_SimpleSpline", lib, REAL, ANY, m_two, 0 }, { "_PM_FixPlayerCrouchStuck", lib, VOID, FINITE, m_direction, 0 }, \
	{ "_PM_Duck", lib, VOID, FINITE, m_none, 0 }, { "_PM_LadderMove", lib, VOID, FINITE, m_ladder, 0 }, { "_PM_Ladder", lib, NUMBER, FINITE, m_ladder, 0 }, { "_PM_WaterJump", lib, VOID, ANY, m_none, 0 }, \
	{ "_PM_AddGravity", lib, VOID, ANY, m_none, 0 }, { "_PM_PushEntity", lib, NUMBER, FINITE, m_push, 0 }, { "_PM_Physics_Toss", lib, VOID, FINITE, m_none, 0 }, { "_PM_NoClip", lib, VOID, ANY, m_none, 0 }, \
	{ "_PM_PreventMegaBunnyJumping", lib, VOID, ANY, m_none, 0 }, { "_PM_Jump", lib, VOID, FINITE, m_none, 0 }, { "_PM_CheckWaterJump", lib, VOID, FINITE, m_none, 0 }, \
	{ "_PM_CheckFalling", lib, VOID, FINITE, m_none, 0 }, { "_PM_CalcRoll", lib, REAL, ANY, m_roll, 0 }, { "_PM_DropPunchAngle", lib, VOID, ANY, m_punch, 0 }, \
	{ "_PM_CheckParamters", lib, VOID, FINITE, m_none, 0 }, { "_PM_ReduceTimers", lib, VOID, ANY, m_none, 0 }, { "_PM_PlayerMove", lib, VOID, FINITE, m_none, 0 }
	MOVEMENT(1),
	MOVEMENT(2),
	{ "__PM_PlayerTrace", 0, VOID, FINITE, m_trace, 0 },
	{ "__PM_TestPlayerPosition", 0, NUMBER, FINITE, m_position, 0 },
	{ "__Z20HUD_WeaponsPostThinkP13local_state_sS0_P9usercmd_sdj", 1, VOID, ANY, m_weapons, 0 },
	{ "_SV_Physics", 0, VOID, ANY, m_physics, 0 }, { "_SV_Physics_Pusher", 0, VOID, ANY, m_pusher, 0 }, { "_SV_SetupMove", 0, VOID, ANY, m_setup_move, 0 },
	{ "_CL_RunUsercmd", 0, VOID, ANY, m_run_cmd, 0 }, { "_CL_PredictMove", 0, VOID, ANY, m_predict, 0 },
	{ "_SV_AddToFatPVS", 0, VOID, ANY, m_fat_pvs, 0 }, { "_SV_AddToFatPAS", 0, VOID, ANY, m_fat_pas, 0 }, { "_Mod_PointInLeaf", 0, NUMBER, ANY, m_leaf, 0 },
	{ "_DELTA_MarkSendFields", 0, VOID, ANY, m_mark, 0 }, { "_DELTA_ParseDelta", 0, NUMBER, ANY, m_parse, 0 }, { "_SPR_Set", 0, VOID, ANY, m_sprite, 0 }, { "_R_BloodStream", 0, VOID, ANY, m_blood, 0 }, { "_VectorScale", 0, VOID, ANY, m_scale, 0 }, { "_Draw_FillRGBABlend", 0, VOID, ANY, m_blend, 0 },
	{ "_SND_Spatialize", 0, VOID, ANY, m_spatialize, 0 }, { "_CL_DecayLights", 0, VOID, ANY, m_lights, 0 }, { "_SV_QueryMovevarsChanged", 0, VOID, ANY, m_movevars, 0 },
	{ "_Length", 0, REAL, ANY, m_length, 0 }, { "_VectorNormalize", 0, REAL, ANY, m_length, 0 }, { "_InterpolateAngles", 0, VOID, ANY, m_interpolate, 0 }, { "_CL_PureOrigin", 0, VOID, ANY, m_pure_origin, 0 },
	{ "_CL_ComputePlayerOrigin", 0, VOID, ANY, m_player_origin, 0 }, { "_CL_LinkPlayers", 0, VOID, ANY, m_link_players, 0 },
	{ "_CL_InterpolateModel", 0, NUMBER, ANY, one_entity, 0 },
	{ "_CL_ParametricMove", 0, NUMBER, ANY, one_entity, 0 }, { "_CL_UpdatePositions", 0, VOID, ANY, one_entity, 0 }, { "_R_UpdateLatchedVars", 0, VOID, ANY, one_entity, 0 },
	{ "_CL_ProcessEntityUpdate", 0, VOID, ANY, one_entity, 0 }, { "_CL_AddModelEffects", 0, VOID, ANY, m_model_effects, 0 },
	{ "_CL_AddVisibleEntity", 0, NUMBER, ANY, m_add_visible, 0 }, { "_CL_LinkPacketEntities", 0, VOID, ANY, m_link_things, 0 },
	 { "_CL_SetSolidEntities", 0, VOID, ANY, m_solid_things, 0 },
	{ "__Z6LengthPKf", 1, REAL, ANY, m_length, 0 }, { "__Z15VectorTransformPKfPA4_fPf", 1, VOID, ANY, m_transform, 0 },
	{ "__Z13AddToFullPackP14entity_state_siP7edict_sS2_iiPh", 2, NUMBER, ANY, m_full_pack, 0 }, { "__ZL21SetObjectCollisionBoxP9entvars_s", 2, VOID, ANY, m_collision_box, 0 },
};
enum { TRIALS = sizeof trials / sizeof *trials };

static uint64_t try_one(const struct trial *t, g32 fn, uint64_t seed)
{
	rng = seed;
	memset(G2H(INPUT), 0, WRITTEN), memset(G2H(LOG), 0, LOG_SIZE + 64);
	U(RESULT)[0] = U(RESULT)[1] = U(RESULT)[2] = 0;
	ngiven = 0, nwatched = 0, chance = seed;
	t->setup(t->stands == ANY);
	uint32_t r = call(fn, t->returns == REAL, ngiven, given);
	uint64_t h = hash(hash(small_state(t->returns == NUMBER ? r : 0), G2H(INPUT), WRITTEN), G2H(RESULT), 32);
	for (int i = 0; i < nwatched; i++) h = hash(h, G2H(watched[i].at), watched[i].size);
	return h;
}
// ns for a call on ordinary input, less what calling anything costs
static double cost_of(const struct trial *t, g32 fn, int rounds)
{
	double sum[2] = { 0 };
	calm = 1;
	enum { INPUTS = 64 };
	for (int i = 0; i < INPUTS; i++) {
		uint64_t best[2] = { ~0ull, ~0ull };
		for (int k = 0; k < rounds; k++)
			for (int empty = 0; empty < 2; empty++) {
				rng = (uint64_t)(i + 1) * 0x9e3779b97f4a7c15u, ngiven = 0, nwatched = 0, chance = rng;
				t->setup(0);
				*U(THUNKS + 0x84) = empty ? THUNK_CODE + 0x40 + 2 * (t->returns == REAL) : fn;
				uint64_t from = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
				run(thunks[t->returns == REAL], ngiven, given, NULL);
				uint64_t ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - from;
				if (ns < best[empty]) best[empty] = ns;
			}
		sum[0] += (double)best[0], sum[1] += (double)best[1];
	}
	calm = 0;
	return (sum[0] - sum[1]) / INPUTS;
}

// ---- which code is in place ----
static void keep_text(int k) { for (int i = 0; i < LIBRARIES; i++) texts[k][i] = malloc(text_sizes[i]), memcpy(texts[k][i], G2H(libraries[i]->base), text_sizes[i]); }
static void set_text(int k) { for (int i = 0; i < LIBRARIES; i++) memcpy(G2H(libraries[i]->base), texts[k][i], text_sizes[i]); }
static void first_data(void)
{
	for (int i = 0; i < LIBRARIES; i++) memcpy(G2H(datas[i].at), datas[i].first, datas[i].size);
	memset(G2H(SPACE), 0, SPACE_SIZE);
}
static uint64_t everything(void)
{
	uint64_t h = hash(1, G2H(SPACE), SPACE_SIZE);
	for (int i = 0; i < LIBRARIES; i++) h = hash(h, G2H(datas[i].at), datas[i].size);
	return h;
}

static void differences(const uint8_t *want)
{
	int shown = 0;
	for (uint32_t i = 0; i < SPACE_SIZE && shown < 12; i += 4)
		if (memcmp(want + i, B(SPACE) + i, 4)) {
			uint32_t v, w = U(SPACE)[i / 4];
			memcpy(&v, want + i, 4);
			int in_move = SPACE + i >= MOVE && SPACE + i < MOVE + MOVE_SIZE;
			printf("    %s+%#x: %08x (%g), not %08x (%g)\n", in_move ? "playermove" : "memory", in_move ? SPACE + i - MOVE : i, w, (double)*(float *)&w, v, (double)*(float *)&v), shown++;
		}
}
static uint8_t *before;
static void explain_series(int pass, unsigned s, unsigned commands, int m)
{
	uint64_t *out = calloc(commands + 1, 8);
	set_text(0), first_data(), series(s, commands, m, out), memcpy(before, G2H(SPACE), SPACE_SIZE);
	set_text(pass), first_data(), series(s, commands, m, out), differences(before);
	free(out);
}

// ---- a broken copy ----
// n < 0: takes the margin from the checks. This comes after the patch.
static int no_margin(void)
{
	// the constants page: one, then the margins 2^-52, 2^-51 and 3 * 2^-52
	for (g32 a = RING; a < ring; a += 4096)
		if (D(a)[2] == 1 && D(a)[6] == 0x1p-52 && D(a)[8] == 0x1p-51) { D(a)[6] = D(a)[8] = D(a)[10] = 0; return 1; }
	return 0;
}
// Otherwise the patch copies a function with an addition made a subtraction, or the like, while the original
// stays right.
static struct place { uint8_t *shipped; g32 at; const struct exact_function *f; } places[8000];
static unsigned nplaces;
enum { AS_IS, STOPPED, CHANGED };
static uint32_t instructions(const struct place *p, int how)	// how many can be reached, also with a hlt there; 0 if refused
{
	// in another image, so that no other code leads to this copy
	enum { APART = 0x90000000 };
	int l = 0;
	while (p->at < libraries[l]->base || p->at >= libraries[l]->base + text_sizes[l]) l++;
	uint32_t size = datas[l].at + datas[l].size - libraries[l]->base;
	static int mapped = -1;
	if (mapped != l) mapped = l, map(APART, size), memcpy(G2H(APART), G2H(libraries[l]->base), size);
	const g32 apart = APART + p->f->at, at = apart + (p->at - libraries[l]->base - p->f->at);
	struct x87sse_result t = { 0 };
	memcpy(B(apart), p->shipped - (at - apart), p->f->size);
	if (how == STOPPED) *B(at) = 0xf4;
	if (how == CHANGED) *B(at + 1) ^= 0x20;
	return x87sse_translate_exact(apart, p->f->size, NULL, 0, NULL, &t) ? t.insns : 0;
}
static const struct { const struct exact_function *list; size_t count; } tables[] = {
	{ exact_engine, sizeof exact_engine / sizeof *exact_engine }, { exact_client, sizeof exact_client / sizeof *exact_client }, { exact_server, sizeof exact_server / sizeof *exact_server } };
static int tested(int l, const char *name)		// does it have a trial here?
{
	for (size_t t = 0; t < TRIALS; t++) if (trials[t].library == l && !strcmp(trials[t].name, name)) return 1;
	return 0;
}
static void count_untested(void)
{
	int untested = 0;
	for (int l = 0; l < LIBRARIES; l++) for (size_t i = 0; i < tables[l].count; i++) untested += !tested(l, tables[l].list[i].name);
	printf("%d more copies are only tested one by one, by test-x87-any\n", untested);
}
static const struct place *break_one(long n)
{
	for (int l = 0; l < LIBRARIES; l++)
		for (size_t i = 0; i < tables[l].count; i++) {
			const struct exact_function *f = &tables[l].list[i];
			g32 fn = libraries[l]->base + f->at;
			const uint8_t *shipped = libraries[l]->file + f->at;
			if ((*B(fn) == 0xe9 && !f->over) || !tested(l, f->name)) continue;
			for (uint32_t o = 5; o + 1 < f->size; o++) {
				uint8_t op = shipped[o], reg = shipped[o + 1] >> 3 & 7;
				if ((op == 0xd8 || op == 0xdc || op == 0xde) && (reg == 0 || reg == 1 || reg == 4 || reg == 5) && !memcmp(B(fn + o), shipped + o, 2) && nplaces < sizeof places / sizeof *places)
					places[nplaces++] = (struct place){ libraries[l]->file + f->at + o, fn + o, f };
			}
		}
	if (!nplaces) return NULL;
	for (unsigned i = (unsigned)((uint64_t)n * 0x9e3779b9 % nplaces), tried = 0; tried < nplaces; tried++, i = (i + 1) % nplaces) {
		// An instruction starts there if a hlt cuts the function short; in the middle of one it only changes a number
		struct place *p = &places[i];
		uint32_t all = instructions(p, AS_IS);
		if (instructions(p, STOPPED) >= all || instructions(p, CHANGED) != all) continue;
		p->shipped[1] ^= 0x20, B(p->at)[1] ^= 0x20;
		return p;
	}
	return NULL;
}

static const char *running = NULL;		// NULL: getting ready
static void where(uint64_t ip)
{
	for (int l = 0; l < LIBRARIES; l++) {
		const struct image *img = libraries[l];
		if (ip < img->base || ip >= img->base + text_sizes[l]) continue;
		uint32_t best = 0;
		const char *name = "";
		for (uint32_t i = 0; i < img->nsyms; i++) {
			const struct nlist *n = &img->syms[i];
			if ((n->n_type & N_STAB) || n->n_value > ip - img->base || n->n_value < best) continue;
			best = n->n_value, name = img->names + n->n_un.n_strx;
		}
		fprintf(stderr, " %s+%#llx", name, ip - img->base - best);
	}
}
static void crashed(int sig, siginfo_t *info, void *context)
{
	uint64_t ip = ((ucontext_t *)context)->uc_mcontext->__ss.__rip, sp = ((ucontext_t *)context)->uc_mcontext->__ss.__rsp;
	fprintf(stderr, "%s: signal %d at %#llx, address %p:", running ? running : "start", sig, ip, info->si_addr);
	where(ip);
	if (sp >= STACK && sp < STACK + STACK_SIZE - 256) for (uint32_t i = 0; i < 60; i++) where(U(sp)[i]);
	fputc('\n', stderr);
	_exit(running ? 3 : 2);
}

static int by_size(const void *a, const void *b) { uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b; return (x > y) - (x < y); }

static const char *short_name(const char *name)		// _Z13AddToFullPackP... is AddToFullPack
{
	static char out[64];
	const char *p = name + 1;
	if (p[0] != '_' || p[1] != 'Z') return p;
	while (*p < '0' || *p > '9') p++;
	char *rest;
	int n = (int)strtol(p, &rest, 10);
	snprintf(out, sizeof out, "%.*s", n, rest);
	return out;
}

int main(int argc, char **argv)
{
	if (argc < 2) return 2;
	unsigned scale = argc > 2 && argv[2][0] != '-' ? (unsigned)strtoul(argv[2], NULL, 0) : 100;
	long damage = 0;
	int broken = argc > 3 && !strcmp(argv[argc - 2], "--damage");
	if (broken) damage = strtol(argv[argc - 1], NULL, 0);
	const char *only = getenv("ONLY");		// one function
	setvbuf(stdout, NULL, _IOLBF, 0);
	stack_t alt = { .ss_sp = malloc(1 << 20), .ss_size = 1 << 20 };
	sigaltstack(&alt, NULL);
	struct sigaction act = { .sa_sigaction = crashed, .sa_flags = SA_SIGINFO | SA_ONSTACK };
	for (int i = 0; i < 6; i++) sigaction((int[]){ SIGSEGV, SIGBUS, SIGTRAP, SIGILL, SIGFPE, SIGALRM }[i], &act, NULL);

	start_guest();
	map(RING, RING_SIZE), map(WORLDS, WORLD_SIZE * WORLDS_COUNT), map(SPACE, SPACE_SIZE), map(THUNKS, 0x10000);
	*(uint64_t *)G2H(TRAMPOLINE + (t_dispatch - t_start)) = (uint64_t)(uintptr_t)dispatch;
	memcpy(G2H(IMPORTS), i_sin, (size_t)(i_end - i_sin));
	*U(IMPORTS + 0x8000) = 0x1234abcd;
	memcpy(G2H(THUNK_CODE + 0x40), (uint8_t[]){ 0xc3, 0xc3, 0xd9, 0xee, 0xc3 }, 5);	// ret; and fldz, ret
	make_thunks();
	static const char *const files[] = { "hw.dylib", "cstrike/cl_dlls/client.dylib", "cstrike/dlls/cs.dylib" };
	for (int i = 0; i < LIBRARIES; i++) {
		struct image *img = libraries[i];
		load(img, argv[1], files[i]);
		const struct segment_command *seg = (const void *)(img->file + sizeof(struct mach_header));
		while (seg->cmd != LC_SEGMENT) seg = (const void *)((const uint8_t *)seg + seg->cmdsize);
		text_sizes[i] = seg->vmsize;
		seg = (const void *)((const uint8_t *)seg + seg->cmdsize);
		assert(!strcmp(seg->segname, "__DATA"));
		datas[i] = (struct data){ img->base + seg->vmaddr, seg->vmsize, malloc(seg->vmsize) };
		provide(img, "_memcpy", IMPORTS + (g32)(i_memcpy - i_sin));
		provide(img, "___bzero", host("bzero", h_bzero));
		provide(img, "___tolower", host("tolower", h_tolower));
		provide(img, "_strcpy", host("strcpy", h_strcpy));
		provide(img, "_strcmp", host("strcmp", h_strcmp));
		provide(img, "_strncasecmp", host("strncasecmp", h_strncasecmp));
	}
	set_control_word(0x37f);
	for (uint32_t w = 0; w < WORLDS_COUNT; w++) build_world(w);

	// the engine fills in its functions; those that reach beyond movement are ours
	hw_pmove = sym(&hw, "_pmove");
	*U(hw_pmove) = MOVE;
	run(sym(&hw, "_PM_Init"), 1, (uint32_t[]){ MOVE }, NULL);
	g32 nothing = host("nothing", h_nothing);
	static const uint32_t to_nothing[] = { 0x4f558, 0x4f560, 0x4f564, 0x4f568, 0x4f570, 0x4f5a0, 0x4f5a4, 0x4f5a8, 0x4f5ac };
	for (size_t i = 0; i < sizeof to_nothing / 4; i++) *U(MOVE + to_nothing[i]) = nothing;
	*U(MOVE + 0x4f554) = host("info", h_empty), *U(MOVE + 0x4f56c) = host("time", h_time), *U(MOVE + 0x4f588) = host("long", h_random_long), *U(MOVE + 0x4f58c) = host("float", h_random_float);
	*U(MOVE + 0x4f5b0) = 1, *U(MOVE + 0x4f5b4) = host("sound", h_sound), *U(MOVE + 0x4f5b8) = host("texture", h_texture), *U(MOVE + 0x4f5bc) = host("event", h_event);
	// _PM_LadderMove passes _PM_TraceModel a trace_t it never cleared, and when the ladder is missed goes by what
	// earlier calls left on the stack there. So that is not a result to compare: clear it
	{
		uint8_t clear[] = { 0x8b, 0x54, 0x24, 0x10, 0xc7, 0x42, 0x10, 0, 0, 0x80, 0x3f, 0x31, 0xc0, 0x89, 0x42, 0x20, 0x89, 0x42, 0x24, 0x89, 0x42, 0x28, 0xe9 };	// movl 16(%esp), %edx; fraction = 1; normal = 0; jmp
		g32 at = THUNK_CODE + 0x800;
		memcpy(G2H(at), clear, sizeof clear);
		*U(at + sizeof clear) = *U(MOVE + 0x4f59c) - (at + (uint32_t)sizeof clear + 4), *U(MOVE + 0x4f59c) = at;
	}
	g32 destinations = *U(sym(&hw, "_PM_PointContents") + 0xe + 0x15bd72);
	for (uint32_t i = 0; i < 0x60; i++) U(destinations)[i] = IMPORTS + (g32)(i_ret - i_sin);
	memcpy(functions, G2H(MOVE + SETTINGS_AT), sizeof functions);
	for (int m = 0; m < 2; m++) {
		run(sym(movers[m].img, "_PM_Init"), 1, (uint32_t[]){ MOVE }, NULL);
		mover_fn[m] = sym(movers[m].img, "_PM_Move");
		g32 set = mover_fn[m] + 0xe;
		assert(B(set)[0] == 0x89 && B(set)[1] == 0x86);
		movers[m].pmove = mover_fn[m] + 0xa + *U(set + 2);
	}
	replace_callees();
	g32 limbs = sym(&hw, "_R_StudioHull");
	*B(limbs) = 0xe9, *U(limbs + 1) = host("limbs", h_limbs) - limbs - 5;
	for (int i = 0; i < LIBRARIES; i++) memcpy(datas[i].first, G2H(datas[i].at), datas[i].size);

	enum { LENGTH = 60 };
	unsigned nseries = scale * 6, inputs = scale * 40, bad_series = 0, bad_inputs = 0, moved = 0;
	uint64_t *want = malloc(2 * nseries * (LENGTH + 1) * 8), *got = malloc((LENGTH + 1) * 8), *outcomes = malloc(TRIALS * inputs * 8), end[3] = { 0 };
	double per_move[3][2] = { 0 }, middle_move[3][2] = { 0 }, per_call[3][TRIALS];
	unsigned differ[TRIALS] = { 0 }, first_bad[TRIALS] = { 0 };
	before = malloc(SPACE_SIZE);
	keep_text(0);
	for (int pass = 0; pass < 3; pass++) {
		first_data();
		if (pass == 1) {
			int ok = patch_goldsrc_exact.apply(&hw) == 1 && patch_goldsrc_weapons.apply(&cl) == 1 && patch_goldsrc_move_math.apply(&cl) == 1 && patch_goldsrc_engine_copies.apply(&hw) == 1 && patch_goldsrc_client_copies.apply(&cl) == 1;
			if (!ok) return printf("the other patches did not install\n"), 1;
			keep_text(1);
			if (broken) continue;
		}
		if (pass == 2) {
			const struct place *place = NULL;
			if (broken && damage >= 0 && !(place = break_one(damage))) return printf("nothing to break\n"), 2;
			int ok = patch_goldsrc_x87_exact_engine.apply(&hw) == 1 && patch_goldsrc_x87_exact_client.apply(&cl) == 1 && patch_goldsrc_x87_exact_server.apply(&cs) == 1;
			if (!ok) return printf("the patch did not install\n"), 1;
			if (place) printf("%s with another operation at +%#x (of %u places): ", place->f->name, (place->at & 0xffffff) - place->f->at, nplaces), B(place->at)[1] ^= 0x20;
			keep_text(2);
			if (broken && !place && !no_margin()) return printf("nothing to break\n"), 2;
			if (broken) alarm(300);
		}
		running = "a series", keeping = !pass;
		for (int m = 0; m < 2; m++)
			for (unsigned s = 0; s < nseries; s++) {
				uint64_t *w = want + (size_t)((unsigned)m * nseries + s) * (LENGTH + 1);
				if (only) { if (!pass) series(s, LENGTH, m, got); continue; }
				if (!pass) {
					float x = 0;
					series(s, LENGTH, m, w);
					for (int k = 0; k < 3; k++) x += fabsf(F(MOVE + VELOCITY)[k]);
					moved += x > 0;
					continue;
				}
				series(s, LENGTH, m, got);
				for (unsigned c = 0; c <= LENGTH; c++) if (got[c] != w[c]) {
					if (bad_series++ < 6 && !broken) {
						printf("%s with %s: series %u differs after command %u of %d\n", movers[m].name, pass == 1 ? "the other patches" : "the copies", s, c + (c < LENGTH), LENGTH);
						explain_series(pass, s, c < LENGTH ? c + 1 : LENGTH, m);
					}
					break;
				}
			}
		keeping = 0;
		if (!broken && !only)			// again, now that Rosetta knows the code
			for (int m = 0; m < 2; m++) {
				unsigned n = nseries < 200 ? nseries : 200, count = n * LENGTH;
				uint32_t *best = malloc(count * 4);
				memset(best, 0xff, count * 4);
				for (int k = 0; k < 5; k++) {
					timed = 1, times = best;
					for (unsigned s = 0; s < n; s++) series(s, LENGTH, m, got);
					timed = 0;
				}
				qsort(best, count, 4, by_size);
				for (unsigned i = 0; i < count; i++) per_move[pass][m] += (double)best[i] / count;
				middle_move[pass][m] = best[count / 2];
				free(best);
			}
		first_data();
		for (unsigned t = 0; t < TRIALS; t++) {
			if (only && strcmp(only, trials[t].name)) continue;
			g32 fn = sym(libraries[trials[t].library], trials[t].name);
			running = trials[t].name;
			for (unsigned i = 0; i < inputs; i++) {
				uint64_t h = try_one(&trials[t], fn, (t * 1000003ull + i + 1) * 0x9e3779b97f4a7c15u);
				if (!pass) outcomes[t * inputs + i] = h;
				else if (h != outcomes[t * inputs + i] && differ[t]++ == 0) first_bad[t] = i, bad_inputs++;
			}
		}
		running = NULL, end[pass] = everything();
		if (!broken) for (unsigned t = 0; t < TRIALS; t++) if (!only || !strcmp(only, trials[t].name)) per_call[pass][t] = cost_of(&trials[t], sym(libraries[trials[t].library], trials[t].name), 9);
	}
	count_untested();
	int failed = bad_series || bad_inputs || end[1 + broken] != end[0];
	if (broken) return printf(failed ? "noticed\n" : "not noticed\n"), !failed;

	printf("%-28s %-7s %9s | %8s %8s %8s   ns per call: shipped, other patches, with copies\n", "function", "library", "differ", "shipped", "before", "after");
	for (unsigned t = 0; t < TRIALS; t++) {
		if (only && strcmp(only, trials[t].name)) continue;
		int l = trials[t].library;
		uint32_t at = sym(libraries[l], trials[t].name) - libraries[l]->base;
		int copied = memcmp(texts[1][l] + at, texts[2][l] + at, 5) != 0;
		printf("%-28s %-7s %9u | %8.0f %8.0f %8.0f   %s\n", short_name(trials[t].name), (const char *[]){ "hw", "client", "cs" }[l], differ[t], per_call[0][t], per_call[1][t], per_call[2][t], copied ? "" : "not copied");
		if (differ[t]) {
			uint64_t seed = (t * 1000003ull + first_bad[t] + 1) * 0x9e3779b97f4a7c15u;
			g32 fn = libraries[l]->base + at;
			set_text(0), first_data(), try_one(&trials[t], fn, seed), memcpy(before, G2H(SPACE), SPACE_SIZE);
			set_text(2), first_data(), try_one(&trials[t], fn, seed), printf("  input %u:\n", first_bad[t]), differences(before);
		}
	}
	if (only) return failed;
	for (int m = 0; m < 2; m++) printf("PM_Move of %s, mean (median): %.0f (%.0f) ns as shipped, %.0f (%.0f) with the other patches, %.0f (%.0f) with the copies\n", movers[m].name, per_move[0][m], middle_move[0][m], per_move[1][m], middle_move[1][m], per_move[2][m], middle_move[2][m]);
	printf("%u series of %d commands (%u still moving at the end), %u inputs for each function; memory at the end %s\n", 2 * nseries, LENGTH, moved, inputs, end[0] == end[2] && end[0] == end[1] ? "the same" : "DIFFERS");
	int blind = 0;
	extern char **environ;
	enum { BROKEN = 72 };		// fewer say too little: 17 to 22 of 24, depending on which
	unsigned noticed = 0;
	posix_spawn_file_actions_t quiet;
	posix_spawn_file_actions_init(&quiet), posix_spawn_file_actions_addopen(&quiet, 2, "/dev/null", O_WRONLY, 0);
	enum { AT_ONCE = 6 };
	for (int from = -1; from < BROKEN && !failed; from += AT_ONCE) {
		pid_t child[AT_ONCE] = { 0 };
		int to = from + AT_ONCE < BROKEN ? from + AT_ONCE : BROKEN;
		for (int k = from; k < to; k++) {
			char number[16], self[1024];
			uint32_t size = sizeof self;
			snprintf(number, sizeof number, "%d", k);
			char *const command[] = { self, argv[1], "10", "--damage", number, NULL };
			if (_NSGetExecutablePath(self, &size) || posix_spawn(&child[k - from], self, &quiet, NULL, command, environ)) child[k - from] = 0;
		}
		for (int k = from; k < to; k++) {
			int status = 0;
			if (!child[k - from] || waitpid(child[k - from], &status, 0) < 0) { failed = 1; continue; }
			int saw = !(WIFEXITED(status) && (WEXITSTATUS(status) == 1 || WEXITSTATUS(status) == 2));	// a crash is noticed too, but not one of the test itself
			if (k < 0) blind = !saw, printf("without the checks' margin: %s\n", saw ? "noticed" : "NOT NOTICED");
			else noticed += (unsigned)saw;
		}
	}
	if (!failed) printf("copies with one wrong operation: %u of %d noticed\n", noticed, BROKEN);
	failed |= blind || noticed < BROKEN * 3 / 4;
	puts(failed ? "FAILED" : "Every result is identical.");
	return failed;
}
