// Source engine, Nov 2024 Mac builds (Half-Life 2, its episodes, Lost Coast, Portal):
// saving a game without a pause.
//
// The campaign saves by itself at every checkpoint, in the middle of play. Most
// of the 15 to 30 ms went into CSave::WriteFields, which writes every field of
// every object through several calls: is there anything in it, look up its name
// letter by letter, copy it. Here plain fields (numbers, words, vectors) are
// written directly; anything else goes to the game's own code. The bytes in the
// file are the same.
#include "../src/patches.h"
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

#define U16(a) (*(uint16_t *)G2H(a))
#define U32(a) (*(uint32_t *)G2H(a))
#define METHOD(obj, off) U32(U32(obj) + (off))

// typedescription_t
enum { KIND = 0, NAME = 4, PLACE = 8, COUNT = 0x10, FLAGS = 0x12, OPS = 0x18, INSIDE = 0x24, BYTES = 0x28, FIELD_SIZE = 0x38 };
enum { IS_SAVED = 2, IS_POINTER = 0x40 };
enum { NOTHING, FLOAT, STRING, VECTOR, QUATERNION, INTEGER, BOOLEAN, SHORT, CHARACTER, COLOR32, EMBEDDED, CUSTOM, EHANDLE = 13 };
// datamap_t: +0 fields, +4 how many, +0xc the map it adds to
// CSave: +0x18 the buffer: +4 write here, +8 bytes used, +0xc its size, +0x10 names, +0x14 the names' table
enum { BUFFER = 0x18, B_AT = 4, B_USED = 8, B_SIZE = 0xc, B_NAMES = 0x10, B_TABLE = 0x14 };
enum { M_WRITE_INT = 0x58, M_IS_EMPTY = 8 };

struct saves {		// the server's and the client's code each have their own
	g32 write_fields, should_save, basic_field, game_field, vtable;
	const int32_t *kind_size;
};

// The fields with their own way of saving have a function that says whether they
// are empty, asked thousands of times for one save. The usual ones are known by
// their code and answered here. -1: ask the game
static int custom_is_empty(g32 fn, g32 at, uint32_t count)
{
	static const uint8_t
	list[] = {	// a list, how many are in it is at +0xc
		0x55, 0x89, 0xe5, 0x8b, 0x45, 0x0c, 0x8b, 0x00, 0x83, 0x78, 0x0c, 0x00,
		0x0f, 0x94, 0xc0, 0x0f, 0xb6, 0xc0, 0x5d, 0xc3 },
	pointers[] = {	// CPhysObjSaveRestoreOps
		0x55, 0x89, 0xe5, 0x56, 0x8b, 0x55, 0x0c, 0x8b, 0x42, 0x08, 0x0f, 0xb7, 0x48, 0x10, 0x85, 0xc9,
		0xb0, 0x01, 0x74, 0x1b, 0x8b, 0x12, 0x31, 0xf6, 0x0f, 0x1f, 0x84, 0x00, 0x00, 0x00, 0x00, 0x00,
		0x83, 0x3c, 0xb2, 0x00, 0x75, 0x07, 0x46, 0x39, 0xce, 0x7c, 0xf5, 0xeb, 0x02, 0x31, 0xc0, 0x0f,
		0xb6, 0xc0, 0x5e, 0x5d, 0xc3 },
	events[] = {	// CEventsSaveDataOps: +0x10 the value's kind, +0x14 the actions
		0x55, 0x89, 0xe5, 0x53, 0x57, 0x56, 0x8b, 0x55, 0x0c, 0x8b, 0x42, 0x08, 0x0f, 0xb7, 0x48, 0x10,
		0x85, 0xc9, 0xb0, 0x01, 0x74, 0x3c, 0x8b, 0x12, 0x31, 0xf6, 0x66, 0x0f, 0x1f, 0x44, 0x00, 0x00,
		0x8b, 0x7a, 0x14, 0x85, 0xff, 0xbb, 0x00, 0x00, 0x00, 0x00, 0x74, 0x10, 0x0f, 0x1f, 0x40, 0x00,
		0x8b, 0x7f, 0x18, 0x4b, 0x85, 0xff, 0x75, 0xf8, 0x85, 0xdb, 0x75, 0x14, 0x83, 0x7a, 0x10, 0x00,
		0x75, 0x0a, 0x46, 0x83, 0xc2, 0x18, 0x39, 0xce, 0x7c, 0xd6, 0xeb, 0x06, 0x31, 0xc0, 0xeb, 0x02,
		0x31, 0xc0, 0x0f, 0xb6, 0xc0, 0x5e, 0x5f, 0x5b, 0x5d, 0xc3 };
	enum { OTHER, LIST, POINTERS, EVENTS };
	static struct { g32 fn; int is; } known[256];
	const uint32_t h = (fn >> 4) & 255;
	if (known[h].fn != fn) {
		const uint8_t *code = G2H(fn);
		known[h].fn = fn;
		known[h].is = !memcmp(code, list, sizeof list) ? LIST : !memcmp(code, pointers, sizeof pointers) ? POINTERS :
			      !memcmp(code, events, sizeof events) ? EVENTS : OTHER;
	}
	switch (known[h].is) {
	case LIST:
		return !U32(at + 0xc);
	case POINTERS:
		for (; count; count--, at += 4) if (U32(at)) return 0;
		return 1;
	case EVENTS:
		for (; count; count--, at += 0x18) if (U32(at + 0x10) || U32(at + 0x14)) return 0;
		return 1;
	}
	return -1;
}

