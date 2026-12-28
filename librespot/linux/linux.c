// What librespot asks of Linux, call for call what mac/mac.m asks of macOS: HTTPS and WebSockets through libcurl, one secret
// in the desktop's keyring (the Secret Service, through libsecret), a folder of songs, the system's version.
// Every call takes plain bytes; a request is a handle that its owner must drop.
#define _GNU_SOURCE
#include <ctype.h>
#include <curl/curl.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <libsecret/secret.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/eventfd.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/utsname.h>
#include <time.h>
#include <unistd.h>

static int64_t now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}
static void *must(void *p) {
    if (!p) abort();
    return p;
}
static char *text(const uint8_t *p, size_t n) {
    char *s = must(malloc(n + 1));
    if (n) memcpy(s, p, n);
    s[n] = 0;
    return s;
}
static size_t give(const char *s, uint8_t *out, size_t cap) {
    size_t n = s ? strlen(s) : 0;
    if (n > cap) return 0;
    if (n) memcpy(out, s, n);
    return n;
}
static void timed_cond(pthread_cond_t *c) {
    pthread_condattr_t a;
    pthread_condattr_init(&a);
    pthread_condattr_setclock(&a, CLOCK_MONOTONIC);
    pthread_cond_init(c, &a);
    pthread_condattr_destroy(&a);
}
static struct timespec after(uint32_t ms) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    t.tv_sec += ms / 1000;
    t.tv_nsec += (long)(ms % 1000) * 1000000;
    if (t.tv_nsec >= 1000000000) t.tv_sec++, t.tv_nsec -= 1000000000;
    return t;
}
static void worker(void *(*run)(void *), void *with) {
    pthread_t t;
    pthread_attr_t a;
    pthread_attr_init(&a);
    pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
    if (pthread_create(&t, &a, run, with)) abort();
    pthread_attr_destroy(&a);
}

// A buffer that grows.
typedef struct { uint8_t *p; size_t n, room; } Bytes;
static void add(Bytes *b, const void *p, size_t n) {
    if (b->n + n > b->room) {
        b->room = (b->n + n) * 2 + 256;
        b->p = must(realloc(b->p, b->room));
    }
    if (n) memcpy(b->p + b->n, p, n);
    b->n += n;
}

// ---- HTTPS. One thread drives every request; its connections are kept and shared.

typedef struct Request {
    struct Request *next;
    pthread_mutex_t lock;
    pthread_cond_t bell;
    CURL *easy;
    struct curl_slist *headers;
    uint8_t *body;
    Bytes data; // what came and was not taken yet, from `taken` on
    size_t taken;
    Bytes answer; // the headers of the answer
    int32_t status;
    const char *why;
    bool done;
    uint32_t silent_ms;
    int64_t heard;
    curl_off_t so_far;
    bool changes; // asks for a change: it goes out once and never again by itself
    bool sent, again;
    _Atomic bool dropped;
    _Atomic int held; // by its owner and by the thread
} Request;

static _Atomic int64_t under_way;
static CURLM *multi;
static Request *fresh; // started, and not yet seen by the thread
static pthread_mutex_t fresh_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_once_t curl_once = PTHREAD_ONCE_INIT;

static void let_go(Request *q) {
    if (atomic_fetch_sub(&q->held, 1) != 1) return;
    curl_easy_cleanup(q->easy);
    curl_slist_free_all(q->headers);
    free(q->body);
    free(q->data.p);
    free(q->answer.p);
    pthread_cond_destroy(&q->bell);
    pthread_mutex_destroy(&q->lock);
    free(q);
}

static void ended(Request *q, CURLcode r) {
    pthread_mutex_lock(&q->lock);
    // curl's own sentence for the code; never the address, which may hold a pass.
    if (r != CURLE_OK) q->why = r != CURLE_ABORTED_BY_CALLBACK ? curl_easy_strerror(r) : q->again ? "the connection was lost" : "it was silent for too long";
    q->done = true;
    under_way--;
    pthread_cond_broadcast(&q->bell);
    pthread_mutex_unlock(&q->lock);
    let_go(q);
}

static void *drive(void *none) {
    (void)none;
    pthread_setname_np(pthread_self(), "bloodify-web");
    for (;;) {
        pthread_mutex_lock(&fresh_lock);
        Request *q = fresh;
        fresh = NULL;
        pthread_mutex_unlock(&fresh_lock);
        while (q) {
            Request *next = q->next;
            q->heard = now_ms();
            if (curl_multi_add_handle(multi, q->easy)) ended(q, CURLE_FAILED_INIT);
            q = next;
        }
        int running, left;
        curl_multi_perform(multi, &running);
        for (CURLMsg *m; (m = curl_multi_info_read(multi, &left));) {
            if (m->msg != CURLMSG_DONE) continue;
            CURL *e = m->easy_handle;
            CURLcode r = m->data.result;
            Request *it = NULL;
            curl_easy_getinfo(e, CURLINFO_PRIVATE, (char **)&it);
            curl_multi_remove_handle(multi, e);
            ended(it, r);
        }
        // The callbacks that look at the time run at least this often while something is under way.
        curl_multi_poll(multi, NULL, 0, running ? 250 : 60000, NULL);
    }
    return NULL;
}

static void curl_begin(void) {
    curl_global_init(CURL_GLOBAL_DEFAULT);
    multi = must(curl_multi_init());
    curl_multi_setopt(multi, CURLMOPT_PIPELINING, CURLPIPE_MULTIPLEX);
    curl_multi_setopt(multi, CURLMOPT_MAX_HOST_CONNECTIONS, 8L);
    worker(drive, NULL);
}

