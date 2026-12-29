#pragma once

#include "Token.h"

#include <cstddef>
#include <functional>
#include <limits>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

void fold_term(std::string& term);
void normalize_apostrophes(std::string& term);
void strip_english_possessive(std::string& term);

class TokenFilter {
public:
    enum class Kind { UnicodeFolding, NormalizeApostrophe, EnglishPossessive, StopWords, Custom };

    virtual ~TokenFilter() = default;

    virtual void filter(std::vector<Token>& tokens) const = 0;
    void apply(std::vector<std::string>& terms) const;
    virtual bool applies_to_partial_words() const { return true; }
    virtual std::string settings() const { return {}; }
    virtual Kind kind() const { return Kind::Custom; }
};

class UnicodeFoldingFilter : public TokenFilter {
public:
    void filter(std::vector<Token>& tokens) const override;
    Kind kind() const override { return Kind::UnicodeFolding; }
};

class NormalizeApostropheFilter : public TokenFilter {
public:
    void filter(std::vector<Token>& tokens) const override;
    Kind kind() const override { return Kind::NormalizeApostrophe; }
};

class EnglishPossessiveFilter : public TokenFilter {
public:
    void filter(std::vector<Token>& tokens) const override;
    Kind kind() const override { return Kind::EnglishPossessive; }
};

class StopWordFilter : public TokenFilter {
private:
    struct TransparentHash {
        using is_transparent = void;

        std::size_t operator()(std::string_view value) const noexcept {
            return std::hash<std::string_view>{}(value);
        }
    };

    std::unordered_set<std::string, TransparentHash, std::equal_to<>> stop_words;
    std::size_t min_len = std::numeric_limits<std::size_t>::max();
    std::size_t max_len = 0;

public:
    explicit StopWordFilter(const std::string& stop_words_path = "");

    void filter(std::vector<Token>& tokens) const override;
    bool applies_to_partial_words() const override { return false; }
    std::string settings() const override;
    Kind kind() const override { return Kind::StopWords; }

    bool empty() const { return stop_words.empty(); }

    bool contains(std::string_view word) const {
        const std::size_t len = word.size();
        return len >= min_len && len <= max_len && stop_words.contains(word);
    }
};
