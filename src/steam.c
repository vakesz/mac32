// Steam bridge: the game's own 32-bit libsteam_api talks to the real 64-bit
// Steam client. Steam keeps doing every check (login, ownership of the app).
//
// - dlopen("...steamclient.dylib") from the guest returns STEAM_HANDLE; its
//   symbols (CreateInterface, Steam_BGetCallback, ...) are host thunks into
//   the x86_64 steamclient.dylib inside the running Steam app.
// - Interface objects reach the guest as proxies: a guest block whose vptr is a
//   guest vtable of host stubs, one per method, in the i386 vtable order taken
//   from libsteam_api's flat wrappers (tools/gen_steam.py).
// - Callback payloads use #pragma pack(4) on macOS, the same layout in 32 and
//   64-bit, so they are copied as bytes; only CallbackMsg_t itself is converted.
#include "steam.h"
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <string.h>
#include <pthread.h>
#include <setjmp.h>
#include <sys/stat.h>
#include <time.h>

void call_sig(void *fn, const char *sig, const char *name, uint32_t *a, struct hres *r);
g32 hobj_wrap_block(void *h, uint32_t size, g32 first_word);
g32 hfn_stub(struct hfn *f);

static void *steamclient;
static pthread_mutex_t lk = PTHREAD_RECURSIVE_MUTEX_INITIALIZER;

static void *find_in_client(const char *name)
{
	if (!steamclient) {
		char p[1024];
		snprintf(p, sizeof p, "%s/Library/Application Support/Steam/Steam.AppBundle/Steam/Contents/MacOS/steamclient.dylib",
			 getenv("HOME"));
		steamclient = dlopen(p, RTLD_NOW | RTLD_LOCAL);
		if (!steamclient) die("cannot load the Steam client library: %s", dlerror());
		LOG("steam: loaded host %s\n", p);
	}
	void *f = dlsym(steamclient, name);
	if (!f) die("steamclient.dylib has no %s", name);
	return f;
}
// The library stays loaded, so each caller looks a function up once
#define sc_sym(name) ({ static void *found; found ? found : (found = find_in_client(name)); })

// ---- interface proxies -------------------------------------------------------
// ---- older interface versions ------------------------------------------------
// Layouts from older Steamworks SDKs, in vtable order, for interfaces whose
// order changed later (ISteamGameServer 014 moved its deprecated calls and
// dropped the heartbeat ones). Signatures come from the newest table by name.
struct legacy { const char *version, *from; const char *names[64]; };
static const struct legacy legacy_ifaces[] = {
	// Steamworks 1.42-1.47 (the last SDKs with the SteamGameServer() accessor)
	{ "SteamGameServer012", "SteamGameServer014", {
		"InitGameServer", "SetProduct", "SetGameDescription", "SetModDir", "SetDedicatedServer", "LogOn",
		"LogOnAnonymous", "LogOff", "BLoggedOn", "BSecure", "GetSteamID", "WasRestartRequested",
		"SetMaxPlayerCount", "SetBotPlayerCount", "SetServerName", "SetMapName", "SetPasswordProtected",
		"SetSpectatorPort", "SetSpectatorServerName", "ClearAllKeyValues", "SetKeyValue", "SetGameTags",
		"SetGameData", "SetRegion", "SendUserConnectAndAuthenticate", "CreateUnauthenticatedUserConnection",
		"SendUserDisconnect", "BUpdateUserData", "GetAuthSessionTicket", "BeginAuthSession", "EndAuthSession",
		"CancelAuthTicket", "UserHasLicenseForApp", "RequestUserGroupStatus", "GetGameplayStats",
		"GetServerReputation", "GetPublicIP", "HandleIncomingPacket", "GetNextOutgoingPacket",
		"EnableHeartbeats", "SetHeartbeatInterval", "ForceHeartbeat", "AssociateWithClan",
		"ComputeNewPlayerCompatibility", NULL } },
	// Steamworks 1.60 (Half-Life 2: Lost Coast)
	{ "STEAMTIMELINE_INTERFACE_V001", "STEAMTIMELINE_INTERFACE_V004", {
		"SetTimelineStateDescription", "ClearTimelineStateDescription", "AddTimelineEvent",
		"SetTimelineGameMode", NULL } },
	// Steamworks 1.39-1.41 (Counter-Strike: Source's client.dylib)
	{ "SteamClient017", "SteamClient020", {
		"CreateSteamPipe", "BReleaseSteamPipe", "ConnectToGlobalUser", "CreateLocalUser", "ReleaseUser",
		"GetISteamUser", "GetISteamGameServer", "SetLocalIPBinding", "GetISteamFriends", "GetISteamUtils",
		"GetISteamMatchmaking", "GetISteamMatchmakingServers", "GetISteamGenericInterface",
		"GetISteamUserStats", "GetISteamGameServerStats", "GetISteamApps", "GetISteamNetworking",
		"GetISteamRemoteStorage", "GetISteamScreenshots", "RunFrame", "GetIPCCallCount",
		"SetWarningMessageHook", "BShutdownIfAllPipesClosed", "GetISteamHTTP",
		"DEPRECATED_GetISteamUnifiedMessages", "GetISteamController", "GetISteamUGC", "GetISteamAppList",
		"GetISteamMusic", "GetISteamMusicRemote", "GetISteamHTMLSurface",
		"DEPRECATED_Set_SteamAPI_CPostAPIResultInProcess", "DEPRECATED_Remove_SteamAPI_CPostAPIResultInProcess",
		"Set_SteamAPI_CCheckCallbackRegisteredInProcess", "GetISteamInventory", "GetISteamVideo",
		"GetISteamParentalSettings", NULL } },
	{ 0 }
};
// methods only old versions have, or that had another signature
static const struct smethod legacy_extra[] = {
	{ "EnableHeartbeats", NULL, "v:oB", 0, -1 }, { "SetHeartbeatInterval", NULL, "v:oi", 0, -1 },
	{ "ForceHeartbeat", NULL, "v:o", 0, -1 }, { "RunFrame", NULL, "v:o", 0, -1 },
	{ "GetIPCCallCount", NULL, "u:o", 0, -1 }, { "GetPublicIP", NULL, "u:o", 0, -1 },
	{ "DEPRECATED_GetISteamUnifiedMessages", NULL, "o:oiip", 3, -1 },
	{ "SetTimelineStateDescription", "SteamAPI_ISteamTimeline_SetTimelineStateDescription", "v:opf", 0, -1 },
	{ "ClearTimelineStateDescription", "SteamAPI_ISteamTimeline_ClearTimelineStateDescription", "v:of", 0, -1 },
	{ "AddTimelineEvent", "SteamAPI_ISteamTimeline_AddTimelineEvent", "v:opppuffi", 0, -1 },
	{ NULL, NULL, NULL, 0, 0 }
};

static const struct siface *exact_iface(const char *version)
{
	for (const struct siface *i = steam_ifaces; i->cls; i++)
		if (!strcmp(i->version, version)) return i;
	return NULL;
}

