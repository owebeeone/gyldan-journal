# gyldan-journal design

Status: 16 November 2026. Design proposal for the first build, grounded in
[REQUIREMENTS.md](REQUIREMENTS.md). Exact type and wire-format spelling is
proposed. The recovery/fast-open conflicts below are explicit acceptance gates,
not claims that incompatible requirements have been implemented together.

## Responsibility and scope

This repository owns an ordered, transactional byte log: framing, transaction
chunks, checksums, append outcomes, durable commit, recovery positions and tail
classification. A journal belongs to one independently written unit. It knows
neither the model carried by its records nor the segments derived from them.

Production dependencies are `gyldan-base`, `gyldan-files` and `gyldan-catalog`.
Core encodes logical records; shared decides which journals exist, obtains the
unit lock, applies records and publishes a database state. This library does
not include either component. Its tests use GoogleTest and `gyldan-testing`.

An implementation agent may implement this repository's headers, tests and
build integration against agreed provider contracts. Changes to another member,
requirements, external dependencies or workspace configuration require separate
scope. This document changes documentation only.

There is one file per journal in the first build. The immutable header retains
chain fields for later splitting, but no rotation, compaction, reclamation or
snapshot mechanism is introduced. General journal clients may interleave open
transactions even though the shared database normally has one open transaction
per unit. The library must test the general case.

## Collaborators and contract ownership

| Provider or consumer | Contract |
| --- | --- |
| Base | Named byte counts/offsets, UUID values, exact-width big-endian fields, incremental CRC-32C and SHA-256. No raw integer parameter standing for a position/count. |
| Files | Read/length/append/sync/truncate; proposed `MutableFile::write_at` for fixed end slots; a unit lock lease, partial-write failures and sync-poison semantics. |
| Catalog | Common identity/header codec, kind-header/body offset, unit owner in role metadata, staged creation, exact file lookup and the unit's lock filename. |
| Shared | Supplies unique transaction identities and already-encoded records, owns lock acquisition and model replay, stores an opaque journal position with each derived generation. |
| Engine through shared adapter | A prepared candidate mark can be installed in an unpublished descriptor before the durability callback; engine has no journal dependency. |

See [files design](../../gyldan-files/dev-docs/DESIGN.md),
[catalog design](../../gyldan-catalog/dev-docs/DESIGN.md) and the shared
[dependency contracts](../../dev-docs/DEPENDENCY_CONTRACTS.md). The catalog's
layout accessor determines where the journal header ends; this document does
not restate common-header bytes or checksums. End slots lie after the complete
header and are excluded from its immutable checksum.

The caller may transfer an acquired lock lease into the writer or lend a
nonforgeable scoped proof. The journal never reacquires the same lock that
shared already holds. The lease outlives every writer operation and prepared
commit. Separate transaction handles share one writer session and are serialized
inside it; interleaving is a sequence of operations, not concurrent writes to
one file descriptor.

## Internal modules

| Proposed header | Responsibility |
| --- | --- |
| `types.h` | Journal-owned semantic quantities, identities, positions, outcomes and errors. |
| `format.h` | Versioned journal header, frames, chunks and end-slot encoding; exact size checks. |
| `transaction_digest.h` | Domain-separated incremental record-chunk hashing. |
| `scanner.h` | Bounded frame parsing, transaction assembler and committed-transaction visitation. |
| `checkpoint.h` | Slot validation, checkpoint selection and fallback policy. |
| `writer.h` | Buffered transactions, prepare/commit state machine and writer health. |
| `recovery.h` | Tail classification and truncation plan; mutation requires writer lock. |
| `testing/conformance.h` | Reusable file-world fault and format fixtures. |

Collaborators are template parameters. There are no OS calls or platform
conditionals here. All control-flow bodies in implementation code are braced;
syntax-aware checks include every source, including files inactive in a local
build. Exact header boundaries are local choices, not a public API obligation.

## Persistent representation

### Journal header

