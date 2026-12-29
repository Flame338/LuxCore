#include "InvertedIndex.h"

#include "ByteIO.h"
#include "DocumentStore.h"
#include "ListIdGaps.h"

#include <algorithm>
#include <climits>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <utility>

namespace {

struct ReadList {
    std::vector<std::uint32_t> docs;
    std::vector<std::uint32_t> frequencies;
    std::vector<std::uint32_t> positions;
};

void write_positions(ByteWriter& writer, const std::uint32_t* positions, std::size_t first, std::size_t frequency) {
    std::uint32_t last = 0;
    const std::size_t end = first + frequency;
    for (std::size_t p = first; p < end; p++) {
        writer.varint(positions[p] - last);
        last = positions[p];
    }
}

void read_posting_list(ByteReader& reader, const FileIds& ids, std::vector<long long>& lengths, bool positions,
                       std::string_view term, ReadList& list, std::vector<std::uint32_t>& offsets) {
    const std::size_t count = reader.count("posting count", 2);
    if (count == 0) {
        fail_format("term without postings");
    }
    list.docs.clear();
    list.frequencies.clear();
    list.positions.clear();
    list.docs.reserve(count);
    list.frequencies.reserve(count);
    offsets.clear();
    if (positions) {
        offsets.reserve(count);
    }
    std::size_t position_count = 0;

    AscendingIds file_ids(ids.limit(), "posting doc ids are not ascending", "posting refers to a missing document");
    for (std::size_t i = 0; i < count; i++) {
        const std::uint64_t file_id = file_ids.next(reader);
        const std::uint32_t doc_id = ids[file_id];
        if (doc_id == FileIds::missing) {
            fail_format("posting refers to a missing document");
        }

        const std::uint64_t packed = reader.varint();
        const std::uint64_t frequency = packed >> 1;
        if (frequency == 0 || frequency > INT_MAX) {
            fail_format("invalid term frequency");
        }

        if ((packed & 1) != 0) {
            if (frequency > reader.remaining()) {
                fail_format("term frequency " + std::to_string(frequency) + " does not fit in the remaining " +
                            std::to_string(reader.remaining()) + " bytes");
            }
            if (position_count + frequency >= PositionList::limit) {
                fail_format("too many positions in one posting list");
            }
            if (positions) {
                offsets.push_back(static_cast<std::uint32_t>(list.positions.size()));
            }
            position_count += frequency;
            std::uint64_t position = 0;
            for (std::uint64_t k = 0; k < frequency; k++) {
                position += reader.varint_at_most("position gap", UINT32_MAX);
                if (position > UINT32_MAX) {
                    fail_format("position is out of range");
                }
                if (positions) {
                    list.positions.push_back(static_cast<std::uint32_t>(position));
                }
            }
        } else if (positions) {
            throw MissingPositions("document " + std::to_string(file_id) +
                                   " was saved without positions for the term \"" + std::string(term) + "\"");
        }

        list.docs.push_back(doc_id);
        list.frequencies.push_back(static_cast<std::uint32_t>(frequency));
        lengths[static_cast<std::size_t>(doc_id)] += static_cast<long long>(frequency);
    }
}

}

void InvertedIndex::write(ByteWriter& writer) const {
    std::vector<TermId> ordered;
    ordered.reserve(terms.size());
    terms.for_each_with_prefix_id({}, false, [&ordered](TermId id) { ordered.push_back(id); });

    const std::uint64_t pos_bit = positioned() ? 1 : 0;
    writer.varint(name_order.size());
    for (const std::uint32_t field_number : name_order) {
        writer.string(fields[field_number].name);
        writer.varint(fields[field_number].terms);
        for (const TermId term : ordered) {
            const ListId id = list_of(term, field_number);
            if (id == PostingStore::none) {
                continue;
            }
            const PostingList list = lists.posting_list(id);
            const std::size_t count = list.postings.size();
            const bool has_positions = list.has_positions();
            const std::uint32_t* offsets = has_positions ? list.stored_positions->offsets.data() : nullptr;
            const std::uint32_t* positions = has_positions ? list.stored_positions->positions.data() : nullptr;

            writer.string(terms.text_of(term));
            writer.varint(count);
            list.postings.for_each_run(0, count, [&](const std::uint32_t* docs, const auto& freqs, std::size_t len) {
                std::uint32_t previous = 0;
                for (std::size_t i = 0; i < len; i++) {
                    const std::uint32_t doc = docs[i];
                    writer.varint(doc - previous);
                    previous = doc;
                    const std::uint64_t frequency = static_cast<std::uint64_t>(freqs[i]);
                    writer.varint((frequency << 1) | pos_bit);
                    if (has_positions) {
                        write_positions(writer, positions, offsets[i], static_cast<std::size_t>(frequency));
                    }
                }
            });
        }
    }
}

