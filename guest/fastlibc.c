#include <smmintrin.h>
#include "../patches/bone_math.h"
#include "../patches/water.h"
#include "../third_party/arm/pow.h"
typedef __SIZE_TYPE__ size;

// Leaf libc routines run as guest code, avoiding ~130 ns of bridge crossing per
// call. They must call nothing outside this file and touch no data but constants:
// tools/gen-fastlibc.py extracts their machine code into src/fastlibc.h
// because Apple's linker can no longer produce i386 images.
static inline unsigned lower(unsigned c) { return c - 'A' < 26u ? c + 32 : c; }
static inline __m128i lower16(__m128i v)
{
	__m128i upper = _mm_cmplt_epi8(_mm_add_epi8(v, _mm_set1_epi8(128 - 'A')), _mm_set1_epi8(-128 + 26));
	return _mm_add_epi8(v, _mm_and_si128(upper, _mm_set1_epi8(32)));
}
// Most strings differ in the first character. The next ones are looked at 16 at a
// time, unless that could read past the page a string ends in.
static inline int casecmp(const unsigned char *a, const unsigned char *b, size n)
{
	while (n) {
		unsigned x = lower(*a), y = lower(*b);
		if (x != y) return (int)x - (int)y;
		if (!x) return 0;
		if ((((size)a & 4095) > 4080) | (((size)b & 4095) > 4080)) { a++, b++, n--; continue; }
		__m128i v = _mm_loadu_si128((const void *)a), w = _mm_loadu_si128((const void *)b);
		unsigned stop = 0xffff ^ (unsigned)_mm_movemask_epi8(_mm_cmpeq_epi8(lower16(v), lower16(w)));
		stop |= (unsigned)_mm_movemask_epi8(_mm_cmpeq_epi8(v, _mm_setzero_si128()));
		if (!stop) {
			if (n <= 16) return 0;
			a += 16, b += 16, n -= 16;
			continue;
		}
		unsigned i = (unsigned)__builtin_ctz(stop);
		return i < n ? (int)lower(a[i]) - (int)lower(b[i]) : 0;
	}
	return 0;
}
int mac32_fast_strncasecmp(const char *a, const char *b, unsigned long n) { return casecmp((const void *)a, (const void *)b, n); }
int mac32_fast_strcasecmp(const char *a, const char *b) { return casecmp((const void *)a, (const void *)b, ~0ul); }

void *mac32_fast_memset(void *d, int c, size n)
{
	unsigned char *p = d, *end = p + n;
	if (n < 16) {
		if (n >= 8) { __m128i v = _mm_set1_epi8((char)c); _mm_storel_epi64((void *)p, v); _mm_storel_epi64((void *)(end - 8), v); return d; }
		while (p < end) { *(volatile unsigned char *)p = (unsigned char)c; p++; }
		return d;
	}
	__m128i v = _mm_set1_epi8((char)c);
	_mm_storeu_si128((void *)p, v);
	p = (unsigned char *)(((size)p + 16) & ~(size)15);
	for (; (size)(end - p) >= 64 && p < end; p += 64) {
		_mm_store_si128((void *)p, v);
		_mm_store_si128((void *)(p + 16), v);
		_mm_store_si128((void *)(p + 32), v);
		_mm_store_si128((void *)(p + 48), v);
	}
	for (; p + 16 <= end; p += 16) _mm_store_si128((void *)p, v);
	_mm_storeu_si128((void *)(end - 16), v);
	return d;
}

// Overlap is allowed: on the Mac memcpy is memmove, and games came to rely on it.
void *mac32_fast_memmove(void *d, const void *s, size n)
{
	unsigned char *p = d;
	const unsigned char *q = s;
	if (n < 16) {
		if (n >= 8) {
			__m128i a = _mm_loadl_epi64((const void *)q), b = _mm_loadl_epi64((const void *)(q + n - 8));
			_mm_storel_epi64((void *)p, a), _mm_storel_epi64((void *)(p + n - 8), b);
		} else if (n >= 4) {
			unsigned a = *(const unsigned *)q, b = *(const unsigned *)(q + n - 4);
			*(unsigned *)p = a, *(unsigned *)(p + n - 4) = b;
		} else if (n) {
			unsigned char a = q[0], b = q[n >> 1], c = q[n - 1];
			p[0] = a, p[n >> 1] = b, p[n - 1] = c;
		}
		return d;
	}
	__m128i first = _mm_loadu_si128((const void *)q), last = _mm_loadu_si128((const void *)(q + n - 16));
	if ((size)(p - q) >= n) {			// not onto the bytes still to be read
		size i = 16 - ((size)p & 15);
		for (; i + 64 <= n; i += 64) {
			__m128i a = _mm_loadu_si128((const void *)(q + i)), b = _mm_loadu_si128((const void *)(q + i + 16));
			__m128i c = _mm_loadu_si128((const void *)(q + i + 32)), e = _mm_loadu_si128((const void *)(q + i + 48));
			_mm_store_si128((void *)(p + i), a), _mm_store_si128((void *)(p + i + 16), b);
			_mm_store_si128((void *)(p + i + 32), c), _mm_store_si128((void *)(p + i + 48), e);
		}
		for (; i + 16 <= n; i += 16) _mm_store_si128((void *)(p + i), _mm_loadu_si128((const void *)(q + i)));
	} else {
		size i = n;
		for (; i >= 64 + 16; i -= 64) {
			__m128i a = _mm_loadu_si128((const void *)(q + i - 16)), b = _mm_loadu_si128((const void *)(q + i - 32));
			__m128i c = _mm_loadu_si128((const void *)(q + i - 48)), e = _mm_loadu_si128((const void *)(q + i - 64));
			_mm_storeu_si128((void *)(p + i - 16), a), _mm_storeu_si128((void *)(p + i - 32), b);
			_mm_storeu_si128((void *)(p + i - 48), c), _mm_storeu_si128((void *)(p + i - 64), e);
		}
		for (; i > 16; i -= i < 32 ? i - 16 : 16)
			_mm_storeu_si128((void *)(p + i - 16), _mm_loadu_si128((const void *)(q + i - 16)));
	}
	_mm_storeu_si128((void *)p, first);
	_mm_storeu_si128((void *)(p + n - 16), last);
	return d;
}

int mac32_fast_memcmp(const void *a, const void *b, size n)
{
	const unsigned char *p = a, *q = b;
	size i = 0;
	for (; i + 16 <= n; i += 16)
		if (_mm_movemask_epi8(_mm_cmpeq_epi8(_mm_loadu_si128((const void *)(p + i)), _mm_loadu_si128((const void *)(q + i)))) != 0xffff) break;
	for (; i < n; i++) if (p[i] != q[i]) return p[i] - q[i];
	return 0;
}

// Aligned loads never reach into a page the string does not.
size mac32_fast_strlen(const char *s)
{
	const __m128i *p = (const void *)((size)s & ~(size)15), zero = _mm_setzero_si128();
	unsigned m = (unsigned)_mm_movemask_epi8(_mm_cmpeq_epi8(_mm_load_si128(p), zero)) >> ((size)s & 15);
	if (m) return (size)__builtin_ctz(m);
	do m = (unsigned)_mm_movemask_epi8(_mm_cmpeq_epi8(_mm_load_si128(++p), zero)); while (!m);
	return (size)((const char *)p - s) + (size)__builtin_ctz(m);
}

int mac32_fast_strcmp(const char *a, const char *b)
{
	const unsigned char *p = (const void *)a, *q = (const void *)b;
	while (*p && *p == *q) p++, q++;
	return *p - *q;
}

size mac32_fast_wcslen(const int *s)
{
	size n = 0;
	while (s[n]) n++;
	return n;
}

char *mac32_fast_strcpy(char *d, const char *s)
{
	return mac32_fast_memmove(d, s, mac32_fast_strlen(s) + 1);
}

char *mac32_fast_strcat(char *d, const char *s)
{
	mac32_fast_strcpy(d + mac32_fast_strlen(d), s);
	return d;
}

char *mac32_fast_strncat(char *d, const char *s, size n)
{
	char *end = d + mac32_fast_strlen(d);
	while (n-- && *s) *end++ = *s++;
	*end = 0;
	return d;
}
// Copies up to the end of s, which may have no room for the terminator, and clears the rest.
char *mac32_fast_strncpy(char *d, const char *s, size n)
{
	size i = 0;
	while (i < n && s[i]) i++;
	mac32_fast_memmove(d, s, i);
	mac32_fast_memset(d + i, 0, n - i);
	return d;
}

int mac32_fast_strncmp(const char *a, const char *b, size n)
{
	for (; n; n--, a++, b++) {
		unsigned char x = (unsigned char)*a, y = (unsigned char)*b;
		if (x != y) return x - y;
		if (!x) break;
	}
	return 0;
}

char *mac32_fast_strchr(const char *s, int c)
{
	for (;; s++) {
		if (*s == (char)c) return (char *)s;
		if (!*s) return 0;
	}
}

char *mac32_fast_strrchr(const char *s, int c)
{
	const char *found = 0;
	do if (*s == (char)c) found = s; while (*s++);
	return (char *)found;
}

typedef int compare(const void *, const void *);
#define NOINLINE __attribute__((noinline)) static

NOINLINE void sort_step4(int *p, size n, compare *cmp, size gap)
{
	int moving;
	for (size i = gap; i < n; i++) {
		size j = i;
		moving = p[i];
		for (; j >= gap && cmp(p + j - gap, &moving) > 0; j -= gap) p[j] = p[j - gap];
		p[j] = moving;
	}
}

