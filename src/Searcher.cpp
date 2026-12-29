#include "Searcher.h"
#include "Indexer.h"
#include "MatchPlanner.h"
#include "TermScorer.h"
#include "Utf8.h"
#include <algorithm>
#include <memory>
#include <utility>

namespace {

void merge_exact_and_fuzzy_into(ScoredDocs& merged, const ScoredDocs& exact, const ScoredDocs& fuzzy) {
    merged.clear();
    merged.reserve(exact.size() + fuzzy.size());
    const ScoredDoc* at = exact.data();
    const ScoredDoc* const exact_end = at + exact.size();
    for (const ScoredDoc& doc : fuzzy) {
        while (at != exact_end && at->doc_id < doc.doc_id) {
            merged.push_back(*at++);
        }
        merged.push_back(doc);
    }
    merged.insert(merged.end(), at, exact_end);
}

const std::vector<FuzzyIdHit>& cached_fuzzy_ids(const InvertedIndex& index, std::string_view word,
                                                std::size_t max_distance, FuzzyIdCache& id_cache,
                                                std::vector<RankedIdMatch>& ranked,
                                                std::vector<FuzzyIdHit>& hits) {
    const std::uint64_t state = index.state();
    if (const std::vector<FuzzyIdHit>* cached = id_cache.lookup(state, word, max_distance)) {
        return *cached;
    }
    ranked.clear();
    const ByIdCloseness order{index};
    index.for_each_fuzzy_id(word, max_distance, [&](TermId id, std::size_t distance, std::size_t df) {
        if (distance != 0 && df != 0) {
            offer_best(ranked, max_fuzzy_candidates, RankedIdMatch{id, distance, df}, order);
        }
    });
    rank_best(ranked, order);
    hits.clear();
    hits.reserve(ranked.size());
    for (const RankedIdMatch& item : ranked) {
        hits.push_back({item.id, item.distance});
    }
    return id_cache.store(state, word, max_distance, hits);
}

bool score_word_fields(const TermScorer& scorer, const InvertedIndex& index, std::string_view word,
                       Fuzziness fuzziness, FuzzyIdCache& id_cache, SearchScratch& scratch) {
    scorer.score_term_into(word, scratch.lists, scratch.exact, scratch.term_merge);
    if (fuzziness == Fuzziness::On) {
        const std::size_t max_distance = fuzzy_max_distance(utf8::count_code_points(word));
        if (max_distance > 0) {
            const std::vector<FuzzyIdHit>& candidates =
                cached_fuzzy_ids(index, word, max_distance, id_cache, scratch.fuzzy_ranked, scratch.fuzzy_hits);
            if (!candidates.empty()) {
                scorer.score_fuzzy_ids_into(candidates, scratch.exact, scratch.fuzzy_best, scratch.fuzzy_merge,
                                            scratch.term_sum, scratch.term_merge, scratch.lists);
                if (!scratch.fuzzy_best.empty()) {
                    merge_exact_and_fuzzy_into(scratch.word_buf, scratch.exact, scratch.fuzzy_best);
                    return true;
                }
            }
        }
    }
    return false;
}

bool collect_query_terms(const Analyzer& analyzer, std::string_view text, SearchScratch& scratch) {
    scratch.word_bytes.clear();
    scratch.word_spans.clear();
    scratch.prefix_bytes.clear();
    bool has_prefix = false;
    analyzer.each_query_term(text, scratch.term_buf, [&](std::string_view word, bool is_prefix) {
        if (is_prefix) {
            has_prefix = true;
            scratch.prefix_bytes.assign(word.data(), word.size());
        } else {
            const std::size_t start = scratch.word_bytes.size();
            scratch.word_bytes.append(word.data(), word.size());
            scratch.word_spans.push_back({start, scratch.word_bytes.size()});
        }
    });
    return has_prefix;
}

void search_scored_into_heap(const InvertedIndex& index, const Analyzer& analyzer, const SearchOptions& options,
                             std::string_view text, std::optional<std::string_view> field, std::size_t top_k,
                             FuzzyIdCache& id_cache, SearchScratch& scratch) {
    scratch.heap.clear();
    if (top_k == 0) {
        return;
    }

    scratch.has_prefix = collect_query_terms(analyzer, text, scratch);
    const std::size_t num_words = scratch.word_spans.size();
    const std::size_t total_ops = num_words + (scratch.has_prefix ? 1 : 0);
    if (total_ops == 0) {
        return;
    }

    const Scope scope{index, options.boosts, field};
    const TermScorer scorer(scope, options.scoring);
    bool has_union = false;
    scratch.union_a.clear();
    scratch.union_b.clear();
    scratch.heap.reserve(std::min<std::size_t>(top_k, 1024));

    const auto fold_current = [&](ScoredDocs& current, bool is_last) {
        if (is_last) {
            if (has_union) {
                unite_to_top_k(scratch.union_a, current, scratch.heap, top_k);
            } else {
                for (const ScoredDoc& doc : current) {
                    offer_top_k(scratch.heap, top_k, doc);
                }
            }
        } else if (!current.empty()) {
            if (!has_union) {
                scratch.union_a.swap(current);
                has_union = true;
            } else {
                unite_into_buf(scratch.union_b, scratch.union_a, current);
                scratch.union_a.swap(scratch.union_b);
            }
        }
    };

    for (std::size_t i = 0; i < num_words; i++) {
        const WordSpan span = scratch.word_spans[i];
        const std::string_view word(scratch.word_bytes.data() + span.start, span.end - span.start);
        const bool in_word_buf = score_word_fields(scorer, index, word, options.fuzziness, id_cache, scratch);
        fold_current(in_word_buf ? scratch.word_buf : scratch.exact, i + 1 == total_ops);
    }

    if (scratch.has_prefix) {
        scorer.score_prefix_ids_into(scratch.prefix_bytes, scratch.top_prefix, scratch.lists, scratch.runs,
                                     scratch.prefix_docs, scratch.tallies, scratch.tally_scratch, scratch.bounds,
                                     scratch.next_bounds);
        fold_current(scratch.prefix_docs, true);
    }

    rank_top_k(scratch.heap);
}

void collect_prefix_top(const InvertedIndex& index, std::string_view prefix, std::optional<std::string_view> field,
                        std::size_t limit, std::vector<TermIdPostings>& top_prefix) {
    top_prefix.clear();
    top_prefix.reserve(std::min<std::size_t>(limit, 64));
    const ByPopularity order{index};
    index.for_each_prefix_term(prefix, field, false, [&](TermId id, std::size_t df) {
        offer_best(top_prefix, limit, TermIdPostings{id, df}, order);
    });
    rank_best(top_prefix, order);
}

class WordQuery : public Query {
private:
    const TextPlan::Word& word;
    const std::optional<std::string>& field;

public:
    WordQuery(const TextPlan::Word& word, const std::optional<std::string>& field) : word(word), field(field) {}

