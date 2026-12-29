#include "Analyzer.h"

#include "IdentifierTokenizer.h"

#include <string_view>

namespace {

constexpr std::uint64_t analysis_revision = 1;
constexpr std::string_view curly_apostrophe_bytes = "\xE2\x80\x99";

constexpr std::string_view probe_text =
    "The QUICK brown fox's den. John\xE2\x80\x99s caf\xC3\xA9, r\xC3\xA9sum\xC3\xA9 and na"
    "\xC3\xAFve Stra\xC3\x9F" "e e\xCC\x81te\xCC\x81 \xC3\x85ngstr\xC3\xB6m \xD0\xB4\xD0\xBB\xD1\x8F"
    " \xD0\xA2\xD0\x9E \xCE\xA4\xCE\x9F \xCF\x83\xCE\xBF\xCF\x86\xCE\xAF\xCE\xB1 \xE6\x9D\xB1\xE4\xBA\xAC\xE5\xA4\xA7\xE5\xAD\xA6"
    " \xE3\x81\x93\xE3\x82\x93\xE3\x81\xAB\xE3\x81\xA1\xE3\x81\xAF \xEC\x95\x88\xEB\x85\x95"
    " wi-fi don't it's rock'n'roll getUserById parse_http_request HTTPServer2 foo.bar v1.2.3 x86_64 C++ #tag @user 3.14 1,000 "
    "\xF0\x9F\x98\x80 \xC2\xBD \xE2\x85\xA0 \xEF\xBC\xA6\xEF\xBD\x95\xEF\xBD\x8C\xEF\xBD\x8C"
    " \xC4\xB0stanbul \xD8\xA7\xD9\x84\xD8\xB9\xD8\xB1\xD8\xA8\xD9\x8A\xD8\xA9";

constexpr std::uint64_t fnv_offset = 0xcbf29ce484222325;
constexpr std::uint64_t fnv_prime = 0x100000001b3;

void mix(std::uint64_t& hash, std::string_view bytes) {
    for (const char byte : bytes) {
        hash = (hash ^ static_cast<unsigned char>(byte)) * fnv_prime;
    }
}

void mix(std::uint64_t& hash, std::uint64_t number) {
    for (int shift = 0; shift < 64; shift += 8) {
        hash = (hash ^ ((number >> shift) & 0xFF)) * fnv_prime;
    }
}

bool is_trailing_apostrophe(std::string_view rest) {
    return (rest.size() == 1 && rest[0] == '\'') || rest == curly_apostrophe_bytes;
}

std::size_t count_fast_tokens(Analyzer::TokenizerKind kind, const IdentifierOptions& id_options,
                              std::string_view text) {
    std::size_t count = 0;
    if (kind == Analyzer::TokenizerKind::Standard) {
        each_standard_word(text, [&](std::size_t, std::size_t) { count++; });
    } else {
        each_identifier_word(text, id_options, [&](std::size_t, std::size_t, std::size_t) { count++; });
    }
    return count;
}

}

Analyzer::Analyzer(std::unique_ptr<Tokenizer> tokenizer) : tokenizer(std::move(tokenizer)) {
    if (dynamic_cast<const StandardTokenizer*>(this->tokenizer.get()) != nullptr) {
        tokenizer_kind = TokenizerKind::Standard;
    } else if (const auto* id = dynamic_cast<const IdentifierTokenizer*>(this->tokenizer.get())) {
        tokenizer_kind = TokenizerKind::Identifier;
        id_keep_original = id->get_options().keep_original;
        id_split_letters_digits = id->get_options().split_letters_digits;
    } else {
        tokenizer_kind = TokenizerKind::Custom;
    }
}

