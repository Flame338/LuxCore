#include "TermScorer.h"

#include "EditDistance.h"
#include "Utf8.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <span>

namespace {

constexpr double completion_weight = 0.5;
constexpr std::size_t window_postings = 4096;
constexpr std::size_t skew_ratio = 8;

struct ByScore {
    bool operator()(const ScoredDoc& a, const ScoredDoc& b) const noexcept {
        if (a.score != b.score) {
            return a.score > b.score;
        }
        return a.doc_id < b.doc_id;
    }
};

PrefixTally* merge_runs(const PrefixTally* a, const PrefixTally* a_end, const PrefixTally* b, const PrefixTally* b_end,
                        PrefixTally* out) {
    while (a != a_end && b != b_end) {
        if (a->doc_id < b->doc_id) {
            *out++ = *a++;
        } else if (b->doc_id < a->doc_id) {
            *out++ = *b++;
        } else {
            *out++ = {a->doc_id, a->exact_tf + b->exact_tf, a->completion_tf + b->completion_tf};
            ++a;
            ++b;
        }
    }
    out = std::copy(a, a_end, out);
    return std::copy(b, b_end, out);
}

const ScoredDoc* doc_lower_bound(const ScoredDoc* begin, const ScoredDoc* end, int doc_id) {
    return std::ranges::lower_bound(begin, end, doc_id, {}, &ScoredDoc::doc_id);
}

void unite_skewed_into(ScoredDocs& result, const ScoredDocs& small, const ScoredDocs& large) {
    result.clear();
    result.reserve(small.size() + large.size());
    const ScoredDoc* rest = large.data();
    const ScoredDoc* const large_end = rest + large.size();
    for (const ScoredDoc& doc : small) {
        const ScoredDoc* found = doc_lower_bound(rest, large_end, doc.doc_id);
        result.insert(result.end(), rest, found);
        if (found != large_end && found->doc_id == doc.doc_id) {
            result.push_back({doc.doc_id, found->score + doc.score});
            rest = found + 1;
        } else {
            result.push_back(doc);
            rest = found;
        }
    }
    result.insert(result.end(), rest, large_end);
}

void unite_skewed_to_top_k(const ScoredDocs& small, const ScoredDocs& large, std::vector<ScoredDoc>& heap,
                           std::size_t top_k) {
    const ScoredDoc* rest = large.data();
    const ScoredDoc* const large_end = rest + large.size();
    for (const ScoredDoc& doc : small) {
        const ScoredDoc* found = doc_lower_bound(rest, large_end, doc.doc_id);
        for (; rest != found; ++rest) {
            offer_top_k(heap, top_k, *rest);
        }
        if (found != large_end && found->doc_id == doc.doc_id) {
            offer_top_k(heap, top_k, {doc.doc_id, found->score + doc.score});
            rest = found + 1;
        } else {
            offer_top_k(heap, top_k, doc);
            rest = found;
        }
    }
    for (; rest != large_end; ++rest) {
        offer_top_k(heap, top_k, *rest);
    }
}

template <typename Frequencies>
void start_field(ScoredDoc* out, const std::uint32_t* docs, const Frequencies& freqs, std::size_t size,
                 const FieldNorm& norm, std::span<const int> lengths) {
    if (norm.average > 0.0) {
        const int* length_data = lengths.data();
        const std::size_t lengths_len = lengths.size();
        for (std::size_t i = 0; i < size; i++) {
            const int doc_id = static_cast<int>(docs[i]);
            const double tf = static_cast<double>(freqs[i]) * norm.boost;
            const std::size_t slot = static_cast<std::size_t>(doc_id);
            const double length = slot < lengths_len ? static_cast<double>(length_data[slot]) : 0.0;
            out[i] = {doc_id, tf / (norm.base + norm.b * length / norm.average)};
        }
    } else {
        for (std::size_t i = 0; i < size; i++) {
            const int doc_id = static_cast<int>(docs[i]);
            out[i] = {doc_id, static_cast<double>(freqs[i]) * norm.boost};
        }
    }
}

template <typename Frequencies>
ScoredDoc* merge_field(ScoredDoc* out, const ScoredDoc* known, const ScoredDoc* known_end, const std::uint32_t* docs,
                       const Frequencies& freqs, std::size_t size, const FieldNorm& norm,
                       std::span<const int> lengths) {
    if (norm.average > 0.0) {
        const int* length_data = lengths.data();
        const std::size_t lengths_len = lengths.size();
        for (std::size_t i = 0; i < size; i++) {
            const int doc_id = static_cast<int>(docs[i]);
            for (; known != known_end && known->doc_id < doc_id; ++known) {
                *out++ = *known;
            }
            const double raw_tf = static_cast<double>(freqs[i]) * norm.boost;
            const std::size_t slot = static_cast<std::size_t>(doc_id);
            const double length = slot < lengths_len ? static_cast<double>(length_data[slot]) : 0.0;
            const double tf = raw_tf / (norm.base + norm.b * length / norm.average);
            if (known != known_end && known->doc_id == doc_id) {
                *out++ = {doc_id, known->score + tf};
                ++known;
            } else {
                *out++ = {doc_id, tf};
            }
        }
    } else {
        for (std::size_t i = 0; i < size; i++) {
            const int doc_id = static_cast<int>(docs[i]);
            for (; known != known_end && known->doc_id < doc_id; ++known) {
                *out++ = *known;
            }
            const double tf = static_cast<double>(freqs[i]) * norm.boost;
            if (known != known_end && known->doc_id == doc_id) {
                *out++ = {doc_id, known->score + tf};
                ++known;
            } else {
                *out++ = {doc_id, tf};
            }
        }
    }
    return std::copy(known, known_end, out);
}

void add_runs_for_id(const Scope& scope, TermId id, bool exact, std::vector<ListId>& lists,
                     std::vector<PrefixRunId>& runs) {
    if (scope.field) {
        const ListId list = scope.index.field_list_for_id(id, *scope.field);
        if (list != PostingStore::none) {
            const double boost = scope.boosts.get(scope.index.field_name_of(list));
            runs.push_back({list, boost, exact, scope.index.postings_of(list).size(), 0});
        }
        return;
    }
    scope.index.field_lists_for_id_into(id, lists);
    for (const ListId list : lists) {
        const double boost = scope.boosts.get(scope.index.field_name_of(list));
        runs.push_back({list, boost, exact, scope.index.postings_of(list).size(), 0});
    }
}

}

