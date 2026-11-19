# gyldan-journal design

Status: implementation present 17 November 2026. [API.md](API.md) selects the
implemented interfaces and bytes, superseding illustrative proposals below.
[VALIDATION.md](VALIDATION.md) records conformance and remaining integration
limits; [PROBE_REVIEW.md](PROBE_REVIEW.md) compares the MacBook reference.

## Responsibility and implementation boundary

This repository owns an ordered transactional byte log: framing, buffering,
transaction assembly, CRC-32C checks, append outcomes, durable commit, saved
positions and tail classification. Records and commit bodies are opaque bytes.
It knows no model, segment, generation or derived-state representation
(JRN-1, JRN-2).

Production dependencies are base for semantic quantities, UUIDs and CRC-32C;
files for file I/O, held-lock proof and process identity; and catalog for
common-header encoding, identity validation and staged creation. Tests use
GoogleTest and testing's memory/fault worlds. Core encodes logical records;
shared supplies transactions, holds the unit writer lock, replays records and
publishes database state. Neither is a journal dependency.

An implementation agent may change journal headers, tests and local build
metadata. Other repositories and external dependencies are reference-only
unless separately authorized. This design pass changes documentation only.
No rotation, compaction, reclamation, record fragmentation, cryptographic
hashing or persistent transaction index belongs to the first build.

## Collaborators and public contracts

| Collaborator | Journal's use and ownership boundary |
| --- | --- |
| Base | Named byte counts, offsets, frame/chunk counts, UUID values, big-endian fields and CRC-32C. No cryptographic digest appears in the journal. |
| Files | File length, bounded reads, append, positional write, sync and truncate; a caller-held unit lock and injectable process identity. FILES-17 supplies end-slot writes through the ordinary File concept. |
| Catalog | Logical database/file/unit identities, direct parent-unit lists, common-header codec, kind-header offsets, staged naming/creation and ancestry diagnostics. |
| Shared | Caller-chosen transaction UUIDs and opaque payloads; lock lifetime, model replay, instance selection and durable-before-visible publication. |

`JournalReader` exposes header information, committed iteration, observed
outcomes and the no-frame `beyond` comparison. `JournalWriter` exposes header,
health, `begin`, the last durable position and its transaction UUID. A
`JournalTransaction` exposes `add`, `commit` and `rollback`. Exact class and
method spellings are selected in API.md, including explicit tail preparation.

There is no prepared future-position API. ENG-33 stores the journal's prior
durable position and last committed identity in a candidate state; ENG-36
separately stores that state's own transaction UUID, chosen before writing.
Shared prepares any unvalidated tail before taking the prior mark, then compares
those facts with JRN-62's position and last-commit UUID.
A candidate state never needs to predict its own commit endpoint or encode
journal internals. `commit` returns the actual durable endpoint after both
required syncs.

### Lock and lifetime ownership

The caller acquires the unit writer lock before opening a writer and keeps
it held for the writer's entire lifetime. The writer borrows a const proof of
that hold; it never acquires, releases or owns the lock (JRN-36). No transferred
lock lease or nested acquisition is part of this contract. The same held lock
can guard the caller's engine and mapped work.

Transaction handles retain their shared writer state, but the caller's held
lock must outlive that state and every transaction handle. Calls on one writer
are serialized; interleaving transactions means ordered operations on that
writer, not simultaneous unsynchronized appends. Read callbacks borrow byte
views only for the callback duration; returned transaction values own their
records and commit body.

### Common header and handle ancestry

Catalog creates each journal with logical database UUID, file UUID, owning
unit/handle UUID, role and direct parent-handle list. The logical database UUID
identifies the related file set, not the directory. All files of one handle
agree on its parents. The root list is empty and its unit UUID may equal the
database UUID. A first-build child has one parent in the same database;
multiple-parent handle inheritance is deferred. Catalogue owns consistency,
missing/foreign-parent and cycle diagnostics. Journal preserves those facts
without decoding model records or implementing inheritance.

