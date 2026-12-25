// Source engine (Half-Life 2 and its episodes, Counter-Strike: Source, Team Fortress 2):
// which parts of a piece of ground does a shadow or a mark (blood, scorch) touch?
//
// The ground is a grid of up to 17 x 17 points, cut into squares of nine points,
// four of them in each bigger square. For every shadow and mark the engine moves
// all points into its space and compares each square's box with it, with a call
// of fminf or fmaxf for every number. This took up to half of a 20 ms frame.
// Here the same is done four numbers at a time.
#include "../src/patches.h"
#include <emmintrin.h>
#include <string.h>

#define U32(a) (*(uint32_t *)G2H(a))
#define F32(a) (*(float *)G2H(a))

// CDispInfo: +0x34 bytes per point, +0x88 the points, +0x184 power, +0x1dc: CPowerInfo
// CPowerInfo: +4 and +0xc four points each around a square's middle (x, y as shorts),
//   +8 the middles of its four parts, +0x24 points in a row, +0x38 how far apart
//   the numbers of the parts are, for each level
enum { POINTS = 17 * 17 };

static struct {
	__m128 at[POINTS];		// x and y (0..1 is inside), depth
	uint32_t known[POINTS], turn;	// at[i] is for this turn
	const uint8_t *points;
	uint32_t step;
	const int16_t *around[2], *parts;
	const int32_t *apart;
	int power, row, shadow;
	float m[3][4], deepest;
	uint32_t *touched;
} g;

static inline __m128 point(int i)
{
	if (g.known[i] == g.turn) return g.at[i];
	const float *p = (const float *)(g.points + (size_t)g.step * (uint32_t)i);
	float x = p[0], y = p[1], z = p[2], out[4] = { 0, 0, 0, 0 };
	if (g.shadow) {
		for (int k = 0; k < 3; k++)
			out[k] = ((g.m[k][0] * x + g.m[k][1] * y) + g.m[k][2] * z) + g.m[k][3];
	} else {
		for (int k = 0; k < 2; k++)
			out[k] = (((g.m[k][0] * x + g.m[k][1] * y) + g.m[k][2] * z) - g.m[k][3]) + 0.5f;
	}
	g.known[i] = g.turn;
	return g.at[i] = _mm_loadu_ps(out);
}

// fminf and fmaxf: a number wins over "not a number"
static inline __m128 pick(__m128 best, __m128 a, __m128 was)
{
	__m128 nan = _mm_cmpunord_ps(was, was);
	return _mm_or_ps(_mm_and_ps(nan, a), _mm_andnot_ps(nan, best));
}
static inline __m128 lower(__m128 a, __m128 was) { return pick(_mm_min_ps(a, was), a, was); }
static inline __m128 higher(__m128 a, __m128 was) { return pick(_mm_max_ps(a, was), a, was); }

static int touches(int i, int node, int level)
{
	if (level + 1 < g.power) {
		const int16_t *part = g.parts + 8 * i;
		int any = 0, n = node + 1;
		for (int k = 0; k < 4; k++, n += g.apart[level])
			any |= touches(part[2 * k + 1] * g.row + part[2 * k], n, level + 1);
		if (any) g.touched[node >> 5] |= 1u << (node & 31);
		return any;
	}
	__m128 lo = point(i), hi = lo;
	for (int k = 0; k < 4; k++)
		for (int s = 0; s < 2; s++) {
			const int16_t *at = g.around[s] + 8 * i + 2 * k;
			__m128 p = point(at[1] * g.row + at[0]);
			lo = lower(p, lo);
			hi = higher(p, hi);
		}
	float l[4], h[4];
	_mm_storeu_ps(l, lo);
	_mm_storeu_ps(h, hi);
	if (l[0] > 1 || !(h[0] >= 0) || l[1] > 1 || !(h[1] >= 0)) return 0;
	if (g.shadow && (!(h[2] >= 0) || l[2] > g.deepest)) return 0;
	g.touched[node >> 5] |= 1u << (node & 31);
	return 1;
}

