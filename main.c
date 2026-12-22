#include "fast_crop.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void free_all_monitor_images(Monitor *monitors, size_t count) {
    for (size_t i = 0; i < count; i++) {
        free_monitor_image(&monitors[i].image);
    }
}

static int run_active_window_mode(void) {
    MonitorImage image = {0};
    if (capture_active_window(&image) != 0) {
        return EXIT_FAILURE;
    }

    int copy_failed = copy_image_to_clipboard(&image);
    free_monitor_image(&image);
    return copy_failed == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}

// Pipeline order guarantees zero overlay artifacts and instant unfreeze:
//   1. Discover monitor names + logical geometry from Wayland.
//   2. Snapshot every monitor via KWin BEFORE drawing any surface.
//   3. Freeze all monitors, let the user drag, then immediately destroy & flush
//      the overlay surfaces before returning so the desktop unfreezes while
//      PNG encoding and wl-copy run.
int main(int argc, char **argv) {
    if (argc == 2 && (strcmp(argv[1], "--window") == 0 || strcmp(argv[1], "-w") == 0)) {
        return run_active_window_mode();
    }
    if (argc != 1) {
        fprintf(stderr, "usage: fast-crop [--window|-w]\n");
        return EXIT_FAILURE;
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

    int copy_failed = copy_selection_to_clipboard(monitors, monitor_count, selection);
    free_all_monitor_images(monitors, monitor_count);
    return copy_failed == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
