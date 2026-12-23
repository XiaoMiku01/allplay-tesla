// Sample only the test surface's redirected pixmap. Events go directly to this
// window via the existing client-message protocol, never to the X pointer.
#define _POSIX_C_SOURCE 200809L
#include "layout_protocol.h"
#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/extensions/Xcomposite.h>
#include <png.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static void pause_ms(long ms) {
    struct timespec delay = {ms / 1000, ms % 1000 * 1000000};
    nanosleep(&delay, NULL);
}

static bool check_offscreen(Display *d, Window w, const XWindowAttributes *a) {
    Window focus, child;
    int revert, x, y;
    XClassHint cls = {0};
    XWMHints *hints = XGetWMHints(d, w);
    bool valid = XGetClassHint(d, w, &cls) && cls.res_name && cls.res_class &&
                 !strcmp(cls.res_name, "AllPlayView") && !strcmp(cls.res_class, "AllPlayView") &&
                 hints && (hints->flags & InputHint) && !hints->input &&
                 XGetInputFocus(d, &focus, &revert) && focus != w &&
                 XTranslateCoordinates(d, w, a->root, 0, 0, &x, &y, &child) &&
                 (x >= WidthOfScreen(a->screen) || y >= HeightOfScreen(a->screen) ||
                  x + a->width <= 0 || y + a->height <= 0);
    if (cls.res_name) XFree(cls.res_name);
    if (cls.res_class) XFree(cls.res_class);
    if (hints) XFree(hints);
    if (!valid) fputs("Expected an offscreen AllPlayView with no keyboard focus\n", stderr);
    return valid;
}

static bool has_window_controls(Display *d, Window root) {
    Atom layout = XInternAtom(d, ALLPLAY_LAYOUT_ATOM, True);
    if (layout == None) return false;
    Atom type;
    int format;
    unsigned long count, extra;
    unsigned char *data = NULL;
    bool enabled = XGetWindowProperty(d, root, layout, 0, 3, False, XA_CARDINAL,
                                      &type, &format, &count, &extra, &data) == Success &&
                   type == XA_CARDINAL && format == 32 && count == 3 && !extra && data &&
                   (((unsigned long *)data)[2] & ALLPLAY_CONTROLS);
    if (data) XFree(data);
    return enabled;
}

// Measure the actual test pattern against its solid background, independently
// of the viewer's crop and touch transforms.
static bool check_video_bounds(XImage *image, bool filled, int visible_height, bool controls) {
    const unsigned long background = filled ? 0x101823 : (XGetPixel(image, 0, 0) & 0xffffffUL);
    // The narrow loopback surface fills the window. Its left toolbar is
    // centered on the same normalized point for the 940 and 1020 row views.
    const int rail_x = (58 * visible_height + 540) / 1080 - 40;
    const int rail_h = controls ? 176 : 88;
    const int rail_y = (840 * visible_height + 540) / 1080 - rail_h / 2;
    int left = image->width, top = image->height, right = -1, bottom = -1;
    for (int y = 0; y < image->height; ++y) {
        for (int x = 0; x < image->width; ++x) {
            if (!filled && x >= rail_x && x < rail_x + 80 &&
                y >= rail_y && y < rail_y + rail_h) continue;
            // A cleared X11 margin is black, independent of the receiver's
            // own waiting-page background. Neither is full-height video.
            const unsigned long pixel = XGetPixel(image, x, y) & 0xffffffUL;
            if (y >= visible_height) {
                if (pixel != 0) {
                    fprintf(stderr, "Unexpected pixel in reserved system bar at %d,%d\n", x, y);
                    return false;
                }
                continue;
            }
            if (pixel == background || (filled && pixel == 0)) continue;
            if (x < left) left = x;
            if (x > right) right = x;
            if (y < top) top = y;
            if (y > bottom) bottom = y;
        }
    }
    int width = right - left + 1, height = bottom - top + 1;
    printf("AllPlayView video_rect=%dx%d+%d+%d\n", width, height, left, top);
    if (filled) return left == 0 && top == 0 && width == image->width && height == visible_height;
    return left == 136 && top == (image->height - 576) / 2 && width == 1024 && height == 576;
}

