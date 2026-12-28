// What the window toolkit leaves out on Linux, as mac/bloodify.m is for macOS: MPRIS for the media keys and whatever shows
// what plays, one Bloodify at a time, choosing folders, the clipboard's key. The bus (sd-bus) has a thread of its own; the rest
// is called on the window's thread but bl_wake, bl_visible, bl_browse, bl_step and the textures.
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <malloc.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <systemd/sd-bus.h>
#include <time.h>
#include <unistd.h>

#define VERSION "0.2.2"
#define APP "com.awesamarth.bloodify" // the name on the bus, the Mac app's
#define ENTRY "bloodify"              // of the .desktop file, which is also the window's app id

extern char **environ;
uint64_t blood_ui_post_event(uint64_t host, uint64_t kind, uint64_t mods, int64_t a, int64_t b);
uint64_t blood_ui_toggle_fullscreen(uint64_t host);
uint64_t blood_ui_clipboard_read(uint64_t host, uint8_t *out, uint64_t cap);
uint64_t blood_ui_clipboard_write(uint64_t host, const uint8_t *text, uint64_t len);
// linux/ui.patch
uint64_t blood_linux_move(uint64_t host, uint64_t what);
uint64_t blood_linux_shown(uint64_t host);
uint64_t blood_linux_focused(uint64_t host);
uint64_t blood_linux_hide_pointer(uint64_t host);
void blood_linux_on_side_button(void (*f)(uint32_t forward));
// visuals/linux/stage.c; a program without visuals has none.
__attribute__((weak)) int32_t vs_textures(uint64_t w, uint64_t h, uint64_t *out, uint64_t n);
__attribute__((weak)) void vs_texture_free(uint64_t t);

static _Atomic uint64_t g_host = 0;
static _Atomic bool g_pending = false;
static _Atomic bool g_visible = true;

static double now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}
static char *text(const uint8_t *s, uint64_t n) {
    char *t = malloc(n + 1);
    if (!t) abort();
    memcpy(t, s, n);
    t[n] = 0;
    return t;
}
// The bus takes nothing but whole UTF-8 and ends whoever sends something else.
static char *clean(const uint8_t *s, uint64_t n) {
    char *t = text(s, n);
    for (unsigned char *p = (unsigned char *)t; p < (unsigned char *)t + n;) {
        int more = *p < 0x80 ? 0 : *p >= 0xC2 && *p < 0xE0 ? 1 : *p >= 0xE0 && *p < 0xF0 ? 2 : *p >= 0xF0 && *p < 0xF5 ? 3 : -1;
        bool ok = more >= 0 && *p != 0;
        for (int i = 1; ok && i <= more; i++) ok = (p[i] & 0xC0) == 0x80;
        if (ok && ((p[0] == 0xE0 && p[1] < 0xA0) || (p[0] == 0xED && p[1] > 0x9F) || (p[0] == 0xF0 && p[1] < 0x90) || (p[0] == 0xF4 && p[1] > 0x8F))) ok = false;
        if (!ok) *p++ = '?';
        else p += more + 1;
    }
    return t;
}

// ---- waking the window

static void (*_Atomic g_hook)(void) = NULL;
void bl_hook(void (*f)(void)) { atomic_store(&g_hook, f); }

// One wake at a time is enough: the window looks at everything when it comes round.
void bl_wake(void) {
    void (*f)(void) = atomic_load(&g_hook);
    if (f) f();
    uint64_t h = atomic_load(&g_host);
    if (h && !atomic_exchange(&g_pending, true)) blood_ui_post_event(h, 0x5001, 0, 0, 0);
}
void bl_host(uint64_t host) { atomic_store(&g_host, host); }
// For tests with a window that lies where nobody sees it: it counts as seen while it is open.
int32_t bl_testing = 0;
int32_t bl_visible(void) { return atomic_load(&g_visible) || bl_testing == 1; }

// ---- what the media keys, the mouse and the folder window say, for the window to fetch

typedef struct { int32_t what; double value; } Said;
static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER; // everything the bus's thread and others share
static Said g_said[64];
static uint32_t g_head, g_tail;
static char *g_paths[256];
static uint32_t g_path_n;

static void say(int32_t what, double value) {
    pthread_mutex_lock(&g_mu);
    if (g_tail - g_head < 64) g_said[g_tail++ % 64] = (Said){what, value};
    pthread_mutex_unlock(&g_mu);
    bl_wake();
}
int32_t bl_next(double *value) {
    pthread_mutex_lock(&g_mu);
    Said s = {0, 0};
    if (g_head != g_tail) s = g_said[g_head++ % 64];
    pthread_mutex_unlock(&g_mu);
    if (s.what) *value = s.value;
    return s.what;
}
uint64_t bl_path(uint8_t *out, uint64_t room) {
    pthread_mutex_lock(&g_mu);
    char *p = g_path_n ? g_paths[0] : NULL;
    if (p) memmove(g_paths, g_paths + 1, --g_path_n * sizeof *g_paths);
    pthread_mutex_unlock(&g_mu);
    if (!p) return 0;
    uint64_t n = strlen(p);
    if (n > room) n = 0;
    memcpy(out, p, n);
    free(p);
    return n;
}

