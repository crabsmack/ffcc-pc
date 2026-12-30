// port/gekko/kernels.h: C equivalents of the game's paired-single asm, one per asm
// site, each computing what its instructions compute in the order they compute it (ps.h has the
// instruction semantics). Plain types only, so port/tests/w9_chara_tests.cpp runs them against an
// interpreter of the asm text itself (tools/port/chara_tests.py).
//
//   mtx44_mult_vec4   math.cpp CMath::MTX44MultVec4 (both: w = 1 for the Vec form)
//   skin              chara.cpp CChara::CMesh::skin (the 1-, 2- and 3-weight streams)
//   i2f / i2f2        chara_anim.cpp i2f_5..7 / i2f2_5..7 (anim BANK dequantization)
//   fur_shell_pos     chara_fur.cpp:669 (shell position = pos + normal * shell length)
//   fur_pos_uv        chara_fur.cpp:878 (position and UV for the pick test)
//
// Byte order: everything the asm reads with psq_l/lhz (anim banks, s16 vertex/normal/UV arrays,
// the weight streams) is big-endian in memory, as on the GameCube, and is read and written
// big-endian here; matrices and float outputs are host floats (the C code's own Mtx/Vec).
#ifndef FFCC_PORT_GEKKO_KERNELS_H
#define FFCC_PORT_GEKKO_KERNELS_H

#include "ps.h"