JRN-8 supplies a pure journal kind-header reader to each catalogue instance.
It validates the immutable kind header and reports a written lifetime with
no closed-content checksum in the first build. It scans no frame and changes
no byte. Shared supplies the reader; catalog gains no reverse dependency.

## Internal modules

| Proposed header group | Responsibility |
| --- | --- |
| `types.h` | Semantic quantities, opaque positions, health/outcome enums and structured errors. |
| `format.h` | Journal header, frames, chunks and end-slot codecs; size/overflow validation. |
| `scanner.h` | Frame order, active transaction assemblies, committed iteration and diagnostic tail analysis. |
| `writer.h` | Buffering, interleaved active transactions, commit/rollback and stopped state. |
| `checkpoint.h`, `recovery.h` | Alternating end slots, protected-prefix evidence, resume points and safe truncation. |
| `testing/conformance.h` | MemoryFile format, lifetime, failure and recovery fixtures. |

All collaborators are substitutable template parameters. OS behavior comes
only through files. New control-flow bodies are braced, and fast syntax-aware
checks inspect all source branches without claiming every platform was built.

## Persistent representation

### Journal header

Catalog's immutable common header precedes the immutable journal kind header.
The kind header contains its chain place, first frame number, optional previous
file UUID, frame-format version and opaque record-encoding version. Its own
CRC-32C covers every encoded kind-header byte before that checksum (JRN-17).
The common-header checksum does not protect kind bytes. Mutable end slots lie
after these headers and outside their checksums.

The first build has one file per journal. Its chain place is first and
`previous_file` is absent, including for a child handle's first journal file.
That field names a previous file of this journal stream, whereas the common
parent list names handles. Neither substitutes for the other. No additional
stream UUID is required: the common file and unit identities already identify
the first-build file. Future splitting is deferred with JRN-11's fields retained.

Header decoding checks family/kind, supported format, bounded stated length,
checksums, identities and required zero fields before reading any frame.
Journal-specific failures use named JRN-15 reasons; common-header failures
preserve catalogue diagnostics. A truncated or refused header yields no
transactions. The record-encoding version is returned unchanged even when
journal code has no knowledge of its meaning (JRN-18).

Creation delegates final naming, common-header writing and complete durable
installation to catalog. Journal supplies only its own header and reserved
end-slot area. Common headers and the immutable kind header are never rewritten
once named. Interrupted creation must never expose a partially initialized
journal as a valid listed file.

### Frame and chunk encoding

A proposed frame header is 32 bytes: marker, payload length, frame number,
CRC-32C and reserved zero bytes. Exact widths are journal-owned format choices.
The CRC covers the frame header with its checksum field treated as zero and
the payload. Frames begin on eight-byte boundaries; alignment padding and
reserved bytes are zero and checked separately. Every numeric field is
big-endian (JRN-4, JRN-12 through JRN-14).

Payload is limited to 64 MiB, including chunk metadata. Each chunk contains a
transaction UUID, its ordinal within that transaction and one of three kinds:
records, commit or abort. A records chunk carries whole length-delimited
records. Records do not span payloads. The writer packs records up to its
buffer threshold, default 64 KiB, or emits a larger fitting record in a chunk
of its own. The threshold controls buffering, not the maximum payload.

A record or commit body that cannot fit with its required envelope in one
payload is refused as `TooLarge` before any byte of it is written. The
transaction remains open and its previous work remains usable (JRN-39).
Validate lengths and overflow before allocation, buffer mutation or I/O. An
empty record remains a distinct zero-length entry; a transaction with no
records and an empty commit body are both valid.

