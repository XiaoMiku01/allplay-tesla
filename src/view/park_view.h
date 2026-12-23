#pragma once
// Included by carplay_view.c after View and the ordinary presentation helpers.
// Keep the last projection frame intact, including on decoder or network failure.
static bool park_is_visible(const View *v) {
    return v->park.mode && v->park.deadline > monotonic_ms() &&
           v->mapped && !v->settings.open;
}

static void park_time(char *s, size_t n, int ms) {
    int sec = ms / 1000;
    if (sec >= 3600) snprintf(s, n, "%d:%02d:%02d", sec / 3600, sec / 60 % 60, sec % 60);
    else snprintf(s, n, "%d:%02d", sec / 60, sec % 60);
}

static void park_present(View *v) {
    const int w = v->window.w, h = content_height(v);
    const int64_t now = monotonic_ms();
    const ParkOverlay *p = &v->park;
    if (!park_is_visible(v) || w < 320 || h < 240) return;
    Visual *visual = DefaultVisual(v->d, DefaultScreen(v->d));
    cairo_surface_t *target = cairo_xlib_surface_create(v->d, v->win, visual, w, h);
    cairo_t *c = cairo_create(target);
    cairo_rectangle(c, 0, 0, w, h);
    cairo_clip(c);
    const bool image = p->mode == PARK_PLAYING || p->mode == PARK_PAUSED;
    Rect fit = fit_rect((Size){PARK_WIDTH, PARK_HEIGHT}, (Size){w, h});
    cairo_set_source_rgb(c, 0, 0, 0);
    if (!image) cairo_paint(c);
    else {
        cairo_rectangle(c, 0, 0, w, fit.y);
        cairo_rectangle(c, 0, fit.y + fit.h, w, h - fit.h - fit.y);
        cairo_rectangle(c, 0, 0, fit.x, h);
        cairo_rectangle(c, fit.x + fit.w, 0, w - fit.w - fit.x, h);
        cairo_fill(c);
        cairo_save(c);
        cairo_translate(c, fit.x, fit.y);
        cairo_scale(c, (double)fit.w / PARK_WIDTH, (double)fit.h / PARK_HEIGHT);
        cairo_surface_t *frame = cairo_xlib_surface_create(v->d, p->frame, visual, PARK_WIDTH, PARK_HEIGHT);
        cairo_set_source_surface(c, frame, 0, 0);
        cairo_pattern_set_filter(cairo_get_source(c), CAIRO_FILTER_BILINEAR);
        cairo_rectangle(c, 0, 0, PARK_WIDTH, PARK_HEIGHT);
        cairo_fill(c);
        cairo_surface_destroy(frame);
        cairo_restore(c);
    }
    if (!image) {
        cairo_set_source_rgb(c, 1, 1, 1);
        const char *hint = p->mode == PARK_LOADING ? "正在载入视频…" :
                           p->mode == PARK_READY ? "视频已暂停" : "无法播放此视频";
        carplay_label(c, hint, w/2, h/2, 32, true);
    }
    if (p->mode != PARK_PLAYING || now < p->controls_until) {
        cairo_set_source_rgba(c, 0, 0, 0, .58);
        carplay_rounded(c, w-94, 69, 120, 68, 34);
        cairo_fill(c);
        cairo_set_source_rgb(c, 1, 1, 1);
        carplay_label(c, "关闭", w-94, 69, 28, true);
        if (image || p->mode == PARK_READY) {
            const int mid = w / 2, y = h - 94;
            cairo_set_source_rgba(c, .07, .08, .10, .83);
            carplay_rounded(c, mid, y, w - 128, 134, 30);
            cairo_fill(c);
            cairo_set_source_rgb(c, 1, 1, 1);
            carplay_label(c, p->mode == PARK_PLAYING ? "暂停" : "播放", mid, y+18, 32, true);
            carplay_label(c, "−15 秒", mid-162, y+18, 25, false);
            carplay_label(c, "+15 秒", mid+162, y+18, 25, false);
            char stamp[32];
            park_time(stamp, sizeof stamp, p->position);
            carplay_label(c, stamp, 169, y+18, 24, false);
            if (p->duration) park_time(stamp, sizeof stamp, p->duration);
            else snprintf(stamp, sizeof stamp, "直播");
            carplay_label(c, stamp, w-169, y+18, 24, false);
            double x = p->duration ? (double)p->position / p->duration : 0.;
            if (x > 1.) x = 1.;
            cairo_set_line_cap(c, CAIRO_LINE_CAP_ROUND);
            cairo_set_line_width(c, 6);
            cairo_set_source_rgba(c, 1, 1, 1, .34);
            cairo_move_to(c, 110, h-126);
            cairo_line_to(c, w-110, h-126);
            cairo_stroke(c);
            cairo_set_source_rgb(c, .28, .70, 1);
            cairo_move_to(c, 110, h-126);
            cairo_line_to(c, 110 + x*(w-220), h-126);
            cairo_stroke(c);
        }
    }
    cairo_destroy(c);
    cairo_surface_destroy(target);
}

