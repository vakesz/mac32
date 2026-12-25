#pragma once
#include "mac32.h"

#define MAX_HFN 16384

struct hfn {
	const char *name;
	char kind;		// G generic, R raw, D data, M missing, C closure
	void *fn;
	const char *sig;
	uint32_t size;		// D: bytes of guest data
	void (*init)(g32 addr);	// D: fill the data
	const void *ctx;	// C: closure data for fn(h, args, r)
	g32 addr;		// stub or data address once bound
	uint32_t idx;
	uint8_t gl;		// an OpenGL/GLU call: needs a current context
	uint8_t gl_class;	// what the GL queue must do after the call (gl_batch.c)
	uint8_t gl_tracked;	// tracked GL call kind for gl_batch_after / state cache
};

#define G(n, f, s) { .name = n, .kind = 'G', .fn = (void *)(f), .sig = s }
#define R(n, f)    { .name = n, .kind = 'R', .fn = (void *)(f) }
#define D(n, sz, i) { .name = n, .kind = 'D', .size = sz, .init = i }

void thunk_register(struct hfn *list, size_t n);
void gl_buffer_bound(uint32_t target, uint32_t buf);	// gl_special.c: what it remembers of buffers
void gl_buffer_bindings_unknown(void);
void gl_made_current(void *context);
extern void *gl_last_context;			// the CGL context the program last made current
extern uint32_t files_created;			// counts files the program may have made or renamed (libc.c)
g32 hfn_stub(struct hfn *f);				// a stub for a dynamically made entry
g32 fastlibc_code_for(const char *name, g32 (*stub)(struct hfn *));	// leaf libc calls as guest code (fastlibc.c)
g32 fastlibc_wrap(const char *name, g32 (*stub)(struct hfn *), g32 fallback);
int fastlibc_test(void);
const char *fastlibc_name(g32 at, g32 *offset);
int pthread_test(void);
struct tm;
struct lconv;
void tm_from_guest(struct tm *t, g32 src);
g32 guest_lconv(const struct lconv *l);
int mac32_sscanf(const char *s, const char *fmt, const uint32_t *ap);
#define REGISTER(list) thunk_register(list, sizeof list / sizeof list[0])

void thunks_libc_init(void);
void thunks_pthread_init(void);
void thunks_cxx_init(void);
void thunks_libc2_init(void);
void thunks_objc_init(void);
void thunks_apple_init(void);
void thunks_gl_init(void);
void thunks_libc3_init(void);
void thunks_ats_init(void);
void thunks_steam_init(void);
void thunks_zlib_init(void);
void thunks_curl_init(void);
int curl_test(void);
void thunks_audio_init(void);
void thunks_sndmgr_init(void);
void thunks_openal_init(void);
void thunks_apple2_init(void);
void thunks_legacy_init(void);
void thunks_cg_init(void);
void thunks_cf_init(void);
void thunks_carbon_init(void);
void thunks_qd_init(void);

// raw thunk helpers
#define A(i) (args[i])
#define RET(v) (r->rax = (uint32_t)(v))
#define RET64(v) (r->rax = (uint64_t)(v))

// guest printf engine (format.c): format with i386 varargs at ap
char *gvformat(const char *fmt, const uint32_t *ap, int *len);
char *gvformat_objc(const char *fmt, const uint32_t *ap, int *len, const char *(*obj)(g32));

// Around calls that Apple has marked as old. The games call them by name, and the
// Mac's own versions still answer in the way the games expect.
#define OLD_CALLS_BEGIN _Pragma("clang diagnostic push") _Pragma("clang diagnostic ignored \"-Wdeprecated-declarations\"")
#define OLD_CALLS_END _Pragma("clang diagnostic pop")

// guest FILE objects (libc.c)
FILE *gfile_host(g32 gf);
g32 gfile_new(FILE *h);

// Optional guest-side immediate-mode command buffer.
g32 gl_batch_stub(const char *name, g32 fallback);
g32 gl_map_stub(const char *name, g32 host);	// gl_special.c
void gl_batch_before(const char *name);
enum { GL_LEAVES_QUEUE = 16, GL_NO_CTX_CHANGE = 64 };		// in gl_class
int gl_batch_queue_upload(const uint32_t *args);		// glTexSubImage2D goes into the queue, or 0
void gl_batch_texture_changed(void);			// the texture now bound, by such a call outside the queue
void gl_upload_buffer(const void *data, uint32_t size);
void gl_upload_names_freed(void);
int gl_upload_plain(void);
void gl_batch_after(const struct hfn *h, const uint32_t *args, uint32_t result);

int gl_state_cache_query(const struct hfn *h, const uint32_t *args, uint32_t *out);
uint32_t gl_batch_draw_state(void);
int gl_batch_test(void);
uint8_t gl_batch_class(const char *name);
uint8_t gl_batch_tracked(const char *name);
g32 gl_batch_vgui_text_stub(void);
// Where guest code finds the queue to put walls in: a command of opcode, corner
// count and address of the corners, which are seven floats each. For the opcode water
// the last two, the coordinates on the second texture unit, count for nothing.
struct gl_wall_queue {
	g32 stack_lo, stack_hi, active, write, end, corner, last_corner;
	uint32_t opcode, water;
};
int gl_batch_wall_queue(struct gl_wall_queue *queue);
