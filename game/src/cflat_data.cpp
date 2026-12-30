#include "ffcc/cflat_data.h"
#include "ffcc/chunkfile.h"
#include "ffcc/game.h"
#include "ffcc/memory.h"

#include <dolphin/types.h>
#include <string.h>
#if TARGET_PC
// .cfd: headers and string counts via CChunkFile's big-endian reads, DATA swapped as u16 at load
// (Create), TABL/MES are bytes
#include "../../port/dm/gc_ptr.h"
static struct CfdFormatSwapped {
	CfdFormatSwapped() { port_dm_format_swapped(".cfd"); }
} s_cfdFormatSwapped;
#endif /* TARGET_PC */

/*
 * --INFO--
 * PAL Address: 0x80097AC8
 * PAL Size: 288b
 * EN Address: 0x80097464
 * EN Size: 288b
 * JP Address: 0x80096FD4
 * JP Size: 288b
 */
void CFlatData::Destroy()
{
	// First: free per-data entries
	for (int i = 0; i < m_dataCount; i++)
	{
		if (m_data[i].m_data != nullptr)
		{
			delete static_cast<unsigned char*>(m_data[i].m_data);
			m_data[i].m_data = nullptr;
		}
		if (m_data[i].m_strings != nullptr)
		{
			delete m_data[i].m_strings;
#if TARGET_PC
			m_data[i].m_strings = (CFlatStr*)nullptr;
#else
			m_data[i].m_strings = (char**)nullptr;
#endif /* TARGET_PC */
		}
		if (m_data[i].m_stringBuf != nullptr)
		{
			delete m_data[i].m_stringBuf;
			m_data[i].m_stringBuf = (char*)nullptr;
		}
	}
	m_dataCount = 0;

	// Next: free tables
	for (int i = 0; i < m_tableCount; i++)
	{
		if (m_tabl[i].m_strings != nullptr)
		{
			delete m_tabl[i].m_strings;
#if TARGET_PC
			m_tabl[i].m_strings = (CFlatStr*)nullptr;
#else
			m_tabl[i].m_strings = (char**)nullptr;
#endif /* TARGET_PC */
		}
		if (m_tabl[i].m_stringBuf != nullptr)
		{
			delete m_tabl[i].m_stringBuf;
			m_tabl[i].m_stringBuf = (char*)nullptr;
		}
	}
	m_tableCount = 0;

	// Finally: free mes buffer
	if (m_mesBuffer != nullptr)
	{
		delete m_mesBuffer;
		m_mesBuffer = (char*)nullptr;
	}
	m_mesCount = 0;
}

/*
 * --INFO--
 * PAL Address: 0x80097BE8
 * PAL Size: 1228b
 * EN Address: 0x80097584
 * EN Size: 1228b
 * JP Address: 0x800970F4
 * JP Size: 1228b
 */
