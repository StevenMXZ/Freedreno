/*
 * Copyright © 2013 Keith Packard
 * Copyright © 2015 Boyan Ding
 *
 * Permission to use, copy, modify, distribute, and sell this software and its
 * documentation for any purpose is hereby granted without fee, provided that
 * the above copyright notice appear in all copies and that both that copyright
 * notice and this permission notice appear in supporting documentation, and
 * that the name of the copyright holders not be used in advertising or
 * publicity pertaining to distribution without specific,
 * written prior permission.  The copyright holders make no representations
 * about the suitability of this software for any purpose.  It is provided "as
 * is" without express or implied warranty.
 *
 * THE COPYRIGHT HOLDERS DISCLAIM ALL WARRANTIES WITH REGARD TO THIS SOFTWARE,
 * INCLUDING ALL IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS, IN NO
 * EVENT SHALL THE COPYRIGHT HOLDERS BE LIABLE FOR ANY SPECIAL, INDIRECT OR
 * CONSEQUENTIAL DAMAGES OR ANY DAMAGES WHATSOEVER RESULTING FROM LOSS OF USE,
 * DATA OR PROFITS, WHETHER IN AN ACTION OF CONTRACT, NEGLIGENCE OR OTHER
 * TORTIOUS ACTION, ARISING OUT OF OR IN CONNECTION WITH THE USE OR PERFORMANCE
 * OF THIS SOFTWARE.
 */

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>
#include <string.h>

#include <xcb/xcb.h>
#include <xcb/xcbext.h>
#include <xcb/dri3.h>
#include <xcb/present.h>

#include <X11/Xlib-xcb.h>

#include "loader_dri_helper.h"
#include "loader_dri3_helper.h"
#include "loader_dri3_present.h"
#include "pipe/p_screen.h"
#include "util/log.h"
#include "util/macros.h"
#include "util/simple_mtx.h"
#include "drm-uapi/drm_fourcc.h"
#include "dri_drawable.h"
#include "dri_screen.h"
#include "dri_util.h"

#define LUDASHI_PRESENT_CAP_ACQUIRE_FENCE_FD (1u << 16)
#define LUDASHI_PRESENT_PIXMAP_WITH_FENCE_OPCODE 0x70

#include "util/detect_os.h"

#if DETECT_OS_ANDROID
#include <dlfcn.h>
#include <errno.h>
#include <poll.h>
#include <stddef.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <stdatomic.h>

enum {
   FD_DX_OP_CREATE = 1,
   FD_DX_OP_DESTROY = 2,
   FD_DX_OP_PRESENT = 3,
   FD_DX_OP_COMPLETE = 4,
   FD_DX_OP_RESET = 5,
   FD_DX_VK_FORMAT_R8G8B8A8_UNORM = 37,
};

static struct {
   bool init;
   bool ok;
   int (*recv_handle)(int fd, void **out);
   int (*send_handle)(const void *ahb, int fd);
   void (*release)(void *ahb);
} dx_ahb_api;

static atomic_uint dx_next_swapchain_id = 1;

static bool
dx_load_ahb_api(void)
{
   if (dx_ahb_api.init)
      return dx_ahb_api.ok;
   dx_ahb_api.init = true;
   void *lib = dlopen("libandroid.so", RTLD_LAZY | RTLD_NOLOAD);
   if (!lib)
      lib = dlopen("libandroid.so", RTLD_LAZY);
   if (!lib)
      return false;
   dx_ahb_api.recv_handle = (int (*)(int, void **))dlsym(lib, "AHardwareBuffer_recvHandleFromUnixSocket");
   dx_ahb_api.send_handle = (int (*)(const void *, int))dlsym(lib, "AHardwareBuffer_sendHandleToUnixSocket");
   dx_ahb_api.release = (void (*)(void *))dlsym(lib, "AHardwareBuffer_release");
   dx_ahb_api.ok = dx_ahb_api.recv_handle && dx_ahb_api.send_handle && dx_ahb_api.release;
   return dx_ahb_api.ok;
}

static inline bool
dx_active(const struct loader_dri3_drawable *draw)
{
   return draw->dx_fd >= 0 && !draw->dx_disabled;
}

static inline void dx_w32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static inline void dx_w64(uint8_t *p, uint64_t v) { memcpy(p, &v, 8); }
static inline uint32_t dx_r32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }

static bool
dx_send_pkt(int fd, const void *buf, size_t len, int attach_fd)
{
   struct iovec iov = { .iov_base = (void *)buf, .iov_len = len };
   struct msghdr msg = { .msg_iov = &iov, .msg_iovlen = 1 };
   union {
      char buf[CMSG_SPACE(sizeof(int))];
      struct cmsghdr align;
   } ctrl;
   if (attach_fd >= 0) {
      memset(&ctrl, 0, sizeof(ctrl));
      msg.msg_control = ctrl.buf;
      msg.msg_controllen = sizeof(ctrl.buf);
      struct cmsghdr *cmsg = CMSG_FIRSTHDR(&msg);
      cmsg->cmsg_level = SOL_SOCKET;
      cmsg->cmsg_type = SCM_RIGHTS;
      cmsg->cmsg_len = CMSG_LEN(sizeof(int));
      memcpy(CMSG_DATA(cmsg), &attach_fd, sizeof(int));
   }
   ssize_t n;
   do {
      n = sendmsg(fd, &msg, MSG_NOSIGNAL);
   } while (n < 0 && errno == EINTR);
   return n == (ssize_t)len;
}

static void
dx_open(struct loader_dri3_drawable *draw)
{
   draw->dx_fd = -1;
   draw->dx_created = false;
   draw->dx_disabled = false;
   draw->dx_needs_reset = false;
   draw->dx_present_id = 0;
   if (draw->type != LOADER_DRI3_DRAWABLE_WINDOW)
      return;
   const char *env = getenv("FREEDRENO_DISPLAYX");
   if (!env || strcmp(env, "1") != 0)
      return;
   if (!dx_load_ahb_api())
      return;
   int fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
   if (fd < 0)
      return;
   struct sockaddr_un addr;
   memset(&addr, 0, sizeof(addr));
   addr.sun_family = AF_UNIX;
   memcpy(addr.sun_path + 1, "displayx", 8);
   socklen_t len = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1 + 8);
   if (connect(fd, (struct sockaddr *)&addr, len) != 0) {
      close(fd);
      return;
   }
   draw->dx_fd = fd;
   uint32_t raw_id = atomic_fetch_add(&dx_next_swapchain_id, 1);
   draw->dx_swapchain_id = (uint8_t)((raw_id % 255) + 1);
}

static void
dx_teardown(struct loader_dri3_drawable *draw)
{
   if (draw->dx_created && draw->dx_fd >= 0) {
      uint8_t pkt[5];
      dx_w32(pkt, FD_DX_OP_DESTROY);
      pkt[4] = draw->dx_swapchain_id;
      dx_send_pkt(draw->dx_fd, pkt, sizeof(pkt), -1);
   }
   draw->dx_created = false;
   draw->dx_needs_reset = false;
}

static void
dx_disable(struct loader_dri3_drawable *draw)
{
   dx_teardown(draw);
   if (draw->dx_fd >= 0) {
      close(draw->dx_fd);
      draw->dx_fd = -1;
   }
   draw->dx_disabled = true;
}

static void
dx_release_ahb(void **ahb_ptr)
{
   if (*ahb_ptr) {
      if (dx_ahb_api.release)
         dx_ahb_api.release(*ahb_ptr);
      *ahb_ptr = NULL;
   }
}

static int
dx_drain(struct loader_dri3_drawable *draw, int timeout_ms)
{
   if (!dx_active(draw))
      return -1;
   struct pollfd pfd = { .fd = draw->dx_fd, .events = POLLIN };
   int rc;
   do {
      rc = poll(&pfd, 1, timeout_ms);
   } while (rc < 0 && errno == EINTR);
   if (rc == 0)
      return 0;
   if (rc < 0 || (pfd.revents & (POLLERR | POLLHUP | POLLNVAL))) {
      dx_disable(draw);
      return -1;
   }
   uint8_t buf[512];
   ssize_t n;
   do {
      n = recv(draw->dx_fd, buf, sizeof(buf), MSG_DONTWAIT);
   } while (n < 0 && errno == EINTR);
   if (n < 0) {
      if (errno == EAGAIN || errno == EWOULDBLOCK)
         return 0;
      dx_disable(draw);
      return -1;
   }
   if (n < 5) {
      dx_disable(draw);
      return -1;
   }
   uint32_t op = dx_r32(buf);
   if (op == FD_DX_OP_COMPLETE && n >= 8) {
      uint32_t count = dx_r32(buf + 4);
      size_t off = 8;
      for (uint32_t c = 0; c < count && off + 13 <= (size_t)n; ++c) {
         uint8_t sid = buf[off];
         uint32_t idx_count = dx_r32(buf + off + 9);
         off += 13;
         if (off + (size_t)idx_count * 4 > (size_t)n)
            break;
         if (sid == draw->dx_swapchain_id) {
            for (uint32_t j = 0; j < idx_count; ++j) {
               uint32_t slot = dx_r32(buf + off + j * 4);
               if (slot < LOADER_DRI3_MAX_BACK) {
                  struct loader_dri3_buffer *b = draw->buffers[LOADER_DRI3_BACK_ID(slot)];
                  if (b) {
                     b->busy = false;
                     if (b->last_swap > draw->recv_sbc)
                        draw->recv_sbc = b->last_swap;
                  }
               }
            }
         }
         off += (size_t)idx_count * 4;
      }
      return 1;
   } else if (op == FD_DX_OP_RESET) {
      if (buf[4] == draw->dx_swapchain_id) {
         draw->dx_needs_reset = true;
         for (int i = 0; i < LOADER_DRI3_MAX_BACK; ++i) {
            struct loader_dri3_buffer *b = draw->buffers[LOADER_DRI3_BACK_ID(i)];
            if (b)
               b->busy = false;
         }
      }
      return 1;
   }
   return 1;
}
#else
static inline bool dx_active(const struct loader_dri3_drawable *draw) { (void)draw; return false; }
static inline void dx_open(struct loader_dri3_drawable *draw) { draw->dx_fd = -1; }
static inline void dx_teardown(struct loader_dri3_drawable *draw) { (void)draw; }
static inline void dx_disable(struct loader_dri3_drawable *draw) { (void)draw; }
static inline void dx_release_ahb(void **ahb_ptr) { *ahb_ptr = NULL; }
static inline int dx_drain(struct loader_dri3_drawable *draw, int timeout_ms) { (void)draw; (void)timeout_ms; return -1; }
#endif

/**
 * A cached blit context.
 */
struct loader_dri3_blit_context {
   simple_mtx_t mtx;
   struct dri_context *ctx;
   struct dri_screen *cur_screen;
   const __DRIcoreExtension *core;
};

/* For simplicity we maintain the cache only for a single screen at a time */
static struct loader_dri3_blit_context blit_context = {
   SIMPLE_MTX_INITIALIZER, NULL
};

static void
dri3_flush_present_events(struct loader_dri3_drawable *draw);

static struct loader_dri3_buffer *
dri3_find_back_alloc(struct loader_dri3_drawable *draw);

static struct loader_dri3_buffer *
dri3_alloc_render_buffer(struct loader_dri3_drawable *draw, unsigned int fourcc,
                         int width, int height, int depth);

static void
dri3_set_render_buffer(struct loader_dri3_drawable *draw, int buf_id,
                       struct loader_dri3_buffer *buffer);

#if DETECT_OS_ANDROID
static bool
dx_ensure_swapchain(struct loader_dri3_drawable *draw)
{
   if (!dx_active(draw))
      return false;

   uint32_t mode = draw->swap_interval > 0 ? 2u : 1u; /* FIFO=2, MAILBOX=1 */
   if (draw->dx_created &&
       (draw->dx_needs_reset ||
        draw->dx_width != (uint32_t)draw->width ||
        draw->dx_height != (uint32_t)draw->height ||
        draw->dx_present_mode != mode)) {
      dx_teardown(draw);
   }
   if (draw->dx_created)
      return true;

   for (int i = 0; i < LOADER_DRI3_MAX_BACK; ++i) {
      int id = LOADER_DRI3_BACK_ID(i);
      struct loader_dri3_buffer *b = draw->buffers[id];
      if (!b) {
         b = dri3_alloc_render_buffer(draw, draw->back_format,
                                      draw->width, draw->height, draw->depth);
         if (!b || !b->dx_ahb)
            return false;
         dri3_set_render_buffer(draw, id, b);
      } else if (!b->dx_ahb) {
         return false;
      }
   }

   uint8_t pkt[25];
   dx_w32(pkt + 0, FD_DX_OP_CREATE);
   pkt[4] = draw->dx_swapchain_id;
   dx_w32(pkt + 5, (uint32_t)LOADER_DRI3_MAX_BACK);
   dx_w32(pkt + 9, (uint32_t)draw->drawable);
   dx_w32(pkt + 13, mode);
   dx_w32(pkt + 17, FD_DX_VK_FORMAT_R8G8B8A8_UNORM);
   dx_w32(pkt + 21, 0u);
   if (!dx_send_pkt(draw->dx_fd, pkt, sizeof(pkt), -1))
      return false;

   for (int i = 0; i < LOADER_DRI3_MAX_BACK; ++i) {
      struct loader_dri3_buffer *b = draw->buffers[LOADER_DRI3_BACK_ID(i)];
      if (dx_ahb_api.send_handle(b->dx_ahb, draw->dx_fd) != 0)
         return false;
   }

   draw->dx_created = true;
   draw->dx_needs_reset = false;
   draw->dx_width = (uint32_t)draw->width;
   draw->dx_height = (uint32_t)draw->height;
   draw->dx_present_mode = mode;
   return true;
}