// The GUI has its own monotonic deadline. A dead receiver or blocked media
// connection cannot keep a movie frame in the CarPlay window.
static void park_hide(View *v) {
    if (!v->park.mode) return;
    v->park.mode = v->park.pressed = 0;
    v->park.deadline = 0;
    XClearWindow(v->d, v->win);
    present(v);
}

static void park_message(View *v, const long *m) {
    if (!v->park.frame || (uint32_t)m[0] != v->park.frame) return;
    const int64_t now = monotonic_ms();
    const int32_t lease = (int32_t)((uint32_t)m[1] - (uint32_t)now);
    if (!v->mapped || v->settings.open || v->swap ||
        v->area_deadline || m[2] <= PARK_HIDE || m[2] > PARK_ERROR || lease <= 0 || lease > 425) {
        park_hide(v);
        return;
    }
    if (!v->park.mode) {
        cancel_touch(v);
        v->park.pressed = 0;
        v->park.controls_until = now + 4200;
        fputs("[ParkVideo] view=shown\n", stderr);
    }
    v->park.mode = (int)m[2];
    v->park.position = m[3] >= 0 && m[3] <= INT_MAX ? (int)m[3] : 0;
    v->park.duration = m[4] >= 0 && m[4] <= INT_MAX ? (int)m[4] : 0;
    v->park.deadline = now + lease;
    park_present(v);
}

static void park_touch(View *v, int phase, int x, int y) {
    ParkOverlay *p = &v->park;
    int w = v->window.w, h = content_height(v);
    bool shown = p->mode != PARK_PLAYING || monotonic_ms() < p->controls_until;
    int hit = 0;
    if (shown && x > w-174 && y < 122) hit = PARK_CLOSE;
    else if (shown && (p->mode == PARK_PLAYING || p->mode == PARK_PAUSED || p->mode == PARK_READY)) {
        if (p->duration && x >= 110 && x <= w-110 && abs(y - (h-126)) < 32) hit = PARK_SEEK;
        else if (abs(y - (h-76)) <= 46) {
            if (abs(x - w/2) < 72) hit = PARK_TOGGLE;
            else if (abs(x - (w/2 - 162)) < 80) hit = PARK_BACK;
            else if (abs(x - (w/2 + 162)) < 80) hit = PARK_FORWARD;
        }
    }
    if (phase == DOWN) {
        p->pressed = hit;
        p->controls_until = !hit && shown ? 0 : monotonic_ms() + 4200;
        park_present(v);
    } else if (phase == UP) {
        if (hit && hit == p->pressed) {
            const int pos = hit == PARK_SEEK && w > 220 ? (x - 110)*10000/(w - 220) : 0;
            printf("parkctl %d %d\n", hit, pos);
            if (hit == PARK_CLOSE) park_hide(v);
        }
        p->pressed = 0;
    }
}

static void park_tick(View *v, int *timeout) {
    if (!v->park.atom) return;
    const int64_t now = monotonic_ms();
    bool show = v->mapped && v->ready && !v->settings.open;
    if (v->park.mode && (!show || v->park.deadline <= now || v->swap || v->area_deadline))
        park_hide(v);
    if (!show) {
        if (v->park.next) printf("parkview 0 0\n");
        v->park.next = 0;
        return;
    }
    if (now >= v->park.next) {
        if (!v->park.frame) {
            v->park.frame = XCreatePixmap(v->d, v->win, PARK_WIDTH, PARK_HEIGHT, 24);
            XSync(v->d, False);
        }
        printf("parkview %lu %lu\n", v->win, v->park.frame);
        v->park.next = now + 400;
    }
    int64_t remaining = v->park.next - now;
    if (v->park.mode && v->park.deadline - now < remaining) remaining = v->park.deadline - now;
    if (*timeout < 0 || *timeout > remaining) *timeout = remaining > 0 ? (int)remaining : 0;
}