NOINLINE void sort_step(char *b, size n, size sz, compare *cmp, char *moving, size gap)
{
	for (size i = gap; i < n; i++) {
		size j = i;
		mac32_fast_memmove(moving, b + i * sz, sz);
		for (; j >= gap && cmp(b + (j - gap) * sz, moving) > 0; j -= gap) mac32_fast_memmove(b + j * sz, b + (j - gap) * sz, sz);
		mac32_fast_memmove(b + j * sz, moving, sz);
	}
}

// A shell sort: the order it leaves equal elements in is the order they are drawn
// in, so keep the steps. The comparator gets a copy of the moving element second.
void mac32_fast_qsort(void *base, size n, size sz, compare *cmp)
{
	if (n < 2 || !sz) return;
	char *moving = sz == 4 ? 0 : __builtin_alloca(sz);
#define STEP(gap) if (n > gap) { if (moving) sort_step(base, n, sz, cmp, moving, gap); else sort_step4(base, n, cmp, gap); }
	STEP(701) STEP(301) STEP(132) STEP(57) STEP(23) STEP(10) STEP(4) STEP(1)
}

// CUtlRBTree::Find for the engine's two font caches, with their LessFunc built in:
// the originals call it through a pointer up to twice a level, 600 times a frame.
// MEMO remembers where each key was. An index is only trusted if that node of this
// very tree is in use and has the key, so a stale one costs a search, nothing more.
struct tree { void *less; const unsigned char *nodes; int allocated, grow; unsigned short root, count, first_free, total; };
struct links { unsigned short left, right, parent, tag; };
struct width_node { struct links l; int ch, abc; };				// COSXFont::abc_cache_t
struct glyph_node { struct links l; unsigned font; int ch; char rest[24]; };	// CFontTextureCache::cacheentry_t
#define MEMO ((unsigned short *)0x5eed0000)	// src/fastlibc.c puts the real address here
static inline unsigned slot(unsigned a, unsigned b) { return ((a ^ b * 0x01000193u) * 0x9e3779b1u) >> 20; }

unsigned mac32_fast_find_char_width(const struct tree *t, const int *key)
{
	const struct width_node *nodes = (const void *)t->nodes, *n;
	unsigned at = slot((unsigned)t, (unsigned)*key), i = MEMO[at];
	if (i < t->total && t->root != 0xffff && nodes[i].ch == *key && nodes[i].l.left != i) return i;
	for (i = t->root; i != 0xffff; i = *key < n->ch ? n->l.left : n->l.right) {
		n = &nodes[i];
		if (n->ch == *key) { MEMO[at] = (unsigned short)i; break; }
	}
	return i;
}

unsigned mac32_fast_find_glyph(const struct tree *t, const unsigned *key)	// ordered by font, then character
{
	const struct glyph_node *nodes = (const void *)t->nodes, *n;
	unsigned at = slot(key[0], key[1]), i = MEMO[at];
	if (i < t->total && t->root != 0xffff && nodes[i].ch == (int)key[1] && nodes[i].font == key[0] && nodes[i].l.left != i) return i;
	i = t->root;
	while (i != 0xffff) {
		n = &nodes[i];
		if (key[0] != n->font) i = key[0] < n->font ? n->l.left : n->l.right;
		else if ((int)key[1] != n->ch) i = (int)key[1] < n->ch ? n->l.left : n->l.right;
		else { MEMO[at] = (unsigned short)i; break; }
	}
	return i;
}

// COSXFont::kerned_abc_cache_t: a character, the one before and the one after
struct kerned_node { struct links l; int ch[3], abc[2]; };
unsigned mac32_fast_find_kerned_width(const struct tree *t, const int *key)
{
	const struct kerned_node *nodes = (const void *)t->nodes, *n;
	const unsigned at = slot((unsigned)t ^ (unsigned)key[0], (unsigned)key[1] * 31 + (unsigned)key[2]);
	unsigned i = MEMO[at];
	if (i < t->total && t->root != 0xffff && nodes[i].ch[0] == key[0] && nodes[i].ch[1] == key[1] && nodes[i].ch[2] == key[2] && nodes[i].l.left != i) return i;
	for (i = t->root; i != 0xffff;) {
		n = &nodes[i];
		const int k = key[0] != n->ch[0] ? 0 : key[1] != n->ch[1] ? 1 : 2;
		if (key[k] == n->ch[k]) { MEMO[at] = (unsigned short)i; break; }
		i = key[k] < n->ch[k] ? n->l.left : n->l.right;
	}
	return i;
}

// The client's ConcatTransforms (drawing only), with the arithmetic of concat_transforms in patches/goldsrc_client_math.c.
void mac32_fast_concat_transforms(const float a[3][4], const float b[3][4], float out[3][4])
{
	__m128d low[3], high[3];
	__m128 rows[3];
	for (int k = 0; k < 3; k++) {
		__m128 r = _mm_loadu_ps(b[k]);
		low[k] = _mm_cvtps_pd(r), high[k] = _mm_cvtps_pd(_mm_movehl_ps(r, r));
	}
	for (int i = 0; i < 3; i++) {
		__m128d x = _mm_cvtps_pd(_mm_load1_ps(&a[i][0])), y = _mm_cvtps_pd(_mm_load1_ps(&a[i][1])), z = _mm_cvtps_pd(_mm_load1_ps(&a[i][2]));
		__m128d l = _mm_add_pd(_mm_add_pd(_mm_mul_pd(x, low[0]), _mm_mul_pd(y, low[1])), _mm_mul_pd(z, low[2]));
		__m128d h = _mm_add_pd(_mm_add_pd(_mm_mul_pd(x, high[0]), _mm_mul_pd(y, high[1])), _mm_mul_pd(z, high[2]));
		__m128d moved = _mm_add_sd(_mm_unpackhi_pd(h, h), _mm_cvtss_sd(_mm_setzero_pd(), _mm_load_ss(&a[i][3])));
		rows[i] = _mm_movelh_ps(_mm_cvtpd_ps(l), _mm_cvtpd_ps(_mm_unpacklo_pd(h, moved)));
	}
	for (int i = 0; i < 3; i++) _mm_storeu_ps(out[i], rows[i]);
}

// Hull checks for patches/goldsrc_exact.c, certain or not at all: where a rounding could
// make extended precision come to another answer, the original goes on.
static inline int same_float(double x, double error, float *out)
{
	float low = (float)(x - error), high = (float)(x + error);
	*out = low;
	return low == high && low != 0;		// 0 has two signs
}
struct clipnode { int plane; short child[2]; };
struct clipplane { float normal[3], dist; unsigned char type, pad[3]; };
struct hull { const struct clipnode *nodes; const struct clipplane *planes; int first, last; };
// 0 in front (or on the plane), 1 behind, 2 unsure: extended precision could see it differently
static inline int behind(const struct clipplane *plane, const float *p)
{
	double t, unsure = 0;
	if (plane->type <= 2) t = (double)p[plane->type] - plane->dist;		// the sign of one difference is always right
	else {
		double x = (double)plane->normal[0] * p[0], y = (double)plane->normal[1] * p[1], z = (double)plane->normal[2] * p[2], d = plane->dist;
		t = x + y + z - d;
		unsure = (__builtin_fabs(x) + __builtin_fabs(y) + __builtin_fabs(z) + __builtin_fabs(d)) * 0x1p-48;
		if (!(__builtin_fabs(t) > unsure)) return 2;
	}
	return t < 0 ? 1 : t >= 0 ? 0 : 2;
}
int mac32_fast_hull_point(const struct hull *hull, int num, const float *p)
{
	if (hull->first >= hull->last) return -1;
	while (num >= 0) {
		if (num < hull->first || num > hull->last) break;	// the original reports it
		const struct clipnode *node = &hull->nodes[num];
		int side = behind(&hull->planes[node->plane], p);
		if (side == 2) break;
		num = node->child[side];
	}
	return num;
}