Catalog creates a file of kind `journal` with the database identity, physical
file identity and opaque unit owner/role. Its journal kind header contains a
logical `StreamId`, format version, chain place, first frame number, optional
previous physical file UUID, end-slot layout and first-frame offset. A new
logical journal gets a new stream UUID from the caller. An independent folder
copy retains its logical stream and frame bytes while the catalog gives its
writable physical file a new `FileId`. Stream identity is not database-family
lineage and does not combine copies across folders.

The first-build chain place is the first one and the previous file is absent.
All future offsets are checked for overflow, alignment, containment and minimum
sizes before allocation or I/O. Persistent stream positions use offsets relative
to the first frame, so changing a copied file's header length cannot invalidate
an immutable generation's saved mark.

The journal header is immutable and checksummed by a journal-owned checksum
over its explicitly encoded bytes; the common header retains its own catalog
checksum. Unknown major format is refused. A recognized major's higher minor
may add explicitly length-delimited ignorable header fields. Unknown frame or
chunk semantics are not silently skipped.

### Frame format proposal

A frame begins on an eight-byte boundary. The proposed fixed header is
32 bytes: eight-byte marker, eight-byte payload length, eight-byte frame number,
four-byte CRC-32C, and four reserved zero bytes. The CRC is over the encoded
header with its checksum field zeroed, followed by exactly the payload. Zero
padding up to the next eight-byte boundary is checked separately. Numeric
fields are big-endian, independent of the host. These exact widths and marker
bytes are journal-owned versioned format choices, not copied into consumers.

Frame numbers advance by one without wrapping. Payload length is at most
64 MiB, including chunk metadata. A larger length is damage; it never drives
an unchecked allocation. Header truncation, payload truncation, checksum
mismatch, bad padding, unknown kind, frame-number discontinuity and overflow
are distinct diagnostic reasons with byte/frame positions.

### Chunks and records

Every chunk contains transaction UUID, chunk kind and that transaction's
chunk ordinal. Three kinds are supported: records, commit and abort. Records
chunks contain a sequence of length-delimited record fragments. Each fragment
names its record ordinal, total logical length and fragment offset, so a
logical record may span frames without treating the 64 MiB frame limit as a
new maximum record size. The writer normally flushes a smaller configurable
buffer; a buffer threshold is not a format limit.

Fragments must cover each record exactly once, in order, with no overlap,
hole, duplicate start or trailing fragment. A reader enforces total-size and
host-allocation limits before assembling the proposed vector-returning API.
A streaming visitor is an additive interface for large records; resource
failure is not journal damage.

For each transaction, SHA-256 consumes a domain/version prefix, transaction
UUID, and the exact canonical bytes of each records chunk in ordinal order.
The commit chunk carries the number of records chunks, their digest and the
opaque commit body. The commit chunk itself is excluded from that digest;
its own frame CRC protects its envelope. Commit-body size must fit the
remaining payload space and is checked before preparation mutates state.
Adding commit-body fragmentation later would be an explicit format change.

The chunk ordinal, fragment checks and hash catch omissions, duplicates and
reordering independently of global frame numbering. The reader delivers a
transaction only after validating all of its chunks and its commit. Records
are delivered in addition order; transactions are delivered in commit order.
An abort removes the transaction's assembly state. No commit means no model
change, even when its records were made durable by another transaction's sync.

## Runtime state and public behavior

The writer has `healthy` and `stopped` health. Each active transaction is
`buffering`, `prepared`, `committed`, `aborted` or `invalidated`. These are named
states, not sentinel integers. A writer maintains only its currently open
transactions and the bounded format/checkpoint state, not all historical UUIDs.

`begin(id)` rejects an ID already active in that writer. Global uniqueness is
the caller's obligation; the journal does not scan history to enforce it.
Reusing a completed ID makes `outcome_of(id)` ambiguous. A full verification
scan reports duplicate identities as malformed input rather than choosing one
outcome. This is a caller-contract diagnostic, not a history-sized writer map.

