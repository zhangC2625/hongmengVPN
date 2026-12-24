#ifndef NATIVE_CORE_TRAFFIC_PROBE_HPP
#define NATIVE_CORE_TRAFFIC_PROBE_HPP

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>

namespace ncore {

struct OutboundConfig;

enum class TrafficBucket {
    ObfsMatched,
    ObfsUnmatched,
    Direct,
};

struct TrafficSnapshot {
    std::string keyword;
    uint64_t matchedUp = 0;
    uint64_t matchedDown = 0;
    uint64_t unmatchedUp = 0;
    uint64_t unmatchedDown = 0;
    uint64_t directUp = 0;
    uint64_t directDown = 0;
    uint64_t activeConns = 0;
};

/* Lock-free atomic traffic accounting partitioned by obfuscation path keyword
 * (e.g., matching "dingding" in WS/HTTP Host, path, User-Agent, or TLS SNI). */
class TrafficProbe {
public:
    static TrafficProbe &instance();

    void setKeyword(const std::string &keyword);
    std::string keyword() const;

    /* Returns true if any obfs field contains the configured keyword (case-insensitive).
     * Empty keyword returns false (all proxied traffic lands in unmatched). */
    bool matches(const std::string &host,
                 const std::string &path,
                 const std::string &userAgent,
                 const std::string &sni) const;

    /* Strictly classifies an outbound using only explicit obfuscation fields
     * (never falls back to raw server IP/domain, so plain non-obfs nodes are
     * not miscounted as matched). */
    TrafficBucket classifyOutbound(const OutboundConfig &ob) const;

    void addUp(TrafficBucket bucket, uint64_t bytes) {
        if (bytes == 0) return;
        switch (bucket) {
            case TrafficBucket::ObfsMatched: matchedUp_.fetch_add(bytes, std::memory_order_relaxed); break;
            case TrafficBucket::ObfsUnmatched: unmatchedUp_.fetch_add(bytes, std::memory_order_relaxed); break;
            case TrafficBucket::Direct: directUp_.fetch_add(bytes, std::memory_order_relaxed); break;
        }
    }

    void addDown(TrafficBucket bucket, uint64_t bytes) {
        if (bytes == 0) return;
        switch (bucket) {
            case TrafficBucket::ObfsMatched: matchedDown_.fetch_add(bytes, std::memory_order_relaxed); break;
            case TrafficBucket::ObfsUnmatched: unmatchedDown_.fetch_add(bytes, std::memory_order_relaxed); break;
            case TrafficBucket::Direct: directDown_.fetch_add(bytes, std::memory_order_relaxed); break;
        }
    }

    void incActive() { activeConns_.fetch_add(1, std::memory_order_relaxed); }
    void decActive() {
        uint64_t cur = activeConns_.load(std::memory_order_relaxed);
        while (cur > 0 && !activeConns_.compare_exchange_weak(cur, cur - 1, std::memory_order_relaxed)) {
        }
    }

    void reset();
    TrafficSnapshot snapshot() const;
    std::string snapshotJson() const;

private:
    mutable std::mutex kwMu_;
    std::string keyword_;
    std::string keywordLower_;

    std::atomic<uint64_t> matchedUp_{0};
    std::atomic<uint64_t> matchedDown_{0};
    std::atomic<uint64_t> unmatchedUp_{0};
    std::atomic<uint64_t> unmatchedDown_{0};
    std::atomic<uint64_t> directUp_{0};
    std::atomic<uint64_t> directDown_{0};
    std::atomic<uint64_t> activeConns_{0};
};

} // namespace ncore

#endif /* NATIVE_CORE_TRAFFIC_PROBE_HPP */
