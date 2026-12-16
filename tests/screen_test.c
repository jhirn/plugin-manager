/* The full-screen Manager (src/screen.c) offline: a touch comes back to the pixel it was put on, for every mounting of the panel
 * and axis range, and the daemon's frames are read (and damaged ones refused). gcc -Isrc tests/screen_test.c && ./a.out TMPDIR */
#define main splash_main
#include "splash.c"
#undef main

static int bad;
#define CHECK(c, ...) do { if (!(c)) { bad++; printf("FAIL " __VA_ARGS__); printf("\n"); } } while (0)

static void touches(int bw, int bh, int rot, int max) {
    static const int pts[][2] = { {0, 0}, {1279, 0}, {0, 799}, {1279, 799}, {1178, 771}, {640, 400}, {60, 52}, {786, 499} };
    uint32_t *px = calloc((size_t)bw * bh, 4);
    canvas_t c;
    setup(&c, px, bw, bh, bw, rot);
    CHECK(c.w == 1280 && c.h == 800, "rot %d: the picture is %dx%d", rot, c.w, c.h);
    for (size_t i = 0; i < sizeof pts / sizeof *pts; i++) {
        memset(px, 0, (size_t)bw * bh * 4);
        put(&c, pts[i][0], pts[i][1], 1);
        int at = 0, x, y;
        while (at < bw * bh && !px[at]) at++;
        touch_t t = { .x1 = max, .y1 = max };   /* the finger on that spot of the panel, in the touch panel's units */
        t.rx = (int)(((at % bw) + 0.5) * (max + 1) / bw);
        t.ry = (int)(((at / bw) + 0.5) * (max + 1) / bh);
        touch_point(&t, &c, &x, &y);
        CHECK(abs(x - pts[i][0]) <= 1 && abs(y - pts[i][1]) <= 1, "rot %d max %d: %d,%d came back as %d,%d", rot, max, pts[i][0], pts[i][1], x, y);
    }
    free(px);
}

int main(int argc, char **argv) {
    touches(1280, 800, 0, 32767); touches(1280, 800, 180, 4095);
    for (int m = 2048; m <= 32768; m *= 4) { touches(800, 1280, 90, m); touches(800, 1280, 270, m); }
    /* the Key 37's mapping, measured there: tx = y * 2048/800, ty = (1280 - x) * 2048/1280 */
    canvas_t k;
    setup(&k, NULL, 800, 1280, 800, 90);
    touch_t t = { .x1 = 2048, .y1 = 2048, .rx = 52 * 2048 / 800, .ry = (1280 - 60) * 2048 / 1280 };
    int x, y;
    touch_point(&t, &k, &x, &y);
    CHECK(abs(x - 60) <= 2 && abs(y - 52) <= 2, "Key 37: MENU at 60,52 came back as %d,%d", x, y);

    char f[512];
    snprintf(f, sizeof f, "%s/frame.png", argc > 1 ? argv[1] : ".");
    uint32_t *a = calloc(1280 * 800, 4), *b = calloc(1280 * 800, 4);
    canvas_t c;
    setup(&c, a, 1280, 800, 1280, 0);
    for (int i = 0; i < 1280 * 800; i++) a[i] = (uint32_t)i * 2654435761u >> 8;
    CHECK(!write_png(f, &c) && !frame_read(f, b, 1280, 800) && !memcmp(a, b, 1280 * 800 * 4), "a frame reads back as written");
    CHECK(frame_read(f, b, 1024, 600), "a frame of another size is refused");
    CHECK(!truncate(f, 2000000) && frame_read(f, b, 1280, 800), "a cut off frame is refused");
    CHECK(!truncate(f, 30) && frame_read(f, b, 1280, 800), "a frame without data is refused");
    free(a); free(b);
    unlink(f);
    printf(bad ? "screen: %d FAILED\n" : "screen: all passed\n", bad);
    return bad != 0;
}
