#pragma once

#include "InvertedIndex.h"
#include "Scoring.h"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <queue>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

inline constexpr std::size_t max_fuzzy_candidates = 20;

inline std::size_t max_completions(std::size_t prefix_length) {
    if (prefix_length <= 1) {
        return 0;
    }
    if (prefix_length == 2) {
        return 4;
    }
    return 32;
}

struct ScoredDoc {
    int doc_id;
    double score;
};

// Elements added by resize are left uninitialized: the scorer overwrites every one, and
// zeroing a result of millions of postings first costs about as much as computing it.
template <typename T>
struct UninitializedAllocator : std::allocator<T> {
    template <typename Other>
    struct rebind {
        using other = UninitializedAllocator<Other>;
    };

    using std::allocator<T>::allocator;

    template <typename Other>
    void construct(Other* place) noexcept {
        ::new (static_cast<void*>(place)) Other;
    }

    template <typename Other, typename... Arguments>
    void construct(Other* place, Arguments&&... arguments) {
        ::new (static_cast<void*>(place)) Other(std::forward<Arguments>(arguments)...);
    }
};

using ScoredDocs = std::vector<ScoredDoc, UninitializedAllocator<ScoredDoc>>;

struct FuzzyIdHit {
    TermId id;
    std::size_t distance;
};

struct RankedIdMatch {
    TermId id;
    std::size_t distance;
    std::size_t frequency;
};

struct FuzzyIdCache {
    static constexpr std::size_t slot_count = 16;

    struct Entry {
        std::uint64_t state = 0;
        std::string term;
        std::size_t max_distance = 0;
        std::vector<FuzzyIdHit> matches;
    };

    std::vector<Entry> entries{slot_count};
    std::size_t next_slot = 0;

    const std::vector<FuzzyIdHit>* lookup(std::uint64_t state, std::string_view term,
                                          std::size_t max_distance) const noexcept {
        for (const Entry& entry : entries) {
            if (entry.state == state && entry.max_distance == max_distance && entry.term == term) {
                return &entry.matches;
            }
        }
        return nullptr;
    }

    const std::vector<FuzzyIdHit>& store(std::uint64_t state, std::string_view term, std::size_t max_distance,
                                         const std::vector<FuzzyIdHit>& matches) {
        Entry& entry = entries[next_slot];
        entry.state = state;
        entry.term.assign(term.data(), term.size());
        entry.max_distance = max_distance;
        entry.matches = matches;
        next_slot = (next_slot + 1) % slot_count;
        return entry.matches;
    }
};

struct PrefixRunId {
    ListId list;
    double boost;
    bool exact;
    std::size_t size;
    std::size_t taken = 0;
};

struct PrefixTally {
    int doc_id;
    double exact_tf = 0;
    double completion_tf = 0;
};

struct WordSpan {
    std::size_t start;
    std::size_t end;
};

struct SearchScratch {
    std::string term_buf;
    std::string word_bytes;
    std::vector<WordSpan> word_spans;
    bool has_prefix = false;
    std::string prefix_bytes;
    std::vector<FuzzyIdHit> fuzzy_hits;
    std::vector<RankedIdMatch> fuzzy_ranked;
    std::vector<TermIdPostings> top_prefix;
    std::vector<ListId> lists;
    ScoredDocs exact;
    ScoredDocs term_sum;
    ScoredDocs term_merge;
    ScoredDocs fuzzy_best;
    ScoredDocs fuzzy_merge;
    ScoredDocs word_buf;
    ScoredDocs union_a;
    ScoredDocs union_b;
    ScoredDocs prefix_docs;
    std::vector<PrefixRunId> runs;
    std::vector<PrefixTally> tallies;
    std::vector<PrefixTally> tally_scratch;
    std::vector<std::size_t> bounds;
    std::vector<std::size_t> next_bounds;
    std::vector<ScoredDoc> heap;

    SearchScratch() {
        fuzzy_hits.reserve(max_fuzzy_candidates);
        fuzzy_ranked.reserve(max_fuzzy_candidates);
    }
};

struct FuzzyMatchCache {
    static constexpr std::size_t slot_count = 16;

    struct Entry {
        std::uint64_t state = 0;
        std::size_t max_distance = 0;
        std::string term;
        std::vector<FuzzyMatch> matches;
    };

    std::array<Entry, slot_count> entries;
    std::size_t next_slot = 0;
};

struct ReaderShardPool {
    static constexpr std::size_t shard_count = 64;