void destroy_reader_pool(ReaderShardPool* pool) noexcept {
    delete pool;
}

ReaderShardPool& reader_shards_of(const InvertedIndex& index) {
    std::atomic<ReaderShardPool*>& slot = index.reader_pool_slot();
    ReaderShardPool* pool = slot.load(std::memory_order_acquire);
    if (pool != nullptr) {
        return *pool;
    }
    auto created = std::make_unique<ReaderShardPool>();
    ReaderShardPool* expected = nullptr;
    if (slot.compare_exchange_strong(expected, created.get(), std::memory_order_release, std::memory_order_acquire)) {
        return *created.release();
    }
    return *expected;
}

FieldNorm make_field_norm(const Scope& scope, const Scoring& scoring, std::uint32_t field_id) {
    const double boost = scope.boosts.get(scope.index.field_name_of_id(field_id));
    if (scoring.scorer == Scorer::Bm25) {
        return {boost, scope.index.average_field_length_of(field_id), 1.0 - scoring.bm25.b, scoring.bm25.b};
    }
    return {boost, 0.0, 1.0, 0.0};
}

double apply_field_norm(const FieldNorm& norm, std::span<const int> lengths, int doc_id, double frequency) {
    double tf = frequency * norm.boost;
    if (norm.average > 0.0) {
        const std::size_t slot = static_cast<std::size_t>(doc_id);
        const double length = slot < lengths.size() ? static_cast<double>(lengths[slot]) : 0.0;
        tf /= norm.base + norm.b * length / norm.average;
    }
    return tf;
}

