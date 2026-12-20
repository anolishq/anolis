// anolishq/anolis#482: a runtime restarted after a software stop comes back
// latched, through the real Runtime and its config file. The latch belongs to
// the machine: it is keyed by the config file's directory, which a project's
// variants share, not by runtime.name, which the workbench's template gives
// every project. The provider is the empty-inventory helper, so no device call
// is ever made.

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <system_error>

#ifndef _WIN32
#include <unistd.h>
#endif

#include "control/latch_store.hpp"
#include "runtime/config.hpp"
#include "runtime/runtime.hpp"

namespace {

const char *kHelperPath = PROVIDER_EMPTY_INVENTORY_HELPER_PATH;

std::filesystem::path fresh_dir(const std::string &name) {
    const auto dir = std::filesystem::path(::testing::TempDir()) / name;
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    return dir;
}

// A config file `file` in `config_dir`, whose runtime keeps its data in `data_dir`.
anolis::runtime::RuntimeConfig config_at(const std::filesystem::path &config_dir, const std::string &file,
                                         const std::filesystem::path &data_dir, const std::string &name) {
    std::filesystem::create_directories(config_dir);
    const auto path = config_dir / file;
    std::ofstream(path) << "runtime:\n  name: " << name << "\n  data_dir: \"" << data_dir.generic_string()
                        << "\"\nhttp:\n  enabled: false\nproviders:\n  - id: bread0\n    command: \"" << kHelperPath
                        << "\"\n    timeout_ms: 2000\n    hello_timeout_ms: 2000\n    ready_timeout_ms: 5000\n"
                           "polling:\n  interval_ms: 200\ntelemetry:\n  enabled: false\n";
    anolis::runtime::RuntimeConfig config;
    std::string error;
    EXPECT_TRUE(anolis::runtime::load_config(path.string(), config, error)) << error;
    return config;
}

// The same, with `data_line` in place of the data_dir line (#562).
anolis::runtime::RuntimeConfig config_with_data_line(const std::filesystem::path &config_dir,
                                                     const std::string &data_line) {
    std::filesystem::create_directories(config_dir);
    const auto path = config_dir / "runtime.yaml";
    std::ofstream(path) << "runtime:\n  name: rig\n"
                        << data_line << "http:\n  enabled: false\nproviders:\n"
                        << "  - id: bread0\n    command: \"" << kHelperPath
                        << "\"\n    timeout_ms: 2000\n    hello_timeout_ms: 2000\n    ready_timeout_ms: 5000\n"
                           "polling:\n  interval_ms: 200\ntelemetry:\n  enabled: false\n";
    anolis::runtime::RuntimeConfig config;
    std::string error;
    EXPECT_TRUE(anolis::runtime::load_config(path.string(), config, error)) << error;
    return config;
}

// Runs the body with the process in `cwd`, and puts it back.
class InDirectory {
public:
    explicit InDirectory(const std::filesystem::path &cwd) : saved_(std::filesystem::current_path()) {
        std::filesystem::create_directories(cwd);
        std::filesystem::current_path(cwd);
    }
    ~InDirectory() { std::filesystem::current_path(saved_); }
    InDirectory(const InDirectory &) = delete;
    InDirectory &operator=(const InDirectory &) = delete;

private:
    std::filesystem::path saved_;
};

bool initialize_quietly(anolis::runtime::Runtime &runtime, std::string &error, std::string *log = nullptr) {
    std::ostringstream captured;
    std::streambuf *old = std::cerr.rdbuf(captured.rdbuf());
    const bool ok = runtime.initialize(error);
    std::cerr.rdbuf(old);
    if (log != nullptr) {
        *log = captured.str();
    }
    return ok;
}

bool latch_dir_is_empty(const std::filesystem::path &data_dir) {
    const auto estop = data_dir / "estop";
    return !std::filesystem::exists(estop) || std::filesystem::is_empty(estop);
}

}  // namespace

