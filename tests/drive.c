/* Drives the engine like the screen would (tests/run.sh): waits for the catalog, prints each page of cards with
 * their fields and states, then queues an install and runs APPLY up to the (dry-run) restart. With "addins" it
 * runs the addin flow against the offline fixture instead: update, install and a refused removal. */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
typedef struct { void *(*create)(const char *); void (*destroy)(void *); void (*midi)(void *, const uint8_t *, int);
  void (*set_param)(void *, const char *, const char *); int (*get_param)(void *, const char *, char *, int);
  void (*render)(void *, int16_t *, int); void *process; } E;
const E *mpc_engine(void);
static const E *e;
static void *m;

static const char *get(const char *k) { static char b[32][128]; static int i; i = (i + 1) % 32; b[i][0] = 0; e->get_param(m, k, b[i], 128); return b[i]; }
static void set(const char *k, const char *v) { e->set_param(m, k, v); }
/* the manager drops the same button twice within 250 ms (MPC delivers one tap twice): a test that really taps one twice waits */
static int tapms(void) { const char *e = getenv("PM_TAPMS"); return e ? atoi(e) : 250; }   /* the manager's double-tap window */
static void press(const char *k) {
  static char last[64];
  if (!strcmp(k, last)) usleep((tapms() + 20) * 1000);
  snprintf(last, sizeof last, "%s", k);
  set(k, "1"); set(k, "0");
}
/* a page tap after a pause (as a finger), once or delivered twice (as MPC did on a Live III: the second one must not step again) */
static void page(const char *k, int twice) { usleep((tapms() + 50) * 1000); if (twice) set(k, "1"); set(k, "1"); set(k, "0"); }

static void cards(void) {
  printf("  [%s] %s | status(%s): %s | apply_state %s\n", get("page_txt"), get("summary"), get("status_kind"), get("status"), get("apply_state"));
  if (get("problem")[0] == '1') printf("  banner: %s\n", get("problem_txt"));
  for (int r = 1; r <= 5; r++) {
    char k[32];
    #define F(f) (snprintf(k, sizeof k, "r%d_" f, r), get(k))
    snprintf(k, sizeof k, "card%d_1", r);
    if (!strcmp(F("vis"), "0")) { printf("  card %d: -\n", r); continue; }
    printf("  card %d: %-13s [%s|%s] state=%s inst=%s chan=%s cpu=%s old=%s tested=%s(%s) %s %s %s %s | %s\n", r, get(k), F("init"), F("kindtxt"),
           F("state"), F("inst"), F("chan"), F("cpu"), F("old"), F("tested"), F("tested_txt"), F("ver"), F("from"), F("size"), F("info"), F("meta"));
  }
}

static void details(void) {
  printf("  view=%s shot=%s [%s] %s | %s | state=%s inst=%s nav=%s%s card1 vis=%s\n", get("view"), get("d_shot"), get("d_init"),
         get("d_name"), get("d_by"), get("d_state"), get("d_inst"), get("nav_prev"), get("nav_next"), get("r1_vis"));
  printf("    v%s %s %s released %s, %s downloads, cpu %s (%s), tested %s (%s)\n", get("d_f_version"), get("d_f_channel"), get("d_f_size"),
         get("d_f_released"), get("d_f_downloads"), get("d_f_cpu"), get("d_cpuk"), get("d_f_tested"), get("d_testk"));
  for (int i = 1; i <= 4; i++) { char k[8]; snprintf(k, sizeof k, "d_sum%d", i); printf("    |%s|\n", get(k)); }
  printf("    %s (%s)\n", get("d_wn_head"), get("d_wnk"));
  for (int i = 1; i <= 3; i++) { char k[8]; snprintf(k, sizeof k, "d_wn%d", i); printf("    |%s|\n", get(k)); }
  printf("    tags:");
  for (int i = 1; i <= 8; i++) { char k[10], t[10]; snprintf(k, sizeof k, "d_tag%dv", i); snprintf(t, sizeof t, "d_tagt%d", i); if (!strcmp(get(k), "1")) printf(" %s", get(t)); }
  printf("\n");
}

static int card_of(const char *name) {   /* the card row showing that plugin, 0 none */
  for (int r = 1; r <= 5; r++) {
    char k[16];
    snprintf(k, sizeof k, "card%d_1", r);
    if (!strcmp(get(k), name)) return r;
  }
  return 0;
}
static const char *card_state_of(const char *name) {
  char k[16];
  snprintf(k, sizeof k, "r%d_state", card_of(name));
  return get(k);
}
static void closed_cards(const char *title) {   /* name, the closed badge and the info line of every card */
  printf("%s:", title);
  for (int r = 1; r <= 5; r++) {
    char k[16], s[16], v[16], i[16];
    snprintf(k, sizeof k, "card%d_1", r); snprintf(s, sizeof s, "r%d_src", r); snprintf(v, sizeof v, "r%d_vis", r); snprintf(i, sizeof i, "r%d_meta", r);
    if (!strcmp(get(v), "1")) printf(" [%s src=%s %s]", get(k), get(s), get(i));
  }
  printf("\n");
}

static void prompt(void) {
  printf("  confirm=%s |%s|%s|\n", get("confirm"), get("confirm_txt1"), get("confirm_txt2"));
}

static void wait_for(const char *key, const char *val) {
  for (int i = 0; i < 120; i++) {
    if (!strcmp(get(key), val)) return;
    /* never started (a device with a problem refuses APPLY): 2 min per such device in CI. run.sh still requires "ready" where problem is none */
    if (!strcmp(key, "apply_state") && i >= 5 && !strcmp(get(key), "0")) { printf("  (apply_state=0 after 5 s: APPLY did not start)\n"); return; }
    if (!strcmp(key, "apply_state") && !strcmp(get(key), "4")) { printf("  (apply_state=4 while waiting for %s: the prepare step failed)\n", val); return; }   /* failed: no point waiting out the timeout */
    sleep(1);
  }
  printf("  (timeout waiting for %s=%s)\n", key, val);
}