// CSave::ShouldSaveField: is there anything but zeros in it? -1: let the game decide
static int worth_saving(const struct saves *s, g32 at, g32 field)
{
	uint32_t kind = U32(field + KIND), flags = U16(field + FLAGS), count = U16(field + COUNT);
	if (!(flags & IS_SAVED) || kind == NOTHING) return 0;
	switch (kind) {
	case CUSTOM: {
		g32 ops = U32(field + OPS);
		int empty = custom_is_empty(METHOD(ops, M_IS_EMPTY), at, count);
		if (empty >= 0) return !empty;
		static g32 info;		// SaveRestoreFieldInfo_t
		if (!info) info = low_pages(4096, PROT_READ | PROT_WRITE);
		U32(info) = at;
		U32(info + 4) = at - U32(field + PLACE);
		U32(info + 8) = field;
		return !(gcall(METHOD(ops, M_IS_EMPTY), 2, ops, info) & 0xff);
	}
	case EHANDLE:
		if (U32(field + BYTES) != 4 * count) return -1;
		for (uint32_t i = 0; i < count; i++) if (U32(at + 4 * i) != 0xffffffff) return 1;
		return 0;
	case EMBEDDED: {
		g32 map = U32(field + INSIDE);
		if (((flags & IS_POINTER) && count != 1) || !map) return 0;
		if ((flags & IS_POINTER) && !U32(at)) return 0;
		if (U32(map + 0xc)) return 1;
		if (flags & IS_POINTER) at = U32(at);
		for (; count; count--, at += U32(field + BYTES)) {
			g32 f = U32(map);
			for (int n = (int)U32(map + 4); n > 0; n--, f += FIELD_SIZE) {
				int is = worth_saving(s, at + U32(f + PLACE), f);
				if (is) return is;
			}
		}
		return 0;
	}
	default: {
		if (kind > 27) return -1;
		uint32_t bytes = count * (uint32_t)s->kind_size[kind];
		if (U32(field + BYTES) != bytes) return -1;
		const uint8_t *p = G2H(at);
		uint32_t any = 0;
		for (; bytes >= 4; bytes -= 4, p += 4) any |= *(const uint32_t *)p;
		while (bytes--) any |= *p++;
		return any != 0;
	}
	}
}

