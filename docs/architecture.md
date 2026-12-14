# bsparser-cpp — Architecture

bsparser-cpp is a **header-only C++20 bitstream syntax parser** for six video
codecs: **HEVC (H.265), AVC (H.264), VVC (H.266), AV1, VP9 and VP8**. It parses
the container / NAL / OBU layer and the syntax fields — parameter sets, slice
and frame headers, SEI, OBU headers — and derives the presentation-order signal
natively for every codec. It does **not** decode pixels.

## Entry points

There are two public faces, both reachable from the umbrella header
`bsparser.h`:

- **`bsparser.hpp`** — the C++20 header-only API. One header aggregates the
  whole library; every implementation lives in headers and is compiled at the
  call site, so there is no library to link.
- **`capi/bs_capi.h`** — a plain C ABI (opaque handles, integer enums,
  `size_t`, C structs). It is built once into the `bs_capi` static/shared
  library and is meant for C consumers, pre-C++20 toolchains and FFI from
  other languages.

`bsparser.h` selects the right one automatically: C++20 compilers get the
templates unless `BS_USE_C_API` / `BS_FORCE_C_API` is defined; everything else
falls back to the C API. Both run the same parser code — the C API is a thin
bridge over the same core and exposes all six codecs.

## The unified API (`bsparser.hpp`)

The C++ front end is intentionally small:

```cpp
enum class Codec : std::uint8_t { Hevc, Avc, Vvc, Av1, Vp9, Vp8 };

std::unique_ptr<bs::State> state = bs::create_state(bs::Codec::Hevc);
```

- **`bs::Codec`** picks the codec path.
- **`bs::State`** is an opaque, move-only handle. It owns the codec's
  **parameter-set manager** (auto-stored as VPS/SPS/PPS NALs appear, so slice
  handlers can resolve their dependencies) and the codec's **POC tracker**.
  There is no global state — every `State` is independent, and several of
  mixed codecs can coexist. `state->clear()` drops the stored sets and resets
  the POC tracker before reusing the handle on a new stream.
- **`bs::parse(state, data, framing, handlers)`** frames and parses a whole
  buffer. It is overloaded on the handler type (below) and validates that the
  handler matches the `State`'s codec.

Framing is chosen with `bs::NalFramingMode`:
`AnnexB`, `LengthPrefixed`, `Obu` (AV1) and `Ivf` (VP8/VP9).

### Handler flavours

The parsed data reaches the caller in one of three ways:

1. **Raw NAL handlers** (`bs::BsNalHandlers` / `avc::NalHandlers`) — a
   function pointer per NAL type, receiving a zero-copy `NalUnit` view.
2. **Typed parsed handlers** — one struct per codec
   (`HevcParsedHandlers`, `AvcParsedHandlers`, `VvcParsedHandlers`,
   `Av1ParsedHandlers`, `Vp9ParsedHandlers`, `Vp8ParsedHandlers`) with
   callbacks that receive the fully-parsed structs (VPS/SPS/PPS, slice
   headers, SEI, sequence/frame headers). All slots are optional and
   NULL-safe.
3. **`bs::StructReport`** — a value-copied snapshot of every parameter set
   seen during the parse, for one-shot tooling or FFI instead of callbacks.

### Picture order

Every codec's headers carry a presentation-order signal, derived natively
from the spec algorithm:

| Codec | Signal | Field |
|---|---|---|
| HEVC | POC (H.265 §8.3.1) | `SliceSegmentHeader::derived_poc` |
| AVC | POC (H.264 §8.2.1) | `avc::SliceHeader::derived_poc` |
| VVC | POC (H.266 §8.3.1) | `vvc::SliceHeader::derived_poc` + `vvc::PictureHeader::derived_poc` |
| AV1 | `order_hint` (§5.9.2) | `av1::FrameHeader::order_hint`, plus `presentation_order` (decode index) |
| VP9 / VP8 | decode order | `FrameHeader::presentation_order` |

The POC state machines live in `parser/hevc_poc.hpp`, `avc_poc.hpp` and
`vvc_poc.hpp`. They are owned by `State` and updated automatically by the
dispatcher, so `derived_poc` stays correct across chunked `bs::parse()` calls
on the same `State`. `State` exposes the trackers directly (`state->hevc_poc()`,
`state->avc_poc()`, `state->vvc_poc()`) for callers that want to drive the
derivation themselves.

## Codec coverage

