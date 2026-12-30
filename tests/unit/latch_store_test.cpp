// anolishq/anolis#482: the software stop's latch on disk.

#include "control/latch_store.hpp"

#include <gtest/gtest.h>

#include <chrono>
#include <filesystem>
#include <format>
#include <fstream>
#include <nlohmann/json.hpp>
#include <random>
#include <sstream>
#include <stdexcept>
#include <string>
#include <system_error>
#include <vector>

#ifndef _WIN32
#include <unistd.h>
#endif

using anolis::control::LatchStore;
using anolis::control::PersistedLatch;

namespace {

std::filesystem::path fresh_dir(const std::string &name) {
    const auto dir = std::filesystem::path(::testing::TempDir()) / name;
    std::filesystem::remove_all(dir);
    return dir;
}

void write_raw(const LatchStore &store, const std::string &body) {
    std::filesystem::create_directories(store.path().parent_path());
    std::ofstream(store.path()) << body;
}

// A config directory that exists, for a project `name` whose data is in `root`.
std::string project(const std::filesystem::path &root, const std::string &name) {
    const auto dir = root / "projects" / name / "config";
    std::filesystem::create_directories(dir);
    return dir.string();
}

// The same for a project whose directory is not there.
std::string gone(const std::filesystem::path &root, const std::string &name) {
    return (root / "projects" / name / "config").string();
}

}  // namespace

TEST(LatchStoreTest, NoFileMeansUnlatched) {
    LatchStore store(fresh_dir("latch-absent"), "/srv/rig/config");
    EXPECT_EQ(store.load().state, PersistedLatch::State::Absent);
}

TEST(LatchStoreTest, ASavedLatchReadsBackWithItsTime) {
    LatchStore store(fresh_dir("latch-saved"), "/srv/rig/config");
    std::string error;
    ASSERT_TRUE(store.save(1700000000123, "operator", error)) << error;

    const auto loaded = store.load();
    EXPECT_EQ(loaded.state, PersistedLatch::State::Latched);
    EXPECT_EQ(loaded.latched_at_epoch_ms, 1700000000123);
    EXPECT_FALSE(std::filesystem::exists(store.path().string() + ".tmp"));
}

// #748: such a directory was stored with its bad bytes replaced, and so never
// matched itself: its own latch read back as another directory's.
TEST(LatchStoreTest, AConfigDirectoryThatIsNotUtf8ReadsBackAsItself) {
    LatchStore store(fresh_dir("latch-not-utf8"), "/srv/caf\xE9/config");
    std::string error;
    ASSERT_TRUE(store.save(1700000000123, "operator", error)) << error;

    const auto loaded = store.load();
    EXPECT_EQ(loaded.state, PersistedLatch::State::Latched) << loaded.detail;
    EXPECT_EQ(loaded.latched_at_epoch_ms, 1700000000123);
    EXPECT_NE(loaded.detail.find("records a software stop (operator)"), std::string::npos) << loaded.detail;
}

// \xE8 and \xE9 are replaced by the same character, \xEF\xBF\xBD.
TEST(LatchStoreTest, ConfigDirectoriesThatLookTheSameOnceReplacedAreNotEqual) {
    const auto dir = fresh_dir("latch-look-alike");
    const std::vector<std::string> alike{"/srv/caf\xE9", "/srv/caf\xE8", "/srv/caf\xEF\xBF\xBD"};
    for (const auto &saved : alike) {
        LatchStore from(dir, saved);
        std::string error;
        ASSERT_TRUE(from.save(1, "operator", error)) << error;
        for (const auto &read : alike) {
            LatchStore as(fresh_dir("latch-look-alike-read"), read);
            std::filesystem::create_directories(as.path().parent_path());
            std::filesystem::copy_file(from.path(), as.path());
            EXPECT_EQ(as.load().state,
                      saved == read ? PersistedLatch::State::Latched : PersistedLatch::State::Unreadable);
        }
    }
}

// What 0.20.0 wrote. For a directory that is not UTF-8 it reads as it did there.
TEST(LatchStoreTest, FilesOfReleasedVersionsLoadAsBefore) {
    LatchStore utf8(fresh_dir("latch-released"), "/srv/caf\xC3\xA9/config");
    write_raw(utf8,
              "{\"config_dir\":\"/srv/caf\xC3\xA9/config\",\"latched\":true,\"latched_at_epoch_ms\":5,"
              "\"reason\":\"operator\",\"schema_version\":1}\n");
    const auto loaded = utf8.load();
    EXPECT_EQ(loaded.state, PersistedLatch::State::Latched) << loaded.detail;
    EXPECT_EQ(loaded.latched_at_epoch_ms, 5);

    LatchStore other(fresh_dir("latch-released-not-utf8"), "/srv/caf\xE9/config");
    write_raw(other,
              "{\"config_dir\":\"/srv/caf\xEF\xBF\xBD/config\",\"latched\":true,\"latched_at_epoch_ms\":5,"
              "\"reason\":\"operator\",\"schema_version\":1}\n");
    EXPECT_EQ(other.load().state, PersistedLatch::State::Unreadable);
}

