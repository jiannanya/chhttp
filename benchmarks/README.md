# Performance benchmarks

Build in Release mode with `CHHTTP_BUILD_BENCHMARKS=ON`. Keep compiler,
dependencies, TLS/compression options, LTO setting and optimization flags equal
between the two builds. Run benchmarks without concurrent builds or tests.

```sh
cmake -S . -B build-bench -DCMAKE_BUILD_TYPE=Release \
  -DCHHTTP_BUILD_BENCHMARKS=ON -DCHHTTP_BUILD_EXAMPLES=OFF
cmake --build build-bench --parallel
build-bench/chhttp_benchmarks --help
build-bench/chhttp_benchmarks 3 encoding
python3 benchmarks/compare.py /path/to/baseline/chhttp_benchmarks \
  build-bench/chhttp_benchmarks --rounds 5 --scale 3 --output results.json
```

On Windows, use `python` and executable paths ending in `.exe`; for
multi-configuration generators, build with `--config Release` and use the
executables in `Release/`. Python is needed only for the comparison script.
Provide dependencies through existing CMake presets or `CMAKE_PREFIX_PATH`.

To compare against a revision predating a benchmark, copy the current
`benchmark.cpp` into that revision's `benchmarks/` directory before building it.
Both executables must exercise the same workloads. The runner warms each case,
alternates baseline/candidate execution order, retains every measurement and raw
output in JSON, and reports per-case medians. `--cases` limits the selection.
Failures and missing measurements stop the comparison.

| Selector | Workload |
|---|---|
| `parse` | HTTP request headers, including query decoding |
| `chunked` | Buffered 8-byte HTTP chunks with trailers |
| `encoding`, `base64-sizes` | Binary streaming Base64 encode and decode at 64 KiB and across small/medium block boundaries |
| `sse` | Formatting and parsing 256-byte SSE events |
| `sse-format` | Formatting only, with type, ID and retry metadata |
| `url-decode` | Escaped query decoding with percent escapes and plus signs |
| `multipart` | Automatic boundaries and 16-part small/large buffered forms |
| `form-read` | Buffered and incremental parsing of 16-part forms with 256-byte or 64 KiB payloads |
| `query-fields` | Ordered plain, mixed and escaped 16-field query strings |
| `url-resolve` | Origin-form, relative and absolute request targets |
| `event-matrix`, `event-batch` | SSE sizes, LF/CR/CRLF endings, fragmentation and batching |
| `websocket` | Buffered masked 256-byte binary WebSocket frames |
| `streaming` | 32-byte chunked response writes over loopback TCP |
| `keep-alive`, `1-conn`, `8-conn`, `64-conn` | TCP request round trips |
| `static`, `echo`, `routing` | Files, buffered bodies, route-table lookup |
| `memory-idle`, `memory-stream` | Live connection/stream memory (run separately) |

The buffered parser cases exclude socket waits. Network cases include both
client and server CPU in one process; wall time also includes kernel scheduling.
These are distinct measurements, and parser speedups do not imply equal
end-to-end HTTP speedups. The new workloads check decoded data, event counts,
trailers or frame contents as part of each timed run.

## Follow-up from `8040df0` (2026-12-01)

Baseline and candidate use the same benchmark source, Apple Clang 17, C++20
Release with TLS and compression enabled on macOS 26.1 arm64 (M4 Max).
The main comparison alternated execution order over six rounds at scale 2.
Throughput and user CPU per operation below are medians on a shared machine.

| Operation | Baseline ops/s | Candidate ops/s | Throughput | User CPU |
|---|---:|---:|---:|---:|
| Request head, nine fields | 1,233,196 | 1,312,515 | +6.4% | -6.1% |
| Streaming Base64 encode, 64 KiB | 47,970 | 102,630 | +113.9% | -54.1% |
| Public URL decode, escaped input | 223,500 | 249,652 | +11.7% | -10.5% |
| Query with 16 plain fields | 1,979,548 | 3,074,480 | +55.3% | -35.6% |
| Query with 16 mixed fields | 1,740,991 | 1,884,710 | +8.3% | -7.7% |
| Query with 16 escaped fields | 659,204 | 953,842 | +44.7% | -30.8% |
| Origin-form URL | 3,587,586 | 4,332,606 | +20.8% | -17.2% |
| Relative URL | 3,073,840 | 3,718,768 | +21.0% | -17.4% |
| Absolute URL | 11,988,483 | 16,882,515 | +40.8% | -28.7% |
| Build 16 × 64 KiB form | 28,458 | 28,698 | +0.8% | -0.9% |
| Build 16 × 256 B form | 628,111 | 761,556 | +21.2% | -17.6% |
| Parse 16 × 256 B form | 124,794 | 194,352 | +55.7% | -35.8% |
| Stream-parse 16 × 256 B form | 66,358 | 126,607 | +90.8% | -47.6% |
| Parse 16 × 64 KiB form | 15,458 | 16,265 | +5.2% | -5.3% |
| Stream-parse 16 × 64 KiB form | 10,283 | 11,118 | +8.1% | -7.7% |

Ordinary and escaped query fields now go directly into the result vector.
URL resolution borrows absolute inputs and copies ordinary paths directly.
The client retains its normalized base URL. The two multipart readers share
a quoted-parameter scanner, avoiding intermediate parameter lists and
duplicate header copies. The writer reuses its size calculation to copy
ordinary names verbatim. Base64 encoding maps complete groups using portable
arithmetic and uses the alphabet table for the tail.

