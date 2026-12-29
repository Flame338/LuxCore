#pragma once

#include "PostingStore.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

inline std::size_t list_gap_size(std::uint32_t gap) {
    if (gap < 0x80) {
        return 1;
    }
    if (gap < 0x4000) {
        return 2;
    }
    if (gap < 0x200000) {
        return 3;
    }
    if (gap < 0x10000000) {
        return 4;
    }
    return 5;
}

inline char* write_list_gap(char* out, std::uint32_t gap) {
    if (gap < 0x80) {
        *out++ = static_cast<char>(gap);
        return out;
    }
    while (gap >= 0x80) {
        *out++ = static_cast<char>(gap | 0x80);
        gap >>= 7;
    }
    *out++ = static_cast<char>(gap);
    return out;
}

inline void append_list_gap(std::string& out, std::uint32_t gap) {
    if (gap < 0x80) {
        out.push_back(static_cast<char>(gap));
        return;
    }
    char bytes[5];
    out.append(bytes, static_cast<std::size_t>(write_list_gap(bytes, gap) - bytes));
}

inline void append_list_gap(std::vector<char>& out, std::uint32_t gap) {
    if (gap < 0x80) {
        out.push_back(static_cast<char>(gap));
        return;
    }
    while (gap >= 0x80) {
        out.push_back(static_cast<char>(gap | 0x80));
        gap >>= 7;
    }
    out.push_back(static_cast<char>(gap));
}

inline void decode_list_gaps(std::string_view encoded, std::vector<ListId>& out) {
    out.clear();
    ListId id = 0;
    const std::size_t size = encoded.size();
    for (std::size_t at = 0; at < size;) {
        const std::uint8_t first = static_cast<std::uint8_t>(encoded[at++]);
        if (first < 0x80) {
            id += first;
            out.push_back(id);
            continue;
        }
        std::uint32_t gap = first & 0x7F;
        for (int shift = 7;; shift += 7) {
            const std::uint8_t byte = static_cast<std::uint8_t>(encoded[at++]);
            gap |= static_cast<std::uint32_t>(byte & 0x7F) << shift;
            if ((byte & 0x80) == 0) {
                break;
            }
        }
        id += gap;
        out.push_back(id);
    }
}