// A directory that is UTF-8 is written as 0.20.0 did, byte for byte.
TEST(LatchStoreTest, AUtf8ConfigDirectoryIsWrittenAsBefore) {
    LatchStore store(fresh_dir("latch-same-bytes"), "/srv/caf\xC3\xA9/config");
    std::string error;
    ASSERT_TRUE(store.save(5, "operator", error)) << error;
    std::stringstream written;
    written << std::ifstream(store.path(), std::ios::binary).rdbuf();
    EXPECT_EQ(written.str(),
              "{\"config_dir\":\"/srv/caf\xC3\xA9/config\",\"latched\":true,\"latched_at_epoch_ms\":5,"
              "\"reason\":\"operator\",\"schema_version\":1}\n");
}

TEST(LatchStoreTest, ConfigDirBytesThatAreNotHexFailTowardHeld) {
    for (const std::string bytes : {"\"2f7\"", "\"zz\"", "\"2f+1\"", "\"\"", "7", "null"}) {
        SCOPED_TRACE(bytes);
        LatchStore store(fresh_dir("latch-bad-hex"), "/srv/rig/config");
        write_raw(store, R"({"latched": true, "config_dir": "/srv/rig/config", "config_dir_bytes": )" + bytes + "}");
        EXPECT_EQ(store.load().state, PersistedLatch::State::Unreadable);
    }
}

// On Windows a path cannot be made of bytes the code page lacks, as after a
// change of the code page. Not knowing whether the project is there latches.
TEST(LatchStoreTest, ARecordedDirectoryNoPathCanBeMadeOfFailsTowardHeld) {
    const auto dir = fresh_dir("latch-no-path");
    std::string error;
    ASSERT_TRUE(LatchStore(dir, project(dir, "stopped")).save(5, "operator", error)) << error;
    const std::string other = project(dir, "other");
    ASSERT_EQ(LatchStore(dir, other).load().state, PersistedLatch::State::Absent) << "control: it is still there";

    LatchStore store(dir, other, {}, [](const std::string &) -> std::filesystem::path {
        throw std::system_error(std::make_error_code(std::errc::illegal_byte_sequence));
    });
    const auto loaded = store.load();
    EXPECT_EQ(loaded.state, PersistedLatch::State::Latched);
    EXPECT_EQ(loaded.latched_at_epoch_ms, 5);
    EXPECT_NE(loaded.detail.find("which could not be checked"), std::string::npos) << loaded.detail;
}

// exists() would stop at the NUL and find the directory before it.
TEST(LatchStoreTest, ARecordedDirectoryWithANulFailsTowardHeld) {
    const auto dir = fresh_dir("latch-nul");
    const std::string there = project(dir, "a");
    std::string hex;
    for (const unsigned char c : there) {
        hex += std::format("{:02x}", c);
    }
    for (const auto &named : {nlohmann::json{{"config_dir", there + std::string("\0x", 2)}},
                              nlohmann::json{{"config_dir", there}, {"config_dir_bytes", hex + "0078"}}}) {
        SCOPED_TRACE(named.dump());
        auto record = named;
        record["latched"] = true;
        write_raw(LatchStore(dir, there), record.dump());
        const auto loaded = LatchStore(dir, project(dir, "b")).load();
        EXPECT_EQ(loaded.state, PersistedLatch::State::Unreadable);
        EXPECT_NE(loaded.detail.find("does not name a config directory"), std::string::npos) << loaded.detail;
    }
}

TEST(LatchStoreTest, AStoppedProjectThatIsNotUtf8AndStillThereLatchesNoOther) {
    const auto dir = fresh_dir("latch-not-utf8-neighbour");
    std::error_code ec;
    const auto stopped = dir / "projects" / "caf\xE9";
    if (!std::filesystem::create_directories(stopped, ec)) {
        GTEST_SKIP() << "this file system takes no such name: " << ec.message();
    }
    std::string error;
    ASSERT_TRUE(LatchStore(dir, stopped.string()).save(1, "operator", error)) << error;

    const auto loaded = LatchStore(dir, project(dir, "b")).load();
    EXPECT_EQ(loaded.state, PersistedLatch::State::Absent) << loaded.detail;
    ASSERT_EQ(loaded.not_applied.size(), 1u);
    EXPECT_NE(loaded.not_applied[0].find("another project that is still there"), std::string::npos);
}

