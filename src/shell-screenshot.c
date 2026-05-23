/* -*- mode: C; c-file-style: "gnu"; indent-tabs-mode: nil; -*- */

#include "config.h"

#include <clutter/clutter.h>
#include <cogl/cogl.h>
#include <meta/display.h>
#include <meta/util.h>
#include <meta/meta-backend.h>
#include <meta/meta-plugin.h>
#include <meta/meta-cursor-tracker.h>
#include <st/st.h>

#ifdef HAVE_HDR_SCREENSHOTS
#include <math.h>
#include <png.h>
#include <setjmp.h>
#include <stdint.h>
#endif

#include "shell-global.h"
#include "shell-screenshot.h"
#include "shell-util.h"

typedef enum _ShellScreenshotFlag
{
  SHELL_SCREENSHOT_FLAG_NONE,
  SHELL_SCREENSHOT_FLAG_INCLUDE_CURSOR,
} ShellScreenshotFlag;

typedef enum _ShellScreenshotMode
{
  SHELL_SCREENSHOT_SCREEN,
  SHELL_SCREENSHOT_WINDOW,
  SHELL_SCREENSHOT_AREA,
} ShellScreenshotMode;

enum
{
  SCREENSHOT_TAKEN,

  LAST_SIGNAL
};

static guint signals[LAST_SIGNAL] = { 0, };

typedef struct _ShellScreenshot
{
  GObject parent_instance;

  ShellGlobal *global;

  GOutputStream *stream;
  ShellScreenshotFlag flags;
  ShellScreenshotMode mode;

  GDateTime *datetime;

  cairo_surface_t *image;
  MtkRectangle screenshot_area;

  gboolean include_frame;

  /* HDR capture (RGBA half-float, BT.2020 / PQ); image is NULL when this is set. */
  gboolean is_hdr;
  uint16_t *hdr_pixels;
  int hdr_width;
  int hdr_height;
  int hdr_stride;

  float scale;
  ClutterContent *cursor_content;
  graphene_point_t cursor_point;
  float cursor_scale;
} ShellScreenshot;

G_DEFINE_FINAL_TYPE (ShellScreenshot, shell_screenshot, G_TYPE_OBJECT);

static void
shell_screenshot_class_init (ShellScreenshotClass *screenshot_class)
{
  signals[SCREENSHOT_TAKEN] =
    g_signal_new ("screenshot-taken",
                  G_TYPE_FROM_CLASS(screenshot_class),
                  G_SIGNAL_RUN_LAST,
                  0,
                  NULL, NULL, NULL,
                  G_TYPE_NONE,
                  1,
                  MTK_TYPE_RECTANGLE);
}

static void
shell_screenshot_init (ShellScreenshot *screenshot)
{
  screenshot->global = shell_global_get ();
}

static void
on_screenshot_written (GObject      *source,
                       GAsyncResult *task,
                       gpointer      user_data)
{
  ShellScreenshot *screenshot = SHELL_SCREENSHOT (source);
  GTask *result = user_data;

  g_task_return_boolean (result, g_task_propagate_boolean (G_TASK (task), NULL));
  g_object_unref (result);

  g_clear_pointer (&screenshot->image, cairo_surface_destroy);
  g_clear_pointer (&screenshot->hdr_pixels, g_free);
  g_clear_object (&screenshot->stream);
  g_clear_pointer (&screenshot->datetime, g_date_time_unref);
  screenshot->is_hdr = FALSE;
  screenshot->hdr_width = screenshot->hdr_height = screenshot->hdr_stride = 0;
}

static cairo_format_t
util_cairo_format_for_content (cairo_content_t content)
{
  switch (content)
    {
    case CAIRO_CONTENT_COLOR:
      return CAIRO_FORMAT_RGB24;
    case CAIRO_CONTENT_ALPHA:
      return CAIRO_FORMAT_A8;
    case CAIRO_CONTENT_COLOR_ALPHA:
    default:
      return CAIRO_FORMAT_ARGB32;
    }
}

static cairo_surface_t *
util_cairo_surface_coerce_to_image (cairo_surface_t *surface,
                                    cairo_content_t  content,
                                    int              src_x,
                                    int              src_y,
                                    int              width,
                                    int              height)
{
  cairo_surface_t *copy;
  cairo_t *cr;

  copy = cairo_image_surface_create (util_cairo_format_for_content (content),
                                     width,
                                     height);

  cr = cairo_create (copy);
  cairo_set_operator (cr, CAIRO_OPERATOR_SOURCE);
  cairo_set_source_surface (cr, surface, -src_x, -src_y);
  cairo_paint (cr);
  cairo_destroy (cr);

  return copy;
}

static void
convert_alpha (guchar *dest_data,
               int     dest_stride,
               guchar *src_data,
               int     src_stride,
               int     src_x,
               int     src_y,
               int     width,
               int     height)
{
  int x, y;

  src_data += src_stride * src_y + src_x * 4;

  for (y = 0; y < height; y++)
    {
      uint32_t *src = (guint32 *) src_data;

      for (x = 0; x < width; x++)
        {
          unsigned int alpha = src[x] >> 24;

          if (alpha == 0)
            {
              dest_data[x * 4 + 0] = 0;
              dest_data[x * 4 + 1] = 0;
              dest_data[x * 4 + 2] = 0;
            }
          else
            {
              dest_data[x * 4 + 0] = (((src[x] & 0xff0000) >> 16) * 255 + alpha / 2) / alpha;
              dest_data[x * 4 + 1] = (((src[x] & 0x00ff00) >>  8) * 255 + alpha / 2) / alpha;
              dest_data[x * 4 + 2] = (((src[x] & 0x0000ff) >>  0) * 255 + alpha / 2) / alpha;
            }
          dest_data[x * 4 + 3] = alpha;
        }

      src_data += src_stride;
      dest_data += dest_stride;
    }
}

static void
convert_no_alpha (guchar *dest_data,
                  int     dest_stride,
                  guchar *src_data,
                  int     src_stride,
                  int     src_x,
                  int     src_y,
                  int     width,
                  int     height)
{
  int x, y;

  src_data += src_stride * src_y + src_x * 4;

  for (y = 0; y < height; y++)
    {
      uint32_t *src = (uint32_t *) src_data;

      for (x = 0; x < width; x++)
        {
          dest_data[x * 3 + 0] = src[x] >> 16;
          dest_data[x * 3 + 1] = src[x] >>  8;
          dest_data[x * 3 + 2] = src[x];
        }

      src_data += src_stride;
      dest_data += dest_stride;
    }
}

static GdkPixbuf *
util_pixbuf_from_surface (cairo_surface_t *surface,
                          gint             src_x,
                          gint             src_y,
                          gint             width,
                          gint             height)
{
  cairo_content_t content;
  GdkPixbuf *dest;

  /* General sanity checks */
  g_return_val_if_fail (surface != NULL, NULL);
  g_return_val_if_fail (width > 0 && height > 0, NULL);

  content = cairo_surface_get_content (surface) | CAIRO_CONTENT_COLOR;
  dest = gdk_pixbuf_new (GDK_COLORSPACE_RGB,
                         !!(content & CAIRO_CONTENT_ALPHA),
                         8,
                         width, height);

  if (cairo_surface_get_type (surface) == CAIRO_SURFACE_TYPE_IMAGE &&
      cairo_image_surface_get_format (surface) == util_cairo_format_for_content (content))
    {
      surface = cairo_surface_reference (surface);
    }
  else
    {
      surface = util_cairo_surface_coerce_to_image (surface, content,
                                                    src_x, src_y,
                                                    width, height);
      src_x = 0;
      src_y = 0;
    }
  cairo_surface_flush (surface);
  if (cairo_surface_status (surface) || dest == NULL)
    {
      cairo_surface_destroy (surface);
      g_clear_object (&dest);
      return NULL;
    }

  if (gdk_pixbuf_get_has_alpha (dest))
    {
      convert_alpha (gdk_pixbuf_get_pixels (dest),
                     gdk_pixbuf_get_rowstride (dest),
                     cairo_image_surface_get_data (surface),
                     cairo_image_surface_get_stride (surface),
                     src_x, src_y,
                     width, height);
    }
  else
    {
      convert_no_alpha (gdk_pixbuf_get_pixels (dest),
                        gdk_pixbuf_get_rowstride (dest),
                        cairo_image_surface_get_data (surface),
                        cairo_image_surface_get_stride (surface),
                        src_x, src_y,
                        width, height);
    }

  cairo_surface_destroy (surface);

  return dest;
}

#ifdef HAVE_HDR_SCREENSHOTS

static gboolean
view_is_hdr (ClutterStageView *view)
{
  /*
   * Mutter's per-view "color state" is the blending color state (sRGB /
   * Gamma 2.2 even on HDR PQ outputs, see
   * clutter_color_state_params_get_blending in mutter). The actual destination
   * color state is on the output, so check that one.
   */
  ClutterColorState *color_state;
  ClutterEncodingRequiredFormat fmt;

  color_state = clutter_stage_view_get_output_color_state (view);
  if (!color_state)
    color_state = clutter_stage_view_get_color_state (view);
  if (!color_state)
    return FALSE;

  fmt = clutter_color_state_required_format (color_state);
  if (fmt != CLUTTER_ENCODING_REQUIRED_FORMAT_UINT8)
    return TRUE;

  if (CLUTTER_IS_COLOR_STATE_PARAMS (color_state))
    {
      ClutterColorStateParams *params = CLUTTER_COLOR_STATE_PARAMS (color_state);
      const ClutterEOTF *eotf = clutter_color_state_params_get_eotf (params);

      if (eotf->type == CLUTTER_EOTF_TYPE_NAMED &&
          (eotf->tf_name == CLUTTER_TRANSFER_FUNCTION_PQ ||
           eotf->tf_name == CLUTTER_TRANSFER_FUNCTION_LINEAR))
        return TRUE;

      if (CLUTTER_IS_COLOR_STATE_PARAMS (color_state))
        {
          const ClutterColorimetry *cm =
            clutter_color_state_params_get_colorimetry (params);

          if (cm->type == CLUTTER_COLORIMETRY_TYPE_COLORSPACE &&
              cm->colorspace == CLUTTER_COLORSPACE_BT2020)
            return TRUE;
        }
    }

  return FALSE;
}

