#pragma once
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
struct Pending {
    std::uint32_t index = 0;
    std::uint32_t count = 0;
    std::vector<base::Bytes> buffer;
    std::size_t buffered = 28;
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

    WriterState(File source, const typename Traits::lock &lock,
                const typename Traits::process &identity, typename Traits::reopener factory,
                Headers h, Checkpoints slots, WriterOptions opts)
        : file(std::move(source)), held(&lock), process(&identity), reopen(std::move(factory)),
          owner(identity.current()), physical(file.physical()), headers(std::move(h)),
          checkpoints(std::move(slots)), checkpoint(*checkpoints.latest), options(opts),
          next_frame(PositionAccess::next(checkpoint.position)),
          prepared(raw(file.length()) == raw(PositionAccess::end(checkpoint.position))) {}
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
                [](const CommittedTransaction &) {}, ScanMode::discard_records);
            if (result.ended.end == JournalEnd::damaged) {
                throw JournalDamaged(result.ended.found, result.ended.good_end);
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
                // Readability alone never authorizes a checkpoint update.
                file.sync();
                file.write_at(slot_offset(restored->sequence), encoded);
                file.sync();
                checkpoint = *restored;
                checkpoints = {checkpoint, true};
            }
            next_frame = result.next;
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
        base::Bytes owned(record.begin(), record.end());
        if (state.buffered > payload_limit - 4 - record.size()) {
            flush(id, state);
        }
        state.buffer.push_back(std::move(owned));
        state.buffered += 4 + record.size();
        if (state.buffered - 28 >= raw(options.buffer)) {
            flush(id, state);
        }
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
        pending.erase(found);
    }
};
} // namespace detail

template <class Traits> class JournalWriter;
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
        state_->add(id_, record);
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
        current.prepare();
        current.pending.emplace(id, detail::Pending{});
        return {state_, id};
    }
};
} // namespace gyldan::journal
