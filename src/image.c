#define _GNU_SOURCE
#include "fast_crop.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <math.h>
#include <png.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

static int min_int(int a, int b) { return a < b ? a : b; }
static int max_int(int a, int b) { return a > b ? a : b; }

static int clamp_int(int value, int low, int high) {
    if (value < low) return low;
    if (value > high) return high;
    return value;
}

static double clamp_double(double value, double low, double high) {
    if (value < low) return low;
    if (value > high) return high;
    return value;
}

static uint32_t pack_argb(uint32_t r, uint32_t g, uint32_t b, uint32_t a) {
    return ((a & 0xFFU) << 24)
         | ((r & 0xFFU) << 16)
         | ((g & 0xFFU) << 8)
         | (b & 0xFFU);
}

static uint32_t dim_argb(uint32_t pixel, uint32_t percent) {
    uint32_t r = (((pixel >> 16) & 0xFFU) * percent) / 100U;
    uint32_t g = (((pixel >> 8)  & 0xFFU) * percent) / 100U;
    uint32_t b = ((pixel         & 0xFFU) * percent) / 100U;
    return pack_argb(r, g, b, 0xFFU);
}

static uint32_t scale_10bit_to_8bit(uint32_t channel_10bit) {
    return (channel_10bit * 255U + 511U) / 1023U;
}

bool pixel_rect_is_empty(PixelRect rect) {
    return rect.width <= 0 || rect.height <= 0;
}

PixelRect pixel_rect_union(PixelRect a, PixelRect b) {
    if (pixel_rect_is_empty(a)) return b;
    if (pixel_rect_is_empty(b)) return a;

    int left = min_int(a.x, b.x);
    int top = min_int(a.y, b.y);
    int right = max_int(a.x + a.width, b.x + b.width);
    int bottom = max_int(a.y + a.height, b.y + b.height);
    return (PixelRect){ left, top, right - left, bottom - top };
}

LogicalRect logical_rect_from_drag(double start_x, double start_y,
                                   double end_x, double end_y) {
    double left = start_x < end_x ? start_x : end_x;
    double right = start_x > end_x ? start_x : end_x;
    double top = start_y < end_y ? start_y : end_y;
    double bottom = start_y > end_y ? start_y : end_y;
    return (LogicalRect){ left, top, right - left, bottom - top };
}

// KWin's ScreenShot2 pixel byte order depends on GPU/Plasma version and 10-bit
// HDR/WCG buffers. Normalize once into canonical opaque 0xAARRGGBB (little-endian
// BGRA) and dim only changed regions on the fly.
static bool unpack_kwin_pixel(const uint8_t *src, uint32_t format, uint32_t *out_argb) {
    switch (format) {
    case QIMAGE_FORMAT_RGB32:
    case QIMAGE_FORMAT_ARGB32:
    case QIMAGE_FORMAT_ARGB32_PREMULTIPLIED:
        *out_argb = pack_argb(src[2], src[1], src[0], 0xFFU);
        return true;

    case QIMAGE_FORMAT_RGBX8888:
    case QIMAGE_FORMAT_RGBA8888:
    case QIMAGE_FORMAT_RGBA8888_PREMULTIPLIED:
        *out_argb = pack_argb(src[0], src[1], src[2], 0xFFU);
        return true;

    case QIMAGE_FORMAT_RGB30:
    case QIMAGE_FORMAT_A2RGB30_PREMULTIPLIED: {
        uint32_t word = 0;
        memcpy(&word, src, sizeof(word));
        uint32_t r = scale_10bit_to_8bit((word >> 20) & 0x3FFU);
        uint32_t g = scale_10bit_to_8bit((word >> 10) & 0x3FFU);
        uint32_t b = scale_10bit_to_8bit(word & 0x3FFU);
        *out_argb = pack_argb(r, g, b, 0xFFU);
        return true;
    }

    case QIMAGE_FORMAT_BGR30:
    case QIMAGE_FORMAT_A2BGR30_PREMULTIPLIED: {
        uint32_t word = 0;
        memcpy(&word, src, sizeof(word));
        uint32_t b = scale_10bit_to_8bit((word >> 20) & 0x3FFU);
        uint32_t g = scale_10bit_to_8bit((word >> 10) & 0x3FFU);
        uint32_t r = scale_10bit_to_8bit(word & 0x3FFU);
        *out_argb = pack_argb(r, g, b, 0xFFU);
        return true;
    }

    default:
        return false;
    }
}

