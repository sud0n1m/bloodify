// The sound of one other process and its children, taken before it is heard and handed over as stereo f32 at 44.1 kHz: what
// mac/tap.m does with a process tap. For Spotify's Soloist.
//
// Here it is an output of our own in PipeWire, and the process's streams are sent to it. An output ends with the program that
// made it, and then PipeWire sends the streams back to the loudspeakers; so if anything fails, or we crash, the process is
// heard by itself again. Nothing on the person's system is changed, and nobody has to be asked.
//
// PipeWire's library is loaded when the first tap is made. Without it there is none, and Soloist is heard by itself.
#define _GNU_SOURCE
#include "sound_mac.h"
#include <dlfcn.h>
#include <errno.h>
#include <pipewire/extensions/metadata.h>
#include <pipewire/pipewire.h>
#include <pthread.h>
#include <spa/param/audio/format-utils.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define RATE 44100
#define RING (1u << 16) // frames, a power of two
#define MOST 64         // streams of others that we know of
#define MS 1000000ull   // in ns

#define PW_CALLS(X) X(pw_init) X(pw_thread_loop_new) X(pw_thread_loop_destroy) X(pw_thread_loop_start) X(pw_thread_loop_stop) \
    X(pw_thread_loop_lock) X(pw_thread_loop_unlock) X(pw_thread_loop_get_loop) X(pw_context_new) X(pw_context_destroy) \
    X(pw_context_connect) X(pw_core_disconnect) X(pw_stream_new) X(pw_stream_destroy) X(pw_stream_add_listener) \
    X(pw_stream_connect) X(pw_stream_dequeue_buffer) X(pw_stream_queue_buffer) X(pw_stream_get_node_id) X(pw_properties_new) X(pw_proxy_destroy)
#define DECLARE(f) static __typeof__(&f) p_##f;
PW_CALLS(DECLARE)
static bool loaded;

static void load(void) {
    void *l = dlopen("libpipewire-0.3.so.0", RTLD_NOW | RTLD_LOCAL);
    if (!l) return;
    bool ok = true;
#define FROM(f) ok = (p_##f = (__typeof__(&f))dlsym(l, #f)) && ok;
    PW_CALLS(FROM)
    if (ok) p_pw_init(NULL, NULL);
    loaded = ok;
}

// A client, or a stream of one. `says` is the process that a client names itself: one that speaks PulseAudio reaches
// PipeWire through a server, whose process `pid` is.
struct other { uint32_t id, client; pid_t pid, says; bool stream, sent; struct sm_tap *tap; struct pw_proxy *proxy; struct spa_hook hook; };

struct sm_tap {
    pid_t pid;
    bool mute;
    float *ring;
    uint64_t made;
    _Atomic int32_t error;
    _Atomic uint64_t opened; // when its sound began to come to us, 0 when it doesn't
    _Alignas(128) _Atomic uint64_t written, sounded; // `sounded`: the time of the last sample that wasn't 0
    _Alignas(128) _Atomic uint64_t read;

    // The loop's own.
    struct pw_thread_loop *loop;
    struct pw_context *context;
    struct pw_core *core;
    struct pw_registry *registry;
    struct pw_stream *sink;
    struct pw_proxy *metadata;
    struct spa_source *timer;
    struct spa_hook core_hook, registry_hook, sink_hook;
    struct other *others[MOST];
    uint32_t count;
    char name[48];
    uint64_t tried;
};

static uint64_t now_ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000 + (uint64_t)t.tv_nsec;
}

// ---- the ring

void sm_tap_put(struct sm_tap *t, const float *in, size_t samples) {
    uint64_t n = samples / 2, written = atomic_load_explicit(&t->written, memory_order_relaxed);
    uint64_t room = RING - (written - atomic_load_explicit(&t->read, memory_order_acquire));
    for (uint64_t i = 0; i < n * 2; i++) if (in[i] != 0) { t->sounded = now_ns(); break; }
    if (n > room) n = room; // nobody reads: what is new is dropped
    for (uint64_t i = 0; i < n; i++) memcpy(t->ring + 2 * ((written + i) & (RING - 1)), in + 2 * i, 8);
    atomic_store_explicit(&t->written, written + n, memory_order_release);
}