`add(record)` consumes/copies the input before returning. Caller buffers need
not outlive the call. It updates private fragment/digest state and flushes
complete record chunks when the buffer fills. It does not sync. A transaction
handle owns the writer session strongly enough to prevent dangling references,
but cannot outlive its lock lease. Every use checks its epoch and terminal state.

`rollback()` has no disk effect if no chunk was emitted. Otherwise it appends
an abort chunk; no new durability barrier is required merely to abandon an
uncommitted transaction. If that abort disappears in a crash, earlier records
remain unfinished and still have no effect. Destruction cannot throw; a
destructor that cannot safely append leaves an unfinished transaction and
stops the session if an I/O failure occurred. Explicit rollback reports errors.

The reader pins a physical end/captured checkpoint when opened. A concurrent
writer can extend the file, but one iteration does not chase a moving EOF.
A separate refresh/open observes later commits. Callback byte views expire
after the callback unless the visitor takes ownership; returned transaction
objects own their bytes. A visitor exception stops iteration without modifying
the file or claiming corruption.

`outcome_of(id)` distinguishes committed, aborted, unfinished and unknown. It
may scan history; JRN-50 is not a promise of constant-time arbitrary historical
UUID lookup. No cache with unbounded lifetime is added to ordinary open.

## Prepared commit and durability

The provider/consumer proposal adds `prepare` and `commit_prepared` to the
illustrative requirements interface. `commit` is their convenience composition.

1. Under the writer lease, `prepare` freezes remaining record chunks, the
   commit chunk, exact frame numbers and append offsets. It computes the
   candidate opaque position without requiring the data to be durable.
2. The prepared token prevents any other transaction operation on that writer
   from changing file length or frame numbering until it is consumed or
   cancelled. All codec validation and memory allocation needed to emit the
   final bytes is complete. Cancellation does not invent a committed outcome.
3. Shared can place the candidate mark in its fully built unpublished generation
   descriptor. Its adapter owns serialization of the opaque mark; the engine
   does not decode journal fields or include this library.
4. `commit_prepared` appends the frozen bytes in order and calls file sync once
   for the commit data. Success returns exactly the predicted position. A
   different endpoint is a contract error and no generation may be published.
5. Only after a successful durability result may shared publish its generation.
   The journal itself does not publish or map any derived state.

The token distinguishes candidate position from a proven durable position.
An unsynced prepared position must never be reused as evidence that the journal
committed. A no-op database transaction is omitted by the engine before this
protocol; the journal is still allowed to commit an explicitly empty transaction.

### Failed writes and syncs

An append or positional-write failure may have changed an unknown prefix of
the requested bytes. Stop the writer immediately, invalidate every outstanding
handle/token, and perform no further ordinary writes. Reopen under the same
unit lock is the only path back to a healthy writer. A read/codec fault before
I/O has different semantics and need not poison an otherwise healthy writer.

At the start of `commit_prepared`, record the physical file length before its
first appended finalization byte. This is **commit-start**, not the first
records chunk of that transaction. Earlier interleaved transactions may already
have durable commits; truncating to this transaction's first chunk could delete
them and is forbidden.

If the commit sync fails, report `CommitOutcomeUnknown`, stop all transaction
handles, and while still holding the lock attempt to truncate to commit-start
and sync the cleanup. Files permits this recovery sequence after sync poison.
Neither cleanup success nor a later successful sync converts the original
result into commit success. Preserve the primary error and cleanup outcome in
the exception. Cleanup failure leaves a stopped session for reopen. Earlier
record chunks remain unfinished; no model change is implied by their survival.

Metadata slots can contain stale/new bytes after cleanup; truncation does not
restore positional writes. Each reopen validates them against actual length,
identity and frames before using them. A full scan remains the fallback.

## Opaque positions and end slots

A persisted `JournalPosition` is owned and encoded here. The proposed contents
are logical stream identity and format generation, stream-relative byte offset
after the last durable commit, next frame number, last commit location and
transaction identity, resume information, and a canonical prefix digest. It
contains no physical `FileId`, folder identity, model or segment information.
The caller stores/copies the opaque value; it cannot manufacture one from a raw
offset or turn deserialization alone into permission to read another file.

