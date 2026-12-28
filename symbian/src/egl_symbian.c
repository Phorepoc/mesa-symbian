/* Copyright (C) 2014 Adrián Arroyo Calle <adrian.arroyocalle@gmail.com> (Mesa's Haiku EGL driver, egl_haiku.cpp)
 * Copyright The Phorepoc Authors
 * SPDX-License-Identifier: MIT */

/* egl_symbian.c -- OURS (G2/G4): Mesa's EGL driver for Symbian, a C port of the Haiku driver
 * (src/egl/drivers/haiku/egl_haiku.cpp, Copyright (C) 2014 Adrián Arroyo Calle, MIT) onto sym_frontend.c +
 * sym_winsys.c. A window surface is an RWindow* (EGLNativeWindowType). The pipe screen is the Mali-400 through
 * Mesa's lima driver over our kernel driver (drm_symbian.c) when the kernel has one, else softpipe
 * (SYMGL_SOFTPIPE=1 in the environment forces softpipe). Built with _EGL_NATIVE_PLATFORM=_EGL_PLATFORM_HAIKU:
 * Mesa's EGL core treats that platform's native windows as opaque pointers passed straight to the driver -- exactly
 * the Symbian semantics (no Symbian enum in egldisplay.h; the name only shows in EGL_PLATFORM debug output).
 * Contexts: OpenGL ES 1.x (API_OPENGLES) and 2.x (API_OPENGLES2). */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "eglconfig.h"
#include "eglcontext.h"
#include "eglcurrent.h"
#include "egldisplay.h"
#include "egldriver.h"
#include "egllog.h"
#include "eglsurface.h"
#include "eglsync.h"
#include "egltypedefs.h"
#include "c11/threads.h"
#include "util/os_time.h"
#include <time.h>

#include "pipe/p_context.h"
#include "pipe/p_defines.h"
#include "pipe/p_screen.h"
#include "state_tracker/st_context.h"
#include "util/u_atomic.h"
#include "main/glthread.h"

#include "sym_winsys.h"
#include "symgl_native.h"
#include "xf86drm.h"
#include "target-helpers/inline_sw_helper.h"

#ifdef GALLIUM_LIMA
struct renderonly;
struct pipe_screen *lima_screen_create(int fd, const struct pipe_screen_config *config, struct renderonly *ro);
#endif

#ifdef GALLIUM_SVGA
#include "svga/svga_public.h"
#include "svga/drm/svga_drm_public.h"
#include "svga/svga_resource_texture.h"
extern uint32_t sym_vmw_surface_id(struct svga_winsys_surface *s);
extern void sym_vmw_display_size(unsigned *w, unsigned *h);
extern int sym_vmw_scanout_present(uint32_t sid, unsigned w, unsigned h);
extern void sym_vmw_scanout_end(void);
#include "cso_cache/cso_context.h"
#include "util/simple_mtx.h"
#include "util/u_draw_quad.h"
#include "util/u_inlines.h"
#include "util/u_sampler.h"
#include "util/u_simple_shaders.h"
#endif

_EGL_DRIVER_STANDARD_TYPECASTS(sym_egl)

struct sym_egl_display {
   int ref_count;
   struct sym_display *disp;
   int fd;                      /* the Mali, -1 = softpipe */
   int vmw_fd;                  /* the VMware SVGA3D device (drm_symbian_vmw.c), -1 = none. The window path is the softpipe one (fd < 0): the frame is
                                   read back from the GPU and copied into the window */
};

struct sym_egl_config {
   _EGLConfig base;
};

struct sym_egl_context {
   _EGLContext base;
   struct st_context *st;
};

struct sym_egl_surface {
   _EGLSurface base;
   struct sym_buffer *fb;
   int range;                   /* G6b: cache-sync registry slot of a pixmap surface, -1 = none */
   /* svga: an RSgImage pixmap surface is a render target of the GPU kept in step with the image's memory (sym_pixmap_*) */
   void *sg_base;
   unsigned sg_stride, sg_width, sg_height, sg_bpp;
   int gpu_pixmap, upload_pending;
};

static void sym_range_remove(int idx);

static void
update_size(struct sym_buffer *buffer)
{
   unsigned w, h;
   if (!buffer->native_window || !symgl_window_size(buffer->native_window, &w, &h))
      return;
   if (buffer->new_width != w || buffer->new_height != h) {
      buffer->new_width = w;
      buffer->new_height = h;
      p_atomic_inc(&buffer->base.stamp);
   }
}

static struct st_visual
visual_for(const _EGLConfig *conf)
{
   struct st_visual v;
   sym_get_st_visual(&v, conf && conf->AlphaSize > 0, !conf || conf->DepthSize > 0 || conf->StencilSize > 0);
   if (conf && conf->RedSize == 5)
      v.color_format = PIPE_FORMAT_B5G6R5_UNORM;
   return v;
}

static _EGLSurface *
sym_create_window_surface(_EGLDisplay *disp, _EGLConfig *conf, void *native_window, const EGLint *attrib_list)
{
   struct sym_egl_display *dpy = sym_egl_display(disp);
   unsigned w, h;
   if (!native_window || !symgl_window_size(native_window, &w, &h)) {
      _eglError(EGL_BAD_NATIVE_WINDOW, "eglCreateWindowSurface");
      return NULL;
   }
   struct sym_egl_surface *surf = calloc(1, sizeof(*surf));
   if (!surf)
      return NULL;
   surf->range = -1;
   if (!_eglInitSurface(&surf->base, disp, EGL_WINDOW_BIT, conf, attrib_list, native_window)) {
      free(surf);
      return NULL;
   }
   struct st_visual visual = visual_for(conf);
   surf->fb = sym_create_st_framebuffer(dpy->disp, &visual, native_window, dpy->fd);
   if (!surf->fb) {
      free(surf);
      return NULL;
   }
   surf->base.Width = w;
   surf->base.Height = h;
   update_size(surf->fb);
   return &surf->base;
}

static _EGLSurface *sym_create_sgimage_surface(_EGLDisplay *disp, _EGLConfig *conf, void *rsgimage,
                                               const EGLint *attrib_list);

/* EGLNativePixmapType = RSgImage* (EGL_SYMBIAN_PIXMAP_TYPE_RSGIMAGE / EGL_NOK_pixmap_type_rsgimage); see G6b below */
static _EGLSurface *
sym_create_pixmap_surface(_EGLDisplay *disp, _EGLConfig *conf, void *native_pixmap, const EGLint *attrib_list)
{
   return sym_create_sgimage_surface(disp, conf, native_pixmap, attrib_list);
}

static _EGLSurface *
sym_create_pbuffer_surface(_EGLDisplay *disp, _EGLConfig *conf, const EGLint *attrib_list)
{
   struct sym_egl_display *dpy = sym_egl_display(disp);
   struct sym_egl_surface *surf = calloc(1, sizeof(*surf));
   if (!surf)
      return NULL;
   surf->range = -1;
   if (!_eglInitSurface(&surf->base, disp, EGL_PBUFFER_BIT, conf, attrib_list, NULL)) {
      free(surf);
      return NULL;
   }
   struct st_visual visual = visual_for(conf);
   surf->fb = sym_create_st_framebuffer(dpy->disp, &visual, NULL, dpy->fd);
   if (!surf->fb) {
      free(surf);
      return NULL;
   }
   surf->fb->new_width = surf->base.Width;
   surf->fb->new_height = surf->base.Height;
   p_atomic_inc(&surf->fb->base.stamp);
   return &surf->base;
}

/* ---- RSgImage pixmap surfaces on the svga renderer ----------------------------------------------------------------------------
 * The svga driver draws in GPU memory it owns and has no display target over foreign memory, so a pixmap surface is a render target
 * of its own and EGL's native-rendering rules keep it in step with the image: what the CPU wrote reaches the GPU at eglWaitNative
 * (and when the surface is first made current), what the GPU drew reaches the image at eglWaitClient, eglSwapBuffers (a no-op for a
 * pixmap otherwise) and when the context lets go of the surface. */
static void
sym_pixmap_upload(struct sym_egl_surface *surf, struct pipe_context *pipe)
{
   struct pipe_resource *res = surf->fb->pixmap_res;
   if (!res || !surf->gpu_pixmap)
      return;
   struct pipe_box box;
   u_box_2d(0, 0, surf->sg_width, surf->sg_height, &box);
   pipe->texture_subdata(pipe, res, 0, PIPE_MAP_WRITE, &box, surf->sg_base, surf->sg_stride, 0);
   surf->upload_pending = 0;}

static void
sym_pixmap_download(struct sym_egl_surface *surf, struct st_context *st)
{
   struct pipe_resource *res = surf->fb->pixmap_res;
   if (!res || !surf->gpu_pixmap || !st)
      return;
   struct pipe_context *pipe = st->pipe;
   _mesa_glthread_finish(st->ctx);
   st_context_flush(st, ST_FLUSH_FRONT, NULL, NULL, NULL);
   struct pipe_transfer *t = NULL;
   const uint8_t *map = pipe_texture_map(pipe, res, 0, 0, PIPE_MAP_READ, 0, 0, surf->sg_width, surf->sg_height, &t);
   if (!map)
      return;
   const unsigned row = surf->sg_width * surf->sg_bpp;
   for (unsigned y = 0; y < surf->sg_height; y++)
      memcpy((uint8_t *)surf->sg_base + (size_t)y * surf->sg_stride, map + (size_t)y * t->stride, row);
   pipe_texture_unmap(pipe, t);
}

static EGLBoolean
sym_destroy_surface(_EGLDisplay *disp, _EGLSurface *s)
{
   (void)disp;
   if (_eglPutSurface(s)) {
      struct sym_egl_surface *surf = sym_egl_surface(s);
      sym_range_remove(surf->range);
#ifdef GALLIUM_SVGA
      if (surf->fb->scanout_on)
         sym_vmw_scanout_end();   /* (the render target is going away: the framebuffer is the display again) */
#endif
      sym_destroy_st_framebuffer(surf->fb);
      free(surf);
   }
   return EGL_TRUE;
}

/* eglQuerySurface(EGL_WIDTH/HEIGHT) of a window = the window's size NOW (EGL 1.4 3.5.6; the 2010 EGL did the same). The
   size was fixed at eglCreateWindowSurface, but an app that creates its window surface while the screen is still in
   portrait (360x640) and then has wserv rotate the screen mode (a landscape-only app: window 640x360) kept seeing the
   portrait size and drew a portrait layout (glViewport(0,0,360,640)) into the landscape surface: a shifted, flipped
   quarter of its frame. */
