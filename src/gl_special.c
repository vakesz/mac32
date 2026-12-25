// OpenGL calls that cannot be plain signature thunks: arrays of pointers,
// pointer results, and mapped buffers (legacy GL 2.1 context only) (host mappings sit above 4 GB, so the
// guest writes into a low shadow copy that we push back on flush/unmap).
#include <OpenGL/glu.h>
#include <OpenGL/OpenGL.h>
#include <OpenGL/gl.h>
#include <OpenGL/glext.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <sys/mman.h>
#include "thunks.h"

// array of 32-bit guest pointers -> host array
static const void **ptrs(g32 arr, int n)
{
	const void **h = malloc(sizeof *h * (size_t)(n > 0 ? n : 1));
	for (int i = 0; i < n; i++) {
		g32 p = ((g32 *)G2H(arr))[i];
		h[i] = p ? G2H(p) : NULL;
	}
	return h;
}
static void t_glShaderSource(uint32_t *args, struct hres *r)
{
	(void)r;
	const void **s = ptrs(A(2), (int)A(1));
	glShaderSource(A(0), (GLsizei)A(1), (const GLchar *const *)s, A(3) ? G2H(A(3)) : NULL);
	free(s);
}
// Source compiles every shader near a listed pair at its start, 7500 for the 700
// pairs of Half-Life 2, and never draws with most of them. When Mac32 brought the
// list, a shader is compiled when it first goes into a pair. It is reported as
// compiled before: these come from the game's own translator, and Source only
// notes a failure.
int late_shaders;
enum { LATE_MAX = 1 << 17 };
static uint8_t late[LATE_MAX];			// by handle: asked for, not compiled yet
static int is_late(uint32_t shader) { return shader < LATE_MAX && late[shader]; }
static void compile_late(uint32_t shader)
{
	if (!is_late(shader)) return;
	late[shader] = 0;
	glCompileShaderARB((GLhandleARB)(uintptr_t)shader);
}
static void t_glCompileShaderARB(uint32_t *args, struct hres *r)
{
	(void)r;
	if (late_shaders && A(0) && A(0) < LATE_MAX) late[A(0)] = 1;
	else glCompileShaderARB((GLhandleARB)(uintptr_t)A(0));
}
static void t_glAttachObjectARB(uint32_t *args, struct hres *r)
{
	(void)r;
	compile_late(A(1));
	glAttachObjectARB((GLhandleARB)(uintptr_t)A(0), (GLhandleARB)(uintptr_t)A(1));
}
static void t_glDeleteObjectARB(uint32_t *args, struct hres *r)
{
	(void)r;
	if (A(0) < LATE_MAX) late[A(0)] = 0;
	glDeleteObjectARB((GLhandleARB)(uintptr_t)A(0));
}
static void t_glGetObjectParameterivARB(uint32_t *args, struct hres *r)
{
	(void)r;
	GLint *to = G2H(A(2));
	if (is_late(A(0)) && A(1) == GL_OBJECT_COMPILE_STATUS_ARB) *to = GL_TRUE;
	else if (is_late(A(0)) && A(1) == GL_OBJECT_INFO_LOG_LENGTH_ARB) *to = 0;
	else glGetObjectParameterivARB((GLhandleARB)(uintptr_t)A(0), A(1), to);
}
static void t_glShaderSourceARB(uint32_t *args, struct hres *r)
{
	(void)r;
	compile_late(A(0));			// from the source it had
	const void **s = ptrs(A(2), (int)A(1));
	glShaderSourceARB((GLhandleARB)(uintptr_t)A(0), (GLsizei)A(1), (const GLcharARB **)s, A(3) ? G2H(A(3)) : NULL);
	free(s);
}
static void t_glMultiDrawElements(uint32_t *args, struct hres *r)
{
	(void)r;
	// index "pointers" are offsets when an element buffer is bound: keep the values
	int n = (int)A(4);
	const void **h = malloc(sizeof *h * (size_t)(n > 0 ? n : 1));
	for (int i = 0; i < n; i++) h[i] = (const void *)(uintptr_t)((g32 *)G2H(A(3)))[i];
	glMultiDrawElements(A(0), G2H(A(1)), A(2), (const GLvoid *const *)h, n);
	free(h);
}
static void t_glTransformFeedbackVaryingsEXT(uint32_t *args, struct hres *r)
{
	(void)r;
	const void **s = ptrs(A(2), (int)A(1));
	glTransformFeedbackVaryingsEXT(A(0), (GLsizei)A(1), (const GLchar *const *)s, A(3));
	free(s);
}
static void t_glGetAttachedObjectsARB(uint32_t *args, struct hres *r)
{
	(void)r;
	int max = (int)A(1);
	GLhandleARB h[256];
	GLsizei n = 0;
	glGetAttachedObjectsARB((GLhandleARB)(uintptr_t)A(0), max < 256 ? max : 256, &n, h);
	if (A(2)) *(int32_t *)G2H(A(2)) = n;
	for (int i = 0; i < n; i++) ((uint32_t *)G2H(A(3)))[i] = (uint32_t)(uintptr_t)h[i];
}
// pointer queries: the values were set by the guest, so they fit in 32 bits
static void put_ptr(g32 dst, void *p) { *(g32 *)G2H(dst) = (g32)(uintptr_t)p; }
static void t_glGetPointerv(uint32_t *args, struct hres *r) { (void)r; void *p = NULL; glGetPointerv(A(0), &p); put_ptr(A(1), p); }
static void t_glGetVertexAttribPointerv(uint32_t *args, struct hres *r) { (void)r; void *p = NULL; glGetVertexAttribPointerv(A(0), A(1), &p); put_ptr(A(2), p); }

