// Leaf libc functions the guest can call without leaving 32-bit mode. Crossing to
// the host costs 130 ns or more, and Counter-Strike makes 1600 such calls a frame
// for functions this small.
#include "patches.h"
#include <emmintrin.h>
#include <ctype.h>
#include <math.h>
#include <string.h>
#include <sys/mman.h>
#include <wchar.h>
#include "fastlibc.h"
#include "../patches/bone_math.h"

// sin and cos keep their last results in a table looked up by the argument's
// bits, so what the guest gets is always exactly what the host computed.
enum { ENTRIES = 256 };
struct entry { uint64_t x; double y; };
static struct entry *tables[2];			// sin, cos

static unsigned slot(uint64_t x) { return (((uint32_t)x ^ (uint32_t)(x >> 32)) * 0x9e3779b1u) >> 24; }

static void fill(struct entry *table, double (*fn)(double), uint32_t *a, struct hres *r)
{
	struct entry e;
	double x;
	memcpy(&x, a, 8), memcpy(&e.x, a, 8);
	r->st0 = e.y = fn(x);
	r->flags |= F_ST0;
	// in one piece: another thread may be reading it
	_mm_store_si128((__m128i *)&table[slot(e.x)], _mm_loadu_si128((const __m128i *)&e));
}
static void fill_sin(uint32_t *a, struct hres *r) { fill(tables[0], sin, a, r); }
static void fill_cos(uint32_t *a, struct hres *r) { fill(tables[1], cos, a, r); }
static struct hfn misses[2] = { R("sin (first time)", fill_sin), R("cos (first time)", fill_cos) };

static g32 cached_math(int which, g32 (*stub)(struct hfn *))
{
	g32 page = low_pages(ENTRIES * sizeof(struct entry), PROT_READ | PROT_WRITE);
	tables[which] = G2H(page);
	if (which == 1) tables[1][0].y = 1;	// an empty entry reads as f(0)
	uint8_t code[] = {
		0x8b, 0x44, 0x24, 0x04,				// mov 4(%esp), %eax
		0x33, 0x44, 0x24, 0x08,				// xor 8(%esp), %eax
		0x69, 0xc0, 0xb1, 0x79, 0x37, 0x9e,		// imul $0x9e3779b1, %eax, %eax
		0xc1, 0xe8, 0x18,				// shr $24, %eax
		0xc1, 0xe0, 0x04,				// shl $4, %eax
		0x66, 0x0f, 0x6f, 0x88, 0, 0, 0, 0,		// movdqa table(%eax), %xmm1
		0xf3, 0x0f, 0x7e, 0x44, 0x24, 0x04,		// movq 4(%esp), %xmm0
		0x66, 0x0f, 0x76, 0xc1,				// pcmpeqd %xmm1, %xmm0
		0x66, 0x0f, 0xd7, 0xc0,				// pmovmskb %xmm0, %eax
		0xfe, 0xc0,					// inc %al
		0x0f, 0x85, 0, 0, 0, 0,				// jnz miss
		0x66, 0x0f, 0x17, 0x4c, 0x24, 0x04,		// movhpd %xmm1, 4(%esp)
		0xdd, 0x44, 0x24, 0x04,				// fldl 4(%esp)
		0xc3,						// ret
	};
	enum { TABLE = 24, MISS = 46 };
	static g32 pages;
	if (!pages) pages = low_pages(4096, PROT_READ | PROT_WRITE | PROT_EXEC);
	g32 at = pages + 128 * (g32)which, miss = stub(&misses[which]) - (at + MISS + 4);
	memcpy(code + TABLE, &page, 4);
	memcpy(code + MISS, &miss, 4);
	memcpy(G2H(at), code, sizeof code);
	return at;
}

// ASCII is the same in every locale the game may pick; the host answers for the rest.
static g32 cached_case(int upper, struct hfn *host, g32 (*stub)(struct hfn *))
{
	static g32 page;
	if (!page) page = low_pages(4096, PROT_READ | PROT_WRITE | PROT_EXEC);
	uint8_t code[] = {
		0x8b, 0x44, 0x24, 0x04,				// mov 4(%esp), %eax
		0x83, 0xf8, 0x7f,				// cmp $127, %eax
		0x77, 0x08,					// ja miss
		0x0f, 0xb6, 0x80, 0, 0, 0, 0,			// movzbl table(%eax), %eax
		0xc3,						// ret
		0xe9, 0, 0, 0, 0,				// miss: jmp host
	};
	g32 at = page + 256 * (g32)upper, table = at + 128;
	uint8_t *t = G2H(table);
	for (int c = 0; c < 128; c++) t[c] = (uint8_t)(upper ? c >= 'a' && c <= 'z' ? c - 32 : c : c >= 'A' && c <= 'Z' ? c + 32 : c);
	g32 miss = stub(host) - (at + sizeof code);
	memcpy(code + 12, &table, 4);
	memcpy(code + sizeof code - 4, &miss, 4);
	memcpy(G2H(at), code, sizeof code);
	return at;
}
static int host_tolower(int c) { return tolower(c); }
static int host_toupper(int c) { return toupper(c); }
static struct hfn case_misses[2] = { G("tolower (not ASCII)", host_tolower, "i:i"), G("toupper (not ASCII)", host_toupper, "i:i") };
static uint32_t host_maskrune(int32_t c, uint32_t m) { return (uint32_t)__maskrune(c, m); }
static struct hfn maskrune_miss = G("maskrune (not ASCII)", host_maskrune, "u:iu");
static uint32_t host_mbstowcs(wchar_t *d, const char *s, uint32_t n) { return (uint32_t)mbstowcs(d, s, n); }
static struct hfn mbstowcs_miss = G("mbstowcs (not ASCII)", host_mbstowcs, "u:ppu");

static g32 cached_maskrune(g32 (*stub)(struct hfn *))
{
	static g32 at;
	if (at) return at;
	g32 page = low_pages(4096, PROT_READ | PROT_WRITE | PROT_EXEC);
	g32 table = page + 128;
	uint32_t *t = G2H(table);
	for (int c = 0; c < 128; c++) t[c] = (uint32_t)__maskrune(c, 0xffffffffu);
	uint8_t code[] = {
		0x8b, 0x44, 0x24, 0x04,				// mov 4(%esp), %eax
		0x83, 0xf8, 0x7f,				// cmp $127, %eax
		0x77, 0x0c,					// ja miss
		0x8b, 0x04, 0x85, 0, 0, 0, 0,			// mov table(,%eax,4), %eax
		0x23, 0x44, 0x24, 0x08,				// and 8(%esp), %eax
		0xc3,						// ret
		0xe9, 0, 0, 0, 0,				// miss: jmp host
	};
	g32 miss = stub(&maskrune_miss) - (page + (g32)sizeof code);
	memcpy(code + 12, &table, 4);
	memcpy(code + sizeof code - 4, &miss, 4);
	memcpy(G2H(page), code, sizeof code);
	at = page;
	return at;
}

