// Source engine, Nov 2024 Mac builds (Half-Life 2 and its episodes): work the
// game does in the middle of a frame, done here in a fraction of the time and
// with the same result.
//
// - Text is drawn from pages of 1024 x 1024 pixels, one for each range of letter
//   heights, made when the first letter of that height is needed. Every page is
//   filled with a checkerboard first and then with the real, empty picture, both
//   pixel by pixel with shifts for any format: about 12 ms a page.
// - A material seen for the first time describes its drawing state as a list of
//   steps, and CTransitionTable looks for the same steps in every list made
//   before, up to 18 ms.
#include "../src/patches.h"
#include <stdlib.h>
#include <string.h>

#define U8(a) (*(uint8_t *)G2H(a))
#define U16(a) (*(uint16_t *)G2H(a))
#define U32(a) (*(uint32_t *)G2H(a))
#define METHOD(obj, off) U32(U32(obj) + (off))

// ---- pictures: IVTFTexture, by the slots of its vtable ----------------------
enum {
	VTF_WIDTH = 0x3c, VTF_HEIGHT = 0x40, VTF_DEPTH = 0x44, VTF_ROW_BYTES = 0x4c,
	VTF_FORMAT = 0x54, VTF_FACES = 0x58, VTF_FRAMES = 0x5c, VTF_DATA = 0x9c, VTF_DATA_AT = 0xa0,
};
enum { RGBA8888 = 0, BGRA8888 = 12, BGRX8888 = 16 };
static int known(uint32_t format) { return format == RGBA8888 || format == BGRA8888 || format == BGRX8888; }

// from bytes in the order red, green, blue, alpha
static inline uint32_t pixel(uint32_t rgba, uint32_t format)
{
	if (format == RGBA8888) return rgba;
	uint32_t p = (rgba & 0xff00ff00) | (rgba >> 16 & 0xff) | (rgba & 0xff) << 16;
	return format == BGRX8888 ? p & 0xffffff : p;
}

// RegenerateTextureBits(this, ITexture *, IVTFTexture *, Rect_t *)
static g32 checkerboard_was, font_was;

// this+4: size of a square (a bit), +8 and +12: the two colours
static void t_checkerboard(uint32_t *args, struct hres *r)
{
	(void)r;
	g32 self = A(0), vtf = A(2);
	uint32_t format = gcall(METHOD(vtf, VTF_FORMAT), 1, vtf);
	if (!known(format)) { gcall(checkerboard_was, 4, A(0), A(1), A(2), A(3)); return; }
	uint32_t square = U32(self + 4), on = pixel(U32(self + 8), format), off = pixel(U32(self + 12), format);
	int frames = (int)gcall(METHOD(vtf, VTF_FRAMES), 1, vtf), faces = (int)gcall(METHOD(vtf, VTF_FACES), 1, vtf);
	int w = (int)gcall(METHOD(vtf, VTF_WIDTH), 1, vtf), h = (int)gcall(METHOD(vtf, VTF_HEIGHT), 1, vtf);
	int depth = (int)gcall(METHOD(vtf, VTF_DEPTH), 1, vtf);
	uint32_t row = gcall(METHOD(vtf, VTF_ROW_BYTES), 2, vtf, 0) & 0xffff;
	if (w <= 0 || h <= 0) return;
	for (int frame = 0; frame < frames; frame++)
		for (int face = 0; face < faces; face++)
			for (int z = 0; z < depth; z++) {
				uint8_t *to = G2H(gcall(METHOD(vtf, VTF_DATA_AT), 7, vtf, frame, face, 0, 0, 0, z));
				for (int y = 0; y < h; y++, to += row) {
					uint32_t *line = (uint32_t *)to, by = (uint32_t)(y ^ z);
					if (y && row >= 4 * (uint32_t)w && !((by ^ (uint32_t)((y - 1) ^ z)) & square)) {
						memcpy(to, to - row, 4 * (size_t)w);	// as the line above
						continue;
					}
					for (int x = 0; x < w; x++) line[x] = ((uint32_t)x ^ by) & square ? on : off;
				}
			}
}

