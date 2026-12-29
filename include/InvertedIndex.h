#pragma once

#include "DocumentTerms.h"
#include "MemoryStats.h"
#include "PostingStore.h"
#include "TermDictionary.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

class ByteWriter;
class ByteReader;
class FileIds;
struct ReaderShardPool;
void destroy_reader_pool(ReaderShardPool* pool) noexcept;

struct IndexMemory {
    std::size_t posting_bytes;
    std::size_t position_bytes;
};

struct TermPostings {
    std::string_view term;
    std::size_t document_frequency;
};

struct TermIdPostings {
    TermId term;
    std::size_t document_frequency;
};

struct FieldPostings {
    std::string_view field;
    Postings postings;
};

using TermFreqs = std::unordered_map<std::string, int>;
using FieldTermFreqs = std::unordered_map<std::string, TermFreqs>;
using TermPositions = std::unordered_map<std::string, std::vector<std::uint32_t>>;
using FieldTermPositions = std::unordered_map<std::string, TermPositions>;

// Terms live once in the dictionary. Each term chains one posting list per
// field it occurs in, and each document keeps the ids of its posting lists so
// it can be removed without the text it was built from.
enum class Positions { Off, On };

class MissingPositions : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

class InvertedIndex {
    private:
        static constexpr std::uint64_t no_doc_list = UINT64_MAX;
        static constexpr std::size_t min_dead_doc_list_bytes = 65536;

        struct DocListSpan {
            std::uint64_t offset = no_doc_list;
            std::uint32_t len = 0;
        };

        struct FieldIndex {
            std::string name;
            std::vector<int> lengths;
            long long total_length = 0;
            int documents = 0;
            std::size_t terms = 0;
        };

        struct StateStamp {
            std::uint64_t value;

            StateStamp() : value(next()) {}
            StateStamp(StateStamp&& other) noexcept : value(other.value) { other.value = next(); }
            StateStamp& operator=(StateStamp&& other) noexcept {
                if (this != &other) {
                    value = other.value;
                    other.value = next();
                }
                return *this;
            }

            void touch() { value = next(); }
            static std::uint64_t next();
        };

        Positions positions;
        TermDictionary terms;
        PostingStore lists;
        StateStamp stamp;
        std::vector<FieldIndex> fields;
        std::vector<std::uint32_t> free_fields;
        std::vector<std::uint32_t> name_order;
        // Per document, a span into doc_list_bytes storing ascending posting list ids as varint gaps.
        // Absent documents have offset == no_doc_list; empty documents have offset == 0, len == 0.
        std::vector<char> doc_list_bytes;
        std::vector<DocListSpan> doc_list_spans;
        std::size_t doc_list_dead = 0;
        std::vector<ListId> scratch_lists;
        std::vector<TermId> scratch_terms;
        std::vector<std::uint32_t> touched_fields;
        int total_documents = 0;
        mutable std::atomic<ReaderShardPool*> reader_pool{nullptr};

        std::size_t name_rank(std::string_view name) const;
        std::uint32_t field_for(std::string_view name);
        std::optional<std::uint32_t> field_id(std::string_view name) const;
        ListId list_of(TermId term, std::uint32_t field) const;
        ListId list_for(TermId term, std::uint32_t field);
        ListId find_list(std::string_view field, std::string_view term) const;
        bool in_another_list(TermId term, ListId list, int doc_id) const;
        void drop_list(ListId list);
        void retire_field(std::uint32_t field);
        void compact_doc_lists();
        void remember_lists(int doc_id);

    public:
        explicit InvertedIndex(Positions positions = Positions::Off) : positions(positions) {}
        ~InvertedIndex();
        InvertedIndex(const InvertedIndex&) = delete;
        InvertedIndex& operator=(const InvertedIndex&) = delete;
        InvertedIndex(InvertedIndex&& other) noexcept;
        InvertedIndex& operator=(InvertedIndex&& other) noexcept;

        std::atomic<ReaderShardPool*>& reader_pool_slot() const noexcept { return reader_pool; }

        bool positioned() const { return positions == Positions::On; }
        bool accepts(const DocumentTerms& document) const { return document.positioned == positioned(); }
        void add_document(int doc_id, const DocumentTerms& document);
        void add_document(int doc_id, const FieldTermFreqs& field_term_freqs);
        void add_document(int doc_id, const FieldTermPositions& field_term_positions);
        void remove_document(int doc_id);

