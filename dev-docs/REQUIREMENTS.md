# gyldan-journal: requirements

Status: 16 November 2026. Requirements, with proposed interfaces. A signature
marked *proposed* is a starting point, not a decision.

## Purpose

The journal is the truth of a gyldan database. Every committed change is in
it, in order, and everything else a database keeps can be rebuilt from it.

gyldan-journal is the log itself: an append-only file of records grouped into
transactions, made durable at each commit, read back exactly, and able to say
how it ends after a crash. It carries each record as bytes and does not know
what a record means.

## Where it sits

- **Uses:** [gyldan-catalog](../../gyldan-catalog/dev-docs/REQUIREMENTS.md),
  for the common header; [gyldan-files](../../gyldan-files/dev-docs/REQUIREMENTS.md),
  for the file it writes; and
  [gyldan-base](../../gyldan-base/dev-docs/REQUIREMENTS.md).
- **Used by:** [gyldan-shared](../../gyldan-shared/dev-docs/REQUIREMENTS.md).
  See [the repository map](../../dev-docs/repo-map.md).
- **Rules for the code:**
  [C++ coding standards](../../dev-docs/CPP_CODING_STANDARDS.md).

## Requirements

### General

- **JRN-1.** It names no idea of the model. A record is bytes.
- **JRN-2.** A journal holds only journal information. Nothing about segments,
  generations or any other derived state is written to it.
- **JRN-3.** It is written against the `File` concept of gyldan-files, so
  every test runs on a file in memory that can be made to fail.
- **JRN-4.** Every number in a journal is big-endian, the fixed byte order of
  gyldan-base (BASE-40 there): in the headers, in every frame's header and in
  every chunk. No journal records a byte order.
- **JRN-5.** A journal belongs to one unit of a database: one part that is
  written independently of the rest, which is one handle. Its common header
  carries that unit's UUID (CAT-17 of gyldan-catalog), given by the caller
  when the journal is created. A journal names its unit by that UUID and in
  no other way.
- **JRN-6.** No frame at or before the end of a commit that has returned is
  ever removed or rewritten. Only two things are ever cut off a journal: a
  torn end (JRN-43), and a commit whose sync failed (JRN-35). The chunks of
  an aborted transaction stay in the journal for good. Open decision 2 is
  about the one case in which a torn end cannot be told from a frame that a
  commit had made durable.
- **JRN-7.** A journal's history is kept for good. No committed transaction
  is ever removed from a journal, no journal is shortened, rewritten or
  compacted to save space, and nothing gyldan-journal offers deletes a
  journal file or puts a summary in the place of what it held.

### The file

- **JRN-10.** A journal file starts with the common header of gyldan-catalog,
  with the kind `journal`, followed by the journal's own header.
- **JRN-11.** The journal's own header says where this file stands in a chain
  of journal files: its place in the chain, the number of its first frame,
  and the UUID of the file before it. It also holds the version of the frame
  format the file is written in.
- **JRN-12.** After the header the file is a sequence of **frames**. Each
  frame has a marker, the length of its payload, its number, and a checksum
  over its header and payload. Frame numbers rise by one. The checksum is
  CRC-32C (BASE-31 of gyldan-base), computed with its own place in the
  frame's header taken as zero.
- **JRN-13.** A frame starts on an eight-byte boundary. The bytes that pad a
  frame to the next boundary are zero, and so is every reserved byte of a
  frame's header. A frame in which one of them is not zero is not accepted.
- **JRN-14.** A payload has a largest size. A length above it is damage, not
  data.
- **JRN-15.** A journal whose header cannot be read is refused, by name, by
  the reader and by the writer alike, and no transaction is given from it.
  The named cases are: the header is cut short; the file is not gyldan's; it
  is a gyldan file of another kind; its major version is one this code does
  not know; its stated length is out of bounds (CAT-18 of gyldan-catalog);
  the common header's checksum, or the journal's own header's (JRN-17), does
  not match; its database UUID or file UUID is nil; its unused bytes are not
  zero (CAT-19 there); its frame format is one this code does not know. This
  is not one of the ends of JRN-43: nothing after such a header is read.
