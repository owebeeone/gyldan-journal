#include <gtest/gtest.h>
#include <gyldan/journal/journal.h>
#include <gyldan/testing/reason.h>
#include <gyldan/testing/worlds.h>
#include <filesystem>
#include <random>
namespace j = gyldan::journal;
namespace c = gyldan::catalog;
namespace f = gyldan::files;
namespace b = gyldan::base;
using Count = b::ByteCount;
using Offset = b::ByteOffset;

struct RecoveryReadFence {
    Offset data;
    Offset boundary;
    Offset suffix;
    std::vector<f::ByteRange> writes;
};

template <class File> struct RecoveryFenceFile {
    File file;
    std::shared_ptr<RecoveryReadFence> fence;

    auto length() const {
        return file.length();
    }

    b::Bytes read(Offset at, Count count) const {
        const auto end = at + count;
        const bool header = end <= fence->data;
        const bool boundary = at >= fence->boundary && end <= fence->suffix;
        const bool suffix = at >= fence->suffix;
        if (!header && !boundary && !suffix) {
            throw std::logic_error("recovery crossed independently admitted prefix");
        }
        return file.read(at, count);
    }

    void append(b::ByteView bytes) {
        file.append(bytes);
    }

    void write_at(Offset at, b::ByteView bytes) {
        fence->writes.push_back({at, Count::bytes(bytes.size())});
        file.write_at(at, bytes);
    }

    auto sync() {
        return file.sync();
    }

    void truncate(Count count) {
        file.truncate(count);
    }

    auto allocate(Count count) {
        return file.allocate(count);
    }

    void make_read_only() {
        file.make_read_only();
    }

    auto physical() const {
        return file.physical();
    }

    auto names() const {
        return file.names();
    }
};

template <class Folder> struct RecoveryFenceReopen {
    Folder *folder;
    f::FileName name;
    std::shared_ptr<RecoveryReadFence> fence;

    auto operator()() const {
        return RecoveryFenceFile<typename Folder::file>{folder->open(name), fence};
    }
};

static b::Uuid uuid(std::uint64_t n) {
    b::Uuid::Bytes bytes{};
    for (std::size_t at = 0; at < 8; ++at) {
        bytes[15 - at] = static_cast<std::uint8_t>(n & 255);
        n >>= 8;
    }
    return b::Uuid::from_bytes(bytes);
}

static j::TransactionId tx(std::uint64_t n) {
    return j::TransactionId::from_uuid(uuid(n));
}

static c::CommonHeader common() {
    return {c::FileKind::journal(),
            gyldan::journal::format_version,
            c::CommonVersion::current(),
            c::DatabaseId::from_uuid(uuid(1)),
            c::FileId::from_uuid(uuid(10)),
            c::UnitId::from_uuid(uuid(1)),
            c::FileRole::root_journal,
            c::Coordinates::none(),
            {},
            {}};
}

static b::Bytes bytes(std::string_view text) {
    return {text.begin(), text.end()};
}

struct MemoryWorld {
    static constexpr std::string_view name = "Memory";
    using Folders = f::MemoryFolders;

    static auto setup(Folders &folders, const std::filesystem::path &root) {
        return folders.make(f::FolderPath::from_native(root));
    }
};

struct DiskWorld {
    static constexpr std::string_view name = "Disk";
    using Folders = f::DiskFolders;

    static auto setup(Folders &folders, const std::filesystem::path &root) {
        std::filesystem::create_directories(root);
        return folders.open(f::FolderPath::from_native(root));
    }
};

template <class World> class JournalContract : public ::testing::Test {
  protected:
    typename World::Folders folders;
    std::filesystem::path root =
        std::filesystem::temp_directory_path() / ("journal-" + f::SystemUuidSource{}.next().text());
    typename World::Folders::folder folder = World::setup(folders, root);
    using Folder = typename World::Folders::folder;
    using File = typename Folder::file;
    using Lock = typename Folder::lock;
    using Reopen = j::FileReopener<Folder>;
    using Traits = j::JournalTraits<File, Lock, f::FixedProcess, Reopen>;
    f::FixedProcess process = f::FixedProcess::identified_by(uuid(900));
    f::FileName filename = f::FileName::from_native("stream.jrnl");
    c::Catalog<c::CatalogTraits<Folder>> catalog{folder, j::kind_readers()};
    Lock held{typename Lock::name_type{
        folder, f::FileName::from_native(
                    std::string(c::lock_file_of(common().database, common().unit).text()))}};

    void create(j::JournalHeader header = {}) {
        c::NamingContext context{c::DatabaseStem::from_text("stream"),
                                 {common().database, common().unit, {}}};
        ASSERT_EQ(j::create_journal(catalog, context, common(), header).outcome,
                  f::Creation::created);
    }

    auto writer(j::WriterOptions options = {}) {
        return j::JournalWriter<Traits>::open(folder.open(filename), held, process,
                                              Reopen{&folder, filename}, options);
    }

    auto reader() {
        return j::JournalReader<File>::open(folder.open(filename, {f::FileAccess::read_only}));
    }

    auto read_all() {
        std::vector<j::CommittedTransaction> transactions;
        auto scan = reader();
        auto ended = scan.for_each_committed([&](j::CommittedTransaction transaction) {
            transactions.push_back(std::move(transaction));
        });
        EXPECT_EQ(ended.end, j::JournalEnd::clean);
        return transactions;
    }

    ~JournalContract() override {
        std::error_code ignored;
        std::filesystem::remove_all(root, ignored);
    }
};

using Worlds = gyldan::testing::WorldList<MemoryWorld, DiskWorld>;
GYLDAN_WORLD_TESTS(JournalContract, Worlds);

struct AppendFault {
    bool next = false;
    Count prefix = Count::bytes(3);
};

template <class File> struct StagingFaultFile {
    File file;
    std::shared_ptr<AppendFault> fault;

    auto length() const {
        return file.length();
    }

    auto read(Offset at, Count count) const {
        return file.read(at, count);
    }

    void append(b::ByteView data) {
        if (std::exchange(fault->next, false)) {
            file.append(data.first(std::min<std::size_t>(
                data.size(), static_cast<std::size_t>(b::NumberAccess::raw(fault->prefix)))));
            throw f::IoError(f::IoFault::append, std::make_error_code(std::errc::io_error),
                             f::IoSubject::system(f::SystemResource::address_space));
        }
        file.append(data);
    }

    void write_at(Offset at, b::ByteView data) {
        file.write_at(at, data);
    }

    auto sync() {
        return file.sync();
    }

    void truncate(Count count) {
        file.truncate(count);
    }

    auto allocate(Count count) {
        return file.allocate(count);
    }

    void make_read_only() {
        file.make_read_only();
    }

    auto physical() const {
        return file.physical();
    }

    auto names() const {
        return file.names();
    }
};

template <class Folder> struct FaultReopen {
    Folder *folder;
    f::FileName name;
    std::shared_ptr<AppendFault> fault;

    auto operator()() const {
        return StagingFaultFile<typename Folder::file>{folder->open(name), fault};
    }
};

TYPED_TEST(JournalContract,
           DefiniteStagingFailureResumesWithFreshWriterAndPreservesInterveningCommit) {
    this->create();
    using Folder = typename TestFixture::Folder;
    using Reopen = FaultReopen<Folder>;
    using File = StagingFaultFile<typename TestFixture::File>;
    using Traits = j::JournalTraits<File, typename TestFixture::Lock, f::FixedProcess, Reopen>;
    using Writer = j::JournalWriter<Traits>;
    auto fault = std::make_shared<AppendFault>();
    const Reopen reopen{&this->folder, this->filename, fault};
    auto writer = Writer::open(reopen(), this->held, this->process, reopen, {Count::bytes(1)});
    auto seed = writer.begin(tx(1));
    seed.commit();
    auto failed = writer.begin(tx(2));
    fault->next = true;
    EXPECT_THROW(failed.add(b::view_of("partially written record")), f::IoError);
    auto input = writer.staging_failure(tx(2));
    failed.rollback();
    EXPECT_EQ(writer.health(), j::WriterHealth::stopped);
    const auto copied_name = f::FileName::from_native("copied-failed.jrnl");
    const auto original_file = this->folder.open(this->filename);
    const auto copied_bytes = original_file.read(Offset::zero(), original_file.length());
    this->folder.create(copied_name, [&](auto &copied) { copied.append(copied_bytes); });
    const Reopen copied{&this->folder, copied_name, fault};
    EXPECT_EQ(gyldan::testing::reason_of(&j::JournalRecoveryRefused::fault,
                                         [&] {
                                             Writer::resume_after_staging_failure(
                                                 copied(), this->held, this->process, copied,
                                                 input);
                                         }),
              j::RecoveryFault::recovery_input_changed);
    EXPECT_EQ(copied().read(Offset::zero(), Count::bytes(copied_bytes.size())), copied_bytes);
    // An independent writer can repair and commit before the original caller
    // retries. The old opaque failure proof must preserve this entire history.
    auto independent = Writer::open(reopen(), this->held, this->process, reopen);
    auto other = independent.begin(tx(3));
    other.add(b::view_of("intervening"));
    const auto other_end = other.commit();
    auto resumed =
        Writer::resume_after_staging_failure(reopen(), this->held, this->process, reopen, input);
    EXPECT_EQ(resumed.last_commit(), tx(3));
    EXPECT_EQ(writer.health(), j::WriterHealth::stopped);
    auto next = resumed.begin(tx(4));
    next.add(b::view_of("same session retry"));
    const auto next_end = next.commit();
    auto later = resumed.begin(tx(5));
    later.add(b::view_of("second later commit"));
    const auto later_end = later.commit();
    const auto all = this->read_all();
    ASSERT_EQ(all.size(), 4U);
    EXPECT_EQ(all[0].id, tx(1));
    EXPECT_EQ(all[1].id, tx(3));
    EXPECT_EQ(all[2].id, tx(4));
    EXPECT_EQ(all[3].id, tx(5));
    EXPECT_EQ(all[1].end, other_end);
    EXPECT_EQ(all[2].end, next_end);
    EXPECT_EQ(all[3].end, later_end);
    EXPECT_THROW(writer.staging_failure(tx(3)), j::JournalStateError);
}

TYPED_TEST(JournalContract, FreshPreparationFinalizesRecoveredInterleavingAtCheckpointEof) {
    this->create();
    using Reopen = FaultReopen<typename TestFixture::Folder>;
    using File = StagingFaultFile<typename TestFixture::File>;
    using Traits = j::JournalTraits<File, typename TestFixture::Lock, f::FixedProcess, Reopen>;
    using Writer = j::JournalWriter<Traits>;
    auto fault = std::make_shared<AppendFault>();
    const Reopen reopen{&this->folder, this->filename, fault};
    auto writer = Writer::open(reopen(), this->held, this->process, reopen, {Count::bytes(1)});
    auto abandoned = writer.begin(tx(1));
    abandoned.add(b::view_of("active before acknowledged commit"));
    auto acknowledged = writer.begin(tx(2));
    const auto kept = acknowledged.commit();
    EXPECT_LT(j::detail::PositionAccess::resume(kept), j::detail::PositionAccess::end(kept));
    fault->next = true;
    fault->prefix = Count::zero();
    EXPECT_THROW(abandoned.add(b::view_of("nothing emitted")), f::IoError);
    auto proof = writer.staging_failure(tx(1));
    abandoned.rollback();
    EXPECT_EQ(reopen().length(),
              Count::bytes(j::detail::raw(j::detail::PositionAccess::end(kept))));
    auto resumed =
        Writer::resume_after_staging_failure(reopen(), this->held, this->process, reopen, proof);
    auto next = resumed.begin(tx(3));
    next.add(b::view_of("after recovered abort"));
    const auto ended = next.commit();
    auto reader = this->reader();
    std::vector<j::CommittedTransaction> all;
    EXPECT_EQ(
        reader.for_each_committed([&](auto committed) { all.push_back(std::move(committed)); }).end,
        j::JournalEnd::clean);
    ASSERT_EQ(all.size(), 2U);
    EXPECT_EQ(all.front().end, kept);
    EXPECT_EQ(all.back().end, ended);
    EXPECT_EQ(reader.outcome_of(tx(1)), j::Outcome::aborted);
    EXPECT_TRUE(reader.latest_commit_follows(kept, tx(2), tx(3), ended));
}

