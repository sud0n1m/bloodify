// The speaker: a ring that Blood writes and the sound server's callback reads, and the stream around it. The ring and what is
// done with it (fades, the volume's sweep, what was heard) are mac/speaker.c's; the stream is libpulse's, which on a
// desktop with PipeWire is PipeWire itself.
//
// - the caller's thread writes samples and sets wishes (play, volume, flush), all of them atomics;
// - the thread of `loop` does all else: `render` fills what the server asks for, and `step` looks at the wishes and at what
//   the server told and does what is due. News, wishes and a timer all just call `step`.
//
// On Linux the server moves a stream by itself when its output goes away or another is chosen. A choice is followed. But
// when headphones go, nothing may sound from the loudspeakers before somebody asks for it: then it pauses.
#define _GNU_SOURCE
#include "sound_mac.h"
#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <pulse/pulseaudio.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <time.h>
#include <unistd.h>

#define RATE 44100
#define FADE 441  // frames of a pause, a resume and a flush: 10 ms
#define SWEEP 882 // frames for the volume from 0 to 1: 20 ms
#define TAIL 220  // frames in which the last sample dies away when nothing follows it: 5 ms
#define MOMENTS 256
#define KEPT (3 * RATE) // frames kept behind those handed over, for going back to what was heard

#define MS 1000000ull     // in ns
#define AHEAD 60          // ms that lie at the server
#define DOUBT (1000 * MS) // after the server moved us: is the old output gone, or was it a choice?
#define NAP (500 * MS)    // from the end of a pause's fade to letting go of the output
#define TRY (100 * MS)    // between tries to start
#define TRIES (6000 * MS) // how long to try

// Atomics that work on another core's cache lines side by side slow each other down.
#define APART _Alignas(128)

// A run of frames given to the server, and when the first of them is heard.
struct moment {
    _Atomic uint64_t stamp; // odd while it is being written
    _Atomic uint64_t first, count, at;
};

struct sm_speaker {
    float *ring;
    uint64_t mask;
    uint64_t room; // most frames that may lie in the ring

    // The caller's side. Counts of frames since the beginning, so they only grow.
    APART _Atomic uint64_t written;
    _Atomic uint64_t flushed; // everything before this frame is to be dropped
    _Atomic uint64_t last;    // no more is coming after this frame
    _Atomic bool playing;
    _Atomic float volume;
    _Atomic uint64_t floor; // the latest answer of `heard`

    // The callback's side.
    APART _Atomic uint64_t read;
    _Atomic uint64_t moment_count;
    _Atomic uint64_t underruns, missing;
    _Atomic bool quiet; // has faded out
    float fade;         // 0 silent, 1 open
    float level;        // the volume on its way
    float before[2];    // the last frame given out
    float tail[2];      // where the sound broke off, and how much of its dying away is left
    uint32_t tail_left;
    bool starved;
    uint64_t dropped; // the last flush that was done
    struct moment moments[MOMENTS];

    APART _Atomic uint64_t forgotten; // moments before this one no longer count
    _Atomic bool closing, unplugged;
    _Atomic int32_t error;
    _Atomic uint64_t latency; // ns from handing over to the ear

    // The loop's own.
    pa_threaded_mainloop *loop;
    pa_context *context;
    pa_stream *stream;
    pa_io_event *news;
    pa_time_event *timer;
    int wake;
    bool listening;      // the server tells us what becomes of its outputs
    bool running;        // it asks for samples, and they are heard
    uint64_t rendered;   // frames since it runs
    uint32_t sink;       // the output it plays on
    char port[64];       // and the socket or loudspeaker of it
    uint32_t old_sink;   // where it was before the server moved it, for a second
    uint64_t moved_at;
    bool gone;           // its output went away
    uint64_t idle_since, tries_since;
};

static uint64_t now_ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000 + (uint64_t)t.tv_nsec;
}

// ---- The callback's work ----

static void remember(struct sm_speaker *s, uint64_t first, uint64_t count, uint64_t at) {
    if (!count) return;
    uint64_t n = atomic_load_explicit(&s->moment_count, memory_order_relaxed);
    struct moment *m = &s->moments[n % MOMENTS];
    atomic_store_explicit(&m->stamp, 2 * n + 1, memory_order_relaxed);
    atomic_thread_fence(memory_order_release);
    atomic_store_explicit(&m->first, first, memory_order_relaxed);
    atomic_store_explicit(&m->count, count, memory_order_relaxed);
    atomic_store_explicit(&m->at, at, memory_order_relaxed);
    atomic_store_explicit(&m->stamp, 2 * n + 2, memory_order_release);
    atomic_store_explicit(&s->moment_count, n + 1, memory_order_release);
}