static const struct siface *legacy_iface(const char *version)
{
	static struct siface *made[16];
	for (int L = 0; legacy_ifaces[L].version; L++) {
		const struct legacy *lg = &legacy_ifaces[L];
		if (strcmp(lg->version, version)) continue;
		if (made[L]) return made[L];
		const struct siface *from = exact_iface(lg->from);
		if (!from) return NULL;
		int n = 0;
		while (lg->names[n]) n++;
		struct smethod *m = calloc((size_t)n, sizeof *m);
		for (int k = 0; k < n; k++) {
			const char *want = lg->names[k];
			const struct smethod *src = NULL;
			for (int j = 0; legacy_extra[j].name && !src; j++) if (!strcmp(legacy_extra[j].name, want)) src = &legacy_extra[j];
			for (int j = 0; j < from->n && !src; j++) {
				const char *have = from->m[j].name;
				size_t wl = strlen(want);
				if (!strcmp(have, want) || (!strncmp(have, want, wl) && !strcmp(have + wl, "_DEPRECATED"))) src = &from->m[j];
			}
			m[k] = src ? *src : (struct smethod){ .name = want, .sig = "X:o", .slot = -1 };
			m[k].name = want;
			m[k].flat = NULL;
			m[k].slot = k;		// fixed: the SDK order above
		}
		struct siface *in = calloc(1, sizeof *in);
		*in = (struct siface){ .cls = from->cls, .version = lg->version, .n = n, .m = m };
		LOG("steam: %s laid out from the older SDK order (%d methods)\n", version, n);
		return made[L] = in;
	}
	return NULL;
}

// Was the game's own libsteam_api built with this interface version?
static int game_api_has(const char *version)
{
	static uint8_t *api;
	static size_t size;
	for (uint32_t i = 0; !api && i < macho_image_count(); i++) {
		const char *path = macho_image_name(i), *base = path ? strrchr(path, '/') : NULL;
		if (!path || strcmp(base ? base + 1 : path, "libsteam_api.dylib")) continue;
		FILE *f = fopen(path, "rb");
		if (!f) break;
		struct stat info;
		const size_t length = fstat(fileno(f), &info) || info.st_size < 0 ? 0 : (size_t)info.st_size;
		if (length && (api = malloc(length))) size = fread(api, 1, length, f);
		fclose(f);
		break;
	}
	return api && memmem(api, size, version, strlen(version) + 1) != NULL;
}

static const struct siface *find_iface(const char *version)
{
	const struct siface *exact = exact_iface(version);
	if (exact) return exact;
	const struct siface *old = legacy_iface(version);
	if (old) return old;
	// A newer version than our tables know (SteamClient021): borrow the names
	// and signatures of the newest known one. Slots still come from probing
	// the game's own wrappers, which match the version it asked for; methods
	// only the newer version has stop the game with a clear message.
	size_t pl = strlen(version);
	while (pl && version[pl - 1] >= '0' && version[pl - 1] <= '9') pl--;
	const struct siface *best = NULL;
	int want = atoi(version + pl);
	for (const struct siface *i = steam_ifaces; i->cls; i++)
		if (!strncmp(i->version, version, pl) && strlen(i->version) > pl &&
		    i->version[pl] >= '0' && i->version[pl] <= '9' && atoi(i->version + pl) < want &&
		    (!best || atoi(i->version + pl) > atoi(best->version + pl)))
			best = i;	// older interfaces had other layouts: those stay unbridged
	if (best) {
		fprintf(stderr, "[mac32] steam: %s is newer than our tables; using %s's methods\n", version, best->version);
		return best;
	}
	// Older than our tables: take the names and signatures of the nearest
	// newer version. If the game's libsteam_api was built with this very
	// version, its wrappers give the slots. Otherwise assume the older layout
	// is the start of the newer one, as most interfaces only gained methods.
	const struct siface *next = NULL;
	for (const struct siface *i = steam_ifaces; i->cls; i++)
		if (!strncmp(i->version, version, pl) && strlen(i->version) > pl &&
		    i->version[pl] >= '0' && i->version[pl] <= '9' && atoi(i->version + pl) > want &&
		    (!next || atoi(i->version + pl) < atoi(next->version + pl)))
			next = i;
	if (!next) return NULL;
	static struct siface older[32];
	static int nolder;
	for (int i = 0; i < nolder; i++) if (!strcmp(older[i].version, version)) return &older[i];
	if (nolder == 32) return NULL;
	int own = game_api_has(version);
	struct smethod *m = calloc((size_t)next->n, sizeof *m);
	for (int k = 0; k < next->n; k++) { m[k] = next->m[k]; if (!own) { m[k].flat = NULL; m[k].slot = k; } }
	older[nolder] = (struct siface){ next->cls, strdup(version), next->n, m, own };
	if (!own) fprintf(stderr, "[mac32] steam: %s is older than our tables; using the start of %s's methods\n", version, next->version);
	return &older[nolder++];
}

// ---- vtable layout, measured from the game's own libsteam_api ---------------
// Each SteamAPI_<Interface>_<Method> flat wrapper does `this->vtbl[k](...)`.
// Calling it once with a probe object whose vtable slots record their index
// tells us k for the SDK version this game was built with.
#define PROBE_SLOTS 256
static void steam_method(struct hfn *h, uint32_t *args, struct hres *r);
static g32 probe_obj, probe_vt, probe_args;
static __thread int probe_hit;
static __thread jmp_buf *probe_jb;
uint64_t cpu_tsd_get(void);
void cpu_tsd_set(uint64_t v);
// Record the slot and leave the wrapper at once: running the rest of it could
// go wrong (a struct-returning slot is expected to pop its hidden pointer).
static void probe_slot(struct hfn *h, uint32_t *args, struct hres *r)
{
	(void)args;
	probe_hit = (int)h->size;
	r->rax = 0;
	if (probe_jb) _longjmp(*probe_jb, 1);
}
static int probe(g32 wrapper)
{
	if (!probe_obj) {
		g32 vt = gcalloc(PROBE_SLOTS, 4);
		for (int k = 0; k < PROBE_SLOTS; k++) {
			struct hfn *f = calloc(1, sizeof *f);
			f->name = "steam:probe";
			f->kind = 'C';
			f->fn = (void *)probe_slot;
			f->size = (uint32_t)k;
			((g32 *)G2H(vt))[k] = hfn_stub(f);
		}
		probe_obj = gcalloc(1, 64);
		probe_vt = vt;
		// args: this (or a struct-return pointer) then scratch pointers
		g32 scratch = gcalloc(1, 1024);
		probe_args = gcalloc(18, 4);
		uint32_t *a = G2H(probe_args);
		a[0] = a[1] = probe_obj;
		for (int i = 2; i < 18; i++) a[i] = scratch;
	}
	memset(G2H(probe_obj), 0, 64);
	*(g32 *)G2H(probe_obj) = probe_vt;	// a struct-returning wrapper may have written over it
	probe_hit = -1;
	jmp_buf jb;
	uint64_t saved = cpu_tsd_get();
	if (!_setjmp(jb)) {
		probe_jb = &jb;
		gcallv(wrapper, 18, G2H(probe_args), NULL);
	}
	probe_jb = NULL;
	cpu_tsd_set(saved);
	return probe_hit;
}

// Slot of wrapper SteamAPI_<class>_<method><suffix> in the game's library, or -1
static int probe_named(const char *cls, const char *method, const char *suffix)
{
	char name[256];
	size_t n = strlen(method);
	static const char old[] = "_DEPRECATED";
	if (n > sizeof old - 1 && !strcmp(method + n - (sizeof old - 1), old)) n -= sizeof old - 1;
	snprintf(name, sizeof name, "_SteamAPI_%s_%.*s%s", cls, (int)n, method, suffix);
	g32 w = macho_find_any(name);
	return w && host_lookup(name) != w ? probe(w) : -1;
}
// Libraries from before the wrappers were renamed: no _DEPRECATED, and two
// overloads (int first, then float) are called GetStat and GetStat0. Which is
// which varies, but the overloads' slots are in order.
static int probe_old_name(const struct siface *in, int k)
{
	const char *name = in->m[k].name;
	int second = k > 0 && !strcmp(in->m[k - 1].name, name);
	int pair = second || (k + 1 < in->n && !strcmp(in->m[k + 1].name, name));
	int a = probe_named(in->cls, name, "");
	if (!pair) return a;
	int b = probe_named(in->cls, name, "0");
	if (b < 0) return second ? -1 : a;
	return second == (a < b) ? b : a;
}

