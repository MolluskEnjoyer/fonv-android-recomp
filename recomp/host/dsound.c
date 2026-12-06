// DirectSound8 — silent scaffold for M2: buffers are real guest memory and the play cursor
// advances in real time (games pace streaming off it), but nothing reaches the speakers yet.
// M4 mixes playing buffers into a CoreAudio output unit.
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include "com.h"
#include <pthread.h>
#ifdef __ANDROID__
#include "android_audio.h"
#include <android/log.h>
#include <stdatomic.h>
static pthread_mutex_t ds_lock = PTHREAD_MUTEX_INITIALIZER;
static atomic_uint play_logs;
#endif

static uint32_t vt_ds, vt_buf, vt_3dbuf, vt_listener;

// buffer instance data (after the 12-byte COM header)
enum { B_SIZE = 0, B_DATA = 4, B_BPS = 8, B_FLAGS = 12, B_PLAYING = 16, B_LOOP = 20, B_T0LO = 24, B_T0HI = 28,
       B_POS = 32, B_FMT = 36 /* 20-byte WAVEFORMATEX copy */, B_VOLUME = 56, B_PAN = 60, B_FREQUENCY = 64, B_END = 68 };

static uint64_t now_ns(void) { return host_uptime_ns(); }

// Sample storage. A 16-byte prefix in front of the PCM holds a share count, because
// DuplicateSoundBuffer makes two buffers play the same memory and either may be released first.
// The storage goes back to the guest heap when its last buffer is released; before this, every
// sound the game ever played stayed allocated and the heap ran out after some minutes of play.
#define PCM_PREFIX 16
#ifdef __ANDROID__
static _Atomic uint64_t pcm_live_bytes, pcm_created, pcm_released;
static _Atomic uint32_t pcm_live;
void host_dsound_heap_stats(uint64_t *live_bytes, uint32_t *live, uint64_t *created, uint64_t *released) {
    *live_bytes = atomic_load_explicit(&pcm_live_bytes, memory_order_relaxed);
    *live = atomic_load_explicit(&pcm_live, memory_order_relaxed);
    *created = atomic_load_explicit(&pcm_created, memory_order_relaxed);
    *released = atomic_load_explicit(&pcm_released, memory_order_relaxed);
}
#define PCM_COUNT(statement) statement
#else
#define PCM_COUNT(statement)
#endif
static uint32_t pcm_new(uint32_t size) {
    uint32_t block = gmalloc(size + PCM_PREFIX);
    P32(block, 1); P32(block + 4, size);
    PCM_COUNT(atomic_fetch_add_explicit(&pcm_live_bytes, size, memory_order_relaxed);
              atomic_fetch_add_explicit(&pcm_live, 1, memory_order_relaxed);
              atomic_fetch_add_explicit(&pcm_created, 1, memory_order_relaxed));
    return block + PCM_PREFIX;
}
static void pcm_share(uint32_t data) {
    if (data) __atomic_add_fetch((uint32_t *)(void *)(MEM + data - PCM_PREFIX), 1, __ATOMIC_SEQ_CST);
}
static void pcm_drop(uint32_t data) {
    if (!data) return;
    uint32_t block = data - PCM_PREFIX;
    if (__atomic_sub_fetch((uint32_t *)(void *)(MEM + block), 1, __ATOMIC_SEQ_CST)) return;
    PCM_COUNT(atomic_fetch_sub_explicit(&pcm_live_bytes, G32(block + 4), memory_order_relaxed);
              atomic_fetch_sub_explicit(&pcm_live, 1, memory_order_relaxed);
              atomic_fetch_add_explicit(&pcm_released, 1, memory_order_relaxed));
    gfree(block);
}
// Released interface objects are small, so they are kept for a while before their block is
// reused: a late call through a pointer the game already released then still finds an inert
// object (no samples, no voice) instead of whatever was allocated in its place.
#define RETIRED_MAX 4096
static uint32_t retired[RETIRED_MAX];
static unsigned retired_next;
static pthread_mutex_t retired_lock = PTHREAD_MUTEX_INITIALIZER;
static void retire_object(uint32_t object) {
    pthread_mutex_lock(&retired_lock);
    uint32_t oldest = retired[retired_next];
    retired[retired_next] = object;
    retired_next = (retired_next + 1) % RETIRED_MAX;
    pthread_mutex_unlock(&retired_lock);
    if (oldest) gfree(oldest);
}
static void Sub_Release(CPU *c) {            // 3D buffer / listener views: they own only their block
    uint32_t object = COM_THIS(c);
    if (com_release_count(c) == 1) retire_object(object);
}