The commit chunk carries the number of records chunks and the opaque commit
body. It carries no hash. Frame numbering, CRC-32C, chunk ordinals and the
records-chunk count establish the required consistency checks. No transaction
or prefix digest is computed or persisted (JRN-19, JRN-21). A sound frame
containing malformed chunk bytes, an unexpected ordinal or the wrong commit
count is damage and ends ordinary reading at that point (JRN-24).

## Writer and transaction state

Writer health is `healthy` or `stopped`. A transaction is open until it commits
or rolls back, or the stopped writer prevents any further work. The writer
retains only active transactions and bounded checkpoint metadata; it keeps no
historical UUID set. Each active entry holds the next chunk ordinal, records
chunk count, buffered whole records and first emitted frame/offset.

`begin(id)` refuses an ID already active in this writer. A UUID may be reused
after its previous transaction ends: the reader accepts ordinal zero as the
start of the next transaction under that UUID. A later nonzero start is out
of place. Outcome lookup reports the latest observed transaction with that
UUID, not a duplicate-identity error (JRN-23, JRN-26). Core's fresh attempt UUID
rule is a caller contract, not a journal history scan.

`add(record)` copies/consumes the input before return, emits buffered records
when the threshold is reached and does not sync. Any append failure stops the
writer. If it occurred during `add`, that transaction has no commit and can
never receive one from the stopped writer: raise the files I/O error, with a
known non-commit (JRN-81). This differs from a failed append during commit.

`rollback()` writes no bytes if nothing was emitted for that transaction;
otherwise it emits an abort chunk. No sync is required solely for rollback.
Lost abort bytes leave the earlier records unfinished, still without a commit.
Destroying an open transaction performs this rollback when safe. Destruction
cannot throw; an I/O failure stops the writer and leaves whatever unfinished
records survived. A stopped writer writes nothing on rollback or destruction;
local cleanup never asserts that an uncertain commit was undone (JRN-37).

### Process identity

A writer captures the injected process identity at open. Every public writer
and transaction call checks it before reading, writing or inspecting file
state; mismatch raises the named opened-before-fork state error (JRN-90).
This includes queries such as header, health and position. Proposed signatures
must allow that refusal: illustrative `noexcept` annotations cannot suppress
this required check. Child-process destruction writes no abort, cut or sync,
and releases no lock because journal owns none. Reader behavior after fork is
not constrained by this component (JRN-91, JRN-92).

## Commit and durability

Preflight commit-body size and all fallible encoding/allocation needed for the
final append before writing any commit bytes. A definite preflight/state
refusal leaves the open transaction as it was. A successful commit follows
one sequence under the caller-held lock:

1. Save the physical file length at commit-start, before final buffered records
   or the commit chunk are appended.
2. Append the remaining records chunks, then the commit chunk in ordinal order.
3. Sync the journal data.
4. Write the alternate end slot naming the durable commit and resume point.
5. Sync the journal again, update the writer's last-durable state and return
   the position just past the commit.

Success requires both ordered syncs (JRN-31, JRN-32). The journal never publishes
a model generation. An explicit empty transaction can commit; a no-change
model transaction may instead be rolled back by its caller. A process can die
between durable completion and returning, so a protected commit does not prove
that the caller received success.

### Failed writes and syncs

| Failure stage | Required result and subsequent action |
| --- | --- |
| Size/state refusal before commit bytes | Definite refusal; transaction retains its prior open state. |
| Append during `add` | Files I/O error; stop writer; this transaction is known not committed because no commit can be appended. |
| Append during commit | `CommitOutcomeUnknown`; stop; no further writes or truncation on this writer. |
| First/data sync | `CommitOutcomeUnknown`; while retaining the caller's lock, attempt truncation to commit-start and sync the cut, then remain stopped regardless of cleanup outcome. |
| End-slot write or second sync | `CommitOutcomeUnknown`; preserve all frames, perform no cleanup/slot retry and remain stopped. |

