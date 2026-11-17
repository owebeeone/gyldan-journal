# Journal probe review

17 November 2026. Inspected read-only over SSH on zt-macbook:
`/Volumes/projects/limbo/gyldan-wz/gyldan-journal/scratch/probe-src`.
No scratch directory was copied or modified.

The probe contains four implementation headers (chunk, format, reader, writer),
a 528-line test file and design/overview/README documents. Its README reports
macOS-only results; this review did not rerun or independently validate them.
Its referenced bytes/file/lock headers are not in this member's probe subset.

| Probe piece | Useful work | Current-contract difference |
| --- | --- | --- |
| chunk.h, 149 lines | Whole length-delimited records, transaction ordinals, commit count/body and abort encoding | Remove SHA-256 fields; use Base bytes/typed numbers and structured refusals. Bound lengths/counts before allocation. |
| format.h, 251 lines | Big-endian framing, CRC-32C domain, eight-byte alignment, frame marker and 64 MiB limit | Replace the old standalone 96-byte header with Catalog's envelope and a journal-only immutable header. Add two mutable end slots. The selected frame header is 32 bytes rather than the probe's 24. |
| reader.h, 189 lines | Commit-order assembly, interleaving, abort and unfinished handling, frame diagnostics | It reads the entire file, retains historical UUID outcomes, refuses all reused IDs and diagnoses any later good frame as damage. Current rules permit completed-ID reuse and distinguish later unfinished frames from a justified later commit. Add lazy iteration, saved positions and protected-prefix handling. |
| writer.h, 281 lines | Per-transaction buffering, streamed chunks, rollback/destructor behavior, stopped writer after I/O failure | Its single-sync commit lacks end-slot protection. It keeps a historical UUID map, offers writer outcome lookup, scans the entire journal on open, borrows a raw writer pointer and lacks fork guards. These conflict with current requirements. |
| test_journal.cpp | Round trips, empty values, interleaving, byte-by-byte cuts, append/sync failures and disk/lock scenarios | Adapt behavioral cases to public Files memory/native worlds. Replace obsolete expected bytes, hash tests and truncation rules; add both ordered syncs, slots, protected commits, nonprefix survival and opening-work counts. |

No old file/lock/POSIX layer is carried into journal. OS operations stay in Files;
no conditional OS compilation is added. No old format compatibility is implied.

## Implementation decisions to make explicit

JRN-50 requires bounded writer opening and reader setup. Long-tail inspection
and replay cannot be hidden inside opening, and a long interleaved transaction
must not become a hidden size limit. Header/slot/anchor validation belongs to
bounded open; tail preparation/iteration must expose and test its separate cost.
Untrusted or contradictory checkpoint evidence never authorizes truncation.

JRN-35 requires truncation and a cleanup sync after a failed data sync. Files
correctly poisons that open handle. Cleanup therefore needs a caller-supplied
fresh-file reopener through the public Folder API, with physical identity
revalidation before truncation. It must not clear Files' poison flag or reuse a
copy sharing the failed open state. Reopen/cleanup failure still reports the
original unknown commit outcome. No Files change is necessary for this binding.
