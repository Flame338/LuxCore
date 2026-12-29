#include "Indexer.h"

#include "ByteIO.h"

#include <cstdint>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace {

constexpr std::uint32_t format_magic = 0x4358554C;
constexpr std::uint32_t format_version = 2;
constexpr std::uint32_t unchecked_format_version = 1;
constexpr std::size_t header_size = 24;
constexpr std::size_t unchecked_header_size = 16;

Positions positions_of(IndexOptions options) {
    return options.positions ? Positions::On : Positions::Off;
}

template <typename BaseEntry>
std::size_t base_slot(std::vector<BaseEntry>& bases, std::string_view name) {
    for (std::size_t i = 0; i < bases.size(); i++) {
        if (bases[i].name == name) {
            return i;
        }
    }
    bases.push_back({std::string(name), 0});
    return bases.size() - 1;
}

template <typename BaseEntry>
void prepare_field_into(const Analyzer& analyzer, DocumentTermsBuilder& builder, std::string& term_buf,
                        std::vector<BaseEntry>& bases, Document& stored, std::string_view name, std::string_view value,
                        FieldOptions options) {
    if (options.indexed) {
        const std::size_t at = base_slot(bases, name);
        const std::uint32_t base = bases[at].next;
        if (options.analyzed) {
            std::uint32_t end = base;
            std::size_t slot = 0;
            bool started = false;
            analyzer.each_term(value, term_buf,
                               [&](std::string_view word, std::size_t position, std::size_t, std::size_t) {
                                   if (!started) {
                                       slot = builder.field(name);
                                       started = true;
                                   }
                                   const std::uint32_t pos = base + static_cast<std::uint32_t>(position);
                                   builder.add(slot, word, pos);
                                   end = pos + 2;
                               });
            bases[at].next = end;
        } else if (!value.empty()) {
            builder.add(builder.field(name), value, base);
            bases[at].next = base + 2;
        }
    }
    if (options.stored) {
        stored.add({std::string(name), std::string(value), options});
    }
}

}

Indexer::Indexer(const std::string& stop_words_path, IndexOptions options)
    : analyzer(make_standard_analyzer(stop_words_path)), inverted_index(positions_of(options)),
      scratch_builder(options.positions) {}

IndexClocks& index_clocks() {
    static IndexClocks clocks;
    return clocks;
}

PreparedDocument Indexer::prepare(std::span<const FieldText> fields) const {
    auto timed = index_clocks().analyze.time();
    PreparedDocument prepared;
    DocumentTermsBuilder builder(inverted_index.positioned());
    std::string term_buf;
    std::vector<NextPosition> bases;
    for (const FieldText& field : fields) {
        prepare_field_into(analyzer, builder, term_buf, bases, prepared.stored, field.name, field.value,
                           field.options);
    }
    prepared.terms = builder.finish();
    return prepared;
}

PreparedDocument Indexer::prepare(const Document& document) const {
    std::vector<FieldText> fields;
    fields.reserve(document.get_fields().size());
    for (const Field& field : document.get_fields()) {
        fields.push_back({field.name, field.value, field.options});
    }
    return prepare(fields);
}

PreparedDocument Indexer::prepare_reusing(const Document& document) {
    auto timed = index_clocks().analyze.time();
    scratch_builder.reset();
    if (scratch_bases.size() > 64) {
        scratch_bases.clear();
    } else {
        for (NextPosition& entry : scratch_bases) {
            entry.next = 0;
        }
    }
    PreparedDocument prepared;
    for (const Field& field : document.get_fields()) {
        prepare_field_into(analyzer, scratch_builder, scratch_term, scratch_bases, prepared.stored, field.name,
                           field.value, field.options);
    }
    prepared.terms = scratch_builder.finish();
    return prepared;
}

int Indexer::insert(const PreparedDocument& prepared) {
    IndexClocks& clocks = index_clocks();
    const int id = [&] {
        auto timed = clocks.store.time();
        return doc_store.add(prepared.stored);
    }();
    auto timed = clocks.invert.time();
    inverted_index.add_document(id, prepared.terms);
    return id;
}

