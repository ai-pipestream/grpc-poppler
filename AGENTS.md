# Agent rules for grpc-poppler

One of three interchangeable PDF backend services (grpc-pdfium, grpc-qparse,
grpc-poppler) implementing `PdfBackendService`, package
`ai.protomolt.parse.pdf.v1`. gRParse is the client (single target or a comma
list for consensus mode via `GRPARSE_PDF_BACKEND`).

- **The contract lives in the parser-protos repo**
  (`git.rokkon.com/ai-pipestream/parser-protos`, GitHub mirror of the same
  name). This build downloads the proto files from it at the commit pinned
  in `CMakeLists.txt` (`PDF_PROTOS_COMMIT`, per-file sha256). gRParse
  `backends/` carries identical copies. To change the contract: land the
  same bytes in parser-protos and gRParse `backends/`, then advance the pin
  and hashes here. The contract is additive only; never renumber, retype,
  or remove anything.
- **This project is NOT part of the pipestream-ai platform.** Never put the
  contract in, or take dependencies from, `/work/main/pipestream-ai` or the
  `pipestream-protos` repo. (The contract briefly lived there as a
  `pdf-backend` module; reverted 2026-09-04. Do not repeat that.)
- GPL-3 as a combined work with poppler; this stays the one GPL container
  of the fleet, shipped only under the `differential` compose profile and
  excluded from default release artifacts. It exists as the
  extraction-quality reference and the differential leg; keep its tier 0
  behaviour matching gRParse's in-process poppler path to the pixel.
- **Geometry is in the contract's page space**: PDF user space before
  /Rotate, origin bottom-left, shifted so the CropBox's bottom-left corner
  is (0, 0); every `PageInfo` says so with `page_space =
  PAGE_SPACE_CROP_BOX`, while `media_box` and `crop_box` stay as stored. The
  widget rects subtract the CropBox origin in `src/poppler_forms.cpp`, and `rotation_degrees` is the real /Rotate. poppler-cpp's
  `text_list()` measures boxes in the rotated display frame from the
  CropBox's top-left corner; `TextFrame` (`src/poppler_service_impl.cpp`)
  maps them back. Anything new that carries geometry lands in the same
  space; `test/fixtures/frames.pdf` pins it for every /Rotate and for offset
  CropBoxes.
- **The arm64 gate** (`PopplerGate`, `src/poppler_service_impl.cpp`)
  serializes poppler calls on arm64. A handler holds it while poppler code
  runs and never across a network write: every stream write goes through
  `WriteUngated`, so a slow or stalled client cannot hold every other
  request behind it. Poppler objects are declared after the gate, so they
  are destroyed with it held. Page loops stop when the call is cancelled.
- **poppler's error callback is ours** (`src/poppler_errors.h`). poppler
  reports damage only through one process-wide callback;
  `EnsurePopplerErrorCapture` installs it for good and a handler's
  `PopplerErrorScope` collects what is said on its thread. Every piece of
  poppler work in `ParseTo` is followed by a `Take` that turns it into
  typed `ParseWarning`s for that page and family; new poppler work needs
  its own `Take`, or its messages land on the next family. `RenderTo`
  takes after each page and sends the warnings beside that page's raster
  (`RenderResponse.warnings`). Never install
  another callback (`poppler::set_debug_error_function`, a
  `GlobalParamsIniter` with a lambda): the core API readers call
  `EnsurePopplerErrorCapture` instead.