void offer_top_k(std::vector<ScoredDoc>& heap, std::size_t capacity, ScoredDoc doc) {
    if (capacity == 0) {
        return;
    }
    if (heap.size() < capacity) {
        heap.push_back(doc);
        sift_up_best(heap.data(), heap.size(), ByScore{});
    } else if (doc.score >= heap[0].score && ByScore{}(doc, heap[0])) {
        heap[0] = doc;
        sift_down_best(heap.data(), heap.size(), 0, ByScore{});
    }
}

void rank_top_k(std::vector<ScoredDoc>& heap) {
    rank_best(heap, ByScore{});
}

void unite_into_buf(ScoredDocs& result, const ScoredDocs& a, const ScoredDocs& b) {
    if (a.size() * skew_ratio <= b.size()) {
        unite_skewed_into(result, a, b);
        return;
    }
    if (b.size() * skew_ratio <= a.size()) {
        unite_skewed_into(result, b, a);
        return;
    }
    result.clear();
    result.reserve(a.size() + b.size());
    const ScoredDoc* left = a.data();
    const ScoredDoc* const left_end = left + a.size();
    const ScoredDoc* right = b.data();
    const ScoredDoc* const right_end = right + b.size();
    while (left != left_end && right != right_end) {
        if (left->doc_id < right->doc_id) {
            result.push_back(*left++);
        } else if (right->doc_id < left->doc_id) {
            result.push_back(*right++);
        } else {
            result.push_back({left->doc_id, left->score + right->score});
            ++left;
            ++right;
        }
    }
    result.insert(result.end(), left, left_end);
    result.insert(result.end(), right, right_end);
}

void unite_to_top_k(const ScoredDocs& a, const ScoredDocs& b, std::vector<ScoredDoc>& heap, std::size_t top_k) {
    if (a.empty()) {
        for (const ScoredDoc& doc : b) {
            offer_top_k(heap, top_k, doc);
        }
        return;
    }
    if (b.empty()) {
        for (const ScoredDoc& doc : a) {
            offer_top_k(heap, top_k, doc);
        }
        return;
    }
    if (a.size() * skew_ratio <= b.size()) {
        unite_skewed_to_top_k(a, b, heap, top_k);
        return;
    }
    if (b.size() * skew_ratio <= a.size()) {
        unite_skewed_to_top_k(b, a, heap, top_k);
        return;
    }
    const ScoredDoc* left = a.data();
    const ScoredDoc* const left_end = left + a.size();
    const ScoredDoc* right = b.data();
    const ScoredDoc* const right_end = right + b.size();
    while (left != left_end && right != right_end) {
        if (left->doc_id < right->doc_id) {
            offer_top_k(heap, top_k, *left++);
        } else if (right->doc_id < left->doc_id) {
            offer_top_k(heap, top_k, *right++);
        } else {
            offer_top_k(heap, top_k, {left->doc_id, left->score + right->score});
            ++left;
            ++right;
        }
    }
    for (; left != left_end; ++left) {
        offer_top_k(heap, top_k, *left);
    }
    for (; right != right_end; ++right) {
        offer_top_k(heap, top_k, *right);
    }
}

bool ranks_before(const SearchHit& a, const SearchHit& b) {
    if (a.score != b.score) {
        return a.score > b.score;
    }
    return a.doc_id < b.doc_id;
}

void TopKCollector::offer(SearchHit hit) {
    if (worst_on_top.size() < capacity) {
        worst_on_top.push(std::move(hit));
    } else if (capacity > 0 && ranks_before(hit, worst_on_top.top())) {
        worst_on_top.pop();
        worst_on_top.push(std::move(hit));
    }
}

std::vector<SearchHit> TopKCollector::take() {
    std::vector<SearchHit> ranked(worst_on_top.size());
    for (auto it = ranked.rbegin(); it != ranked.rend(); ++it) {
        *it = worst_on_top.top();
        worst_on_top.pop();
    }
    return ranked;
}

double TermScorer::idf(std::size_t doc_freq) const {
    if (scoring.scorer == Scorer::Bm25) {
        const double n = static_cast<double>(doc_freq);
        return std::log(1.0 + (total_docs - n + 0.5) / (n + 0.5));
    }
    return std::log(static_cast<double>(total_docs + 1) / (doc_freq + 1)) + 1.0;
}

