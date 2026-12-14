/*
 * plain_llm - control workload for T11: behaves like `aimem_demo llm` (grows step_mb every 200 ms up
 * to max_mb, touches every page of the context every 20 ms) and like `aimem_demo safety` (one burst,
 * written once), but uses plain anonymous memory and never talks to /dev/aimem.
 *   plain_llm llm   <init_mb> <max_mb> <step_mb> <seconds>
 *   plain_llm burst <mb>
 */
#define _QNX_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

static double now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1e3 + ts.tv_nsec / 1e6;
}

int main(int argc, char **argv) {
    if (argc == 3 && !strcmp(argv[1], "burst")) {
        size_t sz = (size_t)strtoull(argv[2], NULL, 10) << 20;
        uint8_t *p = mmap(NULL, sz, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
        if (p == MAP_FAILED) return 1;
        memset(p, 0x5A, sz);
        return 0;
    }
    if (argc != 6 || strcmp(argv[1], "llm")) {
        fprintf(stderr, "usage: plain_llm llm <init_mb> <max_mb> <step_mb> <s> | burst <mb>\n");
        return 2;
    }
    size_t init = (size_t)strtoull(argv[2], NULL, 10) << 20, maxb = (size_t)strtoull(argv[3], NULL, 10) << 20;
    size_t step = (size_t)strtoull(argv[4], NULL, 10) << 20;
    double end = now_ms() + atoi(argv[5]) * 1000.0, next_grow = now_ms();
    uint8_t *base = mmap(NULL, maxb, PROT_NONE, MAP_ANON | MAP_PRIVATE, -1, 0);
    if (base == MAP_FAILED) return 1;
    size_t ctx = 0;
    while (now_ms() < end) {
        if (now_ms() >= next_grow && ctx < maxb) {
            size_t add = ctx ? step : init;
            if (ctx + add > maxb) add = maxb - ctx;
            mmap(base + ctx, add, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE | MAP_FIXED, -1, 0);
            for (size_t o = ctx; o < ctx + add; o += 4096) *(uint32_t *)(base + o) = (uint32_t)(o / 4096);
            ctx += add;
            next_grow = now_ms() + 200;
        }
        volatile uint32_t acc = 0;
        for (size_t o = 0; o < ctx; o += 4096) acc += *(volatile uint32_t *)(base + o);
        (void)acc;
        usleep(20000);
    }
    return 0;
}
