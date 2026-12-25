// Every copy the patches make of the game's x87 code, against the original.
//
//   mac32-test-x87-any <Half-Life folder> [--seconds n] [--only a,b] [--at-once n] [-v]
//
// The other tests know what their functions mean. This one knows nothing: it runs
// one function at a time on made-up memory and compares all that comes out of it.
// - Everything the function calls is replaced by a note of the call with its
//   arguments, which returns made-up values: the callees have their own turn.
// - Memory is filled by address. A word that turns out to be used as a pointer, or
//   as an index, is learned from the fault and made one from then on.
// - The original decides what counts: input it crashes on, or does not finish, is
//   thrown away. Breakpoints tell which of its x87 instructions were reached.
// Copies with one wrong arithmetic instruction, up to 60 or so for a function, run
// along to show that the comparison notices.
//
// The copies in goldsrc_x87.c compute in double, so they run at 53-bit precision
// here, where they must give the same bits. Those in goldsrc_x87_exact.c must do so
// at 64 bits, which the game runs at.
#include <architecture/i386/table.h>
#include <assert.h>
#include <i386/user_ldt.h>
#include <mach-o/loader.h>
#include <mach-o/nlist.h>
#include <math.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#undef N_ABS
#include "../src/x87sse.c"
#undef B
#undef N_ABS
#define N_ABS 0x2

// Is name in the comma-separated list (with or without its leading underscore)?
static int listed(const char *list, const char *name)
{
	size_t n = strlen(name);
	for (const char *p = list; p && *p; p = strchr(p, ','), p = p ? p + 1 : NULL) {
		size_t len = strcspn(p, ",");
		if ((len == n && !strncmp(p, name, n)) || (len == n - 1 && !strncmp(p, name + 1, len))) return 1;
	}
	return 0;
}

// the lists, under names of their own
#define function sse_function
#define engine sse_engine
#define client sse_client
#define particles sse_particles
#define translate sse_translate
#define apply_engine sse_apply_engine
#define apply_client sse_apply_client
#include "../patches/goldsrc_x87.c"
#undef function
#undef engine
#undef client
#undef particles
#undef translate
#undef apply_engine
#undef apply_client
#undef apply
#define function exact_function
#define engine exact_engine
#define client exact_client
#define server exact_server
#define translate exact_translate
#define target exact_target
#include "../patches/goldsrc_x87_exact.c"
#undef function
#undef engine
#undef client
#undef server
#undef translate
#undef target

enum {
	TRAMPOLINE = 0x50000000, STACK = 0x51000000, STACK_SIZE = 0x9000, STACK_FILLED = 0x4000,
	CODE = 0x52000000, CODE_SIZE = 0x4000000,
	ARENA = 0x42000000, OBJECT = 0x20000, OBJECTS = 8, ARENA_SIZE = OBJECT * (OBJECTS + 4),
	// ^ what pointers lead to: pages appear when touched. The address is about 32 as a
	// float, and nothing wild as the upper half of a double
	IMPORTS = 0x58000000, TRAP = IMPORTS, NOTHING = IMPORTS + 0x9000, ITSELF = IMPORTS + 0x9800,
	ENTER = IMPORTS + 0x100, REGISTERS = IMPORTS + 0x200, STUBS = IMPORTS + 0x1000,
	HW = 0x60000000, CLIENT = 0x70000000, PARTICLES = 0x74000000, SERVER = 0x78000000, HL_CLIENT = 0x7c000000,
	ARGS = 16,
};
#define U(a) ((uint32_t *)G2H(a))
#define B(a) ((uint8_t *)G2H(a))

// ---- running guest code ----

extern const uint8_t t_start[], t_end[], t_call32[], t_hostcall32[], t_dispatch[], t_cs32[], t_tsd_off[];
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

g32 hfn_stub(struct hfn *h) { (void)h; return 0; }

static void map(g32 a, uint32_t size, int prot)
{
	void *p = mmap(G2H(a), size, prot, MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0);
	assert(p == G2H(a));
}

// ---- the game libraries ----

struct part { g32 at, end; int data; uint8_t *known; };	// data: 1 starts with something in it, 2 starts empty
struct image { g32 base; const char *path; uint8_t *file; size_t length; const struct nlist *syms; uint32_t nsyms; const char *names; uint32_t text; struct part part[64]; int nparts; };
static struct image images[] = {
	{ .base = HW, .path = "hw.dylib" }, { .base = CLIENT, .path = "cstrike/cl_dlls/client.dylib" },
	{ .base = PARTICLES, .path = "valve/cl_dlls/particleman.dylib" }, { .base = SERVER, .path = "cstrike/dlls/cs.dylib" },
	{ .base = HL_CLIENT, .path = "valve/cl_dlls/client.dylib" },
};

const uint8_t *macho_file_bytes(struct image *img, size_t *length) { *length = img->length; return img->file; }

g32 macho_local_sym(struct image *img, const char *name)
{
	for (uint32_t i = 0; i < img->nsyms; i++) {
		const struct nlist *s = &img->syms[i];
		if (!(s->n_type & N_STAB) && (s->n_type & N_TYPE) == N_SECT && !strcmp(img->names + s->n_un.n_strx, name))
			return img->base + (g32)s->n_value;
	}
	return 0;
}

static void note_section(struct image *img, const struct section *x)
{
	if (strcmp(x->segname, SEG_DATA) || !x->size) return;
	uint32_t type = x->flags & SECTION_TYPE;
	int data = !strncmp(x->sectname, "__data", 16) ? 1 : type == S_ZEROFILL ? 2 : 0;
	assert(img->nparts < 64);
	img->part[img->nparts++] = (struct part){ img->base + x->addr, img->base + x->addr + x->size, type == S_NON_LAZY_SYMBOL_POINTERS ? -1 : data, data == 2 ? calloc(x->size / 4 + 1, 1) : NULL };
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

static void load_library(struct image *img, const char *folder, const char *name)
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
			map(img->base + seg[nseg]->vmaddr, (seg[nseg]->vmsize + 4095) & ~4095u, PROT_READ | PROT_WRITE | PROT_EXEC);
			memcpy(G2H(img->base + seg[nseg]->vmaddr), img->file + seg[nseg]->fileoff, seg[nseg]->filesize);
			if (!strcmp(seg[nseg]->segname, SEG_TEXT)) img->text = seg[nseg]->vmsize;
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
			note_section(img, x);
			uint32_t type = x->flags & SECTION_TYPE, size = type == S_SYMBOL_STUBS ? x->reserved2 : 4;
			if (type != S_SYMBOL_STUBS && type != S_NON_LAZY_SYMBOL_POINTERS) continue;
			for (uint32_t i = 0; i < x->size / size; i++) {
				uint32_t sym = indirect[x->reserved1 + i];
				if (sym & (INDIRECT_SYMBOL_LOCAL | INDIRECT_SYMBOL_ABS)) continue;
				if ((img->syms[sym].n_type & N_TYPE) != N_UNDF) continue;
				g32 at = img->base + x->addr + i * size, to = type == S_SYMBOL_STUBS ? TRAP : NOTHING;
				if (type == S_SYMBOL_STUBS) *B(at) = 0xe9, *U(at + 1) = to - at - 5;
				else *U(at) = to;
			}
		}
	}
}


// ---- made-up input ----

