// Opt-in immediate-mode/state command recording in guest code. Hot stubs stay
// in i386 mode; calls we do not record flush the queue through the normal bridge.
#include "thunks.h"
#include "gl_lightmaps.h"
#include <OpenGL/OpenGL.h>
#include <OpenGL/CGLContext.h>
#include <OpenGL/gl.h>
#include <OpenGL/glext.h>
#include <pthread.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <math.h>
#include <sys/mman.h>
#include <stdatomic.h>
#include <time.h>

enum { CAPACITY = 65536, CORNERS = 65536, WALL_CORNERS = 64 };
struct command { uint32_t op, a[4]; };
struct recorder {
	_Atomic uint32_t active;
	g32 stack_lo, stack_hi, write;
	struct command commands[CAPACITY];
	g32 corner;			// where the next wall corner goes
	float corners[CORNERS][7];	// x y z, texture s t, lightmap s t
};
static struct recorder *rec;
static int have_owner, compiling_list, compiling_executes;
static CGLContextObj context;
static g32 rec_base;

_Static_assert(offsetof(struct recorder, active) == 0 &&
               offsetof(struct recorder, stack_lo) == 4 &&
               offsetof(struct recorder, stack_hi) == 8 &&
               offsetof(struct recorder, write) == 12 &&
               sizeof(struct command) == 20,
               "queue guest layout");

enum {
	OP_VERTEX3F, OP_VERTEX3FV, OP_TEXCOORD2F, OP_TEXCOORD2FV,
	OP_MULTITEXCOORD2FARB, OP_MULTITEXCOORD2F,
	OP_COLOR4F, OP_COLOR4FV, OP_COLOR3F, OP_COLOR3FV,
	OP_NORMAL3F, OP_NORMAL3FV, OP_VERTEX2F, OP_VERTEX2FV,
	OP_COLOR4UB, OP_COLOR4UBV, OP_COLOR3UBV,
	OP_BEGIN, OP_END, OP_ENABLE, OP_DISABLE, OP_ENABLE_CLIENT_STATE, OP_DISABLE_CLIENT_STATE,
	OP_BIND_TEXTURE, OP_ACTIVE_TEXTURE_ARB, OP_ACTIVE_TEXTURE, OP_TEX_ENVF, OP_TEX_ENVI,
	OP_MATRIX_MODE, OP_LOAD_IDENTITY, OP_PUSH_MATRIX, OP_POP_MATRIX,
	OP_TRANSLATEF, OP_ROTATEF, OP_SCALEF,
	OP_DEPTH_MASK, OP_COLOR_MASK, OP_ALPHA_FUNC, OP_BLEND_FUNC,
	OP_DEPTH_FUNC, OP_CULL_FACE, OP_FRONT_FACE, OP_POLYGON_MODE,
	OP_SHADE_MODEL, OP_HINT, OP_LINE_WIDTH, OP_POINT_SIZE, OP_POLYGON_OFFSET,
	OP_TEX_PARAMETERI, OP_TEX_PARAMETERF, OP_FOGF, OP_FOGI,
	OP_VERTEX_POINTER, OP_TEXCOORD_POINTER,
	OP_VIEWPORT, OP_DEPTH_RANGE, OP_ORTHO,
	NOPS
};
struct operation { const char *name; uint8_t words, vector, bytes; };
static const struct operation ops[NOPS] = {
	[OP_VERTEX3F]={"_glVertex3f",3,0,0}, [OP_VERTEX3FV]={"_glVertex3fv",3,1,0},
	[OP_TEXCOORD2F]={"_glTexCoord2f",2,0,0}, [OP_TEXCOORD2FV]={"_glTexCoord2fv",2,1,0},
	[OP_MULTITEXCOORD2FARB]={"_glMultiTexCoord2fARB",3,0,0}, [OP_MULTITEXCOORD2F]={"_glMultiTexCoord2f",3,0,0},
	[OP_COLOR4F]={"_glColor4f",4,0,0}, [OP_COLOR4FV]={"_glColor4fv",4,1,0},
	[OP_COLOR3F]={"_glColor3f",3,0,0}, [OP_COLOR3FV]={"_glColor3fv",3,1,0},
	[OP_NORMAL3F]={"_glNormal3f",3,0,0}, [OP_NORMAL3FV]={"_glNormal3fv",3,1,0},
	[OP_VERTEX2F]={"_glVertex2f",2,0,0}, [OP_VERTEX2FV]={"_glVertex2fv",2,1,0},
	[OP_COLOR4UB]={"_glColor4ub",4,0,0}, [OP_COLOR4UBV]={"_glColor4ubv",1,1,0},
	[OP_COLOR3UBV]={"_glColor3ubv",0,1,3},
	[OP_BEGIN]={"_glBegin",1,0,0}, [OP_END]={"_glEnd",0,0,0},
	[OP_ENABLE]={"_glEnable",1,0,0}, [OP_DISABLE]={"_glDisable",1,0,0},
	[OP_ENABLE_CLIENT_STATE]={"_glEnableClientState",1,0,0}, [OP_DISABLE_CLIENT_STATE]={"_glDisableClientState",1,0,0},
	[OP_BIND_TEXTURE]={"_glBindTexture",2,0,0}, [OP_ACTIVE_TEXTURE_ARB]={"_glActiveTextureARB",1,0,0},
	[OP_ACTIVE_TEXTURE]={"_glActiveTexture",1,0,0}, [OP_TEX_ENVF]={"_glTexEnvf",3,0,0}, [OP_TEX_ENVI]={"_glTexEnvi",3,0,0},
	[OP_MATRIX_MODE]={"_glMatrixMode",1,0,0}, [OP_LOAD_IDENTITY]={"_glLoadIdentity",0,0,0},
	[OP_PUSH_MATRIX]={"_glPushMatrix",0,0,0}, [OP_POP_MATRIX]={"_glPopMatrix",0,0,0},
	[OP_TRANSLATEF]={"_glTranslatef",3,0,0}, [OP_ROTATEF]={"_glRotatef",4,0,0}, [OP_SCALEF]={"_glScalef",3,0,0},
	[OP_DEPTH_MASK]={"_glDepthMask",1,0,0}, [OP_COLOR_MASK]={"_glColorMask",4,0,0},
	[OP_ALPHA_FUNC]={"_glAlphaFunc",2,0,0}, [OP_BLEND_FUNC]={"_glBlendFunc",2,0,0},
	[OP_DEPTH_FUNC]={"_glDepthFunc",1,0,0}, [OP_CULL_FACE]={"_glCullFace",1,0,0},
	[OP_FRONT_FACE]={"_glFrontFace",1,0,0}, [OP_POLYGON_MODE]={"_glPolygonMode",2,0,0},
	[OP_SHADE_MODEL]={"_glShadeModel",1,0,0}, [OP_HINT]={"_glHint",2,0,0},
	[OP_LINE_WIDTH]={"_glLineWidth",1,0,0}, [OP_POINT_SIZE]={"_glPointSize",1,0,0},
	[OP_POLYGON_OFFSET]={"_glPolygonOffset",2,0,0}, [OP_TEX_PARAMETERI]={"_glTexParameteri",3,0,0},
	[OP_TEX_PARAMETERF]={"_glTexParameterf",3,0,0}, [OP_FOGF]={"_glFogf",2,0,0}, [OP_FOGI]={"_glFogi",2,0,0},
	[OP_VERTEX_POINTER]={"_glVertexPointer",4,0,0}, [OP_TEXCOORD_POINTER]={"_glTexCoordPointer",4,0,0},
	[OP_VIEWPORT]={"_glViewport",4,0,0}, [OP_DEPTH_RANGE]={"_glDepthRange",4,0,0}, [OP_ORTHO]={"_glOrtho",12,0,0},
};

// Last query answers, maintained from host calls and replayed commands.
// Matrix stacks are shadowed so repeated engine queries avoid GL round-trips.
static int fog_valid, fog_value;
static CGLContextObj cache_context;
static float fbits(uint32_t v) { float f; memcpy(&f,&v,4); return f; }
static double dbits(uint32_t lo,uint32_t hi) { uint64_t u=(uint64_t)lo|(uint64_t)hi<<32; double d; memcpy(&d,&u,8); return d; }
static void invalidate_fog(void) { fog_valid=0; }

// Client-side shadow of the modelview and projection matrix stacks. Each
// stack entry is valid only after a host query snapshots it or a load/identity
// sets it exactly; every supported update is mirrored while it is valid.
#define MAT_DEPTH 64
struct matstack { float m[MAT_DEPTH][16]; uint8_t valid[MAT_DEPTH]; int top; };
static struct matstack mvstack, pjstack;
static GLenum matrix_mode;
static void mat_reset(void)
{
	memset(&mvstack,0,sizeof mvstack);
	memset(&pjstack,0,sizeof pjstack);
	matrix_mode=0;
}
// The cached answers describe one context; start over when another is used.
static void cache_use(CGLContextObj current)
{
	if(current!=cache_context) { cache_context=current; invalidate_fog(); mat_reset(); }
}
static void mat_invalidate_all(void)
{
	memset(mvstack.valid,0,sizeof mvstack.valid);
	memset(pjstack.valid,0,sizeof pjstack.valid);
}
static struct matstack *mat_active(void)
{
	if(matrix_mode==GL_MODELVIEW)return &mvstack;
	if(matrix_mode==GL_PROJECTION)return &pjstack;
	return NULL;
}
static void mat_invalidate_active(void)
{
	if(!matrix_mode) { mvstack.valid[mvstack.top]=0; pjstack.valid[pjstack.top]=0; return; }
	struct matstack *s=mat_active();
	if(s)s->valid[s->top]=0;
}
static void mat_identity(void)
{
	struct matstack *s=mat_active();
	if(!s) { mat_invalidate_active(); return; }
	float *m=s->m[s->top]; memset(m,0,16*sizeof(float));
	m[0]=m[5]=m[10]=m[15]=1;
	s->valid[s->top]=1;
}
static void mat_load(const float *v)
{
	struct matstack *s=mat_active();
	if(!s) { mat_invalidate_active(); return; }
	memcpy(s->m[s->top],v,16*sizeof(float));
	s->valid[s->top]=1;
}
static void mat_mul(const float *b)
{
	struct matstack *s=mat_active();
	if(!s) { mat_invalidate_active(); return; }
	if(!s->valid[s->top])return;
	const float *a=s->m[s->top]; float out[16];
	for(int c=0;c<4;c++)for(int r=0;r<4;r++) {
		double v=0;
		for(int k=0;k<4;k++)v+=(double)a[k*4+r]*(double)b[c*4+k];
		out[c*4+r]=(float)v;
	}
	memcpy(s->m[s->top],out,16*sizeof(float));
}
static void mat_translate(float x,float y,float z)
{
	struct matstack *s=mat_active();
	if(!s) { mat_invalidate_active(); return; }
	if(!s->valid[s->top])return;
	float *m=s->m[s->top]; float c[4];
	for(int r=0;r<4;r++)c[r]=m[12+r]+x*m[r]+y*m[4+r]+z*m[8+r];
	memcpy(m+12,c,4*sizeof(float));
}
static void mat_scale(float x,float y,float z)
{
	struct matstack *s=mat_active();
	if(!s) { mat_invalidate_active(); return; }
	if(!s->valid[s->top])return;
	float *m=s->m[s->top];
	for(int r=0;r<4;r++) { m[r]*=x; m[4+r]*=y; m[8+r]*=z; }
}
static void mat_rotate(float angle,float x,float y,float z)
{
	struct matstack *s=mat_active();
	if(!s) { mat_invalidate_active(); return; }
	if(!s->valid[s->top])return;
	double a=angle*3.14159265358979323846/180.0;
	if(x==0 && y==0) {
		if(z==0)return;
		double c=cos(a),sn=z>0?sin(a):-sin(a);
		float *m=s->m[s->top];
		for(int r=0;r<4;r++) {
			double m0=m[r],m4=m[4+r];
			m[r]=(float)(m0*c+m4*sn);
			m[4+r]=(float)(m4*c-m0*sn);
		}
		return;
	}
	if(y==0 && z==0) {
		double c=cos(a),sn=x>0?sin(a):-sin(a);
		float *m=s->m[s->top];
		for(int r=0;r<4;r++) {
			double m4=m[4+r],m8=m[8+r];
			m[4+r]=(float)(m4*c+m8*sn);
			m[8+r]=(float)(m8*c-m4*sn);
		}
		return;
	}
	if(x==0 && z==0) {
		double c=cos(a),sn=y>0?sin(a):-sin(a);
		float *m=s->m[s->top];
		for(int r=0;r<4;r++) {
			double m0=m[r],m8=m[8+r];
			m[r]=(float)(m0*c-m8*sn);
			m[8+r]=(float)(m8*c+m0*sn);
		}
		return;
	}
	double l=sqrt((double)x*x+(double)y*y+(double)z*z);
	if(l==0)return;
	double cx=x/l,cy=y/l,cz=z/l;
	double c=cos(a),sn=sin(a),t=1.0-c;
	float r[16]={0};
	r[0]=(float)(cx*cx*t+c); r[1]=(float)(cy*cx*t+cz*sn); r[2]=(float)(cz*cx*t-cy*sn);
	r[4]=(float)(cx*cy*t-cz*sn); r[5]=(float)(cy*cy*t+c); r[6]=(float)(cz*cy*t+cx*sn);
	r[8]=(float)(cx*cz*t+cy*sn); r[9]=(float)(cy*cz*t-cx*sn); r[10]=(float)(cz*cz*t+c);
	r[15]=1;
	mat_mul(r);
}
static void mat_frustum(double l,double r,double b,double t,double n,double f)
{
	float m[16]={0};
	m[0]=(float)(2*n/(r-l)); m[5]=(float)(2*n/(t-b));
	m[8]=(float)((r+l)/(r-l)); m[9]=(float)((t+b)/(t-b));
	m[10]=(float)(-(f+n)/(f-n)); m[11]=-1;
	m[14]=(float)(-2*f*n/(f-n));
	mat_mul(m);
}
static void mat_ortho(double l,double r,double b,double t,double n,double f)
{
	float m[16]={0};
	m[0]=(float)(2/(r-l)); m[5]=(float)(2/(t-b)); m[10]=(float)(-2/(f-n));
	m[12]=(float)(-(r+l)/(r-l)); m[13]=(float)(-(t+b)/(t-b)); m[14]=(float)(-(f+n)/(f-n));
	m[15]=1;
	mat_mul(m);
}
static void mat_push(void)
{
	struct matstack *s=mat_active();
	if(!s) { mat_invalidate_all(); return; }
	if(s->top+1>=MAT_DEPTH) { mat_invalidate_active(); return; }
	s->top++;
	s->valid[s->top]=s->valid[s->top-1];
	if(s->valid[s->top])memcpy(s->m[s->top],s->m[s->top-1],16*sizeof(float));
}
static void mat_pop(void)
{
	struct matstack *s=mat_active();
	if(!s) { mat_invalidate_all(); return; }
	if(s->top>0)s->top--;
	else s->valid[s->top]=0;
}
static void note_fog_enable(int on)
{
	if (!compiling_list || compiling_executes) { fog_valid=1; fog_value=on; }
}
static int matrix_mutator(const char *n)
{
	static const char *const names[]={
		"_glLoadIdentity","_glLoadMatrixf","_glLoadMatrixd",
		"_glLoadTransposeMatrixf","_glLoadTransposeMatrixd",
		"_glLoadTransposeMatrixfARB","_glLoadTransposeMatrixdARB",
		"_glMultMatrixf","_glMultMatrixd","_glMultTransposeMatrixf",
		"_glMultTransposeMatrixd","_glMultTransposeMatrixfARB","_glMultTransposeMatrixdARB",
		"_glTranslatef","_glTranslated","_glRotatef","_glRotated","_glScalef","_glScaled",
		"_glFrustum","_glOrtho","_glPopMatrix",
		"_gluPerspective","_gluLookAt","_gluOrtho2D","_gluPickMatrix"
	};
	for (unsigned i=0;i<sizeof names/sizeof names[0];i++) if (!strcmp(n,names[i])) return 1;
	return 0;
}