static bool
dx_present_back(struct loader_dri3_drawable *draw,
                struct loader_dri3_buffer *back,
                int *acquire_fd)
{
   int slot = -1;
   for (int i = 0; i < LOADER_DRI3_MAX_BACK; ++i) {
      if (draw->buffers[LOADER_DRI3_BACK_ID(i)] == back) {
         slot = i;
         break;
      }
   }
   if (slot < 0)
      return false;

   uint8_t pkt[17];
   dx_w32(pkt + 0, FD_DX_OP_PRESENT);
   pkt[4] = draw->dx_swapchain_id;
   dx_w32(pkt + 5, (uint32_t)slot);
   dx_w64(pkt + 9, ++draw->dx_present_id);
   bool ok = dx_send_pkt(draw->dx_fd, pkt, sizeof(pkt), *acquire_fd);
   if (*acquire_fd >= 0) {
      close(*acquire_fd);
      *acquire_fd = -1;
   }
   return ok;
}
#else
static inline bool dx_ensure_swapchain(struct loader_dri3_drawable *draw) { (void)draw; return false; }
static inline bool dx_present_back(struct loader_dri3_drawable *draw, struct loader_dri3_buffer *back, int *acquire_fd) { (void)draw; (void)back; (void)acquire_fd; return false; }
#endif

static bool
dri3_wait_for_event_locked(struct loader_dri3_drawable *draw,
                           unsigned *full_sequence);

static xcb_screen_t *
get_screen_for_root(xcb_connection_t *conn, xcb_window_t root)
{
   xcb_screen_iterator_t screen_iter =
   xcb_setup_roots_iterator(xcb_get_setup(conn));

   for (; screen_iter.rem; xcb_screen_next (&screen_iter)) {
      if (screen_iter.data->root == root)
         return screen_iter.data;
   }

   return NULL;
}

/* Error checking helpers for xcb_ functions. Use it to avoid late
 * error handling
 */
__attribute__((format(printf, 3, 4)))
static bool _check_xcb_error(xcb_connection_t *conn, xcb_void_cookie_t cookie, const char *fmt, ...) {
   xcb_generic_error_t *error;

   if ((error = xcb_request_check(conn, cookie))) {
      va_list args;
      va_start(args, fmt);
      mesa_loge_v(fmt, args);
      mesa_loge("X error: %d\n", error->error_code);
      va_end(args);
      free(error);
      return false;
   }
   return true;
}
#define check_xcb_error(cookie, name) _check_xcb_error(draw->conn, cookie, "%s:%d %s failed", __func__, __LINE__, name)

static xcb_visualtype_t *
get_xcb_visualtype_for_depth(struct loader_dri3_drawable *draw, int depth)
{
   xcb_visualtype_iterator_t visual_iter;
   xcb_screen_t *screen = draw->screen;
   xcb_depth_iterator_t depth_iter;

   if (!screen)
      return NULL;

   depth_iter = xcb_screen_allowed_depths_iterator(screen);
   for (; depth_iter.rem; xcb_depth_next(&depth_iter)) {
      if (depth_iter.data->depth != depth)
         continue;

      visual_iter = xcb_depth_visuals_iterator(depth_iter.data);
      if (visual_iter.rem)
         return visual_iter.data;
   }

   return NULL;
}

/* Sets the adaptive sync window property state. */
static void
set_adaptive_sync_property(xcb_connection_t *conn, xcb_drawable_t drawable,
                           uint32_t state)
{
   static char const name[] = "_VARIABLE_REFRESH";
   xcb_intern_atom_cookie_t cookie;
   xcb_intern_atom_reply_t* reply;
   xcb_void_cookie_t check;

   cookie = xcb_intern_atom(conn, 0, strlen(name), name);
   reply = xcb_intern_atom_reply(conn, cookie, NULL);
   if (reply == NULL)
      return;

   if (state)
      check = xcb_change_property_checked(conn, XCB_PROP_MODE_REPLACE,
                                          drawable, reply->atom,
                                          XCB_ATOM_CARDINAL, 32, 1, &state);
   else
      check = xcb_delete_property_checked(conn, drawable, reply->atom);

   xcb_discard_reply(conn, check.sequence);
   free(reply);
}

/* Get red channel mask for given drawable at given depth. */
static unsigned int
dri3_get_red_mask_for_depth(struct loader_dri3_drawable *draw, int depth)
{
   xcb_visualtype_t *visual = get_xcb_visualtype_for_depth(draw, depth);

   if (visual)
      return visual->red_mask;

   return 0;
}

/**
 * Get and lock (for use with the current thread) a dri context associated
 * with the drawable's dri screen. The context is intended to be used with
 * the dri image extension's blitImage method.
 *
 * \param draw[in]  Pointer to the drawable whose dri screen we want a
 * dri context for.
 * \return A dri context or NULL if context creation failed.
 *
 * When the caller is done with the context (even if the context returned was
 * NULL), the caller must call loader_dri3_blit_context_put.
 */
static struct dri_context *
loader_dri3_blit_context_get(struct loader_dri3_drawable *draw)
{
   simple_mtx_lock(&blit_context.mtx);

   if (blit_context.ctx && blit_context.cur_screen != draw->dri_screen_render_gpu) {
      driDestroyContext(blit_context.ctx);
      blit_context.ctx = NULL;
   }

   if (!blit_context.ctx) {
      blit_context.ctx = driCreateNewContext(draw->dri_screen_render_gpu,
                                             NULL, NULL, NULL, true);
      blit_context.cur_screen = draw->dri_screen_render_gpu;
   }

   return blit_context.ctx;
}

/**
 * Release (for use with other threads) a dri context previously obtained using
 * loader_dri3_blit_context_get.
 */
static void
loader_dri3_blit_context_put(void)
{
   simple_mtx_unlock(&blit_context.mtx);
}

/**
 * Blit (parts of) the contents of a DRI image to another dri image
 *
 * \param draw[in]  Pointer to the drawable whose dri screen we want a
 * dri context for.
 * \return A dri context or NULL if context creation failed.
 *
 * When the caller is done with the context (even if the context returned was
 * NULL), the caller must call loader_dri3_blit_context_put.
 */
static bool
loader_dri3_blit_image(struct loader_dri3_drawable *draw,
                       struct dri_image *dst, struct dri_image *src,
                       int dstx0, int dsty0, int width, int height,
                       int srcx0, int srcy0, int flush_flag)
{
   struct dri_context *dri_context;
   bool use_blit_context = false;

   dri_context = draw->vtable->get_dri_context(draw);

   if (!dri_context || !draw->vtable->in_current_context(draw)) {
      dri_context = loader_dri3_blit_context_get(draw);
      use_blit_context = true;
      flush_flag |= __BLIT_FLAG_FLUSH;
   }

   if (dri_context)
      dri2_blit_image(dri_context, dst, src, dstx0, dsty0,
                     width, height, srcx0, srcy0,
                     width, height, flush_flag);

   if (use_blit_context)
      loader_dri3_blit_context_put();

   return dri_context != NULL;
}

/* Without DRI3 FenceFromFD there is no fence to reset, trigger or hand to the
 * server, so the three producer-side calls collapse to nothing.
 */
static inline void
dri3_fence_reset(UNUSED xcb_connection_t *c,
                 UNUSED struct loader_dri3_buffer *buffer)
{
}

static inline void
dri3_fence_set(UNUSED struct loader_dri3_buffer *buffer)
{
}

static inline void
dri3_fence_trigger(UNUSED xcb_connection_t *c,
                   UNUSED struct loader_dri3_buffer *buffer)
{
}

/* The fence answered two questions, and each needs its own answer now:
 *
 *  - "is the server done with the CopyArea I asked for?" Requests execute in
 *    order, so a reply to any later request proves it. Hence the round-trip.
 *
 *  - "has the server let go of a buffer I presented?" Only PresentIdleNotify
 *    says so, and that already clears buffer->busy.
 *
 * More conservative than the fence it replaces, which was rearmed around each
 * CopyArea and so did not also wait for the pixmap to go idle. That can cost a
 * frame in loader_dri3_copy_sub_buffer(), not on the glXSwapBuffers path.
 */
static void
dri3_fence_await(xcb_connection_t *c, struct loader_dri3_drawable *draw,
                 struct loader_dri3_buffer *buffer)
{
   free(xcb_get_input_focus_reply(c, xcb_get_input_focus(c), NULL));

   if (!draw)
      return;

   mtx_lock(&draw->mtx);
   dri3_flush_present_events(draw);

   /* Pbuffers and pixmaps never go through Present, so they have no event
    * stream to wait on and never set busy in the first place.
    */
   while (buffer->busy && draw->special_event) {
      if (!dri3_wait_for_event_locked(draw, NULL))
         break;
   }
   mtx_unlock(&draw->mtx);
}

static void
dri3_update_max_num_back(struct loader_dri3_drawable *draw)
{
   if (dx_active(draw)) {
      draw->max_num_back = LOADER_DRI3_MAX_BACK;
      return;
   }

   switch (draw->last_present_mode) {
   case XCB_PRESENT_COMPLETE_MODE_FLIP:
   case XCB_PRESENT_COMPLETE_MODE_COPY: {
      if (draw->swap_interval == 0)
         draw->max_num_back = 4;
      else
         draw->max_num_back = 3;

      assert(draw->max_num_back <= LOADER_DRI3_MAX_BACK);
      break;
   }

   case XCB_PRESENT_COMPLETE_MODE_SKIP:
      break;

   default:
      draw->max_num_back = 2;
   }
}

void
loader_dri3_set_swap_interval(struct loader_dri3_drawable *draw, int interval)
{
   /* Wait all previous swap done before changing swap interval.
    *
    * This is for preventing swap out of order in the following cases:
    *   1. Change from sync swap mode (>0) to async mode (=0), so async swap occurs
    *      before previous pending sync swap.
    *   2. Change from value A to B and A > B, so the target_msc for the previous
    *      pending swap may be bigger than newer swap.
    *
    * PS. changing from value A to B and A < B won't cause swap out of order but
    * may still gets wrong target_msc value at the beginning.
    */
   if (draw->swap_interval != interval)
      loader_dri3_swapbuffer_barrier(draw);

   draw->swap_interval = interval;
}

static void
dri3_set_render_buffer(struct loader_dri3_drawable *draw, int buf_id,
                       struct loader_dri3_buffer *buffer)
{
   if (buf_id != LOADER_DRI3_FRONT_ID && !draw->buffers[buf_id])
      draw->cur_num_back++;

   draw->buffers[buf_id] = buffer;
}

/** dri3_free_render_buffer
 *
 * Free everything associated with one render buffer including pixmap, fence
 * stuff and the driver image
 */
static void
dri3_free_render_buffer(struct loader_dri3_drawable *draw,
                        int buf_id)
{
   struct loader_dri3_buffer *buffer = draw->buffers[buf_id];

   if (!buffer)
      return;

   dx_release_ahb(&buffer->dx_ahb);
   if (buffer->own_pixmap)
      xcb_free_pixmap(draw->conn, buffer->pixmap);
   dri2_destroy_image(buffer->image);
   if (buffer->linear_buffer)
      dri2_destroy_image(buffer->linear_buffer);
   free(buffer);

   draw->buffers[buf_id] = NULL;

   if (buf_id != LOADER_DRI3_FRONT_ID)
      draw->cur_num_back--;
}

void
loader_dri3_drawable_fini(struct loader_dri3_drawable *draw)
{
   int i;

   dx_disable(draw);
   driDestroyDrawable(draw->dri_drawable);

   for (i = 0; i < ARRAY_SIZE(draw->buffers); i++)
      dri3_free_render_buffer(draw, i);

   if (draw->special_event) {
      xcb_void_cookie_t cookie =
         xcb_present_select_input_checked(draw->conn, draw->eid, draw->drawable,
                                          XCB_PRESENT_EVENT_MASK_NO_EVENT);

      xcb_discard_reply(draw->conn, cookie.sequence);
      xcb_unregister_for_special_event(draw->conn, draw->special_event);
   }

   cnd_destroy(&draw->event_cnd);
   mtx_destroy(&draw->mtx);
}

int
loader_dri3_drawable_init(xcb_connection_t *conn,
                          xcb_drawable_t drawable,
                          enum loader_dri3_drawable_type type,
                          struct dri_screen *dri_screen_render_gpu,
                          struct dri_screen *dri_screen_display_gpu,
                          bool multiplanes_available,
                          bool prefer_back_buffer_reuse,
                          const struct dri_config *dri_config,
                          const struct loader_dri3_vtable *vtable,
                          struct loader_dri3_drawable *draw)
{
   xcb_get_geometry_cookie_t cookie;
   xcb_get_geometry_reply_t *reply;
   xcb_generic_error_t *error;