The prefix digest is a journal-owned chain: its initial digest commits to the
stream identity, format and first-frame number; each next digest commits to a
domain tag, the previous digest, and the complete canonical frame bytes including
padding. The mark carries the digest through its commit frame. This is distinct
from a transaction's records-chunk digest: it also detects a different preceding
interleaved history. Preparation can calculate the candidate digest from the
already validated prefix and its frozen frames without circularly hashing a
field inside itself. A frame/offset/UUID match alone is insufficient.

`bind_saved_position` is a proposed explicit operation. It validates the current
local catalog database/role/owner, stream/format, relative bounds and alignment,
commit-frame identity, resume boundaries and complete prefix digest. If no
trusted previously validated prefix proof is available it scans and computes
the digest; this administrative/recovery check has no constant-time promise.
The result is a runtime bound position retaining folder/open incarnation,
physical file identity and writer epoch. Runtime positions, prepared tickets
and locks are never portable between opens or folders. Truncation, replacement
or reidentification invalidates their bindings.

### Positions across independent copies

Catalog's independent-copy plan supplies the physical UUID transformation to
the journal kind-owner callback. With the source quiescent or held through a
validated immutable copy view, the callback preserves the logical stream,
frame sequence, frame bytes and relative coordinates. It rewrites physical
identity in mutable end-slot metadata and any previous-file locator using the
catalog's mapping, then validates the new header/slots and copied stream before
the destination is exposed. First-build previous-file is absent; chain support
must never retain an untransformed mutable physical locator by accident.

Closed segment bytes containing saved marks are unchanged. Shared binds each
saved mark against the destination's locally selected journal; it never treats
the old mark as a physical filename. A common-prefix mark can bind in either
independent copy after validation. A mark into a divergent suffix is refused
even if stream identity, offset and frame number match, because the prefix
digest or commit identity differs. A runtime token from the source always
fails in the destination. Thus copying requires neither rewriting sealed
descriptors nor a permanent alias map of historical physical file UUIDs.

Two fixed-size end slots, separated into independent pages, are the selected
local direction for JRN-51. Each has a monotonically increasing sequence,
current physical file identity and logical stream identity, checked positions
for committed end and resume start, last commit location/identity and prefix
digest, and its own checksum. Update the older slot, never
both in one operation. Exhaustion is a named format limit, not sequence wrap.
The resume start is the first frame of the earliest transaction still open
at the checkpoint, not simply the end of the last commit. If none is open it
is the committed end. Aborted and completed transactions leave the active set.

Slot validity requires its own checksum, supported format, correct identity,
in-range aligned offsets, a matching commit-frame marker/identity, and a
plausible frame number. Two disagreeing slots are not combined field by field.
Choose the newer fully usable one; if neither is usable, scan from the first
frame. Finding a checksum-valid slot does not replace validating the records
delivered from the journal.

### Recovery proof and open-cost gate

The following distinction is necessary before finalizing the slot protocol:

- Writing a new commit and a slot naming it before their single sync allows
  the slot and commit frame to reach storage ahead of an earlier records frame
  during a crash. Their local checksums alone cannot prove the transaction's
  digest or completeness. A newer-looking slot is not a durable-prefix proof.
- A safe checkpoint can name only a prefix whose data sync has already
  succeeded. One one-sync design is to write that previous durable checkpoint
  before syncing the next commit. The slot then lags the most recent commit;
  recovery verifies the suffix, including the newest transaction, fully.
- Alternatively, data sync followed by slot write and slot sync gives an
  ordered durable witness for the new prefix, at the cost of a second barrier.
  That conflicts with the strict one-sync wording of JRN-31.

The first is not accepted as a correctness shortcut. The second is the
recommended single-sync design route, with the weaker precise fast-open
contract stated below; the third is a concrete alternative if requirements
demand a durable current checkpoint. Requirements are unchanged by this choice.

