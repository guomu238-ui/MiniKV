#include "minikv/wal.hpp"

#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <functional>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

#ifdef _WIN32
#include <io.h>
#else
#include <unistd.h>
#endif

#include "minikv/crc32.hpp"

namespace minikv {
namespace {

using File = std::unique_ptr<std::FILE, decltype(&std::fclose)>;

std::FILE* OpenFile(const std::filesystem::path& path, bool append) {
#ifdef _WIN32
    return _wfopen(path.c_str(), append ? L"ab" : L"rb");
#else
    return std::fopen(path.c_str(), append ? "ab" : "rb");
#endif
}

void Put32(std::string& bytes, std::uint32_t value) {
    for (unsigned shift = 0; shift < 32; shift += 8) {
        bytes.push_back(static_cast<char>((value >> shift) & 0xFFu));
    }
}

std::uint32_t Get32(const char* bytes) {
    std::uint32_t value = 0;
    for (unsigned i = 0; i < 4; ++i) {
        value |= static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[i])) << (i * 8);
    }
    return value;
}

Status SyncFile(std::FILE* file) {
    if (std::fflush(file) != 0) { return Status::IOError("WAL flush failed"); }
#ifdef _WIN32
    if (_commit(_fileno(file)) != 0) { return Status::IOError("WAL sync failed"); }
#else
    if (::fsync(::fileno(file)) != 0) { return Status::IOError("WAL sync failed"); }
#endif
    return Status::OK();
}

}  // namespace

WalWriter::WalWriter(std::FILE* file, bool sync_on_write, std::uint64_t size)
    : file_(file), sync_on_write_(sync_on_write), size_(size) {}

Status WalWriter::Open(const std::filesystem::path& path, bool sync_on_write,
                       std::unique_ptr<WalWriter>* out) {
    if (out == nullptr) { return Status::InvalidArgument("Null WAL writer output"); }
    File file(OpenFile(path, true), &std::fclose);
    if (!file) { return Status::IOError("Cannot open WAL for append"); }
    std::error_code error;
    const auto size = std::filesystem::file_size(path, error);
    if (error) { return Status::IOError("Cannot determine WAL size"); }
    auto writer = std::unique_ptr<WalWriter>(new WalWriter(file.get(), sync_on_write, size));
    file.release();
    *out = std::move(writer);
    return Status::OK();
}

WalWriter::~WalWriter() { Close(); }

Status WalWriter::Append(RecordType type, std::string_view key, std::string_view value) {
    if (file_ == nullptr || failed_) { return Status::IOError("WAL writer is closed or failed"); }
    constexpr auto max_length = std::numeric_limits<std::uint32_t>::max();
    if (key.size() > max_length || value.size() > max_length) {
        return Status::InvalidArgument("WAL key or value exceeds 32-bit length");
    }
    const auto payload_size = static_cast<std::uint64_t>(key.size()) + value.size();
    if (payload_size > std::numeric_limits<std::size_t>::max() - 13) {
        return Status::InvalidArgument("WAL record exceeds addressable size");
    }
    std::string body;
    body.reserve(9 + static_cast<std::size_t>(payload_size));
    body.push_back(static_cast<char>(type));
    Put32(body, static_cast<std::uint32_t>(key.size()));
    Put32(body, static_cast<std::uint32_t>(value.size()));
    body.append(key);
    body.append(value);
    std::string record;
    record.reserve(4 + body.size());
    Put32(record, Crc32(body));
    record += body;
    const auto written = std::fwrite(record.data(), 1, record.size(), file_);
    size_ += written;
    if (written != record.size()) {
        failed_ = true;
        return Status::IOError("WAL append failed");
    }
    return sync_on_write_ ? Sync() : Status::OK();
}

Status WalWriter::AppendPut(std::string_view key, std::string_view value) {
    return Append(RecordType::kPut, key, value);
}
Status WalWriter::AppendDelete(std::string_view key) { return Append(RecordType::kDelete, key, ""); }

Status WalWriter::Sync() {
    if (file_ == nullptr || failed_) { return Status::IOError("WAL writer is closed or failed"); }
    const auto status = SyncFile(file_);
    if (!status.ok()) { failed_ = true; }
    return status;
}

Status WalWriter::Close() {
    if (file_ == nullptr) { return Status::OK(); }
    auto status = failed_ ? Status::IOError("WAL writer failed") : SyncFile(file_);
    const int closed = std::fclose(file_);
    file_ = nullptr;
    if (closed != 0 && status.ok()) { status = Status::IOError("WAL close failed"); }
    return status;
}

std::uint64_t WalWriter::FileSize() const { return size_; }

Status WalReader::Replay(const std::filesystem::path& path,
                         const std::function<void(const WalRecord&)>& visitor,
                         WalReplayResult* result, bool truncate_corrupted_tail) {
    WalReplayResult replay;
    if (result != nullptr) { *result = replay; }
    if (!visitor) { return Status::InvalidArgument("Empty WAL visitor"); }
    File file(OpenFile(path, false), &std::fclose);
    if (!file) {
        return errno == ENOENT ? Status::NotFound("WAL does not exist")
                               : Status::IOError("Cannot open WAL for replay");
    }
    std::error_code error;
    const std::uint64_t size = std::filesystem::file_size(path, error);
    if (error) { return Status::IOError("Cannot determine WAL size"); }
    while (replay.valid_bytes < size) {
        std::array<char, 13> header{};
        const auto remaining = size - replay.valid_bytes;
        if (remaining < header.size()) { replay.corrupted_tail_handled = true; break; }
        if (std::fread(header.data(), 1, header.size(), file.get()) != header.size()) {
            if (std::ferror(file.get()) != 0) { return Status::IOError("WAL header read failed"); }
            replay.corrupted_tail_handled = true;
            break;
        }
        const auto type = static_cast<unsigned char>(header[4]);
        const auto key_length = Get32(header.data() + 5);
        const auto value_length = Get32(header.data() + 9);
        const auto payload_size = static_cast<std::uint64_t>(key_length) + value_length;
        if ((type != 1 && type != 2) || (type == 2 && value_length != 0)
            || payload_size > remaining - header.size()
            || payload_size > std::numeric_limits<std::size_t>::max()) {
            replay.corrupted_tail_handled = true;
            break;
        }
        std::string payload(static_cast<std::size_t>(payload_size), '\0');
        if (std::fread(payload.data(), 1, payload.size(), file.get()) != payload.size()) {
            if (std::ferror(file.get()) != 0) { return Status::IOError("WAL payload read failed"); }
            replay.corrupted_tail_handled = true;
            break;
        }
        const auto crc = Crc32Extend(Crc32(header.data() + 4, 9), payload.data(), payload.size());
        if (crc != Get32(header.data())) { replay.corrupted_tail_handled = true; break; }
        WalRecord record;
        record.type = static_cast<RecordType>(type);
        record.key = payload.substr(0, key_length);
        record.value = payload.substr(key_length);
        visitor(record);
        ++replay.valid_records;
        replay.valid_bytes += header.size() + payload_size;
        if (result != nullptr) { *result = replay; }
    }
    if (result != nullptr) { *result = replay; }
    if (replay.corrupted_tail_handled && truncate_corrupted_tail) {
        if (std::fclose(file.release()) != 0) { return Status::IOError("WAL replay close failed"); }
        std::filesystem::resize_file(path, replay.valid_bytes, error);
        if (error) { return Status::IOError("Cannot truncate corrupted WAL tail"); }
    }
    return Status::OK();
}

}  // namespace minikv
