#ifndef _FFCC_MATERIALMAN_H_
#define _FFCC_MATERIALMAN_H_

#include "ffcc/color.h"
#include "ffcc/manager.h"
#include "ffcc/mapshadow.h"
#include "ffcc/memory.h"
#include "ffcc/p_light.h"
#include "ffcc/ptrarray_decl.h"
#include "ffcc/ref.h"

#include <dolphin/gx.h>
#if TARGET_PC
struct BeS16Vec;   // ffcc/chara.h
#endif /* TARGET_PC */
#include <dolphin/mtx.h>

class CChunkFile;
class CMaterial;
class CMaterialSet;
class CTexture;
class CTextureSet;
class CFullScreenShadow;
class CLightPcs;
class CAmemCacheSet;
class CMapKeyFrame;
class CMapTexAnim;
struct Vec;
struct CBound;

class CTexScroll
{
public:
    CTexScroll();
    ~CTexScroll();
    void Calc();

    unsigned char m_type0;
    unsigned char m_type1;
    unsigned char m_pad[2];
    float m_u0;
    float m_v0;
#if TARGET_PC
    // 32-bit slots, so CMaterial (4 of these) keeps a GameCube-sized heap block in the
    // fixed 128 KB "CMaterial.material" stage (see CMaterial)
    union {
        float m_u1;
        GCPtr<CMapKeyFrame> m_uKeyFrame;
    };
    union {
        float m_v1;
        GCPtr<CMapKeyFrame> m_vKeyFrame;
    };
#else
    union {
        float m_u1;
        CMapKeyFrame* m_uKeyFrame;
    };
    union {
        float m_v1;
        CMapKeyFrame* m_vKeyFrame;
    };
#endif /* TARGET_PC */
};
#ifndef TARGET_PC
typedef char CTexScroll_size_check[(sizeof(CTexScroll) == 0x14) ? 1 : -1];
#endif /* TARGET_PC */
#if TARGET_PC
static_assert(sizeof(CTexScroll) == 0x14, "CTexScroll keeps its GameCube 0x14 bytes");
#endif /* TARGET_PC */

class CMaterialMan : public CManager
{
    friend class CMaterial;
#if TARGET_PC
    friend struct PortDrawOnly;   // P-W1: port/p5/drawonly_game.cpp names its draw-only fields
#endif /* TARGET_PC */

public:
    enum TEV_BIT
    {
        TODO,
    };

    CMaterialMan();
    