static EGLBoolean
sym_query_surface(_EGLDisplay *disp, _EGLSurface *s, EGLint attribute, EGLint *value)
{
   if (s->Type == EGL_WINDOW_BIT && (attribute == EGL_WIDTH || attribute == EGL_HEIGHT)) {
      struct sym_egl_surface *surf = sym_egl_surface(s);
      update_size(surf->fb);
      if ((unsigned)s->Width != surf->fb->new_width || (unsigned)s->Height != surf->fb->new_height) {
         char msg[96];
         snprintf(msg, sizeof(msg), "[symgl] window surface size %dx%d -> %ux%u", s->Width, s->Height,
                  surf->fb->new_width, surf->fb->new_height);
         symgl_log(msg);
         s->Width = surf->fb->new_width;
         s->Height = surf->fb->new_height;
      }
   }
   return _eglQuerySurface(disp, s, attribute, value);
}

extern unsigned sym_vmw_prof_cbs, sym_vmw_prof_us, sym_vmw_prof_bytes, sym_vmw_prof_ioctls, sym_vmw_prof_ioctl_us, sym_vmw_prof_objs, sym_vmw_prof_obj_us;

#ifdef GALLIUM_SVGA
/* S6b: a full-screen window in a rotated screen mode (wsini.txt: a landscape application on the portrait display). The window
 * server turns what the application draws onto the display in software (the screen driver's DeOrientate); a screen target
 * cannot rotate, so the GPU does it: the finished frame is drawn, turned the window server's way, into a surface of the
 * display's own size, and that surface is the screen target. The pass has a pipe context of its own on the same screen, so
 * the application's GL state is never touched; the frame it samples is complete (the swap waited for its fence), and the pass
 * waits for its own before the screen target shows it. One per process (the display is one). */
static struct {
   simple_mtx_t lock;
   struct pipe_context *pipe;
   struct cso_context *cso;
   void *vs, *fs;
   struct pipe_resource *target;   /* the display's size, shown as the screen target */
   int failed;                     /* the pass could not be set up: rotated windows go through the window server */
} sym_rot = { SIMPLE_MTX_INITIALIZER };

/* the frame in src, turned by degrees (90 / 180 / 270, the screen mode's rotation) into a dw x dh surface; NULL = not possible */
static struct pipe_resource *
sym_rotate_for_scanout(struct pipe_screen *screen, struct pipe_resource *src, unsigned dw, unsigned dh, int degrees)
{
   simple_mtx_lock(&sym_rot.lock);
   struct pipe_resource *out = NULL;
   struct pipe_sampler_view *view = NULL;
   if (sym_rot.failed)
      goto done;
   if (!sym_rot.pipe) {
      static const enum tgsi_semantic names[] = { TGSI_SEMANTIC_POSITION, TGSI_SEMANTIC_GENERIC };
      static const unsigned indexes[] = { 0, 0 };
      sym_rot.pipe = screen->context_create(screen, NULL, 0);
      if (sym_rot.pipe)
         sym_rot.cso = cso_create_context(sym_rot.pipe, 0);
      if (sym_rot.cso) {
         sym_rot.vs = util_make_vertex_passthrough_shader(sym_rot.pipe, 2, names, indexes, false);
         sym_rot.fs = util_make_fragment_tex_shader(sym_rot.pipe, TGSI_TEXTURE_2D, TGSI_RETURN_TYPE_FLOAT, TGSI_RETURN_TYPE_FLOAT,
                                                    false, false);
      }
      if (!sym_rot.vs || !sym_rot.fs) {
         symgl_log("[symgl] scan-out: no rotation pass (context or shaders); a rotated screen mode goes through the window server");
         sym_rot.failed = 1;
         goto done;
      }
   }
   if (!sym_rot.target || sym_rot.target->width0 != dw || sym_rot.target->height0 != dh || sym_rot.target->format != src->format) {
      pipe_resource_reference(&sym_rot.target, NULL);
      struct pipe_resource t;
      memset(&t, 0, sizeof(t));
      t.target = PIPE_TEXTURE_2D;
      t.format = src->format;
      t.width0 = dw;
      t.height0 = dh;
      t.depth0 = 1;
      t.array_size = 1;
      t.bind = PIPE_BIND_RENDER_TARGET | PIPE_BIND_DISPLAY_TARGET | PIPE_BIND_SCANOUT;
      sym_rot.target = screen->resource_create(screen, &t);
      if (!sym_rot.target)
         goto done;
   }
   struct pipe_context *pipe = sym_rot.pipe;
   struct cso_context *cso = sym_rot.cso;

   struct pipe_framebuffer_state fb;
   memset(&fb, 0, sizeof(fb));
   fb.width = dw;
   fb.height = dh;
   fb.nr_cbufs = 1;
   fb.cbufs[0].format = sym_rot.target->format;
   fb.cbufs[0].texture = sym_rot.target;
   cso_set_framebuffer(cso, &fb);
   struct pipe_blend_state blend;
   memset(&blend, 0, sizeof(blend));
   blend.rt[0].colormask = PIPE_MASK_RGBA;
   cso_set_blend(cso, &blend);
   struct pipe_depth_stencil_alpha_state dsa;
   memset(&dsa, 0, sizeof(dsa));
   cso_set_depth_stencil_alpha(cso, &dsa);
   struct pipe_rasterizer_state rs;
   memset(&rs, 0, sizeof(rs));
   rs.half_pixel_center = 1;
   rs.bottom_edge_rule = 1;
   rs.depth_clip_near = 1;
   rs.depth_clip_far = 1;
   cso_set_rasterizer(cso, &rs);
   struct pipe_viewport_state vp;
   memset(&vp, 0, sizeof(vp));
   vp.scale[0] = 0.5f * dw;
   vp.scale[1] = 0.5f * dh;
   vp.scale[2] = 1.0f;
   vp.translate[0] = 0.5f * dw;
   vp.translate[1] = 0.5f * dh;
   vp.swizzle_x = PIPE_VIEWPORT_SWIZZLE_POSITIVE_X;
   vp.swizzle_y = PIPE_VIEWPORT_SWIZZLE_POSITIVE_Y;
   vp.swizzle_z = PIPE_VIEWPORT_SWIZZLE_POSITIVE_Z;
   vp.swizzle_w = PIPE_VIEWPORT_SWIZZLE_POSITIVE_W;
   cso_set_viewport(cso, &vp);
   cso_set_sample_mask(cso, ~0u);
   struct pipe_sampler_state ss;
   memset(&ss, 0, sizeof(ss));
   ss.wrap_s = ss.wrap_t = ss.wrap_r = PIPE_TEX_WRAP_CLAMP_TO_EDGE;
   ss.min_img_filter = ss.mag_img_filter = PIPE_TEX_FILTER_NEAREST;   /* (a quarter turn maps texel to pixel one to one; a 2x screen doubles every pixel, as the kernel does) */
   ss.min_mip_filter = PIPE_TEX_MIPFILTER_NONE;
   const struct pipe_sampler_state *samplers[] = { &ss };
   cso_set_samplers(cso, MESA_SHADER_FRAGMENT, 1, samplers);
   struct pipe_sampler_view tmpl;
   u_sampler_view_default_template(&tmpl, src, src->format);
   view = pipe->create_sampler_view(pipe, src, &tmpl);
   if (!view)
      goto done;
   pipe->set_sampler_views(pipe, MESA_SHADER_FRAGMENT, 0, 1, 0, &view);
   cso_set_vertex_shader_handle(cso, sym_rot.vs);
   cso_set_fragment_shader_handle(cso, sym_rot.fs);

   /* the display's corners (top left, top right, bottom left, bottom right; row 0 is the top in both surfaces) and the point of
      the frame each shows. 90: the window server puts the frame's (x, y) at the display's (width - 1 - y, x), so the display's
      (X, Y) shows the frame's (Y, width - 1 - X): u = Y, v = 1 - X in [0, 1] coordinates. 270 is the opposite turn, 180 both
      axes. */
   static const float uv0[8] = { 0, 0,  1, 0,  0, 1,  1, 1 };   /* (no turn: a scaled copy, the window is smaller than the display) */
   static const float uv90[8] = { 0, 1,  0, 0,  1, 1,  1, 0 };
   static const float uv180[8] = { 1, 1,  0, 1,  1, 0,  0, 0 };
   static const float uv270[8] = { 1, 0,  1, 1,  0, 0,  0, 1 };
   static const float xy[8] = { -1, -1,  1, -1,  -1, 1,  1, 1 };
   const float *uv = degrees == 90 ? uv90 : degrees == 180 ? uv180 : degrees == 270 ? uv270 : uv0;
   float verts[4][8];
   for (unsigned i = 0; i < 4; i++) {
      verts[i][0] = xy[2 * i];
      verts[i][1] = xy[2 * i + 1];
      verts[i][2] = 0.0f;
      verts[i][3] = 1.0f;
      verts[i][4] = uv[2 * i];
      verts[i][5] = uv[2 * i + 1];
      verts[i][6] = 0.0f;
      verts[i][7] = 0.0f;
   }
   struct cso_velems_state ve;
   memset(&ve, 0, sizeof(ve));
   ve.count = 2;
   for (unsigned i = 0; i < 2; i++) {
      ve.velems[i].src_format = PIPE_FORMAT_R32G32B32A32_FLOAT;
      ve.velems[i].src_offset = i * 16;
      ve.velems[i].src_stride = sizeof(verts[0]);
   }
   util_draw_user_vertices(cso, &ve, verts, MESA_PRIM_TRIANGLE_STRIP, 4);
   pipe->set_sampler_views(pipe, MESA_SHADER_FRAGMENT, 0, 0, 1, NULL);
   struct pipe_fence_handle *fence = NULL;
   pipe->flush(pipe, &fence, 0);
   if (fence) {
      screen->fence_finish(screen, NULL, fence, OS_TIMEOUT_INFINITE);
      screen->fence_reference(screen, &fence, NULL);
   }
   out = sym_rot.target;
done:
   pipe_sampler_view_reference(&view, NULL);
   simple_mtx_unlock(&sym_rot.lock);
   return out;
}

/* S6: a full-screen GL window on the svga renderer bypasses the window server: its render target is the VM's screen target and a swap is one
 * UPDATE_GB_SCREENTARGET (drm_symbian_vmw.c). The kernel's display driver takes the screen target down again as soon as the window server
 * draws anything (a note, a pointer, another window on top, the window leaving full-screen); the frame after that goes through the window
 * server, and a new attempt waits 1.5 s. true = this frame is on screen. */
