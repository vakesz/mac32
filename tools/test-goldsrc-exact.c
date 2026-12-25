// patches/goldsrc_exact.c may not change one bit. This runs the engine's own
// functions on random input, installs the patch, and runs them again.
//
//   mac32-test-goldsrc-exact <Half-Life folder> [inputs]
#define main render_main
#include "test-x87-render.c"
#undef main
static g32 no_stub;			// guest code that returns 0
static g32 test_stub(struct hfn *h) { (void)h; return no_stub; }	// host code that always leaves it to the original
#define hfn_stub test_stub
#include "../patches/goldsrc_exact.c"
#define install move_math_install
#define branch move_math_branch
#define axes move_math_axes
#define per_degree move_math_per_degree
#define at move_math_at
#include "../patches/goldsrc_move_math.c"
#undef install
#undef branch
#undef axes
#undef per_degree
#undef at
#undef hfn_stub
#include "../src/fastlibc.h"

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

static uint64_t hash(uint64_t h, const void *p, size_t n)
{
	for (const uint8_t *b = p; n--; b++) h = (h ^ *b) * 0x100000001b3u;
	return h;
}

static uint32_t angles(uint64_t seed, g32 fn)
{
	rng = seed;
	for (int i = 0; i < 3; i++) F(ARENA)[i] = below(8) ? angle() : below(2) ? uniform(-720, 720) : (float[]){ 180, -180, -0.f, 0, 180.00002f, -180.00002f, 1e30f, NAN }[below(8)];
	run(fn, 1, (uint32_t[]){ ARENA }, NULL);
	return (uint32_t)hash(1, F(ARENA), 12);
}

// A line and a point in a random clipping hull. Many points lie on a plane or within a few bits of one.
enum { RHULL = ARENA + 0x20000, RNODES = RHULL + 0x100, RPLANES = RHULL + 0x1000, RLINE = RHULL + 0x4000, HULL_TRACE = RHULL + 0x5000, HULL_NODES = 40 };
// For a player standing on something: exactly 1/32 above a level or upright plane,
// or so nearly that only the lost bits tell, near 0 of either sign and far out
static void place_on(g32 p, const float *near)
{
	for (int i = 0; i < 3; i++) F(p)[i] = near && below(2) ? near[i] : below(5) ? coord_in(300) : below(2) ? 0.f : -0.f;
	for (int n = (int)below(4); n--;) {
		uint32_t *q = U(RPLANES + 0x14 * below(HULL_NODES));
		float *f = (float *)q, off = below(2) ? 0.03125f : -0.03125f;
		if (q[4] > 2) continue;
		if (!below(6)) f[3] = off + (below(2) ? ldexpf((float)below(5) - 2, -30) : 0);
		else if (!below(4)) f[3] = ldexpf((float)((int)(rnd() & 0xffffff) - 0x800000), -(int)below(24));
		F(p)[q[4]] = f[3] + (below(2) ? off : -off);
		if (!below(5)) F(p)[q[4]] = ldexpf(below(2) ? 1 : -1, -(int)below(90)), f[3] = off;
	}
}
static void place(g32 p, const float *near)
{
	if (below(2)) { place_on(p, near); return; }
	for (int i = 0; i < 3; i++) F(p)[i] = near && below(2) ? near[i] : coord_in(300);
	if (below(3)) {		// move it onto a plane
		uint32_t *q = U(RPLANES + 0x14 * below(HULL_NODES));
		float *f = (float *)q;
		int k = q[4] <= 2 ? (int)q[4] : (int)below(3);
		if (fabsf(f[k]) < 0.05f) return;
		double d = f[3];
		for (int i = 0; i < 3; i++) if (i != k) d -= q[4] <= 2 ? 0 : (double)f[i] * F(p)[i];
		F(p)[k] = (float)(d / (q[4] <= 2 ? 1 : f[k]));
		if (!below(3)) F(p)[k] += below(2) ? 0.03125f : -0.03125f;	// as a player stands on it
		else if (below(2) && fabsf(F(p)[k]) > 1e-3f) U(p)[k] += below(5) - 2;	// not below 0: the original never returns for a NaN
	}
}
static uint32_t hulls(uint64_t seed, g32 line, g32 point, uint32_t *contents)
{
	rng = seed;
	for (uint32_t i = 0; i < HULL_NODES; i++) {
		float *f = F(RPLANES + 0x14 * i);
		uint32_t type = below(6);
		if (type <= 2) for (int k = 0; k < 3; k++) f[k] = k == (int)type;
		else direction(RPLANES + 0x14 * i);
		f[3] = coord_in(300);
		U(RPLANES + 0x14 * i)[4] = type;
		U(RNODES + 8 * i)[0] = below(HULL_NODES);
		for (int k = 0; k < 2; k++) {
			uint32_t next = i + 1 + below(3);
			H(RNODES + 8 * i + 4)[k] = (int16_t)(next < HULL_NODES && below(8) ? (int)next : -1 - (int)(below(3) ? below(2) : below(6)));
		}
	}
	U(RHULL)[0] = RNODES, U(RHULL)[1] = RPLANES, U(RHULL)[2] = 0, U(RHULL)[3] = below(50) ? HULL_NODES - 1 : 0;
	place(RLINE, NULL), place(RLINE + 12, F(RLINE));
	memset(G2H(HULL_TRACE), 0, 0x48);
	U(HULL_TRACE)[0] = 1, F(HULL_TRACE)[4] = 1;
	*contents = (uint32_t)run(point, 3, (uint32_t[]){ RHULL, 0, RLINE }, NULL);
	uint32_t ok = (uint32_t)run(line, 7, (uint32_t[]){ RHULL, 0, bits(0), bits(1), RLINE, RLINE + 12, HULL_TRACE }, NULL);
	return (uint32_t)hash(ok, G2H(HULL_TRACE), 0x48);
}

