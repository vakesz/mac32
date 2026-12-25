// The native drawing of model parts against plain OpenGL, and its fast loops against
// the plain rules they follow (make test-studio-mesh).
#include "../patches/goldsrc_lambert.c"
#include <assert.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>

uint64_t gcallv(g32 fn,int nargs,const uint32_t *args,double *st0)
{
 (void)fn,(void)nargs,(void)args,(void)st0;
 abort();
}

uint32_t gl_batch_draw_state(void) { return 0; }	// always ask GL

static g32 setup_mesh(void)
{
 mach_vm_address_t memory=0x30000000;
 assert(mach_vm_allocate(mach_task_self(),&memory,0x200000,VM_FLAGS_FIXED)==KERN_SUCCESS);
 g32 pic=(g32)memory,frame=pic+0x1000,commands=pic+0x2000;
 g32 positions=pic+0x3000,lighting=pic+0x4000,positions_ptr=pic+0x5000;
 g32 alpha=pic+0x6000,registers=pic+0x7000;
 numlights=pic+0x8000;
 const GLfloat coords[][2]={{-.9,-.9},{.1,-.9},{-.9,.2},{.1,.2},
  {-.2,-.25},{.9,-.25},{-.2,.75},{.9,.75},
  {-.8,.75},{-.2,.55},{.3,.8},{-.3,.95},{.8,.85}};
 const int16_t lengths[]={4,4,-4,1};
 int16_t *command=G2H(commands);
 GLfloat *xyz=G2H(positions),*rgb=G2H(lighting);
 int vertex=0;
 for(unsigned i=0;i<sizeof lengths/sizeof lengths[0];i++) {
  *command++=lengths[i];
  for(int j=0;j<abs(lengths[i]);j++,vertex++) {
   *command++=vertex;
   *command++=vertex;
   *command++=(vertex%4)*26;
   *command++=(vertex%3)*40;
   *xyz++=coords[vertex][0];
   *xyz++=coords[vertex][1];
   *xyz++=-.2f;
   *rgb++=((vertex+1)%5)*.24f;
   *rgb++=((vertex+2)%4)*.35f;
   *rgb++=((vertex+1)%3)*.45f;
  }
 }
 *command=0;
 // the chrome table and each vertex's normal, for the shiny and the glowing kind
 for(int i=0;i<vertex;i++) {
  ((int *)G2H(pic+0x17beab))[i]=(i*5)%vertex;
  ((int *)G2H(pic+0x1c4a9f))[2*i]=(i*37)%100;
  ((int *)G2H(pic+0x1c4a9f))[2*i+1]=(i*53)%100;
 }
 *(float *)G2H(frame-0x4c)=.01f;
 *(float *)G2H(frame-0x50)=.01f;
 *(g32 *)G2H(frame-0x54)=pic+0x9000;
 *(int *)G2H(frame-0x5c)=1;	// a mirrored model, for the normals it leaves behind
 for(int i=0;i<39;i++)((float *)G2H(pic+0x9000))[i]=i*.7f-9;
 *(float *)G2H(alpha)=.68f;
 *(uint8_t *)G2H(pic+0x1aca9b)=1;
 *(g32 *)G2H(pic+0x1aca97)=lighting;
 *(g32 *)G2H(pic+0x1489ab)=alpha;
 *(g32 *)G2H(pic+0x148a13)=positions_ptr;
 *(g32 *)G2H(positions_ptr)=positions;
 uint32_t *regs=G2H(registers);
 regs[2]=frame;
 regs[4]=pic;
 regs[6]=commands;
 return registers;
}

static void current(GLfloat *color,GLfloat *tc0,GLfloat *tc1)
{
 glGetFloatv(GL_CURRENT_COLOR,color);
 glActiveTexture(GL_TEXTURE0);
 glGetFloatv(GL_CURRENT_TEXTURE_COORDS,tc0);
 glActiveTexture(GL_TEXTURE1);
 glGetFloatv(GL_CURRENT_TEXTURE_COORDS,tc1);
}

