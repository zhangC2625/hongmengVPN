#ifndef NATIVE_CORE_MEM_STATS_HPP
#define NATIVE_CORE_MEM_STATS_HPP

#include <cstdint>
#include <string>

namespace ncore {

struct MemoryStats {
    uint64_t rssKb = 0;
    uint64_t pssKb = 0;
    uint64_t activeConns = 0;
};

MemoryStats readProcessMemoryStats();
std::string memoryStatsJson();

} // namespace ncore

#endif /* NATIVE_CORE_MEM_STATS_HPP */
