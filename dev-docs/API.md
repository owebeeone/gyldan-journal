# Journal API and byte layout

Selected 17 November 2026 against the implemented Base, Files and Catalog APIs.
This selects the concrete spelling of the earlier proposed interfaces. See
PROBE_REVIEW.md for the MacBook probe comparison. The probe's standalone header,
24-byte frame header and hash-bearing commit format are not binary-compatible.

## Public headers and collaborators

Include `<gyldan/journal/journal.h>` and link `gyldan::journal`. Separate headers
are types.h, format.h, checkpoint.h, reader.h and writer.h. Production dependencies
are Base, Files and Catalog only. No OS calls, model schema, file deletion,
rotation, cryptographic hashing or persistent transaction index is introduced.

`JournalReader<File>` uses a public Files File. `JournalWriter<Traits>` and
`JournalTransaction<Traits>` have one traits parameter with file, lock, process
and reopener types. `JournalTraits<File, Lock, Process, Reopen>` is a convenience
binding. File meets files::File. Lock supplies const status()/hold() and must
remain exclusively held by the caller. Process supplies const current().
Reopen is a callable returning a fresh read/write File for the same physical
journal. `FileReopener<Folder>{&folder, filename}` forwards to public Folder::open.

Writer and transaction handles borrow the held lock and process source; both
must outlive every handle. Transactions retain shared writer state and therefore
may outlive the outer writer object. Calls are serialized by the caller. The
writer acquires/releases no lock and rejects shared, released or inherited
proofs. File replacement is checked before any failed-sync cleanup truncation.

## Opening and preparation: explicit cost boundary

```cpp
auto writer = JournalWriter<Traits>::open(file, held_lock, process, reopener, options);
writer.prepare(); // explicit, potentially long tail inspection/recovery
// begin() invokes prepare() if it has not already completed.
auto transaction = writer.begin(id);
transaction.add(record_bytes);
auto end = transaction.commit(commit_body);
```

Open validates bounded common/kind headers, two fixed slots and their commit
and resume anchor frames. It does not replay history or inspect a long suffix.
Header size is bounded by Catalog, and an anchor payload by 64 MiB. Thus opening
work is bounded independently of journal length and the age of an interleaved
transaction. Queries immediately expose the validated checkpoint and its last
commit identity. They do not assert that a suffix has been inspected.

Before any new append, prepare() validates the resume-to-snapshot-end window.
This separate operation can take time proportional to that window, including
an old interleaved transaction. It checks the pending limits using chunk metadata
while discarding record bodies and historical outcome entries. It restores a checkpoint
after validating the data it will protect, rewriting verified frames beyond
the protected end and syncing those writes. A safe torn cut is synced before
appending. Damage or an ambiguous checkpoint refuses unchanged.
Shared should prepare/replay before deciding its durable-before-visible state.

Preparation also terminates unfinished native assemblies recovered from an
earlier writer by appending native abort frames with their next chunk indices.
It never aborts pending transactions owned by the current prepared writer.
These frames preserve intervening commits and make later saved positions agree
with full replay; they add no model record, transaction UUID or extra commit
barrier. The next normal commit barrier covers the appended abort frames.

### Explicit clean-input checkpoint repair

Ordinary `open` remains strict when an end slot is damaged. An explicitly
authorized recovery controller validates its complete logical source plan, then
obtains an owner-bound proof:

```cpp
auto input = JournalReader<File>::open(read_only_file)
    .recovery_input(validate_every_complete_logical_transaction);
auto writer = JournalWriter<Traits>::recover_open(
    writable_file, held_lock, process, reopener, std::move(input), options);
```

`recovery_input` consumes a reader captured from the beginning. A reader opened
from a saved position cannot qualify; a historical-prefix scan cannot substitute
for the required complete scan. It requires clean captured native EOF, validates
every decodable slot's protected references, and visits every complete
transaction. Logical refusal, torn or malformed data and missing protected bytes
leave every byte unchanged. The opaque move-only proof retains the original
physical pin, exact EOF, headers and a bounded-read checksum of the full input.
`recover_open` revalidates exclusive/process authority, the reopened physical
identity and unchanged capture before effects. It rewrites the frames between
the independently protected end and the last complete commit, then syncs. It
writes and syncs an adjacent slot pair naming the final two complete commits
(or initial/last). It never truncates. Changed captures refuse with
`recovery_input_changed`. Sync/write failures retain their provider error.
Another explicit clean capture can retry an interrupted slot repair.

An independently certified prefix can instead qualify only its required suffix:

```cpp
auto input = JournalReader<File>::open_from(read_only_file, seed)
    .recovery_input_from(seed, preceding_transaction, validate_suffix_transaction);
```

The caller must already hold evidence for the complete prefix represented by
`seed`. Journal validates the saved native commit/resume boundary and preceding
UUID, then scans the captured resume-to-EOF suffix with normal frame checks and
no historical outcome index. It still refuses a torn required suffix or a valid
checkpoint claiming missing bytes. It checks older protected coordinates without
rereading prefix records. The opaque proof fingerprints headers/slots, the seed
commit boundary and the required suffix separately; `recover_open` rechecks those
same regions, physical identity and exact EOF before any mutation. It does not
checksum or decode record frames before the required resume window. An
interleaved saved position can require a window beginning before its own commit;
a noninterleaved position begins at that commit's end. Ordinary full-input
recovery and full reader scans retain their complete validation rules.

For a sealed-restart certificate, use the certificate's replay-before position
and replay-previous UUID. The represented-before position would include a
pre-cut transaction in the suffix and is not the restart boundary.

### Definite staging failure and a fresh writer

Only a stopped `add`/`add_batch` path can issue
`writer.staging_failure(failed_transaction)`. This opaque copyable proof pins the
failed native state and its previously acknowledged boundary. It does not make
that stopped writer usable. Under a newly held matching exclusive proof,
`JournalWriter<Traits>::resume_after_staging_failure(file, held, process,
reopener, proof, options)` opens and prepares a fresh writer. It verifies the
same physical journal and preserved acknowledged prefix, refuses a commit of
the failed UUID, and retains valid intervening commits by other writers. Only
the usual safely uncommitted torn suffix may be cut. Commit-phase failures
cannot manufacture this staging proof and retain their unknown-outcome rules.

Reader open/open_from capture a file end without replaying frames. Iteration
performs the actual window scan and never chases growing EOF. A kept position
stores an earliest-active resume coordinate, so a later commit can recover
records that preceded the saved commit. Chunks of transactions completed before
the boundary are suppressed. `beyond(file, position)` reads headers and length,
never a frame or slot; it is not a validity audit of any suffix.

`for_each_committed(visitor, OutcomeRetention::discard)` performs the same full
window/protected-tail validation without retaining a historical outcome index.
The default retains outcomes for `outcome_of`. Both modes enforce the same
pending limits. Completed transactions release their pending charge, and
the optional historical outcome index grows separately with the observed IDs.

`for_each_commit_summary(visitor)` validates the same captured window,
pending limits and protected tail. It discards outcomes and staged payloads.
Each owning `CommitSummary` includes the transaction id, end position,
commit body and `has_records`. Even a single zero-length record makes this
flag true. This scan supports physical checks and control discovery.
Logical replay still requires validation of the records themselves.

`for_each_record_stream(visitor)` passes a summary and a borrowed
enumerator. Call `enumerate(consume)` inside the visitor to receive a
byte view per record. The enumerator expires at visitor return and each
view expires at consumer return. The reader revisits the attempt's
first frame through the frame preceding commit, skipping interleaved
attempts. It checks chunk sequence and count, frame checksums and an
aggregate CRC32C covering matching frame positions, numbers, lengths
and payloads. Treat the records as provisional until enumeration returns
successfully. An interrupted enumeration supplies no proof. Interleaved
attempts can cause repeated frame reads. The corresponding
`for_each_record_stream_prefix` has the historical restrictions below.

`for_each_committed_prefix(visitor)` is explicitly historical dependency evidence.
It validates frame/chunk checksums, sequencing and commit assembly from the same
captured beginning/resume point and EOF, but does not require the unrelated later
protected checkpoint end. The visitor stops at the required committed boundary;
damage in the required prefix still refuses. It discards outcome history. It
neither certifies the current/latest tail nor relaxes ordinary full scan, writer
preparation, recovery or outcome queries. Shared uses it only for a required
ancestor prefix, while explicitly requested units receive full-tail validation.

`Reader::beginning_position()` returns the owner's opaque before-first position.
`Reader::verify_position(position, optional_transaction_id)` verifies a claimed
saved boundary against that reader's captured file end, its exact commit identity
and commit/resume anchor frames. An absent transaction is accepted only for the
exact initial position. This bounded, read-only proof neither scans the preceding
history nor repairs checkpoint slots, and does not replace validation of the
replay window. Shared uses it to prove the predecessor recorded with a working
copy without interpreting JournalPosition's private coordinates.

## Transactions and results

