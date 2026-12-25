// Runs x87 code that movement, prediction and the server depend on as SSE2,
// exact to the bit. src/x87exact.h makes the copies: they compute in double,
// prove for each value that leaves a register that x87 would have given the same,
// and let x87 work it out where that cannot be proved.
//
// This comes last, when the other patches are in, and copies each function from
// the shipped bytes. Of what other patches changed inside, a copy
//   - keeps the calls into host code named in the table (kept),
//   - takes back the runs goldsrc_copies.c converted: the copy stores floats with
//     SSE anyway, and those runs would lead back into the original,
//   - refuses anything else, and the function stays as it is.
// Functions whose first instruction already leads to faster code stay as they are,
// but for two that the copies make faster yet (over).
// Calls in the copies go through the patched entries, so those are still used.
// tools/test-goldsrc-x87-exact.c runs movement, prediction and the server against the
// shipped libraries, tools/test-x87-any.c every single function.
#include "../src/patches.h"
#include "../src/x87sse.h"
#include <string.h>
#include <sys/mman.h>

struct function { const char *name; uint32_t at, size; struct { uint16_t from, to; } kept[2]; int over; };	// over: also where goldsrc_move_math.c put a jump at the start

#define F(n, a, ...) { .name = n, .at = a, .size = __VA_ARGS__ }

