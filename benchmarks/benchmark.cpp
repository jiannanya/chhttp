// chhttp benchmark harness.
//
// Measures the paths that matter for a long-running service: request-head
// parsing, per-request server overhead, connection scaling, static file
// delivery, body transfer, route matching and the memory held by idle or
// in-flight connections. Every case drives the public API (plus the internal
// read buffer for the parser case) so the numbers track the library as shipped.
//
// Loopback round trips are dominated by kernel scheduling latency rather than by
// library work, so each case reports both wall clock and CPU time per operation.
// The CPU column is the one that moves when the request path gets cheaper.
#include <chhttp/chhttp.hpp>

#include "../src/detail.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#include <psapi.h>
#elif defined(__APPLE__)
#include <mach/mach.h>
#include <malloc/malloc.h>
#include <sys/resource.h>
#else
#include <malloc.h>
#include <sys/resource.h>
#include <unistd.h>
#endif

namespace {

using Clock = std::chrono::steady_clock;

struct CpuTime {
  double user{0};
  double system{0};
  [[nodiscard]] double total() const { return user + system; }
};

CpuTime cpu_time() {
#ifdef _WIN32
  FILETIME created{}, exited{}, kernel{}, user{};
  if (!GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user))
    return {};
  const auto to_seconds = [](const FILETIME &value) {
    return static_cast<double>(
               (static_cast<unsigned long long>(value.dwHighDateTime) << 32) |
               value.dwLowDateTime) /
           1e7;
  };
  return {to_seconds(user), to_seconds(kernel)};
#else
  rusage usage{};
  if (getrusage(RUSAGE_SELF, &usage) != 0) return {};
  const auto to_seconds = [](const timeval &value) {
    return static_cast<double>(value.tv_sec) +
           static_cast<double>(value.tv_usec) / 1e6;
  };
  return {to_seconds(usage.ru_utime), to_seconds(usage.ru_stime)};
#endif
}

std::size_t peak_resident_bytes() {
#ifdef _WIN32
  PROCESS_MEMORY_COUNTERS counters{};
  if (GetProcessMemoryInfo(GetCurrentProcess(), &counters, sizeof(counters)))
    return counters.WorkingSetSize;
  return 0;
#else
  rusage usage{};
  if (getrusage(RUSAGE_SELF, &usage) != 0) return 0;
#ifdef __APPLE__
  return static_cast<std::size_t>(usage.ru_maxrss); // bytes
#else
  return static_cast<std::size_t>(usage.ru_maxrss) * 1024; // kibibytes
#endif
#endif
}

// Current resident set, as opposed to peak_resident_bytes(), so a case can show
// what connections cost while they exist and what is returned once they close.
std::size_t current_resident_bytes() {
#ifdef _WIN32
  PROCESS_MEMORY_COUNTERS counters{};
  if (GetProcessMemoryInfo(GetCurrentProcess(), &counters, sizeof(counters)))
    return counters.WorkingSetSize;
  return 0;
#elif defined(__APPLE__)
  mach_task_basic_info info{};
  mach_msg_type_number_t count = MACH_TASK_BASIC_INFO_COUNT;
  if (task_info(mach_task_self(), MACH_TASK_BASIC_INFO,
                reinterpret_cast<task_info_t>(&info), &count) != KERN_SUCCESS)
    return 0;
  return static_cast<std::size_t>(info.resident_size);
#elif defined(__linux__)
  std::ifstream status("/proc/self/statm");
  std::size_t total = 0;
  std::size_t resident = 0;
  if (!(status >> total >> resident)) return 0;
  return resident * static_cast<std::size_t>(sysconf(_SC_PAGESIZE));
#else
  return 0;
#endif
}

// Bytes the allocator has handed out, and how many blocks that is.
//
// Resident memory is the number an operator sees, but it also counts the pages
// the allocator has committed for its own bookkeeping. A burst of short-lived
// allocations enlarges that footprint far beyond what is live at the sampling
// moment, which makes RSS look like "cost per connection" when it is really
// "peak churn". These counters are what actually move when per-connection or
// per-request retention changes, so memory cases report both.
struct HeapUsage {
  std::size_t in_use{0};
  std::size_t blocks{0};
  [[nodiscard]] bool available() const { return blocks != 0 || in_use != 0; }
};

HeapUsage heap_usage() {
#if defined(__APPLE__)
  malloc_statistics_t statistics{};
  malloc_zone_statistics(malloc_default_zone(), &statistics);
  return {statistics.size_in_use, statistics.blocks_in_use};
#elif defined(__linux__) && defined(__GLIBC__) &&                              \
    (__GLIBC__ > 2 || (__GLIBC__ == 2 && __GLIBC_MINOR__ >= 33))
  const auto info = mallinfo2();
  return {static_cast<std::size_t>(info.uordblks), 0};
#else
  return {};
#endif
}

void report_heap(const char *label, HeapUsage value, HeapUsage baseline) {
  const auto per =
      static_cast<double>(value.in_use) - static_cast<double>(baseline.in_use);
    std::printf("    %-24s %8.2f MiB live  (%+.2f MiB, %+lld blocks)\n", label,
              static_cast<double>(value.in_use) / 1048576.0, per / 1048576.0,
              static_cast<long long>(value.blocks) - static_cast<long long>(baseline.blocks));
}

void report_memory(const char *label, std::size_t bytes, std::size_t baseline) {
  const auto delta = static_cast<double>(bytes) - static_cast<double>(baseline);
  std::printf("    %-24s %8.2f MiB  (%+.2f MiB)\n", label,
              static_cast<double>(bytes) / 1048576.0, delta / 1048576.0);
}

// Brackets a measured region and reports wall clock plus CPU time per operation.
class Measurement {
public:
  Measurement() : start_(Clock::now()), cpu_start_(cpu_time()) {}

  void report(const std::string &name, double operations) const {
    const auto wall = std::chrono::duration<double>(Clock::now() - start_).count();
    const auto cpu = cpu_time();
    const auto user = cpu.user - cpu_start_.user;
    const auto system = cpu.system - cpu_start_.system;
    const auto per = [&](double value) {
      return operations > 0 ? value / operations * 1e6 : 0;
    };
    std::printf("%-42s %9.0f ops/s  wall %7.3f us  user %7.3f us  sys %7.3f us\n",
                name.c_str(), wall > 0 ? operations / wall : 0,
                operations > 0 ? wall / operations * 1e6 : 0, per(user),
                per(system));
  }

  void report_throughput(double bytes) const {
    const auto wall = std::chrono::duration<double>(Clock::now() - start_).count();
    std::printf("    %.1f MiB/s payload throughput\n",
                wall > 0 ? bytes / wall / 1048576.0 : 0);
  }

  [[nodiscard]] double seconds() const {
    return std::chrono::duration<double>(Clock::now() - start_).count();
  }

private:
  Clock::time_point start_;
  CpuTime cpu_start_;
};

std::string working_directory(const char *name) {
  const auto path = std::filesystem::temp_directory_path() / name;
  std::filesystem::create_directories(path);
  return path.string();
}

// ---------------------------------------------------------------------------
// Request-head parsing with no transport involved: the whole head is already in
// the read buffer, so this isolates the parser, the framing validation and the
// cost of taking ownership of the parsed fields.
// ---------------------------------------------------------------------------
void require(bool condition) {
  if (!condition) throw std::runtime_error("Benchmark correctness check failed");
}

void benchmark_parse(std::size_t iterations) {
  std::string head = "POST /v1/items/42?expand=all&limit=10 HTTP/1.1\r\n";
  head += "Host: api.example.com\r\n";
  head += "User-Agent: chhttp-bench/1.0\r\n";
  head += "Accept: application/json\r\n";
  head += "Accept-Encoding: gzip, deflate, br, zstd\r\n";
  head += "Content-Type: application/json; charset=utf-8\r\n";
  head += "Content-Length: 2\r\n";
  head += "Authorization: Bearer abcdefghijklmnopqrstuvwxyz012345\r\n";
  head += "X-Request-Id: 0123456789abcdef0123456789abcdef\r\n";
  head += "X-Trace-Span: 0123456789abcdef\r\n";
  head += "\r\n";
  std::size_t parsed_fields = 0;
  double parse_seconds = 0;
  {
    Measurement measurement;
    for (std::size_t index = 0; index < iterations; ++index) {
      chhttp::detail::ReadBuffer buffer;
      buffer.append(head);
      auto result = chhttp::detail::read_request_head({}, buffer, {}).get();
      require(result && result->body.headers.size() == 9);
      parsed_fields += result->body.headers.size();
    }
    measurement.report("parse request head (9 fields)",
                       static_cast<double>(iterations));
    parse_seconds = measurement.seconds();
  }
  if (parse_seconds > 0)
    std::printf("    %.1f M header fields/s\n",
                static_cast<double>(parsed_fields) / parse_seconds / 1e6);
}