static g32 base;
const char *fastlibc_name(g32 at, g32 *offset)		// for profiles
{
	const char *name = NULL;
	if (!base || at < base || at >= base + sizeof fastlibc_code) return NULL;
	for (unsigned i = 0; i < sizeof fastlibc_syms / sizeof *fastlibc_syms && base + fastlibc_syms[i].offset <= at; i++)
		name = fastlibc_syms[i].name, *offset = at - base - fastlibc_syms[i].offset;
	return name;
}
static g32 ensure_fastlibc_code(void)
{
	if (!base) {
		base = low_pages(sizeof fastlibc_code, PROT_READ | PROT_WRITE | PROT_EXEC);
		memcpy(G2H(base), fastlibc_code, sizeof fastlibc_code);
		for (unsigned k = 0; k < sizeof fastlibc_fixups / sizeof *fastlibc_fixups; k++) *(uint32_t *)G2H(base + fastlibc_fixups[k]) += base;
		g32 memo = low_pages(8192, PROT_READ | PROT_WRITE);
		for (unsigned k = 0; k < sizeof fastlibc_memo / sizeof *fastlibc_memo; k++) memcpy(G2H(base + fastlibc_memo[k]), &memo, 4);
		g32 threads = cpu_stack_words();
		for (unsigned k = 0; k < sizeof fastlibc_threads / sizeof *fastlibc_threads; k++) memcpy(G2H(base + fastlibc_threads[k]), &threads, 4);
	}
	return base;
}

static g32 cached_mbstowcs(g32 (*stub)(struct hfn *))
{
	static g32 at;
	if (at) return at;
	g32 ascii = 0;
	for (unsigned i = 0; i < sizeof fastlibc_syms / sizeof *fastlibc_syms; i++)
		if (!strcmp(fastlibc_syms[i].name, "_mbstowcs_ascii")) { ascii = ensure_fastlibc_code() + fastlibc_syms[i].offset; break; }
	if (!ascii) return 0;
	g32 page = low_pages(4096, PROT_READ | PROT_WRITE | PROT_EXEC);
	uint8_t code[] = {
		0xff, 0x74, 0x24, 0x0c,				// push 12(%esp) (n)
		0xff, 0x74, 0x24, 0x0c,				// push 12(%esp) (s)
		0xff, 0x74, 0x24, 0x0c,				// push 12(%esp) (d)
		0xe8, 0, 0, 0, 0,				// call ascii
		0x83, 0xc4, 0x0c,				// add $12, %esp
		0x83, 0xf8, 0xff,				// cmp $-1, %eax
		0x74, 0x01,					// je miss
		0xc3,						// ret
		0xe9, 0, 0, 0, 0,				// miss: jmp host
	};
	g32 rel_ascii = ascii - (page + 17);
	g32 miss = stub(&mbstowcs_miss) - (page + (g32)sizeof code);
	memcpy(code + 13, &rel_ascii, 4);
	memcpy(code + sizeof code - 4, &miss, 4);
	memcpy(G2H(page), code, sizeof code);
	at = page;
	return at;
}

static g32 small_code(const uint8_t *code, uint32_t size)
{
	static g32 page, used;
	if (!page || used + size > 4096) page = low_pages(4096, PROT_READ | PROT_WRITE | PROT_EXEC), used = 0;
	g32 at = page + used;
	memcpy(G2H(at), code, size);
	used += (size + 15) & ~15u;
	return at;
}

// Guest code that answers with a negative number, or with 0 for a pointer, when the
// host has to do the call.
static g32 guest_or_host(const char *name, int nargs, int pointer, g32 host)
{
	g32 fn = fastlibc_code_for(name, NULL);
	if (!fn || !host) return 0;
	uint8_t code[64];
	uint32_t n = 0;
	for (int k = 0; k < nargs; k++) {
		const uint8_t push[] = { 0xff, 0x74, 0x24, (uint8_t)(4 * nargs) };	// push the same argument again
		memcpy(code + n, push, 4), n += 4;
	}
	uint32_t call = n + 1, miss = n + 14;
	const uint8_t rest[] = {
		0xe8, 0, 0, 0, 0,				// call fn
		0x83, 0xc4, (uint8_t)(4 * nargs),		// add $4 * nargs, %esp
		0x85, 0xc0,					// test %eax, %eax
		(uint8_t)(pointer ? 0x74 : 0x78), 0x01,		// je or js miss
		0xc3,						// ret
		0xe9, 0, 0, 0, 0,				// miss: jmp host
	};
	memcpy(code + n, rest, sizeof rest), n += sizeof rest;
	g32 at = small_code(code, n), rel = fn - (at + call + 4);
	memcpy(G2H(at + call), &rel, 4);
	rel = host - (at + miss + 4);
	memcpy(G2H(at + miss), &rel, 4);
	return at;
}

// The guest's own math where it is not the host's to the last bit
static int is_rounded_math(const char *name)
{
	static const char *const names[] = { "_sin", "_cos", "_sinf", "_cosf", "_asin", "_acos", "_asinf", "_acosf", "_atan2", "_atan2f",
		"_pow", "_powf", "_exp", "_expf", "_log", "_logf", "_log10", "_log10f" };
	for (unsigned i = 0; i < sizeof names / sizeof *names; i++) if (!strcmp(name, names[i])) return 1;
	return 0;
}
// It takes angles up to half a million; the host has the others.
static g32 small_angles(const char *name, g32 host)
{
	const int wide = !name[4];
	uint8_t code[] = {
		0x8b, 0x44, 0x24, (uint8_t)(wide ? 8 : 4),	// mov (the exponent's word of the angle), %eax
		0x25, 0xff, 0xff, 0xff, 0x7f,			// and $0x7fffffff, %eax
		0x3d, 0, 0, 0, 0,				// cmp $limit, %eax
		0x0f, 0x82, 0, 0, 0, 0,				// jb fn
		0xe9, 0, 0, 0, 0,				// jmp host
	};
	const uint32_t limit = wide ? 0x41200000 : 0x49000000;	// 2^19
	memcpy(code + 10, &limit, 4);
	const g32 fn = fastlibc_code_for(name, NULL), at = small_code(code, sizeof code);
	g32 rel = fn - (at + 20);
	memcpy(G2H(at + 16), &rel, 4);
	rel = host - (at + 25);
	memcpy(G2H(at + 21), &rel, 4);
	return at;
}

