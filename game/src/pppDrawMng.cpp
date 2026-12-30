#include "ffcc/pppDrawMng.h"

#include "ffcc/graphic.h"
#include "ffcc/linkage.h"
#include "ffcc/p_chara.h"
#include "ffcc/game.h"
#include "ffcc/partMng.h"
#include "ffcc/pppPart.h"
#if TARGET_PC
#include "../../port/p5/drawonly.h"   // P-W1: port_drawonly_keep_return
#include "../../port/p5/camera.h"     // the split camera's camera-anchored sets
#endif /* TARGET_PC */

/*
 * --INFO--
 * Address:	TODO
 * Size:	TODO
 */
void pppDrawMng::AddPrim(float depth, CCharaPcs::CHandle* handle)
{
	pppDrawPrimitive* primative;
	int index = 0x100 - (int)(depth * m_depthScale);

	if (index < 0 || index >= (int)(sizeof(m_primitiveRefs) / sizeof(pppDrawPrimitive*)))
	{
		return;
	}

	primative = m_nextFree;

	if (primative >= m_primitivePool + sizeof(m_primitivePool) / sizeof(pppDrawPrimitive)) {
		return;
	}

	m_nextFree++;

	primative->m_type = 1;
	primative->m_handle = handle;
	primative->m_next = m_primitiveRefs[index];
	m_primitiveRefs[index] = primative;
}

/*
 * --INFO--
 * Address:	TODO
 * Size:	TODO
 */
void pppDrawMng::AddPrim(float depth, _pppMngSt* pppMngSt, signed char offset)
{
	int index = 0x100 - static_cast<int>(depth * m_depthScale);

	if (index < 0 || index >= (int)(sizeof(m_primitiveRefs) / sizeof(pppDrawPrimitive*)))
	{
		return;
	}

	if (offset != 0)
	{
		index += static_cast<int>(offset);

		if (index < 0)
		{
			index = 0;
		}
		else if (index >= (int)(sizeof(m_primitiveRefs) / sizeof(pppDrawPrimitive*)))
		{
			index = sizeof(m_primitiveRefs) / sizeof(pppDrawPrimitive*) - 1;
		}
	}

	if (m_nextFree >= m_primitivePool + sizeof(m_primitivePool) / sizeof(pppDrawPrimitive))
	{
		return;
	}

	pppDrawPrimitive* primative = m_nextFree++;

	primative->m_type = 0;
	primative->m_handle = pppMngSt;
	primative->m_next = m_primitiveRefs[index];
	m_primitiveRefs[index] = primative;
}

/*
 * --INFO--
 * Address:	TODO
 * Size:	TODO
 */
void pppDrawMng::AddPrimOt(unsigned long otIndex, _pppMngSt* pppMngSt)
{
	if (m_nextFree >= m_primitivePool + sizeof(m_primitivePool) / sizeof(pppDrawPrimitive))
	{
		return;
	}

	pppDrawPrimitive* primative = m_nextFree++;

	primative->m_type = 0;
	primative->m_handle = pppMngSt;
	primative->m_next = m_primitiveRefs[otIndex];
	m_primitiveRefs[otIndex] = primative;
}

/*
 * --INFO--
 * PAL Address: 0x8007BCC8
 * PAL Size: 292b
 * EN Address: 0x8007B6A8
 * EN Size: 248b
 * JP Address: TODO
 * JP Size: TODO
 */
void pppDrawMng::DrawOt()
{
	pppDrawPrimitive* first;
	int count = sizeof(m_primitiveRefs) / sizeof(m_primitiveRefs[0]); // 0x400
	pppDrawPrimitive** slot = m_primitiveRefs + (count - 1);
	unsigned char lastType = 3;

	do
	{
		first = *slot;

		if (first != 0)
		{
			pppDrawPrimitive* prim = first;
			do
			{
				switch (prim->m_type)
				{
				case 0:
					if (lastType != prim->m_type)
					{
						pppInitDrawEnv(0);
					}

#if TARGET_PC
					{
					// P-W1: a set only the split camera draws leaves no trace (pppPart.cpp)
					const int portKept = pppPortKeepSplitSet((_pppMngSt*)prim->m_handle);
					// the slot's m_env, not slot + 4 (the GameCube offset; 8 on x64)
					ppvEnv = &((CPartMng::PppPdtSlot*)(*(void**)prim->m_handle))->m_env;
#else
					ppvEnv = (_pppEnvSt*)((char*)(*(void**)prim->m_handle) + 4);
#endif /* TARGET_PC */
					ppvMng = (_pppMngSt*)prim->m_handle;
					pppSetFpMatrix((_pppMngSt*)prim->m_handle);
#if TARGET_PC
					// the split camera: a camera-anchored set draws with S's projection
					const int portAnchor = port_cam_anchor_begin(prim->m_handle);
					_pppDrawPart((_pppMngSt*)prim->m_handle);
					port_cam_anchor_end(portAnchor);
#else
					_pppDrawPart((_pppMngSt*)prim->m_handle);
#endif /* TARGET_PC */
#if TARGET_PC
					if (portKept) {
						port_drawonly_keep_return();
					}
					}
#endif /* TARGET_PC */
					break;
				case 1:
#ifdef VERSION_GCCP01
					Graphic.SetDrawDoneDebugDataPartControl(0x7ffe);
#endif

					if (lastType != prim->m_type)
					{
						pppInitDrawEnv(0);
						CharaPcs.InitEnv(4);
					}

					((CCharaPcs::CHandle*)prim->m_handle)->Draw(4);

#ifdef VERSION_GCCP01
					Graphic.SetDrawDoneDebugDataPartControl(0x7fff);
#endif
					break;
				default:
					break;
				}

				lastType = prim->m_type;
				prim = prim->m_next;
			}
			while (prim != 0);
		}

		count--;
		slot--;
	}
	while (count != 0);
}

/*
 * --INFO--
 * PAL Address: 0x8007BDEC
 * PAL Size: 84b
 * EN Address: TODO
 * EN Size: TODO
 * JP Address: TODO
 * JP Size: TODO
 */
void pppDrawMng::ClearOt()
{
	int count = sizeof(m_primitiveRefs) / sizeof(pppDrawPrimitive*);
	pppDrawPrimitive** primitiveRef = m_primitiveRefs;

	if (Game.m_currentMapId == 0x21)
	{
		m_depthScale = 0.0512f;
	}
	else
	{
		m_depthScale = 0.512f;
	}

	do
	{
		count--;
		*primitiveRef++ = (pppDrawMng::pppDrawPrimitive*)nullptr;
	}
	while (count != 0);

	m_nextFree = m_primitivePool;
}
