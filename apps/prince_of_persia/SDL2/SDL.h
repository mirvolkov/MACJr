/*
 * The part of SDL2 that SDLPoP (vendor/SDLPoP) uses, for MacJr: apps/prince_of_persia/sdl.c
 * and video.c implement it. Not SDL's code, only its names.
 *
 * Surfaces are of two kinds: 8-bit with a palette (sprites) and 32-bit
 * 0xAARRGGBB (everything drawn on), which the display takes as it is
 * (blit_xrgb8888). A 24-bit surface the game asks for is a 32-bit one whose
 * alpha means nothing (format->Amask 0).
 */
#ifndef PRINCE_SDL_H
#define PRINCE_SDL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

typedef uint8_t Uint8;
typedef uint16_t Uint16;
typedef int8_t Sint8;
typedef int16_t Sint16;
typedef uint32_t Uint32;
typedef int32_t Sint32;
typedef uint64_t Uint64;
typedef int SDL_bool;
#define SDL_FALSE 0
#define SDL_TRUE  1

#define SDL_LIL_ENDIAN 1234
#define SDL_BIG_ENDIAN 4321
#define SDL_BYTEORDER  SDL_LIL_ENDIAN
#define SDL_SwapLE16(x) ((Uint16)(x))
#define SDL_SwapLE32(x) ((Uint32)(x))
#define SDL_SwapBE16(x) __builtin_bswap16(x)
#define SDL_SwapBE32(x) __builtin_bswap32(x)
#define SDL_memset memset
#define SDL_COMPILE_TIME_ASSERT(name, x) _Static_assert(x, #name)

typedef struct { Uint8 major, minor, patch; } SDL_version;
#define SDL_VERSION(v) ((v)->major = 2, (v)->minor = 0, (v)->patch = 20)
#define SDL_GetVersion(v) SDL_VERSION(v)
#define SDL_VERSION_ATLEAST(a, b, c) 1

const char *SDL_GetError(void);
#define IMG_GetError SDL_GetError

/* ---- surfaces ---- */

typedef struct { int x, y, w, h; } SDL_Rect;
typedef struct { Uint8 r, g, b, a; } SDL_Color;
typedef struct { int ncolors; SDL_Color *colors; } SDL_Palette;
typedef struct {
  Uint32 format;
  SDL_Palette *palette; /* NULL: 32-bit */
  Uint8 BitsPerPixel, BytesPerPixel;
  Uint32 Rmask, Gmask, Bmask, Amask;
} SDL_PixelFormat;
typedef struct SDL_Surface {
  SDL_PixelFormat *format;
  int w, h, pitch;
  void *pixels;
  SDL_Rect clip_rect;
  /* ours */
  bool keyed;               /* index (or color) 0 is transparent */
  bool blend;               /* SDL_BLENDMODE_BLEND */
  int dirty_y0, dirty_y1;   /* rows drawn on since the display last got them */
  SDL_PixelFormat fmt;
  SDL_Palette pal;
} SDL_Surface;

#define SDL_PIXELFORMAT_INDEX8   1
#define SDL_PIXELFORMAT_RGB24    2
#define SDL_PIXELFORMAT_ARGB8888 3
#define SDL_ISPIXELFORMAT_INDEXED(f) ((f) == SDL_PIXELFORMAT_INDEX8)
#define SDL_ALPHA_OPAQUE      255
#define SDL_ALPHA_TRANSPARENT 0
#define SDL_BLENDMODE_NONE  0
#define SDL_BLENDMODE_BLEND 1

SDL_Surface *SDL_CreateRGBSurface(Uint32 flags, int w, int h, int depth, Uint32 r, Uint32 g, Uint32 b, Uint32 a);
void SDL_FreeSurface(SDL_Surface *s);
SDL_Surface *SDL_ConvertSurface(SDL_Surface *s, const SDL_PixelFormat *f, Uint32 flags);
SDL_Surface *SDL_ConvertSurfaceFormat(SDL_Surface *s, Uint32 format, Uint32 flags);
int SDL_LockSurface(SDL_Surface *s); /* the game writes pixels itself: all rows count as drawn on */
#define SDL_UnlockSurface(s) ((void)(s))
int SDL_SetColorKey(SDL_Surface *s, int on, Uint32 key); /* key 0 only */
int SDL_SetSurfaceBlendMode(SDL_Surface *s, int mode);
#define SDL_SetSurfaceAlphaMod(s, a) ((void)(s), 0) /* always 255 */
int SDL_SetPaletteColors(SDL_Palette *p, const SDL_Color *c, int first, int n);
int SDL_SetSurfacePalette(SDL_Surface *s, SDL_Palette *p); /* copies the colors */
SDL_bool SDL_SetClipRect(SDL_Surface *s, const SDL_Rect *r);
int SDL_FillRect(SDL_Surface *s, const SDL_Rect *r, Uint32 color);
int SDL_BlitSurface(SDL_Surface *s, const SDL_Rect *sr, SDL_Surface *d, SDL_Rect *dr);
#define SDL_BlitScaled(s, sr, d, dr) (-1) /* only for scaled output, never here */
Uint32 SDL_MapRGBA(const SDL_PixelFormat *f, Uint8 r, Uint8 g, Uint8 b, Uint8 a);
#define SDL_MapRGB(f, r, g, b) SDL_MapRGBA(f, r, g, b, 255)

