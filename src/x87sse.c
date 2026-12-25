// x87 to SSE2 translation of 32-bit guest functions. See x87sse.h.
//
// A function is decoded by following its control flow. Each instruction gets a
// static x87 stack depth; st(i) then has a known xmm register at every point,
// and fxch is a rename. Integer instructions are copied unchanged, so their
// memory accesses and flags stay as they were: no replacement here touches a
// general register or EFLAGS (except ucomisd for fucomi, which sets the same).
//
// Control may leave the translated copy for the original code at any point
// where the x87 stack is empty, since the original body stays in place.
//
// Code translated for 64-bit precision (x87sse_translate_extended) computes with
// doubles where the original carried 64-bit mantissas, so its results are NOT
// the original's: they differ in the last place now and then, and a compare or
// an integer conversion near a tie can go the other way.
//
// Differences from x87 at 53-bit precision: exponents beyond double's range
// overflow or underflow at each operation instead of at the store, and the
// result of an operation on two NaNs is the first one, not the larger one.
#include "x87sse.h"
#include <string.h>
#include <sys/mman.h>

enum { MAXSIZE = 1 << 16, MAXCALLS = 512, MAXTARGETS = 256 };

enum kind {
	K_BAD,			// not decoded: refuse if control gets here
	K_INT,			// copied
	K_NOP,			// dropped
	K_JCC, K_JMP, K_CALL,	// relative
	K_ICALL,		// call *r/m
	K_IJMP,			// jmp *r/m
	K_RET, K_TRAP,
	K_PIC,			// call to the next instruction
	K_THUNK,		// call to "mov (%esp),reg; ret"
	// x87
	K_X87,
	K_LD, K_LDI, K_LDT, K_LDST, K_LDC,	// push
	K_ST, K_STI, K_STT, K_STST,		// store, maybe pop
	K_AM, K_AST0, K_ASTI,			// arithmetic: st0 op= mem, st0 op= st(i), st(i) op= st0
	K_XCH, K_CHS, K_ABS, K_SQRT,
	K_COMI, K_CMOV,
	K_FLDCW, K_FNSTCW,
};
enum { ADD, MUL, SUB = 4, SUBR, DIV, DIVR };	// the ModRM encoding of D8
enum { F32, F64, I16, I32, I64 };

struct insn {
	uint8_t len, kind, op, i, pop, type, trunc;
	uint8_t m;		// offset of the ModRM byte, 0 if none
	uint8_t reached, target, depth;
	uint8_t known;		// K_IJMP: all targets are in the target list
	uint8_t round;		// runs at another rounding: 1 toward zero, 2 also to 24 bits
	int16_t call;		// index of the call site
	int8_t mxcsr;		// K_FLDCW: 1 load the truncating MXCSR, 2 the default one
	uint32_t to;		// branch target, as an offset from fn (may be outside)
};

struct map { int8_t n; int8_t r[8]; };

struct call {
	uint32_t at;
	uint8_t ret;		// 0 nothing, 1 st0, 2 continue in the original
	uint8_t open;		// 0 and 1 both fit
};
struct target { uint32_t at, to; };	// a jump table entry of the jmp at `at`

struct fix { uint32_t at, to; };		// rel32 at emitted address `at` to instruction `to`
struct edge { uint32_t at, to; struct map from; };

struct tr {
	g32 fn; uint32_t size;
	const uint8_t *code;
	struct insn *in;
	struct call calls[MAXCALLS]; int ncalls;
	struct target targets[MAXTARGETS]; int ntargets;
	const char **why;	// K_BAD: the reason
	const char *fail; uint32_t fail_at;
	int extended;		// also accept 64-bit precision
	int xmmret;		// emit the variant that returns in xmm0
	int exact;		// x87exact.h: only 64-bit precision will do
	const uint32_t *roots; int nroots;	// more places where control enters, with an empty x87 stack
	// emission
	uint8_t *base, *p, *end;
	struct map cur, *maps;	// maps: register assignment on entry to an instruction
	uint32_t *where;	// emitted address of an instruction
	struct fix *fix; int nfix;
	struct edge *edge; int nedge;
	struct edge sw[MAXTARGETS]; int nsw;	// jump tables to emit
	g32 inner, inner_xmm;	// the bodies, past the guard
	g32 inner_lazy;		// x87exact.h: the one that leaves its float in memory, for other copies
};

static int bad(struct tr *t, const char *why, uint32_t at)
{
	if (!t->fail) { t->fail = why; t->fail_at = at; }
	return 0;
}

// ---- constants and code memory --------------------------------------------------
static const struct { uint64_t sign[2], mag[2]; double one[2], two52[2]; uint64_t float_bits[2]; uint32_t mxcsr_trunc, mxcsr_default; } constant_values = {
	{ 1ull << 63, 0 }, { ~(1ull << 63), ~0ull }, { 1, 0 }, { 0x1p52, 0 },
	{ ~0ull << 29, ~0ull }, 0x7f80, 0x1f80,
};
#define CONST(f) (constants + (g32)offsetof(__typeof__(constant_values), f))
static g32 constants;
static g32 arena, arena_end;

static g32 arena_reserve(uint32_t n)
{
	if (!constants) {
		constants = low_pages(4096, PROT_READ | PROT_WRITE | PROT_EXEC);
		if (!constants) return 0;
		memcpy(G2H(constants), &constant_values, sizeof constant_values);
	}
	if (arena_end - arena < n) {
		uint32_t len = ((n > 0x40000 ? n : 0x40000) + 0xfff) & ~0xfffu;
		arena = low_pages(len, PROT_READ | PROT_WRITE | PROT_EXEC);
		if (!arena) { arena_end = 0; return 0; }
		arena_end = arena + len;
	}
	return arena;
}

// Functions translated so far, so that calls between them skip the guard and
// float results need not travel through st0.
struct done { g32 fn, entry, inner, inner_xmm, inner_lazy; int extended;	/* 1: also at 64 bits, 2: exact */ uint8_t head[8]; };
static struct done *done;
static int ndone;

static const struct done *find_done(g32 fn, int extended)
{
	for (int i = ndone - 1; i >= 0; i--) {
		const struct done *d = &done[i];
		if (d->fn != fn || d->extended < extended) continue;
		const uint8_t *p = G2H(fn);
		int32_t rel;
		memcpy(&rel, p + 1, 4);
		if (!memcmp(p, d->head, sizeof d->head) ||
		    (p[0] == 0xe9 && fn + 5 + (uint32_t)rel == d->entry)) return d;
		return NULL;		// changed since, for example by another hook
	}
	return NULL;
}

// ---- decoding ----------------------------------------------------------------------

static uint32_t rd32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }

// bytes of ModRM + SIB + displacement
static int modrm_len(const uint8_t *p)
{
	int mod = p[0] >> 6, rm = p[0] & 7, n = 1;
	if (mod == 3) return 1;
	if (rm == 4) {
		n++;
		if (mod == 0 && (p[1] & 7) == 5) n += 4;
	}
	if (mod == 0 && rm == 5) n += 4;
	if (mod == 1) n += 1;
	if (mod == 2) n += 4;
	return n;
}

