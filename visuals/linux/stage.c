// Drawing visuals with WebGPU over Vulkan (wgpu-native), called from metal.blood. Two pictures take turns: the one being
// drawn, and the last one it may look at.
//
// It draws on the window's own GPU device where there is a window (linux/ui.patch hands it out), so that the window can show
// what was drawn without a copy; else on one of its own. Every call but `vs_textures` comes from the thread that owns the stage.
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <webgpu/webgpu.h>
#include <webgpu/wgpu.h>

__attribute__((weak)) uint64_t blood_linux_gpu(WGPUDevice *device, WGPUQueue *queue);
__attribute__((weak)) void blood_linux_gpu_lock(void);
__attribute__((weak)) void blood_linux_gpu_unlock(void);

#define HALF WGPUTextureFormat_RGBA16Float
#define BGRA WGPUTextureFormat_BGRA8Unorm
#define PARAMS 65536u

typedef struct { WGPUDevice device; WGPUQueue queue; } Gpu;

// ---- why something failed, for the thread that asked

static _Thread_local char why[2048];
static void say(const char *what, WGPUStringView m) {
    size_t n = m.data ? (m.length == WGPU_STRLEN ? strlen(m.data) : m.length) : 0;
    snprintf(why, sizeof why, "%s%.*s", what, (int)(n > 1900 ? 1900 : n), n ? m.data : "");
}
uint64_t vs_why(uint8_t *out, uint64_t room) {
    size_t n = strlen(why);
    if (n > room) n = room;
    memcpy(out, why, n);
    return n;
}

static WGPUStringView view(const char *s) { return (WGPUStringView){s, strlen(s)}; }
static double now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}
void vs_nap(uint32_t us) { nanosleep(&(struct timespec){us / 1000000, (long)(us % 1000000) * 1000}, NULL); }

// ---- the device

static void got_adapter(WGPURequestAdapterStatus s, WGPUAdapter a, WGPUStringView m, void *to, void *none) {
    (void)s, (void)none;
    if (a) *(WGPUAdapter *)to = a;
    else say("no GPU for Vulkan: ", m);
}
static void got_device(WGPURequestDeviceStatus s, WGPUDevice d, WGPUStringView m, void *to, void *none) {
    (void)s, (void)none;
    if (d) *(WGPUDevice *)to = d;
    else say("the GPU can not be used: ", m);
}
static void on_error(WGPUDevice const *d, WGPUErrorType t, WGPUStringView m, void *a, void *b) {
    (void)d, (void)a, (void)b;
    fprintf(stderr, "visuals: GPU error %d: %.*s\n", (int)t, (int)(m.length > 2000 ? 2000 : m.length), m.data ? m.data : "");
}

// The one of our own, made once and kept.
static bool own_gpu(Gpu *g) {
    static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
    static Gpu own;
    pthread_mutex_lock(&mu);
    if (!own.device) {
        WGPUInstanceDescriptor id = WGPU_INSTANCE_DESCRIPTOR_INIT;
        WGPUInstance instance = wgpuCreateInstance(&id);
        WGPUAdapter adapter = NULL;
        WGPURequestAdapterOptions how = WGPU_REQUEST_ADAPTER_OPTIONS_INIT;
        how.backendType = WGPUBackendType_Vulkan;
        // wgpu-native answers both of these before they return.
        WGPURequestAdapterCallbackInfo a = WGPU_REQUEST_ADAPTER_CALLBACK_INFO_INIT;
        a.mode = WGPUCallbackMode_AllowSpontaneous, a.callback = got_adapter, a.userdata1 = &adapter;
        if (instance) wgpuInstanceRequestAdapter(instance, &how, a);
        if (adapter) {
            WGPULimits most = WGPU_LIMITS_INIT, want = WGPU_LIMITS_INIT;
            if (wgpuAdapterGetLimits(adapter, &most) == WGPUStatus_Success) want.maxTextureDimension2D = most.maxTextureDimension2D < 16384 ? most.maxTextureDimension2D : 16384;
            WGPUDeviceDescriptor dd = WGPU_DEVICE_DESCRIPTOR_INIT;
            WGPUFeatureName timing = WGPUFeatureName_TimestampQuery;
            if (wgpuAdapterHasFeature(adapter, timing)) dd.requiredFeatures = &timing, dd.requiredFeatureCount = 1;
            dd.requiredLimits = &want;
            dd.uncapturedErrorCallbackInfo.callback = on_error;
            WGPURequestDeviceCallbackInfo d = WGPU_REQUEST_DEVICE_CALLBACK_INFO_INIT;
            d.mode = WGPUCallbackMode_AllowSpontaneous, d.callback = got_device, d.userdata1 = &own.device;
            wgpuAdapterRequestDevice(adapter, &dd, d);
            wgpuAdapterRelease(adapter);
        }
        if (own.device) own.queue = wgpuDeviceGetQueue(own.device);
        // The instance stays as long as the device: some drivers fall over it otherwise.
    }
    if (own.device) {
        *g = own;
        wgpuDeviceAddRef(g->device);
        wgpuQueueAddRef(g->queue);
    }
    pthread_mutex_unlock(&mu);
    return own.device != NULL;
}
static bool gpu(Gpu *g) { return (blood_linux_gpu && blood_linux_gpu(&g->device, &g->queue)) || own_gpu(g); }
static void leave(Gpu g) {
    if (g.queue) wgpuQueueRelease(g.queue);
    if (g.device) wgpuDeviceRelease(g.device);
}

