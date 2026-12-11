#include "minikv/db.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <iostream>
#include <memory>
#include <random>
#include <string>
#include <system_error>
#include <thread>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <csignal>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

#include "crash_worker_path.hpp"

namespace minikv {
namespace {

namespace fs = std::filesystem;
using namespace std::chrono_literals;

constexpr unsigned kCommittedKeys = 5000;
constexpr unsigned kDeleteStride = 41;

class Child {
public:
    Child() = default;
    Child(const Child&) = delete;
    Child& operator=(const Child&) = delete;
    ~Child() {
#ifdef _WIN32
        if (process_) {
            if (WaitForSingleObject(process_, 0) == WAIT_TIMEOUT) { (void)KillAndWait(); }
            CloseHandle(process_);
        }
#else
        if (pid_ > 0) { (void)KillAndWait(); }
#endif
    }

    bool Start(const fs::path& executable, const fs::path& db_dir, const fs::path& ready_file) {
#ifdef _WIN32
        auto command = L"\"" + executable.native() + L"\" \"" + db_dir.native() + L"\" \""
                        + ready_file.native() + L"\" " + std::to_wstring(kCommittedKeys);
        STARTUPINFOW startup{};
        startup.cb = sizeof(startup);
        PROCESS_INFORMATION child{};
        if (!CreateProcessW(executable.c_str(), command.data(), nullptr, nullptr, FALSE, 0,
                            nullptr, nullptr, &startup, &child)) {
            return false;
        }
        CloseHandle(child.hThread);
        process_ = child.hProcess;
        return true;
#else
        auto program = executable.native();
        auto dir = db_dir.native();
        auto ready = ready_file.native();
        auto count = std::to_string(kCommittedKeys);
        char* args[] = {program.data(), dir.data(), ready.data(), count.data(), nullptr};
        pid_ = ::fork();
        if (pid_ == 0) {
            ::execv(program.c_str(), args);
            ::_exit(127);
        }
        return pid_ > 0;
#endif
    }

    bool Running() {
#ifdef _WIN32
        return WaitForSingleObject(process_, 0) == WAIT_TIMEOUT;
#else
        int status = 0;
        pid_t result;
        do {
            result = ::waitpid(pid_, &status, WNOHANG);
        } while (result < 0 && errno == EINTR);
        if (result == 0) { return true; }
        pid_ = -1;
        return false;
#endif
    }

    bool KillAndWait() {
#ifdef _WIN32
        if (!TerminateProcess(process_, 137) || WaitForSingleObject(process_, 5000) != WAIT_OBJECT_0) {
            return false;
        }
        DWORD exit_code = 0;
        return GetExitCodeProcess(process_, &exit_code) && exit_code == 137;
#else
        if (pid_ <= 0 || ::kill(pid_, SIGKILL) != 0) { return false; }
        int status = 0;
        pid_t result;
        do {
            result = ::waitpid(pid_, &status, 0);
        } while (result < 0 && errno == EINTR);
        const bool killed = result == pid_ && WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL;
        pid_ = -1;
        return killed;
#endif
    }

private:
#ifdef _WIN32
    HANDLE process_ = nullptr;
#else
    pid_t pid_ = -1;
#endif
};

class CrashRecoveryTest : public ::testing::Test {
protected:
    fs::path root;
    fs::path db_dir;
    Options options;

    void SetUp() override {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        const auto name = "minikv-crash-" + std::to_string(stamp) + "-" + std::to_string(std::random_device{}());
        const auto dir = fs::temp_directory_path() / name;
        ASSERT_TRUE(fs::create_directory(dir));
        root = dir;
        db_dir = root / fs::path(u8"\u6062\u590d \u6d4b\u8bd5");
        options.memtable_size_bytes = 64 * 1024;
        options.l0_compaction_trigger = 4;
        options.sync_wal = true;
        options.enable_background_compaction = false;
        options.create_if_missing = false;
    }

    void TearDown() override {
        if (root.empty()) { return; }
        std::error_code error;
        fs::remove_all(root, error);
        EXPECT_FALSE(error) << error.message();
        EXPECT_FALSE(fs::exists(root));
    }

    void CrashWhileWriting() {
        const auto ready = root / "committed and writing";
        Child child;
        ASSERT_TRUE(child.Start(fs::path(MINIKV_CRASH_WORKER_PATH), db_dir, ready));
        const auto deadline = std::chrono::steady_clock::now() + 45s;
        // The worker adds a second byte after its first additional write has committed.
        bool writing = false;
        while (std::chrono::steady_clock::now() < deadline) {
            ASSERT_TRUE(child.Running()) << "Worker exited before completing its writes";
            std::error_code error;
            const auto size = fs::file_size(ready, error);
            if (!error && size >= 2) {
                writing = true;
                break;
            }
            std::this_thread::sleep_for(2ms);
        }
        ASSERT_TRUE(writing) << "Worker never signaled committed data and active continuation";
        std::this_thread::sleep_for(20ms);
        ASSERT_TRUE(child.KillAndWait()) << "Worker did not exit by forced termination";
    }

