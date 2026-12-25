// Differential tester for the x87 -> SSE2 translator (src/x87sse.c).
//
// Every case runs the original i386 code and the translation on the same
// registers, stack and memory, and compares everything the caller can see:
// written memory, return registers, callee-saved registers, stack pointer, x87
// depth, control word and MXCSR. Three kinds of case:
//   * generated: one x87 instruction in every register, memory and addressing
//     form, also checked against a small C model of the Intel semantics;
//   * snippets: hand-written i386 functions for control flow, rounding, spills,
//     calls, and functions that must be refused;
//   * real functions from hw.dylib and client.dylib.
//
//   make test-x87sse
//   mac32-test-x87sse [--identity | --faults] [--only SUBSTRING] [--runs N] [-v] <Half-Life directory>
//
// --identity runs the original against itself, which proves the harness.
// --faults runs deliberately damaged code, which proves that it notices.
#include <architecture/i386/table.h>
#include <assert.h>
#include <fcntl.h>
#include <i386/user_ldt.h>
#include <immintrin.h>
#include <mach-o/fat.h>
#include <mach-o/loader.h>
#include <mach-o/nlist.h>
#include <math.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/time.h>
#include <unistd.h>
#include "../src/mac32.h"
#if __has_include("../src/x87sse.h")
#include "../src/x87sse.h"
#define HAVE_TRANSLATOR 1
#else
#define HAVE_TRANSLATOR 0
struct x87sse_result { g32 entry; uint32_t insns, x87, bytes; const char *fail; g32 fail_at; };
static int x87sse_translate(g32 fn, uint32_t size, struct x87sse_result *r)
{
	(void)fn, (void)size;
	r->fail = "no translator in this build";
	return 0;
}
static int x87sse_install(g32 fn, g32 entry) { (void)fn, (void)entry; return 0; }
#endif

// Low memory. The assembly below spells these addresses out.
enum {
	CTX = 0x5f000000, TRAMP = 0x5f001000, RUNNER = 0x5f008000, STUBS = 0x5f009000,
	SNIPS = 0x5f010000, GEN = 0x5f020000, GEN_END = 0x5f070000,
	ARENA = 0x5f080000, ARENA_MAX = 0x4000,
	EDGE_END = 0x5f091000, ZERO = 0x5f094000, STACK = 0x5f0a0000, STACK_TOP = 0x5f0af000,
	SCRATCH_END = 0x5f0b0000,
	HW = 0x60000000, CLIENT = 0x62000000, IMAGE_MAX = 0x1800000, POOL = 0x64000000,
	OUT = 0x200,		// where snippets write in the arena
	SNIP_USED = 0x400,
};

// ---- 32-bit side -------------------------------------------------------------

struct ctx {
	uint32_t fn, esp;
	uint16_t cw, pad0;
	uint32_t mxcsr;
	uint32_t in[7];			// 0x10: eax ecx edx ebx esi edi ebp
	uint32_t host_esp;		// 0x2c
	uint32_t out[8];		// 0x30: the same, then esp
	uint32_t eflags, out_mxcsr;	// 0x50
	uint32_t fenv[7];		// 0x58
	uint32_t pad1;
	uint8_t st0[12];		// 0x78
	uint32_t ret;			// 0x84: damage wrappers only
	uint32_t scratch[2];		// 0x88
	uint32_t real;			// 0x90
	uint32_t default_mxcsr;		// 0x94
	uint16_t game_cw;		// 0x98
};

extern const uint8_t x_runner[], x_runner_end[], x_stubs[], x_stubs_end[], x_snips[], x_snips_end[];
__asm__(
	".text\n.code32\n"
	"_x_runner:\n"
	"push %ebp; push %ebx; push %esi; push %edi;"
	"movl %esp, 0x5f00002c;"
	"fninit; fldcw 0x5f000008; ldmxcsr 0x5f00000c;"
	"movl 0x5f000004, %esp;"
	"movl 0x5f000010, %eax; movl 0x5f000014, %ecx; movl 0x5f000018, %edx; movl 0x5f00001c, %ebx;"
	"movl 0x5f000020, %esi; movl 0x5f000024, %edi; movl 0x5f000028, %ebp;"
	"call *0x5f000000;"
	"movl %eax, 0x5f000030; movl %ecx, 0x5f000034; movl %edx, 0x5f000038; movl %ebx, 0x5f00003c;"
	"movl %esi, 0x5f000040; movl %edi, 0x5f000044; movl %ebp, 0x5f000048; movl %esp, 0x5f00004c;"
	"movl 0x5f00002c, %esp;"
	"pushfl; popl 0x5f000050; cld;"
	"stmxcsr 0x5f000054; fnstenv 0x5f000058; fstpt 0x5f000078;"
	"fninit; ldmxcsr 0x5f000094;"
	"pop %edi; pop %esi; pop %ebx; pop %ebp; ret\n"
	"_x_runner_end:\n");

// Imports the real functions call, and wrappers that damage one result of the
// function at ctx.real. Imports trash what the i386 ABI lets them trash.
#define TRASH "movl $0x7fc0dead,%eax; movl %eax,%ecx; movl %eax,%edx;" \
	"pcmpeqd %xmm0,%xmm0; pcmpeqd %xmm1,%xmm1; pcmpeqd %xmm2,%xmm2; pcmpeqd %xmm3,%xmm3;" \
	"pcmpeqd %xmm4,%xmm4; pcmpeqd %xmm5,%xmm5; pcmpeqd %xmm6,%xmm6; pcmpeqd %xmm7,%xmm7; cmpl $1,%eax;"
#define STUB_LIST(X) \
	X(_sin, "fldl 4(%esp); fsin;" TRASH "ret") \
	X(_cos, "fldl 4(%esp); fcos;" TRASH "ret") \
	X(_sqrt, "fldl 4(%esp); fsqrt;" TRASH "ret") \
	X(_acos, "fldl 4(%esp); fld %st(0); fmul %st(0),%st; fchs; fld1; faddp; fsqrt; fxch; fpatan;" TRASH "ret") \
	X(_CGRectIntersection, "movl 4(%esp),%eax;" \
		"movl 8(%esp),%ecx; movl %ecx,(%eax); movl 12(%esp),%ecx; movl %ecx,4(%eax);" \
		"movl 32(%esp),%ecx; movl %ecx,8(%eax); movl 20(%esp),%ecx; movl %ecx,12(%eax);" \
		"movl $77,%ecx; movl %ecx,%edx; ret $4") \
	X(_CGRectIsNull, TRASH "movl 4(%esp),%eax; andl $1,%eax; ret")
#define WRAP(before, after) before "popl 0x5f000084; call *0x5f000090;" after "jmp *0x5f000084"
#define FAULT_LIST(X) \
	X(none, WRAP("", "")) \
	X(st0_lsb, WRAP("", "fstpl 0x5f000088; xorb $1,0x5f000088; fldl 0x5f000088;")) \
	X(eax_lsb, WRAP("", "xorl $1,%eax;")) \
	X(ebx, WRAP("", "xorl $1,%ebx;")) \
	X(esi, WRAP("", "xorl $1,%esi;")) \
	X(edi, WRAP("", "xorl $1,%edi;")) \
	X(ebp, WRAP("", "xorl $1,%ebp;")) \
	X(esp, WRAP("", "addl $4,%esp;")) \
	X(x87_leftover, WRAP("", "fldz;")) \
	X(x87_popped, WRAP("", "fstp %st(0);")) \
	X(control_word, WRAP("", "fnstcw 0x5f000088; xorb $4,0x5f000089; fldcw 0x5f000088;")) \
	X(mxcsr, WRAP("", "stmxcsr 0x5f000088; xorl $0x2000,0x5f000088; ldmxcsr 0x5f000088;")) \
	X(direction_flag, WRAP("", "std;")) \
	X(stray_write, WRAP("", "xorb $1,0x5f0803ff;")) \
	X(no_cw_guard, "fnstcw 0x5f00008c; fldcw 0x5f000098;" WRAP("", "fldcw 0x5f00008c;"))

// ---- Snippets ----------------------------------------------------------------
//
// Snippets get the typed arena (see fill_typed) as their argument:
//   0x000 float[32]  0x080 int[8] 0..3  0x0a0 int[8] any  0x0c0 short[16]
//   0x0e0 int64[4]  0x100 double[16]  0x180 long double[4] (16 apart)
//   0x200 output
enum {
	STRICT = 1,	// NaN payloads must match too: nothing but copies
	EITHER = 2,	// may be refused, must be right if not
	REFUSE = 4,	// must be refused
	RESUMES = 8,	// may go back into the original body (jump tables)
	WAY_BACK = 1 << 30,	// code after it jumps back into its middle, which must lead to the copy
	GLOBALS = 16,	// compare the image's data segment as well
	FULL = 32,	// extreme doubles too: no arithmetic on them
	WIDE = 64,	// 64-bit mantissas do not fit a double: may be refused
};
#define ARG "movl 4(%esp),%eax;"
#define TRUNC(slot, cx) "fnstcw " slot "; movw " slot "," cx "; movw $0xc7f," slot "; fldcw " slot "; movw " cx "," slot ";"
#define COPY4(from, to) "movl " from "(%eax),%edx; movl %edx," to "(%eax);"
#define SETCCS(at) \
	"seta " at "+0(%eax); setae " at "+1(%eax); setb " at "+2(%eax); setbe " at "+3(%eax);" \
	"sete " at "+4(%eax); setne " at "+5(%eax); setp " at "+6(%eax); setnp " at "+7(%eax);" \
	"setg " at "+8(%eax); setge " at "+9(%eax); setl " at "+10(%eax); setle " at "+11(%eax);" \
	"sets " at "+12(%eax); setns " at "+13(%eax); seto " at "+14(%eax); setno " at "+15(%eax);"
#define JCC(cc, at) cc " 1f; movl $0x11,0x" at "(%eax); jmp 2f; 1: movl $0x22,0x" at "(%eax); 2:"
#define JCC_LONG(cc, at) cc " 1f; movl $0x33,0x" at "(%eax); jmp 2f; .fill 130,1,0x90; 1: movl $0x44,0x" at "(%eax); 2:"
// st0 = a, st1 = b, compare, then one conditional jump or move
#define CMP2(i) "fldl 0x108+16*" i "(%eax); fldl 0x100+16*" i "(%eax); fucomi %st(1),%st;"
#define FCMOV(op, i, at) CMP2(i) "fldz; " op " %st(1),%st; fstpl 0x" at "(%eax); fstp %st(0); fstp %st(0);"

