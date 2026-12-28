#include "transport.hpp"
#include "crypto_vmess.hpp"

#include <mbedtls/base64.h>
#include <mbedtls/ctr_drbg.h>
#include <mbedtls/entropy.h>
#include <mbedtls/error.h>
#include <mbedtls/ssl.h>
#include <mbedtls/x509_crt.h>
#include <psa/crypto.h>

#include <arpa/inet.h>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <mutex>
#include <net/if.h>
#include <netdb.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <set>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>

namespace ncore {

struct OutboundStream::TlsState {
    mbedtls_ssl_context ssl;
    mbedtls_ssl_config conf;
    mbedtls_ctr_drbg_context drbg;
    mbedtls_entropy_context entropy;
    mbedtls_x509_crt cacert;
    OutboundStream *owner = nullptr;

    TlsState() {
        mbedtls_ssl_init(&ssl);
        mbedtls_ssl_config_init(&conf);
        mbedtls_ctr_drbg_init(&drbg);
        mbedtls_entropy_init(&entropy);
        mbedtls_x509_crt_init(&cacert);
    }
    ~TlsState() {
        mbedtls_ssl_free(&ssl);
        mbedtls_ssl_config_free(&conf);
        mbedtls_ctr_drbg_free(&drbg);
        mbedtls_entropy_free(&entropy);
        mbedtls_x509_crt_free(&cacert);
    }
};

namespace {

std::mutex g_tls12Mu;
std::set<std::string> g_tls12OnlyEndpoints;

bool isTls12OnlyEndpoint(const std::string &host, uint16_t port) {
    std::lock_guard<std::mutex> lk(g_tls12Mu);
    return g_tls12OnlyEndpoints.count(host + ":" + std::to_string(port)) > 0;
}

void markTls12OnlyEndpoint(const std::string &host, uint16_t port) {
    std::lock_guard<std::mutex> lk(g_tls12Mu);
    if (g_tls12OnlyEndpoints.size() < 256) {
        g_tls12OnlyEndpoints.insert(host + ":" + std::to_string(port));
    }
}

void ensurePsaInit() {
    static std::once_flag once;
    std::call_once(once, []() { (void)psa_crypto_init(); });
}

bool setSocketTimeout(int fd, int timeoutMs) {
    struct timeval tv{};
    tv.tv_sec = timeoutMs / 1000;
    tv.tv_usec = (timeoutMs % 1000) * 1000;
    ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    return true;
}

int parseHttpStatus(const std::string &headers) {
    auto sp = headers.find(' ');
    if (sp == std::string::npos || sp + 4 > headers.size()) return 0;
    return std::atoi(headers.c_str() + sp + 1);
}

bool headerEqualsInsensitive(const std::string &a, const char *b) {
    size_t i = 0;
    for (; i < a.size() && b[i] != '\0'; ++i) {
        if (std::tolower(static_cast<unsigned char>(a[i])) !=
            std::tolower(static_cast<unsigned char>(b[i]))) {
            return false;
        }
    }
    return i == a.size() && b[i] == '\0';
}

std::string toBase64(const uint8_t *data, size_t len) {
    size_t outLen = 0;
    unsigned char buf[64];
    if (mbedtls_base64_encode(buf, sizeof(buf), &outLen, data, len) != 0) {
        return "";
    }
    return std::string(reinterpret_cast<const char *>(buf), outLen);
}

struct FdBioCtx {
    int fd = -1;
    TrafficBucket bucket = TrafficBucket::ObfsUnmatched;
};

int bioSend(void *ctx, const unsigned char *buf, size_t len) {
    auto *bio = static_cast<FdBioCtx *>(ctx);
    ssize_t n = ::send(bio->fd, buf, len, MSG_NOSIGNAL);
    if (n > 0) {
        TrafficProbe::instance().addUp(bio->bucket, static_cast<uint64_t>(n));
        return static_cast<int>(n);
    }
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
        return MBEDTLS_ERR_SSL_WANT_WRITE;
    }
    return MBEDTLS_ERR_SSL_INTERNAL_ERROR;
}

int bioRecv(void *ctx, unsigned char *buf, size_t len) {
    auto *bio = static_cast<FdBioCtx *>(ctx);
    ssize_t n = ::recv(bio->fd, buf, len, 0);
    if (n > 0) {
        TrafficProbe::instance().addDown(bio->bucket, static_cast<uint64_t>(n));
        return static_cast<int>(n);
    }
    if (n == 0) {
        return 0;
    }
    if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
        return MBEDTLS_ERR_SSL_WANT_READ;
    }
    return MBEDTLS_ERR_SSL_INTERNAL_ERROR;
}

} // namespace