int convert_raw_capture_to_monitor_image(const RawCapture *raw, MonitorImage *out_image) {
    if (!raw || !out_image || !raw->pixels || raw->width == 0 || raw->height == 0) {
        fprintf(stderr, "fast-crop: invalid raw capture buffer\n");
        return 1;
    }
    if ((size_t)raw->width > (size_t)raw->stride / BYTES_PER_PIXEL) {
        fprintf(stderr, "fast-crop: capture stride (%u) smaller than width (%u)\n",
                raw->stride, raw->width);
        return 1;
    }

    size_t pixel_count = (size_t)raw->width * (size_t)raw->height;
    if (pixel_count / raw->height != raw->width) {
        fprintf(stderr, "fast-crop: capture dimensions overflow\n");
        return 1;
    }

    uint32_t probe = 0;
    if (!unpack_kwin_pixel(raw->pixels, raw->format, &probe)) {
        fprintf(stderr, "fast-crop: unsupported KWin QImage::Format (%u)\n", raw->format);
        return 1;
    }

    uint32_t *pixels = malloc(pixel_count * sizeof(uint32_t));
    if (!pixels) {
        perror("fast-crop: allocate monitor image");
        return 1;
    }

    for (uint32_t y = 0; y < raw->height; y++) {
        const uint8_t *src_row = raw->pixels + (size_t)y * (size_t)raw->stride;
        uint32_t *dst_row = pixels + (size_t)y * (size_t)raw->width;

        for (uint32_t x = 0; x < raw->width; x++) {
            uint32_t argb = 0;
            unpack_kwin_pixel(src_row + (size_t)x * BYTES_PER_PIXEL, raw->format, &argb);
            dst_row[x] = argb;
        }
    }

    out_image->width = raw->width;
    out_image->height = raw->height;
    out_image->pixels = pixels;
    return 0;
}

void free_monitor_image(MonitorImage *image) {
    if (!image) return;
    free(image->pixels);
    image->pixels = NULL;
    image->width = 0;
    image->height = 0;
}

static void fill_dimmed_rect(uint32_t *dst_pixels,
                             const MonitorImage *image,
                             PixelRect rect) {
    if (pixel_rect_is_empty(rect)) return;

    int img_w = (int)image->width;
    int img_h = (int)image->height;
    int cx0 = clamp_int(rect.x, 0, img_w);
    int cy0 = clamp_int(rect.y, 0, img_h);
    int cx1 = clamp_int(rect.x + rect.width, 0, img_w);
    int cy1 = clamp_int(rect.y + rect.height, 0, img_h);

    for (int y = cy0; y < cy1; y++) {
        size_t row_offset = (size_t)y * (size_t)image->width;
        for (int x = cx0; x < cx1; x++) {
            dst_pixels[row_offset + (size_t)x] = dim_argb(
                image->pixels[row_offset + (size_t)x], OVERLAY_DIM_PERCENT);
        }
    }
}

void fill_dimmed_image(uint32_t *dst_pixels, const MonitorImage *image) {
    fill_dimmed_rect(dst_pixels, image, (PixelRect){ 0, 0, (int)image->width, (int)image->height });
}

// Fractional scaling & multi-monitor mapping:
//   Derive scale directly from `image.width / logical_w` instead of KWin's
//   reported float `scale` (which can drift by 1px on non-exact fractions due
//   to integer logical rounding), matching wp_viewporter's 1:1 cursor mapping.
//   `out_edges` marks true outer borders of the global drag box so cross-monitor
//   selections omit borders along the seam between monitors.
bool map_selection_to_monitor(const Monitor *monitor,
                              LogicalRect selection,
                              PixelRect *out_pixels,
                              BorderEdges *out_edges) {
    if (out_pixels) *out_pixels = (PixelRect){0, 0, 0, 0};
    if (out_edges) *out_edges = (BorderEdges){false, false, false, false};

    if (!monitor || monitor->logical_w <= 0 || monitor->logical_h <= 0 ||
        monitor->image.width == 0 || monitor->image.height == 0 ||
        selection.width <= 0.0 || selection.height <= 0.0) {
        return false;
    }

    double mon_left = (double)monitor->logical_x;
    double mon_top = (double)monitor->logical_y;
    double mon_right = mon_left + (double)monitor->logical_w;
    double mon_bottom = mon_top + (double)monitor->logical_h;

    double sel_left = selection.x;
    double sel_top = selection.y;
    double sel_right = selection.x + selection.width;
    double sel_bottom = selection.y + selection.height;

    double clip_left = sel_left > mon_left ? sel_left : mon_left;
    double clip_top = sel_top > mon_top ? sel_top : mon_top;
    double clip_right = sel_right < mon_right ? sel_right : mon_right;
    double clip_bottom = sel_bottom < mon_bottom ? sel_bottom : mon_bottom;

    if (clip_right <= clip_left || clip_bottom <= clip_top) {
        return false;
    }

    double scale_x = (double)monitor->image.width / (double)monitor->logical_w;
    double scale_y = (double)monitor->image.height / (double)monitor->logical_h;

    int px0 = clamp_int((int)llround((clip_left - mon_left) * scale_x), 0, (int)monitor->image.width);
    int py0 = clamp_int((int)llround((clip_top - mon_top) * scale_y), 0, (int)monitor->image.height);
    int px1 = clamp_int((int)llround((clip_right - mon_left) * scale_x), 0, (int)monitor->image.width);
    int py1 = clamp_int((int)llround((clip_bottom - mon_top) * scale_y), 0, (int)monitor->image.height);

    if (px1 <= px0 || py1 <= py0) {
        return false;
    }

    if (out_pixels) {
        *out_pixels = (PixelRect){ px0, py0, px1 - px0, py1 - py0 };
    }
    if (out_edges) {
        out_edges->left   = (sel_left   >= mon_left   - 1e-6);
        out_edges->right  = (sel_right  <= mon_right  + 1e-6);
        out_edges->top    = (sel_top    >= mon_top    - 1e-6);
        out_edges->bottom = (sel_bottom <= mon_bottom + 1e-6);
    }
    return true;
}

