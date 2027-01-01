#include "detail.hpp"
#include "byte_scan.hpp"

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
#include <ranges>

namespace chhttp::detail {

// Keep one already completed frame per thread. A reader can hold the task,
// consume it on another thread or let it outlive this thread. In those
// cases a second read gets an independent frame until this one is free.
struct CompletedMessage {
  using Work = Task<Result<WebSocket::Message>>;

  static Work success(WebSocket::Message &message) {
    static thread_local CompletedMessage slot;
    auto &state = slot.frame.promise().state;
    unsigned idle = 1;
    if (!state.references.compare_exchange_strong(idle, 2, std::memory_order_acq_rel))
      return complete(message);
    Work result{slot.frame};
    state.value.emplace(std::move(message));
    return result;
  }

private:
  static Work complete(WebSocket::Message &message) {
    co_return std::move(message);
  }

  CompletedMessage() {
    WebSocket::Message empty;
    auto task = complete(empty);
    frame = std::exchange(task.frame_, {});
  }

  ~CompletedMessage() {
    // Release only the slot's reference. The consumer may still own the result.
    if (release_task_state(frame.promise().state)) frame.destroy();
  }
  std::coroutine_handle<Work::promise_type> frame;
};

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
  // Each load precedes its store. The output may start at or before
  // the input when stripping a frame header and unmasking in one pass.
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

using TimePoint = std::chrono::steady_clock::time_point;

TimedRead timed_read(const std::shared_ptr<Connection> &connection,
                     const HttpReadOptions &options, std::optional<TimePoint> phase_deadline,
                     const char *phase_message, bool short_lived = true) {
  if (options.cancelled && options.cancelled())
    return {Connection::failed_read({Error::cancelled, "Request cancelled"}), nullptr, nullptr};
  auto timeout = options.limits.read_timeout;
  const char *timeout_message = "Socket read timed out";
  if (options.deadline || phase_deadline) {
    const auto now = std::chrono::steady_clock::now();
    const auto apply_deadline = [&](const std::optional<TimePoint> &deadline,
                                    const char *message) {
      if (!deadline) return true;
      if (*deadline <= now) return false;
      const auto remaining =
          std::chrono::duration_cast<std::chrono::milliseconds>(*deadline - now);
      if (remaining < timeout) {
        timeout = std::max(remaining, 1ms);
        timeout_message = message;
      }
      return true;
    };
    if (!apply_deadline(options.deadline, "Request deadline exceeded"))
      return {Connection::failed_read({Error::timeout, "Request deadline exceeded"}),
              nullptr, nullptr};
    // A phase already expired on entry historically has no socket diagnostic.
    if (!apply_deadline(phase_deadline, phase_message))
      return {Connection::failed_read({Error::timeout, {}}), nullptr, nullptr};
  }
  return {Connection::read_input(connection, timeout, short_lived), &options, timeout_message};
}

bool can_read_immediately(const std::shared_ptr<Connection> &connection,
                          const HttpReadOptions &options,
                          std::optional<TimePoint> phase_deadline) {
  return connection && !options.deadline && !phase_deadline &&
         connection->on_loop_thread() && !connection->secure();
}

class StreamingDecoder {
public:
  StreamingDecoder() = default;
  StreamingDecoder(const StreamingDecoder &) = delete;
  StreamingDecoder &operator=(const StreamingDecoder &) = delete;

