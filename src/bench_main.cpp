#include "minikv/db.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <deque>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <locale>
#include <memory>
#include <numeric>
#include <random>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <cerrno>
#include <csignal>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace {

namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;
using Microseconds = std::chrono::duration<double, std::micro>;
using Seconds = std::chrono::duration<double>;
using File = std::unique_ptr<std::FILE, decltype(&std::fclose)>;
using minikv::DB;
using minikv::Options;
using minikv::Status;
using namespace std::chrono_literals;

#ifdef _WIN32
using Argument = wchar_t;
#else
using Argument = char;
#endif

constexpr std::size_t kMemtableBytes = 4 * 1024 * 1024;
constexpr std::size_t kBloomBitsPerKey = 10;
constexpr std::size_t kScanKeys = 100;

struct Metrics {
    std::size_t ops = 0;
    double ops_per_sec = 0;
    double avg_us = 0;
    double p50_us = 0;
    double p95_us = 0;
    double p99_us = 0;
};

struct Benchmark {
    const char* name;
    std::u8string_view label;
    Metrics metrics{};
};

struct BloomPass {
    double ops_per_sec = 0;
    double avg_us = 0;
    minikv::SSTableLookupStats stats;
};

struct BloomResult {
    std::size_t lookup_count = 0;
    BloomPass without;
    BloomPass with;

    double FalsePositiveRate() const {
        const auto checked = with.stats.bloom_rejects + with.stats.bloom_false_positives;
        return checked == 0 ? 0 : static_cast<double>(with.stats.bloom_false_positives) / checked;
    }
    double ReadReduction() const {
        return without.stats.disk_block_reads == 0 ? 0
            : 1.0 - static_cast<double>(with.stats.disk_block_reads) / without.stats.disk_block_reads;
    }
};

struct CompactionResult {
    std::size_t keys_written = 0;
    std::size_t unique_live_keys = 0;
    std::size_t deleted_keys = 0;
    std::uint64_t before_bytes = 0;
    std::uint64_t after_bytes = 0;
    std::size_t before_files = 0;
    std::size_t after_files = 0;

    double Reclaimed() const {
        return before_bytes == 0 ? 0 : 100.0 * (1.0 - static_cast<double>(after_bytes) / before_bytes);
    }
};

struct CrashResult {
    std::size_t committed_keys = 0;
    std::size_t recovered_keys = 0;
    bool corrupted_tail_handled = false;

    bool ZeroDataLoss() const { return committed_keys != 0 && committed_keys == recovered_keys; }
};

struct Report {
    std::string run_id;
    std::string started_at;
    std::string platform;
    double duration_sec = 0;
    std::array<Benchmark, 4> benchmarks{{
        {"seq_write", u8"\u987a\u5e8f\u5199\u5165"},
        {"rand_write", u8"\u968f\u673a\u5199\u5165"},
        {"rand_read_hit", u8"\u968f\u673a\u70b9\u67e5\uff08\u547d\u4e2d\uff09"},
        {"range_scan", u8"\u8303\u56f4\u626b\u63cf (100 keys)"},
    }};
    BloomResult bloom;
    CompactionResult compaction;
    CrashResult crash;
    bool passed = false;
};

void Require(bool condition, std::string_view message) {
    if (!condition) { throw std::runtime_error(std::string(message)); }
}

void Require(const Status& status, std::string_view operation) {
    if (!status.ok()) { throw std::runtime_error(std::string(operation) + ": " + status.ToString()); }
}

class Scratch {
public:
    Scratch() {
        const auto base = fs::temp_directory_path();
        const auto stamp = std::to_string(Clock::now().time_since_epoch().count());
        std::random_device entropy;
        for (unsigned attempt = 0; attempt < 20; ++attempt) {
            auto candidate = base / ("minikv-bench-" + stamp + "-" + std::to_string(entropy()));
            if (fs::create_directory(candidate)) {
                path = std::move(candidate);
                return;
            }
        }
        throw std::runtime_error("Cannot create a unique benchmark directory");
    }
    Scratch(const Scratch&) = delete;
    Scratch& operator=(const Scratch&) = delete;
    ~Scratch() {
        std::error_code error;
        fs::remove_all(path, error);
        if (error) { std::cerr << "Cannot clean benchmark directory: " << error.message() << '\n'; }
    }

    fs::path path;
};