namespace gekko {

// CMath::MTX44MultVec4: out[r] = fma(z, m[r][2], m[r][0]*x) + fma(w, m[r][3], m[r][1]*y)
//   ps_mul f12 = (m0*x, m1*y); ps_madd f13 = (z*m2 + f12.0, w*m3 + f12.1); ps_sum: f13.0 + f13.1
inline void mtx44_mult_vec4(const float (*m)[4], float x, float y, float z, float w, float* out) {
    for (int r = 0; r < 4; r++) {
        const float p0 = m[r][0] * x;
        const float p1 = m[r][1] * y;
        const float s0 = madd(z, m[r][2], p0);
        const float s1 = madd(w, m[r][3], p1);
        out[r] = s0 + s1;
    }
}

// one skin matrix row applied to a position (x, y, z, 1), as _loop1's instructions do:
//   ps_mul f10 = (m0*x, m1*y); ps_madd f10 = (m2*z + ., m3*1 + .); ps_sum0: f10.0 + f10.1
inline float skin_pos_row(const float* row, float x, float y, float z) {
    const float p0 = row[0] * x;
    const float p1 = row[1] * y;
    return madd(row[2], z, p0) + madd(row[3], 1.0f, p1);
}
// one row applied to a normal, as _loop1i does: ps_mul, then ps_sum0 (m0*nx + m1*ny), then
// ps_madd (m2*nz + that); the translation lands in ps1 and is dropped
inline float skin_nrm_row(const float* row, float x, float y, float z) {
    const float p0 = row[0] * x;   // separate statements: never contracted into an FMA
    const float p1 = row[1] * y;
    const float s = p0 + p1;
    return madd(row[2], z, s);
}

struct Vtx3 {
    float x, y, z;
};
// psq_l f0, 0(p), 0, I + psq_l f1, 4(p), 1, I: an S16Vec (or any 3-element quantized vector)
inline Vtx3 ld_vec3(const unsigned char* p, int i) {
    PS xy = psq_l(p, 0, i);
    Vtx3 v = {xy.ps0, xy.ps1, psq_l1(p + 4, i)};
    return v;
}
// psq_st at +0, +2, +4 with W=1 (the asm's three stores)
inline void st_vec3(unsigned char* p, float x, float y, float z, int i) {
    psq_st1(p + 0, x, i);
    psq_st1(p + 2, y, i);
    psq_st1(p + 4, z, i);
}

// CChara::CMesh::skin. GQR5 = positions, GQR6 = normals, GQR7 = weights (CModel::CalcSkin).
// skins: the CSkin array (stride 0x64, its Mtx m_matrix at +0, host floats); the three streams
// and the four S16Vec arrays big-endian. Streams (16-bit words, sizes in bytes):
//   one:   skin, vertex, n, n x normal                          (6 + 2n bytes per group)
//   two:   skinA, skinB, wA, wB, vertex, n, n x normal          (12 + 2n)
//   three: skin, w, vertex, n, n x normal; adds to the output   (8 + 2n)
// The loops are do-whiles, as the asm's (a group's n is >= 1 in the data). One deviation: the asm
// sets up its base registers only in the 1-weight path (a mesh with 2- or 3-weight streams and no
// 1-weight one would read through r4 = 0 on the GameCube); here they are always set up.
inline void skin(int oneSize, int twoSize, int threeSize, const unsigned char* skins, const unsigned char* one,
                 const unsigned char* two, const unsigned char* three, const unsigned char* srcPos,
                 unsigned char* dstPos, const unsigned char* srcNrm, unsigned char* dstNrm) {
    const unsigned SKIN = 0x64, V = 6;
    if (oneSize != 0) {
        int left = oneSize;
        const unsigned char* s = one;
        do {
            const float* m = reinterpret_cast<const float*>(skins + rd_be16(s + 0) * SKIN);
            const unsigned vtx = rd_be16(s + 2);
            const Vtx3 p = ld_vec3(srcPos + vtx * V, 5);
            st_vec3(dstPos + vtx * V, skin_pos_row(m, p.x, p.y, p.z), skin_pos_row(m + 4, p.x, p.y, p.z),
                    skin_pos_row(m + 8, p.x, p.y, p.z), 5);
            unsigned n = rd_be16(s + 4);
            do {
                const unsigned ni = rd_be16(s + 6);
                const Vtx3 q = ld_vec3(srcNrm + ni * V, 6);
                st_vec3(dstNrm + ni * V, skin_nrm_row(m, q.x, q.y, q.z), skin_nrm_row(m + 4, q.x, q.y, q.z),
                        skin_nrm_row(m + 8, q.x, q.y, q.z), 6);
                n--;
                s += 2;
                left -= 2;
            } while (n != 0);
            left -= 6;
            s += 6;
        } while (left != 0);
    }
    if (twoSize != 0) {
        int left = twoSize;
        const unsigned char* s = two;
        do {
            const float* a = reinterpret_cast<const float*>(skins + rd_be16(s + 0) * SKIN);
            const float* b = reinterpret_cast<const float*>(skins + rd_be16(s + 2) * SKIN);
            const float wa = psq_l1(s + 4, 7);
            const float wb = psq_l1(s + 6, 7);
            const unsigned vtx = rd_be16(s + 8);
            const Vtx3 p = ld_vec3(srcPos + vtx * V, 5);
            float o[3];
            for (int r = 0; r < 3; r++) {
                const float pa = skin_pos_row(a + 4 * r, p.x, p.y, p.z) * wa;   // ps_mul f10, f10, f13
                o[r] = madd(skin_pos_row(b + 4 * r, p.x, p.y, p.z), wb, pa);    // ps_madd f10, f21, f14, f10
            }
            st_vec3(dstPos + vtx * V, o[0], o[1], o[2], 5);
            unsigned n = rd_be16(s + 0xA);
            do {
                const unsigned ni = rd_be16(s + 0xC);
                const Vtx3 q = ld_vec3(srcNrm + ni * V, 6);
                for (int r = 0; r < 3; r++) {
                    const float na = skin_nrm_row(a + 4 * r, q.x, q.y, q.z) * wa;
                    o[r] = madd(skin_nrm_row(b + 4 * r, q.x, q.y, q.z), wb, na);
                }
                st_vec3(dstNrm + ni * V, o[0], o[1], o[2], 6);
                n--;
                s += 2;
                left -= 2;
            } while (n != 0);
            left -= 0xC;
            s += 0xC;
        } while (left != 0);
    }
    if (threeSize != 0) {
        int left = threeSize;
        const unsigned char* s = three;
        do {
            const float* m = reinterpret_cast<const float*>(skins + rd_be16(s + 0) * SKIN);
            const float w = psq_l1(s + 2, 7);
            const unsigned vtx = rd_be16(s + 4);
            const Vtx3 p = ld_vec3(srcPos + vtx * V, 5);
            const Vtx3 old = {psq_l1(dstPos + vtx * V + 0, 5), psq_l1(dstPos + vtx * V + 2, 5),
                              psq_l1(dstPos + vtx * V + 4, 5)};
            st_vec3(dstPos + vtx * V, madd(skin_pos_row(m, p.x, p.y, p.z), w, old.x),
                    madd(skin_pos_row(m + 4, p.x, p.y, p.z), w, old.y), madd(skin_pos_row(m + 8, p.x, p.y, p.z), w, old.z),
                    5);
            unsigned n = rd_be16(s + 6);
            do {
                const unsigned ni = rd_be16(s + 8);
                const Vtx3 q = ld_vec3(srcNrm + ni * V, 6);
                const Vtx3 oq = {psq_l1(dstNrm + ni * V + 0, 6), psq_l1(dstNrm + ni * V + 2, 6),
                                 psq_l1(dstNrm + ni * V + 4, 6)};
                st_vec3(dstNrm + ni * V, madd(skin_nrm_row(m, q.x, q.y, q.z), w, oq.x),
                        madd(skin_nrm_row(m + 4, q.x, q.y, q.z), w, oq.y),
                        madd(skin_nrm_row(m + 8, q.x, q.y, q.z), w, oq.z), 6);
                n--;
                s += 2;
                left -= 2;
            } while (n != 0);
            left -= 8;
            s += 8;
        } while (left != 0);
    }
}

// chara_anim.cpp i2f_N: psq_l f1, 0(in), 1, N; stfs f1, 0(out)
inline float i2f(const void* in, int gqr) { return psq_l1(in, gqr); }
// i2f2_N: a = in[0], b = in[1] (dequantized); fsubs d = b - a; fmadds out = d * t + a
inline float i2f2(const void* in, int gqr, float t) {
    const float a = psq_l1(in, gqr);
    const float b = psq_l1(static_cast<const unsigned char*>(in) + 2, gqr);
    const float d = b - a;
    return madd(d, t, a);
}

// chara_fur.cpp:669: (nx, ny) GQR6 and (px, py) GQR5 pairs, nz/pz singles; ps_madd n * L + p
// (L, a single, is in both ps slots); stored as floats
inline void fur_shell_pos(const void* pos, const void* nrm, float shellLength, float* out) {
    const PS n = psq_l(nrm, 0, 6);
    const PS p = psq_l(pos, 0, 5);
    const float nz = psq_l1(static_cast<const unsigned char*>(nrm) + 4, 6);
    const float pz = psq_l1(static_cast<const unsigned char*>(pos) + 4, 5);
    out[0] = madd(n.ps0, shellLength, p.ps0);
    out[1] = madd(n.ps1, shellLength, p.ps1);
    out[2] = madd(nz, shellLength, pz);
}

// chara_fur.cpp:878: the position (GQR5) and the UV pair (GQR7) as floats
inline void fur_pos_uv(const void* pos, const void* uv, float* posOut, float* uvOut) {
    const PS p = psq_l(pos, 0, 5);
    const PS st = psq_l(uv, 0, 7);
    const float pz = psq_l1(static_cast<const unsigned char*>(pos) + 4, 5);
    uvOut[0] = st.ps0;
    uvOut[1] = st.ps1;
    posOut[0] = p.ps0;
    posOut[1] = p.ps1;
    posOut[2] = pz;
}

}  // namespace gekko

#endif  // FFCC_PORT_GEKKO_KERNELS_H