   draw->conn = conn;
   draw->vtable = vtable;
   draw->drawable = drawable;
   draw->type = type;
   draw->dri_screen_render_gpu = dri_screen_render_gpu;
   draw->dri_screen_display_gpu = dri_screen_display_gpu;
   draw->multiplanes_available = multiplanes_available;
   draw->prefer_back_buffer_reuse = prefer_back_buffer_reuse;
   draw->queries_buffer_age = false;

   draw->have_back = 0;
   draw->have_fake_front = 0;
   draw->first_init = true;
   draw->adaptive_sync = false;
   draw->adaptive_sync_active = false;
   draw->block_on_depleted_buffers = false;

   draw->cur_blit_source = -1;
   draw->back_format = DRM_FORMAT_INVALID;
   mtx_init(&draw->mtx, mtx_plain);
   cnd_init(&draw->event_cnd);

   {
      unsigned char adaptive_sync = 0;
      unsigned char block_on_depleted_buffers = 0;

      dri2GalliumConfigQueryb(draw->dri_screen_render_gpu,
                                      "adaptive_sync",
                                      &adaptive_sync);

      draw->adaptive_sync = adaptive_sync;

      dri2GalliumConfigQueryb(draw->dri_screen_render_gpu,
                                      "block_on_depleted_buffers",
                                      &block_on_depleted_buffers);

      draw->block_on_depleted_buffers = block_on_depleted_buffers;
   }

   if (!draw->adaptive_sync)
      set_adaptive_sync_property(conn, draw->drawable, false);

   draw->swap_interval = dri_get_initial_swap_interval(draw->dri_screen_render_gpu);

   dx_open(draw);
   dri3_update_max_num_back(draw);

   /* Create a new drawable */
   draw->dri_drawable = dri_create_drawable(dri_screen_render_gpu, dri_config,
                                            type == LOADER_DRI3_DRAWABLE_PIXMAP, draw);

   if (!draw->dri_drawable)
      return 1;

   if (draw->type == LOADER_DRI3_DRAWABLE_WINDOW) {
      xcb_present_query_capabilities_cookie_t caps_cookie =
         xcb_present_query_capabilities(draw->conn, draw->drawable);
      xcb_present_query_capabilities_reply_t *caps_reply =
         xcb_present_query_capabilities_reply(draw->conn, caps_cookie, NULL);
      if (caps_reply) {
         if (caps_reply->capabilities & LUDASHI_PRESENT_CAP_ACQUIRE_FENCE_FD)
            draw->dri_drawable->wants_acquire_fence = true;
         free(caps_reply);
      }
   }

   cookie = xcb_get_geometry(draw->conn, draw->drawable);
   reply = xcb_get_geometry_reply(draw->conn, cookie, &error);
   if (reply == NULL || error != NULL) {
      driDestroyDrawable(draw->dri_drawable);
      return 1;
   }

   draw->screen = get_screen_for_root(draw->conn, reply->root);
   draw->width = reply->width;
   draw->height = reply->height;
   draw->depth = reply->depth;
   draw->vtable->set_drawable_size(draw, draw->width, draw->height);
   free(reply);

   /*
    * Make sure server has the same swap interval we do for the new
    * drawable.
    */
   loader_dri3_set_swap_interval(draw, draw->swap_interval);

   return 0;
}

/* XXX this belongs in presentproto */
#ifndef PresentWindowDestroyed
#define PresentWindowDestroyed (1 << 0)
#endif
/*
 * Process one Present event
 */
static bool
dri3_handle_present_event(struct loader_dri3_drawable *draw,
                          xcb_present_generic_event_t *ge)
{
   switch (ge->evtype) {
   case XCB_PRESENT_EVENT_CONFIGURE_NOTIFY: {
      xcb_present_configure_notify_event_t *ce = (void *) ge;
      if (ce->pixmap_flags & PresentWindowDestroyed) {
         free(ge);
         return false;
      }

      draw->width = ce->width;
      draw->height = ce->height;
      draw->vtable->set_drawable_size(draw, draw->width, draw->height);
      dri_invalidate_drawable(draw->dri_drawable);
      break;
   }
   case XCB_PRESENT_EVENT_COMPLETE_NOTIFY: {
      xcb_present_complete_notify_event_t *ce = (void *) ge;

      /* Compute the processed SBC number from the received 32-bit serial number
       * merged with the upper 32-bits of the sent 64-bit serial number while
       * checking for wrap.
       */
      if (ce->kind == XCB_PRESENT_COMPLETE_KIND_PIXMAP) {
         uint64_t recv_sbc = (draw->send_sbc & 0xffffffff00000000LL) | ce->serial;

         /* Only assume wraparound if that results in exactly the previous
          * SBC + 1, otherwise ignore received SBC > sent SBC (those are
          * probably from a previous loader_dri3_drawable instance) to avoid
          * calculating bogus target MSC values in loader_dri3_swap_buffers_msc.
          * Since events can be received out of order, don't let recv_sbc go
          * back unless for wraparound.
          */
         if (recv_sbc <= draw->send_sbc && draw->recv_sbc <= recv_sbc)
            draw->recv_sbc = recv_sbc;
         else if (recv_sbc == (draw->recv_sbc + 0x100000001ULL))
            draw->recv_sbc = recv_sbc - 0x100000000ULL;

         /* When moving from flip to copy, we assume that we can allocate in
          * a more optimal way if we don't need to cater for the display
          * controller.
          */
         if (ce->mode == XCB_PRESENT_COMPLETE_MODE_COPY &&
             draw->last_present_mode == XCB_PRESENT_COMPLETE_MODE_FLIP) {
            for (int b = 0; b < ARRAY_SIZE(draw->buffers); b++) {
               if (draw->buffers[b])
                  draw->buffers[b]->reallocate = true;
            }
         }

         /* If the server tells us that our allocation is suboptimal, we
          * reallocate once.
          */
         if (ce->mode == XCB_PRESENT_COMPLETE_MODE_SUBOPTIMAL_COPY &&
             draw->last_present_mode != ce->mode) {
            for (int b = 0; b < ARRAY_SIZE(draw->buffers); b++) {
               if (draw->buffers[b])
                  draw->buffers[b]->reallocate = true;
            }
         }
         draw->last_present_mode = ce->mode;

         draw->ust = ce->ust;
         draw->msc = ce->msc;
      } else if (ce->serial == draw->eid) {
         draw->notify_ust = ce->ust;
         draw->notify_msc = ce->msc;
      }
      break;
   }
   case XCB_PRESENT_EVENT_IDLE_NOTIFY: {
      xcb_present_idle_notify_event_t *ie = (void *) ge;
      int b;

      for (b = 0; b < ARRAY_SIZE(draw->buffers); b++) {
         struct loader_dri3_buffer *buf = draw->buffers[b];

         /* No SyncFence XID is available on Winlator. Preserve upstream's
          * stale-event protection by matching the presentation serial.
          */
         if (buf && loader_dri3_idle_matches(buf->pixmap, buf->last_swap,
                                            ie->pixmap, ie->serial, ie->idle_fence))
            buf->busy = 0;
      }
      break;
   }
   }
   free(ge);
   return true;
}

static bool
dri3_wait_for_event_locked(struct loader_dri3_drawable *draw,
                           unsigned *full_sequence)
{
   xcb_generic_event_t *ev;
   xcb_present_generic_event_t *ge;

   xcb_flush(draw->conn);

   /* Only have one thread waiting for events at a time */
   if (draw->has_event_waiter) {
      cnd_wait(&draw->event_cnd, &draw->mtx);
      if (full_sequence)
         *full_sequence = draw->last_special_event_sequence;
      /* Another thread has updated the protected info, so retest. */
      return true;
   } else {
      draw->has_event_waiter = true;
      /* Allow other threads access to the drawable while we're waiting. */
      mtx_unlock(&draw->mtx);
      ev = xcb_wait_for_special_event(draw->conn, draw->special_event);
      mtx_lock(&draw->mtx);
      draw->has_event_waiter = false;
      cnd_broadcast(&draw->event_cnd);
   }
   if (!ev)
      return false;
   draw->last_special_event_sequence = ev->full_sequence;
   if (full_sequence)
      *full_sequence = ev->full_sequence;
   ge = (void *) ev;
   return dri3_handle_present_event(draw, ge);
}

/** loader_dri3_wait_for_msc
 *
 * Get the X server to send an event when the target msc/divisor/remainder is
 * reached.
 */
bool
loader_dri3_wait_for_msc(struct loader_dri3_drawable *draw,
                         int64_t target_msc,
                         int64_t divisor, int64_t remainder,
                         int64_t *ust, int64_t *msc, int64_t *sbc)
{
   xcb_void_cookie_t cookie = xcb_present_notify_msc_checked(draw->conn,
                                                             draw->drawable,
                                                             draw->eid,
                                                             target_msc,
                                                             divisor,
                                                             remainder);
   xcb_generic_error_t *error;
   unsigned full_sequence;

   /* NotifyMSC is the one Present request a minimal server is likely to be
    * missing, and the wait below has no timeout: without the check a server
    * that rejects it would leave the caller blocked on an event that is never
    * coming. Check costs a round-trip, but this call is already a blocking
    * wait for a future frame.
    */
   error = xcb_request_check(draw->conn, cookie);
   if (error) {
      free(error);
      return false;
   }

   mtx_lock(&draw->mtx);

   /* Wait for the event */
   do {
      if (!dri3_wait_for_event_locked(draw, &full_sequence)) {
         mtx_unlock(&draw->mtx);
         return false;
      }
   } while (full_sequence != cookie.sequence || draw->notify_msc < target_msc);

   *ust = draw->notify_ust;
   *msc = draw->notify_msc;
   *sbc = draw->recv_sbc;
   mtx_unlock(&draw->mtx);

   return true;
}

/** loader_dri3_wait_for_sbc
 *
 * Wait for the completed swap buffer count to reach the specified
 * target. Presumably the application knows that this will be reached with
 * outstanding complete events, or we're going to be here awhile.
 */
int
loader_dri3_wait_for_sbc(struct loader_dri3_drawable *draw,
                         int64_t target_sbc, int64_t *ust,
                         int64_t *msc, int64_t *sbc)
{
   /* From the GLX_OML_sync_control spec:
    *
    *     "If <target_sbc> = 0, the function will block until all previous
    *      swaps requested with glXSwapBuffersMscOML for that window have
    *      completed."
    */
   mtx_lock(&draw->mtx);
   if (!target_sbc)
      target_sbc = draw->send_sbc;

   while (draw->recv_sbc < target_sbc) {
      if (!dri3_wait_for_event_locked(draw, NULL)) {
         mtx_unlock(&draw->mtx);
         return 0;
      }
   }

   *ust = draw->ust;
   *msc = draw->msc;
   *sbc = draw->recv_sbc;
   mtx_unlock(&draw->mtx);
   return 1;
}

/** loader_dri3_find_back
 *
 * Find an idle back buffer. If there isn't one, then
 * wait for a present idle notify event from the X server
 */
static int
dri3_find_back(struct loader_dri3_drawable *draw, bool prefer_a_different)
{
   struct loader_dri3_buffer *buffer;
   int b;
   int max_num;
   int best_id = -1;
   uint64_t best_swap = 0;

   mtx_lock(&draw->mtx);

   if (draw->dx_created) {
      while (dx_drain(draw, 0) > 0)
         ;
   } else {
      dri3_flush_present_events(draw);
   }

   if (!prefer_a_different) {
      /* Reuse current back buffer if it's idle */
      buffer = draw->buffers[draw->cur_back];
      if (buffer && !buffer->busy) {
         best_id = draw->cur_back;
         goto unlock;
      }
   }

   /* Check whether we need to reuse the current back buffer as new back.
    * In that case, wait until it's not busy anymore.
    */
   if (draw->cur_blit_source != -1) {
      max_num = 1;
      draw->cur_blit_source = -1;
   } else {
      max_num = LOADER_DRI3_MAX_BACK;
   }

   /* In a DRI_PRIME situation, if prefer_a_different is true, we first try
    * to find an idle buffer that is not the last used one.
    * This is useful if we receive a XCB_PRESENT_EVENT_IDLE_NOTIFY event
    * for a pixmap but it's not actually idle (eg: the DRI_PRIME blit is
    * still in progress).
    * Unigine Superposition hits this and this allows to use 2 back buffers
    * instead of reusing the same one all the time, causing the next frame
    * to wait for the copy to finish.
    */
   int current_back_id = draw->cur_back;
   do {
      /* Find idle buffer with lowest buffer age, or an unallocated slot */
      for (b = 0; b < max_num; b++) {
         int id = LOADER_DRI3_BACK_ID((b + current_back_id) % LOADER_DRI3_MAX_BACK);

         buffer = draw->buffers[id];
         if (buffer) {
            if (!buffer->busy &&
                (!prefer_a_different || id != current_back_id) &&
                (best_id == -1 ||
                 (prefer_a_different ? buffer->last_swap < best_swap
                                     : buffer->last_swap > best_swap))) {
               best_id = id;
               best_swap = buffer->last_swap;
            }
         } else if (best_id == -1 &&
                    draw->cur_num_back < draw->max_num_back) {
            best_id = id;
         }
      }

      /* Prefer re-using the same buffer over blocking */
      if (prefer_a_different && best_id == -1 &&
          draw->buffers[LOADER_DRI3_BACK_ID(current_back_id)] &&
          !draw->buffers[LOADER_DRI3_BACK_ID(current_back_id)]->busy)
         best_id = current_back_id;
   } while (best_id == -1 &&
            (draw->dx_created ? (dx_drain(draw, 5000) > 0)
                              : dri3_wait_for_event_locked(draw, NULL)));

   if (best_id != -1)
      draw->cur_back = best_id;

unlock:
   mtx_unlock(&draw->mtx);
   return best_id;
}

