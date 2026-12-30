#ifndef _FFCC_REF_H_
#define _FFCC_REF_H_

class CRef
{
public:
	CRef();
	virtual ~CRef();
	void AddRef() { refCount++; }
	int GetRef() { return refCount; }
	void Release()
	{
		if (--refCount == 0) {
			delete this;
		}
	}

	int refCount;
#if TARGET_PC
	FFCC_TAIL_PAD(4)   // port/compat/ffcc_compat.h: Windows' layout on Linux too
#endif
};

#endif
