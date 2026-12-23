// Passive AllPlay display check. Read only narrow strips of the existing
// source pixmap and the right application area. No input, redirection,
// window changes or stored screenshots.
#define _POSIX_C_SOURCE 200809L
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/extensions/Xcomposite.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#ifdef HAVE_XDAMAGE
#include <X11/extensions/damagewire.h>
// Some build environments ship the protocol and library without Xdamage.h.
extern Bool XDamageQueryExtension(Display *, int *, int *);
extern Status XDamageQueryVersion(Display *, int *, int *);
extern XID XDamageCreate(Display *, Drawable, int);
extern void XDamageDestroy(Display *, XID);
#endif

static int xerror;
static int on_error(Display *d, XErrorEvent *e) {
    (void)d;
    xerror = e->error_code;
    return 0;
}

typedef struct {
    uint32_t previous;
    int samples, textured, changes;
} Stats;

static int sample(Display *d, Drawable image, int x, int y, Stats *stats) {
    uint32_t hash = 0;
    int edges = 0, bright = 0;
    const int rows[] = {330, 428, 524, 638};
    for (unsigned j = 0; j < sizeof rows / sizeof *rows; ++j) {
        XImage *line = XGetImage(d, image, x+160, y+rows[j], 960, 1, AllPlanes, ZPixmap);
        if (!line) return 0;
        unsigned last = 0;
        for (int i = 0; i < 960; ++i) {
            unsigned rgb = XGetPixel(line, i, 0) & 0xffffff;
            if (i && rgb != last) ++edges;
            if ((rgb >> 16) > 70 || ((rgb >> 8) & 255) > 70 || (rgb & 255) > 70) ++bright;
            hash = hash * 31 + rgb;
            last = rgb;
        }
        XDestroyImage(line);
    }
    if (stats->samples && stats->previous != hash) ++stats->changes;
    stats->previous = hash;
    ++stats->samples;
    if (edges >= 16 && bright > 20) ++stats->textured;
    printf(" edges=%d bright=%d", edges, bright);
    return 1;
}

int main(int argc, char **argv) {
    if (argc != 2 || geteuid() == 0) return 2;
    char *end;
    Window source = strtoul(argv[1], &end, 0);
    if (!source || *end) return 2;
    Display *d = XOpenDisplay(NULL);
    if (!d || DefaultScreen(d) != 0 || DisplayWidth(d,0)!=1920 || DisplayHeight(d,0)!=1200)
        return 2;
    XSetErrorHandler(on_error);
    XWindowAttributes a;
    char *name = NULL;
    if (!XFetchName(d, source, &name) || strcmp(name,"AllPlayView") ||
        !XGetWindowAttributes(d,source,&a) || a.root != DefaultRootWindow(d) ||
        a.width != 1180 || (a.height != 1020 && a.height != 940) || a.map_state != IsViewable ||
        !(a.y + a.height <= 0 || a.x >= 1920)) return 3;
    XFree(name);
    int ev, err;
    if (!XCompositeQueryExtension(d,&ev,&err)) return 3;
    Pixmap pix = XCompositeNameWindowPixmap(d,source);
    XSync(d,False);
    if (!pix || xerror) {
        fprintf(stderr,"No readable redirected AllPlayView pixmap, X error=%d\n", xerror);
        return 4;
    }
#ifdef HAVE_XDAMAGE
    int base, major, minor;
    if (!XDamageQueryExtension(d,&base,&err) || !XDamageQueryVersion(d,&major,&minor))
        return 10;
    // Own observation only. Raw rectangle events need no acknowledgement.
    XID damage = XDamageCreate(d,source,XDamageReportRawRectangles);
    XSync(d,False);
    if (!damage || xerror) return 10;
    XEvent event;
    while (XCheckTypedEvent(d,base+XDamageNotify,&event)) {}
    unsigned notifications = 0, intervals = 0;
#endif
    Stats src = {0}, screen = {0};
    const struct timespec tick = {0,125000000};
    setvbuf(stdout,NULL,_IOLBF,0);
    for (int i=0;i<48;++i) {
        printf("sample=%02d source", i);
        if (!sample(d,pix,0,0,&src)) return 5;
        printf(" right");
        if (!sample(d,a.root,740,1100-a.height,&screen)) return 6;
#ifdef HAVE_XDAMAGE
        unsigned count = 0;
        while (XCheckTypedEvent(d,base+XDamageNotify,&event)) ++count;
        printf(" damage=%u",count);
        notifications += count;
        intervals += count != 0;
#endif
        putchar('\n');
        nanosleep(&tick,NULL);
    }
    printf("source samples=%d textured=%d changed=%d\n",src.samples,src.textured,src.changes);
    printf("right samples=%d textured=%d changed=%d\n",screen.samples,screen.textured,screen.changes);
#ifdef HAVE_XDAMAGE
    printf("XDamage %d.%d notifications=%u intervals=%u\n",major,minor,notifications,intervals);
    XDamageDestroy(d,damage);
#endif
    XFreePixmap(d,pix);
    XCloseDisplay(d);
    if (xerror) return 7;
    if (!src.textured || src.changes < 2) return 8;
    if (!screen.textured || screen.changes < 2) return 9;
    return 0;
}
