// Source engine (Half-Life 2 with its episodes and Lost Coast, Portal,
// Counter-Strike: Source, Team Fortress 2): the poses of the characters.
//
// The game can work out the bones of the models it drew in the last frame on its other
// threads, before the main thread needs them. The setting for that is hidden and off. And
// the sums for each bone go through calls that return numbers in x87 registers, which
// Rosetta emulates; guest/fastlibc.c has the same sums without.
#include "../src/patches.h"
#include <os/lock.h>
#include <string.h>
#include <sys/mman.h>

#define U32(a) (*(uint32_t *)G2H(a))

static const char *const functions[][2] = {
	{ "__Z15QuaternionAlignRK10QuaternionS1_RS_", "_quaternion_align" },
	{ "__Z15QuaternionSlerpRK10QuaternionS1_fRS_", "_quaternion_slerp" },
	{ "__Z22QuaternionSlerpNoAlignRK10QuaternionS1_fRS_", "_quaternion_slerp_no_align" },
	{ "__Z15QuaternionScaleRK10QuaternionfRS_", "_quaternion_scale" },
	{ "__Z19QuaternionNormalizeR10Quaternion", "_quaternion_normalize" },
	{ "__Z15AngleQuaternionRK11RadianEulerR10Quaternion", "_angle_quaternion" },
	{ "__Z9V_stricmpPKcS0_", "_compare_no_case" },
};
enum { FUNCTIONS = sizeof functions / sizeof *functions };

#ifdef CHECK_PATCHES
#include <math.h>
#include <stdlib.h>
// the game's function and ours, with many quaternions
static void compare(int which, g32 game, g32 ours)
{
	if (which == FUNCTIONS - 1) return;		// letters
	const g32 at = low_pages(4096, PROT_READ | PROT_WRITE);
	float *q = G2H(at), worst = 0;		// a, b, the result, the other result
	int bad = 0, n = 50000;
	for (int i = 0; i < n; i++) {
		float in[8], t = (float)drand48();
		uint32_t part;
		for (int k = 0; k < 2; k++) {
			float len = 0;
			for (int j = 0; j < 4; j++) { in[4 * k + j] = k && i % 3 == 0 ? in[j] + (float)(drand48() * .02 - .01) : (float)(drand48() * 2 - 1); len += in[4 * k + j] * in[4 * k + j]; }
			if (i % 7) for (int j = 0; j < 4; j++) in[4 * k + j] /= sqrtf(len);
		}
		if (which == 5) for (int j = 0; j < 3; j++) in[j] *= i % 50 ? 3.2f : 2000;	// angles
		memcpy(&part, &t, 4);
		for (int k = 0; k < 2; k++) {
			const g32 fn = k ? ours : game, to = at + 32 + 16 * (g32)k;
			memcpy(q, in, sizeof in);
			memset(G2H(to), 0, 16);
			if (which == 0) gcall(fn, 3, at, at + 16, to);
			else if (which < 3) gcall(fn, 4, at, at + 16, part, to);
			else if (which == 3) gcall(fn, 3, at, part, to);
			else if (which == 4) { gcall(fn, 1, at); memcpy(G2H(to), q, 16); }
			else gcall(fn, 2, at, to);
		}
		if (memcmp(q + 8, q + 12, 16)) bad++;
		for (int j = 0; j < 4; j++) worst = fmaxf(worst, fabsf(q[8 + j] - q[12 + j]));
	}
	fprintf(stderr, "[check] %s: %d, different %d, by at most %g\n", functions[which][1], n, bad, (double)worst);
}
#endif

// Some of the bones cannot wait for that. The game first places the camera, asks whether
// it is under water, and so finds the places of all that moved, among them the weapons in
// the hands of the players. So the main thread worked out every player alone, before the
// other threads began. Those it needed so early in the last frame are now done by all
// threads right before.
static struct {
	g32 run, was, models, count, frame, turn, list, on, some;
	uint32_t frame_of;		// where a model has the frame of its bones
	g32 needed[256];
	int nneeded;
} early;