static uint32_t mix(uint32_t a, uint32_t b)
{
	uint64_t x = (((uint64_t)a << 32) | b) * 0x9e3779b97f4a7c15ull;
	x = (x ^ x >> 32) * 0xd6e8feb86659fd93ull;
	return (uint32_t)(x >> 32);
}

// Words may be read as doubles. Those have to stay well inside their range, which the
// copies in double keep to and x87 does not.
enum { ANY, POINTER, INDEX, HOT = 4 };	// what is known of a word. HOT: a branch that only ever went one way depends on it
struct words { g32 at; uint32_t n; uint32_t *now; uint8_t *known; int own, loose; };	// n words to fill
static struct words words[8192];
static int nwords;
static uint8_t arena_known[ARENA_SIZE / 4], arg_known[ARGS + 3], result_known[4096];
// An input that got somewhere new is worth changing a little: every seed after the first
// decides over one word in eight.
enum { SEEDS = 16 };
struct input { uint32_t epoch, n, seed[SEEDS]; };
static struct input input;
static uint32_t seed, epoch;
static uint32_t dictionary[256];
static int ndictionary;

static float some_float(uint32_t h)
{
	uint32_t r = mix(h, 1);
	float u = (float)(r * 0x1p-32);
	switch (h % 16) {
	case 0: return 0;
	case 1: return 1;
	case 2: return -1;
	case 3: case 4: return u;
	case 5: case 6: return u * 2 - 1;
	case 7: case 8: return u * 360 - 180;
	case 9: return (float)(int)(u * 256);
	case 10: return u * 0.02f;
	case 11: return floorf((u - 0.5f) * 65536) / 8;
	case 12: return u * 1e5f;
	default: return (u - 0.5f) * 8192;
	}
}

// The same address holds the same kind of thing throughout an epoch, mostly.
static uint32_t some_word(uint32_t at, uint8_t known)
{
	uint32_t from = seed;
	uint32_t rarely = known & HOT ? 1 : 7;
	for (uint32_t i = input.n; i-- > 1;) if (!(mix(input.seed[i], ~at) & rarely)) { from = input.seed[i]; break; }
	uint32_t h = mix(from, at), kind = mix(epoch, at) % 100;
	if (!(h >> 28) || known & HOT) kind = mix(h, 2) % 100;
	if ((known & 3) == POINTER) kind = mix(h, 4) % (known & HOT ? 6 : 24) ? 99 : 0;
	if ((known & 3) == INDEX) kind = 10;
	h = mix(h, 3);
	if (kind < 8) return 0;
	if (kind < 24) return h % 9;
	if (kind < 28) return h & 0x10000 ? 1u << h % 32 : 1u << h % 30 | 1u << (h >> 8) % 29;
	if (kind < 32) return 0x20202020 | (h & 0x1f5f5f5f);			// text
	if (kind < 40 && ndictionary) return dictionary[h % (uint32_t)ndictionary];
	if (kind < 75) { union { float f; uint32_t u; } v = { some_float(h) }; return v.u; }
	// always the same object; every other epoch a later one, so that lists come to an end
	uint32_t own = (at - ARENA) / OBJECT, object = mix(epoch, at) % OBJECTS;
	if (epoch % 2 && at - ARENA < ARENA_SIZE && own <= OBJECTS) object = own < OBJECTS ? own + object % (OBJECTS - own) : object % 2 ? object : (uint32_t)-1;
	return object == (uint32_t)-1 ? 0 : ARENA + OBJECT + object * OBJECT;
}

// ---- one run ----

struct note { uint32_t what, words[ARGS + 3 * ARGS]; uint64_t blank; };	// blank: words the original never wrote
enum { NOTES = 400 };
static struct note notes[2][NOTES];
static uint8_t gives[NOTES];		// struct call's ret: 1 a float, 2 never returns
static uint8_t gives_struct[NOTES];	// where it is told to, and takes that argument away
static uint32_t nnotes[2];
static uint32_t given[NOTES];		// what the calls returned, and for whom
static uint32_t given_to[NOTES];
static uint32_t junk;			// what is left on the stack where nobody wrote
static int side;			// 0: the original runs, 1: the copy
static volatile int running, ticks;
static int patience;
static sigjmp_buf out;
enum end { ENDED = 1, CRASHED, ENDLESS, GONE, TOO_MANY };	// GONE: called what never returns
static struct tr *code;			// the function, decoded
static g32 fn;
static uint32_t fn_size;
static unsigned nargs;			// words of arguments worth comparing
static uint8_t stack_mask[STACK_FILLED];	// where the original keeps 80-bit values, as offsets below the frame
static g32 entry_sp;
static uint32_t *stack_before;
static g32 targets[MAXCALLS];
static int ntargets;
static uint8_t head[MAXCALLS][8];

enum { FRAME_WORDS = STACK_FILLED / 4 };
static int stacked(g32 a) { return a >= entry_sp - STACK_FILLED && a < entry_sp + 4 * ARGS; }
static int comparable(g32 a) { return a >= entry_sp || !stack_mask[entry_sp - 1 - a]; }

static volatile int leaving;
static void leave(enum end why) { running = 0, leaving = 1; siglongjmp(out, why); }

static void note_word(struct note *note, unsigned i, g32 a)
{
	if (!stacked(a) || !comparable(a)) return;
	if (!side && a < entry_sp && *U(a) == stack_before[(a - (entry_sp - STACK_FILLED)) / 4]) note->blank |= 1ull << i;
	if (!(note->blank >> i & 1)) note->words[i] = *U(a);
}

