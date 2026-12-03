#pragma once
#include <algorithm>
#include <span>
#include <type_traits>
#include <gyldan/journal/reader.h>

namespace gyldan::journal {
template <class Folder> struct FileReopener {
    Folder *folder;
    files::FileName name;

    typename Folder::file operator()() const {
        return folder->open(name, {files::FileAccess::read_write});
    }
};

template <class File, class Lock, class Process, class Reopen> struct JournalTraits {
    using file = File;
    using lock = Lock;
    using process = Process;
    using reopener = Reopen;
};

namespace detail {
template <files::File File>
void rewrite_recovered_frames(File &file, base::ByteOffset from, base::ByteOffset end) {
    constexpr std::uint64_t rewrite_chunk = 64U << 10;
    // A failed sync can leave clean cache pages with bytes absent on disk.
    // Reissue the writes before the sync that authorizes checkpoint protection.
    while (from < end) {
        const auto count = base::ByteCount::bytes(std::min(rewrite_chunk, raw(end) - raw(from)));
        const auto bytes = file.read(from, count);
        if (bytes.size() != raw(count)) {
            throw JournalRecoveryRefused(RecoveryFault::recovery_input_changed);
        }
        file.write_at(from, bytes);
        from = from + count;
    }
}

struct Pending {
    std::uint32_t index = 0;
    std::uint32_t count = 0;
    std::vector<base::Bytes> buffer;
    std::size_t buffered = 28;
    std::size_t record_charge = 0;
    std::optional<base::ByteOffset> first;
    FrameNumber first_frame = FrameNumber::of(0);
};

template <class Traits> struct WriterState {
    using File = typename Traits::file;
    File file;
    const typename Traits::lock *held;
    const typename Traits::process *process;
    typename Traits::reopener reopen;
    files::ProcessIdentity owner;
    files::PhysicalFile physical;
    Headers headers;
    Checkpoints checkpoints;
    Checkpoint checkpoint;
    WriterOptions options;
    FrameNumber next_frame;
    WriterHealth health = WriterHealth::healthy;
    bool prepared;
    std::map<TransactionId, Pending> pending;
    std::size_t pending_record_charge = 0;
    std::optional<TransactionId> staging_failed;

    WriterState(File source, const typename Traits::lock &lock,
                const typename Traits::process &identity, typename Traits::reopener factory,
                Headers h, Checkpoints slots, WriterOptions opts)
        : file(std::move(source)), held(&lock), process(&identity), reopen(std::move(factory)),
          owner(identity.current()), physical(file.physical()), headers(std::move(h)),
          checkpoints(std::move(slots)), checkpoint(*checkpoints.latest), options(opts),
          next_frame(PositionAccess::next(checkpoint.position)),
          prepared(raw(file.length()) == raw(PositionAccess::end(checkpoint.position)) &&
                   PositionAccess::resume(checkpoint.position) ==
                       PositionAccess::end(checkpoint.position)) {}

    void check() const {
        if (process->current() != owner) {
            throw JournalStateError(Misuse::opened_before_fork);
        }
        if (held->status() != files::LockStatus::held || held->hold() != files::LockHold::alone) {
            throw JournalStateError(Misuse::lock_not_exclusive);
        }
    }

    void healthy() const {
        check();
        if (health == WriterHealth::stopped) {
            throw JournalStateError(Misuse::writer_stopped);
        }
    }

    Pending &active(TransactionId id) {
        healthy();
        const auto found = pending.find(id);
        if (found == pending.end()) {
            throw JournalStateError(Misuse::transaction_ended);
        }
        return found->second;
    }

    SlotSequence next_sequence() const {
        if (raw(checkpoint.sequence) == std::numeric_limits<std::uint64_t>::max()) {
            throw JournalLimit(LimitFault::slot_sequences);
        }
        return SlotSequence::of(raw(checkpoint.sequence) + 1);
    }

    base::ByteOffset slot_offset(SlotSequence sequence) const {
        return headers.layout.body + base::ByteCount::bytes((raw(sequence) % 2) * slot_size);
    }

    void prepare() {
        healthy();
        if (prepared) {
            return;
        }
        try {
            DiscardOutcomes outcomes;
            const auto limit = base::ByteOffset::at(raw(file.length()));
            const auto result = scan(
                file, headers, checkpoints, limit, checkpoint.position, outcomes,
                [](const CommittedTransaction &) {}, options.pending_limits,
                ScanMode::discard_payloads);
            if (result.ended.end == JournalEnd::damaged) {
                throw JournalDamaged(result.ended.found, result.ended.good_end);
            }
            // These assemblies belong to a previous writer. Its transaction
            // handles cannot commit after restart/stopping; finalize them
            // before a new caller UUID or append. Otherwise a full scan keeps
            // their earliest-active resume coordinate forever while new
            // checkpoints omit it, producing inconsistent opaque positions.
            if (!pending.empty()) {
                throw JournalStateError(Misuse::transaction_already_open);
            }
            std::vector<base::Bytes> aborts;
            aborts.reserve(result.unfinished.size());
            auto following = result.next;
            for (const auto &[id, index] : result.unfinished) {
                const auto next_frame_number = next(following);
                aborts.push_back(encode_frame(following, encode_abort(id, index)));
                following = next_frame_number;
            }
            std::optional<Checkpoint> restored;
            base::Bytes encoded;
            if (result.last_commit) {
                restored = Checkpoint{next_sequence(), *result.last_commit, result.last_id};
                encoded = encode_slot(*restored);
            }
            if (result.ended.end == JournalEnd::torn) {
                file.truncate(
                    base::ByteCount::bytes(raw(PositionAccess::end(result.ended.good_end))));
                file.sync();
            }
            if (restored) {
                rewrite_recovered_frames(file, PositionAccess::end(checkpoint.position),
                                         PositionAccess::end(restored->position));
                file.sync();
                file.write_at(slot_offset(restored->sequence), encoded);
                file.sync();
                checkpoint = *restored;
                checkpoints = {checkpoint, true};
            }
            for (const auto &abort : aborts) {
                file.append(abort);
            }
            next_frame = following;
            prepared = true;
        } catch (...) {
            health = WriterHealth::stopped;
            throw;
        }
    }

    void append_stream(base::ByteView payload) {
        const auto following = next(next_frame);
        const auto frame = encode_frame(next_frame, payload);
        try {
            file.append(frame);
        } catch (...) {
            health = WriterHealth::stopped;
            throw;
        }
        next_frame = following;
    }

    void flush(TransactionId id, Pending &state) {
        if (state.buffer.empty()) {
            return;
        }
        const auto index = next_chunk(state.index), count = next_chunk(state.count);
        const auto payload = encode_records(id, ChunkIndex::of(state.index), state.buffer);
        const auto first = base::ByteOffset::at(raw(file.length()));
        const auto frame = next_frame;
        append_stream(payload);
        if (!state.first) {
            state.first = first;
            state.first_frame = frame;
        }
        state.index = index;
        state.count = count;
        state.buffer.clear();
        state.buffered = 28;
    }

    void add(TransactionId id, base::ByteView record) {
        auto &state = active(id);
        if (record.size() > payload_limit - 32) {
            throw TooLarge(Oversize::record);
        }
        const auto charge = record.size() + pending_record_overhead;
        const auto next_charge =
            charge_pending_records(pending_record_charge, charge, options.pending_limits);
        base::Bytes owned(record.begin(), record.end());
        if (state.buffered > payload_limit - 4 - record.size()) {
            flush(id, state);
        }
        state.buffer.push_back(std::move(owned));
        state.buffered += 4 + record.size();
        state.record_charge += charge;
        pending_record_charge = next_charge;
        if (state.buffered - 28 >= raw(options.buffer)) {
            flush(id, state);
        }
    }

    void add_batch(TransactionId id, std::span<const base::ByteView> records) {
        auto &state = active(id);
        if (records.empty()) {
            return;
        }
        // Prepare all incoming records, flush frames and counter transitions
        // before issuing any append. Resource/size refusal leaves the healthy
        // attempt's previously accepted records exactly as they were.
        std::size_t added = 0;
        bool overflow = false;
        auto next_charge = pending_record_charge;
        for (const auto record : records) {
            if (record.size() > payload_limit - 32) {
                throw TooLarge(Oversize::record);
            }
            next_charge = charge_pending_records(
                next_charge, record.size() + pending_record_overhead, options.pending_limits);
            const auto framed = 4 + record.size();
            if (framed > payload_limit - added) {
                overflow = true;
            } else {
                added += framed;
            }
        }
        if (!overflow && added <= payload_limit - state.buffered &&
            (state.buffered - 28) + added < raw(options.buffer)) {
            std::vector<base::Bytes> incoming;
            incoming.reserve(records.size());
            for (const auto record : records) {
                incoming.emplace_back(record.begin(), record.end());
            }
            const auto required = state.buffer.size() + incoming.size();
            const auto capacity = state.buffer.capacity();
            if (required > capacity) {
                // Grow before moving records so appending this batch cannot allocate.
                const auto growth = std::min(capacity, state.buffer.max_size() - capacity);
                state.buffer.reserve(std::max(required, capacity + growth));
            }
            static_assert(std::is_nothrow_move_constructible_v<base::Bytes>);
            for (auto &owned : incoming) {
                state.buffer.push_back(std::move(owned));
            }
            state.buffered += added;
            state.record_charge += next_charge - pending_record_charge;
            pending_record_charge = next_charge;
            return;
        }
        auto index = state.index;
        auto count = state.count;
        auto buffered = state.buffered;
        auto first = state.first;
        auto first_frame = state.first_frame;
        auto frame = next_frame;
        std::optional<base::ByteOffset> append_at;
        auto frame_bytes = base::ByteCount::bytes(0);
        std::vector<base::Bytes> frames;
        std::vector<base::ByteView> chunk_views;
        chunk_views.reserve(state.buffer.size() + records.size());
        for (const auto &existing : state.buffer) {
            chunk_views.push_back(existing);
        }
        const auto prepare_flush = [&] {
            if (chunk_views.empty()) {
                return;
            }
            const auto next_index = next_chunk(index);
            const auto next_count = next_chunk(count);
            const auto following = next(frame);
            auto encoded = encode_frame(
                frame, encode_record_range(id, ChunkIndex::of(index), chunk_views));
            if (!append_at) {
                try {
                    append_at = base::ByteOffset::at(raw(file.length()));
                } catch (...) {
                    health = WriterHealth::stopped;
                    throw;
                }
            }
            if (!first) {
                first = *append_at + frame_bytes;
                first_frame = frame;
            }
            frame_bytes = frame_bytes + base::ByteCount::bytes(encoded.size());
            frames.push_back(std::move(encoded));
            frame = following;
            index = next_index;
            count = next_count;
            chunk_views.clear();
            buffered = 28;
        };
        for (const auto record : records) {
            if (buffered > payload_limit - 4 - record.size()) {
                prepare_flush();
            }
            chunk_views.push_back(record);
            buffered += 4 + record.size();
            if (buffered - 28 >= raw(options.buffer)) {
                prepare_flush();
            }
        }
        std::vector<base::Bytes> tail;
        tail.reserve(chunk_views.size());
        for (const auto view : chunk_views) {
            tail.emplace_back(view.begin(), view.end());
        }
        try {
            for (const auto &encoded : frames) {
                file.append(encoded);
            }
        } catch (...) {
            // An emitted partial batch can never acquire a later commit.
            health = WriterHealth::stopped;
            throw;
        }
        static_assert(std::is_nothrow_move_assignable_v<std::vector<base::Bytes>>);
        state.index = index;
        state.count = count;
        state.buffer = std::move(tail);
        state.buffered = buffered;
        state.record_charge += next_charge - pending_record_charge;
        pending_record_charge = next_charge;
        state.first = first;
        state.first_frame = first_frame;
        next_frame = frame;
    }

    JournalPosition commit(TransactionId id, base::ByteView body) {
        auto &state = active(id);
        if (body.size() > payload_limit - 32) {
            throw TooLarge(Oversize::commit_body);
        }
        // All encoding, counters and allocations finish before the first append.
        auto frame = next_frame;
        auto index = state.index, count = state.count;
        base::Bytes records;
        if (!state.buffer.empty()) {
            records = encode_frame(frame, encode_records(id, ChunkIndex::of(index), state.buffer));
            frame = next(frame);
            index = next_chunk(index);
            count = next_chunk(count);
        }
        const auto commit_frame = encode_frame(
            frame, encode_commit(id, ChunkIndex::of(index), ChunkCount::of(count), body));
        const auto following = next(frame);
        const auto start = base::ByteOffset::at(raw(file.length()));
        const auto commit_at = start + base::ByteCount::bytes(records.size());
        const auto end = commit_at + base::ByteCount::bytes(commit_frame.size());
        auto resume = end;
        auto resume_frame = following;
        for (const auto &[other, open] : pending) {
            if (other != id && open.first && *open.first < resume) {
                resume = *open.first;
                resume_frame = open.first_frame;
            }
        }
        const auto position = PositionAccess::make(headers.common.file, end, following, resume,
                                                   resume_frame, commit_at);
        const Checkpoint next_checkpoint{next_sequence(), position, id};
        const auto slot = encode_slot(next_checkpoint);
        auto stage = CommitStage::append;
        try {
            if (!records.empty()) {
                file.append(records);
            }
            file.append(commit_frame);
            stage = CommitStage::data_sync;
            file.sync();
            stage = CommitStage::slot_write;
            file.write_at(slot_offset(next_checkpoint.sequence), slot);
            stage = CommitStage::slot_sync;
            file.sync();
        } catch (...) {
            const auto primary = std::current_exception();
            health = WriterHealth::stopped;
            auto cleanup = Cleanup::not_attempted;
            std::exception_ptr error;
            if (stage == CommitStage::data_sync) {
                try {
                    auto fresh = std::invoke(reopen);
                    if (fresh.physical() != physical) {
                        throw JournalRecoveryRefused(RecoveryFault::untrusted_commit_boundary);
                    }
                    fresh.truncate(base::ByteCount::bytes(raw(start)));
                    fresh.sync();
                    cleanup = Cleanup::completed;
                } catch (...) {
                    cleanup = Cleanup::failed;
                    error = std::current_exception();
                }
            }
            throw CommitOutcomeUnknown(primary, stage, cleanup, error);
        }
        pending_record_charge -= state.record_charge;
        pending.erase(id);
        next_frame = following;
        checkpoint = next_checkpoint;
        checkpoints = {checkpoint, true};
        return position;
    }

    void rollback(TransactionId id) {
        check();
        const auto found = pending.find(id);
        if (found == pending.end()) {
            throw JournalStateError(Misuse::transaction_ended);
        }
        if (health == WriterHealth::healthy && found->second.first) {
            append_stream(encode_abort(id, ChunkIndex::of(found->second.index)));
        }
        pending_record_charge -= found->second.record_charge;
        pending.erase(found);
    }
};
} // namespace detail

template <class Traits> class JournalWriter;

// Only a stopped add/add_batch path can issue this proof. It pins that writer
// and its acknowledged boundary without granting permission to reuse it.
template <class Traits> class JournalStagingFailure {
    friend class JournalWriter<Traits>;
    std::shared_ptr<detail::WriterState<Traits>> failed_;
    TransactionId attempt_;
    detail::Checkpoint before_;

    JournalStagingFailure(std::shared_ptr<detail::WriterState<Traits>> failed,
                          TransactionId attempt)
        : failed_(std::move(failed)), attempt_(attempt), before_(failed_->checkpoint) {}

  public:
    JournalStagingFailure(const JournalStagingFailure &) = default;
    JournalStagingFailure &operator=(const JournalStagingFailure &) = default;
    JournalStagingFailure(JournalStagingFailure &&) = default;
    JournalStagingFailure &operator=(JournalStagingFailure &&) = default;
};

template <class Traits> class JournalTransaction {
    friend class JournalWriter<Traits>;
    std::shared_ptr<detail::WriterState<Traits>> state_;
    TransactionId id_;
    bool ended_ = false;

    JournalTransaction(std::shared_ptr<detail::WriterState<Traits>> state, TransactionId id)
        : state_(std::move(state)), id_(id) {}

    void live() const {
        if (state_) {
            state_->check();
        }
        if (!state_ || ended_) {
            throw JournalStateError(Misuse::transaction_ended);
        }
    }

    void finish() noexcept {
        if (state_ && !ended_) {
            try {
                if (state_->process->current() != state_->owner) {
                    ended_ = true;
                    return;
                }
                state_->rollback(id_);
            } catch (...) {
                state_->health = WriterHealth::stopped;
            }
        }
        ended_ = true;
    }

  public:
    JournalTransaction(const JournalTransaction &) = delete;
    JournalTransaction &operator=(const JournalTransaction &) = delete;

    JournalTransaction(JournalTransaction &&other) noexcept
        : state_(std::move(other.state_)), id_(other.id_),
          ended_(std::exchange(other.ended_, true)) {}

    JournalTransaction &operator=(JournalTransaction &&other) noexcept {
        if (this != &other) {
            finish();
            state_ = std::move(other.state_);
            id_ = other.id_;
            ended_ = std::exchange(other.ended_, true);
        }
        return *this;
    }

    ~JournalTransaction() {
        finish();
    }

    void add(base::ByteView record) {
        live();
        try {
            state_->add(id_, record);
        } catch (...) {
            if (state_->health == WriterHealth::stopped) {
                state_->staging_failed = id_;
            }
            throw;
        }
    }

    void add_batch(std::span<const base::ByteView> records) {
        live();
        try {
            state_->add_batch(id_, records);
        } catch (...) {
            if (state_->health == WriterHealth::stopped) {
                state_->staging_failed = id_;
            }
            throw;
        }
    }

    JournalPosition commit(base::ByteView body = {}) {
        live();
        try {
            auto position = state_->commit(id_, body);
            ended_ = true;
            return position;
        } catch (const CommitOutcomeUnknown &) {
            ended_ = true;
            throw;
        }
    }

    void rollback() {
        live();
        state_->rollback(id_);
        ended_ = true;
    }
};

template <class Traits> class JournalWriter {
    std::shared_ptr<detail::WriterState<Traits>> state_;

    explicit JournalWriter(std::shared_ptr<detail::WriterState<Traits>> state)
        : state_(std::move(state)) {}

    auto &state() const {
        if (!state_) {
            throw JournalStateError(Misuse::writer_stopped);
        }
        state_->check();
        return *state_;
    }

  public:
    using file = typename Traits::file;

    JournalStagingFailure<Traits> staging_failure(TransactionId attempt) const {
        auto &failed = state();
        if (failed.health != WriterHealth::stopped || failed.staging_failed != attempt) {
            throw JournalStateError(Misuse::writer_stopped);
        }
        return {state_, attempt};
    }

    static JournalWriter resume_after_staging_failure(file source,
                                                      const typename Traits::lock &held,
                                                      const typename Traits::process &process,
                                                      typename Traits::reopener reopen,
                                                      const JournalStagingFailure<Traits> &input,
                                                      WriterOptions options = {}) {
        const auto owner = process.current();
        if (held.status() != files::LockStatus::held || held.hold() != files::LockHold::alone) {
            throw JournalStateError(Misuse::lock_not_exclusive);
        }
        if (input.failed_->owner != owner || input.failed_->health != WriterHealth::stopped ||
            input.failed_->staging_failed != input.attempt_) {
            throw JournalStateError(Misuse::opened_before_fork);
        }
        const auto headers = detail::read_headers(source);
        const auto checkpoints = detail::read_checkpoints(source, headers);
        auto named = reopen();
        if (source.physical() != input.failed_->physical ||
            named.physical() != input.failed_->physical ||
            headers.common != input.failed_->headers.common ||
            headers.journal != input.failed_->headers.journal || !checkpoints.trusted ||
            detail::PositionAccess::end(checkpoints.latest->position) <
                detail::PositionAccess::end(input.before_.position)) {
            throw JournalRecoveryRefused(RecoveryFault::recovery_input_changed);
        }
        detail::validate_checkpoint_references(source, headers, input.before_);
        detail::DiscardOutcomes outcomes;
        const auto scanned = detail::scan(
            source, headers, checkpoints, base::ByteOffset::at(detail::raw(source.length())),
            input.before_.position, outcomes,
            [&](const CommittedTransaction &transaction) {
                // Another writer may already have repaired this tail and
                // committed. Preserve and admit that history; this failed
                // attempt itself must never have acquired a commit.
                if (transaction.id == input.attempt_) {
                    throw JournalRecoveryRefused(RecoveryFault::recovery_input_changed);
                }
            },
            options.pending_limits, detail::ScanMode::discard_payloads);
        if (scanned.ended.end == JournalEnd::damaged) {
            throw JournalDamaged(scanned.ended.found, scanned.ended.good_end);
        }
        if (owner != process.current()) {
            throw JournalStateError(Misuse::opened_before_fork);
        }
        auto fresh = open(std::move(source), held, process, std::move(reopen), options);
        fresh.prepare();
        return fresh;
    }

    template <files::File CapturedFile>
    static JournalWriter
    recover_open(file source, const typename Traits::lock &held,
                 const typename Traits::process &process, typename Traits::reopener reopen,
                 JournalRecoveryInput<CapturedFile> input, WriterOptions options = {}) {
        const auto owner = process.current();
        const auto check_authority = [&] {
            if (owner != process.current()) {
                throw JournalStateError(Misuse::opened_before_fork);
            }
            if (held.status() != files::LockStatus::held || held.hold() != files::LockHold::alone) {
                throw JournalStateError(Misuse::lock_not_exclusive);
            }
        };
        check_authority();
        const auto headers = detail::read_headers(source);
        auto current = reopen();
        const auto unchanged = [&] {
            if (!input.suffix_) {
                return detail::recovery_checksum(source, input.limit_) == input.checksum_;
            }
            const auto &suffix = *input.suffix_;
            return detail::recovery_checksum(source, headers.data) == suffix.headers &&
                   detail::recovery_checksum(
                       source, detail::PositionAccess::end(suffix.seed.position),
                       detail::PositionAccess::commit(suffix.seed.position)) == suffix.boundary &&
                   detail::recovery_checksum(
                       source, input.limit_,
                       detail::PositionAccess::resume(suffix.seed.position)) == input.checksum_;
        };
        if (source.physical() != input.physical_ || current.physical() != input.physical_ ||
            input.pin_.physical() != input.physical_ ||
            detail::raw(source.length()) != detail::raw(input.limit_) ||
            headers.common != input.headers_.common || headers.journal != input.headers_.journal ||
            headers.data != input.headers_.data || !unchanged()) {
            throw JournalRecoveryRefused(RecoveryFault::recovery_input_changed);
        }
        detail::validate_position(headers, input.older_.position);
        detail::validate_position(headers, input.latest_.position);
        auto slots = detail::encode_slot(input.older_);
        auto latest = detail::encode_slot(input.latest_);
        // Canonical adjacency preserves ordinary slot admission. The latest
        // is odd after one commit, even after two or more; initial is all zero.
        if (detail::raw(input.latest_.sequence) % 2 == 0) {
            slots.swap(latest);
        }
        base::append(slots, latest);
        auto restored = std::make_shared<detail::WriterState<Traits>>(
            std::move(source), held, process, std::move(reopen), headers,
            detail::Checkpoints{input.latest_, true}, options);
        // Native and caller logical admission precede effects. Never truncate
        // uncertain bytes during checkpoint repair.
        try {
            check_authority();
            detail::rewrite_recovered_frames(restored->file, input.protected_end_,
                                             detail::PositionAccess::end(input.latest_.position));
            restored->file.sync();
            check_authority();
            restored->file.write_at(headers.layout.body, slots);
            restored->file.sync();
        } catch (...) {
            restored->health = WriterHealth::stopped;
            throw;
        }
        return JournalWriter(std::move(restored));
    }

    static JournalWriter open(file source, const typename Traits::lock &held,
                              const typename Traits::process &process,
                              typename Traits::reopener reopen, WriterOptions options = {}) {
        const auto owner = process.current();
        if (held.status() != files::LockStatus::held || held.hold() != files::LockHold::alone) {
            throw JournalStateError(Misuse::lock_not_exclusive);
        }
        auto headers = detail::read_headers(source);
        auto checkpoints = detail::read_checkpoints(source, headers);
        if (!checkpoints.trusted) {
            throw JournalRecoveryRefused(RecoveryFault::untrusted_commit_boundary);
        }
        // Validate each independently valid slot's references; a newer slot
        // never hides damage claimed by an older protected checkpoint.
        const auto bytes =
            source.read(headers.layout.body, base::ByteCount::bytes(detail::slots_size));
        for (std::size_t n = 0; n < 2; ++n) {
            const auto slot = detail::decode_slot(
                base::ByteView(bytes).subspan(n * detail::slot_size, detail::slot_size));
            if (!slot) {
                throw JournalRecoveryRefused(RecoveryFault::untrusted_commit_boundary);
            }
            detail::validate_checkpoint_references(source, headers, *slot);
        }
        if (owner != process.current()) {
            throw JournalStateError(Misuse::opened_before_fork);
        }
        return JournalWriter(std::make_shared<detail::WriterState<Traits>>(
            std::move(source), held, process, std::move(reopen), std::move(headers),
            std::move(checkpoints), options));
    }

    JournalWriter(const JournalWriter &) = delete;
    JournalWriter &operator=(const JournalWriter &) = delete;
    JournalWriter(JournalWriter &&) = default;
    JournalWriter &operator=(JournalWriter &&) = default;

    void prepare() {
        state().prepare();
    }

    const JournalHeader &header() const {
        return state().headers.journal;
    }

    WriterHealth health() const {
        return state().health;
    }

    JournalPosition position() const {
        return state().checkpoint.position;
    }

    std::optional<TransactionId> last_commit() const {
        return state().checkpoint.transaction;
    }

    JournalTransaction<Traits> begin(TransactionId id) {
        auto &current = state();
        current.healthy();
        if (current.pending.contains(id)) {
            throw JournalStateError(Misuse::transaction_already_open);
        }
        detail::check_pending_transactions(current.pending.size(), current.options.pending_limits);
        current.prepare();
        current.pending.emplace(id, detail::Pending{});
        return {state_, id};
    }
};
} // namespace gyldan::journal