// One frame towards `open`. Smooth at both ends.
static float step_fade(struct sm_speaker *s, bool open) {
    const float step = 1.0f / FADE;
    if (open) s->fade = s->fade + step < 1 ? s->fade + step : 1;
    else s->fade = s->fade - step > 0.5f * step ? s->fade - step : 0;
    return s->fade * s->fade * (3 - 2 * s->fade);
}

static float step_level(struct sm_speaker *s, float want) {
    const float step = 1.0f / SWEEP;
    if (s->level < want) s->level = s->level + step < want ? s->level + step : want;
    else if (s->level > want) s->level = s->level - step > want ? s->level - step : want;
    return s->level;
}

// Plays up to `n` frames from the ring, fading towards `open`; ends early when it is closed.
static uint32_t play(struct sm_speaker *s, float *out, uint64_t from, uint32_t n, bool open) {
    float want = atomic_load_explicit(&s->volume, memory_order_relaxed);
    if (s->fade == 0) s->level = want; // nobody hears it jump
    uint32_t i = 0;
    while (i < n) {
        if (open && s->fade == 1 && s->level == want) {
            // The usual case: whole pieces.
            uint64_t at = (from + i) & s->mask;
            uint64_t piece = s->mask + 1 - at < n - i ? s->mask + 1 - at : n - i;
            if (want == 1) memcpy(out + 2 * i, s->ring + 2 * at, piece * 8);
            else for (uint64_t k = 0; k < 2 * piece; k++) out[2 * i + k] = s->ring[2 * at + k] * want;
            i += (uint32_t)piece;
            continue;
        }
        if (!open && s->fade == 0) break;
        float gain = step_fade(s, open) * step_level(s, want);
        const float *in = s->ring + 2 * ((from + i) & s->mask);
        out[2 * i] = in[0] * gain;
        out[2 * i + 1] = in[1] * gain;
        i++;
    }
    return i;
}

// Adds what is left of the tail to the frames `from` to `to`, whatever is there: silence or a new start.
static void add_tail(struct sm_speaker *s, float *out, uint32_t from, uint32_t to) {
    for (uint32_t i = from; i < to && s->tail_left; i++) {
        float gain = (float)--s->tail_left / TAIL;
        out[2 * i] += s->tail[0] * gain;
        out[2 * i + 1] += s->tail[1] * gain;
    }
}

// The sound ends before frame `i` without having faded: its last sample shall die away, not fall.
static void break_off(struct sm_speaker *s, const float *out, uint32_t i) {
    if (s->fade == 0) return;
    s->tail[0] = i ? out[2 * i - 2] : s->before[0];
    s->tail[1] = i ? out[2 * i - 1] : s->before[1];
    s->tail_left = TAIL;
    s->fade = 0;
}

