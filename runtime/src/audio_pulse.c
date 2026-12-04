/*
 * audio_pulse.c - libpulse-simple.so.0 / libpulse.so.0 shim for Unity FMOD audio.
 *                 On Android: streams directly to AAudio (AAUDIO_CONTENT_TYPE_MUSIC + soft limiter).
 *                 On Linux host: timed silent sink so FMOD pacing stays real-time.
 */
#define _GNU_SOURCE
#include "sh_rt.h"

#include <math.h>
#include <pthread.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

#ifdef __ANDROID__
#include <aaudio/AAudio.h>
#endif

/* PulseAudio sample spec layout (matches <pulse/sample.h>) */
typedef struct {
    int32_t  format;   /* 0=U8, 3=S16LE, 5=FLOAT32LE */
    uint32_t rate;
    uint8_t  channels;
} PaSampleSpec;

typedef struct {
    uint32_t rate;
    int      channels;
    int      format;
    int      bytes_per_frame;
#ifdef __ANDROID__
    AAudioStream *stream;
#endif
    int64_t  next_ns;
    int      closed;
} FakePaSimple;

static int64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

#ifdef __ANDROID__
static inline float soft_limit(float x)
{
    const float knee = 0.85f;
    float a = fabsf(x);
    if (a <= knee) return x;
    float over = (a - knee) / (1.0f - knee);
    float out = knee + (1.0f - knee) * tanhf(over);
    return x < 0.0f ? -out : out;
}
#endif

static int32_t shim_pa_simple_new(SeCpu *c)
{
    /* pa_simple_new(server, name, dir, dev, stream_name, ss, map, attr, error) */
    int dir = (int)ARG2(c);
    const PaSampleSpec *ss = (const PaSampleSpec *)(uintptr_t)ARG5(c);
    int *err = (int *)(uintptr_t)SARG(c, 2);
    if (dir != 1) { /* only PA_STREAM_PLAYBACK=1 */
        if (err) *err = 1;
        return sh_ret(c, 0);
    }
    FakePaSimple *p = calloc(1, sizeof(*p));
    p->rate = (ss && ss->rate) ? ss->rate : 48000;
    p->channels = (ss && ss->channels) ? ss->channels : 2;
    p->format = ss ? ss->format : 3;
    int bps = (p->format == 5) ? 4 : (p->format == 0 ? 1 : 2);
    p->bytes_per_frame = bps * p->channels;
    p->next_ns = now_ns();

#ifdef __ANDROID__
    AAudioStreamBuilder *b = NULL;
    if (AAudio_createStreamBuilder(&b) == AAUDIO_OK && b) {
        AAudioStreamBuilder_setDirection(b, AAUDIO_DIRECTION_OUTPUT);
        AAudioStreamBuilder_setSharingMode(b, AAUDIO_SHARING_MODE_SHARED);
        AAudioStreamBuilder_setPerformanceMode(b, AAUDIO_PERFORMANCE_MODE_LOW_LATENCY);
        AAudioStreamBuilder_setUsage(b, AAUDIO_USAGE_GAME);
        AAudioStreamBuilder_setContentType(b, AAUDIO_CONTENT_TYPE_MUSIC);
        AAudioStreamBuilder_setSampleRate(b, (int32_t)p->rate);
        AAudioStreamBuilder_setChannelCount(b, p->channels);
        AAudioStreamBuilder_setFormat(b, AAUDIO_FORMAT_PCM_FLOAT);
        if (AAudioStreamBuilder_openStream(b, &p->stream) == AAUDIO_OK && p->stream) {
            AAudioStream_setBufferSizeInFrames(p->stream, AAudioStream_getFramesPerBurst(p->stream) * 3);
            AAudioStream_requestStart(p->stream);
            sh_log("[AUDIO] AAudio opened: rate=%u ch=%d fmt=%d", p->rate, p->channels, p->format);
        } else {
            p->stream = NULL;
        }
        AAudioStreamBuilder_delete(b);
    }
#else
    sh_log("[AUDIO] PulseAudio silent timed sink: rate=%u ch=%d fmt=%d", p->rate, p->channels, p->format);
#endif
    if (err) *err = 0;
    return sh_ret(c, (uint64_t)(uintptr_t)p);
}

