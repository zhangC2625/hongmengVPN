#include "config.hpp"
#include "json_mini.hpp"

#include <algorithm>
#include <arpa/inet.h>
#include <atomic>
#include <cctype>
#include <fstream>
#include <set>
#include <sstream>

namespace ncore {

namespace {

std::atomic<ProtectFdCallback> g_protectFdCb{nullptr};

bool parseDurationSec(const std::string &s, int &out) {
    if (s.empty()) return false;
    char *end = nullptr;
    long v = std::strtol(s.c_str(), &end, 10);
    if (end == s.c_str() || v <= 0) return false;
    std::string unit(end);
    if (unit.empty() || unit == "s") { out = static_cast<int>(v); return true; }
    if (unit == "m") { out = static_cast<int>(v * 60); return true; }
    if (unit == "h") { out = static_cast<int>(v * 3600); return true; }
    return false;
}

std::string headerLookupInsensitive(const std::map<std::string, std::string> &h, const char *key) {
    auto eq = [](const std::string &a, const char *b) {
        size_t i = 0;
        for (; i < a.size() && b[i] != '\0'; ++i) {
            if (std::tolower(static_cast<unsigned char>(a[i])) != std::tolower(static_cast<unsigned char>(b[i]))) {
                return false;
            }
        }
        return i == a.size() && b[i] == '\0';
    };
    for (const auto &kv : h) {
        if (eq(kv.first, key)) return kv.second;
    }
    return "";
}

void parseHeaders(const JsonValue &hdrObj, std::map<std::string, std::string> &out) {
    if (!hdrObj.isObject()) return;
    for (const auto &kv : hdrObj.objVal) {
        if (kv.second.isString()) {
            out[kv.first] = kv.second.strVal;
        } else if (kv.second.isArray() && !kv.second.arrVal.empty() && kv.second.arrVal[0].isString()) {
            out[kv.first] = kv.second.arrVal[0].strVal;
        }
    }
}

bool parseDnsServer(const JsonValue &srv, std::string &hostOut, uint16_t &portOut) {
    hostOut = stripIpv6Brackets(srv.getString("server"));
    if (hostOut.empty()) {
        // Fallback: legacy "address" format (supports [IPv6]:port and bare IPv6)
        std::string addr = srv.getString("address");
        if (addr.empty()) return false;
        auto pos = addr.find("://");
        if (pos != std::string::npos) addr = addr.substr(pos + 3);
        auto slash = addr.find('/');
        if (slash != std::string::npos) addr = addr.substr(0, slash);
        if (!addr.empty() && addr.front() == '[') {
            auto rb = addr.find(']');
            if (rb != std::string::npos) {
                hostOut = addr.substr(1, rb - 1);
                if (rb + 1 < addr.size() && addr[rb + 1] == ':') {
                    long p = std::strtol(addr.substr(rb + 2).c_str(), nullptr, 10);
                    if (p > 0 && p <= 65535) portOut = static_cast<uint16_t>(p);
                }
            } else {
                hostOut = addr;
            }
        } else {
            auto firstColon = addr.find(':');
            auto lastColon = addr.rfind(':');
            if (firstColon != std::string::npos && firstColon == lastColon) {
                hostOut = addr.substr(0, firstColon);
                long p = std::strtol(addr.substr(firstColon + 1).c_str(), nullptr, 10);
                if (p > 0 && p <= 65535) portOut = static_cast<uint16_t>(p);
            } else {
                hostOut = addr;
            }
        }
    }
    int64_t p = srv.getInt("server_port", 0);
    if (p > 0 && p <= 65535) portOut = static_cast<uint16_t>(p);
    return !hostOut.empty();
}

} // namespace

std::string stripIpv6Brackets(const std::string &host) {
    size_t start = 0;
    size_t end = host.size();
    while (start < end && std::isspace(static_cast<unsigned char>(host[start]))) ++start;
    while (end > start && std::isspace(static_cast<unsigned char>(host[end - 1]))) --end;
    std::string t = host.substr(start, end - start);
    if (t.size() >= 2 && t.front() == '[' && t.back() == ']') {
        std::string inner = t.substr(1, t.size() - 2);
        if (inner.find(':') != std::string::npos) {
            return inner;
        }
    }
    return t;
}

bool isIpLiteral(const std::string &host) {
    std::string clean = stripIpv6Brackets(host);
    if (clean.empty()) return false;
    struct in_addr v4{};
    if (::inet_pton(AF_INET, clean.c_str(), &v4) == 1) return true;
    struct in6_addr v6{};
    return ::inet_pton(AF_INET6, clean.c_str(), &v6) == 1;
}

std::string formatHostHeader(const std::string &host) {
    std::string clean = stripIpv6Brackets(host);
    if (clean.find(':') != std::string::npos) {
        return "[" + clean + "]";
    }
    return clean;
}

void setProtectFdCallback(ProtectFdCallback cb) {
    g_protectFdCb.store(cb, std::memory_order_release);
}

bool protectSocketFd(int fd) {
    if (fd < 0) return false;
    ProtectFdCallback cb = g_protectFdCb.load(std::memory_order_acquire);
    if (!cb) return true;
    return cb(fd) == 0;
}

std::string OutboundConfig::effectiveHost() const {
    if (!host.empty()) return host;
    std::string h = headerLookupInsensitive(headers, "Host");
    if (!h.empty()) return h;
    return sni.empty() ? server : sni;
}

std::string OutboundConfig::explicitObfsHost() const {
    if (!host.empty()) return host;
    return headerLookupInsensitive(headers, "Host");
}

std::string OutboundConfig::effectiveUserAgent() const {
    if (!userAgent.empty()) return userAgent;
    return headerLookupInsensitive(headers, "User-Agent");
}

const OutboundConfig *CoreConfig::findOutbound(const std::string &tag) const {
    for (const auto &ob : outbounds) {
        if (ob.tag == tag) return &ob;
    }
    return nullptr;
}

const OutboundConfig *CoreConfig::resolveActiveOutbound(const std::string &tag) const {
    std::set<std::string> visited;
    std::string cur = tag;
    while (!cur.empty() && visited.insert(cur).second) {
        const auto *ob = findOutbound(cur);
        if (!ob) return nullptr;
        if (ob->type == "selector" || ob->type == "urltest") {
            if (!ob->defaultMember.empty()) {
                cur = ob->defaultMember;
                continue;
            }
            if (!ob->members.empty()) {
                cur = ob->members[0];
                continue;
            }
            return nullptr;
        }
        return ob;
    }
    return nullptr;
}

bool parseCoreConfigJson(const std::string &jsonText, CoreConfig &out, std::string &err) {
    JsonValue root;
    if (!JsonParser::parse(jsonText, root, err)) {
        return false;
    }
    if (!root.isObject()) {
        err = "config root must be an object";
        return false;
    }

    CoreConfig cfg;
    cfg.obfsProbeKeyword = root.getString("obfs_probe_keyword");

    if (const auto *inbounds = root.find("inbounds")) {
        if (!inbounds->isArray()) {
            err = "inbounds must be an array";
            return false;
        }
        for (const auto &inb : inbounds->arrVal) {
            if (!inb.isObject()) continue;
            if (inb.getString("type") == "tun") {
                int64_t mtu = inb.getInt("mtu", 1400);
                if (mtu >= 576 && mtu <= 9000) cfg.mtu = static_cast<uint32_t>(mtu);
                if (const auto *addrs = inb.find("address"); addrs && addrs->isArray()) {
                    for (const auto &a : addrs->arrVal) {
                        if (a.isString()) {
                            cfg.tunAddresses.push_back(a.strVal);
                            if (a.strVal.find(':') != std::string::npos) {
                                cfg.ipv6Enabled = true;
                            }
                        }
                    }
                }
                int64_t maxNat = inb.getInt("udp_nat_max", 256);
                if (maxNat > 0) cfg.udpNatMax = static_cast<uint32_t>(maxNat);
                if (const auto *ut = inb.find("udp_timeout")) {
                    if (ut->isNumber() && ut->numVal > 0) {
                        cfg.udpTimeoutSec = static_cast<int>(ut->numVal);
                    } else if (ut->isString()) {
                        parseDurationSec(ut->strVal, cfg.udpTimeoutSec);
                    }
                }
            }
        }
    }

    const auto *outbounds = root.find("outbounds");
    if (!outbounds || !outbounds->isArray()) {
        err = "outbounds must be an array";
        return false;
    }
    for (const auto &obv : outbounds->arrVal) {
        if (!obv.isObject()) {
            err = "outbound entry must be an object";
            return false;
        }
        OutboundConfig ob;
        ob.type = obv.getString("type");
        ob.tag = obv.getString("tag");
        if (ob.type.empty()) {
            err = "outbound missing type";
            return false;
        }
        if (ob.type == "vmess") {
            ob.server = stripIpv6Brackets(obv.getString("server"));
            if (const auto *sp = obv.find("server_port")) {
                if (!sp->isNumber() || sp->numVal < 1 || sp->numVal > 65535) {
                    err = "vmess server_port must be integer 1..65535";
                    return false;
                }
                ob.serverPort = static_cast<uint16_t>(sp->numVal);
            } else {
                err = "vmess outbound missing server_port";
                return false;
            }
            ob.uuid = obv.getString("uuid");
            ob.alterId = static_cast<int>(obv.getInt("alter_id", 0));
            ob.security = obv.getString("security", "auto");
            if (ob.server.empty() || ob.uuid.empty()) {
                err = "vmess outbound missing server or uuid";
                return false;
            }
            if (ob.alterId != 0) {
                err = "native-cpp core supports VMess AEAD (alter_id=0) only";
                return false;
            }
            if (const auto *tr = obv.find("transport"); tr && tr->isObject()) {
                std::string ttype = tr->getString("type");
                if (ttype == "ws") {
                    ob.transport = TransportType::Ws;
                    ob.path = tr->getString("path", "/");
                    if (const auto *h = tr->find("headers")) parseHeaders(*h, ob.headers);
                    ob.host = headerLookupInsensitive(ob.headers, "Host");
                    ob.userAgent = headerLookupInsensitive(ob.headers, "User-Agent");
                } else if (ttype == "http") {
                    ob.transport = TransportType::Http;
                    ob.httpMethod = tr->getString("method", "POST");
                    if (const auto *p = tr->find("path")) {
                        if (p->isString()) {
                            ob.path = p->strVal;
                        } else if (p->isArray() && !p->arrVal.empty() && p->arrVal[0].isString()) {
                            ob.path = p->arrVal[0].strVal;
                        }
                    }
                    if (const auto *h = tr->find("host")) {
                        if (h->isString()) {
                            ob.host = h->strVal;
                        } else if (h->isArray() && !h->arrVal.empty() && h->arrVal[0].isString()) {
                            ob.host = h->arrVal[0].strVal;
                        }
                    }
                    if (const auto *hdrs = tr->find("headers")) parseHeaders(*hdrs, ob.headers);
                    if (ob.host.empty()) ob.host = headerLookupInsensitive(ob.headers, "Host");
                    ob.userAgent = headerLookupInsensitive(ob.headers, "User-Agent");
                } else if (ttype.empty() || ttype == "tcp") {
                    ob.transport = TransportType::Tcp;
                } else {
                    err = "unsupported transport in native-cpp core: " + ttype;
                    return false;
                }
            }
            if (const auto *tls = obv.find("tls"); tls && tls->isObject()) {
                ob.tls = tls->getBool("enabled", false);
                ob.sni = tls->getString("server_name");
                ob.allowInsecure = tls->getBool("insecure", false);
                if (const auto *alpn = tls->find("alpn"); alpn && alpn->isArray()) {
                    for (const auto &a : alpn->arrVal) {
                        if (a.isString() && !a.strVal.empty()) ob.alpn.push_back(a.strVal);
                    }
                }
            }
        } else if (ob.type == "hysteria2") {
            ob.server = stripIpv6Brackets(obv.getString("server"));
            if (const auto *sp = obv.find("server_port")) {
                if (!sp->isNumber() || sp->numVal < 1 || sp->numVal > 65535) {
                    err = "hysteria2 server_port must be integer 1..65535";
                    return false;
                }
                ob.serverPort = static_cast<uint16_t>(sp->numVal);
            } else {
                err = "hysteria2 outbound missing server_port";
                return false;
            }
            if (ob.server.empty()) {
                err = "hysteria2 outbound missing server";
                return false;
            }
            ob.password = obv.getString("password");
            int64_t up = obv.getInt("up_mbps", 0);
            int64_t dn = obv.getInt("down_mbps", 0);
            if (up > 0) ob.upMbps = static_cast<uint32_t>(up);
            if (dn > 0) ob.downMbps = static_cast<uint32_t>(dn);
            if (const auto *obfs = obv.find("obfs"); obfs && obfs->isObject()) {
                ob.obfsType = obfs->getString("type");
                ob.obfsPassword = obfs->getString("password");
                if (!ob.obfsType.empty() && ob.obfsType != "salamander") {
                    err = "unsupported hysteria2 obfs type: " + ob.obfsType;
                    return false;
                }
            }
            // Hysteria2 always uses TLS 1.3 over QUIC.
            ob.tls = true;
            if (const auto *tls = obv.find("tls"); tls && tls->isObject()) {
                ob.sni = tls->getString("server_name");
                ob.allowInsecure = tls->getBool("insecure", false);
                if (const auto *alpn = tls->find("alpn"); alpn && alpn->isArray()) {
                    for (const auto &a : alpn->arrVal) {
                        if (a.isString() && !a.strVal.empty()) ob.alpn.push_back(a.strVal);
                    }
                }
            }
        } else if (ob.type == "selector" || ob.type == "urltest") {
            ob.defaultMember = obv.getString("default");
            if (const auto *m = obv.find("outbounds"); m && m->isArray()) {
                for (const auto &item : m->arrVal) {
                    if (item.isString()) ob.members.push_back(item.strVal);
                }
            }
        } else if (ob.type == "direct") {
            // supported natively
        } else {
            // Keep config check strict for unsupported outbound types.
            err = "unsupported outbound type in native-cpp core: " + ob.type;
            return false;
        }
        cfg.outbounds.push_back(std::move(ob));
    }

    if (const auto *dns = root.find("dns"); dns && dns->isObject()) {
        if (const auto *srvs = dns->find("servers"); srvs && srvs->isArray()) {
            for (const auto &s : srvs->arrVal) {
                if (!s.isObject()) continue;
                std::string tag = s.getString("tag");
                std::string host;
                uint16_t port = 53;
                if (tag == "local" && parseDnsServer(s, host, port)) {
                    cfg.directDns = host;
                    cfg.directDnsPort = port;
                } else if (tag == "remote" && parseDnsServer(s, host, port)) {
                    cfg.remoteDns = host;
                    cfg.remoteDnsPort = port;
                }
            }
        }
    }

    if (const auto *route = root.find("route"); route && route->isObject()) {
        cfg.finalOutbound = route->getString("final", "proxy");
        cfg.defaultInterface = route->getString("default_interface");
        if (const auto *rules = route->find("rules"); rules && rules->isArray()) {
            bool hasPrivateDirect = false;
            for (const auto &r : rules->arrVal) {
                if (r.isObject() && r.getBool("ip_is_private", false) && r.getString("outbound") == "direct") {
                    hasPrivateDirect = true;
                    break;
                }
            }
            cfg.bypassLan = hasPrivateDirect;
        }
    }

    out = std::move(cfg);
    return true;
}

bool loadCoreConfigFile(const std::string &path, CoreConfig &out, std::string &err) {
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs) {
        err = "read config failed: " + path;
        return false;
    }
    std::ostringstream oss;
    oss << ifs.rdbuf();
    return parseCoreConfigJson(oss.str(), out, err);
}

} // namespace ncore