| Codec | Framing | Parsed |
|---|---|---|
| HEVC | Annex-B / length-prefixed | VPS/SPS/PPS (incl. RExt/ML/3D/SCC extensions), slice headers, SEI |
| AVC | Annex-B / length-prefixed | SPS/PPS, slice headers, SEI |
| VVC | Annex-B / length-prefixed | DCI/OPI/VPS/SPS/PPS, picture headers, slice headers (full H.266 §7.3) |
| AV1 | Annex-B OBU / low-overhead OBU | sequence headers, frame headers (full Annex A) |
| VP9 / VP8 | IVF / RawFrame | uncompressed frame headers (full VP8/VP9 §6-9) |

VVC and AV1 now parse full header syntax per their specifications — all
parameter sets, picture/slice headers, and frame headers are fully modelled
with spec-native POC/order-hint derivation.

## How parsing is organised

The library is a strict stack of layers, each with one job, and every layer is
**zero-copy** — all spans point into the caller's buffer:

```
byte stream → framing → unit header → EBSP→RBSP → syntax fields
```

- **Framing** (`parser/nal_framer.hpp`, `obu_framer.hpp`, `ivf_framer.hpp`):
  splits the raw bytes into NAL units / OBUs / frames. Annex-B start codes,
  length-prefixed NALs, AV1 OBUs (Annex-B and low-overhead), IVF frames, and
  single raw VP8/VP9 frames (`RawFrame`).  Codec-agnostic and shared.
- **Unit layer** (`parser/*_nal_unit_parser.hpp`): unpacks the codec's NAL /
  OBU header (2-byte HEVC/VVC, 1-byte AVC, 1-byte OBU).
- **Bit readers** (`bitstream/`):
  - `rbsp_bitstream_reader.hpp` — map-based RBSP reader (skips `00 00 03`
    emulation bytes via a precomputed map; O(1) random access). Used for
    parameter sets and SEI, which scan backwards or repeatedly.
  - `rbsp_reader.hpp` — zero-allocation sequential reader, used for slice and
    picture headers, which only read forward. This is the performance path.
  - `plain_bit_reader.hpp` — MSB-first reader without emulation-prevention,
    for VP8/VP9.
  - `boolean_decoder.hpp` — AV1's boolean arithmetic decoder.
- **Syntax parsers** (`parser/*.hpp`): one per syntax structure
  (VPS/SPS/PPS/slice/SEI, PH, OBU headers), producing **immutable models**
  (`syntax/*.hpp`) with no internal pointers back into the buffer.

The per-codec dispatch (`parser/hevc_nal_parser.hpp`, `avc_nal_parser.hpp`,
plus the OBU/IVF paths) routes each unit by its type to the right parser and
then to the corresponding handler. Slice headers are parsed in **two passes**:
first the `pps_id` is read from the front of the header, the SPS/PPS chain is
resolved through the `State`, then the full header is parsed with the resolved
parameter sets. This is also where `derived_poc` is stamped, immediately after
the header parse.


## Optional H.264 motion vectors

`bs::avc::MotionVectorSink` installs an opt-in slice-data parser.  When both
`acquire` and `ready` are null the dispatcher stops at the slice header exactly
as before.  When installed, `parser/avc_motion_vector_parser.hpp` keeps a small
MV-DPB for reference pictures and writes a versioned `MotionVectorBufferHeader`
plus a dense 4x4 `MvCell` grid directly into the consumer buffer.  The
reference-picture lease is retained until DPB eviction, so the consumer pool is
free to recycle non-reference slots immediately.

