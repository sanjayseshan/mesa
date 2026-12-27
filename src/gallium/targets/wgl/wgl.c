/**************************************************************************
 *
 * Copyright 2009-2010 VMware, Inc.
 * All Rights Reserved.
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the
 * "Software"), to deal in the Software without restriction, including
 * without limitation the rights to use, copy, modify, merge, publish,
 * distribute, sub license, and/or sell copies of the Software, and to
 * permit persons to whom the Software is furnished to do so, subject to
 * the following conditions:
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NON-INFRINGEMENT. IN NO EVENT SHALL
 * THE COPYRIGHT HOLDERS, AUTHORS AND/OR ITS SUPPLIERS BE LIABLE FOR ANY CLAIM,
 * DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR
 * OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE
 * USE OR OTHER DEALINGS IN THE SOFTWARE.
 *
 * The above copyright notice and this permission notice (including the
 * next paragraph) shall be included in all copies or substantial portions
 * of the Software.
 *
 *
 **************************************************************************/

/**
 * @file
 * Softpipe/LLVMpipe support.
 *
 * @author Jose Fonseca <jfonseca@vmware.com>
 */


#include <windows.h>
#include <stdint.h>
#include <string.h>

#include "util/u_debug.h"
#include "stw_winsys.h"
#include "stw_device.h"
#include "stw_context.h"
/* Mesa's core headers cannot be included next to windows.h: the texture lookup lives in st_cb_texture.c. */
struct st_context;
extern struct pipe_resource *st_nvx_texture_resource(struct st_context *st, unsigned name, struct pipe_context **pipe);
#include "util/format/u_format.h"
#include "util/u_math.h"
#include "util/u_memory.h"
#include "gdi/gdi_sw_winsys.h"
#include "pipe/p_screen.h"
#include "pipe/p_context.h"
#include "frontend/winsys_handle.h"

#ifdef GALLIUM_SOFTPIPE
#include "softpipe/sp_texture.h"
#include "softpipe/sp_screen.h"
#include "softpipe/sp_public.h"
static bool use_softpipe = false;
#endif

#ifdef GALLIUM_LLVMPIPE
#include "llvmpipe/lp_texture.h"
#include "llvmpipe/lp_screen.h"
#include "llvmpipe/lp_public.h"
#endif

#ifdef GALLIUM_D3D12
#include "d3d12/wgl/d3d12_wgl_public.h"
#endif

#ifdef GALLIUM_ZINK
#include "zink/zink_public.h"
#endif

#ifdef GALLIUM_LLVMPIPE
static bool use_llvmpipe = false;
#endif
#ifdef GALLIUM_D3D12
static bool use_d3d12 = false;
#endif
#ifdef GALLIUM_ZINK
static bool use_zink = false;
#endif

static const char *created_driver_name = NULL;

extern int nvx_wgl_present_gpu_copy(HDC hdc, uint32_t handle,
                                   uint32_t stride, uint32_t width,
                                   uint32_t height);
extern void NvxWglRecordMesaInitStage(const char *stage);
extern int nvx_wgl_wait_gpu_buffer(uint32_t handle);
extern uint64_t nvx_wgl_present_timer(void);
extern uint32_t nvx_wgl_present_elapsed_us(uint64_t start);
extern void nvx_wgl_trace_stage_timing(uint32_t blit_us, uint32_t flush_us);
#ifndef NVX_ENABLE_PERF_PROFILE
#define nvx_wgl_present_timer() 0ULL
#define nvx_wgl_present_elapsed_us(start) ((void)(start), 0U)
#define nvx_wgl_trace_stage_timing(blit, flush) ((void)0)
#endif
extern void nvx_wgl_set_hdc(HDC hdc);
extern void nvx_wgl_process_detach(void);
extern struct pipe_screen *nvx_wgl_create_native_nouveau_screen(void);

static volatile LONG nvx_present_busy;
static volatile LONG nvx_present_trace_count;
static bool use_nouveau;

static void
nvx_present_trace(const char *stage)
{
   if (InterlockedIncrement(&nvx_present_trace_count) <= 48)
      NvxWglRecordMesaInitStage(stage);
}

static struct pipe_screen *nvx_present_screen;
static struct pipe_resource *nvx_present_stage;
static unsigned nvx_present_width;
static unsigned nvx_present_height;
static enum pipe_format nvx_present_format;

/* Under DWM composition a window shows its redirected surface, so a GPU copy
 * straight to the screen is painted over and the window stays blank. Present
 * through GDI then. dwmapi.dll does not exist before Vista. */