Commit-start is not the transaction's first streamed record. Earlier records
and other transactions' acknowledged commits may precede it and must remain.
A later successful cleanup sync proves neither the failed commit's durability
nor the durability of other open transactions' earlier chunks. Preserve the
original failure and any cleanup outcome; cleanup never changes the reported
unknown result (JRN-34, JRN-35, JRN-38, JRN-80).

Every later begin, add or commit on a stopped writer refuses by name. A fresh
writer open under held lock is required to inspect/recover the file. The
journal does not revive the failed writer or the caller's stale model objects.

## Reader, positions and end slots

The reader captures an end/checkpoint for one iteration; it does not chase a
concurrent writer's growing EOF. It keeps active assemblies keyed by UUID and
emits transactions only after their commit count and chunk sequence validate.
Records retain addition order; transactions are emitted in commit order.
Abort discards the active assembly. A clean EOF may leave unfinished records,
which emit no committed transaction (JRN-40, JRN-41).

`outcome_of(id)` answers from the span already read: committed, aborted,
unfinished or unknown. A reader opened from a later position cannot report the
outcome of a transaction that ended before it. Reading the whole history is
required to answer an arbitrary historical attempt; a reader may retain those
observations or revisit its scanned span. A writer never answers outcomes.
Visitor exceptions stop iteration without changing bytes or claiming damage.

### Opaque saved positions

Journal owns `JournalPosition` encoding. The proposed value contains a typed
file identity, frame number and byte offset just after a commit, plus the
resume coordinate needed to assemble transactions crossing that boundary.
The caller stores it without interpreting or manufacturing offsets. The
last-commit transaction UUID is separately available from the writer and each
returned transaction (JRN-60, JRN-62).

`beyond(file, position)` reads no frame. It checks the applicable header/file
identity and compares the file length with the saved endpoint, returning
exactly at, bytes beyond, or journal shorter. It does not prove that bytes
beyond the position form a committed transaction (JRN-61). Decoding a saved
value or matching length is not a full integrity audit.

`open_from(position)` establishes a reader for commits after the saved
boundary. It begins parsing at the recorded resume coordinate so transactions
that began earlier can be assembled, while suppressing transactions that ended
at or before the saved boundary. This accounts for interleaving under JRN-24
and JRN-52; it is separate from `beyond`'s no-frame comparison.

### Positions across independent copies

Copying a database folder preserves all persisted database, unit and file
UUIDs, journal bytes and saved coordinates. No identity rewrite or adoption
pass is required. A saved position is applied only to the journal selected in
the opened folder and validated under that journal's rules. Runtime file
handles, writer state and held-lock proofs never cross to another open.

Persisted UUID equality cannot distinguish the original folder from an
identically copied one. The caller selects the database instance; shared
compares its published prior mark and own transaction identity with the local
journal. This contract adds no prefix hash or global search to detect arbitrary
divergence between copied folders. A foreign file identity, invalid coordinate
or shorter local journal is refused through the applicable position/header
contract, while actual frame content is validated when read.

### Alternating end records

Two reserved fixed-size slots follow the immutable headers. Each stores its
sequence, file identity, last committed endpoint/frame, last transaction UUID
or no-commit state, resume coordinate and CRC-32C. Exact slot size and field
widths are local format choices. Updates alternate slots using FILES-17;
sequence exhaustion is a named limit and never wraps.

The resume coordinate identifies the first frame of the earliest transaction
still open, or the committed end if none is open. The active table supplies it
at commit. Header/slot work is bounded in metadata size. Every slot is checked
for checksum, identity, sequence and internal field consistency separately from
its referenced frames. Never combine fields from different slots.

A valid slot naming bytes beyond EOF or damaged frames is evidence of damage,
not an invalid hint to ignore in favour of an older slot. An invalid/missing
slot may conceal a newer acknowledged commit. An older valid slot alone cannot
justify removing a suffix. JRN-53 through JRN-55 require conservative refusal
when the surviving evidence cannot establish a safe cut.

### Recovery proof and open-cost gate