TYPED_TEST(JournalContract, LatestSuccessorProofDoesNotReadOrdinaryRecordFrames) {
    this->create();
    auto writer = this->writer({Count::bytes(1)});
    const auto beginning = writer.position();
    auto transaction = writer.begin(tx(1));
    transaction.add(b::view_of("first record"));
    transaction.add(b::view_of("second record"));
    const auto end = transaction.commit();
    const auto data = j::detail::PositionAccess::end(beginning);
    const auto tail_commit = j::detail::PositionAccess::commit(end);
    ASSERT_LT(data, tail_commit);
    auto fence =
        std::make_shared<RecoveryReadFence>(RecoveryReadFence{data, tail_commit, tail_commit, {}});
    using File = RecoveryFenceFile<typename TestFixture::File>;
    auto reader = j::JournalReader<File>::open(
        {this->folder.open(this->filename, {f::FileAccess::read_only}), fence});
    EXPECT_TRUE(reader.latest_commit_follows(beginning, {}, tx(1), end));
}

TYPED_TEST(JournalContract, LatestSuccessorProofChecksBetweenSparseRecoveredSlots) {
    this->create();
    auto file = this->folder.open(this->filename);
    const auto headers = j::detail::read_headers(file);
    auto writer = this->writer();
    const auto first = writer.begin(tx(1)).commit();
    const auto saved = file.read(headers.layout.body, Count::bytes(2 * j::detail::slot_size));
    const auto second = writer.begin(tx(2)).commit();
    const auto third = writer.begin(tx(3)).commit();
    file.write_at(headers.layout.body, saved);
    file.sync();

    auto reopened = this->writer();
    reopened.prepare();
    ASSERT_EQ(reopened.position(), third);
    const auto checkpoints = j::detail::read_checkpoints(file, headers);
    ASSERT_TRUE(checkpoints.older);
    ASSERT_EQ(checkpoints.older->position, first);

    auto reader = this->reader();
    EXPECT_FALSE(reader.latest_commit_follows(first, tx(1), tx(3), third));
    EXPECT_TRUE(reader.latest_commit_follows(second, tx(2), tx(3), third));
}

TYPED_TEST(JournalContract, ExplicitHistoricalPrefixIgnoresOnlyLaterProtectedTail) {
    this->create();
    auto writer = this->writer({Count::bytes(1)});
    const auto beginning = writer.position();
    auto first = writer.begin(tx(1));
    first.add(b::view_of("required historical record"));
    const auto required = first.commit(b::view_of("required body"));
    auto later = writer.begin(tx(2));
    later.add(b::view_of("later record"));
    later.commit(b::view_of("later logical document is outside the requested prefix"));
    auto file = this->folder.open(this->filename);
    const auto complete = file.read(Offset::zero(), file.length());
    file.truncate(Count::bytes(j::detail::raw(j::detail::PositionAccess::end(required))));
    auto prefix = this->reader();
    EXPECT_EQ(prefix.for_each_committed([](const auto &) {}).end, j::JournalEnd::damaged);

    struct RequiredBoundary {};

    unsigned visited = 0;
    EXPECT_THROW(prefix.for_each_committed_prefix([&](const auto &committed) {
        ++visited;
        EXPECT_EQ(committed.id, tx(1));
        EXPECT_EQ(committed.end, required);
        EXPECT_EQ(committed.records, std::vector<b::Bytes>{bytes("required historical record")});
        throw RequiredBoundary{};
    }),
                 RequiredBoundary);
    EXPECT_EQ(visited, 1U);
    EXPECT_EQ(prefix.outcome_of(tx(1)), j::Outcome::unknown);
    file.append(b::ByteView(complete).subspan(
        static_cast<std::size_t>(b::NumberAccess::raw(file.length()))));
    file.write_at(j::detail::PositionAccess::end(required), b::Bytes{0xff});
    auto malformed_later = this->reader();
    EXPECT_THROW(
        malformed_later.for_each_committed_prefix([](const auto &) { throw RequiredBoundary{}; }),
        RequiredBoundary);
    EXPECT_EQ(
        malformed_later.for_each_committed([](const auto &) {}, j::OutcomeRetention::discard).end,
        j::JournalEnd::damaged);
    EXPECT_EQ(malformed_later.outcome_of(tx(1)), j::Outcome::unknown);
    file.write_at(j::detail::PositionAccess::end(beginning), b::Bytes{0xff});
    auto damaged_prefix = this->reader();
    EXPECT_EQ(damaged_prefix
                  .for_each_committed_prefix([](const auto &) {
                      ADD_FAILURE() << "damaged required prefix was delivered";
                  })
                  .end,
              j::JournalEnd::damaged);
}

TYPED_TEST(JournalContract, EmptyAndInterleavedTransactionsRoundTripAndReuseIds) {
    auto header = j::JournalHeader{};
    header.records = j::RecordEncoding::of(0xfedcba98);
    this->create(header);
    auto writer = this->writer({Count::bytes(1)});
    EXPECT_EQ(writer.header().records, header.records);
    EXPECT_FALSE(writer.last_commit());
    auto a = writer.begin(tx(1));
    a.add(b::view_of("a"));
    auto z = writer.begin(tx(2));
    z.add({});
    EXPECT_THROW(writer.begin(tx(1)), j::JournalStateError);
    auto first = z.commit({});
    auto third = writer.begin(tx(3));
    third.commit(b::view_of("no records"));
    a.add(b::view_of("b"));
    auto last = a.commit(b::view_of("body"));
    EXPECT_EQ(writer.position(), last);
    EXPECT_EQ(writer.last_commit(), tx(1));
    EXPECT_THROW(a.add({}), j::JournalStateError);
    auto again = writer.begin(tx(1));
    again.commit(b::view_of("reuse"));
    auto scan = this->reader();
    std::vector<j::CommittedTransaction> result;
    EXPECT_EQ(scan.for_each_committed([&](auto value) { result.push_back(std::move(value)); }).end,
              j::JournalEnd::clean);
    ASSERT_EQ(result.size(), 4U);
    EXPECT_EQ(result[0].id, tx(2));
    ASSERT_EQ(result[0].records.size(), 1U);
    EXPECT_TRUE(result[0].records[0].empty());
    EXPECT_EQ(result[1].commit_body, bytes("no records"));
    EXPECT_TRUE(result[1].records.empty());
    EXPECT_EQ(result[2].records, (std::vector{bytes("a"), bytes("b")}));
    EXPECT_EQ(result[2].commit_body, bytes("body"));
    EXPECT_EQ(result[3].commit_body, bytes("reuse"));
    EXPECT_EQ(scan.outcome_of(tx(1)), j::Outcome::committed);
    std::vector<j::CommitSummary> summaries;
    EXPECT_EQ(scan.for_each_commit_summary([&](auto row) {
                  summaries.push_back(std::move(row));
              }).end, j::JournalEnd::clean);
    ASSERT_EQ(summaries.size(), result.size());
    for (std::size_t i = 0; i < result.size(); ++i) {
        EXPECT_EQ(summaries[i].id, result[i].id);
        EXPECT_EQ(summaries[i].end, result[i].end);
        EXPECT_EQ(summaries[i].commit_body, result[i].commit_body);
        EXPECT_EQ(summaries[i].has_records, !result[i].records.empty());
    }
    EXPECT_EQ(scan.outcome_of(tx(1)), j::Outcome::unknown);
    EXPECT_EQ(j::JournalPosition::decode(first.encode()), first);
    auto from = j::JournalReader<typename TestFixture::File>::open_from(
        this->folder.open(this->filename), first);
    std::vector<j::TransactionId> ids;
    from.for_each_committed([&](const auto &transaction) { ids.push_back(transaction.id); });
    EXPECT_EQ(ids, (std::vector{tx(3), tx(1), tx(1)}));
    std::size_t next = 1;
    EXPECT_EQ(from.for_each_commit_summary([&](const auto &row) {
                  const auto &expected = result.at(next++);
                  EXPECT_EQ(row.end, expected.end);
                  EXPECT_EQ(row.has_records, !expected.records.empty());
              }).end, j::JournalEnd::clean);
    EXPECT_EQ(next, result.size());
    next = 1;
    EXPECT_EQ(from.for_each_record_stream([&](const auto &row, const auto &enumerate) {
                  const auto &expected = result.at(next++);
                  std::vector<b::Bytes> records;
                  enumerate([&](b::ByteView bytes) {
                      records.emplace_back(bytes.begin(), bytes.end());
                  });
                  EXPECT_EQ(records, expected.records);
                  EXPECT_EQ(row.end, expected.end);
                  EXPECT_EQ(row.commit_body, expected.commit_body);
              }).end, j::JournalEnd::clean);
    EXPECT_EQ(next, result.size());
    EXPECT_EQ(from.outcome_of(tx(2)), j::Outcome::unknown);
}

TYPED_TEST(JournalContract, StreamReadsLocatedRecordsAfterReaderRelease) {
    if constexpr (f::PinnableFile<typename TestFixture::File>) {
        this->create();
        const std::vector<b::Bytes> records{bytes("first"), {}, b::Bytes(65537, 42)};
        {
            auto writer = this->writer({Count::bytes(1)});
            auto attempt = writer.begin(tx(1));
            for (const auto &record : records) {
                attempt.add(record);
            }
            attempt.commit({});
        }
        std::vector<std::pair<Offset, std::uint32_t>> locations;
        std::function<void()> verify;
        const auto scan = this->reader().for_each_record_stream([&](const auto &, const auto &range) {
            const auto pin = range.index();
            range.located([&](b::ByteView data, Offset at) {
                locations.emplace_back(at, static_cast<std::uint32_t>(data.size()));
            });
            verify = [&, pin] {
                typename std::remove_reference_t<decltype(*pin)>::Window window;
                for (const auto i : {2U, 0U, 1U, 2U}) {
                    const auto [at, size] = locations.at(i);
                    const auto data = pin->read_at(at, size, window);
                    EXPECT_EQ(b::Bytes(data.begin(), data.end()), records.at(i));
                }
            };
        });
        ASSERT_EQ(scan.end, j::JournalEnd::clean);
        ASSERT_EQ(locations.size(), records.size());
        verify();
    }
}

TYPED_TEST(JournalContract, StreamDetectsReplacedPayloadWithValidFrameChecksum) {
    this->create();
    auto writer = this->writer({Count::bytes(1)});
    const auto start = writer.position();
    auto attempt = writer.begin(tx(1));
    attempt.add(b::view_of("old"));
    attempt.commit({});
    auto file = this->folder.open(this->filename);
    auto scan = this->reader();
    if constexpr (f::PinnableFile<typename TestFixture::File>) {
        std::function<b::Bytes()> load;
        this->reader().for_each_record_stream([&](const auto &, const auto &range) {
            const auto index = range.template index<true>();
            range.located([&](b::ByteView data, Offset at) { index->keep(at, data); });
            load = [index] {
                typename std::remove_reference_t<decltype(*index)>::Window window;
                const auto data = index->read(0, window);
                return b::Bytes(data.begin(), data.end());
            };
        });
        EXPECT_EQ(load(), bytes("old"));
        const auto replacement = j::encode_frame(j::detail::PositionAccess::next(start),
            j::encode_records(tx(1), j::ChunkIndex::of(0), {bytes("new")}));
        file.write_at(j::detail::PositionAccess::end(start), replacement);
        EXPECT_THROW(load(), j::JournalRecoveryRefused);
        file.write_at(j::detail::PositionAccess::end(start),
            j::encode_frame(j::detail::PositionAccess::next(start),
                j::encode_records(tx(1), j::ChunkIndex::of(0), {bytes("old")})));
    }
    EXPECT_THROW(scan.for_each_record_stream([&](const auto &, const auto &enumerate) {
        const auto replacement = j::encode_frame(j::detail::PositionAccess::next(start),
            j::encode_records(tx(1), j::ChunkIndex::of(0), {bytes("new")}));
        file.write_at(j::detail::PositionAccess::end(start), replacement);
        enumerate([](b::ByteView) {});
    }), j::JournalRecoveryRefused);
}

