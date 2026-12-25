// How far do the SSE2 copies made by patches/goldsrc_x87.c drift from the x87
// originals? Runs both on the same random input, taken from the ranges the game
// uses, and compares everything they write, return or pass to OpenGL.
//
//   mac32-test-x87-render <Half-Life folder> [inputs per function] [part/parts]
//
// First at 53-bit precision, where not one bit may differ: that checks the
// copies and this test. Then at 64-bit precision, which the game runs at. There
// differences are expected, and the table says how large and how frequent.
#include <architecture/i386/table.h>
#include <assert.h>
#include <i386/user_ldt.h>
#include <mach-o/loader.h>
#include <mach-o/nlist.h>
#include <math.h>
#include <pthread.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#include "../src/x87sse.h"

// Note every copy the patch asks for, and keep the originals in place.
static int note_translate(g32 fn, uint32_t size, struct x87sse_result *r);
static int note_install(g32 fn, g32 entry);
#define x87sse_translate_extended note_translate
#define x87sse_install note_install
#include "../patches/goldsrc_x87.c"
#undef x87sse_translate_extended
#undef x87sse_install

enum {
	TRAMPOLINE = 0x50000000, STACK = 0x51000000, STACK_SIZE = 0x100000,
	CODE = 0x52000000, CODE_SIZE = 0x400000,
	ARENA = 0x53000000, ARENA_SIZE = 0x100000,	// what the functions get pointers to
	GL_LOG = 0x54000000, GL_LOG_SIZE = 0x100000, GL_LOG_POS = GL_LOG,
	IMPORTS = 0x55000000,
	HW = 0x60000000, CLIENT = 0x70000000, PARTICLES = 0x74000000,
};
#define F(a) ((float *)G2H(a))
#define I(a) ((int32_t *)G2H(a))
#define U(a) ((uint32_t *)G2H(a))
#define H(a) ((int16_t *)G2H(a))
#define B(a) ((uint8_t *)G2H(a))
#undef D
#define D(a) ((double *)G2H(a))

// ---- running guest code ----

extern const uint8_t t_start[], t_end[], t_call32[], t_cs32[], t_tsd_off[];
static uint64_t (*call32)(g32 ip, g32 stack, double *st0);
static g32 code_free = CODE;

g32 low_pages(uint32_t size, int prot)
{
	(void)prot;
	g32 r = code_free;
	code_free += (size + 4095) & ~4095u;
	assert(code_free <= CODE + CODE_SIZE);
	return r;
}

g32 hfn_stub(struct hfn *h) { (void)h; return 0; }	// SetUp is not run here

static void map(g32 a, uint32_t size)
{
	void *p = mmap(G2H(a), size, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0);
	assert(p == G2H(a));
}

static void start_guest(void)
{
	union ldt_entry e = { 0 };
	e.code.limit00 = 0xffff;
	e.code.limit16 = 0xf;
	e.code.type = DESC_CODE_READ;
	e.code.dpl = 3;
	e.code.present = e.code.opsz = e.code.granular = 1;
	int sel = -1;
	for (int i = 16; i < 8192 && sel < 0; i++) sel = i386_set_ldt(i, &e, 1);
	assert(sel >= 0);
	pthread_key_t key;
	assert(!pthread_key_create(&key, NULL));
	map(TRAMPOLINE, 0x10000);
	map(STACK, STACK_SIZE);
	map(CODE, CODE_SIZE);
	map(ARENA, ARENA_SIZE);
	map(GL_LOG, GL_LOG_SIZE);
	map(IMPORTS, 0x10000);
	memcpy(G2H(TRAMPOLINE), t_start, (size_t)(t_end - t_start));
	*(uint16_t *)G2H(TRAMPOLINE + (t_cs32 - t_start)) = (uint16_t)(sel << 3 | 7);
	*(uint64_t *)G2H(TRAMPOLINE + (t_tsd_off - t_start)) = key * 8;
	call32 = G2H(TRAMPOLINE + (t_call32 - t_start));
}

static uint64_t run(g32 fn, int n, const uint32_t *args, double *st0)
{
	g32 sp = (STACK + STACK_SIZE - 0x1000 - 4 * (unsigned)n) & ~15u;
	memcpy(G2H(sp), args, 4 * (size_t)n);
	return call32(fn, sp, st0);
}

static void set_control_word(uint16_t cw) { __asm__ volatile("fldcw %0" : : "m"(cw)); }

// What the functions import. Results are rounded to double, as the loader's
// thunks do, so both sides get the same.
extern const uint8_t i_sin[], i_cos[], i_tan[], i_atan[], i_acos[], i_fmod[], i_sqrt[], i_atan2[], i_memcpy[], i_memset[], i_probe[], i_ret[], i_rect[], i_rect_null[], i_trap[], i_time[], i_zero[], i_entity[], i_strncpy[], i_trace[], i_matrix[], i_end[];
__asm__(
	".text\n.code32\n"
	"_i_sin: fldl 4(%esp); fsin; jmp 1f\n"
	"_i_cos: fldl 4(%esp); fcos; jmp 1f\n"
	"_i_tan: fldl 4(%esp); fptan; fstp %st(0); jmp 1f\n"
	"_i_atan: fldl 4(%esp); fld1; fpatan; jmp 1f\n"
	"_i_acos: fldl 4(%esp); fld %st(0); fmul %st(0); fld1; fsubp; fsqrt; fxch; fpatan\n"
	"1: fstpl 4(%esp); fldl 4(%esp); ret\n"
	"_i_fmod: fldl 12(%esp); fldl 4(%esp)\n"
	"2: fprem; fnstsw %ax; sahf; jp 2b; fstp %st(1); jmp 1b\n"
	"_i_sqrt: fldl 4(%esp); fsqrt; jmp 1b\n"
	"_i_atan2: fldl 4(%esp); fldl 12(%esp); fpatan; jmp 1b\n"
	"_i_memcpy: push %esi; push %edi; mov 12(%esp), %edi; mov 16(%esp), %esi; mov 20(%esp), %ecx\n"
	"	mov %edi, %eax; rep movsb; pop %edi; pop %esi; ret\n"
	"_i_memset: push %edi; mov 8(%esp), %edi; mov 12(%esp), %al; mov 16(%esp), %ecx; rep stosb; mov 8(%esp), %eax; pop %edi; ret\n"
	"_i_probe: push $0x21800000; fld1; fadds (%esp); fld1; fsubrp; fnstcw (%esp); pop %eax; ret\n"
	"_i_ret: ret\n"
	"_i_rect: mov 4(%esp), %eax; movups 8(%esp), %xmm0; movups 24(%esp), %xmm1\n"
	"	movhlps %xmm0, %xmm2; addps %xmm0, %xmm2; movhlps %xmm1, %xmm3; addps %xmm1, %xmm3\n"
	"	maxps %xmm1, %xmm0; minps %xmm3, %xmm2; subps %xmm0, %xmm2\n"
	"	movlps %xmm0, (%eax); movlps %xmm2, 8(%eax); ret $4\n"
	"_i_rect_null: xorps %xmm0, %xmm0; xor %eax, %eax; comiss 12(%esp), %xmm0; ja 3f; comiss 16(%esp), %xmm0; ja 3f; ret\n"
	"3: inc %eax; ret\n"
	"_i_trap: int3\n"
	"_i_time: flds 0x5307f000; ret\n"			// NOW
	"_i_zero: xor %eax, %eax; ret\n"
	"_i_entity: mov $0x53001000, %eax; ret\n"		// ENT
	"_i_strncpy: push %esi; push %edi; mov 12(%esp), %edi; mov 16(%esp), %esi; mov 20(%esp), %ecx; jecxz 5f\n"
	"4: lodsb; stosb; test %al, %al; loopnz 4b; rep stosb\n"
	"5: pop %edi; pop %esi; mov 4(%esp), %eax; ret\n"
	"_i_trace: push %esi; push %edi; mov 28(%esp), %edi; mov $0x5307f100, %esi; mov $17, %ecx\n"	// TRACE
	"	rep movsl; pop %edi; pop %esi; xor %eax, %eax; ret\n"
	"_i_matrix: push %esi; push %edi; mov 12(%esp), %esi; and $1, %esi; shl $6, %esi; add $0x5307f200, %esi\n"	// MATRICES
	"	mov 16(%esp), %edi; mov $16, %ecx; rep movsl; pop %edi; pop %esi; xor %eax, %eax; ret\n"
	"_i_end:\n.code64\n");

static g32 import(const char *name)
{
	static const struct { const char *name; const uint8_t *code; } known[] = {
		{ "_sin", i_sin }, { "_cos", i_cos }, { "_tan", i_tan }, { "_atan", i_atan }, { "_acos", i_acos }, { "_fmod", i_fmod }, { "_sqrt", i_sqrt }, { "_atan2", i_atan2 }, { "_memcpy", i_memcpy }, { "_memset", i_memset },
		{ "_CGRectIntersection", i_rect }, { "_CGRectIsNull", i_rect_null },
		{ "___snprintf_chk", i_zero }, { "_strncpy", i_strncpy },
	};
	if (!strcmp(name, "___stack_chk_guard")) return IMPORTS + 0x8000;
	for (size_t i = 0; i < sizeof known / sizeof known[0]; i++)
		if (!strcmp(name, known[i].name)) return IMPORTS + (g32)(known[i].code - i_sin);
	return IMPORTS + (g32)(i_trap - i_sin);
}

// ---- the game libraries ----

struct image { g32 base; uint8_t *file; size_t length; const struct nlist *syms; uint32_t nsyms; const char *names; };
static struct image hw = { .base = HW }, cl = { .base = CLIENT }, pm = { .base = PARTICLES };

const uint8_t *macho_file_bytes(struct image *img, size_t *length)
{
	*length = img->length;
	return img->file;
}

g32 macho_local_sym(struct image *img, const char *name)
{
	for (uint32_t i = 0; i < img->nsyms; i++) {
		const struct nlist *s = &img->syms[i];
		if (!(s->n_type & N_STAB) && (s->n_type & N_TYPE) == N_SECT && !strcmp(img->names + s->n_un.n_strx, name))
			return img->base + (g32)s->n_value;
	}
	return 0;
}

static uint64_t uleb(const uint8_t **p)
{
	uint64_t r = 0;
	int shift = 0;
	do r |= (uint64_t)(**p & 0x7f) << shift, shift += 7;
	while (*(*p)++ & 0x80);
	return r;
}

static void rebase(const struct image *img, const struct dyld_info_command *info, struct segment_command *const *seg)
{
	const uint8_t *p = img->file + info->rebase_off, *end = p + info->rebase_size;
	g32 a = 0;
	while (p < end) {
		uint8_t op = *p & REBASE_OPCODE_MASK, imm = *p++ & REBASE_IMMEDIATE_MASK;
		uint64_t count = 0, skip = 0;
		switch (op) {
		case REBASE_OPCODE_DONE: return;
		case REBASE_OPCODE_SET_TYPE_IMM: break;
		case REBASE_OPCODE_SET_SEGMENT_AND_OFFSET_ULEB: a = img->base + seg[imm]->vmaddr + (g32)uleb(&p); break;
		case REBASE_OPCODE_ADD_ADDR_ULEB: a += (g32)uleb(&p); break;
		case REBASE_OPCODE_ADD_ADDR_IMM_SCALED: a += imm * 4; break;
		case REBASE_OPCODE_DO_REBASE_IMM_TIMES: count = imm; break;
		case REBASE_OPCODE_DO_REBASE_ULEB_TIMES: count = uleb(&p); break;
		case REBASE_OPCODE_DO_REBASE_ADD_ADDR_ULEB: count = 1; skip = uleb(&p); break;
		case REBASE_OPCODE_DO_REBASE_ULEB_TIMES_SKIPPING_ULEB: count = uleb(&p); skip = uleb(&p); break;
		default: assert(!"rebase opcode");
		}
		while (count--) *U(a) += img->base, a += 4 + (g32)skip;
	}
}