uint64_t sm_tap_read(struct sm_tap *t, float *out, size_t samples) {
    uint64_t read = atomic_load_explicit(&t->read, memory_order_relaxed);
    uint64_t n = atomic_load_explicit(&t->written, memory_order_acquire) - read;
    if (n > samples / 2) n = samples / 2;
    for (uint64_t i = 0; i < n; i++) memcpy(out + 2 * i, t->ring + 2 * ((read + i) & (RING - 1)), 8);
    atomic_store_explicit(&t->read, read + n, memory_order_release);
    return n;
}

void sm_tap_state(struct sm_tap *t, struct sm_tap_state *out) {
    uint64_t now = now_ns(), sounded = t->sounded, opened = t->opened;
    out->waiting = t->written - t->read;
    out->error = t->error;
    out->open = opened != 0;
    out->open_ms = (now - t->made) / MS;
    out->quiet_ms = sounded ? (now > sounded ? now - sounded : 0) / MS : UINT64_MAX;
    // Without `mute` nobody is tapped: it is asked only whether we could, and on Linux nobody has to allow it.
    if (!t->mute && opened) out->quiet_ms = 0;
}

// ---- PipeWire

static void step(struct sm_tap *t);

static void on_process(void *with) {
    struct sm_tap *t = with;
    struct pw_buffer *b;
    while ((b = p_pw_stream_dequeue_buffer(t->sink))) {
        struct spa_data *d = &b->buffer->datas[0];
        if (d->data && d->chunk->size && d->chunk->offset <= d->maxsize && d->chunk->size <= d->maxsize - d->chunk->offset)
            sm_tap_put(t, (const float *)((const uint8_t *)d->data + d->chunk->offset), d->chunk->size / 4);
        p_pw_stream_queue_buffer(t->sink, b);
    }
}
static void on_sink_state(void *with, enum pw_stream_state old, enum pw_stream_state now, const char *why) {
    (void)old, (void)why;
    struct sm_tap *t = with;
    if (now == PW_STREAM_STATE_ERROR) t->error = -EIO;
    step(t);
}
static const struct pw_stream_events sink_events = {PW_VERSION_STREAM_EVENTS, .process = on_process, .state_changed = on_sink_state};

// Whether `pid` is the process or one below it.
static bool is_theirs(struct sm_tap *t, pid_t pid) {
    for (int i = 0; i < 16 && pid > 1; i++) {
        if (pid == t->pid) return true;
        char at[64], line[512];
        snprintf(at, sizeof at, "/proc/%d/stat", pid);
        FILE *f = fopen(at, "re");
        if (!f) return false;
        size_t n = fread(line, 1, sizeof line - 1, f);
        fclose(f);
        line[n] = 0;
        char *after = strrchr(line, ')'); // the name before may hold anything
        if (!after || sscanf(after + 1, " %*c %d", &pid) != 1) return false;
    }
    return false;
}

static void on_client(void *with, const struct pw_client_info *info) {
    struct other *o = with;
    const char *pid = info->props ? spa_dict_lookup(info->props, PW_KEY_APP_PROCESS_ID) : NULL;
    if (!pid || o->says == atoi(pid)) return;
    o->says = atoi(pid);
    step(o->tap);
}
static const struct pw_client_events client_events = {PW_VERSION_CLIENT_EVENTS, .info = on_client};
static void forget(struct sm_tap *t, uint32_t i) {
    struct other *o = t->others[i];
    if (o->proxy) {
        spa_hook_remove(&o->hook);
        p_pw_proxy_destroy(o->proxy);
    }
    free(o);
    t->others[i] = t->others[--t->count];
}