  ErrorInfo initialize(std::string_view encoding, std::size_t max_output) {
#ifdef CHHTTP_HAS_COMPRESSION
    max_output_ = max_output;
    gzip_ = iequals(encoding, "gzip");
    if (gzip_ || iequals(encoding, "deflate")) {
      kind_ = Kind::zlib;
      const int window_bits = gzip_ ? MAX_WBITS + 16 : MAX_WBITS;
      if (inflateInit2(&zlib_, window_bits) != Z_OK)
        return ErrorInfo{Error::compression,
                         "Unable to initialize streaming zlib decoder"};
      zlib_initialized_ = true;
    } else if (iequals(encoding, "br")) {
      kind_ = Kind::brotli;
      brotli_ = BrotliDecoderCreateInstance(nullptr, nullptr, nullptr);
      if (!brotli_)
        return ErrorInfo{Error::compression,
                         "Unable to initialize streaming Brotli decoder"};
    } else if (iequals(encoding, "zstd")) {
      kind_ = Kind::zstd;
      zstd_ = ZSTD_createDStream();
      if (!zstd_ || ZSTD_isError(ZSTD_initDStream(zstd_)))
        return ErrorInfo{Error::compression,
                         "Unable to initialize streaming Zstd decoder"};
    } else {
      return ErrorInfo{Error::compression, "Unsupported content encoding"};
    }
    return {};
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

  [[nodiscard]] bool finished() const noexcept {
#ifdef CHHTTP_HAS_COMPRESSION
    return finished_;
#else
    return false;
#endif
  }

  static constexpr std::size_t block_size = 32 * 1024;

  // A decoded size is a hint only. It may describe one of several
  // frames, a final gzip member or a stream that will fail validation.
  std::size_t output_hint(std::string_view input) const {
#ifdef CHHTTP_HAS_COMPRESSION
    if (zstd_) {
      const auto size = ZSTD_getFrameContentSize(input.data(), input.size());
      if (size == ZSTD_CONTENTSIZE_ERROR || size == ZSTD_CONTENTSIZE_UNKNOWN ||
          size > max_output_)
        return 0;
      return static_cast<std::size_t>(size);
    }
    if (gzip_ && input.size() >= 18 && input.starts_with("\x1f\x8b")) {
      const auto size = gzip_size(input);
      return size <= max_output_ ? size : 0;
    }
#else
    (void)input;
#endif
    return 0;
  }

  template <class Consumer>
  ErrorInfo feed_sync(std::string_view input, bool finish, const Consumer &consume) {
#ifdef CHHTTP_HAS_COMPRESSION
    std::array<char, block_size> buffer;
    bool more;
    do {
      std::string_view output;
      if (auto error = next(input, buffer, output, more)) return error;
      if (!output.empty()) {
        if (auto error = consume(output)) return error;
      }
    } while (more);
    return finish_error(finish);
#else
    (void)input;
    (void)finish;
    (void)consume;
    return {Error::compression, "Compression support is disabled"};
#endif
  }

#ifdef CHHTTP_HAS_COMPRESSION
  static std::size_t gzip_size(std::string_view input) {
    const auto *tail = reinterpret_cast<const unsigned char *>(input.data() + input.size() - 4);
    return std::size_t{tail[0]} | (std::size_t{tail[1]} << 8) |
           (std::size_t{tail[2]} << 16) | (std::size_t{tail[3]} << 24);
  }

  // Probe short inputs in bounded storage. For a long encoded zlib
  // stream leave the full window available on the first decode.
  static constexpr std::size_t probe_size = 4096;
  bool try_small_block(std::string_view input, bool incremental) const {
    if (input.size() > probe_size || max_output_ - total_output_ < probe_size) return false;
    // Zstd can decode a complete frame directly into a sufficiently
    // large destination. Do not split that operation for a larger frame.
    if (zstd_) {
      if (zstd_needed_) return input.size() < zstd_needed_;
      const auto size = ZSTD_getFrameContentSize(input.data(), input.size());
      // A short continuation need not start with a frame header. It
      // may produce no output at all. next() validates it in context.
      if (size == ZSTD_CONTENTSIZE_ERROR || size <= probe_size) return true;
      return incremental &&
             ZSTD_isError(ZSTD_findFrameCompressedSize(input.data(), input.size()));
    }
    if (!zlib_initialized_) return true;
    if (input.size() > 512) return false;
    // A gzip member can expand far beyond the probe even from very
    // little input. Its little-endian ISIZE is only a hint, since the
    // member may be split, concatenated or larger than 4 GiB.
    if (gzip_ && input.size() >= 18 && input.starts_with("\x1f\x8b"))
      return gzip_size(input) <= probe_size;
    return true;
  }

  ErrorInfo finish_error(bool finish) const {
    if (finish && !finished_)
      return {Error::compression, "Truncated compressed stream"};
    return {};
  }

  ErrorInfo next(std::string_view &input, std::span<char> buffer,
                 std::string_view &output, bool &more) {
    if (finished_) {
      if (input.empty()) {
        more = false;
        return {};
      }
      if (kind_ == Kind::zlib && gzip_) {
        if (inflateReset(&zlib_) != Z_OK)
          return {Error::compression, "Unable to reset gzip member"};
      } else if (kind_ != Kind::zstd) {
        return {Error::compression, "Compressed stream contains trailing data"};
      }
      // Concatenated gzip members and Zstd frames each need to finish, even
      // when the next member arrives in a different socket read.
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
      // A complete member that fits in this block needs no sliding
      // window. An incomplete one can continue after Z_BUF_ERROR.
      const int status = inflate(&zlib_, Z_FINISH);
      input.remove_prefix(count - zlib_.avail_in);
      produced = buffer.size() - zlib_.avail_out;
      finished_ = status == Z_STREAM_END;
      if (status != Z_OK && status != Z_BUF_ERROR && status != Z_STREAM_END)
        return {Error::compression, zlib_.msg ? zlib_.msg : "Invalid zlib stream"};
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
        return {Error::compression, "Invalid Brotli stream"};
      finished_ = status == BROTLI_DECODER_RESULT_SUCCESS;
      needs_output = status == BROTLI_DECODER_RESULT_NEEDS_MORE_OUTPUT;
    } else if (kind_ == Kind::zstd) {
      ZSTD_inBuffer source{input.data(), input.size(), 0};
      ZSTD_outBuffer target{buffer.data(), buffer.size(), 0};
      const auto remaining = ZSTD_decompressStream(zstd_, &target, &source);
      if (ZSTD_isError(remaining))
        return {Error::compression, ZSTD_getErrorName(remaining)};
      input.remove_prefix(source.pos);
      produced = target.pos;
      finished_ = remaining == 0;
      // A fragment may end partway through a compressed block. Use
      // Zstd's estimate to avoid a small probe just as it can expand.
      zstd_needed_ = before && !produced && remaining <= probe_size
                         ? static_cast<std::uint16_t>(remaining) : 0;
      needs_output = target.pos == target.size;
    }
    if (produced > max_output_ || total_output_ > max_output_ - produced)
      return {Error::body_too_large, "Decompressed body exceeds limit"};
    total_output_ += produced;
    more = !input.empty() || (!finished_ && needs_output);
    if (!finished_ && more && input.size() == before && produced == 0)
      return {Error::compression, "Compressed decoder made no progress"};
    output = {buffer.data(), produced};
    return {};
  }
private:
  enum class Kind { none, zlib, brotli, zstd };

  std::size_t max_output_{0};
  std::size_t total_output_{0};
  Kind kind_{Kind::none};
  bool finished_{false};
  bool gzip_{false};
  std::uint16_t zstd_needed_{};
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
  // outer bytes before using the first matching position.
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
      if constexpr (std::endian::native == std::endian::little) {
        const auto mask = match_mask(valid);
        if (mask) return start + std::countr_zero(mask) / 4;
      } else if (vmaxvq_u8(valid)) {
        break;
      }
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
    std::string_view buffer, std::size_t end, std::size_t limit) {
  if (end + 4 > limit)
    return ErrorInfo{Error::protocol, "HTTP headers exceed configured limit"};
  return buffer.substr(0, end + 2);
}

std::size_t field_name_end(std::string_view bytes) noexcept {
  std::size_t offset = 0;
#if defined(__aarch64__) && defined(__ARM_NEON)
  if constexpr (std::endian::native == std::endian::little) {
    // A column for each low nibble stores the permitted ASCII high
    // nibbles as bits. Upper bytes have no corresponding bit.
    static constexpr auto columns = [] {
      std::array<std::uint8_t, 16> masks{};
      for (unsigned i = 0; i < 128; ++i)
        if (token_characters[i]) masks[i & 15] |= 1u << (i >> 4);
      return masks;
    }();
    const uint8x16_t bit = {1, 2, 4, 8, 16, 32, 64, 128};
    while (bytes.size() - offset >= 16) {
      const auto block = vld1q_u8(
          reinterpret_cast<const std::uint8_t *>(bytes.data() + offset));
      const auto high = vqtbl1q_u8(bit, vshrq_n_u8(block, 4));
      const auto column = vqtbl1q_u8(vld1q_u8(columns.data()),
                                     vandq_u8(block, vdupq_n_u8(15)));
      const auto ends = vmvnq_u8(vtstq_u8(column, high));
      const auto colons = vceqq_u8(block, vdupq_n_u8(':'));
      const auto mask = match_mask(colons);
      if (mask) {
        // Ignore invalid characters at or beyond the first colon.
        const auto before = (mask & (0u - mask)) - 1;
        if (match_mask(ends) & before) return 0;
        return offset + std::countr_zero(mask) / 4;
      }
      if (vmaxvq_u8(ends)) return 0;
      offset += 16;
    }
  }
#endif
  while (offset < bytes.size() &&
         token_characters[static_cast<unsigned char>(bytes[offset])])
    ++offset;
  return offset;
}

// A valid field ends at its first control byte other than a tab.
std::size_t value_end(std::string_view bytes) noexcept {
  std::size_t offset = 0;
#if defined(__aarch64__) && defined(__ARM_NEON)
  if constexpr (std::endian::native == std::endian::little) {
    while (bytes.size() - offset >= 16) {
      const auto mask = match_mask(invalid_value_bytes(bytes.data() + offset));
      if (mask) return offset + std::countr_zero(mask) / 4;
      offset += 16;
      if (offset == 64) {
        // Long lines can skip groups of four vectors with one reduction.
        while (bytes.size() - offset >= 64) {
          const auto *p = bytes.data() + offset;
          const auto a = vorrq_u8(invalid_value_bytes(p), invalid_value_bytes(p + 16));
          const auto b = vorrq_u8(invalid_value_bytes(p + 32), invalid_value_bytes(p + 48));
          if (vmaxvq_u8(vorrq_u8(a, b))) break;
          offset += 64;
        }
      }
    }
  }
#else
  // A byte with its top bit cleared can be tested against 0x20 and
  // 0x7f by addition without a carry reaching its neighbour. Mask out
  // bytes whose original high bit is set, since obs-text is allowed.
  constexpr std::uint64_t one = 0x0101010101010101ull;
  constexpr std::uint64_t high = one * 0x80;
  while (bytes.size() - offset >= 8) {
    std::uint64_t word;
    std::memcpy(&word, bytes.data() + offset, sizeof(word));
    const auto low = word & ~high;
    auto invalid = (~(low + 0x60 * one) | (low + one)) & ~word & high;
    if (invalid) {
      const auto tabs = low ^ (one * '\t');
      invalid &= tabs + 0x7f * one;
      if (invalid) {
        if constexpr (std::endian::native == std::endian::little)
          return offset + std::countr_zero(invalid) / 8;
        if constexpr (std::endian::native == std::endian::big)
          return offset + std::countl_zero(invalid) / 8;
        break;
      }
    }
    offset += 8;
  }
#endif
  while (offset < bytes.size()) {
    const auto ch = static_cast<unsigned char>(bytes[offset]);
    if ((ch < 0x20 && ch != '\t') || ch == 0x7f) break;
    ++offset;
  }
  return offset;
}

// Each value must be a complete decimal token, and repeated values
// must agree across both field lines and comma-separated lists.
ErrorInfo parse_lengths(std::string_view value, std::optional<std::uint64_t> &length) {
  const auto *cursor = value.data();
  const auto *last = cursor + value.size();
  for (;;) {
    while (cursor != last && (*cursor == ' ' || *cursor == '\t')) ++cursor;
    if (cursor == last || *cursor == ',')
      return {Error::protocol, "Empty value in Content-Length"};
    std::uint64_t number;
    const auto [end, error] = std::from_chars(cursor, last, number);
    cursor = end;
    while (cursor != last && (*cursor == ' ' || *cursor == '\t')) ++cursor;
    if (error != std::errc{} || (cursor != last && *cursor != ','))
      return {Error::protocol, "Invalid Content-Length"};
    if (length && *length != number)
      return {Error::protocol, "Conflicting Content-Length headers"};
    length = number;
    if (cursor == last) return {};
    ++cursor;
  }
}

ErrorInfo parse_head(std::string_view input, ParsedHead &result, std::string_view &line,
                     Headers *spare = nullptr) {
  const auto first_end = value_end(input);
  if (!first_end || input.size() - first_end < 2 || input[first_end] != '\r' ||
      input[first_end + 1] != '\n') {
    const auto end = input.find("\r\n", first_end);
    if (!end || end == std::string_view::npos)
      return ErrorInfo{Error::protocol, "Malformed HTTP start line"};
    return ErrorInfo{Error::protocol, "Invalid character in HTTP start line"};
  }
  line = input.substr(0, first_end);
  std::size_t transfer_codings = 0;
  bool final_chunked = false;
  std::size_t cursor = first_end + 2;
  while (cursor < input.size()) {
    const auto field = input.substr(cursor);
    const auto colon = field_name_end(field);
    if (!colon || colon == field.size() || field[colon] != ':') {
      const auto end = field.find("\r\n");
      if (end == std::string_view::npos)
        return ErrorInfo{Error::protocol, "Malformed HTTP header termination"};
      if (!end) break;
      if (field.front() == ' ' || field.front() == '\t')
        return ErrorInfo{Error::protocol, "Obsolete folded HTTP header rejected"};
      if (field.substr(0, end).find(':') == std::string_view::npos)
        return ErrorInfo{Error::protocol, "HTTP header has no colon"};
      return ErrorInfo{Error::protocol, "Invalid HTTP header field"};
    }
    const auto name = field.substr(0, colon);
    const auto rest = field.substr(colon + 1);
    const auto end = value_end(rest);
    if (rest.size() - end < 2 || rest[end] != '\r' || rest[end + 1] != '\n') {
      if (rest.find("\r\n", end) == std::string_view::npos)
        return ErrorInfo{Error::protocol, "Malformed HTTP header termination"};
      return ErrorInfo{Error::protocol, "Invalid HTTP header field"};
    }
    cursor += colon + 1 + end + 2;
    auto value = rest.substr(0, end);
    while (!value.empty() && (value.front() == ' ' || value.front() == '\t'))
      value.remove_prefix(1);
    while (!value.empty() && (value.back() == ' ' || value.back() == '\t'))
      value.remove_suffix(1);
    // Extract protocol controls while their bytes are already being visited.
    // Length dispatch avoids comparing every extension field with every known
    // name; all fields are still validated and retained in wire order below.
    switch (name.size()) {
    case 4:
      if (name == "Host" || iequals(name, "Host")) {
        result.duplicate_host = result.has_host;
        result.has_host = true;
        result.invalid_host |=
            value.empty() || value.find(',') != std::string_view::npos;
      }
      break;
    case 6:
      if (name == "Expect" || iequals(name, "Expect")) {
        result.has_expect = true;
        result.expect_continue |= header_value_has_token(value, "100-continue");
      }
      break;
    case 10:
      if (name == "Connection" || iequals(name, "Connection")) {
        if (value == "keep-alive") result.connection_keep_alive = true;
        else if (value == "close") result.connection_close = true;
        else {
          result.connection_close |= header_value_has_token(value, "close");
          result.connection_keep_alive |= header_value_has_token(value, "keep-alive");
        }
      }
      break;
    case 14: {
      if (name != "Content-Length" && !iequals(name, "Content-Length")) break;
      if (auto error = parse_lengths(value, result.content_length)) return error;
      break;
    }
    case 17: {
      if (name != "Transfer-Encoding" && !iequals(name, "Transfer-Encoding")) break;
      if (value == "chunked") {
        ++transfer_codings;
        final_chunked = true;
        break;
      }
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
    if (result.headers.empty()) {
      // Reserve only after accepting the first field. Even "x:\r\n" needs
      // four bytes, so a run of bare LFs cannot inflate the reservation.
      const auto tail = input.substr(cursor);
      const auto count = 1 + (std::min)(count_byte<'\n'>(tail), tail.size() / 4);
      ServerAccess::reserve(result.headers, count, spare);
    }
    ServerAccess::append(result.headers, name, value);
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
  return {};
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

// Return an offset, since reading the rest of a split line may move the
// buffer. The caller borrows the final line only until it is consumed.
Task<Result<std::size_t>> read_line_end(
    const std::shared_ptr<Connection> &connection, ReadBuffer &buffer,
    std::size_t max_length, const HttpReadOptions &options,
    const std::optional<TimePoint> &phase_deadline,
    const char *phase) {
  std::size_t search_from = 0;
  for (;;) {
    const auto end = buffer.find("\r\n", search_from);
    if (end != std::string::npos) {
      if (end > max_length)
        co_return ErrorInfo{Error::protocol, "HTTP line exceeds configured limit"};
      co_return end;
    }
    if (buffer.find('\n', search_from) != std::string::npos)
      co_return ErrorInfo{Error::protocol, "Bare LF in HTTP message"};
    if (buffer.size() > max_length &&
        (buffer.size() - max_length != 1 || buffer[buffer.size() - 1] != '\r'))
      co_return ErrorInfo{Error::protocol, "HTTP line exceeds configured limit"};
    search_from = buffer.empty() ? 0 : buffer.size() - 1;
    auto pending = co_await timed_read(connection, options, phase_deadline, phase);
    auto chunk = co_await pending;
    if (!chunk) co_return chunk.error();
    if (chunk->eof)
      co_return ErrorInfo{Error::protocol, "Unexpected end of HTTP line"};
    buffer.append_view(chunk->view());
  }
}

void reserve_body(std::string &body, std::size_t count, std::size_t target) {
  // Wait until the first bytes no longer fit inline, then work
  // backwards from the known length to bound the first reservation.
  // Keep the same relative allowance for string rounding at each
  // doubling to avoid copying the whole body for a few final bytes.
  constexpr std::size_t limit = 64 * 1024;
  constexpr std::size_t tolerance = 1024;
  if (body.capacity() <= std::string{}.capacity()) {
    while (target > limit + limit / tolerance)
      target = target / 2 + target % 2;
    body.reserve(std::max(body.size() + count, std::min(target, limit)));
  } else {
    const auto half = target / 2 + target % 2;
    if (half - half / tolerance <= body.capacity()) body.reserve(target);
  }
}

// Synchronous delivery keeps a borrowed payload valid for the duration of the
// callback and updates the idle deadline only when another read can follow.
// CheckedChunk is used only for a complete, non-empty chunk whose size
// has already been checked against the remaining body budget.
template <bool CheckedChunk = false>
ErrorInfo deliver_body_now(std::string_view data, std::optional<std::uint64_t> total,
                           const HttpReadOptions &options, std::string &body,
                           std::uint64_t &received,
                           std::optional<TimePoint> *idle_deadline) {
  if (!CheckedChunk && data.empty())
    return ErrorInfo{};
  if (options.cancelled && options.cancelled())
    return ErrorInfo{Error::cancelled, "Request cancelled"};
  if (options.deadline &&
      std::chrono::steady_clock::now() >= *options.deadline)
    return ErrorInfo{Error::timeout, "Request deadline exceeded"};
  if (!CheckedChunk &&
      (data.size() > options.limits.max_body_size ||
       received > options.limits.max_body_size - data.size()))
    return ErrorInfo{Error::body_too_large,
                     "HTTP body exceeds configured limit"};
  received += data.size();
  try {
    if (auto *consume = std::get_if<BodyConsumer>(&options.on_data)) {
      if (!(*consume)(data))
        return ErrorInfo{Error::cancelled,
                         "HTTP body callback cancelled the transfer"};
    } else if (auto *upload = std::get_if<SyncUpload>(&options.on_data)) {
      if (!upload->consume(data))
        return {Error::cancelled, "HTTP async body callback cancelled the transfer"};
    } else {
      if (total && data.size() > body.capacity() - body.size())
        reserve_body(body, data.size(), static_cast<std::size_t>(*total));
      body.append(data);
    }
    if (!options.report(received, total))
      return ErrorInfo{Error::cancelled,
                       "HTTP progress callback cancelled the transfer"};
    if (options.deadline &&
        std::chrono::steady_clock::now() >= *options.deadline)
      return ErrorInfo{Error::timeout, "Request deadline exceeded"};
    // Consumer backpressure is application work, not network idleness. Start
    // the next idle interval only after the consumer is ready again.
    if (idle_deadline && options.limits.idle_timeout)
      *idle_deadline = std::chrono::steady_clock::now() + *options.limits.idle_timeout;
  } catch (const std::exception &exception) {
    return ErrorInfo{Error::internal, "HTTP body callback failed: " +
                                          std::string(exception.what())};
  } catch (...) {
    return ErrorInfo{Error::internal, "HTTP body callback failed"};
  }
  return ErrorInfo{};
}

bool body_is_buffered(const ReadBuffer &buffer, const auto &head, bool body_until_eof) {
  return !head.chunked && !body_until_eof &&
         head.content_length.value_or(0) <= buffer.size();
}

// One hexadecimal digit per size and a common line width let the copy
// reuse the wire bytes as an index, even when lengths or extensions vary.
// Check the complete run before allocating or advancing the input.
bool copy_short_chunks(ReadBuffer &buffer, std::string &body, std::size_t width,
                       std::size_t limit) {
  // The line is either a digit and CRLF, or also contains ';' and
  // at least one extension byte.
  if (width != 3 && width < 5) return false;
  auto input = buffer.view();
  std::size_t total = 0;
  while (!input.starts_with("0\r\n")) {
    if (input.size() < width + 3 || input[width - 2] != '\r' || input[width - 1] != '\n')
      return false;
    const std::size_t count = hex_values[static_cast<unsigned char>(input.front())];
    if (!count || count >= 16 || count > limit - total || input.size() < width + count + 2 ||
        input[width + count] != '\r' || input[width + count + 1] != '\n')
      return false;
    if (width != 3 && (input[1] != ';' || !valid_header_value(input.substr(2, width - 4))))
      return false;
    total += count;
    input.remove_prefix(width + count + 2);
  }
  body.resize(total);
  const auto *source = buffer.data();
  auto *destination = body.data();
  for (std::size_t offset = 0; offset < total;) {
    const std::size_t count = hex_values[static_cast<unsigned char>(*source)];
    // Each payload is shorter than 16 bytes. Where 16 bytes remain
    // on both sides the next stores overwrite any copied framing bytes.
    if (total - offset >= 16)
      std::memcpy(destination + offset, source + width, 16);
    else
      std::memcpy(destination + offset, source + width, count);
    source += width + count + 2;
    offset += count;
  }
  buffer.consume(buffer.size() - input.size());
  return true;
}

// Size and extension syntax have been checked for the first chunk. If
// the entire buffered body uses that same line, validate each delimiter
// and the cumulative limit before allocating the exact payload length.
// Leave trailers and any pipelined bytes to the ordinary reader.
bool copy_buffered_chunks(ReadBuffer &buffer, std::string &body,
                          std::string_view line, std::size_t count,
                          std::size_t limit) {
  const auto stride = line.size() + count + 2;
  auto input = buffer.view().substr(stride);
  if (!input.starts_with(line)) {
    // A second nonempty chunk, its delimiter and the last size line
    // must all be present before attempting the variable-size copy.
    if (input.size() < line.size() + 6) return false;
    return copy_short_chunks(buffer, body, line.size(), limit);
  }
  // Each interior delimiter and following size line can now be checked
  // together against the first verified pair.
  const auto separator = buffer.view().substr(stride - 2, 2 + line.size());
  const auto matches = [&](std::string_view rest) {
    const auto length = separator.size();
    if (rest.size() < length) return false;
    // The two CRLFs and at least one size digit guarantee five bytes.
    // Compare short separators in two possibly overlapping fixed-width
    // pieces. Neither comparison reads past the end of the line.
    const auto equal_ends = [&](std::size_t width) {
      return std::memcmp(rest.data(), separator.data(), width) == 0 &&
             std::memcmp(rest.data() + (length - width),
                         separator.data() + (length - width), width) == 0;
    };
    if (length <= 8) return equal_ends(4);
    if (length <= 16) return equal_ends(8);
    if (length <= 32) return equal_ends(16);
    return rest.starts_with(separator);
  };
  std::size_t total = count;
  input.remove_prefix(line.size());
  for (;;) {
    if (input.size() < count + 2 || count > limit - total) return false;
    total += count;
    input.remove_prefix(count);
    if (!matches(input)) break;
    input.remove_prefix(separator.size());
  }
  if (!input.starts_with("\r\n0\r\n")) return false;
  input.remove_prefix(2);
  body.resize(total);
  const auto *source = buffer.data();
  auto *destination = body.data();
  // The complete run has been validated. For small chunks a fixed-size
  // copy can overlap the following output, which the next copy replaces.
  // Both ranges have at least the remaining payload bytes available.
  auto remaining = total;
  constexpr std::size_t width = 16;
  if (count <= width) {
    while (remaining >= width) {
      std::memcpy(destination, source + line.size(), width);
      destination += count;
      source += stride;
      remaining -= count;
    }
  }
  while (remaining) {
    std::memcpy(destination, source + line.size(), count);
    destination += count;
    source += stride;
    remaining -= count;
  }
  buffer.consume(buffer.size() - input.size());
  return true;
}

Task<ErrorInfo> http_error(ErrorInfo error) { co_return error; }

struct AwaitedDelivery {
  const std::shared_ptr<Connection> &connection;
  const HttpReadOptions &options;
  std::optional<TimePoint> *idle_deadline{};
  std::uint64_t received{};

  ErrorInfo finish(bool accepted, std::optional<std::uint64_t> total) const {
    if (!accepted)
      return {Error::cancelled, "HTTP async body callback cancelled the transfer"};
    if (!options.report(received, total))
      return {Error::cancelled, "HTTP progress callback cancelled the transfer"};
    if (options.deadline && std::chrono::steady_clock::now() >= *options.deadline)
      return {Error::timeout, "Request deadline exceeded"};
    if (idle_deadline && options.limits.idle_timeout)
      *idle_deadline = std::chrono::steady_clock::now() + *options.limits.idle_timeout;
    return {};
  }

  static ErrorInfo failure(const char *message = nullptr) {
    std::string reason = "HTTP body callback failed";
    if (message) reason.append(": ").append(message);
    return {Error::internal, std::move(reason)};
  }

  // Wait for the consumer here, but collect its result (including
  // exceptions) on the socket loop before touching the input again.
  struct Completion {
    Task<bool>::Awaiter &pending;
    bool await_ready() const noexcept { return pending.await_ready(); }
    bool await_suspend(std::coroutine_handle<> h) const noexcept {
      return pending.await_suspend(h);
    }
    void await_resume() const noexcept {}
  };

  // A buffered delivery may be initiated on the stack. Keep its byte
  // count in the continuation if the consumer suspends.
  template <class State>
  static Task<ErrorInfo> resume(State delivery, Task<bool>::Awaiter pending,
                                std::optional<std::uint64_t> total) {
    try {
      co_await Completion{pending};
      const auto &socket = delivery.connection;
      if (socket && !socket->on_loop_thread()) co_await resume_on(socket->runtime());
      co_return delivery.finish(pending.await_resume(), total);
    } catch (const std::exception &exception) {
      co_return failure(exception.what());
    } catch (...) {
      co_return failure();
    }
  }

  template <bool Buffered>
  ErrorAwaiter deliver(std::string_view data, std::optional<std::uint64_t> total) {
    if (data.empty()) return {};
    if (options.cancelled && options.cancelled())
      return http_error({Error::cancelled, "Request cancelled"});
    if (options.deadline && std::chrono::steady_clock::now() >= *options.deadline)
      return http_error({Error::timeout, "Request deadline exceeded"});
    if (data.size() > options.limits.max_body_size ||
        received > options.limits.max_body_size - data.size())
      return http_error({Error::body_too_large, "HTTP body exceeds configured limit"});
    received += data.size();
    try {
      // Ready callbacks can deliver progress immediately. Allocate a
      // continuation only for suspension or a switch back to the loop.
      auto pending = std::get<AsyncBodyConsumer>(options.on_data)(data).operator co_await();
      if (!pending.await_ready() || (connection && !connection->on_loop_thread())) {
        // The incremental reader owns this state across every suspension.
        using State = std::conditional_t<Buffered, AwaitedDelivery, const AwaitedDelivery &>;
        return resume<State>(*this, std::move(pending), total);
      }
      if (auto error = finish(pending.await_resume(), total))
        return http_error(std::move(error));
      return {};
    } catch (const std::exception &exception) {
      return http_error(failure(exception.what()));
    } catch (...) {
      return http_error(failure());
    }
  }
};

// Retain the input until the callback and its progress notification
// have both succeeded, including when the callback switches threads.
Task<Result<std::string>> finish_buffered_awaited(
    ErrorAwaiter pending, ReadBuffer &buffer, std::size_t count, HeadInput *first = nullptr) {
  if (auto error = co_await std::move(pending)) {
    if (first) first->keep_tail(buffer);
    co_return error;
  }
  if (first) first->consume(buffer, count);
  else buffer.consume(count);
  co_return std::string{};
}

// Chunk parsing suspends at size lines, payloads, delimiters and trailers.
// Keep those temporaries out of the common fixed-length read frame.
template <bool Chunked>
Task<Result<std::string>> read_incremental_body(
    const std::shared_ptr<Connection> &connection, ReadBuffer &buffer,
    const std::optional<std::uint64_t> &length, Headers &headers,
    const HttpReadOptions &options, bool body_until_eof, std::string *storage,
    HeadInput *first = nullptr) {
  std::string body;
  if (storage) body.swap(*storage);
  // The clock is only read when a first-byte deadline applies; the common path
  // therefore performs no time query at all.
  std::optional<TimePoint> first_body_deadline =
      options.limits.first_body_byte_timeout
          ? std::optional<TimePoint>{std::chrono::steady_clock::now() +
                                     *options.limits.first_body_byte_timeout}
          : std::nullopt;
  std::optional<TimePoint> idle_deadline;
  AwaitedDelivery delivery{connection, options, &idle_deadline};
  auto &received = delivery.received;
  const auto body_deadline = [&]() -> const std::optional<TimePoint> & {
    return received == 0 ? first_body_deadline : idle_deadline;
  };
  // Control lines are consumed immediately. Only payload bytes delivered to
  // an awaited consumer can outlive the read callback.
  const auto timeout_message = [&] {
    return received == 0 ? "First response body byte timed out" : "Response body idle timed out";
  };
  const auto read_more = [&](bool short_lived) {
    return timed_read(connection, options, body_deadline(), timeout_message(), short_lived);
  };
  const auto deliver_now = [&](std::string_view data,
                               std::optional<std::uint64_t> total) {
    return deliver_body_now(data, total, options, body, received, &idle_deadline);
  };
  const bool awaited_delivery = options.awaited();
  const bool until_close = !Chunked && !length;
  if (until_close && !body_until_eof) co_return body;
  if (!Chunked && length && *length > options.limits.max_body_size) {
    if (first) first->keep_tail(buffer);
    co_return ErrorInfo{Error::body_too_large, "HTTP body exceeds configured limit"};
  }

  const bool append_only = !options.streaming() &&
                           !options.delivery && !options.progress && !options.cancelled &&
                           !options.deadline && !options.limits.idle_timeout;
  const auto deliver_chunk = [&](std::string_view data) {
    return deliver_body_now<true>(data, std::nullopt, options, body, received,
                                  &idle_deadline);
  };
  // A single read often contains several chunks with the same size line.
  // Each payload still reaches the callbacks before its delimiter is
  // consumed. A borrowed line stays valid while a nonempty suffix remains.
  const auto deliver_run = [&](std::string_view line, std::size_t count) -> ErrorInfo {
    const auto prefix = line.size();
    const auto same_line = [&](std::string_view rest) {
      if (prefix == 3) return rest[0] == line[0] && rest[1] == '\r' && rest[2] == '\n';
      if (prefix == 4) return std::memcmp(rest.data(), line.data(), 4) == 0;
      return rest.starts_with(line);
    };
    buffer.consume(prefix);
    for (;;) {
      if (auto error = deliver_chunk(buffer.view().substr(0, count)))
        return error;
      if (buffer[count] != '\r' || buffer[count + 1] != '\n') {
        buffer.consume(count);
        return {Error::protocol, "Chunk payload lacks CRLF"};
      }
      const auto rest = buffer.view().substr(count + 2);
      if (rest.size() < prefix + count + 2 ||
          count > options.limits.max_body_size - received || !same_line(rest)) {
        buffer.consume(count + 2);
        return {};
      }
      buffer.consume(count + 2 + prefix);
    }
  };
  // After a mismatch, parse the remaining size lines normally until the
  // next read. This avoids probing every pair of variable-sized chunks.
  bool check_run = !awaited_delivery;
  constexpr auto truncated =
      Chunked ? "Unexpected end of HTTP chunk" : "Truncated HTTP body";
  for (;;) {
    std::uint64_t remaining;
    if constexpr (Chunked) {
      // A new read often supplies both the size line and its payload.
      // Run the incremental line reader only if the line is still split.
      if (buffer.empty()) {
        check_run = !awaited_delivery;
        if (can_read_immediately(connection, options, body_deadline())) {
          auto read = co_await connection->read_into(
              buffer, options.limits.read_timeout, &options.cancelled);
          if (!read) co_return read.error();
          if (!*read) co_return ErrorInfo{Error::protocol, "Unexpected end of HTTP line"};
        } else {
          auto pending = co_await read_more(/*short_lived=*/true);
          auto chunk = co_await pending;
          if (!chunk) co_return chunk.error();
          if (chunk->eof) co_return ErrorInfo{Error::protocol, "Unexpected end of HTTP line"};
          buffer.append_view(chunk->view());
        }
      }
      // Stop at the first non-hex byte. Share the URL decoder's digit table,
      // and leave overlong numeric prefixes to from_chars for its error position.
      constexpr std::size_t max_size_line = 16 * 1024;
      auto bytes = buffer.view();
      std::uint64_t size = 0;
      const auto parse_digits = [&](std::string_view text) {
        const auto *begin = text.data();
        const auto *end = begin + std::min(text.size(), max_size_line);
        if (begin == end || hex_values[static_cast<unsigned char>(*begin)] >= 16)
          return std::from_chars_result{begin, std::errc::invalid_argument};
        std::uint64_t parsed = hex_values[static_cast<unsigned char>(*begin)];
        auto *cursor = begin + 1;
        while (cursor != end) {
          const auto digit = hex_values[static_cast<unsigned char>(*cursor)];
          if (digit >= 16) break;
          if (parsed > (std::numeric_limits<std::uint64_t>::max() >> 4))
            return std::from_chars(begin, end, size, 16);
          parsed = (parsed << 4) | digit;
          ++cursor;
        }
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
        if (line_end == std::string_view::npos) {
          auto end = co_await read_line_end(
              connection, buffer, max_size_line, options, body_deadline(), timeout_message());
          if (!end) co_return end.error();
          line_end = *end;
          bytes = buffer.view().substr(0, line_end);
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
      if (check_run && size &&
          size <= options.limits.max_body_size - received && buffer.size() >= line_end + 4 &&
          size <= buffer.size() - line_end - 4) {
        // Leave a malformed first delimiter to the ordinary delivery path.
        const auto count = static_cast<std::size_t>(size);
        const auto prefix = line_end + 2;
        const auto wire = buffer.view();
        if (wire[prefix + count] == '\r' && wire[prefix + count + 1] == '\n') {
          if (!append_only) {
            check_run = false;
            if (auto error = deliver_run(wire.substr(0, prefix), count))
              co_return error;
            continue;
          }
          try {
            if (!received && copy_buffered_chunks(buffer, body, wire.substr(0, prefix),
                                                   count, options.limits.max_body_size)) {
              received = body.size();
              continue;
            }
            body.append(wire.data() + prefix, count);
          } catch (const std::exception &error) {
            co_return ErrorInfo{Error::internal,
                                "HTTP body callback failed: " + std::string(error.what())};
          } catch (...) {
            co_return ErrorInfo{Error::internal, "HTTP body callback failed"};
          }
          received += count;
          buffer.consume(prefix + count + 2);
          continue;
        }
      }
      buffer.consume(line_end + 2);
      if (size == 0) {
        std::size_t trailer_bytes = 0;
        for (;;) {
          auto end = buffer.find("\r\n");
          if (end == std::string_view::npos) {
            auto line = co_await read_line_end(connection, buffer, options.limits.max_header_size,
                                               options, body_deadline(), "Response trailer timed out");
            if (!line) co_return line.error();
            end = *line;
          } else if (end > options.limits.max_header_size) {
            co_return ErrorInfo{Error::protocol, "HTTP line exceeds configured limit"};
          }
          auto trailer = buffer.view().substr(0, end);
          if (trailer.size() > options.limits.max_header_size ||
              trailer_bytes > options.limits.max_header_size - trailer.size() ||
              options.limits.max_header_size - trailer_bytes - trailer.size() < 2)
            co_return ErrorInfo{Error::protocol,
                                "HTTP trailers exceed configured limit"};
          trailer_bytes += trailer.size() + 2;
          if (trailer.empty()) {
            buffer.consume(2);
            break;
          }
          const auto colon = trailer.find(':');
          if (colon == std::string::npos)
            co_return ErrorInfo{Error::protocol, "Malformed HTTP trailer"};
          auto name = trailer.substr(0, colon);
          auto value = trim(trailer.substr(colon + 1));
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
          headers.add(std::string(name), std::move(value));
          buffer.consume(end + 2);
        }
        break;
      }
      if (size > options.limits.max_body_size ||
          received > options.limits.max_body_size - size)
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
        if (auto error = deliver_chunk(payload)) co_return error;
        if (buffer[count] != '\r' || buffer[count + 1] != '\n') {
          buffer.consume(count);
          co_return ErrorInfo{Error::protocol, "Chunk payload lacks CRLF"};
        }
        buffer.consume(count + 2);
        continue;
      }
      remaining = size;
    } else {
      // Close-delimited bodies are bounded by the delivery limit and EOF.
      remaining = length.value_or(std::numeric_limits<std::uint64_t>::max());
      // Release a head-only read before waiting for the first body byte.
      if (first && first->direct() && first->tail(buffer).empty()) first->release();
    }

    // The transport and callback lifetimes are the same for both framings.
    const auto total = Chunked ? std::nullopt : length;
    while (remaining > 0) {
      // Keep only the payload storage across an awaited callback. The read
      // state and error can be discarded before invoking the consumer.
      Connection::ReadChunk block;
      // A fixed-length body can begin in the same read as its head.
      const bool prefix = !Chunked && first && first->direct();
      if (!prefix && buffer.empty()) {
        auto pending = co_await read_more(!awaited_delivery);
        auto chunk = co_await pending;
        if (!chunk) co_return chunk.error();
        if (chunk->eof) {
          if (until_close) co_return body;
          co_return ErrorInfo{Error::protocol, truncated};
        }
        if (chunk->empty()) continue;
        block = std::move(*chunk);
      }
      const auto bytes = prefix ? first->tail(buffer)
                                : block.empty() ? buffer.view() : block.view();
      const auto count = static_cast<std::size_t>(
          std::min<std::uint64_t>(remaining, bytes.size()));
      ErrorInfo error;
      if (awaited_delivery)
        error = co_await delivery.deliver<false>(bytes.substr(0, count), total);
      else
        error = deliver_now(bytes.substr(0, count), total);
      if (error) {
        if (prefix) first->keep_tail(buffer);
        else if (until_close && block.empty()) buffer.clear();
        co_return error;
      }
      if (prefix) first->keep_tail(buffer, count);
      else if (block.empty()) buffer.consume(count);
      else if (count < bytes.size()) buffer.append_view(bytes.substr(count));
      remaining -= count;
    }
    if constexpr (!Chunked) break;
    while (buffer.size() < 2) {
      if (can_read_immediately(connection, options, body_deadline())) {
        auto read = co_await connection->read_into(buffer, options.limits.read_timeout, &options.cancelled);
        if (!read) co_return read.error();
        if (!*read) co_return ErrorInfo{Error::protocol, "Unexpected end after HTTP chunk"};
        continue;
      }
      auto pending = co_await read_more(/*short_lived=*/true);
      auto chunk = co_await pending;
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

Task<Result<std::string>> read_body(
    const std::shared_ptr<Connection> &connection, ReadBuffer &buffer,
    auto &head, const HttpReadOptions &options, bool body_until_eof,
    std::string *storage = nullptr, HeadInput *first = nullptr) {
  if (options.awaited() && body_is_buffered(buffer, head, body_until_eof)) {
    const auto count = static_cast<std::size_t>(head.content_length.value_or(0));
    return finish_buffered_awaited(
        deliver_buffered(connection, options, buffer.view().substr(0, count)), buffer, count);
  }
  if (head.chunked)
    return read_incremental_body<true>(connection, buffer, head.content_length, head.headers,
                                       options, body_until_eof, storage);
  return read_incremental_body<false>(connection, buffer, head.content_length, head.headers,
                                      options, body_until_eof, storage, first);
}

enum class BodySource { request, response };

// Both delivery modes share the decoder, byte count and callbacks. Keep
// them at one stable address while an asynchronous consumer is suspended.
struct DecodedBody {
  const std::shared_ptr<Connection> &connection;
  const HttpReadOptions &options;
  bool response;
  StreamingDecoder decoder{};
  std::string body{};
  std::uint64_t received = 0;

  ErrorInfo check_active(const std::function<bool()> &cancelled) const {
    if (cancelled && cancelled())
      return {Error::cancelled, "Request cancelled"};
    if (options.deadline && std::chrono::steady_clock::now() >= *options.deadline)
      return {Error::timeout, "Request deadline exceeded"};
    return {};
  }

  ErrorInfo check_buffered(std::size_t count) const {
    if (count > options.limits.max_body_size)
      return {Error::body_too_large, "HTTP body exceeds configured limit"};
    if (!count) return {};
    const auto cancelled = options.cancelled;
    return check_active(cancelled);
  }

  ErrorInfo commit(ReadBuffer &buffer, HeadInput *first, std::size_t count) const {
    if (options.deadline && std::chrono::steady_clock::now() >= *options.deadline)
      return {Error::timeout, "Request deadline exceeded"};
    if (first) first->consume(buffer, count);
    else buffer.consume(count);
    return {};
  }

  ErrorInfo progress() const {
    if (!options.report(received, std::nullopt))
      return {Error::cancelled, response ? "HTTP progress callback cancelled the transfer"
                                         : "Request progress callback cancelled the transfer"};
    if (response && options.deadline && std::chrono::steady_clock::now() >= *options.deadline)
      return {Error::timeout, "Request deadline exceeded"};
    return {};
  }

  ErrorInfo callback_error(const char *message) const {
    std::string reason = response ? "HTTP body callback failed" : "Request body callback failed";
    if (message) reason.append(": ").append(message);
    return {Error::internal, std::move(reason)};
  }

  ErrorInfo consume(std::string_view data, std::size_t hint = 0) {
    if (auto error = check_active(options.cancelled)) return error;
    received += data.size();
    try {
      if (auto *consume = std::get_if<BodyConsumer>(&options.on_data)) {
        if (!(*consume)(data))
          return {Error::cancelled, response ? "HTTP body callback cancelled the transfer"
                                             : "Request body callback cancelled the transfer"};
      } else {
        // Do not allocate based on an unverified size alone. Wait for
        // a full output block and bound growth as for a fixed HTTP body.
        if (data.size() == StreamingDecoder::block_size && hint >= received &&
            data.size() > body.capacity() - body.size())
          reserve_body(body, data.size(), hint);
        body.append(data);
      }
      return progress();
    } catch (const std::exception &exception) {
      return callback_error(exception.what());
    } catch (...) {
      return callback_error(nullptr);
    }
  }

  // The first view borrows the probing call's stack. Copy it into the
  // eagerly started frame before invoking the application's callback.
  template <std::size_t Size>
  Task<ErrorInfo> deliver_async(std::string_view input, bool finish,
                                std::string_view first, bool more) {
#ifdef CHHTTP_HAS_COMPRESSION
    std::array<char, Size> scratch;
    do {
      std::string_view output;
      if (!first.empty()) {
        std::memcpy(scratch.data(), first.data(), first.size());
        auto count = first.size();
        first = {};
        if constexpr (Size == StreamingDecoder::block_size) {
          if (more && !decoder.finished()) {
            std::string_view rest;
            if (auto error = decoder.next(input, std::span{scratch}.subspan(count), rest, more))
              co_return error;
            count += rest.size();
          }
        }
        output = {scratch.data(), count};
      } else if constexpr (Size == StreamingDecoder::block_size) {
        if (auto error = decoder.next(input, scratch, output, more)) co_return error;
      }
      if (output.empty()) continue;
      if (auto error = check_active(options.cancelled)) co_return error;
      received += output.size();
      try {
        const bool accepted = co_await std::get<AsyncBodyConsumer>(options.on_data)(output);
        if (!connection->on_loop_thread()) co_await resume_on(connection->runtime());
        if (!accepted)
          co_return ErrorInfo{Error::cancelled,
                              response ? "HTTP async body callback cancelled the transfer"
                                       : "Request async body callback cancelled the transfer"};
        if (auto error = progress()) co_return error;
      } catch (const std::exception &exception) {
        co_return callback_error(exception.what());
      } catch (...) {
        co_return callback_error(nullptr);
      }
    } while (more);
    co_return decoder.finish_error(finish);
#else
    (void)input;
    (void)first;
    (void)more;
    (void)finish;
    co_return ErrorInfo{Error::compression, "Compression support is disabled"};
#endif
  }

  ErrorAwaiter feed_async(std::string_view input, bool finish,
                          [[maybe_unused]] bool incremental = false) {
#ifdef CHHTTP_HAS_COMPRESSION
    // Probe small inputs once to learn the actual output size. Keep
    // the full 32 KiB delivery boundary for larger or continued blocks.
    if (!finish && decoder.try_small_block(input, incremental)) {
      std::array<char, StreamingDecoder::probe_size> scratch;
      bool more;
      std::string_view first;
      if (auto error = decoder.next(input, scratch, first, more))
        return http_error(std::move(error));
      // Brotli can ask for more input while still holding decoded
      // bytes. Drain the rest of this block before notifying the user.
      if (first.size() == scratch.size() && !decoder.finished()) more = true;
      if (first.empty() && !more) return {};
      // The buffered result is unused during asynchronous delivery. Lend
      // it to the consumer until its call and progress update complete.
      if (!more && response) {
        body.assign(first);
        AwaitedDelivery delivery{connection, options, nullptr, received};
        auto pending = delivery.deliver<true>(body, std::nullopt);
        received = delivery.received;
        return pending;
      }
      if (!more && first.size() <= 128)
        return deliver_async<128>(input, finish, first, more);
      if (!more && first.size() <= 512)
        return deliver_async<512>(input, finish, first, more);
      if (!more) return deliver_async<StreamingDecoder::probe_size>(input, finish, first, more);
      return deliver_async<StreamingDecoder::block_size>(input, finish, first, more);
    }
#endif
    return deliver_async<StreamingDecoder::block_size>(input, finish, {}, true);
  }
};

// A complete synchronous decode needs no state beyond this call. Preserve
// the encoded bytes until all data and progress callbacks have accepted them.
Result<std::string> decode_buffered(
    const std::shared_ptr<Connection> &connection, ReadBuffer &buffer,
    const HttpReadOptions &options, std::string_view encoding, std::size_t count,
    BodySource source, HeadInput *first = nullptr) {
  DecodedBody state{connection, options, source == BodySource::response};
  if (auto error = state.decoder.initialize(encoding, options.limits.max_body_size)) return error;
  if (auto error = state.check_buffered(count)) return error;
  if (count) {
    const auto input = (first ? first->tail(buffer) : buffer.view()).substr(0, count);
    std::size_t hint = 0;
    const auto consume = [&](std::string_view data) {
      if (!state.received && data.size() == StreamingDecoder::block_size &&
          !options.streaming() && !state.decoder.finished())
        hint = state.decoder.output_hint(input);
      return state.consume(data, hint);
    };
    try {
      if (auto error = state.decoder.feed_sync(input, false, consume)) return error;
    } catch (const std::exception &exception) {
      return ErrorInfo{Error::internal, "HTTP body callback failed: " +
                                            std::string(exception.what())};
    } catch (...) {
      return ErrorInfo{Error::internal, "HTTP body callback failed"};
    }
    if (auto error = state.commit(buffer, first, count)) return error;
  }
  if (!state.decoder.finished()) {
    const auto drain = [&](std::string_view data) { return state.consume(data); };
    if (auto error = state.decoder.feed_sync({}, true, drain)) return error;
  }
  return std::move(state.body);
}

Task<Result<std::string>> decode_buffered_async(
    const std::shared_ptr<Connection> &connection, ReadBuffer &buffer,
    const HttpReadOptions &options, std::string_view encoding, std::size_t count,
    BodySource source, HeadInput *first = nullptr) {
  const auto fail = [&](ErrorInfo error) {
    if (first) first->keep_tail(buffer);
    return error;
  };
  DecodedBody state{connection, options, source == BodySource::response};
  if (auto error = state.decoder.initialize(encoding, options.limits.max_body_size))
    co_return fail(std::move(error));
  if (auto error = state.check_buffered(count)) co_return fail(std::move(error));
  if (count) {
    const auto input = (first ? first->tail(buffer) : buffer.view()).substr(0, count);
    try {
      if (auto error = co_await state.feed_async(input, false)) co_return fail(std::move(error));
    } catch (const std::exception &exception) {
      co_return fail({Error::internal, "HTTP body callback failed: " +
                                           std::string(exception.what())});
    } catch (...) {
      co_return fail({Error::internal, "HTTP body callback failed"});
    }
    if (auto error = state.commit(buffer, first, count)) co_return fail(std::move(error));
  }
  if (!state.decoder.finished()) {
    if (auto error = co_await state.feed_async({}, true)) co_return error;
  }
  co_return std::string{};
}

Task<bool> finish_decode(ErrorAwaiter pending, ErrorInfo &error, std::string &scratch) {
  error = co_await std::move(pending);
  std::string{}.swap(scratch);
  co_return !error;
}

Task<bool> decode_failed() { co_return false; }

// Keep codec state and callback storage out of the uncompressed reader frames.
Task<Result<std::string>> read_decoded_body(
    const std::shared_ptr<Connection> &connection, ReadBuffer &buffer, ParsedHead &head,
    const HttpReadOptions &options, std::string_view encoding, bool body_until_eof,
    BodySource source, HeadInput *first = nullptr) {
  DecodedBody state{connection, options, source == BodySource::response};
  if (auto error = state.decoder.initialize(encoding, options.limits.max_body_size)) {
    if (first) first->keep_tail(buffer);
    co_return error;
  }
  const auto consume = [&state](std::string_view data) { return state.consume(data); };
  const bool awaited = options.awaited();
  {
    ErrorInfo decode_error;
    HttpReadOptions encoded_options{
        .limits = options.limits,
        .deadline = options.deadline,
        .cancelled = options.cancelled};
    if (awaited) {
      encoded_options.on_data = [&](std::string_view data) -> Task<bool> {
        auto pending = state.feed_async(data, false, /*incremental=*/true);
        if (!pending.await_ready())
          return finish_decode(std::move(pending), decode_error, state.body);
        // Release any staging allocation before waiting for more wire data.
        if (state.body.capacity() > std::string{}.capacity())
          std::string{}.swap(state.body);
        if (!pending.frame) return CompletedWrite::success();
        decode_error = pending.await_resume();
        return decode_error ? decode_failed() : CompletedWrite::success();
      };
    } else {
      encoded_options.on_data = [&](std::string_view data) {
        decode_error = state.decoder.feed_sync(data, false, consume);
        return !decode_error;
      };
    }
    auto encoded = co_await read_body(connection, buffer, head, encoded_options, body_until_eof,
                                      nullptr, first);
    if (!connection->on_loop_thread()) co_await resume_on(connection->runtime());
    if (!encoded) co_return decode_error ? decode_error : encoded.error();
  }
  if (!state.decoder.finished()) {
    ErrorInfo error;
    if (awaited) error = co_await state.feed_async({}, true);
    else error = state.decoder.feed_sync({}, true, consume);
    if (error) co_return error;
  }
  if (awaited) co_return std::string{};
  co_return std::move(state.body);
}

// The serializer replaces the first equal field in place and removes
// duplicates. It appends missing fields in override order.
struct HeadOverride {
  // Only generated fields have literal names. Validate these with the
  // same table as incoming field names. User headers are always checked.
  struct Name {
    std::string_view text;
    Name() = default;
    explicit consteval Name(std::string_view name) : text(name) {
      if (name.empty()) throw "Empty override name";
      for (unsigned char ch : name)
        if (!token_characters[ch]) throw "Invalid override name";
    }
  };
  Name name;
  std::string_view bytes;
  bool complete{false};

  // Constant fields can be emitted in a single copy. Dynamic values
  // are still validated on every write before serialization.
  static consteval HeadOverride line(std::string_view wire) {
    const auto colon = wire.find(": ");
    if (colon == std::string_view::npos || !wire.ends_with("\r\n"))
      throw "Invalid override line";
    for (unsigned char ch : wire.substr(colon + 2, wire.size() - colon - 4))
      if ((ch < 0x20 && ch != '\t') || ch == 0x7f) throw "Invalid override value";
    return {Name(wire.substr(0, colon)), wire, true};
  }
};

HeadOverride connection_field(bool keep) {
  return keep ? HeadOverride::line("Connection: keep-alive\r\n")
              : HeadOverride::line("Connection: close\r\n");
}

using LengthDigits = std::array<char, std::numeric_limits<std::uint64_t>::digits10 + 1>;

HeadOverride content_length_field(LengthDigits &digits, std::uint64_t length) {
  const auto end = std::to_chars(digits.data(), digits.data() + digits.size(), length).ptr;
  constexpr HeadOverride::Name name{"Content-Length"};
  return {name, {digits.data(), static_cast<std::size_t>(end - digits.data())}};
}

// Small heads borrow a scratch buffer until start_head returns. Retain
// the bytes only if a queued write still needs them.
struct SerializedHead {
  std::unique_ptr<char[]> storage;
  std::string_view bytes;

  void retain() {
    if (storage) return;
    storage = std::make_unique_for_overwrite<char[]>(bytes.size());
    std::memcpy(storage.get(), bytes.data(), bytes.size());
    bytes = {storage.get(), bytes.size()};
  }
};

// Replace the first matching field in place, discard subsequent matches
// and append new fields in order. Validate the original fields even when
// an override or omission removes them.
template <class Fields = Headers>
Result<SerializedHead>
serialize_head(std::initializer_list<std::string_view> start_line, const Fields &headers,
               std::span<const HeadOverride> overrides = {},
               std::span<const std::string_view> omitted = {},
               std::string_view body = {}, std::span<char> scratch = {}) {
  constexpr std::size_t max_overrides = 8;
  if (overrides.size() > max_overrides)
    return ErrorInfo{Error::internal, "Too many HTTP header overrides"};
  std::size_t total = 4;
  const auto include = [&](std::size_t size) {
    if (size > std::string{}.max_size() - total)
      throw std::length_error("HTTP head exceeds the string size limit");
    total += size;
  };
  include(body.size());
  for (const auto piece : start_line) include(piece.size());
  for (const auto &[name, value] : headers) {
    if (!valid_header_name(name) || !valid_header_value(value))
      return ErrorInfo{Error::protocol, "Invalid outbound HTTP header"};
    include(name.size());
    include(value.size());
    include(4);
  }
  for (const auto &field : overrides) {
    if (!field.complete) {
      if (!valid_header_value(field.bytes))
        return ErrorInfo{Error::protocol, "Invalid outbound HTTP header"};
      include(field.name.text.size());
      include(4);
    }
    include(field.bytes.size());
  }
  SerializedHead result;
  if (total > scratch.size()) {
    result.storage = std::make_unique_for_overwrite<char[]>(total);
    scratch = {result.storage.get(), total};
  }
  auto *out = scratch.data();
  const auto append = [&](std::string_view part) {
    if (!part.empty()) {
      std::memcpy(out, part.data(), part.size());
      out += part.size();
    }
  };
  const auto field = [&](std::string_view name, std::string_view value) {
    append(name);
    append(": ");
    append(value);
    append("\r\n");
  };
  const auto emit = [&](const HeadOverride &f) {
    if (f.complete) append(f.bytes);
    else field(f.name.text, f.bytes);
  };
  for (const auto piece : start_line) append(piece);
  append("\r\n");
  std::array<bool, max_overrides> emitted{};
  for (const auto &[name, value] : headers) {
    if (std::ranges::any_of(omitted, [&](std::string_view candidate) {
          return name.size() == candidate.size() && iequals(name, candidate);
        }))
      continue;
    std::size_t index = 0;
    while (index != overrides.size()) {
      const auto field_name = overrides[index].name.text;
      if (name.size() == field_name.size() && iequals(name, field_name)) break;
      ++index;
    }
    if (index == overrides.size()) field(name, value);
    else if (!emitted[index]) {
      emitted[index] = true;
      emit(overrides[index]);
    }
  }
  for (std::size_t index = 0; index < overrides.size(); ++index) {
    if (!emitted[index]) emit(overrides[index]);
  }
  append("\r\n");
  append(body);
  result.bytes = {scratch.data(), static_cast<std::size_t>(out - scratch.data())};
  return result;
}

bool status_has_no_body(int status) {
  return (status >= 100 && status < 200) || status == 204 || status == 205 ||
         status == 304;
}

ErrorInfo report_upload(const ProgressHandler &handler,
                        const TransferProgress &progress) {
  try {
    if (handler && !handler(progress))
      return {Error::cancelled,
              "HTTP upload progress callback cancelled the transfer"};
  } catch (const std::exception &exception) {
    return {Error::internal, "HTTP upload progress callback failed: " +
                                 std::string(exception.what())};
  } catch (...) {
    return {Error::internal, "HTTP upload progress callback failed"};
  }
  return {};
}

// Recheck between blocks so a new connection does not have to wait
// for an entire response. Called only on the plain TCP socket loop.
std::size_t response_block(const Connection &connection) noexcept {
  return connection.sole_socket() ? 256 * 1024 : 64 * 1024;
}

// Callers own the buffer throughout the operation. Response and WebSocket
// writes have an aggregate deadline. Uploads use a timeout per progress block.
template <class Progress = std::nullptr_t>
Task<ErrorInfo> write_body_bytes(const std::shared_ptr<Connection> &connection,
                                 std::string_view body,
                                 std::chrono::milliseconds timeout,
                                 Progress upload = nullptr) {
  constexpr bool uploading = !std::is_same_v<Progress, std::nullptr_t>;
  std::chrono::steady_clock::time_point deadline;
  if constexpr (!uploading)
    deadline = std::chrono::steady_clock::now() + std::max(timeout, 1ms);
  const auto total = body.size();
  std::unique_ptr<io::Write> request;
  while (!body.empty()) {
    auto remaining = timeout;
    if constexpr (!uploading) {
      remaining = std::chrono::ceil<std::chrono::milliseconds>(
          deadline - std::chrono::steady_clock::now());
      if (remaining <= 0ms)
        co_return ErrorInfo{Error::timeout, "Body write timed out"};
    }
    const bool plain = connection->on_loop_thread() && !connection->secure();
    const auto block = body.substr(0, !uploading && plain ? response_block(*connection) : 64 * 1024);
    ErrorInfo error;
    if (uploading && !connection->open()) {
      error = {Error::protocol,
               "Streamed request body is shorter than declared Content-Length"};
    } else if (plain) {
      // Each callback releases the request before the next block starts.
      WriteAwaiter write{connection.get(), block, remaining};
      write.request = std::move(request);
      error = co_await write;
      request = std::move(write.request);
    } else {
      error = co_await connection->start_write(block, remaining);
    }
    if (!error) {
      body.remove_prefix(block.size());
      if constexpr (uploading)
        error = report_upload(upload, {total - body.size(), total});
    }
    if (error) {
      if constexpr (uploading)
        error.transfer = TransferContext{.phase = TransferPhase::request_body,
                                         .uploaded = total - body.size()};
      co_return error;
    }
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
    // Alternating lanes must be in [C2, DF] and [80, BF]. Unsigned
    // subtraction maps bytes below either lower bound above its span.
    // Compare the maximum per lane once for four consecutive vectors.
    std::size_t offset = 0;
    const auto low = vzip1q_u8(vdupq_n_u8(0xc2), vdupq_n_u8(0x80));
    const auto span = vzip1q_u8(vdupq_n_u8(0xdf - 0xc2), vdupq_n_u8(0x3f));
    const auto delta = [&](uint8x16_t data) { return vsubq_u8(data, low); };
    while (value.size() - offset >= 64) {
      const auto part = vld1q_u8_x4(bytes + offset);
      auto peak = vmaxq_u8(delta(part.val[0]), delta(part.val[1]));
      peak = vmaxq_u8(peak, vmaxq_u8(delta(part.val[2]), delta(part.val[3])));
      if (vmaxvq_u8(vcgtq_u8(peak, span))) break;
      offset += 64;
    }
    while (value.size() - offset >= 16) {
      if (vmaxvq_u8(vcgtq_u8(delta(vld1q_u8(bytes + offset)), span))) break;
      offset += 16;
    }
    return offset;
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

// Compare actual continuation bytes with the one, two or three required
// by preceding leads. The first vector in a run has an ASCII predecessor.
uint8x16_t utf8_errors(uint8x16_t before, uint8x16_t bytes) noexcept {
  const auto prev = vextq_u8(before, bytes, 15);
  const auto lead = vcgeq_u8(prev, vdupq_n_u8(0xc0));
  const auto triple = vcgeq_u8(vextq_u8(before, bytes, 14), vdupq_n_u8(0xe0));
  const auto quad = vcgeq_u8(vextq_u8(before, bytes, 13), vdupq_n_u8(0xf0));
  const auto required = vorrq_u8(lead, vorrq_u8(triple, quad));
  const auto actual = vceqq_u8(vandq_u8(bytes, vdupq_n_u8(0xc0)), vdupq_n_u8(0x80));
  auto bad = veorq_u8(required, actual);
  bad = vorrq_u8(bad, vorrq_u8(vcgtq_u8(bytes, vdupq_n_u8(0xf4)),
      vceqq_u8(vandq_u8(bytes, vdupq_n_u8(0xfe)), vdupq_n_u8(0xc0))));
  const auto below_a0 = vcltq_u8(bytes, vdupq_n_u8(0xa0));
  const auto below_90 = vcltq_u8(bytes, vdupq_n_u8(0x90));
  bad = vorrq_u8(bad, vandq_u8(vceqq_u8(prev, vdupq_n_u8(0xe0)), below_a0));
  bad = vorrq_u8(bad, vbicq_u8(vceqq_u8(prev, vdupq_n_u8(0xed)), below_a0));
  bad = vorrq_u8(bad, vandq_u8(vceqq_u8(prev, vdupq_n_u8(0xf0)), below_90));
  bad = vorrq_u8(bad, vbicq_u8(vceqq_u8(prev, vdupq_n_u8(0xf4)), below_90));
  return bad;
}

bool valid_utf8_block(uint8x16_t bytes) noexcept {
  return vmaxvq_u8(utf8_errors(vdupq_n_u8(0), bytes)) == 0;
}

std::size_t utf8_complete_bytes(const std::uint8_t *p, std::size_t count) noexcept {
  if (p[count - 1] >= 0xc0) return count - 1;
  if (p[count - 2] >= 0xe0) return count - 2;
  if (p[count - 3] >= 0xf0) return count - 3;
  return count;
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
      const auto first = vld1q_u8(p);
      // Carry the preceding vector across mixed text. Stop at an ASCII
      // run and recheck any incomplete last code point in the next group.
      auto bad = utf8_errors(vdupq_n_u8(0), first);
      std::size_t count = 16;
      auto previous = first;
      // Bound the work before reporting an invalid group.
      while (remaining - count >= 16 && count < 256) {
        const auto block = vld1q_u8(p + count);
        if (vmaxvq_u8(block) < 0x80) break;
        bad = vorrq_u8(bad, utf8_errors(previous, block));
        previous = block;
        count += 16;
      }
      if (vmaxvq_u8(bad)) return false;
      index += utf8_complete_bytes(p, count);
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

#ifdef CHHTTP_HAS_TLS
Task<ErrorInfo> continue_tls_message(Connection &connection,
                                     Connection::BufferedWrite pending,
                                     std::string tail, std::chrono::milliseconds timeout) {
  if (auto error = co_await std::move(pending)) co_return error;
  co_return co_await connection.start_write(tail, timeout);
}

// Join the head and only as much payload as fits in the first record.
// The remaining contiguous plaintext can go straight to the same output
// BIO. Defer flushing until both segments have been submitted.
Connection::BufferedWrite start_tls_message(
    Connection &connection, std::string_view head, std::string_view payload,
    std::chrono::milliseconds timeout,
    std::optional<std::array<unsigned char, 4>> mask = std::nullopt) {
  std::array<char, tls_record_size> record;
  // An HTTP head can exceed a record. Use the normal owned write then.
  if (head.size() > record.size()) {
    std::string bytes;
    bytes.reserve(head.size() + payload.size());
    bytes.append(head).append(payload);
    return connection.write(std::move(bytes), timeout);
  }
  std::memcpy(record.data(), head.data(), head.size());
  auto prefix = head.size();
  for (;;) {
    const auto count = std::min(record.size() - prefix, payload.size());
    auto *out = record.data() + prefix;
    if (mask) apply_websocket_mask(out, payload.data(), count, *mask);
    else if (count) std::memcpy(out, payload.data(), count);
    const std::string_view block(record.data(), prefix + count);
    payload.remove_prefix(count);
    if (payload.empty())
      return connection.start_write(block, timeout, Connection::Lifetime::transient);

    auto pending = connection.stage_tls_record(block, timeout);
    // The WebSocket mask continues across records, even when the header
    // leaves a non-multiple of four bytes in the first one.
    if (mask && count % 4)
      std::rotate(mask->begin(), mask->begin() + count % 4, mask->end());
    if (pending.frame) {
      std::string tail(payload);
      if (mask) apply_websocket_mask(tail.data(), tail.data(), tail.size(), *mask);
      return continue_tls_message(connection, std::move(pending), std::move(tail), timeout);
    }
    if (!mask)
      return connection.start_write(payload, timeout, Connection::Lifetime::transient);
    prefix = 0;
  }
}
#endif

class TcpWebSocketChannel final : public WebSocketDataChannel {
public:
  TcpWebSocketChannel(std::shared_ptr<Connection> connection,
                     ReadBuffer buffered, bool client_side,
                     std::string protocol, std::chrono::milliseconds timeout)
      : connection_(std::move(connection)), buffer_(std::move(buffered)),
        client_side_(client_side), protocol_(std::move(protocol)),
        timeout_(timeout), runtime_(client_side_ ? connection_->runtime()
                                                : nullptr) {}

  ~TcpWebSocketChannel() override {
    if (client_side_ && runtime_) {
      connection_->close();
      stop_runtime(std::move(runtime_));
    }
  }

  Task<Result<WebSocket::Message>> read() override {
    if (!fragmented_active_ && !buffer_.empty()) {
      const auto bytes = buffer_.view();
      if (const auto size = complete_frame_size(bytes))
        return buffered_frame(bytes.substr(0, size));
    }
    return read_next();
  }

private:
  Task<Result<WebSocket::Message>> buffered_frame(std::string_view bytes) {
    WebSocket::Message message;
    decode_frame(bytes, message);
    buffer_.consume(bytes.size());
    if (message.type == WebSocket::MessageType::text && !valid_utf8(message.data))
      return invalid_text();
    return CompletedMessage::success(message);
  }

  static Task<Result<WebSocket::Message>> invalid_text() {
    co_return ErrorInfo{Error::protocol, "Invalid WebSocket UTF-8"};
  }

  // One read loop handles a split header, mask and payload. Only
  // a validated, final data frame can detach storage from the read buffer.
  Task<Result<WebSocket::Message>> read_next() {
    std::size_t required = 2;
    unsigned char data_header = 0;
    bool handoff = false;
    for (;;) {
      while (buffer_.size() < required) {
        // Enter the loop here so an off-thread TLS read can borrow this
        // coroutine for the socket wait as well.
        const auto secure = connection_->secure();
        if (secure && !connection_->on_loop_thread())
          co_await resume_on(connection_->runtime());
        auto pending = co_await Connection::read_input(
            connection_, timeout_, /*short_lived=*/true);
        auto chunk = co_await pending;
        if (!chunk) co_return chunk.error();
        if (chunk->eof) {
          open_ = false;
          co_return ErrorInfo{Error::websocket_closed, "WebSocket transport closed"};
        }
        const auto bytes = chunk->view();
        const auto block = secure ? tls_record_size : read_block_size;
        WebSocket::Message message;
        if (data_header) {
          auto &frame = message.data;
          if (!buffer_.append_frame(bytes, required, frame, block, handoff)) continue;
          if (frame.front() == static_cast<char>(0x82))
            message.type = WebSocket::MessageType::binary;
          std::array<unsigned char, 4> key{};
          if (!client_side_) std::memcpy(key.data(), frame.data() + data_header - 4, 4);
          unpack_frame(frame, required - data_header, !client_side_, key);
        } else if (buffer_.empty() && !fragmented_active_ && !bytes.empty() &&
                   complete_frame_size(bytes) == bytes.size()) {
          decode_frame(bytes, message);
        } else {
          append_input(bytes, block);
          continue;
        }
        if (message.type == WebSocket::MessageType::text && !valid_utf8(message.data))
          co_return ErrorInfo{Error::protocol, "Invalid WebSocket UTF-8"};
        co_return message;
      }
      required = 2;
      data_header = 0;
      const auto first = static_cast<unsigned char>(buffer_[0]);
      const auto second = static_cast<unsigned char>(buffer_[1]);
      const bool final = (first & 0x80) != 0;
      if ((first & 0x70) != 0) {
        co_await reject("RSV bits are not supported");
        co_return ErrorInfo{Error::protocol, "Invalid WebSocket RSV bits"};
      }
      const unsigned opcode = first & 0x0f;
      const bool masked = (second & 0x80) != 0;
      if (masked == client_side_) {
        co_await reject("Invalid masking direction");
        co_return ErrorInfo{Error::protocol, "Invalid WebSocket mask direction"};
      }
      std::uint64_t length = second & 0x7f;
      std::size_t cursor = 2;
      if (length == 126) {
        if (buffer_.size() < 4) {
          required = 4;
          continue;
        }
        length = extended_length(buffer_.data() + 2, 2);
        if (length < 126)
          co_return ErrorInfo{Error::protocol,
                              "Non-minimal WebSocket frame length"};
        cursor = 4;
      } else if (length == 127) {
        if (buffer_.size() < 10) {
          required = 10;
          continue;
        }
        if ((static_cast<unsigned char>(buffer_[2]) & 0x80) != 0)
          co_return ErrorInfo{Error::protocol, "Invalid WebSocket length"};
        length = extended_length(buffer_.data() + 2, 8);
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
          required = cursor + 4;
          continue;
        }
        std::memcpy(mask.data(), buffer_.data() + cursor, 4);
        cursor += 4;
      }
      if (length > std::numeric_limits<std::size_t>::max() - cursor)
        co_return ErrorInfo{Error::body_too_large, "WebSocket frame is too large"};
      const auto frame_size = cursor + static_cast<std::size_t>(length);
      const bool initial = (opcode == 1 || opcode == 2) && !fragmented_active_;
      if (buffer_.size() < frame_size) {
        required = frame_size;
        if (initial && final) data_header = static_cast<unsigned char>(cursor);
        continue;
      }
      const auto type = opcode == 1 ? WebSocket::MessageType::text
                                    : WebSocket::MessageType::binary;
      if (initial) {
        WebSocket::Message message{type, {}};
        if (final) {
          if (length == 0) buffer_.consume(frame_size);
          else take_payload(message.data, cursor, frame_size, masked, mask);
        } else if (!take_fragments(message.data, cursor, frame_size, masked)) {
          take_payload(fragmented_, cursor, frame_size, masked, mask);
          fragmented_active_ = true;
          fragmented_type_ = type;
          continue;
        }
        if (opcode == 1 && !valid_utf8(message.data))
          co_return ErrorInfo{Error::protocol, "Invalid WebSocket UTF-8"};
        co_return message;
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
        if (opcode == 8) co_return co_await receive_close(payload);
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

  Task<void> reject(const char *reason) { return close(1002, reason); }

public:
  Task<bool> send(std::string data, bool binary) override {
    return send_frame(binary ? 2 : 1, data, &data);
  }

  Task<bool> send_view(std::string_view data, bool binary) override {
    return send_frame(binary ? 2 : 1, data);
  }

  Task<void> ping(std::string data) override {
    if (data.size() <= 125) co_await send_frame(9, data, &data);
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
    co_await send_frame(8, payload, &payload);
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

  // A complete run of equal-sized continuations shares its first
  // frame's validated length and mask direction. Every continuation
  // still needs a zero opcode, clear RSV bits and its own masking key.
  bool take_fragments(std::string &output, std::size_t header,
                      std::size_t frame, bool masked) {
    const auto length = frame - header;
    if (!length || length > 65535 || buffer_.size() - frame < frame) return false;
    const auto *prefix = buffer_.data();
    auto rest = buffer_.view().substr(frame);
    std::size_t total = length;
    for (;;) {
      if (rest.size() < frame || total > 64 * 1024 * 1024 - length) return false;
      const auto tag = static_cast<unsigned char>(rest[0]);
      if ((tag & 0x7f) || prefix[1] != rest[1]) return false;
      if (length >= 126 && (prefix[2] != rest[2] || prefix[3] != rest[3])) return false;
      total += length;
      if (tag == 0x80) break;
      rest.remove_prefix(frame);
    }
    if (masked) output.resize(total);
    else output.reserve(total);
    std::size_t offset = 0;
    for (std::size_t i = 0; i < total; i += length, offset += frame) {
      const auto *payload = prefix + offset + header;
      if (masked) {
        std::array<unsigned char, 4> key;
        std::memcpy(key.data(), payload - 4, 4);
        apply_websocket_mask(output.data() + i, payload, length, key);
      } else {
        output.append(payload, length);
      }
    }
    buffer_.consume(offset);
    return true;
  }

  static void unpack_frame(std::string &data, std::size_t count, bool masked,
                           const std::array<unsigned char, 4> &mask) {
    const auto prefix = data.size() - count;
    if (masked) {
      apply_websocket_mask(data.data(), data.data() + prefix, count, mask);
      data.resize(count);
    } else {
      data.erase(0, prefix);
    }
  }

  // Append directly to the owning message. Each continuation starts its mask
  // at byte zero, even when the previous fragment had an odd length.
  void take_payload(std::string &destination, std::size_t cursor,
                    std::size_t frame_size, bool masked,
                    const std::array<unsigned char, 4> &mask) {
    const auto count = frame_size - cursor;
    if (buffer_.detach_frame(destination, frame_size)) {
      unpack_frame(destination, count, masked, mask);
      return;
    }
    if (masked) {
      const auto start = destination.size();
      destination.resize(start + count);
      apply_websocket_mask(destination.data() + start, buffer_.data() + cursor, count, mask);
    } else {
      destination.append(buffer_.data() + cursor, count);
    }
    buffer_.consume(frame_size);
  }

  // Only a close frame needs to keep the status alive while replying.
  // The reader owns the payload until this task completes.
  Task<ErrorInfo> receive_close(std::string &payload) {
    auto status = close_status(payload);
    if (status.code == Error::websocket_closed) {
      if (open_.exchange(false)) co_await send_frame(8, payload, &payload);
      connection_->close();
    }
    co_return status;
  }

  static std::uint64_t extended_length(const char *bytes, unsigned width) noexcept {
    std::uint64_t length = 0;
    for (unsigned i = 0; i < width; ++i)
      length = (length << 8) | static_cast<unsigned char>(bytes[i]);
    return length;
  }

  // Accept only canonical final data frames in the short and 16-bit forms.
  // Keep large frames on the path that can transfer their backing storage.
  std::size_t complete_frame_size(std::string_view bytes) const noexcept {
    if (bytes.size() < 2 ||
        (bytes[0] != static_cast<char>(0x81) && bytes[0] != static_cast<char>(0x82)) ||
        ((bytes[1] & 0x80) != 0) == client_side_)
      return 0;
    std::size_t length = bytes[1] & 0x7f;
    std::size_t prefix = 2;
    if (length >= 126) {
      if (length != 126 || bytes.size() < 4) return 0;
      length = extended_length(bytes.data() + 2, 2);
      if (length < 126) return 0;
      prefix = 4;
    }
    const auto header = prefix + (client_side_ ? 0 : 4);
    const auto size = header + length;
    return size <= bytes.size() && size <= 64 * 1024 ? size : 0;
  }

  void decode_frame(std::string_view bytes, WebSocket::Message &message) const {
    const std::size_t prefix = (bytes[1] & 0x7f) == 126 ? 4 : 2;
    const auto header = prefix + (client_side_ ? 0 : 4);
    const auto length = bytes.size() - header;
    message.type = bytes[0] == static_cast<char>(0x81) ? WebSocket::MessageType::text
                                                       : WebSocket::MessageType::binary;
    if (client_side_) {
      message.data.assign(bytes.substr(header));
    } else {
      std::array<unsigned char, 4> mask;
      std::memcpy(mask.data(), bytes.data() + prefix, mask.size());
      message.data.resize(length);
      apply_websocket_mask(message.data.data(), bytes.data() + header, length, mask);
    }
  }

  // A first read can already contain a large part of a data frame.
  // This is only a capacity hint. read() still validates the whole header.
  void append_input(std::string_view bytes, std::size_t block_size) {
    if (bytes.size() == block_size && buffer_.empty() &&
        (bytes[0] == static_cast<char>(0x81) || bytes[0] == static_cast<char>(0x82))) {
      const auto code = bytes[1] & 0x7f;
      if (code >= 126) {
        const unsigned width = code == 126 ? 2 : 8;
        const auto length = extended_length(bytes.data() + 2, width);
        if (length <= 64 * 1024 * 1024)
          buffer_.reserve_frame(2 + width + ((bytes[1] & 0x80) ? 4 : 0) + length,
                                bytes.size(), block_size);
      }
    }
    buffer_.append_view(bytes);
  }

  struct FrameLock {
    std::atomic_bool &writing;
    bool held;
    explicit FrameLock(std::atomic_bool &flag) : writing(flag), held(!flag.exchange(true)) {}
    FrameLock(FrameLock &&other) noexcept
        : writing(other.writing), held(std::exchange(other.held, false)) {}
    ~FrameLock() {
      if (held) writing = false;
    }
  };

  static Task<bool> send_failed() { co_return false; }

#ifdef CHHTTP_HAS_TLS
  static Task<bool> finish_tls_frame(FrameLock &current, Connection::BufferedWrite pending) {
    FrameLock lock(std::move(current));
    co_return !(co_await std::move(pending));
  }
#endif

  Task<bool> send_frame(unsigned opcode, std::string_view payload,
                        std::string *owned = nullptr) {
    if ((opcode == 1 || opcode == 2) &&
        (!open_ || payload.size() > 64 * 1024 * 1024 ||
         (opcode == 1 && !valid_utf8(payload))))
      return send_failed();
    if (!connection_ || !connection_->open()) return send_failed();
    std::array<char, 14> header{};
    auto *end = header.data();
    *end++ = static_cast<char>(0x80 | opcode);
    const unsigned char mask_bit = client_side_ ? 0x80 : 0;
    if (payload.size() <= 125) {
      *end++ = static_cast<char>(mask_bit | payload.size());
    } else if (payload.size() <= 65535) {
      *end++ = static_cast<char>(mask_bit | 126);
      *end++ = static_cast<char>((payload.size() >> 8) & 0xff);
      *end++ = static_cast<char>(payload.size() & 0xff);
    } else {
      *end++ = static_cast<char>(mask_bit | 127);
      const auto length = static_cast<std::uint64_t>(payload.size());
      for (int shift = 56; shift >= 0; shift -= 8)
        *end++ = static_cast<char>((length >> shift) & 0xff);
    }
    std::array<unsigned char, 4> mask{};
    if (client_side_) {
      mask = random_websocket_bytes<4>();
      std::memcpy(end, mask.data(), mask.size());
      end += mask.size();
    }
    auto header_size = static_cast<std::size_t>(end - header.data());
    const auto frame_size = header_size + payload.size();
    const bool small = payload.size() <= 64 * 1024;
    const bool secure = connection_->secure();
    const std::string_view head(header.data(), header_size);
    FrameLock lock{writing_};
    // A plain server can probe unmasked data directly. Own the bytes
    // before suspension, including the masked copy for off-loop clients.
    // For a larger frame the extra socket call only pays off when
    // the probe can cover a significant fraction of the payload.
    const bool probe_server = lock.held && !client_side_ && !secure &&
        payload.size() <= 4 * WriteAwaiter::probe_payload && connection_->on_loop_thread() &&
        (frame_size <= WriteAwaiter::chunk_threshold || connection_->sole_socket());
    if (lock.held && !owned &&
        ((!secure && !probe_server && frame_size > WriteAwaiter::chunk_threshold) ||
         (client_side_ && (small || !secure) && !connection_->on_loop_thread()))) {
      constexpr auto inline_size = 64 + 6; // payload and short masked header
      if (frame_size <= inline_size) return send_packet<inline_size>(lock, head, payload, mask);
      return send_packet(lock, head, payload, mask);
    }
    std::size_t offset = WriteAwaiter::unprobed;
    if (probe_server) {
      const auto block = frame_size <= WriteAwaiter::probe_limit
                             ? payload : payload.substr(0, WriteAwaiter::probe_payload);
      WriteAwaiter probe{connection_.get(), head, block, timeout_};
      if (probe.await_ready()) {
        if (probe.result) return send_failed();
        if (block.size() == payload.size()) return CompletedWrite::success();
      }
      offset = probe.offset;
      // A queued write can start directly at the borrowed payload's
      // unsent suffix once the entire header is on the wire.
      if (!owned && offset >= header_size) {
        payload.remove_prefix(offset - header_size);
        header_size = 0;
        offset = 0;
      }
    }
    // The caller may reuse its input as soon as the task is returned.
    // Own all unsent bytes before the first suspension. Plain TCP gathers
    // both ranges. The loop can encrypt a TLS frame one record at a time.
    const bool join = small && secure;
#ifdef CHHTTP_HAS_TLS
    if (lock.held && join && connection_->on_loop_thread()) {
      auto pending = start_tls_message(*connection_, head, payload, timeout_,
                                       client_side_ ? std::optional{mask} : std::nullopt);
      if (!pending.frame) return CompletedWrite::success();
      return finish_tls_frame(lock, std::move(pending));
    }
#endif
    std::string bytes;
    if (owned && (!join || owned->capacity() - owned->size() >= header_size)) {
      bytes = std::move(*owned);
      if (client_side_)
        apply_websocket_mask(bytes.data(), bytes.data(), bytes.size(), mask);
      if (join) bytes.insert(0, head);
    } else if (client_side_) {
      const auto prefix = join ? header_size : 0;
      bytes.resize(prefix + payload.size());
      if (join) std::memcpy(bytes.data(), head.data(), header_size);
      apply_websocket_mask(bytes.data() + prefix, payload.data(), payload.size(), mask);
    } else {
      if (join) {
        bytes.reserve(frame_size);
        bytes.append(head);
      }
      bytes.append(payload);
    }
    if (lock.held && client_side_ && small && !join && connection_->on_loop_thread()) {
      WriteAwaiter probe{connection_.get(), head, bytes, timeout_};
      if (probe.await_ready()) return probe.result ? send_failed() : CompletedWrite::success();
      offset = probe.offset;
    }
    return send_queued(lock, header, header_size, bytes, small, join, offset);
  }

  template <std::size_t N = 0>
  Task<bool> send_packet(FrameLock &current, std::string_view header, std::string_view payload,
                         const std::array<unsigned char, 4> &mask) {
    FrameLock lock(std::move(current));
    const auto size = header.size() + payload.size();
    std::conditional_t<N == 0, std::unique_ptr<char[]>, std::array<char, N>> storage;
    char *bytes;
    if constexpr (N != 0) {
      bytes = storage.data();
    } else {
      storage = std::make_unique_for_overwrite<char[]>(size);
      bytes = storage.get();
    }
    std::memcpy(bytes, header.data(), header.size());
    auto *out = bytes + header.size();
    if (client_side_) apply_websocket_mask(out, payload.data(), payload.size(), mask);
    else if (!payload.empty()) std::memcpy(out, payload.data(), payload.size());
    const std::string_view packet(bytes, size);
    if (!connection_->on_loop_thread()) co_await resume_on(connection_->runtime());
#ifdef CHHTTP_HAS_TLS
    if (connection_->secure())
      co_return !(co_await connection_->start_write(packet, timeout_));
#endif
    co_return co_await WriteSucceeded{connection_.get(), packet, timeout_};
  }

  Task<bool> send_queued(FrameLock &current, std::array<char, 14> header,
                         std::size_t header_size, std::string &prepared,
                         bool small, bool join, std::size_t offset) {
    // Move both owners into locals before suspending. Completing the
    // write releases them even if its caller retains the finished Task.
    FrameLock lock(std::move(current));
    std::string bytes(std::move(prepared));
    const std::string_view head(header.data(), header_size);
    if (!lock.held) {
      while (writing_.exchange(true)) co_await chhttp::sleep_for(1ms);
      lock.held = true;
    }
    if (small || !connection_->secure()) {
      if (!connection_->on_loop_thread()) co_await resume_on(connection_->runtime());
      if (!join)
        co_return co_await WriteSucceeded{connection_.get(), head, bytes, timeout_, offset};
      co_return !(co_await connection_->start_write(bytes, timeout_));
    }
    if (co_await connection_->start_write(head, timeout_)) co_return false;
    co_return !(co_await write_body_bytes(connection_, bytes, timeout_));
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

} // namespace

Task<Result<std::string>>
read_fixed_request_body(const std::shared_ptr<Connection> &connection,
                        ReadBuffer &buffer, RequestBodyState &state,
                        const HttpReadOptions &options, HeadInput &incoming) {
  return read_incremental_body<false>(connection, buffer, state.content_length,
                                      state.headers, options, false, nullptr, &incoming);
}

Result<std::string> HeadInput::read_body(ReadBuffer &buffer,
                                         std::optional<std::uint64_t> length,
                                         const HttpReadOptions &options,
                                         std::string *storage) {
  const auto count = static_cast<std::size_t>(length.value_or(0));
  if (count > options.limits.max_body_size) {
    keep_tail(buffer);
    return ErrorInfo{Error::body_too_large, "HTTP body exceeds configured limit"};
  }
  std::string body;
  if (storage) body.swap(*storage);
  if (count) {
    std::uint64_t received = 0;
    if (auto error = deliver_body_now(tail(buffer).substr(0, count), length, options,
                                      body, received, nullptr)) {
      keep_tail(buffer);
      return error;
    }
  }
  consume(buffer, count);
  return body;
}

Result<std::string_view> poll_head_bytes(std::string_view buffer,
                                         std::size_t limit, std::size_t &start) {
  const auto end = find_head_end(buffer, start);
  if (end != std::string_view::npos)
    return buffered_head_bytes(buffer, end, limit);
  if (buffer.size() >= limit)
    return ErrorInfo{Error::protocol, "HTTP headers exceed configured limit"};
  start = buffer.size() > 3 ? buffer.size() - 3 : 0;
  return std::string_view{};
}

static Task<Result<std::string_view>> read_head_bytes(
    const std::shared_ptr<Connection> &connection, ReadBuffer &buffer,
    const HttpReadOptions &options) {
  const auto header_deadline = options.limits.header_timeout
      ? std::optional<TimePoint>{std::chrono::steady_clock::now() +
                                 *options.limits.header_timeout}
      : std::nullopt;
  std::size_t search_from = 0;
  for (;;) {
    auto head = poll_head_bytes(buffer, options.limits.max_header_size, search_from);
    if (!head || !head->empty()) co_return head;
    auto pending = co_await timed_read(connection, options, header_deadline,
                                       "Response header timed out");
    auto chunk = co_await pending;
    if (!chunk) co_return chunk.error();
    if (!chunk->eof) {
      buffer.append_view(chunk->view());
      continue;
    }
    co_return ErrorInfo{Error::protocol, "Connection closed during HTTP headers"};
  }
}

// Parsing a complete head never suspends. Keep its temporary owning fields
// on the stack rather than in the incremental reader's coroutine frame.
ErrorInfo parse_request_head_into(RequestHeadResult &out, ReadBuffer &buffer,
                                  std::string_view bytes, bool duplicate_headers,
                                  Headers *spare) {
  ParsedHead head;
  std::string_view line;
  if (auto error = parse_head(bytes, head, line, spare)) return error;
  auto &request = out.request;
  // The start line is a view into the borrowed head, so everything derived from
  // it is copied out before the buffer is advanced. The parsed headers already
  // own their storage.
  const auto first_space = line.find(' ');
  if (first_space == std::string_view::npos)
    return ErrorInfo{Error::protocol, "Malformed HTTP request line"};
  const auto last_space = line.find(' ', first_space + 1);
  if (last_space == std::string_view::npos ||
      line.find(' ', last_space + 1) != std::string_view::npos)
    return ErrorInfo{Error::protocol, "Malformed HTTP request line"};
  const auto method = line.substr(0, first_space);
  const auto target = line.substr(first_space + 1, last_space - first_space - 1);
  if (!valid_header_name(method) || target.empty() || invalid_url_bytes(target))
    return ErrorInfo{Error::protocol, "Invalid HTTP request line"};
  if (!parse_version(line.substr(last_space + 1), request.version))
    return ErrorInfo{Error::protocol, "Unsupported HTTP version"};
  request.method = method;
  request.target = target;
  // Direct reads have not been appended to the connection buffer.
  if (!buffer.empty()) buffer.consume(bytes.size() + 2);
  if (request.version == 11) {
    if (head.invalid_host)
      return ErrorInfo{Error::protocol, "Invalid HTTP Host header"};
    if (!head.has_host || head.duplicate_host)
      return ErrorInfo{Error::protocol,
                       "HTTP/1.1 request must have exactly one Host header"};
  }
  request.keep_alive = keep_alive(request.version, head);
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
  if (raw_path.find('%') == std::string_view::npos) {
    request.path.assign(raw_path);
  } else {
    auto decoded_path = url_decode(raw_path);
    if (!decoded_path)
      return ErrorInfo{Error::protocol,
                       "Invalid encoded HTTP request path: " +
                           decoded_path.error().message};
    request.path = std::move(*decoded_path);
  }
  if (query != std::string_view::npos)
    request.query = parse_query(routing_target.substr(query + 1));
  if (head.has_expect && !head.expect_continue)
    return ErrorInfo{Error::protocol, "Unsupported HTTP expectation"};
  out.body = RequestBodyState{
      .headers = std::move(head.headers),
      .content_length = head.content_length,
      .chunked = head.chunked,
      .expect_continue = head.expect_continue};
  if (duplicate_headers) request.headers = out.body.headers;
  return {};
}

Result<RequestHeadResult> parse_request_head(ReadBuffer &buffer,
                                            std::string_view bytes,
                                            bool duplicate_headers) {
  RequestHeadResult result;
  if (auto error = parse_request_head_into(result, buffer, bytes, duplicate_headers))
    return error;
  return result;
}

Task<Result<RequestHeadResult>>
read_request_head(const std::shared_ptr<Connection> &connection,
                  ReadBuffer &buffer, const HttpReadOptions &options,
                  bool duplicate_headers) {
  const auto buffered_end = find_head_end(buffer.view());
  auto bytes = buffered_end != std::string_view::npos
                   ? buffered_head_bytes(buffer.view(), buffered_end, options.limits.max_header_size)
                   : co_await read_head_bytes(connection, buffer, options);
  if (!bytes) co_return bytes.error();
  co_return parse_request_head(buffer, *bytes, duplicate_headers);
}

ErrorAwaiter deliver_buffered(const std::shared_ptr<Connection> &connection,
                              const HttpReadOptions &options, std::string_view bytes) {
  if (bytes.size() > options.limits.max_body_size)
    return http_error({Error::body_too_large, "HTTP body exceeds configured limit"});
  return AwaitedDelivery{connection, options}.deliver<true>(bytes, bytes.size());
}

Task<Result<std::string>>
read_stream_body(const std::shared_ptr<Connection> &connection,
                 RequestBodyState &state, const HttpReadOptions &options) {
  return read_body(connection, connection->http_input, state, options, false);
}

Task<Result<std::string>>
read_request_body(const std::shared_ptr<Connection> &connection,
                  ReadBuffer &buffer, RequestBodyState &state,
                  const HttpReadOptions &options) {
  if (state.expect_continue && !state.continue_sent) {
    auto continued = co_await connection->write("HTTP/1.1 100 Continue\r\n\r\n",
                                                 options.limits.read_timeout);
    if (continued) co_return continued;
    state.continue_sent = true;
  }
  ParsedHead head{
      // Moving the parsed fields into the body reader keeps trailers in the
      // same storage, so a request with a body does not copy every header.
      .headers = std::move(state.headers),
      .content_length = state.content_length,
      .chunked = state.chunked};
  const auto *encoding =
      options.limits.auto_decompress ? find_header(head.headers, "Content-Encoding") : nullptr;
  const bool decode = encoding && !encoding->empty() && !iequals(*encoding, "identity");
  const bool buffered = body_is_buffered(buffer, head, false);
  const auto count = static_cast<std::size_t>(head.content_length.value_or(0));
  const auto start = [&] {
    if (!decode) return read_body(connection, buffer, head, options, false);
    if (buffered)
      return decode_buffered_async(connection, buffer, options, *encoding, count,
                                   BodySource::request);
    return read_decoded_body(connection, buffer, head, options, *encoding, false,
                             BodySource::request);
  };
  // Keep the consuming fast paths separate from co_await. GCC 13 can
  // evaluate both arms of a nested conditional when lowering the coroutine.
  Result<std::string> body;
  if (!buffered || options.awaited()) {
    body = co_await start();
  } else if (decode) {
    body = decode_buffered(connection, buffer, options, *encoding, count,
                           BodySource::request);
  } else {
    body = HeadInput{}.read_body(buffer, head.content_length, options);
  }
  if (!connection->on_loop_thread()) co_await resume_on(connection->runtime());
  state.headers = std::move(head.headers);
  if (body && decode) {
    state.headers.erase("Content-Encoding");
    state.headers.erase("Content-Length");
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

static ErrorInfo parse_response_head(std::string_view input, ParsedHead &head,
                                     int &status, unsigned &version) {
  std::string_view line;
  if (auto error = parse_head(input, head, line)) return error;
  // The start line borrows the head, so the version and status are decoded
  // before the buffer is advanced.
  const auto first_space = line.find(' ');
  if (first_space == std::string_view::npos)
    return ErrorInfo{Error::protocol, "Malformed HTTP status line"};
  if (!parse_version(line.substr(0, first_space), version))
    return ErrorInfo{Error::protocol, "Unsupported HTTP response version"};
  const auto second_space = line.find(' ', first_space + 1);
  const auto status_text = line.substr(
      first_space + 1, second_space == std::string_view::npos
                           ? std::string_view::npos
                           : second_space - first_space - 1);
  const auto conversion = std::from_chars(status_text.data(),
                                           status_text.data() + status_text.size(),
                                           status);
  if (status_text.size() != 3 || conversion.ec != std::errc{} ||
      conversion.ptr != status_text.data() + status_text.size() ||
      status < 100)
    return ErrorInfo{Error::protocol, "Invalid HTTP response status"};
  return {};
}

Result<Connection::ReadChunk> TimedRead::Completion::await_resume() {
  auto chunk = ReadAttempt::await_resume();
  if (!options) return chunk;
  if (!chunk && chunk.error().code == Error::timeout)
    return ErrorInfo{Error::timeout, timeout_message, chunk.error().system_code,
                     chunk.error().tls_code};
  if (options->cancelled && options->cancelled())
    return ErrorInfo{Error::cancelled, "Request cancelled"};
  return chunk;
}

TimedRead::Completion TimedRead::await_resume() {
  return {RecordInput::await_resume(), options, timeout_message};
}

ResponseReader::ResponseReader(std::string_view method)
    : result(std::in_place_type<Reading>, method) {}

TimedRead ResponseReader::read(const std::shared_ptr<Connection> &connection,
                               const HttpReadOptions &options) const {
  return timed_read(connection, options, std::get<Reading>(result).deadline,
                    "Response header timed out");
}

void ResponseReader::receive(ReadBuffer &buffer, Result<Connection::ReadChunk> &&chunk) {
  if (!chunk) result.emplace<ErrorInfo>(chunk.error());
  else if (chunk->eof)
    result.emplace<ErrorInfo>(Error::protocol, "Connection closed during HTTP headers");
  else std::get<Reading>(result).incoming.receive(buffer, std::move(*chunk));
}

bool ResponseReader::needs_input(ReadBuffer &buffer, const HttpReadOptions &options) {
  if (std::holds_alternative<ErrorInfo>(result)) return false;
  const auto fail = [&](ErrorInfo error) {
    result.emplace<ErrorInfo>(std::move(error));
    return false;
  };
  auto &[head, incoming, deadline, status, version, head_only, tunnel, until_eof,
         reusable, decode] = std::get<Reading>(result);
  for (;;) {
    auto bytes = incoming.poll(buffer, options.limits.max_header_size);
    if (!bytes) return fail(bytes.error());
    if (bytes->empty()) {
      // Do not start a header timer for a complete buffered response.
      if (options.limits.header_timeout && !deadline)
        deadline = std::chrono::steady_clock::now() + *options.limits.header_timeout;
      return true;
    }
    if (auto error = parse_response_head(*bytes, head, status, version)) {
      incoming.restore(buffer);
      return fail(std::move(error));
    }
    if (!incoming.direct()) buffer.consume(bytes->size() + 2);
    reusable = keep_alive(version, head);
    const bool success = status >= 200 && status < 300;
    const bool no_body = head_only || (tunnel && success) || status_has_no_body(status);
    until_eof = !no_body && !head.chunked && !head.content_length;
    if (until_eof) reusable = false;
    const auto *head_callback = options.delivery ? options.delivery->head : nullptr;
    if (no_body || status < 200)
      incoming.keep_tail(buffer);
    if (status < 200 && status != 101) {
      head = {};
      incoming = {};
      deadline.reset();
      continue;
    }
    if (auto *delivery = options.delivery) {
      try {
        if (head_callback && *head_callback) {
          ResponseHead snapshot{status, version, head.headers, reusable};
          delivery->started = true;
          if (!(*head_callback)(snapshot)) {
            incoming.keep_tail(buffer);
            return fail({Error::cancelled,
                         "HTTP response head callback rejected the response"});
          }
        }
        delivery->started = delivery->head_accepted = true;
        if (options.deadline &&
            std::chrono::steady_clock::now() >= *options.deadline) {
          incoming.keep_tail(buffer);
          return fail({Error::timeout, "Request deadline exceeded"});
        }
      } catch (const std::exception &exception) {
        incoming.keep_tail(buffer);
        return fail({Error::internal,
                     "HTTP response head callback failed: " + std::string(exception.what())});
      } catch (...) {
        incoming.keep_tail(buffer);
        return fail({Error::internal, "HTTP response head callback failed"});
      }
    }
    if (no_body) complete({});
    return false;
  }
}

std::optional<Task<Result<std::string>>> ResponseReader::start_body(
    const std::shared_ptr<Connection> &connection, ReadBuffer &buffer,
    const HttpReadOptions &options, std::string *upload) {
  auto &[head, incoming, deadline, status, version, head_only, tunnel, until_eof,
         reusable, decode] = std::get<Reading>(result);
  const auto *encoding = options.limits.auto_decompress
      ? find_header(head.headers, "Content-Encoding") : nullptr;
  decode = encoding && !encoding->empty() && !iequals(*encoding, "identity");
  // Final error responses can also have large or slow bodies. Reuse a
  // tightly fitting upload buffer or release it before the download.
  std::string *storage = nullptr;
  if (upload && !upload->empty() && !may_replay_request(status)) {
    const auto size = head.content_length.value_or(0);
    if (!decode && !options.streaming() && !head.chunked &&
        size > std::string{}.capacity() && size <= upload->capacity() &&
        upload->capacity() - size <= std::max<std::uint64_t>(31, size / 1024)) {
      upload->clear();
      storage = upload;
    } else {
      std::string{}.swap(*upload);
    }
  }
  if (head.chunked || until_eof) {
    incoming.keep_tail(buffer);
  } else {
    // Keep small prefixes in the parser's inline storage. For larger
    // ones try to retain the head read through the awaited callback.
    const auto total = *head.content_length;
    if (options.awaited() && incoming.direct() &&
        (!total || incoming.tail(buffer).size() <= std::string{}.capacity() || !incoming.retain()))
      incoming.keep_tail(buffer);
    if (total <= incoming.tail(buffer).size()) {
      if (decode) {
        if (options.awaited())
          return decode_buffered_async(connection, buffer, options, *encoding,
                                       static_cast<std::size_t>(total), BodySource::response,
                                       &incoming);
        auto body = decode_buffered(connection, buffer, options, *encoding,
                                    static_cast<std::size_t>(total),
                                    BodySource::response, &incoming);
        incoming.keep_tail(buffer);
        finish(std::move(body), options);
        return std::nullopt;
      }
      if (options.awaited() && total) {
        const auto count = static_cast<std::size_t>(total);
        auto pending = deliver_buffered(
            connection, options, incoming.tail(buffer).substr(0, count));
        if (pending.frame)
          return finish_buffered_awaited(std::move(pending), buffer, count, &incoming);
        incoming.consume(buffer, count);
        complete({});
      } else {
        finish(incoming.read_body(buffer, head.content_length, options, storage), options);
      }
      return std::nullopt;
    }
  }
  if (decode)
    return read_decoded_body(connection, buffer, head, options, *encoding, until_eof,
                             BodySource::response, &incoming);
  return read_body(connection, buffer, head, options, until_eof, storage, &incoming);
}

void ResponseReader::finish(Result<std::string> &&body, const HttpReadOptions &options) {
  if (!body) {
    result.emplace<ErrorInfo>(body.error());
    return;
  }
  if (std::get<Reading>(result).decode) {
    auto &headers = std::get<Reading>(result).head.headers;
    headers.erase("Content-Encoding");
    if (options.streaming()) headers.erase("Content-Length");
    else headers.set("Content-Length", std::to_string(body->size()));
  }
  complete(std::move(*body));
}

void ResponseReader::complete(std::string &&payload) {
  auto &state = std::get<Reading>(result);
  auto headers = std::move(state.head.headers);
  auto status = state.status;
  auto version = state.version;
  auto reusable = state.reusable;
  auto &response = result.emplace<Response>();
  response.version = version;
  response.status = status;
  response.keep_alive = reusable;
  response.body = std::move(payload);
  response.headers = std::move(headers);
}

Task<ResponseResult> read_response(
    const std::shared_ptr<Connection> &connection, ReadBuffer &buffer,
    std::string_view request_method, const HttpReadOptions &options,
    std::string *upload) {
  ResponseReader reader(request_method);
  while (reader.needs_input(buffer, options)) {
    auto pending = co_await reader.read(connection, options);
    reader.receive(buffer, co_await pending);
  }
  if (reader.has_body()) {
    if (auto pending = reader.start_body(connection, buffer, options, upload)) {
      auto body = co_await std::move(*pending);
      if (!connection->on_loop_thread()) co_await resume_on(connection->runtime());
      reader.finish(std::move(body), options);
    } else if (!connection->on_loop_thread()) {
      co_await resume_on(connection->runtime());
    }
  }
  if (auto *error = std::get_if<ErrorInfo>(&reader.result)) co_return std::move(*error);
  co_return std::move(std::get<Response>(reader.result));
}

namespace {

class RequestBodySink final : public BorrowedStreamSink,
                              public std::enable_shared_from_this<RequestBodySink> {
public:
  RequestBodySink(std::shared_ptr<Connection> connection,
                  std::optional<std::uint64_t> length,
                  std::chrono::milliseconds timeout,
                  ProgressHandler on_progress, bool count_only)
      : connection_(std::move(connection)), total_(length), timeout_(timeout),
        on_progress_(std::move(on_progress)), per_write_(on_progress_ && !count_only) {
#ifdef __cpp_rtti
    request_type.store(&typeid(RequestBodySink), std::memory_order_relaxed);
#endif
  }

  Task<bool> write(std::string data) override {
    if (!connection_->on_loop_thread())
      return open() ? write_on_loop(std::move(data)) : rejected();
    const auto size = data.size();
    if (!accepts(size)) return rejected();
    if (data.empty()) return CompletedWrite::success();
    if (size > block_limit && (!total_ || connection_->secure()))
      return write_large(std::move(data), size);
#ifdef CHHTTP_HAS_TLS
    if (connection_->secure()) return write_block(data);
#endif
    if (!total_ && size <= frame_limit) return write_block(data);
    return send(data, size, !total_, &data);
  }

  std::size_t joined_size_limit() const noexcept override {
    if (!connection_->on_loop_thread() || per_write_) return 0;
    constexpr auto limit = PreparedField::limit + 2;
    if (!total_) return limit;
    return static_cast<std::size_t>(std::min<std::uint64_t>(*total_ - uploaded_, limit));
  }

  Task<bool> write_prepared(PreparedField field) override {
    if (!connection_->on_loop_thread()) return write_view(field.frame(false));
    if (!accepts(field.payload_size())) return rejected();
    return send(field.frame(!total_), field.payload_size(), false);
  }

  Task<bool> write_view(std::string_view data) override {
    if (!connection_->on_loop_thread())
      return open() ? write_on_loop(std::string(data)) : rejected();
    const auto size = data.size();
    if (!accepts(size)) return rejected();
    return write_block(data);
  }

  Task<bool> write_block(std::string_view data) {
    const auto size = data.size();
    if (total_) return send(data, size, false);
    return write_chunk(data, [this, size](std::string_view frame, bool unframed) {
      return send(frame, size, unframed);
    });
  }

  Task<bool> send(std::string_view data, std::size_t size, bool unframed,
                  std::string *owned = nullptr) {
    if ((unframed && size > block_limit) || connection_->secure()) {
      auto pending = write_blocks(*connection_, data, unframed, timeout_);
      if (pending.frame) return finish_write(std::move(pending), size);
      return completed({}, size);
    }
    WriteAwaiter probe{connection_.get(), data, timeout_};
    if (probe.probe_stream(unframed)) return completed(probe.await_resume(), size);
    if (owned && (!unframed || !probe.offset))
      return queue(std::move(*owned), size, probe.offset, unframed);
    if (unframed && probe.offset == 0) return queue(std::string(data), size, 0, true);
    return queue(probe.stream_suffix(), size, 0, false);
  }

  Task<bool> flush() override { return open() ? CompletedWrite::success() : rejected(); }

  bool open() const noexcept override {
    return open_ && connection_->open();
  }

  void close() noexcept {
    // A producer can leave a write pending, even when it throws. The
    // callback refers to request state owned by the caller of write_request.
    open_ = false;
    on_progress_ = {};
    queued_.reset();
  }

  Connection::BufferedWrite finish() {
    if (error_) return http_error(std::move(error_));
    if (!total_) return write_last_chunk(connection_, timeout_);
    if (*total_ != uploaded_)
      return http_error({Error::protocol,
                         "Streamed request body is shorter than declared Content-Length"});
    return {};
  }

  void attach_context(ErrorInfo &error) const {
    error.transfer = TransferContext{.phase = TransferPhase::request_body,
                                     .uploaded = uploaded_};
  }

private:
  static Task<bool> rejected() { co_return false; }

  bool accepts(std::size_t size) {
    if (!open()) return false;
    if (total_ && size > *total_ - uploaded_) {
      open_ = false;
      error_ = {Error::protocol,
                "Streamed request body exceeds declared Content-Length"};
      return false;
    }
    return true;
  }

  bool account(ErrorInfo error, std::size_t size) {
    if (!open_) return !error;
    if (!error) {
      uploaded_ += size;
      if (on_progress_) error = report_upload(on_progress_, {uploaded_, total_});
    }
    if (!error) return true;
    open_ = false;
    error_ = std::move(error);
    return false;
  }

  Task<bool> completed(ErrorInfo error, std::size_t size) {
    return account(std::move(error), size) ? CompletedWrite::success() : rejected();
  }

  Task<bool> finish_write(Connection::BufferedWrite pending, std::size_t size) {
    auto keep_alive = shared_from_this();
    co_return account(co_await std::move(pending), size);
  }

  Task<bool> queue(std::string data, std::size_t size, std::size_t offset, bool gather) {
    auto keep_alive = shared_from_this();
    WriteAwaiter pending{connection_.get(), data, timeout_};
    if (gather) pending.queue_chunk();
    else pending.offset = offset;
    pending.request.swap(queued_);
    auto error = co_await pending;
    if (open_) pending.request.swap(queued_);
    co_return account(std::move(error), size);
  }

  Task<bool> write_on_loop(std::string data) {
    auto keep_alive = shared_from_this();
    co_await resume_on(connection_->runtime());
    co_return co_await write(std::move(data));
  }

  Task<bool> write_large(std::string data, std::size_t size) {
    auto keep_alive = shared_from_this();
    if (total_)
      co_return account(co_await connection_->write(std::move(data), timeout_), size);
    co_return account(co_await write_stream_chunk(connection_, data, timeout_), size);
  }

  std::shared_ptr<Connection> connection_;
  std::optional<std::uint64_t> total_;
  std::chrono::milliseconds timeout_;
  ProgressHandler on_progress_;
  std::unique_ptr<io::Write> queued_;
  std::uint64_t uploaded_{0};
  ErrorInfo error_;
  std::atomic_bool open_{true};
  bool per_write_;
};

// A probe can finish, leave a partial plain TCP write or start a TLS
// operation. The continuation owns all pending bytes except for a gathered
// body, which the caller retains until the write completes.
struct HeadWrite {
  SerializedHead head;
  std::string_view tail;
  std::size_t offset = WriteAwaiter::unprobed;
  Connection::BufferedWrite transport;

  bool complete() const noexcept {
    return offset == WriteAwaiter::unprobed && !transport.frame;
  }

  WriteAwaiter queued_write(Connection *connection, std::chrono::milliseconds timeout) const {
    return {connection, head.bytes, tail, timeout, offset};
  }
};

HeadWrite start_head(Connection &connection, SerializedHead head, std::string_view tail,
                     std::chrono::milliseconds timeout, bool plain) {
  if (!plain) {
#ifdef CHHTTP_HAS_TLS
    if (!tail.empty())
      return {{}, {}, WriteAwaiter::unprobed,
              start_tls_message(connection, head.bytes, tail, timeout)};
#endif
    if (!head.storage)
      return {{}, {}, WriteAwaiter::unprobed,
              connection.start_write(head.bytes, timeout, Connection::Lifetime::transient)};
    auto transport = connection.start_write(head.bytes, timeout);
    return {std::move(head), {}, WriteAwaiter::unprobed, std::move(transport)};
  }
  WriteAwaiter probe{&connection, head.bytes, tail, timeout};
  if (probe.await_ready()) {
    if (probe.result)
      return {{}, {}, WriteAwaiter::unprobed, http_error(probe.await_resume())};
    return {};
  }
  head.retain();
  return {std::move(head), tail, probe.offset, {}};
}

// For gathered messages on a shared loop, keep the write request in the
// coroutine frame so it need not be allocated separately.
struct QueuedMessage : WriteAwaiter {
  using WriteAwaiter::WriteAwaiter;
  io::Write submission;
  bool await_suspend(std::coroutine_handle<> handle) {
    continuation = handle;
    owner = connection->shared_from_this();
    return start(&submission);
  }
};

ErrorInfo finish_upload(std::size_t size, const ProgressHandler &on_upload_progress) {
  if (size) {
    auto error = report_upload(on_upload_progress, {size, size});
    if (error) {
      error.transfer = TransferContext{.phase = TransferPhase::request_body,
                                       .uploaded = size};
      return error;
    }
  }
  return {};
}

// The caller retains the body, and this eager coroutine keeps a short
// HTTP head and the write request in its own frame through completion.
template <std::size_t Capacity, class Progress = std::nullptr_t>
Task<ErrorInfo> queue_message(Connection *connection, std::string_view head,
                              std::string_view body, std::chrono::milliseconds timeout,
                              Progress upload = nullptr) {
  std::array<char, Capacity> bytes;
  std::memcpy(bytes.data(), head.data(), head.size());
  QueuedMessage write{connection, {bytes.data(), head.size()}, body, timeout};
  if constexpr (std::is_same_v<Progress, std::nullptr_t>) {
    co_return co_await write;
  } else {
    auto error = co_await write;
    if (!error) co_return finish_upload(body.size(), upload);
    error.transfer = TransferContext{.phase = TransferPhase::request_body};
    co_return error;
  }
}

ErrorInfo producer_error(std::exception_ptr failure) {
  try {
    std::rethrow_exception(failure);
  } catch (const StreamError &exception) {
    return exception.error();
  } catch (const std::exception &exception) {
    return {Error::internal, "Streamed request producer failed: " +
                                 std::string(exception.what())};
  } catch (...) {
    return {Error::internal, "Streamed request producer failed"};
  }
}

Task<ErrorInfo> write_streamed_request(
    const std::shared_ptr<Connection> &connection, const OutgoingRequest &request,
    std::chrono::milliseconds timeout, ProgressHandler on_upload_progress) {
  auto sink = std::make_shared<RequestBodySink>(
      connection, request.stream->length, timeout,
      std::move(on_upload_progress), request.count_upload_only);
  StreamWriter writer(sink);
  std::exception_ptr failure;
  try {
    co_await request.stream->produce(writer);
  } catch (...) {
    failure = std::current_exception();
  }
  if (!connection->on_loop_thread()) co_await resume_on(connection->runtime());
  sink->close();
  auto error = failure ? producer_error(failure) : co_await sink->finish();
  if (error) sink->attach_context(error);
  co_return error;
}

Task<ErrorInfo> write_request_body(
    const std::shared_ptr<Connection> &connection, const OutgoingRequest &request,
    std::chrono::milliseconds timeout, ProgressHandler on_upload_progress) {
  if (request.stream)
    return write_streamed_request(connection, request, timeout, std::move(on_upload_progress));
  return write_body_bytes(connection, request.body, timeout, std::move(on_upload_progress));
}

Task<ErrorInfo> continue_request(
    const std::shared_ptr<Connection> &connection, const OutgoingRequest &request,
    std::chrono::milliseconds timeout, ProgressHandler on_upload_progress,
    HeadWrite pending, bool separate_body) {
  auto write_error = pending.offset == WriteAwaiter::unprobed
      ? co_await std::move(pending.transport)
      : co_await pending.queued_write(connection.get(), timeout);
  if (write_error) {
    write_error.transfer = TransferContext{
        .phase = separate_body || request.body.empty() ? TransferPhase::request_head
                                                       : TransferPhase::request_body};
    co_return write_error;
  }
  pending.head.storage.reset();
  if (separate_body)
    co_return co_await write_request_body(connection, request, timeout,
                                          std::move(on_upload_progress));
  co_return finish_upload(request.body.size(), on_upload_progress);
}

} // namespace

Connection::BufferedWrite write_request(
    const std::shared_ptr<Connection> &connection, const OutgoingRequest &request,
    std::string_view wire_target, std::chrono::milliseconds timeout,
    ProgressHandler on_upload_progress, DefaultRequestHeaders defaults) {
  if (!valid_header_name(request.method) || wire_target.empty() ||
      invalid_url_bytes(wire_target) || (request.version != 10 && request.version != 11))
    return http_error({Error::protocol, "Invalid outbound HTTP request line"});
  if (request.stream && !request.body.empty())
    return http_error({Error::invalid_argument,
                              "Configure either a buffered or streamed request body"});
  const bool streaming = request.stream != nullptr;
  const bool chunked = streaming && !request.stream->length;
  if (chunked && request.version == 10)
    return http_error({Error::invalid_argument,
                              "HTTP/1.0 streamed request bodies require a Content-Length"});

  // Serialize overrides instead of copying the field set. The client may
  // lend its immutable defaults until this head has been serialized.
  const auto &headers = defaults.fields && request.headers.empty()
      ? *defaults.fields : request.headers;
  const auto *extra = request.headers.empty() ? nullptr : defaults.fields;
  const auto contains = [&](std::string_view name) {
    return (!headers.empty() && find_header(headers, name)) ||
           (extra && find_header(*extra, name));
  };
  LengthDigits generated_length;
  std::array<HeadOverride, 5> overrides;
  std::size_t override_count = 0;
  std::array<std::string_view, 2> omitted;
  std::size_t omitted_count = 0;
  std::array<char, 264> host;
  std::string fallback;
  if (defaults.url) {
    constexpr HeadOverride::Name host_name{"Host"};
    overrides[override_count++] = {host_name, defaults.url->authority(host, fallback)};
#ifdef CHHTTP_HAS_COMPRESSION
    if (defaults.auto_decompress && !contains("Accept-Encoding")) {
      constexpr HeadOverride::Name encoding_name{"Accept-Encoding"};
      overrides[override_count++] = {encoding_name, accepted_encodings};
      // Replacing Host on a redirect would move it behind Accept-Encoding.
      if (defaults.redirected) std::swap(overrides[0], overrides[1]);
    }
#endif
  }
  if (chunked) {
    omitted[omitted_count++] = "Content-Length";
    overrides[override_count++] = HeadOverride::line("Transfer-Encoding: chunked\r\n");
  } else {
    omitted[omitted_count++] = "Transfer-Encoding";
    const auto length = streaming ? *request.stream->length : request.body.size();
    overrides[override_count++] = content_length_field(generated_length, length);
  }
  if (!contains("Connection"))
    overrides[override_count++] = connection_field(request.keep_alive);
  if (!contains("User-Agent"))
    overrides[override_count++] = HeadOverride::line("User-Agent: chhttp/0.4\r\n");
  // A body that will be coalesced with the head is accounted for here so the
  // serialized message is allocated once.
  constexpr std::size_t coalesce_limit = 64 * 1024;
  const bool separate_body = streaming || request.body.size() > coalesce_limit;
  const bool on_loop = connection->on_loop_thread();
  const bool plain = on_loop && !connection->secure();
  const bool gather = on_loop && !separate_body && request.body.size() >= 1024;
  const auto body = separate_body || gather ? std::string_view{} : std::string_view(request.body);
  std::array<char, 512> scratch;
  const auto render = [&](const auto &fields) {
    return serialize_head({request.method, " ", wire_target,
                           request.version == 10 ? " HTTP/1.0" : " HTTP/1.1"}, fields,
                          std::span(overrides.data(), override_count),
                          std::span(omitted.data(), omitted_count), body,
                          on_loop ? std::span<char>(scratch) : std::span<char>{});
  };
  // Mixed sets retain caller order, followed by each missing default.
  // The client takes the owning path for larger or duplicate default sets.
  const auto mixed = [&]() -> Result<SerializedHead> {
    std::array<const Headers::value_type *, DefaultRequestHeaders::merge_limit> fields;
    if (headers.size() > fields.size() || extra->size() > fields.size() - headers.size())
      return ErrorInfo{Error::internal, "Too many borrowed request headers"};
    std::size_t count = 0;
    for (const auto &field : headers) fields[count++] = &field;
    for (const auto &field : *extra)
      if (!headers.contains(field.first)) fields[count++] = &field;
    return render(std::span(fields.data(), count) |
                  std::views::transform([](const auto *field) -> const auto & { return *field; }));
  };
  auto output = extra ? mixed() : render(headers);
  if (!output) return http_error(output.error());
  const auto tail = gather ? std::string_view(request.body) : std::string_view{};
  constexpr std::size_t inline_request_head = 192;
  if (plain && tail.size() >= WriteAwaiter::chunk_threshold &&
      output->bytes.size() <= inline_request_head && !connection->sole_socket())
    return queue_message<inline_request_head>(
        connection.get(), output->bytes, tail, timeout, std::move(on_upload_progress));
  auto pending = start_head(*connection, std::move(*output), tail, timeout, plain);
  if (pending.complete()) {
    // Once the header is on the wire, retain only the active body writer.
    if (separate_body)
      return write_request_body(connection, request, timeout, std::move(on_upload_progress));
    if (auto error = finish_upload(request.body.size(), on_upload_progress))
      return http_error(std::move(error));
    return {};
  }
  return continue_request(connection, request, timeout, std::move(on_upload_progress),
                          std::move(pending), separate_body);
}

namespace {

// Substitute overrides while emitting the caller's field set, mirroring
// Headers::set/erase without copying the headers.
Result<SerializedHead> build_response_head(
    const Request &request, const Response &response, bool chunked,
    std::optional<std::uint64_t> content_length, std::string_view body,
    std::span<char> scratch) {
  if ((response.version != 10 && response.version != 11) ||
      response.status < 100 || response.status > 999)
    return ErrorInfo{Error::protocol, "Invalid outbound HTTP response line"};
  const bool keep = request.keep_alive && response.keep_alive;
  LengthDigits generated_length;
  std::array<HeadOverride, 4> overrides;
  std::size_t override_count = 0;
  std::array<std::string_view, 2> omitted;
  std::size_t omitted_count = 0;
  if (response.headers.empty() || !find_header(response.headers, "Server"))
    overrides[override_count++] = HeadOverride::line("Server: chhttp/0.4\r\n");
  overrides[override_count++] = connection_field(keep);
  if ((response.status >= 100 && response.status < 200) ||
      response.status == 204) {
    omitted[omitted_count++] = "Content-Length";
    omitted[omitted_count++] = "Transfer-Encoding";
  } else if (response.status == 205) {
    omitted[omitted_count++] = "Transfer-Encoding";
    overrides[override_count++] = HeadOverride::line("Content-Length: 0\r\n");
  } else if (chunked) {
    omitted[omitted_count++] = "Content-Length";
    overrides[override_count++] = HeadOverride::line("Transfer-Encoding: chunked\r\n");
  } else if (content_length) {
    omitted[omitted_count++] = "Transfer-Encoding";
    overrides[override_count++] = content_length_field(generated_length, *content_length);
  } else {
    omitted[omitted_count++] = "Transfer-Encoding";
    omitted[omitted_count++] = "Content-Length";
  }
  const char status[]{static_cast<char>('0' + response.status / 100),
                      static_cast<char>('0' + (response.status / 10) % 10),
                      static_cast<char>('0' + response.status % 10)};
  return serialize_head({response.version == 10 ? "HTTP/1.0 " : "HTTP/1.1 ",
                         {status, sizeof(status)}, " ", status_reason_view(response.status)},
                        response.headers,
                        std::span(overrides.data(), override_count),
                        std::span(omitted.data(), omitted_count), body, scratch);
}

Task<ErrorInfo> continue_response(
    const std::shared_ptr<Connection> &connection, HeadWrite pending,
    std::string_view body, std::chrono::milliseconds timeout) {
  auto error = pending.offset == WriteAwaiter::unprobed
      ? co_await std::move(pending.transport)
      : co_await pending.queued_write(connection.get(), timeout);
  if (error || body.empty()) co_return error;
  pending.head.storage.reset();
  co_return co_await write_body_bytes(connection, body, timeout);
}

Connection::BufferedWrite start_response(
    const std::shared_ptr<Connection> &connection, const Request &request,
    const Response &response, bool chunked, std::optional<std::uint64_t> content_length,
    std::string_view body, std::chrono::milliseconds timeout) {
  const bool on_loop = connection->on_loop_thread();
  const bool plain = on_loop && !connection->secure();
  std::string_view prefix, tail;
  if (body.size() <= 64 * 1024 || (plain && body.size() <= response_block(*connection))) {
    // Plain TCP gathers both ranges. TLS joins the first record on the loop.
    if (on_loop && body.size() >= 1024) tail = body;
    else prefix = body;
    body = {};
  }
  std::array<char, 512> scratch;
  auto output = build_response_head(request, response, chunked, content_length, prefix,
                                    on_loop ? std::span<char>(scratch) : std::span<char>{});
  if (!output) return http_error(output.error());
  constexpr std::size_t inline_response_head = 144;
  if (plain && tail.size() >= WriteAwaiter::chunk_threshold &&
      output->bytes.size() <= inline_response_head && !connection->sole_socket())
    return queue_message<inline_response_head>(connection.get(), output->bytes, tail, timeout);
  auto pending = start_head(*connection, std::move(*output), tail, timeout, plain);
  if (pending.complete()) {
    if (body.empty()) return {};
    return write_body_bytes(connection, body, timeout);
  }
  return continue_response(connection, std::move(pending), body, timeout);
}

} // namespace

Connection::BufferedWrite write_response_head(
    const std::shared_ptr<Connection> &connection, const Request &request,
    const Response &response, bool chunked, std::optional<std::uint64_t> content_length,
    std::chrono::milliseconds timeout) {
  return start_response(connection, request, response, chunked, content_length, {}, timeout);
}

Connection::BufferedWrite write_response(
    const std::shared_ptr<Connection> &connection, const Request &request,
    const Response &response, std::chrono::milliseconds timeout) {
  return write_response_payload(connection, request, response, response.body, timeout);
}

Connection::BufferedWrite write_response_payload(
    const std::shared_ptr<Connection> &connection, const Request &request,
    const Response &response, std::string_view payload, std::chrono::milliseconds timeout) {
  const bool omit = iequals(request.method, "HEAD") || status_has_no_body(response.status);
  return start_response(connection, request, response, false, payload.size(),
                        omit ? std::string_view{} : payload, timeout);
}

// The caller limits blocks to 64 KiB, at most five hexadecimal digits.
unsigned char chunk_prefix(std::array<char, 7> &header, std::size_t size) {
  auto end = std::to_chars(header.data(), header.data() + 5, size, 16).ptr;
  *end++ = '\r';
  *end++ = '\n';
  return static_cast<unsigned char>(end - header.data());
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

#ifdef CHHTTP_HAS_TLS
Connection::BufferedWrite start_tls_chunk(Connection &connection, std::string_view data,
                                           std::chrono::milliseconds timeout) {
  std::array<char, 7> head;
  const auto length = chunk_prefix(head, data.size());
  // Only the first and final records need framing. Send whole intervening
  // records directly from the producer's storage, with one final flush.
  std::array<char, tls_record_size + 2> record;
  std::memcpy(record.data(), head.data(), length);
  const auto first = std::min(tls_record_size - length, data.size());
  std::memcpy(record.data() + length, data.data(), first);
  data.remove_prefix(first);
  std::size_t used = length + first;
  if (!data.empty()) {
    auto pending = connection.stage_tls_record({record.data(), used}, timeout);
    const auto remainder = [&](Connection::BufferedWrite write) {
      std::string tail;
      tail.reserve(data.size() + 2);
      tail.append(data).append("\r\n");
      return continue_tls_message(connection, std::move(write), std::move(tail), timeout);
    };
    if (pending.frame) return remainder(std::move(pending));
    const auto bulk = data.size() - data.size() % tls_record_size;
    if (bulk) {
      auto middle = connection.stage_tls_record(data.substr(0, bulk), timeout);
      data.remove_prefix(bulk);
      if (middle.frame) return remainder(std::move(middle));
    }
    used = data.size();
    if (used) std::memcpy(record.data(), data.data(), used);
  }
  record[used++] = '\r';
  record[used++] = '\n';
  return connection.start_write({record.data(), used}, timeout, Connection::Lifetime::transient);
}

#endif

// A transient producer view may not survive the first suspension. Consume
// ready blocks in place, then keep only the remaining wire bytes. For an
// already owned write the caller retains its buffer through completion.
template <bool Transient>
Task<ErrorInfo> write_stream_blocks(Connection *connection, std::string_view data,
                                    bool chunked, std::chrono::milliseconds timeout) {
  std::unique_ptr<io::Write> request;
  std::string suffix;
  std::chrono::steady_clock::time_point deadline;
  if (chunked) deadline = std::chrono::steady_clock::now() + std::max(timeout, 1ms);
  while (!data.empty()) {
    if (chunked) {
      timeout = std::chrono::ceil<std::chrono::milliseconds>(
          deadline - std::chrono::steady_clock::now());
      if (timeout <= 0ms)
        co_return ErrorInfo{Error::timeout, "Chunk write timed out"};
    }
    const auto block = data.substr(0, BorrowedStreamSink::block_limit);
    data.remove_prefix(block.size());
    if constexpr (!Transient) {
      if (!connection->on_loop_thread()) {
        if (auto error = co_await connection->write(make_chunk_frame(block), timeout))
          co_return error;
        continue;
      }
    }
#ifdef CHHTTP_HAS_TLS
    if (connection->secure()) {
      auto pending = chunked
          ? start_tls_chunk(*connection, block, timeout)
          : connection->start_write(block, timeout, Connection::Lifetime::transient);
      if (!pending.frame) continue;
      if constexpr (Transient) {
        if (suffix.empty() && !data.empty()) {
          suffix.assign(data);
          data = suffix;
        }
      }
      if (auto error = co_await std::move(pending)) co_return error;
      continue;
    }
#endif
    WriteAwaiter write{connection, block, timeout};
    // Owned blocks can queue their original ranges at the probed offset.
    // A transient source must first save its unsent bytes across suspension.
    if (write.probe_stream(true)) {
      if (auto error = write.await_resume()) co_return error;
      continue;
    }
    if (Transient && suffix.empty()) {
      // Keep one owned string containing the first short write's suffix
      // followed by the not-yet-framed blocks.
      suffix = write.stream_suffix(data);
      const auto first = suffix.size() - data.size();
      write.data = std::string_view(suffix).substr(0, first);
      write.offset = 0;
      write.framing.chunk_header_size = 0;
      data = std::string_view(suffix).substr(first);
    }
    write.request = std::move(request);
    if (auto error = co_await write) co_return error;
    request = std::move(write.request);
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
  return write_stream_blocks<false>(connection.get(), data, true, timeout);
}

Connection::BufferedWrite BorrowedStreamSink::write_blocks(
    Connection &connection, std::string_view data, bool chunked,
    std::chrono::milliseconds timeout) {
#ifdef CHHTTP_HAS_TLS
  if (data.size() <= block_limit) {
    if (chunked) return start_tls_chunk(connection, data, timeout);
    return connection.start_write(data, timeout, Connection::Lifetime::transient);
  }
#endif
  return write_stream_blocks<true>(&connection, data, chunked, timeout);
}

void WriteAwaiter::queue_chunk() {
  framing.chunk_header_size = chunk_prefix(framing.chunk_header, data.size());
  offset = 0;
}

std::string_view PreparedField::frame(bool chunked) const {
  auto *first = data;
  auto *last = data + size;
  if (chunked && size) {
    std::array<char, 7> header;
    const auto length = chunk_prefix(header, size);
    first -= length;
    std::memcpy(first, header.data(), length);
    *last++ = '\r';
    *last++ = '\n';
  }
  if (quoted) {
    const std::string_view quote = chunked ? "1\r\n\"\r\n" : "\"";
    first -= quote.size();
    std::memcpy(first, quote.data(), quote.size());
    std::memcpy(last, quote.data(), quote.size());
    last += quote.size();
  }
  return {first, static_cast<std::size_t>(last - first)};
}

void frame_stream_chunk(std::string &data) {
  // The producer already owns this buffer. Reuse its allocation when both
  // the hexadecimal prefix and trailing CRLF fit in its remaining capacity.
  if (data.capacity() - data.size() >= 5) {
    std::array<char, 7> header;
    const std::size_t length = chunk_prefix(header, data.size());
    if (length + 2 <= data.capacity() - data.size()) {
      data.insert(0, header.data(), length);
      data.append("\r\n");
      return;
    }
  }
  data = make_chunk_frame(data);
}

Task<ErrorInfo> write_stream_chunk(const std::shared_ptr<Connection> &connection,
                                   std::string &data,
                                   std::chrono::milliseconds timeout) {
  if (!data.empty() && data.size() <= 64 * 1024) {
    frame_stream_chunk(data);
    return connection->write(std::move(data), std::max(timeout, 1ms));
  }
  return write_chunk(connection, data, timeout);
}

static Task<ErrorInfo> queue_last_chunk(Connection *connection, std::string_view remaining,
                                        std::chrono::milliseconds timeout) {
  co_return co_await WriteAwaiter{connection, remaining, timeout, true};
}

Connection::BufferedWrite write_last_chunk(
    const std::shared_ptr<Connection> &connection,
    std::chrono::milliseconds timeout) {
  constexpr std::string_view last = "0\r\n\r\n";
  if (!connection->on_loop_thread() || connection->secure())
    return connection->start_write(last, timeout);
  WriteAwaiter probe{connection.get(), last, timeout};
  if (probe.await_ready()) {
    if (probe.result) return http_error(probe.await_resume());
    return {};
  }
  return queue_last_chunk(connection.get(), last.substr(probe.offset), timeout);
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

static Result<SerializedHead> websocket_upgrade_head(
    const Request &request, std::string_view subprotocol) {
  const auto *key = find_header(request.headers, "Sec-WebSocket-Key");
  if (!key) return ErrorInfo{Error::websocket_handshake, "Invalid Sec-WebSocket-Key"};
  auto decoded = base64_decode(*key);
  if (!decoded || decoded->size() != 16)
    return ErrorInfo{Error::websocket_handshake, "Invalid Sec-WebSocket-Key"};

  const auto accept = websocket_accept(*key);
  constexpr HeadOverride::Name accept_name{"Sec-WebSocket-Accept"};
  constexpr HeadOverride::Name protocol_name{"Sec-WebSocket-Protocol"};
  const HeadOverride fields[] = {
      HeadOverride::line("Upgrade: websocket\r\n"),
      HeadOverride::line("Connection: Upgrade\r\n"),
      {accept_name, accept}, {protocol_name, subprotocol}};
  return serialize_head({"HTTP/1.1 101 Switching Protocols"}, {},
                        {fields, subprotocol.empty() ? 3u : 4u});
}

Task<ErrorInfo> websocket_server_handshake(
    const std::shared_ptr<Connection> &connection, const Request &request,
    std::string_view subprotocol, std::chrono::milliseconds timeout) {
  auto response = websocket_upgrade_head(request, subprotocol);
  if (!response) co_return response.error();
  co_return co_await connection->start_write(response->bytes, timeout);
}

std::shared_ptr<WebSocket::Channel> make_websocket_channel(
    std::shared_ptr<Connection> connection, ReadBuffer buffered,
    bool client_side, std::string subprotocol,
    std::chrono::milliseconds timeout) {
  return std::make_shared<TcpWebSocketChannel>(
      std::move(connection), std::move(buffered), client_side,
      std::move(subprotocol), timeout);
}

Task<Result<std::shared_ptr<WebSocket>>> websocket_client_connect(
    std::shared_ptr<Runtime> runtime, std::string url, Headers headers,
    ClientOptions options) {
  auto parsed = parse_url(url);
  if (!parsed) co_return parsed.error();
  if (!parsed->websocket)
    co_return ErrorInfo{Error::invalid_url, "WebSocket URL must use ws or wss"};
  // Start on the owning loop. Awaiting an already completed connect task
  // otherwise continues on the caller's thread, where TCP and TLS setup fail.
  co_await resume_on(runtime);
  std::shared_ptr<Connection> connection;
  {
    auto connected = co_await Connection::connect(
        runtime, parsed->host, parsed->port, options.connect_timeout);
    if (!connected) co_return connected.error();
    connection = std::move(*connected);
  }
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
  // Release the upgrade request before waiting for the response.
  {
    OutgoingRequest request;
    auto target = std::move(parsed->target);
    request.headers = std::move(headers);
    request.headers.set("Host", parsed->authority());
    request.headers.set("Upgrade", "websocket");
    request.headers.set("Connection", "Upgrade");
    request.headers.set("Sec-WebSocket-Version", "13");
    request.headers.set("Sec-WebSocket-Key", key);
    auto written = co_await write_request(connection, request, target,
                                          options.write_timeout);
    if (written) {
      connection->close();
      co_return written;
    }
  }
  ReadBuffer buffered;
  const HttpReadLimits limits{.max_body_size = options.max_response_body_size,
                              .read_timeout = options.read_timeout};
  auto response = co_await read_response(connection, buffered, "GET", {.limits = limits});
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