When a plain TCP read on the owning event loop has only a socket timeout,
it waits directly on the transport. Cancellation, phase deadlines and TLS
keep the checked read path. The request and response stream writers reuse
the producer’s buffer when it has enough spare capacity for a complete
HTTP chunk. Larger writes still use at most 64 KiB per frame.

A warm allocation-counting run on 16 × 256 B forms recorded 184 → 101 C++ heap
allocations for buffered parsing and 381 → 170 for incremental parsing in
16 KiB feeds. Absolute URL parsing for the measured target dropped from one
allocation to zero. These are allocation counts for those inputs.

Release, ASan+UBSan and Release+LTO each passed 267 tests. Release with TLS
and compression disabled passed 250. A seeded, 20,000-case differential
run matched baseline results for URL resolution, ordered query fields,
multipart metadata and events, and chunked Base64 output. The size matrix
also exercises 3–4095 B encoding and decoding, including partial batches.
Across 0–2048 B plain, plus-encoded and percent-encoded inputs, returned
string capacities matched the baseline on the tested C++ standard library.

On loopback, throughput at 1, 8 and 64 connections changed by +0.9%, +1.6% and
+2.9%. The 32 B streaming writer changed by +2.7%, 1 MiB static responses by
-0.3%, 512 KiB echo by +0.3% and 193-route dispatch by +1.2%. A separate
keep-alive latency run alternated 32 batches after warmup. Each batch
contained 3,000 small responses for HTTP or HTTPS, or 1,000 compressed
64 KiB responses. Percentages are medians of per-batch differences.

| Transport | Baseline P99 (µs) | Candidate P99 (µs) | Paired P99 change |
|---|---:|---:|---:|
| HTTP | 43.00 | 42.85 | -0.1% |
| TLS | 47.35 | 47.60 | +0.9% |
| TLS-GZIP | 208.81 | 207.42 | -1.8% |

Across eight alternating runs per connection count, incremental live heap
per idle connection was 7.15 → 6.46 KiB at 64 connections and
6.88 → 6.19 KiB at 256. Corresponding incremental resident memory was
46.50 → 47.50 and 32.00 → 32.40 KiB per connection. With 16 simultaneous
4 MiB uploads, median total live heap was 3.56 → 3.58 MiB across four runs.

A separate 12-round memory sweep covered 64, 128, 256 and 512 idle
connections. Live heap fell by 0.69 KiB per connection at each load. Median
total process RSS at those loads was 5.25 → 5.28, 6.885 → 6.95,
10.43 → 10.42 and 17.265 → 17.29 MiB. The allocator savings are reproducible.
The resident footprint includes code pages and memory retained by the allocator.

For 32 B writes over plain TCP, a 12-round repeat at scale 20 measured
+2.5% throughput, −9.0% user CPU and −1.7% combined user and system CPU.
A 10-round TLS run measured −1.2% throughput, −1.5% user CPU and +0.4%
combined CPU. An eight-size TCP sweep from 1 B to 64 KiB ranged from −2.1%
to +6.9% throughput. The two negative sizes, 1 B and 23 B, were repeated
for 12 longer rounds. Throughput changed by +1.8% and +0.2%, user CPU by
+5.4% and +5.0%, and combined CPU by −2.4% and −0.3%. For buffered reads
of 8 B HTTP chunks, the short suite measured −3.9% throughput. Twelve rounds
at scale 16 measured −0.9% throughput and +2.4% user CPU.

Plain URL decoding was also checked independently after an intermediate
variant slowed 3–128 B inputs. Direct construction for plain URLs and reuse
of the first separator in query parsing brought eight-round single-field
throughput up by 26%, 27%, 29%, 11% and 118% for 3, 16, 32, 128 and
4,096 B values, respectively. The 16-field results above include both
mostly plain and fully escaped queries.

A direct raw-write alternative left plain 32 B stream throughput and user
CPU worse than the baseline in the long three-way comparison. Reusing the
producer's frame allocation was the more effective change. Further changes
to buffering, flushing or fairness would affect latency or memory behavior.
The low-single-digit differences and the results on this one host do not
establish a universal performance limit.

Bulk-decoder experiments and a different allocation scheme for pending reads were removed
after neutral or adverse measurements. A separate TLS flush experiment also
failed to improve latency consistently. The raw comparison, size matrix,
latency, memory and experiment logs are in `build-bench/perf-next/`.
To reproduce the main comparison, link both revisions with this benchmark
source and run the command below.

```sh
python3 benchmarks/compare.py /path/to/baseline/chhttp_benchmarks \
  build-bench/chhttp_benchmarks --rounds 6 --scale 2 --output results.json
```

## Iteration study (2026-12-01)

This comparison starts from the **working tree delivered at the end of the
November 30 second pass**, including its uncommitted URL/SSE-format/StreamWriter
changes. It is not a comparison against bare `c5a9bbc`. Original sources and the
starting patch are retained with the measurements. Both final executables use
the same expanded benchmark harness.

Retained changes:

- SSE line scanning uses portable eight-byte loads through `memcpy`, detecting
  CR/LF with unsigned word operations and locating the first match in byte order.
  A blank-line fast path and scalar tail serve tiny inputs without separate
  per-feed strategies. Loads stay within the input and scanning is linear,
  including CR-only batches. Parsing, limits, BOM handling and fragment ownership
  remain unchanged; no alignment or byte-order assumptions are added.
- Header-value validation uses an unsigned-byte reduction, allowing compiler
  vectorization without intrinsics. TAB, visible ASCII and obs-text acceptance
  is unchanged; all 256 byte values and vector/tail boundaries are tested.
- Percent-escape decoding uses a constant 256-byte hex lookup table with explicit
  invalid-byte rejection. It preserves both plus modes, binary output and errors.
