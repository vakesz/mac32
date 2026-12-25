// Position-independent 32-bit code learns its own address with "call next; next: pop reg",
// in most functions of the games. Under Rosetta that costs as much as a whole call. Once
// a library is in place the address is known, so the pair becomes "mov $next, reg; nop",
// which has the same length and changes nothing else.
//
// A 32-bit function returns a float in an x87 register, which Rosetta emulates too:
// loading and storing it costs more than most sums. So a call of a function of the math
// library whose result is stored right away becomes a jump to a copy of the sum that
// stores the result from %xmm0 and jumps back behind the store. The store stays, in case
// something else jumps to it.
#include "thunks.h"
#include <math.h>
#include <string.h>
#include <sys/mman.h>

// Length of the instruction at p, 0 if it is not one that compilers make.
static int length(const uint8_t *p)
{
	const uint8_t *s = p;
	int imm = 4, m = 0, i = 0;	// size of a full immediate; is there a ModRM byte; bytes of immediate
	for (;; p++) {
		if (*p == 0x66) imm = 2;
		else if (*p != 0xf0 && *p != 0xf2 && *p != 0xf3 && *p != 0x2e && *p != 0x3e && *p != 0x64 && *p != 0x65) break;
		if (p - s > 4) return 0;
	}
	const uint8_t b = *p++;
	if (b == 0x0f) {
		const uint8_t c = *p++;
		if (c >= 0x80 && c <= 0x8f) i = 4;
		else if (c == 0x38) p++, m = 1;
		else if (c == 0x3a) p++, m = 1, i = 1;
		else if (c == 0x05 || c == 0x06 || c == 0x08 || c == 0x09 || c == 0x0b || (c >= 0x30 && c <= 0x37) || c == 0x77 ||
		         (c >= 0xa0 && c <= 0xa2) || (c >= 0xa8 && c <= 0xaa) || (c >= 0xc8 && c <= 0xcf)) ;
		else {
			m = 1;
			if ((c >= 0x70 && c <= 0x73) || c == 0xa4 || c == 0xac || c == 0xba || c == 0xc2 || (c >= 0xc4 && c <= 0xc6)) i = 1;
		}
	}
	else if (b < 0x40) {
		if ((b & 7) < 4) m = 1;
		else if ((b & 7) == 4) i = 1;
		else if ((b & 7) == 5) i = imm;
	}
	else if (b < 0x62) ;
	else switch (b) {
	case 0x63: case 0x84 ... 0x8f: case 0xd0 ... 0xd3: case 0xd8 ... 0xdf: case 0xfe: case 0xff: m = 1; break;
	case 0x68: case 0xa9: case 0xb8 ... 0xbf: i = imm; break;
	case 0x69: case 0x81: case 0xc7: m = 1, i = imm; break;
	case 0x6a: case 0x70 ... 0x7f: case 0xa8: case 0xb0 ... 0xb7: case 0xcd: case 0xd4: case 0xd5: case 0xe0 ... 0xe7: case 0xeb: i = 1; break;
	case 0x6b: case 0x80: case 0x82: case 0x83: case 0xc0: case 0xc1: case 0xc6: m = 1, i = 1; break;
	case 0xa0 ... 0xa3: case 0xe8: case 0xe9: i = 4; break;
	case 0xc2: i = 2; break;
	case 0xc8: i = 3; break;
	case 0xf6: m = 1, i = (*p >> 3 & 7) < 2 ? 1 : 0; break;
	case 0xf7: m = 1, i = (*p >> 3 & 7) < 2 ? imm : 0; break;
	case 0x62: case 0x9a: case 0xc4: case 0xc5: case 0xea: return 0;
	default: break;
	}
	if (m) {
		const uint8_t r = *p++;
		const int mod = r >> 6;
		int base = r & 7;
		if (mod != 3 && base == 4) base = (*p++ & 7) == 5 ? 5 : 0;
		if (mod == 1) p++;
		else if (mod == 2 || (mod == 0 && base == 5)) p += 4;
	}
	return (int)(p - s) + i;
}