static int32_t shim_pa_simple_write(SeCpu *c)
{
    FakePaSimple *p = (FakePaSimple *)(uintptr_t)ARG0(c);
    const uint8_t *data = (const uint8_t *)(uintptr_t)ARG1(c);
    size_t bytes = (size_t)ARG2(c);
    int *err = (int *)(uintptr_t)ARG3(c);
    if (!p || !data || !bytes) {
        if (err) *err = 0;
        return sh_ret(c, 0);
    }
    int frames = (int)(bytes / (size_t)(p->bytes_per_frame > 0 ? p->bytes_per_frame : 4));
#ifdef __ANDROID__
    if (p->stream && frames > 0) {
        float tmp[4096];
        int total_samples = frames * p->channels;
        int off = 0;
        while (off < total_samples) {
            int chunk = total_samples - off;
            if (chunk > 4096) chunk = 4096;
            if (p->format == 5) {
                const float *src = (const float *)data + off;
                for (int i = 0; i < chunk; i++) tmp[i] = soft_limit(src[i]);
            } else if (p->format == 3) {
                const int16_t *src = (const int16_t *)data + off;
                for (int i = 0; i < chunk; i++) tmp[i] = soft_limit(src[i] / 32768.0f);
            } else {
                for (int i = 0; i < chunk; i++) tmp[i] = ((int)data[off + i] - 128) / 128.0f;
            }
            AAudioStream_write(p->stream, tmp, chunk / p->channels, 50000000LL);
            off += chunk;
        }
        if (err) *err = 0;
        return sh_ret(c, 0);
    }
#endif
    /* Timed silent fallback */
    int64_t dur_ns = (int64_t)frames * 1000000000LL / (p->rate ? p->rate : 48000);
    p->next_ns += dur_ns;
    int64_t rem = p->next_ns - now_ns();
    if (rem > 0 && rem < 100000000LL) {
        struct timespec ts = { 0, rem };
        nanosleep(&ts, NULL);
    } else if (rem < -200000000LL) {
        p->next_ns = now_ns();
    }
    if (err) *err = 0;
    return sh_ret(c, 0);
}

static int32_t shim_pa_simple_free(SeCpu *c)
{
    FakePaSimple *p = (FakePaSimple *)(uintptr_t)ARG0(c);
    if (p) {
#ifdef __ANDROID__
        if (p->stream) {
            AAudioStream_requestStop(p->stream);
            AAudioStream_close(p->stream);
        }
#endif
        free(p);
    }
    return sh_ret_void(c);
}

static int32_t shim_pa_simple_get_latency(SeCpu *c)
{
    int *err = (int *)(uintptr_t)ARG1(c);
    if (err) *err = 0;
    return sh_ret(c, 15000); /* 15 ms */
}

static int32_t shim_pa_strerror(SeCpu *c)
{
    static const char ok[] = "OK";
    return sh_ret(c, (uint64_t)(uintptr_t)ok);
}

static int32_t shim_pa_channel_map_init_auto(SeCpu *c)
{
    uint8_t *map = (uint8_t *)(uintptr_t)ARG0(c);
    unsigned ch = (unsigned)ARG1(c);
    if (map) {
        map[0] = (uint8_t)ch;
        for (unsigned i = 0; i < ch && i < 32; i++) ((int32_t *)(map + 4))[i] = (int32_t)(i + 1);
    }
    return sh_ret(c, (uint64_t)(uintptr_t)map);
}