// Redundant-state filter for replayed commands. The replay is the only writer of
// this state while recording is active; any other GL call that reaches the host
// bridge resets it (see gl_batch_after), as do context switches.
enum { FILT_CAPS=24, FILT_UNITS=8 };
static struct {
	GLenum cap_id[FILT_CAPS]; int8_t cap_val[FILT_CAPS]; int ncaps;
	int8_t tex2d[FILT_UNITS]; GLuint bound[FILT_UNITS]; int8_t bound_ok[FILT_UNITS];
	int8_t env_ok[FILT_UNITS]; GLint env_mode[FILT_UNITS];
	GLenum unit; int8_t unit_ok;		// the unit the game chose
	GLenum real_unit; int8_t real_unit_ok;	// and the one GL has; see use_unit
	int8_t depthmask; GLenum depthfunc, cullface, shade; GLenum blend_s, blend_d, alpha_f; uint32_t alpha_ref;
	int8_t depthfunc_ok, cullface_ok, shade_ok, blend_ok, alpha_ok;
	CGLContextObj ctx;
} filt;
static uint64_t filt_skipped, filt_issued, filt_issued_at_begin;
static atomic_int filt_foreign; // another thread made a GL call
static void filt_dump(void){fprintf(stderr,"[gl-batch] state calls issued=%llu skipped=%llu\n",(unsigned long long)filt_issued,(unsigned long long)filt_skipped);}
// The engine goes to the other texture unit and back for every surface, mostly to
// find nothing to change there. So GL is told only once something needs the unit:
// before a call that acts on it, and at the end of each replay.
static void walls_draw(void), walls_close(void);
static void use_unit(void)
{
	walls_draw();		// state is about to change
	if(!filt.unit_ok || (filt.real_unit_ok && filt.real_unit==filt.unit)) return;
	glActiveTexture(filt.unit); filt.real_unit=filt.unit; filt.real_unit_ok=1;
}
static void filt_reset(void) { CGLContextObj c=filt.ctx; memset(&filt,0,sizeof filt); filt.ctx=c; for(int i=0;i<FILT_UNITS;i++){filt.tex2d[i]=-1;filt.depthmask=-1;} }
static int filt_unit(void) { return filt.unit_ok && filt.unit>=GL_TEXTURE0 && filt.unit<GL_TEXTURE0+FILT_UNITS ? (int)(filt.unit-GL_TEXTURE0) : -1; }
// Returns 1 when the call must be issued. Per-unit state is tracked only once the active unit is known.
static int filt_enable(GLenum cap,int on)
{
	int8_t *slot=NULL;
	switch(cap) { // Also separate for each texture unit, but too rare to track.
	case GL_TEXTURE_1D: case GL_TEXTURE_3D: case GL_TEXTURE_CUBE_MAP: case GL_TEXTURE_RECTANGLE_ARB:
	case GL_TEXTURE_GEN_S: case GL_TEXTURE_GEN_T: case GL_TEXTURE_GEN_R: case GL_TEXTURE_GEN_Q: return 1;
	}
	if(cap==GL_TEXTURE_2D) {
		int u=filt_unit(); if(u<0) return 1;
		slot=&filt.tex2d[u];
	} else {
		for(int i=0;i<filt.ncaps;i++) if(filt.cap_id[i]==cap) { slot=&filt.cap_val[i]; break; }
		if(!slot) {
			if(filt.ncaps>=FILT_CAPS) return 1;
			filt.cap_id[filt.ncaps]=cap; filt.cap_val[filt.ncaps]=-1; slot=&filt.cap_val[filt.ncaps++];
		}
	}
	if(*slot==on) return 0;
	*slot=on; return 1;
}
static int bstats_on(void){static int s=-1;if(s<0)s=getenv("MAC32_GL_BATCH_STATS")!=NULL;return s;}
static uint64_t bstats_cmds[NOPS], bstats_total_cmds, bstats_flushes, bstats_ns;
static uint64_t bstats_runs, bstats_run_corners, bstats_text_glyphs, bstats_text_draws, bstats_walls, bstats_wall_draws, bstats_quads_joined, bstats_uploads, bstats_uploads_ahead;
static double bstats_epoch;
static const char *bstats_trig_name[32];
static uint64_t bstats_trig_count[32];
static int bstats_ntrig;
static double bstats_now(void){struct timespec t;clock_gettime(CLOCK_MONOTONIC,&t);return t.tv_sec+t.tv_nsec/1e9;}
static void bstats_trigger(const char *name)
{
	if(!name)name="?";
	for(int i=0;i<bstats_ntrig;i++)if(bstats_trig_name[i]==name||!strcmp(bstats_trig_name[i],name)){bstats_trig_count[i]++;return;}
	if(bstats_ntrig<32){bstats_trig_name[bstats_ntrig]=name;bstats_trig_count[bstats_ntrig++]=1;}
}
static void bstats_report(double now)
{
	if(!bstats_epoch){bstats_epoch=now;return;}
	double dt=now-bstats_epoch;if(dt<2)return;
	fprintf(stderr,"[gl-batch] %.2fs flushes=%llu cmds=%llu avg=%.1f flush_ms=%.0f triggers:",dt,(unsigned long long)bstats_flushes,(unsigned long long)bstats_total_cmds,bstats_flushes?(double)bstats_total_cmds/bstats_flushes:0,bstats_ns/1e6);
	for(int i=0;i<bstats_ntrig;i++){int best=i;for(int j=i+1;j<bstats_ntrig;j++)if(bstats_trig_count[j]>bstats_trig_count[best])best=j;if(best!=i){const char *tn=bstats_trig_name[i];bstats_trig_name[i]=bstats_trig_name[best];bstats_trig_name[best]=tn;uint64_t tc=bstats_trig_count[i];bstats_trig_count[i]=bstats_trig_count[best];bstats_trig_count[best]=tc;}fprintf(stderr," %s=%llu",bstats_trig_name[i],(unsigned long long)bstats_trig_count[i]);bstats_trig_count[i]=0;bstats_trig_name[i]=NULL;}
	bstats_ntrig=0;
	fprintf(stderr," ops:");
	for(int i=0;i<NOPS;i++)if(bstats_cmds[i])fprintf(stderr," %s=%llu",ops[i].name+1,(unsigned long long)bstats_cmds[i]);
	if (bstats_text_glyphs) fprintf(stderr, " text_glyphs=%llu text_draws=%llu", bstats_text_glyphs, bstats_text_draws);
	if (bstats_walls) fprintf(stderr, " walls=%llu wall_draws=%llu", bstats_walls, bstats_wall_draws);
	if (bstats_quads_joined) fprintf(stderr, " quads_joined=%llu", bstats_quads_joined);
	if (bstats_runs) fprintf(stderr, " runs=%llu run_corners=%llu", bstats_runs, bstats_run_corners);
	bstats_runs = bstats_run_corners = 0;
	if (bstats_uploads) fprintf(stderr, " uploads=%llu ahead=%llu", bstats_uploads, bstats_uploads_ahead);
	fprintf(stderr,"\n");
	bstats_text_glyphs = bstats_text_draws = bstats_walls = bstats_wall_draws = bstats_quads_joined = bstats_uploads = bstats_uploads_ahead = 0;
	for(int i=0;i<NOPS;i++)bstats_cmds[i]=0;
	bstats_flushes=bstats_total_cmds=bstats_ns=0;bstats_epoch=now;
}

enum { OP_VGUI_TEXT = NOPS + 1, VGUI_TEXT_SLOTS = 4, VGUI_MAX_GLYPHS = 128 };

struct vgui_text_record {
	uint32_t op, color, original_vertices, reserved;
	float vertices[4][4];
};

_Static_assert(sizeof(struct vgui_text_record) == VGUI_TEXT_SLOTS * sizeof(struct command),
               "VGUI record size must match its slots");

// Client array state the merged text draw depends on. Asking GL for it waits for
// the driver's thread, so the answers are kept until a call that can change them.
static struct { CGLContextObj ctx; GLint array_buffer; int can_merge; } text_arrays;
static void text_arrays_reset(void) { text_arrays.ctx = NULL; }

static int batch_on(void);

// Goes up with every call that may change what native array drawing depends on:
// the program, the vertex array object, the array buffer, an open display list,
// the render mode, GL_COLOR_MATERIAL and GL_VERTEX_PROGRAM_ARB.
static uint32_t draw_epoch = 1;
static int moved_coordinates;		// ever: texture coordinates may not mean what the game passes
static void draw_state_changed(void) { if (!++draw_epoch) draw_epoch = 1; }
// A polygon drawn as lines or points, or with smoothed edges, is not the same as a fan
static int only_filled = 1;
static void draw_state_polygon_mode(GLenum mode) { if (mode != GL_FILL) only_filled = 0; }
static void draw_state_enable(GLenum cap)
{
	if (cap == GL_POLYGON_SMOOTH) only_filled = 0;
	if (cap == GL_COLOR_MATERIAL || cap == GL_VERTEX_PROGRAM_ARB) draw_state_changed();
	if (cap == GL_VERTEX_PROGRAM_ARB || cap == GL_FRAGMENT_PROGRAM_ARB || (cap >= GL_TEXTURE_GEN_S && cap <= GL_TEXTURE_GEN_Q)) moved_coordinates = 1;
}
static void unknown_gl_call(void) { text_arrays_reset(); draw_state_changed(); }

// Answers asked of GL stay true while this returns the same number. 0: ask again.
uint32_t gl_batch_draw_state(void)
{
	return batch_on() && on_main_thread() && !compiling_list && !atomic_load(&filt_foreign) ? draw_epoch : 0;
}

static int vgui_text_arrays(void)
{
	static const GLenum other_arrays[] = {
		GL_COLOR_ARRAY, GL_NORMAL_ARRAY, GL_EDGE_FLAG_ARRAY, GL_INDEX_ARRAY,
		GL_SECONDARY_COLOR_ARRAY, GL_FOG_COORD_ARRAY,
	};
	for (unsigned i = 0; i < sizeof other_arrays / sizeof other_arrays[0]; ++i)
		if (glIsEnabled(other_arrays[i])) return 0;
	GLint program, original_unit, units;
	glGetIntegerv(GL_CURRENT_PROGRAM, &program);
	if (program) return 0;
	glGetIntegerv(GL_CLIENT_ACTIVE_TEXTURE, &original_unit);
	glGetIntegerv(GL_MAX_TEXTURE_UNITS, &units);
	int ok = 1;
	for (GLint unit = GL_TEXTURE0; unit < GL_TEXTURE0 + units; ++unit) {
		if (unit == original_unit) continue;
		glClientActiveTexture(unit);
		if (glIsEnabled(GL_TEXTURE_COORD_ARRAY)) {
			ok = 0;
			break;
		}
	}
	glClientActiveTexture(original_unit);
	return ok;
}

static void vgui_text_state(uint32_t color)
{
	glEnableClientState(GL_VERTEX_ARRAY);
	glEnableClientState(GL_TEXTURE_COORD_ARRAY);
	if (filt_enable(GL_TEXTURE_2D, 1)) glEnable(GL_TEXTURE_2D);
	if (filt_enable(GL_BLEND, 1)) glEnable(GL_BLEND);
	int u = filt_unit();
	if (u < 0 || !filt.env_ok[u] || filt.env_mode[u] != GL_MODULATE) {
		glTexEnvf(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
		if (u >= 0) {
			filt.env_ok[u] = 1;
			filt.env_mode[u] = GL_MODULATE;
		}
	}
	if (!filt.blend_ok || filt.blend_s != GL_SRC_ALPHA || filt.blend_d != GL_ONE_MINUS_SRC_ALPHA) {
		glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
		filt.blend_ok = 1;
		filt.blend_s = GL_SRC_ALPHA;
		filt.blend_d = GL_ONE_MINUS_SRC_ALPHA;
	}
	glColor4ub(color, color >> 8, color >> 16, color >> 24);
}

static void vgui_text_pointers(const float (*vertices)[4])
{
	glVertexPointer(2, GL_FLOAT, sizeof *vertices, (const uint8_t *)vertices + 2 * sizeof(float));
	glTexCoordPointer(2, GL_FLOAT, sizeof *vertices, vertices);
}

static const struct command *vgui_text_draw(const struct command *first, const struct command *end,
                                           int stats)
{
	static float vertices[4 * VGUI_MAX_GLYPHS][4];
	const uint32_t color = first->a[0], guest_vertices = first->a[1];
	const struct command *next = first + VGUI_TEXT_SLOTS;
	unsigned glyphs = 1;
	if (text_arrays.ctx != context) {
		glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &text_arrays.array_buffer);
		text_arrays.can_merge = -1;
		text_arrays.ctx = context;
	}
	const GLint array_buffer = text_arrays.array_buffer;
	int unit = filt_unit();
	uint32_t texture = unit >= 0 && filt.bound_ok[unit] ? filt.bound[unit] : 0;
	if (!array_buffer && !compiling_list && text_arrays.can_merge < 0) text_arrays.can_merge = vgui_text_arrays();
	// Drawing from client memory makes the driver wait for its own thread to
	// finish all earlier work, which took up to 6 ms. glBegin does not.
	const int immediate = !array_buffer && !compiling_list && text_arrays.can_merge;
	if (!array_buffer) {
		memcpy(vertices, (const uint8_t *)first + offsetof(struct vgui_text_record, vertices), sizeof vertices[0] * 4);
		while (glyphs < VGUI_MAX_GLYPHS && next < end) {
			const struct command *quad = next;
			if (texture && quad->op == OP_BIND_TEXTURE && quad->a[0] == GL_TEXTURE_2D && quad->a[1] == texture)
				++quad;
			if (end - quad < VGUI_TEXT_SLOTS || quad->op != OP_VGUI_TEXT ||
			    quad->a[0] != color || quad->a[1] != guest_vertices) break;
			if (!immediate) break;
			memcpy(vertices + glyphs * 4, (const uint8_t *)quad + offsetof(struct vgui_text_record, vertices),
			       sizeof vertices[0] * 4);
			++glyphs;
			next = quad + VGUI_TEXT_SLOTS;
		}
	}
	vgui_text_state(color);
	if (immediate) {
		glBegin(GL_QUADS);
		for (unsigned i = 0; i < glyphs * 4; ++i) {
			glTexCoord2fv(vertices[i]);
			glVertex2fv(vertices[i] + 2);
		}
		glEnd();
	} else {
		vgui_text_pointers(array_buffer ? G2H(guest_vertices) : vertices);
		glDrawArrays(GL_QUADS, 0, glyphs * 4);
	}
	if (!array_buffer) vgui_text_pointers(G2H(guest_vertices));
	if (filt_enable(GL_BLEND, 0)) glDisable(GL_BLEND);
	if (stats) {
		bstats_text_glyphs += glyphs;
		bstats_text_draws++;
	}
	return next;
}

// Metal has no polygons, so for each GL_POLYGON the driver runs a compute job that
// makes triangles of it, over 300 times a frame. For GL_TRIANGLE_FAN it has the
// indices at hand, and they make the same triangles: not one pixel differs. With
// flat shading the two take the color of different corners, so then all must have one.
static GLenum begin_mode(const struct command *p, const struct command *end)
{
	if (p->a[0] != GL_POLYGON || !only_filled) return p->a[0];
	if (filt.shade_ok && filt.shade == GL_SMOOTH) return GL_TRIANGLE_FAN;
	while (++p < end)
		switch (p->op) {
		case OP_END: return GL_TRIANGLE_FAN;
		case OP_VERTEX3F: case OP_VERTEX3FV: case OP_VERTEX2F: case OP_VERTEX2FV:
		case OP_TEXCOORD2F: case OP_TEXCOORD2FV: case OP_MULTITEXCOORD2FARB: case OP_MULTITEXCOORD2F: break;
		default: return GL_POLYGON;
		}
	return GL_POLYGON;
}

// A wall: a[0] corners from a[1] on, all it takes from glBegin to glEnd. Walls that
// follow each other without a change of state are one draw. Each stays the fan that
// begin_mode makes of it, as triangles that share its corners: then not one pixel
// differs, while triangles with corners of their own differ in a few.
// Water is a wall without coordinates on the second texture unit, which stay as they were.
// The arrays have a vertex array object to themselves, so the game's stay as they are.
enum { OP_WALL = NOPS + 2, OP_WATER, OP_UPLOAD, OP_UPLOADED, WALLS_WORTH_A_BUFFER = 8 };
static struct {
	CGLContextObj ctx, their_ctx;
	uint32_t state;			// gl_batch_draw_state when the three below were asked for
	GLint their_arrays, their_buffer;
	int color_material;
	GLuint arrays, corners, indices;
	int uploaded, open;		// in this flush: 1, or -1 if it cannot be; our arrays are bound
	uint32_t drawn, seen;		// how many indices
	const float *last, *last_lit;	// the last corner of all seen, and of those with a light map or NULL
} walls;
static uint32_t wall_indices(uint32_t corners) { return corners < 3 ? 0 : 3 * (corners - 2); }

// Names of buffers and arrays belong to a context. Holding it keeps another from getting its address
static void hold_context(CGLContextObj *held)
{
	CGLRetainContext(context);
	if (*held) CGLReleaseContext(*held);
	*held = context;
}

// What to put back after drawing from our own arrays, asked for when it may have changed
static void their_arrays_ask(uint32_t state)
{
	if (walls.their_ctx == context && walls.state == state) return;
	glGetIntegerv(GL_VERTEX_ARRAY_BINDING_APPLE, &walls.their_arrays);
	glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &walls.their_buffer);
	walls.color_material = glIsEnabled(GL_COLOR_MATERIAL);
	walls.their_ctx = context;
	walls.state = state;
}

static int walls_upload(const struct command *p, const struct command *end)
{
	static uint16_t indices[3 * CORNERS];
	const uint32_t state = gl_batch_draw_state();
	unsigned count = 0, n = 0;
	if (!state || !only_filled) return -1;
	for (; p < end; ++p) {
		if (p->op != OP_WALL && p->op != OP_WATER) continue;
		const uint32_t first = (p->a[1] - H2G(rec->corners)) / (uint32_t)sizeof rec->corners[0];
		for (uint32_t i = 2; i < p->a[0]; ++i) {
			indices[n++] = (uint16_t)first;
			indices[n++] = (uint16_t)(first + i - 1);
			indices[n++] = (uint16_t)(first + i);
		}
		++count;
	}
	if (count < WALLS_WORTH_A_BUFFER) return -1;
	their_arrays_ask(state);
	const int first = walls.ctx != context;
	if (first) {
		glGenVertexArraysAPPLE(1, &walls.arrays);
		glGenBuffers(1, &walls.corners);
		glGenBuffers(1, &walls.indices);
		hold_context(&walls.ctx);
	}
	glBindVertexArrayAPPLE(walls.arrays);
	walls.open = 1;
	glBindBuffer(GL_ARRAY_BUFFER, walls.corners);
	glBufferData(GL_ARRAY_BUFFER, rec->corner - H2G(rec->corners), rec->corners, GL_STREAM_DRAW);
	if (first) {
		GLint unit;
		glGetIntegerv(GL_CLIENT_ACTIVE_TEXTURE, &unit);
		glEnableClientState(GL_VERTEX_ARRAY);
		glVertexPointer(3, GL_FLOAT, sizeof rec->corners[0], (void *)0);
		for (int i = 0; i < 2; ++i) {
			glClientActiveTexture(GL_TEXTURE0 + i);
			glEnableClientState(GL_TEXTURE_COORD_ARRAY);
			glTexCoordPointer(2, GL_FLOAT, sizeof rec->corners[0], (void *)(uintptr_t)(12 + 8 * i));
		}
		glClientActiveTexture(unit);
		glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, walls.indices);	// stays with our arrays
	}
	glBufferData(GL_ELEMENT_ARRAY_BUFFER, n * sizeof indices[0], indices, GL_STREAM_DRAW);
	glBindBuffer(GL_ARRAY_BUFFER, walls.their_buffer);
	walls.drawn = walls.seen = 0;
	walls.last_lit = NULL;
	return 1;
}

static void walls_draw(void)
{
	if (walls.seen == walls.drawn) return;
	glDrawElements(GL_TRIANGLES, (GLsizei)(walls.seen - walls.drawn), GL_UNSIGNED_SHORT,
	               (void *)(uintptr_t)(walls.drawn * sizeof(uint16_t)));
	walls.drawn = walls.seen;
	++bstats_wall_draws;
}

static void wall(const struct command *p, const struct command *end)
{
	const float (*corner)[7] = G2H(p->a[1]);
	// Water leaves the coordinates of the second unit alone, which an array cannot while that unit draws
	const int alone = p->op == OP_WATER && filt.tex2d[1] != 0;
	if (alone && walls.uploaded > 0) {
		walls_close();
		walls.drawn = walls.seen += wall_indices(p->a[0]);
	}
	if (!walls.uploaded && !alone) walls.uploaded = walls_upload(p, end);
	if (walls.uploaded > 0 && !only_filled) {
		walls_close();
		walls.uploaded = -1;
	}
	if (walls.uploaded > 0 && !alone) {
		if (!walls.open) glBindVertexArrayAPPLE(walls.arrays);
		walls.open = 1;
		walls.seen += wall_indices(p->a[0]);
		walls.last = corner[p->a[0] - 1];
		if (p->op == OP_WALL) walls.last_lit = walls.last;
		return;
	}
	glBegin(only_filled ? GL_TRIANGLE_FAN : GL_POLYGON);	// all of one color: see begin_mode
	for (uint32_t i = 0; i < p->a[0]; ++i) {
		glMultiTexCoord2fv(GL_TEXTURE0, corner[i] + 3);
		if (p->op == OP_WALL) glMultiTexCoord2fv(GL_TEXTURE1, corner[i] + 5);
		glVertex3fv(corner[i]);
	}
	glEnd();
}

// Leaves the texture coordinates of the last corner behind, as glBegin would have
static void walls_close(void)
{
	if (!walls.open) return;
	walls_draw();
	walls.open = 0;
	glBindVertexArrayAPPLE(walls.their_arrays);
	glMultiTexCoord2fv(GL_TEXTURE0, walls.last + 3);
	if (walls.last_lit) glMultiTexCoord2fv(GL_TEXTURE1, walls.last_lit + 5);
	walls.last_lit = NULL;
}