TYPED_TEST(JournalContract, RollbackDestructionAndIncompleteTransactionsNeverCommit) {
    this->create();
    auto writer = this->writer({Count::bytes(1)});
    auto untouched = writer.begin(tx(1));
    untouched.rollback();
    EXPECT_TRUE(this->read_all().empty());
    {
        auto streamed = writer.begin(tx(2));
        streamed.add(b::view_of("streamed"));
    }
    auto done = writer.begin(tx(3));
    done.commit();
    auto scan = this->reader();
    std::vector<j::TransactionId> ids;
    scan.for_each_committed([&](const auto &value) { ids.push_back(value.id); });
    EXPECT_EQ(ids, (std::vector{tx(3)}));
    EXPECT_EQ(scan.outcome_of(tx(2)), j::Outcome::aborted);
    EXPECT_EQ(scan.outcome_of(tx(1)), j::Outcome::unknown);
}

TYPED_TEST(JournalContract, CleanReopenPositionsAndNoFrameBeyondComparison) {
    this->create();
    auto writer = this->writer();
    auto a = writer.begin(tx(1));
    a.add(b::view_of("record"));
    auto saved = a.commit();
    EXPECT_EQ(j::JournalReader<typename TestFixture::File>::beyond(
                  this->folder.open(this->filename), saved),
              j::Beyond::nothing_more);
    auto btx = writer.begin(tx(2));
    btx.commit();
    EXPECT_EQ(j::JournalReader<typename TestFixture::File>::beyond(
                  this->folder.open(this->filename), saved),
              j::Beyond::more);
    auto reopened = this->writer();
    EXPECT_EQ(reopened.last_commit(), tx(2));
    auto end = reopened.position();
    auto next = reopened.begin(tx(3));
    next.commit();
    auto from = j::JournalReader<typename TestFixture::File>::open_from(
        this->folder.open(this->filename), end);
    std::vector<j::TransactionId> ids;
    from.for_each_committed([&](const auto &value) { ids.push_back(value.id); });
    EXPECT_EQ(ids, (std::vector{tx(3)}));
}

TYPED_TEST(JournalContract, CatalogKindReaderUsesImmutableHeaderOnly) {
    this->create();
    const auto inventory = this->catalog.scan();
    ASSERT_EQ(inventory.databases().size(), 1U);
    const auto found = inventory.database(common().database)->root_journal();
    ASSERT_TRUE(found);
    EXPECT_EQ(found->metadata.lifetime, c::Lifetime::written);
    EXPECT_FALSE(found->metadata.closed_contents);
    EXPECT_EQ(found->layout.kind.count, Count::bytes(64));
}

TYPED_TEST(JournalContract, InvalidEndSlotRefusesWriterAndLeavesEveryByte) {
    this->create();
    auto writer = this->writer();
    auto transaction = writer.begin(tx(1));
    transaction.commit();
    auto file = this->folder.open(this->filename);
    const auto headers = j::detail::read_headers(file);
    auto bad = file.read(headers.layout.body, Count::bytes(1));
    bad[0] ^= 1;
    file.write_at(headers.layout.body, bad);
    auto before = file.read(Offset::zero(), file.length());
    EXPECT_EQ(
        gyldan::testing::reason_of(&j::JournalRecoveryRefused::fault, [&] { this->writer(); }),
        j::RecoveryFault::untrusted_commit_boundary);
    EXPECT_EQ(file.read(Offset::zero(), file.length()), before);
    auto read = this->reader();
    EXPECT_EQ(read.protection(), j::Protection::untrusted);
    EXPECT_EQ(this->read_all().size(), 1U);
}

TYPED_TEST(JournalContract, BoundedCheckpointRepairReadsOnlyCertifiedBoundaryAndRequiredSuffix) {
    this->create();
    auto writer = this->writer();
    auto old = writer.begin(tx(1));
    old.add(b::view_of("obsolete record before certified state"));
    old.commit();
    auto represented = writer.begin(tx(2));
    represented.add(b::view_of("represented record must not be decoded"));
    const auto seed = represented.commit();
    auto required = writer.begin(tx(3));
    required.add(b::view_of("required replay transaction"));
    const auto expected = required.commit();
    auto file = this->folder.open(this->filename);
    const auto headers = j::detail::read_headers(file);
    const auto complete = file.read(Offset::zero(), file.length());
    using File = RecoveryFenceFile<typename TestFixture::File>;
    using Reopen = RecoveryFenceReopen<typename TestFixture::Folder>;
    using Traits = j::JournalTraits<File, typename TestFixture::Lock, f::FixedProcess, Reopen>;
    using Writer = j::JournalWriter<Traits>;
    for (const bool both : {false, true}) {
        SCOPED_TRACE(both);
        file.write_at(Offset::zero(), complete);
        file.write_at(headers.layout.body, bytes("X"));
        if (both) {
            file.write_at(headers.layout.body + Count::bytes(j::detail::slot_size), bytes("X"));
        }
        auto fence = std::make_shared<RecoveryReadFence>(
            RecoveryReadFence{headers.data,
                              j::detail::PositionAccess::commit(seed),
                              j::detail::PositionAccess::resume(seed),
                              {}});
        const Reopen reopen{&this->folder, this->filename, fence};
        auto reader = j::JournalReader<File>::open(reopen());
        std::vector<j::TransactionId> visited;
        auto check = j::JournalReader<File>::open(reopen());
        static_cast<void>(std::move(check).template recovery_input_from<true>(
            seed, tx(2), [&](const auto &summary, const auto &records) {
                EXPECT_EQ(summary.id, tx(3));
                records([](b::ByteView) {});
                visited.push_back(summary.id);
            }));
        EXPECT_EQ(visited, std::vector{tx(3)});
        visited.clear();
        auto proof = std::move(reader).recovery_input_from(
            seed, tx(2), [&](const auto &transaction) { visited.push_back(transaction.id); });
        EXPECT_EQ(visited, std::vector{tx(3)});
        auto repaired =
            Writer::recover_open(reopen(), this->held, this->process, reopen, std::move(proof));
        EXPECT_EQ(repaired.last_commit(), tx(3));
        EXPECT_EQ(repaired.position(), expected);
        ASSERT_EQ(fence->writes.size(), both ? 2U : 1U);
        if (both) {
            const auto &suffix = fence->writes.front();
            EXPECT_EQ(suffix.from, j::detail::PositionAccess::end(seed));
            EXPECT_EQ(suffix.from + suffix.count, j::detail::PositionAccess::end(expected));
        }
        const auto &slots = fence->writes.back();
        EXPECT_EQ(slots.from, headers.layout.body);
        EXPECT_EQ(slots.from + slots.count, headers.data);
        EXPECT_EQ(
            file.read(headers.data,
                      Count::bytes(complete.size() -
                                   static_cast<std::size_t>(j::detail::raw(headers.data)))),
            b::Bytes(complete.begin() + static_cast<std::ptrdiff_t>(j::detail::raw(headers.data)),
                     complete.end()));
    }
}

TYPED_TEST(JournalContract, BoundedCheckpointProofRejectsChangedSuffixEndAndPhysicalFile) {
    this->create();
    auto writer = this->writer();
    auto represented = writer.begin(tx(1));
    represented.add(b::view_of("covered by certificate"));
    const auto seed = represented.commit();
    auto later = writer.begin(tx(2));
    later.add(b::view_of("required suffix"));
    later.commit();
    auto file = this->folder.open(this->filename);
    const auto headers = j::detail::read_headers(file);
    file.write_at(headers.layout.body, bytes("X"));
    const auto original = file.read(Offset::zero(), file.length());
    using File = RecoveryFenceFile<typename TestFixture::File>;
    using Reopen = RecoveryFenceReopen<typename TestFixture::Folder>;
    using Traits = j::JournalTraits<File, typename TestFixture::Lock, f::FixedProcess, Reopen>;
    using Writer = j::JournalWriter<Traits>;
    auto fence = std::make_shared<RecoveryReadFence>(
        RecoveryReadFence{headers.data,
                          j::detail::PositionAccess::commit(seed),
                          j::detail::PositionAccess::resume(seed),
                          {}});
    const Reopen reopen{&this->folder, this->filename, fence};
    const auto capture = [&] {
        return j::JournalReader<File>::open(reopen()).recovery_input_from(seed, tx(1),
                                                                          [](const auto &) {});
    };
    {
        auto proof = capture();
        file.write_at(j::detail::PositionAccess::end(seed), bytes("X"));
        const auto changed = file.read(Offset::zero(), file.length());
        EXPECT_EQ(gyldan::testing::reason_of(&j::JournalRecoveryRefused::fault,
                                             [&] {
                                                 Writer::recover_open(reopen(), this->held,
                                                                      this->process, reopen,
                                                                      std::move(proof));
                                             }),
                  j::RecoveryFault::recovery_input_changed);
        EXPECT_EQ(file.read(Offset::zero(), file.length()), changed);
    }
    file.write_at(Offset::zero(), original);
    {
        auto proof = capture();
        file.append(bytes("growth"));
        EXPECT_EQ(gyldan::testing::reason_of(&j::JournalRecoveryRefused::fault,
                                             [&] {
                                                 Writer::recover_open(reopen(), this->held,
                                                                      this->process, reopen,
                                                                      std::move(proof));
                                             }),
                  j::RecoveryFault::recovery_input_changed);
    }
    file.truncate(Count::bytes(original.size()));
    {
        auto proof = capture();
        const auto copied_name = f::FileName::from_native("copied-bounded.jrnl");
        this->folder.create(copied_name, [&](auto &copy) { copy.append(original); });
        const Reopen copied{&this->folder, copied_name, fence};
        EXPECT_EQ(gyldan::testing::reason_of(&j::JournalRecoveryRefused::fault,
                                             [&] {
                                                 Writer::recover_open(copied(), this->held,
                                                                      this->process, copied,
                                                                      std::move(proof));
                                             }),
                  j::RecoveryFault::recovery_input_changed);
    }
    {
        auto proof = capture();
        file.write_at(headers.layout.body, bytes("Y"));
        EXPECT_EQ(gyldan::testing::reason_of(&j::JournalRecoveryRefused::fault,
                                             [&] {
                                                 Writer::recover_open(reopen(), this->held,
                                                                      this->process, reopen,
                                                                      std::move(proof));
                                             }),
                  j::RecoveryFault::recovery_input_changed);
    }
    file.write_at(Offset::zero(), original);
    {
        auto proof = capture();
        file.write_at(j::detail::PositionAccess::commit(seed) +
                          Count::bytes(j::detail::frame_header),
                      bytes("X"));
        EXPECT_EQ(gyldan::testing::reason_of(&j::JournalRecoveryRefused::fault,
                                             [&] {
                                                 Writer::recover_open(reopen(), this->held,
                                                                      this->process, reopen,
                                                                      std::move(proof));
                                             }),
                  j::RecoveryFault::recovery_input_changed);
    }
    EXPECT_TRUE(fence->writes.empty());
}

TYPED_TEST(JournalContract,
           BoundedCheckpointRepairRefusesTornRequiredDataAndMissingProtectedClaim) {
    this->create();
    auto writer = this->writer();
    auto represented = writer.begin(tx(1));
    const auto seed = represented.commit();
    auto later = writer.begin(tx(2));
    later.add(b::view_of("required full data"));
    later.commit();
    auto file = this->folder.open(this->filename);
    const auto headers = j::detail::read_headers(file);
    // Latest (slot zero) remains valid and claims the truncated required data.
    file.write_at(headers.layout.body + Count::bytes(j::detail::slot_size), bytes("X"));
    file.truncate(Count::bytes(j::detail::raw(file.length()) - 1));
    auto before = file.read(Offset::zero(), file.length());
    EXPECT_THROW(this->reader().recovery_input_from(seed, tx(1), [](const auto &) {}),
                 j::JournalDamaged);
    EXPECT_EQ(file.read(Offset::zero(), file.length()), before);
    // With both slots torn, a damaged suffix still cannot authorize a cut.
    file.write_at(headers.layout.body, bytes("X"));
    before = file.read(Offset::zero(), file.length());
    EXPECT_THROW(this->reader().recovery_input_from(seed, tx(1), [](const auto &) {}),
                 j::JournalDamaged);
    EXPECT_EQ(file.read(Offset::zero(), file.length()), before);
}