// A whole player trace: up to 6 things, some of them brushes, some boxes, some turned
enum { MOVE = ARENA + 0x40000, MODELS = ARENA + 0x41000, THINGS_AT = ARENA + 0x42000, TRACED = ARENA + 0x43000, THING = 0xe0 };
static unsigned hits, inside;
static uint32_t player(uint64_t seed, g32 fn, g32 mins, g32 maxs)
{
	uint32_t c;
	hulls(seed, no_stub, no_stub, &c);		// only makes the hull and the line
	memset(G2H(MODELS), 0, 0x400), memset(G2H(THINGS_AT), 0, 6 * THING);
	uint32_t use = below(4), flags = below(4) ? 0 : below(16), count = below(7);
	*U(MOVE + 0xbc) = use;
	for (uint32_t i = 0; i < 4; i++)
		for (int k = 0; k < 3; k++) F(mins)[i * 3 + (uint32_t)k] = below(3) ? -16 : uniform(-40, 0), F(maxs)[i * 3 + (uint32_t)k] = below(3) ? 16 : uniform(0, 40);
	for (uint32_t m = 0; m < 2; m++)
		for (uint32_t h = 0; h < 4; h++) {
			g32 to = MODELS + 0x200 * m + (uint32_t[]){ 0xd0, 0xf8, 0x120, 0x148 }[h];
			memcpy(G2H(to), G2H(RHULL), 16);
			for (int k = 0; k < 3; k++) F(to + 16)[k] = below(4) ? F(mins)[use * 3 + (uint32_t)k] : uniform(-40, 0);
		}
	for (uint32_t i = 0; i < count; i++) {
		g32 t = THINGS_AT + i * THING;
		if (below(3)) coords(t + 0x24, 3, below(2) ? 40 : 300);
		if (below(3)) U(t + 0x30)[0] = MODELS + 0x200 * below(2);
		else if (below(2)) U(t + 0x34)[0] = MODELS + 0x200 * below(2);
		for (int k = 0; k < 3; k++) F(t + 0x38)[k] = uniform(-60, 0), F(t + 0x44)[k] = uniform(0, 60);
		if (!below(6)) for (int k = 0; k < 3; k++) F(t + 0x54)[k] = angle();
		U(t + 0x60)[0] = below(3) ? 4 : below(4), U(t + 0x64)[0] = !below(3), U(t + 0x68)[0] = !below(4);
	}
	for (uint32_t m = 0; m < 2; m++) U(MODELS + 0x200 * m + 0x44)[0] = below(3) + (use == 2 ? 0 : 1);	// 3: a studio model
	memset(G2H(TRACED), 0x55, 0x44);
	run(fn, 8, (uint32_t[]){ TRACED, RLINE, RLINE + 12, flags, count, THINGS_AT, below(3) ? ~0u : below(6), 0 }, NULL);
	hits += F(TRACED)[4] < 1, inside += U(TRACED)[1] != 0;
	return (uint32_t)hash(1, G2H(TRACED), 0x44);
}