double TermScorer::term_idf_sv(std::string_view term) const {
    std::size_t frequency = 0;
    if (!scope.field) {
        const TermId id = scope.index.find_term_id(term);
        if (id != TermDictionary::none) {
            frequency = scope.index.document_frequency_of(id);
        }
    } else {
        const ListId list = scope.index.find_list_id(*scope.field, term);
        if (list != PostingStore::none) {
            frequency = scope.index.postings_of(list).size();
        }
    }
    return frequency > 0 ? idf(frequency) : 0.0;
}

double TermScorer::term_idf(const std::string& term) const {
    return term_idf_sv(term);
}

double TermScorer::average_length(std::string_view field) const {
    return scoring.scorer == Scorer::Bm25 ? scope.index.get_average_field_length(field) : 0.0;
}

double TermScorer::weighted_tf(std::span<const int> lengths, int doc_id, double frequency, double boost,
                               double average_length) const {
    double tf = frequency * boost;
    if (scoring.scorer == Scorer::Bm25 && average_length > 0.0) {
        const std::size_t slot = static_cast<std::size_t>(doc_id);
        const double length = slot < lengths.size() ? lengths[slot] : 0;
        tf /= 1.0 - scoring.bm25.b + scoring.bm25.b * length / average_length;
    }
    return tf;
}

double TermScorer::weighted_tf(std::string_view field, int doc_id, double frequency) const {
    return weighted_tf(scope.index.get_field_lengths(field), doc_id, frequency, scope.boosts.get(field),
                       average_length(field));
}

double TermScorer::combine(double term_idf, double tf) const {
    return scoring.scorer == Scorer::Bm25 ? term_idf * tf / (scoring.bm25.k1 + tf) : tf * term_idf;
}

void TermScorer::score_lists_into(double idf_of_term, const std::vector<ListId>& lists, ScoredDocs& summed,
                                  ScoredDocs& merged) const {
    summed.clear();
    for (const ListId list : lists) {
        const std::uint32_t field_id = scope.index.field_id_of(list);
        const FieldNorm norm = make_field_norm(scope, scoring, field_id);
        const std::span<const int> lengths = scope.index.field_lengths_of(field_id);
        const Postings field_postings = scope.index.postings_of(list);
        const std::size_t size = field_postings.size();
        if (summed.empty()) {
            summed.resize(size);
            ScoredDoc* out = summed.data();
            field_postings.for_each_run(0, size, [&](const std::uint32_t* docs, const auto& freqs, std::size_t len) {
                start_field(out, docs, freqs, len, norm, lengths);
                out += len;
            });
        } else {
            merged.resize(summed.size() + size);
            ScoredDoc* out = merged.data();
            const ScoredDoc* known = summed.data();
            const ScoredDoc* const known_end = known + summed.size();
            field_postings.for_each_run(0, size, [&](const std::uint32_t* docs, const auto& freqs, std::size_t len) {
                out = merge_field(out, known, known_end, docs, freqs, len, norm, lengths);
                known = known_end;
            });
            merged.resize(static_cast<std::size_t>(out - merged.data()));
            summed.swap(merged);
        }
    }
    for (ScoredDoc& doc : summed) {
        doc.score = combine(idf_of_term, doc.score);
    }
}

void TermScorer::score_term_into(std::string_view term, std::vector<ListId>& lists, ScoredDocs& summed,
                                 ScoredDocs& merged) const {
    summed.clear();
    if (scope.field) {
        const ListId list = scope.index.find_list_id(*scope.field, term);
        if (list == PostingStore::none) {
            return;
        }
        const std::size_t frequency = scope.index.postings_of(list).size();
        if (frequency == 0) {
            return;
        }
        lists.clear();
        lists.push_back(list);
        score_lists_into(idf(frequency), lists, summed, merged);
        return;
    }
    const TermId id = scope.index.find_term_id(term);
    if (id == TermDictionary::none) {
        return;
    }
    const std::size_t frequency = scope.index.document_frequency_of(id);
    if (frequency == 0) {
        return;
    }
    scope.index.field_lists_for_id_into(id, lists);
    score_lists_into(idf(frequency), lists, summed, merged);
}