// Fills `out` with `n` frames, the first of which is heard at `at` (ns).
static void render(struct sm_speaker *s, float *out, uint32_t n, uint64_t at) {
    uint64_t read = atomic_load_explicit(&s->read, memory_order_relaxed);
    bool playing = atomic_load_explicit(&s->playing, memory_order_acquire);
    // First `flushed`, then `written`: what was written is never less than what was flushed.
    uint64_t flushed = atomic_load_explicit(&s->flushed, memory_order_acquire);
    uint64_t written = atomic_load_explicit(&s->written, memory_order_acquire);

    uint32_t done = 0;
    bool dropping = flushed != s->dropped;
    if (dropping) {
        // Fade out over what is about to be dropped, then go on behind it.
        uint64_t old = flushed - read;
        uint32_t k = play(s, out, read, old < n ? (uint32_t)old : n, false);
        remember(s, read, k, at);
        add_tail(s, out, 0, k);
        done = k;
        if (s->fade == 0 || k == old) {
            break_off(s, out, k);
            read = s->dropped = flushed;
            dropping = s->starved = false;
        } else {
            read += k;
        }
    }
    if (done < n && !dropping) {
        uint64_t have = written - read;
        uint32_t want = have < n - done ? (uint32_t)have : n - done;
        uint32_t k = play(s, out + 2 * done, read, want, playing);
        remember(s, read, k, at + (uint64_t)done * 1000000000 / RATE);
        add_tail(s, out, done, done + k);
        if (k) s->starved = false;
        read += k;
        done += k;
        bool finished = atomic_load_explicit(&s->last, memory_order_relaxed) == written;
        // Before the first frame after a flush nobody misses anything yet.
        if (done < n && playing && !finished && read > flushed) {
            if (!s->starved) atomic_fetch_add_explicit(&s->underruns, 1, memory_order_relaxed);
            atomic_fetch_add_explicit(&s->missing, n - done, memory_order_relaxed);
            s->starved = true;
        }
    }
    if (done < n) {
        break_off(s, out, done);
        memset(out + 2 * done, 0, (size_t)(n - done) * 8);
        add_tail(s, out, done, n);
    }
    if (n) memcpy(s->before, out + 2 * n - 2, sizeof s->before);
    atomic_store_explicit(&s->quiet, s->fade == 0 && s->tail_left == 0, memory_order_relaxed);
    atomic_store_explicit(&s->read, read, memory_order_release);
}

// ---- The caller's side ----

struct sm_speaker *sm_speaker_new(uint64_t room) {
    uint64_t size = 1024;
    while (size < room + KEPT) size *= 2;
    struct sm_speaker *s = aligned_alloc(128, (sizeof *s + 127) / 128 * 128);
    if (!s) return NULL;
    memset(s, 0, sizeof *s);
    s->ring = calloc(size, 8);
    if (!s->ring) { free(s); return NULL; }
    s->mask = size - 1;
    s->room = room;
    s->last = UINT64_MAX;
    s->volume = 1;
    s->quiet = true;
    s->wake = -1;
    s->old_sink = PA_INVALID_INDEX;
    return s;
}

uint64_t sm_speaker_write(struct sm_speaker *s, const float *in, size_t samples) {
    uint64_t written = atomic_load_explicit(&s->written, memory_order_relaxed);
    uint64_t used = written - atomic_load_explicit(&s->read, memory_order_acquire);
    uint64_t n = samples / 2;
    if (used >= s->room) return 0;
    if (n > s->room - used) n = s->room - used;
    uint64_t at = written & s->mask, piece = s->mask + 1 - at < n ? s->mask + 1 - at : n;
    memcpy(s->ring + 2 * at, in, piece * 8);
    memcpy(s->ring, in + 2 * piece, (n - piece) * 8);
    atomic_store_explicit(&s->written, written + n, memory_order_release);
    return n;
}

// Has `step` called on the loop, without waiting for it.
static void soon(struct sm_speaker *s) {
    if (s->wake >= 0 && write(s->wake, &(uint64_t){1}, 8) < 0) {}
}

void sm_speaker_play(struct sm_speaker *s, bool on) {
    if (on) {
        s->unplugged = false;
        s->error = 0;
    }
    s->playing = on;
    soon(s);
}

void sm_speaker_flush(struct sm_speaker *s) {
    atomic_store_explicit(&s->flushed, atomic_load_explicit(&s->written, memory_order_relaxed), memory_order_release);
    soon(s);
}

void sm_speaker_finish(struct sm_speaker *s) { s->last = atomic_load_explicit(&s->written, memory_order_relaxed); }

void sm_speaker_volume(struct sm_speaker *s, float volume) {
    s->volume = volume > 1 ? 1 : volume > 0 ? volume : 0;
}

// The frame that sounds at `now`: the newest run that has begun by then says how far we are.
static uint64_t sounding(struct sm_speaker *s, uint64_t now) {
    uint64_t count = atomic_load_explicit(&s->moment_count, memory_order_acquire), oldest = 0;
    uint64_t forgotten = atomic_load_explicit(&s->forgotten, memory_order_acquire);
    for (uint64_t k = 1; k + forgotten <= count && k < MOMENTS - 8; k++) {
        struct moment *m = &s->moments[(count - k) % MOMENTS];
        uint64_t stamp = atomic_load_explicit(&m->stamp, memory_order_acquire);
        uint64_t first = atomic_load_explicit(&m->first, memory_order_relaxed);
        uint64_t frames = atomic_load_explicit(&m->count, memory_order_relaxed);
        uint64_t at = atomic_load_explicit(&m->at, memory_order_relaxed);
        atomic_thread_fence(memory_order_acquire);
        if (stamp != 2 * (count - k) + 2 || atomic_load_explicit(&m->stamp, memory_order_relaxed) != stamp) break;
        if (at <= now) {
            uint64_t gone = (now - at) >= 10000000000 ? frames : (now - at) * RATE / 1000000000;
            return first + (gone < frames ? gone : frames);
        }
        oldest = first;
    }
    return oldest;
}

