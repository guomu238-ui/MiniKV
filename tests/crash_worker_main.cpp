#include "minikv/db.hpp"

#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <iostream>
#include <memory>
#include <string>
#include <string_view>

namespace {

#ifdef _WIN32
using Argument = wchar_t;
#else
using Argument = char;
#endif

bool Signal(const std::filesystem::path& path, bool writing) {
#ifdef _WIN32
    auto* file = _wfopen(path.c_str(), writing ? L"ab" : L"wb");
#else
    auto* file = std::fopen(path.c_str(), writing ? "ab" : "wb");
#endif
    if (file == nullptr) { return false; }
    const auto written = std::fputc(writing ? 'W' : 'R', file);
    const auto closed = std::fclose(file);
    return written != EOF && closed == 0;
}

bool Succeeded(const minikv::Status& status) {
    if (status.ok()) { return true; }
    std::cerr << status.ToString() << '\n';
    return false;
}

int Run(int argc, Argument* argv[]) {
    if (argc != 4) {
        std::cerr << "Usage: minikv_crash_worker <db_dir> <ready_file> <key_count>\n";
        return 2;
    }
    unsigned count = 0;
    for (const auto digit : std::basic_string_view<Argument>(argv[3])) {
        if (digit < '0' || digit > '9' || count > 100000) { return 2; }
        count = count * 10 + static_cast<unsigned>(digit - '0');
    }
    if (count == 0 || count > 100000) { return 2; }
    const std::filesystem::path db_dir(argv[1]);
    const std::filesystem::path ready_file(argv[2]);
    minikv::Options options;
    options.sync_wal = true;
    options.memtable_size_bytes = 64 * 1024;
    options.l0_compaction_trigger = 4;
    std::unique_ptr<minikv::DB> db;
    if (!Succeeded(minikv::DB::Open(db_dir, options, &db))) { return 1; }

    for (unsigned i = 0; i < count; ++i) {
        const auto suffix = std::to_string(i);
        const auto key = "key_" + suffix;
        if (!Succeeded(db->Put(key, "value_" + suffix))) { return 1; }
        if (i % 3 == 0 && !Succeeded(db->Put(key, "updated_" + suffix))) { return 1; }
        if (i % 41 == 0) {
            const auto deleted = "deleted_" + suffix;
            if (!Succeeded(db->Put(deleted, "remove me")) || !Succeeded(db->Delete(deleted))) { return 1; }
        }
    }
    if (!Signal(ready_file, false)) { return 1; }
    for (std::uint64_t i = 0;; ++i) {
        if (!Succeeded(db->Put("after_ready_" + std::to_string(i), "in flight"))) { return 1; }
        if (i == 0 && !Signal(ready_file, true)) { return 1; }
    }
}

}  // namespace

#ifdef _WIN32
int wmain(int argc, wchar_t* argv[]) { return Run(argc, argv); }
#else
int main(int argc, char* argv[]) { return Run(argc, argv); }
#endif