TEST(LatchStoreTest, AClearFromAConfigDirectoryThatIsNotUtf8Lasts) {
    const auto dir = fresh_dir("latch-not-utf8-clear");
    std::string error;
    ASSERT_TRUE(LatchStore(dir, gone(dir, "before")).save(1, "operator", error)) << error;

    LatchStore store(dir, "/srv/caf\xE9/config");
    ASSERT_EQ(store.load().state, PersistedLatch::State::Latched);
    ASSERT_TRUE(store.remove(error)) << error;
    EXPECT_EQ(LatchStore(dir, "/srv/caf\xE9/config").load().state, PersistedLatch::State::Absent);
    EXPECT_EQ(LatchStore(dir, "/srv/caf\xE8/config").load().state, PersistedLatch::State::Latched)
        << "another directory's clear counted";
}

// Not a name the runtime gives, but any .json beside its own is read.
TEST(LatchStoreTest, AClearOfAFileWhoseNameIsNotUtf8Lasts) {
    const auto dir = fresh_dir("latch-not-utf8-name");
    LatchStore store(dir, "/srv/rig/config");
    write_raw(store, "");
    std::filesystem::remove(store.path());
    const auto stray = dir / "estop" / "caf\xE9.json";
    std::ofstream(stray) << "not a record";
    if (!std::filesystem::exists(stray)) {
        GTEST_SKIP() << "this file system takes no such name";
    }
    ASSERT_EQ(store.load().state, PersistedLatch::State::Unreadable);
    std::string error;
    ASSERT_TRUE(store.remove(error)) << error;
    const auto loaded = store.load();
    EXPECT_EQ(loaded.state, PersistedLatch::State::Absent) << loaded.detail;
}

// #748: a stop saves its latch before it makes its calls.
TEST(LatchStoreTest, ASaveThatThrowsInsideFailsWithTheReasonAndLeavesTheOldFile) {
    const auto dir = fresh_dir("latch-throws");
    std::string error;
    ASSERT_TRUE(LatchStore(dir, "/srv/rig/config").save(1, "first", error)) << error;

    LatchStore throwing(dir, "/srv/rig/config",
                        [](const std::filesystem::path &, bool) -> bool { throw std::runtime_error("no disk"); });
    EXPECT_FALSE(throwing.save(2, "second", error));
    EXPECT_EQ(error, "internal error: no disk");
    LatchStore odd(dir, "/srv/rig/config", [](const std::filesystem::path &, bool) -> bool { throw 7; });
    EXPECT_FALSE(odd.save(3, "third", error));
    EXPECT_EQ(error, "internal error: not a std::exception");

    EXPECT_FALSE(std::filesystem::exists(throwing.path().string() + ".tmp"));
    EXPECT_EQ(LatchStore(dir, "/srv/rig/config").load().latched_at_epoch_ms, 1);
}

TEST(LatchStoreTest, RemoveLeavesNothingAndIsIdempotent) {
    LatchStore store(fresh_dir("latch-removed"), "/srv/rig/config");
    std::string error;
    EXPECT_TRUE(store.remove(error)) << error;  // nothing there yet, not even the directory
    ASSERT_TRUE(store.save(1, "operator", error)) << error;
    ASSERT_TRUE(store.remove(error)) << error;
    EXPECT_FALSE(std::filesystem::exists(store.path()));
    EXPECT_EQ(store.load().state, PersistedLatch::State::Absent);
}

TEST(LatchStoreTest, ACorruptFileFailsTowardHeld) {
    for (const std::string body : {"not json", "{}", "{\"latched\": false}", "[]", ""}) {
        SCOPED_TRACE(body);
        LatchStore store(fresh_dir("latch-corrupt"), "/srv/rig/config");
        write_raw(store, body);

        const auto loaded = store.load();
        EXPECT_EQ(loaded.state, PersistedLatch::State::Unreadable);
        EXPECT_NE(loaded.detail.find("not a valid latch record"), std::string::npos) << loaded.detail;
    }
}

TEST(LatchStoreTest, AFileNamingAnotherConfigDirectoryFailsTowardHeld) {
    // A hash collision, or a file copied between machines: never silently ours.
    LatchStore store(fresh_dir("latch-other-dir"), "/srv/rig/config");
    write_raw(store, R"({"schema_version": 1, "latched": true, "latched_at_epoch_ms": 5, "config_dir": "/elsewhere"})");

    const auto loaded = store.load();
    EXPECT_EQ(loaded.state, PersistedLatch::State::Unreadable);
    EXPECT_NE(loaded.detail.find("does not name this config directory"), std::string::npos) << loaded.detail;
}

TEST(LatchStoreTest, TwoConfigDirectoriesSharingADataDirAreIndependent) {
    const auto dir = fresh_dir("latch-shared");
    LatchStore a(dir, project(dir, "a"));
    LatchStore b(dir, project(dir, "b"));
    std::string error;
    ASSERT_TRUE(a.save(1, "operator", error)) << error;

    EXPECT_NE(a.path(), b.path());
    EXPECT_EQ(a.load().state, PersistedLatch::State::Latched);
    EXPECT_EQ(b.load().state, PersistedLatch::State::Absent);
}