static const struct { const char *name; int wide, angle; } math[] = {
	{ "_fminf", 0, 0 }, { "_fmaxf", 0, 0 }, { "_sin", 1, 1 }, { "_cos", 1, 1 }, { "_sinf", 0, 1 }, { "_cosf", 0, 1 }, { "_asin", 1, 0 }, { "_acos", 1, 0 },
	{ "_atan2", 1, 0 }, { "_atan2f", 0, 0 }, { "_pow", 1, 0 }, { "_floor", 1, 0 }, { "_ceil", 1, 0 }, { "_floorf", 0, 0 }, { "_ceilf", 0, 0 },
};
enum { MATH = sizeof math / sizeof *math };
static struct { g32 at; int which; } calls[2 * MATH];	// where the library's code calls them
static int ncalls;
static g32 host_math[MATH], guest_math[MATH];
static uint32_t stored;			// how many were changed

static int find_math(void)
{
	if (playing_goldsrc) return 0;		// has its own, tested against the host's to the last bit
	for (int i = 0; i < MATH; i++) {
		char name[24];
		snprintf(name, sizeof name, "%s_xmm", math[i].name);
		if (!host_math[i]) host_math[i] = host_lookup(math[i].name);
		if (!guest_math[i]) guest_math[i] = fastlibc_code_for(name, NULL);
		if (!host_math[i] || (i > 1 && !guest_math[i])) return 0;
	}
	return 1;
}

// the library's stubs, each a jump by now
void text_fix_stubs(g32 stubs, uint32_t size)
{
	ncalls = 0;
	if (!find_math()) return;
	for (g32 at = stubs; at + 6 <= stubs + size; at += 6) {
		const uint8_t *p = G2H(at);
		if (*p != 0xe9) continue;
		int32_t rel;
		memcpy(&rel, p + 1, 4);
		for (int i = 0; i < MATH; i++)
			if (at + 5 + (g32)rel == host_math[i] && ncalls < 2 * MATH) calls[ncalls].at = at, calls[ncalls++].which = i;
	}
}

// Which function the call at p goes to, if its result is stored right away; or -1.
static int stored_math(const uint8_t *p, const uint8_t *end, g32 at)
{
	int32_t rel;
	if (*p != 0xe8 || end - p < 14 || (p[5] != 0xd9 && p[5] != 0xdd) || (p[6] >> 3 & 7) != 3 || p[6] >> 6 == 3) return -1;
	memcpy(&rel, p + 1, 4);
	for (int i = 0; i < ncalls; i++) if (at + 5 + (g32)rel == calls[i].at) return calls[i].which;
	return -1;
}

static void store_directly(uint8_t *p, g32 at, int which)
{
	enum { ROOM = 96, PAGE = 8192 };
	static g32 page, used;
	if (!page || used + ROOM > PAGE) page = low_pages(PAGE, PROT_READ | PROT_WRITE | PROT_EXEC), used = 0;
	const g32 to = page + used;
	const int store = length(p + 5), wide = p[5] == 0xdd;
	const g32 back = at + 5 + (g32)store;
	uint8_t code[ROOM], *o = code, *slow = NULL;
#define PUT(...) do { const uint8_t b[] = { __VA_ARGS__ }; memcpy(o, b, sizeof b); o += sizeof b; } while (0)
#define GO(op, target) do { *o++ = op; const g32 r = (target) - (to + (g32)(o - code) + 4); memcpy(o, &r, 4), o += 4; } while (0)
	if (which < 2) {
		PUT(0xf3, 0x0f, 0x10, 0x04, 0x24);		// movss (%esp), %xmm0
		PUT(0xf3, 0x0f, 0x10, 0x4c, 0x24, 0x04);	// movss 4(%esp), %xmm1
		PUT(0x0f, 0x2e, 0xc0, 0x7a, 0x04);		// ucomiss %xmm0, %xmm0; jp to the movaps
		PUT(0xf3, 0x0f, (uint8_t)(which ? 0x5f : 0x5d), 0xc8);	// minss or maxss %xmm0, %xmm1: %xmm0 if they are equal or not numbers
		PUT(0x0f, 0x28, 0xc1);				// movaps %xmm1, %xmm0
	} else {
		if (math[which].angle) {			// the host has the large ones, see small_angles in src/fastlibc.c
			const uint32_t limit = math[which].wide ? 0x41200000 : 0x49000000;
			PUT(0x8b, 0x44, 0x24, (uint8_t)(math[which].wide ? 4 : 0));	// mov (the exponent's word), %eax
			PUT(0x25, 0xff, 0xff, 0xff, 0x7f, 0x3d);	// and $0x7fffffff, %eax; cmp $limit, %eax
			memcpy(o, &limit, 4), o += 4;
			PUT(0x73, 0);				// jae slow
			slow = o;
		}
		GO(0xe8, guest_math[which]);
	}
	if (wide && !math[which].wide) PUT(0xf3, 0x0f, 0x5a, 0xc0);	// cvtss2sd %xmm0, %xmm0
	if (!wide && math[which].wide) PUT(0xf2, 0x0f, 0x5a, 0xc0);	// cvtsd2ss %xmm0, %xmm0
	PUT((uint8_t)(wide ? 0xf2 : 0xf3), 0x0f, 0x11, (uint8_t)(p[6] & ~0x38));	// movss or movsd %xmm0, (where the x87 store went)
	memcpy(o, p + 7, (size_t)store - 2), o += store - 2;
	GO(0xe9, back);
	if (slow) {
		slow[-1] = (uint8_t)(o - slow);
		GO(0xe8, host_math[which]);
		GO(0xe9, at + 5);
	}
#undef PUT
#undef GO
	memcpy(G2H(to), code, (size_t)(o - code));
	used += ((g32)(o - code) + 15) & ~15u;
	const g32 rel = to - (at + 5);
	p[0] = 0xe9;
	memcpy(p + 1, &rel, 4);
	stored++;
}