int connectTcpSocket(const std::string &host,
                     uint16_t port,
                     const std::string &bindIfname,
                     int timeoutMs,
                     std::string &err) {
    char portBuf[16];
    std::snprintf(portBuf, sizeof(portBuf), "%u", static_cast<unsigned>(port));

    struct addrinfo hints{};
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_family = AF_UNSPEC;

    struct addrinfo *res = nullptr;
    const std::string cleanHost = stripIpv6Brackets(host);
    int gai = ::getaddrinfo(cleanHost.c_str(), portBuf, &hints, &res);
    if (gai != 0 || !res) {
        err = std::string("dns resolve failed: ") + gai_strerror(gai);
        return -1;
    }

    int connectedFd = -1;
    int lastErrno = 0;
    for (auto *ai = res; ai != nullptr; ai = ai->ai_next) {
        int fd = ::socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (fd < 0) {
            lastErrno = errno;
            continue;
        }
        if (!protectSocketFd(fd)) {
            lastErrno = EPERM;
            ::close(fd);
            continue;
        }
#ifdef SO_BINDTODEVICE
        if (!bindIfname.empty()) {
            ::setsockopt(fd, SOL_SOCKET, SO_BINDTODEVICE, bindIfname.c_str(),
                         static_cast<socklen_t>(bindIfname.size() + 1));
        }
#endif
        int one = 1;
        ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
        ::setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof(one));

        int flags = ::fcntl(fd, F_GETFL, 0);
        if (flags >= 0) ::fcntl(fd, F_SETFL, flags | O_NONBLOCK);

        int rc = ::connect(fd, ai->ai_addr, ai->ai_addrlen);
        if (rc == 0) {
            if (flags >= 0) ::fcntl(fd, F_SETFL, flags);
            setSocketTimeout(fd, timeoutMs);
            connectedFd = fd;
            break;
        }
        if (errno == EINPROGRESS) {
            struct pollfd pfd{};
            pfd.fd = fd;
            pfd.events = POLLOUT;
            int pr = ::poll(&pfd, 1, timeoutMs);
            if (pr > 0) {
                int soErr = 0;
                socklen_t slen = sizeof(soErr);
                if (::getsockopt(fd, SOL_SOCKET, SO_ERROR, &soErr, &slen) == 0 && soErr == 0) {
                    if (flags >= 0) ::fcntl(fd, F_SETFL, flags);
                    setSocketTimeout(fd, timeoutMs);
                    connectedFd = fd;
                    break;
                }
                lastErrno = soErr;
            } else {
                lastErrno = pr == 0 ? ETIMEDOUT : errno;
            }
        } else {
            lastErrno = errno;
        }
        ::close(fd);
    }
    ::freeaddrinfo(res);
    if (connectedFd < 0) {
        err = std::string("tcp connect failed: ") + std::strerror(lastErrno ? lastErrno : EHOSTUNREACH);
    }
    return connectedFd;
}

/* Keep BIO context attached inside OutboundStream::TlsState extension */
struct OutboundTlsCtx {
    OutboundStream::TlsState base;
    FdBioCtx bio;
};

OutboundStream::OutboundStream() = default;

OutboundStream::~OutboundStream() {
    close();
}

void OutboundStream::shutdown() {
    shuttingDown_.store(true);
    const int fd = fd_;
    if (fd >= 0) {
        ::shutdown(fd, SHUT_RDWR);
    }
}

void OutboundStream::close() {
    shuttingDown_.store(true);
    if (tls_) {
        auto *ext = reinterpret_cast<OutboundTlsCtx *>(tls_);
        // Only send TLS close_notify if we're closing cleanly (not after peer/shutdown abort).
        if (fd_ >= 0) {
            mbedtls_ssl_close_notify(&ext->base.ssl);
        }
        delete ext;
        tls_ = nullptr;
    }
    if (fd_ >= 0) {
        ::close(fd_);
        fd_ = -1;
        TrafficProbe::instance().decActive();
    }
    leftover_.clear();
    leftoverPos_ = 0;
    wsFrameRemaining_ = 0;
    wsFrameMasked_ = false;
    wsFrameMaskIdx_ = 0;
    httpChunkRemaining_ = 0;
    httpNeedCrlf_ = false;
    useChunked_ = false;
    useTls_ = false;
    eof_ = true;
}

