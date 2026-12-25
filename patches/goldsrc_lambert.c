// Draw studio models natively: lamps (Lambert) and the draw itself.
#include "../src/patches.h"
#include <string.h>
#include <sys/mman.h>
#include <pthread.h>
#include <float.h>
#include <math.h>
#include <emmintrin.h>
#include <OpenGL/OpenGL.h>
#include <OpenGL/gl.h>
#include <OpenGL/glext.h>
static g32 original_lambert,numlights,radii,colors,linear_gamma,screen_gamma;
static float gamma_scale;
static void call_original(uint32_t *args,struct hres *r)
{
 r->rax=gcallv(original_lambert,4,args,NULL);
}
static int lambert_rounding_supported(void)
{
 uint16_t cw;
 __asm__ volatile("fnstcw %0" : "=m"(cw));
 return (cw&0x0f3f)==0x033f && (_mm_getcsr()&0xffc0)==0x1f80;
}

static void lambert_extended(uint32_t *args,int n)
{
 float *positions=G2H(args[0]),*normal=G2H(args[1]),*base=G2H(args[2]),*output=G2H(args[3]);
 float totals[3]={0};
 for(int i=0;i<n;i++) {
  const float *v=positions+4*i;
  long double dot=(long double)v[0]*normal[0]+(long double)v[1]*normal[1]+(long double)v[2]*normal[2];
  if(dot<0) {
   long double factor=v[3];
   if(factor==0) {
    long double length=(long double)v[0]*v[0]+(long double)v[1]*v[1]+(long double)v[2]*v[2];
    factor=length<=0?1:(long double)((float *)G2H(radii))[i]/(length*sqrtl(length));
    positions[4*i+3]=(float)factor;
   }
   dot*=factor;
   for(int c=0;c<3;c++)totals[c]=(float)((long double)totals[c]-dot*((int *)G2H(colors))[i*3+c]);
  }
 }
 if(totals[0]==0 && totals[1]==0 && totals[2]==0){memcpy(output,base,12);return;}
 for(int c=0;c<3;c++) {
  int index=(int)((long double)base[c]*gamma_scale);
  // A light touching the vertex overflows these to INT_MIN, and the game's
  // 32-bit addressing then wraps back to the first table entry.
  int linear=*(int *)G2H(linear_gamma+4u*(uint32_t)index);
  int value=(int)((long double)totals[c]+linear);
  output[c]=value>=1024?1:(float)((long double)*(int *)G2H(screen_gamma+4u*(uint32_t)value)/gamma_scale);
 }
}

static int lambert_round_float(double value,double error,float *result)
{
 float rounded=(float)(value-error);
 if(!(rounded<=FLT_MAX) || rounded!=(float)(value+error))return 0;
 *result=rounded==0 ? (float)value : rounded;
 return 1;
}