// The whole of PM_RecursiveHullCheck. The trace is written only when every step was certain.
struct trace { int allsolid, startsolid, inopen, inwater; float fraction, end[3], normal[3], dist; };
enum { SOLID = -2, EMPTY = -1, UNSURE = 2 };
static inline double mag(double x) { return __builtin_fabs(x); }
static inline int point_between(const float *a, const float *b, double part, float *out)
{
	for (int i = 0; i < 3; i++) {
		double from = a[i], way = (double)b[i] - from, step = part * way;
		if (step == 0) { out[i] = (float)(from + step); continue; }
		if (!same_float(from + step, (mag(from) + mag(b[i])) * 0x1p-50, &out[i])) return 0;
	}
	return 1;
}
static inline int fraction_between(float a, double way, double part, float *out)
{
	double step = part * way;
	if (step == 0) { *out = (float)(a + step); return 1; }
	return same_float(a + step, (mag(a) + mag(step)) * 0x1p-50, out);
}
static double height(const struct clipplane *plane, const float *p, double *error)	// above the plane
{
	double d = plane->dist;
	if (plane->type <= 2) {
		*error = (mag(p[plane->type]) + mag(d)) * 0x1p-52;
		return p[plane->type] - d;
	}
	double x = (double)plane->normal[0] * p[0], y = (double)plane->normal[1] * p[1], z = (double)plane->normal[2] * p[2];
	*error = (mag(x) + mag(y) + mag(z) + mag(d)) * 0x1p-50;
	return x + y + z - d;
}
int mac32_fast_hull_point(const struct hull *hull, int num, const float *p);
static int hull_trace(const struct hull *hull, int num, float af, float bf, const float *a, const float *b, struct trace *trace)
{
	for (;;) {
		if (num < 0) {
			if (num == SOLID) { trace->startsolid = 1; return 1; }
			trace->allsolid = 0;
			if (num == EMPTY) trace->inopen = 1;
			else trace->inwater = 1;
			return 1;
		}
		if (num < hull->first || num > hull->last) return UNSURE;	// the original reports it
		const struct clipnode *node = &hull->nodes[num];
		const struct clipplane *plane = &hull->planes[node->plane];
		int side = behind(plane, a), other = behind(plane, b);
		if (side == UNSURE || other == UNSURE) return UNSURE;
		if (side == other) { num = node->child[side]; continue; }

		// the ends are on two sides: up to 1/32 before the plane first
		double wrong_a, wrong_b, high_a = height(plane, a, &wrong_a), high_b = height(plane, b, &wrong_b);
		double over = side ? high_a + 0.03125 : high_a - 0.03125, all = high_a - high_b, part = over / all;
		float f, mid[3], midf;
		double wrong = (wrong_a * 2 + mag(part) * (wrong_a + wrong_b) * 2) / mag(all) + mag(part) * 0x1p-50;
		if (!(wrong < 0x1p-26)) return UNSURE;
		if (over == 0) {
			// just 1/32 off the plane, as a player stands on a floor: the original's part
			// is this same zero if nothing was rounded on the way to it
			if (plane->type > 2) return UNSURE;
			if (high_a + plane->dist != a[plane->type] || a[plane->type] - high_a != plane->dist) return UNSURE;
			f = (float)part;
		} else if (part + wrong < 0) f = 0;
		else if (part - wrong > 1) f = 1;
		else {
			if (!same_float(part, wrong, &f)) return UNSURE;
			if (f < 0) f = 0;
			if (f > 1) f = 1;
		}
		double way = (double)bf - af;		// exact, or nearly: both are fractions
		if (!point_between(a, b, f, mid) || !fraction_between(af, way, f, &midf)) return UNSURE;
		int go_on = hull_trace(hull, node->child[side], af, midf, a, mid, trace);
		if (go_on != 1) return go_on;
		int there = mac32_fast_hull_point(hull, node->child[!side], mid);
		if (there >= 0) return UNSURE;
		if (there != SOLID) {
			num = node->child[!side];
			af = midf;
			// the rest goes from mid, which has to outlive this turn of the loop
			return hull_trace(hull, num, af, bf, mid, b, trace);
		}
		if (trace->allsolid) return 0;
		for (int i = 0; i < 3; i++) trace->normal[i] = side ? 0 - plane->normal[i] : plane->normal[i];
		trace->dist = side ? -plane->dist : plane->dist;
		float short_way;
		if (way == 0) short_way = (float)way;
		else if (!same_float(way, mag(way) * 0x1p-52, &short_way)) return UNSURE;
		while ((there = mac32_fast_hull_point(hull, hull->first, mid)) == SOLID) {
			if (!same_float(f + -0.05, 0x1p-52, &f)) return UNSURE;
			if (f < 0) return UNSURE;	// the original reports it
			if (!fraction_between(af, short_way, f, &midf) || !point_between(a, b, f, mid)) return UNSURE;
		}
		if (there >= 0) return UNSURE;
		trace->fraction = midf;
		for (int i = 0; i < 3; i++) trace->end[i] = mid[i];
		return 0;
	}
}
int mac32_fast_hull_trace(const struct hull *hull, int num, float af, float bf, const float *a, const float *b, struct trace *trace)
{
	if (num >= 0 && hull->first >= hull->last) return UNSURE;
	struct trace t = *trace;
	int go_on = hull_trace(hull, num, af, bf, a, b, &t);
	if (go_on != UNSURE) *trace = t;
	return go_on;
}

// The loop of _PM_PlayerTrace over the things a player can bump into, from number i on.
// frame is the original's: its arguments, and the nearest hit so far. Returns the first
// one that is left to the original (it turns, has a studio hull, or a rounding matters).
struct player_trace { struct trace t; int ent; float velocity[3]; int hitgroup; };
struct trace_globals { char *const *pmove; const float (*mins)[3], (*maxs)[3]; const struct hull *box; struct clipplane *box_planes; };
int mac32_fast_player_trace(char *frame, int i, const struct trace_globals *g)
{
	const float *start = *(const float **)(frame + 0xc), *end = *(const float **)(frame + 0x10);
	int flags = *(int *)(frame + 0x14), count = *(int *)(frame + 0x18), ignore = *(int *)(frame + 0x20);
	struct player_trace *nearest = (struct player_trace *)(frame - 0x108);
	const char *things = *(const char **)(frame + 0x1c);
	if (*(int *)(frame + 0x24)) return i;			// asks a function which ones to ignore
	int use = *(const int *)(*g->pmove + 0xbc);
	for (; i < count; i++) {
		if (i && flags & 8) return i;			// the world only
		if (i == ignore) continue;
		const char *thing = things + i * 0xe0, *model = *(const char *const *)(thing + 0x30), *studio = *(const char *const *)(thing + 0x34);
		const float *origin = (const float *)(thing + 0x24);
		int solid = *(const int *)(thing + 0x60);
		if (model && !solid && *(const int *)(thing + 0x64)) continue;
		if (flags & 4 && *(const int *)(thing + 0x68)) continue;
		const float *turn = (const float *)(thing + 0x54);
		if (solid == 4 && !(turn[0] == 0 && turn[1] == 0 && turn[2] == 0)) return i;
		float a[3], b[3];
		const struct hull *hull;
		if (model) {
			hull = (const struct hull *)(model + (use == 1 ? 0x148 : use == 2 ? 0xd0 : use == 3 ? 0x120 : 0xf8));
			const float *low = (const float *)(hull + 1);		// clip_mins
			for (int k = 0; k < 3; k++) {
				double shift = (double)low[k] - g->mins[use][k], offset = shift + origin[k];
				double x = start[k] - offset, y = end[k] - offset;
				if (shift == 0) { a[k] = (float)x, b[k] = (float)y; continue; }		// rounded once
				double wrong = (mag(low[k]) + mag(g->mins[use][k]) + mag(origin[k])) * 0x1p-50;
				if (!same_float(x, wrong + mag(start[k]) * 0x1p-50, &a[k]) || !same_float(y, wrong + mag(end[k]) * 0x1p-50, &b[k])) return i;
			}
		} else {
			if (studio) {
				if (flags & 1) continue;
				if (*(const int *)(studio + 0x44) == 3 && (studio[0x51] & 2 || (use == 2 && !(flags & 2)))) return i;
			}
			const float *low = (const float *)(thing + 0x38), *high = (const float *)(thing + 0x44);
			for (int k = 0; k < 3; k++) {
				g->box_planes[2 * k].dist = high[k] - g->mins[use][k];
				g->box_planes[2 * k + 1].dist = low[k] - g->maxs[use][k];
				a[k] = start[k] - origin[k], b[k] = end[k] - origin[k];
			}
			hull = g->box;
		}
		if (hull->first >= hull->last) return i;
		struct player_trace t = { .t = { .allsolid = 1, .fraction = 1, .end = { end[0], end[1], end[2] } } };
		if (hull_trace(hull, hull->first, 0, 1, a, b, &t.t) == UNSURE) return i;
		if (t.t.allsolid) t.t.startsolid = 1;
		if (t.t.startsolid) t.t.fraction = 0;
		if (!(nearest->t.fraction > t.t.fraction)) continue;
		if (t.t.fraction != 1 && !point_between(start, end, t.t.fraction, t.t.end)) return i;
		t.ent = i;
		*nearest = t;
	}
	return i;
}

// Widens the box a predicted command has looked at (goldsrc_moves.c)
struct moves_box { char *const *pmove; float low[3], high[3]; int unsafe; };
void mac32_fast_moves_box(struct moves_box *box, const float *a, const float *b)
{
	if (*(const int *)(*box->pmove + 0xbc) == 2) box->unsafe = 1;	// traces that may test limbs, not boxes
	for (int k = 0; k < 3; k++) {
		float low = a[k] < b[k] ? a[k] : b[k], high = a[k] < b[k] ? b[k] : a[k];
		if (!(low > -65536) || !(high < 65536) || a[k] != a[k] || b[k] != b[k]) box->unsafe = 1;
		if (low < box->low[k]) box->low[k] = low;
		if (high > box->high[k]) box->high[k] = high;
	}
}

// The client's VectorNormalize (goldsrc_move_math.c), once its x87 has the length:
// 1 when v is now divided by it exactly as the original does, 0 to let x87 do it
int mac32_fast_normalize(float *v)
{
	double x = v[0], y = v[1], z = v[2], length = __builtin_sqrt(x * x + y * y + z * z);
	if (!(length > 0) || !(length < 1e300)) return 0;		// zero, infinite or NaN
	float out[3];
	for (int i = 0; i < 3; i++) {
		double q = v[i] / length;
		if (v[i] == 0) out[i] = v[i];
		else if (!same_float(q, mag(q) * 0x1p-50, &out[i])) return 0;
	}
	v[0] = out[0], v[1] = out[1], v[2] = out[2];
	return 1;
}