static void load(struct image *img, const char *folder, const char *name)
{
	char path[2048];
	snprintf(path, sizeof path, "%s/%s", folder, name);
	FILE *f = fopen(path, "rb");
	if (!f) { perror(path); exit(2); }
	fseek(f, 0, SEEK_END);
	img->length = (size_t)ftell(f);
	rewind(f);
	img->file = malloc(img->length);
	assert(fread(img->file, 1, img->length, f) == img->length);
	fclose(f);

	struct mach_header *h = (void *)img->file;
	assert(h->magic == MH_MAGIC);
	struct segment_command *seg[8];
	unsigned nseg = 0;
	const struct dyld_info_command *info = NULL;
	const struct dysymtab_command *dy = NULL;
	uint8_t *lc = (uint8_t *)(h + 1);
	for (uint32_t i = 0; i < h->ncmds; i++, lc += ((struct load_command *)lc)->cmdsize)
		switch (((struct load_command *)lc)->cmd) {
		case LC_SEGMENT:
			assert(nseg < 8);
			seg[nseg] = (void *)lc;
			map(img->base + seg[nseg]->vmaddr, (seg[nseg]->vmsize + 4095) & ~4095u);
			memcpy(G2H(img->base + seg[nseg]->vmaddr), img->file + seg[nseg]->fileoff, seg[nseg]->filesize);
			nseg++;
			break;
		case LC_SYMTAB: {
			struct symtab_command *s = (void *)lc;
			img->syms = (void *)(img->file + s->symoff);
			img->nsyms = s->nsyms;
			img->names = (char *)img->file + s->stroff;
			break;
		}
		case LC_DYSYMTAB: dy = (void *)lc; break;
		case LC_DYLD_INFO: case LC_DYLD_INFO_ONLY: info = (void *)lc; break;
		}
	assert(info && dy && img->syms);
	rebase(img, info, seg);
	const uint32_t *indirect = (void *)(img->file + dy->indirectsymoff);
	for (unsigned s = 0; s < nseg; s++) {
		const struct section *x = (void *)(seg[s] + 1);
		for (uint32_t k = 0; k < seg[s]->nsects; k++, x++) {
			uint32_t type = x->flags & SECTION_TYPE, size = type == S_SYMBOL_STUBS ? x->reserved2 : 4;
			if (type != S_SYMBOL_STUBS && type != S_NON_LAZY_SYMBOL_POINTERS) continue;
			for (uint32_t i = 0; i < x->size / size; i++) {
				uint32_t sym = indirect[x->reserved1 + i];
				if (sym & (INDIRECT_SYMBOL_LOCAL | INDIRECT_SYMBOL_ABS)) continue;
				if ((img->syms[sym].n_type & N_TYPE) != N_UNDF) continue;
				g32 at = img->base + x->addr + i * size, to = import(img->names + img->syms[sym].n_un.n_strx);
				if (type == S_SYMBOL_STUBS) *B(at) = 0xe9, *U(at + 1) = to - at - 5;
				else *U(at) = to;
			}
		}
	}
}

static g32 sym(struct image *img, const char *name)
{
	g32 a = macho_local_sym(img, name);
	if (!a) fprintf(stderr, "no symbol %s\n", name), exit(2);
	return a;
}

// ---- the copies ----

static struct copy { g32 fn, entry; int hooked; } copies[256];
static unsigned ncopies;

static int note_translate(g32 fn, uint32_t size, struct x87sse_result *r)
{
	int ok = x87sse_translate_extended(fn, size, r);
	assert(ncopies < 256);
	if (ok) copies[ncopies++] = (struct copy){ fn, r->entry, 0 };
	return ok;
}

static int note_install(g32 fn, g32 entry)
{
	assert(ncopies && copies[ncopies - 1].fn == fn && copies[ncopies - 1].entry == entry);
	return copies[ncopies - 1].hooked = 1;
}

// ---- random input ----

static uint64_t rng;
static uint32_t rnd(void)
{
	rng ^= rng << 13;
	rng ^= rng >> 7;
	rng ^= rng << 17;
	return (uint32_t)(rng >> 32);
}
static uint32_t below(uint32_t n) { return (uint32_t)((uint64_t)rnd() * n >> 32); }
static float uniform(float lo, float hi) { return lo + (hi - lo) * (float)(rnd() * 0x1p-32); }
// Positions arrive over the network in 1/8 units; interpolated ones are arbitrary.
static float coord_in(float r) { return rnd() & 1 ? roundf(uniform(-r, r) * 8) / 8 : uniform(-r, r); }
static float coord(void) { return coord_in(4096); }
// Angles arrive as 16-bit fractions of a circle.
static float angle(void) { return rnd() & 1 ? (float)((int)below(65536) - 32768) * (360.0f / 65536) : uniform(-180, 180); }
static void coords(g32 a, int n, float r) { for (int i = 0; i < n; i++) F(a)[i] = coord_in(r); }
static void direction(g32 a)
{
	float x, y, z, l;
	do x = uniform(-1, 1), y = uniform(-1, 1), z = uniform(-1, 1), l = x * x + y * y + z * z;
	while (l > 1 || l < 1e-4f);
	l = 1 / sqrtf(l);
	F(a)[0] = x * l, F(a)[1] = y * l, F(a)[2] = z * l;
}
// mplane_t; most of a map's planes are axial
static void plane(g32 a, float r)
{
	uint32_t type = below(6);
	if (type < 3) F(a)[0] = F(a)[1] = F(a)[2] = 0, F(a)[type] = 1;
	else direction(a), type = 3;
	F(a)[3] = type < 3 ? roundf(uniform(-r, r)) : uniform(-r, r);
	B(a)[0x10] = (uint8_t)type;
	B(a)[0x11] = (uint8_t)((F(a)[0] < 0) | (F(a)[1] < 0) << 1 | (F(a)[2] < 0) << 2);
}
// a rotation and a position, as the studio code's bone matrices
static void matrix(g32 a)
{
	float s[3], c[3];
	for (int i = 0; i < 3; i++) { float x = angle() * (float)M_PI / 180; s[i] = sinf(x), c[i] = cosf(x); }
	float m[12] = {
		c[0] * c[1], s[2] * s[0] * c[1] - c[2] * s[1], c[2] * s[0] * c[1] + s[2] * s[1], coord(),
		c[0] * s[1], s[2] * s[0] * s[1] + c[2] * c[1], c[2] * s[0] * s[1] - s[2] * c[1], coord(),
		-s[0], s[2] * c[0], c[2] * c[0], coord(),
	};
	memcpy(G2H(a), m, sizeof m);
}

// ---- one test per function ----

enum { NOTHING, INT, FLOAT };		// what it returns
static struct { g32 at; int count, type; } outs[16];
static unsigned nouts;
static void floats(g32 at, int count) { outs[nouts].at = at, outs[nouts].count = count, outs[nouts++].type = FLOAT; }
static void ints(g32 at, int count) { outs[nouts].at = at, outs[nouts].count = count, outs[nouts++].type = INT; }

static uint32_t arg[12];
static int nargs;
static void args(int n, const uint32_t *a) { memcpy(arg, a, 4 * (size_t)n); nargs = n; }
#define ARGS(...) args(sizeof (uint32_t[]){ __VA_ARGS__ } / 4, (uint32_t[]){ __VA_ARGS__ })
static uint32_t bits(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }

enum { A = ARENA, OUT = ARENA + 0x80000, ENT = ARENA + 0x1000, MODEL = ARENA + 0x3000, SURFS = ARENA + 0x4000,
       PLANES = ARENA + 0x6000, TEXINFO = ARENA + 0x7000, NODES = ARENA + 0x8000, LIGHTS = ARENA + 0x20000,
       HDR = ARENA + 0x10000 };
static g32 g_cl, g_currententity, g_time, g_vpn, g_vright, g_vup, g_r_origin;

static void entity(void);
static void t_VectorMA(void) { coords(A, 3, 4096); direction(A + 12); ARGS(A, bits(uniform(-512, 512)), A + 12, OUT); floats(OUT, 3); }
static void t_VectorScale(void) { coords(A, 3, 4096); ARGS(A, bits(uniform(-2, 2)), OUT); floats(OUT, 3); }
static void t_VectorNormalize(void)
{
	coords(A, 3, rnd() & 1 ? 1 : 4096);
	if (!below(16)) F(A)[below(3)] = 0;
	if (!below(64)) memset(G2H(A), 0, 12);
	ARGS(A);
	floats(A, 3);
}
static void t_Length(void) { coords(A, 3, 4096); ARGS(A); }
static void t_VectorCompare(void)
{
	coords(A, 3, 4096);
	memcpy(G2H(A + 12), G2H(A), 12);
	if (rnd() & 1) U(A + 12)[below(3)] ^= 1;
	ARGS(A, A + 12);
}
static void t_SignbitsForPlane(void) { plane(A, 4096); ARGS(A); }
static void box(g32 a)		// mins, maxs
{
	coords(a, 3, 4096);
	for (int i = 0; i < 3; i++) F(a)[3 + i] = F(a)[i] + roundf(uniform(0, 512));
}
static void t_BoxOnPlaneSide(void)
{
	box(A);
	plane(A + 32, 4096);
	if (rnd() & 1) {	// touching or nearly: through a corner
		float *n = F(A + 32), *b = F(A), d = 0;
		for (int i = 0; i < 3; i++) d += n[i] * b[i + 3 * (int)below(2)];
		n[3] = d;
	}
	ARGS(A, A + 12, A + 32);
}
static void t_AngleVectors(void) { for (int i = 0; i < 3; i++) F(A)[i] = angle(); ARGS(A, OUT, OUT + 12, OUT + 24); floats(OUT, 9); }
static void t_R_CullBox(void)
{
	static g32 frustum;
	if (!frustum) frustum = sym(&hw, "_frustum");
	box(A);
	for (int i = 0; i < 4; i++) plane(frustum + 20 * (g32)i, 4096);
	ARGS(A, A + 12);
}