// glGetString results are kept for good: programs hold on to them
static pthread_mutex_t lk = PTHREAD_MUTEX_INITIALIZER;
static g32 strcache[64][2];
static int nstr;
static g32 keep_string(uint32_t key, const char *s)
{
	if (!s) return 0;
	pthread_mutex_lock(&lk);
	for (int i = 0; i < nstr; i++) if (strcache[i][0] == key) { pthread_mutex_unlock(&lk); return strcache[i][1]; }
	g32 g = gstrdup(s);
	if (nstr < 64) { strcache[nstr][0] = key; strcache[nstr][1] = g; nstr++; }
	pthread_mutex_unlock(&lk);
	return g;
}
static void t_glGetString(uint32_t *args, struct hres *r) { RET(keep_string(A(0), (const char *)glGetString(A(0)))); }

// ---- mapped buffers ---------------------------------------------------------
// A program writes to a shadow of the buffer below 4 GB. Apple's OpenGL has a
// thread of its own, and asking it anything, a mapping included, waits until
// that thread has caught up. So what a mapping needs to know is remembered here.
// (Sending the data with glBufferSubData instead of mapping is far slower.)
//
// One shadow per buffer object name, kept between maps and freed when the
// buffer is deleted. (Mapping state is per context in GL; the game uses one.)
struct mapping {
	GLuint buf; void *host; g32 shadow; uint32_t cap, size, off;
	int explicit_flush, flushed, write;
	int64_t store;		// the size of its storage, -1: not known
	int told;		// 1: ranges are told, 0: not, -1: not known
	int at_once;		// the game does not want to wait for draws that use it
	int times;		// how often it was mapped
	g32 near, block;	// its own memory at a low address, see below; and the block with that
	uint32_t block_size;
	struct mapping *next;
};
enum { BUCKETS = 4096 };
static struct mapping *maps[BUCKETS];

// what is bound, -1: not known. Only for the one context that uses buffers.
static int64_t bound[4] = { -1, -1, -1, -1 };
static CGLContextObj bound_in;
static int many_contexts;
static g32 *in_reach;			// for the vertices and for the indices: near (see below) of the buffer bound there, or 0