File OpenFile(const fs::path& path, bool append, bool read = false) {
#ifdef _WIN32
    return File(_wfopen(path.c_str(), read ? L"rb" : (append ? L"ab" : L"wb")), &std::fclose);
#else
    return File(std::fopen(path.c_str(), read ? "rb" : (append ? "ab" : "wb")), &std::fclose);
#endif
}

void WriteFile(const fs::path& path, std::string_view bytes, bool append = false) {
    auto file = OpenFile(path, append);
    Require(static_cast<bool>(file), "Cannot open benchmark file for writing");
    Require(std::fwrite(bytes.data(), 1, bytes.size(), file.get()) == bytes.size(), "Cannot write benchmark file");
    Require(std::fclose(file.release()) == 0, "Cannot close benchmark output file");
}

std::unique_ptr<DB> OpenDB(const fs::path& path, const Options& options) {
    std::unique_ptr<DB> db;
    Require(DB::Open(path, options, &db), "Open database");
    return db;
}

Options BenchmarkOptions() {
    Options options;
    options.sync_wal = false;
    options.memtable_size_bytes = kMemtableBytes;
    options.bloom_bits_per_key = kBloomBitsPerKey;
    options.enable_background_compaction = false;
    return options;
}

std::string Key(std::string_view prefix, std::size_t index) {
    auto digits = std::to_string(index);
    if (digits.size() < 8) { digits.insert(0, 8 - digits.size(), '0'); }
    return std::string(prefix) + digits;
}

class Timings {
public:
    explicit Timings(std::size_t count) { samples_.reserve(count); }

    template <typename Operation>
    Status Measure(Operation operation) {
        const auto start = Clock::now();
        auto status = operation();
        const auto elapsed = Clock::now() - start;
        elapsed_ += elapsed;
        samples_.push_back(Microseconds(elapsed).count());
        return status;
    }

    Metrics Summarize() {
        Require(!samples_.empty() && elapsed_ > Clock::duration::zero(), "No positive operation timings");
        std::sort(samples_.begin(), samples_.end());
        const auto percentile = [&](std::size_t percent) {
            return samples_[(samples_.size() * percent + 99) / 100 - 1];
        };
        return {samples_.size(), static_cast<double>(samples_.size()) / Seconds(elapsed_).count(),
                Microseconds(elapsed_).count() / samples_.size(), percentile(50), percentile(95), percentile(99)};
    }

private:
    std::vector<double> samples_;
    Clock::duration elapsed_{};
};

void RunCore(const fs::path& root, bool quick, std::array<Benchmark, 4>& benchmarks) {
    const std::size_t count = quick ? 5000 : 50000;
    const std::size_t scan_count = quick ? 200 : 2000;
    std::vector<std::string> keys;
    keys.reserve(count);
    for (std::size_t i = 0; i < count; ++i) { keys.push_back(Key("key_", i)); }

    const auto options = BenchmarkOptions();
    const std::string value(128, 'v');
    auto sequential = OpenDB(root / "sequential", options);
    Timings writes(count);
    for (const auto& key : keys) {
        Require(writes.Measure([&] { return sequential->Put(key, value); }), "Sequential write");
    }
    benchmarks[0].metrics = writes.Summarize();
    Require(sequential->Flush(), "Flush sequential writes");
    const auto disk = sequential->Stats();
    Require(disk.memtable_entries == 0 && disk.l0_file_count != 0, "Read workload needs persisted data");

    std::mt19937 random(21943);
    std::vector<std::size_t> permutation(count);
    std::iota(permutation.begin(), permutation.end(), std::size_t{0});
    std::shuffle(permutation.begin(), permutation.end(), random);
    {
        auto shuffled = OpenDB(root / "random", options);
        Timings random_writes(count);
        for (const auto index : permutation) {
            Require(random_writes.Measure([&] { return shuffled->Put(keys[index], value); }), "Random write");
        }
        benchmarks[1].metrics = random_writes.Summarize();
        Require(shuffled->Close(), "Close random write database");
    }

    Timings reads(count);
    std::string output;
    for (const auto index : permutation) {
        Require(reads.Measure([&] { return sequential->Get(keys[index], &output); }), "Random hit");
        Require(output == value, "Random hit returned a different value");
    }
    benchmarks[2].metrics = reads.Summarize();

    std::uniform_int_distribution<std::size_t> start_index(0, count - kScanKeys);
    Timings scans(scan_count);
    std::vector<std::pair<std::string, std::string>> rows;
    for (std::size_t i = 0; i < scan_count; ++i) {
        const auto first = start_index(random);
        Require(scans.Measure([&] {
            return sequential->Scan(keys[first], keys[first + kScanKeys - 1], &rows, kScanKeys);
        }), "Range scan");
        Require(rows.size() == kScanKeys, "Range scan returned the wrong number of keys");
        for (std::size_t j = 0; j < rows.size(); ++j) {
            Require(rows[j].first == keys[first + j] && rows[j].second == value, "Range scan returned different data");
        }
    }
    benchmarks[3].metrics = scans.Summarize();
    Require(sequential->Close(), "Close read database");
}

