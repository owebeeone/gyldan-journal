# gyldan-journal: requirements

Status: 16 November 2026. Requirements, with proposed interfaces. A signature
marked *proposed* is a starting point for review, not a decision.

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
- **JRN-4.** Every number in a journal is in the fixed byte order of
  gyldan-base.
- **JRN-5.** A journal belongs to one unit of a database: one handle that is
  written independently. Its common header says which.

### The file

- **JRN-10.** A journal file starts with the common header of gyldan-catalog,
  with the kind `journal`, followed by the journal's own header.
- **JRN-11.** The journal's own header says where this file stands in a chain
  of journal files: its place in the chain, the number of its first frame,
  and the UUID of the file before it.
- **JRN-12.** After the header the file is a sequence of **frames**. Each
  frame has a marker, the length of its payload, its number, and a checksum
  over its header and payload. Frame numbers rise by one.
- **JRN-13.** A frame starts on an eight-byte boundary.
- **JRN-14.** A payload has a largest size. A length above it is damage, not
  data.

### Transactions

- **JRN-20.** A frame's payload is a **chunk**. A chunk names its transaction
  by UUID and is one of three kinds: records, a commit, or an abort.
- **JRN-21.** A commit chunk carries the number of chunks its transaction
  wrote and a hash over them. A transaction counts as committed only if the
  chunks read back match.
- **JRN-22.** Several transactions can be open at once. Their chunks
  interleave in the file.
- **JRN-23.** A transaction's UUID is supplied by the caller. The journal does
  not keep every UUID it has ever held in order to refuse a repeat.

### Writing

- **JRN-30.** Records are buffered and written as the buffer fills, without
  waiting for a sync.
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
  cuts the file back to where that commit started and syncs, while it still
  holds the lock. A later successful sync is never taken as proof that the
  failed one's bytes are durable.
- **JRN-36.** One writer writes a journal at a time. The lock is
  gyldan-files'.

### Reading

- **JRN-40.** Reading gives every committed transaction, in the order of the
  commits, each with its records in the order they were added.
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
- **JRN-45.** The outcome of any transaction can be asked by its UUID:
  committed, aborted, unfinished, or not known to this journal.

### Opening

- **JRN-50.** Opening a journal to write, or to read what follows a known
  point, costs time that does not grow with the length of the journal.
- **JRN-51.** To that end the journal records, durably and in a place that is
  checked and never simply trusted, where its last commit ended and where
  reading must resume.
- **JRN-52.** The point to resume from is the first frame of the earliest
  transaction still open. Chunks of an open transaction can lie before the
  end of the last commit.
- **JRN-53.** If that record cannot be trusted, the whole journal is read. The
  result is the same.

### Positions

- **JRN-60.** A position in a journal is a typed value that a caller can keep
  and later give back, to ask whether the journal runs past it and to read
  from it. What a caller keeps is opaque to the caller.

## Interface (proposed)

Namespace `gyldan::journal`.

```cpp
class FrameNumber;              // typed number: first(), next()
class JournalPosition;          // JRN-60: a frame number and a byte offset; opaque to callers
class TransactionId;            // a base::Uuid that names a journal transaction

struct JournalHeader {          // the journal's own part, after the common header
    ChainPlace place;                    // this file's place in its chain
    FrameNumber first_frame;
    std::optional<catalog::FileId> previous_file;
};

enum class JournalEnd { clean, torn, damaged };
enum class Outcome { committed, aborted, unfinished, unknown };

struct CommittedTransaction {
    TransactionId id;
    std::vector<base::Bytes> records;
    base::Bytes commit_body;
    JournalPosition end;                 // just past its commit
};

template<files::File File>
class JournalReader {
public:
    static JournalReader open(File file);
    static JournalReader open_from(File file, JournalPosition from);      // JRN-50

    template<class Visit> JournalEnded for_each_committed(Visit&&);        // in commit order
    Outcome outcome_of(const TransactionId&) const;
};
struct JournalEnded { JournalEnd end; JournalPosition good_end; std::string found; };

template<files::File File>
class JournalWriter {
public:
    static JournalWriter create(File file, const catalog::CommonHeader&, const JournalHeader&);
    static JournalWriter open(File file);                   // JRN-50; cuts a torn end; throws JournalDamaged

    JournalTransaction<File> begin(const TransactionId&);
    JournalPosition position() const noexcept;              // just past the last durable commit
    std::optional<TransactionId> last_commit() const;
    WriterHealth health() const noexcept;                   // healthy, stopped
};

template<files::File File>
class JournalTransaction {
public:
    void add(base::ByteView record);                        // JRN-30
    JournalPosition commit(base::ByteView commit_body);     // JRN-31, JRN-32; throws CommitOutcomeUnknown
    void rollback();                                        // JRN-33
};

class JournalDamaged       : public std::runtime_error {};
class CommitOutcomeUnknown : public files::IoError {};
class JournalStateError    : public std::logic_error {};
```

## Tests required

All on a file in memory, and a selection again on disk.

- Round trip: transactions of every size, interleaved, read back exactly.
- A power loss at every byte of a multi-frame commit: each gives a torn end
  and the committed prefix, never damage, never a lost commit (JRN-44).
- Damage in every part of a frame and of the header, reported by name and
  position.
- A failed append and a failed sync at every point of a commit: JRN-34 and
  JRN-35.
- Opening a long journal reads a bounded number of bytes (JRN-50), counted on
  the file in memory.
- The record of JRN-51 damaged in every way: opening falls back to reading
  the whole journal and gives the same result.
- A second writer refused.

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

## Open decisions

1. **How the end is recorded** (JRN-51). The proposal is two slots near the
   front of the file, written in turn, each with a sequence number and a
   checksum; opening takes the newer one that checks. The alternative is a
   small file beside the journal.