struct layout { const struct siface *in; int n; const struct smethod **slot; g32 vtable; };
static struct layout layouts[256];
static int nlayouts;

static struct layout *layout_for(const struct siface *in)
{
	for (int i = 0; i < nlayouts; i++) if (layouts[i].in == in) return &layouts[i];
	if (nlayouts == 256) die("too many Steam interfaces");
	struct layout *L = &layouts[nlayouts++];
	L->in = in;
	const struct smethod **slot = calloc(PROBE_SLOTS, sizeof *slot);
	int n = 0, probed = 0, flat = 0;
	// the game's wrappers describe the version its libsteam_api was built for;
	// if that library has the accessor of some other version only (Timeline
	// v001 vs the engine's V004), its layout says nothing about this one
	int may_probe = 1;
	{
		const char *v = in->version + strlen(in->version);
		while (v > in->version && v[-1] >= '0' && v[-1] <= '9') v--;
		int want = atoi(v), other = 0, same = 0;
		char acc[128];
		for (int k = 1; k < 40 && *v; k++) {
			snprintf(acc, sizeof acc, "_SteamAPI_%s_v%03d", in->cls + 1, k);
			if (macho_find_any(acc)) { if (k == want) same = 1; else other = 1; }
		}
		if (other && !same) {
			may_probe = 0;
			LOG("steam: %s: the game's libsteam_api has another version; SDK order\n", in->version);
		}
	}
	for (int k = 0; k < in->n; k++) {
		const struct smethod *m = &in->m[k];
		int idx = m->slot;
		if (idx < 0 && m->flat && may_probe) {
			flat++;
			char name[256];
			snprintf(name, sizeof name, "_%s", m->flat);
			g32 w = macho_find_any(name);
			if (w && host_lookup(name) != w) {		// a guest wrapper, not one of our stubs
				idx = probe(w);
				if (idx >= 0) probed++;
			}
		}
		if (idx < 0 && in->measured && (idx = probe_old_name(in, k)) >= 0) probed++;
		if (idx < 0 && probed == 0 && m->slot < 0) idx = k;	// no wrappers in this game: JSON order
		if (idx < 0 || idx >= PROBE_SLOTS) continue;
		if (!slot[idx]) slot[idx] = m;
		if (idx + 1 > n) n = idx + 1;
	}
	// methods the game's library has no wrapper for (SetTimelineGameMode...):
	// JSON order is vtable order, so put one at its JSON position when that
	// slot is free and a neighbour sits at its own JSON position too. Not for
	// an older version, which lacks some of the methods listed.
	for (int k = 0; probed && !in->measured && k < in->n && k < PROBE_SLOTS; k++) {
		const struct smethod *m = &in->m[k];
		int placed = 0;
		for (int j = 0; j < n && !placed; j++) placed = slot[j] == m;
		if (placed || slot[k] || m->slot >= 0) continue;
		if ((k > 0 && slot[k - 1] == &in->m[k - 1]) || (k + 1 < in->n && slot[k + 1] == &in->m[k + 1])) {
			slot[k] = m;
			if (k + 1 > n) n = k + 1;
		}
	}
	if (flat && !probed)
		fprintf(stderr, "[mac32] steam: %s: this libsteam_api has no flat wrappers; layout taken from "
			"the SDK description and not verified\n", in->version);
	LOG("steam: %s: %d slots, %d placed by probing\n", in->version, n, probed);
	L->n = n;
	L->slot = slot;
	return L;
}

static g32 guest_vtable(const struct siface *in)
{
	struct layout *L = layout_for(in);
	if (L->vtable) return L->vtable;
	g32 vt = gcalloc((uint32_t)(L->n ? L->n : 1), 4);
	static const struct smethod unbridged = { "private", NULL, "X:o", 0, -1 };
	for (int k = 0; k < L->n; k++) {
		const struct smethod *m = L->slot[k] ? L->slot[k] : &unbridged;
		struct hfn *f = calloc(1, sizeof *f);
		char *nm = malloc(strlen(in->version) + strlen(m->name) + 24);
		sprintf(nm, "steam:%s::%s#%d", in->version, m->name, k);
		f->name = nm;
		f->kind = 'C';
		f->fn = (void *)steam_method;
		f->sig = m->sig;
		f->size = (uint32_t)k;
		f->ctx = m;
		((g32 *)G2H(vt))[k] = hfn_stub(f);
	}
	L->vtable = vt;
	return vt;
}

static g32 wrap_iface(void *host, const char *version)
{
	if (!host) return 0;
	const struct siface *in = find_iface(version);
	if (!in) {
		fprintf(stderr, "[mac32] steam: interface %s is not bridged; calls into it will stop the game\n", version);
		struct smethod *unknown = calloc(64, sizeof *unknown);
		struct siface *u = calloc(1, sizeof *u);
		for (int k = 0; k < 64; k++) {
			char *n = malloc(32);
			snprintf(n, 32, "method_%d", k);
			unknown[k] = (struct smethod){ .name = n, .sig = "X:o", .slot = k };
		}
		*u = (struct siface){ .cls = "unknown", .version = strdup(version), .n = 64, .m = unknown };
		in = u;
	}
	pthread_mutex_lock(&lk);
	g32 g = hobj_wrap_block(host, 16, guest_vtable(in));
	pthread_mutex_unlock(&lk);
	LOG("steam: %s -> proxy %#x\n", version, g);
	return g;
}

// guest stack slot of 1-based parameter n (after this), given the signature
static uint32_t slot_of(const char *sig, int n)
{
	uint32_t s = 1;			// slot 0 is this
	const char *a = strchr(sig, ':') + 2;
	for (int i = 1; i < n; i++, a++) s += (*a == 'l' || *a == 'd') ? 2 : 1;
	return s;
}

// ---- server browser (ISteamMatchmakingServers) ---------------------------------
// The game passes its own response objects (C++ objects with i386 vtables)
// that Steam calls back as servers answer. Steam gets a host stand-in per
// object whose methods call the game's vtable slots.
enum { LIST_RESP, PING_RESP, PLAYERS_RESP, RULES_RESP };
struct rproxy { void **vtbl; g32 guest; };
#define GSLOT(p, k) (*(g32 *)G2H(*(g32 *)G2H((p)->guest) + 4 * (k)))