void TermScorer::score_id_into(TermId id, std::vector<ListId>& lists, ScoredDocs& summed, ScoredDocs& merged) const {
    summed.clear();
    lists.clear();
    if (scope.field) {
        const ListId list = scope.index.field_list_for_id(id, *scope.field);
        if (list == PostingStore::none) {
            return;
        }
        const std::size_t frequency = scope.index.postings_of(list).size();
        if (frequency == 0) {
            return;
        }
        lists.push_back(list);
        score_lists_into(idf(frequency), lists, summed, merged);
        return;
    }
    const std::size_t frequency = scope.index.document_frequency_of(id);
    if (frequency == 0) {
        return;
    }
    scope.index.field_lists_for_id_into(id, lists);
    score_lists_into(idf(frequency), lists, summed, merged);
}

ScoredDocs TermScorer::score_by_doc(const std::string& term) const {
    ScoredDocs summed;
    ScoredDocs merged;
    std::vector<ListId> lists;
    score_term_into(term, lists, summed, merged);
    return summed;
}

ScoredDocs TermScorer::score(const std::string& term) const {
    return score_by_doc(term);
}

void TermScorer::score_prefix_runs_into(std::vector<PrefixRunId>& runs, ScoredDocs& docs,
                                        std::vector<PrefixTally>& tallies, std::vector<PrefixTally>& scratch,
                                        std::vector<std::size_t>& bounds,
                                        std::vector<std::size_t>& next_bounds) const {
    docs.clear();
    if (runs.empty()) {
        return;
    }

    std::size_t total_postings = 0;
    for (const PrefixRunId& run : runs) {
        total_postings += run.size;
    }
    docs.reserve(total_postings);
    bounds.reserve(runs.size() + 1);
    next_bounds.reserve(runs.size() + 1);

    for (;;) {
        int window_end = std::numeric_limits<int>::max();
        for (const PrefixRunId& run : runs) {
            if (run.size - run.taken > window_postings) {
                window_end = std::min(window_end, scope.index.postings_of(run.list).doc_id(run.taken + window_postings));
            }
        }

        bounds.assign(1, 0);
        for (PrefixRunId& run : runs) {
            const Postings postings = scope.index.postings_of(run.list);
            const std::size_t end =
                window_end == std::numeric_limits<int>::max() ? run.size : postings.lower_bound(window_end, run.taken);
            const std::size_t count = end - run.taken;
            tallies.resize(bounds.back() + count);
            PrefixTally* out = tallies.data() + bounds.back();
            postings.for_each_run(run.taken, end, [&](const std::uint32_t* doc_ids, const auto& frequencies,
                                                      std::size_t length) {
                if (run.exact) {
                    for (std::size_t i = 0; i < length; i++) {
                        out[i] = {static_cast<int>(doc_ids[i]), frequencies[i] * run.boost, 0.0};
                    }
                } else {
                    for (std::size_t i = 0; i < length; i++) {
                        out[i] = {static_cast<int>(doc_ids[i]), 0.0, frequencies[i] * run.boost};
                    }
                }
            });
            bounds.push_back(bounds.back() + count);
            run.taken = end;
        }
        if (bounds.back() == 0) {
            break;
        }

        scratch.resize(tallies.size());
        while (bounds.size() > 2) {
            next_bounds.assign(1, 0);
            PrefixTally* out = scratch.data();
            for (std::size_t run = 0; run + 1 < bounds.size(); run += 2) {
                const PrefixTally* a = tallies.data() + bounds[run];
                const PrefixTally* a_end = tallies.data() + bounds[run + 1];
                if (run + 2 < bounds.size()) {
                    out = merge_runs(a, a_end, a_end, tallies.data() + bounds[run + 2], out);
                } else {
                    out = std::copy(a, a_end, out);
                }
                next_bounds.push_back(static_cast<std::size_t>(out - scratch.data()));
            }
            tallies.swap(scratch);
            bounds.swap(next_bounds);
        }

        for (const PrefixTally& tally : std::span(tallies).first(bounds.back())) {
            const double score = tally.exact_tf > 0.0
                                     ? tally.exact_tf
                                     : completion_weight * tally.completion_tf / (tally.completion_tf + 1.0);
            docs.push_back({tally.doc_id, score});
        }
    }

    if (!docs.empty()) {
        const double prefix_idf = idf(docs.size());
        for (ScoredDoc& doc : docs) {
            doc.score *= prefix_idf;
        }
    }
}