void benchmark_header_shapes(std::size_t iterations) {
  for (const auto &[count, width] : {std::pair{0, 0}, {4, 16}, {32, 16}, {128, 16},
                                     {4, 512}, {1, 8192}, {1, 60000}}) {
    std::string head = "GET / HTTP/1.1\r\nHost: example.com\r\n";
    for (int field = 0; field < count; ++field)
      head += "X-Field-" + std::to_string(field) + ": " + std::string(width, 'x') + "\r\n";
    head += "\r\n";
    const auto repeats = iterations / (1 + head.size() / 360);
    Measurement measurement;
    for (std::size_t i = 0; i < repeats; ++i) {
      chhttp::detail::ReadBuffer buffer;
      buffer.append_view(head);
      auto parsed = chhttp::detail::read_request_head({}, buffer, {}, false).get();
      require(parsed && parsed->body.headers.size() == static_cast<std::size_t>(count + 1) &&
              buffer.empty());
    }
    measurement.report("HTTP fields " + std::to_string(count) + " x " + std::to_string(width),
                       static_cast<double>(repeats));
  }
}

#ifdef CHHTTP_HAS_COMPRESSION
void benchmark_compression(std::size_t scale) {
  constexpr std::string_view pattern = "data: file=123; x.abcdef\r\n";
  for (const std::string_view coding : {"gzip", "deflate", "br", "zstd"}) {
    for (const std::size_t size : {0u, 32u, 1024u, 65536u}) {
      std::string input(size, 'x');
      for (std::size_t i = 0; i < size; ++i) input[i] = pattern[(i + i / 271) % pattern.size()];
      const auto encoded = chhttp::detail::compress(input, coding);
      require(static_cast<bool>(encoded));
      const auto label = std::string(coding) + " " + std::to_string(size) + " B";
      for (bool encode : {false, true}) {
        const auto iterations = (encode ? (coding == "br" ? 160 : 3500) : 6000) * scale /
                                (1 + size / 2048);
        Measurement measurement;
        for (std::size_t i = 0; i < iterations; ++i) {
          const auto output = encode ? chhttp::detail::compress(input, coding)
                                     : chhttp::detail::decompress(*encoded, coding, size);
          require(output && *output == (encode ? *encoded : input));
        }
        measurement.report((encode ? "encode " : "decode ") + label,
                           static_cast<double>(iterations));
      }
    }
  }
}

void benchmark_content_decode(std::size_t scale) {
  auto runtime = std::make_shared<chhttp::detail::Runtime>();
  auto connection = std::make_shared<chhttp::detail::Connection>(runtime);
  const auto run = [&]() -> chhttp::Task<void> {
    co_await chhttp::detail::resume_on(runtime);
    for (const std::string_view coding : {"gzip", "deflate", "br", "zstd"}) {
      for (const std::size_t size : {64u, 65536u}) {
        std::string input(size, 'x');
        for (std::size_t i = 0; i < size; ++i)
          input[i] = static_cast<char>('a' + (i + i / 271) % 26);
        const auto encoded = chhttp::detail::compress(input, coding);
        require(static_cast<bool>(encoded));
        const auto wire = "HTTP/1.1 200 OK\r\nContent-Encoding: " + std::string(coding) +
                          "\r\nContent-Length: " + std::to_string(encoded->size()) +
                          "\r\n\r\n" + *encoded;
        const auto iterations = (size < 1024 ? 12000 : 1500) * scale;
        for (const std::string_view mode : {"buffered", "callback", "awaited"}) {
          chhttp::detail::HttpReadLimits read_limits;
          chhttp::detail::HttpReadOptions options{.limits = read_limits};
          read_limits.auto_decompress = true;
          std::size_t delivered = 0;
          const auto consume = [&](std::string_view bytes) {
            require(bytes.size() <= 32 * 1024 && bytes == std::string_view(input).substr(delivered, bytes.size()));
            delivered += bytes.size();
            return true;
          };
          if (mode == "callback") options.on_data = consume;
          if (mode == "awaited") {
            options.on_data = [&](std::string_view bytes) -> chhttp::Task<bool> {
              co_return consume(bytes);
            };
          }
          const auto label = "HTTP decode " + std::string(coding) + " " +
                             std::to_string(size) + " B " + std::string(mode);
          chhttp::detail::ReadBuffer buffer;
          Measurement measurement;
          for (std::size_t i = 0; i < iterations; ++i) {
            delivered = 0;
            buffer.append_view(wire);
            auto result = co_await chhttp::detail::read_response(connection, buffer, "GET", options);
            require(result && buffer.empty());
            require(mode == "buffered" ? result->body == input
                                       : result->body.empty() && delivered == size);
          }
          measurement.report(label, static_cast<double>(iterations));
        }
      }
    }
  };
  run().get();
}
#endif

// ---------------------------------------------------------------------------
// Encoding and streaming protocol paths, checked against their expected output.
// ---------------------------------------------------------------------------
void benchmark_encoding(std::size_t iterations, std::size_t size = 64 * 1024) {
  const auto label = size == 64 * 1024 ? std::string("64 KiB") : std::to_string(size) + " bytes";
  std::string payload(size, '\0');
  for (std::size_t i = 0; i < payload.size(); ++i)
    payload[i] = static_cast<char>(i);
  const auto encoded = chhttp::detail::base64_encode(payload);
  const auto bytes = std::as_bytes(std::span(payload));
  {
    Measurement measurement;
    for (std::size_t i = 0; i < iterations; ++i) {
      chhttp::Base64Encoder encoder;
      auto result = encoder.update(bytes);
      result += encoder.finish();
      require(result == encoded);
    }
    measurement.report("stream Base64 encode " + label, static_cast<double>(iterations));
    measurement.report_throughput(static_cast<double>(iterations) * payload.size());
  }
  {
    Measurement measurement;
    for (std::size_t i = 0; i < iterations; ++i) {
      auto result = chhttp::detail::base64_decode(encoded);
      require(result && *result == payload);
    }
    measurement.report("Base64 decode " + label, static_cast<double>(iterations));
    measurement.report_throughput(static_cast<double>(iterations) * payload.size());
  }
}

void benchmark_base64_feeds(std::size_t iterations) {
  const std::string payload(32017, 'b');
  const auto bytes = std::as_bytes(std::span(payload));
  const auto expected = chhttp::detail::base64_encode(payload);
  for (const std::size_t size : {1u, 2u, 3u, 4u, 7u, 16u, 31u, 48u, 4093u, 16384u}) {
    Measurement measurement;
    for (std::size_t i = 0; i < iterations; ++i) {
      chhttp::Base64Encoder encoder;
      std::string encoded;
      encoded.reserve(expected.size());
      for (auto rest = bytes; !rest.empty();) {
        const auto block = rest.first(std::min(size, rest.size()));
        encoded += encoder.update(block);
        rest = rest.subspan(block.size());
      }
      encoded += encoder.finish();
      require(encoded == expected);
    }
    measurement.report("streaming Base64 feed " + std::to_string(size),
                       static_cast<double>(iterations));
  }
}

void benchmark_sse(std::size_t iterations) {
  const std::string payload(256, 's');
  const auto event = chhttp::format_sse({.data = payload, .id = "42"});
  std::string batch;
  for (int i = 0; i < 256; ++i) batch += event;
  chhttp::SseParser parser;
  std::size_t count = 0;
  parser.on_message([&](const chhttp::SseEvent &value) {
    require(value.data == payload && value.id == "42");
    ++count;
  });
  Measurement measurement;
  for (std::size_t i = 0; i < iterations; ++i) require(!parser.feed(batch));
  require(count == iterations * 256 && !parser.finish());
  measurement.report("SSE parse 256-byte events", static_cast<double>(count));
}