void CFlatData::Create(void* filePtr)
{
	Destroy();

	CChunkFile chunkFile(filePtr);
	CChunkFile::CChunk chunk;
	while (chunkFile.GetNextChunk(chunk))
	{
		if (chunk.m_id == 0x43464C44) // 'CFLD'
		{
			chunkFile.PushChunk();
			while (chunkFile.GetNextChunk(chunk))
			{
				switch (chunk.m_id)
				{
				case 0x44415441: // 'DATA'
				{
					m_data[m_dataCount].m_size = chunk.m_arg0;
					m_data[m_dataCount].m_data = new (Game.m_mainStage, "cflat_data.cpp", 0x45) unsigned char[chunk.m_arg0];
					chunkFile.Get(m_data[m_dataCount].m_data, chunk.m_arg0);
#if TARGET_PC
					// every DATA block's rows are u16 (CRomWork, CRomLetterWork, SItemFlatRow /
					// SCharaItemRow, the battle params, CCombi2, SPartyAnimRow, CBossArtifactStage:
					// game.cpp loadCfd; script .cfd blocks have no reader, only MES): swapped once here
					swap16(m_data[m_dataCount].m_data, chunk.m_arg0 / 2);
#endif /* TARGET_PC */

					if (chunk.m_version >= 1)
					{
						int i;
						int numStrings;
						char* stringBase;

						numStrings = chunkFile.Get4();
						m_data[m_dataCount].m_numStrings = numStrings;
#if TARGET_PC
						m_data[m_dataCount].m_strings = new (Game.m_mainStage, "cflat_data.cpp", 0x4C) CFlatStr[numStrings];
#else
						m_data[m_dataCount].m_strings = new (Game.m_mainStage, "cflat_data.cpp", 0x4C) char*[numStrings];
#endif /* TARGET_PC */
						m_data[m_dataCount].m_stringBuf = new (Game.m_mainStage, "cflat_data.cpp", 0x4D) char[numStrings];

						memcpy(m_data[m_dataCount].m_stringBuf, chunkFile.GetAddress(), numStrings);
						stringBase = (char*)chunkFile.GetAddress();

						for (i = 0; i < m_data[m_dataCount].m_numStrings; i++)
						{
							m_data[m_dataCount].m_strings[i] =
							    &m_data[m_dataCount].m_stringBuf[(char*)chunkFile.GetAddress() - stringBase];
							chunkFile.GetString();
						}
					}
					else
					{
						m_data[m_dataCount].m_numStrings = 0;
						m_data[m_dataCount].m_stringBuf = (char*)nullptr;
#if TARGET_PC
						m_data[m_dataCount].m_strings = (CFlatStr*)nullptr;
#else
						m_data[m_dataCount].m_strings = (char**)nullptr;
#endif /* TARGET_PC */
					}

					m_dataCount++;
					break;
				}
				case 0x5441424C: // 'TABL'
				{
					int i;
					char* stringBase;

					m_tabl[m_tableCount].m_numEntries = chunk.m_arg0;
#if TARGET_PC
					m_tabl[m_tableCount].m_strings = new (Game.m_mainStage, "cflat_data.cpp", 0x65) CFlatStr[chunk.m_arg0];
#else
					m_tabl[m_tableCount].m_strings = new (Game.m_mainStage, "cflat_data.cpp", 0x65) char*[chunk.m_arg0];
#endif /* TARGET_PC */
					m_tabl[m_tableCount].m_stringBuf = new (Game.m_mainStage, "cflat_data.cpp", 0x66) char[chunk.m_size];

					memcpy(m_tabl[m_tableCount].m_stringBuf, chunkFile.GetAddress(), chunk.m_size);

					stringBase = (char*)chunkFile.GetAddress();
					for (i = 0; i < m_tabl[m_tableCount].m_numEntries; i++)
					{
						m_tabl[m_tableCount].m_strings[i] =
						    &m_tabl[m_tableCount].m_stringBuf[(char*)chunkFile.GetAddress() - stringBase];
						chunkFile.GetString();
					}
					m_tableCount++;
					break;
				}
				case 0x4D455320: // 'MES '
				{
					int i;
					char* stringBase;

					m_mesCount = chunk.m_arg0;
					m_mesBuffer = new (Game.m_mainStage, "cflat_data.cpp", 0x76) char[chunk.m_size];
					memcpy(m_mesBuffer, chunkFile.GetAddress(), chunk.m_size);

					stringBase = (char*)chunkFile.GetAddress();
					for (i = 0; i < m_mesCount; i++)
					{
						m_mesPtr[i] = &m_mesBuffer[(char*)chunkFile.GetAddress() - stringBase];
						chunkFile.GetString();
					}
					break;
				}
				}
			}
			chunkFile.PopChunk();
		}
	}
}

/*
 * --INFO--
 * PAL Address: 0x800980B4
 * PAL Size: 292b
 * EN Address: 0x80097A50
 * EN Size: 292b
 * JP Address: 0x800975C0
 * JP Size: 292b
 */
CFlatData::~CFlatData()
{
	Destroy();
}

/*
 * --INFO--
 * PAL Address: 0x800981D8
 * PAL Size: 24b
 * EN Address: 0x80097B74
 * EN Size: 24b
 * JP Address: 0x800976E4
 * JP Size: 24b
 */
CFlatData::CFlatData()
{
	m_dataCount = 0;
	m_tableCount = 0;
	m_mesCount = 0;
	m_mesBuffer = (char*)nullptr;
}