// What fails between these two lands in `why`. The window's device has one stack of such watches for all threads, hence its lock.
static void watch(Gpu g) {
    if (blood_linux_gpu_lock) blood_linux_gpu_lock();
    wgpuDevicePushErrorScope(g.device, WGPUErrorFilter_OutOfMemory);
    wgpuDevicePushErrorScope(g.device, WGPUErrorFilter_Validation);
}
static void on_scope(WGPUPopErrorScopeStatus s, WGPUErrorType t, WGPUStringView m, void *bad, void *what) {
    if (s == WGPUPopErrorScopeStatus_Success && t == WGPUErrorType_NoError) return;
    *(bool *)bad = true;
    say(what, m);
}
static bool went_well(Gpu g, const char *what) {
    bool bad = false;
    for (int i = 0; i < 2; i++) {
        WGPUPopErrorScopeCallbackInfo pop = WGPU_POP_ERROR_SCOPE_CALLBACK_INFO_INIT;
        pop.mode = WGPUCallbackMode_AllowSpontaneous, pop.callback = on_scope, pop.userdata1 = &bad, pop.userdata2 = (void *)what;
        wgpuDevicePopErrorScope(g.device, pop);
    }
    if (blood_linux_gpu_unlock) blood_linux_gpu_unlock();
    return !bad;
}

// ---- the stage

typedef struct { WGPUTexture t; WGPUTextureView all, top; uint32_t levels; } Picture;

typedef struct {
    Gpu g;
    uint32_t w, h;
    bool keeps, blurs;
    uint64_t turn;
    WGPUBindGroupLayout reads, shows_it; // of a visual; of what puts a picture on another
    WGPUPipelineLayout draw_in, show_in;
    WGPUShaderModule show_code;
    WGPURenderPipeline draws, shows, halves, copies;
    WGPUSampler smooth;
    WGPUBuffer frame, params, heard, count;
    Picture pictures[2], out;
    WGPUBindGroup now; // what the picture being drawn reads
    WGPUQuerySet clock;
    WGPUBuffer ticks, ticks_here;
    double tick; // seconds
    bool lost;
} Stage;

static void drop_picture(Picture *p) {
    if (p->all) wgpuTextureViewRelease(p->all);
    if (p->top) wgpuTextureViewRelease(p->top);
    if (p->t) wgpuTextureRelease(p->t);
    memset(p, 0, sizeof *p);
}
static WGPUTextureView level(WGPUTexture t, uint32_t from, uint32_t n) {
    WGPUTextureViewDescriptor d = WGPU_TEXTURE_VIEW_DESCRIPTOR_INIT;
    d.baseMipLevel = from, d.mipLevelCount = n, d.arrayLayerCount = 1, d.dimension = WGPUTextureViewDimension_2D;
    return wgpuTextureCreateView(t, &d);
}
// New ones are black, with an alpha of 0: WebGPU promises it.
static bool picture(Gpu g, Picture *p, uint32_t w, uint32_t h, bool mips, WGPUTextureFormat f) {
    char what[80];
    snprintf(what, sizeof what, "no room for a picture of %u x %u: ", w, h);
    uint32_t levels = 1;
    if (mips) while ((w > h ? w : h) >> levels) levels++;
    WGPUTextureDescriptor d = WGPU_TEXTURE_DESCRIPTOR_INIT;
    d.usage = WGPUTextureUsage_RenderAttachment | WGPUTextureUsage_TextureBinding | (f == BGRA ? WGPUTextureUsage_CopySrc : 0);
    d.size = (WGPUExtent3D){w, h, 1}, d.format = f, d.mipLevelCount = levels;
    memset(p, 0, sizeof *p);
    watch(g);
    p->t = wgpuDeviceCreateTexture(g.device, &d);
    p->levels = levels;
    if (p->t) p->all = level(p->t, 0, levels), p->top = level(p->t, 0, 1);
    if (went_well(g, what) && p->top) return true;
    drop_picture(p);
    return false;
}