Analyzer& Analyzer::add_filter(std::unique_ptr<TokenFilter> filter) {
    const TokenFilter::Kind kind = filter->kind();
    if (kind == TokenFilter::Kind::Custom) {
        has_custom_filter = true;
        standard_filter_order = false;
    } else if (kind == TokenFilter::Kind::StopWords) {
        const auto* stop = static_cast<const StopWordFilter*>(filter.get());
        if (!stop->empty()) {
            if (active_stop_words != nullptr) {
                standard_filter_order = false;
            }
            active_stop_words = stop;
            active_filters.push_back({kind, stop});
        }
    } else {
        // Plain lowercase ASCII is unaffected by UnicodeFolding/NormalizeApostrophe/EnglishPossessive
        // as long as no StopWordFilter precedes a non-empty filter that could alter it.
        if (active_stop_words != nullptr) {
            standard_filter_order = false;
        }
        active_filters.push_back({kind, nullptr});
    }
    filters.push_back(std::move(filter));
    return *this;
}

bool Analyzer::keep_term(std::string_view word, bool partial, std::string& scratch) const {
    scratch.assign(word.data(), word.size());
    for (const ActiveFilter& filter : active_filters) {
        switch (filter.kind) {
            case TokenFilter::Kind::UnicodeFolding:
                fold_term(scratch);
                if (scratch.empty()) {
                    return false;
                }
                break;
            case TokenFilter::Kind::NormalizeApostrophe:
                normalize_apostrophes(scratch);
                break;
            case TokenFilter::Kind::EnglishPossessive:
                strip_english_possessive(scratch);
                break;
            case TokenFilter::Kind::StopWords:
                if (!partial && filter.stop_words->contains(scratch)) {
                    return false;
                }
                break;
            case TokenFilter::Kind::Custom:
                break;
        }
    }
    return true;
}

bool Analyzer::ends_inside_word(std::string_view text, std::size_t last_start, std::size_t last_end) const {
    const bool has_tail = last_end < text.size();
    if (has_tail && !is_trailing_apostrophe(text.substr(last_end))) {
        return false;
    }
    const unsigned char last_byte = static_cast<unsigned char>(text[last_end - 1]);
    if (tokenizer_kind == TokenizerKind::Standard) {
        if (last_byte < 0x80) {
            return true;
        }
    } else if (tokenizer_kind == TokenizerKind::Identifier) {
        if (last_byte < 0x80) {
            if (id_split_letters_digits && last_byte >= '0' && last_byte <= '9') {
                return has_tail;
            }
            if (last_byte >= 'a' && last_byte <= 'z') {
                return true;
            }
        }
    }
    const std::string_view tail = text.substr(last_start);
    std::string extended;
    extended.reserve(tail.size() + 1);
    extended.append(tail);
    extended.push_back('x');
    const IdentifierOptions opts{id_keep_original, id_split_letters_digits};
    return count_fast_tokens(tokenizer_kind, opts, extended) == count_fast_tokens(tokenizer_kind, opts, tail);
}

void Analyzer::each_term_slow(std::string_view text, std::string& scratch, void* context, TermVisit visit) const {
    if (!has_custom_filter && tokenizer_kind != TokenizerKind::Custom) {
        const auto emit = [&](std::size_t position, std::size_t start, std::size_t end) {
            const std::string_view word = text.substr(start, end - start);
            if (is_plain_lower_ascii(word) && standard_filter_order) {
                if (keep_plain_ascii(word, false)) {
                    visit(context, word, position, start, end);
                }
            } else if (keep_term(word, false, scratch)) {
                visit(context, scratch, position, start, end);
            }
        };
        if (tokenizer_kind == TokenizerKind::Standard) {
            std::size_t position = 0;
            each_standard_word(text, [&](std::size_t start, std::size_t end) {
                emit(position, start, end);
                position++;
            });
        } else {
            each_identifier_word(text, {id_keep_original, id_split_letters_digits}, emit);
        }
        return;
    }
    for (const Token& token : analyze_tokens(text)) {
        visit(context, token.term, token.position, token.start_offset, token.end_offset);
    }
}

