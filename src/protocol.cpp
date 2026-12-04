#include "detail.hpp"

#ifdef CHHTTP_HAS_TLS
#include <openssl/err.h>
#endif

#ifdef CHHTTP_HAS_COMPRESSION
#include <brotli/decode.h>
#include <zlib.h>
#include <zstd.h>
#endif

#if defined(__aarch64__) && defined(__ARM_NEON)
#include <arm_neon.h>
#endif

#include <charconv>
#include <cstring>
#include <iomanip>
#include <limits>
#include <type_traits>

namespace chhttp::detail {
namespace {

// memcpy permits unaligned payloads without aliasing violations. Constructing
// the repeated key from bytes keeps this identical on either byte order.
void apply_websocket_mask(char *output, const char *input, std::size_t size,
                          const std::array<unsigned char, 4> &mask) noexcept {
  std::uint64_t key;
  std::array<unsigned char, 8> repeated{};
  std::memcpy(repeated.data(), mask.data(), 4);
  std::memcpy(repeated.data() + 4, mask.data(), 4);
  std::memcpy(&key, repeated.data(), sizeof(key));
  std::size_t offset = 0;
  // Load before storing so the same loop also works for in-place masks.
  for (; size - offset >= 32; offset += 32) {
    std::array<std::uint64_t, 4> words;
    std::memcpy(words.data(), input + offset, sizeof(words));
    for (auto &word : words) word ^= key;
    std::memcpy(output + offset, words.data(), sizeof(words));
  }
  for (; size - offset >= sizeof(key); offset += sizeof(key)) {
    std::uint64_t word;
    std::memcpy(&word, input + offset, sizeof(word));
    word ^= key;
    std::memcpy(output + offset, &word, sizeof(word));
  }
  for (; offset < size; ++offset)
    output[offset] = input[offset] ^ static_cast<char>(mask[offset % 4]);
}

struct ParsedHead {
  // Borrows the head bytes, so a caller must finish with the fields before it
  // advances the read buffer. Every other member owns its storage.
  std::string_view start_line;
  Headers headers;
  std::optional<std::uint64_t> content_length;
  bool chunked{false};
  std::size_t hosts{0};
  bool invalid_host{false};
  bool connection_close{false};
  bool connection_keep_alive{false};
  bool has_expect{false};
  bool expect_continue{false};
};

using TimePoint = std::chrono::steady_clock::time_point;

Task<Result<Connection::ReadChunk>> checked_read(
    const std::shared_ptr<Connection> &connection,
    const HttpReadOptions &options, std::optional<TimePoint> phase_deadline,
    std::string_view phase) {
  if (options.cancelled && options.cancelled())
    co_return ErrorInfo{Error::cancelled, "Request cancelled"};
  auto timeout = options.read_timeout;
  // The deadline messages are only materialised when a deadline actually
  // shortens the wait, so the common read path builds no strings at all.
  std::string_view timeout_message = "Socket read timed out";
  std::string phase_message;
  if (options.deadline || phase_deadline) {
    const auto now = std::chrono::steady_clock::now();
    const auto apply_deadline = [&](const std::optional<TimePoint> &deadline,
                                    std::string_view message,
                                    bool phase_specific) -> ErrorInfo {
      if (!deadline) return {};
      if (*deadline <= now)
        return {Error::timeout, std::string(message)};
      const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
          *deadline - now);
      if (remaining < timeout) {
        timeout = std::max(remaining, 1ms);
        if (phase_specific) {
          phase_message = std::string(phase) + " timed out";
          timeout_message = phase_message;
        } else {
          timeout_message = message;
        }
      }
      return {};
    };
    if (auto error = apply_deadline(options.deadline,
                                    "Request deadline exceeded", false))
      co_return error;
    if (auto error = apply_deadline(phase_deadline, {}, true))
      co_return error;
  }
  auto chunk = co_await connection->read(timeout);
  if (!chunk && chunk.error().code == Error::timeout)
    co_return ErrorInfo{Error::timeout, std::string(timeout_message),
                        chunk.error().system_code, chunk.error().tls_code};
  if (options.cancelled && options.cancelled())
    co_return ErrorInfo{Error::cancelled, "Request cancelled"};
  co_return chunk;
}

Task<Result<Connection::ReadChunk>> timed_read(
    const std::shared_ptr<Connection> &connection,
    const HttpReadOptions &options, std::optional<TimePoint> phase_deadline,
    std::string_view phase) {
  // Plain TCP already reports the socket read timeout directly. An idle
  // keep-alive connection needs only the transport frame while it waits.
  if (!options.cancelled && !options.deadline && !phase_deadline &&
      connection->runtime()->on_loop_thread() && !connection->secure())
    return connection->raw_read(options.read_timeout);
  return checked_read(connection, options, phase_deadline, phase);
}

class StreamingDecoder {
public:
  static Result<std::unique_ptr<StreamingDecoder>>
  create(std::string_view encoding, std::size_t max_output) {
#ifdef CHHTTP_HAS_COMPRESSION
    auto decoder = std::unique_ptr<StreamingDecoder>(
        new StreamingDecoder(max_output));
    const auto normalized = lower(encoding);
    if (normalized == "gzip" || normalized == "deflate") {
      decoder->kind_ = Kind::zlib;
      decoder->gzip_ = normalized == "gzip";
      const int window_bits = normalized == "gzip" ? MAX_WBITS + 16 : MAX_WBITS;
      if (inflateInit2(&decoder->zlib_, window_bits) != Z_OK)
        return ErrorInfo{Error::compression,
                         "Unable to initialize streaming zlib decoder"};
      decoder->zlib_initialized_ = true;
    } else if (normalized == "br") {
      decoder->kind_ = Kind::brotli;
      decoder->brotli_ = BrotliDecoderCreateInstance(nullptr, nullptr, nullptr);
      if (!decoder->brotli_)
        return ErrorInfo{Error::compression,
                         "Unable to initialize streaming Brotli decoder"};
    } else if (normalized == "zstd") {
      decoder->kind_ = Kind::zstd;
      decoder->zstd_ = ZSTD_createDStream();
      if (!decoder->zstd_ || ZSTD_isError(ZSTD_initDStream(decoder->zstd_)))
        return ErrorInfo{Error::compression,
                         "Unable to initialize streaming Zstd decoder"};
    } else {
      return ErrorInfo{Error::compression, "Unsupported content encoding"};
    }
    return decoder;
#else
    (void)encoding;
    (void)max_output;
    return ErrorInfo{Error::compression, "Compression support is disabled"};
#endif
  }

  ~StreamingDecoder() {
#ifdef CHHTTP_HAS_COMPRESSION
    if (zlib_initialized_) inflateEnd(&zlib_);
    if (brotli_) BrotliDecoderDestroyInstance(brotli_);
    if (zstd_) ZSTD_freeDStream(zstd_);
#endif
  }

  template <class Consumer>
  Task<ErrorInfo> feed(std::string_view input, bool finish,
                       const Consumer &consume) {
#ifdef CHHTTP_HAS_COMPRESSION
    // Await asynchronous consumers before decoding another bounded block.
    std::array<char, 32 * 1024> buffer;
    for (;;) {
      if (finished_) {
        if (input.empty()) break;
        if (kind_ == Kind::zlib && gzip_) {
          if (inflateReset(&zlib_) != Z_OK)
            co_return ErrorInfo{Error::compression, "Unable to reset gzip member"};
        } else if (kind_ != Kind::zstd) {
          co_return ErrorInfo{Error::compression,
                              "Compressed stream contains trailing data"};
        }
        // gzip members and Zstd frames may be concatenated, including across
        // socket reads. The next member must itself finish successfully.
        finished_ = false;
      }
      const auto before = input.size();
      std::size_t produced = 0;
      bool needs_output = false;
      if (kind_ == Kind::zlib) {
        const auto count = std::min<std::size_t>(input.size(),
                                                std::numeric_limits<uInt>::max());
        zlib_.next_in = reinterpret_cast<Bytef *>(const_cast<char *>(input.data()));
        zlib_.avail_in = static_cast<uInt>(count);
        zlib_.next_out = reinterpret_cast<Bytef *>(buffer.data());
        zlib_.avail_out = static_cast<uInt>(buffer.size());
        const int status = inflate(&zlib_, Z_NO_FLUSH);
        input.remove_prefix(count - zlib_.avail_in);
        produced = buffer.size() - zlib_.avail_out;
        finished_ = status == Z_STREAM_END;
        if (status != Z_OK && status != Z_BUF_ERROR && status != Z_STREAM_END)
          co_return ErrorInfo{Error::compression,
                              zlib_.msg ? zlib_.msg : "Invalid zlib stream"};
        needs_output = zlib_.avail_out == 0;
      } else if (kind_ == Kind::brotli) {
        const auto *next_input = reinterpret_cast<const std::uint8_t *>(input.data());
        std::size_t available_input = input.size();
        auto *next_output = reinterpret_cast<std::uint8_t *>(buffer.data());
        std::size_t available_output = buffer.size();
        const auto status = BrotliDecoderDecompressStream(
            brotli_, &available_input, &next_input, &available_output,
            &next_output, nullptr);
        input.remove_prefix(input.size() - available_input);
        produced = buffer.size() - available_output;
        if (status == BROTLI_DECODER_RESULT_ERROR)
          co_return ErrorInfo{Error::compression, "Invalid Brotli stream"};
        finished_ = status == BROTLI_DECODER_RESULT_SUCCESS;
        needs_output = status == BROTLI_DECODER_RESULT_NEEDS_MORE_OUTPUT;
      } else if (kind_ == Kind::zstd) {
        ZSTD_inBuffer source{input.data(), input.size(), 0};
        ZSTD_outBuffer target{buffer.data(), buffer.size(), 0};
        const auto remaining = ZSTD_decompressStream(zstd_, &target, &source);
        if (ZSTD_isError(remaining))
          co_return ErrorInfo{Error::compression, ZSTD_getErrorName(remaining)};
        input.remove_prefix(source.pos);
        produced = target.pos;
        finished_ = remaining == 0;
        needs_output = target.pos == target.size;
      }
      if (produced > max_output_ || total_output_ > max_output_ - produced)
        co_return ErrorInfo{Error::body_too_large, "Decompressed body exceeds limit"};
      total_output_ += produced;
      if (produced != 0) {
        const auto bytes = std::string_view(buffer.data(), produced);
        if constexpr (std::is_same_v<
                          std::invoke_result_t<const Consumer &, std::string_view>, ErrorInfo>) {
          if (auto error = consume(bytes); error) co_return error;
        } else {
          if (auto error = co_await consume(bytes); error) co_return error;
        }
      }
      if (finished_) {
        if (input.empty()) break;
        continue;
      }
      if (input.empty() && !needs_output) break;
      if (input.size() == before && produced == 0)
        co_return ErrorInfo{Error::compression, "Compressed decoder made no progress"};
    }
    if (finish && !finished_)
      co_return ErrorInfo{Error::compression, "Truncated compressed stream"};
    co_return ErrorInfo{};
#else
    (void)input;
    (void)finish;
    (void)consume;
    co_return ErrorInfo{Error::compression, "Compression support is disabled"};
#endif
  }

private:
#ifdef CHHTTP_HAS_COMPRESSION
  enum class Kind { none, zlib, brotli, zstd };
#endif
  explicit StreamingDecoder(std::size_t max_output)
      : max_output_(max_output) {}