static bool
nvx_dwm_composing(void)
{
   typedef HRESULT (WINAPI *enabled_fn)(BOOL *);
   static enabled_fn enabled;
   static bool looked;
   BOOL on = FALSE;
   /* The compositor's own frames are what reaches the screen. */
   if (GetModuleHandleA("dwm.exe"))
      return false;
   if (!looked) {
      HMODULE dwm = LoadLibraryA("dwmapi.dll");
      if (dwm)
         enabled = (enabled_fn)(void *)GetProcAddress(dwm, "DwmIsCompositionEnabled");
      looked = true;
   }
   return enabled && SUCCEEDED(enabled(&on)) && on;
}

static bool
nvx_wgl_present_gpu(struct pipe_screen *screen, struct pipe_context *ctx,
                    struct pipe_resource *res, HDC hDC)
{
   struct pipe_resource templ;
   struct pipe_box box;
   struct winsys_handle handle;
   bool result = false;
   uint64_t blit_start, flush_start;

   if (!screen || !ctx || !res || !hDC || !screen->resource_create ||
       !screen->resource_get_handle || !ctx->resource_copy_region ||
       !ctx->flush || res->target != PIPE_TEXTURE_2D ||
       (res->format != PIPE_FORMAT_B8G8R8A8_UNORM && res->format != PIPE_FORMAT_B8G8R8X8_UNORM) || res->nr_samples > 1 ||
       !res->width0 || !res->height0 || res->width0 > 4096 ||
       res->height0 > 4096)
      { char m[200]; wsprintfA(m, "GPU present: reject scr=%p ctx=%p res=%p tgt=%d fmt=%d ns=%d size=%dx%d", (void*)screen, (void*)ctx, (void*)res, res ? (int)res->target : -1, res ? (int)res->format : -1, res ? (int)res->nr_samples : -1, res ? (int)res->width0 : 0, res ? (int)res->height0 : 0); nvx_present_trace(m); return false; }

   if (InterlockedCompareExchange(&nvx_present_busy, 1, 0) != 0)
      return false;

   if (nvx_present_stage &&
       (nvx_present_screen != screen || nvx_present_width != res->width0 ||
        nvx_present_height != res->height0 ||
        nvx_present_format != res->format)) {
      nvx_present_screen->resource_destroy(nvx_present_screen,
                                           nvx_present_stage);
      nvx_present_stage = NULL;
      nvx_present_screen = NULL;
   }
   if (!nvx_present_stage) {
      memset(&templ, 0, sizeof(templ));
      templ.target = PIPE_TEXTURE_2D;
      templ.format = res->format;
      templ.width0 = res->width0;
      templ.height0 = res->height0;
      templ.depth0 = 1;
      templ.array_size = 1;
      templ.last_level = 0;
      templ.nr_samples = 1;
      templ.nr_storage_samples = 1;
      templ.usage = PIPE_USAGE_STAGING;
      templ.bind = PIPE_BIND_SHARED | PIPE_BIND_LINEAR;
      nvx_present_stage = screen->resource_create(screen, &templ);
      if (!nvx_present_stage) {
         nvx_present_trace("GPU present: staging resource allocation failed");
         goto done;
      }
      nvx_present_screen = screen;
      nvx_present_width = res->width0;
      nvx_present_height = res->height0;
      nvx_present_format = res->format;
   }

   memset(&box, 0, sizeof(box));
   box.width = res->width0;
   box.height = res->height0;
   box.depth = 1;
   blit_start = nvx_wgl_present_timer();
   ctx->resource_copy_region(ctx, nvx_present_stage, 0, 0, 0, 0,
                             res, 0, &box);
   flush_start = nvx_wgl_present_timer();
   ctx->flush(ctx, NULL, 0);
   nvx_wgl_trace_stage_timing(nvx_wgl_present_elapsed_us(blit_start),
                              nvx_wgl_present_elapsed_us(flush_start));

   memset(&handle, 0, sizeof(handle));
   handle.type = WINSYS_HANDLE_TYPE_SHARED;
   if (screen->resource_get_handle(screen, ctx, nvx_present_stage,
                                   &handle, 0) &&
       handle.handle && handle.stride &&
       nvx_wgl_wait_gpu_buffer((uint32_t)(uintptr_t)handle.handle))
      result = nvx_wgl_present_gpu_copy(hDC,
                                        (uint32_t)(uintptr_t)handle.handle,
                                        handle.stride,
                                        res->width0, res->height0) != 0;
   else
      nvx_present_trace("GPU present: staging export or NVX fence wait failed");

done:
   if (!result)
      nvx_present_trace("GPU present: attempt fell back to Mesa flush/readback");
   InterlockedExchange(&nvx_present_busy, 0);
   return result;
}


#ifdef NVX_ENABLE_ZINK /* Zink-on-NVK ICD builds only */
#include "util/u_inlines.h"
#include "util/os_time.h"
extern bool nvx_zink_resource_vkmem(struct pipe_resource *pres, uint64_t *mem,
                                    uint64_t *offset);