// #1013: the file is keyed by the config directory, so a moved project looked
// for another file, found none and started unlatched.
TEST(LatchStoreTest, AStopOfAProjectThatMovedIsFoundAndClearedOnce) {
    const auto dir = fresh_dir("latch-moved");
    const std::string before = project(dir, "before");
    std::string error;
    ASSERT_TRUE(LatchStore(dir, before).save(1700000000123, "operator", error)) << error;
    std::filesystem::rename(dir / "projects" / "before", dir / "projects" / "after");

    LatchStore moved(dir, (dir / "projects" / "after" / "config").string());
    const auto loaded = moved.load();
    EXPECT_EQ(loaded.state, PersistedLatch::State::Latched);
    EXPECT_EQ(loaded.latched_at_epoch_ms, 1700000000123);
    EXPECT_NE(loaded.detail.find(before), std::string::npos) << loaded.detail;
    EXPECT_EQ(moved.load().state, PersistedLatch::State::Latched);  // until a clear

    ASSERT_TRUE(moved.remove(error)) << error;
    EXPECT_EQ(moved.load().state, PersistedLatch::State::Absent);
}

TEST(LatchStoreTest, OneClearCoversAStopPressedAfterAMove) {
    const auto dir = fresh_dir("latch-moved-pressed");
    const std::string after = project(dir, "after");
    std::string error;
    ASSERT_TRUE(LatchStore(dir, gone(dir, "before")).save(1, "operator", error)) << error;
    ASSERT_TRUE(LatchStore(dir, gone(dir, "older")).save(1, "operator", error)) << error;
    ASSERT_TRUE(LatchStore(dir, after).save(2, "operator", error)) << error;

    LatchStore store(dir, after);
    const auto loaded = store.load();
    EXPECT_EQ(loaded.latched_at_epoch_ms, 2);
    EXPECT_NE(loaded.detail.find("before"), std::string::npos) << loaded.detail;
    EXPECT_NE(loaded.detail.find("older"), std::string::npos) << loaded.detail;
    ASSERT_TRUE(store.remove(error)) << error;
    EXPECT_EQ(store.load().state, PersistedLatch::State::Absent);
}

// A directory that is gone can come back (a disk mounted again, a parent folder
// renamed), so nothing another project does may remove its stop.
TEST(LatchStoreTest, NoOtherProjectRemovesAStop) {
    const auto dir = fresh_dir("latch-comes-back");
    const std::string a_dir = project(dir, "a");
    const auto a_path = dir / "projects" / "a";
    LatchStore a(dir, a_dir);
    std::string error;
    ASSERT_TRUE(a.save(1, "operator", error)) << error;
    std::filesystem::rename(a_path, dir / "away");

    LatchStore b(dir, project(dir, "b"));
    ASSERT_EQ(b.load().state, PersistedLatch::State::Latched);
    ASSERT_TRUE(b.save(2, "operator", error)) << error;
    EXPECT_TRUE(std::filesystem::exists(a.path()));
    ASSERT_TRUE(b.remove(error)) << error;
    EXPECT_EQ(b.load().state, PersistedLatch::State::Absent);

    std::filesystem::rename(dir / "away", a_path);
    EXPECT_EQ(a.load().state, PersistedLatch::State::Latched);
}

TEST(LatchStoreTest, AParentFolderRenamedKeepsTheStoppedProjectStopped) {
    const auto dir = fresh_dir("latch-parent-renamed");
    std::string error;
    ASSERT_TRUE(LatchStore(dir, project(dir, "a")).save(1, "operator", error)) << error;
    project(dir, "b");
    std::filesystem::rename(dir / "projects", dir / "work");

    // b, never stopped, cannot tell a's stop from its own; clearing it is not clearing a.
    LatchStore b(dir, (dir / "work" / "b" / "config").string());
    EXPECT_EQ(b.load().state, PersistedLatch::State::Latched);
    ASSERT_TRUE(b.remove(error)) << error;
    EXPECT_EQ(b.load().state, PersistedLatch::State::Absent);
    EXPECT_EQ(LatchStore(dir, (dir / "work" / "a" / "config").string()).load().state, PersistedLatch::State::Latched);
}