The extractor covers H.264 CABAC and CAVLC, progressive frame pictures,
field pictures (`frame_mbs_only_flag = 0`, `field_pic_flag = 1`), MBAFF frame
pictures, P/B slices, spatial/temporal direct mode, field/frame reference
entries, reference-list indexing, and multi-slice picture accumulation.
Field pictures use a field-sized grid; MBAFF frame pictures use the frame grid,
mark field-coded cells with `MvField`, and normalise their vertical motion to
frame lines.  4:2:0, 4:2:2 and 4:4:4 residual syntax is traversed for CABAC and
CAVLC, including the 4:2:2 chroma-DC layout, the three luma-like 4:4:4 planes,
8x8 transform blocks and I_PCM sample skipping in both entropy modes.
CAVLC `nC` lookups in MBAFF pictures resolve the neighbouring transform block
in the plane's frame grid, so mixed field/frame pairs use the correct field
macroblock and block row.  CABAC
I_PCM additionally byte-aligns after `mb_type`, skips the raw samples and
re-initialises the arithmetic engine while keeping the context model, as
specified in 7.3.5 and 9.3.1.2.  Monochrome pictures are parsed with
ChromaArrayType 0 luma-only syntax.  With `separate_colour_plane_flag = 1`
the extractor owns one independent plane decoder (and MV-DPB) per
`colour_plane_id`; each plane is delivered in its own buffer tagged with
`colour_plane_id`/`plane_count`, and the planes of one access unit share the
same POC and frame_num.  Slice groups (FMO) are decoded with the 8.2.2 map
types 0-6 and NextMbAddress iteration, including CAVLC skip runs and CABAC
terminate bins across non-contiguous macroblock addresses.  Macroblock
availability follows both the slice and slice-group identity.  CABAC and CAVLC residual-heavy streams, including mixed
I_PCM/inter streams, including CAVLC B-pyramid with multiple active
references, are validated against FFmpeg reference grids.
The MV-DPB implements sliding-window marking and adaptive MMCO operations 1-6,
keeps long-term frames together with their `LongTermFrameIdx`, and applies
short-term and long-term list reordering for frame and field lists.  PAFF
field pairs share one frame entry; a frame picture that references a pair uses
an owned interleaved grid with field-normalised vertical motion.  Frame_num
gaps are synthesized per 8.2.5.2 (including field pairs), non-existing
references are flagged and omitted from B lists where POC is undefined.
Multi-slice pictures carry a per-slice `MotionSliceReference` table and a
version-3 `MotionSliceRun` map from macroblock address to slice-table index,
so each cell resolves the list/POC mapping of its own slice even when an FMO
slice group is non-contiguous.  A picture may also mix I/SI and P/B slices;
an I slice marks only macroblocks that no inter slice has coded yet, so a P
group decoded before a later I group keeps its motion.  IDR
`no_output_of_prior_pics_flag` is honoured by the default deferred-ready
queue; `defer_ready = false` opts into immediate legacy delivery.  Weighted
prediction does not affect MV syntax.

AVC motion-vector extraction is **experimental**: the opt-in sink API, the
versioned buffer layout and the generated fixtures may change in future
releases.  Treat extracted grids as best-effort and re-validate against your
own reference when upgrading the module.

The hot path is implemented for throughput as well as clarity.  CAVLC uses a
64-bit bit reservoir plus compile-time primary VLC tables (long codes fall
back to the source table); CABAC uses a 64-bit reservoir, a packed
range/state table and `countl_zero` renormalisation.  `detail::MbData` is a
160-byte hot-first struct (no write-only intra modes, 16-bit direct mask, and
saturating absolute-MVD context instead of a second signed MVD array).  Cell
fills for skip, partition, direct and intra paths use
`parser/avc_cell_simd.hpp`: SSE2 is the x86 baseline, AVX2 is selected once at
runtime, NEON is used on ARM, and every kernel has a scalar reference.
Deferred delivery is zero-copy: each picture is written once into the leased
consumer buffer and the queued entry keeps that lease until the IDR decision.
The resulting single-thread throughput is at or above a full FFmpeg decode on
the same machine while extracting only motion, as documented in the README.

`utils/ObjectPool.h` is the parser-local bounded object pool (no global
eviction thread, non-throwing `tryAcquire`); `utils/MotionBufferPool.h` is the
zero-copy consumer-buffer pool built on top of it.

## Container demuxing (`demux/`)

A separate layer lets callers feed **muxed files and elementary streams**
directly instead of pre-extracting an elementary stream.  Demuxing is
**local-file only**: `FileSource` maps a complete file (path or fd) or wraps a
caller span, and `DemuxerImpl::build()` indexes the whole input up front.
`demux::sniff()` detects the container from its signatures, then a single
switch in `demux/streaming.hpp` dispatches to the per-format `build_*`
indexer.  The parsers are header-only and zero-copy: they read fields straight
out of the mapped buffer, and a `SampleEntry` stores only offset, size and
timing, so a `SampleView` resolves to a span into the source without an
elementary-stream copy.  The streaming API below exposes all indexed tracks;
the CLI uses it and collects the selected track's samples into a contiguous
buffer for its report builder.

- MP4/ISO-BMFF (`mp4_demuxer.hpp`) — walks `moov/trak/mdia/stbl` and rebuilds
  a self-contained elementary stream (parameter sets prepended from `avcC` /
  `hvcC` / `vvcC`).  Fragmented (`moof`) files and files whose `moov` atom is
  at the end are supported; M4A is MP4 with AAC audio.