/* ---- streams ---- */

typedef struct SDL_RWops SDL_RWops;
SDL_RWops *SDL_RWFromFile(const char *path, const char *mode);
SDL_RWops *SDL_RWFromConstMem(const void *mem, int size);
size_t SDL_RWread(SDL_RWops *rw, void *buf, size_t size, size_t n);
size_t SDL_RWwrite(SDL_RWops *rw, const void *buf, size_t size, size_t n);
int SDL_RWclose(SDL_RWops *rw);

SDL_Surface *IMG_Load_RW(SDL_RWops *rw, int close);
#define IMG_Load(path) ((void)(path), (SDL_Surface *)NULL) /* the window's icon */

/* ---- the window: the display ---- */

typedef struct SDL_Window SDL_Window;
typedef struct SDL_Renderer SDL_Renderer;
typedef struct SDL_Texture SDL_Texture;
typedef struct { Uint32 flags; } SDL_RendererInfo;
extern char g_sdl_dummy; /* what the opaque pointers point to */

#define SDL_INIT_VIDEO          0
#define SDL_INIT_TIMER          0
#define SDL_INIT_NOPARACHUTE    0
#define SDL_INIT_GAMECONTROLLER 0
#define SDL_INIT_HAPTIC         0
#define SDL_Init(f)          0
#define SDL_InitSubSystem(f) 0
#define SDL_Quit()           ((void)0) /* atexit() cleans up (prince_of_persia.c) */
#define SDL_HINT_RENDER_SCALE_QUALITY ""
#define SDL_HINT_RENDER_VSYNC ""
#define SDL_SetHint(n, v) ((void)0)
#define SDL_WINDOW_FULLSCREEN_DESKTOP 1
#define SDL_WINDOW_RESIZABLE          0
#define SDL_WINDOW_ALLOW_HIGHDPI      0
#define SDL_WINDOWPOS_UNDEFINED       0
#define SDL_RENDERER_SOFTWARE      0
#define SDL_RENDERER_ACCELERATED   0
#define SDL_RENDERER_TARGETTEXTURE 0
#define SDL_TEXTUREACCESS_STREAMING 0
#define SDL_TEXTUREACCESS_TARGET    0
#define SDL_CreateWindow(t, x, y, w, h, f) ((SDL_Window *)&g_sdl_dummy)
#define SDL_CreateRenderer(w, i, f)        ((SDL_Renderer *)&g_sdl_dummy)
#define SDL_CreateTexture(r, f, a, w, h)   ((SDL_Texture *)&g_sdl_dummy)
#define SDL_GetRendererInfo(r, i)    ((i)->flags = 0, 0)
#define SDL_SetWindowIcon(w, i)      ((void)(i))
#define SDL_SetWindowTitle(w, t)     ((void)(t))
#define SDL_GetWindowFlags(w)        ((Uint32)0)
#define SDL_SetWindowFullscreen(w, f) ((void)0)
#define SDL_ShowCursor(v)            ((void)0)
#define SDL_ENABLE  1
#define SDL_DISABLE 0
#define SDL_RenderSetIntegerScale(r, v)  0
#define SDL_RenderSetLogicalSize(r, w, h) 0
#define SDL_RenderGetLogicalSize(r, w, h) ((void)(*(w) = 320, *(h) = 200))
#define SDL_RenderGetScale(r, x, y)       ((void)(*(x) = 1, *(y) = 1))
#define SDL_RenderGetViewport(r, v)       ((void)(*(v) = (SDL_Rect){0, 0, 320, 200}))
#define SDL_GetRendererOutputSize(r, w, h) (*(w) = 320, *(h) = 200, 0)
#define SDL_SetRenderTarget(r, t)     ((void)0)
#define SDL_RenderClear(r)            ((void)0)
#define SDL_RenderCopy(r, t, a, b)    ((void)0)
/* The frame: its pixels here, sent by SDL_RenderPresent() (video.c) */
int SDL_UpdateTexture(SDL_Texture *t, const SDL_Rect *r, const void *pixels, int pitch);
void SDL_RenderPresent(SDL_Renderer *r);

/* ---- time ---- */

void SDL_Delay(Uint32 ms);
Uint64 SDL_GetPerformanceCounter(void); /* microseconds */
#define SDL_GetPerformanceFrequency() ((Uint64)1000000)
typedef int SDL_TimerID;
#define SDL_AddTimer(ms, cb, arg) ((void)(cb), 1) /* only a debug cheat's */

/* ---- input ---- */