// ---- other programs

static void *wait_for(void *p) {
    int st;
    while (waitpid((pid_t)(intptr_t)p, &st, 0) < 0 && errno == EINTR) {}
    return NULL;
}
// Starts a program on its own, which outlives us, and doesn't wait.
static bool start(char *const args[], bool quiet) {
    posix_spawn_file_actions_t f;
    posix_spawnattr_t a;
    posix_spawn_file_actions_init(&f);
    posix_spawnattr_init(&a);
    posix_spawn_file_actions_addopen(&f, 0, "/dev/null", O_RDONLY, 0);
    if (quiet) posix_spawn_file_actions_addopen(&f, 1, "/dev/null", O_WRONLY, 0), posix_spawn_file_actions_adddup2(&f, 1, 2);
    posix_spawn_file_actions_addclosefrom_np(&f, 3);
    sigset_t none;
    sigemptyset(&none);
    posix_spawnattr_setsigmask(&a, &none);
    posix_spawnattr_setflags(&a, POSIX_SPAWN_SETSID | POSIX_SPAWN_SETSIGMASK);
    pid_t pid;
    bool ok = posix_spawnp(&pid, args[0], &f, &a, args, environ) == 0;
    posix_spawn_file_actions_destroy(&f);
    posix_spawnattr_destroy(&a);
    pthread_t t;
    if (ok && pthread_create(&t, NULL, wait_for, (void *)(intptr_t)pid) == 0) pthread_detach(t);
    return ok;
}
static void open_it(char *what) { start((char *[]){"xdg-open", what, NULL}, true); }

void bl_browse(const uint8_t *s, uint64_t n) {
    if (n < 9 || strncasecmp((const char *)s, "https://", 8) != 0) return;
    char *u = text(s, n);
    bool ok = true;
    for (const char *p = u; *p; p++) if ((unsigned char)*p <= ' ' || *p == 0x7f) ok = false;
    if (ok && strlen(u) == n) open_it(u);
    free(u);
}

// ---- the bus. What is asked of its thread is a bit in `g_jobs`; it looks when `g_ring` says so.

enum { NEWS = 1, JUMPED = 2, FOLDER = 4, REVEAL = 8, STOP = 16 };
static sd_bus *g_bus;
static int g_ring = -1;
static uint32_t g_jobs;
static char *g_reveal;
static _Atomic bool g_still = false;
static pthread_t g_thread;
static bool g_runs;

// What plays, under `g_mu`.
static struct { char *name, *by, *album, *art; double length, at, since; int32_t state; uint64_t nth; } g_song;

static void ask(uint32_t job) { // with `g_mu` held
    g_jobs |= job;
    if (g_ring >= 0) (void)!write(g_ring, &(uint64_t){1}, 8);
}
static double place(void) { // with `g_mu` held
    double at = g_song.at + (g_song.state == 1 ? now() - g_song.since : 0);
    return at < 0 ? 0 : g_song.length > 0 && at > g_song.length ? g_song.length : at;
}

#define ROOT "/org/mpris/MediaPlayer2"
#define PLAYER "org.mpris.MediaPlayer2.Player"

static int on_command(sd_bus_message *m, void *what, sd_bus_error *e) {
    (void)e;
    say((int32_t)(intptr_t)what, 0);
    return sd_bus_reply_method_return(m, NULL);
}
static int m_toggle(sd_bus_message *m, void *u, sd_bus_error *e) { (void)u; return on_command(m, (void *)1, e); }
static int m_next(sd_bus_message *m, void *u, sd_bus_error *e) { (void)u; return on_command(m, (void *)2, e); }
static int m_previous(sd_bus_message *m, void *u, sd_bus_error *e) { (void)u; return on_command(m, (void *)3, e); }
static int m_play(sd_bus_message *m, void *u, sd_bus_error *e) { (void)u; return on_command(m, (void *)4, e); }
static int m_pause(sd_bus_message *m, void *u, sd_bus_error *e) { (void)u; return on_command(m, (void *)5, e); }
static int m_quit(sd_bus_message *m, void *u, sd_bus_error *e) { (void)u; return on_command(m, (void *)50, e); }
static int m_nothing(sd_bus_message *m, void *u, sd_bus_error *e) { (void)u, (void)e; return sd_bus_reply_method_return(m, NULL); }

