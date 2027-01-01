#pragma once
#include <limits>
#include <map>
#include <memory>
#include <gyldan/catalog/catalog.h>

namespace gyldan::journal {
enum class LimitFault {
    frame_numbers,
    chunk_numbers,
    slot_sequences,
    pending_transactions,
    pending_records
};
enum class Misuse {
    transaction_ended,
    transaction_already_open,
    writer_stopped,
    opened_before_fork,
    lock_not_exclusive
};
enum class Oversize { record, commit_body };
enum class HeaderFault {
    cut_short,
    not_gyldan,
    not_a_journal,
    unknown_major,
    bad_length,
    bad_checksum,
    nil_identity,
    unused_not_zero,
    unknown_frame_format,
    bad_chain,
    common_header
};
enum class PositionFault { invalid_encoding, wrong_file, outside_file, invalid_coordinate };
enum class RecoveryFault { untrusted_commit_boundary, recovery_input_changed };

template <class Fault> class Refusal : public std::runtime_error {
    Fault fault_;

  public:
    explicit Refusal(Fault fault, const char *message = "journal refused")
        : std::runtime_error(message), fault_(fault) {}

    Fault fault() const noexcept {
        return fault_;
    }
};

class JournalRefused : public Refusal<HeaderFault> {
    std::optional<catalog::HeaderCheck> check_;
    std::optional<catalog::HeaderDetail> detail_;

  public:
    explicit JournalRefused(HeaderFault fault, std::optional<catalog::HeaderCheck> check = {},
                            std::optional<catalog::HeaderDetail> detail = {})
        : Refusal(fault), check_(check), detail_(detail) {}

    std::optional<catalog::HeaderCheck> common_check() const noexcept {
        return check_;
    }

    const std::optional<catalog::HeaderDetail> &common_detail() const noexcept {
        return detail_;
    }
};

using JournalRecoveryRefused = Refusal<RecoveryFault>;
using JournalLimit = Refusal<LimitFault>;
using InvalidPosition = Refusal<PositionFault>;

class JournalStateError : public std::logic_error {
    Misuse misuse_;

  public:
    explicit JournalStateError(Misuse misuse)
        : std::logic_error("journal state does not permit operation"), misuse_(misuse) {}

    Misuse misuse() const noexcept {
        return misuse_;
    }
};

class TooLarge : public std::length_error {
    Oversize which_;

  public:
    explicit TooLarge(Oversize which)
        : std::length_error("journal payload too large"), which_(which) {}

    Oversize which() const noexcept {
        return which_;
    }
};

template <class Domain, base::UnsignedRepresentation R>
class Quantity : public base::TypedNumber<Quantity<Domain, R>, R> {
    friend struct base::NumberAccess;

    explicit constexpr Quantity(R value) : base::TypedNumber<Quantity<Domain, R>, R>(value) {}

    static constexpr Quantity from_representation(R value) noexcept {
        return Quantity(value);
    }

  public:
    static constexpr Quantity of(R value) noexcept {
        return Quantity(value);
    }
};
using FrameNumber = Quantity<struct FrameDomain, std::uint64_t>;
using ChainPlace = Quantity<struct ChainDomain, std::uint64_t>;
using FrameFormat = Quantity<struct FrameFormatDomain, std::uint32_t>;
using RecordEncoding = Quantity<struct RecordEncodingDomain, std::uint32_t>;
using ChunkIndex = Quantity<struct ChunkIndexDomain, std::uint32_t>;
using ChunkCount = Quantity<struct ChunkCountDomain, std::uint32_t>;
using SlotSequence = Quantity<struct SlotSequenceDomain, std::uint64_t>;

class TransactionId {
    base::Uuid value_;

    explicit TransactionId(base::Uuid value) : value_(value) {}

  public:
    static TransactionId from_uuid(base::Uuid value) {
        return TransactionId(value);
    }

    base::Uuid uuid() const noexcept {
        return value_;
    }