static size_t on_data(char *p, size_t one, size_t n, void *with) {
    Request *q = with;
    n *= one;
    pthread_mutex_lock(&q->lock);
    add(&q->data, p, n);
    pthread_cond_broadcast(&q->bell);
    pthread_mutex_unlock(&q->lock);
    return n;
}

static size_t on_header(char *p, size_t one, size_t n, void *with) {
    Request *q = with;
    n *= one;
    pthread_mutex_lock(&q->lock);
    if (n > 5 && !strncmp(p, "HTTP/", 5)) {
        // The answer to the request itself, not to a proxy or "100 Continue" before it.
        q->answer.n = 0;
        q->status = 0;
    } else if (n <= 2) {
        long s = 0;
        curl_easy_getinfo(q->easy, CURLINFO_RESPONSE_CODE, &s);
        if (s >= 200) q->status = (int32_t)s;
        pthread_cond_broadcast(&q->bell);
    } else add(&q->answer, p, n);
    pthread_mutex_unlock(&q->lock);
    return n;
}

static int on_progress(void *with, curl_off_t dt, curl_off_t dn, curl_off_t ut, curl_off_t un) {
    (void)dt, (void)ut;
    Request *q = with;
    if (q->dropped) return 1;
    int64_t now = now_ms();
    if (dn + un != q->so_far) {
        q->so_far = dn + un;
        q->heard = now;
    }
    return q->silent_ms && now - q->heard > q->silent_ms;
}

// Called right before a request goes out. When a kept connection ends without an answer, curl sends the request once more
// on a new one, whatever it asks for. The server may have done it the first time: so a change fails instead, and who asked
// for it looks at what became of it.
static int on_send(void *with, char *to, char *from, int to_port, int from_port) {
    (void)to, (void)from, (void)to_port, (void)from_port;
    Request *q = with;
    q->again = q->changes && q->sent;
    q->sent = true;
    return q->again ? CURL_PREREQFUNC_ABORT : CURL_PREREQFUNC_OK;
}

// Whether curl reads it as an address with a host, of one of these two kinds.
static bool good_address(const char *url, const char *plain, const char *safe) {
    CURLU *u = curl_url();
    char *scheme = NULL, *host = NULL;
    bool ok = u && !curl_url_set(u, CURLUPART_URL, url, CURLU_NON_SUPPORT_SCHEME) && !curl_url_get(u, CURLUPART_SCHEME, &scheme, 0) &&
              !curl_url_get(u, CURLUPART_HOST, &host, 0) && *host && (!strcasecmp(scheme, plain) || !strcasecmp(scheme, safe));
    curl_free(scheme);
    curl_free(host);
    curl_url_cleanup(u);
    return ok;
}