static void copy_rect_rows(uint32_t *dst_pixels,
                           const uint32_t *src_pixels,
                           uint32_t stride_pixels,
                           PixelRect rect) {
    if (pixel_rect_is_empty(rect)) return;
    size_t row_bytes = (size_t)rect.width * sizeof(uint32_t);
    for (int row = 0; row < rect.height; row++) {
        size_t offset = (size_t)(rect.y + row) * (size_t)stride_pixels + (size_t)rect.x;
        memcpy(dst_pixels + offset, src_pixels + offset, row_bytes);
    }
}

static void fill_clamped_rect(uint32_t *pixels,
                              int img_w, int img_h,
                              int x0, int y0, int x1, int y1,
                              uint32_t color) {
    int cx0 = clamp_int(x0, 0, img_w);
    int cy0 = clamp_int(y0, 0, img_h);
    int cx1 = clamp_int(x1, 0, img_w);
    int cy1 = clamp_int(y1, 0, img_h);

    for (int y = cy0; y < cy1; y++) {
        uint32_t *row = pixels + (size_t)y * (size_t)img_w;
        for (int x = cx0; x < cx1; x++) {
            row[x] = color;
        }
    }
}

static void draw_border_ring(uint32_t *pixels,
                             int img_w, int img_h,
                             PixelRect sel,
                             BorderEdges edges,
                             int offset_outside,
                             int thickness,
                             uint32_t color) {
    if (thickness <= 0 || pixel_rect_is_empty(sel)) return;

    int x0 = sel.x;
    int y0 = sel.y;
    int x1 = sel.x + sel.width;
    int y1 = sel.y + sel.height;
    int pad = offset_outside + thickness;

    int bar_x0 = edges.left   ? (x0 - pad) : x0;
    int bar_x1 = edges.right  ? (x1 + pad) : x1;
    int bar_y0 = edges.top    ? (y0 - pad) : y0;
    int bar_y1 = edges.bottom ? (y1 + pad) : y1;

    if (edges.top) {
        fill_clamped_rect(pixels, img_w, img_h, bar_x0, y0 - pad, bar_x1, y0 - offset_outside, color);
    }
    if (edges.bottom) {
        fill_clamped_rect(pixels, img_w, img_h, bar_x0, y1 + offset_outside, bar_x1, y1 + pad, color);
    }
    if (edges.left) {
        fill_clamped_rect(pixels, img_w, img_h, x0 - pad, bar_y0, x0 - offset_outside, bar_y1, color);
    }
    if (edges.right) {
        fill_clamped_rect(pixels, img_w, img_h, x1 + offset_outside, bar_y0, x1 + pad, bar_y1, color);
    }
}

static PixelRect expand_and_clamp_bounds(PixelRect sel, int img_w, int img_h) {
    if (pixel_rect_is_empty(sel)) return (PixelRect){0, 0, 0, 0};

    int left = clamp_int(sel.x - BORDER_TOTAL_PX, 0, img_w);
    int top = clamp_int(sel.y - BORDER_TOTAL_PX, 0, img_h);
    int right = clamp_int(sel.x + sel.width + BORDER_TOTAL_PX, 0, img_w);
    int bottom = clamp_int(sel.y + sel.height + BORDER_TOTAL_PX, 0, img_h);
    return (PixelRect){ left, top, right - left, bottom - top };
}

// Dirty-rectangle display buffer update:
//   Each SHM buffer tracks `prev_drawn_bounds` (the selection + border last
//   painted into that slot). Restoring only `prev_drawn_bounds` with on-the-fly
//   dimming, copying `next_selection`, drawing the outer hairline frame, and
//   returning the union as damage prevents ghosting without full-screen redraws.
void update_display_buffer(uint32_t *display_pixels,
                           const MonitorImage *image,
                           PixelRect prev_drawn_bounds,
                           PixelRect next_selection,
                           BorderEdges edges,
                           uint32_t border_color,
                           PixelRect *out_next_drawn_bounds,
                           PixelRect *out_damage) {
    int img_w = (int)image->width;
    int img_h = (int)image->height;

    fill_dimmed_rect(display_pixels, image, prev_drawn_bounds);

    if (!pixel_rect_is_empty(next_selection)) {
        copy_rect_rows(display_pixels, image->pixels, image->width, next_selection);
        draw_border_ring(display_pixels, img_w, img_h, next_selection, edges,
                         0, BORDER_INNER_PX, border_color);
        draw_border_ring(display_pixels, img_w, img_h, next_selection, edges,
                         BORDER_INNER_PX, BORDER_OUTER_PX, BORDER_OUTER_COLOR_ARGB);
    }

    PixelRect next_bounds = expand_and_clamp_bounds(next_selection, img_w, img_h);
    if (out_next_drawn_bounds) *out_next_drawn_bounds = next_bounds;
    if (out_damage) *out_damage = pixel_rect_union(prev_drawn_bounds, next_bounds);
}