        // O(1) TermId / FieldId / ListId indexed accessors for hot scoring paths.
        TermId find_term_id(std::string_view term) const { return terms.find(term); }
        std::size_t document_frequency_of(TermId id) const { return terms.document_frequency(id); }
        std::string_view term_text(TermId id) const { return terms.text_of(id); }
        std::uint32_t field_id_of(ListId list) const { return lists.field_of(list); }
        std::string_view field_name_of_id(std::uint32_t field) const { return fields[field].name; }
        std::string_view field_name_of(ListId list) const { return fields[lists.field_of(list)].name; }
        std::size_t field_count() const { return name_order.size(); }
        std::uint32_t field_id_at(std::size_t rank) const { return name_order[rank]; }
        std::string_view field_name_at(std::size_t rank) const { return fields[name_order[rank]].name; }
        std::span<const int> field_lengths_of(std::uint32_t field) const { return fields[field].lengths; }
        double average_field_length_of(std::uint32_t field) const {
            return fields[field].documents == 0
                       ? 0.0
                       : static_cast<double>(fields[field].total_length) / fields[field].documents;
        }
        Postings postings_of(ListId list) const { return lists.postings(list); }
        PostingList posting_list_of(ListId list) const { return lists.posting_list(list); }
        ListId find_list_id(std::string_view field, std::string_view term) const { return find_list(field, term); }
        ListId field_list_for_id(TermId id, std::uint32_t field) const { return list_of(id, field); }
        ListId field_list_for_id(TermId id, std::string_view field) const {
            const std::optional<std::uint32_t> number = field_id(field);
            return number ? list_of(id, *number) : PostingStore::none;
        }
        std::optional<std::uint32_t> find_field_id(std::string_view field) const { return field_id(field); }
        void field_lists_for_id_into(TermId id, std::vector<ListId>& out) const;

        template <typename Visit>
        void for_each_prefix_term(std::string_view prefix, std::optional<std::string_view> field, bool skip_exact,
                                  Visit&& visit) const {
            if (field) {
                const std::optional<std::uint32_t> number = field_id(*field);
                if (!number) {
                    return;
                }
                terms.for_each_with_prefix_id(prefix, skip_exact, [&](TermId id) {
                    const ListId list = list_of(id, *number);
                    if (list != PostingStore::none) {
                        const std::size_t df = lists.size_of(list);
                        if (df > 0) {
                            visit(id, df);
                        }
                    }
                });
                return;
            }
            terms.for_each_with_prefix_id(prefix, skip_exact, [&](TermId id) {
                const std::size_t df = terms.document_frequency(id);
                if (df > 0) {
                    visit(id, df);
                }
            });
        }

        template <typename Visit>
        void for_each_fuzzy_id(std::string_view term, std::size_t max_distance, Visit&& visit) const {
            terms.for_each_fuzzy_id(term, max_distance, [&](TermId id, std::size_t dist) {
                visit(id, dist, static_cast<std::size_t>(terms.document_frequency(id)));
            });
        }

        std::size_t get_document_frequency(std::string_view term) const;
        std::optional<Postings> get_postings(std::string_view field, std::string_view term) const;
        std::optional<PostingList> get_posting_list(std::string_view field, std::string_view term) const;
        std::vector<std::string_view> field_names() const;
        // In ascending order of field name.
        std::vector<FieldPostings> get_field_postings(std::string_view term) const;
        std::vector<TermPostings> terms_with_prefix(std::string_view prefix) const;
        std::vector<TermPostings> terms_with_prefix(std::string_view field, std::string_view prefix) const;

        std::vector<FuzzyMatch> fuzzy_terms(std::string_view term, std::size_t max_distance) const {
            return terms.fuzzy(term, max_distance);
        }

        std::uint64_t state() const { return stamp.value; }
        int get_total_documents() const { return total_documents; }
        int get_field_documents(std::string_view field) const;
        int get_field_length(std::string_view field, int doc_id) const;
        std::span<const int> get_field_lengths(std::string_view field) const;
        double get_average_field_length(std::string_view field) const;
        std::size_t get_unique_terms_count() const { return terms.size(); }
        IndexMemory memory_usage() const;
        void memory_stats(MemoryStats& out) const;

        void write(ByteWriter& writer) const;
        static InvertedIndex read(ByteReader& reader, const FileIds& ids, std::size_t documents, Positions positions);
};