// The same, but never less than an answer before: what was heard stays heard. Only `go_back` takes it back.
static uint64_t heard_by(struct sm_speaker *s, uint64_t now) {
    uint64_t floor = atomic_load(&s->floor), at;
    do {
        at = sounding(s, now);
        if (at < floor) at = floor;
    } while (!atomic_compare_exchange_strong(&s->floor, &floor, at));
    return at;
}

void sm_speaker_state(struct sm_speaker *s, uint64_t now, struct sm_speaker_state *out) {
    uint64_t at = heard_by(s, now ? now : now_ns()), flushed = s->flushed;
    // `written` last: it is never behind the others.
    uint64_t read = s->read, written = s->written;
    out->heard = at > flushed ? at - flushed : 0;
    out->queued = written - (read > flushed ? read : flushed);
    if (out->queued > s->mask + 1) out->queued = s->mask + 1; // asked beside a busy writer
    out->underruns = s->underruns;
    out->missing = s->missing;
    out->latency_ns = s->latency;
    out->error = s->error;
    out->playing = s->playing;
    out->unplugged = s->unplugged;
}

void sm_speaker_pull(struct sm_speaker *s, float *out, size_t samples, uint64_t at) {
    render(s, out, (uint32_t)(samples / 2), at);
}

// Only while no callback runs: the frames from `heard` on are to be played again. They were handed
// over, but never heard.
static void go_back(struct sm_speaker *s, uint64_t heard) {
    uint64_t read = s->read, most = s->mask + 1 - s->room;
    if (heard + most < read) heard = read - most;
    if (heard > read) heard = read;
    // A flush was before or after it all; what it drops stays dropped.
    if (heard < s->dropped) heard = s->dropped;
    s->forgotten = s->moment_count;
    s->floor = heard;
    if (s->dropped != s->flushed) heard = s->dropped = s->flushed;
    s->read = heard;
    s->fade = 0;
    s->tail_left = 0;
    s->before[0] = s->before[1] = 0;
    s->starved = false;
    s->quiet = true;
}

void sm_speaker_unplug(struct sm_speaker *s) {
    s->playing = false;
    s->unplugged = true;
    go_back(s, heard_by(s, now_ns()));
}

// ---- The loop's side. All of this runs on its thread, or under its lock. ----

static void step(struct sm_speaker *s);

// Calls `step` again after `ns`; a later call replaces it.
static void again(struct sm_speaker *s, uint64_t ns) {
    pa_context_rttime_restart(s->context, s->timer, pa_rtclock_now() + ns / 1000);
}
static void on_timer(pa_mainloop_api *a, pa_time_event *e, const struct timeval *t, void *with) {
    (void)a, (void)e, (void)t;
    step(with);
}
static void on_wish(pa_mainloop_api *a, pa_io_event *e, int fd, pa_io_event_flags_t f, void *with) {
    (void)a, (void)e, (void)f;
    uint64_t n;
    if (read(fd, &n, 8) < 0) {}
    step(with);
}

static void on_samples(pa_stream *p, size_t bytes, void *with) {
    struct sm_speaker *s = with;
    while (bytes >= 8) {
        void *out;
        size_t n = bytes;
        if (pa_stream_begin_write(p, &out, &n) || !out) return;
        n = (n < bytes ? n : bytes) / 8 * 8;
        if (!n) { pa_stream_cancel_write(p); return; }
        // What is written now is heard behind all that lies there already.
        pa_usec_t behind = 0;
        int before_zero = 0;
        if (pa_stream_get_latency(p, &behind, &before_zero) || before_zero) behind = before_zero ? 0 : s->latency / 1000;
        else s->latency = behind * 1000;
        render(s, out, (uint32_t)(n / 8), now_ns() + behind * 1000);
        s->rendered += n / 8;
        if (pa_stream_write(p, out, n, NULL, 0, PA_SEEK_RELATIVE)) return;
        bytes -= n;
    }
}