static const char *decode_x87(const uint8_t *p, struct insn *in)
{
	int op = p[0] & 7, m = p[1], reg = (m >> 3) & 7, i = m & 7;
	in->m = 1;
	in->len = (uint8_t)(1 + modrm_len(p + 1));
	in->i = (uint8_t)i;
	in->op = (uint8_t)reg;
	if (m < 0xc0) {
		static const uint8_t mtype[8] = { F32, 0, I32, 0, F64, 0, I16, 0 };
		if (!(op & 1)) {
			if (reg == 2 || reg == 3) return "fcom with memory";
			in->kind = K_AM;
			in->type = mtype[op];
			return NULL;
		}
		static const uint8_t ltype[8] = { 0, F32, 0, I32, 0, F64, 0, I16 };
		in->type = ltype[op];
		int isint = op == 3 || op == 7;
		switch (reg) {
		case 0: in->kind = isint ? K_LDI : K_LD; return NULL;
		case 1:
			if (op == 1) break;
			if (op == 5) in->type = I64;
			in->kind = K_STI; in->pop = 1; in->trunc = 1;
			return NULL;
		case 2: case 3:
			in->kind = isint ? K_STI : K_ST;
			in->pop = reg == 3;
			return NULL;
		case 5:
			if (op == 1) { in->kind = K_FLDCW; return NULL; }
			if (op == 3) { in->kind = K_LDT; return NULL; }
			if (op == 7) { in->kind = K_LDI; in->type = I64; return NULL; }
			break;
		case 7:
			if (op == 1) { in->kind = K_FNSTCW; return NULL; }
			if (op == 3) { in->kind = K_STT; in->pop = 1; return NULL; }
			if (op == 7) { in->kind = K_STI; in->type = I64; in->pop = 1; return NULL; }
			break;
		}
		return "unsupported x87 memory instruction";
	}
	switch (op) {
	case 0:
		if (reg == 2 || reg == 3) break;
		in->kind = K_AST0;
		return NULL;
	case 1:
		if (reg == 0) { in->kind = K_LDST; return NULL; }
		if (reg == 1) { in->kind = K_XCH; return NULL; }
		if (m == 0xd0) { in->kind = K_NOP; return NULL; }
		if (m == 0xe0) { in->kind = K_CHS; return NULL; }
		if (m == 0xe1) { in->kind = K_ABS; return NULL; }
		if (m == 0xe8) { in->kind = K_LDC; in->op = 1; return NULL; }
		if (m == 0xee) { in->kind = K_LDC; in->op = 0; return NULL; }
		if (m == 0xfa) { in->kind = K_SQRT; return NULL; }
		break;
	case 2: case 3:
		if (reg < 4) {
			// jcc that skips the move: the inverse condition
			static const uint8_t skip[2][4] = { { 0x73, 0x75, 0x77, 0x7b }, { 0x72, 0x74, 0x76, 0x7a } };
			in->kind = K_CMOV;
			in->op = skip[op - 2][reg];
			return NULL;
		}
		if (op == 3 && (reg == 5 || reg == 6)) { in->kind = K_COMI; return NULL; }
		break;
	case 4: case 6:
		if (reg == 2 || reg == 3) break;
		in->kind = K_ASTI;
		in->op = (uint8_t)(reg < 4 ? reg : reg ^ 1);	// normalized: st(i) = st(i) op st0
		in->pop = op == 6;
		return NULL;
	case 5:
		if (reg == 2 || reg == 3) { in->kind = K_STST; in->pop = reg == 3; return NULL; }
		break;
	case 7:
		if (reg == 5 || reg == 6) { in->kind = K_COMI; in->pop = 1; return NULL; }
		break;
	}
	return "unsupported x87 register instruction";
}

// Fills in one instruction at offset o. Returns an error or NULL.
static const char *decode(struct tr *t, uint32_t o)
{
	struct insn *in = &t->in[o];
	const uint8_t *s = t->code + o, *p = s;
	int opsz = 4, prefixes = 0, other = 0;
	in->kind = K_INT;
	in->call = -1;
	for (;; p++) {
		if (*p == 0x66) opsz = 2;
		else if (*p == 0xf0 || *p == 0xf2 || *p == 0xf3 || *p == 0x2e || *p == 0x3e || *p == 0x64 || *p == 0x65) other = 1;
		else break;
		if (++prefixes > 14) return "too many prefixes";
	}
	uint8_t b = *p++;
	int imm = 0, modrm = 0;
	if (b >= 0xd8 && b <= 0xdf) {
		if (prefixes) return "prefixed x87 instruction";
		return decode_x87(s, in);
	}
	if (b < 0x40) {
		int lo = b & 7;
		if (b == 0x0f) {
			b = *p++;
			if (b == 0x1f) { in->kind = K_NOP; modrm = 1; }
			else if (b >= 0x80 && b <= 0x8f) {
				if (prefixes) return "prefixed branch";
				in->kind = K_JCC; in->op = b & 15;
				in->len = 6; in->to = o + 6 + rd32(p);
				return NULL;
			}
			else if (b == 0x0b) in->kind = K_TRAP;
			else if ((b >= 0x40 && b <= 0x4f) || (b >= 0x90 && b <= 0x9f) || b == 0xa3 || b == 0xab ||
			         b == 0xb3 || b == 0xbb || b == 0xa5 || b == 0xad || b == 0xaf || b == 0xb0 || b == 0xb1 ||
			         b == 0xb6 || b == 0xb7 || (b >= 0xbc && b <= 0xbf) || b == 0xc0 || b == 0xc1) modrm = 1;
			else if (b == 0xba || b == 0xa4 || b == 0xac) { modrm = 1; imm = 1; }
			else if (b == 0xa2 || (b >= 0xc8 && b <= 0xcf)) ;
			else return "unsupported 0f instruction";
		}
		else if (lo < 4) modrm = 1;
		else if (lo == 4) imm = 1;
		else if (lo == 5) imm = opsz;
		else return "segment or BCD instruction";
	}
	else if (b < 0x60) ;
	else switch (b) {
	case 0x60: case 0x61: break;
	case 0x68: imm = opsz; break;
	case 0x69: modrm = 1; imm = opsz; break;
	case 0x6a: imm = 1; break;
	case 0x6b: modrm = 1; imm = 1; break;
	case 0x70 ... 0x7f:
		if (prefixes) return "prefixed branch";
		in->kind = K_JCC; in->op = b & 15;
		in->len = 2; in->to = o + 2 + (uint32_t)(int8_t)*p;
		return NULL;
	case 0x80: case 0x83: modrm = 1; imm = 1; break;
	case 0x81: modrm = 1; imm = opsz; break;
	case 0x84 ... 0x8b: case 0x8d: case 0x8f: modrm = 1; break;
	case 0x90: if (!other) in->kind = K_NOP; break;	// f3 90 is pause
	case 0x91 ... 0x99: case 0x9c: case 0x9d: case 0x9e: case 0x9f: break;
	case 0xa0 ... 0xa3: imm = 4; break;
	case 0xa4 ... 0xa7: case 0xaa ... 0xaf: break;
	case 0xa8: imm = 1; break;
	case 0xa9: imm = opsz; break;
	case 0xb0 ... 0xb7: imm = 1; break;
	case 0xb8 ... 0xbf: imm = opsz; break;
	case 0xc0: case 0xc1: modrm = 1; imm = 1; break;
	case 0xd0 ... 0xd3: modrm = 1; break;
	case 0xc6: modrm = 1; imm = 1; break;
	case 0xc7: modrm = 1; imm = opsz; break;
	case 0xc2: imm = 2; in->kind = K_RET; break;
	case 0xc3: in->kind = K_RET; break;
	case 0xc9: break;
	case 0xcc: in->kind = K_TRAP; break;
	case 0xe8: case 0xe9: {
		if (prefixes) return "prefixed branch";
		in->len = 5;
		in->to = o + 5 + rd32(p);
		in->kind = b == 0xe9 ? K_JMP : K_CALL;
		if (b == 0xe8) {
			const uint8_t *c = G2H(t->fn + in->to);
			if (in->to == o + 5) in->kind = K_PIC;
			else if (c[0] == 0x8b && (c[1] & 0xc7) == 4 && c[2] == 0x24 && c[3] == 0xc3) {
				in->kind = K_THUNK;
				in->i = (c[1] >> 3) & 7;
			}
		}
		return NULL;
	}
	case 0xeb:
		in->kind = K_JMP;
		in->len = 2; in->to = o + 2 + (uint32_t)(int8_t)*p;
		return prefixes ? "prefixed branch" : NULL;
	case 0xf6: modrm = 1; if (((*p >> 3) & 7) < 2) imm = 1; break;
	case 0xf7: modrm = 1; if (((*p >> 3) & 7) < 2) imm = opsz; break;
	case 0xf8: case 0xf9: case 0xfc: case 0xfd: break;
	case 0xfe: modrm = 1; break;
	case 0xff: {
		int reg = (*p >> 3) & 7;
		modrm = 1;
		if (reg == 2) in->kind = K_ICALL;
		else if (reg == 4) in->kind = K_IJMP;
		else if (reg == 3 || reg == 5 || reg == 7) return "far transfer";
		break;
	}
	default: return "unsupported instruction";
	}
	if (modrm) {
		in->m = (uint8_t)(p - s);
		p += modrm_len(p);
	}
	in->len = (uint8_t)(p - s + imm);
	return NULL;
}

static uint32_t before(struct tr *t, uint32_t o)	// the decoded instruction in front, or ~0
{
	for (uint32_t k = 1; k < 16 && k <= o; k++)
		if (t->in[o - k].reached && t->in[o - k].len == k) return o - k;
	return ~0u;
}

