#ifndef NATIVE_CORE_HYSTERIA2_CLIENT_HPP
#define NATIVE_CORE_HYSTERIA2_CLIENT_HPP

#include "config.hpp"
#include "vmess_client.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace ncore {

/* ---- Pure wire helpers (unit-testable on any host) ---- */

void hy2Blake2b256(const uint8_t *data, size_t len, uint8_t out[32]);

void hy2SalamanderEncode(const std::string &password,
                         const uint8_t salt[8],
                         const uint8_t *plain,
                         size_t len,
                         std::vector<uint8_t> &out);

bool hy2SalamanderDecode(const std::string &password,
                         const uint8_t *obf,
                         size_t len,
                         std::vector<uint8_t> &plainOut);

void hy2AppendVarint(std::vector<uint8_t> &out, uint64_t val);
bool hy2ReadVarint(const uint8_t *data, size_t len, size_t &off, uint64_t &val);

bool hy2DecodeHuffman(const uint8_t *src, size_t len, std::string &out);

void hy2BuildAuthHeadersFrame(const std::string &password,
                              uint64_t ccRxBytesPerSec,
                              const std::string &padding,
                              std::vector<uint8_t> &out);

/* Parses HTTP/3 response stream bytes for HEADERS frame; returns status code (e.g. 233) or -1 if incomplete. */
int hy2ParseAuthResponseStatus(const uint8_t *data, size_t len, bool &udpSupportedOut);

std::string hy2FormatTargetAddr(const TargetAddr &dst);

void hy2BuildTcpRequest(const std::string &addr,
                        const std::string &padding,
                        std::vector<uint8_t> &out);

/* Returns: 0 = need more bytes, 1 = OK (consumed bytes), -1 = server error (msgOut set). */
int hy2ParseTcpResponse(const uint8_t *data, size_t len, size_t &consumedOut, std::string &msgOut);

struct Hy2UdpFrame {
    uint32_t sessionId = 0;
    uint16_t packetId = 0;
    uint8_t fragId = 0;
    uint8_t fragCount = 1;
    std::string addr;
    std::vector<uint8_t> payload;
};

void hy2EncodeUdpMessage(const Hy2UdpFrame &f, std::vector<uint8_t> &out);
bool hy2DecodeUdpMessage(const uint8_t *data, size_t len, Hy2UdpFrame &out);

/* ---- Multiplexed Hysteria2 QUIC client ---- */

class Hysteria2Client;

struct Hy2StreamHandle {
    virtual ~Hy2StreamHandle() = default;
    virtual bool write(const uint8_t *data, size_t len) = 0;
    virtual bool read(std::vector<uint8_t> &out) = 0;
    virtual void shutdown() = 0;
    virtual void close() = 0;
};

struct Hy2UdpHandle {
    virtual ~Hy2UdpHandle() = default;
    virtual bool send(const TargetAddr &dst, const uint8_t *data, size_t len) = 0;
    virtual bool recv(std::vector<uint8_t> &out, int timeoutMs) = 0;
    virtual void close() = 0;
};

class Hysteria2Client {
public:
    Hysteria2Client();
    ~Hysteria2Client();

    Hysteria2Client(const Hysteria2Client &) = delete;
    Hysteria2Client &operator=(const Hysteria2Client &) = delete;

    void configure(const OutboundConfig &ob, const std::string &bindIfname);
    void stop();

    /* Opens a multiplexed TCP proxy stream (auto-connects & authenticates on demand). */
    std::shared_ptr<Hy2StreamHandle> openTcp(const TargetAddr &dst, int timeoutMs, std::string &err);

    /* Allocates a multiplexed UDP proxy session (RFC 9221 datagrams). */
    std::shared_ptr<Hy2UdpHandle> openUdp(int timeoutMs, std::string &err);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace ncore

#endif /* NATIVE_CORE_HYSTERIA2_CLIENT_HPP */