void Analyzer::each_query_term_slow(std::string_view text, std::string& scratch, void* context,
                                    QueryTermVisit visit) const {
    if (!has_custom_filter && tokenizer_kind != TokenizerKind::Custom) {
        std::size_t pending_start = 0;
        std::size_t pending_end = 0;
        bool has_pending = false;
        const auto emit_pending = [&](std::size_t start, std::size_t end, bool partial) {
            const std::string_view word = text.substr(start, end - start);
            if (is_plain_lower_ascii(word) && standard_filter_order) {
                if (keep_plain_ascii(word, partial)) {
                    visit(context, word, partial);
                }
            } else if (keep_term(word, partial, scratch)) {
                visit(context, scratch, partial);
            }
        };
        const auto step = [&](std::size_t, std::size_t start, std::size_t end) {
            if (has_pending) {
                emit_pending(pending_start, pending_end, false);
            }
            pending_start = start;
            pending_end = end;
            has_pending = true;
        };
        if (tokenizer_kind == TokenizerKind::Standard) {
            std::size_t position = 0;
            each_standard_word(text, [&](std::size_t start, std::size_t end) {
                step(position, start, end);
                position++;
            });
        } else {
            each_identifier_word(text, {id_keep_original, id_split_letters_digits}, step);
        }
        if (has_pending) {
            emit_pending(pending_start, pending_end, ends_inside_word(text, pending_start, pending_end));
        }
        return;
    }
    const AnalyzedTokenQuery query = analyze_query_tokens(std::string(text));
    for (const Token& token : query.tokens) {
        visit(context, token.term, false);
    }
    if (query.prefix) {
        visit(context, query.prefix->term, true);
    }
}

bool Analyzer::query_prefix_into(std::string_view text, std::string& out) const {
    out.clear();
    if (!has_custom_filter && tokenizer_kind != TokenizerKind::Custom) {
        std::size_t last_start = 0;
        std::size_t last_end = 0;
        bool has_last = false;
        const auto step = [&](std::size_t, std::size_t start, std::size_t end) {
            last_start = start;
            last_end = end;
            has_last = true;
        };
        if (tokenizer_kind == TokenizerKind::Standard) {
            std::size_t position = 0;
            each_standard_word(text, [&](std::size_t start, std::size_t end) {
                step(position, start, end);
                position++;
            });
        } else {
            each_identifier_word(text, {id_keep_original, id_split_letters_digits}, step);
        }
        if (!has_last || !ends_inside_word(text, last_start, last_end)) {
            return false;
        }
        const std::string_view word = text.substr(last_start, last_end - last_start);
        if (is_plain_lower_ascii(word) && standard_filter_order) {
            if (!keep_plain_ascii(word, true)) {
                return false;
            }
            out.assign(word.data(), word.size());
            return true;
        }
        if (!keep_term(word, true, out)) {
            out.clear();
            return false;
        }
        return true;
    }
    const AnalyzedTokenQuery query = analyze_query_tokens(std::string(text));
    if (!query.prefix) {
        return false;
    }
    out = query.prefix->term;
    return true;
}

std::vector<std::string> Analyzer::analyze(const std::string& text) const {
    std::vector<std::string> terms;
    std::string scratch;
    each_term(text, scratch, [&](std::string_view term, std::size_t, std::size_t, std::size_t) {
        terms.emplace_back(term);
    });
    return terms;
}

AnalyzedQuery Analyzer::analyze_query(const std::string& text) const {
    AnalyzedQuery result;
    std::string scratch;
    each_query_term(text, scratch, [&](std::string_view word, bool is_prefix) {
        if (is_prefix) {
            result.prefix.emplace(word);
        } else {
            result.terms.emplace_back(word);
        }
    });
    return result;
}

std::vector<Token> Analyzer::analyze_tokens(std::string_view text) const {
    if (!has_custom_filter && tokenizer_kind != TokenizerKind::Custom) {
        std::vector<Token> tokens;
        tokens.reserve(text.size() / 6 + 4);
        std::string scratch;
        each_term(text, scratch, [&](std::string_view term, std::size_t position, std::size_t start, std::size_t end) {
            tokens.push_back({std::string(term), position, start, end});
        });
        return tokens;
    }
    std::vector<Token> tokens = tokenizer->tokenize_tokens(text);
    for (const auto& filter : filters) {
        filter->filter(tokens);
    }
    return tokens;
}