static int lambert_double(uint32_t *args,int n)
{
 float *positions=G2H(args[0]),*output=G2H(args[3]);
 const float *normal=G2H(args[1]),*base=G2H(args[2]),*radius=G2H(radii);
 const int *color=G2H(colors),*linear=G2H(linear_gamma),*screen=G2H(screen_gamma);
 float totals[3]={0},attenuation[3],rgb[3];
 unsigned changed=0;
 // Products of two floats are exact in double. Allow 64 double epsilons
 // for the rounded operations, bounding the dot by the sum of magnitudes.
 const double margin=0x1p-46;
 for(int i=0;i<n;i++) {
  const float *v=positions+4*i;
  double x=(double)v[0]*normal[0],y=(double)v[1]*normal[1],z=(double)v[2]*normal[2];
  double dot=x+y+z;
  double dot_error=(fabs(x)+fabs(y)+fabs(z))*margin;
  if(dot>=dot_error)continue;
  if(!(dot < -dot_error))return 0;
  double factor=v[3];
  if(factor==0) {
   double length=(double)v[0]*v[0]+(double)v[1]*v[1]+(double)v[2]*v[2];
   factor=radius[i]/(length*sqrt(length));
   if(factor==0)attenuation[i]=(float)factor;
   else if(!(factor>0) || !lambert_round_float(factor,factor*margin,&attenuation[i]))return 0;
   changed|=1u<<i;
  } else if(!(factor>0 && factor<=FLT_MAX))return 0;
  double light=-dot*factor;
  double light_error=2*dot_error*factor+light*margin;
  for(int c=0;c<3;c++) {
   int channel=color[3*i+c];
   if(channel<0)return 0;
   double sum=totals[c]+light*channel;
   if(!lambert_round_float(sum,light_error*channel+sum*margin,&totals[c]))return 0;
  }
 }
 if(totals[0]==0 && totals[1]==0 && totals[2]==0) {
  memcpy(rgb,base,sizeof rgb);
 } else {
  if(!(gamma_scale>0))return 0;
  for(int c=0;c<3;c++) {
   double scaled=(double)base[c]*gamma_scale;
   if(!(scaled>=0 && scaled<1024))return 0;
   int offset=linear[(int)scaled];
   if((unsigned)offset>=1024 || !(totals[c]<0x1p30f))return 0;
   // The total is a nonnegative float. Below 1024 its integer part can
   // be added separately without changing truncation in the x87 path.
   int value=totals[c]>=1024 ? 1024 : (int)totals[c]+offset;
   if(value>=1024) {
    rgb[c]=1;
   } else {
    double shade=(double)screen[value]/gamma_scale;
    if(!(shade>=0) || !lambert_round_float(shade,shade*margin,&rgb[c]))return 0;
   }
  }
 }
 // Publish scratch and RGB together so fallback receives the original input.
 for(int i=0;i<n;i++)if(changed&(1u<<i))positions[4*i+3]=attenuation[i];
 memcpy(output,rgb,sizeof rgb);
 return 1;
}

static void native_lambert(uint32_t *args,int n,int use_double)
{
 if(!use_double || !lambert_double(args,n))lambert_extended(args,n);
}

static uint64_t array_meshes,array_vertices;
static int use_mesh_arrays=1;	// the test turns it off to compare with glBegin
enum { MESH_ARRAY_CAPACITY=32768 };
struct mesh_vertex {
 GLfloat texcoord[2],color[4],position[3];
};
// Model parts go to GL through one buffer, a slice each, as one indexed draw.
// Any other way costs more: a draw from client memory, or a question to GL,
// waits for the driver's thread to finish all earlier work, and a draw per
// strip or fan adds up. A full buffer is replaced by a fresh one, which leaves
// what the GPU still reads alone.
static GLushort indices[3*MESH_ARRAY_CAPACITY+8];	// absolute, so the pointers stay put
enum { BUFFER_VERTICES=65536 };
static GLuint array_buffer;
static int buffer_used;
static CGLContextObj array_context;
static GLuint array_vao,glow_vao;	// the same slices; a glow shell keeps the current colour
static int supports_arrays,supports_vertex_program;
// What GL answered, and for which gl_batch_draw_state
static struct { uint32_t epoch; int usable; GLint vao,buffer; } gl_state;

static int has_gl_extension(const char *extensions,const char *name)
{
 if(!extensions)return 0;
 size_t length=strlen(name);
 for(const char *match=extensions;(match=strstr(match,name));match+=length) {
  if((match==extensions || match[-1]==' ') &&
     (match[length]==' ' || match[length]=='\0'))return 1;
 }
 return 0;
}

static int mesh_array_state(void)
{
 CGLContextObj context=CGLGetCurrentContext();
 if(!context)return 0;
 if(context!=array_context) {
  CGLRetainContext(context);
  if(array_context)CGLReleaseContext(array_context);
  array_context=context;
  array_vao=glow_vao=0;
  gl_state.epoch=0;
  const char *extensions=(const char *)glGetString(GL_EXTENSIONS);
  const char *version=(const char *)glGetString(GL_VERSION);
  supports_arrays=version && version[0]>='2' &&
                  has_gl_extension(extensions,"GL_APPLE_vertex_array_object") &&
                  has_gl_extension(extensions,"GL_APPLE_flush_buffer_range");
  supports_vertex_program=has_gl_extension(extensions,"GL_ARB_vertex_program");
 }
 if(!supports_arrays)return 0;
 uint32_t epoch=gl_batch_draw_state();
 if(epoch && epoch==gl_state.epoch)return gl_state.usable;
 GLint list=0,mode=0,program=0;
 glGetIntegerv(GL_LIST_INDEX,&list);
 glGetIntegerv(GL_RENDER_MODE,&mode);
 glGetIntegerv(GL_CURRENT_PROGRAM,&program);
 glGetIntegerv(GL_VERTEX_ARRAY_BINDING_APPLE,&gl_state.vao);
 glGetIntegerv(GL_ARRAY_BUFFER_BINDING,&gl_state.buffer);
 gl_state.epoch=epoch;
 return gl_state.usable=!list && mode==GL_RENDER && !program && !glIsEnabled(GL_COLOR_MATERIAL) &&
        (!supports_vertex_program || !glIsEnabled(GL_VERTEX_PROGRAM_ARB));
}

