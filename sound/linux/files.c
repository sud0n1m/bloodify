// Sound files through FFmpeg's libraries, as stereo f32 at 44.1 kHz: what mac/files.c does through Core Audio.
//
// The libraries are loaded when the first file is opened, by the very version this was compiled for. So a system whose
// FFmpeg moved on still starts the app and plays Spotify's songs; it only refuses files until the app is built again.
//
// Every place in a file is counted in its own samples from the first packet on, encoder's delay included (`raw`). For what
// can't be found by arithmetic all packets are looked at once when the file is opened, without decoding them.
#include "sound_mac.h"
#include <dlfcn.h>
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libavutil/intreadwrite.h>
#include <libavutil/opt.h>
#include <libswresample/swresample.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define RATE 44100
#define MOST_CHANNELS 64
#define BLOCK 4096
// Read again and thrown away before the frame asked for, so that the resampler's filter is full.
#define RUN_UP 4096

// ---- the libraries

#define FORMAT_CALLS(X) X(avformat_open_input) X(avformat_find_stream_info) X(av_find_best_stream) X(av_read_frame) X(av_seek_frame) X(avformat_close_input)
#define CODEC_CALLS(X) X(avcodec_alloc_context3) X(avcodec_parameters_to_context) X(avcodec_open2) X(avcodec_send_packet) \
    X(avcodec_receive_frame) X(avcodec_flush_buffers) X(avcodec_free_context) X(av_packet_alloc) X(av_packet_free) X(av_packet_unref) X(av_packet_get_side_data)
#define UTIL_CALLS(X) X(av_frame_alloc) X(av_frame_free) X(av_frame_unref) X(av_opt_set_int) X(av_opt_set_double) X(av_channel_layout_default) \
    X(av_channel_layout_channel_from_index) X(av_log_set_level) X(av_dict_set) X(av_dict_free) X(av_rescale_q)
#define RESAMPLE_CALLS(X) X(swr_alloc_set_opts2) X(swr_init) X(swr_convert) X(swr_free) X(swr_close)

#define DECLARE(f) static __typeof__(&f) p_##f;
FORMAT_CALLS(DECLARE) CODEC_CALLS(DECLARE) UTIL_CALLS(DECLARE) RESAMPLE_CALLS(DECLARE)

static bool loaded;

static void *library(const char *name, int version) {
    char at[64];
    snprintf(at, sizeof at, "lib%s.so.%d", name, version);
    void *l = dlopen(at, RTLD_NOW | RTLD_LOCAL);
    if (!l) fprintf(stderr, "bloodify: no local files: %s\n", dlerror());
    return l;
}
static void load(void) {
    void *util = library("avutil", LIBAVUTIL_VERSION_MAJOR);
    void *codec = util ? library("avcodec", LIBAVCODEC_VERSION_MAJOR) : NULL;
    void *format = codec ? library("avformat", LIBAVFORMAT_VERSION_MAJOR) : NULL;
    void *resample = format ? library("swresample", LIBSWRESAMPLE_VERSION_MAJOR) : NULL;
    if (!resample) return;
    bool ok = true;
#define FROM(l, f) ok = (p_##f = (__typeof__(&f))dlsym(l, #f)) && ok;
#define F(f) FROM(format, f)
#define C(f) FROM(codec, f)
#define U(f) FROM(util, f)
#define R(f) FROM(resample, f)
    FORMAT_CALLS(F) CODEC_CALLS(C) UTIL_CALLS(U) RESAMPLE_CALLS(R)
    if (ok) p_av_log_set_level(AV_LOG_QUIET);
    loaded = ok;
}

// ---- a file

struct packet { int64_t raw, pts, at; }; // its first sample, and how the file finds it: by time or by byte

struct sm_file {
    AVFormatContext *format;
    AVCodecContext *codec;
    SwrContext *resampler; // only when the file has another rate than ours
    AVPacket *packet;
    AVFrame *frame;
    int stream, rate, channels;
    int64_t skip;          // raw samples before the first that is to be heard
    int64_t native;        // samples to be heard
    int64_t length, at;    // in frames of ours
    int64_t our_step, native_step; // after this many frames of ours, `native_step` whole ones of the file have gone by
    struct packet *packets; // none for files whose times are exact by themselves
    size_t packet_count;
    bool by_byte;          // its times are guesses: packets are found by where they lie
    int run_up;            // packets to decode before the one asked for, for decoders that remember
    float mix[MOST_CHANNELS][2];

