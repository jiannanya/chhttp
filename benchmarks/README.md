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

For noisy cases, use `--baseline-control` to run the reference twice per round
and rotate all three executions. The paired change compares the candidate with
the mean of the two reference rates in each round, then takes the median. The
baseline spread reports the median relative difference between those reference
runs. Add `--idle-scale 4` to compare median process resident memory while
256 HTTP connections are idle. This measures both endpoints on the same
machine. The idle summary is separate from the timed samples in the JSON file.

| Selector | Workload |
|---|---|
| `parse` | HTTP request headers, including query decoding |
| `head-fields` | Buffered HTTP requests with 0–128 extra fields, including individual values up to 60,000 bytes |
| `compression` | Buffered gzip, deflate, Brotli and Zstd encoding and decoding at 0–65,536 bytes, with compression enabled |
| `content-decode` | HTTP decoding of gzip, deflate, Brotli and Zstd responses at 64 B and 64 KiB with buffered, synchronous and awaited delivery |
| `chunked` | Buffered 8-byte HTTP chunks with trailers, with and without size-line extensions |
| `encoding`, `base64-sizes` | Binary streaming Base64 encode and decode at 64 KiB and across small/medium block boundaries |
| `base64-feeds` | Encoding one 32,017-byte payload in consecutive 1–16,384 B feeds |
| `sse` | Formatting and parsing 256-byte SSE events |
| `sse-format` | Formatting only, with type, ID and retry metadata |
| `url-encode` | Short and long plain, mixed and binary URL components, plus a 16-field outgoing query |
| `body-writers` | SSE data and JSON string writes to a synchronous byte-checking sink at 0–16 KiB |
| `parameter-routes` | Loopback requests through 64 routes with a shared parameter and distinct literal suffixes |
| `url-decode` | Escaped query decoding with percent escapes and plus signs |
| `multipart` | Automatic boundaries and 16-part small/large buffered forms |
| `form-read` | Buffered and incremental parsing of 16-part forms with 256-byte or 64 KiB payloads |
| `query-fields` | Ordered plain, mixed and escaped 16-field query strings |
| `url-resolve` | Origin-form, relative and absolute request targets |
| `event-wire`, `query-wire` | Delivery of 256-byte SSE events and GET requests with 16 mixed query fields over persistent TCP connections |
| `event-matrix`, `event-batch` | SSE sizes, LF/CR/CRLF endings, fragmentation and batching |
| `websocket` | Buffered masked 256-byte binary WebSocket frames |
| `ws-messages`, `ws-matrix` | Checked ASCII, multibyte and mixed UTF-8 text, 16-fragment messages, and binary frame sizes from 0 to 16 KiB |
| `ws-rtt` | 32-byte and 4 KiB text message round trips over a persistent WebSocket |
| `ws-large` | 65,535 to 65,537 B, 80, 128, 300, 512 and 513 KiB, and 1 MiB text message round trips over TCP |
| `small-file` | 1 KiB mounted file over loopback TCP |
| `streaming` | 32-byte chunked response writes over loopback TCP |
| `tls-streaming` | 64 B and 16 KiB response writes over four concurrent HTTPS connections |
| `keep-alive`, `1-conn`, `8-conn`, `64-conn` | TCP request round trips |
| `static`, `echo`, `routing` | Files, buffered bodies, route-table lookup |
| `memory-idle`, `memory-body` | Idle HTTP connections after a small GET or a 24 KiB POST with a matching response |
| `memory-tls`, `memory-tls-body` | Idle HTTPS connections after a small GET or a 24 KiB POST with a matching response, with a certificate directory as the third argument |
| `memory-capacity` | Returned body string capacities for 64–1,152 KiB responses |
| `memory-stream` | Memory during concurrent 4 MiB streamed uploads |

The buffered parser cases exclude socket waits. Network cases include both
client and server CPU in one process; wall time also includes kernel scheduling.
These are distinct measurements, and parser speedups do not imply equal
end-to-end HTTP speedups. The new workloads check decoded data, event counts,
trailers or frame contents as part of each timed run.

Run memory cases in separate processes. The idle benchmarks open 64 connections
per unit of scale. Two concurrent batches verify response contents and compare
the sets of peer ports to confirm connection reuse. The large-body and HTTPS
cases wait 350 ms before the idle sample. For HTTPS, supply a directory with
`cert.pem` and `key.pem` for a local test certificate valid for IP 127.0.0.1.
The client trusts that certificate for this test. The HTTPS cases run only
when selected explicitly. The streaming case sends two warm-up batches before
timing the writes and checking every response. Compare user CPU time per
block as well as throughput to catch repeated TLS buffer allocations.

```sh
build-bench/chhttp_benchmarks 4 memory-idle
build-bench/chhttp_benchmarks 4 memory-body
build-bench/chhttp_benchmarks 4 memory-tls /path/to/test-certificate
build-bench/chhttp_benchmarks 4 memory-tls-body /path/to/test-certificate
build-bench/chhttp_benchmarks 3 tls-streaming /path/to/test-certificate
build-bench/chhttp_benchmarks 1 memory-capacity
build-bench/chhttp_benchmarks 1 memory-stream
```

## Streaming uploads, multipart and response delivery

The reference is `0385ff6`. Both Release builds used Apple Clang 17 on an
M4 Max with TLS and compression enabled and LTO off. For a matching
allocation comparison, build `chhttp_allocations` with the current
`benchmarks/allocations.cpp` against both libraries. Pass the local test
certificate directory for HTTPS and omit it for HTTP.

Each cell shows median bytes requested through ordinary C++ `new` and
`new[]` across both endpoints over four alternating runs. The chunked and
fixed-length upload cases divide each request by its 2,048 writes. The
multipart case uses one prebuilt file part and verifies its contents as
the server consumes it. Transport read boundaries can affect the counts.

| Workload | HTTP before → after | HTTPS before → after |
|---|---:|---:|
| GET with awaited delivery, 4 B | 1,940 → 1,321 | 1,955 → 1,321 |
| Chunked upload, per 64 B write | 622.0 → 9.6 | 630.4 → 16.8 |
| Multipart upload, per 512 KiB file | 1,612,128 → 531,130 | 1,607,193 → 532,516 |
| WebSocket round trip, 32 B | 1,268 → 1,128 | 1,280 → 1,128 |

Measure resident memory separately. One additional 32 KiB process-wide
read block allows a suspended consumer to retain a block while leaving
four available to other readers. On this build the benchmark executable's
`__DATA` segment grew by 32 KiB and `__TEXT` grew by 128 KiB. With 128 idle
HTTP connections after a small GET, the live heap remained at 2.72 KiB per
connection across both endpoints. Median process peak RSS increased from
3.91 to 4.07 MiB over 16 pairs of `memory-idle` runs at scale 2.

For throughput, `compare.py --baseline-control` runs the reference twice
in each round. The table reports the median change against the mean of
those two runs and the median relative difference between the references.
The file tests use loopback TCP. The other tests exercise the public APIs
in memory, with a custom sink for the SSE writer.

| Workload | Rounds × scale | Paired throughput | Baseline spread |
|---|---:|---:|---:|
| Static file, 1 KiB | 9 × 1 | +28.1% | 2.1% |
| Static file, 1 MiB | 9 × 1 | +3.6% | 0.4% |
| WebSocket message, 16 binary fragments | 12 × 4 | +22.6% | 2.9% |
| URL encode, 1,408 unescaped bytes | 12 × 4 | +89.0% | 1.1% |
| SSE write, 16 KiB | 12 × 4 | −3.2% | 1.8% |
| SSE write, 16 KiB | 16 × 12 | −1.0% | 2.3% |

The 16 KiB SSE result depends on the build. Across the 28 paired rounds
above, median throughput fell by 1.6%. Including 26 earlier rounds before
the final file read adjustment brings the decline to 2.1%. With LTO
enabled in both builds it rose by 2.3% over 22 rounds.

Two additional loopback experiments used eight pairs of fresh processes.

- With the only connection busy, the client queued 8,192 GET requests.
  Live heap per request fell from 833 to 705 bytes for plain GET and
  from 1,025 to 769 bytes with an asynchronous body callback. Each run
  cancelled the queue and verified that a subsequent GET succeeded.
- Six slow readers requested 8 MiB responses with a random 1 MiB prefix
  and automatic Zstd compression. Process peak RSS including client
  decompression fell from 95.91 to 49.77 MiB. A response logger needs the
  original body until delivery completes. With logging enabled, peak RSS
  measured 95.91 and 95.98 MiB respectively.

In a separate loopback test, eight concurrent 1 MiB POST requests each
received an 8 KiB HTTP 401 response. The client suspended each callback
on its first block until all eight reached that point. Across 26 pairs,
median process peak RSS rose from 19.86 to 20.73 MiB. The live heap
increase over the warmed connections fell from 8,419 to 8,407 KiB.
Authentication retries can still need the original request bodies.

## HTTP request and connection memory

Compared with `1d98dd2` on an Apple M4 Max using Apple Clang 17, Release,
TLS and compression enabled, and LTO off. Run `chhttp_allocations` without
arguments for TCP or with the test certificate directory for TLS. Each row
shows the mean per warm loopback round trip across both endpoints. Bytes
are cumulative ordinary C++ allocation requests. Peak and resident memory
require separate measurements.

| Operation | Calls before → after | Requested bytes before → after |
|---|---:|---:|
| HTTP GET, 4 B | 8.09 → 4.09 | 4,044 → 1,380 |
| HTTP GET with timeouts, 4 B | 9.09 → 4.09 | 4,444 → 1,476 |
| HTTP GET with awaited delivery, 4 B | 10.09 → 6.09 | 4,436 → 1,940 |
| HTTPS GET, 4 B | 10.12 → 4.12 | 5,162 → 1,394 |
| HTTP echo, 4 KiB | 17.09 → 13.09 | 16,741 → 14,029 |
| HTTPS echo, 4 KiB | 19.12 → 13.12 | 17,986 → 14,170 |

Four shared 32 KiB read blocks replace two, adding 64 KiB of static
buffer space across the library. On this build, each client stores 96 B
of shared timeout and read limits. A server retains at most one empty
header array of up to 12 entries (576 B here). It destroys the field
strings before reusing the array.

Rebuild applications and libraries using the public header together.
The coroutine promise layout for `Task` has changed.

## Response storage, chunked parsing, TLS and WebSockets

The reference is `0d7766a`. Both builds used Apple Clang 17 on an M4 Max
with the same Release flags, TLS and compression enabled, and LTO off.
Build the allocation counter explicitly in each tree with
`cmake --build build-bench --target chhttp_allocations`. Run it once
without arguments for TCP and once with the local certificate directory
for TLS.

### Allocation volume

These are medians of six alternating pairs on loopback. Calls and bytes
cover ordinary C++ allocation requests across the client and server per
round trip. Bytes are cumulative, excluding stack space, allocator overhead
and direct C allocations such as those inside the codecs.

| Operation | Calls before → after | Bytes before → after | Bytes saved |
|---|---:|---:|---:|
| Warm HTTP GET, 4 B | 8.09 → 8.09 | 4,052 → 4,044 | 0.2% |
| HTTP GET with awaited delivery, 4 B | 11.09 → 10.09 | 4,676 → 4,436 | 5.1% |
| Warm HTTPS GET, 4 B | 12.12 → 10.12 | 5,406 → 5,162 | 4.5% |
| HTTP echo, 4 KiB | 18.09 → 17.09 | 20,853 → 16,741 | 19.7% |
| HTTP echo, 512 KiB | 32.00 → 28.00 | 3,024,002 → 2,040,714 | 32.5% |
| HTTPS echo, 4 KiB | 22.12 → 19.12 | 30,569 → 17,986 | 41.2% |
| HTTPS echo, 64 KiB | 37.56 → 26.60 | 410,820 → 209,750 | 48.9% |
| HTTPS echo, 512 KiB | 101.82 → 75.21 | 3,077,585 → 2,082,412 | 32.3% |
| WebSocket over TCP, 32 B | 12.03 → 8.06 | 2,726 → 1,540 | 43.5% |
| WebSocket over TCP, 4 KiB | 12.03 → 8.06 | 18,966 → 13,769 | 27.4% |
| WebSocket over TLS, 64 KiB | 30.56 → 17.57 | 471,007 → 269,864 | 42.7% |
| WebSocket over TLS, 65,537 B | 31.64 → 23.55 | 341,272 → 337,538 | 1.1% |