static uint32_t sample_bilinear_argb(const MonitorImage *img, double sx, double sy) {
    sx = clamp_double(sx, 0.0, (double)(img->width - 1U));
    sy = clamp_double(sy, 0.0, (double)(img->height - 1U));

    uint32_t x0 = (uint32_t)floor(sx);
    uint32_t y0 = (uint32_t)floor(sy);
    uint32_t x1 = x0 + 1U < img->width ? x0 + 1U : x0;
    uint32_t y1 = y0 + 1U < img->height ? y0 + 1U : y0;

    double fx = sx - (double)x0;
    double fy = sy - (double)y0;
    double w00 = (1.0 - fx) * (1.0 - fy);
    double w10 = fx * (1.0 - fy);
    double w01 = (1.0 - fx) * fy;
    double w11 = fx * fy;

    uint32_t p00 = img->pixels[(size_t)y0 * img->width + x0];
    uint32_t p10 = img->pixels[(size_t)y0 * img->width + x1];
    uint32_t p01 = img->pixels[(size_t)y1 * img->width + x0];
    uint32_t p11 = img->pixels[(size_t)y1 * img->width + x1];

    double r = w00 * (double)((p00 >> 16) & 0xFFU)
             + w10 * (double)((p10 >> 16) & 0xFFU)
             + w01 * (double)((p01 >> 16) & 0xFFU)
             + w11 * (double)((p11 >> 16) & 0xFFU);
    double g = w00 * (double)((p00 >> 8)  & 0xFFU)
             + w10 * (double)((p10 >> 8)  & 0xFFU)
             + w01 * (double)((p01 >> 8)  & 0xFFU)
             + w11 * (double)((p11 >> 8)  & 0xFFU);
    double b = w00 * (double)(p00 & 0xFFU)
             + w10 * (double)(p10 & 0xFFU)
             + w01 * (double)(p01 & 0xFFU)
             + w11 * (double)(p11 & 0xFFU);

    uint32_t ru = (uint32_t)clamp_int((int)llround(r), 0, 255);
    uint32_t gu = (uint32_t)clamp_int((int)llround(g), 0, 255);
    uint32_t bu = (uint32_t)clamp_int((int)llround(b), 0, 255);
    return pack_argb(ru, gu, bu, 0xFFU);
}

static size_t find_overlapping_monitors(const Monitor *monitors,
                                        size_t monitor_count,
                                        LogicalRect selection,
                                        size_t *out_indices,
                                        PixelRect *out_slices) {
    size_t overlap_count = 0;
    for (size_t i = 0; i < monitor_count; i++) {
        PixelRect slice = {0, 0, 0, 0};
        if (map_selection_to_monitor(&monitors[i], selection, &slice, NULL)) {
            out_indices[overlap_count] = i;
            out_slices[overlap_count] = slice;
            overlap_count++;
        }
    }
    return overlap_count;
}

// Mixed-DPI multi-monitor compositing:
//   Allocate a transparent canvas at `max_scale` so the highest-DPI monitor
//   keeps 1:1 native pixels via memcpy while lower-DPI monitors upscale with
//   pixel-center-aligned bilinear sampling (+/-0.5) to prevent seam shift.
static int crop_selection_to_bgra(const Monitor *monitors,
                                  const size_t *indices,
                                  const PixelRect *slices,
                                  size_t overlap_count,
                                  LogicalRect selection,
                                  uint32_t **out_pixels,
                                  uint32_t *out_width,
                                  uint32_t *out_height) {
    double max_scale = 0.0;
    for (size_t k = 0; k < overlap_count; k++) {
        const Monitor *mon = &monitors[indices[k]];
        double sx = (double)mon->image.width / (double)mon->logical_w;
        double sy = (double)mon->image.height / (double)mon->logical_h;
        if (sx > max_scale) max_scale = sx;
        if (sy > max_scale) max_scale = sy;
    }

    long long raw_w = llround(selection.width * max_scale);
    long long raw_h = llround(selection.height * max_scale);
    if (raw_w <= 0 || raw_h <= 0 || raw_w > INT_MAX || raw_h > INT_MAX) {
        fprintf(stderr, "fast-crop: invalid composite crop dimensions\n");
        return 1;
    }

    uint32_t out_w = (uint32_t)raw_w;
    uint32_t out_h = (uint32_t)raw_h;
    size_t total_pixels = (size_t)out_w * (size_t)out_h;
    if (total_pixels / out_h != out_w) {
        fprintf(stderr, "fast-crop: composite crop buffer overflow\n");
        return 1;
    }

    uint32_t *canvas = calloc(total_pixels, sizeof(uint32_t));
    if (!canvas) {
        perror("fast-crop: allocate composite buffer");
        return 1;
    }

    for (size_t k = 0; k < overlap_count; k++) {
        const Monitor *mon = &monitors[indices[k]];
        PixelRect src_slice = slices[k];

        double mon_left = (double)mon->logical_x;
        double mon_top = (double)mon->logical_y;
        double mon_right = mon_left + (double)mon->logical_w;
        double mon_bottom = mon_top + (double)mon->logical_h;

        double clip_left = selection.x > mon_left ? selection.x : mon_left;
        double clip_top = selection.y > mon_top ? selection.y : mon_top;
        double clip_right = (selection.x + selection.width) < mon_right
                          ? (selection.x + selection.width) : mon_right;
        double clip_bottom = (selection.y + selection.height) < mon_bottom
                           ? (selection.y + selection.height) : mon_bottom;

        int dx0 = clamp_int((int)llround((clip_left - selection.x) * max_scale), 0, (int)out_w);
        int dy0 = clamp_int((int)llround((clip_top - selection.y) * max_scale), 0, (int)out_h);
        int dx1 = clamp_int((int)llround((clip_right - selection.x) * max_scale), 0, (int)out_w);
        int dy1 = clamp_int((int)llround((clip_bottom - selection.y) * max_scale), 0, (int)out_h);

        int dst_w = dx1 - dx0;
        int dst_h = dy1 - dy0;
        if (dst_w <= 0 || dst_h <= 0) continue;

        double scale_x = (double)mon->image.width / (double)mon->logical_w;
        double scale_y = (double)mon->image.height / (double)mon->logical_h;
        bool exact_copy = fabs(scale_x - max_scale) < 1e-3
                       && fabs(scale_y - max_scale) < 1e-3
                       && dst_w == src_slice.width
                       && dst_h == src_slice.height;

        if (exact_copy) {
            size_t row_bytes = (size_t)dst_w * sizeof(uint32_t);
            for (int row = 0; row < dst_h; row++) {
                const uint32_t *src = mon->image.pixels
                                    + (size_t)(src_slice.y + row) * (size_t)mon->image.width
                                    + (size_t)src_slice.x;
                uint32_t *dst = canvas + (size_t)(dy0 + row) * (size_t)out_w + (size_t)dx0;
                memcpy(dst, src, row_bytes);
            }
        } else {
            for (int dy = dy0; dy < dy1; dy++) {
                double logical_y = selection.y + ((double)dy + 0.5) / max_scale;
                double src_y = (logical_y - mon_top) * scale_y - 0.5;
                uint32_t *dst_row = canvas + (size_t)dy * (size_t)out_w;

                for (int dx = dx0; dx < dx1; dx++) {
                    double logical_x = selection.x + ((double)dx + 0.5) / max_scale;
                    double src_x = (logical_x - mon_left) * scale_x - 0.5;
                    dst_row[dx] = sample_bilinear_argb(&mon->image, src_x, src_y);
                }
            }
        }
    }

    *out_pixels = canvas;
    *out_width = out_w;
    *out_height = out_h;
    return 0;
}