#define SNIP_LIST(X) \
	X(copy_floats, STRICT, "A", 'v', ARG \
		"flds (%eax); fstps 0x200(%eax); flds 4(%eax); fsts 0x204(%eax); fstps 0x208(%eax);" \
		"flds 8(%eax); fld %st(0); fxch; fstps 0x20c(%eax); fstps 0x210(%eax); ret", "") \
	X(copy_abs_chs, STRICT, "A", 'v', ARG \
		"flds (%eax); fabs; fstps 0x200(%eax); flds 4(%eax); fchs; fstps 0x204(%eax);" \
		"flds 8(%eax); fchs; fabs; fchs; fstps 0x208(%eax); fldz; fchs; fstps 0x20c(%eax); ret", "") \
	X(copy_doubles, FULL, "A", 'v', ARG \
		"fldl 0x100(%eax); fstpl 0x200(%eax); fldl 0x108(%eax); fstl 0x208(%eax); fstps 0x210(%eax);" \
		"flds 4(%eax); fstpl 0x218(%eax); ret", "") \
	X(merge_fxch, 0, "A", 'v', ARG \
		"fldl 0x100(%eax); fldl 0x108(%eax); fldl 0x110(%eax);" \
		"movl 0x80(%eax),%ecx; cmpl 0x84(%eax),%ecx; je 1f; jb 2f; fxch %st(2); jmp 3f;" \
		"1: fxch; fxch %st(2); jmp 3f; 2: fadd %st(1),%st;" \
		"3: fstpl 0x200(%eax); fsubrp; fstpl 0x208(%eax); ret", "") \
	X(merge_deep, 0, "A", 'v', ARG \
		"fldl 0x100(%eax); fldl 0x108(%eax); fldl 0x110(%eax); fldl 0x118(%eax); fldl 0x120(%eax); fldl 0x128(%eax);" \
		"movl 0x80(%eax),%ecx; cmpl 0x84(%eax),%ecx; ja 1f; je 2f;" \
		"fxch %st(1); fxch %st(2); fxch %st(3); fxch %st(4); fxch %st(5); jmp 3f;" \
		"1: fxch %st(5); fxch %st(1); fxch %st(4); jmp 3f;" \
		"2: fxch %st(3); fmul %st(2),%st; fxch %st(3); fxch %st(5);" \
		"3: fstpl 0x200(%eax); fstpl 0x208(%eax); fstpl 0x210(%eax); fstpl 0x218(%eax); fstpl 0x220(%eax); fstpl 0x228(%eax); ret", "") \
	X(merge_const, 0, "A", 'v', ARG \
		"flds (%eax); movl 0x80(%eax),%ecx; testl %ecx,%ecx; je 1f; cmpl $1,%ecx; je 2f; fld1; fxch; jmp 3f;" \
		"1: fldz; jmp 3f; 2: fstp %st(0); fldz; fld %st(0); fxch;" \
		"3: fstps 0x200(%eax); fstps 0x204(%eax); ret", "") \
	X(merge_into_loop_head, 0, "A", 'v', ARG \
		"fldl 0x100(%eax); fldl 0x108(%eax); movl 0x80(%eax),%ecx; incl %ecx; testb $1,0x84(%eax); jne 2f;" \
		"1: fadd %st(1),%st; fxch; decl %ecx; je 3f; 2: fsubl 0x110(%eax); jmp 1b;" \
		"3: fstpl 0x200(%eax); fstpl 0x208(%eax); ret", "") \
	X(loop_carried, 0, "A", 'v', "push %esi;" "movl 8(%esp),%eax; xorl %ecx,%ecx; movl 0x80(%eax),%esi; addl $3,%esi; fldz; fldz; fld1;" \
		"1: flds (%eax,%ecx,4); fld %st(0); fmul %st(1),%st; faddp %st,%st(3); fadd %st,%st(3); fmuls 0x40(%eax,%ecx,4); faddp %st,%st(1);" \
		"incl %ecx; cmpl %esi,%ecx; jl 1b; fstps 0x200(%eax); fstpl 0x208(%eax); fstps 0x210(%eax); pop %esi; ret", "") \
	X(loop_rotating, 0, "A", 'v', ARG \
		"movl 0x80(%eax),%ecx; leal 1(%ecx,%ecx,2),%ecx; fldl 0x100(%eax); fldl 0x108(%eax); fldl 0x110(%eax); fldl 0x118(%eax);" \
		"1: fxch; fxch %st(2); fxch %st(3); fadd %st(1),%st; decl %ecx; jne 1b;" \
		"fstpl 0x200(%eax); fstpl 0x208(%eax); fstpl 0x210(%eax); fstpl 0x218(%eax); ret", "") \
	X(loop_float_condition, 0, "A", 'v', ARG \
		"flds (%eax); fabs; movl $40,%ecx; 1: fld1; fucomip %st(1),%st; jae 2f; fmuls 3f-3f+0x7c(%eax); 3: decl %ecx; jne 1b;" \
		"2: fstps 0x200(%eax); movl %ecx,0x204(%eax); ret", "") \
	X(loop_to_entry, 0, "A", 'v', ARG \
		"flds 0x40(%eax); fadds (%eax); fstps 0x200(%eax); decl 0x80(%eax); jns 1f; ret; 1: jmp .Lself", "") \
	X(equal_jne_jnp, 0, "A", 'v', ARG \
		CMP2("0") "fstp %st(1); jne 1f; jnp 2f; 1: fstpl 0x200(%eax); jmp 3f; 2: fchs; fstpl 0x208(%eax); 3: ret", "") \
	X(equal_jp_jne, 0, "A", 'v', ARG \
		CMP2("0") "jp 1f; jne 1f; fstpl 0x200(%eax); jmp 2f; 1: fadd %st(1),%st; fstpl 0x208(%eax); 2: fstpl 0x210(%eax); ret", "") \
	X(self_compare_nan, 0, "A", 'v', ARG \
		"flds (%eax); fucomi %st(0),%st; jp 1f; fstps 0x200(%eax); ret; 1: fstp %st(0); movl $7,0x204(%eax); ret", "") \
	X(jcc_carry, FULL, "A", 'v', ARG \
		CMP2("0") JCC("ja", "200") JCC("jae", "204") JCC("jb", "208") JCC("jbe", "20c") \
		"fstp %st(0); fstp %st(0); ret", "") \
	X(jcc_zero_parity, FULL, "A", 'v', ARG \
		CMP2("1") JCC("je", "200") JCC("jne", "204") JCC("jp", "208") JCC("jnp", "20c") \
		"fstp %st(0); fstp %st(0); ret", "") \
	X(jcc_signed, FULL, "A", 'v', ARG \
		CMP2("2") JCC("jg", "200") JCC("jge", "204") JCC("jl", "208") JCC("jle", "20c") \
		JCC("js", "210") JCC("jns", "214") JCC("jo", "218") JCC("jno", "21c") "fstp %st(0); fstp %st(0); ret", "") \
	X(jcc_long, FULL, "A", 'v', ARG \
		CMP2("0") JCC_LONG("ja", "200") JCC_LONG("jbe", "204") JCC_LONG("jp", "208") JCC_LONG("jne", "20c") JCC_LONG("jae", "210") \
		"fstp %st(0); fstp %st(0); ret", "") \
	X(fcmov_flags_from_compare, FULL, "A", 'v', ARG \
		FCMOV("fcmovb", "0", "200") FCMOV("fcmove", "0", "208") FCMOV("fcmovbe", "0", "210") FCMOV("fcmovnb", "0", "218") \
		FCMOV("fcmovne", "0", "220") FCMOV("fcmovnbe", "0", "228") FCMOV("fcmovnbe", "1", "230") FCMOV("fcmovne", "1", "238") "ret", "") \
	X(flags_live_across_fcmov, FULL, "A", 'v', ARG \
		CMP2("0") "fcmovnbe %st(1),%st; fxch; fcmove %st(1),%st; fchs; ja 1f; fabs; 1: fcmovb %st(1),%st;" \
		"fstpl 0x200(%eax); jne 2f; fchs; 2: fstpl 0x208(%eax);" SETCCS("0x210") "ret", "") \
	X(fcmov_then_jump_join, 0, "A", 'v', ARG \
		"flds (%eax); fldz; fucomi %st(1),%st; fcmovnbe %st(1),%st; fstp %st(1); fld1; fucomi %st(1),%st; jbe 1f; fxch; 1: fstp %st(1); fstps 0x200(%eax); ret", "") \
	X(cmov_flags_from_compare, FULL, "A", 'v', ARG "push %ebx;" \
		"movl $5,%ecx; movl $6,%edx; movl $7,%ebx;" CMP2("0") "cmoval %edx,%ecx; cmovbel %edx,%ebx; cmovel %ebx,%edx; fstp %st(0); fstp %st(0);" \
		"movl %ecx,0x200(%eax); movl %edx,0x204(%eax); movl %ebx,0x208(%eax); pop %ebx; ret", "") \
	X(sbb_after_compare, FULL, "A", 'i', ARG \
		"fldl 0x100(%eax); fldl 0x108(%eax); fucomip %st(1),%st; fstp %st(0); sbbl %eax,%eax; andl $1,%eax; ret", "") \
	X(compare_flags_overwritten, 0, "A", 'v', ARG \
		"flds (%eax); fldz; fucomip %st(1),%st; seta %cl; testb $1,0x80(%eax); fstps 0x200(%eax); jne 1f; incb %cl; 1: movb %cl,0x204(%eax); ret", "") \
	X(eflags_survive_everything, 0, "A", 'v', ARG \
		"subl $16,%esp; movl 0xa0(%eax),%ecx; cmpl 0xa4(%eax),%ecx;" \
		"fldl 0x100(%eax); fldz; fld1; faddp; fmul %st(1),%st; fsubl 0x108(%eax); fdivs 4(%eax); fiaddl 0x80(%eax); fimuls 0xc0(%eax);" \
		"fxch; fsqrt; fabs; fchs; fld %st(1); fstps 0x200(%eax); fstl 0x208(%eax); fstp %st(1); fildl 0xa0(%eax); filds 0xc2(%eax); filds 0xc4(%eax);" \
		"fstp %st(0); fstpl 0x210(%eax); fnstcw (%esp); movw (%esp),%dx; movw $0xc7f,(%esp); fldcw (%esp); movw %dx,(%esp); fistpl 0x218(%eax); fldcw (%esp);" \
		"fldl 0x118(%eax); fstpt 4(%esp); fldt 4(%esp); fstpl 0x248(%eax); fistpll 0x220(%eax); flds (%eax); fistps 0x228(%eax);" \
		SETCCS("0x230") "adcl $0,%ecx; movl %ecx,0x240(%eax); addl $16,%esp; ret", "") \
	X(eflags_across_stack_shuffles, 0, "A", 'v', ARG \
		"fldl 0x100(%eax); fldl 0x108(%eax); movl 0xa0(%eax),%ecx; cmpl 0xa4(%eax),%ecx; jl 1f; fxch; 1: jle 2f; fxch; fchs; 2:" \
		"fstpl 0x200(%eax); fstpl 0x208(%eax);" SETCCS("0x210") "ret", "") \
	X(registers_survive_everything, 0, "A", 'v', \
		"push %ebp; push %ebx; push %esi; push %edi; movl 20(%esp),%eax; subl $32,%esp;" \
		"movl $0x11111111,%ecx; movl $0x22222222,%edx; movl $0x33333333,%ebx; movl $0x44444444,%esi; movl $0x55555555,%edi; movl $0x66666666,%ebp;" \
		"fldl 0x100(%eax); fldl 0x108(%eax); fucomi %st(1),%st; fcmovnbe %st(1),%st; fxch; fdivp; fstl 0x200(%eax); fistpll 0x208(%eax);" \
		"flds (%eax); fistl 0x210(%eax); fistps 0x214(%eax); fldl 0x118(%eax); fstpt (%esp); fldt (%esp); fstpl 0x240(%eax); fildl 0xa4(%eax); fsqrt; fstps 0x218(%eax);" \
		"movl %ecx,0x220(%eax); movl %edx,0x224(%eax); movl %ebx,0x228(%eax); movl %esi,0x22c(%eax); movl %edi,0x230(%eax); movl %ebp,0x234(%eax);" \
		"leal 32(%esp),%ecx; subl %esp,%ecx; movl %ecx,0x238(%eax); addl $32,%esp; pop %edi; pop %esi; pop %ebx; pop %ebp; ret", "") \
	X(trunc_32, FULL, "A", 'v', ARG "subl $8,%esp;" \
		"fldl 0x100(%eax);" TRUNC("2(%esp)", "%cx") "fistpl 4(%esp); fldcw 2(%esp); movl 4(%esp),%ecx; movl %ecx,0x200(%eax);" \
		"flds (%eax);" TRUNC("(%esp)", "%dx") "fistpl 0x204(%eax); fldcw (%esp); addl $8,%esp; ret", "") \
	X(trunc_16_64, FULL, "A", 'v', ARG "subl $8,%esp;" \
		"fldl 0x100(%eax);" TRUNC("2(%esp)", "%cx") "fistps 0x200(%eax); fldcw 2(%esp);" \
		"fldl 0x108(%eax);" TRUNC("2(%esp)", "%cx") "fistpll 0x208(%eax); fldcw 2(%esp);" \
		"flds (%eax);" TRUNC("2(%esp)", "%cx") "fistps 0x210(%eax); fldcw 2(%esp);" \
		"flds 4(%eax);" TRUNC("2(%esp)", "%cx") "fistpll 0x218(%eax); fldcw 2(%esp); addl $8,%esp; ret", "") \
	X(trunc_unsigned_byte, FULL, "A", 'i', ARG "subl $12,%esp;" \
		"fldl 0x100(%eax);" TRUNC("10(%esp)", "%cx") "fistpll (%esp); fldcw 10(%esp); movzbl (%esp),%eax; addl $12,%esp; ret", "") \
	X(round_nearest, FULL, "A", 'v', ARG \
		"fldl 0x100(%eax); fistl 0x200(%eax); fistps 0x204(%eax); fldl 0x108(%eax); fistpll 0x208(%eax);" \
		"flds (%eax); fistpl 0x210(%eax); flds 4(%eax); fistps 0x214(%eax); flds 8(%eax); fistpll 0x218(%eax); ret", "") \
	X(round_after_trunc, 0, "A", 'v', ARG "subl $8,%esp;" \
		"fldl 0x100(%eax); fld %st(0);" TRUNC("2(%esp)", "%cx") "fistpl 0x200(%eax); fldcw 2(%esp); fistl 0x204(%eax); fisubl 0x200(%eax); fstpl 0x208(%eax); addl $8,%esp; ret", "") \
	X(trunc_two_in_window, 0, "A", 'v', ARG "subl $8,%esp;" \
		"fldl 0x100(%eax); fldl 0x108(%eax);" TRUNC("2(%esp)", "%cx") "fistpl 0x200(%eax); fistpll 0x208(%eax); fldcw 2(%esp); addl $8,%esp; ret", "") \
	X(trunc_with_arithmetic_inside, EITHER, "A", 'v', ARG "subl $8,%esp;" /* also evaluated toward zero */ \
		"fldl 0x100(%eax); fldl 0x108(%eax);" TRUNC("2(%esp)", "%cx") "fdivp; fstl 0x200(%eax); fistpl 0x208(%eax); fldcw 2(%esp); addl $8,%esp; ret", "") \
	X(trunc_float_store_inside, EITHER, "A", 'v', ARG "subl $8,%esp;" \
		"fldl 0x100(%eax);" TRUNC("2(%esp)", "%cx") "fsts 0x200(%eax); fistpl 0x208(%eax); fldcw 2(%esp); addl $8,%esp; ret", "") \
	X(trunc_restore_on_two_paths, EITHER, "A", 'v', ARG "subl $8,%esp;" \
		"fldl 0x100(%eax);" TRUNC("2(%esp)", "%cx") "testb $1,0x80(%eax); je 1f; fistpl 0x200(%eax); fldcw 2(%esp); jmp 2f;" \
		"1: fistps 0x204(%eax); fldcw 2(%esp); 2: fldl 0x108(%eax); fistpl 0x208(%eax); addl $8,%esp; ret", "") \
	X(control_word_as_data, 0, "A", 'v', ARG "subl $8,%esp; fnstcw 2(%esp); movw 2(%esp),%cx; andw $0xf3f,%cx; movw %cx,0x200(%eax); flds (%eax); fstps 0x204(%eax); addl $8,%esp; ret", "") \
	X(control_word_round_down, EITHER, "A", 'v', ARG "subl $8,%esp; fldl 0x100(%eax);" \
		"fnstcw 2(%esp); movw 2(%esp),%cx; movw $0x67f,2(%esp); fldcw 2(%esp); movw %cx,2(%esp); fistpl 0x200(%eax); fldcw 2(%esp); addl $8,%esp; ret", "") \
	X(control_word_or_idiom, EITHER, "A", 'v', ARG "subl $8,%esp; fldl 0x100(%eax);" \
		"fnstcw 2(%esp); movw 2(%esp),%cx; orw $0xc00,%cx; movw %cx,(%esp); fldcw (%esp); fistpl 0x200(%eax); fldcw 2(%esp); addl $8,%esp; ret", "") \
	X(control_word_extended, EITHER, "A", 'v', ARG "subl $8,%esp; fldl 0x100(%eax);" \
		"fnstcw 2(%esp); movw $0x37f,(%esp); fldcw (%esp); fdivl 0x108(%eax); fmull 0x110(%eax); fldcw 2(%esp); fstpl 0x200(%eax); addl $8,%esp; ret", "") \
	X(int_loads, 0, "A", 'v', ARG \
		"fildl 0xa0(%eax); fstpl 0x200(%eax); filds 0xc0(%eax); fstps 0x208(%eax); fildl 0xa4(%eax); fstps 0x20c(%eax);" \
		"filds 0xc2(%eax); fimuls 0xc4(%eax); fidivl 0x80(%eax); fisubs 0xc6(%eax); fstpl 0x210(%eax); ret", "") \
	X(int64_loads_small, 0, "A", 'v', ARG /* 32-bit unsigned converted through int64, as the compilers do */ \
		"subl $8,%esp; movl 0xa0(%eax),%ecx; movl %ecx,(%esp); movl $0,4(%esp); fildll (%esp); fstl 0x200(%eax); fmuls (%eax); fstps 0x208(%eax); addl $8,%esp; ret", "") \
	X(wide_int64_to_double, WIDE, "A", 'v', ARG "fildll 0xe0(%eax); fstpl 0x200(%eax); ret", "") \
	X(wide_int64_to_float, WIDE, "A", 'v', ARG "fildll 0xe0(%eax); fstps 0x200(%eax); ret", "") \
	X(wide_int64_arithmetic, WIDE, "A", 'v', ARG "fildll 0xe0(%eax); fadds (%eax); fstpl 0x200(%eax); ret", "") \
	X(wide_int64_copy, WIDE, "A", 'v', ARG "fildll 0xe0(%eax); fistpll 0x200(%eax); ret", "") \
	X(wide_long_double_load, WIDE, "A", 'v', ARG "fldt 0x180(%eax); fstpl 0x200(%eax); fldt 0x190(%eax); fstps 0x208(%eax); ret", "") \
	X(long_double_store, 0, "A", 'v', ARG "fldl 0x100(%eax); fstpt 0x200(%eax); flds (%eax); fstpt 0x210(%eax); ret", "") \
	X(spill_long_double, 0, "A", 'v', ARG "subl $28,%esp;" \
		"fldl 0x100(%eax); fmull 0x108(%eax); fstpt (%esp); fldl 0x110(%eax); fsubl 0x118(%eax); fldt (%esp); fld %st(0); fstpt 12(%esp); faddp;" \
		"fldt 12(%esp); fmulp; fstpl 0x200(%eax); fldt (%esp); fstps 0x208(%eax); addl $28,%esp; ret", "") \
	X(spill_in_loop, 0, "A", 'v', "push %ebp; movl %esp,%ebp; subl $40,%esp; movl 8(%ebp),%eax; movl 0x80(%eax),%ecx; incl %ecx; fldz; fstpt -24(%ebp);" \
		"1: flds (%eax,%ecx,4); fldt -24(%ebp); faddp; fstpt -24(%ebp); decl %ecx; jns 1b; fldt -24(%ebp); fstpl 0x200(%eax); movl %ebp,%esp; pop %ebp; ret", "") \
	X(spill_read_as_integers, 0, "A", 'v', ARG "subl $28,%esp;" \
		"fldl 0x100(%eax); fstpt (%esp); movl (%esp),%ecx; movl %ecx,0x200(%eax); movl 4(%esp),%ecx; movl %ecx,0x204(%eax); movzwl 8(%esp),%ecx; movl %ecx,0x208(%eax);" \
		"fldt (%esp); fstpl 0x210(%eax); addl $28,%esp; ret", "") \
	X(spill_written_as_integers, WIDE, "A", 'v', ARG "subl $28,%esp;" \
		"fldl 0x100(%eax); fstpt (%esp); fldt (%esp); fstpl 0x200(%eax); movl 0x180(%eax),%ecx; movl %ecx,(%esp); movl 0x184(%eax),%ecx; movl %ecx,4(%esp); movl 0x188(%eax),%ecx; movl %ecx,8(%esp);" \
		"fldt (%esp); fstpl 0x208(%eax); addl $28,%esp; ret", "") \
	X(spill_address_taken, 0, "A", 'v', ARG "subl $28,%esp;" \
		"fldl 0x100(%eax); fstpt (%esp); movl %esp,%ecx; xorb $0x80,9(%ecx); fldt (%esp); fstpl 0x200(%eax); addl $28,%esp; ret", "") \
	X(spill_slots_overlap_doubles, 0, "A", 'v', ARG "subl $28,%esp;" \
		"fldl 0x100(%eax); fstpl (%esp); fldl 0x108(%eax); fstpt 8(%esp); flds 4(%esp); fstps 0x200(%eax); fldl (%esp); fldt 8(%esp); faddp; fstpl 0x208(%eax); addl $28,%esp; ret", "") \
	X(double_halves_as_integers, 0, "A", 'v', ARG "subl $12,%esp;" \
		"fldl 0x100(%eax); fstpl (%esp); movl 4(%esp),%ecx; andl $0x7fffffff,%ecx; movl %ecx,4(%esp); fldl (%esp); fsqrt; fstpl 0x200(%eax); addl $12,%esp; ret", "") \
	X(float_bits_tested, STRICT, "A", 'v', ARG "subl $4,%esp; flds (%eax); fstps (%esp); movl (%esp),%ecx; movl %ecx,0x200(%eax); testl %ecx,%ecx; js 1f; notl %ecx; 1: movl %ecx,0x204(%eax); addl $4,%esp; ret", "") \
	X(load_before_overwrite, 0, "A", 'v', ARG \
		"flds (%eax); fldl 0x100(%eax); fildl 0xa0(%eax); movl $0x3f800000,%ecx; movl %ecx,(%eax); movl %ecx,0x104(%eax); movl %ecx,0xa0(%eax);" \
		"fstps 0x200(%eax); fstpl 0x208(%eax); fstps 0x210(%eax); ret", "") \
	X(memory_operand_order, 0, "A", 'v', ARG \
		"flds (%eax); fadds 4(%eax); fstps 4(%eax); flds 4(%eax); fmuls (%eax); fsts (%eax); fsubs 4(%eax); fdivrs (%eax); fstps 0x200(%eax); ret", "") \
	X(swap_through_x87, STRICT, "A", 'v', ARG "flds (%eax); flds 4(%eax); fstps (%eax); fstps 4(%eax); ret", "") \
	X(stack_pointer_moves, 0, "A", 'v', \
		"flds 0x0+4-4(%esp); fstp %st(0); push %ebx; movl 8(%esp),%ebx; subl $8,%esp; flds (%ebx); fstps 4(%esp); push %ecx; flds 8(%esp); push %ecx; fmuls 12(%esp); addl $8,%esp; fsts (%esp); flds (%esp); fstps 0x200(%ebx);" \
		"fstpl 0x208(%ebx); addl $8,%esp; pop %ebx; ret", "") \
	X(string_op_between, 0, "A", 'v', "push %esi; push %edi; movl 12(%esp),%eax; flds (%eax); cld; movl %eax,%esi; leal 0x240(%eax),%edi; movl $8,%ecx; rep; movsl; fadds 0x240(%eax); fstps 0x200(%eax); pop %edi; pop %esi; ret", "") \
	X(seven_deep, 0, "A", 'v', ARG \
		"flds (%eax); flds 4(%eax); flds 8(%eax); flds 12(%eax); flds 16(%eax); flds 20(%eax); flds 24(%eax);" \
		"fadd %st(6),%st; fxch %st(3); fmul %st(5),%st; fsubp %st,%st(4); fdivrp %st,%st(2); faddp %st,%st(3); fxch %st(2); fstps 0x200(%eax);" \
		"fstps 0x204(%eax); fstpl 0x208(%eax); fstpl 0x210(%eax); ret", "") \
	X(eight_deep, EITHER, "A", 'v', ARG \
		"fld1; flds (%eax); flds 4(%eax); flds 8(%eax); flds 12(%eax); flds 16(%eax); flds 20(%eax); flds 24(%eax);" \
		"fmul %st(7),%st; fxch %st(7); fstps 0x200(%eax); fstps 0x204(%eax); fstps 0x208(%eax); fstps 0x20c(%eax); fstps 0x210(%eax); fstps 0x214(%eax); fstps 0x218(%eax); fstps 0x21c(%eax); ret", "") \
	X(reload_after_drain, 0, "A", 'v', ARG \
		"movl $5,%ecx; 1: flds (%eax,%ecx,4); fld1; fdivp; fld %st(0); fmulp; fstps 0x200(%eax,%ecx,4); decl %ecx; jns 1b; ret", "") \
	X(return_float, 0, "A", 'f', ARG "fldl 0x100(%eax); fmull 0x108(%eax); fsubs (%eax); ret", "") \
	X(return_loaded, 0, "A", 'f', ARG "flds (%eax); ret", "") \
	X(return_float_two_paths, 0, "A", 'f', ARG \
		"fldl 0x100(%eax); fldl 0x108(%eax); fucomi %st(1),%st; jbe 1f; fstp %st(1); ret; 1: fstp %st(0); fchs; ret", "") \
	X(return_const, 0, "A", 'f', ARG "testb $1,0x80(%eax); je 1f; fldz; ret; 1: fld1; fchs; ret", "") \
	X(call_float, 0, "A", 'v', "push %ebx; subl $8,%esp; movl 16(%esp),%ebx; fldl 0x100(%ebx); fstpl (%esp); call 9f; fmuls (%ebx); fstpl 0x200(%ebx); addl $8,%esp; pop %ebx; ret", \
		"9: fldl 4(%esp); fsqrt;" TRASH "ret") \
	X(call_float_discarded, 0, "A", 'v', "push %ebx; subl $8,%esp; movl 16(%esp),%ebx; fldl 0x100(%ebx); fstpl (%esp); call 9f; fstp %st(0); flds (%ebx); fstps 0x200(%ebx); addl $8,%esp; pop %ebx; ret", \
		"9: fldl 4(%esp); fabs;" TRASH "ret") \
	X(call_float_forwarded, EITHER, "A", 'f', "subl $12,%esp; movl 16(%esp),%eax; flds (%eax); fstps (%esp); call 9f; addl $12,%esp; ret", \
		"9: flds 4(%esp); fchs;" TRASH "ret") \
	X(call_void_between, 0, "A", 'v', "push %ebx; subl $24,%esp; movl 32(%esp),%ebx; fldl 0x100(%ebx); faddl 0x108(%ebx); fstpt 8(%esp); movl %ebx,(%esp); call 9f; fldt 8(%esp); fadds 0x204(%ebx); fstpl 0x208(%ebx); addl $24,%esp; pop %ebx; ret", \
		"9: movl 4(%esp),%eax; flds (%eax); fstps 0x204(%eax);" TRASH "ret") \
	X(call_two_floats, 0, "A", 'v', "push %ebx; subl $24,%esp; movl 32(%esp),%ebx; fldl 0x100(%ebx); fstpl (%esp); call 9f; fstpl 8(%esp); fldl 0x108(%ebx); fstpl (%esp); call 9f; faddl 8(%esp); fstps 0x200(%ebx); addl $24,%esp; pop %ebx; ret", \
		"9: fldl 4(%esp); fld1; faddp;" TRASH "ret") \
	X(call_indirect_float, EITHER, "A", 'v', "push %ebx; subl $8,%esp; movl 16(%esp),%ebx; call 1f; 1: popl %eax; addl $9f-1b,%eax; fldl 0x100(%ebx); fstpl (%esp); call *%eax; fstpl 0x200(%ebx); addl $8,%esp; pop %ebx; ret", \
		"9: fldl 4(%esp); fchs;" TRASH "ret") \
	X(recursive_float, 0, "A", 'f', "push %ebx; subl $8,%esp; movl 16(%esp),%ebx; decl 0x80(%ebx); js 1f; movl %ebx,(%esp); call .Lself; fadds (%ebx); addl $8,%esp; pop %ebx; ret; 1: fldl 0x100(%ebx); addl $8,%esp; pop %ebx; ret", "") \
	X(pic_constant, 0, "A", 'i', "call 1f; 1: popl %eax; movl 4(%esp),%ecx; flds (%ecx); fmuls 9f-1b(%eax); fadds 9f-1b+4(%eax); fstps 0x200(%ecx); ret", \
		"9: .long 0x3f8147ae, 0x40490fdb") \
	X(pic_late, 0, "A", 'i', "movl 4(%esp),%ecx; flds (%ecx); call 1f; 1: popl %eax; fmull 9f-1b(%eax); fstps 0x200(%ecx); ret", \
		"9: .long 0x33333333, 0x3ff33333") \
	X(jump_table, RESUMES, "A", 'v', "push %ebx; movl 8(%esp),%eax; flds (%eax); fstps 0x200(%eax); movl 0x80(%eax),%ecx; call 1f; 1: popl %ebx; leal 9f-1b(%ebx),%edx; addl (%edx,%ecx,4),%edx; jmp *%edx;" \
		"2: flds 4(%eax); fstps 0x204(%eax); 3: fld1; fstps 0x208(%eax); pop %ebx; ret; 4: flds 8(%eax); fchs; fstps 0x20c(%eax); pop %ebx; ret", \
		"9: .long 2b-9b, 3b-9b, 4b-9b, 3b-9b") \
	X(tail_call, RESUMES, "A", 'v', ARG "flds (%eax); fstps 0x200(%eax); testb $1,0x80(%eax); jne 9f; ret", \
		"9: flds 4(%eax); fstps 0x204(%eax); ret") \
	X(edge_loads, 0, "Ae", 'v', ARG "movl 8(%esp),%ecx;" /* exactly at the end of a page */ \
		"flds -4(%ecx); fstps 0x200(%eax); fildl -4(%ecx); fstpl 0x208(%eax); filds -2(%ecx); fstpl 0x210(%eax); fldl -8(%ecx); fstpl 0x218(%eax); flds (%eax); fmuls -4(%ecx); fiadds -2(%ecx); fimull -4(%ecx); fstpl 0x220(%eax); ret", "") \
	X(edge_stores, 0, "Ae", 'v', ARG "push %ebx; movl 12(%esp),%ecx;" \
		"flds (%eax); fstps -4(%ecx); movl -4(%ecx),%edx; movl %edx,0x200(%eax); flds (%eax); fistpl -4(%ecx); movl -4(%ecx),%edx; movl %edx,0x204(%eax);" \
		"flds (%eax); fistps -2(%ecx); movl -4(%ecx),%edx; movl %edx,0x208(%eax); flds 4(%eax); fstpl -8(%ecx); movl -8(%ecx),%edx; movl %edx,0x20c(%eax); movl -4(%ecx),%edx; movl %edx,0x210(%eax); pop %ebx; ret", "") \
	X(xmm_in_original, EITHER, "A", 'v', ARG "movss (%eax),%xmm0; movss 4(%eax),%xmm1; flds 8(%eax); flds 12(%eax); fmulp; addss %xmm1,%xmm0; movss %xmm0,0x200(%eax); fstps 0x204(%eax); ret", "") \
	X(fsin_inline, EITHER, "A", 'v', ARG "flds (%eax); flds 4(%eax); fsin; faddp; fstps 0x200(%eax); ret", "") \
	X(frndint_inline, EITHER, "A", 'v', ARG "flds (%eax); frndint; fstps 0x200(%eax); ret", "") \
	X(status_word_compare, EITHER, "A", 'v', ARG "movl %eax,%ecx; flds (%ecx); fcomps 4(%ecx); fnstsw %ax; sahf; seta 0x200(%ecx); setb 0x201(%ecx); sete 0x202(%ecx); ret", "") \
	X(fincstp_inline, EITHER, "A", 'v', ARG "flds (%eax); flds 4(%eax); ffree %st(0); fincstp; fstps 0x200(%eax); ret", "") \
	X(eflags_pushed, EITHER, "A", 'v', ARG "movl 0x80(%eax),%ecx; cmpl 0x84(%eax),%ecx; flds (%eax); pushfl; popl %ecx; andl $0xcd5,%ecx; fstps 0x200(%eax); movl %ecx,0x204(%eax); ret", "") \
	X(refuse_value_across_call, REFUSE, "A", 'v', ARG "flds (%eax); call 9f; fstps 0x200(%eax); ret", "9: ret") \
	X(refuse_value_across_indirect_call, REFUSE, "A", 'v', ARG "flds (%eax); call *%ecx; movl 4(%esp),%eax; fstps 0x200(%eax); ret", "") \
	X(refuse_branch_to_byte_4, REFUSE, "A", 'v', "movl 4(%esp),%eax; 1: flds (%eax); fstps 0x200(%eax); decl 0x80(%eax); jns 1b; ret", "") \
	X(refuse_branch_to_byte_1, REFUSE, "A", 'v', "nop; 1: movl 4(%esp),%eax; flds (%eax); fstps 0x200(%eax); decl 0x80(%eax); jns 1b; ret", "") \
	X(refuse_branch_into_instruction, REFUSE, "A", 'v', ARG "flds (%eax); fstps 0x200(%eax); decl 0x80(%eax); jns .Lself+2; ret", "") \
	X(refuse_depth_mismatch, REFUSE, "A", 'v', ARG "flds (%eax); testb $1,0x80(%eax); je 1f; fldz; 1: fstps 0x200(%eax); ret", "") \
	X(refuse_loop_pushes, REFUSE, "A", 'v', ARG "movl $3,%ecx; 1: flds (%eax); decl %ecx; jne 1b; fstp %st(0); fstp %st(0); fstp %st(0); ret", "") \
	X(return_value_on_one_path, EITHER, "A", 'v', ARG "flds (%eax); testb $1,0x80(%eax); je 1f; ret; 1: fstps 0x200(%eax); ret", "") \
	X(refuse_return_two_values, REFUSE, "A", 'v', ARG "flds (%eax); flds 4(%eax); ret", "") \
	X(refuse_underflow, REFUSE, "A", 'v', ARG "flds (%eax); fstps 0x200(%eax); fstps 0x204(%eax); ret", "") \
	X(way_back, WAY_BACK, "A", 'v', ARG "flds (%eax); fmuls 4(%eax); fstps 0x200(%eax); jmp 9f; int3;" \
		"7: jne 6f; fld1; fstps 0x20c(%eax); 6: flds 8(%eax); fadds 4(%eax); fstps 0x204(%eax); ret; .p2align 4; 8: cmpl $5,0x84(%eax); flds 12(%eax); fmuls 8(%eax); fstps 0x208(%eax); jmp 7b", \
		"9: pusha; testb $1,0x80(%eax); popa; .byte 0x0f,0x85; .long 8b-1f; 1: .byte 0xe9; .long 7b-2f; 2:") \
	X(way_back_twice, WAY_BACK, "A", 'v', ARG "flds (%eax); fmuls 4(%eax); fstps 0x200(%eax); jmp 9f; int3;" \
		"7: cmpl $5,0x84(%eax); flds 8(%eax); fadds 4(%eax); fstps 0x204(%eax); jmp 5f; int3; 6: flds 12(%eax); fmuls 8(%eax); fstps 0x208(%eax); ret", \
		"9: cvtsd2ss 0x100(%eax),%xmm0; .byte 0xe9; .long 7b-2f; 2: 5: pusha; popa; .byte 0xe9; .long 6b-2f; 2:") \
	X(way_back_with_value, WAY_BACK | RESUMES, "A", 'v', ARG "flds (%eax); fmuls 4(%eax); fstps 0x200(%eax); jmp 9f; int3;" \
		"7: fadds 4(%eax); fstps 0x204(%eax); ret", "9: flds 8(%eax); .byte 0xe9; .long 7b-2f; 2:") \
	X(refuse_operand_below_stack, REFUSE, "A", 'v', ARG "flds (%eax); fadd %st(1),%st; fstps 0x200(%eax); ret", "") \
	X(refuse_overflow, REFUSE, "A", 'v', ARG "fldz;fldz;fldz;fldz;fldz;fldz;fldz;fldz;fldz; fstps 0x200(%eax);" \
		"fstp %st(0);fstp %st(0);fstp %st(0);fstp %st(0);fstp %st(0);fstp %st(0);fstp %st(0);fstp %st(0); ret", "") \
	X(refuse_jump_out_with_value, REFUSE, "A", 'v', ARG "flds (%eax); jmp 9f", "9: fstps 0x200(%eax); ret") \
	X(refuse_branch_out_with_value, REFUSE, "A", 'v', ARG "flds (%eax); testb $1,0x80(%eax); jne 9f; fstp %st(0); ret", "9: fstps 0x200(%eax); ret") \
	X(refuse_table_with_value, REFUSE, "A", 'v', ARG "flds (%eax); jmp *%ecx", "") \
	X(refuse_undefined_0f, REFUSE, "A", 'v', ARG "flds (%eax); .byte 0x0f,0x04; fstps 0x200(%eax); ret", "") \
	X(refuse_undefined_x87, REFUSE, "A", 'v', ARG "flds (%eax); .byte 0xd9,0xd1; fstps 0x200(%eax); ret", "") \
	X(refuse_undefined_x87_memory, REFUSE, "A", 'v', ARG "flds (%eax); .byte 0xdb,0x20; fstps 0x200(%eax); ret", "") \
	X(refuse_runs_off_the_end, REFUSE, "A", 'v', ARG "flds (%eax); fstps 0x200(%eax)", "ret") \
	X(refuse_cut_instruction, REFUSE, "A", 'v', ARG "flds (%eax); fstps 0x200(%eax); .byte 0xc7,0x80,0,0", "") \
	X(refuse_too_short, REFUSE, "", 'f', "fld1; ret", "")