// The targets of a compiler's switch: cmp $n,idx; (x87); ja; ... mov table(pic,idx,4),r;
// add pic,r; jmp *r, with offsets from the PIC base in the table.
static void jump_table(struct tr *t, uint32_t o)
{
	const uint8_t *s = t->code + o, *m = NULL;
	if (s[1] < 0xe0) return;
	int r = s[1] & 7;
	uint32_t k = o, pic = 0;
	for (int i = 0; i < 16 && !m; i++) {
		k = before(t, k);
		if (k == ~0u) return;
		const uint8_t *q = t->code + k;
		if ((q[0] == 0x8b || q[0] == 0x03) && (q[1] & 0xc7) == 0x84 && (q[1] >> 3 & 7) == r && q[2] >> 6 == 2) m = q + 1;
	}
	if (!m) return;
	for (uint32_t i = 0; i < t->size; i++) {
		if (!t->in[i].reached || t->in[i].kind != K_PIC) continue;
		if (pic) return;
		pic = t->fn + i + 5;
	}
	if (!pic) return;
	int idx = m[1] >> 3 & 7, count = 0;
	for (int i = 0; i < 24 && k && !count; i++) {	// by address: the check may be in another block
		while (k && !t->in[--k].reached) ;
		const uint8_t *q = t->code + k;
		if (q[0] != 0x83 || q[1] != (0xf8 | idx)) continue;
		const struct insn *check = &t->in[k + 3];
		while (check->reached && check->kind >= K_X87 && check->kind != K_COMI) check += check->len;	// these leave the flags alone
		if (!check->reached || check->kind != K_JCC || check->op < 6 || check->op > 7) return;	// ja, jbe
		count = q[2] + 1;
	}
	const uint32_t table = pic + rd32(m + 2);
	if (!count || count > 128 || t->ntargets + count > MAXTARGETS) return;
	for (int i = 0; i < count; i++) if (pic + rd32(G2H(table + 4 * (uint32_t)i)) - t->fn >= t->size) return;
	for (int i = 0; i < count; i++)
		t->targets[t->ntargets++] = (struct target){ o, pic + rd32(G2H(table + 4 * (uint32_t)i)) - t->fn };
	t->in[o].known = 1;
}

// Decode everything reachable. An undecodable instruction only matters if
// control can get there: often it is padding after a call that never returns.
static int decode_all(struct tr *t)
{
	uint32_t *work = malloc((t->size + MAXTARGETS + 2) * sizeof *work);
	uint32_t n = 0;
	if (!work) return bad(t, "out of memory", 0);
	work[n++] = 0;
	for (int i = 0; i < t->nroots && i < MAXTARGETS; i++) work[n++] = t->roots[i];
	while (n) {
		for (uint32_t o = work[--n]; !t->in[o].reached;) {
			struct insn *in = &t->in[o];
			in->reached = 1;
			const char *why = o >= t->size ? "runs past the end of the function" : decode(t, o);
			if (!why && o + in->len > t->size) why = "instruction crosses the end of the function";
			if (!why && (in->kind == K_CALL || in->kind == K_ICALL)) {
				if (t->ncalls == MAXCALLS) why = "too many calls";
				else {
					in->call = (int16_t)t->ncalls;
					t->calls[t->ncalls++] = (struct call){ .at = o };
				}
			}
			if (why) {
				in->kind = K_BAD; in->call = -1; in->len = 0;
				t->why[o] = why;
				break;
			}
			if ((in->kind == K_JCC || in->kind == K_JMP) && in->to < t->size && !t->in[in->to].reached)
				work[n++] = in->to;
			if (in->kind == K_IJMP) {
				int first = t->ntargets;
				jump_table(t, o);
				for (int i = first; i < t->ntargets; i++) work[n++] = t->targets[i].to;
			}
			if (in->kind == K_JMP || in->kind == K_RET || in->kind == K_IJMP || in->kind == K_TRAP) break;
			o += in->len;
		}
	}
	free(work);
	return 1;
}

// With the reachable instructions known: find branch targets, check the layout.
static int check_layout(struct tr *t)
{
	uint32_t end = 0;
	t->in[0].target = 1;
	for (int i = 0; i < t->nroots; i++) t->in[t->roots[i]].target = 1;
	for (int i = 0; i < t->ntargets; i++) {
		if (!t->in[t->targets[i].at].reached) continue;
		t->in[t->targets[i].to].target = 1;
		if (t->targets[i].to && t->targets[i].to < 5) return bad(t, "branch into the first 5 bytes", t->targets[i].at);
	}
	for (uint32_t o = 0; o < t->size; o++) {
		const struct insn *in = &t->in[o];
		if (!in->reached) continue;
		if (o < end) return bad(t, "overlapping instructions", o);
		end = o + in->len;
		if ((in->kind == K_JCC || in->kind == K_JMP) && in->to < t->size) {
			t->in[in->to].target = 1;
			if (in->to && in->to < 5) return bad(t, "branch into the first 5 bytes", o);
		}
	}
	return 1;
}

// ---- x87 stack depth ----------------------------------------------------------------

// Stack entries an instruction needs, and the change in depth.
static void depth_effect(const struct insn *in, int *need, int *delta)
{
	*need = 0; *delta = 0;
	switch (in->kind) {
	case K_LD: case K_LDI: case K_LDT: case K_LDC: *delta = 1; break;
	case K_LDST: *need = in->i + 1; *delta = 1; break;
	case K_ST: case K_STI: case K_STT: *need = 1; *delta = -in->pop; break;
	case K_STST: case K_ASTI: case K_COMI: *need = in->i + 1; *delta = -in->pop; break;
	case K_AST0: case K_XCH: case K_CMOV: *need = in->i + 1; break;
	case K_AM: case K_CHS: case K_ABS: case K_SQRT: *need = 1; break;
	}
}

// Whether a call returned a float shows in what the code after it does with
// the stack: up to the next call or return every path must work out. If only
// "nothing" or only "a float" does, that is the answer. If neither does, the
// call never returns (what follows belongs to another path), and it is sent
// back to the original code in case it does. If both do, the value can only be
// this function's own result, and leaving st0 alone is right either way.

// Why an instruction cannot run at depth d, or NULL.
static const char *depth_error(struct tr *t, uint32_t o, int d)
{
	const struct insn *in = &t->in[o];
	int need, delta;
	if (in->kind == K_BAD) return t->why[o];
	depth_effect(in, &need, &delta);
	if (d < need) return "x87 stack underflow";
	if (d + delta > 8) return "x87 stack overflow";
	if (d && (in->call >= 0 || (in->kind == K_IJMP && !in->known))) return "x87 stack not empty at a call";
	if (d && (in->kind == K_JMP || in->kind == K_JCC) && in->to >= t->size) return "x87 stack not empty at an exit";
	if (d > 1 && in->kind == K_RET) return "x87 stack not empty at a return";
	return NULL;
}

// Where control goes next inside the function. Calls are the caller's business.
static int successors(struct tr *t, uint32_t o, uint32_t *next)
{
	const struct insn *in = &t->in[o];
	int k = 0;
	if ((in->kind == K_JCC || in->kind == K_JMP) && in->to < t->size) next[k++] = in->to;
	if (in->kind == K_IJMP) for (int i = 0; i < t->ntargets; i++) if (t->targets[i].at == o) next[k++] = t->targets[i].to;
	if (in->kind != K_JMP && in->kind != K_RET && in->kind != K_IJMP && in->kind != K_TRAP) next[k++] = o + in->len;
	return k;
}

struct walk { uint32_t *work; int8_t *depth; int16_t *origin; };

static int feasible(struct tr *t, struct walk *w, uint32_t from, int d)
{
	uint32_t n = 0, next[MAXTARGETS + 2];
	memset(w->depth, -1, t->size + 32);
	w->work[n++] = from;
	w->depth[from] = (int8_t)d;
	while (n) {
		uint32_t o = w->work[--n];
		const struct insn *in = &t->in[o];
		int need, delta;
		d = w->depth[o];
		if (depth_error(t, o, d)) return 0;
		if (in->call >= 0) continue;
		depth_effect(in, &need, &delta);
		d += delta;
		for (int k = successors(t, o, next); k--;) {
			uint32_t s = next[k];
			if (w->depth[s] < 0) { w->depth[s] = (int8_t)d; w->work[n++] = s; }
			else if (w->depth[s] != d) return 0;
		}
	}
	return 1;
}

