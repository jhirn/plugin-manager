/* screen.c: the Manager full screen while MPC is stopped (part of splash.c: openmpc-pm-splash --page [DIR]).
 *
 * From MPC OS 3.11 a "launcher" adds a tile to MENU that runs a script, but gives it no screen: MPC owns the display while it
 * runs. So the Plugin Manager app's tile stops MPC (modeslot/app/pm-screen.sh) and runs this. It does what the mode slot's shim does inside MPC on
 * 3.10.1, with the same protocol: it shows the frame.png the Manager's daemon draws (src/page.c) and sends the touches to its
 * input.sock, in DIR (/run/openmpc-page). On top it draws one thing, the EXIT button, at the free end of the tab bar.
 *
 * Touch: the panel reports positions in its own frame, the one it is scanned out in, so they go through the picture's rotation
 * backwards (measured on a Key 37).
 * It ends on EXIT, when told to (APPLY stops its unit and shows the update screen), and at once when MPC runs, which needs the display. */
#include <linux/input.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>

#define SCR_W 1280
#define SCR_H 800
#define BACK_X 1092
#define BACK_Y 748
#define BACK_W 172
#define BACK_H 46

#define EVBIT(a, b) ((a)[(b) / (8 * sizeof(long))] >> ((b) % (8 * sizeof(long))) & 1)
#define EVLONGS(n) ((n) / (8 * sizeof(long)) + 1)

typedef struct { int fd, x0, x1, y0, y1, rx, ry, down, was, slot; } touch_t;

/* The touchscreen: the first multitouch device, a real one before a virtual one (an addin's, or the emulator's). */
static int touch_find(touch_t *t) {
    int best = 0;
    memset(t, 0, sizeof *t);
    t->fd = -1;
    for (int i = 0; i < 32; i++) {
        char p[64];
        unsigned long abs[EVLONGS(ABS_MAX)] = {0};
        struct input_id id = {0};
        struct input_absinfo ax, ay;
        snprintf(p, sizeof p, "/dev/input/event%d", i);
        int f = open(p, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (f < 0) continue;
        int score = 0;
        if (ioctl(f, EVIOCGBIT(EV_ABS, sizeof abs), abs) >= 0 && EVBIT(abs, ABS_MT_POSITION_X) && EVBIT(abs, ABS_MT_POSITION_Y)
            && !ioctl(f, EVIOCGABS(ABS_MT_POSITION_X), &ax) && !ioctl(f, EVIOCGABS(ABS_MT_POSITION_Y), &ay)
            && ax.maximum > ax.minimum && ay.maximum > ay.minimum)
            score = !ioctl(f, EVIOCGID, &id) && id.bustype == BUS_VIRTUAL ? 1 : 2;
        if (score <= best) { close(f); continue; }
        if (t->fd >= 0) close(t->fd);
        best = score;
        t->fd = f; t->x0 = ax.minimum; t->x1 = ax.maximum; t->y0 = ay.minimum; t->y1 = ay.maximum;
        fprintf(stderr, "screen: touch from %s (%d..%d, %d..%d)\n", p, t->x0, t->x1, t->y0, t->y1);
    }
    return t->fd < 0 ? -1 : 0;
}

/* A panel position as a point of the picture: put() backwards. */
static void touch_point(const touch_t *t, const canvas_t *c, int *x, int *y) {
    int bx = (int)((long long)(t->rx - t->x0) * c->bw / (t->x1 - t->x0 + 1));
    int by = (int)((long long)(t->ry - t->y0) * c->bh / (t->y1 - t->y0 + 1));
    if (bx < 0) bx = 0;
    if (by < 0) by = 0;
    if (bx >= c->bw) bx = c->bw - 1;
    if (by >= c->bh) by = c->bh - 1;
    switch (c->rot) {
    case 90:  *x = c->bh - 1 - by; *y = bx;             break;
    case 270: *x = by;             *y = c->bw - 1 - bx; break;
    case 180: *x = c->bw - 1 - bx; *y = c->bh - 1 - by; break;
    default:  *x = bx;             *y = by;             break;
    }
}

static uint32_t rd32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }

/* The daemon's frame (page.c page_write_png: 8-bit RGB, one IDAT of stored blocks, no filters) into px. Anything else is refused. */
static int frame_read(const char *path, uint32_t *px, int w, int h) {
    size_t row = 1 + (size_t)w * 3, raw = row * (size_t)h, max = raw + raw / 65535 * 5 + 1024, n = 0;
    uint8_t *b = malloc(max), *out = NULL;
    int fd = open(path, O_RDONLY | O_CLOEXEC), ret = -1;
    if (fd < 0 || !b) goto done;
    for (ssize_t r; n < max && (r = read(fd, b + n, max - n)) > 0;) n += (size_t)r;
    if (n < 57 || memcmp(b, "\x89PNG\r\n\x1a\n", 8) || rd32(b + 16) != (uint32_t)w || rd32(b + 20) != (uint32_t)h || b[24] != 8 || b[25] != 2) goto done;
    size_t zn = rd32(b + 33), o = 43, got = 0;   /* 33: the IDAT's length; 41: its data, a 2-byte zlib header first */
    if (memcmp(b + 37, "IDAT", 4) || zn > n - 41 || !(out = malloc(raw))) goto done;
    for (int last = 0; !last;) {
        if (o + 5 > 41 + zn || b[o] > 1) goto done;
        size_t k = b[o + 1] | (size_t)b[o + 2] << 8;
        last = b[o];
        o += 5;
        if (o + k > 41 + zn || got + k > raw) goto done;
        memcpy(out + got, b + o, k);
        got += k; o += k;
    }
    if (got != raw) goto done;
    for (int y = 0; y < h; y++) {
        const uint8_t *s = out + (size_t)y * row;
        if (*s++) goto done;
        for (int x = 0; x < w; x++, s += 3) px[y * w + x] = (uint32_t)s[0] << 16 | (uint32_t)s[1] << 8 | s[2];
    }
    ret = 0;
done:
    if (fd >= 0) close(fd);
    free(b); free(out);
    return ret;
}

static void back_button(canvas_t *c, int pressed) {
    uint32_t bg = pressed ? ACCENT : TRACK;
    rect(c, BACK_X - 8, BACK_Y - 4, SCR_W - BACK_X + 8, SCR_H - BACK_Y + 4, 0);
    rrect(c, BACK_X, BACK_Y, BACK_W, BACK_H, 8, bg, 0);
    text_c(c, &sfont_s, BACK_X + BACK_W / 2, BACK_Y + (BACK_H - sfont_s.h) / 2, "EXIT", TEXT, bg);
}
static int in_back(int x, int y) { return x >= BACK_X - 8 && y >= BACK_Y - 4; }

static void page_send(int s, const struct sockaddr_un *to, const char *what, int x, int y) {
    char m[64];
    int n = snprintf(m, sizeof m, "%s %d %d", what, x, y);
    sendto(s, m, (size_t)n, MSG_DONTWAIT, (const struct sockaddr *)to, sizeof *to);   /* no daemon yet: "size" is sent again */
}

