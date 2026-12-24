#include "crypto_vmess.hpp"

#include <mbedtls/aes.h>
#include <mbedtls/chachapoly.h>
#include <mbedtls/gcm.h>
#include <mbedtls/md5.h>
#include <mbedtls/sha256.h>

#include <cstring>
#include <fcntl.h>
#include <unistd.h>

/* Provide mbedTLS entropy hardware poll hook using /dev/urandom (works on OHOS & macOS). */
extern "C" int mbedtls_hardware_poll(void * /*data*/, unsigned char *output, size_t len, size_t *olen) {
    if (!ncore::randomBytes(output, len)) {
        *olen = 0;
        return -1;
    }
    *olen = len;
    return 0;
}

namespace ncore {

namespace {

/* ---- Keccak-f[1600] (FIPS 202) for SHAKE128 ---- */
constexpr uint64_t kKeccakRC[24] = {
    0x0000000000000001ULL, 0x0000000000008082ULL, 0x800000000000808aULL, 0x8000000080008000ULL,
    0x000000000000808bULL, 0x0000000080000001ULL, 0x8000000080008081ULL, 0x8000000000008009ULL,
    0x000000000000008aULL, 0x0000000000000088ULL, 0x0000000080008009ULL, 0x000000008000000aULL,
    0x000000008000808bULL, 0x800000000000008bULL, 0x8000000000008089ULL, 0x8000000000008003ULL,
    0x8000000000008002ULL, 0x8000000000000080ULL, 0x000000000000800aULL, 0x800000008000000aULL,
    0x8000000080008081ULL, 0x8000000000008080ULL, 0x0000000080000001ULL, 0x8000000080008008ULL,
};

constexpr int kKeccakRot[24] = {
    1, 3, 6, 10, 15, 21, 28, 36, 45, 55, 2, 14,
    27, 41, 56, 8, 25, 43, 62, 18, 39, 61, 20, 44,
};

constexpr int kKeccakPi[24] = {
    10, 7, 11, 17, 18, 3, 5, 16, 8, 21, 24, 4,
    15, 23, 19, 13, 12, 2, 20, 14, 22, 9, 6, 1,
};

inline uint64_t rotl64(uint64_t x, int n) {
    return (x << n) | (x >> (64 - n));
}

void keccakF1600(uint64_t st[25]) {
    uint64_t bc[5];
    for (int round = 0; round < 24; ++round) {
        for (int i = 0; i < 5; ++i) {
            bc[i] = st[i] ^ st[i + 5] ^ st[i + 10] ^ st[i + 15] ^ st[i + 20];
        }
        for (int i = 0; i < 5; ++i) {
            uint64_t t = bc[(i + 4) % 5] ^ rotl64(bc[(i + 1) % 5], 1);
            for (int j = 0; j < 25; j += 5) st[j + i] ^= t;
        }
        uint64_t t = st[1];
        for (int i = 0; i < 24; ++i) {
            int j = kKeccakPi[i];
            bc[0] = st[j];
            st[j] = rotl64(t, kKeccakRot[i]);
            t = bc[0];
        }
        for (int j = 0; j < 25; j += 5) {
            for (int i = 0; i < 5; ++i) bc[i] = st[j + i];
            for (int i = 0; i < 5; ++i) st[j + i] ^= (~bc[(i + 1) % 5]) & bc[(i + 2) % 5];
        }
        st[0] ^= kKeccakRC[round];
    }
}

void xorBlockIntoState(uint64_t st[25], const uint8_t block[168]) {
    for (size_t i = 0; i < 21; ++i) {
        uint64_t w = 0;
        std::memcpy(&w, block + i * 8, 8);
        st[i] ^= w;
    }
}

void stateToBlock(const uint64_t st[25], uint8_t block[168]) {
    for (size_t i = 0; i < 21; ++i) {
        std::memcpy(block + i * 8, &st[i], 8);
    }
}

/* ---- Recursive HMAC for VMess AEAD KDF ----
 * sing-vmess uses nested HMAC where the *hash function* of level i is
 * HMAC(key=path[i], hash=level i-1), with base hash = SHA256.
 * Because block size of SHA-256 and HMAC-SHA-256 is uniformly 64 bytes
 * and digest size is 32 bytes, recursion is tiny and stack-safe. */
struct HmacNode {
    const HmacNode *parent = nullptr;
    const uint8_t *key = nullptr;
    size_t keyLen = 0;
};

struct HmacState {
    const HmacNode *node = nullptr;
    // Inner hash state (recursive: either raw SHA256 or parent HmacState)
    mbedtls_sha256_context sha{};
    std::vector<uint8_t> innerBuf;
    std::vector<uint8_t> outerKeyPad; // 64 bytes
};

void nestedHashCompute(const HmacNode *node, const uint8_t *msg, size_t msgLen, uint8_t out32[32]) {
    if (!node) {
        sha256(msg, msgLen, out32);
        return;
    }
    uint8_t kBlock[64];
    std::memset(kBlock, 0, sizeof(kBlock));
    if (node->keyLen > 64) {
        nestedHashCompute(node->parent, node->key, node->keyLen, kBlock);
    } else if (node->keyLen > 0) {
        std::memcpy(kBlock, node->key, node->keyLen);
    }

    std::vector<uint8_t> inner(64 + msgLen);
    for (size_t i = 0; i < 64; ++i) inner[i] = kBlock[i] ^ 0x36;
    if (msgLen > 0) std::memcpy(inner.data() + 64, msg, msgLen);

    uint8_t innerHash[32];
    nestedHashCompute(node->parent, inner.data(), inner.size(), innerHash);

    uint8_t outer[64 + 32];
    for (size_t i = 0; i < 64; ++i) outer[i] = kBlock[i] ^ 0x5c;
    std::memcpy(outer + 64, innerHash, 32);
    nestedHashCompute(node->parent, outer, sizeof(outer), out32);
}

int hexDigit(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
}

} // namespace

Shake128::Shake128() {
    std::memset(state_, 0, sizeof(state_));
    std::memset(buf_, 0, sizeof(buf_));
}

void Shake128::absorb(const uint8_t *data, size_t len) {
    for (size_t i = 0; i < len; ++i) {
        buf_[pos_++] = data[i];
        if (pos_ == sizeof(buf_)) {
            xorBlockIntoState(state_, buf_);
            keccakF1600(state_);
            std::memset(buf_, 0, sizeof(buf_));
            pos_ = 0;
        }
    }
}

void Shake128::finalize() {
    if (finalized_) return;
    buf_[pos_] ^= 0x1F;
    buf_[sizeof(buf_) - 1] ^= 0x80;
    xorBlockIntoState(state_, buf_);
    keccakF1600(state_);
    stateToBlock(state_, buf_);
    pos_ = 0;
    finalized_ = true;
}

void Shake128::squeeze(uint8_t *out, size_t len) {
    finalize();
    for (size_t i = 0; i < len; ++i) {
        if (pos_ == sizeof(buf_)) {
            keccakF1600(state_);
            stateToBlock(state_, buf_);
            pos_ = 0;
        }
        out[i] = buf_[pos_++];
    }
}

uint16_t Shake128::nextMaskBE16() {
    uint8_t b[2];
    squeeze(b, 2);
    return static_cast<uint16_t>((static_cast<uint16_t>(b[0]) << 8) | b[1]);
}

bool parseUuid(const std::string &uuidStr, uint8_t out16[16]) {
    std::string hex;
    hex.reserve(32);
    for (char c : uuidStr) {
        if (c == '-') continue;
        if (hexDigit(c) < 0) return false;
        hex.push_back(c);
    }
    if (hex.size() != 32) return false;
    for (size_t i = 0; i < 16; ++i) {
        out16[i] = static_cast<uint8_t>((hexDigit(hex[i * 2]) << 4) | hexDigit(hex[i * 2 + 1]));
    }
    return true;
}

void vmessCmdKey(const uint8_t uuid16[16], uint8_t out16[16]) {
    static const char kMagic[] = "c48619fe-8f02-49e0-b9e9-edf763e17e21";
    uint8_t buf[16 + 36];
    std::memcpy(buf, uuid16, 16);
    std::memcpy(buf + 16, kMagic, 36);
    md5(buf, sizeof(buf), out16);
}

void vmessKdf(const uint8_t *key, size_t keyLen,
              const std::vector<std::vector<uint8_t>> &path,
              uint8_t out32[32]) {
    static const uint8_t kRoot[] = "VMess AEAD KDF";
    std::vector<HmacNode> nodes;
    nodes.reserve(1 + path.size());
    HmacNode root;
    root.parent = nullptr;
    root.key = kRoot;
    root.keyLen = sizeof(kRoot) - 1;
    nodes.push_back(root);
    for (const auto &p : path) {
        HmacNode n;
        n.parent = &nodes.back();
        n.key = p.data();
        n.keyLen = p.size();
        nodes.push_back(n);
    }
    nestedHashCompute(&nodes.back(), key, keyLen, out32);
}

void vmessKdfPath(const uint8_t *key, size_t keyLen,
                  const char *salt,
                  const uint8_t *p1, size_t p1Len,
                  const uint8_t *p2, size_t p2Len,
                  uint8_t out32[32]) {
    std::vector<std::vector<uint8_t>> path;
    const size_t saltLen = std::strlen(salt);
    path.emplace_back(reinterpret_cast<const uint8_t *>(salt), reinterpret_cast<const uint8_t *>(salt) + saltLen);
    if (p1 && p1Len > 0) path.emplace_back(p1, p1 + p1Len);
    if (p2 && p2Len > 0) path.emplace_back(p2, p2 + p2Len);
    vmessKdf(key, keyLen, path, out32);
}

void vmessChachaKey(const uint8_t key16[16], uint8_t out32[32]) {
    md5(key16, 16, out32);
    md5(out32, 16, out32 + 16);
}

void sha256(const uint8_t *data, size_t len, uint8_t out32[32]) {
    mbedtls_sha256(data, len, out32, 0);
}

void md5(const uint8_t *data, size_t len, uint8_t out16[16]) {
    mbedtls_md5(data, len, out16);
}

uint32_t crc32Ieee(const uint8_t *data, size_t len) {
    uint32_t crc = 0xFFFFFFFFU;
    for (size_t i = 0; i < len; ++i) {
        crc ^= data[i];
        for (int b = 0; b < 8; ++b) {
            crc = (crc >> 1) ^ (0xEDB88320U & (-(crc & 1U)));
        }
    }
    return ~crc;
}

uint32_t fnv1a32(const uint8_t *data, size_t len) {
    uint32_t h = 2166136261U;
    for (size_t i = 0; i < len; ++i) {
        h ^= data[i];
        h *= 16777619U;
    }
    return h;
}

bool randomBytes(uint8_t *out, size_t len) {
    if (len == 0) return true;
    int fd = ::open("/dev/urandom", O_RDONLY);
    if (fd < 0) return false;
    size_t got = 0;
    while (got < len) {
        ssize_t n = ::read(fd, out + got, len - got);
        if (n <= 0) {
            ::close(fd);
            return false;
        }
        got += static_cast<size_t>(n);
    }
    ::close(fd);
    return true;
}

bool aes128EcbEncrypt(const uint8_t key16[16], const uint8_t in16[16], uint8_t out16[16]) {
    mbedtls_aes_context ctx;
    mbedtls_aes_init(&ctx);
    int rc = mbedtls_aes_setkey_enc(&ctx, key16, 128);
    if (rc == 0) {
        rc = mbedtls_aes_crypt_ecb(&ctx, MBEDTLS_AES_ENCRYPT, in16, out16);
    }
    mbedtls_aes_free(&ctx);
    return rc == 0;
}

bool aes128GcmSeal(const uint8_t key16[16], const uint8_t nonce12[12],
                   const uint8_t *aad, size_t aadLen,
                   const uint8_t *plain, size_t plainLen,
                   uint8_t *outWithTag) {
    mbedtls_gcm_context ctx;
    mbedtls_gcm_init(&ctx);
    int rc = mbedtls_gcm_setkey(&ctx, MBEDTLS_CIPHER_ID_AES, key16, 128);
    if (rc == 0) {
        rc = mbedtls_gcm_crypt_and_tag(
            &ctx, MBEDTLS_GCM_ENCRYPT, plainLen,
            nonce12, 12, aad, aadLen,
            plain, outWithTag, 16, outWithTag + plainLen);
    }
    mbedtls_gcm_free(&ctx);
    return rc == 0;
}

bool aes128GcmOpen(const uint8_t key16[16], const uint8_t nonce12[12],
                   const uint8_t *aad, size_t aadLen,
                   const uint8_t *cipherWithTag, size_t cipherWithTagLen,
                   uint8_t *plainOut) {
    if (cipherWithTagLen < 16) return false;
    const size_t ctLen = cipherWithTagLen - 16;
    mbedtls_gcm_context ctx;
    mbedtls_gcm_init(&ctx);
    int rc = mbedtls_gcm_setkey(&ctx, MBEDTLS_CIPHER_ID_AES, key16, 128);
    if (rc == 0) {
        rc = mbedtls_gcm_auth_decrypt(
            &ctx, ctLen,
            nonce12, 12, aad, aadLen,
            cipherWithTag + ctLen, 16,
            cipherWithTag, plainOut);
    }
    mbedtls_gcm_free(&ctx);
    return rc == 0;
}

bool chacha20Poly1305Seal(const uint8_t key32[32], const uint8_t nonce12[12],
                          const uint8_t *aad, size_t aadLen,
                          const uint8_t *plain, size_t plainLen,
                          uint8_t *outWithTag) {
    mbedtls_chachapoly_context ctx;
    mbedtls_chachapoly_init(&ctx);
    int rc = mbedtls_chachapoly_setkey(&ctx, key32);
    if (rc == 0) {
        rc = mbedtls_chachapoly_encrypt_and_tag(
            &ctx, plainLen, nonce12, aad, aadLen, plain, outWithTag, outWithTag + plainLen);
    }
    mbedtls_chachapoly_free(&ctx);
    return rc == 0;
}

bool chacha20Poly1305Open(const uint8_t key32[32], const uint8_t nonce12[12],
                          const uint8_t *aad, size_t aadLen,
                          const uint8_t *cipherWithTag, size_t cipherWithTagLen,
                          uint8_t *plainOut) {
    if (cipherWithTagLen < 16) return false;
    const size_t ctLen = cipherWithTagLen - 16;
    mbedtls_chachapoly_context ctx;
    mbedtls_chachapoly_init(&ctx);
    int rc = mbedtls_chachapoly_setkey(&ctx, key32);
    if (rc == 0) {
        rc = mbedtls_chachapoly_auth_decrypt(
            &ctx, ctLen, nonce12, aad, aadLen, cipherWithTag + ctLen, cipherWithTag, plainOut);
    }
    mbedtls_chachapoly_free(&ctx);
    return rc == 0;
}

} // namespace ncore
