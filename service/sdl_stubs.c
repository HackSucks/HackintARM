/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Link-time stubs for the SDL3 window path.
 *
 * reims opens a display window through SDL3 on Linux, but the co-located
 * service runs the display headless (window = NULL) and blits the frames to
 * KMS itself, so none of these is ever called.  They exist only so the
 * window crate, which reims links unconditionally on Linux, resolves
 * without shipping SDL3.  Long-returning with dummy args so an accidental
 * call yields 0 instead of undefined behaviour. */
#include <stdint.h>
long SDL_AddSurfaceAlternateImage(long a, long b, long c, long d, long e, long f) { (void)a; (void)b; (void)c; (void)d; (void)e; (void)f; return 0; }
long SDL_CreateColorCursor(long a, long b, long c, long d, long e, long f) { (void)a; (void)b; (void)c; (void)d; (void)e; (void)f; return 0; }
long SDL_CreateSurface(long a, long b, long c, long d, long e, long f) { (void)a; (void)b; (void)c; (void)d; (void)e; (void)f; return 0; }
long SDL_CreateWindow(long a, long b, long c, long d, long e, long f) { (void)a; (void)b; (void)c; (void)d; (void)e; (void)f; return 0; }
long SDL_DestroyCursor(long a, long b, long c, long d, long e, long f) { (void)a; (void)b; (void)c; (void)d; (void)e; (void)f; return 0; }
long SDL_DestroySurface(long a, long b, long c, long d, long e, long f) { (void)a; (void)b; (void)c; (void)d; (void)e; (void)f; return 0; }
long SDL_DestroyWindow(long a, long b, long c, long d, long e, long f) { (void)a; (void)b; (void)c; (void)d; (void)e; (void)f; return 0; }
long SDL_free(long a, long b, long c, long d, long e, long f) { (void)a; (void)b; (void)c; (void)d; (void)e; (void)f; return 0; }
long SDL_GetCurrentDisplayMode(long a, long b, long c, long d, long e, long f) { (void)a; (void)b; (void)c; (void)d; (void)e; (void)f; return 0; }
long SDL_GetCurrentVideoDriver(long a, long b, long c, long d, long e, long f) { (void)a; (void)b; (void)c; (void)d; (void)e; (void)f; return 0; }
long SDL_GetDefaultCursor(long a, long b, long c, long d, long e, long f) { (void)a; (void)b; (void)c; (void)d; (void)e; (void)f; return 0; }
long SDL_GetDisplayBounds(long a, long b, long c, long d, long e, long f) { (void)a; (void)b; (void)c; (void)d; (void)e; (void)f; return 0; }
long SDL_GetDisplayContentScale(long a, long b, long c, long d, long e, long f) { (void)a; (void)b; (void)c; (void)d; (void)e; (void)f; return 0; }
long SDL_GetDisplays(long a, long b, long c, long d, long e, long f) { (void)a; (void)b; (void)c; (void)d; (void)e; (void)f; return 0; }
long SDL_GetDisplayUsableBounds(long a, long b, long c, long d, long e, long f) { (void)a; (void)b; (void)c; (void)d; (void)e; (void)f; return 0; }
long SDL_GetError(long a, long b, long c, long d, long e, long f) { (void)a; (void)b; (void)c; (void)d; (void)e; (void)f; return 0; }
long SDL_GetFullscreenDisplayModes(long a, long b, long c, long d, long e, long f) { (void)a; (void)b; (void)c; (void)d; (void)e; (void)f; return 0; }
long SDL_GetPrimaryDisplay(long a, long b, long c, long d, long e, long f) { (void)a; (void)b; (void)c; (void)d; (void)e; (void)f; return 0; }
long SDL_GetWindowFlags(long a, long b, long c, long d, long e, long f) { (void)a; (void)b; (void)c; (void)d; (void)e; (void)f; return 0; }
long SDL_GetWindowID(long a, long b, long c, long d, long e, long f) { (void)a; (void)b; (void)c; (void)d; (void)e; (void)f; return 0; }
long SDL_GetWindowKeyboardGrab(long a, long b, long c, long d, long e, long f) { (void)a; (void)b; (void)c; (void)d; (void)e; (void)f; return 0; }
long SDL_GetWindowSize(long a, long b, long c, long d, long e, long f) { (void)a; (void)b; (void)c; (void)d; (void)e; (void)f; return 0; }
long SDL_GetWindowSizeInPixels(long a, long b, long c, long d, long e, long f) { (void)a; (void)b; (void)c; (void)d; (void)e; (void)f; return 0; }
long SDL_HideCursor(long a, long b, long c, long d, long e, long f) { (void)a; (void)b; (void)c; (void)d; (void)e; (void)f; return 0; }
long SDL_HideWindow(long a, long b, long c, long d, long e, long f) { (void)a; (void)b; (void)c; (void)d; (void)e; (void)f; return 0; }
long SDL_Init(long a, long b, long c, long d, long e, long f) { (void)a; (void)b; (void)c; (void)d; (void)e; (void)f; return 0; }
long SDL_PollEvent(long a, long b, long c, long d, long e, long f) { (void)a; (void)b; (void)c; (void)d; (void)e; (void)f; return 0; }
long SDL_PushEvent(long a, long b, long c, long d, long e, long f) { (void)a; (void)b; (void)c; (void)d; (void)e; (void)f; return 0; }
long SDL_RegisterEvents(long a, long b, long c, long d, long e, long f) { (void)a; (void)b; (void)c; (void)d; (void)e; (void)f; return 0; }
long SDL_SetCursor(long a, long b, long c, long d, long e, long f) { (void)a; (void)b; (void)c; (void)d; (void)e; (void)f; return 0; }
long SDL_SetHint(long a, long b, long c, long d, long e, long f) { (void)a; (void)b; (void)c; (void)d; (void)e; (void)f; return 0; }
long SDL_SetWindowFullscreen(long a, long b, long c, long d, long e, long f) { (void)a; (void)b; (void)c; (void)d; (void)e; (void)f; return 0; }
long SDL_SetWindowKeyboardGrab(long a, long b, long c, long d, long e, long f) { (void)a; (void)b; (void)c; (void)d; (void)e; (void)f; return 0; }
long SDL_SetWindowMinimumSize(long a, long b, long c, long d, long e, long f) { (void)a; (void)b; (void)c; (void)d; (void)e; (void)f; return 0; }
long SDL_SetWindowMouseGrab(long a, long b, long c, long d, long e, long f) { (void)a; (void)b; (void)c; (void)d; (void)e; (void)f; return 0; }
long SDL_SetWindowMouseRect(long a, long b, long c, long d, long e, long f) { (void)a; (void)b; (void)c; (void)d; (void)e; (void)f; return 0; }
long SDL_SetWindowPosition(long a, long b, long c, long d, long e, long f) { (void)a; (void)b; (void)c; (void)d; (void)e; (void)f; return 0; }
long SDL_SetWindowSize(long a, long b, long c, long d, long e, long f) { (void)a; (void)b; (void)c; (void)d; (void)e; (void)f; return 0; }
long SDL_SetWindowTitle(long a, long b, long c, long d, long e, long f) { (void)a; (void)b; (void)c; (void)d; (void)e; (void)f; return 0; }
long SDL_ShowCursor(long a, long b, long c, long d, long e, long f) { (void)a; (void)b; (void)c; (void)d; (void)e; (void)f; return 0; }
long SDL_ShowWindow(long a, long b, long c, long d, long e, long f) { (void)a; (void)b; (void)c; (void)d; (void)e; (void)f; return 0; }
long SDL_Vulkan_CreateSurface(long a, long b, long c, long d, long e, long f) { (void)a; (void)b; (void)c; (void)d; (void)e; (void)f; return 0; }
long SDL_WaitEventTimeout(long a, long b, long c, long d, long e, long f) { (void)a; (void)b; (void)c; (void)d; (void)e; (void)f; return 0; }