TEST(RuntimeLatchPersistenceTest, ARestartAfterAStopComesBackLatched) {
    const auto root = fresh_dir("anolis-482-restart");
    int64_t latched_at = 0;
    {
        anolis::runtime::Runtime runtime(config_at(root / "config", "runtime.yaml", root / "data", "rig"));
        std::string error;
        ASSERT_TRUE(initialize_quietly(runtime, error)) << error;
        ASSERT_FALSE(runtime.get_safe_state().is_engaged());
        runtime.get_safe_state().trigger("operator");
        latched_at = runtime.get_safe_state().capability().latched_at_epoch_ms.value_or(0);
        ASSERT_GT(latched_at, 0);
    }
    EXPECT_FALSE(latch_dir_is_empty(root / "data"));

    anolis::runtime::Runtime restarted(config_at(root / "config", "runtime.yaml", root / "data", "rig"));
    std::string error;
    std::string log;
    ASSERT_TRUE(initialize_quietly(restarted, error, &log)) << error;
    EXPECT_NE(log.find("started latched: the latch file"), std::string::npos) << log;
    EXPECT_NE(log.find("clear it (POST /v0/estop/clear)"), std::string::npos) << log;
    const auto cap = restarted.get_safe_state().capability();
    EXPECT_TRUE(cap.latched);
    EXPECT_EQ(cap.latched_at_epoch_ms, latched_at);
    ASSERT_TRUE(cap.restored_reason.has_value());
    EXPECT_NE(cap.restored_reason->find("records a software stop"), std::string::npos) << *cap.restored_reason;
}

TEST(RuntimeLatchPersistenceTest, ARestartAfterAClearComesBackUnlatched) {
    const auto root = fresh_dir("anolis-482-cleared");
    {
        anolis::runtime::Runtime runtime(config_at(root / "config", "runtime.yaml", root / "data", "rig"));
        std::string error;
        ASSERT_TRUE(initialize_quietly(runtime, error)) << error;
        runtime.get_safe_state().trigger("operator");
        runtime.get_safe_state().clear();
    }
    EXPECT_TRUE(latch_dir_is_empty(root / "data"));

    anolis::runtime::Runtime restarted(config_at(root / "config", "runtime.yaml", root / "data", "rig"));
    std::string error;
    ASSERT_TRUE(initialize_quietly(restarted, error)) << error;
    EXPECT_FALSE(restarted.get_safe_state().is_engaged());
    EXPECT_FALSE(restarted.get_safe_state().capability().restored_reason.has_value());
}

TEST(RuntimeLatchPersistenceTest, ACorruptLatchFileStartsLatchedAndSaysWhy) {
    const auto root = fresh_dir("anolis-482-corrupt");
    const auto config = config_at(root / "config", "runtime.yaml", root / "data", "rig");
    const auto file = anolis::control::LatchStore::path_for(root / "data", config.config_dir);
    std::filesystem::create_directories(file.parent_path());
    std::ofstream(file) << "{ truncated";

    anolis::runtime::Runtime runtime(config);
    std::string error;
    ASSERT_TRUE(initialize_quietly(runtime, error)) << error;
    const auto cap = runtime.get_safe_state().capability();
    EXPECT_TRUE(cap.latched);
    EXPECT_TRUE(cap.latched_at_epoch_ms.has_value());
    ASSERT_TRUE(cap.restored_reason.has_value());
    EXPECT_NE(cap.restored_reason->find("not a valid latch record"), std::string::npos) << *cap.restored_reason;
}

TEST(RuntimeLatchPersistenceTest, AnotherVariantOfTheSameProjectComesBackLatched) {
    // bioreactor-v1's variants each name their runtime differently, in one
    // config/ directory: restarting the machine in another variant is the
    // same machine.
    const auto root = fresh_dir("anolis-482-variants");
    {
        anolis::runtime::Runtime manual(
            config_at(root / "config", "anolis-runtime.manual.yaml", root / "data", "bioreactor-manual"));
        std::string error;
        ASSERT_TRUE(initialize_quietly(manual, error)) << error;
        manual.get_safe_state().trigger("operator");
    }

    anolis::runtime::Runtime full(
        config_at(root / "config", "anolis-runtime.full.yaml", root / "data", "bioreactor-full"));
    std::string error;
    ASSERT_TRUE(initialize_quietly(full, error)) << error;
    EXPECT_TRUE(full.get_safe_state().is_engaged());
}

TEST(RuntimeLatchPersistenceTest, TwoProjectsWithTheSameRuntimeNameKeepTheirOwnLatch) {
    // The workbench's template names every runtime anolis-main, and starts
    // every project with the same working directory, so data_dir is shared.
    const auto root = fresh_dir("anolis-482-projects");
    {
        anolis::runtime::Runtime a(config_at(root / "a" / "config", "runtime.yaml", root / "data", "anolis-main"));
        std::string error;
        ASSERT_TRUE(initialize_quietly(a, error)) << error;
        a.get_safe_state().trigger("operator");
    }

    anolis::runtime::Runtime b(config_at(root / "b" / "config", "runtime.yaml", root / "data", "anolis-main"));
    std::string error;
    ASSERT_TRUE(initialize_quietly(b, error)) << error;
    EXPECT_FALSE(b.get_safe_state().is_engaged());

    anolis::runtime::Runtime a_again(config_at(root / "a" / "config", "runtime.yaml", root / "data", "anolis-main"));
    ASSERT_TRUE(initialize_quietly(a_again, error)) << error;
    EXPECT_TRUE(a_again.get_safe_state().is_engaged());
}