    // Reading:
    bool found;            // since the last seek it is known which packet came
    bool drained, resampler_drained;
    int error;             // why it ended early
    int64_t next_raw;      // of the next packet
    int64_t want_raw;      // the next sample that is to leave the decoder
    float *samples;        // decoded, mixed, at the file's rate
    size_t have, used, room;
    float *ours;           // resampled and not given out yet
    size_t ours_have, ours_used, ours_room;
};

static int64_t gcd(int64_t a, int64_t b) {
    while (b) { int64_t t = a % b; a = b; b = t; }
    return a;
}

// How loud each speaker of a surround file is on our left and right.
static void speaker(enum AVChannel c, float *l, float *r) {
    const float half = 0.70710678f;
    switch (c) {
    case AV_CHAN_FRONT_LEFT: case AV_CHAN_STEREO_LEFT: *l = 1; break;
    case AV_CHAN_FRONT_RIGHT: case AV_CHAN_STEREO_RIGHT: *r = 1; break;
    case AV_CHAN_FRONT_CENTER: *l = *r = half; break;
    case AV_CHAN_BACK_LEFT: case AV_CHAN_SIDE_LEFT: case AV_CHAN_SURROUND_DIRECT_LEFT:
    case AV_CHAN_FRONT_LEFT_OF_CENTER: case AV_CHAN_WIDE_LEFT: *l = half; break;
    case AV_CHAN_BACK_RIGHT: case AV_CHAN_SIDE_RIGHT: case AV_CHAN_SURROUND_DIRECT_RIGHT:
    case AV_CHAN_FRONT_RIGHT_OF_CENTER: case AV_CHAN_WIDE_RIGHT: *r = half; break;
    case AV_CHAN_BACK_CENTER: *l = *r = 0.5f; break;
    default: break; // the deep-effects channel and what we don't know
    }
}

static void plan_mix(struct sm_file *f, const AVChannelLayout *layout) {
    if (f->channels == 1) { f->mix[0][0] = f->mix[0][1] = 1; return; }
    float total[2] = {0, 0};
    if (f->channels > 2) for (int c = 0; c < f->channels; c++) {
        speaker(p_av_channel_layout_channel_from_index(layout, (unsigned)c), &f->mix[c][0], &f->mix[c][1]);
        total[0] += f->mix[c][0];
        total[1] += f->mix[c][1];
    }
    if (total[0] == 0 || total[1] == 0) {
        // Stereo, or no layout: the first two are nearly always left and right.
        memset(f->mix, 0, sizeof f->mix);
        f->mix[0][0] = f->mix[1][1] = 1;
        return;
    }
    // Quieter, so that all speakers at once can't pass full scale.
    float most = total[0] > total[1] ? total[0] : total[1];
    for (int c = 0; c < f->channels; c++) { f->mix[c][0] /= most; f->mix[c][1] /= most; }
}

static bool is_pcm(enum AVCodecID c) { return c >= AV_CODEC_ID_FIRST_AUDIO && c < AV_CODEC_ID_ADPCM_IMA_QT; }

// How many packets before the one asked for a decoder has to see until it gives the same as if it had seen them all.
static int memory_of(enum AVCodecID c) {
    switch (c) {
    case AV_CODEC_ID_FLAC: case AV_CODEC_ID_ALAC: case AV_CODEC_ID_APE: case AV_CODEC_ID_WAVPACK: case AV_CODEC_ID_TTA: return 0;
    case AV_CODEC_ID_MP3: case AV_CODEC_ID_MP2: case AV_CODEC_ID_MP1: return 24; // bits may lie several packets back
    default: return 12;
    }
}

static uint32_t letters(enum AVCodecID c) {
    switch (c) {
    case AV_CODEC_ID_MP3: return 0x2E6D7033;
    case AV_CODEC_ID_AAC: return 0x61616320;
    case AV_CODEC_ID_ALAC: return 0x616C6163;
    case AV_CODEC_ID_FLAC: return 0x666C6163;
    default: return is_pcm(c) ? 0x6C70636D : 0x3F3F3F3F;
    }
}

static AVStream *stream_of(struct sm_file *f) { return f->format->streams[f->stream]; }
static int64_t in_samples(struct sm_file *f, int64_t t) { return p_av_rescale_q(t, stream_of(f)->time_base, (AVRational){1, f->rate}); }

