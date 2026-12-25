// Water, slime and portals without x87, a polygon as one command in the GL queue.
//
// The engine cuts a water surface into squares of 64 units and moves every corner by
// four values from a table of waves, each frame anew. That is about 60 x87 instructions
// and three GL calls for a corner, and four switches of the rounding mode, which cost
// Rosetta most of all: in the maps of Half-Life with much water, 10 ms and more a frame.
//
// guest/fastlibc.c has the loop in SSE2. It writes the corners to where the walls of
// goldsrc_walls.c go, and gl_batch.c draws the surfaces that follow each other as one.
// Another thread or a full queue: the engine's own loop goes on from there, as before.
#include "../src/patches.h"
#include "../src/thunks.h"
#include "water.h"
#include <string.h>
#include <sys/mman.h>

#if defined(__x86_64__)
extern const uint8_t water_start[], water_numbers[], water_call[], water_done[], water_rest[], water_end[];
// In place of the top of the loop: edi is the polygon, ebp the frame.
__asm__(
	".text\n.code32\n"
	"_water_start:\n"
	".byte 0x68\n"
	"_water_numbers: .long 0\n"
	"pushl 0xc(%ebp)\n"
	"pushl -0x5c(%ebp)\n"
	"pushl %edi\n"
	".byte 0xe8\n"
	"_water_call: .long 0\n"
	"addl $16, %esp\n"
	"testl %eax, %eax\n"
	".byte 0x0f, 0x84\n"		// jz
	"_water_done: .long 0\n"
	"movl %eax, %edi\n"
	"movl $9, (%esp)\n"
	".byte 0xe9\n"
	"_water_rest: .long 0\n"
	"_water_end:\n.code64\n");

static void word(g32 at, uint32_t v) { memcpy(G2H(at), &v, 4); }

static int apply_water(struct image *img)
{
	enum { BASE = 0xe, LOOP = 0xc0, DONE = 0x404, TIME = 0xb2bae, TIME_IN_CL = 0x2af94, TURBSIN = 0xc3846 };
	struct gl_wall_queue q;
	if (!gl_batch_wall_queue(&q)) return PATCH_OFF;
	const g32 fn = macho_local_sym(img, "_EmitWaterPolys"), polys = fastlibc_code_for("_water_polys", NULL);
	if (!fn || !polys) return 0;
	static const uint8_t loop[] = {
		0xc7,0x04,0x24,9,0,0,0,		// movl $9, (%esp)
		0x8b,0x45,0x94,			// movl -0x6c(%ebp), %eax
		0xff,0x10,			// calll *(%eax): glBegin
		0x83,0x7d,0x0c,0,		// cmpl $0, 0xc(%ebp)
	};
	static const uint8_t done[] = { 0x8b,0x45,0x0c,0x89,0x44,0x24,0x04 };	// movl 0xc(%ebp), %eax; movl %eax, 4(%esp)
	if (memcmp(G2H(fn + LOOP), loop, sizeof loop) || memcmp(G2H(fn + DONE), done, sizeof done)) return 0;

	g32 client_state;
	memcpy(&client_state, G2H(fn + BASE + TIME), 4);
	const struct water values = {
		.time = client_state + TIME_IN_CL, .turbsin = fn + BASE + TURBSIN,
		.stack_lo = q.stack_lo, .stack_hi = q.stack_hi, .active = q.active, .write = q.write, .end = q.end,
		.corner = q.corner, .last_corner = q.last_corner, .opcode = q.water,
	};
	const size_t size = water_end - water_start;
	const g32 code = low_pages((uint32_t)size, PROT_READ | PROT_WRITE | PROT_EXEC);
	const g32 numbers = low_pages(sizeof values, PROT_READ | PROT_WRITE);
	memcpy(G2H(numbers), &values, sizeof values);
	memcpy(G2H(code), water_start, size);
	word(code + (uint32_t)(water_numbers - water_start), numbers);
	const struct { const uint8_t *at; g32 to; } jumps[] = { { water_call, polys }, { water_done, fn + DONE }, { water_rest, fn + LOOP + 7 } };
	for (unsigned i = 0; i < 3; i++) {
		const g32 at = code + (uint32_t)(jumps[i].at - water_start);
		word(at, jumps[i].to - (at + 4));
	}
	*(uint8_t *)G2H(fn + LOOP) = 0xe9;
	word(fn + LOOP + 1, code - (fn + LOOP + 5));
	return 1;
}
#else
static int apply_water(struct image *img) { (void)img; return PATCH_OFF; }
#endif

const struct guest_patch patch_goldsrc_water = {
	.library = "hw.dylib",
	.sha256 = "df2a9e439cd6bbd0110741336e96b97824c777e092e6c4cb8e6fce75c41fbd6a",
	.game = "GoldSrc",
	.what = "water without x87, queued a polygon at a time",
	.apply = apply_water,
};