    friend auto operator<=>(const TransactionId &, const TransactionId &) = default;
};
enum class JournalEnd { clean, torn, damaged };
enum class Outcome { committed, aborted, unfinished, unknown };
enum class WriterHealth { healthy, stopped };
enum class Beyond { nothing_more, more, journal_is_shorter };
enum class Found {
    nothing,
    frame_cut_short,
    no_frame_marker,
    length_out_of_bounds,
    bad_frame_checksum,
    bad_padding,
    frame_out_of_sequence,
    not_a_chunk,
    chunk_out_of_place,
    commit_mismatch,
    protected_data_missing
};
enum class ChunkKind { records = 1, commit = 2, abort = 3 };
enum class CommitStage { append, data_sync, slot_write, slot_sync };
enum class Cleanup { not_attempted, completed, failed };

struct PendingLimits {
    std::size_t transactions = 1'000'000;
    std::size_t record_bytes = std::size_t{2} << 30;
};

struct JournalHeader {
    ChainPlace place = ChainPlace::of(0);
    FrameNumber first_frame = FrameNumber::of(0);
    std::optional<catalog::FileId> previous_file;
    FrameFormat frames = FrameFormat::of(1);
    RecordEncoding records = RecordEncoding::of(1);
    friend bool operator==(const JournalHeader &, const JournalHeader &) = default;
};

inline constexpr catalog::FormatVersion format_version{catalog::MajorVersion::of(1),
                                                       catalog::MinorVersion::of(0)};

namespace detail {
inline constexpr std::size_t kind_size = 64;
inline constexpr std::size_t frame_header = 32;
inline constexpr std::size_t chunk_header = 24;
inline constexpr std::size_t slot_size = 128;
inline constexpr std::size_t slots_size = slot_size * 2;
inline constexpr std::size_t position_size = 64;
inline constexpr std::size_t payload_limit = 64U << 20;
// Charge per-record storage as well as payload, even for an empty record.
inline constexpr std::size_t pending_record_overhead = 64;
static_assert(2 * sizeof(base::Bytes) <= pending_record_overhead);
inline constexpr std::array<std::uint8_t, 4> marker{'g', 'j', 'r', 'n'};

inline void check_pending_transactions(std::size_t current, const PendingLimits &limits) {
    if (current >= limits.transactions) {
        throw JournalLimit(LimitFault::pending_transactions,
                           "journal pending transaction limit exceeded");
    }
}

inline std::size_t charge_pending_records(std::size_t current, std::size_t added,
                                          const PendingLimits &limits) {
    if (current > limits.record_bytes || added > limits.record_bytes - current) {
        throw JournalLimit(LimitFault::pending_records, "journal pending record limit exceeded");
    }
    return current + added;
}

template <class N> constexpr auto raw(N value) {
    return base::NumberAccess::raw(value);
}

inline std::uint64_t get(base::ByteView bytes, std::size_t at, std::size_t width) {
    std::uint64_t value = 0;
    for (std::size_t n = 0; n < width; ++n) {
        value = (value << 8) | bytes[at + n];
    }
    return value;
}

inline void put(base::Bytes &bytes, std::size_t at, std::size_t width, std::uint64_t value) {
    for (std::size_t n = width; n != 0; --n) {
        bytes[at + n - 1] = static_cast<std::uint8_t>(value & 255);
        value >>= 8;
    }
}

inline base::Uuid uuid_at(base::ByteView bytes, std::size_t at) {
    base::Uuid::Bytes value{};
    std::copy_n(bytes.begin() + static_cast<std::ptrdiff_t>(at), 16, value.begin());
    return base::Uuid::from_bytes(value);
}

inline void put_uuid(base::Bytes &bytes, std::size_t at, base::Uuid value) {
    std::copy(value.bytes().begin(), value.bytes().end(),
              bytes.begin() + static_cast<std::ptrdiff_t>(at));
}

inline std::size_t aligned(std::size_t n) {
    return (n + 7) & ~std::size_t{7};
}

inline bool zeroes(base::ByteView bytes) {
    return std::ranges::all_of(bytes, [](auto b) { return b == 0; });
}

inline FrameNumber next(FrameNumber number) {
    if (raw(number) == std::numeric_limits<std::uint64_t>::max()) {
        throw JournalLimit(LimitFault::frame_numbers);
    }
    return FrameNumber::of(raw(number) + 1);
}

inline std::uint32_t next_chunk(std::uint32_t value) {
    if (value == std::numeric_limits<std::uint32_t>::max()) {
        throw JournalLimit(LimitFault::chunk_numbers);
    }
    return value + 1;
}
struct PositionAccess;
} // namespace detail

class JournalPosition {
    friend struct detail::PositionAccess;
    catalog::FileId file_;
    base::ByteOffset end_;
    FrameNumber next_;
    base::ByteOffset resume_;
    FrameNumber resume_frame_;
    base::ByteOffset commit_;

    JournalPosition(catalog::FileId file, base::ByteOffset end, FrameNumber next,
                    base::ByteOffset resume, FrameNumber resume_frame, base::ByteOffset commit)
        : file_(file), end_(end), next_(next), resume_(resume), resume_frame_(resume_frame),
          commit_(commit) {}