  std::size_t max_output_{0};
  std::size_t total_output_{0};
#ifdef CHHTTP_HAS_COMPRESSION
  Kind kind_{Kind::none};
  bool finished_{false};
  bool gzip_{false};
  z_stream zlib_{};
  bool zlib_initialized_{false};
  BrotliDecoderState *brotli_{nullptr};
  ZSTD_DStream *zstd_{nullptr};
#endif
};

template <class Consumer>
ErrorInfo visit_framing_values(std::string_view input, std::string_view field,
                               const Consumer &consume) {
  for (;;) {
    const auto end = input.find(',');
    auto value = input.substr(0, end);
    while (!value.empty() && (value.front() == ' ' || value.front() == '\t'))
      value.remove_prefix(1);
    while (!value.empty() && (value.back() == ' ' || value.back() == '\t'))
      value.remove_suffix(1);
    if (value.empty())
      return ErrorInfo{Error::protocol,
                       "Empty value in " + std::string(field)};
    if (auto error = consume(value); error) return error;
    if (end == std::string_view::npos) break;
    input.remove_prefix(end + 1);
  }
  return {};
}

std::size_t find_head_end(std::string_view input, std::size_t start = 0) noexcept {
  if (start > input.size()) return std::string_view::npos;
#if defined(__aarch64__) && defined(__ARM_NEON)
  // LF followed by CR identifies the middle of the terminator. Verify both
  // outer bytes before handing the matching block to the scalar search.
  const auto *bytes = reinterpret_cast<const std::uint8_t *>(input.data());
  // The prefix usually contains many short fields. Beyond it, libc's search
  // can skip long spans without a CR more efficiently.
  const auto end = start + (std::min)(input.size() - start, std::size_t{4096});
  while (end - start >= 19) {
    const auto pair = vandq_u8(vceqq_u8(vld1q_u8(bytes + start + 1), vdupq_n_u8('\n')),
                                vceqq_u8(vld1q_u8(bytes + start + 2), vdupq_n_u8('\r')));
    if (vmaxvq_u8(pair)) {
      const auto valid = vandq_u8(pair, vandq_u8(
          vceqq_u8(vld1q_u8(bytes + start), vdupq_n_u8('\r')),
          vceqq_u8(vld1q_u8(bytes + start + 3), vdupq_n_u8('\n'))));
      if (vmaxvq_u8(valid)) break;
    }
    start += 16;
  }
#endif
  return input.find("\r\n\r\n", start);
}

// Returns a borrowed view of the complete head, up to and including the CRLF of
// its last field. The caller parses the view and then advances the buffer by
// `view.size() + 2`; parsing copies every field out, so no allocation or copy of
// the head is needed on the receive path.
Result<std::string_view> buffered_head_bytes(
    const ReadBuffer &buffer, std::size_t end, const HttpReadOptions &options) {
  if (end + 4 > options.max_header_size)
    return ErrorInfo{Error::protocol, "HTTP headers exceed configured limit"};
  return buffer.view().substr(0, end + 2);
}

Task<Result<std::string_view>> read_head_bytes(
    const std::shared_ptr<Connection> &connection, ReadBuffer &buffer,
    const HttpReadOptions &options) {
  const auto header_deadline = options.header_timeout
      ? std::optional<TimePoint>{std::chrono::steady_clock::now() +
                                 *options.header_timeout}
      : std::nullopt;
  std::size_t search_from = 0;
  for (;;) {
    const auto end = find_head_end(buffer.view(), search_from);
    if (end != std::string_view::npos)
      co_return buffered_head_bytes(buffer, end, options);
    if (buffer.size() >= options.max_header_size)
      co_return ErrorInfo{Error::protocol, "HTTP headers exceed configured limit"};
    search_from = buffer.size() > 3 ? buffer.size() - 3 : 0;
    auto chunk = co_await timed_read(connection, options, header_deadline,
                                     "Response header");
    if (!chunk) co_return chunk.error();
    if (chunk->eof)
      co_return ErrorInfo{Error::protocol, "Connection closed during HTTP headers"};
    buffer.append_view(chunk->view());
  }
}

Result<ParsedHead> parse_head(std::string_view input) {
  ParsedHead result;
  const auto first_end = input.find("\r\n");
  if (first_end == std::string_view::npos || first_end == 0)
    return ErrorInfo{Error::protocol, "Malformed HTTP start line"};
  result.start_line = input.substr(0, first_end);
  if (!valid_header_value(result.start_line))
    return ErrorInfo{Error::protocol, "Invalid character in HTTP start line"};
  // The head always ends with the CRLF that terminates its last line, so the
  // number of line breaks resolves the exact field count in one pass.
  const auto line_breaks =
      static_cast<std::size_t>(std::count(input.begin(), input.end(), '\n'));
  if (line_breaks > 1) result.headers.reserve(line_breaks - 1);
  std::size_t transfer_codings = 0;
  bool final_chunked = false;
  std::size_t cursor = first_end + 2;
  while (cursor < input.size()) {
    const auto line_end = input.find("\r\n", cursor);
    if (line_end == std::string_view::npos)
      return ErrorInfo{Error::protocol, "Malformed HTTP header termination"};
    const auto line = input.substr(cursor, line_end - cursor);
    cursor = line_end + 2;
    if (line.empty()) break;
    if (line.front() == ' ' || line.front() == '\t')
      return ErrorInfo{Error::protocol, "Obsolete folded HTTP header rejected"};
    const auto colon = line.find(':');
    if (colon == std::string_view::npos)
      return ErrorInfo{Error::protocol, "HTTP header has no colon"};
    const auto name = line.substr(0, colon);
    auto value = std::string_view(line).substr(colon + 1);
    while (!value.empty() && (value.front() == ' ' || value.front() == '\t'))
      value.remove_prefix(1);
    while (!value.empty() && (value.back() == ' ' || value.back() == '\t'))
      value.remove_suffix(1);
    if (!valid_header_name(name) || !valid_header_value(value))
      return ErrorInfo{Error::protocol, "Invalid HTTP header field"};
    // Extract protocol controls while their bytes are already being visited.
    // Length dispatch avoids comparing every extension field with every known
    // name; all fields are still validated and retained in wire order below.
    switch (name.size()) {
    case 4:
      if (iequals(name, "Host")) {
        ++result.hosts;
        result.invalid_host |=
            value.empty() || value.find(',') != std::string_view::npos;
      }
      break;
    case 6:
      if (iequals(name, "Expect")) {
        result.has_expect = true;
        result.expect_continue |= header_value_has_token(value, "100-continue");
      }
      break;
    case 10:
      if (iequals(name, "Connection")) {
        result.connection_close |= header_value_has_token(value, "close");
        result.connection_keep_alive |= header_value_has_token(value, "keep-alive");
      }
      break;
    case 14: {
      if (!iequals(name, "Content-Length")) break;
      auto error = visit_framing_values(value, "Content-Length",
                                        [&](std::string_view value) -> ErrorInfo {
        std::uint64_t parsed = 0;
        const auto conversion =
            std::from_chars(value.data(), value.data() + value.size(), parsed);
        if (conversion.ec != std::errc{} ||
            conversion.ptr != value.data() + value.size())
          return ErrorInfo{Error::protocol, "Invalid Content-Length"};
        if (result.content_length && *result.content_length != parsed)
          return ErrorInfo{Error::protocol, "Conflicting Content-Length headers"};
        result.content_length = parsed;
        return {};
      });
      if (error) return error;
      break;
    }
    case 17: {
      if (!iequals(name, "Transfer-Encoding")) break;
      auto error = visit_framing_values(value, "Transfer-Encoding",
                                        [&](std::string_view coding) -> ErrorInfo {
        const auto semicolon = coding.find(';');
        if (semicolon != std::string::npos)
          return ErrorInfo{Error::protocol,
                           "Transfer-Encoding parameters are not supported"};
        ++transfer_codings;
        final_chunked = iequals(coding, "chunked");
        return {};
      });
      if (error) return error;
      break;
    }
    }
    result.headers.add(std::string(name), std::string(value));
  }
  if (transfer_codings != 0) {
    if (result.content_length)
      return ErrorInfo{Error::protocol,
                       "Transfer-Encoding with Content-Length is rejected"};
    if (!final_chunked)
      return ErrorInfo{Error::protocol,
                       "Final HTTP transfer coding is not chunked"};
    if (transfer_codings != 1)
      return ErrorInfo{Error::protocol, "Unsupported HTTP transfer coding"};
    result.chunked = true;
  }
  return result;
}

bool parse_version(std::string_view value, unsigned &version) {
  if (value == "HTTP/1.1") {
    version = 11;
    return true;
  }
  if (value == "HTTP/1.0") {
    version = 10;
    return true;
  }
  return false;
}

bool keep_alive(unsigned version, const ParsedHead &head) {
  return !head.connection_close && (version >= 11 || head.connection_keep_alive);
}

Task<Result<std::string>> read_line(
    const std::shared_ptr<Connection> &connection, ReadBuffer &buffer,
    std::size_t max_length, const HttpReadOptions &options,
    std::optional<TimePoint> phase_deadline,
    std::string_view phase) {
  std::size_t search_from = 0;
  for (;;) {
    const auto end = buffer.find("\r\n", search_from);
    if (end != std::string::npos) {
      if (end > max_length)
        co_return ErrorInfo{Error::protocol, "HTTP line exceeds configured limit"};
      std::string line = buffer.substr(0, end);
      buffer.consume(end + 2);
      co_return line;
    }
    if (buffer.find('\n', search_from) != std::string::npos)
      co_return ErrorInfo{Error::protocol, "Bare LF in HTTP message"};
    if (buffer.size() > max_length &&
        (buffer.size() - max_length != 1 || buffer[buffer.size() - 1] != '\r'))
      co_return ErrorInfo{Error::protocol, "HTTP line exceeds configured limit"};
    search_from = buffer.empty() ? 0 : buffer.size() - 1;
    auto chunk = co_await timed_read(connection, options, phase_deadline, phase);
    if (!chunk) co_return chunk.error();
    if (chunk->eof)
      co_return ErrorInfo{Error::protocol, "Unexpected end of HTTP line"};
    buffer.append_view(chunk->view());
  }
}

Task<Result<std::string>> read_body(
    const std::shared_ptr<Connection> &connection, ReadBuffer &buffer,
    ParsedHead &head, const HttpReadOptions &options, bool body_until_eof,
    bool no_body) {
  std::string body;
  std::uint64_t received = 0;
  // The clock is only read when a first-byte deadline applies; the common path
  // therefore performs no time query at all.
  std::optional<TimePoint> first_body_deadline =
      options.first_body_byte_timeout
          ? std::optional<TimePoint>{std::chrono::steady_clock::now() +
                                     *options.first_body_byte_timeout}
          : std::nullopt;
  std::optional<TimePoint> idle_deadline;
  const auto body_deadline = [&]() {
    return received == 0 ? first_body_deadline : idle_deadline;
  };
  const auto read_more = [&]() -> Task<Result<Connection::ReadChunk>> {
    return timed_read(connection, options, body_deadline(),
                      received == 0 ? "First response body byte" : "Response body idle");
  };
  // Buffered downloads, synchronous callbacks and progress-only consumers never
  // suspend, so they share one plain function instead of a coroutine frame per
  // delivered block. Only an awaited consumer takes the coroutine path.
  const auto deliver_now =
      [&](std::string_view data,
          std::optional<std::uint64_t> total) -> ErrorInfo {
    if (data.empty())
      return ErrorInfo{};
    if (options.cancelled && options.cancelled())
      return ErrorInfo{Error::cancelled, "Request cancelled"};
    if (options.deadline &&
        std::chrono::steady_clock::now() >= *options.deadline)
      return ErrorInfo{Error::timeout, "Request deadline exceeded"};
    if (data.size() > options.max_body_size ||
        received > options.max_body_size - data.size())
      return ErrorInfo{Error::body_too_large,
                       "HTTP body exceeds configured limit"};
    received += data.size();
    try {
      if (options.on_data) {
        if (!options.on_data(data))
          return ErrorInfo{Error::cancelled,
                           "HTTP body callback cancelled the transfer"};
      } else {
        // Start buffered, fixed-length bodies at a bounded transport-sized
        // capacity, only once payload bytes actually arrive. This avoids
        // growing from a short head-adjacent fragment all the way to a large
        // body (and overshooting its length), without trusting an advertised
        // Content-Length with an unbounded up-front allocation.
        if (body.empty() && total)
          body.reserve(static_cast<std::size_t>(std::min<std::uint64_t>(
              *total, std::max<std::size_t>(64 * 1024, data.size()))));
        body.append(data);
      }
      if (options.on_progress &&
          !options.on_progress(TransferProgress{received, total}))
        return ErrorInfo{Error::cancelled,
                         "HTTP progress callback cancelled the transfer"};
      if (options.deadline &&
          std::chrono::steady_clock::now() >= *options.deadline)
        return ErrorInfo{Error::timeout, "Request deadline exceeded"};
      // Consumer backpressure is application work, not network idleness. Start
      // the next idle interval only after the consumer is ready again.
      if (options.idle_timeout)
        idle_deadline = std::chrono::steady_clock::now() + *options.idle_timeout;
    } catch (const std::exception &exception) {
      return ErrorInfo{Error::internal, "HTTP body callback failed: " +
                                            std::string(exception.what())};
    } catch (...) {
      return ErrorInfo{Error::internal, "HTTP body callback failed"};
    }
    return ErrorInfo{};
  };
  // Invoked only when an awaited consumer is installed.
  const auto deliver_awaited =
      [&](std::string_view data,
          std::optional<std::uint64_t> total) -> Task<ErrorInfo> {
    if (data.empty())
      co_return ErrorInfo{};
    if (options.cancelled && options.cancelled())
      co_return ErrorInfo{Error::cancelled, "Request cancelled"};
    if (options.deadline &&
        std::chrono::steady_clock::now() >= *options.deadline)
      co_return ErrorInfo{Error::timeout, "Request deadline exceeded"};
    if (data.size() > options.max_body_size ||
        received > options.max_body_size - data.size())
      co_return ErrorInfo{Error::body_too_large,
                          "HTTP body exceeds configured limit"};
    received += data.size();
    try {
      const bool accepted = co_await options.on_data_async(data);
      if (!connection->runtime()->on_loop_thread())
        co_await resume_on(connection->runtime());
      if (!accepted)
        co_return ErrorInfo{Error::cancelled,
                            "HTTP async body callback cancelled the transfer"};
      if (options.on_progress &&
          !options.on_progress(TransferProgress{received, total}))
        co_return ErrorInfo{Error::cancelled,
                            "HTTP progress callback cancelled the transfer"};
      if (options.deadline &&
          std::chrono::steady_clock::now() >= *options.deadline)
        co_return ErrorInfo{Error::timeout, "Request deadline exceeded"};
      if (options.idle_timeout)
        idle_deadline = std::chrono::steady_clock::now() + *options.idle_timeout;
    } catch (const std::exception &exception) {
      co_return ErrorInfo{Error::internal, "HTTP body callback failed: " +
                                               std::string(exception.what())};
    } catch (...) {
      co_return ErrorInfo{Error::internal, "HTTP body callback failed"};
    }
    co_return ErrorInfo{};
  };
  // A synchronous consumer keeps precedence, matching the historical order.
  const bool awaited_delivery =
      static_cast<bool>(options.on_data_async) && !options.on_data;
  if (no_body)
    co_return body;

  if (head.chunked) {
    for (;;) {
      // Stop at the first non-hex byte. Share the URL decoder's digit table,
      // and leave overlong numeric prefixes to from_chars for its error position.
      constexpr std::size_t max_size_line = 16 * 1024;
      auto bytes = buffer.view();
      std::uint64_t size = 0;
      const auto parse_digits = [&](std::string_view text) {
        const auto *begin = text.data();
        const auto *end = begin + std::min(text.size(), max_size_line);
        auto *cursor = begin;
        std::uint64_t parsed = 0;
        while (cursor != end) {
          const auto digit = hex_values[static_cast<unsigned char>(*cursor)];
          if (digit >= 16) break;
          if (parsed > (std::numeric_limits<std::uint64_t>::max() >> 4))
            return std::from_chars(begin, end, size, 16);
          parsed = (parsed << 4) | digit;
          ++cursor;
        }
        if (cursor == begin)
          return std::from_chars_result{begin, std::errc::invalid_argument};
        size = parsed;
        return std::from_chars_result{cursor, {}};
      };
      auto digits = parse_digits(bytes);
      auto digit_count = static_cast<std::size_t>(digits.ptr - bytes.data());
      auto line_end = digit_count;
      if (!bytes.substr(digit_count).starts_with("\r\n")) {
        // The digits cannot contain CRLF. Only search their suffix for an
        // extension or an incomplete line, retaining the incremental reader's
        // existing length and bare-LF checks.
        line_end = bytes.find("\r\n", digit_count);
        std::string fragmented_line;
        if (line_end == std::string_view::npos) {
          auto line = co_await read_line(
              connection, buffer, max_size_line, options, body_deadline(),
              received == 0 ? "First response body byte" : "Response body idle");
          if (!line) co_return line.error();
          fragmented_line = std::move(*line);
          bytes = fragmented_line;
          digits = parse_digits(bytes);
          digit_count = static_cast<std::size_t>(digits.ptr - bytes.data());
        } else {
          if (line_end > max_size_line)
            co_return ErrorInfo{Error::protocol, "HTTP line exceeds configured limit"};
          bytes = bytes.substr(0, line_end);
        }
        const auto suffix = bytes.substr(digit_count);
        if (digits.ec == std::errc{} && !suffix.empty()) {
          if (suffix.front() != ';')
            co_return ErrorInfo{Error::protocol, "Invalid chunk size"};
          if (suffix.size() == 1 || !valid_header_value(suffix.substr(1)))
            co_return ErrorInfo{Error::protocol, "Invalid chunk extension"};
        }
      }
      if (digits.ec != std::errc{})
        co_return ErrorInfo{Error::protocol, "Invalid chunk size"};
      if (line_end != std::string_view::npos) buffer.consume(line_end + 2);
      if (size == 0) {
        std::size_t trailer_bytes = 0;
        for (;;) {
          auto trailer = co_await read_line(connection, buffer,
                                            options.max_header_size,
                                            options, body_deadline(),
                                            "Response trailer");
          if (!trailer) co_return trailer.error();
          if (trailer->size() > options.max_header_size ||
              trailer_bytes > options.max_header_size - trailer->size() ||
              options.max_header_size - trailer_bytes - trailer->size() < 2)
            co_return ErrorInfo{Error::protocol,
                                "HTTP trailers exceed configured limit"};
          trailer_bytes += trailer->size() + 2;
          if (trailer->empty())
            break;
          const auto colon = trailer->find(':');
          if (colon == std::string::npos)
            co_return ErrorInfo{Error::protocol, "Malformed HTTP trailer"};
          auto name = std::string_view(*trailer).substr(0, colon);
          auto value = trim(std::string_view(*trailer).substr(colon + 1));
          if (!valid_header_name(name) || !valid_header_value(value))
            co_return ErrorInfo{Error::protocol, "Invalid HTTP trailer"};
          constexpr std::array<std::string_view, 23> forbidden_trailers{
              "Content-Length", "Transfer-Encoding", "Host", "Connection", "Trailer",
              "TE", "Upgrade", "Content-Encoding", "Content-Type", "Content-Range",
              "Authorization", "Proxy-Authorization", "WWW-Authenticate", "Proxy-Authenticate",
              "Cookie", "Set-Cookie", "Range", "If-Range", "Location", "If-Match",
              "If-None-Match", "If-Modified-Since", "If-Unmodified-Since"};
          if (std::ranges::any_of(forbidden_trailers,
                                 [&](auto forbidden) { return iequals(name, forbidden); }))
            co_return ErrorInfo{Error::protocol,
                                "Forbidden control field in HTTP trailer"};
          head.headers.add(std::string(name), std::move(value));
        }
        break;
      }
      if (size > options.max_body_size ||
          received > options.max_body_size - size)
        co_return ErrorInfo{Error::body_too_large,
                            "Chunked HTTP body exceeds configured limit"};
      if (size > std::numeric_limits<std::size_t>::max())
        co_return ErrorInfo{Error::body_too_large,
                            "Chunked HTTP body is too large"};
      // A whole chunk and its delimiter frequently arrive in the same read.
      // Publish the payload before consuming it, just like the incremental path.
      if (!awaited_delivery && buffer.size() >= 2 && size <= buffer.size() - 2) {
        const auto count = static_cast<std::size_t>(size);
        const auto payload = buffer.view().substr(0, count);
        if (auto error = deliver_now(payload, std::nullopt)) co_return error;
        if (buffer[count] != '\r' || buffer[count + 1] != '\n') {
          buffer.consume(count);
          co_return ErrorInfo{Error::protocol, "Chunk payload lacks CRLF"};
        }
        buffer.consume(count + 2);
        continue;
      }
      std::uint64_t remaining = size;
      while (remaining > 0) {
        if (buffer.empty()) {
          auto chunk = co_await read_more();
          if (!chunk)
            co_return chunk.error();
          if (chunk->eof)
            co_return ErrorInfo{Error::protocol,
                                "Unexpected end of HTTP chunk"};
          if (!chunk->empty()) {
            const auto received = chunk->view();
            const auto direct = static_cast<std::size_t>(
                std::min<std::uint64_t>(remaining, received.size()));
            auto error =
                awaited_delivery
                    ? co_await deliver_awaited(received.substr(0, direct),
                                               std::nullopt)
                    : deliver_now(received.substr(0, direct), std::nullopt);
            if (error) co_return error;
            if (direct < received.size())
              buffer.append_view(received.substr(direct));
            remaining -= direct;
            continue;
          }
          continue;
        }
        const auto count = static_cast<std::size_t>(
            std::min<std::uint64_t>(remaining, buffer.size()));
        auto error = awaited_delivery
                         ? co_await deliver_awaited(
                               buffer.view().substr(0, count), std::nullopt)
                         : deliver_now(buffer.view().substr(0, count),
                                       std::nullopt);
        if (error) co_return error;
        buffer.consume(count);
        remaining -= count;
      }
      while (buffer.size() < 2) {
        auto chunk = co_await read_more();
        if (!chunk)
          co_return chunk.error();
        if (chunk->eof)
          co_return ErrorInfo{Error::protocol,
                              "Unexpected end after HTTP chunk"};
        buffer.append_view(chunk->view());
      }
      if (buffer[0] != '\r' || buffer[1] != '\n')
        co_return ErrorInfo{Error::protocol, "Chunk payload lacks CRLF"};
      buffer.consume(2);
    }
    co_return body;
  }

  if (head.content_length) {
    const auto total = *head.content_length;
    if (total > options.max_body_size)
      co_return ErrorInfo{Error::body_too_large,
                          "HTTP body exceeds configured limit"};
    std::uint64_t remaining = total;
    while (remaining > 0) {
      if (buffer.empty()) {
        auto chunk = co_await read_more();
        if (!chunk)
          co_return chunk.error();
        if (chunk->eof)
          co_return ErrorInfo{Error::protocol, "Truncated HTTP body"};
        // With no buffered bytes pending, a received block can be handed to the
        // consumer straight from the read chunk. Large bodies therefore skip a
        // full copy through the incremental buffer.
        if (!chunk->empty()) {
          const auto received = chunk->view();
          const auto direct = static_cast<std::size_t>(
              std::min<std::uint64_t>(remaining, received.size()));
          auto error = awaited_delivery
                           ? co_await deliver_awaited(received.substr(0, direct),
                                                      total)
                           : deliver_now(received.substr(0, direct), total);
          if (error) co_return error;
          if (direct < received.size())
            buffer.append_view(received.substr(direct));
          remaining -= direct;
          continue;
        }
        continue;
      }
      const auto count = static_cast<std::size_t>(
          std::min<std::uint64_t>(remaining, buffer.size()));
      auto error = awaited_delivery
                       ? co_await deliver_awaited(
                             buffer.view().substr(0, count), total)
                       : deliver_now(buffer.view().substr(0, count), total);
      if (error) co_return error;
      buffer.consume(count);
      remaining -= count;
    }
    co_return body;
  }

  if (body_until_eof) {
    if (!buffer.empty()) {
      auto error = awaited_delivery
                       ? co_await deliver_awaited(buffer.view(), std::nullopt)
                       : deliver_now(buffer.view(), std::nullopt);
      buffer.clear();
      if (error)
        co_return error;
    }
    for (;;) {
      auto chunk = co_await read_more();
      if (!chunk)
        co_return chunk.error();
      if (chunk->eof)
        break;
      auto error = awaited_delivery
                       ? co_await deliver_awaited(chunk->view(), std::nullopt)
                       : deliver_now(chunk->view(), std::nullopt);
      if (error)
        co_return error;
    }
  }
  co_return body;
}

// An outbound field that replaces the first equal field of the source set (or
// is appended when the source has none), mirroring Headers::set without copying
// the whole set first.
struct HeadOverride {
  std::string_view name;
  std::string_view value;
};

// Emits the field set in order while substituting `overrides` at the position of
// the first equal field and dropping every field named in `omitted`. This
// reproduces Headers::set/erase semantics for the outgoing message without
// materialising a mutable copy of the caller's headers. `reserve_extra` lets a
// caller that will append a body size the buffer once for both.
Result<std::string>
serialize_head(std::initializer_list<std::string_view> start_line, const Headers &headers,
               std::span<const HeadOverride> overrides = {},
               std::span<const std::string_view> omitted = {},
               std::size_t reserve_extra = 0) {
  constexpr std::size_t max_overrides = 8;
  if (overrides.size() > max_overrides)
    return ErrorInfo{Error::internal, "Too many HTTP header overrides"};
  // Size the output once so a response with many headers performs a single
  // allocation instead of growing the buffer while appending.
  // The callers have already checked the request method/target or numeric
  // response status. Assemble their pieces directly in the final allocation.
  std::size_t total = 4 + reserve_extra;
  for (const auto piece : start_line) total += piece.size();
  for (const auto &[name, value] : headers) {
    if (!valid_header_name(name) || !valid_header_value(value))
      return ErrorInfo{Error::protocol, "Invalid outbound HTTP header"};
    total += name.size() + value.size() + 4;
  }
  for (const auto &field : overrides) {
    if (!valid_header_name(field.name) || !valid_header_value(field.value))
      return ErrorInfo{Error::protocol, "Invalid outbound HTTP header"};
    total += field.name.size() + field.value.size() + 4;
  }
  std::string output;
  output.reserve(total);
  for (const auto piece : start_line) output.append(piece);
  output.append("\r\n");
  std::array<bool, max_overrides> emitted{};
  for (const auto &[name, value] : headers) {
    if (std::ranges::any_of(omitted, [&](std::string_view candidate) {
          return iequals(name, candidate);
        }))
      continue;
    bool replaced = false;
    for (std::size_t index = 0; index < overrides.size(); ++index) {
      if (!iequals(name, overrides[index].name)) continue;
      if (!emitted[index]) {
        emitted[index] = true;
        output.append(overrides[index].name);
        output.append(": ");
        output.append(overrides[index].value);
        output.append("\r\n");
      }
      replaced = true;
      break;
    }
    if (replaced) continue;
    output.append(name);
    output.append(": ");
    output.append(value);
    output.append("\r\n");
  }
  for (std::size_t index = 0; index < overrides.size(); ++index) {
    if (emitted[index]) continue;
    output.append(overrides[index].name);
    output.append(": ");
    output.append(overrides[index].value);
    output.append("\r\n");
  }
  output.append("\r\n");
  return output;
}

bool status_has_no_body(int status) {
  return (status >= 100 && status < 200) || status == 204 || status == 205 ||
         status == 304;
}

Task<ErrorInfo> write_body_bytes(const std::shared_ptr<Connection> &connection,
                                  std::string_view body,
                                  std::chrono::milliseconds timeout) {
  // The caller owns the body until this awaited operation completes. Only
  // transport-sized copies are needed, including when a write is cancelled.
  const auto deadline = std::chrono::steady_clock::now() + std::max(timeout, 1ms);
  while (!body.empty()) {
    const auto remaining = std::chrono::ceil<std::chrono::milliseconds>(
        deadline - std::chrono::steady_clock::now());
    if (remaining <= 0ms)
      co_return ErrorInfo{Error::timeout, "Body write timed out"};
    const auto count = std::min<std::size_t>(body.size(), 64 * 1024);
    if (auto error = co_await connection->write(std::string(body.substr(0, count)),
                                                remaining); error)
      co_return error;
    body.remove_prefix(count);
  }
  co_return ErrorInfo{};
}

#if defined(__aarch64__) && defined(__ARM_NEON)
// Validate a homogeneous prefix in groups of sixteen code points, with an
// optional eight-code-point tail. The caller checks the remainder in order.
template <std::size_t Width, class Load16, class Load8, class Valid>
std::size_t utf8_run(const std::uint8_t *bytes, std::size_t size,
                     Load16 load16, Load8 load8, Valid valid) noexcept {
  std::size_t offset = 0;
  while (size - offset >= 16 * Width) {
    if (!valid(load16(bytes + offset))) return offset;
    offset += 16 * Width;
  }
  if (size - offset >= 8 * Width) {
    const auto half = load8(bytes + offset);
    decltype(load16(bytes)) group;
    // Duplicate the eight lanes so the same validity rules check the tail.
    for (std::size_t byte = 0; byte < Width; ++byte)
      group.val[byte] = vcombine_u8(half.val[byte], half.val[byte]);
    if (valid(group)) offset += 8 * Width;
  }
  return offset;
}

std::size_t validated_utf8_prefix(std::string_view value) noexcept {
  if (value.size() < 16) return 0;
  const auto *bytes = reinterpret_cast<const std::uint8_t *>(value.data());
  const auto tails = [](uint8x16_t v) {
    return vceqq_u8(vandq_u8(v, vdupq_n_u8(0xc0)), vdupq_n_u8(0x80));
  };
  const auto between = [](uint8x16_t v, std::uint8_t low, std::uint8_t high) {
    return vcleq_u8(vsubq_u8(v, vdupq_n_u8(low)), vdupq_n_u8(high - low));
  };
  if ((bytes[0] & 0xe0) == 0xc0 && (bytes[2] & 0xe0) == 0xc0) {
    return utf8_run<2>(bytes, value.size(), [](auto p) { return vld2q_u8(p); },
        [](auto p) { return vld2_u8(p); }, [&](const auto &v) {
          return vminvq_u8(vandq_u8(between(v.val[0], 0xc2, 0xdf), tails(v.val[1]))) != 0;
        });
  }
  if ((bytes[0] & 0xf0) == 0xe0 && (bytes[3] & 0xf0) == 0xe0) {
    return utf8_run<3>(bytes, value.size(), [](auto p) { return vld3q_u8(p); },
        [](auto p) { return vld3_u8(p); }, [&](const auto &v) {
          const auto a = v.val[0], b = v.val[1];
          const auto legal = vandq_u8(between(a, 0xe0, 0xef), vandq_u8(tails(b), tails(v.val[2])));
          const auto overlong = vandq_u8(vceqq_u8(a, vdupq_n_u8(0xe0)),
                                         vcltq_u8(b, vdupq_n_u8(0xa0)));
          const auto surrogate = vandq_u8(vceqq_u8(a, vdupq_n_u8(0xed)),
                                          vcgeq_u8(b, vdupq_n_u8(0xa0)));
          return vminvq_u8(vbicq_u8(legal, vorrq_u8(overlong, surrogate))) != 0;
        });
  }
  if ((bytes[0] & 0xf8) == 0xf0 && (bytes[4] & 0xf8) == 0xf0) {
    return utf8_run<4>(bytes, value.size(), [](auto p) { return vld4q_u8(p); },
        [](auto p) { return vld4_u8(p); }, [&](const auto &v) {
          const auto a = v.val[0], b = v.val[1];
          const auto last = vandq_u8(tails(v.val[2]), tails(v.val[3]));
          const auto legal = vandq_u8(between(a, 0xf0, 0xf4), vandq_u8(tails(b), last));
          const auto overlong = vandq_u8(vceqq_u8(a, vdupq_n_u8(0xf0)),
                                         vcltq_u8(b, vdupq_n_u8(0x90)));
          const auto outside = vandq_u8(vceqq_u8(a, vdupq_n_u8(0xf4)),
                                        vcgeq_u8(b, vdupq_n_u8(0x90)));
          return vminvq_u8(vbicq_u8(legal, vorrq_u8(overlong, outside))) != 0;
        });
  }
  return 0;
}

// The caller starts at a code-point boundary. Compare actual continuation
// bytes with the one, two or three continuations required by preceding leads.
bool valid_utf8_block(uint8x16_t bytes) noexcept {
  const auto zero = vdupq_n_u8(0);
  const auto lead = vcgeq_u8(bytes, vdupq_n_u8(0xc0));
  const auto triple = vcgeq_u8(bytes, vdupq_n_u8(0xe0));
  const auto quad = vcgeq_u8(bytes, vdupq_n_u8(0xf0));
  const auto required = vorrq_u8(vextq_u8(zero, lead, 15),
      vorrq_u8(vextq_u8(zero, triple, 14), vextq_u8(zero, quad, 13)));
  const auto actual = vceqq_u8(vandq_u8(bytes, vdupq_n_u8(0xc0)), vdupq_n_u8(0x80));
  auto bad = veorq_u8(required, actual);
  bad = vorrq_u8(bad, vorrq_u8(vcgtq_u8(bytes, vdupq_n_u8(0xf4)),
      vceqq_u8(vandq_u8(bytes, vdupq_n_u8(0xfe)), vdupq_n_u8(0xc0))));
  const auto prev = vextq_u8(zero, bytes, 15);
  const auto below_a0 = vcltq_u8(bytes, vdupq_n_u8(0xa0));
  const auto below_90 = vcltq_u8(bytes, vdupq_n_u8(0x90));
  bad = vorrq_u8(bad, vandq_u8(vceqq_u8(prev, vdupq_n_u8(0xe0)), below_a0));
  bad = vorrq_u8(bad, vbicq_u8(vceqq_u8(prev, vdupq_n_u8(0xed)), below_a0));
  bad = vorrq_u8(bad, vandq_u8(vceqq_u8(prev, vdupq_n_u8(0xf0)), below_90));
  bad = vorrq_u8(bad, vbicq_u8(vceqq_u8(prev, vdupq_n_u8(0xf4)), below_90));
  return vmaxvq_u8(bad) == 0;
}
#endif

bool valid_utf8(std::string_view value) noexcept {
#if defined(__aarch64__) && defined(__ARM_NEON)
  const auto *bytes = reinterpret_cast<const std::uint8_t *>(value.data());
  if (value.size() == 8) {
    const auto chars = vld1_u8(bytes);
    if (vmaxv_u8(chars) < 0x80) return true;
    // ASCII padding exposes a truncated final sequence to the block validator.
    return valid_utf8_block(vcombine_u8(chars, vdup_n_u8(0)));
  }
  if (value.size() > 8 && value.size() < 16) {
    std::array<std::uint8_t, 16> chars{};
    // The overlapping loads cover every input byte and stay within the view.
    std::memcpy(chars.data(), bytes, 8);
    std::memcpy(chars.data() + value.size() - 8, bytes + value.size() - 8, 8);
    return valid_utf8_block(vld1q_u8(chars.data()));
  }
  std::size_t index = 0;
  if (value.size() >= 64 && bytes[0] < 0x80) {
    while (value.size() - index >= 64) {
      const auto lanes = vld1q_u8_x4(bytes + index);
      const auto high = vorrq_u8(vorrq_u8(lanes.val[0], lanes.val[1]),
                                 vorrq_u8(lanes.val[2], lanes.val[3]));
      if (vmaxvq_u8(high) >= 0x80) break;
      index += 64;
    }
  } else {
    index = validated_utf8_prefix(value);
  }
#else
  std::size_t index = 0;
#endif
  while (index < value.size()) {
    const auto remaining = value.size() - index;
    if (remaining >= sizeof(std::uint64_t)) {
      std::uint64_t word;
      std::memcpy(&word, value.data() + index, sizeof(word));
      if ((word & 0x8080808080808080ULL) == 0) {
        index += sizeof(word);
        while (value.size() - index >= 32) {
          std::array<std::uint64_t, 4> words;
          std::memcpy(words.data(), value.data() + index, sizeof(words));
          if ((words[0] | words[1] | words[2] | words[3]) & 0x8080808080808080ULL) break;
          index += sizeof(words);
        }
        continue;
      }
    }
#if defined(__aarch64__) && defined(__ARM_NEON)
    if (remaining >= 16) {
      const auto *p = reinterpret_cast<const std::uint8_t *>(value.data() + index);
      if (!valid_utf8_block(vld1q_u8(p))) return false;
      // Recheck an incomplete last code point in the next group or scalar tail.
      std::size_t consumed = 16;
      if (p[15] >= 0xc0) consumed = 15;
      else if (p[14] >= 0xe0) consumed = 14;
      else if (p[13] >= 0xf0) consumed = 13;
      index += consumed;
      continue;
    }
#endif
    // Inspect this group once. A multibyte character may extend past the
    // group boundary, so its continuation bytes are checked against value.
    const auto group_end = index + std::min(remaining, sizeof(std::uint64_t));
    do {
      const auto first = static_cast<unsigned char>(value[index++]);
      if (first <= 0x7f) continue;
      // The leading byte determines both the sequence length and the legal
      // range of the second byte (overlongs, surrogates and U+10FFFF).
      if (first < 0xc2 || first > 0xf4 || index == value.size()) return false;
      const auto second = static_cast<unsigned char>(value[index++]);
      if ((second & 0xc0) != 0x80) return false;
      if (first < 0xe0) continue;
      if (first < 0xf0) {
        if ((first == 0xe0 && second < 0xa0) || (first == 0xed && second >= 0xa0))
          return false;
      } else {
        if ((first == 0xf0 && second < 0x90) || (first == 0xf4 && second >= 0x90))
          return false;
        if (index == value.size() || (value[index++] & 0xc0) != 0x80) return false;
      }
      if (index == value.size() || (value[index++] & 0xc0) != 0x80) return false;
    } while (index < group_end);
  }
  return true;
}

bool valid_close_code(std::uint16_t code) noexcept {
  if (code < 1000 || code >= 5000) return false;
  if (code == 1004 || code == 1005 || code == 1006 || code == 1015)
    return false;
  return code <= 1014 || code >= 3000;
}

template <std::size_t Size>
std::array<unsigned char, Size> random_websocket_bytes() {
  static_assert(Size % sizeof(std::uint32_t) == 0);
  std::array<unsigned char, Size> bytes;
  std::random_device random;
  std::uniform_int_distribution<std::uint32_t> distribution;
  for (std::size_t i = 0; i < Size; i += sizeof(std::uint32_t)) {
    const auto word = distribution(random);
    std::memcpy(bytes.data() + i, &word, sizeof(word));
  }
  return bytes;
}

std::string random_websocket_key() {
  const auto bytes = random_websocket_bytes<16>();
  return base64_encode(std::string_view(reinterpret_cast<const char *>(bytes.data()),
                                        bytes.size()));
}

class UvWebSocketChannel final : public WebSocket::Channel {
public:
  UvWebSocketChannel(std::shared_ptr<Connection> connection,
                     ReadBuffer buffered, bool client_side,
                     std::string protocol, std::chrono::milliseconds timeout)
      : connection_(std::move(connection)), buffer_(std::move(buffered)),
        client_side_(client_side), protocol_(std::move(protocol)),
        timeout_(timeout), runtime_(client_side_ ? connection_->runtime()
                                                : nullptr) {}