// Where the name stands in the table of names, put there when it is new; -1
// when the table is full. The table is the game's; a name is looked for from
// the place its letters give, as in CSaveRestoreSegment::FindCreateSymbol.
static int name_number(g32 buffer, g32 name)
{
	static struct { g32 name; int at; } seen[4096];
	int size = (int)U32(buffer + B_NAMES);
	uint32_t *table = G2H(U32(buffer + B_TABLE));
	uint32_t h = (name >> 2 ^ name >> 13) & 4095;
	if (seen[h].name == name && seen[h].at < size && table[seen[h].at] == name) return seen[h].at;
	if (size <= 0) return -1;
	const char *text = G2H(name);
	uint32_t sum = 0;
	for (const char *c = text; *c; c++) sum = (sum >> 4 | sum << 28) ^ (uint32_t)(int32_t)(signed char)*c;
	int first = (int)(sum % (uint32_t)size);
	for (int i = 0; i < size; i++) {
		int at = (first & 0xffff) + i;
		if (at >= size) at -= size;
		if (table[at] && strcmp(text, G2H(table[at]))) continue;
		table[at] = name;
		seen[h].name = name;
		seen[h].at = at;
		return at;
	}
	return -1;
}

// room for a field: its size and name are written, the caller adds the data;
// 0: the game shall do it (no room, or worth a warning)
static uint8_t *begin_field(g32 save, g32 name, uint32_t bytes)
{
	g32 b = U32(save + BUFFER);
	if (!b || bytes >= 0x8000) return 0;
	uint32_t used = U32(b + B_USED), size = U32(b + B_SIZE);
	if ((int)used < 0 || used > size || size - used < bytes + 4) return 0;
	int n = name_number(b, name);
	if (n < 0) return 0;
	uint8_t *to = G2H(U32(b + B_AT));
	((uint16_t *)to)[0] = (uint16_t)bytes;
	((uint16_t *)to)[1] = (uint16_t)n;
	U32(b + B_AT) += bytes + 4;
	U32(b + B_USED) = used + bytes + 4;
	return to + 4;
}

static int write_plain(g32 save, g32 at, g32 field)
{
	static const uint8_t size[] = { [FLOAT] = 4, [VECTOR] = 12, [QUATERNION] = 16, [INTEGER] = 4,
					[BOOLEAN] = 1, [SHORT] = 2, [CHARACTER] = 1, [COLOR32] = 4 };
	uint32_t kind = U32(field + KIND), count = U16(field + COUNT), bytes = 0;
	if (kind > COLOR32) return 0;
	if (kind == STRING) {
		for (uint32_t i = 0; i < count; i++) {
			g32 s = U32(at + 4 * i);
			bytes += s ? (uint32_t)strlen(G2H(s)) + 1 : 1;
		}
	} else {
		bytes = count * size[kind];
	}
	uint8_t *to = begin_field(save, U32(field + NAME), bytes);
	if (!to) return 0;
	if (kind != STRING) { memcpy(to, G2H(at), bytes); return 1; }
	for (uint32_t i = 0; i < count; i++) {
		g32 s = U32(at + 4 * i);
		const char *text = s ? G2H(s) : "";
		size_t n = strlen(text) + 1;
		memcpy(to, text, n);
		to += n;
	}
	return 1;
}

#ifdef CHECK_PATCHES
// write it again with the game's code and compare
static int check_plain(const struct saves *s, g32 save, g32 map, g32 at, g32 field)
{
	static int n, bad;
	g32 b = U32(save + BUFFER);
	uint32_t from = U32(b + B_AT), used = U32(b + B_USED);
	if (!write_plain(save, at, field)) return 0;
	uint32_t len = U32(b + B_AT) - from, len2;
	uint8_t *mine = malloc(len);
	memcpy(mine, G2H(from), len);
	memset(G2H(from), 0xee, len);
	U32(b + B_AT) = from;
	U32(b + B_USED) = used;
	gcall(s->basic_field, 5, save, U32(field + NAME), at, map, field);
	len2 = U32(b + B_AT) - from;
	bad += len != len2 || U32(b + B_USED) != used + len || memcmp(mine, G2H(from), len);
	free(mine);
	if (!(++n % 20000)) fprintf(stderr, "[check] saved fields %d, different %d\n", n, bad);
	return 1;
}
#define write_plain(save, at, field) check_plain(s, save, map, at, field)
#endif

