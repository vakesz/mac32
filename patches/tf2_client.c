// Team Fortress 2, January 2024: the search for an item's attribute and the sorting of
// particles called a function for each comparison. guest/fastlibc.c does them without.
#include "../src/patches.h"
#include <string.h>

static int jump(struct image *img, const char *function, const char *to)
{
	const g32 at = macho_local_sym(img, function), code = fastlibc_code_for(to, NULL);
	if (!at || !code) return 0;
	const g32 rel = code - (at + 5);
	uint8_t *p = G2H(at);
	p[0] = 0xe9;
	memcpy(p + 1, &rel, 4);
	return 1;
}

static int apply(struct image *img)
{
	static const char *const functions[][2] = {
		{ "__ZNK7CUtlMapIi28CEconItemAttributeDefinitioniPFbRKiS2_EE4FindES2_", "_find_attribute" },
		{ "__ZNSt3__111__sort_heapIRPFbRK20ParticleRenderData_tS3_EPS1_EEvT0_S8_T_", "_sort_particles" },
	};
	for (unsigned i = 0; i < sizeof functions / sizeof *functions; i++) if (!jump(img, functions[i][0], functions[i][1])) return 0;
	return 1;
}

const struct guest_patch patch_tf2_client = {
	.library = "client.dylib",
	.sha256 = "c5f4d7a35c029967b81f4d56edd63f8c744c39657fa14879e85c81083d470e81",
	.game = "Team Fortress 2",
	.what = "particles and item attributes with fewer calls",
	.apply = apply,
};

static int apply_engine(struct image *img) { return jump(img, "__Z9V_stricmpPKcS0_", "_compare_no_case"); }

const struct guest_patch patch_tf2_engine = {
	.library = "engine.dylib",
	.sha256 = "804a648072c169980644d5bc49f497580e8402416135ee60de759fd6ca149be9",
	.game = "Team Fortress 2",
	.what = "names are compared 16 letters at a time",
	.apply = apply_engine,
};