TransactionId wraps Base Uuid without treating nil as absence. Active IDs are
unique in one writer; completed IDs may be reused. No historical writer UUID
set or writer outcome query exists. Reader outcome_of answers committed,
aborted, unfinished or unknown from its observed span, with latest reuse winning.
Records and commit bodies are opaque owning bytes. An empty record remains an
entry; no-record transactions and empty commit bodies are valid.

`PendingLimits` defaults to 1,000,000 simultaneous pending transactions and
2 GiB of total pending record charge. The record charge includes each pending
record's payload and 64 bytes per record, including empty ones. Set
`PendingLimits::transactions` and `PendingLimits::record_bytes` to configure
the two bounds. Pass the limits to `JournalReader::open(file, limits)` or
`JournalReader::open_from(file, position, limits)` and set the writer's
`WriterOptions::pending_limits` to use the same bounds across readers and
writers. The writer counts open transactions and includes buffered records.
Commit or rollback releases the transaction's charge. The limits apply to
pending state independently of the size of committed journal history.

`JournalLimit::fault()` reports `pending_transactions` or `pending_records`.
A writer's limit refusal during begin or add leaves previously accepted records
unchanged. A scan encountering a limit refuses at that point. Recovery and
upgrade propagate the refusal without authorizing any source repair or cut.
The limits apply to existing files without changing the wire format.

`JournalTransaction::add_batch(span<const base::ByteView>)` admits one logical
call's records together. It checks every size and prepares owned records, frame
encodings, counter transitions and buffer state before the first append. A size,
counter or allocation refusal leaves the healthy attempt's earlier accepted
records unchanged. A provider failure during streaming stops the writer; the
partial batch cannot later acquire a commit. The existing `add` operation remains
available for one record. Neither operation makes records durable before commit.

FrameNumber, ChainPlace, FrameFormat, RecordEncoding, ChunkIndex, ChunkCount and
SlotSequence are distinct Base typed numbers. Explicit of() factories construct
values; representations are reached through NumberAccess only. RecordEncoding
is an opaque caller-selected u32 and is never interpreted. WriterOptions::buffer
is a ByteCount, default 64 KiB; the payload limit is 64 MiB including metadata.
No record is fragmented. Counter exhaustion is JournalLimit, never wraparound.

CommittedTransaction owns id, records, commit_body and its JournalPosition end.
Callbacks may consume it; exceptions propagate without changing file bytes.
JournalEnded reports clean/torn/damaged, last good boundary, a named Found and
byte offset. Reader protection() separately reports trusted/untrusted checkpoint
evidence. Readable transactions do not repair an untrusted slot.

## Commit failure contract

All commit encoding, limit checks and allocations for its encoded frames and
slot finish before its first append. Oversize/state refusals preserve the open
transaction. Once a provider mutation is attempted, every provider exception
produces CommitOutcomeUnknown and stops the writer. This includes an unexpected
exception after a collaborator changed bytes; it cannot masquerade as a definite
preflight refusal.

CommitOutcomeUnknown is a journal runtime_error, not a fabricated Files I/O
error. stage() names append/data_sync/slot_write/slot_sync. primary_error()
preserves the exact original exception_ptr, including a Files IoError's fault,
code and subject. cleanup()/cleanup_error() independently preserve the result
of permitted cleanup. This supersedes the illustrative IoError inheritance in
the earlier proposed interface and retains non-I/O provider causes too.