// What comes between two walls. Most of it changes nothing; what does goes through use_unit
static int between_walls(uint32_t op)
{
	switch (op) {
	case OP_BIND_TEXTURE: case OP_ACTIVE_TEXTURE_ARB: case OP_ACTIVE_TEXTURE:
	case OP_ENABLE: case OP_DISABLE: case OP_TEX_ENVF: case OP_TEX_ENVI: case OP_WALL: case OP_WATER: case OP_UPLOADED: return 1;
	}
	return 0;
}

// Before most walls the game sets the alpha test, the depth writes and so on to what they
// already are. The filter leaves these out, so they are no reason to end the walls.
static int state_as_it_is(const struct command *p)
{
	const uint32_t *a = p->a;
	switch (p->op) {
	case OP_ALPHA_FUNC: return filt.alpha_ok && filt.alpha_f == a[0] && filt.alpha_ref == a[1];
	case OP_BLEND_FUNC: return filt.blend_ok && filt.blend_s == a[0] && filt.blend_d == a[1];
	case OP_DEPTH_MASK: return filt.depthmask == ((a[0] & 0xff) != 0);
	case OP_DEPTH_FUNC: return filt.depthfunc_ok && filt.depthfunc == a[0];
	case OP_CULL_FACE: return filt.cullface_ok && filt.cullface == a[0];
	case OP_SHADE_MODEL: return filt.shade_ok && filt.shade == a[0];
	}
	return 0;
}

// The game draws a letter as a quad of its own, and turns texture and blending off
// after it and on again before the next: 200 to 400 times a frame where a server
// shows messages. When all between two glBegin(GL_QUADS) comes to nothing but a new
// color, which may change inside, the quads go on: this finds that next glBegin.
static struct command *quads_go_on(struct command *p, const struct command *end)
{
	struct { GLenum cap; int is, was; } caps[4];
	int ncaps = 0, mask = filt.depthmask;
	const int u = filt_unit();
	for (; p < end; ++p) {
		const uint32_t *a = p->a;
		switch (p->op) {
		case OP_COLOR4F: case OP_COLOR4FV: case OP_COLOR3F: case OP_COLOR3FV:
		case OP_COLOR4UB: case OP_COLOR4UBV: case OP_COLOR3UBV: break;
		case OP_BEGIN:
			if (a[0] != GL_QUADS || mask != filt.depthmask) return NULL;
			for (int i = 0; i < ncaps; ++i) if (caps[i].is != caps[i].was) return NULL;
			return p;
		case OP_ENABLE: case OP_DISABLE: {
			int was = -1, i = 0;
			if (a[0] == GL_TEXTURE_2D) was = u < 0 ? -1 : filt.tex2d[u];
			else if (a[0] == GL_BLEND || a[0] == GL_ALPHA_TEST || a[0] == GL_DEPTH_TEST)
				for (int k = 0; k < filt.ncaps; ++k) if (filt.cap_id[k] == a[0]) was = filt.cap_val[k];
			if (was < 0) return NULL;
			while (i < ncaps && caps[i].cap != a[0]) ++i;
			if (i == ncaps) caps[ncaps++].cap = a[0], caps[i].was = was;	// 4 kinds, 4 places
			caps[i].is = p->op == OP_ENABLE;
			break;
		}
		case OP_DEPTH_MASK:
			if (mask < 0) return NULL;
			mask = (a[0] & 0xff) != 0;
			break;
		case OP_TEX_ENVF:
			if (a[0] != GL_TEXTURE_ENV || a[1] != GL_TEXTURE_ENV_MODE || u < 0 || !filt.env_ok[u] ||
			    filt.env_mode[u] != (GLint)fbits(a[2])) return NULL;
			break;
		case OP_BLEND_FUNC:
			if (!filt.blend_ok || filt.blend_s != a[0] || filt.blend_d != a[1]) return NULL;
			break;
		case OP_BIND_TEXTURE:
			if (a[0] != GL_TEXTURE_2D || u < 0 || !filt.bound_ok[u] || filt.bound[u] != a[1]) return NULL;
			break;
		default: return NULL;
		}
	}
	return NULL;
}

// OP_UPLOAD is a changed light map; its a[] is a struct strip. This finds which of them
// go ahead of the draws in the queue, and leaves OP_UPLOADED in their place.
// Coordinates mean texels only while no shader and no texture matrix is in the way.
_Static_assert(sizeof(struct strip) == sizeof ((struct command *)0)->a, "strip layout");
static int uploads_queued, shader;

static void coordinates_move(void)	// a texture matrix changes; the game has one for a unit past the light maps'
{
	if (matrix_mode == GL_TEXTURE && filt_unit() < 2) moved_coordinates = 1;
}
enum { LIGHTMAPS = 1 };		// the unit walls have them on
// What a shape between glBegin and glEnd uses of a light map: walls in water, for example
static void shape_uses(GLuint texture, const struct command *p, const struct command *end)
{
	float s0 = 0, t0 = 0, s1 = 0, t1 = 0;
	int set = 0;
	for (p++; p < end && p->op != OP_END; p++) {
		if ((p->op == OP_MULTITEXCOORD2FARB || p->op == OP_MULTITEXCOORD2F) && p->a[0] == GL_TEXTURE0 + LIGHTMAPS) {
			const float s = fbits(p->a[1]), t = fbits(p->a[2]);
			if (!set || s < s0) s0 = s;
			if (!set || s > s1) s1 = s;
			if (!set || t < t0) t0 = t;
			if (!set || t > t1) t1 = t;
			set = 1;
		} else if (!set && (p->op == OP_VERTEX3F || p->op == OP_VERTEX3FV || p->op == OP_VERTEX2F || p->op == OP_VERTEX2FV)) break;	// with a coordinate from before
	}
	if (set && p < end && p->op == OP_END) lightmaps_used(texture, s0, t0, s1, t1);
	else lightmaps_all_used(texture);
}
static int plan_uploads(struct command *end)
{
	int unit = filt_unit(), known[FILT_UNITS], off[FILT_UNITS];	// off: draws nothing from its texture
	GLuint bound[FILT_UNITS];
	GLenum mode = matrix_mode;
	for (int u = 0; u < FILT_UNITS; ++u) known[u] = filt.bound_ok[u], bound[u] = filt.bound[u], off[u] = !filt.tex2d[u];
	lightmaps_begin();
	int plain = !moved_coordinates && !shader, unknown_draws = 0;
	for (struct command *p = rec->commands; p < end; ++p) {
		switch (p->op) {
		case OP_ACTIVE_TEXTURE_ARB: case OP_ACTIVE_TEXTURE:
			unit = p->a[0] >= GL_TEXTURE0 && p->a[0] < GL_TEXTURE0 + FILT_UNITS ? (int)(p->a[0] - GL_TEXTURE0) : -1;
			break;
		case OP_BIND_TEXTURE:
			if (p->a[0] != GL_TEXTURE_2D) break;
			if (unit < 0) memset(known, 0, sizeof known);
			else known[unit] = 1, bound[unit] = p->a[1];
			break;
		case OP_MATRIX_MODE: mode = p->a[0]; break;
		case OP_LOAD_IDENTITY: case OP_POP_MATRIX: case OP_TRANSLATEF: case OP_ROTATEF: case OP_SCALEF:
			if (mode == GL_TEXTURE && unit < 2) plain = 0;
			break;
		case OP_ORTHO:
			if (mode == GL_TEXTURE && unit < 2) plain = 0;
			p += 2;
			break;
		case OP_ENABLE:
			if (p->a[0] >= GL_TEXTURE_GEN_S && p->a[0] <= GL_TEXTURE_GEN_Q) plain = 0;
			__attribute__((fallthrough));
		case OP_DISABLE:
			if (p->a[0] != GL_TEXTURE_2D) break;
			if (unit < 0) memset(off, 0, sizeof off);
			else off[unit] = p->op == OP_DISABLE;
			break;
		case OP_WALL: case OP_WATER: case OP_BEGIN: case OP_VGUI_TEXT: {
			if ((!known[0] && !off[0]) || (!known[LIGHTMAPS] && !off[LIGHTMAPS])) unknown_draws = 1;
			for (int u = 0; u < FILT_UNITS; ++u)
				if (known[u] && !off[u] && (u != LIGHTMAPS || (p->op != OP_WALL && p->op != OP_BEGIN))) lightmaps_all_used(bound[u]);
			if (!known[LIGHTMAPS] || off[LIGHTMAPS]) break;
			if (p->op == OP_BEGIN) shape_uses(bound[LIGHTMAPS], p, end);
			if (p->op != OP_WALL) break;
			const float (*c)[7] = G2H(p->a[1]);
			float s0 = c[0][5], s1 = s0, t0 = c[0][6], t1 = t0;
			for (uint32_t i = 1; i < p->a[0]; ++i) {
				s0 = fminf(s0, c[i][5]), s1 = fmaxf(s1, c[i][5]);
				t0 = fminf(t0, c[i][6]), t1 = fmaxf(t1, c[i][6]);
			}
			lightmaps_used(bound[LIGHTMAPS], s0, t0, s1, t1);
			break;
		}
		case OP_UPLOAD: {
			struct strip strip;
			memcpy(&strip, p->a, sizeof strip);
			++bstats_uploads;
			if (unit < 0 || !known[unit]) { lightmaps_unknown_change(); break; }
			if (!plain || unknown_draws) lightmaps_all_used(bound[unit]);
			if (lightmaps_change(bound[unit], &strip)) p->op = OP_UPLOADED, ++bstats_uploads_ahead;
			else memcpy(p->a, &strip, sizeof strip);
			break;
		}
		}
	}
	return lightmaps_end();
}
static void send_ahead(void)
{
	use_unit();
	const int u = filt_unit();
	GLint was;
	if (u >= 0 && filt.bound_ok[u]) was = (GLint)filt.bound[u];
	else glGetIntegerv(GL_TEXTURE_BINDING_2D, &was);
	lightmaps_send_ahead();
	glBindTexture(GL_TEXTURE_2D, (GLuint)was);
}

// What comes between glBegin and glEnd is most of the queue. It goes straight to the
// functions of the context, as Apple's CGLMacro.h does: the caller made it current.
// Returns the first command that is not a corner or an attribute of one.
typedef const float __attribute__((may_alias)) words_as_floats;
#define GL_DIRECT(name, ...) context->disp.name(context->rend, __VA_ARGS__)
static int send_color(const struct command *p)
{
	words_as_floats *f = (words_as_floats *)p->a;
	switch (p->op) {
	case OP_COLOR4F: case OP_COLOR4FV: GL_DIRECT(color4fv, (const GLfloat *)f); return 1;
	case OP_COLOR3F: case OP_COLOR3FV: GL_DIRECT(color3fv, (const GLfloat *)f); return 1;
	case OP_COLOR4UB: GL_DIRECT(color4ub, (GLubyte)p->a[0], (GLubyte)p->a[1], (GLubyte)p->a[2], (GLubyte)p->a[3]); return 1;
	case OP_COLOR4UBV: GL_DIRECT(color4ubv, (const GLubyte *)p->a); return 1;
	case OP_COLOR3UBV: GL_DIRECT(color3ub, (GLubyte)p->a[0], (GLubyte)(p->a[0] >> 8), (GLubyte)(p->a[0] >> 16)); return 1;
	}
	return 0;
}
static struct command *send_corners(struct command *p, const struct command *end, unsigned *corners, int stats)
{
	unsigned n = 0;
	for (; p < end; ++p) {
		words_as_floats *f = (words_as_floats *)p->a;
		const uint32_t op = p->op;
		if (op == OP_TEXCOORD2F || op == OP_TEXCOORD2FV) GL_DIRECT(tex_coord2fv, (const GLfloat *)f);
		else if (op <= OP_VERTEX3FV) GL_DIRECT(vertex3fv, (const GLfloat *)f), ++n;
		else if (op == OP_VERTEX2F || op == OP_VERTEX2FV) GL_DIRECT(vertex2fv, (const GLfloat *)f), ++n;
		else if (op == OP_MULTITEXCOORD2FARB || op == OP_MULTITEXCOORD2F) GL_DIRECT(multi_tex_coord2fv, p->a[0], (const GLfloat *)f + 1);
		else if (op == OP_NORMAL3F || op == OP_NORMAL3FV) GL_DIRECT(normal3fv, (const GLfloat *)f);
		else if (!send_color(p)) break;
		if (stats) bstats_cmds[op]++;
	}
	*corners += n;
	return p;
}

// Smoke, particles and the letters of the HUD come as quads and triangles, hundreds of
// corners from one glBegin to its glEnd (joined as above). Those go to GL in a buffer.
enum { CORNERS_WORTH_A_BUFFER = 48, CORNERS_AT_ONCE = 16384 };
struct corner { float uv[2], color[4], at[3]; };
static struct {
	CGLContextObj ctx;
	GLuint arrays, buffer;
	int colors;			// the color array is on
} run;
static float color_now[4];		// valid: set since the start of this flush
static int color_known;

// Bytes become what glColor4ub makes of them: dividing by 255 gives other last bits
static int color_of(const struct command *p, float *color)
{
	const GLubyte *b = (const GLubyte *)p->a;
	switch (p->op) {
	case OP_COLOR4F: case OP_COLOR4FV: memcpy(color, p->a, 4 * sizeof *color); return 1;
	case OP_COLOR3F: case OP_COLOR3FV: memcpy(color, p->a, 3 * sizeof *color); color[3] = 1; return 1;
	case OP_COLOR4UB: for (int i = 0; i < 4; ++i) color[i] = (float)(GLubyte)p->a[i] * (1.f / 255); return 1;
	case OP_COLOR4UBV: for (int i = 0; i < 4; ++i) color[i] = (float)b[i] * (1.f / 255); return 1;
	case OP_COLOR3UBV: for (int i = 0; i < 3; ++i) color[i] = (float)b[i] * (1.f / 255); color[3] = 1; return 1;
	}
	return 0;
}

// p is a glBegin. Draws all up to its glEnd, and the quads that go on from there, and
// returns that glEnd, or NULL if they are too few or not plain corners.
// *alone is then the glEnd after which no quads go on, if it got that far.
static struct command *draw_run(struct command *p, const struct command *end, const struct command **alone, int stats)
{
	static struct corner corners[CORNERS_AT_ONCE];
	const GLenum mode = p->a[0];
	struct corner now = { 0 };
	unsigned n = 0, joined = 0;
	int have_uv = 0, have_color = color_known, colors = 0;
	if (have_color) memcpy(now.color, color_now, sizeof now.color);
	for (++p; p < end; ++p) {
		if (n + 3 > CORNERS_AT_ONCE) return NULL;
		const uint32_t op = p->op;
		if (op == OP_TEXCOORD2F || op == OP_TEXCOORD2FV) {
			memcpy(now.uv, p->a, sizeof now.uv);
			have_uv = 1;
		} else if (op <= OP_VERTEX3FV || op == OP_VERTEX2F || op == OP_VERTEX2FV) {
			if (!have_uv) return NULL;
			memcpy(now.at, p->a, sizeof now.at);
			if (op > OP_VERTEX3FV) now.at[2] = 0;
			corners[n++] = now;
		} else if (op == OP_END) {
			struct command *next = mode == GL_QUADS && !(n % 4) ? quads_go_on(p + 1, end) : NULL;
			if (!next) { *alone = p; break; }
			while (++p < next) if (color_of(p, now.color)) {
				if (n && !have_color) return NULL;
				have_color = colors = 1;
			}
			++joined;
		} else if (color_of(p, now.color)) {
			if (n && !have_color) return NULL;	// the corners so far have one we do not know
			have_color = colors = 1;
		} else return NULL;
	}
	if (p >= end || n < CORNERS_WORTH_A_BUFFER) return NULL;
	const uint32_t state = gl_batch_draw_state();
	if (!state || !only_filled) return NULL;
	their_arrays_ask(state);
	if (walls.color_material) return NULL;
	const int first = run.ctx != context;
	if (first) {
		glGenVertexArraysAPPLE(1, &run.arrays);
		glGenBuffers(1, &run.buffer);
		hold_context(&run.ctx);
		run.colors = 0;
	}
	glBindVertexArrayAPPLE(run.arrays);
	glBindBuffer(GL_ARRAY_BUFFER, run.buffer);
	glBufferData(GL_ARRAY_BUFFER, n * sizeof corners[0], corners, GL_STREAM_DRAW);
	if (first) {
		GLint unit;
		glGetIntegerv(GL_CLIENT_ACTIVE_TEXTURE, &unit);
		glClientActiveTexture(GL_TEXTURE0);
		glEnableClientState(GL_VERTEX_ARRAY);
		glEnableClientState(GL_TEXTURE_COORD_ARRAY);
		glTexCoordPointer(2, GL_FLOAT, sizeof corners[0], (void *)offsetof(struct corner, uv));
		glColorPointer(4, GL_FLOAT, sizeof corners[0], (void *)offsetof(struct corner, color));
		glVertexPointer(3, GL_FLOAT, sizeof corners[0], (void *)offsetof(struct corner, at));
		glClientActiveTexture(unit);
	}
	if (run.colors != colors) {
		run.colors = colors;
		if (colors) glEnableClientState(GL_COLOR_ARRAY); else glDisableClientState(GL_COLOR_ARRAY);
	}
	glDrawArrays(mode, 0, (GLsizei)n);
	glBindBuffer(GL_ARRAY_BUFFER, walls.their_buffer);
	glBindVertexArrayAPPLE(walls.their_arrays);
	glTexCoord2fv(now.uv);		// what the last corner would have left behind
	if (colors) {
		glColor4fv(now.color);
		memcpy(color_now, now.color, sizeof color_now);
		color_known = 1;
	}
	++bstats_runs, bstats_run_corners += n, bstats_quads_joined += joined;
	if (stats) bstats_cmds[OP_BEGIN]++, bstats_cmds[OP_END]++;
	return p;
}