// Follows the instructions from the start of the function to the last pair, because the
// same bytes can also stand inside other instructions (movl $0, -24(%ebp); pop %ebx).
static uint32_t fix_function(uint8_t *f, uint8_t *end, g32 at)
{
	static const uint8_t call_next[5] = { 0xe8 };
	uint8_t *last = NULL;
	uint32_t n = 0;
	for (uint8_t *p = f; p + 6 <= end && (p = memchr(p, 0xe8, (size_t)(end - p - 5))); p++)
		if (!memcmp(p, call_next, 5) && (p[5] & 0xf8) == 0x58 && p[5] != 0x5c) last = p;
		else if (ncalls && stored_math(p, end, at + (g32)(p - f)) >= 0) last = p;
	if (!last) return 0;
	for (uint8_t *p = f; p <= last;) {
		if (!memcmp(p, call_next, 5) && (p[5] & 0xf8) == 0x58 && p[5] != 0x5c) {
			const g32 next = at + (g32)(p - f) + 5;
			p[0] = (uint8_t)(0xb8 | (p[5] & 7));
			memcpy(p + 1, &next, 4);
			p[5] = 0x90;
			p += 6, n++;
			continue;
		}
		const int len = length(p), which = *p == 0xe8 && ncalls ? stored_math(p, end, at + (g32)(p - f)) : -1;
		if (!len) break;
		if (which >= 0) store_directly(p, at + (g32)(p - f), which);
		p += len;
	}
	return n;
}

// starts: the library's LC_FUNCTION_STARTS, distances as ULEB128 from the first address
uint32_t text_fix(g32 first, const uint8_t *starts, size_t nstarts, g32 text, uint32_t size)
{
	const uint8_t *s = starts, *e = starts + nstarts;
	uint32_t n = 0;
	g32 at = first, from = 0;
	for (;;) {
		uint32_t d = 0;
		for (int shift = 0; s < e; shift += 7) {
			d |= (uint32_t)(*s & 0x7f) << shift;
			if (!(*s++ & 0x80)) break;
		}
		const g32 to = d ? at + d : text + size;
		if (from && from >= text && to <= text + size && to > from) n += fix_function(G2H(from), G2H(to), from);
		if (!d) return ncalls = 0, n;
		at = from = to;
	}
}