void benchmark_query(std::size_t iterations) {
  for (const std::string_view kind : {"plain", "mixed", "escaped"}) {
    std::string query;
    chhttp::Params expected;
    for (int i = 0; i < 16; ++i) {
      const bool escape = kind == "escaped" || (kind == "mixed" && i == 15);
      if (i) query += '&';
      query += escape ? "field%20name=long+value%2Fsubpath" : "field=long-value-subpath";
      expected.emplace_back(escape ? "field name" : "field",
                            escape ? "long value/subpath" : "long-value-subpath");
    }
    Measurement measurement;
    for (std::size_t i = 0; i < iterations; ++i)
      require(chhttp::parse_query(query) == expected);
    measurement.report("parse 16 query fields " + std::string(kind), static_cast<double>(iterations));
  }
}

void benchmark_url_resolution(std::size_t iterations) {
  constexpr std::string_view base = "https://api.example.com:8443/v1/items?old";
  for (const std::string_view reference : {"/v1/items/42?view=full", "../items/42?view=full",
                                           "https://api.example.com:8443/items/42?view=full"}) {
    const std::string_view target = reference.front() == '/'
                                        ? "/v1/items/42?view=full" : "/items/42?view=full";
    Measurement measurement;
    for (std::size_t i = 0; i < iterations; ++i) {
      auto url = chhttp::detail::parse_url(reference, base);
      require(url && url->secure && url->host == "api.example.com" &&
              url->port == 8443 && url->target == target);
    }
    measurement.report("URL resolve " + std::string(reference), static_cast<double>(iterations));
  }
}

void benchmark_url_encode(std::size_t iterations) {
  for (const std::string_view kind : {"plain", "mixed", "binary"}) {
    const std::string_view unit = kind == "plain" ? "abc-_.~0123" :
                                  kind == "mixed" ? "a b/+=" : std::string_view("\0\xff", 2);
    const std::string_view escaped = kind == "plain" ? unit :
                                     kind == "mixed" ? "a+b%2F%2B%3D" : "%00%FF";
    for (const unsigned repeat : {1u, 128u}) {
      std::string input, expected;
      for (unsigned i = 0; i < repeat; ++i) {
        input += unit;
        expected += escaped;
      }
      const auto count = iterations / repeat;
      Measurement measurement;
      for (std::size_t i = 0; i < count; ++i)
        require(chhttp::url_encode(input, true) == expected);
      measurement.report("URL encode " + std::string(kind) + " " +
                         std::to_string(input.size()) + " B", static_cast<double>(count));
    }
  }
  chhttp::Params params;
  std::string expected;
  for (unsigned i = 0; i < 16; ++i) {
    const std::string key = "key" + std::to_string(i);
    params.emplace_back(key, "search value/with&symbols");
    if (i) expected += '&';
    expected += key + "=search+value%2Fwith%26symbols";
  }
  Measurement measurement;
  for (std::size_t i = 0; i < iterations / 16; ++i)
    require(chhttp::make_query(params) == expected);
  measurement.report("build 16 query fields", static_cast<double>(iterations / 16));
}

// Verify every byte emitted by the public writers without timing a socket or
// retaining another copy of the complete body.
class CheckingSink final : public chhttp::StreamWriter::Sink {
public:
  std::string expected;
  std::size_t offset = 0;
  chhttp::Task<bool> write(std::string bytes) override {
    require(std::string_view(expected).substr(offset, bytes.size()) == bytes);
    offset += bytes.size();
    co_return true;
  }
  chhttp::Task<bool> flush() override { co_return true; }
  bool open() const noexcept override { return true; }
};

void benchmark_body_writers(std::size_t iterations) {
  auto sink = std::make_shared<CheckingSink>();
  chhttp::StreamWriter writer(sink);
  chhttp::SseWriter sse(writer);
  chhttp::JsonStreamWriter json(writer);
  for (const std::size_t size : {0u, 32u, 256u, 16384u}) {
    const auto count = iterations / (1 + size / 128);
    const std::string data(size, 'x');
    for (const std::string_view kind : {"SSE", "JSON", "JSON escaped"}) {
      std::string input = data;
      if (kind == "SSE") {
        sink->expected = "data: " + data + "\n\n";
      } else {
        sink->expected = "\"";
        for (std::size_t i = 0; i < size; ++i) {
          if (kind == "JSON escaped" && i % 3 == 0) input[i] = '\n';
          if (input[i] == '\n') sink->expected += "\\n";
          else sink->expected += input[i];
        }
        sink->expected += '"';
      }
      Measurement measurement;
      for (std::size_t i = 0; i < count; ++i) {
        sink->offset = 0;
        require((kind == "SSE" ? sse.data(input) : json.string(input)).get());
        require(sink->offset == sink->expected.size());
      }
      measurement.report(std::string(kind) + " write " + std::to_string(size) + " B",
                         static_cast<double>(count));
    }
  }
}

void benchmark_url_decode(std::size_t iterations) {
  std::string plain;
  for (int i = 0; i < 256; ++i) plain += "path segment/with+symbols?&=";
  const auto encoded = chhttp::url_encode(plain, true);
  Measurement measurement;
  for (std::size_t i = 0; i < iterations; ++i) {
    auto decoded = chhttp::url_decode(encoded, true);
    require(decoded && *decoded == plain);
  }
  measurement.report("URL decode escaped query", static_cast<double>(iterations));
}

void benchmark_sse_format(std::size_t iterations) {
  chhttp::SseEvent event{.data = std::string(256, 's'), .event = "update",
                       .id = "42", .retry = std::chrono::milliseconds(1000)};
  const std::string expected = "event: update\nid: 42\nretry: 1000\ndata: " + event.data + "\n\n";
  Measurement measurement;
  for (std::size_t i = 0; i < iterations; ++i)
    require(chhttp::format_sse(event) == expected);
  measurement.report("SSE format 256-byte events", static_cast<double>(iterations));
}

void benchmark_event_matrix(std::size_t iterations) {
  for (std::size_t size : {0u, 32u, 256u, 4096u}) {
    for (const std::string ending : {"\n", "\r", "\r\n"}) {
      const std::string payload(size, 's');
      const std::string wire = "data: " + payload + ending + ending;
      for (bool fragmented : {false, true}) {
        chhttp::SseParser parser;
        std::size_t count = 0;
        parser.on_message([&](const chhttp::SseEvent &event) {
          require(event.data == payload);
          ++count;
        });
        Measurement measurement;
        for (std::size_t i = 0; i < iterations; ++i) {
          if (fragmented) {
            for (std::size_t offset = 0; offset < wire.size(); offset += 31)
              require(!parser.feed(std::string_view(wire).substr(offset, 31)));
          } else require(!parser.feed(wire));
        }
        require(count == iterations && !parser.finish());
        const std::string name = "SSE " + std::to_string(size) + " bytes " +
            (ending == "\n" ? "LF" : ending == "\r" ? "CR" : "CRLF") +
            (fragmented ? " split31" : " whole");
        measurement.report(name.c_str(), static_cast<double>(iterations));
      }
    }
  }
}

void benchmark_event_batch(std::size_t iterations) {
  for (std::size_t size : {0u, 32u, 256u}) {
    for (const std::string ending : {"\n", "\r", "\r\n"}) {
      const std::string payload(size, 's');
      const std::string wire = "data: " + payload + ending + ending;
      std::string batch;
      for (int i = 0; i < 256; ++i) batch += wire;
      std::size_t count = 0;
      chhttp::SseParser parser;
      parser.on_message([&](const auto &event) { require(event.data == payload); ++count; });
      Measurement measurement;
      for (std::size_t i = 0; i < iterations; ++i) require(!parser.feed(batch));
      require(count == iterations * 256 && !parser.finish());
      const auto label = "SSE batch " + std::to_string(size) + " bytes " +
          (ending == "\n" ? "LF" : ending == "\r" ? "CR" : "CRLF");
      measurement.report(label.c_str(), static_cast<double>(count));
    }
  }
}