// this+4: the pixels, +8 and +10: width and height, +12: their format; the
// rectangle says which part to copy
static void t_font_page(uint32_t *args, struct hres *r)
{
	(void)r;
	g32 self = A(0), vtf = A(2), rect = A(3), from = U32(self + 4);
	if (!from) return;
	uint32_t own = U32(self + 12), format = gcall(METHOD(vtf, VTF_FORMAT), 1, vtf);
	if (!known(own) || !known(format) || own == format) { gcall(font_was, 4, A(0), A(1), A(2), A(3)); return; }
	int x = (int)U32(rect), y = (int)U32(rect + 4), w = (int)U32(rect + 8), h = (int)U32(rect + 12);
	uint32_t row = gcall(METHOD(vtf, VTF_ROW_BYTES), 2, vtf, 0) & 0xffff;
	uint8_t *to = G2H(gcall(METHOD(vtf, VTF_DATA), 4, vtf, 0, 0, 0));
	int width = (int16_t)U16(self + 8);
	const uint32_t *pixels = G2H(from);
	for (int j = y; j < y + h; j++) {
		const uint32_t *s = pixels + (ptrdiff_t)j * width + x;
		uint32_t *d = (uint32_t *)(to + (ptrdiff_t)j * (ptrdiff_t)row) + x;
		for (int i = 0; i < w; i++) d[i] = pixel(s[i], format);
	}
}
static struct hfn h_checkerboard = R("CCheckerboardTexture::RegenerateTextureBits (mac32 patch)", t_checkerboard),
		  h_font_page = R("CFontTextureRegen::RegenerateTextureBits (mac32 patch)", t_font_page);

static int apply_checkerboard(struct image *img)
{
	checkerboard_was = patch_take_over(img, "__ZN20CCheckerboardTexture21RegenerateTextureBitsEP8ITextureP11IVTFTextureP6Rect_t", &h_checkerboard);
	return checkerboard_was != 0;
}
static int apply_font_page(struct image *img)
{
	font_was = patch_take_over(img, "__ZN17CFontTextureRegen21RegenerateTextureBitsEP8ITextureP11IVTFTextureP6Rect_t", &h_font_page);
	return font_was != 0;
}

// ---- FindIdenticalTransitionList(this, first, count, look here first) --------
// The steps are bytes in one long array, the lists are parts of it, each as
// (length << 24 | start). The answer is a place where the same steps stand
// inside a list, or 0xffffff; the caller then adds them as a new list. Lists
// never change once added.
//   this+0x260: the lists, +0x26c: how many, +0x27c: the steps
//
// Every run of steps in every list is kept in a hash table by its bytes. The
// original searches the lists one by one and may name another of several places
// with the same steps.
enum { NOT_FOUND = 0xffffff };

static struct run { uint32_t hash, at; } *runs;	// at: length << 24 | start, 0 for a free place
static uint32_t runs_size, runs_used;
static g32 runs_of;				// the table they belong to
static int runs_lists;				// how many of its lists are in here

static inline uint64_t hash_step(uint64_t h, uint8_t step) { return (h ^ (step + 1u)) * 0x100000001b3ull; }
static inline uint32_t hash_end(uint64_t h) { return (uint32_t)((h ^ h >> 32) * 0x9e3779b1u); }
enum { HASH_START = 0x1505 };