bool OutboundStream::tcpConnect(const std::string &host, uint16_t port,
                                const std::string &bindIfname, int timeoutMs, std::string &err) {
    shuttingDown_.store(false);
    fd_ = connectTcpSocket(host, port, bindIfname, timeoutMs, err);
    if (fd_ < 0) return false;
    eof_ = false;
    TrafficProbe::instance().incActive();
    return true;
}

bool OutboundStream::tlsHandshake(const std::string &sni, bool allowInsecure, int /*timeoutMs*/, std::string &err) {
    ensurePsaInit();
    auto *ext = new OutboundTlsCtx();
    ext->bio.fd = fd_;
    ext->bio.bucket = bucket_;

    static const char kPers[] = "nekobox-native-cpp";
    int rc = mbedtls_ctr_drbg_seed(&ext->base.drbg, mbedtls_entropy_func, &ext->base.entropy,
                                    reinterpret_cast<const unsigned char *>(kPers), sizeof(kPers) - 1);
    if (rc != 0) {
        delete ext;
        err = "tls drbg seed failed";
        return false;
    }
    rc = mbedtls_ssl_config_defaults(&ext->base.conf, MBEDTLS_SSL_IS_CLIENT,
                                     MBEDTLS_SSL_TRANSPORT_STREAM, MBEDTLS_SSL_PRESET_DEFAULT);
    if (rc != 0) {
        delete ext;
        err = "tls config defaults failed";
        return false;
    }
    if (sni.find("__TLS12__:") == 0) {
        mbedtls_ssl_conf_max_tls_version(&ext->base.conf, MBEDTLS_SSL_VERSION_TLS1_2);
    }
    const std::string realSni = (sni.find("__TLS12__:") == 0) ? sni.substr(10) : sni;
    mbedtls_ssl_conf_rng(&ext->base.conf, mbedtls_ctr_drbg_random, &ext->base.drbg);

    if (allowInsecure) {
        mbedtls_ssl_conf_authmode(&ext->base.conf, MBEDTLS_SSL_VERIFY_NONE);
    } else {
        // Best-effort load system CA bundle paths available on Linux/OHOS.
        const char *caPaths[] = {
            "/etc/ssl/certs/cacert.pem",
            "/etc/security/certificates",
            nullptr
        };
        bool loaded = false;
        for (int i = 0; caPaths[i] != nullptr; ++i) {
            if (mbedtls_x509_crt_parse_file(&ext->base.cacert, caPaths[i]) == 0) {
                loaded = true;
                break;
            }
            if (mbedtls_x509_crt_parse_path(&ext->base.cacert, caPaths[i]) >= 0) {
                loaded = true;
                break;
            }
        }
        if (loaded) {
            mbedtls_ssl_conf_ca_chain(&ext->base.conf, &ext->base.cacert, nullptr);
            mbedtls_ssl_conf_authmode(&ext->base.conf, MBEDTLS_SSL_VERIFY_REQUIRED);
        } else {
            mbedtls_ssl_conf_authmode(&ext->base.conf, MBEDTLS_SSL_VERIFY_OPTIONAL);
        }
    }

    rc = mbedtls_ssl_setup(&ext->base.ssl, &ext->base.conf);
    if (rc != 0) {
        delete ext;
        err = "tls setup failed";
        return false;
    }
    if (!realSni.empty()) {
        mbedtls_ssl_set_hostname(&ext->base.ssl, realSni.c_str());
    }
    mbedtls_ssl_set_bio(&ext->base.ssl, &ext->bio, bioSend, bioRecv, nullptr);

    while ((rc = mbedtls_ssl_handshake(&ext->base.ssl)) != 0) {
        if (rc != MBEDTLS_ERR_SSL_WANT_READ && rc != MBEDTLS_ERR_SSL_WANT_WRITE) {
            char msg[48];
            std::snprintf(msg, sizeof(msg), "tls handshake failed: -0x%04x", -rc);
            delete ext;
            err = msg;
            return false;
        }
    }
    tls_ = reinterpret_cast<TlsState *>(ext);
    useTls_ = true;
    return true;
}

