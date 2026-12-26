// Applies the patches in patches/ when their library loads. A patch runs only
// on the exact build it names (SHA-256 of the i386 slice), so a fixed build
// from the vendor is left alone. MAC32_NOPATCH=1 turns all patches off, to
// tell a loader bug from a patch bug.
#include "patches.h"
#include <string.h>
#include <sys/mman.h>
#include <CommonCrypto/CommonDigest.h>

// ---- the list: one entry per file in patches/ ----------------------------------
extern const struct guest_patch patch_goldsrc_gameui, patch_goldsrc_client, patch_goldsrc_video, patch_goldsrc_lambert, patch_goldsrc_client_math, patch_goldsrc_particles;
extern const struct guest_patch patch_source2024_vguimatsurface, patch_source2024_checkerboard, patch_source2024_font_pages, patch_source2024_state_lists, patch_hl2_workers, patch_css2017_workers, patch_tf2_workers, patch_hl2_cvars, patch_css2017_cvars, patch_tf2_cvars, patch_hl2_bones, patch_episodic_bones, patch_lostcoast_bones, patch_portal_bones, patch_css2017_bones, patch_tf2_bones, patch_css2024_launcher, patch_css2017_server, patch_css2017_client, patch_css2017_engine, patch_lostcoast_server_locks, patch_lostcoast_client_locks, patch_miles_mp3, patch_tf2_client, patch_tf2_engine, patch_tf2_fonts, patch_css2017_fonts, patch_tf2_textures, patch_css2017_light_maps, patch_tf2_light_maps, patch_source2024_ground_shadows, patch_css2017_ground_shadows, patch_tf2_ground_shadows, patch_hl2_server_saves, patch_hl2_client_saves, patch_episodic_server_saves, patch_episodic_client_saves, patch_lostcoast_server_saves, patch_lostcoast_client_saves, patch_portal_server_saves, patch_portal_client_saves;
extern const struct guest_patch patch_halflife_server, patch_halflife_client, patch_halflife_client_math, patch_halflife_x87_client;
extern const struct guest_patch patch_goldsrc_walls, patch_goldsrc_water, patch_goldsrc_streams, patch_goldsrc_hulls, patch_goldsrc_model_textures, patch_goldsrc_vgui_text, patch_goldsrc_fonts, patch_goldsrc_exact, patch_goldsrc_events, patch_goldsrc_files, patch_goldsrc_weapons, patch_goldsrc_moves, patch_goldsrc_pending, patch_goldsrc_move_math, patch_goldsrc_engine_copies, patch_goldsrc_client_copies, patch_goldsrc_light, patch_goldsrc_cvar, patch_goldsrc_restart;
extern const struct guest_patch patch_goldsrc_x87_engine, patch_goldsrc_x87_cs16, patch_goldsrc_x87_client, patch_goldsrc_x87_particles;
extern const struct guest_patch patch_goldsrc_x87_exact_engine, patch_goldsrc_x87_exact_halflife, patch_goldsrc_x87_exact_client, patch_goldsrc_x87_exact_server;
static const struct guest_patch *const all[] = {
	&patch_source2024_vguimatsurface,
	&patch_source2024_checkerboard,
	&patch_source2024_font_pages,
	&patch_source2024_state_lists,
	&patch_hl2_workers,
	&patch_css2017_workers,
	&patch_tf2_workers,
	&patch_hl2_cvars,
	&patch_css2017_cvars,
	&patch_tf2_cvars,
	&patch_hl2_bones,
	&patch_episodic_bones,
	&patch_lostcoast_bones,
	&patch_portal_bones,
	&patch_css2017_bones,
	&patch_tf2_bones,
	&patch_source2024_ground_shadows,
	&patch_css2017_ground_shadows,
	&patch_tf2_ground_shadows,
	&patch_hl2_server_saves,
	&patch_hl2_client_saves,
	&patch_episodic_server_saves,
	&patch_episodic_client_saves,
	&patch_lostcoast_server_saves,
	&patch_lostcoast_client_saves,
	&patch_portal_server_saves,
	&patch_portal_client_saves,
	&patch_css2024_launcher,
	&patch_css2017_server,
	&patch_css2017_client,
	&patch_css2017_engine,
	&patch_lostcoast_server_locks,
	&patch_lostcoast_client_locks,
	&patch_miles_mp3,
	&patch_tf2_client,
	&patch_tf2_engine,
	&patch_tf2_fonts,
	&patch_css2017_fonts,
	&patch_halflife_server,
	&patch_halflife_client,
	&patch_tf2_textures,
	&patch_css2017_light_maps,
	&patch_tf2_light_maps,
	&patch_goldsrc_gameui,
	&patch_goldsrc_client,
	&patch_goldsrc_video,
	&patch_goldsrc_restart,
	&patch_goldsrc_lambert,
	&patch_goldsrc_client_math,
	&patch_halflife_client_math,
	&patch_goldsrc_particles,
	&patch_goldsrc_walls,
	&patch_goldsrc_water,
	&patch_goldsrc_streams,
	&patch_goldsrc_model_textures,
	&patch_goldsrc_vgui_text,
	&patch_goldsrc_fonts,
	&patch_goldsrc_exact,
	&patch_goldsrc_events,
	&patch_goldsrc_pending,
	&patch_goldsrc_files,
	&patch_goldsrc_cvar,
	&patch_goldsrc_weapons,
	&patch_goldsrc_moves,
	&patch_goldsrc_move_math,
	// after the patches above, which check the shipped bytes of places these change
	&patch_goldsrc_engine_copies,
	&patch_goldsrc_client_copies,
	&patch_goldsrc_light,
	// after those above: it translates functions as they left them, and they
	// check the original bytes it overwrites
	&patch_goldsrc_x87_engine,
	&patch_goldsrc_x87_cs16,
	&patch_goldsrc_x87_client,
	&patch_halflife_x87_client,
	&patch_goldsrc_x87_particles,
	// last: it keeps the faster code the others put in, and the drawing copies
	// above are made from entries it has not taken yet
	&patch_goldsrc_x87_exact_engine,
	&patch_goldsrc_x87_exact_halflife,
	&patch_goldsrc_hulls,
	&patch_goldsrc_x87_exact_client,
	&patch_goldsrc_x87_exact_server,
};