static xcb_gcontext_t
dri3_drawable_gc(struct loader_dri3_drawable *draw)
{
   if (!draw->gc) {
      uint32_t v = 0;
      xcb_create_gc(draw->conn,
                    (draw->gc = xcb_generate_id(draw->conn)),
                    draw->drawable,
                    XCB_GC_GRAPHICS_EXPOSURES,
                    &v);
   }
   return draw->gc;
}


static struct loader_dri3_buffer *
dri3_back_buffer(struct loader_dri3_drawable *draw)
{
   return draw->buffers[LOADER_DRI3_BACK_ID(draw->cur_back)];
}

static struct loader_dri3_buffer *
dri3_front_buffer(struct loader_dri3_drawable *draw)
{
   return draw->buffers[LOADER_DRI3_FRONT_ID];
}

static void
dri3_copy_area(xcb_connection_t *c,
               xcb_drawable_t    src_drawable,
               xcb_drawable_t    dst_drawable,
               xcb_gcontext_t    gc,
               int16_t           src_x,
               int16_t           src_y,
               int16_t           dst_x,
               int16_t           dst_y,
               uint16_t          width,
               uint16_t          height)
{
   xcb_void_cookie_t cookie;

   cookie = xcb_copy_area_checked(c,
                                  src_drawable,
                                  dst_drawable,
                                  gc,
                                  src_x,
                                  src_y,
                                  dst_x,
                                  dst_y,
                                  width,
                                  height);
   xcb_discard_reply(c, cookie.sequence);
}

/**
 * Asks the driver to flush any queued work necessary for serializing with the
 * X command stream, and optionally the slightly more strict requirement of
 * glFlush() equivalence (which would require flushing even if nothing had
 * been drawn to a window system framebuffer, for example).
 */
void
loader_dri3_flush(struct loader_dri3_drawable *draw,
                  unsigned flags,
                  enum __DRI2throttleReason throttle_reason)
{
   /* NEED TO CHECK WHETHER CONTEXT IS NULL */
   struct dri_context *dri_context = draw->vtable->get_dri_context(draw);

   if (dri_context) {
      dri_flush(dri_context, draw->dri_drawable, flags, throttle_reason);
   }
}

void
loader_dri3_copy_sub_buffer(struct loader_dri3_drawable *draw,
                            int x, int y,
                            int width, int height,
                            bool flush)
{
   struct loader_dri3_buffer *back;
   unsigned flags = __DRI2_FLUSH_DRAWABLE;

   /* Check we have the right attachments */
   if (!draw->have_back || draw->type != LOADER_DRI3_DRAWABLE_WINDOW)
      return;

   if (flush)
      flags |= __DRI2_FLUSH_CONTEXT;
   loader_dri3_flush(draw, flags, __DRI2_THROTTLE_COPYSUBBUFFER);

   back = dri3_find_back_alloc(draw);
   if (!back)
      return;

   y = draw->height - y - height;

   if (draw->dri_screen_render_gpu != draw->dri_screen_display_gpu) {
      /* Update the linear buffer part of the back buffer
       * for the dri3_copy_area operation
       */
      (void) loader_dri3_blit_image(draw,
                                    back->linear_buffer,
                                    back->image,
                                    0, 0, back->width, back->height,
                                    0, 0, __BLIT_FLAG_FLUSH);
   }

   loader_dri3_swapbuffer_barrier(draw);
   dri3_fence_reset(draw->conn, back);
   dri3_copy_area(draw->conn,
                  back->pixmap,
                  draw->drawable,
                  dri3_drawable_gc(draw),
                  x, y, x, y, width, height);
   dri3_fence_trigger(draw->conn, back);
   /* Refresh the fake front (if present) after we just damaged the real
    * front.
    */
   if (draw->have_fake_front &&
       !loader_dri3_blit_image(draw,
                               dri3_front_buffer(draw)->image,
                               back->image,
                               x, y, width, height,
                               x, y, __BLIT_FLAG_FLUSH) &&
       draw->dri_screen_render_gpu == draw->dri_screen_display_gpu) {
      dri3_fence_reset(draw->conn, dri3_front_buffer(draw));
      dri3_copy_area(draw->conn,
                     back->pixmap,
                     dri3_front_buffer(draw)->pixmap,
                     dri3_drawable_gc(draw),
                     x, y, x, y, width, height);
      dri3_fence_trigger(draw->conn, dri3_front_buffer(draw));
      dri3_fence_await(draw->conn, NULL, dri3_front_buffer(draw));
   }
   dri3_fence_await(draw->conn, draw, back);
}

void
loader_dri3_copy_drawable(struct loader_dri3_drawable *draw,
                          xcb_drawable_t dest,
                          xcb_drawable_t src)
{
   loader_dri3_flush(draw, __DRI2_FLUSH_DRAWABLE, __DRI2_THROTTLE_COPYSUBBUFFER);

   struct loader_dri3_buffer *front = dri3_front_buffer(draw);
   if (front)
      dri3_fence_reset(draw->conn, front);

   dri3_copy_area(draw->conn,
                  src, dest,
                  dri3_drawable_gc(draw),
                  0, 0, 0, 0, draw->width, draw->height);

   if (front) {
      dri3_fence_trigger(draw->conn, front);
      dri3_fence_await(draw->conn, draw, front);
   }
}

void
loader_dri3_wait_x(struct loader_dri3_drawable *draw)
{
   struct loader_dri3_buffer *front;

   if (draw == NULL || !draw->have_fake_front)
      return;

   front = dri3_front_buffer(draw);

   loader_dri3_copy_drawable(draw, front->pixmap, draw->drawable);

   /* In the psc->is_different_gpu case, the linear buffer has been updated,
    * but not yet the tiled buffer.
    * Copy back to the tiled buffer we use for rendering.
    * Note that we don't need flushing.
    */
   if (draw->dri_screen_render_gpu != draw->dri_screen_display_gpu)
      (void) loader_dri3_blit_image(draw,
                                    front->image,
                                    front->linear_buffer,
                                    0, 0, front->width, front->height,
                                    0, 0, 0);
}

void
loader_dri3_wait_gl(struct loader_dri3_drawable *draw)
{
   struct loader_dri3_buffer *front;

   if (draw == NULL || !draw->have_fake_front)
      return;

   front = dri3_front_buffer(draw);
   /* TODO: `front` is not supposed to be NULL here, fix the actual bug
    * https://gitlab.freedesktop.org/mesa/mesa/-/issues/8982
    */
   if (!front)
      return;

   /* In the psc->is_different_gpu case, we update the linear_buffer
    * before updating the real front.
    */
   if (draw->dri_screen_render_gpu != draw->dri_screen_display_gpu)
      (void) loader_dri3_blit_image(draw,
                                    front->linear_buffer,
                                    front->image,
                                    0, 0, front->width, front->height,
                                    0, 0, __BLIT_FLAG_FLUSH);
   loader_dri3_swapbuffer_barrier(draw);
   loader_dri3_copy_drawable(draw, draw->drawable, front->pixmap);
}

/** dri3_flush_present_events
 *
 * Process any present events that have been received from the X server
 */
static void
dri3_flush_present_events(struct loader_dri3_drawable *draw)
{
   /* Check to see if any configuration changes have occurred
    * since we were last invoked
    */
   if (draw->has_event_waiter)
      return;

   if (draw->special_event) {
      xcb_generic_event_t    *ev;

      while ((ev = xcb_poll_for_special_event(draw->conn,
                                              draw->special_event)) != NULL) {
         xcb_present_generic_event_t *ge = (void *) ev;
         if (!dri3_handle_present_event(draw, ge))
            break;
      }
   }
}

struct freedreno_profile_slot {
   uint32_t drawable;
   bool active;
   bool announced;
   uint64_t window_start_ns;
   uint64_t last_swap_ns;
   uint64_t frames;
   uint64_t swap_cpu_ns;
   uint64_t flush_ns;
   uint64_t glthread_finish_ns;
   uint64_t st_flush_ns;
   uint64_t notify_flush_ns;
   uint64_t fence_fd_ns;
   uint64_t back_wait_ns;
   uint64_t present_ns;
   uint64_t gap_sum_ns;
   uint64_t gap_max_ns;
   int last_mode;
};

static simple_mtx_t freedreno_profile_mtx = SIMPLE_MTX_INITIALIZER;
static struct freedreno_profile_slot freedreno_profile_slots[8];

static bool
freedreno_profile_enabled(void)
{
   static int cached = -1;
   if (__builtin_expect(cached < 0, 0)) {
      const char *env = getenv("FREEDRENO_PROFILE");
      cached = (env && strcmp(env, "1") == 0) ? 1 : 0;
   }
   return cached == 1;
}

static uint64_t
freedreno_profile_now_ns(void)
{
   struct timespec ts;
   clock_gettime(CLOCK_MONOTONIC, &ts);
   return (uint64_t) ts.tv_sec * 1000000000ULL + (uint64_t) ts.tv_nsec;
}

static void
freedreno_profile_record(const struct loader_dri3_drawable *draw,
                         uint64_t t_start, uint64_t t_after_flush,
                         uint64_t t_after_back, uint64_t t_after_present,
                         uint64_t t_end, bool is_copy)
{
   uint32_t id = draw->drawable;
   int num_back = draw->cur_num_back;
   int interval = draw->swap_interval;
   int mode = is_copy ? 1 : 0;

   simple_mtx_lock(&freedreno_profile_mtx);
   struct freedreno_profile_slot *slot = NULL;
   for (unsigned i = 0; i < ARRAY_SIZE(freedreno_profile_slots); i++) {
      if (freedreno_profile_slots[i].active &&
          freedreno_profile_slots[i].drawable == id) {
         slot = &freedreno_profile_slots[i];
         break;
      }
   }
   if (!slot) {
      for (unsigned i = 0; i < ARRAY_SIZE(freedreno_profile_slots); i++) {
         if (!freedreno_profile_slots[i].active) {
            slot = &freedreno_profile_slots[i];
            memset(slot, 0, sizeof(*slot));
            slot->active = true;
            slot->drawable = id;
            slot->window_start_ns = t_end;
            break;
         }
      }
   }
   if (!slot) {
      simple_mtx_unlock(&freedreno_profile_mtx);
      return;
   }

   const int cap_fd = (draw->dri_drawable && draw->dri_drawable->wants_acquire_fence) ? 1 : 0;
   const int sync_mode = draw->dri_drawable ? draw->dri_drawable->last_swap_sync : 0;
   const char *sync_name = sync_mode == 1 ? "fd" : (sync_mode == 2 ? "cpu" : "off");

   if (!slot->announced) {
      slot->announced = true;
      fprintf(stderr,
              "FreedrenoProfile enabled window=0x%x mode=%s interval=%d buffers=%d cap_fd=%d sync=%s\n",
              id, is_copy ? "COPY" : "FLIP", interval, num_back, cap_fd, sync_name);
      fflush(stderr);
   }

   if (slot->last_swap_ns) {
      uint64_t gap = t_end >= slot->last_swap_ns ? t_end - slot->last_swap_ns : 0;
      slot->gap_sum_ns += gap;
      if (gap > slot->gap_max_ns)
         slot->gap_max_ns = gap;
   }
   slot->last_swap_ns = t_end;
   slot->frames++;
   slot->flush_ns += t_after_flush >= t_start ? t_after_flush - t_start : 0;
   if (draw->dri_drawable) {
      slot->glthread_finish_ns += draw->dri_drawable->last_glthread_finish_ns;
      slot->st_flush_ns += draw->dri_drawable->last_st_flush_ns;
      slot->notify_flush_ns += draw->dri_drawable->last_notify_flush_ns;
      slot->fence_fd_ns += draw->dri_drawable->last_fence_fd_ns;
   }
   slot->back_wait_ns += t_after_back >= t_after_flush ? t_after_back - t_after_flush : 0;
   slot->present_ns += t_after_present >= t_after_back ? t_after_present - t_after_back : 0;
   slot->swap_cpu_ns += t_end >= t_start ? t_end - t_start : 0;
   slot->last_mode = mode;

   uint64_t elapsed = t_end >= slot->window_start_ns ? t_end - slot->window_start_ns : 0;
   if (elapsed >= 2000000000ULL && slot->frames > 0) {
      double fps = (double) slot->frames * 1e9 / (double) elapsed;
      double inv = 1.0 / ((double) slot->frames * 1e6);
      fprintf(stderr,
              "FreedrenoProfile window=0x%x frames=%llu producer_fps=%.1f "
              "swap_cpu_ms=%.3f flush_ms=%.3f (glt=%.3f st=%.3f nb=%.3f fd=%.3f) back_wait_ms=%.3f present_ms=%.3f "
              "mode=%s interval=%d buffers=%d cap_fd=%d sync=%s\n",
              id, (unsigned long long) slot->frames, fps,
              (double) slot->swap_cpu_ns * inv,
              (double) slot->flush_ns * inv,
              (double) slot->glthread_finish_ns * inv,
              (double) slot->st_flush_ns * inv,
              (double) slot->notify_flush_ns * inv,
              (double) slot->fence_fd_ns * inv,
              (double) slot->back_wait_ns * inv,
              (double) slot->present_ns * inv,
              slot->last_mode ? "COPY" : "FLIP", interval, num_back, cap_fd, sync_name);
      fprintf(stderr,
              "FreedrenoFrameGap window=0x%x max_ms=%.3f avg_ms=%.3f\n",
              id, (double) slot->gap_max_ns / 1e6,
              (double) slot->gap_sum_ns * inv);
      fflush(stderr);
      slot->window_start_ns = t_end;
      slot->frames = 0;
      slot->swap_cpu_ns = 0;
      slot->flush_ns = 0;
      slot->glthread_finish_ns = 0;
      slot->st_flush_ns = 0;
      slot->notify_flush_ns = 0;
      slot->fence_fd_ns = 0;
      slot->back_wait_ns = 0;
      slot->present_ns = 0;
      slot->gap_sum_ns = 0;
      slot->gap_max_ns = 0;
   }
   simple_mtx_unlock(&freedreno_profile_mtx);
}

