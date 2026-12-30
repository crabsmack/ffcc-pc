/* port/gba/native/wasm_rt_min.c: the part of wasm2c's runtime API the translated GBA programs use,
 * written for the port (WABT's own wasm-rt-impl.c is not compiled in: its memory is a host
 * allocation the program indexes, ours is the GBA bus). Memory: `data` points at the instance's
 * gba_bus (gba_native_current_bus(): the instance being instantiated); tables: plain allocations;
 * traps: the runtime's handler (it unwinds to the instance's entry and marks it crashed). */
#include <stdio.h>
#include <stdlib.h>

#include "gba_bus.h"
#include "wasm-rt.h"

gba_bus* gba_native_current_bus(void);
WASM_RT_NO_RETURN void gba_native_trap(int code);

static bool s_init;

void wasm_rt_init(void) { s_init = true; }
bool wasm_rt_is_initialized(void) { return s_init; }
void wasm_rt_free(void) { s_init = false; }
void wasm_rt_init_thread(void) {}
void wasm_rt_free_thread(void) {}

#if WASM_RT_STACK_DEPTH_COUNT
WASM_RT_THREAD_LOCAL uint32_t wasm_rt_call_stack_depth;
#endif

void wasm_rt_trap(wasm_rt_trap_t code) { gba_native_trap((int)code); }

const char* wasm_rt_strerror(wasm_rt_trap_t trap)
{
    switch (trap) {
    case WASM_RT_TRAP_NONE: return "none";
    case WASM_RT_TRAP_OOB: return "out of bounds";
    case WASM_RT_TRAP_INT_OVERFLOW: return "integer overflow";
    case WASM_RT_TRAP_DIV_BY_ZERO: return "division by zero";
    case WASM_RT_TRAP_INVALID_CONVERSION: return "invalid conversion";
    case WASM_RT_TRAP_UNREACHABLE: return "unreachable";
    case WASM_RT_TRAP_CALL_INDIRECT: return "call_indirect";
    case WASM_RT_TRAP_NULL_REF: return "null reference";
    default: return "trap";
    }
}

void wasm_rt_allocate_memory(wasm_rt_memory_t* mem, uint64_t initial_pages, uint64_t max_pages, bool is64,
                             uint32_t page_size)
{
    gba_bus* b = gba_native_current_bus();
    if (!b) {
        fprintf(stderr, "gba native: a module instantiated outside the runtime\n");
        abort();
    }
    mem->data = (uint8_t*)(void*)b;
    mem->data_end = mem->data;
    mem->page_size = page_size;
    mem->pages = initial_pages;
    mem->max_pages = max_pages;
    mem->size = 0x100000000ull;   /* the whole 32-bit space is the bus */
    mem->is64 = is64;
}

uint64_t wasm_rt_grow_memory(wasm_rt_memory_t* mem, uint64_t pages)
{
    (void)mem;
    (void)pages;
    return (uint64_t)-1;   /* memory.grow fails: the programs have no heap */
}

void wasm_rt_free_memory(wasm_rt_memory_t* mem) { mem->data = NULL; }

void wasm_rt_allocate_funcref_table(wasm_rt_funcref_table_t* t, uint32_t elements, uint32_t max_elements)
{
    t->data = (wasm_rt_funcref_t*)calloc(elements ? elements : 1, sizeof(wasm_rt_funcref_t));
    t->size = elements;
    t->max_size = max_elements;
}

void wasm_rt_free_funcref_table(wasm_rt_funcref_table_t* t)
{
    free(t->data);
    t->data = NULL;
}

void wasm_rt_allocate_externref_table(wasm_rt_externref_table_t* t, uint32_t elements, uint32_t max_elements)
{
    t->data = (wasm_rt_externref_t*)calloc(elements ? elements : 1, sizeof(wasm_rt_externref_t));
    t->size = elements;
    t->max_size = max_elements;
}

void wasm_rt_free_externref_table(wasm_rt_externref_table_t* t)
{
    free(t->data);
    t->data = NULL;
}