static void flush(void)
{
	if(filt.ctx!=context) { filt.ctx=context; filt_reset(); lightmaps_forget(0); }
	if(atomic_exchange(&filt_foreign,0)) { filt_reset(); unknown_gl_call(); lightmaps_forget(0); }
	cache_use(context);
	int stats=bstats_on();
	double t0=0;
	if(stats){double now=bstats_now();if(!bstats_epoch)bstats_epoch=now;t0=now;}
	struct command *end=G2H(rec->write);
	int in_begin=0;
	int quads = 0;			// in glBegin(GL_QUADS), and since then
	unsigned corners = 0;
	const struct command *alone = NULL;	// a glEnd after which no quads go on
	color_known = 0;
	walls.uploaded = 0;
	int ahead = uploads_queued && plan_uploads(end);	// to send before the first draw
	for(struct command *p=rec->commands;p<end;p++) {
		float color[4];
		if (!in_begin && color_of(p, color)) {
			// most walls and models are preceded by the color there already is
			if (color_known && !memcmp(color, color_now, sizeof color)) {
				if (stats) bstats_cmds[p->op]++;
				filt_skipped++;
				continue;
			}
			memcpy(color_now, color, sizeof color_now);
			color_known = 1;
		}
		if (walls.open && !between_walls(p->op) && !state_as_it_is(p)) walls_close();
		if (ahead && (p->op == OP_BEGIN || p->op == OP_WALL || p->op == OP_WATER || p->op == OP_VGUI_TEXT || p->op == OP_UPLOAD)) ahead = 0, send_ahead();
		if (p->op >= NOPS) {
			if (p->op == OP_UPLOADED) continue;
			if (p->op == OP_UPLOAD) {
				struct strip strip;
				memcpy(&strip, p->a, sizeof strip);
				use_unit();
				lightmaps_send(&strip);
				continue;
			}
			if (p->op == OP_WALL || p->op == OP_WATER) {
				wall(p, end);
				if (stats) {
					bstats_walls++;
					bstats_cmds[OP_BEGIN]++;
					bstats_cmds[OP_END]++;
					bstats_cmds[OP_VERTEX3FV] += p->a[0];
					bstats_cmds[OP_MULTITEXCOORD2FARB] += (p->op == OP_WALL ? 2 : 1) * p->a[0];
				}
				continue;
			}
			if (p->op == OP_VGUI_TEXT) {
				use_unit();
				color_known = 0;
				p += vgui_text_draw(p, end, stats) - p - 1;
				continue;
			}
		}
		if(stats)bstats_cmds[p->op]++;
		float f[4]; memcpy(f,p->a,sizeof f);
		switch(p->op) {
		case OP_VERTEX3F: case OP_VERTEX3FV: glVertex3fv(f); corners++; break;
		case OP_TEXCOORD2F: case OP_TEXCOORD2FV: glTexCoord2fv(f); break;
		case OP_MULTITEXCOORD2FARB: case OP_MULTITEXCOORD2F: glMultiTexCoord2f(p->a[0],f[1],f[2]); break;
		case OP_COLOR4F: case OP_COLOR4FV: glColor4fv(f); break;
		case OP_COLOR3F: case OP_COLOR3FV: glColor3fv(f); break;
		case OP_NORMAL3F: case OP_NORMAL3FV: glNormal3fv(f); break;
		case OP_VERTEX2F: case OP_VERTEX2FV: glVertex2fv(f); corners++; break;
		case OP_COLOR4UB: glColor4ub(p->a[0],p->a[1],p->a[2],p->a[3]); break;
		case OP_COLOR4UBV: glColor4ubv((GLubyte *)p->a); break;
		case OP_COLOR3UBV: glColor3ub((GLubyte)p->a[0],(GLubyte)(p->a[0]>>8),(GLubyte)(p->a[0]>>16)); break;
		case OP_BEGIN:
			use_unit();
			if (!in_begin && (p->a[0] == GL_QUADS || p->a[0] == GL_TRIANGLES)) {
				struct command *last = draw_run(p, end, &alone, stats);
				if (last) { p = last; break; }
			}
			color_known = 0;	// send_corners does not keep it
			glBegin(begin_mode(p,end)); in_begin=1; filt_issued_at_begin=filt_issued; quads=p->a[0]==GL_QUADS; corners=0; p=send_corners(p+1,end,&corners,stats)-1; break;
		// GL ignores state changes between glBegin and glEnd, so what they left in the filter is wrong.
		case OP_END:
			if (quads && p != alone && !(corners % 4) && filt_issued == filt_issued_at_begin) {
				struct command *next = quads_go_on(p + 1, end);
				if (next) {	// up to there only colors count
					while (++p < next) if (send_color(p) && stats) bstats_cmds[p->op]++;
					p = send_corners(next + 1, end, &corners, stats) - 1;
					bstats_quads_joined++;
					break;
				}
			}
			quads = 0;
			glEnd(); in_begin=0; if(filt_issued!=filt_issued_at_begin) { filt_reset(); invalidate_fog(); } break;
		case OP_ENABLE: draw_state_enable(p->a[0]); if(p->a[0]==GL_FOG)note_fog_enable(1); if(filt_enable(p->a[0],1)) { use_unit(); glEnable(p->a[0]); filt_issued++; } else filt_skipped++; break;
		case OP_DISABLE: draw_state_enable(p->a[0]); if(p->a[0]==GL_FOG)note_fog_enable(0); if(filt_enable(p->a[0],0)) { use_unit(); glDisable(p->a[0]); filt_issued++; } else filt_skipped++; break;
		case OP_ENABLE_CLIENT_STATE: glEnableClientState(p->a[0]); if (p->a[0] != GL_VERTEX_ARRAY && p->a[0] != GL_TEXTURE_COORD_ARRAY) text_arrays_reset(); break;
		case OP_DISABLE_CLIENT_STATE: glDisableClientState(p->a[0]); if (p->a[0] != GL_VERTEX_ARRAY && p->a[0] != GL_TEXTURE_COORD_ARRAY) text_arrays_reset(); break;
		case OP_BIND_TEXTURE: {
			int u=filt_unit();
			if(p->a[0]==GL_TEXTURE_2D && u>=0) {
				if(filt.bound_ok[u] && filt.bound[u]==p->a[1]) { filt_skipped++; break; }
				filt.bound_ok[u]=1; filt.bound[u]=p->a[1];
			}
			use_unit(); glBindTexture(p->a[0],p->a[1]); filt_issued++; break;
		}
		case OP_ACTIVE_TEXTURE_ARB: case OP_ACTIVE_TEXTURE:
			if(filt.unit_ok && filt.unit==p->a[0]) { filt_skipped++; break; }
			filt.unit=p->a[0]; filt.unit_ok=1;
			if(in_begin || p->a[0]<GL_TEXTURE0 || p->a[0]>=GL_TEXTURE0+FILT_UNITS) { use_unit(); filt_issued++; }	// let GL refuse it
			break;
		case OP_TEX_ENVF: case OP_TEX_ENVI: {
			GLint v=p->op==OP_TEX_ENVF?(GLint)fbits(p->a[2]):(GLint)p->a[2];
			int u=filt_unit();
			if(p->a[0]==GL_TEXTURE_ENV && p->a[1]==GL_TEXTURE_ENV_MODE && u>=0) {
				if(filt.env_ok[u] && filt.env_mode[u]==v) { filt_skipped++; break; }
				filt.env_ok[u]=1; filt.env_mode[u]=v;
			}
			use_unit();
			if(p->op==OP_TEX_ENVF) glTexEnvf(p->a[0],p->a[1],fbits(p->a[2])); else glTexEnvi(p->a[0],p->a[1],(GLint)p->a[2]);
			filt_issued++; break;
		}
		case OP_MATRIX_MODE: glMatrixMode(p->a[0]); matrix_mode=p->a[0]; break;
		case OP_LOAD_IDENTITY: use_unit(); coordinates_move(); glLoadIdentity(); mat_identity(); break;
		case OP_PUSH_MATRIX: use_unit(); glPushMatrix(); mat_push(); break;
		case OP_POP_MATRIX: use_unit(); coordinates_move(); glPopMatrix(); mat_pop(); break;
		case OP_TRANSLATEF: {
			float x=fbits(p->a[0]),y=fbits(p->a[1]),z=fbits(p->a[2]);
			use_unit(); coordinates_move(); glTranslatef(x,y,z); mat_translate(x,y,z); break;
		}
		case OP_ROTATEF: {
			float a=fbits(p->a[0]),x=fbits(p->a[1]),y=fbits(p->a[2]),z=fbits(p->a[3]);
			use_unit(); coordinates_move(); glRotatef(a,x,y,z); mat_rotate(a,x,y,z); break;
		}
		case OP_SCALEF: {
			float x=fbits(p->a[0]),y=fbits(p->a[1]),z=fbits(p->a[2]);
			use_unit(); coordinates_move(); glScalef(x,y,z); mat_scale(x,y,z); break;
		}
		case OP_DEPTH_MASK: { int8_t v=(p->a[0]&0xff)!=0; if(filt.depthmask==v) { filt_skipped++; break; } filt.depthmask=v; glDepthMask((GLboolean)(p->a[0]&0xff)); filt_issued++; break; }
		case OP_COLOR_MASK: glColorMask(p->a[0]&0xff,p->a[1]&0xff,p->a[2]&0xff,p->a[3]&0xff); break;
		case OP_ALPHA_FUNC: if(filt.alpha_ok && filt.alpha_f==p->a[0] && filt.alpha_ref==p->a[1]) { filt_skipped++; break; } filt.alpha_ok=1; filt.alpha_f=p->a[0]; filt.alpha_ref=p->a[1]; glAlphaFunc(p->a[0],fbits(p->a[1])); filt_issued++; break;
		case OP_BLEND_FUNC: if(filt.blend_ok && filt.blend_s==p->a[0] && filt.blend_d==p->a[1]) { filt_skipped++; break; } filt.blend_ok=1; filt.blend_s=p->a[0]; filt.blend_d=p->a[1]; glBlendFunc(p->a[0],p->a[1]); filt_issued++; break;
		case OP_DEPTH_FUNC: if(filt.depthfunc_ok && filt.depthfunc==p->a[0]) { filt_skipped++; break; } filt.depthfunc_ok=1; filt.depthfunc=p->a[0]; glDepthFunc(p->a[0]); filt_issued++; break;
		case OP_CULL_FACE: if(filt.cullface_ok && filt.cullface==p->a[0]) { filt_skipped++; break; } filt.cullface_ok=1; filt.cullface=p->a[0]; glCullFace(p->a[0]); filt_issued++; break;
		case OP_FRONT_FACE: glFrontFace(p->a[0]); break;
		case OP_POLYGON_MODE: draw_state_polygon_mode(p->a[1]); glPolygonMode(p->a[0],p->a[1]); break;
		case OP_SHADE_MODEL: if(filt.shade_ok && filt.shade==p->a[0]) { filt_skipped++; break; } filt.shade_ok=1; filt.shade=p->a[0]; glShadeModel(p->a[0]); filt_issued++; break;
		case OP_HINT: glHint(p->a[0],p->a[1]); break;
		case OP_LINE_WIDTH: glLineWidth(fbits(p->a[0])); break;
		case OP_POINT_SIZE: glPointSize(fbits(p->a[0])); break;
		case OP_POLYGON_OFFSET: glPolygonOffset(fbits(p->a[0]),fbits(p->a[1])); break;
		case OP_TEX_PARAMETERI: use_unit(); glTexParameteri(p->a[0],p->a[1],(GLint)p->a[2]); break;
		case OP_TEX_PARAMETERF: use_unit(); glTexParameterf(p->a[0],p->a[1],fbits(p->a[2])); break;
		case OP_FOGF: glFogf(p->a[0],fbits(p->a[1])); break;
		case OP_FOGI: glFogi(p->a[0],(GLint)p->a[1]); break;
		// The last word can be an array-buffer offset or a guest address. The
		// host call captures the binding and client unit in effect at this point.
		case OP_VERTEX_POINTER: glVertexPointer((GLint)p->a[0],p->a[1],(GLsizei)p->a[2],G2H(p->a[3])); break;
		case OP_TEXCOORD_POINTER: glTexCoordPointer((GLint)p->a[0],p->a[1],(GLsizei)p->a[2],G2H(p->a[3])); break;
		case OP_VIEWPORT: glViewport((GLint)p->a[0],(GLint)p->a[1],(GLsizei)p->a[2],(GLsizei)p->a[3]); break;
		case OP_DEPTH_RANGE: glDepthRange(dbits(p->a[0],p->a[1]),dbits(p->a[2],p->a[3])); break;
		case OP_ORTHO: {
			double l=dbits(p[0].a[0],p[0].a[1]), r=dbits(p[0].a[2],p[0].a[3]);
			double b=dbits(p[1].a[0],p[1].a[1]), t=dbits(p[1].a[2],p[1].a[3]);
			double n=dbits(p[2].a[0],p[2].a[1]), fr=dbits(p[2].a[2],p[2].a[3]);
			use_unit(); coordinates_move(); glOrtho(l,r,b,t,n,fr); mat_ortho(l,r,b,t,n,fr);
			p += 2;
			break;
		}
		}
	}
	if (ahead) send_ahead();
	walls_close();
	use_unit();
	if (uploads_queued) lightmaps_done(), uploads_queued = 0;
	if(stats){double now=bstats_now();bstats_flushes++;bstats_total_cmds+=end-rec->commands;bstats_ns+=(uint64_t)((now-t0)*1e9);bstats_report(now);}
	rec->write=rec_base;
	rec->corner = H2G(rec->corners);
}

// Called before every ordinary host call; also drains the queue when full.
// Every hook below is a no-op unless this is Counter-Strike 1.6 or Half-Life: they run on every GL call.
static int batch_on(void) { return playing_goldsrc; }

void gl_batch_before(const char *name)
{
	if(!batch_on())return;
	if(!rec || !have_owner || !atomic_load(&rec->active))return;
	if(rec->write==rec_base)return;
	if(!on_main_thread())return;
	if(bstats_on())bstats_trigger(name);
	CGLContextObj current=CGLGetCurrentContext();
	if(current!=context)CGLSetCurrentContext(context);
	flush();
	if(current!=context)CGLSetCurrentContext(current);
}

int gl_batch_queue_upload(const uint32_t *args)
{
	if (!batch_on() || !rec || !have_owner || compiling_list || !atomic_load(&rec->active)) return 0;
	if (!on_main_thread() || CGLGetCurrentContext() != context) return 0;
	struct command *next = G2H(rec->write);
	struct strip strip;
	if (next >= rec->commands + CAPACITY || !lightmaps_take(args, &strip)) return 0;
	next->op = OP_UPLOAD;
	memcpy(next->a, &strip, sizeof strip);
	rec->write += sizeof *next;
	uploads_queued = 1;
	return 1;
}
// The texture now bound, or 0
static GLuint texture_bound(void)
{
	GLint texture = 0;
	const int u = filt_unit();
	if (filt.ctx == CGLGetCurrentContext() && u >= 0 && filt.bound_ok[u]) return filt.bound[u];
	glGetIntegerv(GL_TEXTURE_BINDING_2D, &texture);
	return (GLuint)texture;
}
void gl_batch_texture_changed(void)
{
	if (batch_on() && on_main_thread()) lightmaps_forget(texture_bound());
}

enum {
	GL_TR_NONE = 0,
	GL_TR_IS_ENABLED, GL_TR_GET_FLOATV,
	GL_TR_NEW_LIST, GL_TR_END_LIST,
	GL_TR_ENABLE, GL_TR_DISABLE, GL_TR_POLYGON_MODE,
	GL_TR_MATRIX_MODE, GL_TR_PUSH_MATRIX,
	// Matrix mutators (all call coordinates_move()):
	GL_TR_LOAD_IDENTITY, GL_TR_LOAD_MATRIXF, GL_TR_LOAD_MATRIXD,
	GL_TR_MULT_MATRIXF, GL_TR_MULT_MATRIXD,
	GL_TR_TRANSLATEF, GL_TR_TRANSLATED,
	GL_TR_SCALEF, GL_TR_SCALED,
	GL_TR_ROTATEF, GL_TR_ROTATED,
	GL_TR_FRUSTUM, GL_TR_ORTHO,
	GL_TR_POP_MATRIX, GL_TR_OTHER_MAT,
	// End matrix mutators
	GL_TR_POP_ATTRIB, GL_TR_CALL_LIST,
};

uint8_t gl_batch_tracked(const char *name)
{
	if (!strcmp(name, "_glIsEnabled")) return GL_TR_IS_ENABLED;
	if (!strcmp(name, "_glGetFloatv")) return GL_TR_GET_FLOATV;
	if (!strcmp(name, "_glNewList")) return GL_TR_NEW_LIST;
	if (!strcmp(name, "_glEndList")) return GL_TR_END_LIST;
	if (!strcmp(name, "_glEnable")) return GL_TR_ENABLE;
	if (!strcmp(name, "_glDisable")) return GL_TR_DISABLE;
	if (!strcmp(name, "_glPolygonMode")) return GL_TR_POLYGON_MODE;
	if (!strcmp(name, "_glMatrixMode")) return GL_TR_MATRIX_MODE;
	if (!strcmp(name, "_glPushMatrix")) return GL_TR_PUSH_MATRIX;
	if (!strcmp(name, "_glLoadIdentity")) return GL_TR_LOAD_IDENTITY;
	if (!strcmp(name, "_glLoadMatrixf")) return GL_TR_LOAD_MATRIXF;
	if (!strcmp(name, "_glLoadMatrixd")) return GL_TR_LOAD_MATRIXD;
	if (!strcmp(name, "_glMultMatrixf")) return GL_TR_MULT_MATRIXF;
	if (!strcmp(name, "_glMultMatrixd")) return GL_TR_MULT_MATRIXD;
	if (!strcmp(name, "_glTranslatef")) return GL_TR_TRANSLATEF;
	if (!strcmp(name, "_glTranslated")) return GL_TR_TRANSLATED;
	if (!strcmp(name, "_glScalef")) return GL_TR_SCALEF;
	if (!strcmp(name, "_glScaled")) return GL_TR_SCALED;
	if (!strcmp(name, "_glRotatef")) return GL_TR_ROTATEF;
	if (!strcmp(name, "_glRotated")) return GL_TR_ROTATED;
	if (!strcmp(name, "_glFrustum")) return GL_TR_FRUSTUM;
	if (!strcmp(name, "_glOrtho")) return GL_TR_ORTHO;
	if (!strcmp(name, "_glPopMatrix")) return GL_TR_POP_MATRIX;
	if (matrix_mutator(name)) return GL_TR_OTHER_MAT;
	if (!strcmp(name, "_glPopAttrib")) return GL_TR_POP_ATTRIB;
	if (!strcmp(name, "_glCallList") || !strcmp(name, "_glCallLists")) return GL_TR_CALL_LIST;
	return GL_TR_NONE;
}

// Serve repeated fog/matrix queries without a round-trip into the GL engine.
int gl_state_cache_query(const struct hfn *h,const uint32_t *args,uint32_t *out)
{
	if(!batch_on())return 0;
	if(h->gl_tracked==GL_TR_IS_ENABLED) {
		if(args[0]==GL_FOG && on_main_thread()) {
			cache_use(CGLGetCurrentContext());
			if(fog_valid) { *out=(uint32_t)fog_value; return 1; }
		}
	} else if(h->gl_tracked==GL_TR_GET_FLOATV) {
		if((args[0]==GL_MODELVIEW_MATRIX || args[0]==GL_PROJECTION_MATRIX) && on_main_thread()) {
			cache_use(CGLGetCurrentContext());
			struct matstack *s=args[0]==GL_MODELVIEW_MATRIX?&mvstack:&pjstack;
			if(s->valid[s->top]) {
				memcpy(G2H(args[1]),s->m[s->top],16*sizeof(float));
				return 1;
			}
		}
	}
	return 0;
}

static int pure_gl_call(const char *n)
{
	static const char *const pure[]={"_glDrawArrays","_glDrawElements","_glDrawRangeElements","_glIsEnabled",
		"_glGetFloatv","_glGetIntegerv","_glGetBooleanv","_glGetError","_glVertexPointer","_glTexCoordPointer",
		"_glColorPointer","_glNormalPointer","_glClientActiveTextureARB","_glClientActiveTexture","_glFinish",
		"_glFlush","_glReadPixels","_glClear","_glClearColor","_glViewport","_glScissor","_glLoadMatrixf",
		"_glLoadMatrixd","_glMultMatrixf","_glMultMatrixd","_glTexImage2D","_glTexSubImage2D","_glGetString",
		"_glColorTableEXT","_glLockArraysEXT","_glUnlockArraysEXT","_glPixelStorei","_glLightfv","_glLightModelfv",
		"_glFogfv","_glFogiv","_glOrtho","_glFrustum","_glDepthRange","_glGenTextures","_glPixelStoref"};
	for(unsigned i=0;i<sizeof pure/sizeof pure[0];i++) if(!strcmp(n,pure[i])) return 1;
	return 0;
}