// gameserveritem_t: the same on both sides up to m_szGameTags; m_steamID
// (uint64) is 4-aligned on i386 (offset 364) and 8-aligned here (368)
enum { GSI_HEAD = 364, GSI_SIZE32 = 372 };
static g32 gsi_to_guest(const void *host)
{
	static g32 ring[64];
	static unsigned next;
	if (!host) return 0;
	g32 *slot = &ring[next++ % 64];
	if (!*slot) *slot = gcalloc(1, GSI_SIZE32);
	memcpy(G2H(*slot), host, GSI_HEAD);
	memcpy(G2H(*slot + GSI_HEAD), (const char *)host + 368, 8);
	return *slot;
}
static g32 gstr_tmp(const char *s)
{
	static __thread g32 buf[2];
	static __thread uint32_t cap[2];
	static __thread int which;
	int w = which++ & 1;
	uint32_t n = (uint32_t)strlen(s ? s : "") + 1;
	if (n > cap[w]) { gfree(buf[w]); cap[w] = n + 64; buf[w] = gmalloc(cap[w]); }
	memcpy(G2H(buf[w]), s ? s : "", n);
	return buf[w];
}
static void lr_responded(struct rproxy *p, void *req, int i) { gcall(GSLOT(p, 0), 3, p->guest, hobj_wrap(req), (uint32_t)i); }
static void lr_failed(struct rproxy *p, void *req, int i) { gcall(GSLOT(p, 1), 3, p->guest, hobj_wrap(req), (uint32_t)i); }
static void lr_complete(struct rproxy *p, void *req, int resp) { gcall(GSLOT(p, 2), 3, p->guest, hobj_wrap(req), (uint32_t)resp); }
static void pr_responded(struct rproxy *p, const void *item) { gcall(GSLOT(p, 0), 2, p->guest, gsi_to_guest(item)); }
static void pr_failed(struct rproxy *p) { gcall(GSLOT(p, 1), 1, p->guest); }
static void pl_add(struct rproxy *p, const char *name, int score, float played)
{
	uint32_t f;
	memcpy(&f, &played, 4);
	gcall(GSLOT(p, 0), 4, p->guest, gstr_tmp(name), (uint32_t)score, f);
}
static void pl_failed(struct rproxy *p) { gcall(GSLOT(p, 1), 1, p->guest); }
static void pl_complete(struct rproxy *p) { gcall(GSLOT(p, 2), 1, p->guest); }
static void ru_responded(struct rproxy *p, const char *k, const char *v)
{
	g32 gk = gstr_tmp(k), gv = gstr_tmp(v);
	gcall(GSLOT(p, 0), 3, p->guest, gk, gv);
}
static void ru_failed(struct rproxy *p) { gcall(GSLOT(p, 1), 1, p->guest); }
static void ru_complete(struct rproxy *p) { gcall(GSLOT(p, 2), 1, p->guest); }
static void *resp_vtables[4][3] = {
	{ (void *)lr_responded, (void *)lr_failed, (void *)lr_complete },
	{ (void *)pr_responded, (void *)pr_failed, NULL },
	{ (void *)pl_add, (void *)pl_failed, (void *)pl_complete },
	{ (void *)ru_responded, (void *)ru_failed, (void *)ru_complete },
};
static void *resp_proxy(g32 guest, int kind)
{
	if (!guest) return NULL;
	static struct { g32 guest; int kind; struct rproxy *p; } made[256];
	static int n;
	pthread_mutex_lock(&lk);
	for (int i = 0; i < n; i++)
		if (made[i].guest == guest && made[i].kind == kind) { pthread_mutex_unlock(&lk); return made[i].p; }
	struct rproxy *p = calloc(1, sizeof *p);
	p->vtbl = resp_vtables[kind];
	p->guest = guest;
	if (n < 256) made[n++] = (typeof(made[0])){ guest, kind, p };
	pthread_mutex_unlock(&lk);
	return p;
}

// returns 1 when it handled the call
static int server_browser(const struct smethod *m, void *fn, void *self, uint32_t *args, struct hres *r)
{
	const char *n = m->name;
	if (!strncmp(n, "Request", 7) && strstr(n, "ServerList")) {
		void *req;
		if (!strcmp(n, "RequestLANServerList")) {
			req = ((void *(*)(void *, uint32_t, void *))fn)(self, args[1], resp_proxy(args[2], LIST_RESP));
		} else {
			// (app, MatchMakingKeyValuePair_t **filters, count, response): the
			// pairs (two char[256]) are the same on both sides, the array is not
			uint32_t cnt = args[3];
			void **filters = cnt ? calloc(cnt, sizeof *filters) : NULL;
			for (uint32_t i = 0; i < cnt; i++) filters[i] = G2H(((g32 *)G2H(args[2]))[i]);
			req = ((void *(*)(void *, uint32_t, void **, uint32_t, void *))fn)(self, args[1], filters, cnt,
										 resp_proxy(args[4], LIST_RESP));
			free(filters);
		}
		r->rax = req ? hobj_wrap(req) : 0;
		return 1;
	}
	if (!strcmp(n, "GetServerDetails")) {
		void *item = ((void *(*)(void *, void *, int))fn)(self, hobj_unwrap(args[1]), (int)args[2]);
		r->rax = gsi_to_guest(item);
		return 1;
	}
	int kind = !strcmp(n, "PingServer") ? PING_RESP : !strcmp(n, "PlayerDetails") ? PLAYERS_RESP :
		   !strcmp(n, "ServerRules") ? RULES_RESP : -1;
	if (kind >= 0) {	// (ip, port, response) -> HServerQuery
		r->rax = (uint32_t)((int (*)(void *, uint32_t, uint16_t, void *))fn)(self, args[1], (uint16_t)args[2],
										      resp_proxy(args[3], kind));
		return 1;
	}
	return 0;
}

// Counter-Strike's scoreboard asks for the relationship, avatar and avatar size of
// every player several times a second, shown or not. Each question goes to the Steam
// process and takes 100 us to 1 ms, so opening the scoreboard was a slow frame. Answers
// are kept, and a thread of its own asks again when Steam reports a change to that
// player, or after a while; until it is back the last answer stands. When the caller
// can wait (steam_later), the thread asks the first time too: an avatar is then "still
// being loaded", which Steam itself says of pictures it does not have yet.
// The table belongs to the main thread; questions and results pass through `mail`.
// steam_later is 1 while a patch makes a call whose answer may come later, and
// steam_later_return is the return address of the one call in the game that may wait.
// steam_answers_came is called when the thread is done and an answer is not what was said before.
enum question { RELATIONSHIP, AVATAR, SIZE, USER_INFORMATION };
struct answer {
	void *self; uint64_t about; enum question q;
	int have, asked;		// an answer is here; the thread was asked for a newer one
	int changed;			// Steam reported a change since it was asked
	int32_t value; uint32_t width, height;
	uint8_t *pixels;		// SIZE: the picture, if the thread asked for it
	double until;
};
struct pictures { void *utils, *size, *pixels; };	// ISteamUtils and two of its methods
struct letter { void *self, *fn; uint64_t about; enum question q; int32_t known; struct pictures pictures; struct answer result; };
static struct answer answers[1024];
static struct {
	pthread_mutex_t lock, asking;	// `asking` is held during a question
	pthread_cond_t any;
	struct letter out[256], back[600];	// at most two results for each question and the one being asked
	unsigned out_first, out_n, back_n, open;	// `open`: questions whose answers are not in `back` yet
	int started;
} mail = { .lock = PTHREAD_MUTEX_INITIALIZER, .asking = PTHREAD_MUTEX_INITIALIZER, .any = PTHREAD_COND_INITIALIZER };
static struct pictures pictures;
int steam_later;
g32 steam_later_return;
void (*steam_answers_came)(void);
static int news;

static double seconds(void) { return (double)clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1e9; }

static void ask_picture(const struct pictures *p, int32_t handle, struct answer *a)
{
	a->value = ((int (*)(void *, int, uint32_t *, uint32_t *))p->size)(p->utils, handle, &a->width, &a->height) & 0xff;
	if (!a->value || !a->width || !a->height || a->width > 64 || a->height > 64 || !p->pixels) return;
	int bytes = (int)(a->width * a->height * 4);
	a->pixels = malloc((size_t)bytes);
	if (!(((int (*)(void *, int, uint8_t *, int))p->pixels)(p->utils, handle, a->pixels, bytes) & 0xff)) {
		free(a->pixels);
		a->pixels = NULL;
	}
}