static int create_mesh_buffer(void)
{
 GLuint vaos[2]={0};
 glGenVertexArraysAPPLE(2,vaos);
 if(!vaos[0] || !vaos[1])return 0;
 array_vao=vaos[0];glow_vao=vaos[1];
 GLint client_texture;
 glGetIntegerv(GL_CLIENT_ACTIVE_TEXTURE,&client_texture);
 glGenBuffers(1,&array_buffer);
 glBindBuffer(GL_ARRAY_BUFFER,array_buffer);
 // no waiting for the GPU: a slice is written once, before the draw that reads it
 glBufferParameteriAPPLE(GL_ARRAY_BUFFER,GL_BUFFER_SERIALIZED_MODIFY_APPLE,GL_FALSE);
 glBufferParameteriAPPLE(GL_ARRAY_BUFFER,GL_BUFFER_FLUSHING_UNMAP_APPLE,GL_FALSE);
 glClientActiveTexture(GL_TEXTURE0);
 for(int i=0;i<2;i++) {
  glBindVertexArrayAPPLE(vaos[i]);
  glBindBuffer(GL_ARRAY_BUFFER,array_buffer);
  glEnableClientState(GL_TEXTURE_COORD_ARRAY);
  if(vaos[i]==array_vao)glEnableClientState(GL_COLOR_ARRAY);
  glEnableClientState(GL_VERTEX_ARRAY);
  glTexCoordPointer(2,GL_FLOAT,sizeof(struct mesh_vertex),(void *)offsetof(struct mesh_vertex,texcoord));
  glColorPointer(4,GL_FLOAT,sizeof(struct mesh_vertex),(void *)offsetof(struct mesh_vertex,color));
  glVertexPointer(3,GL_FLOAT,sizeof(struct mesh_vertex),(void *)offsetof(struct mesh_vertex,position));
 }
 glClientActiveTexture(client_texture);
 glBindVertexArrayAPPLE(gl_state.vao);
 glBindBuffer(GL_ARRAY_BUFFER,gl_state.buffer);
 buffer_used=BUFFER_VERTICES;
 return 1;
}

// The vertices the commands need, or 0 if they cannot go through the buffer
static int mesh_array_total(const int16_t *commands,int count,int limit)
{
 int total=0;
 do {
  int length=count<0?-count:count;
  if(length>MESH_ARRAY_CAPACITY-total)return 0;
  for(int i=0;i<length;i++,commands+=4) {
   if(commands[0]<0 || commands[1]<0 || commands[1]>=limit)return 0;
  }
  total+=length;
  count=*commands++;
 }while(count);
 return total;
}

static struct mesh_vertex *begin_mesh_arrays(int total)
{
 if(!array_vao && !create_mesh_buffer())return NULL;
 glBindBuffer(GL_ARRAY_BUFFER,array_buffer);
 if(buffer_used+total>BUFFER_VERTICES) {
  glBufferData(GL_ARRAY_BUFFER,BUFFER_VERTICES*sizeof(struct mesh_vertex),NULL,GL_STREAM_DRAW);
  buffer_used=0;
 }
 struct mesh_vertex *map=glMapBuffer(GL_ARRAY_BUFFER,GL_WRITE_ONLY);
 if(!map) { glBindBuffer(GL_ARRAY_BUFFER,gl_state.buffer); return NULL; }
 return map+buffer_used;
}