// PM_CheckVelocity has nothing to do: no coordinate is infinite or NaN and the speed is within the limit
int mac32_fast_velocity_fine(const char *const *pmove)
{
	const char *p = *pmove;
	const float *origin = (const float *)(p + 0x38), *velocity = (const float *)(p + 0x5c);
	float limit = *(const float *)(*(const char *const *)(p + 0x4f4f0) + 0x34);
	for (int i = 0; i < 3; i++) {
		unsigned o, v;
		__builtin_memcpy(&o, &origin[i], 4), __builtin_memcpy(&v, &velocity[i], 4);
		if ((o & 0x7f800000) == 0x7f800000 || (v & 0x7f800000) == 0x7f800000) return 0;
		if (!(velocity[i] <= limit) || !(velocity[i] >= -limit)) return 0;
	}
	return 1;
}

// VectorMA: out = a + scale * b. 0 if a rounding could differ from the original's, which then runs.
int mac32_fast_vector_ma(const float *a, float scale, const float *b, float *out)
{
	float r[3];
	unsigned to_a = (unsigned)((const char *)out - (const char *)a), to_b = (unsigned)((const char *)out - (const char *)b);
	if ((to_a && to_a + 11 < 23) || (to_b && to_b + 11 < 23)) return 0;	// partly the same memory
	for (int i = 0; i < 3; i++) {
		double x = a[i], step = (double)scale * b[i];		// exact
		if (step == 0) { r[i] = (float)(x + step); continue; }
		if (!same_float(x + step, (__builtin_fabs(x) + __builtin_fabs(step)) * 0x1p-51, &r[i])) return 0;
	}
	for (int i = 0; i < 3; i++) out[i] = r[i];
	return 1;
}

// InterpolateAngles: start and end from -180 to 180, out = the short way from one to the other.
// 0, with nothing written, if a rounding could differ from the original's, which then runs.
int mac32_fast_interpolate_angles(float *start, float *end, float *out, float part)
{
	unsigned from = (unsigned)((const char *)start - (const char *)end), to_start = (unsigned)((const char *)out - (const char *)start),
	         to_end = (unsigned)((const char *)out - (const char *)end);
	if ((from && from + 11 < 23) || (to_start && to_start + 11 < 23) || (to_end && to_end + 11 < 23)) return 0;	// partly the same memory
	if (!(mag(part) < 1e6)) return 0;
	float s[3], e[3], r[3];
	for (int i = 0; i < 3; i++) {
		if (!(mag(start[i]) <= 540) || !(mag(end[i]) <= 540)) return 0;		// exact this far
		s[i] = start[i] > 180 ? start[i] - 360 : start[i] < -180 ? start[i] + 360 : start[i];
		e[i] = end[i] > 180 ? end[i] - 360 : end[i] < -180 ? end[i] + 360 : end[i];
		double a = s[i], b = e[i], way = b - a, back = way - b;
		if ((b - (way - back)) + (-a - back) != 0) return 0;			// what way lost
		if (way > 180) way -= 360;
		else if (way < -180) way += 360;
		double step = way * part, sum = a + step, error = (mag(a) + mag(step)) * 0x1p-50;
		if (step == 0) { r[i] = (float)sum; continue; }
		if (!(mag(mag(sum) - 180) > error)) return 0;
		if (sum > 180) sum -= 360, error += mag(sum) * 0x1p-50;
		else if (sum < -180) sum += 360, error += mag(sum) * 0x1p-50;
		if (!same_float(sum, error, &r[i])) return 0;
	}
	for (int i = 0; i < 3; i++) start[i] = s[i];
	for (int i = 0; i < 3; i++) end[i] = e[i];
	for (int i = 0; i < 3; i++) out[i] = r[i];
	return 1;
}

// ---- the light on models (patches/goldsrc_light.c) ----
// GoldSrc's own functions with doubles in place of x87's 80 bits, every operation in the same order.

struct texinfo { float s[4], t[4]; };
struct surface {
	int a[2], flags, b[2];
	short from[2], extents[2];
	int c[4];
	struct texinfo *texinfo;
	int d[3];
	unsigned char styles[4];
	int e[5];
	unsigned char *samples;
	int f;
};
struct node {
	int contents, a[8];
	const float *plane;
	struct node *children[2];
	unsigned short first, count;
};
typedef char surface_size[sizeof(struct surface) == 0x5c && __builtin_offsetof(struct surface, texinfo) == 0x2c && __builtin_offsetof(struct surface, styles) == 0x3c && __builtin_offsetof(struct surface, samples) == 0x54 ? 1 : -1];
typedef char node_size[__builtin_offsetof(struct node, plane) == 0x24 && __builtin_offsetof(struct node, count) == 0x32 ? 1 : -1];

// Which child of the node the line starts in. 1 if it crosses the plane, at mid.
static inline int crosses(const struct node *node, const float *start, const float *end, int *side, float *mid)
{
	const float *plane = node->plane;
	__m128d x = _mm_cvtps_pd(_mm_unpacklo_ps(_mm_load_ss(start), _mm_load_ss(end))),
	        y = _mm_cvtps_pd(_mm_unpacklo_ps(_mm_load_ss(start + 1), _mm_load_ss(end + 1))),
	        z = _mm_cvtps_pd(_mm_unpacklo_ps(_mm_load_ss(start + 2), _mm_load_ss(end + 2)));
	__m128d d = _mm_sub_pd(_mm_add_pd(_mm_add_pd(_mm_mul_pd(x, _mm_set1_pd(plane[0])), _mm_mul_pd(y, _mm_set1_pd(plane[1]))),
	                                  _mm_mul_pd(z, _mm_set1_pd(plane[2]))), _mm_set1_pd(plane[3]));
	int behind = _mm_movemask_pd(_mm_cmplt_pd(d, _mm_setzero_pd()));	// 1: the start, 2: the end
	*side = behind & 1;
	if (behind == 0 || behind == 3) return 0;
	double front = _mm_cvtsd_f64(d), part = front / (front - _mm_cvtsd_f64(_mm_unpackhi_pd(d, d)));
	for (int i = 0; i < 3; i++) mid[i] = (float)(((double)end[i] - start[i]) * part + start[i]);
	return 1;
}
// Is the point on the surface? at: where, from the surface's corner
static inline int on_surface(const struct surface *s, const float *mid, int *at)
{
	const float *u = s->texinfo->s, *v = s->texinfo->t;
#define BOTH(i) _mm_cvtps_pd(_mm_unpacklo_ps(_mm_load_ss(u + i), _mm_load_ss(v + i)))
	__m128d d = _mm_add_pd(_mm_add_pd(_mm_add_pd(_mm_mul_pd(_mm_set1_pd(mid[0]), BOTH(0)), _mm_mul_pd(_mm_set1_pd(mid[1]), BOTH(1))),
	                                  _mm_mul_pd(_mm_set1_pd(mid[2]), BOTH(2))), BOTH(3));
#undef BOTH
	__m128i whole = _mm_cvttpd_epi32(d);
	at[0] = _mm_cvtsi128_si32(whole) - s->from[0];
	at[1] = _mm_cvtsi128_si32(_mm_shuffle_epi32(whole, 1)) - s->from[1];
	return at[0] >= 0 && at[1] >= 0 && at[0] <= s->extents[0] && at[1] <= s->extents[1];
}

struct lights { float *spot; const float **plane; char *client; const int *styles; };	// lightspot, lightplane, cl, d_lightstylevalue
enum { WORLDMODEL = 0x1a34ec, SURFACES = 0xb4 };

// RecursiveLightPoint: 0 and no colour if the line meets nothing lit
int mac32_fast_light_point(const struct lights *g, unsigned *colour, const struct node *node, const float *start, const float *end)
{
	float mid[3], from[3];
	int side;
	for (;; node = node->children[side]) {
		if (node->contents < 0) break;
		if (!crosses(node, start, end, &side, mid)) continue;
		if (mac32_fast_light_point(g, colour, node->children[side], start, mid)) return 1;
		for (int i = 0; i < 3; i++) g->spot[i] = mid[i];
		*g->plane = node->plane;
		const struct surface *s = *(const struct surface **)(*(char **)(g->client + WORLDMODEL) + SURFACES) + node->first;
		for (int n = node->count; n--; s++) {
			int at[2];
			if ((s->flags & 0x20) || !on_surface(s, mid, at)) continue;
			if (!s->samples) { colour[0] = colour[1] = colour[2] = colour[3] = 0; return 0; }
			int width = (s->extents[0] >> 4) + 1, size = width * ((s->extents[1] >> 4) + 1) * 3;
			const unsigned char *sample = s->samples + 3 * ((at[1] >> 4) * width + (at[0] >> 4));
			unsigned r = 0, g8 = 0, b = 0;
			for (int i = 0; i < 4 && s->styles[i] != 255; i++, sample += size) {
				unsigned scale = (unsigned)g->styles[s->styles[i]];
				r += sample[0] * scale, g8 += sample[1] * scale, b += sample[2] * scale;
			}
			r >>= 8;
			colour[0] = r ? r : 1, colour[1] = g8 >> 8, colour[2] = b >> 8, colour[3] = 0;
			return 1;
		}
		for (int i = 0; i < 3; i++) from[i] = mid[i];
		start = from;
		side ^= 1;
	}
	colour[0] = colour[1] = colour[2] = colour[3] = 0;
	return 0;
}