static void publish_control(uint32_t b, uint32_t position, int playing) {
#ifdef __ANDROID__
    uint32_t d = COM_DATA(b);
    android_audio_control(b, playing, G32(d + B_LOOP), position,
        (int32_t)G32(d + B_VOLUME), (int32_t)G32(d + B_PAN), G32(d + B_FREQUENCY));
#else
    (void)b; (void)position; (void)playing;
#endif
}
static int publish_pcm(uint32_t b) {
#ifdef __ANDROID__
    uint32_t d = COM_DATA(b), size = G32(d + B_SIZE), wfx = d + B_FMT;
    if (!size) return 1; // Primary buffer selects the device format; it has no sample storage.
    if (LD(MEM + wfx, 2) != 1) return 0;
    return android_audio_buffer(b, MEM + G32(d + B_DATA), size, LD(MEM + wfx + 2, 2),
        LD(MEM + wfx + 14, 2), G32(wfx + 4));
#else
    (void)b; return 1;
#endif
}
static uint32_t play_cursor(uint32_t b) {
#ifdef __ANDROID__
    int playing = 0; uint32_t position = android_audio_position(b, &playing);
    P32(COM_DATA(b) + B_PLAYING, playing);
    return position;
#else
    uint32_t d = COM_DATA(b), size = G32(d + B_SIZE);
    if (!size) return 0;
    if (!G32(d + B_PLAYING)) return G32(d + B_POS) % size;
    uint64_t t0 = ((uint64_t)G32(d + B_T0HI) << 32) | G32(d + B_T0LO);
    uint64_t bytes = (now_ns() - t0) * G32(d + B_BPS) / 1000000000ull + G32(d + B_POS);
    if (!G32(d + B_LOOP) && bytes >= size) { P32(d + B_PLAYING, 0); P32(d + B_POS, 0); return 0; }
    return (uint32_t)(bytes % size);
#endif
}

static const uint8_t IID_3DBUFFER[4] = {0x86, 0x9a, 0x9f, 0x27}, IID_3DLISTENER[4] = {0x84, 0x9a, 0x9f, 0x27};