static ClutterColorState *
pick_screenshot_color_state (ClutterStage       *stage,
                             const MtkRectangle *rect)
{
  ClutterActor *stage_actor = CLUTTER_ACTOR (stage);
  ClutterContext *ctx;
  GList *views;
  gboolean any_hdr = FALSE;

  views = clutter_actor_peek_stage_views (stage_actor);
  for (GList *l = views; l; l = l->next)
    {
      ClutterStageView *view = l->data;
      MtkRectangle layout;
      MtkRectangle intersection;

      clutter_stage_view_get_layout (view, &layout);
      if (!mtk_rectangle_intersect (rect, &layout, &intersection))
        continue;

      if (view_is_hdr (view))
        {
          any_hdr = TRUE;
          break;
        }
    }

  if (!any_hdr)
    return NULL;

  ctx = clutter_actor_get_context (stage_actor);
  return clutter_color_state_params_new_full (ctx,
                                              CLUTTER_COLORSPACE_BT2020,
                                              CLUTTER_TRANSFER_FUNCTION_PQ,
                                              NULL,
                                              0.f,
                                              0.005f,
                                              10000.f,
                                              203.f,
                                              10000.f);
}

/* PQ inverse OETF: linear (normalized to 1.0 = 10000 nits) -> PQ-encoded [0,1] */
static inline float
pq_encode (float linear)
{
  const float c1 = 0.8359375f;
  const float c2 = 18.8515625f;
  const float c3 = 18.6875f;
  const float m1 = 0.1593017578125f;
  const float m2 = 78.84375f;
  float xm;

  if (!(linear > 0.f))
    return 0.f;
  if (linear > 1.f)
    linear = 1.f;

  xm = powf (linear, m1);
  return powf ((c1 + c2 * xm) / (1.f + c3 * xm), m2);
}

/* PQ EOTF: PQ-encoded [0,1] -> linear (normalized to 1.0 = 10000 nits) */
static inline float
pq_decode (float pq)
{
  const float c1 = 0.8359375f;
  const float c2 = 18.8515625f;
  const float c3 = 18.6875f;
  const float m1 = 0.1593017578125f;
  const float m2 = 78.84375f;
  float p, num, den;

  if (!(pq > 0.f))
    return 0.f;
  if (pq > 1.f)
    pq = 1.f;

  p = powf (pq, 1.f / m2);
  num = p - c1;
  if (num < 0.f)
    num = 0.f;
  den = c2 - c3 * p;
  if (den <= 0.f)
    return 1.f;

  return powf (num / den, 1.f / m1);
}

static inline float
srgb_decode (float c)
{
  if (c <= 0.04045f)
    return c / 12.92f;
  return powf ((c + 0.055f) / 1.055f, 2.4f);
}

static inline float
srgb_encode (float c)
{
  if (!(c > 0.f))
    return 0.f;
  if (c >= 1.f)
    return 1.f;
  if (c <= 0.0031308f)
    return c * 12.92f;
  return 1.055f * powf (c, 1.f / 2.4f) - 0.055f;
}

/* sRGB linear primaries -> BT.2020 linear primaries (D65). */
static inline void
srgb_to_bt2020_linear (float r, float g, float b,
                       float *out_r, float *out_g, float *out_b)
{
  *out_r = 0.6274040f * r + 0.3292820f * g + 0.0433136f * b;
  *out_g = 0.0690970f * r + 0.9195400f * g + 0.0113612f * b;
  *out_b = 0.0163916f * r + 0.0880132f * g + 0.8955950f * b;
}

/* IEEE 754 binary16 -> binary32. Handles normals, subnormals, inf, NaN. */
static inline float
half_to_float (uint16_t h)
{
  uint32_t sign = (h >> 15) & 0x1u;
  uint32_t exp  = (h >> 10) & 0x1fu;
  uint32_t mant = h & 0x3ffu;
  uint32_t bits;

  if (exp == 0)
    {
      if (mant == 0)
        {
          bits = sign << 31;
        }
      else
        {
          /* Subnormal: normalize. */
          while ((mant & 0x400u) == 0)
            {
              mant <<= 1;
              exp -= 1;
            }
          exp += 1;
          mant &= 0x3ffu;
          bits = (sign << 31) | ((exp + 112) << 23) | (mant << 13);
        }
    }
  else if (exp == 31)
    {
      bits = (sign << 31) | 0x7f800000u | (mant << 13);
    }
  else
    {
      bits = (sign << 31) | ((exp + 112) << 23) | (mant << 13);
    }

  float f;
  memcpy (&f, &bits, sizeof (f));
  return f;
}

static uint16_t *
convert_fp16_pq_to_uint16_rgba (const uint16_t *src,
                                int             width,
                                int             height,
                                int             src_stride_bytes)
{
  uint16_t *dst;
  size_t dst_stride = (size_t) width * 4 * sizeof (uint16_t);

  dst = g_malloc (dst_stride * (size_t) height);

  for (int y = 0; y < height; y++)
    {
      const uint16_t *row = (const uint16_t *) ((const uint8_t *) src + (size_t) y * src_stride_bytes);
      uint16_t *out = dst + (size_t) y * width * 4;

      for (int x = 0; x < width; x++)
        {
          for (int c = 0; c < 4; c++)
            {
              float v = half_to_float (row[x * 4 + c]);

              if (!(v > 0.f))
                v = 0.f;
              else if (v > 1.f)
                v = 1.f;

              out[x * 4 + c] = (uint16_t) (v * 65535.f + 0.5f);
            }
        }
    }

  return dst;
}

typedef struct
{
  GOutputStream *stream;
  GError *error;
} HdrPngWriteCtx;

static void
hdr_png_write_cb (png_structp png_ptr,
                  png_bytep   data,
                  size_t      length)
{
  HdrPngWriteCtx *ctx = png_get_io_ptr (png_ptr);

  if (ctx->error)
    return;

  if (!g_output_stream_write_all (ctx->stream, data, length, NULL, NULL, &ctx->error))
    png_error (png_ptr, ctx->error ? ctx->error->message : "Output stream write failed");
}

static void
hdr_png_flush_cb (png_structp png_ptr)
{
}

static void
hdr_png_error_cb (png_structp png_ptr,
                  png_const_charp msg)
{
  HdrPngWriteCtx *ctx = png_get_error_ptr (png_ptr);

  if (ctx && !ctx->error)
    {
      g_set_error (&ctx->error, G_IO_ERROR, G_IO_ERROR_FAILED,
                   "libpng: %s", msg);
    }

  png_longjmp (png_ptr, 1);
}

static void
hdr_png_warning_cb (png_structp png_ptr,
                    png_const_charp msg)
{
  g_warning ("libpng (HDR screenshot): %s", msg);
}

static gboolean
write_hdr_png (GOutputStream  *stream,
               const uint16_t *rgba16,
               int             width,
               int             height,
               GDateTime      *datetime,
               GError        **error)
{
  HdrPngWriteCtx ctx = { stream, NULL };
  png_structp png = NULL;
  png_infop info = NULL;
  g_autofree char *creation_time = NULL;
  gboolean success = FALSE;
  png_text text_chunks[2];
  png_bytep *rows = NULL;

  png = png_create_write_struct (PNG_LIBPNG_VER_STRING, &ctx,
                                 hdr_png_error_cb,
                                 hdr_png_warning_cb);
  if (!png)
    {
      g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_FAILED,
                           "Failed to allocate libpng write struct");
      return FALSE;
    }

  info = png_create_info_struct (png);
  if (!info)
    {
      png_destroy_write_struct (&png, NULL);
      g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_FAILED,
                           "Failed to allocate libpng info struct");
      return FALSE;
    }

  if (setjmp (png_jmpbuf (png)))
    goto done;

  png_set_write_fn (png, &ctx, hdr_png_write_cb, hdr_png_flush_cb);

  png_set_IHDR (png, info,
                (png_uint_32) width, (png_uint_32) height,
                16,
                PNG_COLOR_TYPE_RGB_ALPHA,
                PNG_INTERLACE_NONE,
                PNG_COMPRESSION_TYPE_DEFAULT,
                PNG_FILTER_TYPE_DEFAULT);

#ifdef HAVE_PNG_SET_CICP
  png_set_cICP (png, info,
                9,   /* colour primaries: BT.2020 */
                16,  /* transfer characteristics: SMPTE ST 2084 (PQ) */
                0,   /* matrix coefficients: identity */
                1);  /* video full range flag: full range */
#else
  {
    png_unknown_chunk cicp_chunk;
    static png_byte cicp_data[4] = { 9, 16, 0, 1 };

    memset (&cicp_chunk, 0, sizeof (cicp_chunk));
    memcpy (cicp_chunk.name, "cICP", 5);
    cicp_chunk.data = cicp_data;
    cicp_chunk.size = sizeof (cicp_data);
    cicp_chunk.location = PNG_HAVE_IHDR;

    png_set_keep_unknown_chunks (png, PNG_HANDLE_CHUNK_ALWAYS,
                                 (png_const_bytep) "cICP", 1);
    png_set_unknown_chunks (png, info, &cicp_chunk, 1);
  }
#endif

  creation_time = g_date_time_format (datetime, "%c");
  if (!creation_time)
    creation_time = g_date_time_format (datetime, "%FT%T%z");

  memset (text_chunks, 0, sizeof (text_chunks));
  text_chunks[0].compression = PNG_TEXT_COMPRESSION_NONE;
  text_chunks[0].key = (png_charp) "Software";
  text_chunks[0].text = (png_charp) "gnome-screenshot";
  text_chunks[1].compression = PNG_TEXT_COMPRESSION_NONE;
  text_chunks[1].key = (png_charp) "Creation Time";
  text_chunks[1].text = creation_time ? creation_time : (png_charp) "";
  png_set_text (png, info, text_chunks, 2);

  png_write_info (png, info);

