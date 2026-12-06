// On-device check of the guest heap changes: released VirtualAlloc ranges are zeroed, merged and
// reused; ordinary blocks coexist with them; exhaustion of the reserve path fails without aborting.
// Build and run with fork/tests/run_device_tests.sh.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include "host.h"
void gheap_reset(void);
void gheap_report(void);
#define HEAP_LO 0x40000000u
#define HEAP_HI 0xF0000000u
#define CHECK(cond) do { if (!(cond)) { printf("FAIL line %d: %s\n", __LINE__, #cond); return 1; } } while (0)
static uint32_t rnd_state = 12345;
static uint32_t rnd(void) { rnd_state = rnd_state * 1664525u + 1013904223u; return rnd_state >> 8; }
typedef struct { uint32_t lo, size; int live; } Range;
int main(void) {
    void *p = mmap((void *)RT_MEM_BASE, (size_t)1 << 32, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0);
    CHECK(p == (void *)RT_MEM_BASE);
    gheap_reset();
    const uint32_t MB = 1u << 20;
    // 1. release then reserve the same size: same address, reads as zero
    uint32_t a = gvirtual_reserve(8 * MB), b = gvirtual_reserve(8 * MB), c = gvirtual_reserve(64 * MB);
    CHECK(a && b && c && !(a & 0xffff) && !(b & 0xffff) && b == a + 8 * MB && c == b + 8 * MB);
    memset(MEM + a, 0xAB, 8 * MB); memset(MEM + b, 0xCD, 8 * MB);
    gvirtual_release(a, 8 * MB);
    for (uint32_t i = 0; i < 8 * MB; i += 4096) CHECK(MEM[a + i] == 0 && MEM[a + i + 4095] == 0);
    CHECK(MEM[b] == 0xCD);
    uint32_t a2 = gvirtual_reserve(8 * MB);
    CHECK(a2 == a);
    // 2. neighbours merge: a and b released separately satisfy one 16 MB request
    memset(MEM + a, 0x11, 8 * MB);
    gvirtual_release(b, 8 * MB); gvirtual_release(a, 8 * MB);
    uint32_t ab = gvirtual_reserve(16 * MB);
    CHECK(ab == a && MEM[a] == 0 && MEM[b] == 0 && MEM[b + 8 * MB - 1] == 0);
    // 3. split: a smaller request takes the front, the rest stays available
    gvirtual_release(ab, 16 * MB);
    uint32_t s1 = gvirtual_reserve(4 * MB), s2 = gvirtual_reserve(12 * MB);
    CHECK(s1 == a && s2 == a + 4 * MB);
    // 4. odd sizes keep 64 KB alignment
    gvirtual_release(s1, 4 * MB);
    uint32_t o1 = gvirtual_reserve(0x5000), o2 = gvirtual_reserve(0x3000);
    CHECK(o1 == a && !(o2 & 0xffff) && o2 == a + 0x10000);
    gvirtual_release(o1, 0x5000); gvirtual_release(o2, 0x3000);
    // 5. ordinary blocks are untouched by all of this
    uint32_t m1 = gmalloc(100000), m2 = gmalloc(24), m3 = gmalloc(9 * MB);
    CHECK(m1 && m2 && m3 && gsize(m1) == 100000 && gsize(m3) == 9 * MB);
    memset(MEM + m1, 0x77, 100000); memset(MEM + m3, 0x55, 9 * MB);
    gfree(m1); uint32_t m1b = gmalloc(90000); CHECK(m1b == m1 && MEM[m1b] == 0);
    gfree(m3); uint32_t m3b = gmalloc(9 * MB - 8192); CHECK(m3b == m3);   // freed huge block reused for a slightly smaller request
    // 6. churn: 20000 random reserve/release steps, at most 48 live ranges, must not grow the heap
    enum { SLOTS = 48 };
    Range live[SLOTS]; memset(live, 0, sizeof live);
    uint32_t high = 0, high_after_warmup = 0;
    for (int step = 0; step < 20000; step++) {
        int i = (int)(rnd() % SLOTS);
        if (live[i].live) {
            CHECK(MEM[live[i].lo] == (uint8_t)(i + 1) && MEM[live[i].lo + live[i].size - 1] == (uint8_t)(i + 1));
            gvirtual_release(live[i].lo, live[i].size); live[i].live = 0;
        } else {
            uint32_t size = (rnd() % 3 == 0) ? 8 * MB : ((rnd() % 2048) + 1) * 4096;   // 8 MB or 4 KB..8 MB
            uint32_t lo = gvirtual_reserve(size);
            CHECK(lo && !(lo & 0xffff) && lo >= HEAP_LO && (uint64_t)lo + size <= HEAP_HI);
            CHECK(MEM[lo] == 0 && MEM[lo + size - 1] == 0 && MEM[lo + size / 2] == 0);
            for (int j = 0; j < SLOTS; j++)
                if (live[j].live) CHECK(lo + size <= live[j].lo || live[j].lo + live[j].size <= lo);
            CHECK(lo + size <= c || lo >= c + 64 * MB);                       // never inside the live 64 MB range
            CHECK(lo + size <= s2 || lo >= s2 + 12 * MB);
            live[i].lo = lo; live[i].size = size; live[i].live = 1;
            MEM[lo] = MEM[lo + size - 1] = (uint8_t)(i + 1);
            if (lo + size > high) high = lo + size;
        }
        if (step == 4000) high_after_warmup = high;
    }
    printf("churn: high water %u MB above heap base, %u MB at step 4000\n", (high - HEAP_LO) >> 20, (high_after_warmup - HEAP_LO) >> 20);
    CHECK(high - HEAP_LO < 1024 * MB);          // 48 ranges of at most 8 MB: far below 1 GB if reuse works
    CHECK(MEM[m1b + 1] == 0 && gsize(m2) == 24 && MEM[c] == 0);
    gheap_report();
    // 7. the reserve path refuses instead of aborting when the heap is full
    int refused = 0;
    for (int i = 0; i < 64; i++) if (!gvirtual_reserve(256 * MB)) { refused = 1; break; }
    CHECK(refused);
    uint32_t still = gvirtual_reserve(8 * MB);  // released ranges are still usable after a refusal
    CHECK(still);
    printf("PASS\n");
    return 0;
}