// Wayland lets no window come forward by itself. Hyprland does it when asked; elsewhere the person has to go there.
static void raise_pid(int pid) {
    if (!getenv("HYPRLAND_INSTANCE_SIGNATURE")) return;
    char lua[80], old[40];
    snprintf(lua, sizeof lua, "hl.dsp.focus({window=\"pid:%d\"})", pid);
    snprintf(old, sizeof old, "pid:%d", pid);
    start((char *[]){"hyprctl", "dispatch", lua, NULL}, true);
    start((char *[]){"hyprctl", "dispatch", "focuswindow", old, NULL}, true); // before Hyprland spoke Lua
}
static int m_raise(sd_bus_message *m, void *u, sd_bus_error *e) {
    (void)u, (void)e;
    raise_pid(getpid());
    return sd_bus_reply_method_return(m, NULL);
}
static int m_seek(sd_bus_message *m, void *u, sd_bus_error *e) {
    (void)u, (void)e;
    int64_t by = 0;
    int r = sd_bus_message_read(m, "x", &by);
    if (r < 0) return r;
    pthread_mutex_lock(&g_mu);
    double to = place() + (double)by / 1e6, length = g_song.length;
    bool any = g_song.state != 0;
    pthread_mutex_unlock(&g_mu);
    if (any) {
        if (length > 0 && to >= length) say(2, 0);
        else say(6, to < 0 ? 0 : to);
    }
    return sd_bus_reply_method_return(m, NULL);
}
static void track(char out[64]) { // with `g_mu` held
    if (g_song.state) snprintf(out, 64, "/com/awesamarth/bloodify/song/%llu", (unsigned long long)g_song.nth);
    else snprintf(out, 64, "/org/mpris/MediaPlayer2/TrackList/NoTrack");
}
static int m_place(sd_bus_message *m, void *u, sd_bus_error *e) {
    (void)u, (void)e;
    const char *of;
    int64_t to = 0;
    int r = sd_bus_message_read(m, "ox", &of, &to);
    if (r < 0) return r;
    char is[64];
    pthread_mutex_lock(&g_mu);
    track(is);
    bool ok = g_song.state && !strcmp(is, of) && to >= 0 && (double)to / 1e6 <= g_song.length;
    pthread_mutex_unlock(&g_mu);
    if (ok) say(6, (double)to / 1e6);
    return sd_bus_reply_method_return(m, NULL);
}

#define GET(name) static int name(sd_bus *b, const char *p, const char *i, const char *k, sd_bus_message *m, void *u, sd_bus_error *e)
#define UNUSED (void)b, (void)p, (void)i, (void)k, (void)u, (void)e
GET(g_true) { UNUSED; return sd_bus_message_append(m, "b", 1); }
GET(g_false) { UNUSED; return sd_bus_message_append(m, "b", 0); }
GET(g_one) { UNUSED; return sd_bus_message_append(m, "d", 1.0); }
GET(g_name) { UNUSED; return sd_bus_message_append(m, "s", "Bloodify"); }
GET(g_entry) { UNUSED; return sd_bus_message_append(m, "s", ENTRY); }
GET(g_none) { UNUSED; return sd_bus_message_append(m, "as", 0); }
GET(g_any) {
    UNUSED;
    pthread_mutex_lock(&g_mu);
    int any = g_song.state != 0;
    pthread_mutex_unlock(&g_mu);
    return sd_bus_message_append(m, "b", any);
}
GET(g_status) {
    UNUSED;
    pthread_mutex_lock(&g_mu);
    int32_t s = g_song.state;
    pthread_mutex_unlock(&g_mu);
    return sd_bus_message_append(m, "s", s == 1 ? "Playing" : s == 2 ? "Paused" : "Stopped");
}
GET(g_position) {
    UNUSED;
    pthread_mutex_lock(&g_mu);
    double at = place();
    pthread_mutex_unlock(&g_mu);
    return sd_bus_message_append(m, "x", (int64_t)(at * 1e6));
}
GET(g_meta) {
    UNUSED;
    char is[64];
    pthread_mutex_lock(&g_mu);
    track(is);
    int r = sd_bus_message_open_container(m, 'a', "{sv}");
    if (r >= 0) r = sd_bus_message_append(m, "{sv}", "mpris:trackid", "o", is);
    if (g_song.state) {
        if (r >= 0 && g_song.length > 0) r = sd_bus_message_append(m, "{sv}", "mpris:length", "x", (int64_t)(g_song.length * 1e6));
        if (r >= 0) r = sd_bus_message_append(m, "{sv}", "xesam:title", "s", g_song.name);
        if (r >= 0) r = sd_bus_message_append(m, "{sv}", "xesam:artist", "as", 1, g_song.by);
        if (r >= 0) r = sd_bus_message_append(m, "{sv}", "xesam:album", "s", g_song.album);
        if (r >= 0 && g_song.art) r = sd_bus_message_append(m, "{sv}", "mpris:artUrl", "s", g_song.art);
    }
    pthread_mutex_unlock(&g_mu);
    return r < 0 ? r : sd_bus_message_close_container(m);
}

