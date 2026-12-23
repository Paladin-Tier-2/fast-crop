#ifndef FAST_CROP_H
#define FAST_CROP_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// User-tunable settings (edit, then run `make`).
#define OVERLAY_DIM_PERCENT        55U

#define BORDER_OUTER_PX            1
#define BORDER_INNER_PX            5
#define BORDER_TOTAL_PX            (BORDER_OUTER_PX + BORDER_INNER_PX)
#define BORDER_OUTER_COLOR_ARGB    0xFF101010U
#define BORDER_FALLBACK_COLOR_ARGB 0xFFFFFFFFU

#define MIN_SELECTION_LOGICAL_PX    2.0
#define OVERLAY_NO_FOCUS_TIMEOUT_MS 2000U
#define OVERLAY_IDLE_TIMEOUT_MS     30000U

// zlib level 1 prioritizes instant clipboard latency over file size.
#define PNG_COMPRESSION_LEVEL 1

#define CLIPBOARD_COMMAND          "wl-copy --type image/png"
#define CURSOR_NAME                "crosshair"
#define CURSOR_SIZE                24
#define SAVE_RUNTIME_SUBDIR        "fast-crop"
#define SAVE_LOCK_FILENAME         "save.lock"
#define SAVE_PNG_INITIAL_CAPACITY  (256U * 1024U)

// Fixed limits and protocol identifiers.
#define MAX_MONITORS               16U
#define MONITOR_NAME_MAX           64U
#define SHM_BUFFER_COUNT           2U
#define BYTES_PER_PIXEL            4U

#define KWIN_DBUS_SERVICE          "org.kde.KWin"
#define KWIN_DBUS_PATH             "/org/kde/KWin/ScreenShot2"
#define KWIN_DBUS_INTERFACE        "org.kde.KWin.ScreenShot2"
#define KWIN_METHOD_CAPTURE_SCREEN "CaptureScreen"

#define WAYLAND_LAYER_NAMESPACE    "dock"
#define WAYLAND_SHM_MEMFD_NAME     "fast-crop-shm"
#define WAYLAND_EXCLUSIVE_IGNORE   (-1)

// Qt QImage::Format enum values returned in KWin's ScreenShot2 metadata dict.
typedef enum {
    QIMAGE_FORMAT_RGB32                  = 4,
    QIMAGE_FORMAT_ARGB32                 = 5,
    QIMAGE_FORMAT_ARGB32_PREMULTIPLIED   = 6,
    QIMAGE_FORMAT_RGBX8888               = 16,
    QIMAGE_FORMAT_RGBA8888               = 17,
    QIMAGE_FORMAT_RGBA8888_PREMULTIPLIED = 18,
    QIMAGE_FORMAT_BGR30                  = 19,
    QIMAGE_FORMAT_A2BGR30_PREMULTIPLIED  = 20,
    QIMAGE_FORMAT_RGB30                  = 21,
    QIMAGE_FORMAT_A2RGB30_PREMULTIPLIED  = 22
} QImageFormat;

//  pixel layout:
//   Every MonitorImage stores tightly packed uint32_t pixels as 0xAARRGGBB
//   (bytes [B, G, R, A] in memory on little-endian Linux). Using this single
//   representation everywhere lets Wayland WL_SHM_FORMAT_XRGB8888 blit rows
//   with plain memcpy AND lets libpng encode rows directly via png_set_bgr().
typedef struct {
    int x;
    int y;
    int width;
    int height;
} PixelRect;

typedef struct {
    double x;
    double y;
    double width;
    double height;
} LogicalRect;

typedef struct {
    bool left;
    bool right;
    bool top;
    bool bottom;
} BorderEdges;

typedef struct {
    uint32_t width;
    uint32_t height;
    uint32_t stride;
    uint32_t format;
    uint8_t *pixels;
} RawCapture;

typedef struct {
    uint32_t width;
    uint32_t height;
    uint32_t *pixels;
} MonitorImage;

typedef struct {
    char name[MONITOR_NAME_MAX];
    int32_t logical_x;
    int32_t logical_y;
    int32_t logical_w;
    int32_t logical_h;
    MonitorImage image;
} Monitor;

typedef enum {
    OVERLAY_CONFIRMED = 0,
    OVERLAY_CANCELLED = 1,
    OVERLAY_FAILED    = 2
} OverlayResult;

typedef struct OverlaySession OverlaySession;

int overlay_connect_and_discover(OverlaySession **out_session,
                                 Monitor *monitors,
                                 size_t *out_count);
OverlayResult overlay_freeze_and_select(OverlaySession *session,
                                        const Monitor *monitors,
                                        size_t monitor_count,
                                        uint32_t border_color,
                                        LogicalRect *out_selection);
void overlay_disconnect(OverlaySession *session);

typedef enum {
    CAPTURE_ACTIVE_WINDOW = 0,
    CAPTURE_ACTIVE_SCREEN = 1,
    CAPTURE_NAMED_SCREEN  = 2,
    CAPTURE_WORKSPACE     = 3
} CaptureTarget;

int capture_all_monitors(Monitor *monitors, size_t monitor_count, uint32_t *out_accent_color);
int capture_target(CaptureTarget target, const char *screen_name, MonitorImage *out_image);

int convert_raw_capture_to_monitor_image(const RawCapture *raw, MonitorImage *out_image);
void free_monitor_image(MonitorImage *image);
void fill_dimmed_image(uint32_t *dst_pixels, const MonitorImage *image);

bool pixel_rect_is_empty(PixelRect rect);
PixelRect pixel_rect_union(PixelRect a, PixelRect b);
LogicalRect logical_rect_from_drag(double start_x, double start_y, double end_x, double end_y);

bool map_selection_to_monitor(const Monitor *monitor,
                              LogicalRect selection,
                              PixelRect *out_pixels,
                              BorderEdges *out_edges);

void update_display_buffer(uint32_t *display_pixels,
                           const MonitorImage *image,
                           PixelRect prev_drawn_bounds,
                           PixelRect next_selection,
                           BorderEdges edges,
                           uint32_t border_color,
                           PixelRect *out_next_drawn_bounds,
                           PixelRect *out_damage);

typedef struct {
    const char *output_path;
    const char *save_dir;
    bool print_path;
} EmitOptions;

int emit_image_png(const MonitorImage *image, const EmitOptions *opts);
int emit_selection_png(const Monitor *monitors,
                       size_t monitor_count,
                       LogicalRect selection,
                       const EmitOptions *opts);

#endif