// SurfaceAtPoint: the first surface the line meets
const struct surface *mac32_fast_surface_at(const char *model, const struct node *node, const float *start, const float *end)
{
	float mid[3], from[3];
	int side;
	for (;; node = node->children[side]) {
		if (node->contents < 0) return 0;
		if (!crosses(node, start, end, &side, mid)) continue;
		const struct surface *s = mac32_fast_surface_at(model, node->children[side], start, mid);
		if (s) return s;
		s = *(const struct surface **)(model + SURFACES) + node->first;
		for (int n = node->count; n--; s++) {
			int at[2];
			if (on_surface(s, mid, at)) return s;
		}
		for (int i = 0; i < 3; i++) from[i] = mid[i];
		start = from;
		side ^= 1;
	}
}

// The loop of R_GLStudioDrawPoints that calls R_LightStrength for every point.
struct strengths { const int *now; int *ages; const int *count; const float (*lights)[3][3]; void (*original)(int bone, const float *point, float *out); };
void mac32_fast_light_strengths(const struct strengths *g, const unsigned char *bones, const float *points, float *out, int n)
{
	int now = *g->now, count = *g->count;
	if (count <= 0) {
		for (int i = 0; i < n; i++) g->ages[bones[i]] = now;
		return;
	}
	for (int i = 0; i < n; i++, points += 3, out += 12) {
		int bone = bones[i];
		if (g->ages[bone] != now) { g->original(bone, points, out); continue; }
		for (int k = 0; k < count; k++) {
			for (int j = 0; j < 3; j++) out[4 * k + j] = points[j] - g->lights[bone][k][j];
			out[4 * k + 3] = 0;
		}
	}
}

void mac32_fast_bzero(void *d, size n) { mac32_fast_memset(d, 0, n); }
void mac32_fast___bzero(void *d, size n) { mac32_fast_memset(d, 0, n); }

int mac32_fast_wcscmp(const int *a, const int *b)
{
	while (*a == *b && *a) a++, b++;
	return (int)((unsigned)*a - (unsigned)*b);
}

// 64-bit division, which i386 compilers leave to a function. Written with / it would call itself.
typedef unsigned long long wide;
static inline unsigned divide(unsigned high, unsigned low, unsigned by, unsigned *rest)	// high < by
{
	unsigned q;
	__asm__("divl %4" : "=a"(q), "=d"(*rest) : "a"(low), "d"(high), "r"(by));
	return q;
}
static inline wide divide_wide(wide a, wide b, wide *rest)
{
	unsigned r, high = (unsigned)(a >> 32), by = (unsigned)b;
	if (!(b >> 32)) {
		unsigned q = 0;
		if (high >= by) q = divide(0, high, by, &high);
		unsigned low = divide(high, (unsigned)a, by, &r);
		*rest = r;
		return (wide)q << 32 | low;
	}
	// One digit, estimated from the top 32 bits of b: at most one too large (Hacker's Delight, divlu)
	unsigned s = (unsigned)__builtin_clz((unsigned)(b >> 32));
	unsigned q = divide((unsigned)(a >> 33), (unsigned)(a >> 1), (unsigned)(b << s >> 32), &r);
	q = q >> (31 - s);
	if (q) q--;
	wide left = a - (wide)q * b;
	if (left >= b) q++, left -= b;
	*rest = left;
	return q;
}
wide mac32_fast___udivdi3(wide a, wide b) { wide rest; return divide_wide(a, b, &rest); }
wide mac32_fast___umoddi3(wide a, wide b) { wide rest; divide_wide(a, b, &rest); return rest; }

// The rest of a division is always a double, so there is one right answer.
static inline double without_sign(double x) { return _mm_cvtsd_f64(_mm_andnot_pd(_mm_set_sd(-0.0), _mm_set_sd(x))); }
double mac32_fast_fmod(double x, double y)
{
	double a = without_sign(x), b = without_sign(y), r;
	if (!(a < __builtin_inf()) || !(b > 0)) return x * y / (x * y);
	if (a < b) return x;
	if (a < 0x1p30 * b && a < 0x1p900) {
		// q * b as the sum of two doubles, by halves of 26 bits (Dekker). a minus it is exact;
		// when the division rounded up to the next q, that is negative and lacks one b.
		double q = (double)(int)(a / b), t = 0x8000001p0 * b, high = t - (t - b), low = b - high, p = q * b;
		double u = 0x8000001p0 * q, upper = u - (u - q), rest = q - upper;
		double tail = ((upper * high - p) + upper * low + rest * high) + rest * low;
		r = (a - p) - tail;
		if (r < 0) r += b;
	} else {
		double t = b;
		while (t <= a * 0.5) t += t;
		for (r = a; ; t *= 0.5) {
			if (r >= t) r -= t;
			if (t == b) break;
		}
	}
	return x < 0 ? -r : r;
}

// quaternion_matrix_math of patches/bone_math.h
void mac32_fast_quaternion_matrix(const float *q, float (*m)[4])
{
	const double x = q[0], y = q[1], z = q[2], w = q[3];
	const double xx = 2 * x * x, xy = 2 * x * y, xz = 2 * x * z, yy = 2 * y * y, yz = 2 * y * z, zz = 2 * z * z;
	const double wx = 2 * w * x, wy = 2 * w * y, wz = 2 * w * z;
	m[0][0] = (float)(1.0 - yy - zz), m[0][1] = (float)(xy - wz), m[0][2] = (float)(xz + wy);
	m[1][0] = (float)(xy + wz), m[1][1] = (float)(1.0 - xx - zz), m[1][2] = (float)(yz - wx);
	m[2][0] = (float)(xz - wy), m[2][1] = (float)(yz + wx), m[2][2] = (float)(1.0 - xx - yy);
}

char *mac32_fast_strstr(const char *hay, const char *needle)
{
	const unsigned char first = (unsigned char)*needle;
	if (!first) return (char *)hay;
	for (const unsigned char *h = (const unsigned char *)hay; *h; h++) {
		if (*h != first) continue;
		const unsigned char *a = h + 1, *b = (const unsigned char *)needle + 1;
		while (*b && *a == *b) a++, b++;
		if (!*b) return (char *)h;
	}
	return 0;
}

int *mac32_fast_wcschr(const int *s, int c)
{
	for (;; s++) {
		if (*s == c) return (int *)s;
		if (!*s) return 0;
	}
}

int mac32_fast_atoi(const char *s)
{
	const unsigned char *p = (const unsigned char *)s;
	while (*p == ' ' || (unsigned)(*p - '\t') <= 4) p++;
	int neg = 0;
	if (*p == '-') neg = 1, p++;
	else if (*p == '+') p++;
	unsigned long long acc = 0;
	const unsigned long long q = 922337203685477580ull;
	const unsigned last = neg ? 8u : 7u;
	while ((unsigned)(*p - '0') <= 9) {
		unsigned d = (unsigned)(*p++ - '0');
		if (acc > q || (acc == q && d > last)) return neg ? 0 : -1;
		acc = acc * 10 + d;
	}
	return neg ? (int)(-(long long)acc) : (int)acc;
}

// ASCII fast path for mbstowcs; returns ~0u if any byte has bit 7 set.
unsigned mac32_fast_mbstowcs_ascii(int *d, const unsigned char *s, size n)
{
	if (!d) {
		size i = 0;
		for (;; i++) {
			unsigned c = s[i];
			if (c >= 0x80) return ~0u;
			if (!c) return i;
		}
	}
	for (size i = 0; i < n; i++) {
		unsigned c = s[i];
		if (c >= 0x80) return ~0u;
		d[i] = (int)c;
		if (!c) return i;
	}
	return n;
}

// Fast path for sscanf(s, "%i %i %i", &a, &b, &c) and "%d %d %d" (used by GoldSrc Draw_String).
// Returns 3 on clean decimal match, or -1 to fall back to host sscanf without touching a/b/c.
int mac32_fast_sscanf_3i(const char *s, const char *fmt, int *a, int *b, int *c)
{
	unsigned char f0 = (unsigned char)fmt[0];
	if (f0 != '%') return -1;
	unsigned char spec = (unsigned char)fmt[1];
	if (spec != 'i' && spec != 'd') return -1;
	if (fmt[2] != ' ' || fmt[3] != '%' || (unsigned char)fmt[4] != spec ||
	    fmt[5] != ' ' || fmt[6] != '%' || (unsigned char)fmt[7] != spec || fmt[8] != 0)
		return -1;
	const unsigned char *p = (const unsigned char *)s;
	int out[3];
	for (int k = 0; k < 3; k++) {
		while (*p == ' ' || (unsigned)(*p - '\t') <= 4) p++;
		int neg = 0;
		if (*p == '-') neg = 1, p++;
		else if (*p == '+') p++;
		unsigned d0 = (unsigned)(*p - '0');
		if (d0 > 9) return -1;
		// For %i, let host sscanf handle octal (0...) and hex (0x/0X...) prefixes.
		if (spec == 'i' && d0 == 0 && ((unsigned)(p[1] - '0') <= 9 || p[1] == 'x' || p[1] == 'X'))
			return -1;
		unsigned acc = d0, digits = 1;
		p++;
		while ((unsigned)(*p - '0') <= 9) {
			if (++digits > 9) return -1;		// let host handle >=10-digit / overflow
			acc = acc * 10 + (unsigned)(*p++ - '0');
		}
		out[k] = neg ? -(int)acc : (int)acc;
	}
	*a = out[0];
	*b = out[1];
	*c = out[2];
	return 3;
}