#if G_BYTE_ORDER == G_LITTLE_ENDIAN
  png_set_swap (png);
#endif

  rows = g_new (png_bytep, height);
  for (int y = 0; y < height; y++)
    rows[y] = (png_bytep) (rgba16 + (size_t) y * width * 4);

  png_write_image (png, rows);
  png_write_end (png, info);

  success = TRUE;

done:
  g_free (rows);
  png_destroy_write_struct (&png, &info);

  if (!success)
    {
      if (ctx.error)
        g_propagate_error (error, ctx.error);
      else
        g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_FAILED,
                             "Failed to write HDR PNG");
    }

  return success;
}

/*
 * Like clutter_stage_paint_to_content() in mutter, but allocates the
 * destination CoglTexture in COGL_PIXEL_FORMAT_RGBA_FP_16161616 so the HDR
 * pixel data survives. Used by the interactive screenshot path.
 */
static ClutterContent *
do_grab_hdr_stage_content (ClutterStage       *stage,
                           const MtkRectangle *rect,
                           float               scale,
                           ClutterColorState  *color_state,
                           ClutterPaintFlag    paint_flags,
                           GError            **error)
{
  ClutterContext *clutter_context =
    clutter_actor_get_context (CLUTTER_ACTOR (stage));
  ClutterBackend *backend = clutter_context_get_backend (clutter_context);
  CoglContext *cogl_context = clutter_backend_get_cogl_context (backend);
  int tex_w, tex_h;
  CoglTexture *texture;
  CoglOffscreen *offscreen;
  g_autoptr (CoglFramebuffer) framebuffer = NULL;

  tex_w = (int) roundf (rect->width * scale);
  tex_h = (int) roundf (rect->height * scale);

  texture = cogl_texture_2d_new_with_format (cogl_context,
                                             tex_w, tex_h,
                                             COGL_PIXEL_FORMAT_RGBA_FP_16161616);
  if (!texture)
    {
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_FAILED,
                   "Failed to create HDR FP16 %dx%d texture", tex_w, tex_h);
      return NULL;
    }

  offscreen = cogl_offscreen_new_with_texture (texture);
  framebuffer = COGL_FRAMEBUFFER (offscreen);
  g_object_unref (texture);

  if (!cogl_framebuffer_allocate (framebuffer, error))
    return NULL;

  clutter_stage_paint_to_framebuffer (stage, framebuffer, rect, scale,
                                      color_state, paint_flags);

  return clutter_texture_content_new_from_texture (cogl_offscreen_get_texture (offscreen),
                                                   NULL);
}

/* Defined in the second HDR block below; forward-declared here so the window
 * screenshot path can use it. */
static void hdr_composite_cursor (uint16_t *hdr_pixels,
                                  int       hdr_width,
                                  int       hdr_height,
                                  const uint8_t *cursor_argb,
                                  int       cursor_width,
                                  int       cursor_height,
                                  int       cursor_stride,
                                  int       dst_x,
                                  int       dst_y,
                                  float     cursor_pixel_scale);

#endif /* HAVE_HDR_SCREENSHOTS */

static void
write_screenshot_thread (GTask        *result,
                         gpointer      object,
                         gpointer      task_data,
                         GCancellable *cancellable)
{
  ShellScreenshot *screenshot = SHELL_SCREENSHOT (object);
  g_autoptr (GOutputStream) stream = NULL;
  g_autoptr(GdkPixbuf) pixbuf = NULL;
  g_autofree char *creation_time = NULL;
  GError *error = NULL;

  g_assert (screenshot != NULL);

  stream = g_object_ref (screenshot->stream);

#ifdef HAVE_HDR_SCREENSHOTS
  if (screenshot->is_hdr)
    {
      g_autofree uint16_t *rgba16 = NULL;

      rgba16 = convert_fp16_pq_to_uint16_rgba (screenshot->hdr_pixels,
                                               screenshot->hdr_width,
                                               screenshot->hdr_height,
                                               screenshot->hdr_stride);

      if (!write_hdr_png (stream, rgba16,
                          screenshot->hdr_width,
                          screenshot->hdr_height,
                          screenshot->datetime,
                          &error))
        g_task_return_error (result, error);
      else
        g_task_return_boolean (result, TRUE);

      return;
    }
#endif

  pixbuf = util_pixbuf_from_surface (screenshot->image,
                                     0, 0,
                                     cairo_image_surface_get_width (screenshot->image),
                                     cairo_image_surface_get_height (screenshot->image));
  creation_time = g_date_time_format (screenshot->datetime, "%c");

  if (!creation_time)
    creation_time = g_date_time_format (screenshot->datetime, "%FT%T%z");

  gdk_pixbuf_save_to_stream (pixbuf, stream, "png", NULL, &error,
                             "tEXt::Software", "gnome-screenshot",
                             "tEXt::Creation Time", creation_time,
                             NULL);

  if (error)
    g_task_return_error (result, error);
  else
    g_task_return_boolean (result, TRUE);
}

static void
do_grab_screenshot (ShellScreenshot     *screenshot,
                    int                  x,
                    int                  y,
                    int                  width,
                    int                  height,
                    ShellScreenshotFlag  flags)
{
  ClutterStage *stage = shell_global_get_stage (screenshot->global);
  MtkRectangle screenshot_rect = { x, y, width, height };
  int image_width;
  int image_height;
  float scale;
  ClutterPaintFlag paint_flags = CLUTTER_PAINT_FLAG_NONE;
  g_autoptr (GError) error = NULL;
#ifdef HAVE_HDR_SCREENSHOTS
  g_autoptr (ClutterColorState) hdr_color_state = NULL;
#endif

  clutter_stage_get_capture_final_size (stage, &screenshot_rect,
                                        &image_width,
                                        &image_height,
                                        &scale);

  if (flags & SHELL_SCREENSHOT_FLAG_INCLUDE_CURSOR)
    paint_flags |= CLUTTER_PAINT_FLAG_FORCE_CURSORS;
  else
    paint_flags |= CLUTTER_PAINT_FLAG_NO_CURSORS;

#ifdef HAVE_HDR_SCREENSHOTS
  hdr_color_state = pick_screenshot_color_state (stage, &screenshot_rect);
  if (hdr_color_state)
    {
      int stride = image_width * 4 * (int) sizeof (uint16_t);
      uint16_t *pixels = g_malloc ((size_t) stride * (size_t) image_height);

      if (!clutter_stage_paint_to_buffer (stage, &screenshot_rect, scale,
                                          (uint8_t *) pixels,
                                          stride,
                                          COGL_PIXEL_FORMAT_RGBA_FP_16161616,
                                          hdr_color_state,
                                          paint_flags,
                                          &error))
        {
          g_free (pixels);
          g_warning ("Failed to take HDR screenshot: %s", error->message);
          return;
        }

      screenshot->hdr_pixels = pixels;
      screenshot->hdr_width = image_width;
      screenshot->hdr_height = image_height;
      screenshot->hdr_stride = stride;
      screenshot->is_hdr = TRUE;
      screenshot->datetime = g_date_time_new_now_local ();
      return;
    }
#endif

  {
    cairo_surface_t *image;

    image = cairo_image_surface_create (CAIRO_FORMAT_ARGB32,
                                        image_width, image_height);

    if (!clutter_stage_paint_to_buffer (stage, &screenshot_rect, scale,
                                        cairo_image_surface_get_data (image),
                                        cairo_image_surface_get_stride (image),
                                        COGL_PIXEL_FORMAT_CAIRO_ARGB32_COMPAT,
                                        NULL,
                                        paint_flags,
                                        &error))
      {
        cairo_surface_destroy (image);
        g_warning ("Failed to take screenshot: %s", error->message);
        return;
      }

    screenshot->image = image;
  }

  screenshot->datetime = g_date_time_new_now_local ();
}

static void
draw_cursor_image (cairo_surface_t *surface,
                   MtkRectangle     area)
{
  CoglTexture *texture;
  int width, height;
  int stride;
  guint8 *data;
  MetaBackend *backend;
  MetaDisplay *display;
  MetaCursorTracker *tracker;
  cairo_surface_t *cursor_surface;
  cairo_t *cr;
  int x, y;
  int xhot, yhot;
  double xscale, yscale;
  graphene_point_t point;

  display = shell_global_get_display (shell_global_get ());
  backend = shell_global_get_backend (shell_global_get ());
  tracker = meta_backend_get_cursor_tracker (backend);
  texture = meta_cursor_tracker_get_sprite (tracker);

  if (!texture)
    return;

  meta_cursor_tracker_get_pointer (tracker, &point, NULL);
  x = point.x;
  y = point.y;

  if (!mtk_rectangle_contains_point (&area, point.x, point.y))
    return;

  meta_cursor_tracker_get_hot (tracker, &xhot, &yhot);
  width = cogl_texture_get_width (texture);
  height = cogl_texture_get_height (texture);
  stride = 4 * width;
  data = g_new (guint8, stride * height);
  cogl_texture_get_data (texture, COGL_PIXEL_FORMAT_CAIRO_ARGB32_COMPAT, stride, data);

  /* FIXME: cairo-gl? */
  cursor_surface = cairo_image_surface_create_for_data (data,
                                                        CAIRO_FORMAT_ARGB32,
                                                        width, height,
                                                        stride);

  cairo_surface_get_device_scale (surface, &xscale, &yscale);

  if (xscale != 1.0 || yscale != 1.0)
    {
      int monitor;
      float monitor_scale;
      MtkRectangle cursor_rect = {
        .x = x, .y = y, .width = width, .height = height
      };

      monitor = meta_display_get_monitor_index_for_rect (display, &cursor_rect);
      monitor_scale = meta_display_get_monitor_scale (display, monitor);

      cairo_surface_set_device_scale (cursor_surface, monitor_scale, monitor_scale);
    }

  cr = cairo_create (surface);
  cairo_set_source_surface (cr,
                            cursor_surface,
                            x - xhot - area.x,
                            y - yhot - area.y);
  cairo_paint (cr);

  cairo_destroy (cr);
  cairo_surface_destroy (cursor_surface);
  g_free (data);
}