void benchmark_multipart(std::size_t iterations) {
  {
    const chhttp::MultipartForm form{{.name = "field", .content = "small value"}};
    Measurement measurement;
    for (std::size_t i = 0; i < iterations * 10; ++i) {
      const auto wire = chhttp::make_multipart(form);
      const auto boundary = std::string_view(wire.first).substr(std::string_view("multipart/form-data; boundary=").size());
      require(wire.first.starts_with("multipart/form-data; boundary=") &&
              boundary.starts_with("chhttp-") && wire.second.find("small value") != std::string::npos);
    }
    measurement.report("multipart automatic boundary", static_cast<double>(iterations) * 10);
  }
  for (std::size_t size : {256u, 65536u}) {
    chhttp::MultipartForm form;
    for (int i = 0; i < 16; ++i)
      form.push_back({.name = "field" + std::to_string(i), .filename = "payload.bin",
                      .content_type = "application/octet-stream", .content = std::string(size, 'm')});
    const auto expected = chhttp::make_multipart(form, "benchmark-boundary");
    const auto parsed = chhttp::parse_multipart(expected.second, expected.first);
    require(parsed && parsed->size() == form.size());
    for (std::size_t i = 0; i < form.size(); ++i)
      require((*parsed)[i].name == form[i].name && (*parsed)[i].filename == form[i].filename &&
              (*parsed)[i].content == form[i].content);
    const std::size_t repeats = size > 256 ? iterations / 16 : iterations;
    Measurement measurement;
    for (std::size_t i = 0; i < repeats; ++i) {
      const auto wire = chhttp::make_multipart(form, "benchmark-boundary");
      require(wire == expected);
    }
    const auto label = "multipart build 16 x " + std::to_string(size) + " bytes";
    measurement.report(label.c_str(), static_cast<double>(repeats));
    std::printf("    output size %zu capacity %zu bytes\n", expected.second.size(), expected.second.capacity());
  }
}

void benchmark_multipart_read(std::size_t iterations) {
  for (const std::size_t size : {256u, 65536u}) {
    const std::string payload(size, 'm');
    chhttp::MultipartForm form;
    for (int i = 0; i < 16; ++i)
      form.push_back({.name = "field" + std::to_string(i), .filename = "upload.bin",
                      .content_type = "application/octet-stream", .content = payload});
    const auto [type, wire] = chhttp::make_multipart(form, "benchmark-boundary");
    const auto repeats = size == 256 ? iterations : iterations / 16;
    const auto label = "16 x " + std::to_string(size) + " bytes";
    {
      Measurement measurement;
      for (std::size_t i = 0; i < repeats; ++i) {
        auto result = chhttp::parse_multipart(wire, type);
        require(result && result->size() == form.size());
        for (std::size_t j = 0; j < form.size(); ++j)
          require((*result)[j].name == form[j].name && (*result)[j].content == payload);
      }
      measurement.report("multipart buffered parse " + label, static_cast<double>(repeats));
    }
    {
      Measurement measurement;
      for (std::size_t i = 0; i < repeats; ++i) {
        chhttp::MultipartParser parser(type);
        std::size_t completed = 0;
        std::size_t bytes = 0;
        std::string_view remaining = wire;
        while (!remaining.empty()) {
          const auto chunk = remaining.substr(0, 16 * 1024);
          auto events = parser.feed(chunk);
          require(static_cast<bool>(events));
          for (const auto &event : *events) {
            require(event.part_index == completed && completed < form.size());
            if (event.type == chhttp::MultipartEventType::part_data) {
              require(event.data == std::string_view(payload).substr(bytes, event.data.size()));
              bytes += event.data.size();
            } else {
              require(event.part.name == form[completed].name);
              if (event.type == chhttp::MultipartEventType::part_end) {
                require(bytes == size);
                bytes = 0;
                ++completed;
              }
            }
          }
          remaining.remove_prefix(chunk.size());
        }
        require(completed == form.size() && parser.finish());
      }
      measurement.report("multipart streaming parse " + label, static_cast<double>(repeats));
    }
  }
}

void benchmark_chunked(std::size_t iterations, std::string_view size_line = "8") {
  std::string wire = "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n";
  for (int i = 0; i < 4096; ++i) {
    wire += size_line;
    wire += "\r\n12345678\r\n";
  }
  wire += "0\r\nX-End: yes\r\n\r\n";
  auto runtime = std::make_shared<chhttp::detail::Runtime>();
  auto connection = std::make_shared<chhttp::detail::Connection>(runtime);
  auto run = [&]() -> chhttp::Task<void> {
    co_await chhttp::detail::resume_on(runtime);
    Measurement measurement;
    for (std::size_t i = 0; i < iterations; ++i) {
      chhttp::detail::ReadBuffer buffer;
      buffer.append_view(wire);
      auto response = co_await chhttp::detail::read_response(connection, buffer, "GET", {});
      require(response && response->body.size() == 4096 * 8 &&
              response->headers.get("X-End") == "yes" && buffer.empty());
    }
    measurement.report(size_line == "8" ? "HTTP parse 8-byte chunks" :
                       "HTTP parse chunks with extensions", static_cast<double>(iterations) * 4096);
  };
  run().get();
}

void benchmark_websocket_frames(std::size_t iterations, const std::string &name,
                                std::string payload, bool text = false,
                                std::size_t fragments = 1) {
  const auto part_size = payload.size() / fragments;
  require(part_size <= 65535 && part_size * fragments == payload.size());
  std::string frames;
  for (std::size_t part = 0; part < fragments; ++part) {
    const unsigned opcode = part == 0 ? (text ? 1 : 2) : 0;
    frames.push_back(static_cast<char>((part + 1 == fragments ? 0x80 : 0) | opcode));
    if (part_size <= 125) {
      frames.push_back(static_cast<char>(0x80 | part_size));
    } else {
      frames.push_back(static_cast<char>(0xfe));
      frames.push_back(static_cast<char>(part_size >> 8));
      frames.push_back(static_cast<char>(part_size & 255));
    }
    frames.append("\x01\x02\x03\x04", 4);
    for (std::size_t i = 0; i < part_size; ++i)
      frames.push_back(static_cast<char>(payload[part * part_size + i] ^ ((i % 4) + 1)));
  }
  const auto batch_size = std::min<std::size_t>(1024, (1024 * 264) / frames.size());
  std::string batch;
  batch.reserve(batch_size * frames.size());
  for (std::size_t i = 0; i < batch_size; ++i) batch += frames;
  const auto type = text ? chhttp::WebSocket::MessageType::text
                         : chhttp::WebSocket::MessageType::binary;
  Measurement measurement;
  for (std::size_t i = 0; i < iterations; ++i) {
    chhttp::detail::ReadBuffer buffer;
    buffer.append_view(batch);
    auto channel = chhttp::detail::make_websocket_channel(
        {}, std::move(buffer), false, {}, std::chrono::seconds(5));
    for (std::size_t j = 0; j < batch_size; ++j) {
      auto message = channel->read().get();
      require(message && message->data == payload && message->type == type);
    }
  }
  measurement.report(name, static_cast<double>(iterations) * batch_size);
}

void benchmark_websocket_echo(std::size_t scale, std::initializer_list<unsigned> sizes) {
  chhttp::Server server;
  server.websocket("/echo", [](const auto &, chhttp::WebSocket &socket) -> chhttp::Task<void> {
    while (auto message = co_await socket.read()) {
      if (!(co_await socket.send_text(message->data))) break;
    }
  });
  require(server.start("127.0.0.1", 0));
  auto socket = chhttp::AsyncWebSocketClient::connect(
      "ws://127.0.0.1:" + std::to_string(server.port()) + "/echo").get();
  require(static_cast<bool>(socket));
  for (const auto size : sizes) {
    const auto iterations = scale * std::min(4000u, 32u * 1024 * 1024 / size);
    const std::string data(size, 's');
    Measurement measurement;
    for (std::size_t i = 0; i < iterations; ++i) {
      require((*socket)->send_text(data).get());
      auto message = (*socket)->read().get();
      require(message && message->type == chhttp::WebSocket::MessageType::text &&
              message->data == data);
    }
    measurement.report("WebSocket text round trip " + std::to_string(size) + " B",
                       static_cast<double>(iterations));
  }
  (*socket)->close().get();
}

