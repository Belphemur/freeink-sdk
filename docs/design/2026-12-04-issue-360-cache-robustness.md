# ADR: FIBX cache open-time payload validation (issue #360)

Date: 2026-12-04
Author: pi (for Antoine Aflalo / Belphemur)
Status: Accepted
Issue: [Xerif-eReader#360](https://github.com/Belphemur/Xerif-eReader/issues/360)
Evidence: `/home/balor/.pi/supervisor/briefs/issue-360/final_report.md`

## Context

A reader could open a chapter cache successfully and then fail every page
read. The verified investigation on firmware `develop` `4986c3124` (SDK
gitlink `7e21be8`) established this chain:

1. The background writer publishes an FIBX file whose *shell* is valid:
   `FIBP` header, matching generation hash, `FIBX` footer,
   `indexOffset + pageCount * 8 == anchorOffset`, and
   `anchorOffset + anchorCount * 8 + footerSize == fileSize`.
2. `PageCacheReader::open()` (`libs/book/FreeInkBook/src/cache/PageCache.cpp`)
   checks that shell and loads the index/anchor arrays, but never checks the
   blob offsets that the index contains. It returns `BookStatus::Ok` with
   `pageCount == 8`.
3. `PageCacheReader::readPage()` checks `blobEnd > blobOffset` and
   `blobLen <= kMaxBlobSize` lazily, then decodes the blob record stream.
   With a valid shell and damaged payload (scratch reproduction:
   `/tmp/issue-360/cache_corruption_probe.cpp`), every read returns
   `BookStatus::Stale` deterministically.
4. The firmware's `TtfBookRuntime::readPage()` collapses every `BookStatus`
   to a `bool`, and the reader retries failures as "transient SD failure"
   with no backoff, invalidation, rebuild, or user-visible error. The log
   records 2,038 failed reads in roughly 16 seconds across two sessions.

The firmware retry/status work belongs to a **separate firmware PR**. This
ADR covers the SDK half: make `open()` refuse a file whose own index cannot
describe any valid blob, so the firmware's existing "Stale means rebuild"
path sees the failure at chapter entry instead of on every page turn.

Caches are rebuildable scratch: a `Stale` verdict costs one regeneration of
a chapter cache and loses no user data. The cost of a false `Stale` is a
one-time build pause; the cost of a false `Ok` is a stuck reader.

## Decision

### 1. Validate the index at open, using only bytes already in memory

After `readRegionPairs()` has loaded the index, validate every page slot in
`open()`:

- `offsets_[0] >= kHeaderSize` — no blob may overlap the header;
- `offsets_[i] < offsets_[i + 1]` for every adjacent pair — strictly
  increasing;
- every offset is below `indexOffset_` — blobs precede the index;
- `blobEnd = offsets_[i + 1]` (or `indexOffset_` for the last page) satisfies
  `blobEnd > offsets_[i]` and `blobEnd - offsets_[i] <= kMaxBlobSize`.

Any violation returns `BookStatus::Stale` from `open()`. This is O(pageCount)
comparisons over arrays already in the arena: **zero extra SD reads**, and
the reader's existing open read-count budget stays unchanged. The per-blob
rule lives in one non-template `blobSpanValid(begin, end)` helper used by
both the open-time index loop and `readPage()`'s O(1) guard, so the fast path
cannot drift from the open-time verdict.

The footer/index geometry checks and the torn-write magic checks remain as
they are. A partial (`FIBx`) file uses the same index rules; its watermark
page count is the checked count.

### 2. Keep `kFormatVersion` at 7 in this PR

This change reads no new bytes and writes no new bytes. The writer's output
is unchanged, and healthy v7 files pass the new checks. Bumping
`kFormatVersion` here would force a rebuild of every existing cache for no
informational gain; it would also mix a format migration into a validation
fix. Decision: **no version bump, no footer field, no trailer**.

### 3. Defer the payload checksum to a follow-up, with a version bump

The offset check is deliberately *structural*, not a checksum. A damaged
blob whose bytes still sit inside a plausible offset range can pass `open()`
and later fail `decodePageBlob()`. That residual exists today and is not
made worse by this change; the firmware-side status/logging and bounded
self-heal PR will classify and recover from it.

If soak data shows structural validation is insufficient, add a CRC32 (or
FNV-1a) over the blob region in a **new format version**, not an optional
trailer on v7:

- a trailer would need two reader paths (with and without digest), a
  writer-side size change, and careful handling of files whose footer
  arithmetic says one thing while the trailer says another — more branches
  in a path that runs on every chapter entry;
- a version bump is already the SDK's cache-invalidation mechanism: old v7
  caches fail the version check as `Stale` and are rebuilt once. Because
  caches are scratch, this is the cheaper and safer migration;
- CRC32 is the preferred digest if/when needed because it detects the
  burst-bit errors typical of SD writes and is available in small tableless
  form; FNV-1a is cheaper in code size but weaker against multi-byte
  corruption and is already used only for *identity hashing*, not integrity.

The cost of deferral is explicit: this PR converts "opens Ok, all reads
Stale" into "opens Stale" for *index-level* corruption, but does not yet
detect purely byte-level payload corruption at open.

### 4. DRY > SOLID > KISS ordering

- **DRY**: one `blobSpanValid(begin, end)` helper is called by the open-time
  index loop and by `readPage()`. The identical bounds rule is not
  duplicated; the loop is open-only so page reads stay O(1).
- **SOLID**: validation belongs to the reader: `open()` is responsible for
  deciding whether a file is usable; `readPage()` keeps its per-page guard
  for defensive use. The writer contract does not change.
- **KISS**: no digest, no new footer fields, no optional trailer, no
  configuration switch, no new public API, and no new allocation. The helper
  is a plain function in an anonymous namespace, so this change adds no
  template instantiations and no code to unrelated users of the SDK.

## Consequences

- A cache with corrupted offsets now fails at chapter open. The firmware
  maps `Stale` to its rebuild path, so the reader no longer enters a
  deterministic read-retry loop for this failure class.
- Healthy caches, partial caches, torn-footers, generation mismatches, and
  the open read-count budget keep their current verdicts.
- Existing v7 files whose payload is byte-corrupt but index-valid are not
  newly detected by this PR; that case needs the checksum follow-up and the
  firmware's status-aware self-heal.

## Verification

- New host regressions in `test/host/test_cache.cpp`: index-level corruption
  (non-monotonic, oversized, below-header, too-short (< `kBlobHeaderSize`),
  and past-index offsets, plus the scratch probe's eight-page scenario) all
  return `Stale` at `open()`; a healthy roundtrip still returns `Ok`; the
  torn-footer cases remain unchanged.
- Byte-level payload corruption with an intact index is deliberately *not*
  detected at open (decision §3): the regression pins `open() == Ok` followed
  by `readPage() == Stale` for every page, the case left to the checksum
  follow-up and the firmware's status-aware self-heal.
- Synthetic fixture: `test/fixtures/gen_lorem_issue360.py` builds a
  deterministic, licensed-EPUB-free book with the reported shape, assembled
  by `test/host/run.sh` so a real book open/build/read cycle can be added to
  the host suite. The reporter's licensed EPUB is never committed.
- Gates: full `test/host/run.sh`, plus the font and board checks named by
  `docs/testing.md` where the touched code requires them.