static void
grab_screenshot (ShellScreenshot     *screenshot,
                 ShellScreenshotFlag  flags,
                 GTask               *result)
{
  MetaDisplay *display;
  int width, height;
  GTask *task;

  display = shell_global_get_display (screenshot->global);
  meta_display_get_size (display, &width, &height);

  do_grab_screenshot (screenshot,
                      0, 0, width, height,
                      flags);

  screenshot->screenshot_area.x = 0;
  screenshot->screenshot_area.y = 0;
  screenshot->screenshot_area.width = width;
  screenshot->screenshot_area.height = height;

  task = g_task_new (screenshot, NULL, on_screenshot_written, result);
  g_task_set_source_tag (task, grab_screenshot);
  g_task_run_in_thread (task, write_screenshot_thread);
  g_object_unref (task);
}

static void
grab_screenshot_content (ShellScreenshot *screenshot,
                         GTask           *result)
{
  MetaDisplay *display;
  MetaBackend *backend;
  int width, height;
  MtkRectangle screenshot_rect;
  ClutterStage *stage;
  int image_width;
  int image_height;
  float scale;
  g_autoptr (GError) error = NULL;
  g_autoptr (ClutterContent) content = NULL;
  g_autoptr (GTask) task = result;
  MetaCursorTracker *tracker;
  CoglTexture *cursor_texture;
  int cursor_hot_x, cursor_hot_y;
  ClutterColorState *capture_color_state = NULL;
#ifdef HAVE_HDR_SCREENSHOTS
  g_autoptr (ClutterColorState) hdr_color_state = NULL;
#endif

  display = shell_global_get_display (screenshot->global);
  backend = shell_global_get_backend (screenshot->global);
  meta_display_get_size (display, &width, &height);
  screenshot_rect = (MtkRectangle) {
      .x = 0,
      .y = 0,
      .width = width,
      .height = height,
  };

  stage = shell_global_get_stage (screenshot->global);

  clutter_stage_get_capture_final_size (stage, &screenshot_rect,
                                        &image_width,
                                        &image_height,
                                        &scale);

  screenshot->scale = scale;

#ifdef HAVE_HDR_SCREENSHOTS
  hdr_color_state = pick_screenshot_color_state (stage, &screenshot_rect);
  capture_color_state = hdr_color_state;

  if (hdr_color_state)
    {
      content = do_grab_hdr_stage_content (stage, &screenshot_rect, scale,
                                           hdr_color_state,
                                           CLUTTER_PAINT_FLAG_NO_CURSORS,
                                           &error);
    }
  else
#endif
    {
      content = clutter_stage_paint_to_content (stage, &screenshot_rect, scale,
                                                capture_color_state,
                                                CLUTTER_PAINT_FLAG_NO_CURSORS,
                                                &error);
    }
  if (!content)
    {
      g_task_return_error (result, g_steal_pointer (&error));
      return;
    }

  tracker = meta_backend_get_cursor_tracker (backend);
  cursor_texture = meta_cursor_tracker_get_sprite (tracker);

  // If the cursor is invisible, the texture is NULL.
  if (cursor_texture)
    {
      unsigned int width, height;
      CoglContext *ctx;
      CoglPipeline *pipeline;
      CoglTexture *texture;
      CoglOffscreen *offscreen;
      ClutterStageView *view;

      // Copy the texture to prevent it from changing shortly after.
      width = cogl_texture_get_width (cursor_texture);
      height = cogl_texture_get_height (cursor_texture);
      ctx = cogl_texture_get_context (cursor_texture);

      texture = cogl_texture_2d_new_with_size (ctx, width, height);
      offscreen = cogl_offscreen_new_with_texture (texture);
      cogl_framebuffer_clear4f (COGL_FRAMEBUFFER (offscreen),
                                COGL_BUFFER_BIT_COLOR,
                                0, 0, 0, 0);

      pipeline = cogl_pipeline_new (ctx);
      cogl_pipeline_set_layer_texture (pipeline, 0, cursor_texture);

      cogl_framebuffer_draw_textured_rectangle (COGL_FRAMEBUFFER (offscreen),
                                                pipeline,
                                                -1, 1, 1, -1,
                                                0, 0, 1, 1);
      g_object_unref (pipeline);
      g_object_unref (offscreen);

      screenshot->cursor_content =
        clutter_texture_content_new_from_texture (texture, NULL);
      g_object_unref (texture);

      screenshot->cursor_scale = meta_cursor_tracker_get_scale (tracker);

      meta_cursor_tracker_get_pointer (tracker, &screenshot->cursor_point, NULL);

      view = clutter_stage_get_view_at (stage,
                                        screenshot->cursor_point.x,
                                        screenshot->cursor_point.y);

      meta_cursor_tracker_get_hot (tracker, &cursor_hot_x, &cursor_hot_y);
      screenshot->cursor_point.x -= cursor_hot_x * screenshot->cursor_scale;
      screenshot->cursor_point.y -= cursor_hot_y * screenshot->cursor_scale;

      // Align the coordinates to the pixel grid the same way it's done in
      // MetaCursorRenderer.
      if (view)
        {
          MtkRectangle view_layout;
          float view_scale;

          clutter_stage_view_get_layout (view, &view_layout);
          view_scale = clutter_stage_view_get_scale (view);

          screenshot->cursor_point.x -= view_layout.x;
          screenshot->cursor_point.y -= view_layout.y;

          screenshot->cursor_point.x =
              floorf (screenshot->cursor_point.x * view_scale) / view_scale;
          screenshot->cursor_point.y =
              floorf (screenshot->cursor_point.y * view_scale) / view_scale;

          screenshot->cursor_point.x += view_layout.x;
          screenshot->cursor_point.y += view_layout.y;
        }
    }

  g_task_return_pointer (result, g_steal_pointer (&content), g_object_unref);
}

#if defined(HAVE_HDR_SCREENSHOTS) && \
    defined(HAVE_META_WINDOW_ACTOR_PAINT_TO_CONTENT_WITH_FORMAT)

/*
 * Composite the cursor onto an HDR window screenshot. Mirrors draw_cursor_image
 * but writes into the FP16 PQ-encoded buffer via the software hdr_composite_cursor
 * helper instead of cairo.
 */
static void
hdr_window_draw_cursor (ShellScreenshot *screenshot,
                        MtkRectangle     area,
                        float            resource_scale)
{
  MetaBackend *backend = shell_global_get_backend (shell_global_get ());
  MetaCursorTracker *tracker = meta_backend_get_cursor_tracker (backend);
  CoglTexture *cursor_texture = meta_cursor_tracker_get_sprite (tracker);
  graphene_point_t point;
  int xhot, yhot, cw, ch, cstride;
  g_autofree uint8_t *cursor_argb = NULL;
  float cursor_scale_inv;
  int dst_x, dst_y;

  if (!cursor_texture)
    return;

  meta_cursor_tracker_get_pointer (tracker, &point, NULL);
  if (!mtk_rectangle_contains_point (&area, (int) point.x, (int) point.y))
    return;

  meta_cursor_tracker_get_hot (tracker, &xhot, &yhot);
  cw = cogl_texture_get_width (cursor_texture);
  ch = cogl_texture_get_height (cursor_texture);
  cstride = cw * 4;
  cursor_argb = g_malloc ((size_t) cstride * (size_t) ch);
  cogl_texture_get_data (cursor_texture, COGL_PIXEL_FORMAT_CAIRO_ARGB32_COMPAT,
                         cstride, cursor_argb);

  /*
   * Cursor sprite is in "monitor pixels"; the FP16 buffer is in window
   * resource-scale pixels. hdr_composite_cursor scales the sprite back to
   * destination pixels using cursor_pixel_scale = scale (sprite->dst is
   * 1 / scale). We provide that ratio as cursor_pixel_scale.
   */
  cursor_scale_inv = meta_cursor_tracker_get_scale (tracker);
  if (cursor_scale_inv <= 0.f)
    cursor_scale_inv = 1.f;

  dst_x = (int) (((point.x - xhot) - area.x) * resource_scale + 0.5f);
  dst_y = (int) (((point.y - yhot) - area.y) * resource_scale + 0.5f);

  hdr_composite_cursor (screenshot->hdr_pixels,
                        screenshot->hdr_width,
                        screenshot->hdr_height,
                        cursor_argb, cw, ch, cstride,
                        dst_x, dst_y,
                        cursor_scale_inv / resource_scale);
}

static gboolean
try_grab_hdr_window_screenshot (ShellScreenshot     *screenshot,
                                MetaWindow          *window,
                                ClutterActor        *window_actor,
                                ShellScreenshotFlag  flags)
{
  ClutterStage *stage = shell_global_get_stage (screenshot->global);
  g_autoptr (ClutterColorState) hdr_color_state = NULL;
  g_autoptr (ClutterContent) content = NULL;
  g_autoptr (GError) error = NULL;
  CoglTexture *texture;
  int tex_w, tex_h, stride;

  hdr_color_state =
    pick_screenshot_color_state (stage, &screenshot->screenshot_area);
  if (!hdr_color_state)
    return FALSE;

  content = meta_window_actor_paint_to_content_with_format (
    META_WINDOW_ACTOR (window_actor),
    NULL,
    COGL_PIXEL_FORMAT_RGBA_FP_16161616,
    hdr_color_state,
    &error);
  if (!content)
    {
      g_warning ("Failed to capture HDR window: %s",
                 error ? error->message : "(unknown)");
      return FALSE;
    }

  texture = clutter_texture_content_get_texture (CLUTTER_TEXTURE_CONTENT (content));
  if (!texture)
    return FALSE;

  tex_w = cogl_texture_get_width (texture);
  tex_h = cogl_texture_get_height (texture);
  stride = tex_w * 4 * (int) sizeof (uint16_t);

  screenshot->hdr_pixels = g_malloc ((size_t) stride * (size_t) tex_h);
  screenshot->hdr_width = tex_w;
  screenshot->hdr_height = tex_h;
  screenshot->hdr_stride = stride;
  screenshot->is_hdr = TRUE;

  cogl_texture_get_data (texture, COGL_PIXEL_FORMAT_RGBA_FP_16161616, stride,
                         (uint8_t *) screenshot->hdr_pixels);

  if (flags & SHELL_SCREENSHOT_FLAG_INCLUDE_CURSOR)
    {
      float resource_scale = 1.f;
      if (meta_window_get_client_type (window) == META_WINDOW_CLIENT_TYPE_WAYLAND)
        resource_scale = clutter_actor_get_resource_scale (window_actor);
      hdr_window_draw_cursor (screenshot, screenshot->screenshot_area,
                              resource_scale);
    }

  return TRUE;
}