static void on_global(void *with, uint32_t id, uint32_t permissions, const char *type, uint32_t version, const struct spa_dict *props) {
    (void)permissions, (void)version;
    struct sm_tap *t = with;
    if (!props) return;
    if (!strcmp(type, PW_TYPE_INTERFACE_Metadata)) {
        const char *name = spa_dict_lookup(props, PW_KEY_METADATA_NAME);
        if (name && !strcmp(name, "default") && !t->metadata) t->metadata = pw_registry_bind(t->registry, id, type, PW_VERSION_METADATA, 0);
    } else {
        struct other o = {.id = id, .tap = t};
        if (!strcmp(type, PW_TYPE_INTERFACE_Client)) {
            const char *pid = spa_dict_lookup(props, PW_KEY_SEC_PID);
            o.pid = pid ? atoi(pid) : 0;
        } else if (!strcmp(type, PW_TYPE_INTERFACE_Node)) {
            const char *class = spa_dict_lookup(props, PW_KEY_MEDIA_CLASS), *client = spa_dict_lookup(props, PW_KEY_CLIENT_ID);
            if (!class || strcmp(class, "Stream/Output/Audio") || !client) return;
            o.stream = true;
            o.client = (uint32_t)atoi(client);
        } else return;
        if (t->count == MOST) return;
        struct other *kept = malloc(sizeof *kept);
        if (!kept) return;
        *kept = o;
        t->others[t->count++] = kept;
        if (!o.stream && (kept->proxy = pw_registry_bind(t->registry, id, type, PW_VERSION_CLIENT, 0)))
            pw_client_add_listener((struct pw_client *)kept->proxy, &kept->hook, &client_events, kept);
    }
    step(t);
}
static void on_global_gone(void *with, uint32_t id) {
    struct sm_tap *t = with;
    for (uint32_t i = 0; i < t->count; i++) if (t->others[i]->id == id) { forget(t, i); break; }
    step(t);
}
static const struct pw_registry_events registry_events = {PW_VERSION_REGISTRY_EVENTS, .global = on_global, .global_remove = on_global_gone};

static void let_go(struct sm_tap *t) {
    // Their streams go back to the loudspeakers.
    if (t->metadata) {
        for (uint32_t i = 0; i < t->count; i++) if (t->others[i]->sent) {
            pw_metadata_set_property((struct pw_metadata *)t->metadata, t->others[i]->id, PW_KEY_TARGET_OBJECT, NULL, NULL);
            pw_metadata_set_property((struct pw_metadata *)t->metadata, t->others[i]->id, "target.node", NULL, NULL);
        }
        p_pw_proxy_destroy(t->metadata);
    }
    while (t->count) forget(t, t->count - 1);
    if (t->sink) p_pw_stream_destroy(t->sink);
    if (t->registry) p_pw_proxy_destroy((struct pw_proxy *)t->registry);
    if (t->core) p_pw_core_disconnect(t->core);
    if (t->context) p_pw_context_destroy(t->context);
    t->metadata = NULL, t->sink = NULL, t->registry = NULL, t->core = NULL, t->context = NULL;
    t->opened = 0;
}

static void on_core_error(void *with, uint32_t id, int seq, int res, const char *message) {
    (void)seq, (void)message;
    struct sm_tap *t = with;
    if (id == PW_ID_CORE) t->error = res; // the timer lets go of all and tries again
}
static const struct pw_core_events core_events = {PW_VERSION_CORE_EVENTS, .error = on_core_error};

static bool begin(struct sm_tap *t) {
    t->context = p_pw_context_new(p_pw_thread_loop_get_loop(t->loop), NULL, 0);
    t->core = t->context ? p_pw_context_connect(t->context, NULL, 0) : NULL;
    if (!t->core) { t->error = -ECONNREFUSED; return false; }
    spa_zero(t->core_hook), spa_zero(t->registry_hook), spa_zero(t->sink_hook);
    pw_core_add_listener(t->core, &t->core_hook, &core_events, t);
    t->registry = pw_core_get_registry(t->core, PW_VERSION_REGISTRY, 0);
    pw_registry_add_listener(t->registry, &t->registry_hook, &registry_events, t);
    if (t->mute) {
        struct pw_properties *p = p_pw_properties_new(
            PW_KEY_MEDIA_CLASS, "Audio/Sink", PW_KEY_NODE_NAME, t->name, PW_KEY_NODE_DESCRIPTION, "Bloodify (Soloist)", PW_KEY_NODE_VIRTUAL, "true",
            // Never the one the person's other programs play on.
            PW_KEY_PRIORITY_SESSION, "0", PW_KEY_PRIORITY_DRIVER, "0", "audio.position", "FL,FR", PW_KEY_NODE_LATENCY, "512/44100", NULL);
        t->sink = p_pw_stream_new(t->core, t->name, p);
        if (!t->sink) { t->error = -ENOMEM; return false; }
        p_pw_stream_add_listener(t->sink, &t->sink_hook, &sink_events, t);
        uint8_t b[512];
        struct spa_pod_builder at = SPA_POD_BUILDER_INIT(b, sizeof b);
        struct spa_audio_info_raw ours = {.format = SPA_AUDIO_FORMAT_F32, .rate = RATE, .channels = 2, .position = {SPA_AUDIO_CHANNEL_FL, SPA_AUDIO_CHANNEL_FR}};
        const struct spa_pod *format = spa_format_audio_raw_build(&at, SPA_PARAM_EnumFormat, &ours);
        if (p_pw_stream_connect(t->sink, PW_DIRECTION_INPUT, PW_ID_ANY, PW_STREAM_FLAG_MAP_BUFFERS | PW_STREAM_FLAG_RT_PROCESS, &format, 1) < 0) {
            t->error = -EIO;
            return false;
        }
    } else t->opened = now_ns();
    t->error = 0;
    return true;
}