extern int nvx_wgl_present_gpu_buffer(HDC hdc, uint64_t buffer_id,
                                      uint64_t client_token, uint32_t stride,
                                      uint32_t width, uint32_t height);
typedef int (*nvx_nvk_import_fn)(uint64_t, uint64_t *, uint64_t *);
typedef void (*nvx_nvk_release_fn)(uint64_t, uint64_t);

#define NVX_ZP_SLOTS 2
static struct {
   struct pipe_resource *buf;
   uint64_t mem, id, token;
} nvx_zp[NVX_ZP_SLOTS];
static struct pipe_screen *nvx_zp_screen;
static unsigned nvx_zp_w, nvx_zp_h, nvx_zp_next;
static int nvx_zp_failures;
static nvx_nvk_import_fn nvx_zp_import;
static nvx_nvk_release_fn nvx_zp_release;

static void
nvx_zp_drop(void)
{
   for (unsigned i = 0; i < NVX_ZP_SLOTS; i++) {
      if (nvx_zp[i].id && nvx_zp_release)
         nvx_zp_release(nvx_zp[i].mem, nvx_zp[i].id);
      if (nvx_zp[i].buf)
         pipe_resource_reference(&nvx_zp[i].buf, NULL);
      memset(&nvx_zp[i], 0, sizeof(nvx_zp[i]));
   }
   nvx_zp_screen = NULL;
   nvx_zp_w = nvx_zp_h = 0;
}

static bool
nvx_zink_present_gpu(struct pipe_screen *screen, struct pipe_context *ctx,
                     struct pipe_resource *res, HDC hDC)
{
   struct pipe_fence_handle *fence = NULL;
   struct pipe_box box;
   uint64_t mem = 0, offset = 1;
   unsigned slot;
   bool ok = false;

   if (nvx_zp_failures >= 8 || getenv("NVX_ZINK_READBACK_PRESENT"))
      return false;
   if (!screen || !ctx || !res || !hDC || !ctx->resource_copy_region ||
       !ctx->flush || !screen->fence_finish || res->target != PIPE_TEXTURE_2D ||
       (res->format != PIPE_FORMAT_B8G8R8A8_UNORM &&
        res->format != PIPE_FORMAT_B8G8R8X8_UNORM) ||
       res->nr_samples > 1 || !res->width0 || !res->height0 ||
       res->width0 > 4096 || res->height0 > 4096)
      return false;
   if (!nvx_zp_import) {
      HMODULE nvk = GetModuleHandleA("nvx_nvk.dll");
      if (nvk) {
         nvx_zp_import = (nvx_nvk_import_fn)GetProcAddress(nvk, "nvx_nvk_present_import");
         nvx_zp_release = (nvx_nvk_release_fn)GetProcAddress(nvk, "nvx_nvk_present_release");
      }
      if (!nvx_zp_import || !nvx_zp_release) {
         nvx_zp_failures = 8;
         nvx_present_trace("Zink GPU present: nvx_nvk.dll exports missing");
         return false;
      }
   }
   if (InterlockedCompareExchange(&nvx_present_busy, 1, 0) != 0)
      return false;
   if (nvx_zp_screen != screen || nvx_zp_w != res->width0 || nvx_zp_h != res->height0)
      nvx_zp_drop();
   slot = nvx_zp_next;
   if (!nvx_zp[slot].buf) {
      /* >= 2 MiB keeps the buffer out of Zink's slabs: a dedicated
       * VkDeviceMemory at offset 0 that the miniport can import whole. */
      unsigned bytes = res->width0 * 4u * res->height0;
      struct pipe_resource templ;
      if (bytes < (4u << 20))
         bytes = 4u << 20;
      memset(&templ, 0, sizeof(templ));
      templ.target = PIPE_BUFFER;
      templ.format = PIPE_FORMAT_R8_UNORM;
      templ.width0 = bytes;
      templ.height0 = templ.depth0 = templ.array_size = 1;
      templ.usage = PIPE_USAGE_STAGING;
      templ.bind = PIPE_BIND_LINEAR;
      nvx_zp[slot].buf = screen->resource_create(screen, &templ);
      if (!nvx_zp[slot].buf ||
          !nvx_zink_resource_vkmem(nvx_zp[slot].buf, &mem, &offset) || offset ||
          !nvx_zp_import(mem, &nvx_zp[slot].id, &nvx_zp[slot].token)) {
         char m[128];
         wsprintfA(m, "Zink GPU present: staging import failed buf=%p off=%lu",
                   (void *)nvx_zp[slot].buf, (unsigned long)offset);
         nvx_present_trace(m);
         if (nvx_zp[slot].buf)
            pipe_resource_reference(&nvx_zp[slot].buf, NULL);
         memset(&nvx_zp[slot], 0, sizeof(nvx_zp[slot]));
         nvx_zp_failures = 8;
         goto done;
      }
      nvx_zp[slot].mem = mem;
      nvx_zp_screen = screen;
      nvx_zp_w = res->width0;
      nvx_zp_h = res->height0;
      nvx_present_trace("Zink GPU present: staging buffer imported");
   } else if (!nvx_zink_resource_vkmem(nvx_zp[slot].buf, &mem, &offset) ||
              mem != nvx_zp[slot].mem || offset) {
      /* Zink replaced the backing memory: the import is stale. */
      nvx_zp_drop();
      goto done;
   }