static WGPUShaderModule code(Gpu g, const uint8_t *s, uint64_t n, const char *what) {
    WGPUShaderSourceWGSL from = WGPU_SHADER_SOURCE_WGSL_INIT;
    from.code = (WGPUStringView){(const char *)s, n};
    WGPUShaderModuleDescriptor d = WGPU_SHADER_MODULE_DESCRIPTOR_INIT;
    d.nextInChain = &from.chain;
    watch(g);
    WGPUShaderModule m = wgpuDeviceCreateShaderModule(g.device, &d);
    if (went_well(g, what) && m) return m;
    if (m) wgpuShaderModuleRelease(m);
    return NULL;
}
// Not watched: this may take long, and the window would have to wait. What can be wrong with a shader was found before.
static WGPURenderPipeline pipeline(Gpu g, WGPUPipelineLayout in, WGPUShaderModule m, const char *v, const char *f, WGPUTextureFormat format) {
    WGPUColorTargetState to = WGPU_COLOR_TARGET_STATE_INIT;
    to.format = format, to.writeMask = WGPUColorWriteMask_All;
    WGPUFragmentState frag = WGPU_FRAGMENT_STATE_INIT;
    frag.module = m, frag.entryPoint = view(f), frag.targetCount = 1, frag.targets = &to;
    WGPURenderPipelineDescriptor d = WGPU_RENDER_PIPELINE_DESCRIPTOR_INIT;
    d.layout = in, d.vertex.module = m, d.vertex.entryPoint = view(v), d.primitive.topology = WGPUPrimitiveTopology_TriangleList;
    d.multisample.count = 1, d.multisample.mask = 0xFFFFFFFFu, d.fragment = &frag;
    return wgpuDeviceCreateRenderPipeline(g.device, &d);
}
static WGPURenderPipeline visual(Stage *s, const uint8_t *wgsl, uint64_t n) {
    WGPUShaderModule m = code(s->g, wgsl, n, "the GPU refuses the shader: ");
    if (!m) return NULL;
    WGPURenderPipeline p = pipeline(s->g, s->draw_in, m, "shader_vs", "vis_fs", HALF);
    wgpuShaderModuleRelease(m);
    if (!p) say("the GPU cannot draw it", (WGPUStringView){0});
    return p;
}

static WGPUBuffer buffer(Gpu g, uint64_t n, WGPUBufferUsage use) {
    WGPUBufferDescriptor d = WGPU_BUFFER_DESCRIPTOR_INIT;
    d.size = n, d.usage = use;
    return wgpuDeviceCreateBuffer(g.device, &d);
}
static WGPUBindGroupLayoutEntry entry(uint32_t at, WGPUBufferBindingType buffer, bool texture, bool sampler) {
    WGPUBindGroupLayoutEntry e = WGPU_BIND_GROUP_LAYOUT_ENTRY_INIT;
    e.binding = at, e.visibility = WGPUShaderStage_Fragment | (buffer ? WGPUShaderStage_Vertex : 0);
    if (buffer) e.buffer.type = buffer;
    if (texture) e.texture.sampleType = WGPUTextureSampleType_Float, e.texture.viewDimension = WGPUTextureViewDimension_2D;
    if (sampler) e.sampler.type = WGPUSamplerBindingType_Filtering;
    return e;
}
static WGPUBindGroupLayout layout(Gpu g, const WGPUBindGroupLayoutEntry *e, size_t n) {
    WGPUBindGroupLayoutDescriptor d = WGPU_BIND_GROUP_LAYOUT_DESCRIPTOR_INIT;
    d.entries = e, d.entryCount = n;
    return wgpuDeviceCreateBindGroupLayout(g.device, &d);
}
static WGPUPipelineLayout over(Gpu g, WGPUBindGroupLayout l) {
    WGPUPipelineLayoutDescriptor d = WGPU_PIPELINE_LAYOUT_DESCRIPTOR_INIT;
    d.bindGroupLayouts = &l, d.bindGroupLayoutCount = 1;
    return wgpuDeviceCreatePipelineLayout(g.device, &d);
}