static int64_t *binding_known(GLenum target)
{
	CGLContextObj now = CGLGetCurrentContext();
	if (now != bound_in && !many_contexts) {
		if (bound_in) {
			many_contexts = 1;
			if (in_reach) in_reach[0] = in_reach[1] = 0;
		}
		else bound_in = now;
	}
	if (many_contexts) return NULL;
	switch (target) {
	case GL_ARRAY_BUFFER: return &bound[0];
	case GL_ELEMENT_ARRAY_BUFFER: return &bound[1];
	case GL_PIXEL_PACK_BUFFER: return &bound[2];
	case GL_PIXEL_UNPACK_BUFFER: return &bound[3];
	default: return NULL;
	}
}
// ---- buffers that stay mapped
// Source maps a buffer about 3000 times per frame, tells what it wrote and unmaps it. On a
// Mac whose processor and graphics share their memory, all that says nothing new: what is
// written to a buffer's memory is there when OpenGL draws, mapped or not. So a buffer that is
// mapped often gets a second address below 4 GB for the memory it has, and while that is
// bound, 32-bit code answers all three calls itself (gl_map_stub). New storage
// (glBufferData) has another place, so that begins with a real mapping again.
enum { NEAR_TIMES = 8, NEAR_LEAST = 1 << 16, NEAR_MOST = 64 << 20 };
static uint32_t near_total;
static struct mapping *find_buf(GLuint b);
static void now_bound(GLenum target, GLuint buf)
{
	if (!in_reach || (target != GL_ARRAY_BUFFER && target != GL_ELEMENT_ARRAY_BUFFER)) return;
	const struct mapping *m = buf && !many_contexts ? find_buf(buf) : NULL;
	in_reach[target - GL_ARRAY_BUFFER] = m && m->at_once && !m->host ? m->near : 0;
}
static void far_again(struct mapping *m)
{
	if (!m->near) return;
	for (int i = 0; i < 2; i++) if (in_reach[i] == m->near) in_reach[i] = 0;
	near_total -= m->block_size;
	low_free(m->block);
	m->near = 0;
}
static int stays_mapped(void);
static void come_near(struct mapping *m, void *host)
{
	const uint32_t in_page = (uint32_t)(uintptr_t)host & 0xfff, size = (in_page + (uint32_t)m->store + 0xfff) & ~0xfffu;
	if (m->store < NEAR_LEAST || size > NEAR_MOST - near_total || !stays_mapped()) return;
	const g32 block = low_pages(size, PROT_READ | PROT_WRITE);
	mach_vm_address_t to = block;
	vm_prot_t can, could;
	if (mach_vm_remap(mach_task_self(), &to, size, 0, VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE, mach_task_self(), (mach_vm_address_t)(uintptr_t)host - in_page,
	                  FALSE, &can, &could, VM_INHERIT_NONE) || (can & (VM_PROT_READ | VM_PROT_WRITE)) != (VM_PROT_READ | VM_PROT_WRITE)) {
		low_free(block);
		m->times = INT32_MIN;		// do not try again
		return;
	}
	m->block = block, m->near = (g32)to + in_page, m->block_size = size, near_total += size;
	gfree(m->shadow);
	m->shadow = 0, m->cap = 0;
}
static int pendings;			// occlusion queries, see below
static uint32_t fetched_in;		// the frame of the last fetch
static void fetch_queries(void);
void gl_buffer_bound(GLenum target, GLuint buf)
{
	if (pendings && fetched_in != frames_shown) fetch_queries();	// a frame begins
	int64_t *b = binding_known(target);
	if (b) *b = buf;
	now_bound(target, buf);
}
void gl_buffer_bindings_unknown(void)
{
	for (int i = 0; i < 4; i++) bound[i] = -1;
	if (in_reach) in_reach[0] = in_reach[1] = 0;
}