TEST(LatchStoreTest, AClearKeepsWhatEarlierClearsCovered) {
    const auto dir = fresh_dir("latch-cleared-twice");
    LatchStore first(dir, gone(dir, "first"));
    LatchStore second(dir, gone(dir, "second"));
    LatchStore store(dir, project(dir, "a"));
    std::string error;
    ASSERT_TRUE(first.save(1, "operator", error)) << error;
    ASSERT_EQ(store.load().state, PersistedLatch::State::Latched);
    ASSERT_TRUE(store.remove(error)) << error;

    // The same time and write time as the first: only the name differs.
    ASSERT_TRUE(second.save(1, "operator", error)) << error;
    std::filesystem::last_write_time(second.path(), std::filesystem::last_write_time(first.path()));
    const auto loaded = store.load();
    EXPECT_EQ(loaded.state, PersistedLatch::State::Latched);
    EXPECT_NE(loaded.detail.find("second"), std::string::npos) << loaded.detail;
    ASSERT_TRUE(store.remove(error)) << error;

    const auto cleared = store.load();
    EXPECT_EQ(cleared.state, PersistedLatch::State::Absent) << cleared.detail;
    EXPECT_EQ(cleared.not_applied.size(), 2U);  // still said, for a project moved to this path since
}

TEST(LatchStoreTest, ALaterStopWithTheSameWriteTimeLatchesAgain) {
    const auto dir = fresh_dir("latch-same-write-time");
    LatchStore before(dir, gone(dir, "before"));
    LatchStore store(dir, project(dir, "a"));
    std::string error;
    ASSERT_TRUE(before.save(1, "operator", error)) << error;
    const auto written = std::filesystem::last_write_time(before.path());
    ASSERT_EQ(store.load().state, PersistedLatch::State::Latched);
    ASSERT_TRUE(store.remove(error)) << error;
    ASSERT_TRUE(before.save(2, "operator", error)) << error;
    std::filesystem::last_write_time(before.path(), written);
    EXPECT_EQ(store.load().state, PersistedLatch::State::Latched);
}

// With no latch time to go by, the write time tells a later file from the one
// that was cleared.
TEST(LatchStoreTest, AFileThatIsNotARecordLatchesAgainWhenWrittenAgain) {
    const auto dir = fresh_dir("latch-corrupt-again");
    LatchStore store(dir, project(dir, "a"));
    std::filesystem::create_directories(dir / "estop");
    const auto other = dir / "estop" / "0123456789abcdef.json";
    std::ofstream(other) << "not json";
    std::string error;
    ASSERT_EQ(store.load().state, PersistedLatch::State::Unreadable);
    ASSERT_TRUE(store.remove(error)) << error;
    ASSERT_EQ(store.load().state, PersistedLatch::State::Absent);
    std::filesystem::last_write_time(other, std::filesystem::last_write_time(other) + std::chrono::seconds(1));
    EXPECT_EQ(store.load().state, PersistedLatch::State::Unreadable);
}

// A runtime that latches for another file writes its own (attach_latch_store).
// Projects that cannot see each other's directory must not latch each other
// for those files, or some order of clears and restarts never ends.
TEST(LatchStoreTest, ProjectsHeldForOneStopAreClearedInAnyOrder) {
    const std::vector<std::string> names = {"b", "c", "d"};
    for (unsigned seed = 0; seed < 50; ++seed) {
        SCOPED_TRACE(seed);
        const auto dir = fresh_dir("latch-each-other");
        std::string error;
        ASSERT_TRUE(LatchStore(dir, gone(dir, "before")).save(7, "operator", error)) << error;
        // None of the directories exists, as seen from the others. A runtime
        // clears what it read when it started, so a store lives from start to clear.
        std::vector<LatchStore> stores;
        for (const auto &name : names) {
            stores.emplace_back(dir, gone(dir, name));
        }
        std::vector<bool> latched(stores.size());
        const auto start = [&](std::size_t i) {
            const auto loaded = stores[i].load();
            latched[i] = loaded.state != PersistedLatch::State::Absent;
            if (latched[i] && !loaded.own_file) {
                EXPECT_TRUE(stores[i].save(loaded.latched_at_epoch_ms.value_or(0), "found", error, true)) << error;
            }
        };
        for (std::size_t i = 0; i < stores.size(); ++i) {
            start(i);
            ASSERT_TRUE(latched[i]);
        }
        std::mt19937 random(seed);
        std::vector<int> clears(stores.size());
        for (int step = 0; step < 60; ++step) {
            const std::size_t i = random() % stores.size();
            if (latched[i] && random() % 2 == 0) {
                EXPECT_TRUE(stores[i].remove(error)) << error;
                latched[i] = false;
                ++clears[i];
            } else {
                start(i);
            }
        }
        for (std::size_t i = 0; i < stores.size(); ++i) {
            EXPECT_LE(clears[i], 1) << names[i];
        }
    }
}

