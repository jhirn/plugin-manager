/* Plugin Manager: browse the mpc-vst-plugins catalog from the MPC screen, queue installs, updates and removals, and
 * apply them with one MPC restart. The screen (vst/layout.conf) is three plugin cards per page with tabs, filters,
 * state-dependent buttons and badges, a status line and a progress bar, all driven from here: every value the skin
 * shows or switches on is a parameter computed in get_param, and "display_rev" tells the wrapper when to re-read them
 * (HAS_DISPLAY_REV: text refreshes and changed values are reported, so when= panels follow; docs/NOTES.md).
 *
 * Everything slow runs on a worker thread: the catalog and zips come over HTTPS through the system libcurl
 * (dlopen, nothing bundled); sha256sum and unzip run as children with a clean environment (MPC's LD_PRELOAD
 * dropped). Applying writes a script that stops MPC, runs each package's own install.sh / uninstall.sh and starts
 * MPC again; it is launched with systemd-run so it lives outside acvs.service's cgroup and survives the stop
 * (docs/NOTES.md, "Restarting MPC from inside a plugin via systemd-run"). The plugin makes no sound.
 *
 * Addins (catalog kind "addin": libraries MPC loads at start through LD_PRELOAD, docs/ADDINS.md) go through the same
 * flow. One installs to its own folder under ADDINS_DIR with the install.sh in its zip; what is installed is read from
 * the addin.manifest in each folder; a removal runs the uninstall.sh the folder carries. MPC.settings is not touched. */
#define _GNU_SOURCE   /* dladdr */
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <stdint.h>
#include <fcntl.h>
#include <pthread.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <ctype.h>
#include <sys/utsname.h>
#include <gnu/libc-version.h>
#include "plugin_list_awk.h"
#include "vst2_migrate_sh.h"
#include "recover_sh.h"
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "shots.h"

/* mpc-vst-plugins wrapper/engine.h, positional */
typedef struct {
    void *(*create)(const char *data_dir);
    void (*destroy)(void *inst);
    void (*midi)(void *inst, const uint8_t *msg, int len);
    void (*set_param)(void *inst, const char *key, const char *val);
    int (*get_param)(void *inst, const char *key, char *buf, int buf_len);
    void (*render)(void *inst, int16_t *out_lr, int frames);
    void (*process)(void *inst, const int16_t *in_lr, int16_t *out_lr, int frames);
} mpc_engine_t;

/* The catalog lives at the OpenMPC org's Pages site; the old address keeps serving the same file for managers that only know it,
 * and is the fallback here when the new one can't be reached or read. Tests set CATALOG_URL to a file:// fixture, and then get no
 * fallback unless they set CATALOG_URL_FALLBACK too (so an offline test never reaches the network). */
#ifndef CATALOG_URL
#define CATALOG_URL "https://open-mpc.github.io/catalog.json"
#ifndef CATALOG_URL_FALLBACK
#define CATALOG_URL_FALLBACK "https://sd88me.github.io/mpc-vst-plugins/catalog.json"
#endif
#endif
#ifndef CATALOG_URL_FALLBACK
#define CATALOG_URL_FALLBACK ""
#endif
/* the device patches list (catalog/patches.json) is published beside the catalog */
#ifndef PATCHES_URL
#define PATCHES_URL "https://open-mpc.github.io/patches.json"
#ifndef PATCHES_URL_FALLBACK
#define PATCHES_URL_FALLBACK "https://sd88me.github.io/mpc-vst-plugins/patches.json"
#endif
#endif
#ifndef PATCHES_URL_FALLBACK
#define PATCHES_URL_FALLBACK ""
#endif
/* The version of this build, shown on the ABOUT page. The release workflow fails when its version input differs from this. */
#ifndef PM_VERSION
#define PM_VERSION "2.5.1"
#endif
/* The thumbnail pack for this release (DESIGN 6c): an index and a zip on its GitHub release, rebuilt by .github/workflows/thumbs.yml when the
 * catalog gains screenshots. Tests set both to file:// fixtures. */
#define SHOT_CAP 1023   /* r<N>_shot: "none" + 1023; d_shot: "hidden", "none" + 1023 (vst/shots.py CAP) */
#ifndef THUMBS_URL
#define THUMBS_URL "https://github.com/open-mpc/plugin-manager/releases/download/plugin-manager-g2-v" PM_VERSION "/thumbs-pack.json"
#endif
#ifndef THUMBS_ZIP_URL
#define THUMBS_ZIP_URL "https://github.com/open-mpc/plugin-manager/releases/download/plugin-manager-g2-v" PM_VERSION "/thumbs-pack.zip"
#endif
#define WORK "/tmp/openmpc-pm"
/* External Plugin Support is off, or on with the Enhancements master switch off: MPC lists no plugins either way. vst2: 0 none, 1 off, 2 on; enh: same for Enhancements.Enabled */
#define ENH_OFF(d) ((d)->vst2 == 1 || ((d)->vst2 == 2 && (d)->enh == 1))
#define MAXPKG 1024   /* cards kept: the catalog (272 plugins on 2026-11-17), then local zips and unregistered folders; what does not fit is logged */
#define ROWS_DEFAULT 5   /* plugin cards per page: the plugin's screen; the mode-slot page (page.c) can ask for up to 9 ("rows") */
#define ROWS_MAX 9
#ifndef ADDINS_DIR
#define ADDINS_DIR "/data/mpc-addins"   /* one folder per addin id, as mpc-vst-plugins' addin installer lays them out */
#endif
#ifndef FS_ANY
#define FS_ANY 0   /* tests: accept the container's overlay filesystem as internal storage */
#endif

typedef struct {
    char id[48], name[48], author[32], kind[16], dist[16], latest[24], url[512], sha[72];
    char style[32], tags[96], channel[16], cpu[8], tested[48];   /* the card's badges and meta line */
    char summary[720];    /* the detail view's text */
    char min_os[12];      /* the catalog's "min_os" ("3.10.1"): the author supports only that MPC OS and later (hidden on older unless installed) */
    int closed;           /* a free closed-source plugin: from catalog-closed.json, or its mpc-plugin.json says "source": "closed" */
    char flags[100];      /* closed: what the binary asks the system for ("network, runs programs"), "" nothing found */
    int flagged;          /* closed: the catalog listed flags (a local zip or a missing catalog says nothing about them) */
    char devices[96];     /* the catalog's "devices" ("|mpc-sample|"): empty = any device; else only these (hidden elsewhere unless installed) */
    char alltags[200];    /* every tag, as "|a|b|" (tag search, the detail view's tag buttons) */
    char date[12], cpu_pct[12], whatsnew[480];   /* the latest version's release date, CPU p99, What's new */
    char updated[12], first[12];   /* last release (catalog "updated"), first release: the sort orders */
    int downloads, nver, wn_kind;   /* wn_kind: 1 notes, 2 "First release."/"No release notes." */
    char *notes, *about;  /* while parsing only: the chosen version's release notes and manifest "about" */
    char *vnotes, *vabout;   /* while parsing only: the same for the version being read */
    long long size;
    char installed[24];   /* "" not installed, "?" installed (version unknown), else the version */
    char synths[200];     /* the Synths folder it is installed in; an addin: its own folder under ADDINS_DIR */
    int ufiles;           /* its mpc-plugin.json declares user_files (ROMs the user adds): the web page offers them */
    char folder[256];     /* its plugin folder (the .so's), "" not installed: the web page's ROM upload writes in it */
    char uids[4][16];     /* build-yourself components' VST uids (catalog "components") */
    int legacy;           /* registered, but not from a plugin folder (old /sdcard/vst layout); an addin folder
                           * without uninstall.sh (made by hand): either is updated in place, not removed */
    int queued;           /* 0, Q_INSTALL, Q_REMOVE, Q_REGISTER */
    int orphan;           /* 1 + its index in device_t.orphan: a folder MPC does not list (the card offers REGISTER) */
    char dir[256];        /* unpacked package (install.sh / uninstall.sh), set while preparing */
} pkg_t;
enum { Q_INSTALL = 1, Q_REMOVE = 2, Q_REGISTER = 3 };
enum { J_NONE, J_REFRESH, J_PREPARE, J_LAUNCH, J_PATCH, J_PAPPLY };

typedef struct device device_t;
typedef struct {   /* PATCHES: one entry of patches.json (a change to MPC itself, run from a script) and what its `status` said */
    char id[40], title[100], summary[400], author[32], os[200], arch[40], backup[120], modifies[160], url[400], sha[72];
    int restarts, reversible;
    char also[200];              /* also_installs: "<arch>=<id>, <id>;..." (patches installed first on that CPU; see pt_companions) */
    int checked, supported;      /* `status` was run: state/reason below; supported = the script's supported=1 */
    char state[20], reason[100];
} patch_t;
typedef struct { char name[96], info[200], state[200], path[200]; int bar, vis, usable, dflt, pick, cand; } locrow_t;   /* LOCATIONS: one drive */
typedef struct {
    pthread_t th;
    pthread_mutex_t mu;
    pthread_cond_t cv;
    int quit, job, busy, ready;   /* ready: a prepared apply.sh waits for the second APPLY press */
    int prepq;                    /* APPLY was pressed while the catalog was being refreshed: prepare when that ends */
    pkg_t pkg[MAXPKG];
    int npkg, page, sel, menu;    /* sel, menu: pkg indexes (-1 none); menu = the card showing Reinstall/Remove */
    char detail[48];              /* the plugin in the detail view (its id: pkg indexes change on a refresh), "" the list */
    char tag[32];                 /* tag search (a tag tapped in the detail view), "" none */
    unsigned vis_rev;             /* visible()'s cache: the rev it was worked out at (+1, so 0 = none), its list */
    int vis_n, vis_idx[MAXPKG];
    int confirm;                  /* the restart prompt is open (the second APPLY); only shown while ready */
    char cwarn[48];               /* the closed-source warning is open for this plugin's id ("" none): INSTALL queues it, CANCEL nothing */
    long long theme_t, tap_t;     /* ms of the last accepted theme press / button press (monotonic) */
    long long apply_watch; time_t apply_since;   /* after an apply was launched: until when to watch for its result (monotonic ms, 0: not watching), and when it began */
    int retry_n; long long retry_at;   /* the catalog could not be reached: tries made on their own, and when the next one is due (monotonic ms, 0: none) */
    char tap_key[32];             /* the button of that press */
    long long kb_t;               /* ms of the last accepted keyboard key (monotonic) */
    char kb_key[16];              /* that key */
    int theme_app;   /* this engine is the Plugin Manager app's daemon: its skins are the runtime copies pm-app-start.sh unpacks, beside PM_PAGE_SKIN */
    int theme, theme_applied, theme_can;   /* 0 dark, 1 light: the one wanted, the one in `Plugin Skins` at MPC's start, and whether the folder holds both skins */
    char own[300];                /* this plugin's own folder (its skins live there) */
    int wsel, wsel_on, wsel_idle, wsel_half;   /* wsel_half: the Q-Links take two ticks per card (one felt touchy): the parameter counts half cards */
    int qpage_idle, qpage_half;   /* Q-Link 2 (qpage): the page, two ticks per page */            /* the data wheel's highlighted card (a position in the visible list) and whether the wheel has been used (#11) */
    int theme_seen, theme_boot;   /* theme_init ran once; the wanted theme differed from the skin in place at that first start (an update brings the packaged skin) */
    int tsel, reprompt;           /* which usable location new installs go to; CHANGE re-prepares and reopens the prompt */
    int sort;                     /* 0 last updated, 1 newest (first release), 2 most downloaded, 3 name */
    char azf;                     /* the A-Z filter: 0 none, '#' or 'A'..'Z' (the first letter or digit of the name) */
    int menu_open;                /* the header's dropdown that is open: 0 none, 1 filter, 2 sort, 3 drive, 4 A-Z, 5 source */
    int srcf;                     /* the source filter: 0 all, 1 open source, 2 closed source (not saved) */
    int kb;                       /* the search keyboard is open */
    char q[28];                   /* the search (typed on the drawn keyboard), "" none */
    int tab, kindf;               /* 0 discover, 1 installed, 2 updates; 0 all, 1 instruments, 2 effects, 3 addins */
    int online, loaded, failed;   /* catalog reachable; ever loaded; the last APPLY failed (offer RETRY) */
    char tpick[260];              /* a drive pick that could not be saved (a full settings drive): it holds in memory until it can be */
    int sticky, status_kind;      /* status set by the worker or an action (else the queue summary); 0 ok, 1 warn, 2 error */
    int downloading;
    float progress, disk_used;
    char disk_free[32];
    unsigned rev;   /* bumped whenever the worker changes text, polled by the wrapper as "display_rev" */
    char status[160];
    char fetch_err[120];   /* the last failed download's reason (libcurl's words), shown when a download gives up */
    device_t *dev;   /* probed by the worker on each refresh */
    int clearcache;   /* SETTINGS: empty MPC's image cache at the next APPLY (it can only be emptied while MPC is stopped) */
    struct { long long rev, size; int ids, nnew, files; char sha[72]; } tp;   /* the thumbnail pack offered for PM_VERSION (rev 0: none) */
    long long tp_have;   /* the lowest pack revision its targets have (<own>/Plugin Skins/.thumbs-rev, <APP_DIR>/thumbs/rev; 0: as released) */
    int tp_plug, tp_app; /* the pack's targets here: this plugin's two theme skins; the Plugin Manager app's pack store (tp_targets) */
    int thumbsq;         /* SETTINGS / web page: put the pack into the skins at the next APPLY */
    int reenable;   /* "turn External Plugin Support back on" is queued: APPLY sets Enhancements.Enabled and Enhancements.VST2Support to 1 in MPC.settings (MPC stopped) */
    int migrate, migrate_seen;   /* MPC OS 3.10.1: "move to VST2 Plugins" is queued; it was offered once this session (cleared, it stays off) */
    pthread_t web;   /* the local web page (web.c) */
    int web_on;
    patch_t pt[8]; int npt, ptpage, ptidx, ptact, ptconf, ptweb; long long ptconf_t;   /* PATCHES; ptact: 1 apply, 2 undo (the job); ptconf: 1 + index*2 + undo of the row waiting for its second tap; ptweb: the same code for a patch the web page asked for, kept until the screen's tap (or CANCEL on the page) */
       /* PATCHES: the list (loaded on each refresh), the page shown (3 per page), the one being checked */
    int show_beta, web_pref;        /* SETTINGS (saved in <base>/.openmpcpm-settings): list beta plugins in Discover, serve the web page */
    int bg_on, bg_run, bg_avail;    /* SETTINGS: the always-on background server — installed (device script + binary present); its daemon running; and whether this build ships the payload (aarch64/Gen2) */
    char regq[4][200]; int nregq;   /* LOCATIONS: drives queued for REGISTER (a Synths folder to add to MPC.settings at APPLY) */
    locrow_t locs[16]; int nlocs, locpage;   /* LOCATIONS rows (built by the worker on each refresh), the page shown (4 per page) */
    int rows;                       /* plugin cards per page (ROWS_DEFAULT; the daemon's mode-slot page sets "rows") */
} mgr_t;

/* ---- small helpers ---- */

enum { OK, WARN, ERR };

static void vsay(mgr_t *m, int kind, const char *fmt, va_list ap) {   /* called with mu held */
    vsnprintf(m->status, sizeof m->status, fmt, ap);
    m->status_kind = kind;
    m->sticky = 1;
    m->rev++;
}

static void say_locked(mgr_t *m, int kind, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsay(m, kind, fmt, ap);
    va_end(ap);
}

static void say(mgr_t *m, int kind, const char *fmt, ...) {
    va_list ap;
    pthread_mutex_lock(&m->mu);
    va_start(ap, fmt);
    vsay(m, kind, fmt, ap);
    va_end(ap);
    pthread_mutex_unlock(&m->mu);
}

static void logf_(const char *fmt, ...) {
    FILE *f = fopen(WORK "/manager.log", "a");
    if (!f) return;
    va_list ap;
    va_start(ap, fmt);
    vfprintf(f, fmt, ap);
    va_end(ap);
    fputc('\n', f);
    fclose(f);
}

static int is_dir(const char *p) { struct stat st; return stat(p, &st) == 0 && S_ISDIR(st.st_mode); }
static int is_file(const char *p) { struct stat st; return stat(p, &st) == 0 && S_ISREG(st.st_mode); }
static int is_addin(const pkg_t *p) { return !strcmp(p->kind, "addin"); }
/* the addin's folder name: its id, without the "local-" of a local zip's card (the installer refuses any other folder) */
static const char *addin_id(const pkg_t *p) { return !strncmp(p->id, "local-", 6) ? p->id + 6 : p->id; }
static int safe(const char *s) { return !strpbrk(s, "'\\\n`$"); }   /* fits in a single-quoted shell word */
/* s as the inside of a single-quoted shell word ('...'): a ' becomes '\'' (a maker name like L'Cronx). "" if it has a newline or does not fit. */
static const char *shq(const char *s, char *out, size_t n) {
    size_t o = 0;
    out[0] = 0;
    for (; *s; s++) {
        if (*s == '\n' || o + 5 >= n) { out[0] = 0; return out; }
        if (*s == '\'') { memcpy(out + o, "'\\''", 4); o += 4; } else out[o++] = *s;
    }
    out[o] = 0;
    return out;
}

/* A child with MPC's LD_PRELOAD and the rest of its environment dropped; output goes to the log. */
static int run(char *const argv[]) {
    static char *const env[] = {"PATH=/usr/sbin:/usr/bin:/sbin:/bin", "HOME=/root", NULL};
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_addopen(&fa, 1, WORK "/manager.log", O_WRONLY | O_CREAT | O_APPEND, 0644);
    posix_spawn_file_actions_adddup2(&fa, 1, 2);
    pid_t pid;
    int rc = posix_spawnp(&pid, argv[0], &fa, NULL, argv, env);
    posix_spawn_file_actions_destroy(&fa);
    if (rc != 0) { logf_("spawn %s: %s", argv[0], strerror(rc)); return -1; }
    int st;
    while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
    return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

static int sh(const char *cmd) { char *argv[] = {"/bin/sh", "-c", (char *)cmd, NULL}; return run(argv); }

/* ---- HTTPS through the system libcurl ---- */

typedef void CURL;
static struct {
    int tried, ok;
    CURL *(*init)(void);
    int (*setopt)(CURL *, int, ...);
    int (*perform)(CURL *);
    void (*cleanup)(CURL *);
    const char *(*strerror)(int);
} cu;
enum { CU_WRITEDATA = 10001, CU_URL = 10002, CU_USERAGENT = 10018, CU_CAINFO = 10065, CU_WRITEFUNCTION = 20011,
       CU_XFERINFOFUNCTION = 20219, CU_XFERINFODATA = 10057, CU_NOPROGRESS = 43, CU_FAILONERROR = 45,
       CU_FOLLOWLOCATION = 52, CU_CONNECTTIMEOUT = 78, CU_LOW_SPEED_LIMIT = 19, CU_LOW_SPEED_TIME = 20, CU_RESUME_FROM_LARGE = 30116 };

static int curl_load(void) {
    if (cu.tried) return cu.ok;
    cu.tried = 1;
    void *h = dlopen("libcurl.so.4", RTLD_NOW | RTLD_LOCAL);
    if (!h) return 0;
    cu.init = (CURL * (*)(void)) dlsym(h, "curl_easy_init");
    cu.setopt = (int (*)(CURL *, int, ...))dlsym(h, "curl_easy_setopt");
    cu.perform = (int (*)(CURL *))dlsym(h, "curl_easy_perform");
    cu.cleanup = (void (*)(CURL *))dlsym(h, "curl_easy_cleanup");
    cu.strerror = (const char *(*)(int))dlsym(h, "curl_easy_strerror");
    cu.ok = cu.init && cu.setopt && cu.perform && cu.cleanup && cu.strerror;
    return cu.ok;
}

typedef struct { char *buf; size_t len, cap; FILE *f; } sink_t;

static size_t on_data(char *p, size_t sz, size_t n, void *ud) {
    sink_t *s = ud;
    size_t k = sz * n;
    if (s->f) return fwrite(p, 1, k, s->f);
    if (s->len + k + 1 > s->cap) {
        size_t cap = (s->len + k + 1) * 2;
        char *b = realloc(s->buf, cap);
        if (!b) return 0;
        s->buf = b, s->cap = cap;
    }
    memcpy(s->buf + s->len, p, k);
    s->len += k;
    s->buf[s->len] = 0;
    return k;
}

typedef struct { mgr_t *m; const char *label; long long base; int pct; } prog_t;

/* the footer's progress bar and status line, once per percent */
static int on_progress(void *ud, long long total, long long now, long long ut, long long un) {
    prog_t *g = ud;
    (void)ut, (void)un;
    if (g->label && total > 0) {
        int pct = (int)((g->base + now) * 100 / (g->base + total));
        if (pct != g->pct) {
            g->pct = pct;
            pthread_mutex_lock(&g->m->mu);
            g->m->progress = pct / 100.0f;
            say_locked(g->m, OK, "Downloading %s  \xc2\xb7  %d%%  \xc2\xb7  then checking its sha256", g->label, pct);
            pthread_mutex_unlock(&g->m->mu);
        }
    }
    return g->m->quit;   /* non-zero aborts the transfer when the plugin is removed */
}

/* to memory (s->f NULL) or to a file, resuming from byte `from`; 0 on success */
static int fetch_from(mgr_t *m, const char *url, sink_t *s, const char *label, long long from) {
    prog_t g = {m, label, from, -1};
    if (!curl_load()) { logf_("libcurl.so.4 not available"); return -1; }
    CURL *c = cu.init();
    if (!c) return -1;
    cu.setopt(c, CU_URL, url);
    cu.setopt(c, CU_FOLLOWLOCATION, 1L);
    cu.setopt(c, CU_FAILONERROR, 1L);
    cu.setopt(c, CU_USERAGENT, "mpc-plugin-manager/0.1");
    if (is_file("/etc/ssl/certs/ca-certificates.crt")) cu.setopt(c, CU_CAINFO, "/etc/ssl/certs/ca-certificates.crt");
    cu.setopt(c, CU_CONNECTTIMEOUT, 15L);
    cu.setopt(c, CU_LOW_SPEED_LIMIT, 100L);
    cu.setopt(c, CU_LOW_SPEED_TIME, 60L);
    if (from > 0) cu.setopt(c, CU_RESUME_FROM_LARGE, (long long)from);
    cu.setopt(c, CU_WRITEFUNCTION, on_data);
    cu.setopt(c, CU_WRITEDATA, s);
    cu.setopt(c, CU_NOPROGRESS, 0L);
    cu.setopt(c, CU_XFERINFOFUNCTION, on_progress);
    cu.setopt(c, CU_XFERINFODATA, &g);
    int rc = cu.perform(c);
    if (rc) {
        logf_("fetch %s: %s", url, cu.strerror(rc));
        snprintf(m->fetch_err, sizeof m->fetch_err, "%s", cu.strerror(rc));
    }
    cu.cleanup(c);
    return rc ? -1 : 0;
}

static int fetch(mgr_t *m, const char *url, sink_t *s) { return fetch_from(m, url, s, NULL, 0); }

static int sha_ok(const char *sha, const char *path) {
    char cmd[700];
    snprintf(cmd, sizeof cmd, "echo '%s  %s' | sha256sum -c -", sha, path);
    return is_file(path) && sh(cmd) == 0;
}

/* Download to path until its sha256 matches: a kept zip that already matches is reused, a broken transfer resumes
 * where it stopped, a wrong file starts over. 0 on success. */
static int download(mgr_t *m, const pkg_t *p, const char *path) {
    m->fetch_err[0] = 0;
    for (int attempt = 1; attempt <= 4 && !m->quit; attempt++) {
        if (sha_ok(p->sha, path)) return 0;
        struct stat st;
        long long have = attempt > 1 && stat(path, &st) == 0 ? (long long)st.st_size : 0;
        if (attempt > 1) say(m, WARN, "%s: connection stalled  \xc2\xb7  resuming, retry %d/3", p->name, attempt - 1);
        sink_t s = {0};
        s.f = fopen(path, have ? "ab" : "wb");
        if (!s.f) { snprintf(m->fetch_err, sizeof m->fetch_err, "cannot write %s: %s", path, strerror(errno)); return -1; }
        int rc = fetch_from(m, p->url, &s, p->name, have);
        fclose(s.f);
        if (rc == 0 && !sha_ok(p->sha, path)) { snprintf(m->fetch_err, sizeof m->fetch_err, "the file did not match its checksum"); unlink(path); }   /* complete but wrong (a server that ignored the range) */
        else if (rc == 0) return 0;
    }
    return -1;
}

/* ---- just enough JSON for catalog.json ---- */

static const char *ws(const char *p) { while (*p == ' ' || *p == '\n' || *p == '\r' || *p == '\t') p++; return p; }

/* p at '"'; returns past the closing quote. \uXXXX becomes UTF-8 (surrogate pairs: '?'); \n a space, or kept with nl */
static const char *jstr_nl(const char *p, char *out, size_t n, int nl) {
    size_t k = 0;
    if (*p != '"') return NULL;
    for (p++; *p && *p != '"'; p++) {
        char c = *p, u8[4];
        int len = 1;
        u8[0] = c;
        if (c == '\\') {
            c = *++p;
            if (!c) return NULL;
            u8[0] = c == 'n' ? (nl ? '\n' : ' ') : c == 't' || c == 'r' ? ' ' : c;
            if (c == 'u') {
                unsigned cp = 0;
                for (int i = 0; i < 4; i++) {
                    char h = *++p;
                    if (!h) return NULL;
                    cp = cp * 16 + (h >= 'a' ? h - 'a' + 10 : h >= 'A' ? h - 'A' + 10 : h - '0');
                }
                if (cp < 0x80) u8[0] = (char)cp;
                else if (cp < 0x800) { u8[0] = (char)(0xc0 | cp >> 6); u8[1] = (char)(0x80 | (cp & 63)); len = 2; }
                else if (cp >= 0xd800 && cp < 0xe000) u8[0] = '?';
                else { u8[0] = (char)(0xe0 | cp >> 12); u8[1] = (char)(0x80 | (cp >> 6 & 63)); u8[2] = (char)(0x80 | (cp & 63)); len = 3; }
            }
        }
        if (out && k + len < n) { memcpy(out + k, u8, len); k += len; }
        else if (out) n = k + 1;   /* full: drop the rest, never half a character */
    }
    if (out && n) out[k] = 0;
    return *p == '"' ? p + 1 : NULL;
}
static const char *jstr(const char *p, char *out, size_t n) { return jstr_nl(p, out, n, 0); }

static const char *jskip(const char *p) {
    p = ws(p);
    if (*p == '"') return jstr(p, NULL, 0);
    if (*p == '{' || *p == '[') {
        char close = *p == '{' ? '}' : ']';
        p = ws(p + 1);
        if (*p == close) return p + 1;
        for (;;) {
            if (close == '}') { p = jstr(ws(p), NULL, 0); if (!p) return NULL; p = ws(p); if (*p++ != ':') return NULL; }
            p = jskip(p);
            if (!p) return NULL;
            p = ws(p);
            if (*p == ',') { p++; continue; }
            return *p == close ? p + 1 : NULL;
        }
    }
    while (*p && !strchr(",}] \n\r\t", *p)) p++;
    return p;
}

/* Iterate an object: calls f(key, value_ptr, ud) for each member; f returns past the value (or NULL to skip it). */
typedef const char *(*member_fn)(const char *key, const char *v, void *ud);
static const char *jobject(const char *p, member_fn f, void *ud) {
    char key[64];
    p = ws(p);
    if (*p != '{') return NULL;
    p = ws(p + 1);
    if (*p == '}') return p + 1;
    for (;;) {
        p = jstr(ws(p), key, sizeof key);
        if (!p) return NULL;
        p = ws(p);
        if (*p++ != ':') return NULL;
        p = ws(p);
        const char *q = f(key, p, ud);
        p = q ? q : jskip(p);
        if (!p) return NULL;
        p = ws(p);
        if (*p == ',') { p++; continue; }
        return *p == '}' ? p + 1 : NULL;
    }
}

#define NOTES_MAX 4096   /* release notes kept per version while parsing (What's new is near the top) */
typedef struct { char version[24], url[512], sha[72], channel[16], cpu[8], cpu_pct[12], tested[48], date[12];
                 long long size; int yanked; char *notes, *about;
                 struct { char url[512], sha[72]; long long size; } as[2]; int has_assets;
                 char flags[100]; int flagged; } ver_t;   /* as[0] armv7, as[1] aarch64 */
typedef struct { char s[48]; } str_t;
typedef struct { char verdict[8], pct[12]; } cpu_t;

static const char *cpu_member(const char *k, const char *v, void *ud) {
    cpu_t *c = ud;
    if (*v == '"' && !strcmp(k, "verdict")) return jstr(v, c->verdict, sizeof c->verdict);
    if (!strcmp(k, "p99_pct") && ((*v >= '0' && *v <= '9') || *v == '.')) snprintf(c->pct, sizeof c->pct, "%.1f%%", atof(v));
    return NULL;
}
static const char *about_member(const char *k, const char *v, void *ud) {
    return *v == '"' && !strcmp(k, "about") ? jstr_nl(v, (char *)ud, NOTES_MAX, 1) : NULL;
}
static const char *device_member(const char *k, const char *v, void *ud) {
    return *v == '"' && !strcmp(k, "device") ? jstr(v, ((str_t *)ud)->s, sizeof ((str_t *)ud)->s) : NULL;
}

/* the zip for this device: a Gen2 (aarch64) MPC takes the "aarch64" asset, anything else the "armv7" one */
static int want_asset(void) {
    struct utsname u;
    const char *a = getenv("PM_ARCH");   /* tests: pretend to be this machine */
    return a ? !strcmp(a, "aarch64") : uname(&u) == 0 && !strcmp(u.machine, "aarch64");
}
typedef struct { char url[512], sha[72]; long long size; } asset_t;
static const char *asset_member(const char *k, const char *v, void *ud) {
    asset_t *a = ud;
    if (*v == '"' && !strcmp(k, "url")) return jstr(v, a->url, sizeof a->url);
    if (*v == '"' && !strcmp(k, "sha256")) return jstr(v, a->sha, sizeof a->sha);
    if (!strcmp(k, "size") && *v >= '0' && *v <= '9') { a->size = atoll(v); return NULL; }
    return NULL;
}
static const char *assets_member(const char *k, const char *v, void *ud) {
    ver_t *x = ud;
    int i = !strcmp(k, "aarch64") ? 1 : !strcmp(k, "armv7") ? 0 : -1;
    if (i < 0 || *v != '{') return NULL;
    asset_t a = {{0}, {0}, 0};
    const char *q = jobject(v, asset_member, &a);
    snprintf(x->as[i].url, sizeof x->as[i].url, "%s", a.url);
    snprintf(x->as[i].sha, sizeof x->as[i].sha, "%s", a.sha);
    x->as[i].size = a.size;
    return q;
}

static const char *ver_member(const char *k, const char *v, void *ud) {
    ver_t *x = ud;
    if (!strcmp(k, "assets") && *v == '{') { x->has_assets = 1; return jobject(v, assets_member, x); }
    if (!strcmp(k, "channel") && *v == '"') return jstr(v, x->channel, sizeof x->channel);
    if (!strcmp(k, "size") && *v >= '0' && *v <= '9') { x->size = atoll(v); return NULL; }
    if (!strcmp(k, "cpu") && *v == '{') {   /* the bench verdict (PASS, WARN or FAIL) and p99 load */
        cpu_t t = {{0}, {0}};
        const char *q = jobject(v, cpu_member, &t);
        snprintf(x->cpu, sizeof x->cpu, "%s", t.verdict);
        snprintf(x->cpu_pct, sizeof x->cpu_pct, "%s", t.pct);
        return q;
    }
    if (!strcmp(k, "date") && *v == '"') return jstr(v, x->date, sizeof x->date);
    if (!strcmp(k, "notes") && *v == '"' && x->notes) return jstr_nl(v, x->notes, NOTES_MAX, 1);
    if (!strcmp(k, "manifest") && *v == '{' && x->about) return jobject(v, about_member, x->about);
    if (!strcmp(k, "tested") && *v == '[') {   /* devices it was tested on: the first one */
        const char *q = ws(v + 1);
        while (q && *q == '{') {
            str_t t = {{0}};
            q = jobject(q, device_member, &t);
            if (q && !x->tested[0]) snprintf(x->tested, sizeof x->tested, "%s", t.s);
            q = q ? ws(q) : NULL;
            if (q && *q == ',') q = ws(q + 1);
        }
        return q && *q == ']' ? q + 1 : NULL;
    }
    if (!strcmp(k, "flags") && *v == '[') {   /* closed source: ["network", "runs programs"] */
        const char *q = ws(v + 1);
        x->flagged = 1;
        while (q && *q == '"') {
            char t[40];
            q = jstr(q, t, sizeof t);
            if (q && strlen(x->flags) + strlen(t) + 3 < sizeof x->flags)
                snprintf(x->flags + strlen(x->flags), sizeof x->flags - strlen(x->flags), "%s%s", x->flags[0] ? ", " : "", t);
            q = q ? ws(q) : NULL;
            if (q && *q == ',') q = ws(q + 1);
        }
        return q && *q == ']' ? q + 1 : NULL;
    }
    if (!strcmp(k, "version")) return jstr(v, x->version, sizeof x->version);
    if (!strcmp(k, "url")) return jstr(v, x->url, sizeof x->url);
    if (!strcmp(k, "sha256")) return jstr(v, x->sha, sizeof x->sha);
    if (!strcmp(k, "yanked")) { x->yanked = !strncmp(v, "true", 4); return NULL; }
    return NULL;
}

typedef struct { char uid[16]; } comp_t;
static const char *comp_member(const char *k, const char *v, void *ud) {
    return *v == '"' && !strcmp(k, "uid") ? jstr(v, ((comp_t *)ud)->uid, sizeof ((comp_t *)ud)->uid) : NULL;
}

/* "MdOn" (a 4-character VST id, as the catalog writes it) -> "4d644f6e" (as MPC.settings writes it) */
static void uid_hex(const char *u, char *out) {
    out[0] = 0;
    if (strlen(u) == 4) snprintf(out, 16, "%02x%02x%02x%02x", (unsigned char)u[0], (unsigned char)u[1], (unsigned char)u[2], (unsigned char)u[3]);
    else if (strlen(u) == 8) snprintf(out, 16, "%s", u);
}

static const char *pkg_member(const char *k, const char *v, void *ud) {
    pkg_t *x = ud;
    if (*v == '"') {
        if (!strcmp(k, "id")) return jstr(v, x->id, sizeof x->id);
        if (!strcmp(k, "name")) return jstr(v, x->name, sizeof x->name);
        if (!strcmp(k, "author")) return jstr(v, x->author, sizeof x->author);
        if (!strcmp(k, "kind")) return jstr(v, x->kind, sizeof x->kind);
        if (!strcmp(k, "distribution")) return jstr(v, x->dist, sizeof x->dist);
        if (!strcmp(k, "latest")) return x->url[0] ? NULL : jstr(v, x->latest, sizeof x->latest);   /* after "versions": the pick stands */
        if (!strcmp(k, "style")) return jstr(v, x->style, sizeof x->style);
        if (!strcmp(k, "min_os")) return jstr(v, x->min_os, sizeof x->min_os);
        if (!strcmp(k, "summary")) return jstr(v, x->summary, sizeof x->summary);
    }
    if (!strcmp(k, "downloads") && *v >= '0' && *v <= '9') { x->downloads = atoi(v); return NULL; }
    if (!strcmp(k, "updated") && *v == '"') return jstr(v, x->updated, sizeof x->updated);
    if (!strcmp(k, "tags") && *v == '[') {   /* the first two, for the meta line */
        const char *q = ws(v + 1);
        for (int c = 0; q && *q == '"'; c++) {
            char t[32];
            q = jstr(q, t, sizeof t);
            if (q && c < 2) snprintf(x->tags + strlen(x->tags), sizeof x->tags - strlen(x->tags), "%s%s", c ? "  \xc2\xb7  " : "", t);
            if (q && strlen(x->alltags) + strlen(t) + 2 < sizeof x->alltags)
                snprintf(x->alltags + strlen(x->alltags), sizeof x->alltags - strlen(x->alltags), "%s%s|", x->alltags[0] ? "" : "|", t);
            q = q ? ws(q) : NULL;
            if (q && *q == ',') q = ws(q + 1);
        }
        return q && *q == ']' ? q + 1 : NULL;
    }
    if (!strcmp(k, "devices") && *v == '[') {   /* the devices it is for; none listed = every device */
        const char *q = ws(v + 1);
        while (q && *q == '"') {
            char t[40];
            q = jstr(q, t, sizeof t);
            if (q && strlen(x->devices) + strlen(t) + 2 < sizeof x->devices)
                snprintf(x->devices + strlen(x->devices), sizeof x->devices - strlen(x->devices), "%s%s|", x->devices[0] ? "" : "|", t);
            q = q ? ws(q) : NULL;
            if (q && *q == ',') q = ws(q + 1);
        }
        return q && *q == ']' ? q + 1 : NULL;
    }
    if (!strcmp(k, "components") && *v == '[') {   /* build-yourself: the VST uids it installs */
        const char *p = ws(v + 1);
        for (int c = 0; *p != ']'; c++) {
            comp_t cp = {{0}};
            p = jobject(p, comp_member, &cp);
            if (!p) return NULL;
            if (c < 4) uid_hex(cp.uid, x->uids[c]);
            p = ws(p);
            if (*p == ',') p = ws(p + 1);
        }
        return p + 1;
    }
    if (!strcmp(k, "versions") && *v == '[') {
        /* The version to offer: "latest" if it came first; else (catalog.json lists "versions" first, newest first) the
         * newest stable one that isn't yanked, or the newest beta for a plugin with no stable release. */
        const char *p = ws(v + 1);
        if (*p == ']') return p + 1;
        for (;;) {
            ver_t ver = {0};
            ver.notes = x->vnotes;
            ver.about = x->vabout;
            if (ver.notes) ver.notes[0] = 0;
            if (ver.about) ver.about[0] = 0;
            p = jobject(p, ver_member, &ver);
            if (!p) return NULL;
            if (ver.has_assets) {   /* the zip for this device; none for it: nothing to install here (the top-level url is the armv7 one) */
                int w = want_asset();
                snprintf(ver.url, sizeof ver.url, "%s", ver.as[w].url);
                snprintf(ver.sha, sizeof ver.sha, "%s", ver.as[w].sha);
                if (ver.as[w].url[0]) ver.size = ver.as[w].size;
            }
            if (!ver.yanked) x->nver++;
            if (!ver.yanked && ver.date[0] && (!x->first[0] || strcmp(ver.date, x->first) < 0)) snprintf(x->first, sizeof x->first, "%s", ver.date);
            int pinned = x->latest[0] && !x->url[0], beta = !strcmp(ver.channel, "beta");
            if (!ver.yanked && ver.url[0] && (pinned ? !strcmp(ver.version, x->latest)
                                                     : !x->url[0] || (!strcmp(x->channel, "beta") && !beta))) {
                snprintf(x->url, sizeof x->url, "%s", ver.url);
                snprintf(x->sha, sizeof x->sha, "%s", ver.sha);
                snprintf(x->channel, sizeof x->channel, "%s", ver.channel);
                snprintf(x->cpu, sizeof x->cpu, "%s", ver.cpu);
                snprintf(x->tested, sizeof x->tested, "%s", ver.tested);
                snprintf(x->date, sizeof x->date, "%s", ver.date);
                snprintf(x->flags, sizeof x->flags, "%s", ver.flags);
                x->flagged = ver.flagged;
                snprintf(x->cpu_pct, sizeof x->cpu_pct, "%s", ver.cpu_pct);
                x->size = ver.size;
                snprintf(x->latest, sizeof x->latest, "%s", ver.version);
                if (x->notes && ver.notes) snprintf(x->notes, NOTES_MAX, "%s", ver.notes);
                if (x->about && ver.about) snprintf(x->about, NOTES_MAX, "%s", ver.about);
            }
            p = ws(p);
            if (*p == ',') { p = ws(p + 1); continue; }
            return *p == ']' ? p + 1 : NULL;
        }
    }
    return NULL;
}

/* Markdown (len bytes of in) as one plain line: no emphasis, code marks, headings or images; links as their text;
 * list items as "* "; newlines as spaces */
static void md_line(const char *in, int len, char *out, int n) {
    int k = 0, bol = 1;
    for (int i = 0; i < len && k < n - 4; i++) {
        char c = in[i];
        if (c == '\r') continue;
        if (c == '\n') { bol = 1; if (k && out[k - 1] != ' ') out[k++] = ' '; continue; }
        if (bol) {
            while (i < len && (in[i] == ' ' || in[i] == '#' || in[i] == '>')) i++;
            if (i + 1 < len && (in[i] == '-' || in[i] == '*') && in[i + 1] == ' ') { out[k++] = '\xe2'; out[k++] = '\x80'; out[k++] = '\xa2'; out[k++] = ' '; i += 2; }
            bol = 0;
            if (i >= len) break;
            c = in[i];
        }
        if (c == '!' && i + 1 < len && in[i + 1] == '[') {   /* an image: drop it */
            const char *e = memchr(in + i, ')', len - i);
            if (e) { i = (int)(e - in); continue; }
        }
        if (c == '[') {   /* [text](url): the text */
            const char *e = memchr(in + i, ']', len - i);
            if (e && e + 1 < in + len && e[1] == '(') {
                const char *u = memchr(e, ')', in + len - e);
                for (const char *t = in + i + 1; t < e && k < n - 4; t++) out[k++] = *t;
                if (u) { i = (int)(u - in); continue; }
            }
        }
        if (c == '*' || c == '`' || (c == '_' && i + 1 < len && in[i + 1] == '_')) continue;
        if (c == ' ' && k && out[k - 1] == ' ') continue;
        out[k++] = c;
    }
    while (k && out[k - 1] == ' ') k--;
    out[k] = 0;
}

static int line_is(const char *l, const char *word) {   /* a heading line whose text starts with word (any case) */
    if (*l != '#') return 0;
    while (*l == '#' || *l == ' ') l++;
    return !strncasecmp(l, word, strlen(word));
}

/* The detail view's "What's new": the release notes' "What's new" / "Changes" section; else, past the first release,
 * their first paragraph unless it just describes the plugin (the summary or the manifest's "about"); else
 * "First release." or "No release notes." (agreed 2026-10-05) */
static void whats_new(pkg_t *x) {
    const char *nt = x->notes ? x->notes : "";
    x->wn_kind = 2;
    x->whatsnew[0] = 0;
    for (const char *l = nt; *l; l = strchr(l, '\n') ? strchr(l, '\n') + 1 : l + strlen(l)) {
        if (line_is(l, "what") || line_is(l, "change")) {
            const char *b = strchr(l, '\n'), *e;
            if (!b) break;
            for (e = ++b; *e && !(*e == '#' && (e == b || e[-1] == '\n')); e++) {}
            md_line(b, (int)(e - b), x->whatsnew, sizeof x->whatsnew);
            if (x->whatsnew[0]) { x->wn_kind = 1; return; }
            break;
        }
    }
    if (x->nver > 1) {
        const char *b = nt, *e;
        for (;;) {   /* the first paragraph that isn't a heading or an image */
            while (*b == '\n' || *b == '\r' || *b == ' ') b++;
            if ((*b == '#' || *b == '!') && strchr(b, '\n')) { b = strchr(b, '\n'); continue; }
            break;
        }
        e = strstr(b, "\n\n");
        char para[480], about[480];
        md_line(b, e ? (int)(e - b) : (int)strlen(b), para, sizeof para);
        const char *ab = x->about ? x->about : "", *ae = strstr(ab, "\n\n");
        md_line(ab, ae ? (int)(ae - ab) : (int)strlen(ab), about, sizeof about);
        int cut = 60;
        if (para[0] && strncmp(para, x->summary, cut) && strncmp(para, about, cut)) {
            snprintf(x->whatsnew, sizeof x->whatsnew, "%s", para);
            x->wn_kind = 1;
            return;
        }
    }
    snprintf(x->whatsnew, sizeof x->whatsnew, "%s", x->nver > 1 ? "No release notes." : "First release.");
}

typedef struct { pkg_t *pkg; int n; } list_t;

static const char *top_member(const char *k, const char *v, void *ud) {
    list_t *l = ud;
    if (strcmp(k, "plugins") || *v != '[') return NULL;
    const char *p = ws(v + 1);
    if (*p == ']') return p + 1;
    char *notes = malloc(NOTES_MAX), *about = malloc(NOTES_MAX), *vnotes = malloc(NOTES_MAX), *vabout = malloc(NOTES_MAX);
    #define FREE_NOTES() (free(notes), free(about), free(vnotes), free(vabout))
    if (!notes || !about || !vnotes || !vabout) { FREE_NOTES(); return NULL; }
    for (;;) {
        pkg_t x;
        memset(&x, 0, sizeof x);
        x.notes = notes;
        x.about = about;
        x.vnotes = vnotes;
        x.vabout = vabout;
        notes[0] = about[0] = 0;
        p = jobject(p, pkg_member, &x);
        if (!p) { FREE_NOTES(); return NULL; }
        whats_new(&x);
        x.notes = x.about = x.vnotes = x.vabout = NULL;
        if (x.id[0] && l->n < MAXPKG) l->pkg[l->n++] = x;
        else if (x.id[0]) logf_("catalog: more than %d plugins, %s left out", MAXPKG, x.id);
        p = ws(p);
        if (*p == ',') { p = ws(p + 1); continue; }
        FREE_NOTES();
        #undef FREE_NOTES
        return *p == ']' ? p + 1 : NULL;
    }
}

typedef struct { char id[48], version[24], source[8], kind[8]; } manifest_t;
static const char *manifest_member(const char *k, const char *v, void *ud) {
    manifest_t *x = ud;
    if (*v == '"' && !strcmp(k, "id")) return jstr(v, x->id, sizeof x->id);
    if (*v == '"' && !strcmp(k, "version")) return jstr(v, x->version, sizeof x->version);
    if (*v == '"' && !strcmp(k, "source")) return jstr(v, x->source, sizeof x->source);
    if (*v == '"' && !strcmp(k, "kind")) return jstr(v, x->kind, sizeof x->kind);
    return NULL;
}

/* ---- the device: everything model-specific is read from it, nothing is assumed ---- */

/* Models differ in where plugins live (MPC One: /media/az01-internal/Synths, /sdcard is a stub on the full root fs;
 * Force: /sdcard/Synths), in what MPC preloads into its children, and possibly in their tools. So: install
 * locations come from MPC.settings' SynthContentLocations, filtered to internal, writable, exec-allowed filesystems;
 * what is installed comes from the pluginList-arm entries (uid, file=) and the mpc-plugin.json next to each .so;
 * missing tools are reported on screen and in WORK/device.txt, which testers attach to a report. */

typedef struct { char name[64], uid[16], file[256]; } entry_t;
typedef struct { char id[48], version[24], folder[256]; int removable; } addin_t;   /* an installed addin folder */
struct device {
    char model_id[48];   /* "mpc-live-iii": /proc/device-tree/model without "Akai Professional", lower case, dashes; "" when unknown (nothing is hidden) */
    char settings[200], base[200], state[220], arch[32], target[200], problem[24], keys[160], via[48];
    char loc[8][200];
    char uname[8][32];     /* their names in the drive menu: "Internal" or the drive's label (/media/<label>) */
    char usable[8][200];   /* the usable locations (bad_target() says nothing against them), internal drive first; the first is the default */
    int nusable;
    char addins[64];   /* ADDINS_DIR when its parent is a writable folder, else "" (no addin can be installed) */
    int nloc, nent, naddin, systemd_run, cgroup2;
    entry_t ent[256];
    struct { char folder[300], name[64], uid[16], file[320], entry[1500]; int inst; } orphan[8];   /* folders with a plugin-meta.xml and no entry */
    int norphan;
    addin_t addin[32];
    int enh;               /* Enhancements.Enabled, the master switch: 0 not in MPC.settings, 1 off, 2 on */
    int vst2;              /* MPC OS 3.10.1+: 0 no VST2 Support setting (older OS), 1 off, 2 on (Enhancements.VST2Support in MPC.settings) */
    char vst2dir[220];     /* "<drive of the target>/VST2 Plugins": where 3.10.1 looks for plugins (and where installs go while vst2 == 2) */
    char cand[8][200];     /* LOCATIONS: Synths folders on mounted drives MPC does not list (registered with REGISTER), cand[k] = "<mount>/Synths" */
    int ncand, hasloclist; /* hasloclist: MPC.settings has a SynthContentLocations element a Location can be added to */
    int nmove;             /* plugin folders in a usable Synths location with no copy in vst2dir yet */
    char vdrv[4][220], vname[4][32];   /* 3.10.1 with VST2 Support on: "<drive>/VST2 Plugins" on each writable drive (internal first), its name */
    int nvdrv;
};

static int on_path(const char *tool) {
    static const char *dirs[] = {"/usr/bin", "/bin", "/usr/sbin", "/sbin"};
    char p[64];
    for (int i = 0; i < 4; i++) {
        snprintf(p, sizeof p, "%s/%s", dirs[i], tool);
        if (access(p, X_OK) == 0) return 1;
    }
    return 0;
}

static char *slurp(const char *path, size_t max) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    char *b = malloc(max + 1);
    size_t n = b ? fread(b, 1, max, f) : 0;
    fclose(f);
    if (b) b[n] = 0;
    return b;
}

/* an attribute of one <PLUGIN .../> tag (tag..end, whitespace already flattened to spaces) */
static void attr(const char *tag, const char *end, const char *name, char *out, size_t n) {
    char pat[32];
    snprintf(pat, sizeof pat, " %s=\"", name);
    out[0] = 0;
    const char *p = strstr(tag, pat), *q;
    if (!p || p >= end) return;
    p += strlen(pat);
    if ((q = strchr(p, '"')) && q < end) snprintf(out, n, "%.*s", (int)(q - p), p);
}

/* /proc/mounts writes a space, tab, newline or backslash in a mount point as \040, \011, \012, \134 (a USB drive labelled "My HDD" is
 * /media/My\040HDD): decode it in place, or the drive never matches its own path (a user's MPC One, 2026-11-03: "/media is tmpfs"). */
static void mount_unescape(char *s) {
    char *o = s;
    for (const char *i = s; *i; ) {
        if (i[0] == '\\' && i[1] >= '0' && i[1] <= '3' && i[2] >= '0' && i[2] <= '7' && i[3] >= '0' && i[3] <= '7') {
            *o++ = (char)((i[1] - '0') * 64 + (i[2] - '0') * 8 + (i[3] - '0')); i += 4;
        } else *o++ = *i++;
    }
    *o = 0;
}

/* the filesystem a path is on, from /proc/mounts (longest matching mount point); why it can't hold a plugin, or NULL.
 * A plugin needs a mount that is read-write and not noexec, and that keeps its files: so there is no list of
 * allowed filesystems (Gen2's internal /nvme is exFAT, and a user's SD card may be too), only a few that lose or never
 * take files. Whether the drive can store symbolic links is a per-package question, asked at install time. */
static const char *bad_fs(const char *path, char *why, size_t n) {
#ifdef FS_ANY   /* tests: a fake /proc/mounts, since a container cannot mount a read-only or noexec drive */
    FILE *f = fopen(!access("/tmp/pm-mounts", R_OK) ? "/tmp/pm-mounts" : "/proc/mounts", "r");
#else
    FILE *f = fopen("/proc/mounts", "r");
#endif
    char dev[128], mnt[256], type[32], opts[512];
    size_t best = 0;
    int ok = 0;
    snprintf(why, n, "not on a mounted filesystem");
    while (f && fscanf(f, "%127s %255s %31s %511s %*d %*d", dev, mnt, type, opts) == 4) {
        mount_unescape(mnt);
        size_t l = strlen(mnt);
        if (strncmp(path, mnt, l) || (path[l] && path[l] != '/' && l > 1) || l < best) continue;
        best = l;
        char *o = opts;   /* "rw" as an option of its own, not the start of another word */
        int rw = !strncmp(o, "rw", 2) && (o[2] == ',' || !o[2]), exec = !strstr(opts, "noexec");
        int volatile_fs = !strcmp(type, "tmpfs") || !strcmp(type, "ramfs") || !strcmp(type, "devtmpfs") || !strcmp(type, "squashfs")
                          || !strcmp(type, "erofs") || !strcmp(type, "iso9660") || !strcmp(type, "cramfs");
        ok = rw && exec && !volatile_fs;
        snprintf(why, n, "%s is %s%s%s%s", mnt, type, rw ? "" : ", read-only", exec ? "" : ", noexec", volatile_fs ? ", not kept across restarts" : "");
    }
    if (f) fclose(f);
    return ok ? NULL : why;
}

/* Is the drive under `path` part of the device (eMMC, NVMe, a loop image of its storage) rather than something that can be pulled out (a USB stick,
 * the SD card: /dev/sd*, /dev/mmcblk1*)? The MPC One Gen2 has no /nvme: its internal Synths folder is /storage/Synths (loop0, exFAT; /synths is read-only), the SD card is /media/MPC. */
static int internal_device(const char *path) {
#ifdef FS_ANY
    FILE *f = fopen(!access("/tmp/pm-mounts", R_OK) ? "/tmp/pm-mounts" : "/proc/mounts", "r");
#else
    FILE *f = fopen("/proc/mounts", "r");
#endif
    char dev[128], mnt[256], type[32], opts[512], best_dev[128] = "";
    size_t best = 0;
    while (f && fscanf(f, "%127s %255s %31s %511s %*d %*d", dev, mnt, type, opts) == 4) {
        mount_unescape(mnt);
        size_t l = strlen(mnt);
        if (strncmp(path, mnt, l) || (path[l] && path[l] != '/' && l > 1) || l < best) continue;
        best = l;
        snprintf(best_dev, sizeof best_dev, "%s", dev);
    }
    if (f) fclose(f);
    return !strncmp(best_dev, "/dev/nvme", 9) || !strncmp(best_dev, "/dev/mmcblk0", 12) || !strncmp(best_dev, "/dev/loop", 9);
}

/* How many of MPC's Synths folders are refused only because their drive is full: the usual reason installing stops working on a
 * device that worked (the banner said "None of MPC's 1 Synths folders can take a plugin", which reads as a broken setup). */
static const char *bad_target(const char *path, char *why, size_t n);
static int full_locations(const device_t *d) {
    int k = 0;
    char why[200];
    for (int i = 0; i < d->nloc; i++) {
        const char *bad = bad_target(d->loc[i], why, sizeof why);
        k += bad && !strncmp(bad, "under ", 6);
    }
    return k;
}

/* The banner and the status line for a `problem` (short: the banner is 590 px of 23 px text): what is wrong, in plain words. The reasons per
 * location are in device.txt. */
static void problem_words(const device_t *d, char *out, size_t n) {
    const char *p = d->problem;
    if (!strcmp(p, "No MPC.settings")) snprintf(out, n, "No MPC.settings found: nothing can be installed");
    else if (!strcmp(p, "No install location") && !d->nloc) snprintf(out, n, "MPC lists no Synths folder to install into");
    else if (!strcmp(p, "No install location") && full_locations(d)) snprintf(out, n, "Drive full (under 64 MB free): remove something to install");
    else if (!strcmp(p, "No install location")) snprintf(out, n, "None of MPC's %d Synths folders can take a plugin", d->nloc);
    else if (!strncmp(p, "No ", 3)) snprintf(out, n, "This MPC lacks %s, which the manager needs", p + 3);
    else snprintf(out, n, "%s", p);
}

/* why a Synths folder can't take a plugin (.so), or NULL if it can */
static const char *bad_target(const char *path, char *why, size_t n) {
    char loc[200], parent[200];
    struct statvfs sv;
    snprintf(loc, sizeof loc, "%s", path);
    for (size_t l = strlen(loc); l > 1 && loc[l - 1] == '/'; ) loc[--l] = 0;
    snprintf(parent, sizeof parent, "%s", loc);
    char *slash = strrchr(parent, '/');
    if (slash && slash != parent) *slash = 0;
    const char *leaf = strrchr(loc, '/');   /* plugin folders go in a Synths folder, never Akai's Expansions content */
    if (!leaf || strcmp(leaf, "/Synths")) return "not a Synths folder";
    if (!strncmp(loc, "/usr/", 5)) return "factory content";
    if (!safe(loc) || strchr(loc, '&') || strchr(loc, '|')) return "unsupported characters";
    const char *at = is_dir(loc) ? loc : parent;
    if (!is_dir(at)) return "missing";
    if (bad_fs(at, why, n)) return why;
    if (statvfs(at, &sv) || (unsigned long long)sv.f_bavail * sv.f_frsize < 64ull << 20) return "under 64 MB free";
    return NULL;
}

static int folder_id(const char *p, dev_t *dv, ino_t *in, int *made) {
    struct stat st;
    char par[200];
    *made = stat(p, &st) == 0;
    if (!*made) {
        snprintf(par, sizeof par, "%s", p);
        char *sl = strrchr(par, '/');
        if (!sl || sl == par || stat((*sl = 0, par), &st)) return 0;
    }
    *dv = st.st_dev; *in = st.st_ino;
    return 1;
}
static int same_folder(const char *a, const char *b) {
    dev_t da, db; ino_t ia, ib; int ma, mb;
    if (!folder_id(a, &da, &ia, &ma) || !folder_id(b, &db, &ib, &mb) || ma != mb || da != db || ia != ib) return 0;
    if (ma) return 1;
    const char *x = strrchr(a, '/'), *y = strrchr(b, '/');   /* both not made yet: same parent and same last name */
    return x && y && !strcmp(x, y);
}

static int good_target(const char *loc) {
    char why[320];
    return !bad_target(loc, why, sizeof why);
}


/* ---- LOCATIONS tab: what is known about each Synths folder MPC lists ---- */
static int loc_target_index(const mgr_t *m, const char *path);   /* below, with the other target helpers */
static int ntargets(const mgr_t *m);

/* A mount table entry for exactly this path: the path is a drive of its own, not a folder on another. */
static int own_mount(const char *path) {
#ifdef FS_ANY
    FILE *f = fopen(!access("/tmp/pm-mounts", R_OK) ? "/tmp/pm-mounts" : "/proc/mounts", "r");
#else
    FILE *f = fopen("/proc/mounts", "r");
#endif
    char dev[128], mnt[256];
    int found = 0;
    while (f && !found && fscanf(f, "%127s %255s %*s %*s %*d %*d", dev, mnt) == 2) {
        mount_unescape(mnt);
        found = !strcmp(mnt, path);
    }
    if (f) fclose(f);
    return found;
}

static int mount_of(const char *path, char *fs, size_t nf, int *rw, int *exec) {
#ifdef FS_ANY
    FILE *f = fopen(!access("/tmp/pm-mounts", R_OK) ? "/tmp/pm-mounts" : "/proc/mounts", "r");
#else
    FILE *f = fopen("/proc/mounts", "r");
#endif
    char dev[128], mnt[256], type[32], opts[512];
    size_t best = 0;
    int found = 0;
    while (f && fscanf(f, "%127s %255s %31s %511s %*d %*d", dev, mnt, type, opts) == 4) {
        mount_unescape(mnt);
        size_t l = strlen(mnt);
        if (strncmp(path, mnt, l) || (path[l] && path[l] != '/' && l > 1) || l < best) continue;
        best = l; found = 1;
        snprintf(fs, nf, "%s", type);
        *rw = !strncmp(opts, "rw", 2) && (opts[2] == ',' || !opts[2]);
        *exec = !strstr(opts, "noexec");
    }
    if (f) fclose(f);
    return found;
}

static void loc_fill(const mgr_t *m, const char *loc, int cand, locrow_t *r) {   /* cand: a mounted drive MPC does not list */
    memset(r, 0, sizeof *r);
    r->cand = cand;
    snprintf(r->path, sizeof r->path, "%s", loc);
    char path[200], why[320], fs[32] = "?", parent[200];
    snprintf(path, sizeof path, "%s", loc);
    for (size_t l = strlen(path); l > 1 && path[l - 1] == '/'; ) path[--l] = 0;
    snprintf(parent, sizeof parent, "%s", path);
    char *sl = strrchr(parent, '/');
    if (sl && sl != parent) *sl = 0;
    const char *at = is_dir(path) ? path : parent;
    int internal = !cand && (!strncmp(path, "/media/az01-internal", 20) || !strncmp(path, "/sdcard/", 8) || !strncmp(path, "/nvme/", 6) || internal_device(path));
    const char *lab = !strncmp(path, "/media/", 7) && !internal ? path + 7 : NULL;
    snprintf(r->name, sizeof r->name, "%.*s  \xc2\xb7  %s", lab ? (int)strcspn(lab, "/") : 8, lab ? lab : "Internal", path);
    int rw = 0, ex = 0;
    mount_of(at, fs, sizeof fs, &rw, &ex);
    struct statvfs sv;
    char sz[64] = "size unknown";
    if (statvfs(at, &sv) == 0 && sv.f_blocks) {
        double tot = (double)sv.f_blocks * sv.f_frsize / 1e9, fr = (double)sv.f_bavail * sv.f_frsize / 1e9;
        snprintf(sz, sizeof sz, "%.1f of %.1f GB used", tot - fr, tot);
        r->bar = (int)((tot - fr) / tot * 10 + 0.5);
        if (r->bar < 0) r->bar = 0; else if (r->bar > 10) r->bar = 10;
    }
    snprintf(r->info, sizeof r->info, "%s  \xc2\xb7  %s  \xc2\xb7  %s  \xc2\xb7  %s", fs, rw ? "read-write" : "read-only", ex ? "exec" : "noexec", sz);
    int n = 0;
    DIR *dd = opendir(path);
    struct dirent *e;
    while (dd && (e = readdir(dd))) if (e->d_name[0] != '.' && strstr(e->d_name, " - VST - ")) n++;
    if (dd) closedir(dd);
    const char *bad = bad_target(path, why, sizeof why);
    r->usable = !bad;
    int ti = bad || cand ? -1 : loc_target_index(m, path);
    r->dflt = ti >= 0 && ti == m->tsel % ntargets(m);   /* where new installs go now: the remembered place, else the first usable */
    r->pick = ti >= 0 && !r->dflt;
    if (bad) snprintf(r->state, sizeof r->state, "Can't install here: %s", bad);
    else if (cand) snprintf(r->state, sizeof r->state, "MPC does not list this drive  \xc2\xb7  REGISTER adds its Synths folder");
    else snprintf(r->state, sizeof r->state, "%s  \xc2\xb7  %d plugin%s", r->dflt ? "Default install location" : "Ready", n, n == 1 ? "" : "s");
    r->vis = 1;
}

/* The LOCATIONS rows, in the order shown: listed folders that can take a plugin, then drives MPC does not list, then the folders that cannot.
 * Built by the worker on each refresh (each row reads the mounts and the folder), served from the copy while MPC polls the page. */
static void loc_build(mgr_t *m) {
    locrow_t *rows = calloc(16, sizeof *rows);
    if (!rows) return;
    const device_t *d = m->dev;
    int n = 0;
    for (int pass = 0; pass < 3; pass++) {
        for (int k = 0; k < (pass == 1 ? d->ncand : d->nloc) && n < 16; k++) {
            locrow_t r;
            loc_fill(m, pass == 1 ? d->cand[k] : d->loc[k], pass == 1, &r);
            if (pass != 1 && (pass == 0) != r.usable) continue;
            rows[n++] = r;
        }
    }
    pthread_mutex_lock(&m->mu);
    memcpy(m->locs, rows, (size_t)n * sizeof *rows);
    m->nlocs = n;
    if (m->locpage * 4 >= n) m->locpage = n ? (n - 1) / 4 : 0;
    int w = 0;   /* a queued REGISTER for a drive that is listed now (or gone) is dropped */
    for (int q = 0; q < m->nregq; q++) {
        int keep = 0;
        for (int k = 0; k < d->ncand; k++) if (!strcmp(d->cand[k], m->regq[q])) keep = 1;
        if (keep) { if (w != q) snprintf(m->regq[w], sizeof m->regq[w], "%s", m->regq[q]); w++; }
    }
    m->nregq = w;
    pthread_mutex_unlock(&m->mu);
    free(rows);
}

/* ---- PATCHES tab ---- */
static const char *pt_arr_join(const char *v, char *out, size_t n) {   /* ["a", "b"] -> "a, b" */
    const char *p = ws(v);
    size_t k = 0;
    out[0] = 0;
    if (*p != '[') return NULL;
    p = ws(p + 1);
    while (*p == '"') {
        char one[120];
        p = jstr(p, one, sizeof one);
        if (!p) return NULL;
        k += snprintf(out + k, k < n ? n - k : 0, "%s%s", k ? ", " : "", one);
        if (k >= n) k = n - 1;
        p = ws(p);
        if (*p == ',') p = ws(p + 1);
    }
    return *p == ']' ? p + 1 : NULL;
}
static const char *pt_script(const char *key, const char *v, void *ud) {
    patch_t *x = ud;
    if (!strcmp(key, "url") && *v == '"') return jstr(v, x->url, sizeof x->url);
    if (!strcmp(key, "sha256") && *v == '"') return jstr(v, x->sha, sizeof x->sha);
    return NULL;
}
static const char *pt_supports(const char *key, const char *v, void *ud) {
    patch_t *x = ud;
    if (!strcmp(key, "os") && *v == '"') return jstr(v, x->os, sizeof x->os);
    if (!strcmp(key, "arch") && *v == '"') return jstr(v, x->arch, sizeof x->arch);
    return NULL;
}
static const char *pt_also(const char *key, const char *v, void *ud) {   /* also_installs: {"aarch64": ["addin-restore"], ...} */
    patch_t *x = ud;
    char ids[120];
    const char *e = pt_arr_join(v, ids, sizeof ids);
    size_t k = strlen(x->also);
    if (e && safe(key) && ids[0]) snprintf(x->also + k, sizeof x->also - k, "%s=%s;", key, ids);
    return e;
}
static const char *pt_member(const char *key, const char *v, void *ud) {
    patch_t *x = ud;
    if (!strcmp(key, "id") && *v == '"') return jstr(v, x->id, sizeof x->id);
    if (!strcmp(key, "title") && *v == '"') return jstr(v, x->title, sizeof x->title);
    if (!strcmp(key, "summary") && *v == '"') return jstr(v, x->summary, sizeof x->summary);
    if (!strcmp(key, "author") && *v == '"') return jstr(v, x->author, sizeof x->author);
    if (!strcmp(key, "backup") && *v == '"') return jstr(v, x->backup, sizeof x->backup);
    if (!strcmp(key, "restarts_mpc")) { x->restarts = *v == 't'; return jskip(v); }
    if (!strcmp(key, "reversible")) { x->reversible = *v == 't'; return jskip(v); }
    if (!strcmp(key, "modifies")) return pt_arr_join(v, x->modifies, sizeof x->modifies);
    if (!strcmp(key, "script")) return jobject(v, pt_script, x);
    if (!strcmp(key, "supports")) return jobject(v, pt_supports, x);
    if (!strcmp(key, "also_installs")) return jobject(v, pt_also, x);
    return NULL;
}
typedef struct { patch_t *a; int n; } ptlist_t;
static const char *pt_top(const char *key, const char *v, void *ud) {
    ptlist_t *l = ud;
    if (strcmp(key, "patches")) return NULL;
    const char *p = ws(v);
    if (*p != '[') return NULL;
    p = ws(p + 1);
    while (*p == '{' && l->n < 8) {
        patch_t *x = &l->a[l->n];
        memset(x, 0, sizeof *x);
        p = jobject(p, pt_member, x);
        if (!p) return NULL;
        if (x->id[0] && safe(x->id) && x->title[0]) l->n++;
        p = ws(p);
        if (*p == ',') p = ws(p + 1);
    }
    return *p == ']' ? p + 1 : NULL;
}
static void patches_load(mgr_t *m) {   /* the worker, on each refresh; nothing changes on the device */
    patch_t *tmp = calloc(8, sizeof *tmp);
    if (!tmp) return;
    ptlist_t l = {tmp, 0};
    sink_t s = {0};
    int ok = fetch(m, PATCHES_URL, &s) == 0 && s.buf && jobject(s.buf, pt_top, &l);
    if (!ok && PATCHES_URL_FALLBACK[0]) {
        free(s.buf);
        memset(&s, 0, sizeof s);
        l.n = 0;
        ok = fetch(m, PATCHES_URL_FALLBACK, &s) == 0 && s.buf && jobject(s.buf, pt_top, &l);
    }
    free(s.buf);
    if (!ok) { free(tmp); return; }   /* offline: keep the list we had */
    pthread_mutex_lock(&m->mu);
    for (int i = 0; i < l.n; i++)   /* a check made earlier still stands if the script is the same */
        for (int k = 0; k < m->npt; k++)
            if (!strcmp(m->pt[k].id, tmp[i].id) && !strcmp(m->pt[k].sha, tmp[i].sha) && m->pt[k].checked) {
                tmp[i].checked = 1; tmp[i].supported = m->pt[k].supported;
                snprintf(tmp[i].state, sizeof tmp[i].state, "%s", m->pt[k].state);
                snprintf(tmp[i].reason, sizeof tmp[i].reason, "%s", m->pt[k].reason);
            }
    memcpy(m->pt, tmp, (size_t)l.n * sizeof *tmp);
    m->npt = l.n;
    if (m->ptpage * 3 >= l.n) m->ptpage = l.n ? (l.n - 1) / 3 : 0;
    m->rev++;
    pthread_mutex_unlock(&m->mu);
    free(tmp);
}
/* The thumbnail pack's index (vst/thumbs_pack.py thumbs-pack.json): kept only when it is for this version and its fields are sane */
static const char *tp_member(const char *key, const char *v, void *ud) {
    mgr_t *t = ud;   /* a scratch mgr_t's tp: only the fields below are touched */
    char b[80];
    if (!strcmp(key, "version") && *v == '"') { const char *r = jstr(v, b, sizeof b); if (r && strcmp(b, PM_VERSION)) t->tp.rev = -1; return r; }
    if (!strcmp(key, "sha256") && *v == '"') return jstr(v, t->tp.sha, sizeof t->tp.sha);
    if (!strcmp(key, "rev")) { if (t->tp.rev >= 0) t->tp.rev = atoll(v); return jskip(v); }
    if (!strcmp(key, "size")) { t->tp.size = atoll(v); return jskip(v); }
    if (!strcmp(key, "ids")) { t->tp.ids = atoi(v); return jskip(v); }
    if (!strcmp(key, "files")) { t->tp.files = atoi(v); return jskip(v); }
    if (!strcmp(key, "new") && *v == '[') {   /* the ids new since the release: only counted */
        const char *p = ws(v + 1);
        while (*p == '"') { p = jstr(p, NULL, 0); if (!p) return NULL; t->tp.nnew++; p = ws(p); if (*p == ',') p = ws(p + 1); }
        return *p == ']' ? p + 1 : NULL;
    }
    return NULL;
}
static void tp_load(mgr_t *m) {   /* the worker, on each refresh; offline keeps what was read before */
    mgr_t *t = calloc(1, sizeof *t);
    if (!t) return;
    sink_t s = {0};
    int ok = fetch(m, THUMBS_URL, &s) == 0 && s.buf && jobject(s.buf, tp_member, t);
    free(s.buf);
    if (ok) {
        if (t->tp.rev <= 0 || strlen(t->tp.sha) != 64 || t->tp.size <= 0 || t->tp.size > (64ll << 20) || t->tp.ids > SHOT_CAP) memset(&t->tp, 0, sizeof t->tp);
        pthread_mutex_lock(&m->mu);
        if (memcmp(&m->tp, &t->tp, sizeof t->tp)) { m->tp = t->tp; m->rev++; }
        pthread_mutex_unlock(&m->mu);
    } else logf_("thumbnail pack: no index for %s (%s)", PM_VERSION, THUMBS_URL);   /* a release with no pack yet: nothing to offer */
    free(t);
}
/* the pack can go in: one is published for this version, newer than the skin's, and both theme skins are here to take it */
static int tp_offer(const mgr_t *m) { return (m->tp_plug || m->tp_app) && m->tp.rev > m->tp_have && m->tp.files > 0; }
static int tp_queued(const mgr_t *m) { return m->thumbsq && tp_offer(m); }

static int pt_arch_ok(const mgr_t *m, const patch_t *p) {
    char a[48];
    snprintf(a, sizeof a, "%s", m->dev->arch);
    return !p->arch[0] || strstr(p->arch, a) != NULL;
}

/* The patches `also_installs` names for this device's CPU (exact arch), as indexes into m->pt: listed, for this CPU, no MPC restart and
 * reversible (patch_check.py refuses anything else; checked again here). Returns how many, at most 4; -1 when a named one is missing
 * or not usable, so the main patch is not run without it. */
static int pt_companions(const mgr_t *m, const patch_t *p, int idx[4]) {
    char want[64], *e;
    snprintf(want, sizeof want, "%s=", m->dev->arch);
    const char *at = p->also;
    while (at && *at && strncmp(at, want, strlen(want))) { at = strchr(at, ';'); if (at) at++; }
    if (!at || !*at) return 0;
    char ids[160];
    snprintf(ids, sizeof ids, "%s", at + strlen(want));
    if ((e = strchr(ids, ';'))) *e = 0;
    int n = 0;
    for (char *id = strtok_r(ids, ", ", &e); id; id = strtok_r(NULL, ", ", &e)) {
        int k = 0;
        while (k < m->npt && strcmp(m->pt[k].id, id)) k++;
        if (k == m->npt || &m->pt[k] == p || m->pt[k].restarts || !m->pt[k].reversible || !pt_arch_ok(m, &m->pt[k]) || n == 4) return -1;
        idx[n++] = k;
    }
    return n;
}

static long long mono_ms(void) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return ts.tv_sec * 1000LL + ts.tv_nsec / 1000000; }
/* LOCATIONS: REGISTER / cancel for row ri, from the screen or the web page (mu held). 1 when the row can take it. */
static int loc_reg_toggle(mgr_t *m, int ri) {
    if (ri < 0 || ri >= m->nlocs || !m->locs[ri].cand || !m->locs[ri].usable || !m->dev->hasloclist) return 0;
    int at = -1;
    for (int q = 0; q < m->nregq; q++) if (!strcmp(m->regq[q], m->locs[ri].path)) at = q;
    if (at >= 0) {
        for (int q = at; q + 1 < m->nregq; q++) snprintf(m->regq[q], sizeof m->regq[q], "%s", m->regq[q + 1]);
        m->nregq--;
    } else if (m->nregq < 4) snprintf(m->regq[m->nregq++], sizeof m->regq[0], "%s", m->locs[ri].path);
    else return 0;
    m->ready = 0;   /* a prepared apply.sh does not have it */
    return 1;
}

/* what the page offers for a checked patch: 1 APPLY (the script says stock and supported), 2 UNDO (it says patched), 0 nothing. A patch that
 * restarts MPC is offered too: it runs detached from MPC (do_papply), because the script stops MPC and the manager lives inside it. */
static int pt_act_kind(const mgr_t *m, const patch_t *p) {
    if (!p || !pt_arch_ok(m, p) || !p->checked) return 0;
    if (p->supported && (!strcmp(p->state, "stock") || !strcmp(p->state, "old-patch"))) return 1;   /* old-patch: APPLY updates it in place */
    if (!strcmp(p->state, "patched") && p->reversible) return 2;
    return 0;
}

static long long pt_tapwin(const patch_t *p) { return p && p->restarts ? 12000 : 6000; }   /* ms for the second APPLY / UNDO tap */

/* A patch's script: fetched, written to `file` and compared with the sha256 in patches.json. 0 when it is there and matches; else why not. */
static const char *patch_script(mgr_t *m, const patch_t *p, const char *file) {
    sink_t s = {0};
    const char *why = NULL;
    if (strlen(p->sha) != 64 || !p->url[0]) return "no script in the list";
    if (fetch(m, p->url, &s) || !s.buf || !s.len) why = "the script could not be fetched";
    else {
        FILE *f = fopen(file, "w");
        if (f) { fwrite(s.buf, 1, s.len, f); fclose(f); }
        char cmd[400], hash[80] = "";
        snprintf(cmd, sizeof cmd, "sha256sum '%s' 2>/dev/null | cut -d' ' -f1", file);
        FILE *h = popen(cmd, "r");
        if (h) { if (fgets(hash, sizeof hash, h)) hash[strcspn(hash, "\r\n")] = 0; pclose(h); }
        if (strcmp(hash, p->sha)) { why = "the script does not match its checksum: not run"; unlink(file); }
    }
    free(s.buf);
    return why;
}

/* Run `sh file <a1> <a2>` with a clean environment (no LD_PRELOAD of MPC's addins), output to `outfile`, and a watchdog (busybox here has no
 * `timeout`). Returns the script's exit status, -1 when it did not finish or could not start. */
static int patch_run(const char *file, const char *a1, const char *a2, int secs, const char *outfile) {
    char cmd[700], rcf[300];
    snprintf(rcf, sizeof rcf, "%s.rc", outfile);
    unlink(rcf);
    snprintf(cmd, sizeof cmd, "env -i PATH=/usr/sbin:/usr/bin:/sbin:/bin HOME=/root sh -c "
             "'sh \"$1\" $3 $4 >\"$2\" 2>&1 </dev/null & p=$!; ( sleep $5; kill $p ) >/dev/null 2>&1 & w=$!; wait $p; echo $? >\"$2.rc\"; kill $w 2>/dev/null' "
             "sh '%s' '%s' '%s' '%s' %d", file, outfile, a1, a2, secs);
    sh(cmd);
    int rc = -1;
    FILE *f = fopen(rcf, "r");
    if (f) { if (fscanf(f, "%d", &rc) != 1) rc = -1; fclose(f); }
    unlink(rcf);
    return rc;
}

static void patch_state_from(const char *out, char *state, size_t ns, int *sup, char *reason, size_t nr) {   /* the script's last STATE line */
    char *st = strstr(out, "STATE state=");
    while (st && strstr(st + 1, "STATE state=")) st = strstr(st + 1, "STATE state=");
    if (!st) { snprintf(reason, nr, "the script gave no STATE line"); return; }
    char line[300];
    snprintf(line, sizeof line, "%.*s", (int)strcspn(st, "\r\n"), st);
    char sb[24] = "";
    sscanf(line, "STATE state=%23s", sb);
    snprintf(state, ns, "%s", sb);
    char *sp = strstr(line, "supported=");
    *sup = sp && sp[10] == '1';
    char *rs = strstr(line, "reason=");
    if (rs) snprintf(reason, nr, "%s", rs + 7);
}

static char *patch_slurp_out(void) {
    char *o = slurp(WORK "/patch-out.txt", 16384);
    unlink(WORK "/patch-out.txt");
    return o;
}

/* CHECK: fetch the patch's script, verify its sha256 against patches.json, and run `status` (the contract: it changes nothing). The script's
 * last "STATE state=<s> supported=<0|1> ... reason=<text>" line is what the page shows. */
static void patch_store(mgr_t *m, const char *id, const char *state, int sup, const char *reason) {
    pthread_mutex_lock(&m->mu);
    for (int i = 0; i < m->npt; i++)
        if (!strcmp(m->pt[i].id, id)) {
            m->pt[i].checked = 1;
            m->pt[i].supported = sup;
            snprintf(m->pt[i].state, sizeof m->pt[i].state, "%s", state);
            snprintf(m->pt[i].reason, sizeof m->pt[i].reason, "%s", reason);
        }
    m->rev++;
    pthread_mutex_unlock(&m->mu);
}

static int patch_status(mgr_t *m, const patch_t *p, const char *file, char *state, size_t ns, int *sup, char *reason, size_t nr) {
    snprintf(state, ns, "error");
    *sup = 0;
    reason[0] = 0;
    int rc = patch_run(file, "status", "", 60, WORK "/patch-out.txt");
    char *out = patch_slurp_out();
    if (rc < 0 && !out) snprintf(reason, nr, "the script did not finish");
    else patch_state_from(out ? out : "", state, ns, sup, reason, nr);
    free(out);
    (void)m; (void)p;
    return 0;
}

static void do_patch(mgr_t *m) {
    pthread_mutex_lock(&m->mu);
    int k = m->ptidx;
    patch_t p = k >= 0 && k < m->npt ? m->pt[k] : (patch_t){0};
    pthread_mutex_unlock(&m->mu);
    if (!p.id[0]) return;
    char state[24] = "error", reason[100] = "", file[300];
    int sup = 0;
    snprintf(file, sizeof file, WORK "/patch-%s.sh", p.id);
    const char *why = patch_script(m, &p, file);
    if (why) snprintf(reason, sizeof reason, "%s", why);
    else { patch_status(m, &p, file, state, sizeof state, &sup, reason, sizeof reason); unlink(file); }
    logf_("patch %s status: %s supported=%d %s", p.id, state, sup, reason);
    patch_store(m, p.id, state, sup, reason);
    pthread_mutex_lock(&m->mu);
    m->sticky = 0;
    m->rev++;
    pthread_mutex_unlock(&m->mu);
}

static int launch_detached(mgr_t *m, const char *script);

/* A patch that restarts MPC: the script stops MPC, and the manager lives inside it, so it cannot wait for the result. The checked script
 * (patch_script ran first, while MPC still runs) goes to a small runner, <work>/patch-run.sh, started outside MPC the way apply.sh is.
 * The runner runs `install|uninstall --confirmed` with a clean environment and a watchdog, then `status`, writes <work>/patch-result
 * ("id|verb|exit", the script's lines after that) and, on the device, starts MPC again if the script left it stopped. The manager that
 * MPC loads next reports it (show_patch_result). The full output stays in <work>/patch-<id>.log. */
static time_t g_detached_at;   /* when a restarting patch was launched: MPC is about to stop, so further APPLY/UNDO taps are ignored (they launched it again) */
static void papply_detached(mgr_t *m, const patch_t *p, int undo, const char *file, const char *log) {
    const char *verb = undo ? "uninstall" : "install";
    FILE *f = fopen(WORK "/patch-run.sh", "w");
    if (!f) { unlink(file); say(m, ERR, "%s: the runner could not be written. Nothing was changed.", p->title); return; }
    fprintf(f, "#!/bin/sh\n# Written by the Plugin Manager: runs a patch that restarts MPC, outside MPC. Not for running by hand.\n"
               "S='%s'; L='%s'; R='" WORK "/patch-result'; E='env -i PATH=/usr/sbin:/usr/bin:/sbin:/bin HOME=/root'\n"
               "$E sh \"$S\" %s --confirmed >\"$L\" 2>&1 </dev/null & p=$!\n"
               "( sleep 300; kill $p ) >/dev/null 2>&1 & w=$!\n"
               "wait $p; rc=$?; kill $w 2>/dev/null\n"
               "{ echo '%s|%s|'$rc; tail -n 4 \"$L\"; $E sh \"$S\" status </dev/null 2>&1 | grep 'STATE state=' | tail -n 1; } >\"$R.new\" && mv \"$R.new\" \"$R\"\n"
               "rm -f \"$S\"\n", file, log, verb, p->id, verb);
#if defined(__arm__) || defined(__aarch64__)
    /* the scripts start MPC again themselves, also when they fail; this only covers one that was killed or died in between */
    fprintf(f, "sleep 3; command -v systemctl >/dev/null && ! systemctl is-active -q acvs && systemctl start acvs\n");
#endif
    fprintf(f, "rm -f \"$0\"\n");
    fclose(f);
    unlink(WORK "/patch-result");
    logf_("patch %s %s: launching detached (restarts MPC)", p->id, verb);
    say(m, OK, "Restarting MPC to %s \"%s\"\xe2\x80\xa6 open the Plugin Manager again when MPC is back to see the result.", undo ? "undo" : "apply", p->title);
    if (launch_detached(m, WORK "/patch-run.sh")) {
        unlink(file); unlink(WORK "/patch-run.sh");
        say(m, ERR, "%s: MPC could not be restarted. Nothing was changed.", p->title);
    } else g_detached_at = time(NULL);
}

/* The result of a restarting patch, written by patch-run.sh while MPC was stopped: reported once, by the manager loaded after it. */
static void show_patch_result(mgr_t *m) {   /* called with m->mu held, after patches_load */
    char mine[96];
    snprintf(mine, sizeof mine, WORK "/patch-result.%ld.%p", (long)getpid(), (void *)m);
    if (rename(WORK "/patch-result", mine)) return;   /* claimed by one instance (MPC opens the plugin more than once) */
    g_detached_at = 0;   /* MPC came back: the next APPLY is a new one */
    char *s = slurp(mine, 8192);
    unlink(mine);
    if (!s) return;
    char id[64] = "", verb[16] = "", state[24] = "error", reason[100] = "", last[160] = "";
    int rc = -1, sup = 0;
    sscanf(s, "%63[^|]|%15[^|]|%d", id, verb, &rc);
    patch_state_from(s, state, sizeof state, &sup, reason, sizeof reason);
    for (char *l = strchr(s, '\n'); l && l[1]; l = strchr(l + 1, '\n'))   /* the last output line before the STATE line */
        if (strncmp(l + 1, "STATE state=", 12)) snprintf(last, sizeof last, "%.*s", (int)strcspn(l + 1, "\r\n"), l + 1);
    free(s);
    int undo = !strcmp(verb, "uninstall"), k = 0;
    while (k < m->npt && strcmp(m->pt[k].id, id)) k++;
    const char *title = k < m->npt ? m->pt[k].title : id;
    if (k < m->npt) {
        m->pt[k].checked = 1; m->pt[k].supported = sup;
        snprintf(m->pt[k].state, sizeof m->pt[k].state, "%s", state);
        snprintf(m->pt[k].reason, sizeof m->pt[k].reason, "%s", reason);
        m->ptpage = k / 3;
    }
    logf_("patch %s %s (detached): exit %d, now %s", id, verb, rc, state);
    int good = rc == 0 && (undo ? strcmp(state, "patched") : !strcmp(state, "patched"));
    if (good) say_locked(m, OK, "%s: %s while MPC restarted. Now: %s.", title, undo ? "removed" : "applied", state);
    else say_locked(m, ERR, "%s: %s did not finish (exit %d, now %s). %s (log: " WORK "/patch-%s.log)", title, undo ? "removing" : "applying",
                    rc, state, last, id);
    m->rev++;
}

/* Before APPLY of a patch with also_installs on this CPU: check each named patch and install or update it (`install --confirmed`, while
 * MPC still runs: they never restart it), so the main patch never goes on without it. 0 when all are in place; else the status line
 * says why and the main patch is not run. Their cards show the new state. */
static int ensure_patch(mgr_t *m, const patch_t *c, const char *forwhat) {   /* one named patch in place (installed or updated), 0 when it is */
    char file[300], log[300], state[24] = "error", reason[100] = "";
    int sup = 0;
    snprintf(file, sizeof file, WORK "/patch-%s.sh", c->id);
    snprintf(log, sizeof log, WORK "/patch-%s.log", c->id);
    const char *why = patch_script(m, c, file);
    if (why) { say(m, ERR, "%s needs \"%s\": %s. Nothing was changed.", forwhat, c->title, why); return -1; }
    patch_status(m, c, file, state, sizeof state, &sup, reason, sizeof reason);
    if (strcmp(state, "patched")) {
        if (!sup || (strcmp(state, "stock") && strcmp(state, "old-patch"))) {
            unlink(file); patch_store(m, c->id, state, sup, reason);
            say(m, ERR, "%s needs \"%s\", which this MPC cannot take (%s). Nothing was changed.", forwhat, c->title, reason[0] ? reason : state);
            return -1;
        }
        say(m, OK, "Installing \"%s\" first (%s needs it)\xe2\x80\xa6", c->title, forwhat);
        int rc = patch_run(file, "install", "--confirmed", 180, WORK "/patch-out.txt");
        char *out = slurp(WORK "/patch-out.txt", 16384);
        if (out) { FILE *lf = fopen(log, "w"); if (lf) { fputs(out, lf); fclose(lf); } free(out); }
        unlink(WORK "/patch-out.txt");
        patch_status(m, c, file, state, sizeof state, &sup, reason, sizeof reason);
        logf_("patch %s (for %s) install: exit %d, now %s", c->id, forwhat, rc, state);
    }
    unlink(file);
    patch_store(m, c->id, state, sup, reason);
    if (strcmp(state, "patched")) {
        say(m, ERR, "%s needs \"%s\", and installing it did not finish (now %s; log " WORK "/patch-%s.log). %s was not applied.", forwhat,
            c->title, state, c->id, forwhat);
        return -1;
    }
    return 0;
}

static int companions_first(mgr_t *m, const patch_t *p) {
    int idx[4];
    pthread_mutex_lock(&m->mu);
    int n = pt_companions(m, p, idx);
    patch_t c[4];
    for (int i = 0; i < n; i++) c[i] = m->pt[idx[i]];
    pthread_mutex_unlock(&m->mu);
    if (n < 0) { say(m, ERR, "%s: a patch it needs on this MPC is missing from the list. Nothing was changed.", p->title); return -1; }
    for (int i = 0; i < n; i++)
        if (ensure_patch(m, &c[i], p->title)) return -1;
    return 0;
}

/* An addin queued to install on a Gen2 MPC (MPC OS 3.10: its LD_PRELOAD drop-in sits in /run and is gone after a reboot) needs the Addin
 * Restore patch, or it silently stops loading at the next boot. Installed first, like a patch's also_installs, while MPC still runs (it
 * never restarts MPC). 0 to go on. Not being able to install it does not stop the addin: the user is told it will not survive a reboot. */
static void addin_restore_first(mgr_t *m, const pkg_t *q, int nq) {
    int want = 0;
    for (int i = 0; i < nq; i++) if (is_addin(&q[i]) && q[i].queued == Q_INSTALL) want = 1;
    if (!want || !want_asset()) return;   /* want_asset(): an aarch64 (Gen2) MPC; PM_ARCH lets the tests pretend */
    patch_t c = {0};
    int found = 0;
    if (!m->npt) patches_load(m);   /* the list loads on each refresh; this is for one that has not run yet */
    pthread_mutex_lock(&m->mu);
    for (int k = 0; k < m->npt; k++)
        if (!strcmp(m->pt[k].id, "addin-restore") && !m->pt[k].restarts && m->pt[k].reversible && pt_arch_ok(m, &m->pt[k])) { c = m->pt[k]; found = 1; }
    pthread_mutex_unlock(&m->mu);
    if (!found) return;   /* no such patch in this list (or not for this CPU): nothing to add */
    if (c.checked && !strcmp(c.state, "patched")) return;
    if (ensure_patch(m, &c, "the addin")) say(m, WARN, "The addin will install, but without \"%s\" it is gone after a reboot.", c.title);
}

/* APPLY / UNDO: the script's own `install --confirmed` / `uninstall --confirmed` (it keeps its own backup and puts things back if it fails),
 * then `status` again. The screen asked twice first. The output is kept in <work>/patch-<id>.log. A patch that restarts MPC runs detached
 * (papply_detached); the checksum is checked before anything stops. */
static void do_papply(mgr_t *m) {
    if (g_detached_at && time(NULL) - g_detached_at < 300) {   /* a restarting patch is already running: do not launch it again */
        say(m, WARN, "MPC is restarting to apply the patch\xe2\x80\xa6 please wait, do not press APPLY again.");
        return;
    }
    pthread_mutex_lock(&m->mu);
    int k = m->ptidx, undo = m->ptact == 2;
    patch_t p = k >= 0 && k < m->npt ? m->pt[k] : (patch_t){0};
    pthread_mutex_unlock(&m->mu);
    if (!p.id[0]) return;
    char file[300], log[300], state[24] = "error", reason[100] = "";
    int sup = 0;
    snprintf(file, sizeof file, WORK "/patch-%s.sh", p.id);
    snprintf(log, sizeof log, WORK "/patch-%s.log", p.id);
    /* the script is downloaded and checked first (and a companion installed), which can take seconds on a slow network: say so now,
     * or the screen looks hung until MPC stops (device, 2026-11-16) */
    if (p.restarts) say(m, OK, "Preparing \"%s\"\xe2\x80\xa6 MPC restarts in a moment.", p.title);
    const char *why = patch_script(m, &p, file);
    if (why) {
        say(m, ERR, "%s: %s. Nothing was changed.", p.title, why);
        return;
    }
    if (!undo && companions_first(m, &p)) { unlink(file); return; }
    if (p.restarts) { papply_detached(m, &p, undo, file, log); return; }
    say(m, OK, "%s \"%s\"\xe2\x80\xa6", undo ? "Removing" : "Applying", p.title);
    int rc = patch_run(file, undo ? "uninstall" : "install", "--confirmed", 180, WORK "/patch-out.txt");
    char *out = slurp(WORK "/patch-out.txt", 16384);
    if (out) { FILE *lf = fopen(log, "w"); if (lf) { fputs(out, lf); fclose(lf); } }
    unlink(WORK "/patch-out.txt");
    char last[160] = "";
    if (out) {   /* the last line that is not the STATE line, for the status message */
        char *e = out + strlen(out);
        while (e > out && (e[-1] == '\n' || e[-1] == '\r')) *--e = 0;
        char *ls = strrchr(out, '\n');
        snprintf(last, sizeof last, "%s", ls ? ls + 1 : out);
    }
    free(out);
    patch_status(m, &p, file, state, sizeof state, &sup, reason, sizeof reason);
    unlink(file);
    patch_store(m, p.id, state, sup, reason);
    logf_("patch %s %s: exit %d, now %s", p.id, undo ? "uninstall" : "install", rc, state);
    int good = rc == 0 && (undo ? strcmp(state, "patched") : !strcmp(state, "patched"));
    if (good) say(m, OK, "%s: %s. Now: %s.", p.title, undo ? "removed" : "applied", state);
    else say(m, ERR, "%s: %s did not finish (exit %d, now %s). %s", p.title, undo ? "removing" : "applying", rc, state, last);
}

/* The theme: the skin the device runs is the folder "Plugin Skins" in this plugin's own folder. Both skins ship there as "Plugin Skins.dark"
 * and "Plugin Skins.light"; an apply copies the wanted one over it while MPC is stopped (MPC keeps skins in memory, so a swap shows after a
 * restart). The wanted theme is kept in <base>/.openmpcpm-theme; the one in place is named by the file ".theme" inside each skin folder. */
static void own_folder(char *out, size_t n) {
    out[0] = 0;
#ifdef FS_ANY
    if (getenv("PM_OWN")) { snprintf(out, n, "%s", getenv("PM_OWN")); return; }   /* tests: the binary is not in a plugin folder */
#endif
    Dl_info di;
    if (!dladdr((void *)own_folder, &di) || !di.dli_fname || di.dli_fname[0] != '/') return;
    snprintf(out, n, "%s", di.dli_fname);
    char *sl = strrchr(out, '/');
    if (sl && sl != out) *sl = 0;
}

static int theme_read(const char *base, const char *name, int def) {   /* 1 for "light", 0 for "dark"; def when there is no such file */
    char f[300], b[16] = "";
    snprintf(f, sizeof f, "%s/%s", base, name);
    FILE *fp = fopen(f, "r");
    if (!fp) return def;
    if (!fgets(b, sizeof b, fp)) b[0] = 0;
    fclose(fp);
    return !strncmp(b, "light", 5);
}

static void manifest_str(const char *dir, const char *key, char *out, size_t n);
/* The Manager was called "Plugin Manager G2" up to 1.0.x (folder "OpenMPC - VST - Plugin Manager G2"); from 1.1.0 it is "Plugin Manager".
 * An update through install.sh retires the old folder itself (release.py --retire). A copy put there by hand, by Write to USB or by the
 * installer's stick writer is not: then this one, running from the new folder, removes the old one. Only a folder with that exact name
 * whose mpc-plugin.json id is ours and that is not the folder this copy runs from. In a Synths folder (or before 3.10.1) also only when no
 * MPC.settings entry points into it: there the listed copy is the one MPC loads. 3.10.1 lists VST2 Plugins folders whatever the
 * settings say, so an entry there doesn't count. Returns how many it removed. */
#define RETIRED_SELF "OpenMPC - VST - Plugin Manager G2"
static int retire_old_self(mgr_t *m) {
    const device_t *d = m->dev;
    const char *b = strrchr(m->own, '/');
    if (!m->own[0] || !b || !strcmp(b + 1, RETIRED_SELF)) return 0;   /* unknown, or this IS the old one */
    char *st = d->settings[0] ? slurp(d->settings, 4 << 20) : NULL;
    const char *dirs[16];
    int listed_counts[16], nd = 0, removed = 0;
    for (int k = 0; k < d->nvdrv && nd < 16; k++) { listed_counts[nd] = d->vst2 != 2; dirs[nd++] = d->vdrv[k]; }
    for (int k = 0; k < d->nusable && nd < 16; k++) { listed_counts[nd] = 1; dirs[nd++] = d->usable[k]; }
    /* a second copy of the current Manager is removed only by a copy that itself runs from a VST2 Plugins folder (3.10.1), so an old copy
     * still loaded from a Synths folder never removes the newer one an update put in VST2 Plugins */
    int own_in_vst2 = 0;
    for (int k = 0; d->vst2 == 2 && k < d->nvdrv; k++) {
        char od[300];
        snprintf(od, sizeof od, "%.*s", (int)(b - m->own), m->own);
        if (same_folder(od, d->vdrv[k])) own_in_vst2 = 1;
    }
    for (int i = 0; i < nd; i++) {
      for (int which = 0; which < 2; which++) {   /* the pre-1.1 name, then this copy's own name (a second copy of the current Manager) */
        char old[320], id[64];
        if (which && !(own_in_vst2 && d->vst2 == 2 && !listed_counts[i])) continue;   /* duplicates: only in 3.10.1's VST2 Plugins, where every copy loads */
        if (snprintf(old, sizeof old, "%s/%s", dirs[i], which ? b + 1 : RETIRED_SELF) >= (int)sizeof old || !is_dir(old) || same_folder(old, m->own)) continue;
        manifest_str(old, "id", id, sizeof id);
        if (strcmp(id, "plugin-manager-g2")) { logf_("left %s alone: its id is \"%s\"", old, id); continue; }
        if (listed_counts[i] && st && strstr(st, old)) { logf_("left %s alone: MPC.settings lists it", old); continue; }
        if (!safe(old)) continue;
        char *argv[] = {"rm", "-rf", "--", old, NULL};
        if (run(argv) == 0 && !is_dir(old)) { logf_(which ? "removed a second copy of the Plugin Manager %s" : "removed the old Plugin Manager folder %s (renamed in 1.1.0)", old); removed++; }
        else logf_("could not remove the old Plugin Manager folder %s", old);
      }
    }
    free(st);
    return removed;
}

/* MPC OS 3.10.1 lists a VST2 Plugins folder only with a plugin.json. Up to 1.1.0 an install into a folder whose name has an apostrophe
 * ("L'Cronx - VST - MS20XXL") skipped writing it, so the plugin was there but not in the browser. At start, every "<maker> - VST - <name>"
 * folder on a VST2 Plugins drive with a plugin-meta.xml and no plugin.json gets one (vst2.sh --json, the same writer an install uses;
 * MPC lists it after its next start). Returns how many were written. */
static int repair_vst2_json(mgr_t *m) {
    const device_t *d = m->dev;
    int n = 0, have_sh = 0;
    for (int k = 0; d->vst2 == 2 && k < d->nvdrv; k++) {
        DIR *vd = opendir(d->vdrv[k]);
        struct dirent *e;
        while (vd && (e = readdir(vd))) {
            char dir[540], f[600];
            if (e->d_name[0] == '.' || !strstr(e->d_name, " - VST - ")) continue;
            if (snprintf(dir, sizeof dir, "%s/%s", d->vdrv[k], e->d_name) >= (int)sizeof dir) continue;
            snprintf(f, sizeof f, "%s/plugin.json", dir);
            if (is_file(f)) continue;
            snprintf(f, sizeof f, "%s/plugin-meta.xml", dir);
            if (!is_file(f)) continue;
            if (!have_sh) {
                mkdir(WORK, 0755);
                FILE *v = fopen(WORK "/vst2.sh", "w");
                if (!v) break;
                fputs(VST2_MIGRATE_SH, v); fclose(v);
                have_sh = 1;
            }
            char *argv[] = {"sh", WORK "/vst2.sh", "--json", dir, NULL};
            snprintf(f, sizeof f, "%s/plugin.json", dir);
            if (run(argv) == 0 && is_file(f)) { logf_("wrote the missing plugin.json in %s (MPC lists it after its next start)", dir); n++; }
            else logf_("could not write plugin.json in %s", dir);
        }
        if (vd) closedir(vd);
    }
    return n;
}

static int shots_load(const char *skin);   /* below, beside shot() */
static void theme_init(mgr_t *m) {   /* after the device probe: where the settings are is where the theme files go */
    char a[340], b[340];
    own_folder(m->own, sizeof m->own);
    m->theme_can = 0;
    const char *ps = getenv("PM_PAGE_SKIN");
    m->theme_app = ps && *ps;
    if (m->theme_app && m->dev->base[0]) {   /* the app: "Plugin Skins" (in place) and "Plugin Skins.dark" beside it; pm-app-start.sh puts the wanted one in place */
        snprintf(a, sizeof a, "%s.dark", ps);
        m->theme_can = is_dir(ps) && is_dir(a);
        m->theme = theme_read(m->dev->base, ".openmpcpm-theme", 1);
        m->theme_applied = theme_read(ps, ".theme", 1);
        if (!m->theme_seen) { m->theme_seen = 1; m->theme_boot = m->theme_can && m->theme != m->theme_applied; }
    }
    else if (m->own[0] && m->dev->base[0]) {
        snprintf(a, sizeof a, "%s/Plugin Skins.light", m->own);
        snprintf(b, sizeof b, "%s/Plugin Skins.dark", m->own);
        m->theme_can = is_dir(a) && is_dir(b);
        m->theme = theme_read(m->dev->base, ".openmpcpm-theme", 1);   /* light is the default */
        snprintf(a, sizeof a, "%s/Plugin Skins", m->own);
        m->theme_applied = theme_read(a, ".theme", 1);   /* inside the skin itself: a reinstall of this plugin brings the packaged (dark) skin and this file together */
        if (!getenv("PM_PAGE_SKIN")) shots_load(a);   /* the thumbnail ids of the skin MPC loaded (the app's daemon reads its own skin's) */
        if (!m->theme_seen) { m->theme_seen = 1; m->theme_boot = m->theme_can && m->theme != m->theme_applied; }
    }
}

/* SETTINGS: "key=0|1" lines in <base>/.openmpcpm-settings beside the theme preference; a missing file or key keeps the default (both on). */
static int cfg_get(const char *base, const char *key, int def) {
    char f[320], l[64];
    snprintf(f, sizeof f, "%s/.openmpcpm-settings", base);
    FILE *fp = fopen(f, "r");
    size_t kl = strlen(key);
    while (fp && fgets(l, sizeof l, fp)) if (!strncmp(l, key, kl) && l[kl] == '=') { fclose(fp); return l[kl + 1] == '1'; }
    if (fp) fclose(fp);
    return def;
}
static void cfg_save(const mgr_t *m) {   /* tmp, then rename */
    char f[320], t[330];
    snprintf(f, sizeof f, "%s/.openmpcpm-settings", m->dev->base);
    snprintf(t, sizeof t, "%s.new", f);
    FILE *fp = fopen(t, "w");
    if (!fp) return;
    fprintf(fp, "beta=%d\nweb=%d\n", m->show_beta, m->web_pref);
    fclose(fp);
    rename(t, f);
}

/* SETTINGS: the always-on background server (Gen2 / MPC OS 3.10.x). Enabling it installs a SIGNED
 * MPC Lua device script (shipped in this plugin's own folder under bgserver/) that MPC runs at every
 * start to launch the daemon, plus the daemon binary, and starts the daemon immediately via
 * systemd-run (its own transient cgroup, so a later acvs restart does not kill it). Gen2 only: the
 * payload is aarch64, shipped only in the aarch64 build. Self-contained — no Addin Restore, nothing
 * LD_PRELOADed into MPC. See daemon/README.md. */
#define BG_BIN_DIR    "/data/openmpc-pm"
#define BG_BIN        BG_BIN_DIR "/openmpc-pm-daemon"
#define BG_UNIT       "openmpc-pm-daemon"
#define BG_SCRIPT_SUB "MPC Documents/Devices/OpenMPC PM Server"

/* Clear the way before (re)starting the daemon: stop its transient unit, reset a failed unit so the
 * name is reusable, then reap any straggler still holding :8790 that is NOT in the unit (e.g. one from
 * the launcher's double-fork fallback, or a stale instance) — otherwise the new binary never takes the
 * port and the old one keeps serving. '^' anchors pgrep to the daemon's own argv[0], so it never matches
 * the shell running this command, which names the same path. BusyBox has pgrep (but no pkill). */
#define BG_STOP \
    "systemctl stop " BG_UNIT " 2>/dev/null || true; " \
    "systemctl reset-failed " BG_UNIT " 2>/dev/null || true; " \
    "for p in $(pgrep -f '^" BG_BIN "' 2>/dev/null); do kill \"$p\" 2>/dev/null || true; done; " \
    "sleep 1; " \
    "for p in $(pgrep -f '^" BG_BIN "' 2>/dev/null); do kill -9 \"$p\" 2>/dev/null || true; done; "

/* Which payload this build uses: Gen2 (aarch64) reads bgserver/ (the daemon + signed launcher), Gen1 reads bgserver-gen1/ (the daemon alone, run from a
 * systemd unit). Both can sit in one plugin folder (the SDK-format zip); each device loads only its own CPU's .so, so the build decides, nothing is probed.
 * Offline tests (FS_ANY builds, x86) pick with PM_BG_GEN1=0|1. */
static int bg_build_gen1(void) {
#ifdef FS_ANY
    const char *e = getenv("PM_BG_GEN1");
    if (e && *e) return atoi(e);
#endif
#if defined(__aarch64__)
    return 0;
#else
    return 1;
#endif
}

static void bg_src(const mgr_t *m, char *out, size_t n) {   /* this plugin's shipped payload dir, "" if none */
    out[0] = 0;
    if (!m->own[0]) return;
    char d[320];
    snprintf(d, sizeof d, "%s/%s", m->own, bg_build_gen1() ? "bgserver-gen1" : "bgserver");
    if (is_dir(d)) snprintf(out, n, "%s", d);
}

static void bg_content_root(char *out, size_t n) {   /* content drive holding "MPC Documents/Devices"; "" if none usable */
    static const char *roots[] = {"/nvme", "/sdcard", "/data/UserData"};
    out[0] = 0;
    for (int i = 0; i < 3; i++) {
        char d[256];
        snprintf(d, sizeof d, "%s/MPC Documents/Devices", roots[i]);
        if (is_dir(d)) { snprintf(out, n, "%s", roots[i]); return; }
    }
    if (is_dir("/nvme")) snprintf(out, n, "/nvme");   /* exists but Devices not made yet */
}

/* Gen1 (armv7, MPC OS 3.9.x): the payload is the daemon alone (no launcher .so), run as a systemd service whose unit lives in the
 * root image (/etc is an overlay systemd ignores at boot; / is plain ext4, remounted rw for the write). See daemon/install.sh install_force. */
#define BG_GEN1_UNIT_DIR "/usr/lib/systemd/system"
/* / is read-only on Gen1: remount it rw for the unit, and put it back at the END (a remount,ro fails "busy" while anything still has a file open for
 * writing; device, Force 3.9.1.2: the first try failed and the old "|| true" left / read-write). Retry for ~10 s; exit 3 when it still is not read-only. */
#define BG_RO_OPEN \
    "RO=0; case \",$(findmnt -rn -M / -o OPTIONS),\" in *,ro,*) RO=1; mount -o remount,rw / ;; esac; "
#define BG_RO_CLOSE \
    "sync; if [ $RO = 1 ]; then n=0; until mount -o remount,ro / 2>/dev/null; do n=$((n+1)); [ $n -ge 10 ] && exit 3; sleep 1; done; fi; "
static int bg_src_gen1(const mgr_t *m) { (void)m; return bg_build_gen1(); }
static int bg_dev_gen1(void) { return bg_build_gen1(); }

static int bg_is_installed(void) {
    if (bg_dev_gen1()) return access(BG_GEN1_UNIT_DIR "/" BG_UNIT ".service", F_OK) == 0 && access(BG_BIN, F_OK) == 0;
    char root[200]; bg_content_root(root, sizeof root);
    if (!root[0]) return 0;
    char p[360];
    snprintf(p, sizeof p, "%s/%s/openmpc_pm_launch.so", root, BG_SCRIPT_SUB);
    return access(p, F_OK) == 0 && access(BG_BIN, F_OK) == 0;
}

static int bg_is_running(void) {   /* the daemon's transient unit is active */
    return sh("systemctl is-active --quiet " BG_UNIT) == 0;
}

static void bg_refresh(mgr_t *m) {   /* update the cached state shown in SETTINGS */
    char src[340]; bg_src(m, src, sizeof src);
    m->bg_avail = src[0] != 0;
    m->bg_on = bg_is_installed();
    m->bg_run = m->bg_on && bg_is_running();
}

static int bg_install_gen1(mgr_t *m) {   /* 0 ok; 3 installed but / could not be set back to read-only */
    char src[340]; bg_src(m, src, sizeof src);
    if (!src[0]) return -1;
    char cmd[2600];
    snprintf(cmd, sizeof cmd,
        "set -e; "
        "mkdir -p '" BG_BIN_DIR "'; cp '%s/openmpc-pm-daemon' '" BG_BIN "'; chmod 755 '" BG_BIN "'; "
        BG_RO_OPEN
        "D=" BG_GEN1_UNIT_DIR "; mkdir -p $D/multi-user.target.wants; "
        "printf '[Unit]\\nDescription=OpenMPC Plugin Manager background server (LAN web UI on :8790)\\nAfter=data.mount\\n"
        "[Service]\\nType=simple\\nExecStart=" BG_BIN "\\nRestart=always\\nRestartSec=5\\nNice=10\\nIOSchedulingClass=idle\\n"
        "[Install]\\nWantedBy=multi-user.target\\n' > $D/" BG_UNIT ".service; "
        "ln -sf ../" BG_UNIT ".service $D/multi-user.target.wants/" BG_UNIT ".service; "
        "systemctl daemon-reload; "
        BG_STOP
        "systemctl start " BG_UNIT ".service; "
        BG_RO_CLOSE,
        src);
    (void)m;
    return sh(cmd);
}

static int bg_install(mgr_t *m) {   /* 0 ok */
    if (bg_src_gen1(m)) return bg_install_gen1(m);
    char src[340], root[200];
    bg_src(m, src, sizeof src); bg_content_root(root, sizeof root);
    if (!src[0] || !root[0]) return -1;
    char cmd[2200];
    snprintf(cmd, sizeof cmd,
        "set -e; "
        "mkdir -p '%s'; cp '%s/openmpc-pm-daemon' '%s'; chmod 755 '%s'; "
        "mkdir -p '%s/%s'; "
        "cp '%s/openmpc_pm_launch.so' '%s/openmpc_pm_launch.lua' '%s/openmpc_pm_launch.ini' '%s/%s/'; "
        "rm -f /run/openmpc-pm-launch-done; "
        BG_STOP
        "systemd-run --unit=%s --collect --quiet '%s' 2>/dev/null || true",
        BG_BIN_DIR, src, BG_BIN, BG_BIN,
        root, BG_SCRIPT_SUB,
        src, src, src, root, BG_SCRIPT_SUB,
        BG_UNIT, BG_BIN);
    return sh(cmd);
}

/* A plugin update does not touch the daemon that serves the web page (a separate binary in /data/openmpc-pm, running since boot): the old one
 * kept serving the old page (device, 2026-11-16: no APPLY offered for a restarting patch). When the background server is on and this plugin
 * ships a daemon that differs from the installed one, install it again: copy, restart the daemon only, never MPC. Once per process. */
static int bg_stale(const mgr_t *m) {
    char src[340]; bg_src(m, src, sizeof src);
    if (!src[0] || !m->bg_on) return 0;
    char cmd[800];
    snprintf(cmd, sizeof cmd, "[ -f '%s/openmpc-pm-daemon' ] && ! cmp -s '%s/openmpc-pm-daemon' '%s'", src, src, BG_BIN);
    return sh(cmd) == 0;
}

/* The Plugin Manager app (an addin: the mode slot plus this daemon, modeslot/app) runs the background server itself, in the
 * same unit; while it is installed this plugin leaves the server alone: one daemon only (port 8790, one work folder). */
#define APP_DIR "/data/mpc-addins/pm-app"
static int app_installed(void) { return access(APP_DIR "/openmpc-pm-daemon", X_OK) == 0; }

static long long rev_in(const char *path) {   /* a pack revision kept in a file; 0: none */
    long long r = 0;
    FILE *f = fopen(path, "r");
    if (f) { if (fscanf(f, "%lld", &r) != 1) r = 0; fclose(f); }
    return r;
}
/* Where a thumbnail pack goes (DESIGN 6c), after theme_init: this plugin's skins when both themes are in its folder, and the Plugin Manager
 * app's pack store (<APP_DIR>/thumbs, which pm-app-start.sh lays over the app's skin at MPC's start). The app's own engine has only the
 * store. The pack is offered while either is behind it. */
static void tp_targets(mgr_t *m) {
    char a[360];
    long long hp = 0, ha = 0;
    m->tp_plug = !m->theme_app && m->theme_can && m->own[0];
    m->tp_app = app_installed();
    if (m->tp_plug) { snprintf(a, sizeof a, "%s/Plugin Skins/.thumbs-rev", m->own); hp = rev_in(a); }
    if (m->tp_app) ha = rev_in(APP_DIR "/thumbs/rev");
    m->tp_have = m->tp_plug && m->tp_app ? (hp < ha ? hp : ha) : m->tp_plug ? hp : ha;
}

static void bg_heal(mgr_t *m) {
    static int tried;
    if (tried || app_installed() || !bg_stale(m)) return;
    tried = 1;
    int rc = bg_install(m);
    logf_("background server: the installed daemon differs from this plugin's: reinstalled (exit %d)", rc);
    bg_refresh(m);
}

static int bg_uninstall(mgr_t *m) {
    if (bg_dev_gen1()) {
        (void)m;
        return sh("set -e; " BG_STOP
            BG_RO_OPEN
            "rm -f " BG_GEN1_UNIT_DIR "/" BG_UNIT ".service " BG_GEN1_UNIT_DIR "/multi-user.target.wants/" BG_UNIT ".service; "
            "systemctl daemon-reload; "
            "rm -f '" BG_BIN "'; rmdir '" BG_BIN_DIR "' 2>/dev/null || true; "
            BG_RO_CLOSE);
    }
    char root[200]; bg_content_root(root, sizeof root);
    char cmd[1200];
    snprintf(cmd, sizeof cmd,
        BG_STOP
        "rm -rf '%s/%s'; rm -f '%s'; rmdir '%s' 2>/dev/null; "
        "rm -f /run/openmpc-pm-launch-done",
        root[0] ? root : "/nvme", BG_SCRIPT_SUB, BG_BIN, BG_BIN_DIR);
    (void)m;
    return sh(cmd);
}
/* where the settings live before the first device probe (the web page starts with the plugin): the same two folders probe_device() looks in */
static void cfg_base_guess(char *out, size_t n) {
    static const char *dirs[] = {"/media/az01-internal/Settings", "/data/Settings"};
    out[0] = 0;
    for (int i = 0; i < 2 && !out[0]; i++) {
        DIR *sd = opendir(dirs[i]);
        struct dirent *e;
        while (sd && (e = readdir(sd)) && !out[0]) {
            char p[300];
            snprintf(p, sizeof p, "%s/%s/MPC.settings", dirs[i], e->d_name);
            if (e->d_name[0] != '.' && is_file(p)) snprintf(out, n, "%.*s", (int)(strstr(dirs[i], "/Settings") - dirs[i]), dirs[i]);
        }
        if (sd) closedir(sd);
    }
}

static int theme_dirty(const mgr_t *m) { return m->theme_can && m->theme != m->theme_applied; }

/* One line to <path>: tmp, then rename, and only a tmp that was written whole. On a full drive the old file is kept (an empty one, renamed
 * over it, read back as "Internal": the drive pick would not stick, plugin-manager #75). 0 when saved. */
static int save_line(const char *path, const char *line) {
    char t[330];
    snprintf(t, sizeof t, "%s.new", path);
    FILE *fp = fopen(t, "w");
    if (!fp) return -1;
    int bad = fprintf(fp, "%s\n", line) < 0 || fflush(fp);
    bad |= fclose(fp);
    if (!bad && !rename(t, path)) return 0;
    unlink(t);
    return -1;
}

static void theme_save(const mgr_t *m) {   /* tmp, then rename */
    char f[320];
    snprintf(f, sizeof f, "%s/.openmpcpm-theme", m->dev->base);
    if (save_line(f, m->theme ? "light" : "dark")) logf_("could not save the theme choice to %s: is the drive full?", f);
}

/* where a new install goes: the location picked on the restart prompt, else the first usable one */
/* the places a new install can go: "<drive>/VST2 Plugins" on 3.10.1 with VST2 Support on (every writable drive), else the usable Synths folders */
static int ntargets(const mgr_t *m) { return m->dev->vst2 == 2 && m->dev->nvdrv ? m->dev->nvdrv : m->dev->nusable; }
static const char *target_at(const mgr_t *m, int k) { return m->dev->vst2 == 2 && m->dev->nvdrv ? m->dev->vdrv[k] : m->dev->usable[k]; }
static const char *target_name(const mgr_t *m, int k) { return m->dev->vst2 == 2 && m->dev->nvdrv ? m->dev->vname[k] : m->dev->uname[k]; }
static const char *dest(const mgr_t *m) {
    return ntargets(m) ? target_at(m, m->tsel % ntargets(m)) : m->dev->target;
}


/* which of the install targets (ntargets/target_at) is this listed Synths folder? -1: none. With VST2 Support on (3.10.1) a target is
 * "<drive>/VST2 Plugins", so the folder matches by its drive. */
static int loc_target_index(const mgr_t *m, const char *path) {
    char p[220], drive[220];
    snprintf(p, sizeof p, "%s", path);
    for (size_t l = strlen(p); l > 1 && p[l - 1] == '/'; ) p[--l] = 0;
    snprintf(drive, sizeof drive, "%s", p);
    char *sl = strrchr(drive, '/');
    if (sl && sl != drive) *sl = 0;
    for (int k = 0; k < ntargets(m); k++) {
        const char *t = target_at(m, k);
        if (m->dev->vst2 == 2 && m->dev->nvdrv) {
            char td[220];
            snprintf(td, sizeof td, "%s", t);
            char *ts = strrchr(td, '/');
            if (ts && ts != td) *ts = 0;
            if (!strcmp(td, drive)) return k;
        } else if (!strcmp(t, p) || same_folder(t, p)) return k;
    }
    return -1;
}

/* The install location confirmed last time (a restart prompt, usually after CHANGE) is the default for new installs from now on: saved in
 * .openmpcpm-target beside the theme preference. It applies when that folder is a usable location now (a pulled SSD or card falls back to the
 * normal default, and the file is kept for when it is back). An update always stays where the plugin already is. */
static void target_init(mgr_t *m) {
    char f[320], b[260] = "";
    snprintf(f, sizeof f, "%s/.openmpcpm-target", m->dev->base);
    FILE *fp = m->tpick[0] ? NULL : fopen(f, "r");
    m->tsel = 0;
    if (!fp && !m->tpick[0]) return;
    if (!fp) snprintf(b, sizeof b, "%s", m->tpick);
    else {
        if (fgets(b, sizeof b, fp)) b[strcspn(b, "\r\n")] = 0;
        fclose(fp);
    }
    for (int k = 0; b[0] && k < ntargets(m); k++)
        if (!strcmp(target_at(m, k), b)) m->tsel = k;
}

#define PICK_UNSAVED "The drive choice could not be saved (no room for settings): it holds until MPC restarts"
static int target_save(mgr_t *m) {   /* 0 when saved; else the pick is kept in memory */
    char f[320], d[260];
    snprintf(f, sizeof f, "%s/.openmpcpm-target", m->dev->base);
    snprintf(d, sizeof d, "%s", dest(m));
    int bad = save_line(f, d);
    snprintf(m->tpick, sizeof m->tpick, "%s", bad ? d : "");
    if (bad) logf_("could not save the drive choice to %s: is the drive full?", f);
    return bad;
}

/* 3.10.1 (VST2 Support on): where an install or update goes. An update stays on the drive the plugin is already on ("<that drive>/VST2
 * Plugins"); only a new install goes to the picked location. Before 1.3.1 an update went to the picked location too, so updating a plugin on
 * the SD card while internal storage was picked left the SD copy in place and added a second one on internal (danjohnny5, 2026-11-16: three
 * Plugin Managers after updating it). */
static int loc_target_index(const mgr_t *m, const char *path);
static const char *vst2_target(const mgr_t *m, const pkg_t *p) {
    int k = p->synths[0] ? loc_target_index(m, p->synths) : -1;
    if (k >= 0) return target_at(m, k);
    /* Installed in a "VST2 Plugins" folder whose drive is no longer offered (under 64 MB free): the update still goes there, where the
     * installer says there is no room, rather than making a second copy on the picked drive (#75) */
    const char *leaf = strrchr(p->synths, '/');
    if (p->installed[0] && leaf && !strcmp(leaf, "/VST2 Plugins") && is_dir(p->synths)) return p->synths;
    return dest(m);
}

/* Can this folder hold a symbolic link? FAT, exFAT and NTFS cannot (Gen2's internal /nvme is exFAT). Asked of a package that needs
 * links, not of a drive in general: most plugins ship none. */
static int can_link(const char *dir) {
#ifdef FS_ANY
    if (getenv("PM_NOLINKS")) return 0;   /* tests: a container's overlay stores links, an exFAT drive does not */
#endif
    char l[320];
    snprintf(l, sizeof l, "%s/.pm-link-test", dir);
    unlink(l);
    int ok = symlink("x", l) == 0;
    unlink(l);
    return ok;
}

/* does the unpacked package's MODES file (install.sh restores these after a copy that loses them) list a symbolic link? ("l", tab, ...) */
static int needs_links(const char *pkgdir) {
    char f[600], line[1024];
    int n = 0;
    snprintf(f, sizeof f, "%s/MODES", pkgdir);
    FILE *fp = fopen(f, "r");
    while (fp && fgets(line, sizeof line, fp)) if (line[0] == 'l' && line[1] == '\t') { n = 1; break; }
    if (fp) fclose(fp);
    return n;
}

/* the Synths folder this plugin runs from: proof that MPC loads plugins (and their skins) from there */
static void own_synths(char *out, size_t n) {
    Dl_info di;
    out[0] = 0;
    if (!dladdr((void *)own_synths, &di) || !di.dli_fname || di.dli_fname[0] != '/') return;
    snprintf(out, n, "%s", di.dli_fname);
    for (int i = 0; i < 2; i++) { char *sl = strrchr(out, '/'); if (sl && sl != out) *sl = 0; }
}

static void probe_device(device_t *d) {
    memset(d, 0, sizeof *d);
    struct utsname u;
    snprintf(d->arch, sizeof d->arch, "%s", uname(&u) == 0 ? u.machine : "?");
    {   /* which MPC this is, for the catalog's per-device entries */
        char mb[96] = "";
        FILE *mf = fopen("/proc/device-tree/model", "r");
#ifdef FS_ANY
        if (getenv("PM_MODEL")) snprintf(mb, sizeof mb, "%s", getenv("PM_MODEL")); else
#endif
        if (mf && fgets(mb, sizeof mb, mf)) {}
        if (mf) fclose(mf);
        char *p = mb;
        if (!strncmp(p, "Akai Professional ", 18)) p += 18;
        size_t k = 0;
        for (; *p && *p != '\n' && k + 1 < sizeof d->model_id; p++) d->model_id[k++] = *p == ' ' ? '-' : (*p >= 'A' && *p <= 'Z') ? *p + 32 : *p;
        d->model_id[k] = 0;
    }
    int gen2 = !strcmp(d->arch, "aarch64");
    /* Gen2 (aarch64: Live III, confirmed; One G2/Key(s) G2 assumed to match): Settings lives under /data, not
     * /media/az01-internal (that path doesn't exist at all on a verity rootfs with no /sdcard). Same two-glob
     * fallback as mpc-store.sh. */
    static const char *settings_dirs[] = {"/media/az01-internal/Settings", "/data/Settings"};
    struct dirent *e;
    for (int si = 0; si < 2 && !d->settings[0]; si++) {
        DIR *sd = opendir(settings_dirs[si]);
        while (sd && (e = readdir(sd)) && !d->settings[0]) {
            char p[300];
            snprintf(p, sizeof p, "%s/%s/MPC.settings", settings_dirs[si], e->d_name);
            if (e->d_name[0] != '.' && is_file(p)) snprintf(d->settings, sizeof d->settings, "%s", p);
        }
        if (sd) closedir(sd);
    }
    char *x = d->settings[0] ? slurp(d->settings, 4 << 20) : NULL;
    if (x) {
        char *a = strstr(x, "<SynthContentLocations>"), *b = a ? strstr(a, "</SynthContentLocations>") : NULL;
        d->hasloclist = a && b;
        for (char *p = a; b && d->nloc < 8 && (p = strstr(p, "<Location>")) && p < b; ) {
            p += 10;
            char *q = strstr(p, "</Location>");
            if (!q || q > b) break;
            snprintf(d->loc[d->nloc++], sizeof d->loc[0], "%.*s", (int)(q - p), p);
        }
        for (char *p = x; (p = strstr(p, "<VALUE name=\"pluginList")); p++) {   /* which plugin lists exist (Gen2 may differ) */
            char *k = p + 13, *q = strchr(k, '"');   /* past '<VALUE name="' */
            if (q && strlen(d->keys) + (size_t)(q - k) + 2 < sizeof d->keys) strncat(d->keys, k, q - k), strcat(d->keys, " ");
        }
        /* Gen2 (aarch64) keeps its own plugin list, pluginList-arm-64bit, separate from pluginList-arm */
        a = strstr(x, gen2 ? "<VALUE name=\"pluginList-arm-64bit\">" : "<VALUE name=\"pluginList-arm\">");
        b = a ? strstr(a, "</VALUE>") : NULL;
        for (char *p = a; b && d->nent < (int)(sizeof d->ent / sizeof d->ent[0]) && (p = strstr(p, "<PLUGIN ")) && p < b; p++) {
            char *q = strstr(p, "/>");
            if (!q) break;
            entry_t *en = &d->ent[d->nent++];
            for (char *c = p; c < q; c++) if (*c == '\n' || *c == '\r' || *c == '\t') *c = ' ';
            attr(p, q, "name", en->name, sizeof en->name);
            attr(p, q, "uid", en->uid, sizeof en->uid);
            attr(p, q, "file", en->file, sizeof en->file);
        }
        d->vst2 = strstr(x, "Enhancements.VST2Support\" val=\"1\"") ? 2 : strstr(x, "Enhancements.VST2Support") ? 1 : 0;
        d->enh = strstr(x, "Enhancements.Enabled\" val=\"1\"") ? 2 : strstr(x, "Enhancements.Enabled") ? 1 : 0;
        free(x);
    }
    /* internal storage first (One: /media/az01-internal, Force: /sdcard = /media/az01-internal-sd, Gen2: /nvme, One Gen2: /storage on a loop
     * image, told by the mount's device): a
     * plugin on a USB stick or card disappears with it; any other good location only as a last resort */
    for (int pass = 0; pass < 2; pass++)
        for (int i = 0; i < d->nloc; i++) {
            int internal = !strncmp(d->loc[i], "/media/az01-internal", 20) || !strncmp(d->loc[i], "/sdcard/", 8)
                            || !strncmp(d->loc[i], "/nvme/", 6) || internal_device(d->loc[i]);
            if (!(pass || internal) || !good_target(d->loc[i])) continue;
            char u[200];
            snprintf(u, sizeof u, "%s", d->loc[i]);
            for (size_t l = strlen(u); l > 1 && u[l - 1] == '/'; ) u[--l] = 0;   /* a trailing "/" is the same folder */
            /* the same folder by another path (a Force's /sdcard and /media/az01-internal-sd, a bind mount) counts once: compared by
             * device and inode, of the folder or, when it is not made yet, of its parent */
            int dup = 0;
            for (int k = 0; k < d->nusable; k++) if (!strcmp(d->usable[k], u) || same_folder(d->usable[k], u)) dup = 1;
            if (!dup && d->nusable < 8) {
                const char *lab = !strncmp(u, "/media/", 7) && !internal ? u + 7 : NULL;
                snprintf(d->uname[d->nusable], sizeof d->uname[0], "%.*s", lab ? (int)strcspn(lab, "/") : 8, lab ? lab : "Internal");
                snprintf(d->usable[d->nusable++], sizeof d->usable[0], "%s", u);
            }
        }
    /* drives MPC does not list: a mounted drive under /media/<label> with no entry for its Synths folder (LOCATIONS offers REGISTER) */
    {
#ifdef FS_ANY
        FILE *mf = fopen(!access("/tmp/pm-mounts", R_OK) ? "/tmp/pm-mounts" : "/proc/mounts", "r");
#else
        FILE *mf = fopen("/proc/mounts", "r");
#endif
        char mdev[128], mmnt[256], mtype[32], mopts[512];
        while (mf && fscanf(mf, "%127s %255s %31s %511s %*d %*d", mdev, mmnt, mtype, mopts) == 4 && d->ncand < 8) {
            mount_unescape(mmnt);
            if (strncmp(mmnt, "/media/", 7) || strchr(mmnt + 7, '/') || !mmnt[7] || !strncmp(mmnt + 7, "az01-internal", 13)) continue;
            char c[200];
            snprintf(c, sizeof c, "%s/Synths", mmnt);
            if (strlen(mmnt) > 180 || !safe(c) || strpbrk(c, "&<>\"|")) continue;
            int listed = 0;
            for (int k = 0; k < d->nloc; k++) if (!strcmp(d->loc[k], c) || same_folder(d->loc[k], c)) listed = 1;
            for (int k = 0; k < d->ncand; k++) if (!strcmp(d->cand[k], c)) listed = 1;
            if (!listed) snprintf(d->cand[d->ncand++], sizeof d->cand[0], "%s", c);
        }
        if (mf) fclose(mf);
    }
    if (d->nusable) snprintf(d->target, sizeof d->target, "%s", d->usable[0]);
    if (d->target[0]) snprintf(d->via, sizeof d->via, "SynthContentLocations");
    /* 3.10.1 with VST2 Support on loads plugins from "<drive>/VST2 Plugins" on any drive and draws the skin from the plugin's own folder,
     * so MPC's Synths list does not decide where a plugin can go. With no usable Synths folder (all noexec, read-only, full: a user report,
     * 2026-11-13) the internal drive's VST2 Plugins is the target: it must be read-write and kept, not exec (MPC remounts it for VST2). */
    if (d->vst2 == 2 && !d->target[0]) {
        const char *roots[16];
        char lroot[8][200];
        int nr = 0;
        for (int i = 0; i < d->nloc && i < 8; i++) {
            snprintf(lroot[i], sizeof lroot[i], "%s", d->loc[i]);
            char *sl = strrchr(lroot[i], '/');
            if (!sl || sl == lroot[i] || strcmp(sl, "/Synths")) continue;
            *sl = 0;
            int internal = !strncmp(lroot[i], "/media/az01-internal", 20) || !strncmp(lroot[i], "/sdcard", 7)
                           || !strncmp(lroot[i], "/nvme", 5) || internal_device(lroot[i]);
            if (internal) roots[nr++] = lroot[i];
        }
        roots[nr++] = "/nvme"; roots[nr++] = "/storage"; roots[nr++] = "/media/az01-internal"; roots[nr++] = "/sdcard";
        /* On a unit with a content drive of its own (Key 37: /storage, also /media/acvs-content) MPC does not scan the data partition's
         * VST2 Plugins: on a Key 37 on 3.10.1.12 (2026-11-20) a plugin there was never opened, the one in /storage was read at start.
         * With /storage full the Manager put plugins there, and they never showed up. Where there is no such drive it stays a candidate. */
        int content_drive = own_mount("/storage") || own_mount("/nvme") || own_mount("/media/acvs-content");
        for (int i = 0; i < nr && !d->target[0]; i++) {
            char fs[32] = "", vd[220];
            int rw = 0, ex = 0;
            struct statvfs sv;
            if (content_drive && !strcmp(roots[i], "/media/az01-internal")) continue;
            if (!is_dir(roots[i]) || !safe(roots[i]) || !mount_of(roots[i], fs, sizeof fs, &rw, &ex) || !rw) continue;
            if (!strcmp(fs, "tmpfs") || !strcmp(fs, "ramfs") || !strcmp(fs, "devtmpfs") || !strcmp(fs, "squashfs") || !strcmp(fs, "erofs")
                || !strcmp(fs, "iso9660") || !strcmp(fs, "cramfs")) continue;
            if (statvfs(roots[i], &sv) || (unsigned long long)sv.f_bavail * sv.f_frsize < 64ull << 20) continue;
            snprintf(vd, sizeof vd, "%s/VST2 Plugins", roots[i]);
            snprintf(d->target, sizeof d->target, "%s", vd);
            snprintf(d->via, sizeof d->via, "VST2 Plugins, no usable Synths folder");
        }
        /* No internal drive can take it (read-only, full): a drive that is plugged in can. 3.10.1 loads from "<drive>/VST2 Plugins" on
         * any drive, the same drives the drive menu offers below. A Force with a usable SSD said "No install location". */
#ifdef FS_ANY
        FILE *xf = d->target[0] ? NULL : fopen(!access("/tmp/pm-mounts", R_OK) ? "/tmp/pm-mounts" : "/proc/mounts", "r");
#else
        FILE *xf = d->target[0] ? NULL : fopen("/proc/mounts", "r");
#endif
        char xd[128], xm[256], xt[32], xo[512];
        while (xf && !d->target[0] && fscanf(xf, "%127s %255s %31s %511s %*d %*d", xd, xm, xt, xo) == 4) {
            struct statvfs sv;
            mount_unescape(xm);
            const char *lab = xm + 7;
            if (strncmp(xm, "/media/", 7) || !*lab || strchr(lab, '/') || !strncmp(lab, "az01-internal", 13) || !strncmp(lab, "acvs-", 5)) continue;
            if (strncmp(xo, "rw", 2) || (xo[2] && xo[2] != ',') || !strcmp(xt, "tmpfs") || !strcmp(xt, "ramfs") || !strcmp(xt, "squashfs")) continue;
            if (strlen(xm) > 180 || !safe(xm) || !is_dir(xm)) continue;
            if (statvfs(xm, &sv) || (unsigned long long)sv.f_bavail * sv.f_frsize < 64ull << 20) continue;
            snprintf(d->target, sizeof d->target, "%s/VST2 Plugins", xm);
            snprintf(d->via, sizeof d->via, "VST2 Plugins on %.40s, no usable internal drive", lab);
        }
        if (xf) fclose(xf);
    }
    /* No fallback: MPC draws a plugin's skin only from a listed content location (docs/NOTES.md in mpc-vst-plugins, 2026-10-27),
     * so a folder that is not on the list would install a plugin that loads with no skin. With nothing usable listed the
     * manager says so (problem "No install location", every location and its reason in device.txt) and installs nothing. */
    for (size_t l = strlen(d->target); l > 1 && d->target[l - 1] == '/'; ) d->target[--l] = 0;
    /* MPC OS 3.10.1 lists only plugins in "<drive>/VST2 Plugins/<Mfr> - VST - <Name>/" with a plugin.json (MPC.settings entries are no longer
     * shown, though saved projects still load them; device-tested on a Live III, 2026-10-31). The folder goes on the target's drive. */
    if (d->vst2 && d->target[0]) {
        char drive[200];
        snprintf(drive, sizeof drive, "%s", d->target);
        char *sl = strrchr(drive, '/');
        if (sl && sl != drive) *sl = 0;
        snprintf(d->vst2dir, sizeof d->vst2dir, "%s/VST2 Plugins", drive);
        for (int k = 0; k < d->nusable; k++) {
            DIR *sd = opendir(d->usable[k]);
            while (sd && (e = readdir(sd))) {
                char pj[520], pd[460];
                if (e->d_name[0] == '.' || !strstr(e->d_name, " - VST - ")) continue;
                snprintf(pd, sizeof pd, "%s/%s", d->usable[k], e->d_name);
                snprintf(pj, sizeof pj, "%s/%s/plugin.json", d->vst2dir, e->d_name);
                if (!is_dir(pd) || is_file(pj)) continue;
                DIR *pdd = opendir(pd);   /* a folder with a .so: a plugin, not just its user files */
                struct dirent *f;
                int so = 0;
                while (pdd && !so && (f = readdir(pdd))) { size_t l = strlen(f->d_name); so = l > 3 && !strcmp(f->d_name + l - 3, ".so"); }
                if (pdd) closedir(pdd);
                d->nmove += so;
            }
            if (sd) closedir(sd);
        }
    }
    /* 3.10.1 scans "VST2 Plugins" at the root of every drive and draws the skin from the plugin's own folder, so (unlike Synths) any writable
     * drive works: the internal one, then each /media/<label> mount (an SD card, a USB drive). Akai's own mounts are left out. A noexec drive
     * is offered: MPC remounts it with exec for VST2 plugins (firmware strings, 2026-10-31; not yet seen on a device). */
    if (d->vst2 == 2 && d->vst2dir[0]) {
        snprintf(d->vdrv[0], sizeof d->vdrv[0], "%s", d->vst2dir);
        if (!strncmp(d->vst2dir, "/media/", 7) && strncmp(d->vst2dir + 7, "az01-internal", 13))   /* the target is a plugged-in drive: its label */
            snprintf(d->vname[0], sizeof d->vname[0], "%.*s", (int)strcspn(d->vst2dir + 7, "/") > 20 ? 20 : (int)strcspn(d->vst2dir + 7, "/"), d->vst2dir + 7);
        else
        snprintf(d->vname[0], sizeof d->vname[0], "Internal");
        d->nvdrv = 1;
#ifdef FS_ANY
        FILE *mf = fopen(!access("/tmp/pm-mounts", R_OK) ? "/tmp/pm-mounts" : "/proc/mounts", "r");
#else
        FILE *mf = fopen("/proc/mounts", "r");
#endif
        char dv[128], mnt[256], ty[32], op[512];
        while (mf && d->nvdrv < 4 && fscanf(mf, "%127s %255s %31s %511s %*d %*d", dv, mnt, ty, op) == 4) {
            mount_unescape(mnt);
            const char *lab = mnt + 7;
            if (strncmp(mnt, "/media/", 7) || !*lab || strchr(lab, '/') || !strncmp(lab, "az01-internal", 13) || !strncmp(lab, "acvs-", 5)) continue;
            if (strncmp(op, "rw", 2) || (op[2] && op[2] != ',') || !strcmp(ty, "tmpfs") || !strcmp(ty, "ramfs") || !strcmp(ty, "squashfs")) continue;
            if (!safe(mnt) || strstr(d->vst2dir, mnt) == d->vst2dir || !is_dir(mnt)) continue;   /* the internal drive is already first */
            snprintf(d->vdrv[d->nvdrv], sizeof d->vdrv[0], "%s/VST2 Plugins", mnt);
            snprintf(d->vname[d->nvdrv], sizeof d->vname[0], "%.20s", lab);
            d->nvdrv++;
        }
        if (mf) fclose(mf);
    }
    /* Move also covers each drive's Synths folder that is not in SynthContentLocations (a USB stick or SD card that held plugins on 3.9.1;
     * Live III, 2026-11-13: plugins on a flash drive and no Move offered). They are copied to that drive's own VST2 Plugins (vst2.sh). */
    for (int k = 1; d->vst2 == 2 && k < d->nvdrv; k++) {
        char drive[220], syn[240];
        snprintf(drive, sizeof drive, "%s", d->vdrv[k]);
        char *sl = strrchr(drive, '/');
        if (!sl) continue;
        *sl = 0;
        snprintf(syn, sizeof syn, "%s/Synths", drive);
        int listed = 0;
        for (int u = 0; u < d->nusable && !listed; u++) listed = !strcmp(d->usable[u], syn);
        if (listed || !is_dir(syn)) continue;   /* a listed one was counted above */
        DIR *sd = opendir(syn);
        struct dirent *e;
        while (sd && (e = readdir(sd))) {
            char pj[520], pd[460];
            if (e->d_name[0] == '.' || !strstr(e->d_name, " - VST - ")) continue;
            snprintf(pd, sizeof pd, "%s/%s", syn, e->d_name);
            snprintf(pj, sizeof pj, "%s/%s/plugin.json", d->vdrv[k], e->d_name);
            if (!is_dir(pd) || is_file(pj)) continue;
            DIR *pdd = opendir(pd);
            struct dirent *f;
            int so = 0;
            while (pdd && !so && (f = readdir(pdd))) { size_t l = strlen(f->d_name); so = l > 3 && !strcmp(f->d_name + l - 3, ".so"); }
            if (pdd) closedir(pdd);
            d->nmove += so;
        }
        if (sd) closedir(sd);
    }
    /* 3.10.1 lists plugin folders in VST2 Plugins whether or not MPC.settings has an entry (copied by hand, by the installer app, an SDK
     * zip): each "<maker> - VST - <name>" folder with a plugin.json naming its binary counts as installed, as an entry built from that
     * plugin.json (name, uid, file64 on aarch64 / file32 on armv7, else "file"). Without this such plugins were offered again. */
    /* With VST2 Support switched off again, only closed-source plugins are read from there (their mpc-plugin.json says so): one that is
     * installed stays under INSTALLED and UPDATES, so it can be updated or removed. */
    char off[8][240];   /* the "VST2 Plugins" folders to look in while it is off: the internal drive's and each /media drive's */
    int noff = 0;
    if (d->vst2 == 1 && d->vst2dir[0]) {
        snprintf(off[noff++], sizeof off[0], "%s", d->vst2dir);
        DIR *md = opendir("/media");
        struct dirent *me;
        while (md && noff < 8 && (me = readdir(md))) {
            if (me->d_name[0] == '.') continue;
            snprintf(off[noff], sizeof off[0], "/media/%.200s/VST2 Plugins", me->d_name);
            if (strcmp(off[noff], d->vst2dir) && is_dir(off[noff])) noff++;
        }
        if (md) closedir(md);
    }
    for (int v = 0; v < (d->vst2 == 2 ? d->nvdrv : noff); v++) {
        const char *vdir = d->vst2 == 2 ? d->vdrv[v] : off[v];
        DIR *vd = opendir(vdir);
        struct dirent *ve;
        while (vd && d->nent < (int)(sizeof d->ent / sizeof d->ent[0]) && (ve = readdir(vd))) {
            if (ve->d_name[0] == '.' || !strstr(ve->d_name, " - VST - ")) continue;
            char pj[540], name[64] = "", uid[24] = "", bin[160] = "", file[256];
            if (d->vst2 != 2) {
                snprintf(pj, sizeof pj, "%s/%s/mpc-plugin.json", vdir, ve->d_name);
                manifest_t mf = {{0}, {0}, {0}, {0}};
                char *mj = slurp(pj, 64 << 10);
                if (mj) { jobject(mj, manifest_member, &mf); free(mj); }
                if (strcmp(mf.source, "closed")) continue;
            }
            snprintf(pj, sizeof pj, "%s/%s/plugin.json", vdir, ve->d_name);
            char *js = slurp(pj, 64 << 10);
            if (!js) continue;
            const char *keys[4] = { "\"name\"", "\"uid\"", !strcmp(d->arch, "aarch64") ? "\"file64\"" : "\"file32\"", "\"file\"" };
            char *outs[4] = { name, uid, bin, bin };
            size_t lens[4] = { sizeof name, sizeof uid, sizeof bin, sizeof bin };
            for (int q = 0; q < 4; q++) {
                if (q == 3 && bin[0]) break;
                char *k = strstr(js, keys[q]);
                if (k && (k = strchr(k + strlen(keys[q]), ':')) && (k = strchr(k, '"'))) {
                    /* decoded as JSON: a tool that escapes non-ASCII writes "\u03c0MorpH", which is the name "πMorpH" (open-mpc/plugin-manager#89) */
                    outs[q][0] = 0;
                    if (!jstr(k, outs[q], lens[q])) outs[q][0] = 0;
                }
            }
            free(js);
            if (!bin[0] || strstr(bin, "..") || bin[0] == '/') continue;
            if (snprintf(file, sizeof file, "%s/%s/%s", vdir, ve->d_name, bin) >= (int)sizeof file || !is_file(file)) continue;
            const char *u = (uid[0] == '0' && (uid[1] == 'x' || uid[1] == 'X')) ? uid + 2 : uid;
            int dup = 0;
            for (int k = 0; k < d->nent && !dup; k++) dup = !strcmp(d->ent[k].file, file) || (u[0] && !strcasecmp(d->ent[k].uid, u));
            if (dup) continue;
            entry_t *en = &d->ent[d->nent++];
            snprintf(en->name, sizeof en->name, "%s", name);
            snprintf(en->uid, sizeof en->uid, "%s", u);
            snprintf(en->file, sizeof en->file, "%s", file);
        }
        if (vd) closedir(vd);
    }
    /* the manager's own record of versions it installed, next to the Settings folder */
    snprintf(d->base, sizeof d->base, "%s", d->settings);
    char *cut = strstr(d->base, "/Settings/");
    if (cut) *cut = 0; else snprintf(d->base, sizeof d->base, "/media/az01-internal");
    snprintf(d->state, sizeof d->state, "%s/.openmpcpm-installed", d->base);
    d->systemd_run = on_path("systemd-run");
    d->cgroup2 = is_file("/sys/fs/cgroup/cgroup.procs");
    /* addins: one folder per id under ADDINS_DIR, each with the addin.manifest the installer wrote (ADDIN_ID,
     * ADDIN_VERSION, plain shell assignments) and a copy of its uninstall.sh; a folder without one was made by hand */
    char parent[64];
    snprintf(parent, sizeof parent, "%s", ADDINS_DIR);
    char *ps = strrchr(parent, '/');
    if (ps && ps != parent) *ps = 0;
    /* writable: the folder itself when it is there (it can be read-only on its own: a bind mount, a mod's overlay), else its parent */
    if (is_dir(ADDINS_DIR) ? access(ADDINS_DIR, W_OK) == 0 : is_dir(parent) && access(parent, W_OK) == 0)
        snprintf(d->addins, sizeof d->addins, "%s", ADDINS_DIR);
    DIR *ad = d->addins[0] ? opendir(d->addins) : NULL;
    while (ad && (e = readdir(ad)) && d->naddin < 32) {
        addin_t *a = &d->addin[d->naddin];
        char mp[300];
        if (e->d_name[0] == '.' || !safe(e->d_name)) continue;
        snprintf(a->folder, sizeof a->folder, "%s/%s", d->addins, e->d_name);
        snprintf(mp, sizeof mp, "%s/addin.manifest", a->folder);
        char *mf = slurp(mp, 64 << 10);
        if (!mf) continue;
        a->id[0] = a->version[0] = 0;
        for (char *l = mf; l; ) {
            char *nl = strchr(l, '\n'), *val = NULL, *out = NULL;
            size_t n = 0;
            if (!strncmp(l, "ADDIN_ID=", 9)) val = l + 9, out = a->id, n = sizeof a->id;
            else if (!strncmp(l, "ADDIN_VERSION=", 14)) val = l + 14, out = a->version, n = sizeof a->version;
            if (val) {
                size_t len = strcspn(val, "\r\n");
                if (len >= 2 && (*val == '"' || *val == '\'')) val++, len -= 2;   /* the installer quotes values */
                snprintf(out, n, "%.*s", (int)len, val);
            }
            l = nl ? nl + 1 : NULL;
        }
        snprintf(mp, sizeof mp, "%s/uninstall.sh", a->folder);
        a->removable = is_file(mp);
        free(mf);
        if (a->id[0] && safe(a->id)) d->naddin++;
    }
    if (ad) closedir(ad);
    const char *pb = !d->settings[0] ? "No MPC.settings"
                   : !d->target[0] ? "No install location"
                   : !on_path("systemctl") ? "No systemctl"
                   : !d->systemd_run && !d->cgroup2 ? "No systemd-run"
                   : !on_path("unzip") ? "No unzip"
                   : !on_path("sha256sum") ? "No sha256sum"
                   : !curl_load() ? "No libcurl" : "";
    snprintf(d->problem, sizeof d->problem, "%s", pb);
}

/* The device's glibc ("2.39"), asked of the running system; tests: PM_GLIBC. MPC OS 2.x ships 2.32, 3.x 2.39 (docs/NOTES.md), so
 * a glibc below 2.39 reads as OS 2.x: an inference, said as such in the message. */
static const char *dev_glibc(void) {
    const char *g = getenv("PM_GLIBC");
    return g ? g : gnu_get_libc_version();
}
static int glibc_less(const char *a, const char *b) {   /* a < b, as "major.minor" */
    int a1 = 0, a2 = 0, b1 = 0, b2 = 0;
    sscanf(a, "%d.%d", &a1, &a2);
    sscanf(b, "%d.%d", &b1, &b2);
    return a1 != b1 ? a1 < b1 : a2 < b2;
}
/* MPC caches every skin image it draws in /var/volatile/tmp/filmstrips, a RAM disk that only a reboot empties. Once it is full, new images fail to
 * draw (black patches: Live III, 2026-10-28, 3497 files, 4 GB, 100%). Returns the percent used, or -1 when there is no such volume. */
static int cache_used_pct(void) {
    struct statvfs sv;
    const char *dir = "/var/volatile";
#ifdef FS_ANY
    if (getenv("PM_CACHE_PCT")) return atoi(getenv("PM_CACHE_PCT"));   /* tests: a full RAM disk cannot be made in a container */
#endif
    if (statvfs(dir, &sv) || !sv.f_blocks) return -1;
    return (int)(100.0 * (1.0 - (double)sv.f_bavail / (double)sv.f_blocks) + 0.5);
}

static void write_report(const device_t *d) {
    FILE *f = fopen(WORK "/device.txt", "w");
    if (!f) return;
    struct utsname u;
    if (uname(&u) == 0) fprintf(f, "uname: %s %s %s\n", u.machine, u.release, u.version);
    char *os = slurp("/etc/os-release", 4096);
    if (os) { char *v = strstr(os, "VERSION="); if (v) fprintf(f, "os: %.*s\n", (int)strcspn(v, "\n"), v); free(os); }
    { int cp = cache_used_pct(); if (cp >= 0) fprintf(f, "image cache: /var/volatile %d%% used (85%% or more: skins draw black patches)\n", cp); }
    fprintf(f, "glibc: %s (reads as MPC OS %s)\n", dev_glibc(), glibc_less(dev_glibc(), "2.39") ? "2.x" : "3.x");
    fprintf(f, "settings: %s\nplugin lists: %s\nstate: %s\n", d->settings[0] ? d->settings : "(not found)", d->keys, d->state);
    char why[320], own[200];
    for (int i = 0; i < d->nloc; i++) {
        const char *bad = bad_target(d->loc[i], why, sizeof why);
        fprintf(f, "location: %s  (%s)\n", d->loc[i], bad ? bad : "usable");
    }
    for (int k = 0; k < d->nusable; k++) fprintf(f, "usable: %s\n", d->usable[k]);
    own_synths(own, sizeof own);
    fprintf(f, "manager folder: %s\ninstall target: %s%s%s%s\n", own[0] ? own : "(unknown)", d->target[0] ? d->target : "(none)",
            d->via[0] ? "  (from " : "", d->via, d->via[0] ? ")" : "");
    fprintf(f, "vst2: %s%s%s\n", d->vst2 == 2 ? "on" : d->vst2 == 1 ? "off" : "none (MPC OS before 3.10.1)", d->vst2dir[0] ? "  " : "", d->vst2dir);
    if (d->vst2) fprintf(f, "enhancements: %s\n", d->enh == 2 ? "on" : d->enh == 1 ? "off" : "none");
    if (d->vst2) fprintf(f, "vst2 to move: %d\n", d->nmove);
    for (int i = 0; i < d->nvdrv; i++) fprintf(f, "vst2 drive: %s  (%s)\n", d->vdrv[i], d->vname[i]);
    fprintf(f, "addins: %s\n", d->addins[0] ? d->addins : "(" ADDINS_DIR " not usable)");
    for (int i = 0; i < d->naddin; i++)
        fprintf(f, "addin: %s %s %s%s\n", d->addin[i].id, d->addin[i].version, d->addin[i].folder, d->addin[i].removable ? "" : "  (no uninstall.sh)");
    fprintf(f, "tools: systemctl=%d systemd-run=%d cgroup2=%d unzip=%d sha256sum=%d libcurl=%d ca-bundle=%d\n",
            on_path("systemctl"), d->systemd_run, d->cgroup2, on_path("unzip"), on_path("sha256sum"), curl_load(),
            is_file("/etc/ssl/certs/ca-certificates.crt"));
    char *env = getenv("LD_PRELOAD");
    fprintf(f, "MPC LD_PRELOAD: %s\n", env ? env : "(none)");
    for (int i = 0; i < d->nent; i++)
        fprintf(f, "plugin: %s uid=%s file=%s%s\n", d->ent[i].name, d->ent[i].uid, d->ent[i].file, is_file(d->ent[i].file) ? "" : "  (MISSING)");
    fprintf(f, "problem: %s\n", d->problem[0] ? d->problem : "none");
    fclose(f);
}


/* A folder in a content location with a plugin-meta.xml whose file= exists but that MPC's list has no entry for (by file or uid): copied by hand,
 * or dropped from the list while a card was out. The card offers REGISTER: the entry is added from plugin-meta.xml by the installer's own awk
 * (apply.sh, MPC stopped, settings backed up). %payload-path% in the entry stands for the content location. */
static const char *xml_attr(const char *s, const char *attr, char *out, size_t n) {
    char pat[40];
    snprintf(pat, sizeof pat, " %s=\"", attr);
    const char *p = strstr(s, pat);
    out[0] = 0;
    if (!p) return NULL;
    p += strlen(pat);
    const char *e = strchr(p, '"');
    if (!e || (size_t)(e - p) >= n) return NULL;
    memcpy(out, p, e - p);
    out[e - p] = 0;
    return out;
}

static void detect_orphans(device_t *d) {
    d->norphan = 0;
    for (int u = 0; u < d->nusable; u++) {
        DIR *dp = opendir(d->usable[u]);
        struct dirent *e;
        while (dp && (e = readdir(dp)) && d->norphan < 8) {
            char meta[640], el[1500], file[320], uid[16], *s, *a, *b;
            if (e->d_name[0] == '.' || !safe(e->d_name)) continue;
            snprintf(meta, sizeof meta, "%s/%s/plugin-meta.xml", d->usable[u], e->d_name);
            if (!(s = slurp(meta, 16 << 10))) continue;
            if (!(a = strstr(s, "<PLUGIN")) || !(b = strstr(a, "/>"))) { free(s); continue; }
            snprintf(el, sizeof el, "%.*s", (int)(b + 2 - a), a);
            free(s);
            for (char *q = el; *q; q++) if (*q == '\n' || *q == '\r' || *q == '\t') *q = ' ';
            char *pp = strstr(el, "%payload-path%");   /* the content location the folder is in */
            if (pp) {
                char rest[1500];
                snprintf(rest, sizeof rest, "%s", pp + strlen("%payload-path%"));
                snprintf(pp, sizeof el - (pp - el), "%s%s", d->usable[u], rest);
            }
            if (!xml_attr(el, "file", file, sizeof file) || !xml_attr(el, "uid", uid, sizeof uid) || !is_file(file) || !safe(file)) continue;
            int listed = 0;
            for (int k = 0; k < d->nent && !listed; k++) listed = !strcmp(d->ent[k].file, file) || !strcasecmp(d->ent[k].uid, uid);
            if (listed) continue;
            int o = d->norphan++;
            snprintf(d->orphan[o].folder, sizeof d->orphan[o].folder, "%s/%s", d->usable[u], e->d_name);
            snprintf(d->orphan[o].file, sizeof d->orphan[o].file, "%s", file);
            snprintf(d->orphan[o].uid, sizeof d->orphan[o].uid, "%s", uid);
            snprintf(d->orphan[o].entry, sizeof d->orphan[o].entry, "%s", el);
            char nm[64], ins[8];
            snprintf(d->orphan[o].name, sizeof d->orphan[o].name, "%s", xml_attr(el, "name", nm, sizeof nm) ? nm : e->d_name);
            d->orphan[o].inst = xml_attr(el, "isInstrument", ins, sizeof ins) && ins[0] == '1';
        }
        if (dp) closedir(dp);
    }
}

static int add_orphans(const device_t *d, pkg_t *pkg, int n) {
    for (int o = 0; o < d->norphan && n < MAXPKG; o++) {
        pkg_t *p = &pkg[n++];
        memset(p, 0, sizeof *p);
        const char *base = strrchr(d->orphan[o].folder, '/') + 1;
        snprintf(p->id, sizeof p->id, "orphan-%s", base);
        for (char *q = p->id; *q; q++) if (!isalnum((unsigned char)*q) && *q != '-' && *q != '.') *q = '-';
        snprintf(p->name, sizeof p->name, "%s", d->orphan[o].name);
        snprintf(p->author, sizeof p->author, "not in MPC's list");
        snprintf(p->kind, sizeof p->kind, "%s", d->orphan[o].inst ? "instrument" : "effect");
        snprintf(p->dist, sizeof p->dist, "release");
        snprintf(p->url, sizeof p->url, "orphan:");
        snprintf(p->channel, sizeof p->channel, "stable");
        snprintf(p->tags, sizeof p->tags, "orphan");
        snprintf(p->installed, sizeof p->installed, "?");
        snprintf(p->synths, sizeof p->synths, "%s", d->orphan[o].folder);
        snprintf(p->summary, sizeof p->summary, "This folder is in a content location but MPC's plugin list has no entry for it, so MPC does not show the plugin. REGISTER adds the entry from its plugin-meta.xml (MPC restarts; MPC.settings is backed up first).");
        snprintf(p->updated, sizeof p->updated, "0000-00-00");
        p->orphan = o + 1;
    }
    return n;
}

/* Zips the user put on a drive: <a content location's parent>/local-plugins/<name>.zip become cards ("local zip"), installed by the same steps as a
 * catalog package (zip inspection, arch/glibc check, rollback). Nothing vouches for them: the card shows the zip's own sha256, and the
 * catalog's checksum rule does not apply. Returns the new package count. */
static int add_local(const device_t *d, pkg_t *pkg, int n) {
    for (int u = 0; u < d->nusable; u++) {
        char dir[300], *sl;
        snprintf(dir, sizeof dir, "%s", d->usable[u]);
        if (!(sl = strrchr(dir, '/'))) continue;
        snprintf(sl, sizeof dir - (sl - dir), "/local-plugins");
        DIR *dp = opendir(dir);
        struct dirent *e;
        while (dp && (e = readdir(dp)) && n < MAXPKG) {
            size_t l = strlen(e->d_name);
            char path[600], cmd[900];
            if (l < 5 || strcasecmp(e->d_name + l - 4, ".zip") || e->d_name[0] == '.') continue;
            snprintf(path, sizeof path, "%s/%s", dir, e->d_name);
            if (!safe(path) || !is_file(path)) continue;
            snprintf(cmd, sizeof cmd, "unzip -p '%s' '*/mpc-plugin.json' > '" WORK "/local.json' 2>/dev/null; "
                                      "sha256sum '%s' | cut -c1-64 > '" WORK "/local.sha'", path, path);
            if (sh(cmd)) continue;
            manifest_t mf = {{0}, {0}, {0}, {0}};
            char *js = slurp(WORK "/local.json", 64 << 10), *sha = slurp(WORK "/local.sha", 80);
            if (js) { jobject(js, manifest_member, &mf); free(js); }
            if (!sha || strlen(sha) < 64) { free(sha); continue; }
            sha[64] = 0;
            pkg_t *p = &pkg[n];
            memset(p, 0, sizeof *p);
            char stem[48];
            snprintf(stem, sizeof stem, "%.*s", (int)(l - 4 > 40 ? 40 : l - 4), e->d_name);
            for (char *q = stem; *q; q++) if (!isalnum((unsigned char)*q) && *q != '-' && *q != '.') *q = '-';
            snprintf(p->id, sizeof p->id, "local-%s", mf.id[0] ? mf.id : stem);
            int dup = 0;
            for (int i = 0; i < n; i++) dup |= !strcmp(pkg[i].id, p->id);
            if (dup || !safe(p->id)) { free(sha); continue; }
            snprintf(p->name, sizeof p->name, "%.*s", (int)(l - 4 > 44 ? 44 : l - 4), e->d_name);
            snprintf(p->author, sizeof p->author, "local zip");
            p->closed = !strcmp(mf.source, "closed");
            /* an addin zip installs into /data/mpc-addins, like its catalog card; anything else is a plugin */
            snprintf(p->kind, sizeof p->kind, "%s", !strcmp(mf.kind, "addin") && mf.id[0] ? "addin" : "instrument");
            snprintf(p->dist, sizeof p->dist, "release");
            snprintf(p->latest, sizeof p->latest, "%s", mf.version[0] ? mf.version : "local");
            {   /* percent-encode: libcurl rejects a raw space, and a drive's name (/media/MPC SD Card) is not the user's to choose */
                size_t o = snprintf(p->url, sizeof p->url, "file://");
                for (const char *q = path; *q && o + 4 < sizeof p->url; q++) {
                    unsigned char ch = (unsigned char)*q;
                    if (isalnum(ch) || strchr("-._~/", ch)) p->url[o++] = (char)ch;
                    else o += snprintf(p->url + o, 4, "%%%02X", ch);
                }
                p->url[o] = 0;
            }
            snprintf(p->sha, sizeof p->sha, "%s", sha);
            snprintf(p->channel, sizeof p->channel, "stable");
            snprintf(p->tags, sizeof p->tags, "local");
            snprintf(p->summary, sizeof p->summary, "A zip you put in %s. Nothing checked it against the catalog: its own sha256 is %.16s...", dir, sha);
            struct stat st;
            if (!stat(path, &st)) p->size = st.st_size;
            snprintf(p->updated, sizeof p->updated, "9999-99-99");   /* newest first in the default sort */
            free(sha);
            n++;
        }
        if (dp) closedir(dp);
    }
    return n;
}

/* Match each catalog plugin to a plugin-list entry: by the mpc-plugin.json id in its folder, else a component uid,
 * else the name. The Synths folder is the entry's file= minus "<vendor> - VST - <name>/<so>"; an entry whose .so is
 * not in such a folder is an old-layout install (synths left empty, shown as "old"). An addin is matched by id to
 * the folders under ADDINS_DIR; one without uninstall.sh is shown as "old" too (it can be updated, not removed). */
/* plugin-history.json (schema 1): what was installed or removed, and when, kept beside the state file so it outlives a lost state file.
 * One entry per line, written atomically (temp file, fsync, rename); a file that is not ours is left alone. */
typedef struct { char id[48], ver[24]; int inst; long t; } hist_t;
#define HIST_MAX 512
static void hist_path(const device_t *d, char *out, size_t n) { snprintf(out, n, "%s/.openmpcpm-history.json", d->base); }

static int hist_load(const device_t *d, hist_t *h, int *bad) {
    char p[300], *s;
    int n = 0;
    *bad = 0;
    hist_path(d, p, sizeof p);
    if (!(s = slurp(p, 256 << 10))) return 0;
    if (strncmp(s, "{\"schema\": 1,", 13)) { *bad = 1; free(s); return 0; }
    char *sv = NULL;   /* strtok_r: MPC runs more than one instance (each with a worker); strtok's hidden state is shared */
    for (char *l = strtok_r(s, "\n", &sv); l && n < HIST_MAX; l = strtok_r(NULL, "\n", &sv)) {
        hist_t x = {{0}, {0}, 0, 0};
        char inst[8] = "";
        if (sscanf(l, "{\"id\": \"%47[^\"]\", \"version\": \"%23[^\"]\", \"installed\": %7[a-z], \"time\": %ld", x.id, x.ver, inst, &x.t) < 4) continue;
        x.inst = !strcmp(inst, "true");
        h[n++] = x;
    }
    free(s);
    return n;
}

static void hist_record(const device_t *d, const char *id, const char *act, const char *ver) {
    hist_t *h = calloc(HIST_MAX + 1, sizeof *h);
    int bad, n;
    if (!h) return;
    n = hist_load(d, h, &bad);
    if (bad) { logf_("history: not our file, left alone"); free(h); return; }
    int k = 0;
    while (k < n && strcmp(h[k].id, id)) k++;
    if (k == n && n < HIST_MAX) n++;
    if (k < n) {
        snprintf(h[k].id, sizeof h[k].id, "%s", id);
        if (!strcmp(act, "install") || !strcmp(act, "register")) { snprintf(h[k].ver, sizeof h[k].ver, "%s", ver); h[k].inst = 1; }
        else h[k].inst = 0;
        h[k].t = (long)time(NULL);
    }
    char p[300], t[310];
    hist_path(d, p, sizeof p);
    snprintf(t, sizeof t, "%s.new", p);
    FILE *f = fopen(t, "w");
    if (f) {
        fprintf(f, "{\"schema\": 1, \"plugins\": [\n");
        for (int i = 0; i < n; i++)
            fprintf(f, "{\"id\": \"%s\", \"version\": \"%s\", \"installed\": %s, \"time\": %ld}%s\n", h[i].id, h[i].ver,
                    h[i].inst ? "true" : "false", h[i].t, i + 1 < n ? "," : "");
        fprintf(f, "]}\n");
        fflush(f);
        fsync(fileno(f));
        fclose(f);
        rename(t, p);
    }
    free(h);
}

static void scan_installed(const device_t *d, pkg_t *pkg, int n) {
    for (int i = 0; i < n; i++) pkg[i].installed[0] = pkg[i].synths[0] = pkg[i].folder[0] = 0, pkg[i].legacy = 0, pkg[i].ufiles = 0;
    for (int k = 0; k < d->nent; k++) {
        const entry_t *en = &d->ent[k];
        char folder[256], mpath[300];
        snprintf(folder, sizeof folder, "%s", en->file);
        char *sl = strrchr(folder, '/');
        if (!sl) continue;
        *sl = 0;
        /* An entry whose plugin folder is gone from a drive that is there (deleted by hand or by another tool, the entry left behind)
         * is not an install: counted as one, UPDATE put the plugin back where it was deleted instead of on the picked drive (Force,
         * 2026-11-18). A drive that is not mounted (its Synths folder missing too) keeps its plugins listed as installed. */
        if (!is_file(en->file)) {
            char drv[256];   /* the Synths folder: what comes before "/<maker> - VST - <name>" (also in the SDK layout's ".../VST/x.so") */
            snprintf(drv, sizeof drv, "%s", folder);
            char *v = strstr(drv, " - VST - ");
            while (v && v > drv && v[-1] != '/') v--;
            if (v && v > drv + 1) { v[-1] = 0; if (is_dir(drv)) continue; }
        }
        /* Akai's SDK layout keeps the binary one level down ("<maker> - VST - <name>/VST/<name>-arm64.so"): the plugin folder is the parent */
        if (!strstr((sl = strrchr(folder, '/')) ? sl : folder, " - VST - ") && sl && sl != folder) {
            *sl = 0;
            const char *pb = strrchr(folder, '/');
            if (!strstr(pb ? pb : folder, " - VST - ")) *sl = '/';   /* not an SDK layout after all: as it was */
        }
        manifest_t mf = {{0}, {0}, {0}, {0}};
        snprintf(mpath, sizeof mpath, "%s/mpc-plugin.json", folder);
        char *js = slurp(mpath, 64 << 10);
        int uf = 0;
        if (js) {
            const char *u = strstr(js, "\"user_files\"");
            if (u && (u = strchr(u, '['))) { u++; while (isspace((unsigned char)*u)) u++; uf = *u == '{'; }
            jobject(js, manifest_member, &mf);
            free(js);
        }
        int idknown = 0;   /* the folder's own id names a catalog entry: it is that entry only (Machinemodule and its Gen2 build share a uid / name) */
        for (int i = 0; i < n && mf.id[0] && !idknown; i++)
            idknown = !is_addin(&pkg[i]) && !strcmp(mf.id, !strncmp(pkg[i].id, "local-", 6) ? pkg[i].id + 6 : pkg[i].id);
        for (int i = 0; i < n; i++) {
            pkg_t *p = &pkg[i];
            if (is_addin(p)) continue;
            /* a local zip's card is "local-<id>": it is the same plugin as the installed <id> (else it would offer Install forever, never Remove) */
            const char *pid = !strncmp(p->id, "local-", 6) ? p->id + 6 : p->id;
            int hit = mf.id[0] ? !strcmp(mf.id, pid) : !strcmp(en->name, p->name);
            for (int c = 0; c < 4 && !hit && !idknown; c++) hit = p->uids[c][0] && !strcasecmp(p->uids[c], en->uid);
            if (!hit || p->installed[0]) continue;
            snprintf(p->installed, sizeof p->installed, "%s", mf.version[0] ? mf.version : "?");
            snprintf(p->folder, sizeof p->folder, "%s", folder);
            p->ufiles = uf;
            if (!strcmp(mf.source, "closed")) p->closed = 1;
            const char *base = strrchr(folder, '/');
            if (base && strstr(base, " - VST - ")) snprintf(p->synths, sizeof p->synths, "%.*s", (int)(base - folder), folder);
            else p->legacy = 1;
        }
    }
    for (int i = 0; i < n; i++) {
        pkg_t *p = &pkg[i];
        if (!is_addin(p)) continue;
        for (int k = 0; k < d->naddin; k++)
            if (!strcmp(d->addin[k].id, addin_id(p)) && !p->installed[0]) {
                snprintf(p->installed, sizeof p->installed, "%s", d->addin[k].version[0] ? d->addin[k].version : "?");
                snprintf(p->synths, sizeof p->synths, "%s", d->addin[k].folder);
                p->legacy = !d->addin[k].removable;
            }
    }
    FILE *f = fopen(d->state, "r");
    char id[64], ver[32];
    while (f && fscanf(f, "%63s %31s", id, ver) == 2)
        for (int i = 0; i < n; i++)
            if (!strcmp(pkg[i].id, id) && !strcmp(pkg[i].installed, "?")) snprintf(pkg[i].installed, sizeof pkg[i].installed, "%s", ver);
    if (f) fclose(f);
    hist_t *h = calloc(HIST_MAX + 1, sizeof *h);   /* a version the state file lacks: the history's */
    int bad, hn = h ? hist_load(d, h, &bad) : 0;
    for (int i = 0; i < n; i++)
        for (int k = 0; k < hn; k++)
            if (h[k].inst && h[k].ver[0] && !strcmp(pkg[i].id, h[k].id) && !strcmp(pkg[i].installed, "?"))
                snprintf(pkg[i].installed, sizeof pkg[i].installed, "%s", h[k].ver);
    free(h);
}

/* ---- jobs ---- */

/* MPC.settings.bak-* piles up (every installer makes one): keep the newest BAK_KEEP, delete the rest. Only regular files with that exact
 * name prefix, only in the settings folder, only after a successful apply with MPC running (never while it is being stopped). */
#define BAK_KEEP 10
static int prune_backups(const device_t *d) {
    if (!d->settings[0]) return 0;
    char dir[300];
    snprintf(dir, sizeof dir, "%s", d->settings);
    char *sl = strrchr(dir, '/');
    if (!sl) return 0;
    *sl = 0;
    const char *pre = strrchr(d->settings, '/') + 1;
    char want[80];
    snprintf(want, sizeof want, "%s.bak-", pre);
    struct { char name[260]; time_t t; } *b = calloc(512, sizeof *b);
    int n = 0, gone = 0;
    DIR *dp = b ? opendir(dir) : NULL;
    struct dirent *e;
    while (dp && (e = readdir(dp)) && n < 512) {
        char f[600];
        struct stat st;
        snprintf(f, sizeof f, "%s/%s", dir, e->d_name);
        if (strncmp(e->d_name, want, strlen(want)) || stat(f, &st) || !S_ISREG(st.st_mode)) continue;
        snprintf(b[n].name, sizeof b[n].name, "%s", e->d_name);
        b[n++].t = st.st_mtime;
    }
    if (dp) closedir(dp);
    for (int i = 1; i < n; i++)   /* newest first */
        for (int j = i; j > 0 && b[j].t > b[j - 1].t; j--) { typeof(*b) x = b[j]; b[j] = b[j - 1]; b[j - 1] = x; }
    for (int i = BAK_KEEP; i < n; i++) {
        char f[600];
        snprintf(f, sizeof f, "%s/%s", dir, b[i].name);
        if (!unlink(f)) gone++;
    }
    free(b);
    if (gone) logf_("pruned %d old settings backups (kept the newest %d)", gone, BAK_KEEP);
    return gone;
}

#define NO_SAFE_COPY "no safe copy could be kept"   /* in a result line: this item was not put back as it was */

/* The result of the last apply (apply.sh's per-item lines "id|ok|" or "id|fail|reason"), shown once after MPC is back. */
static void show_result(mgr_t *m, pkg_t *pkg, int n) {
    /* MPC creates the plugin more than once (it opens it twice), and each instance refreshes: claim the file by renaming it, so exactly
     * one instance reads and reports it (two parsing it at once with strtok showed "2 failed" and garbage on a Live III, 2026-10-31) */
    char mine[96];
    snprintf(mine, sizeof mine, WORK "/result.%ld.%p", (long)getpid(), (void *)m);
    if (rename(WORK "/result", mine)) return;
    char *s = slurp(mine, 8192);
    if (!s) { unlink(mine); return; }
    int ok = 0, bad = 0, lost = 0, cut = 0;
    char first[300] = "";
    char *sv = NULL;
    for (char *l = strtok_r(s, "\n", &sv); l; l = strtok_r(NULL, "\n", &sv)) {
        char *a = strchr(l, '|'), *b = a ? strchr(a + 1, '|') : NULL;
        if (!b) continue;
        *a = *b = 0;
        if (!strcmp(a + 1, "ok")) {
            ok++;
            for (int i = 0; i < n; i++) if (!strcmp(pkg[i].id, l)) pkg[i].queued = 0;   /* done: no longer queued (a restart cleared it in the plugin; the always-on server never restarts) */
            char act[12] = "", ver[24] = "";
            if (sscanf(b + 1, "%11s %23s", act, ver) >= 1 && strncmp(l, "loc-", 4) && strncmp(l, "enh-", 4)) hist_record(m->dev, l, act, ver);
        }
        else {
            if (strstr(b + 1, NO_SAFE_COPY)) lost = 1;
            if (!strncmp(b + 1, "interrupted", 11)) cut++;
            if (!bad++) {
                const char *name = l;
                for (int i = 0; i < n; i++) if (!strcmp(pkg[i].id, l)) name = pkg[i].name;
                snprintf(first, sizeof first, "%s: %s", name, b[1] ? b + 1 : "failed");
            }
        }
    }
    free(s);
    rename(mine, WORK "/result.seen");
    if (!ok && !bad) return;
    if (ok) prune_backups(m->dev);
    if (cut) say_locked(m, ERR, "The last update did not finish. %s", first);
    else if (bad) say_locked(m, ERR, "Last apply: %d done, %d failed%s. %s", ok, bad, lost ? "" : " and put back as they were", first);
    else say_locked(m, OK, "Last apply: %d done.", ok);
}

/* An apply cut off by a power cut or a switch-off left its journal (apply.sh, recover.sh): finish or undo it before anything else, so
 * the folders read below are the ones that stay. Only renames and deletes of leftovers, safe while MPC runs; recover.sh does nothing while
 * that apply.sh still runs (the background server refreshes during an apply). What it did is shown once, like an apply's result. */
static void recover_cut_off(mgr_t *m) {
    char j[300];
    if (!m->dev->base[0] || snprintf(j, sizeof j, "%s/.openmpcpm-journal", m->dev->base) >= (int)sizeof j || !is_file(j)) return;
    mkdir(WORK, 0755);
    FILE *v = fopen(WORK "/recover.sh", "w");
    if (!v) return;
    fputs(RECOVER_SH, v);
    fclose(v);
    char *argv[] = {"sh", WORK "/recover.sh", j, WORK "/result", NULL};
    int rc = run(argv);
    logf_("an apply was cut off: recover.sh exit %d", rc);
    probe_device(m->dev);
}

/* The free closed-source plugins: catalog-closed.json beside the catalog that was read, a file of its own so that nothing else that reads
 * catalog.json sees them. Missing or unreadable: the open plugins alone. An id the open catalog has is left out. */
static void load_closed(mgr_t *m, const char *catalog_url, list_t *l) {
    char url[600];
    const char *slash = strrchr(catalog_url, '/');
    if (!slash) return;
    snprintf(url, sizeof url, "%.*s/catalog-closed.json", (int)(slash - catalog_url), catalog_url);
    sink_t s = {0};
    int open = l->n;
    int ok = fetch(m, url, &s) == 0 && jobject(s.buf, top_member, l);
    free(s.buf);
    if (!ok) {
        memset(l->pkg + open, 0, (l->n - open) * sizeof *l->pkg);
        l->n = open;
        logf_("catalog: %s not read: no closed-source plugins listed", url);
        return;
    }
    int n = open;
    for (int i = open; i < l->n; i++) {
        int dup = 0;
        for (int k = 0; k < open && !dup; k++) dup = !strcmp(l->pkg[k].id, l->pkg[i].id);
        if (dup) continue;
        l->pkg[n] = l->pkg[i];
        l->pkg[n++].closed = 1;
    }
    memset(l->pkg + n, 0, (l->n - n) * sizeof *l->pkg);
    l->n = n;
}

static void do_refresh(mgr_t *m) {
#ifdef FS_ANY
    if (getenv("PM_REFRESH_MS")) usleep(atoi(getenv("PM_REFRESH_MS")) * 1000);   /* tests: a slow network */
#endif
    say(m, OK, "Loading the plugin catalog\xe2\x80\xa6");
    sink_t s = {0};
    int got = fetch(m, CATALOG_URL, &s) == 0;
    const char *from = CATALOG_URL;
    pkg_t *tmp = calloc(MAXPKG, sizeof *tmp);
    list_t l = {tmp, 0};
    int parsed = tmp && got && jobject(s.buf, top_member, &l);
    if (tmp && !parsed && CATALOG_URL_FALLBACK[0]) {
        logf_("catalog: %s %s, trying %s", CATALOG_URL, got ? "unreadable" : "unreachable", CATALOG_URL_FALLBACK);
        free(s.buf);
        memset(&s, 0, sizeof s);
        l.n = 0;
        memset(tmp, 0, MAXPKG * sizeof *tmp);
        got = fetch(m, CATALOG_URL_FALLBACK, &s) == 0;
        from = CATALOG_URL_FALLBACK;
        parsed = got && jobject(s.buf, top_member, &l);
    }
    int offline = 0;   /* 1: the catalog could not be reached, 2: it could not be read */
    if (!tmp) {
        free(s.buf);
        pthread_mutex_lock(&m->mu);
        m->online = 0;
        say_locked(m, ERR, "Out of memory");
        pthread_mutex_unlock(&m->mu);
        return;
    }
    if (!parsed) {
        /* No catalog: carry on with what is on the MPC (zips in local-plugins, installed plugins, folders to register), so a zip can be
         * installed with no network. Nothing from a half-read catalog is kept. */
        offline = got ? 2 : 1;
        l.n = 0;
        memset(tmp, 0, MAXPKG * sizeof *tmp);
    }
    free(s.buf);
    if (parsed) load_closed(m, from, &l);
    probe_device(m->dev);
    recover_cut_off(m);
    l.n = add_local(m->dev, tmp, l.n);
    theme_init(m);
    tp_targets(m);
    if (retire_old_self(m) + repair_vst2_json(m)) probe_device(m->dev);   /* the old folder's entry is gone; repaired folders are listed */
    m->show_beta = cfg_get(m->dev->base, "beta", 1);
    m->web_pref = cfg_get(m->dev->base, "web", 1);
    bg_refresh(m);   /* SETTINGS: the always-on background server's installed/running state */
    bg_heal(m);
    if (!m->confirm) target_init(m);   /* a pick still open on the prompt is kept */
    write_report(m->dev);
    loc_build(m);
    patches_load(m);
    tp_load(m);
    scan_installed(m->dev, tmp, l.n);
    detect_orphans(m->dev);
    l.n = add_orphans(m->dev, tmp, l.n);
    struct statvfs sv;   /* the header's storage readout: the drive plugins go to */
    char disk[220];
    snprintf(disk, sizeof disk, "%s", dest(m)[0] ? dest(m) : "/media/az01-internal");
    if (!is_dir(disk) && strrchr(disk, '/') && strrchr(disk, '/') != disk) *strrchr(disk, '/') = 0;   /* "VST2 Plugins" not made yet: its drive */
    float used = 0;
    char freebuf[32] = "";
    if (statvfs(disk, &sv) == 0 && sv.f_blocks) {
        double fr = (double)sv.f_bavail * sv.f_frsize;
        used = 1.0f - (float)sv.f_bavail / (float)sv.f_blocks;
        if (fr >= 1e9) snprintf(freebuf, sizeof freebuf, "%.1f GB free", fr / 1e9);
        else snprintf(freebuf, sizeof freebuf, "%.0f MB free", fr / 1e6);
    }
    pthread_mutex_lock(&m->mu);
    char sel[48] = "";
    if (m->sel >= 0 && m->sel < m->npkg) snprintf(sel, sizeof sel, "%s", m->pkg[m->sel].id);
    for (int i = 0; i < l.n; i++)   /* keep what was queued and selected */
        for (int j = 0; j < m->npkg; j++)
            if (!strcmp(tmp[i].id, m->pkg[j].id)) tmp[i].queued = m->pkg[j].queued;
    memcpy(m->pkg, tmp, sizeof(pkg_t) * l.n);
    m->npkg = l.n;
    m->sel = m->menu = -1;
    for (int i = 0; i < l.n; i++) if (!strcmp(tmp[i].id, sel)) m->sel = i;
    m->online = !offline;
    m->loaded = 1;
    /* Unreachable: try again on its own, three times (5, 15 and 40 s later). MPC opens the last project while Wi-Fi is still joining,
     * and the Manager then stayed offline until someone found REFRESH. */
    static const int again[] = {5000, 15000, 40000};
    if (offline == 1 && m->retry_n < 3) m->retry_at = mono_ms() + again[m->retry_n++];
    else { m->retry_at = 0; if (!offline) m->retry_n = 0; }
    m->disk_used = used;
    snprintf(m->disk_free, sizeof m->disk_free, "%s", freebuf);
    if (m->dev->problem[0]) {
        char w[160];
        problem_words(m->dev, w, sizeof w);
        say_locked(m, ERR, "Installing is turned off: %s (reasons in " WORK "/device.txt)", w);
    }
    else if (offline) {
        int local = 0;
        for (int i = 0; i < m->npkg; i++) local += !strncmp(m->pkg[i].id, "local-", 6);
        say_locked(m, WARN, "%s: showing the zips in local-plugins (%d) and what is installed. Check the MPC's network to browse the catalog.",
                   offline == 2 ? "The plugin catalog could not be read" : "Can't reach the plugin catalog", local);
    }
    else if (m->tpick[0]) say_locked(m, WARN, PICK_UNSAVED);
    else { m->sticky = 0; m->rev++; }
    if (m->dev->vst2 == 2 && m->dev->nmove && !m->migrate_seen) m->migrate = m->migrate_seen = 1;
    if (!(m->dev->vst2 == 2 && m->dev->nmove)) m->migrate = 0;
    if (!ENH_OFF(m->dev)) m->reenable = 0;
    if (!m->dev->problem[0] && m->dev->vst2 == 1)
        say_locked(m, WARN, "Turn on VST2 Support (Preferences > Enhancements) and restart MPC; until then it lists no plugins");
    else if (!m->dev->problem[0] && ENH_OFF(m->dev))
        say_locked(m, WARN, "Enhancements are switched off, so MPC lists no plugins: turn them on (MIDI Config > Dev Enhancements) and restart MPC");
    else if (!m->dev->problem[0] && m->migrate)
        say_locked(m, WARN, "This MPC OS lists only plugins in VST2 Plugins: APPLY copies your %d installed plugin%s there (MPC restarts)",
                   m->dev->nmove, m->dev->nmove == 1 ? "" : "s");
    show_result(m, m->pkg, m->npkg);
    show_patch_result(m);
    int cp = cache_used_pct();
    if (cp >= 85 && !m->dev->problem[0] && m->status_kind != ERR)
        say_locked(m, WARN, "MPC's image cache is %d%% full: restart the MPC (or reboot) before parts of this screen draw black", cp);
    pthread_mutex_unlock(&m->mu);
    free(tmp);
}

/* a string member of the package's mpc-plugin.json ("arch", "folder"): the first quoted value after the key; "" if absent */
static void manifest_str(const char *dir, const char *key, char *out, size_t n) {
    char path[640], pat[48];
    out[0] = 0;
    snprintf(path, sizeof path, "%s/mpc-plugin.json", dir);
    snprintf(pat, sizeof pat, "\"%s\"", key);
    char *s = slurp(path, 64 << 10);
    if (!s) return;
    char *k = strstr(s, pat);
    if (k && (k = strchr(k + strlen(pat), ':')) && (k = strchr(k, '"'))) {
        char dec[512];   /* decoded: "\u03c0ToniC" is the folder πToniC, not the literal backslash text */
        if (jstr(k, dec, sizeof dec) && strlen(dec) < n) snprintf(out, n, "%s", dec);
    }
    free(s);
}

/* does the manifest's array member `key` list `needle` ("3.x")? 0 also when there is no such member */
static int manifest_lists(const char *dir, const char *key, const char *needle, int *present) {
    char path[640], pat[48];
    snprintf(path, sizeof path, "%s/mpc-plugin.json", dir);
    snprintf(pat, sizeof pat, "\"%s\"", key);
    *present = 0;
    char *s = slurp(path, 64 << 10);
    if (!s) return 0;
    int hit = 0;
    char *k = strstr(s, pat);
    if (k && (k = strchr(k + strlen(pat), '[')))   {
        char *e = strchr(k, ']');
        if (e) { *e = 0; *present = 1; hit = strstr(k, needle) != NULL; }
    }
    free(s);
    return hit;
}

/* The zip before anything is unpacked: no absolute or ".." names, no backslashes, and a sane unpacked size (WORK is RAM). */
/* "unzip -l" (BusyBox and Info-ZIP agree on it; BusyBox has no -Z, so the old -Z1/-Zt checks passed every zip unread on a device):
 * entries sit between the first and second dashed line, "<length> <date> <time> <name>". BusyBox strips a leading "/" or "../" from
 * names (and says "removing leading" on stderr), so that message counts as an unsafe name too. Fails closed: no listing, no install. */
static const char *inspect_zip(const char *zip) {
    char cmd[900];
    snprintf(cmd, sizeof cmd, "unzip -l '%s' > " WORK "/zl.txt 2>&1", zip);
    if (sh(cmd)) return "could not be read as a zip";
    if (sh("! grep -q 'removing leading' " WORK "/zl.txt && awk '/^ *-+/ {s++; next} s == 1 && NF >= 4 {n = $0; "
           "sub(/^ *[0-9]+ +[^ ]+ +[^ ]+ +/, \"\", n); if (n ~ /^\\/|(^|\\/)\\.\\.(\\/|$)|\\\\/) bad = 1} END {exit bad}' " WORK "/zl.txt"))
        return "has unsafe file names in its zip";
    if (sh("awk '/^ *-+/ {s++; next} s == 1 && NF >= 4 {t += $1} END {exit t > 600000000}' " WORK "/zl.txt"))
        return "is more than 600 MB unpacked";
    return NULL;
}

/* Where packages are fetched and unpacked (#72). Was always WORK, a RAM disk: a big selection filled it, and a retry fetched everything again.
 * Now "<internal drive>/.openmpcpm-cache": zips are kept there as <id>-<sha first 16>.zip (a later run finds one by its sha256 and downloads
 * nothing), and each package is unpacked in "<cache>/pkg/<id>" and removed once installed. Falls back to WORK when the drive is unusable
 * (volatile, read-only), as before: the zip is then deleted once unpacked. */
#define CACHE_MAX_MB 2048
static char stage_root[260], stage_cached;
static void stage_pick(const mgr_t *m) {
    char why[200], c[260];
    stage_cached = 0;
    snprintf(stage_root, sizeof stage_root, "%s", WORK);
    if (!m->dev || !m->dev->base[0] || !is_dir(m->dev->base) || bad_fs(m->dev->base, why, sizeof why)) return;
    snprintf(c, sizeof c, "%s/.openmpcpm-cache", m->dev->base);
    char cmd[600];
    if (!can_link(m->dev->base)) return;   /* an exFAT drive (the Gen2 /nvme) loses symlinks and exec bits on unzip: RAM, as before */
    snprintf(cmd, sizeof cmd, "mkdir -p '%s/pkg' && [ -w '%s' ]", c, c);
    if (sh(cmd)) return;
    snprintf(stage_root, sizeof stage_root, "%s", c);
    stage_cached = 1;
}
/* zips of other versions of the same package, and the oldest ones over CACHE_MAX_MB, go; `keep` is the one about to be used */
static void cache_prune(const char *id, const char *keep) {
    if (!stage_cached) return;
    char cmd[1200];
    snprintf(cmd, sizeof cmd, "cd '%s' 2>/dev/null || exit 0; for z in '%s'-*.zip; do [ -f \"$z\" ] && [ \"$z\" != '%s' ] && rm -f \"$z\"; done; "
             "t=0; for z in $(ls -t *.zip 2>/dev/null); do s=$(( $(wc -c < \"$z\") / 1048576 )); t=$((t + s)); [ $t -gt %d ] && [ \"$z\" != '%s' ] && rm -f \"$z\"; done; exit 0",
             stage_root, id, keep, CACHE_MAX_MB, keep);
    sh(cmd);
}

/* the folder a package was unpacked into ("<root>/<id>", the parent of p->dir): what apply.sh removes once the package is done */
static const char *pkroot(const pkg_t *p, char *out, size_t n) {
    snprintf(out, n, "%s", p->dir);
    char *sl = strrchr(out, '/');
    if (sl) *sl = 0;
    return out;
}

/* Download, check and unpack every queued package, then write apply.sh. Nothing on the device changes yet. */
static void prepare(mgr_t *m, pkg_t *q) {
    int nq = 0;
    /* packages left in WORK by an APPLY that failed or was cancelled take RAM that this one needs: their ids are taken under the
     * lock, the folders removed after it (a shell per package, seconds on a slow MPC, with MPC's audio thread waiting on the lock) */
    char (*gone)[64] = calloc(MAXPKG, sizeof *gone);   /* off the stack, and per instance: MPC may open the plugin more than once */
    int ngone = 0;
    char unpk[300];   /* where packages are unpacked (see stage_pick) */
    stage_pick(m);
    snprintf(unpk, sizeof unpk, stage_cached ? "%s/pkg" : "%s", stage_root);
    pthread_mutex_lock(&m->mu);
    for (int i = 0; i < m->npkg; i++) if (m->pkg[i].queued) q[nq++] = m->pkg[i];
    m->failed = 0;
    for (int i = 0; i < m->npkg; i++)
        if (gone && !m->pkg[i].queued && safe(m->pkg[i].id) && strlen(m->pkg[i].id) < sizeof gone[0]) snprintf(gone[ngone++], sizeof gone[0], "%s", m->pkg[i].id);
    m->downloading = 1;
    m->progress = 0;
    pthread_mutex_unlock(&m->mu);
    for (int i = 0; i < ngone; i++) {
        char st[300], d[200];
        snprintf(d, sizeof d, "%s/%s", unpk, gone[i]);
        snprintf(st, sizeof st, WORK "/%s.zip", gone[i]);
        char w2[300];
        snprintf(w2, sizeof w2, WORK "/%s", gone[i]);
        if (!is_dir(d) && !is_dir(w2) && access(st, F_OK)) continue;   /* nothing left of it: no shell */
        snprintf(st, sizeof st, "rm -rf '%s' '" WORK "/%s' '" WORK "/%s.zip'", d, gone[i], gone[i]);   /* the cached zip stays: a later run uses it */
        sh(st);
    }
    free(gone);
    char path[512], cmd[1400], pr[600];
    const char *err = NULL;
    char why[300];
    int i;
    addin_restore_first(m, q, nq);
    for (i = 0; i < nq && !err; i++) {
        pkg_t *p = &q[i];
        if (p->queued == Q_REGISTER) continue;   /* an entry is added from the folder's plugin-meta.xml: nothing to fetch */
        if (is_addin(p) && p->queued == Q_REMOVE) continue;   /* removed by the uninstall.sh in its folder: nothing to fetch */
        /* the name is only shown (status lines, the update screen's names file), never put in apply.sh: a name with an apostrophe
         * (Audity '78, DUST '87) installs like any other. Up to 2.1.0 it read as "has no download in the catalog" (plugin-manager #54) */
        if (!p->url[0] || strlen(p->sha) != 64) { err = "has no download in the catalog"; break; }
        if (!safe(p->id)) { err = "has an unsupported character in its id"; break; }
        /* The cache takes this package when the drive has room for it (the zip, if not already there, and its unpacked copy); on a full
         * drive, for a removal above all (how a user makes room), it goes through WORK as before. cached: this package's choice */
        int cached = 0;
        struct statvfs tv;
        snprintf(path, sizeof path, WORK "/%s.zip", p->id);
        snprintf(unpk, sizeof unpk, "%s", WORK);
        if (stage_cached) {
            char zp[400];
            snprintf(zp, sizeof zp, "%s/%s-%.16s.zip", stage_root, p->id, p->sha);
            if (p->size <= 0 || (!statvfs(stage_root, &tv) && (unsigned long long)tv.f_bavail * tv.f_frsize >= (unsigned long long)p->size * (is_file(zp) ? 2 : 3) + (64ull << 20))) {
                cached = 1;
                snprintf(path, sizeof path, "%s", zp);
                snprintf(unpk, sizeof unpk, "%s/pkg", stage_root);
                cache_prune(p->id, strrchr(zp, '/') + 1);
            }
        }
        /* WORK is RAM (small on a Force): the zip and its unpacked copy must fit beside what is already unpacked. Said plainly
         * instead of failing later as "could not be unpacked" (Force, 2026-11-18: REMOVE of every plugin filled /tmp) */
        if (!cached && p->size > 0 && !statvfs(WORK, &tv) && (unsigned long long)tv.f_bavail * tv.f_frsize < (unsigned long long)p->size * 3 + (8ull << 20)) {
            snprintf(why, sizeof why, "not enough temporary space (%lld MB free, needs about %lld MB): APPLY fewer changes at once",
                     (long long)((unsigned long long)tv.f_bavail * tv.f_frsize >> 20), (p->size * 3 >> 20) + 8);
            err = why;
            break;
        }
        if (download(m, p, path)) {
            snprintf(why, sizeof why, "download failed after 3 retries (%s)", m->fetch_err[0] ? m->fetch_err : "no connection error: the file was incomplete or its checksum did not match");
            err = why;
            break;
        }
        if ((err = inspect_zip(path))) break;
        /* A removal runs only the package's top-level files (uninstall.sh, plugin_list.awk, mpc-plugin.json): the plugin folder inside
         * is not unpacked. The zip goes once unpacked, so WORK holds one zip at a time, not every queued package's. */
        char rmzip[560] = "";   /* the cached zip stays (a retry downloads nothing); a RAM one goes once unpacked */
        if (!cached) snprintf(rmzip, sizeof rmzip, "rm -f '%s';", path);
        snprintf(cmd, sizeof cmd, "rm -rf '%s/%s' && unzip -q -o '%s' %s-d '%s/%s'; r=$?; %s exit $r",
                 unpk, p->id, path, p->queued == Q_REMOVE ? "-x '*/*/*' " : "", unpk, p->id, rmzip);
        if (sh(cmd)) { snprintf(why, sizeof why, "could not be unpacked (temporary space full? %s)", WORK); err = why; break; }
        p->dir[0] = 0;   /* the zip holds one top folder with install.sh / uninstall.sh */
        snprintf(path, sizeof path, "%s/%s", unpk, p->id);
        DIR *d = opendir(path);
        struct dirent *e;
        while (d && (e = readdir(d))) {
            char f[600];
            snprintf(f, sizeof f, "%s/%s/install.sh", path, e->d_name);
            if (e->d_name[0] != '.' && is_file(f) && safe(e->d_name)) snprintf(p->dir, sizeof p->dir, "%s/%s", path, e->d_name);
        }
        if (d) closedir(d);
        if (!p->dir[0]) err = "is not a valid package";
        else if (manifest_str(p->dir, "arch", why, sizeof why), (!strcmp(why, "armv7") || !strcmp(why, "aarch64")) && strcmp(why, want_asset() ? "aarch64" : "armv7")) {   /* other values ("unknown", "") say nothing */
            char have[24];
            snprintf(have, sizeof have, "%s", why);
            snprintf(why, sizeof why, "is built for %s, this MPC is %s", have, want_asset() ? "aarch64" : "armv7");
            err = why;
            break;
        }
        else if (p->queued != Q_REMOVE && (manifest_str(p->dir, "max_glibc", why, sizeof why), why[0] && glibc_less(dev_glibc(), why))) {
            char need[24];
            snprintf(need, sizeof need, "%s", why);
            snprintf(why, sizeof why, "needs glibc %s or newer, this MPC has %s (MPC OS %s: inferred from it)", need, dev_glibc(),
                     glibc_less(dev_glibc(), "2.39") ? "2.x" : "3.x");
            err = why;
            break;
        }
        else if (p->queued != Q_REMOVE) {
            int has, ok = manifest_lists(p->dir, "os_compat", glibc_less(dev_glibc(), "2.39") ? "2.x" : "3.x", &has);
            if (has && !ok) {
                snprintf(why, sizeof why, "is for a different MPC OS, and this one reads as %s (from its glibc %s)",
                         glibc_less(dev_glibc(), "2.39") ? "2.x" : "3.x", dev_glibc());
                err = why;
                break;
            }
        }
        if (err) break;
        if (!is_addin(p) && p->queued == Q_INSTALL && needs_links(p->dir)) {
            const char *t = p->synths[0] && good_target(p->synths) ? p->synths : dest(m);
            if (t[0] && !can_link(t)) {
                snprintf(why, sizeof why, "needs a drive that stores symbolic links, and %s does not", t);
                err = why;
                break;
            }
        }
    }
    int tpq = tp_queued(m);
    long long tprev = m->tp.rev;
    if (tpq && !err) {   /* the thumbnail pack: fetched, checked and unpacked now, while MPC still runs, like a package (DESIGN 6c) */
        pkg_t *tp = calloc(1, sizeof *tp);
        if (!tp) err = "out of memory";
        else {
            snprintf(tp->id, sizeof tp->id, "thumbs");
            snprintf(tp->name, sizeof tp->name, "Thumbnails");
            snprintf(tp->url, sizeof tp->url, "%s", THUMBS_ZIP_URL);
            snprintf(tp->sha, sizeof tp->sha, "%s", m->tp.sha);
            snprintf(path, sizeof path, WORK "/thumbs-pack.zip");
            if (download(m, tp, path)) { snprintf(why, sizeof why, "Thumbnails: download failed (%s)", m->fetch_err[0] ? m->fetch_err : "its checksum did not match"); err = why; }
            else if ((err = inspect_zip(path))) { snprintf(why, sizeof why, "Thumbnails: %s", err); err = why; }
            else if (sh("rm -rf '" WORK "/thumbs' && unzip -q -o '" WORK "/thumbs-pack.zip' -d '" WORK "/thumbs'; r=$?; rm -f '" WORK "/thumbs-pack.zip'; exit $r"))
                err = "Thumbnails: the pack could not be unpacked";
            free(tp);
        }
    }
    int nsteps = nq + (m->reenable ? 1 : 0) + (m->migrate ? 1 : 0) + m->nregq + (theme_dirty(m) ? 1 : 0) + tpq + 1;   /* the last one: starting MPC */
    FILE *f = err ? NULL : fopen(WORK "/apply.sh", "w");
    if (!err && !f) err = "apply.sh could not be written";
    if (f) {
        fprintf(f, "#!/bin/sh\n# written by the OpenMPC Plugin Manager VST; runs as a transient systemd unit, outside MPC\n"
                   "exec >>" WORK "/apply.log 2>&1\necho \"== apply $(date)\"\nSTATE='%s'\n"
                   "quiesce() { systemctl stop openmpc-pm-screen 2>/dev/null; systemctl stop acvs; i=0; while pidof MPC >/dev/null && [ $i -lt 30 ]; do sleep 1; i=$((i + 1)); done; }\n"
                   "quiesce\n"
                   "setstate() { grep -v \"^$1 \" \"$STATE\" 2>/dev/null > \"$STATE.new\"; [ -n \"$2\" ] && echo \"$1 $2\" >> \"$STATE.new\"; mv \"$STATE.new\" \"$STATE\"; }\n"
                   "batch() { grep -q -- '-n)' \"$1\" && printf '%%s' -n; }   # older installers lack -n and restart MPC themselves\n"
                   "SETTINGS='%s'; SNAP='" WORK "/snap'; RES='" WORK "/result'\nrm -rf \"$SNAP\"; mkdir -p \"$SNAP\"; : > \"$RES\"\n"
                   /* the journal (on the settings drive, so it survives a power cut): an apply cut off before is finished or undone first
                    * (recover.sh, the same script the Manager runs at start), then this one records each step it begins and ends */
                   "J='%s/.openmpcpm-journal'; PROG='" WORK "/progress'; NSTEP=%d; STEP=0; TAB=$(printf '\\t')\n"
                   "[ -f \"$J\" ] && APPLY_PID=$$ sh '" WORK "/recover.sh' \"$J\" \"$RES\"\n"
                   "printf 'pid\\t%%s\\n' $$ > \"$J\"; sync\n"
                   "jot() { printf '%%s\\n' \"$*\" >> \"$J\"; sync; }\n"
                   /* the update screen on the MPC's own display (src/splash.c; through Akai's splash where there is one). It never holds the
                    * display while MPC could start, exits by itself once MPC runs or this script is gone, and is stopped before MPC starts */
                   "SPL=''\nsplash_start() { [ -x '" WORK "/splash' ] && ! pidof MPC >/dev/null || return 0; [ -n \"$SPL\" ] && kill -0 \"$SPL\" 2>/dev/null && return 0; '" WORK "/splash' \"$PROG\" '" WORK "/names' & SPL=$!; }\n"
                   "splash_stop() { [ -n \"$SPL\" ] || return 0; kill \"$SPL\" 2>/dev/null; i=0; while kill -0 \"$SPL\" 2>/dev/null && [ $i -lt 5 ]; do sleep 1; i=$((i + 1)); done; kill -9 \"$SPL\" 2>/dev/null; wait \"$SPL\" 2>/dev/null; SPL=''; "
                   "[ -x /usr/bin/az0x-splashctl ] && /usr/bin/az0x-splashctl drop-display >/dev/null 2>&1; return 0; }\n"
                   "printf '0\\t%%s\\twait\\t\\t\\n' \"$NSTEP\" > \"$PROG\"; splash_start\n"
                   /* what the web page shows while MPC is stopped: step, of, act, id, version */
                   "progress() { STEP=$((STEP + 1)); printf '%%s\\t%%s\\t%%s\\t%%s\\t%%s\\n' \"$STEP\" \"$NSTEP\" \"$1\" \"$2\" \"$3\" > \"$PROG.new\" && mv \"$PROG.new\" \"$PROG\"; }\n"
                   /* item ID FOLDER ACT VER cmd...: one step, journalled */
                   "item() { progress \"$3\" \"$1\" \"$4\"; jot \"begin$TAB$1$TAB$2$TAB$3\"; item_run \"$@\"; r=$?; jot \"end$TAB$1\"; return $r; }\n"
                   /* What a power cut left in a plugin location (#46: a half-made copy blocked every later update, with no way to clear it).
                    * A copy on the drive is made as .pm-safe-<id>.part and renamed when whole, so a .pm-safe-<id> is always whole: it is put
                    * back, the folder it replaces moved aside until it is. A .part is dropped. A .pm-snap-<id> is from Manager 1.3.7 or older:
                    * with the folder there it is removed; with the folder gone it is put back only if marked complete (<snap>.done, 1.3.7);
                    * unmarked it may be half a copy (older Managers wrote no marker), so it stays and the item is a reported failure. */
                   "heal() {\n  loc=$1; id=$2; dir=$3\n"
                   "  for s in \"$loc\"/.pm-safe-*; do\n"
                   "    [ -d \"$s\" ] || continue\n"
                   "    case $s in *.part) rm -rf \"$s\"; echo \"-- dropped an unfinished safe copy: $s\"; continue ;; esac\n"
                   "    bad=\"$loc/.pm-failed-${s##*/.pm-safe-}\"\n"
                   "    for f in \"$s\"/*; do\n"
                   "      [ -d \"$f\" ] || continue; t=\"$loc/${f##*/}\"; rm -rf \"$bad\"\n"
                   "      if [ -e \"$t\" ] && ! mv \"$t\" \"$bad\"; then echo \"-- could not move $t aside; the safe copy stays at $s\"; continue; fi\n"
                   "      if mv \"$f\" \"$t\"; then rm -rf \"$bad\"; echo \"-- put back ${f##*/} from the safe copy of an update that did not finish\"\n"
                   "      else [ -e \"$bad\" ] && mv \"$bad\" \"$t\"; echo \"-- could not put back ${f##*/}; the safe copy stays at $s\"; fi\n"
                   "    done\n"
                   "    rmdir \"$s\" 2>/dev/null\n"
                   "  done\n"
                   "  if [ -e \"$loc/.pm-safe-$id\" ]; then echo \"$id|fail|could not put back the safe copy at $loc/.pm-safe-$id\" >> \"$RES\"; return 1; fi\n"
                   "  old=\"$loc/.pm-snap-$id\"\n"
                   "  if [ -e \"$old\" ] && [ -d \"$dir\" ]; then rm -f \"$old.done\"; rm -rf \"$old\"; echo \"removed the safety copy an earlier update left at $old\"\n"
                   "  elif [ -e \"$old\" ] && [ -f \"$old.done\" ]; then\n"
                   "    if mv \"$old\" \"$dir\"; then rm -f \"$old.done\"; rm -rf \"$loc/.pm-failed-$id\"; echo \"put $dir back from the safety copy an earlier update left\"\n"
                   "    else echo \"$id|fail|could not put back the safety copy at $old\" >> \"$RES\"; return 1; fi\n"
                   "  elif [ -e \"$old\" ]; then echo \"$id|fail|an earlier update was cut off and left an incomplete safety copy at $old\" >> \"$RES\"; return 1\n"
                   "  else rm -f \"$old.done\"; fi\n}\n"
                   "item_run() {\n  id=$1; dir=$2; act=$3; ver=$4; shift 4; snap=''; side=''; nocopy=''; keep=0\n"
                   "  if [ -n \"$dir\" ]; then heal \"$(dirname \"$dir\")\" \"$id\" \"$dir\" || return 1; fi\n"
                   /* A small folder is copied to RAM (WORK); a big one to a hidden sibling on its own drive, after a free-space check.
                    * "Small" is by what the files hold (ls), not by what the drive says they take (du): on an exFAT card with big clusters
                    * the Manager's 70 MB read as 932 MB, and copying that on the card took minutes with a dark screen (#46). The room needed
                    * on the drive is by du, since that is what a copy takes there, and twice it: the installer stages its own copy there too. */
                   "  if [ -n \"$dir\" ] && [ -d \"$dir\" ]; then\n"
                   "    sz=$(ls -lR \"$dir\" 2>/dev/null | awk '{ s += $5 } END { print int(s / 1024) + 1 }'); sz=${sz:-0}\n"
                   "    cap=${PM_SNAP_KB:-49152}; mem=$(awk '/^MemAvailable:/ { print $2 }' /proc/meminfo 2>/dev/null)\n"
                   "    [ -z \"${PM_SNAP_KB+x}\" ] && [ \"${mem:-0}\" -ge $((sz * 2 + 131072)) ] && cap=196608   # MPC is stopped: its memory is free\n"
                   /* A removal stages nothing, and is how a user makes room on a full drive: it is never refused for want of room for a copy */
                   "    wfree=$(df -Pk '" WORK "' 2>/dev/null | awk 'NR==2 {print $4}')\n"
                   "    if [ \"$act\" = remove ] && { [ \"$sz\" -gt \"$cap\" ] || [ \"${wfree:-0}\" -lt $((sz + 65536)) ]; }; then\n"
                   "      nocopy=1; echo \"-- $id: removed without a safe copy (too big to copy, or no room for one)\"\n"
                   /* A big folder is not copied when its installer stages the new version beside it and swaps it in at the end (every
                    * install.sh since 2026-09-29: the old folder stays in place until then). Its rollback keeps what is in place and puts
                    * MPC.settings back. The drive needs room for the installer's staged copy (by du: what it takes there). */
                   "    elif [ \"$sz\" -gt \"$cap\" ] && [ \"$act\" = install ] && grep -q 'STAGE=' \"$2\" 2>/dev/null; then keep=1\n"
                   "      copy=$(du -sk \"$dir\" 2>/dev/null | cut -f1); free=$(df -Pk \"$(dirname \"$dir\")\" 2>/dev/null | awk 'NR==2 {print $4}')\n"
                   "      if [ \"${free:-0}\" -lt $((${copy:-$sz} + 65536)) ]; then echo \"$id|fail|not enough free space for the update\" >> \"$RES\"; return 1; fi\n"
                   "      echo \"-- $id: no copy kept ($((sz / 1024)) MB): its installer keeps the old folder until the new one is in place\"\n"
                   "    else\n"
                   "    if [ \"$sz\" -le \"$cap\" ]; then snap=\"$SNAP/$id.dir\"; need=$sz; echo \"-- $id: safe copy in memory ($((sz / 1024)) MB)\"\n"
                   "    else side=\"$(dirname \"$dir\")/.pm-safe-$id\"; snap=\"$side/${dir##*/}\"; copy=$(du -sk \"$dir\" 2>/dev/null | cut -f1); copy=${copy:-$sz}; need=$((2 * copy))\n"
                   "      echo \"-- $id: safe copy on the drive ($((copy / 1024)) MB), MPC starts again when the update is done\"; fi\n"
                   "    free=$(df -Pk \"$(dirname \"${side:-$snap}\")\" 2>/dev/null | awk 'NR==2 {print $4}')\n"
                   "    if [ \"${free:-0}\" -lt $((need + 65536)) ]; then echo \"$id|fail|not enough free space to keep a safe copy\" >> \"$RES\"; return 1; fi\n"
                   "    if [ -n \"$side\" ]; then\n"
                   "      rm -rf \"$side.part\"; mkdir -p \"$side.part\" && cp -a \"$dir\" \"$side.part/\" &\n"
                   "      cpid=$!; n=0; while kill -0 $cpid 2>/dev/null; do sleep 1; n=$((n + 1)); [ $((n %% 5)) -eq 0 ] && echo \"   $(du -sk \"$side.part\" 2>/dev/null | cut -f1) of $copy KB copied\"; done\n"
                   "      wait $cpid && sync && mv \"$side.part\" \"$side\" || { rm -rf \"$side.part\"; echo \"$id|fail|could not keep a safe copy\" >> \"$RES\"; return 1; }\n"
                   "    else cp -a \"$dir\" \"$snap\" || { rm -rf \"$snap\"; echo \"$id|fail|could not keep a safe copy\" >> \"$RES\"; return 1; }\n"
                   "    fi\n"
                   "    fi\n"
                   "  fi\n"
                   "  cp -p \"$SETTINGS\" \"$SNAP/$id.settings\" 2>/dev/null\n"
                   "  out=$(\"$@\" 2>&1); rc=$?\n  pidof MPC >/dev/null && { quiesce; splash_start; }   # an installer without -n started MPC again: MPC starts once, at the end\n"
                   /* the copy on the drive is renamed to .part before it is deleted: cut off half way through, it must not read as a whole one */
                   "  if [ $rc -eq 0 ]; then echo \"$out\"; echo \"$id|ok|$act $ver\" >> \"$RES\"\n"
                   "    if [ -n \"$side\" ]; then mv \"$side\" \"$side.part\"; rm -rf \"$side.part\" \"$side\"; elif [ -n \"$snap\" ]; then rm -rf \"$snap\"; fi\n"
                   "    rm -f \"$SNAP/$id.settings\"; return 0; fi\n"
                   "  echo \"$out\"\n"
                   /* a removal with no copy: the folder stays as the uninstaller left it (never deleted here), MPC.settings goes back */
                   "  if [ -n \"$nocopy\" ]; then [ -f \"$SNAP/$id.settings\" ] && cp -p \"$SNAP/$id.settings\" \"$SETTINGS\"\n"
                   "    echo \"$id|fail|the removal stopped and " NO_SAFE_COPY ": $(echo \"$out\" | tail -n 1 | tr '|' ' ')\" >> \"$RES\"; echo \"-- $id failed: no safe copy to put back\"; return 1; fi\n"
                   /* roll back: the failed folder is moved aside (not deleted) until the safety copy is back in its place. The copy on the
                    * drive goes back by a rename, so a power cut here leaves a whole .pm-safe-<id> for heal */
                   /* first the installer's half-made copies go (an older installer leaves them, filling the drive): its staged folder, and an
                    * addin's staged files */
                   "  if [ -n \"$snap\" ] && [ -d \"$snap\" ]; then\n"
                   "    rm -rf \"$(dirname \"$dir\")/.${dir##*/}.new\"\n"
                   "    for x in \"$dir\"/*.new; do [ -f \"$x\" ] && [ ! -e \"$snap/${x##*/}\" ] && rm -f \"$x\"; done\n"
                   "  fi\n"
                   /* an installer that changed nothing leaves nothing to put back (and putting it back needs the folder's size free again) */
                   "  if [ -n \"$snap\" ] && [ -d \"$snap\" ] && diff -rq \"$snap\" \"$dir\" >/dev/null 2>&1; then\n"
                   "    if [ -n \"$side\" ]; then mv \"$side\" \"$side.part\"; rm -rf \"$side.part\"; else rm -rf \"$snap\"; fi\n"
                   "  elif [ -n \"$snap\" ] && [ -d \"$snap\" ]; then\n"
                   "    bad=\"$(dirname \"$dir\")/.pm-failed-$id\"; rm -rf \"$bad\"\n"
                   "    if [ -e \"$dir\" ] && ! mv \"$dir\" \"$bad\"; then echo \"-- $id: could not move the failed folder aside; the safety copy stays at ${side:-$snap}\"\n"
                   "    elif if [ -n \"$side\" ]; then mv \"$snap\" \"$dir\"; else cp -a \"$snap\" \"$dir\"; fi; then\n"
                   "      rm -rf \"$bad\"; if [ -n \"$side\" ]; then rmdir \"$side\"; else rm -rf \"$snap\"; fi\n"
                   "    else rm -rf \"$dir\"\n"
                   /* no room for the failed folder and the old one at once: when removing the failed one makes enough, it goes first (the
                    * safety copy in memory is whole) */
                   "      if [ -z \"$side\" ] && [ -e \"$bad\" ]; then\n"
                   "        free=$(df -Pk \"$(dirname \"$dir\")\" 2>/dev/null | awk 'NR==2 {print $4}'); h=$(du -sk \"$bad\" 2>/dev/null | cut -f1); w=$(du -sk \"$snap\" 2>/dev/null | cut -f1)\n"
                   "        [ $((${free:-0} + ${h:-0})) -ge $((${w:-0} + 1024)) ] && rm -rf \"$bad\"\n"
                   "      fi\n"
                   "      if [ -z \"$side\" ] && [ ! -e \"$bad\" ] && cp -a \"$snap\" \"$dir\"; then rm -rf \"$snap\"; echo \"-- $id: the old folder is back (the failed one went first, to make room)\"\n"
                   "      else [ -e \"$bad\" ] && { rm -rf \"$dir\"; mv \"$bad\" \"$dir\"; }; echo \"-- $id: could not put the old folder back; the safety copy stays at ${side:-$snap}\"; fi\n"
                   "    fi\n"
                   "  elif [ $keep = 1 ]; then   # nothing was copied: what is in place stays, the installer's leftovers go\n"
                   "    p=$(dirname \"$dir\"); b=$(basename \"$dir\")\n"
                   "    [ ! -d \"$dir\" ] && [ -d \"$p/.$b.old\" ] && mv \"$p/.$b.old\" \"$dir\"\n"
                   "    rm -rf \"$p/.$b.new\"; [ -d \"$dir\" ] && rm -rf \"$p/.$b.old\"\n"
                   "  elif [ -n \"$dir\" ] && [ -z \"$snap\" ]; then rm -rf \"$dir\"   # a new install: nothing was there before\n"
                   "  fi\n"
                   "  [ -f \"$SNAP/$id.settings\" ] && cp -p \"$SNAP/$id.settings\" \"$SETTINGS\"\n"
                   "  kept=''; [ $keep = 1 ] && kept=' (its files in place were kept; MPC.settings was put back)'\n"
                   "  echo \"$id|fail|$(echo \"$out\" | tail -n 1 | tr '|' ' ')$kept\" >> \"$RES\"; echo \"-- $id failed: rolled back$kept\"; return 1\n}\n",
                m->dev->state, m->dev->settings, m->dev->base, nsteps);
        {   /* the recovery script apply.sh runs first (and the Manager at start) */
            FILE *v = fopen(WORK "/recover.sh", "w");
            if (v) { fputs(RECOVER_SH, v); fclose(v); }
            else err = "recover.sh could not be written";
        }
        {   /* the update screen: the plugins' names for its titles, and its program copied out of this plugin's folder (a self-update replaces
             * that folder while it runs). Without it (an older zip, a build without the payload) apply.sh just runs without a screen. */
            FILE *v = fopen(WORK "/names", "w");
            if (v) { for (int k = 0; k < m->npkg; k++) fprintf(v, "%s\t%s\n", m->pkg[k].id, m->pkg[k].name); fclose(v); }
            char src[320], cmd[900];
            bg_src(m, src, sizeof src);
            if (!*src && m->own[0]) snprintf(src, sizeof src, "%s", m->own);   /* the Plugin Manager app: the program sits in its own folder */
            unlink(WORK "/splash");
            if (*src && snprintf(cmd, sizeof cmd, "[ -f '%s/openmpc-pm-splash' ] && cp '%s/openmpc-pm-splash' '" WORK "/splash.new' && chmod 755 '" WORK "/splash.new' && "
                                 "mv '" WORK "/splash.new' '" WORK "/splash'", src, src) < (int)sizeof cmd)
                sh(cmd);
        }
        if (m->dev->vst2) {   /* MPC OS 3.10.1: the folder copier / plugin.json writer (tools/vst2_migrate.sh), run while MPC is stopped */
            FILE *v = fopen(WORK "/vst2.sh", "w");
            if (v) { fputs(VST2_MIGRATE_SH, v); fclose(v); }
            else err = "vst2.sh could not be written";
        }
        if (!err && m->reenable)   /* before anything else: with the switches off MPC would not list what the steps below install. MPC is stopped, so its own settings
                                    * write cannot undo this; only the values change (CRLF kept), nothing is added to a file that lacks a key. */
            fprintf(f, "echo '-- turn External Plugin Support back on'\n"
                       "item 'enh-on' '' register '' sh -c 'sed \"s|\\(name=\\\"Enhancements.Enabled\\\" val=\\\"\\)0|\\11|; s|\\(name=\\\"Enhancements.VST2Support\\\" val=\\\"\\)0|\\11|\" \"$1\" > \"$1.new\" && mv \"$1.new\" \"$1\"' sh '%s'\n",
                    m->dev->settings);
        if (!err && m->migrate)   /* first, so an update below finds (and upgrades) the VST2 copy with the user's files in it */
            fprintf(f, "echo '-- move to VST2 Plugins'\nprogress move '' ''\nif sh '" WORK "/vst2.sh' --apply; then echo 'move-to-vst2|ok|move' >> \"$RES\"; "
                       "else echo 'move-to-vst2|fail|not every plugin could be copied to VST2 Plugins (" WORK "/apply.log)' >> \"$RES\"; fi\n");
        if (!err && m->nregq) {   /* LOCATIONS: add each drive's Synths folder to MPC.settings (CRLF kept); item() snapshots the settings for a rollback */
            FILE *a = fopen(WORK "/loc_add.awk", "w");
            if (a) {
                fputs("/<\\/SynthContentLocations>/ && !done { cr = ($0 ~ /\\r$/) ? \"\\r\" : \"\"; print \"      <Location>\" loc \"</Location>\" cr; done = 1 }\n"
                      "{ print }\nEND { exit !done }\n", a);
                fclose(a);
            } else err = "could not write the registration files";
            for (int r = 0; r < m->nregq && !err; r++) {
                if (!safe(m->regq[r]) || strpbrk(m->regq[r], "&<>\"|")) { err = "has an unsupported character in its name"; break; }
                fprintf(f, "echo '-- register location %s'\nitem 'loc-%d' '' register '' sh -c 'mkdir -p \"$1\" && awk -v loc=\"$1\" -f \"$2\" \"$3\" > \"$3.new\" && mv \"$3.new\" \"$3\"' sh '%s' '" WORK "/loc_add.awk' '%s'\n",
                        m->regq[r], r + 1, m->regq[r], m->dev->settings);
            }
        }
        for (i = 0; i < nq && !err; i++) {
            pkg_t *p = &q[i];
            /* a remove goes where it is; an update stays where it is if that folder can hold a plugin, else it (and a new
             * install) goes to the first good SynthContentLocations entry. The installer moves the entry by uid.
             * An addin's folder is ADDINS_DIR/<id>: its installer is told that folder, and its removal runs the
             * uninstall.sh kept there (-n: MPC is already stopped; no STATE record, the folder's manifest has it). */
            if (p->queued == Q_REGISTER) {
                const char *key = !strcmp(m->dev->arch, "aarch64") ? "pluginList-arm-64bit" : "pluginList-arm";
                char ef[300];
                snprintf(ef, sizeof ef, WORK "/%s.entry", p->id);
                FILE *x = fopen(ef, "w");
                if (x) { fputs(m->dev->orphan[p->orphan - 1].entry, x); fclose(x); }
                FILE *a = fopen(WORK "/plugin_list.awk", "w");
                if (a) { fputs(PLUGIN_LIST_AWK, a); fclose(a); }
                if (!x || !a) { err = "could not write the registration files"; break; }
                fprintf(f, "echo '-- register %s'\nitem '%s' '' register '' sh -c 'awk -v mode=add -v file=\"$1\" -v uid=\"$2\" -v entryfile=\"$3\" "
                           "-v listkey=%s -f \"$4\" \"$5\" > \"$5.new\" && mv \"$5.new\" \"$5\"' sh '%s' '%s' '%s' '" WORK "/plugin_list.awk' '%s' && rm -f '%s'\n",
                        p->id, p->id, key, m->dev->orphan[p->orphan - 1].file, m->dev->orphan[p->orphan - 1].uid, ef, m->dev->settings, ef);
                continue;
            }
            char target[280];
            if (is_addin(p) && p->queued == Q_REMOVE) snprintf(target, sizeof target, "%s", p->synths);
            else if (is_addin(p)) snprintf(target, sizeof target, "%s/%s", m->dev->addins, addin_id(p));
            else snprintf(target, sizeof target, "%s", p->queued == Q_REMOVE ? p->synths
                          : m->dev->vst2 == 2 || (p->closed && p->installed[0]) ? vst2_target(m, p)   /* 3.10.1: VST2 Plugins; an update on the drive it is already on (install.sh keeps user files) */
                          : p->synths[0] && good_target(p->synths) ? p->synths : dest(m));
            if (m->dev->vst2 != 2 && !is_addin(p) && p->queued == Q_INSTALL && !p->synths[0]) {   /* (3.10.1: the move to VST2 Plugins runs first) */
                /* installed before by something that left no mpc-plugin.json (older installers): the catalog name and the entry's name differ,
                 * so it did not read as installed. An entry already pointing into a folder of this package's name is that install: update it in
                 * place instead of making a second copy on the picked drive (Force, 2026-10-31: AW Ambience in /sdcard and on the SSD) */
                char f0[200] = "";
                manifest_str(p->dir, "folder", f0, sizeof f0);
                const char *bn = strrchr(f0, '/') ? strrchr(f0, '/') + 1 : f0;
                for (int k = 0; bn[0] && k < m->dev->nent; k++) {
                    char fd[320], *sl;
                    snprintf(fd, sizeof fd, "%s", m->dev->ent[k].file);
                    if (!(sl = strrchr(fd, '/'))) continue;
                    *sl = 0;   /* the plugin folder */
                    char *b2 = strrchr(fd, '/');
                    if (!b2 || strcmp(b2 + 1, bn) || !is_dir(fd)) continue;
                    *b2 = 0;   /* its Synths folder */
                    if (good_target(fd)) { snprintf(target, sizeof target, "%s", fd); break; }
                }
            }
            if (m->dev->vst2 == 2 && !is_addin(p) && p->queued == Q_INSTALL) {   /* an update stays on the drive it is on (no second copy) */
                char f0[200] = "", fd[480];
                if (manifest_str(p->dir, "folder", f0, sizeof f0), !f0[0]) manifest_str(p->dir, "skin", f0, sizeof f0);
                const char *bn = strrchr(f0, '/') ? strrchr(f0, '/') + 1 : f0;
                for (int k = 0; bn[0] && k < m->dev->nvdrv; k++) {
                    snprintf(fd, sizeof fd, "%s/%s", m->dev->vdrv[k], bn);
                    /* only a folder with the plugin in it (a .so): a removal keeps the user's files (ROMs) in the folder, and that
                     * must not pull a new install away from the drive the user picked (Key 37 G2, 2026-11-14) */
                    DIR *pd = is_dir(fd) ? opendir(fd) : NULL;
                    struct dirent *pe;
                    int so = 0;
                    while (pd && !so && (pe = readdir(pd))) { size_t l = strlen(pe->d_name); so = l > 3 && !strcmp(pe->d_name + l - 3, ".so"); }
                    if (pd) closedir(pd);
                    if (so) { snprintf(target, sizeof target, "%s", m->dev->vdrv[k]); break; }
                }
            }
            const char *synths = target;
            char fo[200] = "", dirp[560] = "";   /* the folder the installer writes (the package's "folder"), snapshotted for a rollback */
            if (is_addin(p)) snprintf(dirp, sizeof dirp, "%s", target);
            else if (manifest_str(p->dir, "folder", fo, sizeof fo), (fo[0] || (manifest_str(p->dir, "skin", fo, sizeof fo), fo[0])) && !strchr(fo, '\n'))
                snprintf(dirp, sizeof dirp, "%s/%s", target, strrchr(fo, '/') ? strrchr(fo, '/') + 1 : fo);   /* quoted below (shq): L'Cronx - VST - ... */
            char dq[1200];
            shq(dirp, dq, sizeof dq);
            if (is_addin(p) && !m->dev->addins[0]) { err = "cannot be installed: this MPC has no writable " ADDINS_DIR " for addins"; break; }
            if (!synths[0] || !safe(synths)) { err = "has no install location"; break; }
            if (is_addin(p) && p->queued == Q_INSTALL)
                fprintf(f, "echo '-- install %s %s'\nitem '%s' '%s' install '%s' sh '%s/install.sh' -y -n -t '%s' && rm -rf '%s' '" WORK "/%s.zip'\n",
                        p->id, p->latest, p->id, dq, p->latest, p->dir, synths, pkroot(p, pr, sizeof pr), p->id);
            else if (is_addin(p))
                fprintf(f, "echo '-- remove %s'\nitem '%s' '%s' remove '' sh '%s/uninstall.sh' -y -n -t '%s'\n", p->id, p->id, dq, synths, synths);
            else if (p->queued == Q_INSTALL) {
                /* MPC 3.10.1 needs a plugin.json beside the plugin-meta.xml an older installer writes: written only after the install
                 * succeeded (a failed one is rolled back and keeps the plugin.json it had, plugin-manager #46) */
                int js = m->dev->vst2 == 2 && dq[0];
                fprintf(f, "echo '-- install %s %s'\nif item '%s' '%s' install '%s' sh '%s/install.sh' -y $(batch '%s/install.sh') -t '%s'; then\n"
                           "  setstate '%s' '%s'; rm -rf '%s' '" WORK "/%s.zip'\n%s%s%s%s%sfi\n",
                        p->id, p->latest, p->id, dq, p->latest, p->dir, p->dir, synths, p->id, p->latest, pkroot(p, pr, sizeof pr), p->id,
                        js ? "  [ -d '" : "", js ? dq : "", js ? "' ] && sh '" WORK "/vst2.sh' --json '" : "", js ? dq : "", js ? "'\n" : "");
            } else {
                fprintf(f, "echo '-- remove %s'\nitem '%s' '%s' remove '' sh '%s/uninstall.sh' -y $(batch '%s/uninstall.sh') -t '%s' && setstate '%s' '' && rm -rf '%s' '" WORK "/%s.zip'\n",
                        p->id, p->id, dq, p->dir, p->dir, synths, p->id, pkroot(p, pr, sizeof pr), p->id);
                const char *fb = strrchr(dq, '/');   /* removed from Synths: its copy in VST2 Plugins goes too, or MPC 3.10.1 keeps listing it */
                if (m->dev->vst2 && m->dev->vst2dir[0] && fb && strcmp(synths, m->dev->vst2dir) && safe(m->dev->vst2dir))
                    fprintf(f, "rm -rf '%s%s'\n", m->dev->vst2dir, fb);
                for (int k = 1; fb && k < m->dev->nvdrv; k++)   /* and on any other drive */
                    if (strcmp(synths, m->dev->vdrv[k]) && safe(m->dev->vdrv[k])) fprintf(f, "rm -rf '%s%s'\n", m->dev->vdrv[k], fb);
            }
        }
        if (tpq) fprintf(f, "X='" WORK "/thumbs'; R=%lld; echo '-- thumbnails'; progress thumbs '' ''; ok=1\n", tprev);
        if (tpq && m->tp_plug && safe(m->own)) {
            /* MPC is stopped: the thumbnail pack (DESIGN 6c) into each skin folder. Per folder: a copy, the pack's common files and then
             * those for that folder's theme over it, the whole skin checked against the pack's manifest, then swapped in; anything amiss keeps the folder as it was.
             * Journalled per folder (recover.sh puts back one cut off between its two renames). Before the theme step, which then copies
             * the wanted (now updated) theme over "Plugin Skins" if it still differs. */
            fprintf(f, "T='%s'\n"
                       "for d in 'Plugin Skins.dark' 'Plugin Skins.light' 'Plugin Skins'; do\n"
                       "  [ -d \"$T/$d\" ] || continue\n"
                       "  t=$(cat \"$T/$d/.theme\" 2>/dev/null || echo light)\n"
                       "  [ -f \"$X/$t/.thumbs-manifest\" ] || { ok=0; echo \"-- thumbnails: the pack has no $t skin\"; break; }\n"
                       "  jot \"begin${TAB}thumbs$TAB$T$TAB$d\"\n"
                       "  rm -rf \"$T/.thumbs.new\" \"$T/.thumbs.old\"\n"
                       "  if cp -a \"$T/$d\" \"$T/.thumbs.new\" && { [ ! -d \"$X/common\" ] || cp -a \"$X/common/.\" \"$T/.thumbs.new/\"; } && cp -a \"$X/$t/.\" \"$T/.thumbs.new/\" && (cd \"$T/.thumbs.new\" && sha256sum -c .thumbs-manifest >/dev/null 2>&1) "
                       "&& echo \"$R\" > \"$T/.thumbs.new/.thumbs-rev\" && mv \"$T/$d\" \"$T/.thumbs.old\" && mv \"$T/.thumbs.new\" \"$T/$d\"; then rm -rf \"$T/.thumbs.old\"\n"
                       "  else ok=0; [ -d \"$T/$d\" ] || mv \"$T/.thumbs.old\" \"$T/$d\"; rm -rf \"$T/.thumbs.new\"; echo \"-- thumbnails: $d kept as it was\"; fi\n"
                       "  jot \"end${TAB}thumbs\"\n"
                       "  [ $ok = 1 ] || break\n"
                       "done\n", m->own);
        }
        if (tpq && m->tp_app)   /* the app's store: the unpacked pack and its revision, swapped in whole; pm-app-start.sh checks it against the app's skin */
            fprintf(f, "A='" APP_DIR "'; rm -rf \"$A/thumbs.new\" \"$A/thumbs.old\"\n"
                       "if cp -a \"$X\" \"$A/thumbs.new\" && echo \"$R\" > \"$A/thumbs.new/rev\" && { [ ! -d \"$A/thumbs\" ] || mv \"$A/thumbs\" \"$A/thumbs.old\"; } && mv \"$A/thumbs.new\" \"$A/thumbs\"; then\n"
                       "  rm -rf \"$A/thumbs.old\"; echo '-- thumbnails: kept for the Plugin Manager app'\n"
                       "else ok=0; rm -rf \"$A/thumbs.new\"; [ -d \"$A/thumbs\" ] || [ ! -d \"$A/thumbs.old\" ] || mv \"$A/thumbs.old\" \"$A/thumbs\"; echo '-- thumbnails: the app kept its own'; fi\n");
        if (tpq) fprintf(f, "rm -rf \"$X\"\n[ $ok = 1 ] || echo 'thumbs|fail|the new thumbnails did not check out; the skin is as it was' >> \"$RES\"\n");
        if (m->theme_can && app_installed()) {
            /* the app keeps the choice in its own folder; pm-app-start.sh lays that skin out at MPC's next start (and after every reboot) */
            const char *w = m->theme ? "light" : "dark";
            if (m->theme_app) fprintf(f, "echo '-- theme %s'; [ $((STEP + 1)) -ge \"$NSTEP\" ] && NSTEP=$((NSTEP + 1)); progress theme '' ''\n", w);
            fprintf(f, "echo %s > '" APP_DIR "/theme.new' && mv '" APP_DIR "/theme.new' '" APP_DIR "/theme'\n", w);
        }
        if (!m->theme_app && m->theme_can && m->own[0] && safe(m->own)) {
            /* MPC is stopped: copy the wanted skin over "Plugin Skins" (staged, then swapped; the old one goes last). Decided here, after the
             * items, from the skin that is in place now: the Manager's own update has just brought the packaged (light) skin back, and a
             * user who chose dark got light after every update until one more restart (FAQ, 2026-11). */
            const char *w = m->theme ? "light" : "dark";
            /* journalled (recover.sh puts the skin back if this is cut off). NSTEP counted it only when the theme differed at APPLY: a
             * self-update that brought the light skin back makes it one step more */
            fprintf(f, "T='%s'; W=%s\n"
                       "if [ -d \"$T/Plugin Skins.$W\" ] && [ \"$(cat \"$T/Plugin Skins/.theme\" 2>/dev/null || echo light)\" != \"$W\" ]; then\n"
                       "  echo \"-- theme $W\"; [ $((STEP + 1)) -ge \"$NSTEP\" ] && NSTEP=$((NSTEP + 1))\n"
                       "  progress theme '' ''; jot \"begin${TAB}theme$TAB$T${TAB}theme\"\n"
                       "  rm -rf \"$T/.skin.new\" \"$T/.skin.old\" && cp -a \"$T/Plugin Skins.$W\" \"$T/.skin.new\" && "
                       "mv \"$T/Plugin Skins\" \"$T/.skin.old\" && mv \"$T/.skin.new\" \"$T/Plugin Skins\" && rm -rf \"$T/.skin.old\"\n"
                       "  jot \"end${TAB}theme\"\n"
                       "fi\n", m->own, w);
        }
        /* MPC's skin image cache (a RAM disk only a reboot empties) grows ~400 MB per MPC start and, full, makes skins draw black (Live III, 2026-10-28).
         * MPC is stopped here, so nothing has the files open: empty it before MPC starts again, so the manager's own restarts do not fill it. */
        fprintf(f, "if ! pidof MPC >/dev/null; then rm -f /var/volatile/tmp/filmstrips/temp_*.img 2>/dev/null; echo '-- image cache emptied'; fi\n"
                   "progress start '' ''; rm -f \"$J\"; sync\n"
                   "[ -n \"$SPL\" ] && sleep 1; splash_stop   # \"Starting MPC\" stays on the screen until MPC draws its own\n"
                   "pidof MPC >/dev/null || systemctl start acvs\nrm -f \"$0\"\necho \"== done $(date)\"\n");
        fclose(f);
    }
    pthread_mutex_lock(&m->mu);
    m->downloading = 0;
    m->reprompt = 0;
    if (err) {
        m->failed = 1;
        say_locked(m, ERR, "%s: %s. Nothing on the MPC was changed.", i < nq ? q[i].name : "APPLY", err);
    } else {
        m->ready = 1;
        say_locked(m, WARN, "Ready. Save your project: APPLY restarts MPC.");
    }
    pthread_mutex_unlock(&m->mu);
}

static void do_prepare(mgr_t *m) {
    pkg_t *q = calloc(MAXPKG, sizeof *q);   /* ~1 MB: kept off MPC's small thread stacks */
    if (q) prepare(m, q);
    free(q);
}

/* Start `sh script` outside MPC (acvs.service), so it survives MPC being stopped. 0 when started. Host builds never run it (a dry run),
 * except FS_ANY tests with PM_DETACHED_RUN set, which run it in the foreground. */
static int launch_detached(mgr_t *m, const char *script) {
#if defined(__arm__) || defined(__aarch64__)
    if (m->dev->systemd_run) {
        char unit[64], path[300];
        snprintf(unit, sizeof unit, "--unit=openmpcpm-apply-%ld", (long)time(NULL));
        snprintf(path, sizeof path, "%s", script);
        char *argv[] = {"systemd-run", unit, "--collect", "/bin/sh", path, NULL};
        return run(argv) ? -1 : 0;
    }
    /* untested fallback: leave acvs.service's cgroup by hand (cgroup v2 root) so stopping MPC doesn't kill us */
    char cmd[400];
    snprintf(cmd, sizeof cmd, "echo $$ > /sys/fs/cgroup/cgroup.procs && (setsid /bin/sh '%s' </dev/null >/dev/null 2>&1 &)", script);
    return sh(cmd) ? -1 : 0;
#else
    (void)m;
#ifdef FS_ANY
    if (getenv("PM_DETACHED_RUN")) { char cmd[400]; snprintf(cmd, sizeof cmd, "sh '%s'", script); return sh(cmd) ? -1 : 0; }
#endif
    logf_("dry run: %s written, not run", script);   /* host tests: never touch the build machine */
    return 0;
#endif
}

/* apply.sh is running while a process has "openmpc-pm/apply.sh" on its command line */
static int apply_running(void) {
    DIR *d = opendir("/proc");
    if (!d) return 0;
    int found = 0;
    for (struct dirent *e; !found && (e = readdir(d));) {
        if (e->d_name[0] < '0' || e->d_name[0] > '9') continue;
        char path[64], c[512];
        snprintf(path, sizeof path, "/proc/%s/cmdline", e->d_name);
        FILE *f = fopen(path, "r");
        if (!f) continue;
        size_t n = fread(c, 1, sizeof c - 1, f);
        fclose(f);
        for (size_t i = 0; i < n; i++) if (!c[i]) c[i] = ' ';
        c[n] = 0;
        found = strstr(c, "openmpc-pm/apply.sh") != NULL;
    }
    closedir(d);
    return found;
}

static void do_launch(mgr_t *m) {
    pthread_mutex_lock(&m->mu);
    m->apply_since = time(NULL) - 1;
    m->apply_watch = mono_ms() + 15 * 60 * 1000;   /* the always-on server outlives the restart: it refreshes by itself once the apply has written its result */
    pthread_mutex_unlock(&m->mu);
    say(m, OK, "Restarting MPC\xe2\x80\xa6 it will be back in a few seconds");
    logf_("launching apply.sh");
#if defined(__arm__) || defined(__aarch64__)
    if (launch_detached(m, WORK "/apply.sh")) { logf_("launching apply.sh failed"); say(m, ERR, "MPC could not be restarted. Nothing was changed."); }
#else
    (void)launch_detached;
    say(m, OK, "Dry run: apply.sh written");   /* host tests: never touch the build machine */
#endif
}

static int count_queued(const mgr_t *m);
static int can_apply(const mgr_t *m);
static void *worker(void *ud) {
    mgr_t *m = ud;
    mkdir(WORK, 0755);
    pthread_mutex_lock(&m->mu);
    m->job = J_REFRESH;
    for (;;) {
        while (!m->quit && m->job == J_NONE) {
            if (m->apply_watch) {   /* an apply was launched: when apply.sh is over and has left its result, show it and clear what it did from the queue */
                struct stat rs;
                if (mono_ms() > m->apply_watch) m->apply_watch = 0;
                else if (!stat(WORK "/result", &rs) && rs.st_mtime >= m->apply_since && !apply_running()) { m->apply_watch = 0; m->job = J_REFRESH; break; }
            }
            if (!m->retry_at && !m->apply_watch) { pthread_cond_wait(&m->cv, &m->mu); continue; }
            long long left = m->retry_at ? m->retry_at - mono_ms() : 1000;
            if (m->apply_watch && left > 1000) left = 1000;
            if (left <= 0) {   /* due: only while nothing is queued or being answered, so a retry never pulls the list from under a choice */
                m->retry_at = 0;
                if (!m->online && !m->ready && !m->confirm && !count_queued(m)) m->job = J_REFRESH;
                continue;
            }
            struct timespec ts;
            clock_gettime(CLOCK_REALTIME, &ts);
            ts.tv_sec += left / 1000; ts.tv_nsec += (left % 1000) * 1000000L;
            if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
            pthread_cond_timedwait(&m->cv, &m->mu, &ts);
        }
        if (m->quit) break;
        int job = m->job;
        m->job = J_NONE;
        m->busy = job;
        m->rev++;
        pthread_mutex_unlock(&m->mu);
        if (job == J_REFRESH) {
            do_refresh(m);
            /* An update brings the packaged (light) skin back while the saved choice may be dark: the swap is already queued, but nobody
             * would see it. The first start after that prepares it and opens the restart prompt (CANCEL keeps it queued). */
            pthread_mutex_lock(&m->mu);
            int boot = m->theme_boot && theme_dirty(m) && count_queued(m) == 1 && !m->dev->problem[0] && !m->quit;
            m->theme_boot = 0;
            pthread_mutex_unlock(&m->mu);
            if (boot) {
                do_prepare(m);
                pthread_mutex_lock(&m->mu);
                if (m->ready) m->confirm = 1;
                pthread_mutex_unlock(&m->mu);
            }
        }
        else if (job == J_PREPARE) do_prepare(m);
        else if (job == J_LAUNCH) do_launch(m);
        else if (job == J_PATCH) do_patch(m);
        else if (job == J_PAPPLY) do_papply(m);
        pthread_mutex_lock(&m->mu);
        m->busy = 0;
        if (m->prepq && !m->job) {   /* the APPLY that came in during the refresh */
            m->prepq = 0;
            if (!m->ready && can_apply(m)) m->job = J_PREPARE;
        }
        m->rev++;
    }
    pthread_mutex_unlock(&m->mu);
    return NULL;
}

/* ---- what the screen shows: everything is computed from the state on each read ---- */

static int installed(const pkg_t *p) { return p->installed[0] != 0; }
/* a < b as dotted numbers ("0.10.0" > "0.9.0"); equal numbers: a "-beta" style suffix is older than none, otherwise by text */
static int ver_older(const char *a, const char *b) {
    for (;;) {
        char *ea, *eb;
        long x = strtol(a, &ea, 10), y = strtol(b, &eb, 10);
        if (ea == a || eb == b) break;   /* no number left on one side */
        if (x != y) return x < y;
        a = ea; b = eb;
        if (!*a && *b == '.') a = ".0";   /* 1.2 is 1.2.0 */
        if (!*b && *a == '.') b = ".0";
        if (*a == '.' && *b == '.') { a++; b++; continue; }
        break;
    }
    return strcmp(a, b) && (!*b ? *a != 0 : *a && strcmp(a, b) < 0);
}
static int has_update(const pkg_t *p) {   /* a known older version, or an old-layout install; one newer than the catalog's is not an update */
    return p->url[0] && installed(p) && (p->legacy || (strcmp(p->installed, "?") && ver_older(p->installed, p->latest)));
}

/* the cards of the current tab and filter; build-yourself plugins (no download) are left out: not plug and play */
static int nth_tag(const pkg_t *p, int k, char *b, int n) {   /* tag k (0-based) of p into b; 0 when it has fewer */
    const char *t = p->alltags;
    for (int i = 0; *t == '|' && t[1]; i++) {
        const char *e = strchr(t + 1, '|');
        if (!e) break;
        if (i == k) { snprintf(b, n, "%.*s", (int)(e - t - 1), t + 1); return 1; }
        t = e;
    }
    return 0;
}

static int has_tag(const pkg_t *p, const char *tag) {
    char want[40];
    snprintf(want, sizeof want, "|%s|", tag);
    return strstr(p->alltags, want) != NULL;
}

static int sorts_before(const mgr_t *m, int a, int b) {   /* in the current sort; ties by name */
    const pkg_t *p = &m->pkg[a], *q = &m->pkg[b];
    int c = m->sort == 0 ? strcmp(q->updated, p->updated) : m->sort == 1 ? strcmp(q->first, p->first)
          : m->sort == 2 ? (q->downloads > p->downloads) - (q->downloads < p->downloads) : 0;
    return c ? c < 0 : strcasecmp(p->name, q->name) < 0;
}

static int has_text(const char *hay, const char *needle) {   /* case-insensitive substring */
    size_t n = strlen(needle);
    for (; *hay; hay++)
        if (!strncasecmp(hay, needle, n)) return 1;
    return 0;
}

static int matches(const pkg_t *p, const char *q) {   /* the search: name, author or a tag */
    return has_text(p->name, q) || has_text(p->author, q) || has_text(p->alltags, q);
}

/* not offered on this MPC: the catalog's "devices" does not list this model (an unknown model hides nothing), its author supports only MPC OS
 * 3.10.1+ ("min_os") and this MPC OS is older (no VST2 Support setting in MPC.settings), it is closed source and External Plugin Support is
 * not on, or it is a beta and SETTINGS hides betas. Something installed always shows. The screen and the web page both use this. */
static int hidden_here(const mgr_t *m, const pkg_t *p) {
    if (installed(p)) return 0;
    if (!strcmp(p->min_os, "3.10.1") && m->dev->vst2 == 0) return 1;
    if (p->closed && m->dev->vst2 != 2) return 1;
    if (p->devices[0] && m->dev->model_id[0]) {
        char tag[64];
        snprintf(tag, sizeof tag, "|%s|", m->dev->model_id);
        if (!strstr(p->devices, tag)) return 1;
    }
    return !m->show_beta && !strcmp(p->channel, "beta");
}

static char name_initial(const pkg_t *p) {   /* the A-Z filter's letter: the name's first letter or digit, '#' for a digit or symbol */
    const char *nm = p->name;
    while (*nm && !isalnum((unsigned char)*nm)) nm++;
    int c = *nm ? toupper((unsigned char)*nm) : 0;
    return c >= 'A' && c <= 'Z' ? c : '#';
}

/* A local zip's card for a plugin a catalog card already shows as installed (the same folder): INSTALLED lists the plugin once, by its
 * catalog card. Left in, every zip kept in local-plugins doubled its plugin there, first in the list and with the zip's version rather
 * than the installed one (a Live III showed "Plugin-Manager-G2-1.3.6" INSTALLED next to 2.0.0, 2026-11-22). A newer zip still shows
 * under UPDATES, and a zip of a plugin the catalog does not have stays its only card. */
static int local_twin(const mgr_t *m, const pkg_t *p) {
    const char *at = is_addin(p) ? p->synths : p->folder;   /* where it is installed */
    if (strncmp(p->id, "local-", 6) || !installed(p) || !at[0]) return 0;
    for (int i = 0; i < m->npkg; i++) {
        const pkg_t *q = &m->pkg[i];
        if (q != p && strncmp(q->id, "local-", 6) && installed(q) && !strcmp(is_addin(q) ? q->synths : q->folder, at)) return 1;
    }
    return 0;
}

static int visible_now(const mgr_t *m, int *idx) {
    int n = 0;
    for (int i = 0; i < m->npkg; i++) {
        const pkg_t *p = &m->pkg[i];
        if (!p->url[0]) continue;
        if (m->kindf == 1 && strcmp(p->kind, "instrument")) continue;
        if (m->kindf == 2 && strcmp(p->kind, "effect")) continue;
        if (m->kindf == 3 && !is_addin(p)) continue;
        if (m->srcf && p->closed != (m->srcf == 2)) continue;   /* OPEN / CLOSED */
        if (hidden_here(m, p)) continue;   /* made for other MPCs, or a beta with beta hidden */
        if (m->azf && name_initial(p) != m->azf) continue;
        if (m->tab == 0 && installed(p)) continue;   /* DISCOVER: what isn't on this MPC yet */
        if (m->tag[0] && !has_tag(p, m->tag)) continue;
        if (m->q[0] && !matches(p, m->q)) continue;
        if (m->tab == 1 && (!installed(p) || local_twin(m, p))) continue;
        if (m->tab == 2 && !has_update(p)) continue;
        idx[n++] = i;
    }
    for (int a = 1; a < n; a++)   /* insertion sort, stable; n is small */
        for (int b = a; b > 0 && sorts_before(m, idx[b], idx[b - 1]); b--) { int t = idx[b]; idx[b] = idx[b - 1]; idx[b - 1] = t; }
    return n;
}

/* The cards' plugins, in order. The screen asks for dozens of values every refresh, each needing this list, so it is
 * worked out once per change: anything that changes it (a tap, the worker) bumps m->rev. Called with mu held. */
static int visible(const mgr_t *m, int *idx) {
    mgr_t *w = (mgr_t *)m;
    if (w->vis_rev != m->rev + 1) { w->vis_n = visible_now(m, w->vis_idx); w->vis_rev = m->rev + 1; }
    memcpy(idx, m->vis_idx, sizeof(int) * m->vis_n);
    return m->vis_n;
}

enum { S_NONE, S_INSTALL, S_UPDATE, S_INSTALLED, S_Q_INSTALL, S_Q_UPDATE, S_Q_REMOVE, S_DISABLED, S_MENU, S_REGISTER, S_Q_REGISTER };

static int pkg_state(const mgr_t *m, int i) {   /* card_state() without the card's menu */
    const pkg_t *p = &m->pkg[i];
    if (p->orphan) return p->queued ? S_Q_REGISTER : S_REGISTER;
    if (p->queued == Q_REMOVE) return S_Q_REMOVE;
    if (p->queued == Q_INSTALL) return installed(p) ? S_Q_UPDATE : S_Q_INSTALL;
    if (m->dev->problem[0] && !installed(p)) return S_DISABLED;
    if (!installed(p)) return S_INSTALL;
    return has_update(p) ? S_UPDATE : S_INSTALLED;
}

static int card_state(const mgr_t *m, int i) { return m->menu == i ? S_MENU : pkg_state(m, i); }

static int detail_of(const mgr_t *m) {   /* the detail view's pkg index, -1 when the list shows */
    for (int i = 0; m->detail[0] && i < m->npkg; i++)
        if (!strcmp(m->pkg[i].id, m->detail)) return i;
    return -1;
}

static int count_updates(const mgr_t *m) {
    int n = 0;
    for (int i = 0; i < m->npkg; i++) n += has_update(&m->pkg[i]);
    return n;
}

static int installs_queued(const mgr_t *m) {   /* a plugin or addin will be written to a drive */
    for (int i = 0; i < m->npkg; i++) if (m->pkg[i].queued == Q_INSTALL) return 1;
    return 0;
}

static int count_queued(const mgr_t *m);
/* May APPLY run? Not with a device problem, except that "No install location" (every Synths folder full, read-only, noexec) only
 * stops installs: a removal frees the space that turned installing off, and could not be applied (emulator, full drive, 2026-11). */
static int can_apply(const mgr_t *m) {
    if (!count_queued(m)) return 0;
    if (!m->dev->problem[0]) return 1;
    return !strcmp(m->dev->problem, "No install location") && !installs_queued(m);
}

static int count_queued(const mgr_t *m) {
    int n = theme_dirty(m) + m->reenable + m->migrate + m->nregq + m->clearcache + tp_queued(m);   /* a theme change (or the move to VST2 Plugins) is applied like an install: stop MPC, ..., start MPC */
    for (int i = 0; i < m->npkg; i++) n += m->pkg[i].queued != 0;
    return n;
}

static void changes_text(const mgr_t *m, char *b, int n) {   /* the restart prompt's list: +new, old > new, -removed */
    int k = 0;
    b[0] = 0;
    for (int i = 0; i < m->npkg && k < n; i++) {
        const pkg_t *p = &m->pkg[i];
        const char *sep = k ? "\xc2\xa0\xc2\xb7  " : "";   /* no-break space: a wrapped line never starts with the dot */
        if (p->queued == Q_REMOVE) k += snprintf(b + k, n - k, "%s\xe2\x88\x92 %s", sep, p->name);
        else if (p->queued && installed(p) && strcmp(p->installed, "?"))
            k += snprintf(b + k, n - k, "%s%s %s > %s", sep, p->name, p->installed, p->latest);
        else if (p->queued) k += snprintf(b + k, n - k, "%s+ %s %s", sep, p->name, p->latest);
    }
    if (theme_dirty(m) && k < n) k += snprintf(b + k, n - k, "%sTheme: %s", k ? "\xc2\xa0\xc2\xb7  " : "", m->theme ? "light" : "dark");
    if (m->clearcache && k < n) k += snprintf(b + k, n - k, "%sClear image cache", k ? "\xc2\xa0\xc2\xb7  " : "");
    if (tp_queued(m) && k < n) k += snprintf(b + k, n - k, "%sNew thumbnails (%d)", k ? "\xc2\xa0\xc2\xb7  " : "", m->tp.nnew);
    for (int r = 0; r < m->nregq && k < n; r++) k += snprintf(b + k, n - k, "%sRegister %s", k ? "\xc2\xa0\xc2\xb7  " : "", m->regq[r]);
    if (m->reenable && k < n) k += snprintf(b + k, n - k, "%sTurn External Plugin Support on", k ? "\xc2\xa0\xc2\xb7  " : "");
    if (m->migrate && k < n) snprintf(b + k, n - k, "%sMove %d plugin%s to VST2 Plugins", k ? "\xc2\xa0\xc2\xb7  " : "", m->dev->nmove, m->dev->nmove == 1 ? "" : "s");
}

/* the web page's address while one instance serves it (web.c), shared by every instance: the one on screen may not be the one
 * holding the port */
static pthread_mutex_t web_mu;   /* priority-inheriting, as m->mu: made once by pi_mutex_init() (mgr_create) */
static pthread_once_t web_mu_once = PTHREAD_ONCE_INIT;
static char web_url[64];

static void queue_text(const mgr_t *m, char *b, int n) {
    int q = count_queued(m), k;
    if (!q) {
        char u[64];
        pthread_mutex_lock(&web_mu);
        snprintf(u, sizeof u, "%s", web_url);
        pthread_mutex_unlock(&web_mu);
        if (u[0]) snprintf(b, n, "On your phone or computer: %s", u);
        else snprintf(b, n, "Nothing queued. Pick INSTALL or UPDATE on a plugin.");
        return;
    }
    k = snprintf(b, n, "%d change%s queued:", q, q > 1 ? "s" : "");
    for (int i = 0; i < m->npkg && k < n; i++)
        if (m->pkg[i].queued)
            k += snprintf(b + k, n - k, "  %s%s", m->pkg[i].queued == Q_REMOVE ? "\xe2\x88\x92" : "+", m->pkg[i].name);
    if (theme_dirty(m) && k < n) k += snprintf(b + k, n - k, "  Theme: %s", m->theme ? "light" : "dark");
    if (m->clearcache && k < n) k += snprintf(b + k, n - k, "  Clear image cache");
    if (tp_queued(m) && k < n) k += snprintf(b + k, n - k, "  Thumbnails");
    for (int r = 0; r < m->nregq && k < n; r++) k += snprintf(b + k, n - k, "  Register %s", m->regq[r]);
    if (m->reenable && k < n) k += snprintf(b + k, n - k, "  Turn External Plugin Support on");
    if (m->migrate && k < n) snprintf(b + k, n - k, "  Move %d to VST2 Plugins", m->dev->nmove);
}

static void initials(const char *name, char *b) {   /* first letters of the first two words that start with a letter */
    int k = 0, word = 1;
    const char *first = NULL;
    for (const char *c = name; *c && k < 2; c++) {
        int al = (*c >= 'A' && *c <= 'Z') || (*c >= 'a' && *c <= 'z'), an = al || (*c >= '0' && *c <= '9');
        if (al && word) { if (!k) first = c; b[k++] = (*c >= 'a' && *c <= 'z') ? *c - 32 : *c; }
        word = !an;
    }
    /* one word only: its next letter or digit (a byte of a multi-byte character such as the "π" in "πMorpH" is neither: it would give garbage) */
    for (const char *c = first ? first + 1 : name; k == 1 && *c; c++) {
        if ((*c >= 'A' && *c <= 'Z') || (*c >= '0' && *c <= '9')) b[k++] = *c;
        else if (*c >= 'a' && *c <= 'z') b[k++] = *c - 32;
    }
    b[k] = 0;
}

/* The thumbnail ids in r<N>_shot option order, as the skin MPC loaded was built with: <skin>/openmpc_shots.txt, one id per line
 * (vst/shots.py). A thumbnail pack (DESIGN 6c) swaps a skin and its list together while MPC is stopped, so the list read at start always
 * matches the skin on screen. No file (a skin from before 2.2): the compiled SHOTS. Options run to SHOT_CAP (padding after the ids), so
 * a list longer than that is refused and the compiled one kept. */
static char **g_shots;
static int g_nshots = -1;   /* -1: the compiled SHOTS */
static pthread_mutex_t g_shots_mu = PTHREAD_MUTEX_INITIALIZER;
static int shots_load(const char *skin) {   /* the ids read, or -1 (the compiled list stays) */
    char path[600], line[96];
    snprintf(path, sizeof path, "%s/openmpc_shots.txt", skin);
    FILE *f = fopen(path, "r");
    if (!f) return -1;
    char **v = NULL;
    int n = 0, bad = 0;
    while (fgets(line, sizeof line, f)) {
        line[strcspn(line, "\r\n")] = 0;
        if (!line[0]) continue;
        if (n >= SHOT_CAP) { bad = 1; break; }
        char **nv = realloc(v, (size_t)(n + 1) * sizeof *v);
        if (!nv) { bad = 1; break; }
        v = nv;
        if (!(v[n] = strdup(line))) { bad = 1; break; }
        n++;
    }
    fclose(f);
    if (bad) { for (int i = 0; i < n; i++) free(v[i]); free(v); return -1; }
    pthread_mutex_lock(&g_shots_mu);
    char **old = g_shots; int on = g_nshots;
    g_shots = v; g_nshots = n;
    pthread_mutex_unlock(&g_shots_mu);
    for (int i = 0; i < on; i++) free(old[i]);
    free(old);
    return n;
}

static int shot(const char *id) {   /* its r<N>_shot option: 1 + its index in the skin's list, 0: none */
    int r = 0;
    pthread_mutex_lock(&g_shots_mu);
    if (g_nshots >= 0) { for (int i = 0; i < g_nshots && !r; i++) if (!strcmp(g_shots[i], id)) r = i + 1; }
    else for (int i = 0; i < (int)(sizeof SHOTS / sizeof *SHOTS) && !r; i++) if (!strcmp(SHOTS[i], id)) r = i + 1;
    pthread_mutex_unlock(&g_shots_mu);
    return r;
}

/* line `want` (0-based) of s word-wrapped at `width` characters; the last of `lines` ends in "..." when text is left */
static void wrap_line(const char *s, int want, int lines, int width, char *b, int n) {
    for (int l = 0;; l++) {
        while (*s == ' ') s++;
        const char *e = s, *sp = NULL;
        int c = 0;
        for (; *e && c < width; e++) {
            if ((*e & 0xc0) != 0x80) c++;
            if (*e == ' ') sp = e;
        }
        while ((*e & 0xc0) == 0x80) e++;
        int more = *e != 0;
        if (more && sp && *e != ' ') e = sp;
        if (l == want) {
            int len = (int)(e - s);
            if (l == lines - 1 && more) {
                while (len > 0 && s[len - 1] == ' ') len--;
                snprintf(b, n, "%.*s\xe2\x80\xa6", len, s);
            } else snprintf(b, n, "%.*s", len, s);
            if (!b[0]) snprintf(b, n, " ");
            return;
        }
        s = e;
    }
}

static void short_date(const char *iso, char *b, int n) {   /* "2026-10-02" -> "2 Oct", with the year when not this one */
    static const char *mon[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
    int y, mo, d;
    time_t now = time(NULL);
    struct tm tm;
    localtime_r(&now, &tm);
    if (sscanf(iso, "%d-%d-%d", &y, &mo, &d) != 3 || mo < 1 || mo > 12) { snprintf(b, n, "\xe2\x80\x94"); return; }
    if (y == tm.tm_year + 1900) snprintf(b, n, "%d %s", d, mon[mo - 1]);
    else snprintf(b, n, "%d %s %d", d, mon[mo - 1], y);
}

static void spaced(const char *in, char *out, int n) {   /* catalog slugs ("fm-synth") as words */
    int k = 0;
    for (; *in && k < n - 1; in++) out[k++] = *in == '-' ? ' ' : *in;
    out[k] = 0;
}

/* a card's field (key after "rN_"), for the plugin at pkg index i (or -1: an empty card) */
static void card_field(const mgr_t *m, int i, const char *f, char *b, int n) {
    const pkg_t *p = i >= 0 ? &m->pkg[i] : NULL;
    b[0] = 0;
    if (!strcmp(f, "vis")) snprintf(b, n, "%d", p != NULL && m->loaded);
    else if (!p) snprintf(b, n, !strcmp(f, "state") || !strcmp(f, "inst") || !strcmp(f, "chan") || !strcmp(f, "cpu") ||
                                 !strcmp(f, "old") || !strcmp(f, "tested") || !strcmp(f, "shot") || !strcmp(f, "src") ? "0" : " ");
    else if (!strcmp(f, "state")) snprintf(b, n, "%d", card_state(m, i));
    else if (!strcmp(f, "inst")) snprintf(b, n, "%d", installed(p) && !p->orphan);
    else if (!strcmp(f, "init")) initials(p->name, b);
    else if (!strcmp(f, "shot")) snprintf(b, n, "%d", shot(p->id));
    else if (!strcmp(f, "kindtxt")) snprintf(b, n, "%s", is_addin(p) ? "ADDIN" : !strcmp(p->kind, "effect") ? "FX" : "INST");
    else if (!strcmp(f, "src")) snprintf(b, n, "%d", p->closed);
    else if (!strcmp(f, "meta")) {
        char st[32], tg[96];
        spaced(p->style, st, sizeof st);
        spaced(p->tags, tg, sizeof tg);
        snprintf(b, n, "%sby %s%s%s%s%s", p->closed ? "Closed source  \xc2\xb7  " : "", p->author, st[0] ? "  \xc2\xb7  " : "", st, tg[0] ? "  \xc2\xb7  " : "", tg);
    }
    else if (!strcmp(f, "chan")) snprintf(b, n, "%d", !strcmp(p->channel, "beta") ? 2 : 1);   /* 0: no card */
    else if (!strcmp(f, "cpu")) snprintf(b, n, "%d", !strcmp(p->cpu, "WARN") || !strcmp(p->cpu, "FAIL"));
    else if (!strcmp(f, "old")) snprintf(b, n, "%d", p->legacy && !p->closed);   /* the closed-source badge takes that place */
    else if (!strcmp(f, "tested")) snprintf(b, n, "%d", p->tested[0] != 0);
    else if (!strcmp(f, "tested_txt")) snprintf(b, n, "Tested: %s", !strncmp(p->tested, "Akai ", 5) ? p->tested + 5 : p->tested);
    else if (!strcmp(f, "ver")) snprintf(b, n, "v%s", p->latest);
    else if (!strcmp(f, "from")) snprintf(b, n, "%s%s", has_update(p) && !p->legacy ? "from " : " ",
                                          has_update(p) && !p->legacy ? p->installed : "");
    else if (!strcmp(f, "size")) {
        if (p->size >= 1000000) snprintf(b, n, "%.1f MB", p->size / 1e6);
        else snprintf(b, n, "%lld KB", p->size / 1000);
    } else if (!strcmp(f, "info")) {   /* what the list is sorted by */
        char d[24];
        if (m->sort == 2) snprintf(b, n, "%d download%s", p->downloads, p->downloads == 1 ? "" : "s");
        else { short_date(m->sort == 1 ? p->first : p->updated, d, sizeof d); snprintf(b, n, "%s %s", m->sort == 1 ? "Released" : "Updated", d); }
    }
    else snprintf(b, n, "0");   /* the triggers */
}

static void *web_thread(void *ud);   /* web.c, included below the actions it calls */

/* ---- engine interface ---- */

/* A lock that MPC's audio thread may wait on, priority-inheriting. The wrapper polls readouts from the audio thread (vst2_wrap.c,
 * under its own lock, already priority-inheriting) and get_param takes m->mu; with a plain mutex here the chain stopped at m->mu,
 * so the worker or web thread holding it (ordinary priority) could wait for a CPU while the audio thread waited for it. On a busy
 * Gen1 under emulation that wait reached MPC's audio watchdog, which tries to stop the audio thread, cannot, kills it and aborts
 * ("!! killing thread by force !!", "FATAL: exception not rethrown"): MPC went down mid-scenario. */
static void pi_mutex_init(pthread_mutex_t *mu) {
    pthread_mutexattr_t ma;
    pthread_mutexattr_init(&ma);
    pthread_mutexattr_setprotocol(&ma, PTHREAD_PRIO_INHERIT);
    pthread_mutex_init(mu, &ma);
    pthread_mutexattr_destroy(&ma);
}
static void web_mu_init(void) { pi_mutex_init(&web_mu); }

static void *mgr_create(const char *data_dir) {
    (void)data_dir;
    mgr_t *m = calloc(1, sizeof *m);
    if (!m) return NULL;
    pi_mutex_init(&m->mu);
    pthread_once(&web_mu_once, web_mu_init);
    pthread_cond_init(&m->cv, NULL);
    m->rows = ROWS_DEFAULT;
    m->sel = m->menu = -1;
    m->online = 1;
    snprintf(m->status, sizeof m->status, "Starting\xe2\x80\xa6");
    m->sticky = 1;
    m->dev = calloc(1, sizeof *m->dev);
    if (!m->dev) { free(m); return NULL; }
    if (pthread_create(&m->th, NULL, worker, m)) { free(m->dev); free(m); return NULL; }
    m->show_beta = m->web_pref = 1;
    {
        char b0[200];
        cfg_base_guess(b0, sizeof b0);
        if (b0[0]) { m->show_beta = cfg_get(b0, "beta", 1); m->web_pref = cfg_get(b0, "web", 1); }
    }
    m->web_on = m->web_pref && !getenv("PM_NO_WEB") && !pthread_create(&m->web, NULL, web_thread, m);
    return m;
}

static void mgr_destroy(void *inst) {
    mgr_t *m = inst;
    pthread_mutex_lock(&m->mu);
    m->quit = 1;
    pthread_cond_signal(&m->cv);
    pthread_mutex_unlock(&m->mu);
    pthread_join(m->th, NULL);
    if (m->web_on) pthread_join(m->web, NULL);
    free(m->dev);
    free(m);
}

static void post(mgr_t *m, int job) {   /* called with mu held */
    if (m->busy || m->job) return;
    m->job = job;
    pthread_cond_signal(&m->cv);
}

/* The first APPLY. post() drops a job while the worker is busy, so a press during a refresh (slow on a bad network) was lost while the
 * web page was told it was taken: it is kept and runs when the refresh ends. 0 when the worker is busy with something else. mu held. */
static int post_prepare(mgr_t *m) {
    if (!m->busy && !m->job) { post(m, J_PREPARE); return 1; }
    if (m->job == J_PREPARE || m->busy == J_PREPARE) return 1;
    if (m->busy != J_REFRESH && m->job != J_REFRESH) return 0;
    m->prepq = 1;
    logf_("apply: pressed during a refresh, preparing when it ends");
    return 1;
}

/* The restart prompt's GO. post() drops a job while the worker is busy; with ready cleared first the press was lost without a word and
 * the apply never ran. It stays ready, so the next press goes through. 1 when the launch was posted. Called with mu held. */
static int post_launch(mgr_t *m) {
    if (m->busy || m->job) { logf_("apply: GO while the worker is busy (busy=%d job=%d), still ready", m->busy, m->job); return 0; }
    m->ready = 0;
    post(m, J_LAUNCH);
    logf_("apply: GO accepted");
    return 1;
}

static void requeue(mgr_t *m, pkg_t *p, int q) {   /* any change to the queue drops a prepared or failed APPLY */
    p->queued = q;
    m->ready = m->failed = 0;
    m->prepq = 0;   /* an APPLY still waiting was for the queue as it was */
    m->sticky = 0;
    m->menu = -1;
}

static void act(mgr_t *m, int i, const char *f) {   /* act, reinstall or remove on pkg i (mu held, not busy) */
    /* A new install of a closed-source plugin asks first, every time (an update, a reinstall or a removal of an installed one does not) */
    pkg_t *p = &m->pkg[i];
    int st = pkg_state(m, i);
    m->sel = i;
    if (!strcmp(f, "act")) {
        if (st == S_REGISTER) requeue(m, p, Q_REGISTER);
        else if (st == S_Q_REGISTER) requeue(m, p, 0);
        else if (st == S_INSTALL && p->closed) { snprintf(m->cwarn, sizeof m->cwarn, "%s", p->id); m->menu_open = 0; m->menu = -1; }
        else if (st == S_INSTALL || st == S_UPDATE) requeue(m, p, Q_INSTALL);
        else if (st == S_Q_INSTALL || st == S_Q_UPDATE || st == S_Q_REMOVE) requeue(m, p, 0);
        else if (st == S_DISABLED) say_locked(m, ERR, "Installing is turned off on this MPC (%s)", m->dev->problem);
    } else if (!installed(p) || p->orphan) {
        /* the menu (Reinstall, Remove) is only on installed plugins (not on a folder MPC does not list) */
    } else if (!strcmp(f, "more")) m->menu = m->menu == i ? -1 : i;
    else if (!strcmp(f, "reinstall")) requeue(m, p, Q_INSTALL);
    else if (!strcmp(f, "remove")) {
        if (p->legacy && is_addin(p)) { m->menu = -1; say_locked(m, ERR, "%s was installed by hand: update it first, then remove it", p->name); }
        else if (p->legacy) { m->menu = -1; say_locked(m, ERR, "%s is an old-style install: update it first, then remove it", p->name); }
        else requeue(m, p, Q_REMOVE);
    }
}

/* MPC sent one tap twice on a Live III (2026-10-28 trace of THEME, and the page arrows): a second press within `ms` of the last
 * accepted one is the same tap. Returns 1 for that repeat; otherwise records the time and returns 0. */
static int repeated(long long *last, int ms) {
#ifdef FS_ANY
    if (getenv("PM_TAPMS")) ms = ms ? atoi(getenv("PM_TAPMS")) : 0;   /* tests: a short window, so they need not wait 250 ms between taps */
#endif
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    long long now = ts.tv_sec * 1000LL + ts.tv_nsec / 1000000;
    if (now - *last < ms) return 1;
    *last = now;
    return 0;
}

#include "web.c"

/* the web page's address for the screen ("" when nothing serves it): from whichever instance serves it, or the background
 * server's when this plugin's own web page is off */
static void web_link(const mgr_t *m, char *b, int n) {
    pthread_mutex_lock(&web_mu);
    snprintf(b, n, "%s", web_url);
    pthread_mutex_unlock(&web_mu);
    if (!b[0] && m->bg_run) {
        char a[48];
        web_addr(a, sizeof a);
        if (a[0]) snprintf(b, n, "http://%s:%d", a, WEB_PORT);
    }
}

/* the trigger params (a tap), not the option params the host steps on purpose (kind, sort, ...), the keyboard keys or THEME (its own window) */
static int is_button(const char *key) {
    static const char *const end[] = {"_act", "_open", "_more", "_reinstall", "_remove", "_btn", "_pick1", "_pick2", "_pick3", "_pick4",
                                      "_close", "_back", "_cancel", "_go", "_clear", "_next", "_prev", "_reg", "_pick", "_rescan", "_chk"};
    size_t kl = strlen(key);
    if (!strcmp(key, "theme_btn")) return 0;
    if (!strcmp(key, "update_all") || !strcmp(key, "apply") || !strcmp(key, "refresh") || !strncmp(key, "d_tag", 5)) return 1;
    for (size_t i = 0; i < sizeof end / sizeof *end; i++) {
        size_t el = strlen(end[i]);
        if (kl > el && !strcmp(key + kl - el, end[i])) return 1;
    }
    return 0;
}

/* The wheel moves the highlight only over the plain card list: not in the details, the keyboard, an open dropdown or card menu, the restart prompt,
 * or while the manager prepares or restarts (those own the input; a turn there changes nothing) */
static int wheel_ok(const mgr_t *m, int busy) {
    return m->loaded && !m->detail[0] && !m->kb && !m->menu_open && m->menu < 0 && !m->confirm && !m->cwarn[0] && !busy;
}

static void mgr_set_param(void *inst, const char *key, const char *val) {
    mgr_t *m = inst;
    double v = atof(val);
    if (!access(WORK "/trace", F_OK) && strcmp(key, "display_rev"))   /* touch /tmp/pluginmgr/trace: log every input */
        logf_("set %s=%s", key, val);
    pthread_mutex_lock(&m->mu);
    if (!strcmp(key, "rows")) {   /* cards per page, for a taller screen (the mode-slot page); the first card shown stays in view */
        int r = (int)v;
        if (r >= 1 && r <= ROWS_MAX && r != m->rows) {
            int first = m->page * m->rows;
            m->rows = r;
            m->page = first / r;
            m->rev++;
        }
        pthread_mutex_unlock(&m->mu);
        return;
    }
    int idx[MAXPKG], nv = visible(m, idx), pages = nv ? (nv + m->rows - 1) / m->rows : 1;
    int busy = m->busy == J_PREPARE || m->busy == J_LAUNCH;
    if (v >= 0.5 && is_button(key)) {   /* the same button twice within 250 ms is one tap */
        if (!strcmp(key, m->tap_key) && repeated(&m->tap_t, 250)) { pthread_mutex_unlock(&m->mu); return; }
        if (strcmp(key, m->tap_key)) { snprintf(m->tap_key, sizeof m->tap_key, "%s", key); repeated(&m->tap_t, 0); }
    }
    if (v >= 0.5 && m->kb && !strncmp(key, "k_", 2)) {
        /* MPC sends a tap on a drawn key twice, with no release: Live III trace 2026-10-30, "set k_A=1" twice per tap, 30 to 140 ms apart
         * (the finger going down and lifting), so a letter was typed twice. The same key again within 250 ms of the accepted press is the same
         * tap, as for the buttons; only the same key counts, so typing different keys quickly is not affected. */
        if (!strcmp(key + 2, m->kb_key) && repeated(&m->kb_t, 250)) { pthread_mutex_unlock(&m->mu); return; }
        if (strcmp(key + 2, m->kb_key)) { snprintf(m->kb_key, sizeof m->kb_key, "%s", key + 2); repeated(&m->kb_t, 0); }
    }
    if (m->confirm && !m->reprompt && (!m->ready || busy)) m->confirm = 0;   /* nothing left to restart for */
    if (v >= 0.5 && !strcmp(key, "theme_btn") && m->theme_can && !m->confirm && !busy) {   /* the next apply carries it */
        if (repeated(&m->theme_t, 700)) { pthread_mutex_unlock(&m->mu); return; }
        m->theme = !m->theme;
        theme_save(m);
        m->ready = 0;   /* a prepared apply.sh does not have the swap (or still has it): prepare again */
        pthread_mutex_unlock(&m->mu);
        return;
    }
    if (m->cwarn[0] && !m->confirm) {   /* so does the closed-source warning */
        if (v >= 0.5 && !strcmp(key, "cwarn_go")) {
            for (int i = 0; i < m->npkg && !busy; i++)
                if (!strcmp(m->pkg[i].id, m->cwarn)) {
                    if (pkg_state(m, i) == S_INSTALL) requeue(m, &m->pkg[i], Q_INSTALL);
                    break;
                }
            m->cwarn[0] = 0;
        } else if (v >= 0.5 && !strcmp(key, "cwarn_cancel")) m->cwarn[0] = 0;
    } else if (m->confirm) {   /* the restart prompt takes every tap until it is answered */
        if (v >= 0.5 && !strcmp(key, "target_next") && ntargets(m) > 1 && m->ready && !busy) {
            m->tsel = (m->tsel + 1) % ntargets(m);   /* the apply script names the target: prepare again (the downloads are cached) */
            m->ready = 0;
            m->reprompt = 1;
            post_prepare(m);
        } else if (v >= 0.5 && !strcmp(key, "confirm_cancel")) m->confirm = 0;   /* the prepared queue stays ready */
        else if (v >= 0.5 && !strcmp(key, "confirm_go")) {
            m->confirm = 0;
            if (m->dev->nusable > 1) target_save(m);   /* remember the place the user confirmed */
            if (m->ready && !busy && !post_launch(m)) say_locked(m, WARN, "Still busy: press APPLY again.");
        }
    } else if (v >= 0.5 && !strcmp(key, "search_btn")) {   /* the header's search button or search chip: type */
        m->kb = 1;
        m->azf = 0;
        m->menu_open = 0;
        m->detail[0] = 0;
        m->tag[0] = 0;
        m->menu = -1;
    } else if (v >= 0.5 && !strcmp(key, "q_clear")) { m->q[0] = 0; m->kb = 0; m->page = 0; }
    else if (v >= 0.5 && m->kb && !strncmp(key, "k_", 2)) {   /* a key */
        const char *k = key + 2;
        size_t l = strlen(m->q);
        if (!strcmp(k, "done") || !strcmp(k, "hide")) m->kb = 0;
        else if (!strcmp(k, "clear")) m->q[0] = 0;
        else if (!strcmp(k, "back")) { if (l) m->q[l - 1] = 0; }
        else if (l + 1 < sizeof m->q && (!strcmp(k, "space") ? l && m->q[l - 1] != ' ' : k[0] && !k[1])) {
            m->q[l] = !strcmp(k, "space") ? ' ' : k[0];
            m->q[l + 1] = 0;
        }
        m->page = 0;
        m->menu = -1;
    } else if (v >= 0.5 && m->kb && !strncmp(key, "sr", 2) && (key[2] == '1' || key[2] == '2') && key[3] == '_') {   /* a match row */
        int k = key[2] - '1';
        if (k < nv && !strcmp(key + 4, "open")) {
            m->kb = 0;
            m->sel = idx[k];
            snprintf(m->detail, sizeof m->detail, "%s", m->pkg[idx[k]].id);
        } else if (k < nv && !strcmp(key + 4, "act") && !busy) act(m, idx[k], "act");
    } else if (!strcmp(key, "wsel")) {   /* the data wheel (#11): move the highlight over the cards, across pages; ignored while anything else has the input */
        int o = (int)(v + 0.5);
        /* no cards (still loading, an empty filter, the wrapper's host test): an ordinary parameter, so the host's nudges read back */
        if (!nv) { m->wsel_idle = o < 0 ? 0 : o > 1023 ? 1023 : o; m->wsel_on = 0; }
        else if (wheel_ok(m, busy)) {
            int f = o < 0 ? 0 : o > 2 * nv - 1 ? 2 * nv - 1 : o;   /* in half cards: two Q-Link ticks per card */
            m->wsel = f / 2; m->wsel_half = f % 2;
            m->wsel_on = nv > 0;
            m->page = m->wsel / m->rows;
            /* shown as the card selection (the tile's red outline, "card<r>_on", which the wrapper polls every 10 ms): a frame drawn
             * from a when= picture sat under the cards and never showed (Live III, 2026-11-22) */
            m->sel = idx[m->wsel];
        }
    } else if (!strcmp(key, "qpage")) {   /* Q-Link 2: the page, two ticks per page; the selection goes to the page's first card */
        int o = (int)(v + 0.5);
        if (!nv) m->qpage_idle = o < 0 ? 0 : o > 1023 ? 1023 : o;
        else if (wheel_ok(m, busy)) {
            int f = o < 0 ? 0 : o > 2 * pages - 1 ? 2 * pages - 1 : o;
            m->qpage_half = f % 2;
            if (f / 2 != m->page) {
                m->page = f / 2; m->menu = -1;
                m->wsel = m->page * m->rows; m->wsel_half = 0; m->wsel_on = 1; m->sel = idx[m->wsel];
            }
        }
    } else if (v >= 0.5 && !strcmp(key, "wsel_open")) {   /* the wheel's press: the highlighted plugin's details, as a tap on its card */
        if (wheel_ok(m, busy) && m->wsel_on && m->wsel < nv) {
            m->sel = idx[m->wsel];
            m->menu = -1;
            snprintf(m->detail, sizeof m->detail, "%s", m->pkg[idx[m->wsel]].id);
        }
    } else if (!strcmp(key, "tab") || !strcmp(key, "kind") || !strcmp(key, "sort")) {   /* option params: the index as a number
                                                                                       * (and how the host restores them) */
        int o = (int)(v + 0.5);
        if (key[0] == 't') m->tab = o; else if (key[0] == 'k') m->kindf = o; else m->sort = o < 0 || o > 3 ? 0 : o;
        m->page = 0;
        m->wsel = m->wsel_on = m->wsel_half = 0;
        m->menu = -1;
        m->menu_open = 0;
        if (key[0] != 's') m->detail[0] = 0;   /* the sort, restored with the project, leaves things be */
    } else if (!strncmp(key, "card", 4)) {   /* a tap anywhere on a card selects it and opens its details (both toggle
                                                 * directions); not before the catalog loaded, so a restored value can't */
        int r = key[4] - '1', k = m->page * m->rows + r;
        if (m->loaded && !m->detail[0] && k >= 0 && k < nv) {
            m->sel = idx[k];
            m->wsel = k; m->wsel_on = 1; m->wsel_half = 0;
            m->menu = -1;
            snprintf(m->detail, sizeof m->detail, "%s", m->pkg[idx[k]].id);
        }
    } else if (v < 0.5) {
        /* the other params are triggers: act on press only */
    } else if (!strcmp(key, "az_btn") && detail_of(m) < 0) m->menu_open = 4;   /* the A-Z jump menu */
    else if (!strncmp(key, "az_pick", 7) && atoi(key + 7) >= 1 && atoi(key + 7) <= 28 && m->menu_open == 4) {   /* '#', A to Z, then ALL */
        int k = atoi(key + 7) - 1;
        m->azf = k == 27 ? 0 : k == 0 ? '#' : 'A' + k - 1;
        m->menu_open = 0;
        m->menu = -1;
        m->page = 0;
    } else if (!strcmp(key, "menu_close")) m->menu_open = 0;   /* a tap outside an open dropdown */
    else if (!strcmp(key, "kind_btn") || !strcmp(key, "sort_btn")) {   /* opens only: a quick second tap (or a bounce)
                                                                         * before the menu is drawn must not close it */
        m->menu_open = key[0] == 'k' ? 1 : 2;
    } else if (!strcmp(key, "src_btn")) m->menu_open = 5;
    else if (!strncmp(key, "src_pick", 8) && key[8] >= '1' && key[8] <= '3' && m->menu_open == 5) {
        m->srcf = key[8] - '1';
        m->menu_open = 0;
        m->page = 0;
        m->menu = -1;
        m->detail[0] = 0;
        m->wsel = m->wsel_on = m->wsel_half = 0;
    } else if ((!strncmp(key, "kind_pick", 9) || !strncmp(key, "sort_pick", 9)) && key[9] >= '1' && key[9] <= '4' &&
               m->menu_open == (key[0] == 'k' ? 1 : 2)) {   /* a row of the open menu */
        if (key[0] == 'k') m->kindf = key[9] - '1'; else m->sort = key[9] - '1';
        m->menu_open = 0;
        m->page = 0;
        m->menu = -1;
        m->detail[0] = 0;
    } else if (!strcmp(key, "disk_btn") && ntargets(m) > 1 && !busy) m->menu_open = 3;   /* the drive menu: where new installs go */
    else if (!strncmp(key, "drv_pick", 8) && key[8] >= '1' && key[8] <= '4' && m->menu_open == 3) {
        int k = key[8] - '1';
        m->menu_open = 0;
        if (k < ntargets(m) && k != m->tsel % ntargets(m)) {
            m->tsel = k;
            target_save(m);   /* remembered, as a pick on the restart prompt is */
            m->ready = 0;     /* a prepared apply.sh names the old drive */
            post(m, J_REFRESH);   /* the readout shows the new drive's free space */
        }
    } else if (!strncmp(key, "loc", 3) && key[3] >= '1' && key[3] <= '4' && !strcmp(key + 4, "_pick") && !busy) {   /* LOCATIONS: MAKE DEFAULT */
        int ri = m->locpage * 4 + key[3] - '1';
        int k = ri < m->nlocs && m->locs[ri].pick ? loc_target_index(m, m->locs[ri].path) : -1;
        if (k >= 0 && ntargets(m) > 1) {
            m->tsel = k;
            target_save(m);   /* remembered, as a pick in the drive menu is */
            m->ready = 0;
            post(m, J_REFRESH);
        }
    } else if (!strncmp(key, "loc", 3) && key[3] >= '1' && key[3] <= '4' && !strcmp(key + 4, "_reg") && !busy) {   /* LOCATIONS: REGISTER / cancel */
        loc_reg_toggle(m, m->locpage * 4 + key[3] - '1');
    } else if (!strcmp(key, "set_beta_btn")) {   /* SETTINGS: beta plugins in Discover */
        m->show_beta = !m->show_beta;
        cfg_save(m);
        m->page = 0;
    } else if (!strcmp(key, "set_cache_btn")) {   /* SETTINGS: queue / cancel emptying the image cache (done by APPLY, MPC stopped) */
        m->clearcache = !m->clearcache;
        m->ready = 0;
    } else if (!strcmp(key, "set_thumbs_btn") && !busy) {   /* SETTINGS: queue / cancel the thumbnail pack (DESIGN 6c) */
        if (tp_offer(m)) { m->thumbsq = !m->thumbsq; m->ready = 0; }
    } else if (!strcmp(key, "set_web_btn")) {   /* SETTINGS: the web page, from the next MPC start */
        m->web_pref = !m->web_pref;
        cfg_save(m);
    } else if (!strcmp(key, "set_bgsrv_btn")) {   /* SETTINGS: install/remove the always-on background server (Gen2) */
        if (app_installed() && !m->bg_on)   /* removing this plugin's server is always allowed; installing it is not */
            say_locked(m, WARN, "The Plugin Manager app runs the background server: remove the app to use this plugin's");
        else if (!m->bg_avail)
            say_locked(m, ERR, "This build ships no background server payload");
        else if (m->bg_on) {
            int rc = bg_uninstall(m);
            if (rc == 0) say_locked(m, OK, "Background server removed. The web page is served only while this plugin is loaded.");
            else if (rc == 3) say_locked(m, ERR, "Removed, but the system partition is still read-write: restart the MPC");
            else say_locked(m, ERR, "Could not remove the background server");
        } else {
            int rc = bg_install(m);
            if (rc == 0) say_locked(m, OK, "Background server installed and started: it now serves the web page at boot, with or without this plugin loaded.");
            else if (rc == 3) say_locked(m, ERR, "Installed and started, but the system partition is still read-write: restart the MPC");
            else say_locked(m, ERR, "Could not install the background server (Gen1: MPC OS 3.9.x; Gen2: MPC OS 3.10.x)");
        }
        bg_refresh(m);
    } else if (!strncmp(key, "pat", 3) && key[3] >= '1' && key[3] <= '3' && !strcmp(key + 4, "_chk") && !m->busy && !m->job) {   /* PATCHES: CHECK */
        int pi = m->ptpage * 3 + key[3] - '1';
        if (pi < m->npt && pt_arch_ok(m, &m->pt[pi])) {
            m->ptidx = pi;
            m->ptconf = m->ptweb = 0;
            say_locked(m, OK, "Checking \"%s\": running its status (nothing is changed)\xe2\x80\xa6", m->pt[pi].title);
            post(m, J_PATCH);
        }
    } else if (!strncmp(key, "pat", 3) && key[3] >= '1' && key[3] <= '3' && !strcmp(key + 4, "_act") && !m->busy && !m->job) {   /* PATCHES: APPLY / UNDO, twice */
        int pi = m->ptpage * 3 + key[3] - '1';
        int kind = pi < m->npt ? pt_act_kind(m, &m->pt[pi]) : 0;
        if (kind) {
            long long now = mono_ms();
            int want = 1 + pi * 2 + (kind == 2);
            if (m->ptweb == want || (m->ptconf == want && now - m->ptconf_t < pt_tapwin(&m->pt[pi]))) {   /* the second tap in time; or the one tap that confirms what the web page asked for */
                m->ptconf = m->ptweb = 0;
                m->ptidx = pi;
                m->ptact = kind;
                say_locked(m, OK, "%s \"%s\"\xe2\x80\xa6", kind == 2 ? "Removing" : "Applying", m->pt[pi].title);
                post(m, J_PAPPLY);
            } else {   /* the first tap: the button asks again, and the status line says what the second one does */
                m->ptconf = want; m->ptconf_t = now;
                const patch_t *p = &m->pt[pi];
                char also[110] = "";   /* the status line holds 160 characters: titles are cut at their first colon */
                int ci[4], nc = kind == 1 ? pt_companions(m, p, ci) : 0;
                for (int i = 0; i < nc; i++) {
                    size_t k = strlen(also);
                    const char *t = m->pt[ci[i]].title;
                    snprintf(also + k, sizeof also - k, "%s\"%.*s\"", i ? ", " : " Also installs ", (int)(strcspn(t, ":") < 40 ? strcspn(t, ":") : 40), t);
                }
                if (nc > 0) strncat(also, " (keeps it after a reboot).", sizeof also - strlen(also) - 1);
                const char *w = kind == 2 ? "UNDO" : "APPLY";
                if (p->restarts) say_locked(m, WARN, "%s restarts MPC: save your project first.%s Tap %s again.", w, also, w);
                else say_locked(m, WARN, "%s of \"%.40s\" changes %.50s%s.%s Tap %s again.", w, p->title, p->modifies[0] ? p->modifies : "?",
                                p->reversible ? "" : " and cannot be undone", also, w);
            }
        }
    } else if (!strcmp(key, "pat_prev") && m->ptpage > 0) { m->ptpage--; m->ptconf = 0; }
    else if (!strcmp(key, "pat_next") && (m->ptpage + 1) * 3 < m->npt) { m->ptpage++; m->ptconf = 0; }
    else if (!strcmp(key, "loc_prev") && m->locpage > 0) m->locpage--;
    else if (!strcmp(key, "loc_next") && (m->locpage + 1) * 4 < m->nlocs) m->locpage++;
    else if (!strcmp(key, "loc_rescan") && !busy) post(m, J_REFRESH);
    else if (!strcmp(key, "d_back")) { m->detail[0] = 0; m->menu = -1; }
    else if (!strcmp(key, "tag_clear")) { m->tag[0] = 0; m->page = 0; }
    else if (!strncmp(key, "d_tag", 5) && key[5] >= '1' && key[5] <= '8') {   /* a tag button: list the plugins with that tag (in the current tab) */
        int i = detail_of(m);
        if (i >= 0 && nth_tag(&m->pkg[i], key[5] - '1', m->tag, sizeof m->tag)) { m->detail[0] = 0; m->menu = -1; m->page = 0; m->q[0] = 0; m->azf = 0; }
    } else if (key[0] == 'd' && key[1] == '_') {   /* d_act, d_more, d_reinstall, d_remove */
        int i = detail_of(m);
        if (i >= 0 && !busy) act(m, i, key + 2);
    } else if (!strcmp(key, "page_prev") && !m->detail[0] && m->page > 0) { m->page--; m->menu = -1; if (m->wsel_on) { m->wsel -= m->rows; m->wsel_half = 0; } }   /* hidden by the details */
    else if (!strcmp(key, "page_next") && !m->detail[0] && m->page + 1 < pages) { m->page++; m->menu = -1; if (m->wsel_on) { m->wsel = m->wsel + m->rows < nv ? m->wsel + m->rows : nv - 1; m->wsel_half = 0; } }   /* the highlight follows the page */
    else if (!strcmp(key, "refresh")) post(m, J_REFRESH);
    else if (!strcmp(key, "update_all") && !busy) {
        for (int i = 0; i < m->npkg; i++) if (has_update(&m->pkg[i]) && !m->pkg[i].queued) requeue(m, &m->pkg[i], Q_INSTALL);
    } else if (!strcmp(key, "apply") && !busy) {
        if (m->ready) m->confirm = 1;   /* restart only from the prompt */
        else if (can_apply(m)) post_prepare(m);
    } else if (key[0] == 'r' && key[1] >= '1' && key[1] <= '0' + m->rows && key[2] == '_' && !m->detail[0]) {
        int k = m->page * m->rows + key[1] - '1';
        const char *f = key + 3;
        if (k < nv && !strcmp(f, "open")) {   /* the thumbnail */
            m->sel = idx[k];
            m->wsel = k; m->wsel_on = 1; m->wsel_half = 0;
            m->menu = -1;
            snprintf(m->detail, sizeof m->detail, "%s", m->pkg[idx[k]].id);
        } else if (k < nv && !busy) act(m, idx[k], f);
    }
    m->rev++;
    pthread_mutex_unlock(&m->mu);
}

static int mgr_get_param(void *inst, const char *key, char *b, int n) {
    mgr_t *m = inst;
    size_t kl = strlen(key);
    /* The wrapper asks every text param for "<key>_on" (a list tile's selection) every 10 ms until it is told there is
     * none: only the cards' titles have one. Answering the others kept ~60 lookups running every 10 ms. */
    if (kl > 3 && !strcmp(key + kl - 3, "_on") && !(!strncmp(key, "card", 4) && key[4] >= '1' && key[4] <= '0' + m->rows)) return 0;
    pthread_mutex_lock(&m->mu);
    int idx[MAXPKG], nv = visible(m, idx), pages = nv ? (nv + m->rows - 1) / m->rows : 1, ok = 1;
    if (m->page >= pages) m->page = pages - 1;
    int upd = count_updates(m), q = count_queued(m), busy = m->busy == J_PREPARE || m->busy == J_LAUNCH;
    int d = detail_of(m);
    if (d < 0) m->detail[0] = 0;   /* gone from the catalog on a refresh */
    if (!strcmp(key, "display_rev")) snprintf(b, n, "%u", m->rev);
    else if (!strcmp(key, "wsel")) snprintf(b, n, "%d", !nv ? m->wsel_idle : m->wsel_on && m->wsel < nv ? 2 * m->wsel + m->wsel_half : 0);   /* the clamped value, in half cards: the host nudges from it */
    else if (!strcmp(key, "qpage")) snprintf(b, n, "%d", !nv ? m->qpage_idle : 2 * m->page + m->qpage_half);
    else if (!strcmp(key, "wsel_open")) snprintf(b, n, "0");
    else if (!strncmp(key, "hl", 2) && key[2] >= '1' && key[2] <= '0' + m->rows && !key[3])   /* the highlight frame of card row N */
        snprintf(b, n, "%d", m->wsel_on && !m->detail[0] && !m->kb && m->wsel < nv && m->wsel / m->rows == m->page && m->wsel % m->rows == key[2] - '1');
    else if (!strcmp(key, "tab")) snprintf(b, n, "%d", m->tab);
    else if (!strcmp(key, "kind")) snprintf(b, n, "%d", m->kindf);
    else if (!strcmp(key, "sort")) snprintf(b, n, "%d", m->sort);
    else if (!strcmp(key, "az_open")) snprintf(b, n, "%d", m->menu_open == 4);
    else if (!strcmp(key, "az_f")) snprintf(b, n, "%d", m->azf != 0);
    else if (!strcmp(key, "az_txt")) snprintf(b, n, "%s", m->azf ? (char[]){m->azf, 0} : "A\xe2\x80\x93Z");
    else if (!strcmp(key, "kind_open")) snprintf(b, n, "%d", m->menu_open == 1);
    else if (!strcmp(key, "sort_open")) snprintf(b, n, "%d", m->menu_open == 2);
    else if (!strcmp(key, "src_open")) snprintf(b, n, "%d", m->menu_open == 5);
    else if (!strcmp(key, "src_hl")) snprintf(b, n, "%d", m->menu_open == 5 ? 1 + m->srcf : 0);
    else if (!strcmp(key, "src_txt")) snprintf(b, n, "%s", (const char *[]){"ALL", "OPEN", "CLOSED"}[m->srcf % 3]);
    else if (!strcmp(key, "cwarn")) snprintf(b, n, "%d", m->cwarn[0] != 0);
    else if (!strcmp(key, "kind_hl")) snprintf(b, n, "%d", m->menu_open == 1 ? 1 + (m->kindf & 3) : 0);   /* the open menu's current row */
    else if (!strcmp(key, "sort_hl")) snprintf(b, n, "%d", m->menu_open == 2 ? 1 + (m->sort & 3) : 0);
    else if (!strcmp(key, "kind_txt")) snprintf(b, n, "%s", (const char *[]){"ALL", "INSTRUMENTS", "EFFECTS", "ADDINS"}[m->kindf & 3]);
    else if (!strcmp(key, "sort_txt")) snprintf(b, n, "%s", (const char *[]){"UPDATED", "NEWEST", "DOWNLOADS", "NAME"}[m->sort & 3]);
    else if (!strcmp(key, "dd")) snprintf(b, n, "%d", m->tag[0] || m->q[0] || !m->dev->problem[0]);   /* the dropdowns: not over the problem banner */
    else if (!strcmp(key, "net")) snprintf(b, n, "%d", !m->online);
    else if (!strcmp(key, "disk")) snprintf(b, n, "%d", (int)(m->disk_used * 10 + 0.5));   /* bar steps 0..10 */
    else if (!strcmp(key, "disk_txt")) {
        if (ntargets(m) > 1 && m->disk_free[0])   /* more than one place to install to: name it, and the ▾ says it opens a menu */
            snprintf(b, n, "%s \xc2\xb7 %.*s \xe2\x96\xbe", target_name(m, m->tsel % ntargets(m)),
                     (int)(strstr(m->disk_free, " free") ? strstr(m->disk_free, " free") - m->disk_free : (long)strlen(m->disk_free)), m->disk_free);
        else snprintf(b, n, "%s", m->disk_free[0] ? m->disk_free : " ");
    }
    else if (!strcmp(key, "drv_open")) snprintf(b, n, "%d", m->menu_open == 3);
    else if (!strcmp(key, "drv_hl")) snprintf(b, n, "%d", m->menu_open == 3 && ntargets(m) ? 1 + m->tsel % ntargets(m) : 0);
    else if (!strncmp(key, "drv", 3) && key[3] >= '1' && key[3] <= '4' && !strcmp(key + 4, "_txt")) {
        int k = key[3] - '1';
        if (k < ntargets(m)) {
            struct statvfs dv;
            char r[220];
            snprintf(r, sizeof r, "%s", target_at(m, k));
            char *sl = strrchr(r, '/');
            if (!is_dir(r) && sl && sl != r) *sl = 0;   /* "VST2 Plugins" not made yet: its drive */
            if (statvfs(r, &dv) == 0) snprintf(b, n, "%s  \xc2\xb7  %.1f GB free", target_name(m, k), (double)dv.f_bavail * dv.f_frsize / 1e9);
            else snprintf(b, n, "%s", target_name(m, k));
        } else snprintf(b, n, " ");
    }
    else if (!strncmp(key, "loc", 3) && key[3] >= '1' && key[3] <= '4' && key[4] == '_') {   /* LOCATIONS tab, rows 1..4 of the page */
        int ri = m->locpage * 4 + key[3] - '1';
        const locrow_t *r = ri < m->nlocs ? &m->locs[ri] : NULL;
        const char *f = key + 5;
        int queued = 0;
        for (int q = 0; r && q < m->nregq; q++) queued |= !strcmp(m->regq[q], r->path);
        if (!strcmp(f, "vis")) snprintf(b, n, "%d", r != NULL);
        else if (!strcmp(f, "def")) snprintf(b, n, "%d", r && r->dflt);
        else if (!strcmp(f, "canpick")) snprintf(b, n, "%d", r && r->pick);
        else if (!strcmp(f, "canreg")) snprintf(b, n, "%d", r && r->cand && r->usable && m->dev->hasloclist ? 1 + queued : 0);   /* off, register, queued */
        else if (!strcmp(f, "bar")) snprintf(b, n, "%d", r ? r->bar : 0);
        else if (!strcmp(f, "ok")) snprintf(b, n, "%d", !r ? 0 : r->cand && r->usable ? 3 : r->usable ? 1 : 2);   /* none, yes, no, not listed */
        else if (!strcmp(f, "name")) snprintf(b, n, "%s", r ? r->name : " ");
        else if (!strcmp(f, "info")) snprintf(b, n, "%s", r ? r->info : " ");
        else if (!strcmp(f, "state")) snprintf(b, n, "%s", r ? (queued ? "Queued: press APPLY on the PLUGINS tab (MPC restarts)" : r->state) : " ");
        else ok = 0;
    }
    else if (!strncmp(key, "pat", 3) && key[3] >= '1' && key[3] <= '3' && key[4] == '_') {   /* PATCHES tab, rows 1..3 of the page */
        int pi = m->ptpage * 3 + key[3] - '1';
        const patch_t *p = pi < m->npt ? &m->pt[pi] : NULL;
        const char *f = key + 5;
        if (!strcmp(f, "vis")) snprintf(b, n, "%d", p != NULL);
        else if (!strcmp(f, "title")) snprintf(b, n, "%s", p ? p->title : " ");
        else if (!strcmp(f, "s1") || !strcmp(f, "s2")) { if (p) wrap_line(p->summary, f[1] - '1', 2, 104, b, n); else snprintf(b, n, " "); }
        else if (!strcmp(f, "meta")) {
            if (p) snprintf(b, n, "Changes %s  \xc2\xb7  %s  \xc2\xb7  %s  \xc2\xb7  by %s", p->modifies[0] ? p->modifies : "?",
                            p->restarts ? "restarts MPC" : "no restart", p->reversible ? "can be undone" : "not reversible", p->author);
            else snprintf(b, n, " ");
        }
        else if (!strcmp(f, "for")) {
            if (!p) snprintf(b, n, " ");
            else if (!pt_arch_ok(m, p)) snprintf(b, n, "Not for this device: built for %s, this MPC is %s", p->arch, m->dev->arch);
            else if (p->checked && p->restarts && (p->supported || !strcmp(p->state, "patched")))   /* the warning first: a long reason would push it off the row */
                snprintf(b, n, "%s restarts MPC: save your project first.  \xc2\xb7  %s%s%s", strcmp(p->state, "patched") ? "APPLY" : "UNDO", p->state,
                         p->reason[0] ? "  \xc2\xb7  " : "", p->reason);
            else if (p->checked) snprintf(b, n, "Checked on this MPC: %s%s%s", p->state, p->reason[0] ? "  \xc2\xb7  " : "", p->reason);
            else snprintf(b, n, "For: %.108s", p->os);
        }
        else if (!strcmp(f, "pill"))   /* none, not checked, stock (can apply), applied, not supported, other device, check failed */
            snprintf(b, n, "%d", !p ? 0 : !pt_arch_ok(m, p) ? 5 : !p->checked ? 1 : !strcmp(p->state, "error") ? 6
                                  : p->supported && (!strcmp(p->state, "stock") || !strcmp(p->state, "old-patch")) ? 2 : !strcmp(p->state, "patched") ? 3 : 4);
        else if (!strcmp(f, "canact")) {   /* off, apply, undo, confirm apply, confirm undo */
            int kind = pt_act_kind(m, p);
            int want = 1 + pi * 2 + (kind == 2);
            snprintf(b, n, "%d", !kind ? 0 : m->ptweb == want || (m->ptconf == want && mono_ms() - m->ptconf_t < pt_tapwin(p)) ? 2 + kind : kind);
        }
        else if (!strcmp(f, "canchk")) snprintf(b, n, "%d", p && pt_arch_ok(m, p) ? 1 + p->checked : 0);   /* off, check, check again */
        else ok = 0;
    }
    else if (!strcmp(key, "pat_pages")) snprintf(b, n, "%d", m->npt > 3);
    else if (!strcmp(key, "pat_page")) snprintf(b, n, "%d / %d", m->ptpage + 1, m->npt ? (m->npt + 2) / 3 : 1);
    else if (!strcmp(key, "pat_foot") && m->ptweb > 0 && (m->ptweb - 1) / 2 < m->npt)
        snprintf(b, n, "The web page asks to %s \"%s\": find its card and tap %s once to confirm.%s", (m->ptweb - 1) % 2 ? "UNDO" : "APPLY",
                 m->pt[(m->ptweb - 1) / 2].title, (m->ptweb - 1) % 2 ? "UNDO" : "APPLY",
                 m->pt[(m->ptweb - 1) / 2].restarts ? " MPC restarts: save your project first." : "");
    else if (!strcmp(key, "pat_foot") && m->sticky) {   /* "Restarting MPC to apply…", the result after the restart: shown here, as this page has no status line */
        char *e = strstr(m->status, "\xe2\x80\xa6");   /* the footer is one short line: stop at the "…" that starts the second sentence, and keep it under ~76 characters */
        int len = e ? (int)(e - m->status) + 3 : (int)strlen(m->status);
        if (len > 76) { len = 76; while (len > 0 && ((unsigned char)m->status[len] & 0xc0) == 0x80) len--; }
        snprintf(b, n, "%.*s", len, m->status);
    }
    else if (!strcmp(key, "pat_foot")) snprintf(b, n, m->npt ? "%d device patches. CHECK runs a patch's status on this MPC and changes nothing." : "No patch list yet (needs the network).", m->npt);
    else if (!strcmp(key, "about_ver")) snprintf(b, n, "Plugin Manager %s", PM_VERSION);
    else if (!strcmp(key, "about_inst")) {   /* the manifest of the copy on disk, which can differ from the running build */
        const char *iv = "";
        for (int i = 0; i < m->npkg; i++) if (!strcmp(m->pkg[i].id, "plugin-manager-g2")) iv = m->pkg[i].installed;
        if (!iv[0]) snprintf(b, n, "Not listed as installed");
        else if (!strcmp(iv, "?")) snprintf(b, n, "Installed copy: version unknown");
        else if (!strcmp(iv, PM_VERSION)) snprintf(b, n, "Installed copy: %s (matches)", iv);
        else snprintf(b, n, "Installed copy says %s, this build is %s", iv, PM_VERSION);
    }
    else if (!strcmp(key, "about_dev"))
        snprintf(b, n, "%s  \xc2\xb7  %s  \xc2\xb7  glibc %s (MPC OS %s, inferred)", m->dev->model_id[0] ? m->dev->model_id : "unknown model", m->dev->arch,
                 dev_glibc(), glibc_less(dev_glibc(), "2.39") ? "2.x" : "3.x");
    else if (!strcmp(key, "about_net")) snprintf(b, n, "Catalog: %s", m->online ? "online" : "offline");
    else if (!strcmp(key, "set_theme_txt")) snprintf(b, n, "%s%s", m->theme ? "LIGHT" : "DARK", theme_dirty(m) ? "  \xc2\xb7  restart" : "");
    else if (!strcmp(key, "set_beta_txt")) snprintf(b, n, "%s", m->show_beta ? "SHOWN" : "HIDDEN");
    else if (!strcmp(key, "thumbs_can")) snprintf(b, n, "%d", !tp_offer(m) ? 0 : tp_queued(m) ? 2 : 1);   /* off, get, queued */
    else if (!strcmp(key, "set_thumbs_txt")) {
        if (tp_offer(m) && m->tp.nnew) snprintf(b, n, "%d NEW%s", m->tp.nnew, tp_queued(m) ? "  \xc2\xb7  on APPLY" : "");
        else if (tp_offer(m)) snprintf(b, n, "UPDATED%s", tp_queued(m) ? "  \xc2\xb7  on APPLY" : "");
        else snprintf(b, n, "%s", m->online || m->tp.rev ? "UP TO DATE" : "OFFLINE");
    }
    else if (!strcmp(key, "set_cache_txt")) {
        int cp = cache_used_pct();
        char u[24] = "unknown";
        if (cp >= 0) snprintf(u, sizeof u, "%d%% used", cp);
        snprintf(b, n, "%s%s", u, m->clearcache ? "  \xc2\xb7  clears on APPLY" : cp >= 85 ? "  \xc2\xb7  FULL" : "");
    }
    else if (!strcmp(key, "hdr_web_txt") || !strcmp(key, "set_web_url")) {   /* the PLUGINS header and the SETTINGS web page row */
        char u[64];
        web_link(m, u, sizeof u);
        if (!u[0]) snprintf(b, n, " ");
        else if (key[0] == 'h') snprintf(b, n, "WEB PAGE  %s", u + 7);   /* the header: no "http://", browsers add it */
        else snprintf(b, n, "%s", u);   /* SETTINGS: the full address; the row text below says what it is for */
    }
    else if (!strcmp(key, "set_web_txt")) snprintf(b, n, "%s%s", m->web_pref ? "ON" : "OFF", m->web_pref != m->web_on ? "  \xc2\xb7  restart" : "");
    else if (!strcmp(key, "set_bgsrv_txt")) {
        if (app_installed()) snprintf(b, n, m->bg_on ? "run by the Plugin Manager app  \xc2\xb7  this plugin's is not needed" : "run by the Plugin Manager app");
        else if (!m->bg_avail) snprintf(b, n, "not in this build");
        else if (!m->bg_on) snprintf(b, n, "OFF");
        else snprintf(b, n, "ON%s", m->bg_run ? "  \xc2\xb7  running" : "  \xc2\xb7  starts at boot");
    }
    else if (!strcmp(key, "loc_pages")) snprintf(b, n, "%d", m->nlocs > 4);
    else if (!strcmp(key, "loc_page")) snprintf(b, n, "%d / %d", m->locpage + 1, m->nlocs ? (m->nlocs + 3) / 4 : 1);
    else if (!strcmp(key, "loc_foot")) {
        int unl = 0;
        for (int i = 0; i < m->nlocs; i++) unl += m->locs[i].cand;
        if (!m->dev->nloc && !unl) snprintf(b, n, "MPC lists no Synths folder");
        else if (unl) snprintf(b, n, "%d listed by MPC  \xc2\xb7  %d drive%s not listed", m->dev->nloc, unl, unl == 1 ? "" : "s");
        else snprintf(b, n, "%d Synths folder%s listed in MPC.settings", m->dev->nloc, m->dev->nloc == 1 ? "" : "s");
    }
    else if (!strcmp(key, "upd_badge")) snprintf(b, n, "%d", upd > 0);
    else if (!strcmp(key, "upd_count")) snprintf(b, n, "%d", upd);
    else if (!strcmp(key, "problem")) snprintf(b, n, "%d", m->dev->problem[0] != 0);
    else if (!strcmp(key, "problem_txt"))
        problem_words(m->dev, b, n);
    else if (!strcmp(key, "empty")) snprintf(b, n, "%d", d >= 0 ? 0 : !m->loaded ? (m->online || m->busy == J_REFRESH ? 0 : 1) : nv == 0 ? 2 : 0);
    else if (!strcmp(key, "empty_txt")) {
        int addins = 0;
        for (int i = 0; i < m->npkg; i++) addins += is_addin(&m->pkg[i]) && m->pkg[i].url[0];
        snprintf(b, n, "%s", !m->online ? "Offline, and no zips in local-plugins yet"
                             : m->tab == 2 ? "Everything is up to date" : m->srcf == 2 && m->tab == 0 ? "No closed-source plugins to install here"
                             : m->tab == 1 ? "No catalog plugins installed yet"
                             : m->kindf == 3 && !addins ? "No addins in the catalog yet" : "Everything here is already installed");
    }
    else if (!strcmp(key, "nav_prev")) snprintf(b, n, "%d", d < 0 && m->page > 0);
    else if (!strcmp(key, "nav_next")) snprintf(b, n, "%d", d < 0 && m->page + 1 < pages);
    else if (!strcmp(key, "page_txt")) snprintf(b, n, "%d / %d", m->page + 1, pages);
    else if (!strcmp(key, "summary") && m->q[0])
        snprintf(b, n, "%d match%s for \xe2\x80\x9c%s\xe2\x80\x9d  \xc2\xb7  %d update%s available", nv, nv == 1 ? "" : "es", m->q, upd, upd == 1 ? "" : "s");
    else if (!strcmp(key, "summary") && m->tag[0])
        snprintf(b, n, "%d %s%s tagged \xe2\x80\x9c%s\xe2\x80\x9d  \xc2\xb7  %d update%s available", nv, m->kindf == 3 ? "addin" : "plugin",
                 nv == 1 ? "" : "s", m->tag, upd, upd == 1 ? "" : "s");
    else if (!strcmp(key, "summary"))
        snprintf(b, n, "%d %s%s %s  \xc2\xb7  %d update%s available", nv, m->kindf == 3 ? "addin" : "plugin", nv == 1 ? "" : "s",
                 m->tab == 1 ? "installed" : m->tab == 2 ? "to update" : "available", upd, upd == 1 ? "" : "s");
    else if (!strcmp(key, "status")) {
        if (m->sticky) snprintf(b, n, "%s", m->status);
        else if (m->tag[0] && !q) snprintf(b, n, "Tap the tag at the top to see everything again.");
        else if (m->q[0] && !q) snprintf(b, n, "Tap \xc3\x97 on the search at the top to see everything again.");
        else queue_text(m, b, n);
    }
    else if (!strcmp(key, "status_kind")) snprintf(b, n, "%d", m->sticky ? m->status_kind : OK);
    else if (!strcmp(key, "busy")) snprintf(b, n, "%d", m->downloading);
    else if (!strcmp(key, "progress"))   /* bar steps 1..20 while downloading, 0 (no bar) otherwise */
        snprintf(b, n, "%d", m->downloading ? 1 + (int)(m->progress * 19 + 0.5) : 0);
    else if (!strcmp(key, "upd_all")) snprintf(b, n, "%d", upd > 0 && !busy);
    else if (!strcmp(key, "apply_state"))   /* 0 off, 1 apply, 2 preparing, 3 ready (restart), 4 retry */
        snprintf(b, n, "%d", busy ? 2 : m->ready ? 3 : m->failed && q && can_apply(m) ? 4 : can_apply(m) ? 1 : 0);
    else if (!strncmp(key, "card", 4) && key[4] >= '1' && key[4] <= '0' + m->rows) {   /* card<r>_1: the name, and its selection */
        int k = m->page * m->rows + key[4] - '1', i = k < nv && d < 0 ? idx[k] : -1;
        if (strstr(key, "_on")) snprintf(b, n, "%d", i >= 0 && i == m->sel);
        else snprintf(b, n, "%s", i >= 0 ? m->pkg[i].name : " ");
    } else if (key[0] == 'r' && key[1] >= '1' && key[1] <= '0' + m->rows && key[2] == '_') {
        int k = m->page * m->rows + key[1] - '1';
        card_field(m, k < nv && d < 0 ? idx[k] : -1, key + 3, b, n);
    } else if (!strcmp(key, "view")) snprintf(b, n, "%d", d >= 0);
    else if (!strcmp(key, "confirm")) snprintf(b, n, "%d", m->confirm && m->ready && !busy);
    else if (!strcmp(key, "theme_can")) snprintf(b, n, "%d", m->theme_can);
    else if (!strcmp(key, "theme")) snprintf(b, n, "%d", m->theme);
    else if (!strcmp(key, "theme_txt")) snprintf(b, n, "%s%s", m->theme ? "LIGHT" : "DARK", theme_dirty(m) ? "  after restart" : "");
    else if (!strcmp(key, "confirm_pick")) snprintf(b, n, "%d", m->confirm && m->ready && !busy && ntargets(m) > 1 && installs_queued(m));
    else if (!strcmp(key, "confirm_dest")) {
        if (!installs_queued(m)) snprintf(b, n, " ");   /* only a register, a move or a theme: nothing is installed */
        else if (ntargets(m) > 1) snprintf(b, n, "Install to: %s  (%d of %d)", dest(m), m->tsel % ntargets(m) + 1, ntargets(m));
        else snprintf(b, n, "Install to: %s", dest(m));
    }
    else if (!strcmp(key, "confirm_txt1") || !strcmp(key, "confirm_txt2")) {
        char c[1024];
        changes_text(m, c, sizeof c);
        wrap_line(c, key[11] - '1', 2, 58, b, n);
    }
    else if (!strcmp(key, "hdr")) snprintf(b, n, "%d", m->tag[0] ? 2 : m->q[0] ? 3 : m->dev->problem[0] ? 1 : 0);   /* search, problem, tag, query */
    else if (!strcmp(key, "kb")) snprintf(b, n, "%d", m->kb);
    else if (!strcmp(key, "q_txt")) snprintf(b, n, "%s|", m->q);
    else if (!strcmp(key, "q_chip")) snprintf(b, n, "%s", m->q[0] ? m->q : " ");
    else if (!strcmp(key, "kb_count")) {
        if (!m->kb) snprintf(b, n, " ");
        else if (!m->q[0]) snprintf(b, n, "Type part of a name, author or tag");
        else snprintf(b, n, "%d match%s in name, author and tags%s", nv, nv == 1 ? "" : "es", nv > 2 ? "  \xc2\xb7  DONE shows them all" : "");
    }
    else if (!strncmp(key, "sr", 2) && (key[2] == '1' || key[2] == '2') && key[3] == '_') {   /* the keyboard's match rows */
        int k = key[2] - '1', i = m->kb && m->q[0] && k < nv ? idx[k] : -1;
        const char *f = key + 4;
        if (!strcmp(f, "vis")) snprintf(b, n, "%d", i >= 0);
        else if (!strcmp(f, "state")) snprintf(b, n, "%d", i >= 0 ? pkg_state(m, i) : 0);
        else if (i < 0) snprintf(b, n, !strcmp(f, "act") || !strcmp(f, "open") ? "0" : " ");
        else if (!strcmp(f, "init")) initials(m->pkg[i].name, b);
        else if (!strcmp(f, "name")) snprintf(b, n, "%s", m->pkg[i].name);
        else if (!strcmp(f, "meta")) {
            const pkg_t *p = &m->pkg[i];
            char st[32], tg[96];
            spaced(p->style, st, sizeof st);
            spaced(p->tags, tg, sizeof tg);
            snprintf(b, n, "%s%s%s%s%s%s", p->closed ? "Closed source  \xc2\xb7  " : "", p->author, st[0] ? "  \xc2\xb7  " : "", st, tg[0] ? "  \xc2\xb7  " : "", tg);
        } else snprintf(b, n, "0");
    }
    else if (!strcmp(key, "tag_txt")) snprintf(b, n, "#%s", m->tag);
    else if (!strcmp(key, "d_shot")) snprintf(b, n, "%d", d >= 0 ? 1 + shot(m->pkg[d].id) : 0);   /* 0 hidden, 1 none */
    else if (key[0] == 'd' && key[1] == '_' && d < 0)   /* no detail view: option params at 0 (hidden), text blank */
        snprintf(b, n, !strcmp(key, "d_state") || !strcmp(key, "d_inst") || !strcmp(key, "d_cpuk") || !strcmp(key, "d_testk") ||
                       !strcmp(key, "d_wnk") || !strcmp(key, "d_src") || (!strncmp(key, "d_tag", 5) && key[5] != 't') || !strcmp(key, "d_more") ? "0" : " ");
    else if (!strcmp(key, "d_name")) snprintf(b, n, "%s", m->pkg[d].name);
    else if (!strcmp(key, "d_init") || !strcmp(key, "d_inst")) card_field(m, d, key + 2, b, n);
    else if (!strcmp(key, "d_state")) snprintf(b, n, "%d", card_state(m, d));
    else if (!strcmp(key, "d_by")) {
        const pkg_t *p = &m->pkg[d];
        char st[32];
        spaced(p->style, st, sizeof st);
        snprintf(b, n, "by %s  \xc2\xb7  %s%s%s", p->author, is_addin(p) ? "Addin" : !strcmp(p->kind, "effect") ? "Effect" : "Instrument",
                 st[0] ? "  \xc2\xb7  " : "", st);
    }
    else if (!strcmp(key, "d_f_version")) snprintf(b, n, "%s", m->pkg[d].latest);
    else if (!strcmp(key, "d_f_channel")) snprintf(b, n, "%s", !strcmp(m->pkg[d].channel, "beta") ? "Beta" : "Stable");
    else if (!strcmp(key, "d_f_size")) {
        const pkg_t *p = &m->pkg[d];
        if (p->size >= 1000000) snprintf(b, n, "%.1f MB", p->size / 1e6);
        else snprintf(b, n, "%lld KB", p->size / 1000);
    } else if (!strcmp(key, "d_f_released")) {   /* "2026-10-04" -> "4 Oct 2026" */
        static const char *mon[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
        int y, mo, dd;
        if (sscanf(m->pkg[d].date, "%d-%d-%d", &y, &mo, &dd) == 3 && mo >= 1 && mo <= 12) snprintf(b, n, "%d %s %d", dd, mon[mo - 1], y);
        else snprintf(b, n, "\xe2\x80\x94");
    } else if (!strcmp(key, "d_f_downloads")) snprintf(b, n, "%d", m->pkg[d].downloads);
    else if (!strcmp(key, "d_cpuk")) {   /* 0 hidden, 1 pass, 2 warn, 3 fail, 4 no bench */
        const char *c = m->pkg[d].cpu;
        snprintf(b, n, "%d", !strcmp(c, "PASS") ? 1 : !strcmp(c, "WARN") ? 2 : !strcmp(c, "FAIL") ? 3 : 4);
    } else if (!strcmp(key, "d_f_cpu")) {
        const pkg_t *p = &m->pkg[d];
        if (p->cpu[0]) snprintf(b, n, "%s%s%s", p->cpu_pct, p->cpu_pct[0] ? "  \xc2\xb7  " : "", p->cpu);
        else snprintf(b, n, "no bench");
    } else if (!strcmp(key, "d_testk")) snprintf(b, n, "%d", m->pkg[d].tested[0] ? 1 : 2);   /* 0 hidden, 1 yes, 2 not yet */
    else if (!strcmp(key, "d_f_tested")) {
        const char *t = m->pkg[d].tested;
        snprintf(b, n, "%s", !t[0] ? "not yet" : !strncmp(t, "Akai ", 5) ? t + 5 : t);
    } else if (!strcmp(key, "d_src")) snprintf(b, n, "%d", m->pkg[d].closed);
    else if (!strncmp(key, "d_sum", 5) && key[5] >= '1' && key[5] <= '4') {
        if (m->pkg[d].closed) snprintf(b, n, " ");
        else wrap_line(m->pkg[d].summary, key[5] - '1', 4, 100, b, n);
    } else if (!strncmp(key, "d_csum", 6) && key[6] >= '1' && key[6] <= '2') {   /* closed: two lines of summary, under the two about its source */
        if (!m->pkg[d].closed) snprintf(b, n, " ");
        else wrap_line(m->pkg[d].summary, key[6] - '1', 2, 100, b, n);
    } else if (!strcmp(key, "d_closed1"))
        snprintf(b, n, "%s", m->pkg[d].closed ? "CLOSED SOURCE  \xc2\xb7  The code is private: nobody outside the developer can read or rebuild it." : " ");
    else if (!strcmp(key, "d_closed2")) {
        const pkg_t *p = &m->pkg[d];
        if (!p->closed || !p->flagged) snprintf(b, n, " ");
        else if (p->flags[0]) snprintf(b, n, "It asks the system for: %s", p->flags);
        else snprintf(b, n, "Found in it: no network use, running programs or system changes");
    }
    else if (!strcmp(key, "d_wnk")) snprintf(b, n, "%d", m->pkg[d].wn_kind);   /* 0 hidden, 1 notes, 2 fallback */
    else if (!strcmp(key, "d_wn_head")) snprintf(b, n, "WHAT'S NEW IN %s", m->pkg[d].latest);
    else if (!strcmp(key, "d_tags_head")) snprintf(b, n, "%s", m->pkg[d].alltags[0] ? "TAGS  \xc2\xb7  TAP ONE TO FIND SIMILAR PLUGINS" : " ");
    else if (!strncmp(key, "d_wn", 4) && key[4] >= '1' && key[4] <= '3')
        wrap_line(m->pkg[d].whatsnew, key[4] - '1', 3, 108, b, n);
    else if (!strncmp(key, "d_tag", 5)) {   /* d_tag<k>: the button, d_tag<k>v: shown, d_tagt<k>: its text */
        char t[40];
        int k = key[5] == 't' ? key[6] - '1' : key[5] - '1', has = k >= 0 && k < 8 && nth_tag(&m->pkg[d], k, t, sizeof t);
        if (key[5] == 't') snprintf(b, n, "#%s", has ? t : "");
        else snprintf(b, n, "%d", key[6] == 'v' && has);
    }
    else if (!strcmp(key, "refresh") || !strcmp(key, "page_prev") || !strcmp(key, "page_next") ||
               !strcmp(key, "update_all") || !strcmp(key, "apply") || !strcmp(key, "noop") || !strcmp(key, "d_back") ||
               !strcmp(key, "d_act") || !strcmp(key, "d_more") || !strcmp(key, "d_reinstall") || !strcmp(key, "d_remove") ||
               !strcmp(key, "tag_clear") || !strcmp(key, "confirm_cancel") || !strcmp(key, "confirm_go") || !strcmp(key, "target_next") || !strcmp(key, "theme_btn") ||
               !strcmp(key, "az_btn") || !strncmp(key, "az_pick", 7) || !strcmp(key, "cwarn_cancel") || !strcmp(key, "cwarn_go") ||
               !strcmp(key, "src_btn") || (!strncmp(key, "src_pick", 8) && key[8]) ||
               !strcmp(key, "menu_close") || !strcmp(key, "kind_btn") || !strcmp(key, "sort_btn") ||
               !strcmp(key, "search_btn") || !strcmp(key, "q_clear") || !strncmp(key, "k_", 2) ||
               ((!strncmp(key, "kind_pick", 9) || !strncmp(key, "sort_pick", 9)) && key[9])) snprintf(b, n, "0");
    else ok = 0;
    pthread_mutex_unlock(&m->mu);
    return ok;
}

static void mgr_midi(void *inst, const uint8_t *msg, int len) { (void)inst, (void)msg, (void)len; }
static void mgr_render(void *inst, int16_t *out, int frames) { (void)inst; memset(out, 0, sizeof(int16_t) * 2 * frames); }

static const mpc_engine_t ENGINE = {mgr_create, mgr_destroy, mgr_midi, mgr_set_param, mgr_get_param, mgr_render, NULL};
__attribute__((visibility("default"))) const mpc_engine_t *mpc_engine(void) { return &ENGINE; }