- **JRN-16.** A journal is created through gyldan-catalog, which names the
  file, writes the common header, and makes the file appear only once its
  header is complete and durable. gyldan-journal supplies its own header and
  writes nothing of the common header.
- **JRN-17.** The journal's own header ends with a checksum of its own,
  CRC-32C, over every byte of the journal's own header before it. The common
  header's checksum does not cover a kind's own header (CAT-14 of
  gyldan-catalog), so this is the checksum that finds damage to a property of
  JRN-11 or JRN-18 when the header is read. Those properties are never
  changed once the file has its name.
- **JRN-18.** The journal's own header also holds the version of the encoding
  its records are written in, as a number the caller gives when the journal
  is created. It is kept once, there, and in no frame and no record. The
  journal does not interpret it, and gives it back to whoever opens the
  journal.
- **JRN-19.** The journal carries no cryptographic hash. Its checksums are
  there to find writes that were torn or damaged.

### Transactions

- **JRN-20.** A frame's payload is a **chunk**. A chunk names its transaction
  by UUID, carries its place in that transaction, counted from zero, and is
  one of three kinds: records, a commit, or an abort.
- **JRN-21.** A commit chunk carries the number of record chunks its
  transaction wrote. A transaction counts as committed only if the record
  chunks read back for it are that many. A commit carries no hash of those
  chunks: each frame's checksum and number already show a damaged or a
  missing chunk.
- **JRN-22.** Several transactions can be open at once. Their chunks
  interleave in the file.
- **JRN-23.** A transaction's UUID is supplied by the caller. The journal does
  not keep every UUID it has ever held in order to refuse a repeat.
- **JRN-24.** A sound frame whose chunk is wrong is damage, and reading stops
  there (JRN-42). The named cases are: the payload is not a chunk; the
  chunk's place is not the next one of its transaction; the chunk is a
  commit whose count does not match the record chunks before it. A reader
  that starts from a kept position (JRN-50) passes over the chunks of
  transactions that ended before that position.
- **JRN-25.** A commit carries a body: bytes supplied by the caller, which
  the journal does not interpret. Reading gives the body back unchanged with
  the transaction. A transaction with no records, a commit with an empty
  body, and a record of no bytes are all valid, and each is read back as it
  was written.
- **JRN-26.** Keeping transaction UUIDs distinct is the caller's concern.
  Beginning a transaction whose UUID is open in the same writer is refused
  (JRN-71). Reading does not look for a repeat: after a transaction has
  ended, a chunk at place zero under the same UUID starts another
  transaction, a chunk at any other place under it is out of place
  (JRN-24), and JRN-45 answers for the latest transaction with that UUID.

### Writing

- **JRN-30.** Records are buffered and written as the buffer fills, without
  waiting for a sync. The number of buffered bytes at which a transaction's
  records are written is an option of the writer, 64 KiB unless given.
- **JRN-31.** A commit writes the transaction's last records and its commit
  chunk after every earlier chunk of the transaction, then syncs once.
- **JRN-32.** A commit returns only when the sync has succeeded. Then the
  transaction survives a power loss.
- **JRN-33.** A rollback leaves no trace if nothing of the transaction was
  written, and writes an abort chunk if something was.
- **JRN-34.** After any failed write the writer writes nothing more. The state
  of the file is not known until it is opened again.
- **JRN-35.** After a failed sync at a commit, the outcome of that commit is
  unknown and is reported as such, by its own named error. The writer then
  cuts the file back to where that commit started and syncs, while the lock
  is still held. A later successful sync is never taken as proof that the
  failed one's bytes are durable.
- **JRN-36.** One writer writes a journal at a time. The journal takes no
  lock itself. Its caller takes the writer's lock of the journal's unit,
  which is gyldan-files', before it opens the journal to write, and holds it
  for as long as the writer exists. A writer is made from the held lock, so
  none can be made without one. The writer uses the lock only as proof that
  it is held. It never takes, releases or owns it, so the same held lock
  guards whatever else its holder writes under it.
- **JRN-37.** A transaction that is destroyed with neither a commit nor a
  rollback is rolled back as JRN-33 describes. If the writer has stopped, it
  writes nothing.