static bool
sym_try_scanout(struct sym_egl_display *dpy, struct sym_buffer *buffer)
{
   if (dpy->vmw_fd < 0 || buffer->surf_ok || !buffer->native_window)
      return false;
   struct pipe_resource *back = buffer->textures[ST_ATTACHMENT_BACK_LEFT];
   if (!back || !(back->bind & PIPE_BIND_SCANOUT))
      return false;
   const unsigned now = symgl_now_us();
   if (buffer->scanout_off_until && (int)(now - buffer->scanout_off_until) < 0)
      return false;
   unsigned dw, dh;
   sym_vmw_display_size(&dw, &dh);
   if (!dw || !dh)
      return false;
   if (!buffer->scanout_on || buffer->fs_check-- <= 0) {   /* (window server round trips: before every new attempt, then now and then; the display driver notices anything that matters at once) */
      buffer->rotation = symgl_window_display_rotation(buffer->native_window);
      const int quarter = buffer->rotation == 90 || buffer->rotation == 270;   /* (the window is the display's size turned) */
      buffer->fullscreen = symgl_window_fullscreen(buffer->native_window, quarter ? dh : dw, quarter ? dw : dh);
      buffer->fs_check = 120;
   }
   if (!buffer->fullscreen) {
      if (buffer->scanout_on) {
         sym_vmw_scanout_end();
         buffer->scanout_on = 0;
      }
      return false;
   }
   struct pipe_resource *shown = back;
   if (buffer->rotation || buffer->fullscreen > 1) {   /* (a turned screen, and/or a doubled one: the window is a quarter of the display) */
      shown = sym_rotate_for_scanout(dpy->disp->fscreen->screen, back, dw, dh, buffer->rotation);
      if (!shown)
         return false;
   }
   const int r = sym_vmw_scanout_present(sym_vmw_surface_id(svga_texture(shown)->handle), shown->width0, shown->height0);
   if (r != 0) {
      if (buffer->scanout_on)
         symgl_log("[symgl] scan-out: handed back to the window server");
      buffer->scanout_on = 0;
      /* a screen target that did not last 10 s doubles the wait before the next attempt (1.5 s, 3 s ... 24 s): a window server that keeps
         drawing (an animation over the game, a resize) must not make the display flip between the two paths */
      if (buffer->scanout_since && (int)(now - buffer->scanout_since) < 10000000)
         buffer->scanout_backoff = buffer->scanout_backoff < 24000000u ? buffer->scanout_backoff * 2 : buffer->scanout_backoff;
      else
         buffer->scanout_backoff = 1500000u;
      buffer->scanout_since = 0;
      buffer->scanout_off_until = now + buffer->scanout_backoff;
      buffer->fs_check = 0;
      return false;
   }
   if (!buffer->scanout_on) {
      char msg[168];
      snprintf(msg, sizeof(msg), "[symgl] scan-out: this window is the display%s (GPU screen target, no window server)%s",
               buffer->fullscreen > 1 ? (buffer->fullscreen == 2 ? ", scaled 2x" : ", scaled up") : "",
               buffer->rotation == 90 ? ", turned 90" : buffer->rotation == 180 ? ", turned 180" :
               buffer->rotation == 270 ? ", turned 270" : "");
      symgl_log(msg);
      buffer->scanout_since = now ? now : 1;
      if (!buffer->scanout_backoff)
         buffer->scanout_backoff = 1500000u;
   }
   buffer->scanout_on = 1;
   return true;
}
#else
static bool
sym_try_scanout(struct sym_egl_display *dpy, struct sym_buffer *buffer)
{
   (void)dpy; (void)buffer;
   return false;
}
#endif

/* S5: the frame profile, one log line per 120 swaps: where the microseconds go (summed over the 120 frames, then per frame) */
static void
sym_prof_frame(unsigned pe, unsigned p0, unsigned p1, unsigned p2, unsigned p3, unsigned px)
{
   static unsigned n, flush, fence, present, first, cbs, cbus, cbbytes, pre, post, inswap;
   static unsigned last_log;
   if (!n) first = pe;
   pre += SYM_DUS(pe, p0);
   post += SYM_DUS(p3, px);
   inswap += SYM_DUS(pe, px);
   flush += SYM_DUS(p0, p1);
   fence += SYM_DUS(p1, p2);
   present += SYM_DUS(p2, p3);
   if (++n < 600)
      return;
   char msg[420];
   const unsigned wall = SYM_DUS(first, px);
   cbs = sym_vmw_prof_cbs; cbus = sym_vmw_prof_us; cbbytes = sym_vmw_prof_bytes;
   snprintf(msg, sizeof(msg), "[symgl] prof/frame us: pre %u flush %u fence %u present %u (map %u copy %u unmap %u | clean %u show %u acquire %u invalidate %u) post %u = swap %u, outside swap %u",
            pre / n, flush / n, fence / n, present / n, sym_prof.map / n, sym_prof.blit / n, sym_prof.unmap / n,
            sym_prof.sync1 / n, sym_prof.show / n, sym_prof.acquire / n, sym_prof.sync2 / n, post / n, inswap / n, (wall - inswap) / n);
   symgl_log(msg);
   snprintf(msg, sizeof(msg), "[symgl] prof/frame2: command buffers %u in %u us, ioctls %u in %u us (objects %u in %u us); 600 swaps in %u ms = %u fps",
            cbs / n, cbus / n, sym_vmw_prof_ioctls / n, sym_vmw_prof_ioctl_us / n, sym_vmw_prof_objs / n, sym_vmw_prof_obj_us / n, wall / 1000, wall ? 600000000u / wall : 0);
   symgl_log(msg);
   last_log = p3;
   n = flush = fence = present = pre = post = inswap = 0;
   memset(&sym_prof, 0, sizeof(sym_prof));
   sym_vmw_prof_cbs = sym_vmw_prof_us = sym_vmw_prof_bytes = sym_vmw_prof_ioctls = sym_vmw_prof_ioctl_us = sym_vmw_prof_objs = sym_vmw_prof_obj_us = 0;
}

static EGLBoolean
sym_swap_buffers(_EGLDisplay *disp, _EGLSurface *s)
{
   struct sym_egl_display *dpy = sym_egl_display(disp);
   struct sym_egl_surface *surf = sym_egl_surface(s);
   struct sym_egl_context *ctx = sym_egl_context(s->CurrentContext);
   if (!ctx)
      return EGL_FALSE;

   struct st_context *st = ctx->st;
   struct pipe_screen *screen = dpy->disp->fscreen->screen;
   struct sym_buffer *buffer = surf->fb;

   if (s->Type != EGL_WINDOW_BIT) {      /* pixmap / pbuffer: eglSwapBuffers is a no-op (EGL 1.4 3.9.1) */
      if (surf->gpu_pixmap)
         sym_pixmap_download(surf, st);   /* (the image is what other code sees: it costs nothing to bring it up to date early) */
      st_context_invalidate_state(st, ST_INVALIDATE_FB_STATE);
      return EGL_TRUE;
   }
   const unsigned pe = symgl_now_us();
   _mesa_glthread_finish(st->ctx);
   /* the frame is complete in its buffer before the compositor gets it: flush, then wait for the GPU */
   struct pipe_fence_handle *fence = NULL;
   const unsigned p0 = symgl_now_us();
   st_context_flush(st, ST_FLUSH_FRONT, &fence, NULL, NULL);
   const unsigned p1 = symgl_now_us();
   if (fence) {
      screen->fence_finish(screen, NULL, fence, OS_TIMEOUT_INFINITE);
      screen->fence_reference(screen, &fence, NULL);
   }
   const unsigned p2 = symgl_now_us();
   buffer->preserve = s->SwapBehavior == EGL_BUFFER_PRESERVED;
   if (!sym_try_scanout(dpy, buffer))
      sym_present_st_framebuffer(buffer, st->pipe);
   const unsigned p3 = symgl_now_us();
   update_size(buffer);
   st_context_invalidate_state(st, ST_INVALIDATE_FB_STATE);
   sym_prof_frame(pe, p0, p1, p2, p3, symgl_now_us());
   return EGL_TRUE;
}

static EGLBoolean
sym_add_config(_EGLDisplay *disp, EGLint id, EGLint alpha, EGLint rgb565)
{
   struct sym_egl_config *conf = calloc(1, sizeof(*conf));
   if (!conf)
      return _eglError(EGL_BAD_ALLOC, "sym_add_config");
   _eglInitConfig(&conf->base, disp, id);
   conf->base.RedSize = rgb565 ? 5 : 8;
   conf->base.GreenSize = rgb565 ? 6 : 8;
   conf->base.BlueSize = rgb565 ? 5 : 8;
   conf->base.AlphaSize = alpha;
   conf->base.LuminanceSize = 0;
   conf->base.ColorBufferType = EGL_RGB_BUFFER;
   conf->base.BufferSize = rgb565 ? 16 : 24 + alpha;
   conf->base.ConfigCaveat = EGL_NONE;
   conf->base.ConfigID = id;
   conf->base.BindToTextureRGB = EGL_FALSE;
   conf->base.BindToTextureRGBA = EGL_FALSE;
   conf->base.DepthSize = 24;
   conf->base.StencilSize = 8;
   conf->base.TransparentType = EGL_NONE;
   conf->base.NativeRenderable = EGL_TRUE;
   conf->base.NativeVisualID = 0;
   conf->base.NativeVisualType = EGL_NONE;
   conf->base.RenderableType = EGL_OPENGL_ES_BIT | EGL_OPENGL_ES2_BIT;
   conf->base.Conformant = EGL_OPENGL_ES_BIT | EGL_OPENGL_ES2_BIT;
   conf->base.SampleBuffers = 0;
   conf->base.Samples = 0;
   conf->base.Level = 0;
   conf->base.MaxPbufferWidth = _EGL_MAX_PBUFFER_WIDTH;
   conf->base.MaxPbufferHeight = _EGL_MAX_PBUFFER_HEIGHT;
   conf->base.MaxPbufferPixels = _EGL_MAX_PBUFFER_WIDTH * _EGL_MAX_PBUFFER_HEIGHT;
   /* G6b: pixmaps are RSgImages; the 16 bit config exists for RGB_565 images only (the window buffers are 32 bit) */
   /* EGL_SWAP_BEHAVIOR_PRESERVED_BIT: a window surface may ask for EGL_BUFFER_PRESERVED (sym_present_st_framebuffer
      copies the frame forward); the default stays EGL_BUFFER_DESTROYED */
   conf->base.SurfaceType = rgb565 ? EGL_PIXMAP_BIT
                                   : EGL_WINDOW_BIT | EGL_PBUFFER_BIT | EGL_PIXMAP_BIT | EGL_SWAP_BEHAVIOR_PRESERVED_BIT;
   if (!_eglValidateConfig(&conf->base, EGL_FALSE)) {
      _eglLog(_EGL_WARNING, "symbian: config %d did not validate", id);
      free(conf);
      return EGL_FALSE;
   }
   _eglLinkConfig(&conf->base);
   return EGL_TRUE;
}