#define METHOD(n, in, f) SD_BUS_METHOD(n, in, "", f, SD_BUS_VTABLE_UNPRIVILEGED)
#define FIXED(n, t, f) SD_BUS_PROPERTY(n, t, f, 0, SD_BUS_VTABLE_PROPERTY_CONST)
#define TOLD(n, t, f) SD_BUS_PROPERTY(n, t, f, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE)
static const sd_bus_vtable about[] = {
    SD_BUS_VTABLE_START(0), METHOD("Raise", "", m_raise), METHOD("Quit", "", m_quit),
    FIXED("CanQuit", "b", g_true), FIXED("CanRaise", "b", g_true), FIXED("HasTrackList", "b", g_false),
    FIXED("Identity", "s", g_name), FIXED("DesktopEntry", "s", g_entry), FIXED("SupportedUriSchemes", "as", g_none), FIXED("SupportedMimeTypes", "as", g_none),
    SD_BUS_VTABLE_END,
};
static const sd_bus_vtable player[] = {
    SD_BUS_VTABLE_START(0),
    METHOD("PlayPause", "", m_toggle), METHOD("Next", "", m_next), METHOD("Previous", "", m_previous), METHOD("Play", "", m_play),
    METHOD("Pause", "", m_pause), METHOD("Stop", "", m_pause), METHOD("Seek", "x", m_seek), METHOD("SetPosition", "ox", m_place), METHOD("OpenUri", "s", m_nothing),
    SD_BUS_SIGNAL("Seeked", "x", 0),
    TOLD("PlaybackStatus", "s", g_status), TOLD("Metadata", "a{sv}", g_meta), SD_BUS_PROPERTY("Position", "x", g_position, 0, 0),
    TOLD("CanPlay", "b", g_any), TOLD("CanPause", "b", g_any), TOLD("CanSeek", "b", g_any), FIXED("CanGoNext", "b", g_true), FIXED("CanGoPrevious", "b", g_true), FIXED("CanControl", "b", g_true),
    FIXED("Rate", "d", g_one), FIXED("MinimumRate", "d", g_one), FIXED("MaximumRate", "d", g_one), FIXED("Volume", "d", g_one),
    SD_BUS_VTABLE_END,
};

// Folders: the desktop's own window for choosing, through its portal.
#define PORTAL "org.freedesktop.portal.Desktop", "/org/freedesktop/portal/desktop"
static sd_bus_slot *g_answer;

static int hex(char c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1; }
static char *path_of(const char *uri) {
    if (strncmp(uri, "file://", 7) != 0) return NULL;
    const char *p = strchr(uri + 7, '/');
    if (!p) return NULL;
    char *out = malloc(strlen(p) + 1), *o = out;
    if (!out) abort();
    for (; *p; p++) {
        if (*p == '%' && hex(p[1]) >= 0 && hex(p[2]) >= 0 && (p[1] != '0' || p[2] != '0')) *o++ = (char)(hex(p[1]) * 16 + hex(p[2])), p += 2;
        else *o++ = *p;
    }
    while (o > out + 1 && o[-1] == '/') o--;
    *o = 0;
    return out;
}
static int on_folders(sd_bus_message *m, void *u, sd_bus_error *e) {
    (void)u, (void)e;
    g_answer = sd_bus_slot_unref(g_answer);
    uint32_t how;
    int r = sd_bus_message_read(m, "u", &how);
    if (r < 0 || how != 0 || sd_bus_message_enter_container(m, 'a', "{sv}") < 0) return 0;
    while (sd_bus_message_enter_container(m, 'e', "sv") > 0) {
        const char *k;
        if (sd_bus_message_read(m, "s", &k) < 0) return 0;
        if (!strcmp(k, "uris")) {
            char **uris = NULL;
            if (sd_bus_message_enter_container(m, 'v', "as") < 0 || sd_bus_message_read_strv(m, &uris) < 0) return 0;
            sd_bus_message_exit_container(m);
            for (char **x = uris; x && *x; x++) {
                char *p = path_of(*x);
                pthread_mutex_lock(&g_mu);
                bool took = p && g_path_n < 256;
                if (took) g_paths[g_path_n++] = p;
                pthread_mutex_unlock(&g_mu);
                if (took) say(40, 0);
                else free(p);
                free(*x);
            }
            free(uris);
        } else if (sd_bus_message_skip(m, "v") < 0) return 0;
        sd_bus_message_exit_container(m);
    }
    return 0;
}
static int on_asked(sd_bus_message *m, void *u, sd_bus_error *e) {
    (void)u, (void)e;
    if (sd_bus_message_is_method_error(m, NULL)) {
        g_answer = sd_bus_slot_unref(g_answer);
        fprintf(stderr, "bloodify: no window to choose folders in: %s\n", sd_bus_message_get_error(m)->message);
        start((char *[]){"notify-send", "-a", "Bloodify", "No window to choose folders in", "It needs an XDG desktop portal with a file chooser, such as xdg-desktop-portal-gtk.", NULL}, true);
    }
    return 0;
}
static void choose_folders(void) {
    static uint32_t nth;
    const char *me = NULL;
    if (g_answer || sd_bus_get_unique_name(g_bus, &me) < 0) return;
    char token[32], who[128], at[256];
    snprintf(token, sizeof token, "bloodify%u", ++nth);
    snprintf(who, sizeof who, "%s", me + 1);
    for (char *p = who; *p; p++) if (*p == '.') *p = '_';
    snprintf(at, sizeof at, "/org/freedesktop/portal/desktop/request/%s/%s", who, token);
    if (sd_bus_match_signal(g_bus, &g_answer, NULL, at, "org.freedesktop.portal.Request", "Response", on_folders, NULL) < 0) return;
    int r = sd_bus_call_method_async(g_bus, NULL, PORTAL, "org.freedesktop.portal.FileChooser", "OpenFile", on_asked, NULL, "ssa{sv}", "", "Choose folders with songs", 4,
                                     "handle_token", "s", token, "directory", "b", 1, "multiple", "b", 1, "accept_label", "s", "Add");
    if (r < 0) g_answer = sd_bus_slot_unref(g_answer);
}