static GLenum binding_of(GLenum target)
{
	switch (target) {
	case GL_ARRAY_BUFFER: return GL_ARRAY_BUFFER_BINDING;
	case GL_ELEMENT_ARRAY_BUFFER: return GL_ELEMENT_ARRAY_BUFFER_BINDING;
	case GL_PIXEL_PACK_BUFFER: return GL_PIXEL_PACK_BUFFER_BINDING;
	case GL_PIXEL_UNPACK_BUFFER: return GL_PIXEL_UNPACK_BUFFER_BINDING;
	default: die("glMapBuffer: unknown target %#x", target);
	}
}
static struct mapping *find_buf(GLuint b)
{
	for (struct mapping *m = maps[b % BUCKETS]; m; m = m->next) if (m->buf == b) return m;
	return NULL;
}
static struct mapping *mapping_for(GLenum target, int create)
{
	int64_t *known = binding_known(target);
	GLint b = 0;
	if (known && *known >= 0) b = (GLint)*known;
	else {
		glGetIntegerv(binding_of(target), &b);
		if (known) *known = b;
	}
	struct mapping *m = find_buf((GLuint)b);
	if (m || !create) return m;
	m = calloc(1, sizeof *m);
	m->next = maps[(GLuint)b % BUCKETS];
	maps[(GLuint)b % BUCKETS] = m;
	m->buf = (GLuint)b;
	m->store = m->told = -1;
	return m;
}
static void forget_buffers(GLsizei n, const GLuint *names)
{
	for (GLsizei i = 0; i < n; i++) {
		for (int t = 0; t < 4; t++) if (bound[t] == names[i]) bound[t] = 0;
		for (struct mapping **p = &maps[names[i] % BUCKETS]; *p; p = &(*p)->next) {
			struct mapping *m = *p;
			if (m->buf != names[i]) continue;
			*p = m->next;
			far_again(m);
			gfree(m->shadow);
			free(m);
			break;
		}
	}
}
static void t_glDeleteBuffers(uint32_t *args, struct hres *r)
{
	(void)r;
	forget_buffers((GLsizei)A(0), G2H(A(1)));
	glDeleteBuffers((GLsizei)A(0), G2H(A(1)));
}
static void t_glDeleteBuffersARB(uint32_t *args, struct hres *r)
{
	(void)r;
	forget_buffers((GLsizei)A(0), G2H(A(1)));
	glDeleteBuffersARB((GLsizei)A(0), G2H(A(1)));
}
// Making a name waits for OpenGL's own thread, a stall when a game makes buffers or
// occlusion queries while it draws. Names are free, so many are made at once and
// handed out. The first queries are made with the first buffers, before play.
static GLuint queries[1024];
static int queries_left;
static void more_queries(void) { glGenQueries(1024, queries); queries_left = 1024; }
static void t_glGenBuffers(uint32_t *args, struct hres *r)
{
	(void)r;
	static GLuint ready[1024];
	static int left;
	int n = (int)A(0);
	GLuint *names = G2H(A(1));
	if (n < 0 || n > 64 || !binding_known(GL_ARRAY_BUFFER)) { glGenBuffers(n, names); return; }
	for (int i = 0; i < n; i++) {
		if (!left) {
			glGenBuffers(1024, ready);
			left = 1024;
			if (!queries_left) more_queries();
		}
		names[i] = ready[1024 - left--];
	}
}
static void t_glGenQueries(uint32_t *args, struct hres *r)
{
	(void)r;
	int n = (int)A(0);
	GLuint *names = G2H(A(1));
	if (n < 0 || n > 64 || !binding_known(GL_ARRAY_BUFFER)) { glGenQueries(n, names); return; }
	for (int i = 0; i < n; i++) {
		if (!queries_left) more_queries();
		names[i] = queries[1024 - queries_left--];
	}
}
// ---- occlusion queries: how many pixels of this were visible? -------------------
// Source asks OpenGL for the answers of the last three frames, for every light with
// a glow, all through the frame. Every such question first waits until OpenGL's own
// thread has caught up, a third of the drawing thread's time and up to 17 ms at
// once. So all answers are fetched together at the start of a frame, when that thread
// has little to do, for the queries of the frame before last and older. Until then
// the game hears "not ready yet", which it expects: it goes on with the last count.
enum { QUERY_MAX = 1 << 16, PENDING_MAX = 4096, PATIENCE = 32 };
static struct { uint8_t state; uint8_t asked; uint32_t frame; GLuint count; } query[QUERY_MAX];
enum { UNKNOWN, PENDING, READY };
static GLuint pending[PENDING_MAX];		// in the order they were drawn
static GLuint drawing_query;

