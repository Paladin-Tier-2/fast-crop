#define _GNU_SOURCE
#include "fast_crop.h"

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <systemd/sd-bus.h>
#include <unistd.h>

typedef struct {
    int read_fd;
    RawCapture raw;
} PendingCapture;

static int append_bool_option(sd_bus_message *msg, const char *key, int value) {
    int status = sd_bus_message_open_container(msg, SD_BUS_TYPE_DICT_ENTRY, "sv");
    if (status >= 0) status = sd_bus_message_append(msg, "s", key);
    if (status >= 0) status = sd_bus_message_open_container(msg, SD_BUS_TYPE_VARIANT, "b");
    if (status >= 0) status = sd_bus_message_append(msg, "b", value);
    if (status >= 0) status = sd_bus_message_close_container(msg);
    if (status >= 0) status = sd_bus_message_close_container(msg);
    return status;
}

static int read_uint32_from_variant(sd_bus_message *reply, uint32_t *out_value) {
    char type = 0;
    const char *contents = NULL;
    int status = sd_bus_message_peek_type(reply, &type, &contents);
    if (status < 0) return status;

    if (type == SD_BUS_TYPE_UINT32) {
        return sd_bus_message_read(reply, "u", out_value);
    }
    if (type == SD_BUS_TYPE_INT32) {
        int32_t signed_val = 0;
        status = sd_bus_message_read(reply, "i", &signed_val);
        if (status >= 0 && signed_val >= 0) {
            *out_value = (uint32_t)signed_val;
            return status;
        }
        return -EINVAL;
    }
    return sd_bus_message_skip(reply, NULL);
}

static int read_capture_metadata(sd_bus_message *reply, RawCapture *raw) {
    int status = sd_bus_message_enter_container(reply, SD_BUS_TYPE_ARRAY, "{sv}");
    if (status < 0) return status;

    while ((status = sd_bus_message_enter_container(reply, SD_BUS_TYPE_DICT_ENTRY, "sv")) > 0) {
        const char *key = NULL;
        status = sd_bus_message_read(reply, "s", &key);
        if (status < 0) return status;

        status = sd_bus_message_enter_container(reply, SD_BUS_TYPE_VARIANT, NULL);
        if (status < 0) return status;

        if (strcmp(key, "width") == 0) {
            status = read_uint32_from_variant(reply, &raw->width);
        } else if (strcmp(key, "height") == 0) {
            status = read_uint32_from_variant(reply, &raw->height);
        } else if (strcmp(key, "stride") == 0) {
            status = read_uint32_from_variant(reply, &raw->stride);
        } else if (strcmp(key, "format") == 0) {
            status = read_uint32_from_variant(reply, &raw->format);
        } else {
            status = sd_bus_message_skip(reply, NULL);
        }
        if (status < 0) return status;

        status = sd_bus_message_exit_container(reply);
        if (status < 0) return status;
        status = sd_bus_message_exit_container(reply);
        if (status < 0) return status;
    }

    if (status < 0) return status;
    return sd_bus_message_exit_container(reply);
}

static int read_capture_pixels(int pixels_fd, RawCapture *raw) {
    if (raw->width == 0 || raw->height == 0 ||
        (size_t)raw->width > (size_t)raw->stride / BYTES_PER_PIXEL) {
        fprintf(stderr, "fast-crop: invalid capture metadata (%ux%u, stride %u)\n",
                raw->width, raw->height, raw->stride);
        close(pixels_fd);
        return 1;
    }

    size_t total_bytes = (size_t)raw->stride * (size_t)raw->height;
    if (total_bytes / raw->height != raw->stride) {
        fprintf(stderr, "fast-crop: capture byte count overflow\n");
        close(pixels_fd);
        return 1;
    }

    uint8_t *pixels = malloc(total_bytes);
    if (!pixels) {
        perror("fast-crop: allocate raw capture buffer");
        close(pixels_fd);
        return 1;
    }

    size_t bytes_read = 0;
    while (bytes_read < total_bytes) {
        ssize_t chunk = read(pixels_fd, pixels + bytes_read, total_bytes - bytes_read);
        if (chunk < 0 && errno == EINTR) continue;
        if (chunk < 0) {
            perror("fast-crop: read KWin pixel pipe");
            break;
        }
        if (chunk == 0) break;
        bytes_read += (size_t)chunk;
    }
    close(pixels_fd);

    if (bytes_read != total_bytes) {
        fprintf(stderr, "fast-crop: incomplete capture (%zu of %zu bytes)\n",
                bytes_read, total_bytes);
        free(pixels);
        return 1;
    }

    raw->pixels = pixels;
    return 0;
}