// CSave::WriteFields(this, name, object, root map, fields, how many)
static void write_fields(const struct saves *s, uint32_t *args, struct hres *r)
{
	g32 save = A(0), object = A(2), map = A(3), field = A(4);
	int count = (int)A(5);
	uint32_t written = 0;
	uint8_t *head = U32(save) == s->vtable ? begin_field(save, A(1), 4) : 0;
	if (!head) { RET(gcall(s->write_fields, 6, A(0), A(1), A(2), A(3), A(4), A(5))); return; }
	for (int i = 0; i < count; i++, field += FIELD_SIZE) {
		g32 at = object + U32(field + PLACE);
		int is = worth_saving(s, at, field);
#ifdef CHECK_PATCHES
		static int n, bad;
		bad += is >= 0 && is != (int)(gcall(s->should_save, 3, save, at, field) & 0xff);
		if (!(++n % 100000)) fprintf(stderr, "[check] worth saving %d, different %d\n", n, bad);
#endif
		if (is < 0) is = gcall(s->should_save, 3, save, at, field) & 0xff;
		if (!is) continue;
		if (!write_plain(save, at, field)) {
			g32 fn = U32(field + KIND) <= CUSTOM ? s->basic_field : s->game_field;
			if (!(gcall(fn, 5, save, U32(field + NAME), at, map, field) & 0xff)) break;
		}
		written++;
	}
	memcpy(head, &written, 4);		// how many there are goes to the front
	RET(1);
}

static struct saves server, client;
static void t_server(uint32_t *args, struct hres *r) { write_fields(&server, args, r); }
static void t_client(uint32_t *args, struct hres *r) { write_fields(&client, args, r); }
static struct hfn h_server = R("CSave::WriteFields (mac32 patch, server)", t_server),
		  h_client = R("CSave::WriteFields (mac32 patch, client)", t_client);

// CStringRegistry::GetStringText(this, number): the name that has this number. An
// NPC is saved with the names of its conditions, and the game goes through all
// names for each. Here the place is remembered, and looked at before it is used.
// this: +0 the tree: +4 its nodes (+8 name, +0xc number), +8 room for how many, +0x12 how many
static g32 string_text;
static void t_string_text(uint32_t *args, struct hres *r)
{
	enum { NODES = 4, ROOM = 8, TOTAL = 0x12, TEXT = 8, NUMBER = 0xc, NODE_SIZE = 16 };
	static struct { g32 tree, text; uint32_t number, total, node; } seen[1024];
	const g32 tree = U32(A(0)), nodes = U32(tree + NODES);
	const uint32_t number = A(1), total = U16(tree + TOTAL), room = U32(tree + ROOM), i = (number ^ tree >> 4) & 1023;
	if (seen[i].tree == tree && seen[i].number == number && seen[i].total == total && seen[i].node < room) {
		const g32 node = nodes + NODE_SIZE * seen[i].node;
		if (U32(node + NUMBER) == number && U32(node + TEXT) == seen[i].text) {
#ifdef CHECK_PATCHES
			static int n, bad;
			bad += (g32)gcall(string_text, 2, A(0), number) != seen[i].text;
			if (!(++n % 500)) fprintf(stderr, "[check] names of numbers %d, different %d\n", n, bad);
#endif
			RET(seen[i].text);
			return;
		}
	}
	const g32 text = gcall(string_text, 2, A(0), number);
	seen[i].tree = 0;
	for (uint32_t k = 0; text && k < room; k++) {
		if (U32(nodes + NODE_SIZE * k + NUMBER) != number || U32(nodes + NODE_SIZE * k + TEXT) != text) continue;
		seen[i].tree = tree, seen[i].text = text, seen[i].number = number, seen[i].total = total, seen[i].node = k;
		break;
	}
	RET(text);
}
static struct hfn h_string_text = R("CStringRegistry::GetStringText (mac32 patch)", t_string_text);

