#ifndef _FFCC_BASEOBJ_H_
#define _FFCC_BASEOBJ_H_

#include "ffcc/cflat_runtime.h"

class CGBaseObj : public CFlatRuntime::CObject
{
public:
	CGBaseObj() {}

#if TARGET_PC
	// game.cpp and gobject.cpp define GetCID and onFrame `inline` but other units' vtables name them
	// (CodeWarrior emitted the bodies out of line anyway): `used` makes their defining units emit them
	inline virtual int GetCID() __attribute__((used));
#else
	inline virtual int GetCID();               // vtable entry 0xC
#endif /* TARGET_PC */
	inline virtual void InitFinished();        // vtable entry 0x10
	virtual void onPush(CGBaseObj* other, int); // vtable entry 0x14
	virtual void onTalk(CGBaseObj* other, int); // vtable entry 0x18
	virtual void onCreate();                    // vtable entry 0x1c
	virtual void onDestroy();                   // vtable entry 0x20
#if TARGET_PC
	inline virtual void onFrame() __attribute__((used));
#else
	inline virtual void onFrame();              // vtable entry 0x24
#endif /* TARGET_PC */
	virtual void onDraw();                      // vtable entry 0x28

	/*
	 * --INFO--
	 * PAL Address: UNUSED
	 * PAL Size: 76b
	 * EN Address: 0x8001DD5C
	 * EN Size: 96b
	 * JP Address: TODO
	 * JP Size: TODO
	 */
	int IsKindOf(unsigned short cid)
	{
		return (static_cast<unsigned short>(GetCID()) & cid) == cid;
	}

	void Create();
	void Destroy();
	void Frame();
	void Draw();

	union {
		unsigned char m_isActive;
		struct ActiveBits {
			signed char active : 1;
			signed char : 7;
		} m_isActiveBits;
	};
#if TARGET_PC
	FFCC_TAIL_PAD(7)   // port/compat/ffcc_compat.h: Windows' layout on Linux too
#endif
};

#endif // _FFCC_BASEOBJ_H_