static void post_back(const struct letter *l)
{
	pthread_mutex_lock(&mail.lock);
	if (mail.back_n == 600) die("steam: too many answers");
	mail.back[mail.back_n] = *l;
	__atomic_store_n(&mail.back_n, mail.back_n + 1, __ATOMIC_RELEASE);
	pthread_mutex_unlock(&mail.lock);
}

static void *ask_steam(void *arg)
{
	pthread_setname_np("mac32.steam");
	for (;;) {
		pthread_mutex_lock(&mail.lock);
		while (!mail.out_n) pthread_cond_wait(&mail.any, &mail.lock);
		pthread_mutex_unlock(&mail.lock);
		pthread_mutex_lock(&mail.asking);
		pthread_mutex_lock(&mail.lock);
		int n = mail.out_n != 0;			// 0: taken back meanwhile
		struct letter l = mail.out[mail.out_first];
		if (n) mail.out_first = (mail.out_first + 1) % 256, mail.out_n--;
		pthread_mutex_unlock(&mail.lock);
		if (n) {
			struct answer *a = &l.result;
			*a = (struct answer){ .self = l.self, .about = l.about, .q = l.q, .have = 1 };
			if (l.q == SIZE) ask_picture(&l.pictures, (int32_t)l.about, a);
			else if (l.q == USER_INFORMATION) ((int (*)(void *, uint64_t, int))l.fn)(l.self, l.about, 0);
			else a->value = ((int32_t (*)(void *, uint64_t))l.fn)(l.self, l.about);
			if (l.q == AVATAR && a->value > 0 && a->value != l.known && l.pictures.utils) {	// the game will want its picture next
				struct letter p = { .result = { .self = l.pictures.utils, .about = (uint32_t)a->value, .q = SIZE, .have = 1 } };
				ask_picture(&l.pictures, a->value, &p.result);
				post_back(&p);
			}
			if (l.q != USER_INFORMATION) post_back(&l);
			pthread_mutex_lock(&mail.lock);
			mail.open--;
			pthread_mutex_unlock(&mail.lock);
		}
		pthread_mutex_unlock(&mail.asking);
	}
	return arg;
}

static int ask_thread(void *self, void *fn, uint64_t about, enum question q, int32_t known)
{
	pthread_mutex_lock(&mail.lock);
	if (!mail.started) {
		pthread_t t;
		pthread_attr_t at;
		pthread_attr_init(&at);
		pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
		pthread_attr_set_qos_class_np(&at, QOS_CLASS_UTILITY, 0);
		mail.started = !pthread_create(&t, &at, ask_steam, NULL);
		pthread_attr_destroy(&at);
	}
	int ok = mail.started && mail.out_n < 256;
	if (ok) {
		mail.out[(mail.out_first + mail.out_n++) % 256] = (struct letter){
			.self = self, .fn = fn, .about = about, .q = q, .known = known, .pictures = pictures };
		mail.open++;
		pthread_cond_signal(&mail.any);
	}
	pthread_mutex_unlock(&mail.lock);
	return ok;
}

static struct answer *answer_for(void *self, uint64_t about, enum question q)
{
	struct answer *a = NULL;
	unsigned at = (unsigned)((about ^ about >> 32 ^ (uint64_t)q << 20) * 0x9e3779b1u) >> 22;
	for (unsigned i = 0; i < 8 && !a; i++) {
		struct answer *b = &answers[(at + i) % 1024];
		if (!b->self || (b->q == q && b->self == self && b->about == about)) a = b;
	}
	if (!a) a = &answers[at];			// full around here: replace one
	if (a->self != self || a->about != about || a->q != q) {
		free(a->pixels);
		*a = (struct answer){ .self = self, .about = about, .q = q };
	}
	return a;
}

static void keep(struct answer *a, const struct answer *from, double now)
{
	free(a->pixels);
	*a = *from;
	// no avatar or picture, or not yet: ask again soon. A picture never changes; a new one gets a new handle.
	a->until = a->q == SIZE && a->value ? 1e300 : now + ((a->q == AVATAR && a->value <= 0) || a->q == SIZE ? 1 : 10);
}

// What the game shows for an answer: an avatar of 0 and of -1 are both none
static int32_t shown(const struct answer *a) { return a->have && a->value > 0 ? a->value : 0; }

static void read_mail(double now)
{
	if (!__atomic_load_n(&mail.back_n, __ATOMIC_ACQUIRE) && !news) return;
	pthread_mutex_lock(&mail.lock);
	for (unsigned i = 0; i < mail.back_n; i++) {
		struct answer *from = &mail.back[i].result, *a = answer_for(from->self, from->about, from->q);
		int again = a->changed;
		if (a->asked && shown(a) != shown(from)) news = 1;
		keep(a, from, now);
		if (again) a->until = 0;
	}
	mail.back_n = 0;
	int done = !mail.open;
	pthread_mutex_unlock(&mail.lock);
	if (!done || !news) return;
	news = 0;
	if (steam_answers_came) steam_answers_came();
}

static int question_of(const struct smethod *m)
{
	if (m->name[0] == 'G') {
		if (!strcmp(m->name, "GetFriendRelationship")) return RELATIONSHIP;
		if (!strcmp(m->name, "GetSmallFriendAvatar")) return AVATAR;
		if (!strcmp(m->name, "GetImageSize")) return SIZE;
	} else if (steam_later && !strcmp(m->name, "RequestUserInformation")) return USER_INFORMATION;
	return -1;
}

// Another method of the interface that "steam:VERSION::Method#slot" belongs to
static void *method_named(void *self, const char *stub, const char *method)
{
	char version[64];
	if (sscanf(stub, "steam:%63[^:]", version) != 1) return NULL;
	const struct siface *in = find_iface(version);
	struct layout *l = in ? layout_for(in) : NULL;
	for (int k = 0; l && k < l->n; k++) if (l->slot[k] && !strcmp(l->slot[k]->name, method)) return (*(void ***)self)[k];
	return NULL;
}

static void ask_or_remember(enum question q, void *fn, const struct smethod *m, void *self, const char *name, uint32_t *args, struct hres *r)
{
	uint64_t about = q == SIZE ? args[1] : args[1] | (uint64_t)args[2] << 32;
	int later = steam_later || (q == RELATIONSHIP && steam_later_return && args[-1] == steam_later_return);
	double now = seconds();
	if (q == USER_INFORMATION) {			// the news comes as a callback
		if (ask_thread(self, fn, about, q, 0)) r->rax = 1;
		else call_sig(fn, m->sig, name, args, r);
		return;
	}
	if (q == SIZE && pictures.utils != self) pictures = (struct pictures){ self, fn, method_named(self, name, "GetImageRGBA") };
	if (q == SIZE && (int32_t)about <= 0) { r->rax = 0; return; }	// "no picture"
	read_mail(now);
	struct answer *a = answer_for(self, about, q);
	int stale = !a->have || now >= a->until;
	if (stale && !a->asked && (later || (a->have && a->until > 0))) {
		a->asked = ask_thread(self, fn, about, q, a->have ? a->value : 0);
		a->changed = 0;
	}
	// a caller that cannot wait gets an answer of now when there is none, or when Steam said it changed
	if (later ? !a->have && !a->asked : !a->have || a->until == 0) {
		call_sig(fn, m->sig, name, args, r);
		struct answer got = { .self = self, .about = about, .q = q, .have = 1, .value = (int32_t)r->rax, .asked = a->asked, .pixels = a->pixels };
		if (q == SIZE) {
			got.value &= 0xff;
			if (got.value) got.width = *(uint32_t *)G2H(args[2]), got.height = *(uint32_t *)G2H(args[3]);
		}
		a->pixels = NULL;
		keep(a, &got, now);
		return;
	}
	if (!a->have) {					// the thread is asking for the first time
		r->rax = q == AVATAR ? (uint32_t)-1 : 0;
		return;
	}
	if (q == SIZE && a->value) *(uint32_t *)G2H(args[2]) = a->width, *(uint32_t *)G2H(args[3]) = a->height;
	r->rax = (uint32_t)a->value;
}

