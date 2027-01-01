#pragma once
#include <algorithm>
#include <gyldan/journal/types.h>

namespace gyldan::journal {
inline base::Bytes encode_header(const JournalHeader &header) {
    using namespace detail;
    if ((raw(header.place) == 0) != !header.previous_file) {
        throw JournalRefused(HeaderFault::bad_chain);
    }
    if (raw(header.frames) != 1) {
        throw JournalRefused(HeaderFault::unknown_frame_format);
    }
    base::Bytes bytes(kind_size, 0);
    put(bytes, 0, 8, raw(header.place));
    put(bytes, 8, 8, raw(header.first_frame));
    if (header.previous_file) {
        put_uuid(bytes, 16, header.previous_file->uuid());
    }
    put(bytes, 32, 4, raw(header.frames));
    put(bytes, 36, 4, raw(header.records));
    put(bytes, 60, 4, raw(base::Crc32c::of(base::ByteView(bytes).first(60))));
    return bytes;
}

inline JournalHeader decode_header(base::ByteView bytes,
                                   catalog::MinorVersion minor = catalog::MinorVersion::of(0)) {
    using namespace detail;
    if (bytes.size() < kind_size) {
        throw JournalRefused(HeaderFault::cut_short);
    }
    if (bytes.size() % 8 != 0 || bytes.size() > raw(catalog::largest_header())) {
        throw JournalRefused(HeaderFault::bad_length);
    }
    if (get(bytes, bytes.size() - 4, 4) != raw(base::Crc32c::of(bytes.first(bytes.size() - 4)))) {
        throw JournalRefused(HeaderFault::bad_checksum);
    }
    if (raw(minor) == 0 && !zeroes(bytes.subspan(40, bytes.size() - 44))) {
        throw JournalRefused(HeaderFault::unused_not_zero);
    }
    if (get(bytes, 32, 4) != 1) {
        throw JournalRefused(HeaderFault::unknown_frame_format);
    }
    const auto previous = uuid_at(bytes, 16);
    JournalHeader header{
        ChainPlace::of(get(bytes, 0, 8)), FrameNumber::of(get(bytes, 8, 8)),
        previous.is_nil() ? std::nullopt : std::optional(catalog::FileId::from_uuid(previous)),
        FrameFormat::of(1), RecordEncoding::of(static_cast<std::uint32_t>(get(bytes, 36, 4)))};
    if ((raw(header.place) == 0) != !header.previous_file) {
        throw JournalRefused(HeaderFault::bad_chain);
    }
    return header;
}

inline catalog::KindDescriptor kind_descriptor() {
    return {catalog::FileKind::journal(),
            format_version.major,
            base::ByteCount::bytes(detail::kind_size),
            catalog::largest_header(),
            {catalog::FileRole::root_journal, catalog::FileRole::unit_journal}};
}

inline catalog::KindMetadata read_kind(const catalog::CommonHeader &common, base::ByteView bytes) {
    try {
        static_cast<void>(decode_header(bytes, common.version.minor));
    } catch (const JournalRefused &error) {
        const bool unsupported = error.fault() == HeaderFault::unknown_frame_format;
        return {unsupported ? catalog::KindCheck::unsupported : catalog::KindCheck::damaged,
                catalog::KindProblem{
                    unsupported ? catalog::KindIssue::unsupported_version
                                : catalog::KindIssue::other_damage,
                    catalog::KindDiagnosticCode::of(static_cast<std::uint64_t>(error.fault())),
                    {}},
                {},
                {}};
    }
    return {catalog::KindCheck::good, {}, catalog::Lifetime::written, {}};
}

inline catalog::KindReaders kind_readers() {
    catalog::KindReaders readers;
    readers.add(kind_descriptor(), read_kind);
    return readers;
}

struct Chunk {
    TransactionId transaction;
    ChunkIndex index;
    ChunkKind kind;
    std::vector<base::Bytes> records;
    ChunkCount records_chunks = ChunkCount::of(0);
    base::Bytes commit_body;
};

namespace detail {
inline base::Bytes chunk_prefix(TransactionId id, ChunkIndex index, ChunkKind kind,
                                std::size_t size) {
    base::Bytes bytes(size, 0);
    put_uuid(bytes, 0, id.uuid());
    put(bytes, 16, 4, raw(index));
    bytes[20] = static_cast<std::uint8_t>(kind);
    return bytes;
}

template <class Range>
inline base::Bytes encode_record_range(TransactionId id, ChunkIndex index, const Range &records) {
    std::size_t size = chunk_header + 4;
    for (const auto &record : records) {
        if (size > payload_limit - 4 || record.size() > payload_limit - size - 4) {
            throw TooLarge(Oversize::record);
        }
        size += 4 + record.size();
    }
    if (records.size() > (payload_limit - chunk_header - 4) / 4) {
        throw TooLarge(Oversize::record);
    }
    auto bytes = chunk_prefix(id, index, ChunkKind::records, size);
    put(bytes, 24, 4, records.size());
    std::size_t at = 28;
    for (const auto &record : records) {
        put(bytes, at, 4, record.size());
        at += 4;
        std::copy(record.begin(), record.end(), bytes.begin() + static_cast<std::ptrdiff_t>(at));
        at += record.size();
    }
    return bytes;
}
} // namespace detail

inline base::Bytes encode_records(TransactionId id, ChunkIndex index,
                                  const std::vector<base::Bytes> &records) {
    return detail::encode_record_range(id, index, records);
}

inline base::Bytes encode_commit(TransactionId id, ChunkIndex index, ChunkCount count,
                                 base::ByteView body) {
    using namespace detail;
    if (body.size() > payload_limit - 32) {
        throw TooLarge(Oversize::commit_body);
    }
    auto bytes = chunk_prefix(id, index, ChunkKind::commit, 32 + body.size());
    put(bytes, 24, 4, raw(count));
    put(bytes, 28, 4, body.size());
    std::copy(body.begin(), body.end(), bytes.begin() + 32);
    return bytes;
}

inline base::Bytes encode_abort(TransactionId id, ChunkIndex index) {
    return detail::chunk_prefix(id, index, ChunkKind::abort, detail::chunk_header);
}

namespace detail {
struct ChunkView {
    TransactionId transaction;
    ChunkIndex index;
    ChunkKind kind;
    ChunkCount records_chunks = ChunkCount::of(0);
    std::size_t record_count = 0;
    base::ByteView body{};

