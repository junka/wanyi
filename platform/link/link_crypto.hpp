#pragma once

// SHA-256 and HMAC-SHA256 (FIPS 180-4, RFC 2104) for link pairing and
// authentication, plus a system random source. Self-contained (no external
// crypto library); the Noise handshake in link_noise.hpp builds on it and on
// the vendored Monocypher for X25519 and AEAD.

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>

namespace agent::link {

using Digest = std::array<std::uint8_t, 32>;

Digest sha256(const void* data, std::size_t size);
Digest hmac_sha256(const std::string& key, const std::string& message);
std::string to_hex(const std::uint8_t* data, std::size_t size);
inline std::string to_hex(const Digest& digest) { return to_hex(digest.data(), digest.size()); }
// Constant-time comparison of equal-length strings.
bool equal_secret(const std::string& a, const std::string& b);
// Cryptographically secure random bytes (arc4random / getrandom /
// /dev/urandom). False when the system source failed.
bool random_bytes(void* out, std::size_t size);
// n random bytes, hex encoded; empty on failure.
std::string random_hex(std::size_t n);

}  // namespace agent::link
