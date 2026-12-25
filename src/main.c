#define _POSIX_C_SOURCE 200809L
#include "fast_crop.h"

#include <limits.h>
#include <sys/stat.h>
#include <unistd.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef enum {
    MODE_INTERACTIVE = 0,
    MODE_CAPTURE     = 1
} AppMode;

typedef struct {
    AppMode mode;
    CaptureTarget target;
    const char *screen_name;
    EmitOptions emit;
} CliOptions;

static void print_usage(void) {
    fprintf(stderr,
            "usage: fast-crop [--window|-w | --screen|-s [NAME] | --workspace|-a] "
            "[--output|-o PATH|- | --save-dir DIR [--print-path]]\n");
}

static bool set_capture_mode(CliOptions *opts, CaptureTarget target, const char *screen_name) {
    if (opts->mode == MODE_CAPTURE) {
        print_usage();
        return false;
    }
    opts->mode = MODE_CAPTURE;
    opts->target = target;
    opts->screen_name = screen_name;
    return true;
}

static const char *rapid_session_dir(void) {
    const char *runtime = getenv("XDG_RUNTIME_DIR");
    char path[PATH_MAX];
    int len = runtime && *runtime
        ? snprintf(path, sizeof(path), "%s/fast-crop/state", runtime)
        : snprintf(path, sizeof(path), "/tmp/fast-crop-%lu/state", (unsigned long)getuid());
    if (len < 0 || (size_t)len >= sizeof(path)) return NULL;

    FILE *state = fopen(path, "r");
    if (!state) return NULL;

    static char line[PATH_MAX + sizeof("SESSION_DIR=")];
    const char prefix[] = "SESSION_DIR=";
    bool valid = fgets(line, sizeof(line), state) && strcmp(line, "RAPID=1\n") == 0
        && fgets(line, sizeof(line), state)
        && strncmp(line, prefix, sizeof(prefix) - 1) == 0;
    fclose(state);
    if (!valid) return NULL;

    char *dir = line + sizeof(prefix) - 1;
    dir[strcspn(dir, "\n")] = '\0';
    struct stat st;
    return stat(dir, &st) == 0 && S_ISDIR(st.st_mode) ? dir : NULL;
}

static bool parse_cli(int argc, char **argv, CliOptions *opts) {
    *opts = (CliOptions){ .mode = MODE_INTERACTIVE };

    for (int i = 1; i < argc; i++) {
        const char *arg = argv[i];
        if (strcmp(arg, "--window") == 0 || strcmp(arg, "-w") == 0) {
            if (!set_capture_mode(opts, CAPTURE_ACTIVE_WINDOW, NULL)) return false;
        } else if (strcmp(arg, "--workspace") == 0 || strcmp(arg, "-a") == 0) {
            if (!set_capture_mode(opts, CAPTURE_WORKSPACE, NULL)) return false;
        } else if (strcmp(arg, "--screen") == 0 || strcmp(arg, "-s") == 0) {
            if (i + 1 < argc && argv[i + 1][0] == '\0') {
                fprintf(stderr, "fast-crop: --screen requires a non-empty output name\n");
                return false;
            }
            if (i + 1 < argc && argv[i + 1][0] != '-') {
                if (!set_capture_mode(opts, CAPTURE_NAMED_SCREEN, argv[++i])) return false;
            } else {
                if (!set_capture_mode(opts, CAPTURE_ACTIVE_SCREEN, NULL)) return false;
            }
        } else if (strcmp(arg, "--output") == 0 || strcmp(arg, "-o") == 0) {
            if (opts->emit.output_path || i + 1 >= argc || argv[i + 1][0] == '\0') {
                print_usage();
                return false;
            }
            opts->emit.output_path = argv[++i];
        } else if (strcmp(arg, "--save-dir") == 0) {
            if (opts->emit.save_dir || i + 1 >= argc || argv[i + 1][0] == '\0') {
                print_usage();
                return false;
            }
            opts->emit.save_dir = argv[++i];
        } else if (strcmp(arg, "--print-path") == 0) {
            opts->emit.print_path = true;
        } else {
            print_usage();
            return false;
        }
    }

    if (opts->emit.output_path && opts->emit.save_dir) {
        print_usage();
        return false;
    }
    if (!opts->emit.output_path && !opts->emit.save_dir) {
        opts->emit.save_dir = rapid_session_dir();
    }
    if (opts->emit.print_path && !opts->emit.save_dir) {
        print_usage();
        return false;
    }
    return true;
}

static void free_all_monitor_images(Monitor *monitors, size_t count) {
    for (size_t i = 0; i < count; i++) {
        free_monitor_image(&monitors[i].image);
    }
}

static int run_non_interactive_mode(const CliOptions *opts) {
    MonitorImage image = {0};
    if (capture_target(opts->target, opts->screen_name, &image) != 0) {
        return EXIT_FAILURE;
    }

    int emit_failed = emit_image_png(&image, &opts->emit);
    free_monitor_image(&image);
    return emit_failed == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}

// Pipeline order guarantees zero overlay artifacts and instant unfreeze:
//   1. Discover monitor names + logical geometry from Wayland.
//   2. Snapshot every monitor via KWin BEFORE drawing any surface.
//   3. Freeze all monitors, let the user drag, then immediately destroy & flush
//      the overlay surfaces before returning so the desktop unfreezes while
//      PNG encoding and output run.
int main(int argc, char **argv) {
    CliOptions opts;
    if (!parse_cli(argc, argv, &opts)) {
        return EXIT_FAILURE;
    }
    if (opts.mode == MODE_CAPTURE) {
        return run_non_interactive_mode(&opts);
    }

    OverlaySession *overlay = NULL;
    Monitor monitors[MAX_MONITORS];
    size_t monitor_count = 0;

    if (overlay_connect_and_discover(&overlay, monitors, &monitor_count) != 0) {
        return EXIT_FAILURE;
    }

    uint32_t border_color = BORDER_FALLBACK_COLOR_ARGB;
    if (capture_all_monitors(monitors, monitor_count, &border_color) != 0) {
        overlay_disconnect(overlay);
        return EXIT_FAILURE;
    }

    LogicalRect selection = {0.0, 0.0, 0.0, 0.0};
    OverlayResult result = overlay_freeze_and_select(overlay, monitors,
                                                     monitor_count, border_color,
                                                     &selection);
    overlay_disconnect(overlay);

    if (result == OVERLAY_CANCELLED) {
        free_all_monitor_images(monitors, monitor_count);
        return EXIT_SUCCESS;
    }
    if (result != OVERLAY_CONFIRMED) {
        free_all_monitor_images(monitors, monitor_count);
        return EXIT_FAILURE;
    }

    int emit_failed = emit_selection_png(monitors, monitor_count, selection, &opts.emit);
    free_all_monitor_images(monitors, monitor_count);
    return emit_failed == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
