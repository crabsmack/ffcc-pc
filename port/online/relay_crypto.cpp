// port/online/relay_crypto.cpp (see relay_crypto.h): keys, signatures and the shared secret are libsecp256k1's
// (config/pins.toml [secp256k1]); the hash, the cipher and NIP-44's message format from the published descriptions of
// FIPS 180-4, RFC 2104, RFC 5869, RFC 8439 and NIP-44.
#include "relay_crypto.h"

#include <secp256k1.h>
#include <secp256k1_ecdh.h>
#include <secp256k1_extrakeys.h>
#include <secp256k1_schnorrsig.h>

#include <cstring>
#include <vector>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <bcrypt.h>
#else
#include <sys/random.h>
#endif

namespace ffcc::relaycrypto {
namespace {

// ---- SHA-256 ------------------------------------------------------------------------------------------
struct Sha {
    uint32_t h[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
    uint8_t buf[64];
    size_t have = 0;
    uint64_t total = 0;

    static uint32_t ror(uint32_t v, int n) { return v >> n | v << (32 - n); }
    void block(const uint8_t* p) {
        static const uint32_t k[64] = {
            0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5, 0xd807aa98, 0x12835b01, 0x243185be,
            0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa,
            0x5cb0a9dc, 0x76f988da, 0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967, 0x27b70a85,
            0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3,
            0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070, 0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f,
            0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};
        uint32_t w[64];
        for (int i = 0; i < 16; ++i) w[i] = uint32_t(p[i * 4]) << 24 | uint32_t(p[i * 4 + 1]) << 16 | uint32_t(p[i * 4 + 2]) << 8 | p[i * 4 + 3];
        for (int i = 16; i < 64; ++i) {
            const uint32_t a = w[i - 15], b = w[i - 2];
            w[i] = w[i - 16] + (ror(a, 7) ^ ror(a, 18) ^ a >> 3) + w[i - 7] + (ror(b, 17) ^ ror(b, 19) ^ b >> 10);
        }
        uint32_t s[8];
        std::memcpy(s, h, sizeof s);
        for (int i = 0; i < 64; ++i) {
            const uint32_t t1 = s[7] + (ror(s[4], 6) ^ ror(s[4], 11) ^ ror(s[4], 25)) + ((s[4] & s[5]) ^ (~s[4] & s[6])) + k[i] + w[i];
            const uint32_t t2 = (ror(s[0], 2) ^ ror(s[0], 13) ^ ror(s[0], 22)) + ((s[0] & s[1]) ^ (s[0] & s[2]) ^ (s[1] & s[2]));
            for (int j = 7; j > 0; --j) s[j] = s[j - 1];
            s[4] += t1;
            s[0] = t1 + t2;
        }
        for (int i = 0; i < 8; ++i) h[i] += s[i];
    }
    Sha& add(const void* data, size_t n) {
        const uint8_t* p = static_cast<const uint8_t*>(data);
        total += n;
        while (n) {
            const size_t take = n < 64 - have ? n : 64 - have;
            std::memcpy(buf + have, p, take);
            have += take, p += take, n -= take;
            if (have == 64) block(buf), have = 0;
        }
        return *this;
    }
    Key done() {
        const uint64_t bits = total * 8;
        const uint8_t one = 0x80, zero = 0;
        add(&one, 1);
        while (have != 56) add(&zero, 1);
        uint8_t len[8];
        for (int i = 0; i < 8; ++i) len[i] = uint8_t(bits >> (56 - 8 * i));
        add(len, 8);
        Key out;
        for (int i = 0; i < 32; ++i) out[i] = uint8_t(h[i / 4] >> (24 - 8 * (i % 4)));
        return out;
    }
};

Key hmac(const uint8_t* key, size_t kn, const void* a, size_t an, const void* b = nullptr, size_t bn = 0) {
    uint8_t k[64] = {}, i[64], o[64];
    if (kn > 64) {
        const Key h = sha256(key, kn);
        std::memcpy(k, h.data(), 32);
    } else {
        std::memcpy(k, key, kn);
    }
    for (int n = 0; n < 64; ++n) i[n] = k[n] ^ 0x36, o[n] = k[n] ^ 0x5c;
    const Key in = Sha().add(i, 64).add(a, an).add(b, bn).done();
    return Sha().add(o, 64).add(in.data(), 32).done();
}

// ---- libsecp256k1 -----------------------------------------------------------------------------------------
const secp256k1_context* curve() {   // made once, blinded with random numbers; then only read, from any thread
    static const secp256k1_context* const c = [] {
        secp256k1_context* x = secp256k1_context_create(SECP256K1_CONTEXT_NONE);
        Key seed;
        if (random_bytes(seed.data(), 32)) (void)!secp256k1_context_randomize(x, seed.data());
        return x;
    }();
    return c;
}
int only_x(unsigned char* out, const unsigned char* x, const unsigned char*, void*) {   // NIP-44: the shared x, not hashed
    std::memcpy(out, x, 32);
    return 1;
}

// ---- ChaCha20 (RFC 8439, the counter from 0) ---------------------------------------------------------------
void chacha20(const uint8_t key[32], const uint8_t nonce[12], uint8_t* data, size_t n) {
    auto rd = [](const uint8_t* p) { return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24; };
    uint32_t s[16] = {0x61707865, 0x3320646e, 0x79622d32, 0x6b206574};
    for (int i = 0; i < 8; ++i) s[4 + i] = rd(key + 4 * i);
    for (int i = 0; i < 3; ++i) s[13 + i] = rd(nonce + 4 * i);
    for (size_t at = 0; at < n; at += 64, ++s[12]) {
        uint32_t x[16];
        std::memcpy(x, s, sizeof x);
        auto q = [&](int a, int b, int c, int d) {
            auto rol = [](uint32_t v, int k) { return v << k | v >> (32 - k); };
            x[a] += x[b], x[d] = rol(x[d] ^ x[a], 16), x[c] += x[d], x[b] = rol(x[b] ^ x[c], 12);
            x[a] += x[b], x[d] = rol(x[d] ^ x[a], 8), x[c] += x[d], x[b] = rol(x[b] ^ x[c], 7);
        };
        for (int i = 0; i < 10; ++i)
            q(0, 4, 8, 12), q(1, 5, 9, 13), q(2, 6, 10, 14), q(3, 7, 11, 15), q(0, 5, 10, 15), q(1, 6, 11, 12), q(2, 7, 8, 13), q(3, 4, 9, 14);
        for (size_t i = 0; i < 64 && at + i < n; ++i) data[at + i] ^= uint8_t((x[i / 4] + s[i / 4]) >> (8 * (i % 4)));
    }
}

// ---- base64, padded ------------------------------------------------------------------------------------------
const char kB64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
std::string base64(const std::vector<uint8_t>& b) {
    std::string o;
    for (size_t i = 0; i < b.size(); i += 3) {
        const uint32_t v = uint32_t(b[i]) << 16 | (i + 1 < b.size() ? uint32_t(b[i + 1]) << 8 : 0) | (i + 2 < b.size() ? b[i + 2] : 0);
        o += kB64[v >> 18], o += kB64[v >> 12 & 63];
        o += i + 1 < b.size() ? kB64[v >> 6 & 63] : '=';
        o += i + 2 < b.size() ? kB64[v & 63] : '=';
    }
    return o;
}
bool unbase64(const std::string& s, std::vector<uint8_t>* out) {
    if (s.size() % 4) return false;
    out->clear();
    for (size_t i = 0; i < s.size(); i += 4) {
        uint32_t v = 0;
        int pad = 0;
        for (int j = 0; j < 4; ++j) {
            const char c = s[i + j];
            if (c == '=' && i + 4 == s.size() && j >= 2) {
                ++pad, v <<= 6;
                continue;
            }
            const char* at = c ? std::strchr(kB64, c) : nullptr;
            if (!at || pad) return false;
            v = v << 6 | uint32_t(at - kB64);
        }
        out->push_back(uint8_t(v >> 16));
        if (pad < 2) out->push_back(uint8_t(v >> 8));
        if (pad < 1) out->push_back(uint8_t(v));
    }
    return true;
}

// NIP-44's padding: the length in 2 bytes, the text, zeros up to a rounded size. Texts here are far below 64 KB
constexpr size_t kMaxText = 4096;
size_t padded(size_t n) {
    if (n <= 32) return 32;
    size_t next = 1;
    while (next < n) next <<= 1;
    const size_t chunk = next <= 256 ? 32 : next / 8;
    return chunk * ((n - 1) / chunk + 1);
}

struct MessageKeys {
    uint8_t b[96];   // chacha key 32, chacha nonce 12, hmac key 32
};
MessageKeys message_keys(const Key& conv, const uint8_t nonce[32]) {   // HKDF-Expand, 76 bytes
    MessageKeys m;
    Key t{};
    for (uint8_t i = 1; i <= 3; ++i) {
        uint8_t in[65];
        size_t n = 0;
        if (i > 1) std::memcpy(in, t.data(), 32), n = 32;
        std::memcpy(in + n, nonce, 32), n += 32;
        in[n++] = i;
        t = hmac(conv.data(), 32, in, n);
        std::memcpy(m.b + 32 * (i - 1), t.data(), 32);
    }
    return m;
}

}  // namespace

bool random_bytes(void* out, size_t n) {
#ifdef _WIN32
    return BCryptGenRandom(nullptr, static_cast<PUCHAR>(out), ULONG(n), BCRYPT_USE_SYSTEM_PREFERRED_RNG) == 0;
#else
    return getrandom(out, n, 0) == ssize_t(n);   // up to 256 bytes never comes back short
#endif
}

Key sha256(const void* p, size_t n) { return Sha().add(p, n).done(); }

std::string hex(const uint8_t* p, size_t n) {
    static const char d[] = "0123456789abcdef";
    std::string o;
    for (size_t i = 0; i < n; ++i) o += d[p[i] >> 4], o += d[p[i] & 15];
    return o;
}
bool unhex(const std::string& s, uint8_t* out, size_t n) {
    if (s.size() != 2 * n) return false;
    auto v = [](char c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1; };
    for (size_t i = 0; i < n; ++i) {
        const int a = v(s[2 * i]), b = v(s[2 * i + 1]);
        if (a < 0 || b < 0) return false;
        out[i] = uint8_t(a << 4 | b);
    }
    return true;
}

bool public_key(const Key& secret, Key* pub) {
    secp256k1_keypair pair;
    secp256k1_xonly_pubkey x;
    return secp256k1_keypair_create(curve(), &pair, secret.data()) && secp256k1_keypair_xonly_pub(curve(), &x, nullptr, &pair) &&
           secp256k1_xonly_pubkey_serialize(curve(), pub->data(), &x);
}
bool make_key(Key* secret, Key* pub) {
    for (int i = 0; i < 8; ++i)
        if (random_bytes(secret->data(), 32) && public_key(*secret, pub)) return true;
    return false;
}

bool sign(const Key& secret, const Key& msg, const Key& aux, Sig* sig) {
    secp256k1_keypair pair;
    return secp256k1_keypair_create(curve(), &pair, secret.data()) &&
           secp256k1_schnorrsig_sign32(curve(), sig->data(), msg.data(), &pair, aux.data());
}

bool verify(const Key& pub, const Key& msg, const Sig& sig) {
    secp256k1_xonly_pubkey x;
    return secp256k1_xonly_pubkey_parse(curve(), &x, pub.data()) && secp256k1_schnorrsig_verify(curve(), sig.data(), msg.data(), 32, &x);
}

bool conversation_key(const Key& secret, const Key& other, Key* out) {
    uint8_t full[33] = {2};   // an x-only key stands for the point with the even y
    std::memcpy(full + 1, other.data(), 32);
    secp256k1_pubkey point;
    Key shared;
    if (!secp256k1_ec_pubkey_parse(curve(), &point, full, 33) ||
        !secp256k1_ecdh(curve(), shared.data(), &point, secret.data(), only_x, nullptr))
        return false;
    *out = hmac(reinterpret_cast<const uint8_t*>("nip44-v2"), 8, shared.data(), 32);   // HKDF-Extract
    return true;
}

std::string encrypt(const Key& conv, const std::string& text, const Key* given) {
    Key nonce;
    if (text.empty() || text.size() > kMaxText) return "";
    if (given) nonce = *given;
    else if (!random_bytes(nonce.data(), 32)) return "";
    std::vector<uint8_t> body(2 + padded(text.size()), 0);
    body[0] = uint8_t(text.size() >> 8), body[1] = uint8_t(text.size());
    std::memcpy(body.data() + 2, text.data(), text.size());
    const MessageKeys m = message_keys(conv, nonce.data());
    chacha20(m.b, m.b + 32, body.data(), body.size());
    const Key mac = hmac(m.b + 44, 32, nonce.data(), 32, body.data(), body.size());
    std::vector<uint8_t> all{2};
    all.insert(all.end(), nonce.begin(), nonce.end());
    all.insert(all.end(), body.begin(), body.end());
    all.insert(all.end(), mac.begin(), mac.end());
    return base64(all);
}

bool decrypt(const Key& conv, const std::string& payload, std::string* text) {
    std::vector<uint8_t> b;
    if (payload.size() < 132 || payload.size() > 4 * kMaxText || !unbase64(payload, &b) || b.size() < 99 || b[0] != 2) return false;
    const uint8_t *nonce = b.data() + 1, *body = b.data() + 33;
    const size_t n = b.size() - 65;
    const MessageKeys m = message_keys(conv, nonce);
    const Key mac = hmac(m.b + 44, 32, nonce, 32, body, n);
    uint8_t differ = 0;
    for (int i = 0; i < 32; ++i) differ |= mac[i] ^ b[b.size() - 32 + i];
    if (differ) return false;
    std::vector<uint8_t> plain(body, body + n);
    chacha20(m.b, m.b + 32, plain.data(), n);
    const size_t len = size_t(plain[0]) << 8 | plain[1];
    if (!len || n < 2 + len || n != 2 + padded(len)) return false;
    text->assign(reinterpret_cast<const char*>(plain.data()) + 2, len);
    return true;
}

bool selftest(std::string* why) {
    auto fail = [&](const char* w) {
        *why = w;
        return false;
    };
    auto key = [](const char* h) {
        Key k{};
        unhex(h, k.data(), 32);
        return k;
    };
    if (hex(sha256("abc", 3)) != "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad") return fail("sha256");
    // BIP-340's test vector 0
    Key sec = key("0000000000000000000000000000000000000000000000000000000000000003"), pub, msg{}, aux{};
    Sig sig;
    if (!public_key(sec, &pub) || hex(pub) != "f9308a019258c31049344f85f89d5229b531c845836f99b08601f113bce036f9") return fail("public key");
    if (!sign(sec, msg, aux, &sig) ||
        hex(sig.data(), 64) != "e907831f80848d1069a5371b402410364bdf1c5f8307b0084c55f1ce2dca8215"
                               "25f66a4a85ea8b71e482a74f382d2ce5ebeee8fdb2172f477df4900d310536c0")
        return fail("signature");
    // every one of these must fail: a bit changed in the signature, the message or the key; s and r out of range; a key off
    // the curve
    for (int bit = 0; bit < 512; bit += 7) {
        Sig bad = sig;
        bad[bit / 8] ^= uint8_t(1 << (bit % 8));
        if (verify(pub, msg, bad)) return fail("a changed signature passed");
    }
    Key m2 = msg, p2 = pub;
    m2[31] ^= 1, p2[31] ^= 1;
    if (verify(pub, m2, sig) || verify(p2, msg, sig)) return fail("another message or key passed");
    Sig big = sig;
    const Key n = key("fffffffffffffffffffffffffffffffebaaedce6af48a03bbfd25e8cd0364141"),
              p = key("fffffffffffffffffffffffffffffffffffffffffffffffffffffffefffffc2f");   // the curve's order, its field
    std::memcpy(big.data() + 32, n.data(), 32);
    if (verify(pub, msg, big)) return fail("s = n passed");
    big = sig;
    std::memcpy(big.data(), p.data(), 32);
    if (verify(pub, msg, big)) return fail("r = p passed");
    if (verify(p, msg, sig) || verify(key("eefdea4cdb677750a420fee807eacf21eb9898ae79b9768766e4faa04a2d4a34"), msg, sig))
        return fail("a key off the curve passed");
    // NIP-44's own example
    Key conv, conv2, one = key("0000000000000000000000000000000000000000000000000000000000000001"),
                     two = key("0000000000000000000000000000000000000000000000000000000000000002"), pub1, pub2;
    if (!public_key(one, &pub1) || !public_key(two, &pub2) || !conversation_key(one, pub2, &conv) || !conversation_key(two, pub1, &conv2) ||
        conv != conv2 || hex(conv) != "c41c775356fd92eadc63ff5a0dc1da211b268cbea22316767095b2871ea1412d")
        return fail("conversation key");
    const std::string want = "AgAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAABee0G5VSK0/9YypIObAtDKfYEAjD35uVkHyB0F4DwrcNaCXlCWZKaArsGrY6M9wnu"
                             "TMxWfp1RTN9Xga8no+kF5Vsb";
    std::string text;
    if (encrypt(conv, "a", &one) != want || !decrypt(conv, want, &text) || text != "a") return fail("encrypted message");
    for (size_t i = 0; i < want.size(); ++i) {   // every changed character refused
        std::string bad = want;
        bad[i] = bad[i] == 'A' ? 'B' : 'A';
        if (decrypt(conv, bad, &text)) return fail("a changed message passed");
    }
    // random keys both ways, every length class
    for (int i = 0; i < 40; ++i) {
        Key s1, q1, s2, q2, c1, c2;
        const std::string t(size_t(1 + i * 37), 'x');
        if (!make_key(&s1, &q1) || !make_key(&s2, &q2) || !conversation_key(s1, q2, &c1) || !conversation_key(s2, q1, &c2) || c1 != c2 ||
            !decrypt(c2, encrypt(c1, t), &text) || text != t || !sign(s1, sha256(t), q2, &sig) || !verify(q1, sha256(t), sig))
            return fail("a round trip");
    }
    return true;
}

}  // namespace ffcc::relaycrypto