// Strips and fans of every length, with random vertices
static void check_fast_loops(void)
{
 enum { MOST=200 };
 static int16_t commands[4*MOST];
 static float shades[3*MOST],positions[3*MOST];
 static int chrome[2*MOST];
 static struct mesh_vertex ours[MOST+1],plain[MOST+1];
 for(int length=0;length<=MOST;length++)for(int fan=0;fan<2;fan++) {
  const int first=rand()%60000,start=rand()%100;
  GLushort triangles[3*MOST];
  int n=0;
  for(int i=2;i<length;i++) {	// as in the OpenGL specification: every other one turns around
   triangles[n++]=(GLushort)(fan?first:first+i-2+(i&1));
   triangles[n++]=(GLushort)(fan?first+i-1:first+i-1-(i&1));
   triangles[n++]=(GLushort)(first+i);
  }
  assert(mesh_triangles(start,first,length,fan)==start+n && !memcmp(indices+start,triangles,2*(size_t)n));

  for(int i=0;i<3*MOST;i++)shades[i]=rand()/(float)RAND_MAX,positions[i]=rand()/1000.f-1e6f;
  for(int i=0;i<2*MOST;i++)chrome[i]=rand()-RAND_MAX/2;
  for(int i=0;i<MOST;i++)commands[4*i]=rand()%MOST,commands[4*i+1]=rand()%MOST,commands[4*i+2]=(int16_t)rand(),commands[4*i+3]=(int16_t)rand();
  const float scale_s=1.f/(1+rand()%700),scale_t=1.f/(1+rand()%700),alpha=rand()/(float)RAND_MAX;
  memset(ours,0x55,sizeof ours),memset(plain,0x55,sizeof plain);
  for(int i=0;i<length;i++) {
   const int16_t *c=commands+4*i;
   const int s=fan?chrome[2*c[1]]:c[2],t=fan?chrome[2*c[1]+1]:c[3];
   const float *rgb=shades+3*c[1],*v=positions+3*c[0];
   plain[i]=(struct mesh_vertex){{(float)((double)scale_s*s),(float)((double)scale_t*t)},{rgb[0],rgb[1],rgb[2],alpha},{v[0],v[1],v[2]}};
  }
  unlit_vertices(ours,commands,length,scale_s,scale_t,shades,alpha,positions,fan?chrome:NULL);
  assert(!memcmp(ours,plain,sizeof ours));
 }
}

