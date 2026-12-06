// Guest heap: size-class free lists for small blocks, a first-fit page allocator for large ones.
// Everything lives in [HEAP_LO, HEAP_HI) of the guest space so guest pointers stay 32-bit.
#include <stdio.h>
#include <pthread.h>
#include <stdlib.h>
#ifdef __ANDROID__
#include <sys/mman.h>
#include <unistd.h>
#include <android/log.h>
#include <android/set_abort_message.h>
#endif
#include "host.h"

// one lock for the whole guest heap: the game allocates from many threads
static pthread_mutex_t hl = PTHREAD_MUTEX_INITIALIZER;
#define L pthread_mutex_lock(&hl)
#define UL pthread_mutex_unlock(&hl)

#define HEAP_LO 0x40000000u
#define HEAP_HI 0xF0000000u
#define HDR 16                       // [size:4][class:4][pad:8] before every block (16-aligned)
#define NCLASS 20                    // 16 B .. 8 MB
static uint32_t brk_ = HEAP_LO;
// accounting (bytes taken from the bump pointer, by kind; live bytes handed out by gmalloc)
static uint64_t st_bump_class, st_bump_huge, st_bump_pages, st_huge_freed, st_live;
static uint32_t freelist[NCLASS];
static uint32_t hugelist;            // freed huge blocks: [size:4][-1:4][next:4][capacity:4]

#ifdef __ANDROID__
// VirtualAlloc(NULL) ranges the guest handed back with VirtualFree(MEM_RELEASE). Sorted by address,
// neighbours merged, zeroed when released, and handed out again before the bump pointer moves.
#define VFREE_MAX 512
static struct { uint32_t lo, size; } vfree[VFREE_MAX];
static int vfree_count;
static uint64_t st_vfree_bytes, st_vreserve_calls, st_vrelease_calls, st_vreuse_calls, st_vfree_dropped;
static uint32_t report_mark;         // brk_ value at the last automatic report
#define REPORT_STEP (128u << 20)
// Optional: DirectSound publishes its own guest-heap use for the report line.
extern void host_dsound_heap_stats(uint64_t *live_bytes, uint32_t *live, uint64_t *created, uint64_t *released) __attribute__((weak));
static void report_locked(int priority, const char *why);
#endif

#ifdef __ANDROID__
void gheap_reset(void) {
    L;
    if (brk_ > HEAP_LO)
        madvise(MEM + HEAP_LO, ((size_t)brk_ - HEAP_LO + 0x3fff) & ~(size_t)0x3fff, MADV_DONTNEED);
    brk_ = HEAP_LO;
    memset(freelist, 0, sizeof freelist);
    hugelist = 0;
    st_bump_class = st_bump_huge = st_bump_pages = st_huge_freed = st_live = 0;
    vfree_count = 0; report_mark = HEAP_LO;
    st_vfree_bytes = st_vreserve_calls = st_vrelease_calls = st_vreuse_calls = st_vfree_dropped = 0;
    UL;
}
#endif

static int cls(uint32_t n) { int c = 0; uint32_t s = 16; while (s < n && c < NCLASS - 1) { s <<= 1; c++; } return c; }
static uint32_t csize(int c) { return 16u << c; }

static uint32_t bump(uint32_t n) {
    uint32_t p = (brk_ + 15) & ~15u;
    if ((uint64_t)p + n > HEAP_HI) {
        fprintf(stderr, "[gheap] out of guest memory\n");
#ifdef __ANDROID__
        // Called with the heap lock held. Leave the numbers in logcat and in the tombstone.
        report_locked(ANDROID_LOG_FATAL, "out of guest memory");
        static char message[160];
        snprintf(message, sizeof message, "guest heap exhausted: request %u bytes, %u of %u MB used",
                 n, (brk_ - HEAP_LO) >> 20, (HEAP_HI - HEAP_LO) >> 20);
        android_set_abort_message(message);
#endif
        abort();
    }
    brk_ = p + n;
#ifdef __ANDROID__
    if (brk_ - report_mark >= REPORT_STEP) { report_mark = brk_; report_locked(ANDROID_LOG_INFO, "growth"); }
#endif
    return p;
}

static uint32_t gmalloc_u(uint32_t size) {
    if (size == 0) size = 1;
    if (size > csize(NCLASS - 1) - HDR) {        // huge: dedicated pages, class = -1
        uint32_t need = ((size + HDR) + 0xFFF) & ~0xFFFu;
        // best fit among freed huge blocks no more than 2x the request
        uint32_t *link = &hugelist, *best_link = NULL, best = 0;
        for (uint32_t q = hugelist; q; link = (uint32_t *)(void *)(MEM + q + 8), q = G32(q + 8)) {
            uint32_t cap = G32(q + 12);
            if (cap >= need && cap <= 2 * need && (!best || cap < G32(best + 12))) { best = q; best_link = link; }
        }
        if (best) {
            *best_link = G32(best + 8);
            memset(MEM + best + HDR, 0, size);
            P32(best, size); P32(best + 4, 0xFFFFFFFFu);
            st_live += size; st_huge_freed -= G32(best + 12);
            return best + HDR;
        }
        uint32_t p = bump(need);
        st_bump_huge += need; st_live += size;
        P32(p, size); P32(p + 4, 0xFFFFFFFFu); P32(p + 12, need);
        return p + HDR;
    }
    int c = cls(size + HDR);
    uint32_t p = freelist[c];
    if (p) freelist[c] = G32(p + 8);
    else { p = bump(csize(c)); st_bump_class += csize(c); }
    st_live += csize(c);
    memset(MEM + p + HDR, 0, size);
    P32(p, size); P32(p + 4, (uint32_t)c);
    return p + HDR;
}