static void fetch_queries(void)
{
	int kept = 0, old = 0;
	GLint is = 0;
	fetched_in = frames_shown;
	while (old < pendings && frames_shown - query[pending[old]].frame >= 2) old++;
	// when the last of them is ready, so are those before it
	if (old) glGetQueryObjectivARB(pending[old - 1], GL_QUERY_RESULT_AVAILABLE_ARB, &is);
	for (int all = is, i = 0; i < old; i++) {
		if (!all) glGetQueryObjectivARB(pending[i], GL_QUERY_RESULT_AVAILABLE_ARB, &is);
		if (!is) { old = i; break; }
		glGetQueryObjectuivARB(pending[i], GL_QUERY_RESULT_ARB, &query[pending[i]].count);
		query[pending[i]].state = READY;
	}
	for (int i = old; i < pendings; i++) pending[kept++] = pending[i];
	pendings = kept;
}
static void forget_query(GLuint q)
{
	if (q >= QUERY_MAX || !query[q].state) return;
	if (query[q].state == PENDING)
		for (int i = 0; i < pendings; i++)
			if (pending[i] == q) { memmove(pending + i, pending + i + 1, (size_t)(--pendings - i) * sizeof *pending); break; }
	query[q].state = UNKNOWN;
}
static void t_glBeginQuery(uint32_t *args, struct hres *r)
{
	(void)r;
	drawing_query = A(0) == GL_SAMPLES_PASSED ? A(1) : 0;
	forget_query(A(1));
	glBeginQueryARB(A(0), A(1));
}
static void t_glEndQuery(uint32_t *args, struct hres *r)
{
	(void)r;
	GLuint q = drawing_query;
	glEndQueryARB(A(0));
	drawing_query = 0;
	if (A(0) != GL_SAMPLES_PASSED || !q || q >= QUERY_MAX || pendings == PENDING_MAX || !binding_known(GL_ARRAY_BUFFER)) return;
	query[q].state = PENDING;
	query[q].asked = 0;
	query[q].frame = frames_shown;
	pending[pendings++] = q;
}
static void t_glDeleteQueries(uint32_t *args, struct hres *r)
{
	(void)r;
	for (int i = 0; i < (int)A(0); i++) forget_query(((GLuint *)G2H(A(1)))[i]);
	glDeleteQueriesARB((GLsizei)A(0), G2H(A(1)));
}
// 1: answered here
static int query_answer(GLuint q, GLenum what, uint32_t *to)
{
	if (q >= QUERY_MAX || !query[q].state || !binding_known(GL_ARRAY_BUFFER)) return 0;
	if (what == GL_QUERY_RESULT_AVAILABLE_ARB) {
		if (query[q].state == PENDING && fetched_in != frames_shown) fetch_queries();
		// a program that waits in a loop gets OpenGL's own answer
		if (query[q].state == PENDING && ++query[q].asked > PATIENCE) { forget_query(q); return 0; }
		*to = query[q].state == READY;
		return 1;
	}
	if (what != GL_QUERY_RESULT_ARB || query[q].state != READY) return 0;
	*to = query[q].count;
	return 1;
}
static void t_glGetQueryObjectiv(uint32_t *args, struct hres *r)
{
	(void)r;
	if (!query_answer(A(0), A(1), G2H(A(2)))) glGetQueryObjectivARB(A(0), A(1), G2H(A(2)));
}
static void t_glGetQueryObjectuiv(uint32_t *args, struct hres *r)
{
	(void)r;
	if (!query_answer(A(0), A(1), G2H(A(2)))) glGetQueryObjectuivARB(A(0), A(1), G2H(A(2)));
}
static g32 shadow_map(GLenum target, void *host, uint32_t off, uint32_t size, int read, int write, int explicit_flush)
{
	if (!host) return 0;
	struct mapping *m = mapping_for(target, 1);
	if (m->cap < size) {
		gfree(m->shadow);
		m->cap = size;
		m->shadow = gmalloc(size ? size : 16);
	}
	m->host = host;
	m->size = size;
	m->off = off;
	m->write = write;
	m->explicit_flush = explicit_flush;
	m->flushed = 0;
	if (read) memcpy(G2H(m->shadow), host, size);
	return m->shadow;
}
static int one_of_ours(GLenum t)
{
	return t == GL_ARRAY_BUFFER || t == GL_ELEMENT_ARRAY_BUFFER || t == GL_PIXEL_PACK_BUFFER || t == GL_PIXEL_UNPACK_BUFFER;
}
static void forget_state(void)		// something changed a buffer, no telling which
{
	for (int i = 0; i < BUCKETS; i++) for (struct mapping *m = maps[i]; m; m = m->next) m->store = m->told = -1;
}
static void t_glBufferData(uint32_t *args, struct hres *r)
{
	(void)r;
	struct mapping *m = one_of_ours(A(0)) ? mapping_for(A(0), 1) : NULL;
	if (m) far_again(m);
	glBufferData(A(0), (GLsizeiptr)A(1), A(2) ? G2H(A(2)) : NULL, A(3));
	if (m) m->store = A(1);
	else forget_state();
}
static void t_glBufferSubData(uint32_t *args, struct hres *r)
{
	(void)r;
	struct mapping *m = one_of_ours(A(0)) ? mapping_for(A(0), 1) : NULL;
	if (m) far_again(m), m->times = INT32_MIN;	// OpenGL's thread would copy this after what comes later
	glBufferSubData(A(0), (GLintptr)A(1), (GLsizeiptr)A(2), G2H(A(3)));
}
static void t_glBufferParameteriAPPLE(uint32_t *args, struct hres *r)
{
	(void)r;
	glBufferParameteriAPPLE(A(0), A(1), (GLint)A(2));
	if (!one_of_ours(A(0))) { forget_state(); return; }
	struct mapping *m = mapping_for(A(0), 1);
	if (A(1) == GL_BUFFER_FLUSHING_UNMAP_APPLE) m->told = !A(2);
	if (A(1) == GL_BUFFER_SERIALIZED_MODIFY_APPLE) m->at_once = !A(2);
	now_bound(A(0), m->buf);
}
static void t_glMapBuffer(uint32_t *args, struct hres *r)
{
	struct mapping *m = mapping_for(A(0), 1);
	int ask = many_contexts || !m->buf;
	if (ask || m->store < 0) {
		GLint size = 0;
		glGetBufferParameteriv(A(0), GL_BUFFER_SIZE, &size);
		m->store = size;
	}
	if (ask || m->told < 0) {
		GLint automatic = GL_TRUE;
		glGetBufferParameteriv(A(0), GL_BUFFER_FLUSHING_UNMAP_APPLE, &automatic);
		m->told = !automatic;
	}
	void *h = glMapBuffer(A(0), A(1));
	if (m->times >= 0 && m->times < NEAR_TIMES) m->times++;
	if (m->near) {			// the game reads it, or wants to wait for the draws
		m->host = h;
		if (in_reach && A(0) - GL_ARRAY_BUFFER < 2) in_reach[A(0) - GL_ARRAY_BUFFER] = 0;
		RET(h ? m->near : 0);
		return;
	}
	RET(shadow_map(A(0), h, 0, (uint32_t)m->store, A(1) != GL_WRITE_ONLY, A(1) != GL_READ_ONLY, m->told));
}
static void t_glFlushMappedBufferRangeAPPLE(uint32_t *args, struct hres *r)
{
	(void)r;
	struct mapping *m = mapping_for(A(0), 0);
	if (!m || !m->host) return;
	if (!m->near) memcpy((char *)m->host + A(1), (char *)G2H(m->shadow) + A(1), A(2));
	m->flushed = 1;
	glFlushMappedBufferRangeAPPLE(A(0), (GLintptr)A(1), (GLsizeiptr)A(2));
}
static void t_glUnmapBuffer(uint32_t *args, struct hres *r)
{
	struct mapping *m = mapping_for(A(0), 0);
	if (m && m->host && !m->near && m->write && !(m->explicit_flush && m->flushed))
		memcpy(m->host, G2H(m->shadow), m->size);
	if (m && m->host && !m->near && m->times == NEAR_TIMES && m->told == 1 && m->at_once && in_reach && A(0) - GL_ARRAY_BUFFER < 2 && !many_contexts)
		come_near(m, m->host);
	if (m) m->host = NULL;
	RET(glUnmapBuffer(A(0)));
	if (m) now_bound(A(0), m->buf);
}
// 32-bit code for the three calls, which goes to the host when the buffer bound is not near
g32 gl_map_stub(const char *name, g32 host)
{
	const int map = !strcmp(name, "_glMapBuffer") || !strcmp(name, "_glMapBufferARB"), unmap = !strcmp(name, "_glUnmapBuffer") || !strcmp(name, "_glUnmapBufferARB");
	if (playing_goldsrc || (!map && !unmap && strcmp(name, "_glFlushMappedBufferRangeAPPLE"))) return 0;
	static g32 page, used;
	if (!page) page = low_pages(4096, PROT_READ | PROT_WRITE | PROT_EXEC), in_reach = G2H(low_pages(4096, PROT_READ | PROT_WRITE));
	const g32 at = page + used, table = H2G(in_reach);
	uint8_t *const start = G2H(at), *p = start, *to_host[3] = { NULL };
#define PUT(...) do { const uint8_t b[] = { __VA_ARGS__ }; memcpy(p, b, sizeof b); p += sizeof b; } while (0)
#define IMM(x) do { const uint32_t v = (x); memcpy(p, &v, 4); p += 4; } while (0)
	PUT(0x8b, 0x44, 0x24, 4, 0x2d); IMM(GL_ARRAY_BUFFER);		// mov 4(%esp), %eax; sub $GL_ARRAY_BUFFER, %eax
	PUT(0x83, 0xf8, 1, 0x77, 0); to_host[0] = p;			// cmp $1, %eax; ja host
	if (map) {
		PUT(0x81, 0x7c, 0x24, 8); IMM(GL_WRITE_ONLY);		// cmpl $GL_WRITE_ONLY, 8(%esp); jne host
		PUT(0x75, 0); to_host[1] = p;
	}
	PUT(0x8b, 0x04, 0x85); IMM(table);				// mov in_reach(,%eax,4), %eax
	PUT(0x85, 0xc0, 0x74, 0); to_host[2] = p;			// test %eax, %eax; jz host
	if (unmap) { PUT(0xb8); IMM(GL_TRUE); }
	PUT(0xc3);							// ret
	for (int i = 0; i < 3; i++) if (to_host[i]) to_host[i][-1] = (uint8_t)(p - to_host[i]);
	PUT(0xe9); IMM(host - (at + (g32)(p - start) + 4));		// jmp host
#undef PUT
#undef IMM
	used += 64;
	return at;
}
// Is all this so with this OpenGL? In a context of its own: draws small squares from memory
// that is written after its buffer was unmapped, in several formats, and looks at each.
static int near_test(void)
{
	enum { SIDE = 128, SQUARES = 256, SIZE = 1 << 18 };
	static uint32_t seen[SIDE * SIDE], want[SQUARES];
	GLuint texture, frame, b[2];
	uint8_t *mem[2];
	int good = 1, at[2] = { 0, 0 };
	glGenTextures(1, &texture);
	glBindTexture(GL_TEXTURE_2D, texture);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, SIDE, SIDE, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
	glGenFramebuffersEXT(1, &frame);
	glBindFramebufferEXT(GL_FRAMEBUFFER_EXT, frame);
	glFramebufferTexture2DEXT(GL_FRAMEBUFFER_EXT, GL_COLOR_ATTACHMENT0_EXT, GL_TEXTURE_2D, texture, 0);
	if (glCheckFramebufferStatusEXT(GL_FRAMEBUFFER_EXT) != GL_FRAMEBUFFER_COMPLETE_EXT) return 0;
	glViewport(0, 0, SIDE, SIDE);
	glMatrixMode(GL_PROJECTION);
	glOrtho(0, SIDE, 0, SIDE, -1, 1);
	glGenBuffers(2, b);
	for (int i = 0; i < 2; i++) {
		const GLenum t = i ? GL_ELEMENT_ARRAY_BUFFER : GL_ARRAY_BUFFER;
		glBindBuffer(t, b[i]);
		glBufferParameteriAPPLE(t, GL_BUFFER_SERIALIZED_MODIFY_APPLE, 0);
		glBufferParameteriAPPLE(t, GL_BUFFER_FLUSHING_UNMAP_APPLE, 0);
		glBufferData(t, SIZE, NULL, GL_DYNAMIC_DRAW);
		if (!(mem[i] = glMapBuffer(t, GL_WRITE_ONLY))) return 0;
		glUnmapBuffer(t);
	}
	glEnableClientState(GL_VERTEX_ARRAY);
	glEnableClientState(GL_COLOR_ARRAY);
	uint32_t seed = 1;
	for (int round = 0; round < 6 && good; round++) {
		const int shorts = round & 1, stride = round % 3 * 4 + 12 + (round == 5 ? 2 : 0);
		for (int k = 0; k < SQUARES; k++) {
			const int x = k % 16 * 8, y = k / 16 * 8, first = k % 2;		// an odd number of indices before every other one
			uint16_t *index = (uint16_t *)(mem[1] + at[1]) + first;
			want[k] = (seed = seed * 1103515245 + 12345) | 0xff000000;
			for (int c = 0; c < 4; c++) {
				uint8_t *v = mem[0] + at[0] + c * stride;
				const float f[2] = { (float)(x + (c == 1 || c == 2) * 8), (float)(y + (c > 1) * 8) };
				const int16_t s[2] = { (int16_t)f[0], (int16_t)f[1] };
				memcpy(v, shorts ? (const void *)s : f, shorts ? sizeof s : sizeof f);
				memcpy(v + 8, &want[k], 4);
			}
			memcpy(index, (const uint16_t[]){ 0, 1, 2, 0, 2, 3 }, 12);
			glVertexPointer(2, shorts ? GL_SHORT : GL_FLOAT, stride, (void *)(uintptr_t)at[0]);
			glColorPointer(4, GL_UNSIGNED_BYTE, stride, (void *)(uintptr_t)(at[0] + 8));
			glDrawRangeElements(GL_TRIANGLES, 0, 3, 6, GL_UNSIGNED_SHORT, (void *)(uintptr_t)(at[1] + 2 * first));
			at[0] += 4 * stride, at[1] += 16;
		}
		glReadPixels(0, 0, SIDE, SIDE, GL_RGBA, GL_UNSIGNED_BYTE, seen);
		for (int k = 0; k < SQUARES; k++) if (seen[(k / 16 * 8 + 4) * SIDE + k % 16 * 8 + 4] != want[k]) good = 0;
	}
	return good && !glGetError();
}
static int stays_mapped(void)
{
	static int known = -1;
	if (known >= 0) return known;
	known = 0;
	CGLContextObj games = CGLGetCurrentContext(), own;
	if (!games || CGLCreateContext(CGLGetPixelFormat(games), NULL, &own)) return 0;
	GLint threaded = 0;
	CGLIsEnabled(games, kCGLCEMPEngine, &threaded);
	if (threaded) CGLEnable(own, kCGLCEMPEngine);
	CGLSetCurrentContext(own);
	known = near_test();
	CGLSetCurrentContext(games);
	CGLDestroyContext(own);
	fprintf(stderr, "[mac32] OpenGL's buffers %s\n", known ? "stay mapped" : "are mapped each time");
	return known;
}
static void t_glGetBufferPointerv(uint32_t *args, struct hres *r)
{
	(void)r;
	struct mapping *m = mapping_for(A(0), 0);
	*(g32 *)G2H(A(2)) = m && m->host ? m->shadow : 0;
}
static void t_glBindVertexArrayAPPLE(uint32_t *args, struct hres *r)
{
	(void)r;
	glBindVertexArrayAPPLE(A(0));
	bound[1] = -1;		// the element buffer belongs to the arrays
}

