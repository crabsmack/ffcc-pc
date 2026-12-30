#include "ffcc/pppVertexAttend.h"
#include "ffcc/linkage.h"
#include "ffcc/partMng.h"
#include "dolphin/mtx.h"
#include <stddef.h>

#if TARGET_PC
#include "ffcc/mapmesh.h"
// size_literals kind "view", as W15's pppVertexAp: these are views of game types at their
// GameCube offsets. On x64 each follows the real type: an entry is a pppShapeGroupRaw (disc data,
// 8 bytes), the env is _pppEnvSt (native pointers: modelTable is m_mapMeshPtr, entries
// m_shapeGroupPtr), a source is a CMapMesh whose m_vertices is "vertexData" at GameCube 0x2C.
struct VertexSetEntry
{
    s16 modelIndex;
    u8 pad2[2];
    GCPtr<u16> vertexRemap;
};
static_assert(sizeof(VertexSetEntry) == sizeof(pppShapeGroupRaw), "VertexSetEntry is a pppShapeGroupRaw");
#else
struct VertexSetEntry
{
    s16 modelIndex;
    u8 pad2[2];
    u16* vertexRemap;
};
#endif /* TARGET_PC */

#if TARGET_PC
struct VertexAttendModel
{
    u8 pad0[__builtin_offsetof(CMapMesh, m_vertices)];
    Vec* vertexData;
};
static_assert(__builtin_offsetof(VertexAttendModel, vertexData) == __builtin_offsetof(CMapMesh, m_vertices), "source view");
#else
struct VertexAttendModel
{
    u8 pad0[0x2C];
    Vec* vertexData;
};
#endif /* TARGET_PC */

#if TARGET_PC
struct VertexAttendEnv
{
    u8 pad0[__builtin_offsetof(_pppEnvSt, m_mapMeshPtr)];
    VertexAttendModel** modelTable;
    u8 padC[__builtin_offsetof(_pppEnvSt, m_shapeGroupPtr) - __builtin_offsetof(_pppEnvSt, m_shapeTablePtr)];
    VertexSetEntry* vertexSetTable;
};
static_assert(__builtin_offsetof(VertexAttendEnv, modelTable) == __builtin_offsetof(_pppEnvSt, m_mapMeshPtr), "env view");
static_assert(__builtin_offsetof(VertexAttendEnv, vertexSetTable) == __builtin_offsetof(_pppEnvSt, m_shapeGroupPtr), "env view");
#else
struct VertexAttendEnv
{
    u8 pad0[0x8];
    VertexAttendModel** modelTable;
    u8 padC[0x4];
    VertexSetEntry* vertexSetTable;
};
#endif /* TARGET_PC */

STATIC_ASSERT(offsetof(pppVertexAttendStep, m_entryIndex) == 0xC);

/*
 * --INFO--
 * PAL Address: 0x80064f6c
 * PAL Size: 200b
 * EN Address: TODO
 * EN Size: TODO
 * JP Address: TODO
 * JP Size: TODO
 */
void pppVertexAttend(_pppPObject* object, pppVertexAttendStep* step, _pppCtrlTable* ctrl)
{
    s16 entryIndex = step->m_entryIndex;
    int* stream;
    VertexAttendEnv* env;
    VertexSetEntry* setEntry;
    u16 sourceIndex;
    f32* output;
    VertexAttendModel* model;
    Vec* sourceVertex;
    MtxPtr matrix;
    Vec transformed;

    if (entryIndex < 0) {
        return;
    }

    stream = ctrl->m_serializedDataOffsets;
    env = (VertexAttendEnv*)ppvEnv;
    setEntry = (VertexSetEntry*)((u8*)env->vertexSetTable + (entryIndex * sizeof(VertexSetEntry)));
    sourceIndex = *(u16*)(object->m_workArea + stream[0]);
    output = (f32*)(object->m_workArea + stream[1]);
    model = env->modelTable[setEntry->modelIndex];
    sourceVertex = &model->vertexData[setEntry->vertexRemap[sourceIndex]];
#if TARGET_PC
    matrix = reinterpret_cast<_pppPObject*>(object->m_link.m_previous.get())->m_localMatrix.value;
#else
    matrix = reinterpret_cast<_pppPObject*>(object->m_link.m_previous)->m_localMatrix.value;
#endif

    transformed = *sourceVertex;
    PSMTXMultVec(matrix, &transformed, &transformed);

    output[0] = transformed.x;
    output[1] = transformed.y;
    output[2] = transformed.z;
}