#define ASM_NAMED(name, code) "\n.globl _x_at_" #name "\n_x_at_" #name ":\n" code "\n"
#define X_STUB(name, code) ASM_NAMED(name, code)
#define X_FAULT(name, code) ASM_NAMED(fault_##name, code)
__asm__(".text\n.code32\n_x_stubs:\n" STUB_LIST(X_STUB) FAULT_LIST(X_FAULT) "_x_stubs_end:\n");

// .Lself is set anew for each snippet, and the size table is built from local
// labels so that nothing here needs a relocation.
#define X_SNIP(name, flags, sig, ret, code, tail) \
	".p2align 4, 0x90\nLs_" #name ":\n.set .Lself, Ls_" #name "\n" code "\nLe_" #name ":\n" tail "\n"
#define X_SIZE(name, flags, sig, ret, code, tail) ".long Ls_" #name "-_x_snips, Le_" #name "-Ls_" #name "\n"
__asm__(".text\n.code32\n.p2align 4\n_x_snips:\n" SNIP_LIST(X_SNIP) "_x_snips_end:\n"
	".globl _x_sizes\n.p2align 2\n_x_sizes:\n" SNIP_LIST(X_SIZE) ".code64\n");
extern const uint32_t x_sizes[][2];

#define X_EXTERN(name, code) extern const uint8_t x_at_##name[];
#define X_EXTERN_FAULT(name, code) extern const uint8_t x_at_fault_##name[];
STUB_LIST(X_EXTERN)
FAULT_LIST(X_EXTERN_FAULT)
static const struct { const char *name; const uint8_t *code; } stubs[] = {
#define X_ROW(name, code) {#name, x_at_##name},
	STUB_LIST(X_ROW)
}, faults[] = {
#define X_ROW_FAULT(name, code) {#name, x_at_fault_##name},
	FAULT_LIST(X_ROW_FAULT)
};
#define COUNT(a) (sizeof(a) / sizeof *(a))
static g32 stub_address(const uint8_t *code) { return STUBS + (g32)(code - x_stubs); }