   memset(&box, 0, sizeof(box));
   box.width = res->width0;
   box.height = res->height0;
   box.depth = 1;
   ctx->resource_copy_region(ctx, nvx_zp[slot].buf, 0, 0, 0, 0, res, 0, &box);
   ctx->flush(ctx, &fence, 0);
   /* The copy engine runs on another channel: the GR copy must be done. */
   if (fence) {
      ok = screen->fence_finish(screen, NULL, fence, OS_TIMEOUT_INFINITE);
      screen->fence_reference(screen, &fence, NULL);
   }
   if (ok)
      ok = nvx_wgl_present_gpu_buffer(hDC, nvx_zp[slot].id, nvx_zp[slot].token,
                                      res->width0 * 4u, res->width0,
                                      res->height0) != 0;
   if (ok) {
      nvx_zp_failures = 0;
      nvx_zp_next = (slot + 1) % NVX_ZP_SLOTS;
   } else if (++nvx_zp_failures == 8) {
      nvx_present_trace("Zink GPU present: disabled after repeated failures");
   }
done:
   InterlockedExchange(&nvx_present_busy, 0);
   return ok;
}

/* Surfaces shared between processes (WDDM: DWM and the windows it composes). Each side holds a linear GART buffer
 * registered with the miniport; textures are copied to and from it on the GPU, and the miniport's copy engine moves
 * data between two processes' buffers. No pixel is touched by the CPU. */
struct nvx_share {
   struct pipe_resource *buf;
   uint64_t mem, id, token;
   unsigned width, height;
};

__declspec(dllexport) void *WINAPI NvxWglShareCreate(unsigned width, unsigned height, uint64_t *id, uint64_t *token);
__declspec(dllexport) void WINAPI NvxWglShareDestroy(void *share);
__declspec(dllexport) int WINAPI NvxWglShareCopy(void *share, unsigned texture, unsigned level, int to_share);

__declspec(dllexport) void WINAPI
NvxWglShareDestroy(void *share)
{
   struct nvx_share *s = share;
   if (!s)
      return;
   if (s->id && nvx_zp_release)
      nvx_zp_release(s->mem, s->id);
   if (s->buf)
      pipe_resource_reference(&s->buf, NULL);
   FREE(s);
}

__declspec(dllexport) void *WINAPI
NvxWglShareCreate(unsigned width, unsigned height, uint64_t *id, uint64_t *token)
{
   struct pipe_screen *screen = stw_dev ? stw_dev->screen : NULL;
   struct pipe_resource templ;
   struct nvx_share *s;
   uint64_t offset = 1;
   HMODULE nvk = GetModuleHandleA("nvx_nvk.dll");

   if (!screen || !nvk || !width || !height || width > 8192 || height > 8192 || !id || !token)
      return NULL;
   if (!nvx_zp_import) {
      nvx_zp_import = (nvx_nvk_import_fn)GetProcAddress(nvk, "nvx_nvk_present_import");
      nvx_zp_release = (nvx_nvk_release_fn)GetProcAddress(nvk, "nvx_nvk_present_release");
   }
   if (!nvx_zp_import || !nvx_zp_release)
      return NULL;
   s = CALLOC_STRUCT(nvx_share);
   if (!s)
      return NULL;
   memset(&templ, 0, sizeof(templ));
   templ.target = PIPE_BUFFER;
   templ.format = PIPE_FORMAT_R8_UNORM;
   /* >= 2 MiB keeps the buffer out of Zink's slabs: a dedicated allocation the miniport can import whole. */
   templ.width0 = MAX2(width * 4u * height, 4u << 20);
   templ.height0 = templ.depth0 = templ.array_size = 1;
   templ.usage = PIPE_USAGE_STAGING;
   templ.bind = PIPE_BIND_LINEAR;
   s->buf = screen->resource_create(screen, &templ);
   if (!s->buf || !nvx_zink_resource_vkmem(s->buf, &s->mem, &offset) || offset ||
       !nvx_zp_import(s->mem, &s->id, &s->token)) {
      nvx_present_trace("shared surface: buffer create/import failed");
      s->id = 0;
      NvxWglShareDestroy(s);
      return NULL;
   }
   s->width = width;
   s->height = height;
   *id = s->id;
   *token = s->token;
   return s;
}

