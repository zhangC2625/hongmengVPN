#ifndef NATIVE_CORE_CONFIG_HPP
#define NATIVE_CORE_CONFIG_HPP

#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace ncore {

enum class TransportType {
    Tcp,
    Ws,
    Http,
};

struct OutboundConfig {
    std::string tag;
    std::string type;          // "vmess" | "hysteria2" | "direct" | "selector" | "urltest"
    std::string server;
    uint16_t serverPort = 0;

    // VMess AEAD (alterId == 0)
    std::string uuid;
    int alterId = 0;
    std::string security = "auto"; // "auto" | "aes-128-gcm" | "chacha20-poly1305" | "none"

    // Hysteria2 (QUIC v1 + HTTP/3 auth + optional Salamander obfs)
    std::string password;
    uint32_t upMbps = 0;
    uint32_t downMbps = 0;
    std::string obfsType;      // "" | "salamander"
    std::string obfsPassword;

    // Transport
    TransportType transport = TransportType::Tcp;
    std::string path = "/";
    std::string host;
    std::string userAgent;
    std::string httpMethod = "POST";
    std::map<std::string, std::string> headers;

    // TLS
    bool tls = false;
    std::string sni;
    bool allowInsecure = false;
    std::vector<std::string> alpn;

    // Selector / urltest group wrapper
    std::vector<std::string> members;
    std::string defaultMember;

    // Derived obfs probe helpers
    std::string effectiveHost() const;
    std::string explicitObfsHost() const;
    std::string effectiveUserAgent() const;
};

struct CoreConfig {
    uint32_t mtu = 1400;
    std::vector<std::string> tunAddresses;
    std::string defaultInterface;
    std::string directDns = "223.5.5.5";
    uint16_t directDnsPort = 53;
    std::string remoteDns = "8.8.8.8";
    uint16_t remoteDnsPort = 53;
    std::string finalOutbound = "proxy";
    std::string obfsProbeKeyword;
    bool bypassLan = true;
    bool ipv6Enabled = false;
    int udpTimeoutSec = 120;
    uint32_t udpNatMax = 256;

    std::vector<OutboundConfig> outbounds;

    /* Resolves tag (follows selector/urltest default to concrete outbound). */
    const OutboundConfig *findOutbound(const std::string &tag) const;
    const OutboundConfig *resolveActiveOutbound(const std::string &tag) const;
};

using ProtectFdCallback = int (*)(int fd);
void setProtectFdCallback(ProtectFdCallback cb);
bool protectSocketFd(int fd);

/* IPv6 literal normalization helpers shared across config, transport, Hy2, and probe. */
std::string stripIpv6Brackets(const std::string &host);
bool isIpLiteral(const std::string &host);
std::string formatHostHeader(const std::string &host);

bool parseCoreConfigJson(const std::string &jsonText, CoreConfig &out, std::string &err);
bool loadCoreConfigFile(const std::string &path, CoreConfig &out, std::string &err);

} // namespace ncore

#endif /* NATIVE_CORE_CONFIG_HPP */