Only failure of the first/data sync permits a cleanup attempt. Reopen a fresh
handle through the supplied collaborator, verify physical identity, truncate to
commit-start (not the transaction's earlier streamed records), and sync. Files'
failed-open poison is never cleared or bypassed. Failure of append, slot write
or slot sync performs no cleanup write. Every outcome remains unknown regardless
of cleanup success. Subsequent begin/add/commit refuse on that writer.

Add failures propagate their original provider error, stop the writer and cannot
acquire a commit later. Rollback writes an abort only for streamed chunks;
stopped/foreign-process destruction writes nothing. Every writer/transaction
operation checks process identity before file access, including queries.

JournalRefused carries a HeaderFault and, for common-envelope refusals,
common_check()/common_detail() preserving Catalog's named diagnostics.
JournalDamaged carries Found and an opaque boundary. JournalRecoveryRefused
names untrusted_commit_boundary, distinct from confirmed frame damage.
JournalStateError::misuse, TooLarge::which and JournalLimit::fault are named
values; no caller parses messages.

## Persistent bytes

All numeric fields are big-endian. CRC-32C is reflected Castagnoli with the Base
initial/final convention. Public runtime structs are never written as native
memory. The following lengths and offsets describe the selected wire, not a
second copy of Catalog's common envelope.

### Immutable journal kind header: 64 bytes

| Offset | Width | Field |
| --- | --- | --- |
| 0 | 8 | Chain place |
| 8 | 8 | First frame number |
| 16 | 16 | Previous file UUID, zero when absent |
| 32 | 4 | Frame format, current 1 |
| 36 | 4 | Opaque record encoding |
| 40 | 20 | Reserved zero in current minor |
| 60 | 4 | CRC-32C of bytes before this checksum |

Common kind major/minor is 1.0. The first build creates only the first chain
file, with no previous file. Handle parents remain Catalog fields and never
become a file predecessor. Newer minor kind headers may add bounded optional
bytes before their final CRC; known fields remain at these offsets.

### Frame: 32-byte header, payload, zero padding to eight bytes

| Offset | Width | Field |
| --- | --- | --- |
| 0 | 4 | Marker `gjrn` |
| 4 | 4 | Payload length, at most 64 MiB |
| 8 | 8 | Frame number |
| 16 | 4 | CRC-32C over header with this field zero, then payload |
| 20 | 12 | Reserved zero |

Padding is not CRC-covered and must independently be zero. A sound frame at the
wrong next number is damage even at EOF. Ordinary replay never skips corruption.
Unprotected bad bytes with later sound frames are torn only if no justified
later commit is present; the diagnostic pass emits no transaction across a gap.
Protected-prefix damage is never a torn write.

### Chunk: 24-byte prefix and kind-specific body

Prefix: transaction UUID (16), chunk index (u32), kind (u8: records 1, commit 2,
abort 3), reserved zero (3). Records body is count (u32), then length (u32) and
bytes for each whole record. Commit body is record-chunk count (u32), body length
(u32), then body bytes. Abort has no body. There is no cryptographic digest.
A single record or commit body can hold at most 64 MiB minus 32 bytes.

### Opaque position: 64 bytes

File UUID at 0, endpoint u64 at 16, next frame u64 at 24, resume offset u64 at
32, resume frame u64 at 40, commit-frame offset u64 at 48, `JPOS` at 56 and
CRC-32C over bytes 0..59 at 60. JournalPosition::encode/decode own this format;
callers retain the value without manufacturing or interpreting coordinates.
Copied folders keep persisted identities/positions; the caller selects the local
instance. No global registry or prefix hash is introduced.

### Alternating end slots: 128 bytes each, after immutable headers

| Offset | Width | Field |
| --- | --- | --- |
| 0 | 8 | `GYJEND01` |
| 8 | 8 | Slot sequence |
| 16 | 4 | Has-commit flag, 0 or 1 |
| 20 | 4 | Reserved zero |
| 24 | 64 | Encoded position |
| 88 | 16 | Last transaction UUID; zero when absent, or a valid nil ID when present |
| 104 | 20 | Reserved zero |
| 124 | 4 | CRC-32C over bytes 0..123 |

Creation writes two identical sequence-zero/no-commit slots. Commit sequence n
writes slot n modulo two, after the data sync, then syncs again. Except the
initial pair, both slots must be valid with adjacent sequences and matching
slot parity. An invalid/missing slot can hide a newer acknowledgement: do not
select the older one and truncate. Valid references beyond EOF or to damaged
anchor frames are damage. The frame area begins after both slots.

CRC-valid metadata is not a whole-history audit and cannot detect arbitrary
corruption in bytes that have not been read. Iteration checks those frames.
Checksums are corruption checks, not cryptographic tamper detection. Files'
actual native durability limitations remain in its own validation report.

### Checkpoint recovery with streamed records

The rvalue reader operations `recovery_input<true>` and
`recovery_input_from<true>` pass a commit summary and a borrowed record
enumerator to the admission callback. Consume it synchronously and finish
logical validation before returning. Record bytes are provisional until
enumeration succeeds. The default visitor still gets owning transactions.
Both forms retain the physical identity, protected-end, fingerprint and
clean-tail checks. The seeded form still requires independent prefix proof.

### Selected record locations

On pinnable files the borrowed enumerator can create an index retaining
the opened file. During located enumeration use keep with the original
offset and corresponding record bytes. Keep only selected rows. Discard the
index on unsuccessful enumeration. Once complete, freeze the index before
sharing it and supply a separate Window for each traversal. Read ordinals
are zero-based among kept records. The returned view borrows the window
until its next read. Keep the validated pinned range immutable through
application. Normal index() lookups use offsets and lengths. The explicit
diagnostic index<true>() compares selected bytes by CRC32C in tests.
No index data is persisted.