    std::size_t pending_record_charge() const {
        return body.size() + (pending_record_overhead - 4) * record_count;
    }

    // Only called on a records body that decode_chunk_view validated.
    template <class Visitor> void visit_records(Visitor &&visit) const {
        std::size_t at = 0;
        for (std::size_t n = 0; n < record_count; ++n) {
            const auto size = static_cast<std::size_t>(get(body, at, 4));
            at += 4;
            const auto bytes = body.subspan(at, size);
            visit(bytes);
            at += size;
        }
    }

    void append_records(std::vector<base::Bytes> &records) const {
        const auto required = records.size() + record_count;
        if (required > records.capacity()) {
            records.reserve(std::max(required, records.capacity() * 2));
        }
        visit_records(
            [&](base::ByteView bytes) { records.emplace_back(bytes.begin(), bytes.end()); });
    }
};

inline std::optional<ChunkView> decode_chunk_view(base::ByteView bytes) {
    if (bytes.size() < chunk_header || bytes.size() > payload_limit ||
        !zeroes(bytes.subspan(21, 3)) || bytes[20] < 1 || bytes[20] > 3) {
        return {};
    }
    ChunkView chunk{TransactionId::from_uuid(uuid_at(bytes, 0)),
                    ChunkIndex::of(static_cast<std::uint32_t>(get(bytes, 16, 4))),
                    static_cast<ChunkKind>(bytes[20])};
    if (chunk.kind == ChunkKind::abort) {
        return bytes.size() == chunk_header ? std::optional(chunk) : std::nullopt;
    }
    if (bytes.size() < 28) {
        return {};
    }
    if (chunk.kind == ChunkKind::commit) {
        if (bytes.size() < 32 || get(bytes, 28, 4) != bytes.size() - 32) {
            return {};
        }
        chunk.records_chunks = ChunkCount::of(static_cast<std::uint32_t>(get(bytes, 24, 4)));
        chunk.body = bytes.subspan(32);
        return chunk;
    }
    const auto count = static_cast<std::size_t>(get(bytes, 24, 4));
    if (count > (bytes.size() - 28) / 4) {
        return {};
    }
    std::size_t at = 28;
    for (std::size_t n = 0; n < count; ++n) {
        if (bytes.size() - at < 4) {
            return {};
        }
        const auto size = static_cast<std::size_t>(get(bytes, at, 4));
        at += 4;
        if (size > bytes.size() - at) {
            return {};
        }
        at += size;
    }
    chunk.record_count = count;
    chunk.body = bytes.subspan(28);
    return at == bytes.size() ? std::optional(chunk) : std::nullopt;
}
} // namespace detail

inline std::optional<Chunk> decode_chunk(base::ByteView bytes) {
    const auto view = detail::decode_chunk_view(bytes);
    if (!view) {
        return {};
    }
    Chunk chunk{view->transaction, view->index, view->kind, {}, view->records_chunks, {}};
    if (chunk.kind == ChunkKind::records) {
        view->append_records(chunk.records);
    } else if (chunk.kind == ChunkKind::commit) {
        chunk.commit_body.assign(view->body.begin(), view->body.end());
    }
    return chunk;
}

inline base::Bytes encode_frame(FrameNumber number, base::ByteView payload) {
    using namespace detail;
    if (payload.size() > payload_limit) {
        throw TooLarge(Oversize::record);
    }
    base::Bytes bytes(aligned(frame_header + payload.size()), 0);
    std::copy(marker.begin(), marker.end(), bytes.begin());
    put(bytes, 4, 4, payload.size());
    put(bytes, 8, 8, raw(number));
    std::copy(payload.begin(), payload.end(), bytes.begin() + frame_header);
    put(bytes, 16, 4,
        raw(base::Crc32c::of(base::ByteView(bytes).first(frame_header + payload.size()))));
    return bytes;
}

struct FrameRead {
    Found found;
    std::optional<FrameNumber> number;
    base::Bytes payload;
    base::ByteOffset next;
};

template <files::File File>
FrameRead read_frame(const File &file, base::ByteOffset at, base::ByteOffset limit) {
    using namespace detail;
    auto fail = [&](Found found) { return FrameRead{found, {}, {}, at}; };
    if (at == limit) {
        return fail(Found::nothing);
    }
    if (at > limit || raw(limit) - raw(at) < frame_header) {
        return fail(Found::frame_cut_short);
    }
    auto header = file.read(at, base::ByteCount::bytes(frame_header));
    if (header.size() != frame_header) {
        return fail(Found::frame_cut_short);
    }
    if (!std::equal(marker.begin(), marker.end(), header.begin())) {
        return fail(Found::no_frame_marker);
    }
    const auto size = static_cast<std::size_t>(get(header, 4, 4));
    if (size > payload_limit) {
        return fail(Found::length_out_of_bounds);
    }
    const auto total = aligned(frame_header + size);
    if (total > raw(limit) - raw(at)) {
        return fail(Found::frame_cut_short);
    }
    auto rest = file.read(at + base::ByteCount::bytes(frame_header),
                          base::ByteCount::bytes(total - frame_header));
    if (rest.size() != total - frame_header) {
        return fail(Found::frame_cut_short);
    }
    const auto checksum = get(header, 16, 4);
    put(header, 16, 4, 0);
    base::Crc32c crc;
    crc.add(header);
    crc.add(base::ByteView(rest).first(size));
    if (raw(crc.value()) != checksum) {
        return fail(Found::bad_frame_checksum);
    }
    if (!zeroes(base::ByteView(header).subspan(20)) ||
        !zeroes(base::ByteView(rest).subspan(size))) {
        return fail(Found::bad_padding);
    }
    rest.resize(size);
    return {Found::nothing, FrameNumber::of(get(header, 8, 8)), std::move(rest),
            at + base::ByteCount::bytes(total)};
}

namespace detail {
struct Checkpoint {
    SlotSequence sequence;
    JournalPosition position;
    std::optional<TransactionId> transaction;
};

inline base::Bytes encode_slot(const Checkpoint &checkpoint) {
    base::Bytes bytes(slot_size, 0);
    constexpr std::string_view magic = "GYJEND01";
    std::copy(magic.begin(), magic.end(), bytes.begin());
    put(bytes, 8, 8, raw(checkpoint.sequence));
    put(bytes, 16, 4, checkpoint.transaction ? 1 : 0);
    const auto position = checkpoint.position.encode();
    std::copy(position.begin(), position.end(), bytes.begin() + 24);
    if (checkpoint.transaction) {
        put_uuid(bytes, 88, checkpoint.transaction->uuid());
    }
    put(bytes, 124, 4, raw(base::Crc32c::of(base::ByteView(bytes).first(124))));
    return bytes;
}

inline std::optional<Checkpoint> decode_slot(base::ByteView bytes) {
    constexpr std::string_view magic = "GYJEND01";
    if (bytes.size() != slot_size || !std::equal(magic.begin(), magic.end(), bytes.begin()) ||
        get(bytes, 124, 4) != raw(base::Crc32c::of(bytes.first(124))) || get(bytes, 16, 4) > 1 ||
        !zeroes(bytes.subspan(20, 4)) || !zeroes(bytes.subspan(104, 20))) {
        return {};
    }
    if (get(bytes, 16, 4) == 0 && !zeroes(bytes.subspan(88, 16))) {
        return {};
    }
    try {
        return Checkpoint{SlotSequence::of(get(bytes, 8, 8)),
                          JournalPosition::decode(bytes.subspan(24, position_size)),
                          get(bytes, 16, 4) == 0
                              ? std::nullopt
                              : std::optional(TransactionId::from_uuid(uuid_at(bytes, 88)))};
    } catch (const InvalidPosition &) {
        return {};
    }
}
} // namespace detail

template <class Traits>
catalog::Created
create_journal(catalog::Catalog<Traits> &catalog, const catalog::NamingContext &context,
               const catalog::CommonHeader &common, const JournalHeader &header = {}) {
    if (common.kind != catalog::FileKind::journal() ||
        (common.role != catalog::FileRole::root_journal &&
         common.role != catalog::FileRole::unit_journal)) {
        throw JournalRefused(HeaderFault::not_a_journal);
    }
    if (detail::raw(header.place) != 0 || header.previous_file) {
        throw JournalRefused(HeaderFault::bad_chain);
    }
    const auto kind = encode_header(header);
    return catalog.create_file(
        context, common, kind, [&](auto &file, const catalog::HeaderLayout &layout) {
            const auto start = layout.body + base::ByteCount::bytes(detail::slots_size);
            const auto position = detail::PositionAccess::make(
                common.file, start, header.first_frame, start, header.first_frame, start);
            const auto slot = detail::encode_slot({SlotSequence::of(0), position, {}});
            file.append(slot);
            file.append(slot);
        });
}
} // namespace gyldan::journal