// Decided once per call name, so ordinary host calls compare no strings.
enum { GL_KEEPS_FILTER=1, GL_KEEPS_ARRAYS=2, GL_TRACKED=4, GL_KEEPS_TEXTURES=8, GL_CHANGES_TEXTURES=32 };	// and GL_LEAVES_QUEUE
uint8_t gl_batch_class(const char *name)
{
	// Beyond the calls that leave the filtered state alone, these cannot change
	// which client arrays are enabled, the array buffer or the program.
	static const char *const keeps[]={"_glOrtho","_glFrustum","_glDepthRange","_glMatrixMode","_glLoadIdentity",
		"_glPushMatrix","_glPopMatrix","_glPushAttrib","_glPopAttrib","_glGenTextures","_glDeleteTextures",
		"_glBindTexture","_glEnable","_glDisable","_glTexEnvf","_glTexEnvi","_glTexParameterf","_glTexParameteri",
		"_glCopyTexImage2D","_glCopyTexSubImage2D","_glPixelStoref","_glBindFramebufferEXT","_glBindFramebuffer",
		"_glBlitFramebufferEXT","_glBlitFramebuffer"};
	static const char *const tracked[]={"_glNewList","_glEndList","_glIsEnabled","_glGetFloatv","_glEnable","_glDisable",
		"_glMatrixMode","_glPushMatrix","_glPopAttrib","_glCallList","_glCallLists","_glPolygonMode"};
	uint8_t c=pure_gl_call(name)?GL_KEEPS_FILTER:0;
	if(c && strncmp(name,"_glClientActiveTexture",22)) c|=GL_KEEPS_ARRAYS;
	for(unsigned i=0;i<sizeof keeps/sizeof keeps[0];i++) if(!strcmp(name,keeps[i])) c|=GL_KEEPS_ARRAYS;
	for(unsigned i=0;i<sizeof tracked/sizeof tracked[0];i++) if(!strcmp(name,tracked[i])) c|=GL_TRACKED;
	if(matrix_mutator(name)) c|=GL_TRACKED;
	// These cannot change what is in a texture, or say so themselves
	static const char *const others[]={"_glTexImage2D","_glDeleteTextures","_glBindTexture","_glEnable","_glDisable",
		"_glTexEnvf","_glTexEnvi","_glTexParameterf","_glTexParameteri","_glMatrixMode","_glLoadIdentity","_glPushMatrix",
		"_glPopMatrix","_glPushAttrib","_glPopAttrib","_glBegin","_glEnd","_glUseProgram","_glUseProgramObjectARB",
		"_glBindFramebufferEXT","_glBindFramebuffer","_glBlitFramebufferEXT","_glBlitFramebuffer"};
	if(pure_gl_call(name)) c|=GL_KEEPS_TEXTURES;
	for(unsigned i=0;i<sizeof others/sizeof others[0];i++) if(!strcmp(name,others[i])) c|=GL_KEEPS_TEXTURES;
	for(unsigned i=0;i<NOPS;i++) if(!strcmp(name,ops[i].name)) c|=GL_KEEPS_TEXTURES;
	if((strstr(name,"TexImage") && !strstr(name,"Get")) || strstr(name,"TexStorage") || strstr(name,"_gluBuild") ||
	   !strcmp(name,"_glDeleteTextures") || strstr(name,"_glFramebufferTexture") || strstr(name,"_glUseProgram")) c|=GL_CHANGES_TEXTURES;
	if(!strcmp(name,"_glTexSubImage2D") || !strcmp(name,"_glTexSubImage2DEXT") || !strcmp(name,"_exp2")) c|=GL_LEAVES_QUEUE;
	if(strncmp(name,"_gl",3)) {
		// Pure CPU/math/string/audio host functions that never call GL, never change
		// the CGL context, and never invoke guest callbacks. Keeping the GL command
		// queue open across them avoids breaking up wall, text, and run batches.
		static const char *const pure_exact[]={
			"sin (first time)","cos (first time)",
			"maskrune (not ASCII)","mbstowcs (not ASCII)",
			"tolower (not ASCII)","toupper (not ASCII)",
			"mac32_client_rotation_bones","mac32_client_child_matrices",
			"mac32_goldsrc_angle_vectors",
			"__Z11AngleMatrixPKfPA4_f","__Z15AngleQuaternionPfS_",
			"__Z15QuaternionSlerpPfS_fS_",
			"__ZN20CStudioModelRenderer16StudioSlerpBonesEPA4_fPA3_fS1_S3_f",
			"_CGRectIntersection","_CGRectIsEmpty","_CGRectIsNull","_CGRectUnion",
			"_sscanf","_sprintf","_snprintf","___snprintf_chk","_vsnprintf","___vsnprintf_chk",
			"_mbstowcs","_wcstombs","___maskrune","___toupper","___tolower",
			"_atoi","_atof","_strtol","_strtoul","_strtod","_gettimeofday","_clock_gettime",
			"_sin","_cos","_tan","_asin","_acos","_atan","_atan2","_sqrt","_pow","_floor","_ceil","_fmod","_exp","_log","_log10",
		};
		static const char *const pure_prefixes[]={
			"_str","_mem","_wcs","_al","_alc","_pthread_mutex_","_pthread_cond_",
		};
		int pure=0;
		for(unsigned i=0;i<sizeof pure_exact/sizeof pure_exact[0];i++)
			if(!strcmp(name,pure_exact[i])) { pure=1; break; }
		if(!pure) for(unsigned i=0;i<sizeof pure_prefixes/sizeof pure_prefixes[0];i++)
			if(!strncmp(name,pure_prefixes[i],strlen(pure_prefixes[i]))) { pure=1; break; }
		if(pure) c|=GL_LEAVES_QUEUE|GL_NO_CTX_CHANGE;
		else if(!strncmp(name,"mac32_native_",13) || !strncmp(name,"mac32_client_",13) ||
		        !strncmp(name,"mac32_measure_",14))
			c|=GL_NO_CTX_CHANGE;
	}
	return c;
}

// What light maps need to know: sizes, names that go and shaders
static void texture_call(const char *name, const uint32_t *args)
{
	if (strstr(name, "_glUseProgram")) shader = args[0] != 0;
	else if (!strcmp(name, "_glDeleteTextures")) {
		const GLuint *textures = G2H(args[1]);
		for (GLint i = 0; args[1] && i < (GLint)args[0]; ++i) lightmaps_sized(textures[i], 0, 0);
		gl_upload_names_freed();
	} else if (!strcmp(name, "_glFramebufferTexture2D") || !strcmp(name, "_glFramebufferTexture2DEXT")) lightmaps_sized(args[3], 0, 0);
	else if (!strcmp(name, "_glTexImage2D")) {
		if (args[0] == GL_TEXTURE_2D && !args[1]) {
			lightmaps_sized(texture_bound(), (int)args[3], (int)args[4]);
			if (args[7] == GL_UNSIGNED_BYTE && args[8] && gl_upload_plain()) lightmaps_made(texture_bound(), args[8], args[6]);
		}
	} else lightmaps_sized(texture_bound(), 0, 0);
}

void gl_batch_after(const struct hfn *h,const uint32_t *args,uint32_t result)
{
	if(!batch_on())return;
	if(!on_main_thread()) {
		if(h->gl && (h->gl_class&(GL_KEEPS_FILTER|GL_KEEPS_ARRAYS))!=(GL_KEEPS_FILTER|GL_KEEPS_ARRAYS)) atomic_store(&filt_foreign,1);
		return;
	}
	if(h->gl && !(h->gl_class&GL_KEEPS_FILTER)) filt_reset();
	if(h->gl && !(h->gl_class&GL_KEEPS_ARRAYS)) unknown_gl_call();
	const char *name=h->name;
	if(h->gl && !(h->gl_class&GL_KEEPS_TEXTURES)) lightmaps_forget(0);
	if(h->gl && h->gl_class&GL_CHANGES_TEXTURES) texture_call(name,args);
	if(h->gl && h->gl_tracked) {
		cache_use(CGLGetCurrentContext());
		const uint8_t tr = h->gl_tracked;
		if(tr >= GL_TR_LOAD_IDENTITY && tr <= GL_TR_OTHER_MAT) coordinates_move();
		if(tr == GL_TR_NEW_LIST) {
			compiling_list=args[1]!=0;
			compiling_executes=args[1]==GL_COMPILE_AND_EXECUTE;
		}
		int executes=!compiling_list || compiling_executes;
		switch(tr) {
		case GL_TR_IS_ENABLED:
			if(args[0]==GL_FOG) { fog_valid=1; fog_value=(int)(result&0xff); }
			break;
		case GL_TR_GET_FLOATV: {
			struct matstack *ms=args[0]==GL_MODELVIEW_MATRIX?&mvstack:
			                    args[0]==GL_PROJECTION_MATRIX?&pjstack:NULL;
			if(ms && ms->top>=0 && ms->top<MAT_DEPTH) {
				memcpy(ms->m[ms->top],G2H(args[1]),16*sizeof(float));
				ms->valid[ms->top]=1;
			}
			break;
		}
		case GL_TR_ENABLE:
		case GL_TR_DISABLE:
			if(args[0]==GL_FOG && executes) note_fog_enable(tr==GL_TR_ENABLE);
			draw_state_enable(args[0]);
			break;
		case GL_TR_POLYGON_MODE:
			draw_state_polygon_mode(args[1]);
			break;
		case GL_TR_MATRIX_MODE:
			if(executes) matrix_mode=args[0];
			break;
		case GL_TR_LOAD_IDENTITY:
			if(executes) mat_identity();
			break;
		case GL_TR_LOAD_MATRIXF:
			if(executes) mat_load(G2H(args[0]));
			break;
		case GL_TR_LOAD_MATRIXD:
			if(executes) { const double *d=G2H(args[0]); float v[16]; for(int i=0;i<16;i++)v[i]=(float)d[i]; mat_load(v); }
			break;
		case GL_TR_MULT_MATRIXF:
			if(executes) mat_mul(G2H(args[0]));
			break;
		case GL_TR_MULT_MATRIXD:
			if(executes) { const double *d=G2H(args[0]); float v[16]; for(int i=0;i<16;i++)v[i]=(float)d[i]; mat_mul(v); }
			break;
		case GL_TR_TRANSLATEF:
			if(executes) mat_translate(fbits(args[0]),fbits(args[1]),fbits(args[2]));
			break;
		case GL_TR_TRANSLATED:
			if(executes) mat_translate((float)dbits(args[0],args[1]),(float)dbits(args[2],args[3]),(float)dbits(args[4],args[5]));
			break;
		case GL_TR_SCALEF:
			if(executes) mat_scale(fbits(args[0]),fbits(args[1]),fbits(args[2]));
			break;
		case GL_TR_SCALED:
			if(executes) mat_scale((float)dbits(args[0],args[1]),(float)dbits(args[2],args[3]),(float)dbits(args[4],args[5]));
			break;
		case GL_TR_ROTATEF:
			if(executes) mat_rotate(fbits(args[0]),fbits(args[1]),fbits(args[2]),fbits(args[3]));
			break;
		case GL_TR_ROTATED:
			if(executes) mat_rotate((float)dbits(args[0],args[1]),(float)dbits(args[2],args[3]),(float)dbits(args[4],args[5]),(float)dbits(args[6],args[7]));
			break;
		case GL_TR_FRUSTUM:
			if(executes) mat_frustum(dbits(args[0],args[1]),dbits(args[2],args[3]),dbits(args[4],args[5]),dbits(args[6],args[7]),dbits(args[8],args[9]),dbits(args[10],args[11]));
			break;
		case GL_TR_ORTHO:
			if(executes) mat_ortho(dbits(args[0],args[1]),dbits(args[2],args[3]),dbits(args[4],args[5]),dbits(args[6],args[7]),dbits(args[8],args[9]),dbits(args[10],args[11]));
			break;
		case GL_TR_PUSH_MATRIX:
			if(executes) mat_push();
			break;
		case GL_TR_POP_MATRIX:
			if(executes) mat_pop();
			break;
		case GL_TR_OTHER_MAT:
			if(executes) mat_invalidate_active();
			break;
		case GL_TR_POP_ATTRIB:
		case GL_TR_CALL_LIST:
			draw_state_changed();
			if(executes) {
				// Either can restore another matrix mode; only a list can change the matrices.
				invalidate_fog();
				matrix_mode=0;
				if(tr == GL_TR_CALL_LIST) mat_invalidate_all();
			}
			break;
		case GL_TR_END_LIST:
			compiling_list=0; compiling_executes=0;
			break;
		default:
			break;
		}
	}
	if(!rec)return;
	if(!have_owner) {
		g32 lo=0,hi=0; cpu_guest_stack_bounds(&lo,&hi);
		if(lo<hi) { rec->stack_lo=lo; rec->stack_hi=hi; have_owner=1; }
	}
	if(compiling_list) {
		if(atomic_exchange(&rec->active,0)) context=NULL;
		return;
	}
	CGLContextObj current=CGLGetCurrentContext();
	if(atomic_load(&rec->active) && current!=context) {
		atomic_store(&rec->active,0);
		context=NULL;
	}
	if(!atomic_load(&rec->active) && h->gl && current && have_owner && rec->stack_lo<rec->stack_hi) {
		context=current;
		atomic_store(&rec->active,1);
	}
}

// Emit only caller-saved register operations. Guest stack range gates recording
// to the owner thread; vector data is copied now, before the caller can reuse it.
g32 gl_batch_stub(const char *name,g32 fallback)
{
	if(!batch_on())return fallback;
	unsigned op;
	for(op=0;op<NOPS;op++)if(!strcmp(name,ops[op].name))break;
	if(op==NOPS)return fallback;
	if(!rec) {
		if(getenv("MAC32_GL_BATCH_STATS")) atexit(filt_dump);
		rec=G2H(low_pages(sizeof *rec,PROT_READ|PROT_WRITE));
		rec_base=H2G(rec->commands);
		rec->write=rec_base;
		rec->corner = H2G(rec->corners);
	}
	g32 code=low_pages(256,PROT_READ|PROT_WRITE|PROT_EXEC);
	uint8_t *base=G2H(code),*p=base,*branches[4];
#define BYTE(x) (*p++=(x))
#define IMM(x) do { uint32_t v=(x);memcpy(p,&v,4);p+=4; } while(0)
#define BRANCH(i,cc) do { BYTE(0x0f);BYTE(cc);branches[i]=p;IMM(0); } while(0)
	BYTE(0x89);BYTE(0xe0);                         // mov eax,esp
	BYTE(0x3b);BYTE(0x05);IMM(H2G(&rec->stack_lo)); // cmp eax,[stack_lo]
	BRANCH(0,0x82);                              // jb fallback
	BYTE(0x3b);BYTE(0x05);IMM(H2G(&rec->stack_hi));
	BRANCH(1,0x83);                              // jae fallback
	BYTE(0x83);BYTE(0x3d);IMM(H2G(&rec->active));BYTE(1);
	BRANCH(2,0x85);                              // jne fallback
	const unsigned slots = ops[op].words > 4 ? (ops[op].words + 3) / 4 : 1;
	BYTE(0xa1);IMM(H2G(&rec->write));             // mov eax,[write]
	BYTE(0x3d);IMM(H2G(rec->commands+CAPACITY-(slots-1)));
	BRANCH(3,0x83);
	BYTE(0xc7);BYTE(0x00);IMM(op);                // mov [eax],op
	if(ops[op].bytes) {
		BYTE(0x8b);BYTE(0x54);BYTE(0x24);BYTE(4); // mov edx,[esp+4]
		BYTE(0xc7);BYTE(0x40);BYTE(4);IMM(0); // zero the packed color word
		for(unsigned i=0;i<ops[op].bytes;i++) {
			BYTE(0x0f);BYTE(0xb6);BYTE(0x4a);BYTE(i); // movzx ecx,byte [edx+i]
			BYTE(0x88);BYTE(0x48);BYTE(4+i); // mov [eax+4+i],cl
		}
	} else {
	if(ops[op].vector) { BYTE(0x8b);BYTE(0x54);BYTE(0x24);BYTE(4); }
	for(unsigned i=0;i<ops[op].words;i++) {
		unsigned dst = (i / 4) * sizeof(struct command) + 4 + (i % 4) * 4;
		if(ops[op].vector) { BYTE(0x8b);BYTE(0x4a);BYTE(i*4); } // mov ecx,[edx+i*4]
		else { BYTE(0x8b);BYTE(0x4c);BYTE(0x24);BYTE(4+i*4); }
		BYTE(0x89);BYTE(0x48);BYTE(dst);         // mov [eax+dst],ecx
	}
	}
	BYTE(0x83);BYTE(0xc0);BYTE(sizeof(struct command) * slots);
	BYTE(0xa3);IMM(H2G(&rec->write));BYTE(0xc3);
	for(unsigned i=0;i<4;i++) { int32_t rel=p-(branches[i]+4);memcpy(branches[i],&rel,4); }
	BYTE(0xe9);IMM(fallback-(code+(g32)(p-base)+4));
#undef BYTE
#undef IMM
#undef BRANCH
	return code;
}