void benchmark_streaming(std::size_t iterations) {
  chhttp::ServerOptions options;
  options.auto_compress_response = false;
  chhttp::Server server(options);
  server.get("/stream", [](const auto &, auto &response) {
    response.set_stream("application/octet-stream",
        [](chhttp::StreamWriter &writer) -> chhttp::Task<void> {
          for (int i = 0; i < 4096; ++i)
            require(co_await writer.write("0123456789abcdef0123456789abcdef"));
        });
  });
  require(server.start("127.0.0.1", 0));
  chhttp::Client client("http://127.0.0.1:" + std::to_string(server.port()));
  Measurement measurement;
  for (std::size_t i = 0; i < iterations; ++i) {
    auto response = client.get("/stream");
    require(response && response->body.size() == 4096 * 32);
    for (std::size_t j = 0; j < response->body.size(); j += 32)
      require(std::string_view(response->body).substr(j, 32) == "0123456789abcdef0123456789abcdef");
  }
  measurement.report("stream 32-byte chunks over TCP", static_cast<double>(iterations) * 4096);
  server.stop();
}

void benchmark_event_transfer(std::size_t iterations) {
  constexpr std::size_t events_per_response = 256;
  const std::string payload(256, 's');
  std::string wire;
  for (std::size_t i = 0; i < events_per_response; ++i)
    wire.append("data: ").append(payload).append("\r\n\r\n");
  chhttp::ServerOptions options;
  options.auto_compress_response = false;
  chhttp::Server server(options);
  server.get("/events", [&](const auto &, auto &response) {
    response.set_content(wire, "text/event-stream");
  });
  require(server.start("127.0.0.1", 0));
  chhttp::Client client("http://127.0.0.1:" + std::to_string(server.port()));
  const auto receive = [&] {
    chhttp::SseParser parser;
    std::size_t count = 0;
    parser.on_message([&](const auto &event) {
      require(event.data == payload);
      ++count;
    });
    chhttp::RequestOptions request;
    request.on_data = [&](std::string_view bytes) { return !parser.feed(bytes); };
    auto response = client.get("/events", {}, std::move(request));
    require(response && response->status == 200 && !parser.finish() &&
            count == events_per_response);
  };
  receive();
  Measurement measurement;
  for (std::size_t i = 0; i < iterations; ++i) receive();
  measurement.report("TCP receive 256-byte SSE events",
                     static_cast<double>(iterations) * events_per_response);
  server.stop();
}

void benchmark_query_transfer(std::size_t iterations) {
  chhttp::Params params;
  for (std::size_t i = 0; i < 16; ++i)
    params.emplace_back("field" + std::to_string(i), i % 4 ? "plain" : "x y/z");
  const auto target = "/query?" + chhttp::make_query(params);
  chhttp::Server server;
  server.get("/query", [&](const auto &request, auto &response) {
    require(request.query == params);
    response.set_content("ok");
  });
  require(server.start("127.0.0.1", 0));
  chhttp::Client client("http://127.0.0.1:" + std::to_string(server.port()));
  const auto receive = [&] {
    auto response = client.get(target);
    require(response && response->status == 200 && response->body == "ok");
  };
  receive();
  Measurement measurement;
  for (std::size_t i = 0; i < iterations; ++i) receive();
  measurement.report("TCP GET with 16 mixed query fields", static_cast<double>(iterations));
  server.stop();
}

void benchmark_keep_alive_requests(std::size_t iterations) {
  chhttp::ServerOptions options;
  options.auto_compress_response = false;
  chhttp::Server server(options);
  server.get("/ping", [](const chhttp::Request &, chhttp::Response &response) {
    response.set_content("pong");
  });
  server.route("GET", "/users/:id", [](const chhttp::Request &request,
                                       chhttp::Response &response) {
    response.set_content("user:" + request.path_params.at("id"));
  });
  require(server.start("127.0.0.1", 0));
  chhttp::Client client("http://127.0.0.1:" + std::to_string(server.port()));
  for (int index = 0; index < 64; ++index) require(static_cast<bool>(client.get("/ping")));
  Measurement measurement;
  for (std::size_t index = 0; index < iterations; ++index) {
    const bool ping = (index & 1U) != 0;
    auto response = client.get(ping ? "/ping" : "/users/7");
    require(response && response->body == (ping ? "pong" : "user:7"));
  }
  measurement.report("keep-alive requests (1 connection)",
                     static_cast<double>(iterations));
  server.stop();
}

// ---------------------------------------------------------------------------
// Server scalability: the same request at increasing connection counts. Once the
// server loop saturates, extra connections stop helping and per-request CPU cost
// becomes the throughput limit.
// ---------------------------------------------------------------------------
void benchmark_connection_scaling(std::size_t iterations, unsigned connections) {
  chhttp::ServerOptions options;
  options.auto_compress_response = false;
  chhttp::Server server(options);
  server.get("/ping", [](const chhttp::Request &, chhttp::Response &response) {
    response.set_content("pong");
  });
  require(server.start("127.0.0.1", 0));
  const auto url = "http://127.0.0.1:" + std::to_string(server.port());
  std::atomic_size_t completed{0};
  const std::size_t per_connection = iterations / connections;
  Measurement measurement;
  std::vector<std::thread> threads;
  threads.reserve(connections);
  for (unsigned index = 0; index < connections; ++index) {
    threads.emplace_back([&] {
      chhttp::Client client(url);
      for (std::size_t request = 0; request < per_connection; ++request) {
        auto response = client.get("/ping");
        if (response && response->body == "pong")
          completed.fetch_add(1, std::memory_order_relaxed);
      }
    });
  }
  for (auto &thread : threads) thread.join();
  require(completed.load() == per_connection * connections);
  measurement.report("requests over " + std::to_string(connections) + " connections",
                     static_cast<double>(completed.load()));
  server.stop();
}

// ---------------------------------------------------------------------------
// Static file delivery: exercises the file pool, the socket writer and the
// directory-traversal checks.
// ---------------------------------------------------------------------------
void benchmark_static_file(std::size_t size, std::size_t iterations) {
  const auto directory = working_directory("chhttp-bench-static");
  const auto path = std::filesystem::path(directory) / "payload.bin";
  {
    const std::string payload(size, 'x');
    std::ofstream output(path, std::ios::binary);
    output.write(payload.data(), static_cast<std::streamsize>(payload.size()));
  }
  chhttp::ServerOptions options;
  options.auto_compress_response = false;
  chhttp::Server server(options);
  server.mount("/static", directory);
  require(server.start("127.0.0.1", 0));
  chhttp::Client client("http://127.0.0.1:" + std::to_string(server.port()));
  std::size_t transferred = 0;
  {
    Measurement measurement;
    for (std::size_t index = 0; index < iterations; ++index) {
      auto response = client.get("/static/payload.bin");
      require(response && response->body.size() == size);
      transferred += response->body.size();
    }
    measurement.report("static file " + std::to_string(size / 1024) + " KiB",
                       static_cast<double>(iterations));
    measurement.report_throughput(static_cast<double>(transferred));
  }
  server.stop();
}

// ---------------------------------------------------------------------------
// Large buffered request and response bodies.
// ---------------------------------------------------------------------------
void benchmark_body_transfer(std::size_t size, std::size_t iterations) {
  chhttp::ServerOptions options;
  options.auto_compress_response = false;
  chhttp::Server server(options);
  server.post("/echo", [](const chhttp::Request &request,
                          chhttp::Response &response) {
    response.body = request.body;
  });
  require(server.start("127.0.0.1", 0));
  chhttp::Client client("http://127.0.0.1:" + std::to_string(server.port()));
  const std::string payload(size, 'b');
  std::size_t transferred = 0;
  {
    Measurement measurement;
    for (std::size_t index = 0; index < iterations; ++index) {
      auto response = client.post("/echo", payload, "application/octet-stream");
      require(response && response->body == payload);
      transferred += response->body.size();
    }
    measurement.report("buffered echo " + std::to_string(size / 1024) + " KiB",
                       static_cast<double>(iterations));
    measurement.report_throughput(static_cast<double>(transferred));
  }
  server.stop();
}