// ---- Cases -------------------------------------------------------------------

struct tcase {
	const char *name;
	uint32_t flags;
	const char *sig;	// arguments, see setup()
	char ret;		// v nothing, i eax, b al, f st0
	const char *globals;	// "symbol:count,..." of floats, or "counti" of ints
	g32 fn;
	uint32_t size;
	int image;		// 0 none, 1 hw, 2 client
	uint8_t b0, modrm;	// generated cases: the instruction, for the model
	uint16_t mem;
	uint8_t trunc;
};
static const struct tcase snippets[] = {
#define X_CASE(name, flags, sig, ret, code, tail) {#name, flags, sig, ret, NULL, 0, 0, 0, 0, 0, 0, 0},
	SNIP_LIST(X_CASE)
};

#define F(image, name, flags, sig, ret, globals) {name, flags, sig, ret, globals, 0, 0, image, 0, 0, 0, 0}
static const struct tcase functions[] = {
	F(1, "_VectorTransform", 0, "ppp", 'v', 0),
	F(1, "_VectorCompare", 0, "pp", 'i', 0),
	F(1, "_VectorMA", 0, "pfpp", 'v', 0),
	F(1, "__DotProduct", 0, "pp", 'f', 0),
	F(1, "__VectorSubtract", 0, "ppp", 'v', 0),
	F(1, "__VectorAdd", 0, "ppp", 'v', 0),
	F(1, "__VectorCopy", STRICT, "pp", 'v', 0),
	F(1, "_CrossProduct", 0, "ppp", 'v', 0),
	F(1, "_Length", 0, "p", 'f', 0),
	F(1, "_VectorNormalize", 0, "p", 'f', 0),
	F(1, "_VectorInverse", 0, "p", 'v', 0),
	F(1, "_VectorScale", 0, "pfp", 'v', 0),
	F(1, "_VectorMatrix", 0, "pppp", 'v', 0),
	F(1, "_VectorIRotate", 0, "ppp", 'v', 0),
	F(1, "_R_ConcatRotations", 0, "ppp", 'v', 0),
	F(1, "_R_ConcatTransforms", 0, "ppp", 'v', 0),
	F(1, "_anglemod", 0, "f", 'f', 0),
	F(1, "_NormalizeAngles", 0, "a", 'v', 0),
	F(1, "_InterpolateAngles", 0, "aapu", 'v', 0),
	F(1, "_AngleVectorsTranspose", 0, "appp", 'v', 0),
	F(1, "_AngleMatrix", 0, "ap", 'v', 0),
	F(1, "_AngleIMatrix", 0, "ap", 'v', 0),
	F(1, "_AngleQuaternion", 0, "ap", 'v', 0),
	F(1, "_QuaternionSlerp", 0, "ppup", 'v', 0),
	F(1, "_QuaternionMatrix", 0, "pp", 'v', 0),
	F(1, "_DoesSphereIntersect", 0, "pfpp", 'i', 0),
	F(1, "_BoxOnPlaneSide", RESUMES, "ppL", 'i', 0),
	F(1, "_SignbitsForPlane", 0, "p", 'i', 0),
	F(1, "_ProjectPointOnPlane", 0, "ppp", 'v', 0),
	F(1, "_BoundPoly", 0, "bppp", 'v', 0),
	F(1, "_Intersect", 0, "ppip", 'v', 0),
	F(1, "_RotatedBBox", 0, "ppapp", 'v', 0),
	F(1, "_ClipVelocity", 0, "pppf", 'i', 0),
	F(1, "_PM_GetModelBounds", STRICT, "ppp", 'v', 0),
	F(1, "_SV_MoveBounds", 0, "pppppp", 'v', 0),
	F(1, "_SV_CloseEnough", 0, "EEf", 'i', 0),
	F(1, "_SV_ReachedGoal", 0, "Epf", 'i', 0),
	F(1, "_CL_InterpolateVector", 0, "uppp", 'v', 0),
	F(1, "_R_StudioBoundVertex", 0, "ppcp", 'v', 0),
	F(1, "_R_StudioBoundBone", 0, "ppcp", 'v', 0),
	F(1, "_R_StudioCalcBonePosition", 0, "juBMnp", 'v', 0),
	F(1, "_SetBeamAttributes", 0, "pffffI", 'v', 0),
	F(1, "__Z12InterpTCoordiiiff", 0, "IIIff", 'f', 0),
	F(1, "__Z18ConvertRECToCGRectR6RECT_s", 0, "pr", 'v', 0),
	F(1, "__Z19ConvertCGRecttoRECTR6CGRect", 0, "pp", 'v', 0),
	F(1, "__Z19ScissorRect_TCoordsiiiiffffP6RECT_sP10TCoordRect", 0, "IIIIffffpp", 'b', "_g_bScissor:0"),
	F(1, "__Z19ScissorRect_TCoordsiiiiffffP6RECT_sP10TCoordRect", 0, "IIIIffffpp", 'b', "_g_bScissor:1,_g_ScissorRect:4"),
	F(1, "_WorldTransform", 0, "pp", 'v', "_gWorldToScreen:16,_gScreenToWorld:16"),
	F(1, "_ScreenTransform", 0, "pp", 'i', "_gWorldToScreen:16"),
	F(1, "_R_StudioTransformVector", 0, "pp", 'v', "_rotationmatrix:12"),
	F(1, "_R_StudioTransformAuxVert", 0, "pip", 'v', "_bonetransform:48"),
	F(1, "_AddLightBlend", GLOBALS, "uuuu", 'v', "_v_blend:4"),
	F(1, "_R_StudioLighting", 0, "pkip", 'v', "_v_lambert1:1,_r_shadelight:1,_r_ambientlight:1i,_r_plightvec:3,_r_blightvec:12,_lightgammatable:1024i"),
	F(1, "_R_StudioSetupLighting", GLOBALS, "s", 'v', "_bonetransform:48,_r_ambientlight:1,_r_shadelight:1,_r_plightvec:3,_r_blightvec:12,_r_colormix:3"),
	F(2, "__Z11AngleMatrixPKfPA4_f", 0, "ap", 'v', 0),
	F(2, "__Z15VectorTransformPKfPA4_fPf", 0, "ppp", 'v', 0),
	F(2, "__Z16ConcatTransformsPA4_fS0_S0_", 0, "ppp", 'v', 0),
	F(2, "__Z15AngleQuaternionPfS_", 0, "ap", 'v', 0),
	F(2, "__Z15QuaternionSlerpPfS_fS_", 0, "ppup", 'v', 0),
	F(2, "__Z16QuaternionMatrixPfPA4_f", 0, "pp", 'v', 0),
	F(2, "__ZN20CStudioModelRenderer16StudioSlerpBonesEPA4_fPA3_fS1_S3_f", 0, "Hppppu", 'v', 0),
	F(2, "__ZN20CStudioModelRenderer22StudioCalcBonePositionEifP13mstudiobone_tP13mstudioanim_tPfS4_", 0, "pjuBMnp", 'v', 0),
	F(2, "__ZN11cl_entity_sC2ERKS_", STRICT, "EE", 'v', 0),
	F(2, "__ZN11CBaseEntity8IsMovingEv", 0, "mz", 'i', 0),
	F(2, "__ZN11CHudMessage9FadeBlendEffff", 0, "pffff", 'f', 0),
	F(2, "__Z10MoveTowardfff", 0, "fff", 'f', 0),
	F(2, "__Z8AngleModf", 0, "f", 'f', 0),
	F(2, "__Z8SolveLSE6VectorS_S_S_PfS0_S0_", 0, "ppppppp", 'b', 0),
	F(2, "__Z20GetPointBetweenLinesR6VectorS_S_S_S_", 0, "ppppp", 'v', 0),
	F(2, "__ZN14CInterpolation22BezierInterpolatePointEfR6Vector", 0, "pup", 'v', 0),
	F(2, "_AngleVectors", 0, "appp", 'v', 0),
	F(2, "_AngleBetweenVectors", 0, "pp", 'f', 0),
	F(2, "_InterpolateAngles", 0, "aapu", 'v', 0),
	F(2, "_Distance", 0, "pp", 'f', 0),
	F(2, "_VectorNormalize", 0, "p", 'f', 0),
	F(2, "_VectorMatrix", 0, "pppp", 'v', 0),
	F(2, "_VectorCompare", 0, "pp", 'i', 0),
	F(2, "_PM_ClipVelocity", 0, "pppf", 'i', 0),
	F(2, "_PM_SplineFraction", 0, "uf", 'f', 0),
	F(2, "_PM_SimpleSpline", 0, "u", 'f', 0),
};

static struct tcase cases[2000];
static unsigned ncases;

// ---- Inputs ------------------------------------------------------------------

static uint32_t rng;
static uint32_t next(void)
{
	rng ^= rng << 13;
	rng ^= rng >> 17;
	rng ^= rng << 5;
	uint32_t mixed = rng * 0x9e3779bbu;	// the low bits of a plain xorshift are linear in the seed
	return mixed ^ mixed >> 15;
}
static double unit(void) { return (int32_t)next() / 0x1p31; }
static float bits_float(uint32_t b) { float f; memcpy(&f, &b, 4); return f; }
static double bits_double(uint64_t b) { double d; memcpy(&d, &b, 8); return d; }

static uint32_t float_bits(unsigned mode)
{
	static const uint32_t special[] = {
		0, 0x80000000, 0x3f800000, 0xbf800000, 0x3f000000, 0xbf000000, 0x3fc00000, 0x40200000,
		0x7f800000, 0xff800000, 0x7fc00000, 0xffc12345, 0x7f812345, 0x00000001, 0x807fffff, 0x00800000,
		0x7f7fffff, 0x4f000000, 0xcf000000, 0x4effffff, 0xcf000001, 0x46fffe00, 0x47000000, 0xc7000000,
		0xc7000100, 0x5f000000, 0xdf000000, 0x43340000, 0xc3340000, 0x43b40000, 0x34000000, 0x461c3c00,
	};
	float f;
	uint32_t b;
	switch (mode % 8) {
	case 0: case 1: f = unit() * 4096; break;		// world coordinates
	case 2: f = unit() * 400; break;			// angles, velocities
	case 3: f = unit(); break;				// normals, fractions
	case 4: f = (int)(next() % 9 - 4); break;		// many equal values
	case 5: return special[next() % COUNT(special)];
	case 6: return next();
	default: return float_bits(next() % 7);
	}
	memcpy(&b, &f, 4);
	return b;
}

