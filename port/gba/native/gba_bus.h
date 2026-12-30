/* port/gba/native/gba_bus.h: the bus the wasm2c-translated GBA programs load and store through
 * (included by w2c_mem.h into the generated C, and by the runtime).
 *
 * Address space of one native instance: the GBA's own map (BIOS 0x00, EWRAM 0x02, IWRAM 0x03, I/O
 * 0x04, PLTT 0x05, VRAM 0x06, OAM 0x07, ROM 0x08-0x0D: absent) and, at GBA_HOST_BASE, the host
 * region: the module's own data, bss and wasm shadow stack (wasm-ld --global-base), which the GBA
 * keeps in EWRAM/IWRAM but the native build keeps apart so the GBA's fixed addresses stay free.
 * Plain RAM (host region, EWRAM, IWRAM) is read and written inline; everything else goes to the
 * runtime (gba_bus_read/gba_bus_write), which gives the I/O registers their side effects. */
#ifndef GBA_BUS_H
#define GBA_BUS_H

#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

#define GBA_HOST_BASE 0x10000000u

typedef struct gba_bus {
    uint8_t* host;        /* the host region, GBA_HOST_BASE .. + host_size */
    uint64_t host_size;
    uint8_t* ewram;       /* 0x02000000, 256 KiB */
    uint8_t* iwram;       /* 0x03000000, 32 KiB */
    void* env;            /* the runtime's instance (struct w2c_env) */
    int64_t budget;       /* accesses left before the runaway guard (the main loop must wait) */
} gba_bus;

/* size 1, 2 or 4; the value little-endian in the low bits */
uint32_t gba_bus_read(gba_bus* b, uint64_t addr, int size);
/* the runaway guard: a main loop or handler that never waits (a busy-wait on something only time
 * would change, which the zero-time model never delivers) traps instead of hanging the host */
void gba_bus_runaway(gba_bus* b, uint64_t addr);
void gba_bus_write(gba_bus* b, uint64_t addr, int size, uint32_t value);
/* a data segment of the module at instantiation (wasm2c's LOAD_DATA) */
void gba_bus_load_data(gba_bus* b, uint64_t addr, const uint8_t* src, uint32_t n);

static inline void gba_bus_read_n(gba_bus* b, uint64_t a, void* out, int n)
{
    uint64_t off = a - GBA_HOST_BASE;
    if (--b->budget < 0)
        gba_bus_runaway(b, a);
    if (off < b->host_size && off + (uint64_t)n <= b->host_size) {
        memcpy(out, b->host + off, (size_t)n);
        return;
    }
    if ((a >> 18) == (0x02000000u >> 18)) {
        uint32_t o = (uint32_t)a & 0x3FFFFu;
        if (o + (uint32_t)n <= 0x40000u) {
            memcpy(out, b->ewram + o, (size_t)n);
            return;
        }
    } else if ((a >> 15) == (0x03000000u >> 15)) {
        uint32_t o = (uint32_t)a & 0x7FFFu;
        if (o + (uint32_t)n <= 0x8000u) {
            memcpy(out, b->iwram + o, (size_t)n);
            return;
        }
    }
    if (n == 8) {
        uint64_t v = gba_bus_read(b, a, 4) | ((uint64_t)gba_bus_read(b, a + 4, 4) << 32);
        memcpy(out, &v, 8);
        return;
    }
    {
        uint32_t v = gba_bus_read(b, a, n);
        memcpy(out, &v, (size_t)n);
    }
}

static inline void gba_bus_write_n(gba_bus* b, uint64_t a, const void* in, int n)
{
    uint64_t off = a - GBA_HOST_BASE;
    if (--b->budget < 0)
        gba_bus_runaway(b, a);
    if (off < b->host_size && off + (uint64_t)n <= b->host_size) {
        memcpy(b->host + off, in, (size_t)n);
        return;
    }
    if ((a >> 18) == (0x02000000u >> 18)) {
        uint32_t o = (uint32_t)a & 0x3FFFFu;
        if (o + (uint32_t)n <= 0x40000u) {
            memcpy(b->ewram + o, in, (size_t)n);
            return;
        }
    } else if ((a >> 15) == (0x03000000u >> 15)) {
        uint32_t o = (uint32_t)a & 0x7FFFu;
        if (o + (uint32_t)n <= 0x8000u) {
            memcpy(b->iwram + o, in, (size_t)n);
            return;
        }
    }
    if (n == 8) {
        uint64_t v;
        memcpy(&v, in, 8);
        gba_bus_write(b, a, 4, (uint32_t)v);
        gba_bus_write(b, a + 4, 4, (uint32_t)(v >> 32));
        return;
    }
    {
        uint32_t v = 0;
        memcpy(&v, in, (size_t)n);
        gba_bus_write(b, a, n, v);
    }
}

#ifdef __cplusplus
}
#endif
#endif