  ~UvWebSocketChannel() override {
    if (client_side_ && runtime_) {
      connection_->close();
      stop_runtime(std::move(runtime_));
    }
  }

  Task<Result<WebSocket::Message>> read() override {
    for (;;) {
      if (buffer_.size() < 2) {
        if (auto error = co_await need(2); error) co_return error;
      }
      const auto first = static_cast<unsigned char>(buffer_[0]);
      const auto second = static_cast<unsigned char>(buffer_[1]);
      const bool final = (first & 0x80) != 0;
      if ((first & 0x70) != 0) {
        co_await close(1002, "RSV bits are not supported");
        co_return ErrorInfo{Error::protocol, "Invalid WebSocket RSV bits"};
      }
      const unsigned opcode = first & 0x0f;
      const bool masked = (second & 0x80) != 0;
      if (masked == client_side_) {
        co_await close(1002, "Invalid masking direction");
        co_return ErrorInfo{Error::protocol, "Invalid WebSocket mask direction"};
      }
      std::uint64_t length = second & 0x7f;
      std::size_t cursor = 2;
      if (length == 126) {
        if (buffer_.size() < 4) {
          if (auto error = co_await need(4); error) co_return error;
        }
        length = (static_cast<unsigned char>(buffer_[2]) << 8) |
                 static_cast<unsigned char>(buffer_[3]);
        if (length < 126)
          co_return ErrorInfo{Error::protocol,
                              "Non-minimal WebSocket frame length"};
        cursor = 4;
      } else if (length == 127) {
        if (buffer_.size() < 10) {
          if (auto error = co_await need(10); error) co_return error;
        }
        if ((static_cast<unsigned char>(buffer_[2]) & 0x80) != 0)
          co_return ErrorInfo{Error::protocol, "Invalid WebSocket length"};
        length = 0;
        for (int index = 0; index < 8; ++index)
          length = (length << 8) | static_cast<unsigned char>(buffer_[2 + index]);
        if (length <= 65535)
          co_return ErrorInfo{Error::protocol,
                              "Non-minimal WebSocket frame length"};
        cursor = 10;
      }
      const bool control = opcode >= 8;
      if ((control && (!final || length > 125)) || length > 64 * 1024 * 1024)
        co_return ErrorInfo{Error::protocol, "Invalid WebSocket frame length"};
      std::array<unsigned char, 4> mask{};
      if (masked) {
        if (buffer_.size() < cursor + 4) {
          if (auto error = co_await need(cursor + 4); error) co_return error;
        }
        std::memcpy(mask.data(), buffer_.data() + cursor, 4);
        cursor += 4;
      }
      if (length > std::numeric_limits<std::size_t>::max() - cursor)
        co_return ErrorInfo{Error::body_too_large, "WebSocket frame is too large"};
      const auto frame_size = cursor + static_cast<std::size_t>(length);
      if (buffer_.size() < frame_size) {
        if (auto error = co_await need(frame_size); error) co_return error;
      }
      if ((opcode == 1 || opcode == 2) && !fragmented_active_) {
        const auto type = opcode == 1 ? WebSocket::MessageType::text
                                      : WebSocket::MessageType::binary;
        if (final) {
          WebSocket::Message message{type, {}};
          if (length == 0) buffer_.consume(frame_size);
          else take_payload(message.data, cursor, frame_size, masked, mask);
          if (opcode == 1 && !valid_utf8(message.data))
            co_return ErrorInfo{Error::protocol, "Invalid WebSocket UTF-8"};
          co_return message;
        }
        take_payload(fragmented_, cursor, frame_size, masked, mask);
        fragmented_active_ = true;
        fragmented_type_ = type;
        continue;
      }
      if (opcode == 0) {
        if (!fragmented_active_ || length > 64 * 1024 * 1024 - fragmented_.size()) {
          buffer_.consume(frame_size);
          if (!fragmented_active_)
            co_return ErrorInfo{Error::protocol, "Unexpected WebSocket continuation"};
          co_return ErrorInfo{Error::body_too_large, "WebSocket message is too large"};
        }
        take_payload(fragmented_, cursor, frame_size, masked, mask);
        if (!final) continue;
        fragmented_active_ = false;
        auto message = WebSocket::Message{fragmented_type_, std::move(fragmented_)};
        fragmented_.clear();
        if (message.type == WebSocket::MessageType::text && !valid_utf8(message.data))
          co_return ErrorInfo{Error::protocol, "Invalid WebSocket UTF-8"};
        co_return message;
      }
      if (opcode == 8 || opcode == 9 || opcode == 10) {
        std::string payload;
        take_payload(payload, cursor, frame_size, masked, mask);
        if (opcode == 8) {
          auto status = close_status(payload);
          if (status.code == Error::websocket_closed) {
            if (open_.exchange(false)) co_await send_frame(8, std::move(payload));
            connection_->close();
          }
          co_return status;
        }
        if (opcode == 9) co_await send_frame(10, payload);
        co_return WebSocket::Message{opcode == 9 ? WebSocket::MessageType::ping
                                                 : WebSocket::MessageType::pong,
                                     std::move(payload)};
      }
      buffer_.consume(frame_size);
      if (opcode == 1 || opcode == 2)
        co_return ErrorInfo{Error::protocol,
                            "New WebSocket data frame during fragmentation"};
      co_return ErrorInfo{Error::protocol, "Unsupported WebSocket opcode"};
    }
  }