static void
sym_display_destroy(_EGLDisplay *disp)
{
   struct sym_egl_display *dpy = sym_egl_display(disp);
   if (!dpy || !p_atomic_dec_zero(&dpy->ref_count))
      return;
   struct pipe_screen *screen = dpy->disp->fscreen->screen;
   sym_destroy_display(dpy->disp);
   screen->destroy(screen);
   if (dpy->fd >= 0)
      sym_drm_close(dpy->fd);
#ifdef GALLIUM_SVGA
   if (dpy->vmw_fd >= 0)
      sym_vmw_close(dpy->vmw_fd);
#endif
   free(dpy);
   disp->DriverData = NULL;
}

static struct pipe_screen *
sym_create_screen(int *fd, int *vmw_fd)
{
   *fd = -1;
   *vmw_fd = -1;
#ifdef GALLIUM_LIMA
   if (!getenv("SYMGL_SOFTPIPE")) {
      *fd = sym_drm_open();
      if (*fd >= 0) {
         struct pipe_screen_config cfg;
         memset(&cfg, 0, sizeof(cfg));
         struct pipe_screen *screen = lima_screen_create(*fd, &cfg, NULL);
         if (screen) {
            symgl_log("[symgl] eglInitialize: lima (Mali-400) screen up");
            return screen;
         }
         symgl_log("[symgl] eglInitialize: lima_screen_create failed -- softpipe");
         sym_drm_close(*fd);
         *fd = -1;
      }
   }
#endif
#ifdef GALLIUM_SVGA
   /* a VM with a VMware SVGA3D device: the host GPU through Mesa's svga driver; no device, 3D off, or any failure
      below: the software renderer */
   if (!getenv("SYMGL_SOFTPIPE")) {
      *vmw_fd = sym_vmw_open();
      if (*vmw_fd >= 0) {
         struct svga_winsys_screen *sws = svga_drm_winsys_screen_create(*vmw_fd);
         struct pipe_screen *screen = sws ? svga_screen_create(sws) : NULL;
         if (screen) {
            symgl_log("[symgl] eglInitialize: svga (VMware SVGA3D, host GPU) screen up");
            sym_scanout_capable = 1;
            return screen;
         }
         symgl_log("[symgl] eglInitialize: svga_screen_create failed -- softpipe");
         sym_vmw_close(*vmw_fd);
         *vmw_fd = -1;
      }
   }
#endif
   struct sw_winsys *winsys = sym_create_sw_winsys();
   struct pipe_screen *screen = winsys ? sw_screen_create(winsys) : NULL;
   if (screen)
      symgl_log("[symgl] eglInitialize: softpipe screen up");
   return screen;
}

/* ---------------------------------------------------------------------------------------------------------------
 * G6: EGLImage from a shared chunk -- EGL_EXT_image_dma_buf_import with Symbian semantics: a plane "fd" is an RChunk
 * HANDLE of the calling process (a SurfaceManager surface, the VE's frame arena, ...), offsets/pitches inside it.
 * Formats: DRM_FORMAT_XRGB8888 / ARGB8888 (one plane) and DRM_FORMAT_NV12 (two planes of one chunk: R8 + R8G8 resources,
 * the state tracker samples them as one external YUV texture -- GL_OES_EGL_image_external, BT.601 narrow by default).
 * The chunk is imported for the GPU once per image (RMaliChannel::Import) and unimported with it. */
#include "eglimage.h"
#include "drm-uapi/drm_fourcc.h"
#include "util/u_inlines.h"
#include "frontend/drm_driver.h"
#include "frontend/api.h"

#define SYM_FOURCC(a, b, c, d) ((uint32_t)(a) | ((uint32_t)(b) << 8) | ((uint32_t)(c) << 16) | ((uint32_t)(d) << 24))
#define SYM_FMT_XRGB8888 SYM_FOURCC('X', 'R', '2', '4')
#define SYM_FMT_ARGB8888 SYM_FOURCC('A', 'R', '2', '4')
#define SYM_FMT_NV12 SYM_FOURCC('N', 'V', '1', '2')
#define SYM_FMT_R8 SYM_FOURCC('R', '8', ' ', ' ')
#define SYM_FMT_GR88 SYM_FOURCC('G', 'R', '8', '8')


struct sym_egl_image {
   _EGLImage base;
   struct pipe_resource *tex;   /* plane 0; plane 1 hangs off ->next */
   enum pipe_format format;     /* NV12 for two planes, else the texture's own */
   unsigned internalformat;
   int fd;                      /* the Mali device */
   int prime_fd;                /* the chunk's import */
   int range;                   /* G6b: cache-sync registry slot (RSgImage images), -1 = none */
   int svga_share;              /* 7.47: an SVGA share image (no chunk import) */
   int own_token;               /* > 0: the token this image exported (unexported with it) */
};

static _EGLDisplay *sym_the_disp;

/* an EGLImage of the CURRENT context's display first: a process may initialise several GPU displays (WSERV: the GPU
 * composer and the OpenVG renderer), and sym_the_disp is only the last one -- the composer's images then failed
 * glEGLImageTargetTexture2DOES with GL_INVALID_VALUE and every frame went back to the CPU */
static _EGLImage *
sym_lookup_image(void *egl_image)
{
   _EGLContext *cur = _eglGetCurrentContext();
   _EGLImage *i = cur && cur->Resource.Display ? _eglLookupImage((EGLImage)egl_image, cur->Resource.Display) : NULL;
   if (!i && sym_the_disp)
      i = _eglLookupImage((EGLImage)egl_image, sym_the_disp);
   return i;
}

static _EGLImage *sym_create_sgimage_image(_EGLDisplay *disp, EGLClientBuffer rsgimage, const EGLint *attr_list);
/* G8: eglCreateImageKHR(EGL_SYMBIAN_MEMORY_IMAGE_PH, (symgl_sgimage*)desc) -- a sampler / render-target image over memory
 * of this process that lies in a SHARED chunk (the composer's surface buffers), imported by address like an RSgImage */
#define EGL_SYMBIAN_MEMORY_IMAGE_PH 0x3FF1
static const EGLint sym_mem_attr_tag[] = {EGL_NONE};
static int sym_range_add(int prime, uint32_t off, uint32_t size);

#ifdef GALLIUM_SVGA
/* 7.47: GPU surface sharing between processes on the SVGA3D device (docs/porting.md of hildon-desktop), OURS:
 *   eglCreateImageKHR(dpy, EGL_NO_CONTEXT, EGL_SYMBIAN_SVGA_SHARE_PH, NULL, {EGL_WIDTH, w, EGL_HEIGHT, h,
 *                     EGL_SYMBIAN_SHARE_TOKEN_PH, (EGLint)&token, EGL_NONE})
 *     = a NEW BGRA8 2D texture (render target + sampler), exported through the kernel's share table; the token is written to *token
 *       (x32: a pointer fits an EGLint). The creator binds it (glEGLImageTargetTexture2DOES) and draws or copies into it; the export
 *       ends with the image.
 *   eglCreateImageKHR(dpy, EGL_NO_CONTEXT, EGL_SYMBIAN_SVGA_SHARE_PH, (EGLClientBuffer)token, {EGL_WIDTH, w, EGL_HEIGHT, h, EGL_NONE})
 *     = the shared texture in another process, for sampling (Mesa's own WINSYS_HANDLE_TYPE_SHARED import, vmw_drm_gb_surface_from_handle;
 *       the token is resolved by the DRM_VMW_GB_SURFACE_REF_EXT emulation, drm_symbian_vmw.c).
 * Ordering: one SVGA command queue, so the exporter's flushed draws precede the importer's later ones (glFlush before publishing). */
#define EGL_SYMBIAN_SVGA_SHARE_PH 0x3FF2
#define EGL_SYMBIAN_SHARE_TOKEN_PH 0x3FF3
/* The same export with the address in the buffer argument, which is as wide as a pointer (an attribute is not, on 64 bit):
 *   eglCreateImageKHR(dpy, EGL_NO_CONTEXT, EGL_SYMBIAN_SVGA_EXPORT_PH, (EGLClientBuffer)&token, {EGL_WIDTH, w, EGL_HEIGHT, h, EGL_NONE}) */
#define EGL_SYMBIAN_SVGA_EXPORT_PH 0x3FF4
extern int sym_vmw_share_export(uint32_t sid, int *token);
extern void sym_vmw_share_unexport(int token);