// Sends their streams to our output as they come.
static void step(struct sm_tap *t) {
    if (!t->mute || !t->sink || !t->metadata || p_pw_stream_get_node_id(t->sink) == PW_ID_ANY) return;
    bool any = false;
    for (uint32_t i = 0; i < t->count; i++) {
        struct other *o = t->others[i];
        if (!o->stream) continue;
        for (uint32_t k = 0; !o->sent && k < t->count; k++)
            if (!t->others[k]->stream && t->others[k]->id == o->client && (is_theirs(t, t->others[k]->pid) || is_theirs(t, t->others[k]->says))) {
                pw_metadata_set_property((struct pw_metadata *)t->metadata, o->id, PW_KEY_TARGET_OBJECT, "Spa:String", t->name);
                o->sent = true;
            }
        any = any || o->sent;
    }
    if (any && !t->opened) t->opened = now_ns();
    if (!any) t->opened = 0;
}

static void on_timer(void *with, uint64_t n) {
    (void)n;
    struct sm_tap *t = with;
    uint64_t now = now_ns();
    if (!t->core || t->error) {
        if (now - t->tried < 1000 * MS) return;
        t->tried = now;
        let_go(t);
        if (!begin(t)) let_go(t);
    } else step(t);
}

struct sm_tap *sm_tap_new(int32_t pid, bool mute) {
    struct sm_tap *t = aligned_alloc(128, (sizeof *t + 127) / 128 * 128);
    if (!t) return NULL;
    memset(t, 0, sizeof *t);
    t->ring = calloc(RING, 8);
    if (!t->ring) { free(t); return NULL; }
    t->pid = pid;
    t->mute = mute;
    t->made = now_ns();
    static _Atomic uint32_t made;
    snprintf(t->name, sizeof t->name, "bloodify.soloist.%d.%u", getpid(), made++);
    if (pid <= 0) return t; // for tests: samples are put in by hand
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, load);
    t->loop = loaded ? p_pw_thread_loop_new("bloodify-tap", NULL) : NULL;
    if (!t->loop) { t->error = -ENOSYS; return t; }
    struct pw_loop *l = p_pw_thread_loop_get_loop(t->loop);
    t->timer = pw_loop_add_timer(l, on_timer, t);
    struct timespec first = {0, 1}, every = {0, 200 * (long)MS};
    pw_loop_update_timer(l, t->timer, &first, &every, false);
    if (p_pw_thread_loop_start(t->loop) < 0) t->error = -EAGAIN;
    return t;
}

void sm_tap_free(struct sm_tap *t) {
    if (!t) return;
    if (t->loop) {
        p_pw_thread_loop_lock(t->loop);
        pw_loop_destroy_source(p_pw_thread_loop_get_loop(t->loop), t->timer);
        let_go(t);
        p_pw_thread_loop_unlock(t->loop);
        p_pw_thread_loop_stop(t->loop);
        p_pw_thread_loop_destroy(t->loop);
    }
    free(t->ring);
    free(t);
}