  Task<bool> send(std::string data, bool binary) override {
    if (!open_) co_return false;
    if (data.size() > 64 * 1024 * 1024 || (!binary && !valid_utf8(data)))
      co_return false;
    co_return !(co_await send_frame(binary ? 2 : 1, std::move(data)));
  }

  Task<void> ping(std::string data) override {
    if (data.size() <= 125) co_await send_frame(9, std::move(data));
  }

  Task<void> close(std::uint16_t code, std::string reason) override {
    if (!open_.exchange(false)) co_return;
    if (!valid_close_code(code) || !valid_utf8(reason)) {
      code = 1002;
      reason = "Invalid close payload";
    }
    if (reason.size() > 123) reason.resize(123);
    while (!valid_utf8(reason) && !reason.empty()) reason.pop_back();
    std::string payload;
    payload.push_back(static_cast<char>(code >> 8));
    payload.push_back(static_cast<char>(code & 0xff));
    payload += reason;
    co_await send_frame(8, std::move(payload));
    connection_->close();
  }

  bool open() const noexcept override {
    return open_ && connection_ && connection_->open();
  }
  std::string subprotocol() const override { return protocol_; }

private:
  static ErrorInfo close_status(std::string_view payload) {
    if (payload.size() == 1) return {Error::protocol, "Invalid WebSocket close frame"};
    std::uint16_t code = 1000;
    std::string_view reason;
    if (!payload.empty()) {
      code = static_cast<std::uint16_t>((static_cast<unsigned char>(payload[0]) << 8) |
                                        static_cast<unsigned char>(payload[1]));
      reason = payload.substr(2);
      if (!valid_close_code(code) || !valid_utf8(reason))
        return {Error::protocol, "Invalid WebSocket close payload"};
    }
    auto message = "WebSocket closed with code " + std::to_string(code);
    if (!reason.empty()) message.append(": ").append(reason);
    return {Error::websocket_closed, std::move(message)};
  }