  public:
    base::Bytes encode() const;
    static JournalPosition decode(base::ByteView);
    friend bool operator==(const JournalPosition &, const JournalPosition &) = default;
};

namespace detail {
struct PositionAccess {
    static JournalPosition make(catalog::FileId file, base::ByteOffset end, FrameNumber next,
                                base::ByteOffset resume, FrameNumber resume_frame,
                                base::ByteOffset commit) {
        return {file, end, next, resume, resume_frame, commit};
    }

    static auto file(const JournalPosition &p) {
        return p.file_;
    }

    static auto end(const JournalPosition &p) {
        return p.end_;
    }

    static auto next(const JournalPosition &p) {
        return p.next_;
    }

    static auto resume(const JournalPosition &p) {
        return p.resume_;
    }

    static auto resume_frame(const JournalPosition &p) {
        return p.resume_frame_;
    }

    static auto commit(const JournalPosition &p) {
        return p.commit_;
    }
};
} // namespace detail

struct CommittedTransaction {
    TransactionId id;
    std::vector<base::Bytes> records;
    base::Bytes commit_body;
    JournalPosition end;
};

// No staged records are retained. A zero-length record still counts.
struct CommitSummary {
    TransactionId id;
    bool has_records;
    base::Bytes commit_body;
    JournalPosition end;
};

struct JournalEnded {
    JournalEnd end;
    JournalPosition good_end;
    Found found;
    base::ByteOffset at;
};

class JournalDamaged : public std::runtime_error {
    Found found_;
    JournalPosition at_;

  public:
    JournalDamaged(Found found, JournalPosition at)
        : std::runtime_error("journal damaged"), found_(found), at_(std::move(at)) {}

    Found found() const noexcept {
        return found_;
    }

    JournalPosition at() const {
        return at_;
    }
};

class CommitOutcomeUnknown : public std::runtime_error {
    std::exception_ptr primary_error_;
    CommitStage stage_;
    Cleanup cleanup_;
    std::exception_ptr cleanup_error_;

  public:
    CommitOutcomeUnknown(std::exception_ptr primary, CommitStage stage, Cleanup cleanup,
                         std::exception_ptr error = {})
        : std::runtime_error("journal commit outcome unknown"), primary_error_(primary),
          stage_(stage), cleanup_(cleanup), cleanup_error_(error) {}

    std::exception_ptr primary_error() const noexcept {
        return primary_error_;
    }

    CommitStage stage() const noexcept {
        return stage_;
    }

    Cleanup cleanup() const noexcept {
        return cleanup_;
    }

    std::exception_ptr cleanup_error() const noexcept {
        return cleanup_error_;
    }
};

struct WriterOptions {
    base::ByteCount buffer = base::ByteCount::kibibytes(64);
    PendingLimits pending_limits{};
};

inline base::ByteCount largest_payload() {
    return base::ByteCount::bytes(detail::payload_limit);
}

inline base::Bytes JournalPosition::encode() const {
    base::Bytes bytes(detail::position_size, 0);
    detail::put_uuid(bytes, 0, file_.uuid());
    detail::put(bytes, 16, 8, detail::raw(end_));
    detail::put(bytes, 24, 8, detail::raw(next_));
    detail::put(bytes, 32, 8, detail::raw(resume_));
    detail::put(bytes, 40, 8, detail::raw(resume_frame_));
    detail::put(bytes, 48, 8, detail::raw(commit_));
    detail::put(bytes, 56, 4, 0x4a504f53);
    detail::put(bytes, 60, 4, detail::raw(base::Crc32c::of(base::ByteView(bytes).first(60))));
    return bytes;
}

inline JournalPosition JournalPosition::decode(base::ByteView bytes) {
    using namespace detail;
    if (bytes.size() != position_size || get(bytes, 56, 4) != 0x4a504f53 ||
        get(bytes, 60, 4) != raw(base::Crc32c::of(bytes.first(60))) || uuid_at(bytes, 0).is_nil()) {
        throw InvalidPosition(PositionFault::invalid_encoding);
    }
    const auto end = get(bytes, 16, 8), resume = get(bytes, 32, 8), commit = get(bytes, 48, 8);
    const auto next = get(bytes, 24, 8), resume_frame = get(bytes, 40, 8);
    if (end % 8 != 0 || resume % 8 != 0 || commit % 8 != 0 || resume > end || commit > end ||
        resume_frame > next || ((resume == end) != (resume_frame == next))) {
        throw InvalidPosition(PositionFault::invalid_coordinate);
    }
    return {catalog::FileId::from_uuid(uuid_at(bytes, 0)),
            base::ByteOffset::at(end),
            FrameNumber::of(next),
            base::ByteOffset::at(resume),
            FrameNumber::of(resume_frame),
            base::ByteOffset::at(commit)};
}

} // namespace gyldan::journal