- MPEG-TS (`ts_demuxer.hpp`) — PAT/PMT to the elementary streams, PES
  stripped.
- FLV (`flv_demuxer.hpp`), AVI (`avi_demuxer.hpp`), MKV/WebM
  (`mkv_demuxer.hpp`) — extract samples as Annex-B / length-prefixed / OBU /
  raw-frame spans.  MKV lacing (Xiph, fixed and EBML) is decoded into
  individual frames.
- Ogg and MPEG-PS are indexed directly in `demux/index.hpp` (Ogg pages/packets
  to codec spans; PS PES payload spans).
- IVF frame headers are indexed directly as VP8/VP9 raw frame spans.
- WAV (`build_wav` in `demux/index.hpp`) walks the RIFF chunks, derives the
  PCM codec from `fmt ` (including `WAVE_FORMAT_EXTENSIBLE`) and emits one
  sample per block-aligned frame. Very long PCM files (over one million
  frames) are coalesced into equal-duration runs of whole frames so the
  in-memory index stays bounded without changing the indexed byte span or
  timing.
- MP3 (`mp3_demuxer.hpp`) parses ID3v2/ID3v1 and APEv2 tags and indexes every
  MPEG audio frame (per-frame duration), resynchronising over small gaps.
- JPEG (`jpeg_demuxer.hpp`) reads the marker stream for SOF dimensions and
  JFIF/Exif/XMP/ICC metadata, and exposes the whole file as one image sample.
- PNG (`png_demuxer.hpp`) validates IHDR and parses tEXt/iTXt/eXIf/tIME/pHYs/
  iCCP/colour chunks; an APNG is exposed as its default image, again one
  sample.
- GIF (`gif_demuxer.hpp`) handles GIF87a/GIF89a, including animated files: one
  sample per frame with delay, disposal, blend, transparency and local palette,
  plus the Netscape loop count.  GIF timing is in centiseconds
  (`timescale = 100`).

Audio and subtitle tracks are identified alongside video: `TrackView` carries
`is_audio` / `is_subtitle`, the audio codec (sample rate, channels, bits per
sample, codec config) or the subtitle codec name, and their samples are
indexed like any other track.

### Streaming / zero-copy API

`bs::demux::Demuxer::init(path | fd | span)` detects the container and returns
an initialized `Demuxer`.  `tracks()` exposes `TrackView` metadata and each
`Track` handle supports `hasNext()` / `next(SampleView&)` to pull one sample /
access unit at a time.  Samples are spans into the demuxer's mmap-backed file
buffer (`SampleView::mmap_backed == true`), so no elementary-stream copy is
made.  `seek(sample_index)` and `seek_time(pts)` are index-backed.  A buffered
fallback is used when mmap is unavailable and is reported through the same
flag.

For raw VP8/VP9 frames that are already extracted from their container, the
new `NalFramingMode::RawFrame` framing mode parses one frame per sample without
an IVF wrapper copy.

### Image tracks