// GetImageRGBA(handle, buffer, bytes): the thread fetched small pictures with their size
static int picture_here(void *self, uint32_t *args, struct hres *r)
{
	struct answer *a = answer_for(self, args[1], SIZE);
	if (!a->have || !a->pixels || a->width * a->height * 4 != args[3]) return 0;
	memcpy(G2H(args[2]), a->pixels, args[3]);
	r->rax = 1;
	return 1;
}

static void something_changed(uint64_t player)
{
	if (on_main_thread())
		for (int i = 0; i < 1024; i++) if (answers[i].about == player) answers[i].until = 0, answers[i].changed = answers[i].asked;
}

// A user and connection have one object of each interface. Each library asks for it when
// it first needs it, which can be in a fight, and Steam takes up to 5 ms to answer.
static struct { void *self; uint32_t user, pipe; char version[48]; g32 object; } interfaces[64];
static unsigned interface_n;
static int known_interface(void *self, uint32_t user, uint32_t pipe, const char *version, struct hres *r)
{
	int found = 0;
	pthread_mutex_lock(&lk);
	for (unsigned i = 0; i < interface_n && !found; i++)
		if (interfaces[i].self == self && interfaces[i].user == user && interfaces[i].pipe == pipe && !strcmp(interfaces[i].version, version))
			r->rax = interfaces[i].object, found = 1;
	pthread_mutex_unlock(&lk);
	return found;
}
static void keep_interface(void *self, uint32_t user, uint32_t pipe, const char *version, g32 object)
{
	pthread_mutex_lock(&lk);
	if (object && interface_n < 64 && strlen(version) < sizeof interfaces[0].version) {
		interfaces[interface_n].self = self, interfaces[interface_n].user = user, interfaces[interface_n].pipe = pipe;
		strcpy(interfaces[interface_n].version, version);
		interfaces[interface_n++].object = object;
	}
	pthread_mutex_unlock(&lk);
}

// A game or its server leaves Steam: not while the thread is asking, and take back its questions
static void leave(void *fn, const struct smethod *m, const char *name, uint32_t *args, struct hres *r)
{
	pthread_mutex_lock(&mail.asking);
	pthread_mutex_lock(&mail.lock);
	mail.open -= mail.out_n, mail.out_n = 0;
	pthread_mutex_unlock(&mail.lock);
	call_sig(fn, m->sig, name, args, r);
	pthread_mutex_unlock(&mail.asking);
	pthread_mutex_lock(&lk);
	interface_n = 0;
	pthread_mutex_unlock(&lk);
	if (on_main_thread()) for (int i = 0; i < 1024; i++) answers[i].asked = 0;
}

// Every frame a game lets Steam work, collects its news and, when it is a server,
// sends what Steam has for other machines. Each of these can go to the Steam process
// and wait there, now and then for many milliseconds. Hardly ever is there anything,
// so for 4 ms after the last time there was nothing the answer stays "nothing".
enum { REST = 4000000 };
static uint64_t nanoseconds(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }

static int rests(const struct smethod *m, void *fn, void *self, const char *name, uint32_t *args, struct hres *r)
{
	static __thread struct { void *self; uint64_t at; } packets, work;
	if (m->name[0] == 'G' && !strcmp(m->name, "GetNextOutgoingPacket")) {
		if (packets.self == self && nanoseconds() - packets.at < REST) { r->rax = 0; return 1; }
		call_sig(fn, m->sig, name, args, r);
		packets.self = (uint32_t)r->rax ? NULL : self, packets.at = nanoseconds();
		return 1;
	}
	if (m->name[0] == 'R' && !strcmp(m->name, "RunFrame") && !strncmp(name, "steam:SteamUtils", 16)) {
		if (work.self == self && nanoseconds() - work.at < REST) return 1;
		call_sig(fn, m->sig, name, args, r);
		work.self = self, work.at = nanoseconds();
		return 1;
	}
	return 0;
}

// Team Fortress 2 has the names of all players filtered every frame. The answer for the
// same text is kept for ten seconds or so, not for a fixed time, so that a full server's
// names do not all become old in the same frame.
static int filtered(const struct smethod *m, void *fn, void *self, const char *name, uint32_t *args, struct hres *r)
{
	enum { LONGEST = 96 };
	static struct kept { void *self; uint32_t about[4], result; uint64_t until; char in[LONGEST], out[LONGEST]; } kept[256];
	if (strcmp(m->name, "FilterText") || strcmp(m->sig, "i:oilppu") || !args[4] || !args[5] || !args[6]) return 0;
	const char *in = G2H(args[4]);
	char *out = G2H(args[5]);
	size_t n = strnlen(in, LONGEST);
	if (n == LONGEST) return 0;
	uint32_t about[4] = { args[1], args[2], args[3], args[6] }, hash = 2166136261u;	// context, player, room for the answer
	for (size_t i = 0; i < n; i++) hash = (hash ^ (uint8_t)in[i]) * 16777619u;
	for (int i = 0; i < 4; i++) hash = (hash ^ about[i]) * 16777619u;
	hash ^= hash >> 15;
	uint64_t now = nanoseconds();
	struct kept *k = &kept[hash % 256];
	for (unsigned i = 0; i < 8; i++) {
		struct kept *other = &kept[(hash + i) % 256];
		if (other->until < k->until) k = other;			// the one to replace
		if (other->self != self || now >= other->until || memcmp(other->about, about, sizeof about) || strcmp(other->in, in)) continue;
		strcpy(out, other->out);
		r->rax = other->result;
		return 1;
	}
	struct kept made = { .self = self, .until = now + (8000 + hash / 256 % 4000) * 1000000ull };
	memcpy(made.about, about, sizeof about);
	memcpy(made.in, in, n + 1);			// before the call: `out` may be the same place
	call_sig(fn, m->sig, name, args, r);
	size_t got = strnlen(out, args[6]);
	if (got >= LONGEST || got == args[6]) return 1;
	memcpy(made.out, out, got + 1);
	made.result = (uint32_t)r->rax;
	*k = made;
	return 1;
}

// ISteamGameServer::GetPublicIP returns a SteamIPAddress_t (20 bytes, the same on both
// sides) through a hidden pointer, which comes before this and is popped by the method
struct ip_address { uint8_t bytes[20]; };
static void public_ip(struct hfn *h, uint32_t *args, struct hres *r)
{
	void *self = hobj_unwrap(args[1]);
	struct ip_address (*fn)(void *) = (*(void ***)self)[h->size];
	*(struct ip_address *)G2H(args[0]) = fn(self);
	r->rax = args[0];
	r->flags |= F_POP4;
}