bool OutboundStream::rawWriteAll(const uint8_t *data, size_t len) {
    size_t sent = 0;
    while (sent < len) {
        if (useTls_ && tls_) {
            auto *ext = reinterpret_cast<OutboundTlsCtx *>(tls_);
            int n = mbedtls_ssl_write(&ext->base.ssl, data + sent, len - sent);
            if (n > 0) {
                sent += static_cast<size_t>(n);
                continue;
            }
            if (n == MBEDTLS_ERR_SSL_WANT_READ || n == MBEDTLS_ERR_SSL_WANT_WRITE) {
                if (shuttingDown_.load()) return false;
                continue;
            }
            return false;
        } else {
            ssize_t n = ::send(fd_, data + sent, len - sent, MSG_NOSIGNAL);
            if (n > 0) {
                TrafficProbe::instance().addUp(bucket_, static_cast<uint64_t>(n));
                sent += static_cast<size_t>(n);
                continue;
            }
            if (n < 0 && errno == EINTR) continue;
            return false;
        }
    }
    return true;
}

ssize_t OutboundStream::rawReadSome(uint8_t *buf, size_t cap) {
    if (leftoverPos_ < leftover_.size()) {
        size_t avail = leftover_.size() - leftoverPos_;
        size_t take = avail < cap ? avail : cap;
        std::memcpy(buf, leftover_.data() + leftoverPos_, take);
        leftoverPos_ += take;
        if (leftoverPos_ == leftover_.size()) {
            if (leftover_.capacity() > 32768) {
                std::vector<uint8_t>().swap(leftover_);
            } else {
                leftover_.clear();
            }
            leftoverPos_ = 0;
        }
        return static_cast<ssize_t>(take);
    }
    if (useTls_ && tls_) {
        auto *ext = reinterpret_cast<OutboundTlsCtx *>(tls_);
        for (;;) {
            int n = mbedtls_ssl_read(&ext->base.ssl, buf, cap);
            if (n > 0) return n;
            if (n == 0 || n == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY) return 0;
            if (n == MBEDTLS_ERR_SSL_WANT_READ || n == MBEDTLS_ERR_SSL_WANT_WRITE) {
                if (shuttingDown_.load()) return -1;
                continue;
            }
            return -1;
        }
    }
    for (;;) {
        ssize_t n = ::recv(fd_, buf, cap, 0);
        if (n > 0) {
            TrafficProbe::instance().addDown(bucket_, static_cast<uint64_t>(n));
            return n;
        }
        if (n == 0) return 0;
        if (errno == EINTR) continue;
        return -1;
    }
}

bool OutboundStream::rawReadExact(uint8_t *buf, size_t len) {
    size_t got = 0;
    while (got < len) {
        ssize_t n = rawReadSome(buf + got, len - got);
        if (n <= 0) return false;
        got += static_cast<size_t>(n);
    }
    return true;
}

bool OutboundStream::readHttpHeaders(std::string &headerOut, std::vector<uint8_t> &leftoverOut) {
    std::string acc;
    acc.reserve(512);
    uint8_t tmp[1024];
    while (acc.size() < 16384) {
        ssize_t n = rawReadSome(tmp, sizeof(tmp));
        if (n <= 0) return false;
        acc.append(reinterpret_cast<const char *>(tmp), static_cast<size_t>(n));
        auto pos = acc.find("\r\n\r\n");
        if (pos != std::string::npos) {
            headerOut = acc.substr(0, pos + 4);
            leftoverOut.assign(acc.begin() + static_cast<ptrdiff_t>(pos + 4), acc.end());
            return true;
        }
    }
    return false;
}