static _EGLImage *
sym_create_svga_share_image(_EGLDisplay *disp, EGLClientBuffer buffer, int *token_out, const EGLint *attr_list)
{
   struct sym_egl_display *dpy = sym_egl_display(disp);
   struct pipe_screen *screen = dpy->disp->fscreen->screen;
   const int token_in = (int)(intptr_t)buffer;
   EGLint w = 0, h = 0;
   for (const EGLint *a = attr_list; a && *a != EGL_NONE; a += 2) {
      if (a[0] == EGL_WIDTH) w = a[1];
      else if (a[0] == EGL_HEIGHT) h = a[1];
      else if (a[0] == EGL_SYMBIAN_SHARE_TOKEN_PH && sizeof(void *) == sizeof(EGLint)) token_out = (int *)(intptr_t)a[1];
      else {
         _eglError(EGL_BAD_PARAMETER, "eglCreateImageKHR(SVGA share): unknown attribute");
         return NULL;
      }
   }
   struct pipe_resource templat;
   memset(&templat, 0, sizeof(templat));
   templat.target = PIPE_TEXTURE_2D;
   templat.format = PIPE_FORMAT_B8G8R8A8_UNORM;
   templat.depth0 = 1;
   templat.array_size = 1;
   struct pipe_resource *tex = NULL;
   int own = 0;
   if (!token_in) {
      if (w <= 0 || h <= 0 || !token_out) {
         _eglError(EGL_BAD_PARAMETER, "eglCreateImageKHR(SVGA share): an export needs EGL_WIDTH, EGL_HEIGHT and the token address");
         return NULL;
      }
      templat.width0 = w;
      templat.height0 = h;
      templat.bind = PIPE_BIND_SAMPLER_VIEW | PIPE_BIND_RENDER_TARGET | PIPE_BIND_SHARED;
      tex = screen->resource_create(screen, &templat);
      struct winsys_handle wh;
      memset(&wh, 0, sizeof(wh));
      wh.type = WINSYS_HANDLE_TYPE_SHARED;
      if (!tex || !screen->resource_get_handle(screen, NULL, tex, &wh, 0) || sym_vmw_share_export(wh.handle, &own) != 0) {
         pipe_resource_reference(&tex, NULL);
         _eglError(EGL_BAD_ALLOC, "eglCreateImageKHR(SVGA share): the texture cannot be created or exported");
         return NULL;
      }
      *token_out = own;
   } else {
      if (w <= 0 || h <= 0) {   /* svga_texture_from_handle takes the size from the template */
         _eglError(EGL_BAD_PARAMETER, "eglCreateImageKHR(SVGA share): an import needs EGL_WIDTH and EGL_HEIGHT (the exported size)");
         return NULL;
      }
      templat.width0 = w;
      templat.height0 = h;
      templat.bind = PIPE_BIND_SAMPLER_VIEW;
      struct winsys_handle wh;
      memset(&wh, 0, sizeof(wh));
      wh.type = WINSYS_HANDLE_TYPE_SHARED;
      wh.handle = token_in;
      wh.modifier = DRM_FORMAT_MOD_INVALID;
      tex = screen->resource_from_handle(screen, &templat, &wh, 0);
      if (!tex) {
         _eglError(EGL_BAD_PARAMETER, "eglCreateImageKHR(SVGA share): the token does not import");
         return NULL;
      }
   }
   struct sym_egl_image *img = calloc(1, sizeof(*img));
   if (!img) {
      if (own > 0)
         sym_vmw_share_unexport(own);
      pipe_resource_reference(&tex, NULL);
      _eglError(EGL_BAD_ALLOC, "eglCreateImageKHR");
      return NULL;
   }
   _eglInitImage(&img->base, disp);
   img->tex = tex;
   img->format = tex->format;
   img->internalformat = 0x8058; /* GL_RGBA8 */
   img->fd = -1;
   img->prime_fd = -1;
   img->range = -1;
   img->svga_share = 1;
   img->own_token = own;
   return &img->base;
}
#endif

static _EGLImage *
sym_create_image(_EGLDisplay *disp, _EGLContext *ctx, EGLenum target, EGLClientBuffer buffer, const EGLint *attr_list)
{
   struct sym_egl_display *dpy = sym_egl_display(disp);
   (void)ctx;
#ifdef GALLIUM_SVGA
   if (target == EGL_SYMBIAN_SVGA_SHARE_PH && dpy && dpy->vmw_fd >= 0)
      return sym_create_svga_share_image(disp, buffer, NULL, attr_list);
   if (target == EGL_SYMBIAN_SVGA_EXPORT_PH && dpy && dpy->vmw_fd >= 0)
      return sym_create_svga_share_image(disp, NULL, (int *)buffer, attr_list);
#endif
   if (target == EGL_NATIVE_PIXMAP_KHR && dpy && dpy->fd >= 0)
      return sym_create_sgimage_image(disp, buffer, attr_list);
   if (target == EGL_SYMBIAN_MEMORY_IMAGE_PH && dpy && dpy->fd >= 0)
      return sym_create_sgimage_image(disp, buffer, sym_mem_attr_tag);
   if (target != EGL_LINUX_DMA_BUF_EXT || !dpy || dpy->fd < 0) {
      _eglError(EGL_BAD_PARAMETER,
                "eglCreateImageKHR: only EGL_LINUX_DMA_BUF_EXT (a chunk handle) or EGL_NATIVE_PIXMAP_KHR (RSgImage*) on the Mali");
      return NULL;
   }
   _EGLImageAttribs a;
   if (!_eglParseImageAttribList(&a, disp, attr_list))
      return NULL;
   const uint32_t fourcc = (uint32_t)a.DMABufFourCC.Value;
   unsigned nplanes = 1;
   enum pipe_format pf[2] = {PIPE_FORMAT_NONE, PIPE_FORMAT_NONE}, fmt;
   uint32_t pfourcc[2] = {fourcc, 0};
   unsigned internalformat = 0x8051; /* GL_RGB8 */
   if (fourcc == SYM_FMT_NV12) {
      nplanes = 2;
      pf[0] = PIPE_FORMAT_R8_UNORM, pf[1] = PIPE_FORMAT_R8G8_UNORM, fmt = PIPE_FORMAT_NV12;
      pfourcc[0] = SYM_FMT_R8, pfourcc[1] = SYM_FMT_GR88;
   } else if (fourcc == SYM_FMT_XRGB8888) {
      pf[0] = fmt = PIPE_FORMAT_B8G8R8X8_UNORM;
   } else if (fourcc == SYM_FMT_ARGB8888) {
      pf[0] = fmt = PIPE_FORMAT_B8G8R8A8_UNORM;
      internalformat = 0x8058; /* GL_RGBA8 */
   } else {
      _eglError(EGL_BAD_MATCH, "eglCreateImageKHR: format not supported");
      return NULL;
   }
   if (a.Width <= 0 || a.Height <= 0 || !a.DMABufPlaneFds[0].IsPresent ||
       (nplanes == 2 && a.DMABufPlaneFds[1].IsPresent && a.DMABufPlaneFds[1].Value != a.DMABufPlaneFds[0].Value)) {
      _eglError(EGL_BAD_PARAMETER, "eglCreateImageKHR: size, or the planes are not in one chunk");
      return NULL;
   }
   const int handle = a.DMABufPlaneFds[0].Value;
   const unsigned size = symgl_chunk_size(handle);
   const int prime = size ? sym_drm_import(dpy->fd, handle, 0, size, NULL) : -1;
   if (prime < 0) {
      _eglError(EGL_BAD_PARAMETER, "eglCreateImageKHR: the chunk cannot be imported");
      return NULL;
   }
   struct pipe_screen *screen = dpy->disp->fscreen->screen;
   struct pipe_resource *res[2] = {NULL, NULL};
   for (unsigned p = 0; p < nplanes; p++) {
      struct pipe_resource templat;
      memset(&templat, 0, sizeof(templat));
      templat.target = PIPE_TEXTURE_2D;
      templat.format = pf[p];
      templat.width0 = p ? (a.Width + 1) / 2 : a.Width;
      templat.height0 = p ? (a.Height + 1) / 2 : a.Height;
      templat.depth0 = 1;
      templat.array_size = 1;
      templat.bind = PIPE_BIND_SAMPLER_VIEW;
      struct winsys_handle wh;
      memset(&wh, 0, sizeof(wh));
      wh.type = WINSYS_HANDLE_TYPE_FD;
      wh.handle = prime;
      wh.offset = a.DMABufPlaneOffsets[p].Value;
      wh.stride = a.DMABufPlanePitches[p].Value;
      wh.modifier = DRM_FORMAT_MOD_LINEAR;
      wh.format = pfourcc[p];
      res[p] = screen->resource_from_handle(screen, &templat, &wh, 0);
      if (!res[p])
         break;
   }
   if (!res[0] || (nplanes == 2 && !res[1])) {
      pipe_resource_reference(&res[1], NULL);
      pipe_resource_reference(&res[0], NULL);
      sym_drm_unimport(dpy->fd, prime);
      _eglError(EGL_BAD_ALLOC, "eglCreateImageKHR: resource_from_handle failed");
      return NULL;
   }
   res[0]->next = res[1];          /* the chain owns plane 1 (as the DRI frontend does) */
   struct sym_egl_image *img = calloc(1, sizeof(*img));
   if (!img) {
      pipe_resource_reference(&res[0], NULL);
      sym_drm_unimport(dpy->fd, prime);
      _eglError(EGL_BAD_ALLOC, "eglCreateImageKHR");
      return NULL;
   }
   _eglInitImage(&img->base, disp);
   img->tex = res[0];
   img->format = fmt;
   img->internalformat = internalformat;
   img->fd = dpy->fd;
   img->prime_fd = prime;
   img->range = -1;
   return &img->base;
}

static EGLBoolean
sym_destroy_image(_EGLDisplay *disp, _EGLImage *image)
{
   struct sym_egl_image *img = (struct sym_egl_image *)image;
   (void)disp;
#ifdef GALLIUM_SVGA
   if (img->svga_share) {
      if (img->own_token > 0)
         sym_vmw_share_unexport(img->own_token);   /* importers' references go when their own images do */
      pipe_resource_reference(&img->tex, NULL);
      free(img);
      return EGL_TRUE;
   }
#endif
   sym_range_remove(img->range);
   pipe_resource_reference(&img->tex, NULL);    /* both planes */
   sym_drm_unimport(img->fd, img->prime_fd);
   free(img);
   return EGL_TRUE;
}

static bool
sym_validate_egl_image(struct pipe_frontend_screen *fscreen, void *egl_image)
{
   (void)fscreen;
   return sym_lookup_image(egl_image) != NULL;
}

static bool
sym_get_egl_image(struct pipe_frontend_screen *fscreen, void *egl_image, struct st_egl_image *out)
{
   (void)fscreen;
   _EGLImage *i = sym_lookup_image(egl_image);
   if (!i)
      return false;
   struct sym_egl_image *img = (struct sym_egl_image *)i;
   memset(out, 0, sizeof(*out));
   pipe_resource_reference(&out->texture, img->tex);
   out->format = img->format;
   out->level = 0;
   out->layer = 0;
   out->internalformat = img->internalformat;
   return true;
}

/* ---------------------------------------------------------------------------------------------------------------
 * G6b: RSgImage -- the 2010 graphics resource as EGL pixmaps and EGLImages (EGL_KHR_image_pixmap,
 * EGL_SYMBIAN_PIXMAP_TYPE_RSGIMAGE / EGL_NOK_pixmap_type_rsgimage). An RSgImage's pixels are a shared chunk of the
 * sgresource kernel extension; symgl_sgimage_info() turns the handle into (CPU address, stride, format) and the
 * chunk's pages are imported into the Mali's address space by that address (sym_drm_import_addr) -- zero copy:
 *   - eglCreateImageKHR(EGL_NATIVE_PIXMAP_KHR, RSgImage*) = a sampler/render-target resource over the image
 *     (glEGLImageTargetTexture2DOES / glEGLImageTargetRenderbufferStorageOES);
 *   - eglCreatePixmapSurface(RSgImage*) = a single-buffered surface whose colour buffer IS the image (softpipe: a
 *     display target over the chunk's CPU address).
 * CPU cache maintenance (the image's chunk is cached when the image has CPU access): the imported ranges are
 * registered; eglWaitNative = the CPU's writes go to memory before the GPU reads/writes (clean+invalidate),
 * eglWaitClient = finish the GPU, then invalidate so the CPU reads what the GPU wrote (RMaliChannel::CacheSync ops).
 * Memory images (G8) carry a role instead: see sym_range_add_role. */