TYPED_TEST(JournalContract, ExplicitCleanRecoveryRestoresTornSlotsAndPreservesAllFrames) {
    this->create();
    auto writer = this->writer();
    auto first = writer.begin(tx(1));
    first.add(b::view_of("first"));
    first.commit();
    auto second = writer.begin(tx(2));
    second.add(b::view_of("second"));
    second.commit();
    auto file = this->folder.open(this->filename);
    const auto headers = j::detail::read_headers(file);
    const auto original_frames = file.read(
        headers.data, Count::bytes(j::detail::raw(file.length()) - j::detail::raw(headers.data)));
    // Both damaged slots are repairable only through the complete clean
    // native+caller capture; ordinary write admission still refuses.
    file.write_at(headers.layout.body, bytes("X"));
    file.write_at(headers.layout.body + Count::bytes(j::detail::slot_size), bytes("X"));
    EXPECT_THROW(this->writer(), j::JournalRecoveryRefused);
    std::vector<j::TransactionId> admitted;
    std::vector<b::Bytes> streamed;
    static_cast<void>(this->reader().template recovery_input<true>(
        [&](const auto &summary, const auto &records) {
            EXPECT_TRUE(summary.has_records);
            records([&](b::ByteView row) { streamed.emplace_back(row.begin(), row.end()); });
        }));
    EXPECT_EQ(streamed, (std::vector<b::Bytes>{bytes("first"), bytes("second")}));
    auto input = this->reader().recovery_input(
        [&](const auto &committed) { admitted.push_back(committed.id); });
    EXPECT_EQ(admitted, (std::vector<j::TransactionId>{tx(1), tx(2)}));
    using Writer = j::JournalWriter<typename TestFixture::Traits>;
    auto restored = Writer::recover_open(
        this->folder.open(this->filename), this->held, this->process,
        typename TestFixture::Reopen{&this->folder, this->filename}, std::move(input));
    EXPECT_EQ(restored.last_commit(), tx(2));
    EXPECT_EQ(file.read(headers.data, Count::bytes(original_frames.size())), original_frames);
    EXPECT_EQ(this->reader().protection(), j::Protection::trusted);
    auto reopened = this->writer();
    auto third = reopened.begin(tx(3));
    third.add(b::view_of("third"));
    third.commit();
    EXPECT_EQ(this->read_all().size(), 3U);
}

TYPED_TEST(JournalContract, ExplicitRecoveryRejectsChangedCaptureAndLogicalRefusalWithoutEffects) {
    this->create();
    auto writer = this->writer();
    auto first = writer.begin(tx(1));
    first.commit();
    auto file = this->folder.open(this->filename);
    const auto headers = j::detail::read_headers(file);
    file.write_at(headers.layout.body, bytes("X"));
    const auto before = file.read(Offset::zero(), file.length());

    struct LogicalRefused {};

    EXPECT_THROW(this->reader().recovery_input([](const auto &) { throw LogicalRefused{}; }),
                 LogicalRefused);
    EXPECT_EQ(file.read(Offset::zero(), file.length()), before);
    auto input = this->reader().recovery_input([](const auto &) {});
    file.write_at(headers.layout.body, bytes("Y"));
    const auto changed = file.read(Offset::zero(), file.length());
    using Writer = j::JournalWriter<typename TestFixture::Traits>;
    EXPECT_EQ(gyldan::testing::reason_of(
                  &j::JournalRecoveryRefused::fault,
                  [&] {
                      Writer::recover_open(
                          this->folder.open(this->filename), this->held, this->process,
                          typename TestFixture::Reopen{&this->folder, this->filename},
                          std::move(input));
                  }),
              j::RecoveryFault::recovery_input_changed);
    EXPECT_EQ(file.read(Offset::zero(), file.length()), changed);
}

TYPED_TEST(JournalContract, ExplicitRecoveryNeverTruncatesTornOrMalformedUnprotectedData) {
    this->create();
    auto writer = this->writer();
    auto transaction = writer.begin(tx(1));
    transaction.commit();
    auto file = this->folder.open(this->filename);
    const auto headers = j::detail::read_headers(file);
    file.write_at(headers.layout.body, bytes("X"));
    file.write_at(headers.layout.body + Count::bytes(j::detail::slot_size), bytes("X"));
    const auto clean = file.length();
    file.append(bytes("torn"));
    auto before = file.read(Offset::zero(), file.length());
    EXPECT_THROW(this->reader().recovery_input([](const auto &) {}), j::JournalDamaged);
    EXPECT_EQ(file.read(Offset::zero(), file.length()), before);
    file.truncate(clean);
    file.append(
        j::encode_frame(j::detail::PositionAccess::next(writer.position()), bytes("not a chunk")));
    before = file.read(Offset::zero(), file.length());
    EXPECT_THROW(this->reader().recovery_input([](const auto &) {}), j::JournalDamaged);
    EXPECT_EQ(file.read(Offset::zero(), file.length()), before);
}

TYPED_TEST(JournalContract, ExplicitRecoveryCannotIgnoreAValidSlotClaimingMissingProtectedData) {
    this->create();
    auto writer = this->writer();
    auto first = writer.begin(tx(1));
    first.commit();
    auto second = writer.begin(tx(2));
    const auto last = second.commit();
    auto file = this->folder.open(this->filename);
    const auto headers = j::detail::read_headers(file);
    // The latest slot zero remains checksummed; only its older neighbor tears.
    file.write_at(headers.layout.body + Count::bytes(j::detail::slot_size), bytes("X"));
    file.truncate(Count::bytes(j::detail::raw(j::detail::PositionAccess::end(last)) - 1));
    const auto before = file.read(Offset::zero(), file.length());
    EXPECT_THROW(this->reader().recovery_input([](const auto &) {}), j::JournalDamaged);
    EXPECT_EQ(file.read(Offset::zero(), file.length()), before);
}

TYPED_TEST(JournalContract, ProtectedFrameDamageAndTruncationAreNeverRepaired) {
    this->create();
    auto writer = this->writer();
    auto transaction = writer.begin(tx(1));
    auto position = transaction.commit();
    auto file = this->folder.open(this->filename);
    const auto offset = j::detail::PositionAccess::commit(position);
    auto original = file.read(offset, Count::bytes(64));
    auto damaged = original;
    damaged[40] ^= 1;
    file.write_at(offset, damaged);
    const auto before = file.read(Offset::zero(), file.length());
    EXPECT_THROW(this->writer(), j::JournalDamaged);
    EXPECT_EQ(file.read(Offset::zero(), file.length()), before);
    auto read = this->reader();
    EXPECT_EQ(read.for_each_committed([](auto) {}).end, j::JournalEnd::damaged);
    file.write_at(offset, original);
    file.truncate(Count::bytes(j::detail::raw(j::detail::PositionAccess::end(position)) - 1));
    EXPECT_THROW(this->writer(), j::JournalDamaged);
}

TYPED_TEST(JournalContract, TornUnprotectedTailIsPreparedBeforeAnyNewAppend) {
    this->create();
    auto writer = this->writer();
    auto a = writer.begin(tx(1));
    auto position = a.commit();
    auto file = this->folder.open(this->filename);
    file.append(b::Bytes{1, 2, 3});
    const auto dirty_length = file.length();
    auto reopened = this->writer();
    EXPECT_EQ(file.length(), dirty_length); // Opening does not hide an unbounded recovery scan.
    EXPECT_EQ(reopened.position(), position);
    reopened.prepare();
    EXPECT_EQ(file.length(),
              Count::bytes(j::detail::raw(j::detail::PositionAccess::end(position))));
    auto btx = reopened.begin(tx(2));
    btx.commit();
    EXPECT_EQ(this->read_all().size(), 2U);
}

TEST(Format, WholeRecordsChunksAndMalformedLengths) {
    const auto empty = j::decode_chunk(j::encode_records(tx(7), j::ChunkIndex::of(0), {}));
    ASSERT_TRUE(empty);
    EXPECT_TRUE(empty->records.empty());
    const auto records = std::vector{bytes("abc"), b::Bytes{}, bytes("z")};
    auto encoded = j::encode_records(tx(7), j::ChunkIndex::of(0), records);
    ASSERT_TRUE(j::decode_chunk(encoded));
    EXPECT_EQ(j::decode_chunk(encoded)->records, records);
    auto commit =
        j::encode_commit(tx(7), j::ChunkIndex::of(1), j::ChunkCount::of(1), b::view_of("body"));
    EXPECT_EQ(j::decode_chunk(commit)->commit_body, bytes("body"));
    EXPECT_EQ(commit.size(), 36U); // No cryptographic digest in the commit envelope.
    for (std::size_t n = 0; n < encoded.size(); ++n) {
        EXPECT_FALSE(j::decode_chunk(b::ByteView(encoded).first(n)));
    }
    j::detail::put(encoded, 24, 4, 0xffffffff);
    EXPECT_FALSE(j::decode_chunk(encoded));
    auto abort = j::encode_abort(tx(7), j::ChunkIndex::of(2));
    EXPECT_EQ(j::decode_chunk(abort)->kind, j::ChunkKind::abort);
    abort.push_back(0);
    EXPECT_FALSE(j::decode_chunk(abort));
}

TEST(Format, HeaderChecksumVersionAndOpaqueEncoding) {
    j::JournalHeader header;
    header.records = j::RecordEncoding::of(0xffffffff);
    auto bytes = j::encode_header(header);
    EXPECT_EQ(j::decode_header(bytes), header);
    bytes[36] ^= 1;
    EXPECT_EQ(
        gyldan::testing::reason_of(&j::JournalRefused::fault, [&] { j::decode_header(bytes); }),
        j::HeaderFault::bad_checksum);
    auto common_header = common();
    EXPECT_EQ(j::read_kind(common_header, j::encode_header(header)).lifetime, c::Lifetime::written);
}

class MemoryJournal : public JournalContract<MemoryWorld> {
  protected:
    void fail_commit(j::CommitStage expected, bool cleanup_fails = false) {
        this->create();
        auto writer = this->writer();
        auto seed = writer.begin(tx(1));
        seed.commit();
        auto file = this->folder.open(this->filename);
        const auto before = file.length();
        auto transaction = writer.begin(tx(2));
        transaction.add(b::view_of("uncertain"));
        if (expected == j::CommitStage::append) {
            file.faults().fail_after_bytes(f::IoFault::append, f::FailureOrdinal::at(2),
                                           Count::bytes(7),
                                           std::make_error_code(std::errc::no_space_on_device));
        } else if (expected == j::CommitStage::slot_write) {
            file.faults().fail_after_bytes(f::IoFault::write_at, f::FailureOrdinal::at(1),
                                           Count::bytes(17),
                                           std::make_error_code(std::errc::io_error));
        } else if (cleanup_fails) {
            file.faults().fail_always(f::IoFault::sync_file,
                                      std::make_error_code(std::errc::io_error));
        } else {
            file.faults().fail_on(
                f::IoFault::sync_file,
                f::FailureOrdinal::at(expected == j::CommitStage::data_sync ? 1 : 2),
                std::make_error_code(std::errc::io_error));
        }
        try {
            transaction.commit();
            FAIL() << "commit failure was swallowed";
        } catch (const j::CommitOutcomeUnknown &error) {
            EXPECT_EQ(error.stage(), expected);
            EXPECT_THROW(std::rethrow_exception(error.primary_error()), f::IoError);
            EXPECT_EQ(error.cleanup(),
                      expected == j::CommitStage::data_sync
                          ? (cleanup_fails ? j::Cleanup::failed : j::Cleanup::completed)
                          : j::Cleanup::not_attempted);
            EXPECT_EQ(static_cast<bool>(error.cleanup_error()), cleanup_fails);
        }
        EXPECT_EQ(writer.health(), j::WriterHealth::stopped);
        EXPECT_THROW(writer.staging_failure(tx(2)), j::JournalStateError);
        const auto after = file.length();
        if (expected == j::CommitStage::data_sync) {
            EXPECT_EQ(after, before);
        } else {
            EXPECT_GT(after, before);
        }
        EXPECT_THROW(writer.begin(tx(3)), j::JournalStateError);
        file.heal();
        auto read = this->reader();
        std::vector<j::TransactionId> ids;
        read.for_each_committed([&](const auto &value) { ids.push_back(value.id); });
        ASSERT_FALSE(ids.empty());
        EXPECT_EQ(ids.front(), tx(1));
    }

