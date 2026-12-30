// port/online/relay_crypto.h: what a message on a Nostr relay needs (gamelist.h): SHA-256 and secp256k1 Schnorr
// signatures (BIP-340) for events (NIP-01), and encrypted messages between two keys (NIP-44 version 2: x-only ECDH,
// HKDF-SHA256, ChaCha20, HMAC-SHA256, base64).
//
// The curve is libsecp256k1's. The keys are made at random for one opening of the list and forgotten with it: they stand
// for no person and guard nothing afterwards.
#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <string>

namespace ffcc::relaycrypto {

using Key = std::array<uint8_t, 32>;   // a secret key, an x-only public key, a hash
using Sig = std::array<uint8_t, 64>;

bool random_bytes(void* out, size_t n);   // the system's generator; false: none (then nothing is sent)
Key sha256(const void* p, size_t n);
inline Key sha256(const std::string& s) { return sha256(s.data(), s.size()); }

std::string hex(const uint8_t* p, size_t n);
inline std::string hex(const Key& k) { return hex(k.data(), k.size()); }
bool unhex(const std::string& s, uint8_t* out, size_t n);   // exactly 2n lower-case digits

bool make_key(Key* secret, Key* pub);
bool public_key(const Key& secret, Key* pub);
bool sign(const Key& secret, const Key& msg, const Key& aux, Sig* sig);
bool verify(const Key& pub, const Key& msg, const Sig& sig);

bool conversation_key(const Key& secret, const Key& other_pub, Key* out);   // false: not a point of the curve
std::string encrypt(const Key& conversation, const std::string& text, const Key* nonce = nullptr);   // nonce: the test's
bool decrypt(const Key& conversation, const std::string& payload, std::string* text);

// the published test vectors; the first failure in *why
bool selftest(std::string* why);

}  // namespace ffcc::relaycrypto
