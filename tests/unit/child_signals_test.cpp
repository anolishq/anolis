#include "provider/child_signals.hpp"

#include <gtest/gtest.h>

#include <csignal>

using anolis::provider::ignore_broken_pipe;
using anolis::provider::inherited_broken_pipe_disposition;

#ifndef _WIN32
// #549: the disposition a provider gets back is the one the process started
// with, saved once. A second call, as a second Runtime::initialize() makes,
// finds SIGPIPE already ignored and must not save that. Saved once per process,
// and ctest runs each case in a process of its own.
TEST(ChildSignalsTest, ASecondIgnoreKeepsTheSigpipeDispositionSavedFirst) {
    std::signal(SIGPIPE, SIG_DFL);

    ignore_broken_pipe();
    ignore_broken_pipe();

    EXPECT_EQ(inherited_broken_pipe_disposition(), SIG_DFL);
    EXPECT_EQ(std::signal(SIGPIPE, SIG_IGN), SIG_IGN) << "SIGPIPE is not ignored after the calls";
}
#endif
