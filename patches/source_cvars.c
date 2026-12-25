// Source engine (Half-Life 2 with its episodes and Lost Coast, Counter-Strike: Source,
// Team Fortress 2): finding a setting by its name.
//
// CCvar::FindCommandBase goes through the list of all settings and compares each
// name. The engine does this twice in every frame just to draw the menus and the
// screen's edges, 0.1 ms or more. Here a setting that was found is remembered. That
// stays right until settings are removed: a name is only once in the list, and new
// ones go to its front.
#include "../src/patches.h"
#include <stdatomic.h>
#include <string.h>

#define U32(a) (*(uint32_t *)G2H(a))
// CCvar: +0x30 the first one. ConCommandBase: +4 the next one, +8 is it in the list
enum { FIRST = 0x30, NEXT = 4, LISTED = 8, M_IS_LISTED = 0x1c };

static g32 find, remove_all;
static _Atomic uint32_t removals = 1;

static void t_find(uint32_t *args, struct hres *r)
{
	static _Thread_local struct { g32 name, found; uint32_t removals; char text[52]; } seen[128];	// 64 bytes each
	const g32 cvar = A(0), name = A(1);
	const char *text = G2H(name);
	const uint32_t i = (name >> 2 ^ name >> 9) & 127, now = atomic_load(&removals);
	if (name && seen[i].name == name && seen[i].removals == now && !strcmp(seen[i].text, text)) {
#ifdef CHECK_PATCHES
		static int n, bad;
		bad += (g32)gcall(find, 2, cvar, name) != seen[i].found;
		if (!(++n % 5000)) fprintf(stderr, "[check] settings by name %d, different %d\n", n, bad);
#endif
		RET(seen[i].found);
		return;
	}
	const g32 found = (g32)gcall(find, 2, cvar, name);
	if (found && strlen(text) < sizeof seen[i].text) {
		seen[i].name = name, seen[i].found = found, seen[i].removals = now;
		strcpy(seen[i].text, text);
	}
	RET(found);
}

// CCvar::UnregisterConCommand(this, one)
static void t_remove(uint32_t *args, struct hres *r)
{
	(void)r;
	const g32 cvar = A(0), one = A(1);
	if (!(gcall(U32(U32(one) + M_IS_LISTED), 1, one) & 0xff)) return;
	*(uint8_t *)G2H(one + LISTED) = 0;
	for (g32 link = cvar + FIRST; U32(link); link = U32(link) + NEXT)
		if (U32(link) == one) { U32(link) = U32(one + NEXT); U32(one + NEXT) = 0; break; }
	atomic_fetch_add(&removals, 1);
}

// CCvar::UnregisterConCommands(this, those of this library)
static void t_remove_all(uint32_t *args, struct hres *r)
{
	RET(gcall(remove_all, 2, A(0), A(1)));
	atomic_fetch_add(&removals, 1);
}

static struct hfn h_find = R("CCvar::FindCommandBase (mac32 patch)", t_find),
		  h_remove = R("CCvar::UnregisterConCommand (mac32 patch)", t_remove),
		  h_remove_all = R("CCvar::UnregisterConCommands (mac32 patch)", t_remove_all);

static int apply(struct image *img)
{
	return patch_jump(img, "__ZN5CCvar20UnregisterConCommandEP14ConCommandBase", &h_remove) &&
	       (remove_all = patch_take_over(img, "__ZN5CCvar21UnregisterConCommandsEi", &h_remove_all)) &&
	       (find = patch_take_over(img, "__ZN5CCvar15FindCommandBaseEPKc", &h_find));
}

#define CVARS(name, hash, title) \
	const struct guest_patch name = { .library = "libvstdlib.dylib", .sha256 = hash, .game = title, \
		.what = "finds a setting by its name at once", .apply = apply }
CVARS(patch_hl2_cvars, "0305b99d8d3ce20b47aa07356cced03c3e9383be9b20b06cd474c75a7e2a079f", "Half-Life 2, its episodes and Lost Coast (Nov 2024 build)");
CVARS(patch_css2017_cvars, "e487859f5a5444d8c3eaafeec745dc4fb51aed22d94d5213710e73c7433f9d69", "Counter-Strike: Source (2017 build)");
CVARS(patch_tf2_cvars, "af644f758c10bcd8dd49d46df931cb0792e223b0f5c3b3a0031cf7cf01910f78", "Team Fortress 2 (Jan 2024 build)");