// Looks at every packet: where it lies, how many samples it holds, and how many of all are the encoder's padding.
static int look_through(struct sm_file *f) {
    size_t room = 0;
    int64_t raw = 0, end_padding = 0;
    int e;
    while (!(e = p_av_read_frame(f->format, f->packet))) {
        AVPacket *p = f->packet;
        if (p->stream_index == f->stream) {
            if (f->packet_count == room) {
                struct packet *more = realloc(f->packets, (room = room * 2 + 1024) * sizeof *more);
                if (!more) { p_av_packet_unref(p); return AVERROR(ENOMEM); }
                f->packets = more;
            }
            f->packets[f->packet_count++] = (struct packet){raw, p->pts, p->pos};
            size_t size = 0;
            const uint8_t *d = p_av_packet_get_side_data(p, AV_PKT_DATA_SKIP_SAMPLES, &size);
            if (d && size >= 8) {
                if (raw == f->skip) f->skip += AV_RL32(d); // also over several packets
                end_padding = AV_RL32(d + 4);
            }
            raw += in_samples(f, p->duration);
        }
        p_av_packet_unref(p);
    }
    f->native = raw - f->skip - end_padding;
    return e == AVERROR_EOF || f->packet_count ? 0 : e;
}

static void from_the_start(struct sm_file *f) {
    f->have = f->used = f->ours_have = f->ours_used = 0;
    f->drained = f->resampler_drained = false;
    f->error = 0;
}

static int set_up(struct sm_file *f, struct sm_file_info *info) {
    int e = p_avformat_find_stream_info(f->format, NULL);
    if (e < 0) return e;
    const AVCodec *codec = NULL;
    f->stream = p_av_find_best_stream(f->format, AVMEDIA_TYPE_AUDIO, -1, -1, &codec, 0);
    if (f->stream < 0 || !codec) return AVERROR_DECODER_NOT_FOUND;
    for (unsigned i = 0; i < f->format->nb_streams; i++)
        if ((int)i != f->stream) f->format->streams[i]->discard = AVDISCARD_ALL;
    AVStream *st = stream_of(f);
    AVCodecParameters *par = st->codecpar;
    f->rate = par->sample_rate;
    f->channels = par->ch_layout.nb_channels;
    if (f->rate < 1000 || f->rate > 1000000 || f->channels < 1 || f->channels > MOST_CHANNELS) return AVERROR_INVALIDDATA;

    f->codec = p_avcodec_alloc_context3(codec);
    f->packet = p_av_packet_alloc();
    f->frame = p_av_frame_alloc();
    if (!f->codec || !f->packet || !f->frame) return AVERROR(ENOMEM);
    if ((e = p_avcodec_parameters_to_context(f->codec, par)) < 0) return e;
    f->codec->pkt_timebase = (AVRational){1, f->rate}; // we write our own count into the packets
    f->codec->flags2 |= AV_CODEC_FLAG2_SKIP_MANUAL;    // and take the padding off ourselves
    f->codec->thread_count = 1;
    if ((e = p_avcodec_open2(f->codec, codec, NULL)) < 0) return e;

    bool exact = (is_pcm(par->codec_id) || par->codec_id == AV_CODEC_ID_FLAC) && st->duration > 0 && st->time_base.num == 1 &&
                 st->time_base.den == f->rate && (st->start_time == 0 || st->start_time == AV_NOPTS_VALUE);
    if (exact) f->native = st->duration;
    else {
        if ((e = look_through(f)) < 0) return e;
        f->run_up = memory_of(par->codec_id);
        f->by_byte = !strcmp(f->format->iformat->name, "mp3") || !strcmp(f->format->iformat->name, "aac");
    }
    if (f->native <= 0) return AVERROR_INVALIDDATA;

    if (f->rate != RATE) {
        AVChannelLayout two;
        p_av_channel_layout_default(&two, 2);
        e = p_swr_alloc_set_opts2(&f->resampler, &two, AV_SAMPLE_FMT_FLT, RATE, &two, AV_SAMPLE_FMT_FLT, f->rate, 0, NULL);
        if (e < 0) return e;
        p_av_opt_set_int(f->resampler, "filter_size", 256, 0);
        p_av_opt_set_int(f->resampler, "phase_shift", 14, 0);
        p_av_opt_set_double(f->resampler, "cutoff", 0.95, 0);
        if ((e = p_swr_init(f->resampler)) < 0) return e;
    }
    int64_t d = gcd(f->rate, RATE);
    f->our_step = RATE / d;
    f->native_step = f->rate / d;
    f->length = (int64_t)((double)f->native * RATE / f->rate + 0.999999);
    plan_mix(f, &par->ch_layout);
    f->want_raw = f->skip;
    if (!exact && (e = sm_file_seek(f, 0))) return AVERROR_INVALIDDATA;

    info->frames = (uint64_t)f->length;
    info->rate = f->rate;
    info->channels = (uint32_t)f->channels;
    info->format = letters(par->codec_id);
    int bits = par->bits_per_raw_sample ? par->bits_per_raw_sample : par->bits_per_coded_sample;
    bool whole = is_pcm(par->codec_id) || !memory_of(par->codec_id);
    info->bits = whole && bits > 0 ? (uint32_t)bits : 0;
    int64_t rate = par->bit_rate > 0 ? par->bit_rate : f->format->bit_rate;
    info->bit_rate = rate > 0 ? (uint32_t)rate : 0;
    return 0;
}

