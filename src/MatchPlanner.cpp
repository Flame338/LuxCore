#include "MatchPlanner.h"

#include "Utf8.h"

#include <algorithm>
#include <array>
#include <utility>

namespace {

std::vector<std::string> kept_completions(const Scope& scope, const std::string& prefix) {
    const std::size_t limit = max_completions(utf8::count_code_points(prefix));
    if (limit == 0) {
        return {};
    }

    std::vector<TermIdPostings> best;
    best.reserve(limit);
    const ByPopularity order{scope.index};
    scope.index.for_each_prefix_term(prefix, scope.field, true, [&](TermId id, std::size_t df) {
        offer_best(best, limit, TermIdPostings{id, df}, order);
    });
    rank_best(best, order);

    std::vector<std::string> kept;
    kept.reserve(best.size());
    for (const TermIdPostings& completion : best) {
        kept.emplace_back(scope.index.term_text(completion.term));
    }
    return kept;
}

struct CachedCandidates {
    std::uint64_t state = 0;
    std::size_t max_distance = 0;
    std::string term;
    std::vector<FuzzyMatch> matches;
};

constexpr std::size_t candidate_cache_slots = 16;

std::vector<FuzzyMatch> rank_fuzzy_candidates(const InvertedIndex& index, const std::string& term,
                                              std::size_t max_distance);

std::vector<FuzzyMatch> fuzzy_candidates(const InvertedIndex& index, const std::string& term) {
    const std::size_t max_distance = fuzzy_max_distance(utf8::count_code_points(term));
    if (max_distance == 0) {
        return {};
    }

    thread_local std::array<CachedCandidates, candidate_cache_slots> cache;
    thread_local std::size_t next_slot = 0;
    const std::uint64_t state = index.state();
    for (const CachedCandidates& entry : cache) {
        if (entry.state == state && entry.max_distance == max_distance && entry.term == term) {
            return entry.matches;
        }
    }

    std::vector<FuzzyMatch> matches = rank_fuzzy_candidates(index, term, max_distance);
    cache[next_slot] = {state, max_distance, term, matches};
    next_slot = (next_slot + 1) % candidate_cache_slots;
    return matches;
}

std::vector<FuzzyMatch> rank_fuzzy_candidates(const InvertedIndex& index, const std::string& term,
                                              std::size_t max_distance) {
    std::vector<RankedIdMatch> best;
    best.reserve(max_fuzzy_candidates);
    const ByIdCloseness order{index};
    index.for_each_fuzzy_id(term, max_distance, [&](TermId id, std::size_t distance, std::size_t df) {
        if (distance > 0) {
            offer_best(best, max_fuzzy_candidates, RankedIdMatch{id, distance, df}, order);
        }
    });
    rank_best(best, order);

    std::vector<FuzzyMatch> matches;
    matches.reserve(best.size());
    for (const RankedIdMatch& ranked : best) {
        matches.push_back({std::string(index.term_text(ranked.id)), ranked.distance});
    }
    return matches;
}

bool same_phrase(const std::vector<PhraseTerm>& a, const std::vector<PhraseTerm>& b) {
    return std::ranges::equal(a, b, [](const PhraseTerm& left, const PhraseTerm& right) {
        return left.term == right.term && left.position == right.position;
    });
}

bool in_scope(const std::optional<std::string>& leaf_field, const std::optional<std::string_view>& field) {
    return !field || !leaf_field || *leaf_field == *field;
}

struct NearestSource {
    std::size_t distance;
    std::size_t unit;
};

}

bool more_common(const TermPostings& a, const TermPostings& b) {
    if (a.document_frequency != b.document_frequency) {
        return a.document_frequency > b.document_frequency;
    }
    return a.term < b.term;
}

MatchPlan::MatchPlan(const Analyzer& analyzer) : plan_analyzer(&analyzer) {}

const Analyzer& MatchPlan::analyzer() const {
    return *plan_analyzer;
}

