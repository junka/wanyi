#pragma once

// Frame encryption for the SoC <-> phone link: a Noise_NNpsk0 handshake and
// its transport ciphers (design: docs/soc-link.md §3-4).
//
// Why NNpsk0: the two ends share one symmetric pairing secret (created when the
// user enters the glasses' code, stored per peer in the pairing store), and
// neither device has a per-device long-term keypair. NNpsk0 is the Noise
// pattern that matches exactly that: both sides prove knowledge of the
// pre-shared key inside the handshake, and the ephemeral X25519 keys give
// forward secrecy, so a later leak of the pairing secret cannot decrypt
// recorded traffic. (A KK pattern would need two distinct statics; deriving
// both from the same secret would authenticate nothing extra.)
//
// Message flow (Noise rev 34, NNpsk0, no pre-messages):
//
//   message 0  (phone -> glasses): psk, e, {empty payload}
//   message 1  (glasses -> phone): e, ee, {empty payload}
//
// The handshake bytes travel inside the link's existing JSON handshake as a hex
// "noise" field: message 0 in the phone's "auth"/"pair" frame, message 1 in the
// glasses' "auth_ok"/"pair_ok" frame. The link's own hello/nonce/proof exchange
// is replaced by this; Noise supplies the nonces and the mutual authentication.
// The pairing code check stays in the link: it decides whether a peer may be
// paired at all, and only then is the derived psk used.
//
// After the handshake every application frame is ciphertext followed by a
// 16-byte tag, transported in the link's existing [length:u32][payload] TCP
// frame. The AEAD associated data is a short context string the link supplies,
// so a ciphertext sealed for one purpose cannot be accepted as another.
//
// Crypto: Monocypher (vendored, third_party/monocypher): X25519 for the key
// exchange and XChaCha20-Poly1305 for AEAD. The AEAD nonce is 24 bytes (16 zero
// bytes then the 64-bit sequence, little-endian), which is why the suite is
// named XChaCha20 rather than a stock Noise stack's ChaChaPoly (96-bit nonce).
// Both ends are this code, so it is a deliberate choice; switching to a
// 96-bit-nonce AEAD is the only change needed to interoperate with a standard
// Noise implementation.
//
// The handshake hash and key derivation use the link's existing SHA-256 and
// HMAC-SHA-256 (HKDF), so the link gains no new hash primitive. A stock Noise
// stack uses BLAKE2b or SHA-512; the suite name here says SHA-256 on purpose.

#include <cstddef>
#include <cstdint>
#include <string>

namespace agent::link {

constexpr std::size_t kNoiseKeyBytes = 32;
constexpr std::size_t kNoiseTagBytes = 16;
// Largest plaintext a transport frame may carry (matches kMaxFrameBytes).
constexpr std::size_t kNoiseMaxPlaintext = 256 * 1024;

struct NoiseKey {
    std::uint8_t bytes[kNoiseKeyBytes] = {};
};

// Derive the handshake psk from a pairing secret (the hex text the pairing
// store holds), domain separated. False on empty input.
bool noise_psk_from_pairing_secret(const std::string& secret_hex, NoiseKey& out);

// One end of the link's Noise session. Not thread-safe: the link's I/O thread
// is the only caller, which matches LinkEndpoint's ownership.
class NoiseSession {
public:
    enum class Role : std::uint8_t { initiator, responder };

    NoiseSession() = default;

    // Starts a handshake. The initiator sends message 0. psk is the pairing
    // secret. False when a role/psk is set twice (a caller bug).
    bool begin(Role role, const NoiseKey& psk);

    // Writes this role's handshake message: message 0 for the initiator,
    // message 1 for the responder (after read()). False out of order or on
    // failure (see failed()).
    bool write(std::string& out);
    // Reads the peer's handshake message: message 0 for the responder,
    // message 1 for the initiator. False on a bad length, a failed AEAD tag
    // (wrong pairing secret or tampering) or out of order.
    bool read(const std::string& in);

    // True once the handshake is complete and the transport ciphers are set.
    bool ready() const { return step_ == Step::done; }
    // For diagnostics: the handshake aborted.
    bool failed() const { return step_ == Step::failed; }
    // The final handshake hash (NoiseGetHandshakeHash): identical on both ends
    // after a completed handshake, unique per session. The link uses it to
    // bind a newly derived long-term secret to this exact pairing. Null before
    // the handshake completes.
    const std::uint8_t* handshake_hash() const {
        return step_ == Step::done ? handshake_hash_ : nullptr;
    }

    // Encrypts one application frame. `out` is ciphertext followed by the
    // 16-byte tag; the caller keeps the plaintext length separately (the
    // link's own 4-byte frame header) and passes it to open(). `ad` is the
    // associated data, authenticated but not encrypted (the caller uses the
    // frame's context, so a ciphertext cannot be replayed as another frame
    // type). False when not ready or the plaintext is too large.
    bool seal(const std::string& plaintext, const std::string& ad, std::string& out);
    // Decrypts one application frame of the given plaintext length. False on a
    // bad tag, wrong length or when not ready; on a bad tag the receive stream
    // is destroyed (a forgery ends the connection, it is never skipped).
    bool open(const std::string& frame, std::size_t plaintext_size, const std::string& ad,
              std::string& plaintext);

    // Drops all key material; the object can begin() again afterwards.
    void reset();

private:
    enum class Step : std::uint8_t {
        expect_write,  // initiator: write msg0; responder: write msg1
        expect_read,   // initiator: read msg1; responder: read msg0
        done,
        failed,
    };

    struct Cipher {
        std::uint8_t key[32] = {};
        std::uint64_t sequence = 0;
        bool ready = false;
    };

    bool mix_hash(const std::uint8_t* data, std::size_t size);
    void mix_key(const std::uint8_t* ikm, std::size_t ikm_size);
    void mix_psk(const NoiseKey& psk);
    void split();
    bool write_message0(std::string& out);
    bool write_message1(std::string& out);
    bool read_message0(const std::string& in);
    bool read_message1(const std::string& in);

    Role role_ = Role::initiator;
    Step step_ = Step::expect_write;

    std::uint8_t chaining_key_[32] = {};
    std::uint8_t handshake_hash_[32] = {};
    std::uint8_t handshake_key_[32] = {};
    std::uint8_t ephemeral_secret_[32] = {};
    std::uint8_t ephemeral_public_[32] = {};
    std::uint8_t peer_ephemeral_[32] = {};

    Cipher send_;
    Cipher recv_;
};

// HKDF over HMAC-SHA-256, exported for tests. Writes up to three 32-byte
// outputs (nullptr skips one); ikm may be null with ikm_size 0.
void noise_hkdf_sha256(std::uint8_t* out1, std::uint8_t* out2, std::uint8_t* out3,
                       const std::uint8_t* chaining_key, const std::uint8_t* ikm,
                       std::size_t ikm_size);

}  // namespace agent::link