/** loader_dri3_swap_buffers_msc
 *
 * Make the current back buffer visible using the present extension
 */
int64_t
loader_dri3_swap_buffers_msc(struct loader_dri3_drawable *draw,
                             int64_t target_msc, int64_t divisor,
                             int64_t remainder, unsigned flush_flags,
                             const int *rects, int n_rects,
                             bool force_copy)
{
   struct loader_dri3_buffer *back;
   int64_t ret = 0;
   bool wait_for_next_buffer = false;

   /* GLX spec:
    *   void glXSwapBuffers(Display *dpy, GLXDrawable draw);
    *   This operation is a no-op if draw was created with a non-double-buffered
    *   GLXFBConfig, or if draw is a GLXPixmap.
    *   ...
    *   GLX pixmaps may be created with a config that includes back buffers and
    *   stereoscopic buffers. However, glXSwapBuffers is ignored for these pixmaps.
    *   ...
    *   It is possible to create a pbuffer with back buffers and to swap the
    *   front and back buffers by calling glXSwapBuffers.
    *
    * EGL spec:
    *   EGLBoolean eglSwapBuffers(EGLDisplay dpy, EGLSurface surface);
    *   If surface is a back-buffered window surface, then the color buffer is
    *   copied to the native window associated with that surface. If surface is
    *   a single-buffered window, pixmap, or pbuffer surface, eglSwapBuffers has
    *   no effect.
    *
    * SwapBuffer effect:
    *       |           GLX             |           EGL            |
    *       | window | pixmap | pbuffer | window | pixmap | pbuffer|
    *-------+--------+--------+---------+--------+--------+--------+
    * single|  nop   |  nop   |   nop   |  nop   |  nop   |   nop  |
    * double|  swap  |  nop   |   swap  |  swap  |  NA    |   NA   |
    */
   if (!draw->have_back || draw->type == LOADER_DRI3_DRAWABLE_PIXMAP)
      return ret;

   bool profile = freedreno_profile_enabled();
   bool profile_copy = false;
   uint64_t t_start = profile ? freedreno_profile_now_ns() : 0;

   draw->vtable->flush_drawable(draw, flush_flags);
   int acquire_fd = -1;
   if (draw->dri_drawable) {
      acquire_fd = draw->dri_drawable->pending_acquire_fence_fd;
      draw->dri_drawable->pending_acquire_fence_fd = -1;
   }
   uint64_t t_after_flush = profile ? freedreno_profile_now_ns() : 0;

   back = dri3_find_back_alloc(draw);
   uint64_t t_after_back = profile ? freedreno_profile_now_ns() : 0;
   /* Could only happen when error case, like display is already closed. */
   if (!back) {
      if (acquire_fd >= 0)
         close(acquire_fd);
      return ret;
   }

   mtx_lock(&draw->mtx);

   if (draw->adaptive_sync && !draw->adaptive_sync_active) {
      set_adaptive_sync_property(draw->conn, draw->drawable, true);
      draw->adaptive_sync_active = true;
   }

   if (draw->dri_screen_render_gpu != draw->dri_screen_display_gpu) {
      /* Update the linear buffer before presenting the pixmap */
      (void) loader_dri3_blit_image(draw,
                                    back->linear_buffer,
                                    back->image,
                                    0, 0, back->width, back->height,
                                    0, 0, __BLIT_FLAG_FLUSH);
   }

   /* If we need to preload the new back buffer, remember the source.
    * The force_copy parameter is used by EGL to attempt to preserve
    * the back buffer across a call to this function.
    */
   if (force_copy)
      draw->cur_blit_source = LOADER_DRI3_BACK_ID(draw->cur_back);

   /* Exchange the back and fake front. Even though the server knows about these
    * buffers, it has no notion of back and fake front.
    */
   if (draw->have_fake_front) {
      struct loader_dri3_buffer *tmp;

      tmp = dri3_front_buffer(draw);
      draw->buffers[LOADER_DRI3_FRONT_ID] = back;
      draw->buffers[LOADER_DRI3_BACK_ID(draw->cur_back)] = tmp;

      if (force_copy)
         draw->cur_blit_source = LOADER_DRI3_FRONT_ID;
   }

   dri3_flush_present_events(draw);

   if (draw->type == LOADER_DRI3_DRAWABLE_WINDOW) {
      dri3_fence_reset(draw->conn, back);

      /* Compute when we want the frame shown by taking the last known
       * successful MSC and adding in a swap interval for each outstanding swap
       * request. target_msc=divisor=remainder=0 means "Use glXSwapBuffers()
       * semantic"
       */
      if (target_msc == 0 && divisor == 0 && remainder == 0) {
         /* Wait for previous send present request gets its complete event
          * to update the window msc before send next present request.
          *
          * This is to prevent we send too many present requests before we
          * get an up to date msc value from server when application
          * start or pause for a while. Otherwise most of the sent
          * request will be wasted as server just use the latest one and
          * skip all the previous ones before a vblank. This also match the
          * swap behavior for interval != 0.
          *
          * For example, client side window msc is 0 at the beginning,
          * when swap interval=1, we will send present request with target
          * msc = 1, 2, 3, ..., N, before server send back the complete
          * event for target msc = 1.
          *
          * But server side window msc is way bigger than N, so it will
          * think all these present requests are outdated and just show the
          * Nth request at the next vblank. [1 .. N-1] requests are skipped.
          */
         if (draw->swap_interval != 0) {
            while (draw->recv_sbc != draw->send_sbc) {
               if (!dri3_wait_for_event_locked(draw, NULL))
                  break;
            }
         }
         target_msc = draw->msc + abs(draw->swap_interval);
      } else if (divisor == 0 && remainder > 0) {
         /* From the GLX_OML_sync_control spec:
          *     "If <divisor> = 0, the swap will occur when MSC becomes
          *      greater than or equal to <target_msc>."
          *
          * Note that there's no mention of the remainder.  The Present
          * extension throws BadValue for remainder != 0 with divisor == 0, so
          * just drop the passed in value.
          */
         remainder = 0;
      }

      ++draw->send_sbc;

      /* From the GLX_EXT_swap_control spec
       * and the EGL 1.4 spec (page 53):
       *
       *     "If <interval> is set to a value of 0, buffer swaps are not
       *      synchronized to a video frame."
       *
       * From GLX_EXT_swap_control_tear:
       *
       *     "If <interval> is negative, the minimum number of video frames
       *      between buffer swaps is the absolute value of <interval>. In this
       *      case, if abs(<interval>) video frames have already passed from
       *      the previous swap when the swap is ready to be performed, the
       *      swap will occur without synchronization to a video frame."
       *
       * Implementation note: It is possible to enable triple buffering
       * behaviour by not using XCB_PRESENT_OPTION_ASYNC, but this should not be
       * the default.
       */
      uint32_t options = XCB_PRESENT_OPTION_NONE;
      if (draw->swap_interval <= 0)
         options |= XCB_PRESENT_OPTION_ASYNC;

      /* If we need to populate the new back, but need to reuse the back
       * buffer slot due to lack of local blit capabilities, make sure
       * the server doesn't flip and we deadlock.
       */
      if (draw->cur_blit_source != -1) {
         options |= XCB_PRESENT_OPTION_COPY;
         profile_copy = true;
      }

      if (draw->multiplanes_available)
         options |= XCB_PRESENT_OPTION_SUBOPTIMAL;

      back->busy = 1;
      back->last_swap = draw->send_sbc;

      /* None means "the whole window": correct, if pessimistic. Without XFixes
       * there is no way to name a smaller region, so a damage region from
       * EGL_KHR_swap_buffers_with_damage degrades to a full update. GLX has no
       * damage regions and always arrives with n_rects == 0.
       */
      uint32_t region = 0;

      if (dx_active(draw) && back->dx_ahb) {
         while (dx_drain(draw, 0) > 0)
            ;
         if (!dx_ensure_swapchain(draw) || !dx_present_back(draw, back, &acquire_fd)) {
            dx_disable(draw);
            if (acquire_fd >= 0) {
               close(acquire_fd);
               acquire_fd = -1;
            }
            back->busy = 0;
         }
      } else if (acquire_fd >= 0 && draw->dri_drawable && draw->dri_drawable->wants_acquire_fence) {
         struct {
            uint8_t reqType;
            uint8_t data;
            uint16_t length;
            uint32_t window;
            uint32_t pixmap;
            uint32_t serial;
            int16_t x_off;
            int16_t y_off;
            uint32_t options;
            uint32_t wait_fence;
            uint32_t idle_fence;
         } req = {
            .window = draw->drawable,
            .pixmap = back->pixmap,
            .serial = (uint32_t) draw->send_sbc,
            .options = options,
         };
         struct iovec iov[3];
         memset(iov, 0, sizeof(iov));
         iov[2].iov_base = &req;
         iov[2].iov_len = sizeof(req);
         const xcb_protocol_request_t xcb_req = {
            .count = 1,
            .ext = &xcb_present_id,
            .opcode = LUDASHI_PRESENT_PIXMAP_WITH_FENCE_OPCODE,
            .isvoid = 1,
         };
         xcb_send_request_with_fds(draw->conn, 0, &iov[2], &xcb_req, 1, &acquire_fd);
         acquire_fd = -1;
      } else {
         if (acquire_fd >= 0) {
            close(acquire_fd);
            acquire_fd = -1;
         }
         xcb_present_pixmap(draw->conn,
                            draw->drawable,
                            back->pixmap,
                            (uint32_t) draw->send_sbc,
                            0,                                    /* valid */
                            region,                               /* update */
                            0,                                    /* x_off */
                            0,                                    /* y_off */
                            None,                                 /* target_crtc */
                            None,                                 /* wait_fence */
                            /* The idle fence is optional in the Present protocol.
                             * Without one the server reports the pixmap idle with
                             * a PresentIdleNotify event only, which is what
                             * dri3_handle_present_event() acts on anyway.
                             */
                            None,                                 /* idle_fence */
                            options,
                            target_msc,
                            divisor,
                            remainder, 0, NULL);
      }
   } else {
      if (acquire_fd >= 0) {
         close(acquire_fd);
         acquire_fd = -1;
      }
      /* This can only be reached by double buffered GLXPbuffer. */
      assert(draw->type == LOADER_DRI3_DRAWABLE_PBUFFER);
      /* GLX does not have damage regions. */
      assert(n_rects == 0);

      /* For wait and buffer age usage. */
      draw->send_sbc++;
      draw->recv_sbc = back->last_swap = draw->send_sbc;

      /* Pixmap is imported as front buffer image when same GPU case, so just
       * locally blit back buffer image to it is enough. Otherwise front buffer
       * is a fake one which needs to be synced with pixmap by xserver remotely.
       */
      if (draw->dri_screen_render_gpu != draw->dri_screen_display_gpu ||
          !loader_dri3_blit_image(draw,
                                  dri3_front_buffer(draw)->image,
                                  back->image,
                                  0, 0, draw->width, draw->height,
                                  0, 0, __BLIT_FLAG_FLUSH)) {
         dri3_copy_area(draw->conn, back->pixmap,
                        draw->drawable,
                        dri3_drawable_gc(draw),
                        0, 0, 0, 0, draw->width, draw->height);
      }
   }

   ret = (int64_t) draw->send_sbc;

   /* Schedule a server-side back-preserving blit if necessary.
    * This happens iff all conditions below are satisfied:
    * a) We have a fake front,
    * b) We need to preserve the back buffer,
    * c) We don't have local blit capabilities.
    */
   if (draw->cur_blit_source != -1 &&
       draw->cur_blit_source != LOADER_DRI3_BACK_ID(draw->cur_back)) {
      struct loader_dri3_buffer *new_back = dri3_back_buffer(draw);
      struct loader_dri3_buffer *src = draw->buffers[draw->cur_blit_source];

      dri3_fence_reset(draw->conn, new_back);
      dri3_copy_area(draw->conn, src->pixmap,
                     new_back->pixmap,
                     dri3_drawable_gc(draw),
                     0, 0, 0, 0, draw->width, draw->height);
      dri3_fence_trigger(draw->conn, new_back);
      new_back->last_swap = src->last_swap;
   }

   xcb_flush(draw->conn);
   if (profile) {
      uint64_t t_end = freedreno_profile_now_ns();
      freedreno_profile_record(draw, t_start, t_after_flush, t_after_back, t_end, t_end, profile_copy);
   }
   if (draw->stamp)
      ++(*draw->stamp);

   /* Waiting on a buffer is only sensible if all buffers are in use and the
    * client doesn't use the buffer age extension. In this case a client is
    * relying on it receiving back control immediately.
    *
    * As waiting on a buffer can at worst make us miss a frame the option has
    * to be enabled explicitly with the block_on_depleted_buffers DRI option.
    */
   wait_for_next_buffer = draw->cur_num_back == draw->max_num_back &&
      !draw->queries_buffer_age && draw->block_on_depleted_buffers;

   mtx_unlock(&draw->mtx);

   dri_invalidate_drawable(draw->dri_drawable);

   /* Clients that use up all available buffers usually regulate their drawing
    * through swapchain contention backpressure. In such a scenario the client
    * draws whenever control returns to it. Its event loop is slowed down only
    * by us waiting on buffers becoming available again.
    *
    * By waiting here on a new buffer and only then returning back to the client
    * we ensure the client begins drawing only when the next buffer is available
    * and not draw first and then wait a refresh cycle on the next available
    * buffer to show it. This way we can reduce the latency between what is
    * being drawn by the client and what is shown on the screen by one frame.
    */
   if (wait_for_next_buffer)
      dri3_find_back(draw, draw->prefer_back_buffer_reuse);

   return ret;
}