static int apply(struct image *img, struct saves *s, struct hfn *h)
{
	// ShouldSaveField reads the sizes of the kinds: call the next line, pop ebx,
	// ... mov ecx, [ebx + ecx * 4 + where]
	static const uint8_t load[] = { 0x8b, 0x8c, 0x8b };
	enum { LINE = 0xe, LOAD = 0x127 };
	s->should_save = macho_local_sym(img, "__ZN5CSave15ShouldSaveFieldEPKvP17typedescription_t");
	s->basic_field = macho_local_sym(img, "__ZN5CSave15WriteBasicFieldEPKcPvP9datamap_tP17typedescription_t");
	s->game_field = macho_local_sym(img, "__ZN5CSave14WriteGameFieldEPKcPvP9datamap_tP17typedescription_t");
	s->vtable = macho_local_sym(img, "__ZTV5CSave");
	if (!s->should_save || !s->basic_field || !s->game_field || !s->vtable) return 0;
	if (memcmp(G2H(s->should_save + LOAD), load, sizeof load)) return 0;
	s->vtable += 8;
	s->kind_size = G2H(s->should_save + LINE + U32(s->should_save + LOAD + sizeof load));
	if (s->kind_size[VECTOR] != 12 || s->kind_size[QUATERNION] != 16 || s->kind_size[SHORT] != 2) return 0;
	s->write_fields = patch_take_over(img, "__ZN5CSave11WriteFieldsEPKcPKvP9datamap_tP17typedescription_ti", h);
	return s->write_fields != 0;
}
static int apply_server(struct image *img)
{
	if (!apply(img, &server, &h_server)) return 0;
	string_text = patch_take_over(img, "__ZN15CStringRegistry13GetStringTextEi", &h_string_text);
	return string_text != 0;
}
static int apply_client(struct image *img) { return apply(img, &client, &h_client); }

#define SAVES(name, file, hash, title, how) \
	const struct guest_patch name = { .library = file, .sha256 = hash, .game = title, \
		.what = "the game saves without a pause", .apply = how }
SAVES(patch_hl2_server_saves, "server.dylib", "3a9a75cf08827b26e0151754002ad9a2f6cf383479662abc4c7b4e9c9095375c", "Half-Life 2 (Nov 2024 build)", apply_server);
SAVES(patch_hl2_client_saves, "client.dylib", "c4ee76bdab1847da032bd0a68074171b944cadb97b0a3f4d29b2bac6a8a80e94", "Half-Life 2 (Nov 2024 build)", apply_client);
SAVES(patch_episodic_server_saves, "server.dylib", "10893380d48a2ce3590454debe9bde091880eee511aad38d0b7fdf82635cf6c7", "Half-Life 2 episodes (Nov 2024 build)", apply_server);
SAVES(patch_episodic_client_saves, "client.dylib", "4ba62d1956056474a8f4db1e87a3a2dd352cb87742404c0afd7ad5a34e9e7d52", "Half-Life 2 episodes (Nov 2024 build)", apply_client);
SAVES(patch_lostcoast_server_saves, "server.dylib", "324c40f8f7116097b9504c47d919230d9fb0fcb691d2068691f28831fe0addaf", "Lost Coast (Nov 2024 build)", apply_server);
SAVES(patch_lostcoast_client_saves, "client.dylib", "7ef48902089012a7dd71b52ab96a452c7afa5972567acd236e7a171f57f58f90", "Lost Coast (Nov 2024 build)", apply_client);
SAVES(patch_portal_server_saves, "server.dylib", "c3ae2eaf59f3d71ed781bd3a173aa9f62d894252f3fcd02afd75468bd2075571", "Portal (Nov 2024 build)", apply_server);
SAVES(patch_portal_client_saves, "client.dylib", "7123b779c90e28f02864d4a86fd38b292f2e4fb28bbbf9278e90bf441982c1af", "Portal (Nov 2024 build)", apply_client);
