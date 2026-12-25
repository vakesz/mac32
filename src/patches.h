// Fixes for bugs in games' own 32-bit code, applied in memory when a library
// loads. One file per game library in patches/; each names the exact build
// (SHA-256 of its i386 code) it was written for and steps aside for any other.
#pragma once
#include "thunks.h"

struct image;
struct guest_patch {
	const char *library;	// file name, e.g. "vguimatsurface.dylib"
	const char *sha256;	// of the library's i386 slice: the one build this fixes
	const char *game;	// who ships that build
	const char *what;	// one line for the log
	int (*apply)(struct image *img);	// nonzero when applied, or PATCH_OFF
	int tested_games;		// CS16 | HALF_LIFE: other mods share the library, but the patch is only tested with these; 0: any
};
enum { PATCH_OFF = -1 };		// not wanted in this run

int patch_sincos(g32 start, uint32_t size);	// faster fsincos in this code (sincos.c); returns how many
// replace the function named fn (local symbols too) with a jump to host code
int patch_jump(struct image *img, const char *fn, struct hfn *h);
// the same for a function whose code starts with push ebp / mov ebp, esp /
// push ebx / push edi; returns a way to call it as it was, or 0
g32 patch_take_over(struct image *img, const char *fn, struct hfn *h);
void goldsrc_hulls_ready(g32 model, g32 header);	// goldsrc_hulls.c: a model of a level being loaded
// main.c: ends this run and starts the program again, in the same process, with this
// command line (the first word is the program); does not return
void restart_program(const char *command_line) __attribute__((noreturn));
int goldsrc_patch_background_scale(g32 at, const uint8_t call[5]);