static void on_stream(pa_stream *p, void *with) { (void)p; step(with); }
static void on_context(pa_context *c, void *with) { (void)c; step(with); }

static bool phones(const char *port) { return strcasestr(port, "headphone") || strcasestr(port, "headset"); }

// What the server says about an output: ours, or the one we were on.
static void on_sink(pa_context *c, const pa_sink_info *i, int end, void *with) {
    (void)c;
    struct sm_speaker *s = with;
    if (end || !i || !s->stream || i->index != s->sink) return;
    const char *port = i->active_port ? i->active_port->name : "";
    // On laptops the socket and the loudspeakers may be one output, and only its port changes.
    if (phones(s->port) && !phones(port)) {
        s->gone = true;
        soon(s);
    }
    strncpy(s->port, port, sizeof s->port - 1);
}
static void ask_sink(struct sm_speaker *s) {
    pa_operation *o = pa_context_get_sink_info_by_index(s->context, s->sink, on_sink, s);
    if (o) pa_operation_unref(o);
}
static void on_old_sink(pa_context *c, const pa_sink_info *i, int end, void *with) {
    struct sm_speaker *s = with;
    (void)i;
    if (end < 0 && pa_context_errno(c) == PA_ERR_NOENTITY && s->old_sink != PA_INVALID_INDEX) {
        s->gone = true;
        soon(s);
    }
}

static void on_moved(pa_stream *p, void *with) {
    struct sm_speaker *s = with;
    uint32_t to = pa_stream_get_device_index(p);
    if (to == s->sink) return;
    // Off to another output: a choice, unless the old one is not there any more or goes in the next moment.
    if (s->running && (s->old_sink == PA_INVALID_INDEX || now_ns() - s->moved_at >= DOUBT)) {
        s->old_sink = s->sink;
        s->moved_at = now_ns();
        pa_operation *o = pa_context_get_sink_info_by_index(s->context, s->old_sink, on_old_sink, s);
        if (o) pa_operation_unref(o);
    }
    s->sink = to;
    s->port[0] = 0;
    ask_sink(s);
}

static void on_server_news(pa_context *c, pa_subscription_event_type_t t, uint32_t index, void *with) {
    (void)c;
    struct sm_speaker *s = with;
    if ((t & PA_SUBSCRIPTION_EVENT_FACILITY_MASK) != PA_SUBSCRIPTION_EVENT_SINK || !s->stream) return;
    unsigned what = t & PA_SUBSCRIPTION_EVENT_TYPE_MASK;
    if (what == PA_SUBSCRIPTION_EVENT_REMOVE) {
        bool just_left = index == s->old_sink && now_ns() - s->moved_at < DOUBT;
        if (index == s->sink || just_left) {
            s->gone = true;
            step(s);
        }
    } else if (what == PA_SUBSCRIPTION_EVENT_CHANGE && index == s->sink) ask_sink(s);
}

// Lets go of the output. What it was given and never played will be played again.
static void drop_stream(struct sm_speaker *s, uint64_t heard) {
    if (s->stream) {
        pa_stream_set_state_callback(s->stream, NULL, NULL);
        pa_stream_set_write_callback(s->stream, NULL, NULL);
        pa_stream_set_moved_callback(s->stream, NULL, NULL);
        pa_stream_disconnect(s->stream);
        pa_stream_unref(s->stream);
        s->stream = NULL;
    }
    go_back(s, heard);
    s->running = s->gone = false;
    s->rendered = 0;
    s->sink = s->old_sink = PA_INVALID_INDEX;
    s->port[0] = 0;
    s->idle_since = 0;
}

static void drop_context(struct sm_speaker *s) {
    if (!s->context) return;
    pa_context_set_state_callback(s->context, NULL, NULL);
    pa_context_set_subscribe_callback(s->context, NULL, NULL);
    pa_context_disconnect(s->context);
    pa_context_unref(s->context);
    s->context = NULL;
    s->listening = false;
}