// A map of 7 nodes with 3 surfaces each, 512 units wide. Lightmaps are filled
// once: their contents do not matter.
enum { WORLD = 512, NNODES = 7, PER_NODE = 3 };
static void world(void)
{
	static int lit;
	if (!lit) for (int i = lit = 1; i < 0x4000; i++) B(LIGHTS)[i] = (uint8_t)(i * 7);
	*U(g_cl + 0x1a34ec) = MODEL;
	*U(MODEL + 0xa4) = NODES;
	*U(MODEL + 0xb4) = SURFS;
	*U(MODEL + 0x17c) = LIGHTS;
	for (g32 n = 0; n < NNODES; n++) {
		g32 node = NODES + n * 0x40, p = PLANES + n * 20;
		plane(p, WORLD / 2);
		*I(node) = 0;
		*U(node + 0x24) = p;
		for (g32 c = 0; c < 2; c++) {
			g32 child = 2 * n + 1 + c;
			*U(node + 0x28 + 4 * c) = NODES + (child < NNODES ? child : NNODES) * 0x40;
		}
		H(node + 0x30)[0] = (int16_t)(n * PER_NODE);
		H(node + 0x32)[0] = PER_NODE;
		for (g32 s = n * PER_NODE; s < (n + 1) * PER_NODE; s++) {
			g32 surf = SURFS + s * 0x5c, tex = TEXINFO + s * 0x28;
			memset(G2H(surf), 0, 0x5c);
			*U(surf + 4) = p;
			for (int axis = 0; axis < 2; axis++) {
				if (below(4)) {
					memset(G2H(tex + 16 * (g32)axis), 0, 12);
					F(tex + 16 * (g32)axis)[below(3)] = below(4) ? 1 : 1 / uniform(0.25f, 4);
				} else direction(tex + 16 * (g32)axis);
				F(tex + 16 * (g32)axis)[3] = below(2) ? roundf(uniform(-128, 128)) : uniform(-128, 128);
				H(surf + 0x14)[axis] = (int16_t)(16 * ((int)below(48) - 32));
				H(surf + 0x18)[axis] = (int16_t)(16 * (1 + (int)below(16)));
			}
			*U(surf + 0x2c) = tex;
			*U(surf + 0x3c) = below(2) ? 0xffffff00 : 0xffff0100;
			*U(surf + 0x54) = LIGHTS;
		}
	}
	*I(NODES + NNODES * 0x40) = -1;
}
static void t_SurfaceAtPoint(void) { world(); coords(A, 6, WORLD / 2); ARGS(MODEL, NODES, A, A + 12); }
static void light(g32 a, float r)	// dlight_t
{
	coords(a, 3, r);
	F(a)[3] = below(8) ? roundf(uniform(1, 400)) : uniform(0, 400);
	*U(a + 0x10) = rnd();
	F(a)[5] = (float)*D(g_time) + uniform(-1, 4);
	F(a)[7] = below(4) ? 0 : 32;
	*U(a + 0x20) = 0;
}
static void t_R_MarkLights(void)
{
	world();
	light(A, WORLD / 2);
	ARGS(A, 1u << below(32), NODES);
	ints(SURFS, NNODES * PER_NODE * 0x5c / 4);		// dlightframe and dlightbits
}
static void t_R_AddDynamicLights(void)
{
	static g32 lights, block;
	if (!lights) lights = sym(&hw, "_cl_dlights"), block = sym(&hw, "_blocklights");
	world();
	for (g32 i = 0; i < 4; i++) light(lights + i * 0x28, WORLD / 2);
	*U(SURFS + 0x34) = 1 + below(15);
	*U(g_currententity) = ENT;
	if (below(4)) memset(G2H(ENT + 0xb48), 0, 12);
	else coords(ENT + 0xb48, 3, 32);
	memset(G2H(block), 0, 17 * 17 * 16);
	ARGS(SURFS);
	ints(block, 17 * 17 * 4);
}
static void header(g32 bones)
{
	static g32 slot;
	if (!slot) slot = sym(&hw, "_pstudiohdr");
	*U(slot) = HDR;
	*U(HDR + 0x8c) = bones;
}
static void t_R_StudioSetupLighting(void)
{
	static g32 o[6];
	if (!o[0]) {
		const char *names[6] = { "_r_ambientlight", "_r_shadelight", "_r_plightvec", "_r_blightvec", "_r_icolormix", "_r_colormix" };
		for (int i = 0; i < 6; i++) o[i] = sym(&hw, names[i]);
	}
	static g32 bones;
	if (!bones) bones = sym(&hw, "_lighttransform");
	header(4);
	for (g32 i = 0; i < 4; i++) matrix(bones + 48 * i);
	I(A)[0] = (int)below(128), I(A)[1] = (int)below(192);
	for (int i = 2; i < 5; i++) F(A)[i] = (float)below(256) / (float)(1 + below(255));	// colour / brightness
	for (int i = 2; i < 5; i++) if (F(A)[i] > 1) F(A)[i] = 1;
	*U(A + 20) = A + 32;
	direction(A + 32);
	ARGS(A);
	ints(o[0], 1), floats(o[1], 1), floats(o[2], 3), floats(o[3], 12), ints(o[4], 3), floats(o[5], 3);
}
static void t_R_StudioEntityLight(void)
{
	static g32 lights, count, local, r2, linear;
	if (!lights) {
		lights = sym(&hw, "_cl_elights"), count = sym(&hw, "_numlights"), local = sym(&hw, "_locallight");
		r2 = sym(&hw, "_locallightR2"), linear = sym(&hw, "_locallinearlight");
		for (int i = 0; i < 1024; i++) I(sym(&hw, "_lineargammatable"))[i] = i;
	}
	*U(g_currententity) = ENT;
	*U(ENT) = 1;
	coords(ENT + 0xb48, 3, 1024);
	memset(G2H(lights), 0, 64 * 0x28);
	for (g32 i = 0; i < 8; i++) {
		g32 l = lights + 0x28 * below(64);
		light(l, 1024);
		if (!below(8)) *U(l + 0x20) = 1;
		if (!below(4)) F(l)[0] = F(ENT + 0xb48)[0];
	}
	memset(G2H(local), 0, 12), memset(G2H(r2), 0, 12), memset(G2H(linear), 0, 36);
	ARGS(A);
	ints(count, 1), ints(local, 3), floats(r2, 3), ints(linear, 9), floats(lights, 64 * 10);
}
static void vert(g32 a)
{
	coords(a, 3, 4096);
	F(a)[3] = below(8) ? uniform(-1, 2) : (float)below(2);
	F(a)[4] = below(8) ? uniform(-1, 2) : (float)below(2);
	F(a)[5] = uniform(0, 1), F(a)[6] = uniform(0, 1);
}
static void t_Intersect(void)
{
	uint32_t edge = below(4), at = edge < 2 ? 3 : 4;
	vert(A), vert(A + 28);
	float limit = edge & 1;		// the caller asks only for edges that cross it
	F(A)[at] = limit + uniform(0.001f, 1), F(A + 28)[at] = limit - uniform(0.001f, 1);
	ARGS(A, A + 28, edge, OUT);
	floats(OUT, 5);
}
static void t_SHClip(void)
{
	uint32_t n = 3 + below(5);
	for (g32 i = 0; i < n; i++) vert(A + 28 * i);
	memset(G2H(OUT), 0, 16 * 28);
	ARGS(A, n, OUT, below(4));
	floats(OUT, 16 * 7);
}
static void polygon(g32 a, uint32_t n)	// glpoly_t
{
	*U(a + 8) = n;
	for (g32 i = 0; i < n; i++) {
		coords(a + 16 + 28 * i, 3, 4096);
		for (int k = 3; k < 7; k++) F(a + 16 + 28 * i)[k] = uniform(-4, 4);
	}
}
static void texture(g32 a) { memset(G2H(a), 0, 0x40); U(a)[4] = 16 * (1 + below(16)), U(a)[5] = 16 * (1 + below(16)); }
static void textured(void)	// SURFS[0] with one polygon and its texture
{
	*U(SURFS + 0x24) = A + 0x100;
	polygon(A + 0x100, 3 + below(6));
	*U(SURFS + 0x2c) = TEXINFO;
	*U(TEXINFO + 0x24) = A + 0x40;
	texture(A + 0x40);
}
static void t_R_DecalVertsClip(void)
{
	static g32 v, o;
	if (!v) v = sym(&hw, "_vert"), o = sym(&hw, "_outvert");
	memset(G2H(v), 0, 16 * 28), memset(G2H(o), 0, 16 * 28);
	textured();
	texture(A + 0x80);
	F(A)[2] = uniform(-4, 4), F(A)[3] = uniform(-4, 4), F(A)[4] = 1;
	H(A)[11] = (int16_t)(rnd() & 0x38);
	for (g32 i = 0; i < 8; i++) F(A + 0x110 + 28 * i)[3] = F(A)[2] + uniform(-2, 2), F(A + 0x110 + 28 * i)[4] = F(A)[3] + uniform(-2, 2);
	ARGS(0, A, SURFS, A + 0x80, OUT);
	ints(OUT, 1), ints(A + 0x14, 1), floats(v, 16 * 7), floats(o, 16 * 7);
}
static void t_DT_SetTextureCoordinates(void) { ARGS(bits(uniform(0, 1)), bits(uniform(0, 1))); }
static void t_tri_GL_Brightness(void)
{
	static g32 c[4];
	if (!c[0]) c[0] = sym(&hw, "_gGlR"), c[1] = sym(&hw, "_gGlG"), c[2] = sym(&hw, "_gGlB"), c[3] = sym(&hw, "_gGlW");
	for (int i = 0; i < 4; i++) *F(c[i]) = uniform(0, 1);
	ARGS(bits(uniform(0, 1)));
}
static void t_tri_GL_Color4f(void)
{
	entity();
	ARGS(bits(uniform(0, 1.2f)), bits(uniform(0, 1.2f)), bits(uniform(0, 1.2f)), bits(uniform(0, 1.2f)));
}
static void rectangle(uint32_t *r)	// left, top, right, bottom on the screen
{
	r[0] = below(1800), r[1] = below(1000);
	r[2] = r[0] + 1 + below(200), r[3] = r[1] + 1 + below(100);
}
static void scissor(void)
{
	static g32 on, rect;
	if (!on) on = sym(&hw, "_g_bScissor"), rect = sym(&hw, "_g_ScissorRect");
	uint32_t r[4];
	rectangle(r);
	*B(on) = (uint8_t)(below(4) != 0);
	U(rect)[0] = r[0], U(rect)[1] = r[2] + 400, U(rect)[2] = r[1], U(rect)[3] = r[3] + 200;
}
static uint32_t atlas(void) { return bits((float)below(257) / 256); }
static void t_ScissorRect_TCoords(void)
{
	uint32_t r[4];
	scissor();
	rectangle(r);
	memset(G2H(OUT), 0, 32);
	ARGS(r[0], r[1], r[2], r[3], atlas(), atlas(), atlas(), atlas(), OUT, OUT + 16);
	ints(OUT, 4), floats(OUT + 16, 4);
}
static void t_drawPrintChar(void)
{
	static g32 used, buffer;
	if (!used) used = sym(&hw, "__ZL26g_iVertexBufferEntriesUsed"), buffer = sym(&hw, "__ZL14g_VertexBuffer");
	uint32_t r[4];
	scissor();
	rectangle(r);
	*U(used) = 0;
	*U(A + 0x24) = 0;
	memset(G2H(buffer), 0, 64);
	ARGS(A, r[0], r[1], r[2] - r[0], r[3] - r[1], atlas(), atlas(), atlas(), atlas());
	ints(used, 1), floats(buffer, 16);
}
static void entity(void)	// cl_entity_t
{
	coords(ENT + 0xb48, 3, 4096);
	for (int i = 0; i < 3; i++) F(ENT + 0xb54)[i] = angle();
	coords(ENT + 0xb10, 3, 4096);
	*U(g_currententity) = ENT;
	*U(ENT + 0x300) = rnd() | 0x01010101;
}
static void t_R_RotateForEntity(void)
{
	entity();
	float now = (float)*D(g_time);
	*U(ENT + 0x308) = below(4) != 0;				// movetype
	F(ENT)[0x30c / 4] = now + uniform(-0.1f, 0.1f);			// animtime and the previous one
	F(ENT)[0xb10 / 4] = F(ENT)[0x30c / 4] - (below(8) ? 0.1f : 0);
	for (int i = 0; i < 3; i++) {					// previous origin and angles
		F(ENT + 0xb1c)[i] = F(ENT + 0xb48)[i] + coord_in(32);
		F(ENT + 0xb28)[i] = angle();
	}
	coords(A, 3, 4096);
	ARGS(A, ENT);
}
static void view(void)
{
	// the original AngleVectors, for a consistent set of axes
	for (int i = 0; i < 3; i++) F(A + 0xf00)[i] = angle();
	run(sym(&hw, "_AngleVectors"), 4, (uint32_t[]){ A + 0xf00, g_vpn, g_vright, g_vup }, NULL);
}
static void t_R_GetSpriteAxes(void)
{
	static g32 modelorg;
	if (!modelorg) modelorg = sym(&hw, "_modelorg");
	entity();
	direction(g_vpn), direction(g_vright), direction(g_vup);
	coords(modelorg, 3, 1024);
	if (rnd() & 1) F(ENT + 0xb54)[2] = 0;
	memset(G2H(OUT), 0, 36);
	ARGS(ENT, below(5), OUT, OUT + 12, OUT + 24);
	floats(OUT, 9);
}
static void t_R_SpriteColor(void)
{
	static g32 c[4];
	if (!c[0]) c[0] = sym(&hw, "_filterMode"), c[1] = sym(&hw, "_filterColorRed"), c[2] = sym(&hw, "_filterColorGreen"), c[3] = sym(&hw, "_filterColorBlue");
	entity();
	*U(c[0]) = 1;
	for (int i = 1; i < 4; i++) *F(c[i]) = below(4) ? uniform(0, 1) : 0.1f * (float)below(11);
	*U(ENT + 0x2f8) = below(6);
	ARGS(OUT, ENT, below(257));
	ints(OUT, 3);
}
static void t_R_TextureAnimation(void)
{
	static g32 table;
	if (!table) table = sym(&hw, "_R_TextureAnimation.rtable");
	*U(table) = 1;
	*U(g_currententity) = ENT;
	F(ENT)[0x2e0 / 4] = 0;
	*U(SURFS + 0x2c) = TEXINFO;
	*U(TEXINFO + 0x24) = A;
	uint32_t n = 2 + below(8);
	for (uint32_t i = 0; i < n; i++) {
		g32 t = A + 0x40 * i;
		*U(t) = '+';
		U(t)[8] = n, U(t)[9] = i, U(t)[10] = i + 1, U(t)[11] = A + 0x40 * ((i + 1) % n), U(t)[12] = 0;
	}
	ARGS(SURFS);
}
static void t_AddTEntity(void)
{
	static g32 count, max, list;
	if (!count) count = sym(&hw, "_numTransObjs"), max = sym(&hw, "_maxTransObjs"), list = sym(&hw, "_transObjects");
	entity();
	coords(g_r_origin, 3, 4096);
	*U(ENT + 0xb94) = MODEL;
	*U(MODEL + 0x44) = below(2);
	*U(ENT + 0x2f8) = below(6);
	box(MODEL + 0x54);
	*U(max) = 512, *U(list) = OUT, *U(count) = 8;
	float d = 4e7f;
	for (int i = 0; i < 9; i++) U(OUT)[2 * i] = (uint32_t)i, F(OUT)[2 * i + 1] = d, d *= uniform(0.3f, 1);
	ARGS(ENT);
	ints(count, 1);
	floats(OUT, 18);
}
static void t_DrawGLPolyScroll(void) { entity(); textured(); ARGS(SURFS, ENT); }
static void t_DrawGLSolidPoly(void)
{
	static g32 blend, wire;
	if (!blend) blend = sym(&hw, "_r_blend"), wire = sym(&hw, "_gl_wireframe");
	entity();
	*F(blend) = uniform(0, 1);
	F(wire)[3] = (float)below(3);
	polygon(A, 3 + below(6));
	ARGS(A);
}
static void t_R_StudioCheckBBox(void)
{
	static g32 cullbox, rotation, frustum;
	if (!cullbox) cullbox = sym(&hw, "_r_cullsequencebox"), rotation = sym(&hw, "_rotationmatrix"), frustum = sym(&hw, "_frustum");
	entity();
	header(0);
	matrix(rotation);
	for (int i = 0; i < 3; i++) F(rotation)[4 * i + 3] = F(ENT + 0xb48)[i];
	memset(G2H(HDR + 0x58), 0, 48);
	if (rnd() & 1) box(HDR + 0x70), coords(HDR + 0x70, 3, 32);
	*U(HDR + 0xa4) = 2, *U(HDR + 0xa8) = 0x100;
	*U(ENT + 0x2dc) = below(3);
	for (g32 i = 0; i < 2; i++) for (int k = 0; k < 3; k++) F(HDR + 0x160 + i * 0xb0)[k] = -uniform(8, 48), F(HDR + 0x160 + i * 0xb0)[k + 3] = uniform(8, 48);
	*F(cullbox + 12) = 1;
	coords(g_r_origin, 3, 4096);
	direction(g_vpn);
	for (g32 i = 0; i < 4; i++) {	// planes near the entity
		plane(frustum + 20 * i, 1);
		float *p = F(frustum + 20 * i), *o = F(ENT + 0xb48);
		p[3] = p[0] * o[0] + p[1] * o[1] + p[2] * o[2] + uniform(-100, 40);
	}
	ARGS(0);
}
static void t_R_DrawParticles(void)
{
	static g32 active, unused, tracers, palette, filter, move;
	if (!active) {
		active = sym(&hw, "_active_particles"), unused = sym(&hw, "_free_particles"), tracers = sym(&hw, "_gpActiveTracers");
		filter = sym(&hw, "_filterMode"), move = sym(&hw, "_movevars");
		palette = ARENA + 0x40000;
		*U(sym(&hw, "_host_basepal")) = palette;
		for (int i = 0; i < 2048; i++) B(palette)[i] = (uint8_t)(i * 37);
		*B(HW + 0xe1120) = 0xc3;		// the beams, which follow the particles
	}
	view();
	coords(g_r_origin, 3, 4096);
	*U(filter) = 0;
	*F(move) = 800;
	D(g_time)[1] = D(g_time)[0] - uniform(0.004f, 0.02f);
	*U(tracers) = 0;
	uint32_t n = 1 + below(4);
	*U(active) = OUT, *U(unused) = 0;
	for (g32 i = 0; i < n; i++) {		// particle_t
		g32 p = OUT + 0x40 * i;
		memset(G2H(p), 0, 0x40);
		for (int k = 0; k < 3; k++) F(p)[k] = F(g_r_origin)[k] + F(g_vpn)[k] * 300 + coord_in(200);
		H(p + 0xc)[0] = (int16_t)below(256);
		*U(p + 0x10) = i + 1 < n ? p + 0x40 : 0;
		coords(p + 0x14, 3, 200);
		F(p)[8] = uniform(0, 9);			// ramp
		F(p)[9] = (float)*D(g_time) + uniform(-0.1f, 2);	// die
		*U(p + 0x28) = below(8);
	}
	for (g32 i = 0; i < n; i++) floats(OUT + 0x40 * i, 3), ints(OUT + 0x40 * i + 12, 2), floats(OUT + 0x40 * i + 0x14, 5);
}
static void t_cl_entity(void)
{
	for (int i = 0; i < 0xbb8 / 4; i++) U(A)[i] = below(2) ? rnd() : bits(coord());
	for (int i = 0; i < 0xbb8 / 4; i++) if ((U(A)[i] & 0x7f800000) == 0x7f800000) U(A)[i] = 0;	// no NaN
	memset(G2H(OUT), 0, 0xbb8);
	ARGS(OUT, A);
	ints(OUT, 0xbb8 / 4);
}
static void quaternion(g32 a)
{
	float l = 0;
	for (int i = 0; i < 4; i++) F(a)[i] = uniform(-1, 1), l += F(a)[i] * F(a)[i];
	for (int i = 0; i < 4; i++) F(a)[i] /= sqrtf(l);
}
static void t_StudioSlerpBones(void)
{
	*U(A + 0x40) = HDR;
	*U(HDR + 0x8c) = 4;
	g32 q1 = OUT, p1 = OUT + 64, q2 = A + 0x200, p2 = A + 0x300;
	for (g32 i = 0; i < 4; i++) quaternion(q1 + 16 * i), quaternion(q2 + 16 * i);
	coords(p1, 12, 64), coords(p2, 12, 64);
	ARGS(A, q1, p1, q2, p2, bits(below(8) ? uniform(0, 1) : uniform(-1, 2)));
	floats(OUT, 28);
}

