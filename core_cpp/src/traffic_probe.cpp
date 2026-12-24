#include "traffic_probe.hpp"
#include "config.hpp"
#include "json_mini.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>

namespace ncore {

namespace {

std::string toLowerAscii(const std::string &s) {
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s) {
        out.push_back(static_cast<char>(std::tolower(c)));
    }
    return out;
}

bool containsInsensitive(const std::string &haystack, const std::string &needleLower) {
    if (needleLower.empty() || haystack.empty()) return false;
    auto it = std::search(
        haystack.begin(), haystack.end(),
        needleLower.begin(), needleLower.end(),
        [](char a, char b) {
            return static_cast<char>(std::tolower(static_cast<unsigned char>(a))) == b;
        });
    return it != haystack.end();
}

} // namespace

TrafficProbe &TrafficProbe::instance() {
    static TrafficProbe p;
    return p;
}

void TrafficProbe::setKeyword(const std::string &keyword) {
    std::lock_guard<std::mutex> lock(kwMu_);
    keyword_ = keyword;
    keywordLower_ = toLowerAscii(keyword);
}

std::string TrafficProbe::keyword() const {
    std::lock_guard<std::mutex> lock(kwMu_);
    return keyword_;
}

bool TrafficProbe::matches(const std::string &host,
                           const std::string &path,
                           const std::string &userAgent,
                           const std::string &sni) const {
    std::string needle;
    {
        std::lock_guard<std::mutex> lock(kwMu_);
        needle = keywordLower_;
    }
    if (needle.empty()) return false;
    return containsInsensitive(host, needle) ||
           containsInsensitive(path, needle) ||
           containsInsensitive(userAgent, needle) ||
           containsInsensitive(sni, needle);
}

TrafficBucket TrafficProbe::classifyOutbound(const OutboundConfig &ob) const {
    if (ob.type == "direct") {
        return TrafficBucket::Direct;
    }
    if (ob.type == "hysteria2") {
        const std::string sni = ob.sni;
        const std::string obfsPw = (ob.obfsType == "salamander") ? ob.obfsPassword : std::string();
        return matches(obfsPw, "", "", sni)
            ? TrafficBucket::ObfsMatched
            : TrafficBucket::ObfsUnmatched;
    }
    const std::string sni = ob.tls ? ob.sni : std::string();
    if (ob.transport == TransportType::Ws || ob.transport == TransportType::Http) {
        return matches(ob.explicitObfsHost(), ob.path, ob.effectiveUserAgent(), sni)
            ? TrafficBucket::ObfsMatched
            : TrafficBucket::ObfsUnmatched;
    }
    // Plain TCP without TLS/WS/HTTP carries no obfuscation header.
    if (ob.tls && !sni.empty() && matches("", "", "", sni)) {
        return TrafficBucket::ObfsMatched;
    }
    return TrafficBucket::ObfsUnmatched;
}

void TrafficProbe::reset() {
    matchedUp_.store(0, std::memory_order_relaxed);
    matchedDown_.store(0, std::memory_order_relaxed);
    unmatchedUp_.store(0, std::memory_order_relaxed);
    unmatchedDown_.store(0, std::memory_order_relaxed);
    directUp_.store(0, std::memory_order_relaxed);
    directDown_.store(0, std::memory_order_relaxed);
}

TrafficSnapshot TrafficProbe::snapshot() const {
    TrafficSnapshot s;
    s.keyword = keyword();
    s.matchedUp = matchedUp_.load(std::memory_order_relaxed);
    s.matchedDown = matchedDown_.load(std::memory_order_relaxed);
    s.unmatchedUp = unmatchedUp_.load(std::memory_order_relaxed);
    s.unmatchedDown = unmatchedDown_.load(std::memory_order_relaxed);
    s.directUp = directUp_.load(std::memory_order_relaxed);
    s.directDown = directDown_.load(std::memory_order_relaxed);
    s.activeConns = activeConns_.load(std::memory_order_relaxed);
    return s;
}

std::string TrafficProbe::snapshotJson() const {
    TrafficSnapshot s = snapshot();
    char buf[384];
    std::string kwEsc = JsonParser::escape(s.keyword);
    std::snprintf(
        buf, sizeof(buf),
        "{\"keyword\":\"%s\",\"matchedUp\":%llu,\"matchedDown\":%llu,"
        "\"unmatchedUp\":%llu,\"unmatchedDown\":%llu,"
        "\"directUp\":%llu,\"directDown\":%llu,\"activeConns\":%llu}",
        kwEsc.c_str(),
        static_cast<unsigned long long>(s.matchedUp),
        static_cast<unsigned long long>(s.matchedDown),
        static_cast<unsigned long long>(s.unmatchedUp),
        static_cast<unsigned long long>(s.unmatchedDown),
        static_cast<unsigned long long>(s.directUp),
        static_cast<unsigned long long>(s.directDown),
        static_cast<unsigned long long>(s.activeConns));
    return std::string(buf);
}

} // namespace ncore