static uint64_t double_bits(unsigned mode, int full)
{
	static const uint64_t special[] = {
		0x41dfffffffc00000, 0x41dfffffffe00000, 0x41dfffffffdfffff, 0x41e0000000000000, 0xc1e0000000000000,
		0xc1e0000000100000, 0xc1e0000000200000, 0xc1dfffffffffffff, 0x40dfffc000000000, 0x40dfffdfffffffff,
		0x40dfffe000000000, 0x40e0000000000000, 0xc0e0000000000000, 0xc0e0001000000000, 0xc0e0002000000000,
		0x43dfffffffffffff, 0x43e0000000000000, 0xc3e0000000000000, 0xc3e0000000000001, 0x3fdfffffffffffff,
		0x3fe0000000000000, 0x3ff8000000000000, 0x4004000000000000, 0xbfe0000000000000, 0x4340000000000001,
		0x40f0000000000000, 0x41f0000000000000, 0x7ff0000000000000, 0xfff0000000000000, 0x7ff8000000000000,
		0xfff8000000012345, 0x7ff4000000000000, 0x47efffffe0000000, 0x47efffffefffffff, 0x47effffff0000000,
		0x36a0000000000000, 0x3690000000000000, 0x3690000000000001, 0x380fffffe0000000, 0x380ffffff0000000,
	}, extreme[] = {
		0x7fefffffffffffff, 0x0010000000000000, 0x0000000000000001, 0x800fffffffffffff, 0x000fffffffffffff,
	};
	double d;
	uint64_t b;
	switch (mode % 8) {
	case 0: d = unit() * 4096 + unit() * 0x1p-20; break;
	case 1: d = (int)(next() % 41 - 20) + 0.5 * (next() % 2); break;	// rounding ties
	case 2: d = (double)bits_float(float_bits(next() % 7)); break;
	case 3: d = ldexp(unit() + unit() * 0x1p-31, (int)(next() % 70)); break;	// around the integer limits
	case 4: d = (int)(next() % 3) - 1; break;
	case 5:
		if (full && next() % 4 == 0) return extreme[next() % COUNT(extreme)];
		return special[next() % COUNT(special)];
	case 6:
		b = (uint64_t)next() << 32 | next();
		// Without extremes a product of four stays inside the range of a double.
		if (!full) b = (b & 0x800fffffffffffff) | (uint64_t)(1023 - 250 + next() % 500) << 52;
		return b;
	default: return double_bits(next() % 7, full);
	}
	memcpy(&b, &d, 8);
	return b;
}

static void fill_typed(uint8_t *a, unsigned i, uint32_t flags)
{
	uint32_t *w = (uint32_t *)a;
	for (int k = 0; k < 32; k++) w[k] = float_bits(i);
	for (int k = 0; k < 8; k++) w[0x20 + k] = next() % 4;
	for (int k = 0; k < 8; k++) w[0x28 + k] = next() % 2 ? next() : next() % 2 ? next() % 1000 - 500 : 0x7fffffffu + next() % 3;
	for (int k = 0; k < 8; k++) w[0x30 + k] = next() % 2 ? next() : (uint32_t)(next() % 7 - 3);
	for (int k = 0; k < 4; k++) {
		int64_t v = (int64_t)((uint64_t)next() << 32 | next()) >> next() % 64;
		memcpy(a + 0xe0 + 8 * k, &v, 8);
	}
	uint64_t *d = (uint64_t *)(a + 0x100);
	for (int k = 0; k < 16; k++) d[k] = k && next() % 5 == 0 ? d[next() % k] : double_bits(i, flags & FULL);
	for (int k = 0; k < 4; k++) {
		long double t = bits_double(double_bits(i, 0));
		if (flags & WIDE) t += t * (long double)unit() * 0x1p-53L;
		memset(a + 0x180 + 16 * k, 0, 16);
		memcpy(a + 0x180 + 16 * k, &t, 10);
	}
	memset(a + 0x1c0, 0x5a, SNIP_USED - 0x1c0);
}

// Fill the arena and the argument block for input i. Returns the arena bytes
// in use. Pointers get 0x100 bytes of floats each unless the letter says more.
static uint32_t setup(const struct tcase *c, unsigned i)
{
	rng = 0x9e3779b9u * (i + 1) ^ (uint32_t)(c - cases) * 0x85ebca6bu;
	if (!rng) rng = 1;
	next(), next();
	uint8_t *arena = G2H(ARENA);
	uint32_t *arg = G2H(STACK_TOP);
	uint32_t used = 0;
	memset(arg, 0, 64);
	for (const char *s = c->sig; *s; s++, arg++) {
		uint32_t len = *s == 'E' ? 0xc00 : *s == 'A' ? SNIP_USED : 0x100;
		uint8_t *p = arena + used;
		uint32_t *w = (uint32_t *)p;
		switch (*s) {
		case 'f': *arg = float_bits(i); continue;
		case 'u': {
			float f = (unit() + 1) / 2;
			if (next() % 4) memcpy(arg, &f, 4);
			else *arg = float_bits(i);
			continue;
		}
		case 'i': *arg = next() % 4; continue;
		case 'k': *arg = next() % 5 - 1; continue;
		case 'j': *arg = next() % 3; continue;
		case 'b': *arg = next() % 6; continue;
		case 'I': *arg = next() % 10000 - 5000; continue;
		case 'e': {
			*arg = EDGE_END;
			uint32_t *edge = G2H(EDGE_END - 16);
			for (int k = 0; k < 4; k++) edge[k] = float_bits(i);
			continue;
		}
		}
		*arg = ARENA + used;
		used += len;
		assert(used <= ARENA_MAX);
		if (*s == 'A') { fill_typed(p, i, c->flags); continue; }
		for (uint32_t k = 0; k < len / 4; k++) w[k] = float_bits(i);
		switch (*s) {
		case 'E': break;
		case 'n': if (next() % 2) *arg = 0; break;	// may be null; the space stays reserved
		case 'p':		// sometimes zero, or equal or nearly equal to the previous vector
			if (next() % 8 == 0) memset(w, 0, 12);
			else if (s > c->sig && s[-1] == 'p' && next() % 8 == 0) {
				memcpy(w, w - 0x40, 0x100);
				if (next() % 2) w[next() % 3] = float_bits(i);
			}
			break;
		case 'z': for (uint32_t k = 0; k < len / 4; k++) if (next() % 4) w[k] = next() % 2 << 31; break;
		case 'a':		// angles: finite and moderate most of the time
			if (i % 8 == 1) { for (int k = 0; k < 3; k++) { float f = (int)(next() % 9 - 4) * 90; memcpy(w + k, &f, 4); } break; }
			if (i % 4) for (int k = 0; k < 3; k++) { float f = unit() * 720; memcpy(w + k, &f, 4); }
			break;
		case 'r': for (int k = 0; k < 4; k++) w[k] = next() % 10000 - 5000; break;
		case 'c': w[0] = next() % 2; break;
		case 'm': w[1] = ARENA + used; break;	// points at the next argument
		case 'L': p[16] = next() % 6; p[17] = next() % 8; break;
		case 'B': for (int k = 0; k < 6; k++) w[10 + k] = next() % 5 - 1; break;
		case 'H': w[0x10] = *arg + 0x60; w[(0x60 + 0x8c) / 4] = next() % 4; break;
		case 's': w[0] = next() % 256; w[1] = next() % 256; w[5] = *arg + 0x40; break;
		case 'M':		// mstudioanim_t: six offsets to run-length spans of shorts
			for (int k = 0; k < 6; k++) {
				uint32_t at = 16 + 36 * k;
				((uint16_t *)p)[k] = next() % 4 ? at : 0;
				for (int span = 0; span < 4; span++) {
					unsigned valid = 1 + next() % 3;
					p[at] = valid, p[at + 1] = valid + next() % 3;
					for (unsigned v = 0; v < valid; v++) {
						int16_t value = next() % 4001 - 2000;
						memcpy(p + at + 2 + 2 * v, &value, 2);
					}
					at += 2 + 2 * valid;
				}
			}
			break;
		default: assert(!"unknown argument letter");
		}
	}
	return used;
}

// ---- Images ------------------------------------------------------------------

struct loaded {
	const char *path;
	g32 base;
	struct nlist *syms;
	uint32_t nsyms, text_addr, text_size, data_addr, data_size;
	const char *strings;
	uint8_t *pristine, *after;
} images[3];

static g32 image_symbol(const struct loaded *m, const char *name)
{
	for (uint32_t i = 0; i < m->nsyms; i++)
		if (!(m->syms[i].n_type & N_STAB) && (m->syms[i].n_type & N_TYPE) == N_SECT &&
		    !strcmp(m->strings + m->syms[i].n_un.n_strx, name))
			return m->base + m->syms[i].n_value;
	return 0;
}

static void load_image(struct loaded *m, const char *dir, const char *path, g32 base)
{
	char full[1024];
	snprintf(full, sizeof full, "%s/%s", dir, path);
	int fd = open(full, O_RDONLY);
	if (fd < 0) { perror(full); exit(1); }
	size_t length = lseek(fd, 0, SEEK_END);
	uint8_t *file = mmap(NULL, length, PROT_READ, MAP_PRIVATE, fd, 0);
	assert(file != MAP_FAILED);
	close(fd);
	const struct fat_header *fat = (void *)file;
	if (fat->magic == FAT_CIGAM) {
		const struct fat_arch *arch = (const void *)(fat + 1);
		for (uint32_t i = 0; i < ntohl(fat->nfat_arch); i++)
			if (ntohl(arch[i].cputype) == CPU_TYPE_I386) { file += ntohl(arch[i].offset); break; }
	}
	const struct mach_header *mh = (void *)file;
	if (mh->magic != MH_MAGIC || mh->cputype != CPU_TYPE_I386) {
		fprintf(stderr, "%s has no i386 code\n", full);
		exit(1);
	}
	m->path = path, m->base = base;
	assert(mmap(G2H(base), IMAGE_MAX, PROT_READ | PROT_WRITE | PROT_EXEC,
		MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0) == G2H(base));
	const struct section *pointers[8];
	unsigned npointers = 0;
	const uint32_t *indirect = NULL;
	const struct load_command *lc = (const void *)(mh + 1);
	for (uint32_t i = 0; i < mh->ncmds; i++, lc = (const void *)((const uint8_t *)lc + lc->cmdsize)) {
		if (lc->cmd == LC_SEGMENT) {
			const struct segment_command *seg = (const void *)lc;
			assert(seg->vmaddr + seg->vmsize <= IMAGE_MAX);
			memcpy(G2H(base + seg->vmaddr), file + seg->fileoff, seg->filesize);
			if (!strcmp(seg->segname, SEG_DATA)) m->data_addr = base + seg->vmaddr, m->data_size = seg->vmsize;
			const struct section *sec = (const void *)(seg + 1);
			for (uint32_t s = 0; s < seg->nsects; s++, sec++) {
				if (!strcmp(sec->sectname, SECT_TEXT)) m->text_addr = sec->addr, m->text_size = sec->size;
				uint32_t type = sec->flags & SECTION_TYPE;
				if (type == S_NON_LAZY_SYMBOL_POINTERS || type == S_LAZY_SYMBOL_POINTERS) {
					assert(npointers < COUNT(pointers));
					pointers[npointers++] = sec;
				}
				// Stubs are "jmp *absolute" and need the slide added.
				if (type == S_SYMBOL_STUBS)
					for (uint32_t at = 0; at < sec->size; at += sec->reserved2) {
						uint8_t *stub = G2H(base + sec->addr + at);
						assert(stub[0] == 0xff && stub[1] == 0x25);
						*(g32 *)(stub + 2) += base;
					}
			}
		} else if (lc->cmd == LC_SYMTAB) {
			const struct symtab_command *sym = (const void *)lc;
			m->syms = (void *)(file + sym->symoff), m->nsyms = sym->nsyms;
			m->strings = (const char *)file + sym->stroff;
		} else if (lc->cmd == LC_DYSYMTAB) {
			indirect = (void *)(file + ((const struct dysymtab_command *)lc)->indirectsymoff);
		}
	}
	// Bind just enough: this image's own symbols, the imports with a stub, and
	// a page of zeros for the rest.
	for (unsigned s = 0; s < npointers; s++)
		for (uint32_t k = 0; k < pointers[s]->size / 4; k++) {
			g32 *slot = G2H(base + pointers[s]->addr + 4 * k);
			uint32_t index = indirect[pointers[s]->reserved1 + k];
			if (index & (INDIRECT_SYMBOL_LOCAL | INDIRECT_SYMBOL_ABS)) { if (*slot) *slot += base; continue; }
			const struct nlist *n = m->syms + index;
			*slot = ZERO;
			if ((n->n_type & N_TYPE) == N_SECT) *slot = base + n->n_value;
			else for (unsigned j = 0; j < COUNT(stubs); j++)
				if (!strcmp(m->strings + n->n_un.n_strx, stubs[j].name)) *slot = stub_address(stubs[j].code);
		}
	m->pristine = malloc(m->data_size);
	m->after = malloc(m->data_size);
	memcpy(m->pristine, G2H(m->data_addr), m->data_size);
}

static uint32_t function_size(const struct loaded *m, g32 fn)
{
	uint32_t at = fn - m->base, end = m->text_addr + m->text_size;
	for (uint32_t i = 0; i < m->nsyms; i++)
		if (!(m->syms[i].n_type & N_STAB) && (m->syms[i].n_type & N_TYPE) == N_SECT &&
		    m->syms[i].n_value > at && m->syms[i].n_value < end) end = m->syms[i].n_value;
	return end - at;
}

// Globals a case reads or writes. They are refilled before every call and
// compared with the arena after it.
static struct { g32 at; int count, integers; } seeds[16];
static unsigned nseeds;

static void find_globals(const struct tcase *c)
{
	struct loaded *m = &images[c->image];
	if (c->flags & GLOBALS) memcpy(G2H(m->data_addr), m->pristine, m->data_size);
	nseeds = 0;
	for (const char *s = c->globals; s && *s;) {
		char name[128];
		int count, used;
		if (sscanf(s, "%127[^:]:%d%n", name, &count, &used) != 2) abort();
		g32 at = image_symbol(m, name);
		if (!at) { fprintf(stderr, "%s: no symbol %s\n", c->name, name); exit(1); }
		assert(nseeds < COUNT(seeds));
		seeds[nseeds].at = at, seeds[nseeds].count = count;
		s += used;
		seeds[nseeds++].integers = *s == 'i';
		if (*s == 'i') s++;
		if (*s == ',') s++;
	}
	if (!strcmp(c->name, "_R_StudioSetupLighting")) {
		// pstudiohdr: a header with four bones
		*(g32 *)G2H(image_symbol(m, "_pstudiohdr")) = ZERO + 0x100;
		*(uint32_t *)G2H(ZERO + 0x100 + 0x8c) = 4;
	}
}

static uint32_t prepare(const struct tcase *c, unsigned i)
{
	uint32_t used = setup(c, i);
	for (unsigned s = 0; s < nseeds; s++) {
		uint32_t *w = G2H(seeds[s].at);
		if (!seeds[s].count) *w = 0;
		for (int k = 0; k < seeds[s].count; k++)
			w[k] = seeds[s].integers ? next() % 256 : float_bits(i % 8 < 5 ? i : next() % 4);
	}
	return used;
}

static uint32_t gather(uint32_t used)
{
	for (unsigned s = 0; s < nseeds; s++) {
		uint32_t len = seeds[s].count * 4;
		assert(used + len <= ARENA_MAX);
		memcpy(G2H(ARENA + used), G2H(seeds[s].at), len);
		used += len;
	}
	return (used + 7) & ~7u;
}

// ---- Execution ---------------------------------------------------------------

struct outcome {
	uint32_t eax, edx, saved[4], esp, eflags, mxcsr;
	uint16_t cw, tags;
	uint8_t top, st0[10];
	int signal;
};

