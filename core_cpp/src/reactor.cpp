#include "hysteria2_client.hpp"
#include "reactor.hpp"
#include "traffic_probe.hpp"
#include "transport.hpp"
#include "vmess_client.hpp"

#if defined(__linux__) || defined(__OHOS__)

#include <arpa/inet.h>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstring>
#include <deque>
#include <fcntl.h>
#include <map>
#include <memory>
#include <mutex>
#include <net/if.h>
#include <poll.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <unistd.h>
#include <vector>

extern "C" {
#include "lwip/init.h"
#include "lwip/ip4_addr.h"
#include "lwip/ip6_addr.h"
#include "lwip/netif.h"
#include "lwip/pbuf.h"
#include "lwip/sys.h"
#include "lwip/tcp.h"
#include "lwip/timeouts.h"

u32_t sys_now(void) {
    struct timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<u32_t>(ts.tv_sec * 1000ULL + ts.tv_nsec / 1000000ULL);
}
}

namespace ncore {

namespace {

constexpr uint16_t kLocalListenPort = 18081;
constexpr uint32_t kFakePeerV4Host = 0xAC130001U; // 172.19.0.1
constexpr uint32_t kFakeSelfV4Host = 0xAC130002U; // 172.19.0.2
constexpr size_t kMaxTcpConns = 96;
constexpr int kConnectTimeoutMs = 8000;

uint16_t getBE16(const uint8_t *p) {
    return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) | p[1]);
}
void putBE16(uint8_t *p, uint16_t v) {
    p[0] = static_cast<uint8_t>((v >> 8) & 0xFF);
    p[1] = static_cast<uint8_t>(v & 0xFF);
}

uint32_t sum16(const uint8_t *data, size_t len, uint32_t sum) {
    size_t i = 0;
    while (i + 1 < len) {
        sum += (static_cast<uint32_t>(data[i]) << 8) | data[i + 1];
        i += 2;
    }
    if (i < len) {
        sum += static_cast<uint32_t>(data[i]) << 8;
    }
    return sum;
}

uint16_t foldChecksum(uint32_t sum) {
    while (sum >> 16) {
        sum = (sum & 0xFFFFU) + (sum >> 16);
    }
    return static_cast<uint16_t>(~sum & 0xFFFFU);
}

uint16_t ipv4HeaderChecksum(uint8_t *hdr, size_t ihl) {
    hdr[10] = 0;
    hdr[11] = 0;
    return foldChecksum(sum16(hdr, ihl, 0));
}

uint16_t l4ChecksumV4(const uint8_t src[4], const uint8_t dst[4], uint8_t proto, const uint8_t *seg, size_t segLen) {
    uint32_t sum = 0;
    sum = sum16(src, 4, sum);
    sum = sum16(dst, 4, sum);
    sum += proto;
    sum += static_cast<uint32_t>(segLen);
    sum = sum16(seg, segLen, sum);
    return foldChecksum(sum);
}

uint16_t l4ChecksumV6(const uint8_t src[16], const uint8_t dst[16], uint8_t proto, const uint8_t *seg, size_t segLen) {
    uint32_t sum = 0;
    sum = sum16(src, 16, sum);
    sum = sum16(dst, 16, sum);
    sum += static_cast<uint32_t>(segLen);
    sum += proto;
    sum = sum16(seg, segLen, sum);
    return foldChecksum(sum);
}

bool isPrivateV4(const uint8_t ip[4]) {
    if (ip[0] == 10 || ip[0] == 127 || ip[0] == 0) return true;
    if (ip[0] == 172 && ip[1] >= 16 && ip[1] <= 31) return true;
    if (ip[0] == 192 && ip[1] == 168) return true;
    if (ip[0] == 169 && ip[1] == 254) return true;
    return false;
}

bool isMulticastV4(const uint8_t ip[4]) {
    return ip[0] >= 224;
}

bool isPrivateV6(const uint8_t ip[16]) {
    if ((ip[0] & 0xFE) == 0xFC) return true; // fc00::/7
    if (ip[0] == 0xFE && (ip[1] & 0xC0) == 0x80) return true; // fe80::/10
    bool allZero = true;
    for (int i = 0; i < 15; ++i) if (ip[i] != 0) allZero = false;
    if (allZero && ip[15] == 1) return true; // ::1
    return false;
}

bool isMulticastV6(const uint8_t ip[16]) {
    return ip[0] == 0xFF;
}

struct FlowKey {
    bool isV6 = false;
    uint8_t srcIp[16]{};
    uint8_t dstIp[16]{};
    uint16_t srcPort = 0;
    uint16_t dstPort = 0;

    bool operator<(const FlowKey &o) const {
        if (isV6 != o.isV6) return isV6 < o.isV6;
        if (srcPort != o.srcPort) return srcPort < o.srcPort;
        if (dstPort != o.dstPort) return dstPort < o.dstPort;
        int c = std::memcmp(srcIp, o.srcIp, 16);
        if (c != 0) return c < 0;
        return std::memcmp(dstIp, o.dstIp, 16) < 0;
    }
};

struct ReactorCtx;

struct TcpSession {
    ReactorCtx *owner = nullptr;
    struct tcp_pcb *pcb = nullptr;
    uint16_t fakePort = 0;
    FlowKey origFlow;
    bool direct = false;

    std::atomic<bool> closed{false};
    std::atomic<bool> remoteDone{false};
    std::atomic<bool> workerDone{false};
    std::atomic<int> activeFd{-1};
    std::mutex hy2Mu;
    std::shared_ptr<Hy2StreamHandle> hy2Stream;

    /* Uplink: lwIP thread -> worker thread */
    std::mutex upMu;
    std::deque<std::vector<uint8_t>> upQueue;
    std::atomic<bool> upEof{false};
    int upWakeFd = -1;

    /* Downlink: worker thread -> lwIP thread */
    std::mutex downMu;
    std::deque<std::vector<uint8_t>> downQueue;
    size_t downFrontOff = 0;

    std::thread worker;
};

struct UdpNatEntry {
    FlowKey flow;
    std::chrono::steady_clock::time_point lastActive;
    std::atomic<bool> closed{false};
    std::atomic<bool> workerDone{false};
    std::atomic<int> activeFd{-1};
    std::mutex hy2Mu;
    std::shared_ptr<Hy2UdpHandle> hy2Udp;
    int directFd = -1;
    std::mutex sendMu;
    std::deque<std::vector<uint8_t>> pending;
    int wakeFd = -1;
    std::thread worker;
};