Image tracks set `TrackView::is_image` and carry an `ImageInfo` on the track
(canvas size, bit depth, colour type/components, interlacing, animation and
loop metadata, global palette).  Every sample carries an `ImageFrameInfo`
(frame rectangle, delay numerator/denominator, disposal, blend, transparent
index, local palette, APNG default-image flag).  Palette spans point into the
demuxer's file-backed buffer, so their lifetime is tied to the demuxer rather
than to the `SampleView`.  Static images (JPEG, PNG, an APNG's default image)
are one whole-file sample; GIF is one sample per frame.

## Container muxing (`mux/`)

The write-side mirror of `demux/`, also header-only and in the `bs::mux`
namespace. Its public surface is four types: `Container` (`Mp4`, `Mkv`, `Ivf`,
`Wav`, plus `Unknown`, with `to_demux()` / `from_demux()` converters so output
can be fed straight back through `Demuxer::init()`), `TrackConfig` (write-side
mirror of `demux::TrackView`: codec, framing, dimensions, timescale, flags),
`Sample` (mirror of `demux::SampleView`: a borrowed span plus
pts/dts/duration/key and framing metadata) and `FileSink` (streaming write-side
mirror of `demux::FileSource`, with path / fd destinations).

Muxing is streaming-only: every output goes to a path or fd and samples are
written as they are added, so there is no whole-file in-memory path.

The implementation follows the demuxer's handle pattern: `detail::MuxerImpl`
owns the sink, track configs and per-track sample records; a lightweight,
copyable `Track` handle owns no payload and only references the impl by index;
and the `Muxer` facade offers static `create(container, path | fd)` /
`open(path | fd, ...)` factories mirroring `Demuxer::init()` / `open()`, plus
`add_track()` and `finalize()`. `add_sample()` writes the payload immediately,
so it need only stay alive for the duration of that call.

Each container has a streaming writer in `bs::mux::detail`:
`start_*` / `append_*` / `finish_*_stream`. The header is emitted once,
samples are appended as `add_sample()` is called, and `finalize()` patches the
file's size fields and appends trailing boxes. MP4 writes `ftyp`, a placeholder
`mdat` header, samples, then `moov` built from the recorded sample/chunk tables;
`stco`/`co64` offsets are patched in place for the fast-start layout. MKV uses
an EBML `Segment` with an 8-byte unknown-size vint and a patched Cluster size;
IVF patches the frame count into the `DKIF` header; WAV patches the RIFF/data
sizes.

### Metadata symmetry

Both layers expose the same codec-neutral `ContainerMetadata` /
`mux::Metadata` value type: `title`, `artist`, `comment`, `copyright`,
`creation_time` (Unix seconds) and a vector of custom key/value pairs.
File-level tags are written through `Muxer::set_metadata()` and per-track
tags through `TrackConfig::metadata`; the demuxer reads them back through
`Demuxer::metadata()` and `TrackView::metadata`. MP4 maps them to
`udta/meta/ilst` (with `keys`/`mdta` for custom pairs, `mdhd` language and
1904-epoch creation times in `mvhd`/`tkhd`/`mdhd`); MKV maps them to
`Info` (Title / DateUTC), segment-level `Tags`, and per-track `Language` /
`CodecName`. `tests/mux_metadata_test.cpp` verifies both directions. IVF
has no metadata fields in its format. Caller-supplied tag strings pass through
`mux::sanitize_metadata_string()` before being written, so embedded NULs and
malformed UTF-8 cannot produce invalid container tags.

MP4 output emits an `stss` sync-sample table whenever keyframes and
non-keyframes are mixed. Payloads above 4 GiB use 64-bit extended box headers
and `co64` chunk offsets; `tests/mux_robustness_test.cpp` covers those
thresholds. Framers additionally expose `*_nothrow` wrappers
(`split_nal_units_nothrow`, `split_annex_b_nothrow`,
`split_length_prefixed_nothrow`, `av1::split_obus_nothrow`) that return an
empty result instead of throwing on truncated input.

## C API (`capi/`)

`capi/bs_capi.cpp` bridges the C ABI to the same `bs::State` / `bs::parse`
core and compiles into `bs_capi` (static by default, shared with
`BS_CAPI_SHARED=ON`). It covers **all six codecs** (HEVC / AVC / VVC / AV1 /
VP9 / VP8). Usage mirrors the C++ API:

```c
BsState* st = bs_state_create(BS_CODEC_HEVC);

BsHevcHandlers h = {0};
h.sps   = on_sps;    /* const BsHevcSequenceParameterSet* */
h.slice = on_slice;  /* const BsHevcSliceSegmentHeader* (incl. derived_poc) */
bs_parse_hevc(st, data, size, BS_FRAMING_ANNEX_B, 4, &h);

/* or a flat report of per-NAL entries */
BsReport* r = bs_parse_report(NULL, data, size, BS_FRAMING_ANNEX_B, 4);
bs_report_destroy(r);
bs_state_destroy(st);
```

The same surface scales to the other codecs: `BsVvcHandlers` / `BsAv1Handlers` /
`BsVp9Handlers` / `BsVp8Handlers` with `bs_parse_vvc` / `bs_parse_av1` /
`bs_parse_vp9` / `bs_parse_vp8` (framing is Annex-B or length-prefixed for
VVC, OBU for AV1, IVF for VP9/VP8). `BsNalHandlers` gained a catch-all `nal`
callback that fires for every unit on every codec, in addition to the typed
VPS/SPS/PPS/SEI/slice slots; `BsFramingMode` carries the matching framing
(`BS_FRAMING_OBU` / `BS_FRAMING_IVF`). Passing a NULL state to
`bs_parse_report` auto-detects the codec (IVF fourcc, VP8/VP9 key-frame
markers, OBU header, or a leading-NAL parameter-set scan for Annex-B
HEVC/AVC/VVC); VCL-only / raw streams may need an explicit codec.

Structured data crosses the ABI as plain C structs — mirror types for the
parsed parameter sets and slice headers, generated by
`tools/gen_c_structs.py` — plus callback sets (`BsHevcHandlers` /
`BsAvcHandlers` / `BsVvcHandlers` / `BsAv1Handlers` / `BsVp9Handlers` /
`BsVp8Handlers`), a per-NAL `BsReport`, and a collected `BsStructReport`
snapshot (whose `BsStructKind` covers every codec's parameter-set kinds).
SEI messages are delivered one at a time via `BsSeiCallback` (payload type +
bytes), since SEI is heterogeneous and view-backed. Errors surface through
`bs_get_last_error()`; no exceptions or STL types cross the boundary.

## CLI (`cli/`)

`bs_cli` reads a stream (or a muxed file, using the demux layer) and exports a
structured report as **JSON** or a self-contained **HTML** viewer with
filtering. Muxed input is parsed chunk by chunk through the streaming
`Demuxer`, so progress is reported while the file is processed instead of
waiting for a full elementary-stream buffer to be built. Reports show the
per-unit syntax summary and, for each codec, the picture-order values
(`derived_poc` / `order_hint` / `presentation_order`).

## Tests

- Per-codec tests (`tests/{hevc,avc,vvc,av1,vp8,vp9}_test.cpp`) parse bundled
  sample streams from `tests/fuzz/corpus/`.
- `tests/poc_test.cpp` verifies picture-order derivation for all six codecs
  against spec-computed expectations.
- `tests/unified_test.cpp` exercises the `Codec`/`State`/`parse` API;
  `tests/capi_test.c` covers the C ABI; `tests/demux_test.cpp` covers all
  container paths through the streaming `Demuxer`, and
  `tests/demux_stream_test.cpp` adds zero-copy sample, parsing, and seeking
  checks. `tests/mux_test.cpp` covers mux→demux round trips,
  `tests/mux_stream_test.cpp` the mux API / sinks, and
  `tests/mux_metadata_test.cpp` metadata round trips.
- `tests/hevc_hdr_test.cpp` / `avc_hdr_test.cpp` and `tools/verify_c.c`
  compare parsed HDR/SPS/VUI/SEI fields against pre-generated expected-value
  reference files (`tests/fuzz/reference/*.txt`).
- `tests/real/` holds real-world samples with a manifest; `tools/validate_real.py`
  runs `bs_cli` over them, and `tools/compare_report.py` compares the reports
  against pre-generated JSON reference files (`tests/real/reference/`).
  References are created once with `tools/compare_report.py --generate`.
- `tests/fuzz/` provides a libFuzzer target and a standalone driver.

## Directory map

```
bsparser.h                umbrella header (selects C or C++20 API)
bsparser.hpp              unified C++20 API (bs::Codec / bs::State / bs::parse)
bitstream/                bit readers (map-based, zero-alloc, plain, boolean)
parser/                   framing, dispatch, syntax parsers, POC trackers,
                          parameter-set managers
syntax/                   immutable parsed models
demux/                    streaming Demuxer, zero-copy indexes, mmap FileSource,
                          container + elementary demuxers (MP4 / MKV / TS /
                          FLV / AVI / Ogg / PS / IVF / WAV / MP3 / JPEG /
                          PNG / GIF)
mux/                      container writers (MP4 / MKV / IVF / WAV), Muxer facade,
                          buffered FileSink, zero-copy Track / Sample views
capi/                     C public API (compiled into bs_capi)
cli/                      bs_cli: JSON / HTML report exporter
tools/                    generators, validators, bench, reference tooling
tests/                    unit, integration, fuzz tests + real samples
docs/architecture.md      this document
```

## Design notes

- **Zero-copy throughout** — no layer copies the input; parsed models are
  value types, NAL/OBU views point into the caller's buffer.
- **No global state** — parameter sets live per-`State`, so mixed-codec
  consumers can run side by side without ID collisions.
- **Performance path** — slice/picture headers use the allocation-free
  `RbspReader`; only parameter sets and SEI pay for the RBSP map.
- **Spec-native POC** — the presentation-order signal comes from the spec
  algorithms, not from external tools; the derivation is exercised by
  `poc_test.cpp` and by the reference-based validation.
- **Symmetric layers** — `mux/` mirrors `demux/` data views, handles,
  sinks/sources and naming so input/output code reads the same way.