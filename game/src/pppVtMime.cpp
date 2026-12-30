#include "ffcc/pppVtMime.h"
#include "global.h"
#include "ffcc/graphic.h"
#include "ffcc/partMng.h"
#include "ffcc/pppPart.h"

#include <dolphin/os/OSCache.h>

#if TARGET_PC
#include "../../port/dm/gc_ptr.h"  // GCPtr<T>: GameCube 32-bit pointer slots
#endif /* TARGET_PC */
struct VtMimeCtrl
{
    unsigned char pad0[0xC];
#if TARGET_PC
    GCPtr<int> stateOffset;
#else
    int* stateOffset;
#endif /* TARGET_PC */
};

struct VtMimeState
{
    float value;
    float velocity;
    float accel;
#if TARGET_PC
    GCPtr<void> vertexBuffer;
#else
    void* vertexBuffer;
#endif /* TARGET_PC */
};

#if TARGET_PC
#include "ffcc/mapmesh.h"
// views of game types at their GameCube offsets, as pppVertexAp.cpp: the env is
// _pppEnvSt (sourceTable is m_mapMeshPtr, 0x8 on the GameCube, 0x10 on x64) and a source is a
// CMapMesh whose m_vertices is the "positions" at GameCube 0x2C (0x30 here): kinoko_1's Molbol
// read a null position array, 3,762 times per site over 1,500 rows.
struct VtMimeSource : CMapMesh
{
};

struct VtMimeEnv
{
    CMemory::CStage* stage;
    CMaterialSet* unk4;
    VtMimeSource** sourceTable;
};
static_assert(__builtin_offsetof(VtMimeEnv, sourceTable) == __builtin_offsetof(_pppEnvSt, m_mapMeshPtr), "env view");
#else
struct VtMimeSource
{
    unsigned short vertexCount;
    unsigned char pad2[0x2A];
    float* positions;
};

struct VtMimeEnv
{
    void* stage;
    void* unk4;
    void** sourceTable;
};
#endif /* TARGET_PC */

static const char s_pppVtMime_cpp[] = "pppVtMime.cpp";

/*
 * --INFO--
 * PAL Address: 80065034
 * PAL Size: 104b
 * EN Address: TODO
 * EN Size: TODO
 * JP Address: TODO
 * JP Size: TODO
 */
void pppVtMimeDes(_pppPObjLink* object, _pppCtrlTable* ctrl)
{
    VtMimeState* state = (VtMimeState*)(((_pppPObject*)object)->m_workArea + ctrl->m_serializedDataOffsets[0]);

    if (state->vertexBuffer != 0) {
        Graphic._WaitDrawDone(const_cast<char*>(s_pppVtMime_cpp), 0x50);
        pppMemFree(state->vertexBuffer);
        state->vertexBuffer = 0;
    }
}

/*
 * --INFO--
 * PAL Address: 8006509c
 * PAL Size: 36b
 * EN Address: TODO
 * EN Size: TODO
 * JP Address: TODO
 * JP Size: TODO
 */
void pppVtMimeCon2(_pppPObjLink* object, _pppCtrlTable* ctrl)
{
    VtMimeState* state = (VtMimeState*)(((_pppPObject*)object)->m_workArea + ctrl->m_serializedDataOffsets[0]);

    state->value = state->velocity = state->accel = 0.0f;
}

/*
 * --INFO--
 * PAL Address: 800650c0
 * PAL Size: 44b
 * EN Address: TODO
 * EN Size: TODO
 * JP Address: TODO
 * JP Size: TODO
 */
void pppVtMimeCon(_pppPObjLink* object, _pppCtrlTable* ctrl)
{
    VtMimeState* state = (VtMimeState*)(((_pppPObject*)object)->m_workArea + ctrl->m_serializedDataOffsets[0]);

    state->value = state->velocity = state->accel = 0.0f;
    state->vertexBuffer = 0;
}