// A game tells Steam when it begins and when it has finished writing files, so the cloud
// takes them together. Steam's answer takes a millisecond, at every checkpoint of
// Half-Life 2 in the middle of play, and says only that it was told. So a thread of its
// own tells it, in the same order, and any other call about files waits for that.
static dispatch_queue_t files_queue;
static int about_files(const struct smethod *m, const struct hfn *h, void *fn, void *self, struct hres *r)
{
	static dispatch_once_t once;
	if (strncmp(h->name, "steam:STEAMREMOTESTORAGE", 24)) return 0;
	dispatch_once(&once, ^{ files_queue = dispatch_queue_create("mac32.steam.files", dispatch_queue_attr_make_with_qos_class(NULL, QOS_CLASS_USER_INITIATED, 0)); });
	if (strcmp(m->name, "BeginFileWriteBatch") && strcmp(m->name, "EndFileWriteBatch")) {
		dispatch_sync(files_queue, ^{});
		return 0;
	}
	dispatch_async(files_queue, ^{ ((int (*)(void *))fn)(self); });
	r->rax = 1;
	return 1;
}

static void steam_method(struct hfn *h, uint32_t *args, struct hres *r)
{
	const struct smethod *m = h->ctx;
	// version 012 returned a plain number instead
	if (m->sig[0] == 'X' && !strcmp(m->name, "GetPublicIP") && !strstr(h->name, "SteamGameServer012")) { public_ip(h, args, r); return; }
	if (strchr(m->sig, 'X') && !strstr(h->name, "SteamMatchMakingServers"))
		die("Steam method %s is not bridged yet (signature %s)", h->name, m->sig);
	void *self = hobj_unwrap(args[0]);
	void *fn = (*(void ***)self)[h->size];
	if (strstr(h->name, "SteamMatchMakingServers") && server_browser(m, fn, self, args, r)) return;
	if (strchr(m->sig, 'X')) die("Steam method %s is not bridged yet (signature %s)", h->name, m->sig);
	if (m->sig[0] == 'I') {
		const char *ver = m->ver_arg ? G2H(args[slot_of(m->sig, m->ver_arg)]) : "?";
		int generic = !strcmp(m->name, "GetISteamGenericInterface");
		if (generic && known_interface(self, args[1], args[2], ver, r)) return;
		char s2[64];
		snprintf(s2, sizeof s2, "h%s", m->sig + 1);	// raw host pointer back
		call_sig(fn, s2, h->name, args, r);
		r->rax = wrap_iface((void *)(uintptr_t)r->rax, ver);
		if (generic) keep_interface(self, args[1], args[2], ver, (g32)r->rax);
		return;
	}
	if (about_files(m, h, fn, self, r)) return;
	if (m->name[0] == 'F' && on_main_thread() && filtered(m, fn, self, h->name, args, r)) return;
	int q = on_main_thread() ? question_of(m) : -1;
	if (q >= 0) { ask_or_remember((enum question)q, fn, m, self, h->name, args, r); return; }
	if (on_main_thread() && m->name[0] == 'G' && !strcmp(m->name, "GetImageRGBA") && picture_here(self, args, r)) return;
	if (!strcmp(m->name, "BReleaseSteamPipe") || !strcmp(m->name, "ReleaseUser")) { if (files_queue) dispatch_sync(files_queue, ^{}); leave(fn, m, h->name, args, r); return; }
	if (!rests(m, fn, self, h->name, args, r)) call_sig(fn, m->sig, h->name, args, r);
}

// ---- steamclient exports -------------------------------------------------------
static void t_CreateInterface(uint32_t *args, struct hres *r)
{
	void *(*f)(const char *, int *) = sc_sym("CreateInterface");
	const char *v = G2H(A(0));
	void *o = f(v, A(1) ? G2H(A(1)) : NULL);
	LOG("steam: CreateInterface(%s) -> %p\n", v, o);
	RET(wrap_iface(o, v));
}
// CallbackMsg_t: {HSteamUser user; int id; uint8 *param; int size} (pointer 8 bytes on host)
struct host_msg { int32_t user, id; uint8_t *param; int32_t size; };
static __thread g32 cb_buf;
static __thread uint32_t cb_cap;
static void t_Steam_BGetCallback(uint32_t *args, struct hres *r)
{
	int (*f)(int32_t, struct host_msg *) = sc_sym("Steam_BGetCallback");
	static __thread struct { uint32_t pipe; uint64_t at; } nothing[2];	// a player's and a server's
	unsigned which = A(0) & 1;
	if (on_main_thread()) read_mail(seconds());
	if (nothing[which].at && nothing[which].pipe == A(0) && nanoseconds() - nothing[which].at < REST) { RET(0); return; }
	struct host_msg m;
	int ok = f((int32_t)A(0), &m) & 0xff;
	nothing[which].pipe = A(0), nothing[which].at = ok ? 0 : nanoseconds();
	if (ok) {
		if ((uint32_t)m.size > cb_cap) {
			gfree(cb_buf);
			cb_cap = (uint32_t)m.size + 256;
			cb_buf = gmalloc(cb_cap);
		}
		memcpy(G2H(cb_buf), m.param, (size_t)m.size);
		enum { PERSONA_STATE_CHANGE = 304, AVATAR_IMAGE_LOADED = 334 };		// both start with the player's id
		if ((m.id == PERSONA_STATE_CHANGE || m.id == AVATAR_IMAGE_LOADED) && m.size >= 8) {
			uint64_t player;
			memcpy(&player, m.param, 8);
			something_changed(player);
		}
		uint32_t *g = G2H(A(1));
		g[0] = (uint32_t)m.user; g[1] = (uint32_t)m.id; g[2] = cb_buf; g[3] = (uint32_t)m.size;
	}
	RET(ok);
}
static void t_Steam_FreeLastCallback(uint32_t *args, struct hres *r)
{
	int (*f)(int32_t) = sc_sym("Steam_FreeLastCallback");
	RET(f((int32_t)A(0)) & 0xff);
}
static void t_Steam_GetAPICallResult(uint32_t *args, struct hres *r)
{
	// pipe, SteamAPICall_t (2 words), void *buf, int size, int expected, bool *failed
	int (*f)(int32_t, uint64_t, void *, int, int, uint8_t *) = sc_sym("Steam_GetAPICallResult");
	uint64_t call = A(1) | (uint64_t)A(2) << 32;
	RET(f((int32_t)A(0), call, G2H(A(3)), (int)A(4), (int)A(5), A(6) ? G2H(A(6)) : NULL) & 0xff);
}
static void t_Steam_ReleaseThreadLocalMemory(uint32_t *args, struct hres *r)
{
	void (*f)(int) = sc_sym("Steam_ReleaseThreadLocalMemory");
	f(A(0) & 0xff);
	(void)r;
}
static void t_breakpad(uint32_t *args, struct hres *r) { (void)args; RET(0); }

// ---- the old global accessors -----------------------------------------------
// Games built with Steamworks 1.47 or older import SteamApps(), SteamUser()...
// from libsteam_api; newer libraries (Half-Life's is from 2026) export only
// the versioned SteamAPI_SteamApps_v008() style. Steam only appends methods to
// these interfaces, so the newest version serves an older caller.
static g32 call_guest(const char *const *names, int nargs, const uint32_t *args)
{
	for (; *names; names++) {
		g32 f = macho_find_any(*names);
		if (f) return (g32)gcallv(f, nargs, args, NULL);
	}
	return 0;
}
#define ACCESSOR(fn, ...) static void fn(uint32_t *args, struct hres *r) { \
	(void)args; static const char *const n[] = { __VA_ARGS__, NULL }; RET(call_guest(n, 0, NULL)); }
