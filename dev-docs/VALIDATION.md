# Journal validation

## Current Shared-handoff provider evidence

Audit updated 18 November 2026. The archived standalone Journal suite passed
**68 tests in Debug and 68 in Release on all eleven normal profiles**:
Windows 10 and 11 on NTFS/ReFS, WSL GCC 14.3.0 and Clang 18.1.8 on ext4,
native ARM64 macOS, x86-64 macOS through Rosetta, and native ARM64 Raspberry Pi
GCC 14.2.0 with ext4, XFS and Btrfs fixtures. The audit accepted **22 fresh
JUnit files and 1,496 tests**, with zero failures, errors or skips. Rosetta
executes on Apple Silicon, not separate native Intel hardware; the current Mac
profiles do not assert a filesystem type.

Pi primary builds ran once per configuration on XFS. The same verified primary
artifacts then executed the **complete unfiltered Debug and Release CTest suite
on actual ext4 and Btrfs fixtures**; these are runtime filesystem qualifications,
not separate primary compilations. Source rules and both consumer tests run in
every phase, including their normal nested configure/build/test checks. The
proofs bind source, compiler, flags, primary binaries, installed-file origins
and before/after hashes, with separate fresh XML for every execution.

Pi work ran serially with one compiler/test job, Debug `-g1` symbols and
assertions retained, no `-pipe`, and compiler intermediates/build caches on
XFS. Runtime `TMPDIR` and the expected-filesystem variable select the real
ext4/XFS/Btrfs mount; no other effective compiler/runtime environment changes
are admitted. Process-only descriptor limits are recorded (actual soft 4096,
hard 524288); no global limit was changed. The pinned private toolchain SHA is
`2cdcbd014362a63ddc4a1cf04d7d0a88f8c63e1cb69857cf2e52423bf7889958`.

