#include "minikv/db.hpp"

#include <charconv>
#include <cstddef>
#include <cstdio>
#include <filesystem>
#include <iostream>
#include <memory>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <io.h>
#else
#include <unistd.h>
#endif

namespace {

#ifdef _WIN32
using Argument = wchar_t;
#else
using Argument = char;
#endif

void Help() {
    std::cout << "Commands:\n"
              << "  put <key> <value>       Store a value (spaces allowed; use \"\" for empty)\n"
              << "  get <key>               Read a value\n"
              << "  del <key>               Delete a key\n"
              << "  scan <start> <end> [limit]  Scan inclusive bounds (0 means unlimited)\n"
              << "  flush                   Flush the memtable\n"
              << "  compact                 Compact the tables\n"
              << "  stats                   Show database counters\n"
              << "  help                    Show commands\n"
              << "  quit | exit             Close the database\n";
}

void Usage(std::ostream& out) {
    out << "Usage: minikv_cli [--db <dir>] [--no-sync] [--help]\n"
        << "Default database: ./minikv_data\n";
}

bool Equals(std::basic_string_view<Argument> arg, std::string_view ascii) {
    if (arg.size() != ascii.size()) { return false; }
    for (std::size_t i = 0; i < ascii.size(); ++i) {
        if (arg[i] != ascii[i]) { return false; }
    }
    return true;
}

bool Space(char ch) { return ch == ' ' || ch == '\t' || ch == '\r'; }

void SkipSpace(std::string_view& line) {
    while (!line.empty() && Space(line.front())) { line.remove_prefix(1); }
}

bool Finished(std::string_view line) {
    SkipSpace(line);
    return line.empty();
}

bool ReadToken(std::string_view& line, std::string& token) {
    SkipSpace(line);
    if (line.empty()) { return false; }
    token.clear();
    if (line.front() != '"') {
        std::size_t end = 0;
        while (end < line.size() && !Space(line[end])) { ++end; }
        token = line.substr(0, end);
        line.remove_prefix(end);
        return true;
    }
    line.remove_prefix(1);
    while (!line.empty()) {
        const char ch = line.front();
        line.remove_prefix(1);
        if (ch == '"') { return line.empty() || Space(line.front()); }
        if (ch == '\\' && !line.empty() && (line.front() == '"' || line.front() == '\\')) {
            token.push_back(line.front());
            line.remove_prefix(1);
        } else {
            token.push_back(ch);
        }
    }
    return false;
}

void PrintStatus(const minikv::Status& status) {
    if (status.ok()) { std::cout << "OK\n"; }
    else { std::cerr << status.ToString() << '\n'; }
}

void PrintStats(const minikv::DBStats& stats) {
    std::cout << "memtable_bytes: " << stats.memtable_bytes << '\n'
              << "memtable_entries: " << stats.memtable_entries << '\n'
              << "l0_file_count: " << stats.l0_file_count << '\n'
              << "l0_total_bytes: " << stats.l0_total_bytes << '\n'
              << "l1_file_count: " << stats.l1_file_count << '\n'
              << "l1_total_bytes: " << stats.l1_total_bytes << '\n'
              << "total_sst_bytes: " << stats.total_sst_bytes << '\n'
              << "wal_bytes: " << stats.wal_bytes << '\n'
              << "flush_count: " << stats.flush_count << '\n'
              << "compaction_count: " << stats.compaction_count << '\n'
              << "disk_block_reads: " << stats.disk_block_reads << '\n'
              << "bloom_rejects: " << stats.bloom_rejects << '\n'
              << "bloom_false_positives: " << stats.bloom_false_positives << '\n'
              << "recovered_wal_records: " << stats.recovered_wal_records << '\n'
              << "corrupted_tail_handled: " << (stats.corrupted_tail_handled ? "true" : "false") << '\n';
}

bool Invalid(std::string_view usage) {
    std::cerr << "Usage: " << usage << '\n';
    return true;
}

bool Execute(minikv::DB& db, std::string_view line) {
    if (Finished(line)) { return true; }
    std::string command;
    if (!ReadToken(line, command)) { return Invalid("help"); }
    for (char& ch : command) {
        if (ch >= 'A' && ch <= 'Z') { ch = static_cast<char>(ch - 'A' + 'a'); }
    }

    std::string key;
    if (command == "put") {
        if (!ReadToken(line, key)) { return Invalid("put <key> <value>"); }
        SkipSpace(line);
        if (line.empty()) { return Invalid("put <key> <value>"); }
        if (line.front() == '"') {
            std::string value;
            if (!ReadToken(line, value) || !Finished(line)) { return Invalid("put <key> <value>"); }
            PrintStatus(db.Put(key, value));
        } else {
            PrintStatus(db.Put(key, line));
        }
        return true;
    }

    if (command == "get" || command == "del") {
        if (!ReadToken(line, key) || !Finished(line)) { return Invalid(command + " <key>"); }
        if (command == "del") { PrintStatus(db.Delete(key)); }
        else {
            std::string value;
            const auto status = db.Get(key, &value);
            if (status.is_not_found()) { std::cout << "(not found)\n"; }
            else if (status.ok()) { std::cout << value << '\n'; }
            else { PrintStatus(status); }
        }
        return true;
    }

    if (command == "scan") {
        constexpr std::string_view usage = "scan <start_key> <end_key> [limit]";
        std::string end;
        if (!ReadToken(line, key) || !ReadToken(line, end)) { return Invalid(usage); }
        std::size_t limit = 0;
        if (!Finished(line)) {
            std::string token;
            if (!ReadToken(line, token) || token.empty() || !Finished(line)) { return Invalid(usage); }
            const auto parsed = std::from_chars(token.data(), token.data() + token.size(), limit);
            if (parsed.ec != std::errc{} || parsed.ptr != token.data() + token.size()) {
                return Invalid(usage);
            }
        }
        std::vector<std::pair<std::string, std::string>> rows;
        const auto status = db.Scan(key, end, &rows, limit);
        if (!status.ok()) { PrintStatus(status); }
        else if (rows.empty()) { std::cout << "(empty)\n"; }
        else {
            for (const auto& [row_key, value] : rows) { std::cout << row_key << " => " << value << '\n'; }
        }
        return true;
    }

    if (!Finished(line)) { return Invalid(command); }
    if (command == "quit" || command == "exit") { return false; }
    if (command == "flush") { PrintStatus(db.Flush()); }
    else if (command == "compact") { PrintStatus(db.Compact()); }
    else if (command == "stats") { PrintStats(db.Stats()); }
    else if (command == "help") { Help(); }
    else { std::cerr << "Unknown command. Type help for available commands.\n"; }
    return true;
}

int Run(int argc, Argument* argv[]) {
    std::filesystem::path dir = "minikv_data";
    minikv::Options options;
    for (int i = 1; i < argc; ++i) {
        const std::basic_string_view<Argument> arg(argv[i]);
        if (Equals(arg, "--help")) {
            Usage(std::cout);
            Help();
            return 0;
        }
        if (Equals(arg, "--no-sync")) { options.sync_wal = false; }
        else if (Equals(arg, "--db") && i + 1 < argc && argv[i + 1][0] != 0) { dir = argv[++i]; }
        else {
            Usage(std::cerr);
            return 2;
        }
    }
    std::unique_ptr<minikv::DB> db;
    const auto status = minikv::DB::Open(dir, options, &db);
    if (!status.ok()) {
        PrintStatus(status);
        return 1;
    }
#ifdef _WIN32
    const bool interactive = _isatty(_fileno(stdin)) != 0 && _isatty(_fileno(stdout)) != 0;
#else
    const bool interactive = ::isatty(STDIN_FILENO) != 0 && ::isatty(STDOUT_FILENO) != 0;
#endif
    std::string line;
    for (;;) {
        if (interactive) { std::cout << "minikv> " << std::flush; }
        if (!std::getline(std::cin, line)) { break; }
        if (!line.empty() && line.back() == '\r') { line.pop_back(); }
        if (!Execute(*db, line)) { break; }
    }
    const auto closed = db->Close();
    if (!closed.ok()) { PrintStatus(closed); return 1; }
    if (std::cin.bad()) { std::cerr << "Cannot read commands from stdin\n"; return 1; }
    return 0;
}

}  // namespace

#ifdef _WIN32
int wmain(int argc, wchar_t* argv[]) { return Run(argc, argv); }
#else
int main(int argc, char* argv[]) { return Run(argc, argv); }
#endif