// Callees come before their callers, so that the calls link directly. Not here because
// a copy is no faster: _PM_SplineFraction, _PM_SimpleSpline, and in client.dylib, where
// goldsrc_copies.c has done them, _PM_PlayStepSound and _PM_GetRandomStuckOffsets.
static const struct function engine[] = {
	F("__PM_TestPlayerPosition", 0x2a670, 0x5f0),
	F("__PM_PlayerTrace", 0x2ad10, 0xa80, .kept = { { 0xa30, 0xa35 } }),	// the loop in goldsrc_exact.c
	F("_CL_RunUsercmd", 0x892f0, 0x970),
	F("_CL_PredictMove", 0x89f30, 0xa10),
	F("_CL_DecayLights", 0x97770, 0x170),
	F("_Mod_PointInLeaf", 0xaca10, 0xa0),
	F("_SV_AddToFatPVS", 0x52140, 0xe0),
	F("_SV_AddToFatPAS", 0x52290, 0xf0),
	F("_SV_Physics_Pusher", 0x60160, 0x280),
	F("_SV_Physics", 0x61da0, 0x3a0),
	F("_SV_SetupMove", 0x66250, 0x7a0),
	F("_SV_QueryMovevarsChanged", 0x49b60, 0x520),
	F("_DELTA_MarkSendFields", 0xdff0, 0x2f0),
	F("_DELTA_ParseDelta", 0xea30, 0xae0),
	F("_SPR_Set", 0x85b50, 0xd0),
	F("_Draw_FillRGBABlend", 0xa99d0, 0x200),
	F("_SND_Spatialize", 0xeae70, 0x260),
	F("_Length", 0x255b0, 0x20),
	F("_VectorNormalize", 0x255d0, 0x60),
	F("_InterpolateAngles", 0x25210, 0x1f0),
	F("_CL_PureOrigin", 0x8ad20, 0x250),		// where the others are between two updates
	F("_CL_ComputePlayerOrigin", 0x8af70, 0xb0),
	F("_CL_LinkPlayers", 0x841b0, 0x510),
	F("_CL_InterpolateModel", 0x81d00, 0x390),	// everything that is not a player
	F("_CL_ParametricMove", 0x815c0, 0x180),
	F("_CL_UpdatePositions", 0x8abd0, 0x80),
	F("_R_UpdateLatchedVars", 0x3eae0, 0xe0),
	F("_CL_ProcessEntityUpdate", 0x81740, 0x1e0),
	F("_CL_AddModelEffects", 0x83680, 0x1d0),
	F("_CL_AddVisibleEntity", 0xa1540, 0x100),
	F("_CL_LinkPacketEntities", 0x83940, 0x870),
	F("_CL_SetSolidEntities", 0x849a0, 0x3d0),
	// where a shot meets a model: its skeleton and the planes around its hit boxes
	F("_QuaternionSlerp", 0x33740, 0x2a3),
	F("_QuaternionMatrix", 0x339f0, 0xd7),
	F("_R_ConcatTransforms", 0x259a0, 0x13a),
	F("_AngleMatrix", 0x24f00, 0x140),
	F("_R_StudioCalcBoneAdj", 0x33ad0, 0x201),
	F("_R_StudioCalcBoneQuaterion", 0x33ce0, 0x5ae),
	F("_R_StudioCalcBonePosition", 0x34290, 0x26a),
	F("_R_StudioSlerpBones", 0x34500, 0x125),
	F("_SV_StudioSetupBones", 0x34700, 0x6fb),
	F("_R_StudioHull", 0x34e60, 0x824),
	// a level's walls and water when it is loaded
	F("_CalcSurfaceExtents", 0xaf030, 0x370),
	F("_BoundPoly", 0xd2940, 0xb0),
	F("_SubdividePolygon", 0xd29f0, 0x580),
	F("_GL_SubdivideSurface", 0xd2f70, 0x120),
	F("_BuildSurfaceDisplayList", 0xd9530, 0x3b0),
	// the frame, the network, time, sound and the view
	F("_MSG_ReadBitAngle", 0x5730, 0x50),
	F("_Host_FilterTime", 0x18250, 0x250),
	F("_Host_Speeds", 0x18600, 0x170),
	F("_Host_UpdateStats", 0x1a0d0, 0x1c0),
	F("_CL_EmitEntities", 0x855d0, 0x220),
	F("_CL_AdjustClock", 0x86530, 0x140),
	F("_CL_UpdateSoundFade", 0x91da0, 0x120),
	F("_CL_ParseServerMessage", 0xa6a60, 0x530),
	F("_CL_ReadPackets", 0x95a60, 0x410),
	F("_CL_ComputeClientInterpolationAmount", 0x97a80, 0x260),
	F("_CL_Move", 0x97d00, 0x990),
	F("_V_CheckGamma", 0xc2890, 0xd0),
	F("_V_UpdatePalette", 0xc2990, 0x150),
	F("_Con_DrawNotify", 0xe8c70, 0x2b0),
	F("_SCR_UpdateScreen", 0xc4660, 0x530),
	F("_S_UpdateAmbientSounds", 0xeba00, 0x200),
	F("_S_Update", 0xebc00, 0x1a0),
	F("_Voice_Idle", 0xf2d20, 0x470),
	F("__Host_Frame", 0x189f0, 0x310, .kept = { { 0x40, 0x45 } }),	// the call that goldsrc_pending.c leads elsewhere
	F("_Host_Frame", 0x18d00, 0x1a0),
	F("_RandomFloat", 0x31060, 0x170),
	F("_R_StudioClientEvents", 0x3b950, 0x330),
	F("_studioapi_GetTimes", 0x3f610, 0x40),
	F("__ZN7CEngine5FrameEv", 0x469d0, 0x100),
	F("_CL_CheckPredictionError", 0x89130, 0x1c0),
	F("_CL_ProcessPacket", 0x821e0, 0x280),
	F("_CL_ParseClientdata", 0x824e0, 0x540),
	F("_CL_Parse_Time", 0x86670, 0xb0),
	F("_hudGetViewAngles", 0xb0e70, 0x60),
	F("_hudSetViewAngles", 0xb0ed0, 0x50),
	F("_ClientDLL_DemoUpdateClientData", 0xb3280, 0x80),
	F("_V_SetRefParams", 0xc2ae0, 0x2a0),
	F("_R_PreDrawViewModel", 0xc6fb0, 0x2b0),
	F("_S_ExtraUpdate", 0xebf20, 0x50, .kept = { { 0x14, 0x19 } }),	// and goldsrc_events.c
	F("_R_RenderView", 0xc91b0, 0x1a0),
	F("_V_RenderView", 0xc2f00, 0x580),
	F("_V_CalcShake", 0xc3480, 0x1e0),
	F("_V_ApplyShake", 0xc3660, 0x90),
	F("_SCR_CalcRefdef", 0xc3e90, 0x150),
	F("_R_ForceCVars", 0xc79e0, 0x2e0),
	F("_R_DecalNode", 0xda300, 0x640),
	// what a hit sets off, in the frame that shows it
	F("_VectorScale", 0x25650, 0x30),
	F("_R_AllocParticle", 0xe5430, 0xb0),
	F("_R_BloodStream", 0xdf020, 0x3f0),
	F("_R_BloodSprite", 0x9ce80, 0x400),
	F("_R_DecalShoot_", 0xdb000, 0x330),
	F("_S_Update_", 0xebf70, 0x120),
	F("_S_LoadSound", 0xf0a00, 0x5d0),
	F("_S_MixChannelsToPaintbuffer", 0xecbb0, 0x800),
	F("_R_CheckVariables", 0xf9e10, 0xf0),
	F("__ZN8CCDAudio5FrameEv", 0xfe360, 0x190),
};
static const struct function client[] = {
	F("__Z6LengthPKf", 0x62d90, 0x20),
	F("__Z15VectorTransformPKfPA4_fPf", 0x7b60, 0x60),
	F("__Z20HUD_WeaponsPostThinkP13local_state_sS0_P9usercmd_sdj", 0x6540, 0xc80, .kept = { { 0x5e, 0x6f }, { 0x9a6, 0x9c4 } }),	// the loops in goldsrc_weapons.c
	F("_Length", 0x88b40, 0x20),
	F("_VectorScale", 0x88dc0, 0x30),
	F("_VectorMA", 0x88c00, 0x30),
	F("_VectorNormalize", 0x88d40, 0x60, .over = 1),		// the copies call these two without going through st0, which is faster still
	F("_PM_CatagorizeTextureType", 0x89c90, 0x190),
	F("_PM_UpdateStepSound", 0x89e20, 0x2c0),
	F("_PM_AddToTouched", 0x8a0e0, 0xc0),
	F("_PM_CheckVelocity", 0x8a1a0, 0x170, .over = 1),
	F("_PM_ClipVelocity", 0x8a310, 0xc0),
	F("_PM_AddCorrectGravity", 0x8a3d0, 0x80),
	F("_PM_FixupGravityVelocity", 0x8a450, 0x60),
	F("_PM_FlyMove", 0x8a4b0, 0x9f0),
	F("_PM_Accelerate", 0x8aea0, 0xf0),
	F("_PM_WalkMove", 0x8af90, 0x670),
	F("_PM_Friction", 0x8b600, 0x1d0),
	F("_PM_AirAccelerate", 0x8b7d0, 0xf0),
	F("_PM_WaterMove", 0x8b8c0, 0x340),
	F("_PM_AirMove", 0x8bc00, 0x1f0),
	F("_PM_CheckWater", 0x8be10, 0x1e0),
	F("_PM_CatagorizePosition", 0x8bff0, 0x350),
	F("_PM_CheckStuck", 0x8c3d0, 0x3e0),
	F("_PM_SpectatorMove", 0x8c7b0, 0x3c0),
	F("_PM_FixPlayerCrouchStuck", 0x8cbd0, 0xc0),
	F("_PM_Duck", 0x8cc90, 0x430),
	F("_PM_LadderMove", 0x8d0c0, 0x3e0),
	F("_PM_Ladder", 0x8d4a0, 0x100),
	F("_PM_WaterJump", 0x8d5a0, 0xc0),
	F("_PM_AddGravity", 0x8d660, 0x60),
	F("_PM_PushEntity", 0x8d6c0, 0x3a0),
	F("_PM_Physics_Toss", 0x8da60, 0x440),
	F("_PM_NoClip", 0x8dea0, 0xf0),
	F("_PM_PreventMegaBunnyJumping", 0x8df90, 0x70),
	F("_PM_Jump", 0x8e000, 0x3c0),
	F("_PM_CheckWaterJump", 0x8e3c0, 0x2b0),
	F("_PM_CheckFalling", 0x8e670, 0x1d0),
	F("_PM_CalcRoll", 0x8e920, 0xb0),
	F("_PM_DropPunchAngle", 0x8e9d0, 0x60),
	F("_PM_CheckParamters", 0x8ea30, 0x2c0),
	F("_PM_ReduceTimers", 0x8ecf0, 0x130),
	F("_PM_PlayerMove", 0x8ee30, 0x7d0),
	// input and the view
	F("__Z19EV_HLDM_FireBulletsiPfS_S_iS_S_S_fiiPii", 0x97d0, 0xc90),
	F("__Z13IN_ScaleMousePfS_", 0x2c2d0, 0x170),
	F("__Z12IN_MouseMovefP9usercmd_s", 0x2c440, 0x250),
	F("_HUD_AddEntity", 0x3da80, 0xf0),
	F("_HUD_TxferPredictionData", 0x3dd80, 0x1b0),
	F("__ZN4CHud5ThinkEv", 0x4b210, 0x2d0),
	F("__ZN4CHud16UpdateClientDataEP13client_data_sf", 0x51b90, 0xa0),
	F("_anglemod", 0x88220, 0x60),
	F("__Z15CL_AdjustAnglesfPf", 0x56c30, 0x350),
	F("_CL_CreateMove", 0x56f80, 0x570),
	F("__Z9V_CalcBobP12ref_params_s", 0x62ff0, 0x150),
	F("__Z14V_CalcGunAngleP12ref_params_s", 0x63480, 0xf0),
	F("__Z14V_CalcViewRollP12ref_params_s", 0x63600, 0x110),
	F("__Z18V_CalcNormalRefdefP12ref_params_s", 0x638a0, 0xbf0),
};
static const struct function server[] = {
	F("_Length", 0xb3ef0, 0x20),
	F("_VectorScale", 0xb4170, 0x30),
	F("_VectorMA", 0xb3fb0, 0x30),
	F("_VectorNormalize", 0xb40f0, 0x60),
	F("_AngleVectors", 0xb3630, 0x180),
	F("_PM_PlayStepSound", 0xad180, 0x590),
	F("_PM_CatagorizeTextureType", 0xad7a0, 0x190),
	F("_PM_UpdateStepSound", 0xad930, 0x2c0),
	F("_PM_AddToTouched", 0xadbf0, 0xc0),
	F("_PM_CheckVelocity", 0xadcb0, 0x170),
	F("_PM_ClipVelocity", 0xade20, 0xc0),
	F("_PM_AddCorrectGravity", 0xadee0, 0x80),
	F("_PM_FixupGravityVelocity", 0xadf60, 0x60),
	F("_PM_FlyMove", 0xadfc0, 0x9f0),
	F("_PM_Accelerate", 0xae9b0, 0xf0),
	F("_PM_WalkMove", 0xaeaa0, 0x670),
	F("_PM_Friction", 0xaf110, 0x1d0),
	F("_PM_AirAccelerate", 0xaf2e0, 0xf0),
	F("_PM_WaterMove", 0xaf3d0, 0x340),
	F("_PM_AirMove", 0xaf710, 0x1f0),
	F("_PM_CheckWater", 0xaf920, 0x1e0),
	F("_PM_CatagorizePosition", 0xafb00, 0x350),
	F("_PM_GetRandomStuckOffsets", 0xafe50, 0x70),
	F("_PM_CheckStuck", 0xafee0, 0x3e0),
	F("_PM_SpectatorMove", 0xb02c0, 0x330),
	F("_PM_FixPlayerCrouchStuck", 0xb0650, 0xc0),
	F("_PM_Duck", 0xb0710, 0x430),
	F("_PM_LadderMove", 0xb0b40, 0x3e0),
	F("_PM_Ladder", 0xb0f20, 0x100),
	F("_PM_WaterJump", 0xb1020, 0xc0),
	F("_PM_AddGravity", 0xb10e0, 0x60),
	F("_PM_PushEntity", 0xb1140, 0x3a0),
	F("_PM_Physics_Toss", 0xb14e0, 0x440),
	F("_PM_NoClip", 0xb1920, 0xf0),
	F("_PM_PreventMegaBunnyJumping", 0xb1a10, 0x70),
	F("_PM_Jump", 0xb1a80, 0x3c0),
	F("_PM_CheckWaterJump", 0xb1e40, 0x2b0),
	F("_PM_CheckFalling", 0xb20f0, 0x1d0),
	F("_PM_CalcRoll", 0xb23a0, 0xb0),
	F("_PM_DropPunchAngle", 0xb2450, 0x60),
	F("_PM_CheckParamters", 0xb24b0, 0x2c0),
	F("_PM_ReduceTimers", 0xb2770, 0x130),
	F("_PM_PlayerMove", 0xb28d0, 0x7d0),
	F("__Z13AddToFullPackP14entity_state_siP7edict_sS2_iiPh", 0x1cf20, 0x6c0),
	F("__ZL21SetObjectCollisionBoxP9entvars_s", 0xf270, 0x1a0),
};

