// SDL owns the device thread. All samples and voice state are owned by this
// stream until CloseAudioDevice joins the callback. No borrowed Blood pointers
// or GPU memory survive a call. Only the latest 64-bit command changes live.
#include <SDL2/SDL_audio.h>
#include <dlfcn.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    float cursor, gain, rate;
    uint32_t previous;
} Voice;
typedef void (*Mix)(Voice *, const float *, size_t, float *, size_t, uint32_t, uint64_t);
typedef struct {
    void *lib;
    SDL_AudioDeviceID device;
    void (*close)(SDL_AudioDeviceID);
    void (*quit)(void);
    Mix mix;
    _Atomic uint64_t command;
    struct {
        float *pcm;
        size_t count;
        Voice state;
    } clips[6];
} Stream;

static_assert(ATOMIC_LLONG_LOCK_FREE == 2 && sizeof(Voice) == 16);

static void render(void *userdata, Uint8 *bytes, int len) {
    Stream *s = userdata;
    if (len <= 0) return;
    memset(bytes, 0, (size_t)len);
    uint64_t command = atomic_load_explicit(&s->command, memory_order_relaxed);
    if (!command) return;
    size_t count = (size_t)len / sizeof(float);
    float *out = (float *)bytes;
    for (uint32_t i = 0; i < SDL_arraysize(s->clips); ++i) {
        if (s->clips[i].pcm) {
            s->mix(&s->clips[i].state, s->clips[i].pcm, s->clips[i].count, out, count, i, command);
        }
    }
    for (size_t i = 0; i < count; ++i) {
        if (out[i] > 1.f) out[i] = 1.f;
        if (out[i] < -1.f) out[i] = -1.f;
    }
}

void vc_audio_close(uint64_t handle) {
    Stream *s = (Stream *)(uintptr_t)handle;
    if (!s) return;
    if (s->device) s->close(s->device);
    if (s->quit) s->quit();
    if (s->lib) dlclose(s->lib);
    for (size_t i = 0; i < SDL_arraysize(s->clips); ++i) free(s->clips[i].pcm);
    free(s);
}

uint64_t vc_audio_open(Mix mix) {
    Stream *s = calloc(1, sizeof(*s));
    if (!s || !mix) { free(s); return 0; }
    s->lib = dlopen("libSDL2-2.0.so.0", RTLD_NOW | RTLD_LOCAL);
    if (!s->lib) { free(s); return 0; }
    int (*init)(const char *) = dlsym(s->lib, "SDL_AudioInit");
    void (*quit)(void) = dlsym(s->lib, "SDL_AudioQuit");
    SDL_AudioDeviceID (*open_device)(const char *, int, const SDL_AudioSpec *,
                                     SDL_AudioSpec *, int) = dlsym(s->lib, "SDL_OpenAudioDevice");
    s->close = dlsym(s->lib, "SDL_CloseAudioDevice");
    s->mix = mix;
    atomic_init(&s->command, 0);
    if (init && quit && open_device && s->close && init(NULL) == 0) {
        s->quit = quit;
        const SDL_AudioSpec spec = {
            .freq = 48000, .format = AUDIO_F32SYS, .channels = 2, .samples = 256,
            .callback = render, .userdata = s,
        };
        s->device = open_device(NULL, 0, &spec, NULL, 0);
        if (s->device) return (uint64_t)(uintptr_t)s;
    }
    vc_audio_close((uint64_t)(uintptr_t)s);
    return 0;
}

// Called only at startup while the device is paused.
int32_t vc_audio_upload(uint64_t handle, uint32_t i, const float *pcm, size_t count) {
    Stream *s = (Stream *)(uintptr_t)handle;
    if (!s || i >= SDL_arraysize(s->clips) || s->clips[i].pcm || !pcm ||
        count < 4 || count % 2 || count > SIZE_MAX / sizeof(float)) return 0;
    float *copy = malloc(count * sizeof(float));
    if (!copy) return 0;
    memcpy(copy, pcm, count * sizeof(float));
    s->clips[i].pcm = copy;
    s->clips[i].count = count;
    return 1;
}

int32_t vc_audio_start(uint64_t handle) {
    Stream *s = (Stream *)(uintptr_t)handle;
    void (*pause_device)(SDL_AudioDeviceID, int) = dlsym(s->lib, "SDL_PauseAudioDevice");
    if (!pause_device) return 0;
    pause_device(s->device, 0);
    return 1;
}

void vc_audio_publish(uint64_t handle, uint64_t command) {
    Stream *s = (Stream *)(uintptr_t)handle;
    atomic_store_explicit(&s->command, command, memory_order_relaxed);
}