Fast metadata opening is bounded in header/slot bytes. Safe writer reopening
and validated replay cost is **O(checkpoint suffix plus active-transaction
span)**; fallback is O(file length). JRN-22 permits an open transaction's
first chunk to remain arbitrarily far behind recent commits, and JRN-52
requires resuming there. Thus literal bounded reopening independent of all
history cannot be met by two end slots alone. Persistent active-state indexes
could reduce this scan but require their own durable protocol and bounded
state assumptions; they are not silently added as a dependency or prerequisite.

The shared profile of one open transaction per unit simplifies the active set
but does not bound transaction size. Tests must count actual bytes and report
this distinction. A healthy already-open shared writer can compare the known
physical EOF/validated position with its generation mark without rereading
records; cold recovery has a different obligation.

## Scanner and tail classification

The scanner proceeds in frame order and never resynchronizes past an unexplained
frame to continue ordinary replay. It keeps active assemblies indexed by UUID,
validates fragments/counts/digests, and emits only complete commits. Active
assembly memory is proportional to outstanding data for the vector-returning
API; large-record streaming may reduce it but cannot erase the semantic state.

A validated durability checkpoint protects its preceding committed prefix:
invalid bytes there are damage, not truncatable tail. After it, an interrupted
header/frame/transaction can be a torn tail even when later retained bytes
look like good frames. The diagnostic pass may examine those bytes to classify
the failure; it must not emit later commits across the gap. Retain the last
fully accountable frame and the last fully verified committed transaction
separately. A clean EOF can contain unfinished transactions; they have no effect.

The writer truncates a proven torn suffix to the scanner's safe frame boundary
and syncs before accepting new appends. A read-only reader returns a recovery
description and never truncates. Reusing frame numbers occurs only beyond that
removed suffix. Damage is a named refusal carrying byte/frame position and
reason; no best-effort recovery skips it.

There is a fundamental ambiguity in the strongest wording: with arbitrary
bit corruption as well as out-of-order persistence, a damaged final acknowledged
transaction can have the same bytes as a torn unacknowledged transaction unless
there is a separately durable witness. The design must not silently discard a
possibly committed transaction to promise JRN-44 for every bit pattern. Ambiguous
cases are conservatively reported as damage/recovery ambiguity until the
checkpoint protocol and supported failure model resolve them. This is an open
acceptance gate for JRN-43/44/50/51, not a claimed universal classifier.

## Requirement coverage and acceptance

| Requirements | Design and acceptance evidence to produce |
| --- | --- |
| JRN-1, JRN-2 | Include/dependency audit and opaque-byte round trips; no model or segment types in headers or wire schema. |
| JRN-3, JRN-4 | Same typed tests on MemoryFile/DiskFile; independent golden-byte decoder and host-endian fixtures. Mutable slots require the explicit files capability addition. |
| JRN-5 | Catalog owner/role validation; reject wrong unit, database or physical file when opening. |
| JRN-10, JRN-11 | Common header handed off to catalog; journal header round trip, initial chain fields and invalid previous-file cases. |
| JRN-12, JRN-13, JRN-14 | Frame golden vectors and mutation corpus for every header field, payload boundary, 64 MiB limit, alignment, padding and wrap/overflow. |
| JRN-20, JRN-21 | Chunk-kind, ordinal, fragment and digest tests; missing/duplicate/reordered chunks never emit a commit. |
| JRN-22, JRN-23 | Many interleaved active transactions, late first transaction, no historical UUID-map growth; active duplicates refused and caller uniqueness documented. |
| JRN-30, JRN-31, JRN-32 | Buffer flush count, prepare endpoint agreement, exactly one data sync per successful commit, durable-image replay. Slot protocol gate remains explicit. |
| JRN-33 | Rollback before first flush writes nothing; rollback after flush writes abort; crash losing abort still emits no transaction. |
| JRN-34 | Fail each append/write_at byte; writer stops and no subsequent ordinary write occurs. |
| JRN-35 | Fail commit sync and each cleanup step; preserve unknown result, truncate at commit-start, retain earlier interleaved commits, never infer success from later sync. |
| JRN-36 | Same-process and cross-process second writer refused through files lock; borrowed lease prevents accidental recursive acquisition. |
| JRN-40, JRN-41, JRN-42 | Exact commit order/record order; unfinished records invisible; visitor never crosses the first unexplained frame. |
| JRN-43, JRN-44 | Crash-image enumeration including nonprefix retained ranges and valid-looking later frames; protected-prefix corruption refused. Ambiguous tail guarantees remain gated, not silently marked passed. |
| JRN-45 | Outcome for all four states, including abort lost at crash and full-history lookup cost. |
| JRN-50, JRN-51, JRN-52, JRN-53 | Slot damage/fallback equivalence, earliest-open resume correctness, byte-count instrumentation for metadata open vs validated suffix. Literal bounded-open and current durable-witness conflicts remain explicit. |
| JRN-60 | Position round trip, foreign stream/format rejection, prepare candidate versus durable mark, resume across interleaved chunks. Copy into a new physical FileId preserves closed descriptors; validated common-prefix marks bind, diverged marks and cross-open runtime tokens fail. |