    void Init();
    void Quit();
    /*
     * --INFO--
     * PAL Address: 0x8002EF48
     * PAL Size: 84b
     * EN Address: 0x8002ED3C
     * EN Size: 84b
     * JP Address: TODO
     * JP Size: TODO
     */
    void InitEnv()
    {
        m_curEnvTevBit = 0x000ACE0F;
        m_activeEnvTevBit = 0xFFFFFFFF;
        m_vtxDescMode = 0xFF;
        m_texMapIdCur = m_stdTexMapId = 0;
        m_texMtxCur = m_stdTexMtx = 0x1E;
        m_texCoordIdCur = m_stdTexCoordId = 0;
        m_blendMode = 0xFF;
        m_fogEnable = 0xFF;
        m_shadowMaterialCount = 0;
        m_shadowTextureCount = 0;
        m_shadowKColorMask = 0;
    }
    /*
     * --INFO--
     * PAL Address: 0x8002EF24
     * PAL Size: 36b
     * EN Address: 0x8002ED18
     * EN Size: 36b
     * JP Address: TODO
     * JP Size: TODO
     */
    void LockEnv()
    {
        m_stdTexMapId = m_texMapIdCur;
        m_stdTexMtx = m_texMtxCur;
        m_stdTexCoordId = m_texCoordIdCur;
        m_stdEnvTevBit = m_curEnvTevBit;
    }
    void SetBlendMode(CMaterialSet*, int);
    void addtev_bump_st(int, _GXTevScale);
    void addtev_bump_water(_GXTevScale);
    void addtev_bump_spec_col_water(_GXTevScale);
    void addtev_bump_jimen(_GXTevScale);
    void addtev_lightmap(long);
    void addtev_shadow(long);
    void addtev_stdShadow(unsigned long);
    void addtev_full_shadow(long);
    void SetUnderWaterTex();
    void SetMaterial(CMaterialSet*, int, int, _GXTevScale);
    void SetMaterialCharaShadow(CMaterial*);
    void SetMaterialPart(CMaterialSet*, int, int);
    void SetMaterialMenu(CMaterialSet*, int, int);
    void SetStoneTexObj(_GXTexObj* texObj)
    {
        m_manaParaboloidTexObj0 = texObj;
    }
    void SetObjMatrix(float(*)[4], float(*)[4]);
    void SetTexScroll(float, float, float, float);
    void SetFullScreenShadow(CFullScreenShadow&, float(*)[4], long);
    void SetShadow(CMapShadow&, float(*)[4], int, unsigned long);
#if TARGET_PC
    void SetShadowBit32(CMapShadow::TARGET, u32*, float(*)[4]);
#else
    void SetShadowBit32(CMapShadow::TARGET, unsigned long*, float(*)[4]);
#endif /* TARGET_PC */
    void SetPosition(CMapShadow::TARGET, Vec*, float, float, float(*)[4], int);
    int GetCharaShadow(int, CMaterial**, float(**)[4], Vec*, float, float, int);
    void SetShadowBound(CMapShadow::TARGET, CBound*, float(*)[4]);
    void InitVtxFmt(int, _GXCompType, int, _GXCompType, int, _GXCompType, int);
    void IncNumTevStage();
    int GetTexMtxCur();
    int GetTexCoordIdCur();
    int IncTexCoordIdCur();
    int IncTexMtxCur();
    int IncTexMapIdCur();
    int GetTexMapIdCur();
    void SetStdEnv();
    void DecTexCoordIdCur();
    /*
     * --INFO--
     * PAL Address: UNUSED
     * PAL Size: TODO
     * EN Address: TODO
     * EN Size: TODO
     * JP Address: TODO
     * JP Size: TODO
     */
    void SetTevBit(CMaterialMan::TEV_BIT tevBit)
    {
        m_curEnvTevBit |= tevBit;
    }
    void ErrorTexCoordIdCur();
    void ErrorTexMtxCur();
    void ErrorTexMapIdCur();
    CMemory::CStage* GetMemoryStage();
    void SetReflectionVector(Vec* reflectionVec)
    {
        m_manaReflectionVec = reflectionVec;
    }
    void SetReflectionAlpha(unsigned char alpha)
    {
        m_reflectionAlpha = alpha;
    }
    void SetForceBlendAlpha(unsigned char alpha)
    {
        m_forceBlendAlpha = alpha;
    }
    void SetNRM(S16Vec* normals)
    {
        m_normals = normals;
#if TARGET_PC
        s_portNrmBytes = 0;   // unknown size: PortSetNrmArray takes the conservative wrapper (big-endian)
        s_portNrmLE = false;
#endif /* TARGET_PC */
    }
#if TARGET_PC
    // the shared NRM array's true size in bytes and its byte order, from its source:
    // map and .pmd meshes (CMapMesh::ReadOtmMesh, built through Get2: little-endian), chara meshes
    // (skin()'s and the disc's big-endian S16Vecs). The 13 NRM GXSetArray sites in materialman.cpp
    // go through PortSetNrmArray(stride). Static members: CMaterialMan's layout is unchanged.
    void SetNRM(S16Vec* normals, unsigned int bytes, bool littleEndian)
    {
        m_normals = normals;
        s_portNrmBytes = bytes;
        s_portNrmLE = littleEndian;
    }
    // a chara mesh's normals (ffcc/chara.h's BeS16Vec: big-endian by type); the order is the type's
    void SetNRM(BeS16Vec* normals)
    {
        SetNRM(reinterpret_cast<S16Vec*>(normals));
    }
    void SetNRM(BeS16Vec* normals, unsigned int bytes)
    {
        SetNRM(reinterpret_cast<S16Vec*>(normals), bytes, false);
    }
    void PortSetNrmArray(unsigned char stride);
    static unsigned int s_portNrmBytes;
    static bool s_portNrmLE;
#endif /* TARGET_PC */
    void GetModelViewITMtx(Mtx mtx)
    {
        PSMTXCopy(m_modelViewITMtx, mtx);
    }
    /*
     * --INFO--
     * PAL Address: UNUSED
     * PAL Size: TODO
     * EN Address: TODO
     * EN Size: TODO
     * JP Address: TODO
     * JP Size: TODO
     */
    void SetEnvTexObj(_GXTexObj* texObj)
    {
        m_manaParaboloidTexObj1 = texObj;
    }
private:
    S16Vec* m_normals;                  // 0x04
    Vec* m_manaReflectionVec;           // 0x08
    _GXTexObj* m_underWaterTexture;      // 0x0C
    Mtx m_underWaterTexMtx;              // 0x10
    unsigned int m_stdEnvTevBit;         // 0x40
    unsigned int m_activeEnvTevBit;      // 0x44
    unsigned int m_curEnvTevBit;         // 0x48
    unsigned char m_vtxDescMode;         // 0x4C
    unsigned char m_shadowMaterialType[0x0B]; // 0x4D
    int m_shadowMaterialCount;           // 0x58
    int m_shadowTextureCount;            // 0x5C
    unsigned int m_numTevStage;          // 0x60
    Mtx m_fullScreenShadowMtx0;          // 0x64
    Mtx m_fullScreenShadowMtx1;          // 0x94
    _GXTexObj* m_fullScreenShadowTexObj0; // 0xC4
    _GXTexObj* m_fullScreenShadowTexObj1; // 0xC8
    int m_manaParaboloidTexMapId;        // 0xCC
    _GXTexObj* m_manaParaboloidTexObj0;  // 0xD0
    int m_manaParaboloidTexCoordId;      // 0xD4
    unsigned char m_pad0D8[0x04];
    _GXTexObj* m_manaParaboloidTexObj1;  // 0xDC
    unsigned char m_pad0E0[0x04];
    unsigned char m_reflectionAlpha;    // 0xE4
    unsigned char m_pad0E5[0x03];
    Mtx m_modelViewITMtx;               // 0xE8
    unsigned char m_pad118[0x04];
    int m_texMapIdCur;                   // 0x11C
    int m_texMtxCur;                     // 0x120
    int m_texCoordIdCur;                 // 0x124
    int m_stdTexMapId;                   // 0x128
    int m_stdTexMtx;                     // 0x12C
    int m_stdTexCoordId;                 // 0x130
    int m_texMapIdCurShadow;             // 0x134
    int m_texMtxCurShadow;               // 0x138
    int m_texCoordIdCurShadow;           // 0x13C
    unsigned int m_unknown140;           // 0x140
    unsigned int m_texScroll0TexMtx;     // 0x144
    unsigned int m_texScroll0TexCoord;   // 0x148
    unsigned int m_unknown14C;           // 0x14C
    unsigned int m_texScroll1TexMtx;     // 0x150
    unsigned int m_texScroll1TexCoord;   // 0x154
    int m_shadowTexMapIds[5];            // 0x158
    int m_shadowTexMtxIds[5];            // 0x16C
    int m_shadowTexCoordIds[5];          // 0x180
    int m_fullScreenShadowTexMapIds0[2]; // 0x194
    int m_fullScreenShadowTexMtxIds0[2]; // 0x19C
    int m_fullScreenShadowTexCoordIds0[2]; // 0x1A4
    int m_fullScreenShadowTexMapIds1[2]; // 0x1AC
    int m_fullScreenShadowTexMtxIds1[2]; // 0x1B4
    int m_fullScreenShadowTexCoordIds1[2]; // 0x1BC
    int m_bumpTexMapIds[4];              // 0x1C4
    int m_bumpTexMtxIds[5];              // 0x1D4
    int m_bumpTexCoordIds[7];            // 0x1E8
    unsigned char m_fullShadowTevColor;  // 0x204
    unsigned char m_blendMode;           // 0x205
    unsigned char m_fogEnable;           // 0x206
    unsigned char m_forceBlendAlpha;     // 0x207
    unsigned char m_shadowKColorMask;    // 0x208
    unsigned char m_shadowKColorIds[5];  // 0x209
    unsigned char m_shadowIndices[5];    // 0x20E
    CColor m_color213;                   // 0x213
    CMemory::CStage* m_materialStage;    // 0x218
};