AnalyzedTokenQuery Analyzer::analyze_query_tokens(const std::string& text) const {
    if (!has_custom_filter && tokenizer_kind != TokenizerKind::Custom) {
        AnalyzedTokenQuery query;
        std::string scratch;
        std::size_t pending_pos = 0;
        std::size_t pending_start = 0;
        std::size_t pending_end = 0;
        bool has_pending = false;
        const auto emit_pending = [&](bool partial) {
            const std::string_view word = std::string_view(text).substr(pending_start, pending_end - pending_start);
            if (is_plain_lower_ascii(word) && standard_filter_order) {
                if (keep_plain_ascii(word, partial)) {
                    Token token{std::string(word), pending_pos, pending_start, pending_end};
                    if (partial) {
                        query.prefix = std::move(token);
                    } else {
                        query.tokens.push_back(std::move(token));
                    }
                }
            } else if (keep_term(word, partial, scratch)) {
                Token token{scratch, pending_pos, pending_start, pending_end};
                if (partial) {
                    query.prefix = std::move(token);
                } else {
                    query.tokens.push_back(std::move(token));
                }
            }
        };
        const auto step = [&](std::size_t pos, std::size_t start, std::size_t end) {
            if (has_pending) {
                emit_pending(false);
            }
            pending_pos = pos;
            pending_start = start;
            pending_end = end;
            has_pending = true;
        };
        if (tokenizer_kind == TokenizerKind::Standard) {
            std::size_t position = 0;
            each_standard_word(text, [&](std::size_t start, std::size_t end) {
                step(position, start, end);
                position++;
            });
        } else {
            each_identifier_word(text, {id_keep_original, id_split_letters_digits}, step);
        }
        if (has_pending) {
            emit_pending(ends_inside_word(text, pending_start, pending_end));
        }
        return query;
    }

    std::vector<Token> tokens = tokenizer->tokenize_tokens(text);
    const bool ends_inside = tokenizer->tokenize_tokens(text + 'x').size() == tokens.size();

    std::vector<Token> open_word;
    if (ends_inside && !tokens.empty()) {
        open_word.push_back(std::move(tokens.back()));
        tokens.pop_back();
    }

    for (const auto& filter : filters) {
        filter->filter(tokens);
        if (filter->applies_to_partial_words()) {
            filter->filter(open_word);
        }
    }

    AnalyzedTokenQuery query{std::move(tokens), std::nullopt};
    if (!open_word.empty()) {
        query.prefix = std::move(open_word.front());
    }
    return query;
}

std::uint64_t Analyzer::fingerprint() const {
    std::uint64_t hash = fnv_offset;
    mix(hash, analysis_revision);
    for (const Token& token : analyze_tokens(probe_text)) {
        mix(hash, static_cast<std::uint64_t>(token.position));
        mix(hash, static_cast<std::uint64_t>(token.term.size()));
        mix(hash, token.term);
    }
    mix(hash, static_cast<std::uint64_t>(filters.size()));
    for (const auto& filter : filters) {
        const std::string settings = filter->settings();
        mix(hash, static_cast<std::uint64_t>(settings.size()));
        mix(hash, settings);
    }
    return hash;
}

Analyzer make_standard_analyzer(const std::string& stop_words_path) {
    Analyzer analyzer(std::make_unique<StandardTokenizer>());
    analyzer.add_filter(std::make_unique<UnicodeFoldingFilter>());
    analyzer.add_filter(std::make_unique<NormalizeApostropheFilter>());
    analyzer.add_filter(std::make_unique<EnglishPossessiveFilter>());
    // Kept in filters so Analyzer::fingerprint() matches existing format v2 files;
    // empty StopWordFilter is skipped from active_filters for zero runtime cost.
    analyzer.add_filter(std::make_unique<StopWordFilter>(stop_words_path));
    return analyzer;
}