/* Needs the GL context that owns the texture to be current (the caller runs inside wined3d). */
__declspec(dllexport) int WINAPI
NvxWglShareCopy(void *share, unsigned texture, unsigned level, int to_share)
{
   struct nvx_share *s = share;
   struct stw_context *stw = stw_current_context();
   struct pipe_screen *screen = stw_dev ? stw_dev->screen : NULL;
   struct pipe_context *ctx = NULL;
   struct pipe_fence_handle *fence = NULL;
   struct pipe_box box;
   struct pipe_resource *res;
   int ok = 1;

   if (!s || !stw || !stw->st || !screen)
      return 0;
   res = st_nvx_texture_resource(stw->st, texture, &ctx);
   if (!res || level > res->last_level || util_format_get_blocksize(res->format) != 4 ||
       u_minify(res->width0, level) < s->width || u_minify(res->height0, level) < s->height || res->nr_samples > 1)
      return 0;
   memset(&box, 0, sizeof(box));
   box.width = s->width;
   box.height = s->height;
   box.depth = 1;
   if (to_share)
      ctx->resource_copy_region(ctx, s->buf, 0, 0, 0, 0, res, level, &box);
   else
      ctx->resource_copy_region(ctx, res, level, 0, 0, 0, s->buf, 0, &box);
   if (to_share) {
      /* Another process reads the buffer next: the copy must be done. */
      ctx->flush(ctx, &fence, 0);
      if (fence) {
         ok = screen->fence_finish(screen, NULL, fence, OS_TIMEOUT_INFINITE);
         screen->fence_reference(screen, &fence, NULL);
      }
   }
   return ok;
}

#endif /* NVX_ENABLE_ZINK */

static struct pipe_screen *
wgl_screen_create_by_name(HDC hDC, const char* driver, struct sw_winsys *winsys)
{
   struct pipe_screen* screen = NULL;

#ifdef GALLIUM_LLVMPIPE
   if (strcmp(driver, "llvmpipe") == 0) {
      screen = llvmpipe_create_screen(winsys);
      if (screen)
         use_llvmpipe = true;
   }
#endif
#ifdef GALLIUM_D3D12
   if (strcmp(driver, "d3d12") == 0) {
      screen = d3d12_wgl_create_screen(winsys, hDC);
      if (screen)
         use_d3d12 = true;
   }
#endif
#ifdef GALLIUM_ZINK
   if (strcmp(driver, "zink") == 0) {
      screen = zink_create_screen(winsys, NULL);
      if (screen)
         use_zink = true;
   }
#endif
#ifdef GALLIUM_SOFTPIPE
   if (strcmp(driver, "softpipe") == 0) {
      screen = softpipe_create_screen(winsys);
      if (screen)
         use_softpipe = true;
   }
#endif
#ifdef GALLIUM_NOUVEAU
   if (strcmp(driver, "nouveau") == 0) {
      nvx_wgl_set_hdc(hDC);
      screen = nvx_wgl_create_native_nouveau_screen();
      if (screen)
         use_nouveau = true;
   }
#endif

   return screen;
}

static struct pipe_screen *
wgl_screen_create(HDC hDC)
{
   nvx_wgl_set_hdc(hDC);

   struct sw_winsys *winsys;
   UNUSED bool sw_only = debug_get_bool_option("LIBGL_ALWAYS_SOFTWARE", false);

   winsys = gdi_create_sw_winsys(gdi_sw_acquire_hdc_by_value, gdi_sw_release_hdc_by_value);
   if (!winsys)
      return NULL;

   const char *const drivers[] = {
      debug_get_option("GALLIUM_DRIVER", ""),
      sw_only ? "" : "nouveau",
#ifdef GALLIUM_D3D12
      sw_only ? "" : "d3d12",
#endif
#ifdef GALLIUM_ZINK
      sw_only ? "" : "zink",
#endif
#if defined(GALLIUM_LLVMPIPE)
      "llvmpipe",
#endif
#if defined(GALLIUM_SOFTPIPE)
      "softpipe",
#endif
   };

   /* If the default driver screen creation fails, fall back to the next option in the
    * sorted list. Don't do this if GALLIUM_DRIVER is specified.
    */
   for (unsigned i = 0; i < ARRAY_SIZE(drivers); ++i) {
      struct pipe_screen* screen = wgl_screen_create_by_name(hDC, drivers[i], winsys);
      if (screen) {
         created_driver_name = drivers[i];
         if (strcmp(drivers[i], "nouveau") == 0)
            winsys->destroy(winsys);
         return screen;
      }
      if (i == 0 && drivers[i][0] != '\0')
         break;
   }

   winsys->destroy(winsys);
   return NULL;
}