    void replace(b::ByteView image) {
        this->folder.remove(this->filename);
        this->folder.create(this->filename, [&](auto &file) { file.append(image); });
    }
};

TEST_F(MemoryJournal, SavedResumeFollowsFirstStillPendingFrameAcrossCommitAndRollback) {
    this->create();
    auto writer = this->writer({Count::bytes(1)});
    auto early = writer.begin(tx(30));
    early.add(b::view_of("early"));
    auto middle = writer.begin(tx(20));
    middle.add(b::view_of("middle"));
    auto late = writer.begin(tx(10));
    late.add(b::view_of("late"));
    const auto first = writer.begin(tx(40)).commit();
    const auto second = early.commit();
    middle.rollback();
    const auto third = writer.begin(tx(50)).commit();
    const auto fourth = late.commit();

    auto read = j::JournalReader<File>::open_from(this->folder.open(this->filename), first);
    std::vector<j::CommittedTransaction> suffix;
    EXPECT_EQ(read.for_each_committed([&](auto entry) { suffix.push_back(std::move(entry)); }).end,
              j::JournalEnd::clean);
    ASSERT_EQ(suffix.size(), 3U);
    EXPECT_EQ(suffix[0].end, second);
    EXPECT_EQ(suffix[1].end, third);
    EXPECT_EQ(suffix[2].end, fourth);
    EXPECT_EQ(suffix[2].records, (std::vector<b::Bytes>{bytes("late")}));
    EXPECT_EQ(read.outcome_of(tx(20)), j::Outcome::aborted);
}

TEST_F(MemoryJournal, PendingTransactionLimitReleasesCapacityOnCommitAndRollback) {
    this->create();
    constexpr j::PendingLimits limits{.transactions = 3};
    auto writer = this->writer({Count::bytes(1), limits});
    std::vector<decltype(writer.begin(tx(0)))> active;
    for (std::uint64_t id = 0; id < limits.transactions; ++id) {
        active.push_back(writer.begin(tx(id)));
        active.back().add({});
    }
    const auto spare = tx(limits.transactions);
    EXPECT_EQ(gyldan::testing::reason_of(&j::JournalLimit::fault, [&] { writer.begin(spare); }),
              j::LimitFault::pending_transactions);
    active.back().rollback();
    writer.begin(spare).commit();
    writer.begin(spare).rollback();

    const auto file = this->folder.open(this->filename, {f::FileAccess::read_only});
    auto reader = j::JournalReader<File>::open(file, limits);
    std::vector<j::TransactionId> commits;
    const auto ended =
        reader.for_each_committed([&](const auto &entry) { commits.push_back(entry.id); });
    EXPECT_EQ(ended.end, j::JournalEnd::clean);
    EXPECT_EQ(commits, (std::vector{spare}));

    auto restricted = j::JournalReader<File>::open(file, {.transactions = limits.transactions - 1});
    EXPECT_EQ(gyldan::testing::reason_of(&j::JournalLimit::fault,
                                         [&] {
                                             restricted.for_each_committed(
                                                 [](const auto &) {}, j::OutcomeRetention::discard);
                                         }),
              j::LimitFault::pending_transactions);
}

TEST_F(MemoryJournal, PendingRecordLimitRefusesBatchBeforeAnyNewAppend) {
    this->create();
    constexpr j::PendingLimits limits{.record_bytes = 2 * (j::detail::pending_record_overhead + 1)};
    auto writer = this->writer({Count::bytes(1), limits});
    auto first = writer.begin(tx(1));
    first.add(b::view_of("a"));
    auto second = writer.begin(tx(2));
    const std::array batch{b::view_of("b"), b::view_of("c")};
    auto file = this->folder.open(this->filename);
    const auto before = file.length();
    EXPECT_EQ(gyldan::testing::reason_of(&j::JournalLimit::fault, [&] { second.add_batch(batch); }),
              j::LimitFault::pending_records);
    EXPECT_EQ(file.length(), before);
    EXPECT_EQ(writer.health(), j::WriterHealth::healthy);
    second.add(b::view_of("b"));
    second.commit();
    first.commit();
    const auto commits = this->read_all();
    ASSERT_EQ(commits.size(), 2U);
    EXPECT_EQ(commits[0].records, (std::vector<b::Bytes>{bytes("b")}));
    EXPECT_EQ(commits[1].records, (std::vector<b::Bytes>{bytes("a")}));

    constexpr j::PendingLimits restricted{.record_bytes = limits.record_bytes - 1};
    auto from_start =
        j::JournalReader<File>::open_from(file, this->reader().beginning_position(), restricted);
    EXPECT_EQ(gyldan::testing::reason_of(
                  &j::JournalLimit::fault,
                  [&] { from_start.for_each_commit_summary([](const auto &) {}); }),
              j::LimitFault::pending_records);
    EXPECT_EQ(gyldan::testing::reason_of(
                  &j::JournalLimit::fault,
                  [&] { from_start.for_each_committed_prefix([](const auto &) {}); }),
              j::LimitFault::pending_records);
    EXPECT_EQ(
        gyldan::testing::reason_of(
            &j::JournalLimit::fault,
            [&] {
                j::JournalReader<File>::open(file, restricted).recovery_input([](const auto &) {});
            }),
        j::LimitFault::pending_records);
}

TEST_F(MemoryJournal, AppendDuringCommitReportsUnknownWithoutCleanup) {
    fail_commit(j::CommitStage::append);
}

TEST_F(MemoryJournal, FailedDataSyncUsesFreshHandleToCutOnlyFinalCommitBytes) {
    fail_commit(j::CommitStage::data_sync);
}

TEST_F(MemoryJournal, FailedCleanupRetainsUnknownOutcomeAndOriginalError) {
    fail_commit(j::CommitStage::data_sync, true);
}

TEST_F(MemoryJournal, SlotWriteFailurePreservesAllDataAndReportsUnknown) {
    fail_commit(j::CommitStage::slot_write);
}

TEST_F(MemoryJournal, SlotSyncFailurePreservesAllDataAndReportsUnknown) {
    fail_commit(j::CommitStage::slot_sync);
}

TEST_F(MemoryJournal, AddFailureIsKnownNoncommitAndLaterCallsStayStopped) {
    this->create();
    auto writer = this->writer({Count::bytes(1)});
    auto file = this->folder.open(this->filename);
    file.faults().fail_after_bytes(f::IoFault::append, f::FailureOrdinal::at(1), Count::bytes(3),
                                   std::make_error_code(std::errc::io_error));
    {
        auto transaction = writer.begin(tx(1));
        EXPECT_THROW(transaction.add(b::view_of("never committed")), f::IoError);
    }
    const auto length = file.length();
    EXPECT_EQ(writer.health(), j::WriterHealth::stopped);
    EXPECT_THROW(writer.begin(tx(2)), j::JournalStateError);
    EXPECT_EQ(file.length(), length);
    file.heal();
    auto reader = this->reader();
    std::vector<j::TransactionId> ids;
    reader.for_each_committed([&](const auto &value) { ids.push_back(value.id); });
    EXPECT_TRUE(ids.empty());
    EXPECT_NE(reader.outcome_of(tx(1)), j::Outcome::committed);
}

TEST_F(MemoryJournal, EveryUnprotectedTailCutPreservesAcknowledgedCommit) {
    this->create();
    auto writer = this->writer();
    auto seed = writer.begin(tx(1));
    auto saved = seed.commit();
    auto file = this->folder.open(this->filename);
    const auto acknowledged = file.read(Offset::zero(), file.length());
    auto number = j::detail::PositionAccess::next(saved);
    auto tail =
        j::encode_frame(number, j::encode_records(tx(2), j::ChunkIndex::of(0), {bytes("new")}));
    b::append(tail,
              j::encode_frame(j::detail::next(number), j::encode_commit(tx(2), j::ChunkIndex::of(1),
                                                                        j::ChunkCount::of(1), {})));
    for (std::size_t cut = 0; cut <= tail.size(); ++cut) {
        SCOPED_TRACE(cut);
        auto image = acknowledged;
        b::append(image, b::ByteView(tail).first(cut));
        replace(image);
        auto recovered = this->writer();
        recovered.prepare();
        auto next = recovered.begin(tx(3));
        next.commit();
        auto read = this->read_all();
        ASSERT_FALSE(read.empty());
        EXPECT_EQ(read.front().id, tx(1));
        EXPECT_EQ(read.back().id, tx(3));
        EXPECT_EQ(std::ranges::count_if(read, [](const auto &value) { return value.id == tx(2); }),
                  cut == tail.size() ? 1 : 0);
    }
}

TEST_F(MemoryJournal, EveryCutIntoProtectedBytesRefusesWithoutMutation) {
    this->create();
    auto writer = this->writer();
    auto seed = writer.begin(tx(1));
    seed.add(b::view_of("acknowledged"));
    seed.commit();
    auto file = this->folder.open(this->filename);
    const auto acknowledged = file.read(Offset::zero(), file.length());
    for (std::size_t cut = 0; cut < acknowledged.size(); ++cut) {
        SCOPED_TRACE(cut);
        replace(b::ByteView(acknowledged).first(cut));
        bool refused = false;
        try {
            auto recovery = this->writer();
            recovery.prepare();
        } catch (const j::JournalRefused &) {
            refused = true;
        } catch (const j::JournalRecoveryRefused &) {
            refused = true;
        } catch (const j::JournalDamaged &) {
            refused = true;
        }
        EXPECT_TRUE(refused);
        auto kept = this->folder.open(this->filename);
        EXPECT_EQ(kept.read(Offset::zero(), kept.length()),
                  b::Bytes(acknowledged.begin(),
                           acknowledged.begin() + static_cast<std::ptrdiff_t>(cut)));
    }
}

TEST_F(MemoryJournal, NonprefixSurvivalDistinguishesUnfinishedFramesAndJustifiedCommit) {
    this->create();
    auto writer = this->writer();
    auto seed = writer.begin(tx(1));
    auto saved = seed.commit();
    auto file = this->folder.open(this->filename);
    const auto prefix = file.read(Offset::zero(), file.length());
    auto number = j::detail::PositionAccess::next(saved);
    auto bad =
        j::encode_frame(number, j::encode_records(tx(2), j::ChunkIndex::of(0), {bytes("lost")}));
    bad[0] ^= 1;
    auto later =
        j::encode_frame(j::detail::next(number),
                        j::encode_records(tx(3), j::ChunkIndex::of(0), {bytes("survived")}));
    auto uncommitted = prefix;
    b::append(uncommitted, bad);
    b::append(uncommitted, later);
    replace(uncommitted);
    auto scan = this->reader();
    EXPECT_EQ(scan.for_each_committed([](auto) {}).end, j::JournalEnd::torn);
    auto repaired = this->writer();
    repaired.prepare();
    EXPECT_EQ(this->folder.open(this->filename).length(), Count::bytes(prefix.size()));
    auto committed = uncommitted;
    b::append(committed, j::encode_frame(j::detail::next(j::detail::next(number)),
                                         j::encode_commit(tx(3), j::ChunkIndex::of(1),
                                                          j::ChunkCount::of(1), {})));
    replace(committed);
    auto diagnose = this->reader();
    std::vector<j::TransactionId> ids;
    EXPECT_EQ(diagnose.for_each_committed([&](const auto &value) { ids.push_back(value.id); }).end,
              j::JournalEnd::damaged);
    EXPECT_EQ(ids, (std::vector{tx(1)}));
    auto refused = this->writer();
    EXPECT_THROW(refused.prepare(), j::JournalDamaged);
    EXPECT_EQ(
        this->folder.open(this->filename).read(Offset::zero(), Count::bytes(committed.size())),
        committed);
}