bool OutboundStream::wsHandshake(const OutboundConfig &ob, std::string &err) {
    uint8_t keyRaw[16];
    if (!randomBytes(keyRaw, sizeof(keyRaw))) {
        err = "ws random key failed";
        return false;
    }
    std::string wsKey = toBase64(keyRaw, sizeof(keyRaw));
    std::string host = formatHostHeader(ob.effectiveHost());
    std::string path = ob.path.empty() ? "/" : ob.path;
    std::string req;
    req.reserve(512);
    req += "GET " + path + " HTTP/1.1\r\n";
    req += "Host: " + host + "\r\n";
    req += "Upgrade: websocket\r\n";
    req += "Connection: Upgrade\r\n";
    req += "Sec-WebSocket-Key: " + wsKey + "\r\n";
    req += "Sec-WebSocket-Version: 13\r\n";
    std::string ua = ob.effectiveUserAgent();
    if (!ua.empty()) {
        req += "User-Agent: " + ua + "\r\n";
    }
    for (const auto &kv : ob.headers) {
        if (headerEqualsInsensitive(kv.first, "Host") ||
            headerEqualsInsensitive(kv.first, "User-Agent") ||
            headerEqualsInsensitive(kv.first, "Upgrade") ||
            headerEqualsInsensitive(kv.first, "Connection") ||
            headerEqualsInsensitive(kv.first, "Sec-WebSocket-Key") ||
            headerEqualsInsensitive(kv.first, "Sec-WebSocket-Version")) {
            continue;
        }
        req += kv.first + ": " + kv.second + "\r\n";
    }
    req += "\r\n";
    if (!rawWriteAll(reinterpret_cast<const uint8_t *>(req.data()), req.size())) {
        err = "ws upgrade send failed";
        return false;
    }
    std::string respHeaders;
    if (!readHttpHeaders(respHeaders, leftover_)) {
        err = "ws upgrade read failed";
        return false;
    }
    leftoverPos_ = 0;
    int status = parseHttpStatus(respHeaders);
    if (status != 101) {
        err = "ws upgrade rejected: HTTP " + std::to_string(status);
        return false;
    }
    return true;
}

bool OutboundStream::httpHandshake(const OutboundConfig &ob, std::string &err) {
    std::string method = ob.httpMethod.empty() ? "POST" : ob.httpMethod;
    std::string host = formatHostHeader(ob.effectiveHost());
    std::string path = ob.path.empty() ? "/" : ob.path;
    std::string req;
    req.reserve(512);
    req += method + " " + path + " HTTP/1.1\r\n";
    req += "Host: " + host + "\r\n";
    std::string ua = ob.effectiveUserAgent();
    if (!ua.empty()) {
        req += "User-Agent: " + ua + "\r\n";
    }
    req += "Connection: keep-alive\r\n";
    for (const auto &kv : ob.headers) {
        if (headerEqualsInsensitive(kv.first, "Host") ||
            headerEqualsInsensitive(kv.first, "User-Agent") ||
            headerEqualsInsensitive(kv.first, "Connection") ||
            headerEqualsInsensitive(kv.first, "Transfer-Encoding") ||
            headerEqualsInsensitive(kv.first, "Content-Length")) {
            continue;
        }
        req += kv.first + ": " + kv.second + "\r\n";
    }
    req += "\r\n";
    // Send HTTP request headers immediately; response headers are read lazily on first read.
    if (!rawWriteAll(reinterpret_cast<const uint8_t *>(req.data()), req.size())) {
        err = "http transport send failed";
        return false;
    }
    // Note: HTTP/1.1 VMess proxies respond with HTTP 200 (optionally chunked) once payload arrives.
    httpChunkRemaining_ = 0;
    httpNeedCrlf_ = false;
    useChunked_ = false; // detected when response header arrives
    leftover_.clear();
    leftoverPos_ = 0;
    return true;
}