// A file in the file manager, chosen; where none can do that, the folder it is in.
static int on_revealed(sd_bus_message *m, void *path, sd_bus_error *e) {
    (void)e;
    char *slash = strrchr(path, '/');
    if (sd_bus_message_is_method_error(m, NULL) && slash) {
        slash[slash == path] = 0;
        open_it(path);
    }
    free(path);
    return 0;
}
static void reveal(char *path) {
    struct stat st;
    if (stat(path, &st) == 0 && S_ISDIR(st.st_mode)) {
        open_it(path);
        free(path);
        return;
    }
    char *uri = malloc(strlen(path) * 3 + 8), *o = uri;
    if (!uri) abort();
    o += sprintf(o, "file://");
    for (const unsigned char *p = (const unsigned char *)path; *p; p++) {
        if ((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || (*p >= '0' && *p <= '9') || strchr("/-_.~", *p)) *o++ = (char)*p;
        else o += sprintf(o, "%%%02X", *p);
    }
    *o = 0;
    if (sd_bus_call_method_async(g_bus, NULL, "org.freedesktop.FileManager1", "/org/freedesktop/FileManager1", "org.freedesktop.FileManager1", "ShowItems", on_revealed, path, "ass", 1, uri, "") < 0) free(path);
    free(uri);
}

// The person wants less to move: the desktop's animations are off.
static int on_setting(sd_bus_message *m, void *u, sd_bus_error *e) {
    (void)u, (void)e;
    const char *space, *key;
    int on = 1;
    if (sd_bus_message_read(m, "ss", &space, &key) < 0 || strcmp(space, "org.gnome.desktop.interface") || strcmp(key, "enable-animations")) return 0;
    if (sd_bus_message_read(m, "v", "b", &on) >= 0) atomic_store(&g_still, !on);
    return 0;
}
static int on_first_setting(sd_bus_message *m, void *u, sd_bus_error *e) {
    (void)u, (void)e;
    int on = 1;
    if (!sd_bus_message_is_method_error(m, NULL) && sd_bus_message_read(m, "v", "b", &on) >= 0) atomic_store(&g_still, !on);
    return 0;
}

static void *serve(void *none) {
    (void)none;
    sd_bus_add_object_vtable(g_bus, NULL, ROOT, "org.mpris.MediaPlayer2", about, NULL);
    sd_bus_add_object_vtable(g_bus, NULL, ROOT, PLAYER, player, NULL);
    // A second one, when the first is no app of its own: MPRIS wants such names.
    if (sd_bus_request_name(g_bus, "org.mpris.MediaPlayer2.bloodify", 0) < 0) {
        char name[80];
        snprintf(name, sizeof name, "org.mpris.MediaPlayer2.bloodify.instance%d", getpid());
        sd_bus_request_name(g_bus, name, 0);
    }
    sd_bus_match_signal_async(g_bus, NULL, "org.freedesktop.portal.Desktop", "/org/freedesktop/portal/desktop", "org.freedesktop.portal.Settings", "SettingChanged", on_setting, NULL, NULL);
    sd_bus_call_method_async(g_bus, NULL, PORTAL, "org.freedesktop.portal.Settings", "ReadOne", on_first_setting, NULL, "ss", "org.gnome.desktop.interface", "enable-animations");
    for (;;) {
        int r;
        while ((r = sd_bus_process(g_bus, NULL)) > 0) {}
        if (r < 0) break; // the bus is gone, and with it the media keys
        pthread_mutex_lock(&g_mu);
        uint32_t jobs = g_jobs;
        g_jobs = 0;
        char *show = g_reveal;
        g_reveal = NULL;
        int64_t at = (int64_t)(place() * 1e6);
        pthread_mutex_unlock(&g_mu);
        if (jobs & STOP) break;
        if (jobs & NEWS) sd_bus_emit_properties_changed(g_bus, ROOT, PLAYER, "PlaybackStatus", "Metadata", "CanPlay", "CanPause", "CanSeek", NULL);
        if (jobs & JUMPED) sd_bus_emit_signal(g_bus, ROOT, PLAYER, "Seeked", "x", at);
        if (jobs & FOLDER) choose_folders();
        if (show) reveal(show);
        uint64_t until = UINT64_MAX;
        sd_bus_get_timeout(g_bus, &until);
        int ev = sd_bus_get_events(g_bus);
        struct pollfd p[2] = {{sd_bus_get_fd(g_bus), (short)(ev < 0 ? POLLIN : ev), 0}, {g_ring, POLLIN, 0}};
        int ms = -1;
        if (until != UINT64_MAX) {
            double left = (double)until / 1e6 - now();
            ms = left <= 0 ? 0 : left > 1e6 ? 1000000 : (int)(left * 1000) + 1;
        }
        poll(p, 2, ms);
        uint64_t rung;
        if (p[1].revents) (void)!read(g_ring, &rung, 8);
    }
    sd_bus_flush_close_unref(g_bus);
    return NULL;
}

// One Bloodify at a time: whoever has its name on the bus is the one. 0 when that is another, which is brought to the front.
int32_t bl_alone(void) {
    if (!g_bus && sd_bus_open_user(&g_bus) < 0) return 1;
    int r = sd_bus_request_name(g_bus, APP, 0);
    if (r != -EEXIST) return 1;
    sd_bus_creds *who = NULL;
    pid_t pid = 0;
    if (sd_bus_get_name_creds(g_bus, APP, SD_BUS_CREDS_PID, &who) >= 0) sd_bus_creds_get_pid(who, &pid);
    sd_bus_creds_unref(who);
    fprintf(stderr, "Bloodify is running already.\n");
    if (pid > 0) raise_pid(pid);
    return 0;
}

// ---- what plays

void bl_media(void) {
    if (g_runs || (!g_bus && sd_bus_open_user(&g_bus) < 0)) return;
    g_ring = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    g_runs = pthread_create(&g_thread, NULL, serve, NULL) == 0;
}
// On a Mac there is a second Bloodify, inside Pi Roam. Here there is none.
void bl_playing(void) {}
void bl_hear_others(void (*f)(void)) { (void)f; }

static void forget_art(void) { // with `g_mu` held
    if (g_song.art) unlink(g_song.art + 7);
    free(g_song.art);
    g_song.art = NULL;
}
void bl_now(const uint8_t *name, uint64_t nn, const uint8_t *by, uint64_t bn, const uint8_t *album, uint64_t an, double length, double at, int32_t state) {
    char *n = clean(name, nn), *b = clean(by, bn), *a = clean(album, an);
    pthread_mutex_lock(&g_mu);
    bool other = !g_song.name || strcmp(n, g_song.name) || strcmp(b, g_song.by) || strcmp(a, g_song.album) || length != g_song.length;
    bool jumped = !other && g_song.state && state && (at - place() > 0.5 || place() - at > 0.5);
    if (other) g_song.nth++;
    if (!state || (g_song.album && strcmp(a, g_song.album))) forget_art(); // the next one is on its way
    free(g_song.name), free(g_song.by), free(g_song.album);
    g_song.name = n, g_song.by = b, g_song.album = a;
    g_song.length = length, g_song.at = at, g_song.since = now(), g_song.state = state;
    ask(NEWS | (jumped ? JUMPED : 0));
    pthread_mutex_unlock(&g_mu);
}

// A PNG without compression: it is read once or twice, from memory.
static uint32_t g_crc[256];
static uint32_t crc(uint32_t c, const uint8_t *p, size_t n) {
    while (n--) c = g_crc[(c ^ *p++) & 255] ^ c >> 8;
    return c;
}
static void be32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)(v >> 24), p[1] = (uint8_t)(v >> 16), p[2] = (uint8_t)(v >> 8), p[3] = (uint8_t)v; }
static void chunk(FILE *f, const char *kind, const uint8_t *p, size_t n) {
    uint8_t b[4];
    be32(b, (uint32_t)n);
    fwrite(b, 1, 4, f), fwrite(kind, 1, 4, f), fwrite(p, 1, n, f);
    be32(b, ~crc(crc(~0u, (const uint8_t *)kind, 4), p, n));
    fwrite(b, 1, 4, f);
}
static bool png(const char *path, const uint8_t *rgba, uint32_t side) {
    for (uint32_t i = 0; i < 256; i++) {
        uint32_t c = i;
        for (int k = 0; k < 8; k++) c = c & 1 ? 0xEDB88320u ^ c >> 1 : c >> 1;
        g_crc[i] = c;
    }
    size_t row = 1 + (size_t)side * 3, raw = row * side, room = 2 + side * (row + 5) + 4;
    uint8_t *z = malloc(room), *o = z;
    if (!z || row > 65535) { free(z); return false; }
    *o++ = 0x78, *o++ = 0x01;
    uint32_t a = 1, b = 0;
    for (uint32_t y = 0; y < side; y++) {
        *o++ = y + 1 == side, *o++ = (uint8_t)row, *o++ = (uint8_t)(row >> 8), *o++ = (uint8_t)~row, *o++ = (uint8_t)(~row >> 8);
        const uint8_t *from = o;
        *o++ = 0;
        for (uint32_t x = 0; x < side; x++, rgba += 4) memcpy(o, rgba, 3), o += 3;
        for (; from < o; from++) a = (a + *from) % 65521, b = (b + a) % 65521;
    }
    (void)raw;
    be32(o, b << 16 | a), o += 4;
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0600);
    FILE *f = fd < 0 ? NULL : fdopen(fd, "wb");
    if (!f) { free(z); if (fd >= 0) close(fd); return false; }
    uint8_t head[13] = {0};
    be32(head, side), be32(head + 4, side), head[8] = 8, head[9] = 2;
    fwrite("\x89PNG\r\n\x1a\n", 1, 8, f);
    chunk(f, "IHDR", head, 13), chunk(f, "IDAT", z, (size_t)(o - z)), chunk(f, "IEND", head, 0);
    free(z);
    bool ok = !ferror(f);
    return fclose(f) == 0 && ok;
}
void bl_art(const uint8_t *rgba, uint64_t n, uint32_t side) {
    static uint32_t nth;
    const char *run = getenv("XDG_RUNTIME_DIR");
    if (!side || n != (uint64_t)side * side * 4 || !run || run[0] != '/') return;
    char url[PATH_MAX];
    int k = snprintf(url, sizeof url, "file://%s/bloodify", run);
    if (k < 0 || k > PATH_MAX - 64) return;
    mkdir(url + 7, 0700);
    // A new name each time: whoever shows it keeps what they once read by its name.
    snprintf(url + k, sizeof url - (size_t)k, "/cover-%d-%u.png", getpid(), nth++);
    if (!png(url + 7, rgba, side)) return;
    pthread_mutex_lock(&g_mu);
    forget_art();
    g_song.art = strdup(url);
    ask(NEWS);
    pthread_mutex_unlock(&g_mu);
}