TEST_F(MemoryJournal, OversizePreflightKeepsTransactionOpenAndWritesNothing) {
    this->create();
    auto writer = this->writer();
    auto transaction = writer.begin(tx(1));
    auto file = this->folder.open(this->filename);
    const auto start = file.length();
    b::Bytes too_large(static_cast<std::size_t>(b::NumberAccess::raw(j::largest_payload())) - 31,
                       0);
    EXPECT_EQ(gyldan::testing::reason_of(&j::TooLarge::which, [&] { transaction.add(too_large); }),
              j::Oversize::record);
    EXPECT_EQ(
        gyldan::testing::reason_of(&j::TooLarge::which, [&] { transaction.commit(too_large); }),
        j::Oversize::commit_body);
    EXPECT_EQ(file.length(), start);
    EXPECT_EQ(writer.health(), j::WriterHealth::healthy);
    transaction.add(b::view_of("valid"));
    transaction.commit();
    EXPECT_EQ(this->read_all().size(), 1U);
}

TEST_F(MemoryJournal, ForkRefusalAndChildDestructionDoNotChangeParentStateOrBytes) {
    this->create();
    auto writer = this->writer({Count::bytes(1)});
    auto before = this->folder.open(this->filename);
    const auto parent = this->process.current();
    auto transaction = std::make_optional(writer.begin(tx(1)));
    transaction->add(b::view_of("parent bytes"));
    const auto image = before.read(Offset::zero(), before.length());
    this->process.simulate_fork();
    EXPECT_EQ(gyldan::testing::reason_of(&j::JournalStateError::misuse, [&] { writer.header(); }),
              j::Misuse::opened_before_fork);
    EXPECT_THROW(writer.position(), j::JournalStateError);
    EXPECT_THROW(writer.health(), j::JournalStateError);
    EXPECT_THROW(writer.last_commit(), j::JournalStateError);
    EXPECT_THROW(writer.prepare(), j::JournalStateError);
    EXPECT_THROW(writer.begin(tx(2)), j::JournalStateError);
    EXPECT_THROW(transaction->add({}), j::JournalStateError);
    EXPECT_THROW(transaction->commit(), j::JournalStateError);
    EXPECT_THROW(transaction->rollback(), j::JournalStateError);
    transaction.reset();
    this->process.set(parent);
    EXPECT_EQ(writer.health(), j::WriterHealth::healthy);
    EXPECT_EQ(before.read(Offset::zero(), before.length()), image);
    auto parent_tx = writer.begin(tx(2));
    parent_tx.commit();
    auto scan = this->reader();
    scan.for_each_committed([](auto) {});
    EXPECT_EQ(scan.outcome_of(tx(1)), j::Outcome::unfinished);
    EXPECT_EQ(scan.outcome_of(tx(2)), j::Outcome::committed);
}

struct Audit {
    std::size_t calls = 0;
    std::size_t read_bytes = 0;
    std::vector<f::IoFault> writes;
    std::optional<f::IoFault> throw_after;
};

struct UnexpectedProviderFailure {};

class AuditedFile {
    f::MemoryFile file_;
    std::shared_ptr<Audit> audit_;

  public:
    AuditedFile(f::MemoryFile file, std::shared_ptr<Audit> audit)
        : file_(std::move(file)), audit_(std::move(audit)) {}

    Count length() const {
        ++audit_->calls;
        return file_.length();
    }

    b::Bytes read(Offset from, Count count) const {
        ++audit_->calls;
        audit_->read_bytes += static_cast<std::size_t>(b::NumberAccess::raw(count));
        return file_.read(from, count);
    }

    void append(b::ByteView bytes) {
        ++audit_->calls;
        audit_->writes.push_back(f::IoFault::append);
        file_.append(bytes);
        if (audit_->throw_after == f::IoFault::append) {
            audit_->throw_after.reset();
            throw UnexpectedProviderFailure{};
        }
    }

    void write_at(Offset at, b::ByteView bytes) {
        ++audit_->calls;
        audit_->writes.push_back(f::IoFault::write_at);
        file_.write_at(at, bytes);
        if (audit_->throw_after == f::IoFault::write_at) {
            audit_->throw_after.reset();
            throw UnexpectedProviderFailure{};
        }
    }

    auto sync() {
        ++audit_->calls;
        audit_->writes.push_back(f::IoFault::sync_file);
        auto result = file_.sync();
        if (audit_->throw_after == f::IoFault::sync_file) {
            audit_->throw_after.reset();
            throw UnexpectedProviderFailure{};
        }
        return result;
    }

    void truncate(Count n) {
        ++audit_->calls;
        audit_->writes.push_back(f::IoFault::truncate);
        file_.truncate(n);
    }

    auto allocate(Count n) {
        ++audit_->calls;
        audit_->writes.push_back(f::IoFault::allocate);
        return file_.allocate(n);
    }

    void make_read_only() {
        ++audit_->calls;
        audit_->writes.push_back(f::IoFault::make_file_read_only);
        file_.make_read_only();
    }

    auto physical() const {
        ++audit_->calls;
        return file_.physical();
    }

    auto names() const {
        ++audit_->calls;
        return file_.names();
    }
};

struct AuditedReopener {
    f::MemoryFolder *folder;
    f::FileName name;
    std::shared_ptr<Audit> audit;

    auto operator()() const {
        return AuditedFile(folder->open(name), audit);
    }
};

using AuditedTraits =
    j::JournalTraits<AuditedFile, f::MemoryLock, f::FixedProcess, AuditedReopener>;

TEST_F(MemoryJournal, OpeningWorkIsIndependentOfHistoryAndUnprotectedSuffixLength) {
    this->create();
    auto writer = this->writer();
    for (std::uint64_t n = 1; n <= 2; ++n) {
        auto transaction = writer.begin(tx(n));
        transaction.commit();
    }
    auto audit = std::make_shared<Audit>();
    auto open = [&] {
        return j::JournalWriter<AuditedTraits>::open(
            AuditedFile(this->folder.open(this->filename), audit), this->held, this->process,
            AuditedReopener{&this->folder, this->filename, audit});
    };
    {
        auto short_history = open();
        EXPECT_TRUE(audit->writes.empty());
        EXPECT_EQ(short_history.last_commit(), tx(2));
    }
    const auto short_reads = audit->read_bytes;
    for (std::uint64_t n = 3; n <= 100; ++n) {
        auto transaction = writer.begin(tx(n));
        transaction.commit();
    }
    *audit = {};
    {
        auto long_history = open();
        EXPECT_TRUE(audit->writes.empty());
        EXPECT_EQ(long_history.last_commit(), tx(100));
    }
    EXPECT_EQ(audit->read_bytes, short_reads);
    auto file = this->folder.open(this->filename);
    auto number = j::detail::PositionAccess::next(writer.position());
    for (std::uint32_t n = 0; n < 500; ++n) {
        file.append(j::encode_frame(
            number, j::encode_records(tx(1000), j::ChunkIndex::of(n), {bytes("tail")})));
        number = j::detail::next(number);
    }
    *audit = {};
    auto long_tail = open();
    EXPECT_EQ(audit->read_bytes, short_reads);
    EXPECT_TRUE(audit->writes.empty());
    const auto opening = audit->read_bytes;
    long_tail.prepare();
    EXPECT_GT(audit->read_bytes, opening + 30000);
    EXPECT_EQ(audit->writes,
              std::vector{f::IoFault::append}); // Finalizes the recovered assembly only.
    auto finalized = this->reader();
    EXPECT_EQ(finalized.for_each_committed([](const auto &) {}).end, j::JournalEnd::clean);
    EXPECT_EQ(finalized.outcome_of(tx(1000)), j::Outcome::aborted);
    EXPECT_EQ(long_tail.last_commit(), tx(100));
    *audit = {};
    EXPECT_EQ(j::JournalReader<AuditedFile>::beyond(
                  AuditedFile(this->folder.open(this->filename), audit), writer.position()),
              j::Beyond::more);
    EXPECT_EQ(audit->read_bytes,
              168U); // Only the common and immutable kind headers; no slot or frame.
}

TEST_F(MemoryJournal, CommitHasTwoOrderedBarriersAndNoCleanupAfterSlotFailure) {
    this->create();
    auto audit = std::make_shared<Audit>();
    auto writer = j::JournalWriter<AuditedTraits>::open(
        AuditedFile(this->folder.open(this->filename), audit), this->held, this->process,
        AuditedReopener{&this->folder, this->filename, audit});
    auto transaction = writer.begin(tx(1));
    transaction.add(b::view_of("data"));
    *audit = {};
    transaction.commit();
    EXPECT_EQ(audit->writes,
              (std::vector{f::IoFault::append, f::IoFault::append, f::IoFault::sync_file,
                           f::IoFault::write_at, f::IoFault::sync_file}));
    auto control = this->folder.open(this->filename);
    control.faults().fail_on(f::IoFault::sync_file, f::FailureOrdinal::at(2),
                             std::make_error_code(std::errc::io_error));
    auto failed = writer.begin(tx(2));
    failed.add(b::view_of("uncertain"));
    *audit = {};
    EXPECT_THROW(failed.commit(), j::CommitOutcomeUnknown);
    EXPECT_EQ(audit->writes,
              (std::vector{f::IoFault::append, f::IoFault::append, f::IoFault::sync_file,
                           f::IoFault::write_at, f::IoFault::sync_file}));
    control.heal();
}

TEST_F(MemoryJournal, CrashModelRetainsAcknowledgedBytesWithNonprefixUncommittedSurvival) {
    this->create();
    auto writer = this->writer();
    auto seed = writer.begin(tx(1));
    auto saved = seed.commit();
    auto file = this->folder.open(this->filename);
    const auto stable_image = file.crash_state().materialize({});
    const auto stable = stable_image.bytes(file.physical());
    const auto count = file.trace().size();
    const auto number = j::detail::PositionAccess::next(saved);
    file.append(
        j::encode_frame(number, j::encode_records(tx(2), j::ChunkIndex::of(0), {bytes("lost")})));
    file.append(
        j::encode_frame(j::detail::next(number),
                        j::encode_records(tx(3), j::ChunkIndex::of(0), {bytes("survived")})));
    const auto trace = file.trace();
    std::vector<f::IoEvent> appends;
    for (std::size_t n = count; n < trace.size(); ++n) {
        if (trace[n].operation == f::IoFault::append) {
            appends.push_back(trace[n]);
        }
    }
    ASSERT_EQ(appends.size(), 2U);
    ASSERT_TRUE(appends[1].affected);
    f::CrashSelection selection;
    selection.choose_length(appends[0].id, f::Persistence::after);
    selection.choose_length(appends[1].id, f::Persistence::after);
    selection.choose_bytes(appends[1].id, *appends[1].affected, f::Persistence::after);
    const auto image = [&] {
        try {
            return file.crash_state().materialize(selection);
        } catch (const f::InvalidCrashChoice &error) {
            ADD_FAILURE() << "Crash selection rejected, reason " << static_cast<int>(error.fault());
            throw;
        }
    }();
    const auto persisted = image.bytes(file.physical());
    ASSERT_GE(persisted.size(), stable.size());
    EXPECT_TRUE(std::equal(stable.begin(), stable.end(), persisted.begin()));
    replace(persisted);
    auto read = this->reader();
    EXPECT_EQ(read.for_each_committed([](auto) {}).end, j::JournalEnd::torn);
    auto recovery = this->writer();
    recovery.prepare();
    auto committed = this->read_all();
    ASSERT_EQ(committed.size(), 1U);
    EXPECT_EQ(committed.front().id, tx(1));
}

TEST_F(MemoryJournal, DataBarrierPrecedesAnySlotThatCanSurviveTheCrash) {
    this->create();
    auto writer = this->writer();
    auto seed = writer.begin(tx(1));
    seed.commit();
    auto file = this->folder.open(this->filename);
    const auto identity = file.physical();
    file.faults().fail_after_bytes(f::IoFault::write_at, f::FailureOrdinal::at(1), Count::bytes(17),
                                   std::make_error_code(std::errc::io_error));
    auto transaction = writer.begin(tx(2));
    transaction.add(b::view_of("durable before slot"));
    EXPECT_THROW(transaction.commit(), j::CommitOutcomeUnknown);
    file.heal();
    const auto snapshot = file.crash_state();
    const auto image = snapshot.materialize({}); // Un-synced slot drops; synced data remains.
    replace(image.bytes(identity));
    auto scan = this->read_all();
    ASSERT_EQ(scan.size(), 2U);
    EXPECT_EQ(scan[1].id, tx(2));
    auto reopened = this->writer();
    EXPECT_EQ(reopened.last_commit(), tx(1));
    reopened.prepare();
    EXPECT_EQ(reopened.last_commit(), tx(2));
}

