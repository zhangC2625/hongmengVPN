#include "native_core.h"

#include "config.hpp"
#include "hysteria2_client.hpp"
#include "json_mini.hpp"
#include "mem_stats.hpp"
#include "reactor.hpp"
#include "traffic_probe.hpp"
#include "vmess_client.hpp"

#include <arpa/inet.h>
#include <mbedtls/ctr_drbg.h>
#include <mbedtls/entropy.h>
#include <mbedtls/ssl.h>
#include <mbedtls/x509_crt.h>
#include <psa/crypto.h>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <mutex>
#include <set>
#include <string>
#include <vector>

namespace {

std::mutex g_coreMu;
int g_tunFd = -1;
ncore::TunReactor g_reactor;

std::mutex g_testMu;
bool g_testActive = false;
ncore::CoreConfig g_testCfg;
std::string g_testBindIfname;
std::string g_testV3Id;
std::set<std::string> g_testTombstones;
uint64_t g_testV3Probes = 0;
std::string g_testV3LastTag;
int64_t g_testV3StartedAt = 0;

char *dupCStr(const std::string &s) {
    char *p = static_cast<char *>(std::malloc(s.size() + 1));
    if (p) {
        std::memcpy(p, s.c_str(), s.size() + 1);
    }
    return p;
}

bool parseHttpUrl(const std::string &url, std::string &host, uint16_t &port, std::string &path, bool &isTls) {
    std::string rest = url;
    isTls = false;
    port = 80;
    if (rest.rfind("http://", 0) == 0) {
        rest = rest.substr(7);
    } else if (rest.rfind("https://", 0) == 0) {
        rest = rest.substr(8);
        isTls = true;
        port = 443;
    } else {
        return false;
    }
    auto slash = rest.find('/');
    std::string authority = slash == std::string::npos ? rest : rest.substr(0, slash);
    path = slash == std::string::npos ? "/" : rest.substr(slash);
    if (authority.empty()) return false;
    if (authority.front() == '[') {
        auto rb = authority.find(']');
        if (rb == std::string::npos || rb <= 1) return false;
        host = authority.substr(1, rb - 1);
        if (rb + 1 < authority.size()) {
            if (authority[rb + 1] != ':') return false;
            long p = std::strtol(authority.substr(rb + 2).c_str(), nullptr, 10);
            if (p < 1 || p > 65535) return false;
            port = static_cast<uint16_t>(p);
        }
        return !host.empty();
    }
    auto colon = authority.rfind(':');
    if (colon != std::string::npos) {
        host = authority.substr(0, colon);
        long p = std::strtol(authority.substr(colon + 1).c_str(), nullptr, 10);
        if (p < 1 || p > 65535) return false;
        port = static_cast<uint16_t>(p);
    } else {
        host = authority;
    }
    return !host.empty();
}

struct ProbeBioCtx {
    std::function<bool(const uint8_t *, size_t)> sendFn;
    std::function<bool(std::vector<uint8_t> &)> recvChunkFn;
    std::vector<uint8_t> leftover;
    size_t pos = 0;
};

int probeBioSend(void *ctx, const unsigned char *buf, size_t len) {
    auto *b = static_cast<ProbeBioCtx *>(ctx);
    return b->sendFn(buf, len) ? static_cast<int>(len) : MBEDTLS_ERR_SSL_INTERNAL_ERROR;
}

int probeBioRecv(void *ctx, unsigned char *buf, size_t len) {
    auto *b = static_cast<ProbeBioCtx *>(ctx);
    if (b->pos >= b->leftover.size()) {
        b->leftover.clear();
        b->pos = 0;
        if (!b->recvChunkFn(b->leftover) || b->leftover.empty()) {
            return 0;
        }
    }
    size_t avail = b->leftover.size() - b->pos;
    size_t take = avail < len ? avail : len;
    std::memcpy(buf, b->leftover.data() + b->pos, take);
    b->pos += take;
    return static_cast<int>(take);
}

bool runProbeHttpExchange(bool isTls,
                          const std::string &sniHost,
                          const std::string &req,
                          std::function<bool(const uint8_t *, size_t)> sendFn,
                          std::function<bool(std::vector<uint8_t> &)> recvChunkFn,
                          std::vector<uint8_t> &respOut,
                          std::string &errOut) {
    if (!isTls) {
        if (!sendFn(reinterpret_cast<const uint8_t *>(req.data()), req.size())) {
            errOut = "send failed";
            return false;
        }
        if (!recvChunkFn(respOut) || respOut.empty()) {
            errOut = "read failed";
            return false;
        }
        return true;
    }
    static std::once_flag psaOnce;
    std::call_once(psaOnce, []() { (void)psa_crypto_init(); });

    ProbeBioCtx bio{std::move(sendFn), std::move(recvChunkFn), {}, 0};
    mbedtls_ssl_context ssl;
    mbedtls_ssl_config conf;
    mbedtls_ctr_drbg_context drbg;
    mbedtls_entropy_context entropy;
    mbedtls_x509_crt cacert;
    mbedtls_ssl_init(&ssl);
    mbedtls_ssl_config_init(&conf);
    mbedtls_ctr_drbg_init(&drbg);
    mbedtls_entropy_init(&entropy);
    mbedtls_x509_crt_init(&cacert);

    auto cleanup = [&]() {
        mbedtls_x509_crt_free(&cacert);
        mbedtls_ssl_free(&ssl);
        mbedtls_ssl_config_free(&conf);
        mbedtls_ctr_drbg_free(&drbg);
        mbedtls_entropy_free(&entropy);
    };

    static const char kPers[] = "ylsvpn-url-probe";
    if (mbedtls_ctr_drbg_seed(&drbg, mbedtls_entropy_func, &entropy,
                              reinterpret_cast<const unsigned char *>(kPers), sizeof(kPers) - 1) != 0 ||
        mbedtls_ssl_config_defaults(&conf, MBEDTLS_SSL_IS_CLIENT,
                                    MBEDTLS_SSL_TRANSPORT_STREAM, MBEDTLS_SSL_PRESET_DEFAULT) != 0) {
        cleanup();
        errOut = "probe tls init failed";
        return false;
    }
    mbedtls_ssl_conf_rng(&conf, mbedtls_ctr_drbg_random, &drbg);
    bool caLoaded = (mbedtls_x509_crt_parse_file(&cacert, "/etc/ssl/certs/cacert.pem") == 0) ||
                    (mbedtls_x509_crt_parse_path(&cacert, "/etc/security/certificates") >= 0);
    if (caLoaded) {
        mbedtls_ssl_conf_ca_chain(&conf, &cacert, nullptr);
        mbedtls_ssl_conf_authmode(&conf, MBEDTLS_SSL_VERIFY_REQUIRED);
    } else {
        mbedtls_ssl_conf_authmode(&conf, MBEDTLS_SSL_VERIFY_OPTIONAL);
    }
    if (mbedtls_ssl_setup(&ssl, &conf) != 0 ||
        (!ncore::isIpLiteral(sniHost) && mbedtls_ssl_set_hostname(&ssl, sniHost.c_str()) != 0)) {
        cleanup();
        errOut = "probe tls setup failed";
        return false;
    }
    mbedtls_ssl_set_bio(&ssl, &bio, probeBioSend, probeBioRecv, nullptr);

    int rc = 0;
    while ((rc = mbedtls_ssl_handshake(&ssl)) != 0) {
        if (rc != MBEDTLS_ERR_SSL_WANT_READ && rc != MBEDTLS_ERR_SSL_WANT_WRITE) {
            char msg[48];
            std::snprintf(msg, sizeof(msg), "probe tls handshake failed: -0x%04x", -rc);
            cleanup();
            errOut = msg;
            return false;
        }
    }
    size_t sent = 0;
    while (sent < req.size()) {
        int n = mbedtls_ssl_write(&ssl, reinterpret_cast<const unsigned char *>(req.data()) + sent, req.size() - sent);
        if (n > 0) {
            sent += static_cast<size_t>(n);
        } else if (n != MBEDTLS_ERR_SSL_WANT_READ && n != MBEDTLS_ERR_SSL_WANT_WRITE) {
            cleanup();
            errOut = "probe tls send failed";
            return false;
        }
    }
    respOut.resize(512);
    int rn = 0;
    for (;;) {
        rn = mbedtls_ssl_read(&ssl, respOut.data(), respOut.size());
        if (rn != MBEDTLS_ERR_SSL_WANT_READ && rn != MBEDTLS_ERR_SSL_WANT_WRITE) {
            break;
        }
    }
    (void)mbedtls_ssl_close_notify(&ssl);
    cleanup();
    if (rn <= 0) {
        errOut = "probe tls read failed";
        return false;
    }
    respOut.resize(static_cast<size_t>(rn));
    return true;
}

std::string runUrlProbe(const ncore::OutboundConfig &ob,
                        const std::string &bindIfname,
                        const std::string &url,
                        int timeoutMs,
                        bool expect2xx) {
    std::string host, path;
    uint16_t port = 80;
    bool isTls = false;
    if (!parseHttpUrl(url, host, port, path, isTls)) {
        return "err:invalid test url";
    }
    if (timeoutMs <= 0) timeoutMs = 5000;

    ncore::TargetAddr dst;
    dst.port = port;
    struct in_addr v4{};
    struct in6_addr v6{};
    if (::inet_pton(AF_INET, host.c_str(), &v4) == 1) {
        dst.type = ncore::TargetAddr::Type::IPv4;
        std::memcpy(dst.ip, &v4, 4);
    } else if (::inet_pton(AF_INET6, host.c_str(), &v6) == 1) {
        dst.type = ncore::TargetAddr::Type::IPv6;
        std::memcpy(dst.ip, &v6, 16);
    } else {
        dst.type = ncore::TargetAddr::Type::Domain;
        dst.host = host;
    }

    const auto start = std::chrono::steady_clock::now();
    std::string err;
    std::string req = "HEAD " + path + " HTTP/1.1\r\nHost: " + ncore::formatHostHeader(host) + "\r\nConnection: close\r\n\r\n";
    std::vector<uint8_t> resp;

    if (ob.type == "direct") {
        ncore::OutboundStream direct;
        if (!direct.connectDirect(host, port, bindIfname, timeoutMs, err)) {
            return "err:" + err;
        }
        bool ok = runProbeHttpExchange(
            isTls, host, req,
            [&](const uint8_t *p, size_t n) { return direct.writeAll(p, n); },
            [&](std::vector<uint8_t> &out) {
                out.resize(2048);
                ssize_t n = direct.readSome(out.data(), out.size());
                if (n <= 0) return false;
                out.resize(static_cast<size_t>(n));
                return true;
            },
            resp, err);
        direct.close();
        if (!ok) return "err:direct " + err;
    } else if (ob.type == "vmess") {
        ncore::VmessConn conn;
        if (!conn.openTcp(ob, dst, bindIfname, timeoutMs, err)) {
            return "err:" + err;
        }
        bool ok = runProbeHttpExchange(
            isTls, host, req,
            [&](const uint8_t *p, size_t n) { return conn.writePayload(p, n); },
            [&](std::vector<uint8_t> &out) { return conn.readChunk(out); },
            resp, err);
        conn.close();
        if (!ok) return "err:vmess " + err;
    } else if (ob.type == "hysteria2") {
        ncore::Hysteria2Client client;
        client.configure(ob, bindIfname);
        auto stream = client.openTcp(dst, timeoutMs, err);
        if (!stream) {
            client.stop();
            return "err:" + err;
        }
        bool ok = runProbeHttpExchange(
            isTls, host, req,
            [&](const uint8_t *p, size_t n) { return stream->write(p, n); },
            [&](std::vector<uint8_t> &out) { return stream->read(out); },
            resp, err);
        stream->close();
        client.stop();
        if (!ok) return "err:hysteria2 " + err;
    } else {
        return "err:unsupported outbound type: " + ob.type;
    }

    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - start).count();