static const char COPY[] = "@group(0) @binding(0) var picture: texture_2d<f32>;\n"
    "@group(0) @binding(1) var smooth_: sampler;\n"
    "@group(0) @binding(2) var<uniform> size: vec4u;\n"
    "@vertex fn copy_vs(@builtin(vertex_index) i: u32) -> @builtin(position) vec4f {\n"
    "  return vec4f(vec2f(f32((i << 1u) & 2u), f32(i & 2u)) * 2.0 - 1.0, 0.0, 1.0);\n}\n"
    "@fragment fn copy_fs(@builtin(position) pos: vec4f) -> @location(0) vec4f {\n"
    "  return textureSampleLevel(picture, smooth_, pos.xy / vec2f(size.xy), 0.0);\n}\n";

void vs_close(uint64_t h) {
    Stage *s = (Stage *)(uintptr_t)h;
    if (!s) return;
    drop_picture(&s->pictures[0]), drop_picture(&s->pictures[1]), drop_picture(&s->out);
    if (s->now) wgpuBindGroupRelease(s->now);
    WGPURenderPipeline ps[] = {s->draws, s->shows, s->halves, s->copies};
    for (int i = 0; i < 4; i++) if (ps[i]) wgpuRenderPipelineRelease(ps[i]);
    if (s->show_code) wgpuShaderModuleRelease(s->show_code);
    if (s->draw_in) wgpuPipelineLayoutRelease(s->draw_in);
    if (s->show_in) wgpuPipelineLayoutRelease(s->show_in);
    if (s->reads) wgpuBindGroupLayoutRelease(s->reads);
    if (s->shows_it) wgpuBindGroupLayoutRelease(s->shows_it);
    if (s->smooth) wgpuSamplerRelease(s->smooth);
    WGPUBuffer bs[] = {s->frame, s->params, s->heard, s->count, s->ticks, s->ticks_here};
    for (int i = 0; i < 6; i++) if (bs[i]) wgpuBufferRelease(bs[i]);
    if (s->clock) wgpuQuerySetRelease(s->clock);
    leave(s->g);
    free(s);
}

static bool behind(Stage *s, Picture *p, bool keeps, bool blurs) {
    return keeps ? picture(s->g, p, s->w, s->h, blurs, HALF) : picture(s->g, p, 1, 1, false, HALF);
}

// `floats`: how many `vs_begin` hears.
uint64_t vs_open(const uint8_t *wgsl, uint64_t wn, const uint8_t *show, uint64_t sn, uint32_t w, uint32_t h, int32_t keeps, int32_t blurs, uint64_t floats) {
    Stage *s = calloc(1, sizeof *s);
    if (!s) abort();
    why[0] = 0;
    if (!gpu(&s->g)) {
        free(s);
        return 0;
    }
    Gpu g = s->g;
    s->w = w, s->h = h, s->keeps = keeps, s->blurs = blurs;
    WGPULimits most = WGPU_LIMITS_INIT;
    if (wgpuDeviceGetLimits(g.device, &most) == WGPUStatus_Success && (w > most.maxTextureDimension2D || h > most.maxTextureDimension2D)) {
        snprintf(why, sizeof why, "this GPU draws at most %u pixels a side", most.maxTextureDimension2D);
        vs_close((uintptr_t)s);
        return 0;
    }
    watch(g);
    WGPUBindGroupLayoutEntry reads[] = {entry(0, WGPUBufferBindingType_Uniform, 0, 0), entry(1, WGPUBufferBindingType_Uniform, 0, 0), entry(2, WGPUBufferBindingType_Uniform, 0, 0), entry(3, 0, true, 0), entry(4, 0, 0, true)};
    WGPUBindGroupLayoutEntry shows[] = {entry(0, 0, true, 0), entry(1, 0, 0, true), entry(2, WGPUBufferBindingType_Uniform, 0, 0)};
    s->reads = layout(g, reads, 5), s->shows_it = layout(g, shows, 3);
    s->draw_in = over(g, s->reads), s->show_in = over(g, s->shows_it);
    WGPUSamplerDescriptor sd = WGPU_SAMPLER_DESCRIPTOR_INIT;
    sd.addressModeU = sd.addressModeV = WGPUAddressMode_ClampToEdge;
    sd.magFilter = sd.minFilter = WGPUFilterMode_Linear, sd.mipmapFilter = WGPUMipmapFilterMode_Linear;
    s->smooth = wgpuDeviceCreateSampler(g.device, &sd);
    const WGPUBufferUsage in = WGPUBufferUsage_Uniform | WGPUBufferUsage_CopyDst;
    s->frame = buffer(g, 256, in), s->params = buffer(g, PARAMS, in), s->heard = buffer(g, floats * 4, in), s->count = buffer(g, 16, in);
    if (wgpuDeviceHasFeature(g.device, WGPUFeatureName_TimestampQuery)) {
        WGPUQuerySetDescriptor q = WGPU_QUERY_SET_DESCRIPTOR_INIT;
        q.type = WGPUQueryType_Timestamp, q.count = 2;
        s->clock = wgpuDeviceCreateQuerySet(g.device, &q);
        s->ticks = buffer(g, 16, WGPUBufferUsage_QueryResolve | WGPUBufferUsage_CopySrc);
        s->tick = (double)wgpuQueueGetTimestampPeriod(g.queue) / 1e9;
    }
    // Without a clock on the GPU only the map's end is of use: that the picture is done.
    s->ticks_here = buffer(g, 16, WGPUBufferUsage_MapRead | WGPUBufferUsage_CopyDst);
    bool ok = went_well(g, "the GPU has no room for a visual: ");
    ok = ok && (s->draws = visual(s, wgsl, wn)) && (s->show_code = code(g, show, sn, "the GPU refuses its own shader: "));
    ok = ok && (s->shows = pipeline(g, s->show_in, s->show_code, "show_vs", "show_fs", BGRA));
    ok = ok && (s->halves = pipeline(g, s->show_in, s->show_code, "show_vs", "half_fs", HALF));
    ok = ok && picture(g, &s->pictures[0], w, h, blurs, HALF) && behind(s, &s->pictures[1], keeps, blurs) && picture(g, &s->out, w, h, false, BGRA);
    if (ok) return (uintptr_t)s;
    if (!why[0]) snprintf(why, sizeof why, "the GPU makes no pipeline");
    vs_close((uintptr_t)s);
    return 0;
}

