// cw_runtime.cpp: the CodeWarrior C++ runtime entry points the game calls by name.
//
// __construct_new_array: memory.cpp's CMemory::CreateStage builds a stage's block pool with an
// explicit call, `__construct_new_array(pool, 0, 0, sizeof(CBlock), 0x20)`, as CodeWarrior's
// `new T[n]` does. The decomp's Runtime source (src/Runtime.PPCEABI.H/NMWException.cp) is the
// reference: with a block, write the array header (element size, count) at its start, construct
// each element if a constructor is given (destroying the constructed ones if one throws), and
// return the block + ARRAY_HEADER_SIZE (16). The header words are 32-bit here, as CodeWarrior's
// size_t is, so the pool keeps the GameCube layout in MEM1 (size at +0, count at +4, 8 bytes of
// padding); the game never reads them back. The partial-array cleanup only runs when a
// constructor throws; the game's one call passes no constructor, so it is left out.
#include <cstddef>
#include <cstdint>

namespace {
constexpr std::size_t kArrayHeaderSize = 16;   // NMWException.cp: ARRAY_HEADER_SIZE
using CtorDtor = void (*)(void*, int);           // MWCPlusLib.h: (objptr, CTORARG_COMPLETE = 1)
}  // namespace

extern "C" void* __construct_new_array(void* block, void* ctor, void* dtor, std::size_t size, std::size_t n) {
    (void)dtor;
    char* ptr = static_cast<char*>(block);
    if (ptr != nullptr) {
        auto* header = reinterpret_cast<std::uint32_t*>(ptr);
        header[0] = static_cast<std::uint32_t>(size);
        header[1] = static_cast<std::uint32_t>(n);
        ptr += kArrayHeaderSize;
        if (ctor != nullptr) {
            char* p = ptr;
            for (std::size_t i = 0; i < n; i++, p += size) {
                reinterpret_cast<CtorDtor>(ctor)(p, 1);
            }
        }
    }
    return ptr;
}