/* a request to the manager's web page on 127.0.0.1 (src/web.c); prints the reply, or "no answer" */
static void http(const char *method, const char *path, const char *hdrs) {
  int s = socket(AF_INET, SOCK_STREAM, 0);
  struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons(8790)};
  inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
  if (connect(s, (struct sockaddr *)&a, sizeof a)) { printf("GET %s: no answer\n", path); close(s); return; }
  static char b[1048576]; int n = snprintf(b, sizeof b, "%s %s HTTP/1.0\r\nHost: 127.0.0.1:8790\r\n%s\r\n", method, path, hdrs), k, t = 0;
  if (write(s, b, n) != n) { close(s); return; }
  while (t < (int)sizeof b - 1 && (k = read(s, b + t, sizeof b - 1 - t)) > 0) t += k;
  b[t] = 0; close(s);
  printf("%s %s:\n%s\n", method, path, b);
}
static void http_get(const char *path) { http("GET", path, ""); }

int main(int argc, char **argv) {
  e = mpc_engine(); m = e->create(NULL);
  /* wait for the first catalog load. "available" alone is no sign of it: the summary reads "0 plugins available" before the load, so a
     catalog that took over a second left the whole scenario running on an empty list (seen 2026-11-11: "the install never reached ready").
     Loaded = the status is past "Loading" and either plugins are listed or the status is a warning or an error (offline, a device problem). */
  for (int i = 0; i < 60; i++) {
    const char *st = get("status"), *su = get("summary");
    if (st[0] && !strstr(st, "Loading") && (strncmp(su, "0 plugins", 9) || strcmp(get("status_kind"), "0"))) break;
    sleep(1);
  }
  sleep(1);
  printf("net=%s problem=%s (%s) empty=%s disk=%s %s upd_badge=%s count=%s\n", get("net"), get("problem"), get("problem_txt"), get("empty"),
         get("disk"), get("disk_txt"), get("upd_badge"), get("upd_count"));
  for (int i = 1; i <= 4; i++) {   /* the LOCATIONS tab's rows */
    char k[24], nm[24], in[24], st[24], ok[24], bar[24];
    snprintf(k, sizeof k, "loc%d_vis", i); snprintf(nm, sizeof nm, "loc%d_name", i); snprintf(in, sizeof in, "loc%d_info", i);
    snprintf(st, sizeof st, "loc%d_state", i); snprintf(ok, sizeof ok, "loc%d_ok", i); snprintf(bar, sizeof bar, "loc%d_bar", i);
    char rg[24]; snprintf(rg, sizeof rg, "loc%d_canreg", i);
    printf("loc%d: vis=%s ok=%s bar=%s |%s|%s|%s| reg=%s\n", i, get(k), get(ok), get(bar), get(nm), get(in), get(st), get(rg));
  }
  printf("locfoot: %s\n", get("loc_foot"));
  if (argc > 1 && !strcmp(argv[1], "closed")) {   /* free closed-source plugins: the mark, the filter and the warning before an install */
    const char *what = argc > 2 ? argv[2] : "all";
    static const char *const tabs[] = {"DISCOVER", "INSTALLED", "UPDATES"};
    for (int t = 0; t < 3; t++) {
      char n[2] = {(char)('0' + t), 0};
      set("tab", n);
      closed_cards(tabs[t]);
    }
    set("tab", "0");
    if (!strcmp(what, "all")) {
      static const char *const picks[] = {"src_pick2", "src_pick3", "src_pick1"};
      for (int k = 0; k < 3; k++) {
        press("src_btn");
        printf("menu: open=%s hl=%s\n", get("src_open"), get("src_hl"));
        press(picks[k]);
        printf("filter %s: open=%s\n", get("src_txt"), get("src_open"));
        closed_cards("FILTERED");
      }
      int r = card_of("Closedy");
      char k[24], o[24];
      snprintf(k, sizeof k, "r%d_act", r);
      snprintf(o, sizeof o, "r%d_open", r);
      press(o);
      printf("detail: src=%s |%s|%s|%s|%s|%s|\n", get("d_src"), get("d_closed1"), get("d_closed2"), get("d_csum1"), get("d_csum2"), get("d_sum1"));
      press("d_back");
      press(k);
      printf("INSTALL: cwarn=%s apply_state=%s\n", get("cwarn"), get("apply_state"));
      set("tab", "1");   /* the warning takes every tap until it is answered */
      press("apply");
      printf("behind it: cwarn=%s tab=%s apply_state=%s\n", get("cwarn"), get("tab"), get("apply_state"));
      press("cwarn_cancel");
      printf("CANCEL: cwarn=%s apply_state=%s state=%s\n", get("cwarn"), get("apply_state"), card_state_of("Closedy"));
      press(k);
      printf("INSTALL again: cwarn=%s\n", get("cwarn"));
      press("cwarn_go");
      printf("accepted: cwarn=%s apply_state=%s state=%s\n", get("cwarn"), get("apply_state"), card_state_of("Closedy"));
      set("tab", "2");
      snprintf(k, sizeof k, "r%d_act", card_of("Closedold"));
      press(k);
      printf("UPDATE: cwarn=%s state=%s\n", get("cwarn"), card_state_of("Closedold"));
      press("apply");
      wait_for("apply_state", "3");
      printf("prepared: apply_state=%s\n", get("apply_state"));
      press(k);   /* cancel the queued update, then ask to remove: no warning either */
      snprintf(o, sizeof o, "r%d_more", card_of("Closedold"));
      press(o);
      snprintf(o, sizeof o, "r%d_remove", card_of("Closedold"));
      press(o);
      printf("REMOVE: cwarn=%s state=%s\n", get("cwarn"), card_state_of("Closedold"));
    } else if (!strcmp(what, "web")) {
      http("POST", "/api/queue?id=closedy&do=install", "X-PM: 1\r\n");
      http("POST", "/api/queue?id=closedy&do=install&accept=closed", "X-PM: 1\r\n");
      http_get("/api/state");
      printf("screen: cwarn=%s\n", get("cwarn"));
    }
    e->destroy(m); return 0;
  }
  if (argc > 1 && !strcmp(argv[1], "webfiles")) {   /* ROMs into a folder the installed plugin's user_files names, and nowhere else */
    const char *ok = "X-PM: 1\r\nContent-Length: 4\r\n\r\nabcd";   /* the body rides after the headers */
    http_get("/api/state");
    http_get("/api/manifest?id=mpc-plaits");
    http_get("/api/ls?id=mpc-plaits&path=roms");
    http("PUT", "/api/file?id=mpc-plaits&path=roms&name=My%20ROM.bin", ok);
    http("PUT", "/api/file?id=mpc-plaits&path=other&name=x.bin", ok);              /* not a user_files folder */
    http("PUT", "/api/file?id=mpc-plaits&path=..%2Fx&name=x.bin", ok);              /* climbing out */
    http("PUT", "/api/file?id=mpc-plaits&path=roms&name=..%2Fevil.bin", ok);       /* a name with a path */
    http("PUT", "/api/file?id=mpc-plaits&path=roms&name=x.bin", "Content-Length: 4\r\n\r\nabcd");   /* no X-PM */
    http("PUT", "/api/file?id=acid&path=roms&name=x.bin", ok);                      /* a plugin without user_files */
    http_get("/api/ls?id=mpc-plaits&path=roms");
    http("POST", "/api/delfile?id=mpc-plaits&path=roms&name=My%20ROM.bin", "X-PM: 1\r\n");
    http_get("/api/ls?id=mpc-plaits&path=roms");
    e->destroy(m); return 0;
  }
  if (argc > 1 && !strcmp(argv[1], "pickfull")) {   /* a drive pick that cannot be saved (the settings drive is full): said, and kept */
    http("POST", "/api/target?k=1", "X-PM: 1\r\n");
    sleep(3);
    printf("PICKFULL\n");
    http_get("/api/state");
    e->destroy(m); return 0;
  }
  if (argc > 1 && !strcmp(argv[1], "applyrefresh")) {   /* APPLY while a slow refresh (PM_REFRESH_MS) runs: not lost, it prepares when the refresh ends */
    int screen = argc > 2;
    http("POST", "/api/queue?id=beta-addin&do=install", "X-PM: 1\r\n");
    http("POST", "/api/refresh", "X-PM: 1\r\n");
    usleep(300 * 1000);
    if (screen) press("apply"); else http("POST", "/api/apply", "X-PM: 1\r\n");
    wait_for("apply_state", "3");
    printf("APPLYREFRESH state=%s\n", get("apply_state"));
    e->destroy(m); return 0;
  }
  if (argc > 1 && !strcmp(argv[1], "afterapply")) {   /* the always-on server outlives an apply: when the apply has left its result, it shows it and drops what is done from the queue by itself */
    http("POST", "/api/queue?id=beta-addin&do=install", "X-PM: 1\r\n");
    http("POST", "/api/apply", "X-PM: 1\r\n");                       /* prepare */
    wait_for("apply_state", "3");
    mkdir("/tmp/openmpc-pm", 0755);
    FILE *f = fopen("/tmp/openmpc-pm/result", "w");                    /* a result left by an EARLIER apply (an hour old): not this one */
    if (f) { fputs("stale-thing|ok|install 0.0.1\n", f); fclose(f); }
    struct timeval old[2] = {{time(NULL) - 3600, 0}, {time(NULL) - 3600, 0}};
    utimes("/tmp/openmpc-pm/result", old);
    http("POST", "/api/apply", "X-PM: 1\r\n");                       /* GO: a host build only writes apply.sh and watches for the result */
    sleep(3);
    printf("AFTER-GO\n");
    http_get("/api/state");                                            /* still queued, still the restart message: the stale result was not taken */
    f = fopen("/tmp/openmpc-pm/result", "w");                          /* this apply finished: fresh result */
    if (f) { fputs("beta-addin|ok|install 1.0.0\n", f); fclose(f); }
    sleep(5);                                                          /* the watcher looks once a second */
    printf("AFTER-RESULT\n");
    http_get("/api/state");                                            /* no refresh was asked for: queued 0 */
    e->destroy(m); return 0;
  }
  if (argc > 1 && (!strcmp(argv[1], "apptheme") || !strcmp(argv[1], "themeshow2"))) {   /* the app's daemon (PM_PAGE_SKIN): the theme switch */
    printf("APPTHEME can=%s now=%s\n", get("theme_can"), get("set_theme_txt"));
    if (!strcmp(argv[1], "apptheme")) {
      press("theme_btn"); press("apply"); wait_for("apply_state", "3");
      printf("APPTHEME ready=%s\n", get("apply_state"));
      press("apply"); sleep(2);
    }
    e->destroy(m); return 0;
  }
  if (argc > 1 && !strcmp(argv[1], "web")) {   /* the web page; a second instance waits for the port and takes over */
    printf("screen status: %s\n", get("status"));   /* the page's address, once the port is held */
    http_get("/api/state"); http_get("/"); http_get("/nope");
    http("POST", "/api/queue?id=beta-addin&do=install", "");                                          /* no X-PM: refused */
    http("POST", "/api/queue?id=beta-addin&do=install", "X-PM: 1\r\nOrigin: http://evil.example\r\n");   /* another site: refused */
    http("POST", "/api/queue?id=beta-addin&do=install", "X-PM: 1\r\nOrigin: http://127.0.0.1:8790\r\n");
    http_get("/api/state");   /* the queue now holds it */
    http("POST", "/api/queue?id=beta-addin&do=install", "X-PM: 1\r\n");                             /* already queued: 409 */
    http("POST", "/api/queue?id=beta-addin&do=cancel", "X-PM: 1\r\n");
    http("POST", "/api/queue?id=nosuch&do=install", "X-PM: 1\r\n");
    http("POST", "/api/apply", "X-PM: 1\r\n");                                                        /* nothing queued: 409 */
    http("POST", "/api/target?k=9", "X-PM: 1\r\n");                                                   /* no such drive: 409 */
    void *m2 = e->create(NULL); sleep(1);
    e->destroy(m); m = m2; sleep(3);
    http_get("/api/state");
    e->destroy(m); return 0;
  }
  if (argc > 1 && !strcmp(argv[1], "webpatch")) {   /* the web page asks for a patch; only a tap on the MPC screen runs it */
    http("POST", "/api/patch?id=fx-stock&do=apply", "X-PM: 1\r\n");                                   /* not checked yet: 409 */
    http("POST", "/api/patch?id=nosuch&do=apply", "X-PM: 1\r\n");                                     /* unknown: 409 */
    http("POST", "/api/patch?id=fx-stock&do=check", "X-PM: 1\r\n");
    for (int i = 0; i < 60 && strcmp(get("pat1_pill"), "2"); i++) usleep(200000);
    http("POST", "/api/patch?id=fx-stock&do=apply", "X-PM: 1\r\n");                                   /* asked: nothing runs */
    sleep(1);
    printf("asked: act=%s pill=%s |%s|\n", get("pat1_canact"), get("pat1_pill"), get("pat_foot"));
    http_get("/api/state");
    http("POST", "/api/patch?id=fx-stock&do=cancel", "X-PM: 1\r\n");
    printf("cancelled: act=%s\n", get("pat1_canact"));
    http("POST", "/api/patch?id=fx-stock&do=apply", "X-PM: 1\r\n");
    press("pat1_act");                                                                               /* one tap on the screen confirms */
    for (int i = 0; i < 60 && strcmp(get("pat1_pill"), "3"); i++) usleep(200000);
    printf("applied: pill=%s act=%s\n", get("pat1_pill"), get("pat1_canact"));
    http("POST", "/api/register?path=%2Fnowhere", "X-PM: 1\r\n");                                     /* not a listed candidate: 409 */
    http_get("/api/state");
    e->destroy(m); return 0;
  }
  if (argc > 1 && !strcmp(argv[1], "enh")) {   /* Enhancements switched off (and External Plugin Support with them): the page offers to turn them on, APPLY writes the step */
    printf("screen status: %s\n", get("status"));   /* the page's address, once the port is held */
    http_get("/api/state");
    http("POST", "/api/enhancements?on=1", "X-PM: 1\r\n");
    http_get("/api/state");
    press("apply"); wait_for("apply_state", "3");
    printf("prepared: status(%s): %s\n", get("status_kind"), get("status"));
    e->destroy(m); return 0;
  }
  if (argc > 1 && !strcmp(argv[1], "addins")) {   /* the offline fixture (tests/fixture.py, tests/addins.sh) */
    set("kind", "3"); printf("ADDINS (DISCOVER: only the one not installed)\n"); cards();
    printf("install beta (card 1)\n"); press("r1_act"); cards();
    set("tab", "1"); printf("INSTALLED: remove alpha (card 1), remove gamma (card 2: made by hand, refused)\n"); cards();
    press("r1_more"); press("r1_remove"); press("r2_more"); press("r2_remove"); cards();
    press("apply"); wait_for("apply_state", "3"); cards();
    press("apply"); prompt(); press("confirm_go"); sleep(1); cards();
    e->destroy(m); return 0;
  }
  if (argc > 1 && !strcmp(argv[1], "thumbs")) {   /* DESIGN 6c: SETTINGS THUMBNAILS offers the pack, GET queues it, APPLY writes the step */
    printf("start: can=%s |%s|\n", get("thumbs_can"), get("set_thumbs_txt"));
    if (strcmp(get("thumbs_can"), "1")) { e->destroy(m); return 0; }
    press("set_thumbs_btn");
    printf("pressed: can=%s |%s| apply_state=%s\n", get("thumbs_can"), get("set_thumbs_txt"), get("apply_state"));
    press("apply");
    for (int i = 0; i < 60 && strcmp(get("apply_state"), "3"); i++) sleep(1);
    press("apply"); printf("prompt: confirm=%s |%s| status: %s\n", get("confirm"), get("confirm_txt1"), get("status"));
    e->destroy(m); return 0;
  }
  if (argc > 1 && !strcmp(argv[1], "shots")) {   /* DESIGN 6c: each card's thumbnail option, from <skin>/openmpc_shots.txt or the compiled list */
    set("kind", "3"); set("tab", "0");
    for (int r = 1; r <= 5; r++) { char k[32], c[32]; snprintf(c, sizeof c, "card%d_1", r); snprintf(k, sizeof k, "r%d_shot", r); if (strcmp(get(c), "")) printf("shot %s=%s\n", get(c), get(k)); }
    e->destroy(m); return 0;
  }
  if (argc > 1 && !strncmp(argv[1], "theme", 5)) {   /* both skins in the plugin folder (tests/run.sh sets PM_OWN): the switch, the prompt, then APPLY */
    printf("start: can=%s theme=%s |%s| apply_state=%s\n", get("theme_can"), get("theme"), get("theme_txt"), get("apply_state"));
    if (!strcmp(argv[1], "themeshow")) { e->destroy(m); return 0; }
    if (!strcmp(argv[1], "themeboot")) {   /* an update brought the light skin back while dark is chosen: the first start prepares the swap and opens the prompt */
      for (int i = 0; i < 60 && strcmp(get("confirm"), "1"); i++) sleep(1);
      printf("boot: confirm=%s apply_state=%s |%s|\n", get("confirm"), get("apply_state"), get("confirm_txt1"));
      e->destroy(m); return 0;
    }
    set("theme_btn", "1"); press("theme_btn");   /* one tap, delivered twice (a Live III does that) */
    printf("pressed: theme=%s |%s| apply_state=%s status: %s\n", get("theme"), get("theme_txt"), get("apply_state"), get("status"));
    press("apply");
    for (int i = 0; i < 60 && strcmp(get("apply_state"), "3"); i++) sleep(1);
    press("apply"); printf("prompt: confirm=%s |%s|\n", get("confirm"), get("confirm_txt1"));
    e->destroy(m); return 0;
  }
  if (argc > 1 && !strcmp(argv[1], "pick")) {   /* two usable locations: the restart prompt names one, CHANGE picks the other */
    set("kind", "1"); press("r1_act"); press("apply");
    for (int i = 0; i < 60 && strcmp(get("apply_state"), "3"); i++) sleep(1);
    press("apply"); printf("prompt: confirm=%s pick=%s |%s|\n", get("confirm"), get("confirm_pick"), get("confirm_dest"));
    press("target_next");
    for (int i = 0; i < 60 && strcmp(get("apply_state"), "3"); i++) sleep(1);
    printf("after CHANGE: confirm=%s pick=%s |%s|\n", get("confirm"), get("confirm_pick"), get("confirm_dest"));
    press("confirm_go");   /* the confirmed place is remembered */
    e->destroy(m); return 0;
  }
  if (argc > 1 && !strcmp(argv[1], "drives")) {   /* the storage readout opens a menu of drives; a pick is the install target */
    char before[128];
    snprintf(before, sizeof before, "%s", get("disk_txt"));
    printf("readout: |%s|\n", before);
    press("disk_btn");
    printf("menu: open=%s hl=%s |%s|%s|%s|\n", get("drv_open"), get("drv_hl"), get("drv1_txt"), get("drv2_txt"), get("drv3_txt"));
    press("drv_pick2");
    for (int i = 0; i < 60 && !strcmp(get("disk_txt"), before); i++) usleep(200000);   /* the pick refreshes */
    printf("after pick: open=%s readout: |%s|\n", get("drv_open"), get("disk_txt"));
    set("kind", "1"); press("r1_act"); press("apply");
    for (int i = 0; i < 60 && strcmp(get("apply_state"), "3") && strcmp(get("apply_state"), "4"); i++) sleep(1);
    press("apply"); printf("prompt: |%s|\n", get("confirm_dest"));
    press("confirm_go"); usleep(300000);   /* a test build only writes apply.sh (dry run): the tests read it */
    e->destroy(m); return 0;
  }
  if (argc > 1 && !strcmp(argv[1], "locpick")) {   /* LOCATIONS: MAKE DEFAULT on the card's row, then a rescan */
    printf("before: canpick %s %s | %s | %s\n", get("loc1_canpick"), get("loc2_canpick"), get("loc1_state"), get("loc2_state"));
    press("loc1_pick");
    for (int i = 0; i < 60 && strcmp(get("loc2_canpick"), "1"); i++) usleep(200000);   /* the pick refreshes */
    printf("after: canpick %s %s | %s | %s\n", get("loc1_canpick"), get("loc2_canpick"), get("loc1_state"), get("loc2_state"));
    press("loc_rescan"); sleep(2);
    printf("rescan: canpick %s %s\n", get("loc1_canpick"), get("loc2_canpick"));
    e->destroy(m); return 0;
  }
  if (argc > 1 && !strcmp(argv[1], "locreg")) {   /* LOCATIONS: REGISTER on the unlisted drive queues it; APPLY writes the step */
    set("loc2_reg", "1"); set("loc2_reg", "1"); set("loc2_reg", "0");   /* one finger tap reaches the plugin as two events: it counts once */
    usleep((tapms() + 20) * 1000);
    printf("queued: reg=%s |%s| apply=%s\n", get("loc2_canreg"), get("loc2_state"), get("apply_state"));
    press("loc2_reg");
    printf("cancelled: reg=%s apply=%s\n", get("loc2_canreg"), get("apply_state"));
    press("loc2_reg"); press("apply");
    for (int i = 0; i < 60 && strcmp(get("apply_state"), "3") && strcmp(get("apply_state"), "4"); i++) sleep(1);
    printf("prepared: apply=%s\n", get("apply_state"));
    e->destroy(m); return 0;
  }
  if (argc > 1 && !strcmp(argv[1], "settings")) {   /* SETTINGS: the toggles show their state and are saved */
    printf("before: beta=%s web=%s theme=%s\n", get("set_beta_txt"), get("set_web_txt"), get("set_theme_txt"));
    press("set_beta_btn"); press("set_web_btn");
    usleep(300000);
    printf("after: beta=%s web=%s\n", get("set_beta_txt"), get("set_web_txt"));
    printf("web address: header=|%s| settings=|%s|\n", get("hdr_web_txt"), get("set_web_url"));
    press("set_beta_btn");
    printf("again: beta=%s\n", get("set_beta_txt"));
    printf("cache: |%s|\n", get("set_cache_txt")); press("set_cache_btn");
    printf("cache queued: |%s| apply=%s\n", get("set_cache_txt"), get("apply_state"));
    e->destroy(m); return 0;
  }
  if (argc > 1 && !strcmp(argv[1], "az")) {   /* the A-Z filter: a letter keeps only plugins starting with it, ALL clears it */
    for (int i = 0; i < 40 && !strcmp(get("card1"), ""); i++) usleep(250000);
    printf("start: f=%s |%s| |%s|\n", get("az_f"), get("az_txt"), get("card1"));
    press("az_btn");
    printf("open: %s\n", get("az_open"));
    press("az_pick27");   /* Z */
    printf("after Z: open=%s f=%s |%s| card1=|%s|\n", get("az_open"), get("az_f"), get("az_txt"), get("card1"));
    usleep((tapms() + 30) * 1000); press("az_btn"); press("az_pick2");   /* A: a real second tap comes after the double-tap window */
    printf("after A: open=%s f=%s |%s| card1=|%s|\n", get("az_open"), get("az_f"), get("az_txt"), get("card1"));
    usleep((tapms() + 30) * 1000); press("az_btn"); press("az_pick28");   /* ALL */
    printf("after ALL: f=%s |%s| card1=|%s|\n", get("az_f"), get("az_txt"), get("card1"));
    e->destroy(m); return 0;
  }
  if (argc > 1 && !strcmp(argv[1], "about")) {   /* ABOUT: the running version, the installed copy, this MPC */
    printf("about: |%s|\n|%s|\n|%s|\n|%s|\n", get("about_ver"), get("about_inst"), get("about_dev"), get("about_net"));
    e->destroy(m); return 0;
  }
  if (argc > 1 && !strcmp(argv[1], "patches")) {   /* PATCHES: the list, CHECK runs status after the checksum, a wrong checksum is never run */
    for (int i = 1; i <= 3; i++) {
      char t[24], p[24], c[24], f[24];
      snprintf(t, sizeof t, "pat%d_title", i); snprintf(p, sizeof p, "pat%d_pill", i); snprintf(c, sizeof c, "pat%d_canchk", i); snprintf(f, sizeof f, "pat%d_for", i);
      printf("pat%d: %s pill=%s canchk=%s |%s|\n", i, get(t), get(p), get(c), get(f));
    }
    press("pat1_chk");
    for (int i = 0; i < 60 && strcmp(get("pat1_pill"), "2"); i++) usleep(200000);
    printf("checked1: pill=%s |%s| canchk=%s\n", get("pat1_pill"), get("pat1_for"), get("pat1_canchk"));
    press("pat2_chk");
    for (int i = 0; i < 60 && !strcmp(get("pat2_pill"), "1"); i++) usleep(200000);
    printf("checked2: pill=%s |%s|\n", get("pat2_pill"), get("pat2_for"));
    press("pat3_chk"); usleep(500000);
    printf("checked3: pill=%s\n", get("pat3_pill"));
    printf("foot: %s\n", get("pat_foot"));
    e->destroy(m); return 0;
  }
  if (argc > 1 && !strcmp(argv[1], "prestart")) {   /* PATCHES: a patch that restarts MPC runs detached (PM_DETACHED_RUN: in the foreground here), and the
                                                       next instance (MPC restarted) reports the result */
    press("pat_next");
    press("pat1_chk");
    for (int i = 0; i < 60 && strcmp(get("pat1_pill"), "2"); i++) usleep(200000);
    printf("start: |%s| pill=%s act=%s |%s|\n", get("pat1_title"), get("pat1_pill"), get("pat1_canact"), get("pat1_for"));
    press("pat1_act");
    printf("asked: act=%s |%s|\n", get("pat1_canact"), get("status"));
    press("pat1_act");
    for (int i = 0; i < 100 && access("/tmp/openmpc-pm/patch-result", F_OK); i++) usleep(100000);
    printf("companion: marker=%d old=%d pill=%s\n", !access("/tmp/fx-comp-marker", F_OK), !access("/tmp/fx-comp-old", F_OK), get("pat2_pill"));
    for (int i = 0; i < 50 && !access("/tmp/openmpc-pm/patch-run.sh", F_OK); i++) usleep(100000);
    printf("launched: |%s| result=%d runner=%d script=%d\n", get("status"), !access("/tmp/openmpc-pm/patch-result", F_OK),
           !access("/tmp/openmpc-pm/patch-run.sh", F_OK), !access("/tmp/openmpc-pm/patch-fx-restart.sh", F_OK));
    press("pat1_act"); press("pat1_act");   /* taps while MPC is about to stop: ignored, not a second launch */
    usleep(300000);
    printf("again: |%s|\n", get("status"));
    printf("foot: |%s|\n", get("pat_foot"));
    void *m2 = e->create(NULL); e->destroy(m); m = m2;   /* MPC restarted: a new instance */
    for (int i = 0; i < 100 && !strstr(get("status"), "restarted"); i++) usleep(100000);
    printf("after restart: |%s| pill=%s act=%s\n", get("status"), get("pat1_pill"), get("pat1_canact"));
    press("pat1_act"); press("pat1_act");   /* UNDO, the same way */
    for (int i = 0; i < 100 && access("/tmp/openmpc-pm/patch-result", F_OK); i++) usleep(100000);
    m2 = e->create(NULL); e->destroy(m); m = m2;
    for (int i = 0; i < 100 && !strstr(get("status"), "restarted"); i++) usleep(100000);
    printf("after undo: |%s| pill=%s act=%s companion=%d\n", get("status"), get("pat1_pill"), get("pat1_canact"), !access("/tmp/fx-comp-marker", F_OK));
    e->destroy(m); return 0;
  }
  if (argc > 1 && !strcmp(argv[1], "pcompfail")) {   /* also_installs: a companion that fails to install stops the main patch before MPC stops */
    press("pat_next");
    press("pat1_chk");
    for (int i = 0; i < 60 && strcmp(get("pat1_pill"), "2"); i++) usleep(200000);
    press("pat1_act"); press("pat1_act");
    for (int i = 0; i < 100 && !strstr(get("status"), "did not finish"); i++) usleep(100000);
    usleep(300000);
    printf("failed: |%s| result=%d runner=%d marker=%d\n", get("status"), !access("/tmp/openmpc-pm/patch-result", F_OK),
           !access("/tmp/openmpc-pm/patch-run.sh", F_OK), !access("/tmp/fx-patch-marker", F_OK));
    e->destroy(m); return 0;
  }
  if (argc > 1 && !strcmp(argv[1], "papply")) {   /* PATCHES: APPLY and UNDO need two taps; a patch that restarts MPC is offered too */
    press("pat1_chk");
    for (int i = 0; i < 60 && strcmp(get("pat1_pill"), "2"); i++) usleep(200000);
    printf("start: pill=%s act=%s\n", get("pat1_pill"), get("pat1_canact"));
    press("pat1_act");
    printf("asked: act=%s pill=%s\n", get("pat1_canact"), get("pat1_pill"));
    press("pat1_act");
    for (int i = 0; i < 60 && strcmp(get("pat1_pill"), "3"); i++) usleep(200000);
    printf("applied: pill=%s act=%s |%s|\n", get("pat1_pill"), get("pat1_canact"), get("status"));
    press("pat1_act"); press("pat1_act");
    for (int i = 0; i < 60 && strcmp(get("pat1_pill"), "2"); i++) usleep(200000);
    printf("undone: pill=%s act=%s |%s|\n", get("pat1_pill"), get("pat1_canact"), get("status"));
    press("pat_next");
    press("pat1_chk");
    for (int i = 0; i < 60 && !strcmp(get("pat1_pill"), "1"); i++) usleep(200000);
    printf("restarting: |%s| pill=%s act=%s\n", get("pat1_title"), get("pat1_pill"), get("pat1_canact"));
    e->destroy(m); return 0;
  }
  if (argc > 1 && !strcmp(argv[1], "bgheal")) {   /* the always-on daemon is older than the one this plugin ships: the manager's refresh reinstalls it */
    for (int i = 0; i < 50 && access("/tmp/bg-calls", F_OK); i++) usleep(200000);
    usleep(500000);
    e->destroy(m); return 0;
  }
  if (argc > 1 && !strcmp(argv[1], "models")) {   /* entries for other devices are hidden when the model is known */
    set("kind", "3");   /* addins */
    int seen = 0;
    for (int pg = 0; pg < 8; pg++) {
      for (int r = 1; r <= 5; r++) { char k[24]; snprintf(k, sizeof k, "card%d", r); if (strstr(get(k), "Sample only")) seen = 1; }
      press("page_next");
    }
    printf("sample entry seen: %d (model %s)\n", seen, getenv("PM_MODEL") ? getenv("PM_MODEL") : "unknown");
    e->destroy(m); return 0;
  }
  if (argc > 1 && !strcmp(argv[1], "pickshow")) {   /* a fresh start: which place does the restart prompt name first? */
    set("kind", "1"); press("r1_act"); press("apply");
    for (int i = 0; i < 60 && strcmp(get("apply_state"), "3") && strcmp(get("apply_state"), "4"); i++) sleep(1);
    press("apply"); printf("first prompt: confirm=%s pick=%s |%s|\n", get("confirm"), get("confirm_pick"), get("confirm_dest"));
    e->destroy(m); return 0;
  }
  if (argc > 1 && !strcmp(argv[1], "keys")) {   /* MPC delivers one tap on a drawn key as two presses with no release (Live III, 2026-10-30) */
    press("search_btn");
    set("k_A", "1"); set("k_A", "1");                                     /* one tap, delivered twice: one letter */
    printf("one tap on A delivered twice: |%s|\n", get("q_txt"));
    usleep((tapms() + 80) * 1000); set("k_A", "1"); set("k_A", "1");       /* a second tap on the same key, a finger later: a second letter */
    printf("then A again: |%s|\n", get("q_txt"));
    set("k_B", "1"); set("k_B", "1"); set("k_L", "1"); set("k_L", "1");    /* other keys right away are not held back, each tap still once */
    printf("then B, L quickly: |%s|\n", get("q_txt"));
    usleep((tapms() + 80) * 1000); set("k_L", "1"); set("k_L", "1");
    printf("then L again after a pause: |%s|\n", get("q_txt"));
    set("k_back", "1"); set("k_back", "1"); printf("one BACK tap delivered twice: |%s|\n", get("q_txt"));
    e->destroy(m); return 0;
  }
  if (argc > 1 && !strcmp(argv[1], "localcard")) {   /* a local zip of an installed plugin (#782): its card is INSTALLED and offers Reinstall/Remove */
    set("kind", "1"); printf("INSTRUMENTS, all:\n"); cards();
    set("tab", "1"); printf("INSTALLED:\n"); cards();
    press("r1_act"); press("r1_remove"); printf("Remove queued:\n"); cards();
    press("apply");
    for (int i = 0; i < 60 && strcmp(get("apply_state"), "3") && strcmp(get("apply_state"), "4"); i++) sleep(1);
    printf("after APPLY:\n"); cards();
    e->destroy(m); return 0;
  }
  if (argc > 1 && !strcmp(argv[1], "wheel")) {   /* #11: the data wheel's highlight, its press, and who owns the input */
    char hl[8];
#define HL() (snprintf(hl, sizeof hl, "%s%s%s%s%s", get("hl1"), get("hl2"), get("hl3"), get("hl4"), get("hl5")), hl)
    set("kind", "0");
    printf("start: hl=%s wsel=%s page=%s\n", HL(), get("wsel"), get("page_txt"));
    /* wsel counts half cards (two Q-Link ticks per card) */
    set("wsel", "4"); printf("wsel 4: hl=%s wsel=%s\n", HL(), get("wsel"));
    set("wsel", "5"); printf("wsel 5: hl=%s wsel=%s\n", HL(), get("wsel"));
    set("wsel", "14"); printf("wsel 14: hl=%s wsel=%s page=%s\n", HL(), get("wsel"), get("page_txt"));
    set("wsel", "9999"); printf("wsel 9999: wsel=%s page=%s\n", get("wsel"), get("page_txt"));
    set("wsel", "-3"); printf("wsel -3: hl=%s wsel=%s page=%s\n", HL(), get("wsel"), get("page_txt"));
    set("wsel", "6"); page("page_next", 0); printf("page_next: hl=%s wsel=%s page=%s\n", HL(), get("wsel"), get("page_txt"));
    set("qpage", "0"); printf("qpage 0: hl=%s wsel=%s page=%s\n", HL(), get("wsel"), get("page_txt"));
    set("qpage", "1"); printf("qpage 1: hl=%s wsel=%s page=%s\n", HL(), get("wsel"), get("page_txt"));
    set("qpage", "4"); printf("qpage 4: hl=%s wsel=%s page=%s qpage=%s\n", HL(), get("wsel"), get("page_txt"), get("qpage"));
    set("wsel", "2"); set("wsel_open", "1"); set("wsel_open", "0"); printf("press: view=%s hl=%s\n", get("view"), HL());
    set("wsel", "8"); printf("in details: wsel=%s\n", get("wsel"));
    press("d_back"); printf("back: view=%s hl=%s\n", get("view"), HL());
    press("r4_open"); press("d_back"); printf("touch r4: hl=%s wsel=%s\n", HL(), get("wsel"));
    set("az_btn", "1"); set("az_btn", "0"); set("wsel", "0"); printf("menu open: wsel=%s\n", get("wsel")); set("menu_close", "1"); set("menu_close", "0");
    set("kind", "2"); printf("kind changed: hl=%s\n", HL());
    e->destroy(m); return 0;
  }
  if (argc > 1 && !strcmp(argv[1], "twin")) { set("kind", "2"); set("tab", "1"); printf("INSTALLED effects:\n"); cards(); e->destroy(m); return 0; }   /* #22 */
  if (argc > 1 && !strcmp(argv[1], "status")) { cards(); e->destroy(m); return 0; }   /* what the manager says on its own (the last apply) */
  if (argc > 2 && !strcmp(argv[1], "one")) {   /* queue the effect called argv[2] and APPLY: the prepare step's verdict */
    if (argc > 4) set("tab", argv[4]);
    set("kind", argc > 3 ? argv[3] : "2");
    for (int p = 0, done = 0; p < 4 && !done; p++) {   /* the effects run to three pages now */
    for (int r = 1; r <= 5; r++) {
      char k[32];
      snprintf(k, sizeof k, "card%d_1", r);
      if (!strcmp(get(k), argv[2])) { snprintf(k, sizeof k, "r%d_act", r); press(k); done = 1; break; }
    }
    if (!done) page("page_next", 0);
    }
    press("apply");
    for (int i = 0; i < 60 && strcmp(get("apply_state"), "3") && strcmp(get("apply_state"), "4"); i++) sleep(1);
    cards();
    e->destroy(m); return 0;
  }
  if (argc > 1 && !strcmp(argv[1], "arch")) {   /* the zip for the device (tests/fixture.py "Dual", "Armonly"): EFFECTS, install card 1 */
    set("kind", "2"); cards();
    http_get("/api/state");   /* the web page lists what the screen does */
    press(argc > 2 ? "r2_act" : "r1_act"); press("apply");
    for (int i = 0; i < 60 && strcmp(get("apply_state"), "3") && strcmp(get("apply_state"), "4"); i++) sleep(1);
    cards();
    e->destroy(m); return 0;
  }
  if (argc > 1 && !strcmp(argv[1], "links")) {   /* a package that needs a symbolic link (tests/fixture.py "Linky"): queue it and APPLY */
    set("kind", "1"); printf("INSTRUMENTS: install Linky (card 1)\n"); cards();
    press("r1_act"); press("apply");
    for (int i = 0; i < 60 && strcmp(get("apply_state"), "3") && strcmp(get("apply_state"), "4"); i++) sleep(1);
    cards();
    e->destroy(m); return 0;
  }
  printf("DISCOVER\n"); cards();
  printf("details: tap card 2, BACK, thumbnail of card 1, page arrows ignored, queue from the details, BACK\n");
  set("card2_1", "1"); details(); press("d_back"); printf("  view=%s\n", get("view"));
  press("r1_open"); page("page_next", 0); details(); press("d_act"); details(); press("d_act"); press("d_back"); cards();
  printf("tag search: details of card 1, its first tag, then clear\n");
  press("r1_open"); press("d_tag1"); printf("  view=%s hdr=%s chip=%s\n", get("view"), get("hdr"), get("tag_txt")); cards();
  press("tag_clear"); printf("  hdr=%s\n", get("hdr")); cards();
  printf("search: type C H O, match rows, DONE; the chip reopens it; back, clear; the chip's x clears it\n");
  press("search_btn"); printf("  kb=%s hdr=%s |%s| %s\n", get("kb"), get("hdr"), get("q_txt"), get("kb_count"));
  press("k_C"); press("k_H"); press("k_O");
  printf("  |%s| %s\n  row1 %s [%s] %s | %s | state=%s\n  row2 %s [%s] %s | state=%s\n", get("q_txt"), get("kb_count"), get("sr1_vis"), get("sr1_init"),
         get("sr1_name"), get("sr1_meta"), get("sr1_state"), get("sr2_vis"), get("sr2_init"), get("sr2_name"), get("sr2_state"));
  press("k_done"); printf("  kb=%s hdr=%s chip=%s\n", get("kb"), get("hdr"), get("q_chip")); cards();
  press("search_btn"); press("k_back"); printf("  kb=%s |%s|\n", get("kb"), get("q_txt")); press("k_clear"); printf("  |%s| %s\n", get("q_txt"), get("kb_count"));
  press("k_space"); press("k_D"); press("k_X"); press("k_7"); printf("  |%s| %s\n", get("q_txt"), get("kb_count"));
  press("sr1_open"); printf("  details of the match: view=%s kb=%s %s\n", get("view"), get("d_name"), get("kb")); press("d_back");
  press("q_clear"); printf("  hdr=%s chip=%s\n", get("hdr"), get("q_chip"));
  printf("sort menu: open, a tap outside closes it; open again, Most downloaded; then Name; filter menu: Effects, then All\n");
  press("sort_btn"); printf("  sort_open=%s hl=%s\n", get("sort_open"), get("sort_hl")); press("menu_close"); printf("  sort_open=%s\n", get("sort_open"));
  press("sort_btn"); press("sort_pick3"); printf("  sort=%s (%s) open=%s\n", get("sort"), get("sort_txt"), get("sort_open")); cards();
  press("sort_pick4"); printf("  sort_pick while closed: sort=%s\n", get("sort"));
  press("sort_btn"); press("sort_pick4"); printf("  sort=%s (%s)\n", get("sort"), get("sort_txt")); cards();
  press("kind_btn"); printf("  kind_open=%s hl=%s\n", get("kind_open"), get("kind_hl")); press("kind_pick3"); printf("  kind=%s (%s)\n", get("kind"), get("kind_txt")); cards();
  press("kind_btn"); press("kind_pick1"); press("sort_btn"); press("sort_pick1"); printf("  back to %s, %s\n", get("kind_txt"), get("sort_txt"));
  page("page_next", 0); cards(); page("page_next", 1); cards();
  set("tab", "2"); printf("UPDATES\n"); cards();
  set("tab", "1"); printf("INSTALLED\n"); cards();
  set("tab", "0"); set("kind", "2"); printf("EFFECTS\n"); cards(); set("kind", "0");
  printf("INSTALLED: menu on card 1 (if any), then DISCOVER (instruments): queue card 2 and UPDATE ALL\n");
  /* INSTRUMENTS only: on the live catalog card 2 of ALL can be an addin, which a device with no addin folder refuses (2026-11-13: a
     fresh addin release sorted first and every device run stopped at "has no install location") */
  set("tab", "1"); press("r1_more"); cards(); set("tab", "0"); press("r1_remove"); set("kind", "1"); press("r2_act"); set("kind", "0"); press("update_all"); cards();
  press("apply"); wait_for("apply_state", "3"); cards();
  printf("APPLY again: the restart prompt; CANCEL keeps it ready, a tab tap is ignored while it shows\n");
  press("apply"); prompt(); set("tab", "1"); printf("  tab=%s\n", get("tab")); press("confirm_cancel"); prompt();
  printf("  apply_state=%s\n", get("apply_state"));
  press("apply"); prompt(); press("confirm_go"); sleep(1); cards();
  e->destroy(m); return 0;
}
