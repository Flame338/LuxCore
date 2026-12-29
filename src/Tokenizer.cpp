#include "Tokenizer.h"

#include "CodePointRanges.h"
#include "Utf8.h"

namespace {

enum class CharClass { word, separator, standalone };

struct ClassRange {
    char32_t first;
    char32_t last;
    CharClass kind;
};

constexpr char32_t curly_apostrophe = 0x2019;

constexpr ClassRange class_ranges[] = {
    {0x0080, 0x00A9, CharClass::separator},
    {0x00AB, 0x00B4, CharClass::separator},
    {0x00B6, 0x00B9, CharClass::separator},
    {0x00BB, 0x00BF, CharClass::separator},
    {0x00D7, 0x00D7, CharClass::separator},
    {0x00F7, 0x00F7, CharClass::separator},
    {0x2000, 0x2BFF, CharClass::separator},
    {0x3000, 0x303F, CharClass::separator},
    {0x3040, 0x309F, CharClass::standalone},
    {0x3400, 0x4DBF, CharClass::standalone},
    {0x4E00, 0x9FFF, CharClass::standalone},
    {0xE000, 0xF8FF, CharClass::separator},
    {0xF900, 0xFAFF, CharClass::standalone},
    {0xFE30, 0xFE6F, CharClass::separator},
    {0xFEFF, 0xFEFF, CharClass::separator},
    {0xFF01, 0xFF0F, CharClass::separator},
    {0xFF1A, 0xFF20, CharClass::separator},
    {0xFF3B, 0xFF40, CharClass::separator},
    {0xFF5B, 0xFF65, CharClass::separator},
    {0xFFFD, 0xFFFD, CharClass::separator},
    {0x1F000, 0x1FAFF, CharClass::separator},
    {0x20000, 0x2A6DF, CharClass::standalone},
};

static_assert(code_point_ranges::is_well_formed(class_ranges));

CharClass classify(char32_t code_point) {
    if (code_point < 0x80) {
        const bool alnum = (code_point >= U'0' && code_point <= U'9') || (code_point >= U'a' && code_point <= U'z') ||
                           (code_point >= U'A' && code_point <= U'Z');
        return alnum ? CharClass::word : CharClass::separator;
    }
    const ClassRange* range = code_point_ranges::find(class_ranges, code_point);
    return range ? range->kind : CharClass::word;
}

bool is_inner_apostrophe(std::string_view text, utf8::Decoded current, std::size_t next, bool inside_word) {
    const bool is_apostrophe = current.code_point == U'\'' || current.code_point == curly_apostrophe;
    return is_apostrophe && inside_word && next < text.size() &&
           classify(utf8::decode(text, next).code_point) == CharClass::word;
}

}

namespace tokenizer_detail {

StandardStep classify_standard_non_ascii(std::string_view text, std::size_t at, bool inside_word) {
    const utf8::Decoded current = utf8::decode(text, at);
    const std::size_t next = at + current.length;
    switch (classify(current.code_point)) {
        case CharClass::word:
            return {next, 0, 0};
        case CharClass::standalone:
            return {next, next, 2};
        case CharClass::separator:
            if (is_inner_apostrophe(text, current, next, inside_word)) {
                return {next, 0, 3};
            }
            return {next, 0, 1};
    }
    return {next, 0, 1};
}

}

std::vector<Token> StandardTokenizer::tokenize_tokens(std::string_view text) const {
    std::vector<Token> tokens;
    tokens.reserve(text.size() / 6 + 4);
    each_standard_word(text, [&](std::size_t start, std::size_t end) {
        tokens.push_back({std::string(text.substr(start, end - start)), tokens.size(), start, end});
    });
    return tokens;
}
