#ifdef _WIN32
// Must be defined before any CRT header is included (<random> pulls in
// <cstdlib>) so rand_s is declared on MSVC.
#ifndef _CRT_RAND_S
#define _CRT_RAND_S
#endif
#endif

#include "Crypto.h"

#include <algorithm>
#include <cstring>
#include <random>

#ifdef _WIN32
#include <stdlib.h>
#elif defined(__linux__)
#include <errno.h>
#include <sys/random.h>
#include <unistd.h>
#elif defined(__APPLE__) || defined(__FreeBSD__) || defined(__OpenBSD__) || defined(__NetBSD__)
#include <stdlib.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

namespace
{
// ---------------------------------------------------------------------------
// Little-endian helpers
// ---------------------------------------------------------------------------
inline uint32_t LoadLE32(const uint8_t *p)
{
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

inline void StoreLE32(uint8_t *p, uint32_t v)
{
    p[0] = static_cast<uint8_t>(v);
    p[1] = static_cast<uint8_t>(v >> 8);
    p[2] = static_cast<uint8_t>(v >> 16);
    p[3] = static_cast<uint8_t>(v >> 24);
}

inline uint32_t Rotl32(uint32_t x, int n)
{
    return (x << n) | (x >> (32 - n));
}

// ---------------------------------------------------------------------------
// ChaCha20 (RFC 8439)
// ---------------------------------------------------------------------------
inline void QuarterRound(uint32_t &a, uint32_t &b, uint32_t &c, uint32_t &d)
{
    a += b;
    d = Rotl32(d ^ a, 16);
    c += d;
    b = Rotl32(b ^ c, 12);
    a += b;
    d = Rotl32(d ^ a, 8);
    c += d;
    b = Rotl32(b ^ c, 7);
}

void ChaCha20Block(const uint8_t key[32], uint32_t counter, const uint8_t nonce[12], uint8_t out[64])
{
    uint32_t state[16];
    state[0] = 0x61707865;
    state[1] = 0x3320646e;
    state[2] = 0x79622d32;
    state[3] = 0x6b206574;
    for (int i = 0; i < 8; ++i)
        state[4 + i] = LoadLE32(key + 4 * i);
    state[12] = counter;
    state[13] = LoadLE32(nonce);
    state[14] = LoadLE32(nonce + 4);
    state[15] = LoadLE32(nonce + 8);

    uint32_t working[16];
    std::memcpy(working, state, sizeof(state));

    for (int i = 0; i < 10; ++i)
    {
        QuarterRound(working[0], working[4], working[8], working[12]);
        QuarterRound(working[1], working[5], working[9], working[13]);
        QuarterRound(working[2], working[6], working[10], working[14]);
        QuarterRound(working[3], working[7], working[11], working[15]);
        QuarterRound(working[0], working[5], working[10], working[15]);
        QuarterRound(working[1], working[6], working[11], working[12]);
        QuarterRound(working[2], working[7], working[8], working[13]);
        QuarterRound(working[3], working[4], working[9], working[14]);
    }

    for (int i = 0; i < 16; ++i)
        StoreLE32(out + 4 * i, working[i] + state[i]);
}

// ---------------------------------------------------------------------------
// Poly1305 (RFC 8439), 26-bit limb implementation
// ---------------------------------------------------------------------------
struct Poly1305State
{
    uint32_t r[5]{};
    uint32_t s[5]{};
    uint32_t h[5]{};
    uint32_t pad[4]{};
    uint8_t buffer[16]{};
    size_t leftover = 0;

    void Init(const uint8_t key[32])
    {
        r[0] = LoadLE32(key + 0) & 0x3ffffff;
        r[1] = (LoadLE32(key + 3) >> 2) & 0x3ffff03;
        r[2] = (LoadLE32(key + 6) >> 4) & 0x3ffc0ff;
        r[3] = (LoadLE32(key + 9) >> 6) & 0x3f03fff;
        r[4] = (LoadLE32(key + 12) >> 8) & 0x00fffff;

        s[0] = r[1] * 5;
        s[1] = r[2] * 5;
        s[2] = r[3] * 5;
        s[3] = r[4] * 5;

        pad[0] = LoadLE32(key + 16);
        pad[1] = LoadLE32(key + 20);
        pad[2] = LoadLE32(key + 24);
        pad[3] = LoadLE32(key + 28);

        std::memset(h, 0, sizeof(h));
    }

    // Process one or more full 16-byte blocks. finalBlock=true for a padded
    // partial block whose 0x01 terminator is already in the buffer.
    void Blocks(const uint8_t *m, size_t bytes, bool finalBlock)
    {
        const uint32_t hibit = finalBlock ? 0 : (1u << 24); // 1 << 128

        uint32_t h0 = h[0];
        uint32_t h1 = h[1];
        uint32_t h2 = h[2];
        uint32_t h3 = h[3];
        uint32_t h4 = h[4];

        const uint32_t r0 = r[0];
        const uint32_t r1 = r[1];
        const uint32_t r2 = r[2];
        const uint32_t r3 = r[3];
        const uint32_t r4 = r[4];
        const uint32_t s1 = s[0];
        const uint32_t s2 = s[1];
        const uint32_t s3 = s[2];
        const uint32_t s4 = s[3];

        while (bytes >= 16)
        {
            h0 += (LoadLE32(m + 0)) & 0x3ffffff;
            h1 += (LoadLE32(m + 3) >> 2) & 0x3ffffff;
            h2 += (LoadLE32(m + 6) >> 4) & 0x3ffffff;
            h3 += (LoadLE32(m + 9) >> 6) & 0x3ffffff;
            h4 += (LoadLE32(m + 12) >> 8) | hibit;

            uint64_t d0 = static_cast<uint64_t>(h0) * r0 + static_cast<uint64_t>(h1) * s4 +
                          static_cast<uint64_t>(h2) * s3 + static_cast<uint64_t>(h3) * s2 +
                          static_cast<uint64_t>(h4) * s1;
            uint64_t d1 = static_cast<uint64_t>(h0) * r1 + static_cast<uint64_t>(h1) * r0 +
                          static_cast<uint64_t>(h2) * s4 + static_cast<uint64_t>(h3) * s3 +
                          static_cast<uint64_t>(h4) * s2;
            uint64_t d2 = static_cast<uint64_t>(h0) * r2 + static_cast<uint64_t>(h1) * r1 +
                          static_cast<uint64_t>(h2) * r0 + static_cast<uint64_t>(h3) * s4 +
                          static_cast<uint64_t>(h4) * s3;
            uint64_t d3 = static_cast<uint64_t>(h0) * r3 + static_cast<uint64_t>(h1) * r2 +
                          static_cast<uint64_t>(h2) * r1 + static_cast<uint64_t>(h3) * r0 +
                          static_cast<uint64_t>(h4) * s4;
            uint64_t d4 = static_cast<uint64_t>(h0) * r4 + static_cast<uint64_t>(h1) * r3 +
                          static_cast<uint64_t>(h2) * r2 + static_cast<uint64_t>(h3) * r1 +
                          static_cast<uint64_t>(h4) * r0;

            uint64_t c = d0 >> 26;
            h0 = static_cast<uint32_t>(d0) & 0x3ffffff;
            d1 += c;
            c = d1 >> 26;
            h1 = static_cast<uint32_t>(d1) & 0x3ffffff;
            d2 += c;
            c = d2 >> 26;
            h2 = static_cast<uint32_t>(d2) & 0x3ffffff;
            d3 += c;
            c = d3 >> 26;
            h3 = static_cast<uint32_t>(d3) & 0x3ffffff;
            d4 += c;
            c = d4 >> 26;
            h4 = static_cast<uint32_t>(d4) & 0x3ffffff;
            h0 += static_cast<uint32_t>(c) * 5;
            c = h0 >> 26;
            h0 &= 0x3ffffff;
            h1 += static_cast<uint32_t>(c);

            m += 16;
            bytes -= 16;
        }

        h[0] = h0;
        h[1] = h1;
        h[2] = h2;
        h[3] = h3;
        h[4] = h4;
    }

    void Update(const uint8_t *m, size_t bytes)
    {
        if (leftover)
        {
            size_t want = std::min(16 - leftover, bytes);
            std::memcpy(buffer + leftover, m, want);
            leftover += want;
            m += want;
            bytes -= want;
            if (leftover == 16)
            {
                Blocks(buffer, 16, false);
                leftover = 0;
            }
        }
        if (bytes >= 16)
        {
            size_t full = bytes & ~static_cast<size_t>(15);
            Blocks(m, full, false);
            m += full;
            bytes -= full;
        }
        if (bytes)
        {
            std::memcpy(buffer, m, bytes);
            leftover = bytes;
        }
    }

    void Finish(uint8_t tag[16])
    {
        if (leftover)
        {
            buffer[leftover] = 1;
            std::memset(buffer + leftover + 1, 0, 16 - leftover - 1);
            Blocks(buffer, 16, true);
        }

        uint32_t h0 = h[0];
        uint32_t h1 = h[1];
        uint32_t h2 = h[2];
        uint32_t h3 = h[3];
        uint32_t h4 = h[4];

        uint32_t c = h1 >> 26;
        h1 &= 0x3ffffff;
        h2 += c;
        c = h2 >> 26;
        h2 &= 0x3ffffff;
        h3 += c;
        c = h3 >> 26;
        h3 &= 0x3ffffff;
        h4 += c;
        c = h4 >> 26;
        h4 &= 0x3ffffff;
        h0 += c * 5;
        c = h0 >> 26;
        h0 &= 0x3ffffff;
        h1 += c;

        uint32_t g0 = h0 + 5;
        c = g0 >> 26;
        g0 &= 0x3ffffff;
        uint32_t g1 = h1 + c;
        c = g1 >> 26;
        g1 &= 0x3ffffff;
        uint32_t g2 = h2 + c;
        c = g2 >> 26;
        g2 &= 0x3ffffff;
        uint32_t g3 = h3 + c;
        c = g3 >> 26;
        g3 &= 0x3ffffff;
        uint32_t g4 = h4 + c - (1u << 26);

        uint32_t mask = (g4 >> 31) - 1;
        g0 &= mask;
        g1 &= mask;
        g2 &= mask;
        g3 &= mask;
        g4 &= mask;
        mask = ~mask;
        h0 = (h0 & mask) | g0;
        h1 = (h1 & mask) | g1;
        h2 = (h2 & mask) | g2;
        h3 = (h3 & mask) | g3;
        h4 = (h4 & mask) | g4;

        uint32_t f0 = (h0 | (h1 << 26)) & 0xffffffff;
        uint32_t f1 = ((h1 >> 6) | (h2 << 20)) & 0xffffffff;
        uint32_t f2 = ((h2 >> 12) | (h3 << 14)) & 0xffffffff;
        uint32_t f3 = ((h3 >> 18) | (h4 << 8)) & 0xffffffff;

        uint64_t f = static_cast<uint64_t>(f0) + pad[0];
        f0 = static_cast<uint32_t>(f);
        f = static_cast<uint64_t>(f1) + pad[1] + (f >> 32);
        f1 = static_cast<uint32_t>(f);
        f = static_cast<uint64_t>(f2) + pad[2] + (f >> 32);
        f2 = static_cast<uint32_t>(f);
        f = static_cast<uint64_t>(f3) + pad[3] + (f >> 32);
        f3 = static_cast<uint32_t>(f);

        StoreLE32(tag + 0, f0);
        StoreLE32(tag + 4, f1);
        StoreLE32(tag + 8, f2);
        StoreLE32(tag + 12, f3);
    }
};

// ---------------------------------------------------------------------------
// SHA-256
// ---------------------------------------------------------------------------
constexpr uint32_t SHA256_K[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};

inline uint32_t LoadBE32(const uint8_t *p)
{
    return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) | static_cast<uint32_t>(p[3]);
}

inline void StoreBE32(uint8_t *p, uint32_t v)
{
    p[0] = static_cast<uint8_t>(v >> 24);
    p[1] = static_cast<uint8_t>(v >> 16);
    p[2] = static_cast<uint8_t>(v >> 8);
    p[3] = static_cast<uint8_t>(v);
}

void Sha256Transform(uint32_t state[8], const uint8_t block[64])
{
    uint32_t w[64];
    for (int i = 0; i < 16; ++i)
        w[i] = LoadBE32(block + 4 * i);
    for (int i = 16; i < 64; ++i)
    {
        uint32_t s0 = Rotl32(w[i - 15], 25) ^ Rotl32(w[i - 15], 14) ^ (w[i - 15] >> 3);
        uint32_t s1 = Rotl32(w[i - 2], 15) ^ Rotl32(w[i - 2], 13) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }

    uint32_t a = state[0];
    uint32_t b = state[1];
    uint32_t c = state[2];
    uint32_t d = state[3];
    uint32_t e = state[4];
    uint32_t f = state[5];
    uint32_t g = state[6];
    uint32_t h = state[7];

    for (int i = 0; i < 64; ++i)
    {
        uint32_t S1 = Rotl32(e, 26) ^ Rotl32(e, 21) ^ Rotl32(e, 7);
        uint32_t ch = (e & f) ^ (~e & g);
        uint32_t temp1 = h + S1 + ch + SHA256_K[i] + w[i];
        uint32_t S0 = Rotl32(a, 30) ^ Rotl32(a, 19) ^ Rotl32(a, 10);
        uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        uint32_t temp2 = S0 + maj;

        h = g;
        g = f;
        f = e;
        e = d + temp1;
        d = c;
        c = b;
        b = a;
        a = temp1 + temp2;
    }

    state[0] += a;
    state[1] += b;
    state[2] += c;
    state[3] += d;
    state[4] += e;
    state[5] += f;
    state[6] += g;
    state[7] += h;
}

void Sha256Internal(const uint8_t *data, size_t length, uint8_t out[32])
{
    uint32_t state[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                         0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};

    size_t remaining = length;
    while (remaining >= 64)
    {
        Sha256Transform(state, data);
        data += 64;
        remaining -= 64;
    }

    uint8_t block[64]{};
    if (remaining)
        std::memcpy(block, data, remaining);
    block[remaining] = 0x80;
    if (remaining >= 56)
    {
        Sha256Transform(state, block);
        std::memset(block, 0, sizeof(block));
    }

    uint64_t bitLength = static_cast<uint64_t>(length) * 8;
    for (int i = 0; i < 8; ++i)
        block[63 - i] = static_cast<uint8_t>(bitLength >> (8 * i));
    Sha256Transform(state, block);

    for (int i = 0; i < 8; ++i)
        StoreBE32(out + 4 * i, state[i]);
}
} // namespace

