#pragma once
#include <gyldan/journal/checkpoint.h>

namespace gyldan::journal {
enum class Protection { trusted, untrusted };
namespace detail {
struct Assembly {
    std::uint32_t next = 0;
    std::uint32_t count = 0;
    bool prior = false;
    base::ByteOffset first = base::ByteOffset::zero();
    FrameNumber frame = FrameNumber::of(0);
    std::vector<base::Bytes> records;
};
struct ScanResult {
    JournalEnded ended;
    FrameNumber next;
    std::optional<JournalPosition> last_commit;
    std::optional<TransactionId> last_id;
};
enum class ScanMode { retain_records, discard_records };
struct DiscardOutcomes {
    void insert_or_assign(TransactionId, Outcome) {}
    void erase(TransactionId) {}
};
inline bool matches_commit(const Chunk &chunk, const Assembly &assembly) {
    return raw(chunk.index) == assembly.next && raw(chunk.records_chunks) == assembly.count;
}
template <files::File File>
bool justified_commit_follows(const File &file, base::ByteOffset bad, base::ByteOffset limit,
                              const std::map<TransactionId, Assembly> &active) {
    std::map<TransactionId, Assembly> possible;
    for (const auto &[id, state] : active) {
        Assembly statistics;
        statistics.next = state.next;
        statistics.count = state.count;
        statistics.prior = state.prior;
        possible.emplace(id, std::move(statistics));
    }
    auto at = bad + base::ByteCount::bytes(8);
    while (at < limit) {
        auto frame = read_frame(file, at, limit);
        if (!frame.number) {
            at = at + base::ByteCount::bytes(8);
            continue;
        }
        auto chunk = decode_chunk(frame.payload);
        if (!chunk) {
            return true;
        } // Intrinsically malformed, checksummed data is not a torn write.
        auto found = possible.find(chunk->transaction);
        if (found == possible.end() && raw(chunk->index) == 0) {
            found = possible.emplace(chunk->transaction, Assembly{}).first;
        }
        if (found != possible.end()) {
            auto &state = found->second;
            if (state.prior || raw(chunk->index) != state.next) {
                possible.erase(found);
            } else if (chunk->kind == ChunkKind::commit) {
                if (matches_commit(*chunk, state)) {
                    return true;
                }
                possible.erase(found);
            } else if (chunk->kind == ChunkKind::abort) {
                possible.erase(found);
            } else if (state.next == std::numeric_limits<std::uint32_t>::max() ||
                       state.count == std::numeric_limits<std::uint32_t>::max()) {
                possible.erase(found);
            } else {
                ++state.next;
                ++state.count;
            }
        }
        at = frame.next;
    }
    return false;
}
template <files::File File, class Outcomes, class Visit>
ScanResult scan(const File &file, const Headers &headers, const Checkpoints &checkpoints,
                base::ByteOffset limit, const std::optional<JournalPosition> &kept,
                Outcomes &outcomes, Visit &&visit, ScanMode mode = ScanMode::retain_records) {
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
    auto position = [&](base::ByteOffset end, FrameNumber next, base::ByteOffset commit) {
        auto resume = end;
        auto resume_frame = next;
        for (const auto &[id, state] : active) {
            static_cast<void>(id);
            if (!state.prior && state.first < resume) {
                resume = state.first;
                resume_frame = state.frame;
            }
        }
        return PositionAccess::make(headers.common.file, end, next, resume, resume_frame, commit);
    };
    auto stop = [&](Found found, JournalEnd end = JournalEnd::damaged) {
        result.ended = {end, good, found, at};
        result.next = expected;
        return result;
    };
    while (at < limit) {
        auto frame = read_frame(file, at, limit);
        if (!frame.number) {
            const auto torn = checkpoints.trusted && at >= protected_end &&
                              !justified_commit_follows(file, at, limit, active);
            return stop(frame.found, torn ? JournalEnd::torn : JournalEnd::damaged);
        }
        if (*frame.number != expected ||
            raw(expected) == std::numeric_limits<std::uint64_t>::max()) {
            return stop(Found::frame_out_of_sequence);
        }
        auto chunk = decode_chunk(frame.payload);
        if (!chunk) {
            return stop(Found::not_a_chunk);
        }
        auto found = active.find(chunk->transaction);
        if (found == active.end()) {
            Assembly state;
            state.first = at;
            state.frame = expected;
            if (raw(chunk->index) != 0) {
                if (frame.next > cutoff) {
                    return stop(Found::chunk_out_of_place);
                }
                state.prior = true;
                state.next = raw(chunk->index);
            }
            found = active.emplace(chunk->transaction, std::move(state)).first;
        }
        auto &state = found->second;
        if (state.prior && frame.next > cutoff) {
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
            ++state.next;
            ++state.count;
            if (!state.prior && mode == ScanMode::retain_records) {
                for (auto &record : chunk->records) {
                    state.records.push_back(std::move(record));
                }
            }
            if (!state.prior) {
                outcomes.insert_or_assign(chunk->transaction, Outcome::unfinished);
            }
        } else if (chunk->kind == ChunkKind::abort) {
            active.erase(found);
            if (frame.next > cutoff) {
                outcomes.insert_or_assign(chunk->transaction, Outcome::aborted);
            } else {
                outcomes.erase(chunk->transaction);
            }
        } else {
            if (!state.prior && !matches_commit(*chunk, state)) {
                return stop(Found::commit_mismatch);
            }
            auto records = std::move(state.records);
            active.erase(found);
            if (frame.next > cutoff) {
                const auto end = position(frame.next, next(expected), at);
                outcomes.insert_or_assign(chunk->transaction, Outcome::committed);
                result.last_commit = end;
                result.last_id = chunk->transaction;
                std::invoke(visit, CommittedTransaction{chunk->transaction, std::move(records),
                                                        std::move(chunk->commit_body), end});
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
    return result;
}
} // namespace detail

template <files::File File> class JournalReader {
    File file_;
    detail::Headers headers_;
    detail::Checkpoints checkpoints_;
    base::ByteOffset limit_;
    std::optional<JournalPosition> kept_;
    std::map<TransactionId, Outcome> outcomes_;
    JournalReader(File file, detail::Headers headers, detail::Checkpoints checkpoints,
                  base::ByteOffset limit, std::optional<JournalPosition> kept)
        : file_(std::move(file)), headers_(std::move(headers)),
          checkpoints_(std::move(checkpoints)), limit_(limit), kept_(std::move(kept)) {}

  public:
    static JournalReader open(File file) {
        auto headers = detail::read_headers(file);
        auto checkpoints = detail::read_checkpoints(file, headers);
        const auto limit = base::ByteOffset::at(detail::raw(file.length()));
        if (limit < headers.data) {
            throw JournalRefused(HeaderFault::cut_short);
        }
        return {std::move(file), std::move(headers), std::move(checkpoints), limit, {}};
    }
    static JournalReader open_from(File file, JournalPosition kept) {
        auto reader = open(std::move(file));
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
    Protection protection() const noexcept {
        return checkpoints_.trusted ? Protection::trusted : Protection::untrusted;
    }
    template <class Visit> JournalEnded for_each_committed(Visit &&visit) {
        outcomes_.clear();
        return detail::scan(file_, headers_, checkpoints_, limit_, kept_, outcomes_,
                            std::forward<Visit>(visit))
            .ended;
    }
    Outcome outcome_of(TransactionId id) const {
        const auto found = outcomes_.find(id);
        return found == outcomes_.end() ? Outcome::unknown : found->second;
    }
};
} // namespace gyldan::journal