std::optional<std::size_t> MatchPlan::unit_of(const std::string& term) const {
    const auto found = unit_by_term.find(term);
    if (found == unit_by_term.end()) {
        return std::nullopt;
    }
    return found->second;
}

const std::vector<PlanPhrase>& MatchPlan::phrases() const {
    return phrase_list;
}

TextPlan::TextPlan(const Analyzer& analyzer, std::optional<std::string> field, std::vector<Word> words,
                   std::optional<Prefix> prefix)
    : MatchPlan(analyzer), word_list(std::move(words)), open_prefix(std::move(prefix)),
      scope_field(std::move(field)) {
    std::size_t units = 0;
    for (const Word& word : word_list) {
        if (unit_by_term.try_emplace(word.term, units).second) {
            units++;
        }
    }

    if (open_prefix) {
        const auto [slot, inserted] = unit_by_term.try_emplace(open_prefix->term, units);
        const std::size_t prefix_unit = slot->second;
        if (inserted) {
            units++;
        }
        for (const std::string& completion : open_prefix->completions) {
            unit_by_term.try_emplace(completion, prefix_unit);
        }
    }

    std::unordered_map<std::string, NearestSource> nearest;
    for (const Word& word : word_list) {
        const std::size_t unit = unit_by_term.at(word.term);
        for (const FuzzyMatch& match : word.fuzzy) {
            const auto [slot, inserted] = nearest.try_emplace(match.term, NearestSource{match.distance, unit});
            if (!inserted && match.distance < slot->second.distance) {
                slot->second = {match.distance, unit};
            }
        }
    }
    for (const auto& [term, source] : nearest) {
        unit_by_term.try_emplace(term, source.unit);
    }
}

const std::vector<TextPlan::Word>& TextPlan::words() const {
    return word_list;
}

const std::optional<TextPlan::Prefix>& TextPlan::prefix() const {
    return open_prefix;
}

const std::optional<std::string>& TextPlan::field() const {
    return scope_field;
}

TextPlan MatchPlanner::for_text(const Scope& scope, const Analyzer& analyzer, Fuzziness fuzziness,
                                const std::string& query_string) {
    AnalyzedQuery query = analyzer.analyze_query(query_string);

    std::vector<TextPlan::Word> words;
    words.reserve(query.terms.size());
    for (std::string& term : query.terms) {
        std::vector<FuzzyMatch> fuzzy;
        if (fuzziness == Fuzziness::On) {
            fuzzy = fuzzy_candidates(scope.index, term);
        }
        words.push_back({std::move(term), std::move(fuzzy)});
    }

    std::optional<TextPlan::Prefix> prefix;
    if (query.prefix) {
        std::vector<std::string> completions = kept_completions(scope, *query.prefix);
        prefix = TextPlan::Prefix{std::move(*query.prefix), std::move(completions)};
    }

    std::optional<std::string> field;
    if (scope.field) {
        field = std::string(*scope.field);
    }
    return TextPlan(analyzer, std::move(field), std::move(words), std::move(prefix));
}

MatchPlan MatchPlanner::for_query(const Analyzer& analyzer, const Query& query,
                                  std::optional<std::string_view> field) {
    QueryLeaves leaves;
    query.add_leaves(leaves);

    MatchPlan plan(analyzer);
    std::size_t units = 0;
    for (const LeafTerm& leaf : leaves.terms) {
        if (in_scope(leaf.field, field) && plan.unit_by_term.try_emplace(leaf.term, units).second) {
            units++;
        }
    }
    for (const LeafPhrase& leaf : leaves.phrases) {
        const bool known = std::ranges::any_of(
            plan.phrase_list, [&leaf](const PlanPhrase& phrase) { return same_phrase(phrase.terms, leaf.terms); });
        if (in_scope(leaf.field, field) && !leaf.terms.empty() && !known) {
            plan.phrase_list.push_back({leaf.terms, units++});
        }
    }
    return plan;
}

MatchPlan make_match_plan(const Analyzer& analyzer, const Query& query, std::optional<std::string_view> field) {
    return MatchPlanner::for_query(analyzer, query, field);
}
