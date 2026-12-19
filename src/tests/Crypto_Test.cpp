#include "Crypto.h"
#include <gtest/gtest.h>
#include <string>
#include <vector>

namespace
{
std::vector<uint8_t> FromHex(const std::string &hex)
{
    std::vector<uint8_t> out;
    out.reserve(hex.size() / 2);
    auto nibble = [](char c) -> uint8_t {
        if (c >= '0' && c <= '9')
            return static_cast<uint8_t>(c - '0');
        if (c >= 'a' && c <= 'f')
            return static_cast<uint8_t>(c - 'a' + 10);
        if (c >= 'A' && c <= 'F')
            return static_cast<uint8_t>(c - 'A' + 10);
        return 0;
    };
    for (size_t i = 0; i + 1 < hex.size(); i += 2)
        out.push_back(static_cast<uint8_t>((nibble(hex[i]) << 4) | nibble(hex[i + 1])));
    return out;
}

std::string ToHex(const uint8_t *data, size_t length)
{
    static const char *digits = "0123456789abcdef";
    std::string out;
    out.reserve(length * 2);
    for (size_t i = 0; i < length; ++i)
    {
        out.push_back(digits[data[i] >> 4]);
        out.push_back(digits[data[i] & 0x0f]);
    }
    return out;
}
} // namespace