static void t_QuaternionSlerp(void)
{
	quaternion(A), quaternion(A + 16);
	if (!below(8)) for (int i = 0; i < 4; i++) F(A)[4 + i] = F(A)[i] * (below(2) ? 1 : 1.0001f);	// nearly equal
	if (!below(8)) for (int i = 0; i < 4; i++) F(A)[4 + i] = -F(A)[i];				// opposite
	ARGS(A, A + 16, bits(uniform(0, 1)), OUT);
	floats(A, 8), floats(OUT, 4);
}

// ---- particleman.dylib, and the trace it calls ----

enum { NOW = ARENA + 0x7f000, TRACE = ARENA + 0x7f100, MATRICES = ARENA + 0x7f200, EVENTS = IMPORTS + 0x9400, TRIANGLES = IMPORTS + 0x9500,
       CLIPNODES = ARENA + 0x30000, HULL = ARENA + 0x31000, PMOVE = ARENA + 0x32000, MAX_CLIPNODES = 31 };
static void direction_or_zero(g32 a) { if (below(4)) direction(a); else memset(G2H(a), 0, 12); }

static void t_VectorAngles(void) { coords(A, 3, 1); if (!below(8)) F(A)[0] = F(A)[1] = 0; ARGS(A, OUT); floats(OUT, 3); }
static void frustum(void)
{
	for (g32 i = 0; i < 6; i++) direction(A + 16 * i), F(A + 16 * i)[3] = uniform(-512, 512);
}
static void t_NormalizeFrustumPlane(void) { frustum(); for (int i = 0; i < 24; i++) F(A)[i] *= 3; ARGS(0, A, below(6)); floats(A, 24); }
static void t_CalculateFrustum(void)		// from OpenGL's modelview and projection matrices
{
	float m[12];
	matrix(A);
	memcpy(m, G2H(A), sizeof m);
	memset(G2H(MATRICES), 0, 128);
	for (int c = 0; c < 4; c++) for (int k = 0; k < 3; k++) F(MATRICES)[4 * c + k] = m[4 * k + c];
	F(MATRICES)[15] = 1;
	float *p = F(MATRICES + 64), x = uniform(0.5f, 1.5f);
	p[0] = 1 / x, p[5] = 1.333f / x, p[10] = -1.002f, p[11] = -1, p[14] = -8.008f;
	memset(G2H(OUT), 0, 96);
	ARGS(OUT);
	floats(OUT, 24);
}
static void t_PointInside(void) { frustum(); coords(OUT, 3, 1024); ARGS(A, U(OUT)[0], U(OUT)[1], U(OUT)[2]); }
static void t_VolumeInside(void) { t_PointInside(); arg[nargs++] = bits(uniform(1, 200)); }