// Headers are lines of "Name: value". 0 when the address can not be read.
uint64_t bm_http_start(const uint8_t *method, size_t mn, const uint8_t *url, size_t un, const uint8_t *headers, size_t hn,
                       const uint8_t *body, size_t bn, uint32_t timeout_ms, int32_t gentle) {
    pthread_once(&curl_once, curl_begin);
    char *address = text(url, un);
    CURL *e = good_address(address, "http", "https") ? curl_easy_init() : NULL;
    if (!e) {
        free(address);
        return 0;
    }
    Request *q = must(calloc(1, sizeof *q));
    pthread_mutex_init(&q->lock, NULL);
    timed_cond(&q->bell);
    q->easy = e;
    q->silent_ms = timeout_ms;
    q->held = 2;
    curl_easy_setopt(e, CURLOPT_URL, address);
    free(address);
    curl_easy_setopt(e, CURLOPT_PRIVATE, q);
    curl_easy_setopt(e, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(e, CURLOPT_PROTOCOLS_STR, "http,https");
    curl_easy_setopt(e, CURLOPT_HTTP_VERSION, (long)CURL_HTTP_VERSION_2TLS);
    curl_easy_setopt(e, CURLOPT_PIPEWAIT, 1L);
    // A redirect is an answer like any other: the sign-in in the headers must not travel to another host.
    curl_easy_setopt(e, CURLOPT_FOLLOWLOCATION, 0L);
    curl_easy_setopt(e, CURLOPT_NETRC, (long)CURL_NETRC_IGNORED);
    curl_easy_setopt(e, CURLOPT_CONNECTTIMEOUT_MS, (long)(timeout_ms ? timeout_ms : 30000));
    curl_easy_setopt(e, CURLOPT_WRITEFUNCTION, on_data);
    curl_easy_setopt(e, CURLOPT_WRITEDATA, q);
    curl_easy_setopt(e, CURLOPT_HEADERFUNCTION, on_header);
    curl_easy_setopt(e, CURLOPT_HEADERDATA, q);
    curl_easy_setopt(e, CURLOPT_XFERINFOFUNCTION, on_progress);
    curl_easy_setopt(e, CURLOPT_XFERINFODATA, q);
    curl_easy_setopt(e, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(e, CURLOPT_PREREQFUNCTION, on_send);
    curl_easy_setopt(e, CURLOPT_PREREQDATA, q);
    if (gentle) curl_easy_setopt(e, CURLOPT_STREAM_WEIGHT, 1L);

    bool packs = true;
    char *all = text(headers, hn), *rest = NULL;
    for (char *l = strtok_r(all, "\n", &rest); l; l = strtok_r(NULL, "\n", &rest)) {
        char *colon = strstr(l, ": ");
        if (!colon || strchr(l, '\r')) continue;
        if (!strncasecmp(l, "Range:", 6) || !strncasecmp(l, "Accept-Encoding:", 16)) packs = false;
        if (colon[2]) q->headers = curl_slist_append(q->headers, l);
        else {
            // This is how curl wants a header without a value.
            colon[0] = ';', colon[1] = 0;
            q->headers = curl_slist_append(q->headers, l);
        }
    }
    free(all);
    q->headers = curl_slist_append(q->headers, "Expect:");
    curl_easy_setopt(e, CURLOPT_HTTPHEADER, q->headers);
    if (packs) curl_easy_setopt(e, CURLOPT_ACCEPT_ENCODING, "");

    char *verb = text(method, mn);
    bool sends = bn || !strcmp(verb, "POST") || !strcmp(verb, "PUT") || !strcmp(verb, "PATCH");
    if (sends) {
        q->body = (uint8_t *)text(body, bn);
        curl_easy_setopt(e, CURLOPT_POST, 1L);
        curl_easy_setopt(e, CURLOPT_POSTFIELDS, q->body);
        curl_easy_setopt(e, CURLOPT_POSTFIELDSIZE_LARGE, (curl_off_t)bn);
    }
    if (!strcmp(verb, "HEAD")) curl_easy_setopt(e, CURLOPT_NOBODY, 1L);
    else if (strcmp(verb, sends ? "POST" : "GET")) curl_easy_setopt(e, CURLOPT_CUSTOMREQUEST, verb);
    q->changes = strcmp(verb, "GET") && strcmp(verb, "HEAD");
    free(verb);

    under_way++;
    pthread_mutex_lock(&fresh_lock);
    Request **end = &fresh;
    while (*end) end = &(*end)->next;
    *end = q;
    pthread_mutex_unlock(&fresh_lock);
    curl_multi_wakeup(multi);
    return (uint64_t)(uintptr_t)q;
}

int64_t bm_http_under_way(void) { return under_way; }

// 0 running, 1 done, 2 failed. Bytes may still wait to be taken after the end.
int32_t bm_http_state(uint64_t h) {
    Request *q = (Request *)(uintptr_t)h;
    pthread_mutex_lock(&q->lock);
    int32_t s = !q->done ? 0 : q->why ? 2 : 1;
    pthread_mutex_unlock(&q->lock);
    return s;
}

// The status, 0 before the answer began.
int32_t bm_http_status(uint64_t h) {
    Request *q = (Request *)(uintptr_t)h;
    pthread_mutex_lock(&q->lock);
    int32_t s = q->status;
    pthread_mutex_unlock(&q->lock);
    return s;
}

size_t bm_http_header(uint64_t h, const uint8_t *name, size_t nn, uint8_t *out, size_t cap) {
    Request *q = (Request *)(uintptr_t)h;
    size_t n = 0;
    bool any = false;
    pthread_mutex_lock(&q->lock);
    if (q->status) for (size_t i = 0; i < q->answer.n;) {
        const char *l = (const char *)q->answer.p + i;
        const char *end = memchr(l, '\n', q->answer.n - i);
        size_t len = end ? (size_t)(end - l) : q->answer.n - i;
        i += len + 1;
        if (len <= nn || l[nn] != ':' || strncasecmp(l, (const char *)name, nn)) continue;
        const char *v = l + nn + 1;
        size_t k = len - nn - 1;
        while (k && isspace((unsigned char)*v)) v++, k--;
        while (k && isspace((unsigned char)v[k - 1])) k--;
        // The same header twice is one with both values.
        if (n + k + (any ? 2 : 0) > cap) { n = 0; break; }
        if (any) memcpy(out + n, ", ", 2), n += 2;
        memcpy(out + n, v, k);
        n += k;
        any = true;
    }
    pthread_mutex_unlock(&q->lock);
    return n;
}

size_t bm_http_why(uint64_t h, uint8_t *out, size_t cap) {
    Request *q = (Request *)(uintptr_t)h;
    pthread_mutex_lock(&q->lock);
    size_t n = give(q->why, out, cap);
    pthread_mutex_unlock(&q->lock);
    return n;
}

// Hands over what has come, at most `cap` bytes.
size_t bm_http_take(uint64_t h, uint8_t *out, size_t cap) {
    Request *q = (Request *)(uintptr_t)h;
    pthread_mutex_lock(&q->lock);
    size_t n = q->data.n - q->taken;
    if (n > cap) n = cap;
    if (n) memcpy(out, q->data.p + q->taken, n);
    q->taken += n;
    if (q->taken == q->data.n) q->data.n = q->taken = 0;
    pthread_mutex_unlock(&q->lock);
    return n;
}

// Waits until there is something to take or the end came, at most `ms`.
void bm_http_wait(uint64_t h, uint32_t ms) {
    Request *q = (Request *)(uintptr_t)h;
    struct timespec until = after(ms);
    pthread_mutex_lock(&q->lock);
    while (!q->done && q->data.n == q->taken)
        if (pthread_cond_timedwait(&q->bell, &q->lock, &until)) break;
    pthread_mutex_unlock(&q->lock);
}

void bm_http_drop(uint64_t h) {
    Request *q = (Request *)(uintptr_t)h;
    q->dropped = true;
    curl_multi_wakeup(multi);
    let_go(q);
}

// ---- A WebSocket: whole text messages in, whole text messages out. Each has a thread of its own.

#define MOST_MESSAGE (16u << 20)
typedef struct Message { struct Message *next; size_t n; bool ping; uint8_t p[]; } Message;
typedef struct {
    pthread_mutex_t lock;
    CURL *easy;
    char *url;
    Message *in, *out;
    int wake;
    int64_t heard; // the last sign of life
    bool done;
    _Atomic bool dropped;
    _Atomic int held;
} Line;

static Message *message(const void *p, size_t n) {
    Message *m = must(malloc(sizeof *m + n));
    m->next = NULL, m->n = n, m->ping = false;
    if (n) memcpy(m->p, p, n);
    return m;
}
static void put_last(Message **list, Message *m) {
    while (*list) list = &(*list)->next;
    *list = m;
}
static Message *first(Message **list) {
    Message *m = *list;
    if (m) *list = m->next;
    return m;
}
static void line_let_go(Line *q) {
    if (atomic_fetch_sub(&q->held, 1) != 1) return;
    for (Message *m; (m = first(&q->in));) free(m);
    for (Message *m; (m = first(&q->out));) free(m);
    curl_easy_cleanup(q->easy);
    close(q->wake);
    free(q->url);
    pthread_mutex_destroy(&q->lock);
    free(q);
}
static int line_progress(void *with, curl_off_t a, curl_off_t b, curl_off_t c, curl_off_t d) {
    (void)a, (void)b, (void)c, (void)d;
    return ((Line *)with)->dropped;
}

// Sends all of one message; false when the line broke.
static bool line_send(Line *q, curl_socket_t s, const uint8_t *p, size_t n, unsigned flags) {
    size_t done = 0;
    int64_t until = now_ms() + 15000;
    do {
        size_t k = 0;
        CURLcode r = curl_ws_send(q->easy, p + done, n - done, &k, 0, flags);
        done += k;
        if (r == CURLE_OK) continue;
        if (r != CURLE_AGAIN || q->dropped || now_ms() > until) return false;
        struct pollfd w = {.fd = s, .events = POLLOUT};
        poll(&w, 1, 100);
    } while (done < n);
    return true;
}

static void *line_run(void *with) {
    Line *q = with;
    pthread_setname_np(pthread_self(), "bloodify-line");
    curl_socket_t s = CURL_SOCKET_BAD;
    Bytes got = {0};
    if (curl_easy_perform(q->easy) || curl_easy_getinfo(q->easy, CURLINFO_ACTIVESOCKET, &s) || s == CURL_SOCKET_BAD) goto end;
    pthread_mutex_lock(&q->lock);
    q->heard = now_ms();
    pthread_mutex_unlock(&q->lock);
    uint8_t *b = must(malloc(65536));
    for (bool up = true; up && !q->dropped;) {
        for (;;) {
            size_t n = 0;
            const struct curl_ws_frame *f = NULL;
            CURLcode r = curl_ws_recv(q->easy, b, 65536, &n, &f);
            if (r == CURLE_AGAIN) break;
            if (r || !f || f->flags & CURLWS_CLOSE) { up = false; break; }
            pthread_mutex_lock(&q->lock);
            q->heard = now_ms();
            pthread_mutex_unlock(&q->lock);
            if (!(f->flags & (CURLWS_TEXT | CURLWS_BINARY))) continue; // curl answers a ping itself
            add(&got, b, n);
            if (got.n > MOST_MESSAGE) { up = false; break; }
            if (f->bytesleft || f->flags & CURLWS_CONT) continue;
            pthread_mutex_lock(&q->lock);
            put_last(&q->in, message(got.p, got.n));
            pthread_mutex_unlock(&q->lock);
            got.n = 0;
        }
        while (up) {
            pthread_mutex_lock(&q->lock);
            Message *m = first(&q->out);
            pthread_mutex_unlock(&q->lock);
            if (!m) break;
            up = line_send(q, s, m->p, m->n, m->ping ? CURLWS_PING : CURLWS_TEXT);
            free(m);
        }
        if (!up || q->dropped) break;
        struct pollfd w[2] = {{.fd = s, .events = POLLIN}, {.fd = q->wake, .events = POLLIN}};
        poll(w, 2, 1000);
        uint64_t n;
        if (w[1].revents && read(q->wake, &n, 8) < 0) {}
    }
    free(b);
    if (q->dropped) {
        size_t k;
        curl_ws_send(q->easy, "\x03\xe9", 2, &k, 0, CURLWS_CLOSE); // going away
    }
end:
    free(got.p);
    pthread_mutex_lock(&q->lock);
    q->done = true;
    pthread_mutex_unlock(&q->lock);
    line_let_go(q);
    return NULL;
}

uint64_t bm_ws_start(const uint8_t *url, size_t un) {
    pthread_once(&curl_once, curl_begin);
    char *address = text(url, un);
    CURL *e = good_address(address, "ws", "wss") ? curl_easy_init() : NULL;
    if (!e) {
        free(address);
        return 0;
    }
    Line *q = must(calloc(1, sizeof *q));
    pthread_mutex_init(&q->lock, NULL);
    q->easy = e;
    q->url = address;
    q->held = 2;
    q->heard = now_ms();
    q->wake = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    curl_easy_setopt(e, CURLOPT_URL, address);
    curl_easy_setopt(e, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(e, CURLOPT_PROTOCOLS_STR, "ws,wss");
    curl_easy_setopt(e, CURLOPT_CONNECT_ONLY, 2L);
    curl_easy_setopt(e, CURLOPT_TIMEOUT_MS, 60000L); // for the opening only
    curl_easy_setopt(e, CURLOPT_FOLLOWLOCATION, 0L);
    curl_easy_setopt(e, CURLOPT_XFERINFOFUNCTION, line_progress);
    curl_easy_setopt(e, CURLOPT_XFERINFODATA, q);
    curl_easy_setopt(e, CURLOPT_NOPROGRESS, 0L);
    worker(line_run, q);
    return (uint64_t)(uintptr_t)q;
}

// The size of the next message, -1 when none waits, -2 when none can come any more.
int64_t bm_ws_size(uint64_t h) {
    Line *q = (Line *)(uintptr_t)h;
    pthread_mutex_lock(&q->lock);
    int64_t n = q->in ? (int64_t)q->in->n : q->done ? -2 : -1;
    pthread_mutex_unlock(&q->lock);
    return n;
}

size_t bm_ws_take(uint64_t h, uint8_t *out, size_t cap) {
    Line *q = (Line *)(uintptr_t)h;
    pthread_mutex_lock(&q->lock);
    Message *m = first(&q->in);
    pthread_mutex_unlock(&q->lock);
    if (!m) return 0;
    size_t n = m->n < cap ? m->n : cap;
    if (n) memcpy(out, m->p, n);
    free(m);
    return n;
}

static void line_out(Line *q, Message *m) {
    pthread_mutex_lock(&q->lock);
    if (q->done) free(m);
    else put_last(&q->out, m);
    pthread_mutex_unlock(&q->lock);
    if (write(q->wake, &(uint64_t){1}, 8) < 0) {}
}

void bm_ws_send(uint64_t h, const uint8_t *p, size_t n) { line_out((Line *)(uintptr_t)h, message(p, n)); }

// Asks for a sign of life, and tells how many milliseconds ago the last one was.
int64_t bm_ws_ping(uint64_t h, int32_t send) {
    Line *q = (Line *)(uintptr_t)h;
    if (send) {
        Message *m = message("b", 1);
        m->ping = true;
        line_out(q, m);
    }
    pthread_mutex_lock(&q->lock);
    int64_t ms = now_ms() - q->heard;
    pthread_mutex_unlock(&q->lock);
    return ms;
}

void bm_ws_drop(uint64_t h) {
    Line *q = (Line *)(uintptr_t)h;
    q->dropped = true;
    if (write(q->wake, &(uint64_t){1}, 8) < 0) {}
    line_let_go(q);
}

// ---- one secret, in the keyring of the desktop

// Apple's numbers, which the callers know.
enum { NOT_FOUND = -25300, MAY_NOT_ASK = -25308, NOT_NOW = -128, TOO_SMALL = -25301 };

static const SecretSchema schema = {
    "com.awesamarth.bloodify", SECRET_SCHEMA_NONE,
    {{"service", SECRET_SCHEMA_ATTRIBUTE_STRING}, {"account", SECRET_SCHEMA_ATTRIBUTE_STRING}, {NULL, 0}},
    0, 0, 0, 0, 0, 0, 0, 0,
};

// Where no keyring runs a secret is held in memory only: never on the disk, where every program of the person could read it.
// The price is a new sign-in after each start.
typedef struct Held { struct Held *next; char *service, *account; uint8_t *p; size_t n; } Held;
static Held *held_ones;
static pthread_mutex_t key_lock = PTHREAD_MUTEX_INITIALIZER;

static Held **held_at(const char *s, const char *a) {
    Held **h = &held_ones;
    while (*h && (strcmp((*h)->service, s) || strcmp((*h)->account, a))) h = &(*h)->next;
    return h;
}
static bool held_forget(const char *s, const char *a) {
    Held **at = held_at(s, a), *h = *at;
    if (!h) return false;
    *at = h->next;
    explicit_bzero(h->p, h->n);
    free(h->p), free(h->service), free(h->account), free(h);
    return true;
}
static void held_keep(const char *s, const char *a, const uint8_t *p, size_t n) {
    held_forget(s, a);
    Held *h = must(calloc(1, sizeof *h));
    h->service = strdup(s), h->account = strdup(a);
    h->p = (uint8_t *)text(p, n), h->n = n;
    h->next = held_ones;
    held_ones = h;
    static bool told;
    if (!told) fprintf(stderr, "bloodify: no keyring answers (org.freedesktop.secrets), so the sign-in is kept only until this program ends\n");
    told = true;
}

// The keyring, or NULL when none runs. An address without a bus would have GLib start one; that is not a keyring either.
static SecretService *keyring(void) {
    if (!getenv("DBUS_SESSION_BUS_ADDRESS")) {
        char at[128];
        snprintf(at, sizeof at, "/run/user/%u/bus", getuid());
        if (access(at, F_OK)) return NULL;
    }
    GError *e = NULL;
    SecretService *s = secret_service_get_sync(SECRET_SERVICE_OPEN_SESSION, NULL, &e);
    if (e) g_error_free(e);
    return s;
}

static int32_t trouble(GError *e) {
    int32_t r = e && g_error_matches(e, G_IO_ERROR, G_IO_ERROR_CANCELLED) ? NOT_NOW : e && e->domain == SECRET_ERROR && e->code == SECRET_ERROR_IS_LOCKED ? MAY_NOT_ASK : e && e->code ? e->code : -1;
    if (e) g_error_free(e);
    return r;
}

typedef struct { char *service, *account; } Names;
static Names names(const uint8_t *s, size_t sn, const uint8_t *a, size_t an) { return (Names){text(s, sn), text(a, an)}; }
static int32_t done_with(Names n, SecretService *k, int32_t r) {
    if (k) g_object_unref(k);
    pthread_mutex_unlock(&key_lock);
    free(n.service), free(n.account);
    return r;
}

// Whether something may be kept without a question: the default keyring is there and open.
static bool open_already(SecretService *k) {
    SecretCollection *c = secret_collection_for_alias_sync(k, SECRET_COLLECTION_DEFAULT, SECRET_COLLECTION_NONE, NULL, NULL);
    bool ok = c && !secret_collection_get_locked(c);
    if (c) g_object_unref(c);
    return ok;
}

// With `quiet`, the keyring may not ask the person anything: it fails instead.
int32_t bm_key_set(const uint8_t *s, size_t sn, const uint8_t *a, size_t an, const uint8_t *d, size_t dn, int32_t quiet) {
    Names n = names(s, sn, a, an);
    pthread_mutex_lock(&key_lock);
    SecretService *k = keyring();
    if (!k) {
        held_keep(n.service, n.account, d, dn);
        return done_with(n, k, 0);
    }
    if (quiet && !open_already(k)) return done_with(n, k, MAY_NOT_ASK);
    // As text, which every keyring and its viewer can hold.
    gchar *line = g_base64_encode(d, dn);
    GError *e = NULL;
    bool ok = secret_password_store_sync(&schema, SECRET_COLLECTION_DEFAULT, n.service, line, NULL, &e, "service", n.service, "account", n.account, NULL);
    explicit_bzero(line, strlen(line));
    g_free(line);
    if (ok) held_forget(n.service, n.account);
    return done_with(n, k, ok ? 0 : trouble(e));
}

int32_t bm_key_get(const uint8_t *s, size_t sn, const uint8_t *a, size_t an, uint8_t *out, size_t cap, uint64_t *n_out, int32_t quiet) {
    Names n = names(s, sn, a, an);
    pthread_mutex_lock(&key_lock);
    Held *h = *held_at(n.service, n.account);
    if (h) {
        if (h->n > cap) return done_with(n, NULL, TOO_SMALL);
        memcpy(out, h->p, h->n);
        *n_out = h->n;
        return done_with(n, NULL, 0);
    }
    SecretService *k = keyring();
    if (!k) return done_with(n, k, NOT_FOUND);
    GError *e = NULL;
    GList *found = secret_password_search_sync(&schema, SECRET_SEARCH_LOAD_SECRETS | (quiet ? 0 : SECRET_SEARCH_UNLOCK), NULL, &e, "service", n.service, "account", n.account, NULL);
    if (e) return done_with(n, k, trouble(e));
    if (!found) return done_with(n, k, NOT_FOUND);
    int32_t r = 0;
    SecretValue *v = secret_retrievable_retrieve_secret_sync(found->data, NULL, &e);
    if (!v) r = e ? trouble(e) : MAY_NOT_ASK;
    else {
        gsize len = 0;
        const gchar *line = secret_value_get(v, &len);
        gchar *copy = g_strndup(line, len);
        gsize got = 0;
        guchar *raw = g_base64_decode(copy, &got);
        if (got > cap) r = TOO_SMALL;
        else memcpy(out, raw, got), *n_out = got;
        explicit_bzero(raw, got), explicit_bzero(copy, len);
        g_free(raw), g_free(copy);
        secret_value_unref(v);
    }
    g_list_free_full(found, g_object_unref);
    return done_with(n, k, r);
}

int32_t bm_key_delete(const uint8_t *s, size_t sn, const uint8_t *a, size_t an, int32_t quiet) {
    (void)quiet; // removing asks nothing where the keyring is open, and fails where it is not
    Names n = names(s, sn, a, an);
    pthread_mutex_lock(&key_lock);
    bool was = held_forget(n.service, n.account);
    SecretService *k = keyring();
    if (!k) return done_with(n, k, was ? 0 : NOT_FOUND);
    GError *e = NULL;
    bool gone = secret_password_clear_sync(&schema, NULL, &e, "service", n.service, "account", n.account, NULL);
    return done_with(n, k, e ? trouble(e) : gone || was ? 0 : NOT_FOUND);
}

// The kernel's release, "6.12.4-arch1".
size_t bm_os_version(uint8_t *out, size_t cap) {
    struct utsname u;
    if (uname(&u)) return 0;
    int n = snprintf((char *)out, cap, "%s", u.release);
    return n < 0 ? 0 : (size_t)n < cap ? (size_t)n : cap - 1;
}

// ---- files that may go at any time

// One thread does all writing, making room and removing, in the order it was asked for.
typedef struct Job { struct Job *next; void (*run)(struct Job *); } Job;
static Job *jobs;
static Job **jobs_end = &jobs;
static pthread_mutex_t jobs_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t jobs_bell = PTHREAD_COND_INITIALIZER;
static pthread_once_t jobs_once = PTHREAD_ONCE_INIT;

static void *jobs_run(void *none) {
    (void)none;
    pthread_setname_np(pthread_self(), "bloodify-songs");
    for (;;) {
        pthread_mutex_lock(&jobs_lock);
        while (!jobs) pthread_cond_wait(&jobs_bell, &jobs_lock);
        Job *j = jobs;
        if (!(jobs = j->next)) jobs_end = &jobs;
        pthread_mutex_unlock(&jobs_lock);
        j->run(j);
    }
    return NULL;
}
static void jobs_begin(void) { worker(jobs_run, NULL); }
static void later(Job *j, void (*run)(Job *)) {
    pthread_once(&jobs_once, jobs_begin);
    j->next = NULL, j->run = run;
    pthread_mutex_lock(&jobs_lock);
    *jobs_end = j, jobs_end = &j->next;
    pthread_cond_signal(&jobs_bell);
    pthread_mutex_unlock(&jobs_lock);
}

typedef struct {
    int fd;
    char *folder, *name;
    uint64_t most;
    uint64_t own;            // what it takes up itself
    _Atomic int64_t waiting; // bytes on their way to the disk
    _Atomic bool refused;    // full, or not to be written
    _Atomic int held;
} File;

static void file_let_go(File *f) {
    if (atomic_fetch_sub(&f->held, 1) != 1) return;
    if (f->fd >= 0) close(f->fd);
    free(f->folder), free(f->name), free(f);
}

// Only these are ours: 40 digits and an ending.
static bool is_ours(const char *n) {
    return strlen(n) == 45 && strspn(n, "0123456789abcdef") == 40 && (!strcmp(n + 40, ".song") || !strcmp(n + 40, ".fact") || !strcmp(n + 40, ".temp"));
}
static char *in_folder(const char *folder, const char *name) {
    char *p;
    if (asprintf(&p, "%s/%s", folder, name) < 0) abort();
    return p;
}

typedef struct { char name[46]; uint64_t size; struct timespec used; } Kept;

static int older(const void *a, const void *b) {
    const Kept *x = a, *y = b;
    if (x->used.tv_sec != y->used.tv_sec) return x->used.tv_sec < y->used.tv_sec ? -1 : 1;
    return x->used.tv_nsec < y->used.tv_nsec ? -1 : x->used.tv_nsec > y->used.tv_nsec;
}

// The blocks may be told only some seconds after writing.
static uint64_t cost(const struct stat *s) {
    uint64_t blocks = (uint64_t)s->st_blocks * 512, size = (uint64_t)s->st_size;
    return blocks > size ? blocks : size;
}

// What the folder takes up on the disk. With `most`, the files used longest ago are removed until it is below that, but
// not `spare`, which will take up `own` bytes.
static uint64_t look(const char *folder, uint64_t most, const char *spare, uint64_t own) {
    DIR *d = opendir(folder);
    if (!d) return 0;
    Kept *all = NULL;
    size_t n = 0, room = 0;
    uint64_t sum = 0;
    for (struct dirent *e; (e = readdir(d));) {
        struct stat s;
        if (!is_ours(e->d_name) || fstatat(dirfd(d), e->d_name, &s, AT_SYMLINK_NOFOLLOW) || !S_ISREG(s.st_mode)) continue;
        if (n == room) all = must(realloc(all, (room = room * 2 + 64) * sizeof(Kept)));
        strcpy(all[n].name, e->d_name);
        all[n].size = spare && !strcmp(spare, e->d_name) ? own : cost(&s);
        all[n].used = s.st_mtim;
        sum += all[n++].size;
    }
    if (sum > most) {
        qsort(all, n, sizeof(Kept), older);
        for (size_t i = 0; i < n && sum > most; i++) {
            if (spare && !strcmp(spare, all[i].name)) continue;
            if (!unlinkat(dirfd(d), all[i].name, 0)) sum -= all[i].size;
        }
    }
    free(all);
    closedir(d);
    return sum;
}

// Makes it with all above it, for this person only.
static bool make_folder(const char *folder) {
    struct stat s;
    if (!stat(folder, &s)) return S_ISDIR(s.st_mode);
    char *p = strdup(folder);
    for (char *c = p + 1; *c; c++) if (*c == '/') {
        *c = 0;
        mkdir(p, 0700);
        *c = '/';
    }
    bool ok = !mkdir(p, 0700) || errno == EEXIST;
    free(p);
    return ok;
}

// Opens or makes a file; 0 when that can not be. `afresh` puts a new one in its place.
uint64_t bm_disk_open(const uint8_t *folder, size_t fn, const uint8_t *name, size_t nn, uint64_t most, int32_t afresh) {
    File *f = must(calloc(1, sizeof *f));
    f->fd = -1, f->held = 1, f->most = most;
    f->folder = text(folder, fn), f->name = text(name, nn);
    if (fn && is_ours(f->name) && make_folder(f->folder)) {
        char *path = in_folder(f->folder, f->name);
        if (afresh) unlink(path);
        f->fd = open(path, O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
        free(path);
    }
    if (f->fd < 0) {
        file_let_go(f);
        return 0;
    }
    futimens(f->fd, NULL); // used now
    struct stat s;
    f->own = fstat(f->fd, &s) ? 0 : cost(&s);
    return (uint64_t)(uintptr_t)f;
}

uint64_t bm_disk_length(uint64_t h) {
    struct stat s;
    return fstat(((File *)(uintptr_t)h)->fd, &s) ? 0 : (uint64_t)s.st_size;
}

// 1 when all of `out` was filled.
int32_t bm_disk_get(uint64_t h, uint64_t at, uint8_t *out, size_t n) {
    int fd = ((File *)(uintptr_t)h)->fd;
    for (size_t got = 0; got < n;) {
        ssize_t k = pread(fd, out + got, n - got, (off_t)(at + got));
        if (k < 0 && errno == EINTR) continue;
        if (k <= 0) return 0;
        got += (size_t)k;
    }
    return 1;
}

static bool put_all(int fd, const uint8_t *p, size_t n, uint64_t at) {
    for (size_t done = 0; done < n;) {
        ssize_t k = pwrite(fd, p + done, n - done, (off_t)(at + done));
        if (k < 0 && errno == EINTR) continue;
        if (k <= 0) return false;
        done += (size_t)k;
    }
    return true;
}

typedef struct { Job job; File *f; uint64_t at, mark_at; size_t n, mn; uint8_t p[]; } Piece;

static void piece_run(Job *j) {
    Piece *w = (Piece *)j;
    File *f = w->f;
    // Another program may fill the folder too, so it is counted anew every four megabytes.
    static uint64_t used, since;
    static char *where;
    uint64_t margin = f->most / 8 < (8u << 20) ? f->most / 8 : (8u << 20);
    // It ends after this piece at the least.
    uint64_t own = (w->at + w->n + 16383) / 16384 * 16384;
    if (own < f->own) own = f->own;
    uint64_t more = own - f->own;
    if (!f->refused && (!where || strcmp(where, f->folder) || since >= (4 << 20) || used + more > f->most - margin)) {
        uint64_t all = look(f->folder, f->most - margin, f->name, own);
        used = all > more ? all - more : 0;
        since = 0;
        free(where);
        where = strdup(f->folder);
        struct statvfs s;
        struct stat here;
        bool low = fstat(f->fd, &here) || !here.st_nlink || // removed meanwhile
                   fstatvfs(f->fd, &s) || (uint64_t)s.f_bavail * s.f_frsize < 500000000;
        if (low || used + more > f->most - margin) f->refused = true;
    }
    if (!f->refused) {
        if (put_all(f->fd, w->p, w->n, w->at) && put_all(f->fd, w->p + w->n, w->mn, w->mark_at)) {
            used += more;
            f->own = own;
            since += w->n;
        } else f->refused = true;
    }
    f->waiting -= (int64_t)w->n;
    file_let_go(f);
    free(w);
}

// Writes `data`, and after it `mark`, which says that the data is there. 0 when it takes no more just now.
int32_t bm_disk_put(uint64_t h, uint64_t at, const uint8_t *data, size_t n, uint64_t mark_at, const uint8_t *mark, size_t mn) {
    File *f = (File *)(uintptr_t)h;
    if (f->refused || f->waiting > (1 << 20)) return 0;
    Piece *w = must(malloc(sizeof *w + n + mn));
    *w = (Piece){.f = f, .at = at, .mark_at = mark_at, .n = n, .mn = mn};
    if (n) memcpy(w->p, data, n);
    if (mn) memcpy(w->p + n, mark, mn);
    f->waiting += (int64_t)n;
    f->held++;
    later(&w->job, piece_run);
    return 1;
}

// 0 nothing is on its way, 1 something is, 2 it takes no more.
int32_t bm_disk_state(uint64_t h) {
    File *f = (File *)(uintptr_t)h;
    return f->waiting ? 1 : f->refused ? 2 : 0;
}

// What is on its way still gets there.
void bm_disk_close(uint64_t h) { file_let_go((File *)(uintptr_t)h); }

// A small file as a whole: 0 bytes when it is not there or larger than `cap`.
size_t bm_disk_note(const uint8_t *folder, size_t fn, const uint8_t *name, size_t nn, uint8_t *out, size_t cap) {
    char *f = text(folder, fn), *n = text(name, nn), *path = in_folder(f, n);
    int fd = fn && is_ours(n) ? open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW) : -1;
    free(f), free(n), free(path);
    if (fd < 0) return 0;
    struct stat s;
    size_t got = 0;
    if (!fstat(fd, &s) && S_ISREG(s.st_mode) && s.st_size > 0 && (uint64_t)s.st_size <= cap) {
        ssize_t k = pread(fd, out, (size_t)s.st_size, 0);
        if (k == s.st_size) got = (size_t)k;
        futimens(fd, NULL); // used now
    }
    close(fd);
    return got;
}

typedef struct { Job job; char *folder, *name; size_t n; uint8_t p[]; } Note;

static void note_run(Job *j) {
    Note *w = (Note *)j;
    if (make_folder(w->folder)) {
        char half[64];
        snprintf(half, sizeof half, "%040x.temp", (unsigned)getpid());
        char *from = in_folder(w->folder, half), *to = in_folder(w->folder, w->name);
        int fd = open(from, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0600);
        if (fd >= 0) {
            bool whole = put_all(fd, w->p, w->n, 0);
            close(fd);
            if (!whole || rename(from, to)) unlink(from);
        }
        free(from), free(to);
    }
    free(w->folder), free(w->name), free(w);
}

// Writes it later, and puts it in the old one's place only when it is whole.
void bm_disk_note_put(const uint8_t *folder, size_t fn, const uint8_t *name, size_t nn, const uint8_t *data, size_t n) {
    char *f = text(folder, fn), *to = text(name, nn);
    if (!fn || !is_ours(to)) {
        free(f), free(to);
        return;
    }
    Note *w = must(malloc(sizeof *w + n));
    w->folder = f, w->name = to, w->n = n;
    if (n) memcpy(w->p, data, n);
    later(&w->job, note_run);
}

uint64_t bm_disk_size(const uint8_t *folder, size_t fn) {
    char *f = text(folder, fn);
    uint64_t n = look(f, UINT64_MAX, NULL, 0);
    free(f);
    return n;
}

typedef struct { Job job; const char *folder; pthread_mutex_t lock; pthread_cond_t bell; bool done; } Clear;

static void clear_run(Job *j) {
    Clear *c = (Clear *)j;
    look(c->folder, 0, NULL, 0);
    pthread_mutex_lock(&c->lock);
    c->done = true;
    pthread_cond_signal(&c->bell);
    pthread_mutex_unlock(&c->lock);
}

// Removes every song; open files stay readable until they are closed.
void bm_disk_clear(const uint8_t *folder, size_t fn) {
    char *f = text(folder, fn);
    Clear c = {.folder = f, .lock = PTHREAD_MUTEX_INITIALIZER, .bell = PTHREAD_COND_INITIALIZER};
    later(&c.job, clear_run);
    pthread_mutex_lock(&c.lock);
    while (!c.done) pthread_cond_wait(&c.bell, &c.lock);
    pthread_mutex_unlock(&c.lock);
    free(f);
}