class CMaterial : public CRef
{
    friend class CMaterialMan;
    friend class CTexAnimSet;
    friend class CMaterialSet;
    friend class CMapTexAnim;

public:
    CMaterial();
    ~CMaterial();
    void Create(unsigned long, CMaterialMan::TEV_BIT);
    int Set(_GXTexMapID);
    void CacheLoadTexture(CAmemCacheSet*);
    void CacheUnLoadTexture(CAmemCacheSet*);
    void CacheRefCnt0UpTexture(CAmemCacheSet*);
    void CacheDumpTexture(CAmemCacheSet*);
#if TARGET_PC
    void* operator new(size_t, CMemory::CStage*, char*, int);
#else
    void* operator new(unsigned long, CMemory::CStage*, char*, int);
#endif
    void IncNumTexture();
    /*
     * --INFO--
     * PAL Address: TODO
     * PAL Size: TODO
     * EN Address: 0x8004EE5C
     * EN Size: 44b
     * JP Address: TODO
     * JP Size: TODO
     */
    void SetTevBit(CMaterialMan::TEV_BIT tevBit)
    {
        m_tevBit |= static_cast<unsigned long>(tevBit);
    }
    void SetTexBlendRate(int rate)
    {
        m_shadowKColorId = rate;
        m_tevBit |= 0x8000;
    }
    /*
     * --INFO--
     * PAL Address: TODO
     * PAL Size: TODO
     * EN Address: 0x8004EE88
     * EN Size: 8b
     * JP Address: TODO
     * JP Size: TODO
     */
    unsigned short GetNumTexture()
    {
        return m_textureCount;
    }
    void SetTag(int);
    void AddTextureIdx(int, int);
    void SetMaterialColor(unsigned int rgba)
    {
#if TARGET_PC
        // rgba is 0xRRGGBBAA (CChunkFile::Get4's be32); the console's store of it puts r first
        be32_store(&m_materialColor, rgba);
#else
        m_materialColor = *reinterpret_cast<GXColor*>(&rgba);
#endif
    }
    unsigned long GetTevBit()
    {
        return m_tevBit;
    }
    CTexture* GetTexture(int index)
    {
        return m_textureData.m_textures[index];
    }
    /*
     * --INFO--
     * PAL Address: TODO
     * PAL Size: TODO
     * EN Address: 0x80050644
     * EN Size: 172b
     * JP Address: TODO
     * JP Size: TODO
     */
    void SetTexScroll(int index, float u0, float v0, float u1, float v1)
    {
        m_textureData.m_texScroll[index].m_u0 = u0;
        m_textureData.m_texScroll[index].m_v0 = v0;
        m_textureData.m_texScroll[index].m_u1 = u1;
        m_textureData.m_texScroll[index].m_v1 = v1;
        if (0.0f == m_textureData.m_texScroll[index].m_u1) {
            m_textureData.m_texScroll[index].m_type0 = 0;
        } else {
            m_textureData.m_texScroll[index].m_type0 = 1;
        }
        if (0.0f == m_textureData.m_texScroll[index].m_v1) {
            m_textureData.m_texScroll[index].m_type1 = 0;
        } else {
            m_textureData.m_texScroll[index].m_type1 = 1;
        }
    }

public:
    friend class CTexAnimSet;

