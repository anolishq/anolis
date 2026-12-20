// anolishq/anolis#482: the software stop's latch on disk.

#include "control/latch_store.hpp"

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <string>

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

    ASSERT_TRUE(moved.remove(error)) << error;
    EXPECT_TRUE(std::filesystem::is_empty(dir / "estop"));
    EXPECT_EQ(moved.load().state, PersistedLatch::State::Absent);
}

TEST(LatchStoreTest, AStopPressedAfterAMoveLeavesOneFileToClear) {
    const auto dir = fresh_dir("latch-moved-pressed");
    const std::string after = project(dir, "after");
    std::string error;
    ASSERT_TRUE(LatchStore(dir, (dir / "projects" / "before").string()).save(1, "operator", error)) << error;
    {
        LatchStore moved(dir, after);
        ASSERT_EQ(moved.load().state, PersistedLatch::State::Latched);
        ASSERT_TRUE(moved.save(2, "operator", error)) << error;
    }

    LatchStore restarted(dir, after);
    ASSERT_EQ(restarted.load().latched_at_epoch_ms, 2);
    ASSERT_TRUE(restarted.remove(error)) << error;
    EXPECT_EQ(restarted.load().state, PersistedLatch::State::Absent);
}

TEST(LatchStoreTest, AnotherFileThatIsNotALatchRecordFailsTowardHeld) {
    for (const std::string body : {"not json", R"({"schema_version": 1, "latched": true})"}) {
        SCOPED_TRACE(body);
        const auto dir = fresh_dir("latch-other-corrupt");
        LatchStore store(dir, project(dir, "a"));
        std::filesystem::create_directories(dir / "estop");
        std::ofstream(dir / "estop" / "0123456789abcdef.json") << body;
        std::ofstream(dir / "estop" / "0123456789abcdef.json.tmp") << "left by a crash";

        const auto loaded = store.load();
        EXPECT_EQ(loaded.state, PersistedLatch::State::Unreadable);
        EXPECT_NE(loaded.detail.find("0123456789abcdef.json"), std::string::npos) << loaded.detail;

        std::string error;
        ASSERT_TRUE(store.remove(error)) << error;
        EXPECT_EQ(store.load().state, PersistedLatch::State::Absent);
    }
}

TEST(LatchStoreTest, AClearLeavesAnotherProjectsStopAlone) {
    const auto dir = fresh_dir("latch-neighbour");
    LatchStore a(dir, project(dir, "a"));
    LatchStore b(dir, project(dir, "b"));
    std::string error;
    ASSERT_TRUE(a.save(1, "operator", error)) << error;
    ASSERT_TRUE(LatchStore(dir, (dir / "projects" / "gone").string()).save(2, "operator", error)) << error;

    ASSERT_EQ(b.load().state, PersistedLatch::State::Latched);  // the stop of the project that is gone
    ASSERT_TRUE(b.remove(error)) << error;
    EXPECT_EQ(b.load().state, PersistedLatch::State::Absent);
    EXPECT_EQ(a.load().state, PersistedLatch::State::Latched);
}

TEST(LatchStoreTest, TheFileNameIsAStableHashOfTheConfigDirectory) {
    // Pinned: a build that hashed differently would not find the latch an
    // older one left behind.
    EXPECT_EQ(LatchStore::path_for("data", "/opt/anolis/config"),
              std::filesystem::path("data") / "estop" / "6480874c9c5e048b.json");
}