namespace Crypto
{
void Sha256(const uint8_t *data, size_t length, uint8_t out[32])
{
    Sha256Internal(data, length, out);
}

Key DeriveKey(const std::string &passphrase)
{
    Key key{};
    Sha256Internal(reinterpret_cast<const uint8_t *>(passphrase.data()), passphrase.size(), key.data());
    return key;
}

void HmacSha256(const Key &key, const uint8_t *data, size_t length, uint8_t out[32])
{
    uint8_t keyBlock[64]{};
    if (key.size() > sizeof(keyBlock))
    {
        Sha256Internal(key.data(), key.size(), keyBlock);
    }
    else
    {
        std::memcpy(keyBlock, key.data(), key.size());
    }

    uint8_t ipad[64];
    uint8_t opad[64];
    for (size_t i = 0; i < sizeof(keyBlock); ++i)
    {
        ipad[i] = keyBlock[i] ^ 0x36;
        opad[i] = keyBlock[i] ^ 0x5c;
    }

    // Inner hash: SHA256(ipad || data)
    uint32_t state[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                         0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};

    // Process ipad (exactly 64 bytes)
    Sha256Transform(state, ipad);

    // Process data streaming without concatenating a potentially large buffer.
    const uint8_t *ptr = data;
    size_t remaining = length;
    uint8_t block[64];
    while (remaining >= 64)
    {
        Sha256Transform(state, ptr);
        ptr += 64;
        remaining -= 64;
    }
    size_t tail = remaining;
    std::memset(block, 0, sizeof(block));
    if (tail)
        std::memcpy(block, ptr, tail);
    block[tail] = 0x80;
    if (tail >= 56)
    {
        Sha256Transform(state, block);
        std::memset(block, 0, sizeof(block));
    }
    uint64_t innerBitLength = static_cast<uint64_t>(64 + length) * 8;
    for (int i = 0; i < 8; ++i)
        block[63 - i] = static_cast<uint8_t>(innerBitLength >> (8 * i));
    Sha256Transform(state, block);

    uint8_t innerHash[32];
    for (int i = 0; i < 8; ++i)
        StoreBE32(innerHash + 4 * i, state[i]);

    // Outer hash: SHA256(opad || innerHash)
    uint32_t outerState[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                              0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
    Sha256Transform(outerState, opad);
    uint8_t outerBlock[64]{};
    std::memcpy(outerBlock, innerHash, 32);
    outerBlock[32] = 0x80;
    // length = 64 + 32 = 96 bytes = 768 bits
    uint64_t outerBitLength = 96ULL * 8;
    for (int i = 0; i < 8; ++i)
        outerBlock[63 - i] = static_cast<uint8_t>(outerBitLength >> (8 * i));
    Sha256Transform(outerState, outerBlock);

    for (int i = 0; i < 8; ++i)
        StoreBE32(out + 4 * i, outerState[i]);
}

void RandomBytes(uint8_t *out, size_t length)
{
    if (length == 0)
        return;

#ifdef _WIN32
    size_t offset = 0;
    while (offset < length)
    {
        unsigned int value = 0;
        if (rand_s(&value) != 0)
            break;
        size_t chunk = std::min(sizeof(value), length - offset);
        std::memcpy(out + offset, &value, chunk);
        offset += chunk;
    }
    if (offset == length)
        return;
#elif defined(__linux__)
    size_t offset = 0;
    while (offset < length)
    {
        ssize_t n = getrandom(out + offset, length - offset, 0);
        if (n > 0)
        {
            offset += static_cast<size_t>(n);
            continue;
        }
        if (n < 0 && errno == EINTR)
            continue;
        break;
    }
    if (offset == length)
        return;
#elif defined(__APPLE__) || defined(__FreeBSD__) || defined(__OpenBSD__) || defined(__NetBSD__)
    arc4random_buf(out, length);
    return;
#else
    int fd = open("/dev/urandom", O_RDONLY);
    if (fd >= 0)
    {
        size_t offset = 0;
        while (offset < length)
        {
            ssize_t n = read(fd, out + offset, length - offset);
            if (n <= 0)
                break;
            offset += static_cast<size_t>(n);
        }
        close(fd);
        if (offset == length)
            return;
    }
#endif
    std::random_device rd;
    for (size_t i = 0; i < length; ++i)
        out[i] = static_cast<uint8_t>(rd());
}

bool ConstantTimeEqual(const uint8_t *a, const uint8_t *b, size_t length)
{
    uint8_t diff = 0;
    for (size_t i = 0; i < length; ++i)
        diff |= static_cast<uint8_t>(a[i] ^ b[i]);
    return diff == 0;
}

void AeadEncrypt(const Key &key, const uint8_t nonce[AEAD_NONCE_SIZE], const uint8_t *aad, size_t aadLength,
                 const uint8_t *plaintext, size_t length, uint8_t *ciphertext, uint8_t tag[AEAD_TAG_SIZE])
{
    uint8_t polyBlock[64];
    ChaCha20Block(key.data(), 0, nonce, polyBlock);

    size_t offset = 0;
    uint32_t counter = 1;
    while (offset < length)
    {
        uint8_t stream[64];
        ChaCha20Block(key.data(), counter++, nonce, stream);
        size_t chunk = std::min(sizeof(stream), length - offset);
        for (size_t i = 0; i < chunk; ++i)
            ciphertext[offset + i] = plaintext[offset + i] ^ stream[i];
        offset += chunk;
    }

    Poly1305State poly;
    poly.Init(polyBlock); // first 32 bytes are the one-time Poly1305 key

    if (aadLength)
        poly.Update(aad, aadLength);
    static const uint8_t zeros[16] = {};
    if (aadLength % 16)
        poly.Update(zeros, 16 - (aadLength % 16));

    if (length)
        poly.Update(ciphertext, length);
    if (length % 16)
        poly.Update(zeros, 16 - (length % 16));

    uint8_t lengthBlock[16]{};
    uint64_t aadBits = static_cast<uint64_t>(aadLength);
    uint64_t ctBits = static_cast<uint64_t>(length);
    for (int i = 0; i < 8; ++i)
    {
        lengthBlock[i] = static_cast<uint8_t>(aadBits >> (8 * i));
        lengthBlock[8 + i] = static_cast<uint8_t>(ctBits >> (8 * i));
    }
    poly.Update(lengthBlock, 16);
    poly.Finish(tag);
}

bool AeadDecrypt(const Key &key, const uint8_t nonce[AEAD_NONCE_SIZE], const uint8_t *aad, size_t aadLength,
                 const uint8_t *ciphertext, size_t length, const uint8_t tag[AEAD_TAG_SIZE], uint8_t *plaintext)
{
    uint8_t polyBlock[64];
    ChaCha20Block(key.data(), 0, nonce, polyBlock);

    Poly1305State poly;
    poly.Init(polyBlock);

    if (aadLength)
        poly.Update(aad, aadLength);
    static const uint8_t zeros[16] = {};
    if (aadLength % 16)
        poly.Update(zeros, 16 - (aadLength % 16));

    if (length)
        poly.Update(ciphertext, length);
    if (length % 16)
        poly.Update(zeros, 16 - (length % 16));

    uint8_t lengthBlock[16]{};
    uint64_t aadBits = static_cast<uint64_t>(aadLength);
    uint64_t ctBits = static_cast<uint64_t>(length);
    for (int i = 0; i < 8; ++i)
    {
        lengthBlock[i] = static_cast<uint8_t>(aadBits >> (8 * i));
        lengthBlock[8 + i] = static_cast<uint8_t>(ctBits >> (8 * i));
    }
    poly.Update(lengthBlock, 16);

    uint8_t expectedTag[AEAD_TAG_SIZE];
    poly.Finish(expectedTag);
    if (!ConstantTimeEqual(expectedTag, tag, AEAD_TAG_SIZE))
        return false;

    size_t offset = 0;
    uint32_t counter = 1;
    while (offset < length)
    {
        uint8_t stream[64];
        ChaCha20Block(key.data(), counter++, nonce, stream);
        size_t chunk = std::min(sizeof(stream), length - offset);
        for (size_t i = 0; i < chunk; ++i)
            plaintext[offset + i] = ciphertext[offset + i] ^ stream[i];
        offset += chunk;
    }
    return true;
}
} // namespace Crypto

// ---------------------------------------------------------------------------
// PacketCipher
// ---------------------------------------------------------------------------
PacketCipher::PacketCipher(const Crypto::Key &key_) : key(key_) {}

std::shared_ptr<PacketCipher> PacketCipher::Create(const std::string &passphrase)
{
    if (passphrase.empty())
        return nullptr;
    return std::make_shared<PacketCipher>(Crypto::DeriveKey(passphrase));
}

namespace
{
void BuildAad(uint8_t packetType, uint64_t messageId, uint8_t out[9])
{
    out[0] = packetType;
    for (int i = 0; i < 8; ++i)
        out[1 + i] = static_cast<uint8_t>(messageId >> (8 * i));
}
} // namespace

void PacketCipher::Encrypt(uint8_t packetType, uint64_t messageId, const char *plaintext, size_t length,
                           char *out) const
{
    uint8_t nonce[Crypto::AEAD_NONCE_SIZE];
    Crypto::RandomBytes(nonce, sizeof(nonce));

    uint8_t aad[9];
    BuildAad(packetType, messageId, aad);

    uint8_t *o = reinterpret_cast<uint8_t *>(out);
    std::memcpy(o, nonce, sizeof(nonce));
    Crypto::AeadEncrypt(key, nonce, aad, sizeof(aad), reinterpret_cast<const uint8_t *>(plaintext), length,
                        o + Crypto::AEAD_NONCE_SIZE,
                        o + Crypto::AEAD_NONCE_SIZE + length);
}

bool PacketCipher::Decrypt(uint8_t packetType, uint64_t messageId, const char *encrypted, size_t length,
                           std::vector<char> &plaintext) const
{
    if (length < Crypto::AEAD_OVERHEAD)
        return false;

    const uint8_t *in = reinterpret_cast<const uint8_t *>(encrypted);
    const uint8_t *nonce = in;
    size_t ciphertextLength = length - Crypto::AEAD_OVERHEAD;
    const uint8_t *ciphertext = in + Crypto::AEAD_NONCE_SIZE;
    const uint8_t *tag = ciphertext + ciphertextLength;

    uint8_t aad[9];
    BuildAad(packetType, messageId, aad);

    plaintext.resize(ciphertextLength);
    if (!Crypto::AeadDecrypt(key, nonce, aad, sizeof(aad), ciphertext, ciphertextLength, tag,
                             reinterpret_cast<uint8_t *>(plaintext.data())))
    {
        plaintext.clear();
        return false;
    }
    return true;
}

void PacketCipher::ComputeAuthTag(const uint8_t *data, size_t length, uint8_t out[16]) const
{
    uint8_t mac[32];
    Crypto::HmacSha256(key, data, length, mac);
    std::memcpy(out, mac, 16);
}

bool PacketCipher::VerifyAuthTag(const uint8_t *data, size_t length, const uint8_t tag[16]) const
{
    uint8_t expected[16];
    ComputeAuthTag(data, length, expected);
    return Crypto::ConstantTimeEqual(expected, tag, 16);
}