// ---------------------------------------------------------------------------
// Route lookup against a large table with literal, parameterised and wildcard
// routes, mixing hits at the front and the back of the registration order.
// ---------------------------------------------------------------------------
void benchmark_route_table(std::size_t routes, std::size_t iterations) {
  chhttp::ServerOptions options;
  options.auto_compress_response = false;
  chhttp::Server server(options);
  for (std::size_t index = 0; index < routes; ++index) {
    server.get("/literal/" + std::to_string(index),
               [](const chhttp::Request &, chhttp::Response &response) {
                 response.set_content("literal");
               });
    server.post("/literal/" + std::to_string(index),
                [](const chhttp::Request &, chhttp::Response &response) {
                  response.set_content("literal");
                });
    server.get("/item/" + std::to_string(index) + "/:id",
               [](const chhttp::Request &request, chhttp::Response &response) {
                 response.set_content(request.path_params.at("id"));
               });
  }
  server.get("/assets/*", [](const chhttp::Request &request,
                             chhttp::Response &response) {
    response.set_content(request.path_params.at("wildcard"));
  });
  require(server.start("127.0.0.1", 0));
  chhttp::Client client("http://127.0.0.1:" + std::to_string(server.port()));
  const auto target = "/literal/" + std::to_string(routes / 2);
  const auto parameterised = "/item/" + std::to_string(routes / 2) + "/42";
  for (int index = 0; index < 32; ++index) require(static_cast<bool>(client.get(target)));
  Measurement measurement;
  for (std::size_t index = 0; index < iterations; ++index) {
    const auto choice = index % 3;
    auto response = client.get(choice == 0 ? target : choice == 1 ? parameterised : "/assets/a/b/c");
    require(response && response->body == (choice == 0 ? "literal" : choice == 1 ? "42" : "a/b/c"));
  }
  measurement.report("routing across " + std::to_string(routes * 3 + 1) + " routes",
                     static_cast<double>(iterations));
  server.stop();
}

void benchmark_parameter_routes(std::size_t iterations) {
  chhttp::Server server;
  for (int i = 0; i < 64; ++i) {
    server.get("/projects/:project/action/" + std::to_string(i),
               [](const auto &req, auto &res) { res.body = req.path_params.at("project"); });
  }
  require(server.start("127.0.0.1", 0));
  chhttp::Client client("http://127.0.0.1:" + std::to_string(server.port()));
  const std::string id = "f99bac48-3980-46ee-92d4-8ee0886e3dd4";
  const auto target = "/projects/" + id + "/action/63";
  Measurement measurement;
  for (std::size_t i = 0; i < iterations; ++i) {
    auto response = client.get(target);
    require(response && response->body == id);
  }
  measurement.report("64 routes sharing a parameter", static_cast<double>(iterations));
}

void configure_tls(chhttp::ServerOptions &server, chhttp::ClientOptions &client,
                   const std::filesystem::path &directory) {
  server.tls = chhttp::TlsServerOptions{.certificate_file = directory / "cert.pem",
                                        .private_key_file = directory / "key.pem"};
  client.tls.ca_file = directory / "cert.pem";
  client.tls.use_system_certificates = false;
}

#ifdef CHHTTP_HAS_TLS
// Compare active records separately from handshake and idle costs. Multiple
// concurrent connections exercise buffer reuse on a shared event loop.
void benchmark_tls_streaming(std::size_t batches, const char *directory,
                             std::size_t block_size, std::size_t blocks) {
  constexpr std::size_t connections = 4;
  chhttp::ServerOptions options;
  chhttp::ClientOptions client_options;
  configure_tls(options, client_options, directory);
  options.auto_compress_response = false;
  options.keep_alive_max_requests = batches + 2;
  client_options.max_connections_per_origin = connections;
  client_options.connection_pool_size = connections;
  const std::string block(block_size, 's');
  const std::string expected(block_size * blocks, 's');
  chhttp::Server server(options);
  server.get("/stream", [&](const auto &, auto &response) {
    response.set_stream("application/octet-stream",
        [&](chhttp::StreamWriter &writer) -> chhttp::Task<void> {
          for (std::size_t i = 0; i < blocks; ++i) require(co_await writer.write(block));
        });
  });
  require(server.start("127.0.0.1", 0));
  chhttp::AsyncClient client("https://127.0.0.1:" + std::to_string(server.port()), client_options);
  const auto batch = [&] {
    std::vector<chhttp::Task<chhttp::ResponseResult>> pending;
    pending.reserve(connections);
    for (std::size_t i = 0; i < connections; ++i) pending.push_back(client.get("/stream"));
    for (auto &task : pending) {
      auto response = task.get();
      require(response && response->status == 200 && response->body == expected);
    }
  };
  batch();
  batch();
  Measurement measurement;
  for (std::size_t i = 0; i < batches; ++i) batch();
  measurement.report("HTTPS stream " + std::to_string(block_size) + " B (4 connections)",
                     static_cast<double>(batches) * connections * blocks);
  server.stop();
}
#endif

// ---------------------------------------------------------------------------
// Memory: what a keep-alive connection costs while it is open. Both ends of the
// loopback pair are in this process, so the delta covers the server session and
// the client lease together. A server gate holds every request until all
// connections are established, which forces the pool to keep them all.
// ---------------------------------------------------------------------------
void benchmark_idle_connections(std::size_t connections, bool large = false,
                                const char *tls_directory = nullptr) {
  chhttp::ServerOptions options;
  options.auto_compress_response = false;
  chhttp::ClientOptions client_options;
  if (tls_directory) configure_tls(options, client_options, tls_directory);
  chhttp::Server server(options);
  std::atomic_size_t arrived{0};
  require(connections > 0);
  std::mutex ports_mutex;
  std::vector<std::uint16_t> ports(connections);
  std::vector<std::uint16_t> reused_ports(connections);
  const std::string payload(large ? 24 * 1024 : 0, 'p');
  const auto gate = [&](const chhttp::Request &request,
                        chhttp::Response &response) -> chhttp::Task<void> {
    const auto index = arrived.fetch_add(1);
    require(index < connections);
    const bool ping = request.path == "/ping";
    {
      std::lock_guard lock(ports_mutex);
      (ping ? reused_ports : ports)[index] = request.remote_port;
    }
    const auto deadline = Clock::now() + std::chrono::seconds(10);
    while (arrived.load() < connections && Clock::now() < deadline)
      co_await chhttp::sleep_for(std::chrono::milliseconds(1));
    require(arrived.load() == connections);
    require(ping ? request.body.empty() : request.body == payload);
    response.set_content(ping ? "pong" : large ? payload : "open");
  };
  server.get_async("/gate", gate);
  server.post_async("/gate", gate);
  server.get_async("/ping", gate);
  require(server.start("127.0.0.1", 0));
  client_options.max_connections_per_origin = connections;
  client_options.connection_pool_size = connections;
  const auto baseline = current_resident_bytes();
  const auto heap_baseline = heap_usage();
  std::size_t idle_bytes = 0;
  std::size_t reused_bytes = 0;
  HeapUsage idle_heap{};
  HeapUsage reused_heap{};
  {
    const std::string scheme = tls_directory ? "https://" : "http://";
    chhttp::AsyncClient client(scheme + "127.0.0.1:" + std::to_string(server.port()),
                               client_options);
    const auto batch = [&](bool reuse) {
      arrived = 0;
      std::vector<chhttp::Task<chhttp::ResponseResult>> pending;
      pending.reserve(connections);
      for (std::size_t index = 0; index < connections; ++index) {
        if (large && !reuse)
          pending.push_back(client.post("/gate", payload, "application/octet-stream"));
        else
          pending.push_back(client.get(reuse ? "/ping" : "/gate"));
      }
      for (auto &task : pending) {
        auto response = task.get();
        require(response && response->status == 200);
        require(reuse ? response->body == "pong"
                      : large ? response->body == payload : response->body == "open");
      }
    };
    batch(false);
    if (tls_directory || large)
      std::this_thread::sleep_for(std::chrono::milliseconds(350));
    idle_bytes = current_resident_bytes();
    idle_heap = heap_usage();
    // Gate the second batch too. A sequential loop can reuse a single socket.
    batch(true);
    reused_bytes = current_resident_bytes();
    reused_heap = heap_usage();
    std::lock_guard lock(ports_mutex);
    std::sort(ports.begin(), ports.end());
    std::sort(reused_ports.begin(), reused_ports.end());
    require(ports == reused_ports && ports.front() != 0 &&
            std::adjacent_find(ports.begin(), ports.end()) == ports.end());
  }
  // The client is destroyed here: every pooled socket has been closed.
  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  const auto released = current_resident_bytes();
  {
    std::printf("idle keep-alive connections: %zu (%s%s)\n", connections,
                tls_directory ? "HTTPS" : "HTTP", large ? " after 24 KiB bodies" : "");
    report_memory("resident baseline", baseline, baseline);
    report_memory("all idle", idle_bytes, baseline);
    report_memory("after reuse", reused_bytes, baseline);
    report_memory("after close", released, baseline);
    const auto per_connection = [&](std::size_t bytes) {
      return connections == 0
                 ? 0.0
                 : (static_cast<double>(bytes) - static_cast<double>(baseline)) /
                       static_cast<double>(connections) / 1024.0;
    };
    std::printf("    %.1f KiB resident per idle connection (both ends in-process)\n",
                per_connection(idle_bytes));
    if (heap_baseline.available() && idle_heap.available()) {
      report_heap("heap baseline", heap_baseline, heap_baseline);
      report_heap("heap all idle", idle_heap, heap_baseline);
      report_heap("heap after reuse", reused_heap, heap_baseline);
      const auto per_heap = [&](HeapUsage value) {
        return connections == 0
                   ? 0.0
                   : (static_cast<double>(value.in_use) -
                      static_cast<double>(heap_baseline.in_use)) /
                         static_cast<double>(connections) / 1024.0;
      };
      std::printf(
          "    %.2f KiB live, %.2f blocks per idle connection (both ends)\n",
          per_heap(idle_heap),
          connections == 0
              ? 0.0
              : (static_cast<double>(idle_heap.blocks) -
                 static_cast<double>(heap_baseline.blocks)) /
                    static_cast<double>(connections));
    }
  }
  server.stop();
}

