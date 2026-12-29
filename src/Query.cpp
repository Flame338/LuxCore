#include "Query.h"

#include <algorithm>

namespace {

ScoredDocs intersect(const ScoredDocs& a, const ScoredDocs& b) {
    ScoredDocs result;
    result.reserve(std::min(a.size(), b.size()));
    auto left = a.begin();
    auto right = b.begin();
    while (left != a.end() && right != b.end()) {
        if (left->doc_id < right->doc_id) {
            ++left;
        } else if (right->doc_id < left->doc_id) {
            ++right;
        } else {
            result.push_back({left->doc_id, left->score + right->score});
            ++left;
            ++right;
        }
    }
    return result;
}

void unite_into(ScoredDocs& result, ScoredDocs&& more, ScoredDocs& scratch) {
    if (more.empty()) {
        return;
    }
    if (result.empty()) {
        result = std::move(more);
    } else {
        unite_into_buf(scratch, result, more);
        result.swap(scratch);
    }
}

void subtract_in_place(ScoredDocs& docs, const ScoredDocs& excluded) {
    auto right = excluded.begin();
    std::size_t kept = 0;
    for (std::size_t i = 0; i < docs.size(); i++) {
        const ScoredDoc doc = docs[i];
        while (right != excluded.end() && right->doc_id < doc.doc_id) {
            ++right;
        }
        if (right == excluded.end() || right->doc_id != doc.doc_id) {
            docs[kept++] = doc;
        }
    }
    docs.resize(kept);
}

void add_scores_of_matching_in_place(ScoredDocs& base, const ScoredDocs& optional) {
    auto right = optional.begin();
    for (ScoredDoc& doc : base) {
        while (right != optional.end() && right->doc_id < doc.doc_id) {
            ++right;
        }
        if (right != optional.end() && right->doc_id == doc.doc_id) {
            doc.score += right->score;
        }
    }
}

void add_sorted(ScoredDocs& merged, const ScoredDocs& known, const ScoredDocs& added) {
    merged.clear();
    merged.reserve(known.size() + added.size());
    const ScoredDoc* at = known.data();
    const ScoredDoc* const known_end = at + known.size();
    for (const ScoredDoc& doc : added) {
        while (at != known_end && at->doc_id < doc.doc_id) {
            merged.push_back(*at++);
        }
        if (at != known_end && at->doc_id == doc.doc_id) {
            merged.push_back({doc.doc_id, at->score + doc.score});
            ++at;
        } else {
            merged.push_back(doc);
        }
    }
    merged.insert(merged.end(), at, known_end);
}

std::size_t advance_position(std::span<const std::uint32_t> positions, std::uint32_t wanted, std::size_t from) {
    std::size_t low = from;
    std::size_t high = positions.size();
    while (low < high) {
        const std::size_t middle = low + (high - low) / 2;
        if (positions[middle] < wanted) {
            low = middle + 1;
        } else {
            high = middle;
        }
    }
    return low;
}

int phrase_frequency(const std::vector<PhraseTerm>& terms, const std::vector<std::span<const std::uint32_t>>& positions,
                     std::vector<std::size_t>& pos_cursors) {
    int frequency = 0;
    const std::size_t count = terms.size();
    for (std::size_t i = 0; i < count; i++) {
        pos_cursors[i] = 0;
    }
    for (const std::uint32_t start : positions[0]) {
        bool matches = true;
        for (std::size_t i = 1; i < count; i++) {
            const std::uint32_t wanted = start + static_cast<std::uint32_t>(terms[i].position);
            const std::size_t at = advance_position(positions[i], wanted, pos_cursors[i]);
            pos_cursors[i] = at;
            if (at == positions[i].size() || positions[i][at] != wanted) {
                matches = false;
                break;
            }
        }
        if (matches) {
            frequency++;
        }
    }
    return frequency;
}

void match_in_field(const std::vector<PhraseTerm>& terms, const std::vector<PostingList>& lists, const FieldNorm& norm,
                    std::span<const int> lengths, std::vector<std::size_t>& cursors,
                    std::vector<std::size_t>& pos_cursors, std::vector<std::span<const std::uint32_t>>& positions,
                    ScoredDocs& found) {
    std::size_t lead = 0;
    for (std::size_t i = 1; i < lists.size(); i++) {
        if (lists[i].postings.size() < lists[lead].postings.size()) {
            lead = i;
        }
    }
    cursors.assign(lists.size(), 0);
    pos_cursors.assign(lists.size(), 0);
    positions.resize(lists.size());
    for (const std::uint32_t raw_doc : lists[lead].postings.doc_ids()) {
        const int candidate = static_cast<int>(raw_doc);
        bool present = true;
        for (std::size_t i = 0; i < lists.size(); i++) {
            const Postings& postings = lists[i].postings;
            const std::size_t at = postings.lower_bound(candidate, cursors[i]);
            cursors[i] = at;
            if (at == postings.size() || postings.doc_id(at) != candidate) {
                present = false;
                break;
            }
            positions[i] = lists[i].positions_of(at);
        }
        if (!present) {
            continue;
        }
        const int frequency = phrase_frequency(terms, positions, pos_cursors);
        if (frequency > 0) {
            found.push_back({candidate, apply_field_norm(norm, lengths, candidate, static_cast<double>(frequency))});
        }
    }
}

}

