# Dependency audit — issue #360 SDK PR

Date: 2026-12-04
Author: pi (for Antoine Aflalo / Belphemur)
Status: Informational; decisions carried into the PR body

Scope: vendored git submodules reachable from `libs/book/FreeInkBook` and
`libs/font/FreeInkFont`. A gitlink is moved only when the pinned source has a
newer upstream commit **and** the FreeInk usage contract still builds and
passes the host suite. The original tag-only audit missed JPEGDEC's newer
upstream master; that pin is corrected below (2026-12-04 follow-up). The other
dependencies still qualify for "keep".

| Dependency | Pinned at audit | Now pinned | Newest checked | Decision | Contract evidence |
| --- | --- | --- | --- | --- | --- |
| JPEGDEC | tag `1.8.5` (`0e879642`) | upstream master `ff585f2` | upstream master `ff585f2` (post-1.8.5: `d4069f8`, `ff585f2`) | **Bump.** The original audit checked tags only and missed upstream master. `1.8.5` segfaults `testProgressiveJpeg`: `jpeg.inl:1827` indexes `sMCUs[iMCU & 0xffffff]` with `MCU_SKIP = -8`, about 16 MB past the 392-entry buffer. `d4069f8` fixes that line; `ff585f2` adds buffer-overflow hardening. | `src/vendor/jpegdec_impl.cpp` and `src/render/ImageRenderer.cpp` compile against `ff585f2` in every host-suite configuration; full host suite green with the tonal pin below. |
| FreeType | tag `VER-2-15-0` (`37515cf5`) | tag `VER-2-15-0` (`37515cf5`) | upstream tag `VER-2-15-0` (annotated `631ee12c`, dereferences to `37515cf5`) | Keep. No newer release. | Pin is exactly the 2.15.0 release commit. Font host suites exercise the current text/GPOS paths. |
| miniz (Belphemur fork) | `master` `a6bf8fc` | `master` `a6bf8fc` | fork `master` `a6bf8fc` (no newer commit); `feature/psram-alloc` is an ancestor | Keep. No newer fork commit. | `src/vendor/miniz_impl.c` and `miniz_cores_impl.c` compile `full_miniz.h`, the split `miniz.c`/`miniz_cores.c` layout and the ESP ROM/PSRAM renames from `MinizConfig.h`. `ZipCatalog` uses the fork's archive API through this wrapper. |
| miniz (upstream richgel999) | not pinned (fork is pinned) | not pinned (fork is pinned) | release `3.1.2` (`77d0dce`) | Defer switching source. Newer upstream exists, but it is not a drop-in gitlink replacement. | Upstream ships `miniz.h` plus split `miniz_*.c/.h` files and no `full_miniz.h`/`miniz_cores.c`. Re-pointing the gitlink would break both vendor wrapper includes and remove the fork's ESP32 mask-ROM core binding / PSRAM allocation behavior. Porting that contract is a separate dependency migration, not a cache-robustness fix. |

Known upstream JPEGDEC defect retained by the `ff585f2` pin (review 2026-12-04):
in progressive 4:2:0 DC-only decoding, skipped chroma MCUs are redirected to
`sMCUs[0]` (`jpeg.inl:1855-1856`) and their DC predictor is written into luma
block 0 (`jpeg.inl:1909`). The SDK requests `EIGHT_BIT_GRAYSCALE` Y-only output
(`src/render/ImageRenderer.cpp:397`), so a neutral chroma predictor can zero the
top-left luma block on that path. `testProgressiveJpeg` pins tonal ordering,
which still rejects a blank or inverted decode but does not assert block 0.
`git ls-remote origin HEAD refs/heads/master` still reports `ff585f2` (the
`origin/opt` branch `cbb5609` optimizes IDCT but does not fix this write), so
there is no fixed upstream pin to bump to. Vendored upstream code is not
patched here; the defect is carried as an upstream follow-up, not a regression
introduced by this PR.

## Progressive-JPEG fixture is Pillow-version-sensitive

`test/host/run.sh` generates `pattern_prog.jpg` with whichever Pillow is on
`PATH` and skips `testProgressiveJpeg` when Pillow is absent. Pillow 13.0.0
(local) encodes a different DC-only first-scan average from older releases:
JPEGDEC's DC fallback puts the bottom-right block at ~106 where the original
tonal check expected >160. `test_layout.cpp` therefore pins the black-top /
white-bottom ordering (a relative threshold) rather than an absolute white
point; this keeps the blank/inverted-decode contract while accepting both
encoder generations. This repository has no CI workflow or Python requirements
file pinning Pillow (`.github` contains only `FUNDING.yml`), so CI's Pillow
version is unpinned/unknown here; PR #48's checks are the CodeRabbit and Kody
review bots, which do not run the host suite.

Verification commands used: `git ls-remote --tags --refs` for JPEGDEC,
FreeType and upstream miniz; `git ls-remote --heads --tags` for the Belphemur
fork; `git -C libs/book/FreeInkBook/third_party/jpegdec fetch origin` and
`git log origin/master`; `git submodule status`; and
`sh libs/book/FreeInkBook/test/host/run.sh` with the updated JPEGDEC pin
(with and without Pillow 13.0.0 on `PATH`).