// Its own stop file can be gone by then: cleared at the old path by a copy.
TEST(LatchStoreTest, AProjectHeldForAnothersStopThatMovesIsReported) {
    const auto dir = fresh_dir("latch-found-moved");
    std::string error;
    ASSERT_TRUE(LatchStore(dir, gone(dir, "before")).save(7, "found earlier", error, true)) << error;
    ASSERT_TRUE(LatchStore(dir, project(dir, "there")).save(7, "found earlier", error, true)) << error;
    const auto loaded = LatchStore(dir, project(dir, "after")).load();
    EXPECT_EQ(loaded.state, PersistedLatch::State::Absent);
    ASSERT_EQ(loaded.not_applied.size(), 1U);  // not the one whose project is still there
    EXPECT_NE(loaded.not_applied[0].find("before"), std::string::npos) << loaded.not_applied[0];
}

TEST(LatchStoreTest, AStopFoundForAnotherProjectIsSaidToBeOnlyThat) {
    const auto dir = fresh_dir("latch-found-only");
    LatchStore store(dir, project(dir, "a"));
    std::string error;
    ASSERT_TRUE(store.save(7, "found", error, true)) << error;
    EXPECT_TRUE(store.load().found_only);
    EXPECT_EQ(store.load().state, PersistedLatch::State::Latched);
    ASSERT_TRUE(store.save(8, "operator", error)) << error;
    EXPECT_FALSE(store.load().found_only);
}

TEST(LatchStoreTest, TheReasonGivenWithAStopIsReadBack) {
    const auto dir = fresh_dir("latch-reason");
    LatchStore store(dir, project(dir, "a"));
    std::string error;
    ASSERT_TRUE(store.save(1, "guard door open", error)) << error;
    const auto loaded = store.load();
    EXPECT_NE(loaded.detail.find("guard door open"), std::string::npos) << loaded.detail;

    std::filesystem::rename(dir / "projects" / "a", dir / "projects" / "b");
    const auto moved = LatchStore(dir, (dir / "projects" / "b" / "config").string()).load();
    EXPECT_NE(moved.detail.find("guard door open"), std::string::npos) << moved.detail;
}

TEST(LatchStoreTest, OnlyThisProjectsOwnFileCountsAsItsOwn) {
    const auto dir = fresh_dir("latch-own-file");
    LatchStore store(dir, project(dir, "a"));
    std::string error;
    ASSERT_TRUE(LatchStore(dir, gone(dir, "before")).save(1, "operator", error)) << error;
    EXPECT_FALSE(store.load().own_file);
    write_raw(store, "not json");
    EXPECT_TRUE(store.load().own_file);
}

TEST(LatchStoreTest, AStopPressedAfterAClearLatchesAgain) {
    const auto dir = fresh_dir("latch-cleared-then-new");
    LatchStore before(dir, gone(dir, "before"));
    LatchStore store(dir, project(dir, "a"));
    std::string error;
    ASSERT_TRUE(before.save(1, "operator", error)) << error;
    ASSERT_EQ(store.load().state, PersistedLatch::State::Latched);
    ASSERT_TRUE(before.save(2, "operator", error)) << error;
    // Set apart by hand: two writes in one test can share a clock tick.
    std::filesystem::last_write_time(before.path(),
                                     std::filesystem::last_write_time(before.path()) + std::chrono::seconds(1));
    ASSERT_TRUE(store.remove(error)) << error;  // clears the stop that was read, not the later one

    const auto loaded = store.load();
    EXPECT_EQ(loaded.state, PersistedLatch::State::Latched);
    EXPECT_EQ(loaded.latched_at_epoch_ms, 2);
}

TEST(LatchStoreTest, AStopOfAProjectThatIsStillThereIsReportedNotApplied) {
    const auto dir = fresh_dir("latch-neighbour");
    LatchStore a(dir, project(dir, "a"));
    LatchStore b(dir, project(dir, "b"));
    std::string error;
    ASSERT_TRUE(a.save(1, "operator", error)) << error;

    const auto loaded = b.load();
    EXPECT_EQ(loaded.state, PersistedLatch::State::Absent);
    ASSERT_EQ(loaded.not_applied.size(), 1U);
    EXPECT_NE(loaded.not_applied[0].find(a.path().string()), std::string::npos) << loaded.not_applied[0];
    ASSERT_TRUE(b.remove(error)) << error;
    EXPECT_EQ(a.load().state, PersistedLatch::State::Latched);
    EXPECT_TRUE(a.load().not_applied.empty());
}

TEST(LatchStoreTest, AnotherFileThatIsNotALatchRecordFailsTowardHeld) {
    for (const std::string body : {"not json", R"({"schema_version": 1, "latched": true})"}) {
        SCOPED_TRACE(body);
        const auto dir = fresh_dir("latch-other-corrupt");
        LatchStore store(dir, project(dir, "a"));
        std::filesystem::create_directories(dir / "estop");
        const auto other = dir / "estop" / "0123456789abcdef.json";
        std::ofstream(other) << body;

        const auto loaded = store.load();
        EXPECT_EQ(loaded.state, PersistedLatch::State::Unreadable);
        EXPECT_NE(loaded.detail.find("0123456789abcdef.json"), std::string::npos) << loaded.detail;

        std::string error;
        ASSERT_TRUE(store.remove(error)) << error;
        EXPECT_TRUE(std::filesystem::exists(other));
        EXPECT_EQ(store.load().state, PersistedLatch::State::Absent);
    }
}