static void
wgl_present(struct pipe_screen *screen,
            struct pipe_context *ctx,
            struct pipe_resource *res,
            HDC hDC)
{
   { static volatile LONG n; if (InterlockedIncrement(&n) <= 3) nvx_present_trace(use_nouveau ? "wgl_present: use_nouveau=1" : "wgl_present: use_nouveau=0"); }
   const bool composing = nvx_dwm_composing();
#ifdef NVX_ENABLE_ZINK
   if (!composing && use_nouveau && !memcmp(screen->get_name(screen), "zink", 4) &&
       nvx_zink_present_gpu(screen, ctx, res, hDC))
      return;
#endif
   if (!composing && use_nouveau && memcmp(screen->get_name(screen), "zink", 4) &&
       nvx_wgl_present_gpu(screen, ctx, res, hDC))
      return;

   /* This will fail if any interposing layer (trace, debug, etc) has
    * been introduced between the gallium frontends and the pipe driver.
    *
    * Ideally this would get replaced with a call to
    * pipe_screen::flush_frontbuffer().
    *
    * Failing that, it may be necessary for intervening layers to wrap
    * other structs such as this stw_winsys as well...
    */

#if defined(HAVE_SWRAST)
   struct sw_winsys *winsys = NULL;
   struct sw_displaytarget *dt = NULL;
#endif

#ifdef GALLIUM_LLVMPIPE
   if (use_llvmpipe) {
      winsys = llvmpipe_screen(screen)->winsys;
      dt = llvmpipe_resource(res)->dt;
      gdi_sw_display(winsys, dt, hDC);
      return;
   }
#endif

#ifdef GALLIUM_D3D12
   if (use_d3d12) {
      d3d12_wgl_present(screen, ctx, res, hDC);
      return;
   }
#endif

#ifdef GALLIUM_ZINK
   if (use_zink) {
      screen->flush_frontbuffer(screen, ctx, res, 0, 0, hDC, 0, NULL);
      return;
   }
#endif

#ifdef GALLIUM_SOFTPIPE
   if (use_softpipe) {
      winsys = softpipe_screen(screen)->winsys;
      dt = softpipe_resource(res)->dt;
      gdi_sw_display(winsys, dt, hDC);
      return;
   }
#endif
#if !defined(WIN9X)
   if (!use_nouveau && screen->flush_frontbuffer) {
      screen->flush_frontbuffer(screen, ctx, res, 0, 0, hDC, 0, NULL);
      return;
   }
#endif
   if (ctx && res && hDC && ctx->texture_map && ctx->texture_unmap) {
      struct pipe_box box;
      memset(&box, 0, sizeof(box));
      box.width = res->width0;
      box.height = res->height0;
      box.depth = 1;
      struct pipe_transfer *transfer = NULL;
      void *map = ctx->texture_map(ctx, res, 0, PIPE_MAP_READ, &box, &transfer);
      if (map && transfer) {
         BITMAPINFO bmi;
         memset(&bmi, 0, sizeof(bmi));
         bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
         bmi.bmiHeader.biWidth = transfer->stride ? (transfer->stride / 4) : res->width0;
         bmi.bmiHeader.biHeight = -(LONG)res->height0;
         bmi.bmiHeader.biPlanes = 1;
         bmi.bmiHeader.biBitCount = 32;
         bmi.bmiHeader.biCompression = BI_RGB;
         bmi.bmiHeader.biSizeImage = transfer->stride * res->height0;
         StretchDIBits(hDC, 0, 0, res->width0, res->height0,
                       0, 0, res->width0, res->height0,
                       map, &bmi, DIB_RGB_COLORS, SRCCOPY);
         ctx->texture_unmap(ctx, transfer);
      }
   }
}


#if WINVER >= 0xA00
static bool
wgl_get_adapter_luid(struct pipe_screen* screen,
   HDC hDC,
   LUID* adapter_luid)
{
   if (!stw_dev || !stw_dev->callbacks.pfnGetAdapterLuid)
      return false;

   stw_dev->callbacks.pfnGetAdapterLuid(hDC, adapter_luid);
   return true;
}
#endif


static struct stw_winsys_framebuffer *
wgl_create_framebuffer(struct pipe_screen *screen,
                       HWND hWnd,
                       int iPixelFormat)
{
#ifdef GALLIUM_D3D12
   if (use_d3d12)
      return d3d12_wgl_create_framebuffer(screen, hWnd, iPixelFormat);
#endif
   return NULL;
}

