#include "provider/child_signals.hpp"

#include <csignal>
#include <mutex>

namespace anolis {
namespace provider {

namespace {

Disposition inherited_sigpipe = SIG_DFL;
std::once_flag sigpipe_saved;

}  // namespace

void ignore_broken_pipe() {
#ifndef _WIN32
    // Saved once only: a second initialize() would otherwise save SIG_IGN.
    std::call_once(sigpipe_saved, [] {
        const Disposition previous = std::signal(SIGPIPE, SIG_IGN);
        if (previous != SIG_ERR) {
            inherited_sigpipe = previous;
        }
    });
    std::signal(SIGPIPE, SIG_IGN);
#endif
}

Disposition inherited_broken_pipe_disposition() { return inherited_sigpipe; }

}  // namespace provider
}  // namespace anolis
