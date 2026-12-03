# gyldan-journal

Header-only C++23 transactional byte log over gyldan-files and gyldan-catalog.
Include `<gyldan/journal/journal.h>` and link `gyldan::journal`.

Records and commit bodies are opaque bytes. The library supplies frame/chunk
codecs, interleaved buffered transactions, ordered two-barrier commits,
immutable headers, alternating end slots, saved positions, lazy readers,
conservative tail recovery, named outcomes and injected process/lock guards.
It has no OS calls, model dependency, crypto hash, rotation or compaction.

- [Selected API and wire layout](dev-docs/API.md).
- [Requirements](dev-docs/REQUIREMENTS.md), [design](dev-docs/DESIGN.md).
- [MacBook probe review](dev-docs/PROBE_REVIEW.md).
- [Validation and limits](dev-docs/VALIDATION.md).

Opening performs bounded metadata/anchor checks. `writer.prepare()` explicitly
inspects and recovers the potentially long resume window; the first `begin()`
also performs it when necessary. Prepare before using a recovered durable mark
to decide shared state. Iteration and recovery enforce the [pending transaction
and record limits](dev-docs/API.md#transactions-and-results). They are separate
from opening and do not require a persistent historical index.

The caller holds the unit's exclusive Files lock and supplies a process source
and a fresh-file reopener. They outlive the writer and all transaction handles.
Cleanup after a failed data sync reopens through Files and verifies physical
identity, preserving the provider's poisoned-handle rule. An unknown commit
preserves the exact primary exception and any cleanup error.

The compiled [consumer example](tests/consumer/main.cpp) demonstrates creation
through Catalog, an exclusively held lock, writer traits, commit and replay.
The memory consumer needs no native object library. Disk applications also
link `gyldan::files_native`; Files selects its OS implementation through CMake.

With sibling dependencies, or `GYLDAN_DEPENDENCY_ROOT` set to a source bundle:

```sh
cmake --preset debug
cmake --build --preset debug
ctest --preset debug
```

Release and sanitizer presets and installed-package/subdirectory consumer checks
are supplied. `find_package(gyldan-journal CONFIG REQUIRED)` exports the same
`gyldan::journal` target. Test support comes from gyldan-testing and GoogleTest.

From the workspace, run the private configured targets in parallel:

```sh
gyldan-gci --repo gyldan-journal \
  --dependency gyldan-base=gyldan-base \
  --dependency gyldan-files=gyldan-files \
  --dependency gyldan-catalog=gyldan-catalog \
  --dependency gyldan-testing=gyldan-testing \
  --platforms rpi,rpi-xfs,rpi-btrfs,win11-x64-ntfs,win10-x64-ntfs,win11-x64-refs,win10-x64-refs,macos-arm,macos-x86,wsl-gcc,wsl-clang \
  --parallel
```

Credentials and host/toolchain details remain outside the checkout. Scratch is
reference material only and is neither copied into the source bundle nor needed
for builds. This wire format intentionally supersedes the old Mac-only probe.