static int propagate(struct tr *t, struct walk *w)
{
	uint32_t n = 0, next[MAXTARGETS + 2];
	memset(w->depth, -1, t->size + 32);
	w->work[n++] = 0;
	w->depth[0] = 0;
	w->origin[0] = -1;
	for (int i = 0; i < t->nroots; i++) w->work[n++] = t->roots[i], w->depth[t->roots[i]] = 0, w->origin[t->roots[i]] = -1;
	while (n) {
		uint32_t o = w->work[--n];
		const struct insn *in = &t->in[o];
		int need, delta, d = w->depth[o], from = w->origin[o];
		const char *why = depth_error(t, o, d);
		if (why) return bad(t, why, o);
		depth_effect(in, &need, &delta);
		d += delta;
		if (in->call >= 0) {
			from = in->call;
			d = t->calls[from].ret;
			if (d == 2) continue;
		}
		for (int k = successors(t, o, next); k--;) {
			uint32_t s = next[k];
			if (w->depth[s] < 0) {
				w->depth[s] = (int8_t)d; w->origin[s] = (int16_t)from;
				w->work[n++] = s;
				continue;
			}
			if (w->depth[s] == d) continue;
			// A join where a call's result was a free choice, or where code
			// that is never reached runs into live code.
			int a = from, b = w->origin[s];
			if (b >= 0 && (a < 0 || (!t->calls[a].open && t->calls[b].open))) a = b;
			if (a < 0) return bad(t, "x87 stack depths differ at a join", s);
			struct call *c = &t->calls[a];
			c->ret = c->open ? 1 : 2;
			c->open = 0;
			return 2;
		}
	}
	return 1;
}

static int solve_depth(struct tr *t)
{
	struct walk w = {
		.work = malloc((t->size + 32) * sizeof *w.work),
		.depth = malloc(t->size + 32),
		.origin = malloc((t->size + 32) * sizeof *w.origin),
	};
	int ok = w.work && w.depth && w.origin;
	if (!ok) bad(t, "out of memory", 0);
	else {
		for (int i = 0; i < t->ncalls; i++) {
			struct call *c = &t->calls[i];
			uint32_t after = c->at + t->in[c->at].len;
			int none = feasible(t, &w, after, 0), one = feasible(t, &w, after, 1);
			c->ret = none ? 0 : one ? 1 : 2;
			c->open = none && one;
		}
		while ((ok = propagate(t, &w)) == 2) ;
	}
	if (ok) for (uint32_t o = 0; o < t->size; o++) {
		if (w.depth[o] < 0) t->in[o].reached = 0;
		else t->in[o].depth = (uint8_t)w.depth[o];
	}
	free(w.work); free(w.depth); free(w.origin);
	return ok;
}

// ---- control word ----------------------------------------------------------------------
// Compilers truncate with: fnstcw a; build a|0xc00 in b; fldcw b; fistp; fldcw a.
// Follow the values through registers and stack slots within a basic block.
// The loads then disappear and the fistp becomes a truncating conversion. The
// constant clang uses (0xc7f) also selects 24-bit precision; arithmetic that
// it schedules in between needs both, so there MXCSR changes too.
enum { V_UNKNOWN, V_DEFAULT, V_TRUNC, V_TRUNC24 };

struct cwslot { uint8_t key[8], len, val; };
struct cwstate { uint8_t reg[8]; struct cwslot slot[4]; int next, trunc; struct insn *load; };

static struct cwslot *cw_find(struct cwstate *w, const uint8_t *m)
{
	uint8_t key[8] = { 0 }, n = (uint8_t)modrm_len(m);
	memcpy(key, m, n);
	key[0] &= 0xc7;
	for (int i = 0; i < 4; i++)
		if (w->slot[i].len == n && !memcmp(key, w->slot[i].key, 8)) return &w->slot[i];
	return NULL;
}

static void cw_store(struct cwstate *w, const uint8_t *m, uint8_t val)
{
	struct cwslot *s = cw_find(w, m);
	if (!s) {
		if (val == V_UNKNOWN) return;
		s = &w->slot[w->next++ & 3];
		memset(s, 0, sizeof *s);
		s->len = (uint8_t)modrm_len(m);
		memcpy(s->key, m, s->len);
		s->key[0] &= 0xc7;
	}
	s->val = val;
}

// Only frame slots are followed: nothing else in the block can alias them.
static int frame_slot(const uint8_t *m)
{
	int mod = m[0] >> 6, rm = m[0] & 7;
	return mod != 3 && ((rm == 5 && mod) || (rm == 4 && m[1] == 0x24));
}

static uint8_t cw_value(uint32_t v)
{
	return (v & 0xf3f) == 0xc3f ? V_TRUNC24 : (v & 0xf3f) == 0xe3f ? V_TRUNC : V_UNKNOWN;
}

static void cw_integer(struct cwstate *w, const uint8_t *s, const struct insn *in)
{
	const uint8_t *p = s;
	if (*p == 0x66) p++;
	int reg = in->m ? (s[in->m] >> 3) & 7 : 0, rm = in->m ? s[in->m] & 7 : 0;
	int mem = in->m && s[in->m] < 0xc0;
	const uint8_t *m = s + in->m;
	if (p[0] == 0x8b || (p[0] == 0x0f && p[1] == 0xb7)) {
		struct cwslot *slot = mem ? cw_find(w, m) : NULL;
		w->reg[reg] = mem ? (slot ? slot->val : V_UNKNOWN) : w->reg[rm];
	} else if (p[0] == 0x89) {
		if (mem) cw_store(w, m, frame_slot(m) ? w->reg[reg] : V_UNKNOWN);
		else w->reg[rm] = w->reg[reg];
	} else if (p[0] == 0xc7) {
		uint32_t v = 0;
		memcpy(&v, s + in->len - 2 - 2 * (p == s), 2);
		if (mem) cw_store(w, m, frame_slot(m) ? cw_value(v) : V_UNKNOWN);
		else w->reg[rm] = cw_value(v);
	} else if (p[0] == 0x80 && p[1] == 0xcc && p[2] == 0x0c) {	// or $0xc,%ah
		w->reg[0] = w->reg[0] == V_DEFAULT ? V_TRUNC : V_UNKNOWN;
	} else if (p[0] == 0x0d && p[1] == 0 && p[2] == 0x0c) {		// or $0xc00,%eax
		w->reg[0] = w->reg[0] == V_DEFAULT ? V_TRUNC : V_UNKNOWN;
	} else if (p[0] == 0x81 && (p[1] & 0xf8) == 0xc8 && p[2] == 0 && p[3] == 0x0c) {
		w->reg[rm] = w->reg[rm] == V_DEFAULT ? V_TRUNC : V_UNKNOWN;
	} else {
		memset(w->reg, 0, sizeof w->reg);
		int stack = (p[0] >= 0x50 && p[0] <= 0x5f) || p[0] == 0x68 || p[0] == 0x6a || p[0] == 0xc9 ||
		            p[0] == 0x60 || p[0] == 0x61 || p[0] == 0x9c || p[0] == 0x9d || p[0] == 0xff || p[0] == 0x8f ||
		            (in->m && (rm == 4 || rm == 5 || reg == 4 || reg == 5) && !mem) ||
		            (p[0] == 0x8d && (reg == 4 || reg == 5));
		if (stack || in->kind != K_INT) memset(w->slot, 0, sizeof w->slot);
		else if (mem && p[0] != 0x8d) {
			// may edit part of a slot, like orb $0xc on its high byte
			if (frame_slot(m)) memset(w->slot, 0, sizeof w->slot);
		}
	}
	// a write to esp or ebp moves the slots
	if (!mem && in->m && (p[0] == 0x89 || p[0] == 0xc7) && (rm == 4 || rm == 5)) memset(w->slot, 0, sizeof w->slot);
	if ((p[0] == 0x8b || p[0] == 0x0f) && (reg == 4 || reg == 5)) memset(w->slot, 0, sizeof w->slot);
}

// An 80-bit load is exact in a double only if it reloads a value this function
// spilled: that came from an xmm register.
static int check_reloads(struct tr *t)
{
	for (uint32_t o = 0; o < t->size; o++) {
		const struct insn *in = &t->in[o];
		if (!in->reached || in->kind != K_LDT) continue;
		const uint8_t *m = t->code + o + 1;
		int n = modrm_len(m), spilled = 0;
		if (frame_slot(m)) for (uint32_t k = 0; k < t->size && !spilled; k++) {
			const uint8_t *q = t->code + k + 1;
			spilled = t->in[k].reached && t->in[k].kind == K_STT && modrm_len(q) == n &&
			          (q[0] & 0xc7) == (m[0] & 0xc7) && !memcmp(q + 1, m + 1, (size_t)n - 1);
		}
		if (!spilled) return bad(t, "80-bit load that is not a reload", o);
	}
	return 1;
}

