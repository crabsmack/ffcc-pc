#include "ffcc/chunkfile.h"

#include <PowerPC_EABI_Support/Msl/MSL_C/MSL_Common/string.h>
#if TARGET_PC
// chunk files stay big-endian in memory; the typed reads (and the headers) swap on read.
#include "../../port/dm/gc_ptr.h"
#endif

/*
 * --INFO--
 * PAL Address: 0x80012BA8
 * PAL Size: 4b
 * EN Address: TODO
 * EN Size: TODO
 * JP Address: TODO
 * JP Size: TODO
 */
CChunkFile::CChunkFile()
{
}
/*
 * --INFO--
 * PAL Address: 0x80012B7C
 * PAL Size: 44b
 * EN Address: TODO
 * EN Size: TODO
 * JP Address: TODO
 * JP Size: TODO
 */
CChunkFile::CChunkFile(void* filePtr)
{
    SetBuf(filePtr);
}

/*
 * --INFO--
 * PAL Address: 0x80012B50
 * PAL Size: 44b
 * EN Address: TODO
 * EN Size: TODO
 * JP Address: TODO
 * JP Size: TODO
 */
void CChunkFile::SetBuf(void* filePtr)
{
#if TARGET_PC
    unsigned int header = be32((unsigned char*)(filePtr) + 4);
#else
    unsigned int header = *reinterpret_cast<unsigned int*>((unsigned char*)(filePtr) + 4);
#endif
    unsigned int scopeSize = header & 0x00FFFFFF;

    m_base = (unsigned char*)(filePtr);
    m_headerPtr = (unsigned char*)(filePtr);
    m_scopeSize = scopeSize;
    m_scopeOffset = 0;
    m_lastChunkSize = -1;
    m_stackDepth = 0;
}

/*
 * --INFO--
 * PAL Address: 0x80012ABC
 * PAL Size: 148b
 * EN Address: TODO
 * EN Size: TODO
 * JP Address: TODO
 * JP Size: TODO
 */
void CChunkFile::PushChunk()
{
    m_chunkScopes[m_stackDepth].m_scopeSize = m_scopeSize;
    m_chunkScopes[m_stackDepth].m_lastChunkSize = m_lastChunkSize;
    m_chunkScopes[m_stackDepth].m_scopeOffset = m_scopeOffset;
    m_chunkScopes[m_stackDepth].m_base = m_headerPtr;
    m_chunkScopes[m_stackDepth].m_headerPtr = m_cursor;
    m_stackDepth = m_stackDepth + 1;
    m_scopeSize = m_lastChunkSize;
    m_scopeOffset = 0;
    m_lastChunkSize = -1;
    m_headerPtr = m_cursor;
}

/*
 * --INFO--
 * PAL Address: 0x80012A48
 * PAL Size: 116b
 * EN Address: TODO
 * EN Size: TODO
 * JP Address: TODO
 * JP Size: TODO
 */
void CChunkFile::PopChunk()
{
    m_stackDepth = m_stackDepth - 1;
    m_scopeSize = m_chunkScopes[m_stackDepth].m_scopeSize;
    m_lastChunkSize = m_chunkScopes[m_stackDepth].m_lastChunkSize;
    m_scopeOffset = m_chunkScopes[m_stackDepth].m_scopeOffset;
    m_headerPtr = m_chunkScopes[m_stackDepth].m_base;
    m_cursor = m_chunkScopes[m_stackDepth].m_headerPtr;
}

/*
 * --INFO--
 * PAL Address: 0x80012988
 * PAL Size: 192b
 * EN Address: 0x80012968
 * EN Size: 192b
 * JP Address: TODO
 * JP Size: TODO
 */
int CChunkFile::GetNextChunk(CChunk& outChunk)
{
    int skip;

    if (m_lastChunkSize < 0) {
        skip = 0;
    } else {
        skip = ((m_lastChunkSize + 0xF) / 0x10) * 0x10 + 0x10;
    }

    m_scopeOffset += skip;
    m_headerPtr += skip;
    m_cursor = m_headerPtr;

    if ((int)m_scopeSize <= m_scopeOffset) {
        return false;
    }

    outChunk.m_id = Get4();
    outChunk.m_size = Get4();
    outChunk.m_arg0 = Get4();
    outChunk.m_version = Get4();

    m_lastChunkSize = static_cast<int>(outChunk.m_size);

    return true;
}

