#pragma once

#include "Analyzer.h"
#include "Tokenizer.h"

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

struct IdentifierOptions {
    bool keep_original = false;
    bool split_letters_digits = false;
};

namespace identifier_detail {

std::size_t next_identifier_split(std::string_view word, std::size_t start, const IdentifierOptions& options);

}

template <typename Visit>
inline void each_identifier_word(std::string_view text, const IdentifierOptions& options, Visit&& visit) {
    std::size_t position = 0;
    each_standard_word(text, [&](std::size_t start, std::size_t end) {
        const std::string_view word = text.substr(start, end - start);
        std::size_t split = identifier_detail::next_identifier_split(word, 0, options);
        if (split < word.size() && options.keep_original) {
            visit(position, start, end);
        }
        std::size_t from = 0;
        for (;;) {
            visit(position, start + from, start + split);
            position++;
            if (split >= word.size()) {
                break;
            }
            from = split;
            split = identifier_detail::next_identifier_split(word, from, options);
        }
    });
}

class IdentifierTokenizer : public Tokenizer {
private:
    IdentifierOptions options;

public:
    explicit IdentifierTokenizer(IdentifierOptions options = {});

    const IdentifierOptions& get_options() const { return options; }
    std::vector<Token> tokenize_tokens(std::string_view text) const override;
};

Analyzer make_identifier_analyzer(IdentifierOptions options = {});