static void on_call(uint32_t what, uint32_t *args, struct hres *r)
{
	uint32_t n = nnotes[side];
	if (n == NOTES) leave(TOO_MANY);
	struct note *note = &notes[side][n];
	memset(note, 0, sizeof *note);
	note->what = what;
	if (!side) {
		uint32_t o = args[-1] - fn;
		int ret = 0;
		gives_struct[n] = !memcmp(G2H(args[-1]), (uint8_t[]){ 0x83, 0xec, 0x04 }, 3);
		for (int i = 0; i < code->ncalls; i++) if (code->calls[i].at + code->in[code->calls[i].at].len == o) ret = code->calls[i].ret;
		gives[n] = (uint8_t)ret;
	}
	if (side) note->blank = notes[0][n].blank;
	for (unsigned i = 0; i < nargs; i++) {
		note_word(note, i, H2G(&args[i]));
		uint32_t v = note->words[i];
		if (!stacked(v) || v & 3) continue;
		for (unsigned k = 0; k < 3; k++) note_word(note, ARGS + 3 * i + k, v + 4 * k);
	}
	nnotes[side]++;
	if (gives[n] == 2) leave(GONE);
	// what it leaves behind where it was pointed to
	uint32_t h = mix(seed, 0x1000 + n);
	for (unsigned i = 0; i < nargs && i < 6; i++) {
		uint32_t v = note->words[i], count = mix(epoch, what + i) % 8;
		if (count > 3 || !stacked(v) || v & 3 || v > entry_sp - 16) continue;
		for (unsigned k = 0; k < count; k++) *U(v + 4 * k) = some_word(mix(what, 16 * i + k) & 0xffff, ANY);
	}
	if (gives_struct[n] && stacked(note->words[0]) && note->words[0] < entry_sp - 80) {
		static const uint8_t sizes[] = { 17, 4, 12, 17 };
		r->flags = F_POP4;
		for (unsigned k = 0; k < sizes[mix(epoch, what) % 4]; k++) *U(note->words[0] + 4 * k) = some_word(mix(what, k) & 0xffff, ANY);
	}
	uint32_t slot = mix(what, 7) % 4096;
	if (!side) given_to[n] = slot, given[n] = some_word(0x20000 + 4 * slot, result_known[slot]);
	r->rax = given[n];
	r->rax |= (uint64_t)h << 32;
	if (gives[n] == 1) r->st0 = (double)some_float(mix(h, 5)), r->flags |= F_ST0;
	// nothing survives a call in these
	__asm__ volatile("pcmpeqd %%xmm0, %%xmm0; movdqa %%xmm0, %%xmm1; movdqa %%xmm0, %%xmm2; movdqa %%xmm0, %%xmm3\n"
	                 "movdqa %%xmm0, %%xmm4; movdqa %%xmm0, %%xmm5; movdqa %%xmm0, %%xmm6; movdqa %%xmm0, %%xmm7"
	                 : : : "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "xmm6", "xmm7");
}

// Off the guest's stack, where this would leave traces.
static uint8_t own_stack[0x10000] __attribute__((aligned(16)));
void dispatch(uint32_t idx, uint32_t *args, struct hres *r);
__asm__(".text\n_dispatch: push %rbx; mov %rsp, %rbx; lea _own_stack_end(%rip), %rsp; mov (%rsp), %rsp\n"
        "	call _dispatched; mov %rbx, %rsp; pop %rbx; ret\n");
uint8_t *own_stack_end = own_stack + sizeof own_stack;
void dispatched(uint32_t idx, uint32_t *args, struct hres *r);
void dispatched(uint32_t idx, uint32_t *args, struct hres *r)
{
	// a real function would have used the stack below here too (but the way back is just below)
	for (uint32_t *p = args - 0x80; p < args - 0x20; p++) if (H2G(p) > entry_sp - STACK_FILLED) *p = mix(junk, H2G(p));
	on_call(idx < MAXCALLS ? targets[idx] : *U(REGISTERS + 16), args, r);
}

// ---- pages of the libraries that the function writes ----

struct page { g32 at; int loose; uint8_t clean[4096], before[4096], after[4096]; };
static struct page *pages;
static int npages;
enum { PAGES = 2048 };

static struct page *page(g32 a)
{
	a &= ~4095u;
	for (int i = 0; i < npages; i++) if (pages[i].at == a) return &pages[i];
	return NULL;
}

static int add_page(g32 a)
{
	a &= ~4095u;
	if (npages == PAGES || mprotect(G2H(a), 4096, PROT_READ | PROT_WRITE)) return 0;
	struct page *p = &pages[npages++];
	p->at = a, p->loose = 0;
	memcpy(p->clean, G2H(a), 4096);
	memcpy(p->before, p->clean, 4096);
	memcpy(p->after, p->clean, 4096);
	return 1;
}

static const struct part *part_of(g32 a)
{
	static const struct part all = { ARENA, ARENA + ARENA_SIZE, 2, arena_known };
	if (a - ARENA < ARENA_SIZE) return &all;
	for (size_t i = 0; i < sizeof images / sizeof *images; i++)
		for (int k = 0; k < images[i].nparts; k++)
			if (a >= images[i].part[k].at && a < images[i].part[k].end) return &images[i].part[k];
	return NULL;
}

static void add_words(g32 at, uint32_t n, uint8_t *known);

static uint32_t peek(g32 a)
{
	if (page(a)) return *U(a);
	mprotect(G2H(a & ~4095u), 4096, PROT_READ);
	uint32_t v = *U(a);
	mprotect(G2H(a & ~4095u), 4096, PROT_NONE);
	return v;
}

// The first use of a page: whatever starts out empty gets something in it.
static int touch(g32 a)
{
	a &= ~4095u;
	if (side || npages >= PAGES - 1 || nwords > 8000 || !add_page(a)) return 0;
	pages[npages - 1].loose = 1;
	for (g32 at = a; at < a + 4096;) {
		const struct part *in = part_of(at);
		if (!in || in->data != 2) { at += 4; continue; }
		g32 end = in->end < a + 4096 ? in->end & ~3u : a + 4096, from = (at + 3) & ~3u;
		if (end <= from) { at += 4; continue; }
		add_words(from, (end - from) / 4, in->known + (from - in->at) / 4);
		struct words *w = &words[nwords - 1];
		w->loose = 1;
		for (uint32_t k = 0; k < w->n; k++) w->now[k] = some_word(from + 4 * k, w->known[k]);
		memcpy(G2H(from), w->now, 4 * w->n);
		at = end;
	}
	memcpy(pages[npages - 1].before, G2H(a), 4096);
	return 1;
}

// Too many would make every run slow.
static void forget_touched(void)
{
	int touched = 0, n = 0;
	for (int i = 0; i < npages; i++) touched += pages[i].loose;
	if (touched < 60) return;
	for (int i = 0; i < npages; i++) {
		if (pages[i].loose) {
			memcpy(G2H(pages[i].at), pages[i].clean, 4096);
			assert(!mprotect(G2H(pages[i].at), 4096, PROT_NONE));
		}
		else if (n++ != i) pages[n - 1] = pages[i];
	}
	npages = n, n = 0;
	for (int i = 0; i < nwords; i++) {
		if (words[i].loose) free(words[i].now);
		else words[n++] = words[i];
	}
	nwords = n;
}

// ---- faults ----

static int progress;			// a block ran for the first time
static uint8_t *covered, *trap;		// per byte of the function: this block has run; a breakpoint is there
static int learned;

static void learn(uint32_t v, uint8_t what)
{
	uint8_t *found[5];
	int n = 0;
	if (v < 0x100 && what == POINTER) return;
	for (int i = 0; i < nwords; i++)
		for (uint32_t k = 0; k < words[i].n; k++)
			if (words[i].now[k] == v) { if (n == 5) return; found[n++] = &words[i].known[k]; }
	for (uint32_t k = 0; !side && k < nnotes[0]; k++) if (given[k] == v) { if (n == 5) return; found[n++] = &result_known[given_to[k]]; }
	for (int i = 0; i < n; i++) if ((*found[i] & 3) != what) *found[i] = (*found[i] & HOT) | what, learned = 1;
}

static uint32_t disp_of(const struct insn *in, const uint8_t *p, int *base, int *index);
static uint32_t reg_of(const _STRUCT_X86_THREAD_STATE64 *s, int r)
{
	const uint64_t v[] = { s->__rax, s->__rcx, s->__rdx, s->__rbx, s->__rsp, s->__rbp, s->__rsi, s->__rdi };
	return (uint32_t)v[r];
}

// At a branch that only went one way so far: which words did it look at?
static uint8_t *look;
static void make_hot(uint32_t a)
{
	for (int i = 0; i < nwords; i++) {
		g32 at = i == 0 ? entry_sp : words[i].at;
		if (a - at < 4 * words[i].n) words[i].known[(a - at) / 4] |= HOT;
		if (a + 4 - at < 4 * words[i].n) words[i].known[(a + 4 - at) / 4] |= HOT;	// it may be a double
	}
}

static void find_reason(const _STRUCT_X86_THREAD_STATE64 *s, uint32_t o)
{
	for (int seen = 0; o-- && seen < 30;) {
		const struct insn *in = &code->in[o];
		if (!in->reached) continue;
		seen++;
		if (in->kind == K_JMP || in->kind == K_RET) return;
		if (in->kind == K_CALL || in->kind == K_ICALL) {
			if (nnotes[0]) result_known[given_to[nnotes[0] - 1]] |= HOT;
			continue;
		}
		int base, index;
		uint32_t d = disp_of(in, code->code + o, &base, &index);
		if (base == -2) continue;
		// (scale 1 will do)
		make_hot(d + (base >= 0 ? reg_of(s, base) : 0) + (index >= 0 ? reg_of(s, index) : 0));
		// the register may have held something else then: what was loaded last?
		if (base < 0 || index >= 0) continue;
		for (uint32_t q = o, back = 0; q-- && back < 12;) {
			if (!code->in[q].reached) continue;
			back++;
			const uint8_t *p = code->code + q;
			if (code->in[q].kind != K_INT || p[0] != 0x8b || p[1] >> 6 == 3 || (p[1] >> 3 & 7) != base) continue;
			int from, by;
			uint32_t at = disp_of(&code->in[q], p, &from, &by);
			if (from >= 0) at += reg_of(s, from);
			const struct part *in_part = part_of(at);
			if (by < 0 && in_part && (in_part->data < 0 || page(at))) make_hot(d + peek(at));
			break;
		}
	}
}

static int mapped(uint32_t a) { return stacked(a) || part_of(a); }

static void learn_from(const _STRUCT_X86_THREAD_STATE64 *s)
{
	const uint8_t *p = G2H((uint32_t)s->__rip);
	if ((uint32_t)s->__rip < CODE || (uint32_t)s->__rip >= 0x80000000u) return;
	while (*p == 0x66 || *p == 0xf2 || *p == 0xf3) p++;
	if (*p == 0xa4 || *p == 0xa5 || *p == 0xa6 || *p == 0xaa || *p == 0xab || *p == 0xae) {		// string instructions
		if (reg_of(s, 1) > 0x10000) learn(reg_of(s, 1), INDEX);
		if (!mapped(reg_of(s, 6))) learn(reg_of(s, 6), POINTER);
		if (!mapped(reg_of(s, 7))) learn(reg_of(s, 7), POINTER);
		return;
	}
	if (*p == 0x0f) p++;
	int m = p[1], base = m & 7, index = -1;
	if (m >= 0xc0) return;
	if (base == 4) base = p[2] & 7, index = p[2] >> 3 & 7;
	if (index == 4) index = -1;
	if ((m >> 6) == 0 && base == 5) base = -1;
	uint32_t b = base >= 0 ? reg_of(s, base) : 0, i = index >= 0 ? reg_of(s, index) : 0;
	if (index >= 0 && (base < 0 || mapped(b))) learn(i, INDEX);
	else if (index >= 0 && mapped(i)) learn(b, INDEX);
	else learn(b, POINTER);
}

static const char *testing;
static void on_fault(int sig, siginfo_t *info, void *uc_)
{
	ucontext_t *uc = uc_;
	_STRUCT_X86_THREAD_STATE64 *s = &uc->uc_mcontext->__ss;
	g32 ip = (g32)s->__rip, at = (g32)(uintptr_t)info->si_addr;
	if (sig == SIGALRM) {
		if (!running || ++ticks <= patience) return;
		if (!side) {				// it may be counting to one of these
			for (int i = 0; i < 8; i++) if (reg_of(s, i) > 0x10000 && !mapped(reg_of(s, i))) learn(reg_of(s, i), INDEX);
			if (ip - fn < fn_size) find_reason(s, ip - fn);
		}
		leave(ENDLESS);
		return;
	}
	if (leaving) return;		// a fault and the timer at the same moment: the second waited
	if (!running) {
		signal(sig, SIG_DFL);
		fprintf(stderr, "in %s: ", testing);
		fprintf(stderr, "signal %d at %#llx, address %p\n", sig, s->__rip, info->si_addr);
		return;
	}
	if (sig == SIGTRAP) {
		g32 o = ip - fn;
		if (o < fn_size && !trap[o] && o && trap[o - 1]) o--;
		if (o < fn_size && trap[o]) {
			*B(fn + o) = code->code[o];
			if (look[o]) look[o] = 0, find_reason(s, o);
			if (trap[o] == 1) covered[o] = 1, progress = 1;
			trap[o] = 0;
			s->__rip = fn + o;
			return;
		}
		leave(CRASHED);
	}
	if (sig == SIGSEGV || sig == SIGBUS) {
		const struct part *in = part_of(at);
		if (at != ip && in && !page(at)) { if (touch(at)) return; }
		if (at == ip && stacked((g32)s->__rsp)) {		// a call through a pointer
			*U(REGISTERS + 16) = ip;
			s->__rip = STUBS + 16 * MAXCALLS;
			return;
		}
		learn_from(s);
	}
	leave(CRASHED);
}

static uint32_t flags;			// what SSE noticed during the last run: 8 overflow, 0x10 underflow
static uint32_t no_tiny;		// 0x8040: numbers below double's normal range count as zero
static void set_control_word(uint16_t cw)
{
	uint32_t mxcsr = 0x1f80 | no_tiny;
	__asm__ volatile("fninit; fldcw %0; ldmxcsr %1" : : "m"(cw), "m"(mxcsr));
}

struct outcome { enum end end; uint32_t eax; double st0; };
static uint32_t arguments[ARGS + 3];
static int float_result;

static struct outcome run(g32 entry, uint16_t cw)
{
	struct outcome r = { 0 };
	memcpy(G2H(entry_sp), arguments, 4 * ARGS);
	memcpy(G2H(REGISTERS), arguments + ARGS, 12);
	*U(REGISTERS + 12) = entry;
	nnotes[side] = 0;
	ticks = 0;
	int why = sigsetjmp(out, 1);
	if (!why) {
		set_control_word(cw);
		running = 1;
		r.eax = (uint32_t)call32(ENTER, entry_sp, float_result ? &r.st0 : NULL);
		why = ENDED;
	}
	__asm__ volatile("stmxcsr %0" : "=m"(flags));
	running = leaving = 0;
	set_control_word(0x37f);
	r.end = why;
	return r;
}

// ---- one function ----

static int fill_order(const void *a, const void *b) { g32 x = *(const g32 *)a, y = *(const g32 *)b; return x < y ? -1 : x > y; }

static void fill(void)
{
	for (int i = 0; i < npages; i++) memcpy(G2H(pages[i].at), pages[i].clean, 4096);
	for (int i = 0; i < nwords; i++) {
		for (uint32_t k = 0; k < words[i].n; k++) words[i].now[k] = some_word(words[i].at + 4 * k, words[i].known[k]);
		if (words[i].at) memcpy(G2H(words[i].at), words[i].now, 4 * words[i].n);
	}
	for (int i = 0; i < npages; i++) memcpy(pages[i].before, G2H(pages[i].at), 4096);
	for (unsigned k = 0; k < FRAME_WORDS; k++) stack_before[k] = some_word(0x40000 + 4 * k, ANY);
	junk = 0;
	memcpy(G2H(entry_sp - STACK_FILLED), stack_before, STACK_FILLED);
}

static void again(void)
{
	for (int i = 0; i < npages; i++) memcpy(G2H(pages[i].at), pages[i].before, 4096);
	memcpy(G2H(entry_sp - STACK_FILLED), stack_before, STACK_FILLED);
}

static int exact;
static int is_nan(uint32_t v) { return (v & 0x7fffffff) > 0x7f800000; }
static int same_word(uint32_t a, uint32_t b) { return a == b || (!exact && is_nan(a) && is_nan(b)); }
static char difference[256];

static int same_words(const char *what, g32 at, const uint32_t *a, const uint32_t *b, uint32_t n)
{
	if (!memcmp(a, b, 4 * (size_t)n)) return 1;
	for (uint32_t i = 0; i < n; i++) if (!same_word(a[i], b[i])) {
		// one half of a double that is not a number
		if (!exact && ((i && (a[i - 1] & 0x7ff00000) == 0x7ff00000 && (b[i - 1] & 0x7ff00000) == 0x7ff00000) ||
		               (i + 1 < n && (a[i + 1] & 0x7ff00000) == 0x7ff00000 && (b[i + 1] & 0x7ff00000) == 0x7ff00000))) continue;
		snprintf(difference, sizeof difference, "%s %#x: %08x, should be %08x", what, at + 4 * i, b[i], a[i]);
		return 0;
	}
	return 1;
}

static int compare(struct outcome a, struct outcome b)
{
	if (a.end != b.end) return snprintf(difference, sizeof difference, "ends as %d, should as %d", b.end, a.end), 0;
	for (uint32_t i = 0; i < nnotes[0] && i < nnotes[1]; i++) {
		if (notes[0][i].what != notes[1][i].what) return snprintf(difference, sizeof difference, "call %u to %#x, should be to %#x", i, notes[1][i].what, notes[0][i].what), 0;
		char what[64];
		snprintf(what, sizeof what, "call %u to %#x, word", i, notes[0][i].what);
		if (!same_words(what, 0, notes[0][i].words, notes[1][i].words, ARGS + 3 * ARGS)) return 0;
	}
	if (nnotes[0] != nnotes[1]) return snprintf(difference, sizeof difference, "%u calls, should be %u", nnotes[1], nnotes[0]), 0;
	if (a.end == ENDED && !float_result && !same_word(a.eax, b.eax)) return snprintf(difference, sizeof difference, "returns %#x, should %#x", b.eax, a.eax), 0;
	if (a.end == ENDED && float_result && memcmp(&a.st0, &b.st0, 8) && !(!exact && isnan(a.st0) && isnan(b.st0)))
		return snprintf(difference, sizeof difference, "returns %a, should %a", b.st0, a.st0), 0;
	for (int i = 0; i < npages; i++)
		if (!same_words("memory", pages[i].at, (uint32_t *)pages[i].after, U(pages[i].at), 1024)) return 0;
	return 1;
}

struct tested { const char *name; struct image *img; uint32_t at, size; int exact; };
struct result { uint32_t x87, reached, inputs, wrong, broken, noticed, refused; };

static void add_words(g32 at, uint32_t n, uint8_t *known)
{
	assert(nwords < 8192);
	words[nwords++] = (struct words){ at, n, calloc(n, 4), known ? known : calloc(n, 1), !known, 0 };
}

static uint32_t disp_of(const struct insn *in, const uint8_t *p, int *base, int *index)	// *base -1: none, -2: no memory operand
{
	*base = -2, *index = -1;
	int o = in->m;
	if (!o) {
		if (in->kind != K_INT) return 0;
		o = *p == 0x66 || *p == 0xf2 || *p == 0xf3;
		uint8_t c = p[o];
		if (c >= 0xa0 && c <= 0xa3) { *base = -1; return rd32(p + o + 1); }
		if (c == 0x0f) c = p[++o], c = (c & 0xf0) == 0x80 || c == 0xa2 || (c >= 0xc8 && c <= 0xcf) ? 0x90 : 0x8b;
		if (!((c < 0x40 && (c & 7) < 4) || c == 0x69 || c == 0x6b || (c >= 0x80 && c < 0x90) || c == 0xc0 || c == 0xc1 || c == 0xc6 || c == 0xc7 || (c >= 0xd0 && c < 0xd4) || c == 0xf6 || c == 0xf7 || c >= 0xfe)) return 0;
		o++;
	}
	int m = p[o], mod = m >> 6, rm = m & 7;
	if (mod == 3) return 0;
	const uint8_t *d = p + o + 1;
	if (rm == 4) *index = d[0] >> 3 & 7, rm = d[0] & 7, d++;
	if (*index == 4) *index = -1;
	*base = rm;
	if (!mod && rm == 5) { *base = -1; return rd32(d); }
	return mod == 1 ? (uint32_t)(int8_t)d[0] : mod == 2 ? rd32(d) : 0;
}

// The words of the libraries' memory that the function can name.
static void find_globals(struct image *img)
{
	static g32 at[65536], pointed[4096];
	static uint32_t disps[8192];
	uint32_t n = 0, np = 0, nd = 0;
	g32 pic[8];
	int npic = 0;
	for (uint32_t o = 0; o < fn_size; o++) {
		if (code->in[o].reached && (code->in[o].kind == K_PIC || code->in[o].kind == K_THUNK) && npic < 8) pic[npic++] = fn + o + code->in[o].len;
	}
	for (uint32_t o = 0; o < fn_size; o++) {
		const struct insn *in = &code->in[o];
		if (!in->reached) continue;
		int base, index;
		uint32_t d = disp_of(in, code->code + o, &base, &index);
		if (base == -2 || base == 4 || (base == 5 && (int32_t)d < 0 && (int32_t)d > -0x10000)) continue;
		if ((int32_t)d > 0x1c0 && nd < 8192) disps[nd++] = d;
		for (int i = -1; i < npic; i++) {
			g32 a = (i < 0 ? 0 : pic[i]) + d;
			const struct part *p = part_of(a);
			if (!p || a < img->base) continue;
			if (p->data < 0) {
				g32 to = peek(a);
				if (part_of(to) && part_of(to)->data == 1 && np < 4096) pointed[np++] = to;
				a = to, p = part_of(a);
			}
			if (p && p->data == 1) for (g32 w = (a & ~3u) - 0x20; w < a + 0x1c0 && n < 65536; w += 4) if (part_of(w) == p) at[n++] = w;
		}
	}
	for (uint32_t i = 0; i < np; i++) {
		g32 next = ~0u;		// where the thing pointed to ends
		for (uint32_t k = 0; k < img->nsyms; k++) {
			g32 v = img->base + (g32)img->syms[k].n_value;
			if (!(img->syms[k].n_type & N_STAB) && (img->syms[k].n_type & N_TYPE) == N_SECT && v > pointed[i] && v < next) next = v;
		}
		for (uint32_t k = 0; k < nd; k++) for (g32 w = (pointed[i] + disps[k]) & ~3u, e = w + 16; w < e; w += 4)
			if (w < next && part_of(w) == part_of(pointed[i]) && n < 65536) at[n++] = w;
	}
	qsort(at, n, sizeof *at, fill_order);
	for (uint32_t i = 0; i < n;) {
		uint32_t k = i, len = 1;
		while (k < n && at[k] <= at[i] + 4 * len) len = (at[k] - at[i]) / 4 + 1, k++;
		if (nwords < 8000) add_words(at[i], len, NULL);
		for (g32 a = at[i] & ~4095u; a < at[i] + 4 * len; a += 4096) if (!page(a)) assert(add_page(a));
		i = k;
	}
}

static int is_reached(uint32_t o)		// was the block that o is in run?
{
	for (uint32_t b = o + 1; b--;) if (code->in[b].reached && (covered[b] || trap[b] == 1)) return covered[b];
	return 0;
}

static int make_copy(const struct tested *f, struct x87sse_result *r)
{
	ndone = 0;		// by itself: calls to others lead to their notes
	return f->exact ? x87sse_translate_exact(fn, f->size, NULL, 0, NULL, r) : x87sse_translate_extended(fn, f->size, r);
}

static uint32_t sum_of_pages(void)
{
	uint32_t sum = 0;
	for (int i = 0; i < npages; i++) for (int k = 0; k < 1024; k++) sum = mix(sum, U(pages[i].at)[k]);
	return sum;
}

// Tries one input. 0: the original could not use it, 1: same, -1: different
static int try_input(g32 entry, g32 *copies, int ncopies, const uint32_t *broken_at, uint8_t *noticed)
{
	uint16_t cw = exact ? 0x37f : 0x27f;
	struct outcome a;
	for (int i = 0; ; i++) {
		learned = 0;
		fill();
		for (int k = 0; k < ARGS + 3; k++) arguments[k] = words[0].now[k];
		side = 0, patience = 1;
		a = run(fn, cw);
		if (a.end != CRASHED || !learned || i == 60) break;
	}
	if (a.end != ENDED && a.end != GONE) return 0;
	for (int i = 0; i < npages; i++) memcpy(pages[i].after, G2H(pages[i].at), 4096);
	int same = 1, taken = 0;
	for (int c = -1; c < ncopies; c++) {
		if (c >= 0 && (noticed[c] || !is_reached(broken_at[c]) || taken == 8 || (ncopies > 8 && mix(seed, (uint32_t)c) % 4))) continue;
		taken += c >= 0;
		again();
		side = 1, patience = c < 0 ? 500 : 3;
		struct outcome b = run(c < 0 ? entry : copies[c], cw);
		if (compare(a, b)) continue;
		if (c >= 0) { noticed[c] = 1; continue; }
		// Does the original itself give something else when the stack holds other leftovers?
		char first[sizeof difference];
		memcpy(first, difference, sizeof first);
		for (unsigned k = 0; k < FRAME_WORDS; k++) stack_before[k] ^= mix(k, seed) & 0x3f3f3f;
		junk = 1;
		again();
		struct outcome d = run(fn, cw);
		if (!compare(a, d)) return 0;
		// Or did a number get too small for a double? Then the copy cares about how those are treated.
		if (!exact) {
			uint32_t *modes = U(CONST(mxcsr_trunc));
			static struct note copied[NOTES];
			uint32_t ncopied;
			again();
			b = run(entry, cw);
			if (flags & 0x18) return 0;
			ncopied = nnotes[1];
			memcpy(copied, notes[1], ncopied * sizeof *copied);
			uint32_t sum = sum_of_pages();
			modes[0] |= 0x8040, modes[1] |= 0x8040, no_tiny = 0x8040;
			again();
			d = run(entry, cw);
			modes[0] &= ~0x8040u, modes[1] &= ~0x8040u, no_tiny = 0;
			if (b.end != d.end || b.eax != d.eax || memcmp(&b.st0, &d.st0, 8) || ncopied != nnotes[1] ||
			    memcmp(copied, notes[1], ncopied * sizeof *copied) || sum != sum_of_pages()) return 0;
		}
		memcpy(difference, first, sizeof first);
		return -1;
	}
	return same;
}

static double now(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (double)t.tv_sec + 1e-9 * (double)t.tv_nsec;
}



static int detailed;
static uint32_t salt;		// other input after a crash
static struct result test(const struct tested *f, double seconds)
{
	struct result r = { 0 };
	testing = f->name;
	double begin = now();
	fn = f->img->base + f->at, fn_size = f->size, exact = f->exact;
	memcpy(G2H(fn), f->img->file + f->at, f->size);		// the libraries' first segment starts the file

	static struct tr t;
	t = (struct tr){ .fn = fn, .size = f->size, .extended = 1 };
	uint8_t *shipped = malloc(f->size);		// as shipped, so far
	memcpy(shipped, G2H(fn), f->size);
	t.code = shipped;
	t.in = calloc(f->size + 32, sizeof *t.in);
	t.why = calloc(f->size + 32, sizeof *t.why);
	code = &t;
	covered = calloc(f->size + 1, 1), trap = calloc(f->size + 1, 1), look = calloc(f->size + 1, 1);
	struct x87sse_result made;
	int understood = decode_all(&t);
	// What calls itself gets a note of that too. (Rosetta hangs when the stack runs out.)
	for (uint32_t o = 0; understood && o < f->size; o++) if (t.in[o].reached && t.in[o].kind == K_CALL && !t.in[o].to) {
		uint32_t to = ITSELF - (fn + o + 5);
		memcpy(G2H(fn + o + 1), &to, 4);
		memcpy(shipped + o + 1, &to, 4);
		t.in[o].to = ITSELF - fn;
	}
	understood = understood && solve_depth(&t);
	if (understood && !make_copy(f, &made) && !strcmp(made.fail, "no x87 instructions")) {	// only there for its calls
		printf("%-60s has none of its own\n", f->name);
		return r;
	}
	if (!understood || !made.entry) {
		printf("%-60s REFUSED: %s at +%#x\n", f->name, t.fail ? t.fail : made.fail, t.fail ? t.fail_at : made.fail_at - fn);
		r.refused = 1;
		return r;
	}
	g32 entry = made.entry;

	// what it returns, calls and where it keeps 80-bit values
	uint32_t blocks = 0;
	unsigned top = 0;
	int rets = 0, floats = 0;
	ntargets = 0;
	ndictionary = 0;
	memset(stack_mask, 0, sizeof stack_mask);
	static const uint8_t kinds[] = { ADD, MUL, SUB, SUBR, DIV, DIVR };
	(void)kinds;
	for (uint32_t o = 0; o < f->size; o++) {
		const struct insn *in = &t.in[o];
		if (!in->reached) continue;
		const uint8_t *p = shipped + o;
		r.x87 += in->kind >= K_X87;
		if (in->kind == K_RET) rets++, floats += in->depth;
		if (in->kind == K_CALL || ((in->kind == K_JMP || in->kind == K_JCC) && in->to >= f->size)) {
			g32 to = fn + in->to;
			int known = to == fn;
			for (int i = 0; i < ntargets; i++) known |= targets[i] == to;
			if (!known) assert(ntargets < MAXCALLS), targets[ntargets++] = to;
		}
		int base, index;
		uint32_t d = disp_of(in, p, &base, &index);
		if (base == 4 && index < 0 && d < 4 * ARGS && d / 4 + 1 > top) top = d / 4 + 1;
		if (base == 5 && index < 0 && p[0] == 0xdb && (p[1] & 0x38) == 0x38 && (int32_t)d < 0)	// fstpt d(%ebp)
			for (uint32_t k = 0; k < 12; k++) { uint32_t below = 8 - d - k; if (below - 1 < STACK_FILLED) stack_mask[below - 1] = 1; }
		uint32_t imm = 0;
		if (p[0] == 0x3d) imm = rd32(p + 1);
		if (p[0] == 0x81 && (p[1] & 0x38) == 0x38) imm = rd32(p + in->len - 4);
		if ((p[0] == 0x83 || p[0] == 0x80) && (p[1] & 0x38) == 0x38) imm = (uint32_t)(int8_t)p[in->len - 1];
		if (imm && ndictionary + 2 < 256) dictionary[ndictionary++] = imm, dictionary[ndictionary++] = imm + 1;
	}
	if (detailed) for (uint32_t o = 0; o < f->size; o++) if (t.in[o].reached && t.in[o].kind == K_IJMP && !t.in[o].known) printf("    %s +%#x: a switch leads out of the copy\n", f->name, o);
	nargs = top < 6 ? 6 : top;
	float_result = rets && floats == rets;

	// a breakpoint at the start of every block
	trap[0] = 1;
	for (uint32_t o = 0; o < f->size; o++) {
		const struct insn *in = &t.in[o];
		if (!in->reached) continue;
		if (in->target) trap[o] = 1;
		if (in->kind == K_JCC && o + in->len < f->size) trap[o + in->len] = 1;
	}

	// memory
	nwords = 0, npages = 0;
	memset(arena_known, 0, sizeof arena_known);
	memset(arg_known, 0, sizeof arg_known);
	memset(result_known, 0, sizeof result_known);
	add_words(0, ARGS + 3, arg_known);
	find_globals(f->img);

	// copies with one wrong operation each
	enum { BROKEN = 400 };
	static g32 broken[BROKEN];
	static uint32_t broken_at[BROKEN];
	static uint8_t noticed[BROKEN];
	int nbroken = 0;
	memset(noticed, 0, sizeof noticed);
	g32 free_before = code_free, arena_was = arena, end_was = arena_end;
	uint32_t sums = 0;
	for (uint32_t o = 0; o < f->size; o++) sums += t.in[o].reached && t.in[o].kind >= K_AM && t.in[o].kind <= K_ASTI;
	uint32_t every = sums * (f->exact ? 5 : 1) / 60 + 1, turn = 0;
	for (uint32_t o = 0; o < f->size && nbroken < BROKEN; o++) {
		const struct insn *in = &t.in[o];
		if (!in->reached || in->kind < K_AM || in->kind > K_ASTI || turn++ % every) continue;
		uint8_t *m = B(fn + o + in->m), was = *m;
		static const uint8_t wrong[8] = { 4, 0, 0, 0, 0, 0, 1, 1 };	// + for -, * for +, + for -, * for /
		*m = (uint8_t)((was & 0xc7) | wrong[was >> 3 & 7] << 3);
		struct x87sse_result b;
		if (make_copy(f, &b)) broken_at[nbroken] = o, broken[nbroken++] = b.entry;
		*m = was;
	}

	// nothing else of the libraries can run: a jump there faults and is noted
	for (size_t i = 0; i < sizeof images / sizeof *images; i++)
		assert(!mprotect(G2H(images[i].base), (images[i].text + 4095) & ~4095u, PROT_READ | PROT_WRITE));
	for (g32 a = fn & ~4095u; a < fn + f->size; a += 4096) assert(!mprotect(G2H(a), 4096, PROT_READ | PROT_WRITE | PROT_EXEC));
	for (uint32_t o = 0; o < f->size; o++) if (t.in[o].reached && t.in[o].kind == K_THUNK)
		assert(!mprotect(G2H((fn + t.in[o].to) & ~4095u), 4096, PROT_READ | PROT_WRITE | PROT_EXEC));

	// the notes
	for (int i = 0; i < ntargets; i++) {
		memcpy(head[i], G2H(targets[i]), 8);
		*B(targets[i]) = 0xe9;
		*U(targets[i] + 1) = STUBS + 16 * (g32)i - targets[i] - 5;
	}
	for (uint32_t o = 0; o < f->size; o++) if (trap[o]) *B(fn + o) = 0xcc, blocks++;

	double end = now() + seconds;
	enum { KEPT = 512 };
	static struct input kept[KEPT];
	uint32_t useless = 0, nkept = 0, turns = 0, good = 0, tried = 0;
	epoch = 0;
	while (now() < end && !r.wrong) {
		uint32_t h = mix(0x5eed + salt, turns++);
		if (nkept && h % 4) {
			// a recent one, more often than not
			uint32_t of = h % 8 < 6 && nkept > 8 ? nkept - 1 - mix(h, 1) % 8 : mix(h, 2) % nkept;
			input = kept[of];
			if (input.n == SEEDS) input.n--;
			input.seed[input.n++] = mix(h, 3);
		}
		else {
			static uint32_t newest;
			if (!epoch) newest = 0;
			if (!newest || tried == 24 || (tried == 6 && !good)) newest++, tried = good = 0;
			input = (struct input){ .epoch = newest, .n = 1, .seed = { mix(h, 4) } };
			tried++;
		}
		epoch = input.epoch, seed = input.seed[0];
		if (turns % 8 == 1) for (uint32_t o = 0; o < f->size; o++) {
			const struct insn *in = &t.in[o];
			if (!in->reached || in->kind != K_JCC || look[o]) continue;
			uint32_t next = o + in->len;
			if (!((in->to < f->size && trap[in->to] == 1) || (next < f->size && trap[next] == 1))) continue;
			look[o] = 1;
			if (!trap[o]) trap[o] = 2, *B(fn + o) = 0xcc;
		}
		progress = 0;
		forget_touched();
		int got = try_input(entry, broken, nbroken, broken_at, noticed);
		if (progress && got) kept[nkept < KEPT ? nkept++ : h % KEPT] = input;
		if (!got) { useless++; continue; }
		good += input.n == 1;
		r.inputs++;
		if (got < 0) {
			r.wrong++;
			printf("%-60s DIFFERS (input %u): %s\n", f->name, turns, difference);
			if (detailed) for (uint32_t i = 0; i < nnotes[0] || i < nnotes[1]; i++) printf("    call %u: to %#x %08x %08x %08x, should be to %#x %08x %08x %08x\n", i,
				i < nnotes[1] ? notes[1][i].what : 0, notes[1][i].words[0], notes[1][i].words[1], notes[1][i].words[2],
				i < nnotes[0] ? notes[0][i].what : 0, notes[0][i].words[0], notes[0][i].words[1], notes[0][i].words[2]);
		}
	}

	for (uint32_t o = 0; o < f->size; o++) if (t.in[o].reached && t.in[o].kind >= K_X87) r.reached += (uint32_t)is_reached(o);
	for (int i = 0; i < nbroken; i++) if (is_reached(broken_at[i])) {
		r.broken++, r.noticed += noticed[i];
		if (detailed && !noticed[i]) printf("    +%#x made wrong, not noticed\n", broken_at[i]);
	}
	if (detailed) for (uint32_t o = 0, last = 0; o < f->size; o++) if (t.in[o].reached && trap[o] == 1) printf("%s+%#x", last++ ? " " : "    never ran: ", o);
	if (detailed) printf("\n");
	printf("%-60s %s %6u inputs (%5u useless), x87 reached %4u of %4u, broken noticed %3u of %3u, %.1f s\n", f->name, f->exact ? "exact" : "sse  ", r.inputs, useless, r.reached, r.x87, r.noticed, r.broken, now() - begin);

	// as it was
	memcpy(G2H(fn), shipped, f->size);
	for (int i = 0; i < ntargets; i++) memcpy(G2H(targets[i]), head[i], 8);
	for (int i = 0; i < npages; i++) memcpy(G2H(pages[i].at), pages[i].clean, 4096), mprotect(G2H(pages[i].at), 4096, PROT_NONE);
	for (int i = 0; i < nwords; i++) { free(words[i].now); if (words[i].own) free(words[i].known); }
	code_free = free_before, arena = arena_was, arena_end = end_was;	// the broken copies' memory
	free(t.in); free(t.why); free(shipped); free(covered); free(trap); free(look);
	return r;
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
	*(uint16_t *)G2H(TRAMPOLINE + (t_cs32 - t_start)) = (uint16_t)(sel << 3 | 7);
	*(uint64_t *)G2H(TRAMPOLINE + (t_tsd_off - t_start)) = key * 8;
	void (*to)(uint32_t, uint32_t *, struct hres *) = dispatch;
	memcpy(G2H(TRAMPOLINE + (t_dispatch - t_start)), &to, 8);
	call32 = G2H(TRAMPOLINE + (t_call32 - t_start));
}

static void prepare(const char *folder)
{
	map(TRAMPOLINE, 0x10000, PROT_READ | PROT_WRITE | PROT_EXEC);
	map(STACK, STACK_SIZE, PROT_READ | PROT_WRITE);
	map(CODE, CODE_SIZE, PROT_READ | PROT_WRITE | PROT_EXEC);
	map(ARENA, ARENA_SIZE, PROT_NONE);
	map(IMPORTS, 0x10000, PROT_READ | PROT_WRITE | PROT_EXEC);
	memcpy(G2H(TRAMPOLINE), t_start, (size_t)(t_end - t_start));
	*B(TRAP) = 0xcc;
	// ENTER: mov REGISTERS,%eax; mov +4,%ecx; mov +8,%edx; jmp *+12
	const uint8_t enter[] = { 0xa1, 0, 0, 0, 0, 0x8b, 0x0d, 0, 0, 0, 0, 0x8b, 0x15, 0, 0, 0, 0, 0xff, 0x25, 0, 0, 0, 0 };
	memcpy(G2H(ENTER), enter, sizeof enter);
	*U(ENTER + 1) = REGISTERS, *U(ENTER + 7) = REGISTERS + 4, *U(ENTER + 13) = REGISTERS + 8, *U(ENTER + 19) = REGISTERS + 12;
	for (uint32_t i = 0; i <= MAXCALLS; i++) {
		g32 a = STUBS + 16 * i;
		*B(a) = 0x68, *U(a + 1) = i;
		*B(a + 5) = 0xe9, *U(a + 6) = TRAMPOLINE + (g32)(t_hostcall32 - t_start) - (a + 10);
	}
	for (size_t i = 0; i < sizeof images / sizeof *images; i++) load_library(&images[i], folder, images[i].path);
	for (size_t i = 0; i < sizeof images / sizeof *images; i++) for (int k = 0; k < images[i].nparts; k++) {
		g32 a = images[i].part[k].at & ~4095u;
		assert(!mprotect(G2H(a), ((images[i].part[k].end + 4095) & ~4095u) - a, PROT_NONE));
	}
	entry_sp = (STACK + STACK_SIZE - 0x1000) & ~15u;
	pages = calloc(PAGES, sizeof *pages);
	stack_before = malloc(STACK_FILLED);
}

static struct tested tests[1024];
static int ntests;
static void add_test(struct image *img, const char *name, uint32_t at, uint32_t size, int is_exact)
{
	assert(ntests < 1024);
	tests[ntests++] = (struct tested){ name, img, at, size, is_exact };
}

static void __attribute__((noreturn)) test_one(const struct tested *f, double seconds)
{
	start_guest();
	stack_t ss = { .ss_sp = malloc(0x20000), .ss_size = 0x20000 };
	sigaltstack(&ss, NULL);
	struct sigaction sa = { .sa_sigaction = on_fault, .sa_flags = SA_SIGINFO | SA_ONSTACK };
	sigfillset(&sa.sa_mask);
	const int signals[] = { SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGTRAP, SIGALRM };
	for (size_t i = 0; i < sizeof signals / sizeof *signals; i++) sigaction(signals[i], &sa, NULL);
	struct itimerval every = { { 0, 2000 }, { 0, 2000 } };
	setitimer(ITIMER_REAL, &every, NULL);
	struct result r = test(f, seconds);
	fflush(stdout);
	_exit(r.wrong || r.refused);
}

int main(int argc, char **argv)
{
	double seconds = 1;
	const char *only = NULL;
	int parts = 8;
	if (argc < 2) return fprintf(stderr, "usage: %s <Half-Life folder> [--seconds n] [--only a,b] [--at-once n] [-v]\n", argv[0]), 2;
	for (int i = 2; i < argc; i++) {
		if (!strcmp(argv[i], "--seconds") && i + 1 < argc) seconds = strtod(argv[++i], NULL);
		else if (!strcmp(argv[i], "--only") && i + 1 < argc) only = argv[++i];
		else if (!strcmp(argv[i], "--at-once") && i + 1 < argc) parts = atoi(argv[++i]);
		else if (!strcmp(argv[i], "-v")) detailed = 1;
	}
	setvbuf(stdout, NULL, _IOLBF, 0);
	#define ADD(list, img, e) for (size_t i = 0; i < sizeof list / sizeof *list; i++) if (!only || listed(only, list[i].name)) add_test(&images[img], list[i].name, list[i].at, list[i].size, e)
	ADD(sse_engine, 0, 0);
	ADD(cs16_engine, 0, 0);
	ADD(sse_client, 1, 0);
	ADD(halflife_client, 4, 0);
	ADD(sse_particles, 2, 0);
	ADD(exact_engine, 0, 1);
	ADD(halflife_engine, 0, 1);
	ADD(exact_client, 1, 1);
	ADD(exact_server, 3, 1);
	prepare(argv[1]);
	// each function in a process of its own: a wild jump may be the end of it
	int failed = 0, running_now = 0, tries[1024] = { 0 };
	pid_t of[1024] = { 0 };
	double since[1024];
	for (int next = 0, finished = 0; finished < ntests;) {
		int start = -1;
		for (int i = 0; i < next && start < 0; i++) if (tries[i] < 0) start = i, tries[i] = -tries[i];
		if (start < 0 && next < ntests) start = next++;
		if (start >= 0 && running_now < parts) {
			pid_t pid = fork();
			assert(pid >= 0);
			if (!pid) { salt = (uint32_t)tries[start]; test_one(&tests[start], seconds); }
			of[start] = pid, since[start] = now(), running_now++;
			continue;
		}
		if (start >= 0) { if (tries[start]) tries[start] = -tries[start]; else next--; }
		int status, i = 0;
		pid_t pid;
		while (!(pid = waitpid(-1, &status, WNOHANG))) {
			for (int k = 0; k < next; k++) if (of[k] && now() - since[k] > 8 + 3 * seconds) kill(of[k], SIGKILL), since[k] = now();	// Rosetta can hang
			usleep(2000);
		}
		if (pid < 0) break;
		while (of[i] != pid) i++;
		of[i] = 0;
		running_now--;
		if (WIFSIGNALED(status) && ++tries[i] < 6) { tries[i] = -tries[i]; continue; }
		if (WIFSIGNALED(status)) printf("%-60s KEEPS CRASHING the test\n", tests[i].name);
		failed |= status;
		finished++;
	}
	printf(failed ? "FAILED\n" : "No copy gave a different result\n");
	return failed != 0;
}
