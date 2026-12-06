// On-device check of the DirectSound release path: storage and objects are returned to the guest
// heap, shared storage survives until its last buffer goes, stray releases are harmless, and the
// mixer never sees a buffer id registered twice.
//
// gheap.c and dsound.c are included as text so the test can reach their static functions and
// counters; com.c is linked normally. Build and run with fork/tests/run_device_tests.sh.
#include <sys/mman.h>
#include "host/gheap.c"
#include "host/dsound.c"

#define CHECK(cond) do { if (!(cond)) { printf("FAIL line %d: %s\n", __LINE__, #cond); return 1; } } while (0)

// ---- stand-ins for the mixer and the import table ----
#define VOICES 8192
static uint32_t voices[VOICES]; static int voice_count, voice_errors, reject_all;
static int voice_find(uint32_t id) { for (int i = 0; i < VOICES; i++) if (voices[i] == id) return i; return -1; }
int android_audio_open(void) { return 1; }
void android_audio_reset(void) { memset(voices, 0, sizeof voices); voice_count = 0; }
int android_audio_buffer(uint32_t id, const void *pcm, uint32_t size, uint16_t channels, uint16_t bits, uint32_t rate) {
    (void)pcm; (void)size; (void)channels; (void)bits; (void)rate;
    if (reject_all) return 0;
    if (voice_find(id) >= 0) { voice_errors++; return 1; }      // an id must be removed before it is reused
    int slot = voice_find(0); if (slot < 0) { voice_errors++; return 1; }
    voices[slot] = id; voice_count++; return 1;
}
void android_audio_remove(uint32_t id) { int i = voice_find(id); if (i >= 0) { voices[i] = 0; voice_count--; } }
void android_audio_control(uint32_t id, int playing, int loop, uint32_t position, int volume, int pan, uint32_t frequency) {
    (void)id; (void)playing; (void)loop; (void)position; (void)volume; (void)pan; (void)frequency; }
uint32_t android_audio_position(uint32_t id, int *playing) { (void)id; *playing = 0; return 0; }
uint32_t host_register_import(const char *dll, const char *name, ShimFn function) {
    (void)dll; (void)name; (void)function; static uint32_t next = 0x20000000u; return next += 4; }

// ---- call a shim the way translated code does: return address at [ESP], arguments above it ----
static CPU cpu;
#define STACK 0x10100000u
static uint32_t call(ShimFn fn, int count, ...) {
    uint32_t esp = STACK - 256;
    __builtin_va_list ap; __builtin_va_start(ap, count);
    P32(esp, 0xdeadbeef);
    for (int i = 0; i < count; i++) P32(esp + 4 + 4 * i, __builtin_va_arg(ap, uint32_t));
    __builtin_va_end(ap);
    SETREG(&cpu, R_ESP, esp);
    fn(&cpu);
    return REG(&cpu, R_EAX);
}
#define SCRATCH 0x10000000u            // guest scratch: desc at +0, wave format at +64, out pointers at +128..
static uint32_t ds;
static uint32_t create(uint32_t size, uint16_t tag) {
    memset(MEM + SCRATCH, 0, 128);
    P32(SCRATCH, 36); P32(SCRATCH + 4, 0x100e0); P32(SCRATCH + 8, size); P32(SCRATCH + 16, size ? SCRATCH + 64 : 0);
    uint16_t channels = 1, bits = 16, align = 2; uint32_t rate = 22050, bps = 44100;
    memcpy(MEM + SCRATCH + 64, &tag, 2); memcpy(MEM + SCRATCH + 66, &channels, 2); memcpy(MEM + SCRATCH + 68, &rate, 4);
    memcpy(MEM + SCRATCH + 72, &bps, 4); memcpy(MEM + SCRATCH + 76, &align, 2); memcpy(MEM + SCRATCH + 78, &bits, 2);
    P32(SCRATCH + 128, 0x55555555);
    uint32_t hr = call(DS_CreateSoundBuffer, 4, ds, SCRATCH, SCRATCH + 128, 0u);
    uint32_t b = G32(SCRATCH + 128);
    return hr ? 0 : b;
}
static uint32_t release(uint32_t b) { return call(Buf_Release, 1, b); }
static uint32_t rnd_state = 99;
static uint32_t rnd(void) { rnd_state = rnd_state * 1664525u + 1013904223u; return rnd_state >> 8; }
static void stats(uint64_t *bytes, uint32_t *live, uint64_t *created, uint64_t *released) { host_dsound_heap_stats(bytes, live, created, released); }