  // Append directly to the owning message. Each continuation starts its mask
  // at byte zero, even when the previous fragment had an odd length.
  void take_payload(std::string &destination, std::size_t cursor,
                    std::size_t frame_size, bool masked,
                    const std::array<unsigned char, 4> &mask) {
    const auto count = frame_size - cursor;
    if (masked) {
      const auto start = destination.size();
      destination.resize(start + count);
      apply_websocket_mask(destination.data() + start, buffer_.data() + cursor, count, mask);
    } else {
      destination.append(buffer_.data() + cursor, count);
    }
    buffer_.consume(frame_size);
  }

  Task<ErrorInfo> need(std::size_t count) {
    while (buffer_.size() < count) {
      auto chunk = co_await connection_->read(timeout_);
      if (!chunk) co_return chunk.error();
      if (chunk->eof) {
        open_ = false;
        co_return ErrorInfo{Error::websocket_closed, "WebSocket transport closed"};
      }
      buffer_.append_view(chunk->view());
    }
    co_return ErrorInfo{};
  }

  Task<ErrorInfo> send_frame(unsigned opcode, std::string payload) {
    if (!connection_ || !connection_->open())
      co_return ErrorInfo{Error::websocket_closed, "WebSocket is closed"};
    while (writing_.exchange(true)) co_await chhttp::sleep_for(1ms);
    struct Unlock {
      std::atomic_bool &value;
      ~Unlock() { value = false; }
    } unlock{writing_};
    std::string frame;
    const std::size_t header_size = (payload.size() <= 125 ? 2 :
                                      payload.size() <= 65535 ? 4 : 10) +
                                     (client_side_ ? 4 : 0);
    frame.reserve(header_size + (payload.size() <= 64 * 1024 ? payload.size() : 0));
    frame.push_back(static_cast<char>(0x80 | opcode));
    const unsigned char mask_bit = client_side_ ? 0x80 : 0;
    if (payload.size() <= 125) {
      frame.push_back(static_cast<char>(mask_bit | payload.size()));
    } else if (payload.size() <= 65535) {
      frame.push_back(static_cast<char>(mask_bit | 126));
      frame.push_back(static_cast<char>((payload.size() >> 8) & 0xff));
      frame.push_back(static_cast<char>(payload.size() & 0xff));
    } else {
      frame.push_back(static_cast<char>(mask_bit | 127));
      const auto length = static_cast<std::uint64_t>(payload.size());
      for (int shift = 56; shift >= 0; shift -= 8)
        frame.push_back(static_cast<char>((length >> shift) & 0xff));
    }
    if (client_side_) {
      const auto mask = random_websocket_bytes<4>();
      frame.append(reinterpret_cast<const char *>(mask.data()), mask.size());
      apply_websocket_mask(payload.data(), payload.data(), payload.size(), mask);
    }
    if (payload.size() <= 64 * 1024) {
      frame += payload;
      co_return co_await connection_->write(std::move(frame), timeout_);
    }
    if (auto error = co_await connection_->write(std::move(frame), timeout_); error)
      co_return error;
    co_return co_await write_body_bytes(connection_, payload, timeout_);
  }

