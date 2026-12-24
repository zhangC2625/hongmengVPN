#ifndef NATIVE_CORE_TRANSPORT_HPP
#define NATIVE_CORE_TRANSPORT_HPP

#include "config.hpp"
#include "traffic_probe.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace ncore {

/* Synchronous blocking-with-timeout outbound stream with wire-level
 * obfuscation-path traffic accounting (TCP -> optional TLS -> optional WS/HTTP). */
class OutboundStream {
public:
    OutboundStream();
    ~OutboundStream();

    OutboundStream(const OutboundStream &) = delete;
    OutboundStream &operator=(const OutboundStream &) = delete;

    /* Connects TCP (with optional SO_BINDTODEVICE), performs TLS (if enabled),
     * then WS Upgrade or HTTP POST header handshake. */
    bool connect(const OutboundConfig &ob,
                 const std::string &bindIfname,
                 int timeoutMs,
                 std::string &err);

    /* Connects direct TCP (for direct outbound / bypassLan / direct DNS). */
    bool connectDirect(const std::string &host,
                       uint16_t port,
                       const std::string &bindIfname,
                       int timeoutMs,
                       std::string &err);

    /* Writes exactly len bytes (framed if WS/HTTP). Returns false on error. */
    bool writeAll(const uint8_t *data, size_t len);

    /* Reads up to cap bytes (at least 1). Returns bytes read, 0 on EOF, -1 on error. */
    ssize_t readSome(uint8_t *buf, size_t cap);

    /* Reads exact len bytes. Returns false on EOF or error. */
    bool readExact(uint8_t *buf, size_t len);

    /* Interrupts any blocked recv/send immediately (safe to call from another thread
     * before joining the reader thread; does NOT free TLS state or close fd). */
    void shutdown();
    void close();
    int rawFd() const { return fd_; }
    bool isOpen() const { return fd_ >= 0; }
    TrafficBucket bucket() const { return bucket_; }

private:
    bool tcpConnect(const std::string &host, uint16_t port,
                    const std::string &bindIfname, int timeoutMs, std::string &err);
    bool tlsHandshake(const std::string &sni, bool allowInsecure, int timeoutMs, std::string &err);
    bool wsHandshake(const OutboundConfig &ob, std::string &err);
    bool httpHandshake(const OutboundConfig &ob, std::string &err);

    /* Low-level TLS-or-raw I/O with exact socket wire-byte counting */
    bool rawWriteAll(const uint8_t *data, size_t len);
    ssize_t rawReadSome(uint8_t *buf, size_t cap);
    bool rawReadExact(uint8_t *buf, size_t len);
    bool readHttpHeaders(std::string &headerOut, std::vector<uint8_t> &leftoverOut);

    /* WebSocket framing helpers */
    bool wsWriteFrame(uint8_t opcode, const uint8_t *data, size_t len);
    ssize_t wsReadPayload(uint8_t *buf, size_t cap);

    /* HTTP chunked-decode helper */
    ssize_t httpReadPayload(uint8_t *buf, size_t cap);

    int fd_ = -1;
    std::atomic<bool> shuttingDown_{false};
    TrafficBucket bucket_ = TrafficBucket::ObfsUnmatched;
    TransportType transport_ = TransportType::Tcp;
    bool useTls_ = false;
    bool useChunked_ = false;
    bool eof_ = false;

    /* Leftover bytes read past HTTP headers */
    std::vector<uint8_t> leftover_;
    size_t leftoverPos_ = 0;

    /* WS current frame remaining payload bytes */
    size_t wsFrameRemaining_ = 0;
    bool wsFrameMasked_ = false;
    uint8_t wsFrameMask_[4]{};
    size_t wsFrameMaskIdx_ = 0;

    /* HTTP chunked decoding state */
    size_t httpChunkRemaining_ = 0;
    bool httpNeedCrlf_ = false;

    /* Opaque mbedTLS state (allocated only when TLS is enabled) */
public:
    struct TlsState;
private:
    TlsState *tls_ = nullptr;
};

/* Helper: connect raw TCP socket (used by OutboundStream & direct forwarding). */
int connectTcpSocket(const std::string &host,
                     uint16_t port,
                     const std::string &bindIfname,
                     int timeoutMs,
                     std::string &err);

} // namespace ncore

#endif /* NATIVE_CORE_TRANSPORT_HPP */
