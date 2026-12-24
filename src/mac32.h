// mac32: run 32-bit i386 Mach-O code on Apple Silicon under Rosetta 2.
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <pthread.h>

typedef uint32_t g32;	// a guest (32-bit) address

#define G2H(a) ((void *)(uintptr_t)(g32)(a))
#define H2G(p) ((g32)(uintptr_t)(p))

void die(const char *fmt, ...) __attribute__((noreturn, format(printf, 1, 2)));
extern int verbose;
extern uint32_t frames_shown;
void frame_shown(void);		// frames.c: counts it, with MAC32_FRAMESTATS
enum { CS16 = 1, HALF_LIFE = 2 };
extern int playing_goldsrc;	// one of these two, or 0: turns on what is made for them
#define LOG(...) do { if (verbose) fprintf(stderr, "[mac32] " __VA_ARGS__); } while (0)

// lowmem.c: everything the guest sees lives below 4 GB.
#define LOW_START 0x00001000u
#define LOW_END   0xf0000000u
void low_init(void);
void low_commit(g32 addr, uint32_t len, int prot);	// map fixed, zeroed
g32 low_pages(uint32_t len, int prot);			// page-aligned block
int low_free(g32 a);
void low_exe_placed(g32 hi);
void low_describe(g32 a);				// crash reports: what is at a				// main program mapped; free the space below EXE_ZONE					// give a low_pages block back
uint32_t low_block_len(g32 a);				// its length, 0 if a is not one
g32 gmalloc(uint32_t n);
g32 gcalloc(uint32_t n, uint32_t sz);
g32 gmalloc_refill(uint32_t n);			// malloc and free for 32-bit code that could not do it itself
void gfree_spill(g32 p);
void heap_thread_ends(g32 cache);
g32 grealloc(g32 p, uint32_t n);
g32 gmemalign(uint32_t align, uint32_t n);
void gfree(g32 p);
uint32_t gmalloc_size(g32 p);
g32 gstrdup(const char *s);

// cpu.c: mode switching and host calls.
struct hres {			// result of a host call, filled by the thunk
	uint64_t rax;		// edx:eax
	double st0;		// pushed on the x87 stack if F_ST0
	uint32_t flags;
	uint32_t pad;
};
#define F_ST0  1		// return value is in st(0)
#define F_POP4 2		// callee pops 4 bytes (struct return pointer)

typedef void (*rawfn)(uint32_t *args, struct hres *r);

void cpu_init(void);
void guestprof_start(void);	// diagnostic: MAC32_GUEST_PROFILE
extern int guestprof_on;
const char *guestprof_note(const char *call);
void guestprof_from(uint32_t *args, uint32_t idx, const char *name);
void guestprof_frame(void);
// names the host work in progress for the profile; returns what it replaces
static inline const char *guestprof_enter(const char *call) { return __builtin_expect(guestprof_on, 0) ? guestprof_note(call) : 0; }

// pthread_main_np, without the call: every host call asks this several times.
// The first word of a thread's data is what pthread_self returns.
static inline int on_main_thread(void)
{
#ifdef __x86_64__
	static uintptr_t main_thread;
	uintptr_t self;
	__asm__("movq %%gs:0, %0" : "=r"(self));
	if (__builtin_expect(!main_thread, 0) && pthread_main_np()) main_thread = self;
	return self == main_thread;
#else
	return pthread_main_np();
#endif
}
enum { GUEST_KEYS = 1024, SELF_WORD = 0, HEAP_WORD, ERRNO_WORD, FIRST_KEY };	// thread values a guest program can have; the first are Mac32's own
g32 cpu_stack_words(void);		// see cpu.c
uint32_t *cpu_thread_words(void);	// this thread's
void cpu_clear_words(uint32_t key);	// in every thread
void cpu_thread_init(uint32_t stack_size);	// give this host thread a guest stack
uint64_t gcall(g32 fn, int nargs, ...);
void cpu_guest_stack_bounds(g32 *lo, g32 *hi);
uint64_t cpu_tsd_get(void);				// host stack slot of t_call32; restore it after
void cpu_tsd_set(uint64_t v);				// a longjmp out of guest code			// call cdecl guest code, 32-bit args
double gcall_fp(g32 fn, int nargs, ...);		// same, returns st(0)
uint64_t gcallv(g32 fn, int nargs, const uint32_t *args, double *st0);

// thunks.c: host functions the guest can import.
g32 host_lookup(const char *name);	// stub or data address, 0 if unknown
g32 missing_stub(const char *name);	// stub that reports an unimplemented call
void thunks_init(void);
const char *hostcall_name(uint32_t idx);

// objc.m: host objects (CF, Cocoa, CGL...) seen from the guest.
// Each host object gets one small guest block; the same object always maps
// to the same block. Guest-class instances keep their 32-bit ivars there.
g32 hobj_wrap(void *h);
void *hobj_unwrap(g32 g);
// The same for an object from a Create or Copy call: the 32-bit program owns it now and releases it
#ifdef __clang_analyzer__
g32 hobj_give(const void *h __attribute__((cf_consumed)));
#else
static inline g32 hobj_give(const void *h) { return hobj_wrap((void *)h); }
#endif
g32 guest_cstr(const char *s);	// copy into a recycled guest buffer

// macho.c
struct image;
void macho_add_search_dir(const char *dir);
struct image *macho_load(const char *path);
void macho_run_initializers(struct image *img);
g32 macho_sym(struct image *img, const char *name);	// exported symbol, 0 if none
g32 macho_find_any(const char *name);
uint32_t text_fix(g32 first, const uint8_t *starts, size_t nstarts, g32 text, uint32_t size);	// textfix.c
g32 macho_local_sym(struct image *img, const char *name);
const char *macho_path_of(struct image *img);
struct image *macho_image_at(g32 a);		// the one that holds this address
const uint8_t *macho_file_bytes(struct image *img, size_t *n);	// its i386 slice	// local symbols too
uint32_t macho_image_count(void);			// dyld's image list, main program first
const char *macho_image_name(uint32_t i);
g32 macho_image_header(uint32_t i);
int32_t macho_image_slide(uint32_t i);			// search every loaded image
g32 macho_entry(struct image *img);
g32 macho_main(struct image *img);
void set_guest_bundle(const char *path);
const char *macho_addr_name(g32 addr, g32 *off);	// for crash reports

// guest-side process state
extern g32 g_argv, g_envp, g_apple, g_progname;
extern int g_argc;