    struct alignas(64) Shard {
        std::mutex mtx;
        SearchScratch scratch;
        FuzzyIdCache id_cache;
        FuzzyMatchCache match_cache;
    };

    struct Guard {
        Shard* shard;

        explicit Guard(Shard* s) noexcept : shard(s) {}
        ~Guard() {
            if (shard != nullptr) {
                shard->mtx.unlock();
            }
        }
        Guard(const Guard&) = delete;
        Guard& operator=(const Guard&) = delete;
        Guard(Guard&& other) noexcept : shard(std::exchange(other.shard, nullptr)) {}
        Guard& operator=(Guard&&) = delete;

        Shard* operator->() const noexcept { return shard; }
        Shard& operator*() const noexcept { return *shard; }
    };

    std::array<Shard, shard_count> shards;

    Guard acquire() {
        static std::atomic<std::uint64_t> next_id{1};
        thread_local std::size_t slot = 0;
        if (slot == 0) {
            const std::uint64_t id = next_id.fetch_add(1, std::memory_order_relaxed);
            slot = static_cast<std::size_t>(((id * 0x9E3779B97F4A7C15ULL) >> 32) % shard_count) + 1;
        }
        const std::size_t home = slot - 1;
        for (std::size_t step = 0; step < shard_count; step++) {
            Shard& candidate = shards[(home + step) % shard_count];
            if (candidate.mtx.try_lock()) {
                return Guard(&candidate);
            }
        }
        shards[home].mtx.lock();
        return Guard(&shards[home]);
    }
};

ReaderShardPool& reader_shards_of(const InvertedIndex& index);

struct Scope {
    const InvertedIndex& index;
    const FieldBoosts& boosts;
    std::optional<std::string_view> field;

    std::size_t document_frequency(const std::string& term) const {
        if (!field) {
            return index.get_document_frequency(term);
        }
        const std::optional<Postings> found = index.get_postings(*field, term);
        return found ? found->size() : 0;
    }

    std::vector<TermPostings> terms_with_prefix(std::string_view prefix) const {
        return field ? index.terms_with_prefix(*field, prefix) : index.terms_with_prefix(prefix);
    }

    int documents() const {
        return field ? index.get_field_documents(*field) : index.get_total_documents();
    }

    template <typename Visit>
    void for_each_field_postings(const std::string& term, Visit&& visit) const {
        if (field) {
            if (const std::optional<Postings> found = index.get_postings(*field, term)) {
                visit(*field, *found, boosts.get(*field));
            }
            return;
        }
        for (const FieldPostings& entry : index.get_field_postings(term)) {
            visit(entry.field, entry.postings, boosts.get(entry.field));
        }
    }
};

struct FieldNorm {
    double boost;
    double average;
    double base;
    double b;
};

FieldNorm make_field_norm(const Scope& scope, const Scoring& scoring, std::uint32_t field_id);
double apply_field_norm(const FieldNorm& norm, std::span<const int> lengths, int doc_id, double frequency);
void offer_top_k(std::vector<ScoredDoc>& heap, std::size_t capacity, ScoredDoc doc);
void rank_top_k(std::vector<ScoredDoc>& heap);
void unite_into_buf(ScoredDocs& result, const ScoredDocs& a, const ScoredDocs& b);
void unite_to_top_k(const ScoredDocs& a, const ScoredDocs& b, std::vector<ScoredDoc>& heap, std::size_t top_k);

struct ByPopularity {
    const InvertedIndex& index;

    bool operator()(const TermIdPostings& a, const TermIdPostings& b) const {
        if (a.document_frequency != b.document_frequency) {
            return a.document_frequency > b.document_frequency;
        }
        return index.term_text(a.term) < index.term_text(b.term);
    }
};

struct ByIdCloseness {
    const InvertedIndex& index;

    bool operator()(const RankedIdMatch& a, const RankedIdMatch& b) const {
        if (a.distance != b.distance) {
            return a.distance < b.distance;
        }
        if (a.frequency != b.frequency) {
            return a.frequency > b.frequency;
        }
        return index.term_text(a.id) < index.term_text(b.id);
    }
};

template <typename T, typename Order>
inline void sift_down_best(T* heap, std::size_t size, std::size_t from, const Order& order) {
    std::size_t at = from;
    T item = heap[at];
    for (;;) {
        std::size_t child = 2 * at + 1;
        if (child >= size) {
            break;
        }
        if (child + 1 < size && order(heap[child], heap[child + 1])) {
            child++;
        }
        if (!order(item, heap[child])) {
            break;
        }
        heap[at] = heap[child];
        at = child;
    }
    heap[at] = item;
}