static void listen_to(struct sm_speaker *s) {
    pa_operation *o = pa_context_subscribe(s->context, PA_SUBSCRIPTION_MASK_SINK, NULL, NULL);
    if (o) pa_operation_unref(o);
    s->listening = true;
}

static bool open_context(struct sm_speaker *s) {
    pa_proplist *p = pa_proplist_new();
    pa_proplist_sets(p, PA_PROP_APPLICATION_NAME, "Bloodify");
    pa_proplist_sets(p, PA_PROP_APPLICATION_ID, "com.awesamarth.bloodify");
    pa_proplist_sets(p, PA_PROP_APPLICATION_ICON_NAME, "bloodify");
    s->context = pa_context_new_with_proplist(pa_threaded_mainloop_get_api(s->loop), "Bloodify", p);
    pa_proplist_free(p);
    if (!s->context) return false;
    pa_context_set_state_callback(s->context, on_context, s);
    pa_context_set_subscribe_callback(s->context, on_server_news, s);
    return pa_context_connect(s->context, NULL, PA_CONTEXT_NOAUTOSPAWN, NULL) >= 0;
}

static bool open_stream(struct sm_speaker *s) {
    static const pa_sample_spec ours = {.format = PA_SAMPLE_FLOAT32NE, .rate = RATE, .channels = 2};
    pa_proplist *p = pa_proplist_new();
    pa_proplist_sets(p, PA_PROP_MEDIA_ROLE, "music");
    pa_proplist_sets(p, PA_PROP_MEDIA_NAME, "Music");
    s->stream = pa_stream_new_with_proplist(s->context, "Music", &ours, NULL, p);
    pa_proplist_free(p);
    if (!s->stream) return false;
    pa_stream_set_state_callback(s->stream, on_stream, s);
    pa_stream_set_write_callback(s->stream, on_samples, s);
    pa_stream_set_moved_callback(s->stream, on_moved, s);
    pa_buffer_attr sizes = {
        .maxlength = (uint32_t)-1, .tlength = (uint32_t)pa_usec_to_bytes(AHEAD * 1000, &ours), .prebuf = 0,
        .minreq = (uint32_t)pa_usec_to_bytes(AHEAD * 1000 / 4, &ours), .fragsize = (uint32_t)-1,
    };
    if (!s->latency) s->latency = AHEAD * MS;
    return !pa_stream_connect_playback(s->stream, NULL, &sizes, PA_STREAM_ADJUST_LATENCY | PA_STREAM_AUTO_TIMING_UPDATE | PA_STREAM_INTERPOLATE_TIMING, NULL, NULL);
}

// The output went away under the music: pause, and keep what wasn't heard.
static void lost(struct sm_speaker *s) {
    if (s->playing && s->rendered) {
        s->playing = false;
        s->unplugged = true;
    }
    drop_stream(s, heard_by(s, now_ns()));
}

// One look at everything, and the next thing done.
static void step(struct sm_speaker *s) {
    if (s->closing) return;
    uint64_t now = now_ns();

    // 1. Is the server still there, and our output?
    int32_t why = s->context ? pa_context_errno(s->context) : PA_ERR_CONNECTIONREFUSED;
    bool failed = false;
    if (s->stream && !PA_STREAM_IS_GOOD(pa_stream_get_state(s->stream))) {
        drop_stream(s, heard_by(s, now));
        failed = true;
    }
    if (!s->context || !PA_CONTEXT_IS_GOOD(pa_context_get_state(s->context))) {
        // The server went, or was started anew. That is no unplugging: we look for the next one.
        if (s->stream) drop_stream(s, heard_by(s, now));
        failed = true;
    }
    if (s->gone) lost(s);
    if (s->old_sink != PA_INVALID_INDEX && now - s->moved_at >= DOUBT) s->old_sink = PA_INVALID_INDEX;

    // 2. Play, if that is the wish.
    if (s->playing && !s->running) {
        s->idle_since = 0;
        if (!s->tries_since) s->tries_since = now;
        if (!failed && pa_context_get_state(s->context) == PA_CONTEXT_READY) {
            if (!s->listening) listen_to(s);
            if (!s->stream) failed = !open_stream(s);
            else if (pa_stream_get_state(s->stream) == PA_STREAM_READY) {
                s->running = true;
                s->tries_since = 0;
                s->sink = pa_stream_get_device_index(s->stream);
                ask_sink(s);
                return;
            }
        }
        if (now - s->tries_since >= TRIES) {
            s->error = why ? why : PA_ERR_TIMEOUT;
            s->playing = false;
            s->tries_since = 0;
            drop_stream(s, heard_by(s, now));
        } else if (failed) {
            if (s->stream) drop_stream(s, heard_by(s, now));
            if (!s->context || !PA_CONTEXT_IS_GOOD(pa_context_get_state(s->context))) {
                // The timer belongs to the loop, not to the server's line: `again` works on a new one, too.
                drop_context(s);
                open_context(s);
            }
            if (s->context) again(s, TRY);
            return;
        } else {
            again(s, TRIES - (now - s->tries_since) + MS);
            return;
        }
    }
    if (s->playing) return;
    s->tries_since = 0;

    // 3. Paused: let the fade reach the ear, then let the output go.
    if (s->stream) {
        if (!s->idle_since) s->idle_since = now;
        uint64_t nap = NAP + s->latency, waited = now - s->idle_since;
        if (s->running && waited < nap) {
            again(s, nap - waited);
            return;
        }
        drop_stream(s, heard_by(s, now));
    }
    // No callback to do it: drop what was flushed here.
    if (s->dropped != s->flushed) go_back(s, s->flushed);
}