- **What poppler-cpp does not expose comes from the core API**, through a
  second core document over the same bytes: form fields
  (`src/poppler_forms.cpp`), embedded files (`src/poppler_attachments.cpp`),
  tagged / `/Trapped` / custom info keys / the encryption dictionary / the
  outline with its targets (`src/poppler_document_facts.cpp`), and a page
  rendered without its annotations (`src/poppler_render.cpp`, which must
  keep the splash set-up of poppler-cpp's `page_renderer::render_page`).
  Each reader reports "could not open" as a typed result and the handler
  turns it into a `ParseWarning` or a failed status; none returns an empty
  result for it.
- **The content-addressed handshake** (`PdfDocument.sha256`) is served from
  an in-process LRU byte cache (`src/document_cache.h`), resolved once for
  all three RPCs in `ResolveDocumentBytes` (`src/poppler_service_impl.cpp`).
  The cache also keeps, beside each entry's bytes, whether poppler rebuilt
  the cross-reference table to open them (`XrefRebuiltAtLoad`): poppler
  says that only through the core `PDFDoc`'s `xrefReconstructedCallback`,
  so a core open finds out once per cached document and `Parse` warns of
  it on the document.
  Cache misses and hash mismatches are typed `LoadStatus` verdicts
  (`BYTES_REQUIRED` on `Probe` capabilities / `Parse` header / `Render`
  head), never gRPC errors; empty `data` with no `sha256` is
  INVALID_ARGUMENT. Bounds: `GRPC_POPPLER_CACHE_MAX_DOCUMENTS` (default 8)
  and `GRPC_POPPLER_CACHE_MAX_BYTES` (default 2 GiB). SHA-256 is boringssl's
  `SHA256` (`src/sha256.cpp`), linked from the `crypto` target gRPC already
  builds; do not add another crypto dependency.
- **The page inventory is read once per document** (`src/document_pages.*`,
  `src/page_inventory.*`, `src/inventory_cache.h`). `PreparePages` lists the
  pages for the header and loads those a `Parse` reads. poppler rebuilds an
  open document's table, or reads older sections of it, on demand and mostly
  in silence, so what a page says can depend on what was read before. The
  rule that keeps one answer per request: its pages are read from a document
  of which only `ReadOverview` was read before (the page count, the outline
  and the attachments, for the capabilities), and in which either only they
  were loaded, or every page was (`KnownDocument::load_all`: the table is not settled, see `XrefFacts` in
  `src/poppler_load.h`, or poppler said something while loading). Never read
  them from a document that anything more was read from first, and never let
  the answer depend on whether the document is known;
  `test/page_inventory_test.cpp` compares the two for every fixture and for
  documents made to differ. The font table follows the page range.
- `ParseStream` (bidi) lives in `src/parse_stream_session.*`: the session
  assembles the chunked upload once and serves the open, `ParsePages` and
  `RenderPages` through the same `ParseTo`/`RenderTo` bodies as `Parse` and
  `Render` (the unary RPCs wrap their `ServerWriter` in a `MessageSink`), on
  the stream's bytes, up to three requests of one stream at once. Uploads are
  capped at 2 GiB; a verified upload goes into the document cache.
- **Default port is 50071** (`GRPC_POPPLER_PORT` overrides). The PDF backend
  fleet owns 50069 (grpc-pdfium), 50070 (grpc-qparse), 50071 (grpc-poppler);
  the 50051 to 50053 defaults these services started with collide with
  gRParse, grPOIc, and grpc-libreoffice.
- **GetServiceInfo is implemented** and carries the fleet's `UiInfo` block
  (title "Poppler", path `/ui/poppler`, description noting there is no web
  UI yet). `backend_name` and `engine_version` reuse the exact identity
  strings `Probe` reports (`src/poppler_service_impl.cpp`, `EngineVersion`);
  `build_version` is the `GRPC_POPPLER_BUILD_VERSION` compile define
  (configure with `-DGRPC_POPPLER_BUILD_VERSION=...`; the Dockerfile takes
  it as a build arg and the publish workflow passes the version tag, `dev`
  is the fallback).
- **The image**: multi-stage on a Debian trixie toolchain. The build
  stage builds poppler 26.08.0 from the sha256-pinned tarball (cpp
  frontend and splash only, gRParse's version and option set, never the
  distro's), compiles against it (`PKG_CONFIG_PATH=/opt/poppler/lib/pkgconfig`)
  and runs the full ctest suite as the gate. The runtime is the hardened
  `dhi.io/debian-base:trixie-debian13` base (glibc only, no package
  manager, no ldconfig, uid 65532) carrying the binary, the staged
  shared-library closure (`scripts/stage-runtime-libs.sh`, held to one
  libpoppler major) under `/usr/local/lib` on `LD_LIBRARY_PATH`, the
  Liberation/DejaVu fonts, fontconfig's configuration (Debian keeps the
  conf.d targets under `/usr/share/fontconfig`, so that tree travels
  too) and a prebuilt font cache. The build stage must stay on a glibc no
  newer than the runtime base's (2.41). `GRPC_POPPLER_RUNTIME_IMAGE`
  swaps the base. `scripts/smoke-test.sh IMAGE` is the boot gate (closure,
  boot to listening under the hardened flags, uid, license texts and the
  source label).
- **Publishing**: `.github/workflows/publish.yml` builds, smoke-tests, and
  only then pushes `docker.io/pipestreamai/grpc-poppler:latest` on every
  push to `main` and a `:<version>` tag via `workflow_dispatch`; auth is the
  `DOCKER_USER` / `DOCKER_TOKEN` org secrets. Each architecture (linux/amd64
  on GitHub-hosted runners, linux/arm64 natively on GitHub's hosted arm64
  runner) builds with provenance and SBOM attestations, pushes by digest
  only, and smoke-tests its own digest; `scripts/publish-manifests.sh`
  assembles the passing digests into the tags and verifies the index lists
  exactly both platforms with one attestation manifest per platform.
  `.github/workflows/ci.yml` builds the image (the Dockerfile's build stage
  runs the full ctest suite) and runs the same smoke test.

## Pull requests, reviews and merges

- A draft is work in progress. No CI builds it, because every build here compiles gRPC first.
- Every pull request shows its receipts: the tests its author wrote for it, and
  the run in which they passed. A reviewer's `PASS` means that the reviewer
  checked that those tests really exercise the function and its edge cases.
- A pull request with green checks, two real reviews and no open finding goes
  straight into main, and main is merged into `develop` afterwards. It gets the
  whole CI. It needs no new run when its last one is recent and main has hardly
  changed since.
- `develop`, which is based on main, is for changes that need testing together.
- A pull request that is ready is merged into one of the two. Whoever merges it
  closes its issues, with what proves them done. What is found on the way is
  fixed in the same pull request, not put into a follow-up issue.
- The long CI does not run on the way into `develop`. `scripts/ci-plan.sh` lists what runs
  when. Run the tests on your own machine before you call a pull request ready.
- The merged version on `develop` gets two to three review passes, by how
  complex it is, from different reviewers who did not write it. They are posted
  on the pull request from `develop` to main. It is merged with two `PASS`
  verdicts at its head, no unresolved `BLOCK`, and green checks. If main has
  something that `develop` lacks, it is merged into `develop` first. Afterwards
  `develop` is brought up to main.
- Dependency bumps keep the rule that gRParse's `AGENTS.md` gives for them.
- A pull request that breaks `develop` is reverted there, and the rest goes on
  without it.
- Nothing is pushed to main. An urgent fix is a pull request like any other.
- A reviewer may fix a draft, and says so in a comment on it before starting.
- A `BLOCK` means a problem in the code, and the reviewer names it: the file
  and the behaviour that is wrong. CI that has not finished, a reviewer
  standing aside or recusing, and a conflict are not a `BLOCK`.
- A new commit alone does not resolve a `BLOCK`. Its reviewer withdraws it
  with a later `PASS`, or a reviewer of the new head says in the `PASS` that
  the finding is fixed.
- No test is removed or weakened to make any of this pass.
- No script checks these rules in this repository yet. They come before any
  other line in it about pushing to `main` or merging it, here or on Forgejo.