A separate buffered response check averaged four decodes per input.
For 64 B delivered to an awaited callback, gzip, deflate, Brotli and Zstd
each went from 35,056 to 2,552 requested bytes with five calls in both
builds. For the 64 KiB patterned payload, each went from 35,112 to 34,984
bytes. The decoder can use a smaller frame when the actual output fits.
Larger blocks retain the 32 KiB callback boundary. Size hints never raise
the output limit. The zlib path checks progress on incomplete input under
the [inflate return rules](https://zlib.net/manual.html).

After a successful response head, a buffered reply can take over a closely
sized upload allocation. Redirects and authentication challenges retain
the upload for replay. TLS writes stage a record at a time and keep the
same bytes and length across retries, following the
[OpenSSL write contract](https://docs.openssl.org/3.0/man3/SSL_write/).
WebSocket sends take ownership of any bytes still needed on suspension.
A ready read can reuse one completed task per thread. Holding that task
forces an independent frame for the next read.

### Throughput and live memory

Each timing round rotates two reference runs and one candidate. Change
is the median relative to the mean of the two controls in each round.
Spread is the median absolute difference between the controls divided
by that mean. It measures run-to-run variation. Buffered cases exclude
socket waits. Loopback includes both endpoints and kernel scheduling.

| Workload | Throughput change | Control spread |
|---|---:|---:|
| Buffered 8 B chunks, repeated size line | +99.6% | 1.8% |
| Buffered 8 B chunks, repeated extension | +41.1% | 2.4% |
| Buffered masked WebSocket frame, 256 B | +47.5% | 1.1% |
| Buffered WebSocket message, 16 binary fragments | +4.2% | 1.1% |
| Buffered HTTP gzip, 64 B, awaited callback | +103.3% | 1.4% |
| Buffered HTTP gzip, 64 KiB, awaited callback | +1.3% | 1.3% |
| Buffered alternating 7 B and 9 B chunks | +0.4% | 1.5% |
| Fresh HTTP GET, IPv4 literal | +11.4% | 4.6% |
| Fresh HTTP GET, IPv6 literal | +12.5% | 1.6% |
| Fresh HTTP GET, localhost | −0.5% | 1.1% |
| Warm HTTP GET, 4 B | +1.5% | 4.2% |
| Warm HTTPS GET, 4 B | −1.2% | 2.1% |
| HTTP echo, 512 KiB | +4.0% | 1.0% |
| HTTPS echo, 64 KiB | +5.7% | 1.9% |
| HTTPS echo, 512 KiB | +0.04% | 1.0% |

The parsing and decoding rows use 9–12 rounds. Fresh and warm loopback
runs use 15 and 18 rounds respectively across three process groups.
Repeated short chunk separators can be checked with two bounded,
overlapping comparisons. The benefit is much smaller for alternating
sizes. Varying extensions used 2.3% more instructions per chunk even as
throughput rose 5.1%. For a highly repetitive 32 KiB deflate payload, the
small-block probe cost 2.5% more instructions with an awaited callback.
These results do not imply a uniform speedup.

The client parses numeric IPv4 and unscoped IPv6 addresses directly.
Hostnames and scoped addresses still go through the resolver.

Six separate-process memory rounds measured the extra live heap and
resident set per idle connection after a small GET, with both endpoints
in the same process. At 64 HTTP connections, live heap went from 3.44 to
3.30 KiB per connection and resident memory from 25.9 to 22.0 KiB.
At 256 connections those figures were 3.245 to 3.200 KiB and 14.825 to
13.500 KiB. HTTPS live heap at 256 connections changed little, from 82.87
to 82.84 KiB. After a 24 KiB HTTP echo at that concurrency the paired
RSS change was +0.3% against 3.1% control spread. During concurrent
streamed uploads the process used 3.33 MiB of live heap, down from
3.40 MiB.

Across 18 paired rounds of 4 B GETs, the HTTP and HTTPS p99 latency
changes were −1.0% and −9.6% with control spreads of 3.1% and 23.7%.
Neither establishes a reliable tail latency improvement.

### Follow-up measurements

With LTO enabled in both builds, six rounds of the project benchmark
measured +108.0% for repeated 8 B chunks and +41.8% with extensions.
The 64 B gzip case with awaited delivery gained 109.3%. In the ordinary
Release build, 30 additional rounds of 64 KiB HTTP reads with an awaited
consumer measured +0.6% throughput with 1.0% control spread, after a
noisier first batch measured −9.3% with 8.4% spread.

The short TLS stream allocation check was sensitive to socket scheduling.
For 22 B blocks the initial four pairs showed 12.0% more requested bytes.
Twelve rounds with two controls showed 1.1% fewer bytes with 2.3% spread.
For 4 B blocks the latter check showed 2.5% more bytes with 3.0% spread.

The first 12 rounds of 4 B HTTP stream writes measured −2.5% throughput
with 1.6% control spread. Another 30 rounds measured −2.3% with 2.8%
spread. Tripling the run length for 36 further rounds gave −1.1% with
2.3% spread and 6.2% lower user CPU. A small wall-time loss remains
possible. For 4 KiB WebSocket echoes, six fresh-process comparisons
measured −8.7% with 6.7% spread. The longer 36-round check on persistent
connections measured +1.4% with 3.1% spread.

The nine-round Release cross-check with the project benchmark showed
lower throughput for multipart boundary generation (−3.6%, spread 2.3%)
and Base64 decoding at 51 B (−4.1%, spread 1.5%) and 96 B (−5.7%, spread
4.9%). In a separate 12-round check rotating 32 input offsets, those
decodes measured +0.5% and −0.02%, with spreads of 2.7% and 4.2%.
Twelve longer Release rounds still measured −2.5% for multipart boundary
generation with 2.1% spread and −1.9% for SSE formatting with 3.4%
spread. With LTO, those two changes were +0.2% and −4.5%, with spreads
of 3.2% and 2.0%. The fixed-size and build-dependent losses remain
open. The measurements cannot establish performance parity on all paths.

The arm64 benchmark and allocation executables each gained 16 KiB in
the page-aligned `__TEXT` segment. Their `__DATA` segment sizes did not
change. The static library grew from 2,145,488 to 2,167,264 bytes.

### Correctness checks

Release, LTO, AddressSanitizer with UndefinedBehaviorSanitizer, and
ThreadSanitizer each passed 314 tests. Two builds with TLS and compression
disabled passed 293 tests each, one with the scalar path and one without
RTTI. A separately built consumer ran against the installed package.
The additional checks covered split and coalesced frames, partial TLS
writes, retained tasks, cross-thread consumption, cancelled transfers,
callback ordering, trailer limits and replay after redirects. Bytewise
comparisons against the reference matched for two 50,000-case chunked response
suites covering synchronous and awaited callbacks, and 26,496 decoder
records. A further 36,000 coalesced WebSocket messages and 4,096 TLS
echoes matched the expected payloads.

## Suspended requests, worker dispatch and small TLS writes

This round starts with the **updated** tree from the next section, including
its changes on top of `1b0d5d7`. The starting patch has SHA-256 prefix
`4dd5da339bd2742f`. Both builds used Apple Clang 17 on the same M4 Max,
in Release mode with matching headers. The allocation table gives medians
from six alternating pairs. Counts cover ordinary C++ allocations across
both endpoints. Bytes are the sum requested per operation, excluding
allocator overhead, stack space and direct C allocations.

| Operation | Calls before → after | Bytes before → after | Bytes saved |
|---|---:|---:|---:|
| Warm HTTP GET, 4 B | 9.09 → 8.09 | 5,573 → 4,052 | 27.3% |
| HTTP GET with timeouts | 10.09 → 9.09 | 5,980 → 4,460 | 25.4% |
| HTTP GET with awaited delivery | 12.09 → 11.09 | 6,196 → 4,676 | 24.5% |
| Warm HTTPS GET, 4 B | 13.12 → 12.12 | 6,927 → 5,406 | 22.0% |
| HTTP echo, 4 KiB | 19.09 → 18.09 | 22,373 → 20,853 | 6.8% |
| Fresh HTTP GET | 21 → 20 | 12,913 → 9,497 | 26.5% |
| Fresh HTTPS GET | 36 → 35 | 21,843 → 18,427 | 15.6% |
| WebSocket connect and close | 60 → 57 | 17,441 → 15,769 | 9.6% |
| Secure WebSocket connect and close | 76 → 73 | 26,426 → 24,754 | 6.3% |
| HTTPS stream, per 64 B block of 2,048 | 1.59 → 0.61 | 521 → 450 | 13.7% |

The server queues the suspended worker awaiter directly and handles routes
in the session coroutine. The client keeps URL, proxy and redirect temporaries
only where needed. Errors still own their messages and transfer context.
The allocation sites in optimized LLVM IR show how this affects suspended
operations. Frame sizes depend on the compiler and build options.

| Coroutine | Before (B) | After (B) |
|---|---:|---:|
| Server session | 1,728 | 1,224 |
| Route dispatch, ordinary / streamed request | 168 / 104 | In session |
| Client request | 1,928 | 1,568 |
| Client exchange | 1,848 | 1,032 |
| Opening a reserved connection | 2,424 | 1,208 |
| Reading the response | 880 | 704 |
| Incremental body reader | 1,880 | 1,192 |
| WebSocket upgrade, client / server | 2,352 / 608 | 1,952 / 400 |

With 256 HTTP requests paused in their handlers, live heap per connection
pair went from 9,447 to 7,593 B and resident memory from 16,560 to
13,248 B. After release, live heap was 3,789 → 3,277 B per idle pair.
With 256 requests sharing one socket, live heap per request went from
2,798 to 2,508 B while queued and 2,264 to 2,007 B while holding completed
tasks. These are six-round medians with two reference runs per round.
The standalone `memory-idle`, `memory-body` and `memory-tls` cases at scale
4 saved about 0.5 KiB of live heap per pair. The small GET over TLS and
16 simultaneous 4 MiB uploads showed no clear change in resident memory.

With RTTI enabled, the built-in response writer accepts nonempty views
through 1,024 B. Each loop can reuse one plaintext buffer of up to 1,033 B
including framing. An unfinished TLS write takes exclusive ownership until
completion. Closing the stream on the loop clears the spare. In four pairs
of 256-block responses, 18 B blocks went from 1.13 to 0.14 allocations per
block on HTTP and 2.68 to 0.72 on HTTPS. HTTPS allocation volume fell by
42.9% at 22 B and 29.8% at 1,024 B.

TCP read boundaries can change large WebSocket allocation totals. The
513 KiB case requested 0.25% more bytes in the six pairs above and 0.17%
more in twelve longer pairs. At 65,537 B the changes were −0.20% and
−0.49%. These small differences varied with the number of socket reads.

### Idle HTTPS after large requests

The new `memory-tls-body` case sends a 24 KiB POST and matching response
on each socket, waits 350 ms, samples both endpoints and verifies the same
ports on reuse. A separate sweep varied the payload size. Each row gives
the medians of six runs with two controls each, in KiB per connection pair.

| Payload | Pairs | Live heap before → after | Resident before → after |
|---|---:|---:|---:|
| 24 KiB | 64 | 264.1 → 76.0 | 508.2 → 381.0 |
| 64 KiB | 64 | 327.4 → 77.0 | 691.7 → 545.2 |
| 64 KiB | 256 | 325.4 → 72.6 | 669.9 → 473.6 |
| 256 KiB | 64 | 329.9 → 79.3 | 1,057.8 → 895.5 |

Large encrypted transfers can grow the [OpenSSL memory BIOs](https://docs.openssl.org/3.0/man3/BIO_s_mem/)
on both endpoints. Each loop now remembers the most recent large input
and output BIO. When a different connection needs at least one record of
space, it can take the previous allocation if both BIOs are empty and the
new one has less than a record of capacity. The previous BIO receives an
empty replacement first. Connections keep their own BIOs and retry settings.
Repeated writes on the same connection skip the transfer. The savings
depend on how many sockets share a loop and whether their buffers drain.

Releasing large allocations on the idle timer instead raised resident memory
by 13% after 24 KiB exchanges and increased median latency by 8% on the
next 64 KiB exchange. That implementation was discarded. With the final
code, 12 rounds on 32 sockets measured paired p50 changes of +0.3%, −1.6%
and −1.9% for 4 B, 24 KiB and 64 KiB requests after a 64 KiB exchange
and a 360 ms pause. The respective control spreads were 2.6%, 2.5% and
2.6%. A separate test with four client lifetimes verified 4,096 HTTPS
echoes with varying content, including reuse after an idle interval,
with 229,106,005 payload bytes.

### CPU and throughput

Each round rotates the new executable and two copies of the reference.
The table gives median paired changes relative to the mean of those two
controls. Spread is their median absolute percentage difference in throughput.

| Workload | Rounds | Instructions/op | Throughput | Spread |
|---|---:|---:|---:|---:|
| 8 B chunks, progress callbacks | 9 | −38.0% | +42.5% | 6.1% |
| Same with a repeated extension | 9 | −51.1% | +73.8% | 0.8% |
| Alternating 7/9 B chunks, progress | 12 | −4.5% | −0.7% | 3.3% |
| Changing extensions, progress | 12 | −3.4% | +2.3% | 3.0% |
| Resolve `/v1/items/42?view=full` | 12 | −11.6% | +14.2% | 2.0% |
| Resolve `../items/42?view=full` | 12 | −2.5% | +2.1% | 1.8% |
| Resolve an absolute HTTPS URL | 12 | −9.7% | +8.6% | 1.3% |
| WebSocket mixed UTF-8, 13 B pattern | 9 | −24.3% | +53.3% | 0.9% |
| HTTP GET, warm socket | 12 | −0.5% | −1.0% | 1.5% |
| HTTPS GET, warm socket | 12 | −0.4% | −1.2% | 3.1% |
| HTTPS stream, 64 B blocks | 12 | −1.0% | +0.04% | 2.5% |
| HTTPS echo, 64 KiB | 12 | +0.02% | +0.6% | 1.4% |
| HTTPS echo, 512 KiB | 12 | −0.04% | +0.7% | 1.9% |

The chunk reader reuses a verified size line only while it matches byte
for byte in the current buffer. It checks each payload, runs callbacks in
order and returns to ordinary parsing when the line changes. The gains
above apply to synchronous delivery with progress enabled. The append-only
parser was already batching chunks. The WebSocket text gains come from
carrying UTF-8 validation across adjacent ARM64 NEON vectors. For some
sparse text patterns this costs more instructions but fewer CPU cycles.

An intermediate build slowed origin-form and relative URL resolution by
4.5% and 2.8% in 12 rounds. The final parser reuses the scheme boundary,
starts the search for `/.` next to the first dot in the path and avoids
copying an absolute path before dot removal. It keeps the query out of
that search. Scanning the query in an earlier trial cost 23% throughput
with a long slash-filled value. The final version measured +2.4% on that
input with a 1.4% spread.

Across 15 warm loopback rounds, paired p95 latency changed by −1.51%
for HTTP, +0.55% for HTTPS and +0.35% for gzip over HTTPS. The respective
control spreads were 2.93%, 3.09% and 1.88%. The p99 changes also stayed
within the control spread. A 21-round follow-up measured throughput changes
of +0.00% and +0.42% for the two 4 B GET cases. The 16 KiB HTTPS download
measured −1.00% with a 1.76% spread, after −1.80% in nine rounds.

One pair of executables consistently decoded 51 B of Base64 output more
slowly. Over 12 rounds the difference was −4.70% with a fixed input and
−5.94% across 32 input offsets. With a single reusable output allocation
in the test harness, the differences were +0.30% and +1.15% over 15 rounds.
We also linked each build 24 times, verifying identical text sections
within each build. Running each pair with the default allocator gave
+1.85% and +0.92% with spreads of 3.46% and 4.85%. The slowdown depends
on the executable. This round leaves the decoder unchanged.

In the initial ThinLTO binaries, the buffered 1 KiB binary WebSocket test
measured −3.5% over six rounds and −3.2% over 18 longer rounds. A clean
rebuild measured −0.8% with a 1.9% spread over 12 rounds. A separate
15-round ThinLTO parser benchmark measured +0.36% with a 1.35% spread.
Over 18 warm round-trip comparisons with the same payload size, TCP
throughput changed by +0.44% and TLS by −1.70%, with spreads of 3.72%
and 2.33%. The initial slowdown may still affect individual builds.

Release, LTO, ASan with UBSan, and TSan each passed 308 tests. Two builds
without TLS and compression passed 288 tests each, one disabling NEON and
the other disabling RTTI. An installed-package consumer also passed.
Separate checks compared 100,000 fragmented WebSocket messages with a
scalar UTF-8 validator, 50,000 chunked responses with the starting reader
and 100,000 mutated inputs through four URL entry points. All matched.

## HTTP writes, buffered chunks, TLS records and WebSocket frame boundaries

The baseline is `1b0d5d7`. Both libraries used Apple Clang 17 in Release
mode on the same M4 Max. The same `chhttp_allocations` driver ran six
alternating pairs on warm loopback connections. Each entry is the median
cumulative allocation per round trip across both endpoints, or per output
block in a 2,048-block response. The counter covers ordinary C++ `new` and
`new[]`. It excludes direct C allocations, allocator overhead and stack
space. Resident memory is measured separately.

| Workload | Allocation calls | Reference bytes | Updated bytes | Change |
|---|---:|---:|---:|---:|
| HTTP GET, 4 B | 16.03 → 9.09 | 7,345 | 5,573 | −24.1% |
| HTTP GET with total and phase timeouts | 17.03 → 10.09 | 7,752 | 5,980 | −22.9% |
| HTTP GET with awaited delivery | 19.03 → 12.09 | 7,968 | 6,196 | −22.2% |
| HTTPS GET, 4 B | 18.09 → 13.12 | 8,467 | 6,927 | −18.2% |
| HTTP echo, 4 KiB | 24.03 → 19.09 | 24,072 | 22,373 | −7.1% |
| HTTP echo, 64 KiB | 29.00 → 28.00 | 274,450 | 274,131 | −0.1% |
| HTTP stream, 64 B blocks | 0.050 → 0.046 | 155.3 | 154.2 | −0.7% |
| HTTPS stream, 64 B blocks | 3.066 → 1.618 | 1,017.6 | 534.2 | −47.5% |
| WebSocket, 65,535 B | 18.00 → 16.00 | 331,360 | 265,808 | −19.8% |
| WebSocket, 65,536 B | 18.00 → 16.00 | 331,392 | 265,840 | −19.8% |
| WebSocket, 65,537 B | 22.03 → 20.55 | 335,164 | 286,793 | −14.4% |
| WebSocket, 80 KiB | 24.00 → 22.02 | 530,202 | 416,392 | −21.5% |
| WebSocket, 300 KiB | 28.00 → 26.02 | 2,217,985 | 1,776,478 | −19.9% |
| WebSocket, 513 KiB | 30.00 → 28.00 | 4,139,300 | 3,092,304 | −25.3% |
| Secure WebSocket, 513 KiB | 100.87 → 98.87 | 4,226,783 | 3,178,671 | −24.8% |

Small HTTP writes can finish without allocating a writer coroutine. A
plain TCP write can use 512 bytes of local scratch space. A queued write
keeps the generated bytes and the offset already sent, including offsets
inside a gathered body. TLS writes keep the plaintext at a stable address
through retries. The client groups progress state so the response callback
fits in the inline storage of the tested standard library.

For a request without explicit or default headers, a proxy or authentication,
the serializer can write Host and the optional Accept-Encoding directly.
It validates the generated fields, updates Host on a redirect and preserves
the original field order on each hop. A loopback test checks these cases
on two different ports. Content-Length uses a local decimal buffer. The
proxy target and upload callback no longer need space in the client
coroutine while it waits for the reply.

An HTTPS stream can send a small block in one allocation and consume a
complete TLS record already present in the input BIO without suspending.
The saving depends on how many records arrive together. Partial records,
pending TLS output, cancellation and phase deadlines still go through
the corresponding transport checks. A separate sweep of 29 POST sizes
and 15 stream block sizes on each transport found no increase in median
allocation count or requested bytes over four alternating pairs. Across
the two probes, both medians fell in 118 of 122 comparisons. Both were
unchanged for the four small WebSocket cases.

When a complete chunked body is already in memory and no callbacks or
timers need servicing, the parser can validate and size it before copying.
The existing path for identical size lines now also has a fallback for
single-digit hexadecimal lengths with a common line width. The lengths and
extension values can vary. For short chunks, each copy can write 16
bytes while both input and output have at least 16 bytes left. Subsequent
payloads overwrite any copied delimiters. The tail uses exact-length
copies. Invalid or incomplete runs leave the input untouched for normal
processing. A separate check used 10,000 generated bodies at their exact
limit and one byte over the limit. All 20,000 results matched the reference,
including the amount of input left over.
Allocation calls and requested bytes fell in 5,388 cases. Neither metric
nor the returned body capacity increased in any case.

The first implementation lost 5.1% throughput for uniform 8-byte chunks
under LTO. After the fixed-width copy change, 24 rounds at four times the
usual iteration count showed +37.0% throughput for uniform 8-byte chunks
and +51.1% for uniform chunks with extensions. Control spreads were 1.0%
and 1.6%. These measurements cover buffered parsing only.

The WebSocket reader plans its first large allocation only after receiving
a full block of data. A length field alone cannot trigger it. A local
storage probe compared 9,856 fixed cases, 50,000 randomized splits and
100,000 splits near powers of two. It verified message and trailing bytes
in every case. One early trial needed an extra doubling for a masked
131,105-byte payload. Halving the header allowance along with the target
size removed that case. Across all three sets, no case increased allocation
count, total requested bytes, peak live bytes or combined storage retained
by the message and receive buffer. In 11,996 cases the returned string alone
had up to 16 extra bytes of capacity after taking ownership of the frame.
Combined retained storage fell in every one of those cases.

With 256 simultaneous GETs paused in their handlers, the two builds used
9,613 and 9,445 live heap bytes per connection across both endpoints. Each
active request held about 3 fewer heap blocks. After the replies, live heap
measured 3,796 and 3,789 bytes per connection. Median resident bytes per
connection measured 16,960 and 16,320 while active and 17,728 and 16,960
after completion. With 256 idle HTTPS connections, live heap measured 83.380
and 83.370 KiB per connection. The paired resident memory change was +0.55%
against a 1.34% control spread. With 16 simultaneous 4 MiB streams,
in-flight heap changed by −0.94% and resident memory by −0.75%, with control
spreads of 1.02% and 1.13%. Buffered response capacity matched at all nine
sizes from 64 KiB through 1,152 KiB.

Timing runs rotated two copies of the reference and one updated build.
The following percentages are median changes from each round's mean
reference. The spread is the median absolute difference between the two
references divided by that mean. A second driver measured WebSocket
messages on warmed connections to check the length boundaries separately.
The warm GET throughput probe used a high connection reuse limit and
disabled automatic decompression. The chunk parsing rows measure input
already buffered in memory.

| Workload | Rounds | Instructions per operation | User CPU per operation | Throughput | Throughput spread |
|---|---:|---:|---:|---:|---:|
| Warm HTTP GET, 4 B | 12 | −4.1% | −7.4% | +1.4% | 0.7% |
| Warm HTTPS GET, 4 B | 12 | −2.8% | −3.8% | +1.4% | 0.1% |
| HTTP over 8 connections | 3 | −4.4% | −10.7% | +0.8% | 0.5% |
| HTTP over 64 connections | 3 | −4.1% | −12.7% | −1.0% | 1.7% |
| HTTP GET with 16 mixed query fields | 4 | −3.5% | −3.5% | −0.6% | 1.3% |
| HTTP routing across 193 routes | 4 | −3.5% | −7.1% | +1.9% | 1.0% |
| HTTP echo, 512 KiB | 4 | −0.3% | −0.2% | +0.6% | 2.8% |
| HTTP stream, 32 B | 4 | 0.0% | −2.6% | −1.8% | 2.3% |
| Warm HTTP stream, 64 B | 15 | −0.4% | −1.2% | 0.0% | 0.5% |
| Warm HTTPS stream, 64 B | 15 | −3.4% | −5.0% | +2.1% | 0.6% |
| Warm binary WebSocket, 125 B | 12 | −0.1% | 0.0% | −0.6% | 0.5% |
| Warm binary WebSocket, 126 B | 12 | 0.0% | −0.4% | −0.3% | 0.4% |
| Warm binary WebSocket, 1,024 B | 12 | 0.0% | −1.0% | −0.2% | 0.6% |
| WebSocket, 65,535 B | 9 | −5.0% | −10.6% | +5.0% | 1.4% |
| WebSocket, 65,536 B | 9 | −5.0% | −10.8% | +4.5% | 1.1% |
| WebSocket, 65,537 B | 9 | −3.8% | −7.8% | +4.3% | 1.2% |
| Warm WebSocket, 65,536 B | 12 | −5.1% | −10.6% | +5.2% | 0.4% |
| Warm secure WebSocket, 65,536 B | 12 | −0.4% | −1.1% | +0.9% | 0.2% |
| Uniform 8-byte chunks | 6 | −28.8% | −30.9% | +43.6% | 3.0% |
| Uniform chunks with extensions | 6 | −26.7% | −35.1% | +52.4% | 4.3% |
| Alternating 7- and 9-byte chunks | 24 | −77.7% | −43.2% | +74.7% | 2.8% |
| Chunks with varying extensions | 24 | −66.7% | −74.0% | +281.0% | 1.3% |
| Build 16 query fields | 12 | −45.4% | −40.6% | +68.3% | 1.7% |
| 16 plain query fields | 12 | −5.7% | −6.7% | +7.1% | 0.5% |
| 16 mixed query fields | 12 | −4.4% | −5.5% | +5.8% | 0.6% |
| 16 escaped query fields | 12 | −1.9% | −6.0% | +6.4% | 1.0% |
| URL with an absolute path | 12 | −7.0% | −12.1% | +13.7% | 1.7% |
| URL with a relative path | 12 | −4.3% | −8.0% | +8.6% | 1.5% |
| Absolute HTTPS URL with a port | 12 | −7.0% | −9.2% | +10.1% | 0.6% |
| Parse empty SSE data, LF batches | 9 | −14.6% | −19.4% | +23.5% | 3.3% |
| Parse 32-byte SSE data, LF batches | 9 | −11.9% | −13.6% | +15.0% | 1.9% |
| Parse 256-byte SSE data, CRLF batches | 9 | −10.4% | −9.2% | +10.3% | 2.1% |
| SSE data, empty | 18 | −4.9% | −4.7% | +4.9% | 4.1% |
| SSE data, 32 B | 18 | −11.7% | −13.4% | +16.1% | 4.4% |
| JSON string, 32 B | 18 | −11.2% | −13.5% | +15.8% | 1.6% |
| Escaped JSON string, 32 B | 18 | −9.6% | −11.3% | +12.8% | 1.4% |

A separate asynchronous client sent batches of 8, 64 and 256 GETs, waiting
for the entire batch before starting the next one. Over four rounds, user
CPU per request changed by −13.45%, −15.70% and −13.91%. Combined user and
system CPU changed by −6.39%, −6.16% and −4.61%. Throughput changed by
+4.96%, +7.03% and +5.80%, with control spreads of 0.36%, 1.11% and 1.61%.

Two independent sets of 15 rounds measured latency after warming up.
Each cell lists the paired changes from the first and second sets.
The default limit of 1,000 requests per connection allowed reconnections.
Each small GET run used 3,000 requests. The HTTPS gzip runs used 1,200.

| Workload | p50 | p95 | p99 | p99 control spread |
|---|---:|---:|---:|---:|
| HTTP, 4 B | −2.27% / −1.33% | +1.85% / +2.33% | +0.05% / +0.54% | 0.97% / 1.14% |
| HTTPS, 4 B | +1.51% / +1.11% | −0.54% / +0.05% | −6.67% / +0.09% | 5.08% / 1.14% |
| HTTPS with gzip, 64 KiB | −0.01% / −0.02% | −0.48% / −0.04% | +0.54% / −0.52% | 1.91% / 0.76% |

HTTP p95 rose in both sets, from 39.44 to 40.25 µs and from 39.81 to
40.42 µs. HTTPS p50 rose from 35.85 to 36.38 µs and from 35.61 to
35.96 µs. These are medians of the control means and of the updated
samples, so their ratios can differ from the paired changes above.

Another 20 rounds used separate client and server processes on the same
machine, rotating two references, two mixed-version pairs and the updated
pair. The HTTP p95 increase persisted. With only the client updated it
measured −1.28%, with only the server updated +1.85%, and with both
updated +3.09% (40.76 to 42.00 µs, control spread 1.39%). The HTTPS p50
change depended on the setup. With both endpoints updated, it measured
−1.10% with default negotiation and +1.07% with automatic decompression
disabled. The respective spreads were 0.66% and 0.62%. These remain
trade-offs for latency-sensitive users.

A small synchronous stream write now checks the sent prefix before
constructing the state for a queued write. The SSE writer can assemble
a single data line of up to 1,024 bytes directly. The SSE reader now
records errors in the parser state without constructing a temporary
error result for every successful line. It uses the shared CR/LF scanner
without looking for a data field at the start of each fragment. Tests
cover nested callbacks, an exception after a nested error, reset and
fragmented delimiters.

The JSON writer starts a continuation only if the opening quote or a
body write suspends. With a synchronous checking sink, both 32-byte samples
needed four allocations instead of five. The plain string requested 280
bytes, down from 432. The escaped string requested 288 bytes, down from
440. Pausing at each write in turn kept the same sequence of writes. The
opening and intermediate pauses matched baseline allocation counts and
sizes. A pause on the closing quote still saved one allocation.

The URL parser matches the four supported schemes case-insensitively and
stores their canonical spelling. On ARM64 with NEON, the query parser
uses the existing vector search to locate the first equals sign of a
field in a query longer than 32 bytes. Query construction uses up to 768
bytes of temporary stack space to encode a prefix of whole fields in
one pass. Only the remaining fields need an exact size pass. A 1,536-byte
trial used twice as much scratch space for similar throughput. In 12,288
round trips with generated query fields, allocation count stayed the
same. Requested bytes and result capacity fell in 691 cases and matched
in the rest.

### Repeat measurements and limitations

The comparison covered 50 timing groups with 24,267 samples across 437
workload names. Repeats used different iteration counts, input sizes or
driver executables. The spread describes variation between controls on
this host. It is not a confidence interval.

* A buffered, masked WebSocket text frame with 128 two-byte UTF-8 characters
  lost 2.9% and 3.2% throughput in two drivers. Two other runs measured
  −1.5% and −1.3% with spreads of 5.3% and 3.6%. On warmed sockets, 15
  rounds of the same 256-byte echo measured +0.04% over TCP and −0.58%
  over TLS with 0.59% and 0.70% spreads. The in-memory dip remains a risk.
* With LTO, TCP streaming in 32-byte blocks measured −1.5% and −1.2%
  throughput with 2.0% and 1.5% spreads. Larger blocks and the buffered
  parser have different costs.
* An early SSE reader lost about 6.6% on 16- and 17-byte fragments.
  After removing the extra scan, 12 rounds measured +0.14% and +0.40%.
  A separate 7-byte result of −9.3% measured +0.3% over 24 longer rounds.
  A 16 KiB SSE write measured −6.1% in a mixed writer test, +2.9% in a
  smaller driver and +1.5% when run first with 20 times as many iterations.
  The adjacent 16,383 and 16,385 byte cases stayed within control spread.

A trial that kept the socket subscribed across reads showed no reliable
gain and increased user CPU on small plain HTTP chunks. Two TLS read
variants increased requested bytes per record on other workloads.
Those changes were dropped.

A close-delimited HTTP/1.0 response now ends when the last write finishes.
The server previously decided whether to reuse the socket before streaming
disabled keep-alive. An independent loopback check used a 2 s idle timeout,
three runs of GET and streamed POST, both with and without TLS. The 12
HTTP/1.0 requests took 2,001–2,003 ms each on the reference and 0.07–1.35 ms
each on the updated build. The driver checked the body, close header and
HTTP/1.1 chunked responses.

Release, LTO, ASan with UBSan and TSan each passed 304 tests. The scalar
and no-RTTI configurations with TLS and compression disabled each passed
284. The installed package also passed a separate consumer build and run.
The Release static library grew by 24,328 bytes (1.13%) on disk. The
benchmark executable grew by 21,904 bytes, or 3,168 with LTO. Its mapped
`__TEXT` segment grew by 16 KiB in the regular build and stayed the
same with LTO. The `__DATA` size stayed the same in both configurations.

## Timed reads, streaming writes and session memory

This round starts with the working tree measured in the next section. Both
builds used Apple Clang 17 in Release mode on the same M4 Max. The allocation
counter uses the same driver for both libraries. To run it on a warm
loopback connection, use the benchmark build above and a local certificate
with the IP address 127.0.0.1 in its subject alternative names.

```sh
cmake --build build-bench --target chhttp_allocations
build-bench/chhttp_allocations
build-bench/chhttp_allocations /path/to/test-certificate
```

The table shows median cumulative bytes requested through ordinary C++
`new` and `new[]` at both endpoints over six alternating runs. A unit is
one round trip or, for streaming, one of 2,048 output blocks. These counts
include short-lived allocations and exclude allocator overhead and direct
C allocations such as OpenSSL's internal storage.

| Workload | Reference bytes | Updated bytes | Change |
|---|---:|---:|---:|
| HTTP GET, 4 B | 7,753 | 7,345 | −5.3% |
| HTTP GET with total and phase timeouts | 40,984 | 7,752 | −81.1% |
| HTTP GET with awaited delivery | 9,912 | 7,968 | −19.6% |
| HTTPS GET, 4 B | 10,075 | 8,467 | −16.0% |
| HTTPS GET with awaited delivery | 12,321 | 9,091 | −26.2% |
| HTTP echo, 512 KiB with total and phase timeouts | 3,606,417 | 3,034,977 | −15.8% |
| HTTP echo, 512 KiB | 3,028,458 | 3,028,034 | −0.01% |
| HTTPS echo, 512 KiB | 3,092,418 | 3,081,322 | −0.36% |
| HTTP stream, 64 B per block | 226.4 | 155.3 | −31.4% |
| HTTPS stream, 64 B per block | 1,618.4 | 1,017.6 | −37.1% |
| Secure WebSocket, 32 B | 5,156 | 3,845 | −25.4% |
| WebSocket, 80 KiB | 790,933 | 529,640 | −33.0% |
| WebSocket, 300 KiB | 3,259,982 | 2,216,797 | −32.0% |
| WebSocket, 513 KiB | 6,237,195 | 4,135,127 | −33.7% |
| Secure WebSocket, 513 KiB | 6,336,364 | 4,225,796 | −33.3% |

The timed cases set a 10 s total timeout and 2 s limits for the header,
first body byte and idle intervals. A successful timed read can borrow
the same two bounded scratch blocks as an ordinary read. An awaited
consumer retains its own input when delivery can suspend. A complete
buffered payload stays in the parser buffer until both the callback and
progress handler accept it.

The server uses the connection's slot in its active list to remove a
session in constant time. It keeps one set of immutable read options per
server, trading a small fixed cost for less state per active request.
The client constructs request inputs directly and drops upload state before
reading the response. With 256 simultaneous GETs suspended in their handlers,
the median live heap per connection across both endpoints went from
10,423 to 9,605 bytes. After all replies it went from 4,092 to 3,784 bytes.
One fewer heap block remained per connection in both states. The probe
sampled after all handlers had paused for 30 ms, then 50 ms after collecting
the responses. Six rounds rotated two reference runs and one updated run.

For small plain TCP responses, a synchronous write can borrow a block and
copy only the unsent suffix if the socket queues the write. This applies
to the built-in response sink for payloads above the string's inline
capacity and up to 1,024 bytes. Custom sinks and builds without RTTI use
the owning interface. Allocation calls per 64 B block fell from 1.035 to
0.050 on HTTP and from 4.067 to 3.066 on HTTPS. TLS callers keep plaintext
stable across retries. A completed TLS write skips the transport coroutine.
The queue still owns unsent ciphertext, and the existing fairness limit
of 64 consecutive immediate writes applies to both transports.

Large, unfragmented WebSocket messages only reserve additional storage
when incoming bytes exhaust the current capacity. When the next doubling
can accommodate the payload, the reader accounts for the wire header too.
If another frame arrives in the same read and would force a tight buffer
to grow again, the reader hands off the completed frame and buffers the
remaining bytes separately. At 64 KiB the change in requested bytes was
only −0.1%. The effect depends on frame size and segmentation.

A separate buffer test varied ten payload sizes, three read sizes, three
initial offsets into the input and seven amounts of trailing data. An
earlier version needed an extra allocation in 203 of the 630 combinations.
The final version matched or reduced both allocation counts and requested
bytes in every combination. Total requested bytes fell from 736,160,664
to 456,570,336 across the test. Some returned strings retained up to eight
extra bytes of capacity after removing the frame header on this platform.
The test checked every payload and the bytes left for the next frame.

Throughput and CPU comparisons rotated two reference runs and one updated
run. Each percentage is the median change against the mean of the paired
references. In twelve rounds with warmed connections, user CPU per 64 B
stream block fell by 8.3% for HTTP and 4.2% for HTTPS. Throughput rose
3.7% and 3.5%, within reference spreads of 4.2% and 4.6%. Median GET latency
changed by −0.4% for HTTP and +0.3% for HTTPS over fifteen rounds. Resident
memory varied more than live heap, especially during concurrent uploads.

Some small benchmarks still varied across runs. The 96 B Base64 decoder
measured −6.0% throughput in one twelve-round Release comparison and −1.7%
in a second, with reference spreads of 4.8% and 7.1%. The isolated decoder
with varied input offsets measured −0.1%. In the final twelve-round
WebSocket check, throughput at 65,535, 65,536 and 65,537 B changed by
−1.1%, −3.6% and −2.4%. User CPU rose 3.1–3.9% at those boundaries.
These results leave a possible local slowdown despite the memory savings.

Further splitting the body reader saved about 0.05% in requested bytes
for a 512 KiB echo and increased binary size. Larger compression scratch
buffers increased CPU use on some random inputs. Both trials were dropped.
Release, LTO, ASan with UBSan, and TSan each passed 300 tests. Two builds
without TLS or compression passed 281 each, covering the scalar fallback
and a build without RTTI. An installed-package consumer also passed.

## Response reading, active connections and large WebSocket frames

The reference was the working tree after the buffered writes and connection
reuse changes below. The two Release builds used Apple Clang 17 on the same
M4 Max. The new allocation and benchmark drivers were compiled against both
sets of headers. Their respective object files were byte-identical.

The client now waits for the response head in its response parser. The
parser retains a scan cursor for split delimiters and starts the header
timeout only when it needs more data. A compressed body keeps its decoder
in the body coroutine, and asynchronous decoding awaits the consumer in the
same loop that produces each output block. The server handles complete
fixed-length requests with the same size and delivery checks as the body
reader. Trailers, decompression and `100 Continue` still use the full reader.

Active connections store their slot in the client's cancellation list.
A release moves at most one other connection and returns reusable sockets
to the idle pool under the same lock. The idle pool stores a pointer per
entry and shares the origin key across all entries.

For a completed small TCP write the server can reuse one finished boolean
task per loop thread. The next write gets its own result if an earlier
caller still holds that task. Queued writes retain the data and the sink
and resume at the first unsent byte. The existing limit of 64 immediate
writes per turn is unchanged.

A complete large WebSocket frame can transfer its backing string to the
message if the buffer holds no trailing frame and would otherwise release
the storage. Excess capacity is capped at one part in 1,024 of the wire
frame. The masked path removes the header and applies the mask in a single
forward pass. The new `ws-large` case checks each echoed payload around the
16-bit length boundary and up to 1 MiB.

### Allocation volume per operation

Each number is the median of six warm runs, alternating build order and
checking every response on loopback. The counter covers ordinary C++ `new`
and `new[]` on both sides, including the application handlers. The unit
is one round trip, except for streaming where it is one output block.
Requested bytes count every allocation, including transient storage.
They do not measure peak live memory or resident pages.

| Workload | Allocation calls | Requested bytes | Change in bytes |
|---|---:|---:|---:|
| HTTP GET 4 B | 17.03 → 16.03 | 8,633 → 7,753 | −10.2% |
| HTTPS GET 4 B | 22.09 → 20.09 | 11,105 → 10,075 | −9.3% |
| HTTP echo 4 KiB | 26.03 → 24.03 | 25,920 → 24,480 | −5.6% |
| HTTPS echo 4 KiB | 31.09 → 28.09 | 40,851 → 35,121 | −14.0% |
| HTTP stream 64 B | 2.020 → 1.035 | 550.4 → 226.4 | −58.9% |
| HTTPS stream 64 B | 4.068 → 4.067 | 1,714.9 → 1,618.4 | −5.6% |
| WebSocket 64 KiB | 20.00 → 18.00 | 462,608 → 331,520 | −28.3% |
| Secure WebSocket 64 KiB | 34.56 → 32.56 | 635,055 → 503,967 | −20.6% |
| WebSocket 512 KiB | 30.00 → 28.00 | 4,135,356 → 3,086,764 | −25.4% |
| Secure WebSocket 512 KiB | 115.75 → 113.75 | 4,231,248 → 3,182,656 | −24.8% |

The 32 B and 4 KiB WebSocket cases stayed within one requested byte of
the reference per round trip. For 512 KiB HTTP and HTTPS echoes the
difference in requested bytes was below 0.05%. An earlier frame growth
experiment added 496 bytes to each small round trip and was discarded.

### Live memory and processing cost

A separate loopback probe opened concurrent GETs and suspended every
server handler before it wrote a response. The sample was taken 30 ms
after all handlers were waiting. It subtracts the process baseline before
the requests and divides by the number of connections. Six rounds used
two reference processes and one candidate in rotating order. The table
shows the median reference midpoint and median candidate in bytes per
connection across both endpoints. Live heap comes from
`malloc_zone_statistics`, resident memory from `mach_task_basic_info`.

| Outstanding GETs | Live heap | Resident growth |
|---|---:|---:|
| 64 | 11,341 → 10,563 | 27,648 → 27,008 |
| 256 | 11,199 → 10,437 | 18,976 → 18,336 |

The change saves roughly one live allocation per pending request. At
256 connections, the same probe measured 4,133 → 4,107 live heap bytes
per connection after completion. Resident memory includes allocator
bookkeeping and previously touched pages. These figures do not predict
a fixed percentage change in service-wide RSS.

For chunked input without callbacks or cancellation, the parser can copy
an entire run into a single exactly sized body. It checks the first size
line and extension, every subsequent line and delimiter, the cumulative
size limit and the terminating zero chunk. Mixed or incomplete bodies
continue through the incremental reader. Trailers always use the existing
validation and byte limits. Earlier versions repeatedly searched for
matching runs, which increased work for alternating chunk sizes. The
selected version checks for a uniform body once.

The following comparisons rotate one candidate and two reference runs.
Each percentage is the median change relative to the mean of the two
references in that round. Spread is the median absolute difference of the
two references divided by their mean. A local macOS probe sampled
`ri_instructions` with `proc_pid_rusage` around each measurement to
distinguish changes in work from scheduling variation.

| Workload | Rounds | Throughput | Reference spread | Instructions per operation |
|---|---:|---:|---:|---:|
| Buffered 8 B chunks | 10 | +86.1% | 6.0% | −60.7% |
| Buffered 8 B chunks, identical extensions | 10 | +267.4% | 4.1% | −74.7% |
| Alternating 7 B and 9 B chunks | 14 | +0.6% | 6.7% | −4.8% |
| 8 B chunks with alternating extensions | 14 | +6.0% | 4.1% | −3.1% |
| Gzip 64 B, asynchronous callback | 6 | +8.1% | 3.0% | −7.8% |
| Zstd 64 B, synchronous callback | 6 | +4.7% | 0.8% | −4.5% |
| HTTP echo 4 KiB | 6 | +2.1% | 1.8% | −1.3% |
| HTTPS echo 4 KiB | 6 | +1.0% | 0.9% | −1.5% |
| HTTP stream 64 B | 6 | +2.7% | 4.0% | −4.5% |
| HTTPS stream 64 B | 6 | −2.3% | 2.4% | −0.5% |

The chunk parser tests use 4,096 chunks per message and exclude network
waits. With LTO, the two uniform workloads also improved (+125.9% and
+273.8% across six rounds). They do not predict the throughput of streams
with callbacks or intermittent reads. On loopback, server and client user
CPU combined fell 8.9% per 64 B HTTP block and 2.6% per 4 KiB HTTP echo.
The 512 KiB HTTP echo changed little (−0.6% throughput against 0.8%
reference spread). Other jobs on the test host caused substantial
variation during the first sweep. The table uses the final build and
includes repeat measurements for the mixed input cases.

Nine longer runs of the 1 MiB WebSocket case showed −1.5% throughput
with 3.3% reference spread. Instructions increased 0.55% while user CPU
fell 1.0%. For 32 and 128 short HTTP fields, instructions fell about 1%
but cycles increased about 2%. The throughput differences (−1.4% and
−1.9%) remained within the corresponding reference spreads. These cases
show why the allocation results should not be extrapolated to every
latency or throughput metric.

Across 232 distinct named workloads, some short samples remained slower.
For example, a GET with 16 mixed query fields showed 2.7% lower throughput
and 2.3% higher total CPU in the five-round run. A 12-round repeat with
four times as many requests per sample showed +0.2% throughput against
1.7% reference spread and 0.5% fewer instructions. A 14-round repeat of
256 KiB stream writes showed −0.8% throughput with 3.1% reference spread.
Separate URL encoding and SSE runs also varied despite byte-identical
Release objects for `common.cpp` and `sse.cpp`. These measurements cover
one machine and cannot exclude small regressions on other workloads.

A separate keep-alive latency check rotated three processes across 15
paired samples of 12,000 requests per process per protocol. Median
paired P99 changes were 0.0% for HTTP and −1.3% for HTTPS, with 3.2%
reference spread in each case.

Release, Release with LTO, ASan with UBSan and TSan passed 296 tests each.
The configuration without TLS or compression passed 277 tests. The
installed package also built and ran the downstream consumer. Additional
checks cover delayed result collection after loop shutdown, mixed-origin
connection reuse, size limits and pipelining, split chunks, and large
masked and unmasked frames with trailing messages.

## Buffered writes, connection reuse and redirects

This comparison starts from the shared input buffer build described below.
Both builds used Release mode on the same Apple M4 Max with Apple Clang 17.
The public headers, transport dependencies, timeout settings and connection
limits were unchanged. The allocation counter below was linked against each
library using the same object file. Six runs alternated the order of the two
builds. The table reports medians across both endpoints, per round trip or
per 64 B streaming block. Requested bytes include allocations already freed
by the time the operation finishes.

| Case | Calls to ordinary C++ allocation operators | Requested bytes | Change in bytes |
|---|---:|---:|---:|
| HTTP GET 4 B | 22.03 → 17.03 | 16,567 → 8,633 | −47.9% |
| HTTPS GET 4 B | 31.03 → 22.09 | 19,779 → 11,105 | −43.9% |
| HTTP echo 512 KiB | 91.00 → 38.00 | 4,101,682 → 3,029,418 | −26.1% |
| HTTPS echo 512 KiB | 381.25 → 124.76 | 6,282,228 → 3,093,130 | −50.8% |
| HTTP stream 64 B | 2.036 → 2.020 | 592 → 550 | −6.9% |
| HTTPS stream 64 B | 6.074 → 4.068 | 2,376 → 1,715 | −27.8% |
| WebSocket 32 B | 20.03 → 12.03 | 5,451 → 2,838 | −47.9% |
| WebSocket 4 KiB | 21.03 → 12.03 | 25,803 → 19,078 | −26.1% |
| Secure WebSocket 32 B | 28.03 → 16.09 | 7,923 → 5,157 | −34.9% |
| Secure WebSocket 4 KiB | 29.03 → 17.09 | 44,535 → 25,631 | −42.4% |

WebSocket reads and data sends forward the channel task directly. The
channel takes ownership of outgoing data before suspension. A disconnected
channel and a synchronous exception from a custom channel still produce
their original results through the task.

The client holds one set of request inputs through queueing, retries and
redirects. Opening a new connection allocates the coroutine that negotiates
a proxy or TLS. Idle leases skip that allocation. Each redirect releases the
previous response before sending another request. A loopback probe warmed a
single HTTP connection with ten GETs, then followed twelve 307 responses with
512 KiB bodies. The last handler waited while the probe sampled both endpoints
before returning a short success response. Over twelve alternating runs per
build, median live heap growth at that point fell from 6,470 to 55 KiB and
resident growth from 7,632 to 1,400 KiB.

A queued write now keeps the owner of its byte ranges suspended until the
transport's write callback runs. A timeout or close records the error and cancels
the socket. Resuming at the callback lets a plain TCP upload reuse one write
request across 64 KiB blocks, while file responses refill a single 256 KiB
buffer. The 64 KiB upload progress cadence and the aggregate deadline for
response bodies and WebSocket payloads are unchanged. On plain TCP, medium
HTTP bodies can share a write with the header as a separate range. A partial
write advances across both ranges. Chunked streams use three ranges only for
blocks of at least 16 KiB, which already go through the write queue.
The response stream also reuses a completed write request on its socket
loop. Each outstanding write keeps the stream sink alive even if the
producer returns early. Synchronous writes skip that extra reference.
The lifetime guarantee costs 16 requested bytes per block compared with
an intermediate build that reused the request without holding a reference
to the sink.

TLS reuses the two existing 32 KiB input blocks for short-lived plaintext.
Each block stays exclusively owned until released. An awaited body callback
or a busy pool can still use an independent allocation. The write path can
send encrypted records directly from the memory BIO during a synchronous
socket write. A queued write copies the unsent bytes into owned storage.

After bursts of remote callbacks, the first version increased live heap
from 4.09 to 4.12 KiB per idle HTTP connection in a 14-round check with
256 connections. The loop now swaps vectors of callbacks and drops batches
that have grown beyond 4 KiB of capacity. Callbacks run in order outside
the queue lock. Six rounds after this queue change gave these medians in KiB
per idle connection, including both endpoints. Resident changes use the
difference from the process baseline before the client was created.

| 256 idle connections | Live heap | Resident growth |
|---|---:|---:|
| HTTP after a small GET | 4.09 → 4.07 | 25.4 → 19.8 |
| HTTP after a 24 KiB echo | 3.82 → 3.80 | 180.2 → 144.1 |
| HTTPS after a small GET | 83.27 → 83.13 | 205.0 → 197.3 |

An early five-round check of `memory-stream` showed 13.3% higher resident
memory during sixteen concurrent uploads. In a separate 18-round repeat
at 16 and 64 concurrent uploads the paired differences were −3.1% and
−2.9%, within the reference spreads of 5.4% and 3.8%. After the queue change
the 16-upload case measured 3.44 → 3.44 MiB of live heap and 7.16 → 7.06
MiB resident over six rounds. Each upload carried 4 MiB. In 30 rounds
of `memory-capacity`, string capacities matched for every tested size.
Median peak resident memory went from 10.55 to 10.30 MiB.

Two Release sweeps each covered 201 measurements. The second sweep included
the stream lifetime guard, SSE field parsing and vector tail changes.
Follow-up runs checked lazy stream lifetime retention, exact vector block
sizes, incremental encoding and URL resolution. The table uses the second
sweep for concurrent GETs and files, and the final rerun for the other
rows. Each of six rounds used two reference runs. Each change is
the median of the ratios to that round's mean reference. CPU is process
time per operation across both endpoints. Combined CPU adds user and
system time before comparing. Small throughput differences within the
reference spread should be treated as inconclusive.

| Workload | Throughput | Reference spread | User CPU | Combined CPU |
|---|---:|---:|---:|---:|
| Keep-alive GET | +1.8% | 0.5% | −7.4% | −2.1% |
| GET, 8 connections | +2.4% | 0.4% | −12.0% | −1.3% |
| GET, 64 connections | −0.2% | 1.4% | −9.3% | +1.3% |
| HTTP echo 512 KiB | +13.4% | 1.7% | −31.0% | −18.0% |
| HTTPS echo 512 KiB | +8.8% | 0.5% | −10.6% | −7.6% |
| WebSocket 32 B | +1.0% | 1.4% | −10.0% | −3.7% |
| WebSocket 4 KiB | +1.3% | 1.3% | −13.5% | −4.9% |
| HTTP stream 32 B | −1.1% | 1.6% | −1.9% | +1.6% |
| HTTP stream 16 KiB | +14.1% | 3.7% | −22.1% | −16.7% |
| HTTP stream 64 KiB | +15.0% | 1.8% | −19.8% | −12.8% |
| HTTP stream 256 KiB | +18.3% | 2.8% | −22.8% | −14.4% |
| Static file 1 KiB | −0.4% | 1.2% | −1.6% | +0.4% |
| Static file 1 MiB | +2.4% | 0.5% | −6.0% | −1.8% |

The HTTPS and larger streaming cases used separate byte-checking probes.
The HTTPS probe sent 150 requests per sample with automatic compression
disabled. The large streaming probe sent ten 8 MiB responses per sample,
including verification of the received payload. The 4 KiB HTTP echo probe
measured 5.4% more system CPU and 5.2% less user CPU. Combined CPU rose
1.8% and throughput changed by −2.5% with a reference spread of 0.6%.
A 14-round repeat with 4,000 requests per sample measured +0.2% throughput
with 0.9% spread. System CPU still rose 3.7%, user CPU fell 7.6% and
combined CPU fell 0.5% with 1.4% spread.
The 64-connection GET case used 4.0% more system CPU. Its combined CPU
increase matched the 1.3% spread between the two references.

Separate byte-checking executables tested small HTTP streams for 14 rounds.
With 32 B blocks, throughput changed by +1.8% with 2.3% spread and combined
CPU by −2.1% with 2.6% spread. Neither this result nor the 32 B row above
establishes a clear speedup. For 64 B blocks, the first short probe measured
−1.8% throughput. At 50 responses of 2,048 blocks per sample the repeat
measured +2.1% throughput and −2.5% combined CPU.

In a separate burst test, one asynchronous client submitted 8, 64 or 256
GETs per batch for 16,384 requests per sample after warmup. Throughput
increased by 2.5%, 4.3% and 3.7% over the starting build. Comparing only the
last queue change against its immediate predecessor in five rounds yielded
+0.2%, +1.4% and −1.9% with reference spreads of 3.6%, 2.3% and 3.0%.
The reduction in retained heap motivated keeping that change.

Across twelve paired batches per case, P99 latency changes for HTTP,
HTTPS and HTTPS with gzip were −5.4%, −5.2% and −1.3%, all within their
respective reference spreads. Five LTO rounds measured 16.7% higher
throughput for the 512 KiB echo and 2.8% for eight concurrent connections.

The incremental Base64 encoder now handles one or two output quartets
directly even when the first starts in the previous input. On ARM64, a
suffix of six to fifteen triples or quartets can reuse the vector loop
after a full block.
The overlapping load and store end at the last complete group. Invalid
quartets still take the scalar path from the first unprocessed group, and
a padded final quartet stays outside the vector loop. SSE recognizes
`data:` and a bare `data` field before scanning for other field names.

Each `base64-feeds` sample verifies the encoded result of a 32,017-byte
input. Twelve paired rounds at scale 4 gave the following throughput
changes. The Release and LTO columns compare against their own baselines.

| Bytes per update | Release | LTO |
|---|---:|---:|
| 1 | +4.3% | −1.4% |
| 2 | +49.5% | +52.5% |
| 3 | +50.2% | +34.9% |
| 4 | +27.7% | +27.0% |
| 7 | +19.8% | +19.6% |

Sixteen longer LTO rounds at scale 6 measured −0.6% for single bytes
with a reference spread of 0.8%. For 2, 3, 4 and 7 B the corresponding
changes were +50.3%, +35.4%, +28.9% and +19.3%.
In `base64-sizes`, the first six rounds at scale 2 showed slower decoding
of 48 and 51 B. Twelve Release rounds at scale 4 measured +0.7% and +1.2%
with spreads of 4.6% and 5.7%. For 75, 93 and 127 B, encoding improved
by 16.8%, 33.8% and 14.0%. Decoding improved by 12.2%, 26.7% and 12.8%.

An additional deterministic check used 1,024 binary inputs of lengths
0 through 1,023, fourteen feed lengths and 96 single-byte substitutions
per nonempty encoded value. Both builds produced the same rolling checksum
over 1,357,537 results, including incremental output and decoder diagnostics.

Absolute URL parsing now checks for userinfo while locating the end of
the authority. The twelve-round Release comparison for an HTTPS URL with
an explicit port changed from −3.1% to +1.4% relative to the starting
build. The latter is within the 2.5% reference spread.

Release, LTO, ASan with UBSan, and TSan each passed 292 tests. The scalar
build without TLS or compression passed 273. Coverage includes forced
backpressure, partial writes across buffers, cancellation and timeouts,
concurrent TLS record lifetimes, redirect chains, callback queue ordering,
early producer return, WebSocket channel exceptions, Base64 carry lengths,
vector tails and SSE field splits. The installed package consumer also ran.

## Shared input buffers and stream writes

Build the allocation counter separately so that replacing the ordinary C++
allocation operators cannot affect the timing executable.

```sh
cmake --build build-bench --target chhttp_allocations
build-bench/chhttp_allocations
build-bench/chhttp_allocations /path/to/test-certificate
```

The certificate directory follows the same rules as `memory-tls`. For a
comparison with an older library, link the same counter against both builds.
The counter warms each case, verifies the returned bytes and reports the
number of calls to ordinary `new` and `new[]` and the sum of their requested
sizes. It excludes direct C allocations, aligned allocation operators,
kernel buffers and stack space. The sums count short-lived allocations
each time they occur. Use the idle and in-flight memory tests for retained
heap and resident memory.

The reference is the retained build from the idle connection round below.
Both Release builds ran on an Apple M4 Max with Apple Clang 17, OpenSSL 3.6.1
and the [earlier transport][previous-transport]. Six paired runs alternated execution order using the same
counter object file. Values are medians for both endpoints per round trip,
except for streams, which report per block across 2,048 blocks per response.

| Case | Allocation calls | Requested bytes | Change in bytes |
|---|---:|---:|---:|
| GET 4 B | 26.03 → 22.03 | 82,998 → 16,566 | −80.0% |
| Echo 512 KiB | 169.40 → 91.00 | 5,291,769 → 4,101,682 | −22.5% |
| Stream 64 B | 4.55 → 2.04 | 18,087 → 592 | −96.7% |
| WebSocket 32 B | 22.03 → 20.03 | 71,339 → 5,451 | −92.4% |
| WebSocket 4 KiB | 23.03 → 21.03 | 91,691 → 25,803 | −71.9% |
| HTTPS GET 4 B | 35.03 → 31.03 | 85,938 → 19,778 | −77.0% |
| HTTPS echo 512 KiB | 427.47 → 381.25 | 7,723,709 → 6,282,228 | −18.7% |
| TLS stream 64 B | 7.57 → 6.07 | 18,850 → 2,376 | −87.4% |
| Secure WebSocket 32 B | 30.03 → 28.03 | 73,443 → 7,923 | −89.2% |
| Secure WebSocket 4 KiB | 31.03 → 29.03 | 110,055 → 44,535 | −59.5% |

I/O loops share two 32 KiB input blocks per library instance. During a
read callback, HTTP and WebSocket readers can copy into their parser
buffer, deliver synchronous body data or feed TLS ciphertext. If both
blocks are busy, or the consumer needs the bytes after the callback,
the transport immediately allocates an owned block. The server keeps its
header scan cursor in the session. A trial with a separate header task
raised the live heap per idle connection from 4.34 to 4.46 KiB and was
discarded.

A trial with one block on each loop's stack increased resident memory by
16 KiB per newly created client and 32 KiB after a 24 KiB response with
64 independent client runtimes. With shared blocks, twelve paired rounds
measured 42.63 → 43.00 KiB per newly created client, 74.50 → 73.25 KiB
after small responses and 103.88 → 102.88 KiB after 24 KiB responses.
Before any requests, live heap stayed at 6.44 KiB per client. The
separate response capacity test measured a median peak of 12.35 → 11.90
MiB over eighteen rounds, within the reference spread of 9.4%.

Plain TCP stream writes on the owning loop share the transport's write
awaiter for blocks up to 64 KiB. Small writes use the existing synchronous
probe and queued writes retain their bytes. Large producer writes still
split into bounded blocks. A complete buffered chunk can be appended
directly after the cumulative size check when there are no delivery,
progress or cancellation callbacks, request deadline or idle timeout.
In this build the body reader's coroutine frame grew from 1,456 to 1,880
bytes while eliminating nested read tasks on common paths. Combining the fixed
and chunked delivery loops saved 72 bytes per reader frame in a trial but
lowered buffered chunk throughput by 15.7% and 9.3% in ten paired rounds.
The separate loops were retained.

The WebSocket reader now creates the task that holds the close status
only when it receives a close frame. This reduced its regular read frame
from 632 to 520 bytes at the cost of one extra task during peer close.
Combining all partial-frame waits in a single loop reduced frame size
further in a trial but reduced throughput for buffered frames.

For an already buffered run of equal-size fragments, the reader checks
the encoded lengths and continuation tags before reserving space for a
complete message. It still parses each frame and applies its own mask.
For 1,000 buffered 4 KiB messages with 16 fragments, ordinary allocations
fell from 6 to 2 per message and requested bytes from 8,816 to 4,624.
With 64 fragments the changes were 8 to 2 and 9,776 to 4,624 bytes.
An incomplete run, a control frame or a size change leaves allocation
to the incremental reader.

The initial WebSocket changes left buffered 16-fragment reads 3.5%
slower in 36 independent paired rounds. Four more mask implementations
did not resolve that difference. Reserving for the complete message
improved 16-fragment reads by 29.6% over the original reference in ten
paired rounds. The 2, 4, 8, 15, 16, 17, 32 and 64 fragment cases used
roughly 4 KiB total per message. Throughput gains ranged from 13.3% to
43.2%, with the candidate ahead in all 80 pairs.

The JSON writer emits groups of four literals and short escapes using a
two-byte lookup per input byte. Each subsequent store replaces any unused
padding from the previous literal. The tail, long Unicode escapes and
inputs that at least double in size use the original scalar loop. Applying
the grouped path unconditionally to 16 KiB of newlines had cost 7.4% in
six paired trials. The tests exercise every short escape position in a
group and every possible byte value across the 16 KiB boundary.

Six paired rounds with 256 idle loopback connections gave the following
results per connection, including both endpoints. Each round rotated one
candidate run and two reference runs. Changes are median differences
relative to the mean of the two references in each round. The last column
shows the median absolute difference between references relative to that
same mean. Resident memory is measured as the increase over the process
footprint before opening the connections.

| Case | Live heap KiB | Live heap change | Resident change | Resident reference spread |
|---|---:|---:|---:|---:|
| Small GET | 4.345 → 4.090 | −5.9% | −1.3% | 0.4% |
| After 24 KiB POST and response | 4.070 → 3.820 | −6.0% | −2.7% | 1.3% |
| Small HTTPS GET | 83.890 → 83.270 | −0.7% | −0.9% | 3.7% |

During 16 simultaneous 4 MiB uploads, live heap changed by −2.3% and
resident memory by −2.0%. The reference spreads were 3.9% and 1.6%.

The shared-buffer sweep covered 201 named measurements in the benchmark
executable and another 36 in HTTP and TLS probes. It prompted the
JSON and WebSocket changes above. The table uses eight paired rounds,
at scale 3 in memory, scale 1 for keep-alive requests and 32 B blocks,
and scale 2 for WebSocket round trips and 64 B blocks. CPU is time per operation,
including both endpoints for network cases and system time in the total.

| Case | Throughput | Reference spread | User CPU | Total CPU | Total CPU reference spread |
|---|---:|---:|---:|---:|---:|
| Buffered 8 B chunks | +43.7% | 5.0% | −27.9% | −27.9% | 7.4% |
| Buffered 8 B chunks with extensions | +13.9% | 2.4% | −11.7% | −11.7% | 0.0% |
| Escaped JSON, 256 B | +11.5% | 3.7% | −10.5% | −10.5% | 3.6% |
| Escaped JSON, 16 KiB | +14.7% | 0.8% | −12.8% | −12.8% | 0.3% |
| WebSocket ASCII, 256 B | +1.1% | 4.3% | −0.9% | −0.9% | 4.5% |
| WebSocket UTF-8, 256 B | −2.2% | 2.7% | +2.1% | +2.1% | 2.8% |
| Keep-alive requests | +0.5% | 2.8% | −3.3% | −1.5% | 3.4% |
| HTTP stream, 32 B blocks | +6.3% | 19.1% | −23.0% | −0.2% | 4.4% |
| WebSocket round trip, 32 B | +17.9% | 28.6% | −9.8% | −9.8% | 21.9% |
| WebSocket round trip, 4 KiB | +7.8% | 48.6% | −10.7% | −13.6% | 30.5% |
| HTTP stream, 64 B blocks | +7.1% | 17.2% | −22.9% | +3.0% | 4.7% |
| TLS stream, 64 B blocks | −2.2% | 9.0% | −2.9% | +2.0% | 5.8% |

The CPU counters are rounded to 0.001 microseconds per operation in
the timing harness. This limits precision for parsing. ThinLTO saw
throughput gains of 25.3% and 16.1% on the two chunk inputs in six
rounds. With eighteen paired latency samples, P99 changed by −1.0% for
HTTP, −11.4% for HTTPS and −17.1% for HTTPS with gzip. Reference spreads
were 6.1%, 55.2% and 39.4% respectively. The wide variation across runs
on the shared host precludes a conclusion about tail latency.

With 32 B TCP stream blocks, user CPU fell 23.0% but system CPU rose
4.0%. Total CPU fell 0.2% against a reference spread of 4.4%. There is
no clear end-to-end stream speedup. In six rounds with four or sixteen
independent pairs of client and server loops, throughput for 32 B and
64 KiB responses changed by +2.1% to +21.1%, all inside reference spreads.
Total CPU per request ranged from −6.8% to +1.0% across the four cases.

Before the final fragment change, while other builds were running on
the host, buffered 512 KiB echo throughput fell 10.8% in the first pass.
Twelve longer paired runs at
scale 3 measured +4.6% with a reference spread of 16.4%. The 32 B and
4 KiB WebSocket round trips measured +2.3% and +0.01% in the same
repeat, with respective spreads of 33.7% and 23.6%. A separate JSON
probe verified all output for 21 combinations of size and escape density.
In ten rounds, 16 KiB inputs with randomly placed newlines gained 30.5%
to 72.9%. A block of just newlines measured +1.0%, and one containing
a six-byte Unicode escape every seventh byte measured −0.6%.

On the final build, an 18-round repeat of the writer and binary frame
tests measured +6.1% for 32 B plain JSON and −1.2% for empty WebSocket
frames, with spreads of 15.8% and 4.4%. Both initially fell outside
the reference spread. An independent 18-round executable measured
+1.0% for 51 B Base64 decoding, −0.2% for empty CR-delimited SSE events,
+4.0% for 256 B UTF-8 WebSocket frames and +27.5% for 16 fragments.
In ThinLTO, 256 B UTF-8 frames measured −2.4% over 18 short rounds
with 1.7% spread. Twelve longer rounds measured +1.0% with 6.8% spread.
Any small change in this case remains uncertain.

Release, ThinLTO and ASan with UBSan each passed 286 tests. The scalar
build without TLS or compression passed 267. The 25 targeted TSan tests
included four simultaneous callbacks on independent loops, cancellation,
consumer suspension and partial writes. All 4,096 seeded multipart cases
matched the previous build. The installed package consumer built and ran.
The static Release archive grew by 38,152 bytes. Local comparison data
are under `build-bench/perf-read/`. The shared-buffer sweep and repeats use
`current-*.json` and `repeat-*.json`. The HTTP memory, latency and stream
results use `shipped-*.json`. After the last WebSocket-only change the
allocation, frame, JSON, chunk parsing and WebSocket round-trip tests
were repeated in `delivered-*.json` and `delivered-fragcount.log`.

## Idle connections and buffered bodies

The reference is the retained build from the TLS streaming round below. Both
versions ran the same benchmark driver on an Apple M4 Max with Apple Clang 17,
OpenSSL 3.6.1 and the [earlier transport][previous-transport]. Each of six rounds rotated one candidate and
two reference runs. The table shows median incremental live heap per loopback
connection, including both endpoints. The last column reports the paired
change in the process resident memory increment. It includes memory kept by
the allocator after live objects are freed.

| Workload | Connections | Reference KiB | Updated KiB | Live heap | Resident |
|---|---:|---:|---:|---:|---:|
| Small HTTP GET | 64 | 6.39 | 4.60 | −28.0% | −7.9% |
| Small HTTP GET | 256 | 6.13 | 4.35 | −29.1% | −9.3% |
| HTTP after 24 KiB POST and response | 64 | 62.10 | 4.32 | −93.0% | −0.7% |
| HTTP after 24 KiB POST and response | 256 | 61.85 | 4.07 | −93.4% | −1.0% |
| Small HTTPS GET | 64 | 198.88 | 85.35 | −57.1% | −14.1% |
| Small HTTPS GET | 256 | 197.43 | 83.90 | −57.5% | −13.9% |

The 1.0% change in resident memory after 256 large POSTs was smaller than
the 3.6% spread between reference runs. With 16 concurrent 4 MiB streaming
uploads, live heap and resident memory during transfer changed by +3.1%
and −3.0%, both within the reference spread.

The server waits for a head view and parses it into the session's request.
Plain HTTP and WebSocket readers can wait directly on a pending TCP read.
An allocation probe counted 29.05 → 26.04 C++ allocations and 84,971 → 83,003
requested bytes per short GET round trip. WebSocket text round trips went
from 24.03 to 22.03 allocations at 32 B and from 24.93 to 23.03 at 4 KiB,
saving about 700 requested bytes in both cases.

The socket owns the HTTP parser buffer across leases. After 250 ms of
inactivity it can release empty storage larger than 4 KiB and ask OpenSSL
to [free unused record buffers](https://docs.openssl.org/3.6/man3/SSL_alloc_buffers/).
The read timeout stays active. Incoming data or checkout from the pool
cancels cleanup. The reader copies plaintext out of a temporary record
buffer before any TLS output flush can suspend. An experiment enabling
[automatic buffer release](https://docs.openssl.org/3.6/man3/SSL_CTX_set_mode/)
on every record raised user CPU for 64 B TLS streaming by 13% in five rounds.
The idle timer avoids that repeated allocation cost on active streams.

For fixed-length buffered bodies, the reader halves the known length until
it reaches a bounded initial reservation of at most 64 KiB, unless more data
has already arrived. It requests the final length when the next doubling
would reach it. With libc++, 65, 300 and 513 KiB responses retained 66,567,
307,207 and 525,319 bytes of string capacity, down from 131,087, 524,351
and 1,048,703.
Other standard libraries can round reservations differently.

A 32-round in-process probe delivered 32,500 bytes followed by 32 KiB blocks.
Reserving just the final length on the last growth still copied 981,968 bytes
of existing data across the growth steps for 513 KiB. Adjusting the starting
capacity cut this to 490,448 bytes and reduced assembly time by 29.5%. For
300 KiB the corresponding figures were 457,948 → 228,572 bytes and −25.6%.
These timings isolate body delivery. Socket waits are excluded. A trial using
unconditional halving incurred an extra allocation at 65,537 bytes and took
71.5% longer there. Keeping the original reservation close to the boundary
avoided that allocation and held the time change to 0.4% in the repeat.

Two Base64 trials accelerated two-byte feeds and slowed one-byte feeds by
25.7% and 18.4%. Both were discarded. The Release objects for
`streaming_body.cpp`, `common.cpp` and `sse.cpp` match the reference byte for byte.

Two intermittent WebSocket connection failures prompted a scheduling check.
In a local probe that allowed TCP connect to finish before registering its
awaiter, all 12 plain and 12 TLS attempts failed at TCP option setup on the
calling thread. Starting on the owning loop passed all 24. The original
failures did not record an error code, so the exact cause is unconfirmed.

The Release sweep covered 201 measurements. In four rounds all throughput
drops among the 14 network measurements were within the corresponding
reference spread. User CPU per request fell by 6.1% at 64 connections.
Across 18 paired batches, P99 changed by +0.3% for HTTP, −0.3% for TLS
and −1.0% for TLS with gzip. Reference spreads were 5.8%, 2.6% and 4.5%.

In eight rounds on loopback, a 300 KiB GET used 8.5% less user CPU and a
513 KiB GET used 13.8% less. The corresponding throughput increases were
6.4% and 11.4%. In a busier 12-round repeat the CPU reductions persisted
at 9.2% and 11.9%, while the throughput spread between reference runs
exceeded 20% for both sizes. At 96 and 128 KiB the repeats did not resolve
a throughput difference. Use the CPU and allocation results when evaluating
these changes on a shared machine.

Two runs on a busy host showed slower small TLS GETs. To check the effect of
scheduling, a separate probe kept three processes connected and rotated
500-request batches across six sets of processes. Over 72 rounds, the 4 B,
64 B and 4 KiB cases were slower in 37 rounds each. Median throughput changes
were −2.7%, −0.8% and −0.9% with 20–28% reference spread. This leaves small
throughput differences unresolved.

The last change restores the socket's loop when a streaming response producer
finishes on another executor. A regression test switches executors and
verifies loop affinity and connection reuse. The memory and allocation
measurements above include this change. The table summarizes eight further
rounds on this build. The 64-connection test ran 240,000 requests per run.

| Workload | Throughput | Reference spread | User CPU per operation | Reference spread |
|---|---:|---:|---:|---:|
| HTTP over 64 connections | +3.5% | 2.9% | −3.2% | 1.3% |
| GET with 16 mixed query fields | +1.0% | 6.6% | −6.8% | 3.1% |
| GET 300 KiB | +12.6% | 10.3% | −11.0% | 5.4% |
| GET 513 KiB | +12.5% | 4.7% | −12.2% | 2.3% |
| TLS stream, 64 B blocks | +3.2% | 1.9% | −6.6% | 3.4% |
| WebSocket round trip 32 B | −3.4% | 6.5% | −4.5% | 5.3% |
| WebSocket round trip 4 KiB | +3.1% | 6.7% | −3.6% | 4.7% |

The three small TLS GETs changed direction in this repeat, all within the
reference spread. A 512 KiB TLS GET measured −7.5% with 16.5% reference
spread. Under heavier system load, the last 18-batch P99 comparison gave
+3.0%, −10.2% and +3.6% for HTTP, TLS and TLS with gzip. The corresponding
reference spreads reached 55.4%, 58.0% and 44.5%. These results cannot
establish a tail latency improvement or exclude a small regression.

The 6 B mixed URL encoding case changed from −9.1% in a short run to +0.2%
in 12 longer rounds with 3.9% reference spread. Changes that fluctuated
between runs or improved one input size at a reproducible cost to another
did not justify further specialization.

Release, ThinLTO and ASan+UBSan each passed 281 tests. The scalar build
without TLS or compression passed 262 tests. The 18 targeted TSan checks
covered idle cleanup, TLS reuse, write timeouts and WebSockets. The package
consumer ran successfully and 4,096 multipart cases matched the reference.

## TLS streaming, multipart input and WebSocket frames

This comparison starts from the retained working tree of the preceding round.
Both builds use Apple Clang 17 on an Apple M4 Max with OpenSSL 3.6.1 and
compression enabled. A paired measurement rotates the candidate with two runs
of the same reference executable. User CPU is reported per operation.

In ten paired rounds, parsing 16 streamed multipart parts of 64 KiB increased
throughput by 25.4% and reduced user CPU per form by 20.1%. The throughput and
CPU reference spreads were 2.2% and 2.3%. With 1 KiB feeds, lowering the
threshold from 2 KiB to 1 KiB increased binary-form throughput by 8.6% and
newline-heavy form throughput by 3.6%.

For 64 B streamed TLS blocks, throughput increased by 5.8% and user CPU fell by
10.9%. The corresponding reference spreads were 2.8% and 2.9%. The allocation
probe measured roughly two fewer C++ allocations per 64 B block. WebSocket
round trips saved two allocations at 32 B and one allocation at 4 KiB.

Small streamed TLS blocks can borrow ciphertext from the OpenSSL output BIO
for one synchronous write. A short write drains the sent bytes from the BIO,
and the queued write owns the unread suffix. The probe counts against the
existing per-connection write budget. [OpenSSL memory BIO](https://docs.openssl.org/3.6/man3/BIO_s_mem/)

The multipart parser reads large feeds directly when the buffered tail cannot
start a delimiter. It copies outgoing data into owned events and buffers
partial boundaries and headers. The WebSocket writer prepends the frame header
inside the payload string when there is enough capacity.

The unrestricted TLS probe reduced the ordinary 4 B HTTPS response rate by
4.8% in one eight-round comparison. The retained probe handles small streamed
blocks. A 512 B multipart borrowing threshold raised user CPU by 5.4% for
newline-heavy 512 B feeds in a separate trial. The 1 KiB threshold improved
both binary and newline-heavy 1 KiB feeds. A stack-owned waiter eliminated one
heap allocation per blocked task and reduced the buffered 8 B ASCII WebSocket
rate by 29% in a six-round isolation run. That trial was discarded.
The final transport stores the probe state in the pending-write offset. The
loopback allocation probe matched the reference counts and requested bytes for
both short and long GET targets.

Two SSE trials were discarded. A specialized empty write and a parser change
together reduced empty-write throughput by 5.9% in nine rounds. The parser
change alone reduced throughput for several 31 B fragment cases in a separate
ten-round trial. In the retained build, the longer comparison put the
256 B fragmented LF, CR and CRLF cases within reference variation.

The regression tests exercise WebSocket length transitions, small TLS writes
that enter the socket queue, and a multipart delimiter split after its first CR.
A seeded differential probe matched every event, data fragment and error across
4,096 multipart inputs. Release, LTO and ASan+UBSan each passed 278 tests. The
scalar build with TLS and compression disabled passed 260, and the installed
package consumer ran successfully.

The Release sweep covers 201 throughput measurements. The paired P99 changes
were +1.1% for HTTP, -0.4% for TLS and -0.5% for TLS with gzip. Their reference
spreads were 10.2%, 6.5% and 5.6%. The live heap per idle connection measured
6.39 KiB at 64 connections and 6.13 KiB at 256 on both builds. The live heap
change for sixteen simultaneous 4 MiB uploads was -0.8% with a 1.6% reference
spread.

In the 12-round follow-up, the small buffered multipart case changed by -1.7%
with a 1.8% throughput spread. The WebSocket 8 B UTF-8 case changed by +0.4%
with a 1.7% spread. The rebuilt reference and retained objects for `common.cpp`,
`sse.cpp` and the benchmark driver match byte for byte.

The full LTO benchmark's 128-by-16 B request-header case measured -2.5% with a
1.6% reference spread. The same input in a separately linked, header-only LTO
probe measured +0.4% with a 2.2% spread. An extra field-name check improved the
128-field case by 4.0% against the retained build and slowed the Host-only case
by 3.1%. That trial was discarded.

The source snapshot, paired measurements and verification logs are in
`build-bench/perf-io-next/`. The `retained-*.json` files contain the closing
comparisons, with additional isolation and regression runs alongside them.

## HTTP body delivery, coroutine I/O and multipart parsing

The reference is `0a5a6c9`. The Release builds use the same benchmark source,
Apple Clang 17, OpenSSL and all four compression formats on an Apple M4 Max.
The full comparison covers 201 throughput measurements. Focused repeats use
twelve batches with two reference executions in each batch. The network cases
include CPU time from both endpoints.

| Workload | Paired throughput | Paired user CPU per operation |
|---|---:|---:|
| HTTP gzip, 64 B buffered | +237.7% | -64.9% |
| HTTP gzip, 64 B synchronous callback | +291.0% | -69.1% |
| HTTP gzip, 64 B awaited callback | +66.1% | -35.9% |
| HTTP gzip, 64 KiB synchronous callback | +14.8% | -10.6% |
| Parse 16 escaped query fields | +5.2% | -4.9% |
| Parse 16 buffered multipart fields of 256 B | +14.2% | -12.5% |
| Parse 16 streamed multipart fields of 256 B | +7.3% | -6.8% |
| 64 concurrent connections | +6.1% | -5.4% |
| Serve a 1 KiB file | +0.5% | -12.5% |

The baseline throughput spread was 7.6% for 64 connections and 4.6% for the
1 KiB file. The user CPU spreads were 0.7% and 3.1%, respectively. The first
seven rows use the eight-batch retained-build comparison. A loopback allocation
probe measured 34.0 to 29.0 C++ allocations per short GET and 38.0 to 32.0 for a
GET with a 256 B target.

In the retained build, live heap per idle connection was 6.42 to 6.39 KiB at
64 connections and 6.16 to 6.14 KiB at 256. The corresponding resident memory
increments fell by 9.0% and 9.5%. For sixteen simultaneous 4 MiB uploads, live
heap changed by -1.3% and RSS by +0.9%, with reference spreads of 5.4% and 5.5%.

Retained-build P99 changes over 18 batches were +1.3% for HTTP, +32.5% for TLS
and +5.2% for TLS with gzip. Reference spreads were 5.3%, 50.9% and 24.8%. An
earlier 24-batch run gave +2.2%, +4.4% and -3.4%, respectively. The TLS tail
measurements showed substantial scheduling variation between reference runs.

A complete fixed-length body can be delivered directly from the receive buffer.
The compressed reader passes each decoded block to the selected consumer,
maintaining the 32 KiB limit for callbacks and retaining input while an awaited
callback is suspended. Synchronous decompression uses stack storage for its
output block. Finished codec frames skip the final empty feed.

An in-flight task owns the TCP read, worker dispatch and filesystem completion
state through resumption. The last file read closes its descriptor in the
existing filesystem job. Literal routes use a sorted index over registered
paths, with the first registration taking precedence. Small multipart heads
reserve space for their fields, and quoted parameter scanning skips runs of
ordinary bytes. Short escaped query fields are decoded before allocating their
returned strings.

In a separate trial, prefetching single-page files increased warm 1 KiB file
throughput by 11.9%. It delayed sending the head until the first disk read
completed. Another trial sped up tiny SSE events and reduced 256 B LF and CR
batch throughput by 6.8% and 4.1%. Both trials were discarded. A different CRLF
search in the HTTP parser gave gains within baseline variation. A later
request-target trial changed the resolved relative URL rate by -0.2% with a
1.1% reference spread, and the nine-field request rate by -0.9% with a 4.0%
spread.

Release, LTO and ASan+UBSan each passed 277 tests. The scalar build with TLS and
compression disabled passed its 260 applicable tests. The installed CMake
package consumer completed successfully. Seeded differential probes matched
50,000 HTTP heads and 100,000 URL input pairs, including differences in URL
ownership, fragments, dot segments and bracketed hosts. The codec probe
matched the encoded and decoded bytes and expansion limits on both sides of
the 32 KiB block boundary.

Raw batches and comparison logs are in `build-bench/perf-0a5a6c9/`. The full
sweep is in `final-network.json`, `final-micro.json` and `final-matrix.json`.
The retained build was checked in `retained-throughput.json`, with separately
recorded latency, connection memory and allocation measurements.
The final writer repeat in `retained-writers-recheck.json` measured -0.3% for
formatting 256 B SSE events and -1.1% for writing them, with reference spreads
of 1.5% and 2.4%.

## URL resolution, HTTP headers and buffered compression

The reference is commit `02babb5`. Both Release executables link the same benchmark
object on an Apple M4 Max with Apple Clang 17, TLS and compression enabled, and LTO
disabled. The main suite used six alternating rounds at scale 2. Header, encoding and
compression size sweeps used seven rounds at scale 3. Each row compares the two medians.
Header counts in the size sweep exclude the required Host field. Buffered codec timings
include checking the produced bytes.

| Workload | Baseline ops/s | Final ops/s | Throughput | User CPU/op |
|---|---:|---:|---:|---:|
| Resolve an origin-form reference | 4,375,090 | 14,100,970 | +222.3% | -68.9% |
| Resolve a relative path with a dot segment | 3,677,512 | 9,591,634 | +160.8% | -61.7% |
| Parse an absolute HTTPS URL | 16,802,965 | 20,230,728 | +20.4% | -16.8% |
| Percent-encode 256 B of binary input | 2,129,782 | 2,720,393 | +27.7% | -21.7% |
| Parse a complete nine-field request | 1,293,598 | 1,354,794 | +4.7% | -4.5% |
| Parse a Host header plus 32 fields of 16 B | 888,399 | 1,081,098 | +21.7% | -17.9% |
| Parse a Host header plus 128 fields of 16 B | 255,366 | 306,963 | +20.2% | -16.8% |
| Parse a Host header plus one 60,000 B field | 57,708 | 57,572 | -0.2% | +0.4% |
| Buffered gzip encode, 1 KiB | 170,127 | 174,886 | +2.8% | -3.1% |
| Buffered gzip decode, 32 B | 2,668,545 | 4,416,004 | +65.5% | -39.6% |
| Buffered Brotli decode, 32 B | 2,550,313 | 4,368,491 | +71.3% | -41.7% |
| Buffered Zstd encode, empty input | 6,172,840 | 7,336,675 | +18.9% | -16.0% |

The client keeps its parsed base authority across requests and resolves the path and
query directly. Redirects reuse the parsed source URL, read the first Location field in
place, and compare the scheme, host and port before forwarding credentials. A per-client
connection pool uses a short key for its configured origin and the full origin for other
destinations. Proxy settings are fixed for the life of each pool.

On AArch64, the HTTP parser screens 16 candidate positions for the four-byte header
terminator. It checks both outer bytes on a candidate block and uses the existing string
search for the exact offset and the tail. The vector scan covers at most 4 KiB before
handing larger buffers to the string search. URL validation checks control characters in
blocks and stops on the first invalid block. Fully escaped input can emit sixteen
percent triplets together after the locale-aware size pass. zlib and Brotli write into a
32 KiB buffer and report how many bytes they initialized, so the buffered wrappers omit
the preliminary zero fill. Zstd encodes inputs up to 64 B into a bounded stack buffer
and constructs the returned string from the initialized prefix.

| TCP workload | Paired throughput change | Baseline-to-baseline spread |
|---|---:|---:|
| Persistent GET, one connection | -0.15% | 2.29% |
| 8 connections | +0.71% | 1.58% |
| 64 connections | +0.09% | 1.79% |
| GET with 16 mixed query fields | +1.08% | 0.78% |
| GET with one same-origin redirect | +3.42% | 4.01% |
| GET with one cross-origin redirect | +1.01% | 3.82% |

The TCP comparisons used 12 batches with two baseline runs per candidate and rotated the
execution order. Baseline spread is the median absolute difference between those two
baseline runs. A separate allocation probe counted C++ allocation calls across both
endpoints after warm-up. Direct GETs went from 39.0 to 35.0 calls per request,
same-origin redirects from 76.1 to 67.1, and cross-origin redirects from 76.1 to 67.1.
The probe checked that only same-origin redirects forwarded the test cookie.

Across 36 batches, P99 round-trip changes were -1.18% for HTTP, -1.41% for TLS and
-0.83% for TLS with gzip. The corresponding baseline spreads were 3.48%, 6.68% and
4.92%. Live heap per idle connection at 64 connections was 6.46 / 6.42 KiB, and at 256
connections it was 6.19 / 6.16 KiB (baseline / final). For sixteen simultaneous 4 MiB
uploads, a separate 24-batch check measured 0.56% live heap and -0.59% RSS against
baseline spreads of 2.81% and 1.16%.

Direct emplacement of parsed header fields gave less than 1% on the nine-field request
and lost 2.1% on small buffered multipart parts. Additional 64-byte skipping and falling
back to libc after a delimiter-free block both gave up some of the many-field gain. A
scalar rewrite of the URL authority scan varied across host and path lengths.
Case-insensitive codec-name dispatch produced small changes in both directions. These
trials used separate candidate archives.

Release, LTO and ASan+UBSan each passed 274 tests. The build without TLS and compression
passed its 257 applicable tests. The installed CMake package consumer ran successfully.
Seeded differential runs checked 100,000 URL input pairs, cached and text-base
resolution, and 50,000 buffered HTTP heads, including malformed input and pipelined
bytes. A codec sweep checked the output bytes and limits on both sides of the 32 KiB
output boundary. URL results matched in native arm64 and translated x86-64 executables,
and the forced scalar build matched the baseline for both URL and header data. Both
percent-encoding modes were checked against the baseline across 288 installed locales.

The main suite included 72 measurements and the size sweeps included 104. A second
comparison with two baseline runs per batch measured +15.1% (baseline spread 2.3%) for
empty Zstd encoding in Release and +19.4% (baseline spread 3.8%) with LTO. The 60,000 B
single header measured -0.2% (baseline spread 1.1%) in Release and -0.1% (baseline
spread 0.6%) with LTO. Before limiting the vector scan to 4 KiB, the twelve-round
three-way comparison measured a 1.5% loss on that long field in both builds.

A second 36-batch P99 run measured -0.9%, -0.8%, -0.1% for HTTP, TLS and TLS with gzip.
The corresponding baseline spreads were 1.9%, 2.1%, 1.1%. All network measurements used
loopback on the same Mac. The x86-64 URL checks ran under Rosetta.

The parsed-base result occupies 184 bytes inside the client on this ABI, up from 120
bytes for the stored URL result. A separate probe counted live C++ heap bytes with
sixteen unused clients. The 9 B base URL and invalid base both stayed at 2,688 bytes per
client. The 43 B and 189 B base URLs fell from 2,752 to 2,688 and from 2,912 to 2,880
bytes, respectively. A 96 B variant representation fell in the same allocator size class
and saved no further live bytes in those cases.

Six small-input measurements that initially ran 2.8% to 4.5% slower were repeated in
24 batches with two baseline executions per batch. The four SSE cases ranged from
-0.64% to +0.50%, empty WebSocket frames measured +0.62%, and 51 B streaming Base64
encoding measured +1.17%. All six changes were within their respective baseline
spreads. See `flagged-recheck.json` and `ws-flagged-recheck.json`.

Raw comparisons, hashes and scripts are under `build-bench/perf-02babb5/`. The main and
size-sweep measurements are in `main.json` and `matrix.json`. The TCP, latency and
upload comparisons are in `network.json`, `final-rtt.json`, `quiet-rtt.json` and
`final-mem-aa.json`. The independent codec and header controls are in
`final-codec-release.json` and `final-codec-lto.json`.

## HTTP, WebSocket and encoding performance

The baseline is the optimized working tree at the end of the preceding run (Release
archive SHA-256 prefix `9fc588017b94`). The main suite links the same benchmark object
to each library on an Apple M4 Max with Apple Clang 17, TLS and compression enabled, and
LTO disabled. Each case was warmed up before six alternating rounds at scale 2. The
Base64 and SSE size and fragmentation sweeps used eight rounds at scale 3. Throughput
and user CPU below are ratios of the two medians. The main suite and the size, shape and
TLS sweeps covered 212 named throughput measurements before the focused repeats. One 7 B
feed benchmark operation encodes a complete 32,017-byte payload. The network
measurements include both endpoints.

| Workload | Baseline ops/s | Final ops/s | Throughput | User CPU/op |
|---|---:|---:|---:|---:|
| URL encode mixed, 6 B | 98,402,674 | 126,840,205 | +28.9% | -20.0% |
| URL encode binary, 256 B | 1,246,344 | 2,293,771 | +84.0% | -45.8% |
| URL encode plain, 1,408 B | 879,751 | 1,193,298 | +35.6% | -26.3% |
| Build a 16-field query | 1,523,707 | 2,275,058 | +49.3% | -33.0% |
| Parse 16 mixed query fields | 2,018,714 | 2,906,056 | +44.0% | -30.6% |
| Parse 16 escaped query fields | 1,471,299 | 1,524,086 | +3.6% | -3.5% |
| Batched 256 B SSE events, CRLF | 22,902,757 | 31,729,615 | +38.5% | -28.4% |
| Receive 256 B SSE events over TCP | 3,911,317 | 4,100,240 | +4.8% | -13.4% |
| TCP GET with 16 mixed fields | 23,410 | 24,022 | +2.6% | -2.3% |
| Streaming Base64 encode, 64 KiB | 116,372 | 145,113 | +24.7% | -20.5% |
| Read WebSocket text, two-byte UTF-8 | 5,563,920 | 11,755,274 | +111.3% | -52.6% |
| Read WebSocket text, three-byte UTF-8 | 3,822,946 | 10,750,264 | +181.2% | -64.4% |
| Read WebSocket text, 4 KiB four-byte UTF-8 | 524,865 | 2,405,958 | +358.4% | -78.2% |
| Read mixed UTF-8 text, 5-byte pattern | 2,969,012 | 5,147,043 | +73.4% | -42.3% |
| Read mixed UTF-8 text, 13-byte pattern | 1,519,034 | 1,704,234 | +12.2% | -10.9% |
| Read buffered 8 B chunks | 81,104,896 | 93,384,913 | +15.1% | -8.3% |
| Read chunks with extensions | 55,863,357 | 56,734,640 | +1.6% | -2.8% |
| Stream JSON, escaped 16 KiB | 63,204 | 83,437 | +32.0% | -24.1% |
| Streaming Base64 encode, 3 B | 106,493,438 | 145,819,274 | +36.9% | -22.2% |
| Base64 decode, 3 B | 142,927,486 | 197,212,182 | +38.0% | -28.6% |
| Streaming Base64, 1 B feeds | 6,763 | 10,506 | +55.4% | -35.7% |
| Streaming Base64, 7 B feeds | 20,549 | 26,330 | +28.1% | -22.0% |
| Base64 decode, 64 KiB | 53,493 | 148,991 | +178.5% | -64.5% |

URL encoding uses a 2 KiB read-only table for the two space-encoding modes. It preserves
the active locale's additional alphanumerics. The size pass and writer use the same
entries. If every byte expands, the writer emits percent triplets directly. Mixed query
parsing carries the position of the next percent or plus across fields and reserves
decoded field storage before writing. Short queries count their fields up front and
track the first equals sign as they parse. For input lengths near inline string
capacity, an intermediate version grew a 23-byte field to 47 bytes of capacity. The
final version matched baseline capacities in a 12-size check from 20 to 256 bytes.

On AArch64 with NEON, the SSE and query parsers locate either of their two delimiters
sixteen bytes at a time. Base64 handles sixteen independent triples or quartets per
iteration. Short inputs use at most 48 bytes of stack storage for decoded bytes.
Selected fixed input sizes allow the compiler to unroll the loop and construct the
decoded string directly, including a padded last quartet. Invalid input is checked in
order to preserve the previous error messages. Short streaming feeds encode completed
triples inline, including the one formed with bytes carried over from the preceding
feed. A one-byte feed appends directly to the pending triple. An update that produces
only one triple from contiguous input constructs its four output bytes directly and
saves its remaining input. Other architectures use the scalar Base64 decoder and libc
searches for the first query escape. Empty final WebSocket data frames now advance the
read buffer directly, avoiding a zero-length string resize and mask. The JSON writer
uses a byte table to sum the expansion of escaped input, checking output-size overflow
once per bounded block. Chunked HTTP reads use the URL decoder's hexadecimal table for
the size prefix and preserve the existing handling of overflows, extensions and
fragmented lines. On AArch64, WebSocket text validation checks homogeneous multibyte
prefixes together. For mixed text, it compares the continuation positions required by
the leading bytes against the bytes present in each 16-byte block, checks Unicode range
restrictions, and carries incomplete code points into the next block. The validator
checks 8–15 byte inputs in a zero-padded vector. All loads stay within the input. It
skips a leading run of ASCII in 64-byte groups. The scalar tail handles other short
remainders.

The preceding run had three unresolved microbenchmark declines. Against the reference
from *before* that run, ten alternating rounds now measured +36.8% for a 6-byte mixed
URL component, +39.2% for parsing a mixed 16-field query and +40.2% for 256-byte batched
CRLF SSE events.

A larger 64-byte delimiter scan helped whole 4 KiB events, but dropped 256-byte batched
CRLF throughput by 6.3% against the retained scanner. Always writing an escape before
deciding how many bytes to keep also reduced short mixed URL throughput by 34.7% in an
early trial. The retained code uses a sixteen-byte scan and bypasses classification when
the size pass shows that every byte in a longer URL component needs escaping.

In 36 batches with two baseline runs per candidate, paired median P99 round-trip latency
changed by +3.30% for HTTP, +2.34% for TLS and +0.07% for TLS with gzip. The
corresponding median differences between baseline runs were 3.41%, 2.84% and 3.15%.
Eight alternating memory runs measured 6.46 / 6.46 KiB of live heap per idle connection
at 64 connections, and 6.19 / 6.19 KiB at 256 (baseline / final, including both
endpoints). For 16 simultaneous 4 MiB uploads the paired median live-heap change was
+1.00%. The static Release archive grew by 17,440 bytes.

A separate six-round Release LTO build comparison measured +21.3% and +147.9% for
encoding and decoding 64 KiB, respectively, and +35.5% for the 7 B feed workload.

For in-flight uploads, 24 additional batches measured -1.26% in live heap, compared with
2.63% between repeated baseline runs.

In a separate 12-round comparison, each candidate was paired with two baseline runs. TCP
mixed-query GET throughput changed by +0.86% against 1.06% between baseline runs. TCP
SSE throughput changed by +6.08% against 1.30%, and its user CPU per event changed by
-12.39%.

For a 768-byte Chinese WebSocket text echo over loopback TCP, throughput changed by
+4.51% against 1.22% between baseline runs. User CPU per round trip changed by -18.51%.

For a 4,095-byte Chinese WebSocket text echo over loopback TCP, throughput changed by
+24.44% against 2.57% between baseline runs. User CPU per round trip changed by -45.64%.

HTTP throughput over one persistent connection changed by +0.02%, with 1.35% between
baseline runs.

HTTP throughput over 64 connections changed by +1.34%, with 5.26% between baseline runs.

Two earlier paired runs measured an approximately 3% slowdown on 8 B WebSocket UTF-8
frames. With the half-vector validation path, the final 12-round repeat measured +5.14%
against 2.44% baseline spread. The 8 B and 256 B ASCII cases measured -0.65% and +4.96%
against 1.36% and 1.75%.

The last variants tested an extra ASCII check on the end of each mixed-text block,
splitting scalar and vector loops, and allocating all single-triple Base64 results
through the generic output path. The extra check changed mixed-text throughput by -0.1%
to +1.6% in twelve rounds. Splitting the loops reduced mixed-text throughput. The
generic Base64 output path slowed the 7 B streaming feed by roughly 18% relative to the
single-triple fast path. Overlapping loads cover the 9–15 B UTF-8 inputs that otherwise
switched back to scalar validation.

A one-byte-at-a-time feed had lost throughput when it passed through the generic carry
logic. The final 12-round repeat measured +50.98% against 1.76% between baseline runs. A
further variant that routed all feeds fitting one triple through the same carry loop
gave up most of the single-byte gain.

The main run measured declines of 4.0% for building 16 small multipart parts, 8.7% for a
256 B SSE write and 10.2% for a 16 KiB plain JSON write. The subsequent paired runs
measured +6.35%, +3.75% and +0.97% for those three cases. A 255 B TLS stream write
measured -2.49% in one run and +3.90% in an independent repeat. These workloads showed
no repeatable loss. The two paired runs for a 24 B binary WebSocket frame measured
+1.52% and -3.19%, with baseline spreads of 3.59% and 3.72%, respectively.

A separate differential executable with randomized streaming feed sizes produced the
same results in macOS arm64 and translated x86-64 builds. The translated 4 KiB
single-query benchmark measured approximately the same throughput as its baseline after
restoring the libc search on that path.

Release, Release with LTO, and ASan+UBSan each passed 273 tests. Disabling TLS and
compression passed all 256 applicable tests. The portable paths also passed the test
suite on the same machine. The installed-package consumer ran successfully. A seeded
differential run compared 50,000 cases each for Base64, query parsing and SSE, including
malformed bytes, fragmentation and limits. Another 50,000 randomized WebSocket inputs
compared valid, malformed and fragmented text against the baseline decoder. An
exhaustive byte sweep compared both URL-encoding modes across the host's 288 installed
locales. One WebSocket handshake churn test failed while four build configurations ran
their tests concurrently. With the same seed, the baseline and final builds each passed
24 isolated replays and 24 concurrent replays of the 48-connection test.

The full measurements, executable snapshots, checks and starting patch are in
`build-bench/perf-followup/` locally. The final data are in `releasecheck.json`,
`releasecheck-extra.json`, `releasecheck-focus.json`, `releasecheck-rtt.json`,
`releasecheck-cjk.json`, `releasecheck-connections.json` and `releasecheck-mem-aa.json`.
The final library SHA-256 prefix is `9a97b30c3136`. Intermediate binaries and logs are
preserved in `archives.tar.gz`. The following command repeats the main comparison.

```sh
python3 benchmarks/compare.py build-bench/perf-followup/base \
  build-bench/chhttp_benchmarks --rounds 6 --scale 2 --output results.json
```

## Incremental comparison with the optimized working tree (2026-12-01)

The baseline includes the uncommitted optimizations in the following report.
Its Release library has SHA-256 prefix `e880312027d4`. Both executables use the
same benchmark source, Apple Clang 17 on an M4 Max, TLS and compression
enabled, and LTO disabled. The main suite alternated six rounds at scale 2 across 70 workloads.
Shared-host scheduling was especially variable in the network tests. Targeted
repeats rotated two baseline samples and one candidate sample per round.
The A/A figures below are the median absolute difference between the two
baseline runs, divided by their mean.

| Workload | Baseline ops/s | Candidate ops/s | Throughput | User CPU/op |
|---|---:|---:|---:|---:|
| Buffered HTTP chunks, 8 B | 61,822,064 | 74,656,285 | +20.8% | -18.8% |
| Buffered HTTP chunks with extensions | 45,588,426 | 50,238,976 | +10.2% | -9.1% |
| WebSocket ASCII, 256 B | 5,945,302 | 10,521,568 | +77.0% | -43.6% |
| WebSocket ASCII, 4 KiB | 722,290 | 2,814,367 | +289.6% | -74.6% |
| WebSocket text, three-byte code points | 3,395,571 | 3,762,198 | +10.8% | -9.9% |
| WebSocket binary, 16 fragments | 941,682 | 1,672,926 | +77.7% | -43.7% |
| WebSocket TCP text round trip, 4 KiB | 29,231 | 33,785 | +15.6% | -31.0% |
| 64 parameter routes, loopback TCP | 25,126 | 25,500 | +1.5% | -8.4% |

The WebSocket reader writes continuation payloads into the assembled message
and validates long ASCII runs in groups. The client uses all four bytes of a
uniform random word for a frame mask. HTTP reads consume a complete buffered
chunk and its delimiter together. On an immediate socket write the transport
borrows the coroutine's owned string. A queued or partial write moves the
buffer into the pending operation and retains the connection through completion.

Parameterized routes reject a mismatched fixed suffix before allocating
captures. Linear route registration also skips building a regular expression
and its duplicate capture-name table. Registration of 128-route tables was
60% faster for parameter routes and 78% faster for terminal wildcards. The
regex-fallback case changed by −0.4% (eight paired rounds). Mounted regular
files require one fewer filesystem status lookup.

TLS now drains the OpenSSL output BIO into the owned socket-write buffer and
skips an empty flush coroutine after a read or write. This removes one copy
and one persistent 16 KiB allocation per TLS endpoint. With 64 idle TLS
connections, the measured median live heap for a client/server pair fell
from 231.66 to 199.54 KiB. In twelve paired rounds, throughput for 32-byte
TLS chunks increased 11.28% and user CPU per chunk fell 18.60%. System CPU
changed by +2.32%, within a 4.71% A/A difference. Across ten write sizes from
1 B to 256 KiB, throughput increased 2.6–13.3% and user CPU fell 3.0–19.9%.

An intermediate build increased user CPU for 32-byte plain TCP chunks by
11.5%. Borrowing the producer's owned string on immediate writes addressed
the extra work. In the final eight-size TCP sweep, throughput increased
1.7–13.9% and user CPU fell 1.3–17.2%. For the separate, longer workload
with 4,096 chunks per response, the eight-round throughput change was −0.7%
and user CPU changed by +2.7%.
A twelve-round repeat with two baseline runs per round measured +0.21%
throughput, +1.68% user CPU and −0.22% combined user and system CPU.
A percentile bootstrap of the paired rounds (10,000 resamples, fixed seed)
put the 95% interval for user CPU at −0.64% to +2.41%.

In 36 paired batches using two baseline runs per candidate, P99 round-trip
latency changed by −0.75% for HTTP, −1.43% for TLS, and −0.40% for TLS with
a compressed 64 KiB response. Baseline runs differed by 2.45%, 1.74% and
3.05% respectively. Eight alternating memory runs measured the same live heap
per idle plain-TCP connection in both builds, 6.46 KiB with 64 connections
and 6.19 KiB with 256. Both endpoints ran in one process. With 16 concurrent
4 MiB uploads, median live heap was 3.55 MiB at baseline and 3.63 MiB in the
candidate. The paired median change was +0.56%.

Raising the TLS ciphertext write limit from 16 KiB to 32 KiB reduced
throughput by 3.8–5.9% at application writes from 16 KiB to 256 KiB.
The delivered code retains the 16 KiB limit. A separate four-round sweep
covered 65 additional Base64 and SSE configurations.

In the full benchmark executable, twelve-round repeats still showed lower
throughput on three hot loops. Encoding a mixed 6-byte URL component changed
by −8.6%, parsing 16 mixed query fields by −2.2%, and processing 256-byte
batched CRLF SSE events by −2.9%. Median wall times were approximately
10.5 → 11 ns, 477 → 488 ns and 42 → 43 ns respectively. The baseline and
candidate have byte-identical common, SSE and streaming-body object files.
Separately linking each of the three benchmark consumers with dead stripping
produced identical executable instruction sections with either library.
These full-executable differences remain in the results. An experiment
encoding short URL components directly in the result string reduced
throughput on 2-byte binary input by 16.5% and was discarded.

A separate experiment replaced deterministic matcher recursion with iteration.
In a twelve-round isolated comparison, that changed prefix dispatch by −3.5%
and suffix dispatch by +2.9% against the retained matcher. Closing static
files during the last read also reduced throughput in the trial. Both changes
were discarded.

The Release, Release+LTO and ASan+UBSan builds each passed 271 cases. The
TLS/compression-disabled build passed 254. An independently built installed
package consumer completed its request. A seeded differential check matched
the baseline's message type, bytes and errors for 50,000 WebSocket inputs.
The measurements cover this macOS arm64 host.

Raw results, the starting patch, library hashes and executable snapshots are
in `build-bench/perf-ws-routing/` locally. The following command reproduces the main suite.

```sh
python3 benchmarks/compare.py build-bench/perf-ws-routing/baseline-final \
  build-bench/chhttp_benchmarks --rounds 6 --scale 2 --output results.json
```


## Follow-up from `7cad994` (2026-12-01)

Apple M4 Max, macOS 26.1, Apple Clang 17, C++20 Release, TLS and compression
enabled, LTO disabled. The baseline was rebuilt from the starting commit with
the same benchmark source as the candidate. Each workload had a warmup and six
alternating rounds at scale 2. The CPU column gives user time per operation.

| Workload | Baseline ops/s | Candidate ops/s | Throughput change | User CPU change |
|---|---:|---:|---:|---:|
| HTTP parse 8-byte chunks | 48,925,058 | 67,874,006 | +38.7% | -25.0% |
| HTTP parse chunks with extensions | 42,334,642 | 49,500,451 | +16.9% | -14.9% |
| Base64 decode 64 KiB | 34,695 | 54,266 | +56.4% | -36.3% |
| URL decode escaped query | 257,479 | 289,148 | +12.3% | -10.8% |
| build 16 query fields | 575,756 | 1,495,355 | +159.7% | -61.5% |
| WebSocket parse masked 256-byte frames | 11,655,370 | 12,413,163 | +6.5% | -7.0% |
| SSE format 256-byte events | 9,206,549 | 13,683,942 | +48.6% | -32.4% |
| SSE parse 256-byte events | 15,627,482 | 16,865,452 | +7.9% | -7.8% |
| SSE write 256 B | 4,984,477 | 13,253,008 | +165.9% | -62.3% |
| JSON write 16384 B | 26,180 | 489,802 | +1770.9% | -94.6% |
| JSON escaped write 16384 B | 22,140 | 63,482 | +186.7% | -65.0% |
| 64 routes sharing a parameter | 20,408 | 25,956 | +27.2% | -48.5% |
| stream 32-byte chunks over TCP | 630,817 | 635,784 | +0.8% | -7.5% |
| keep-alive requests (1 connection) | 27,476 | 27,726 | +0.9% | -2.7% |
| requests over 8 connections | 86,456 | 85,635 | -0.9% | +2.3% |
| requests over 64 connections | 102,756 | 100,926 | -1.8% | -1.0% |
| static file 1024 KiB | 3,018 | 3,018 | +0.0% | -1.5% |
| buffered echo 512 KiB | 5,694 | 5,698 | +0.1% | -2.0% |
| routing across 193 routes | 27,844 | 27,903 | +0.2% | -2.4% |

HTTP chunk parsing reuses the end of the hexadecimal number to locate the
size-line terminator. The client takes an owning header snapshot only for a
user-supplied observer. Both HTTP writers assemble the start line directly in
the output allocation. A route parameter followed by a slash has only one
possible capture length. Embedded parameters retain greedy backtracking.
The WebSocket reader checks read errors where it actually awaits input. The SSE parser recognizes the data field
directly and skips the named-handler lookup when that table is empty.

Query construction sizes its output once. The 16-field workload used one C++
heap allocation, down from 21. Short URL components can be encoded in one
pass. The SSE and JSON writers transfer ownership of formatted blocks to the
sink. At 16 KiB per write, allocations fell from 6 to 2 for SSE data, from
6 to 5 for plain JSON strings and from 7 to 5 for escaped JSON strings.
The writer timings use an in-memory sink that checks the emitted bytes. The TCP streaming row includes
the producer, transport and consumer.

The size sweeps caught slowdowns on short URL components, multiline SSE and
repeated one-byte Base64 feeds during development. The final Base64 encoder
handles partial triples directly, and the decoder handles a padded tail once.
Release, ASan+UBSan and Release+LTO each passed 269 cases. With TLS and
compression disabled, all 252 applicable cases passed. A separately built
consumer ran against the installed package. Across 30,000 seeded inputs the
baseline and candidate produced matching digests for URL encoding/decoding,
query fields and the output of JSON, Base64 and SSE writers.

The main comparison measured 49 workloads. Another 66 covered Base64 block and
feed sizes, SSE batches and fragments, and single-connection scaling. A separate
57-case sweep covered URL component sizes and SSE newline density. The lowest
throughput change among the 172 cases was −1.8% for 64 concurrent connections.
The per-round measurements are available alongside the medians.

In 24 alternating batches per transport, the paired median change in P99
latency was +0.4% for HTTP, −1.4% for TLS and −0.1% for TLS with gzip. Across
eight memory runs per load, incremental live heap per idle connection measured
6.46 KiB on both builds at 64 connections and 6.19 KiB on both at 256.
Median process RSS at those loads was 5.31 → 5.22 MiB and 10.44 → 10.34 MiB.
For 16 concurrent 4 MiB uploads, median total live heap was 3.64 → 3.59 MiB.

A read-buffer view experiment traded throughput between chunk parsing and
large incremental multipart parsing. A loop-thread lookup experiment improved
some request rates and slowed small TCP streaming. Both experiments were
discarded. A final nine-round comparison rotated the baseline, candidate and
an experimental connection-pool change. Relative to the candidate, combining
the release locks and removing active leases by swap-and-pop changed paired
throughput by −0.21%, +0.51% and +0.13% at 1, 8 and 64 connections. The
candidate itself measured +0.85%, −0.65% and +1.09% against the baseline in
that repeat. The pool experiment was left out for its marginal return. These
measurements apply to one arm64 macOS host.

The raw main, extended, latency and memory runs are stored locally under
`build-bench/perf-7cad994/`. To reproduce the throughput comparisons, build
both revisions with the current benchmark source and run the following commands.

```sh
python3 benchmarks/compare.py /path/to/baseline/chhttp_benchmarks \
  /path/to/candidate/chhttp_benchmarks --rounds 6 --scale 2 --output final.json
python3 benchmarks/compare.py /path/to/baseline/chhttp_benchmarks \
  /path/to/candidate/chhttp_benchmarks --rounds 6 --scale 2 \
  --cases base64-sizes base64-feeds event-batch event-matrix 1-conn \
  --output extended-final.json
```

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
portable TCP transport. No architecture-specific compiler flags are added.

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

- TCP writes up to 16 KiB tried the socket on the owning loop. A completed
  write avoids a pending-write allocation, timer and completion callback. Partial
  writes retain their original storage and queue only the remaining bytes with
  the existing timeout and close handling. After 64 immediate writes,
  the next write uses the asynchronous path to let the loop service timers and
  other work. In these runs, larger blocks went directly to the asynchronous
  writer because probing them first slowed down transfers under socket pressure.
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

Public interfaces, handler execution policy, TLS/compression options and
Windows/Linux/macOS support are preserved. The SSE scanner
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

[previous-transport]: https://github.com/jiannanya/chhttp/blob/5d0d8c982fbe166a134a744bcf128ee6f190cf00/benchmarks/README.md