// #1013: the default data_dir moves with the folder and an absolute one stays;
// the stop is found either way, and one clear removes it.
TEST(RuntimeLatchPersistenceTest, AProjectMovedWhileStoppedComesBackLatched) {
    for (const bool own_data_dir : {true, false}) {
        SCOPED_TRACE(own_data_dir);
        const auto root = fresh_dir("anolis-1013-moved");
        const auto config_in = [&](const std::string &folder) {
            const auto dir = root / folder / "config";
            return own_data_dir ? config_with_data_line(dir, "")
                                : config_at(dir, "runtime.yaml", root / "data", "anolis-main");
        };
        std::string error;
        {
            anolis::runtime::Runtime runtime(config_in("before"));
            ASSERT_TRUE(initialize_quietly(runtime, error)) << error;
            runtime.get_safe_state().trigger("operator");
        }
        std::filesystem::rename(root / "before", root / "after");
        {
            anolis::runtime::Runtime moved(config_in("after"));
            ASSERT_TRUE(initialize_quietly(moved, error)) << error;
            EXPECT_TRUE(moved.get_safe_state().is_engaged());
            EXPECT_FALSE(moved.get_safe_state().clear().has_value());
        }
        anolis::runtime::Runtime cleared(config_in("after"));
        ASSERT_TRUE(initialize_quietly(cleared, error)) << error;
        EXPECT_FALSE(cleared.get_safe_state().is_engaged());
    }
}

// A runtime latched for a stop whose project may come back needs a file of its
// own: hold() does not write one while the latch is engaged, and the other stop
// no longer latches this project once its directory is there again.
TEST(RuntimeLatchPersistenceTest, AStopWhileLatchedForAnotherProjectOutlivesThatProjectsReturn) {
    const auto root = fresh_dir("anolis-1013-own-stop");
    const auto config_in = [&](const std::string &folder) {
        return config_at(root / folder / "config", "runtime.yaml", root / "data", "anolis-main");
    };
    std::string error;
    {
        anolis::runtime::Runtime a(config_in("a"));
        ASSERT_TRUE(initialize_quietly(a, error)) << error;
        a.get_safe_state().trigger("operator");
    }
    std::filesystem::rename(root / "a", root / "unmounted");
    {
        anolis::runtime::Runtime b(config_in("b"));
        ASSERT_TRUE(initialize_quietly(b, error)) << error;
        ASSERT_TRUE(b.get_safe_state().is_engaged());
        b.get_safe_state().hold("stop chain");
    }
    std::filesystem::rename(root / "unmounted", root / "a");

    std::string log;
    {
        anolis::runtime::Runtime b(config_in("b"));
        ASSERT_TRUE(initialize_quietly(b, error, &log)) << error;
        EXPECT_TRUE(b.get_safe_state().is_engaged());
        EXPECT_NE(log.find("Software stop not applied here: "), std::string::npos) << log;
        EXPECT_FALSE(b.get_safe_state().clear().has_value());
    }
    anolis::runtime::Runtime b(config_in("b"));
    ASSERT_TRUE(initialize_quietly(b, error)) << error;
    EXPECT_FALSE(b.get_safe_state().is_engaged());
    anolis::runtime::Runtime a(config_in("a"));
    ASSERT_TRUE(initialize_quietly(a, error)) << error;
    EXPECT_TRUE(a.get_safe_state().is_engaged());
}

// The stop chain holds a runtime that is already latched for another project's
// stop: that is a stop of its own, which a move must not lose.
TEST(RuntimeLatchPersistenceTest, AStopWhileLatchedForAnotherProjectOutlivesAMove) {
    const auto root = fresh_dir("anolis-1013-own-stop-moved");
    const auto config_in = [&](const std::string &folder) {
        return config_at(root / folder / "config", "runtime.yaml", root / "data", "anolis-main");
    };
    std::string error;
    {
        anolis::runtime::Runtime a(config_in("a"));
        ASSERT_TRUE(initialize_quietly(a, error)) << error;
        a.get_safe_state().trigger("operator");
    }
    std::filesystem::rename(root / "a", root / "unmounted");
    for (int start = 0; start < 2; ++start) {  // held at the second start, from its own file
        anolis::runtime::Runtime b(config_in("b"));
        ASSERT_TRUE(initialize_quietly(b, error)) << error;
        ASSERT_TRUE(b.get_safe_state().is_engaged());
        if (start == 1) {
            b.get_safe_state().hold("stop chain");
        }
    }
    std::filesystem::rename(root / "unmounted", root / "a");
    std::filesystem::rename(root / "b", root / "moved");

    anolis::runtime::Runtime moved(config_in("moved"));
    ASSERT_TRUE(initialize_quietly(moved, error)) << error;
    EXPECT_TRUE(moved.get_safe_state().is_engaged());
}