static int track_cw(struct tr *t)
{
	struct cwstate w = { 0 };
	uint32_t expect = 0;
	for (uint32_t o = 0; o < t->size; o++) {
		struct insn *in = &t->in[o];
		if (!in->reached) continue;
		if (o != expect || in->target) {
			if (w.trunc) return bad(t, "control word changed across a branch", o);
			memset(&w, 0, sizeof w);
		}
		expect = o + in->len;
		const uint8_t *s = t->code + o;
		if (w.trunc) switch (in->kind) {
		case K_INT: case K_NOP: case K_FLDCW: case K_STI: case K_XCH: case K_LDST: case K_LDC:
		case K_LD: case K_LDI: case K_CHS: case K_ABS: case K_STST: case K_COMI: case K_CMOV: break;
		case K_ST: if (in->type == F64) { in->trunc = 1; break; }	// x87exact.h must know
			__attribute__((fallthrough));
		case K_AM: case K_AST0: case K_ASTI: case K_SQRT:
			in->round = w.trunc == V_TRUNC24 ? 2 : 1;
			w.load->mxcsr = 1;
			break;
		default: return bad(t, "control word changed at a call, branch or 80-bit access", o);
		}
		switch (in->kind) {
		case K_FNSTCW:
			cw_store(&w, s + 1, V_DEFAULT);
			break;
		case K_FLDCW: {
			struct cwslot *slot = cw_find(&w, s + 1);
			if (!slot || !slot->val) return bad(t, "fldcw of an unknown value", o);
			if (w.trunc && w.load->mxcsr) in->mxcsr = 2;
			w.trunc = slot->val == V_DEFAULT ? 0 : slot->val;
			if (w.trunc && in->mxcsr) return bad(t, "control word changed twice", o);
			w.load = in;
			break;
		}
		case K_STI: if (w.trunc) in->trunc = 1;
			__attribute__((fallthrough));
		case K_ST: case K_STT: cw_store(&w, s + 1, V_UNKNOWN); break;
		case K_INT: case K_CALL: case K_ICALL: case K_PIC: case K_THUNK: cw_integer(&w, s, in); break;
		}
	}
	return w.trunc ? bad(t, "control word changed at the end", 0) : 1;
}

// ---- emission ----------------------------------------------------------------------------

static void b1(struct tr *t, int v) { if (t->p < t->end) *t->p = (uint8_t)v; t->p++; }
static void bn(struct tr *t, const void *v, int n) { for (int i = 0; i < n; i++) b1(t, ((const uint8_t *)v)[i]); }
static void b4(struct tr *t, uint32_t v) { bn(t, &v, 4); }
#define B(...) bn(t, (const uint8_t[]){ __VA_ARGS__ }, sizeof((const uint8_t[]){ __VA_ARGS__ }))

static void rel(struct tr *t, g32 to) { b4(t, to - (H2G(t->p) + 4)); }

// SSE register-register: prefix (0 for none), opcode, destination, source
static void rr(struct tr *t, int prefix, int op, int d, int s)
{
	if (prefix) b1(t, prefix);
	B(0x0f, op, 0xc0 | d << 3 | s);
}
// SSE with an absolute address
static void ra(struct tr *t, int prefix, int op, int d, g32 at)
{
	if (prefix) b1(t, prefix);
	B(0x0f, op, d << 3 | 5);
	b4(t, at);
}
// the memory operand of a guest instruction, with another reg field; bias
// allows for bytes pushed since when the base is esp
static void operand(struct tr *t, const uint8_t *m, int reg, int bias)
{
	int n = modrm_len(m);
	if (!bias || (m[0] & 7) != 4 || (m[1] & 7) != 4) {
		b1(t, (m[0] & 0xc7) | reg << 3);
		bn(t, m + 1, n - 1);
		return;
	}
	int32_t disp = m[0] >> 6 == 1 ? (int8_t)m[2] : m[0] >> 6 == 2 ? (int32_t)rd32(m + 2) : 0;
	B(0x84 | reg << 3, m[1]);
	b4(t, (uint32_t)(disp + bias));
}
static void rm(struct tr *t, int prefix, int op, int reg, const uint8_t *m)
{
	if (prefix) b1(t, prefix);
	B(0x0f, op);
	operand(t, m, reg, 0);
}
static void mov(struct tr *t, int d, int s) { if (d != s) rr(t, 0, 0x28, d, s); }	// movaps
#define PUSH8 B(0x8d, 0x64, 0x24, 0xf8)		// lea -8(%esp),%esp: keeps the flags
#define POP8  B(0x8d, 0x64, 0x24, 0x08)
static void movsd_to_stack(struct tr *t, int x) { B(0xf2, 0x0f, 0x11, 0x04 | x << 3, 0x24); }
static void movsd_from_stack(struct tr *t, int x) { B(0xf2, 0x0f, 0x10, 0x04 | x << 3, 0x24); }

static int scratch(struct tr *t, unsigned also)
{
	unsigned used = also;
	for (int i = 0; i < t->cur.n; i++) used |= 1u << t->cur.r[i];
	for (int r = 0; r < 8; r++) if (!(used >> r & 1)) return r;
	bad(t, "out of xmm registers", 0);
	return 0;
}
static void push(struct tr *t, int r)
{
	if (t->cur.n == 8) { bad(t, "out of xmm registers", 0); return; }
	memmove(t->cur.r + 1, t->cur.r, (size_t)t->cur.n);
	t->cur.r[0] = (int8_t)r;
	t->cur.n++;
}
static int pop(struct tr *t)
{
	int r = t->cur.r[0];
	t->cur.n--;
	memmove(t->cur.r, t->cur.r + 1, (size_t)t->cur.n);
	return r;
}

// Arithmetic uses the packed forms: under Rosetta the scalar ones cost an
// extra insert to preserve the upper half, which nothing here reads.
static void load(struct tr *t, int type, int x, const uint8_t *m)
{
	switch (type) {
	case F32: rm(t, 0xf3, 0x10, x, m); rr(t, 0, 0x5a, x, x); break;		// movss; cvtps2pd
	case F64: rm(t, 0xf2, 0x10, x, m); break;				// movsd
	case I32: rm(t, 0x66, 0x6e, x, m); rr(t, 0xf3, 0xe6, x, x); break;	// movd; cvtdq2pd
	case I16:
		rr(t, 0x66, 0xef, x, x);					// pxor
		rm(t, 0x66, 0xc4, x, m); b1(t, 1);				// pinsrw $1
		B(0x66, 0x0f, 0x72, 0xe0 | x, 16);				// psrad $16
		rr(t, 0xf3, 0xe6, x, x);
		break;
	}
}

static const uint8_t arith_op[8] = { [ADD] = 0x58, [MUL] = 0x59, [SUB] = 0x5c, [SUBR] = 0x5c, [DIV] = 0x5e, [DIVR] = 0x5e };

// st(k) = st(k) op x, or x op st(k) if reversed; xfree: x may be overwritten
static void arith(struct tr *t, int op, int k, int x, int xfree)
{
	int a = t->cur.r[k];
	if (op != SUBR && op != DIVR) { rr(t, 0x66, arith_op[op], a, x); return; }
	if (!xfree) {
		int c = scratch(t, 1u << x);
		mov(t, c, x);
		x = c;
	}
	rr(t, 0x66, arith_op[op], x, a);
	t->cur.r[k] = (int8_t)x;
}

// Is the high half of the 8-byte integer at this frame slot known to be zero?
// (unsigned 32-bit to float: movl $0, hi; fildll)
static int high_zero(struct tr *t, uint32_t o)
{
	const uint8_t *m = t->code + o + 1;
	if (!frame_slot(m)) return 0;
	int esp = (m[0] & 7) == 4, mod = m[0] >> 6;
	int32_t disp = mod == 1 ? (int8_t)m[1 + esp] : mod == 2 ? (int32_t)rd32(m + 1 + esp) : 0;
	uint32_t start = o;
	while (start && !(t->in[start].reached && t->in[start].target)) start--;
	int zero = 0;
	uint32_t next;
	for (uint32_t k = start; k < o; k = next) {
		const struct insn *in = &t->in[k];
		if (!in->reached) return 0;
		next = k + in->len;
		const uint8_t *s = t->code + k;
		if (in->kind >= K_X87 && in->kind != K_ST && in->kind != K_STI && in->kind != K_STT) continue;
		if (in->kind == K_INT && !in->m) { zero = 0; continue; }		// push, string store...
		if (in->kind != K_INT && in->kind < K_X87) { if (in->kind != K_NOP) zero = 0; continue; }
		const uint8_t *q = s + in->m;
		if (*q >= 0xc0) { if ((*q & 7) == 4 || (*q & 0x38) == 0x20) zero = 0; continue; }
		if (*s == 0x8b || *s == 0x8d || *s == 0x85 || *s == 0x3b || *s == 0x39) continue;	// no store
		if (!frame_slot(q) || ((q[0] & 7) == 4) != esp) { zero = 0; continue; }
		int qmod = q[0] >> 6;
		int32_t d = qmod == 1 ? (int8_t)q[1 + esp] : qmod == 2 ? (int32_t)rd32(q + 1 + esp) : 0;
		if (*s == 0xc7 && d == disp + 4) zero = rd32(s + in->len - 4) == 0;
		else if (d > disp - 8 && d < disp + 8 && d != disp) zero = 0;
		else if (d == disp && *s != 0x89 && *s != 0xc7) zero = 0;
	}
	return zero;
}