static void early_bones(void)
{
	g32 *some = G2H(early.some);
	const g32 *all = G2H(U32(early.models));
	const int n = (int)U32(early.count);
	int k = 0;
	for (int i = 0; i < n && k < 256; i++)		// a model that is gone is not in the game's list
		for (int j = 0; j < early.nneeded; j++) if (all[i] == early.needed[j]) { some[k++] = all[i]; break; }
	if (k < 2) return;
	// Things that moved wait in a list for their new place. A thread that traces a line for
	// a foot would do that work, and need the bones other threads are at: put it away.
	uint32_t *moved = G2H(early.list + 0x10), first = moved[0];
	const uint32_t put_away = moved[1] & 0xffff, turn = U32(early.turn);
	const g32 models = U32(early.models);
	moved[0] = 0, moved[1] &= 0xffff0000;
	U32(early.models) = early.some, U32(early.count) = (uint32_t)k;
	gcall(early.run, 0);
	U32(early.models) = models, U32(early.count) = (uint32_t)n, U32(early.turn) = turn;
	if (!put_away) return;
	if (moved[0]) {					// what was added meanwhile goes before the rest
		g32 last = moved[0];
		while (U32(last)) last = U32(last);
		U32(last) = first, first = moved[0];
	}
	moved[0] = first, moved[1] += put_away;
}

static void t_camera(uint32_t *args, struct hres *r)
{
	(void)r;
	if (*(uint8_t *)G2H(early.on)) early_bones();
	gcall(early.was, 1, A(0));
	const g32 *all = G2H(U32(early.models));
	const uint32_t frame = U32(early.frame);
	early.nneeded = 0;
	for (int i = 0, n = (int)U32(early.count); i < n && early.nneeded < 256; i++)
		if (U32(all[i] + early.frame_of) == frame) early.needed[early.nneeded++] = all[i];
}
static struct hfn h_camera = R("CViewRender::OnRenderStart (mac32 patch)", t_camera);

static int apply_early(struct image *img)
{
	static const uint8_t stores[] = { 0x48, 0x89, 0x81 }, empty[2][5] = { { 0x66, 0x83, 0x7b, 0x14 }, { 0x66, 0x83, 0x7f, 0x14 } };	// decl %eax; movl %eax, x(%ecx). cmpw $0, 0x14(%ebx or %edi)
	const g32 forget = macho_local_sym(img, "__ZN15C_BaseAnimating19InvalidateBoneCacheEv");
	const g32 moved = macho_local_sym(img, "__ZN32CDirtySpatialPartitionEntityList10OnPreQueryEi");
	early.run = macho_local_sym(img, "__ZN15C_BaseAnimating17ThreadedBoneSetupEv");
	early.models = macho_local_sym(img, "_g_PreviousBoneSetups");
	early.count = early.models + 12;
	early.frame = macho_local_sym(img, "__ZL19g_iModelBoneCounter");
	early.turn = macho_local_sym(img, "__ZL22g_iPreviousBoneCounter");
	early.list = macho_local_sym(img, "__ZL13s_DirtyKDTree");
	early.on = macho_local_sym(img, "__ZL22g_bDoThreadedBoneSetup");
	if (!forget || !moved || !early.run || !early.models || !early.frame || !early.turn || !early.list || !early.on) return 0;
	const uint8_t *at = memmem(G2H(forget), 0x20, stores, sizeof stores);
	if (!at || (!memmem(G2H(moved), 0x60, empty[0], 5) && !memmem(G2H(moved), 0x60, empty[1], 5))) return 0;
	memcpy(&early.frame_of, at + 3, 4);
	early.some = low_pages(4096, PROT_READ | PROT_WRITE);
	return (early.was = patch_take_over(img, "__ZN11CViewRender13OnRenderStartEv", &h_camera)) != 0;
}