int32_t sm_file_open(const uint8_t *path, size_t len, struct sm_file_info *info, struct sm_file **out) {
    *out = NULL;
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    char *name = malloc(len + 6);
    if (!name) return -ENOMEM;
    memcpy(name, "file:", 5); // or a name like "http:.." would be more than a name
    memcpy(name + 5, path, len);
    name[len + 5] = 0;
    if (access(name + 5, R_OK)) { free(name); return SM_NO_ENTRY; }
    pthread_once(&once, load);
    struct sm_file *f = loaded ? calloc(1, sizeof *f) : NULL;
    if (!f) { free(name); return -ENOSYS; }
    // Sound only, and nothing that leads out of the file: a list of songs may name addresses.
    AVDictionary *manners = NULL;
    p_av_dict_set(&manners, "protocol_whitelist", "file", 0);
    p_av_dict_set(&manners, "format_whitelist", "mp3,aac,flac,wav,w64,aiff,caf,au,mov,ogg,matroska,ape,wv,tta,ac3,eac3,asf,dsf,amr", 0);
    int e = p_avformat_open_input(&f->format, name, NULL, &manners);
    p_av_dict_free(&manners);
    free(name);
    if (e >= 0) e = set_up(f, info);
    if (e < 0) { sm_file_close(f); return e; }
    *out = f;
    return 0;
}

void sm_file_close(struct sm_file *f) {
    if (!f) return;
    if (f->resampler) p_swr_free(&f->resampler);
    if (f->codec) p_avcodec_free_context(&f->codec);
    if (f->packet) p_av_packet_free(&f->packet);
    if (f->frame) p_av_frame_free(&f->frame);
    if (f->format) p_avformat_close_input(&f->format);
    free(f->packets);
    free(f->samples);
    free(f->ours);
    free(f);
}

// Room for `n` more stereo frames behind those in a buffer; what was used of it goes.
static float *room_for(float **b, size_t *have, size_t *used, size_t *room, size_t n) {
    if (*used) {
        memmove(*b, *b + 2 * *used, (*have - *used) * 8);
        *have -= *used;
        *used = 0;
    }
    if (*have + n > *room) {
        size_t bigger = (*have + n) * 2;
        float *more = realloc(*b, bigger * 8);
        if (!more) return NULL;
        *b = more, *room = bigger;
    }
    return *b + 2 * *have;
}

static float one(const uint8_t *p, enum AVSampleFormat f, size_t i) {
    switch (f) {
    case AV_SAMPLE_FMT_U8: case AV_SAMPLE_FMT_U8P: return (float)(p[i] - 128) * (1.0f / 128);
    case AV_SAMPLE_FMT_S16: case AV_SAMPLE_FMT_S16P: return (float)((const int16_t *)p)[i] * (1.0f / 32768);
    case AV_SAMPLE_FMT_S32: case AV_SAMPLE_FMT_S32P: return (float)((const int32_t *)p)[i] * (1.0f / 2147483648.0f);
    case AV_SAMPLE_FMT_FLT: case AV_SAMPLE_FMT_FLTP: return ((const float *)p)[i];
    case AV_SAMPLE_FMT_DBL: case AV_SAMPLE_FMT_DBLP: return (float)((const double *)p)[i];
    case AV_SAMPLE_FMT_S64: case AV_SAMPLE_FMT_S64P: return (float)((double)((const int64_t *)p)[i] / 9223372036854775808.0);
    default: return 0;
    }
}