// Of two zeros the first, as the host has it.
float mac32_fast_fminf(float a, float b) { return a != a ? b : b != b ? a : b < a ? b : a; }
float mac32_fast_fmaxf(float a, float b) { return a != a ? b : b != b ? a : b > a ? b : a; }

// From 2^52 up every double is whole; below, adding that rounds to a whole number.
static inline double whole(double x, int up)
{
	double a = without_sign(x);
	if (!(a < 0x1p52)) return x;
	__m128d sign = _mm_and_pd(_mm_set_sd(-0.0), _mm_set_sd(x));
	double big = _mm_cvtsd_f64(_mm_or_pd(_mm_set_sd(0x1p52), sign)), r = (x + big) - big;
	if (up ? r < x : r > x) r += up ? 1 : -1;
	return _mm_cvtsd_f64(_mm_or_pd(_mm_set_sd(r), sign));		// -0.5 goes up to -0
}
double mac32_fast_floor(double x) { return whole(x, 0); }
double mac32_fast_ceil(double x) { return whole(x, 1); }
float mac32_fast_floorf(float x) { return (float)whole(x, 0); }
float mac32_fast_ceilf(float x) { return (float)whole(x, 1); }

// What fsincos and two stores as float leave behind, for src/sincos.c. In double, with
// the polynomials of FreeBSD's k_sin.c and k_cos.c (Copyright (C) 1993 by Sun
// Microsystems, Inc.; "Permission to use, copy, modify, and distribute this software is
// freely granted, provided that this notice is preserved."). Where the last bit of the
// float is not certain, fsincos itself decides. Every register is kept.
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wexcessive-regsave"	// all it calls is inlined
__attribute__((no_caller_saved_registers)) void mac32_fast_sincos(const double *at, float *sine, float *cosine)
{
	double x = *at;
	if (x == 0) { *sine = (float)x, *cosine = 1; return; }
	if (without_sign(x) < 0x1p19) {
		double turns = x * 6.36619772367581382433e-01;
		int n = _mm_cvtsd_si32(_mm_set_sd(turns));		// to the nearest
		double q = n, a = x - q * 1.57079632673412561417e+00, b = q * 6.07710050650619224932e-11;
		double y = a - b, tail = (a - y) - b, z = y * y;
		double r = 8.33333333332248946124e-03 + z * (-1.98412698298579493134e-04 + z * (2.75573137070700676789e-06 + z * (-2.50507602534068634195e-08 + z * 1.58969099521155010221e-10)));
		double s = y - ((z * (0.5 * tail - z * y * r) - tail) - z * y * -1.66666666666666324348e-01);
		double c = z * (4.16666666666666019037e-02 + z * (-1.38888888888741095749e-03 + z * (2.48015872894767294178e-05 + z * (-2.75573143513906633035e-07 + z * (2.08757232129817482790e-09 + z * -1.13596475577881948265e-11)))));
		double half = 0.5 * z, w = 1 - half;
		c = w + (((1 - w) - half) + (z * c - y * tail));
		// fsincos divides by a pi of 66 bits, which shows where the result is near 0
		double lost = without_sign(q) * 0x1p-64;
		float fs, fc;
		if (same_float(s, without_sign(s) * 0x1p-51 + lost, &fs) & same_float(c, without_sign(c) * 0x1p-51 + lost, &fc)) {
			float first = n & 1 ? fc : fs, second = n & 1 ? fs : fc;
			*sine = n & 2 ? -first : first;
			*cosine = (n + 1) & 2 ? -second : second;
			return;
		}
	}
	__asm__ volatile("fldl %2\n\tfsincos\n\tfstps %1\n\tfstps %0" : "=m"(*sine), "=m"(*cosine) : "m"(*at) : "st", "st(1)");
}
#pragma clang diagnostic pop

// ---- threads -----------------------------------------------------------------
// The state of a mutex is in the guest's own object (src/pthread.c describes it), so
// one nobody waits for is taken and given back here. -1: the host has to do it.
struct mutex { unsigned sig, unused[3], state; void *volatile owner; unsigned count, type; };
struct cond { unsigned sig, unused[3]; volatile unsigned waiters; };
struct words { void *self; struct bin *cache; };	// the first of a thread's values, see src/cpu.c
#define STACK_WORDS ((struct words *const volatile *)0x5eec0000)	// src/fastlibc.c puts the real address here
#define WORDS STACK_WORDS[(size)__builtin_frame_address(0) >> 12]
#define MUTEX_SIG 0x4d334d58u
#define COND_SIG 0x4d334358u

int mac32_fast_pthread_mutex_lock(struct mutex *m)
{
	const struct words *mine = WORDS;
	void *me = mine ? mine->self : 0;
	if (m->sig != MUTEX_SIG || !me) return -1;
	if (__sync_bool_compare_and_swap(&m->state, 0, 1)) { m->owner = me; return 0; }
	if (m->owner != me || m->type != 2) return -1;	// PTHREAD_MUTEX_RECURSIVE
	m->count++;
	return 0;
}

int mac32_fast_pthread_mutex_trylock(struct mutex *m)
{
	return mac32_fast_pthread_mutex_lock(m);	// the host tells a busy one from a new one
}

int mac32_fast_pthread_mutex_unlock(struct mutex *m)
{
	const struct words *mine = WORDS;
	void *me = mine ? mine->self : 0;
	if (m->sig != MUTEX_SIG || !me || m->owner != me) return -1;
	if (m->count) { m->count--; return 0; }
	m->owner = 0;
	if (__sync_bool_compare_and_swap(&m->state, 1, 0)) return 0;
	m->owner = me;
	return -1;
}

// A waiter counts itself before it lets go of the mutex.
int mac32_fast_pthread_cond_signal(struct cond *c)
{
	__sync_synchronize();
	return c->sig == COND_SIG && !c->waiters ? 0 : -1;
}
int mac32_fast_pthread_cond_broadcast(struct cond *c) { return mac32_fast_pthread_cond_signal(c); }

// Blocks as src/lowmem.c makes them: a header with size, class and a mark of 4 bytes
// each, and in a free one the next of its kind. 0 and -1: the host has to do it.
struct bin { void *head; unsigned count, most, pad; };
#define MAGIC 0x6d616c6c
void *mac32_fast_malloc(size n)
{
	const struct words *mine = WORDS;
	if (n - 1 >= 2048 || !mine || !mine->cache) return 0;
	struct bin *b = &mine->cache[(n + 15) / 16];
	unsigned *p = b->head;
	if (!p) return 0;
	b->head = *(void **)p;
	b->count--;
	p[-2] = MAGIC;
	return p;
}
int mac32_fast_free(unsigned *p)
{
	const struct words *mine = WORDS;
	if (!p) return 0;
	if (!mine || !mine->cache || p[-2] != MAGIC || p[-3] > 128) return -1;
	struct bin *b = &mine->cache[p[-3]];
	if (b->count >= b->most) return -1;
	p[-2] = 0;
	*(void **)p = b->head;
	b->head = p;
	b->count++;
	return 0;
}

int mac32_fast_OSAtomicAdd32(int n, volatile int *p) { return __sync_add_and_fetch(p, n); }
int mac32_fast_OSAtomicIncrement32(volatile int *p) { return __sync_add_and_fetch(p, 1); }
int mac32_fast_OSAtomicDecrement32(volatile int *p) { return __sync_sub_and_fetch(p, 1); }
int mac32_fast_OSAtomicCompareAndSwap32(int old, int new, volatile int *p) { return __sync_bool_compare_and_swap(p, old, new); }
int mac32_fast_OSAtomicCompareAndSwap64(long long old, long long new, volatile long long *p)
{
	unsigned lo = old, hi = old >> 32;
	unsigned char same;
	__asm__ volatile("lock cmpxchg8b %1; sete %0" : "=q"(same), "+m"(*p), "+a"(lo), "+d"(hi) : "b"((unsigned)new), "c"((unsigned)(new >> 32)) : "cc");
	return same;
}
void mac32_fast_OSMemoryBarrier(void) { __sync_synchronize(); }

// ---- small math ---------------------------------------------------------------
// The ones up to fmodf are exact. The others are within two units of a double's last
// place. Those that answer with a float round that correctly, which the host's do not
// always, so they differ from it by one unit now and then: Counter-Strike 1.6, tested
// against the host's, does not use them. src/fastlibc.c sends large angles to the host.
float mac32_fast_fmodf(float x, float y)
{
	const double a = __builtin_fabs((double)x), b = __builtin_fabs((double)y), q = a / b;
	if (a < b) return x;
	if (!(q < 1 << 28)) {			// also what is not a number
		float r = x;
		__asm__("1: fprem; fnstsw %%ax; test $4, %%ah; jnz 1b" : "+t"(r) : "u"(y) : "eax", "cc");
		return r;
	}
	double r = a - (int)q * b;		// exact, but the quotient may have been rounded up
	if (r < 0) r += b;
	return __builtin_copysignf((float)r, x);
}

BONE_INLINE double sine(double x) { __m128d s, c; sines_and_cosines(_mm_set1_pd(x), &s, &c); return _mm_cvtsd_f64(s); }
BONE_INLINE double cosine(double x) { __m128d s, c; sines_and_cosines(_mm_set1_pd(x), &s, &c); return _mm_cvtsd_f64(c); }
double mac32_fast_sin(double x) { return sine(x); }
double mac32_fast_cos(double x) { return cosine(x); }
float mac32_fast_sinf(float x) { return (float)sine(x); }
float mac32_fast_cosf(float x) { return (float)cosine(x); }