int main(void)
{
 check_fast_loops();
 CGLPixelFormatAttribute attributes[]={kCGLPFAAllowOfflineRenderers,kCGLPFAColorSize,24,0};
 CGLPixelFormatObj format=NULL; GLint count=0;
 CGLContextObj gl=NULL;
 assert(CGLChoosePixelFormat(attributes,&format,&count)==kCGLNoError && format);
 assert(CGLCreateContext(format,NULL,&gl)==kCGLNoError && gl);
 CGLDestroyPixelFormat(format);
 CGLSetCurrentContext(gl);
 printf("GL %s / %s\n",glGetString(GL_VERSION),glGetString(GL_RENDERER));
 assert(mesh_array_state());
 GLuint fb,target,texture,caller_vao,buffer;
 glGenTextures(1,&target);glBindTexture(GL_TEXTURE_2D,target);
 glTexImage2D(GL_TEXTURE_2D,0,GL_RGBA8,32,32,0,GL_RGBA,GL_UNSIGNED_BYTE,NULL);
 glGenFramebuffersEXT(1,&fb);glBindFramebufferEXT(GL_FRAMEBUFFER_EXT,fb);
 glFramebufferTexture2DEXT(GL_FRAMEBUFFER_EXT,GL_COLOR_ATTACHMENT0_EXT,GL_TEXTURE_2D,target,0);
 assert(glCheckFramebufferStatusEXT(GL_FRAMEBUFFER_EXT)==GL_FRAMEBUFFER_COMPLETE_EXT);
 glViewport(0,0,32,32);glDisable(GL_DITHER);glClearColor(.17,.14,.08,1);
 GLubyte texels[]={255,231,124,201,87,243,156,204,120,125,255,177,200,215,220,215};
 glGenTextures(1,&texture);glBindTexture(GL_TEXTURE_2D,texture);
 glTexImage2D(GL_TEXTURE_2D,0,GL_RGBA8,2,2,0,GL_RGBA,GL_UNSIGNED_BYTE,texels);
 glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MIN_FILTER,GL_NEAREST);
 glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MAG_FILTER,GL_NEAREST);
 glEnable(GL_TEXTURE_2D);
 glActiveTexture(GL_TEXTURE1);
 glBindTexture(GL_TEXTURE_2D,texture);glEnable(GL_TEXTURE_2D);
 glMultiTexCoord4f(GL_TEXTURE1,.31f,.42f,.93f,1);
 glEnable(GL_BLEND);glBlendFunc(GL_SRC_ALPHA,GL_ONE_MINUS_SRC_ALPHA);
 glEnable(GL_FOG);glFogi(GL_FOG_MODE,GL_LINEAR);glFogf(GL_FOG_START,-1);glFogf(GL_FOG_END,1);
 glGenVertexArraysAPPLE(1,&caller_vao);
 glBindVertexArrayAPPLE(caller_vao);
 glGenBuffers(1,&buffer);glBindBuffer(GL_ARRAY_BUFFER,buffer);
 GLfloat data[20]={0};
 glBufferData(GL_ARRAY_BUFFER,sizeof data,data,GL_STATIC_DRAW);
 glVertexPointer(3,GL_FLOAT,0,(void *)0);glEnableClientState(GL_VERTEX_ARRAY);
 glColorPointer(4,GL_FLOAT,0,(void *)16);glEnableClientState(GL_COLOR_ARRAY);
 glClientActiveTexture(GL_TEXTURE1);
 glTexCoordPointer(2,GL_FLOAT,0,(void *)32);glEnableClientState(GL_TEXTURE_COORD_ARRAY);
 glNormalPointer(GL_FLOAT,0,(void *)40);glEnableClientState(GL_NORMAL_ARRAY);

 uint32_t args[]={setup_mesh()};
 uint32_t *regs=G2H(args[0]);
 struct hres result={0};
 const int16_t invalid[]={0,2048,0,0,0};
 assert(mesh_array_total(invalid,1,2048)==0);
 static void (*const kinds[])(uint32_t *,struct hres *)={mesh,shiny_mesh,glow_mesh};
 static const char *const names[]={"plain","shiny","glow"};
 GLubyte pictures[3][32*32*4];

 for(int kind=0;kind<3;kind++)for(int flat=0;flat<2;flat++) {
  glShadeModel(flat?GL_FLAT:GL_SMOOTH);
  GLubyte reference[32*32*4],actual[32*32*4];
  GLfloat a[12],b[12];
  uint8_t left[2][64];
  void *locals=G2H(regs[2]-0x40);
  memset(locals,0,sizeof left[0]);
  use_mesh_arrays=0;
  glColor4ub(220,120,40,255);
  glClear(GL_COLOR_BUFFER_BIT);kinds[kind](args,&result);
  assert(!regs[0] && regs[1]==regs[6]+sizeof(int16_t)*(4+4*13+1));
  glReadPixels(0,0,32,32,GL_RGBA,GL_UNSIGNED_BYTE,reference);current(a,a+4,a+8);
  memcpy(left[0],locals,sizeof left[0]);memset(locals,0,sizeof left[0]);
  assert(glGetError()==GL_NO_ERROR);
  glClear(GL_COLOR_BUFFER_BIT);
  use_mesh_arrays=1;
  glColor4ub(220,120,40,255);
  kinds[kind](args,&result);
  assert(!regs[0] && regs[1]==regs[6]+sizeof(int16_t)*(4+4*13+1));
  memcpy(left[1],locals,sizeof left[1]);
  assert(!memcmp(left[0],left[1],sizeof left[0]));
  assert(array_meshes==(uint64_t)(2*kind+flat+1) && array_vertices==13*array_meshes);
  glReadPixels(0,0,32,32,GL_RGBA,GL_UNSIGNED_BYTE,actual);current(b,b+4,b+8);
  GLenum error=glGetError();
  int different=0,max_delta=0;
  for(unsigned i=0;i<sizeof reference;i++) {
   int delta=abs(reference[i]-actual[i]);
   different+=delta!=0;
   if(delta>max_delta)max_delta=delta;
  }
  memcpy(pictures[kind],actual,sizeof actual);
  printf("%s, %s: %d bytes differ, max delta %d, attributes %s, error 0x%x\n",names[kind],flat?"flat":"smooth",different,max_delta,memcmp(a,b,sizeof a)?"differ":"equal",error);
  assert(!different && !memcmp(a,b,sizeof a) && error==GL_NO_ERROR);
  GLint value; void *pointer=NULL;
  glGetIntegerv(GL_VERTEX_ARRAY_BINDING_APPLE,&value);assert(value==(GLint)caller_vao);
  glGetIntegerv(GL_ARRAY_BUFFER_BINDING,&value);assert(value==(GLint)buffer);
  glGetIntegerv(GL_CLIENT_ACTIVE_TEXTURE,&value);assert(value==GL_TEXTURE1);
  glGetPointerv(GL_TEXTURE_COORD_ARRAY_POINTER,&pointer);assert(pointer==(void *)32);
  assert(glIsEnabled(GL_VERTEX_ARRAY) && glIsEnabled(GL_COLOR_ARRAY) && glIsEnabled(GL_TEXTURE_COORD_ARRAY) && glIsEnabled(GL_NORMAL_ARRAY));
  glClientActiveTexture(GL_TEXTURE0);assert(!glIsEnabled(GL_TEXTURE_COORD_ARRAY));
  glClientActiveTexture(GL_TEXTURE1);
  glGetIntegerv(GL_ACTIVE_TEXTURE,&value);assert(value==GL_TEXTURE1);
 }
 assert(memcmp(pictures[0],pictures[1],sizeof pictures[0]) && memcmp(pictures[1],pictures[2],sizeof pictures[0]));
 glEnable(GL_COLOR_MATERIAL);assert(!mesh_array_state());glDisable(GL_COLOR_MATERIAL);
 GLuint list=glGenLists(1);glNewList(list,GL_COMPILE);assert(!mesh_array_state());glEndList();
 GLfloat feedback[64];
 glFeedbackBuffer(64,GL_3D,feedback);glRenderMode(GL_FEEDBACK);assert(!mesh_array_state());glRenderMode(GL_RENDER);
 assert(glGetError()==GL_NO_ERROR);
 glEnable(0);
 mesh(args,&result);
 assert(glGetError()==GL_INVALID_ENUM && glGetError()==GL_NO_ERROR);
 printf("mesh arrays framebuffer and GL state match\n");
 return 0;
}