int main(int argc, char **argv) {
    // --qtcar-native XID without a PNG path only checks the live window.
    bool native = argc > 1 && !strcmp(argv[1], "--qtcar-native");
    if (native) { ++argv; --argc; }
    bool filled = native && argc > 1 && !strcmp(argv[1], "--filled");
    if (filled) { ++argv; --argc; }
    bool sample_only = native && argc == 4 && !strcmp(argv[1], "--sample-only");
    if (sample_only) { ++argv; --argc; }
    if (argc != 3 && !(native && argc == 2)) return 2;
    const char *expected = native ? "AllPlayView" : "AllPlayLab";
    Display *d = XOpenDisplay(NULL);
    char *end;
    Window w = strtoul(argv[1], &end, 10);
    char *name = NULL;
    XWindowAttributes a;
    if (!d || !w || *end || !XFetchName(d, w, &name) || strcmp(name, expected) ||
        !XGetWindowAttributes(d, w, &a) || a.map_state != IsViewable) {
        fprintf(stderr, "Expected mapped %s window\n", expected);
        return 2;
    }
    XFree(name);
    const bool narrow = a.width == 1180 && (a.height == 1020 || (native && a.height == 940));
    const bool wide = filled && a.width == 1920 && a.height == 1180;
    if (!narrow && !wide) {
        fprintf(stderr, "Unexpected %s window geometry %dx%d\n", expected, a.width, a.height);
        return 2;
    }
    // In Park the lower 100 rows of the window sit below QtCar's system bar.
    const int visible_height = wide ? 1080 : a.height;
    printf("%s mapped %dx%d at %d,%d\n", expected, a.width, a.height, a.x, a.y);
    if (native) {
        if (!check_offscreen(d, w, &a)) return 8;
        puts("PASS AllPlayView WM_NAME, WM_CLASS, offscreen and no keyboard focus");
        if (argc == 2) { XCloseDisplay(d); return 0; }
    }
    XCompositeRedirectWindow(d, w, CompositeRedirectAutomatic);
    XSync(d, False);
    Pixmap pix = XCompositeNameWindowPixmap(d, w);
    XClearArea(d, w, 0, 0, 0, 0, True);
    XSync(d, False);

    const int center = visible_height / 2;
    const int sample_width = wide ? a.width : 960;
    unsigned changes = 0, frames = 0, last = 0;
    // Sample a strip inside the current visible video test pattern.
    for (int i = 0; i < 90; ++i) {
        XImage *im = XGetImage(d, pix, wide ? 0 : 160, center + 170, sample_width, 1,
                               AllPlanes, ZPixmap);
        if (!im) return 3;
        unsigned hash = 0, transitions = 0;
        unsigned long prev = 0;
        for (int x = 0; x < sample_width; ++x) {
            unsigned long pixel = XGetPixel(im, x, 0);
            if (x && pixel != prev) transitions++;
            hash = hash * 31 + (unsigned)pixel;
            prev = pixel;
        }
        XDestroyImage(im);
        if (transitions > 15) {
            if (frames && hash != last) changes++;
            last = hash;
            frames++;
        }
        if (changes >= 8) break;
        pause_ms(40);
    }
    printf("nonuniform_samples=%u changed_samples=%u\n", frames, changes);
    if (!changes) return 4;
    XImage *snapshot = XGetImage(d, pix, 0, 0, a.width, a.height, AllPlanes, ZPixmap);
    if (!snapshot || snapshot->bits_per_pixel != 32 || snapshot->byte_order != LSBFirst)
        return 7;
    const bool controls = native && !filled && has_window_controls(d, a.root);
    if (native && !check_video_bounds(snapshot, filled, visible_height, controls)) {
        XDestroyImage(snapshot);
        return 9;
    }
    // Firmware Cairo omits its PNG writer. Drop the unused XRGB byte and
    // write the test window's pixels directly through libpng.
    png_image png = {.version = PNG_IMAGE_VERSION, .width = a.width, .height = a.height,
                     .format = PNG_FORMAT_BGR};
    unsigned char *bgr = (unsigned char *)snapshot->data;
    for (int y = 0; y < a.height; y++) {
        unsigned char *row = bgr + y * snapshot->bytes_per_line;
        for (int x = 0; x < a.width; x++)
            memmove(row + 3*x, row + 4*x, 3);
    }
    int saved = png_image_write_to_file(&png, argv[2], 0, bgr, snapshot->bytes_per_line, NULL);
    png_image_free(&png);
    XDestroyImage(snapshot);
    if (!saved) return 7;
    const int inset[][2] = {{648,center-330}, {264,center-216}, {1032,center-216},
                            {648,center}, {264,center+216}, {1032,center+216}};
    const int full[][2] = {{0,0}, {a.width-1,0}, {a.width/2,center},
                           {0,visible_height-1}, {a.width-1,visible_height-1}};
    const int (*points)[2] = filled ? full : inset;
    const size_t count = (filled ? sizeof full : sizeof inset) / sizeof points[0];
    Atom touch = XInternAtom(d, "_CARPLAY_VIEW_TOUCH", False);
    for (unsigned i = 0; !sample_only && i < count; i++) {
        for (int phase = 1; phase <= 3; phase += 2) {
            XEvent ev = {.xclient = {.type = ClientMessage, .window = w,
                .message_type = touch, .format = 32,
                .data.l = {phase, points[i][0], points[i][1], a.width, a.height}}};
            if (!XSendEvent(d, w, False, 0, &ev)) return 5;
            XFlush(d);
            pause_ms(55);
        }
    }
    XFreePixmap(d, pix);
    XCompositeUnredirectWindow(d, w, CompositeRedirectAutomatic);
    XSync(d, False);
    pause_ms(200);
    Window child;
    int x, y;
    if (!XTranslateCoordinates(d, w, DefaultRootWindow(d), 0, 0, &x, &y, &child)) return 6;
    printf("%s root_position=%d,%d\n", expected, x, y);
    if (native && !check_offscreen(d, w, &a)) return 8;
    XCloseDisplay(d);
    return 0;
}