// ---- work

static void mapped(WGPUMapAsyncStatus st, WGPUStringView m, void *to, void *none) {
    (void)m, (void)none;
    atomic_store((_Atomic int *)to, st == WGPUMapAsyncStatus_Success ? 1 : 2);
}
// Ends `e`, does it, and waits. `took`: the seconds the GPU was at it. While it waits it holds nothing the window needs.
static bool finish(Stage *s, WGPUCommandEncoder e, bool timed, double *took) {
    timed = timed && s->clock;
    if (timed) {
        wgpuCommandEncoderResolveQuerySet(e, s->clock, 0, 2, s->ticks, 0);
        wgpuCommandEncoderCopyBufferToBuffer(e, s->ticks, 0, s->ticks_here, 0, 16);
    }
    WGPUCommandBuffer c = wgpuCommandEncoderFinish(e, NULL);
    wgpuCommandEncoderRelease(e);
    double began = now();
    wgpuQueueSubmit(s->g.queue, 1, &c);
    wgpuCommandBufferRelease(c);
    // On the heap: after a GPU that hangs, its answer may come when nobody waits any more.
    _Atomic int *done = calloc(1, sizeof *done);
    if (!done) abort();
    WGPUBufferMapCallbackInfo cb = WGPU_BUFFER_MAP_CALLBACK_INFO_INIT;
    cb.mode = WGPUCallbackMode_AllowSpontaneous, cb.callback = mapped, cb.userdata1 = done;
    wgpuBufferMapAsync(s->ticks_here, WGPUMapMode_Read, 0, 16, cb);
    for (;;) {
        wgpuDevicePoll(s->g.device, false, NULL);
        if (atomic_load(done)) break;
        if (now() - began > 10) {
            snprintf(why, sizeof why, "the GPU does not answer any more");
            s->lost = true;
            return false;
        }
        vs_nap(now() - began < 0.002 ? 60 : 250);
    }
    bool ok = atomic_load(done) == 1;
    free(done);
    double t = now() - began;
    if (ok) {
        const uint64_t *at = wgpuBufferGetConstMappedRange(s->ticks_here, 0, 16);
        if (timed && at && at[1] >= at[0]) t = (double)(at[1] - at[0]) * s->tick;
        wgpuBufferUnmap(s->ticks_here);
    } else {
        snprintf(why, sizeof why, "the GPU gave up");
        s->lost = true;
    }
    if (took) *took = t;
    return ok;
}
static WGPURenderPassEncoder onto(Stage *s, WGPUCommandEncoder e, WGPUTextureView to, bool keep, bool timed) {
    WGPURenderPassColorAttachment c = WGPU_RENDER_PASS_COLOR_ATTACHMENT_INIT;
    c.view = to, c.loadOp = keep ? WGPULoadOp_Load : WGPULoadOp_Clear, c.storeOp = WGPUStoreOp_Store;
    WGPURenderPassDescriptor d = WGPU_RENDER_PASS_DESCRIPTOR_INIT;
    d.colorAttachments = &c, d.colorAttachmentCount = 1;
    WGPUPassTimestampWrites w = WGPU_PASS_TIMESTAMP_WRITES_INIT;
    w.querySet = s->clock, w.beginningOfPassWriteIndex = 0, w.endOfPassWriteIndex = 1;
    if (timed && s->clock) d.timestampWrites = &w;
    return wgpuCommandEncoderBeginRenderPass(e, &d);
}
// Fills `to` from `from`.
static void put(Stage *s, WGPUCommandEncoder e, WGPURenderPipeline p, WGPUTextureView from, WGPUTextureView to, bool timed) {
    WGPUBindGroupEntry b[3] = {WGPU_BIND_GROUP_ENTRY_INIT, WGPU_BIND_GROUP_ENTRY_INIT, WGPU_BIND_GROUP_ENTRY_INIT};
    b[0].binding = 0, b[0].textureView = from, b[1].binding = 1, b[1].sampler = s->smooth, b[2].binding = 2, b[2].buffer = s->count, b[2].size = 16;
    WGPUBindGroupDescriptor d = WGPU_BIND_GROUP_DESCRIPTOR_INIT;
    d.layout = s->shows_it, d.entries = b, d.entryCount = 3;
    WGPUBindGroup g = wgpuDeviceCreateBindGroup(s->g.device, &d);
    WGPURenderPassEncoder r = onto(s, e, to, false, timed);
    wgpuRenderPassEncoderSetPipeline(r, p);
    wgpuRenderPassEncoderSetBindGroup(r, 0, g, 0, NULL);
    wgpuRenderPassEncoderDraw(r, 3, 1, 0, 0);
    wgpuRenderPassEncoderEnd(r);
    wgpuRenderPassEncoderRelease(r);
    wgpuBindGroupRelease(g);
}
// The smaller copies of a picture that `glow` looks at.
static void smaller(Stage *s, WGPUCommandEncoder e, Picture *p) {
    for (uint32_t i = 1; i < p->levels; i++) {
        WGPUTextureView from = level(p->t, i - 1, 1), to = level(p->t, i, 1);
        put(s, e, s->halves, from, to, false);
        wgpuTextureViewRelease(from), wgpuTextureViewRelease(to);
    }
}

