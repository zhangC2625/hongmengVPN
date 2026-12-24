#include "mem_stats.hpp"
#include "traffic_probe.hpp"

#include <cstdio>
#include <cstring>

namespace ncore {

namespace {

uint64_t parseProcKbLine(const char *path, const char *prefix) {
    FILE *f = std::fopen(path, "r");
    if (!f) return 0;
    char line[256];
    const size_t plen = std::strlen(prefix);
    uint64_t val = 0;
    while (std::fgets(line, sizeof(line), f)) {
        if (std::strncmp(line, prefix, plen) == 0) {
            unsigned long long kb = 0;
            if (std::sscanf(line + plen, "%llu", &kb) == 1) {
                val = static_cast<uint64_t>(kb);
                break;
            }
        }
    }
    std::fclose(f);
    return val;
}

} // namespace

MemoryStats readProcessMemoryStats() {
    MemoryStats m;
#if defined(__linux__) || defined(__OHOS__)
    m.rssKb = parseProcKbLine("/proc/self/status", "VmRSS:");
    m.pssKb = parseProcKbLine("/proc/self/smaps_rollup", "Pss:");
    if (m.pssKb == 0) {
        m.pssKb = m.rssKb;
    }
#endif
    m.activeConns = TrafficProbe::instance().snapshot().activeConns;
    return m;
}

std::string memoryStatsJson() {
    const MemoryStats m = readProcessMemoryStats();
    char buf[160];
    std::snprintf(
        buf, sizeof(buf),
        "{\"rssKb\":%llu,\"pssKb\":%llu,\"activeConns\":%llu}",
        static_cast<unsigned long long>(m.rssKb),
        static_cast<unsigned long long>(m.pssKb),
        static_cast<unsigned long long>(m.activeConns));
    return std::string(buf);
}

} // namespace ncore