void RunBloom(const fs::path& root, bool quick, BloomResult& result) {
    auto options = BenchmarkOptions();
    options.memtable_size_bytes = 256 * 1024;
    options.enable_bloom_filter = true;
    auto db = OpenDB(root / "bloom", options);
    const std::size_t count = quick ? 3000 : 30000;
    const std::size_t spread = quick ? 160 : 900;
    constexpr std::size_t tables = 6;
    const std::string value(32, 'b');
    // Both endpoints are present in every table. Each missing odd key tests all six tables.
    for (std::size_t table = 0; table < tables; ++table) {
        Require(db->Put(Key("bk_", 0), value), "Write Bloom lower endpoint");
        for (std::size_t i = 0; i < spread; ++i) {
            Require(db->Put(Key("bk_", 2 * (i * count / spread + 1 + table)), value), "Write Bloom dataset");
        }
        Require(db->Put(Key("bk_", 2 * (count + 1)), value), "Write Bloom upper endpoint");
        Require(db->Flush(), "Flush Bloom dataset");
    }
    const auto stats = db->Stats();
    Require(stats.memtable_entries == 0 && stats.l0_file_count == tables, "Unexpected Bloom benchmark table layout");

    std::vector<std::string> missing;
    missing.reserve(count);
    for (std::size_t i = 0; i < count; ++i) { missing.push_back(Key("bk_", 2 * i + 1)); }
    const auto pass = [&](bool enable) {
        BloomPass measured;
        const auto start = Clock::now();
        for (const auto& key : missing) {
            const auto status = db->Get(key, nullptr, &measured.stats, enable);
            if (!status.is_not_found()) {
                throw std::runtime_error("Bloom miss returned " + status.ToString());
            }
        }
        const auto time = Clock::now() - start;
        Require(time > Clock::duration::zero(), "No positive Bloom lookup duration");
        measured.ops_per_sec = static_cast<double>(count) / Seconds(time).count();
        measured.avg_us = Microseconds(time).count() / count;
        return measured;
    };
    result.lookup_count = missing.size();
    result.without = pass(false);
    result.with = pass(true);
    Require(result.without.stats.disk_block_reads == tables * missing.size(),
            "Bloom baseline did not read every candidate block");
    Require(result.with.stats.disk_block_reads == result.with.stats.bloom_false_positives
         && result.with.stats.bloom_rejects + result.with.stats.disk_block_reads == result.without.stats.disk_block_reads,
            "Bloom metrics did not account for every table lookup");
    Require(db->Close(), "Close Bloom benchmark database");
}

std::string CompactionValue(std::size_t generation) {
    auto value = std::to_string(generation) + ':';
    value.resize(128, 'c');
    return value;
}

void RunCompaction(const fs::path& root, bool quick, CompactionResult& result) {
    auto options = BenchmarkOptions();
    options.memtable_size_bytes = 256 * 1024;
    auto db = OpenDB(root / "compaction", options);
    const std::size_t population = quick ? 1500 : 15000;
    const std::size_t writes = quick ? 4000 : 40000;
    const std::size_t deletes = quick ? 500 : 5000;
    for (std::size_t i = 0; i < writes; ++i) {
        Require(db->Put(Key("ck_", i % population), CompactionValue(i)), "Write compaction dataset");
        ++result.keys_written;
    }
    for (std::size_t i = 0; i < deletes; ++i) {
        Require(db->Delete(Key("ck_", i)), "Delete compaction key");
    }
    Require(db->Flush(), "Flush compaction dataset");
    const auto before = db->Stats();
    result.before_bytes = before.total_sst_bytes;
    result.before_files = before.l0_file_count + before.l1_file_count;
    Require(db->Compact(), "Compact benchmark database");
    const auto after = db->Stats();
    result.after_bytes = after.total_sst_bytes;
    result.after_files = after.l0_file_count + after.l1_file_count;

    std::string value;
    for (std::size_t i = 0; i < population; ++i) {
        const auto status = db->Get(Key("ck_", i), &value);
        if (i < deletes) {
            Require(status.is_not_found(), "Compaction did not preserve deletion");
            ++result.deleted_keys;
        } else {
            Require(status, "Read compacted key");
            const auto latest = i + (writes - 1 - i) / population * population;
            Require(value == CompactionValue(latest), "Compaction lost the latest version");
            ++result.unique_live_keys;
        }
    }
    Require(db->Close(), "Close compaction benchmark database");
}