// SetupDecalNodeIntersect(this, CVertIndex const &middle, int node, CDispDecalBase *, ShadowInfo_t const *)
// CDispDecalBase: +0 one bit for each square, +0xc flags
static void ground(g32 self, g32 middle, int node, g32 decal, g32 shadow)
{
	g32 info = U32(self + 0x1dc);
	const int16_t *at = G2H(middle);
	uint8_t *d = G2H(decal);
	memset(d, 0, 12);
	if (!++g.turn) { memset(g.known, 0, sizeof g.known); g.turn = 1; }
	g.points = G2H(U32(self + 0x88));
	g.step = U32(self + 0x34);
	g.power = (int)U32(self + 0x184);
	g.around[0] = G2H(U32(info + 4));
	g.parts = G2H(U32(info + 8));
	g.around[1] = G2H(U32(info + 0xc));
	g.row = (int)U32(info + 0x24);
	g.apart = G2H(info + 0x38);
	g.touched = (uint32_t *)d;
	g.shadow = shadow != 0;
	if (shadow) {
		memcpy(g.m, G2H(shadow), sizeof g.m);
		g.deepest = F32(shadow + 0x44);
	} else {			// CDispDecal: +0x20 two directions, +0x14 the decal, its place at +0x2c
		g32 what = U32(decal + 0x14);
		for (int k = 0; k < 2; k++) {
			memcpy(g.m[k], G2H(decal + 0x20 + 12 * (uint32_t)k), 12);
			g.m[k][3] = F32(what + 0x2c + 4 * (uint32_t)k);
		}
	}
	int any = touches(at[1] * g.row + at[0], node, 0);
	d[0xc] = any ? (uint8_t)((d[0xc] & ~5) | 1) : (uint8_t)(d[0xc] | 5);
}

#ifdef CHECK_PATCHES
static g32 ground_was;
#endif
static void t_ground(uint32_t *args, struct hres *r)
{
	(void)r;
#ifdef CHECK_PATCHES
	static int n, bad;
	uint32_t was[4], now[4];
	memcpy(was, G2H(A(3)), 16);
	ground(A(0), A(1), (int)A(2), A(3), A(4));
	memcpy(now, G2H(A(3)), 16);
	memcpy(G2H(A(3)), was, 16);
	gcall(ground_was, 5, A(0), A(1), A(2), A(3), A(4));
	bad += memcmp(now, G2H(A(3)), 16) != 0;
	if (!(++n % 20000)) fprintf(stderr, "[check] ground %d, different %d\n", n, bad);
#else
	ground(A(0), A(1), (int)A(2), A(3), A(4));
#endif
}
static struct hfn h_ground = R("CDispInfo::SetupDecalNodeIntersect (mac32 patch)", t_ground);

static int apply_ground(struct image *img)
{
	static const char fn[] = "__ZN9CDispInfo23SetupDecalNodeIntersectERK10CVertIndexiP14CDispDecalBasePK12ShadowInfo_t";
#ifdef CHECK_PATCHES
	return (ground_was = patch_take_over(img, fn, &h_ground)) != 0;
#else
	return patch_jump(img, fn, &h_ground);
#endif
}
#define GROUND(name, hash, title) \
	const struct guest_patch name = { .library = "engine.dylib", .sha256 = hash, .game = title, \
		.what = "shadows and marks on uneven ground cost a fraction of the time", .apply = apply_ground }
GROUND(patch_source2024_ground_shadows, "f6054951bdde6c4ec0c62654c075d8fb65321628da2e62e35d01785718a2bd71", "Half-Life 2 (Nov 2024 build)");
GROUND(patch_css2017_ground_shadows, "e141ccff27ac884b6335daecac64f6a1bedd6a71452d60b8100598519d51391b", "Counter-Strike: Source (2017 build)");
GROUND(patch_tf2_ground_shadows, "804a648072c169980644d5bc49f497580e8402416135ee60de759fd6ca149be9", "Team Fortress 2");