  std::shared_ptr<Connection> connection_;
  ReadBuffer buffer_;
  bool client_side_{false};
  std::string protocol_;
  std::chrono::milliseconds timeout_;
  std::atomic_bool open_{true};
  std::atomic_bool writing_{false};
  std::string fragmented_;
  WebSocket::MessageType fragmented_type_{WebSocket::MessageType::text};
  bool fragmented_active_{false};
  std::shared_ptr<Runtime> runtime_;
};

// Parsing a complete head never suspends. Keep its temporary owning fields
// on the stack rather than in the incremental reader's coroutine frame.
Result<RequestHeadResult> parse_request_head(ReadBuffer &buffer,
                                            std::string_view bytes,
                                            bool duplicate_headers) {
  auto head = parse_head(bytes);
  if (!head) return head.error();
  Request request;
  // The start line is a view into the borrowed head, so everything derived from
  // it is copied out before the buffer is advanced. The parsed headers already
  // own their storage.
  const auto first_space = head->start_line.find(' ');
  const auto last_space = head->start_line.rfind(' ');
  if (first_space == std::string_view::npos || last_space == first_space ||
      head->start_line.find(' ', first_space + 1) != last_space)
    return ErrorInfo{Error::protocol, "Malformed HTTP request line"};
  request.method = head->start_line.substr(0, first_space);
  request.target = head->start_line.substr(first_space + 1,
                                           last_space - first_space - 1);
  const bool invalid_target = std::ranges::any_of(
      request.target, [](unsigned char ch) { return ch <= 0x20 || ch == 0x7f; });
  if (!valid_header_name(request.method) || request.target.empty() || invalid_target)
    return ErrorInfo{Error::protocol, "Invalid HTTP request line"};
  if (!parse_version(head->start_line.substr(last_space + 1), request.version))
    return ErrorInfo{Error::protocol, "Unsupported HTTP version"};
  buffer.consume(bytes.size() + 2);
  if (request.version == 11) {
    if (head->invalid_host)
      return ErrorInfo{Error::protocol, "Invalid HTTP Host header"};
    if (head->hosts != 1)
      return ErrorInfo{Error::protocol,
                       "HTTP/1.1 request must have exactly one Host header"};
  }
  request.keep_alive = keep_alive(request.version, *head);
  // The routing target only needs to be inspected, so it borrows the request
  // target unless an absolute-form request forces the origin-form target to be
  // materialised. Path and query are then decoded straight from the view, which
  // removes two string allocations per request.
  std::string absolute_target;
  std::string_view routing_target = request.target;
  if (!routing_target.starts_with('/') &&
      routing_target.find("://") != std::string_view::npos) {
    auto absolute = parse_url(routing_target);
    if (!absolute)
      return ErrorInfo{Error::protocol,
                       "Invalid absolute HTTP request target: " +
                           absolute.error().message};
    absolute_target = std::move(absolute->target);
    routing_target = absolute_target;
  }
  const auto query = routing_target.find('?');
  std::string_view raw_path = routing_target.substr(0, query);
  if (raw_path.empty()) raw_path = "/";
  auto decoded_path = url_decode(raw_path);
  if (!decoded_path)
    return ErrorInfo{Error::protocol,
                     "Invalid encoded HTTP request path: " +
                         decoded_path.error().message};
  request.path = std::move(*decoded_path);
  if (query != std::string_view::npos)
    request.query = parse_query(routing_target.substr(query + 1));
  if (head->has_expect && !head->expect_continue)
    return ErrorInfo{Error::protocol, "Unsupported HTTP expectation"};
  RequestBodyState body_state{
      .headers = std::move(head->headers),
      .content_length = head->content_length,
      .chunked = head->chunked,
      .expect_continue = head->expect_continue};
  if (duplicate_headers) request.headers = body_state.headers;
  return RequestHeadResult{std::move(request), std::move(body_state)};
}

} // namespace

Task<Result<RequestHeadResult>>
read_request_head(const std::shared_ptr<Connection> &connection,
                  ReadBuffer &buffer, const HttpReadOptions &options,
                  bool duplicate_headers) {
  const auto buffered_end = find_head_end(buffer.view());
  auto bytes = buffered_end != std::string_view::npos
                   ? buffered_head_bytes(buffer, buffered_end, options)
                   : co_await read_head_bytes(connection, buffer, options);
  if (!bytes) co_return bytes.error();
  co_return parse_request_head(buffer, *bytes, duplicate_headers);
}

Task<Result<std::string>>
read_request_body(const std::shared_ptr<Connection> &connection,
                  ReadBuffer &buffer, RequestBodyState &state,
                  const HttpReadOptions &options) {
  if (state.expect_continue && !state.continue_sent) {
    auto continued = co_await connection->write("HTTP/1.1 100 Continue\r\n\r\n",
                                                 options.read_timeout);
    if (continued) co_return continued;
    state.continue_sent = true;
  }
  ParsedHead head{
      // Moving the parsed fields into the body reader keeps trailers in the
      // same storage, so a request with a body does not copy every header.
      .headers = std::move(state.headers),
      .content_length = state.content_length,
      .chunked = state.chunked};
  // Only the decoding path needs a mutated option set; copying it would duplicate
  // every callback for the common non-compressed request.
  std::optional<HttpReadOptions> decoded_options;
  const auto *encoding = find_header(head.headers, "Content-Encoding");
  const bool decode = options.auto_decompress && encoding != nullptr &&
                      !encoding->empty() && !iequals(*encoding, "identity");
  std::unique_ptr<StreamingDecoder> decoder;
  std::string decoded_body;
  std::uint64_t decoded_received = 0;
  ErrorInfo decode_error;
  const auto consume_decoded = [&](std::string_view data) -> Task<ErrorInfo> {
    if (data.empty()) co_return ErrorInfo{};
    if (options.cancelled && options.cancelled())
      co_return ErrorInfo{Error::cancelled, "Request cancelled"};
    if (options.deadline && std::chrono::steady_clock::now() >= *options.deadline)
      co_return ErrorInfo{Error::timeout, "Request deadline exceeded"};
    if (data.size() > options.max_body_size ||
        decoded_received > options.max_body_size - data.size())
      co_return ErrorInfo{Error::body_too_large,
                          "Decoded request body exceeds configured limit"};
    decoded_received += data.size();
    try {
      if (options.on_data) {
        if (!options.on_data(data))
          co_return ErrorInfo{Error::cancelled,
                              "Request body callback cancelled the transfer"};
      } else if (options.on_data_async) {
        const bool accepted = co_await options.on_data_async(data);
        if (!connection->runtime()->on_loop_thread())
          co_await resume_on(connection->runtime());
        if (!accepted)
          co_return ErrorInfo{
              Error::cancelled,
              "Request async body callback cancelled the transfer"};
      } else {
        decoded_body.append(data);
      }
      if (options.on_progress && !options.on_progress(TransferProgress{
                                     decoded_received, std::nullopt}))
        co_return ErrorInfo{Error::cancelled,
                            "Request progress callback cancelled the transfer"};
    } catch (const std::exception &exception) {
      co_return ErrorInfo{Error::internal, "Request body callback failed: " +
                                               std::string(exception.what())};
    } catch (...) {
      co_return ErrorInfo{Error::internal, "Request body callback failed"};
    }
    co_return ErrorInfo{};
  };
  if (decode) {
    auto created = StreamingDecoder::create(*encoding, options.max_body_size);
    if (!created) co_return created.error();
    decoder = std::move(*created);
    decoded_options = options;
    decoded_options->on_data = {};
    decoded_options->on_data_async = [&](std::string_view data) -> Task<bool> {
      decode_error = co_await decoder->feed(data, false, consume_decoded);
      co_return !decode_error;
    };
    decoded_options->on_progress = {};
  }
  auto body = co_await read_body(connection, buffer, head,
                                 decoded_options ? *decoded_options : options,
                                 false, false);
  if (!connection->runtime()->on_loop_thread())
    co_await resume_on(connection->runtime());
  if (!body) {
    // The caller still observes the parsed fields when the body read fails.
    state.headers = std::move(head.headers);
    co_return decode_error ? decode_error : body.error();
  }
  state.headers = std::move(head.headers);
  if (decode) {
    if (auto error = co_await decoder->feed({}, true, consume_decoded); error)
      co_return error;
    state.headers.erase("Content-Encoding");
    state.headers.erase("Content-Length");
    co_return decoded_body;
  }
  co_return body;
}

Task<Result<Request>> read_request(const std::shared_ptr<Connection> &connection,
                                   ReadBuffer &buffer,
                                   const HttpReadOptions &options) {
  auto head = co_await read_request_head(connection, buffer, options);
  if (!head) co_return head.error();
  auto body = co_await read_request_body(connection, buffer, head->body, options);
  if (!body) co_return body.error();
  auto request = std::move(head->request);
  request.body = std::move(*body);
  request.headers = std::move(head->body.headers);
  co_return request;
}

Task<ResponseResult> read_response(
    const std::shared_ptr<Connection> &connection, ReadBuffer &buffer,
    std::string_view request_method, const HttpReadOptions &options) {
  for (;;) {
    const auto buffered_end = find_head_end(buffer.view());
    auto bytes = buffered_end != std::string_view::npos
                     ? buffered_head_bytes(buffer, buffered_end, options)
                     : co_await read_head_bytes(connection, buffer, options);
    if (!bytes) co_return bytes.error();
    auto head = parse_head(*bytes);
    if (!head) co_return head.error();
    // The start line borrows the head, so the version and status are decoded
    // before the buffer is advanced.
    const auto first_space = head->start_line.find(' ');
    const auto second_space = head->start_line.find(' ', first_space + 1);
    if (first_space == std::string_view::npos)
      co_return ErrorInfo{Error::protocol, "Malformed HTTP status line"};
    Response response;
    if (!parse_version(head->start_line.substr(0, first_space),
                       response.version))
      co_return ErrorInfo{Error::protocol, "Unsupported HTTP response version"};
    const auto status_text = head->start_line.substr(
        first_space + 1, second_space == std::string_view::npos
                             ? std::string_view::npos
                             : second_space - first_space - 1);
    const auto conversion = std::from_chars(status_text.data(),
                                             status_text.data() + status_text.size(),
                                             response.status);
    if (status_text.size() != 3 || conversion.ec != std::errc{} ||
        conversion.ptr != status_text.data() + status_text.size() ||
        response.status < 100)
      co_return ErrorInfo{Error::protocol, "Invalid HTTP response status"};
    // The start line and every field have been copied out, so the borrowed head
    // can be released.
    buffer.consume(bytes->size() + 2);
    response.keep_alive = keep_alive(response.version, *head);
    const bool no_body = iequals(request_method, "HEAD") ||
                         (iequals(request_method, "CONNECT") &&
                          response.status >= 200 && response.status < 300) ||
                         status_has_no_body(response.status);
    const bool until_eof = !no_body && !head->chunked && !head->content_length;
    if (until_eof) response.keep_alive = false;
    const bool informational = response.status >= 100 && response.status < 200 &&
                               response.status != 101;
    if (!informational && options.on_response_head) {
      try {
        if (!options.on_response_head(response.status, response.version,
                                      head->headers, response.keep_alive))
          co_return ErrorInfo{Error::cancelled,
                              "HTTP response head callback rejected the response"};
        if (options.deadline &&
            std::chrono::steady_clock::now() >= *options.deadline)
          co_return ErrorInfo{Error::timeout, "Request deadline exceeded"};
      } catch (const std::exception &exception) {
        co_return ErrorInfo{Error::internal,
                            "HTTP response head callback failed: " +
                                std::string(exception.what())};
      } catch (...) {
        co_return ErrorInfo{Error::internal,
                            "HTTP response head callback failed"};
      }
    }
    // Only the decoding path needs a mutated option set; copying it would
    // duplicate every callback for the common uncompressed response.
    std::optional<HttpReadOptions> decoded_options;
    const auto *encoding = find_header(head->headers, "Content-Encoding");
    const bool decode = !no_body && options.auto_decompress &&
                        encoding != nullptr && !encoding->empty() &&
                        !iequals(*encoding, "identity");
    std::unique_ptr<StreamingDecoder> decoder;
    std::string decoded_body;
    std::uint64_t decoded_received = 0;
    ErrorInfo decode_error;
    // Synchronous delivery needs no Task frame/shared state for each expanded
    // 32 KiB block. Async consumers retain the awaited path below.
    const auto consume_decoded_sync = [&](std::string_view data) -> ErrorInfo {
      if (data.empty()) return {};
      if (options.cancelled && options.cancelled())
        return {Error::cancelled, "Request cancelled"};
      if (options.deadline && std::chrono::steady_clock::now() >= *options.deadline)
        return {Error::timeout, "Request deadline exceeded"};
      decoded_received += data.size();
      try {
        if (options.on_data) {
          if (!options.on_data(data))
            return {Error::cancelled, "HTTP body callback cancelled the transfer"};
        } else {
          decoded_body.append(data);
        }
        if (options.on_progress && !options.on_progress(
                TransferProgress{decoded_received, std::nullopt}))
          return {Error::cancelled, "HTTP progress callback cancelled the transfer"};
        if (options.deadline && std::chrono::steady_clock::now() >= *options.deadline)
          return {Error::timeout, "Request deadline exceeded"};
      } catch (const std::exception &exception) {
        return {Error::internal, "HTTP body callback failed: " + std::string(exception.what())};
      } catch (...) {
        return {Error::internal, "HTTP body callback failed"};
      }
      return {};
    };
    const auto consume_decoded = [&](std::string_view data) -> Task<ErrorInfo> {
      if (data.empty()) co_return ErrorInfo{};
      if (options.cancelled && options.cancelled())
        co_return ErrorInfo{Error::cancelled, "Request cancelled"};
      if (options.deadline &&
          std::chrono::steady_clock::now() >= *options.deadline)
        co_return ErrorInfo{Error::timeout, "Request deadline exceeded"};
      decoded_received += data.size();
      try {
        if (options.on_data) {
          if (!options.on_data(data))
            co_return ErrorInfo{Error::cancelled,
                                "HTTP body callback cancelled the transfer"};
        } else if (options.on_data_async) {
          const bool accepted = co_await options.on_data_async(data);
          if (!connection->runtime()->on_loop_thread())
            co_await resume_on(connection->runtime());
          if (!accepted)
            co_return ErrorInfo{
                Error::cancelled,
                "HTTP async body callback cancelled the transfer"};
        } else {
          decoded_body.append(data);
        }
        if (options.on_progress && !options.on_progress(TransferProgress{
                                       decoded_received, std::nullopt}))
          co_return ErrorInfo{Error::cancelled,
                              "HTTP progress callback cancelled the transfer"};
        if (options.deadline &&
            std::chrono::steady_clock::now() >= *options.deadline)
          co_return ErrorInfo{Error::timeout, "Request deadline exceeded"};
      } catch (const std::exception &exception) {
        co_return ErrorInfo{Error::internal, "HTTP body callback failed: " +
                                                 std::string(exception.what())};
      } catch (...) {
        co_return ErrorInfo{Error::internal, "HTTP body callback failed"};
      }
      co_return ErrorInfo{};
    };
    if (decode) {
      auto created = StreamingDecoder::create(*encoding, options.max_body_size);
      if (!created) co_return created.error();
      decoder = std::move(*created);
      decoded_options = options;
      decoded_options->on_data = {};
      decoded_options->on_data_async =
          [&](std::string_view data) -> Task<bool> {
        if (options.on_data_async)
          decode_error = co_await decoder->feed(data, false, consume_decoded);
        else
          decode_error = co_await decoder->feed(data, false, consume_decoded_sync);
        co_return !decode_error;
      };
      decoded_options->on_progress = {};
    }
    std::string received_body;
    if (!no_body) {
      auto body = co_await read_body(connection, buffer, *head,
                                     decoded_options ? *decoded_options : options,
                                     until_eof, no_body);
      if (!connection->runtime()->on_loop_thread())
        co_await resume_on(connection->runtime());
      if (!body) co_return decode_error ? decode_error : body.error();
      received_body = std::move(*body);
    }
    response.body = std::move(received_body);
    response.headers = std::move(head->headers);
    if (decode) {
      auto error = options.on_data_async
          ? co_await decoder->feed({}, true, consume_decoded)
          : co_await decoder->feed({}, true, consume_decoded_sync);
      if (error) co_return error;
      response.body = std::move(decoded_body);
      response.headers.erase("Content-Encoding");
      if (options.on_data || options.on_data_async)
        response.headers.erase("Content-Length");
      else
        response.headers.set("Content-Length",
                             std::to_string(response.body.size()));
    }
    if (informational) continue;
    co_return response;
  }
}