static const char *
wgl_get_name(void)
{
   return created_driver_name;
}


static const struct stw_winsys stw_winsys = {
   &wgl_screen_create,
   &wgl_present,
#if WINVER >= 0xA00
   &wgl_get_adapter_luid,
#else
   NULL, /* get_adapter_luid */
#endif
   NULL, /* shared_surface_open */
   NULL, /* shared_surface_close */
   NULL, /* compose */
   &wgl_create_framebuffer,
   &wgl_get_name,
};


EXTERN_C BOOL WINAPI
DllMain(HINSTANCE hinstDLL, DWORD fdwReason, LPVOID lpvReserved);


BOOL WINAPI
DllMain(HINSTANCE hinstDLL, DWORD fdwReason, LPVOID lpvReserved)
{
   switch (fdwReason) {
   case DLL_PROCESS_ATTACH:
      stw_init(&stw_winsys);
      stw_init_thread();
      break;

   case DLL_THREAD_ATTACH:
      stw_init_thread();
      break;

   case DLL_THREAD_DETACH:
      stw_cleanup_thread();
      break;

   case DLL_PROCESS_DETACH:
      if (lpvReserved == NULL) {
         // We're being unloaded from the process.
         stw_cleanup_thread();
         stw_cleanup();
      } else {
         // Process itself is terminating, and all threads and modules are
         // being detached.
         //
         // The order threads (including llvmpipe rasterizer threads) are
         // destroyed can not be relied up, so it's not safe to cleanup.
         //
         // However global destructors (e.g., LLVM's) will still be called, and
         // if Microsoft OPENGL32.DLL's DllMain is called after us, it will
         // still try to invoke DrvDeleteContext to destroys all outstanding,
         // so set stw_dev to NULL to return immediately if that happens.
         nvx_wgl_process_detach();
         stw_dev = NULL;
      }
      break;
   }
   return true;
}

BOOL WINAPI MesaScreenCreate(HDC hdc, struct pipe_screen **pScreen, DWORD flags);
BOOL WINAPI MesaPresent(struct pipe_screen *screen, struct pipe_context *ctx,
                        struct pipe_resource *res, HDC dc,
                        const RECT *pSrcRect, const RECT *pDstRect);
BOOL WINAPI MesaDimensions(struct pipe_screen *screen, struct pipe_context *ctx,
                           struct pipe_resource *res,
                           int *pWidth, int *pHeight, int *pBpp, int *pPitch);

BOOL WINAPI
MesaScreenCreate(HDC hdc, struct pipe_screen **pScreen, DWORD flags)
{
   (void)flags;
   if (hdc)
      nvx_wgl_set_hdc(hdc);
   struct pipe_screen *screen = stw_winsys.create_screen(hdc);
   if (!screen)
      return FALSE;
   if (pScreen)
      *pScreen = screen;
   return TRUE;
}