struct ReactorCtx {
    int tunFd = -1;
    int stopEventFd = -1;
    int dataEventFd = -1;
    CoreConfig cfg;
    OutboundConfig outbound;
    std::atomic<bool> *stopRequested = nullptr;
    Hysteria2Client hy2Client;

    struct netif tunNetif{};
    struct tcp_pcb *listenPcb = nullptr;

    uint16_t nextFakePort = 10000;
    std::map<FlowKey, uint16_t> flowToFake;
    std::map<uint16_t, FlowKey> fakeToFlow;
    std::map<uint16_t, std::shared_ptr<TcpSession>> tcpSessions;

    std::map<FlowKey, std::shared_ptr<UdpNatEntry>> udpTable;
    std::chrono::steady_clock::time_point lastUdpSweep = std::chrono::steady_clock::now();

    std::mutex tunWriteMu;

    void writeTunPacket(const uint8_t *pkt, size_t len) {
        if (tunFd < 0 || len == 0) return;
        std::lock_guard<std::mutex> lock(tunWriteMu);
        (void)::write(tunFd, pkt, len);
    }

    void notifyDataReady() {
        uint64_t one = 1;
        (void)::write(dataEventFd, &one, sizeof(one));
    }
};

void signalFd(int fd) {
    if (fd >= 0) {
        uint64_t one = 1;
        (void)::write(fd, &one, sizeof(one));
    }
}

void drainEventFd(int fd) {
    uint64_t v = 0;
    while (::read(fd, &v, sizeof(v)) > 0) {}
}

uint16_t allocFakePort(ReactorCtx *ctx, const FlowKey &flow) {
    auto it = ctx->flowToFake.find(flow);
    if (it != ctx->flowToFake.end()) return it->second;
    for (int tries = 0; tries < 50000; ++tries) {
        uint16_t p = ctx->nextFakePort++;
        if (ctx->nextFakePort >= 60000) ctx->nextFakePort = 10000;
        if (ctx->fakeToFlow.find(p) == ctx->fakeToFlow.end()) {
            ctx->flowToFake[flow] = p;
            ctx->fakeToFlow[p] = flow;
            return p;
        }
    }
    return 0;
}

void releaseFakePort(ReactorCtx *ctx, uint16_t fakePort) {
    auto it = ctx->fakeToFlow.find(fakePort);
    if (it != ctx->fakeToFlow.end()) {
        ctx->flowToFake.erase(it->second);
        ctx->fakeToFlow.erase(it);
    }
}

void buildTargetAddr(const FlowKey &flow, TargetAddr &dst) {
    dst.port = flow.dstPort;
    if (flow.isV6) {
        dst.type = TargetAddr::Type::IPv6;
        std::memcpy(dst.ip, flow.dstIp, 16);
    } else {
        dst.type = TargetAddr::Type::IPv4;
        std::memcpy(dst.ip, flow.dstIp, 4);
    }
}

void runTcpWorker(std::shared_ptr<TcpSession> s) {
    ReactorCtx *ctx = s->owner;
    TargetAddr dst;
    buildTargetAddr(s->origFlow, dst);

    std::string err;
    std::unique_ptr<OutboundStream> directStream;
    std::unique_ptr<VmessConn> vmessConn;
    std::shared_ptr<Hy2StreamHandle> hy2Stream;
    bool countedActive = false;

    if (s->direct) {
        char ipStr[INET6_ADDRSTRLEN]{};
        ::inet_ntop(s->origFlow.isV6 ? AF_INET6 : AF_INET, s->origFlow.dstIp, ipStr, sizeof(ipStr));
        directStream = std::make_unique<OutboundStream>();
        if (!directStream->connectDirect(ipStr, s->origFlow.dstPort, ctx->cfg.defaultInterface, kConnectTimeoutMs, err)) {
            s->remoteDone.store(true);
            s->workerDone.store(true);
            ctx->notifyDataReady();
            return;
        }
        s->activeFd.store(directStream->rawFd());
    } else if (ctx->outbound.type == "hysteria2") {
        hy2Stream = ctx->hy2Client.openTcp(dst, kConnectTimeoutMs, err);
        if (!hy2Stream) {
            s->remoteDone.store(true);
            s->workerDone.store(true);
            ctx->notifyDataReady();
            return;
        }
        {
            std::lock_guard<std::mutex> lk(s->hy2Mu);
            s->hy2Stream = hy2Stream;
        }
        TrafficProbe::instance().incActive();
        countedActive = true;
    } else {
        vmessConn = std::make_unique<VmessConn>();
        if (!vmessConn->openTcp(ctx->outbound, dst, ctx->cfg.defaultInterface, kConnectTimeoutMs, err)) {
            s->remoteDone.store(true);
            s->workerDone.store(true);
            ctx->notifyDataReady();
            return;
        }
        s->activeFd.store(vmessConn->rawFd());
    }

    // Spawn tiny uplink-writer loop? Better: single reader thread + uplink writer inside same session
    // using a lightweight paired thread only while connected (cleaned up before exit).
    std::atomic<bool> stopPump{false};
    std::thread reader([&]() {
        std::vector<uint8_t> chunk;
        while (!stopPump.load() && !s->closed.load()) {
            if (directStream) {
                chunk.resize(8192);
                ssize_t n = directStream->readSome(chunk.data(), chunk.size());
                if (n <= 0) break;
                chunk.resize(static_cast<size_t>(n));
            } else if (hy2Stream) {
                if (!hy2Stream->read(chunk)) break;
                if (chunk.empty()) continue;
            } else {
                if (!vmessConn->readChunk(chunk)) break;
                if (chunk.empty()) continue;
            }
            {
                std::lock_guard<std::mutex> lock(s->downMu);
                s->downQueue.push_back(std::move(chunk));
            }
            ctx->notifyDataReady();
        }
        s->remoteDone.store(true);
        signalFd(s->upWakeFd);
        ctx->notifyDataReady();
    });

    // Uplink pump on current worker thread (pure event-driven wait on upWakeFd; 60s safety net).
    while (!s->closed.load() && !s->remoteDone.load()) {
        std::vector<uint8_t> batch;
        bool hasData = false;
        {
            std::lock_guard<std::mutex> lock(s->upMu);
            if (!s->upQueue.empty()) {
                batch = std::move(s->upQueue.front());
                s->upQueue.pop_front();
                hasData = true;
            }
        }
        if (hasData) {
            bool ok = directStream
                ? directStream->writeAll(batch.data(), batch.size())
                : (hy2Stream
                    ? hy2Stream->write(batch.data(), batch.size())
                    : vmessConn->writePayload(batch.data(), batch.size()));
            if (!ok) break;
            continue;
        }
        if (s->upEof.load()) break;
        struct pollfd pfd{};
        pfd.fd = s->upWakeFd;
        pfd.events = POLLIN;
        (void)::poll(&pfd, 1, 60000);
        drainEventFd(s->upWakeFd);
    }

    stopPump.store(true);
    // Interrupt blocked recv/mbedtls_ssl_read/hy2Stream->read BEFORE joining reader (prevents hang & UAF).
    if (directStream) directStream->shutdown();
    if (vmessConn) vmessConn->shutdown();
    if (hy2Stream) hy2Stream->shutdown();
    if (reader.joinable()) reader.join();
    s->activeFd.store(-1);
    if (directStream) directStream->close();
    if (vmessConn) vmessConn->close();
    if (hy2Stream) {
        hy2Stream->close();
        std::lock_guard<std::mutex> lk(s->hy2Mu);
        s->hy2Stream.reset();
    }
    if (countedActive) TrafficProbe::instance().decActive();
    s->remoteDone.store(true);
    s->workerDone.store(true);
    ctx->notifyDataReady();
}