// A strip or fan of length vertices from first on, as the triangles GL makes of it.
// Two triangles are written at a time, and with them the start of the next two.
static int mesh_triangles(int n,int first,int length,int fan)
{
 if(length<3)return n;
 const __m128i step=fan?_mm_setr_epi16(0,2,2,0,2,2,0,2):_mm_set1_epi16(2);
 __m128i next=_mm_add_epi16(_mm_set1_epi16((short)first),fan?_mm_setr_epi16(0,1,2,0,2,3,0,3):_mm_setr_epi16(0,1,2,2,1,3,2,3));
 GLushort *out=indices+n;
 for(int i=2;i<length;i+=2,out+=6) {
  _mm_storeu_si128((__m128i *)out,next);
  next=_mm_add_epi16(next,step);
 }
 return n+3*(length-2);
}

static inline void copy_three(float *to,const float *from) { memcpy(to,from,8);memcpy(to+2,from+2,4); }

// The vertices of one strip or fan of a part without dynamic lights: its texture
// coordinates, the colour of its normal and its place. chrome: see draw_mesh.
static void unlit_vertices(struct mesh_vertex *out,const int16_t *commands,int n,float scale_s,float scale_t,
                           const float *shades,float alpha,const float *positions,const int *chrome)
{
 const __m128d scale=_mm_setr_pd(scale_s,scale_t);
 for(int i=0;i<n;i++,commands+=4,out++) {
  const int normal=commands[1];
  __m128i at;
  if(chrome)at=_mm_loadl_epi64((const __m128i *)(chrome+2*normal));
  else {
   int both;
   memcpy(&both,commands+2,4);
   at=_mm_cvtsi32_si128(both);
   at=_mm_srai_epi32(_mm_unpacklo_epi16(at,at),16);
  }
  _mm_storel_pi((__m64 *)out->texcoord,_mm_cvtpd_ps(_mm_mul_pd(scale,_mm_cvtepi32_pd(at))));
  copy_three(out->color,shades+3*normal);
  out->color[3]=alpha;
  copy_three(out->position,positions+3*commands[0]);
 }
}

static void end_mesh_arrays(int used,int nindices,const struct mesh_vertex *last,int glow)
{
 glFlushMappedBufferRangeAPPLE(GL_ARRAY_BUFFER,(GLintptr)buffer_used*(GLintptr)sizeof *last,(GLsizeiptr)used*(GLsizeiptr)sizeof *last);
 glUnmapBuffer(GL_ARRAY_BUFFER);
 glBindBuffer(GL_ARRAY_BUFFER,gl_state.buffer);
 glBindVertexArrayAPPLE(glow?glow_vao:array_vao);
 glDrawElements(GL_TRIANGLES,nindices,GL_UNSIGNED_SHORT,indices);
 glBindVertexArrayAPPLE(gl_state.vao);
 buffer_used+=used;
 // Array draws leave the current attributes indeterminate.
 glTexCoord2fv(last->texcoord);
 if(!glow)glColor4fv(last->color);
 if(!array_meshes++)fprintf(stderr,"[studio-mesh] first model drawn\n");	// the live benchmark waits for it
 array_vertices+=used;
}

// The engine has a loop for each: a plain part, a shiny one, whose texture
// coordinates come from the chrome table, and the shell of a glowing model, which
// takes them from there too and is all in the current colour.
enum mesh_kind { MESH_PLAIN, MESH_SHINY, MESH_GLOW };

