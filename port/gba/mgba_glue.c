/* port/gba/mgba_glue.c: the one mGBA call the port needs from a C-only header. mGBA's
 * internal/arm/isa-inlines.h (ARMWritePC: set the PC and refill the pipeline) has inline functions
 * that pass ints for enums, which C++ refuses, so core.cpp calls it through here. Compiled as C with
 * mGBA's include dirs and defines (tools/port/build.py GBA_PORT). */
#include <mgba-util/common.h>
#include <mgba/internal/arm/arm.h>
#include <mgba/internal/arm/isa-inlines.h>

void ffcc_gba_write_pc(struct ARMCore* cpu, uint32_t pc) {
    cpu->gprs[ARM_PC] = (int32_t) pc;
    ARMWritePC(cpu);
}