- Buffered multipart construction counts its complete wire size with overflow
  checks, reserves once, and appends fields, escaped parameters and binary content
  directly. It avoids temporary payload copies and repeated buffer growth while
  preserving CR/LF removal in quoted parameters and filtering invalid headers.
- Masked WebSocket receive frames copy and unmask in the same traversal, before
  consuming the borrowed read buffer. Returned payloads still own their storage;
  outgoing masks retain in-place handling with the same byte-order-independent
  `memcpy` implementation. Existing tail/alignment, binary, fragmented-frame and
  socket round-trip tests exercise both paths.
- Automatic multipart boundaries use `to_chars` instead of stream formatting.
  The thread-local generator and two random draws are unchanged; hexadecimal
  output is locale independent.

No public interfaces, producer flush semantics, transport fairness, TLS or
compression settings are changed. All code remains standard C++ over the
existing portable libuv layer. No architecture-specific compiler flags are added.

### Paired results

macOS 26.1, M4 Max arm64 (16 logical CPUs), Apple Clang 17, Release
`-O3 -DNDEBUG`, TLS/compression on, LTO off. Six alternating rounds at scale 3,
with warmups. CPU means user CPU per operation, excluding system CPU. No task
builds, tests or sampling ran concurrently with timing. This remains a shared
host; small differences and network results require caution.

| Case | Baseline ops/s | Candidate ops/s | Throughput | User CPU |
|---|---:|---:|---:|---:|
| parse request head (9 fields) | 1200744 | 1254358 | +4.5% | -4.3% |
| HTTP parse 8-byte chunks | 43878886 | 43243986 | -1.4% | +0.0% |
| stream Base64 encode 64 KiB | 48912 | 48959 | +0.1% | -0.1% |
| Base64 decode 64 KiB | 33866 | 34384 | +1.5% | -1.6% |
| URL decode escaped query | 214912 | 259970 | +21.0% | -17.3% |
| SSE format 256-byte events | 9614154 | 9583884 | -0.3% | +0.5% |
| SSE parse 256-byte events | 8445555 | 15953368 | +88.9% | -46.8% |
| WebSocket parse masked 256-byte frames | 10795993 | 12083054 | +11.9% | -10.8% |
| stream 32-byte chunks over TCP | 647398 | 643340 | -0.6% | +4.7% |
| keep-alive requests (1 connection) | 28492 | 28935 | +1.6% | -0.4% |
| requests over 8 connections | 84688 | 84714 | +0.0% | -0.8% |
| requests over 64 connections | 103058 | 103658 | +0.6% | +0.1% |
| static file 1024 KiB | 3072 | 3070 | -0.0% | -0.9% |
| buffered echo 512 KiB | 5779 | 5816 | +0.6% | -0.8% |
| routing across 193 routes | 28200 | 28133 | -0.2% | +0.3% |
| multipart automatic boundary | 2139070 | 6725223 | +214.4% | -68.2% |
| multipart build 16 x 256 bytes | 246772 | 692846 | +180.8% | -64.4% |
| multipart build 16 x 65536 bytes | 12216 | 29078 | +138.0% | -56.6% |

The retained version improves request-head parsing by 4.5%, escaped URL decoding
by 21.0%, SSE parsing by 88.9%, WebSocket parsing by 11.9%, and multipart
construction by 138.0%–214.4%. Buffered echo is +0.6% with -0.8% user CPU.
Full-suite negative throughput results remain visible: chunk parsing -1.4%,
SSE formatting -0.3%, small streaming -0.6%, routing -0.2% and static files
-0.0% after rounding. Small-stream user CPU is +4.7%, while total user+system
CPU is essentially unchanged (-0.0%). A longer streaming repeat is recorded
separately below. Network gains vary between paired runs and are not attributed
solely to these local changes.

The final streaming repeat uses the exact same executables for 12 alternating
rounds at scale 20 (`final-stream-long.json`). Throughput is +0.6%, user CPU
+0.4%, and total user+system CPU -0.6%. The short-run +4.7% user-CPU
increase did not reproduce at that magnitude. These results support near-parity
for small streaming, not an additional CPU-saving claim.

The earlier pre-fix WebSocket result (-8.1%) and streaming repeat are retained in
`final-transport-recheck.json`. Fusing copy/unmask subsequently measured +7.8%
WebSocket throughput in eight long rounds (`fused-mask.json`) and +11.9% in the
final full suite. These are distinct executable versions; the negative result
was investigated and corrected rather than discarded.

The final separate event matrix uses eight rounds at scale 5: four payload sizes
(0/32/256/4096), three line endings and whole versus 31-byte fragments, plus nine
batched cases (the standard SSE case is repeated alongside them). Complete
4 KiB events improve +180.5% to +182.6%; 256-byte batches improve
+123.4% to +134.3%. Empty batches range from -0.3% to +1.5%.
Nonempty 31-byte-fragment cases improve +1.6% to +28.8%, with the 256-byte and
4 KiB cases all above +21%. Empty-event matrix cases range from -3.2% to +1.5%;
they are not claimed as improvements. The previous run of the same implementation measured
those empty cases +0.1% to +10.3% (`universal-tail.json`), so their direction is not
stable across runs. This matrix exposed the earlier CR-batch and fragment
regressions and led to replacing the specialized scanner with one word loop.

For the 16-part multipart cases, returned body capacity was 6,399 versus 6,319
bytes (6,318-byte output), and 1,050,879 versus 1,050,799 bytes (1,050,798-byte
output). Final retained capacity is essentially unchanged: these measurements
do not demonstrate a large RSS reduction. The gains come from avoiding temporary
payload strings, intermediate growth/copies and formatting overhead.