// One puff (CCoreTriangleEffect) somewhere in its life
static void t_puff(void)
{
	static g32 old, gravity;
	if (!old) old = sym(&pm, "_g_flOldTime"), gravity = sym(&pm, "_g_flGravity");
	*F(NOW) = (float)*D(g_time);
	*F(old) = *F(NOW) - uniform(0.001f, 0.03f);
	*F(gravity) = 800;
	memset(G2H(A), 0, 0x140);
	*U(A) = A + 0x200;					// virtual functions: all do nothing
	for (g32 i = 0; i < 32; i++) *U(A + 0x200 + 4 * i) = IMPORTS + (g32)(i_ret - i_sin);
	*U(A + 4) = below(16);					// how to cull
	*F(A + 8) = *F(NOW) + uniform(-1, 1);			// next visibility check
	static const uint32_t collides[] = { 0x20, 0x1000, 0x2000, 0x10000, 0x20000, 0x8000, 0x4000 };
	for (int i = 0; i < 3; i++) *U(A + 0x10) |= collides[below(7)];
	*F(A + 0x18) = uniform(1, 200);				// size
	*F(A + 0x1c) = below(4) ? uniform(-20, 100) : 0;	// how fast it grows
	*F(A + 0x2c) = uniform(0, 255);				// brightness
	*F(A + 0x30) = below(2) ? uniform(-10, 10) : 0;		// how fast it fades
	*F(A + 0x34) = *F(NOW) - uniform(0, 20);		// born
	*F(A + 0x38) = *F(NOW) + uniform(0, 20);		// dies
	*F(A + 0x3c) = below(3) ? uniform(-1, 1) : 0;		// gravity
	*U(A + 0x4c) = below(30), *U(A + 0x50) = below(30);	// frames per second and in all
	*U(A + 0x54) = below(30), *U(A + 0x58) = below(6);
	coords(A + 0x5c, 3, 4096);				// where
	for (g32 i = 0; i < 3; i++) F(A + 0x68)[i] = angle(), F(A + 0xf4)[i] = angle();
	for (g32 i = 0; i < 3; i++) F(A + 0xc4)[i] = uniform(0, 255);	// colour
	direction_or_zero(A + 0x74);				// spin
	if (below(8)) coords(A + 0x80, 3, 400);			// velocity
	*F(A + 0xf0) = uniform(1, 200), *F(A + 0x100) = uniform(0, 255);
	coords(A + 0x104, 3, 4096);
	ARGS(A, bits(*F(NOW)));
	floats(A + 8, 0x138 / 4);
	// what the trace says
	memset(G2H(TRACE), 0, 68);
	U(TRACE)[1] = !below(16);
	*F(TRACE + 0x10) = below(3) ? uniform(0, 1) : 1;
	coords(TRACE + 0x14, 3, 4096);
	if (below(2)) direction(TRACE + 0x20); else F(TRACE + 0x20)[2] = 1;
	U(TRACE)[12] = below(3);
}

// A random hull of up to MAX_CLIPNODES nodes, around the origin
static void hull(g32 h)
{
	int n = 1 + (int)below(MAX_CLIPNODES);
	U(h)[0] = CLIPNODES, U(h)[1] = PLANES, U(h)[2] = 0, U(h)[3] = (uint32_t)n;	// last: past the end, or a hull of one is empty
	for (int i = 0; i < n; i++) {
		plane(PLANES + 20 * (g32)i, WORLD / 4);
		*I(CLIPNODES + 8 * (g32)i) = i;
		for (int c = 0; c < 2; c++) {
			int child = 2 * i + 1 + c;
			H(CLIPNODES + 8 * (g32)i)[2 + c] = (int16_t)(child < n ? child : below(2) ? -1 : below(4) ? -2 : -3);
		}
	}
}
static void ends(void) { coords(A, 3, WORLD / 2); for (int i = 0; i < 3; i++) F(A)[3 + i] = F(A)[i] + coord_in(rnd() & 1 ? 8 : 400); }
static void t_PM_HullPointContents(void) { hull(HULL); ends(); ARGS(HULL, 0, A); }
static void t_PM_RecursiveHullCheck(void)
{
	hull(HULL), ends();
	memset(G2H(OUT), 0, 68);
	*F(OUT + 0x10) = 1;
	ARGS(HULL, 0, 0, bits(1), A, A + 12, OUT);
	ints(OUT, 4), floats(OUT + 16, 8), ints(OUT + 48, 5);
}
// Through all of it, as a puff calls it: walls, doors and rotating things
static void t_EV_PlayerTrace(void)
{
	static g32 slot;
	if (!slot) slot = sym(&hw, "_pmove");
	*U(slot) = PMOVE;
	memset(G2H(PMOVE), 0, 0x250 + 4 * 0xe0);
	*U(PMOVE + 0xbc) = 2;					// point hull
	uint32_t n = 1 + below(3);
	*U(PMOVE + 0x24c) = n;
	memset(G2H(MODEL), 0, 0x180);
	hull(HULL);
	for (g32 h = 0; h < 4; h++) memcpy(G2H(MODEL + 0xd0 + 0x28 * h), G2H(HULL), 16);
	for (g32 i = 0; i < n; i++) {
		g32 e = PMOVE + 0x250 + 0xe0 * i;
		if (i) coords(e + 0x24, 3, 200);
		*U(e + 0x30) = MODEL;
		*U(e + 0x60) = 4;				// SOLID_BSP
		if (i && below(2)) for (int k = 0; k < 3; k++) F(e + 0x54)[k] = angle();
	}
	ends();
	memset(G2H(OUT), 0, 68);
	ARGS(A, A + 12, below(2) ? 2 : 10, ~0u, OUT);
	ints(OUT, 4), floats(OUT + 16, 8), ints(OUT + 48, 5);
}

// ---- functions that only copy and compare: these must not differ at 64-bit either ----

// What a pointer in the library's __nl_symbol_ptr leads to, for globals without a name.
static g32 global(const struct image *img, uint32_t slot) { return *U(img->base + slot); }
static g32 code(const uint8_t *stub) { return IMPORTS + (g32)(stub - i_sin); }

// Floats, and integers, which look like denormals to a float load
static void anything(g32 a, int bytes)
{
	for (int i = 0; i < bytes / 4; i++) {
		uint32_t u = below(3) ? bits(coord()) : below(2) ? rnd() : below(4096);
		U(a)[i] = (u & 0x7f800000) == 0x7f800000 ? 0 : u;	// no NaN or infinity
	}
}
static void t_CL_AddStateToEntlist(void)
{
	anything(A, 0x154), anything(OUT, 0xe0);
	uint32_t n = below(512);
	g32 model = MODEL;
	memset(G2H(model), 0, 0x60);
	strcpy((char *)G2H(model), "models/player.mdl");
	*U(model + 0x44) = below(4), *U(model + 0x50) = rnd();
	U(A)[1] = below(64), *U(A + 0x28) = n;
	H(A + 0x3a)[0] = (int16_t)below(6);
	*U(g_cl + 0x1a34e0) = 32, *U(g_cl + 0x19ccac + 4 * n) = model;
	ARGS(OUT, A);
	ints(OUT, 0xe0 / 4);
}
static void t_CL_SetSolidPlayers(void)
{
	uint32_t frame = below(8), first = below(4);
	g32 players = sym(&hw, "_predicted_players");
	*F(global(&hw, 0x18664c) + 12) = 1;
	*U(global(&hw, 0x1862b8)) = PMOVE;
	*U(PMOVE + 0x24c) = first;
	*U(g_cl + 0x2ab28) = frame, *U(g_cl + 0x19bca8) = below(32);
	anything(players, 32 * 0x28);
	for (g32 i = 0; i < 32; i++) {
		*U(players + 0x28 * i + 0x04) = below(4) ? 2 : 0;	// solid
		*U(players + 0x28 * i + 0x08) = below(4);		// hull
		*U(players + 0x28 * i + 0x0c) = below(4) != 0;		// active
	}
	anything(g_cl + 0x2b10c + frame * 0x42b8 - 0x150, 32 * 0x154 + 4);
	anything(global(&hw, 0x1861e8), 48), anything(global(&hw, 0x1861e4), 48);
	memset(G2H(PMOVE + 0x250), 0, 36 * 0xe0);
	ARGS(below(4) ? below(32) : ~0u);
	ints(PMOVE + 0x24c, 1);
	for (g32 i = 0; i < 36; i += 1) if (nouts < 16 && i % 3 == 0) ints(PMOVE + 0x250 + 0xe0 * i, 3 * 0xe0 / 4);
}
static void t_CL_FindInterpolationUpdates(void)
{
	uint32_t newest = below(64);
	float now = uniform(1, 3600), t = now;
	*U(ENT + 0x404) = newest;
	for (uint32_t i = 0; i < 64; i++) {
		F(ENT + 0x408 + 0x1c * ((newest - i) & 63))[0] = below(40) ? t : 0;
		if (below(8)) t -= uniform(0, 0.05f);
	}
	float at = below(3) ? now - uniform(-0.05f, 1) : F(ENT + 0x408 + 0x1c * below(64))[0];
	memset(G2H(OUT), 0, 12);
	ARGS(ENT, bits(at), OUT, OUT + 4, OUT + 8);
	ints(OUT, 3);
}
static void t_CL_IsDevOverviewMode(void)
{
	float some[] = { 0, 1, 2, -0.0f };
	*F(sym(&hw, "_dev_overview") + 12) = some[below(4)];
	*F(global(&hw, 0x186204) + 12) = some[below(4)];
	*U(global(&hw, 0x186010) + 0x4384) = below(2);
}
static void t_hudGetClientTime(void) { *U(global(&hw, 0x186030) + 0xd8) = code(i_ret); }
static void t_HUD_ProcessPlayerState(void)
{
	anything(A, 0x154), anything(OUT, 0x154);
	uint32_t n = below(32);
	*U(A + 4) = n, *U(ENT) = below(2) ? n : below(32);
	*U(OUT + 4) = n;
	*U(global(&cl, 0xf4008) + 0xcc) = code(i_entity);
	H(global(&cl, 0xf41c4) + 0x74 * n + 0x2a)[0] = (int16_t)below(4);
	ARGS(OUT, A);
	ints(OUT, 0x154 / 4), ints(sym(&cl, "_iOnTrain") + 4 * n, 1);
	ints(global(&cl, 0xf419c), 1), ints(global(&cl, 0xf4014), 1), ints(global(&cl, 0xf4018), 1), ints(global(&cl, 0xf4238), 1);
}
static void t_PVSNode(void)
{
	world();
	*U(global(&hw, 0x1862dc)) = 5;
	for (g32 n = 0; n < NNODES; n++) *U(NODES + 0x40 * n + 4) = below(8) ? 5 : 4, *U(NODES + 0x40 * n) = 0;
	*U(NODES + 0x40 * NNODES + 4) = 5, *I(NODES + 0x40 * NNODES) = -1 - (int)below(3);
	for (int k = 0; k < 3; k++) F(A)[k] = coord_in(WORLD / 2), F(A)[3 + k] = F(A)[k] + uniform(0, 100);
	ARGS(NODES, A, A + 12);
}
static void t_studioapi_GetViewInfo(void)
{
	anything(g_r_origin, 12), anything(g_vup, 12), anything(g_vright, 12), anything(g_vpn, 12);
	ARGS(OUT, OUT + 12, OUT + 24, OUT + 36);
	ints(OUT, 12);
}

// ---- more of the studio renderer ----