#undef F

static g32 target(const uint8_t *jump)		// of a jmp or call rel32
{
	uint32_t rel;
	memcpy(&rel, jump + 1, 4);
	return H2G(jump) + 5 + rel;
}

// Puts what the copy is to be made from in place of the function's own bytes. NULL, or why not
static const char *source(const struct function *f, g32 fn, const uint8_t *file, uint8_t *bytes, uint32_t *at)
{
	const uint8_t *now = G2H(fn);
	memcpy(bytes, file + f->at, f->size);
	for (int k = 0; k < 2; k++) memcpy(bytes + f->kept[k].from, now + f->kept[k].from, f->kept[k].to - f->kept[k].from);
	for (uint32_t o = *at = 0; o < f->size; *at = o) {
		if (now[o] == bytes[o]) { o++; continue; }
		if (now[o] != 0xe9) return "changed by another patch";
		if (!o && !f->over) return "leads to faster code already";
		g32 to = target(now + o);
		if (to - fn < f->size) return "changed by another patch";
		for (o += 5; o < f->size && now[o] == 0xcc; o++) ;		// goldsrc_copies.c fills up like this
	}
	return NULL;
}

// The loop over things to hit calls host code and jumps back into _PM_PlayerTrace.
// A copy needs its own way there and back: a second one of the stub in goldsrc_exact.c.
enum { THINGS = 0xa30, THINGS_NEXT = 0xa38, THINGS_DONE = 0xa45, THINGS_FIRST = 0xc0 };
static const uint8_t loop[] = {
	0x68, 0, 0, 0, 0, 0x53, 0x55, 0xe8, 0, 0, 0, 0,				// pushl globals; pushl %ebx; pushl %ebp; call
	0x83, 0xc4, 0x0c, 0x89, 0xc3, 0x3b, 0x45, 0x18, 0x7c, 0x05, 0xe9, 0, 0, 0, 0,	// ...; jmp done
	0x8b, 0x55, 0x1c, 0x8b, 0x4d, 0x24, 0x85, 0xdb, 0x75, 0x05, 0xe9, 0, 0, 0, 0,	// ...; jmp first
	0xe9, 0, 0, 0, 0,								// jmp next
};
enum { LOOP_CALL = 7, LOOP_JUMPS = 20, LOOP_DONE = 22, LOOP_FIRST = 37, LOOP_NEXT = 42 };
static void lead(uint8_t *jump, g32 to)
{
	uint32_t rel = to - (H2G(jump) + 5);
	memcpy(jump + 1, &rel, 4);
}
static uint8_t *copy_loop(const uint8_t *from, g32 fn)
{
	// the same up to the jumps, whose length is the assembler's choice, and then jumps to the same places
	static const uint8_t numbers[] = { 1, LOOP_CALL + 1 };
	uint8_t plain[LOOP_JUMPS];
	memcpy(plain, from, sizeof plain);
	for (size_t i = 0; i < sizeof numbers; i++) memset(plain + numbers[i], 0, 4);
	if (memcmp(plain, loop, sizeof plain)) return NULL;
	const uint32_t ways[] = { THINGS_DONE, THINGS_FIRST, THINGS_NEXT };
	size_t found = 0;
	for (const uint8_t *p = from + LOOP_JUMPS; found < 3; p++) {
		if (p == from + 64) return NULL;
		if (*p == 0xe9 && target(p) == fn + ways[found]) found++;
	}
	uint8_t *to = G2H(low_pages(4096, PROT_READ | PROT_WRITE | PROT_EXEC));
	if (!to) return NULL;
	memcpy(to, loop, sizeof loop);
	memcpy(to + 1, from + 1, 4);
	lead(to + LOOP_CALL, target(from + LOOP_CALL));
	return to;
}