    ScoredDocs execute(const QueryContext& context) const override {
        const Scope scope = context.scope(field);
        const TermScorer scorer(scope, context.scoring);
        ScoredDocs docs = scorer.score(word.term);
        if (!word.fuzzy.empty()) {
            const std::size_t exact_count = docs.size();
            const ScoredDocs fuzzy = scorer.score_fuzzy(word.fuzzy, docs);
            docs.insert(docs.end(), fuzzy.begin(), fuzzy.end());
            std::ranges::inplace_merge(docs, docs.begin() + static_cast<std::ptrdiff_t>(exact_count), {},
                                       &ScoredDoc::doc_id);
        }
        return docs;
    }

    void add_leaves(QueryLeaves& leaves) const override { leaves.terms.push_back({word.term, field}); }
};

class PrefixQuery : public Query {
private:
    const TextPlan::Prefix& prefix;
    const std::optional<std::string>& field;

public:
    PrefixQuery(const TextPlan::Prefix& prefix, const std::optional<std::string>& field)
        : prefix(prefix), field(field) {}

    ScoredDocs execute(const QueryContext& context) const override {
        const Scope scope = context.scope(field);
        return TermScorer(scope, context.scoring).score_prefix(prefix.term, prefix.completions);
    }

    void add_leaves(QueryLeaves& leaves) const override { leaves.terms.push_back({prefix.term, field}); }
};

std::unique_ptr<Query> compile(const TextPlan& plan) {
    std::vector<std::unique_ptr<Query>> leaves;
    for (const TextPlan::Word& word : plan.words()) {
        leaves.push_back(std::make_unique<WordQuery>(word, plan.field()));
    }
    if (plan.prefix()) {
        leaves.push_back(std::make_unique<PrefixQuery>(*plan.prefix(), plan.field()));
    }
    if (leaves.size() == 1) {
        return std::move(leaves.front());
    }

    auto any_of = std::make_unique<BooleanQuery>();
    for (std::unique_ptr<Query>& leaf : leaves) {
        any_of->add(Occur::Should, std::move(leaf));
    }
    return any_of;
}

}