bool OutboundStream::connect(const OutboundConfig &ob,
                             const std::string &bindIfname,
                             int timeoutMs,
                             std::string &err) {
    close();
    transport_ = ob.transport;
    const std::string serverHost = stripIpv6Brackets(ob.server);
    const std::string cleanSni = stripIpv6Brackets(ob.sni);
    // RFC 6066: never send an IPv4/IPv6 literal as TLS SNI when sni is omitted.
    const std::string sni = (!cleanSni.empty()) ? cleanSni : (isIpLiteral(serverHost) ? "" : serverHost);
    bucket_ = TrafficProbe::instance().classifyOutbound(ob);

    if (!tcpConnect(serverHost, ob.serverPort, bindIfname, timeoutMs, err)) {
        return false;
    }
    if (ob.tls) {
        const bool forceTls12 = isTls12OnlyEndpoint(serverHost, ob.serverPort);
        const std::string sniArg = forceTls12 ? ("__TLS12__:" + sni) : sni;
        if (!tlsHandshake(sniArg, ob.allowInsecure, timeoutMs, err)) {
            const bool fatalAlert = (err.find("-0x7780") != std::string::npos);
            if (!forceTls12 && fatalAlert) {
                // Retry once with TLS 1.2 max (some servers reject mbedTLS TLS 1.3 ClientHello with alert 40).
                close();
                if (!tcpConnect(serverHost, ob.serverPort, bindIfname, timeoutMs, err)) {
                    return false;
                }
                if (!tlsHandshake("__TLS12__:" + sni, ob.allowInsecure, timeoutMs, err)) {
                    close();
                    return false;
                }
                markTls12OnlyEndpoint(serverHost, ob.serverPort);
            } else {
                close();
                return false;
            }
        }
    }
    if (ob.transport == TransportType::Ws) {
        if (!wsHandshake(ob, err)) {
            close();
            return false;
        }
    } else if (ob.transport == TransportType::Http) {
        if (!httpHandshake(ob, err)) {
            close();
            return false;
        }
    }
    return true;
}

bool OutboundStream::connectDirect(const std::string &host,
                                   uint16_t port,
                                   const std::string &bindIfname,
                                   int timeoutMs,
                                   std::string &err) {
    close();
    transport_ = TransportType::Tcp;
    useTls_ = false;
    bucket_ = TrafficBucket::Direct;
    return tcpConnect(host, port, bindIfname, timeoutMs, err);
}

bool OutboundStream::wsWriteFrame(uint8_t opcode, const uint8_t *data, size_t len) {
    uint8_t mask[4];
    if (!randomBytes(mask, 4)) return false;

    std::vector<uint8_t> frame;
    frame.reserve(14 + len);
    frame.push_back(static_cast<uint8_t>(0x80 | (opcode & 0x0F)));
    if (len < 126) {
        frame.push_back(static_cast<uint8_t>(0x80 | len));
    } else if (len <= 65535) {
        frame.push_back(static_cast<uint8_t>(0x80 | 126));
        frame.push_back(static_cast<uint8_t>((len >> 8) & 0xFF));
        frame.push_back(static_cast<uint8_t>(len & 0xFF));
    } else {
        frame.push_back(static_cast<uint8_t>(0x80 | 127));
        for (int i = 7; i >= 0; --i) {
            frame.push_back(static_cast<uint8_t>((static_cast<uint64_t>(len) >> (i * 8)) & 0xFF));
        }
    }
    frame.insert(frame.end(), mask, mask + 4);
    for (size_t i = 0; i < len; ++i) {
        frame.push_back(static_cast<uint8_t>(data[i] ^ mask[i & 3]));
    }
    return rawWriteAll(frame.data(), frame.size());
}

ssize_t OutboundStream::wsReadPayload(uint8_t *buf, size_t cap) {
    while (wsFrameRemaining_ == 0) {
        uint8_t hdr[2];
        if (!rawReadExact(hdr, 2)) return 0;
        const uint8_t opcode = hdr[0] & 0x0F;
        wsFrameMasked_ = (hdr[1] & 0x80) != 0;
        uint64_t plen = hdr[1] & 0x7F;
        if (plen == 126) {
            uint8_t ext[2];
            if (!rawReadExact(ext, 2)) return -1;
            plen = (static_cast<uint64_t>(ext[0]) << 8) | ext[1];
        } else if (plen == 127) {
            uint8_t ext[8];
            if (!rawReadExact(ext, 8)) return -1;
            plen = 0;
            for (int i = 0; i < 8; ++i) plen = (plen << 8) | ext[i];
        }
        if (wsFrameMasked_) {
            if (!rawReadExact(wsFrameMask_, 4)) return -1;
            wsFrameMaskIdx_ = 0;
        }
        if (opcode == 0x08) { // Close
            return 0;
        }
        if (opcode == 0x09) { // Ping -> reply Pong
            std::vector<uint8_t> ping(static_cast<size_t>(plen));
            if (plen > 0 && !rawReadExact(ping.data(), ping.size())) return -1;
            if (wsFrameMasked_) {
                for (size_t i = 0; i < ping.size(); ++i) ping[i] ^= wsFrameMask_[i & 3];
            }
            wsWriteFrame(0x0A, ping.data(), ping.size());
            continue;
        }
        if (opcode == 0x0A) { // Pong -> ignore
            std::vector<uint8_t> skip(static_cast<size_t>(plen));
            if (plen > 0 && !rawReadExact(skip.data(), skip.size())) return -1;
            continue;
        }
        wsFrameRemaining_ = static_cast<size_t>(plen);
    }

    size_t want = wsFrameRemaining_ < cap ? wsFrameRemaining_ : cap;
    ssize_t n = rawReadSome(buf, want);
    if (n <= 0) return n;
    if (wsFrameMasked_) {
        for (ssize_t i = 0; i < n; ++i) {
            buf[i] ^= wsFrameMask_[wsFrameMaskIdx_ & 3];
            ++wsFrameMaskIdx_;
        }
    }
    wsFrameRemaining_ -= static_cast<size_t>(n);
    return n;
}

