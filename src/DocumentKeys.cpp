#include "DocumentKeys.h"

#include "ByteIO.h"
#include "DocumentStore.h"

#include <algorithm>
#include <bit>
#include <cstdint>
#include <string_view>

void DocumentKeys::rehash(std::size_t slots) {
    std::vector<std::uint32_t> grown(slots, empty_slot);
    const std::size_t mask = slots - 1;
    for (const std::uint32_t id : table) {
        if (id == empty_slot || id == tombstone) {
            continue;
        }
        std::size_t i = static_cast<std::size_t>(hash_of(span_bytes(key_spans[id]))) & mask;
        while (grown[i] != empty_slot) {
            i = (i + 1) & mask;
        }
        grown[i] = id;
    }
    table = std::move(grown);
    used = live;
}

void DocumentKeys::maybe_compact() {
    if (dead_bytes < compact_min_dead || dead_bytes * 2 < key_bytes.size()) {
        return;
    }
    std::vector<char> packed;
    packed.reserve(key_bytes.size() - dead_bytes);
    for (KeySpan& span : key_spans) {
        if (span.len == 0) {
            continue;
        }
        const std::size_t offset = packed.size();
        packed.insert(packed.end(), key_bytes.data() + span.offset, key_bytes.data() + span.offset + span.len);
        span.offset = offset;
    }
    key_bytes.swap(packed);
    dead_bytes = 0;
}

void DocumentKeys::store_key(std::size_t at, std::string_view key) {
    const KeySpan previous = key_spans[at];
    if (previous.len > 0) {
        dead_bytes += previous.len;
    }
    if (key.empty()) {
        key_spans[at] = KeySpan{};
        maybe_compact();
        return;
    }
    const std::size_t offset = key_bytes.size();
    key_bytes.insert(key_bytes.end(), key.data(), key.data() + key.size());
    key_spans[at] = KeySpan{offset, key.size()};
    maybe_compact();
}

void DocumentKeys::reserve(std::size_t count) {
    const std::size_t wanted = std::max(minimum_slots, std::bit_ceil(count * 4 + 4));
    if (wanted > table.size()) {
        rehash(wanted);
    }
    if (count > key_spans.capacity()) {
        key_spans.reserve(count);
    }
}

void DocumentKeys::bind(std::string_view key, int id) {
    const std::size_t at = static_cast<std::size_t>(id);
    if (at >= key_spans.size()) {
        key_spans.resize(at + 1);
    }
    if ((used + 1) * 2 > table.size()) {
        rehash(std::max(minimum_slots, std::bit_ceil((live + 1) * 4)));
    }

    const std::size_t mask = table.size() - 1;
    std::size_t free_slot = table.size();
    std::size_t i = static_cast<std::size_t>(hash_of(key)) & mask;
    for (; table[i] != empty_slot; i = (i + 1) & mask) {
        const std::uint32_t bound = table[i];
        if (bound == tombstone) {
            free_slot = std::min(free_slot, i);
        } else if (span_bytes(key_spans[bound]) == key) {
            if (bound == static_cast<std::uint32_t>(id)) {
                return;
            }
            table[i] = static_cast<std::uint32_t>(id);
            store_key(at, key);
            return;
        }
    }

    if (free_slot == table.size()) {
        free_slot = i;
        used++;
    }
    table[free_slot] = static_cast<std::uint32_t>(id);
    live++;
    store_key(at, key);
}

void DocumentKeys::unbind(int id) {
    if (id < 0) {
        return;
    }
    const std::size_t at = static_cast<std::size_t>(id);
    if (at >= key_spans.size() || key_spans[at].len == 0) {
        return;
    }
    const KeySpan span = key_spans[at];
    if (!table.empty()) {
        const std::size_t mask = table.size() - 1;
        for (std::size_t i = static_cast<std::size_t>(hash_of(span_bytes(span))) & mask; table[i] != empty_slot;
             i = (i + 1) & mask) {
            if (table[i] == static_cast<std::uint32_t>(id)) {
                table[i] = tombstone;
                live--;
                break;
            }
        }
    }
    dead_bytes += span.len;
    key_spans[at] = KeySpan{};
    maybe_compact();
}

void DocumentKeys::write(ByteWriter& writer) const {
    std::size_t bound = 0;
    for (const KeySpan& span : key_spans) {
        bound += span.len > 0 ? 1 : 0;
    }
    writer.varint(bound);
    std::size_t previous = 0;
    for (std::size_t id = 0; id < key_spans.size(); id++) {
        if (key_spans[id].len == 0) {
            continue;
        }
        writer.varint(id - previous);
        previous = id;
        writer.string(span_bytes(key_spans[id]));
    }
}

DocumentKeys DocumentKeys::read(ByteReader& reader, const FileIds& ids) {
    DocumentKeys result;
    const std::size_t count = reader.count("key count", 2);
    result.reserve(count);
    AscendingIds file_ids(ids.limit(), "key ids are not ascending", "key is bound to a missing document");
    for (std::size_t i = 0; i < count; i++) {
        const std::uint32_t id = ids[file_ids.next(reader)];
        if (id == FileIds::missing) {
            fail_format("key is bound to a missing document");
        }
        const std::string_view key = reader.string("key length");
        if (key.empty()) {
            fail_format("empty key");
        }
        if (result.find(key)) {
            fail_format("duplicate key");
        }
        result.bind(key, static_cast<int>(id));
    }
    return result;
}

void DocumentKeys::memory_stats(MemoryStats& out) const {
    MemoryRow key_row{"keys.strings"};
    key_row.items = live;
    key_row.vector(key_spans);
    key_row.allocation(key_bytes.capacity(), key_bytes.size() - dead_bytes);
    out.push_back(key_row);

    MemoryRow table_row{"keys.table"};
    table_row.items = table.size();
    table_row.vector(table);
    out.push_back(table_row);
}