Searcher::Searcher(const Indexer& indexer, SearchOptions options)
    : inverted_index(indexer.get_index()), analyzer(indexer.get_analyzer()), keys(&indexer.get_keys()),
      options(std::move(options)) {}

Searcher::Searcher(const InvertedIndex& index, const Analyzer& analyzer, SearchOptions options)
    : inverted_index(index), analyzer(analyzer), keys(nullptr), options(std::move(options)) {}

QueryContext Searcher::context() const { return {inverted_index, options.boosts, options.scoring}; }

std::vector<SearchHit> Searcher::finish(TopKCollector& collector) const {
    std::vector<SearchHit> results = collector.take();
    if (keys) {
        for (SearchHit& hit : results) {
            hit.key.assign(keys->key_of(hit.doc_id));
        }
    }
    return results;
}

void Searcher::search_direct(std::string_view query_string, std::optional<std::string_view> field, std::size_t top_k,
                             void* ctx, HitEmit emit) const {
    auto shard = reader_shards_of(inverted_index).acquire();
    search_scored_into_heap(inverted_index, analyzer, options, query_string, field, top_k, shard->id_cache,
                            shard->scratch);
    if (keys != nullptr) {
        for (const ScoredDoc& doc : shard->scratch.heap) {
            emit(ctx, doc.doc_id, doc.score, keys->key_of(doc.doc_id));
        }
    } else {
        for (const ScoredDoc& doc : shard->scratch.heap) {
            emit(ctx, doc.doc_id, doc.score, {});
        }
    }
}

void Searcher::suggest_direct(std::string_view query_string, std::optional<std::string_view> field, std::size_t limit,
                              void* ctx, TermEmit emit) const {
    if (limit == 0) {
        return;
    }
    auto shard = reader_shards_of(inverted_index).acquire();
    if (!analyzer.query_prefix_into(query_string, shard->scratch.term_buf)) {
        return;
    }
    collect_prefix_top(inverted_index, shard->scratch.term_buf, field, limit, shard->scratch.top_prefix);
    for (const TermIdPostings& found : shard->scratch.top_prefix) {
        emit(ctx, inverted_index.term_text(found.term), found.document_frequency);
    }
}

std::vector<Suggestion> Searcher::suggest(const std::string& query_string, std::size_t limit) const {
    return suggest_scoped(query_string, std::nullopt, limit);
}

std::vector<Suggestion> Searcher::suggest_in(std::string_view field, const std::string& query_string,
                                             std::size_t limit) const {
    return suggest_scoped(query_string, field, limit);
}

TextPlan Searcher::plan(const std::string& query_string, std::optional<std::string_view> field) const {
    return MatchPlanner::for_text(Scope{inverted_index, options.boosts, field}, analyzer, options.fuzziness,
                                  query_string);
}