int
loader_dri3_query_buffer_age(struct loader_dri3_drawable *draw)
{
   struct loader_dri3_buffer *back = dri3_find_back_alloc(draw);
   int ret = 0;

   mtx_lock(&draw->mtx);
   draw->queries_buffer_age = true;
   if (back && back->last_swap != 0)
      ret = draw->send_sbc - back->last_swap + 1;
   mtx_unlock(&draw->mtx);

   return ret;
}

static uint32_t
dri3_cpp_for_fourcc(uint32_t format) {
   switch (format) {
   case DRM_FORMAT_R8:
      return 1;
   case DRM_FORMAT_ARGB1555:
   case DRM_FORMAT_RGB565:
   case DRM_FORMAT_GR88:
   case DRM_FORMAT_ARGB4444:
      return 2;
   case DRM_FORMAT_XRGB8888:
   case DRM_FORMAT_ARGB8888:
   case DRM_FORMAT_ABGR8888:
   case DRM_FORMAT_XBGR8888:
   case DRM_FORMAT_BGRX8888:
   case DRM_FORMAT_BGRA8888:
   case DRM_FORMAT_RGBX8888:
   case DRM_FORMAT_RGBA8888:
   case DRM_FORMAT_XRGB2101010:
   case DRM_FORMAT_ARGB2101010:
   case DRM_FORMAT_XBGR2101010:
   case DRM_FORMAT_ABGR2101010:
   case __DRI_IMAGE_FORMAT_SARGB8:
   case __DRI_IMAGE_FORMAT_SABGR8:
   case __DRI_IMAGE_FORMAT_SXRGB8:
      return 4;
   case DRM_FORMAT_ABGR16161616:
   case DRM_FORMAT_XBGR16161616:
   case DRM_FORMAT_XBGR16161616F:
   case DRM_FORMAT_ABGR16161616F:
      return 8;
   case DRM_FORMAT_INVALID:
   default:
      return 0;
   }
}

/* Map format of render buffer to corresponding format for the linear_buffer
 * used for sharing with the display gpu of a Prime setup (== is_different_gpu).
 * Usually linear_format == format, except for depth >= 30 formats, where
 * different gpu vendors have different preferences wrt. color channel ordering.
 */
static uint32_t
dri3_linear_format_for_format(struct loader_dri3_drawable *draw, uint32_t format)
{
   switch (format) {
      case  __DRI_IMAGE_FORMAT_XRGB2101010:
      case  __DRI_IMAGE_FORMAT_XBGR2101010:
         /* Different preferred formats for different hw */
         if (dri3_get_red_mask_for_depth(draw, 30) == 0x3ff)
            return __DRI_IMAGE_FORMAT_XBGR2101010;
         else
            return __DRI_IMAGE_FORMAT_XRGB2101010;

      case  __DRI_IMAGE_FORMAT_ARGB2101010:
      case  __DRI_IMAGE_FORMAT_ABGR2101010:
         /* Different preferred formats for different hw */
         if (dri3_get_red_mask_for_depth(draw, 30) == 0x3ff)
            return __DRI_IMAGE_FORMAT_ABGR2101010;
         else
            return __DRI_IMAGE_FORMAT_ARGB2101010;

      default:
         return format;
   }
}

static bool
has_supported_modifier(struct loader_dri3_drawable *draw, unsigned int format,
                       uint64_t *modifiers, uint32_t count)
{
   uint64_t *supported_modifiers;
   int32_t supported_modifiers_count;
   bool found = false;
   int i, j;

   if (!dri_query_dma_buf_modifiers(draw->dri_screen_render_gpu,
                                               format, 0, NULL, NULL,
                                               &supported_modifiers_count) ||
       supported_modifiers_count == 0)
      return false;

   supported_modifiers = malloc(supported_modifiers_count * sizeof(uint64_t));
   if (!supported_modifiers)
      return false;

   dri_query_dma_buf_modifiers(draw->dri_screen_render_gpu, format,
                                          supported_modifiers_count,
                                          supported_modifiers, NULL,
                                          &supported_modifiers_count);

   for (i = 0; !found && i < supported_modifiers_count; i++) {
      for (j = 0; !found && j < count; j++) {
         if (supported_modifiers[i] == modifiers[j])
            found = true;
      }
   }

   free(supported_modifiers);
   return found;
}

/** loader_dri3_alloc_render_buffer
 *
 * Use the driver createImage function to construct a struct dri_image, then
 * get a file descriptor for that and create an X pixmap from that
 */
static struct loader_dri3_buffer *
dri3_alloc_render_buffer(struct loader_dri3_drawable *draw, unsigned int fourcc,
                         int width, int height, int depth)
{
   struct loader_dri3_buffer *buffer;
   struct dri_image *pixmap_buffer = NULL, *linear_buffer_display_gpu = NULL;
   enum pipe_format format = loader_fourcc_to_pipe_format(fourcc);
   xcb_pixmap_t pixmap;
   int buffer_fds[4];
   int num_planes = 0;
   uint64_t *modifiers = NULL;
   uint32_t count = 0;
   int i, mod;
   int ret;

   /* Allocate the image from the driver
    */
   buffer = calloc(1, sizeof *buffer);
   if (!buffer)
      goto no_buffer;

   buffer->cpp = dri3_cpp_for_fourcc(fourcc);
   if (!buffer->cpp)
      goto no_image;

   if (draw->dri_screen_render_gpu == draw->dri_screen_display_gpu) {
      if (draw->multiplanes_available && draw->dri_screen_render_gpu->base.screen->resource_create_with_modifiers) {
         xcb_dri3_get_supported_modifiers_cookie_t mod_cookie;
         xcb_dri3_get_supported_modifiers_reply_t *mod_reply;
         xcb_generic_error_t *error = NULL;

         mod_cookie = xcb_dri3_get_supported_modifiers(draw->conn,
                                                       draw->window,
                                                       depth, buffer->cpp * 8);
         mod_reply = xcb_dri3_get_supported_modifiers_reply(draw->conn,
                                                            mod_cookie,
                                                            &error);
         /* A server can announce DRI3 1.2 for PixmapFromBuffers alone and still
          * reject GetSupportedModifiers, which is what Winlator's server does.
          * The request only ever asks what the server would prefer, so treat a
          * refusal as "no preference" and let the driver pick, rather than
          * failing the buffer allocation and leaving the drawable blank.
          */
         if (!mod_reply) {
            static bool warned = false;

            if (!warned) {
               warned = true;
               mesa_logi("DRI3 GetSupportedModifiers failed (error %d); "
                         "allocating without a server modifier list",
                         error ? error->error_code : 0);
            }
            free(error);
         } else {
            if (mod_reply->num_window_modifiers) {
               count = mod_reply->num_window_modifiers;
               modifiers = malloc(count * sizeof(uint64_t));
               if (!modifiers) {
                  free(mod_reply);
                  goto no_image;
               }

               memcpy(modifiers,
                      xcb_dri3_get_supported_modifiers_window_modifiers(mod_reply),
                      count * sizeof(uint64_t));

               if (!has_supported_modifier(draw, fourcc, modifiers, count)) {
                  free(modifiers);
                  count = 0;
                  modifiers = NULL;
               }
            }

            if (mod_reply->num_screen_modifiers && modifiers == NULL) {
               count = mod_reply->num_screen_modifiers;
               modifiers = malloc(count * sizeof(uint64_t));
               if (!modifiers) {
                  free(mod_reply);
                  goto no_image;
               }

               memcpy(modifiers,
                      xcb_dri3_get_supported_modifiers_screen_modifiers(mod_reply),
                      count * sizeof(uint64_t));
            }

            free(mod_reply);
         }
      }
      buffer->image = dri_create_image_with_modifiers(draw->dri_screen_render_gpu,
                                              width, height, format,
                                              __DRI_IMAGE_USE_SHARE |
                                              __DRI_IMAGE_USE_SCANOUT |
                                              __DRI_IMAGE_USE_BACKBUFFER |
                                              (draw->is_protected_content ?
                                               __DRI_IMAGE_USE_PROTECTED : 0),
                                              modifiers, count, buffer);
      free(modifiers);

      pixmap_buffer = buffer->image;

      if (!buffer->image)
         goto no_image;
   } else {
      buffer->image =
         dri_create_image(draw->dri_screen_render_gpu,
                                       width, height, format,
                                       NULL, 0, 0, buffer);

      if (!buffer->image)
         goto no_image;

      /* if driver name is same only then dri_screen_display_gpu is set.
       * This check is needed because for simplicity render gpu image extension
       * is also used for display gpu.
       */
      if (draw->dri_screen_display_gpu) {
         linear_buffer_display_gpu =
           dri_create_image(draw->dri_screen_display_gpu,
                                         width, height,
                                         dri3_linear_format_for_format(draw, format),
                                         NULL, 0,
                                         __DRI_IMAGE_USE_SHARE |
                                         __DRI_IMAGE_USE_LINEAR |
                                         __DRI_IMAGE_USE_BACKBUFFER |
                                         __DRI_IMAGE_USE_SCANOUT,
                                         buffer);
         pixmap_buffer = linear_buffer_display_gpu;
      }

      if (!pixmap_buffer) {
         buffer->linear_buffer =
           dri_create_image(draw->dri_screen_render_gpu,
                                        width, height,
                                        dri3_linear_format_for_format(draw, format),
                                        NULL, 0,
                                        __DRI_IMAGE_USE_SHARE |
                                        __DRI_IMAGE_USE_LINEAR |
                                        __DRI_IMAGE_USE_BACKBUFFER |
                                        __DRI_IMAGE_USE_SCANOUT |
                                        __DRI_IMAGE_USE_PRIME_BUFFER,
                                        buffer);

         pixmap_buffer = buffer->linear_buffer;
         if (!buffer->linear_buffer) {
            goto no_linear_buffer;
         }
      }
   }

   /* X want some information about the planes, so ask the image for it
    */
   if (!dri2_query_image(pixmap_buffer, __DRI_IMAGE_ATTRIB_NUM_PLANES,
                                     &num_planes))
      num_planes = 1;

   for (i = 0; i < num_planes; i++) {
      struct dri_image *image = dri2_from_planar(pixmap_buffer, i, NULL);

      if (!image) {
         assert(i == 0);
         image = pixmap_buffer;
      }

      buffer_fds[i] = -1;

      ret = dri2_query_image(image, __DRI_IMAGE_ATTRIB_FD,
                                         &buffer_fds[i]);
      ret &= dri2_query_image(image, __DRI_IMAGE_ATTRIB_STRIDE,
                                          &buffer->strides[i]);
      ret &= dri2_query_image(image, __DRI_IMAGE_ATTRIB_OFFSET,
                                          &buffer->offsets[i]);
      if (image != pixmap_buffer)
         dri2_destroy_image(image);

      if (!ret)
         goto no_buffer_attrib;
   }

   ret = dri2_query_image(pixmap_buffer,
                                     __DRI_IMAGE_ATTRIB_MODIFIER_UPPER, &mod);
   buffer->modifier = (uint64_t) mod << 32;
   ret &= dri2_query_image(pixmap_buffer,
                                       __DRI_IMAGE_ATTRIB_MODIFIER_LOWER, &mod);
   buffer->modifier |= (uint64_t)(mod & 0xffffffff);

   if (!ret)
      buffer->modifier = DRM_FORMAT_MOD_INVALID;

   if (draw->dri_screen_render_gpu != draw->dri_screen_display_gpu &&
       draw->dri_screen_display_gpu && linear_buffer_display_gpu) {
      /* The linear buffer was created in the display GPU's vram, so we
       * need to make it visible to render GPU
       */
      buffer->linear_buffer =
         dri2_from_dma_bufs(draw->dri_screen_render_gpu,
                                                  width,
                                                  height,
                                                  fourcc,
                                                  DRM_FORMAT_MOD_INVALID,
                                                  &buffer_fds[0], num_planes,
                                                  &buffer->strides[0],
                                                  &buffer->offsets[0],
                                                  0, 0, 0, 0, __DRI_IMAGE_PRIME_LINEAR_BUFFER,
                                                  NULL, buffer);
      if (!buffer->linear_buffer)
         goto no_buffer_attrib;

      dri2_destroy_image(linear_buffer_display_gpu);
   }

#if DETECT_OS_ANDROID
   if (dx_active(draw) && num_planes == 1 && buffer_fds[0] >= 0) {
      void *ahb_handle = NULL;
      if (dx_ahb_api.recv_handle(buffer_fds[0], &ahb_handle) == 0 && ahb_handle) {
         close(buffer_fds[0]);
         buffer_fds[0] = -1;
         buffer->dx_ahb = ahb_handle;
         buffer->pixmap = 0;
         buffer->own_pixmap = false;
         buffer->width = width;
         buffer->height = height;
         dri3_fence_set(buffer);
         return buffer;
      }
      dx_disable(draw);
   }
#endif

   pixmap = xcb_generate_id(draw->conn);

   xcb_void_cookie_t cookie_pix;
   if (draw->multiplanes_available &&
       buffer->modifier != DRM_FORMAT_MOD_INVALID) {
      cookie_pix = xcb_dri3_pixmap_from_buffers_checked(draw->conn,
                                                        pixmap,
                                                        draw->window,
                                                        num_planes,
                                                        width, height,
                                                        buffer->strides[0], buffer->offsets[0],
                                                        buffer->strides[1], buffer->offsets[1],
                                                        buffer->strides[2], buffer->offsets[2],
                                                        buffer->strides[3], buffer->offsets[3],
                                                        depth, buffer->cpp * 8,
                                                        buffer->modifier,
                                                        buffer_fds);
   } else {
      cookie_pix = xcb_dri3_pixmap_from_buffer_checked(draw->conn,
                                                       pixmap,
                                                       draw->drawable,
                                                       0,
                                                       width, height, buffer->strides[0],
                                                       depth, buffer->cpp * 8,
                                                       buffer_fds[0]);
   }
   if (!check_xcb_error(cookie_pix, "xcb_dri3_pixmap_from_buffer[s]"))
      goto no_buffer_attrib;

   buffer->pixmap = pixmap;
   buffer->own_pixmap = true;
   buffer->width = width;
   buffer->height = height;

   /* Mark the buffer as idle
    */
   dri3_fence_set(buffer);

   return buffer;

no_buffer_attrib:
   do {
      if (buffer_fds[i] != -1)
         close(buffer_fds[i]);
   } while (--i >= 0);
   dri2_destroy_image(pixmap_buffer);
no_linear_buffer:
   if (draw->dri_screen_render_gpu != draw->dri_screen_display_gpu)
      dri2_destroy_image(buffer->image);
no_image:
   free(buffer);
no_buffer:
   return NULL;
}