// The words of the running thread, found by its stack pointer (src/cpu.c). host answers
// on a stack Mac32 did not make, and for the first pthread_self of a thread.
static g32 thread_word(const char *name, g32 host)
{
	enum { GET, SET, SELF };
	int which = !strcmp(name, "_pthread_getspecific") ? GET : !strcmp(name, "_pthread_setspecific") ? SET : SELF;
	static g32 page;
	if (!page) page = low_pages(4096, PROT_READ | PROT_WRITE | PROT_EXEC);
	g32 at = page + 128 * (g32)which, map = cpu_stack_words(), last = GUEST_KEYS - 1;
	uint8_t code[80] = {
		0x89, 0xe0,					// mov %esp, %eax
		0xc1, 0xe8, 0x0c,				// shr $12, %eax
		0x8b, 0x04, 0x85, 0, 0, 0, 0,			// mov map(,%eax,4), %eax
		0x85, 0xc0,					// test %eax, %eax
		0x74, 0,					// jz miss
	}, *o = code + 16;
	memcpy(code + 8, &map, 4);
	uint8_t *miss[2] = { code + 15, NULL };
#define PUT(...) do { const uint8_t b[] = { __VA_ARGS__ }; memcpy(o, b, sizeof b); o += sizeof b; } while (0)
	if (which == SELF) {
		PUT(0x8b, 0x00, 0x85, 0xc0, 0x74, 0);		// mov (%eax), %eax; test %eax, %eax; jz miss
		miss[1] = o - 1;
	} else {
		PUT(0x8b, 0x4c, 0x24, 0x04, 0x81, 0xf9);	// mov 4(%esp), %ecx; cmp $last, %ecx
		memcpy(o, &last, 4), o += 4;
		PUT(0x77, 0);					// ja miss
		miss[1] = o - 1;
		if (which == GET) PUT(0x8b, 0x04, 0x88);	// mov (%eax,%ecx,4), %eax
		else PUT(0x85, 0xc9, 0x74, 0,			// test %ecx, %ecx; jz miss
		         0x8b, 0x54, 0x24, 0x08,		// mov 8(%esp), %edx
		         0x89, 0x14, 0x88, 0x31, 0xc0);		// mov %edx, (%eax,%ecx,4); xor %eax, %eax
	}
	PUT(0xc3);						// ret
	for (int i = 0; i < 2; i++) *miss[i] = (uint8_t)(o - miss[i] - 1);
	if (which == SET) miss[1][4] = (uint8_t)(o - (miss[1] + 4) - 1);
	PUT(0xe9);						// jmp host
	g32 rel = host - (at + (g32)(o - code) + 4);
	memcpy(o, &rel, 4);
#undef PUT
	memcpy(G2H(at), code, sizeof code);
	return at;
}

g32 fastlibc_wrap(const char *name, g32 (*stub)(struct hfn *), g32 fallback)
{
	if (!strcmp(name, "_pthread_getspecific") || !strcmp(name, "_pthread_setspecific") || !strcmp(name, "_pthread_self"))
		return thread_word(name, fallback);
	static const struct { const char *name, *code; int nargs, pointer; } either[] = {
		{ "_malloc", "_malloc", 1, 1 }, { "_free", "_free", 1, 0 },
		{ "__Znwm", "_malloc", 1, 1 }, { "__Znam", "_malloc", 1, 1 }, { "__Znwj", "_malloc", 1, 1 }, { "__Znaj", "_malloc", 1, 1 },	// new
		{ "__ZdlPv", "_free", 1, 0 }, { "__ZdaPv", "_free", 1, 0 },	// delete
		{ "_sscanf", "_sscanf_3i", 5, 0 },
		{ "_pthread_mutex_lock", "_pthread_mutex_lock", 1, 0 }, { "_pthread_mutex_trylock", "_pthread_mutex_trylock", 1, 0 },
		{ "_pthread_mutex_unlock", "_pthread_mutex_unlock", 1, 0 },
		{ "_pthread_cond_signal", "_pthread_cond_signal", 1, 0 }, { "_pthread_cond_broadcast", "_pthread_cond_broadcast", 1, 0 },
	};
	for (unsigned i = 0; i < sizeof either / sizeof *either; i++)
		if (!strcmp(name, either[i].name)) return guest_or_host(either[i].code, either[i].nargs, either[i].pointer, fallback);
	if (!strncmp(name, "_OSAtomic", 9)) {		// with and without a barrier are the same here, and so are int, long and pointers
		static const char *const same[][2] = {
			{ "_OSAtomicCompareAndSwapInt", "_OSAtomicCompareAndSwap32" }, { "_OSAtomicCompareAndSwapLong", "_OSAtomicCompareAndSwap32" },
			{ "_OSAtomicCompareAndSwapPtr", "_OSAtomicCompareAndSwap32" },
		};
		char plain[64];
		snprintf(plain, sizeof plain, "%s", name);
		char *barrier = strstr(plain, "Barrier");
		if (barrier) *barrier = 0;
		for (int i = 0; i < 3; i++) if (!strcmp(plain, same[i][0])) return fastlibc_code_for(same[i][1], stub);
		return fastlibc_code_for(plain, stub);
	}
	if (is_rounded_math(name)) {
		if (playing_goldsrc) return !strcmp(name, "_sin") || !strcmp(name, "_cos") ? cached_math(name[1] == 'c', stub) : 0;
		if (!strncmp(name, "_sin", 4) || !strncmp(name, "_cos", 4)) return small_angles(name, fallback);
	}
	return fastlibc_code_for(name, stub);
}

// The guest code for a host function, or 0. stub makes a host stub; the caller holds its lock.
g32 fastlibc_code_for(const char *name, g32 (*stub)(struct hfn *))
{
	if (!strcmp(name, "___maskrune") && stub) return cached_maskrune(stub);
	if (!strcmp(name, "_mbstowcs") && stub) return cached_mbstowcs(stub);
	if (!strcmp(name, "_tolower") || !strcmp(name, "___tolower") || !strcmp(name, "_toupper") || !strcmp(name, "___toupper")) {
		static g32 at[2];
		int upper = strstr(name, "upper") != NULL;
		return at[upper] ? at[upper] : (at[upper] = cached_case(upper, &case_misses[upper], stub));
	}
	if (!strcmp(name, "_memcpy")) name = "_memmove";
	for (unsigned i = 0; i < sizeof fastlibc_syms / sizeof *fastlibc_syms; i++) {
		if (strcmp(name, fastlibc_syms[i].name)) continue;
		return ensure_fastlibc_code() + fastlibc_syms[i].offset;
	}
	return 0;
}

static uint64_t random_bits(uint64_t *s) { return *s ^= *s << 13, *s ^= *s >> 7, *s ^= *s << 17; }

