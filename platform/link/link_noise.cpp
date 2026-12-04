#include "link_noise.hpp"

#include "link_crypto.hpp"

#include "monocypher.h"

#include <cstring>
#include <vector>

namespace agent::link {
namespace {

// Noise rev 34, NNpsk0, X25519, XChaCha20-Poly1305 transport, SHA-256 for the
// handshake hash and HKDF's HMAC.
constexpr char kProtocolName[] = "Noise_NNpsk0_25519_XChaCha20Poly1305_SHA256";
constexpr std::size_t kHashLen = 32;

void wipe(void* p, std::size_t n) {
    if (p != nullptr && n != 0) {
        crypto_wipe(p, n);
    }
}

// HASH(h || data): SHA-256, as the link already has it.
void hash_append(std::uint8_t out[32], const std::uint8_t* hash, std::size_t hash_len,
                 const void* data, std::size_t size) {
    std::string input;
    input.reserve(hash_len + size);
    input.append(reinterpret_cast<const char*>(hash), hash_len);
    input.append(static_cast<const char*>(data), size);
    const Digest d = sha256(input.data(), input.size());
    std::memcpy(out, d.data(), 32);
}

// HKDF (RFC 5869) over HMAC-SHA-256: ck stays the salt, up to three outputs.
void hkdf(const std::uint8_t* chaining_key, const std::uint8_t* ikm, std::size_t ikm_size,
          std::uint8_t* out1, std::uint8_t* out2, std::uint8_t* out3) {
    const std::string salt(reinterpret_cast<const char*>(chaining_key), 32);
    const std::string ikm_s =
        ikm != nullptr ? std::string(reinterpret_cast<const char*>(ikm), ikm_size) : std::string();
    const Digest prk_d = hmac_sha256(salt, ikm_s);
    const std::string prk(reinterpret_cast<const char*>(prk_d.data()), 32);

    const Digest t1_d = hmac_sha256(prk, std::string(1, '\x01'));
    const std::string t1(reinterpret_cast<const char*>(t1_d.data()), 32);
    if (out1 != nullptr) std::memcpy(out1, t1.data(), 32);

    if (out2 != nullptr || out3 != nullptr) {
        const Digest t2_d = hmac_sha256(prk, t1 + '\x02');
        const std::string t2(reinterpret_cast<const char*>(t2_d.data()), 32);
        if (out2 != nullptr) std::memcpy(out2, t2.data(), 32);
        if (out3 != nullptr) {
            const Digest t3_d = hmac_sha256(prk, t2 + '\x03');
            std::memcpy(out3, t3_d.data(), 32);
        }
    }
}

// Handshake AEAD tokens use nonce 0.
const std::uint8_t* zero_nonce() {
    static const std::uint8_t zero[24] = {};
    return zero;
}

void aead_seal(const std::uint8_t key[32], const std::uint8_t nonce[24], const std::uint8_t* ad,
               std::size_t ad_size, const std::uint8_t* plain, std::size_t plain_size,
               std::uint8_t* cipher, std::uint8_t tag[16]) {
    crypto_aead_lock(cipher, tag, key, nonce, ad, ad_size, plain, plain_size);
}

bool aead_open(const std::uint8_t key[32], const std::uint8_t nonce[24], const std::uint8_t* ad,
               std::size_t ad_size, const std::uint8_t* cipher, std::size_t cipher_size,
               const std::uint8_t tag[16], std::uint8_t* plain) {
    return crypto_aead_unlock(plain, tag, key, nonce, ad, ad_size, cipher, cipher_size) == 0;
}

void dh(std::uint8_t out[32], const std::uint8_t secret[32], const std::uint8_t pub[32]) {
    crypto_x25519(out, secret, pub);
}

void make_public(std::uint8_t out[32], const std::uint8_t secret[32]) {
    crypto_x25519_public_key(out, secret);
}

// Transport nonce: 16 zero bytes then the 64-bit sequence, little-endian.
void frame_nonce(std::uint8_t nonce[24], std::uint64_t sequence) {
    std::memset(nonce, 0, 16);
    for (int i = 0; i < 8; ++i) {
        nonce[16 + i] = static_cast<std::uint8_t>(sequence >> (8 * i));
    }
}

}  // namespace

void noise_hkdf_sha256(std::uint8_t* out1, std::uint8_t* out2, std::uint8_t* out3,
                       const std::uint8_t* chaining_key, const std::uint8_t* ikm,
                       std::size_t ikm_size) {
    hkdf(chaining_key, ikm, ikm_size, out1, out2, out3);
}

bool noise_psk_from_pairing_secret(const std::string& secret_hex, NoiseKey& out) {
    if (secret_hex.empty()) {
        return false;
    }
    // Domain separated: psk = HKDF(salt = "wanyi/noise-psk", ikm = secret).
    static const char kSalt[] = "wanyi/noise-psk";
    std::uint8_t digest[32];
    hkdf(reinterpret_cast<const std::uint8_t*>(kSalt),
         reinterpret_cast<const std::uint8_t*>(secret_hex.data()), secret_hex.size(), digest,
         nullptr, nullptr);
    std::memcpy(out.bytes, digest, 32);
    wipe(digest, sizeof(digest));
    return true;
}

bool NoiseSession::begin(Role role, const NoiseKey& psk) {
    reset();
    role_ = role;

    // h = protocol name padded with zeros (Noise §5.2); ck = h.
    std::uint8_t h[kHashLen] = {};
    std::size_t name_len = sizeof(kProtocolName) - 1;
    if (name_len > kHashLen) name_len = kHashLen;
    std::memcpy(h, kProtocolName, name_len);
    std::memcpy(handshake_hash_, h, kHashLen);
    std::memcpy(chaining_key_, h, kHashLen);

    // NN has no pre-messages; psk0 mixes the psk before the first token.
    mix_psk(psk);

    step_ = role_ == Role::initiator ? Step::expect_write : Step::expect_read;
    return true;
}

bool NoiseSession::mix_hash(const std::uint8_t* data, std::size_t size) {
    std::uint8_t next[32];
    hash_append(next, handshake_hash_, kHashLen, data, size);
    std::memcpy(handshake_hash_, next, 32);
    wipe(next, sizeof(next));
    return true;
}

void NoiseSession::mix_key(const std::uint8_t* ikm, std::size_t ikm_size) {
    std::uint8_t ck[32], k[32];
    hkdf(chaining_key_, ikm, ikm_size, ck, k, nullptr);
    std::memcpy(chaining_key_, ck, 32);
    std::memcpy(handshake_key_, k, 32);
    wipe(ck, sizeof(ck));
    wipe(k, sizeof(k));
}

void NoiseSession::mix_psk(const NoiseKey& psk) {
    // mixKeyAndHash(psk): ck, temp_h, temp_k = HKDF(ck, psk); h = HASH(h ||
    // temp_h); k = temp_k.
    std::uint8_t ck[32], th[32], tk[32];
    hkdf(chaining_key_, psk.bytes, kNoiseKeyBytes, ck, th, tk);
    std::memcpy(chaining_key_, ck, 32);
    mix_hash(th, 32);
    std::memcpy(handshake_key_, tk, 32);
    wipe(ck, sizeof(ck));
    wipe(th, sizeof(th));
    wipe(tk, sizeof(tk));
}

bool NoiseSession::write(std::string& out) {
    out.clear();
    if (step_ != Step::expect_write) {
        step_ = Step::failed;
        return false;
    }
    const bool ok = role_ == Role::initiator ? write_message0(out) : write_message1(out);
    if (!ok) step_ = Step::failed;
    return ok;
}

bool NoiseSession::read(const std::string& in) {
    if (step_ != Step::expect_read) {
        step_ = Step::failed;
        return false;
    }
    const bool ok = role_ == Role::initiator ? read_message1(in) : read_message0(in);
    if (!ok) step_ = Step::failed;
    return ok;
}

// message 0 (initiator): e, es, empty payload (psk0 already mixed).
bool NoiseSession::write_message0(std::string& out) {
    std::string msg;
    random_bytes(ephemeral_secret_, 32);
    make_public(ephemeral_public_, ephemeral_secret_);
    msg.append(reinterpret_cast<const char*>(ephemeral_public_), 32);
    if (!mix_hash(ephemeral_public_, 32)) return false;

    // NN message 0 is "e" only (no static, no es). The empty payload is
    // encrypted under the handshake key psk0 set up.
    std::uint8_t tag[16];
    aead_seal(handshake_key_, zero_nonce(), handshake_hash_, kHashLen, nullptr, 0, nullptr, tag);
    msg.append(reinterpret_cast<const char*>(tag), 16);
    if (!mix_hash(tag, 16)) return false;

    out = std::move(msg);
    step_ = Step::expect_read;
    return true;
}

// message 0 (responder): read e, empty payload.
bool NoiseSession::read_message0(const std::string& in) {
    if (in.size() != 32 + 16) {
        return false;
    }
    const auto* p = reinterpret_cast<const std::uint8_t*>(in.data());
    std::memcpy(peer_ephemeral_, p, 32);
    if (!mix_hash(peer_ephemeral_, 32)) return false;
    {
        std::uint8_t tag[16];
        std::memcpy(tag, p + 32, 16);
        if (!aead_open(handshake_key_, zero_nonce(), handshake_hash_, kHashLen, nullptr, 0, tag,
                       nullptr)) {
            return false;
        }
        if (!mix_hash(tag, 16)) return false;
    }
    step_ = Step::expect_write;  // responder writes message 1
    return true;
}

// message 1 (responder): e, ee, empty payload.
bool NoiseSession::write_message1(std::string& out) {
    std::string msg;
    random_bytes(ephemeral_secret_, 32);
    make_public(ephemeral_public_, ephemeral_secret_);
    msg.append(reinterpret_cast<const char*>(ephemeral_public_), 32);
    if (!mix_hash(ephemeral_public_, 32)) return false;

    // ee: DH(responder ephemeral, initiator ephemeral)
    {
        std::uint8_t shared[32];
        dh(shared, ephemeral_secret_, peer_ephemeral_);
        mix_key(shared, 32);
        wipe(shared, sizeof(shared));
    }
    std::uint8_t tag[16];
    aead_seal(handshake_key_, zero_nonce(), handshake_hash_, kHashLen, nullptr, 0, nullptr, tag);
    msg.append(reinterpret_cast<const char*>(tag), 16);
    if (!mix_hash(tag, 16)) return false;

    out = std::move(msg);
    split();
    return true;
}

// message 1 (initiator): read e, ee, empty payload.
bool NoiseSession::read_message1(const std::string& in) {
    if (in.size() != 32 + 16) {
        return false;
    }
    const auto* p = reinterpret_cast<const std::uint8_t*>(in.data());
    std::memcpy(peer_ephemeral_, p, 32);
    if (!mix_hash(peer_ephemeral_, 32)) return false;
    {
        std::uint8_t shared[32];
        dh(shared, ephemeral_secret_, peer_ephemeral_);
        mix_key(shared, 32);
        wipe(shared, sizeof(shared));
    }
    {
        std::uint8_t tag[16];
        std::memcpy(tag, p + 32, 16);
        if (!aead_open(handshake_key_, zero_nonce(), handshake_hash_, kHashLen, nullptr, 0, tag,
                       nullptr)) {
            return false;
        }
        if (!mix_hash(tag, 16)) return false;
    }
    split();
    return true;
}

void NoiseSession::split() {
    std::uint8_t k1[32], k2[32];
    hkdf(chaining_key_, nullptr, 0, k1, k2, nullptr);
    if (role_ == Role::initiator) {
        std::memcpy(send_.key, k1, 32);
        std::memcpy(recv_.key, k2, 32);
    } else {
        std::memcpy(send_.key, k2, 32);
        std::memcpy(recv_.key, k1, 32);
    }
    send_.sequence = 0;
    recv_.sequence = 0;
    send_.ready = true;
    recv_.ready = true;
    step_ = Step::done;
    wipe(k1, sizeof(k1));
    wipe(k2, sizeof(k2));
    crypto_wipe(ephemeral_secret_, 32);
}

bool NoiseSession::seal(const std::string& plaintext, const std::string& ad, std::string& out) {
    out.clear();
    if (!send_.ready || plaintext.size() > kNoiseMaxPlaintext) {
        return false;
    }
    const std::size_t size = plaintext.size();
    out.resize(size + kNoiseTagBytes);
    auto* p = reinterpret_cast<std::uint8_t*>(&out[0]);
    std::uint8_t nonce[24];
    frame_nonce(nonce, send_.sequence);
    aead_seal(send_.key, nonce, reinterpret_cast<const std::uint8_t*>(ad.data()), ad.size(),
              reinterpret_cast<const std::uint8_t*>(plaintext.data()), size, p, p + size);
    ++send_.sequence;
    return true;
}

bool NoiseSession::open(const std::string& frame, std::size_t plaintext_size, const std::string& ad,
                        std::string& plaintext) {
    plaintext.clear();
    if (!recv_.ready || plaintext_size > kNoiseMaxPlaintext ||
        frame.size() != plaintext_size + kNoiseTagBytes) {
        crypto_wipe(recv_.key, 32);
        recv_.ready = false;
        return false;
    }
    const auto* p = reinterpret_cast<const std::uint8_t*>(frame.data());
    plaintext.resize(plaintext_size);
    std::uint8_t nonce[24];
    frame_nonce(nonce, recv_.sequence);
    if (!aead_open(recv_.key, nonce, reinterpret_cast<const std::uint8_t*>(ad.data()), ad.size(), p,
                   plaintext_size, p + plaintext_size,
                   reinterpret_cast<std::uint8_t*>(plaintext.empty() ? nullptr : &plaintext[0]))) {
        crypto_wipe(recv_.key, 32);
        recv_.ready = false;  // a forgery ends the connection
        plaintext.clear();
        return false;
    }
    ++recv_.sequence;
    return true;
}

void NoiseSession::reset() {
    wipe(chaining_key_, sizeof(chaining_key_));
    wipe(handshake_hash_, sizeof(handshake_hash_));
    wipe(handshake_key_, sizeof(handshake_key_));
    wipe(ephemeral_secret_, sizeof(ephemeral_secret_));
    wipe(ephemeral_public_, sizeof(ephemeral_public_));
    wipe(peer_ephemeral_, sizeof(peer_ephemeral_));
    wipe(&send_, sizeof(send_));
    wipe(&recv_, sizeof(recv_));
    role_ = Role::initiator;
    step_ = Step::expect_write;
}

}  // namespace agent::link