TEST_F(MemoryJournal, RecoveryMakesCleanVolatileFramesDurableBeforeProtectingThem) {
    this->create();
    auto writer = this->writer();
    writer.begin(tx(1)).commit();
    auto file = this->folder.open(this->filename);
    const auto fault = std::make_error_code(std::errc::io_error);
    file.faults().fail_on(f::IoFault::sync_file, f::FailureOrdinal::at(1), fault);
    file.faults().fail_on(f::IoFault::truncate, f::FailureOrdinal::at(1), fault);
    auto transaction = writer.begin(tx(2));
    transaction.add(b::view_of("readable, still volatile"));
    try {
        transaction.commit();
        FAIL() << "commit failure was swallowed";
    } catch (const j::CommitOutcomeUnknown &error) {
        EXPECT_EQ(error.stage(), j::CommitStage::data_sync);
        EXPECT_EQ(error.cleanup(), j::Cleanup::failed);
    }
    file.heal();
    const auto failed_image = file.crash_state().materialize({});
    const auto stable = failed_image.bytes(file.physical());
    ASSERT_LT(stable.size(), j::detail::raw(file.length()));
    ASSERT_EQ(this->read_all().size(), 2U);

    const auto first_recovery_write = file.trace().size();
    auto audit = std::make_shared<Audit>();
    auto reopened = j::JournalWriter<AuditedTraits>::open(
        AuditedFile(this->folder.open(this->filename), audit), this->held, this->process,
        AuditedReopener{&this->folder, this->filename, audit});
    EXPECT_EQ(reopened.last_commit(), tx(1));
    reopened.prepare();
    EXPECT_EQ(reopened.last_commit(), tx(2));
    EXPECT_EQ(audit->writes, (std::vector{f::IoFault::write_at, f::IoFault::sync_file,
                                          f::IoFault::write_at, f::IoFault::sync_file}));

    // Failed writeback can leave clean cache pages whose bytes were never
    // written to disk. Only bytes explicitly dirtied again by recovery sync.
    b::Bytes survived(stable.begin(), stable.end());
    const auto trace = file.trace();
    for (const auto &event : std::span(trace).subspan(first_recovery_write)) {
        ASSERT_EQ(event.operation, f::IoFault::write_at);
        ASSERT_TRUE(event.durable);
        ASSERT_TRUE(event.affected);
        const auto from = static_cast<std::size_t>(j::detail::raw(event.affected->from));
        const auto count = static_cast<std::size_t>(j::detail::raw(event.affected->count));
        survived.resize(std::max(survived.size(), from + count));
        std::copy_n(event.after.begin() + from, count, survived.begin() + from);
    }
    replace(survived);
    const auto scan = this->read_all();
    ASSERT_EQ(scan.size(), 2U);
    EXPECT_EQ(scan[1].records, (std::vector<b::Bytes>{bytes("readable, still volatile")}));
}

TEST_F(MemoryJournal, SavedResumeSkipsEarlierCompletedTransactionMissingItsFirstChunks) {
    this->create();
    auto writer = this->writer({Count::bytes(1)});
    auto prior = writer.begin(tx(1));
    prior.add(b::view_of("before resume"));
    auto long_lived = writer.begin(tx(2));
    long_lived.add(b::view_of("resume"));
    prior.add(b::view_of("after resume"));
    prior.commit();
    auto boundary = writer.begin(tx(3));
    auto kept = boundary.commit();
    long_lived.commit();
    auto read = j::JournalReader<File>::open_from(this->folder.open(this->filename), kept);
    std::vector<j::CommittedTransaction> commits;
    EXPECT_EQ(read.for_each_committed([&](auto value) { commits.push_back(std::move(value)); }).end,
              j::JournalEnd::clean);
    ASSERT_EQ(commits.size(), 1U);
    EXPECT_EQ(commits[0].id, tx(2));
    EXPECT_EQ(commits[0].records, (std::vector<b::Bytes>{bytes("resume")}));
    EXPECT_EQ(read.outcome_of(tx(1)), j::Outcome::unknown);
    EXPECT_EQ(read.outcome_of(tx(3)), j::Outcome::unknown);
}

TEST(Format, IndependentGoldenFrameAndKindHeader) {
    const auto unhex = [](std::string_view hex) {
        b::Bytes bytes;
        for (std::size_t n = 0; n < hex.size(); n += 2) {
            bytes.push_back(
                static_cast<std::uint8_t>(std::stoul(std::string(hex.substr(n, 2)), nullptr, 16)));
        }
        return bytes;
    };
    const auto frame = unhex("676a726e000000200000000000000007"
                             "d2e30bc4000000000000000000000000"
                             "00000000000000000000000000000001"
                             "00000000010000000000000100000000");
    EXPECT_EQ(j::encode_frame(j::FrameNumber::of(7),
                              j::encode_records(tx(1), j::ChunkIndex::of(0), {b::Bytes{}})),
              frame);
    auto file = f::MemoryFile::holding(frame);
    auto decoded = j::read_frame(file, Offset::zero(), Offset::at(frame.size()));
    ASSERT_TRUE(decoded.number);
    EXPECT_EQ(*decoded.number, j::FrameNumber::of(7));
    const auto expected = unhex("00000000000000000000000000000000"
                                "00000000000000000000000000000000"
                                "00000001fedcba980000000000000000"
                                "00000000000000000000000002dc7306");
    j::JournalHeader header;
    header.records = j::RecordEncoding::of(0xfedcba98);
    EXPECT_EQ(j::format_version.major, c::MajorVersion::of(1));
    EXPECT_EQ(j::format_version.minor, c::MinorVersion::of(0));
    EXPECT_EQ(j::encode_header(header), expected);
    EXPECT_EQ(j::decode_header(expected), header);
}

TEST_F(MemoryJournal, EveryPartialSlotUpdatePreservesDataOrRefusesUnchanged) {
    this->create();
    auto writer = this->writer();
    auto a = writer.begin(tx(1));
    a.commit();
    auto file = this->folder.open(this->filename);
    const auto old = file.read(Offset::zero(), file.length());
    auto btx = writer.begin(tx(2));
    btx.add(b::view_of("second"));
    btx.commit();
    const auto complete = file.read(Offset::zero(), file.length());
    const auto offset =
        static_cast<std::size_t>(j::detail::raw(j::detail::read_headers(file).layout.body));
    for (std::size_t cut = 0; cut <= 128; ++cut) {
        SCOPED_TRACE(cut);
        auto image = complete;
        std::copy_n(old.begin() + static_cast<std::ptrdiff_t>(offset), 128,
                    image.begin() + static_cast<std::ptrdiff_t>(offset));
        std::copy_n(complete.begin() + static_cast<std::ptrdiff_t>(offset), cut,
                    image.begin() + static_cast<std::ptrdiff_t>(offset));
        replace(image);
        try {
            auto recovered = this->writer();
            recovered.prepare();
            EXPECT_EQ(recovered.last_commit(), tx(2));
        } catch (const j::JournalRecoveryRefused &error) {
            EXPECT_EQ(error.fault(), j::RecoveryFault::untrusted_commit_boundary);
            EXPECT_EQ(
                this->folder.open(this->filename).read(Offset::zero(), Count::bytes(image.size())),
                image);
        }
        auto read = this->read_all();
        ASSERT_EQ(read.size(), 2U);
        EXPECT_EQ(read.front().id, tx(1));
    }
}

TEST_F(MemoryJournal, SoundWrongNumberAndWrongCommitCountAreDamageEvenAtEof) {
    this->create();
    auto file = this->folder.open(this->filename);
    const auto header = file.read(Offset::zero(), file.length());
    auto frame =
        j::encode_frame(j::FrameNumber::of(7),
                        j::encode_records(tx(1), j::ChunkIndex::of(0), {bytes("wrong number")}));
    file.append(frame);
    auto reader = this->reader();
    auto ended = reader.for_each_committed([](auto) {});
    EXPECT_EQ(ended.end, j::JournalEnd::damaged);
    EXPECT_EQ(ended.found, j::Found::frame_out_of_sequence);
    replace(header);
    file = this->folder.open(this->filename);
    file.append(j::encode_frame(j::FrameNumber::of(0),
                                j::encode_records(tx(1), j::ChunkIndex::of(0), {bytes("record")})));
    file.append(j::encode_frame(j::FrameNumber::of(1), j::encode_commit(tx(1), j::ChunkIndex::of(1),
                                                                        j::ChunkCount::of(2), {})));
    auto wrong = this->reader();
    ended = wrong.for_each_committed([](auto) {});
    EXPECT_EQ(ended.end, j::JournalEnd::damaged);
    EXPECT_EQ(ended.found, j::Found::commit_mismatch);
    auto reopen = this->writer();
    EXPECT_THROW(reopen.prepare(), j::JournalDamaged);
}

TEST_F(MemoryJournal, SequenceLimitsRefuseBeforeAnyCommitByte) {
    j::JournalHeader header;
    header.first_frame = j::FrameNumber::of(std::numeric_limits<std::uint64_t>::max());
    this->create(header);
    auto writer = this->writer();
    auto transaction = writer.begin(tx(1));
    const auto file = this->folder.open(this->filename);
    const auto before = file.length();
    EXPECT_EQ(gyldan::testing::reason_of(&j::JournalLimit::fault, [&] { transaction.commit(); }),
              j::LimitFault::frame_numbers);
    EXPECT_EQ(file.length(), before);
    EXPECT_EQ(writer.health(), j::WriterHealth::healthy);
    transaction.rollback();
}

TEST(Format, RecordChunkAndFrameMutationCorpusIsBounded) {
    std::mt19937_64 random(0x137);
    for (std::size_t n = 0; n < 500; ++n) {
        std::vector<b::Bytes> records;
        const auto count = random() % 8;
        for (std::size_t k = 0; k < count; ++k) {
            b::Bytes record(static_cast<std::size_t>(random() % 80));
            for (auto &byte : record) {
                byte = static_cast<std::uint8_t>(random());
            }
            records.push_back(std::move(record));
        }
        const auto payload = j::encode_records(tx(n), j::ChunkIndex::of(0), records);
        ASSERT_TRUE(j::decode_chunk(payload));
        EXPECT_EQ(j::decode_chunk(payload)->records, records);
        auto encoded = j::encode_frame(j::FrameNumber::of(n), payload);
        auto file = f::MemoryFile::holding(encoded);
        EXPECT_TRUE(j::read_frame(file, Offset::zero(), Offset::at(encoded.size())).number);
        encoded[static_cast<std::size_t>(random() % encoded.size())] ^=
            static_cast<std::uint8_t>((random() % 255) + 1);
        file = f::MemoryFile::holding(encoded);
        EXPECT_NO_THROW(j::read_frame(file, Offset::zero(), Offset::at(encoded.size())));
    }
}

struct ForeignReopener {
    f::MemoryFile file;

    auto operator()() const {
        return file;
    }
};

TEST_F(MemoryJournal, CleanupNeverTruncatesAReplacementPhysicalFile) {
    this->create();
    const auto other = f::FileName::from_native("unrelated");
    this->folder.create(other, [](auto &file) { file.append(b::view_of("unrelated bytes")); });
    auto foreign = this->folder.open(other);
    using OtherTraits = j::JournalTraits<File, Lock, f::FixedProcess, ForeignReopener>;
    auto writer = j::JournalWriter<OtherTraits>::open(this->folder.open(this->filename), this->held,
                                                      this->process, ForeignReopener{foreign});
    auto source = this->folder.open(this->filename);
    source.faults().fail_on(f::IoFault::sync_file, f::FailureOrdinal::at(1),
                            std::make_error_code(std::errc::io_error));
    auto transaction = writer.begin(tx(1));
    try {
        transaction.commit();
        FAIL();
    } catch (const j::CommitOutcomeUnknown &error) {
        EXPECT_EQ(error.stage(), j::CommitStage::data_sync);
        EXPECT_EQ(error.cleanup(), j::Cleanup::failed);
        EXPECT_THROW(std::rethrow_exception(error.cleanup_error()), j::JournalRecoveryRefused);
    }
    source.heal();
    EXPECT_EQ(foreign.read(Offset::zero(), foreign.length()), bytes("unrelated bytes"));
}