static bool
dri3_detect_drawable_is_window(struct loader_dri3_drawable *draw)
{
   /* Try to select for input on the window.
    *
    * If the drawable is a window, this will get our events
    * delivered.
    *
    * Otherwise, we'll get a BadWindow error back from this request which
    * will let us know that the drawable is a pixmap instead.
    */

   xcb_void_cookie_t cookie =
      xcb_present_select_input_checked(draw->conn, draw->eid, draw->drawable,
                                       XCB_PRESENT_EVENT_MASK_CONFIGURE_NOTIFY |
                                       XCB_PRESENT_EVENT_MASK_COMPLETE_NOTIFY |
                                       XCB_PRESENT_EVENT_MASK_IDLE_NOTIFY);

   /* Check to see if our select input call failed. If it failed with a
    * BadWindow error, then assume the drawable is a pixmap.
    */
   xcb_generic_error_t *error = xcb_request_check(draw->conn, cookie);

   if (error) {
      if (error->error_code != BadWindow) {
         free(error);
         return false;
      }
      free(error);

      /* pixmap can't get here, see driFetchDrawable(). */
      draw->type = LOADER_DRI3_DRAWABLE_PBUFFER;
      return true;
   }

   draw->type = LOADER_DRI3_DRAWABLE_WINDOW;
   return true;
}

static bool
dri3_setup_present_event(struct loader_dri3_drawable *draw)
{
   /* No need to setup for pixmap drawable. */
   if (draw->type == LOADER_DRI3_DRAWABLE_PIXMAP ||
       draw->type == LOADER_DRI3_DRAWABLE_PBUFFER)
      return true;

   draw->eid = xcb_generate_id(draw->conn);

   if (draw->type == LOADER_DRI3_DRAWABLE_WINDOW) {
      xcb_present_select_input(draw->conn, draw->eid, draw->drawable,
                               XCB_PRESENT_EVENT_MASK_CONFIGURE_NOTIFY |
                               XCB_PRESENT_EVENT_MASK_COMPLETE_NOTIFY |
                               XCB_PRESENT_EVENT_MASK_IDLE_NOTIFY);
   } else {
      assert(draw->type == LOADER_DRI3_DRAWABLE_UNKNOWN);

      if (!dri3_detect_drawable_is_window(draw))
         return false;

      if (draw->type != LOADER_DRI3_DRAWABLE_WINDOW)
         return true;
   }

   /* Create an XCB event queue to hold present events outside of the usual
    * application event queue
    */
   draw->special_event = xcb_register_for_special_xge(draw->conn,
                                                      &xcb_present_id,
                                                      draw->eid,
                                                      draw->stamp);
   return true;
}

/** loader_dri3_update_drawable
 *
 * Called the first time we use the drawable and then
 * after we receive present configure notify events to
 * track the geometry of the drawable
 */
static int
dri3_update_drawable(struct loader_dri3_drawable *draw)
{
   mtx_lock(&draw->mtx);
   if (draw->first_init) {
      xcb_get_geometry_cookie_t                 geom_cookie;
      xcb_get_geometry_reply_t                  *geom_reply;
      xcb_window_t                               root_win;

      draw->first_init = false;

      if (!dri3_setup_present_event(draw)) {
         mtx_unlock(&draw->mtx);
         return false;
      }

      geom_cookie = xcb_get_geometry(draw->conn, draw->drawable);

      geom_reply = xcb_get_geometry_reply(draw->conn, geom_cookie, NULL);

      if (!geom_reply) {
         mtx_unlock(&draw->mtx);
         return false;
      }
      draw->width = geom_reply->width;
      draw->height = geom_reply->height;
      draw->depth = geom_reply->depth;
      draw->vtable->set_drawable_size(draw, draw->width, draw->height);
      root_win = geom_reply->root;

      free(geom_reply);

      if (draw->type != LOADER_DRI3_DRAWABLE_WINDOW)
         draw->window = root_win;
      else
         draw->window = draw->drawable;
   }
   dri3_flush_present_events(draw);
   mtx_unlock(&draw->mtx);
   return true;
}

struct dri_image *
loader_dri3_create_image(xcb_connection_t *c,
                         xcb_dri3_buffer_from_pixmap_reply_t *bp_reply,
                         unsigned int fourcc,
                         struct dri_screen *dri_screen,
                         void *loaderPrivate)
{
   int                                  *fds;
   struct dri_image                           *image_planar, *ret;
   int                                  stride, offset;

   /* Get an FD for the pixmap object
    */
   fds = xcb_dri3_buffer_from_pixmap_reply_fds(c, bp_reply);

   stride = bp_reply->stride;
   offset = 0;

   /* createImageFromDmaBufs creates a wrapper struct dri_image structure which
    * can deal with multiple planes for things like Yuv images. So, once
    * we've gotten the planar wrapper, pull the single plane out of it and
    * discard the wrapper.
    */
   image_planar = dri2_from_dma_bufs(dri_screen,
                                       bp_reply->width,
                                       bp_reply->height,
                                       fourcc,
                                       DRM_FORMAT_MOD_INVALID,
                                       fds, 1,
                                       &stride, &offset,
                                       0, 0, 0, 0, 0,
                                       NULL, loaderPrivate);
   close(fds[0]);
   if (!image_planar)
      return NULL;

   ret = dri2_from_planar(image_planar, 0, loaderPrivate);

   if (!ret)
      ret = image_planar;
   else
      dri2_destroy_image(image_planar);

   return ret;
}

struct dri_image *
loader_dri3_create_image_from_buffers(xcb_connection_t *c,
                                      xcb_dri3_buffers_from_pixmap_reply_t *bp_reply,
                                      unsigned int fourcc,
                                      struct dri_screen *dri_screen,
                                      void *loaderPrivate)
{
   struct dri_image                           *ret;
   int                                  *fds;
   uint32_t                             *strides_in, *offsets_in;
   int                                   strides[4], offsets[4];
   unsigned                              error;
   int                                   i;

   if (bp_reply->nfd > 4)
      return NULL;

   fds = xcb_dri3_buffers_from_pixmap_reply_fds(c, bp_reply);
   strides_in = xcb_dri3_buffers_from_pixmap_strides(bp_reply);
   offsets_in = xcb_dri3_buffers_from_pixmap_offsets(bp_reply);
   for (i = 0; i < bp_reply->nfd; i++) {
      strides[i] = strides_in[i];
      offsets[i] = offsets_in[i];
   }

   ret = dri2_from_dma_bufs(dri_screen,
                                       bp_reply->width,
                                       bp_reply->height,
                                       fourcc,
                                       bp_reply->modifier,
                                       fds, bp_reply->nfd,
                                       strides, offsets,
                                       0, 0, 0, 0, /* UNDEFINED */
                                       0, &error, loaderPrivate);

   for (i = 0; i < bp_reply->nfd; i++)
      close(fds[i]);

   return ret;
}

struct dri_image *
loader_dri3_get_pixmap_buffer(xcb_connection_t *conn, xcb_drawable_t pixmap, struct dri_screen *screen,
                              unsigned fourcc, bool multiplanes_available,
                              int *width, int *height, void *loader_data)
{
   struct dri_image *image;
   xcb_dri3_buffer_from_pixmap_cookie_t bp_cookie;
   xcb_dri3_buffer_from_pixmap_reply_t *bp_reply;

   if (multiplanes_available) {
      xcb_dri3_buffers_from_pixmap_cookie_t bps_cookie;
      xcb_dri3_buffers_from_pixmap_reply_t *bps_reply;

      bps_cookie = xcb_dri3_buffers_from_pixmap(conn, pixmap);
      bps_reply = xcb_dri3_buffers_from_pixmap_reply(conn, bps_cookie,
                                                     NULL);
      /* Same story as GetSupportedModifiers: a server can announce DRI3 1.2
       * without implementing BuffersFromPixmap. The single-plane request from
       * DRI3 1.0 describes the same pixmap, so fall through to it instead of
       * giving up on the drawable.
       */
      if (bps_reply) {
         image = loader_dri3_create_image_from_buffers(conn, bps_reply, fourcc,
                                                       screen, loader_data);
         *width = bps_reply->width;
         *height = bps_reply->height;
         free(bps_reply);
         return image;
      }
   }

   bp_cookie = xcb_dri3_buffer_from_pixmap(conn, pixmap);
   bp_reply = xcb_dri3_buffer_from_pixmap_reply(conn, bp_cookie, NULL);
   if (!bp_reply)
      return NULL;

   image = loader_dri3_create_image(conn, bp_reply, fourcc, screen,
                                            loader_data);
   *width = bp_reply->width;
   *height = bp_reply->height;
   free(bp_reply);

   return image;
}

/** dri3_get_pixmap_buffer
 *
 * Get the DRM object for a pixmap from the X server and
 * wrap that with a struct dri_image structure using createImageFromDmaBufs
 */
static struct loader_dri3_buffer *
dri3_get_pixmap_buffer(struct dri_drawable *driDrawable, unsigned int fourcc,
                       enum loader_dri3_buffer_type buffer_type,
                       struct loader_dri3_drawable *draw)
{
   int                                  buf_id = loader_dri3_pixmap_buf_id(buffer_type);
   struct loader_dri3_buffer            *buffer = draw->buffers[buf_id];
   xcb_drawable_t                       pixmap;
   int                                  width;
   int                                  height;
   struct dri_screen                          *cur_screen;

   if (buffer)
      return buffer;

   pixmap = draw->drawable;

   buffer = calloc(1, sizeof *buffer);
   if (!buffer)
      goto no_buffer;

   /* Get the currently-bound screen or revert to using the drawable's screen if
    * no contexts are currently bound. The latter case is at least necessary for
    * obs-studio, when using Window Capture (Xcomposite) as a Source.
    */
   cur_screen = draw->vtable->get_dri_screen();
   if (!cur_screen) {
       cur_screen = draw->dri_screen_render_gpu;
   }

   buffer->image = loader_dri3_get_pixmap_buffer(draw->conn, pixmap, cur_screen, fourcc,
                                                 draw->multiplanes_available, &width, &height, buffer);

   if (!buffer->image)
      goto no_image;

   buffer->pixmap = pixmap;
   buffer->own_pixmap = false;
   buffer->width = width;
   buffer->height = height;

   dri3_set_render_buffer(draw, buf_id, buffer);

