#include "state/device_loss_book.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <map>
#include <optional>
#include <random>
#include <set>
#include <string>
#include <thread>
#include <vector>

using anolis::state::DeviceLossBook;
using anolis::values::Status;

namespace {

const std::string kDev = "p0/dev";

DeviceLossBook::Reach reach_of(const DeviceLossBook &book, const std::string &handle = kDev) {
    const auto reach = book.reach(handle);
    EXPECT_TRUE(reach.has_value()) << handle << " is not listed";
    return reach.value_or(DeviceLossBook::Reach{});
}

}  // namespace

// A device latches on a transport loss only (#285): a loss the device answered,
// such as a decode error, does not.
TEST(DeviceLossBookTest, LatchesOnATransportLossOnly) {
    DeviceLossBook book;
    book.initialize({kDev, "p0/other"});

    const auto answered = book.read_failed(kDev, Status::Internal, false);
    EXPECT_FALSE(answered.engaged);
    EXPECT_FALSE(book.is_latched(kDev));
    EXPECT_TRUE(answered.unavailable);

    const auto lost = book.read_failed("p0/other", Status::Unavailable, false);
    EXPECT_TRUE(lost.engaged);
    EXPECT_TRUE(book.is_latched("p0/other"));
    EXPECT_TRUE(book.is_transport_lost("p0/other"));
}

// An outage reports one loss, and one more if it worsens to a transport
// failure (#764); a status that does not worsen it says nothing.
TEST(DeviceLossBookTest, AnOutageThatWorsensToATransportFailureLatches) {
    DeviceLossBook book;
    book.initialize({kDev});

    book.read_failed(kDev, Status::Internal, false);
    EXPECT_FALSE(book.read_failed(kDev, Status::Internal, false).unavailable);
    EXPECT_TRUE(book.read_failed(kDev, Status::DeadlineExceeded, false).engaged);
    EXPECT_EQ(reach_of(book), (DeviceLossBook::Reach{false, true, true, true}));
    EXPECT_FALSE(book.read_failed(kDev, Status::Unavailable, false).engaged);
}

// A latched device's return asks for its safe state to be re-asserted, and
// leaves it latched until a re-arm (#285).
TEST(DeviceLossBookTest, AReturnOfALatchedDeviceAsksForAReassert) {
    DeviceLossBook book;
    book.initialize({kDev});
    book.read_failed(kDev, Status::Unavailable, false);

    const auto back = book.read_succeeded(kDev);
    EXPECT_TRUE(back.reassert);
    EXPECT_TRUE(back.available);
    EXPECT_TRUE(book.is_latched(kDev));
    EXPECT_FALSE(book.is_transport_lost(kDev));
    EXPECT_EQ(book.due(), std::vector<std::string>{kDev});
    EXPECT_EQ(reach_of(book), DeviceLossBook::Reach{});
}

// A return of a device that is not latched asks for nothing.
TEST(DeviceLossBookTest, AReturnFromALossTheDeviceAnsweredAsksForNothing) {
    DeviceLossBook book;
    book.initialize({kDev});
    book.read_failed(kDev, Status::Internal, false);

    EXPECT_FALSE(book.read_succeeded(kDev).reassert);
    EXPECT_TRUE(book.due().empty());
}

// A re-arm releases a latched device whose newest edge is not a transport
// loss, and keeps one that has not come back (#765).
TEST(DeviceLossBookTest, ARearmKeepsADeviceThatHasNotComeBack) {
    DeviceLossBook book;
    book.initialize({kDev, "p0/back", "p0/answered"});
    book.read_failed(kDev, Status::Unavailable, false);
    book.read_failed("p0/back", Status::Unavailable, false);
    book.read_succeeded("p0/back");
    book.read_failed("p0/answered", Status::Unavailable, false);
    book.read_succeeded("p0/answered");
    book.read_failed("p0/answered", Status::Internal, false);
    while (const auto handle = book.take_due()) {  // their re-asserts run (D9)
        book.finished(*handle);
    }

    EXPECT_EQ(book.rearm(), (std::vector<std::string>{"p0/answered", "p0/back"})) << "sorted";
    EXPECT_TRUE(book.is_latched(kDev));
    EXPECT_EQ(book.latched(), std::vector<std::string>{kDev});
}