err_t onTcpRecv(void *arg, struct tcp_pcb *tpcb, struct pbuf *p, err_t err) {
    auto *raw = static_cast<TcpSession *>(arg);
    if (!raw) {
        if (p) pbuf_free(p);
        return ERR_OK;
    }
    if (p == nullptr || err != ERR_OK) {
        if (p) pbuf_free(p);
        raw->upEof.store(true);
        signalFd(raw->upWakeFd);
        return ERR_OK;
    }
    std::vector<uint8_t> buf(p->tot_len);
    pbuf_copy_partial(p, buf.data(), p->tot_len, 0);
    tcp_recved(tpcb, p->tot_len);
    pbuf_free(p);
    {
        std::lock_guard<std::mutex> lock(raw->upMu);
        raw->upQueue.push_back(std::move(buf));
    }
    signalFd(raw->upWakeFd);
    return ERR_OK;
}

void onTcpErr(void *arg, err_t /*err*/) {
    auto *raw = static_cast<TcpSession *>(arg);
    if (!raw) return;
    raw->pcb = nullptr;
    raw->closed.store(true);
    signalFd(raw->upWakeFd);
    if (raw->owner) raw->owner->notifyDataReady();
}

err_t onTcpAccept(void *arg, struct tcp_pcb *newPcb, err_t err) {
    if (err != ERR_OK || !newPcb) return ERR_VAL;
    auto *ctx = static_cast<ReactorCtx *>(arg);
    const uint16_t fakePort = newPcb->remote_port;
    auto it = ctx->fakeToFlow.find(fakePort);
    if (it == ctx->fakeToFlow.end() || ctx->tcpSessions.size() >= kMaxTcpConns) {
        tcp_abort(newPcb);
        return ERR_ABRT;
    }
    const FlowKey orig = it->second;
    const bool isDns = (orig.dstPort == 53);
    bool direct = (ctx->cfg.finalOutbound == "direct") ||
        (!isDns && ctx->cfg.bypassLan && (orig.isV6 ? isPrivateV6(orig.dstIp) : isPrivateV4(orig.dstIp)));

    auto s = std::make_shared<TcpSession>();
    s->owner = ctx;
    s->pcb = newPcb;
    s->fakePort = fakePort;
    s->origFlow = orig;
    s->direct = direct;
    s->upWakeFd = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);

    tcp_arg(newPcb, s.get());
    tcp_recv(newPcb, onTcpRecv);
    tcp_err(newPcb, onTcpErr);
    tcp_nagle_disable(newPcb);

    ctx->tcpSessions[fakePort] = s;
    s->worker = std::thread([s]() { runTcpWorker(s); });
    return ERR_OK;
}

void flushTcpSessions(ReactorCtx *ctx) {
    std::vector<uint16_t> toErase;
    for (auto &kv : ctx->tcpSessions) {
        auto &s = kv.second;
        if (s->pcb && !s->closed.load()) {
            std::lock_guard<std::mutex> lock(s->downMu);
            while (!s->downQueue.empty()) {
                auto &front = s->downQueue.front();
                size_t avail = front.size() - s->downFrontOff;
                u16_t sndBuf = tcp_sndbuf(s->pcb);
                if (sndBuf == 0) break;
                size_t sendLen = avail < sndBuf ? avail : sndBuf;
                err_t wr = tcp_write(s->pcb, front.data() + s->downFrontOff, static_cast<u16_t>(sendLen), TCP_WRITE_FLAG_COPY);
                if (wr != ERR_OK) break;
                s->downFrontOff += sendLen;
                if (s->downFrontOff >= front.size()) {
                    s->downQueue.pop_front();
                    s->downFrontOff = 0;
                }
            }
            tcp_output(s->pcb);
        }
        bool emptyDown = false;
        {
            std::lock_guard<std::mutex> lock(s->downMu);
            emptyDown = s->downQueue.empty();
        }
        if (s->closed.load() || (s->remoteDone.load() && emptyDown)) {
            if (s->pcb) {
                tcp_arg(s->pcb, nullptr);
                tcp_recv(s->pcb, nullptr);
                tcp_err(s->pcb, nullptr);
                tcp_close(s->pcb);
                s->pcb = nullptr;
            }
            s->closed.store(true);
            const int afd = s->activeFd.load();
            if (afd >= 0) ::shutdown(afd, SHUT_RDWR);
            {
                std::lock_guard<std::mutex> lk(s->hy2Mu);
                if (s->hy2Stream) s->hy2Stream->shutdown();
            }
            signalFd(s->upWakeFd);
            // Only join & erase once the worker has finished (never block the lwIP thread!).
            if (s->workerDone.load()) {
                toErase.push_back(kv.first);
            }
        }
    }
    for (uint16_t fp : toErase) {
        auto it = ctx->tcpSessions.find(fp);
        if (it != ctx->tcpSessions.end()) {
            auto s = it->second;
            if (s->worker.joinable()) s->worker.join();
            if (s->upWakeFd >= 0) ::close(s->upWakeFd);
            ctx->tcpSessions.erase(it);
        }
        releaseFakePort(ctx, fp);
    }
}

