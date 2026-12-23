// Native test source for carplay-view. No phone or receiver required.
// cc -std=c11 -O2 carplay_demo.c $(pkg-config --cflags --libs cairo) -lm -o carplay-demo
#define _POSIX_C_SOURCE 200809L
#define CARPLAY_CONTROLS_CAIRO 1
#include "carplay_controls.h"
#include <errno.h>
#include <math.h>
#include <poll.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

enum { MIN_W = CARPLAY_NARROW, MAX_W = CARPLAY_WIDE, H = CARPLAY_HEIGHT, WIDE_H = CARPLAY_WIDE_HEIGHT };
enum { TARGETS = 5, START = TARGETS, BACK, RESET, NONE };
static const double tau = 6.283185307179586;
static const int target_y[TARGETS] = {310, 310, 520, 730, 730};
typedef struct {
    bool input, layout, locked, testing, pressed;
    int width, viewport_width, x, y, held;
    unsigned hits;
    double release;
} State;

// The width tag determines the entire frame size. Only the expanded view
// extends underneath QtCar's temporary bottom bar.
static int frame_height(int width) {
    return width == MAX_W ? WIDE_H : H;
}

static double now(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

static int target_x(int width, int i) {
    if (i == 2) return width / 2;
    return i == 0 || i == 3 ? 230 : width - 230;
}

static int hit(const State *s, int x, int y) {
    int w = s->width;
    y -= carplay_content_offset(w);
    if (!s->testing) return x >= w/2 - 210 && x < w/2 + 210 && y >= 808 && y < 904 ? START : NONE;
    if (x >= 56 && x < 236 && y >= 46 && y < 124) return BACK;
    if (x >= w - 362 && x < w - 108 && y >= 886 && y < 974) return RESET;
    for (int i = 0; i < TARGETS; i++) {
        int dx = x - target_x(w, i), dy = y - target_y[i];
        if (dx * dx + dy * dy <= 80 * 80) return i;
    }
    return NONE;
}

static void handle_event(State *s, const char *line) {
    char event[9], extra;
    int x, y;
    if (sscanf(line, "%8s %4d %4d %c", event, &x, &y, &extra) != 3) return;
    // The host owns drag and lock gestures. Keep completed targets across resizes.
    if (s->layout && !strcmp(event, "layout")) {
        if (x >= MIN_W && x <= MAX_W && (y == 0 || y == 1) &&
            (s->width != x || s->locked != y)) {
            if (s->width != x) s->viewport_width = 0;
            s->width = x;
            s->locked = y;
            s->pressed = false;
            s->x = -1;
        }
        return;
    }
    if (s->layout && !strcmp(event, "viewport")) {
        if (s->width == MAX_W && (x == MAX_W || x == 1816))
            s->viewport_width = y == 1040 ? x : 0;
        return;
    }
    if (!strcmp(event, "cancel")) {
        s->pressed = false;
        s->release = 0;
        return;
    }
    if (x < 0 || y < 0 || x >= s->width || y >= frame_height(s->width)) return;
    int id = hit(s, x, y);
    if (!strcmp(event, "down")) {
        s->held = id;
        s->pressed = true;
    } else if (!s->pressed) {
        return;
    } else if (!strcmp(event, "up")) {
        s->pressed = false;
        s->release = now();
        if (id == s->held) {
            if (id == START || id == BACK || id == RESET) {
                s->testing = id != BACK;
                s->hits = 0;
                s->x = -1;
                return;
            }
            if (id < TARGETS) s->hits |= 1u << id;
        }
    } else if (strcmp(event, "move")) {
        return;
    }
    s->x = x;
    s->y = y;
}

// Keep partial lines across reads. Never block the animation waiting for a newline.
static int read_events(State *s) {
    static char line[64];
    static size_t used;
    struct pollfd fd = {STDIN_FILENO, POLLIN, 0};
    int ready = poll(&fd, 1, 100);
    if (!ready || (ready < 0 && errno == EINTR)) return 1;
    if (ready < 0) return -1;
    char buf[2048];
    ssize_t n = read(fd.fd, buf, sizeof buf);
    if (n < 0 && (errno == EAGAIN || errno == EINTR)) return 1;
    if (n <= 0) return (int)n;
    for (ssize_t i = 0; i < n; i++) {
        if (buf[i] == '\n') {
            if (used < sizeof line) {
                line[used] = 0;
                handle_event(s, line);
            }
            used = 0;
        } else if (used < sizeof line) {
            line[used++] = buf[i];
        }
    }
    return 1;
}

static void button(cairo_t *c, const State *s, int id, int x, int y, int w, int h,
                   const char *text) {
    bool active = s->pressed && s->held == id && hit(s, s->x, s->y) == id;
    carplay_rounded(c, x, y, w, h, h/2);
    if (id == START) {
        cairo_set_source_rgb(c, .32, active ? .72 : .92, .85);
        cairo_fill(c);
        cairo_set_source_rgb(c, .03, .13, .19);
    } else {
        cairo_set_source_rgba(c, .45, .77, 1, active ? .4 : .11);
        cairo_fill_preserve(c);
        cairo_set_line_width(c, 1.5);
        cairo_set_source_rgba(c, .56, .82, 1, .30);
        cairo_stroke(c);
        cairo_set_source_rgb(c, .88, .96, 1);
    }
    carplay_label(c, text, x, y, id == START ? 34 : 30, true);
}

static void welcome(cairo_t *c, const State *s, double t) {
    const double x = s->width / 2, y = s->input ? 333 : 390;
    for (int i = 0; i < 4; i++) {
        double p = fmod(t / 4 + i * .25, 1);
        cairo_set_source_rgba(c, .24, .78, 1, .55 * (1 - p));
        cairo_set_line_width(c, 2);
        cairo_arc(c, x, y, 115 + 160 * p, 0, tau);
        cairo_stroke(c);
    }
    cairo_set_line_width(c, 8);
    cairo_set_source_rgb(c, .85, .97, 1);
    carplay_rounded(c, x, y, 86, 154, 15);
    cairo_stroke(c);
    cairo_move_to(c, x - 12, y - 60);
    cairo_line_to(c, x + 12, y - 60);
    cairo_stroke(c);
    cairo_set_source_rgb(c, .23, .90, .79);
    cairo_arc(c, x, y + 54, 5, 0, tau);
    cairo_fill(c);
    cairo_set_source_rgb(c, .97, .99, 1);
    carplay_label(c, "CarPlay", x, y + 315, 76, true);
    cairo_set_source_rgb(c, .72, .81, .90);
    carplay_label(c, "未连接 iPhone", x, y + 394, 32, false);
    if (s->input) button(c, s, START, x, 856, 420, 96, "开始触控测试");
    cairo_set_source_rgb(c, .49, .68, .79);
    char footer[128];
    const char *hint = s->locked ? "已记住宽度，影像关闭后自动恢复" : "拖动或点按左侧手柄调整宽度";
    if (s->viewport_width)
        snprintf(footer, sizeof footer, "%s     /     QEMU   %d × 1040", hint, s->viewport_width);
    else
        snprintf(footer, sizeof footer, "%s     /     %d × %d", s->layout ? hint : "原生显示测试",
                 s->width, frame_height(s->width));
    carplay_label(c, footer, x, 966, 24, false);
}

static void test_page(cairo_t *c, const State *s, double t) {
    char text[64];
    button(c, s, BACK, 146, 85, 180, 78, "返回");
    cairo_set_source_rgb(c, .96, .99, 1);
    carplay_label(c, "触控测试", s->width/2, 85, 42, true);
    int count = 0;
    for (int i = 0; i < TARGETS; i++) {
        int x = target_x(s->width, i), y = target_y[i];
        bool done = s->hits & (1u << i);
        count += done;
        double pulse = .5 + .5 * sin(t * 3 + i * .4);
        cairo_set_line_width(c, 3);
        cairo_set_source_rgba(c, .28, .84, 1, done ? .18 : .32 - .23 * pulse);
        cairo_arc(c, x, y, done ? 68 : 64 + pulse * 15, 0, tau);
        cairo_stroke(c);
        cairo_arc(c, x, y, 49, 0, tau);
        if (done) {
            cairo_set_source_rgb(c, .29, .91, .79);
            cairo_fill(c);
            cairo_set_source_rgb(c, .03, .15, .2);
            cairo_set_line_width(c, 8);
            cairo_move_to(c, x - 19, y);
            cairo_line_to(c, x - 5, y + 14);
            cairo_line_to(c, x + 21, y - 15);
            cairo_stroke(c);
        } else {
            cairo_set_source_rgba(c, .21, .65, 1, .18);
            cairo_fill_preserve(c);
            cairo_set_source_rgb(c, .36, .85, 1);
            cairo_stroke(c);
            cairo_arc(c, x, y, 14, 0, tau);
            cairo_fill(c);
        }
    }
    snprintf(text, sizeof text, "%d  /  %d", count, TARGETS);
    cairo_set_source_rgb(c, .37, .94, .84);
    carplay_label(c, text, s->width - (s->layout ? 336 : 140), 85, 34, true);
    if (count != TARGETS) cairo_set_source_rgb(c, .72, .81, .90);
    carplay_label(c, count == TARGETS ? "五个触点均已响应" : "轻触五个圆点，拖动可查看坐标",
          s->width/2, 178, 29, false);
    cairo_set_source_rgba(c, .6, .83, 1, .16);
    cairo_rectangle(c, 100, 850, s->width - 200, 1);
    cairo_fill(c);
    cairo_set_source_rgb(c, .85, .95, 1);
    if (s->x >= 0) snprintf(text, sizeof text, "X   %d       Y   %d", s->x, s->y);
    else snprintf(text, sizeof text, "X   —       Y   —");
    carplay_label(c, text, 330, 930, 34, true);
    button(c, s, RESET, s->width - 235, 930, 254, 88, "重新测试");
}

static void draw(cairo_t *c, const State *s) {
    double t = now();
    int offset = carplay_content_offset(s->width);
    double y = offset + (s->testing ? 500 : s->input ? 333 : 390);
    cairo_pattern_t *bg = cairo_pattern_create_radial(s->width/2, y, 0, s->width/2, y, 740);
    cairo_pattern_add_color_stop_rgb(bg, 0, .084, .235, .345);
    cairo_pattern_add_color_stop_rgb(bg, .6, .040, .094, .160);
    cairo_pattern_add_color_stop_rgb(bg, 1, .028, .051, .091);
    cairo_set_source(c, bg);
    cairo_paint(c);
    cairo_pattern_destroy(bg);
    // Translate rather than scale so circles and text keep their native shape.
    cairo_save(c);
    cairo_rectangle(c, 0, 0, s->width, carplay_content_height(s->width));
    cairo_clip(c);
    cairo_translate(c, 0, offset);
    if (s->testing) test_page(c, s, t);
    else welcome(c, s, t);
    cairo_translate(c, 0, -offset);
    if (s->layout) carplay_draw_controls(c, s->width, s->locked);
    double p = s->pressed ? 0 : (t - s->release) / .6;
    if (s->x >= 0 && p < 1) {
        cairo_set_source_rgba(c, 1, 1, 1, .25 * (1 - p));
        cairo_arc(c, s->x, s->y, 38 + p * 42, 0, tau);
        cairo_fill_preserve(c);
        cairo_set_source_rgba(c, 1, 1, 1, .9 * (1 - p));
        cairo_set_line_width(c, 4);
        cairo_stroke(c);
    }
    cairo_restore(c);
}

int main(int argc, char **argv) {
    State state = {.width = MIN_W, .x = -1};
    int i = 1;
    for (; i < argc; i++) {
        if (!strcmp(argv[i], "--input") && !state.input) state.input = true;
        else if (!strcmp(argv[i], "--layout") && !state.layout) state.layout = true;
        else break;
    }
    if (i < argc || (state.layout && !state.input)) {
        fprintf(stderr, "Usage: %s [--input [--layout]]\n", argv[0]);
        return argc == 2 && !strcmp(argv[1], "--help") ? 0 : 2;
    }
    uint32_t *data = malloc((state.layout ? MAX_W * WIDE_H : MIN_W * H) * sizeof *data);
    if (!data) { perror("demo frame"); return 1; }
    cairo_surface_t *surface = NULL;
    cairo_t *c = NULL;
    int status = 1;
    for (;;) {
        int w = state.width, h = frame_height(w);
        if (!surface || cairo_image_surface_get_width(surface) != w) {
            if (c) cairo_destroy(c);
            if (surface) cairo_surface_destroy(surface);
            surface = cairo_image_surface_create_for_data((unsigned char *)data,
                                                          CAIRO_FORMAT_RGB24, w, h, 4*w);
            c = cairo_create(surface);
            cairo_set_line_cap(c, CAIRO_LINE_CAP_ROUND);
            cairo_set_line_join(c, CAIRO_LINE_JOIN_ROUND);
        }
        // Send the first frame before waiting for the viewer's touch events.
        draw(c, &state);
        if (cairo_status(c) != CAIRO_STATUS_SUCCESS) {
            fprintf(stderr, "%s\n", cairo_status_to_string(cairo_status(c)));
            break;
        }
        cairo_surface_flush(surface);
        for (int i = 0; i < w * h; i++) data[i] &= 0x00ffffff;
        cairo_surface_mark_dirty(surface);
        if (state.layout) {
            // A pending resize never changes the size of a frame already in flight.
            unsigned char header[4] = {(unsigned char)w, (unsigned char)(w >> 8), 0, 0};
            if (fwrite(header, sizeof header, 1, stdout) != 1) break;
        }
        if (fwrite(data, w * h * 4, 1, stdout) != 1 || fflush(stdout)) break;
        if (state.input) {
            int rc = read_events(&state);
            if (rc < 0) perror("touch input");
            if (rc <= 0) { status = rc < 0; break; }
        } else {
            nanosleep(&(struct timespec){0, 100000000}, NULL);
        }
    }
    cairo_destroy(c);
    cairo_surface_destroy(surface);
    free(data);
    return status;
}