ScoredDocs TermQuery::execute(const QueryContext& context) const {
    const Scope scope = context.scope(field);
    return TermScorer(scope, context.scoring).score(term);
}

void TermQuery::add_leaves(QueryLeaves& leaves) const {
    leaves.terms.push_back({term, field});
}

BooleanQuery& BooleanQuery::add(Occur occur, std::unique_ptr<Query> query) {
    clauses.push_back({occur, std::move(query)});
    return *this;
}

ScoredDocs BooleanQuery::execute(const QueryContext& context) const {
    std::vector<ScoredDocs> must;
    std::vector<ScoredDocs> should;
    std::vector<ScoredDocs> must_not;
    for (const BooleanClause& clause : clauses) {
        ScoredDocs matches = clause.query->execute(context);
        switch (clause.occur) {
            case Occur::Must: must.push_back(std::move(matches)); break;
            case Occur::Should: should.push_back(std::move(matches)); break;
            case Occur::MustNot: must_not.push_back(std::move(matches)); break;
        }
    }

    ScoredDocs result;
    if (must.empty()) {
        ScoredDocs scratch;
        for (ScoredDocs& matches : should) {
            unite_into(result, std::move(matches), scratch);
        }
    } else {
        std::ranges::sort(must, {}, [](const ScoredDocs& matches) { return matches.size(); });
        result = std::move(must.front());
        for (std::size_t i = 1; i < must.size() && !result.empty(); i++) {
            result = intersect(result, must[i]);
        }
        for (const ScoredDocs& matches : should) {
            add_scores_of_matching_in_place(result, matches);
        }
    }
    for (const ScoredDocs& matches : must_not) {
        subtract_in_place(result, matches);
    }
    return result;
}

void BooleanQuery::add_leaves(QueryLeaves& leaves) const {
    for (const BooleanClause& clause : clauses) {
        if (clause.occur != Occur::MustNot) {
            clause.query->add_leaves(leaves);
        }
    }
}

PhraseQuery::PhraseQuery(std::vector<PhraseTerm> terms, std::optional<std::string> field)
    : terms(std::move(terms)), field(std::move(field)) {
    std::ranges::stable_sort(this->terms, {}, &PhraseTerm::position);
    if (!this->terms.empty()) {
        const std::size_t first = this->terms.front().position;
        for (PhraseTerm& term : this->terms) {
            term.position -= first;
        }
    }
}

PhraseQuery::PhraseQuery(const std::vector<std::string>& terms, std::optional<std::string> field)
    : field(std::move(field)) {
    for (std::size_t i = 0; i < terms.size(); i++) {
        this->terms.push_back({terms[i], i});
    }
}

void PhraseQuery::add_leaves(QueryLeaves& leaves) const {
    leaves.phrases.push_back({terms, field});
}

ScoredDocs PhraseQuery::execute(const QueryContext& context) const {
    ScoredDocs summed;
    if (terms.empty()) {
        return summed;
    }

    const Scope scope = context.scope(field);
    const TermScorer scorer(scope, context.scoring);
    double idf_of_phrase = 0.0;
    for (const PhraseTerm& phrase_term : terms) {
        idf_of_phrase += scorer.term_idf_sv(phrase_term.term);
    }

    ScoredDocs merged;
    ScoredDocs found;
    std::vector<PostingList> lists;
    lists.reserve(terms.size());
    std::vector<std::size_t> cursors;
    std::vector<std::size_t> pos_cursors;
    std::vector<std::span<const std::uint32_t>> positions;

    const std::size_t fields = field ? 1 : context.index.field_count();
    for (std::size_t rank = 0; rank < fields; rank++) {
        std::uint32_t fid = 0;
        if (field) {
            const std::optional<std::uint32_t> resolved = context.index.find_field_id(*field);
            if (!resolved) {
                continue;
            }
            fid = *resolved;
        } else {
            fid = context.index.field_id_at(rank);
        }
        lists.clear();
        for (const PhraseTerm& phrase_term : terms) {
            const TermId tid = context.index.find_term_id(phrase_term.term);
            if (tid == TermDictionary::none) {
                break;
            }
            const ListId list = context.index.field_list_for_id(tid, fid);
            if (list == PostingStore::none) {
                break;
            }
            lists.push_back(context.index.posting_list_of(list));
        }
        if (lists.size() != terms.size()) {
            continue;
        }
        found.clear();
        const FieldNorm norm = make_field_norm(scope, context.scoring, fid);
        match_in_field(terms, lists, norm, context.index.field_lengths_of(fid), cursors, pos_cursors, positions, found);
        add_sorted(merged, summed, found);
        summed.swap(merged);
    }
    for (ScoredDoc& doc : summed) {
        doc.score = scorer.combine(idf_of_phrase, doc.score);
    }
    return summed;
}