    char m_name[0x10];                    // 0x008
    unsigned short m_textureCount;        // 0x018
    short m_textureIndices[5];            // 0x01A
    unsigned long m_tevBit;               // 0x024
#if TARGET_PC
    // CMaterial lives in MaterialMan's fixed 0x20000-byte stage (materialman.cpp Init); with
    // 8-byte pointers it was 0xF8 bytes (a 0x100 block payload against the GameCube's 0xC0), and
    // new_game's first story script ran the stage out at row 691 (358 materials). 32-bit slots for
    // its pointers (here, the textures, CTexScroll's key frames) make it 0xB0: a 0xC0 block again.
    GCPtr<CLightPcs::CBumpLight> m_bumpLight;   // 0x028
#else
    CLightPcs::CBumpLight* m_bumpLight;   // 0x028
#endif /* TARGET_PC */
    float m_scaleU;                       // 0x02C
    float m_scaleV;                       // 0x030
    char m_texShiftU;                     // 0x034
    char m_texShiftV;                     // 0x035
    unsigned char m_unk36;                // 0x036
    unsigned char m_pad37;                // 0x037
    GXColor m_materialColor;              // 0x038
#if TARGET_PC
    struct TextureColorView
    {
        GCPtr<CTexture> m_texture0;       // 0x03C
        GCPtr<CTexture> m_texture1;       // 0x040
        GCPtr<CTexture> m_texture2;       // 0x044
    };
    struct {
        union {
            GCPtr<CTexture> m_textures[4];   // 0x03C
            TextureColorView m_textureColorView;
        };
#else
    struct TextureColorView
    {
        CTexture* m_texture0;             // 0x03C
        CTexture* m_texture1;             // 0x040
        CTexture* m_texture2;             // 0x044
    };
    struct {
        union {
            CTexture* m_textures[4];      // 0x03C
            TextureColorView m_textureColorView;
        };
#endif /* TARGET_PC */
        CTexScroll m_texScroll[4];        // 0x04C
    } m_textureData;
    int m_pdtSlotIndex;                   // 0x09C
    unsigned char m_blendMode;            // 0x0A0
    unsigned char m_fogEnable;            // 0x0A1
    unsigned char m_materialType;         // 0x0A2
    unsigned char m_bumpLightDirect;      // 0x0A3
    unsigned char m_shadowKColorId;       // 0x0A4
    unsigned char m_unkA5;                // 0x0A5
    unsigned char m_unkA6;                // 0x0A6
    unsigned char m_singleTextureFlag;    // 0x0A7
};

#ifndef TARGET_PC
typedef int CMaterial_size_mismatch[(sizeof(CMaterial) == 0xA8) ? 1 : -1];
#endif
#if TARGET_PC
// the vtable pointer and CRef's padding stay 8 bytes larger; what counts is the heap block:
// CStage::alloc rounds a payload up to 0x40, so 0xB0 takes the GameCube's 0xC0
static_assert(((sizeof(CMaterial) + 0x3F) & ~0x3F) == ((0xA8 + 0x3F) & ~0x3F),
              "CMaterial takes a GameCube-sized block in the CMaterial.material stage");
// CMaterialSet's table of materials: GCPtr elements, the GameCube's 4 bytes each
typedef CPtrArray<GCPtr<CMaterial> > CMaterialPtrArray;
#endif /* TARGET_PC */

class CMaterialSet : public CRef
{
public:
    CMaterialSet();
    ~CMaterialSet();
#if TARGET_PC
    void* operator new(size_t, CMemory::CStage*, char*, int);
#else
    void* operator new(unsigned long, CMemory::CStage*, char*, int);
#endif
    unsigned long GetFreeMaterielIdx();
    void Create(CChunkFile&, CTextureSet*, CMaterialMan::TEV_BIT, CLightPcs::CBumpLight*);
    void SetTextureSet(CTextureSet*);
    void SetTexture(unsigned long, unsigned long, CTexture*);
    void Calc();
    unsigned int FindTexName(char*, long*);
    void CacheLoadTexture(int, CAmemCacheSet*);
    void CacheUnLoadTexture(int, CAmemCacheSet*);
    void CacheRefCnt0UpTexture(int, CAmemCacheSet*);
    void CacheDumpTexture(int, CAmemCacheSet*);
    unsigned long Find(char*);
    void SetPartFromTextureSet(CTextureSet*, int);
    void ReleaseTag(CTextureSet*, int, CAmemCacheSet*);
    /*
     * --INFO--
     * PAL Address: TODO
     * PAL Size: TODO
     * EN Address: 0x8004EDEC
     * EN Size: 112b
     * JP Address: TODO
     * JP Size: TODO
     */
    void AddMaterial(CMaterial* material, int index)
    {
        if (static_cast<unsigned long>(index) >= static_cast<unsigned long>(m_materials.GetSize())) {
            m_materials.Add(material);
        } else {
            m_materials.SetAt(index, material);
        }
    }

#if TARGET_PC
    // the material table is allocated in the same fixed stage (SetStage at Create) at
    // capacity x sizeof(T): 32-bit slots keep the GameCube's bytes (8-byte pointers doubled them)
    CMaterialPtrArray m_materials;            // 0x008
#else
    CPtrArray<CMaterial*> m_materials;        // 0x008
#endif /* TARGET_PC */
    void SetDefaultSize(int defaultSize, int grow)
    {
        m_materials.SetDefaultSize(defaultSize);
        m_materials.SetGrow(grow);
    }
    int GetNumMaterial()
    {
        return m_materials.GetSize();
    }
    CMaterial* GetMaterial(long index)
    {
        return m_materials[index];
    }
    CMaterial* GetMaterialID(unsigned char materialId)
    {
        for (int i = 0; i < m_materials.GetSize(); i++) {
            if ((m_materials[i] != 0) && (materialId == m_materials[i]->m_unkA6)) {
                return m_materials[i];
            }
        }
        return 0;
    }
};

extern CMaterialMan MaterialMan;

#endif // _FFCC_MATERIALMAN_H_