static void t_ScreenTransform(void)
{
	matrix(global(&hw, 0x1874cc));
	F(global(&hw, 0x1874cc))[12] = coord(), F(global(&hw, 0x1874cc))[13] = coord(), F(global(&hw, 0x1874cc))[15] = coord();
	coords(A, 3, 4096);
	ARGS(A, OUT);
	floats(OUT, 2);
}
static void t_R_LightStrength(void)
{
	uint32_t bone = below(16), frame = 1 + below(1000), n = below(4);
	g32 age = sym(&hw, "_lightage"), pos = sym(&hw, "_lightbonepos");
	*U(global(&hw, 0x186434)) = frame;
	matrix(global(&hw, 0x186408) + 48 * bone);
	*U(age + 4 * bone) = below(4) ? 0 : frame;
	*U(sym(&hw, "_numlights")) = n;
	for (g32 i = 0; i < 3; i++) coords(LIGHTS + 0x28 * i, 3, 1024), *U(sym(&hw, "_locallight") + 4 * i) = LIGHTS + 0x28 * i;
	coords(pos + 36 * bone, 9, 100), coords(A, 3, 64);
	memset(G2H(OUT), 0, 64);
	ARGS(bone, A, OUT);
	floats(OUT, 12), floats(pos + 36 * bone, 9), ints(age + 4 * bone, 1);
}
static void t_R_LightLambert(void)
{
	g32 up = global(&hw, 0x186358), down = global(&hw, 0x1863c8);
	for (int i = 0; i < 1024; i++) I(up)[i] = i, I(down)[i] = i;
	uint32_t n = below(4);
	*U(sym(&hw, "_numlights")) = n;
	for (g32 i = 0; i < 3; i++) {
		coords(A + 16 * i, 3, 200), F(A + 16 * i)[3] = below(2) ? 0 : uniform(0, 1);
		F(sym(&hw, "_locallightR2"))[i] = uniform(10, 40000);
		for (int k = 0; k < 3; k++) I(sym(&hw, "_locallinearlight"))[3 * i + (g32)k] = (int)below(1024);
	}
	direction(A + 64);
	for (int k = 0; k < 3; k++) F(A + 80)[k] = uniform(0, 1);
	ARGS(A, A + 64, A + 80, OUT);
	floats(OUT, 3), floats(A, 12);
}
static void t_R_StudioChrome(void)
{
	uint32_t bone = below(16), frame = 1 + below(1000);
	g32 age = sym(&hw, "_chromeage"), up = sym(&hw, "_r_chromeup") + 12 * bone, right = sym(&hw, "_r_chromeright") + 12 * bone;
	*U(global(&hw, 0x186434)) = frame, *U(age + 4 * bone) = below(4) ? 0 : frame;
	matrix(global(&hw, 0x186408) + 48 * bone);
	for (int k = 0; k < 3; k++) F(global(&hw, 0x186408) + 48 * bone)[4 * k + 3] = coord_in(300);
	coords(sym(&hw, "_g_ChromeOrigin"), 3, 300);
	direction(g_vright), direction(up), direction(right), direction(A);
	ARGS(OUT, bone, A);
	ints(OUT, 2), floats(up, 3), floats(right, 3);
}
static void t_BuildGlowShellVerts(void)
{
	enum { VERTS = 12, BONES = 4, SUBMODEL = HDR + 0x200, BONE = HDR + 0x300, NORMALS = HDR + 0x400 };
	static g32 studio, submodel, normal, origin, freq;
	if (!studio) studio = sym(&hw, "_pstudiohdr"), submodel = sym(&hw, "_psubmodel"), normal = sym(&hw, "_g_NormalIndex"),
		origin = sym(&hw, "_g_ChromeOrigin"), freq = sym(&hw, "_r_glowshellfreq");
	entity();
	*U(ENT + 0x2fc) = below(256);				// renderamt
	*U(ENT + 0x300) = rnd();				// rendercolor
	*U(studio) = HDR, *U(submodel) = SUBMODEL;
	*U(HDR + 0x8c) = BONES, *U(SUBMODEL + 0x50) = VERTS, *U(SUBMODEL + 0x54) = BONE - HDR, *U(SUBMODEL + 0x64) = NORMALS - HDR;
	for (g32 i = 0; i < BONES; i++) matrix(global(&hw, 0x1861b0) + 48 * i);
	for (g32 i = 0; i < VERTS; i++) {
		*(uint8_t *)G2H(BONE + i) = (uint8_t)below(BONES);
		U(normal)[i] = below(VERTS);
		direction(NORMALS + 12 * i);
		coords(A + 0x800 + 12 * i, 3, 64);
	}
	F(freq)[3] = 2.2f;
	U(global(&hw, 0x1863d4))[5] = code(i_ret);		// Color4ub
	ARGS(A + 0x800, OUT);
	floats(OUT, 3 * VERTS), floats(origin, 3), ints(sym(&hw, "_chromeage"), BONES);
}
static void t_tri_GL_Color4ub(void)
{
	ARGS(below(256), below(256), below(256), below(256));
	for (uint32_t i = 0; i < 4; i++) floats(global(&hw, 0x1877dc + 4 * i), 1);
}

enum { SELF = A, INFO = ARENA + 0x9000, VTABLE = ARENA + 0xa000, SEQ = HDR + 0x400 };
static void renderer(void)	// CStudioModelRenderer with an entity, a model and a player
{
	entity();
	double now = *D(g_time);
	memset(G2H(SELF), 0, 0x1000);
	*U(SELF) = VTABLE;
	for (g32 i = 0; i < 64; i++) U(VTABLE)[i] = code(i_ret);
	double before = now - (below(8) ? uniform(0, 0.03f) : 0);
	memcpy(G2H(SELF + 4), &now, 8), memcpy(G2H(SELF + 12), &before, 8);
	*U(SELF + 0x14) = below(4) != 0, *U(SELF + 0x18) = below(2), *U(SELF + 0x1c) = 7;
	*U(SELF + 0x2c) = ENT, *U(SELF + 0x34) = INFO, *U(SELF + 0x40) = HDR;
	F(SELF + 0x3c)[0] = below(4) ? coord_in(20) : 0;	// m_flGaitMovement
	F(ENT + 0x30c)[0] = (float)now - uniform(-0.05f, 1);	// animtime
	F(ENT + 0xb10)[0] = F(ENT + 0x30c)[0] - (below(4) ? 0.1f : 0);
	F(ENT + 0x310)[0] = below(2) ? 1 : uniform(0, 2);	// framerate
	F(ENT + 0x2e0)[0] = uniform(0, 256);			// frame
	*U(ENT + 0x2dc) = below(120);				// sequence
	F(ENT + 0x11c)[0] = uniform(0, 1);
	anything(INFO, 0x200);
	*U(INFO + 0x178) = below(8) ? 6 : 7;
	for (int k = 0; k < 3; k++) F(INFO + 0x188)[k] = F(ENT + 0xb48)[k] + coord_in(4);
	if (!below(4)) F(INFO + 0x188)[0] = F(ENT + 0xb48)[0], F(INFO + 0x188)[1] = F(ENT + 0xb48)[1];
	F(INFO + 0x180)[0] = uniform(0, 60), F(INFO + 0x184)[0] = angle();
	*U(HDR + 0xa8) = SEQ - HDR;
	for (g32 i = 0; i < 4; i++) {				// mstudioseqdesc_t
		g32 q = SEQ + 0xb0 * i;
		memset(G2H(q), 0, 0xb0);
		F(q + 0x20)[0] = uniform(1, 60), *U(q + 0x24) = below(2), *U(q + 0x38) = 1 + below(60);
		F(q + 0x4c)[0] = below(2) ? uniform(1, 300) : 0;
	}
	*U(A + 0xf00 + 0xb8) = below(4);			// the player state's gaitsequence
	coords(A + 0xf00 + 0x70, 3, 300);
}
static void t_StudioCalcBoneAdj(void)
{
	renderer();
	uint32_t n = below(9);
	*U(HDR + 0x94) = n, *U(HDR + 0x98) = 0x800;
	for (g32 i = 0; i < n; i++) {
		static const uint32_t types[] = { 1, 2, 4, 8, 16, 32 };
		g32 c = HDR + 0x800 + 24 * i;
		*U(c + 4) = types[below(6)] | (below(2) ? 0x8000 : 0), *U(c + 0x14) = below(5);
		F(c)[2] = uniform(-180, 180), F(c)[3] = uniform(-180, 180);
	}
	U(OUT + 0x100)[0] = rnd(), U(OUT + 0x100)[1] = rnd(), U(OUT + 0x110)[0] = rnd(), U(OUT + 0x110)[1] = rnd();
	memset(G2H(OUT), 0, 32);
	ARGS(SELF, bits(uniform(0, 1)), OUT, OUT + 0x100, OUT + 0x110, below(256));
	floats(OUT, 8);
}
static void t_StudioEstimateInterpolant(void) { renderer(); ARGS(SELF); }
static void t_StudioEstimateFrame(void) { renderer(); ARGS(SELF, SEQ); }
static void t_StudioSetUpTransform(void)
{
	renderer();
	g32 self = ARENA + 0x50000, rotation = OUT, alias = OUT + 0x100, view = sym(&cl, "__ZZN20CStudioModelRenderer20StudioSetUpTransformEiE10viewmatrix");
	*U(sym(&cl, "_IEngineStudio") + 0xa0) = code(i_zero);	// IsHardware
	*U(ENT + 0x308) = below(2);
	for (int k = 0; k < 3; k++) F(ENT + 0x2cc)[k] = angle();
	*U(self + 0x2c) = ENT;
	F(self + 0x405c)[0] = uniform(100, 1000), F(self + 0x4060)[0] = uniform(100, 1000);
	direction(self + 0x4064), direction(self + 0x4070), direction(self + 0x407c), coords(self + 0x4088, 3, 4096);
	*U(self + 0x409c) = rotation, *U(self + 0x40a0) = alias;
	ARGS(self, below(2));
	floats(rotation, 12), floats(alias, 12), floats(view, 12);
}
static void gait(void)
{
	renderer();
	ARGS(SELF, A + 0xf00);
	floats(INFO + 0x180, 5), floats(SELF + 0x3c, 1), floats(ENT + 0xb58, 1), floats(ENT + 0xb2c, 1), floats(ENT + 0x11c, 1);
	ints(ENT + 0x31c, 1);
}

