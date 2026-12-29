#pragma once

#include "Token.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace tokenizer_detail {

// 0 = ASCII separator (except '\''), 1 = ASCII [0-9A-Za-z], 2 = '\'', 3 = non-ASCII (>= 0x80).
inline constexpr std::uint8_t standard_ascii_class[256] = {
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 2, 0, 0, 0, 0, 0, 0, 0, 0,
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0, 0,
    0, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0,
    0, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0,
    3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3,
    3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3,
    3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3,
    3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3,
    3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3,
    3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3,
    3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3,
    3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3,
};

struct StandardStep {
    std::size_t next;
    std::size_t standalone_end;
    std::uint8_t action; // 0 = word, 1 = separator (flush), 2 = standalone, 3 = inner apostrophe
};

StandardStep classify_standard_non_ascii(std::string_view text, std::size_t at, bool inside_word);

}

template <typename Visit>
inline void each_standard_word(std::string_view text, Visit&& visit) {
    const std::size_t len = text.size();
    const char* data = text.data();
    std::size_t start = 0;
    std::size_t end = 0;
    std::size_t at = 0;
    while (at < len) {
        const std::uint8_t kind = tokenizer_detail::standard_ascii_class[static_cast<unsigned char>(data[at])];
        if (kind == 1) {
            if (end == start) {
                start = at;
            }
            at++;
            while (at < len && tokenizer_detail::standard_ascii_class[static_cast<unsigned char>(data[at])] == 1) {
                at++;
            }
            end = at;
            continue;
        }
        if (kind == 0) {
            if (end > start) {
                visit(start, end);
                start = end = 0;
            }
            at++;
            while (at < len && tokenizer_detail::standard_ascii_class[static_cast<unsigned char>(data[at])] == 0) {
                at++;
            }
            continue;
        }
        const tokenizer_detail::StandardStep step =
            tokenizer_detail::classify_standard_non_ascii(text, at, end > start);
        if (step.action == 0) {
            if (end == start) {
                start = at;
            }
            end = step.next;
        } else if (step.action == 2) {
            if (end > start) {
                visit(start, end);
                start = end = 0;
            }
            visit(at, step.standalone_end);
        } else if (step.action == 3) {
            end = step.next;
        } else {
            if (end > start) {
                visit(start, end);
                start = end = 0;
            }
        }
        at = step.next;
    }
    if (end > start) {
        visit(start, end);
    }
}

class Tokenizer {
public:
    virtual ~Tokenizer() = default;

    virtual std::vector<Token> tokenize_tokens(std::string_view text) const = 0;

    std::vector<std::string> tokenize(const std::string& text) const {
        return terms_of(tokenize_tokens(text));
    }
};

class StandardTokenizer : public Tokenizer {
public:
    std::vector<Token> tokenize_tokens(std::string_view text) const override;
};
