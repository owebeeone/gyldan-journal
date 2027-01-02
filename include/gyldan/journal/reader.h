#pragma once
#include <cassert>
#include <memory>
#include <type_traits>
#include <gyldan/journal/checkpoint.h>

namespace gyldan::journal {
enum class Protection { trusted, untrusted };
enum class OutcomeRetention { retain, discard };
template <class Traits> class JournalWriter;
template <files::File File> class JournalReader;

// An owned, full clean recovery capture. Only Reader can produce this proof;
// Writer consumes it while retaining the original physical file pin.
template <files::File File> class JournalRecoveryInput {
    template <files::File> friend class JournalReader;
    template <class> friend class JournalWriter;
    File pin_;
    files::PhysicalFile physical_;
    base::ByteOffset limit_;
    base::ByteOffset protected_end_;
    base::Checksum32 checksum_;
    detail::Headers headers_;
    detail::Checkpoint older_;
    detail::Checkpoint latest_;

    struct Suffix {
        detail::Checkpoint seed;
        base::Checksum32 headers;
        base::Checksum32 boundary;
    };

    std::optional<Suffix> suffix_;

    JournalRecoveryInput(File pin, files::PhysicalFile physical, base::ByteOffset limit,
                         base::ByteOffset protected_end, base::Checksum32 checksum,
                         detail::Headers headers, detail::Checkpoint older,
                         detail::Checkpoint latest, std::optional<Suffix> suffix = {})
        : pin_(std::move(pin)), physical_(physical), limit_(limit), protected_end_(protected_end),
          checksum_(checksum), headers_(std::move(headers)), older_(std::move(older)),
          latest_(std::move(latest)), suffix_(std::move(suffix)) {}

  public:
    JournalRecoveryInput(const JournalRecoveryInput &) = delete;
    JournalRecoveryInput &operator=(const JournalRecoveryInput &) = delete;
    JournalRecoveryInput(JournalRecoveryInput &&) = default;
    JournalRecoveryInput &operator=(JournalRecoveryInput &&) = default;

    const JournalHeader &header() const noexcept {
        return headers_.journal;
    }
};

namespace detail {
template <files::File File>
base::Checksum32 recovery_checksum(const File &file, base::ByteOffset limit,
                                   base::ByteOffset from = base::ByteOffset::zero()) {
    constexpr std::uint64_t capture_chunk = 64U << 10;
    base::Crc32c checksum;
    if (from > limit) {
        throw InvalidPosition(PositionFault::outside_file);
    }
    auto at = from;
    while (at < limit) {
        const auto count = base::ByteCount::bytes(std::min(capture_chunk, raw(limit) - raw(at)));
        const auto bytes = file.read(at, count);
        if (bytes.size() != raw(count)) {
            throw JournalRecoveryRefused(RecoveryFault::recovery_input_changed);
        }
        checksum.add(bytes);
        at = at + count;
    }
    return checksum.value();
}

struct Assembly {
    std::uint32_t next = 0;
    std::uint32_t count = 0;
    bool prior = false;
    base::ByteOffset first = base::ByteOffset::zero();
    std::size_t record_charge = 0;
    base::Crc32c record_crc;
    std::vector<base::Bytes> records;
};

struct ScanResult {
    JournalEnded ended;
    FrameNumber next;
    std::optional<JournalPosition> last_commit;
    std::optional<TransactionId> last_id;
    std::map<TransactionId, ChunkIndex> unfinished{};
};
enum class ScanMode { retain_payloads, discard_payloads };

struct DiscardOutcomes {
    void insert_or_assign(TransactionId, Outcome) {}