extern const uint8_t t_start[], t_end[], t_call32[], t_cs32[], t_tsd_off[];
static uint64_t (*call32)(g32 ip, g32 stack, double *st0);
static pthread_key_t tsd;
static sigjmp_buf escape;
static volatile sig_atomic_t in_guest;
static volatile uint64_t guest_runs;
static struct ctx *ctx;

static void on_signal(int sig, siginfo_t *info, void *context)
{
	(void)context;
	static uint64_t last;
	if (sig == SIGALRM) {
		uint64_t runs = guest_runs;
		int stuck = in_guest && runs == last;
		last = runs;
		if (!stuck) return;
	} else if (!in_guest) {
		fprintf(stderr, "signal %d at %p outside guest code\n", sig, info->si_addr);
		_exit(3);
	}
	in_guest = 0;
	siglongjmp(escape, sig);
}

static void init_guest(void)
{
	assert(mmap(G2H(CTX), SCRATCH_END - CTX, PROT_READ | PROT_WRITE | PROT_EXEC,
		MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0) == G2H(CTX));
	union ldt_entry entry = {0};
	entry.code.limit00 = 0xffff;
	entry.code.limit16 = 0xf;
	entry.code.type = DESC_CODE_READ;
	entry.code.dpl = 3;
	entry.code.present = 1;
	entry.code.opsz = 1;
	entry.code.granular = 1;
	int selector = -1;
	for (int i = 16; i < 8192 && selector < 0; i++) selector = i386_set_ldt(i, &entry, 1);
	assert(selector >= 0 && !pthread_key_create(&tsd, NULL));
	assert(t_end - t_start <= RUNNER - TRAMP);
	memcpy(G2H(TRAMP), t_start, t_end - t_start);
	*(uint16_t *)G2H(TRAMP + (t_cs32 - t_start)) = selector << 3 | 7;
	*(uint64_t *)G2H(TRAMP + (t_tsd_off - t_start)) = tsd * 8;
	call32 = G2H(TRAMP + (g32)(t_call32 - t_start));
	assert(x_runner_end - x_runner <= STUBS - RUNNER && x_stubs_end - x_stubs <= SNIPS - STUBS);
	assert(x_snips_end - x_snips <= GEN - SNIPS);
	memcpy(G2H(RUNNER), x_runner, x_runner_end - x_runner);
	memcpy(G2H(STUBS), x_stubs, x_stubs_end - x_stubs);
	memcpy(G2H(SNIPS), x_snips, x_snips_end - x_snips);
	assert(!mprotect(G2H(EDGE_END), 0x1000, PROT_NONE));
	ctx = G2H(CTX);
	ctx->default_mxcsr = 0x1f80;
	ctx->game_cw = 0x23f;

	stack_t alternate = {.ss_sp = malloc(1 << 18), .ss_size = 1 << 18};
	assert(!sigaltstack(&alternate, NULL));
	struct sigaction action = {.sa_sigaction = on_signal, .sa_flags = SA_SIGINFO | SA_ONSTACK | SA_NODEFER | SA_RESTART};
	static const int signals[] = {SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGTRAP, SIGALRM};
	for (unsigned i = 0; i < COUNT(signals); i++) assert(!sigaction(signals[i], &action, NULL));
}

static void watch(int milliseconds)
{
	struct timeval t = {milliseconds / 1000, milliseconds % 1000 * 1000};
	setitimer(ITIMER_REAL, &(struct itimerval){t, t}, NULL);
}

static const uint32_t sentinels[7] = {0xeeee0001, 0xeeee0002, 0xeeee0003, 0xb0b0b0b1, 0x51515151, 0xd1d1d1d1, 0xbebebeb1};

static void run(g32 fn, uint16_t cw, struct outcome *o)
{
	ctx->fn = fn;
	ctx->esp = STACK_TOP;
	ctx->cw = cw;
	ctx->mxcsr = 0x1f80;
	memcpy(ctx->in, sentinels, sizeof sentinels);
	memset(o, 0, sizeof *o);
	void *outer = pthread_getspecific(tsd);
	int sig = sigsetjmp(escape, 0);
	if (!sig) {
		guest_runs++;
		in_guest = 1;
		call32(RUNNER, STACK - 0x100 + 0x8000, NULL);
		in_guest = 0;
	} else {
		pthread_setspecific(tsd, outer);
		__asm__ volatile("cld; fninit");
		_mm_setcsr(0x1f80);
		o->signal = sig;
		return;
	}
	o->eax = ctx->out[0];
	o->edx = ctx->out[2];
	memcpy(o->saved, ctx->out + 3, sizeof o->saved);
	o->esp = ctx->out[7];
	o->eflags = ctx->eflags & 0x400;
	o->mxcsr = ctx->out_mxcsr & 0xffc0;
	o->cw = ctx->fenv[0];
	o->top = ctx->fenv[1] >> 11 & 7;
	o->tags = ctx->fenv[2];
	if (o->tags != 0xffff) memcpy(o->st0, ctx->st0, 10);
}

// ---- Comparison --------------------------------------------------------------

static uint64_t payload_differences;
static int is_nan32(uint32_t b) { return (b & 0x7fffffff) > 0x7f800000; }
static int is_nan64(uint64_t b) { return (b & 0x7fffffffffffffff) > 0x7ff0000000000000; }

// First differing word, or -1. Two NaNs match unless strict.
static int differ(const void *va, const void *vb, uint32_t len, int strict)
{
	const uint32_t *a = va, *b = vb;
	if (!memcmp(a, b, len)) return -1;
	for (uint32_t i = 0; i < len / 4; i++) {
		if (a[i] == b[i]) continue;
		if (strict) return i;
		uint64_t da, db;
		memcpy(&da, a + (i & ~1u), 8);
		memcpy(&db, b + (i & ~1u), 8);
		if (!(is_nan32(a[i]) && is_nan32(b[i])) && !(is_nan64(da) && is_nan64(db))) return i;
		payload_differences++;
	}
	return -1;
}

static const char *compare_outcome(const struct tcase *c, uint16_t cw, const struct outcome *a, const struct outcome *b)
{
	static char text[160];
	if (b->signal == SIGALRM) return "never returned";
	if (b->signal) { snprintf(text, sizeof text, "crashed with signal %d", b->signal); return text; }
	static const char *names[] = {"ebx", "esi", "edi", "ebp"};
	for (int i = 0; i < 4; i++)
		if (b->saved[i] != sentinels[3 + i]) {
			snprintf(text, sizeof text, "%s changed to %#x", names[i], b->saved[i]);
			return text;
		}
	if (b->esp != a->esp) return "different stack pointer at return";
	if ((b->cw ^ cw) & ~0x40) {	// bit 6 always reads as 1
		snprintf(text, sizeof text, "control word left at %#x", b->cw);
		return text;
	}
	if (b->mxcsr != (0x1f80 & 0xffc0)) return "MXCSR control bits changed";
	if (b->eflags) return "direction flag left set";
	int depth = c->ret == 'f';
	if (b->top != (8 - depth) % 8 || b->tags != a->tags)
		if (b->top != a->top || (b->tags == 0xffff) != (a->tags == 0xffff)) {
			snprintf(text, sizeof text, "x87 top %u tags %#x at return, expected top %u tags %#x", b->top, b->tags, a->top, a->tags);
			return text;
		}
	uint32_t mask = c->ret == 'i' ? ~0u : c->ret == 'b' ? 0xff : 0;
	if ((a->eax ^ b->eax) & mask) {
		snprintf(text, sizeof text, "returned eax %#x, original %#x", b->eax, a->eax);
		return text;
	}
	if (a->tags != 0xffff && memcmp(a->st0, b->st0, 10)) {
		long double x = 0, y = 0;
		memcpy(&x, a->st0, 10), memcpy(&y, b->st0, 10);
		if (isnan(x) && isnan(y) && !(c->flags & STRICT)) payload_differences++;
		else {
			snprintf(text, sizeof text, "returned st0 %La, original %La", y, x);
			return text;
		}
	}
	return NULL;
}

// ---- Batches -----------------------------------------------------------------

enum { NCW = 6 };
static const struct { uint16_t cw; int share; } words[NCW] = {	// share: 1/n of the runs
	{0x23f, 1}, {0x37f, 4}, {0x33f, 8}, {0x63f, 8}, {0x03f, 8}, {0xe3f, 8},
};
struct reference { unsigned n; uint32_t used; struct outcome *out; uint8_t *mem; };
static struct reference refs[NCW];
static unsigned runs = 1500, precision_sensitive;
static const char *only;
int verbose;

static void data_snapshot(const struct tcase *c)
{
	if (c->flags & GLOBALS) memcpy(images[c->image].after, G2H(images[c->image].data_addr), images[c->image].data_size);
}

// Record the original. A crash here is a mistake in this file.
static int record(const struct tcase *c, unsigned n0, unsigned nwords)
{
	for (unsigned w = nwords; w-- > 0;) {
		struct reference *r = &refs[w];
		free(r->out), free(r->mem);
		r->n = n0 / words[w].share;
		find_globals(c);
		r->used = gather(setup(c, 0));
		r->out = malloc((r->n + 1) * sizeof *r->out);
		r->mem = malloc((r->n + 1) * r->used + 1);
		for (unsigned i = 0; i < r->n; i++) {
			uint32_t used = prepare(c, i);
			run(c->fn, words[w].cw, &r->out[i]);
			assert(gather(used) == r->used);
			if (r->out[i].signal) {
				printf("BROKEN CASE %s: the original got signal %d on input %u\n", c->name, r->out[i].signal, i);
				return 0;
			}
			const char *what = compare_outcome(c, words[w].cw, &r->out[i], &r->out[i]);
			if (what) { printf("BROKEN CASE %s: the original: %s\n", c->name, what); return 0; }
			memcpy(r->mem + i * r->used, G2H(ARENA), r->used);
		}
	}
	data_snapshot(c);	// the 0x23f batch ran last
	if (nwords > 1)
		for (unsigned i = 0; i < refs[1].n; i++)
			if (memcmp(refs[0].mem + i * refs[0].used, refs[1].mem + i * refs[1].used, refs[0].used) ||
			    memcmp(refs[0].out[i].st0, refs[1].out[i].st0, 10)) { precision_sensitive++; break; }
	return 1;
}

static void describe(const struct tcase *c, unsigned i, int word, uint32_t was, uint32_t is)
{
	uint32_t used = prepare(c, i);
	gather(used);
	if (word >= 0) {
		printf("    arena+%#x: got %08x (%a), original %08x (%a)\n", word * 4, is, bits_float(is), was, bits_float(was));
		const uint32_t *w = G2H(ARENA);
		int even = word & ~1;
		printf("    before the call: %08x (%a); word pair as int64/double before: %08x%08x\n", w[word], bits_float(w[word]), w[even + 1], w[even]);
	}
	const uint32_t *arg = G2H(STACK_TOP);
	for (const char *s = c->sig; *s; s++, arg++) {
		printf("    arg %c = %08x", *s, *arg);
		if (strchr("fu", *s)) printf(" (%a)", bits_float(*arg));
		if (*arg >= ARENA && *arg < ARENA + used) {
			const uint32_t *p = G2H(*arg);
			if (*s == 'A') {
				printf("\n      float ");
				for (int k = 0; k < 7; k++) printf(" %08x(%g)", p[k], bits_float(p[k]));
				printf("\n      int   ");
				for (int k = 0; k < 4; k++) printf(" %d", p[0x20 + k]);
				printf(" | %d %d | short %d %d %d", p[0x28], p[0x29], (int16_t)p[0x30], (int16_t)(p[0x30] >> 16), (int16_t)p[0x31]);
				printf(" | int64 %lld\n      double", *(const long long *)(p + 0x38));
				for (int k = 0; k < 10; k++) printf(" %a", ((const double *)(p + 0x40))[k]);
			} else
				for (int k = 0; k < 12; k++) printf(" %a", bits_float(p[k]));
		}
		printf("\n");
	}
}

// Run the candidate over the recorded inputs. Returns 1 if nothing differs.
static int check(const struct tcase *c, g32 fn, const char *phase, unsigned first, unsigned last, int quiet)
{
	for (unsigned w = last; w-- > first;) {
		const struct reference *r = &refs[w];
		find_globals(c);
		for (unsigned i = 0; i < r->n; i++) {
			struct outcome o;
			uint32_t used = prepare(c, i);
			run(fn, words[w].cw, &o);
			gather(used);
			const char *what = compare_outcome(c, words[w].cw, &r->out[i], &o);
			int word = -1;
			uint32_t was = 0, is = 0;
			if (!what && (word = differ(r->mem + i * r->used, G2H(ARENA), r->used, c->flags & STRICT)) >= 0) {
				what = "different memory";
				memcpy(&was, r->mem + i * r->used + 4 * word, 4);
				memcpy(&is, G2H(ARENA + 4 * word), 4);
			}
			if (!what) continue;
			if (!quiet) {
				printf("MISMATCH %s (%s, control word %#x, input %u): %s\n", c->name, phase, words[w].cw, i, what);
				describe(c, i, word, was, is);
			}
			return 0;
		}
		if (w == 0 && c->flags & GLOBALS) {
			const struct loaded *m = &images[c->image];
			int word = differ(m->after, G2H(m->data_addr), m->data_size & ~7u, 0);
			if (word >= 0) {
				if (!quiet) printf("MISMATCH %s (%s): global at %s+%#x\n", c->name, phase, m->path, m->data_addr - m->base + 4 * word);
				return 0;
			}
		}
	}
	return 1;
}

// ---- Generated cases ---------------------------------------------------------
//
// Seven doubles on the stack, flags from an integer compare, one instruction,
// then all condition codes and the whole stack are stored.

static uint8_t covered[8][256];		// by instruction form, see FORMS
static uint8_t *emit_at;
static void emit(const char *hex)
{
	for (unsigned v; *hex; hex += 2) {
		while (*hex == ' ') hex++;
		sscanf(hex, "%2x", &v);
		*emit_at++ = v;
	}
}
static void emit8(uint32_t v) { *emit_at++ = v; }
static void emit32(uint32_t v) { memcpy(emit_at, &v, 4); emit_at += 4; }

static int depth_change(uint8_t b0, uint8_t m)
{
	int reg = m >> 3 & 7;
	if (m < 0xc0) {
		if (b0 == 0xd9) return reg == 0 ? 1 : reg == 3 ? -1 : 0;
		if (b0 == 0xdb) return reg == 0 || reg == 5 ? 1 : reg == 3 || reg == 7 ? -1 : 0;
		if (b0 == 0xdd) return reg == 0 ? 1 : reg == 3 ? -1 : 0;
		if (b0 == 0xdf) return reg == 0 || reg == 5 ? 1 : reg == 3 || reg == 7 ? -1 : 0;
		return 0;
	}
	if (b0 == 0xd9) return reg == 0 || reg == 5 ? 1 : 0;
	return b0 == 0xde || b0 == 0xdf || (b0 == 0xdd && reg == 3) ? -1 : 0;
}

enum { DEPTH = 7, MEM_OUT = 0x240, STACK_OUT = 0x280, FLAGS_OUT = 0x220, ADDRESSINGS = 9 };