void writeUdpReplyToTun(ReactorCtx *ctx, const FlowKey &orig, const uint8_t *payload, size_t len) {
    if (!orig.isV6) {
        if (len > 65500) return;
        std::vector<uint8_t> pkt(20 + 8 + len);
        pkt[0] = 0x45; // IPv4, IHL=5
        putBE16(pkt.data() + 2, static_cast<uint16_t>(pkt.size()));
        pkt[8] = 64; // TTL
        pkt[9] = 17; // UDP
        std::memcpy(pkt.data() + 12, orig.dstIp, 4); // reply src = orig dst
        std::memcpy(pkt.data() + 16, orig.srcIp, 4); // reply dst = orig src
        putBE16(pkt.data() + 10, ipv4HeaderChecksum(pkt.data(), 20));
        putBE16(pkt.data() + 20, orig.dstPort);
        putBE16(pkt.data() + 22, orig.srcPort);
        putBE16(pkt.data() + 24, static_cast<uint16_t>(8 + len));
        putBE16(pkt.data() + 26, 0);
        if (len > 0) std::memcpy(pkt.data() + 28, payload, len);
        putBE16(pkt.data() + 26, l4ChecksumV4(pkt.data() + 12, pkt.data() + 16, 17, pkt.data() + 20, 8 + len));
        ctx->writeTunPacket(pkt.data(), pkt.size());
    } else {
        if (len > 65500) return;
        std::vector<uint8_t> pkt(40 + 8 + len);
        pkt[0] = 0x60;
        putBE16(pkt.data() + 4, static_cast<uint16_t>(8 + len));
        pkt[6] = 17; // UDP
        pkt[7] = 64;
        std::memcpy(pkt.data() + 8, orig.dstIp, 16);
        std::memcpy(pkt.data() + 24, orig.srcIp, 16);
        putBE16(pkt.data() + 40, orig.dstPort);
        putBE16(pkt.data() + 42, orig.srcPort);
        putBE16(pkt.data() + 44, static_cast<uint16_t>(8 + len));
        putBE16(pkt.data() + 46, 0);
        if (len > 0) std::memcpy(pkt.data() + 48, payload, len);
        putBE16(pkt.data() + 46, l4ChecksumV6(pkt.data() + 8, pkt.data() + 24, 17, pkt.data() + 40, 8 + len));
        ctx->writeTunPacket(pkt.data(), pkt.size());
    }
}

void runUdpWorker(ReactorCtx *ctx, std::shared_ptr<UdpNatEntry> entry) {
    const bool isDns = (entry->flow.dstPort == 53);
    // Never bypass DNS (even private-IP campus/router DNS) when proxying globally.
    const bool isDirect = (ctx->cfg.finalOutbound == "direct") ||
        (!isDns && ctx->cfg.bypassLan && (entry->flow.isV6 ? isPrivateV6(entry->flow.dstIp) : isPrivateV4(entry->flow.dstIp)));

    if (isDirect) {
        int fd = ::socket(entry->flow.isV6 ? AF_INET6 : AF_INET, SOCK_DGRAM, 0);
        if (fd < 0) return;
        if (!protectSocketFd(fd)) {
            ::close(fd);
            return;
        }
#ifdef SO_BINDTODEVICE
        if (!ctx->cfg.defaultInterface.empty()) {
            ::setsockopt(fd, SOL_SOCKET, SO_BINDTODEVICE, ctx->cfg.defaultInterface.c_str(),
                         static_cast<socklen_t>(ctx->cfg.defaultInterface.size() + 1));
        }
#endif
        struct sockaddr_storage ss{};
        socklen_t slen = 0;
        if (!entry->flow.isV6) {
            auto *sa = reinterpret_cast<struct sockaddr_in *>(&ss);
            sa->sin_family = AF_INET;
            sa->sin_port = htons(entry->flow.dstPort);
            std::memcpy(&sa->sin_addr, entry->flow.dstIp, 4);
            slen = sizeof(*sa);
        } else {
            auto *sa = reinterpret_cast<struct sockaddr_in6 *>(&ss);
            sa->sin6_family = AF_INET6;
            sa->sin6_port = htons(entry->flow.dstPort);
            std::memcpy(&sa->sin6_addr, entry->flow.dstIp, 16);
            slen = sizeof(*sa);
        }
        entry->directFd = fd;
        TrafficProbe::instance().incActive();
        std::vector<uint8_t> rxBuf(2048);
        while (!entry->closed.load()) {
            // Send queued packets
            for (;;) {
                std::vector<uint8_t> pkt;
                {
                    std::lock_guard<std::mutex> lock(entry->sendMu);
                    if (entry->pending.empty()) break;
                    pkt = std::move(entry->pending.front());
                    entry->pending.pop_front();
                }
                ssize_t sn = ::sendto(fd, pkt.data(), pkt.size(), 0, reinterpret_cast<struct sockaddr *>(&ss), slen);
                if (sn > 0) TrafficProbe::instance().addUp(TrafficBucket::Direct, static_cast<uint64_t>(sn));
            }
            struct pollfd pfds[2]{};
            pfds[0].fd = fd;
            pfds[0].events = POLLIN;
            pfds[1].fd = entry->wakeFd;
            pfds[1].events = POLLIN;
            int sr = ::poll(pfds, 2, 60000);
            if (sr > 0) {
                if (pfds[1].revents & POLLIN) drainEventFd(entry->wakeFd);
                if (pfds[0].revents & POLLIN) {
                    ssize_t rn = ::recv(fd, rxBuf.data(), rxBuf.size(), 0);
                    if (rn > 0) {
                        entry->lastActive = std::chrono::steady_clock::now();
                        TrafficProbe::instance().addDown(TrafficBucket::Direct, static_cast<uint64_t>(rn));
                        writeUdpReplyToTun(ctx, entry->flow, rxBuf.data(), static_cast<size_t>(rn));
                    }
                }
            }
        }
        ::close(fd);
        entry->directFd = -1;
        entry->workerDone.store(true);
        TrafficProbe::instance().decActive();
        return;
    }

    // Proxied UDP over VMess AEAD (cmd=0x02) — DNS port 53 routes to configured remoteDns if set
    TargetAddr dst;
    buildTargetAddr(entry->flow, dst);
    if (isDns && !ctx->cfg.remoteDns.empty()) {
        const std::string dnsHost = stripIpv6Brackets(ctx->cfg.remoteDns);
        struct in_addr v4{};
        struct in6_addr v6{};
        if (::inet_pton(AF_INET, dnsHost.c_str(), &v4) == 1) {
            dst.type = TargetAddr::Type::IPv4;
            std::memcpy(dst.ip, &v4, 4);
            dst.port = ctx->cfg.remoteDnsPort;
        } else if (::inet_pton(AF_INET6, dnsHost.c_str(), &v6) == 1) {
            dst.type = TargetAddr::Type::IPv6;
            std::memcpy(dst.ip, &v6, 16);
            dst.port = ctx->cfg.remoteDnsPort;
        }
    }
    if (ctx->outbound.type == "hysteria2") {
        std::string err;
        auto hy2Udp = ctx->hy2Client.openUdp(kConnectTimeoutMs, err);
        if (!hy2Udp) {
            entry->closed.store(true);
            entry->workerDone.store(true);
            return;
        }
        {
            std::lock_guard<std::mutex> lk(entry->hy2Mu);
            entry->hy2Udp = hy2Udp;
        }
        TrafficProbe::instance().incActive();
        std::atomic<bool> stopPump{false};
        std::thread reader([&]() {
            std::vector<uint8_t> chunk;
            while (!stopPump.load() && !entry->closed.load()) {
                if (hy2Udp->recv(chunk, 60000) && !chunk.empty()) {
                    entry->lastActive = std::chrono::steady_clock::now();
                    writeUdpReplyToTun(ctx, entry->flow, chunk.data(), chunk.size());
                }
            }
            entry->closed.store(true);
            signalFd(entry->wakeFd);
        });
        while (!entry->closed.load()) {
            std::vector<uint8_t> pkt;
            bool has = false;
            {
                std::lock_guard<std::mutex> lock(entry->sendMu);
                if (!entry->pending.empty()) {
                    pkt = std::move(entry->pending.front());
                    entry->pending.pop_front();
                    has = true;
                }
            }
            if (has) {
                if (!hy2Udp->send(dst, pkt.data(), pkt.size())) break;
                continue;
            }
            struct pollfd pfd{};
            pfd.fd = entry->wakeFd;
            pfd.events = POLLIN;
            (void)::poll(&pfd, 1, 60000);
            drainEventFd(entry->wakeFd);
        }
        stopPump.store(true);
        hy2Udp->close();
        if (reader.joinable()) reader.join();
        {
            std::lock_guard<std::mutex> lk(entry->hy2Mu);
            entry->hy2Udp.reset();
        }
        TrafficProbe::instance().decActive();
        entry->closed.store(true);
        entry->workerDone.store(true);
        return;
    }

    VmessConn conn;
    std::string err;
    if (!conn.openUdp(ctx->outbound, dst, ctx->cfg.defaultInterface, kConnectTimeoutMs, err)) {
        entry->closed.store(true);
        entry->workerDone.store(true);
        return;
    }
    entry->activeFd.store(conn.rawFd());

    std::atomic<bool> stopPump{false};
    std::thread reader([&]() {
        std::vector<uint8_t> chunk;
        while (!stopPump.load() && !entry->closed.load()) {
            if (!conn.readChunk(chunk)) break;
            if (!chunk.empty()) {
                entry->lastActive = std::chrono::steady_clock::now();
                writeUdpReplyToTun(ctx, entry->flow, chunk.data(), chunk.size());
            }
        }
        entry->closed.store(true);
        signalFd(entry->wakeFd);
    });

    while (!entry->closed.load()) {
        std::vector<uint8_t> pkt;
        bool has = false;
        {
            std::lock_guard<std::mutex> lock(entry->sendMu);
            if (!entry->pending.empty()) {
                pkt = std::move(entry->pending.front());
                entry->pending.pop_front();
                has = true;
            }
        }
        if (has) {
            if (!conn.writePayload(pkt.data(), pkt.size())) break;
            continue;
        }
        struct pollfd pfd{};
        pfd.fd = entry->wakeFd;
        pfd.events = POLLIN;
        (void)::poll(&pfd, 1, 60000);
        drainEventFd(entry->wakeFd);
    }
    stopPump.store(true);
    conn.shutdown();
    if (reader.joinable()) reader.join();
    entry->activeFd.store(-1);
    conn.close();
    entry->closed.store(true);
    entry->workerDone.store(true);
}