static int translate(const struct function *f, g32 fn, const uint8_t *file, struct x87sse_result *r)
{
	uint8_t *patched = malloc(f->size), *bytes = malloc(f->size), *things = NULL;
	uint32_t at = 0, entries[] = { THINGS_FIRST, THINGS_NEXT, THINGS_DONE };
	g32 places[3];
	int ok = 0;
	if (!patched || !bytes) { r->fail = "out of memory"; goto out; }
	memcpy(patched, G2H(fn), f->size);
	if ((r->fail = source(f, fn, file, bytes, &at))) { r->fail_at = fn + at; goto out; }
	if (f->kept[0].from == THINGS && bytes[THINGS] == 0xe9 && !(things = copy_loop(G2H(target(G2H(fn + THINGS))), fn))) {
		r->fail = "its loop is not the one known", r->fail_at = fn + THINGS;
		goto out;
	}
	memcpy(G2H(fn), bytes, f->size);
	if (things) lead(G2H(fn + THINGS), H2G(things));
	ok = x87sse_translate_exact(fn, f->size, entries, things ? 3 : 0, places, r);
	memcpy(G2H(fn), patched, f->size);
	if (ok && things) lead(things + LOOP_FIRST, places[0]), lead(things + LOOP_NEXT, places[1]), lead(things + LOOP_DONE, places[2]);
out:
	free(patched); free(bytes);
	return ok;
}

