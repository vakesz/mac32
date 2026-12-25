// The client's player movement runs again for every command the server has not
// confirmed (goldsrc_moves.c skips the ones that start as before). Three of its
// helpers, exact to the bit, without most of their x87 instructions:
// AngleVectors in host code, VectorNormalize with only its length in x87, and
// PM_CheckVelocity when there is nothing to clamp. Each steps aside when a
// rounding could differ.
#include "../src/patches.h"
#include "../src/thunks.h"
#include "goldsrc_axes.h"
#include <string.h>
#include <sys/mman.h>

#if defined(__x86_64__)
extern const uint8_t moves_math_start[], moves_math_axes[], moves_math_axes_call[], moves_math_axes_rest[],
                     moves_math_normalize[], moves_math_normalize_call[], moves_math_velocity[], moves_math_velocity_pmove[],
                     moves_math_velocity_call[], moves_math_velocity_rest[], moves_math_end[];
__asm__(
	".text\n.code32\n"
	"_moves_math_start:\n"

	// void AngleVectors(angles, forward, right, up)
	"_moves_math_axes:\n"
	"pushl 16(%esp)\n"
	"pushl 16(%esp)\n"
	"pushl 16(%esp)\n"
	"pushl 16(%esp)\n"
	".byte 0xe8\n"
	"_moves_math_axes_call: .long 0\n"
	"addl $16, %esp\n"
	"testl %eax, %eax\n"
	"jz 1f\n"
	"ret\n"
	"1: pushl %ebp\n"			// the original's first five instructions
	"movl %esp, %ebp\n"
	"pushl %ebx\n"
	"pushl %edi\n"
	"pushl %esi\n"
	".byte 0xe9\n"
	"_moves_math_axes_rest: .long 0\n"

	// float VectorNormalize(float v[3]): the length as the original has it, then v / length
	".p2align 4\n"
	"_moves_math_normalize:\n"
	"movl 4(%esp), %eax\n"
	"flds (%eax)\n fmul %st(0), %st\n"
	"flds 4(%eax)\n fmul %st(0), %st\n faddp %st, %st(1)\n"
	"flds 8(%eax)\n fmul %st(0), %st\n faddp %st, %st(1)\n"
	"fsqrt\n"
	"pushl %eax\n"
	".byte 0xe8\n"
	"_moves_math_normalize_call: .long 0\n"
	"addl $4, %esp\n"
	"testl %eax, %eax\n"
	"jz 2f\n"
	"ret\n"
	"2: movl 4(%esp), %eax\n"		// as the original: nothing for a length of 0
	"fldz\n fucomip %st(1), %st\n"
	"jne 3f\n jp 3f\n"
	"ret\n"
	"3: fld1\n fdiv %st(1), %st\n"
	"flds (%eax)\n fmul %st(1), %st\n fstps (%eax)\n"
	"flds 4(%eax)\n fmul %st(1), %st\n fstps 4(%eax)\n"
	"flds 8(%eax)\n fmul %st(1), %st\n fstps 8(%eax)\n"
	"fstp %st(0)\n"
	"ret\n"

	// void PM_CheckVelocity(void)
	".p2align 4\n"
	"_moves_math_velocity:\n"
	".byte 0x68\n"				// pushl &pmove
	"_moves_math_velocity_pmove: .long 0\n"
	".byte 0xe8\n"
	"_moves_math_velocity_call: .long 0\n"
	"addl $4, %esp\n"
	"testl %eax, %eax\n"
	"jz 4f\n"
	"ret\n"
	"4: pushl %ebp\n"			// the original's first four instructions
	"movl %esp, %ebp\n"
	"pushl %ebx\n"
	"pushl %edi\n"
	".byte 0xe9\n"
	"_moves_math_velocity_rest: .long 0\n"
	"_moves_math_end:\n.code64\n");

static double per_degree;

// int axes(angles, forward, right, up)
static void axes(uint32_t *a, struct hres *r)
{
	r->rax = (uint32_t)angle_vectors(a[0], a[1], a[2], a[3], per_degree);
}