// Half-Life 2, its episodes and Portal note for the server how high the ground is under each
// character that walks. That is part of the pose, and all go into one list, which has no
// lock: two threads that make it longer at once write outside of it.
static g32 note_ground;
static void t_note_ground(uint32_t *args, struct hres *r)
{
	static os_unfair_lock lock = OS_UNFAIR_LOCK_INIT;
	(void)r;
	os_unfair_lock_lock(&lock);
	gcall(note_ground, 4, A(0), A(1), A(2), A(3));
	os_unfair_lock_unlock(&lock);
}
static struct hfn h_note_ground = R("CInput::AddIKGroundContactInfo (mac32 patch)", t_note_ground);

static int apply(struct image *img)
{
	static const uint8_t is_on[] = { 0x83, 0x78, 0x30, 0x00, 0x0f, 0x95 };	// cmpl $0, 0x30(%eax); setne
	const g32 setup = macho_local_sym(img, "__ZN15C_BaseAnimating17ThreadedBoneSetupEv");
	uint8_t *test = setup ? memmem(G2H(setup), 0x30, is_on, sizeof is_on) : NULL;
	g32 game[FUNCTIONS], ours[FUNCTIONS];
	if (!test) return 0;
	static const char note[] = "__ZN6CInput22AddIKGroundContactInfoEiff";
	if (macho_local_sym(img, note) && !(note_ground = patch_take_over(img, note, &h_note_ground))) return 0;
	for (int i = 0; i < FUNCTIONS; i++) {
		game[i] = macho_local_sym(img, functions[i][0]);
		ours[i] = fastlibc_code_for(functions[i][1], NULL);
		if (!game[i] || !ours[i]) return 0;
	}
#ifdef CHECK_PATCHES
	// the library's code cannot run yet while it is being changed
	g32 text, stubs;
	uint32_t size;
	extern int macho_section(struct image *img, const char *seg, const char *sect, g32 *addr, uint32_t *size);
	if (!macho_section(img, "__TEXT", "__text", &text, &size) || !macho_section(img, "__TEXT", "__symbol_stub", &stubs, &size)) return 0;
	const g32 low = text & ~0xfffu, all = stubs + size - low;
	mprotect(G2H(low), all, PROT_READ | PROT_EXEC);
	for (int i = 0; i < FUNCTIONS; i++) compare(i, game[i], ours[i]);
	mprotect(G2H(low), all, PROT_READ | PROT_WRITE);
#endif
	for (int i = 0; i < FUNCTIONS; i++) {
		const g32 rel = ours[i] - (game[i] + 5);
		uint8_t *p = G2H(game[i]);
		p[0] = 0xe9;
		memcpy(p + 1, &rel, 4);
	}
	test[3] = 0x7f;		// compared with a number the setting never has
	return apply_early(img);
}

#define BONES(name, hash, title) \
	const struct guest_patch name = { .library = "client.dylib", .sha256 = hash, .game = title, \
		.what = "poses on several threads and without x87", .apply = apply }
BONES(patch_hl2_bones, "c4ee76bdab1847da032bd0a68074171b944cadb97b0a3f4d29b2bac6a8a80e94", "Half-Life 2 (Nov 2024 build)");
BONES(patch_episodic_bones, "4ba62d1956056474a8f4db1e87a3a2dd352cb87742404c0afd7ad5a34e9e7d52", "Half-Life 2 episodes (Nov 2024 build)");
BONES(patch_lostcoast_bones, "7ef48902089012a7dd71b52ab96a452c7afa5972567acd236e7a171f57f58f90", "Lost Coast (Nov 2024 build)");
BONES(patch_portal_bones, "7123b779c90e28f02864d4a86fd38b292f2e4fb28bbbf9278e90bf441982c1af", "Portal (Nov 2024 build)");
BONES(patch_css2017_bones, "5576b87a955d57294e4a76f0cb7c395af61a01e20f736d72bf596d3b38b436ff", "Counter-Strike: Source (2017 build)");
BONES(patch_tf2_bones, "c5f4d7a35c029967b81f4d56edd63f8c744c39657fa14879e85c81083d470e81", "Team Fortress 2");