typedef struct {
    uint8_t *data;
    size_t size;
    size_t capacity;
} PngMemoryBuffer;

static void png_mem_write(png_structp png_ptr, png_bytep src, png_size_t len) {
    PngMemoryBuffer *buf = png_get_io_ptr(png_ptr);
    if (len > SIZE_MAX - buf->size) {
        png_error(png_ptr, "PNG buffer size overflow");
    }
    size_t needed = buf->size + len;
    if (needed > buf->capacity) {
        size_t next_cap = buf->capacity ? buf->capacity : SAVE_PNG_INITIAL_CAPACITY;
        while (next_cap < needed) {
            if (next_cap > SIZE_MAX / 2U) {
                next_cap = needed;
                break;
            }
            next_cap *= 2U;
        }
        uint8_t *grown = realloc(buf->data, next_cap);
        if (!grown) {
            png_error(png_ptr, "out of memory growing PNG buffer");
        }
        buf->data = grown;
        buf->capacity = next_cap;
    }
    memcpy(buf->data + buf->size, src, len);
    buf->size = needed;
}

static void png_mem_flush(png_structp png_ptr) {
    (void)png_ptr;
}

static int encode_bgra_png(FILE *stream,
                           PngMemoryBuffer *mem,
                           const uint32_t *pixels,
                           uint32_t width,
                           uint32_t height,
                           uint32_t row_stride_pixels) {
    png_structp png_ptr = png_create_write_struct(PNG_LIBPNG_VER_STRING, NULL, NULL, NULL);
    if (!png_ptr) return 1;

    png_infop info_ptr = png_create_info_struct(png_ptr);
    if (!info_ptr) {
        png_destroy_write_struct(&png_ptr, NULL);
        return 1;
    }
    if (setjmp(png_jmpbuf(png_ptr))) {
        png_destroy_write_struct(&png_ptr, &info_ptr);
        return 1;
    }

    if (mem) {
        png_set_write_fn(png_ptr, mem, png_mem_write, png_mem_flush);
    } else {
        png_init_io(png_ptr, stream);
    }
    png_set_compression_level(png_ptr, PNG_COMPRESSION_LEVEL);
    png_set_sRGB_gAMA_and_cHRM(png_ptr, info_ptr, PNG_sRGB_INTENT_PERCEPTUAL);
    png_set_IHDR(png_ptr, info_ptr, width, height, 8,
                 PNG_COLOR_TYPE_RGBA, PNG_INTERLACE_NONE,
                 PNG_COMPRESSION_TYPE_DEFAULT, PNG_FILTER_TYPE_DEFAULT);
    png_set_bgr(png_ptr);
    png_write_info(png_ptr, info_ptr);

    for (uint32_t y = 0; y < height; y++) {
        const uint8_t *row_ptr = (const uint8_t *)(pixels + (size_t)y * (size_t)row_stride_pixels);
        png_write_row(png_ptr, (png_const_bytep)row_ptr);
    }

    png_write_end(png_ptr, NULL);
    png_destroy_write_struct(&png_ptr, &info_ptr);
    return stream ? (fflush(stream) != 0) : 0;
}

