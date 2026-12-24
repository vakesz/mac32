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
	struct mapping *next;
};
enum { BUCKETS = 4096 };
static struct mapping *maps[BUCKETS];

// what is bound, -1: not known. Only for the one context that uses buffers.
static int64_t bound[4] = { -1, -1, -1, -1 };
static CGLContextObj bound_in;
static int many_contexts;

static int64_t *binding_known(GLenum target)
{
	CGLContextObj now = CGLGetCurrentContext();
	if (now != bound_in && !many_contexts) {
		if (bound_in) many_contexts = 1;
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
static int pendings;			// occlusion queries, see below
static uint32_t fetched_in;		// the frame of the last fetch
static void fetch_queries(void);
void gl_buffer_bound(GLenum target, GLuint buf)
{
	if (pendings && fetched_in != frames_shown) fetch_queries();	// a frame begins
	int64_t *b = binding_known(target);
	if (b) *b = buf;
}
void gl_buffer_bindings_unknown(void) { for (int i = 0; i < 4; i++) bound[i] = -1; }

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
	glBufferData(A(0), (GLsizeiptr)A(1), A(2) ? G2H(A(2)) : NULL, A(3));
	if (one_of_ours(A(0))) mapping_for(A(0), 1)->store = A(1);
	else forget_state();
}
static void t_glBufferParameteriAPPLE(uint32_t *args, struct hres *r)
{
	(void)r;
	glBufferParameteriAPPLE(A(0), A(1), (GLint)A(2));
	if (!one_of_ours(A(0))) forget_state();
	else if (A(1) == GL_BUFFER_FLUSHING_UNMAP_APPLE) mapping_for(A(0), 1)->told = !A(2);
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
	RET(shadow_map(A(0), h, 0, (uint32_t)m->store, A(1) != GL_WRITE_ONLY, A(1) != GL_READ_ONLY, m->told));
}
static void t_glFlushMappedBufferRangeAPPLE(uint32_t *args, struct hres *r)
{
	(void)r;
	struct mapping *m = mapping_for(A(0), 0);
	if (!m || !m->host) return;
	memcpy((char *)m->host + A(1), (char *)G2H(m->shadow) + A(1), A(2));
	m->flushed = 1;
	glFlushMappedBufferRangeAPPLE(A(0), (GLintptr)A(1), (GLsizeiptr)A(2));
}
static void t_glUnmapBuffer(uint32_t *args, struct hres *r)
{
	struct mapping *m = mapping_for(A(0), 0);
	if (m && m->host && m->write && !(m->explicit_flush && m->flushed))
		memcpy(m->host, G2H(m->shadow), m->size);
	if (m) m->host = NULL;
	RET(glUnmapBuffer(A(0)));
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