static int start_capture_call(sd_bus *bus,
                              const char *method,
                              const char *screen_name,
                              PendingCapture *out) {
    out->read_fd = -1;
    memset(&out->raw, 0, sizeof(out->raw));

    int capture_pipe[2] = {-1, -1};
    if (pipe2(capture_pipe, O_CLOEXEC) < 0) {
        perror("fast-crop: create capture pipe");
        return 1;
    }

    sd_bus_message *request = NULL;
    int status = sd_bus_message_new_method_call(
        bus, &request,
        KWIN_DBUS_SERVICE, KWIN_DBUS_PATH,
        KWIN_DBUS_INTERFACE, method);

    if (status >= 0 && screen_name) status = sd_bus_message_append(request, "s", screen_name);
    if (status >= 0) status = sd_bus_message_open_container(request, SD_BUS_TYPE_ARRAY, "{sv}");
    if (status >= 0) status = append_bool_option(request, "native-resolution", 1);
    if (status >= 0) status = append_bool_option(request, "include-cursor", 0);
    if (status >= 0) status = sd_bus_message_close_container(request);
    if (status >= 0) status = sd_bus_message_append(request, "h", capture_pipe[1]);

    const char *target = screen_name ? screen_name : "active";
    if (status < 0) {
        fprintf(stderr, "fast-crop: build %s request for %s: %s\n",
                method, target, strerror(-status));
        close(capture_pipe[0]);
        close(capture_pipe[1]);
        sd_bus_message_unref(request);
        return 1;
    }

    sd_bus_error error = SD_BUS_ERROR_NULL;
    sd_bus_message *reply = NULL;
    status = sd_bus_call(bus, request, 0, &error, &reply);
    close(capture_pipe[1]);
    sd_bus_message_unref(request);

    if (status < 0) {
        fprintf(stderr, "fast-crop: KWin %s(%s) failed: %s\n",
                method, target, error.message ? error.message : strerror(-status));
        close(capture_pipe[0]);
        sd_bus_error_free(&error);
        return 1;
    }

    status = read_capture_metadata(reply, &out->raw);
    sd_bus_message_unref(reply);
    if (status < 0) {
        fprintf(stderr, "fast-crop: parse KWin metadata for %s: %s\n",
                target, strerror(-status));
        close(capture_pipe[0]);
        return 1;
    }

    out->read_fd = capture_pipe[0];
    return 0;
}

// Two-phase multi-monitor capture via KWin ScreenShot2:
//   Call CaptureScreen per output (not CaptureWorkspace) so mixed-DPI setups
//   return each monitor's exact native hardware pixels with zero resampling.
//   KWin snapshots synchronously during the D-Bus call and streams raw bytes
//   onto the pipe from a background thread, so issuing all calls in Phase 1
//   before draining pipes in Phase 2 freezes every monitor nearly together.
//   Closing capture_pipe[1] right after sd_bus_call is required so read()
//   receives EOF when KWin finishes writing.
static uint32_t pack_opaque_rgb(uint32_t r, uint32_t g, uint32_t b) {
    return (0xFFU << 24) | ((r & 0xFFU) << 16) | ((g & 0xFFU) << 8) | (b & 0xFFU);
}

static bool read_accent_color_from_kdeglobals(uint32_t *out_argb) {
    const char *home = getenv("HOME");
    if (!home || home[0] == '\0') return false;

    char path[512];
    int written = snprintf(path, sizeof(path), "%s/.config/kdeglobals", home);
    if (written <= 0 || (size_t)written >= sizeof(path)) return false;

    FILE *fp = fopen(path, "r");
    if (!fp) return false;

    char line[256];
    bool in_selection = false;
    bool found = false;
    while (fgets(line, sizeof(line), fp)) {
        if (line[0] == '[') {
            in_selection = (strncmp(line, "[Colors:Selection]", 18) == 0);
            continue;
        }
        if (in_selection && strncmp(line, "BackgroundNormal=", 17) == 0) {
            unsigned r = 0, g = 0, b = 0;
            if (sscanf(line + 17, "%u,%u,%u", &r, &g, &b) == 3 &&
                r <= 255U && g <= 255U && b <= 255U) {
                *out_argb = pack_opaque_rgb(r, g, b);
                found = true;
                break;
            }
        }
    }
    fclose(fp);
    return found;
}