static int write_bgra_png_to_stream(FILE *output,
                                    const uint32_t *pixels,
                                    uint32_t width,
                                    uint32_t height,
                                    uint32_t row_stride_pixels) {
    return encode_bgra_png(output, NULL, pixels, width, height, row_stride_pixels);
}

static int pipe_bgra_to_clipboard(const uint32_t *pixels,
                                  uint32_t width,
                                  uint32_t height,
                                  uint32_t stride_pixels) {
    signal(SIGPIPE, SIG_IGN);
    FILE *clipboard = popen(CLIPBOARD_COMMAND, "w");
    if (!clipboard) {
        perror("fast-crop: start clipboard command");
        return 1;
    }

    int png_failed = write_bgra_png_to_stream(clipboard, pixels, width, height, stride_pixels);
    int copy_status = pclose(clipboard);
    if (png_failed || copy_status != 0) {
        fprintf(stderr, "fast-crop: PNG encoding or clipboard copy failed\n");
        return 1;
    }
    return 0;
}

static int pipe_png_buffer_to_clipboard(const uint8_t *data, size_t size) {
    signal(SIGPIPE, SIG_IGN);
    FILE *clipboard = popen(CLIPBOARD_COMMAND, "w");
    if (!clipboard) {
        perror("fast-crop: start clipboard command");
        return 1;
    }

    size_t written = fwrite(data, 1, size, clipboard);
    int flush_failed = fflush(clipboard) != 0;
    int copy_status = pclose(clipboard);
    if (written != size || flush_failed || copy_status != 0) {
        fprintf(stderr, "fast-crop: clipboard copy failed\n");
        return 1;
    }
    return 0;
}

static char *join_dir_and_name(const char *dir, const char *name) {
    size_t dir_len = strlen(dir);
    while (dir_len > 1 && dir[dir_len - 1] == '/') {
        dir_len--;
    }
    bool need_slash = !(dir_len == 1 && dir[0] == '/');
    size_t name_len = strlen(name);
    char *joined = malloc(dir_len + (need_slash ? 1U : 0U) + name_len + 1U);
    if (!joined) return NULL;

    memcpy(joined, dir, dir_len);
    size_t pos = dir_len;
    if (need_slash) joined[pos++] = '/';
    memcpy(joined + pos, name, name_len + 1U);
    return joined;
}

static int write_all(int fd, const uint8_t *data, size_t size) {
    size_t written = 0;
    while (written < size) {
        ssize_t chunk = write(fd, data + written, size - written);
        if (chunk < 0 && errno == EINTR) continue;
        if (chunk <= 0) return -1;
        written += (size_t)chunk;
    }
    return 0;
}

// Match ^[0-9]+_.*\.png$ without regex allocations so both raw and renamed
// captures advance the sequence counter reliably.
static bool parse_seq_png_name(const char *name, uint64_t *out_seq) {
    if (!name || name[0] < '0' || name[0] > '9') return false;

    const char *p = name;
    uint64_t val = 0;
    while (*p >= '0' && *p <= '9') {
        uint64_t digit = (uint64_t)(*p - '0');
        if (val > (UINT64_MAX - digit) / 10ULL) return false;
        val = val * 10ULL + digit;
        p++;
    }
    if (*p != '_') return false;

    size_t rest_len = strlen(p + 1);
    if (rest_len < 4U || strcmp(p + 1 + rest_len - 4U, ".png") != 0) return false;
    *out_seq = val;
    return true;
}

static int open_save_lock(void) {
    const char *xdg_runtime = getenv("XDG_RUNTIME_DIR");
    char *lock_dir = NULL;
    if (xdg_runtime && xdg_runtime[0] != '\0') {
        lock_dir = join_dir_and_name(xdg_runtime, SAVE_RUNTIME_SUBDIR);
    } else {
        int needed = snprintf(NULL, 0, "/tmp/fast-crop-%lu", (unsigned long)getuid());
        if (needed < 0) return -1;
        lock_dir = malloc((size_t)needed + 1U);
        if (lock_dir) {
            snprintf(lock_dir, (size_t)needed + 1U, "/tmp/fast-crop-%lu", (unsigned long)getuid());
        }
    }
    if (!lock_dir) {
        perror("fast-crop: allocate runtime lock directory");
        return -1;
    }

    if (mkdir(lock_dir, 0700) != 0 && errno != EEXIST) {
        perror("fast-crop: create runtime lock directory");
        free(lock_dir);
        return -1;
    }

    struct stat st;
    if (stat(lock_dir, &st) != 0 || !S_ISDIR(st.st_mode) || st.st_uid != getuid()) {
        fprintf(stderr, "fast-crop: unsafe runtime lock directory: %s\n", lock_dir);
        free(lock_dir);
        return -1;
    }

    char *lock_path = join_dir_and_name(lock_dir, SAVE_LOCK_FILENAME);
    free(lock_dir);
    if (!lock_path) {
        perror("fast-crop: allocate save lock path");
        return -1;
    }

    int lock_fd = open(lock_path, O_CREAT | O_RDWR | O_CLOEXEC, 0600);
    free(lock_path);
    if (lock_fd < 0) {
        perror("fast-crop: open save lock");
        return -1;
    }

    while (flock(lock_fd, LOCK_EX) != 0) {
        if (errno == EINTR) continue;
        perror("fast-crop: acquire save lock");
        close(lock_fd);
        return -1;
    }
    return lock_fd;
}

