# Dependency audit — issue #360 SDK PR

Date: 2026-12-04
Author: pi (for Antoine Aflalo / Belphemur)
Status: Informational; decisions carried into the PR body

Scope: vendored git submodules reachable from `libs/book/FreeInkBook` and
`libs/font/FreeInkFont`. A gitlink is moved only when the pinned source has a
newer release **and** the FreeInk usage contract still builds and passes the
host suite. No dependency in this audit qualified.

| Dependency | Pinned | Newest checked | Decision | Contract evidence |
| --- | --- | --- | --- | --- |
| JPEGDEC | tag `1.8.5` (`0e879642`) | upstream tag `1.8.5` (`0e879642`) | Keep. No newer release. | `src/vendor/jpegdec_impl.cpp` and `src/render/ImageRenderer.cpp` compile against 1.8.5 in every host-suite configuration. |
| FreeType | tag `VER-2-15-0` (`37515cf5`) | upstream tag `VER-2-15-0` (annotated `631ee12c`, dereferences to `37515cf5`) | Keep. No newer release. | Pin is exactly the 2.15.0 release commit. Font host suites exercise the current text/GPOS paths. |
| miniz (Belphemur fork) | `master` `a6bf8fc` | fork `master` `a6bf8fc` (no newer commit); `feature/psram-alloc` is an ancestor | Keep. No newer fork commit. | `src/vendor/miniz_impl.c` and `miniz_cores_impl.c` compile `full_miniz.h`, the split `miniz.c`/`miniz_cores.c` layout and the ESP ROM/PSRAM renames from `MinizConfig.h`. `ZipCatalog` uses the fork's archive API through this wrapper. |
| miniz (upstream richgel999) | not pinned (fork is pinned) | release `3.1.2` (`77d0dce`) | Defer switching source. Newer upstream exists, but it is not a drop-in gitlink replacement. | Upstream ships `miniz.h` plus split `miniz_*.c/.h` files and no `full_miniz.h`/`miniz_cores.c`. Re-pointing the gitlink would break both vendor wrapper includes and remove the fork's ESP32 mask-ROM core binding / PSRAM allocation behavior. Porting that contract is a separate dependency migration, not a cache-robustness fix. |

Verification commands used: `git ls-remote --tags --refs` for JPEGDEC,
FreeType and upstream miniz; `git ls-remote --heads --tags` for the Belphemur
fork; `git submodule status`; and `sh libs/book/FreeInkBook/test/host/run.sh`
with the unchanged pinned submodules.