- **JRN-38.** After a failed sync the writer has stopped: it refuses every
  further begin, add and commit until the journal is opened again, whether
  or not cutting the file back succeeded. The failed sync also covered record
  chunks of other open transactions, which are not cut and whose durability
  no later sync can prove. If the cut or its sync fails, what is reported is
  still that the commit's outcome is unknown.
- **JRN-39.** A record, or a commit body, that cannot fit in one payload is
  refused with a named error before any byte of it is written, and the
  transaction stays open. The writer never writes a frame whose payload is
  above the largest size of JRN-14.
- **JRN-80.** A commit ends in exactly one of three ways, and the caller can
  tell which without reading a text:
  - it returns: the transaction is durable (JRN-32);
  - it is refused before any byte of the commit is written (JRN-39, JRN-71):
    the transaction is not committed, and is as it was before the call;
  - an append or the sync of the commit fails: the outcome is unknown, and
    is reported by the one named error of JRN-35. A failed append is unknown
    as a failed sync is, because every byte of the commit may be in the
    file, where a later reader would find the transaction committed.
- **JRN-81.** An append that fails while a record is being added (JRN-30)
  ends that call with the I/O error of gyldan-files. The transaction then
  has no commit in the journal and, the writer having stopped (JRN-34), can
  never be given one: it is known not to be committed.

### Reading

- **JRN-40.** Reading gives every committed transaction, in the order of the
  commits, each with its records in the order they were added and with its
  commit's body.
- **JRN-41.** A transaction with no commit by the end of the journal never
  happened.
- **JRN-42.** No transaction is ever skipped. Reading stops at the first thing
  it cannot account for.
- **JRN-43.** Reading says how the journal ends, as one of three named ends:
  - **clean:** no bytes after the last good frame;
  - **torn:** a write that did not finish. It is cut off before the journal is
    written again;
  - **damaged:** anything else. It is reported with where it starts and what
    was found.
- **JRN-44.** A power loss during a commit that spans several frames is a torn
  end, not damage. The rule that tells the two apart allows for good frames
  of an unfinished commit lying after a bad one.
- **JRN-45.** The outcome of a transaction can be asked of a reader by its
  UUID: committed, aborted, unfinished, or not known. A reader answers from
  what it has read. One that read the whole journal answers for every
  transaction in it. One opened from a later position answers "not known"
  for a transaction that ended before that position. So asking about any
  transaction whatever costs a read of the whole journal. A writer does not
  answer.
- **JRN-46.** A frame is **sound** when its marker, its length, its checksum,
  its reserved bytes and its padding are all as JRN-12 to JRN-14 require.
  The rule that tells a torn end from damage is applied at the first bytes
  that are not the next sound frame:
  - a sound frame in that place whose number is not the next one is damage,
    even when nothing follows it;
  - bytes that are not a sound frame, with no sound frame anywhere after
    them, are a torn end;
  - bytes that are not a sound frame, with sound frames after them, are a
    torn end only if no commit among those frames is borne out by the chunks
    of its transaction (JRN-21). If one is, a committed transaction lies
    beyond the bad bytes, and that is damage.
- **JRN-47.** Reading never changes the file. A torn end is cut off only by a
  writer, at the end of the last good frame, and the cut is made durable
  before anything is appended. A damaged journal is never cut and never
  opened to write.

### Opening

- **JRN-50.** Opening a journal to write, or to read what follows a known
  point, costs time that does not grow with the length of the journal.
- **JRN-51.** To that end the journal records, durably and in a place that is
  checked and never simply trusted, where its last commit ended, which
  transaction that commit ended (JRN-62), and where reading must resume.
- **JRN-52.** The point to resume from is the first frame of the earliest
  transaction still open. Chunks of an open transaction can lie before the
  end of the last commit.
- **JRN-53.** If that record cannot be trusted, the whole journal is read. The
  result is the same.

### Positions

- **JRN-60.** A position in a journal is a typed value that a caller can keep
  and later give back, to ask whether the journal runs past it and to read
  from it. What a caller keeps is opaque to the caller.
- **JRN-61.** Asking whether a journal runs past a kept position reads no
  frame. The answer is one of three, by name: the journal ends at the
  position; it holds bytes past it; it is shorter than the position, which
  means the journal is not the one the position was taken from.