// Takes from a decoded frame what is wanted, mixed to stereo. A hole in the file becomes silence, so that all behind it
// stays in its place.
static int take_frame(struct sm_file *f) {
    AVFrame *a = f->frame;
    int channels = a->ch_layout.nb_channels;
    int64_t raw = a->pts == AV_NOPTS_VALUE ? f->want_raw : a->pts, end = f->skip + f->native;
    int64_t from = f->want_raw > raw ? f->want_raw - raw : 0, to = a->nb_samples;
    if (raw + to > end) to = end - raw;
    if (from >= to) return 0;
    int64_t hole = raw > f->want_raw ? raw - f->want_raw : 0;
    if (hole > 10 * (int64_t)f->rate) return AVERROR_INVALIDDATA;
    float *out = room_for(&f->samples, &f->have, &f->used, &f->room, (size_t)(hole + to - from));
    if (!out) return AVERROR(ENOMEM);
    memset(out, 0, (size_t)hole * 8);
    out += 2 * hole;
    bool planar = a->format >= AV_SAMPLE_FMT_U8P && a->format != AV_SAMPLE_FMT_S64;
    bool same = channels == f->channels;
    for (int64_t i = from; i < to; i++, out += 2) {
        float l = 0, r = 0;
        for (int c = 0; c < channels && c < MOST_CHANNELS; c++) {
            float x = planar ? one(a->extended_data[c], a->format, (size_t)i) : one(a->extended_data[0], a->format, (size_t)(i * channels + c));
            if (f->channels == 2 && same) { if (c) r = x; else l = x; continue; }
            if (same ? f->mix[c][0] != 0 : c == 0) l += same ? x * f->mix[c][0] : x;
            if (same ? f->mix[c][1] != 0 : c == (channels > 1)) r += same ? x * f->mix[c][1] : x;
        }
        out[0] = l, out[1] = r;
    }
    f->have += (size_t)(hole + to - from);
    f->want_raw = raw + to;
    return 0;
}

// The number of the packet that just came. Only the first after a seek has to be looked up.
static int64_t place_of(struct sm_file *f, const AVPacket *p) {
    if (!f->packets) return p->pts == AV_NOPTS_VALUE ? f->next_raw : in_samples(f, p->pts);
    if (f->found) return f->next_raw;
    for (size_t lo = 0, hi = f->packet_count; lo < hi;) {
        size_t mid = (lo + hi) / 2;
        const struct packet *q = &f->packets[mid];
        bool by_time = q->pts != AV_NOPTS_VALUE && p->pts != AV_NOPTS_VALUE && !f->by_byte;
        int64_t a = by_time ? q->pts : q->at, b = by_time ? p->pts : p->pos;
        if (a == b) { f->found = true; return q->raw; }
        if (a < b) lo = mid + 1; else hi = mid;
    }
    return INT64_MIN; // not one we saw: a wrong start in the middle of something
}

// Decodes until there are samples, or none come any more.
static int decode(struct sm_file *f) {
    while (f->have == f->used && !f->drained) {
        int e = p_avcodec_receive_frame(f->codec, f->frame);
        if (!e) {
            e = take_frame(f);
            p_av_frame_unref(f->frame);
            if (e) return e;
            if (f->want_raw >= f->skip + f->native) f->drained = true;
            continue;
        }
        if (e != AVERROR(EAGAIN)) { f->drained = true; break; }
        e = p_av_read_frame(f->format, f->packet);
        if (e) {
            if (e != AVERROR_EOF) f->error = e;
            p_avcodec_send_packet(f->codec, NULL);
            continue;
        }
        if (f->packet->stream_index == f->stream) {
            int64_t raw = place_of(f, f->packet);
            if (raw != INT64_MIN) {
                f->next_raw = raw + in_samples(f, f->packet->duration);
                f->packet->pts = f->packet->dts = raw;
                // What it can't decode leaves a hole.
                p_avcodec_send_packet(f->codec, f->packet);
            }
        }
        p_av_packet_unref(f->packet);
    }
    return 0;
}