### Experiments and stopping rationale

Intermediate experiments use their immediate reference unless explicitly marked
as task-start or final results. References differ between rows; percentages
from separate rows must not be added.

| Experiment | Observation | Decision |
|---|---|---|
| Unbounded LF then CR search | +97% SSE throughput, but CR-only batches can rescan quadratically | Reject |
| Bounded 128-byte search | +75.8% on 256-byte SSE events | Superseded after fragment checks |
| Blank/short-line paths | +80.1% on 256-byte events; empty-event cases near baseline | Refine |
| Header-value reduction | +5.0% head parsing; +0.3% keep-alive | Keep |
| Base64 pre-shifted tables | -1.8% decode throughput | Revert |
| URL hex lookup | +8.8% escaped decode; -0.3% head parsing | Keep |
| Header-name reduction | +2.0% initially, +0.9% in eight longer rounds | Revert: marginal |
| Multipart direct appends | +99.4% small fields, +36.1% large fields | Keep |
| Multipart capacity reservation | Further +7.1% small, +69.5% large | Keep |
| Direct parameter escaping | Further +27.4% small, +0.6% large | Keep |
| SSE 512-byte windows | +9.1% main SSE case, but -23.8% tiny CR batches | Revert |
| Skip request-line header counting | -0.4% head parsing in eight longer rounds | Revert |
| Boundary `to_chars` | +119.5% automatic-boundary small forms | Keep |
| Word scan with a separate short-input strategy | 4 KiB whole events -9.4% to -9.9% vs bounded scan | Revert this variant |
| Full batch-matrix check | Initial bounded scanner regressed empty CR/CRLF batches by 10–13% | Refine before accepting |
| Eight-byte prefix and caller short path | Repairs empty batches; long repeats still expose 1–5% fragment overhead | Refine |
| Choose specialized scan loop once per feed | Initially fragment -1.8% to +3.5%; later full repeat reached -6.7% | Replace |
| Final WebSocket repeat | -8.1% vs starting build in eight long rounds | Continue instead of stopping |
| Fused WebSocket copy/unmask | +7.8% throughput, -7.5% user CPU vs starting build | Keep |
| Unified word scan without short/long strategy split | Against task start, 256/4096-byte fragments +29% to +46%; tiny cases -2% to -4.5% | Refine blank-line handling |
| Word scan with blank-line fast path and scalar tail | Final nonempty fragments +1.6% to +28.8%; empty batches -0.3% to +1.5% | Keep; tiny whole/fragment cases remain mixed |

Two-second process samples collected during the iteration show header parsing
still spends substantial time in allocation/free and parsing. Multipart samples
are dominated by output copying and the benchmark's own `memcmp` correctness
check; that check must not be mistaken for library overhead. Streaming samples
are dominated by socket writes, event waits and synchronization (including idle
worker waits), rather than another large serialization hot spot. These samples
are qualitative, not precise CPU percentages.

The stopping judgment is **diminishing returns for the tested portable, API-
preserving local changes**, not a proof of an absolute optimum. Several remaining
micro-optimizations either failed longer repeats or traded one input's gain for
another's regression. Larger directions—borrowed header APIs, changed buffering
or latency policies, platform-specific I/O/SIMD, and allocator redesign—require
separate ownership, memory, latency and platform evaluations. TLS/compression
throughput and all possible application workloads are not exhaustively covered.
Windows/Linux, x86 and big-endian targets were not run. No claim that those
platforms or every workload is at its limit is made.

### Validation and reproduction

Release, ASan+UBSan and Release+LTO each pass **264 tests** (219 functional,
35 stress, 10 property). Disabling TLS and compression passes **247** (205/33/9).
New coverage includes all-byte header validation at vector/tail boundaries,
all-byte percent-escape validity, SSE word/tail and line-limit edges under
fragmentation, all SSE byte values at eight alignments, 10,000 CR-only events,
and binary multipart data with escaped metadata, ignored headers and empty forms. Existing randomized protocol tests
also pass. Optional-feature-disabled builds retain two pre-existing unused-field
warnings in the streaming decoder.
One ASan stress run failed while establishing a WebSocket connection during a
host-load spike (load average 96.75); no payload comparison or sanitizer report
failed. The targeted case, three serial full stress repeats, and then the full
ASan suite passed. This is retained in `asan-high-load-failure.log`; the load
observation is not a conclusive diagnosis of the transient failure.

Raw records are under ignored `build-bench/iterations-dec/`: `final-full.json`,
`final-events.json`, `final-stream-long.json`, `manifest.json`, individual
experiment JSON/text files, and `*-sample.txt` profiles. `starting.patch` and `*.original.cpp` preserve the
baseline sources; `baseline-final-harness` is its rebuilt executable. The
manifest records final hashes, settings and test counts.

```sh
python3 benchmarks/compare.py build-bench/iterations-dec/baseline-final-harness \
  build-bench/chhttp_benchmarks --rounds 6 --scale 3 \
  --output build-bench/iterations-dec/final-full.json
python3 benchmarks/compare.py build-bench/iterations-dec/baseline-final-harness \
  build-bench/chhttp_benchmarks --rounds 8 --scale 5 \
  --cases event-matrix event-batch sse \
  --output build-bench/iterations-dec/final-events.json
python3 benchmarks/compare.py build-bench/iterations-dec/baseline-final-harness \
  build-bench/chhttp_benchmarks --rounds 12 --scale 20 --cases streaming \
  --output build-bench/iterations-dec/final-stream-long.json
```

## URL decoding, SSE formatting and stream forwarding (2026-11-30, second pass)