// D9: a device whose re-assert is due or running holds AUTO back, and a
// re-arm does not release it; one lost at the transport again does not hold
// AUTO back, and stays latched.
TEST(DeviceLossBookTest, AReassertDueOrRunningHoldsAutoBackAndIsNotReleased) {
    DeviceLossBook book;
    book.initialize({kDev, "p0/running", "p0/lost-again", "p0/done"});
    for (const auto &handle : std::vector<std::string>{kDev, "p0/running", "p0/lost-again", "p0/done"}) {
        book.read_failed(handle, Status::Unavailable, false);
        book.read_succeeded(handle);
    }
    EXPECT_EQ(book.take_due(), kDev);
    book.finished(kDev);
    EXPECT_EQ(book.take_due(), "p0/running");
    book.read_failed("p0/lost-again", Status::Unavailable, false);
    // kDev has run and p0/running is running; p0/lost-again and p0/done are due.
    EXPECT_EQ(book.holding_auto_back(), (std::vector<std::string>{"p0/done", "p0/running"}))
        << "the device lost again does not hold AUTO back";

    EXPECT_EQ(book.rearm(), std::vector<std::string>{kDev}) << "only the device whose re-assert finished";
    EXPECT_TRUE(book.is_latched("p0/running"));
    EXPECT_TRUE(book.is_latched("p0/done"));
    EXPECT_TRUE(book.is_latched("p0/lost-again"));

    book.finished("p0/running");
    EXPECT_EQ(book.take_due(), "p0/lost-again");
    book.finished("p0/lost-again");
    EXPECT_EQ(book.take_due(), "p0/done");
    book.finished("p0/done");
    EXPECT_TRUE(book.holding_auto_back().empty());
    EXPECT_EQ(book.rearm(), (std::vector<std::string>{"p0/done", "p0/running"}))
        << "released once their re-asserts finished; the device lost again stays latched";
    EXPECT_TRUE(book.is_latched("p0/lost-again"));
}

// D9: a loss the device answered, while its re-assert is due, does not latch
// it again and does not end the re-assert: it still holds AUTO back, and the
// re-arm keeps it until the re-assert has run.
TEST(DeviceLossBookTest, ALossTheDeviceAnsweredStillHoldsAutoBack) {
    DeviceLossBook book;
    book.initialize({kDev});
    book.read_failed(kDev, Status::Unavailable, false);
    book.read_succeeded(kDev);
    book.read_failed(kDev, Status::Internal, false);

    EXPECT_FALSE(book.is_transport_lost(kDev));
    EXPECT_EQ(book.holding_auto_back(), std::vector<std::string>{kDev});
    EXPECT_TRUE(book.rearm().empty());
    EXPECT_TRUE(book.is_latched(kDev));

    EXPECT_EQ(book.take_due(), kDev);
    book.finished(kDev);
    EXPECT_TRUE(book.holding_auto_back().empty());
    EXPECT_EQ(book.rearm(), std::vector<std::string>{kDev});
}

// Without automation a return releases the device (#565).
TEST(DeviceLossBookTest, WithoutAutomationAReturnReleases) {
    DeviceLossBook book(DeviceLossBook::Release::OnReturn);
    book.initialize({kDev});
    book.read_failed(kDev, Status::Unavailable, false);

    EXPECT_TRUE(book.read_succeeded(kDev).reassert);
    EXPECT_FALSE(book.is_latched(kDev));
}

// A provider that did not answer is provider loss: the device is unavailable,
// and nothing latches (#301).
TEST(DeviceLossBookTest, ProviderLossLatchesNothing) {
    DeviceLossBook book;
    book.initialize({kDev});

    const auto change = book.provider_lost(kDev, false);
    EXPECT_TRUE(change.unavailable);
    EXPECT_FALSE(change.engaged);
    EXPECT_EQ(reach_of(book), (DeviceLossBook::Reach{false, false, false, true}));
    // Its first read the device fails is its loss.
    EXPECT_TRUE(book.read_failed(kDev, Status::Unavailable, false).engaged);
}

// While the runtime shuts down, no event goes out and no loss is reported
// (#350); a return still is.
TEST(DeviceLossBookTest, ShutdownSuppressesEventsAndLosses) {
    DeviceLossBook book;
    book.initialize({kDev, "p0/back"});
    book.read_failed("p0/back", Status::Unavailable, false);

    const auto failed = book.read_failed(kDev, Status::Unavailable, true);
    EXPECT_FALSE(failed.unavailable);
    EXPECT_FALSE(failed.engaged);
    EXPECT_FALSE(book.provider_lost(kDev, true).unavailable);
    EXPECT_EQ(reach_of(book), (DeviceLossBook::Reach{false, false, false, false}));

    const auto back = book.read_succeeded("p0/back");
    EXPECT_TRUE(back.available);
    EXPECT_TRUE(back.reassert);
}