TEST(CryptoTest, Sha256KnownVector)
{
    const std::string input = "abc";
    uint8_t digest[32];
    Crypto::Sha256(reinterpret_cast<const uint8_t *>(input.data()), input.size(), digest);
    EXPECT_EQ(ToHex(digest, sizeof(digest)), "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
}

TEST(CryptoTest, HmacSha256KnownVector)
{
    // RFC 4231 test case 1: key = 0x0b * 20, data = "Hi There"
    Crypto::Key key{};
    for (int i = 0; i < 20; ++i)
        key[i] = 0x0b;
    const std::string data = "Hi There";
    uint8_t mac[32];
    Crypto::HmacSha256(key, reinterpret_cast<const uint8_t *>(data.data()), data.size(), mac);
    EXPECT_EQ(ToHex(mac, sizeof(mac)), "b0344c61d8db38535ca8afceaf0bf12b881dc200c9833da726e9376c2e32cff7");
}

TEST(CryptoTest, DeriveKeyIsDeterministic)
{
    auto a = Crypto::DeriveKey("one-time-password");
    auto b = Crypto::DeriveKey("one-time-password");
    auto c = Crypto::DeriveKey("different-password");
    EXPECT_EQ(a, b);
    EXPECT_NE(a, c);
}

TEST(CryptoTest, AeadRfc8439Vector)
{
    auto keyBytes = FromHex("808182838485868788898a8b8c8d8e8f909192939495969798999a9b9c9d9e9f");
    Crypto::Key key{};
    std::copy(keyBytes.begin(), keyBytes.end(), key.begin());
    auto nonceBytes = FromHex("070000004041424344454647");
    uint8_t nonce[Crypto::AEAD_NONCE_SIZE];
    std::copy(nonceBytes.begin(), nonceBytes.end(), nonce);
    auto aad = FromHex("50515253c0c1c2c3c4c5c6c7");

    const std::string plaintext =
        "Ladies and Gentlemen of the class of '99: If I could offer you only one tip for the future, sunscreen "
        "would be it.";
    const std::string expectedCiphertextHex =
        "d31a8d34648e60db7b86afbc53ef7ec2a4aded51296e08fea9e2b5a736ee62d63dbea45e8ca9671282fafb69da92728b"
        "1a71de0a9e060b2905d6a5b67ecd3b3692ddbd7f2d778b8c9803aee328091b58fab324e4fad675945585808b4831d7bc3"
        "ff4def08e4b7a9de576d26586cec64b6116";

    std::vector<uint8_t> ciphertext(plaintext.size());
    uint8_t tag[Crypto::AEAD_TAG_SIZE];
    Crypto::AeadEncrypt(key, nonce, aad.data(), aad.size(), reinterpret_cast<const uint8_t *>(plaintext.data()),
                        plaintext.size(), ciphertext.data(), tag);

    EXPECT_EQ(ToHex(ciphertext.data(), ciphertext.size()), expectedCiphertextHex);
    EXPECT_EQ(ToHex(tag, sizeof(tag)), "1ae10b594f09e26a7e902ecbd0600691");

    std::vector<uint8_t> decrypted(plaintext.size());
    ASSERT_TRUE(Crypto::AeadDecrypt(key, nonce, aad.data(), aad.size(), ciphertext.data(), ciphertext.size(), tag,
                                    decrypted.data()));
    EXPECT_EQ(std::string(decrypted.begin(), decrypted.end()), plaintext);

    // Tampered tag must fail authentication.
    tag[0] ^= 0x01;
    EXPECT_FALSE(Crypto::AeadDecrypt(key, nonce, aad.data(), aad.size(), ciphertext.data(), ciphertext.size(), tag,
                                     decrypted.data()));
}

TEST(CryptoTest, AeadRoundTripVariousLengths)
{
    const Crypto::Key key = Crypto::DeriveKey("boundary-test-key");
    for (size_t length = 0; length <= 130; ++length)
    {
        for (size_t aadLength : {size_t{0}, size_t{1}, size_t{15}, size_t{16}, size_t{17}})
        {
            std::vector<uint8_t> plaintext(length);
            for (size_t i = 0; i < length; ++i)
                plaintext[i] = static_cast<uint8_t>((i * 37 + length) & 0xff);
            std::vector<uint8_t> aad(aadLength, 0x5a);
            uint8_t nonce[Crypto::AEAD_NONCE_SIZE];
            for (size_t i = 0; i < sizeof(nonce); ++i)
                nonce[i] = static_cast<uint8_t>((length + i) & 0xff);

            std::vector<uint8_t> ciphertext(length);
            uint8_t tag[Crypto::AEAD_TAG_SIZE];
            Crypto::AeadEncrypt(key, nonce, aad.data(), aad.size(), plaintext.data(), plaintext.size(),
                                ciphertext.data(), tag);

            std::vector<uint8_t> decrypted(length);
            ASSERT_TRUE(Crypto::AeadDecrypt(key, nonce, aad.data(), aad.size(), ciphertext.data(),
                                            ciphertext.size(), tag, decrypted.data()))
                << "length=" << length << " aadLength=" << aadLength;
            EXPECT_EQ(decrypted, plaintext);
        }
    }
}

TEST(PacketCipherTest, EncryptDecryptRoundTrip)
{
    auto cipher = PacketCipher::Create("otp-secret-key");
    ASSERT_NE(cipher, nullptr);

    const std::string message = "The quick brown fox jumps over the lazy dog";
    std::vector<char> encrypted(message.size() + PacketCipher::Overhead());
    cipher->Encrypt(0, 1234, message.data(), message.size(), encrypted.data());

    std::vector<char> decrypted;
    ASSERT_TRUE(cipher->Decrypt(0, 1234, encrypted.data(), encrypted.size(), decrypted));
    EXPECT_EQ(std::string(decrypted.begin(), decrypted.end()), message);

    // Changing the messageId (AAD) must fail authentication.
    EXPECT_FALSE(cipher->Decrypt(0, 1235, encrypted.data(), encrypted.size(), decrypted));

    // Wrong key must fail authentication.
    auto wrongCipher = PacketCipher::Create("another-key");
    ASSERT_NE(wrongCipher, nullptr);
    EXPECT_FALSE(wrongCipher->Decrypt(0, 1234, encrypted.data(), encrypted.size(), decrypted));

    // Tampering ciphertext must fail authentication.
    encrypted[PacketCipher::Overhead()] ^= 0x42;
    EXPECT_FALSE(cipher->Decrypt(0, 1234, encrypted.data(), encrypted.size(), decrypted));
}

TEST(PacketCipherTest, EncryptUsesDistinctNonces)
{
    auto cipher = PacketCipher::Create("otp-secret-key");
    ASSERT_NE(cipher, nullptr);
    const std::string message = "same plaintext";
    std::vector<char> first(message.size() + PacketCipher::Overhead());
    std::vector<char> second(message.size() + PacketCipher::Overhead());
    cipher->Encrypt(0, 1, message.data(), message.size(), first.data());
    cipher->Encrypt(0, 1, message.data(), message.size(), second.data());
    EXPECT_NE(first, second);
}

TEST(PacketCipherTest, AuthTagRoundTripAndRejectsTamper)
{
    auto cipher = PacketCipher::Create("otp-secret-key");
    ASSERT_NE(cipher, nullptr);
    const std::vector<uint8_t> data = {1, 2, 3, 4, 5, 6, 7, 8};
    uint8_t tag[16];
    cipher->ComputeAuthTag(data.data(), data.size(), tag);
    EXPECT_TRUE(cipher->VerifyAuthTag(data.data(), data.size(), tag));

    tag[0] ^= 0x80;
    EXPECT_FALSE(cipher->VerifyAuthTag(data.data(), data.size(), tag));
}