static void emit_x87(struct tr *t, uint32_t o)
{
	const struct insn *in = &t->in[o];
	const uint8_t *s = t->code + o, *m = s + 1;
	struct map *c = &t->cur;
	int x, top = c->n ? c->r[0] : 0;
	switch (in->kind) {
	case K_LD:
		x = scratch(t, 0); load(t, in->type, x, m); push(t, x);
		break;
	case K_LDI:
		x = scratch(t, 0);
		if (in->type == I64) {
			// exact only below 2^53; other values need the 64-bit x87 register
			if (!high_zero(t, o)) { bad(t, "64-bit integer load", o); break; }
			rm(t, 0x66, 0x6e, x, m);			// movd: zero-extends
			ra(t, 0x66, 0x56, x, CONST(two52));		// orpd
			ra(t, 0xf2, 0x5c, x, CONST(two52));		// subsd
		} else load(t, in->type, x, m);
		push(t, x);
		break;
	case K_LDC:
		x = scratch(t, 0);
		if (in->op) ra(t, 0xf2, 0x10, x, CONST(one));
		else rr(t, 0, 0x57, x, x);				// xorps
		push(t, x);
		break;
	case K_LDST:
		x = scratch(t, 0); mov(t, x, c->r[in->i]); push(t, x);
		break;
	case K_LDT:
		x = scratch(t, 0);
		b1(t, s[0]); operand(t, m, 5, 0);
		PUSH8; B(0xdd, 0x1c, 0x24);				// fstpl (%esp)
		movsd_from_stack(t, x); POP8;
		push(t, x);
		break;
	case K_STT:	// the 10-byte slot serves as the 8-byte temporary
		rm(t, 0xf2, 0x11, top, m);
		b1(t, 0xdd); operand(t, m, 0, 0);
		b1(t, 0xdb); operand(t, m, 7, 0);
		pop(t);
		break;
	case K_ST:
		if (in->type == F64) rm(t, 0xf2, 0x11, top, m);
		else {
			x = in->pop ? top : scratch(t, 0);
			rr(t, 0x66, 0x5a, x, top);			// cvtpd2ps
			rm(t, 0xf3, 0x11, x, m);
		}
		if (in->pop) pop(t);
		break;
	case K_STI:
		if (in->type == I32) {
			x = in->pop ? top : scratch(t, 0);
			if (in->trunc) rr(t, 0x66, 0xe6, x, top);	// cvttpd2dq
			else rr(t, 0xf2, 0xe6, x, top);			// cvtpd2dq
			rm(t, 0x66, 0x7e, x, m);			// movd
		} else {
			// out-of-range results of the other widths: let x87 do it;
			// fisttp truncates whatever the control word says
			if (in->type == I16 && in->trunc && !in->pop) { bad(t, "truncating fist without pop", o); break; }
			PUSH8; movsd_to_stack(t, top);
			B(0xdd, 0x04, 0x24);
			if (in->trunc) { b1(t, in->type == I16 ? 0xdf : 0xdd); operand(t, m, 1, 8); }
			else if (in->type == I16) { b1(t, 0xdf); operand(t, m, 3, 8); }
			else { b1(t, 0xdf); operand(t, m, 7, 8); }
			POP8;
		}
		if (in->pop) pop(t);
		break;
	case K_STST:
		if (in->pop) {
			if (in->i) c->r[in->i] = (int8_t)top;
			pop(t);
		} else mov(t, c->r[in->i], top);
		break;
	case K_AM:
		x = scratch(t, 0);
		load(t, in->type, x, m);
		arith(t, in->op, 0, x, 1);
		break;
	case K_AST0:
		arith(t, in->op, 0, c->r[in->i], 0);
		break;
	case K_ASTI:
		if (in->pop && !in->i) { bad(t, "arithmetic into the popped register", o); break; }
		arith(t, in->op, in->i, top, in->pop);
		if (in->pop) pop(t);
		break;
	case K_XCH:
		c->r[0] = c->r[in->i];
		c->r[in->i] = (int8_t)top;
		break;
	case K_CHS: ra(t, 0x66, 0x57, top, CONST(sign)); break;		// xorpd
	case K_ABS: ra(t, 0x66, 0x54, top, CONST(mag)); break;		// andpd
	case K_SQRT: rr(t, 0x66, 0x51, top, top); break;
	case K_COMI:
		rr(t, 0x66, 0x2e, top, c->r[in->i]);			// ucomisd
		if (in->pop) pop(t);
		break;
	case K_CMOV:
		B(in->op, 3);
		rr(t, 0, 0x28, top, c->r[in->i]);
		break;
	case K_FLDCW:
		if (in->mxcsr) {					// ldmxcsr
			B(0x0f, 0xae, 0x15);
			b4(t, in->mxcsr == 1 ? CONST(mxcsr_trunc) : CONST(mxcsr_default));
		}
		break;
	case K_FNSTCW: bn(t, s, in->len); break;
	}
	if (in->round == 2 && in->kind != K_ST) {	// the exact result cut to 53 bits, cut to 24
		int at = in->kind == K_ASTI ? in->i - in->pop : 0;
		if (!t->fail) ra(t, 0x66, 0x54, c->r[at], CONST(float_bits));
	}
}

// Move values so that st(i) is where `to` has it.
static void shuffle(struct tr *t, const struct map *from, const struct map *to)
{
	int8_t src[8];			// src[d]: register whose value belongs in d
	memset(src, -1, sizeof src);
	for (int i = 0; i < from->n; i++) src[to->r[i]] = from->r[i];
	for (;;) {
		int moved = 0, pending = -1;
		for (int d = 0; d < 8; d++) {
			if (src[d] < 0 || src[d] == d) continue;
			int needed = 0;
			for (int e = 0; e < 8; e++) if (e != d && src[e] == d) needed = 1;
			if (needed) { pending = d; continue; }
			mov(t, d, src[d]);
			src[d] = -1;
			moved = 1;
		}
		if (moved) continue;
		if (pending < 0) return;
		int a = pending, b = src[a];	// only cycles are left: swap, then a is done
		rr(t, 0, 0x57, a, b); rr(t, 0, 0x57, b, a); rr(t, 0, 0x57, a, b);	// xorps
		src[a] = -1;
		for (int e = 0; e < 8; e++) if (src[e] == a) src[e] = (int8_t)b;
	}
}

static int same_map(const struct map *a, const struct map *b)
{
	return a->n == b->n && !memcmp(a->r, b->r, (size_t)a->n);
}

// Emit the rel32 of a branch to instruction `to` with the current registers.
static void branch(struct tr *t, uint32_t to)
{
	struct map *m = &t->maps[to];
	if (m->n < 0) *m = t->cur;
	if (same_map(m, &t->cur)) t->fix[t->nfix++] = (struct fix){ H2G(t->p), to };
	else t->edge[t->nedge++] = (struct edge){ H2G(t->p), to, t->cur };
	b4(t, 0);
}

static void patch_rel(g32 at, g32 to) { uint32_t v = to - (at + 4); memcpy(G2H(at), &v, 4); }

static void st0_to_xmm(struct tr *t, int x)
{
	PUSH8; B(0xdd, 0x1c, 0x24);
	movsd_from_stack(t, x); POP8;
}

static void emit_pic(struct tr *t, uint32_t o)	// push the original return address
{
	b1(t, 0x68); b4(t, t->fn + o + 5);
}

static void emit_call(struct tr *t, uint32_t o)
{
	const struct insn *in = &t->in[o];
	const struct call *call = &t->calls[in->call];
	int in_xmm = 0;
	if (in->kind == K_ICALL) bn(t, t->code + o, in->len);
	else {
		g32 to = t->fn + in->to;
		if (to == t->fn) {			// recursion: the control word has been checked
			in_xmm = t->xmmret && call->ret == 1;
			to = in_xmm ? t->inner_xmm : t->inner;
		}
		else {
			const struct done *d = find_done(to, t->extended);
			if (d) {
				in_xmm = call->ret == 1 && d->inner_xmm;
				to = in_xmm ? d->inner_xmm : d->inner;
			}
		}
		b1(t, 0xe8); rel(t, to);
	}
	if (call->ret == 1) {
		if (!in_xmm) st0_to_xmm(t, 0);
		push(t, 0);
	}
	if (call->ret == 2) { b1(t, 0xe9); rel(t, t->fn + o + in->len); }
}