static void generate(uint8_t b0, uint8_t modrm, int addressing, int trunc, uint32_t flags)
{
	static uint8_t *cursor;
	if (!cursor) cursor = G2H(GEN);
	emit_at = cursor;
	int memory = modrm < 0xc0, reg = modrm >> 3 & 7;
	int store = memory && (b0 & 1) && b0 != 0xd8 && (reg == 2 || reg == 3 || reg == 7);
	uint32_t m = 0;
	if (memory) {
		m = b0 == 0xd8 || b0 == 0xd9 ? 8 : b0 == 0xdc || b0 == 0xdd ? 0x148 : b0 == 0xda || b0 == 0xdb ? 0xa4 : 0xc4;
		if (b0 == 0xdb && reg == 5) m = 0x180;
		if (b0 == 0xdf && reg == 5) m = 0xe8;
		if (store) m = MEM_OUT;
	}
	emit("5589E583EC188B4508");			// frame; mov 8(ebp),eax
	for (int k = DEPTH - 1; k >= 0; k--) emit("DD80"), emit32(0x100 + 8 * k);
	if (trunc) emit("D97DFE 668B55FE 66C745FE7F0C D96DFE 668955FE");
	int on_stack = memory && addressing >= 7;
	if (on_stack && !store) for (int k = 0; k < 3; k++) emit("8B90"), emit32(m + 4 * k), emit("895424"), emit8(4 * k);
	switch (memory ? addressing : -1) {
	case 0: emit("8D88"); emit32(m); break;					// lea m(eax),ecx
	case 1: emit("8D88"); emit32(m - 16); break;
	case 3: emit("B9"); emit32(m); break;					// mov m,ecx
	case 4: emit("B9"); emit32((int)(m - 16) / 4); break;
	case 5: emit("B901000000"); break;
	case 8: emit("8D4DE8"); break;						// ecx = esp
	}
	emit("8B90"), emit32(0x80), emit("3B90"), emit32(0x84);			// cmp
	emit8(b0);
	uint8_t field = reg << 3;
	switch (memory ? addressing : -1) {
	case -1: emit8(modrm); break;
	case 0: emit8(field | 1); break;					// (ecx)
	case 1: emit8(0x41 | field); emit8(16); break;				// disp8(ecx)
	case 2: emit8(0x80 | field); emit32(m); break;				// disp32(eax)
	case 3: emit8(field | 4); emit8(0x08); break;				// (eax,ecx)
	case 4: emit8(0x44 | field); emit8(0x88); emit8(16); break;		// disp8(eax,ecx,4)
	case 5: emit8(0x84 | field); emit8(0xc8); emit32(m - 8); break;		// disp32(eax,ecx,8)
	case 6: emit8(field | 5); emit32(ARENA + m); break;			// absolute
	case 7: emit8(field | 4); emit8(0x24); break;				// (esp)
	case 8: emit8(0x45 | field); emit8(0xe8); break;			// disp8(ebp), the same slot
	}
	for (int cc = 0; cc < 16; cc++) emit("0F"), emit8(0x90 | cc), emit8(0x80), emit32(FLAGS_OUT + cc);
	if (trunc) emit("D96DFE");
	if (on_stack && store) {
		int size = b0 == 0xdd || (b0 == 0xdf && reg == 7) ? 8 : b0 == 0xdf ? 2 : b0 == 0xdb && reg == 7 ? 10 : 4;
		for (int k = 0; k < size; k += 2) emit("668B5424"), emit8(k), emit("668990"), emit32(MEM_OUT + k);
	}
	int left = DEPTH + depth_change(b0, modrm);
	for (int k = 0; k < left; k++) emit("DD98"), emit32(STACK_OUT + 8 * k);
	emit("89EC5DC3");

	struct tcase *c = &cases[ncases++];
	assert(ncases <= COUNT(cases));
	char name[64];
	snprintf(name, sizeof name, "op_%02x%02x%s", b0, memory ? field : modrm, trunc ? "_trunc" : "");
	if (memory) snprintf(name + strlen(name), 16, "_addr%d", addressing);
	*c = (struct tcase){strdup(name), flags, "A", 'v', NULL, (g32)(uintptr_t)cursor, (uint32_t)(emit_at - cursor), 0, b0, memory ? field : modrm, m, trunc};
	cursor = (uint8_t *)(((uintptr_t)emit_at + 15) & ~15ul);
	assert((uintptr_t)cursor < GEN_END);
}

// Every x87 form in hw.dylib and client.dylib (Steam's macOS build): opcode
// byte, then the ModRM byte, or its reg field alone for memory operands.
static const uint16_t forms[] = {
	0xd800, 0xd808, 0xd820, 0xd830, 0xd8c1, 0xd8c2, 0xd8c3, 0xd8c4, 0xd8c5, 0xd8c6, 0xd8c9, 0xd8ca, 0xd8cb, 0xd8cc,
	0xd8cd, 0xd8ce, 0xd8e1, 0xd8e2, 0xd8e3, 0xd8e4, 0xd8e5, 0xd8e9, 0xd8ea, 0xd8eb, 0xd8ec, 0xd8ee, 0xd8f1, 0xd8f2,
	0xd8f3, 0xd8f4, 0xd8f5, 0xd8fa, 0xd900, 0xd910, 0xd918, 0xd928, 0xd938, 0xd9c0, 0xd9c1, 0xd9c2, 0xd9c3, 0xd9c4,
	0xd9c5, 0xd9c9, 0xd9ca, 0xd9cb, 0xd9cc, 0xd9cd, 0xd9ce, 0xd9e0, 0xd9e1, 0xd9e8, 0xd9ee, 0xd9fa, 0xda00, 0xda08,
	0xda20, 0xda30, 0xdac1, 0xdac2, 0xdac3, 0xdac9, 0xdacb, 0xdacc, 0xdacd, 0xdace, 0xdb00, 0xdb10, 0xdb18, 0xdb28,
	0xdb38, 0xdbc1, 0xdbc2, 0xdbc3, 0xdbc4, 0xdbc5, 0xdbc9, 0xdbca, 0xdbcb, 0xdbcc, 0xdbcd, 0xdbd1, 0xdbd2, 0xdbd3,
	0xdbd4, 0xdbd5, 0xdbd6, 0xdbe9, 0xdbea, 0xdbeb, 0xdbec, 0xdbed, 0xdbee, 0xdc00, 0xdc08, 0xdc20, 0xdc30, 0xdcc0,
	0xdcc1, 0xdcc2, 0xdcc3, 0xdcc4, 0xdcc5, 0xdcc8, 0xdcc9, 0xdcca, 0xdccb, 0xdccc, 0xdccd, 0xdcce, 0xdce1, 0xdce2,
	0xdce3, 0xdce4, 0xdce5, 0xdce9, 0xdcea, 0xdceb, 0xdcec, 0xdcf1, 0xdcf2, 0xdcf5, 0xdcf9, 0xdcfa, 0xdcfc, 0xdd00,
	0xdd10, 0xdd18, 0xddd8, 0xddd9, 0xddda, 0xdddb, 0xdddc, 0xdddd, 0xddde, 0xde00, 0xde08, 0xde20, 0xdec1, 0xdec2,
	0xdec3, 0xdec4, 0xdec5, 0xdec6, 0xdec9, 0xdeca, 0xdecb, 0xdecc, 0xdecd, 0xdece, 0xdee1, 0xdee2, 0xdee3, 0xdee4,
	0xdee5, 0xdee6, 0xdee9, 0xdeea, 0xdeeb, 0xdeec, 0xdeed, 0xdeee, 0xdef1, 0xdef2, 0xdef3, 0xdef4, 0xdef5, 0xdef9,
	0xdefa, 0xdefb, 0xdefc, 0xdf00, 0xdf18, 0xdf28, 0xdf38, 0xdfe9, 0xdfea, 0xdfeb, 0xdfec, 0xdfed, 0xdfee,
};

static void generate_all(void)
{
	static const uint8_t arithmetic[] = {0xc0, 0xc8, 0xe0, 0xe8, 0xf0, 0xf8};
	for (int i = 0; i < DEPTH; i++) {
		for (int k = 0; k < 6; k++) {
			generate(0xd8, arithmetic[k] + i, 0, 0, 0);
			generate(0xdc, arithmetic[k] + i, 0, 0, 0);
			if (i) generate(0xde, arithmetic[k] + i, 0, 0, 0);
		}
		generate(0xd9, 0xc0 + i, 0, 0, FULL);
		generate(0xd9, 0xc8 + i, 0, 0, FULL);
		generate(0xdd, 0xd8 + i, 0, 0, FULL);
		for (int k = 0; k < 4; k++) {
			uint32_t extra = k == 3 ? EITHER : 0;		// fcmovu is not in the libraries
			generate(0xda, 0xc0 + 8 * k + i, 0, 0, FULL | extra);
			generate(0xdb, 0xc0 + 8 * k + i, 0, 0, FULL | extra);
		}
		generate(0xdb, 0xe8 + i, 0, 0, FULL);
		generate(0xdf, 0xe8 + i, 0, 0, FULL);
	}
	static const uint8_t unary[] = {0xe0, 0xe1, 0xe8, 0xee};
	for (unsigned k = 0; k < COUNT(unary); k++) generate(0xd9, unary[k], 0, 0, FULL);
	generate(0xd9, 0xfa, 0, 0, 0);
	static const uint8_t memory[] = {0xd8, 0xda, 0xdc, 0xde};
	for (int a = 0; a < ADDRESSINGS; a++) {
		for (int k = 0; k < 4; k++)
			for (int op = 0; op < 8; op++)
				if (op != 2 && op != 3) generate(memory[k], op << 3, a, 0, 0);
		static const uint16_t moves[] = {
			0xd900, 0xd910, 0xd918, 0xdb00, 0xdb10, 0xdb18, 0xdb28, 0xdb38, 0xdd00, 0xdd10, 0xdd18, 0xdf00, 0xdf10, 0xdf18, 0xdf28, 0xdf38,
		};
		for (unsigned k = 0; k < COUNT(moves); k++) {
			uint32_t flags = moves[k] == 0xdf10 ? FULL | EITHER : moves[k] == 0xdf28 || moves[k] == 0xdb28 ? WIDE : FULL;	// no fists in the libraries
			generate(moves[k] >> 8, moves[k], a, 0, flags);
			if (moves[k] >> 8 != 0xd9 && moves[k] >> 8 != 0xdd && (moves[k] & 0x30) && moves[k] != 0xdb28 && moves[k] != 0xdb38 && moves[k] != 0xdf28)
				generate(moves[k] >> 8, moves[k], a, 1, flags);
		}
	}
}

// The Intel semantics of the generated cases, from the SDM, in doubles. Writes
// the expected output over a filled arena. Returns 0 if the case needs more
// than a double holds.
static double arithmetic(int op, double a, double b)	// a: destination, b: source
{
	switch (op) {
	case 0: return a + b;
	case 1: return a * b;
	case 4: return a - b;
	case 5: return b - a;
	case 6: return a / b;
	default: return b / a;
	}
}
static int64_t to_integer(double d, int bits, int truncate)
{
	double r = truncate ? trunc(d) : nearbyint(d), limit = ldexp(1, bits - 1);
	return r >= -limit && r < limit ? (int64_t)r : (int64_t)(~0ull << (bits - 1));	// integer indefinite
}
static int model(const struct tcase *c, uint8_t *a)
{
	double st[DEPTH + 2];
	memcpy(st + 1, a + 0x100, DEPTH * sizeof *st);
	double *s = st + 1;
	const int32_t *cmp = (void *)(a + 0x80);
	uint8_t low = cmp[0] - cmp[1];
	int cf = (uint32_t)cmp[0] < (uint32_t)cmp[1], zf = cmp[0] == cmp[1], pf = !(__builtin_popcount(low) & 1);
	int sf = cmp[0] < cmp[1], of = 0;
	int reg = c->modrm >> 3 & 7, i = c->modrm & 7, left = DEPTH;
	uint8_t *m = a + c->mem;
	if (c->modrm < 0xc0) {
		int integer = c->b0 == 0xda || c->b0 == 0xdb || c->b0 == 0xde || c->b0 == 0xdf;
		int wide = c->b0 == 0xdc || c->b0 == 0xdd, narrow = c->b0 == 0xde || c->b0 == 0xdf;
		if ((c->b0 == 0xdb && (reg == 5 || reg == 7)) || (c->b0 == 0xdf && reg == 5)) return 0;
		double v;
		if (wide) v = *(double *)m;
		else if (!integer) v = *(float *)m;
		else v = narrow ? *(int16_t *)m : *(int32_t *)m;
		if (!(c->b0 & 1)) s[0] = arithmetic(reg, s[0], v);
		else if (reg == 0) *--s = v, left++;
		else {
			if (integer) {
				int64_t n = to_integer(s[0], reg == 7 ? 64 : narrow ? 16 : 32, c->trunc);
				memcpy(m, &n, reg == 7 ? 8 : narrow ? 2 : 4);
			} else if (wide) memcpy(m, s, 8);
			else { float f = s[0]; memcpy(m, &f, 4); }
			if (reg != 2) s++, left--;
		}
	} else if (c->b0 == 0xd8) s[0] = arithmetic(reg, s[0], s[i]);
	else if (c->b0 == 0xdc || c->b0 == 0xde) {
		// DC/DE encode "reversed" the other way round: E0 is fsubr, E8 fsub.
		s[i] = arithmetic(reg >= 4 ? reg ^ 1 : reg, s[i], s[0]);
		if (c->b0 == 0xde) s++, left--;
	} else if (c->b0 == 0xd9 && reg == 0) { double v = s[i]; *--s = v; left++; }
	else if (c->b0 == 0xd9 && reg == 1) { double v = s[i]; s[i] = s[0]; s[0] = v; }
	else if (c->b0 == 0xd9) {
		if (c->modrm == 0xe0) s[0] = -s[0];
		else if (c->modrm == 0xe1) s[0] = fabs(s[0]);
		else if (c->modrm == 0xfa) s[0] = sqrt(s[0]);
		else *--s = c->modrm == 0xe8, left++;
	} else if (c->b0 == 0xdd) { s[i] = s[0]; s++, left--; }
	else if (reg < 4) {
		int take = reg == 0 ? cf : reg == 1 ? zf : reg == 2 ? cf || zf : pf;
		if (take ^ (c->b0 == 0xdb)) s[0] = s[i];
	} else {
		int unordered = isnan(s[0]) || isnan(s[i]);
		cf = unordered || s[0] < s[i], zf = unordered || s[0] == s[i], pf = unordered, sf = of = 0;
		if (c->b0 == 0xdf) s++, left--;
	}
	const int cc[8] = {of, cf, zf, cf || zf, sf, pf, sf != of, zf || sf != of};
	for (int k = 0; k < 16; k++) a[FLAGS_OUT + k] = cc[k / 2] ^ (k & 1);
	memcpy(a + STACK_OUT, s, left * sizeof *s);
	return 1;
}

static unsigned model_checked, model_differs;
static void check_model(const struct tcase *c)
{
	const struct reference *r = &refs[0];
	for (unsigned i = 0; i < r->n; i++) {
		setup(c, i);
		if (!model(c, G2H(ARENA))) return;
		int word = differ(G2H(ARENA), r->mem + i * r->used, r->used, 0);
		if (word < 0) continue;
		model_differs++;
		if (model_differs <= 10 || verbose) {
			uint32_t is, was;
			memcpy(&is, r->mem + i * r->used + 4 * word, 4);
			memcpy(&was, G2H(ARENA + 4 * word), 4);
			printf("NOTE %s: the original x87 code differs from the Intel model on input %u (model shown as \"original\")\n", c->name, i);
			describe(c, i, word, was, is);
		}
		return;
	}
	model_checked++;
}

// ---- Deliberate faults -------------------------------------------------------

