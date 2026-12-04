# Monocypher 4.0.2 (vendored)

Portable, audited crypto primitives used by the SoC <-> phone link's Noise
handshake (`platform/link/link_noise.{hpp,cpp}`): X25519 key exchange and
XChaCha20-Poly1305 AEAD.

- Upstream: <https://monocypher.org/> — release tarball
  <https://monocypher.org/download/monocypher-4.0.2.tar.gz>
- Licence: dual BSD-2-Clause OR CC0-1.0, see `LICENCE.md`
- Files are unmodified copies of `src/monocypher.{c,h}` from the release.
  SHA-256:
  - `monocypher.c` = `afe2b098c8569577a84488e0b98d276d1fba6506adea68bb9241a52111734c59`
  - `monocypher.h` = `f78bb31255cfb7beba66afd2137f5194c8a025cf40488b6cc1e295234d43f374`

Compiled as C++ (Monocypher supports C++98 and later) so it fits a
`LANGUAGES CXX` build without enabling C; see `CMakeLists.txt`. It compiles
cleanly under `-Wall -Wextra -Wpedantic -Werror` as vendored, so no warning
suppression is applied.

To update: replace both files from a new upstream release, refresh the hashes
above, and add the new RFC/documentation test vectors if the upstream
implementation changed.