#include "scancodes.h"
#define SDL_NUM_SCANCODES 512
#define KMOD_SHIFT 0x0003
#define KMOD_CTRL  0x00C0
#define KMOD_ALT   0x0300

enum {
  SDL_QUIT = 1, SDL_WINDOWEVENT, SDL_KEYDOWN, SDL_KEYUP, SDL_TEXTINPUT, SDL_MOUSEBUTTONDOWN, SDL_MOUSEWHEEL,
  SDL_JOYAXISMOTION, SDL_JOYBUTTONDOWN, SDL_JOYBUTTONUP, SDL_CONTROLLERAXISMOTION, SDL_CONTROLLERBUTTONDOWN,
  SDL_CONTROLLERBUTTONUP, SDL_CONTROLLERDEVICEADDED, SDL_CONTROLLERDEVICEREMOVED, SDL_USEREVENT,
};
enum { SDL_WINDOWEVENT_EXPOSED = 1, SDL_WINDOWEVENT_SIZE_CHANGED, SDL_WINDOWEVENT_FOCUS_GAINED };
enum { SDL_BUTTON_LEFT = 1, SDL_BUTTON_RIGHT = 3, SDL_BUTTON_X1 };
enum {
  SDL_CONTROLLER_AXIS_LEFTX, SDL_CONTROLLER_AXIS_LEFTY, SDL_CONTROLLER_AXIS_RIGHTX, SDL_CONTROLLER_AXIS_RIGHTY,
  SDL_CONTROLLER_AXIS_TRIGGERLEFT, SDL_CONTROLLER_AXIS_TRIGGERRIGHT,
};
enum {
  SDL_CONTROLLER_BUTTON_A, SDL_CONTROLLER_BUTTON_B, SDL_CONTROLLER_BUTTON_X, SDL_CONTROLLER_BUTTON_Y,
  SDL_CONTROLLER_BUTTON_BACK, SDL_CONTROLLER_BUTTON_START, SDL_CONTROLLER_BUTTON_DPAD_UP,
  SDL_CONTROLLER_BUTTON_DPAD_DOWN, SDL_CONTROLLER_BUTTON_DPAD_LEFT, SDL_CONTROLLER_BUTTON_DPAD_RIGHT,
};
typedef struct {
  Uint32 type;
  struct { struct { int scancode; Uint16 mod; } keysym; } key;
  struct { char text[8]; } text;
  struct { int event; } window;
  struct { int button; } button, cbutton, jbutton;
  struct { int y; } wheel;
  struct { int axis, value; } caxis, jaxis;
  struct { int which; } cdevice;
  struct { int code; void *data1; } user;
} SDL_Event;
int SDL_PollEvent(SDL_Event *e);
#define SDL_PushEvent(e) ((void)(e), 1) /* only "a sound ended", which the game ignores */
const Uint8 *SDL_GetKeyboardState(int *n);
const char *SDL_GetScancodeName(int code);
extern bool g_text_input; /* a name is being typed */
#define SDL_StartTextInput()    ((void)(g_text_input = true))
#define SDL_StopTextInput()     ((void)(g_text_input = false))
#define SDL_SetTextInputRect(r) ((void)(r))
#define SDL_GetMouseState(x, y) ((void)(*(x) = 0, *(y) = 0))

/* No game controllers */
typedef struct SDL_GameController SDL_GameController;
typedef struct SDL_Joystick SDL_Joystick;
typedef struct SDL_Haptic SDL_Haptic;
#define SDL_NumJoysticks()        0
#define SDL_IsGameController(i)   0
#define SDL_GameControllerOpen(i) ((SDL_GameController *)NULL)
#define SDL_GameControllerClose(c) ((void)0)
#define SDL_GameControllerFromInstanceID(i) ((SDL_GameController *)NULL)
#define SDL_GameControllerAddMappingsFromFile(f) ((void)(f))
#define SDL_GameControllerRumble(c, a, b, ms) ((void)0)
#define SDL_JoystickOpen(i) ((SDL_Joystick *)NULL)
#define SDL_JoystickRumble(j, a, b, ms) ((void)0)
#define SDL_HapticOpen(i) ((SDL_Haptic *)NULL)
#define SDL_HapticRumbleInit(h) ((void)0)
#define SDL_HapticRumblePlay(h, s, ms) ((void)0)

/* ---- sound: none yet, the game goes on without ---- */

typedef Uint16 SDL_AudioFormat;
#define AUDIO_U8     0x0008
#define AUDIO_S16SYS 0x8010
typedef struct {
  int freq;
  SDL_AudioFormat format;
  Uint8 channels, silence;
  Uint16 samples;
  void (*callback)(void *arg, Uint8 *stream, int len);
  void *userdata;
} SDL_AudioSpec;
#define SDL_OpenAudio(want, got) ((void)(want), -1)
#define SDL_PauseAudio(on) ((void)0)
#define SDL_LockAudio()    ((void)0)
#define SDL_UnlockAudio()  ((void)0)

#endif