#endif /* HDR + format-aware meta_window_actor */

static void
grab_window_screenshot (ShellScreenshot     *screenshot,
                        ShellScreenshotFlag  flags,
                        GTask               *result)
{
  GTask *task;
  MetaDisplay *display = shell_global_get_display (screenshot->global);
  MetaWindow *window = meta_display_get_focus_window (display);
  ClutterActor *window_actor;
  gfloat actor_x, actor_y;
  MtkRectangle rect;

  window_actor = CLUTTER_ACTOR (meta_window_get_compositor_private (window));
  clutter_actor_get_position (window_actor, &actor_x, &actor_y);

  meta_window_get_frame_rect (window, &rect);

  if (!screenshot->include_frame)
    meta_window_frame_rect_to_client_rect (window, &rect, &rect);

  screenshot->screenshot_area = rect;

#if defined(HAVE_HDR_SCREENSHOTS) && \
    defined(HAVE_META_WINDOW_ACTOR_PAINT_TO_CONTENT_WITH_FORMAT)
  if (try_grab_hdr_window_screenshot (screenshot, window, window_actor, flags))
    {
      screenshot->datetime = g_date_time_new_now_local ();
      g_signal_emit (screenshot, signals[SCREENSHOT_TAKEN], 0, &rect);

      task = g_task_new (screenshot, NULL, on_screenshot_written, result);
      g_task_set_source_tag (task, grab_window_screenshot);
      g_task_run_in_thread (task, write_screenshot_thread);
      g_object_unref (task);
      return;
    }
#endif

  screenshot->image = meta_window_actor_get_image (META_WINDOW_ACTOR (window_actor),
                                                   NULL);

  if (!screenshot->image)
    {
      g_task_report_new_error (screenshot, on_screenshot_written, result, NULL,
                               G_IO_ERROR, G_IO_ERROR_FAILED,
                               "Capturing window failed");
      return;
    }

  screenshot->datetime = g_date_time_new_now_local ();

  if (flags & SHELL_SCREENSHOT_FLAG_INCLUDE_CURSOR)
    {
      if (meta_window_get_client_type (window) == META_WINDOW_CLIENT_TYPE_WAYLAND)
        {
          float resource_scale;
          resource_scale = clutter_actor_get_resource_scale (window_actor);

          cairo_surface_set_device_scale (screenshot->image, resource_scale, resource_scale);
        }

      draw_cursor_image (screenshot->image, screenshot->screenshot_area);
    }

  g_signal_emit (screenshot, signals[SCREENSHOT_TAKEN], 0, &rect);

  task = g_task_new (screenshot, NULL, on_screenshot_written, result);
  g_task_set_source_tag (task, grab_window_screenshot);
  g_task_run_in_thread (task, write_screenshot_thread);
  g_object_unref (task);
}

static gboolean
finish_screenshot (ShellScreenshot  *screenshot,
                   GAsyncResult     *result,
                   MtkRectangle    **area,
                   GError          **error)
{
  if (!g_task_propagate_boolean (G_TASK (result), error))
    return FALSE;

  if (area)
    *area = &screenshot->screenshot_area;

  return TRUE;
}

/**
 * shell_screenshot_screenshot:
 * @screenshot: the #ShellScreenshot
 * @include_cursor: Whether to include the cursor or not
 * @stream: The stream for the screenshot
 * @callback: (scope async): function to call returning success or failure
 * of the async grabbing
 * @user_data: the data to pass to callback function
 *
 * Takes a screenshot of the whole screen
 * in @stream as png image.
 *
 */
void
shell_screenshot_screenshot (ShellScreenshot     *screenshot,
                             gboolean             include_cursor,
                             GOutputStream       *stream,
                             GAsyncReadyCallback  callback,
                             gpointer             user_data)
{
  GTask *result;
  ShellScreenshotFlag flags;

  g_return_if_fail (SHELL_IS_SCREENSHOT (screenshot));
  g_return_if_fail (G_IS_OUTPUT_STREAM (stream));

  if (screenshot->stream != NULL) {
    if (callback)
      g_task_report_new_error (screenshot,
                               callback,
                               user_data,
                               shell_screenshot_screenshot,
                               G_IO_ERROR,
                               G_IO_ERROR_PENDING,
                               "Only one screenshot operation at a time "
                               "is permitted");
    return;
  }

  result = g_task_new (screenshot, NULL, callback, user_data);
  g_task_set_source_tag (result, shell_screenshot_screenshot);
  g_task_set_task_data (result, screenshot, NULL);

  screenshot->stream = g_object_ref (stream);

  flags = SHELL_SCREENSHOT_FLAG_NONE;
  if (include_cursor)
    flags |= SHELL_SCREENSHOT_FLAG_INCLUDE_CURSOR;

  grab_screenshot (screenshot, flags, result);

  g_signal_emit (screenshot, signals[SCREENSHOT_TAKEN], 0,
                  (MtkRectangle *) &screenshot->screenshot_area);
}

/**
 * shell_screenshot_screenshot_finish:
 * @screenshot: the #ShellScreenshot
 * @result: the #GAsyncResult that was provided to the callback
 * @area: (out) (transfer none): the area that was grabbed in screen coordinates
 * @error: #GError for error reporting
 *
 * Finish the asynchronous operation started by shell_screenshot_screenshot()
 * and obtain its result.
 *
 * Returns: whether the operation was successful
 *
 */
gboolean
shell_screenshot_screenshot_finish (ShellScreenshot  *screenshot,
                                    GAsyncResult     *result,
                                    MtkRectangle    **area,
                                    GError          **error)
{
  g_return_val_if_fail (SHELL_IS_SCREENSHOT (screenshot), FALSE);
  g_return_val_if_fail (G_IS_TASK (result), FALSE);
  g_return_val_if_fail (g_async_result_is_tagged (result,
                                                  shell_screenshot_screenshot),
                        FALSE);
  return finish_screenshot (screenshot, result, area, error);
}

/**
 * shell_screenshot_screenshot_stage_to_content:
 * @screenshot: the #ShellScreenshot
 * @callback: (scope async): function to call returning success or failure
 * of the async grabbing
 * @user_data: the data to pass to callback function
 *
 * Takes a screenshot of the whole screen as #ClutterContent.
 *
 */
void
shell_screenshot_screenshot_stage_to_content (ShellScreenshot     *screenshot,
                                              GAsyncReadyCallback  callback,
                                              gpointer             user_data)
{
  GTask *result;

  g_return_if_fail (SHELL_IS_SCREENSHOT (screenshot));

  result = g_task_new (screenshot, NULL, callback, user_data);
  g_task_set_source_tag (result, shell_screenshot_screenshot_stage_to_content);
  g_task_set_task_data (result, screenshot, NULL);

  grab_screenshot_content (screenshot, result);
}

/**
 * shell_screenshot_screenshot_stage_to_content_finish:
 * @screenshot: the #ShellScreenshot
 * @result: the #GAsyncResult that was provided to the callback
 * @scale: (out) (optional): location to store the content scale
 * @cursor_content: (out) (optional): location to store the cursor content
 * @cursor_point: (out) (optional): location to store the point at which to
 * draw the cursor content
 * @cursor_scale: (out) (optional): location to store the cursor scale
 * @error: #GError for error reporting
 *
 * Finish the asynchronous operation started by
 * shell_screenshot_screenshot_stage_to_content() and obtain its result.
 *
 * Returns: (transfer full): the #ClutterContent, or NULL
 *
 */
ClutterContent *
shell_screenshot_screenshot_stage_to_content_finish (ShellScreenshot   *screenshot,
                                                     GAsyncResult      *result,
                                                     float             *scale,
                                                     ClutterContent   **cursor_content,
                                                     graphene_point_t  *cursor_point,
                                                     float             *cursor_scale,
                                                     GError           **error)
{
  ClutterContent *content;

  g_return_val_if_fail (SHELL_IS_SCREENSHOT (screenshot), NULL);
  g_return_val_if_fail (G_IS_TASK (result), NULL);
  g_return_val_if_fail (g_async_result_is_tagged (result,
                                                  shell_screenshot_screenshot_stage_to_content),
                        NULL);

  content = g_task_propagate_pointer (G_TASK (result), error);
  if (!content)
    return NULL;

  if (scale)
    *scale = screenshot->scale;

  if (cursor_content)
    *cursor_content = g_steal_pointer (&screenshot->cursor_content);
  else
    g_clear_pointer (&screenshot->cursor_content, g_object_unref);

  if (cursor_point)
    *cursor_point = screenshot->cursor_point;

  if (cursor_scale)
    *cursor_scale = screenshot->cursor_scale;

  return content;
}

/**
 * shell_screenshot_screenshot_area:
 * @screenshot: the #ShellScreenshot
 * @x: The X coordinate of the area
 * @y: The Y coordinate of the area
 * @width: The width of the area
 * @height: The height of the area
 * @stream: The stream for the screenshot
 * @callback: (scope async): function to call returning success or failure
 * of the async grabbing
 * @user_data: the data to pass to callback function
 *
 * Takes a screenshot of the passed in area and saves it
 * in @stream as png image.
 *
 */