void RunCrashWorker(const fs::path& db_dir, const fs::path& ready, std::size_t count) {
    Options options;
    options.sync_wal = true;
    options.memtable_size_bytes = 64 * 1024;
    auto db = OpenDB(db_dir, options);
    for (std::size_t i = 0; i < count; ++i) {
        Require(db->Put(Key("key_", i), Key("committed_", i)), "Commit crash worker key");
    }
    WriteFile(ready, "R");
    for (std::size_t i = 0;; ++i) {
        Require(db->Put(Key("after_ready_", i), "in flight"), "Continue crash worker writes");
        if (i == 0) { WriteFile(ready, "W", true); }
    }
}

fs::path ExecutablePath() {
#ifdef _WIN32
    std::wstring path(512, '\0');
    for (;;) {
        const auto size = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
        Require(size != 0, "Cannot locate benchmark executable");
        if (size < path.size()) { return fs::path(path.substr(0, size)); }
        Require(path.size() < 32768, "Benchmark executable path too long");
        path.resize(path.size() * 2);
    }
#else
    return fs::read_symlink("/proc/self/exe");
#endif
}

class Child {
public:
    Child(const fs::path& executable, const fs::path& db_dir, const fs::path& ready, std::size_t count) {
#ifdef _WIN32
        auto cmd = L"\"" + executable.native() + L"\" --crash-worker \"" + db_dir.native()
                 + L"\" \"" + ready.native() + L"\" " + std::to_wstring(count);
        STARTUPINFOW startup{};
        startup.cb = sizeof(startup);
        PROCESS_INFORMATION child{};
        Require(CreateProcessW(executable.c_str(), cmd.data(), nullptr, nullptr, FALSE, 0,
                               nullptr, nullptr, &startup, &child) != 0, "Cannot launch crash worker");
        CloseHandle(child.hThread);
        process_ = child.hProcess;
#else
        auto program = executable.native();
        std::string flag = "--crash-worker";
        auto dir = db_dir.native();
        auto marker = ready.native();
        auto number = std::to_string(count);
        char* args[]{program.data(), flag.data(), dir.data(), marker.data(), number.data(), nullptr};
        pid_ = ::fork();
        if (pid_ == 0) {
            ::execv(program.c_str(), args);
            ::_exit(127);
        }
        Require(pid_ > 0, "Cannot launch crash worker");
#endif
    }

    Child(const Child&) = delete;
    Child& operator=(const Child&) = delete;
    ~Child() {
#ifdef _WIN32
        if (Running()) { (void)KillAndWait(); }
        CloseHandle(process_);
#else
        if (pid_ > 0 && Running()) { (void)KillAndWait(); }
#endif
    }