std::vector<SearchHit> Searcher::search(const std::string& query_string, int top_k) const {
    const std::size_t limit = top_k > 0 ? static_cast<std::size_t>(top_k) : 0;
    auto shard = reader_shards_of(inverted_index).acquire();
    search_scored_into_heap(inverted_index, analyzer, options, query_string, std::nullopt, limit, shard->id_cache,
                            shard->scratch);
    std::vector<SearchHit> hits;
    hits.reserve(shard->scratch.heap.size());
    if (keys != nullptr) {
        for (const ScoredDoc& doc : shard->scratch.heap) {
            hits.push_back({doc.doc_id, doc.score, std::string(keys->key_of(doc.doc_id))});
        }
    } else {
        for (const ScoredDoc& doc : shard->scratch.heap) {
            hits.push_back({doc.doc_id, doc.score, {}});
        }
    }
    return hits;
}

std::vector<SearchHit> Searcher::search_in(std::string_view field, const std::string& query_string, int top_k) const {
    const std::size_t limit = top_k > 0 ? static_cast<std::size_t>(top_k) : 0;
    auto shard = reader_shards_of(inverted_index).acquire();
    search_scored_into_heap(inverted_index, analyzer, options, query_string, field, limit, shard->id_cache,
                            shard->scratch);
    std::vector<SearchHit> hits;
    hits.reserve(shard->scratch.heap.size());
    if (keys != nullptr) {
        for (const ScoredDoc& doc : shard->scratch.heap) {
            hits.push_back({doc.doc_id, doc.score, std::string(keys->key_of(doc.doc_id))});
        }
    } else {
        for (const ScoredDoc& doc : shard->scratch.heap) {
            hits.push_back({doc.doc_id, doc.score, {}});
        }
    }
    return hits;
}

std::vector<Suggestion> Searcher::suggest_scoped(const std::string& query_string,
                                                 std::optional<std::string_view> field, std::size_t limit) const {
    std::vector<Suggestion> suggestions;
    if (limit == 0) {
        return suggestions;
    }
    auto shard = reader_shards_of(inverted_index).acquire();
    if (!analyzer.query_prefix_into(query_string, shard->scratch.term_buf)) {
        return suggestions;
    }
    collect_prefix_top(inverted_index, shard->scratch.term_buf, field, limit, shard->scratch.top_prefix);
    suggestions.reserve(shard->scratch.top_prefix.size());
    for (const TermIdPostings& found : shard->scratch.top_prefix) {
        suggestions.push_back({std::string(inverted_index.term_text(found.term)), found.document_frequency});
    }
    return suggestions;
}

std::vector<SearchHit> Searcher::search(const TextPlan& plan, int top_k) const {
    return search(*compile(plan), top_k);
}

std::vector<SearchHit> Searcher::search(const Query& query, int top_k) const {
    const std::size_t limit = top_k > 0 ? static_cast<std::size_t>(top_k) : 0;
    std::vector<ScoredDoc> heap;
    heap.reserve(std::min<std::size_t>(limit, 1024));
    for (const ScoredDoc& doc : query.execute(context())) {
        offer_top_k(heap, limit, doc);
    }
    rank_top_k(heap);
    std::vector<SearchHit> hits;
    hits.reserve(heap.size());
    if (keys != nullptr) {
        for (const ScoredDoc& doc : heap) {
            hits.push_back({doc.doc_id, doc.score, std::string(keys->key_of(doc.doc_id))});
        }
    } else {
        for (const ScoredDoc& doc : heap) {
            hits.push_back({doc.doc_id, doc.score, {}});
        }
    }
    return hits;
}

std::vector<int> Searcher::matching_ids(const Query& query) const {
    std::vector<int> ids;
    for (const ScoredDoc& doc : query.execute(context())) {
        ids.push_back(doc.doc_id);
    }
    return ids;
}