void sweepUdpTable(ReactorCtx *ctx) {
    const auto now = std::chrono::steady_clock::now();
    if (now - ctx->lastUdpSweep < std::chrono::seconds(5)) return;
    ctx->lastUdpSweep = now;
    const auto maxIdle = std::chrono::seconds(ctx->cfg.udpTimeoutSec);
    std::vector<FlowKey> expired;
    for (auto &kv : ctx->udpTable) {
        if (kv.second->closed.load() || (now - kv.second->lastActive) > maxIdle) {
            kv.second->closed.store(true);
            const int afd = kv.second->activeFd.load();
            if (afd >= 0) ::shutdown(afd, SHUT_RDWR);
            {
                std::lock_guard<std::mutex> lk(kv.second->hy2Mu);
                if (kv.second->hy2Udp) kv.second->hy2Udp->close();
            }
            signalFd(kv.second->wakeFd);
            if (kv.second->workerDone.load()) {
                expired.push_back(kv.first);
            }
        }
    }
    for (const auto &k : expired) {
        auto it = ctx->udpTable.find(k);
        if (it != ctx->udpTable.end()) {
            if (it->second->worker.joinable()) it->second->worker.join();
            if (it->second->wakeFd >= 0) ::close(it->second->wakeFd);
            ctx->udpTable.erase(it);
        }
    }
}

/* Replies with empty NOERROR to IPv6 AAAA (qtype=28) DNS queries when IPv6 is disabled,
 * so native apps immediately use IPv4 through the proxy Host instead of stalling on IPv6. */
bool tryReplyEmptyAAAA(ReactorCtx *ctx, const FlowKey &flow, const uint8_t *payload, size_t len) {
    if (ctx->cfg.ipv6Enabled || flow.dstPort != 53 || len < 17) return false;
    // Standard query only: QR=0, OPCODE=0, QDCOUNT=1
    if ((payload[2] & 0xF8) != 0) return false;
    if (getBE16(payload + 4) != 1) return false;
    size_t off = 12;
    for (int depth = 0; depth < 128 && off < len; ++depth) {
        uint8_t lab = payload[off++];
        if (lab == 0) break;
        if ((lab & 0xC0) != 0) return false; // compressed QNAME unexpected in query
        if (off + lab > len) return false;
        off += lab;
    }
    if (off + 4 > len) return false;
    const uint16_t qtype = getBE16(payload + off);
    const uint16_t qclass = getBE16(payload + off + 2);
    if (qtype != 28 || qclass != 1) return false; // 28 = AAAA, 1 = IN
    const size_t qend = off + 4;
    std::vector<uint8_t> resp(payload, payload + qend);
    resp[2] = static_cast<uint8_t>(0x80 | (payload[2] & 0x01)); // QR=1, keep RD
    resp[3] = 0x80; // RA=1, RCODE=0 (NOERROR)
    putBE16(resp.data() + 4, 1); // QDCOUNT=1
    putBE16(resp.data() + 6, 0); // ANCOUNT=0
    putBE16(resp.data() + 8, 0); // NSCOUNT=0
    putBE16(resp.data() + 10, 0); // ARCOUNT=0
    writeUdpReplyToTun(ctx, flow, resp.data(), resp.size());
    return true;
}