- **JRN-62.** A writer says where the journal's durable commits end, as a
  position, and which transaction's commit ends there, by its UUID, or that
  the journal holds no commit. It says both as soon as it is opened, at the
  cost of JRN-50, and after every commit that returns. A reader gives each
  committed transaction with its UUID and the position just past its commit.
  The UUID is the one the caller chose when it began the transaction
  (JRN-23), before any byte of the transaction was written.

### Named reasons

- **JRN-70.** What was found where a torn or damaged end starts, and why a
  journal is refused, is each a named value that a caller or a test can ask
  for. No caller reads a text to learn it. The names are:
  - for a frame: cut short; no marker; a length out of bounds; a checksum
    that does not match; reserved bytes or padding that are not zero; a
    number that is not the next one;
  - for a chunk: the cases of JRN-24;
  - for a header: the cases of JRN-15.
- **JRN-71.** A call that the state of a writer or of a transaction does not
  allow is refused with a state error that names which: a transaction used
  after its commit or rollback; a transaction begun under a UUID that is
  open in the same writer; a begin, add or commit on a writer that has
  stopped; any call in a child of `fork` on a writer opened before the fork
  (JRN-90).

### After a fork

- **JRN-90.** A writer that was opened before a `fork` is unusable in the
  child. When it is opened, the writer keeps the value gyldan-files gives to
  tell a child from its parent (FILES-53 there). In a process where that
  value is another, every call on the writer and on each of its
  transactions is refused with the state error of JRN-71, before anything is
  read or written. The parent's writer is unaffected.
- **JRN-91.** Letting go of such a writer, or of a transaction of it, in the
  child writes nothing at all: no abort chunk, whatever JRN-37 says of a
  transaction destroyed while open, no cut, no sync and no other change to
  the file. The journal holds no lock of its own (JRN-36), so it releases
  none.
- **JRN-92.** The source of that value is a collaborator, so a test stands
  for a fork without making one. A reader changes no file (JRN-47), and
  nothing is asked of it after a fork.

## Interface (proposed)

Namespace `gyldan::journal`.

