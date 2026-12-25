// Render classic aspect ratios into the desktop fullscreen backbuffer.
#include "../src/patches.h"
#include <string.h>
#include <ApplicationServices/ApplicationServices.h>
static g32 video, addmode;
static g32 window_rect, update_window_vars;

struct window_bounds {
 int left, right, top, bottom;
};

static void sync_window_rect(struct window_bounds *bounds, int center_x, int center_y)
{
 gcall(update_window_vars, 3, H2G(bounds), center_x, center_y);
 // The engine caches the fallback before SDL updates the caller's rectangle.
 if (bounds->right > bounds->left && bounds->bottom > bounds->top)
  memcpy(G2H(window_rect), bounds, sizeof *bounds);
}

static struct hfn sync_rect = G("mac32_goldsrc_sync_window_rect", sync_window_rect, "v:pii");

static void setup_modes(uint32_t *args, struct hres *r)
{
 (void)args;
 g32 object = *(g32 *)G2H(video);
 static const int sizes[][2] = {{640,480},{800,600},{1024,768},{1280,960},{1280,1024},{1600,1200},{1280,720},{1920,1080}};
 for (unsigned i=0;i<sizeof sizes/sizeof sizes[0];i++)
  gcall(addmode,4,object,sizes[i][0],sizes[i][1],32);
 CFArrayRef modes=CGDisplayCopyAllDisplayModes(CGMainDisplayID(),NULL);
 if(modes){
  for(CFIndex i=0;i<CFArrayGetCount(modes);i++){
   CGDisplayModeRef mode=(CGDisplayModeRef)(uintptr_t)CFArrayGetValueAtIndex(modes,i);
   gcall(addmode,4,object,(int)CGDisplayModeGetWidth(mode),(int)CGDisplayModeGetHeight(mode),32);
  }
  CFRelease(modes);
 }
 r->rax=0;
}
static struct hfn setup = R("mac32_goldsrc_video_modes",setup_modes);
// The picture is drawn at the chosen resolution off screen and then scaled to the
// screen. "Low video quality" turns that off and has the display itself switch
// to the resolution, which desktop fullscreen does not do: the game was a small
// picture in the corner. So low quality keeps the scaling and only goes without
// multisampling, as it does without anisotropic textures.
static int keep_scaled_picture(struct image *img)
{
 g32 fn=macho_local_sym(img,"_GL_SetMode");
 if(!fn)return 0;
 uint8_t *p=G2H(fn+0x9d);
 // testl %eax, %eax; jle over the next; movl $0, bDoScaledFBO
 static const uint8_t old[]={0x85,0xc0,0x7e,0x0a,0xc7,0x87,0x46,0xc4,0x0c,0x00,0,0,0,0};
 // movb $1, the byte that -nomsaa sets; nop
 static const uint8_t low[]={0xc6,0x87,0x36,0xc4,0x60,0x00,1,0x0f,0x1f,0x00};
 if(memcmp(p,old,sizeof old))return 0;
 memcpy(p+4,low,sizeof low);
 return 1;
}
static int apply(struct image *img)
{
 g32 fn=macho_local_sym(img,"__Z18SetupSDLVideoModesv");
 g32 change=macho_local_sym(img,"__ZN17CVideoMode_OpenGL33ChangeDisplaySettingsToFullscreenEv");
 addmode=macho_local_sym(img,"__ZN17CVideoMode_Common7AddModeEiii");
 if(!fn||!change||!addmode)return 0;
 uint8_t *p=G2H(change+0x29);
 static const uint8_t old[]={0xbf,1,0,0,0};
 if(memcmp(p,old,5))return 0;
 // Resolve the video object from this build's PIC load in SetupSDLVideoModes.
 video=fn + 0xe + 0x71a93e;
 if(!patch_jump(img,"__Z18SetupSDLVideoModesv",&setup))return 0;
 uint32_t desktop=0x1001;
 memcpy(p+1,&desktop,4);
 g32 load = macho_local_sym(img, "__ZN17CVideoMode_Common18LoadStartupGraphicEv");
 static const uint8_t compare[] = {0xe8, 0x88, 0x7a, 0x06, 0x00};
 if (load) goldsrc_patch_background_scale(load + 0x32b, compare);
 update_window_vars = macho_local_sym(img, "_VID_UpdateWindowVars");
 window_rect = macho_local_sym(img, "_window_rect");
 g32 position = macho_local_sym(img, "__ZN17CVideoMode_Common20UpdateWindowPositionEv");
 if (position && update_window_vars && window_rect) {
  g32 site = position + 0x7c;
  uint8_t *call = G2H(site);
  static const uint8_t original[] = {0xe8, 0x4f, 0x90, 0xfc, 0xff};
  if (!memcmp(call, original, sizeof original)) {
   int32_t rel = hfn_stub(&sync_rect) - (site + 5);
   memcpy(call + 1, &rel, sizeof rel);
  }
 }
 return keep_scaled_picture(img);
}
const struct guest_patch patch_goldsrc_video={
 .library="hw.dylib", .sha256="df2a9e439cd6bbd0110741336e96b97824c777e092e6c4cb8e6fce75c41fbd6a",
 .game="GoldSrc", .what="offers classic desktop-fullscreen resolutions and fixes startup and loading display and low video quality", .apply=apply,
};