int32_t vs_resize(uint64_t h, uint32_t w, uint32_t hi) {
    Stage *s = (Stage *)(uintptr_t)h;
    Stage was = *s;
    Picture a, b = {0}, out = {0};
    if (!picture(s->g, &a, w, hi, s->blurs, HALF)) return 0;
    s->w = w, s->h = hi;
    if (!behind(s, &b, s->keeps, s->blurs) || !picture(s->g, &out, w, hi, false, BGRA)) {
        drop_picture(&a), drop_picture(&b);
        s->w = was.w, s->h = was.h;
        return 0;
    }
    if (s->keeps && !s->copies) {
        WGPUShaderModule m = code(s->g, (const uint8_t *)COPY, sizeof COPY - 1, "the GPU refuses its own shader: ");
        if (m) {
            s->copies = pipeline(s->g, s->show_in, m, "copy_vs", "copy_fs", HALF);
            wgpuShaderModuleRelease(m);
        }
    }
    if (s->keeps && s->copies) {
        wgpuQueueWriteBuffer(s->g.queue, s->count, 0, (uint32_t[4]){w, hi, 0, 0}, 16);
        WGPUCommandEncoder e = wgpuDeviceCreateCommandEncoder(s->g.device, NULL);
        put(s, e, s->copies, s->pictures[(s->turn + 1) % 2].top, b.top, false);
        smaller(s, e, &b);
        finish(s, e, false, NULL);
    }
    drop_picture(&s->pictures[0]), drop_picture(&s->pictures[1]), drop_picture(&s->out);
    s->pictures[0] = a, s->pictures[1] = b, s->out = out, s->turn = 0;
    return !s->lost;
}