namespace {

class RequestBodySink final : public StreamWriter::Sink {
public:
  RequestBodySink(std::shared_ptr<Connection> connection, bool chunked,
                  std::optional<std::uint64_t> length,
                  std::chrono::milliseconds timeout,
                  ProgressHandler on_progress)
      : connection_(std::move(connection)), chunked_(chunked), total_(length),
        remaining_(length), timeout_(timeout),
        on_progress_(std::move(on_progress)) {}

  Task<bool> write(std::string data) override {
    if (error_ || finished_ || !connection_->open())
      co_return false;
    if (data.empty())
      co_return true;
    if (remaining_ && data.size() > *remaining_) {
      error_ = {Error::protocol,
                "Streamed request body exceeds declared Content-Length"};
      attach_context(error_);
      co_return false;
    }
    const auto size = data.size();
    auto error = chunked_
                     ? co_await write_stream_chunk(connection_, data, timeout_)
                     : co_await connection_->write(std::move(data), timeout_);
    if (error) {
      error_ = std::move(error);
      attach_context(error_);
      co_return false;
    }
    if (remaining_)
      *remaining_ -= size;
    uploaded_ += size;
    try {
      if (on_progress_ && !on_progress_(TransferProgress{uploaded_, total_})) {
        error_ = {Error::cancelled,
                  "HTTP upload progress callback cancelled the transfer"};
        attach_context(error_);
        co_return false;
      }
    } catch (const std::exception &exception) {
      error_ = {Error::internal, "HTTP upload progress callback failed: " +
                                     std::string(exception.what())};
      attach_context(error_);
      co_return false;
    } catch (...) {
      error_ = {Error::internal, "HTTP upload progress callback failed"};
      attach_context(error_);
      co_return false;
    }
    co_return true;
  }

  Task<bool> flush() override { co_return open(); }

  bool open() const noexcept override {
    return !error_ && !finished_ && connection_ && connection_->open();
  }

  Task<ErrorInfo> finish() {
    if (finished_)
      co_return error_;
    finished_ = true;
    if (error_)
      co_return error_;
    if (remaining_ && *remaining_ != 0) {
      ErrorInfo error{Error::protocol,
                      "Streamed request body is shorter than declared "
                      "Content-Length"};
      attach_context(error);
      co_return error;
    }
    if (chunked_) {
      auto error = co_await write_last_chunk(connection_, timeout_);
      if (error)
        attach_context(error);
      co_return error;
    }
    co_return ErrorInfo{};
  }

  [[nodiscard]] std::uint64_t uploaded() const noexcept { return uploaded_; }

  void attach_context(ErrorInfo &error) const {
    error.transfer = TransferContext{.phase = TransferPhase::request_body,
                                     .uploaded = uploaded_};
  }

private:
  std::shared_ptr<Connection> connection_;
  bool chunked_{false};
  std::optional<std::uint64_t> total_;
  std::optional<std::uint64_t> remaining_;
  std::chrono::milliseconds timeout_;
  ProgressHandler on_progress_;
  std::uint64_t uploaded_{0};
  ErrorInfo error_;
  bool finished_{false};
};

} // namespace

Task<ErrorInfo> write_request(const std::shared_ptr<Connection> &connection,
                              const Request &request,
                              std::string_view wire_target,
                              std::chrono::milliseconds timeout,
                              ProgressHandler on_upload_progress) {
  const bool invalid_target = std::ranges::any_of(
      wire_target, [](unsigned char ch) { return ch <= 0x20 || ch == 0x7f; });
  if (!valid_header_name(request.method) || wire_target.empty() ||
      invalid_target || (request.version != 10 && request.version != 11))
    co_return ErrorInfo{Error::protocol, "Invalid outbound HTTP request line"};
  if (request.body_stream && !request.body.empty())
    co_return ErrorInfo{Error::invalid_argument,
                        "Configure either a buffered or streamed request body"};
  const bool streaming = static_cast<bool>(request.body_stream);
  const bool chunked = streaming && !request.body_stream_length;
  if (chunked && request.version == 10)
    co_return ErrorInfo{
        Error::invalid_argument,
        "HTTP/1.0 streamed request bodies require a Content-Length"};

  // Serialize overrides instead of copying the whole field set: Headers::set
  // replaces the first equal field in place and appends when there is none, so
  // the emitted order stays identical without a per-request header copy.
  std::string generated_length;
  std::array<HeadOverride, 4> overrides;
  std::size_t override_count = 0;
  std::array<std::string_view, 2> omitted;
  std::size_t omitted_count = 0;
  if (chunked) {
    omitted[omitted_count++] = "Content-Length";
    overrides[override_count++] = {"Transfer-Encoding", "chunked"};
  } else {
    omitted[omitted_count++] = "Transfer-Encoding";
    generated_length = std::to_string(streaming ? *request.body_stream_length
                                                : request.body.size());
    overrides[override_count++] = {"Content-Length", generated_length};
  }
  if (find_header(request.headers, "Connection") == nullptr)
    overrides[override_count++] = {"Connection",
                                   request.keep_alive ? "keep-alive" : "close"};
  if (find_header(request.headers, "User-Agent") == nullptr)
    overrides[override_count++] = {"User-Agent", "chhttp/0.4"};
  // A body that will be coalesced with the head is accounted for here so the
  // serialized message is allocated once.
  constexpr std::size_t coalesce_limit = 64 * 1024;
  const std::size_t body_reserve =
      !streaming && request.body.size() <= coalesce_limit ? request.body.size()
                                                          : 0;
  auto output =
      serialize_head({request.method, " ", wire_target,
                      request.version == 10 ? " HTTP/1.0" : " HTTP/1.1"}, request.headers,
                     std::span(overrides.data(), override_count),
                     std::span(omitted.data(), omitted_count), body_reserve);
  if (!output)
    co_return output.error();
  if (streaming) {
    if (auto error = co_await connection->write(std::move(*output), timeout);
        error) {
      error.transfer = TransferContext{.phase = TransferPhase::request_head};
      co_return error;
    }
    auto sink = std::make_shared<RequestBodySink>(
        connection, chunked, request.body_stream_length, timeout,
        std::move(on_upload_progress));
    StreamWriter writer(sink);
    try {
      co_await request.body_stream(writer);
    } catch (const StreamError &exception) {
      auto error = exception.error();
      error.transfer = TransferContext{.phase = TransferPhase::request_body,
                                       .uploaded = sink->uploaded()};
      co_return error;
    } catch (const std::exception &exception) {
      ErrorInfo error{Error::internal, "Streamed request producer failed: " +
                                           std::string(exception.what())};
      error.transfer = TransferContext{.phase = TransferPhase::request_body,
                                       .uploaded = sink->uploaded()};
      co_return error;
    } catch (...) {
      ErrorInfo error{Error::internal, "Streamed request producer failed"};
      error.transfer = TransferContext{.phase = TransferPhase::request_body,
                                       .uploaded = sink->uploaded()};
      co_return error;
    }
    co_return co_await sink->finish();
  }
  if (request.body.size() > coalesce_limit) {
    if (auto error = co_await connection->write(std::move(*output), timeout); error) {
      error.transfer = TransferContext{.phase = TransferPhase::request_head};
      co_return error;
    }
    auto sink = std::make_shared<RequestBodySink>(
        connection, false, request.body.size(), timeout, std::move(on_upload_progress));
    for (std::size_t offset = 0; offset < request.body.size(); offset += 64 * 1024) {
      if (!co_await sink->write(request.body.substr(offset, 64 * 1024))) break;
    }
    co_return co_await sink->finish();
  }
  *output += request.body;
  if (auto error = co_await connection->write(std::move(*output), timeout);
      error) {
    error.transfer = TransferContext{
        .phase = request.body.empty() ? TransferPhase::request_head
                                      : TransferPhase::request_body};
    co_return error;
  }
  if (!request.body.empty()) {
    try {
      if (on_upload_progress &&
          !on_upload_progress(
              TransferProgress{request.body.size(), request.body.size()})) {
        ErrorInfo error{Error::cancelled,
                        "HTTP upload progress callback cancelled the transfer"};
        error.transfer = TransferContext{.phase = TransferPhase::request_body,
                                         .uploaded = request.body.size()};
        co_return error;
      }
    } catch (const std::exception &exception) {
      ErrorInfo error{Error::internal,
                      "HTTP upload progress callback failed: " +
                          std::string(exception.what())};
      error.transfer = TransferContext{.phase = TransferPhase::request_body,
                                       .uploaded = request.body.size()};
      co_return error;
    } catch (...) {
      ErrorInfo error{Error::internal, "HTTP upload progress callback failed"};
      error.transfer = TransferContext{.phase = TransferPhase::request_body,
                                       .uploaded = request.body.size()};
      co_return error;
    }
  }
  co_return ErrorInfo{};
}

