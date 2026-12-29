#pragma once

#include "TokenFilter.h"
#include "Tokenizer.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

struct AnalyzedQuery {
    std::vector<std::string> terms;
    std::optional<std::string> prefix;
};

struct AnalyzedTokenQuery {
    std::vector<Token> tokens;
    std::optional<Token> prefix;
};

class Analyzer {
public:
    enum class TokenizerKind : std::uint8_t { Standard, Identifier, Custom };

private:
    struct ActiveFilter {
        TokenFilter::Kind kind;
        const StopWordFilter* stop_words = nullptr;
    };

    std::unique_ptr<Tokenizer> tokenizer;
    std::vector<std::unique_ptr<TokenFilter>> filters;
    std::vector<ActiveFilter> active_filters;
    const StopWordFilter* active_stop_words = nullptr;
    TokenizerKind tokenizer_kind = TokenizerKind::Custom;
    bool id_keep_original = false;
    bool id_split_letters_digits = false;
    bool has_custom_filter = false;
    bool standard_filter_order = true;

    static bool is_plain_lower_ascii(std::string_view word) noexcept {
        for (char ch : word) {
            const unsigned char byte = static_cast<unsigned char>(ch);
            if (byte >= 0x80 || (byte >= 'A' && byte <= 'Z') || byte == '\'') {
                return false;
            }
        }
        return true;
    }

    bool keep_plain_ascii(std::string_view word, bool partial) const noexcept {
        if (word.empty() && !active_filters.empty() && active_filters.front().kind == TokenFilter::Kind::UnicodeFolding) {
            return false;
        }
        if (!partial && active_stop_words != nullptr && active_stop_words->contains(word)) {
            return false;
        }
        return true;
    }

    bool keep_term(std::string_view word, bool partial, std::string& scratch) const;
    bool ends_inside_word(std::string_view text, std::size_t last_start, std::size_t last_end) const;

    using TermVisit = void (*)(void*, std::string_view, std::size_t, std::size_t, std::size_t);
    using QueryTermVisit = void (*)(void*, std::string_view, bool);
    void each_term_slow(std::string_view text, std::string& scratch, void* context, TermVisit visit) const;
    void each_query_term_slow(std::string_view text, std::string& scratch, void* context, QueryTermVisit visit) const;

    template <typename Visit>
    void emit_analyzed_word(std::string_view word, std::size_t position, std::size_t start, std::size_t end,
                            std::string& scratch, Visit&& visit) const {
        if (is_plain_lower_ascii(word)) {
            if (keep_plain_ascii(word, false)) {
                visit(word, position, start, end);
            }
        } else if (keep_term(word, false, scratch)) {
            visit(std::string_view(scratch), position, start, end);
        }
    }

    template <typename Visit>
    void emit_query_word(std::string_view word, bool partial, std::string& scratch, Visit&& visit) const {
        if (is_plain_lower_ascii(word)) {
            if (keep_plain_ascii(word, partial)) {
                visit(word, partial);
            }
        } else if (keep_term(word, partial, scratch)) {
            visit(std::string_view(scratch), partial);
        }
    }

public:
    explicit Analyzer(std::unique_ptr<Tokenizer> tokenizer);

    Analyzer& add_filter(std::unique_ptr<TokenFilter> filter);

    template <typename Visit>
    void each_term(std::string_view text, std::string& scratch, Visit&& visit) const {
        if (tokenizer_kind == TokenizerKind::Standard && standard_filter_order && !has_custom_filter) {
            std::size_t position = 0;
            each_standard_word(text, [&](std::size_t start, std::size_t end) {
                emit_analyzed_word(text.substr(start, end - start), position, start, end, scratch, visit);
                position++;
            });
            return;
        }
        each_term_slow(
            text, scratch, &visit,
            [](void* context, std::string_view term, std::size_t position, std::size_t start, std::size_t end) {
                (*static_cast<std::remove_reference_t<Visit>*>(context))(term, position, start, end);
            });
    }

    template <typename Visit>
    void each_query_term(std::string_view text, std::string& scratch, Visit&& visit) const {
        if (tokenizer_kind == TokenizerKind::Standard && standard_filter_order && !has_custom_filter) {
            std::size_t pending_start = 0;
            std::size_t pending_end = 0;
            bool has_pending = false;
            each_standard_word(text, [&](std::size_t start, std::size_t end) {
                if (has_pending) {
                    emit_query_word(text.substr(pending_start, pending_end - pending_start), false, scratch, visit);
                }
                pending_start = start;
                pending_end = end;
                has_pending = true;
            });
            if (has_pending) {
                const bool partial = ends_inside_word(text, pending_start, pending_end);
                emit_query_word(text.substr(pending_start, pending_end - pending_start), partial, scratch, visit);
            }
            return;
        }
        each_query_term_slow(
            text, scratch, &visit,
            [](void* context, std::string_view term, bool is_prefix) {
                (*static_cast<std::remove_reference_t<Visit>*>(context))(term, is_prefix);
            });
    }

    bool query_prefix_into(std::string_view text, std::string& out) const;

    std::vector<std::string> analyze(const std::string& text) const;
    AnalyzedQuery analyze_query(const std::string& text) const;
    std::vector<Token> analyze_tokens(std::string_view text) const;
    AnalyzedTokenQuery analyze_query_tokens(const std::string& text) const;
    std::uint64_t fingerprint() const;
};

Analyzer make_standard_analyzer(const std::string& stop_words_path = "");
