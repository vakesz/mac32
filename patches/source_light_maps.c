// Counter-Strike: Source and Team Fortress 2: libtogl.dylib throws away its copy of a
// texture once that is in OpenGL. A light map in a flickering light, or lit by a shot,
// changes in every frame, a part at a time, so the whole of it came back from OpenGL first,
// and the drawing thread waited for that. Of a texture that had to be fetched once, the
// copy now stays.
#include "../src/patches.h"
#include <string.h>
#include <sys/mman.h>

enum { FETCHED = 0x40 };		// a bit libtogl does not use, in the flags of the first part

static uint8_t *jump(uint8_t *p, uint8_t op, g32 from, g32 to)
{
	const g32 rel = to - (from + 5);
	*p = op;
	memcpy(p + 1, &rel, 4);
	return p + 5;
}

// flags: where a texture has the address of its flags; fetch: Lock's call of ReadTexels;
// drop: where Unlock begins to free the copy, with moved bytes to run first; done: its end
static int keep(struct image *img, uint8_t flags, uint32_t fetch, uint32_t drop, const uint8_t *first, uint32_t moved, uint32_t done)
{
	const g32 lock = macho_local_sym(img, "__ZN7CGLMTex4LockEP16GLMTexLockParamsPPcPiS4_");
	const g32 unlock = macho_local_sym(img, "__ZN7CGLMTex6UnlockEP16GLMTexLockParams");
	const g32 read = macho_local_sym(img, "__ZN7CGLMTex10ReadTexelsEP14GLMTexLockDescb");
	if (!lock || !unlock || !read) return 0;
	const g32 call = lock + fetch, freeing = unlock + drop;
	g32 to;
	memcpy(&to, G2H(call + 1), 4);
	if (*(uint8_t *)G2H(call) != 0xe8 || call + 5 + to != read || memcmp(G2H(freeing), first, moved)) return 0;

	const g32 code = low_pages(4096, PROT_READ | PROT_WRITE | PROT_EXEC);
	uint8_t *const start = G2H(code), *p = start;
	memcpy(p, (uint8_t[]){ 0x8b, 0x47, flags, 0x80, 0x08, FETCHED }, 6);	// mov flags(%edi), %eax; orb $FETCHED, (%eax)
	p = jump(p + 6, 0xe9, code + 6, read);

	const g32 end = code + (g32)(p - start);
	memcpy(p, (uint8_t[]){ 0x8b, 0x46, flags, 0xf6, 0x00, FETCHED, 0x74, 5 }, 8);	// mov flags(%esi), %eax; testb $FETCHED, (%eax); je past the jump
	p = jump(p + 8, 0xe9, end + 8, unlock + done);
	memcpy(p, first, moved);
	jump(p + moved, 0xe9, end + 13 + moved, freeing + moved);

	jump(G2H(call), 0xe8, call, code);
	jump(G2H(freeing), 0xe9, freeing, end);
	return 1;
}

static int css(struct image *img)
{
	// mov 0x38(%esi), %eax; mov %eax, (%esp); call free
	return keep(img, 0x40, 0x65d3 - 0x6380, 0x686e - 0x6600, (uint8_t[]){ 0x8b, 0x46, 0x38, 0x89, 0x04, 0x24 }, 6, 0x6880 - 0x6600);
}

static int tf2(struct image *img)
{
	// mov -0x18(%ebp), %eax; mov x(%eax), %eax; then the allocator is asked to free
	return keep(img, 0x44, 0x6cb6 - 0x6940, 0x6f4e - 0x6ce0, (uint8_t[]){ 0x8b, 0x45, 0xe8, 0x8b, 0x80, 0x22, 0x63, 0x04, 0x00 }, 9, 0x6f6f - 0x6ce0);
}

const struct guest_patch patch_css2017_light_maps = {
	.library = "libtogl.dylib",
	.sha256 = "c068ca83900f363d9ab6ff7d3da6e1fa1595931e47638e5ab20919b1f2d78c35",
	.game = "Counter-Strike: Source (2017 build)",
	.what = "changing light maps are not fetched back from OpenGL",
	.apply = css,
};
const struct guest_patch patch_tf2_light_maps = {
	.library = "libtogl.dylib",
	.sha256 = "b64960f301f9b550affeb6d882cadd5a2bf63faf100f5ac46bf0ef8238b5689f",
	.game = "Team Fortress 2",
	.what = "changing light maps are not fetched back from OpenGL",
	.apply = tf2,
};