static void branch(g32 at, uint8_t op, g32 to)
{
	uint8_t *p = G2H(at);
	uint32_t rel = to - (at + 5);
	p[0] = op;
	memcpy(p + 1, &rel, 4);
}
static g32 at(g32 code, const uint8_t *label) { return code + (uint32_t)(label - moves_math_start); }

static int install(struct image *img)
{
	g32 vectors = macho_local_sym(img, "_AngleVectors"), normalize = macho_local_sym(img, "_VectorNormalize"), velocity = macho_local_sym(img, "_PM_CheckVelocity");
	g32 fast_normalize = fastlibc_code_for("_normalize", NULL), fast_velocity = fastlibc_code_for("_velocity_fine", NULL);
	if (!vectors || !normalize || !velocity || !fast_normalize || !fast_velocity) return 0;
	static const uint8_t vectors_begin[] = { 0x55, 0x89, 0xe5, 0x53, 0x57, 0x56, 0x83, 0xec, 0x5c, 0xe8, 0, 0, 0, 0, 0x58, 0x8b, 0x75, 0x10, 0x8b, 0x7d, 0x0c, 0x8b, 0x5d, 0x08, 0xdd, 0x80 };
	static const uint8_t normalize_begin[] = { 0x8b, 0x44, 0x24, 0x04, 0xd9, 0x00, 0xd9, 0xc0, 0xd8, 0xc9 };
	static const uint8_t velocity_begin[] = { 0x55, 0x89, 0xe5, 0x53, 0x57, 0x56, 0x83, 0xec, 0x2c, 0xe8, 0, 0, 0, 0, 0x5e };
	enum { CONSTANT = 0x1a, PIC_AT = 0x0e, VELOCITY_BASE = 0x8a1a0, PMOVE_AT = 0x1661a8 };
	if (memcmp(G2H(vectors), vectors_begin, sizeof vectors_begin) || memcmp(G2H(normalize), normalize_begin, sizeof normalize_begin)
	    || memcmp(G2H(velocity), velocity_begin, sizeof velocity_begin)) return 0;
	uint32_t constant;
	memcpy(&constant, G2H(vectors + CONSTANT), 4);
	memcpy(&per_degree, G2H(vectors + PIC_AT + constant), 8);
	if (per_degree != 3.14159265358979323846 * 2 / 360) return 0;
	g32 pmove = velocity - VELOCITY_BASE + PMOVE_AT;

	static struct hfn native_axes = R("mac32_client_angle_vectors", axes);
	size_t size = (size_t)(moves_math_end - moves_math_start);
	g32 code = low_pages((uint32_t)size, PROT_READ | PROT_WRITE | PROT_EXEC);
	memcpy(G2H(code), moves_math_start, size);
	branch(at(code, moves_math_axes_call) - 1, 0xe8, hfn_stub(&native_axes));
	branch(at(code, moves_math_axes_rest) - 1, 0xe9, vectors + 6);
	branch(at(code, moves_math_normalize_call) - 1, 0xe8, fast_normalize);
	memcpy(G2H(at(code, moves_math_velocity_pmove)), &pmove, 4);
	branch(at(code, moves_math_velocity_call) - 1, 0xe8, fast_velocity);
	branch(at(code, moves_math_velocity_rest) - 1, 0xe9, velocity + 5);
	branch(vectors, 0xe9, at(code, moves_math_axes));
	branch(normalize, 0xe9, at(code, moves_math_normalize));
	branch(velocity, 0xe9, at(code, moves_math_velocity));
	return 1;
}
#else
static int install(struct image *img) { (void)img; return PATCH_OFF; }
#endif

const struct guest_patch patch_goldsrc_move_math = {
	.library = "client.dylib",
	.sha256 = "f52ffe4e1058f08f3cc21e73a16ed3b9f3afb1fada4df05c260adb6e4242836b",
	.game = "Counter-Strike 1.6",
	.what = "exact movement vectors without most x87",
	.apply = install,
};