// ---- the window

static void on_side(uint32_t forward) { say(forward ? 43 : 42, 0); }

void bl_before(void) {}
int32_t bl_follow(void) { return 0; }
int32_t bl_live(void) { return 0; }
// The toolkit tells of every size in time here.
void bl_size(double *w, double *h) { *w = 0, *h = 0; }

int32_t bl_setup(uint64_t host) {
    atomic_store(&g_host, host);
    blood_linux_on_side_button(on_side);
    if (!bl_testing) bl_media();
    return 1;
}
void bl_lights(int32_t on) { (void)on; } // the desktop has the window's buttons
void bl_drag(int32_t twice) { blood_linux_move(atomic_load(&g_host), twice ? 2 : 1); }
void bl_fullscreen(void) { blood_ui_toggle_fullscreen(atomic_load(&g_host)); }
void bl_hide_pointer(void) { blood_linux_hide_pointer(atomic_load(&g_host)); }
void bl_copy(const uint8_t *s, uint64_t n) { blood_ui_clipboard_write(atomic_load(&g_host), s, n); }
int32_t bl_still(void) { return atomic_load(&g_still); }

// ---- a key from the clipboard: only while the person is getting one, and only what is one.

static char g_known[512]; // the key that lay there before
static bool g_watch, g_had_focus;