static void draw_mesh(uint32_t *args,struct hres *r,enum mesh_kind kind)
{
 uint32_t *regs=G2H(args[0]);
 g32 pic=regs[4],frame=regs[2];
 const int16_t *commands=G2H(regs[6]+regs[5]);
 int count=*commands++;
 if(!count)return;
 float scale_s=*(float *)G2H(frame-0x4c),scale_t=*(float *)G2H(frame-0x50);
 g32 normals=*(g32 *)G2H(frame-0x54);
 int flip=*(int *)G2H(frame-0x5c),remaining=0;
 int limit=(int)*(uint8_t *)G2H(pic+0x1aca9b)<<11;
 if(kind==MESH_GLOW)limit=INT16_MAX+1;	// this loop does not look at the normals' numbers
 // These model/frame values are invariant across every command in this mesh.
 // Resolve them once instead of repeating guest address translation per vertex.
 float alpha=*(float *)G2H(*(g32 *)G2H(pic+0x1489ab));
 g32 positions=*(g32 *)G2H(*(g32 *)G2H(pic+0x148a13));
 int nlights=*(int *)G2H(numlights);
 int native_lights=nlights>0 && nlights<=3;
 int use_double=native_lights && lambert_rounding_supported();
 int used=0,nindices=0;
 struct mesh_vertex *out=NULL,last;
 if(use_mesh_arrays && on_main_thread() && nlights>=0 && nlights<=3 && mesh_array_state()) {
  int total=mesh_array_total(commands,count,limit);
  if(total)out=begin_mesh_arrays(total);
 }
 if(out && !nlights && kind!=MESH_GLOW) {
  const float *base=G2H(*(g32 *)G2H(pic+0x1aca97));
  int normal=0;
  do {
   const int length=count<0?-count:count;
   nindices=mesh_triangles(nindices,buffer_used+used,length,count<0);
   unlit_vertices(out+used,commands,length,scale_s,scale_t,base,alpha,G2H(positions),
                  kind==MESH_SHINY?G2H(pic+0x1c4a9f):NULL);
   commands+=4*length;used+=length;
   normal=commands[-3];
   count=*commands++;
  }while(count);
  // What the game's own loop leaves behind
  last=out[used-1];
  copy_three(G2H(frame-0x1c),base+3*normal);
  if(flip && kind==MESH_PLAIN) {
   const float *source=G2H(normals+12*normal);
   copy_three(G2H(frame-0x28),(float[]){source[0],-source[1],source[2]});
  }
 } else do {
  remaining=count<0?-count:count;
  if(out)nindices=mesh_triangles(nindices,buffer_used+used,remaining,count<0);
  else glBegin(count<0?GL_TRIANGLE_FAN:GL_TRIANGLE_STRIP);
  while(remaining>0 && commands[1]<limit) {
   int vertex=commands[0],normal=commands[1];
   int across=commands[2],down=commands[3];
   if(kind!=MESH_PLAIN) {
    // guest addresses wrap at 32 bits, so a broken model's numbers stay in the guest
    uint32_t index=kind==MESH_GLOW?*(uint32_t *)G2H(pic+0x17beab+4*(uint32_t)vertex):(uint32_t)normal;
    const int *at=G2H(pic+0x1c4a9f+8*index);
    across=at[0];down=at[1];
   }
   float s=(float)((double)scale_s*across);
   float t=(float)((double)scale_t*down);
   if(!out)glTexCoord2f(s,t);
   if(kind==MESH_GLOW) {
    const float *v=G2H(positions+12*vertex);
    if(out) {
     last=(struct mesh_vertex){{s,t},{0},{v[0],v[1],v[2]}};
     out[used++]=last;
    } else glVertex3f(v[0],v[1],v[2]);
    commands+=4;remaining--;
    continue;
   }
   g32 normal_ptr=normals+12*normal;
   if(flip && kind==MESH_PLAIN) {
    float *source=G2H(normal_ptr),*mirror=G2H(frame-0x28);
    mirror[0]=source[0];mirror[1]=-source[1];mirror[2]=source[2];
    normal_ptr=frame-0x28;
   }
   g32 base=*(g32 *)G2H(pic+0x1aca97)+12*normal;
   if(nlights==0)memcpy(G2H(frame-0x1c),G2H(base),12);
   else {
    uint32_t values[]={pic+0x1aca9f+48*vertex,normal_ptr,base,frame-0x1c};
    if(!native_lights)call_original(values,r);
    else native_lambert(values,nlights,use_double);
   }
   float *rgb=G2H(frame-0x1c);
   if(!out)glColor4f(rgb[0],rgb[1],rgb[2],alpha);
   float *v=G2H(positions+12*vertex);
   if(out) {
    last=(struct mesh_vertex){{s,t},{rgb[0],rgb[1],rgb[2],alpha},{v[0],v[1],v[2]}};
    out[used++]=last;
   } else {
    glVertex3f(v[0],v[1],v[2]);
   }
   commands+=4;remaining--;
  }
  if(!out)glEnd();
  count=*commands++;
 }while(count);
 if(out)end_mesh_arrays(used,nindices,&last,kind==MESH_GLOW);
 // esi and edi are the two loop-carried registers on exit.
 regs[1]=H2G(commands);regs[0]=remaining;
}
static void mesh(uint32_t *args,struct hres *r) { draw_mesh(args,r,MESH_PLAIN); }
static void shiny_mesh(uint32_t *args,struct hres *r) { draw_mesh(args,r,MESH_SHINY); }
static void glow_mesh(uint32_t *args,struct hres *r) { draw_mesh(args,r,MESH_GLOW); }
static struct hfn mesh_entry=R("mac32_native_studio_mesh",mesh);
static struct hfn shiny_entry=R("mac32_native_studio_shiny_mesh",shiny_mesh);
static struct hfn glow_entry=R("mac32_native_studio_glow_mesh",glow_mesh);
static void studio_branch(g32 at,uint8_t opcode,g32 target)
{
 uint8_t *p=G2H(at);
 int32_t rel=target-(at+5);
 p[0]=opcode;
 memcpy(p+1,&rel,4);
}