BOOL WINAPI
MesaPresent(struct pipe_screen *screen, struct pipe_context *ctx,
            struct pipe_resource *res, HDC dc,
            const RECT *pSrcRect, const RECT *pDstRect)
{
   if (!screen || !res || !dc)
      return FALSE;
#if defined(WIN9X)
   /* Prefer the CE/scanout GPU copy; the CPU readback below is ~3 MB per
    * frame at 1024x768 and is only a fallback. */
#ifdef NVX_ENABLE_ZINK
   if (use_nouveau && !pSrcRect && !pDstRect) {
      if (!memcmp(screen->get_name(screen), "zink", 4)) {
         if (nvx_zink_present_gpu(screen, ctx, res, dc))
            return TRUE;
      } else if (nvx_wgl_present_gpu(screen, ctx, res, dc)) {
         return TRUE;
      }
   }
#else
   if (use_nouveau && !pSrcRect && !pDstRect && nvx_wgl_present_gpu(screen, ctx, res, dc))
      return TRUE;
#endif
   if (ctx && ctx->texture_map && ctx->texture_unmap) {
      struct pipe_box box;
      struct pipe_transfer *transfer = NULL;
      struct pipe_resource *resource = res;
      RECT src, dst, clipped, bounds;
      BITMAPINFO bmi;
      void *map;
      const void *pixels;
      BYTE *packed = NULL;
      unsigned width = resource->width0, height = resource->height0;
      unsigned row_bytes;
      int64_t src_width, src_height, dst_width, dst_height;
      int result;

      if (!width || !height || width > 8192 || height > 8192 ||
          width > 0xffffffffU / 4U)
         return FALSE;
      SetRect(&bounds, 0, 0, width, height);
      src = pSrcRect ? *pSrcRect : bounds;
      if (pDstRect) {
         dst = *pDstRect;
      } else {
         HWND hwnd = WindowFromDC(dc);
         if (!hwnd || !GetClientRect(hwnd, &dst)) {
            if (GetClipBox(dc, &dst) == ERROR)
               return FALSE;
         }
      }
      src_width = (int64_t)src.right - src.left;
      src_height = (int64_t)src.bottom - src.top;
      dst_width = (int64_t)dst.right - dst.left;
      dst_height = (int64_t)dst.bottom - dst.top;
      if (src_width <= 0 || src_height <= 0 ||
          dst_width <= 0 || dst_height <= 0)
         return FALSE;
      clipped = src;
      if (clipped.left < bounds.left) clipped.left = bounds.left;
      if (clipped.top < bounds.top) clipped.top = bounds.top;
      if (clipped.right > bounds.right) clipped.right = bounds.right;
      if (clipped.bottom > bounds.bottom) clipped.bottom = bounds.bottom;
      if (clipped.right <= clipped.left || clipped.bottom <= clipped.top)
         return TRUE;
      dst.left += (LONG)(((int64_t)(clipped.left - src.left) * dst_width) /
                         src_width);
      dst.top += (LONG)(((int64_t)(clipped.top - src.top) * dst_height) /
                        src_height);
      dst.right = dst.left + (LONG)(((int64_t)(clipped.right - src.left) *
                                     dst_width) / src_width) -
                                (LONG)(((int64_t)(clipped.left - src.left) *
                                        dst_width) / src_width);
      dst.bottom = dst.top + (LONG)(((int64_t)(clipped.bottom - src.top) *
                                     dst_height) / src_height) -
                                 (LONG)(((int64_t)(clipped.top - src.top) *
                                         dst_height) / src_height);
      if (dst.right <= dst.left || dst.bottom <= dst.top)
         return TRUE;

      memset(&box, 0, sizeof(box));
      box.width = width;
      box.height = height;
      box.depth = 1;
      map = ctx->texture_map(ctx, resource, 0, PIPE_MAP_READ, &box,
                             &transfer);
      if (!map || !transfer) {
         if (transfer)
            ctx->texture_unmap(ctx, transfer);
         return FALSE;
      }
      row_bytes = width * 4U;
      if (transfer->stride < row_bytes) {
         ctx->texture_unmap(ctx, transfer);
         return FALSE;
      }
      pixels = map;
      if (transfer->stride != row_bytes) {
         SIZE_T image_bytes = (SIZE_T)row_bytes * height;
         unsigned y;
         packed = HeapAlloc(GetProcessHeap(), 0, image_bytes);
         if (!packed) {
            ctx->texture_unmap(ctx, transfer);
            return FALSE;
         }
         for (y = 0; y < height; y++)
            memcpy(packed + (SIZE_T)y * row_bytes,
                   (const BYTE *)map + (SIZE_T)y * transfer->stride,
                   row_bytes);
         pixels = packed;
      }
      memset(&bmi, 0, sizeof(bmi));
      bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
      bmi.bmiHeader.biWidth = width;
      bmi.bmiHeader.biHeight = -(LONG)height;
      bmi.bmiHeader.biPlanes = 1;
      bmi.bmiHeader.biBitCount = 32;
      bmi.bmiHeader.biCompression = BI_RGB;
      bmi.bmiHeader.biSizeImage = row_bytes * height;
      result = StretchDIBits(dc, dst.left, dst.top,
                             dst.right - dst.left, dst.bottom - dst.top,
                             clipped.left, clipped.top,
                             clipped.right - clipped.left,
                             clipped.bottom - clipped.top, pixels, &bmi,
                             DIB_RGB_COLORS, SRCCOPY);
      if (packed)
         HeapFree(GetProcessHeap(), 0, packed);
      ctx->texture_unmap(ctx, transfer);
      return result != GDI_ERROR && result != 0;
   }
   return FALSE;
#else
   /* Nine uses XRGB present buffers; propagate the actual GPU-copy status. */
   if (use_nouveau && memcmp(screen->get_name(screen), "zink", 4))
      return nvx_wgl_present_gpu(screen, ctx, res, dc);
   stw_winsys.present(screen, ctx, res, dc);
   return TRUE;
#endif
}

BOOL WINAPI
MesaDimensions(struct pipe_screen *screen, struct pipe_context *ctx,
               struct pipe_resource *res,
               int *pWidth, int *pHeight, int *pBpp, int *pPitch)
{
   (void)screen;
   (void)ctx;
   if (!res)
      return FALSE;
   if (pWidth)
      *pWidth = res->width0;
   if (pHeight)
      *pHeight = res->height0;
   if (pBpp)
      *pBpp = 32;
   if (pPitch)
      *pPitch = res->width0 * 4;
   return TRUE;
}