   return buffer;

no_image:
   free(buffer);
no_buffer:
   return NULL;
}

/** dri3_get_buffer
 *
 * Find a front or back buffer, allocating new ones as necessary
 */
static struct loader_dri3_buffer *
dri3_get_buffer(struct dri_drawable *driDrawable,
                unsigned int fourcc,
                enum loader_dri3_buffer_type buffer_type,
                struct loader_dri3_drawable *draw)
{
   struct loader_dri3_buffer *buffer;
   /* dri3_find_back() already returns an idle backbuffer (and waits for
    * PresentIdleNotify if necessary).  Starting with fence_await=true here
    * therefore adds no correctness for normal backbuffer reuse; without X
    * SyncFences it only forces a synchronous GetInputFocus round-trip on every
    * frame.  Keep it false by default.  The paths below that actually queue a
    * server-side CopyArea explicitly set it back to true before the image is
    * consumed.
    */
   bool fence_await = false;
   int buf_id;

   if (buffer_type == loader_dri3_buffer_back) {
      draw->back_format = fourcc;

      bool rotate = !draw->prefer_back_buffer_reuse ||
                    (draw->send_sbc > 0 && draw->cur_blit_source == -1 &&
                     !draw->queries_buffer_age);
      buf_id = dri3_find_back(draw, rotate);

      if (buf_id < 0)
         return NULL;
   } else {
      buf_id = LOADER_DRI3_FRONT_ID;
   }

   buffer = draw->buffers[buf_id];

   /* Allocate a new buffer if there isn't an old one, if that
    * old one is the wrong size, or if it's suboptimal
    */
   if (!buffer || buffer->width != draw->width ||
       buffer->height != draw->height ||
       buffer->reallocate) {
      struct loader_dri3_buffer *new_buffer;

      /* Allocate the new buffers
       */
      new_buffer = dri3_alloc_render_buffer(draw,
                                            fourcc,
                                            draw->width,
                                            draw->height,
                                            draw->depth);
      if (!new_buffer)
         return NULL;

      /* When resizing, copy the contents of the old buffer, waiting for that
       * copy to complete using our fences before proceeding
       */
      if ((buffer_type == loader_dri3_buffer_back ||
           (buffer_type == loader_dri3_buffer_front && draw->have_fake_front))
          && buffer) {

         /* Fill the new buffer with data from an old buffer */
         if (!loader_dri3_blit_image(draw,
                                     new_buffer->image,
                                     buffer->image,
                                     0, 0,
                                     MIN2(buffer->width, new_buffer->width),
                                     MIN2(buffer->height, new_buffer->height),
                                     0, 0, 0) &&
             !buffer->linear_buffer) {
            dri3_fence_reset(draw->conn, new_buffer);
            dri3_copy_area(draw->conn,
                           buffer->pixmap,
                           new_buffer->pixmap,
                           dri3_drawable_gc(draw),
                           0, 0, 0, 0,
                           draw->width, draw->height);
            dri3_fence_trigger(draw->conn, new_buffer);
            fence_await = true;
         }
         dri3_free_render_buffer(draw, buf_id);
      } else if (buffer_type == loader_dri3_buffer_front) {
         /* Fill the new fake front with data from a real front */
         loader_dri3_swapbuffer_barrier(draw);
         dri3_fence_reset(draw->conn, new_buffer);
         dri3_copy_area(draw->conn,
                        draw->drawable,
                        new_buffer->pixmap,
                        dri3_drawable_gc(draw),
                        0, 0, 0, 0,
                        draw->width, draw->height);
         dri3_fence_trigger(draw->conn, new_buffer);

         if (new_buffer->linear_buffer) {
            dri3_fence_await(draw->conn, draw, new_buffer);
            (void) loader_dri3_blit_image(draw,
                                          new_buffer->image,
                                          new_buffer->linear_buffer,
                                          0, 0, draw->width, draw->height,
                                          0, 0, 0);
         } else
            fence_await = true;
      }
      buffer = new_buffer;
      dri3_set_render_buffer(draw, buf_id, buffer);
   }

   if (fence_await)
      dri3_fence_await(draw->conn, draw, buffer);

   /*
    * Do we need to preserve the content of a previous buffer?
    *
    * Note that this blit is needed only to avoid a wait for a buffer that
    * is currently in the flip chain or being scanned out from. That's really
    * a tradeoff. If we're ok with the wait we can reduce the number of back
    * buffers to 1 for SWAP_EXCHANGE, and 1 for SWAP_COPY,
    * but in the latter case we must disallow page-flipping.
    */
   if (buffer_type == loader_dri3_buffer_back &&
       draw->cur_blit_source != -1 &&
       draw->buffers[draw->cur_blit_source] &&
       buffer != draw->buffers[draw->cur_blit_source]) {

      struct loader_dri3_buffer *source = draw->buffers[draw->cur_blit_source];

      /* Avoid flushing here. Will propably do good for tiling hardware. */
      (void) loader_dri3_blit_image(draw,
                                    buffer->image,
                                    source->image,
                                    0, 0, draw->width, draw->height,
                                    0, 0, 0);
      buffer->last_swap = source->last_swap;
      draw->cur_blit_source = -1;
   }
   /* Return the requested buffer */
   return buffer;
}

/** dri3_free_buffers
 *
 * Free the front bufffer or all of the back buffers. Used
 * when the application changes which buffers it needs
 */
static void
dri3_free_buffers(struct dri_drawable *driDrawable,
                  enum loader_dri3_buffer_type buffer_type,
                  struct loader_dri3_drawable *draw)
{
   int first_id;
   int n_id;
   int buf_id;

   switch (buffer_type) {
   case loader_dri3_buffer_back:
      dx_teardown(draw);
      first_id = LOADER_DRI3_BACK_ID(0);
      n_id = LOADER_DRI3_MAX_BACK;
      draw->cur_blit_source = -1;
      break;
   case loader_dri3_buffer_front:
      first_id = LOADER_DRI3_FRONT_ID;
      /* Don't free a fake front holding new backbuffer content. */
      n_id = (draw->cur_blit_source == LOADER_DRI3_FRONT_ID) ? 0 : 1;
      break;
   default:
      UNREACHABLE("unhandled buffer_type");
   }

   for (buf_id = first_id; buf_id < first_id + n_id; buf_id++)
      dri3_free_render_buffer(draw, buf_id);
}

/** loader_dri3_get_buffers
 *
 * The published buffer allocation API.
 * Returns all of the necessary buffers, allocating
 * as needed.
 */
int
loader_dri3_get_buffers(struct dri_drawable *driDrawable,
                        unsigned int format,
                        uint32_t *stamp,
                        void *loaderPrivate,
                        uint32_t buffer_mask,
                        struct __DRIimageList *buffers)
{
   struct loader_dri3_drawable *draw = loaderPrivate;
   struct loader_dri3_buffer   *front, *back;
   int fourcc = loader_pipe_format_to_fourcc(format);
   int buf_id;

   buffers->image_mask = 0;
   buffers->front = NULL;
   buffers->back = NULL;

   if (!dri3_update_drawable(draw))
      return false;

   dri3_update_max_num_back(draw);

   /* Free no longer needed back buffers (keep DisplayX+ swapchain slots intact) */
   if (!draw->dx_created) {
      for (buf_id = 0; buf_id < LOADER_DRI3_MAX_BACK; buf_id++) {
         int buffer_age;

         back = draw->buffers[buf_id];
         if (!back || !back->last_swap || draw->cur_blit_source == buf_id)
            continue;

         buffer_age = draw->send_sbc - back->last_swap + 1;
         if (buffer_age > 200)
            dri3_free_render_buffer(draw, buf_id);
      }
   }

   /* pixmaps always have front buffers.
    */
   if (draw->type != LOADER_DRI3_DRAWABLE_WINDOW)
      buffer_mask |= __DRI_IMAGE_BUFFER_FRONT;

   if (buffer_mask & __DRI_IMAGE_BUFFER_FRONT) {
      /* All pixmaps are owned by the server gpu.
       * When we use a different gpu, we can't use the pixmap
       * as buffer since it is potentially tiled a way
       * our device can't understand. In this case, use
       * a fake front buffer. Hopefully the pixmap
       * content will get synced with the fake front
       * buffer.
       */
      if (draw->type != LOADER_DRI3_DRAWABLE_WINDOW &&
          draw->dri_screen_render_gpu == draw->dri_screen_display_gpu)
         front = dri3_get_pixmap_buffer(driDrawable,
                                        fourcc,
                                        loader_dri3_buffer_front,
                                        draw);
      else
         front = dri3_get_buffer(driDrawable,
                                 fourcc,
                                 loader_dri3_buffer_front,
                                 draw);

      if (!front)
         return false;
   } else {
      dri3_free_buffers(driDrawable, loader_dri3_buffer_front, draw);
      draw->have_fake_front = 0;
      front = NULL;
   }

   if (buffer_mask & __DRI_IMAGE_BUFFER_BACK) {
      back = dri3_get_buffer(driDrawable,
                             fourcc,
                             loader_dri3_buffer_back,
                             draw);
      if (!back)
         return false;
      draw->have_back = 1;
   } else {
      dri3_free_buffers(driDrawable, loader_dri3_buffer_back, draw);
      draw->have_back = 0;
      back = NULL;
   }

   if (front) {
      buffers->image_mask |= __DRI_IMAGE_BUFFER_FRONT;
      buffers->front = front->image;
      draw->have_fake_front =
         draw->dri_screen_render_gpu != draw->dri_screen_display_gpu ||
         draw->type == LOADER_DRI3_DRAWABLE_WINDOW;
   }

   if (back) {
      buffers->image_mask |= __DRI_IMAGE_BUFFER_BACK;
      buffers->back = back->image;
   }

   draw->stamp = stamp;

   return true;
}

/** loader_dri3_update_drawable_geometry
 *
 * Get the current drawable geometry.
 */
void
loader_dri3_update_drawable_geometry(struct loader_dri3_drawable *draw)
{
   xcb_get_geometry_cookie_t geom_cookie;
   xcb_get_geometry_reply_t *geom_reply;

   geom_cookie = xcb_get_geometry(draw->conn, draw->drawable);

   geom_reply = xcb_get_geometry_reply(draw->conn, geom_cookie, NULL);

   if (geom_reply) {
      bool changed = draw->width != geom_reply->width || draw->height != geom_reply->height;
      draw->width = geom_reply->width;
      draw->height = geom_reply->height;
      if (changed) {
         draw->vtable->set_drawable_size(draw, draw->width, draw->height);
         dri_invalidate_drawable(draw->dri_drawable);
      }

      free(geom_reply);
   }
}

/**
 * Make sure the server has flushed all pending swap buffers to hardware
 * for this drawable. Ideally we'd want to send an X protocol request to
 * have the server block our connection until the swaps are complete. That
 * would avoid the potential round-trip here.
 */
void
loader_dri3_swapbuffer_barrier(struct loader_dri3_drawable *draw)
{
   int64_t ust, msc, sbc;

   (void) loader_dri3_wait_for_sbc(draw, 0, &ust, &msc, &sbc);
}

/**
 * Perform any cleanup associated with a close screen operation.
 * \param dri_screen[in,out] Pointer to struct dri_screen about to be closed.
 *
 * This function destroys the screen's cached swap context if any.
 */
void
loader_dri3_close_screen(struct dri_screen *dri_screen)
{
   simple_mtx_lock(&blit_context.mtx);
   if (blit_context.ctx && blit_context.cur_screen == dri_screen) {
      driDestroyContext(blit_context.ctx);
      blit_context.ctx = NULL;
   }
   simple_mtx_unlock(&blit_context.mtx);
}

/**
 * Find a backbuffer slot - potentially allocating a back buffer
 *
 * \param draw[in,out]  Pointer to the drawable for which to find back.
 * \return Pointer to a new back buffer or NULL if allocation failed or was
 * not mandated.
 *
 * Find a potentially new back buffer, and if it's not been allocated yet and
 * in addition needs initializing, then try to allocate and initialize it.
 */
static struct loader_dri3_buffer *
dri3_find_back_alloc(struct loader_dri3_drawable *draw)
{
   struct loader_dri3_buffer *back;
   int id;

   id = dri3_find_back(draw, false);
   if (id < 0)
      return NULL;

   back = draw->buffers[id];
   /* Allocate a new back if we haven't got one */
   if (!back && draw->back_format != DRM_FORMAT_INVALID &&
       dri3_update_drawable(draw))
      back = dri3_alloc_render_buffer(draw, draw->back_format,
                                      draw->width, draw->height, draw->depth);

   if (!back)
      return NULL;

   dri3_set_render_buffer(draw, id, back);

   /* If necessary, prefill the back with data. */
   if (draw->cur_blit_source != -1 &&
       draw->buffers[draw->cur_blit_source] &&
       back != draw->buffers[draw->cur_blit_source]) {
      struct loader_dri3_buffer *source = draw->buffers[draw->cur_blit_source];

      dri3_fence_await(draw->conn, draw, source);
      dri3_fence_await(draw->conn, draw, back);
      (void) loader_dri3_blit_image(draw,
                                    back->image,
                                    source->image,
                                    0, 0, draw->width, draw->height,
                                    0, 0, 0);
      back->last_swap = source->last_swap;
      draw->cur_blit_source = -1;
   }

   return back;
}