// jmp *r with known targets: r holds an original address, so index a table that
// maps every offset in the function to its translation.
static void emit_switch(struct tr *t, uint32_t o)
{
	if (!t->in[o].known) { bn(t, t->code + o, t->in[o].len); return; }
	B(0xff, 0x24, 0x85 | (t->code[o + 1] & 7) << 3);	// jmp *disp(,r,4)
	t->sw[t->nsw++] = (struct edge){ H2G(t->p), o, t->cur };
	b4(t, 0);
	for (int i = 0; i < t->ntargets; i++) {
		struct map *m = &t->maps[t->targets[i].to];
		if (t->targets[i].at == o && m->n < 0) *m = t->cur;
	}
}

static void emit_table(struct tr *t, const struct edge *sw)
{
	g32 to[MAXTARGETS] = { 0 }, trap = H2G(t->p);
	b1(t, 0xcc);
	for (int i = 0; i < t->ntargets; i++) {
		if (t->targets[i].at != sw->to) continue;
		const struct map *m = &t->maps[t->targets[i].to];
		to[i] = t->where[t->targets[i].to];
		if (same_map(m, &sw->from)) continue;
		g32 at = H2G(t->p);
		shuffle(t, &sw->from, m);
		b1(t, 0xe9); rel(t, to[i]);
		to[i] = at;
	}
	while (H2G(t->p) & 3) b1(t, 0xcc);
	uint32_t disp = H2G(t->p) - 4 * t->fn;
	memcpy(G2H(sw->at), &disp, 4);
	for (uint32_t o = 0; o < t->size; o++) {
		// With an empty stack the original code can take any other target.
		g32 entry = sw->from.n ? trap : t->fn + o;
		for (int i = 0; i < t->ntargets; i++) if (t->targets[i].at == sw->to && t->targets[i].to == o) entry = to[i];
		b4(t, entry);
	}
}

static void emit_body(struct tr *t)
{
	for (uint32_t o = 0; o < t->size; o++) t->maps[o].n = -1;
	t->nfix = t->nedge = t->nsw = 0;
	t->cur.n = 0;
	if (t->xmmret) t->inner_xmm = H2G(t->p);
	else t->inner = H2G(t->p);
	int falls = 1;
	for (uint32_t o = 0; o < t->size && !t->fail; o++) {
		const struct insn *in = &t->in[o];
		if (!in->reached) continue;
		struct map *m = &t->maps[o];
		if (falls) {
			if (m->n < 0) *m = t->cur;
			else if (!same_map(m, &t->cur)) shuffle(t, &t->cur, m);
		} else if (m->n < 0) {		// only reached from below
			m->n = (int8_t)in->depth;
			for (int i = 0; i < 8; i++) m->r[i] = (int8_t)i;
		}
		t->cur = *m;
		if (t->cur.n != in->depth) { bad(t, "internal: depth mismatch", o); return; }
		t->where[o] = H2G(t->p);
		const uint8_t *s = t->code + o;
		falls = 1;
		switch (in->kind) {
		case K_NOP: break;
		case K_INT: bn(t, s, in->len); break;
		case K_PIC: emit_pic(t, o); break;
		case K_THUNK: b1(t, 0xb8 | in->i); b4(t, t->fn + o + 5); break;
		case K_JCC:
			B(0x0f, 0x80 | in->op);
			if (in->to < t->size) branch(t, in->to);
			else rel(t, t->fn + in->to);
			break;
		case K_JMP:
			b1(t, 0xe9);
			if (in->to < t->size) branch(t, in->to);
			else rel(t, t->fn + in->to);
			falls = 0;
			break;
		case K_CALL: case K_ICALL:
			emit_call(t, o);
			falls = t->calls[in->call].ret != 2;
			break;
		case K_IJMP: emit_switch(t, o); falls = 0; break;
		case K_TRAP: bn(t, s, in->len); falls = 0; break;
		case K_RET:
			if (in->depth) {
				if (t->xmmret) mov(t, 0, t->cur.r[0]);
				else { PUSH8; movsd_to_stack(t, t->cur.r[0]); B(0xdd, 0x04, 0x24); POP8; }
			}
			bn(t, s, in->len);
			falls = 0;
			break;
		default: emit_x87(t, o);
		}
		if (t->fail && !t->fail_at) t->fail_at = o;
		if (t->p + 64 > t->end) { bad(t, "translation too large", o); return; }
	}
	for (int i = 0; i < t->nedge && !t->fail; i++) {
		struct edge *e = &t->edge[i];
		patch_rel(e->at, H2G(t->p));
		shuffle(t, &e->from, &t->maps[e->to]);
		b1(t, 0xe9);
		t->fix[t->nfix++] = (struct fix){ H2G(t->p), e->to };
		b4(t, 0);
		if (t->p + 64 > t->end) { bad(t, "translation too large", e->to); return; }
	}
	for (int i = 0; i < t->nfix; i++) patch_rel(t->fix[i].at, t->where[t->fix[i].to]);
	for (int i = 0; i < t->nsw && !t->fail; i++) emit_table(t, &t->sw[i]);
}

enum { GUARD_JNE = 17 };	// offset of the guard's rel32
// The control word check, and the way back to the original when it fails.
static g32 emit_guard(struct tr *t)
{
	g32 entry = H2G(t->p);
	B(0x6a, 0);					// push $0
	B(0xd9, 0x3c, 0x24);				// fnstcw (%esp)
	B(0x66, 0x81, 0x3c, 0x24, 0x7f, 0x02 | t->extended);	// cmpw $0x27f or $0x37f,(%esp)
	B(0x8d, 0x64, 0x24, 0x04);			// lea 4(%esp),%esp
	B(0x0f, 0x85); b4(t, 0);			// jne slow
	return entry;
}

// slow path of the guard: other spellings of the same rounding and precision
static void emit_guard_slow(struct tr *t, g32 entry)
{
	patch_rel(entry + GUARD_JNE, H2G(t->p));
	B(0x50);					// push %eax
	B(0x6a, 0);
	B(0xd9, 0x3c, 0x24);				// fnstcw (%esp)
	B(0x58);					// pop %eax
	B(0x25, 0x3f, t->extended && !t->exact ? 0x0e : 0x0f, 0, 0);	// and $0xf3f,%eax; without the bit that tells 64 from 53
	B(0x3d, 0x3f, t->exact ? 0x03 : 0x02, 0, 0);			// cmp $0x23f,%eax
	B(0x58);
	B(0x0f, 0x84); rel(t, t->inner);		// je body
	uint32_t o = 0;					// the original's first instructions, moved
	int falls = 1;
	while (o < 5 && falls) {
		const struct insn *in = &t->in[o];
		if (!in->reached) { bad(t, "first instructions not decoded", o); return; }
		switch (in->kind) {
		case K_PIC: emit_pic(t, o); break;
		case K_THUNK: b1(t, 0xb8 | in->i); b4(t, t->fn + o + 5); break;
		case K_CALL: b1(t, 0xe8); rel(t, t->fn + in->to); break;
		case K_JMP: b1(t, 0xe9); rel(t, t->fn + in->to); falls = 0; break;
		case K_JCC: B(0x0f, 0x80 | in->op); rel(t, t->fn + in->to); break;
		case K_RET: case K_IJMP: case K_TRAP: falls = 0; __attribute__((fallthrough));
		default: bn(t, t->code + o, in->len);
		}
		o += in->len;
	}
	if (falls) { b1(t, 0xe9); rel(t, t->fn + o); }
}

// Where code that jumps back into the middle enters: the same check, and otherwise the original.
static g32 emit_way_back(struct tr *t, uint32_t to, g32 place)
{
	const uint8_t *s = t->code + to;
	int sets_flags = *s == 0x83 && (s[1] & 0x38) == 0x38;		// cmp $imm8,r/m: the flags are not used
	g32 entry = H2G(t->p);
	if (!sets_flags) b1(t, 0x9c);			// pushf
	B(0x6a, 0);					// push $0
	B(0xd9, 0x3c, 0x24);				// fnstcw (%esp)
	B(0x66, 0x81, 0x24, 0x24, 0x3f, 0x0e);		// andw $0xe3f,(%esp)
	B(0x66, 0x81, 0x3c, 0x24, 0x3f, 0x02);		// cmpw $0x23f,(%esp)
	B(0x8d, 0x64, 0x24, 0x04);			// lea 4(%esp),%esp
	if (sets_flags) { B(0x0f, 0x85); rel(t, t->fn + to); }
	else {
		B(0x75, 0x06);				// jne to the last two
		b1(t, 0x9d);				// popf
		b1(t, 0xe9); rel(t, place);
		b1(t, 0x9d);
		b1(t, 0xe9); rel(t, t->fn + to);
		return entry;
	}
	b1(t, 0xe9); rel(t, place);
	return entry;
}