These results qualify the immutable 18-repository, 697-file source capsule
`bfdf2b78bf05ebbffd1ba30e2c9b8b59fcc452be6136c0425558627db8f5366a`, capture
`20261117-192820-i3ens2ni`. Non-Pi evidence is under
`~/.gci/runs/providers-non-pi-akd661_k/gyldan-journal/`; Pi evidence is under
`~/.gci/runs/providers-pi-reuse-20261117-233713-_m_b9jvb/gyldan-journal/`.
The independent aggregate audit is
`gyldan-shared/build/private.gci/audits/providers-BFDF-final-01/qualification.json`:
**88 XML files, 5,918 tests, zero failures, errors or skips** across the four
providers. All 615 entries in the 17 non-Shared members are byte/mode-identical
to Shared D and the one-test-only derived Shared E capsule. The exact hashes,
projection and matrix are in
[Shared validation](../../gyldan-shared/dev-docs/Validation.md#standalone-provider-gci).

Later workspace logging/dependency edits are **not qualified by these archived
results**. Earlier Pi or sanitizer results below retain their checkpoint scope;
no current provider sanitizer result is claimed here. Windows durable recursive
directory creation remains an explicit Files capability limit; tests using
precreated directories do not remove it. Controlled faults/process exits do
not establish device power-cut survival. No GitHub Actions were run or checked.

## Earlier checkpoint evidence

17 November 2026. The implementation, selected API and MacBook probe review
are present. All 48 checks pass in the platform and sanitizer runs below.
This report distinguishes generic journal conformance from
shared-engine integration and actual device durability acceptance.

### Delivered surface

The project is header-only C++23 with the exported gyldan::journal target.
Its only production dependencies are Base, Files and Catalog. It contains no
OS calls, preprocessor conditionals, model structures, crypto hashes, historical
writer UUID index, journal deletion, rotation or compaction API.

Headers provide semantic types and errors, immutable kind header, frame/chunk
and end-slot codecs, opaque saved positions, lazy readers, buffered/interleaved
transaction handles, caller-owned lock/process proofs, conservative recovery
and the actual journal kind reader consumed by Catalog.

The Mac-only probe supplied useful format/assembly/buffering test ideas. Its
old common header, frame layout, hash-bearing commits, historical deduplication,
full-file open scan, one-sync commit and truncation policy were replaced to
satisfy the current requirements. No scratch tree was copied or required.

### Conformance evidence

| Area | Exercised behavior |
| --- | --- |
| Catalog handoff | Root database/unit UUID equality; root and child journal creation; child handle ancestry independent of previous file; immutable kind reader reports written without reading frames; exact common-header refusal details preserved. |
| Wire codecs | Independent 64-byte kind/frame golden vectors; big-endian fields and CRC-32C; whole records, empty entries, empty commits and commit bodies; malformed/truncated lengths and deterministic mutation corpus; no SHA-256 field. |
| Transaction assembly | Interleaving in commit order, record order, rollback and destruction, unfinished transactions, active-ID rejection, completed-ID reuse, reader outcomes and prior-completed transaction suppression across a kept resume point. |
| Commit protocol | Two ordered barriers; exact append/data-sync/slot-write/slot-sync call sequence; data durability established before any surviving slot; preflight oversize refusal leaves the transaction open and writes no bytes. |
| Failure handling | Append during add remains a known noncommit; every commit failure stage reports unknown and stops; fresh-handle failed-data-sync cleanup; cleanup failure retains original cause; replacement physical file is never truncated; unexpected provider exceptions after writing also report unknown with exact cause. |
| Protected history | Cuts at every byte of acknowledged bytes refuse unchanged; every byte of an unprotected multi-frame suffix is tested; every partial end-slot update preserves readable data or refuses without mutation; damaged/missing slots never authorize older-slot fallback. |
| Tail classification | Wrong frame number at EOF and sound malformed commit count are damage; nonprefix survival with later unfinished frames can be torn; a justified later commit makes the gap damage; ordinary replay never emits across the gap. |
| Real file worlds | The same typed tests run on public Files memory/native bindings, including creation, commits, replay, positions, tail preparation, ancestry, slot refusal, protected damage and shared-lock rejection. |
| Fork/lifetime | Every writer/transaction operation refuses an injected child identity; child destruction changes no bytes or parent writer health; transactions retain shared writer state while borrowing caller lock/process lifetimes. |
| Resource bounds | Payloads capped at 64 MiB; oversized record/body preflight; checked frame counter exhaustion; mutable slot/header truncation cannot masquerade as a clean empty journal. |
| Build/package | Warnings as errors, isolated public-header compilation, shared source rules, multi-TU executable, subdirectory and installed-package consumers. The actual memory consumer creates, commits and reads without linking native objects. |

Crash tests use Files' owned CrashState/CrashSelection API, including nonprefix
survival. The append-only durable_bytes inspector is deliberately not used on
journals with positional end-slot updates. Corruption/truncation fixtures are
separate from crash choices constrained by successful durability barriers.

### Opening-work proof boundary

Counting-file tests compare a short history with fifty times as many commits
and with a further 500-frame unprotected suffix. Writer open requests the same
808 bytes in these fixtures: bounded headers, slots and commit anchors, with
no mutation. The worst-case bound is headers of at most 64 KiB, fixed slot
metadata and at most four anchor frames, each bounded by the 64 MiB payload
limit. It is independent of total history and an old transaction's age.

Explicit prepare(), or the first begin(), performs the separate resume-window
scan when necessary. The test observes that scan's additional bytes rather
than hiding them inside opening. Preparation discards record bodies and old
outcome entries, retaining active statistics. No hidden transaction-size cap
or persistent index is introduced. Reader replay is deferred to iteration.
The no-frame beyond comparison requests only the 168-byte current root header.

Bounded opening is not a full historical integrity audit. Frame validation
occurs when that span is read. CRC-32C is a corruption checksum, not a promise
against malicious replacement of data and checksums together.

### Limits and downstream integration

The caller must keep the correct exclusive unit lock, process source and
reopener dependencies alive until all writer/transaction handles are gone.
Calls on one writer are serialized; borrowed proof is not a global writer
registry. Completed-ID reuse is supported; globally fresh attempt UUIDs remain
the caller's policy.

Shared must prepare/replay the selected journal before taking the prior durable
mark and deciding visible state. Actual engine/shared durable-before-visible
publication integration is not claimed: those consumers are separate members.
Journal's prior mark plus own-transaction identity API is available for that work.

The native tests establish functional behavior, not actual power-cut survival
on every device/controller. Files' documented Windows recursive-directory
creation and other native durability acceptance limits remain in that owner's
report. Test directories are prepared by the harness. Rotation, group commit,
fragmentation and history indexes remain deferred as specified.

### Final GCI results

| Environment | Compiler | Debug | Release |
| --- | --- | --- | --- |
| Raspberry Pi, default filesystem | GCC 14.2 | 48/48 | 48/48 |
| Raspberry Pi, XFS | GCC 14.2 | 48/48 | 48/48 |
| Raspberry Pi, Btrfs | GCC 14.2 | 48/48 | 48/48 |
| Windows 11 x64, NTFS | MSVC 19.44 | 48/48 | 48/48 |
| Windows 11 x64, ReFS | MSVC 19.44 | 48/48 | 48/48 |
| Windows 10 x64, NTFS | MSVC 19.33 | 48/48 | 48/48 |
| Windows 10 x64, ReFS | MSVC 19.33 | 48/48 | 48/48 |
| macOS ARM64 | Apple Clang 21 | 48/48 | 48/48 |
| macOS x86_64, Rosetta | Apple Clang 21 | 48/48 | 48/48 |
| WSL x86_64 | GCC 14.3 | 48/48 | 48/48 |
| WSL x86_64 | Clang 18.1 | 48/48 | 48/48 |

WSL Clang 18.1 additionally passes 48/48 with AddressSanitizer and
UndefinedBehaviorSanitizer, without sanitizer diagnostics.

Private GCI evidence under ~/.gci/runs/:

- Matrix: 20261117-120804-j12imh38, snapshot
  25ed69303759d9dcb53b1ed8928d578bbdbb846340d2be18596c05e3badb44d5.
- Sanitizers: 20261117-121352-kl8j76t9, snapshot
  5c08f6d691177c236a05023fa13cc2f5639994137051617499c9f20e50351a27.

All 111 source/test/build inputs in the two snapshots have identical SHA-256
digests; the 14 journal inputs also match the current working tree. Snapshot
differences are documentation. No GitHub Actions run was triggered or checked,
and no test was disabled or skipped.

### Shared historical-prefix extension, 17 November 2026

The explicit historical-prefix scan and optional discarded outcome index pass
the complete **50/50** checks on MSVC 19.44 Debug in
`build/shared-adapter-agent`. New Memory/native regression cases retain a valid
earlier committed prefix despite a later protected checkpoint beyond a truncated
tail, reject damage within the required prefix, and preserve full-scan damage
semantics. Prefix scans use the same captured start, EOF and frame validation;
they are evidence only for the committed prefix where the visitor stops. This
local extension result does not extend the separately recorded GCI matrix.

### Explicit checkpoint repair and staging resume

The subsequent owner-issued recovery interfaces pass the complete **60/60**
Journal checks on MSVC 19.44 Debug in `build/shared-adapter-agent`. Memory and
native fixtures cover clean full-input repair of torn slots, unchanged complete
frame bytes, logical refusal before effects, post-capture changes, and refusal
to truncate torn/malformed data or ignore a surviving slot's missing protected
bytes. Definite staging-failure tests perform an actual three-byte append before
throwing, retain the stopped writer, and open a fresh writer that preserves an
independent intervening commit. The old stopped writer never becomes healthy.
The same fixtures reject a byte-for-byte copied journal with a different
physical identity; commit-phase failures cannot issue a staging-recovery proof.

These local tests include source rules, isolated headers and source/install
consumers. They do not extend the earlier GCI platform matrix or replace its
separate durability qualifications.

### Certified-suffix repair and recovered native assemblies

The complete **68/68** checks pass on Windows 11 x64 NTFS, MSVC 19.44 Debug
and Release with warnings treated as errors in `build/shared-adapter-agent`.
Memory and native read-fence fixtures forbid
all old record-frame reads while qualifying and consuming a certified-suffix
repair proof. They cover one or both torn checkpoint slots, unchanged frame
bytes, changed headers/slots, seed boundary, suffix, EOF and physical identity,
and refusal of torn required data or a surviving slot's missing protected
claim. Full-input and full-scan damage checks still pass.

Fresh-writer tests recover unfinished native assemblies with native abort
frames, including an acknowledged checkpoint at EOF whose resume still points
to an unfinished transaction. They preserve an independent intervening commit
and prove that two later commits' saved positions equal full-reader positions.
The composed Shared native fault fixture additionally performs a complete
record chunk followed by a real partial write, retries twice in the same open
session, then reconstructs from journals alone and observes the latest value.
That composed test passes locally on MSVC Debug; it is separate from this
Journal suite and does not extend the earlier cross-platform matrix.