TEST(LatchStoreTest, ATemporaryFileLeftByACrashIsNotALatch) {
    const auto dir = fresh_dir("latch-tmp");
    LatchStore store(dir, project(dir, "a"));
    std::filesystem::create_directories(dir / "estop");
    std::ofstream(dir / "estop" / "0123456789abcdef.json.tmp") << "half";
    EXPECT_EQ(store.load().state, PersistedLatch::State::Absent);
}

TEST(LatchStoreTest, AListOfClearedStopsThatIsNotOursOrNotReadableClearsNothing) {
    const auto dir = fresh_dir("latch-cleared-corrupt");
    LatchStore store(dir, project(dir, "a"));
    std::string error;
    ASSERT_TRUE(LatchStore(dir, gone(dir, "before")).save(1, "operator", error)) << error;
    ASSERT_EQ(store.load().state, PersistedLatch::State::Latched);
    ASSERT_TRUE(store.remove(error)) << error;
    auto list = store.path();
    list.replace_extension(".cleared");
    std::stringstream text;
    text << std::ifstream(list).rdbuf();
    auto doc = nlohmann::json::parse(text.str());
    doc["config_dir"] = "/elsewhere";
    for (const std::string &body : {doc.dump(), std::string("half")}) {
        SCOPED_TRACE(body);
        std::ofstream(list, std::ios::trunc) << body;
        EXPECT_EQ(store.load().state, PersistedLatch::State::Latched);
    }
}

#ifdef _WIN32
TEST(LatchStoreTest, AFolderRenamedOnlyInCaseKeepsItsStop) {
    const auto dir = fresh_dir("latch-case");
    const std::string before = project(dir, "rig");
    std::string error;
    ASSERT_TRUE(LatchStore(dir, before).save(1, "operator", error)) << error;
    std::filesystem::rename(dir / "projects" / "rig", dir / "projects" / "RIG");
    const auto loaded = LatchStore(dir, (dir / "projects" / "RIG" / "config").string()).load();
    EXPECT_EQ(loaded.state, PersistedLatch::State::Latched);
    EXPECT_NE(loaded.detail.find("under another name"), std::string::npos) << loaded.detail;
}
#else
// A file whose write time cannot be read cannot be noted as cleared.
TEST(LatchStoreTest, AClearThatCannotNameAStopSaysSo) {
    const auto dir = fresh_dir("latch-dangling");
    LatchStore store(dir, project(dir, "a"));
    std::filesystem::create_directories(dir / "estop");
    std::filesystem::create_symlink(dir / "nowhere", dir / "estop" / "0123456789abcdef.json");
    ASSERT_EQ(store.load().state, PersistedLatch::State::Unreadable);
    std::string error;
    EXPECT_FALSE(store.remove(error));
    EXPECT_NE(error.find("0123456789abcdef.json"), std::string::npos) << error;
}

TEST(LatchStoreTest, AProjectReachedThroughALinkAtItsOldPathKeepsItsStop) {
    const auto dir = fresh_dir("latch-linked");
    const std::string before = project(dir, "before");
    std::string error;
    ASSERT_TRUE(LatchStore(dir, before).save(1, "operator", error)) << error;
    std::filesystem::rename(dir / "projects" / "before", dir / "projects" / "after");
    std::filesystem::create_directory_symlink(dir / "projects" / "after", dir / "projects" / "before");

    LatchStore moved(dir, (dir / "projects" / "after" / "config").string());
    EXPECT_EQ(moved.load().state, PersistedLatch::State::Latched);
    ASSERT_TRUE(moved.remove(error)) << error;
    EXPECT_EQ(moved.load().state, PersistedLatch::State::Absent);
}

TEST(LatchStoreTest, AProjectReachedThroughALinkKeepsALatchForAnothersStop) {
    const auto dir = fresh_dir("latch-linked-found");
    std::string error;
    ASSERT_TRUE(LatchStore(dir, project(dir, "before")).save(1, "found", error, true)) << error;
    std::filesystem::rename(dir / "projects" / "before", dir / "projects" / "after");
    std::filesystem::create_directory_symlink(dir / "projects" / "after", dir / "projects" / "before");
    const auto loaded = LatchStore(dir, (dir / "projects" / "after" / "config").string()).load();
    EXPECT_EQ(loaded.state, PersistedLatch::State::Latched);
}