// Length of the 32-bit instruction at p, 0 if unknown.
static int instruction_length(const uint8_t *p)
{
	const uint8_t *s = p;
	int word = 0, immediate = 0, modrm;
	while (*p == 0x66 || *p == 0xf2 || *p == 0xf3 || *p == 0x2e || *p == 0x65) word |= *p++ == 0x66;
	uint8_t op = *p++;
	int full = word ? 2 : 4;
	if (op == 0x0f) {
		op = *p++;
		if (op >= 0x80 && op <= 0x8f) return (int)(p - s) + 4;
		if ((op >= 0xc8 && op <= 0xcf) || op == 0x31 || op == 0xa2 || op == 0x0b) return (int)(p - s);
		modrm = 1;
		immediate = op == 0xba || op == 0xa4 || op == 0xac || op == 0xc2 || op == 0xc6 || (op >= 0x70 && op <= 0x73);
	} else if (op < 0x40) {
		modrm = (op & 7) < 4;
		if ((op & 7) == 4) immediate = 1;
		if ((op & 7) == 5) immediate = full;
	} else {
		modrm = op == 0x62 || op == 0x63 || op == 0x69 || op == 0x6b || (op >= 0x80 && op < 0x90) || op == 0xc0 || op == 0xc1 ||
			(op >= 0xc4 && op <= 0xc7) || (op >= 0xd0 && op <= 0xd3) || (op >= 0xd8 && op <= 0xdf) || op == 0xf6 || op == 0xf7 || op >= 0xfe;
		if (op == 0x6a || op == 0x6b || (op >= 0x70 && op < 0x80) || op == 0x80 || op == 0x82 || op == 0x83 || op == 0xa8 ||
		    (op >= 0xb0 && op < 0xb8) || op == 0xc0 || op == 0xc1 || op == 0xc6 || op == 0xcd || op == 0xeb || (op >= 0xe0 && op < 0xe4)) immediate = 1;
		if (op == 0x68 || op == 0x69 || op == 0x81 || op == 0xa9 || (op >= 0xb8 && op < 0xc0) || op == 0xc7) immediate = full;
		if ((op >= 0xa0 && op < 0xa4) || op == 0xe8 || op == 0xe9) immediate = 4;
		if (op == 0xc2) immediate = 2;
		if (op == 0xf6 && !(*p & 0x38)) immediate = 1;
		if (op == 0xf7 && !(*p & 0x38)) immediate = full;
	}
	if (modrm) {
		uint8_t m = *p++;
		if (m < 0xc0) {
			int base = m & 7;
			if (base == 4) base = *p++ & 7;
			if (m >> 6 == 1) p++;
			else if (m >> 6 == 2 || base == 5) p += 4;
		}
	}
	return (int)(p - s) + immediate;
}

// One plausible translator mistake at the x87 instruction p. Returns its name.
static const char *mutate(uint8_t *p, int len, int variant)
{
	uint8_t b0 = p[0], m = p[1], reg = m >> 3 & 7;
	if (variant) {
		if (m < 0xc0 && b0 == 0xd9 && reg == 5) { memset(p, 0x90, len); return "fldcw dropped"; }
		if (m >= 0xc0 && (b0 == 0xd8 || b0 == 0xdc || b0 == 0xde)) { p[1] ^= 1; return "wrong stack register"; }
		if (m >= 0xc0 && (b0 == 0xda || (b0 == 0xdb && reg < 4))) { p[1] ^= 1; return "fcmov from the wrong register"; }
		return NULL;
	}
	if (!(b0 & 1) && (m < 0xc0 || b0 != 0xda) && reg != 2 && reg != 3) { p[1] ^= 8; return "wrong arithmetic operation"; }
	if (m < 0xc0) return NULL;
	if (b0 == 0xd9 && reg < 2) { p[1] ^= 1; return reg ? "fxch with the wrong register" : "fld of the wrong register"; }
	if (m == 0xd9 || m == 0xe8 || m == 0xee) { if (b0 == 0xd9) { p[1] ^= 6; return "wrong constant"; } }
	if (b0 == 0xd9 && (m == 0xe0 || m == 0xe1 || m == 0xfa)) { p[1] = 0xd0; return "unary operation dropped"; }
	if (b0 == 0xda || (b0 == 0xdb && reg < 4)) { p[0] ^= 1; return "fcmov condition inverted"; }
	if ((b0 == 0xdb || b0 == 0xdf) && reg == 5) { p[1] ^= 1; return "compare with the wrong register"; }
	if (b0 == 0xdd && reg == 3) { p[1] ^= 1; return "fstp to the wrong register"; }
	return NULL;
}

static unsigned mutants, survivors;
static void try_mutant(const struct tcase *c, uint8_t *at, int len, const uint8_t *original, const char *what)
{
	mutants++;
	if (check(c, c->fn, "", 0, 1, 1)) {
		survivors++;
		if (verbose) printf("  survived: %s+%#x %s\n", c->name, (g32)(uintptr_t)at - c->fn, what);
	}
	memcpy(at, original, len);
}

static void mutate_case(const struct tcase *c)
{
	uint8_t *p = G2H(c->fn), *end = p + c->size, original[16];
	int since_compare = 99;
	for (int len; p < end && (len = instruction_length(p)); p += len) {
		memcpy(original, p, len);
		if (*p >= 0xd8 && *p <= 0xdf) {
			for (int variant = 0; variant < 2; variant++) {
				const char *what = mutate(p, len, variant);
				if (what) try_mutant(c, p, len, original, what);
			}
			since_compare = (*p == 0xdb || *p == 0xdf) && p[1] >= 0xe8 && p[1] < 0xf0 ? 0 : since_compare + 1;
			continue;
		}
		uint8_t *cc = *p >= 0x70 && *p < 0x80 ? p : *p == 0x0f && p[1] >= 0x80 && p[1] < 0xa0 ? p + 1 : NULL;
		if (cc && since_compare < 5) {
			*cc ^= 1;
			try_mutant(c, p, len, original, "condition inverted");
			*cc ^= 4;		// a/be <-> ae/b, e/ne <-> o/no, p/np <-> l/ge
			try_mutant(c, p, len, original, "different condition");
		} else if (!cc) since_compare = 99;
	}
}

static int damage_wrappers(void)
{
	int bad = 0;
	for (unsigned f = 0; f < COUNT(faults); f++) {
		const char *name = faults[f].name;
		const char *on = !strcmp(name, "eax_lsb") ? "sbb_after_compare" : !strcmp(name, "no_cw_guard") ? "op_d8f1" : "return_float";
		const struct tcase *c = cases;
		while (strcmp(c->name, on)) c++;
		if (!record(c, 200, NCW)) return 1;
		ctx->real = c->fn;
		int passed = check(c, stub_address(faults[f].code), name, 0, NCW, 1), expected = !strcmp(name, "none");
		printf("  %-16s %s\n", name, passed ? "passes" : "caught");
		if (passed != expected) bad++;
	}
	// A "translation" that only calls the original must fail once its body is gone.
	const struct tcase *c = cases;
	while (strcmp(c->name, "return_float")) c++;
	uint8_t saved[256];
	assert(c->size <= sizeof saved && record(c, 200, 1));
	ctx->real = c->fn;
	memcpy(saved, G2H(c->fn), c->size);
	memset(G2H(c->fn + 5), 0xcc, c->size - 5);
	int passed = check(c, stub_address(faults[0].code), "", 0, 1, 1);
	memcpy(G2H(c->fn), saved, c->size);
	printf("  %-16s %s\n", "runs_original", passed ? "passes" : "caught");
	return bad + passed;
}

// ---- Main --------------------------------------------------------------------

g32 low_pages(uint32_t size, int prot)
{
	static g32 pool = POOL;
	(void)prot;
	size = (size + 0xfff) & ~0xfffu;
	void *p = mmap(G2H(pool), size, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0);
	assert(p == G2H(pool));
	g32 result = pool;
	pool += size + 0x1000;
	return result;
}

static void add_case(const struct tcase *t)
{
	assert(ncases < COUNT(cases));
	cases[ncases] = *t;
	struct tcase *c = &cases[ncases++];
	if (!c->image) return;
	c->fn = image_symbol(&images[c->image], c->name);
	if (!c->fn) { fprintf(stderr, "%s not found in %s\n", c->name, images[c->image].path); exit(1); }
	c->size = function_size(&images[c->image], c->fn);
}

static void note_coverage(const struct tcase *c)
{
	const uint8_t *p = G2H(c->fn), *end = p + c->size;
	for (int len; p < end && (len = instruction_length(p)); p += len)
		if (*p >= 0xd8 && *p <= 0xdf) covered[*p - 0xd8][p[1] < 0xc0 ? p[1] & 0x38 : p[1]] = 1;
}

// Returns 1 if the case is right.
static int test_translation(const struct tcase *c, unsigned *refused)
{
	uint8_t *fn = G2H(c->fn), *saved = malloc(c->size + 5);
	uint32_t keep = c->size < 5 ? 5 : c->size;
	memcpy(saved, fn, keep);
	struct x87sse_result r = {0};
	uint8_t tail[64];
	if (c->flags & WAY_BACK) {		// the translation changes the code after it
		memcpy(tail, fn + c->size, sizeof tail);
		if (!record(c, runs, NCW)) return 0;
	}
	int translated = (c->flags & WAY_BACK ? x87sse_translate_extended : x87sse_translate)(c->fn, c->size, &r), right = 1;
	if (c->flags & WAY_BACK && !memcmp(tail, fn + c->size, sizeof tail) != !!(c->flags & RESUMES)) {
		printf("FAIL %s: the way back was %s\n", c->name, c->flags & RESUMES ? "changed" : "not changed");
		right = 0;
	}
	if (memcmp(saved, fn, keep)) {
		printf("FAIL %s: x87sse_translate changed the original\n", c->name);
		memcpy(fn, saved, keep);
		right = 0;
	}
	if (!translated) {
		if (verbose || !(c->flags & (REFUSE | EITHER | WIDE)))
			printf("REFUSED %s: %s at +%#x\n", c->name, r.fail ? r.fail : "(no reason)", r.fail_at - c->fn);
		if (!r.fail) printf("FAIL %s: refused without a reason\n", c->name), right = 0;
		if (!(c->flags & (REFUSE | EITHER | WIDE))) ++*refused;
		free(saved);
		return right;
	}
	if (c->flags & REFUSE) {
		printf("FAIL %s: must be refused, was translated\n", c->name);
		free(saved);
		return 0;
	}
	note_coverage(c);
	if (!(c->flags & WAY_BACK) && !record(c, runs, NCW)) { free(saved); return 0; }
	if (c->b0) check_model(c);
	right &= check(c, r.entry, "translation", 0, NCW, 0);
	if (right) {
		if (!x87sse_install(c->fn, r.entry)) {
			printf("FAIL %s: x87sse_install failed\n", c->name);
			right = 0;
		} else {
			int32_t rel;
			memcpy(&rel, fn + 1, 4);
			if (fn[0] != 0xe9 || c->fn + 5 + rel != r.entry || memcmp(fn + 5, saved + 5, keep - 5)) {
				printf("FAIL %s: x87sse_install wrote something other than a 5-byte jump\n", c->name);
				right = 0;
			}
			right &= check(c, c->fn, "installed", 0, NCW, 0);
			if (right && !(c->flags & RESUMES)) {
				// The rest of the original must not be needed any more at the game's
				// control word. If it is, nothing above tested the translation.
				memset(fn + 5, 0xcc, c->size - 5);
				right &= check(c, c->fn, "original body removed", 0, 1, 0);
			}
		}
	}
	memcpy(fn, saved, keep);
	free(saved);
	return right;
}

int main(int argc, char **argv)
{
	enum { TRANSLATE, IDENTITY, FAULTS } mode = TRANSLATE;
	const char *dir = NULL;
	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--identity")) mode = IDENTITY;
		else if (!strcmp(argv[i], "--faults")) mode = FAULTS;
		else if (!strcmp(argv[i], "--only") && i + 1 < argc) only = argv[++i];
		else if (!strcmp(argv[i], "--runs") && i + 1 < argc) runs = atoi(argv[++i]);
		else if (!strcmp(argv[i], "-v")) verbose = 1;
		else if (argv[i][0] != '-' && !dir) dir = argv[i];
		else dir = NULL, i = argc;
	}
	if (!dir) {
		fprintf(stderr, "Usage: %s [--identity | --faults] [--only SUBSTRING] [--runs N] [-v] <Half-Life directory>\n", argv[0]);
		return 1;
	}
	setvbuf(stdout, NULL, _IOLBF, 0);
	init_guest();
	load_image(&images[1], dir, "hw.dylib", HW);
	load_image(&images[2], dir, "cstrike/cl_dlls/client.dylib", CLIENT);
	for (unsigned i = 0; i < COUNT(snippets); i++) {
		add_case(&snippets[i]);
		cases[ncases - 1].fn = SNIPS + x_sizes[i][0];
		cases[ncases - 1].size = x_sizes[i][1];
	}
	generate_all();
	for (unsigned i = 0; i < COUNT(functions); i++) add_case(&functions[i]);

	if (mode == FAULTS) {
		watch(150);
		printf("Damaged results:\n");
		int bad = damage_wrappers();
		for (unsigned i = 0; i < ncases; i++) {
			const struct tcase *c = &cases[i];
			// The generated cases differ only in addressing after the first.
			if (c->flags & (REFUSE | EITHER) || (only && !strstr(c->name, only)) || (c->b0 && c->modrm < 0xc0 && !strstr(c->name, "addr2"))) continue;
			if (!record(c, runs, 1)) return 1;
			unsigned m = mutants, s = survivors;
			mutate_case(c);
			if (!check(c, c->fn, "restored after mutation", 0, 1, 0)) return 1;
			if (verbose) printf("%s: %u of %u mutants caught\n", c->name, mutants - m - (survivors - s), mutants - m);
		}
		printf("Damaged code: %u of %u mutants caught (%.1f%%)\n", mutants - survivors, mutants, 100.0 * (mutants - survivors) / (mutants ? mutants : 1));
		if (!only && survivors * 100 > 12 * mutants) bad++;
		printf(bad ? "FAULT DETECTION FAILED\n" : "Fault detection works\n");
		return bad ? 2 : 0;
	}

	watch(1000);
	if (mode == TRANSLATE && !HAVE_TRANSLATOR) {
		printf("src/x87sse.c does not exist yet: comparing the original with itself\n");
		mode = IDENTITY;
	}
	unsigned tested = 0, wrong = 0, refused = 0;
	for (unsigned i = 0; i < ncases; i++) {
		const struct tcase *c = &cases[i];
		if (only && !strstr(c->name, only)) continue;
		int right;
		if (mode == IDENTITY) {
			if (c->flags & REFUSE) continue;
			right = record(c, runs, NCW);
			if (right && c->b0) check_model(c);
			right = right && check(c, c->fn, "identity", 0, NCW, 0);
			note_coverage(c);
		} else right = test_translation(c, &refused);
		tested++;
		wrong += !right;
	}
	unsigned have = 0;
	for (unsigned i = 0; i < COUNT(forms); i++) {
		int seen = covered[(forms[i] >> 8) - 0xd8][forms[i] & 0xff];
		have += seen;
		if (!seen && !only) printf("x87 form %04x never ran translated\n", forms[i]);
	}
	printf("%u cases, %u wrong, %u refused that should translate; %llu guest calls\n", tested, wrong, refused, guest_runs);
	printf("%u of %zu x87 forms in the libraries exercised; %u cases depend on the precision control\n", have, COUNT(forms), precision_sensitive);
	printf("%u generated cases agree with the Intel model, %u do not; %llu tolerated NaN payload differences\n", model_checked, model_differs, payload_differences);
	return wrong || refused ? 2 : 0;
}