void TermScorer::score_prefix_ids_into(std::string_view prefix, std::vector<TermIdPostings>& top_prefix,
                                       std::vector<ListId>& lists, std::vector<PrefixRunId>& runs, ScoredDocs& docs,
                                       std::vector<PrefixTally>& tallies, std::vector<PrefixTally>& scratch,
                                       std::vector<std::size_t>& bounds,
                                       std::vector<std::size_t>& next_bounds) const {
    runs.clear();
    const std::size_t limit = max_completions(utf8::count_code_points(prefix));
    if (limit == 0) {
        const TermId id = scope.index.find_term_id(prefix);
        if (id != TermDictionary::none) {
            add_runs_for_id(scope, id, true, lists, runs);
        }
        score_prefix_runs_into(runs, docs, tallies, scratch, bounds, next_bounds);
        return;
    }

    TermId exact_id = TermDictionary::none;
    top_prefix.clear();
    top_prefix.reserve(limit);
    const ByPopularity order{scope.index};
    scope.index.for_each_prefix_term(prefix, scope.field, false, [&](TermId id, std::size_t df) {
        if (scope.index.term_text(id) == prefix) {
            exact_id = id;
        } else {
            offer_best(top_prefix, limit, TermIdPostings{id, df}, order);
        }
    });
    if (exact_id != TermDictionary::none) {
        add_runs_for_id(scope, exact_id, true, lists, runs);
    }
    rank_best(top_prefix, order);
    for (const TermIdPostings& found : top_prefix) {
        add_runs_for_id(scope, found.term, false, lists, runs);
    }
    score_prefix_runs_into(runs, docs, tallies, scratch, bounds, next_bounds);
}

ScoredDocs TermScorer::score_prefix(const std::string& term, const std::vector<std::string>& completions) const {
    std::vector<PrefixRunId> runs;
    runs.reserve(completions.size() + 1);
    std::vector<ListId> lists;
    auto add_runs = [&](const std::string& expanded, bool exact) {
        const TermId id = scope.index.find_term_id(expanded);
        if (id != TermDictionary::none) {
            add_runs_for_id(scope, id, exact, lists, runs);
        }
    };
    add_runs(term, true);
    for (const std::string& completion : completions) {
        add_runs(completion, false);
    }
    ScoredDocs docs;
    std::vector<PrefixTally> tallies;
    std::vector<PrefixTally> scratch;
    std::vector<std::size_t> bounds;
    std::vector<std::size_t> next_bounds;
    score_prefix_runs_into(runs, docs, tallies, scratch, bounds, next_bounds);
    return docs;
}