/*
 * --INFO--
 * PAL Address: 0x80012980
 * PAL Size: 8b
 * EN Address: TODO
 * EN Size: TODO
 * JP Address: TODO
 * JP Size: TODO
 */
unsigned char* CChunkFile::GetAddress()
{
    return m_cursor;
}

/*
 * --INFO--
 * PAL Address: 0x80012934
 * PAL Size: 76b
 * EN Address: TODO
 * EN Size: TODO
 * JP Address: TODO
 * JP Size: TODO
 */
void CChunkFile::Get(void* dest, long size)
{
    memcpy(dest, m_cursor, size);
    m_cursor += size;
}

/*
 * --INFO--
 * PAL Address: 0x80012920
 * PAL Size: 20b
 * EN Address: TODO
 * EN Size: TODO
 * JP Address: TODO
 * JP Size: TODO
 */
unsigned char CChunkFile::Get1()
{
    unsigned char* value = m_cursor;

    m_cursor += sizeof(unsigned char);

    return *value;
}

/*
 * --INFO--
 * PAL Address: 0x8001290C
 * PAL Size: 20b
 * EN Address: TODO
 * EN Size: TODO
 * JP Address: TODO
 * JP Size: TODO
 */
unsigned short CChunkFile::Get2()
{
    unsigned short* value = (unsigned short*)m_cursor;

    m_cursor += sizeof(unsigned short);

#if TARGET_PC
    return be16(value);
#else
    return *value;
#endif
}

/*
 * --INFO--
 * PAL Address: 0x800128F8
 * PAL Size: 20b
 * EN Address: 0x800128D8
 * EN Size: 20b
 * JP Address: TODO
 * JP Size: TODO
 */
unsigned int CChunkFile::Get4()
{
    unsigned int* value = (unsigned int*)m_cursor;

    m_cursor += sizeof(unsigned int);

#if TARGET_PC
    return be32(value);
#else
    return *value;
#endif
}

/*
 * --INFO--
 * PAL Address: 0x800128D4
 * PAL Size: 36b
 * EN Address: TODO
 * EN Size: TODO
 * JP Address: TODO
 * JP Size: TODO
 */
float CChunkFile::GetF4()
{
    union {
        unsigned int bits;
        float value;
    } u;

    u.bits = Get4();
    return u.value;
}

/*
 * --INFO--
 * PAL Address: 0x800128B0
 * PAL Size: 36b
 * EN Address: TODO
 * EN Size: TODO
 * JP Address: TODO
 * JP Size: TODO
 */
char* CChunkFile::GetString()
{
    char* stringPtr = (char*)m_cursor;
    unsigned char currentChar;

    do
    {
        currentChar = *m_cursor++;
    } while (currentChar != 0);

    return stringPtr;
}

/*
 * --INFO--
 * PAL Address: UNUSED
 * PAL Size: 16b
 * EN Address: TODO
 * EN Size: TODO
 * JP Address: TODO
 * JP Size: TODO
 */
inline void CChunkFile::Skip(unsigned long size)
{
    m_cursor += size;
}

/*
 * --INFO--
 * PAL Address: 0x80012880
 * PAL Size: 48b
 * EN Address: TODO
 * EN Size: TODO
 * JP Address: TODO
 * JP Size: TODO
 */
void CChunkFile::Align(unsigned long alignment)
{
    unsigned long offset = (unsigned long)(m_cursor - m_base);
    offset += alignment - 1;
    offset -= offset % alignment;
    m_cursor = m_base + offset;
}
#if TARGET_PC
// The chunked formats whose loaders read every CPU-side field through Get1/Get2/Get4/GetF4 (
// W7): their raw payloads are GX data only (texels and TLUTs, textureman.cpp:278-304; display lists,
// mapmesh.cpp:451), which Aurora takes in GameCube byte order. .tex/.mtx: CTextureSet::Create;
// .mpl: CMapMesh::ReadOtmMesh; .mid: CMapHit::ReadOtmHit. The other chunked formats also copy raw
// CPU-side payloads (anim keys, vertex/weight arrays, bytecode, .cfd blocks, .pdt) and stay
// unregistered until their element swaps land (wave 3).
static struct ChunkFileFormatsSwapped {
    ChunkFileFormatsSwapped() {
        port_dm_format_swapped(".tex");
        port_dm_format_swapped(".mtx");
        port_dm_format_swapped(".mpl");
        port_dm_format_swapped(".mid");
    }
} s_chunkFileFormatsSwapped;
#endif