Baseline is committed revision `c5a9bbc`, including the first November pass below.
Both binaries include the new correctness-checked URL/SSE workloads. Existing
workloads are unchanged (`sse` now selects formatting as well as parsing).

- Escaped URL decoding writes directly into a string sized to the encoded input,
  then shrinks to the decoded length. This avoids repeated capacity checks and
  terminator writes. Unescaped values retain the existing direct-copy path;
  binary bytes, plus-sign modes and malformed escape errors are preserved.
- SSE formatting reserves the complete output once with checked size arithmetic,
  including multiline prefixes and optional fields, and appends metadata directly
  without concatenation temporaries. Input newline separators are replaced by
  formatted line terminators, so capacity accounting excludes those original
  separators. Empty/trailing lines, NUL bytes and zero/negative retry values retain
  their existing wire representation.
- StreamWriter forwards the sink's owning write/flush task directly instead of
  allocating a second coroutine. The byte-span overload delegates without a
  wrapper too. Synchronous copy/sink exceptions are captured in a failed task,
  preserving await/get error delivery; empty writers still return false.

These changes use standard C++ without platform-specific APIs or CPU instructions.
No transport, scheduling, public-interface or TLS/compression behavior changes.

The final test matrix passes **261** tests each in Release, ASan/UBSan and LTO
(216 functional + 35 stress + 10 property), and **244** with TLS/compression off
(202 + 33 + 9). New regression cases cover all byte values in escaped URL output,
plus modes, malformed/truncated escapes, embedded NULs, multiline and empty SSE
data, optional metadata and 10,000 consecutive newline separators. Existing
randomized URL round trips and SSE parsing tests also pass. Forwarding tests cover
suspended binary/string writes with mutated caller storage, default writers,
flush, and both synchronous and asynchronous sink exceptions. Windows/Linux were
not executed.

Final paired measurements: Apple M4 Max, macOS 26.1 arm64, Apple Clang 17,
Release `-O3 -DNDEBUG`, TLS/compression on, LTO off. Six alternating rounds,
scale 3, with warmups and no concurrent task builds/tests. CPU means user CPU per
operation. These are workload-specific results, not universal HTTP speedups.

| Case |Baseline ops/s | Candidate ops/s | Throughput | User CPU |
|---|---:|---:|---:|---:|
| parse request head (9 fields) | 1276753 | 1280718 | +0.3% | -0.3% |
| HTTP parse 8-byte chunks | 48875328 | 48172563 | -1.4% | +5.0% |
| stream Base64 encode 64 KiB | 49431 | 49458 | +0.1% | -0.0% |
| Base64 decode 64 KiB | 34620 | 34582 | -0.1% | +0.0% |
| URL decode escaped query | 79192 | 209248 | +164.2% | -62.2% |
| SSE format 256-byte events | 7076769 | 9173641 | +29.6% | -22.7% |
| SSE parse 256-byte events | 8247416 | 8329331 | +1.0% | -0.8% |
| WebSocket parse masked 256-byte frames | 10470120 | 10520834 | +0.5% | -0.5% |
| stream 32-byte chunks over TCP | 412603 | 397631 | -3.6% | -3.5% |
| keep-alive requests (1 connection) | 26262 | 27020 | +2.9% | -1.3% |
| requests over 8 connections | 83290 | 83640 | +0.4% | +1.3% |
| requests over 64 connections | 96500 | 96408 | -0.1% | -1.0% |
| static file 1024 KiB | 2884 | 2520 | -12.6% | +4.2% |
| buffered echo 512 KiB | 5526 | 5458 | -1.2% | +1.0% |
| routing across 193 routes | 27344 | 27805 | +1.7% | -1.8% |

The final full suite shows substantial URL/SSE-format gains and small changes
in most other CPU cases. It does **not** establish a universal throughput gain:
streaming is -3.6% and static-file delivery is -12.6% in this run. The six longer
streaming runs instead measured +6.2% throughput; user CPU improved in both
comparisons (-3.5% full suite, -8.2% focused). Full-suite streaming ranged from
326,764–550,991 ops/s for baseline and 363,880–496,620 for candidate.
During the final run the 16-logical-CPU host reported load averages of
51.19 / 40.10 / 23.91. This indicates substantial shared-host load, but does not
prove that every negative difference is noise. Static delivery is rechecked below.
Chunk-parser user time is rounded at 0.001 us resolution; its +5.0% CPU figure
comes from a 0.020 to 0.021 us step. Echo throughput is -1.2%. These negative
measurements are retained; no claim of zero regression is made.

A six-round static-file recheck at scale 10 measured 2,994 to 3,018 ops/s
(+0.8% throughput, +0.6% user CPU), saved in
`build-bench/performance-next-static-final.json`. The full-suite loss did not
repeat in this isolated comparison; both results remain reported.

Raw data and executable hashes are retained locally in
`build-bench/performance-next-final-full.json` and
`build-bench/performance-next-manifest.json`. The earlier exploratory comparison
is in `performance-next-focused.json`; it predates the exact multiline capacity
correction. `performance-next-full.json` and `performance-next-recheck.json`
precede task forwarding and retain the streaming regression that prompted it.
Final long streaming runs are in `performance-next-stream-final.json` (six
rounds, scale 10): +6.2% throughput and -8.2% user CPU. To reproduce the baseline, build
`c5a9bbc` with the current benchmark harness before building the candidate.

```sh
python3 benchmarks/compare.py build-bench/baseline-c5a9bbc \
  build-bench/chhttp_benchmarks --rounds 6 --scale 3 \
  --output build-bench/performance-next-final-full.json
```