static uint64_t key_on_board(char out[512]) {
    uint8_t b[512];
    uint64_t n = blood_ui_clipboard_read(atomic_load(&g_host), b, sizeof b), i = 0, k = 0;
    if (n > sizeof b) n = 0;
    while (n && strchr(" \t\r\n", b[n - 1]) && b[n - 1]) n--;
    while (i < n && b[i] && strchr(" \t\r\n", b[i])) i++;
    if (n - i >= 17 && n - i <= 405 && !memcmp(b + i, "spak_", 5)) {
        for (k = 0; i + k < n; k++) {
            uint8_t c = b[i + k];
            if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || (c && strchr("_.~+/=-", c)))) { k = 0; break; }
            out[k] = (char)c;
        }
    }
    explicit_bzero(b, sizeof b);
    out[k] = 0;
    return k;
}
void bl_key_watch(void) {
    g_watch = true;
    key_on_board(g_known);
}
uint64_t bl_key_copied(uint8_t *out, uint64_t n) {
    char k[512];
    if (!g_watch) return 0;
    uint64_t len = key_on_board(k);
    if (!len || len > n || !strcmp(k, g_known)) len = 0;
    if (len) memcpy(out, k, len), memcpy(g_known, k, len + 1);
    explicit_bzero(k, sizeof k);
    return len;
}

// Called in every round, after what the window heard.
void bl_awake(void) {
    atomic_store(&g_pending, false);
    uint64_t h = atomic_load(&g_host);
    if (!h) return;
    atomic_store(&g_visible, blood_linux_shown(h) != 0);
    bool focus = blood_linux_focused(h) != 0;
    if (g_watch && focus && !g_had_focus) say(41, 0);
    g_had_focus = focus;
}

void bl_folder(void) {
    pthread_mutex_lock(&g_mu);
    ask(FOLDER);
    pthread_mutex_unlock(&g_mu);
}
void bl_reveal(const uint8_t *s, uint64_t n) {
    char *p = text(s, n);
    if (g_runs) {
        pthread_mutex_lock(&g_mu);
        free(g_reveal);
        g_reveal = p;
        ask(REVEAL);
        pthread_mutex_unlock(&g_mu);
    } else free(p);
}
// Sound that plays keeps nobody awake on the Mac either, and nothing here puts a player to sleep.
void bl_busy(int32_t on) { (void)on; }

// The song's line and clock are drawn by the window itself here.
void bl_line(int32_t what, double at, double total, double wake, double zoom, const uint8_t *font, uint64_t n) {
    (void)what, (void)at, (void)total, (void)wake, (void)zoom, (void)font, (void)n;
}
double bl_test_up = -1;
double bl_pointer_up(void) { return bl_testing ? bl_test_up : -1; }