static int next_save_sequence(const char *save_dir, uint64_t *out_next) {
    DIR *dir = opendir(save_dir);
    if (!dir) {
        perror("fast-crop: open save directory");
        return 1;
    }

    bool found = false;
    uint64_t max_seq = 0;
    errno = 0;
    struct dirent *entry;
    while ((entry = readdir(dir)) != NULL) {
        uint64_t seq = 0;
        if (parse_seq_png_name(entry->d_name, &seq) && (!found || seq > max_seq)) {
            found = true;
            max_seq = seq;
        }
    }
    int scan_err = errno;
    closedir(dir);
    if (scan_err != 0) {
        errno = scan_err;
        perror("fast-crop: scan save directory");
        return 1;
    }
    if (found && max_seq == UINT64_MAX) {
        fprintf(stderr, "fast-crop: save sequence overflow\n");
        return 1;
    }
    *out_next = found ? (max_seq + 1ULL) : 1ULL;
    return 0;
}

static int save_png_buffer_to_dir(const PngMemoryBuffer *buf,
                                  const char *save_dir,
                                  char **out_final_path) {
    *out_final_path = NULL;

    struct stat dir_st;
    if (stat(save_dir, &dir_st) != 0 || !S_ISDIR(dir_st.st_mode)) {
        fprintf(stderr, "fast-crop: save directory does not exist: %s\n", save_dir);
        return 1;
    }

    char tmp_name[64];
    snprintf(tmp_name, sizeof(tmp_name), ".tmp.%lu.png", (unsigned long)getpid());
    char *tmp_path = join_dir_and_name(save_dir, tmp_name);
    if (!tmp_path) {
        perror("fast-crop: allocate save temp path");
        return 1;
    }

    int tmp_fd = open(tmp_path, O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0644);
    if (tmp_fd < 0) {
        perror("fast-crop: create save temp PNG");
        free(tmp_path);
        return 1;
    }

    int write_failed = write_all(tmp_fd, buf->data, buf->size) != 0;
    int close_failed = close(tmp_fd) != 0;
    if (write_failed || close_failed) {
        perror("fast-crop: write save temp PNG");
        unlink(tmp_path);
        free(tmp_path);
        return 1;
    }

    int lock_fd = open_save_lock();
    if (lock_fd < 0) {
        unlink(tmp_path);
        free(tmp_path);
        return 1;
    }

    uint64_t next_seq = 0;
    if (next_save_sequence(save_dir, &next_seq) != 0) {
        flock(lock_fd, LOCK_UN);
        close(lock_fd);
        unlink(tmp_path);
        free(tmp_path);
        return 1;
    }

    char final_name[48];
    snprintf(final_name, sizeof(final_name), "%03" PRIu64 "_raw.png", next_seq);
    char *final_path = join_dir_and_name(save_dir, final_name);
    if (!final_path) {
        perror("fast-crop: allocate final PNG path");
        flock(lock_fd, LOCK_UN);
        close(lock_fd);
        unlink(tmp_path);
        free(tmp_path);
        return 1;
    }

    struct stat existing;
    if (lstat(final_path, &existing) == 0 || errno != ENOENT) {
        fprintf(stderr, "fast-crop: refusing to overwrite target: %s\n", final_path);
        free(final_path);
        flock(lock_fd, LOCK_UN);
        close(lock_fd);
        unlink(tmp_path);
        free(tmp_path);
        return 1;
    }

    if (rename(tmp_path, final_path) != 0) {
        perror("fast-crop: rename temp PNG into place");
        free(final_path);
        flock(lock_fd, LOCK_UN);
        close(lock_fd);
        unlink(tmp_path);
        free(tmp_path);
        return 1;
    }

    flock(lock_fd, LOCK_UN);
    close(lock_fd);
    free(tmp_path);
    *out_final_path = final_path;
    return 0;
}

static int save_and_copy_bgra(const uint32_t *pixels,
                              uint32_t width,
                              uint32_t height,
                              uint32_t stride_pixels,
                              const char *save_dir,
                              bool print_path) {
    PngMemoryBuffer mem = {0};
    if (encode_bgra_png(NULL, &mem, pixels, width, height, stride_pixels) != 0) {
        free(mem.data);
        fprintf(stderr, "fast-crop: PNG encoding failed\n");
        return 1;
    }

    char *saved_path = NULL;
    if (save_png_buffer_to_dir(&mem, save_dir, &saved_path) != 0) {
        free(mem.data);
        return 1;
    }

    int copy_failed = pipe_png_buffer_to_clipboard(mem.data, mem.size);
    free(mem.data);
    if (copy_failed == 0 && print_path) {
        printf("%s\n", saved_path);
        fflush(stdout);
    }
    free(saved_path);
    return copy_failed;
}

