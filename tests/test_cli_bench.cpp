#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <filesystem>
#include <random>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <cerrno>
#include <csignal>
#include <fcntl.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

#include "cli_bench_paths.hpp"

namespace minikv {
namespace {

namespace fs = std::filesystem;

std::FILE* OpenFile(const fs::path& path, bool read) {
#ifdef _WIN32
    return _wfopen(path.c_str(), read ? L"rb" : L"wb");
#else
    return std::fopen(path.c_str(), read ? "rb" : "wb");
#endif
}

std::string Read(const fs::path& path) {
    auto* file = OpenFile(path, true);
    if (file == nullptr) { throw std::runtime_error("Cannot read integration test file"); }
    std::string text;
    std::array<char, 4096> chunk{};
    for (std::size_t count; (count = std::fread(chunk.data(), 1, chunk.size(), file)) != 0;) {
        text.append(chunk.data(), count);
    }
    const auto failed = std::ferror(file);
    const auto closed = std::fclose(file);
    if (failed != 0 || closed != 0) { throw std::runtime_error("Incomplete integration test read"); }
    return text;
}

void Write(const fs::path& path, std::string_view contents) {
    auto* file = OpenFile(path, false);
    ASSERT_NE(file, nullptr);
    const auto written = std::fwrite(contents.data(), 1, contents.size(), file);
    const auto closed = std::fclose(file);
    ASSERT_EQ(written, contents.size());
    ASSERT_EQ(closed, 0);
}

int Execute(const fs::path& executable, const std::vector<fs::path>& args,
            const fs::path& input, const fs::path& output) {
#ifdef _WIN32
    auto command = L"\"" + executable.native() + L"\"";
    for (const auto& arg : args) { command += L" \"" + arg.native() + L"\""; }
    SECURITY_ATTRIBUTES inheritable{sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
    const auto in = CreateFileW(input.c_str(), GENERIC_READ, FILE_SHARE_READ, &inheritable,
                                OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    const auto out = CreateFileW(output.c_str(), GENERIC_WRITE, FILE_SHARE_READ, &inheritable,
                                 CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (in == INVALID_HANDLE_VALUE || out == INVALID_HANDLE_VALUE) {
        if (in != INVALID_HANDLE_VALUE) { CloseHandle(in); }
        if (out != INVALID_HANDLE_VALUE) { CloseHandle(out); }
        return -1;
    }
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    startup.dwFlags = STARTF_USESTDHANDLES;
    startup.hStdInput = in;
    startup.hStdOutput = out;
    startup.hStdError = out;
    PROCESS_INFORMATION child{};
    const auto created = CreateProcessW(executable.c_str(), command.data(), nullptr, nullptr, TRUE,
                                        0, nullptr, nullptr, &startup, &child);
    CloseHandle(in);
    CloseHandle(out);
    if (!created) { return -1; }
    CloseHandle(child.hThread);
    DWORD code = 1;
    if (WaitForSingleObject(child.hProcess, 90000) != WAIT_OBJECT_0
        || !GetExitCodeProcess(child.hProcess, &code)) {
        TerminateProcess(child.hProcess, 1);
        WaitForSingleObject(child.hProcess, 5000);
    }
    CloseHandle(child.hProcess);
    return static_cast<int>(code);
#else
    std::vector<std::string> command{executable.native()};
    for (const auto& arg : args) { command.push_back(arg.native()); }
    std::vector<char*> pointers;
    for (auto& arg : command) { pointers.push_back(arg.data()); }
    pointers.push_back(nullptr);
    const auto child = ::fork();
    if (child == 0) {
        const int in = ::open(input.c_str(), O_RDONLY);
        const int out = ::open(output.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
        if (in < 0 || out < 0 || ::dup2(in, STDIN_FILENO) < 0
            || ::dup2(out, STDOUT_FILENO) < 0 || ::dup2(out, STDERR_FILENO) < 0) {
            ::_exit(126);
        }
        if (in > STDERR_FILENO) { ::close(in); }
        if (out > STDERR_FILENO) { ::close(out); }
        ::execv(executable.c_str(), pointers.data());
        ::_exit(127);
    }
    if (child < 0) { return -1; }
    int status = 0;
    pid_t waited;
    do {
        waited = ::waitpid(child, &status, 0);
    } while (waited < 0 && errno == EINTR);
    return waited == child && WIFEXITED(status) ? WEXITSTATUS(status) : -1;
#endif
}

class ToolTest : public ::testing::Test {
protected:
    fs::path root;

    void SetUp() override {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        const auto temp = fs::temp_directory_path() /
            ("minikv-tools-" + std::to_string(stamp) + "-" + std::to_string(std::random_device{}()));
        ASSERT_TRUE(fs::create_directory(temp));
        root = temp;
    }

    void TearDown() override {
        if (root.empty()) { return; }
        std::error_code error;
        fs::remove_all(root, error);
        EXPECT_FALSE(error) << error.message();
        EXPECT_FALSE(fs::exists(root));
    }
};

TEST_F(ToolTest, CliRedirectedCommandsUnicodePathAndReopen) {
    const auto executable = fs::path(MINIKV_CLI_PATH);
    const auto db = root / fs::path(u8"\u6570\u636e \u76ee\u5f55");
    const auto input = root / "cli in.txt";
    const auto output = root / "cli out.txt";
    Write(input, "PUT beta \"two words\"\nput alpha raw  spaces\n"
                 "put empty \"\"\nGET beta\nget empty\nscan a z 2\nDEL beta\n"
                 "get beta\nscan beta beta\nflush\ncompact\nstats\n");
    ASSERT_EQ(Execute(executable, {"--db", db, "--no-sync"}, input, output), 0);
    auto text = Read(output);
    std::erase(text, '\r');
    EXPECT_TRUE(text.starts_with("OK\nOK\nOK\ntwo words\n\nalpha => raw  spaces\nbeta => two words\n"
                                 "OK\n(not found)\n(empty)\nOK\nOK\n"));
    EXPECT_NE(text.find("flush_count: 1\n"), std::string::npos);
    EXPECT_NE(text.find("compaction_count: 1\n"), std::string::npos);
    EXPECT_NE(text.find("recovered_wal_records: 0\n"), std::string::npos);
    EXPECT_EQ(text.find("minikv>"), std::string::npos);
    EXPECT_TRUE(fs::exists(db / "MANIFEST"));

    Write(input, "GET alpha\nget beta\nscan z a\nscan a z -1\nqUiT\nput skipped value\n");
    ASSERT_EQ(Execute(executable, {"--db", db}, input, output), 0);
    text = Read(output);
    std::erase(text, '\r');
    EXPECT_EQ(text, "raw  spaces\n(not found)\n(empty)\nUsage: scan <start_key> <end_key> [limit]\n");

    Write(input, "get skipped\n");
    ASSERT_EQ(Execute(executable, {"--db", db}, input, output), 0);
    EXPECT_NE(Read(output).find("(not found)"), std::string::npos);
    ASSERT_EQ(Execute(executable, {"--help"}, input, output), 0);
    EXPECT_NE(Read(output).find("Usage: minikv_cli"), std::string::npos);
    EXPECT_NE(Execute(executable, {"--db"}, input, output), 0);
}

std::string_view Object(std::string_view json, std::string_view field) {
    const auto field_pos = json.find(field);
    if (field_pos == std::string_view::npos) { return {}; }
    const auto open = json.find('{', field_pos);
    const auto close = json.find('}', open);
    if (open == std::string_view::npos || close == std::string_view::npos) { return {}; }
    return json.substr(open, close - open + 1);
}

double Number(std::string_view object, std::string_view field) {
    const auto field_pos = object.find(field);
    if (field_pos == std::string_view::npos) { throw std::runtime_error("Missing benchmark number"); }
    const auto start = object.find_first_not_of(" \t", field_pos + field.size());
    if (start == std::string_view::npos) { throw std::runtime_error("Empty benchmark number"); }
    double number = 0;
    const auto result = std::from_chars(object.data() + start, object.data() + object.size(), number);
    if (result.ec != std::errc{} || result.ptr == object.data() + object.size()
        || (*result.ptr != ',' && *result.ptr != '}') || !std::isfinite(number)) {
        throw std::runtime_error("Invalid benchmark number");
    }
    return number;
}

std::size_t Occurrences(std::string_view text, std::string_view token) {
    std::size_t count = 0;
    for (auto pos = text.find(token); pos != std::string_view::npos; pos = text.find(token, pos + token.size())) {
        ++count;
    }
    return count;
}

void ExpectBundle(const fs::path& dir, const std::string& report, const std::string& history) {
    EXPECT_EQ(Read(dir / "bundle.js"),
              "window.__MINIKV_DATA__ = {\n  \"report\": " + report + ",\n  \"history\": " + history + "};\n");
}

TEST_F(ToolTest, QuickBenchmarkMeasuresAndExportsExactReportAndRollingHistory) {
    const auto executable = fs::path(MINIKV_BENCH_PATH);
    const auto dir = root / fs::path(u8"\u6027\u80fd \u6570\u636e");
    const auto input = root / "bench in.txt";
    const auto output = root / "bench out.txt";
    Write(input, "");
    const std::vector<fs::path> args{"--quick", "--output-dir", dir};

    ASSERT_EQ(Execute(executable, args, input, output), 0) << Read(output);
    const auto report = Read(dir / "report.json");
    const auto history_path = dir / "history.json";
    const auto initial_history = Read(history_path);
    EXPECT_EQ(Occurrences(initial_history, "\"run_id\""), 1u);
    EXPECT_NE(Object(report, "\"meta\":").find("\"engine\": \"MiniKV C++20 (LSM-Tree)\""), std::string::npos);
    EXPECT_EQ(Number(Object(report, "\"meta\":"), "\"memtable_limit_mb\":"), 4);
    EXPECT_EQ(Number(Object(report, "\"meta\":"), "\"bloom_bits_per_key\":"), 10);
    EXPECT_GT(Number(Object(report, "\"meta\":"), "\"duration_sec\":"), 0);
    EXPECT_NE(Object(report, "\"gate\":").find("\"all_checks_passed\": true"), std::string::npos);
    EXPECT_EQ(Occurrences(report, "\"name\": "), 4u);
    std::size_t previous = 0;
    for (const std::string_view name : {"seq_write", "rand_write", "rand_read_hit", "range_scan"}) {
        const auto field = "\"name\": \"" + std::string(name) + "\"";
        const auto start = report.find(field);
        ASSERT_NE(start, std::string::npos) << name;
        EXPECT_GT(start, previous);
        previous = start;
        const auto row = std::string_view(report).substr(start, report.find('}', start) - start + 1);
        EXPECT_EQ(Number(row, "\"ops\":"), name == "range_scan" ? 200 : 5000);
        EXPECT_GT(Number(row, "\"ops_per_sec\":"), 0);
        EXPECT_GT(Number(row, "\"avg_us\":"), 0);
        EXPECT_GE(Number(row, "\"p95_us\":"), Number(row, "\"p50_us\":"));
        EXPECT_GE(Number(row, "\"p99_us\":"), Number(row, "\"p95_us\":"));
    }
    const auto without = Object(report, "\"without_bloom\":");
    const auto with = Object(report, "\"with_bloom\":");
    EXPECT_NE(report.find("\"lookup_count\": 3000,"), std::string::npos);
    EXPECT_EQ(Number(without, "\"disk_block_reads\":"), 18000);
    EXPECT_LE(Number(with, "\"disk_block_reads\":"), 360);
    EXPECT_LT(Number(with, "\"false_positive_rate\":"), 0.02);
    const auto compact = Object(report, "\"compaction_effect\":");
    EXPECT_EQ(Number(compact, "\"keys_written\":"), 4000);
    EXPECT_EQ(Number(compact, "\"unique_live_keys\":"), 1000);
    EXPECT_EQ(Number(compact, "\"deleted_keys\":"), 500);
    EXPECT_GT(Number(compact, "\"space_reclaimed_pct\":"), 30);
    EXPECT_LT(Number(compact, "\"after_bytes\":"), Number(compact, "\"before_bytes\":"));
    EXPECT_LT(Number(compact, "\"after_sst_files\":"), Number(compact, "\"before_sst_files\":"));
    const auto crash = Object(report, "\"crash_recovery\":");
    EXPECT_EQ(Number(crash, "\"committed_keys\":"), 500);
    EXPECT_EQ(Number(crash, "\"recovered_keys\":"), 500);
    EXPECT_NE(crash.find("\"corrupted_tail_handled\": true"), std::string::npos);
    EXPECT_NE(crash.find("\"zero_data_loss\": true"), std::string::npos);
    ExpectBundle(dir, report, initial_history);

    std::string previous_runs = "[\n";
    for (unsigned i = 0; i < 31; ++i) {
        previous_runs += "{\"run_id\":\"seed-" + std::to_string(i)
            + "\",\"started_at\":\"2026-01-01T00:00:00Z\",\"platform\":\"test \\\"escaped\\\" \\u4e2d\","
              "\"seq_write_ops_sec\":1,\"rand_read_ops_sec\":2,\"bloom_speedup_x\":3,"
              "\"space_reclaimed_pct\":4,\"zero_data_loss\":true},\n";
    }
    const auto summary_start = initial_history.find('{');
    const auto summary_end = initial_history.rfind('}');
    ASSERT_NE(summary_start, std::string::npos);
    ASSERT_NE(summary_end, std::string::npos);
    const auto initial_summary = initial_history.substr(summary_start, summary_end - summary_start + 1);
    previous_runs += initial_summary + "\n]\n";
    Write(history_path, previous_runs);
    ASSERT_EQ(Execute(executable, args, input, output), 0) << Read(output);
    const auto updated = Read(history_path);
    EXPECT_EQ(Occurrences(updated, "\"run_id\""), 30u);
    EXPECT_EQ(updated.find("\"seed-2\""), std::string::npos);
    EXPECT_NE(updated.find("\"seed-3\""), std::string::npos);
    EXPECT_NE(updated.find("\"seed-30\""), std::string::npos);
    EXPECT_NE(updated.find(initial_summary), std::string::npos);
    EXPECT_NE(updated.find(R"(test \"escaped\" \u4e2d)"), std::string::npos);
    ExpectBundle(dir, Read(dir / "report.json"), updated);
}

}  // namespace
}  // namespace minikv