The journal owns these tests. Shared adds end-to-end crash/reopen and
journal-before-publication tests; core supplies payload golden vectors without
making the journal understand them. Run selected real-file cases on macOS,
Linux and Windows in addition to memory fault enumeration. No runtime tests
have been executed for this documentation-only task.

## Implementation sequence and completion

1. Ratify files positional-write/poison/lock-lease semantics and catalog layout,
   unit role and lock naming. Agree the prepared-mark and saved-position binding
   adapters with shared, including the independent-copy callback and prefix
   digest validation before trusting a mark in a new physical file.
2. Implement typed format codecs and bounded parsers with golden/mutation tests.
3. Implement transaction fragment/digest assembly and interleaved read/write
   state machines on MemoryFile before adding checkpoint acceleration.
4. Implement prepare/commit, writer poison and truncation cleanup; enumerate
   failed appends/syncs and callback exceptions.
5. Exercise both checkpoint ordering options with nonprefix crash images.
   Resolve the stated JRN-31/44/50/51 guarantees with the requirement owner
   before advertising fast durable opening as complete.
6. Add selected-platform file/lock integration and shared recovery fixtures.
   Measure open bytes against growing *history* separately from growing
   *unvalidated suffix* and active span.

Completion means all ungated requirement tests pass, shared's prepared endpoint
matches journal durability outcomes, failure images never lose an acknowledged
commit silently, and the recovery/fast-open gate has an explicit agreed
contract plus passing tests. A document or a fast happy-path benchmark does
not close that gate.

## Design rationale and follow-up scope

Identity generation is separate from historical deduplication: ordinary open
must not require retaining every transaction UUID. Validated positions and
checkpoints identify a covered prefix, but two checksummed slots alone do not
prove that all referenced transaction chunks became durable. Their ordering
and the supported failure model need the explicit proof described above.

Power loss may retain later unsynced writes while losing earlier ones. A
valid-looking frame after a bad frame therefore cannot, by itself, distinguish
interior damage from an interrupted multi-frame commit. Tests must exercise
arbitrary retained ranges as well as truncated prefixes. Likewise, a later
successful sync cannot certify a failed sync; cleanup requires truncation while
the same writer lock remains held.

A derived generation retains its opaque covered journal position so refresh
can validate and replay the required suffix. Journal files remain readable
without segment metadata. Deterministic creation order belongs in logical
records owned by core/engine; framing must preserve that order without knowing
its model meaning. The [shared design rationale](../../dev-docs/DESIGN_RATIONALE.md)
connects these boundaries to deterministic database recovery.

Optional history indexing, a persistent active-transaction checkpoint index,
journal rotation and more advanced record streaming are separate proposals.
Only the explicit recovery proof and required provider capability handshakes
block the corresponding acceptance guarantees. None authorizes modifying
external dependencies or implementing unrelated infrastructure.