void
shell_screenshot_screenshot_area (ShellScreenshot     *screenshot,
                                  int                  x,
                                  int                  y,
                                  int                  width,
                                  int                  height,
                                  GOutputStream       *stream,
                                  GAsyncReadyCallback  callback,
                                  gpointer             user_data)
{
  GTask *result;
  g_autoptr (GTask) task = NULL;

  g_return_if_fail (SHELL_IS_SCREENSHOT (screenshot));
  g_return_if_fail (G_IS_OUTPUT_STREAM (stream));

  if (screenshot->stream != NULL) {
    if (callback)
      g_task_report_new_error (screenshot,
                               callback,
                               NULL,
                               shell_screenshot_screenshot_area,
                               G_IO_ERROR,
                               G_IO_ERROR_PENDING,
                               "Only one screenshot operation at a time "
                               "is permitted");
    return;
  }

  result = g_task_new (screenshot, NULL, callback, user_data);
  g_task_set_source_tag (result, shell_screenshot_screenshot_area);
  g_task_set_task_data (result, screenshot, NULL);

  screenshot->stream = g_object_ref (stream);
  screenshot->screenshot_area.x = x;
  screenshot->screenshot_area.y = y;
  screenshot->screenshot_area.width = width;
  screenshot->screenshot_area.height = height;

  do_grab_screenshot (screenshot,
                      screenshot->screenshot_area.x,
                      screenshot->screenshot_area.y,
                      screenshot->screenshot_area.width,
                      screenshot->screenshot_area.height,
                      SHELL_SCREENSHOT_FLAG_NONE);

  g_signal_emit (screenshot, signals[SCREENSHOT_TAKEN], 0,
                  (MtkRectangle *) &screenshot->screenshot_area);

  task = g_task_new (screenshot, NULL, on_screenshot_written, result);
  g_task_set_source_tag (task, shell_screenshot_screenshot_area);
  g_task_run_in_thread (task, write_screenshot_thread);
}

/**
 * shell_screenshot_screenshot_area_finish:
 * @screenshot: the #ShellScreenshot
 * @result: the #GAsyncResult that was provided to the callback
 * @area: (out) (transfer none): the area that was grabbed in screen coordinates
 * @error: #GError for error reporting
 *
 * Finish the asynchronous operation started by shell_screenshot_screenshot_area()
 * and obtain its result.
 *
 * Returns: whether the operation was successful
 *
 */
gboolean
shell_screenshot_screenshot_area_finish (ShellScreenshot  *screenshot,
                                         GAsyncResult     *result,
                                         MtkRectangle    **area,
                                         GError          **error)
{
  g_return_val_if_fail (SHELL_IS_SCREENSHOT (screenshot), FALSE);
  g_return_val_if_fail (G_IS_TASK (result), FALSE);
  g_return_val_if_fail (g_async_result_is_tagged (result,
                                                  shell_screenshot_screenshot_area),
                        FALSE);
  return finish_screenshot (screenshot, result, area, error);
}

/**
 * shell_screenshot_screenshot_window:
 * @screenshot: the #ShellScreenshot
 * @include_frame: Whether to include the frame or not
 * @include_cursor: Whether to include the cursor or not
 * @stream: The stream for the screenshot
 * @callback: (scope async): function to call returning success or failure
 * of the async grabbing
 * @user_data: the data to pass to callback function
 *
 * Takes a screenshot of the focused window (optionally omitting the frame)
 * in @stream as png image.
 *
 */
void
shell_screenshot_screenshot_window (ShellScreenshot     *screenshot,
                                    gboolean             include_frame,
                                    gboolean             include_cursor,
                                    GOutputStream       *stream,
                                    GAsyncReadyCallback  callback,
                                    gpointer             user_data)
{
  MetaDisplay *display;
  MetaWindow *window;
  GTask *result;

  g_return_if_fail (SHELL_IS_SCREENSHOT (screenshot));
  g_return_if_fail (G_IS_OUTPUT_STREAM (stream));

  display = shell_global_get_display (screenshot->global);
  window = meta_display_get_focus_window (display);

  if (screenshot->stream != NULL || !window) {
    if (callback)
      g_task_report_new_error (screenshot,
                               callback,
                               NULL,
                               shell_screenshot_screenshot_window,
                               G_IO_ERROR,
                               G_IO_ERROR_PENDING,
                               "Only one screenshot operation at a time "
                               "is permitted");
    return;
  }

  result = g_task_new (screenshot, NULL, callback, user_data);
  g_task_set_source_tag (result, shell_screenshot_screenshot_window);

  screenshot->stream = g_object_ref (stream);
  screenshot->include_frame = include_frame;

  grab_window_screenshot (screenshot, include_cursor, result);
}

/**
 * shell_screenshot_screenshot_window_finish:
 * @screenshot: the #ShellScreenshot
 * @result: the #GAsyncResult that was provided to the callback
 * @area: (out) (transfer none): the area that was grabbed in screen coordinates
 * @error: #GError for error reporting
 *
 * Finish the asynchronous operation started by shell_screenshot_screenshot_window()
 * and obtain its result.
 *
 * Returns: whether the operation was successful
 *
 */
gboolean
shell_screenshot_screenshot_window_finish (ShellScreenshot  *screenshot,
                                           GAsyncResult     *result,
                                           MtkRectangle    **area,
                                           GError          **error)
{
  g_return_val_if_fail (SHELL_IS_SCREENSHOT (screenshot), FALSE);
  g_return_val_if_fail (G_IS_TASK (result), FALSE);
  g_return_val_if_fail (g_async_result_is_tagged (result,
                                                  shell_screenshot_screenshot_window),
                        FALSE);
  return finish_screenshot (screenshot, result, area, error);
}

/**
 * shell_screenshot_pick_color:
 * @screenshot: the #ShellScreenshot
 * @x: The X coordinate to pick
 * @y: The Y coordinate to pick
 * @callback: (scope async): function to call returning success or failure
 * of the async grabbing
 *
 * Picks the pixel at @x, @y and returns its color as #CoglColor.
 *
 */
void
shell_screenshot_pick_color (ShellScreenshot     *screenshot,
                             int                  x,
                             int                  y,
                             GAsyncReadyCallback  callback,
                             gpointer             user_data)
{
  g_autoptr (GTask) result = NULL;

  g_return_if_fail (SHELL_IS_SCREENSHOT (screenshot));

  result = g_task_new (screenshot, NULL, callback, user_data);
  g_task_set_source_tag (result, shell_screenshot_pick_color);

  screenshot->screenshot_area.x = x;
  screenshot->screenshot_area.y = y;
  screenshot->screenshot_area.width = 1;
  screenshot->screenshot_area.height = 1;

  do_grab_screenshot (screenshot,
                      screenshot->screenshot_area.x,
                      screenshot->screenshot_area.y,
                      1,
                      1,
                      SHELL_SCREENSHOT_FLAG_NONE);

  g_task_return_boolean (result, TRUE);
}

#if G_BYTE_ORDER == G_LITTLE_ENDIAN
#define INDEX_A 3
#define INDEX_R 2
#define INDEX_G 1
#define INDEX_B 0
#else
#define INDEX_A 0
#define INDEX_R 1
#define INDEX_G 2
#define INDEX_B 3
#endif

/**
 * shell_screenshot_pick_color_finish:
 * @screenshot: the #ShellScreenshot
 * @result: the #GAsyncResult that was provided to the callback
 * @color: (out caller-allocates): the picked color
 * @error: #GError for error reporting
 *
 * Finish the asynchronous operation started by shell_screenshot_pick_color()
 * and obtain its result.
 *
 * Returns: whether the operation was successful
 *
 */
gboolean
shell_screenshot_pick_color_finish (ShellScreenshot  *screenshot,
                                    GAsyncResult     *result,
                                    CoglColor        *color,
                                    GError          **error)
{
  g_return_val_if_fail (SHELL_IS_SCREENSHOT (screenshot), FALSE);
  g_return_val_if_fail (G_IS_TASK (result), FALSE);
  g_return_val_if_fail (color != NULL, FALSE);
  g_return_val_if_fail (g_async_result_is_tagged (result,
                                                  shell_screenshot_pick_color),
                        FALSE);

  if (!g_task_propagate_boolean (G_TASK (result), error))
    return FALSE;

#ifdef HAVE_HDR_SCREENSHOTS
  if (screenshot->is_hdr)
    {
      /* PQ-encoded BT.2020 FP16 -> tone-mapped sRGB 8-bit so the existing
       * sRGB-only color picker UI gets a usable result. */
      const float sdr_white_nits = 203.f;
      const float pq_peak_nits = 10000.f;
      const float pq_to_sdr = pq_peak_nits / sdr_white_nits;
      const uint16_t *src = screenshot->hdr_pixels;
      float r = pq_decode (half_to_float (src[0])) * pq_to_sdr;
      float g = pq_decode (half_to_float (src[1])) * pq_to_sdr;
      float b = pq_decode (half_to_float (src[2])) * pq_to_sdr;

      if (r > 1.f) r = 1.f;
      if (g > 1.f) g = 1.f;
      if (b > 1.f) b = 1.f;
      if (color)
        {
          color->red   = (uint8_t) (srgb_encode (r) * 255.f + 0.5f);
          color->green = (uint8_t) (srgb_encode (g) * 255.f + 0.5f);
          color->blue  = (uint8_t) (srgb_encode (b) * 255.f + 0.5f);
          color->alpha = 255;
        }
      return TRUE;
    }
#endif

  /* protect against mutter changing the format used for stage captures */
  g_assert (cairo_image_surface_get_format (screenshot->image) == CAIRO_FORMAT_ARGB32);

  if (color)
    {
      uint8_t *data = cairo_image_surface_get_data (screenshot->image);

      color->alpha = data[INDEX_A];
      color->red   = data[INDEX_R];
      color->green = data[INDEX_G];
      color->blue  = data[INDEX_B];
    }

  return TRUE;
}

#undef INDEX_A
#undef INDEX_R
#undef INDEX_G
#undef INDEX_B