static void Buf_QueryInterface(CPU *c) {
    uint32_t iid = ARG(c, 1), out = ARG(c, 2), self = COM_THIS(c);
    if (!memcmp(MEM + iid, IID_3DBUFFER, 4)) { uint32_t o = com_new(vt_3dbuf, 4); P32(COM_DATA(o), self); P32(out, o); RET(c, 0, 3); return; }
    if (!memcmp(MEM + iid, IID_3DLISTENER, 4)) { uint32_t o = com_new(vt_listener, 4); P32(COM_DATA(o), self); P32(out, o); RET(c, 0, 3); return; }
    P32(self + 4, G32(self + 4) + 1);
    P32(out, self); RET(c, 0, 3);    // IDirectSoundBuffer8 / IDirectSoundBuffer: same object
}
static void Buf_GetCaps(CPU *c) { uint32_t p = ARG(c, 1), d = COM_DATA(COM_THIS(c)); P32(p + 4, G32(d + B_FLAGS)); P32(p + 8, G32(d + B_SIZE)); P32(p + 12, 0); P32(p + 16, 0); RET(c, 0, 2); }
static void Buf_GetCurrentPosition(CPU *c) {
    uint32_t pc = play_cursor(COM_THIS(c)), size = G32(COM_DATA(COM_THIS(c)) + B_SIZE);
    if (ARG(c, 1)) P32(ARG(c, 1), pc);
    if (ARG(c, 2)) P32(ARG(c, 2), size ? (pc + G32(COM_DATA(COM_THIS(c)) + B_BPS) / 50) % size : 0);  // write cursor ~20 ms ahead
    RET(c, 0, 3);
}
static void Buf_GetFormat(CPU *c) {
    uint32_t d = COM_DATA(COM_THIS(c)), out = ARG(c, 1), n = ARG(c, 2);
    if (out) memcpy(MEM + out, MEM + d + B_FMT, n < 18 ? n : 18);
    if (ARG(c, 3)) P32(ARG(c, 3), 18);
    RET(c, 0, 4);
}
static void Buf_GetStatus(CPU *c) { play_cursor(COM_THIS(c)); uint32_t d = COM_DATA(COM_THIS(c)); P32(ARG(c, 1), G32(d + B_PLAYING) ? (1 | (G32(d + B_LOOP) ? 4 : 0)) : 0); RET(c, 0, 2); }
static void Buf_Lock(CPU *c) {
    uint32_t d = COM_DATA(COM_THIS(c)), size = G32(d + B_SIZE), data = G32(d + B_DATA);
    uint32_t off = ARG(c, 1), n = ARG(c, 2), flags = ARG(c, 7);
    if (flags & 2) n = size;                       // DSBLOCK_ENTIREBUFFER
    if (flags & 1) off = play_cursor(COM_THIS(c)); // DSBLOCK_FROMWRITECURSOR (approximately)
    if (!size) { RET(c, 0x80070057u, 8); return; }
    off %= size; if (n > size) n = size;
    uint32_t first = off + n <= size ? n : size - off;
    P32(ARG(c, 3), data + off); P32(ARG(c, 4), first);
    if (ARG(c, 5)) P32(ARG(c, 5), first < n ? data : 0);
    if (ARG(c, 6)) P32(ARG(c, 6), n - first);
    RET(c, 0, 8);
}
static void Buf_Play(CPU *c) {
    uint32_t d = COM_DATA(COM_THIS(c)); uint64_t t = now_ns();
    if (!G32(d + B_PLAYING)) { P32(d + B_T0LO, (uint32_t)t); P32(d + B_T0HI, (uint32_t)(t >> 32)); }
    P32(d + B_PLAYING, 1); P32(d + B_LOOP, ARG(c, 3) & 1);
    publish_control(COM_THIS(c), UINT32_MAX, 1);
#ifdef __ANDROID__
    if (atomic_fetch_add_explicit(&play_logs, 1, memory_order_relaxed) < 256)
        __android_log_print(ANDROID_LOG_DEBUG, "FNVAudio",
            "Play buffer=%08x bytes=%u rate=%u volume=%d loop=%u", COM_THIS(c),
            G32(d+B_SIZE), G32(d+B_FMT+4), (int32_t)G32(d+B_VOLUME), G32(d+B_LOOP));
#endif
    RET(c, 0, 4);
}
static void Buf_Stop(CPU *c) { uint32_t b = COM_THIS(c), d = COM_DATA(b); P32(d + B_POS, play_cursor(b)); P32(d + B_PLAYING, 0); publish_control(b, UINT32_MAX, 0); RET(c, 0, 1); }
static void Buf_SetCurrentPosition(CPU *c) {
    uint32_t d = COM_DATA(COM_THIS(c)); uint64_t t = now_ns();
    P32(d + B_POS, ARG(c, 1)); publish_control(COM_THIS(c), ARG(c, 1), -1); P32(d + B_T0LO, (uint32_t)t); P32(d + B_T0HI, (uint32_t)(t >> 32));
    RET(c, 0, 2);
}
static void Buf_SetFormat(CPU *c) { uint32_t d = COM_DATA(COM_THIS(c)); memcpy(MEM + d + B_FMT, MEM + ARG(c, 1), 18); P32(d + B_BPS, G32(ARG(c, 1) + 8)); RET(c, 0, 2); }
static void Buf_GetVolume(CPU *c) { P32(ARG(c, 1), G32(COM_DATA(COM_THIS(c)) + B_VOLUME)); RET(c, 0, 2); }
static void Buf_GetPan(CPU *c) { P32(ARG(c, 1), G32(COM_DATA(COM_THIS(c)) + B_PAN)); RET(c, 0, 2); }
static void Buf_SetVolume(CPU *c) {
    int32_t value = ARG(c, 1); if (value < -10000 || value > 0) { RET(c, 0x80070057u, 2); return; }
    P32(COM_DATA(COM_THIS(c)) + B_VOLUME, value); publish_control(COM_THIS(c), UINT32_MAX, -1); RET(c, 0, 2);
}
static void Buf_SetPan(CPU *c) {
    int32_t value = ARG(c, 1); if (value < -10000 || value > 10000) { RET(c, 0x80070057u, 2); return; }
    P32(COM_DATA(COM_THIS(c)) + B_PAN, value); publish_control(COM_THIS(c), UINT32_MAX, -1); RET(c, 0, 2);
}
static void Buf_SetFrequency(CPU *c) {
    uint32_t value = ARG(c, 1); if (value && (value < 100 || value > 200000)) { RET(c, 0x80070057u, 2); return; }
    P32(COM_DATA(COM_THIS(c)) + B_FREQUENCY, value); publish_control(COM_THIS(c), UINT32_MAX, -1); RET(c, 0, 2);
}
static void Buf_Release(CPU *c) {
    uint32_t b = COM_THIS(c);
    if (com_release_count(c) != 1) return;       // still referenced, or a stray release on a dead object
    uint32_t d = COM_DATA(b);
    P32(d + B_PLAYING, 0); publish_control(b, UINT32_MAX, 0);
#ifdef __ANDROID__
    android_audio_remove(b);                     // the mixer plays its own copy; nothing reads the guest PCM now
#endif
    uint32_t data = G32(d + B_DATA);
    P32(d + B_DATA, 0); P32(d + B_SIZE, 0);
    pcm_drop(data);
    retire_object(b);
}
static void Buf_GetFrequency(CPU *c) { P32(ARG(c, 1), (G32(COM_DATA(COM_THIS(c)) + B_FREQUENCY) ? G32(COM_DATA(COM_THIS(c)) + B_FREQUENCY) : G32(COM_DATA(COM_THIS(c)) + B_FMT + 4))); RET(c, 0, 2); }
static void Buf_Unlock(CPU *c) { RET(c, publish_pcm(COM_THIS(c)) ? 0 : 0x80070057u, 5); }
COM_STUB_OK(Buf_Set1, 1)
COM_STUB_OK(Buf_Restore, 0)
COM_STUB_OK(Buf_Initialize, 2)
static void Buf_SetFX(CPU *c) { RET(c, 0, 4); }
// GetObjectInPath(object class, index, interface, out): hands out the effect object that SetFX
// attached. No effect processing exists here, so there is none, and the call reports that the way
// DirectSound does. The game asks after SetFX in two places and plays the sound unprocessed when
// the call fails: distortion for voices flagged as modulated (guest 0xaecf8f, sound flag
// 0x80000) and reverb when bEnableEnviroEffectsOnPC is set (guest 0xaf189f). Left unimplemented,
// the first modulated voice line stopped the game and dropped to the launcher.
static void Buf_GetObjectInPath(CPU *c) {
    uint32_t out = ARG(c, 4);
    if (out) P32(out, 0);
#ifdef __ANDROID__
    static atomic_uint effect_logs;
    if (atomic_fetch_add_explicit(&effect_logs, 1, memory_order_relaxed) < 4)
        __android_log_print(ANDROID_LOG_INFO, "FNVAudio",
            "Effect object requested for buffer=%08x; effects are not implemented, the sound plays unprocessed", COM_THIS(c));
#endif
    RET(c, 0x88781161u, 5);                      // DSERR_OBJECTNOTFOUND
}