static void gfree_u(uint32_t q) {
    if (!q) return;
    uint32_t p = q - HDR, c = G32(p + 4);
    if (c == 0xFFFFFFFFu) {                      // huge: onto the reuse list
        st_huge_freed += G32(p + 12); st_live -= G32(p);
        P32(p + 8, hugelist); hugelist = p;
        return;
    }
    st_live -= csize((int)c);
    P32(p + 8, freelist[c]);
    freelist[c] = p;
}

uint32_t gsize(uint32_t q) { return q ? G32(q - HDR) : 0; }

static uint32_t grealloc_u(uint32_t q, uint32_t size) {
    if (!q) return gmalloc_u(size);
    uint32_t old = gsize(q);
    uint32_t c = G32(q - HDR + 4);
    if (c != 0xFFFFFFFFu && size + HDR <= csize((int)c)) { P32(q - HDR, size); return q; }
    uint32_t n = gmalloc_u(size);
    memcpy(MEM + n, MEM + q, old < size ? old : size);
    gfree_u(q);
    return n;
}

static uint32_t gpages_u(uint32_t size) {
    brk_ = (brk_ + 0xFFF) & ~0xFFFu;
    uint32_t p = bump((size + 0xFFF) & ~0xFFFu);
    st_bump_pages += (size + 0xFFF) & ~0xFFFu;
    memset(MEM + p, 0, size);
    return p;
}

uint32_t gmalloc(uint32_t size) { L; uint32_t r = gmalloc_u(size); UL; return r; }
void gfree(uint32_t q) { L; gfree_u(q); UL; }
uint32_t grealloc(uint32_t q, uint32_t size) { L; uint32_t r = grealloc_u(q, size); UL; return r; }
uint32_t gpages(uint32_t size) { L; uint32_t r = gpages_u(size); UL; return r; }