// Permissions do not bind root.
TEST(LatchStoreTest, WhatCannotBeCheckedFailsTowardHeld) {
    if (::geteuid() == 0) {
        GTEST_SKIP() << "needs a user that permissions apply to";
    }
    namespace fs = std::filesystem;
    const auto dir = fresh_dir("latch-denied");
    const std::string hidden = project(dir, "hidden");
    LatchStore store(dir, project(dir, "a"));
    std::string error;
    ASSERT_TRUE(LatchStore(dir, hidden).save(1, "operator", error)) << error;

    const auto closed = dir / "projects" / "hidden";
    fs::permissions(closed, fs::perms::none);
    const auto loaded = store.load();
    fs::permissions(closed, fs::perms::owner_all);
    EXPECT_EQ(loaded.state, PersistedLatch::State::Latched);
    EXPECT_NE(loaded.detail.find("could not be checked"), std::string::npos) << loaded.detail;

    // A directory that cannot be listed: held, and a clear cannot say what it cleared.
    fs::permissions(dir / "estop", fs::perms::owner_write | fs::perms::owner_exec);
    const auto unlisted = store.load();
    const bool cleared = store.remove(error);
    fs::permissions(dir / "estop", fs::perms::owner_all);
    EXPECT_EQ(unlisted.state, PersistedLatch::State::Unreadable);
    EXPECT_FALSE(cleared);
    EXPECT_NE(error.find("could not be read"), std::string::npos) << error;

    // A clear that cannot be written down is reported too.
    const auto there = dir / "projects" / "hidden";
    fs::rename(there, dir / "away");
    ASSERT_EQ(store.load().state, PersistedLatch::State::Latched);
    fs::permissions(dir / "estop", fs::perms::owner_read | fs::perms::owner_exec);
    const bool noted = store.remove(error);
    fs::permissions(dir / "estop", fs::perms::owner_all);
    EXPECT_FALSE(noted);
    EXPECT_EQ(store.load().state, PersistedLatch::State::Latched);

    // So is an own file that cannot be removed, with both reasons.
    ASSERT_TRUE(store.save(2, "operator", error)) << error;
    ASSERT_EQ(store.load().latched_at_epoch_ms, 2);
    fs::permissions(dir / "estop", fs::perms::owner_read | fs::perms::owner_exec);
    const bool removed = store.remove(error);
    fs::permissions(dir / "estop", fs::perms::owner_all);
    EXPECT_FALSE(removed);
    EXPECT_NE(error.find("cannot remove"), std::string::npos) << error;
    EXPECT_NE(error.find("cannot write"), std::string::npos) << error;
}
#endif

TEST(LatchStoreTest, TheFileNameIsAStableHashOfTheConfigDirectory) {
    // Pinned: a build that hashed differently would not find the latch an
    // older one left behind.
    EXPECT_EQ(LatchStore::path_for("data", "/opt/anolis/config"),
              std::filesystem::path("data") / "estop" / "6480874c9c5e048b.json");
}

// #1077: with runtime.data_dir_must_exist, a data_dir that is missing or has no
// marker is a disk that is not there, not a new store.
TEST(LatchStoreTest, MissingStoreNamesAMissingDirectoryAndAMissingMarker) {
    const auto dir = fresh_dir("anolis-1077-missing");
    auto why = LatchStore::missing_store(dir);
    ASSERT_TRUE(why.has_value());
    EXPECT_NE(why->find("does not exist"), std::string::npos) << *why;

    std::filesystem::create_directories(dir / "runs");  // what the bug leaves on the wrong disk
    why = LatchStore::missing_store(dir);
    ASSERT_TRUE(why.has_value());
    EXPECT_NE(why->find("has no .anolis-store marker"), std::string::npos) << *why;

    std::ofstream(dir / LatchStore::kStoreMarker).put('\n');
    EXPECT_FALSE(LatchStore::missing_store(dir).has_value());
}

TEST(LatchStoreTest, AnUnavailableStoreReadsAsHeldAndWritesNothing) {
    const auto dir = fresh_dir("anolis-1077-unavailable");
    LatchStore store(dir, "cfg");
    store.mark_unavailable("the disk is not mounted");

    const auto loaded = store.load();
    EXPECT_EQ(loaded.state, PersistedLatch::State::Unreadable);
    EXPECT_TRUE(loaded.own_file);
    EXPECT_NE(loaded.detail.find("the disk is not mounted"), std::string::npos) << loaded.detail;

    std::string error;
    EXPECT_FALSE(store.save(1234, "operator", error));
    EXPECT_NE(error.find("the disk is not mounted"), std::string::npos) << error;
    error.clear();
    EXPECT_FALSE(store.remove(error));
    EXPECT_NE(error.find("the disk is not mounted"), std::string::npos) << error;
    EXPECT_FALSE(std::filesystem::exists(dir));
}