static const ComMethod buf_methods[] = {
    {"QueryInterface", Buf_QueryInterface, 2}, {"AddRef", com_AddRef, 0}, {"Release", Buf_Release, 0},
    {"GetCaps", Buf_GetCaps, 1}, {"GetCurrentPosition", Buf_GetCurrentPosition, 2}, {"GetFormat", Buf_GetFormat, 3},
    {"GetVolume", Buf_GetVolume, 1}, {"GetPan", Buf_GetPan, 1}, {"GetFrequency", Buf_GetFrequency, 1},
    {"GetStatus", Buf_GetStatus, 1}, {"Initialize", Buf_Initialize, 2}, {"Lock", Buf_Lock, 7},
    {"Play", Buf_Play, 3}, {"SetCurrentPosition", Buf_SetCurrentPosition, 1}, {"SetFormat", Buf_SetFormat, 1},
    {"SetVolume", Buf_SetVolume, 1}, {"SetPan", Buf_SetPan, 1}, {"SetFrequency", Buf_SetFrequency, 1}, {"Stop", Buf_Stop, 0},
    {"Unlock", Buf_Unlock, 4}, {"Restore", Buf_Restore, 0}, {"SetFX", Buf_SetFX, 3},
    {"AcquireResources", NULL, 3}, {"GetObjectInPath", Buf_GetObjectInPath, 4},
};