// Sites like the games' own, before and after: the same bits.
int text_fix_test(void)
{
	static const uint8_t site[] = {
		0x55, 0x89, 0xe5, 0x83, 0xec, 0x18, 0x56,	// push %ebp; mov %esp, %ebp; sub $24, %esp; push %esi
		0x8b, 0x75, 0x08, 0x83, 0xec, 0x10,		// mov 8(%ebp), %esi; sub $16, %esp
		0xf2, 0x0f, 0x10, 0x06, 0xf2, 0x0f, 0x11, 0x04, 0x24,		// movsd (%esi), %xmm0; movsd %xmm0, (%esp)
		0xf2, 0x0f, 0x10, 0x46, 0x08, 0xf2, 0x0f, 0x11, 0x44, 0x24, 0x08,	// movsd 8(%esi), %xmm0; movsd %xmm0, 8(%esp)
		0xe8, 0, 0, 0, 0,				// call the stub
		0xd9, 0x5c, 0x24, 0x08,				// fstps 8(%esp)
		0x8b, 0x44, 0x24, 0x08, 0x89, 0x46, 0x10,	// mov 8(%esp), %eax; mov %eax, 16(%esi)
		0xe8, 0, 0, 0, 0,				// call the stub
		0xdd, 0x9e, 0x14, 0, 0, 0,			// fstpl 20(%esi)
		0x83, 0xc4, 0x10, 0x5e, 0xc9, 0xc3,		// add $16, %esp; pop %esi; leave; ret
	};
	enum { FIRST = 38, SECOND = 54 };	// behind the two calls
	if (!find_math()) return 1;
	const g32 page = low_pages(8192, PROT_READ | PROT_WRITE | PROT_EXEC), data = page + 4096;
	uint64_t s = 88172645463325252u;
	int good = 1;
	for (int i = 0; i < MATH; i++) {
		const g32 stub = page + 16 * (g32)i, was = page + 256 + 192 * (g32)i, now = was + 96;
		uint8_t *p = G2H(stub);
		const g32 rel = host_math[i] - (stub + 5);
		p[0] = 0xe9, memcpy(p + 1, &rel, 4), p[5] = 0x90;
		text_fix_stubs(stub, 6);
		for (int k = 0; k < 2; k++) {
			const g32 at = k ? now : was, first = stub - (at + FIRST), second = stub - (at + SECOND);
			memcpy(G2H(at), site, sizeof site);
			memcpy(G2H(at + FIRST - 4), &first, 4), memcpy(G2H(at + SECOND - 4), &second, 4);
		}
		const uint32_t before = stored;
		fix_function(G2H(now), G2H(now + 96), now);
		if (stored != before + 2) good = 0, fprintf(stderr, "textfix: a call of %s was not found\n", math[i].name);
		for (int k = 0; k < 40000 && good; k++) {
			struct { union { double d[2]; float f[4]; uint32_t w[4]; uint64_t q[2]; } in; uint32_t out[3]; } *d = G2H(data);
			static const double odd[] = { 0, -0.0, 1, -1, .5, INFINITY, -INFINITY, NAN, 1e30, -7e5, 5e5, 1e-30 };
			memset(d, 0, sizeof *d);
			for (int j = 0; j < 4; j++) {
				s ^= s << 13, s ^= s >> 7, s ^= s << 17;
				const double x = s >> 60 == 0 ? odd[(s >> 8) % 12] : (double)(int32_t)s * (s >> 59 & 1 ? 0x1p-31 : 0x1p-24);
				if (math[i].wide && j < 2) d->in.d[j] = x;
				else if (!math[i].wide) d->in.f[j] = (float)x;
			}
			const __typeof__(d->in) in = d->in;
			gcall(was, 1, data);
			uint32_t want[3];
			memcpy(want, d->out, 12), memset(d->out, 0, 12), d->in = in;
			gcall(now, 1, data);
			if (memcmp(want, d->out, 12) || memcmp(&in, &d->in, sizeof in))
				good = 0, fprintf(stderr, "textfix: %s(%a, %a) is %08x %08x%08x, not %08x %08x%08x\n", math[i].name, math[i].wide ? in.d[0] : (double)in.f[0],
				                  math[i].wide ? in.d[1] : (double)in.f[1], d->out[0], d->out[2], d->out[1], want[0], want[2], want[1]);
		}
	}
	ncalls = 0;
	low_free(page);
	return good;
}