TYPED_TEST(JournalContract, SharedLockIsNotAuthorityToOpenAWriter) {
    this->create();
    this->held.make_shared();
    EXPECT_EQ(gyldan::testing::reason_of(&j::JournalStateError::misuse, [&] { this->writer(); }),
              j::Misuse::lock_not_exclusive);
}

TEST_F(MemoryJournal, UnexpectedProviderFailureAfterWritingIsStillAnUnknownCommit) {
    this->create();
    auto audit = std::make_shared<Audit>();
    auto writer = j::JournalWriter<AuditedTraits>::open(
        AuditedFile(this->folder.open(this->filename), audit), this->held, this->process,
        AuditedReopener{&this->folder, this->filename, audit});
    auto transaction = writer.begin(tx(1));
    audit->throw_after = f::IoFault::append;
    try {
        transaction.commit();
        FAIL();
    } catch (const j::CommitOutcomeUnknown &error) {
        EXPECT_EQ(error.stage(), j::CommitStage::append);
        EXPECT_EQ(error.cleanup(), j::Cleanup::not_attempted);
        EXPECT_THROW(std::rethrow_exception(error.primary_error()), UnexpectedProviderFailure);
    }
    EXPECT_EQ(writer.health(), j::WriterHealth::stopped);
    EXPECT_THROW(writer.begin(tx(2)), j::JournalStateError);
}

TYPED_TEST(JournalContract, ChildJournalPreservesHandleAncestryWithoutAFilePredecessor) {
    this->create();
    auto child = common();
    child.unit = c::UnitId::from_uuid(uuid(2));
    child.file = c::FileId::from_uuid(uuid(20));
    child.role = c::FileRole::unit_journal;
    child.parents = {common().unit};
    const c::NamingContext context{c::DatabaseStem::from_text("stream"),
                                   {child.database, child.unit, child.parents}};
    const auto created = j::create_journal(this->catalog, context, child);
    EXPECT_EQ(created.outcome, f::Creation::created);
    auto read = j::JournalReader<typename TestFixture::File>::open(this->folder.open(created.name));
    EXPECT_FALSE(read.header().previous_file);
    const auto inventory = this->catalog.scan();
    ASSERT_NE(inventory.database(child.database), nullptr);
    EXPECT_EQ(inventory.database(child.database)->parents_of(child.unit).state,
              c::ParentState::agreed);
    const auto found = inventory.database(child.database)->find(child.file);
    ASSERT_TRUE(found);
    EXPECT_EQ(found->header.parents, child.parents);
    EXPECT_EQ(found->metadata.lifetime, c::Lifetime::written);
}

TEST_F(MemoryJournal, CommonHeaderRefusalPreservesCatalogDetailBeforeAnyFrameRead) {
    this->create();
    auto file = this->folder.open(this->filename);
    file.write_at(Offset::at(28), b::Bytes{0, 2});
    auto audit = std::make_shared<Audit>();
    try {
        j::JournalReader<AuditedFile>::open(AuditedFile(this->folder.open(this->filename), audit));
        FAIL();
    } catch (const j::JournalRefused &error) {
        EXPECT_EQ(error.fault(), j::HeaderFault::unknown_major);
        EXPECT_EQ(error.common_check(), c::HeaderCheck::unknown_major);
        ASSERT_TRUE(error.common_detail());
        EXPECT_EQ(error.common_detail()->version, c::VersionDomain::common);
    }
    EXPECT_EQ(audit->read_bytes, 32U);
}

TEST_F(MemoryJournal, JournalKindVersionTwoIsRefusedBeforeAnyFrameRead) {
    this->create();
    auto file = this->folder.open(this->filename);
    const auto prefix = file.read(Offset::zero(), c::fixed_prefix_size());
    EXPECT_EQ(b::Bytes(prefix.begin() + 16, prefix.begin() + 20), (b::Bytes{0, 1, 0, 0}));
    file.write_at(Offset::at(16), b::Bytes{0, 2, 0, 0});
    auto audit = std::make_shared<Audit>();
    try {
        j::JournalReader<AuditedFile>::open(AuditedFile(this->folder.open(this->filename), audit));
        FAIL() << "Version 2 journal was accepted";
    } catch (const j::JournalRefused &error) {
        EXPECT_EQ(error.fault(), j::HeaderFault::unknown_major);
        ASSERT_TRUE(error.common_detail());
        EXPECT_EQ(error.common_detail()->version, c::VersionDomain::kind);
    }
    EXPECT_EQ(audit->read_bytes, 32U);
}

TEST_F(MemoryJournal, MissingSlotAreaCannotBeReportedAsACleanEmptyJournal) {
    this->create();
    auto file = this->folder.open(this->filename);
    file.truncate(Count::bytes(b::NumberAccess::raw(file.length()) - 1));
    const auto before = file.read(Offset::zero(), file.length());
    EXPECT_EQ(gyldan::testing::reason_of(&j::JournalRefused::fault, [&] { this->reader(); }),
              j::HeaderFault::cut_short);
    EXPECT_EQ(file.read(Offset::zero(), file.length()), before);
    file.truncate(Count::bytes(20));
    try {
        this->reader();
        FAIL();
    } catch (const j::JournalRefused &error) {
        EXPECT_EQ(error.common_check(), c::HeaderCheck::cut_short);
    }
}

TEST_F(MemoryJournal, AddBatchMultiChunkEquivalenceAndTailIsolation) {
    auto run_sequence = [&](j::WriterOptions options, bool use_batch) {
        this->create();
        auto writer = this->writer(options);
        auto transaction = writer.begin(tx(1));
        std::vector<b::Bytes> expected;
        expected.reserve(1200);
        for (std::size_t group = 0; group != 400; ++group) {
            std::array<std::string, 3> scratch{
                "create-" + std::to_string(group) + "-00000000000000000000000000000000",
                "field-a-" + std::to_string(group) + "-payload-value-0123456789abcdef",
                "field-b-" + std::to_string(group) + "-payload-value-fedcba9876543210",
            };
            std::array<b::ByteView, 3> views{
                b::view_of(scratch[0]),
                b::view_of(scratch[1]),
                b::view_of(scratch[2]),
            };
            for (const auto &item : scratch) {
                expected.push_back(bytes(item));
            }
            if (use_batch) {
                transaction.add_batch(views);
            } else {
                for (const auto view : views) {
                    transaction.add(view);
                }
            }
            // Overwrite caller storage immediately to verify no dangling views in buffer or tail.
            for (auto &item : scratch) {
                std::fill(item.begin(), item.end(), 'X');
            }
        }
        const auto end = transaction.commit(b::view_of("batch-commit"));
        std::vector<j::CommittedTransaction> committed;
        EXPECT_EQ(this->reader()
                      .for_each_committed([&](auto entry) { committed.push_back(std::move(entry)); })
                      .end,
                  j::JournalEnd::clean);
        EXPECT_EQ(committed.size(), 1U);
        EXPECT_EQ(committed.front().end, end);
        EXPECT_EQ(committed.front().records, expected);
        EXPECT_EQ(committed.front().commit_body, bytes("batch-commit"));
        auto file = this->folder.open(this->filename, {f::FileAccess::read_only});
        auto raw_bytes = file.read(Offset::zero(), file.length());
        this->folder.remove(this->filename);
        return raw_bytes;
    };

    // Exercise both tiny multi-flush batches and default 64 KiB chunks, confirming byte-identical wire output.
    for (const auto buffer_bytes : {std::uint64_t{128}, std::uint64_t{64U << 10}}) {
        const auto single_bytes = run_sequence({Count::bytes(buffer_bytes)}, false);
        const auto batch_bytes = run_sequence({Count::bytes(buffer_bytes)}, true);
        EXPECT_EQ(batch_bytes, single_bytes);
    }
}

TEST_F(MemoryJournal, AddBatchExactBoundariesAndMidBatchOversizeRefusal) {
    this->create();
    // Each record adds 4 + size framed bytes. With buffer = 24 bytes:
    // record "aaaa" (8 B) + "bbbb" (8 B) = 16 B (< 24, fast path);
    // next batch "cccc" (8 B) hits 24 B exact boundary and flushes, leaving "dddd" in tail.
    auto writer = this->writer({Count::bytes(24)});
    auto transaction = writer.begin(tx(1));
    std::array<b::ByteView, 2> first_batch{b::view_of("aaaa"), b::view_of("bbbb")};
    transaction.add_batch(first_batch);

    // Oversize record at index > 0 must leave prior buffered records intact and writer healthy.
    b::Bytes oversize(j::detail::payload_limit - 31, 0xAB);
    std::array<b::ByteView, 2> bad_batch{b::view_of("ignored"), b::ByteView(oversize)};
    EXPECT_EQ(gyldan::testing::reason_of(&j::TooLarge::which,
                                         [&] { transaction.add_batch(bad_batch); }),
              j::Oversize::record);
    EXPECT_EQ(writer.health(), j::WriterHealth::healthy);

    // Exact buffer boundary flush followed by a post-flush tail record whose backing buffer is mutated.
    std::string boundary = "cccc";
    std::string tail_record = "dddd";
    std::array<b::ByteView, 2> crossing{b::view_of(boundary), b::view_of(tail_record)};
    transaction.add_batch(crossing);
    std::fill(boundary.begin(), boundary.end(), 'Z');
    std::fill(tail_record.begin(), tail_record.end(), 'Z');

    transaction.commit(b::view_of("ok"));
    std::vector<j::CommittedTransaction> committed;
    EXPECT_EQ(this->reader()
                  .for_each_committed([&](auto entry) { committed.push_back(std::move(entry)); })
                  .end,
              j::JournalEnd::clean);
    ASSERT_EQ(committed.size(), 1U);
    EXPECT_EQ(committed.front().records,
              (std::vector<b::Bytes>{bytes("aaaa"), bytes("bbbb"), bytes("cccc"), bytes("dddd")}));
}

TEST_F(MemoryJournal, AddBatchFlushLengthFaultStopsWriterAndPreservesPriorCommit) {
    this->create();
    auto writer = this->writer({Count::bytes(16)});
    const auto kept = writer.begin(tx(1)).commit(b::view_of("seed"));
    auto file = this->folder.open(this->filename);
    auto transaction = writer.begin(tx(2));
    std::array<b::ByteView, 1> buffered{b::view_of("1234")};
    transaction.add_batch(buffered);
    file.faults().fail_on(f::IoFault::length, f::FailureOrdinal::at(1),
                          std::make_error_code(std::errc::io_error));
    std::array<b::ByteView, 1> trigger_flush{b::view_of("56789012")};
    EXPECT_THROW(transaction.add_batch(trigger_flush), f::IoError);
    EXPECT_EQ(writer.health(), j::WriterHealth::stopped);
    file.heal();
    auto resumed = this->writer();
    resumed.prepare();
    EXPECT_EQ(resumed.position(), kept);
}

TEST_F(MemoryJournal, AddBatchFlushSecondAppendFaultStopsWriterAndPreservesPriorCommit) {
    this->create();
    auto writer = this->writer({Count::bytes(16)});
    const auto kept = writer.begin(tx(1)).commit(b::view_of("seed"));
    auto file = this->folder.open(this->filename);
    auto transaction = writer.begin(tx(2));
    file.faults().fail_on(f::IoFault::append, f::FailureOrdinal::at(2),
                          std::make_error_code(std::errc::no_space_on_device));
    std::array<b::ByteView, 2> multi_frame{
        b::view_of("frame-one-payload-123456"),
        b::view_of("frame-two-payload-123456"),
    };
    EXPECT_THROW(transaction.add_batch(multi_frame), f::IoError);
    EXPECT_EQ(writer.health(), j::WriterHealth::stopped);
    file.heal();
    auto resumed = this->writer();
    resumed.prepare();
    EXPECT_EQ(resumed.position(), kept);
    std::vector<j::CommittedTransaction> committed;
    EXPECT_EQ(this->reader()
                  .for_each_committed([&](auto entry) { committed.push_back(std::move(entry)); })
                  .end,
              j::JournalEnd::clean);
    ASSERT_EQ(committed.size(), 1U);
    EXPECT_EQ(committed.front().end, kept);
}
