// The program that starts the GoldSrc games (hl_osx): a restart is a fresh start.
//
// Apply on the Video page saves the settings and restarts the game. hl_osx does
// that by closing the engine's library and opening it again, for which it has to
// be loaded anew, with its variables as they were at first. Mac32 unloads
// nothing, so the engine went on with what the first run had left: memory long
// freed, which crashed in SV_SetMaxclients.
//
// At that point the engine has ended and everything is saved, and the command
// line holds what the next run is to get. So Mac32 starts itself again with it.
#include "../src/patches.h"
#include <string.h>

static g32 command_line;		// ICommandLine **

static void restart(uint32_t *args, struct hres *r)
{
	(void)args; (void)r;
	g32 object = *(g32 *)G2H(command_line);
	restart_program(G2H(*(g32 *)G2H(object + 4)));	// CCommandLine's text
}
static struct hfn restart_entry = R("mac32_goldsrc_restart", restart);

static int apply(struct image *img)
{
	g32 fn = macho_local_sym(img, "_main");
	command_line = macho_local_sym(img, "_cmdline");
	if (!fn || !command_line) return 0;
	// testb %al, %al; jne to the start of the loop: "run once more". What it goes
	// to instead does not come back.
	g32 site = fn + 0x6f0;
	uint8_t *p = G2H(site);
	static const uint8_t again[] = { 0x84, 0xc0, 0x0f, 0x85, 0x78, 0xfb, 0xff, 0xff };
	if (memcmp(p, again, sizeof again)) return 0;
	int32_t rel = (int32_t)(hfn_stub(&restart_entry) - (site + sizeof again));
	memcpy(p + 4, &rel, sizeof rel);
	return 1;
}

const struct guest_patch patch_goldsrc_restart = {
	.library = "hl_osx",
	.sha256 = "986f1ff1d93468e4bdbbead7a45e4bcd49768b3a38a5029385ee6f25a9caaff8",
	.game = "GoldSrc",
	.what = "a restart after new video settings is a fresh start",
	.apply = apply,
};
