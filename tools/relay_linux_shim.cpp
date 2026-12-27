// Linux build of coop_relay only (deploy/relay/Dockerfile): defines NowMs, so the session code is not needed.
#include "core/session.h"
#include <chrono>

namespace coop {
SteadyMs NowMs() {
    return static_cast<SteadyMs>(std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
}
} // namespace coop