static void
composite_to_stream_on_png_saved (GObject      *pixbuf,
                                  GAsyncResult *result,
                                  gpointer      user_data)
{
  GTask *task = G_TASK (user_data);
  GError *error = NULL;

  if (!gdk_pixbuf_save_to_stream_finish (result, &error))
    g_task_return_error (task, error);
  else
    g_task_return_pointer (task, g_object_ref (pixbuf), g_object_unref);

  g_object_unref (task);
}

#ifdef HAVE_HDR_SCREENSHOTS

#if G_BYTE_ORDER == G_LITTLE_ENDIAN
# define HDR_CURSOR_A 3
# define HDR_CURSOR_R 2
# define HDR_CURSOR_G 1
# define HDR_CURSOR_B 0
#else
# define HDR_CURSOR_A 0
# define HDR_CURSOR_R 1
# define HDR_CURSOR_G 2
# define HDR_CURSOR_B 3
#endif

/*
 * Software-composite the (premultiplied sRGB ARGB32) cursor pixels on top of
 * the (PQ-encoded BT.2020 FP16) HDR buffer. SDR white maps to 203 nits per
 * ITU-R BT.2408.
 */
static void
hdr_composite_cursor (uint16_t *hdr_pixels,
                      int       hdr_width,
                      int       hdr_height,
                      const uint8_t *cursor_argb,
                      int       cursor_width,
                      int       cursor_height,
                      int       cursor_stride,
                      int       dst_x,
                      int       dst_y,
                      float     cursor_pixel_scale)
{
  const float sdr_white_nits = 203.f;
  const float pq_peak_nits = 10000.f;
  const float sdr_to_pq = sdr_white_nits / pq_peak_nits;
  int scaled_w, scaled_h;

  scaled_w = (int) (cursor_width / cursor_pixel_scale + 0.5f);
  scaled_h = (int) (cursor_height / cursor_pixel_scale + 0.5f);

  for (int j = 0; j < scaled_h; j++)
    {
      int dy = dst_y + j;
      if (dy < 0 || dy >= hdr_height)
        continue;

      for (int i = 0; i < scaled_w; i++)
        {
          int dx = dst_x + i;
          int sx, sy;
          const uint8_t *src;
          float a, r_lin, g_lin, b_lin;
          float br, bg, bb;
          uint16_t *dst_pixel;
          float dst_r, dst_g, dst_b;

          if (dx < 0 || dx >= hdr_width)
            continue;

          sx = (int) (i * cursor_pixel_scale);
          sy = (int) (j * cursor_pixel_scale);
          if (sx >= cursor_width || sy >= cursor_height)
            continue;

          src = cursor_argb + (size_t) sy * cursor_stride + (size_t) sx * 4;

          /* CAIRO_FORMAT_ARGB32 byte layout (little-endian): B,G,R,A.
           * Cogl writes COGL_PIXEL_FORMAT_CAIRO_ARGB32_COMPAT which matches. */
          a = src[HDR_CURSOR_A] / 255.f;
          if (a <= 0.f)
            continue;

          /* Unpremultiply, sRGB-decode, then scale into PQ-linear space. */
          r_lin = srgb_decode (src[HDR_CURSOR_R] / 255.f / (a > 0.f ? a : 1.f));
          g_lin = srgb_decode (src[HDR_CURSOR_G] / 255.f / (a > 0.f ? a : 1.f));
          b_lin = srgb_decode (src[HDR_CURSOR_B] / 255.f / (a > 0.f ? a : 1.f));

          srgb_to_bt2020_linear (r_lin, g_lin, b_lin, &br, &bg, &bb);

          br *= sdr_to_pq;
          bg *= sdr_to_pq;
          bb *= sdr_to_pq;

          dst_pixel = hdr_pixels + ((size_t) dy * hdr_width + dx) * 4;

          dst_r = pq_decode (dst_pixel[0] / 65535.f);
          dst_g = pq_decode (dst_pixel[1] / 65535.f);
          dst_b = pq_decode (dst_pixel[2] / 65535.f);

          dst_r = br + (1.f - a) * dst_r;
          dst_g = bg + (1.f - a) * dst_g;
          dst_b = bb + (1.f - a) * dst_b;

          dst_pixel[0] = (uint16_t) (pq_encode (dst_r) * 65535.f + 0.5f);
          dst_pixel[1] = (uint16_t) (pq_encode (dst_g) * 65535.f + 0.5f);
          dst_pixel[2] = (uint16_t) (pq_encode (dst_b) * 65535.f + 0.5f);
          /* Alpha left at full (cursor opaque region paints onto opaque bg). */
        }
    }
}

/*
 * Build a small (~thumb_max-pixel-wide) tone-mapped sRGB GdkPixbuf from the
 * full-size HDR PQ buffer for the screenshot notification icon.
 */
static GdkPixbuf *
hdr_make_sdr_thumbnail (const uint16_t *hdr_pixels,
                        int             width,
                        int             height,
                        int             thumb_max)
{
  const float sdr_white_nits = 203.f;
  const float pq_peak_nits = 10000.f;
  const float pq_to_sdr = pq_peak_nits / sdr_white_nits;
  int thumb_w, thumb_h;
  GdkPixbuf *pixbuf;
  guchar *pixels;
  int stride;

  if (width <= 0 || height <= 0)
    return NULL;

  if (width > height)
    {
      thumb_w = MIN (thumb_max, width);
      thumb_h = MAX (1, (int) ((int64_t) thumb_w * height / width));
    }
  else
    {
      thumb_h = MIN (thumb_max, height);
      thumb_w = MAX (1, (int) ((int64_t) thumb_h * width / height));
    }

  pixbuf = gdk_pixbuf_new (GDK_COLORSPACE_RGB, TRUE, 8, thumb_w, thumb_h);
  if (!pixbuf)
    return NULL;

  pixels = gdk_pixbuf_get_pixels (pixbuf);
  stride = gdk_pixbuf_get_rowstride (pixbuf);

  for (int y = 0; y < thumb_h; y++)
    {
      int sy = (int) ((int64_t) y * height / thumb_h);
      guchar *row = pixels + (size_t) y * stride;
      for (int x = 0; x < thumb_w; x++)
        {
          int sx = (int) ((int64_t) x * width / thumb_w);
          const uint16_t *src = hdr_pixels + ((size_t) sy * width + sx) * 4;
          float r_pq = src[0] / 65535.f;
          float g_pq = src[1] / 65535.f;
          float b_pq = src[2] / 65535.f;
          float r = pq_decode (r_pq) * pq_to_sdr;
          float g = pq_decode (g_pq) * pq_to_sdr;
          float b = pq_decode (b_pq) * pq_to_sdr;
          /* Hable filmic tonemap. */
          float A = 0.15f, B = 0.50f, C = 0.10f, D = 0.20f, E = 0.02f, F = 0.30f;
          float W = 11.2f;
          float white_scale = 1.f / (((W*(A*W+C*B)+D*E)/(W*(A*W+B)+D*F))-E/F);
#define HABLE(x) ((((x)*(A*(x)+C*B)+D*E)/((x)*(A*(x)+B)+D*F))-E/F)
          r = HABLE (r) * white_scale;
          g = HABLE (g) * white_scale;
          b = HABLE (b) * white_scale;
#undef HABLE
          r = srgb_encode (r);
          g = srgb_encode (g);
          b = srgb_encode (b);

          row[x * 4 + 0] = (guchar) (r * 255.f + 0.5f);
          row[x * 4 + 1] = (guchar) (g * 255.f + 0.5f);
          row[x * 4 + 2] = (guchar) (b * 255.f + 0.5f);
          row[x * 4 + 3] = 255;
        }
    }

  return pixbuf;
}

typedef struct
{
  GOutputStream *stream;
  uint16_t      *hdr_pixels;   /* owned, FP16 host-endian RGBA */
  int            width;
  int            height;
  int            stride;       /* bytes */
  GDateTime     *date_time;
  /* Optional cursor overlay (CAIRO_FORMAT_ARGB32 premultiplied sRGB). */
  uint8_t       *cursor_argb;
  int            cursor_w;
  int            cursor_h;
  int            cursor_stride;
  int            cursor_dst_x;
  int            cursor_dst_y;
  float          cursor_pixel_scale;
  gboolean       has_cursor;
} HdrCompositeData;

static void
hdr_composite_data_free (gpointer data)
{
  HdrCompositeData *d = data;

  g_clear_object (&d->stream);
  g_clear_pointer (&d->hdr_pixels, g_free);
  g_clear_pointer (&d->date_time, g_date_time_unref);
  g_clear_pointer (&d->cursor_argb, g_free);
  g_free (d);
}

static void
hdr_composite_thread (GTask        *task,
                      gpointer      source_object,
                      gpointer      task_data,
                      GCancellable *cancellable)
{
  HdrCompositeData *d = task_data;
  g_autofree uint16_t *rgba16 = NULL;
  GdkPixbuf *thumbnail;
  GError *error = NULL;

  rgba16 = convert_fp16_pq_to_uint16_rgba (d->hdr_pixels, d->width, d->height,
                                           d->stride);

  if (d->has_cursor && d->cursor_argb)
    {
      hdr_composite_cursor (rgba16, d->width, d->height,
                            d->cursor_argb, d->cursor_w, d->cursor_h,
                            d->cursor_stride,
                            d->cursor_dst_x, d->cursor_dst_y,
                            d->cursor_pixel_scale);
    }

  if (!write_hdr_png (d->stream, rgba16, d->width, d->height, d->date_time,
                      &error))
    {
      g_task_return_error (task, error);
      return;
    }

  thumbnail = hdr_make_sdr_thumbnail (rgba16, d->width, d->height, 512);
  if (!thumbnail)
    {
      g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_FAILED,
                               "Failed to build HDR thumbnail");
      return;
    }

  g_task_return_pointer (task, thumbnail, g_object_unref);
}

#endif /* HAVE_HDR_SCREENSHOTS */