static int page_screen(const char *dir) {
    if (!dir || !*dir) dir = "/run/openmpc-page";
    signal(SIGTERM, on_sig); signal(SIGINT, on_sig); signal(SIGHUP, on_sig); signal(SIGPIPE, SIG_IGN);
    if (mpc_running()) { fprintf(stderr, "screen: MPC is running, not drawing\n"); return 4; }
    disp_t d;
    int r = -1;
    for (int i = 0; i < 20 && !stop && r; i++) {   /* where Akai's splash shows between two runs of MPC, it is asked to let go of the display */
        if (have_splashctl()) { pid_t p = fork(); if (!p) { execl(ctl_path(), ctl_path(), "drop-display", (char *)NULL); _exit(127); } if (p > 0) waitpid(p, NULL, 0); }
        if ((r = disp_open(&d))) nap(250);
    }
    if (r) return 3;
    touch_t t;
    uint32_t *px = calloc((size_t)SCR_W * SCR_H, 4);
    int s = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0), ret = 0;
    if (touch_find(&t) || !px || s < 0 || d.c.w < SCR_W || d.c.h < SCR_H) {   /* a screen nobody could leave: MPC back instead */
        fprintf(stderr, "screen: no touchscreen, or a %dx%d display: not drawing\n", d.c.w, d.c.h);
        disp_close(&d);
        return 3;
    }
    struct sockaddr_un to = { .sun_family = AF_UNIX };
    char frame[512];
    snprintf(to.sun_path, sizeof to.sun_path, "%s/input.sock", dir);
    snprintf(frame, sizeof frame, "%s/frame.png", dir);
    unlink(frame);   /* the last visit's */
    struct timespec seen = {0};
    ino_t ino = 0;
    int have = 0, dirty = 1, back = 0, page = 0, x = 0, y = 0, lx = 0, ly = 0;
    for (unsigned tick = 0; !stop; tick++) {
        if (tick % 10 == 0 && mpc_running()) { fprintf(stderr, "screen: MPC runs: leaving the display\n"); break; }
        if (tick % 40 == 0) page_send(s, &to, "size", SCR_W, SCR_H);   /* also says the page is on show, to a daemon that (re)started */
        struct pollfd pf = { .fd = t.fd, .events = POLLIN };
        if (poll(&pf, 1, 25) > 0) {
            if (pf.revents & (POLLERR | POLLHUP | POLLNVAL)) { fprintf(stderr, "screen: the touchscreen is gone\n"); ret = 3; break; }
            struct input_event e;
            int left = 0;
            while (!left && read(t.fd, &e, sizeof e) == (ssize_t)sizeof e) {
                if (e.type == EV_ABS && e.code == ABS_MT_SLOT) t.slot = e.value;
                else if (e.type == EV_ABS && t.slot == 0 && e.code == ABS_MT_POSITION_X) t.rx = e.value;   /* the first finger only */
                else if (e.type == EV_ABS && t.slot == 0 && e.code == ABS_MT_POSITION_Y) t.ry = e.value;
                else if (e.type == EV_ABS && t.slot == 0 && e.code == ABS_MT_TRACKING_ID) t.down = e.value >= 0;
                else if (e.type == EV_SYN && e.code == SYN_REPORT) {
                    touch_point(&t, &d.c, &x, &y);
                    if (t.down && !t.was) {
                        back = in_back(x, y); page = !back && have;
                        if (back) dirty = 1;
                        if (page) page_send(s, &to, "down", x, y);
                    } else if (t.down && page && (x != lx || y != ly)) page_send(s, &to, "drag", x, y);
                    else if (!t.down && t.was) {
                        if (back && in_back(x, y)) left = 1;
                        if (page) page_send(s, &to, "up", x, y);
                        if (back) dirty = 1;
                        back = page = 0;
                    }
                    t.was = t.down; lx = x; ly = y;
                }
            }
            if (left) { fprintf(stderr, "screen: back to MPC\n"); break; }
        }
        struct stat st;
        if (!stat(frame, &st) && (st.st_ino != ino || st.st_mtim.tv_nsec != seen.tv_nsec || st.st_mtim.tv_sec != seen.tv_sec)) {
            ino = st.st_ino; seen = st.st_mtim;
            if (!frame_read(frame, px, SCR_W, SCR_H)) have = dirty = 1;
        }
        if (!have && tick == 800) dirty = 1;
        if (!dirty) continue;
        dirty = 0;
        if (have) for (int j = 0; j < SCR_H; j++) for (int i = 0; i < SCR_W; i++) put(&d.c, i, j, px[j * SCR_W + i]);
        else {
            rect(&d.c, 0, 0, d.c.w, d.c.h, BG);
            text_c(&d.c, &sfont_s, SCR_W / 2, SCR_H / 2 - sfont_s.h, tick < 800 ? "Starting the Plugin Manager..." : "The Plugin Manager does not answer. Go back to MPC and try again.", TEXT, BG);
        }
        back_button(&d.c, back);
        if (disp_show(&d)) { ret = 3; break; }
    }
    sendto(s, "leave", 5, MSG_DONTWAIT, (const struct sockaddr *)&to, sizeof to);
    disp_close(&d);
    close(s); close(t.fd); free(px);
    return ret;
}