// Drawing, but Half-Life's server also asks it what comes along to the next map.
// Counter-Strike 1.6 has the faster copy of goldsrc_x87.c.
static const struct function halflife_engine[] = { { .name = "_PVSNode", .at = 0x2d8e0, .size = 0xf0 } };

static int make_copies(struct image *img, const char *library, const struct function *list, size_t count)
{
	size_t length;
	const uint8_t *file = macho_file_bytes(img, &length);		// __TEXT starts the file, and its code has no relocations
	unsigned copied = 0, refused = 0, x87 = 0, checks = 0, bytes = 0;
	for (size_t i = 0; i < count; i++) {
		const struct function *f = &list[i];
		struct x87sse_result r = { 0 };
		g32 fn = macho_local_sym(img, f->name);
		if (!fn) r.fail = "symbol not found";
		else if (!file || f->at + (size_t)f->size > length) r.fail = "cannot read the original";
		else if (translate(f, fn, file, &r) && x87sse_install(fn, r.entry)) {
			copied++, x87 += r.x87, checks += r.checks, bytes += r.bytes;
			continue;
		}
		fprintf(stderr, "[x87exact] %s left alone: %s at +%#x\n", f->name, r.fail ? r.fail : "not installed", r.fail_at ? r.fail_at - fn : 0);
		refused++;
	}
	fprintf(stderr, "[x87exact] %s: %u functions copied (%u x87 instructions, %u bytes, %u checks), %u refused\n", library, copied, x87, bytes, checks, refused);
	return copied != 0;
}