BONE_INLINE double arcsine(double x)
{
	const double a = __builtin_fabs(x);
	if (a < .5) return a < 1e-8 ? x : x + x * asin_rest(x * x);
	if (!(a <= 1)) return (x - x) / (x - x);
	const double z = (1 - a) * .5, s = __builtin_sqrt(z);
	return __builtin_copysign(1.57079632679489655800e+00 - (2 * (s + s * asin_rest(z)) - 6.12323399573676603587e-17), x);
}
BONE_INLINE double arccosine(double x)
{
	if (!(__builtin_fabs(x) <= 1)) return (x - x) / (x - x);
	return x < 0 ? 3.14159265358979311600e+00 - (quarter_angle(-x) - 1.22464679914735317723e-16) : quarter_angle(x);
}
double mac32_fast_asin(double x) { return arcsine(x); }
double mac32_fast_acos(double x) { return arccosine(x); }
float mac32_fast_asinf(float x) { return (float)arcsine(x); }
float mac32_fast_acosf(float x) { return (float)arccosine(x); }

// msun's atan for 0 and up: the angle is measured from the nearest of five known ones
BONE_INLINE double arctangent(double x)
{
	double high = 0, low = 0;
	if (x >= 2.4375) x = -1 / x, high = 1.57079632679489655800e+00, low = 6.12323399573676603587e-17;
	else if (x >= 1.1875) x = (x - 1.5) / (1 + 1.5 * x), high = 9.82793723247329054082e-01, low = 1.39033110312309984516e-17;
	else if (x >= .6875) x = (x - 1) / (x + 1), high = 7.85398163397448278999e-01, low = 3.06161699786838301793e-17;
	else if (x >= .4375) x = (2 * x - 1) / (2 + x), high = 4.63647609000806093515e-01, low = 2.26987774529616870924e-17;
	const double z = x * x, w = z * z;
	const double s = z * (3.33333333333329318027e-01 + w * (1.42857142725034663711e-01 + w * (9.09088713343650656196e-02 +
		w * (6.66107313738753120669e-02 + w * (4.97687799461593236017e-02 + w * 1.62858201153657823623e-02)))));
	const double t = w * (-1.99999999998764832476e-01 + w * (-1.11111104054623557880e-01 + w * (-7.69187620504482999495e-02 +
		w * (-5.83357013379057348645e-02 + w * -3.65315727442169155270e-02))));
	return high - ((x * (s + t) - low) - x);
}
BONE_INLINE double angle_of(double y, double x)
{
	if (x != x || y != y) return x + y;
	const double a = __builtin_fabs(x), b = __builtin_fabs(y), infinite = __builtin_inf();
	double angle;
	if (a == infinite) angle = b == infinite ? 7.85398163397448278999e-01 : 0;
	else angle = b == 0 ? 0 : a == 0 || b == infinite ? 1.57079632679489655800e+00 : arctangent(b / a);
	if (__builtin_signbit(x)) angle = 3.14159265358979311600e+00 - (angle - 1.22464679914735317723e-16);
	return __builtin_copysign(angle, y);
}
double mac32_fast_atan2(double y, double x) { return angle_of(y, x); }
float mac32_fast_atan2f(float y, float x) { return (float)angle_of(y, x); }

double mac32_fast_pow(double x, double y) { return arm_pow(x, y); }
float mac32_fast_powf(float x, float y) { return (float)arm_pow(x, y); }

// The same with the answer in %xmm0, for src/textfix.c.
__m128d mac32_fast_sin_xmm(double x) { return _mm_set_sd(sine(x)); }
__m128d mac32_fast_cos_xmm(double x) { return _mm_set_sd(cosine(x)); }
__m128 mac32_fast_sinf_xmm(float x) { return _mm_set_ss((float)sine(x)); }
__m128 mac32_fast_cosf_xmm(float x) { return _mm_set_ss((float)cosine(x)); }
__m128d mac32_fast_asin_xmm(double x) { return _mm_set_sd(arcsine(x)); }
__m128d mac32_fast_acos_xmm(double x) { return _mm_set_sd(arccosine(x)); }
__m128d mac32_fast_atan2_xmm(double y, double x) { return _mm_set_sd(angle_of(y, x)); }
__m128 mac32_fast_atan2f_xmm(float y, float x) { return _mm_set_ss((float)angle_of(y, x)); }
__m128d mac32_fast_pow_xmm(double x, double y) { return _mm_set_sd(arm_pow(x, y)); }
__m128d mac32_fast_floor_xmm(double x) { return _mm_set_sd(whole(x, 0)); }
__m128d mac32_fast_ceil_xmm(double x) { return _mm_set_sd(whole(x, 1)); }
__m128 mac32_fast_floorf_xmm(float x) { return _mm_set_ss((float)whole(x, 0)); }
__m128 mac32_fast_ceilf_xmm(float x) { return _mm_set_ss((float)whole(x, 1)); }
double mac32_fast_exp(double x) { return arm_exp(x); }
float mac32_fast_expf(float x) { return (float)arm_exp(x); }
double mac32_fast_log(double x) { return arm_log(x); }
float mac32_fast_logf(float x) { return (float)arm_log(x); }
double mac32_fast_log10(double x) { return arm_log10(x); }
float mac32_fast_log10f(float x) { return (float)arm_log10(x); }

// Quaternions as Team Fortress 2 turns them (patches/source_bones.c): the same sums, products
// and order of reads and writes, as the result may be one of the arguments
int mac32_fast_quaternion_align(const float *p, const float *q, float *out)
{
	float apart = 0, together = 0;
	apart = (p[1] - q[1]) * (p[1] - q[1]) + (p[0] - q[0]) * (p[0] - q[0]);
	together = (p[1] + q[1]) * (p[1] + q[1]) + (p[0] + q[0]) * (p[0] + q[0]);
	for (int i = 2; i < 4; i++) apart += (p[i] - q[i]) * (p[i] - q[i]), together += (p[i] + q[i]) * (p[i] + q[i]);
	if (apart > together) for (int i = 0; i < 4; i++) out[i] = -q[i];
	else if (out != q) for (int i = 0; i < 4; i++) out[i] = q[i];
	return 0;
}
// Roll, pitch and yaw, each float worked out from floats as the game does
void mac32_fast_angle_quaternion(const float *angles, float *out)
{
	const double half[3] = { angles[0] * 0.5f, angles[1] * 0.5f, angles[2] * 0.5f };
	float sr, sp, sy, cr, cp, cy;
	if (__builtin_fabs(half[0]) < 256 && __builtin_fabs(half[1]) < 256 && __builtin_fabs(half[2]) < 256) {
		__m128d s, c;
		sines_and_cosines(_mm_loadu_pd(half), &s, &c);
		sr = (float)_mm_cvtsd_f64(s), sp = (float)_mm_cvtsd_f64(_mm_unpackhi_pd(s, s));
		cr = (float)_mm_cvtsd_f64(c), cp = (float)_mm_cvtsd_f64(_mm_unpackhi_pd(c, c));
		sines_and_cosines(_mm_set1_pd(half[2]), &s, &c);
		sy = (float)_mm_cvtsd_f64(s), cy = (float)_mm_cvtsd_f64(c);
	} else {
		mac32_fast_sincos(half, &sr, &cr);
		mac32_fast_sincos(half + 1, &sp, &cp);
		mac32_fast_sincos(half + 2, &sy, &cy);
	}
	const float rp = sr * cp, pr = cr * sp, cc = cr * cp, ss = sr * sp;
	out[0] = rp * cy - pr * sy;
	out[1] = pr * cy + rp * sy;
	out[2] = cc * sy - ss * cy;
	out[3] = cc * cy + ss * sy;
}
void mac32_fast_quaternion_slerp_no_align(const float *p, const float *q, float t, float *out)
{
	float cosine = p[1] * q[1] + p[0] * q[0], from, to;
	cosine += q[2] * p[2], cosine += q[3] * p[3];
	__m128d s, c;
	if (cosine + 1.0f > 0.000001f) {
		if (1.0f - cosine > 0.000001f) {
			const float angle = (float)arccosine(cosine);
			sines_and_cosines(_mm_set_pd((1.0f - t) * angle, t * angle), &s, &c);
			s = _mm_div_pd(s, _mm_set1_pd((float)sine(angle)));
			to = (float)_mm_cvtsd_f64(s), from = (float)_mm_cvtsd_f64(_mm_unpackhi_pd(s, s));
		} else from = 1.0f - t, to = t;
		const float p0 = p[0], q0 = q[0];
		out[0] = q0 * to + p0 * from;
		for (int i = 1; i < 4; i++) out[i] = q[i] * to + p[i] * from;
		return;
	}
	const float q1 = q[1];					// opposite: any way round will do
	out[0] = -q1;
	const float q0 = q[0];					// read now, like the rest: out may be q
	out[1] = q0;
	const float q3 = q[3];
	out[2] = -q3;
	out[3] = q[2];
	sines_and_cosines(_mm_set_pd((double)(1.0f - t) * 1.5707963267948966, (double)t * 1.5707963267948966), &s, &c);
	to = (float)_mm_cvtsd_f64(s), from = (float)_mm_cvtsd_f64(_mm_unpackhi_pd(s, s));
	out[0] = p[0] * from - q1 * to;
	out[1] = q0 * to + p[1] * from;
	out[2] = p[2] * from - q3 * to;
}
void mac32_fast_quaternion_slerp(const float *p, const float *q, float t, float *out)
{
	float near[4];
	mac32_fast_quaternion_align(p, q, near);
	mac32_fast_quaternion_slerp_no_align(p, near, t, out);
}
void mac32_fast_quaternion_scale(const float *p, float t, float *out)
{
	const float x = p[0];
	float r = __builtin_sqrtf(p[2] * p[2] + (p[1] * p[1] + x * x));
	r = r < 1.0f ? r : 1.0f;
	const float s = (float)sine((double)t * arcsine(r)), scale = s / (r + 0x1p-23f);
	out[0] = x * scale;
	out[1] = p[1] * scale;
	out[2] = p[2] * scale;
	float w = 1.0f - s * s;
	w = __builtin_sqrtf(w > 0 ? w : 0);
	out[3] = p[3] < 0 ? -w : w;
}
float mac32_fast_quaternion_normalize(float *q)
{
	float length = q[1] * q[1] + q[0] * q[0];
	length += q[2] * q[2], length += q[3] * q[3];
	if (!(length > 0)) return length;
	length = __builtin_sqrtf(length);
	_mm_storeu_ps(q, _mm_mul_ps(_mm_set1_ps(1.0f / length), _mm_loadu_ps(q)));
	return length;
}