    void erase(TransactionId) {}
};

inline bool matches_commit(const ChunkView &chunk, const Assembly &assembly) {
    return raw(chunk.index) == assembly.next && raw(chunk.records_chunks) == assembly.count;
}

template <files::File File>
bool justified_commit_follows(const File &file, base::ByteOffset bad, base::ByteOffset limit,
                              const std::map<TransactionId, Assembly> &active,
                              const PendingLimits &limits, std::size_t pending_record_charge) {
    std::map<TransactionId, Assembly> possible;
    for (const auto &[id, state] : active) {
        Assembly statistics;
        statistics.next = state.next;
        statistics.count = state.count;
        statistics.prior = state.prior;
        statistics.record_charge = state.record_charge;
        possible.emplace(id, std::move(statistics));
    }
    auto forget = [&](auto entry) {
        pending_record_charge -= entry->second.record_charge;
        possible.erase(entry);
    };
    auto at = bad + base::ByteCount::bytes(8);
    while (at < limit) {
        auto frame = read_frame(file, at, limit);
        if (!frame.number) {
            at = at + base::ByteCount::bytes(8);
            continue;
        }
        auto chunk = decode_chunk_view(frame.payload);
        if (!chunk) {
            return true;
        } // Intrinsically malformed, checksummed data is not a torn write.
        auto found = possible.find(chunk->transaction);
        if (found == possible.end() && raw(chunk->index) == 0) {
            if (chunk->kind == ChunkKind::commit && raw(chunk->records_chunks) == 0) {
                return true;
            }
            if (chunk->kind == ChunkKind::records) {
                check_pending_transactions(possible.size(), limits);
                found = possible.emplace(chunk->transaction, Assembly{}).first;
            }
        }
        if (found != possible.end()) {
            auto &state = found->second;
            if (state.prior || raw(chunk->index) != state.next) {
                forget(found);
            } else if (chunk->kind == ChunkKind::commit) {
                if (matches_commit(*chunk, state)) {
                    return true;
                }
                forget(found);
            } else if (chunk->kind == ChunkKind::abort) {
                forget(found);
            } else if (state.next == std::numeric_limits<std::uint32_t>::max() ||
                       state.count == std::numeric_limits<std::uint32_t>::max()) {
                forget(found);
            } else {
                const auto added = chunk->pending_record_charge();
                pending_record_charge =
                    charge_pending_records(pending_record_charge, added, limits);
                state.record_charge += added;
                ++state.next;
                ++state.count;
            }
        }
        at = frame.next;
    }
    return false;
}

inline void add_record_frame(base::Crc32c &crc, base::ByteOffset at, const FrameRead &frame) {
    for (auto value : {raw(at), raw(*frame.number), static_cast<std::uint64_t>(frame.payload.size())}) {
        std::array<std::uint8_t, 8> bytes{};
        for (auto &byte : bytes) {
            byte = static_cast<std::uint8_t>(value);
            value >>= 8;
        }
        crc.add(bytes);
    }
    crc.add(frame.payload);
}

// Locations are produced only during a checked scan. Each cursor owns
// its own read-ahead window and shares the original physical file pin.
template <files::PinnableFile File, bool Diagnose> class RecordIndex {
    using Offset = base::ByteOffset;
    using Count = base::ByteCount;
    struct Empty {};
    struct Location {
        Offset at;
        std::uint32_t size;
        std::conditional_t<Diagnose, base::Checksum32, Empty> checksum;
    };
    File file_;
    Offset end_;
    std::vector<Location> locations_;

  public:
    RecordIndex(const File &file, Offset end) : file_(file.pin()), end_(end) {}

    void keep(Offset at, base::ByteView bytes) {
        const auto size = static_cast<std::uint32_t>(bytes.size());
        if constexpr (Diagnose) {
            base::Crc32c crc;
            crc.add(bytes);
            locations_.push_back({at, size, crc.value()});
        } else {
            locations_.push_back({at, size, {}});
        }
    }

    struct Window {
        Offset at = Offset::zero();
        base::Bytes bytes;
    };

    base::ByteView read(std::size_t index, Window &window) const {
        return read_location(locations_.at(index), window);
    }

    // Use only locations returned by located() on this immutable range.
    // The caller can page those locations independently of the file pin.
    base::ByteView read_at(Offset at, std::uint32_t size, Window &window) const
        requires (!Diagnose)
    {
        return read_location({at, size, {}}, window);
    }

  private:
    base::ByteView read_location(const Location &row, Window &window) const {
        const auto size = Count::bytes(row.size);
        // The validated scan and its directory must agree on the captured extent.
        assert(row.at <= end_ && size <= distance(row.at, end_));
        if (row.at < window.at ||
            row.at + size > window.at + Count::bytes(window.bytes.size())) {
            const auto amount = std::min(distance(row.at, end_),
                                         std::max(size, Count::bytes(64 * 1024)));
            auto bytes = file_.read(row.at, amount);
            if (bytes.size() != raw(amount)) {
                throw JournalRecoveryRefused(RecoveryFault::recovery_input_changed);
            }
            window = {row.at, std::move(bytes)};
        }
        const auto bytes = base::ByteView(window.bytes).subspan(
            static_cast<std::size_t>(raw(distance(window.at, row.at))), row.size);
        if constexpr (Diagnose) {
            base::Crc32c crc;
            crc.add(bytes);
            if (crc.value() != row.checksum) {
                throw JournalRecoveryRefused(RecoveryFault::recovery_input_changed);
            }
        }
        return bytes;
    }
};

template <files::File File> struct RecordRange {
    const File &file;
    base::ByteOffset first;
    base::ByteOffset end;
    TransactionId transaction;
    std::uint32_t count;
    base::Checksum32 checksum;

    // Production uses the validated immutable source. Tests can opt in to
    // detecting violations of that contract during direct record lookup.
    template <bool Diagnose = false> auto index() const requires files::PinnableFile<File> {
        return std::make_shared<RecordIndex<File, Diagnose>>(file, end);
    }

    template <class Consumer> void operator()(Consumer &&consume) const {
        located([&](base::ByteView bytes, base::ByteOffset) { consume(bytes); });
    }

    template <class Consumer> void located(Consumer &&consume) const {
        base::Crc32c crc;
        auto cursor = first;
        std::uint32_t ordinal = 0;
        while (cursor < end) {
            const auto part = read_frame(file, cursor, end);
            const auto row = decode_chunk_view(part.payload);
            if (!part.number || !row) {
                throw JournalRecoveryRefused(RecoveryFault::recovery_input_changed);
            }
            if (row->transaction == transaction) {
                if (row->kind != ChunkKind::records || raw(row->index) != ordinal ||
                    ordinal == count) {
                    throw JournalRecoveryRefused(RecoveryFault::recovery_input_changed);
                }
                ++ordinal;
                add_record_frame(crc, cursor, part);
                row->visit_records([&](base::ByteView bytes) {
                    const auto relative = static_cast<std::size_t>(bytes.data() - part.payload.data());
                    consume(bytes, cursor + base::ByteCount::bytes(frame_header + relative));
                });
            }
            cursor = part.next;
        }
        if (ordinal != count || crc.value() != checksum) {
            throw JournalRecoveryRefused(RecoveryFault::recovery_input_changed);
        }
    }
};

// An optional private index sink borrows validated frames for this invocation
// only. Entries are provisional until the requested scan boundary is proven.
template <bool Summaries = false, bool Stream = false, files::File File, class Outcomes, class Visit,
          class Index = std::nullptr_t>
ScanResult scan(const File &file, const Headers &headers, const Checkpoints &checkpoints,
                base::ByteOffset limit, const std::optional<JournalPosition> &kept,
                Outcomes &outcomes, Visit &&visit, const PendingLimits &limits,
                ScanMode mode = ScanMode::retain_payloads, Index &&index = nullptr) {
    auto at = kept ? PositionAccess::resume(*kept) : headers.data;
    auto expected = kept ? PositionAccess::resume_frame(*kept) : headers.journal.first_frame;
    const auto cutoff = kept ? PositionAccess::end(*kept) : headers.data;
    const auto protected_end =
        checkpoints.trusted ? PositionAccess::end(checkpoints.latest->position) : headers.data;
    auto good = PositionAccess::make(headers.common.file, at, expected, at, expected, at);
    ScanResult result{{JournalEnd::clean, good, Found::nothing, at}, expected, {}, {}};
    if (checkpoints.trusted && limit < protected_end) {
        result.ended = {JournalEnd::damaged, good, Found::protected_data_missing, limit};
        return result;
    }
    std::map<TransactionId, Assembly> active;
    // The earliest surviving first frame defines the saved resume point.
    std::map<base::ByteOffset, FrameNumber> active_starts;
    std::size_t pending_record_charge = 0;
    auto finish = [&](auto entry) {
        const auto &state = entry->second;
        pending_record_charge -= state.record_charge;
        if (!state.prior) {
            active_starts.erase(state.first);
        }
        active.erase(entry);
    };
    auto position = [&](base::ByteOffset end, FrameNumber next, base::ByteOffset commit) {
        if (active_starts.empty()) {
            return PositionAccess::make(headers.common.file, end, next, end, next, commit);
        }
        const auto &[resume, resume_frame] = *active_starts.begin();
        return PositionAccess::make(headers.common.file, end, next, resume, resume_frame, commit);
    };
    auto stop = [&](Found found, JournalEnd end = JournalEnd::damaged) {
        result.ended = {end, good, found, at};
        result.next = expected;
        for (const auto &[id, state] : active) {
            result.unfinished.emplace(id, ChunkIndex::of(state.next));
        }
        return result;
    };
    while (at < limit) {
        auto frame = read_frame(file, at, limit);
        if (!frame.number) {
            const auto torn =
                checkpoints.trusted && at >= protected_end &&
                !justified_commit_follows(file, at, limit, active, limits, pending_record_charge);
            return stop(frame.found, torn ? JournalEnd::torn : JournalEnd::damaged);
        }
        if (*frame.number != expected ||
            raw(expected) == std::numeric_limits<std::uint64_t>::max()) {
            return stop(Found::frame_out_of_sequence);
        }
        const auto chunk = decode_chunk_view(frame.payload);
        if (!chunk) {
            return stop(Found::not_a_chunk);
        }
        auto found = active.find(chunk->transaction);
        if (found == active.end()) {
            Assembly state;
            state.first = at;
            if (raw(chunk->index) != 0) {
                if (frame.next > cutoff) {
                    return stop(Found::chunk_out_of_place);
                }
                state.prior = true;
                state.next = raw(chunk->index);
            }
            if (chunk->kind == ChunkKind::records) {
                check_pending_transactions(active.size(), limits);
                if (!state.prior) {
                    active_starts.emplace(at, expected);
                }
            }
            found = active.emplace(chunk->transaction, std::move(state)).first;
        }
        auto &state = found->second;
        if (state.prior && frame.next > cutoff && chunk->kind != ChunkKind::abort) {
            return stop(Found::chunk_out_of_place);
        }
        if (raw(chunk->index) != state.next) {
            return stop(Found::chunk_out_of_place);
        }
        if (chunk->kind == ChunkKind::records) {
            if (state.next == std::numeric_limits<std::uint32_t>::max() ||
                state.count == std::numeric_limits<std::uint32_t>::max()) {
                return stop(Found::chunk_out_of_place);
            }
            if (!state.prior) {
                const auto added = chunk->pending_record_charge();
                pending_record_charge =
                    charge_pending_records(pending_record_charge, added, limits);
                state.record_charge += added;
                if constexpr (Stream) {
                    add_record_frame(state.record_crc, at, frame);
                }
                if constexpr (!std::is_same_v<Index, std::nullptr_t>) {
                    index(state.first, at, std::as_const(frame), *chunk);
                }
                if (mode == ScanMode::retain_payloads) {
                    chunk->append_records(state.records);
                }
                outcomes.insert_or_assign(chunk->transaction, Outcome::unfinished);
            }
            ++state.next;
            ++state.count;
        } else if (chunk->kind == ChunkKind::abort) {
            finish(found);
            if (frame.next > cutoff) {
                outcomes.insert_or_assign(chunk->transaction, Outcome::aborted);
            } else {
                outcomes.erase(chunk->transaction);
            }
        } else {
            if (!state.prior && !matches_commit(*chunk, state)) {
                return stop(Found::commit_mismatch);
            }
            if constexpr (!std::is_same_v<Index, std::nullptr_t>) {
                if (frame.next > cutoff) {
                    index(state.first, at, std::as_const(frame), *chunk);
                }
            }
            // Every record, including an empty one, incurs a positive charge.
            [[maybe_unused]] const bool has_records = state.record_charge != 0;
            [[maybe_unused]] const auto first = state.first;
            [[maybe_unused]] const auto checksum = state.record_crc.value();
            auto records = std::move(state.records);
            finish(found);
            if (frame.next > cutoff) {
                const auto end = position(frame.next, next(expected), at);
                outcomes.insert_or_assign(chunk->transaction, Outcome::committed);
                result.last_commit = end;
                result.last_id = chunk->transaction;
                if constexpr (Stream) {
                    // No pointer into the active table survives finish(). The
                    // callback borrows the captured file only until it returns.
                    const RecordRange<File> enumerate{file, first, at, chunk->transaction,
                                                      raw(chunk->records_chunks), checksum};
                    std::invoke(visit, CommitSummary{chunk->transaction, has_records,
                                                    {chunk->body.begin(), chunk->body.end()}, end},
                                enumerate);
                } else if constexpr (Summaries) {
                    std::invoke(visit, CommitSummary{chunk->transaction, has_records,
                                                    {chunk->body.begin(), chunk->body.end()}, end});
                } else {
                    base::Bytes body;
                    if (mode == ScanMode::retain_payloads) {
                        body.assign(chunk->body.begin(), chunk->body.end());
                    }
                    std::invoke(visit, CommittedTransaction{chunk->transaction, std::move(records),
                                                            std::move(body), end});
                }
            } else {
                outcomes.erase(chunk->transaction);
            }
        }
        const auto commit =
            result.last_commit ? PositionAccess::commit(*result.last_commit) : headers.data;
        expected = next(expected);
        at = frame.next;
        good = position(at, expected, commit);
    }
    result.ended = {JournalEnd::clean, good, Found::nothing, at};
    result.next = expected;
    for (const auto &[id, state] : active) {
        result.unfinished.emplace(id, ChunkIndex::of(state.next));
    }
    return result;
}
} // namespace detail

template <files::File File> class JournalReader {
    File file_;
    detail::Headers headers_;
    detail::Checkpoints checkpoints_;
    base::ByteOffset limit_;
    std::optional<JournalPosition> kept_;
    PendingLimits pending_limits_;
    std::map<TransactionId, Outcome> outcomes_;

    JournalReader(File file, detail::Headers headers, detail::Checkpoints checkpoints,
                  base::ByteOffset limit, PendingLimits pending_limits)
        : file_(std::move(file)), headers_(std::move(headers)),
          checkpoints_(std::move(checkpoints)), limit_(limit), pending_limits_(pending_limits) {}

  public:
    static JournalReader open(File file, PendingLimits pending_limits = {}) {
        auto headers = detail::read_headers(file);
        auto checkpoints = detail::read_checkpoints(file, headers);
        const auto limit = base::ByteOffset::at(detail::raw(file.length()));
        if (limit < headers.data) {
            throw JournalRefused(HeaderFault::cut_short);
        }
        return {std::move(file), std::move(headers), std::move(checkpoints), limit, pending_limits};
    }

    static JournalReader open_from(File file, JournalPosition kept,
                                   PendingLimits pending_limits = {}) {
        auto reader = open(std::move(file), pending_limits);
        detail::validate_position(reader.headers_, kept);
        if (detail::PositionAccess::end(kept) > reader.limit_) {
            throw InvalidPosition(PositionFault::outside_file);
        }
        reader.kept_ = std::move(kept);
        return reader;
    }

    static Beyond beyond(const File &file, const JournalPosition &kept) {
        const auto headers = detail::read_headers(file);
        detail::validate_position(headers, kept);
        const auto length = base::ByteOffset::at(detail::raw(file.length()));
        if (length < detail::PositionAccess::end(kept)) {
            return Beyond::journal_is_shorter;
        }
        return length == detail::PositionAccess::end(kept) ? Beyond::nothing_more : Beyond::more;
    }

    const JournalHeader &header() const noexcept {
        return headers_.journal;
    }

    // The owner supplies the opaque before-first coordinate. Consumers never
    // derive it from common/kind-header lengths or private frame offsets.
    JournalPosition beginning_position() const {
        return detail::initial_position(headers_);
    }

    // Prove the transaction ending at a saved boundary, including its resume
    // anchor. This does not scan history and does not mutate/repair the file.
    // The captured reader end bounds the proof even if the file later grows.
    void verify_position(const JournalPosition &position,
                         std::optional<TransactionId> transaction) const {
        detail::validate_position(headers_, position);
        if (detail::PositionAccess::end(position) > limit_) {
            throw InvalidPosition(PositionFault::outside_file);
        }
        const detail::Checkpoint claimed{SlotSequence::of(transaction ? 1 : 0), position,
                                         transaction};
        detail::validate_checkpoint_references(file_, headers_, claimed);
    }

    // Prove that the captured durable tail is the immediate committed
    // successor of a saved boundary. The ordinary, uninterrupted transaction
    // is proven by checkpoint and commit-frame metadata alone.
    bool latest_commit_follows(const JournalPosition &before,
                               std::optional<TransactionId> preceding, TransactionId latest,
                               const JournalPosition &latest_position) const {
        using detail::PositionAccess;
        using detail::raw;
        if (!checkpoints_.trusted || !checkpoints_.latest || !checkpoints_.older ||
            checkpoints_.latest->transaction != latest ||
            checkpoints_.latest->position != latest_position) {
            throw JournalRecoveryRefused(RecoveryFault::untrusted_commit_boundary);
        }
        verify_position(before, preceding);
        const auto tail_end = PositionAccess::end(latest_position);
        if (tail_end > limit_) {
            throw JournalDamaged(Found::protected_data_missing, latest_position);
        }
        const auto chunks =
            detail::validate_checkpoint_references(file_, headers_, *checkpoints_.latest);
        const auto &older = *checkpoints_.older;
        const bool older_matches = older.position == before && older.transaction == preceding;
        if (!older_matches) {
            detail::validate_checkpoint_references(file_, headers_, older);
        }
        const auto before_end = PositionAccess::end(before);
        const auto older_end = PositionAccess::end(older.position);
        if (before_end >= tail_end || before_end < older_end ||
            (before_end == older_end && !older_matches)) {
            return false;
        }
        const auto before_next = raw(PositionAccess::next(before));
        const auto tail_next = raw(PositionAccess::next(latest_position));
        if (chunks && older_matches && PositionAccess::resume(before) == before_end &&
            PositionAccess::resume(latest_position) == tail_end && tail_next > before_next &&
            tail_next - before_next == std::uint64_t{raw(*chunks)} + 1) {
            return true;
        }

        // Preparation can install one checkpoint for several complete tail
        // commits. Slot sequences alone therefore cannot establish adjacency.
        // Inspect only this ambiguous suffix, without retaining its records.
        std::optional<JournalPosition> first_end;
        std::optional<TransactionId> first_id;
        detail::DiscardOutcomes discarded;
        const auto result = detail::scan(
            file_, headers_, checkpoints_, tail_end, before, discarded,
            [&](const CommittedTransaction &transaction) {
                if (!first_id) {
                    first_id = transaction.id;
                    first_end = transaction.end;
                }
            },
            pending_limits_, detail::ScanMode::discard_payloads);
        if (result.ended.end != JournalEnd::clean) {
            throw JournalDamaged(result.ended.found, result.ended.good_end);
        }
        return first_id == latest && first_end == latest_position;
    }

    Protection protection() const noexcept {
        return checkpoints_.trusted ? Protection::trusted : Protection::untrusted;
    }

    // Explicit checkpoint repair admission, separate from ordinary reading or
    // opening to write. The caller validates the COMPLETE logical input in its
    // visitor before any repair effects. Never use a historical-prefix capture.
    template <bool Stream = false, class Visit> JournalRecoveryInput<File> recovery_input(Visit &&visit) && {
        if (kept_) {
            throw JournalRecoveryRefused(RecoveryFault::untrusted_commit_boundary);
        }
        const auto physical = file_.physical();
        const auto current_headers = detail::read_headers(file_);
        if (current_headers.common != headers_.common ||
            current_headers.journal != headers_.journal || current_headers.data != headers_.data) {
            throw JournalRecoveryRefused(RecoveryFault::recovery_input_changed);
        }
        if (detail::raw(file_.length()) != detail::raw(limit_)) {
            throw JournalRecoveryRefused(RecoveryFault::recovery_input_changed);
        }
        const auto checksum = detail::recovery_checksum(file_, limit_);
        const auto slots =
            file_.read(headers_.layout.body, base::ByteCount::bytes(detail::slots_size));
        if (slots.size() != detail::slots_size) {
            throw JournalRecoveryRefused(RecoveryFault::untrusted_commit_boundary);
        }
        // A decodable slot claiming damaged protected data cannot be ignored
        // merely because the other slot is torn or a full scan finds less.
        auto protected_end = headers_.data;
        for (std::size_t index = 0; index < 2; ++index) {
            const auto slot = detail::decode_slot(
                base::ByteView(slots).subspan(index * detail::slot_size, detail::slot_size));
            if (slot) {
                detail::validate_position(headers_, slot->position);
                detail::validate_checkpoint_references(file_, headers_, *slot);
                protected_end =
                    std::max(protected_end, detail::PositionAccess::end(slot->position));
            }
        }
        detail::Checkpoint older{SlotSequence::of(0), detail::initial_position(headers_), {}};
        auto latest = older;
        detail::DiscardOutcomes discarded;
        const auto result = detail::scan<false, Stream>(
            file_, headers_, checkpoints_, limit_, {}, discarded,
            [&](const auto &transaction, const auto &...range) {
                std::invoke(visit, transaction, range...);
                older = latest;
                latest = {SlotSequence::of(1), transaction.end, transaction.id};
            },
            pending_limits_, Stream ? detail::ScanMode::discard_payloads
                                    : detail::ScanMode::retain_payloads);
        if (result.ended.end != JournalEnd::clean) {
            throw JournalDamaged(result.ended.found, result.ended.good_end);
        }
        if (protected_end > detail::PositionAccess::end(latest.position)) {
            throw JournalRecoveryRefused(RecoveryFault::untrusted_commit_boundary);
        }
        if (older.transaction) {
            older.sequence = SlotSequence::of(1);
            latest.sequence = SlotSequence::of(2);
        }
        if (detail::raw(file_.length()) != detail::raw(limit_) ||
            detail::recovery_checksum(file_, limit_) != checksum) {
            throw JournalRecoveryRefused(RecoveryFault::recovery_input_changed);
        }
        return {std::move(file_),    physical,         limit_,           protected_end, checksum,
                std::move(headers_), std::move(older), std::move(latest)};
    }

    // The caller admits the preceding prefix independently (for example via
    // a checked sealed checkpoint). Only the required suffix is decoded and
    // fingerprinted, plus bounded header/slot and exact seed-boundary evidence.
    // This never authorizes truncating prefix or suffix bytes.
    template <bool Stream = false, class Visit>
    JournalRecoveryInput<File> recovery_input_from(const JournalPosition &seed,
                                                   std::optional<TransactionId> preceding,
                                                   Visit &&visit) && {
        if (kept_ && *kept_ != seed) {
            throw JournalRecoveryRefused(RecoveryFault::untrusted_commit_boundary);
        }
        verify_position(seed, preceding);
        const auto current_headers = detail::read_headers(file_);
        if (current_headers.common != headers_.common ||
            current_headers.journal != headers_.journal || current_headers.data != headers_.data ||
            detail::raw(file_.length()) != detail::raw(limit_)) {
            throw JournalRecoveryRefused(RecoveryFault::recovery_input_changed);
        }
        const auto physical = file_.physical();
        const auto header_checksum = detail::recovery_checksum(file_, headers_.data);
        const auto boundary_checksum = detail::recovery_checksum(
            file_, detail::PositionAccess::end(seed), detail::PositionAccess::commit(seed));
        const auto from = detail::PositionAccess::resume(seed);
        const auto checksum = detail::recovery_checksum(file_, limit_, from);
        const auto slots =
            file_.read(headers_.layout.body, base::ByteCount::bytes(detail::slots_size));
        if (slots.size() != detail::slots_size) {
            throw JournalRecoveryRefused(RecoveryFault::untrusted_commit_boundary);
        }
        auto protected_end = detail::PositionAccess::end(seed);
        for (std::size_t index = 0; index < 2; ++index) {
            const auto slot = detail::decode_slot(
                base::ByteView(slots).subspan(index * detail::slot_size, detail::slot_size));
            if (slot) {
                detail::validate_position(headers_, slot->position);
                detail::validate_checkpoint_references(file_, headers_, *slot, seed);
                protected_end =
                    std::max(protected_end, detail::PositionAccess::end(slot->position));
            }
        }
        detail::Checkpoint older{SlotSequence::of(0), detail::initial_position(headers_), {}};
        detail::Checkpoint latest{SlotSequence::of(preceding ? 1 : 0), seed, preceding};
        detail::DiscardOutcomes discarded;
        const auto scanned = detail::scan<false, Stream>(
            file_, headers_, checkpoints_, limit_, seed, discarded,
            [&](const auto &transaction, const auto &...range) {
                std::invoke(visit, transaction, range...);
                older = latest;
                latest = {SlotSequence::of(1), transaction.end, transaction.id};
            },
            pending_limits_, Stream ? detail::ScanMode::discard_payloads
                                    : detail::ScanMode::retain_payloads);
        if (scanned.ended.end != JournalEnd::clean) {
            throw JournalDamaged(scanned.ended.found, scanned.ended.good_end);
        }
        if (protected_end > detail::PositionAccess::end(latest.position)) {
            throw JournalRecoveryRefused(RecoveryFault::untrusted_commit_boundary);
        }
        if (older.transaction) {
            older.sequence = SlotSequence::of(1);
            latest.sequence = SlotSequence::of(2);
        }
        if (detail::raw(file_.length()) != detail::raw(limit_) ||
            detail::recovery_checksum(file_, headers_.data) != header_checksum ||
            detail::recovery_checksum(file_, detail::PositionAccess::end(seed),
                                      detail::PositionAccess::commit(seed)) != boundary_checksum ||
            detail::recovery_checksum(file_, limit_, from) != checksum) {
            throw JournalRecoveryRefused(RecoveryFault::recovery_input_changed);
        }
        typename JournalRecoveryInput<File>::Suffix bounded{
            {SlotSequence::of(preceding ? 1 : 0), seed, preceding},
            header_checksum,
            boundary_checksum};
        return {std::move(file_), physical,          limit_,
                protected_end,    checksum,          std::move(headers_),
                std::move(older), std::move(latest), std::move(bounded)};
    }

    template <class Visit>
    JournalEnded for_each_committed(Visit &&visit,
                                    OutcomeRetention retention = OutcomeRetention::retain) {
        outcomes_.clear();
        if (retention == OutcomeRetention::discard) {
            detail::DiscardOutcomes discarded;
            return detail::scan(file_, headers_, checkpoints_, limit_, kept_, discarded,
                                std::forward<Visit>(visit), pending_limits_)
                .ended;
        }
        return detail::scan(file_, headers_, checkpoints_, limit_, kept_, outcomes_,
                            std::forward<Visit>(visit), pending_limits_)
            .ended;
    }

    // Same captured boundaries and pending limits as a full scan. This
    // supplies physical evidence only, never a logical replay plan.
    template <class Visit> JournalEnded for_each_commit_summary(Visit &&visit) {
        outcomes_.clear();
        detail::DiscardOutcomes discarded;
        return detail::scan<true>(file_, headers_, checkpoints_, limit_, kept_, discarded,
                                  std::forward<Visit>(visit), pending_limits_,
                                  detail::ScanMode::discard_payloads)
            .ended;
    }

    // Enumerate borrowed records only inside the visitor. Until enumeration
    // completes successfully the consumer must treat all rows as provisional.
    template <class Visit> JournalEnded for_each_record_stream(Visit &&visit) {
        outcomes_.clear();
        detail::DiscardOutcomes discarded;
        return detail::scan<false, true>(file_, headers_, checkpoints_, limit_, kept_, discarded,
                                        std::forward<Visit>(visit), pending_limits_,
                                        detail::ScanMode::discard_payloads).ended;
    }

    template <class Visit> JournalEnded for_each_record_stream_prefix(Visit &&visit) {
        outcomes_.clear();
        detail::DiscardOutcomes discarded;
        const detail::Checkpoints historical{{}, false};
        return detail::scan<false, true>(file_, headers_, historical, limit_, kept_, discarded,
                                        std::forward<Visit>(visit), pending_limits_,
                                        detail::ScanMode::discard_payloads).ended;
    }

    // Historical dependency evidence only: validate this captured prefix's
    // frames/chunks, without requiring an unrelated later checkpoint's tail.
    // The visitor stops at its required committed boundary. Full scans retain
    // their protected-tail admission and damage semantics above.
    template <class Visit> JournalEnded for_each_committed_prefix(Visit &&visit) {
        outcomes_.clear();
        detail::DiscardOutcomes discarded;
        const detail::Checkpoints historical{{}, false};
        return detail::scan(file_, headers_, historical, limit_, kept_, discarded,
                            std::forward<Visit>(visit), pending_limits_)
            .ended;
    }

    Outcome outcome_of(TransactionId id) const {
        const auto found = outcomes_.find(id);
        return found == outcomes_.end() ? Outcome::unknown : found->second;
    }
};
} // namespace gyldan::journal