// ---- textures the visuals are drawn on; the window shows them

int32_t bl_textures(uint64_t w, uint64_t h, uint64_t *out, uint64_t n) { return vs_textures ? vs_textures(w, h, out, n) : 0; }
void bl_texture_free(uint64_t t) { if (vs_texture_free) vs_texture_free(t); }

// ---- the last steps on the way to a song, and when: any thread may tell one

typedef struct { double at; char what[240]; } Step;
static pthread_mutex_t g_step_mu = PTHREAD_MUTEX_INITIALIZER;
static Step g_steps[40];
static uint32_t g_step_n;

void bl_step(const uint8_t *s, uint64_t n) {
    char *t = clean(s, n), *p = t, *colon = strstr(t, " ms: ");
    if (colon) p = colon + 5;
    p += strspn(p, "+ ");
    size_t k = strlen(p);
    while (k && (p[k - 1] == '+' || p[k - 1] == ' ')) p[--k] = 0;
    pthread_mutex_lock(&g_step_mu);
    Step *x = &g_steps[g_step_n++ % 40];
    x->at = now();
    snprintf(x->what, sizeof x->what, "%s", p);
    pthread_mutex_unlock(&g_step_mu);
    free(t);
}
static void os_name(char *out, size_t room) {
    snprintf(out, room, "Linux");
    FILE *f = fopen("/etc/os-release", "re");
    char l[256];
    while (f && fgets(l, sizeof l, f)) if (!strncmp(l, "PRETTY_NAME=", 12)) {
        char *v = l + 12 + (l[12] == '"');
        v[strcspn(v, "\"\n")] = 0;
        snprintf(out, room, "%s", v);
    }
    if (f) fclose(f);
}
// Only what helps: no names, no account, no songs.
void bl_details(const uint8_t *why, uint64_t n) {
    char os[128], *w = text(why, n), *t = NULL;
    size_t size = 0;
    struct utsname u;
    os_name(os, sizeof os);
    FILE *f = open_memstream(&t, &size);
    if (!f) { free(w); return; }
    fprintf(f, "Bloodify " VERSION ", %s, Linux %s, %s\n%s\nSteps, in seconds before now:\n", os, uname(&u) == 0 ? u.release : "?", getenv("XDG_CURRENT_DESKTOP") ?: "no desktop", w);
    double t0 = now();
    pthread_mutex_lock(&g_step_mu);
    for (uint32_t i = g_step_n > 40 ? g_step_n - 40 : 0; i < g_step_n; i++) fprintf(f, "%8.1f  %s\n", t0 - g_steps[i % 40].at, g_steps[i % 40].what);
    pthread_mutex_unlock(&g_step_mu);
    fclose(f);
    bl_copy((const uint8_t *)t, size);
    free(t), free(w);
}

// ---- itself

int32_t bl_pid(void) { return getpid(); }

// What was installed beside the program (linux/install.sh), "" when it runs from where it was built.
uint64_t bl_resources(uint8_t *out, uint64_t room) {
    char p[PATH_MAX], fonts[PATH_MAX + 32];
    ssize_t n = readlink("/proc/self/exe", p, sizeof p - 1);
    if (n <= 0) return 0;
    p[n] = 0;
    for (int up = 0; up < 2; up++) {
        char *slash = strrchr(p, '/');
        if (!slash) return 0;
        *slash = 0;
    }
    struct stat st;
    snprintf(fonts, sizeof fonts, "%s/share/fonts", p);
    if (stat(fonts, &st) != 0 || !S_ISDIR(st.st_mode)) return 0;
    uint64_t k = strlen(fonts) - 6;
    if (k > room) return 0;
    memcpy(out, fonts, k);
    return k;
}
// Megabytes in use, with this program's share of what it has in common with others; and the seconds of processor time so far.
double bl_memory(void) {
    FILE *f = fopen("/proc/self/smaps_rollup", "re");
    char l[128];
    double kb = 0;
    while (f && fgets(l, sizeof l, f)) if (!strncmp(l, "Pss:", 4)) kb = strtod(l + 4, NULL);
    if (f) fclose(f);
    return kb / 1024;
}
double bl_cpu(void) {
    struct rusage r;
    getrusage(RUSAGE_SELF, &r);
    return (double)(r.ru_utime.tv_sec + r.ru_stime.tv_sec) + (double)(r.ru_utime.tv_usec + r.ru_stime.tv_usec) / 1e6;
}
// Memory that was freed but kept for later goes back to the system.
void bl_give_back(void) { malloc_trim(0); }
// Everything is saved: the threads that wait for the network need not be waited for.
void bl_leave(void) {
    pthread_mutex_lock(&g_mu);
    forget_art();
    ask(STOP);
    pthread_mutex_unlock(&g_mu);
    if (g_runs) {
        struct timespec t;
        clock_gettime(CLOCK_REALTIME, &t);
        t.tv_sec += 1;
        pthread_timedjoin_np(g_thread, NULL, &t);
    }
    _exit(0);
}