int main(void) {
    void *p = mmap((void *)RT_MEM_BASE, (size_t)1 << 32, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0);
    CHECK(p == (void *)RT_MEM_BASE);
    gheap_reset(); host_dsound_reset();
    uint64_t bytes, created, released; uint32_t live;
    CHECK(call(DirectSoundCreate8_, 3, 0u, SCRATCH + 200, 0u) == 0);
    ds = G32(SCRATCH + 200); CHECK(ds && vt_buf);

    // 1. primary buffer: no storage, releasing it is fine
    uint32_t primary = create(0, 1);
    CHECK(primary && G32(COM_DATA(primary) + B_DATA) == 0);
    CHECK(release(primary) == 0);

    // 2. one buffer: lock, write, release; stray release afterwards changes nothing
    uint32_t a = create(100000, 1);
    CHECK(a && voice_count == 1);
    uint32_t data = G32(COM_DATA(a) + B_DATA);
    CHECK(data && G32(data - PCM_PREFIX) == 1 && G32(data - PCM_PREFIX + 4) == 100000 && gsize(data - PCM_PREFIX) == 100000 + PCM_PREFIX);
    CHECK(call(Buf_Lock, 8, a, 0u, 100000u, SCRATCH + 300, SCRATCH + 304, SCRATCH + 308, SCRATCH + 312, 0u) == 0);
    CHECK(G32(SCRATCH + 300) == data && G32(SCRATCH + 304) == 100000);
    memset(MEM + data, 0x5a, 100000);
    stats(&bytes, &live, &created, &released); CHECK(bytes == 100000 && live == 1 && created == 1 && released == 0);
    CHECK(call(com_AddRef, 1, a) == 2);
    CHECK(release(a) == 1 && voice_count == 1 && G32(COM_DATA(a) + B_DATA) == data);     // still referenced
    CHECK(release(a) == 0 && voice_count == 0 && G32(COM_DATA(a) + B_DATA) == 0 && G32(COM_DATA(a) + B_SIZE) == 0);
    stats(&bytes, &live, &created, &released); CHECK(bytes == 0 && live == 0 && released == 1);
    CHECK(release(a) == 0 && release(a) == 0);                                               // stray releases
    stats(&bytes, &live, &created, &released); CHECK(bytes == 0 && live == 0 && released == 1);
    CHECK(call(Buf_Lock, 8, a, 0u, 16u, SCRATCH + 300, SCRATCH + 304, SCRATCH + 308, SCRATCH + 312, 0u) == 0x80070057u);  // inert
    uint32_t again = gmalloc(100000 + PCM_PREFIX); CHECK(again == data - PCM_PREFIX); gfree(again);  // storage really went back

    // 3. duplicate shares storage; it survives until the last of the two is released, in either order
    for (int order = 0; order < 2; order++) {
        uint32_t x = create(50000, 1); CHECK(x);
        uint32_t xd = G32(COM_DATA(x) + B_DATA); memset(MEM + xd, 0x33, 50000);
        CHECK(call(DS_Duplicate, 3, ds, x, SCRATCH + 128) == 0);
        uint32_t y = G32(SCRATCH + 128);
        CHECK(y && y != x && G32(COM_DATA(y) + B_DATA) == xd && G32(xd - PCM_PREFIX) == 2 && voice_count == 2);
        stats(&bytes, &live, &created, &released); CHECK(live == 1 && bytes == 50000);
        uint32_t first = order ? y : x, second = order ? x : y;
        CHECK(release(first) == 0 && voice_count == 1 && G32(xd - PCM_PREFIX) == 1);
        CHECK(MEM[xd] == 0x33 && MEM[xd + 49999] == 0x33 && G32(COM_DATA(second) + B_DATA) == xd);
        stats(&bytes, &live, &created, &released); CHECK(live == 1);
        CHECK(release(second) == 0 && voice_count == 0);
        stats(&bytes, &live, &created, &released); CHECK(live == 0 && bytes == 0);
    }

    // 4. 3D view: its own small object, released separately, in either order relative to the buffer
    uint32_t v = create(4096, 1); CHECK(v);
    memcpy(MEM + SCRATCH + 400, IID_3DBUFFER, 4);
    CHECK(call(Buf_QueryInterface, 3, v, SCRATCH + 400, SCRATCH + 128) == 0);
    uint32_t view = G32(SCRATCH + 128); CHECK(view && view != v && G32(view + 4) == 1);
    // No effects exist: asking for the effect object fails cleanly, clears the out pointer, and
    // pops this + 4 arguments (the game makes this call for modulated voices and plays them dry).
    P32(SCRATCH + 128, 0x55555555);
    CHECK(call(Buf_SetFX, 4, v, 1u, SCRATCH + 400, 0u) == 0);
    CHECK(call(Buf_GetObjectInPath, 5, v, SCRATCH + 400, 0u, SCRATCH + 400, SCRATCH + 128) == 0x88781161u);
    CHECK(G32(SCRATCH + 128) == 0 && REG(&cpu, R_ESP) == STACK - 256 + 4 + 5 * 4);
    CHECK(release(v) == 0);
    CHECK(call(Sub_Release, 1, view) == 0 && call(Sub_Release, 1, view) == 0);

    // 5. rejected buffers (unsupported sample format) leave nothing behind
    uint32_t before = brk_;
    for (int i = 0; i < 20000; i++) CHECK(create(8192 + (rnd() % 60000), 2) == 0 && G32(SCRATCH + 128) == 0);
    reject_all = 1;
    for (int i = 0; i < 20000; i++) CHECK(create(8192 + (rnd() % 60000), 1) == 0);
    reject_all = 0;
    stats(&bytes, &live, &created, &released); CHECK(live == 0 && bytes == 0 && created == released);
    printf("rejected: heap grew %u KB over 40000 rejected buffers\n", (brk_ - before) >> 10);
    CHECK(brk_ - before < (1u << 20));

    // 6. churn like the game does: 60000 sounds, at most 64 alive, each with a 3D view and some duplicates.
    //    The old code kept every one of them; at these sizes that is about 9 GB of requests.
    enum { SLOTS = 64 };
    struct { uint32_t b, view, dup; } slot[SLOTS]; memset(slot, 0, sizeof slot);
    uint32_t mark = 0; uint64_t requested = 0;
    for (int step = 0; step < 120000; step++) {
        int i = (int)(rnd() % SLOTS);
        if (slot[i].b) {
            if (rnd() & 1) { CHECK(release(slot[i].b) == 0); if (slot[i].view) CHECK(call(Sub_Release, 1, slot[i].view) == 0); }
            else { if (slot[i].view) CHECK(call(Sub_Release, 1, slot[i].view) == 0); CHECK(release(slot[i].b) == 0); }
            if (slot[i].dup) { CHECK(MEM[G32(COM_DATA(slot[i].dup) + B_DATA)] == (uint8_t)(i + 1)); CHECK(release(slot[i].dup) == 0); }
            slot[i].b = slot[i].view = slot[i].dup = 0;
        } else {
            uint32_t size = (rnd() % 16 == 0) ? 1000000 + rnd() % 3000000 : 4000 + rnd() % 200000;   // some multi-MB music/voice
            requested += size;
            uint32_t b = create(size, 1); CHECK(b);
            uint32_t d = G32(COM_DATA(b) + B_DATA);
            MEM[d] = MEM[d + size - 1] = (uint8_t)(i + 1);
            slot[i].b = b;
            if (rnd() % 2) { CHECK(call(Buf_QueryInterface, 3, b, SCRATCH + 400, SCRATCH + 128) == 0); slot[i].view = G32(SCRATCH + 128); }
            if (rnd() % 8 == 0) { CHECK(call(DS_Duplicate, 3, ds, b, SCRATCH + 128) == 0); slot[i].dup = G32(SCRATCH + 128); CHECK(slot[i].dup); }
        }
        if (step == 30000) mark = brk_;
    }
    stats(&bytes, &live, &created, &released);
    printf("churn: %llu buffers created in all (rejected ones included), %llu MB requested by the churn; heap in use %u MB at step 30000, %u MB at the end; %u buffers / %llu MB still alive\n",
        (unsigned long long)created, (unsigned long long)(requested >> 20), (mark - HEAP_LO) >> 20, (brk_ - HEAP_LO) >> 20, live, (unsigned long long)(bytes >> 20));
    CHECK(voice_errors == 0);
    CHECK(brk_ - HEAP_LO < (512u << 20));                 // bounded, where the old code would have needed gigabytes
    CHECK(brk_ - mark < (64u << 20));                     // and flat once warmed up
    for (int i = 0; i < SLOTS; i++) if (slot[i].b) { release(slot[i].b); if (slot[i].view) call(Sub_Release, 1, slot[i].view); if (slot[i].dup) release(slot[i].dup); }
    stats(&bytes, &live, &created, &released);
    CHECK(live == 0 && bytes == 0 && created == released && voice_count == 0);
    gheap_report();
    printf("PASS\n");
    return 0;
}