g32 gl_batch_vgui_text_stub(void)
{
	if (!rec || !batch_on()) return 0;
	g32 code = low_pages(256, PROT_READ | PROT_WRITE | PROT_EXEC);
	uint8_t *p = G2H(code), *branches[4], *loop;
#define BYTE(x) (*p++ = (x))
#define IMM(x) do { uint32_t v = (x); memcpy(p, &v, 4); p += 4; } while (0)
#define JCC(i, op) do { BYTE(op); branches[i] = p++; } while (0)
	BYTE(0x89); BYTE(0xe0);                         // mov eax,esp
	BYTE(0x3b); BYTE(0x05); IMM(H2G(&rec->stack_lo)); // cmp eax,[stack_lo]
	JCC(0, 0x72);                                 // jb fallback
	BYTE(0x3b); BYTE(0x05); IMM(H2G(&rec->stack_hi));
	JCC(1, 0x73);                                 // jae fallback
	BYTE(0x83); BYTE(0x3d); IMM(H2G(&rec->active)); BYTE(1);
	JCC(2, 0x75);                                 // jne fallback
	BYTE(0xa1); IMM(H2G(&rec->write));              // mov eax,[write]
	BYTE(0x6b); BYTE(0x54); BYTE(0x24); BYTE(12); BYTE(sizeof(struct vgui_text_record)); // imul edx,[esp+12],size
	BYTE(0x01); BYTE(0xc2);                         // add edx,eax
	BYTE(0x81); BYTE(0xfa); IMM(H2G(rec->commands + CAPACITY)); // cmp edx,end
	JCC(3, 0x77);                                 // ja fallback
	BYTE(0x8b); BYTE(0x54); BYTE(0x24); BYTE(4);    // mov edx,[esp+4]
	loop = p;
	BYTE(0xc7); BYTE(0x00); IMM(OP_VGUI_TEXT);      // mov [eax],op
	BYTE(0x8b); BYTE(0x4c); BYTE(0x24); BYTE(8);    // mov ecx,[esp+8]
	BYTE(0x89); BYTE(0x48); BYTE(4);                // mov [eax+4],ecx
	BYTE(0x8b); BYTE(0x4c); BYTE(0x24); BYTE(4);    // mov ecx,[esp+4]
	BYTE(0x89); BYTE(0x48); BYTE(8);                // mov [eax+8],ecx
	for (unsigned i = 0; i < 4; ++i) {
		BYTE(0x0f); BYTE(0x10); BYTE(0x42); BYTE(16 * i);       // movups xmm0,[edx+i*16]
		BYTE(0x0f); BYTE(0x11); BYTE(0x40); BYTE(16 + 16 * i);  // movups [eax+16+i*16],xmm0
	}
	BYTE(0x83); BYTE(0xc2); BYTE(64);               // next quad
	BYTE(0x83); BYTE(0xc0); BYTE(sizeof(struct vgui_text_record));
	BYTE(0xff); BYTE(0x4c); BYTE(0x24); BYTE(12);   // dec [esp+12]
	BYTE(0x75); p++; p[-1] = loop - p;              // jnz loop
	BYTE(0xa3); IMM(H2G(&rec->write));               // mov [write],eax
	BYTE(0xb8); IMM(1); BYTE(0xc3);                  // return 1
	for (unsigned i = 0; i < 4; ++i) *branches[i] = p - (branches[i] + 1);
	BYTE(0x31); BYTE(0xc0); BYTE(0xc3);             // return 0, queue untouched
#undef JCC
#undef IMM
#undef BYTE
	return code;
}

int gl_batch_wall_queue(struct gl_wall_queue *queue)
{
	if (!rec) return 0;
	*queue = (struct gl_wall_queue) {
		.stack_lo = H2G(&rec->stack_lo), .stack_hi = H2G(&rec->stack_hi), .active = H2G(&rec->active),
		.write = H2G(&rec->write), .end = H2G(rec->commands + CAPACITY),
		.corner = H2G(&rec->corner), .last_corner = H2G(rec->corners + CORNERS - WALL_CORNERS),
		.opcode = OP_WALL, .water = OP_WATER,
	};
	return 1;
}

static int test_array_pointers(GLuint buffer)
{
	g32 bind=host_lookup("_glBindBuffer"),unit=host_lookup("_glClientActiveTexture");
	g32 vertex=host_lookup("_glVertexPointer"),texcoord=host_lookup("_glTexCoordPointer");
	g32 draw=host_lookup("_glDrawArrays");
	g32 data=gcalloc(3,sizeof(GLfloat));
	int ok=1;

	// A buffer offset of zero must be recorded without dereferencing it.
	gcall(texcoord,4,2,GL_FLOAT,0,0);
	gcall(vertex,4,3,GL_FLOAT,0,0);
	if(batch_on() && (!rec || rec->write!=rec_base+2*sizeof(struct command)))ok=0;
	gcall(bind,2,GL_ARRAY_BUFFER,0);
	GLint vertex_buffer=0,texcoord_buffer=0;
	glGetIntegerv(GL_VERTEX_ARRAY_BUFFER_BINDING,&vertex_buffer);
	glGetIntegerv(GL_TEXTURE_COORD_ARRAY_BUFFER_BINDING,&texcoord_buffer);
	if(vertex_buffer!=(GLint)buffer || texcoord_buffer!=(GLint)buffer)ok=0;

	gcall(texcoord,4,2,GL_FLOAT,0,data);
	gcall(unit,1,GL_TEXTURE0);
	gcall(texcoord,4,2,GL_FLOAT,0,data+sizeof(GLfloat));
	gcall(unit,1,GL_TEXTURE1);
	void *pointer=NULL;
	glGetPointerv(GL_TEXTURE_COORD_ARRAY_POINTER,&pointer);
	if(pointer!=G2H(data))ok=0;
	gcall(unit,1,GL_TEXTURE0);
	glGetPointerv(GL_TEXTURE_COORD_ARRAY_POINTER,&pointer);
	if(pointer!=G2H(data+sizeof(GLfloat)))ok=0;

	gcall(vertex,4,3,GL_FLOAT,0,data);
	gcall(draw,3,GL_POINTS,0,0);
	glGetPointerv(GL_VERTEX_ARRAY_POINTER,&pointer);
	glGetIntegerv(GL_VERTEX_ARRAY_BUFFER_BINDING,&vertex_buffer);
	if(pointer!=G2H(data) || vertex_buffer || (rec && rec->write!=rec_base))ok=0;
	if(glGetError()!=GL_NO_ERROR)ok=0;
	glVertexPointer(3,GL_FLOAT,0,NULL);
	glTexCoordPointer(2,GL_FLOAT,0,NULL);
	gcall(unit,1,GL_TEXTURE1);
	glTexCoordPointer(2,GL_FLOAT,0,NULL);
	gfree(data);
	if(!ok)fprintf(stderr,"GL array pointer batching or ordering failed\n");
	return ok;
}

static int test_vgui_text(void)
{
	if (!rec) return 1;
	const float quads[2][4][4] = {
		{{0,0,-1,-1}, {1,0,0.5,-1}, {1,1,0.5,0.5}, {0,1,-1,0.5}},
		{{0,0,-0.5,-0.5}, {1,0,1,-0.5}, {1,1,1,1}, {0,1,-0.5,1}},
	};
	const uint32_t color = 0x80e169b8;
	const uint8_t atlas[] = {255,153,85,255, 115,255,155,205,
	                         85,102,255,172, 238,187,255,225};
	GLuint texture;
	glGenTextures(1, &texture);
	gcall(host_lookup("_glActiveTexture"), 1, GL_TEXTURE0);
	gcall(host_lookup("_glBindTexture"), 2, GL_TEXTURE_2D, texture);
	gcall(host_lookup("_glFinish"), 0);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 2, 2, 0, GL_RGBA, GL_UNSIGNED_BYTE, atlas);
	glClientActiveTexture(GL_TEXTURE1);
	glDisableClientState(GL_TEXTURE_COORD_ARRAY);
	glClientActiveTexture(GL_TEXTURE0);
	glDisableClientState(GL_COLOR_ARRAY);

	uint8_t pixels[2][16 * 16 * 4];
	glClear(GL_COLOR_BUFFER_BIT);
	for (unsigned i = 0; i < 2; ++i) {
		glEnableClientState(GL_VERTEX_ARRAY);
		glEnableClientState(GL_TEXTURE_COORD_ARRAY);
		glEnable(GL_TEXTURE_2D);
		glEnable(GL_BLEND);
		glTexEnvf(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
		glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
		glColor4ub(0xb8, 0x69, 0xe1, 0x80);
		glVertexPointer(2, GL_FLOAT, sizeof quads[i][0], &quads[i][0][2]);
		glTexCoordPointer(2, GL_FLOAT, sizeof quads[i][0], &quads[i][0][0]);
		glDrawArrays(GL_QUADS, 0, 4);
		glDisable(GL_BLEND);
	}
	glReadPixels(0, 0, 16, 16, GL_RGBA, GL_UNSIGNED_BYTE, pixels[0]);

	glClear(GL_COLOR_BUFFER_BIT);
	g32 original = gcalloc(1, sizeof quads[0]);
	g32 record = gl_batch_vgui_text_stub();
	for (unsigned i = 0; i < 2; ++i) {
		memcpy(G2H(original), quads[i], sizeof quads[i]);
		if (!gcall(record, 3, original, color, 1)) {
			gfree(original);
			glDeleteTextures(1, &texture);
			return 0;
		}
	}
	text_arrays_reset();
	const struct command *end = G2H(rec->write);
	const struct command *next = vgui_text_draw(rec->commands, end, 0);
	rec->write = rec_base;
	glReadPixels(0, 0, 16, 16, GL_RGBA, GL_UNSIGNED_BYTE, pixels[1]);
	void *vertex, *uv;
	glGetPointerv(GL_VERTEX_ARRAY_POINTER, &vertex);
	glGetPointerv(GL_TEXTURE_COORD_ARRAY_POINTER, &uv);
	int ok = next == end && text_arrays.can_merge == 1 && pixels[0][0] != 0 &&
	         !memcmp(pixels[0], pixels[1], sizeof pixels[0]) &&
	         vertex == G2H(original + 8) && uv == G2H(original) &&
	         !glIsEnabled(GL_BLEND) && glGetError() == GL_NO_ERROR;
	struct command *second = rec->commands + VGUI_TEXT_SLOTS;
	second->a[0] ^= 1;
	if (vgui_text_draw(rec->commands, end, 0) != second) ok = 0;
	second->a[0] ^= 1;
	memmove(second + 1, second, VGUI_TEXT_SLOTS * sizeof *second);
	*second = (struct command){OP_BIND_TEXTURE, {GL_TEXTURE_2D, texture}};
	if (vgui_text_draw(rec->commands, end + 1, 0) != end + 1) ok = 0;
	second->a[1] = 0;
	if (vgui_text_draw(rec->commands, end + 1, 0) != second) ok = 0;
	// A whole string in one call draws the same as its letters one by one.
	rec->write = rec_base;
	g32 both = gcalloc(1, sizeof quads);
	memcpy(G2H(both), quads, sizeof quads);
	glClear(GL_COLOR_BUFFER_BIT);
	if (!gcall(record, 3, both, color, 2)) ok = 0;
	end = G2H(rec->write);
	if (end != rec->commands + 2 * VGUI_TEXT_SLOTS || vgui_text_draw(rec->commands, end, 0) != end) ok = 0;
	rec->write = rec_base;
	memset(pixels[1], 0, sizeof pixels[1]);
	glReadPixels(0, 0, 16, 16, GL_RGBA, GL_UNSIGNED_BYTE, pixels[1]);
	if (memcmp(pixels[0], pixels[1], sizeof pixels[0])) ok = 0;
	gfree(both);
	gfree(original);
	glDeleteTextures(1, &texture);
	return ok && glGetError() == GL_NO_ERROR;
}

// Optional offscreen test, run through the same guest stubs used by games.
// The guest's strip updates must leave exactly the bytes it passed, including
// updates that overwrite each other between draws and ones with unusual unpack
// state or a buffer of the guest's own, whether or not uploads are streamed.
static int test_uploads(void)
{
	enum { SIDE = 128, BYTES = SIDE * SIDE * 4 };
	static uint8_t want[BYTES], got[BYTES];
	g32 upload = host_lookup("_glTexSubImage2D"), store = host_lookup("_glPixelStorei"), bind = host_lookup("_glBindBuffer");
	g32 source = gcalloc(1, BYTES + 64);
	uint8_t *pixels = G2H(source);
	GLuint texture, own;
	GLint previous = 0, unbound = -1;
	int ok = 1;
	glGetIntegerv(GL_TEXTURE_BINDING_2D, &previous);
	glGenTextures(1, &texture); glBindTexture(GL_TEXTURE_2D, texture);
	filt_reset();
	memset(want, 7, sizeof want);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, SIDE, SIDE, 0, GL_RGBA, GL_UNSIGNED_BYTE, want);
	uint32_t seed = 1;
	for (unsigned n = 0; n < 300; n++) {
		uint32_t top = (seed = seed * 1103515245 + 12345) >> 16 & 127, height = 1 + ((seed >> 8) % (SIDE - top));
		for (unsigned i = 0; i < height * SIDE * 4; i++) pixels[i] = (uint8_t)((seed = seed * 1103515245 + 12345) >> 16);
		gcall(upload, 9, GL_TEXTURE_2D, 0, 0, top, SIDE, height, GL_RGBA, GL_UNSIGNED_BYTE, source);
		memcpy(want + top * SIDE * 4, pixels, height * SIDE * 4);
		memset(pixels, 0, height * SIDE * 4);	// the guest may reuse its memory at once
	}
	// a sub-rectangle read with a row length and skips
	for (unsigned i = 0; i < BYTES; i++) pixels[i] = (uint8_t)(i * 31 >> 3);
	gcall(store, 2, GL_UNPACK_ROW_LENGTH, SIDE); gcall(store, 2, GL_UNPACK_SKIP_PIXELS, 5);
	gcall(upload, 9, GL_TEXTURE_2D, 0, 10, 20, 30, 40, GL_RGBA, GL_UNSIGNED_BYTE, source);
	gcall(store, 2, GL_UNPACK_ROW_LENGTH, 0); gcall(store, 2, GL_UNPACK_SKIP_PIXELS, 0);
	for (unsigned y = 0; y < 40; y++) memcpy(want + ((20 + y) * SIDE + 10) * 4, pixels + (y * SIDE + 5) * 4, 30 * 4);
	// the guest's own pixel buffer: the last argument is an offset into it
	glGenBuffers(1, &own);
	gcall(bind, 2, GL_PIXEL_UNPACK_BUFFER, own);
	glBufferData(GL_PIXEL_UNPACK_BUFFER, BYTES, pixels, GL_STATIC_DRAW);
	gcall(upload, 9, GL_TEXTURE_2D, 0, 0, 100, SIDE, 4, GL_RGBA, GL_UNSIGNED_BYTE, 256);
	gcall(bind, 2, GL_PIXEL_UNPACK_BUFFER, 0);
	memcpy(want + 100 * SIDE * 4, pixels + 256, 4 * SIDE * 4);
	gcall(upload, 9, GL_TEXTURE_2D, 0, 0, 0, SIDE, 1, GL_RGBA, GL_UNSIGNED_BYTE, source);
	memcpy(want, pixels, SIDE * 4);
	gcall(host_lookup("_glFinish"), 0);		// draws the queue
	glGetIntegerv(GL_PIXEL_UNPACK_BUFFER_BINDING, &unbound);
	glGetTexImage(GL_TEXTURE_2D, 0, GL_RGBA, GL_UNSIGNED_BYTE, got);
	for (unsigned i = 0; ok && i < BYTES; i++)
		if (got[i] != want[i]) { fprintf(stderr, "upload byte %u: %u, want %u\n", i, got[i], want[i]); ok = 0; }
	if (unbound || glGetError() != GL_NO_ERROR) { fprintf(stderr, "upload left buffer %d bound or an error\n", unbound); ok = 0; }
	glDeleteBuffers(1, &own); glDeleteTextures(1, &texture);
	glBindTexture(GL_TEXTURE_2D, (GLuint)previous);
	gfree(source);
	return ok;
}