// VectorMA, where some components cancel out or are 0
enum { VECTORS = ARENA + 0x30000 };
static uint32_t scaled(uint64_t seed, g32 fn)
{
	rng = seed;
	float scale = below(6) ? uniform(-2, 2) : below(2) ? 0 : -0.f;
	for (int i = 0; i < 6; i++) F(VECTORS)[i] = below(8) ? coord() : below(2) ? 0 : -0.f;
	for (int i = 0; i < 3; i++) if (!below(8)) F(VECTORS)[i] = -scale * F(VECTORS)[3 + i];
	g32 out = VECTORS + (uint32_t[]){ 24, 0, 12, 4 }[below(20) ? below(3) : 3];
	run(fn, 4, (uint32_t[]){ VECTORS, bits(scale), VECTORS + 12, out }, NULL);
	return (uint32_t)hash(1, G2H(VECTORS), 36);
}

// InterpolateAngles: angles as the server sends them, any others, the edges at 180, what is no
// angle at all, and start, end and result in the same memory or partly so
static float turned(void)
{
	static const float edges[] = { 180, -180, 0, -0.f, 360, -360, 540, -540, 179.99998f, -180.00002f, 90, 1e-40f };
	switch (below(12)) {
	case 0: return edges[below(12)];
	case 1: return uniform(-900, 900);
	case 2: return below(20) ? uniform(-1e-3f, 1e-3f) : (float[]){ INFINITY, -INFINITY, NAN, 1e30f }[below(4)];
	case 3: case 4: return (float)((int)below(1441) - 720) * 0.5f;
	default: return angle();
	}
}
static uint32_t between(uint64_t seed, g32 fn, uint32_t *answer)
{
	rng = seed;
	for (int i = 0; i < 12; i++) F(VECTORS)[i] = turned();
	if (!below(6)) for (int i = 0; i < 3; i++) F(VECTORS)[3 + i] = F(VECTORS)[i];
	float part = below(4) ? uniform(0, 1) : below(4) ? (float)below(9) * 0.125f : (float[]){ -0.f, 1.5f, -2, NAN, INFINITY, 1e-30f }[below(6)];
	g32 start = VECTORS, end = VECTORS + (below(15) ? 12 : 4 * below(4)), out = VECTORS + (below(4) ? 24 : 4 * below(7));
	uint32_t r = (uint32_t)run(fn, 4, (uint32_t[]){ start, end, out, bits(part) }, NULL);
	if (answer) *answer = r;
	return (uint32_t)hash(1, G2H(VECTORS), 48);
}

// AngleVectors against its host version. Sine and cosine come from the host for both.
static g32 sines;			// next result, then room for arguments and results
static unsigned axes_differ(unsigned n, g32 fn, unsigned *left)
{
	unsigned bad = 0;
	*left = 0;
	for (unsigned i = 0; i < n; i++) {
		rng = (i + 1) * 0x9e3779b97f4a7c15u;
		for (int k = 0; k < 3; k++) F(VECTORS)[k] = below(4) ? angle() : below(2) ? (float)below(5) * 90 - 180 : below(2) ? 0 : -0.f;
		g32 out[3];
		for (uint32_t k = 0; k < 3; k++) out[k] = below(5) ? VECTORS + 0x40 + 0x10 * k : 0;
		static const int order[3] = { 1, 0, 2 };
		double angle[6];
		for (int k = 0; k < 3; k++) {
			angle[2 * k] = angle[2 * k + 1] = (float)((long double)per_degree * F(VECTORS)[order[k]]);
			D(sines + 0x80)[2 * k] = sin(angle[2 * k]), D(sines + 0x80)[2 * k + 1] = cos(angle[2 * k]);
		}
		*U(sines) = sines + 8;
		memset(G2H(VECTORS + 0x40), 0, 0x30);
		run(fn, 4, (uint32_t[]){ VECTORS, out[0], out[1], out[2] }, NULL);
		uint8_t want[0x30];
		memcpy(want, G2H(VECTORS + 0x40), 0x30);
		if (memcmp(angle, G2H(sines + 8), sizeof angle)) bad++;
		memset(G2H(VECTORS + 0x40), 0, 0x30);
		uint32_t pointers[4] = { out[2], out[1], out[0], VECTORS };
		memcpy(G2H(VECTORS + 0x80), pointers, sizeof pointers);
		struct hres r;
		axes((uint32_t[]){ VECTORS + 0x80 }, &r);
		if (!r.rax) ++*left;
		else bad += memcmp(want, G2H(VECTORS + 0x40), 0x30) != 0;
	}
	return bad;
}