static int apply_engine(struct image *img) { return make_copies(img, "hw.dylib", engine, sizeof engine / sizeof *engine); }
static int apply_halflife(struct image *img) { return make_copies(img, "hw.dylib", halflife_engine, sizeof halflife_engine / sizeof *halflife_engine); }
static int apply_client(struct image *img) { return make_copies(img, "client.dylib", client, sizeof client / sizeof *client); }
static int apply_server(struct image *img) { return make_copies(img, "cs.dylib", server, sizeof server / sizeof *server); }

const struct guest_patch patch_goldsrc_x87_exact_engine = {
	.library = "hw.dylib",
	.sha256 = "df2a9e439cd6bbd0110741336e96b97824c777e092e6c4cb8e6fce75c41fbd6a",
	.game = "GoldSrc",
	.what = "exact SSE2 copies of x87 code for traces, prediction and the server",
	.apply = apply_engine,
};
const struct guest_patch patch_goldsrc_x87_exact_halflife = {
	.library = "hw.dylib",
	.sha256 = "df2a9e439cd6bbd0110741336e96b97824c777e092e6c4cb8e6fce75c41fbd6a", .tested_games = HALF_LIFE,
	.game = "Half-Life",
	.what = "exact SSE2 copy of x87 code for visibility",
	.apply = apply_halflife,
};
const struct guest_patch patch_goldsrc_x87_exact_client = {
	.library = "client.dylib",
	.sha256 = "f52ffe4e1058f08f3cc21e73a16ed3b9f3afb1fada4df05c260adb6e4242836b",
	.game = "Counter-Strike 1.6",
	.what = "exact SSE2 copies of x87 code for movement and weapons",
	.apply = apply_client,
};
const struct guest_patch patch_goldsrc_x87_exact_server = {
	.library = "cs.dylib",
	.sha256 = "f0003f7ff3964c3862f2a22c908f0f19163ec55693d24de3538f93a64c776c2d",
	.game = "Counter-Strike 1.6",
	.what = "exact SSE2 copies of x87 code for the server's movement",
	.apply = apply_server,
};