## Follow-up optimization (2026-11-30)

Compared with committed revision `d364200`, this update changes three portable
CPU hot paths:

- ASCII case-insensitive equality/prefix checks retain the exact-byte fast path,
  then check the case bit and alphabet range once for mismatches. Punctuation,
  NUL and non-ASCII bytes retain their original semantics.
- WebSocket masking/unmasking processes eight bytes per XOR using `memcpy` loads
  and stores, with a scalar tail. The repeated mask is built from bytes, so the
  implementation does not require alignment, aliasing exceptions, a particular
  byte order, CPU intrinsics or architecture flags. Both receive and client-send
  paths use it; mask generation and frame validation remain unchanged.
- HTTP chunk-size parsing uses the `from_chars` stopping position to identify
  extensions, eliminating a separate delimiter scan. Empty/overflowed lengths,
  invalid suffixes, extension controls, size limits and fragmented input remain
  checked.

Validation on macOS arm64: Release, ASan/UBSan and Release+LTO each pass **258**
tests (213 functional, 35 stress, 10 property); TLS/compression disabled passes
**241** (199/33/9). Windows/Linux and big-endian hardware were not executed.
The disabled-feature build retains two existing unused-private-field warnings.
New coverage exhausts all 65,536 byte pairs for equality and prefixes, checks
WebSocket payload lengths 0–271 with zero/high-bit masks and shifted frame
positions, and extends randomized socket round trips across eight-byte tails.
Malformed chunk lengths and extension boundaries are also covered.

Measurements use the unchanged `d364200` harness, Apple M4 Max (16 logical CPUs),
macOS 26.1, Apple Clang 17, Release `-O3 -DNDEBUG`, TLS/compression enabled and LTO
disabled. Both executables are warmed; order alternates over six rounds. Full
suite scale is 5; focused parser/WebSocket scale is 10. No builds or tests for
this task run concurrently with benchmarks. CPU below means user CPU per
operation; kernel CPU is excluded. Parser results are not network speedups.

| Case |Baseline ops/s | Candidate ops/s | Throughput | User CPU |
|---|---:|---:|---:|---:|
| parse request head (9 fields) | 1270490 | 1341582 | +5.6% | -5.3% |
| HTTP parse 8-byte chunks | 49169340 | 50074058 | +1.8% | +0.0% |
| stream Base64 encode 64 KiB | 50280 | 50294 | +0.0% | -0.0% |
| Base64 decode 64 KiB | 34640 | 34697 | +0.2% | -0.2% |
| SSE parse 256-byte events | 8764057 | 8780360 | +0.2% | -0.4% |
| WebSocket parse masked 256-byte frames | 4836167 | 11173096 | +131.0% | -56.8% |
| stream 32-byte chunks over TCP | 609674 | 620432 | +1.8% | -7.3% |
| keep-alive requests (1 connection) | 28417 | 28342 | -0.3% | -0.9% |
| requests over 8 connections | 86566 | 86746 | +0.2% | +1.1% |
| requests over 64 connections | 103587 | 104852 | +1.2% | -0.3% |
| static file 1024 KiB | 3024 | 3036 | +0.4% | -0.1% |
| buffered echo 512 KiB | 5484 | 5500 | +0.3% | -1.6% |
| routing across 193 routes | 27792 | 27917 | +0.5% | -1.5% |

Small-stream throughput remains ahead (+1.8%), as does buffered echo (+0.3%).
Keep-alive throughput measures -0.3%; eight-connection user CPU measures +1.1%.
These small differences are retained rather than claiming every metric improved.


The first candidate showed a 3.2% chunk-parser throughput loss (1.9% in a
10-round follow-up). That result led to the delimiter-scan change above. Final
focused measurements show +5.8% request-head throughput, +2.8% chunk parsing and
+130.6% WebSocket parsing; user CPU changes are -5.4%, -5.0% and -56.7% respectively.
The chunk CPU figure is coarsely quantized by the harness's 0.001 us precision.

Raw local results (ignored build artifacts):

- `build-bench/performance-nov-final-full.json`: final complete suite.
- `build-bench/performance-nov-final-focused.json`: final focused comparison.
- `build-bench/performance-nov-full.json` and `performance-nov-chunked.json`:
  initial candidate and its chunk-parser follow-up, retained for transparency.
- `build-bench/performance-nov-manifest.json`: configuration and binary hashes.

```sh
python3 benchmarks/compare.py build-bench/baseline-d364200 \
  build-bench/chhttp_benchmarks --rounds 6 --scale 5 \
  --output build-bench/performance-nov-final-full.json
python3 benchmarks/compare.py build-bench/baseline-d364200 \
  build-bench/chhttp_benchmarks --rounds 6 --scale 10 \
  --cases parse chunked websocket \
  --output build-bench/performance-nov-final-focused.json
```

The October measurements below are historical; compare each result only against
its paired baseline, rather than comparing absolute rates across dates.

## Implementation changes (2026-10-13)