/* Replies with ICMPv6 Destination Unreachable (Type 1, Code 1: administratively prohibited)
 * so apps immediately fall back to IPv4 with zero timeout stall and zero IPv6 leak. */
void writeIcmpv6UnreachableToTun(ReactorCtx *ctx, const uint8_t *origPkt, size_t origLen) {
    if (origLen < 40) return;
    const size_t quoteLen = origLen > 1232 ? 1232 : origLen; // keep total <= 1280 IPv6 min MTU
    const size_t icmpLen = 8 + quoteLen;
    std::vector<uint8_t> pkt(40 + icmpLen, 0);
    pkt[0] = 0x60; // IPv6
    putBE16(pkt.data() + 4, static_cast<uint16_t>(icmpLen));
    pkt[6] = 58; // ICMPv6
    pkt[7] = 64; // Hop Limit
    // src = original dst (or local VPN v6 if dst unspecified), dst = original src
    std::memcpy(pkt.data() + 8, origPkt + 24, 16);
    std::memcpy(pkt.data() + 24, origPkt + 8, 16);
    pkt[40] = 1; // Type: Destination Unreachable
    pkt[41] = 1; // Code: Communication administratively prohibited
    std::memcpy(pkt.data() + 48, origPkt, quoteLen);
    putBE16(pkt.data() + 42, l4ChecksumV6(pkt.data() + 8, pkt.data() + 24, 58, pkt.data() + 40, icmpLen));
    ctx->writeTunPacket(pkt.data(), pkt.size());
}

void handleUdpFromTun(ReactorCtx *ctx, const FlowKey &flow, const uint8_t *payload, size_t len) {
    if (flow.isV6 ? isMulticastV6(flow.dstIp) : isMulticastV4(flow.dstIp)) return;
    if (tryReplyEmptyAAAA(ctx, flow, payload, len)) return;
    auto it = ctx->udpTable.find(flow);
    if (it == ctx->udpTable.end()) {
        if (ctx->udpTable.size() >= ctx->cfg.udpNatMax) {
            return; // bounded memory cap
        }
        auto entry = std::make_shared<UdpNatEntry>();
        entry->flow = flow;
        entry->lastActive = std::chrono::steady_clock::now();
        entry->wakeFd = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
        entry->pending.emplace_back(payload, payload + len);
        ctx->udpTable[flow] = entry;
        entry->worker = std::thread([ctx, entry]() { runUdpWorker(ctx, entry); });
        return;
    }
    auto &entry = it->second;
    entry->lastActive = std::chrono::steady_clock::now();
    {
        std::lock_guard<std::mutex> lock(entry->sendMu);
        if (entry->pending.size() < 64) {
            entry->pending.emplace_back(payload, payload + len);
        }
    }
    signalFd(entry->wakeFd);
}

/* Rewrites lwIP egress packet (fake src/dst) back to original tuple and writes to TUN. */
err_t netifOutputV4(struct netif *netif, struct pbuf *p, const ip4_addr_t * /*ipaddr*/) {
    auto *ctx = static_cast<ReactorCtx *>(netif->state);
    std::vector<uint8_t> pkt(p->tot_len);
    pbuf_copy_partial(p, pkt.data(), p->tot_len, 0);
    if (pkt.size() < 40 || (pkt[0] >> 4) != 4) return ERR_OK;
    const size_t ihl = static_cast<size_t>(pkt[0] & 0x0F) * 4;
    if (pkt[9] == 6 && pkt.size() >= ihl + 20) {
        const uint16_t fakePort = getBE16(pkt.data() + ihl + 2);
        auto it = ctx->fakeToFlow.find(fakePort);
        if (it == ctx->fakeToFlow.end()) return ERR_OK;
        const FlowKey &orig = it->second;
        std::memcpy(pkt.data() + 12, orig.dstIp, 4); // src = original destination
        std::memcpy(pkt.data() + 16, orig.srcIp, 4); // dst = original client
        putBE16(pkt.data() + ihl, orig.dstPort);
        putBE16(pkt.data() + ihl + 2, orig.srcPort);
        putBE16(pkt.data() + 10, ipv4HeaderChecksum(pkt.data(), ihl));
        putBE16(pkt.data() + ihl + 16, 0);
        putBE16(pkt.data() + ihl + 16, l4ChecksumV4(pkt.data() + 12, pkt.data() + 16, 6, pkt.data() + ihl, pkt.size() - ihl));
        ctx->writeTunPacket(pkt.data(), pkt.size());
    }
    return ERR_OK;
}

err_t netifOutputV6(struct netif *netif, struct pbuf *p, const ip6_addr_t * /*ipaddr*/) {
    auto *ctx = static_cast<ReactorCtx *>(netif->state);
    std::vector<uint8_t> pkt(p->tot_len);
    pbuf_copy_partial(p, pkt.data(), p->tot_len, 0);
    if (pkt.size() < 60 || (pkt[0] >> 4) != 6) return ERR_OK;
    if (pkt[6] == 6) {
        const uint16_t fakePort = getBE16(pkt.data() + 40 + 2);
        auto it = ctx->fakeToFlow.find(fakePort);
        if (it == ctx->fakeToFlow.end()) return ERR_OK;
        const FlowKey &orig = it->second;
        std::memcpy(pkt.data() + 8, orig.dstIp, 16);
        std::memcpy(pkt.data() + 24, orig.srcIp, 16);
        putBE16(pkt.data() + 40, orig.dstPort);
        putBE16(pkt.data() + 42, orig.srcPort);
        putBE16(pkt.data() + 40 + 16, 0);
        putBE16(pkt.data() + 40 + 16, l4ChecksumV6(pkt.data() + 8, pkt.data() + 24, 6, pkt.data() + 40, pkt.size() - 40));
        ctx->writeTunPacket(pkt.data(), pkt.size());
    }
    return ERR_OK;
}