#define SYM_MAX_RANGES 32
/* G8: a range's role decides its maintenance. Kernel op 1 (Cache::SyncMemoryBeforeDmaRead) and op 2 INVALIDATE the
 * inner lines, so they must never touch memory another thread may be writing: a SOURCE (the CPU writes it, the GPU
 * only reads it -- the composer's surface buffers, drawn into by their owners at any time) only gets cleaned (op 0)
 * before GPU work; a TARGET (the GPU writes it, the CPU reads it) is cleaned+invalidated before and invalidated after;
 * BOTH (RSgImages and the other G6b users: either side may write) keeps the old rule. */
#define SYM_RANGE_BOTH 0
#define SYM_RANGE_SOURCE 1
#define SYM_RANGE_TARGET 2
static struct {
   int used, prime, role;
   uint32_t off, size;
} sym_ranges[SYM_MAX_RANGES];

static int
sym_range_add_role(int prime, uint32_t off, uint32_t size, int role)
{
   for (int i = 0; i < SYM_MAX_RANGES; i++) {
      if (!sym_ranges[i].used) {
         sym_ranges[i].used = 1;
         sym_ranges[i].prime = prime;
         sym_ranges[i].role = role;
         sym_ranges[i].off = off;
         sym_ranges[i].size = size;
         return i;
      }
   }
   return -1;   /* (no cache maintenance for it; every use still works on uncached images) */
}

static void
sym_range_remove(int idx)
{
   if (idx >= 0 && idx < SYM_MAX_RANGES)
      sym_ranges[idx].used = 0;
}

static int
sym_range_add(int prime, uint32_t off, uint32_t size)
{
   return sym_range_add_role(prime, off, size, SYM_RANGE_BOTH);
}

int sym_drm_import_bit(int prime_fd);

/* before = 1: the CPU wrote, the GPU will read/write; before = 0: the GPU wrote, the CPU will read.
 * imports = the imports concerned (drm_symbian.c sym_drm_sync_hook; ~0u = all); a range that is not an import is
 * always synced */
static void
sym_ranges_sync(int fd, int before, uint32_t imports)
{
   for (int i = 0; i < SYM_MAX_RANGES; i++) {
      if (!sym_ranges[i].used)
         continue;
      const int bit = sym_drm_import_bit(sym_ranges[i].prime);
      if (bit >= 0 && !(imports & (1u << bit)))
         continue;
      const int role = sym_ranges[i].role;
      int op;
      if (before)
         op = role == SYM_RANGE_SOURCE ? 0 : 1;
      else if (role == SYM_RANGE_SOURCE)
         continue;
      else
         op = 2;
      sym_drm_cache_sync(fd, sym_ranges[i].prime, sym_ranges[i].off, sym_ranges[i].size, op);
   }
}

struct sym_sg_layout {
   symgl_sgimage sg;
   enum pipe_format pf;
   uint32_t drm_fourcc;
   unsigned internalformat;
   void *imp_addr;                        /* the import: page aligned, a page multiple of bytes */
   unsigned imp_size, res_off;            /* ... and the image's offset inside it */
};

static bool sym_sg_layout_fill(struct sym_sg_layout *l);

static bool
sym_sg_layout_get(void *rsgimage, struct sym_sg_layout *l)
{
   memset(l, 0, sizeof(*l));
   if (!symgl_sgimage_info(rsgimage, &l->sg))
      return false;
   return sym_sg_layout_fill(l);
}

/* G8: plain memory of this process described directly (EGL_SYMBIAN_MEMORY_IMAGE_PH; the buffer IS a symgl_sgimage*) */
static bool
sym_mem_layout_get(const symgl_sgimage *mem, struct sym_sg_layout *l)
{
   memset(l, 0, sizeof(*l));
   if (!mem || !mem->base || !mem->width || !mem->height)
      return false;
   l->sg = *mem;
   return sym_sg_layout_fill(l);
}

static bool
sym_sg_layout_fill(struct sym_sg_layout *l)
{
   switch (l->sg.format) {
   case SYMGL_SGFMT_ARGB8888:
      l->pf = PIPE_FORMAT_B8G8R8A8_UNORM;
      l->drm_fourcc = DRM_FORMAT_ARGB8888;
      l->internalformat = 0x8058;   /* GL_RGBA8 */
      break;
   case SYMGL_SGFMT_XRGB8888:
      l->pf = PIPE_FORMAT_B8G8R8X8_UNORM;
      l->drm_fourcc = DRM_FORMAT_XRGB8888;
      l->internalformat = 0x8051;   /* GL_RGB8 */
      break;
   case SYMGL_SGFMT_RGB565:
      l->pf = PIPE_FORMAT_B5G6R5_UNORM;
      l->drm_fourcc = DRM_FORMAT_RGB565;
      l->internalformat = 0x8D62;   /* GL_RGB565 */
      break;
   default:
      return false;
   }
   /* import only the image's pages (the Mali's import window is 64 MB for all chunks together) */
   if (l->sg.stride & 7)        /* lima wants a pitch that is a multiple of 8 */
      return false;
   const uintptr_t base = (uintptr_t)l->sg.base;
   l->res_off = (unsigned)(base & 0xFFFu);
   l->imp_addr = (void *)(base - l->res_off);
   l->imp_size = (l->res_off + l->sg.stride * l->sg.height + 0xFFFu) & ~0xFFFu;
   return true;
}

/* import the image's pages and wrap them as a linear 2D resource; *prime_out = the import */
static struct pipe_resource *
sym_sg_resource(struct sym_egl_display *dpy, const struct sym_sg_layout *l, unsigned bind, int *prime_out)
{
   const int prime = sym_drm_import_addr(dpy->fd, l->imp_addr, l->imp_size);
   if (prime < 0)
      return NULL;
   struct pipe_screen *screen = dpy->disp->fscreen->screen;
   struct pipe_resource templat;
   memset(&templat, 0, sizeof(templat));
   templat.target = PIPE_TEXTURE_2D;
   templat.format = l->pf;
   templat.width0 = l->sg.width;
   templat.height0 = l->sg.height;
   templat.depth0 = 1;
   templat.array_size = 1;
   templat.bind = bind | PIPE_BIND_LINEAR;
   struct winsys_handle wh;
   memset(&wh, 0, sizeof(wh));
   wh.type = WINSYS_HANDLE_TYPE_FD;
   wh.handle = prime;
   wh.offset = l->res_off;
   wh.stride = l->sg.stride;
   wh.modifier = DRM_FORMAT_MOD_LINEAR;
   wh.format = l->drm_fourcc;
   struct pipe_resource *res = screen->resource_from_handle(screen, &templat, &wh, PIPE_HANDLE_USAGE_FRAMEBUFFER_WRITE);
   if (!res) {
      sym_drm_unimport(dpy->fd, prime);
      return NULL;
   }
   *prime_out = prime;
   return res;
}

static _EGLImage *
sym_create_sgimage_image(_EGLDisplay *disp, EGLClientBuffer rsgimage, const EGLint *attr_list)
{
   struct sym_egl_display *dpy = sym_egl_display(disp);
   _EGLImageAttribs a;
   if (!_eglParseImageAttribList(&a, disp, attr_list))
      return NULL;
   struct sym_sg_layout l;
   const bool mem = attr_list == sym_mem_attr_tag;
   if (!rsgimage || !(mem ? sym_mem_layout_get((const symgl_sgimage *)rsgimage, &l) : sym_sg_layout_get(rsgimage, &l))) {
      _eglError(EGL_BAD_PARAMETER, "eglCreateImageKHR: not an RSgImage in system memory (or a format we cannot use)");
      return NULL;
   }
   int prime = -1;
   struct pipe_resource *res = sym_sg_resource(dpy, &l, PIPE_BIND_SAMPLER_VIEW | PIPE_BIND_RENDER_TARGET, &prime);
   if (!res && mem)   /* lima renders only into a 16-pixel aligned stride: the image can still be sampled */
      res = sym_sg_resource(dpy, &l, PIPE_BIND_SAMPLER_VIEW, &prime);
   if (!res) {
      _eglError(EGL_BAD_ALLOC, "eglCreateImageKHR: the RSgImage cannot be imported");
      return NULL;
   }
   struct sym_egl_image *img = calloc(1, sizeof(*img));
   if (!img) {
      pipe_resource_reference(&res, NULL);
      sym_drm_unimport(dpy->fd, prime);
      _eglError(EGL_BAD_ALLOC, "eglCreateImageKHR");
      return NULL;
   }
   _eglInitImage(&img->base, disp);
   img->tex = res;
   img->format = l.pf;
   img->internalformat = l.internalformat;
   img->fd = dpy->fd;
   img->prime_fd = prime;
   /* G8 memory images: usage bit 0 = a render target (the GPU writes, the CPU reads), else a source the CPU keeps
    * writing (clean only: an invalidate would drop another thread's writes) */
   const int role = !mem ? SYM_RANGE_BOTH : (l.sg.usage & 1) ? SYM_RANGE_TARGET : SYM_RANGE_SOURCE;
   img->range = sym_range_add_role(prime, l.res_off, l.sg.stride * l.sg.height, role);
   /* the CPU filled it: its dirty lines go to memory before the GPU samples it */
   sym_drm_cache_sync(dpy->fd, prime, l.res_off, l.sg.stride * l.sg.height, role == SYM_RANGE_SOURCE ? 0 : 1);
   return &img->base;
}