Two ordered syncs protect acknowledged commits; they do not by themselves
complete the recovery proof. Fault tests must establish safe slot selection
under partial writes, nonprefix crash survival and later corruption. A slot
may protect a commit whose call did not return. A damaged protected frame is
not an unfinished suffix merely because the second slot is older.

A full scan can establish readable transactions but cannot reconstruct every
lost acknowledgement boundary. If safety is uncertain, opening to write raises
`untrusted_commit_boundary` without changing bytes. Restoring an end record
requires validating its covered data, rewriting frames beyond the independently
protected end and syncing the data before writing and syncing the restored
record (JRN-55). Failed writeback can leave bytes readable in clean cache pages
without persisting them. Reissuing the frame writes gives the recovery barrier
fresh writes to sync.

JRN-50 and JRN-62 still require opening and initial durable-end reporting
independent of total journal length. Direct header/slot reads satisfy only the
metadata part. A recovery algorithm that scans the unvalidated suffix or an
old active transaction has work proportional to that span; the span is not
bounded merely by using two slots. The implementation must demonstrate how
its opening path, deferred reading and conservative refusal meet the required
bound without silently capping transaction size or adding a persistent index.
The implementation makes this boundary explicit: open reads bounded headers,
slots and anchors, while prepare() or the first begin() scans the potentially
long resume window before any new append. prepare() is not claimed constant-
time. Replay is deferred to reader iteration. Counting-file tests separate
opening byte requests from preparation/iteration work. No transaction-size
cap or persistent index is introduced. The whole-database directory inventory
has its separate cost and does not waive the bounded metadata opening rule.

## Tail classification and recovery

Ordinary replay stops at the first unexplained frame/chunk and never skips a
gap to emit later commits. Keep the last accountable frame boundary separately
from the last verified committed transaction. Within a protected durable prefix,
missing or bad bytes are damage.

Outside that prefix, a diagnostic pass applies JRN-46 in this order:

- A sound frame with the wrong next frame number is damage, including at EOF.
- Nonsound bytes with no later sound frame are a torn end, subject to the
  protected-boundary proof.
- Nonsound bytes with later sound frames are torn only when no later commit
  is borne out by its transaction chunks. A justified commit beyond the gap
  makes the gap damage. The diagnostic pass emits no skipped transaction.

A sound frame with an invalid chunk is damage under JRN-24, not a candidate
torn frame. Report named frame/chunk/header reason and byte/frame position.
The reader never mutates. Only a writer with held authority can cut a proven
torn suffix to the last good frame, sync that cut, then append. Damage or an
untrusted boundary leaves bytes unchanged. These rules take priority over
automatic recovery (JRN-6, JRN-7, JRN-42 through JRN-47).

## Requirement coverage and acceptance