template <typename T, typename Order>
inline void sift_up_best(T* heap, std::size_t size, const Order& order) {
    std::size_t at = size - 1;
    T item = heap[at];
    while (at > 0) {
        const std::size_t parent = (at - 1) / 2;
        if (!order(heap[parent], item)) {
            break;
        }
        heap[at] = heap[parent];
        at = parent;
    }
    heap[at] = item;
}

template <typename T, typename Order>
inline void offer_best(std::vector<T>& heap, std::size_t capacity, T item, const Order& order) {
    if (heap.size() < capacity) {
        heap.push_back(item);
        sift_up_best(heap.data(), heap.size(), order);
    } else if (capacity > 0 && order(item, heap[0])) {
        heap[0] = item;
        sift_down_best(heap.data(), heap.size(), 0, order);
    }
}

template <typename T, typename Order>
inline void rank_best(std::vector<T>& heap, const Order& order) {
    std::size_t end = heap.size();
    while (end > 1) {
        end--;
        std::swap(heap[0], heap[end]);
        sift_down_best(heap.data(), end, 0, order);
    }
}

bool ranks_before(const SearchHit& a, const SearchHit& b);

class TopKCollector {
private:
    std::size_t capacity;
    std::priority_queue<SearchHit, std::vector<SearchHit>, decltype(&ranks_before)> worst_on_top{&ranks_before};

public:
    explicit TopKCollector(std::size_t capacity) : capacity(capacity) {}

    void offer(SearchHit hit);
    std::vector<SearchHit> take();
};

class TermScorer {
private:
    using DocScores = std::unordered_map<int, double>;

    const Scope& scope;
    const Scoring& scoring;
    int total_docs;

    double idf(std::size_t doc_freq) const;
    double term_idf(const std::string& term) const;
    double weighted_tf(std::string_view field, int doc_id, double frequency) const;
    double weighted_tf(std::span<const int> lengths, int doc_id, double frequency, double boost,
                       double average_length) const;
    double average_length(std::string_view field) const;
    void score_lists_into(double idf_of_term, const std::vector<ListId>& lists, ScoredDocs& summed,
                          ScoredDocs& merged) const;
    void score_prefix_runs_into(std::vector<PrefixRunId>& runs, ScoredDocs& docs, std::vector<PrefixTally>& tallies,
                                std::vector<PrefixTally>& scratch, std::vector<std::size_t>& bounds,
                                std::vector<std::size_t>& next_bounds) const;
    ScoredDocs score_by_doc(const std::string& term) const;

public:
    class PhraseTally {
    private:
        friend class TermScorer;

        const TermScorer& scorer;
        double idf;
        DocScores weighted_tfs;

        PhraseTally(const TermScorer& scorer, double idf) : scorer(scorer), idf(idf) {}

    public:
        void add(std::string_view field, int doc_id, int frequency);
        ScoredDocs scores() const;
    };

    TermScorer(const Scope& scope, const Scoring& scoring)
        : scope(scope), scoring(scoring), total_docs(scope.documents()) {}

    double combine(double term_idf, double tf) const;
    double term_idf_sv(std::string_view term) const;
    int documents() const { return total_docs; }

    void score_term_into(std::string_view term, std::vector<ListId>& lists, ScoredDocs& summed,
                         ScoredDocs& merged) const;
    void score_id_into(TermId id, std::vector<ListId>& lists, ScoredDocs& summed, ScoredDocs& merged) const;
    void score_fuzzy_ids_into(const std::vector<FuzzyIdHit>& candidates, const ScoredDocs& exact,
                              ScoredDocs& best, ScoredDocs& merged, ScoredDocs& term_sum, ScoredDocs& term_merge,
                              std::vector<ListId>& lists) const;
    void score_prefix_ids_into(std::string_view prefix, std::vector<TermIdPostings>& top_prefix,
                               std::vector<ListId>& lists, std::vector<PrefixRunId>& runs, ScoredDocs& docs,
                               std::vector<PrefixTally>& tallies, std::vector<PrefixTally>& scratch,
                               std::vector<std::size_t>& bounds, std::vector<std::size_t>& next_bounds) const;

    ScoredDocs score(const std::string& term) const;
    ScoredDocs score_prefix(const std::string& term, const std::vector<std::string>& completions) const;
    ScoredDocs score_fuzzy(const std::vector<FuzzyMatch>& candidates, const ScoredDocs& exact) const;
    PhraseTally phrase(const std::vector<std::string>& terms) const;
};
