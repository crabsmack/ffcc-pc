/* port/gba/native/w2c_mem.h: wasm2c's memory accessors, rerouted to the GBA bus.
 * tools/p4/gba_build.py renames the generated file's own DEFINE_LOAD / DEFINE_STORE / LOAD_DATA
 * and includes this instead, right before their uses (WABT pinned: [wabt] in config/pins.toml).
 * The wasm memory's `data` pointer is the instance's gba_bus (the runtime's
 * wasm_rt_allocate_memory), never dereferenced as memory: every access of the program is a bus
 * access. Out-of-range wasm addresses (base + offset over 4 GiB) trap as in wasm. */
#ifndef GBA_W2C_MEM_H
#define GBA_W2C_MEM_H

#include "gba_bus.h"

#define GBA_W2C_BUS(mem) ((gba_bus*)(void*)(mem)->data)
#define GBA_W2C_CHECK(addr, n) \
    if (UNLIKELY((addr) + (n) > 0x100000000ull)) TRAP(OOB)

#define DEFINE_LOAD(name, t1, t2, t3, force_read)                                              \
    static inline t3 name##_unchecked(uint8_t* const base_, wasm_rt_memory_t* mem, u64 addr) { \
        t1 result;                                                                             \
        (void)base_;                                                                           \
        GBA_W2C_CHECK(addr, sizeof(t1));                                                       \
        gba_bus_read_n(GBA_W2C_BUS(mem), addr, &result, (int)sizeof(t1));                      \
        return (t3)(t2)result;                                                                 \
    }                                                                                          \
    static inline t3 name##_default32(uint8_t* const base_, uint64_t size_,                    \
                                      wasm_rt_memory_t* mem, u64 addr) {                       \
        (void)size_;                                                                           \
        return name##_unchecked(base_, mem, addr);                                             \
    }                                                                                          \
    static inline t3 name(uint8_t* const base_, uint64_t size_, wasm_rt_memory_t* mem,          \
                          u64 addr) {                                                          \
        (void)size_;                                                                           \
        return name##_unchecked(base_, mem, addr);                                             \
    }

#define DEFINE_STORE(name, t1, t2)                                                            \
    static inline void name##_unchecked(uint8_t* const base_, wasm_rt_memory_t* mem, u64 addr, \
                                        t2 value) {                                           \
        t1 wrapped = (t1)value;                                                               \
        (void)base_;                                                                          \
        GBA_W2C_CHECK(addr, sizeof(t1));                                                      \
        gba_bus_write_n(GBA_W2C_BUS(mem), addr, &wrapped, (int)sizeof(t1));                   \
    }                                                                                         \
    static inline void name##_default32(uint8_t* const base_, uint64_t size_,                 \
                                        wasm_rt_memory_t* mem, u64 addr, t2 value) {          \
        (void)size_;                                                                          \
        name##_unchecked(base_, mem, addr, value);                                            \
    }                                                                                         \
    static inline void name(uint8_t* const base_, uint64_t size_, wasm_rt_memory_t* mem,       \
                            u64 addr, t2 value) {                                             \
        (void)size_;                                                                          \
        name##_unchecked(base_, mem, addr, value);                                            \
    }

#define LOAD_DATA(m, o, i, s) gba_bus_load_data(GBA_W2C_BUS(&(m)), (o), (i), (s))

#endif