// Capacity remains observable after the HTTP reader hands the body to the caller.
void benchmark_body_capacity() {
  chhttp::Server server({.auto_compress_response = false});
  server.post_async("/", [](const auto &request, auto &response) -> chhttp::Task<void> {
    response.body = request.body;
    co_return;
  });
  require(server.start("127.0.0.1", 0));
  chhttp::Client client("http://127.0.0.1:" + std::to_string(server.port()));
  for (const auto size : {64u, 65u, 96u, 128u, 300u, 512u, 513u, 1024u, 1152u}) {
    const std::string payload(size * 1024, 'x');
    auto response = client.post("/", payload, "application/octet-stream");
    require(response && response->status == 200 && response->body == payload);
    std::printf("    %u KiB response, %zu bytes of string capacity\n",
                size, response->body.capacity());
  }
}

// ---------------------------------------------------------------------------
// Memory: streamed request bodies must stay bounded. `connections` uploads of
// `payload_bytes` are held in flight while the server drains them slowly, and
// the resident set is sampled at that moment. A buffered reader would need
// connections * payload_bytes of heap here.
// ---------------------------------------------------------------------------
void benchmark_streaming_memory(std::size_t connections, std::size_t payload_bytes) {
  chhttp::ServerOptions options;
  options.auto_compress_response = false;
  chhttp::Server server(options);
  std::atomic_size_t consuming{0};
  std::atomic_uint64_t received{0};
  server.post_stream("/drain", [&](chhttp::Request &, chhttp::RequestBodyStream &body,
                                   chhttp::Response &response) -> chhttp::Task<void> {
    consuming.fetch_add(1);
    auto error = co_await body.consume(
        [&](std::string_view data) -> chhttp::Task<bool> {
          received.fetch_add(data.size(), std::memory_order_relaxed);
          // Slow consumer: backpressure keeps the payload in the sockets
          // rather than in library buffers.
          co_await chhttp::sleep_for(std::chrono::milliseconds(1));
          co_return true;
        });
    consuming.fetch_sub(1);
    if (error)
      response.status = 400;
    else
      response.set_content("drained");
    co_return;
  });
  if (!server.start("127.0.0.1", 0)) {
    throw std::runtime_error("streaming-memory benchmark: server did not start");
  }
  chhttp::ClientOptions client_options;
  client_options.max_connections_per_origin = connections;
  client_options.connection_pool_size = connections;
  const auto baseline = current_resident_bytes();
  const auto heap_baseline = heap_usage();
  std::size_t in_flight_bytes = 0;
  HeapUsage in_flight_heap{};
  bool completed = false;
  {
    chhttp::AsyncClient client("http://127.0.0.1:" + std::to_string(server.port()),
                               client_options);
    std::vector<chhttp::Task<chhttp::ResponseResult>> pending;
    pending.reserve(connections);
    for (std::size_t index = 0; index < connections; ++index) {
      chhttp::Request request;
      request.method = "POST";
      request.target = "/drain";
      request.set_stream_body(
          [payload_bytes](chhttp::StreamWriter &writer) -> chhttp::Task<void> {
            const std::string chunk(64 * 1024, 'm');
            std::uint64_t remaining = payload_bytes;
            while (remaining > 0 && writer.open()) {
              const auto count = static_cast<std::size_t>(
                  std::min<std::uint64_t>(remaining, chunk.size()));
              if (!co_await writer.write(
                      std::string_view(chunk).substr(0, count)))
                break;
              remaining -= count;
            }
          },
          payload_bytes);
      pending.push_back(client.request(std::move(request)));
    }
    // Wait until every handler is consuming, then sample while the payloads are
    // genuinely in flight.
    const auto deadline = Clock::now() + std::chrono::seconds(30);
    while (consuming.load() < connections && Clock::now() < deadline)
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    in_flight_bytes = current_resident_bytes();
    in_flight_heap = heap_usage();
    bool ok = consuming.load() == connections;
    for (auto &task : pending) {
      auto response = task.get();
      ok = response && response->status == 200 && response->body == "drained" && ok;
    }
    completed = ok && received.load() == connections * payload_bytes;
  }
  server.stop();
  const double payload_mib =
      static_cast<double>(connections) * static_cast<double>(payload_bytes) /
      1048576.0;
  if (completed) {
    std::printf("streamed uploads in flight: %zu x %.1f MiB (%.1f MiB payload)\n",
                connections, static_cast<double>(payload_bytes) / 1048576.0,
                payload_mib);
    report_memory("resident baseline", baseline, baseline);
    report_memory("while in flight", in_flight_bytes, baseline);
    if (heap_baseline.available() && in_flight_heap.available())
      report_heap("heap while in flight", in_flight_heap, heap_baseline);
    std::printf("    resident growth is %.2f%% of the payload volume\n",
                payload_mib > 0
                    ? (static_cast<double>(in_flight_bytes) -
                       static_cast<double>(baseline)) /
                          (payload_mib * 1048576.0) * 100.0
                    : 0.0);
  } else {
    throw std::runtime_error("streaming-memory benchmark: transfer failed");
  }
}

} // namespace