    bool Running() {
#ifdef _WIN32
        return WaitForSingleObject(process_, 0) == WAIT_TIMEOUT;
#else
        if (pid_ <= 0) { return false; }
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
        DWORD code = 0;
        return GetExitCodeProcess(process_, &code) && code == 137;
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

void RunCrash(const fs::path& root, bool quick, CrashResult& result) {
    const std::size_t count = quick ? 500 : 5000;
    const auto dir = root / "crash db";
    const auto ready = root / "crash ready";
    {
        Child child(ExecutablePath(), dir, ready, count);
        const auto deadline = Clock::now() + 60s;
        while (true) {
            Require(child.Running(), "Crash worker exited before being terminated");
            std::error_code error;
            const auto bytes = fs::file_size(ready, error);
            if (!error && bytes >= 2) { break; }
            Require(Clock::now() < deadline, "Crash worker did not signal readiness in time");
            std::this_thread::sleep_for(2ms);
        }
        result.committed_keys = count;
        std::this_thread::sleep_for(20ms);
        Require(child.KillAndWait(), "Crash worker did not exit by forced termination");
    }

    fs::path latest;
    std::uint64_t latest_id = 0;
    for (const auto& entry : fs::directory_iterator(dir)) {
        if (entry.path().extension() != ".wal") { continue; }
        const auto stem = entry.path().stem().string();
        if (!stem.starts_with("wal_")) { continue; }
        const auto id = std::stoull(stem.substr(4));
        if (id > latest_id) {
            latest_id = id;
            latest = entry.path();
        }
    }
    Require(!latest.empty(), "Crash worker left no WAL");
    const std::array<char, 9> tail{0, 0, 0, 0, 1, 0, 0, 0, 0};
    WriteFile(latest, std::string_view(tail.data(), tail.size()), true);
    Options options;
    options.create_if_missing = false;
    options.enable_background_compaction = false;
    auto db = OpenDB(dir, options);
    result.corrupted_tail_handled = db->Stats().corrupted_tail_handled;
    for (std::size_t i = 0; i < count; ++i) {
        std::string value;
        const auto status = db->Get(Key("key_", i), &value);
        if (status.ok() && value == Key("committed_", i)) { ++result.recovered_keys; }
        else if (!status.ok() && !status.is_not_found()) { Require(status, "Recover crash worker key"); }
    }
    Require(db->Close(), "Close recovered database");
}

std::string Quote(std::string_view text) {
    constexpr std::string_view hex = "0123456789abcdef";
    std::string output(1, '"');
    for (const char ch : text) {
        const auto byte = static_cast<unsigned char>(ch);
        if (ch == '"' || ch == '\\') {
            output.push_back('\\');
            output.push_back(ch);
        } else if (byte < 0x20 || ch == '<' || ch == '>' || ch == '&') {
            output += "\\u00";
            output.push_back(hex[byte >> 4]);
            output.push_back(hex[byte & 0xF]);
        } else {
            output.push_back(ch);
        }
    }
    output.push_back('"');
    return output;
}

std::string Quote(std::u8string_view text) {
    return Quote(std::string_view(reinterpret_cast<const char*>(text.data()), text.size()));
}

bool ValidUtf8(std::string_view text) {
    for (std::size_t i = 0; i < text.size();) {
        const auto first = static_cast<unsigned char>(text[i++]);
        if (first < 0x80) { continue; }
        unsigned count = 0;
        std::uint32_t codepoint = 0;
        std::uint32_t minimum = 0;
        if (first >= 0xC2 && first <= 0xDF) {
            count = 1;
            codepoint = first & 0x1F;
            minimum = 0x80;
        } else if (first >= 0xE0 && first <= 0xEF) {
            count = 2;
            codepoint = first & 0x0F;
            minimum = 0x800;
        } else if (first >= 0xF0 && first <= 0xF4) {
            count = 3;
            codepoint = first & 0x07;
            minimum = 0x10000;
        } else {
            return false;
        }
        if (text.size() - i < count) { return false; }
        for (unsigned j = 0; j < count; ++j) {
            const auto byte = static_cast<unsigned char>(text[i++]);
            if ((byte & 0xC0) != 0x80) { return false; }
            codepoint = (codepoint << 6) | (byte & 0x3F);
        }
        if (codepoint < minimum || codepoint > 0x10FFFF || (codepoint >= 0xD800 && codepoint <= 0xDFFF)) {
            return false;
        }
    }
    return true;
}

// Validate the entire array before carrying existing records into the JavaScript bundle.
class HistoryParser {
public:
    explicit HistoryParser(std::string_view bytes) : bytes_(bytes) {}

    std::deque<std::string> Parse() {
        std::deque<std::string> records;
        Check(ValidUtf8(bytes_));
        Take("\xEF\xBB\xBF");
        Space();
        Check(Take('['));
        Space();
        if (!Take(']')) {
            for (;;) {
                Space();
                const auto start = pos_;
                Value(0);
                records.emplace_back(bytes_.substr(start, pos_ - start));
                if (records.size() > 29) { records.pop_front(); }
                Space();
                if (Take(']')) { break; }
                Check(Take(','));
            }
        }
        Space();
        Check(pos_ == bytes_.size());
        return records;
    }

private:
    static void Check(bool valid) {
        Require(valid, "history.json must contain a valid UTF-8 JSON array");
    }

    char Peek() const { return pos_ < bytes_.size() ? bytes_[pos_] : '\0'; }

    bool Take(char ch) {
        if (Peek() != ch || pos_ == bytes_.size()) { return false; }
        ++pos_;
        return true;
    }

    bool Take(std::string_view word) {
        if (!bytes_.substr(pos_).starts_with(word)) { return false; }
        pos_ += word.size();
        return true;
    }

    void Space() {
        while (Peek() == ' ' || Peek() == '\n' || Peek() == '\r' || Peek() == '\t') { ++pos_; }
    }

    static bool Digit(char ch) { return ch >= '0' && ch <= '9'; }
    static bool Hex(char ch) {
        return Digit(ch) || (ch >= 'a' && ch <= 'f') || (ch >= 'A' && ch <= 'F');
    }

    void Digits() {
        Check(Digit(Peek()));
        do { ++pos_; } while (Digit(Peek()));
    }

    void Number() {
        Take('-');
        if (!Take('0')) { Digits(); }
        if (Take('.')) { Digits(); }
        if (Take('e') || Take('E')) {
            if (!Take('+')) { Take('-'); }
            Digits();
        }
    }

    void String() {
        Check(Take('"'));
        while (!Take('"')) {
            Check(static_cast<unsigned char>(Peek()) >= 0x20);
            if (!Take('\\')) {
                ++pos_;
                continue;
            }
            if (Take('u')) {
                for (unsigned count = 0; count < 4; ++count) {
                    Check(Hex(Peek()));
                    ++pos_;
                }
            } else {
                Check(pos_ < bytes_.size()
                      && std::string_view("\"\\/bfnrt").find(Peek()) != std::string_view::npos);
                ++pos_;
            }
        }
    }

    void Value(unsigned depth) {
        Check(depth <= 128);
        if (Peek() == '"') { String(); return; }
        if (Take("true") || Take("false") || Take("null")) { return; }
        const bool object = Take('{');
        if (!object && !Take('[')) { Number(); return; }
        const char closing = object ? '}' : ']';
        Space();
        if (Take(closing)) { return; }
        for (;;) {
            Space();
            if (object) {
                String();
                Space();
                Check(Take(':'));
                Space();
            }
            Value(depth + 1);
            Space();
            if (Take(closing)) { return; }
            Check(Take(','));
        }
    }

    std::string_view bytes_;
    std::size_t pos_ = 0;
};

double Finite(double number) { return std::isfinite(number) ? number : 0.0; }

std::ostringstream JsonStream() {
    std::ostringstream stream;
    stream.imbue(std::locale::classic());
    stream << std::setprecision(10) << std::boolalpha;
    return stream;
}

std::string SerializeReport(const Report& report) {
    auto out = JsonStream();
    out << "{\n  \"meta\": {\"run_id\": " << Quote(report.run_id)
        << ", \"engine\": \"MiniKV C++20 (LSM-Tree)\", \"platform\": " << Quote(report.platform)
        << ", \"started_at\": " << Quote(report.started_at) << ", \"duration_sec\": " << Finite(report.duration_sec)
        << ", \"memtable_limit_mb\": " << kMemtableBytes / (1024 * 1024)
        << ", \"bloom_bits_per_key\": " << kBloomBitsPerKey << "},\n  \"benchmarks\": [\n";
    for (std::size_t i = 0; i < report.benchmarks.size(); ++i) {
        const auto& benchmark = report.benchmarks[i];
        const auto& metric = benchmark.metrics;
        out << "    {\"name\": " << Quote(benchmark.name) << ", \"label\": " << Quote(benchmark.label)
            << ", \"ops\": " << metric.ops << ", \"ops_per_sec\": " << Finite(metric.ops_per_sec)
            << ", \"avg_us\": " << Finite(metric.avg_us) << ", \"p50_us\": " << Finite(metric.p50_us)
            << ", \"p95_us\": " << Finite(metric.p95_us) << ", \"p99_us\": " << Finite(metric.p99_us) << "}"
            << (i + 1 == report.benchmarks.size() ? "\n" : ",\n");
    }
    const auto& bloom = report.bloom;
    const auto write_bloom = [&](std::string_view name, const BloomPass& pass) {
        out << "    " << Quote(name) << ": {\"ops_per_sec\": " << Finite(pass.ops_per_sec)
            << ", \"avg_us\": " << Finite(pass.avg_us) << ", \"disk_block_reads\": " << pass.stats.disk_block_reads;
    };
    out << "  ],\n  \"bloom_comparison\": {\n    \"lookup_count\": " << bloom.lookup_count << ",\n";
    write_bloom("without_bloom", bloom.without);
    out << "},\n";
    write_bloom("with_bloom", bloom.with);
    out << ", \"false_positive_rate\": " << Finite(bloom.FalsePositiveRate()) << "}\n  },\n";

    const auto& compaction = report.compaction;
    out << "  \"compaction_effect\": {\"keys_written\": " << compaction.keys_written
        << ", \"unique_live_keys\": " << compaction.unique_live_keys
        << ", \"deleted_keys\": " << compaction.deleted_keys << ", \"before_bytes\": " << compaction.before_bytes
        << ", \"after_bytes\": " << compaction.after_bytes << ", \"before_sst_files\": " << compaction.before_files
        << ", \"after_sst_files\": " << compaction.after_files
        << ", \"space_reclaimed_pct\": " << std::fixed << std::setprecision(2) << Finite(compaction.Reclaimed())
        << "},\n  \"crash_recovery\": {\"committed_keys\": " << report.crash.committed_keys
        << ", \"recovered_keys\": " << report.crash.recovered_keys
        << ", \"corrupted_tail_handled\": " << report.crash.corrupted_tail_handled
        << ", \"zero_data_loss\": " << report.crash.ZeroDataLoss()
        << "},\n  \"gate\": {\"all_checks_passed\": " << report.passed << "}\n}\n";
    return out.str();
}

std::string SerializeSummary(const Report& report) {
    auto out = JsonStream();
    const auto base = report.bloom.without.ops_per_sec;
    const auto speedup = base > 0 ? report.bloom.with.ops_per_sec / base : 0;
    out << "{\"run_id\": " << Quote(report.run_id) << ", \"started_at\": " << Quote(report.started_at)
        << ", \"platform\": " << Quote(report.platform)
        << ", \"seq_write_ops_sec\": " << Finite(report.benchmarks[0].metrics.ops_per_sec)
        << ", \"rand_read_ops_sec\": " << Finite(report.benchmarks[2].metrics.ops_per_sec)
        << std::fixed << std::setprecision(2)
        << ", \"bloom_speedup_x\": " << Finite(speedup)
        << ", \"space_reclaimed_pct\": " << Finite(report.compaction.Reclaimed())
        << ", \"zero_data_loss\": " << report.crash.ZeroDataLoss() << '}';
    return out.str();
}

std::string UpdateHistory(const fs::path& path, const Report& report) {
    std::deque<std::string> records;
    if (fs::exists(path)) {
        auto file = OpenFile(path, false, true);
        Require(static_cast<bool>(file), "Cannot open history.json");
        std::string bytes;
        std::array<char, 4096> chunk{};
        for (std::size_t count; (count = std::fread(chunk.data(), 1, chunk.size(), file.get())) != 0;) {
            bytes.append(chunk.data(), count);
        }
        Require(std::ferror(file.get()) == 0, "Cannot read history.json");
        records = HistoryParser(bytes).Parse();
    }
    records.push_back(SerializeSummary(report));
    std::string history = "[\n";
    for (std::size_t i = 0; i < records.size(); ++i) {
        history += "  ";
        history += records[i];
        history += i + 1 == records.size() ? "\n" : ",\n";
    }
    history += "]\n";
    return history;
}

void Export(const fs::path& output, const Report& report) {
    fs::create_directories(output);
    const auto json = SerializeReport(report);
    const auto history = UpdateHistory(output / "history.json", report);
    const auto bundle = "window.__MINIKV_DATA__ = {\n  \"report\": " + json
                      + ",\n  \"history\": " + history + "};\n";
    const std::array<std::pair<fs::path, std::string_view>, 3> files{{
        {output / "report.json", json}, {output / "history.json", history}, {output / "bundle.js", bundle},
    }};
    std::vector<fs::path> staged;
    try {
        for (const auto& [path, bytes] : files) {
            auto tmp = path;
            tmp += ".tmp";
            staged.push_back(tmp);
            WriteFile(tmp, bytes);
        }
        for (std::size_t i = 0; i < files.size(); ++i) { fs::rename(staged[i], files[i].first); }
    } catch (...) {
        for (const auto& path : staged) {
            std::error_code error;
            fs::remove(path, error);
        }
        throw;
    }
}

std::string Platform() {
#ifdef _WIN32
    std::string name = "Windows";
#elif defined(__linux__)
    std::string name = "Linux";
#else
    std::string name = "POSIX";
#endif
#if defined(__x86_64__) || defined(_M_X64)
    return name + " x86_64";
#elif defined(__aarch64__) || defined(_M_ARM64)
    return name + " arm64";
#elif defined(__i386__) || defined(_M_IX86)
    return name + " x86";
#else
    return name;
#endif
}

void SetTime(Report& report) {
    const auto now = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
    std::tm utc{};
#ifdef _WIN32
    Require(::gmtime_s(&utc, &now) == 0, "Cannot format benchmark timestamp");
#else
    Require(::gmtime_r(&now, &utc) != nullptr, "Cannot format benchmark timestamp");
#endif
    auto run = JsonStream();
    run << std::put_time(&utc, "%Y%m%d-%H%M%S-bench");
    report.run_id = run.str();
    auto iso = JsonStream();
    iso << std::put_time(&utc, "%Y-%m-%dT%H:%M:%SZ");
    report.started_at = iso.str();
}

template <typename Experiment>
bool RunExperiment(std::string_view name, Experiment experiment) {
    std::cout << "Running " << name << "...\n" << std::flush;
    try {
        experiment();
        return true;
    } catch (const std::exception& error) {
        std::cerr << name << ": " << error.what() << '\n';
        return false;
    }
}

int RunBench(const fs::path& result_dir, bool quick) {
    Report report;
    SetTime(report);
    report.platform = Platform();
    const auto start = Clock::now();
    const auto completed = RunExperiment("MiniKV benchmark", [&] {
        Scratch scratch;
        const bool core = RunExperiment("core workloads", [&] { RunCore(scratch.path, quick, report.benchmarks); });
        const bool bloom = RunExperiment("Bloom comparison", [&] { RunBloom(scratch.path, quick, report.bloom); });
        const bool compaction = RunExperiment("compaction", [&] { RunCompaction(scratch.path, quick, report.compaction); });
        const bool crash = RunExperiment("forced termination and WAL recovery", [&] {
            RunCrash(scratch.path, quick, report.crash);
        });
        report.passed = core && bloom && compaction && crash
            && std::all_of(report.benchmarks.begin(), report.benchmarks.end(), [](const Benchmark& benchmark) {
                return std::isfinite(benchmark.metrics.ops_per_sec) && benchmark.metrics.ops_per_sec > 0;
            })
            && report.bloom.ReadReduction() >= 0.95 && report.bloom.FalsePositiveRate() < 0.02
            && report.compaction.Reclaimed() > 30.0 && report.compaction.after_bytes < report.compaction.before_bytes
            && report.crash.ZeroDataLoss() && report.crash.corrupted_tail_handled;
    });
    report.duration_sec = Seconds(Clock::now() - start).count();
    if (!completed) { report.passed = false; }
    Export(result_dir, report);
    std::cout << "Wrote report.json, history.json and bundle.js\n"
              << "Gate: " << (report.passed ? "PASS" : "FAIL") << '\n';
    return report.passed ? 0 : 1;
}

bool Equals(std::basic_string_view<Argument> arg, std::string_view ascii) {
    return arg.size() == ascii.size() && std::equal(arg.begin(), arg.end(), ascii.begin());
}

void Usage(std::ostream& out) {
    out << "Usage: minikv_bench [--output-dir <dir>] [--quick] [--help]\n"
        << "Default output: dashboard/data\n";
}

int Run(int argc, Argument* argv[]) {
    try {
        if (argc >= 2 && Equals(argv[1], "--crash-worker")) {
            if (argc != 5) { return 2; }
            std::size_t count = 0;
            for (const auto digit : std::basic_string_view<Argument>(argv[4])) {
                if (digit < '0' || digit > '9' || count > 100000) { return 2; }
                count = count * 10 + static_cast<unsigned>(digit - '0');
            }
            if (count == 0 || count > 100000) { return 2; }
            RunCrashWorker(fs::path(argv[2]), fs::path(argv[3]), count);
            return 0;
        }
        fs::path output = fs::path("dashboard") / "data";
        bool quick = false;
        for (int i = 1; i < argc; ++i) {
            const std::basic_string_view<Argument> arg(argv[i]);
            if (Equals(arg, "--help")) { Usage(std::cout); return 0; }
            if (Equals(arg, "--quick")) { quick = true; }
            else if (Equals(arg, "--output-dir") && i + 1 < argc && argv[i + 1][0] != 0) { output = argv[++i]; }
            else { Usage(std::cerr); return 2; }
        }
        return RunBench(output, quick);
    } catch (const std::exception& error) {
        std::cerr << "minikv_bench: " << error.what() << '\n';
        return 1;
    }
}

}  // namespace

#ifdef _WIN32
int wmain(int argc, wchar_t* argv[]) { return Run(argc, argv); }
#else
int main(int argc, char* argv[]) { return Run(argc, argv); }
#endif