static struct hfn gls[] = {
	// GLU (still in OpenGL.framework): numbers and pointers to plain arrays
	G("_gluBuild1DMipmaps", gluBuild1DMipmaps, "i:uiiuup"),
	G("_gluBuild2DMipmaps", gluBuild2DMipmaps, "i:uiiiuup"),
	G("_gluScaleImage", gluScaleImage, "i:uiiupiiup"),
	G("_gluLookAt", gluLookAt, "v:ddddddddd"),
	G("_gluOrtho2D", gluOrtho2D, "v:dddd"), G("_gluPerspective", gluPerspective, "v:dddd"),
	G("_gluProject", gluProject, "i:dddpppppp"), G("_gluUnProject", gluUnProject, "i:dddpppppp"),
	G("_gluPickMatrix", gluPickMatrix, "v:ddddp"),
	G("_gluErrorString", gluErrorString, "S:u"), G("_gluGetString", gluGetString, "S:u"),
	R("_glShaderSource", t_glShaderSource), R("_glShaderSourceARB", t_glShaderSourceARB),
	R("_glCompileShaderARB", t_glCompileShaderARB), R("_glAttachObjectARB", t_glAttachObjectARB),
	R("_glDeleteObjectARB", t_glDeleteObjectARB), R("_glGetObjectParameterivARB", t_glGetObjectParameterivARB),
	R("_glMultiDrawElements", t_glMultiDrawElements), R("_glMultiDrawElementsEXT", t_glMultiDrawElements),
	R("_glTransformFeedbackVaryingsEXT", t_glTransformFeedbackVaryingsEXT),
	R("_glGetAttachedObjectsARB", t_glGetAttachedObjectsARB),
	R("_glGetPointerv", t_glGetPointerv), R("_glGetPointervEXT", t_glGetPointerv),
	R("_glGetVertexAttribPointerv", t_glGetVertexAttribPointerv),
	R("_glGetVertexAttribPointervARB", t_glGetVertexAttribPointerv),
	R("_glGetString", t_glGetString),
	R("_glMapBuffer", t_glMapBuffer), R("_glMapBufferARB", t_glMapBuffer),
	R("_glFlushMappedBufferRangeAPPLE", t_glFlushMappedBufferRangeAPPLE),
	R("_glBufferSubData", t_glBufferSubData), R("_glBufferSubDataARB", t_glBufferSubData),
	R("_glBufferData", t_glBufferData), R("_glBufferDataARB", t_glBufferData),
	R("_glBufferParameteriAPPLE", t_glBufferParameteriAPPLE), R("_glBindVertexArrayAPPLE", t_glBindVertexArrayAPPLE),
	R("_glUnmapBuffer", t_glUnmapBuffer), R("_glUnmapBufferARB", t_glUnmapBuffer),
	R("_glGenBuffers", t_glGenBuffers), R("_glGenBuffersARB", t_glGenBuffers),
	R("_glGenQueries", t_glGenQueries), R("_glGenQueriesARB", t_glGenQueries),
	R("_glBeginQuery", t_glBeginQuery), R("_glBeginQueryARB", t_glBeginQuery),
	R("_glEndQuery", t_glEndQuery), R("_glEndQueryARB", t_glEndQuery),
	R("_glDeleteQueries", t_glDeleteQueries), R("_glDeleteQueriesARB", t_glDeleteQueries),
	R("_glGetQueryObjectiv", t_glGetQueryObjectiv), R("_glGetQueryObjectivARB", t_glGetQueryObjectiv),
	R("_glGetQueryObjectuiv", t_glGetQueryObjectuiv), R("_glGetQueryObjectuivARB", t_glGetQueryObjectuiv),
	R("_glDeleteBuffers", t_glDeleteBuffers), R("_glDeleteBuffersARB", t_glDeleteBuffersARB),
	R("_glGetBufferPointerv", t_glGetBufferPointerv), R("_glGetBufferPointervARB", t_glGetBufferPointerv),
};

void thunks_gl_gen_init(void);
void thunks_gl_upload_init(void);
void thunks_gl_init(void) { thunks_gl_upload_init(); REGISTER(gls); thunks_gl_gen_init(); }