static _EGLSurface *
sym_create_sgimage_surface(_EGLDisplay *disp, _EGLConfig *conf, void *rsgimage, const EGLint *attrib_list)
{
   struct sym_egl_display *dpy = sym_egl_display(disp);
   struct sym_sg_layout l;
   if (!sym_sg_layout_get(rsgimage, &l)) {
      _eglError(EGL_BAD_NATIVE_PIXMAP, "eglCreatePixmapSurface: not an RSgImage in system memory");
      return NULL;
   }
   /* the config must describe the image's format (EGL 1.4 3.5: EGL_BAD_MATCH) */
   const bool conf565 = conf->RedSize == 5, img565 = l.sg.format == SYMGL_SGFMT_RGB565;
   const bool confa = conf->AlphaSize > 0, imga = l.sg.format == SYMGL_SGFMT_ARGB8888;
   if (conf565 != img565 || (!img565 && confa != imga)) {
      _eglError(EGL_BAD_MATCH, "eglCreatePixmapSurface: the config does not match the RSgImage's pixel format");
      return NULL;
   }
   struct sym_egl_surface *surf = calloc(1, sizeof(*surf));
   if (!surf)
      return NULL;
   surf->range = -1;
   if (!_eglInitSurface(&surf->base, disp, EGL_PIXMAP_BIT, conf, attrib_list, rsgimage)) {
      free(surf);
      return NULL;
   }
   struct st_visual visual = visual_for(conf);
   visual.color_format = l.pf;
   visual.buffer_mask = ST_ATTACHMENT_FRONT_LEFT_MASK |
                        (visual.depth_stencil_format != PIPE_FORMAT_NONE ? ST_ATTACHMENT_DEPTH_STENCIL_MASK : 0);
   surf->fb = sym_create_st_framebuffer(dpy->disp, &visual, NULL, dpy->fd);
   if (!surf->fb) {
      free(surf);
      return NULL;
   }
   struct pipe_resource *res;
   if (dpy->fd >= 0) {
      int prime = -1;
      res = sym_sg_resource(dpy, &l, PIPE_BIND_RENDER_TARGET | PIPE_BIND_SAMPLER_VIEW, &prime);
      surf->fb->prime_fd = prime;
      if (res) {
         surf->range = sym_range_add(prime, l.res_off, l.sg.stride * l.sg.height);
         /* the GPU will write it: the CPU's dirty lines must not land on top later */
         sym_drm_cache_sync(dpy->fd, prime, l.res_off, l.sg.stride * l.sg.height, 1);
      }
   } else {
      /* softpipe: a display target over the chunk's CPU address */
      struct pipe_screen *screen = dpy->disp->fscreen->screen;
      struct pipe_resource templat;
      memset(&templat, 0, sizeof(templat));
      templat.target = PIPE_TEXTURE_2D;
      templat.format = l.pf;
      templat.width0 = l.sg.width;
      templat.height0 = l.sg.height;
      templat.depth0 = 1;
      templat.array_size = 1;
      if (!screen->resource_create_front) {
         /* the svga driver draws in GPU memory: no display target over an image's memory. The surface is a render target of the
            GPU, kept in step with the image (sym_pixmap_upload / sym_pixmap_download) */
         templat.bind = PIPE_BIND_RENDER_TARGET | PIPE_BIND_SAMPLER_VIEW;
         res = screen->resource_create(screen, &templat);
         surf->sg_base = l.sg.base;
         surf->sg_stride = l.sg.stride;
         surf->sg_width = l.sg.width;
         surf->sg_height = l.sg.height;
         surf->sg_bpp = l.sg.format == SYMGL_SGFMT_RGB565 ? 2 : 4;
         surf->gpu_pixmap = res != NULL;
         surf->upload_pending = 1;
      } else {
         templat.bind = PIPE_BIND_DISPLAY_TARGET | PIPE_BIND_RENDER_TARGET | PIPE_BIND_SAMPLER_VIEW | PIPE_BIND_LINEAR;
         surf->fb->dt_mem[0].data = l.sg.base;
         surf->fb->dt_mem[0].stride = l.sg.stride;
         res = screen->resource_create_front(screen, &templat, &surf->fb->dt_mem[0]);
      }
   }
   if (!res) {
      sym_range_remove(surf->range);
      sym_destroy_st_framebuffer(surf->fb);
      free(surf);
      _eglError(EGL_BAD_ALLOC, "eglCreatePixmapSurface: the RSgImage cannot be imported");
      return NULL;
   }
   surf->fb->pixmap_res = res;
   surf->base.Width = l.sg.width;
   surf->base.Height = l.sg.height;
   surf->fb->new_width = l.sg.width;
   surf->fb->new_height = l.sg.height;
   p_atomic_inc(&surf->fb->base.stamp);
   return &surf->base;
}

/* finish the current context's GPU work (glFinish semantics) */
static void
sym_finish_context(struct sym_egl_display *dpy, struct st_context *st)
{
   struct pipe_screen *screen = dpy->disp->fscreen->screen;
   struct pipe_fence_handle *fence = NULL;
   _mesa_glthread_finish(st->ctx);
   st_context_flush(st, ST_FLUSH_FRONT, &fence, NULL, NULL);
   if (fence) {
      screen->fence_finish(screen, NULL, fence, OS_TIMEOUT_INFINITE);
      screen->fence_reference(screen, &fence, NULL);
   }
}

static EGLBoolean
sym_wait_client(_EGLDisplay *disp, _EGLContext *c)
{
   struct sym_egl_display *dpy = sym_egl_display(disp);
   struct sym_egl_context *ctx = sym_egl_context(c);
   if (!ctx || !ctx->st)
      return EGL_TRUE;
   sym_finish_context(dpy, ctx->st);   /* the cache maintenance rides on the jobs (sym_sync_hook) */
   if (c->DrawSurface && sym_egl_surface(c->DrawSurface)->gpu_pixmap)
      sym_pixmap_download(sym_egl_surface(c->DrawSurface), ctx->st);
   return EGL_TRUE;
}

static EGLBoolean
sym_wait_native(EGLint engine)
{
   (void)engine;
   /* the current context's display, not sym_the_disp: that is set only where the Mali imports EGLImages (fd >= 0), so the
      svga pixmap upload below never ran (glpixmaptest step 3) */
   _EGLContext *cur = _eglGetCurrentContext();
   struct sym_egl_display *dpy = cur ? sym_egl_display(cur->Resource.Display) : NULL;
   if (dpy && dpy->fd >= 0)
      sym_ranges_sync(dpy->fd, 1, ~0u);   /* the CPU wrote them, the GPU will read/write (sources: clean only) */
   if (dpy && dpy->vmw_fd >= 0) {         /* svga pixmaps: the CPU wrote the image, the GPU will draw over it */
      if (cur->DrawSurface && sym_egl_surface(cur->DrawSurface)->gpu_pixmap)
         sym_pixmap_upload(sym_egl_surface(cur->DrawSurface), sym_egl_context(cur)->st->pipe);
   }
   return EGL_TRUE;
}

/* drm_symbian.c calls it around the PP jobs that use imports (sym_drm_sync_hook) */
extern void (*sym_drm_sync_hook)(int before, uint32_t imports);
static int sym_hook_fd = -1;

static void
sym_sync_hook(int before, uint32_t imports)
{
   if (sym_hook_fd >= 0)
      sym_ranges_sync(sym_hook_fd, before, imports);
}

static EGLBoolean
sym_initialize(_EGLDisplay *disp)
{
   struct sym_egl_display *dpy = sym_egl_display(disp);
   if (dpy) {
      dpy->ref_count++;
      return EGL_TRUE;
   }
   dpy = calloc(1, sizeof(*dpy));
   if (!dpy)
      return _eglError(EGL_BAD_ALLOC, "eglInitialize");
   struct pipe_screen *screen = sym_create_screen(&dpy->fd, &dpy->vmw_fd);
   if (!screen) {
      free(dpy);
      return _eglError(EGL_NOT_INITIALIZED, "eglInitialize: no pipe screen");
   }
   dpy->disp = sym_create_display(screen);
   dpy->ref_count = 1;
   sym_hook_fd = dpy->fd;
   sym_drm_sync_hook = sym_sync_hook;
   disp->DriverData = dpy;

   disp->ClientAPIs = EGL_OPENGL_ES_BIT | EGL_OPENGL_ES2_BIT;
   disp->Extensions.KHR_no_config_context = EGL_TRUE;
   disp->Extensions.KHR_surfaceless_context = EGL_TRUE;
   disp->Extensions.KHR_create_context = EGL_TRUE;
   disp->Extensions.MESA_query_driver = EGL_TRUE;
   disp->Extensions.KHR_fence_sync = EGL_TRUE;
   disp->Extensions.KHR_reusable_sync = EGL_TRUE;
   disp->Extensions.KHR_wait_sync = EGL_TRUE;

   if (dpy->fd >= 0) {            /* G6: EGLImages over shared chunks (the Mali imports them; softpipe cannot) */
      disp->Extensions.KHR_image_base = EGL_TRUE;
      disp->Extensions.EXT_image_dma_buf_import = EGL_TRUE;
      disp->Extensions.KHR_image_pixmap = EGL_TRUE;      /* G6b: eglCreateImageKHR(EGL_NATIVE_PIXMAP_KHR, RSgImage*) */
      dpy->disp->fscreen->get_egl_image = sym_get_egl_image;
      dpy->disp->fscreen->validate_egl_image = sym_validate_egl_image;
      sym_the_disp = disp;
   }
#ifdef GALLIUM_SVGA
   if (dpy->fd < 0 && dpy->vmw_fd >= 0) {   /* 7.47: SVGA share images (EGL_SYMBIAN_SVGA_SHARE_PH) */
      disp->Extensions.KHR_image_base = EGL_TRUE;
      dpy->disp->fscreen->get_egl_image = sym_get_egl_image;
      dpy->disp->fscreen->validate_egl_image = sym_validate_egl_image;
      sym_the_disp = disp;
   }
#endif

   sym_add_config(disp, 1, 0, 0);    /* XRGB8888 + D24S8: the composition-friendly default */
   sym_add_config(disp, 2, 8, 0);    /* ARGB8888 + D24S8 */
   if (dpy->fd >= 0)
      sym_add_config(disp, 3, 0, 1); /* RGB565 + D24S8: RSgImage pixmaps only */
   return EGL_TRUE;
}

static EGLBoolean
sym_terminate(_EGLDisplay *disp)
{
   sym_display_destroy(disp);
   return EGL_TRUE;
}

static _EGLContext *
sym_egl_create_context(_EGLDisplay *disp, _EGLConfig *conf, _EGLContext *share_list, const EGLint *attrib_list)
{
   struct sym_egl_display *dpy = sym_egl_display(disp);
   struct sym_egl_context *ctx = calloc(1, sizeof(*ctx));
   if (!ctx) {
      _eglError(EGL_BAD_ALLOC, "eglCreateContext");
      return NULL;
   }
   if (!_eglInitContext(&ctx->base, disp, conf, share_list, attrib_list)) {
      symgl_log("[symgl] eglCreateContext: _eglInitContext refused the attributes/config");
      goto fail;
   }
   if (ctx->base.ClientAPI != EGL_OPENGL_ES_API) {
      symgl_log("[symgl] eglCreateContext: not EGL_OPENGL_ES_API");
      _eglError(EGL_BAD_MATCH, "eglCreateContext: OpenGL ES only");
      goto fail;
   }
   const int major = ctx->base.ClientMajorVersion;
   const gl_api api = major >= 2 ? API_OPENGLES2 : API_OPENGLES;
   struct st_visual visual = visual_for(conf);
   ctx->st = sym_create_context(dpy->disp, &visual, api, major, ctx->base.ClientMinorVersion,
                                share_list ? sym_egl_context(share_list)->st : NULL);
   if (!ctx->st) {
      _eglError(EGL_BAD_MATCH, "eglCreateContext: st_api_create_context failed");
      goto fail;
   }
   return &ctx->base;
fail:
   free(ctx);
   return NULL;
}

