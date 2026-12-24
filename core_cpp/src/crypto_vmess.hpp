#ifndef NATIVE_CORE_CRYPTO_VMESS_HPP
#define NATIVE_CORE_CRYPTO_VMESS_HPP

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace ncore {

/* Minimal streaming SHAKE128 (FIPS 202) used by VMess AEAD chunk length masking. */
class Shake128 {
public:
    Shake128();
    void absorb(const uint8_t *data, size_t len);
    void squeeze(uint8_t *out, size_t len);
    uint16_t nextMaskBE16();

private:
    void finalize();
    uint64_t state_[25]{};
    uint8_t buf_[168]{}; // rate = 1344 bits = 168 bytes
    size_t pos_ = 0;
    bool finalized_ = false;
};

/* Parse UUID string ("xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx") -> 16 bytes. */
bool parseUuid(const std::string &uuidStr, uint8_t out16[16]);

/* VMess cmdKey = MD5(uuid || "c48619fe-8f02-49e0-b9e9-edf763e17e21"). */
void vmessCmdKey(const uint8_t uuid16[16], uint8_t out16[16]);

/* VMess recursive HMAC-SHA256 KDF: returns 32 bytes. */
void vmessKdf(const uint8_t *key, size_t keyLen,
              const std::vector<std::vector<uint8_t>> &path,
              uint8_t out32[32]);

/* Convenience wrapper for string salt + optional path parts. */
void vmessKdfPath(const uint8_t *key, size_t keyLen,
                  const char *salt,
                  const uint8_t *p1, size_t p1Len,
                  const uint8_t *p2, size_t p2Len,
                  uint8_t out32[32]);

/* Derive 32-byte ChaCha20-Poly1305 key = MD5(k16) || MD5(MD5(k16)). */
void vmessChachaKey(const uint8_t key16[16], uint8_t out32[32]);

/* Hashing & checksums */
void sha256(const uint8_t *data, size_t len, uint8_t out32[32]);
void md5(const uint8_t *data, size_t len, uint8_t out16[16]);
uint32_t crc32Ieee(const uint8_t *data, size_t len);
uint32_t fnv1a32(const uint8_t *data, size_t len);

/* CSPRNG backed by /dev/urandom */
bool randomBytes(uint8_t *out, size_t len);

/* AES-128-ECB single-block encrypt (for VMess AEAD AuthID). */
bool aes128EcbEncrypt(const uint8_t key16[16], const uint8_t in16[16], uint8_t out16[16]);

/* AEAD seal/open (tag is 16 bytes appended to ciphertext). */
bool aes128GcmSeal(const uint8_t key16[16], const uint8_t nonce12[12],
                   const uint8_t *aad, size_t aadLen,
                   const uint8_t *plain, size_t plainLen,
                   uint8_t *outWithTag);

bool aes128GcmOpen(const uint8_t key16[16], const uint8_t nonce12[12],
                   const uint8_t *aad, size_t aadLen,
                   const uint8_t *cipherWithTag, size_t cipherWithTagLen,
                   uint8_t *plainOut);

bool chacha20Poly1305Seal(const uint8_t key32[32], const uint8_t nonce12[12],
                          const uint8_t *aad, size_t aadLen,
                          const uint8_t *plain, size_t plainLen,
                          uint8_t *outWithTag);

bool chacha20Poly1305Open(const uint8_t key32[32], const uint8_t nonce12[12],
                          const uint8_t *aad, size_t aadLen,
                          const uint8_t *cipherWithTag, size_t cipherWithTagLen,
                          uint8_t *plainOut);

} // namespace ncore

#endif /* NATIVE_CORE_CRYPTO_VMESS_HPP */