static g32 copy_prologue(g32 at,unsigned n)
{
 g32 copy=low_pages(4096,PROT_READ|PROT_WRITE|PROT_EXEC);uint8_t *p=G2H(copy);
 memcpy(p,G2H(at),n);p[n]=0xe9;int32_t rel=at+n-(copy+n+5);memcpy(p+n+1,&rel,4);return copy;
}
static int apply(struct image *img)
{
 g32 light=macho_local_sym(img,"_R_LightLambert"),render=macho_local_sym(img,"_R_GLStudioDrawPoints");
 if(!light||!render)return 0;
 const uint8_t a[]={0x55,0x53,0x57,0x56,0x83,0xec,0x5c};
 const uint8_t b[]={0x55,0x89,0xe5,0x53,0x57,0x56,0x81,0xec,0x9c,0,0,0};
 if(memcmp(G2H(light),a,sizeof a)||memcmp(G2H(render),b,sizeof b))return 0;
 numlights=light+12+0x187c64;
 radii=macho_local_sym(img,"_locallightR2");colors=radii+12;
 linear_gamma=macho_local_sym(img,"_lineargammatable");screen_gamma=macho_local_sym(img,"_screengammatable");
 gamma_scale=*(float *)G2H(light-0x39450+0x16aa58);
 if(!radii||!linear_gamma||!screen_gamma)return 0;
 original_lambert=copy_prologue(light,sizeof a);
 {
  // Each loop starts with the commands' address in ecx+edx and the first count in ax
  // or yet to be read, and all go on at the same place.
  static const struct { unsigned at; uint8_t expected[9]; struct hfn *entry; } loops[]={
   {0x8a0,{0x66,0x8b,0x04,0x11,0x66,0x85,0xc0,0x0f,0x84},&mesh_entry},
   {0xa60,{0x66,0x85,0xc0,0x0f,0x84,0x47,0x01,0x00,0x00},&shiny_entry},
   {0x796,{0x66,0x85,0xc0,0x0f,0x84,0x11,0x04,0x00,0x00},&glow_entry},
  };
  enum { LOOPS=sizeof loops/sizeof loops[0] };
  g32 resume=render+0xbb0;
  const uint8_t continuation[]={0x83,0x7d,0x84,0};
  if(memcmp(G2H(resume),continuation,sizeof continuation))return 0;
  for(int i=0;i<LOOPS;i++)
   if(memcmp(G2H(render+loops[i].at),loops[i].expected,sizeof loops[i].expected))return 0;
  g32 wrapper=low_pages(4096,PROT_READ|PROT_WRITE|PROT_EXEC);
  for(int i=0;i<LOOPS;i++,wrapper+=32) {
   const uint8_t begin[]={0x60,0x54},end[]={0x83,0xc4,4,0x61};
   memcpy(G2H(wrapper),begin,sizeof begin);
   studio_branch(wrapper+2,0xe8,hfn_stub(loops[i].entry));
   memcpy(G2H(wrapper+7),end,sizeof end);
   studio_branch(wrapper+11,0xe9,resume);
   studio_branch(render+loops[i].at,0xe9,wrapper);
  }
 }
 return 1;
}
const struct guest_patch patch_goldsrc_lambert={
 .library="hw.dylib",.sha256="df2a9e439cd6bbd0110741336e96b97824c777e092e6c4cb8e6fce75c41fbd6a", .tested_games = CS16 | HALF_LIFE,
 .game="GoldSrc",.what="native studio mesh",.apply=apply,
};