static EGLBoolean
sym_egl_destroy_context(_EGLDisplay *disp, _EGLContext *c)
{
   (void)disp;
   if (_eglPutContext(c)) {
      sym_destroy_context(sym_egl_context(c)->st);
      free(c);
   }
   return EGL_TRUE;
}

static EGLBoolean
sym_make_current(_EGLDisplay *disp, _EGLSurface *dsurf, _EGLSurface *rsurf, _EGLContext *c)
{
   struct sym_egl_context *ctx = sym_egl_context(c);
   struct sym_egl_surface *d = sym_egl_surface(dsurf);
   struct sym_egl_surface *r = sym_egl_surface(rsurf);
   _EGLContext *old_ctx;
   _EGLSurface *old_dsurf, *old_rsurf;

   if (!_eglBindContext(c, dsurf, rsurf, &old_ctx, &old_dsurf, &old_rsurf))
      return EGL_FALSE;
   if (old_ctx == c && old_dsurf == dsurf && old_rsurf == rsurf) {
      _eglPutSurface(old_dsurf);
      _eglPutSurface(old_rsurf);
      _eglPutContext(old_ctx);
      return EGL_TRUE;
   }
   if (old_ctx && old_dsurf && sym_egl_surface(old_dsurf)->gpu_pixmap)   /* the context lets go of a pixmap: the image gets the frame */
      sym_pixmap_download(sym_egl_surface(old_dsurf), sym_egl_context(old_ctx)->st);
   if (!c) {
      st_api_make_current(NULL, NULL, NULL);
   } else {
      if (d && dsurf != old_dsurf)
         update_size(d->fb);
      st_api_make_current(ctx->st, d ? &d->fb->base : NULL, r ? &r->fb->base : NULL);
      if (d && d->gpu_pixmap && d->upload_pending)
         sym_pixmap_upload(d, ctx->st->pipe);
   }
   if (old_dsurf)
      sym_destroy_surface(disp, old_dsurf);
   if (old_rsurf)
      sym_destroy_surface(disp, old_rsurf);
   if (old_ctx)
      sym_egl_destroy_context(disp, old_ctx);
   return EGL_TRUE;
}

/* ---- sync objects (EGL_KHR_fence_sync / reusable_sync / wait_sync), after dri2_create_sync & co ----------------
 * The NGA window server (eglsynchelper -> libWFC) uses reusable syncs; a fence sync wraps the pipe fence of the
 * current context's flush. */

struct sym_egl_sync {
   _EGLSync base;
   mtx_t mutex;
   cnd_t cond;
   struct pipe_fence_handle *fence;
   int refcount;
};

static struct sym_egl_sync *
sym_egl_sync(_EGLSync *s)
{
   return (struct sym_egl_sync *)s;
}

static void
sym_unref_sync(_EGLDisplay *disp, struct sym_egl_sync *sync)
{
   if (!p_atomic_dec_zero(&sync->refcount))
      return;
   if (sync->base.Type == EGL_SYNC_REUSABLE_KHR) {
      cnd_destroy(&sync->cond);
      mtx_destroy(&sync->mutex);
   }
   if (sync->fence) {
      struct pipe_screen *screen = sym_egl_display(disp)->disp->fscreen->screen;
      screen->fence_reference(screen, &sync->fence, NULL);
   }
   free(sync);
}

static _EGLSync *
sym_create_sync(_EGLDisplay *disp, EGLenum type, const EGLAttrib *attrib_list)
{
   struct sym_egl_sync *sync = calloc(1, sizeof(*sync));
   if (!sync) {
      _eglError(EGL_BAD_ALLOC, "eglCreateSyncKHR");
      return NULL;
   }
   if (!_eglInitSync(&sync->base, disp, type, attrib_list)) {
      free(sync);
      return NULL;
   }
   switch (type) {
   case EGL_SYNC_FENCE_KHR: {
      struct sym_egl_context *ctx = sym_egl_context(_eglGetCurrentContext());
      if (!ctx) {
         _eglError(EGL_BAD_MATCH, "eglCreateSyncKHR: no current context");
         free(sync);
         return NULL;
      }
      st_context_flush(ctx->st, 0, &sync->fence, NULL, NULL);
      if (!sync->fence)   /* nothing pending: signalled at once */
         sync->base.SyncStatus = EGL_SIGNALED_KHR;
      break;
   }
   case EGL_SYNC_REUSABLE_KHR:
      if (mtx_init(&sync->mutex, mtx_plain) != thrd_success ||
          cnd_init(&sync->cond) != thrd_success) {
         _eglError(EGL_BAD_ACCESS, "eglCreateSyncKHR");
         free(sync);
         return NULL;
      }
      sync->base.SyncStatus = EGL_UNSIGNALED_KHR;
      break;
   default:
      _eglError(EGL_BAD_ATTRIBUTE, "eglCreateSyncKHR");
      free(sync);
      return NULL;
   }
   p_atomic_set(&sync->refcount, 1);
   return &sync->base;
}

static EGLBoolean
sym_destroy_sync(_EGLDisplay *disp, _EGLSync *s)
{
   struct sym_egl_sync *sync = sym_egl_sync(s);
   if (s->Type == EGL_SYNC_REUSABLE_KHR && s->SyncStatus == EGL_UNSIGNALED_KHR) {
      mtx_lock(&sync->mutex);
      s->SyncStatus = EGL_SIGNALED_KHR;    /* unblock every waiter before the object goes */
      cnd_broadcast(&sync->cond);
      mtx_unlock(&sync->mutex);
   }
   sym_unref_sync(disp, sync);
   return EGL_TRUE;
}

static EGLint
sym_client_wait_sync(_EGLDisplay *disp, _EGLSync *s, EGLint flags, EGLTime timeout)
{
   struct sym_egl_sync *sync = sym_egl_sync(s);
   struct pipe_screen *screen = sym_egl_display(disp)->disp->fscreen->screen;
   EGLint ret = EGL_CONDITION_SATISFIED_KHR;
   p_atomic_inc(&sync->refcount);

   if (flags & EGL_SYNC_FLUSH_COMMANDS_BIT_KHR) {
      struct sym_egl_context *ctx = sym_egl_context(_eglGetCurrentContext());
      if (ctx)
         st_context_flush(ctx->st, 0, NULL, NULL, NULL);
   }
   switch (s->Type) {
   case EGL_SYNC_FENCE_KHR:
      if (s->SyncStatus != EGL_SIGNALED_KHR) {
         if (screen->fence_finish(screen, NULL, sync->fence, timeout == EGL_FOREVER_KHR ? OS_TIMEOUT_INFINITE : timeout))
            s->SyncStatus = EGL_SIGNALED_KHR;
         else
            ret = EGL_TIMEOUT_EXPIRED_KHR;
      }
      break;
   case EGL_SYNC_REUSABLE_KHR:
      mtx_lock(&sync->mutex);
      if (s->SyncStatus != EGL_SIGNALED_KHR) {
         if (timeout == EGL_FOREVER_KHR) {
            while (s->SyncStatus != EGL_SIGNALED_KHR)
               cnd_wait(&sync->cond, &sync->mutex);
         } else {
            const int64_t deadline = os_time_get_nano() + (int64_t)timeout;
            while (s->SyncStatus != EGL_SIGNALED_KHR) {
               const int64_t now = os_time_get_nano();
               if (now >= deadline) {
                  ret = EGL_TIMEOUT_EXPIRED_KHR;
                  break;
               }
               const int64_t left = deadline - now;
               struct timespec ts;
               timespec_get(&ts, TIME_UTC);
               ts.tv_sec += left / 1000000000LL;
               ts.tv_nsec += left % 1000000000LL;
               if (ts.tv_nsec >= 1000000000L) {
                  ts.tv_sec++;
                  ts.tv_nsec -= 1000000000L;
               }
               cnd_timedwait(&sync->cond, &sync->mutex, &ts);
            }
         }
      }
      mtx_unlock(&sync->mutex);
      break;
   default:
      ret = EGL_FALSE;
      break;
   }
   sym_unref_sync(disp, sync);
   return ret;
}

static EGLBoolean
sym_signal_sync(_EGLDisplay *disp, _EGLSync *s, EGLenum mode)
{
   (void)disp;
   struct sym_egl_sync *sync = sym_egl_sync(s);
   if (s->Type != EGL_SYNC_REUSABLE_KHR)
      return _eglError(EGL_BAD_MATCH, "eglSignalSyncKHR");
   if (mode != EGL_SIGNALED_KHR && mode != EGL_UNSIGNALED_KHR)
      return _eglError(EGL_BAD_ATTRIBUTE, "eglSignalSyncKHR");
   mtx_lock(&sync->mutex);
   s->SyncStatus = mode;
   if (mode == EGL_SIGNALED_KHR)
      cnd_broadcast(&sync->cond);
   mtx_unlock(&sync->mutex);
   return EGL_TRUE;
}

static EGLint
sym_server_wait_sync(_EGLDisplay *disp, _EGLSync *s)
{
   /* one GPU queue per process: a server-side wait is a client wait */
   sym_client_wait_sync(disp, s, 0, EGL_FOREVER_KHR);
   return EGL_TRUE;
}

const _EGLDriver _eglDriver = {
   .Initialize = sym_initialize,
   .Terminate = sym_terminate,
   .CreateContext = sym_egl_create_context,
   .DestroyContext = sym_egl_destroy_context,
   .MakeCurrent = sym_make_current,
   .CreateWindowSurface = sym_create_window_surface,
   .CreatePixmapSurface = sym_create_pixmap_surface,
   .CreatePbufferSurface = sym_create_pbuffer_surface,
   .DestroySurface = sym_destroy_surface,
   .SwapBuffers = sym_swap_buffers,
   .QuerySurface = sym_query_surface,
   .CreateSyncKHR = sym_create_sync,
   .DestroySyncKHR = sym_destroy_sync,
   .ClientWaitSyncKHR = sym_client_wait_sync,
   .SignalSyncKHR = sym_signal_sync,
   .WaitSyncKHR = sym_server_wait_sync,
   .CreateImageKHR = sym_create_image,
   .DestroyImageKHR = sym_destroy_image,
   .WaitClient = sym_wait_client,
   .WaitNative = sym_wait_native,
};
