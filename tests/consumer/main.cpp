#include <gyldan/journal/journal.h>
int other();

int main() {
    namespace f = gyldan::files;
    namespace c = gyldan::catalog;
    namespace j = gyldan::journal;
    namespace b = gyldan::base;
    const auto id = b::Uuid::parse("00112233-4455-6677-8899-aabbccddeeff");
    const auto file_id = b::Uuid::parse("10213243-5465-7687-98a9-bacbdcedfe0f");
    f::MemoryFolders folders;
    auto folder = folders.make(f::FolderPath::from_native("journal-consumer"));
    c::Catalog<c::CatalogTraits<f::MemoryFolder>> catalog(folder, j::kind_readers());
    c::CommonHeader header{c::FileKind::journal(),
                           {c::MajorVersion::of(1), c::MinorVersion::of(0)},
                           c::CommonVersion::current(),
                           c::DatabaseId::from_uuid(id),
                           c::FileId::from_uuid(file_id),
                           c::UnitId::from_uuid(id),
                           c::FileRole::root_journal,
                           c::Coordinates::none(),
                           {},
                           {}};
    const auto created = j::create_journal(
        catalog, {c::DatabaseStem::from_text("sample"), {header.database, header.unit, {}}},
        header);
    f::MemoryLock held{f::MemoryLock::name_type{
        folder, f::FileName::from_native(
                    std::string(c::lock_file_of(header.database, header.unit).text()))}};
    auto process = f::FixedProcess::identified_by(id);
    using Reopen = j::FileReopener<f::MemoryFolder>;
    using Traits = j::JournalTraits<f::MemoryFile, f::MemoryLock, f::FixedProcess, Reopen>;
    auto writer = j::JournalWriter<Traits>::open(folder.open(created.name), held, process,
                                                 Reopen{&folder, created.name});
    auto transaction = writer.begin(j::TransactionId::from_uuid(id));
    transaction.add(b::view_of("record"));
    transaction.commit(b::view_of("body"));
    auto reader = j::JournalReader<f::MemoryFile>::open(folder.open(created.name));
    auto observed = j::Outcome::unknown;
    const auto ended =
        reader.for_each_committed([&](const auto &) { observed = j::Outcome::committed; });
    return ended.end == j::JournalEnd::clean && observed == j::Outcome::committed ? other() : 1;
}