static void on_line(pa_context *c, void *with) {
    (void)c;
    struct sm_speaker *s = with;
    pa_threaded_mainloop_signal(s->loop, 0);
}

int32_t sm_speaker_connect(struct sm_speaker *s) {
    s->loop = pa_threaded_mainloop_new();
    if (!s->loop) return PA_ERR_INTERNAL;
    pa_threaded_mainloop_set_name(s->loop, "bloodify-sound");
    int32_t e = 0;
    if (!open_context(s) || pa_threaded_mainloop_start(s->loop)) e = PA_ERR_CONNECTIONREFUSED;
    if (e) {
        drop_context(s);
        pa_threaded_mainloop_free(s->loop);
        s->loop = NULL;
        return e;
    }
    pa_threaded_mainloop_lock(s->loop);
    pa_context_set_state_callback(s->context, on_line, s);
    pa_context_state_t at;
    while (PA_CONTEXT_IS_GOOD(at = pa_context_get_state(s->context)) && at != PA_CONTEXT_READY) pa_threaded_mainloop_wait(s->loop);
    if (at != PA_CONTEXT_READY) e = pa_context_errno(s->context) ? pa_context_errno(s->context) : PA_ERR_CONNECTIONREFUSED;
    else {
        pa_context_set_state_callback(s->context, on_context, s);
        listen_to(s);
        s->sink = PA_INVALID_INDEX;
        s->latency = AHEAD * MS;
        s->wake = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
        pa_mainloop_api *a = pa_threaded_mainloop_get_api(s->loop);
        s->news = a->io_new(a, s->wake, PA_IO_EVENT_INPUT, on_wish, s);
        s->timer = pa_context_rttime_new(s->context, pa_rtclock_now() + 3600ull * 1000000, on_timer, s);
    }
    pa_threaded_mainloop_unlock(s->loop);
    if (e) {
        pa_threaded_mainloop_stop(s->loop);
        drop_context(s);
        pa_threaded_mainloop_free(s->loop);
        s->loop = NULL;
    }
    return e;
}

void sm_speaker_free(struct sm_speaker *s) {
    if (!s) return;
    if (s->loop) {
        s->playing = false;
        // A fade, not a click, if it was playing: until it has left the server, too.
        for (int i = 0; i < 6 && s->running && !s->quiet; i++) usleep(10000);
        if (s->running) usleep((useconds_t)(s->latency / 1000 < 150000 ? s->latency / 1000 : 150000));
        s->closing = true;
        pa_threaded_mainloop_lock(s->loop);
        pa_mainloop_api *a = pa_threaded_mainloop_get_api(s->loop);
        if (s->news) a->io_free(s->news);
        if (s->timer) a->time_free(s->timer);
        drop_stream(s, s->floor);
        drop_context(s);
        pa_threaded_mainloop_unlock(s->loop);
        pa_threaded_mainloop_stop(s->loop);
        pa_threaded_mainloop_free(s->loop);
        close(s->wake);
    }
    free(s->ring);
    free(s);
}