int patch_jump(struct image *img, const char *fn, struct hfn *h)
{
	g32 at = macho_local_sym(img, fn);
	if (!at) return 0;
	g32 to = hfn_stub(h);
	uint8_t *p = G2H(at);
	int32_t rel = (int32_t)(to - (at + 5));
	p[0] = 0xe9;					// jmp rel32
	memcpy(p + 1, &rel, 4);
	return 1;
}

// see patches.h
g32 patch_take_over(struct image *img, const char *fn, struct hfn *h)
{
	static const uint8_t start[5] = { 0x55, 0x89, 0xe5, 0x53, 0x57 };
	static g32 page;
	static uint32_t used;
	g32 at = macho_local_sym(img, fn);
	if (!at || memcmp(G2H(at), start, sizeof start)) return 0;
	if (!page) page = low_pages(4096, PROT_READ | PROT_WRITE | PROT_EXEC);
	g32 was = page + used;
	used += 16;
	uint8_t *p = G2H(was);
	int32_t rel = (int32_t)(at - was - 5);
	memcpy(p, start, sizeof start);
	p[5] = 0xe9;					// jmp to the rest
	memcpy(p + 6, &rel, 4);
	return patch_jump(img, fn, h) ? was : 0;
}

static void sha256_hex(const uint8_t *data, size_t n, char out[65])
{
	uint8_t d[CC_SHA256_DIGEST_LENGTH];
	CC_SHA256(data, (CC_LONG)n, d);
	for (int i = 0; i < CC_SHA256_DIGEST_LENGTH; i++) snprintf(out + 2 * i, 3, "%02x", d[i]);
}

void apply_guest_patches(struct image *img)
{
	const char *path = macho_path_of(img), *base = strrchr(path, '/');
	base = base ? base + 1 : path;
	char hash[65] = "";
	// Counter-Strike 1.6 and Half-Life have patches of their own for these places
	if (!playing_goldsrc && !getenv("MAC32_NOPATCH")) {
		extern int macho_section(struct image *img, const char *seg, const char *sect, g32 *addr, uint32_t *size);
		g32 text;
		uint32_t size;
		int n = macho_section(img, "__TEXT", "__text", &text, &size) ? patch_sincos(text, size) : 0;
		if (n) LOG("%s: %d places compute sin and cos without x87\n", base, n);
	}
	for (size_t i = 0; i < sizeof all / sizeof all[0]; i++) {
		const struct guest_patch *p = all[i];
		if (strcmp(base, p->library)) continue;
		if (p->tested_games && !(p->tested_games & playing_goldsrc)) continue;
		if (getenv("MAC32_NOPATCH")) {
			fprintf(stderr, "[mac32] patch for %s (%s) skipped: MAC32_NOPATCH is set\n", base, p->game);
			continue;
		}
		if (!*hash) {
			size_t n;
			const uint8_t *f = macho_file_bytes(img, &n);
			sha256_hex(f, n, hash);
		}
		if (strcmp(hash, p->sha256)) {
			LOG("patch for %s (%s) not applied: this build is %.16s..., the patch is for %.16s...\n",
			    base, p->game, hash, p->sha256);
			continue;
		}
		int applied = p->apply(img);
		if (applied == PATCH_OFF) continue;
		if (applied) fprintf(stderr, "[mac32] patched %s (%s): %s\n", base, p->game, p->what);
		else fprintf(stderr, "[mac32] patch for %s (%s) matched the build but could not be applied\n", base, p->game);
	}
}