// A restart that drops a device while it is not answering is a transport
// loss (#801); one already reported as a transport loss reports nothing more.
TEST(DeviceLossBookTest, ARestartThatDropsADarkDeviceLatchesIt) {
    DeviceLossBook book;
    book.initialize({kDev, "p0/known", "p0/fine", "p1/dark"});
    book.provider_lost(kDev, false);
    book.read_failed("p0/known", Status::Unavailable, false);
    book.provider_lost("p1/dark", false);

    const auto dropped = book.drop_unlisted("p0", {}, false);
    ASSERT_EQ(dropped.size(), 3U);
    for (const auto &[handle, change] : dropped) {
        EXPECT_TRUE(change.removed) << handle;
        EXPECT_EQ(change.engaged, handle == kDev) << handle;
        EXPECT_FALSE(book.reach(handle).has_value()) << handle;
    }
    EXPECT_TRUE(book.is_latched(kDev));
    EXPECT_FALSE(book.is_latched("p1/dark")) << "another provider's device is not dropped";
    EXPECT_TRUE(book.reach("p1/dark").has_value());
}

// A device a restart dropped during a loss keeps that loss: listed again, its
// first good read is a return, and its safe state is re-asserted (#424).
TEST(DeviceLossBookTest, ADeviceListedAgainKeepsItsLoss) {
    DeviceLossBook book;
    book.initialize({kDev, "p0/fine"});
    book.read_failed(kDev, Status::Unavailable, false);
    book.drop_unlisted("p0", {}, false);

    book.listed(kDev);
    book.listed("p0/fine");
    book.drop_unlisted("p0", {kDev, "p0/fine"}, false);
    EXPECT_EQ(reach_of(book), (DeviceLossBook::Reach{false, true, true, true}));
    EXPECT_EQ(reach_of(book, "p0/fine"), DeviceLossBook::Reach{}) << "dropped with no loss, it comes back as new";
    EXPECT_TRUE(book.read_succeeded(kDev).reassert);
}

// A device listed again by the same restart keeps what it had.
TEST(DeviceLossBookTest, ADeviceARestartKeepsKeepsItsState) {
    DeviceLossBook book;
    book.initialize({kDev});
    book.read_failed(kDev, Status::Internal, false);

    book.listed(kDev);
    EXPECT_TRUE(book.drop_unlisted("p0", {kDev}, false).empty());
    EXPECT_EQ(reach_of(book), (DeviceLossBook::Reach{false, true, false, true}));
}

// Reads of a device that is not listed change nothing.
TEST(DeviceLossBookTest, AnUnlistedDeviceIsNotChanged) {
    DeviceLossBook book;
    book.initialize({});
    EXPECT_FALSE(book.read_failed(kDev, Status::Unavailable, false).engaged);
    EXPECT_FALSE(book.is_latched(kDev));
    EXPECT_FALSE(book.reach(kDev).has_value());
}

// The re-assert queue is the worker's (#427): a device already due is not
// queued twice, one whose re-assert is running is queued again, and nothing is
// queued after stop().
TEST(DeviceLossBookTest, ReassertsAreDueAsTheWorkerQueuesThem) {
    DeviceLossBook book;
    book.initialize({kDev, "p0/b", "p0/c"});
    const auto lose_and_return = [&book](const std::string &handle) {
        book.read_failed(handle, Status::Unavailable, false);
        book.read_succeeded(handle);
    };
    lose_and_return(kDev);
    lose_and_return("p0/b");
    lose_and_return(kDev);
    EXPECT_EQ(book.due(), (std::vector<std::string>{kDev, "p0/b"}));

    EXPECT_EQ(book.take_due(), kDev);
    EXPECT_TRUE(book.is_running(kDev));
    lose_and_return(kDev);
    EXPECT_EQ(book.due(), (std::vector<std::string>{"p0/b", kDev}));
    book.finished(kDev);
    EXPECT_FALSE(book.is_running(kDev));

    book.stop();
    book.read_failed("p0/c", Status::Unavailable, false);
    EXPECT_TRUE(book.read_succeeded("p0/c").reassert);
    EXPECT_EQ(book.due(), (std::vector<std::string>{"p0/b", kDev})) << "asked after stop()";
    EXPECT_EQ(book.take_due(), "p0/b");
    EXPECT_EQ(book.take_due(), kDev);
    EXPECT_FALSE(book.take_due().has_value());
}