// Compares every function with the host's on random input, sizes and overlaps.
// Sites like the games' own, before and after patch_sincos: every float must be the same.
static int sincos_test(void)
{
	static const uint8_t site[] = {
		0x55, 0x89, 0xe5, 0x83, 0xec, 0x18,		// push %ebp; mov %esp, %ebp; sub $24, %esp
		0x8b, 0x45, 0x08, 0xf2, 0x0f, 0x10, 0x00,	// mov 8(%ebp), %eax; movsd (%eax), %xmm0
		0xf2, 0x0f, 0x11, 0x45, 0xf8,			// movsd %xmm0, -8(%ebp)
		0xdd, 0x45, 0xf8, 0xd9, 0xfb, 0xd9, 0xc9,	// fldl -8(%ebp); fsincos; fxch
		0xd9, 0x5d, 0xf0, 0xf3, 0x0f, 0x10, 0x4d, 0xf0,	// fstps -16(%ebp); movss -16(%ebp), %xmm1
		0xd9, 0x5d, 0xf4, 0xf3, 0x0f, 0x10, 0x55, 0xf4,	// fstps -12(%ebp); movss -12(%ebp), %xmm2
		0xf3, 0x0f, 0x11, 0x48, 0x08,			// movss %xmm1, 8(%eax)
		0xf3, 0x0f, 0x11, 0x50, 0x0c,			// movss %xmm2, 12(%eax)
		0xf2, 0x0f, 0x11, 0x40, 0x10,			// movsd %xmm0, 16(%eax)
		0xc9, 0xc3,					// leave; ret
	};
	g32 page = low_pages(8192, PROT_READ | PROT_WRITE | PROT_EXEC), slow = page, fast = page + 256, data = page + 4096;	// a write to a page with code is slow
	memcpy(G2H(slow), site, sizeof site), memcpy(G2H(fast), site, sizeof site);
	if (patch_sincos(fast, 256) != 1) return fprintf(stderr, "fastlibc: the fsincos was not found\n"), 0;
	uint64_t s = 88172645463325252u;
	for (int i = 0; i < 400000; i++) {
		uint64_t bits = random_bits(&s);
		double x;
		switch (i % 4) {
		case 0: x = (float)((float)((int)(bits % 1441) - 720) * (float)(M_PI / 360)); break;	// whole and half degrees
		case 1: x = (float)((double)(int64_t)bits * 0x1p-61); break;
		case 2: x = (double)(int64_t)bits * 0x1p-60; break;
		default: x = (float)((double)(int64_t)bits * 0x1p-40); break;
		}
		if (i < 2) x = i ? -0.0 : 0.0;
		struct { double x; float f[2]; double kept; } *d = G2H(data), was;
		d->x = x;
		gcall(slow, 1, data);
		was = *d;
		memset(d->f, 0, 8);
		gcall(fast, 1, data);
		if (memcmp(&was, d, sizeof was)) return fprintf(stderr, "fastlibc: fsincos(%a) is %a %a, not %a %a\n", x, d->f[0], d->f[1], was.f[0], was.f[1]), 0;
	}
	low_free(page);
	return 1;
}