    void ExpectCommitted(const DB& db, bool report) {
        unsigned recovered = 0;
        unsigned deletes = 0;
        for (unsigned i = 0; i < kCommittedKeys; ++i) {
            const auto suffix = std::to_string(i);
            const auto expected = (i % 3 == 0 ? "updated_" : "value_") + suffix;
            std::string actual;
            const auto status = db.Get("key_" + suffix, &actual);
            if (status.ok() && actual == expected) { ++recovered; }
            EXPECT_TRUE(status.ok()) << i << " " << status.ToString();
            EXPECT_EQ(actual, expected) << i;
            if (i % kDeleteStride == 0) {
                const auto deleted = db.Get("deleted_" + suffix, nullptr);
                EXPECT_TRUE(deleted.is_not_found()) << i << " " << deleted.ToString();
                if (deleted.is_not_found()) { ++deletes; }
            }
        }
        EXPECT_EQ(recovered, kCommittedKeys);
        EXPECT_EQ(deletes, (kCommittedKeys + kDeleteStride - 1) / kDeleteStride);
        if (report) {
            const auto stats = db.Stats();
            std::cout << std::boolalpha << "Crash recovery: committed_keys=" << kCommittedKeys
                      << ", recovered_keys=" << recovered << ", verified_deletes=" << deletes
                      << ", replayed_wal_records=" << stats.recovered_wal_records
                      << ", corrupted_tail_handled=" << stats.corrupted_tail_handled
                      << ", zero_data_loss=" << (recovered == kCommittedKeys) << '\n';
        }
    }
};

TEST_F(CrashRecoveryTest, ForcedTerminationRecoversAllCommittedKeysAndDeletes) {
    ASSERT_NO_FATAL_FAILURE(CrashWhileWriting());
    std::unique_ptr<DB> db;
    const auto status = DB::Open(db_dir, options, &db);
    ASSERT_TRUE(status.ok()) << status.ToString();
    ExpectCommitted(*db, true);
    std::string value;
    ASSERT_TRUE(db->Get("after_ready_0", &value).ok());
    EXPECT_EQ(value, "in flight");
}

TEST_F(CrashRecoveryTest, ForcedTerminationWithTornWalTailRecoversAndContinuesWriting) {
    ASSERT_NO_FATAL_FAILURE(CrashWhileWriting());
    fs::path latest;
    std::uint64_t latest_id = 0;
    for (const auto& entry : fs::directory_iterator(db_dir)) {
        if (entry.path().extension() != ".wal") { continue; }
        const auto stem = entry.path().stem().string();
        if (!stem.starts_with("wal_")) { continue; }
        const auto id = std::stoull(stem.substr(4));
        if (id > latest_id) {
            latest_id = id;
            latest = entry.path();
        }
    }
    ASSERT_FALSE(latest.empty());
#ifdef _WIN32
    auto* file = _wfopen(latest.c_str(), L"ab");
#else
    auto* file = std::fopen(latest.c_str(), "ab");
#endif
    ASSERT_NE(file, nullptr);
    const char partial[9]{0, 0, 0, 0, 1, 0, 0, 0, 0};
    const auto written = std::fwrite(partial, 1, sizeof(partial), file);
    const auto closed = std::fclose(file);
    ASSERT_EQ(written, sizeof(partial));
    ASSERT_EQ(closed, 0);
    const auto damaged_size = fs::file_size(latest);

    std::unique_ptr<DB> db;
    const auto status = DB::Open(db_dir, options, &db);
    ASSERT_TRUE(status.ok()) << status.ToString();
    EXPECT_TRUE(db->Stats().corrupted_tail_handled);
    EXPECT_LE(fs::file_size(latest) + sizeof(partial), damaged_size);
    ExpectCommitted(*db, true);
    ASSERT_TRUE(db->Put("recovery_can_write", "durable").ok());
    ASSERT_TRUE(db->Close().ok());
    db.reset();
    ASSERT_TRUE(DB::Open(db_dir, options, &db).ok());
    EXPECT_FALSE(db->Stats().corrupted_tail_handled);
    std::string value;
    ASSERT_TRUE(db->Get("recovery_can_write", &value).ok());
    EXPECT_EQ(value, "durable");
    ExpectCommitted(*db, false);
}

}  // namespace
}  // namespace minikv
