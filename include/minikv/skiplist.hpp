#pragma once

#include <array>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace minikv {

// External synchronization is required when readers and writers share a list.
// Insertion preserves iterators; removal invalidates the removed node's iterator.
// Clear and destruction invalidate all iterators.
template <typename K, typename V>
class SkipList {
public:
    static constexpr std::size_t kMaxHeight = 12;

private:
    struct Node {
        K key;
        V value;
        std::array<Node*, kMaxHeight> next{};
        Node(const K& k, const V& v) : key(k), value(v) {}
    };

public:
    class Iterator {
    public:
        void SeekToFirst() { node_ = owner_->head_[0]; }
        void Seek(const K& target) { node_ = owner_->FindGreaterOrEqual(target); }
        bool Valid() const { return node_ != nullptr; }
        void Next() { if (node_ != nullptr) { node_ = node_->next[0]; } }
        const K& key() const { assert(Valid()); return node_->key; }
        const V& value() const { assert(Valid()); return node_->value; }

    private:
        friend class SkipList;
        explicit Iterator(const SkipList* owner) : owner_(owner) {}
        const SkipList* owner_;
        const Node* node_ = nullptr;
    };

    explicit SkipList(std::uint32_t seed = 0x9e3779b9u)
        : random_state_(seed == 0 ? 0x9e3779b9u : seed) {}
    ~SkipList() { Clear(); }
    SkipList(const SkipList&) = delete;
    SkipList& operator=(const SkipList&) = delete;
    SkipList(SkipList&&) = delete;
    SkipList& operator=(SkipList&&) = delete;

    void Put(const K& key, const V& value) {
        std::array<Node*, kMaxHeight> previous{};
        Node* existing = FindGreaterOrEqual(key, &previous);
        if (existing != nullptr && !(key < existing->key)) {
            existing->value = value;
            return;
        }
        auto node = std::make_unique<Node>(key, value);
        const std::size_t node_height = RandomHeight();
        for (std::size_t level = 0; level < node_height; ++level) {
            Node*& link = previous[level] == nullptr ? head_[level] : previous[level]->next[level];
            node->next[level] = link;
            link = node.get();
        }
        if (node_height > height_) { height_ = node_height; }
        node.release();
        ++size_;
    }

    std::optional<V> Get(const K& key) const {
        const Node* node = FindGreaterOrEqual(key);
        if (node == nullptr || key < node->key) { return std::nullopt; }
        return node->value;
    }

    bool Remove(const K& key) {
        std::array<Node*, kMaxHeight> previous{};
        Node* node = FindGreaterOrEqual(key, &previous);
        if (node == nullptr || key < node->key) { return false; }
        for (std::size_t level = 0; level < height_; ++level) {
            Node*& link = previous[level] == nullptr ? head_[level] : previous[level]->next[level];
            if (link == node) { link = node->next[level]; }
        }
        delete node;
        --size_;
        while (height_ > 1 && head_[height_ - 1] == nullptr) { --height_; }
        return true;
    }

    bool Contains(const K& key) const {
        const Node* node = FindGreaterOrEqual(key);
        return node != nullptr && !(key < node->key);
    }
    std::size_t Size() const { return size_; }
    bool Empty() const { return size_ == 0; }

    void Clear() {
        Node* node = head_[0];
        while (node != nullptr) {
            Node* next = node->next[0];
            delete node;
            node = next;
        }
        head_.fill(nullptr);
        height_ = 1;
        size_ = 0;
    }

    std::vector<std::pair<K, V>> RangeScan(const K& start_key, const K& end_key) const {
        std::vector<std::pair<K, V>> entries;
        if (end_key < start_key) { return entries; }
        const Node* node = FindGreaterOrEqual(start_key);
        while (node != nullptr && !(end_key < node->key)) {
            entries.emplace_back(node->key, node->value);
            node = node->next[0];
        }
        return entries;
    }

    Iterator NewIterator() const { return Iterator(this); }

private:
    Node* FindGreaterOrEqual(const K& key,
                             std::array<Node*, kMaxHeight>* previous = nullptr) const {
        Node* node = nullptr;
        for (std::size_t level = height_; level-- > 0;) {
            Node* next = node == nullptr ? head_[level] : node->next[level];
            while (next != nullptr && next->key < key) {
                node = next;
                next = node->next[level];
            }
            if (previous != nullptr) { (*previous)[level] = node; }
        }
        return node == nullptr ? head_[0] : node->next[0];
    }

    std::size_t RandomHeight() {
        std::size_t height = 1;
        while (height < kMaxHeight) {
            random_state_ ^= random_state_ << 13;
            random_state_ ^= random_state_ >> 17;
            random_state_ ^= random_state_ << 5;
            if ((random_state_ & 3u) != 0) { break; }
            ++height;
        }
        return height;
    }

    std::array<Node*, kMaxHeight> head_{};
    std::size_t height_ = 1;
    std::size_t size_ = 0;
    std::uint32_t random_state_;
};

struct MemValue {
    std::string value;
    bool is_tombstone = false;
};

enum class LookupResult : std::uint8_t { kNotFound = 0, kFound, kDeleted };

class MemTable {
public:
    using Iterator = SkipList<std::string, MemValue>::Iterator;

    void Put(std::string_view key, std::string_view value) {
        Write(key, MemValue{std::string(value), false});
    }
    void Delete(std::string_view key) { Write(key, MemValue{"", true}); }

    // Missing keys and tombstones leave value_out unchanged; nullptr is allowed.
    LookupResult Get(std::string_view key, std::string* value_out) const {
        const auto entry = entries_.Get(std::string(key));
        if (!entry) { return LookupResult::kNotFound; }
        if (entry->is_tombstone) { return LookupResult::kDeleted; }
        if (value_out != nullptr) { *value_out = entry->value; }
        return LookupResult::kFound;
    }

    // Counts live key/value bytes plus fixed node storage, excluding allocator overhead.
    std::size_t ApproximateMemoryUsage() const { return memory_usage_; }
    std::size_t EntryCount() const { return entries_.Size(); }
    bool Empty() const { return entries_.Empty(); }
    Iterator NewIterator() const { return entries_.NewIterator(); }

private:
    void Write(std::string_view key, const MemValue& value) {
        const std::string owned_key(key);
        const auto old = entries_.Get(owned_key);
        entries_.Put(owned_key, value);
        if (old) {
            memory_usage_ -= old->value.size();
        } else {
            memory_usage_ += owned_key.size() + sizeof(std::string) + sizeof(MemValue)
                             + SkipList<std::string, MemValue>::kMaxHeight * sizeof(void*);
        }
        memory_usage_ += value.value.size();
    }

    SkipList<std::string, MemValue> entries_;
    std::size_t memory_usage_ = 0;
};

}  // namespace minikv