static int32_t shim_pa_ret_null(SeCpu *c) { return sh_ret(c, 0); }
static int32_t shim_pa_ret_fake(SeCpu *c) { return sh_ret(c, 0x50A00001ULL); }
static int32_t shim_pa_context_get_state(SeCpu *c) { return sh_ret(c, 4); /* PA_CONTEXT_READY */ }
static int32_t shim_pa_operation_get_state(SeCpu *c) { return sh_ret(c, 1); /* PA_OPERATION_DONE */ }

/* PulseAudio pa_sink_info (minimal x86-64 prefix: name, index, description, sample_spec, channel_map) */
typedef struct {
    const char *name;
    uint32_t    index;
    uint32_t    _pad0;
    const char *description;
    PaSampleSpec sample_spec;
    uint8_t     _pad1[3];
    uint8_t     channel_map[136];
    uint8_t     rest[256];
} FakePaSinkInfo;

static int32_t shim_pa_context_get_sink_info_list(SeCpu *c)
{
    uint64_t ctx = ARG0(c);
    uint64_t cb  = ARG1(c);
    uint64_t ud  = ARG2(c);
    if (cb) {
        FakePaSinkInfo si;
        memset(&si, 0, sizeof(si));
        si.name = "default";
        si.index = 0;
        si.description = "Android AAudio Output";
        si.sample_spec.format = 3; /* PA_SAMPLE_S16LE */
        si.sample_spec.rate = 48000;
        si.sample_spec.channels = 2;
        si.channel_map[0] = 2;
        ((int32_t *)(si.channel_map + 4))[0] = 1;
        ((int32_t *)(si.channel_map + 4))[1] = 2;
        sh_call_guest(cb, 4, ctx, (uint64_t)(uintptr_t)&si, 0, ud, 0, 0);
        sh_call_guest(cb, 4, ctx, 0, 1, ud, 0, 0);
    }
    return sh_ret(c, 0x50A00002ULL);
}

static int32_t shim_pa_context_get_source_info_list(SeCpu *c)
{
    uint64_t ctx = ARG0(c);
    uint64_t cb  = ARG1(c);
    uint64_t ud  = ARG2(c);
    if (cb) sh_call_guest(cb, 4, ctx, 0, 1, ud, 0, 0);
    return sh_ret(c, 0x50A00003ULL);
}

uint64_t sh_pulse_dlsym(const char *name)
{
    if (!name) return 0;
    if (strcmp(name, "pa_simple_new") == 0) return sh_register_thunk(name, shim_pa_simple_new);
    if (strcmp(name, "pa_simple_write") == 0) return sh_register_thunk(name, shim_pa_simple_write);
    if (strcmp(name, "pa_simple_free") == 0) return sh_register_thunk(name, shim_pa_simple_free);
    if (strcmp(name, "pa_simple_get_latency") == 0) return sh_register_thunk(name, shim_pa_simple_get_latency);
    if (strcmp(name, "pa_strerror") == 0) return sh_register_thunk(name, shim_pa_strerror);
    if (strcmp(name, "pa_channel_map_init_auto") == 0) return sh_register_thunk(name, shim_pa_channel_map_init_auto);
    if (strcmp(name, "pa_mainloop_new") == 0 || strcmp(name, "pa_mainloop_get_api") == 0 ||
        strcmp(name, "pa_context_new") == 0)
        return sh_register_thunk(name, shim_pa_ret_fake);
    if (strcmp(name, "pa_context_get_state") == 0) return sh_register_thunk(name, shim_pa_context_get_state);
    if (strcmp(name, "pa_operation_get_state") == 0) return sh_register_thunk(name, shim_pa_operation_get_state);
    if (strcmp(name, "pa_context_get_sink_info_list") == 0) return sh_register_thunk(name, shim_pa_context_get_sink_info_list);
    if (strcmp(name, "pa_context_get_source_info_list") == 0) return sh_register_thunk(name, shim_pa_context_get_source_info_list);
    if (strncmp(name, "pa_", 3) == 0) return sh_register_thunk(name, shim_pa_ret_null);
    return 0;
}
