#pragma once

/**
 * @file child_signals.hpp
 * @brief The SIGPIPE disposition the runtime ignores, and gives a provider back.
 */

namespace anolis {
namespace provider {

/// On POSIX, ignore SIGPIPE, so a write to a provider that has closed its
/// stdin fails with EPIPE instead of ending the process (#549). The first
/// call saves the disposition the process started with.
void ignore_broken_pipe();

/// The SIGPIPE disposition the process started with, before
/// ignore_broken_pipe() replaced it; SIG_DFL if it has not run. A spawned
/// provider gets it back before exec, so providers start as they did
/// before: under systemd's IgnoreSIGPIPE=yes, with SIGPIPE ignored.
using Disposition = void (*)(int);
Disposition inherited_broken_pipe_disposition();

}  // namespace provider
}  // namespace anolis