#ifndef _WIN32
// A stop that could not be written is written by the next one: until then the
// file on disk says only that another project was stopped.
TEST(RuntimeLatchPersistenceTest, AHoldThatCouldNotBeSavedIsSavedByTheNext) {
    if (::geteuid() == 0) {
        GTEST_SKIP() << "needs a user that permissions apply to";
    }
    namespace fs = std::filesystem;
    const auto root = fresh_dir("anolis-1013-hold-retry");
    const auto config = config_at(root / "b" / "config", "runtime.yaml", root / "data", "anolis-main");
    std::string error;
    ASSERT_TRUE(anolis::control::LatchStore(root / "data", (root / "gone").string()).save(1, "operator", error));
    anolis::runtime::Runtime b(config);
    ASSERT_TRUE(initialize_quietly(b, error)) << error;
    ASSERT_TRUE(b.get_safe_state().is_engaged());
    anolis::control::LatchStore own(root / "data", config.config_dir);
    ASSERT_TRUE(own.load().found_only);

    fs::permissions(root / "data" / "estop", fs::perms::owner_read | fs::perms::owner_exec);
    b.get_safe_state().hold("stop chain");
    fs::permissions(root / "data" / "estop", fs::perms::owner_all);
    ASSERT_TRUE(own.load().found_only);
    b.get_safe_state().hold("stop chain");
    EXPECT_FALSE(own.load().found_only);
}
#endif

// #562: with no runtime.data_dir, the data dir was ./anolis-data in whatever
// directory the runtime started from, so a restart from elsewhere came back
// unlatched. It is now beside the config file.
TEST(RuntimeLatchPersistenceTest, ARestartFromAnotherDirectoryComesBackLatched) {
    const auto root = fresh_dir("anolis-562-cwd");
    {
        const InDirectory in(root / "cwd-a");
        anolis::runtime::Runtime runtime(config_with_data_line(root / "config", ""));
        std::string error;
        ASSERT_TRUE(initialize_quietly(runtime, error)) << error;
        runtime.get_safe_state().trigger("operator");
    }
    EXPECT_FALSE(latch_dir_is_empty(root / "config" / "anolis-data"));
    EXPECT_FALSE(std::filesystem::exists(root / "cwd-a" / "anolis-data"));

    const InDirectory in(root / "cwd-b");
    anolis::runtime::Runtime restarted(config_with_data_line(root / "config", ""));
    std::string error;
    ASSERT_TRUE(initialize_quietly(restarted, error)) << error;
    EXPECT_TRUE(restarted.get_safe_state().is_engaged());
}

TEST(RuntimeLatchPersistenceTest, ARelativeDataDirIsBesideTheConfigFile) {
    const auto root = fresh_dir("anolis-562-relative");
    const InDirectory in(root / "cwd");
    const auto config = config_with_data_line(root / "config", "  data_dir: state/data\n");
    // config_dir is canonical, and on Windows TempDir() can be an 8.3 short
    // name for the same directory, so compare the directories, not strings.
    const std::filesystem::path data_dir(config.runtime.data_dir);
    EXPECT_TRUE(data_dir.is_absolute()) << data_dir;
    EXPECT_EQ(data_dir.filename(), "data");
    EXPECT_EQ(data_dir.parent_path().filename(), "state");
    std::filesystem::create_directories(root / "config" / "state");
    std::error_code ec;
    EXPECT_TRUE(std::filesystem::equivalent(data_dir.parent_path(), root / "config" / "state", ec))
        << data_dir << " " << ec.message();
    {
        anolis::runtime::Runtime runtime(config);
        std::string error;
        ASSERT_TRUE(initialize_quietly(runtime, error)) << error;
        runtime.get_safe_state().trigger("operator");
    }
    EXPECT_FALSE(latch_dir_is_empty(root / "config" / "state" / "data"));
    EXPECT_FALSE(std::filesystem::exists(root / "cwd" / "state"));
}