void TermScorer::score_fuzzy_ids_into(const std::vector<FuzzyIdHit>& candidates, const ScoredDocs& exact,
                                      ScoredDocs& best, ScoredDocs& merged, ScoredDocs& term_sum,
                                      ScoredDocs& term_merge, std::vector<ListId>& lists) const {
    best.clear();
    if (candidates.empty()) {
        return;
    }
    const bool has_exact = !exact.empty();
    double exact_floor = std::numeric_limits<double>::infinity();
    if (has_exact) {
        for (const ScoredDoc& doc : exact) {
            exact_floor = std::min(exact_floor, doc.score);
        }
    }

    for (const FuzzyIdHit& match : candidates) {
        const double factor = fuzzy_score_factor(match.distance);
        score_id_into(match.id, lists, term_sum, term_merge);
        if (term_sum.empty()) {
            continue;
        }
        merged.clear();
        merged.reserve(best.size() + term_sum.size());
        const ScoredDoc* known = best.data();
        const ScoredDoc* const known_end = known + best.size();
        if (has_exact) {
            const ScoredDoc* excluded = exact.data();
            const ScoredDoc* const exact_end = excluded + exact.size();
            for (const ScoredDoc& doc : term_sum) {
                while (excluded != exact_end && excluded->doc_id < doc.doc_id) {
                    ++excluded;
                }
                if (excluded != exact_end && excluded->doc_id == doc.doc_id) {
                    continue;
                }
                for (; known != known_end && known->doc_id < doc.doc_id; ++known) {
                    merged.push_back(*known);
                }
                const double candidate = factor * std::min(doc.score, exact_floor);
                if (known != known_end && known->doc_id == doc.doc_id) {
                    merged.push_back({doc.doc_id, std::max(known->score, candidate)});
                    ++known;
                } else {
                    merged.push_back({doc.doc_id, std::max(0.0, candidate)});
                }
            }
        } else {
            for (const ScoredDoc& doc : term_sum) {
                for (; known != known_end && known->doc_id < doc.doc_id; ++known) {
                    merged.push_back(*known);
                }
                const double candidate = factor * doc.score;
                if (known != known_end && known->doc_id == doc.doc_id) {
                    merged.push_back({doc.doc_id, std::max(known->score, candidate)});
                    ++known;
                } else {
                    merged.push_back({doc.doc_id, std::max(0.0, candidate)});
                }
            }
        }
        merged.insert(merged.end(), known, known_end);
        best.swap(merged);
    }
}

ScoredDocs TermScorer::score_fuzzy(const std::vector<FuzzyMatch>& candidates, const ScoredDocs& exact) const {
    double exact_floor = std::numeric_limits<double>::infinity();
    for (const ScoredDoc& doc : exact) {
        exact_floor = std::min(exact_floor, doc.score);
    }

    ScoredDocs best;
    ScoredDocs merged;
    ScoredDocs term_sum;
    ScoredDocs term_merge;
    std::vector<ListId> lists;
    for (const FuzzyMatch& match : candidates) {
        const double factor = fuzzy_score_factor(match.distance);
        score_term_into(match.term, lists, term_sum, term_merge);
        if (term_sum.empty()) {
            continue;
        }
        merged.clear();
        merged.reserve(best.size() + term_sum.size());
        auto known = best.begin();
        auto excluded = exact.begin();
        for (const ScoredDoc& doc : term_sum) {
            while (excluded != exact.end() && excluded->doc_id < doc.doc_id) {
                ++excluded;
            }
            if (excluded != exact.end() && excluded->doc_id == doc.doc_id) {
                continue;
            }
            for (; known != best.end() && known->doc_id < doc.doc_id; ++known) {
                merged.push_back(*known);
            }
            const double candidate = factor * std::min(doc.score, exact_floor);
            if (known != best.end() && known->doc_id == doc.doc_id) {
                merged.push_back({doc.doc_id, std::max(known->score, candidate)});
                ++known;
            } else {
                merged.push_back({doc.doc_id, std::max(0.0, candidate)});
            }
        }
        merged.insert(merged.end(), known, best.end());
        best.swap(merged);
    }
    return best;
}

TermScorer::PhraseTally TermScorer::phrase(const std::vector<std::string>& terms) const {
    double phrase_idf = 0.0;
    for (const std::string& term : terms) {
        phrase_idf += term_idf(term);
    }
    return PhraseTally(*this, phrase_idf);
}

void TermScorer::PhraseTally::add(std::string_view field, int doc_id, int frequency) {
    weighted_tfs[doc_id] += scorer.weighted_tf(field, doc_id, frequency);
}

ScoredDocs TermScorer::PhraseTally::scores() const {
    ScoredDocs docs;
    docs.reserve(weighted_tfs.size());
    for (const auto& [doc_id, tf] : weighted_tfs) {
        docs.push_back({doc_id, scorer.combine(idf, tf)});
    }
    std::ranges::sort(docs, {}, &ScoredDoc::doc_id);
    return docs;
}