int32_t vs_change(uint64_t h, const uint8_t *wgsl, uint64_t n, int32_t keeps, int32_t blurs) {
    Stage *s = (Stage *)(uintptr_t)h;
    WGPURenderPipeline next = visual(s, wgsl, n);
    if (!next) return 0;
    Picture a = {0}, b = {0};
    bool ok = true, larger = blurs && !s->blurs;
    if (larger) ok = picture(s->g, &a, s->w, s->h, true, HALF) && behind(s, &b, keeps, true); // the smaller copies have no room in the pictures there are
    else if (!!keeps != s->keeps) ok = behind(s, &b, keeps, blurs);
    if (!ok) {
        drop_picture(&a), drop_picture(&b);
        wgpuRenderPipelineRelease(next);
        return 0;
    }
    wgpuRenderPipelineRelease(s->draws);
    s->draws = next;
    if (larger) {
        drop_picture(&s->pictures[0]), drop_picture(&s->pictures[1]);
        s->pictures[0] = a, s->pictures[1] = b, s->turn = 0;
    } else if (b.t) {
        // The first is the last one drawn when it had no other.
        drop_picture(&s->pictures[1]);
        s->pictures[1] = b, s->turn = 1;
    }
    s->keeps = keeps, s->blurs = blurs;
    return 1;
}

// What the next picture is drawn from. Its pieces follow, then `vs_show`.
int32_t vs_begin(uint64_t h, const uint8_t *frame, uint64_t fn, const uint8_t *params, uint64_t pn, const float *heard, uint64_t hn) {
    Stage *s = (Stage *)(uintptr_t)h;
    if (s->lost || fn > 256 || pn > PARAMS || pn % 4 || fn % 4) {
        if (!s->lost) snprintf(why, sizeof why, "it has too many sliders");
        return 0;
    }
    wgpuQueueWriteBuffer(s->g.queue, s->frame, 0, frame, fn);
    if (pn) wgpuQueueWriteBuffer(s->g.queue, s->params, 0, params, pn);
    wgpuQueueWriteBuffer(s->g.queue, s->heard, 0, heard, hn * 4);
    uint64_t i = s->keeps ? s->turn % 2 : 0;
    WGPUBindGroupEntry b[5];
    for (int k = 0; k < 5; k++) b[k] = (WGPUBindGroupEntry)WGPU_BIND_GROUP_ENTRY_INIT, b[k].binding = (uint32_t)k;
    b[0].buffer = s->frame, b[0].size = (fn + 15) / 16 * 16;
    b[1].buffer = s->params, b[1].size = pn ? (pn + 15) / 16 * 16 : 16;
    b[2].buffer = s->heard, b[2].size = hn * 4;
    b[3].textureView = s->pictures[1 - i].all;
    b[4].sampler = s->smooth;
    WGPUBindGroupDescriptor d = WGPU_BIND_GROUP_DESCRIPTOR_INIT;
    d.layout = s->reads, d.entries = b, d.entryCount = 5;
    if (s->now) wgpuBindGroupRelease(s->now);
    s->now = wgpuDeviceCreateBindGroup(s->g.device, &d);
    return 1;
}

// Draws a piece of it and waits. Answers the seconds the GPU took, below 0 when it is gone.
double vs_piece(uint64_t h, uint32_t x, uint32_t y, uint32_t w, uint32_t hi) {
    Stage *s = (Stage *)(uintptr_t)h;
    uint64_t i = s->keeps ? s->turn % 2 : 0;
    WGPUCommandEncoder e = wgpuDeviceCreateCommandEncoder(s->g.device, NULL);
    WGPURenderPassEncoder r = onto(s, e, s->pictures[i].top, true, true);
    wgpuRenderPassEncoderSetPipeline(r, s->draws);
    wgpuRenderPassEncoderSetBindGroup(r, 0, s->now, 0, NULL);
    wgpuRenderPassEncoderSetScissorRect(r, x, y, w, hi);
    wgpuRenderPassEncoderDraw(r, 3, 1, 0, 0);
    wgpuRenderPassEncoderEnd(r);
    wgpuRenderPassEncoderRelease(r);
    double took;
    return finish(s, e, true, &took) ? took : -1;
}

// Shows the picture that is whole now, on `target` (see `vs_textures`) or, with 0, where `vs_pixels` reads it.
double vs_show(uint64_t h, uint64_t target, uint32_t count) {
    Stage *s = (Stage *)(uintptr_t)h;
    uint64_t i = s->keeps ? s->turn % 2 : 0;
    wgpuQueueWriteBuffer(s->g.queue, s->count, 0, (uint32_t[4]){count, 0, 0, 0}, 16);
    WGPUCommandEncoder e = wgpuDeviceCreateCommandEncoder(s->g.device, NULL);
    if (s->blurs) smaller(s, e, &s->pictures[i]);
    put(s, e, s->shows, s->pictures[i].top, target ? (WGPUTextureView)(uintptr_t)(target & ~(uint64_t)1) : s->out.top, true);
    double took;
    if (!finish(s, e, true, &took)) return -1;
    s->turn++;
    return took;
}