// CUtlMap<int, CEconItemAttributeDefinition>::Find
struct map { void *less; const char *nodes; int allocated, grow, root; };
int mac32_fast_find_attribute(const struct map *m, const int *key)
{
	int i = m->root, k = *key;
	while (i != -1) {
		const int *node = (const int *)(m->nodes + i * 0x58);	// smaller, larger, parent, colour, key
		if (k == node[4]) break;
		i = node[k < node[4] ? 0 : 1];
	}
	return i;
}

// V_stricmp of Source: -1, 0 or 1
int mac32_fast_compare_no_case(const unsigned char *a, const unsigned char *b)
{
	const int d = a == b ? 0 : casecmp(a, b, ~0ul);
	return (d > 0) - (d < 0);
}

// libc++'s sort_heap for ParticleRenderData_t, with the comparison built in. Steps are
// the same, so particles of one distance keep the order they had.
struct particle { int distance, rest[3]; };
void mac32_fast_sort_particles(struct particle *first, struct particle *last)
{
	for (int n = (int)(last - first); n > 1; ) {
		const struct particle end = first[0];
		first[0] = first[n - 1], first[n - 1] = end;
		if (--n < 2) return;
		int at = 0, child = 1;
		if (child + 1 < n && first[child].distance < first[child + 1].distance) child++;
		if (first[child].distance < first[0].distance) continue;
		const struct particle top = first[0];
		do {
			first[at] = first[child], at = child;
			if ((n - 2) / 2 < child) break;
			child = 2 * child + 1;
			if (child + 1 < n && first[child].distance < first[child + 1].distance) child++;
		} while (first[child].distance >= top.distance);
		first[at] = top;
	}
}

// Source's network fields: what a field that this server does not have sends, and the
// number of the entity a handle stands for (patches/css2017_network.c).
struct sent { unsigned value[4]; };
void mac32_fast_send_nothing(const int *prop, const void *object, const void *data, struct sent *out)
{
	(void)object, (void)data;
	out->value[0] = prop[2] == 4 ? (unsigned)(prop + 4) : 0;	// a string: the field's lowest value, 0, is an empty one
	out->value[1] = out->value[2] = 0;
}
void mac32_fast_send_entity_index(const int *prop, const void *object, const unsigned *data, struct sent *out)
{
	(void)prop, (void)object;
	out->value[0] = *data == ~0u ? 0 : *data & 0xfff;
}

// The first lock of a texture (CGLMTex::Lock of Source's libtogl) clears memory for all
// its levels. The part that this lock hands out to be overwritten whole need not be.
// Called in place of bzero: what is locked is read from the caller's frame.
struct texture_part { int width, height, depth, offset, size; };
struct texture_layout { char head[0x2c]; int faces, parts, bytes; struct texture_part part[]; };
struct texture_lock { int tex, face, level, x0, x1, y0, y1, z0, z1; unsigned char read_back; };
void mac32_fast_clear_texture(char *p, unsigned n)
{
	char *const *frame = *(char *const *const *)__builtin_frame_address(0);
	const struct texture_layout *layout = *(const struct texture_layout *const *)(frame[2] + 0x18);
	const struct texture_lock *l = (const struct texture_lock *)frame[3];
	const struct texture_part *t = &layout->part[l->level * layout->faces + l->face];
	if (l->read_back || l->x0 || l->y0 || l->z0 || l->x1 != t->width || l->y1 != t->height || l->z1 != t->depth ||
	    t->offset < 0 || t->size < 0 || (unsigned)t->offset + (unsigned)t->size > n) { mac32_fast___bzero(p, n); return; }
	mac32_fast___bzero(p, (unsigned)t->offset);
	mac32_fast___bzero(p + t->offset + t->size, n - (unsigned)t->offset - (unsigned)t->size);
}

// The loop of the engine's EmitWaterPolys: the polygons of a water surface, moved by the
// waves of this moment, go into the GL queue as one command each. For drawing only: it
// computes in double, in the engine's order. While the engine has the rounding mode changed
// for an integer it does other sums too, and those come out cut off to a float. So here.
// Returns the polygon the engine has to go on
// with, because the queue is full or not this thread's, or 0 when all are done.
static inline __m128d cut_off(__m128d v)
{
	const __m128 near = _mm_cvtpd_ps(v);
	const __m128d sign = _mm_set1_pd(-0.0), over = _mm_cmpgt_pd(_mm_andnot_pd(sign, _mm_cvtps_pd(near)), _mm_andnot_pd(sign, v));
	const __m128i one = _mm_shuffle_epi32(_mm_castpd_si128(over), 0x08);	// -1 where rounding went away from zero
	return _mm_cvtps_pd(_mm_castsi128_ps(_mm_add_epi32(_mm_castps_si128(near), one)));
}
struct water_poly { const struct water_poly *next, *chain; int count, flags; float at[1][7]; };	// glpoly_t
const struct water_poly *mac32_fast_water_polys(const struct water_poly *poly, float height, int backwards, const struct water *w)
{
	const float *wave = (const float *)w->turbsin;
	const unsigned stack = (unsigned)&poly;
	if (stack < *(const unsigned *)w->stack_lo || stack >= *(const unsigned *)w->stack_hi || *(const unsigned *)w->active != 1) return poly;
	unsigned *command = *(unsigned **)w->write;
	float *out = *(float **)w->corner;
	const double time = *(const double *)w->time;
	const __m128d high = _mm_set1_pd(height), eighth = _mm_set1_pd(0.125), scale = _mm_set1_pd(256 / 6.283185307179586), texel = _mm_set1_pd(1. / 64);
	const __m128d ripples = _mm_unpacklo_pd(_mm_set_sd(time * 160.0), cut_off(_mm_set_sd(time * 171.0))), now = _mm_set1_pd(time);
	for (; poly; poly = poly->next) {
		const int count = poly->count;
		if (count < 1 || count > WATER_CORNERS || (unsigned)command >= w->end || (unsigned)out > w->last_corner) break;
		command[0] = w->opcode, command[1] = (unsigned)count, command[2] = (unsigned)out;
		command += 5;
		const float *at = poly->at[backwards ? count - 1 : 0];
		for (int i = 0; i < count; i++, at += backwards ? -7 : 7, out += 7) {
			const __m128d x = _mm_cvtps_pd(_mm_load_ss(at)), y = _mm_cvtps_pd(_mm_load_ss(at + 1));
			// time * 160 + x + y, time * 171 + x * 5 - y
			__m128d first = _mm_unpacklo_pd(x, cut_off(_mm_mul_sd(x, _mm_set_sd(5))));
			first = _mm_add_pd(ripples, first);
			first = _mm_shuffle_pd(first, cut_off(first), 2);
			const __m128i up = _mm_cvttpd_epi32(_mm_add_pd(first, _mm_xor_pd(_mm_unpacklo_pd(y, y), _mm_set_pd(-0.0, 0.0))));
			const double a = 8. + wave[_mm_cvtsi128_si32(up) & 255], b = 8. + wave[_mm_extract_epi16(up, 2) & 255];
			const float lift = (float)(a + b * 0.8);
			const __m128d st = _mm_cvtps_pd(_mm_castsi128_ps(_mm_loadl_epi64((const __m128i *)(at + 3)))), ts = _mm_shuffle_pd(st, st, 1);
			__m128d where = _mm_add_pd(_mm_mul_pd(ts, eighth), now);
			where = _mm_shuffle_pd(where, cut_off(where), 2);
			const __m128i along = _mm_cvttpd_epi32(_mm_mul_pd(where, scale));
			const __m128 shift = _mm_unpacklo_ps(_mm_load_ss(&wave[_mm_cvtsi128_si32(along) & 255]), _mm_load_ss(&wave[_mm_extract_epi16(along, 2) & 255]));
			__m128d moved = _mm_mul_pd(_mm_add_pd(st, _mm_cvtps_pd(shift)), texel);
			moved = _mm_shuffle_pd(cut_off(moved), moved, 2);
			out[0] = at[0], out[1] = at[1];
			out[2] = (float)(_mm_cvtsd_f64(high) * lift + at[2]);
			_mm_storel_epi64((__m128i *)(out + 3), _mm_castps_si128(_mm_cvtpd_ps(moved)));
		}
	}
	*(unsigned **)w->write = command;
	*(float **)w->corner = out;
	return poly;
}