// The same surfaces drawn through the replay and by plain GL calls, with the engine's
// steps to the other texture unit and back: same pixels, and GL left in the same state.
static void test_play(const struct command *p, const struct command *end)
{
	for (; p < end; p++) {
		float f[4]; memcpy(f, p->a, sizeof f);
		switch (p->op) {
		case OP_BEGIN: glBegin(p->a[0]); break;
		case OP_END: glEnd(); break;
		case OP_WALL: case OP_WATER:
			glBegin(GL_POLYGON);
			for (const float (*c)[7] = G2H(p->a[1]), (*last)[7] = c + p->a[0]; c < last; ++c) {
				glMultiTexCoord2f(GL_TEXTURE0, (*c)[3], (*c)[4]);
				if (p->op == OP_WALL) glMultiTexCoord2f(GL_TEXTURE1, (*c)[5], (*c)[6]);
				glVertex3f((*c)[0], (*c)[1], (*c)[2]);
			}
			glEnd();
			break;
		case OP_VERTEX3F: case OP_VERTEX3FV: glVertex3fv(f); break;
		case OP_VERTEX2F: case OP_VERTEX2FV: glVertex2fv(f); break;
		case OP_TEXCOORD2F: case OP_TEXCOORD2FV: glTexCoord2fv(f); break;
		case OP_NORMAL3F: case OP_NORMAL3FV: glNormal3fv(f); break;
		case OP_COLOR3F: case OP_COLOR3FV: glColor3fv(f); break;
		case OP_COLOR4UBV: glColor4ubv((const GLubyte *)p->a); break;
		case OP_COLOR3UBV: glColor3ubv((const GLubyte *)p->a); break;
		case OP_COLOR4UB: glColor4ub(p->a[0], p->a[1], p->a[2], p->a[3]); break;
		case OP_BLEND_FUNC: glBlendFunc(p->a[0], p->a[1]); break;
		case OP_DEPTH_MASK: glDepthMask(p->a[0] != 0); break;
		case OP_ALPHA_FUNC: glAlphaFunc(p->a[0], f[1]); break;
		case OP_COLOR4F: case OP_COLOR4FV: glColor4fv(f); break;
		case OP_MULTITEXCOORD2FARB: case OP_MULTITEXCOORD2F: glMultiTexCoord2f(p->a[0], f[1], f[2]); break;
		case OP_ACTIVE_TEXTURE_ARB: glActiveTexture(p->a[0]); break;
		case OP_BIND_TEXTURE: glBindTexture(p->a[0], p->a[1]); break;
		case OP_ENABLE: glEnable(p->a[0]); break;
		case OP_DISABLE: glDisable(p->a[0]); break;
		case OP_TEX_ENVF: glTexEnvf(p->a[0], p->a[1], f[2]); break;
		case OP_SHADE_MODEL: glShadeModel(p->a[0]); break;
		case OP_POLYGON_MODE: glPolygonMode(p->a[0], p->a[1]); break;
		case OP_MATRIX_MODE: glMatrixMode(p->a[0]); break;
		case OP_TRANSLATEF: glTranslatef(f[0], f[1], f[2]); break;
		case OP_LOAD_IDENTITY: glLoadIdentity(); break;
		}
	}
}
static int test_surfaces(void)
{
	if (!rec) return 1;
	enum { SIDE = 256, SURFACES = 60, LETTERS_DRAWN = 400, STATES = 37 };
	static uint8_t pixels[2][SIDE * SIDE * 4];
	static uint32_t image[64 * 64];
	GLint old_fb, state[2][STATES];
	GLuint fb, target, textures[4];
	uint32_t seed = 12345;
#define RANDOM(n) ((seed = seed * 1103515245 + 12345) >> 8 & 0xffff) % (n)
#define PUT(...) (rec->commands[n++] = (struct command) { __VA_ARGS__ })
#define F(x) ({ float f_ = (float)(x); uint32_t u_; memcpy(&u_, &f_, 4); u_; })
	glPushAttrib(GL_ALL_ATTRIB_BITS);
	glGetIntegerv(GL_FRAMEBUFFER_BINDING_EXT, &old_fb);
	glActiveTexture(GL_TEXTURE0);
	glGenTextures(1, &target), glBindTexture(GL_TEXTURE_2D, target);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, SIDE, SIDE, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
	glGenFramebuffersEXT(1, &fb), glBindFramebufferEXT(GL_FRAMEBUFFER_EXT, fb);
	glFramebufferTexture2DEXT(GL_FRAMEBUFFER_EXT, GL_COLOR_ATTACHMENT0_EXT, GL_TEXTURE_2D, target, 0);
	glViewport(0, 0, SIDE, SIDE);
	glGenTextures(4, textures);
	for (int t = 0; t < 4; t++) {
		for (int i = 0; i < 64 * 64; i++) image[i] = seed = seed * 1103515245 + 12345;
		glBindTexture(GL_TEXTURE_2D, textures[t]);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
		glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 64, 64, 0, GL_RGBA, GL_UNSIGNED_BYTE, image);
	}
	int ok = 1;
	// FEW, WALLS and LINES have some surfaces that are one command. STRAY: calls GL ignores, inside a surface
	// LETTERS: quads that change little or nothing between them. RUNS: so many that they go in a buffer
	enum { SMOOTH, FLAT, FLAT_COLORS, STRAY, FEW, LETTERS, RUNS, RUNS_FLAT, WALLS, WALLS_SMOOTH, LINES, KINDS };
	unsigned joinable = 0;		// walls in the kinds that use the buffer
	for (int kind = 0; kind < KINDS && ok; kind++) {
		unsigned n = 0;
		PUT(OP_SHADE_MODEL, { kind == SMOOTH || kind == RUNS || kind == WALLS_SMOOTH ? GL_SMOOTH : GL_FLAT });
		if (kind == LINES) PUT(OP_POLYGON_MODE, { GL_FRONT_AND_BACK, GL_LINE });
		if (kind >= LETTERS && kind <= RUNS_FLAT) PUT(OP_ACTIVE_TEXTURE_ARB, { GL_TEXTURE0 }), PUT(OP_ENABLE, { GL_TEXTURE_2D }), PUT(OP_DISABLE, { GL_TEXTURE_2D });
		for (int i = 0; i < (kind == LETTERS ? LETTERS_DRAWN : SURFACES); i++) {
			if (kind == LETTERS) {
				const float x = (float)(RANDOM(200)) / 100 - 1, y = (float)(RANDOM(200)) / 100 - 1, size = .2f;
				const float at[4][2] = { { 0, 0 }, { 1, 0 }, { 1, 1 }, { 0, 1 } };
				const int odd = RANDOM(5) ? 0 : 1 + RANDOM(8);	// one thing that is not as before
				if (odd == 1) PUT(OP_BIND_TEXTURE, { GL_TEXTURE_2D, textures[RANDOM(4)] });
				if (odd == 2) PUT(OP_DEPTH_MASK, { RANDOM(2) });
				PUT(OP_TEX_ENVF, { GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, F(odd == 3 ? GL_REPLACE : GL_MODULATE) });
				PUT(OP_BLEND_FUNC, { GL_SRC_ALPHA, odd == 4 ? GL_ONE : GL_ONE_MINUS_SRC_ALPHA });
				PUT(OP_ENABLE, { GL_BLEND });
				if (odd != 5) PUT(OP_ENABLE, { GL_TEXTURE_2D });
				if (odd == 6) PUT(OP_DISABLE, { GL_BLEND });
				const uint32_t tint = RANDOM(256);
				if (RANDOM(3)) PUT(OP_COLOR4UB, { tint, 255 - tint, 255, 128 + tint / 2 });
				PUT(OP_BEGIN, { odd == 7 ? GL_TRIANGLE_FAN : GL_QUADS });
				for (int k = 0; k < (odd == 8 ? 3 : 4); k++) {	// 8: a quad that lacks a corner
					PUT(OP_TEXCOORD2F, { F(at[k][0]), F(at[k][1]) });
					PUT(OP_VERTEX2F, { F(x + size * at[k][0]), F(y + size * at[k][1]) });
				}
				PUT(OP_END, { 0 });
				if (RANDOM(8)) PUT(OP_DISABLE, { GL_TEXTURE_2D });
				PUT(OP_DISABLE, { GL_BLEND });
				continue;
			}
			if (kind == RUNS || kind == RUNS_FLAT) {
				// what a run can hold, and what it must not: 1 to 3 end it or keep it out of the buffer
				const int last = i == SURFACES - 1;	// long, to compare what it leaves behind
				const int odd = i % 2 || last ? 0 : 1 + RANDOM(3), triangles = !(RANDOM(3));
				const int first_color = RANDOM(3), quads = last ? 40 : 1 + RANDOM(40);
				PUT(OP_ENABLE, { GL_TEXTURE_2D });
				PUT(OP_BIND_TEXTURE, { GL_TEXTURE_2D, textures[RANDOM(4)] });
				const uint32_t tint = RANDOM(256);
				if (first_color) PUT(OP_COLOR4UB, { tint, 200, 255 - tint / 3, 255 });
				PUT(OP_BEGIN, { triangles ? GL_TRIANGLES : GL_QUADS });
				for (int q = 0; q < quads; q++) {
					const float x = (float)(RANDOM(200)) / 100 - 1, y = (float)(RANDOM(200)) / 100 - 1, size = .15f;
					const float at[4][2] = { { 0, 0 }, { 1, 0 }, { 1, 1 }, { 0, 1 } };
					if (q && !triangles && RANDOM(4)) {	// joined
						PUT(OP_END, { 0 });
						PUT(OP_DISABLE, { GL_BLEND }), PUT(OP_ENABLE, { GL_BLEND });
						PUT(OP_DISABLE, { GL_BLEND });
						if (first_color && RANDOM(2)) PUT(OP_COLOR4F, { F((float)(RANDOM(256)) / 255), F(.5), F(1), F(.5) });
						PUT(OP_BEGIN, { GL_QUADS });
					}
					for (int k = 0; k < (triangles ? 3 : 4); k++) {
						if (odd == 1 && q == quads / 2) PUT(OP_MULTITEXCOORD2FARB, { GL_TEXTURE1, F(.5), F(.5) });
						if (odd != 2 || q || k) PUT(OP_TEXCOORD2F + RANDOM(2), { F(at[k][0]), F(at[k][1]) });
						switch (first_color ? RANDOM(12) : 9) {
						case 0: PUT(OP_COLOR4UBV, { (uint32_t)(RANDOM(65536)) * 0x10001 }); break;
						case 1: PUT(OP_COLOR3UBV, { (uint32_t)(RANDOM(65536)) << 8 | 0x40 }); break;
						case 2: PUT(OP_COLOR3F + RANDOM(2), { F(1), F(.3), F((float)(RANDOM(256)) / 255) }); break;
						case 3: PUT(OP_COLOR4FV, { F(.2), F(1), F((float)(RANDOM(256)) / 255), F(.5) }); break;
						case 4: PUT(OP_COLOR4UB, { tint, 255, 0, 255 - tint / 2 }); break;
						}
						if (odd == 3 && q == 9 && k == 2) PUT(OP_COLOR3F, { F(1), F(1), F(0) });
						if (RANDOM(2)) PUT(OP_VERTEX2F + RANDOM(2), { F(x + size * at[k][0]), F(y + size * at[k][1]), F(5) });	// GL does not see the third
						else PUT(OP_VERTEX3F + RANDOM(2), { F(x + size * at[k][0]), F(y + size * at[k][1]), F(at[k][0] / 4) });
					}
				}
				PUT(OP_END, { 0 });
				continue;
			}
			const int same = kind >= WALLS && i % 20 && RANDOM(3);	// as the one before
			if (kind >= WALLS && !i) PUT(OP_ENABLE, { GL_ALPHA_TEST });
			if (kind >= WALLS && (!i || RANDOM(2))) {	// what the game says before a wall, now and then with a change
				const int odd = i && !(RANDOM(4)) ? 1 + RANDOM(5) : 0;
				PUT(OP_ENABLE, { GL_BLEND });
				PUT(OP_COLOR4F, { F(1), F(odd == 1 ? .25 : .75), F(.5), F(1) });
				PUT(OP_ALPHA_FUNC, { odd == 2 ? GL_LESS : GL_GREATER, F(odd == 3 ? .75 : .25) });
				PUT(OP_BLEND_FUNC, { GL_SRC_ALPHA, odd == 4 ? GL_ONE : GL_ONE_MINUS_SRC_ALPHA });
				PUT(OP_DEPTH_MASK, { odd != 5 });
				PUT(OP_SHADE_MODEL, { kind == WALLS_SMOOTH ? GL_SMOOTH : GL_FLAT });
			}
			if (same) goto draw;
			PUT(OP_ACTIVE_TEXTURE_ARB, { GL_TEXTURE1 });
			if (!(RANDOM(4))) PUT(OP_DISABLE, { GL_TEXTURE_2D });
			PUT(OP_ACTIVE_TEXTURE_ARB, { GL_TEXTURE0 });
			if (RANDOM(2)) PUT(OP_BIND_TEXTURE, { GL_TEXTURE_2D, textures[RANDOM(2)] });
			PUT(OP_ENABLE, { GL_TEXTURE_2D });
			PUT(OP_TEX_ENVF, { GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, F(GL_MODULATE) });
			PUT(OP_ACTIVE_TEXTURE_ARB, { GL_TEXTURE1 });
			if (RANDOM(3)) PUT(OP_ENABLE, { GL_TEXTURE_2D });
			if (RANDOM(2)) PUT(OP_BIND_TEXTURE, { GL_TEXTURE_2D, textures[2 + RANDOM(2)] });
			PUT(OP_TEX_ENVF, { GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, F(RANDOM(3) ? GL_MODULATE : GL_BLEND) });
			if (!(RANDOM(8))) {	// moves the texture of whichever unit is chosen
				PUT(OP_ACTIVE_TEXTURE_ARB, { GL_TEXTURE0 + RANDOM(2) });
				PUT(OP_MATRIX_MODE, { GL_TEXTURE });
				PUT(OP_TRANSLATEF, { F(.25), F(.125), 0 });
				PUT(OP_MATRIX_MODE, { GL_MODELVIEW });
			}
		draw:;
			int corners = 3 + RANDOM(7), varied = kind == SMOOTH || kind == FLAT_COLORS;
			float x = (float)(RANDOM(200)) / 100 - 1, y = (float)(RANDOM(200)) / 100 - 1, size = .1f + (float)(RANDOM(60)) / 100;
			if (!same) PUT(OP_COLOR4F, { F(1), F(.75), F(.5), F(1) });
			int wall = kind == FEW ? i % 20 == 3 : kind >= WALLS && RANDOM(4);
			float (*corner)[7] = G2H(rec->corner);
			if (wall) {
				joinable += kind == WALLS || kind == WALLS_SMOOTH;
				PUT(kind != FEW && !(RANDOM(3)) ? OP_WATER : OP_WALL, { (uint32_t)corners, rec->corner });
				rec->corner += (uint32_t)(corners * (int)sizeof *corner);
			} else PUT(OP_BEGIN, { GL_POLYGON });
			for (int k = 0; k < corners; k++) {
				float turn = 6.2831853f * (float)k / (float)corners + (float)i, u = cosf(turn), v = sinf(turn);
				if (wall) {
					const float all[7] = { x + size * u, y + size * v, 0, u * 3, v * 3, .5f + u / 2, .5f + v / 2 };
					memcpy(corner[k], all, sizeof all);
					continue;
				}
				if (varied) PUT(OP_COLOR4F, { F((float)(RANDOM(256)) / 255), F((float)(RANDOM(256)) / 255), F(1), F(1) });
				if (kind == STRAY && k == 1 && !(i % 5)) PUT(OP_ACTIVE_TEXTURE_ARB, { GL_TEXTURE0 }), PUT(OP_BIND_TEXTURE, { GL_TEXTURE_2D, textures[2] });
				if (varied) switch (RANDOM(5)) {	// every form a corner can come in
				case 0: PUT(OP_COLOR4FV, { F(u * u), F(1), F(v * v), F(.5) }); break;
				case 1: PUT(OP_COLOR3F + RANDOM(2), { F(1), F(v * v), F(u * u) }); break;
				case 2: PUT(OP_COLOR4UBV, { (uint32_t)(RANDOM(65536)) * 0x10001 }); break;
				case 3: PUT(OP_COLOR3UBV, { (uint32_t)(RANDOM(65536)) << 8 | 0x40 }); break;
				}
				if (varied) PUT(OP_NORMAL3F + RANDOM(2), { F(u), F(v), F(size) });
				if (varied && RANDOM(2)) PUT(OP_TEXCOORD2F + RANDOM(2), { F(u * 3), F(v * 3) });
				else PUT(RANDOM(2) ? OP_MULTITEXCOORD2FARB : OP_MULTITEXCOORD2F, { GL_TEXTURE0, F(u * 3), F(v * 3) });
				PUT(OP_MULTITEXCOORD2FARB, { GL_TEXTURE1, F(.5f + u / 2), F(.5f + v / 2) });
				if (varied && RANDOM(2)) PUT(OP_VERTEX2F + RANDOM(2), { F(x + size * u), F(y + size * v) });
				else PUT(OP_VERTEX3F + RANDOM(2), { F(x + size * u), F(y + size * v), 0 });
			}
			if (!wall) PUT(OP_END, { 0 });
			if (kind == STRAY) PUT(OP_ACTIVE_TEXTURE_ARB, { GL_TEXTURE1 });
		}
		PUT(OP_ACTIVE_TEXTURE_ARB, { GL_TEXTURE0 });
		for (int way = 0; way < 2; way++) {
			glPushAttrib(GL_ALL_ATTRIB_BITS);
			for (int u = 0; u < 2; u++) {
				glActiveTexture(GL_TEXTURE0 + u);
				glDisable(GL_TEXTURE_2D);
				glBindTexture(GL_TEXTURE_2D, textures[u * 2]);
				glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
				glMatrixMode(GL_TEXTURE), glLoadIdentity(), glMatrixMode(GL_MODELVIEW);
			}
			glClear(GL_COLOR_BUFFER_BIT);
			filt_reset();
			if (way) {
				if (kind == LETTERS) bstats_quads_joined = 0;
				if (kind == WALLS) bstats_wall_draws = 0;
				if (kind == RUNS) bstats_runs = bstats_run_corners = 0;
				rec->write = rec_base + n * (uint32_t)sizeof(struct command);
				flush();
			} else test_play(rec->commands, rec->commands + n);
			while (glGetError()) ;		// STRAY makes some
			GLint *at = state[way];
			glGetIntegerv(GL_ACTIVE_TEXTURE, at++);
			for (int u = 0; u < 2; u++) {
				GLfloat m[16];
				glActiveTexture(GL_TEXTURE0 + u);
				*at++ = glIsEnabled(GL_TEXTURE_2D);
				glGetIntegerv(GL_TEXTURE_BINDING_2D, at++);
				glGetTexEnviv(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, at++);
				glGetFloatv(GL_TEXTURE_MATRIX, m);
				memcpy(at, m + 12, 2 * sizeof *at), at += 2;
				glGetFloatv(GL_CURRENT_TEXTURE_COORDS, m);
				memcpy(at, m, 4 * sizeof *at), at += 4;
				glClientActiveTexture(GL_TEXTURE0 + u);
				*at++ = glIsEnabled(GL_TEXTURE_COORD_ARRAY);
			}
			glClientActiveTexture(GL_TEXTURE0);
			*at++ = glIsEnabled(GL_VERTEX_ARRAY);
			glGetIntegerv(GL_ARRAY_BUFFER_BINDING, at++);
			glGetIntegerv(GL_VERTEX_ARRAY_BINDING_APPLE, at++);
			glGetPointerv(GL_VERTEX_ARRAY_POINTER, (void **)at), at += 2;
			glGetIntegerv(GL_SHADE_MODEL, at++);
			glGetIntegerv(GL_MATRIX_MODE, at++);
			*at++ = glIsEnabled(GL_BLEND);
			glGetIntegerv(GL_BLEND_DST, at++);
			glGetIntegerv(GL_CURRENT_COLOR, at), at += 4;
			glGetIntegerv(GL_CURRENT_NORMAL, at);
			glReadPixels(0, 0, SIDE, SIDE, GL_RGBA, GL_UNSIGNED_BYTE, pixels[way]);
			glPopAttrib();
		}
		int differ = 0, drawn = 0;
		for (int i = 0; i < SIDE * SIDE; i++) differ += memcmp(pixels[0] + i * 4, pixels[1] + i * 4, 4) != 0, drawn += pixels[0][i * 4 + 2] != 0;
		if (kind == LETTERS) {
			fprintf(stderr, "surfaces: %llu of %u quads joined\n", bstats_quads_joined, LETTERS_DRAWN);
			ok &= bstats_quads_joined > 5;
		}
		if (kind == RUNS_FLAT) {
			fprintf(stderr, "surfaces: %llu runs, %llu corners in the buffer\n", bstats_runs, bstats_run_corners);
			ok &= bstats_runs > 20;
			bstats_runs = bstats_run_corners = 0;
		}
		if (kind == WALLS_SMOOTH) fprintf(stderr, "surfaces: %u walls in %llu draws\n", joinable, bstats_wall_draws);
		if (differ || drawn < 2000 || memcmp(state[0], state[1], sizeof state[0])) {
			fprintf(stderr, "surfaces %d: %d of %d pixels differ, state %s\n", kind, differ, drawn, memcmp(state[0], state[1], sizeof state[0]) ? "differs" : "same");
			ok = 0;
		}
	}
	ok &= bstats_wall_draws && bstats_wall_draws < joinable;	// some joined
	bstats_wall_draws = 0;
	ok &= !only_filled;		// LINES must have turned the fans off
	only_filled = 1;
	filt_reset();
	glBindFramebufferEXT(GL_FRAMEBUFFER_EXT, (GLuint)old_fb);
	glDeleteFramebuffersEXT(1, &fb), glDeleteTextures(1, &target), glDeleteTextures(4, textures);
	glPopAttrib();
	return ok && glGetError() == GL_NO_ERROR;
#undef RANDOM
#undef PUT
#undef F
}