// IDirectSound3DBuffer / IDirectSound3DListener: positional parameters are accepted and dropped
static void S3D_QI(CPU *c) { P32(ARG(c, 2), 0); RET(c, 0x80004002u, 3); }
#define S3(n, k) static void n(CPU *c) { RET(c, 0, (k) + 1); }
S3(S3_1, 1) S3(S3_2, 2) S3(S3_3, 3) S3(S3_4, 4) S3(S3_7, 7) S3(S3_0, 0)
static void S3_GetZero(CPU *c) { if (ARG(c, 1)) memset(MEM + ARG(c, 1), 0, 4); RET(c, 0, 2); }
static const ComMethod buf3d_methods[] = {
    {"QueryInterface", S3D_QI, 2}, {"AddRef", com_AddRef, 0}, {"Release", Sub_Release, 0},
    {"GetAllParameters", S3_1, 1}, {"GetConeAngles", S3_2, 2}, {"GetConeOrientation", S3_1, 1},
    {"GetConeOutsideVolume", S3_GetZero, 1}, {"GetMaxDistance", S3_GetZero, 1}, {"GetMinDistance", S3_GetZero, 1},
    {"GetMode", S3_GetZero, 1}, {"GetPosition", S3_1, 1}, {"GetVelocity", S3_1, 1}, {"SetAllParameters", S3_2, 2},
    {"SetConeAngles", S3_3, 3}, {"SetConeOrientation", S3_4, 4}, {"SetConeOutsideVolume", S3_2, 2},
    {"SetMaxDistance", S3_2, 2}, {"SetMinDistance", S3_2, 2}, {"SetMode", S3_2, 2}, {"SetPosition", S3_4, 4},
    {"SetVelocity", S3_4, 4},
};
static const ComMethod listener_methods[] = {
    {"QueryInterface", S3D_QI, 2}, {"AddRef", com_AddRef, 0}, {"Release", Sub_Release, 0},
    {"GetAllParameters", S3_1, 1}, {"GetDistanceFactor", S3_GetZero, 1}, {"GetDopplerFactor", S3_GetZero, 1},
    {"GetOrientation", S3_2, 2}, {"GetPosition", S3_1, 1}, {"GetRolloffFactor", S3_GetZero, 1},
    {"GetVelocity", S3_1, 1}, {"SetAllParameters", S3_2, 2}, {"SetDistanceFactor", S3_2, 2},
    {"SetDopplerFactor", S3_2, 2}, {"SetOrientation", S3_7, 7}, {"SetPosition", S3_4, 4},
    {"SetRolloffFactor", S3_2, 2}, {"SetVelocity", S3_4, 4}, {"CommitDeferredSettings", S3_0, 0},
};

// ---- IDirectSound8 ----------------------------------------------------------------------------
static void DS_CreateSoundBuffer(CPU *c) {
    uint32_t desc = ARG(c, 1), flags = G32(desc + 4), size = G32(desc + 8), wfx = G32(desc + 16);
    uint32_t b = com_new(vt_buf, B_END);
    uint32_t d = COM_DATA(b);
    P32(d + B_SIZE, size); P32(d + B_DATA, size ? pcm_new(size) : 0); P32(d + B_FLAGS, flags);
    if (wfx) { memcpy(MEM + d + B_FMT, MEM + wfx, 18); P32(d + B_BPS, G32(wfx + 8)); }
    else { P32(d + B_BPS, 44100 * 4); }
    if (!publish_pcm(b)) {
#ifdef __ANDROID__
        __android_log_print(ANDROID_LOG_WARN, "FNVAudio", "Rejected PCM buffer bytes=%u format=%u flags=%08x",
            size, wfx ? (unsigned)LD(MEM+wfx,2) : 0, flags);
#endif
        pcm_drop(G32(d + B_DATA)); gfree(b);
        P32(ARG(c, 2), 0); RET(c, 0x80070057u, 4); return;
    }
    P32(ARG(c, 2), b);
    RET(c, 0, 4);
}
static void DS_GetCaps(CPU *c) { uint32_t p = ARG(c, 1), n = G32(p); memset(MEM + p + 4, 0, n > 4 ? n - 4 : 0); RET(c, 0, 2); }
static void DS_GetSpeakerConfig(CPU *c) { P32(ARG(c, 1), 4 /* stereo */); RET(c, 0, 2); }
static void DS_Duplicate(CPU *c) {
    uint32_t src = ARG(c, 1), b = com_new(vt_buf, B_END);
    memcpy(MEM + COM_DATA(b), MEM + COM_DATA(src), B_END);
    P32(COM_DATA(b) + B_PLAYING, 0); P32(COM_DATA(b) + B_POS, 0);
    pcm_share(G32(COM_DATA(b) + B_DATA));
    if (!publish_pcm(b)) { pcm_drop(G32(COM_DATA(b) + B_DATA)); gfree(b); P32(ARG(c, 2), 0); RET(c, 0x80070057u, 3); return; }
    P32(ARG(c, 2), b); RET(c, 0, 3);
}
static void DS_QI(CPU *c) { P32(ARG(c, 2), COM_THIS(c)); RET(c, 0, 3); }
COM_STUB_OK(DS_SetCooperativeLevel, 2)
COM_STUB_OK(DS_Compact, 0)
COM_STUB_OK(DS_SetSpeakerConfig, 1)
COM_STUB_OK(DS_Initialize, 1)
COM_STUB_OK(DS_VerifyCertification, 1)