err_t initTunNetif(struct netif *netif) {
    netif->name[0] = 't';
    netif->name[1] = 'n';
    netif->output = netifOutputV4;
    netif->output_ip6 = netifOutputV6;
    netif->mtu = 1400;
    netif->flags = NETIF_FLAG_UP | NETIF_FLAG_LINK_UP;
    return ERR_OK;
}

void handleTunPacket(ReactorCtx *ctx, uint8_t *pkt, size_t len) {
    if (len < 20) return;
    const uint8_t ver = pkt[0] >> 4;
    if (ver == 4) {
        const size_t ihl = static_cast<size_t>(pkt[0] & 0x0F) * 4;
        if (ihl < 20 || len < ihl) return;
        const uint8_t proto = pkt[9];
        if (isMulticastV4(pkt + 16)) return;

        if (proto == 17 && len >= ihl + 8) {
            FlowKey f;
            f.isV6 = false;
            std::memcpy(f.srcIp, pkt + 12, 4);
            std::memcpy(f.dstIp, pkt + 16, 4);
            f.srcPort = getBE16(pkt + ihl);
            f.dstPort = getBE16(pkt + ihl + 2);
            handleUdpFromTun(ctx, f, pkt + ihl + 8, len - ihl - 8);
            return;
        }
        if (proto == 6 && len >= ihl + 20) {
            FlowKey f;
            f.isV6 = false;
            std::memcpy(f.srcIp, pkt + 12, 4);
            std::memcpy(f.dstIp, pkt + 16, 4);
            f.srcPort = getBE16(pkt + ihl);
            f.dstPort = getBE16(pkt + ihl + 2);
            uint16_t fakePort = allocFakePort(ctx, f);
            if (fakePort == 0) return;

            // Rewrite to 172.19.0.1:fakePort -> 172.19.0.2:kLocalListenPort for unmodified lwIP.
            uint32_t srcNet = htonl(kFakePeerV4Host);
            uint32_t dstNet = htonl(kFakeSelfV4Host);
            std::memcpy(pkt + 12, &srcNet, 4);
            std::memcpy(pkt + 16, &dstNet, 4);
            putBE16(pkt + ihl, fakePort);
            putBE16(pkt + ihl + 2, kLocalListenPort);
            putBE16(pkt + 10, ipv4HeaderChecksum(pkt, ihl));
            putBE16(pkt + ihl + 16, 0);
            putBE16(pkt + ihl + 16, l4ChecksumV4(pkt + 12, pkt + 16, 6, pkt + ihl, len - ihl));

            struct pbuf *p = pbuf_alloc(PBUF_RAW, static_cast<u16_t>(len), PBUF_POOL);
            if (!p) return;
            pbuf_take(p, pkt, static_cast<u16_t>(len));
            if (ctx->tunNetif.input(p, &ctx->tunNetif) != ERR_OK) {
                pbuf_free(p);
            }
        }
    } else if (ver == 6 && len >= 40) {
        const uint8_t proto = pkt[6];
        if (!ctx->cfg.ipv6Enabled) {
            // Trap IPv6 inside TUN (zero leak) and send immediate ICMPv6 unreachable
            // for TCP/UDP so native apps instantly fall back to IPv4 without hanging.
            if ((proto == 6 || proto == 17) && !isMulticastV6(pkt + 24)) {
                writeIcmpv6UnreachableToTun(ctx, pkt, len);
            }
            return;
        }
        if (isMulticastV6(pkt + 24)) return;

        if (proto == 17 && len >= 48) {
            FlowKey f;
            f.isV6 = true;
            std::memcpy(f.srcIp, pkt + 8, 16);
            std::memcpy(f.dstIp, pkt + 24, 16);
            f.srcPort = getBE16(pkt + 40);
            f.dstPort = getBE16(pkt + 42);
            handleUdpFromTun(ctx, f, pkt + 48, len - 48);
            return;
        }
        if (proto == 6 && len >= 60) {
            FlowKey f;
            f.isV6 = true;
            std::memcpy(f.srcIp, pkt + 8, 16);
            std::memcpy(f.dstIp, pkt + 24, 16);
            f.srcPort = getBE16(pkt + 40);
            f.dstPort = getBE16(pkt + 42);
            uint16_t fakePort = allocFakePort(ctx, f);
            if (fakePort == 0) return;

            static const uint8_t kPeerV6[16] = {0xfd,0xfe,0xdc,0xba,0x98,0x76,0,0,0,0,0,0,0,0,0,1};
            static const uint8_t kSelfV6[16] = {0xfd,0xfe,0xdc,0xba,0x98,0x76,0,0,0,0,0,0,0,0,0,2};
            std::memcpy(pkt + 8, kPeerV6, 16);
            std::memcpy(pkt + 24, kSelfV6, 16);
            putBE16(pkt + 40, fakePort);
            putBE16(pkt + 42, kLocalListenPort);
            putBE16(pkt + 40 + 16, 0);
            putBE16(pkt + 40 + 16, l4ChecksumV6(pkt + 8, pkt + 24, 6, pkt + 40, len - 40));

            struct pbuf *p = pbuf_alloc(PBUF_RAW, static_cast<u16_t>(len), PBUF_POOL);
            if (!p) return;
            pbuf_take(p, pkt, static_cast<u16_t>(len));
            if (ctx->tunNetif.input(p, &ctx->tunNetif) != ERR_OK) {
                pbuf_free(p);
            }
        }
    }
}

} // namespace

bool TunReactor::start(int tunFd, const CoreConfig &cfg, std::string &err) {
    // Ignore SIGPIPE process-wide so writing to a closed TUN/socket fd returns EPIPE
    // instead of silently terminating the :vpn process (leaving UI stuck "connected").
    ::signal(SIGPIPE, SIG_IGN);
    if (running_.load()) {
        err = "native-cpp core already running";
        return false;
    }
    if (tunFd < 0) {
        err = "invalid tun fd";
        return false;
    }
    const OutboundConfig *ob = cfg.resolveActiveOutbound(cfg.finalOutbound);
    if (!ob) {
        err = "active outbound not found: " + cfg.finalOutbound;
        return false;
    }
    if (ob->type != "vmess" && ob->type != "hysteria2" && ob->type != "direct") {
        err = "unsupported active outbound type: " + ob->type;
        return false;
    }
    stopEventFd_ = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (stopEventFd_ < 0) {
        err = "eventfd creation failed";
        return false;
    }

    tunFd_ = tunFd;
    cfg_ = cfg;
    activeOutbound_ = *ob;
    stopRequested_.store(false);
    running_.store(true);

    // Ensure TUN fd is non-blocking for epoll.
    int flags = ::fcntl(tunFd_, F_GETFL, 0);
    if (flags >= 0) ::fcntl(tunFd_, F_SETFL, flags | O_NONBLOCK);

    loopThread_ = std::thread(&TunReactor::runLoop, this);
    return true;
}

