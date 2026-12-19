#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace Crypto
{
using Key = std::array<uint8_t, 32>;

constexpr size_t AEAD_NONCE_SIZE = 12;
constexpr size_t AEAD_TAG_SIZE = 16;
constexpr size_t AEAD_OVERHEAD = AEAD_NONCE_SIZE + AEAD_TAG_SIZE;

void Sha256(const uint8_t *data, size_t length, uint8_t out[32]);

// Derive a 256-bit key from an arbitrary passphrase / one-time password.
Key DeriveKey(const std::string &passphrase);

void HmacSha256(const Key &key, const uint8_t *data, size_t length, uint8_t out[32]);

// Fill buffer with cryptographically secure random bytes.
void RandomBytes(uint8_t *out, size_t length);

bool ConstantTimeEqual(const uint8_t *a, const uint8_t *b, size_t length);

// RFC 8439 ChaCha20-Poly1305 AEAD. Caller supplies a unique 12-byte nonce.
void AeadEncrypt(const Key &key, const uint8_t nonce[AEAD_NONCE_SIZE], const uint8_t *aad, size_t aadLength,
                 const uint8_t *plaintext, size_t length, uint8_t *ciphertext, uint8_t tag[AEAD_TAG_SIZE]);

// Returns false and leaves plaintext unspecified when authentication fails.
bool AeadDecrypt(const Key &key, const uint8_t nonce[AEAD_NONCE_SIZE], const uint8_t *aad, size_t aadLength,
                 const uint8_t *ciphertext, size_t length, const uint8_t tag[AEAD_TAG_SIZE], uint8_t *plaintext);
} // namespace Crypto

// Per-packet authenticated encryption used by the virtual channel.
// Wire format of an encrypted packet payload:
//   nonce (12 bytes) || ciphertext (same length as plaintext) || tag (16 bytes)
class PacketCipher
{
  public:
    explicit PacketCipher(const Crypto::Key &key);

    // Returns nullptr for an empty passphrase (encryption disabled).
    static std::shared_ptr<PacketCipher> Create(const std::string &passphrase);

    static constexpr size_t Overhead() { return Crypto::AEAD_OVERHEAD; }

    // Encrypt plaintext into out. out must have room for length + Overhead().
    void Encrypt(uint8_t packetType, uint64_t messageId, const char *plaintext, size_t length, char *out) const;

    // Decrypt and authenticate an encrypted payload. Returns false on failure.
    bool Decrypt(uint8_t packetType, uint64_t messageId, const char *encrypted, size_t length,
                 std::vector<char> &plaintext) const;

    // Compute / verify a truncated HMAC tag used to authenticate the bind handshake.
    void ComputeAuthTag(const uint8_t *data, size_t length, uint8_t out[16]) const;
    bool VerifyAuthTag(const uint8_t *data, size_t length, const uint8_t tag[16]) const;

  private:
    Crypto::Key key;
};
