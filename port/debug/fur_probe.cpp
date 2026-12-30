// port/debug/fur_probe.cpp: FFCC_FUR_PROBE=DIR, a diagnostic of Mog's fur texture.
//
// CChara::makeFurTex (game/src/chara_fur.cpp) draws 8 layers of 16,384 hairs (lines and points) into
// the EFB and copies each to the texture the fur shells sample (m_pTexBuf + layer * 0x4000, 128x128 IA4).
// Picture checks over Mog (lighting_tests' torchlit rows 4,720-5,100) differed between identical runs in
// the fur only. With the probe on, the 8 copies are read back (Aurora's readback of texture copies, after
// the copies in the FIFO's order) and each layer's FNV-1a 64 is logged to stderr and to status
// fur_probe_<n> ("h0,h1,..,h7"), with the raw layers in DIR/fur<n>.bin (8 x 0x4000 bytes): runs whose
// pictures differ show whether the texture or the shells' drawing differs. Nothing when unset.
#include <dolphin/gx.h>
#include <dolphin/gx/GXAurora.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "../status.h"

namespace {

constexpr int kLayers = 8;
constexpr u32 kLayerBytes = 0x4000;   // GXGetTexBufferSize(128, 128, GX_TF_IA4, GX_FALSE, 0)

int g_on = -1;
std::string g_dir;
AuroraReadbackStream g_stream = 0;
bool g_pending = false;
int g_seq = 0;
std::vector<unsigned char> g_buf;

bool on() {
    if (g_on < 0) {
        const char* e = std::getenv("FFCC_FUR_PROBE");
        g_on = e && *e && std::strcmp(e, "0") != 0;
        if (g_on) g_dir = e;
    }
    return g_on != 0;
}

uint64_t fnv(const unsigned char* p, size_t n) {
    uint64_t h = 1469598103934665603ull;
    for (size_t i = 0; i < n; ++i) h = (h ^ p[i]) * 1099511628211ull;
    return h;
}

}  // namespace

extern "C" void port_fur_probe_capture(const void* base) {
    if (!on() || !base) return;
    // the layers' address, to find the same texture in a Dolphin MEM1 dump (EFB copies go to RAM there)
    char a[24];
    std::snprintf(a, sizeof a, "%08llx", static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(base)));
    ffcc::status::set("fur_probe_base", a);
    if (!g_stream) g_stream = AuroraReadbackCreateStream();
    AuroraReadbackCopySrc src[kLayers];
    for (int i = 0; i < kLayers; ++i) src[i] = {static_cast<u64>(i), static_cast<const unsigned char*>(base) + i * kLayerBytes};
    if (AuroraReadbackCaptureCopies(g_stream, src, kLayers)) {
        g_pending = true;
    } else {
        std::fprintf(stderr, "[fur_probe] capture refused\n");
        ffcc::status::set("fur_probe_refused", 1LL);
    }
}

// Each game frame (port_frame_hook): a pending capture's result, once Aurora has it.
extern "C" void port_fur_probe_poll(void) {
    if (!g_pending) return;
    g_buf.assign(static_cast<size_t>(kLayers) * kLayerBytes, 0);
    AuroraReadbackDest d[kLayers];
    for (int i = 0; i < kLayers; ++i) d[i] = {static_cast<u64>(i), g_buf.data() + i * kLayerBytes, kLayerBytes, GX_FALSE};
    if (!AuroraReadbackGet(g_stream, d, kLayers) || !d[0].found) return;
    g_pending = false;
    std::string line;
    for (int i = 0; i < kLayers; ++i) {
        char h[24];
        std::snprintf(h, sizeof h, "%s%016llx", i ? "," : "",
                      d[i].found ? static_cast<unsigned long long>(fnv(g_buf.data() + i * kLayerBytes, kLayerBytes)) : 0ull);
        line += h;
    }
    const int n = g_seq++;
    std::fprintf(stderr, "[fur_probe] %d %s\n", n, line.c_str());
    ffcc::status::set(("fur_probe_" + std::to_string(n)).c_str(), line.c_str());
    if (g_dir.size() > 1) {
        const std::string path = g_dir + "/fur" + std::to_string(n) + ".bin";
        if (FILE* f = std::fopen(path.c_str(), "wb")) {
            std::fwrite(g_buf.data(), 1, g_buf.size(), f);
            std::fclose(f);
        }
    }
}