int fastlibc_test(void)
{
	if (!pthread_test()) return 0;
	enum { SIZE = 1024, RUNS = 200000 };
	g32 page = low_pages(8192, PROT_READ | PROT_WRITE);
	mprotect(G2H(page + 4096), 4096, PROT_NONE);		// reading past the end shows
	uint8_t *g = G2H(page + 4096 - SIZE), host[SIZE];
	g32 at = H2G(g), f[8];
	static const char *const names[8] = { "_memset", "_memcpy", "_memmove", "_memcmp", "_strlen", "_strcmp", "_wcslen", "_strcasecmp" };
	for (int i = 0; i < 8; i++) f[i] = host_lookup(names[i]);
	g32 trig[2] = { host_lookup("_sin"), host_lookup("_cos") };
	uint64_t s = 88172645463325252u;
#define RND(n) ((uint32_t)((random_bits(&s) >> 32) % (n)))
#define SIGN(x) (((x) > 0) - ((x) < 0))
#define BAD(...) return fprintf(stderr, "fastlibc: " __VA_ARGS__), fputc('\n', stderr), 0
	for (int i = 0; i < RUNS; i++) {
		if (!(i % 512)) for (int k = 0; k < SIZE; k++) g[k] = host[k] = (uint8_t)RND(3);
		uint32_t n = RND(4) ? RND(80) : RND(SIZE), a = RND(4) ? RND(SIZE - n + 1) : SIZE - n, b = RND(SIZE - n + 1);
		int k = (int)RND(8), want, got;
		switch (k) {
		case 0: {
			int c = (int)RND(1000);
			memset(host + a, c, n);
			if ((g32)gcall(f[0], 3, at + a, c, n) != at + a) BAD("memset returned something else");
			break;
		}
		case 1: case 2:
			if (RND(2)) b = a + RND(33) < SIZE - n ? a + RND(33) : b;		// close together
			if (b + n > SIZE) b = SIZE - n;
			memmove(host + a, host + b, n);
			if ((g32)gcall(f[k], 3, at + a, at + b, n) != at + a) BAD("memmove returned something else");
			break;
		case 3:
			if (RND(2)) memcpy(g + a, g + b, n), memcpy(host + a, g + a, n);
			if (n && RND(2)) g[a + n - 1] ^= 0x80, host[a + n - 1] = g[a + n - 1];
			want = memcmp(host + a, host + b, n), got = (int)gcall(f[3], 3, at + a, at + b, n);
			if (SIGN(want) != SIGN(got)) BAD("memcmp %d, not %d", got, want);
			break;
		default: {
			g[SIZE - 1] = host[SIZE - 1] = 0;
			a %= SIZE, b %= SIZE;
			if (k == 6) {
				a = SIZE - 4 - 4 * RND(60);
				memset(g + SIZE - 4, 0, 4), memset(host + SIZE - 4, 0, 4);
				want = (int)wcslen((wchar_t *)(g + a)), got = (int)gcall(f[6], 1, at + a);
			} else if (k == 4) want = (int)strlen((char *)g + a), got = (int)gcall(f[4], 1, at + a);
			else {
				want = k == 5 ? strcmp((char *)g + a, (char *)g + b) : strcasecmp((char *)g + a, (char *)g + b);
				got = (int)gcall(f[k], 2, at + a, at + b);
				want = SIGN(want), got = SIGN(got);
			}
			if (want != got) BAD("%s %d, not %d", names[k] + 1, got, want);
		}
		}
		if (memcmp(g, host, SIZE)) BAD("%s(%u, %u, %u) wrote something else", names[k] + 1, a, b, n);
		// a few angles again and again, and new ones that push them out
		double x = RND(4) ? (double)(float)((int)RND(40) - 20) * 0.1 : (double)RND(1u << 31) * 1e-6, y;
		if (!RND(50)) x = -0.0;
		uint32_t bits[2];
		memcpy(bits, &x, 8);
		gcallv(trig[k & 1], 2, bits, &y);
		double expect = k & 1 ? cos(x) : sin(x);
		int64_t have, need;
		memcpy(&have, &y, 8), memcpy(&need, &expect, 8);
		if (have != need && (playing_goldsrc || have - need > 2 || need - have > 2)) BAD("%s(%a) is %a, not %a", k & 1 ? "cos" : "sin", x, y, expect);
	}
	// The exact functions, and the others to a unit of a float's last place
	static const struct { const char *name; float (*one)(float), (*two)(float, float); int exact; } math[] = {
		{ "_floorf", floorf, NULL, 1 }, { "_ceilf", ceilf, NULL, 1 }, { "_fmodf", NULL, fmodf, 1 }, { "_fminf", NULL, fminf, 1 }, { "_fmaxf", NULL, fmaxf, 1 },
		{ "_sinf", sinf, NULL, 0 }, { "_cosf", cosf, NULL, 0 }, { "_asinf", asinf, NULL, 0 }, { "_acosf", acosf, NULL, 0 }, { "_atan2f", NULL, atan2f, 0 },
		{ "_powf", NULL, powf, 0 }, { "_expf", expf, NULL, 0 }, { "_logf", logf, NULL, 0 }, { "_log10f", log10f, NULL, 0 },
	};
	for (int i = 0; i < RUNS; i++) {
		static g32 fn[sizeof math / sizeof *math];
		const unsigned k = RND(sizeof math / sizeof *math);
		if (!fn[k]) fn[k] = host_lookup(math[k].name);
		uint32_t a[2] = { (uint32_t)(random_bits(&s) >> 32), (uint32_t)(random_bits(&s) >> 32) };
		for (int j = 0; j < 2; j++) if (RND(3)) {
			static const float known[] = { 0, -0.f, 1, -1, INFINITY, NAN };
			const float number = RND(8) ? ((int)a[j]) * (RND(2) ? 0x1p-31f : 0x1p-20f) : known[RND(6)];
			memcpy(&a[j], &number, 4);
		}
		float x, z;
		memcpy(&x, &a[0], 4), memcpy(&z, &a[1], 4);
		double answer;
		gcallv(fn[k], 2, a, &answer);
		const float got = (float)answer, want = math[k].one ? math[k].one(x) : math[k].two(x, z);
		int32_t have, need;
		memcpy(&have, &got, 4), memcpy(&need, &want, 4);
		if (have != need && !(got != got && want != want) && (math[k].exact || playing_goldsrc || have - need > 1 || need - have > 1))
			BAD("%s(%a, %a) is %a, not %a", math[k].name, x, z, got, want);
	}
	static const struct { const char *name; double (*one)(double), (*two)(double, double); } doubles[] = {
		{ "_pow", NULL, pow }, { "_exp", exp, NULL }, { "_log", log, NULL }, { "_log10", log10, NULL },
	};
	for (int i = 0; i < RUNS; i++) {
		static const double known[] = { 0, -0., 1, -1, 2, 3, 0.5, 10, 100, 1000, -7, INFINITY, -INFINITY, NAN, 0x1p-1074, 0x1p1023 };
		const int k = (int)RND(4);
		double v[2], got;
		for (int j = 0; j < 2; j++) {
			const uint64_t bits = random_bits(&s);
			if (!RND(6)) memcpy(&v[j], &bits, 8);
			else v[j] = RND(6) ? (double)(int64_t)bits * (RND(2) ? 0x1p-60 : 0x1p-53) : known[RND(16)];
		}
		uint32_t words[4];
		memcpy(words, v, 16);
		gcallv(host_lookup(doubles[k].name), 4, words, &got);
		const double want = doubles[k].one ? doubles[k].one(v[0]) : doubles[k].two(v[0], v[1]);
		int64_t a, b;
		memcpy(&a, &got, 8), memcpy(&b, &want, 8);
		if (a != b && !(got != got && want != want) && (playing_goldsrc || a - b > 2 || b - a > 2)) BAD("%s(%a, %a) is %a, not %a", doubles[k].name, v[0], v[1], got, want);
	}
	// Names that mostly agree, in both cases and with any other bytes, up to the page's end.
	g32 no_case = host_lookup("_strcasecmp"), no_case_n = host_lookup("_strncasecmp");
	for (int i = 0; i < RUNS; i++) {
		static const char around[] = "@AZ[`az{Mm";
		uint32_t len = RND(3) ? RND(24) : RND(70), room = RND(3), a = SIZE - 1 - len - (RND(2) ? 0 : RND(200)), b = RND(200);
		if (room) { uint32_t was = a; a = b, b = was; }
		for (uint32_t k = 0; k < len; k++) {
			uint8_t c = RND(3) ? (uint8_t)around[RND(10)] : (uint8_t)(1 + RND(255));
			g[a + k] = c, g[b + k] = isalpha(c) && c < 128 && RND(2) ? c ^ 32 : c;
		}
		g[a + len] = g[b + len] = 0;
		for (uint32_t k = RND(3); k-- && len;) {
			uint32_t where = RND(2) ? a : b;
			where += RND(len);
			g[where] = RND(6) ? (uint8_t)RND(256) : 0;
		}
		uint32_t n = RND(3) ? RND(80) : ~0u - RND(5);
		int want[2] = { 0, 0 };
		for (int which = 0; which < 2; which++)
			for (uint32_t k = 0; which || k < n; k++) {
				int x = g[a + k], y = g[b + k];
				x += x >= 'A' && x <= 'Z' ? 32 : 0, y += y >= 'A' && y <= 'Z' ? 32 : 0;
				if ((want[which] = x - y) || !x) break;
			}
		int got_n = (int)gcall(no_case_n, 3, at + a, at + b, n), got = (int)gcall(no_case, 2, at + a, at + b);
		if (got_n != want[0] || got != want[1]) BAD("strcasecmp %d and strncasecmp %d, not %d and %d", got, got_n, want[1], want[0]);
	}
	static const char *const strings[8] = { "_strcpy", "_strcat", "_strncpy", "_strncmp", "_strchr", "_strrchr", "_tolower", "_toupper" };
	for (int i = 0; i < 8; i++) f[i] = host_lookup(strings[i]);
	for (int i = 0; i < RUNS; i++) {
		int k = (int)RND(8);
		if (!(i % 16)) for (int j = 0; j < SIZE; j++) g[j] = host[j] = (uint8_t)(RND(24) ? RND(3) + 0x7f : 0);
		// the source ends right before the unreadable page
		uint32_t a = SIZE - 1 - (RND(4) ? RND(40) : RND(300)), b = RND(300), n = RND(4) ? RND(60) : RND(400);
		g[SIZE - 1] = host[SIZE - 1] = 0;
		uint32_t want, got;
		if (k == 1) g[b + 40] = host[b + 40] = 0;
		switch (k) {
		case 0: strcpy((char *)host + b, (char *)host + a), want = at + b, got = (g32)gcall(f[0], 2, at + b, at + a); break;
		case 1:
			if (n & 1) { strncat((char *)host + b, (char *)host + a, n), want = at + b, got = (g32)gcall(host_lookup("_strncat"), 3, at + b, at + a, n); break; }
			strcat((char *)host + b, (char *)host + a), want = at + b, got = (g32)gcall(f[1], 2, at + b, at + a); break;
		case 2: strncpy((char *)host + b, (char *)host + a, n), want = at + b, got = (g32)gcall(f[2], 3, at + b, at + a, n); break;
		case 3: {
			int w, x;
			if (RND(2)) b = a;
			w = strncmp((char *)host + a, (char *)host + b, n), x = (int)gcall(f[3], 3, at + a, at + b, n);
			want = (uint32_t)SIGN(w), got = (uint32_t)SIGN(x);
			break;
		}
		case 4: case 5: {
			int c = (int)RND(5);
			c += RND(2) ? 0x7d : 0x17d;
			if (!RND(5)) c = 0;
			char *h = k == 4 ? strchr((char *)host + a, c) : strrchr((char *)host + a, c);
			want = h ? at + (uint32_t)((uint8_t *)h - host) : 0, got = (g32)gcall(f[k], 2, at + a, c);
			break;
		}
		default: {
			int c = (int)RND(258) - 1;
			want = (uint32_t)(k == 6 ? tolower(c) : toupper(c)), got = (uint32_t)gcall(f[k], 1, c);
		}
		}
		if (want != got) BAD("%s is %x, not %x", strings[k] + 1, got, want);
		if (memcmp(g, host, SIZE)) BAD("%s wrote something else", strings[k] + 1);
	}
	mprotect(G2H(page + 4096), 4096, PROT_READ | PROT_WRITE);
	// Sorting by the first byte alone: equal keys must end up where the shell sort leaves them.
	static const uint32_t gaps[8] = { 701, 301, 132, 57, 23, 10, 4, 1 }, sizes[4] = { 1, 4, 12, 40 };
	g32 sort = host_lookup("_qsort"), order = low_pages(4096, PROT_READ | PROT_WRITE | PROT_EXEC);
	static const uint8_t by_first_byte[] = {
		0x8b, 0x44, 0x24, 0x04, 0x8b, 0x4c, 0x24, 0x08,	// mov 4(%esp), %eax; mov 8(%esp), %ecx
		0x0f, 0xb6, 0x00, 0x0f, 0xb6, 0x09,			// movzbl (%eax), %eax; movzbl (%ecx), %ecx
		0x29, 0xc8, 0xc3,					// sub %ecx, %eax; ret
	};
	memcpy(G2H(order), by_first_byte, sizeof by_first_byte);
	for (int run = 0; run < 2000; run++) {
		static uint8_t want[8192];
		uint8_t moving[40], *b = G2H(page);
		uint32_t sz = sizes[RND(4)], n = RND(8) ? RND(60) : RND(8192 / sz + 1), keys = 1 + RND(255);
		for (uint32_t k = 0; k < n * sz; k++) want[k] = b[k] = (uint8_t)RND(k % sz ? 256 : keys);
		for (int k = 0; k < 8; k++) for (uint32_t i = gaps[k], j; i < n; i++) {
			memcpy(moving, want + i * sz, sz);
			for (j = i; j >= gaps[k] && want[(j - gaps[k]) * sz] > moving[0]; j -= gaps[k]) memcpy(want + j * sz, want + (j - gaps[k]) * sz, sz);
			memcpy(want + j * sz, moving, sz);
		}
		gcall(sort, 4, page, n, sz, order);
		if (memcmp(want, b, n * sz)) BAD("qsort of %u elements of %u bytes came out in another order", n, sz);
	}
	// Search trees of up to 90 keys: glyph keys are a font and a character, widths have the character alone.
	for (int run = 0; run < 4000; run++) {
		int glyph = run & 1;
		g32 find = fastlibc_code_for(glyph ? "_find_glyph" : "_find_char_width", NULL), tree = page + 4096 - 32, key = tree - 8;
		uint32_t stride = glyph ? 40 : 16, n = RND(90), nkeys = 0;
		uint8_t *nodes = G2H(page);
		uint32_t *t = G2H(tree), *k = G2H(key);
		t[0] = 0, t[1] = page, t[4] = 0xffff, t[5] = 0xffff;
		struct { uint32_t font; int ch; } keys[90], q;
		for (uint32_t i = 0; i <= n + 20; i++) {
			q.font = RND(3), q.ch = (int)RND(60) - 20;
			q.font += RND(2) ? 0xfffffffeu : 1;
			if (!glyph) q.font = (uint32_t)q.ch;
			k[0] = q.font, k[1] = (uint32_t)q.ch;
			uint32_t want = 0;
			while (want < nkeys && (keys[want].font != q.font || keys[want].ch != q.ch)) want++;
			uint32_t got = (uint32_t)gcall(find, 2, tree, key);
			if (got != (want < nkeys ? want : 0xffff)) BAD("tree search found %u of %u, not %u", got, nkeys, want);
			if (want < nkeys || nkeys == n) continue;
			uint16_t *link = (uint16_t *)&t[4];		// insert it as a leaf
			while (*link != 0xffff) {
				uint16_t *l = (uint16_t *)(nodes + stride * *link);
				int less = !glyph ? q.ch < keys[*link].ch : q.font != keys[*link].font ? q.font < keys[*link].font : q.ch < keys[*link].ch;
				link = l + !less;
			}
			*link = (uint16_t)nkeys;
			uint8_t *node = nodes + stride * nkeys;
			memset(node, 0xff, 4), memcpy(node + 8, k, glyph ? 8 : 4);
			keys[nkeys++] = q;
			((uint16_t *)&t[4])[3] = (uint16_t)nkeys;
		}
	}
	// Three rows of a matrix product, against the same sums in C, also with the output on top of an input.
	for (int run = 0; run < 20000; run++) {
		float *m = G2H(page), want[3][4];
		for (int k = 0; k < 36; k++) m[k] = (float)((int)RND(2000001) - 1000000) * (RND(2) ? 1e-6f : 1.37e-3f);
		const float (*a)[4] = (void *)m, (*b)[4] = (void *)(m + 12);
		for (int i = 0; i < 3; i++) for (int j = 0; j < 4; j++) {
			double sum = (double)a[i][0] * b[0][j] + (double)a[i][1] * b[1][j] + (double)a[i][2] * b[2][j];
			want[i][j] = (float)(j == 3 ? sum + a[i][3] : sum);
		}
		g32 out = page + 48 * RND(3);
		gcall(fastlibc_code_for("_concat_transforms", NULL), 3, page, page + 48, out);
		if (memcmp(want, G2H(out), sizeof want)) BAD("concat_transforms differs from the host");
	}
	// Divisions of 64-bit numbers of every length, and with quotients next to a step
	g32 quotient = host_lookup("___udivdi3"), rest = host_lookup("___umoddi3"), remainder = host_lookup("_fmod");
	for (int i = 0; i < RUNS; i++) {
#define WIDE (random_bits(&s) >> RND(64))
		uint64_t a = WIDE, b = WIDE;
		b += !b;
		if (!RND(4)) a = a / b * b - RND(2);
		uint32_t args[4] = { (uint32_t)a, (uint32_t)(a >> 32), (uint32_t)b, (uint32_t)(b >> 32) };
		uint64_t q = gcallv(quotient, 4, args, NULL), left = gcallv(rest, 4, args, NULL);
		if (q != a / b || left != a % b) BAD("%llu / %llu is %llu, %llu left", (unsigned long long)a, (unsigned long long)b, (unsigned long long)q, (unsigned long long)left);
		double x[2], got, want;
		uint64_t bits[2] = { WIDE ^ (uint64_t)RND(2) << 63, WIDE ^ (uint64_t)RND(2) << 63 };
		switch (RND(7)) {
		case 0: memcpy(x, bits, sizeof x); break;		// any numbers, also none
		case 1: x[0] = (double)(float)((int)RND(2000001) - 1000000) * 0.01, x[1] = RND(2) ? 360 : 256; break;
		case 2: x[0] = (double)RND(1u << 31) * 1.2345e-4, x[1] = 1 + RND(100) * 0.1; break;
		case 3: x[1] = (double)bits[1] * 1e-7 + 1e-9, x[0] = x[1] * RND(1u << 31); break;
		case 4:							// around the limits of its quick way
		case 5: {
			static const int from[4] = { -1070, -860, 850, 940 };
			x[1] = ldexp((double)(WIDE | 1), from[RND(4)] - 40 + (int)RND(80));
			x[0] = x[1] * ldexp((double)(WIDE | 1), (int)RND(40) - 30);
			break;
		}
		default: x[1] = (double)(1 + RND(1000)) * 0.1, x[0] = nextafter(x[1] * RND(1000), RND(2) ? 1e300 : -1e300);
		}
		memcpy(args, x, sizeof x);
		gcallv(remainder, 4, args, &got);
		want = fmod(x[0], x[1]);
		if (memcmp(&got, &want, 8) && !(isnan(got) && isnan(want))) BAD("fmod(%a, %a) is %a, not %a", x[0], x[1], got, want);
	}
	// Wide strings that part early or late, and clearing
	g32 wide = host_lookup("_wcscmp"), clear[2] = { host_lookup("_bzero"), host_lookup("___bzero") };
	for (int run = 0; run < 20000; run++) {
		int *a = G2H(page), *b = G2H(page + 512), n = (int)RND(100);
		for (int k = 0; k < n; k++) a[k] = b[k] = RND(9) ? (int)(1 + RND(400)) : -(int)RND(1u << 31);
		a[n] = b[n] = 0;
		if (RND(3)) (RND(2) ? a : b)[RND((uint32_t)n + 1)] = RND(2) ? 0 : (int)RND(500);
		if ((int)gcall(wide, 2, page, page + 512) != wcscmp(a, b)) BAD("wcscmp differs");
		uint8_t *cleared = G2H(page + 1024), expected[600];
		uint32_t from = RND(40), bytes = RND(500);
		memset(cleared, 7, 600), memset(expected, 7, 600), memset(expected + from, 0, bytes);
		gcall(clear[run & 1], 2, page + 1024 + from, bytes);
		if (memcmp(cleared, expected, 600)) BAD("bzero cleared something else");
	}
	for (int run = 0; run < 20000; run++) {
		float *q = G2H(page), want[3][4], (*m)[4] = G2H(page + 64);
		for (int k = 0; k < 4; k++) q[k] = (float)((int)RND(2000001) - 1000000) * (RND(2) ? 1e-6f : 1.37e-6f);
		for (int k = 0; k < 12; k++) want[k / 4][k % 4] = m[k / 4][k % 4] = (float)k;
		quaternion_matrix_math(q, want);
		gcall(fastlibc_code_for("_quaternion_matrix", NULL), 2, page, page + 64);
		if (memcmp(want, m, sizeof want)) BAD("quaternion_matrix differs from the host");
	}
	// strstr, wcschr, atoi, ___maskrune, mbstowcs against host libc
	g32 f_strstr = host_lookup("_strstr"), f_wcschr = host_lookup("_wcschr"), f_atoi = host_lookup("_atoi");
	g32 f_maskrune = host_lookup("___maskrune"), f_mbstowcs = host_lookup("_mbstowcs");
	{
		const g32 word = gmalloc(8), swap = host_lookup("_OSAtomicCompareAndSwap64Barrier"), make = host_lookup("__Znwm"), drop = host_lookup("__ZdlPv");
		const uint64_t was = 0x123456789abcdef0ull, new = 0xfedcba9800000001ull;
		*(uint64_t *)G2H(word) = was;
		for (int i = 0; i < 2; i++)		// the second time another number is there
			if ((g32)gcall(swap, 5, (g32)was, (g32)(was >> 32), (g32)new, (g32)(new >> 32), word) != !i || *(uint64_t *)G2H(word) != new) BAD("OSAtomicCompareAndSwap64 %d is wrong", i);
		gfree(word);
		g32 had[300];
		for (uint32_t i = 0; i < 300; i++) if (!(had[i] = (g32)gcall(make, 1, i * 8)) || gmalloc_size(had[i]) < i * 8) BAD("operator new(%u) is too short", i * 8);
		for (int i = 0; i < 300; i++) gcall(drop, 1, had[i]);
	}
	for (int run = 0; run < 20000; run++) {
		char *h = G2H(page + 4096 - 128), *nd = G2H(page);
		unsigned hlen = RND(100), nlen = RND(12);
		for (unsigned k = 0; k < hlen; k++) h[k] = (char)('a' + RND(4));
		h[hlen] = 0;
		for (unsigned k = 0; k < nlen; k++) nd[k] = (char)('a' + RND(4));
		nd[nlen] = 0;
		char *want_ss = strstr(h, nd);
		g32 got_ss = (g32)gcall(f_strstr, 2, H2G(h), H2G(nd));
		if (got_ss != (want_ss ? H2G(want_ss) : 0)) BAD("strstr differs");
		int *ws = G2H(page + 256);
		unsigned wlen = RND(40);
		for (unsigned k = 0; k < wlen; k++) ws[k] = (int)(1 + RND(12));
		ws[wlen] = 0;
		int wc = RND(5) ? (int)RND(14) : -(int)RND(100);
		wchar_t *want_wc = wcschr((const wchar_t *)ws, wc);
		g32 got_wc = (g32)gcall(f_wcschr, 2, H2G(ws), (uint32_t)wc);
		if (got_wc != (want_wc ? H2G(want_wc) : 0)) BAD("wcschr differs");
		char *num = G2H(page + 512);
		unsigned pos = 0;
		static const char ws_chars[] = " \t\n\r\v\f";
		for (unsigned k = RND(3); k--;) num[pos++] = ws_chars[RND(6)];
		if (RND(3)) num[pos++] = RND(2) ? '-' : '+';
		unsigned digs = RND(12);
		for (unsigned k = 0; k < digs; k++) num[pos++] = (char)('0' + RND(10));
		if (RND(2)) num[pos++] = 'x';
		num[pos] = 0;
		if ((int)gcall(f_atoi, 1, H2G(num)) != atoi(num)) BAD("atoi(%s) differs", num);
		int rc = RND(4) ? (int)RND(128) : (RND(2) ? -(int)RND(200) : (int)(128 + RND(400)));
		uint32_t rm = (uint32_t)(1u << RND(24)) | (RND(2) ? 0x0000ff00u : 0u);
		if ((uint32_t)gcall(f_maskrune, 2, (uint32_t)rc, rm) != (uint32_t)__maskrune(rc, rm)) BAD("maskrune(%d, %x) differs", rc, rm);
		char *src = G2H(page + 4096 - 80);
		unsigned slen = RND(60), dst_n = RND(70);
		for (unsigned k = 0; k < slen; k++) src[k] = (char)(1 + RND(RND(6) ? 127 : 255));
		src[slen] = 0;
		wchar_t *dst_g = G2H(page + 1024), dst_h[80];
		memset(dst_g, 0x5a, sizeof dst_h);
		memset(dst_h, 0x5a, sizeof dst_h);
		int null_dst = !RND(6);
		size_t want_mb = mbstowcs(null_dst ? NULL : dst_h, src, dst_n);
		uint32_t got_mb = (uint32_t)gcall(f_mbstowcs, 3, null_dst ? 0 : H2G(dst_g), H2G(src), dst_n);
		if (got_mb != (uint32_t)want_mb) BAD("mbstowcs len %u, not %zu", got_mb, want_mb);
		if (!null_dst && want_mb != (size_t)-1) {
			size_t check = want_mb < dst_n ? want_mb + 1 : dst_n;
			if (memcmp(dst_g, dst_h, check * sizeof(wchar_t))) BAD("mbstowcs data differs");
		}
	}
	// sscanf "%i %i %i", "%d %d %d", octal/hex/partial/other-format fallback
	g32 f_sscanf = host_lookup("_sscanf");
	for (int run = 0; run < 20000; run++) {
		char *src = G2H(page + 4096 - 96), *fmt = G2H(page + 64);
		int *out_g = G2H(page + 128), out_h[3];
		const char *fmt_s = RND(5) ? (RND(2) ? "%i %i %i" : "%d %d %d") : "%d %d";
		strcpy(fmt, fmt_s);
		switch (RND(6)) {
		case 0: snprintf(src, 90, "%d %d %d", (int)(RND(512)) - 256, (int)(RND(512)) - 256, (int)(RND(512)) - 256); break;
		case 1: snprintf(src, 90, "  +%u\t-%u  %u ", RND(100000), RND(100000), RND(100000)); break;
		case 2: snprintf(src, 90, "0%o 0x%x %d", RND(256), RND(256), (int)RND(256) - 128); break;
		case 3: snprintf(src, 90, "%d abc %d", (int)RND(100), (int)RND(100)); break;
		case 4: snprintf(src, 90, "999999999999 %d %d", (int)RND(100), (int)RND(100)); break;
		default: src[0] = 0; break;
		}
		out_g[0] = out_h[0] = 0x11111111;
		out_g[1] = out_h[1] = 0x22222222;
		out_g[2] = out_h[2] = 0x33333333;
		int want_sc = !strcmp(fmt_s, "%d %d")
			? sscanf(src, "%d %d", &out_h[0], &out_h[1])
			: sscanf(src, fmt_s, &out_h[0], &out_h[1], &out_h[2]);
		int got_sc = !strcmp(fmt_s, "%d %d")
			? (int)gcall(f_sscanf, 4, H2G(src), H2G(fmt), H2G(&out_g[0]), H2G(&out_g[1]))
			: (int)gcall(f_sscanf, 5, H2G(src), H2G(fmt), H2G(&out_g[0]), H2G(&out_g[1]), H2G(&out_g[2]));
		if (got_sc != want_sc || memcmp(out_g, out_h, sizeof out_h))
			BAD("sscanf(%s, %s) got %d (%d,%d,%d) want %d (%d,%d,%d)", src, fmt_s, got_sc, out_g[0], out_g[1], out_g[2], want_sc, out_h[0], out_h[1], out_h[2]);
	}
	static const char *const whole[] = { "_floor", "_ceil", "_floorf", "_ceilf" };
	static const float odd[] = { 0, -0.0f, 0.5f, -0.5f, 1, -1, 8388607.5f, -8388607.5f, 0x1p52f, INFINITY, -INFINITY, NAN };
	enum { ODD = sizeof odd / sizeof *odd };
	uint32_t *w = G2H(page);
	for (int i = 0; i < RUNS; i++) {
		uint64_t bits = random_bits(&s);
		double x = RND(4) ? ((double)RND(1u << 30) - 0x1p29) / (1 << RND(28)) : 0;
		if (!x && RND(2)) x = odd[RND(ODD)];
		else if (!x) memcpy(&x, &bits, 8);
		float fx = (float)x, fy = RND(4) ? odd[RND(ODD)] : fx, r;
		for (int k = 0; k < 4; k++) {
			double want = k == 0 ? floor(x) : k == 1 ? ceil(x) : k == 2 ? floorf(fx) : ceilf(fx);
			memcpy(w, &x, 8);
			if (k > 1) memcpy(w, &fx, 4);
			double got = gcall_fp(host_lookup(whole[k]), 2, w[0], w[1]);
			if (memcmp(&got, &want, 8) && !(got != got && want != want)) BAD("%s(%a) is %a, not %a", whole[k], k > 1 ? fx : x, got, want);
		}
		memcpy(w, &fx, 4), memcpy(w + 1, &fy, 4);
		for (int k = 0; k < 2; k++) {
			float want = k ? fmaxf(fx, fy) : fminf(fx, fy);
			r = (float)gcall_fp(host_lookup(k ? "_fmaxf" : "_fminf"), 2, w[0], w[1]);
			if (memcmp(&r, &want, 4) && !(r != r && want != want)) BAD("%s(%a, %a) is %a, not %a", k ? "fmaxf" : "fminf", fx, fy, r, want);
		}
	}
	if (!sincos_test() || !text_fix_test()) return 0;
	g32 key = page, get = host_lookup("_pthread_getspecific"), set = host_lookup("_pthread_setspecific"), self = host_lookup("_pthread_self");
	if ((g32)gcall(host_lookup("_pthread_key_create"), 2, key, 0)) BAD("no key");
	uint32_t k = *(uint32_t *)G2H(key);
	if ((g32)gcall(get, 1, k) || (g32)gcall(set, 2, k, 0x12345678) || (g32)gcall(get, 1, k) != 0x12345678) BAD("a thread value is lost");
	if (!(g32)gcall(self, 0) || (g32)gcall(self, 0) != (g32)gcall(self, 0)) BAD("pthread_self changes");
	if ((g32)gcall(host_lookup("_pthread_key_delete"), 1, k) || (g32)gcall(get, 1, k)) BAD("a deleted key keeps its value");
	low_free(order);
	low_free(page);
	return 1;
}
