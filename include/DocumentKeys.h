#pragma once

#include "MemoryStats.h"
#include "TermDictionary.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

class ByteWriter;
class ByteReader;
class FileIds;

class DocumentKeys {
private:
    static constexpr std::uint32_t empty_slot = UINT32_MAX;
    static constexpr std::uint32_t tombstone = UINT32_MAX - 1;
    static constexpr std::size_t minimum_slots = 16;
    static constexpr std::size_t compact_min_dead = 65536;

    struct KeySpan {
        std::size_t offset = 0;
        std::size_t len = 0;
    };

    std::vector<char> key_bytes;
    std::vector<KeySpan> key_spans;
    std::size_t dead_bytes = 0;
    std::vector<std::uint32_t> table;
    std::size_t used = 0;
    std::size_t live = 0;

    static std::uint64_t hash_of(std::string_view key) { return hash_term(key); }

    std::string_view span_bytes(const KeySpan& span) const noexcept {
        return span.len == 0 ? std::string_view{} : std::string_view(key_bytes.data() + span.offset, span.len);
    }

    void rehash(std::size_t slots);
    void maybe_compact();
    void store_key(std::size_t at, std::string_view key);

public:
    std::optional<int> find(std::string_view key) const {
        if (table.empty()) {
            return std::nullopt;
        }
        const std::size_t mask = table.size() - 1;
        for (std::size_t i = static_cast<std::size_t>(hash_of(key)) & mask;; i = (i + 1) & mask) {
            const std::uint32_t id = table[i];
            if (id == empty_slot) {
                return std::nullopt;
            }
            if (id != tombstone && span_bytes(key_spans[id]) == key) {
                return static_cast<int>(id);
            }
        }
    }

    std::string_view key_of(int id) const noexcept {
        if (id < 0 || static_cast<std::size_t>(id) >= key_spans.size()) {
            return {};
        }
        return span_bytes(key_spans[static_cast<std::size_t>(id)]);
    }

    void reserve(std::size_t count);
    void bind(std::string_view key, int id);
    void unbind(int id);

    void memory_stats(MemoryStats& out) const;
    void write(ByteWriter& writer) const;
    static DocumentKeys read(ByteReader& reader, const FileIds& ids);
};