| Requirements | Design and acceptance evidence to produce |
| --- | --- |
| JRN-1, JRN-2 | Opaque payload round trips; dependency audit excludes model/derived-state types. |
| JRN-3, JRN-4 | Same file-world fixtures on memory/disk; canonical big-endian headers, slots, frames and chunks. |
| JRN-5, JRN-8 | Catalogue header handoff and kind reader; root/child parent lists, valid root/database UUID equality, ancestry diagnostics, no payload scan or mutation. |
| JRN-6, JRN-7 | After commits, failures, rollback and reopen, every acknowledged transaction remains readable; no history deletion/compaction API. |
| JRN-10, JRN-11, JRN-16 | Staged whole-header creation; root/child first journal has no previous file; interrupted creation exposes no partial valid journal. |
| JRN-12, JRN-13, JRN-14 | Golden frames and mutation corpus: CRC, number, length, reserved bytes, padding, 64 MiB bound and overflow. |
| JRN-15, JRN-17, JRN-18, JRN-19 | Every header refusal before frames; independently corrupt common/kind checksums; arbitrary record-encoding version round trip; no cryptographic hash field. |
| JRN-20, JRN-21, JRN-24, JRN-25 | Whole records, ordinals/counts and sound-frame malformed chunks; zero records, empty commit body and empty record. |
| JRN-22, JRN-23, JRN-26 | Interleaved transactions on one writer, active-ID rejection and completed-ID reuse; latest observed outcome wins without historical deduplication. |
| JRN-30, JRN-39 | Default/configured flush threshold; fitting record larger than buffer; oversized record/body refuses before its bytes and preserves open transaction. |
| JRN-31, JRN-32 | Data sync precedes end-slot write and slot sync; success only afterward, including crash before caller observes success. |
| JRN-33, JRN-37 | Rollback/destruction with empty or streamed buffers; stopped writer emits nothing; disappearing abort leaves unfinished records. |
| JRN-34, JRN-35, JRN-38, JRN-80, JRN-81 | Every append/slot/sync failure stage; distinguish add failure, definite preflight refusal and unknown commit; only failed data sync permits commit-start cleanup. |
| JRN-36 | Caller-owned held proof; no lock acquisition/release in writer; same-process/process contention and writer lifetime checks. |
| JRN-40, JRN-41, JRN-42 | Records in addition order, transactions in commit order, no unfinished output and no skipped corruption. |
| JRN-43, JRN-44, JRN-46, JRN-47 | Clean/torn/damaged cases; bad bytes with later unfinished versus justified committed frames; wrong-number sound frame at EOF; safe durable truncation only. |
| JRN-45 | Whole-span and later-start outcomes, absent/unknown evidence and latest reused UUID. |
| JRN-50, JRN-51, JRN-52, JRN-53, JRN-54, JRN-55 | Count opening metadata and any scan work separately; earliest-active resume, alternating slots, corrupted/missing slot and damaged referenced data; ambiguous cuts refuse unchanged. |
| JRN-60, JRN-61, JRN-62 | Opaque saved-position round trip; no-frame length comparison; empty and committed durable-end reporting on open; interleaved resume and copy-local use. |
| JRN-70, JRN-71 | Every structured reason, terminal transaction and stopped-writer misuse; callers inspect enums rather than text. |
| JRN-90, JRN-91, JRN-92 | Injected fork identity refuses every writer/transaction call before I/O; child destruction changes neither visible nor durable bytes and releases no lock. |

Core supplies opaque payload fixtures; shared adds journal-before-publication,
per-handle outcome and crash/reopen integration. MemoryFile fault tests cover
partial writes, both syncs, cut/sync cleanup, nonprefix survival and later
corruption. Selected real-file, lock and process cases run on macOS, Linux and
Windows. Actual runs and evidence are in VALIDATION.md; this table alone is not evidence.

## Implementation sequence and completion

1. Implement typed common/kind-header handoff, frame/chunk/slot codecs and
   parser bounds; pass golden and mutation fixtures.
2. Implement active transaction buffering, whole-record emission, UUID reuse,
   reader assembly and structured outcomes on MemoryFile.
3. Implement caller-owned lock proof, fork checks, rollback/destruction and
   ordinary two-sync commit; exhaust failure points and verify stopped state.
4. Implement saved positions, end slots and conservative recovery. Prove
   acknowledged-prefix safety and the opening-work bound before claiming them.
5. Integrate the prior durable mark plus own transaction UUID handshake with
   engine/shared; exercise copied folders and read-only diagnostic paths.
6. Run real-platform conformance and syntax-aware checks, including inactive
   platform sources in the owning dependencies' checks.

Completion requires every nondeferred requirement's conformance cases, the
shared durable-before-visible handshake, and a demonstrated slot/open-cost
protocol. A happy-path benchmark or identifier coverage cannot close a safety
or complexity proof. Grouped durability barriers, journal splitting, history
indexes and more elaborate record streaming remain deferred proposals; none
is required to make the first-build interface coherent.