static const ComMethod ds_methods[] = {
    {"QueryInterface", DS_QI, 2}, {"AddRef", com_AddRef, 0}, {"Release", com_Release, 0},
    {"CreateSoundBuffer", DS_CreateSoundBuffer, 3}, {"GetCaps", DS_GetCaps, 1},
    {"DuplicateSoundBuffer", DS_Duplicate, 2}, {"SetCooperativeLevel", DS_SetCooperativeLevel, 2},
    {"Compact", DS_Compact, 0}, {"GetSpeakerConfig", DS_GetSpeakerConfig, 1},
    {"SetSpeakerConfig", DS_SetSpeakerConfig, 1}, {"Initialize", DS_Initialize, 1},
    {"VerifyCertification", DS_VerifyCertification, 1},
};

static void DirectSoundCreate8_(CPU *c) {
#ifdef __ANDROID__
    if (!android_audio_open()) { P32(ARG(c, 1), 0); RET(c, 0x88780078u, 3); return; }
    pthread_mutex_lock(&ds_lock);
#endif
    if (!vt_ds) {
        vt_ds = com_vtable("IDirectSound8", ds_methods, (int)(sizeof ds_methods / sizeof *ds_methods));
        vt_buf = com_vtable("IDirectSoundBuffer8", buf_methods, (int)(sizeof buf_methods / sizeof *buf_methods));
        vt_3dbuf = com_vtable("IDirectSound3DBuffer", buf3d_methods, (int)(sizeof buf3d_methods / sizeof *buf3d_methods));
        vt_listener = com_vtable("IDirectSound3DListener", listener_methods, (int)(sizeof listener_methods / sizeof *listener_methods));
    }
#ifdef __ANDROID__
    pthread_mutex_unlock(&ds_lock);
#endif
    P32(ARG(c, 1), com_new(vt_ds, 0));
    fprintf(stderr, "[dsound] DirectSoundCreate8 -> PCM device\n");
    RET(c, 0, 3);
}

const ShimTable dsound_shims = { (const Shim[]){ {"dsound#11", DirectSoundCreate8_}, {"DirectSoundCreate8", DirectSoundCreate8_} }, 2 };

#ifdef __ANDROID__
void host_dsound_reset(void) {
    android_audio_reset();
    atomic_store_explicit(&play_logs, 0, memory_order_relaxed);
    atomic_store_explicit(&pcm_live_bytes, 0, memory_order_relaxed);
    atomic_store_explicit(&pcm_live, 0, memory_order_relaxed);
    atomic_store_explicit(&pcm_created, 0, memory_order_relaxed);
    atomic_store_explicit(&pcm_released, 0, memory_order_relaxed);
    pthread_mutex_lock(&retired_lock);       // the guest heap is rebuilt per session: forget, do not free
    memset(retired, 0, sizeof retired); retired_next = 0;
    pthread_mutex_unlock(&retired_lock);
    vt_ds = vt_buf = vt_3dbuf = vt_listener = 0;
}
#endif
