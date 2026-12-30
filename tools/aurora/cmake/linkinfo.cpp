// The link probe of tools/aurora/cmake: references one entry point of each Aurora library the
// port uses (and the two ffcc-pc patch APIs), so a successful link proves the reported library
// set resolves. Never run for anything but that; build.py reads its compile and link lines.
#include <aurora/aurora.h>
#include <aurora/dvd.h>
#include <aurora/os_time.h>
#include <dolphin/card.h>
#include <dolphin/dvd.h>
#include <dolphin/gd.h>
#include <dolphin/gx.h>
#include <dolphin/mtx.h>
#include <dolphin/os.h>
#include <dolphin/pad.h>
#include <dolphin/si.h>
#include <dolphin/thp.h>
#include <dolphin/vi.h>

#include <cstdio>

int main(int argc, char** argv) {
  const void* refs[] = {
      reinterpret_cast<const void*>(&aurora_initialize), reinterpret_cast<const void*>(&aurora_set_os_time_callback),
      reinterpret_cast<const void*>(&aurora_dvd_open),   reinterpret_cast<const void*>(&OSInit),
      reinterpret_cast<const void*>(&GXSetCopyClear),    reinterpret_cast<const void*>(&GDInitGDLObj),
      reinterpret_cast<const void*>(&VIConfigure),       reinterpret_cast<const void*>(&PADRead),
      reinterpret_cast<const void*>(&SIProbe),           reinterpret_cast<const void*>(&C_MTXIdentity),
      reinterpret_cast<const void*>(&DVDOpen),           reinterpret_cast<const void*>(&CARDInit),
      reinterpret_cast<const void*>(&THPVideoDecode),
  };
  AuroraConfig config{};
  config.mem1Base = nullptr; // the patched field (0001-host-mem1.patch)
  std::printf("%d\n", static_cast<int>(sizeof(refs) / sizeof(refs[0])) + (argc > 99 ? argv[0][0] : 0));
  return 0;
}