namespace {

// Builds the response head in one allocation. Overrides are substituted while
// the caller's field set is emitted, mirroring Headers::set/erase, so no header
// copy is made.
Result<std::string> build_response_head(const Request &request,
                                        const Response &response, bool chunked,
                                        std::optional<std::uint64_t> content_length,
                                        std::size_t body_reserve = 0) {
  if ((response.version != 10 && response.version != 11) ||
      response.status < 100 || response.status > 999)
    return ErrorInfo{Error::protocol, "Invalid outbound HTTP response line"};
  const bool keep = request.keep_alive && response.keep_alive;
  std::string generated_length;
  std::array<HeadOverride, 4> overrides;
  std::size_t override_count = 0;
  std::array<std::string_view, 2> omitted;
  std::size_t omitted_count = 0;
  if (find_header(response.headers, "Server") == nullptr)
    overrides[override_count++] = {"Server", "chhttp/0.4"};
  overrides[override_count++] = {"Connection", keep ? "keep-alive" : "close"};
  if ((response.status >= 100 && response.status < 200) ||
      response.status == 204) {
    omitted[omitted_count++] = "Content-Length";
    omitted[omitted_count++] = "Transfer-Encoding";
  } else if (response.status == 205) {
    omitted[omitted_count++] = "Transfer-Encoding";
    overrides[override_count++] = {"Content-Length", "0"};
  } else if (chunked) {
    omitted[omitted_count++] = "Content-Length";
    overrides[override_count++] = {"Transfer-Encoding", "chunked"};
  } else if (content_length) {
    omitted[omitted_count++] = "Transfer-Encoding";
    generated_length = std::to_string(*content_length);
    overrides[override_count++] = {"Content-Length", generated_length};
  } else {
    omitted[omitted_count++] = "Transfer-Encoding";
    omitted[omitted_count++] = "Content-Length";
  }
  const auto status = std::to_string(response.status);
  return serialize_head({response.version == 10 ? "HTTP/1.0 " : "HTTP/1.1 ",
                         status, " ", status_reason_view(response.status)}, response.headers,
                        std::span(overrides.data(), override_count),
                        std::span(omitted.data(), omitted_count), body_reserve);
}

} // namespace

Task<ErrorInfo> write_response_head(
    const std::shared_ptr<Connection> &connection, const Request &request,
    const Response &response, bool chunked,
    std::optional<std::uint64_t> content_length,
    std::chrono::milliseconds timeout) {
  auto output = build_response_head(request, response, chunked, content_length);
  if (!output) co_return output.error();
  co_return co_await connection->write(std::move(*output), timeout);
}

Task<ErrorInfo> write_response(const std::shared_ptr<Connection> &connection,
                               const Request &request, const Response &response,
                               std::chrono::milliseconds timeout) {
  const bool omit = iequals(request.method, "HEAD") ||
                    status_has_no_body(response.status);
  // A small buffered body is coalesced with the head into a single write, which
  // saves a syscall; write_body_bytes() would copy the body anyway.
  constexpr std::size_t coalesce_limit = 64 * 1024;
  if (!omit && !response.body.empty() &&
      response.body.size() <= coalesce_limit) {
    auto output = build_response_head(request, response, false,
                                      response.body.size(),
                                      response.body.size());
    if (!output) co_return output.error();
    output->append(response.body);
    co_return co_await connection->write(std::move(*output), timeout);
  }
  auto error = co_await write_response_head(connection, request, response, false,
                                             response.body.size(), timeout);
  if (error || omit || response.body.empty()) co_return error;
  co_return co_await write_body_bytes(connection, response.body, timeout);
}

namespace {

std::string make_chunk_frame(std::string_view data) {
  std::array<char, 2 * sizeof(std::size_t)> size;
  const auto converted = std::to_chars(size.data(), size.data() + size.size(),
                                      data.size(), 16);
  std::string output;
  output.reserve(data.size() + static_cast<std::size_t>(converted.ptr - size.data()) + 4);
  output.append(size.data(), converted.ptr);
  output.append("\r\n");
  output.append(data);
  output.append("\r\n");
  return output;
}

Task<ErrorInfo> write_chunk_blocks(const std::shared_ptr<Connection> &connection,
                                   std::string_view data,
                                   std::chrono::milliseconds timeout) {
  if (data.empty()) co_return ErrorInfo{};
  // A large producer write is legal, but must not require a second body-sized
  // allocation just to prepend chunk framing.
  const auto deadline = std::chrono::steady_clock::now() + std::max(timeout, 1ms);
  while (!data.empty()) {
    const auto remaining = std::chrono::ceil<std::chrono::milliseconds>(
        deadline - std::chrono::steady_clock::now());
    if (remaining <= 0ms)
      co_return ErrorInfo{Error::timeout, "Chunk write timed out"};
    const auto count = std::min<std::size_t>(data.size(), 64 * 1024);
    if (auto error = co_await connection->write(
            make_chunk_frame(data.substr(0, count)), remaining); error)
      co_return error;
    data.remove_prefix(count);
  }
  co_return ErrorInfo{};
}

} // namespace

Task<ErrorInfo> write_chunk(const std::shared_ptr<Connection> &connection,
                            std::string_view data,
                            std::chrono::milliseconds timeout) {
  // A single chunk needs only the transport's timeout and owned frame. Returning
  // its Task directly avoids a wrapper coroutine and deadline clock reads for
  // every small producer write. Connection still owns backpressure, cancellation
  // and loop fairness; larger writes retain the aggregate deadline above.
  if (!data.empty() && data.size() <= 64 * 1024)
    return connection->write(make_chunk_frame(data), std::max(timeout, 1ms));
  // An empty producer write is a no-op, not the final zero-length HTTP chunk.
  return write_chunk_blocks(connection, data, timeout);
}

Task<ErrorInfo> write_stream_chunk(const std::shared_ptr<Connection> &connection,
                                   std::string &data,
                                   std::chrono::milliseconds timeout) {
  // The producer already owns this buffer. Reuse its allocation when both
  // the hexadecimal prefix and trailing CRLF fit in its remaining capacity.
  if (!data.empty() && data.size() <= 64 * 1024 && data.capacity() - data.size() >= 5) {
    std::array<char, 7> header;
    auto end = std::to_chars(header.data(), header.data() + 5, data.size(), 16).ptr;
    *end++ = '\r';
    *end++ = '\n';
    const auto length = static_cast<std::size_t>(end - header.data());
    if (length + 2 <= data.capacity() - data.size()) {
      data.insert(0, header.data(), length);
      data.append("\r\n");
      return connection->write(std::move(data), std::max(timeout, 1ms));
    }
  }
  return write_chunk(connection, data, timeout);
}

Task<ErrorInfo> write_last_chunk(
    const std::shared_ptr<Connection> &connection,
    std::chrono::milliseconds timeout) {
  co_return co_await connection->write("0\r\n\r\n", timeout);
}

bool is_websocket_upgrade(const Request &request) {
  if (!iequals(request.method, "GET")) return false;
  // A single pass resolves the two connection tokens and both handshake fields,
  // so a GET that is not an upgrade costs one scan of the field set instead of
  // three.
  bool connection_upgrade = false;
  bool upgrade_websocket = false;
  std::size_t versions = 0;
  std::size_t keys = 0;
  for (const auto &[name, value] : request.headers) {
    if (iequals(name, "Connection")) {
      if (!connection_upgrade)
        connection_upgrade = header_value_has_token(value, "upgrade");
    } else if (iequals(name, "Upgrade")) {
      if (!upgrade_websocket)
        upgrade_websocket = header_value_has_token(value, "websocket");
    } else if (iequals(name, "Sec-WebSocket-Version")) {
      if (value != "13") return false;
      ++versions;
    } else if (iequals(name, "Sec-WebSocket-Key")) {
      ++keys;
    }
  }
  return connection_upgrade && upgrade_websocket && versions == 1 && keys == 1;
}

Task<ErrorInfo> websocket_server_handshake(
    const std::shared_ptr<Connection> &connection, const Request &request,
    std::string_view subprotocol, std::chrono::milliseconds timeout) {
  const auto key = request.headers.get("Sec-WebSocket-Key");
  auto decoded = base64_decode(key);
  if (!decoded || decoded->size() != 16)
    co_return ErrorInfo{Error::websocket_handshake,
                        "Invalid Sec-WebSocket-Key"};
  Headers headers{{"Upgrade", "websocket"},
                  {"Connection", "Upgrade"},
                  {"Sec-WebSocket-Accept", websocket_accept(key)}};
  if (!subprotocol.empty())
    headers.add("Sec-WebSocket-Protocol", std::string(subprotocol));
  auto response = serialize_head({"HTTP/1.1 101 Switching Protocols"}, headers);
  if (!response) co_return response.error();
  co_return co_await connection->write(std::move(*response), timeout);
}

std::shared_ptr<WebSocket::Channel> make_websocket_channel(
    std::shared_ptr<Connection> connection, ReadBuffer buffered,
    bool client_side, std::string subprotocol,
    std::chrono::milliseconds timeout) {
  return std::make_shared<UvWebSocketChannel>(
      std::move(connection), std::move(buffered), client_side,
      std::move(subprotocol), timeout);
}

Task<Result<std::shared_ptr<WebSocket>>> websocket_client_connect(
    std::shared_ptr<Runtime> runtime, std::string url, Headers headers,
    ClientOptions options) {
  auto parsed = parse_url(url);
  if (!parsed) co_return parsed.error();
  if (parsed->scheme != "ws" && parsed->scheme != "wss")
    co_return ErrorInfo{Error::invalid_url, "WebSocket URL must use ws or wss"};
  auto connected = co_await Connection::connect(runtime, parsed->host,
                                                 parsed->port,
                                                 options.connect_timeout);
  if (!connected) co_return connected.error();
  auto connection = *connected;
  if (auto error = connection->set_no_delay(options.tcp_no_delay)) {
    connection->close();
    co_return error;
  }
#ifdef CHHTTP_HAS_TLS
  if (parsed->secure) {
    ErrorInfo context_error;
    SSL_CTX *context = create_client_tls_context(options.tls, context_error);
    if (!context) {
      connection->close();
      co_return context_error;
    }
    auto tls_error = connection->enable_tls(
        context, false,
        options.tls.server_name.empty() ? parsed->host : options.tls.server_name);
    SSL_CTX_free(context);
    if (!tls_error) tls_error = co_await connection->handshake(options.connect_timeout);
    if (tls_error) {
      connection->close();
      co_return tls_error;
    }
  }
#else
  if (parsed->secure) {
    connection->close();
    co_return ErrorInfo{Error::tls_unavailable, "TLS support is disabled"};
  }
#endif
  const std::string key = random_websocket_key();
  std::vector<std::string> requested_protocols;
  for (const auto &value : headers.get_all("Sec-WebSocket-Protocol")) {
    auto protocols = split_tokens(value, ',');
    requested_protocols.insert(requested_protocols.end(),
                               protocols.begin(), protocols.end());
  }
  if (std::ranges::any_of(requested_protocols,
                          [](const std::string &protocol) {
                            return !valid_header_name(protocol);
                          })) {
    connection->close();
    co_return ErrorInfo{Error::websocket_handshake,
                        "Invalid requested WebSocket subprotocol"};
  }
  Request request;
  request.method = "GET";
  request.target = parsed->target;
  request.headers = std::move(headers);
  request.headers.set("Host", parsed->authority());
  request.headers.set("Upgrade", "websocket");
  request.headers.set("Connection", "Upgrade");
  request.headers.set("Sec-WebSocket-Version", "13");
  request.headers.set("Sec-WebSocket-Key", key);
  auto written = co_await write_request(connection, request, parsed->target,
                                         options.write_timeout);
  if (written) {
    connection->close();
    co_return written;
  }
  ReadBuffer buffered;
  auto response = co_await read_response(
      connection, buffered, "GET",
      {.max_header_size = 64 * 1024,
       .max_body_size = options.max_response_body_size,
       .read_timeout = options.read_timeout});
  if (!response || response->status != 101 ||
      !has_token(response->headers, "Upgrade", "websocket") ||
      !has_token(response->headers, "Connection", "upgrade") ||
      response->headers.get_all("Sec-WebSocket-Accept").size() != 1 ||
      response->headers.get_all("Sec-WebSocket-Protocol").size() > 1 ||
      response->headers.get("Sec-WebSocket-Accept") != websocket_accept(key)) {
    connection->close();
    co_return response
                  ? ErrorInfo{Error::websocket_handshake,
                              "WebSocket upgrade was rejected"}
                  : response.error();
  }
  const auto selected_protocol =
      response->headers.get("Sec-WebSocket-Protocol");
  if (!selected_protocol.empty() &&
      (!valid_header_name(selected_protocol) ||
       std::ranges::find(requested_protocols, selected_protocol) ==
           requested_protocols.end())) {
    connection->close();
    co_return ErrorInfo{Error::websocket_handshake,
                        "Server selected an unrequested WebSocket subprotocol"};
  }
  auto channel = make_websocket_channel(
      connection, std::move(buffered), true,
      selected_protocol, options.read_timeout);
  co_return std::make_shared<WebSocket>(std::move(channel));
}

} // namespace chhttp::detail