- TCP writes up to 16 KiB use libuv's portable `uv_try_write` on the owning loop. A completed
  write avoids a pending-write allocation, timer and completion callback. Partial
  writes retain their original storage and queue only the remaining bytes with
  the existing `uv_write` timeout and close handling. After 64 immediate writes,
  the next write uses the asynchronous path to let the loop service timers and
  other work. Larger blocks go directly to `uv_write`: probing large blocks first
  regressed buffered body transfers under socket pressure. The behavior follows
  the [libuv stream API](https://docs.libuv.org/en/v1.x/stream.html#c.uv_try_write).
- Buffered HTTP chunk-size lines are parsed from a borrowed view. Incomplete
  lines retain the incremental reader; limits, extensions and trailer validation
  apply to both paths. Views are fully consumed before buffer storage is released.
- Outbound HTTP chunks up to 64 KiB return the connection's owned write task
  directly, avoiding a wrapper coroutine and two deadline clock reads per small
  producer write. Frames reserve their actual hexadecimal length and framing
  bytes, allowing tiny frames to retain the string's inline storage. Larger
  producer writes still split into bounded blocks with one aggregate deadline;
  the existing transport retains backpressure, timeout, cancellation and loop
  fairness. Empty writes remain no-ops.
- Fully buffered request and response heads skip the read-helper coroutine too,
  with the same size-limit check shared by the fast and incremental paths.
- Head parsing extracts framing, Host, Connection and Expect controls during the
  field-validation pass, using field-name lengths to select comparisons. This
  removes repeated header-vector scans while retaining case-insensitive names,
  duplicate-field semantics, wire order and framing-conflict checks. Complete
  request-head parsing runs in a plain function so its temporary owning fields
  do not enlarge the incremental reader's coroutine frame.
- Buffered fixed-length bodies reserve up to 64 KiB when their first payload
  bytes arrive (or enough for that actual block if larger), capped by the
  declared length. This reduces repeated growth from short head-adjacent body
  fragments without allocating the advertised body size up front. Limits and
  cancellation are checked before allocation; callback-based streaming retains
  its existing delivery path.
- Buffered WebSocket frames skip read-helper coroutine allocations when the
  requested bytes are already available. Outbound small frames reserve their
  actual header and payload size together, including masking when required.
- Base64 encoders share a complete-triple loop that writes into a checked,
  pre-sized string. The decoder uses a 256-entry byte lookup table and a complete
  quartet path, retaining padding/invalid-input checks. No CPU-specific intrinsics
  or compiler architecture flags are used.
- Session completion updates the shutdown wait predicate under the same mutex
  used by `stop()`. This closes a lost-wakeup window that could make an already
  drained server wait for its full shutdown grace period. A repeated shutdown
  regression test races completion against the wait.

Public interfaces, handler execution policy, TLS/compression options and libuv's
Windows/Linux/macOS transport abstraction are preserved. The SSE scanner
experiment was reverted because it showed no clear benefit.

Installation checks also found that the installed CMake package required the
vcpkg-specific Brotli config even when the source build had used system libraries.
Source and installed builds now share Brotli discovery and stable imported target
names, including the common library for both encoder and decoder when available.

## Validation

All checks below ran on macOS arm64 with Apple Clang 17, C++20 and Homebrew
dependencies. Windows and Linux were not executed in this environment.

| Configuration | Functional | Stress | Property | Total |
|---|---:|---:|---:|---:|
| Release | 211 | 35 | 10 | 256 passed |
| ASan + UBSan | 211 | 35 | 10 | 256 passed |
| Release + LTO | 211 | 35 | 10 | 256 passed |
| TLS and compression both disabled | 197 | 33 | 9 | 239 passed |

The twelve new regression tests cover socket backpressure with exact byte ordering,
concurrent writes, timeout/close behavior, loop fairness, Base64 known vectors
and invalid octets, buffered header/chunk-line boundaries, shutdown wakeups,
mixed-case/duplicate controls in both field orders, response Host scope, and
fragmented binary bodies around 64 KiB and 512 KiB with progress, limits,
cancellation, streaming consumers and pipelined messages. Chunk-write tests also
cover hexadecimal size boundaries, empty/final frames, pending-frame ownership,
64 KiB splitting, concurrent writes, timeout and close handling. The fairness
test exercises both direct transport and framed writes, and TLS integrity tests
exercise both single-frame and segmented uploads. Existing
tests also cover fragmented HTTP/WebSocket/SSE traffic, TLS, compression,
cancellation and randomized binary inputs. Configured examples build in the LTO
and optional-features-disabled configurations.

An independent `tests/package` consumer was configured, linked and run against
the installed package using system Brotli libraries with pkg-config disabled.
The shared discovery module fixes the previously failing package configuration.

## Measurement environment

All executables use the same unchanged harness, Release (`-O3 -DNDEBUG`),
TLS/compression enabled and LTO disabled. The host is macOS 26.1, Apple M4 Max
(16 logical CPUs, arm64), Apple Clang 17. Other unrelated builds and benchmarks
were observed on this shared workstation; small differences in network tests
must be interpreted cautiously. No builds or tests for this task ran concurrently
with its benchmarks.

Three baselines distinguish retained gains from the remaining CPU regression:

- **Original:** clean revision `8c6d8cc`, rebuilt with this harness.
- **Delivered:** the saved build after the request-head and buffered-echo fixes,
  immediately before this small-chunk change (SHA-256 prefix `6048e3cd3f06`).
- **Pre-regression:** the earlier optimized build against which the remaining
  2.4% streaming user-CPU increase was reported (`1baed65a6bef`).

The runner warms each executable, alternates their order and reports medians.
Full suites use five rounds at scale 5; the targeted streaming comparisons use
six rounds at scale 10, balancing which executable runs first. CPU figures below
are **user CPU time per operation**, not total user-plus-kernel CPU. Throughput
includes scheduling and kernel waits. Absolute rates from separate comparisons
should not be compared directly.

## Small-chunk CPU regression verification

Each targeted run sends 1,310,720 checked 32-byte chunks through loopback TCP.
Both client and server CPU are included. The remaining regression is eliminated
against its actual pre-regression reference, as well as the delivered build.

| Reference build | Reference user µs/chunk | Candidate user µs/chunk | User CPU | Throughput |
|---|---:|---:|---:|---:|
| Delivered | 0.7205 | 0.6050 | -16.0% | +5.8% |
| Pre-regression | 0.7235 | 0.6195 | -14.4% | +0.6% |

The complete-suite comparison below independently measured -17.7% user CPU and
+5.6% throughput against the delivered build. The implementation removes one
wrapper coroutine and two deadline clock reads from each single-frame write;
it does not batch producer writes or delay their delivery. Transport ownership,
backpressure, fairness and the large-write aggregate deadline are preserved.

## Complete suite versus the original revision

| Case | Baseline ops/s | Candidate ops/s | Throughput | User CPU |
|---|---:|---:|---:|---:|
| parse request head (9 fields) | 1116388 | 1140166 | +2.1% | -1.9% |
| HTTP parse 8-byte chunks | 19130273 | 44802723 | +134.2% | -57.7% |
| stream Base64 encode 64 KiB | 2785 | 48056 | +1625.5% | -94.1% |
| Base64 decode 64 KiB | 3544 | 33119 | +834.5% | -89.3% |
| SSE parse 256-byte events | 7746765 | 7798838 | +0.7% | -0.8% |
| WebSocket parse masked 256-byte frames | 3121531 | 4422233 | +41.7% | -29.4% |
| stream 32-byte chunks over TCP | 353581 | 618170 | +74.8% | -24.1% |
| keep-alive requests (1 connection) | 27409 | 26835 | -2.1% | +1.4% |
| requests over 8 connections | 72704 | 71307 | -1.9% | -1.9% |
| requests over 64 connections | 96306 | 95463 | -0.9% | -1.8% |
| static file 1024 KiB | 2730 | 2756 | +1.0% | -2.0% |
| buffered echo 512 KiB | 5274 | 5630 | +6.8% | -7.6% |
| routing across 193 routes | 23770 | 25872 | +8.8% | -8.2% |

The request-head and buffered-echo fixes remain ahead of the original revision,
as do the large Base64, chunk-parser and WebSocket gains. Small network cases
include negative results as well as gains; the complete data is retained.

## Complete suite versus the delivered build

| Case | Baseline ops/s | Candidate ops/s | Throughput | User CPU |
|---|---:|---:|---:|---:|
| parse request head (9 fields) | 1152977 | 1165626 | +1.1% | -1.0% |
| HTTP parse 8-byte chunks | 45878163 | 45385795 | -1.1% | +0.0% |
| stream Base64 encode 64 KiB | 48423 | 48293 | -0.3% | +0.2% |
| Base64 decode 64 KiB | 33569 | 33830 | +0.8% | -0.7% |
| SSE parse 256-byte events | 7865907 | 7867771 | +0.0% | +0.0% |
| WebSocket parse masked 256-byte frames | 4585854 | 4544206 | -0.9% | +0.9% |
| stream 32-byte chunks over TCP | 589748 | 622766 | +5.6% | -17.7% |
| keep-alive requests (1 connection) | 28770 | 28290 | -1.7% | +1.6% |
| requests over 8 connections | 84951 | 84629 | -0.4% | -0.6% |
| requests over 64 connections | 96875 | 96388 | -0.5% | +1.1% |
| static file 1024 KiB | 2836 | 2876 | +1.4% | +0.0% |
| buffered echo 512 KiB | 5729 | 5751 | +0.4% | -1.3% |
| routing across 193 routes | 28056 | 28337 | +1.0% | -0.0% |

Other than the intended streaming gain, throughput changes ranged from -1.7%
to +1.4% in this comparison. Keep-alive requests measured -1.7% throughput and
+1.6% user CPU; these measurements are retained rather than claiming every metric
improved. The earlier major parser/encoding gains remain intact.

## Raw results and reproduction

Current raw measurements are saved locally under `build-bench/`:

- `performance-stream-cpu-original.json`: full suite versus the original revision.
- `performance-stream-cpu-delivered.json`: full suite versus the delivered build.
- `performance-stream-cpu-focused.json`: six-round streaming comparison versus
  the delivered build.
- `performance-stream-cpu-pre-regression.json`: six-round comparison versus the
  build preceding the 2.4% regression.
- `performance-stream-cpu-manifest.json`: executable paths, SHA-256 hashes,
  compiler/build configuration and comparison settings.
- `performance-stream-cpu-memory.json`: the memory snapshot below.

Earlier raw JSON files remain available; the preceding report is retained as
`build-bench/performance-before-stream-cpu.md`. Snapshot executables are needed
to reproduce comparisons with uncommitted intermediate builds. The manifest
records the saved paths on this machine. Substitute equivalent paths below:

```sh
python3 benchmarks/compare.py /path/to/original/chhttp_benchmarks \
  build-bench/chhttp_benchmarks --rounds 5 --scale 5 --output original.json
python3 benchmarks/compare.py /path/to/delivered/chhttp_benchmarks \
  build-bench/chhttp_benchmarks --rounds 5 --scale 5 --output delivered.json
python3 benchmarks/compare.py /path/to/pre-regression/chhttp_benchmarks \
  build-bench/chhttp_benchmarks --rounds 6 --scale 10 \
  --cases streaming --output pre-regression.json
```

A separate single-run memory comparison found unchanged idle live heap
(7.15 KiB per connection, including both ends in-process). During 16 concurrent
4 MiB uploads, live heap growth was 3.11 MiB in the delivered build versus
3.54 MiB in the candidate; RSS growth was 3.61 MiB versus 3.50 MiB. These
in-flight snapshots do not hold buffered byte counts constant and are not
evidence of a memory reduction.