static int write_bgra_to_path(const char *path,
                              const uint32_t *pixels,
                              uint32_t width,
                              uint32_t height,
                              uint32_t stride_pixels) {
    if (strcmp(path, "-") == 0) {
        return write_bgra_png_to_stream(stdout, pixels, width, height, stride_pixels) ? 1 : 0;
    }

    struct stat st;
    bool exists = false;
    if (stat(path, &st) == 0) {
        exists = true;
        if (S_ISDIR(st.st_mode)) {
            fprintf(stderr, "fast-crop: output path is a directory: %s\n", path);
            return 1;
        }
        if (!S_ISREG(st.st_mode)) {
            FILE *fp = fopen(path, "wb");
            if (!fp) {
                perror("fast-crop: open output PNG");
                return 1;
            }
            int png_failed = write_bgra_png_to_stream(fp, pixels, width, height, stride_pixels);
            int close_failed = fclose(fp) != 0;
            if (png_failed || close_failed) {
                fprintf(stderr, "fast-crop: failed to write PNG to %s\n", path);
                return 1;
            }
            return 0;
        }
    } else if (errno != ENOENT) {
        perror("fast-crop: stat output PNG");
        return 1;
    }

    // Write via a sibling temp file and rename on success so a failed encode or
    // full disk never truncates or deletes an existing file at `path`.
    size_t path_len = strlen(path);
    const char suffix[] = ".tmp.XXXXXX";
    char *tmp_path = malloc(path_len + sizeof(suffix));
    if (!tmp_path) {
        perror("fast-crop: allocate temp output path");
        return 1;
    }
    memcpy(tmp_path, path, path_len);
    memcpy(tmp_path + path_len, suffix, sizeof(suffix));

    int fd = mkstemp(tmp_path);
    if (fd < 0) {
        perror("fast-crop: create temp output PNG");
        free(tmp_path);
        return 1;
    }

    mode_t mode;
    if (exists) {
        mode = st.st_mode & 0777;
    } else {
        mode_t current_umask = umask(0);
        umask(current_umask);
        mode = 0666 & ~current_umask;
    }
    (void)fchmod(fd, mode);

    FILE *fp = fdopen(fd, "wb");
    if (!fp) {
        perror("fast-crop: fdopen temp output PNG");
        close(fd);
        unlink(tmp_path);
        free(tmp_path);
        return 1;
    }

    int png_failed = write_bgra_png_to_stream(fp, pixels, width, height, stride_pixels);
    int close_failed = fclose(fp) != 0;
    if (png_failed || close_failed) {
        unlink(tmp_path);
        free(tmp_path);
        fprintf(stderr, "fast-crop: failed to write PNG to %s\n", path);
        return 1;
    }
    if (rename(tmp_path, path) != 0) {
        perror("fast-crop: replace output PNG");
        unlink(tmp_path);
        free(tmp_path);
        return 1;
    }
    free(tmp_path);
    return 0;
}

static int emit_bgra_png(const uint32_t *pixels,
                         uint32_t width,
                         uint32_t height,
                         uint32_t stride_pixels,
                         const EmitOptions *opts) {
    if (opts && opts->save_dir) {
        return save_and_copy_bgra(pixels, width, height, stride_pixels,
                                  opts->save_dir, opts->print_path);
    }
    if (opts && opts->output_path) {
        return write_bgra_to_path(opts->output_path, pixels, width, height, stride_pixels);
    }
    return pipe_bgra_to_clipboard(pixels, width, height, stride_pixels);
}

int emit_image_png(const MonitorImage *image, const EmitOptions *opts) {
    if (!image || !image->pixels || image->width == 0 || image->height == 0) {
        return 1;
    }
    return emit_bgra_png(image->pixels, image->width, image->height, image->width, opts);
}

int emit_selection_png(const Monitor *monitors,
                       size_t monitor_count,
                       LogicalRect selection,
                       const EmitOptions *opts) {
    size_t indices[MAX_MONITORS];
    PixelRect slices[MAX_MONITORS];
    size_t overlap_count = find_overlapping_monitors(monitors, monitor_count,
                                                     selection, indices, slices);
    if (overlap_count == 0) {
        fprintf(stderr, "fast-crop: selection does not overlap any monitor\n");
        return 1;
    }

    const uint32_t *png_pixels = NULL;
    uint32_t *owned_canvas = NULL;
    uint32_t png_width = 0;
    uint32_t png_height = 0;
    uint32_t png_stride_pixels = 0;

    if (overlap_count == 1) {
        const Monitor *mon = &monitors[indices[0]];
        PixelRect s = slices[0];
        png_pixels = mon->image.pixels
                   + (size_t)s.y * (size_t)mon->image.width
                   + (size_t)s.x;
        png_width = (uint32_t)s.width;
        png_height = (uint32_t)s.height;
        png_stride_pixels = mon->image.width;
    } else {
        if (crop_selection_to_bgra(monitors, indices, slices, overlap_count,
                                   selection, &owned_canvas, &png_width, &png_height) != 0) {
            return 1;
        }
        png_pixels = owned_canvas;
        png_stride_pixels = png_width;
    }

    int failed = emit_bgra_png(png_pixels, png_width, png_height, png_stride_pixels, opts);
    free(owned_canvas);
    return failed;
}