static void t_R_SetFrustum(void)
{
	static g32 width, height, fov, wide, planes;
	if (!width) width = sym(&hw, "_glwidth"), height = sym(&hw, "_glheight"), fov = sym(&hw, "_scr_fov_value"),
		wide = sym(&hw, "_gl_widescreen_yfov"), planes = sym(&hw, "_frustum");
	static const int sizes[][2] = { { 640, 480 }, { 1280, 1024 }, { 1728, 1117 }, { 1920, 1080 }, { 3456, 2234 } };
	uint32_t size = below(5);
	*I(width) = sizes[size][0], *I(height) = sizes[size][1];
	*F(fov) = below(2) ? 90 : uniform(1, 170);
	F(wide)[3] = (float)below(2);
	for (int i = 0; i < 3; i++) F(A)[i] = angle();
	float m[12];
	matrix(A);
	memcpy(m, G2H(A), sizeof m);
	for (int i = 0; i < 3; i++) F(g_vpn)[i] = m[4 * i], F(g_vright)[i] = m[4 * i + 1], F(g_vup)[i] = m[4 * i + 2];
	coords(g_r_origin, 3, 4096);
	args(0, NULL);
	for (g32 i = 0; i < 4; i++) floats(planes + 20 * i, 4), ints(planes + 20 * i + 16, 1);
}
static void t_GlowBlend(void)
{
	static g32 glow, always;
	if (!glow) glow = sym(&hw, "_r_entorigin"), always = sym(&hw, "_r_traceglow");
	t_EV_PlayerTrace();
	nouts = 0;
	memcpy(G2H(g_r_origin), G2H(A), 12), memcpy(G2H(glow), G2H(A + 12), 12);
	F(always)[3] = (float)below(2);
	*I(ENT + 0x304) = below(3) ? 3 : 14;			// kRenderFxNoDissipation
	*I(ENT + 0x2fc) = (int32_t)below(256);
	*F(ENT + 0x2f0) = 0;
	ARGS(ENT);
	floats(ENT + 0x2f0, 1), ints(PMOVE + 0xbc, 1);
}
static void t_NET_GetFrameData(void)
{
	static g32 cls, backup, mask, tall;
	if (!cls) cls = sym(&hw, "_cls"), backup = sym(&hw, "_CL_UPDATE_BACKUP"), mask = sym(&hw, "_CL_UPDATE_MASK"), tall = sym(&hw, "_scr_graphheight");
	*I(backup) = 64, *I(mask) = 63;
	*I(cls + 0x38) = 64 + (int32_t)below(100000);
	F(tall)[3] = (float)(32 + below(200));
	for (g32 i = 0; i < 64; i++) {
		g32 frame = g_cl + 0x42b8 * i;
		*D(frame + 0x2afa4) = below(8) ? (double)uniform(0, 4000) : below(2) ? -1 : -2;
		*D(frame + 0x2afac) = below(4) ? uniform(0, 0.4f) : uniform(0, 3);
		*I(frame + 0x2afb4) = !below(8), *I(frame + 0x2afb8) = !below(8);
		for (g32 k = 0; k < 10; k++) H(frame + 0x2f248)[k] = (int16_t)below(3000);
	}
	memset(G2H(OUT), 0, 0x8000);
	ARGS(OUT, OUT + 0x2000, OUT + 0x7000, OUT + 0x7004, OUT + 0x7008, OUT + 0x700c, OUT + 0x7010);
	ints(OUT, 2048), ints(OUT + 0x7000, 3), floats(OUT + 0x700c, 1), ints(OUT + 0x7010, 1);
}

static const struct test {
	const char *name;
	void (*setup)(void);
	int returns;
	struct image *img;
	int exact;		// not one bit may differ at 64-bit precision either
} tests[] = {
#define T(f, r) { "_" #f, t_##f, r, &hw, 0 }
	T(VectorMA, NOTHING), T(VectorScale, NOTHING), T(VectorNormalize, FLOAT), T(Length, FLOAT),
	T(SignbitsForPlane, INT), T(BoxOnPlaneSide, INT), T(AngleVectors, NOTHING), T(R_CullBox, INT),
	T(SurfaceAtPoint, INT),
	T(R_StudioSetupLighting, NOTHING), T(R_StudioEntityLight, NOTHING), T(R_StudioCheckBBox, INT),
	T(R_AddDynamicLights, NOTHING), T(R_TextureAnimation, INT), T(DT_SetTextureCoordinates, NOTHING),
	T(DrawGLSolidPoly, NOTHING), T(DrawGLPolyScroll, NOTHING), T(Intersect, NOTHING), T(SHClip, INT),
	T(R_DecalVertsClip, INT), T(R_MarkLights, NOTHING), T(R_RotateForEntity, NOTHING), T(R_GetSpriteAxes, NOTHING),
	T(R_SpriteColor, NOTHING), T(AddTEntity, NOTHING), T(R_DrawParticles, NOTHING), T(tri_GL_Brightness, NOTHING),
	{ "__Z19ScissorRect_TCoordsiiiiffffP6RECT_sP10TCoordRect", t_ScissorRect_TCoords, INT, &hw, 0 },
	{ "__ZN13EngineSurface13drawPrintCharEiiiiffff", t_drawPrintChar, NOTHING, &hw, 0 },
	{ "__ZN11cl_entity_sC2ERKS_", t_cl_entity, NOTHING, &cl, 0 },
	{ "__Z15QuaternionSlerpPfS_fS_", t_QuaternionSlerp, NOTHING, &cl, 0 },
	{ "__ZN20CStudioModelRenderer16StudioSlerpBonesEPA4_fPA3_fS1_S3_f", t_StudioSlerpBones, NOTHING, &cl, 0 },
	T(tri_GL_Color4f, NOTHING), T(PM_HullPointContents, INT), T(PM_RecursiveHullCheck, INT), T(EV_PlayerTrace, NOTHING),
	T(R_SetFrustum, NOTHING), T(GlowBlend, FLOAT), T(NET_GetFrameData, NOTHING),
	T(PVSNode, INT), T(ScreenTransform, INT), T(R_LightStrength, NOTHING), T(R_LightLambert, NOTHING), T(R_StudioChrome, NOTHING), T(BuildGlowShellVerts, NOTHING), T(tri_GL_Color4ub, NOTHING),
#define EXACTLY(f, r, img) { "_" #f, t_##f, r, img, 1 }
	EXACTLY(VectorCompare, INT, &hw), EXACTLY(CL_AddStateToEntlist, NOTHING, &hw), EXACTLY(CL_SetSolidPlayers, NOTHING, &hw),
	EXACTLY(CL_FindInterpolationUpdates, INT, &hw), EXACTLY(CL_IsDevOverviewMode, INT, &hw), EXACTLY(hudGetClientTime, FLOAT, &hw),
	EXACTLY(HUD_ProcessPlayerState, NOTHING, &cl), EXACTLY(studioapi_GetViewInfo, NOTHING, &hw),
#define STUDIO(name, t, r) { name, t, r, &cl, 0 }
	STUDIO("__ZN20CStudioModelRenderer17StudioCalcBoneAdjEfPfPKhS2_h", t_StudioCalcBoneAdj, NOTHING),
	STUDIO("__ZN20CStudioModelRenderer25StudioEstimateInterpolantEv", t_StudioEstimateInterpolant, FLOAT),
	STUDIO("__ZN20CStudioModelRenderer19StudioEstimateFrameEP16mstudioseqdesc_t", t_StudioEstimateFrame, FLOAT),
	STUDIO("__ZN20CStudioModelRenderer20StudioSetUpTransformEi", t_StudioSetUpTransform, NOTHING),
	STUDIO("__ZN24CGameStudioModelRenderer18StudioEstimateGaitEP14entity_state_s", gait, NOTHING),
	STUDIO("__ZN24CGameStudioModelRenderer17CalculateYawBlendEP14entity_state_s", gait, NOTHING),
	STUDIO("__ZN24CGameStudioModelRenderer17StudioProcessGaitEP14entity_state_s", gait, NOTHING),
#define P(name, t, r) { name, t, r, &pm, 0 }
	P("__Z11VectorScalePKffPf", t_VectorScale, NOTHING), P("__Z8VectorMAPKffS0_Pf", t_VectorMA, NOTHING),
	P("__Z15VectorNormalizePf", t_VectorNormalize, FLOAT), P("__Z12VectorAnglesPKfPf", t_VectorAngles, NOTHING),
	P("__ZN8CFrustum21NormalizeFrustumPlaneEPA4_fi", t_NormalizeFrustumPlane, NOTHING),
	P("__ZN8CFrustum16CalculateFrustumEv", t_CalculateFrustum, NOTHING),
	P("__ZN8CFrustum18PointInsideFrustumEfff", t_PointInside, INT), P("__ZN8CFrustum19SphereInsideFrustumEffff", t_VolumeInside, INT),
	P("__ZN8CFrustum18PlaneInsideFrustumEffff", t_VolumeInside, INT),
	P("__ZN19CCoreTriangleEffect15CheckVisibilityEv", t_puff, INT), P("__ZN19CCoreTriangleEffect4DrawEv", t_puff, NOTHING),
	P("__ZN19CCoreTriangleEffect7AnimateEf", t_puff, NOTHING), P("__ZN19CCoreTriangleEffect13AnimateAndDieEf", t_puff, NOTHING),
	P("__ZN19CCoreTriangleEffect6ExpandEf", t_puff, NOTHING), P("__ZN19CCoreTriangleEffect8ContractEf", t_puff, NOTHING),
	P("__ZN19CCoreTriangleEffect4FadeEf", t_puff, NOTHING), P("__ZN19CCoreTriangleEffect4SpinEf", t_puff, NOTHING),
	P("__ZN19CCoreTriangleEffect17CalculateVelocityEf", t_puff, NOTHING),
	P("__ZN19CCoreTriangleEffect14CheckCollisionEf", t_puff, NOTHING), P("__ZN19CCoreTriangleEffect5ThinkEf", t_puff, NOTHING),
};

// ---- OpenGL: every call is logged with its arguments ----

static void stub_gl(void)
{
	static const struct { const char *name; int args; } gl[] = {
		{ "Color4f", 4 }, { "Color3f", 3 }, { "Color3ubv", 0 }, { "Color4ub", 4 }, { "Begin", 1 }, { "End", 0 },
		{ "Enable", 1 }, { "Disable", 1 }, { "BlendFunc", 2 }, { "TexEnvf", 3 }, { "Vertex3f", 3 }, { "Vertex3fv", -3 },
		{ "TexCoord2f", 2 }, { "MTexCoord2fSGIS", 3 }, { "Translatef", 3 }, { "Rotatef", 4 }, { "BindTexture", 2 },
	};
	static const struct { uint32_t slot; int args; } triangles[] = {	// triangleapi_t
		{ 0x4, 1 }, { 0x8, 1 }, { 0xc, 0 }, { 0x10, 4 }, { 0x18, 2 }, { 0x1c, -3 }, { 0x28, 1 }, { 0x2c, 2 }, { 0x40, -3 }, { 0x44, -3 },
	};
	uint8_t *p = B(IMPORTS + 0x1000);
	size_t ngl = sizeof gl / sizeof gl[0];
	for (size_t i = 0; i < ngl + sizeof triangles / sizeof triangles[0]; i++) {
		int n, vector;
		if (i < ngl) {
			char name[64];
			snprintf(name, sizeof name, "_qgl%s", gl[i].name);
			*U(sym(&hw, name)) = (g32)(uintptr_t)p;
			n = gl[i].args, vector = n < 0 || !strcmp(gl[i].name, "Color3ubv");
		} else {
			*U(TRIANGLES + triangles[i - ngl].slot) = (g32)(uintptr_t)p;
			n = triangles[i - ngl].args, vector = n < 0;
		}
		if (!n && vector) n = -1;
#define BYTES(...) (uint8_t[]){ __VA_ARGS__ }, sizeof (uint8_t[]){ __VA_ARGS__ }
#define EMIT(...) (memcpy(p, BYTES(__VA_ARGS__)), p += sizeof (uint8_t[]){ __VA_ARGS__ })
		uint32_t pos = GL_LOG_POS, id = 0x7000 + (uint32_t)i;
		*p++ = 0xa1, memcpy(p, &pos, 4), p += 4;			// mov eax, [pos]
		EMIT(0xc7, 0x00), memcpy(p, &id, 4), p += 4;			// mov [eax], id
		if (vector) EMIT(0x8b, 0x54, 0x24, 0x04), n = -n;		// mov edx, [esp+4]
		for (int k = 0; k < n; k++) {
			if (vector) EMIT(0x8b, 0x4a, (uint8_t)(4 * k));		// mov ecx, [edx+4k]
			else EMIT(0x8b, 0x4c, 0x24, (uint8_t)(4 + 4 * k));	// mov ecx, [esp+4+4k]
			EMIT(0x89, 0x48, (uint8_t)(4 + 4 * k));			// mov [eax+4+4k], ecx
		}
		EMIT(0x83, 0x05), memcpy(p, &pos, 4), p += 4, *p++ = (uint8_t)(4 + 4 * n);	// add [pos], size
		EMIT(0x31, 0xc0, 0x31, 0xc9, 0x31, 0xd2, 0xc3);			// clear the scratch registers
	}
	*U(GL_LOG_POS) = GL_LOG + 16;

	g32 engfuncs = sym(&pm, "_gEngfuncs");		// what SetUp would copy
	*U(engfuncs + 0xd8) = IMPORTS + (g32)(i_time - i_sin);
	*U(engfuncs + 0xe4) = IMPORTS + (g32)(i_zero - i_sin);	// PM_PointContents
	*U(engfuncs + 0x60) = sym(&hw, "_AngleVectors");
	*U(engfuncs + 0x148) = TRIANGLES;
	*U(engfuncs + 0x150) = EVENTS;
	*U(TRIANGLES + 0x3c) = IMPORTS + (g32)(i_matrix - i_sin);
	*U(EVENTS + 0x24) = *U(EVENTS + 0x38) = IMPORTS + (g32)(i_zero - i_sin);
	*U(EVENTS + 0x3c) = IMPORTS + (g32)(i_trace - i_sin);
}