    std::string text(reinterpret_cast<const char *>(resp.data()), resp.size());
    auto sp = text.find(' ');
    int status = (sp != std::string::npos && sp + 4 <= text.size()) ? std::atoi(text.c_str() + sp + 1) : 0;
    if (status == 405 || status == 501) {
        // Fallback note: server rejected HEAD; treat as reachable only when expect2xx is false.
        if (expect2xx) return "err:unexpected HTTP status: " + std::to_string(status);
    } else if (expect2xx && (status < 200 || status >= 300)) {
        return "err:unexpected HTTP status: " + std::to_string(status);
    }
    return std::to_string(ms);
}

} // namespace

extern "C" {

void CGoSetTunFd(int fd) {
    std::lock_guard<std::mutex> lock(g_coreMu);
    g_tunFd = fd;
}

char *CGoStartSingBox(char *configPath) {
    std::lock_guard<std::mutex> lock(g_coreMu);
    if (g_reactor.isRunning()) {
        return dupCStr("native-cpp core already running");
    }
    if (!configPath || configPath[0] == '\0') {
        return dupCStr("empty config path");
    }
    ncore::CoreConfig cfg;
    std::string err;
    if (!ncore::loadCoreConfigFile(configPath, cfg, err)) {
        return dupCStr(err);
    }
    if (!cfg.obfsProbeKeyword.empty()) {
        ncore::TrafficProbe::instance().setKeyword(cfg.obfsProbeKeyword);
    }
    if (!g_reactor.start(g_tunFd, cfg, err)) {
        return dupCStr(err);
    }
    return dupCStr("");
}

char *CGoStopSingBox(void) {
    std::lock_guard<std::mutex> lock(g_coreMu);
    g_reactor.stop();
    return dupCStr("");
}

char *CGoSingBoxVersion(void) {
    return dupCStr("native-cpp-1.0.0-ohos");
}

char *CGoCheckConfigV1(char *configPath) {
    if (!configPath || configPath[0] == '\0') {
        return dupCStr("empty config path");
    }
    ncore::CoreConfig cfg;
    std::string err;
    if (!ncore::loadCoreConfigFile(configPath, cfg, err)) {
        return dupCStr(err);
    }
    return dupCStr("");
}

char *CGoValidateSRSFileV1(char * /*path*/) {
    return dupCStr("unsupported");
}

char *CGoTestStartSingBox(char *configPath) {
    return CGoTestStartSingBoxV2(configPath, const_cast<char *>(""));
}

char *CGoTestStartSingBoxV2(char *configPath, char *bindIfname) {
    std::lock_guard<std::mutex> lock(g_testMu);
    ncore::CoreConfig cfg;
    std::string err;
    if (!configPath || !ncore::loadCoreConfigFile(configPath, cfg, err)) {
        return dupCStr(err.empty() ? "invalid test config path" : err);
    }
    g_testCfg = std::move(cfg);
    g_testBindIfname = bindIfname ? bindIfname : "";
    g_testActive = true;
    return dupCStr("");
}

char *CGoTestProxySingBox(char *tag, char *testURL, int timeoutMs) {
    return CGoTestProxySingBoxV2(tag, testURL, timeoutMs, const_cast<char *>("any"));
}

char *CGoTestProxySingBoxV2(char *tag, char *testURL, int timeoutMs, char *expectStatus) {
    ncore::OutboundConfig ob;
    std::string bindIf;
    {
        std::lock_guard<std::mutex> lock(g_testMu);
        if (!g_testActive) return dupCStr("err:test session not started");
        const auto *found = g_testCfg.resolveActiveOutbound(tag ? tag : "");
        if (!found) return dupCStr(std::string("err:outbound not found: ") + (tag ? tag : ""));
        ob = *found;
        bindIf = g_testBindIfname;
    }
    bool expect2xx = !(expectStatus && std::strcmp(expectStatus, "any") == 0);
    return dupCStr(runUrlProbe(ob, bindIf, testURL ? testURL : "", timeoutMs, expect2xx));
}

char *CGoTestStopSingBox(void) {
    std::lock_guard<std::mutex> lock(g_testMu);
    g_testActive = false;
    g_testBindIfname.clear();
    return dupCStr("");
}

char *CGoTestStartSingBoxV3(char *sessionId, char *configPath, char *bindIfname) {
    std::lock_guard<std::mutex> lock(g_testMu);
    std::string id = sessionId ? sessionId : "";
    if (id.empty()) return dupCStr("empty session id");
    if (g_testTombstones.count(id)) {
        return dupCStr("session " + id + " cancelled during start");
    }
    if (!g_testV3Id.empty()) {
        if (g_testV3Id == id) return dupCStr("session " + id + " already active");
        return dupCStr("another test session " + g_testV3Id + " is active");
    }
    ncore::CoreConfig cfg;
    std::string err;
    if (!configPath || !ncore::loadCoreConfigFile(configPath, cfg, err)) {
        return dupCStr(err.empty() ? "invalid test config path" : err);
    }
    g_testCfg = std::move(cfg);
    g_testBindIfname = bindIfname ? bindIfname : "";
    g_testV3Id = id;
    g_testV3Probes = 0;
    g_testV3LastTag.clear();
    g_testV3StartedAt = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    g_testActive = true;
    return dupCStr("");
}

char *CGoTestProxySingBoxV3(char *sessionId, char *tag, char *testURL, int timeoutMs, char *expectStatus) {
    ncore::OutboundConfig ob;
    std::string bindIf;
    {
        std::lock_guard<std::mutex> lock(g_testMu);
        std::string id = sessionId ? sessionId : "";
        if (g_testV3Id.empty() || g_testV3Id != id) {
            return dupCStr("err:session " + id + " not found");
        }
        const auto *found = g_testCfg.resolveActiveOutbound(tag ? tag : "");
        if (!found) return dupCStr(std::string("err:outbound not found: ") + (tag ? tag : ""));
        ob = *found;
        bindIf = g_testBindIfname;
        ++g_testV3Probes;
        g_testV3LastTag = tag ? tag : "";
    }
    bool expect2xx = !(expectStatus && std::strcmp(expectStatus, "any") == 0);
    return dupCStr(runUrlProbe(ob, bindIf, testURL ? testURL : "", timeoutMs, expect2xx));
}

char *CGoTestStopSingBoxV3(char *sessionId) {
    std::lock_guard<std::mutex> lock(g_testMu);
    std::string id = sessionId ? sessionId : "";
    if (!id.empty()) g_testTombstones.insert(id);
    if (g_testV3Id == id) {
        g_testV3Id.clear();
        g_testActive = false;
        g_testBindIfname.clear();
    }
    return dupCStr("");
}

char *CGoTestSessionInfoV3(char *sessionId) {
    std::lock_guard<std::mutex> lock(g_testMu);
    std::string id = sessionId ? sessionId : "";
    bool active = (!g_testV3Id.empty() && g_testV3Id == id);
    bool tomb = g_testTombstones.count(id) > 0;
    if (!active && !tomb) return dupCStr("");
    char buf[256];
    std::snprintf(
        buf, sizeof(buf),
        "{\"sessionId\":\"%s\",\"state\":\"%s\",\"startedAt\":%lld,"
        "\"probes\":%llu,\"lastTag\":\"%s\",\"tombstone\":%s}",
        ncore::JsonParser::escape(id).c_str(),
        active ? "active" : "closed",
        static_cast<long long>(active ? g_testV3StartedAt : 0),
        static_cast<unsigned long long>(active ? g_testV3Probes : 0),
        ncore::JsonParser::escape(active ? g_testV3LastTag : "").c_str(),
        tomb ? "true" : "false");
    return dupCStr(buf);
}

char *CGoTestActiveSessionsV3(void) {
    std::lock_guard<std::mutex> lock(g_testMu);
    return dupCStr(g_testV3Id);
}

void NativeSetProtectFdCallback(NativeProtectFdCallback cb) {
    ncore::setProtectFdCallback(cb);
}

void NativeSetObfsProbeKeyword(const char *keyword) {
    ncore::TrafficProbe::instance().setKeyword(keyword ? keyword : "");
}

void NativeResetObfsTraffic(void) {
    ncore::TrafficProbe::instance().reset();
}

char *NativeGetObfsTrafficJson(void) {
    return dupCStr(ncore::TrafficProbe::instance().snapshotJson());
}

char *NativeGetMemoryStatsJson(void) {
    return dupCStr(ncore::memoryStatsJson());
}

} // extern "C"