void Indexer::overwrite(int id, const PreparedDocument& prepared) {
    doc_store.replace(id, prepared.stored);
    inverted_index.add_document(id, prepared.terms);
}

int Indexer::add_prepared(const std::string& key, const PreparedDocument& prepared) {
    if (key.empty()) {
        throw std::invalid_argument("Indexer::add_document: empty key");
    }
    if (!inverted_index.accepts(prepared.terms)) {
        throw std::invalid_argument("Indexer::add_prepared: the document was prepared with a different positions setting");
    }
    const std::optional<int> existing = [&] {
        auto timed = index_clocks().keys.time();
        return doc_keys.find(key);
    }();
    if (existing) {
        overwrite(*existing, prepared);
        return *existing;
    }
    const int id = insert(prepared);
    auto timed = index_clocks().keys.time();
    doc_keys.bind(key, id);
    return id;
}

int Indexer::add_document(const Document& document) {
    return insert(prepare_reusing(document));
}

int Indexer::add_document(const std::string& key, const Document& document) {
    return add_prepared(key, prepare_reusing(document));
}

bool Indexer::update_document(int id, const Document& document) {
    if (!doc_store.contains(id)) {
        return false;
    }
    overwrite(id, prepare_reusing(document));
    return true;
}

bool Indexer::remove_document(int id) {
    if (!doc_store.remove(id)) {
        return false;
    }
    inverted_index.remove_document(id);
    doc_keys.unbind(id);
    return true;
}

bool Indexer::remove_document(const std::string& key) {
    const std::optional<int> id = doc_keys.find(key);
    return id && remove_document(*id);
}

void Indexer::serialize(ByteSink& sink) const {
    ByteWriter writer(sink);
    writer.u32(format_magic);
    writer.u32(format_version);
    writer.u64(0);
    writer.u64(analyzer.fingerprint());
    doc_store.write(writer);
    doc_keys.write(writer);
    inverted_index.write(writer);
    writer.flush();

    ByteWriter body_size;
    body_size.u64(writer.size() - header_size);
    sink.overwrite(8, body_size.bytes());
}

std::string Indexer::serialize() const {
    StringSink sink;
    serialize(sink);
    return std::move(sink.bytes);
}

Indexer Indexer::deserialize(std::string_view data, const std::string& stop_words_path, IndexOptions options) {
    ByteReader reader(data);
    if (data.size() < 8) {
        fail_format("file is too short to be a LuxCore index");
    }
    if (reader.u32() != format_magic) {
        fail_format("bad magic number, this is not a LuxCore index");
    }
    const std::uint32_t version = reader.u32();
    if (version != format_version && version != unchecked_format_version) {
        fail_format("unsupported format version " + std::to_string(version) + ", this build reads versions " +
                    std::to_string(unchecked_format_version) + " and " + std::to_string(format_version));
    }
    if (data.size() < (version == format_version ? header_size : unchecked_header_size)) {
        fail_format("file is truncated inside the header");
    }
    const std::uint64_t body_size = reader.u64();
    Indexer indexer(stop_words_path, options);
    if (version == format_version && reader.u64() != indexer.analyzer.fingerprint()) {
        fail_format("the index was built with a different analyzer, from another stop word file or a library "
                    "version that tokenizes or folds text differently. Rebuild it from the source documents");
    }
    if (body_size != reader.remaining()) {
        fail_format("file is truncated or has trailing bytes, the header declares " + std::to_string(body_size) +
                    " bytes of content and the file holds " + std::to_string(reader.remaining()));
    }

    FileIds ids;
    indexer.doc_store = DocumentStore::read(reader, ids);
    indexer.doc_keys = DocumentKeys::read(reader, ids);
    indexer.inverted_index =
        InvertedIndex::read(reader, ids, indexer.doc_store.size(), positions_of(options));
    if (!reader.at_end()) {
        fail_format("unexpected bytes after the index");
    }
    return indexer;
}

MemoryStats Indexer::memory_stats() const {
    MemoryStats stats;
    doc_store.memory_stats(stats);
    doc_keys.memory_stats(stats);
    inverted_index.memory_stats(stats);
    return stats;
}