/*
 * --INFO--
 * PAL Address: 800650ec
 * PAL Size: 484b
 * EN Address: TODO
 * EN Size: TODO
 * JP Address: TODO
 * JP Size: TODO
 */
void pppDrawVtMime(_pppPObject* object, VtMimeData* data, _pppCtrlTable* ctrl)
{
    object->m_drawMatrixPtr = 0;

    int vertIdx1 = data->sourceA;
    if (vertIdx1 == 0xFFFF && data->sourceB == 0xFFFF) {
        return;
    }

    VtMimeState* state = (VtMimeState*)(object->m_workArea + ctrl->m_serializedDataOffsets[0]);
    VtMimeEnv* env = (VtMimeEnv*)ppvEnv;
#if TARGET_PC
    VtMimeSource** sourceTable = env->sourceTable;
    int vertIdx2 = data->sourceB;
    VtMimeSource* vert1Data = sourceTable[vertIdx1];
    VtMimeSource* vert2Data = sourceTable[vertIdx2];
    float* vert1Pos = reinterpret_cast<float*>(vert1Data->m_vertices);
    float* vert2Pos = reinterpret_cast<float*>(vert2Data->m_vertices);
    int vertCount = vert1Data->m_vertexCount;
#else
    void** sourceTable = env->sourceTable;
    int vertIdx2 = data->sourceB;
    VtMimeSource* vert1Data = (VtMimeSource*)sourceTable[vertIdx1];
    VtMimeSource* vert2Data = (VtMimeSource*)sourceTable[vertIdx2];
    float* vert1Pos = vert1Data->positions;
    float* vert2Pos = vert2Data->positions;
    int vertCount = vert1Data->vertexCount;
#endif /* TARGET_PC */
#if TARGET_PC
    void* memSlot = state->vertexBuffer;   // the work slot is a 32-bit GCPtr<void>
    void** memPtr = &memSlot;
#else
    void** memPtr = &state->vertexBuffer;
#endif /* TARGET_PC */

    if (*memPtr == 0) {
        *memPtr = pppMemAlloc((unsigned long)(vertCount * 0xC), reinterpret_cast<CMemory::CStage*>(env->stage),
                              const_cast<char*>(s_pppVtMime_cpp), 0x2B);
#if TARGET_PC
        state->vertexBuffer = memSlot;
#endif /* TARGET_PC */
    }

    float* outputVerts = (float*)*memPtr;
    int pairCount = vertCount;
    for (; pairCount != 0; pairCount--) {
        outputVerts[0] = vert1Pos[0] + state->value * (vert2Pos[0] - vert1Pos[0]);
        outputVerts[1] = vert1Pos[1] + state->value * (vert2Pos[1] - vert1Pos[1]);
        outputVerts[2] = vert1Pos[2] + state->value * (vert2Pos[2] - vert1Pos[2]);
        vert1Pos += 3;
        vert2Pos += 3;
        outputVerts += 3;
    }

    DCFlushRange(*memPtr, (unsigned long)(vertCount * 0xC));

    object->m_drawMatrixPtr = reinterpret_cast<Vec*>(*memPtr);
}

/*
 * --INFO--
 * PAL Address: 800652d0
 * PAL Size: 128b
 * EN Address: TODO
 * EN Size: TODO
 * JP Address: TODO
 * JP Size: TODO
 */
void pppVtMime(_pppPObject* object, VtMimeData* data, _pppCtrlTable* ctrl)
{
    VtMimeState* state = (VtMimeState*)(object->m_workArea + ctrl->m_serializedDataOffsets[0]);

    if (ppvUserStopPartF != 0) {
        return;
    }

    state->velocity += state->accel;
    state->value += state->velocity;
    if (data->id == object->m_graphId) {
        state->value += data->addX;
        state->velocity += data->addY;
        state->accel += data->addZ;
    }
}
#if TARGET_PC
#include "../../port/dm/gate/pppVtMime.inc"
#endif