// The client's AngleVectors against the host version, as axes_differ does for the engine's
static unsigned client_axes_differ(unsigned n, g32 fn, unsigned *left)
{
	unsigned bad = 0;
	*left = 0;
	for (unsigned i = 0; i < n; i++) {
		rng = (i + 7) * 0x9e3779b97f4a7c15u;
		for (int k = 0; k < 3; k++) F(VECTORS)[k] = below(4) ? angle() : below(2) ? (float)below(5) * 90 - 180 : below(2) ? 0 : -0.f;
		g32 out[3];
		for (uint32_t k = 0; k < 3; k++) out[k] = below(5) ? VECTORS + 0x40 + 0x10 * k : 0;
		static const int order[3] = { 1, 0, 2 };
		double angle[6];
		for (int k = 0; k < 3; k++) {
			angle[2 * k] = angle[2 * k + 1] = (float)((long double)per_degree * F(VECTORS)[order[k]]);
			D(sines + 0x80)[2 * k] = sin(angle[2 * k]), D(sines + 0x80)[2 * k + 1] = cos(angle[2 * k]);
		}
		*U(sines) = sines + 8;
		memset(G2H(VECTORS + 0x40), 0, 0x30);
		run(fn, 4, (uint32_t[]){ VECTORS, out[0], out[1], out[2] }, NULL);
		uint8_t want[0x30];
		memcpy(want, G2H(VECTORS + 0x40), 0x30);
		if (memcmp(angle, G2H(sines + 8), sizeof angle)) bad++;
		memset(G2H(VECTORS + 0x40), 0, 0x30);
		if (!angle_vectors(VECTORS, out[0], out[1], out[2], per_degree)) ++*left;
		else bad += memcmp(want, G2H(VECTORS + 0x40), 0x30) != 0;
	}
	return bad;
}

// A vector for VectorNormalize: mostly directions times a length, some odd ones
static void unnormal(g32 v)
{
	static const uint32_t odd[] = { 0, 0x80000000, 1, 0x80000001, 0x7f7fffff, 0x7f800000, 0xff800000, 0x7fc00000, 0x00800000, 0x3f800000 };
	for (int k = 0; k < 3; k++) {
		switch (below(10)) {
		case 0: U(v)[k] = odd[below(sizeof odd / sizeof *odd)]; break;
		case 1: U(v)[k] = rnd(); break;
		case 2: F(v)[k] = 0; break;
		default: F(v)[k] = uniform(-1, 1) * ldexpf(1, (int)below(40) - 20);
		}
	}
}
// The movement state PM_CheckVelocity reads: origin, velocity and the speed limit
enum { CLIENT_MOVE = ARENA + 0x90000, CLIENT_SETTINGS = ARENA + 0x88000 };
static void moving(void)
{
	static const uint32_t odd[] = { 0x7f800000, 0xff800000, 0x7fc00000, 0x7fa00000, 0xffc00001 };
	for (int k = 0; k < 3; k++) {
		F(CLIENT_MOVE + 0x38)[k] = below(20) ? coord() : 0, F(CLIENT_MOVE + 0x5c)[k] = below(3) ? uniform(-300, 300) : below(2) ? uniform(-2500, 2500) : (float)(int)below(3) * 2000 - 2000;
		if (!below(30)) U(CLIENT_MOVE + 0x38)[k] = odd[below(5)];
		if (!below(30)) U(CLIENT_MOVE + 0x5c)[k] = odd[below(5)];
	}
	*F(CLIENT_SETTINGS + 0x34) = below(10) ? 2000 : below(2) ? uniform(0, 3000) : NAN;
}
static uint32_t pm_message(void) { return 0; }