static int resample(struct sm_file *f) {
    while (f->ours_have == f->ours_used && !f->resampler_drained) {
        int e = decode(f);
        if (e) return e;
        size_t n = f->have - f->used;
        if (n > BLOCK) n = BLOCK;
        size_t cap = (size_t)((double)(n + 1024) * RATE / f->rate) + 1024;
        float *out = room_for(&f->ours, &f->ours_have, &f->ours_used, &f->ours_room, cap);
        if (!out) return AVERROR(ENOMEM);
        const uint8_t *in = (const uint8_t *)(f->samples + 2 * f->used);
        uint8_t *to = (uint8_t *)out;
        int got = p_swr_convert(f->resampler, &to, (int)cap, n ? &in : NULL, (int)n);
        if (got < 0) return got;
        f->used += n;
        f->ours_have += (size_t)got;
        if (!n && !got) f->resampler_drained = true;
    }
    return 0;
}

// Reads whole frames of ours; `out` may be NULL to skip them.
static int64_t pull(struct sm_file *f, float *out, int64_t want) {
    int64_t done = 0;
    if (want > f->length - f->at) want = f->length - f->at;
    while (done < want) {
        int e = f->resampler ? resample(f) : decode(f);
        if (e) return done ? done : e;
        float *from = f->resampler ? f->ours : f->samples;
        size_t *used = f->resampler ? &f->ours_used : &f->used;
        size_t have = (f->resampler ? f->ours_have : f->have) - *used;
        if (!have) {
            // The resampler's last frame or two are a guess at what comes after the end.
            if (f->resampler && !f->error && f->want_raw >= f->skip + f->native && want - done <= 4 && f->at + want == f->length) {
                if (out) memset(out + 2 * done, 0, (size_t)(want - done) * 8);
                done = want;
            } else if (f->error && !done) return f->error < 0 ? f->error : -f->error;
            break;
        }
        int64_t n = want - done < (int64_t)have ? want - done : (int64_t)have;
        if (out) memcpy(out + 2 * done, from + 2 * *used, (size_t)n * 8);
        *used += (size_t)n;
        done += n;
    }
    f->at += done;
    return done;
}

int64_t sm_file_read(struct sm_file *f, float *out, size_t samples) { return pull(f, out, (int64_t)(samples / 2)); }

int32_t sm_file_seek(struct sm_file *f, uint64_t to) {
    int64_t frame = to > (uint64_t)f->length ? f->length : (int64_t)to;
    int64_t from = frame, native = frame;
    if (f->resampler) {
        from = frame > RUN_UP ? frame - RUN_UP : 0;
        from -= from % f->our_step;
        native = from / f->our_step * f->native_step;
    }
    int64_t raw = f->skip + native;
    from_the_start(f);
    if (frame == f->length) {
        f->at = frame;
        f->drained = f->resampler_drained = true;
        return 0;
    }
    int e = -1;
    if (!f->packets) {
        // FLAC has no table of its blocks: near the end the search may find none, and one before it will do.
        for (int64_t back = 0; e < 0 && back < 64 * (int64_t)f->rate; back = back * 2 + f->rate)
            e = p_av_seek_frame(f->format, f->stream, raw > back ? raw - back : 0, AVSEEK_FLAG_BACKWARD);
    } else {
        size_t lo = 0, hi = f->packet_count;
        while (hi - lo > 1) {
            size_t mid = (lo + hi) / 2;
            if (f->packets[mid].raw <= raw) lo = mid; else hi = mid;
        }
        lo = lo > (size_t)f->run_up ? lo - (size_t)f->run_up : 0;
        const struct packet *p = &f->packets[lo];
        f->found = false;
        bool by_time = p->pts != AV_NOPTS_VALUE && !f->by_byte;
        e = by_time ? p_av_seek_frame(f->format, f->stream, p->pts, AVSEEK_FLAG_BACKWARD) : p_av_seek_frame(f->format, f->stream, p->at, AVSEEK_FLAG_BYTE);
    }
    if (e < 0) return e;
    p_avcodec_flush_buffers(f->codec);
    if (f->resampler) {
        p_swr_close(f->resampler);
        if ((e = p_swr_init(f->resampler)) < 0) return e;
    }
    f->want_raw = f->next_raw = raw;
    f->at = from;
    if (frame > from) {
        int64_t n = pull(f, NULL, frame - from);
        if (n < 0) return (int32_t)n;
    }
    f->at = frame;
    return 0;
}