```cpp
class FrameNumber;              // typed number: first(), next()
class FrameFormat;              // typed number: the version of the frame format; current()
class RecordEncoding;           // typed number: the version of the records' encoding, as the caller gives it (JRN-18)
class JournalPosition;          // JRN-60: a frame number and a byte offset; opaque to callers
class TransactionId;            // a base::Uuid that names a journal transaction

struct JournalHeader {          // the journal's own part, after the common header
    ChainPlace place;                    // this file's place in its chain
    FrameNumber first_frame;
    std::optional<catalog::FileId> previous_file;
    FrameFormat frames;                  // JRN-11
    RecordEncoding records;              // JRN-18: not interpreted here
};

// JRN-16: made through the catalogue, which names the file and writes the common header.
// The common header carries the journal's unit (JRN-5).
template<files::Folder Folder>
catalog::Created create_journal(catalog::Catalog<Folder>&, const catalog::CommonHeader&, const JournalHeader&);

enum class JournalEnd { clean, torn, damaged };
enum class Outcome { committed, aborted, unfinished, unknown };

enum class Found {              // JRN-70: what lies where the end starts
    nothing,                                                      // a clean end
    frame_cut_short, no_frame_marker, length_out_of_bounds, bad_frame_checksum, bad_padding,
    frame_out_of_sequence,                                        // JRN-46: always damage
    not_a_chunk, chunk_out_of_place, commit_mismatch,             // JRN-24: always damage
};
enum class HeaderFault {        // JRN-15: why a journal is refused
    cut_short, not_gyldan, not_a_journal, unknown_major, bad_length, bad_checksum,
    nil_identity, unused_not_zero, unknown_frame_format,
};
enum class Misuse {                                                                  // JRN-71
    transaction_ended, transaction_already_open, writer_stopped,
    opened_before_fork,                                                              // JRN-90
};
enum class Oversize { record, commit_body };                                         // JRN-39
enum class Beyond { nothing_more, more, journal_is_shorter };                        // JRN-61

struct CommittedTransaction {
    TransactionId id;
    std::vector<base::Bytes> records;
    base::Bytes commit_body;             // JRN-25
    JournalPosition end;                 // just past its commit
};

template<files::File File>
class JournalReader {
public:
    static JournalReader open(File file);                                 // throws JournalRefused
    static JournalReader open_from(File file, JournalPosition from);      // JRN-50; throws JournalRefused
    static Beyond beyond(const File& file, JournalPosition kept);         // JRN-61: reads no frame

    const JournalHeader& header() const noexcept;                          // JRN-11, JRN-18
    template<class Visit> JournalEnded for_each_committed(Visit&&);        // in commit order
    Outcome outcome_of(const TransactionId&) const;                        // JRN-45: from what this reader read
};
struct JournalEnded { JournalEnd end; JournalPosition good_end; Found found; };

struct WriterOptions {
    base::ByteCount buffer = base::ByteCount::kibibytes(64);              // JRN-30
};

// `Process` says whether this is a child of fork (JRN-90, JRN-92); a test supplies its own.
template<files::File File, files::FileLock Lock, files::ProcessSource Process = files::SystemProcess>
class JournalWriter {
public:
    // JRN-36: `held` is the writer's lock of the journal's unit, taken by the caller
    // and never owned or released here.
    // JRN-50; cuts a torn end (JRN-47); throws JournalRefused, JournalDamaged.
    static JournalWriter open(File file, const Lock& held, WriterOptions = {});

    const JournalHeader& header() const noexcept;           // JRN-11, JRN-18
    JournalTransaction<File, Lock, Process> begin(const TransactionId&);   // throws JournalStateError
    JournalPosition position() const noexcept;              // JRN-62: just past the last durable commit
    std::optional<TransactionId> last_commit() const;       // JRN-62: the transaction whose commit ends there
    WriterHealth health() const noexcept;                   // healthy, stopped (JRN-34, JRN-38)
};

template<files::File File, files::FileLock Lock, files::ProcessSource Process = files::SystemProcess>
class JournalTransaction {
public:
    ~JournalTransaction();                                  // JRN-37: rolls back if still open; JRN-91: writes nothing in a child of fork
    // JRN-30; throws TooLarge, JournalStateError, and files::IoError for a failed append (JRN-81).
    void add(base::ByteView record);
    // JRN-31, JRN-32, JRN-80; throws CommitOutcomeUnknown, TooLarge, JournalStateError.
    JournalPosition commit(base::ByteView commit_body);
    void rollback();                                        // JRN-33
};

class JournalRefused       : public std::runtime_error { public: HeaderFault fault() const noexcept; };
class JournalDamaged       : public std::runtime_error {
public:
    Found found() const noexcept;
    JournalPosition at() const noexcept;
};
class CommitOutcomeUnknown : public files::IoError {};       // JRN-80: a failed append or a failed sync of a commit
class JournalStateError    : public std::logic_error  { public: Misuse misuse() const noexcept; };
class TooLarge             : public std::length_error { public: Oversize which() const noexcept; };
```

A second attempt to take the lock of JRN-36 is refused by gyldan-files with
its `LockBusy`.

## Tests required

All on a file in memory, and a selection again on disk.

- Round trip: transactions of every size, interleaved, read back exactly,
  each with its commit's body. Among them a transaction with no records, a
  commit with an empty body and a record of no bytes (JRN-25).
- A power loss at every byte of a multi-frame commit: each gives a torn end
  and the committed prefix, never damage, never a lost commit (JRN-44).
- A journal cut at every byte, then opened to write: the file is cut back to
  the end of its last good frame, a new transaction commits, and reading
  gives the earlier commits followed by the new one, with a clean end. Again
  on disk, where the commit that was cut off stays unfinished (JRN-47).
- Each case of JRN-46: bad bytes at the very end; bad bytes followed by
  frames of an unfinished commit; bad bytes followed by a whole committed
  transaction; a sound frame with the wrong number at the very end.
- Damage in every part of a frame and of the header, reported by name and
  position (JRN-70). A frame whose padding or reserved bytes are not zero is
  not accepted (JRN-13). Damage to the journal's own header is refused as a
  checksum that does not match, while the common header still checks
  (JRN-17).