// What each input returns is what it changed: an availability event for each
// change of `unavailable_emitted`, a removal for each device no longer listed,
// `engaged` when the device latched, and `reassert` for the return of a
// latched device, which is then due. Random inputs, a fixed seed each.
TEST(DeviceLossBookTest, EachInputReturnsWhatItChanged) {
    struct Seen {
        std::optional<DeviceLossBook::Reach> reach;
        bool latched = false;
        bool due = false;
    };
    const std::vector<std::string> handles = {"p0/a", "p0/b", "p0/c"};
    const std::vector<Status> failures = {Status::Unavailable, Status::DeadlineExceeded, Status::Internal};
    int asked = 0;
    for (std::uint32_t seed = 0; seed < 200; ++seed) {
        SCOPED_TRACE(::testing::Message() << "seed " << seed);
        std::mt19937 rng(seed);
        const auto pick = [&rng](std::size_t n) { return std::uniform_int_distribution<std::size_t>(0, n - 1)(rng); };
        DeviceLossBook book(pick(2) == 0 ? DeviceLossBook::Release::OnAuto : DeviceLossBook::Release::OnReturn);
        book.initialize(handles);
        bool stopped = false;
        bool shutting_down = false;
        const auto seen = [&book](const std::string &handle) {
            const auto due = book.due();
            return Seen{book.reach(handle), book.is_latched(handle),
                        std::find(due.begin(), due.end(), handle) != due.end()};
        };
        const auto expect_change = [&](const std::string &handle, const Seen &before,
                                       const DeviceLossBook::Change &change, bool returned) {
            const Seen after = seen(handle);
            const bool listed = before.reach && after.reach;
            EXPECT_EQ(change.unavailable,
                      listed && !before.reach->unavailable_emitted && after.reach->unavailable_emitted)
                << handle;
            EXPECT_EQ(change.available,
                      listed && before.reach->unavailable_emitted && !after.reach->unavailable_emitted)
                << handle;
            EXPECT_EQ(change.removed, before.reach.has_value() && !after.reach.has_value()) << handle;
            EXPECT_EQ(change.engaged, !before.latched && after.latched) << handle;
            const bool reassert = returned && before.reach && before.reach->loss_reported && before.latched;
            EXPECT_EQ(change.reassert, reassert) << handle;
            if (reassert) {
                ++asked;
                if (stopped) {
                    EXPECT_EQ(after.due, before.due) << handle << ": queued after stop()";
                } else {
                    EXPECT_TRUE(after.due || book.is_running(handle)) << handle << " was asked for and is not due";
                }
            }
        };
        for (int step = 0; step < 60 && !::testing::Test::HasFailure(); ++step) {
            const std::string handle = handles[pick(handles.size())];
            const auto before = seen(handle);
            switch (pick(10)) {
                case 0:
                case 1:
                case 2:
                    expect_change(handle, before, book.read_succeeded(handle), true);
                    break;
                case 3:
                case 4:
                case 5:
                    expect_change(handle, before,
                                  book.read_failed(handle, failures[pick(failures.size())], shutting_down), false);
                    break;
                case 6:
                    expect_change(handle, before, book.provider_lost(handle, shutting_down), false);
                    break;
                case 7: {
                    // A restart listing a random subset of the devices.
                    std::vector<std::string> listed_now;
                    std::map<std::string, Seen> was;
                    for (const auto &h : handles) {
                        was[h] = seen(h);
                        if (pick(4) != 0) {
                            book.listed(h);
                            listed_now.push_back(h);
                        }
                    }
                    std::set<std::string> reported;
                    for (const auto &[h, change] : book.drop_unlisted("p0", listed_now, shutting_down)) {
                        reported.insert(h);
                        expect_change(h, was[h], change, false);
                    }
                    for (const auto &h : handles) {
                        EXPECT_EQ(reported.count(h) != 0,
                                  was[h].reach.has_value() &&
                                      std::find(listed_now.begin(), listed_now.end(), h) == listed_now.end())
                            << h;
                    }
                    break;
                }
                case 8: {
                    const auto released = book.rearm();
                    for (const auto &h : released) {
                        EXPECT_FALSE(book.is_latched(h)) << h;
                    }
                    if (const auto due = book.take_due()) {
                        book.finished(*due);
                    }
                    break;
                }
                default:
                    if (pick(4) == 0) {
                        book.stop();
                        stopped = true;
                    } else {
                        shutting_down = !shutting_down;
                    }
                    break;
            }
        }
    }
    EXPECT_GT(asked, 0) << "no return of a latched device: the inputs tested nothing";
}

// The poll threads tell the book; the automation thread and HTTP read it.
TEST(DeviceLossBookTest, ConcurrentInputsAndReadsAreSafe) {
    DeviceLossBook book;
    const std::vector<std::string> handles = {"p0/a", "p0/b", "p0/c", "p0/d"};
    book.initialize(handles);
    std::atomic<bool> done{false};
    std::thread reader([&] {
        while (!done.load()) {
            for (const auto &handle : handles) {
                (void)book.is_latched(handle);
                (void)book.reach(handle);
            }
            (void)book.latched();
        }
    });
    std::vector<std::thread> writers;
    for (const auto &handle : handles) {
        writers.emplace_back([&book, handle] {
            for (int i = 0; i < 2000; ++i) {
                book.read_failed(handle, Status::Unavailable, false);
                book.read_succeeded(handle);
            }
        });
    }
    for (auto &writer : writers) {
        writer.join();
    }
    done.store(true);
    reader.join();
    EXPECT_EQ(book.latched(), handles) << "sorted";
    EXPECT_EQ(book.due().size(), handles.size()) << "each device due once, as nothing took them";
}