int main(int argc, char **argv) {
  if (argc > 1 && std::string_view(argv[1]) == "--help") {
    std::printf("usage: %s [scale] [case-substring]\n\n"
                "  scale            multiplies every operation count (default 1)\n"
                "  case-substring   run only cases whose name contains this text\n\n"
                "cases:\n"
                "  parse        request-head parsing\n"
                "  chunked      buffered chunked-body parsing\n"
                "  base64-feeds  incremental Base64 across fragment sizes\n"
                "  base64-sizes  Base64 encode/decode for short and medium inputs\n"
                "  encoding     streaming Base64 encode and decode\n"
                "  sse          SSE event parsing\n"
                "  websocket    buffered masked WebSocket frame parsing\n"
                "  ws-messages  text and fragmented WebSocket messages\n"
                "  ws-matrix    binary sizes and mixed UTF-8 text\n"
                "  ws-large     large text frames over TCP around length boundaries\n"
                "  ws-rtt       text message round trips over TCP\n"
                "  streaming    small streamed chunks over TCP\n"
                "  keep-alive   single-connection round trips\n"
                "  event-matrix  SSE payload/ending/fragmentation matrix\n"
                "  event-batch   SSE LF/CR/CRLF batched inputs\n"
                "  event-wire    SSE event delivery over loopback TCP\n"
                "  query-wire    mixed query fields over loopback TCP\n"
                "  form-read    buffered and streaming multipart parsing\n"
                "  multipart     small/large multipart construction\n"
                "  query-fields  plain, mixed and escaped parameter lists\n"
                "  head-fields  request heads of varying field counts and widths\n"
#ifdef CHHTTP_HAS_COMPRESSION
                "  compression  buffered compression and decompression by format and size\n"
                "  content-decode  HTTP content decoding by format, size and delivery mode\n"
#endif
                "  url-resolve  origin-form, relative and absolute targets\n"
                "  url-encode   URL encoding and query construction\n"
                "  body-writers  SSE and JSON writes to a checking sink\n"
                "  url-decode   percent/plus decoding of escaped query values\n"
                "  sse-format   format events with data, type, ID and retry\n"
                "  1-conn       60k requests over 1 connection\n"
                "  8-conn       60k requests over 8 connections\n"
                "  64-conn      120k requests over 64 connections\n"
                "  small-file   1 KiB mounted file delivery\n"
                "  static       static file delivery\n"
                "  echo         buffered request/response bodies\n"
                "  parameter-routes  routes sharing a parameter and different suffixes\n"
                "  routing      large route table\n"
                "  memory-idle  resident memory per idle keep-alive connection\n"
                "  memory-capacity  retained string capacity for buffered responses\n"
                "  memory-body  idle connections after 24 KiB uploads and responses\n"
#ifdef CHHTTP_HAS_TLS
                "  tls-streaming  concurrent 64 B and 16 KiB HTTPS writes (pass certificate directory)\n"
                "  memory-tls   HTTPS idle connections (pass cert.pem/key.pem directory as third argument)\n"
                "  memory-tls-body  HTTPS idle connections after 24 KiB uploads and responses\n"
#endif
                "  memory-stream  resident memory for streamed uploads in flight\n",
                argv[0]);
    return 0;
  }
  const std::size_t scale = argc > 1 ? std::strtoul(argv[1], nullptr, 10) : 1;
  if (scale == 0) {
    std::printf("usage: %s [scale] [case-substring]\n", argv[0]);
    return 2;
  }
  const std::string_view selector = argc > 2 ? argv[2] : "";
  const auto selected = [&](std::string_view name) {
    return selector.empty() || name.find(selector) != std::string_view::npos;
  };
  std::printf("chhttp benchmarks (scale %zu), peak resident %.1f MiB\n\n", scale,
              static_cast<double>(peak_resident_bytes()) / 1048576.0);
  if (selected("head-fields")) benchmark_header_shapes(40000 * scale);
#ifdef CHHTTP_HAS_COMPRESSION
  if (selected("compression")) benchmark_compression(scale);
  if (selected("content-decode")) benchmark_content_decode(scale);
#endif
  if (selected("event-wire")) benchmark_event_transfer(600 * scale);
  if (selected("query-wire")) benchmark_query_transfer(3000 * scale);
  if (selected("event-batch")) benchmark_event_batch(1000 * scale);
  if (selected("form-read")) benchmark_multipart_read(4000 * scale);
  if (selected("multipart")) benchmark_multipart(10000 * scale);
  if (selected("event-matrix")) benchmark_event_matrix(20000 * scale);
  if (selected("query-fields")) benchmark_query(100000 * scale);
  if (selected("url-resolve")) benchmark_url_resolution(300000 * scale);
  if (selected("url-encode")) benchmark_url_encode(400000 * scale);
  if (selected("body-writers")) benchmark_body_writers(60000 * scale);
  if (selected("url-decode")) benchmark_url_decode(10000 * scale);
  if (selected("sse-format")) benchmark_sse_format(1000000 * scale);
  if (selected("parse")) benchmark_parse(200000 * scale);
  if (selected("chunked")) {
    benchmark_chunked(256 * scale);
    benchmark_chunked(256 * scale, "0008;part=one");
  }
  if (selected("base64-feeds")) benchmark_base64_feeds(40 * scale);
  if (selected("base64-sizes")) {
    for (std::size_t size : {3u, 32u, 48u, 51u, 75u, 93u, 96u, 127u, 192u, 1024u, 4095u}) {
      const auto iterations = std::min<std::size_t>(500000, 16 * 1024 * 1024 / size);
      benchmark_encoding(iterations * scale, size);
    }
  }
  if (selected("encoding")) benchmark_encoding(2048 * scale);
  if (selected("sse")) benchmark_sse(4096 * scale);
  if (selected("websocket"))
    benchmark_websocket_frames(512 * scale, "WebSocket parse masked 256-byte frames",
                               std::string(256, 'w'));
  if (selected("ws-rtt")) benchmark_websocket_echo(scale, {32u, 4096u});
  if (selected("ws-large"))
    benchmark_websocket_echo(scale, {65535u, 65536u, 65537u, 81920u, 131072u,
                                     307200u, 524288u, 525312u, 1048576u});
  if (selected("ws-matrix")) {
    for (const auto size : {0u, 24u, 125u, 126u, 1024u, 16384u}) {
      benchmark_websocket_frames(192 * scale, "WebSocket binary " + std::to_string(size),
                                 std::string(size, 'w'));
    }
    for (const std::string_view unit : {"\xc2\xa3", "\xe2\x82\xac"}) {
      std::string data;
      for (int i = 0; i < 128; ++i) data += unit;
      benchmark_websocket_frames(192 * scale, "WebSocket UTF-8 width " + std::to_string(unit.size()),
                                 data, true);
    }
    for (const std::string_view unit : {"a\xc2\xa3", "ab\xe2\x82\xac", "abcdefghi\xf0\x9f\x98\x80"}) {
      std::string data;
      for (int i = 0; i < 128; ++i) data += unit;
      benchmark_websocket_frames(192 * scale, "WebSocket mixed UTF-8 " + std::to_string(unit.size()),
                                 data, true);
    }
  }
  if (selected("ws-messages")) {
    for (const auto size : {8u, 256u, 4096u}) {
      std::string data(size, 'a');
      benchmark_websocket_frames(192 * scale, "WebSocket ASCII " + std::to_string(size),
                                 data, true);
      for (std::size_t i = 0; i < size; i += 4)
        data.replace(i, 4, "\xf0\x9f\x98\x80", 4);
      benchmark_websocket_frames(192 * scale, "WebSocket UTF-8 " + std::to_string(size),
                                 data, true);
    }
    benchmark_websocket_frames(192 * scale, "WebSocket 16 binary fragments",
                               std::string(4096, 'w'), false, 16);
  }
  if (selected("streaming")) benchmark_streaming(32 * scale);
  if (selected("keep-alive")) benchmark_keep_alive_requests(20000 * scale);
  if (selected("1-conn")) benchmark_connection_scaling(60000 * scale, 1);
  if (selected("8-conn")) benchmark_connection_scaling(60000 * scale, 8);
  if (selected("64-conn")) benchmark_connection_scaling(120000 * scale, 64);
  if (selected("small-file")) benchmark_static_file(1024, 4000 * scale);
  if (selected("static")) benchmark_static_file(1024 * 1024, 200 * scale);
  if (selected("echo")) benchmark_body_transfer(512 * 1024, 200 * scale);
  if (selected("parameter-routes")) benchmark_parameter_routes(10000 * scale);
  if (selected("routing")) benchmark_route_table(64, 20000 * scale);
  if (selected("memory-idle")) benchmark_idle_connections(64 * scale);
  if (selected("memory-capacity")) benchmark_body_capacity();
  if (selected("memory-body")) benchmark_idle_connections(64 * scale, true);
#ifdef CHHTTP_HAS_TLS
  if (selector == "memory-tls" || selector == "memory-tls-body" || selector == "tls-streaming") {
    if (argc < 4) {
      std::fprintf(stderr, "%s requires a certificate directory\n", argv[2]);
      return 2;
    }
    if (selector == "tls-streaming") {
      benchmark_tls_streaming(16 * scale, argv[3], 64, 1024);
      benchmark_tls_streaming(16 * scale, argv[3], 16 * 1024, 64);
    } else {
      benchmark_idle_connections(64 * scale, selector == "memory-tls-body", argv[3]);
    }
  }
#endif
  if (selected("memory-stream"))
    benchmark_streaming_memory(16 * scale, 4 * 1024 * 1024);
  std::printf("\npeak resident after run %.1f MiB\n",
              static_cast<double>(peak_resident_bytes()) / 1048576.0);
  return 0;
}