static int add_done(struct tr *t, g32 entry, int extended)
{
	struct done *grown = realloc(done, (size_t)(ndone + 1) * sizeof *done);
	if (!grown) return bad(t, "out of memory", 0);
	done = grown;
	done[ndone] = (struct done){ .fn = t->fn, .entry = entry, .inner = t->inner, .inner_xmm = t->inner_xmm, .inner_lazy = t->inner_lazy, .extended = extended };
	memcpy(done[ndone++].head, t->code, sizeof done->head);
	return 1;
}

// Other patches replace a loop inside a function by a jump to code of their own, which
// ends with a jump back. That should come back to the copy: finds such jumps (rel32).
// The x87 stack is empty there if it was at the jump out and that code has no x87 of its own.
enum { MAXBACK = 32 };
struct back { g32 at; uint32_t to; };		// the rel32's address, where in the function it leads

// The length of an SSE instruction without an immediate, which decode() does not know.
static uint8_t sse_len(const uint8_t *s)
{
	const uint8_t *p = s;
	if (*p == 0x66 || *p == 0xf2 || *p == 0xf3) p++;
	if (*p++ != 0x0f) return 0;
	uint8_t b = *p++;
	if (!((b >= 0x10 && b <= 0x17) || (b >= 0x28 && b <= 0x2f) || (b >= 0x51 && b <= 0x6f) || b == 0x7e || b == 0x7f || b == 0xd6)) return 0;
	return (uint8_t)(p - s + modrm_len(p));
}

static int find_back(g32 fn, uint32_t size, const struct tr *t, struct back *back)
{
	int n = 0;
	for (uint32_t o = 0; o < size; o++) {
		if (!t->in[o].reached || t->in[o].kind != K_JMP || t->in[o].to < size) continue;
		g32 work[32], seen[256];
		int nwork = 0, nseen = 0, before = n;
		work[nwork++] = fn + t->in[o].to;
		while (nwork) for (g32 at = work[--nwork];;) {
			int known = nseen == 256;
			for (int i = 0; i < nseen && !known; i++) known = seen[i] == at;
			if (known) break;
			seen[nseen++] = at;
			struct insn in[1] = { { 0 } };
			struct tr one = { .fn = at, .in = in, .size = 1, .code = G2H(at) };
			uint8_t sse = sse_len(one.code);
			if (sse) { at += sse; continue; }
			if (decode(&one, 0) || !in->len) break;
			if (in->kind >= K_X87 && in->kind != K_FNSTCW) { n = before; nwork = 0; break; }
			g32 to = at + in->to;
			if (in->kind == K_JCC || in->kind == K_JMP) {
				if (to - fn < size) {
					int wide = one.code[0] == 0xe9 || one.code[0] == 0x0f;
					if (wide && to != fn && n < MAXBACK) back[n++] = (struct back){ at + in->len - 4, to - fn };
				} else if (nwork < 32) work[nwork++] = to;
			}
			if (in->kind == K_JMP || in->kind == K_RET || in->kind == K_IJMP || in->kind == K_TRAP) break;
			at += in->len;
		}
	}
	return n;
}

static int translate_with(g32 fn, uint32_t size, int extended, struct back *back, int *nback, struct x87sse_result *r)
{
	*r = (struct x87sse_result){ 0 };
	uint32_t roots[MAXBACK];
	struct tr t = { .fn = fn, .size = size, .code = G2H(fn), .extended = extended };
	int ok = 0;
	if (size < 5) { bad(&t, "too small for a jump", 0); goto out; }
	if (size > MAXSIZE) { bad(&t, "too large", 0); goto out; }
	if (t.code[0] == 0xe9) { bad(&t, "starts with a jump (already hooked?)", 0); goto out; }
	// slack: an instruction may end past the function
	t.in = calloc(size + 32, sizeof *t.in);
	t.why = calloc(size + 32, sizeof *t.why);
	t.maps = calloc(size, sizeof *t.maps);
	t.where = calloc(size, sizeof *t.where);
	t.fix = calloc(2 * (size_t)size + 2, sizeof *t.fix);
	t.edge = calloc(size + 1, sizeof *t.edge);
	if (!t.in || !t.why || !t.maps || !t.where || !t.fix || !t.edge) { bad(&t, "out of memory", 0); goto out; }
	for (int i = 0; i < *nback; i++) roots[t.nroots++] = back[i].to;
	t.roots = roots;
	if (!decode_all(&t)) goto out;
	if (extended && *nback >= 0) {
		int n = find_back(fn, size, &t, back);
		if (n > *nback) { *nback = n; goto out; }	// once more: there may be further jumps after these
	}
	if (!solve_depth(&t) || !check_layout(&t) || !check_reloads(&t) || !track_cw(&t)) goto out;

	int rets = 0, floats = 0, linked = 0;
	for (uint32_t o = 0; o < size; o++) {
		const struct insn *in = &t.in[o];
		if (!in->reached) continue;
		r->insns++;
		r->x87 += in->kind >= K_X87;
		linked |= in->kind == K_CALL && find_done(fn + in->to, extended);
		// a jump out may be a tail call, so its result stays in st0
		if (in->kind == K_RET) { rets++; floats += in->depth; }
		// (and so may an unresolved jmp *r)
		if ((in->kind == K_IJMP && !in->known) || ((in->kind == K_JMP || in->kind == K_JCC) && in->to >= size) ||
		    (in->call >= 0 && t.calls[in->call].ret == 2)) rets++;
	}
	// without x87 a copy is still useful to reach translated callees
	if (!r->x87 && !(extended && linked)) { bad(&t, "no x87 instructions", 0); goto out; }

	uint32_t cap = 24 * size + 4096;
	for (uint32_t o = 0; o < size; o++) if (t.in[o].reached && t.in[o].known) cap += 8 * size + 32 * MAXTARGETS;
	g32 at = arena_reserve(cap);
	if (!at) { bad(&t, "no low memory", 0); goto out; }
	t.base = t.p = G2H(at);
	t.end = t.p + cap;
	g32 entry = emit_guard(&t);
	emit_body(&t);
	if (t.fail) goto out;
	emit_guard_slow(&t, entry);
	g32 places[MAXBACK];
	if (t.p + 64 * t.nroots > t.end) { bad(&t, "translation too large", 0); goto out; }
	for (int i = 0; i < t.nroots; i++) places[i] = emit_way_back(&t, roots[i], t.where[roots[i]]);
	if (floats && floats == rets) {
		t.xmmret = 1;
		emit_body(&t);
	}
	if (t.fail || t.p > t.end) { bad(&t, "translation too large", 0); goto out; }
	if (!add_done(&t, entry, extended)) goto out;
	for (int i = 0; i < t.nroots; i++) {
		uint32_t d = places[i] - (back[i].at + 4);
		memcpy(G2H(back[i].at), &d, 4);
	}
	r->entry = entry;
	r->bytes = (uint32_t)(t.p - t.base);
	arena = (H2G(t.p) + 15) & ~15u;
	ok = 1;
out:
	if (!ok) { r->fail = t.fail; r->fail_at = fn + t.fail_at; }
	free(t.in); free(t.why); free(t.maps); free(t.where); free(t.fix); free(t.edge);
	return ok;
}

static int translate(g32 fn, uint32_t size, int extended, struct x87sse_result *r)
{
	struct back back[MAXBACK];
	int n = 0;
	do if (translate_with(fn, size, extended, back, &n, r)) return 1; while (!r->fail);
	if (!n) return 0;
	n = -1;			// not possible: they lead to the original, as before
	return translate_with(fn, size, extended, back, &n, r);
}

int x87sse_translate(g32 fn, uint32_t size, struct x87sse_result *r)
{
	return translate(fn, size, 0, r);
}

int x87sse_translate_extended(g32 fn, uint32_t size, struct x87sse_result *r)
{
	return translate(fn, size, 1, r);
}

#include "x87exact.h"

g32 x87sse_copy(g32 fn)
{
	const struct done *d = find_done(fn, 1);
	return d ? d->entry : 0;
}

int x87sse_install(g32 fn, g32 entry)
{
	if (!fn || !entry) return 0;
	uint8_t *p = G2H(fn);
	uint32_t d = entry - (fn + 5);
	p[0] = 0xe9;
	memcpy(p + 1, &d, 4);
	return 1;
}