ssize_t OutboundStream::httpReadPayload(uint8_t *buf, size_t cap) {
    // First read consumes HTTP response headers once.
    if (!httpNeedCrlf_ && httpChunkRemaining_ == 0 && !useChunked_ && !eof_) {
        // Distinguish "headers not yet read" using leftover_.empty() check only once via a sentinel:
        // Wait: use chunked flag? Simpler: reuse wsFrameMasked_ as "httpHeadersDone".
        if (!wsFrameMasked_) {
            std::string respHeaders;
            if (!readHttpHeaders(respHeaders, leftover_)) return -1;
            leftoverPos_ = 0;
            int status = parseHttpStatus(respHeaders);
            if (status < 200 || status >= 300) return -1;
            // VMess/V2Ray TCP+HTTP obfuscation emits a fake "Transfer-Encoding: chunked"
            // header while streaming raw VMess AEAD bytes directly after \r\n\r\n.
            useChunked_ = false;
            wsFrameMasked_ = true;
        }
    }
    if (!useChunked_) {
        return rawReadSome(buf, cap);
    }
    if (httpChunkRemaining_ == 0) {
        if (httpNeedCrlf_) {
            uint8_t crlf[2];
            if (!rawReadExact(crlf, 2)) return -1;
            httpNeedCrlf_ = false;
        }
        std::string line;
        uint8_t c = 0;
        while (line.size() < 64) {
            if (!rawReadExact(&c, 1)) return 0;
            if (c == '\n') break;
            if (c != '\r') line.push_back(static_cast<char>(c));
        }
        unsigned long sz = std::strtoul(line.c_str(), nullptr, 16);
        if (sz == 0) return 0;
        httpChunkRemaining_ = static_cast<size_t>(sz);
    }
    size_t want = httpChunkRemaining_ < cap ? httpChunkRemaining_ : cap;
    ssize_t n = rawReadSome(buf, want);
    if (n <= 0) return n;
    httpChunkRemaining_ -= static_cast<size_t>(n);
    if (httpChunkRemaining_ == 0) httpNeedCrlf_ = true;
    return n;
}

bool OutboundStream::writeAll(const uint8_t *data, size_t len) {
    if (len == 0) return true;
    if (fd_ < 0) return false;
    if (transport_ == TransportType::Ws) {
        // Chunk large writes <= 16KB per WS frame for low peak memory.
        size_t off = 0;
        while (off < len) {
            size_t chunk = (len - off) > 16384 ? 16384 : (len - off);
            if (!wsWriteFrame(0x02, data + off, chunk)) return false;
            off += chunk;
        }
        return true;
    }
    return rawWriteAll(data, len);
}

ssize_t OutboundStream::readSome(uint8_t *buf, size_t cap) {
    if (fd_ < 0 || cap == 0) return -1;
    if (transport_ == TransportType::Ws) {
        return wsReadPayload(buf, cap);
    }
    if (transport_ == TransportType::Http) {
        return httpReadPayload(buf, cap);
    }
    return rawReadSome(buf, cap);
}

bool OutboundStream::readExact(uint8_t *buf, size_t len) {
    size_t got = 0;
    while (got < len) {
        ssize_t n = readSome(buf + got, len - got);
        if (n <= 0) return false;
        got += static_cast<size_t>(n);
    }
    return true;
}

} // namespace ncore
