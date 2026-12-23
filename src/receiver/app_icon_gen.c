// Build tool: scale a PNG to APP_ICON_SIZE and write it as a C array. The
// receiver then draws plain pixels and needs no PNG file on the vehicle.
#include "app_icon.h"

#include <cairo.h>
#include <stdio.h>

int main(int argc, char **argv) {
    if (argc != 3) {
        fprintf(stderr, "Usage: %s input.png output.c\n", argv[0]);
        return 2;
    }
    cairo_surface_t *png = cairo_image_surface_create_from_png(argv[1]);
    cairo_surface_t *icon = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, APP_ICON_SIZE, APP_ICON_SIZE);
    cairo_t *c = cairo_create(icon);
    cairo_scale(c, (double)APP_ICON_SIZE / cairo_image_surface_get_width(png),
                (double)APP_ICON_SIZE / cairo_image_surface_get_height(png));
    cairo_set_source_surface(c, png, 0, 0);
    cairo_pattern_set_filter(cairo_get_source(c), CAIRO_FILTER_BEST);
    cairo_paint(c);
    cairo_surface_flush(icon);
    if (cairo_surface_status(png) || cairo_status(c)) {
        fprintf(stderr, "%s: %s\n", argv[1], cairo_status_to_string(
            cairo_surface_status(png) ? cairo_surface_status(png) : cairo_status(c)));
        return 1;
    }
    FILE *out = fopen(argv[2], "w");
    if (!out) {
        perror(argv[2]);
        return 1;
    }
    fputs("#include \"app_icon.h\"\nconst uint32_t app_icon[APP_ICON_SIZE * APP_ICON_SIZE] = {\n", out);
    const unsigned char *data = cairo_image_surface_get_data(icon);
    const int stride = cairo_image_surface_get_stride(icon);
    for (int y = 0; y < APP_ICON_SIZE; y++) {
        const uint32_t *row = (const uint32_t *)(data + (size_t)y * stride);
        for (int x = 0; x < APP_ICON_SIZE; x++) fprintf(out, "0x%08x,", row[x]);
        fputc('\n', out);
    }
    fputs("};\n", out);
    const int failed = ferror(out);
    if (fclose(out) || failed) {
        perror(argv[2]);
        return 1;
    }
    cairo_destroy(c);
    cairo_surface_destroy(icon);
    cairo_surface_destroy(png);
    return 0;
}