/**
 * shell_screenshot_composite_to_stream:
 * @texture: the source texture
 * @x: x coordinate of the rectangle
 * @y: y coordinate of the rectangle
 * @width: width of the rectangle, or -1 to use the full texture
 * @height: height of the rectangle, or -1 to use the full texture
 * @scale: scale of the source texture
 * @cursor: (nullable): the cursor texture
 * @cursor_x: x coordinate to put the cursor texture at, relative to the full
 * source texture
 * @cursor_y: y coordinate to put the cursor texture at, relative to the full
 * source texture
 * @cursor_scale: scale of the cursor texture
 * @stream: the stream to write the PNG image into
 * @callback: (scope async): function to call returning success or failure
 * @user_data: the data to pass to callback function
 *
 * Composite a rectangle defined by x, y, width, height from the texture to a
 * pixbuf and write it as a PNG image into the stream.
 *
 */
void
shell_screenshot_composite_to_stream (CoglTexture         *texture,
                                      int                  x,
                                      int                  y,
                                      int                  width,
                                      int                  height,
                                      float                scale,
                                      CoglTexture         *cursor,
                                      int                  cursor_x,
                                      int                  cursor_y,
                                      float                cursor_scale,
                                      GOutputStream       *stream,
                                      GAsyncReadyCallback  callback,
                                      gpointer             user_data)
{
  CoglContext *ctx;
  CoglTexture *sub_texture;
  cairo_surface_t *surface;
  cairo_surface_t *cursor_surface;
  cairo_t *cr;
  g_autoptr (GTask) task = NULL;
  g_autoptr (GdkPixbuf) pixbuf = NULL;
  g_autofree char *creation_time = NULL;
  g_autoptr (GDateTime) date_time = NULL;

  task = g_task_new (NULL, NULL, callback, user_data);
  g_task_set_source_tag (task, shell_screenshot_composite_to_stream);

  if (width == -1 || height == -1)
    {
      x = 0;
      y = 0;
      width = cogl_texture_get_width (texture);
      height = cogl_texture_get_height (texture);
    }

  ctx = cogl_texture_get_context (texture);
  sub_texture = cogl_sub_texture_new (ctx, texture, x, y, width, height);

#ifdef HAVE_HDR_SCREENSHOTS
  {
    CoglPixelFormat src_format = cogl_texture_get_format (texture);
    gboolean is_hdr_source =
      src_format == COGL_PIXEL_FORMAT_RGBA_FP_16161616 ||
      src_format == COGL_PIXEL_FORMAT_RGBA_FP_16161616_PRE ||
      src_format == COGL_PIXEL_FORMAT_RGBX_FP_16161616;

    if (is_hdr_source)
      {
        HdrCompositeData *data = g_new0 (HdrCompositeData, 1);
        int w = cogl_texture_get_width (sub_texture);
        int h = cogl_texture_get_height (sub_texture);
        int stride = w * 4 * (int) sizeof (uint16_t);

        data->stream = g_object_ref (stream);
        data->width = w;
        data->height = h;
        data->stride = stride;
        data->date_time = g_date_time_new_now_local ();
        data->hdr_pixels = g_malloc ((size_t) stride * (size_t) h);

        cogl_texture_get_data (sub_texture,
                               COGL_PIXEL_FORMAT_RGBA_FP_16161616,
                               stride,
                               (uint8_t *) data->hdr_pixels);

        g_object_unref (sub_texture);

        if (cursor != NULL)
          {
            int cw = cogl_texture_get_width (cursor);
            int ch = cogl_texture_get_height (cursor);
            int cstride = cw * 4;

            data->cursor_w = cw;
            data->cursor_h = ch;
            data->cursor_stride = cstride;
            data->cursor_argb = g_malloc ((size_t) cstride * (size_t) ch);
            cogl_texture_get_data (cursor,
                                   COGL_PIXEL_FORMAT_CAIRO_ARGB32_COMPAT,
                                   cstride, data->cursor_argb);
            /* Cursor position in destination buffer coordinates.
             * The source texture pixels are at (x, y); cursor_x/y are also in
             * source-texture coordinates, so the destination offset is
             * (cursor_x - x) / scale * cursor_pixel_scale_inverse... actually
             * the destination buffer is the sub_texture at native size; the
             * cursor texture is rendered at 1/cursor_scale device pixels per
             * cursor pixel. */
            data->cursor_dst_x =
              (int) ((cursor_x - x) + 0.5f);
            data->cursor_dst_y =
              (int) ((cursor_y - y) + 0.5f);
            data->cursor_pixel_scale = cursor_scale > 0.f ? cursor_scale : 1.f;
            data->has_cursor = TRUE;
          }

        g_task_set_task_data (task, data, hdr_composite_data_free);
        g_task_run_in_thread (task, hdr_composite_thread);
        /* task is consumed by g_task_run_in_thread (it takes a ref). */
        g_steal_pointer (&task);
        return;
      }
  }
#endif

  surface = cairo_image_surface_create (CAIRO_FORMAT_ARGB32,
                                        cogl_texture_get_width (sub_texture),
                                        cogl_texture_get_height (sub_texture));

  cogl_texture_get_data (sub_texture, COGL_PIXEL_FORMAT_CAIRO_ARGB32_COMPAT,
                         cairo_image_surface_get_stride (surface),
                         cairo_image_surface_get_data (surface));
  cairo_surface_mark_dirty (surface);

  g_object_unref (sub_texture);

  cairo_surface_set_device_scale (surface, scale, scale);

  if (cursor != NULL)
    {
      // Paint the cursor on top.
      cursor_surface =
        cairo_image_surface_create (CAIRO_FORMAT_ARGB32,
                                    cogl_texture_get_width (cursor),
                                    cogl_texture_get_height (cursor));
      cogl_texture_get_data (cursor, COGL_PIXEL_FORMAT_CAIRO_ARGB32_COMPAT,
                             cairo_image_surface_get_stride (cursor_surface),
                             cairo_image_surface_get_data (cursor_surface));
      cairo_surface_mark_dirty (cursor_surface);

      cairo_surface_set_device_scale (cursor_surface,
                                      1 / cursor_scale,
                                      1 / cursor_scale);

      cr = cairo_create (surface);
      cairo_set_source_surface (cr, cursor_surface,
                                (cursor_x - x) / scale,
                                (cursor_y - y) / scale);
      cairo_paint (cr);
      cairo_destroy (cr);

      cairo_surface_destroy (cursor_surface);
    }

  /* Save to an image. */
  pixbuf = util_pixbuf_from_surface (surface,
                                     0, 0,
                                     cairo_image_surface_get_width (surface),
                                     cairo_image_surface_get_height (surface));
  cairo_surface_destroy (surface);

  date_time = g_date_time_new_now_local ();
  creation_time = g_date_time_format (date_time, "%c");

  if (!creation_time)
    creation_time = g_date_time_format (date_time, "%FT%T%z");

  gdk_pixbuf_save_to_stream_async (pixbuf, stream, "png", NULL,
                                   composite_to_stream_on_png_saved,
                                   g_steal_pointer (&task),
                                   "tEXt::Software", "gnome-screenshot",
                                   "tEXt::Creation Time", creation_time,
                                   NULL);
}

/**
 * shell_screenshot_composite_to_stream_finish:
 * @result: the #GAsyncResult that was provided to the callback
 * @error: #GError for error reporting
 *
 * Finish the asynchronous operation started by
 * shell_screenshot_composite_to_stream () and obtain its result.
 *
 * Returns: (transfer full) (nullable): a GdkPixbuf with the final image if the
 * operation was successful, or NULL on error.
 *
 */
GdkPixbuf *
shell_screenshot_composite_to_stream_finish (GAsyncResult  *result,
                                             GError       **error)
{
  g_return_val_if_fail (G_IS_TASK (result), NULL);
  g_return_val_if_fail (g_async_result_is_tagged (result,
                                                  shell_screenshot_composite_to_stream),
                        NULL);

  return g_task_propagate_pointer (G_TASK (result), error);
}

/**
 * shell_screenshot_paint_window_actor_to_content:
 * @actor: the #MetaWindowActor to paint
 *
 * Like meta_window_actor_paint_to_content(), but paints into an FP16
 * BT.2020/PQ texture when the actor is on an HDR output. Falls back to
 * the standard 8-bit paint when no HDR view is involved or when the
 * format-aware Mutter API is not available.
 *
 * Returns: (transfer full) (nullable): a new #ClutterContent, or %NULL on error.
 */
ClutterContent *
shell_screenshot_paint_window_actor_to_content (MetaWindowActor *actor)
{
  g_return_val_if_fail (META_IS_WINDOW_ACTOR (actor), NULL);

#if defined(HAVE_HDR_SCREENSHOTS) && \
    defined(HAVE_META_WINDOW_ACTOR_PAINT_TO_CONTENT_WITH_FORMAT)
  {
    GList *views = clutter_actor_peek_stage_views (CLUTTER_ACTOR (actor));
    gboolean any_hdr = FALSE;

    for (GList *l = views; l; l = l->next)
      {
        if (view_is_hdr (l->data))
          {
            any_hdr = TRUE;
            break;
          }
      }

    if (any_hdr)
      {
        ClutterContext *ctx =
          clutter_actor_get_context (CLUTTER_ACTOR (actor));
        g_autoptr (ClutterColorState) cs = NULL;
        g_autoptr (GError) error = NULL;
        ClutterContent *content;

        cs = clutter_color_state_params_new_full (ctx,
                                                  CLUTTER_COLORSPACE_BT2020,
                                                  CLUTTER_TRANSFER_FUNCTION_PQ,
                                                  NULL,
                                                  0.f, 0.005f, 10000.f,
                                                  203.f, 10000.f);
        content = meta_window_actor_paint_to_content_with_format (
          actor, NULL, COGL_PIXEL_FORMAT_RGBA_FP_16161616, cs, &error);
        if (content)
          return content;

        g_warning ("Failed to paint HDR window content: %s",
                   error ? error->message : "(unknown)");
      }
  }
#endif

  return meta_window_actor_paint_to_content (META_WINDOW_ACTOR (actor),
                                             NULL, NULL);
}

ShellScreenshot *
shell_screenshot_new (void)
{
  return g_object_new (SHELL_TYPE_SCREENSHOT, NULL);
}