ACCESSOR(t_SteamApps, "_SteamAPI_SteamApps_v008")
ACCESSOR(t_SteamUser, "_SteamAPI_SteamUser_v023", "_SteamAPI_SteamUser_v022", "_SteamAPI_SteamUser_v021", "_SteamAPI_SteamUser_v020")
ACCESSOR(t_SteamFriends, "_SteamAPI_SteamFriends_v017")
ACCESSOR(t_SteamHTTP, "_SteamAPI_SteamHTTP_v003")
ACCESSOR(t_SteamUtils, "_SteamAPI_SteamUtils_v010")
// the rest of the old accessors, on this libsteam_api's versioned ones
ACCESSOR(t_SteamMatchmaking, "_SteamAPI_SteamMatchmaking_v009")
ACCESSOR(t_SteamMatchmakingServers, "_SteamAPI_SteamMatchmakingServers_v002")
ACCESSOR(t_SteamNetworking, "_SteamAPI_SteamNetworking_v006")
ACCESSOR(t_SteamRemoteStorage, "_SteamAPI_SteamRemoteStorage_v016")
ACCESSOR(t_SteamScreenshots, "_SteamAPI_SteamScreenshots_v003")
ACCESSOR(t_SteamUGC, "_SteamAPI_SteamUGC_v016")
ACCESSOR(t_SteamAppList, "_SteamAPI_SteamAppList_v001")
ACCESSOR(t_SteamController, "_SteamAPI_SteamController_v008")
ACCESSOR(t_SteamMusic, "_SteamAPI_SteamMusic_v001")
ACCESSOR(t_SteamMusicRemote, "_SteamAPI_SteamMusicRemote_v001")
ACCESSOR(t_SteamHTMLSurface, "_SteamAPI_SteamHTMLSurface_v005")
ACCESSOR(t_SteamInventory, "_SteamAPI_SteamInventory_v003")
ACCESSOR(t_SteamVideo, "_SteamAPI_SteamVideo_v002")
ACCESSOR(t_SteamParentalSettings, "_SteamAPI_SteamParentalSettings_v001")
ACCESSOR(t_SteamGameServerUtils, "_SteamAPI_SteamGameServerUtils_v010")
ACCESSOR(t_SteamGameServerNetworking, "_SteamAPI_SteamGameServerNetworking_v006")
ACCESSOR(t_SteamGameServerStats, "_SteamAPI_SteamGameServerStats_v001")
ACCESSOR(t_SteamGameServerHTTP, "_SteamAPI_SteamGameServerHTTP_v003")
ACCESSOR(t_SteamGameServerUGC, "_SteamAPI_SteamGameServerUGC_v016")
ACCESSOR(t_SteamGameServerInventory, "_SteamAPI_SteamGameServerInventory_v003")
ACCESSOR(t_SteamUserStats, "_SteamAPI_SteamUserStats_v013", "_SteamAPI_SteamUserStats_v012", "_SteamAPI_SteamUserStats_v011")
// ISteamGameServer changed order in 013/014, so a game that imports the
// old SteamGameServer() accessor gets the version its SDK had: 012
static uint32_t game_server_user;
static g32 game_server;
static void t_SteamGameServer(uint32_t *args, struct hres *r)
{
	(void)args;
	static g32 user, find, ver;
	if (!find) {
		user = macho_find_any("_SteamGameServer_GetHSteamUser");
		find = macho_find_any("_SteamInternal_FindOrCreateGameServerInterface");
		ver = gstrdup("SteamGameServer012");
		if (!user || !find) die("this libsteam_api cannot make a SteamGameServer012 interface");
	}
	uint32_t h = (uint32_t)gcall(user, 0);
	// libsteam_api keeps one per user, and GoldSrc asks for it several times a frame
	if (h != game_server_user || !game_server) game_server_user = h, game_server = h ? (g32)gcall(find, 2, h, ver) : 0;
	RET(game_server);
}
// old SteamGameServer_Init(ip, steamPort, gamePort, queryPort, mode, version)
// has the arguments of the new SteamInternal_GameServer_Init
static void t_SteamGameServer_Init(uint32_t *args, struct hres *r)
{
	static const char *const n[] = { "_SteamInternal_GameServer_Init", NULL };
	game_server = 0;
	RET(call_guest(n, 6, args) & 0xff);
}

static struct hfn sc[] = {
	R("_SteamMatchmaking", t_SteamMatchmaking),
	R("_SteamMatchmakingServers", t_SteamMatchmakingServers),
	R("_SteamNetworking", t_SteamNetworking),
	R("_SteamRemoteStorage", t_SteamRemoteStorage),
	R("_SteamScreenshots", t_SteamScreenshots),
	R("_SteamUGC", t_SteamUGC),
	R("_SteamAppList", t_SteamAppList),
	R("_SteamController", t_SteamController),
	R("_SteamMusic", t_SteamMusic),
	R("_SteamMusicRemote", t_SteamMusicRemote),
	R("_SteamHTMLSurface", t_SteamHTMLSurface),
	R("_SteamInventory", t_SteamInventory),
	R("_SteamVideo", t_SteamVideo),
	R("_SteamParentalSettings", t_SteamParentalSettings),
	R("_SteamGameServerUtils", t_SteamGameServerUtils),
	R("_SteamGameServerNetworking", t_SteamGameServerNetworking),
	R("_SteamGameServerStats", t_SteamGameServerStats),
	R("_SteamGameServerHTTP", t_SteamGameServerHTTP),
	R("_SteamGameServerUGC", t_SteamGameServerUGC),
	R("_SteamGameServerInventory", t_SteamGameServerInventory),
	R("_SteamApps", t_SteamApps), R("_SteamUser", t_SteamUser), R("_SteamFriends", t_SteamFriends),
	R("_SteamHTTP", t_SteamHTTP), R("_SteamUtils", t_SteamUtils), R("_SteamUserStats", t_SteamUserStats),
	R("_SteamGameServer", t_SteamGameServer), R("_SteamGameServer_Init", t_SteamGameServer_Init),
	R("_mac32steam_CreateInterface", t_CreateInterface),
	R("_mac32steam_Steam_BGetCallback", t_Steam_BGetCallback),
	R("_mac32steam_Steam_FreeLastCallback", t_Steam_FreeLastCallback),
	R("_mac32steam_Steam_GetAPICallResult", t_Steam_GetAPICallResult),
	R("_mac32steam_Steam_ReleaseThreadLocalMemory", t_Steam_ReleaseThreadLocalMemory),
	R("_mac32steam_Breakpad_SteamMiniDumpInit", t_breakpad),
	R("_mac32steam_Breakpad_SteamSetAppID", t_breakpad),
	R("_mac32steam_Breakpad_SteamSetSteamID", t_breakpad),
	R("_mac32steam_Breakpad_SteamWriteMiniDumpSetComment", t_breakpad),
	R("_mac32steam_Breakpad_SteamWriteMiniDumpUsingExceptionInfoWithBuildId", t_breakpad),
};

// dlsym(STEAM_HANDLE, name) lands here
g32 steamclient_sym(const char *name)
{
	char n[256];
	snprintf(n, sizeof n, "_mac32steam_%s", name);
	g32 a = host_lookup(n);
	if (!a) fprintf(stderr, "[mac32] steam: libsteam_api asked steamclient for %s, which is not bridged\n", name);
	return a;
}

void thunks_steam_init(void) { REGISTER(sc); }