void TunReactor::stop() {
    if (!running_.load()) return;
    stopRequested_.store(true);
    signalFd(stopEventFd_);
    if (loopThread_.joinable()) {
        loopThread_.join();
    }
    if (stopEventFd_ >= 0) {
        ::close(stopEventFd_);
        stopEventFd_ = -1;
    }
    running_.store(false);
}

void TunReactor::runLoop() {
    static std::once_flag lwipInitOnce;
    std::call_once(lwipInitOnce, []() { lwip_init(); });

    ReactorCtx ctx;
    ctx.tunFd = tunFd_;
    ctx.stopEventFd = stopEventFd_;
    ctx.dataEventFd = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    ctx.cfg = cfg_;
    ctx.outbound = activeOutbound_;
    ctx.stopRequested = &stopRequested_;
    if (ctx.outbound.type == "hysteria2") {
        ctx.hy2Client.configure(ctx.outbound, ctx.cfg.defaultInterface);
    }

    ip4_addr_t ipaddr, netmask, gw;
    IP4_ADDR(&ipaddr, 172, 19, 0, 2);
    IP4_ADDR(&netmask, 255, 255, 255, 252);
    IP4_ADDR(&gw, 172, 19, 0, 1);

    netif_add(&ctx.tunNetif, &ipaddr, &netmask, &gw, &ctx, initTunNetif, ip_input);
    ctx.tunNetif.mtu = static_cast<u16_t>(cfg_.mtu);
    ip6_addr_t self6;
    ip6addr_aton("fdfe:dcba:9876::2", &self6);
    netif_ip6_addr_set(&ctx.tunNetif, 0, &self6);
    netif_ip6_addr_set_state(&ctx.tunNetif, 0, IP6_ADDR_PREFERRED);
    netif_set_default(&ctx.tunNetif);
    netif_set_up(&ctx.tunNetif);
    netif_set_link_up(&ctx.tunNetif);

    struct tcp_pcb *rawListen = tcp_new_ip_type(IPADDR_TYPE_ANY);
    if (rawListen && tcp_bind(rawListen, IP_ANY_TYPE, kLocalListenPort) == ERR_OK) {
        ctx.listenPcb = tcp_listen(rawListen);
        if (ctx.listenPcb) {
            tcp_arg(ctx.listenPcb, &ctx);
            tcp_accept(ctx.listenPcb, onTcpAccept);
        }
    }

    int epfd = ::epoll_create1(EPOLL_CLOEXEC);
    auto addFd = [epfd](int fd) {
        struct epoll_event ev{};
        ev.events = EPOLLIN;
        ev.data.fd = fd;
        ::epoll_ctl(epfd, EPOLL_CTL_ADD, fd, &ev);
    };
    addFd(tunFd_);
    addFd(stopEventFd_);
    addFd(ctx.dataEventFd);

    std::vector<uint8_t> pktBuf(cfg_.mtu + 128);
    struct epoll_event events[16];

    while (!stopRequested_.load()) {
        uint32_t waitMs = sys_timeouts_sleeptime();
        if (ctx.tcpSessions.empty() && ctx.udpTable.empty()) {
            // Truly idle: sleep longer to minimize CPU wakeups / power!
            waitMs = 60000;
        } else if (waitMs > 5000) {
            // Honor lwIP's real timer deadline up to 5s (TUN packets / dataEventFd wake instantly).
            waitMs = 5000;
        }
        int n = ::epoll_wait(epfd, events, 16, static_cast<int>(waitMs));
        if (stopRequested_.load()) break;

        for (int i = 0; i < n; ++i) {
            int fd = events[i].data.fd;
            if (fd == stopEventFd_) {
                drainEventFd(stopEventFd_);
                break;
            }
            if (fd == ctx.dataEventFd) {
                drainEventFd(ctx.dataEventFd);
                flushTcpSessions(&ctx);
                continue;
            }
            if (fd == tunFd_) {
                for (int budget = 0; budget < 32; ++budget) {
                    ssize_t r = ::read(tunFd_, pktBuf.data(), pktBuf.size());
                    if (r <= 0) break;
                    handleTunPacket(&ctx, pktBuf.data(), static_cast<size_t>(r));
                }
            }
        }
        sys_check_timeouts();
        flushTcpSessions(&ctx);
        sweepUdpTable(&ctx);
    }

    // Graceful teardown: close all active TCP & UDP sessions cleanly.
    for (auto &kv : ctx.tcpSessions) {
        kv.second->closed.store(true);
        signalFd(kv.second->upWakeFd);
        if (kv.second->pcb) {
            tcp_abort(kv.second->pcb);
            kv.second->pcb = nullptr;
        }
    }
    for (auto &kv : ctx.tcpSessions) {
        if (kv.second->worker.joinable()) kv.second->worker.join();
        if (kv.second->upWakeFd >= 0) ::close(kv.second->upWakeFd);
    }
    ctx.tcpSessions.clear();

    for (auto &kv : ctx.udpTable) {
        kv.second->closed.store(true);
        signalFd(kv.second->wakeFd);
    }
    for (auto &kv : ctx.udpTable) {
        if (kv.second->worker.joinable()) kv.second->worker.join();
        if (kv.second->wakeFd >= 0) ::close(kv.second->wakeFd);
    }
    ctx.udpTable.clear();
    ctx.hy2Client.stop();

    if (ctx.listenPcb) {
        tcp_close(ctx.listenPcb);
        ctx.listenPcb = nullptr;
    }
    netif_remove(&ctx.tunNetif);
    if (ctx.dataEventFd >= 0) ::close(ctx.dataEventFd);
    if (epfd >= 0) ::close(epfd);
}

} // namespace ncore

#else /* non-Linux host stub (unit tests only) */

namespace ncore {
bool TunReactor::start(int, const CoreConfig &, std::string &err) {
    err = "TunReactor requires Linux/OHOS epoll";
    return false;
}
void TunReactor::stop() { running_.store(false); }
void TunReactor::runLoop() {}
} // namespace ncore

#endif