// ---- comparison ----

struct stats {
	uint64_t runs, runs_differ, values, floats_differ, ints, ints_differ, max_int;
	uint64_t returns_differ;	// st0, compared as a double and counted apart
	double abs, rel, return_rel;
};
static struct { uint32_t value; int type; } results[2][8192];
static double returned[2];

static unsigned one_run(const struct test *t, g32 fn, uint64_t seed, int side)
{
	rng = seed;
	nouts = 0;
	nargs = 0;
	*D(g_time) = uniform(1, 3600) + 1e-5 * below(1000);
	t->setup();
	*U(GL_LOG_POS) = GL_LOG + 16;
	double st0 = 0;
	uint64_t r = run(fn, nargs, arg, t->returns == FLOAT ? &st0 : NULL);
	unsigned n = 0;
#define PUT(v, t) do { assert(n < 8192); results[side][n].value = (v); results[side][n++].type = (t); } while (0)
	if (t->returns == INT) PUT((uint32_t)r, INT);
	returned[side] = st0;		// the caller goes on computing with it, so not as a float
	for (unsigned o = 0; o < nouts; o++)
		for (int i = 0; i < outs[o].count; i++) PUT(U(outs[o].at)[i], outs[o].type);
	for (g32 a = GL_LOG + 16; a < *U(GL_LOG_POS); a += 4) {
		uint32_t v = *U(a), e = v >> 23 & 0xff;
		// ids, enums and packed colours are not plausible as floats
		PUT(v, !v || (e >= 64 && e < 160) ? FLOAT : INT);
	}
	return n;
}

static struct stats compare(const struct test *t, g32 original, g32 copy, uint64_t n, uint16_t cw)
{
	struct stats s = { 0 };
	set_control_word(cw);
	double residue;		// of (1 + 2^-60) - 1: proves that the precision applies to the guest
	uint16_t seen = (uint16_t)run(IMPORTS + (g32)(i_probe - i_sin), 0, NULL, &residue);
	assert(seen == cw && residue == (cw == 0x37f ? 0x1p-60 : 0));
	one_run(t, original, 1, 0);		// settle state such as the bound texture
	for (uint64_t i = 0; i < n; i++) {
		uint64_t seed = (i + 1) * 0x9e3779b97f4a7c15u;
		unsigned a = one_run(t, original, seed, 0), b = one_run(t, copy, seed, 1);
		int differ = a != b;
		if (a != b) s.ints_differ++, a = a < b ? a : b;		// a GL call more or less
		for (unsigned k = 0; k < a; k++) {
			uint32_t x = results[0][k].value, y = results[1][k].value;
			int is_float = results[0][k].type == FLOAT;
			if (is_float) s.values++;
			else s.ints++;
			if (x == y) continue;
			if (!differ && getenv("VERBOSE")) fprintf(stderr, "%s %#x input %llu value %u: %#x %#x (%g %g)\n", t->name + 1, cw, i, k, x, y, *(float *)&x, *(float *)&y);
			differ = 1;
			if (is_float) {
				float fx, fy;
				memcpy(&fx, &x, 4), memcpy(&fy, &y, 4);
				double d = fabs((double)fx - fy), m = fmax(fabs(fx), fabs(fy));
				s.floats_differ++;
				s.abs = fmax(s.abs, d);
				if (m > 0) s.rel = fmax(s.rel, d / m);
			} else {
				uint64_t d = (uint64_t)llabs((long long)(int32_t)x - (int32_t)y);
				s.ints_differ++;
				if (d > s.max_int) s.max_int = d;
			}
		}
		if (returned[0] != returned[1]) {
			s.returns_differ++;
			s.return_rel = fmax(s.return_rel, fabs(returned[0] - returned[1]) / fabs(returned[0]));
			if (cw == 0x27f) differ = 1;
		}
		s.runs++;
		s.runs_differ += (uint64_t)differ;
	}
	return s;
}

// Nanoseconds for one call, on a fixed input, including the call into the guest.
static double cost(const struct test *t, g32 fn)
{
	double best = 1e9;
	for (int i = 0; i < 200; i++) {
		rng = (uint64_t)(i % 20 + 1) * 0x9e3779b97f4a7c15u;
		nouts = 0;
		t->setup();
		*U(GL_LOG_POS) = GL_LOG + 16;
		uint64_t start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
		double st0;
		run(fn, nargs, arg, &st0);
		double ns = (double)(clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - start);
		if (i % 20 == 3 && ns < best) best = ns;
	}
	return best;
}

static const char *label(const char *name)	// shortens the mangled ones
{
	static const struct { const char *part, *shown; } known[] = {
		{ "ScissorRect", "ScissorRect_TCoords" }, { "drawPrintChar", "drawPrintChar" }, { "cl_entity", "cl_entity_s (copy)" },
		{ "StudioSlerpBones", "StudioSlerpBones" }, { "QuaternionSlerp", "QuaternionSlerp" },
	};
	for (size_t i = 0; i < sizeof known / sizeof known[0]; i++)
		if (strstr(name, known[i].part)) return known[i].shown;
	if (strncmp(name, "__Z", 3)) return name + 1;
	static char part[8][32];		// the function's own name: the last <length><name> before E, or the only one
	static int turn;
	char *out = part[turn++ % 8];
	const char *p = name + 3 + (name[3] == 'N');
	for (int skip = name[3] == 'N';; skip = 0) {
		char *end;
		long n = strtol(p, &end, 10);
		if (!skip || !*end) return snprintf(out, 32, "%.*s%s", (int)n, end, strstr(name, "Renderer") ? "" : " (smoke)"), out;
		p = end + n;
	}
}

int main(int argc, char **argv)
{
	if (argc < 2) return fprintf(stderr, "usage: %s <Half-Life folder> [inputs] [part/parts]\n", argv[0]), 2;
	uint64_t inputs = argc > 2 ? strtoull(argv[2], NULL, 0) : 100000;
	unsigned part = 1, parts = 1;
	if (argc > 3 && (sscanf(argv[3], "%u/%u", &part, &parts) != 2 || !part || part > parts)) return 2;
	setvbuf(stdout, NULL, _IOLBF, 0);
	start_guest();
	memcpy(G2H(IMPORTS), i_sin, (size_t)(i_end - i_sin));
	*U(IMPORTS + 0x8000) = 0x1234abcd;
	load(&hw, argv[1], "hw.dylib");
	load(&cl, argv[1], "cstrike/cl_dlls/client.dylib");
	load(&pm, argv[1], "valve/cl_dlls/particleman.dylib");
	patch_goldsrc_x87_engine.apply(&hw);
	patch_goldsrc_x87_cs16.apply(&hw);
	patch_goldsrc_x87_client.apply(&cl);
	patch_goldsrc_x87_particles.apply(&pm);

	stub_gl();
	g_cl = sym(&hw, "_cl"), g_time = g_cl + 0x2af94;
	g_currententity = sym(&hw, "_currententity");
	g_vpn = sym(&hw, "_vpn"), g_vright = sym(&hw, "_vright"), g_vup = sym(&hw, "_vup"), g_r_origin = sym(&hw, "_r_origin");
	*U(sym(&hw, "_g_engdstAddrs") + 0x60) = IMPORTS + (g32)(i_ret - i_sin);

	int failed = 0;
	printf("%-28s %8s | %-31s | %-29s | %-21s | %s\n", "", "53-bit", "64-bit: floats", "integers, results, GL calls", "inputs with", "ns per call");
	printf("%-28s %8s | %9s %10s %10s | %9s %9s %9s | %9s %11s | %s\n", "function", "differ", "differ", "max abs", "max rel",
	       "compared", "differ", "max", "a change", "of", "x87 -> SSE2");
	for (unsigned i = part - 1; i < sizeof tests / sizeof tests[0]; i += parts) {
		const struct test *t = &tests[i];
		g32 fn = sym(t->img, t->name), copy = 0;
		for (unsigned k = 0; k < ncopies; k++) if (copies[k].fn == fn) copy = copies[k].entry;
		if (!copy) { printf("%-28s NOT TRANSLATED\n", label(t->name)); failed = 1; continue; }
		if (getenv("VERBOSE")) fprintf(stderr, "%s\n", t->name);
		struct stats strict = compare(t, fn, copy, inputs / 10, 0x27f), s = compare(t, fn, copy, inputs, 0x37f);
		double x87 = cost(t, fn), sse = cost(t, copy);
		failed |= strict.runs_differ != 0;
		if (t->exact && (s.runs_differ || s.returns_differ)) printf("%-28s must be exact, and is not\n", ""), failed = 1;
		printf("%-28s %8llu | %8.4f%% %10.3g %10.3g | %9llu %9llu %9llu | %9llu %11llu | %.0f -> %.0f\n", label(t->name), strict.runs_differ,
		       s.values ? 100.0 * (double)s.floats_differ / (double)s.values : 0, s.abs, s.rel, s.ints, s.ints_differ, s.max_int,
		       s.runs_differ, s.runs, x87, sse);
		if (s.returns_differ) printf("%-28s          | result in st0 differs in %llu, by at most %.3g of its value\n", "", s.returns_differ, s.return_rel);
	}
	// Now put the hooks in for real, and call through them.
	unsigned hooks = 0;
	for (unsigned k = 0; k < ncopies; k++) hooks += copies[k].hooked && x87sse_install(copies[k].fn, copies[k].entry);
	for (unsigned i = part - 1; i < sizeof tests / sizeof tests[0]; i += parts)
		for (unsigned k = 0; k < ncopies; k++)
			if (copies[k].hooked && copies[k].fn == sym(tests[i].img, tests[i].name)
			    && compare(&tests[i], copies[k].fn, copies[k].entry, 1000, 0x37f).runs_differ)
				printf("%s: the hook does not lead to the copy\n", tests[i].name + 1), failed = 1;
	printf("%u hooks installed\n", hooks);
	puts(failed ? "FAILED" : "Every copy is bit-equal to x87 at 53-bit precision.");
	return failed;
}