// Walls drawn from two light maps that change in between, by the guest's own calls: the
// same pixels as when every change is made where it is, and the light maps end the same.
static int test_lightmaps(void)
{
	if (!rec) return 1;
	enum { SIDE = 256, MAP = 128, CELL = 16, CELLS = MAP / CELL, MAPS = 2, ROUNDS = 60, STEPS = 40 };
	static uint8_t pixels[2][SIDE * SIDE * 4], maps[2][MAPS][MAP * MAP * 4], got[2][MAPS][MAP * MAP * 4];
	const g32 upload = host_lookup("_glTexSubImage2D"), image = host_lookup("_glTexImage2D"), bind = host_lookup("_glBindTexture"), finish = host_lookup("_glFinish");
	const g32 unit = host_lookup("_glActiveTexture"), enable = host_lookup("_glEnable"), remove = host_lookup("_glDeleteTextures");
	const g32 disable = host_lookup("_glDisable"), begin = host_lookup("_glBegin"), end = host_lookup("_glEnd");
	const g32 coordinate = host_lookup("_glMultiTexCoord2fvARB"), vertex = host_lookup("_glVertex3fv");
	const g32 source = gcalloc(1, MAP * MAP * 4), corners = gcalloc(4, 28);
	GLuint fb, target, base, lights[2][MAPS];
	GLint old_fb;
	uint32_t seed = 99, noise = 7;
#define RANDOM(n) ((seed = seed * 1103515245 + 12345) >> 8 & 0xffff) % (n)
	glPushAttrib(GL_ALL_ATTRIB_BITS);
	glGetIntegerv(GL_FRAMEBUFFER_BINDING_EXT, &old_fb);
	glActiveTexture(GL_TEXTURE0);
	// Tests before this one moved the texture coordinates
	glMatrixMode(GL_TEXTURE);
	for (int u = 1; u >= 0; u--) glActiveTexture(GL_TEXTURE0 + u), glLoadIdentity();
	glMatrixMode(GL_MODELVIEW);
	moved_coordinates = 0;
	glGenTextures(1, &target), glBindTexture(GL_TEXTURE_2D, target);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, SIDE, SIDE, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
	glGenFramebuffersEXT(1, &fb), glBindFramebufferEXT(GL_FRAMEBUFFER_EXT, fb);
	glFramebufferTexture2DEXT(GL_FRAMEBUFFER_EXT, GL_COLOR_ATTACHMENT0_EXT, GL_TEXTURE_2D, target, 0);
	glViewport(0, 0, SIDE, SIDE);
	glDisable(GL_BLEND), glDisable(GL_DEPTH_TEST), glDisable(GL_CULL_FACE), glDisable(GL_ALPHA_TEST), glShadeModel(GL_SMOOTH);
	glGenTextures(1, &base), glBindTexture(GL_TEXTURE_2D, base);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, (uint8_t[]){ 255, 255, 255, 255 });
	glGenTextures(2 * MAPS, lights[0]);
	filt_reset();
	gcall(finish, 0);
	lightmaps_source(source, MAP * MAP * 4);	// so the first changes are compared with what they are made of
	for (int way = 0; way < 2; way++)
		for (int m = 0; m < MAPS; m++) {
			glBindTexture(GL_TEXTURE_2D, lights[way][m]), filt_reset();
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
			gcall(image, 9, GL_TEXTURE_2D, 0, GL_RGBA8, MAP, MAP, 0, GL_RGBA, GL_UNSIGNED_BYTE, source);
		}
	int ok = 1;
	unsigned long long before = bstats_uploads, ahead = bstats_uploads_ahead;
	for (int round = 0; round < ROUNDS && ok; round++) {
		const uint32_t again = seed, noise_again = noise;
		for (int way = 0; way < 2; way++) {	// 0: the same calls to GL itself
			seed = again, noise = noise_again;
			int map = 0, lit = 1;
			if (way) {
				gcall(finish, 0);
				glActiveTexture(GL_TEXTURE0), filt_reset();
				gcall(unit, 1, GL_TEXTURE0), gcall(enable, 1, GL_TEXTURE_2D), gcall(bind, 2, GL_TEXTURE_2D, base);
				gcall(unit, 1, GL_TEXTURE1), gcall(enable, 1, GL_TEXTURE_2D), gcall(bind, 2, GL_TEXTURE_2D, lights[1][0]);
			} else {
				glActiveTexture(GL_TEXTURE0), glEnable(GL_TEXTURE_2D), glBindTexture(GL_TEXTURE_2D, base);
				glActiveTexture(GL_TEXTURE1), glEnable(GL_TEXTURE_2D), glBindTexture(GL_TEXTURE_2D, lights[0][0]);
				glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
			}
			glClear(GL_COLOR_BUFFER_BIT);
			glColor4f(1, 1, 1, 1);
			for (int step = 0; step < STEPS; step++) {
				if (!(RANDOM(12))) {		// the unit with the light maps goes off or on
					lit = !lit;
					if (way) gcall(lit ? enable : disable, 1, GL_TEXTURE_2D);
					else if (lit) glEnable(GL_TEXTURE_2D);
					else glDisable(GL_TEXTURE_2D);
				}
				const int what = (int)(RANDOM(10)), cx = (int)(RANDOM(CELLS)), cy = (int)(RANDOM(CELLS));
				if (what < 2) {
					map = (int)(RANDOM(MAPS));
					if (way) gcall(bind, 2, GL_TEXTURE_2D, lights[1][map]);
					else glBindTexture(GL_TEXTURE_2D, lights[0][map]);
				} else if (what < 6) {		// one cell changes, and the strip of its rows is sent
					uint8_t *all = maps[way][map];
					const int more = !(RANDOM(4));	// now and then a second one, or none
					for (int k = 0; k < 1 + more; k++) {
						const int x0 = k ? (int)(RANDOM(CELLS)) : cx;
						for (int y = cy * CELL; y < (cy + 1) * CELL; y++)
							for (int x = x0 * CELL * 4; x < (x0 + 1) * CELL * 4; x++) all[y * MAP * 4 + x] = (uint8_t)((noise = noise * 1103515245 + 12345) >> 16);
					}
					const uint32_t row = (uint32_t)cy * CELL - (cy ? RANDOM(CELL) : 0), rows = (uint32_t)(cy + 1) * CELL - row;
					const GLenum format = RANDOM(40) ? GL_RGBA : GL_BGRA;
					if (way) {
						memcpy(G2H(source), all + row * MAP * 4, rows * MAP * 4);
						gcall(upload, 9, GL_TEXTURE_2D, 0, 0, row, MAP, rows, format, GL_UNSIGNED_BYTE, source);
					} else glTexSubImage2D(GL_TEXTURE_2D, 0, 0, (GLint)row, MAP, (GLsizei)rows, format, GL_UNSIGNED_BYTE, all + row * MAP * 4);
				} else {			// a wall lit by one cell, by all of it or by its inner texels
					const float in = RANDOM(3) ? .5f : 0, x = (float)(RANDOM(180)) / 100 - 1, y = (float)(RANDOM(180)) / 100 - 1, size = .2f;
					float corner[4][7];
					for (int k = 0; k < 4; k++) {
						const float u = k == 1 || k == 2, v = k >= 2;
						const float c[7] = { x + size * u, y + size * v, 0, u, v,
							((float)cx * CELL + in + u * (CELL - 2 * in)) / MAP, ((float)cy * CELL + in + v * (CELL - 2 * in)) / MAP };
						memcpy(corner[k], c, sizeof c);
					}
					const int other = !(RANDOM(30));	// something else than a wall
					if (way && other) {
						memcpy(G2H(corners), corner, sizeof corner);
						gcall(begin, 1, GL_TRIANGLE_FAN);
						for (uint32_t c = corners; c < corners + sizeof corner; c += sizeof corner[0])
							gcall(coordinate, 2, GL_TEXTURE0, c + 12), gcall(coordinate, 2, GL_TEXTURE1, c + 20), gcall(vertex, 1, c);
						gcall(end, 0);
					} else if (way) {
						struct command *p = G2H(rec->write);
						*p = (struct command) { OP_WALL, { 4, rec->corner } };
						memcpy(G2H(rec->corner), corner, sizeof corner);
						rec->write += sizeof *p, rec->corner += sizeof corner;
					} else {
						glBegin(GL_TRIANGLE_FAN);
						for (int k = 0; k < 4; k++) glMultiTexCoord2fv(GL_TEXTURE0, corner[k] + 3), glMultiTexCoord2fv(GL_TEXTURE1, corner[k] + 5), glVertex3fv(corner[k]);
						glEnd();
					}
				}
				if (way && !(RANDOM(60))) gcall(finish, 0);
				else if (!way) (void)(RANDOM(60));
			}
			if (way) gcall(finish, 0);
			glReadPixels(0, 0, SIDE, SIDE, GL_RGBA, GL_UNSIGNED_BYTE, pixels[way]);
			glActiveTexture(GL_TEXTURE0);
			for (int m = 0; m < MAPS; m++) {
				glBindTexture(GL_TEXTURE_2D, lights[way][m]);
				glGetTexImage(GL_TEXTURE_2D, 0, GL_RGBA, GL_UNSIGNED_BYTE, got[way][m]);
			}
			filt_reset();
		}
		if (memcmp(pixels[0], pixels[1], sizeof pixels[0]) || memcmp(got[0], got[1], sizeof got[0])) {
			fprintf(stderr, "light maps, round %d: %s differ\n", round, memcmp(got[0], got[1], sizeof got[0]) ? "the maps" : "pixels");
			ok = 0;
		}
	}
	const unsigned long long sent = bstats_uploads - before, moved = bstats_uploads_ahead - ahead;
	fprintf(stderr, "light maps: %llu of %llu changes went ahead of the walls\n", moved, sent);
	ok &= moved > sent / 4 && moved < sent;	// both kinds
	const g32 name = gcalloc(1, 4);
	for (int m = 0; m < MAPS; m++) memcpy(G2H(name), &lights[1][m], 4), gcall(remove, 2, 1, name);
	gcall(finish, 0);
	gfree(name), gfree(source), gfree(corners);
	glBindFramebufferEXT(GL_FRAMEBUFFER_EXT, (GLuint)old_fb);
	glDeleteFramebuffersEXT(1, &fb), glDeleteTextures(1, &target), glDeleteTextures(1, &base), glDeleteTextures(MAPS, lights[0]);
	glPopAttrib();
	filt_reset();
	return ok && glGetError() == GL_NO_ERROR;
#undef RANDOM
}

int gl_batch_test(void)
{
	CGLPixelFormatAttribute attributes[]={kCGLPFAAllowOfflineRenderers,kCGLPFAColorSize,24,0};
	CGLPixelFormatObj format=NULL; GLint count=0;
	CGLContextObj gl=NULL;
	if(CGLChoosePixelFormat(attributes,&format,&count)!=kCGLNoError || !format)return 0;
	CGLError error=CGLCreateContext(format,NULL,&gl); CGLDestroyPixelFormat(format);
	if(error!=kCGLNoError || !gl)return 0;
	CGLContextObj previous=CGLGetCurrentContext();CGLSetCurrentContext(gl);
	GLuint fb,texture;
	glGenTextures(1,&texture);glBindTexture(GL_TEXTURE_2D,texture);
	glTexImage2D(GL_TEXTURE_2D,0,GL_RGBA8,16,16,0,GL_RGBA,GL_UNSIGNED_BYTE,NULL);
	glGenFramebuffersEXT(1,&fb);glBindFramebufferEXT(GL_FRAMEBUFFER_EXT,fb);
	glFramebufferTexture2DEXT(GL_FRAMEBUFFER_EXT,GL_COLOR_ATTACHMENT0_EXT,GL_TEXTURE_2D,texture,0);
	int ok=glCheckFramebufferStatusEXT(GL_FRAMEBUFFER_EXT)==GL_FRAMEBUFFER_COMPLETE_EXT;
	glViewport(0,0,16,16);glDisable(GL_DITHER);glClearColor(0,0,0,1);glClear(GL_COLOR_BUFFER_BIT);
	GLuint saved_buffer;glGenBuffers(1,&saved_buffer);glBindBuffer(GL_ARRAY_BUFFER,saved_buffer);
	float buffer_data[64]={0};glBufferData(GL_ARRAY_BUFFER,sizeof buffer_data,buffer_data,GL_STATIC_DRAW);
	glEnableClientState(GL_VERTEX_ARRAY);glVertexPointer(3,GL_FLOAT,0,(void *)0);
	glEnableClientState(GL_COLOR_ARRAY);glColorPointer(4,GL_FLOAT,0,(void *)16);
	glClientActiveTexture(GL_TEXTURE1);glEnableClientState(GL_TEXTURE_COORD_ARRAY);
	glTexCoordPointer(2,GL_FLOAT,0,(void *)32);
	g32 begin=host_lookup("_glBegin"),end=host_lookup("_glEnd");
	g32 vertex=host_lookup("_glVertex3fv"), color=host_lookup("_glColor4f");
	g32 v=gcalloc(3,4);float *vp=G2H(v);
	gcall(begin,1,7);gcall(color,4,0x3f800000,0,0,0x3f800000);
	vp[0]=-1;vp[1]=-1;gcall(vertex,1,v);
	vp[0]=0;gcall(vertex,1,v);vp[1]=1;gcall(vertex,1,v);vp[0]=-1;gcall(vertex,1,v);
	vp[0]=vp[1]=0;
	gcall(host_lookup("_mac32_host_add1"),1,1);
	gcall(host_lookup("_glNormal3d"),6,0,0,0,0,0,0x3ff00000);
	gcall(color,4,0,0x3f800000,0,0x3f800000);
	vp[0]=0;vp[1]=-1;gcall(vertex,1,v);vp[0]=1;gcall(vertex,1,v);
	vp[1]=1;gcall(vertex,1,v);vp[0]=0;gcall(vertex,1,v);gcall(end,0);
	gcall(begin,1,0);vp[0]=vp[1]=0;
	for(unsigned i=0;i<70000;i++)gcall(vertex,1,v);
	gcall(end,0);gfree(v);
	// Recorded commands, including glEnd, must reach the context before the
	// test reads pixels or queries state directly on the host.
	gcall(host_lookup("_glFinish"),0);
	unsigned char pixels[16*16*4];glReadPixels(0,0,16,16,GL_RGBA,GL_UNSIGNED_BYTE,pixels);
	for(unsigned y=0;y<16;y++)for(unsigned x=0;x<16;x++) {
		unsigned char *p=pixels+4*(y*16+x);
		// The point at the origin may cover one of these four center pixels.
		if(x>=7 && x<=8 && y>=7 && y<=8)continue;
		if(p[0]!=(x<8?255:0) || p[1]!=(x<8?0:255) || p[2]!=0) { if(ok)fprintf(stderr,"pixel %u,%u = %u,%u,%u\n",x,y,p[0],p[1],p[2]); ok=0; }
	}
	float normal[3];glGetFloatv(GL_CURRENT_NORMAL,normal);
	if(normal[0]!=0 || normal[1]!=0 || normal[2]!=1 || glGetError()!=GL_NO_ERROR) { fprintf(stderr,"normal %f %f %f err %x\n",normal[0],normal[1],normal[2],glGetError()); ok=0; }
	// Invalid boundaries must report the same errors after ordered replay.
	gcall(end,0);
	if(gcall(host_lookup("_glGetError"),0)!=GL_INVALID_OPERATION) { fprintf(stderr,"err1\n"); ok=0; }
	gcall(begin,1,GL_POINTS);gcall(begin,1,GL_POINTS);gcall(end,0);
	if(gcall(host_lookup("_glGetError"),0)!=GL_INVALID_OPERATION) { fprintf(stderr,"err2\n"); ok=0; }
	// Compile-only lists must not update current attributes until executed.
	GLuint list=glGenLists(1);
	float before[4],after[4];glGetFloatv(GL_CURRENT_COLOR,before);
	gcall(host_lookup("_glNewList"),2,list,GL_COMPILE);
	gcall(color,4,0x3f800000,0,0x3f800000,0x3f800000);
	gcall(host_lookup("_glEndList"),0);
	if(gcall(host_lookup("_glGetError"),0)!=GL_NO_ERROR) { fprintf(stderr,"err3\n"); ok=0; }
	glGetFloatv(GL_CURRENT_COLOR,after);
	if(memcmp(before,after,sizeof before)) { fprintf(stderr,"color changed %f %f %f %f -> %f %f %f %f\n",before[0],before[1],before[2],before[3],after[0],after[1],after[2],after[3]); ok=0; }
	glDeleteLists(list,1);
	GLint restored_buffer=0,restored_unit=0;void *restored_pointer=NULL;
	glGetIntegerv(GL_ARRAY_BUFFER_BINDING,&restored_buffer);
	glGetIntegerv(GL_CLIENT_ACTIVE_TEXTURE,&restored_unit);glGetPointerv(GL_TEXTURE_COORD_ARRAY_POINTER,&restored_pointer);
	if(restored_buffer!=(GLint)saved_buffer || restored_unit!=GL_TEXTURE1 || restored_pointer!=(void *)32 || !glIsEnabled(GL_VERTEX_ARRAY) || !glIsEnabled(GL_COLOR_ARRAY) || !glIsEnabled(GL_TEXTURE_COORD_ARRAY)) { fprintf(stderr,"restore %d %d %p en %d %d %d\n",restored_buffer,restored_unit,restored_pointer,glIsEnabled(GL_VERTEX_ARRAY),glIsEnabled(GL_COLOR_ARRAY),glIsEnabled(GL_TEXTURE_COORD_ARRAY)); ok=0; }
	if(!test_array_pointers(saved_buffer))ok=0;
	glDeleteBuffers(1,&saved_buffer);
	// Tracked fog must follow enables, attribute restoration, and display lists.
	gcall(host_lookup("_glEnable"),1,GL_FOG);
	if(!gcall(host_lookup("_glIsEnabled"),1,GL_FOG)) { fprintf(stderr,"fog1\n"); ok=0; }
	gcall(host_lookup("_glPushAttrib"),1,GL_FOG_BIT|GL_ENABLE_BIT);
	gcall(host_lookup("_glDisable"),1,GL_FOG);
	if(gcall(host_lookup("_glIsEnabled"),1,GL_FOG)) { fprintf(stderr,"fog2\n"); ok=0; }
	gcall(host_lookup("_glPopAttrib"),0);
	if(!gcall(host_lookup("_glIsEnabled"),1,GL_FOG)) { fprintf(stderr,"fog3\n"); ok=0; }
	GLuint foglist=glGenLists(1);
	gcall(host_lookup("_glNewList"),2,foglist,GL_COMPILE);
	gcall(host_lookup("_glDisable"),1,GL_FOG);
	gcall(host_lookup("_glEndList"),0);
	if(!gcall(host_lookup("_glIsEnabled"),1,GL_FOG)) { fprintf(stderr,"fog4\n"); ok=0; }
	gcall(host_lookup("_glCallList"),1,foglist);
	if(gcall(host_lookup("_glIsEnabled"),1,GL_FOG)) { fprintf(stderr,"fog5\n"); ok=0; }
	glDeleteLists(foglist,1);
	g32 rgb=gcalloc(3,1); GLubyte *rgb_data=G2H(rgb);
	rgb_data[0]=17;rgb_data[1]=129;rgb_data[2]=250;
	gcall(host_lookup("_glColor3ubv"),1,rgb);
	gcall(host_lookup("_glFinish"),0);
	float current_color[4];glGetFloatv(GL_CURRENT_COLOR,current_color);
	if(fabsf(current_color[0]-17.0f/255.0f)>1e-6f ||
	   fabsf(current_color[1]-129.0f/255.0f)>1e-6f ||
	   fabsf(current_color[2]-250.0f/255.0f)>1e-6f || current_color[3]!=1.0f) {
		fprintf(stderr,"color3ubv %f %f %f %f\n",current_color[0],current_color[1],current_color[2],current_color[3]);ok=0;
	}
	gfree(rgb);
	if (!test_vgui_text()) { fprintf(stderr, "packed VGUI text replay differs\n"); ok = 0; }
	if (!test_surfaces()) { fprintf(stderr, "surfaces differ\n"); ok = 0; }
	if (!test_uploads()) { fprintf(stderr, "texture uploads differ\n"); ok = 0; }
	if (!test_lightmaps()) { fprintf(stderr, "light maps differ\n"); ok = 0; }
	glDeleteFramebuffersEXT(1,&fb);glDeleteTextures(1,&texture);
	CGLSetCurrentContext(previous);CGLDestroyContext(gl);
	compiling_list=compiling_executes=0;
	if(rec){atomic_store(&rec->active,0);rec->stack_lo=rec->stack_hi=0;have_owner=0;context=NULL;}
	context=NULL;cache_context=NULL;fog_valid=0;mat_reset();unknown_gl_call();
	fprintf(stderr,"GL guest command ordering, vector snapshots and overflow: %s\n",ok?"ok":"WRONG");
	return ok;
}
