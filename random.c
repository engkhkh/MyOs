/* random.c - unpredictable bytes for keys (https needs them).
 *
 * Every interrupt (timer, keys, mouse, network, sound) drops the CPU's cycle counter
 * into a pool: when exactly a key was pressed or a packet arrived, to the cycle, is
 * not something anyone outside can know. The CPU's own generator (RDRAND) is mixed
 * in too when there is one. Programs get bytes made with SHA-256 from that pool and
 * a key that changes after every use (so earlier output can't be worked out later). */
#include "kernel.h"
#include "apps/crypto.h"

static uint32_t pool[64];
static uint32_t pos, events, counter;
static uint8_t key[32];
static int has_rdrand = -1;

static inline uint64_t rdtsc(void) { uint32_t lo, hi; __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi)); return (uint64_t)hi << 32 | lo; }

void entropy_add(uint32_t v) {          /* from the interrupt handler: must be quick */
    uint64_t t = rdtsc();
    uint32_t i = pos++ & 63;
    pool[i] = (pool[i] << 7 | pool[i] >> 25) ^ (uint32_t)t ^ (uint32_t)(t >> 32) * 0x9E3779B1u ^ v;
    events++;
}
static int rdrand32(uint32_t *v) {
    if (has_rdrand < 0) {
        uint32_t a, b, c, d;
        __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(1));
        has_rdrand = (c >> 30) & 1;
    }
    if (!has_rdrand) return 0;
    for (int tries = 0; tries < 10; tries++) {
        uint8_t ok; uint32_t x;
        __asm__ volatile("rdrand %0; setc %1" : "=r"(x), "=qm"(ok));
        if (ok) { *v = x; return 1; }
    }
    return 0;
}
void random_bytes(uint8_t *out, int n) {
    struct sha256 c;
    uint64_t t = rdtsc();
    uint32_t extra[8];
    int k = 0;
    for (int i = 0; i < 8; i++) if (rdrand32(&extra[k])) k++;
    int o[6]; rtc_time(&o[0], &o[1], &o[2]); rtc_date(&o[3], &o[4], &o[5]);
    /* new key = SHA-256(old key, pool, time, counters, RDRAND) */
    sha256_init(&c);
    sha256_update(&c, key, 32);
    sha256_update(&c, pool, sizeof pool);
    sha256_update(&c, &t, 8);
    sha256_update(&c, o, sizeof o);
    sha256_update(&c, &events, 4);
    counter++; sha256_update(&c, &counter, 4);
    sha256_update(&c, extra, k * 4);
    sha256_final(&c, key);
    /* output blocks = SHA-256(key, "out", block number); then the key moves on again */
    for (uint32_t blk = 0; n > 0; blk++) {
        uint8_t h[32];
        sha256_init(&c); sha256_update(&c, key, 32); sha256_update(&c, "out", 3); sha256_update(&c, &blk, 4); sha256_final(&c, h);
        int m = n < 32 ? n : 32;
        for (int i = 0; i < m; i++) out[i] = h[i];
        out += m; n -= m;
    }
    sha256_init(&c); sha256_update(&c, key, 32); sha256_update(&c, "next", 4); sha256_final(&c, key);
}
int random_has_rdrand(void) { uint32_t v; return rdrand32(&v); }
