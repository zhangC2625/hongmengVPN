#ifndef NATIVE_CORE_REACTOR_HPP
#define NATIVE_CORE_REACTOR_HPP

#include "config.hpp"

#include <atomic>
#include <string>
#include <thread>

namespace ncore {

/* Single-thread epoll + lwIP (NO_SYS=1) TUN reactor.
 * - Zero background polling when idle (blocks in epoll_wait until packet/stop/lwIP timer).
 * - Zero log files / printf spam.
 * - Reclaims idle UDP NAT entries after udpTimeoutSec and caps map at udpNatMax. */
class TunReactor {
public:
    TunReactor() = default;
    ~TunReactor() { stop(); }

    TunReactor(const TunReactor &) = delete;
    TunReactor &operator=(const TunReactor &) = delete;

    bool start(int tunFd, const CoreConfig &cfg, std::string &err);
    void stop();
    bool isRunning() const { return running_.load(); }

private:
    void runLoop();

    int tunFd_ = -1;
    int stopEventFd_ = -1;
    CoreConfig cfg_;
    OutboundConfig activeOutbound_;
    std::atomic<bool> running_{false};
    std::atomic<bool> stopRequested_{false};
    std::thread loopThread_;
};

} // namespace ncore

#endif /* NATIVE_CORE_REACTOR_HPP */