- The version of the records' encoding given at creation is given back by a
  reader and by a writer, whatever number it is (JRN-18).
- Each case of JRN-24, in journals built frame by frame so that every frame
  is sound and only the chunks are wrong.
- Each case of JRN-15 refused by name, by the reader and by the writer, with
  no transaction given. A file cut inside its header is one of them.
- A failed append and a failed sync at every point of a commit: JRN-34 and
  JRN-35. Each is reported as an unknown outcome (JRN-80). After each, the
  writer refuses every further call (JRN-38), and the journal opens again to
  its committed prefix, with or without the commit that failed.
- A failed append while a record is added: the call fails with the I/O
  error, and no later reading gives that transaction as committed (JRN-81).
- After any run of commits, rollbacks, failed commits and openings to write,
  every transaction whose commit returned is still read, in order (JRN-6,
  JRN-7).
- A transaction dropped while open: an abort is read if anything of it was
  written, nothing if not, and nothing is written on a stopped writer
  (JRN-37).
- A record and a commit body too large for one payload, each refused by name
  with nothing written (JRN-39).
- Each case of JRN-71 refused by name.
- A UUID used again after its transaction ended (JRN-26).
- Opening a long journal reads a bounded number of bytes (JRN-50), counted on
  the file in memory.
- The record of JRN-51 damaged in every way: opening falls back to reading
  the whole journal and gives the same result.
- The outcome of a transaction asked of a reader of the whole journal and of
  one opened from a later position (JRN-45).
- A kept position asked about on a journal that ends there, one that runs
  past it and one that is shorter (JRN-61).
- A writer says where the durable commits end and which transaction's commit
  ends there: on a journal with no commit, after each commit, and when a
  long journal is opened again, reading a bounded number of bytes (JRN-62).
- A fork, stood for by a process source that changes its value: every call
  on the writer and on an open transaction is refused by name, and
  destroying both leaves the file's bytes and its durable bytes exactly as
  they were, with no abort chunk. With the value unchanged, the same writer
  goes on working (JRN-90, JRN-91).
- A journal made through the catalogue: a creation interrupted at each point
  leaves no journal that is listed (JRN-16).
- A second writer refused: a second attempt to take the unit's lock fails
  with `LockBusy`, so no second writer is made (JRN-36).

## Out of scope

- What a record means and how it is encoded:
  [gyldan-core](../../gyldan-core/dev-docs/REQUIREMENTS.md).
- Which journals a database has and how they relate:
  [gyldan-catalog](../../gyldan-catalog/dev-docs/REQUIREMENTS.md).
- Replaying a journal into a database:
  [gyldan-shared](../../gyldan-shared/dev-docs/REQUIREMENTS.md).

## Settled choices

Choices that need no further decision.

- **A journal is one file.** Its header keeps the properties of JRN-11 so that
  splitting a journal can be added.
- **The largest payload is 64 MiB.**

## Deferred

Not in the first build. Each is an addition that can be made later without
undoing what is built first.

- **One sync shared by commits that arrive together.** In the first build
  each commit syncs (JRN-31). When it is added, no commit returns before the
  sync that covers it (JRN-32).

## Open decisions

1. **How the end is recorded** (JRN-51). Proposed: two slots near the front
   of the file, written in turn, each with a sequence number and a checksum;
   opening takes the newer one that checks. The alternative is a small file
   beside the journal. Each needs something the `File` concept of
   gyldan-files does not offer: the first, writing bytes at an offset of a
   file, within its length; the second, replacing a small file in one step.
   Whichever is chosen, gyldan-files gains that operation, and its file in
   memory tracks what of it is durable. Which operation that is is open
   decision 1 of gyldan-files, and the two are settled together.
2. **A last frame that was made durable and damaged afterwards.** The bytes
   alone cannot tell it from a write that never finished (JRN-46), so a
   writer would cut it off and a commit that had returned would be lost
   without a word. The options:
   - cut it off as a torn end, as the bytes say;
   - report damage whenever bad bytes lie before the end of the last commit
     that the record of JRN-51 names, and never cut there. The answer then
     depends on that record being trusted, which qualifies JRN-53, and on
     the record naming only a commit that has returned, which bears on
     decision 1.