int main(int argc, char **argv)
{
	if (argc < 2) return 2;
	unsigned n = argc > 2 ? (unsigned)strtoul(argv[2], NULL, 0) : 1000000, bad[3] = { 0 };
	start_guest();
	memcpy(G2H(IMPORTS), i_sin, (size_t)(i_end - i_sin));
	*U(IMPORTS + 0x8000) = 0x1234abcd;
	load(&hw, argv[1], "hw.dylib");
	g32 normalize = sym(&hw, "_COM_NormalizeAngles");
	g32 line = sym(&hw, "_PM_RecursiveHullCheck"), point = sym(&hw, "_PM_HullPointContents");
	uint32_t *lines = malloc(4 * (size_t)n), *points = malloc(4 * (size_t)n), kinds[8] = { 0 };
	uint8_t line_jump[5], point_jump[5];
	uint32_t *want = malloc(4 * (size_t)n);
	set_control_word(0x37f);
	no_stub = low_pages(4096, 0);
	memcpy(G2H(no_stub), (uint8_t[]){ 0x31, 0xc0, 0xc3 }, 3);		// xor %eax, %eax; ret
	// sin and cos: note the argument, give the next result; the call that may change AngleVectors' pointers does nothing
	sines = low_pages(4096, 0);	// apart from code, which Rosetta translates again after each write to its page
	uint8_t next[] = { 0xa1, 0, 0, 0, 0, 0xdd, 0x44, 0x24, 0x04, 0xdd, 0x18, 0xdd, 0x40, 0x78, 0x83, 0xc0, 8, 0xa3, 0, 0, 0, 0, 0xc3 };
	memcpy(next + 1, &sines, 4), memcpy(next + 18, &sines, 4);
	g32 vma = sym(&hw, "_VectorMA"), vectors = sym(&hw, "_AngleVectors"), callbacks = *U(vectors + 0xd + 0x161453);
	*U(callbacks + 0x60) = no_stub;
	g32 trace = sym(&hw, "__PM_PlayerTrace"), mins = sym(&hw, "_player_mins"), maxs = sym(&hw, "_player_maxs");
	*U(sym(&hw, "_pmove")) = MOVE;
	run(sym(&hw, "_PM_InitBoxHull"), 0, NULL, NULL);
	unsigned few = n / 3, traces_bad = 0;
	uint32_t *traces = malloc(4 * (size_t)few);
	uint64_t took[2] = { 0 };
	took[0] = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
	for (unsigned i = 0; i < few; i++) traces[i] = player((i + 1) * 0x9e3779b97f4a7c15u, trace, mins, maxs);
	took[0] = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - took[0];
	uint32_t *sums = malloc(4 * (size_t)n), sums_bad = 0;
	for (unsigned i = 0; i < n; i++) sums[i] = scaled((i + 1) * 0x9e3779b97f4a7c15u, vma);
	g32 interpolate = sym(&hw, "_InterpolateAngles");
	uint32_t *betweens = malloc(4 * (size_t)n), between_bad = 0, between_left = 0;
	uint64_t between_took[2] = { clock_gettime_nsec_np(CLOCK_UPTIME_RAW), 0 };
	for (unsigned i = 0; i < n; i++) betweens[i] = between((i + 1) * 0x9e3779b97f4a7c15u, interpolate, NULL);
	between_took[0] = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - between_took[0];
	for (int pass = 0; pass < 2; pass++) {
		if (pass) assert(patch_goldsrc_exact.apply(&hw) == 1);
		struct timespec a, b;
		clock_gettime(CLOCK_MONOTONIC, &a);
		for (unsigned i = 0; i < n; i++) {
			uint32_t h = angles((i + 1) * 0x9e3779b97f4a7c15u, normalize);
			if (!pass) want[i] = h;
			else bad[0] += h != want[i];
		}
		clock_gettime(CLOCK_MONOTONIC, &b);
		printf("%s: %.0f ns for three angles\n", pass ? "patched" : "original", ((double)(b.tv_sec - a.tv_sec) * 1e9 + (double)(b.tv_nsec - a.tv_nsec)) / n);
	}
	for (unsigned i = 0; i < n; i++) sums_bad += scaled((i + 1) * 0x9e3779b97f4a7c15u, vma) != sums[i];
	between_took[1] = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
	for (unsigned i = 0; i < n; i++) between_bad += between((i + 1) * 0x9e3779b97f4a7c15u, interpolate, NULL) != betweens[i];
	between_took[1] = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - between_took[1];
	for (unsigned i = 0; i < n / 10; i++) {
		uint32_t done;
		between((i + 1) * 0x9e3779b97f4a7c15u, fastlibc_code_for("_interpolate_angles", NULL), &done);
		between_left += !done;
	}
	printf("differ: InterpolateAngles %u of %u (%u of %u left to the original); %.0f ns, then %.0f\n", between_bad, n, between_left, n / 10,
	       (double)between_took[0] / n, (double)between_took[1] / n);
	hits = inside = 0;
	took[1] = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
	for (unsigned i = 0; i < few; i++) traces_bad += player((i + 1) * 0x9e3779b97f4a7c15u, trace, mins, maxs) != traces[i];
	took[1] = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - took[1];
	printf("differ: player traces %u of %u (%u hit, %u start inside); %.0f ns, then %.0f\n", traces_bad, few, hits, inside, (double)took[0] / few, (double)took[1] / few);
	uint8_t keep_imports[2][32];
	const uint8_t *trig[2] = { i_sin, i_cos };
	for (int k = 0; k < 2; k++) memcpy(keep_imports[k], G2H(IMPORTS + (g32)(trig[k] - i_sin)), 5), branch(IMPORTS + (g32)(trig[k] - i_sin), 0xe9, no_stub + 0x20);
	memcpy(G2H(no_stub + 0x20), next, sizeof next);
	unsigned axes_left, axes_bad = axes_differ(n, vectors, &axes_left);
	for (int k = 0; k < 2; k++) memcpy(G2H(IMPORTS + (g32)(trig[k] - i_sin)), keep_imports[k], 5);
	printf("differ: VectorMA %u, AngleVectors %u of %u (%u left to the original)\n", sums_bad, axes_bad, n, axes_left);
	memcpy(line_jump, B(line), 5), memcpy(point_jump, B(point), 5);
	for (int pass = 0; pass < 2; pass++) {
		// the original code is what the patch left behind its jump
		if (!pass) memcpy(B(line), (uint8_t[]){ 0x55, 0x89, 0xe5, 0x53, 0x57 }, 5), memcpy(B(point), (uint8_t[]){ 0x55, 0x89, 0xe5, 0x53, 0x57 }, 5);
		else memcpy(B(line), line_jump, 5), memcpy(B(point), point_jump, 5);
		uint64_t from = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
		for (unsigned i = 0; i < n; i++) {
			uint32_t c, h = hulls((i + 1) * 0x9e3779b97f4a7c15u, line, point, &c);
			if (!pass) lines[i] = h, points[i] = c, kinds[-c & 7]++;
			else bad[1] += h != lines[i], bad[2] += c != points[i];
		}
		printf("%s: %.0f ns for a hull, a point and a line\n", pass ? "patched" : "original", (double)(clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - from) / n);
	}
	unsigned lines_left = 0;
	for (unsigned i = 0; i < n / 10; i++) {
		uint32_t c;
		hulls((i + 1) * 0x9e3779b97f4a7c15u, no_stub, no_stub, &c);
		lines_left += (uint32_t)run(fastlibc_code_for("_hull_trace", NULL), 7, (uint32_t[]){ RHULL, 0, bits(0), bits(1), RLINE, RLINE + 12, HULL_TRACE }, NULL) == 2;
	}
	printf("%u of %u hull lines left to the original\n", lines_left, n / 10);
	printf("differ: angles %u, hull lines %u, hull points %u of %u (%u open, %u solid)\n", bad[0], bad[1], bad[2], n, kinds[1], kinds[2]);
	// The client's helpers: originals first, then with goldsrc_move_math.c installed
	load(&cl, argv[1], "cstrike/cl_dlls/client.dylib");
	g32 cl_vectors = sym(&cl, "_AngleVectors"), cl_normalize = sym(&cl, "_VectorNormalize"), cl_velocity = sym(&cl, "_PM_CheckVelocity");
	*U(CLIENT_MOVE + 0x4f4f0) = CLIENT_SETTINGS;
	*U(cl.base + 0x1661a8) = CLIENT_MOVE;
	g32 messages = low_pages(4096, 0);
	memcpy(G2H(messages), (uint8_t[]){ 0xc3 }, 1);
	*U(CLIENT_MOVE + 0x4f564) = messages, *U(CLIENT_MOVE + 0x4f568) = messages;	// Con_DPrintf, Con_Printf
	(void)pm_message;
	unsigned few_moves = n / 3, normal_bad = 0, normal_left = 0, speed_bad = 0, fine = 0;
	uint32_t *normals = malloc(16 * (size_t)few_moves), *speeds = malloc(24 * (size_t)few_moves);
	for (int pass = 0; pass < 2; pass++) {
		if (pass && move_math_install(&cl) != 1) { printf("goldsrc_move_math.c did not install\n"); return 1; }
		for (unsigned i = 0; i < few_moves; i++) {
			rng = (i + 3) * 0x9e3779b97f4a7c15u;
			unnormal(VECTORS);
			uint32_t length[2];
			double l;
			run(cl_normalize, 1, (uint32_t[]){ VECTORS }, &l);
			float lf = (float)l;
			memcpy(length, &l, 8);
			uint32_t got[4] = { U(VECTORS)[0], U(VECTORS)[1], U(VECTORS)[2], length[0] ^ length[1] ^ bits(lf) };
			if (!pass) memcpy(normals + 4 * i, got, 16);
			else normal_bad += memcmp(normals + 4 * i, got, 16) != 0;
			moving();
			run(cl_velocity, 0, NULL, NULL);
			uint32_t state[6];
			memcpy(state, G2H(CLIENT_MOVE + 0x38), 12), memcpy(state + 3, G2H(CLIENT_MOVE + 0x5c), 12);
			if (!pass) memcpy(speeds + 6 * i, state, 24);
			else speed_bad += memcmp(speeds + 6 * i, state, 24) != 0;
		}
	}
	g32 fast_normalize = fastlibc_code_for("_normalize", NULL), fast_velocity = fastlibc_code_for("_velocity_fine", NULL);
	for (unsigned i = 0; i < few_moves; i++) {
		rng = (i + 3) * 0x9e3779b97f4a7c15u;
		unnormal(VECTORS);
		normal_left += !run(fast_normalize, 1, (uint32_t[]){ VECTORS }, NULL);
		moving();
		fine += (uint32_t)run(fast_velocity, 1, (uint32_t[]){ cl.base + 0x1661a8 }, NULL) == 1;
	}
	for (int k = 0; k < 2; k++) memcpy(keep_imports[k], G2H(IMPORTS + (g32)(trig[k] - i_sin)), 5), branch(IMPORTS + (g32)(trig[k] - i_sin), 0xe9, no_stub + 0x20);
	unsigned cl_axes_left, cl_axes_bad = client_axes_differ(n, cl_vectors, &cl_axes_left);
	for (int k = 0; k < 2; k++) memcpy(G2H(IMPORTS + (g32)(trig[k] - i_sin)), keep_imports[k], 5);
	printf("differ: client AngleVectors %u of %u (%u left to the original), VectorNormalize %u of %u (%u to x87), PM_CheckVelocity %u (%u had nothing to do)\n",
	       cl_axes_bad, n, cl_axes_left, normal_bad, few_moves, normal_left, speed_bad, fine);
	int failed = cl_axes_bad || cl_axes_left > n / 2 || normal_bad || normal_left > few_moves / 2 || speed_bad || !fine || fine == few_moves ||
		     between_bad || !between_left || between_left > n / 20 || traces_bad || !hits || !inside || sums_bad || axes_bad || axes_left > n / 2 || !kinds[1] || !kinds[2] || bad[0] || bad[1] || bad[2];
	puts(failed ? "FAILED" : "Every result is identical.");
	return failed;
}