// where the same steps are, or the free place for them
static struct run *run_find(const uint8_t *steps, const uint8_t *what, uint32_t n, uint32_t hash)
{
	for (uint32_t i = hash; ; i++) {
		struct run *e = &runs[i & (runs_size - 1)];
		if (!e->at || (e->hash == hash && e->at >> 24 == n && !memcmp(steps + (e->at & 0xffffff), what, n))) return e;
	}
}
static int runs_grow(void)
{
	uint32_t size = runs_size ? 2 * runs_size : 1 << 16;
	struct run *bigger = calloc(size, sizeof *bigger);
	if (!bigger) return 0;
	for (uint32_t i = 0; runs && i < runs_size; i++) {
		if (!runs[i].at) continue;
		uint32_t k = runs[i].hash;
		while (bigger[k & (size - 1)].at) k++;
		bigger[k & (size - 1)] = runs[i];
	}
	free(runs);
	runs = bigger;
	runs_size = size;
	return 1;
}
static int runs_add(const uint8_t *steps, uint32_t start, uint32_t n)
{
	for (uint32_t i = 0; i < n; i++) {
		uint64_t h = HASH_START;
		if ((!runs || 2 * (runs_used + n) > runs_size) && !runs_grow()) return 0;
		for (uint32_t len = 1; i + len <= n; len++) {
			h = hash_step(h, steps[start + i + len - 1]);
			struct run *e = run_find(steps, steps + start + i, len, hash_end(h));
			if (e->at) continue;
			*e = (struct run){ hash_end(h), len << 24 | (start + i) };
			runs_used++;
		}
	}
	runs_lists++;
	return 1;
}

static g32 list_was;
static void t_find_list(uint32_t *args, struct hres *r)
{
	g32 self = A(0);
	uint32_t start = A(1), n = A(2) & 0xffff, near = A(3);
	const uint8_t *steps = G2H(U32(self + 0x27c)), *what = steps + start;
	if (n && near != NOT_FOUND && !memcmp(what, steps + near, n)) { RET(near); return; }
	const uint32_t *lists = G2H(U32(self + 0x260));
	int count = (int)U32(self + 0x26c), ok = n && n < 256;
	if (ok && (self != runs_of || count != runs_lists)) {	// the game began anew
		if (runs) memset(runs, 0, runs_size * sizeof *runs);
		runs_used = 0;
		runs_lists = 0;
		runs_of = self;
		for (int i = 0; i < count && ok; i++) ok = runs_add(steps, lists[i] & 0xffffff, lists[i] >> 24);
	}
	if (ok && !runs) ok = runs_grow();
	if (!ok) {
		runs_of = 0;
		RET(gcall(list_was, 4, A(0), A(1), A(2), A(3)));
		return;
	}
	uint64_t h = HASH_START;
	for (uint32_t i = 0; i < n; i++) h = hash_step(h, what[i]);
	const struct run *e = run_find(steps, what, n, hash_end(h));
	if (e->at) { RET(e->at & 0xffffff); return; }
	if (!runs_add(steps, start, n)) runs_of = 0;
	RET(NOT_FOUND);
}
static struct hfn h_list = R("CTransitionTable::FindIdenticalTransitionList (mac32 patch)", t_find_list);

static int apply_list(struct image *img)
{
	list_was = patch_take_over(img, "__ZNK16CTransitionTable27FindIdenticalTransitionListEjtj", &h_list);
	return list_was != 0;
}

const struct guest_patch patch_source2024_checkerboard = {
	.library = "materialsystem.dylib",
	.sha256 = "53ee91054e5ec7e142131ec3577dbbde8acc935d1a8c65e42078d09b9c93b00f",
	.game = "Half-Life 2 (Nov 2024 build)",
	.what = "new textures are prepared without a pause",
	.apply = apply_checkerboard,
};
const struct guest_patch patch_source2024_font_pages = {
	.library = "vguimatsurface.dylib",
	.sha256 = "6d5d9660de74e0e74d8cf7bbc42032bcc1f38302f6d7a086ee2d6350732be87d",
	.game = "Half-Life 2, Portal (Nov 25 2024 builds)",
	.what = "new pages of letters are made without a pause",
	.apply = apply_font_page,
};
const struct guest_patch patch_source2024_state_lists = {
	.library = "shaderapidx9.dylib",
	.sha256 = "0e167522b54481aed96c031d754cdc666da20494d6acc92db1f769e07558c4a8",
	.game = "Half-Life 2 (Nov 2024 build)",
	.what = "drawing states of new materials are found quickly",
	.apply = apply_list,
};