InvertedIndex InvertedIndex::read(ByteReader& reader, const FileIds& ids, std::size_t documents, Positions positions) {
    InvertedIndex result(positions);
    const std::size_t id_limit = documents;
    std::vector<long long> lengths(id_limit, 0);
    ReadList read;
    std::vector<std::uint32_t> offsets;

    const std::size_t field_count = reader.count("field count", 3);
    for (std::size_t f = 0; f < field_count; f++) {
        const std::string_view name = reader.string("field name length");
        if (result.field_id(name)) {
            fail_format("duplicate field " + std::string(name));
        }
        const std::uint32_t field_number = result.field_for(name);
        result.fields[field_number].lengths.assign(id_limit, 0);

        const std::size_t term_count = reader.count("term count", 4);
        if (term_count == 0) {
            fail_format("field without terms");
        }
        const std::size_t text_bytes = std::min(reader.remaining(), result.terms.size() * 8 + term_count * 8);
        result.terms.reserve(result.terms.size() + term_count, text_bytes);
        result.lists.reserve(result.lists.size() + term_count);
        std::string_view previous;
        for (std::size_t t = 0; t < term_count; t++) {
            const std::string_view term = reader.string("term length");
            if (t > 0 && !(previous < term)) {
                fail_format("terms are not in ascending order");
            }
            previous = term;
            read_posting_list(reader, ids, lengths, result.positioned(), term, read, offsets);

            const TermId id = result.terms.intern(term);
            const ListId list = result.list_for(id, field_number);
            std::uint32_t added = static_cast<std::uint32_t>(read.docs.size());
            if (result.lists.next_of(list) != PostingStore::none) {
                for (const std::uint32_t doc : read.docs) {
                    added -= result.in_another_list(id, list, static_cast<int>(doc)) ? 1 : 0;
                }
            }
            result.terms.document_frequency(id) += added;
            PositionList pos_list;
            if (!offsets.empty()) {
                pos_list.offsets.assign(offsets.begin(), offsets.end());
                pos_list.positions.assign(read.positions.begin(), read.positions.end());
            }
            result.lists.assign(list, read.docs, read.frequencies, std::move(pos_list));
        }

        FieldIndex& field_index = result.fields[field_number];
        for (std::size_t doc = 0; doc < id_limit; doc++) {
            if (lengths[doc] == 0) {
                continue;
            }
            if (lengths[doc] > INT_MAX) {
                fail_format("field length is out of range");
            }
            const int length = static_cast<int>(lengths[doc]);
            field_index.lengths[doc] = length;
            field_index.total_length += length;
            field_index.documents++;
            lengths[doc] = 0;
        }
    }

    // Lists were created in ascending id order, so walking them in that order
    // gives every document its list ids ascending.
    const ListId list_count = static_cast<ListId>(result.lists.size());
    std::vector<std::uint64_t> encoded_size(id_limit, 0);
    std::vector<ListId> last_list(id_limit, 0);
    for (ListId list = 0; list < list_count; list++) {
        for (const std::uint32_t doc : result.lists.postings(list).doc_ids()) {
            encoded_size[doc] += list_gap_size(list - last_list[doc]);
            last_list[doc] = list;
        }
    }
    result.doc_list_spans.reserve(id_limit);
    std::uint64_t total = 0;
    for (std::size_t doc = 0; doc < id_limit; doc++) {
        const std::uint64_t size = encoded_size[doc];
        if (size > UINT32_MAX) {
            fail_format("document posting list index is out of range");
        }
        result.doc_list_spans.push_back(DocListSpan{size == 0 ? 0 : total, static_cast<std::uint32_t>(size)});
        encoded_size[doc] = total;
        total += size;
        last_list[doc] = 0;
    }
    result.total_documents = static_cast<int>(documents);
    result.doc_list_dead = 0;
    result.doc_list_bytes.resize(static_cast<std::size_t>(total));
    char* const base = result.doc_list_bytes.data();
    for (ListId list = 0; list < list_count; list++) {
        for (const std::uint32_t doc : result.lists.postings(list).doc_ids()) {
            encoded_size[doc] = static_cast<std::uint64_t>(
                write_list_gap(base + encoded_size[doc], list - last_list[doc]) - base);
            last_list[doc] = list;
        }
    }
    return result;
}
