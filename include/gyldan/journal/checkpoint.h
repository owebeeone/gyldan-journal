#pragma once
#include <gyldan/journal/format.h>

namespace gyldan::journal::detail {
struct Headers {
    catalog::CommonHeader common;
    JournalHeader journal;
    catalog::HeaderLayout layout;
    base::ByteOffset data;
};

inline HeaderFault translate(catalog::HeaderCheck check) {
    switch (check) {
    case catalog::HeaderCheck::not_ours:
        return HeaderFault::not_gyldan;
    case catalog::HeaderCheck::cut_short:
        return HeaderFault::cut_short;
    case catalog::HeaderCheck::unknown_major:
        return HeaderFault::unknown_major;
    case catalog::HeaderCheck::bad_checksum:
        return HeaderFault::bad_checksum;
    case catalog::HeaderCheck::nil_identity:
        return HeaderFault::nil_identity;
    case catalog::HeaderCheck::unused_not_zero:
        return HeaderFault::unused_not_zero;
    case catalog::HeaderCheck::unknown_kind:
        return HeaderFault::not_a_journal;
    case catalog::HeaderCheck::bad_length:
        return HeaderFault::bad_length;
    default:
        return HeaderFault::common_header;
    }
}

template <files::File File> Headers read_headers(const File &file) {
    const auto readers = kind_readers();
    auto bytes = file.read(base::ByteOffset::zero(), catalog::fixed_prefix_size());
    // Only use the bounded prefix's declarations after signature/major/bounds
    // checks performed by the public Catalog codec. No private Catalog API.
    auto decoded = catalog::read_header(bytes, readers.registry());
    if (decoded.check != catalog::HeaderCheck::cut_short) {
        throw JournalRefused(translate(decoded.check), decoded.check, decoded.detail);
    }
    if (bytes.size() < 32) {
        throw JournalRefused(HeaderFault::cut_short, decoded.check, decoded.detail);
    }
    const auto total = get(bytes, 20, 4);
    const auto common = get(bytes, 24, 4);
    if (total > raw(catalog::largest_header()) || common < raw(catalog::smallest_common_header()) ||
        common > total || total % 8 != 0 || common % 8 != 0) {
        throw JournalRefused(HeaderFault::bad_length);
    }
    auto rest = file.read(base::ByteOffset::at(32), base::ByteCount::bytes(total - 32));
    base::append(bytes, rest);
    decoded = catalog::read_header(bytes, readers.registry());
    if (decoded.check != catalog::HeaderCheck::good) {
        throw JournalRefused(translate(decoded.check), decoded.check, decoded.detail);
    }
    const auto &header = *decoded.header;
    if (header.kind != catalog::FileKind::journal() ||
        (header.role != catalog::FileRole::root_journal &&
         header.role != catalog::FileRole::unit_journal)) {
        throw JournalRefused(HeaderFault::not_a_journal);
    }
    const auto start = static_cast<std::size_t>(raw(decoded.layout->kind.from));
    auto journal =
        decode_header(base::ByteView(bytes).subspan(
                          start, static_cast<std::size_t>(raw(decoded.layout->kind.count))),
                      header.version.minor);
    return {header, journal, *decoded.layout,
            decoded.layout->body + base::ByteCount::bytes(slots_size)};
}

inline JournalPosition initial_position(const Headers &headers) {
    return PositionAccess::make(headers.common.file, headers.data, headers.journal.first_frame,
                                headers.data, headers.journal.first_frame, headers.data);
}

inline void validate_position(const Headers &headers, const JournalPosition &position) {
    if (PositionAccess::file(position) != headers.common.file) {
        throw InvalidPosition(PositionFault::wrong_file);
    }
    if (PositionAccess::end(position) < headers.data ||
        PositionAccess::resume(position) < headers.data ||
        PositionAccess::commit(position) < headers.data ||
        PositionAccess::next(position) < headers.journal.first_frame ||
        PositionAccess::resume_frame(position) < headers.journal.first_frame) {
        throw InvalidPosition(PositionFault::invalid_coordinate);
    }
}

struct Checkpoints {
    std::optional<Checkpoint> latest;
    bool trusted;
    std::optional<Checkpoint> older{};
};

template <files::File File> Checkpoints read_checkpoints(const File &file, const Headers &headers) {
    const auto bytes = file.read(headers.layout.body, base::ByteCount::bytes(slots_size));
    if (bytes.size() != slots_size) {
        return {{}, false};
    }
    auto a = decode_slot(base::ByteView(bytes).first(slot_size));
    auto b = decode_slot(base::ByteView(bytes).subspan(slot_size));
    if (!a || !b) {
        return {{}, false};
    }
    try {
        validate_position(headers, a->position);
        validate_position(headers, b->position);
    } catch (const InvalidPosition &) {
        return {{}, false};
    }
    const auto sa = raw(a->sequence), sb = raw(b->sequence);
    for (const auto *item : {&*a, &*b}) {
        if (!item->transaction) {
            if (raw(item->sequence) != 0 || item->position != initial_position(headers)) {
                return {{}, false};
            }
        } else if (raw(item->sequence) == 0 ||
                   PositionAccess::commit(item->position) >= PositionAccess::end(item->position) ||
                   PositionAccess::next(item->position) <= headers.journal.first_frame) {
            return {{}, false};
        }
    }
    const bool initial = sa == 0 && sb == 0 && a->position == initial_position(headers) &&
                         b->position == a->position && !a->transaction && !b->transaction;
    if (!initial && (sa % 2 != 0 || sb % 2 != 1 || (sa > sb ? sa - sb : sb - sa) != 1)) {
        return {{}, false};
    }
    const auto &latest = sa > sb ? *a : *b;
    const auto &older = sa > sb ? *b : *a;
    if (!initial &&
        (PositionAccess::end(older.position) >= PositionAccess::end(latest.position) ||
         PositionAccess::next(older.position) >= PositionAccess::next(latest.position))) {
        return {{}, false};
    }
    return {latest, true, older};
}

template <files::File File>
std::optional<ChunkCount>
validate_checkpoint_references(const File &file, const Headers &headers,
                               const Checkpoint &checkpoint,
                               const std::optional<JournalPosition> &admitted_prefix = {}) {
    const auto length = base::ByteOffset::at(raw(file.length()));
    const auto &p = checkpoint.position;
    if (PositionAccess::end(p) > length) {
        throw JournalDamaged(Found::protected_data_missing, p);
    }
    if (!checkpoint.transaction) {
        if (p != initial_position(headers) || raw(checkpoint.sequence) != 0) {
            throw JournalRecoveryRefused(RecoveryFault::untrusted_commit_boundary);
        }
        return {};
    }
    if (raw(checkpoint.sequence) == 0 || PositionAccess::commit(p) >= PositionAccess::end(p)) {
        throw JournalRecoveryRefused(RecoveryFault::untrusted_commit_boundary);
    }
    // Explicit suffix recovery has independent prefix admission. Preserve that
    // prefix without reading obsolete frames; a later claim still needs its
    // complete commit and any resume anchor in the required suffix.
    if (admitted_prefix && PositionAccess::end(p) <= PositionAccess::end(*admitted_prefix)) {
        return {};
    }
    if (admitted_prefix && PositionAccess::commit(p) < PositionAccess::end(*admitted_prefix)) {
        throw JournalRecoveryRefused(RecoveryFault::untrusted_commit_boundary);
    }
    const auto frame = read_frame(file, PositionAccess::commit(p), PositionAccess::end(p));
    if (!frame.number || frame.next != PositionAccess::end(p) ||
        next(*frame.number) != PositionAccess::next(p)) {
        throw JournalDamaged(frame.number ? Found::frame_out_of_sequence : frame.found, p);
    }
    const auto chunk = decode_chunk_view(frame.payload);
    if (!chunk || chunk->kind != ChunkKind::commit ||
        chunk->transaction != *checkpoint.transaction) {
        throw JournalDamaged(Found::not_a_chunk, p);
    }
    if (raw(chunk->index) != raw(chunk->records_chunks)) {
        throw JournalDamaged(Found::commit_mismatch, p);
    }
    if (PositionAccess::resume(p) < PositionAccess::end(p) &&
        (!admitted_prefix || PositionAccess::resume(p) >= PositionAccess::end(*admitted_prefix))) {
        const auto anchor = read_frame(file, PositionAccess::resume(p), PositionAccess::end(p));
        if (!anchor.number || *anchor.number != PositionAccess::resume_frame(p)) {
            throw JournalDamaged(anchor.number ? Found::frame_out_of_sequence : anchor.found, p);
        }
    } else if (PositionAccess::resume(p) == PositionAccess::end(p) &&
               PositionAccess::resume_frame(p) != PositionAccess::next(p)) {
        throw JournalRecoveryRefused(RecoveryFault::untrusted_commit_boundary);
    }
    return chunk->records_chunks;
}
} // namespace gyldan::journal::detail

namespace gyldan::journal {
// Inspect immutable header words without opening checkpoints or reading frames.
template <files::File File>
std::pair<catalog::CommonHeader, JournalHeader> inspect_header(const File &file) {
    auto headers = detail::read_headers(file);
    return {std::move(headers.common), headers.journal};
}
} // namespace gyldan::journal