static uint32_t read_system_accent_color(sd_bus *bus) {
    sd_bus_message *reply = NULL;
    sd_bus_error error = SD_BUS_ERROR_NULL;
    int status = sd_bus_call_method(
        bus,
        "org.freedesktop.portal.Desktop",
        "/org/freedesktop/portal/desktop",
        "org.freedesktop.portal.Settings",
        "Read",
        &error,
        &reply,
        "ss",
        "org.freedesktop.appearance",
        "accent-color");
    sd_bus_error_free(&error);

    if (status >= 0 && reply) {
        double r = 0.0, g = 0.0, b = 0.0;
        status = sd_bus_message_enter_container(reply, SD_BUS_TYPE_VARIANT, NULL);
        if (status >= 0) status = sd_bus_message_enter_container(reply, SD_BUS_TYPE_VARIANT, NULL);
        if (status >= 0) status = sd_bus_message_read(reply, "(ddd)", &r, &g, &b);
        sd_bus_message_unref(reply);

        if (status >= 0 && isfinite(r) && isfinite(g) && isfinite(b)) {
            if (r < 0.0) r = 0.0;
            if (r > 1.0) r = 1.0;
            if (g < 0.0) g = 0.0;
            if (g > 1.0) g = 1.0;
            if (b < 0.0) b = 0.0;
            if (b > 1.0) b = 1.0;
            return pack_opaque_rgb((uint32_t)llround(r * 255.0),
                                   (uint32_t)llround(g * 255.0),
                                   (uint32_t)llround(b * 255.0));
        }
    } else if (reply) {
        sd_bus_message_unref(reply);
    }

    uint32_t kde_color = BORDER_FALLBACK_COLOR_ARGB;
    if (read_accent_color_from_kdeglobals(&kde_color)) {
        return kde_color;
    }
    return BORDER_FALLBACK_COLOR_ARGB;
}

int capture_all_monitors(Monitor *monitors, size_t monitor_count, uint32_t *out_accent_color) {
    if (!monitors || monitor_count == 0 || monitor_count > MAX_MONITORS) {
        fprintf(stderr, "fast-crop: invalid monitor count (%zu)\n", monitor_count);
        return 1;
    }

    sd_bus *bus = NULL;
    int status = sd_bus_default_user(&bus);
    if (status < 0) {
        fprintf(stderr, "fast-crop: connect session D-Bus: %s\n", strerror(-status));
        return 1;
    }

    PendingCapture pending[MAX_MONITORS];
    for (size_t i = 0; i < monitor_count; i++) {
        pending[i].read_fd = -1;
    }

    if (out_accent_color) {
        // Resolve portal accent color before opening CaptureScreen pipes so a
        // slow portal reply cannot hold compositor capture streams open.
        *out_accent_color = read_system_accent_color(bus);
    }

    for (size_t i = 0; i < monitor_count; i++) {
        if (start_capture_call(bus, KWIN_METHOD_CAPTURE_SCREEN, monitors[i].name, &pending[i]) != 0) {
            for (size_t j = 0; j < i; j++) close(pending[j].read_fd);
            sd_bus_unref(bus);
            return 1;
        }
    }
    sd_bus_unref(bus);

    for (size_t i = 0; i < monitor_count; i++) {
        int fd = pending[i].read_fd;
        pending[i].read_fd = -1;

        if (read_capture_pixels(fd, &pending[i].raw) != 0 ||
            convert_raw_capture_to_monitor_image(&pending[i].raw, &monitors[i].image) != 0) {
            free(pending[i].raw.pixels);
            for (size_t j = i + 1; j < monitor_count; j++) {
                if (pending[j].read_fd >= 0) close(pending[j].read_fd);
            }
            for (size_t j = 0; j < i; j++) free_monitor_image(&monitors[j].image);
            return 1;
        }
        free(pending[i].raw.pixels);
    }

    return 0;
}

int capture_target(CaptureTarget target, const char *screen_name, MonitorImage *out_image) {
    if (!out_image) return 1;

    const char *method = NULL;
    const char *arg = NULL;
    switch (target) {
    case CAPTURE_ACTIVE_WINDOW:
        method = "CaptureActiveWindow";
        break;
    case CAPTURE_ACTIVE_SCREEN:
        method = "CaptureActiveScreen";
        break;
    case CAPTURE_NAMED_SCREEN:
        if (!screen_name || screen_name[0] == '\0') {
            fprintf(stderr, "fast-crop: --screen requires a non-empty output name\n");
            return 1;
        }
        method = KWIN_METHOD_CAPTURE_SCREEN;
        arg = screen_name;
        break;
    case CAPTURE_WORKSPACE:
        method = "CaptureWorkspace";
        break;
    default:
        return 1;
    }

    sd_bus *bus = NULL;
    int status = sd_bus_default_user(&bus);
    if (status < 0) {
        fprintf(stderr, "fast-crop: connect session D-Bus: %s\n", strerror(-status));
        return 1;
    }

    PendingCapture pending;
    int rc = start_capture_call(bus, method, arg, &pending);
    sd_bus_unref(bus);
    if (rc != 0) return 1;

    rc = (read_capture_pixels(pending.read_fd, &pending.raw) != 0 ||
          convert_raw_capture_to_monitor_image(&pending.raw, out_image) != 0);
    free(pending.raw.pixels);
    return rc;
}
