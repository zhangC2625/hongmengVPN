#ifndef NATIVE_CORE_VMESS_CLIENT_HPP
#define NATIVE_CORE_VMESS_CLIENT_HPP

#include "config.hpp"
#include "crypto_vmess.hpp"
#include "transport.hpp"

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace ncore {

struct TargetAddr {
    enum class Type : uint8_t { IPv4 = 1, Domain = 2, IPv6 = 3 };
    Type type = Type::IPv4;
    uint16_t port = 0;
    std::string host; // domain string, or unused for raw IP
    uint8_t ip[16]{}; // 4 bytes for IPv4, 16 bytes for IPv6
};

/* VMess AEAD (alterId=0) client matching sing-vmess wire protocol byte-for-byte. */
class VmessConn {
public:
    VmessConn() = default;
    ~VmessConn() { close(); }

    bool openTcp(const OutboundConfig &ob,
                 const TargetAddr &dst,
                 const std::string &bindIfname,
                 int timeoutMs,
                 std::string &err);

    bool openUdp(const OutboundConfig &ob,
                 const TargetAddr &dst,
                 const std::string &bindIfname,
                 int timeoutMs,
                 std::string &err);

    /* Writes a chunk of plaintext (automatically AEAD-encrypted + length-masked). */
    bool writePayload(const uint8_t *data, size_t len);

    /* Reads one decrypted VMess chunk into out (appended/replaced). Returns false on EOF/error. */
    bool readChunk(std::vector<uint8_t> &out);

    void shutdown() { stream_.shutdown(); }
    void close() { stream_.close(); }
    int rawFd() const { return stream_.rawFd(); }
    bool isOpen() const { return stream_.isOpen(); }

private:
    bool openInternal(const OutboundConfig &ob,
                      uint8_t command,
                      const TargetAddr &dst,
                      const std::string &bindIfname,
                      int timeoutMs,
                      std::string &err);
    bool ensureResponseHeader();

    OutboundStream stream_;
    uint8_t security_ = 3; // 3 = aes-128-gcm, 4 = chacha20-poly1305, 5 = none
    uint8_t option_ = 0x05; // ChunkStream | ChunkMasking
    uint8_t reqKey_[16]{};
    uint8_t reqNonce_[16]{};
    uint8_t respKey_[16]{};
    uint8_t respNonce_[16]{};
    uint8_t reqChaChaKey_[32]{};
    uint8_t respChaChaKey_[32]{};
    uint8_t expectedRespHeader_ = 0;
    uint16_t writeCount_ = 0;
    uint16_t readCount_ = 0;
    bool respHeaderRead_ = false;
    Shake128 writeMask_;
    Shake128 readMask_;
};

} // namespace ncore

#endif /* NATIVE_CORE_VMESS_CLIENT_HPP */