#ifdef __ANDROID__
// Zero a guest range and give its physical pages back. Whole host pages are dropped; the edges
// (only present when the host page is larger than the guest's 4 KB) are cleared in place.
static void zero_range(uint32_t lo, uint32_t size) {
    uintptr_t page = (uintptr_t)sysconf(_SC_PAGESIZE);
    if (!page || (page & (page - 1))) page = 4096;
    uintptr_t begin = (uintptr_t)MEM + lo, end = begin + size;
    uintptr_t inner_begin = (begin + page - 1) & ~(page - 1), inner_end = end & ~(page - 1);
    if (inner_begin >= inner_end) { memset((void *)begin, 0, size); return; }
    if (madvise((void *)inner_begin, inner_end - inner_begin, MADV_DONTNEED) != 0)
        memset((void *)inner_begin, 0, inner_end - inner_begin);
    if (inner_begin > begin) memset((void *)begin, 0, inner_begin - begin);
    if (end > inner_end) memset((void *)inner_end, 0, end - inner_end);
}
static void vfree_remove(int i) {
    memmove(&vfree[i], &vfree[i + 1], (size_t)(vfree_count - i - 1) * sizeof vfree[0]);
    vfree_count--;
}
// Insert [lo, lo+size) keeping the list sorted and merging with touching neighbours.
static void vfree_insert(uint32_t lo, uint32_t size) {
    if (!size) return;
    int i = 0;
    while (i < vfree_count && vfree[i].lo < lo) i++;
    if (i > 0 && vfree[i - 1].lo + vfree[i - 1].size == lo) {
        vfree[i - 1].size += size;
        if (i < vfree_count && vfree[i - 1].lo + vfree[i - 1].size == vfree[i].lo) {
            vfree[i - 1].size += vfree[i].size; vfree_remove(i);
        }
        return;
    }
    if (i < vfree_count && lo + size == vfree[i].lo) { vfree[i].lo = lo; vfree[i].size += size; return; }
    if (vfree_count == VFREE_MAX) {      // table full: forget the smallest range (it stays unused)
        int smallest = 0;
        for (int j = 1; j < vfree_count; j++) if (vfree[j].size < vfree[smallest].size) smallest = j;
        if (vfree[smallest].size >= size) { st_vfree_dropped += size; st_vfree_bytes -= size; return; }
        st_vfree_dropped += vfree[smallest].size; st_vfree_bytes -= vfree[smallest].size;
        vfree_remove(smallest);
        if (smallest < i) i--;
    }
    memmove(&vfree[i + 1], &vfree[i], (size_t)(vfree_count - i) * sizeof vfree[0]);
    vfree[i].lo = lo; vfree[i].size = size; vfree_count++;
}
uint32_t gvirtual_reserve(uint32_t size) {
    L;
    uint64_t bytes = ((uint64_t)size + 0xfff) & ~0xfffull;
    if (!size || bytes > HEAP_HI - HEAP_LO) { UL; return 0; }
    st_vreserve_calls++;
    // Best fit among released ranges. Reservations start on a 64 KB boundary, as on Windows.
    int best = -1; uint32_t best_start = 0;
    for (int i = 0; i < vfree_count; i++) {
        uint64_t start = ((uint64_t)vfree[i].lo + 0xffff) & ~0xffffull;
        if (start + bytes > (uint64_t)vfree[i].lo + vfree[i].size) continue;
        if (best < 0 || vfree[i].size < vfree[best].size) { best = i; best_start = (uint32_t)start; }
    }
    if (best >= 0) {
        uint32_t lo = vfree[best].lo, range = vfree[best].size;
        uint32_t head = best_start - lo, tail = range - head - (uint32_t)bytes;
        vfree_remove(best);
        st_vfree_bytes -= range;
        if (head) { vfree_insert(lo, head); st_vfree_bytes += head; }
        if (tail) { vfree_insert(best_start + (uint32_t)bytes, tail); st_vfree_bytes += tail; }
        st_vreuse_calls++;
        UL;
        return best_start;
    }
    uint64_t address = ((uint64_t)brk_ + 0xffff) & ~0xffffull;
    if (address + bytes > HEAP_HI) {
        report_locked(ANDROID_LOG_WARN, "VirtualAlloc refused");
        UL; return 0;
    }
    brk_ = (uint32_t)(address + bytes);
    st_bump_pages += bytes;
    if (brk_ - report_mark >= REPORT_STEP) { report_mark = brk_; report_locked(ANDROID_LOG_INFO, "growth"); }
    // The guest mapping already reserves these addresses; pages remain untouched until used.
    UL;
    return (uint32_t)address;
}
// VirtualFree(MEM_RELEASE) of a range that came from gvirtual_reserve. The range reads as zero
// afterwards, exactly like a fresh reservation, and is reused by later reservations.
void gvirtual_release(uint32_t address, uint32_t size) {
    size = (size + 0xfffu) & ~0xfffu;
    if (!size || address < HEAP_LO || (uint64_t)address + size > HEAP_HI) return;
    zero_range(address, size);
    L;
    st_vrelease_calls++;
    st_vfree_bytes += size;
    vfree_insert(address, size);
    UL;
}
// Zero a released range that lies outside the heap (fixed-address reservations).
void gvirtual_discard(uint32_t address, uint32_t size) { if (size) zero_range(address, size); }
#endif

#ifdef __ANDROID__
static void report_locked(int priority, const char *why) {
    uint64_t ds_bytes = 0, ds_created = 0, ds_released = 0; uint32_t ds_live = 0;
    if (host_dsound_heap_stats) host_dsound_heap_stats(&ds_bytes, &ds_live, &ds_created, &ds_released);
    __android_log_print(priority, "FNVHeap",
        "%s: used %u of %u MB | live %llu MB | small blocks %llu MB, huge %llu MB (idle %llu MB), pages %llu MB | "
        "virtual: %llu reserve, %llu release, %llu reused, %llu MB idle in %d ranges, %llu MB dropped | "
        "sound: %u buffers %llu MB live, %llu created, %llu released",
        why, (brk_ - HEAP_LO) >> 20, (HEAP_HI - HEAP_LO) >> 20,
        (unsigned long long)(st_live >> 20), (unsigned long long)(st_bump_class >> 20),
        (unsigned long long)(st_bump_huge >> 20), (unsigned long long)(st_huge_freed >> 20),
        (unsigned long long)(st_bump_pages >> 20),
        (unsigned long long)st_vreserve_calls, (unsigned long long)st_vrelease_calls,
        (unsigned long long)st_vreuse_calls, (unsigned long long)(st_vfree_bytes >> 20), vfree_count,
        (unsigned long long)(st_vfree_dropped >> 20),
        ds_live, (unsigned long long)(ds_bytes >> 20), (unsigned long long)ds_created,
        (unsigned long long)ds_released);
}
#endif

void gheap_report(void) {
    L;
    fprintf(stderr, "[gheap] used %u MB of %u: class %llu MB, huge %llu MB (freed-not-reused %llu MB), pages %llu MB, live %llu MB\n",
            (brk_ - HEAP_LO) >> 20, (HEAP_HI - HEAP_LO) >> 20, (unsigned long long)(st_bump_class >> 20),
            (unsigned long long)(st_bump_huge >> 20), (unsigned long long)(st_huge_freed >> 20),
            (unsigned long long)(st_bump_pages >> 20), (unsigned long long)(st_live >> 20));
#ifdef __ANDROID__
    report_locked(ANDROID_LOG_INFO, "status");
#endif
    UL;
}