void vs_pixels(uint64_t h, uint8_t *out, uint64_t n) {
    Stage *s = (Stage *)(uintptr_t)h;
    uint32_t row = (s->w * 4 + 255) / 256 * 256;
    if (s->lost || n != (uint64_t)s->w * s->h * 4) return;
    WGPUBuffer b = buffer(s->g, (uint64_t)row * s->h, WGPUBufferUsage_MapRead | WGPUBufferUsage_CopyDst);
    WGPUCommandEncoder e = wgpuDeviceCreateCommandEncoder(s->g.device, NULL);
    WGPUTexelCopyTextureInfo from = WGPU_TEXEL_COPY_TEXTURE_INFO_INIT;
    from.texture = s->out.t;
    WGPUTexelCopyBufferInfo to = WGPU_TEXEL_COPY_BUFFER_INFO_INIT;
    to.buffer = b, to.layout.bytesPerRow = row, to.layout.rowsPerImage = s->h;
    wgpuCommandEncoderCopyTextureToBuffer(e, &from, &to, &(WGPUExtent3D){s->w, s->h, 1});
    WGPUCommandBuffer c = wgpuCommandEncoderFinish(e, NULL);
    wgpuCommandEncoderRelease(e);
    wgpuQueueSubmit(s->g.queue, 1, &c);
    wgpuCommandBufferRelease(c);
    _Atomic int done = 0;
    WGPUBufferMapCallbackInfo cb = WGPU_BUFFER_MAP_CALLBACK_INFO_INIT;
    cb.mode = WGPUCallbackMode_AllowSpontaneous, cb.callback = mapped, cb.userdata1 = &done;
    wgpuBufferMapAsync(b, WGPUMapMode_Read, 0, (uint64_t)row * s->h, cb);
    while (!atomic_load(&done)) wgpuDevicePoll(s->g.device, true, NULL);
    const uint8_t *p = done == 1 ? wgpuBufferGetConstMappedRange(b, 0, (uint64_t)row * s->h) : NULL;
    if (p) for (uint32_t y = 0; y < s->h; y++) memcpy(out + (uint64_t)y * s->w * 4, p + (uint64_t)y * row, (size_t)s->w * 4);
    if (p) wgpuBufferUnmap(b);
    wgpuBufferRelease(b);
}

// ---- textures of the window's device: a visual is drawn on them and the window shows them

// The window reads a picture as sRGB, and brightens it once more when it is not marked so. The visuals write finished sRGB
// values, so each of the n / 2 textures is made as sRGB for the window, and has a plain view to be drawn through: out holds
// the textures, then their views, which the lowest bit marks.
int32_t vs_textures(uint64_t w, uint64_t h, uint64_t *out, uint64_t n) {
    Gpu g;
    if (!gpu(&g)) return 0;
    WGPUTextureFormat plain = BGRA;
    WGPUTextureDescriptor d = WGPU_TEXTURE_DESCRIPTOR_INIT;
    d.usage = WGPUTextureUsage_RenderAttachment | WGPUTextureUsage_TextureBinding;
    d.size = (WGPUExtent3D){(uint32_t)w, (uint32_t)h, 1}, d.format = WGPUTextureFormat_BGRA8UnormSrgb;
    d.viewFormats = &plain, d.viewFormatCount = 1;
    WGPUTextureViewDescriptor v = WGPU_TEXTURE_VIEW_DESCRIPTOR_INIT;
    v.format = plain, v.dimension = WGPUTextureViewDimension_2D, v.mipLevelCount = 1, v.arrayLayerCount = 1;
    watch(g);
    for (uint64_t i = 0; i < n / 2; i++) {
        WGPUTexture t = wgpuDeviceCreateTexture(g.device, &d);
        out[i] = (uintptr_t)t;
        out[i + n / 2] = (uintptr_t)wgpuTextureCreateView(t, &v) | 1;
    }
    bool ok = went_well(g, "no room for the visual's pictures: ");
    if (!ok) for (uint64_t i = 0; i < n; i++) {
        if (out[i] & 1) wgpuTextureViewRelease((WGPUTextureView)(uintptr_t)(out[i] & ~(uint64_t)1));
        else wgpuTextureRelease((WGPUTexture)(uintptr_t)out[i]);
        out[i] = 0;
    }
    leave(g);
    return ok;
}
void vs_texture_free(uint64_t t) {
    if (!t) return;
    if (t & 1) wgpuTextureViewRelease((WGPUTextureView)(uintptr_t)(t & ~(uint64_t)1));
    else wgpuTextureRelease((WGPUTexture)(uintptr_t)t);
}
