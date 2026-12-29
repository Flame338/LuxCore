#include "IdentifierTokenizer.h"

#include "CodePointRanges.h"
#include "Utf8.h"

#include <cstddef>
#include <cstdint>

namespace {

enum class Kind : std::uint8_t { lower = 0, upper = 1, digit = 2, apostrophe = 3 };

struct KindRange {
    char32_t first;
    char32_t last;
    Kind even;
    Kind odd;
};

constexpr KindRange kind_ranges[] = {
    {0x00C0, 0x00D6, Kind::upper, Kind::upper},
    {0x00D8, 0x00DE, Kind::upper, Kind::upper},
    {0x00DF, 0x00F6, Kind::lower, Kind::lower},
    {0x00F8, 0x00FF, Kind::lower, Kind::lower},
    {0x0100, 0x0137, Kind::upper, Kind::lower},
    {0x0138, 0x0138, Kind::lower, Kind::lower},
    {0x0139, 0x0148, Kind::upper, Kind::lower},
    {0x0149, 0x0149, Kind::lower, Kind::lower},
    {0x014A, 0x0177, Kind::upper, Kind::lower},
    {0x0178, 0x0178, Kind::upper, Kind::upper},
    {0x0179, 0x017E, Kind::upper, Kind::lower},
    {0x017F, 0x017F, Kind::lower, Kind::lower},
    {0x0386, 0x0386, Kind::upper, Kind::upper},
    {0x0388, 0x038A, Kind::upper, Kind::upper},
    {0x038C, 0x038C, Kind::upper, Kind::upper},
    {0x038E, 0x038F, Kind::upper, Kind::upper},
    {0x0390, 0x0390, Kind::lower, Kind::lower},
    {0x0391, 0x03A1, Kind::upper, Kind::upper},
    {0x03A3, 0x03AB, Kind::upper, Kind::upper},
    {0x03AC, 0x03CE, Kind::lower, Kind::lower},
    {0x0400, 0x042F, Kind::upper, Kind::upper},
    {0x0430, 0x045F, Kind::lower, Kind::lower},
    {0x0460, 0x0481, Kind::upper, Kind::lower},
    {0x048A, 0x04BF, Kind::upper, Kind::lower},
    {0x04C0, 0x04C0, Kind::upper, Kind::upper},
    {0x04C1, 0x04CE, Kind::upper, Kind::lower},
    {0x04CF, 0x04CF, Kind::lower, Kind::lower},
    {0x04D0, 0x052F, Kind::upper, Kind::lower},
    {0x0531, 0x0556, Kind::upper, Kind::upper},
    {0x0561, 0x0586, Kind::lower, Kind::lower},
    {0x0660, 0x0669, Kind::digit, Kind::digit},
    {0x06F0, 0x06F9, Kind::digit, Kind::digit},
    {0x0966, 0x096F, Kind::digit, Kind::digit},
    {0x1E00, 0x1E95, Kind::upper, Kind::lower},
    {0x1E96, 0x1E9D, Kind::lower, Kind::lower},
    {0x1E9E, 0x1E9E, Kind::upper, Kind::upper},
    {0x1E9F, 0x1E9F, Kind::lower, Kind::lower},
    {0x1EA0, 0x1EFF, Kind::upper, Kind::lower},
    {0xFF10, 0xFF19, Kind::digit, Kind::digit},
    {0xFF21, 0xFF3A, Kind::upper, Kind::upper},
    {0xFF41, 0xFF5A, Kind::lower, Kind::lower},
};

static_assert(code_point_ranges::is_well_formed(kind_ranges));

constexpr std::uint8_t ascii_kind_lut[128] = {
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 3, 0, 0, 0, 0, 0, 0, 0, 0,
    2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 0, 0, 0, 0, 0, 0,
    0, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
};

constexpr char32_t curly_apostrophe = 0x2019;

inline Kind ascii_kind(unsigned char byte) {
    return static_cast<Kind>(ascii_kind_lut[byte]);
}

Kind kind_of(char32_t code_point) {
    if (code_point < 0x80) {
        return ascii_kind(static_cast<unsigned char>(code_point));
    }
    if (code_point == curly_apostrophe) {
        return Kind::apostrophe;
    }
    const KindRange* range = code_point_ranges::find(kind_ranges, code_point);
    if (range == nullptr) {
        return Kind::lower;
    }
    return (code_point - range->first) % 2 == 0 ? range->even : range->odd;
}

inline Kind next_kind_at(std::string_view word, std::size_t at) {
    const unsigned char lead = static_cast<unsigned char>(word[at]);
    return lead < 0x80 ? ascii_kind(lead) : kind_of(utf8::decode(word, at).code_point);
}

bool splits_between(Kind previous, Kind current, std::string_view word, std::size_t next,
                    const IdentifierOptions& options) {
    if (previous == Kind::apostrophe || current == Kind::apostrophe) {
        return false;
    }
    if (options.split_letters_digits && (previous == Kind::digit) != (current == Kind::digit)) {
        return true;
    }
    if (current != Kind::upper) {
        return false;
    }
    if (previous == Kind::lower) {
        return true;
    }
    const bool lower_follows = next < word.size() && next_kind_at(word, next) == Kind::lower;
    return lower_follows && (previous == Kind::upper || previous == Kind::digit);
}

}

namespace identifier_detail {

std::size_t next_identifier_split(std::string_view word, std::size_t start, const IdentifierOptions& options) {
    const unsigned char first_lead = static_cast<unsigned char>(word[start]);
    Kind previous;
    std::size_t at;
    if (first_lead < 0x80) {
        previous = ascii_kind(first_lead);
        at = start + 1;
    } else {
        const utf8::Decoded first = utf8::decode(word, start);
        previous = kind_of(first.code_point);
        at = start + first.length;
    }
    while (at < word.size()) {
        const unsigned char lead = static_cast<unsigned char>(word[at]);
        if (lead < 0x80) {
            const Kind kind = ascii_kind(lead);
            if (splits_between(previous, kind, word, at + 1, options)) {
                break;
            }
            previous = kind;
            at++;
        } else {
            const utf8::Decoded current = utf8::decode(word, at);
            const Kind kind = kind_of(current.code_point);
            if (splits_between(previous, kind, word, at + current.length, options)) {
                break;
            }
            previous = kind;
            at += current.length;
        }
    }
    return at;
}

}

IdentifierTokenizer::IdentifierTokenizer(IdentifierOptions options) : options(options) {}

std::vector<Token> IdentifierTokenizer::tokenize_tokens(std::string_view text) const {
    std::vector<Token> tokens;
    each_identifier_word(text, options, [&](std::size_t position, std::size_t start, std::size_t end) {
        tokens.push_back({std::string(text.substr(start, end - start)), position, start, end});
    });
    return tokens;
}

Analyzer make_identifier_analyzer(IdentifierOptions options) {
    Analyzer analyzer(std::make_unique<IdentifierTokenizer>(options));
    analyzer.add_filter(std::make_unique<UnicodeFoldingFilter>());
    return analyzer;
}
