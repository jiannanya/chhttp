#include "detail.hpp"
#include "byte_scan.hpp"

#ifdef CHHTTP_HAS_CRYPTO
#include <openssl/evp.h>
#include <openssl/sha.h>
#endif

#ifdef CHHTTP_HAS_COMPRESSION
#include <brotli/decode.h>
#include <brotli/encode.h>
#include <zlib.h>
#include <zstd.h>
#endif

#if defined(__aarch64__) && defined(__ARM_NEON)
#include <arm_neon.h>
#endif

#include <array>
#include <bit>
#include <charconv>
#include <fstream>
#include <iomanip>
#include <limits>
#include <stdexcept>

namespace chhttp {

namespace detail {
namespace {
#if defined(__aarch64__) && defined(__ARM_NEON)
inline bool same_ascii_block(const char *lhs, const char *rhs) noexcept {
  const auto a = vld1_u8(reinterpret_cast<const std::uint8_t *>(lhs));
  const auto b = vld1_u8(reinterpret_cast<const std::uint8_t *>(rhs));
  // Ignore bit 5 only in lanes containing an ASCII letter. For
  // punctuation and non-ASCII bytes, every bit must match.
  const auto upper = vand_u8(a, vdup_n_u8(0xdf));
  const auto other = vcgt_u8(vsub_u8(upper, vdup_n_u8('A')), vdup_n_u8('Z' - 'A'));
  const auto diff = vand_u8(veor_u8(a, b), vorr_u8(other, vdup_n_u8(0xdf)));
  return vget_lane_u64(vreinterpret_u64_u8(diff), 0) == 0;
}
#endif

inline bool same_ascii(const char *lhs, const char *rhs, std::size_t n) noexcept {
#if defined(__aarch64__) && defined(__ARM_NEON)
  if (n >= 8) {
    for (;;) {
      if (!same_ascii_block(lhs, rhs)) return false;
      if (n == 8) return true;
      // Overlap the last block so both loads stay within the view.
      if (n <= 16) return same_ascii_block(lhs + n - 8, rhs + n - 8);
      lhs += 8;
      rhs += 8;
      n -= 8;
    }
  }
#endif
  for (std::size_t index = 0; index < n; ++index) {
    const auto left = static_cast<unsigned char>(lhs[index]);
    const auto right = static_cast<unsigned char>(rhs[index]);
    if (left == right) continue;
    // A case-only mismatch differs by bit 5 and must still be a letter:
    // punctuation such as '[' and '{' must never compare equal.
    if ((left ^ right) != 0x20) return false;
    const auto folded = static_cast<unsigned char>(left | 0x20);
    if (folded < 'a' || folded > 'z') return false;
  }
  return true;
}

} // namespace

bool iequals(std::string_view lhs, std::string_view rhs) noexcept {
  return lhs.size() == rhs.size() && same_ascii(lhs.data(), rhs.data(), lhs.size());
}

bool istarts_with(std::string_view value, std::string_view prefix) noexcept {
  return prefix.size() <= value.size() && same_ascii(value.data(), prefix.data(), prefix.size());
}

template <bool Value = false, class Iterator>
static inline auto find_field(Iterator first, Iterator last, std::string_view name) {
  // Skip fields of a different length before touching their contents.
  const auto same_length = [&](const auto &field) {
    return field.first.size() == name.size();
  };
  for (auto it = std::find_if(first, last, same_length); it != last;
       it = std::find_if(it + 1, last, same_length)) {
    if (same_ascii(it->first.data(), name.data(), name.size())) {
      if constexpr (Value) return &it->second;
      else return it;
    }
  }
  if constexpr (Value) return static_cast<const std::string *>(nullptr);
  else return last;
}

static inline const std::string *lookup(const Headers &headers,
                                        std::string_view name) noexcept {
  return find_field<true>(headers.begin(), headers.end(), name);
}

const std::string *find_header(const Headers &headers,
                               std::string_view name) noexcept {
  return lookup(headers, name);
}

} // namespace detail

Headers::Headers(std::initializer_list<value_type> values) : values_(values) {}

void Headers::add(std::string name, std::string value) {
  values_.emplace_back(std::move(name), std::move(value));
}

void Headers::set(std::string name, std::string value) {
  erase(name);
  add(std::move(name), std::move(value));
}

bool Headers::erase(std::string_view name) {
  const auto first = detail::find_field(begin(), end(), name);
  if (first == end()) return false;
  if (first + 1 == end()) {
    values_.pop_back();
    return true;
  }
  // name can alias a key or value in this vector. A matching key
  // is an equivalent search term and survives the compaction.
  auto key = std::move(first->first);
  auto out = first;
  for (auto it = first + 1; it != end(); ++it)
    if (!detail::iequals(it->first, key)) *out++ = std::move(*it);
  values_.erase(out, end());
  return true;
}

void Headers::reserve(std::size_t count) { values_.reserve(count); }

bool Headers::contains(std::string_view name) const {
  return detail::lookup(*this, name) != nullptr;
}

std::string Headers::get(std::string_view name, std::string_view fallback) const {
  if (const auto *value = detail::lookup(*this, name)) return *value;
  if (fallback.empty()) return {};
  return std::string(fallback);
}

namespace {

// Keep the scratch array off the much more common missing-field path.
#if defined(__aarch64__) && (defined(__GNUC__) || defined(__clang__))
[[gnu::noinline]]
#endif
std::vector<std::string> copy_values(Headers::const_iterator it,
                                     Headers::const_iterator last,
                                     std::string_view name) {
  std::array<const std::string *, 8> matches;
  std::size_t count = 0;
  do {
    matches[count++] = &it->second;
    it = detail::find_field(it + 1, last, name);
  } while (it != last && count != matches.size());
  std::vector<std::string> result;
  result.reserve(count);
  for (std::size_t i = 0; i < count; ++i) result.push_back(*matches[i]);
  for (; it != last; ++it) {
    if (detail::iequals(it->first, name)) result.push_back(it->second);
  }
  return result;
}

} // namespace

std::vector<std::string> Headers::get_all(std::string_view name) const {
  auto first = detail::find_field(begin(), end(), name);
  if (first == end()) return {};
  return copy_values(first, end(), name);
}

bool Request::has_header(std::string_view name) const {
  return headers.contains(name);
}

std::string Request::get_header(std::string_view name,
                                std::string_view fallback) const {
  return headers.get(name, fallback);
}

bool Request::has_param(std::string_view name) const {
  return std::ranges::any_of(query, [&](const auto &item) {
    return item.first == name;
  });
}

std::string Request::get_param(std::string_view name,
                               std::string_view fallback) const {
  const auto found = std::ranges::find_if(query, [&](const auto &item) {
    return item.first == name;
  });
  return found == query.end() ? std::string(fallback) : found->second;
}

void Request::set_stream_body(
    StreamHandler handler,
    std::optional<std::uint64_t> content_length) {
  std::string{}.swap(body);
  body_stream = std::move(handler);
  body_stream_length = content_length;
}

bool Request::is_streaming_body() const noexcept {
  return static_cast<bool>(body_stream);
}

namespace {
Task<bool> failed_stream_operation(std::exception_ptr error = {}) {
  if (error) std::rethrow_exception(error);
  co_return false;
}
} // namespace

Task<bool> StreamWriter::write(std::string_view data) {
  try {
    if (!sink_) return failed_stream_operation();
    if (!data.empty()) {
      if (auto *sink = detail::BorrowedStreamSink::get(sink_.get()))
        return sink->write_view(data);
    }
    // Sink takes ownership before returning its eager task. Forward that task
    // without allocating another coroutine for each producer write.
    return sink_->write(std::string(data));
  } catch (...) {
    // Preserve delivery of synchronous sink/copy errors through Task::get/await.
    return failed_stream_operation(std::current_exception());
  }
}

Task<bool> StreamWriter::write(std::span<const std::byte> data) {
  const auto *ptr = reinterpret_cast<const char *>(data.data());
  return write(std::string_view(ptr, data.size()));
}

Task<bool> StreamWriter::flush() {
  try {
    if (!sink_) return failed_stream_operation();
    return sink_->flush();
  } catch (...) {
    return failed_stream_operation(std::current_exception());
  }
}

bool StreamWriter::open() const noexcept { return sink_ && sink_->open(); }

// Internal writers have already produced an owning string. Their enclosing
// task captures exceptions from a synchronous sink.
Task<bool> StreamWriter::write_owned(std::string data) {
  if (!sink_) return failed_stream_operation();
  return sink_->write(std::move(data));
}

void Response::set_header(std::string name, std::string value) {
  headers.set(std::move(name), std::move(value));
}

void Response::set_content(std::string value, std::string_view content_type) {
  body = std::move(value);
  file_path_.reset();
  stream_handler_ = {};
  headers.set("Content-Type", std::string(content_type));
}

void Response::set_redirect(std::string location, int redirect_status) {
  status = redirect_status;
  headers.set("Location", std::move(location));
}

void Response::set_file(std::filesystem::path path,
                        std::string_view content_type) {
  file_path_ = std::move(path);
  std::string{}.swap(body);
  stream_handler_ = {};
  headers.set("Content-Type", content_type.empty() ? mime_type(*file_path_)
                                                   : std::string(content_type));
}

void Response::set_stream(std::string content_type, StreamHandler handler) {
  std::string{}.swap(body);
  file_path_.reset();
  stream_handler_ = std::move(handler);
  headers.set("Content-Type", std::move(content_type));
}

void Response::set_sse(SseHandler handler) {
  set_stream("text/event-stream; charset=utf-8",
             [handler = std::move(handler)](StreamWriter &writer)
                 -> Task<void> {
               SseWriter sse(writer);
               co_await handler(sse);
             });
  headers.set("Cache-Control", "no-cache");
  headers.set("X-Accel-Buffering", "no");
}

bool Response::is_streaming() const noexcept {
  return static_cast<bool>(stream_handler_);
}

namespace {

Task<Result<WebSocket::Message>> failed_websocket_read(std::exception_ptr error = {}) {
  if (error) std::rethrow_exception(error);
  co_return ErrorInfo{Error::websocket_closed, "WebSocket is not connected"};
}

Task<bool> send_websocket_message(WebSocket::Channel *channel,
                                  std::string_view bytes, bool binary) {
  try {
    if (!channel) return failed_stream_operation();
#ifdef __cpp_rtti
    if (auto *direct = dynamic_cast<detail::WebSocketDataChannel *>(channel))
      return direct->send_view(bytes, binary);
#endif
    // The channel owns the bytes before its task can suspend.
    return channel->send(std::string(bytes), binary);
  } catch (...) {
    return failed_stream_operation(std::current_exception());
  }
}

} // namespace

Task<Result<WebSocket::Message>> WebSocket::read() {
  try {
    if (!channel_) return failed_websocket_read();
    return channel_->read();
  } catch (...) {
    return failed_websocket_read(std::current_exception());
  }
}

Task<bool> WebSocket::send_text(std::string_view data) {
  return send_websocket_message(channel_.get(), data, false);
}

Task<bool> WebSocket::send_binary(std::span<const std::byte> data) {
  const auto *ptr = reinterpret_cast<const char *>(data.data());
  return send_websocket_message(channel_.get(), {ptr, data.size()}, true);
}

Task<void> WebSocket::ping(std::string_view data) {
  if (channel_) {
    co_await channel_->ping(std::string(data));
  }
}

Task<void> WebSocket::close(std::uint16_t code, std::string_view reason) {
  if (channel_) {
    co_await channel_->close(code, std::string(reason));
  }
}

bool WebSocket::open() const noexcept { return channel_ && channel_->open(); }

std::string WebSocket::subprotocol() const {
  return channel_ ? channel_->subprotocol() : std::string{};
}

namespace {
struct UrlByte {
  char bytes[3];
  unsigned char length;
};

// The unreserved alphabet is shared by both URL-encoding modes. A locale
// may recognise additional alphanumerics, so check it before emitting an escape.
constexpr auto url_bytes = [] {
  constexpr char hex[] = "0123456789ABCDEF";
  std::array<std::array<UrlByte, 256>, 2> modes{};
  for (auto &table : modes) {
    for (unsigned i = 0; i < table.size(); ++i)
      table[i] = {{'%', hex[i >> 4], hex[i & 15]}, 3};
    for (const unsigned char ch : std::string_view(
             "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_.~"))
      table[ch] = {{static_cast<char>(ch), 0, 0}, 1};
  }
  modes[1][' '] = {{'+', 0, 0}, 1};
  return modes;
}();

#if defined(__aarch64__) && defined(__ARM_NEON)
// Each low nibble selects the high nibbles that need no percent
// escaping. All bytes outside ASCII fall back to the locale check.
constexpr auto plain_url_bytes = [] {
  std::array<std::array<std::uint8_t, 16>, 2> masks{};
  for (unsigned mode = 0; mode != 2; ++mode) {
    for (unsigned i = 0; i < 128; ++i)
      if (url_bytes[mode][i].length == 1)
        masks[mode][i & 15] |= static_cast<std::uint8_t>(1u << (i >> 4));
  }
  return masks;
}();

uint8x16_t plain_url_mask(uint8x16_t bytes, bool space_as_plus) noexcept {
  static constexpr std::uint8_t bits[16] = {1, 2, 4, 8, 16, 32, 64, 128};
  const auto masks = vld1q_u8(plain_url_bytes[space_as_plus].data());
  const auto allowed = vqtbl1q_u8(masks, vandq_u8(bytes, vdupq_n_u8(15)));
  const auto positions = vqtbl1q_u8(vld1q_u8(bits), vshrq_n_u8(bytes, 4));
  return vtstq_u8(allowed, positions);
}
#endif

std::size_t url_encoded_size(std::string_view value, bool space_as_plus,
                             std::size_t available) {
  const auto &table = url_bytes[space_as_plus];
  auto tail = value;
#if defined(__aarch64__) && defined(__ARM_NEON)
  if (tail.size() >= 16 && table[static_cast<unsigned char>(tail.front())].length == 1) {
    do {
      const auto bytes = vld1q_u8(reinterpret_cast<const std::uint8_t *>(tail.data()));
      if (!vminvq_u8(plain_url_mask(bytes, space_as_plus))) break;
      tail.remove_prefix(16);
    } while (tail.size() >= 16);
  }
#endif
  std::size_t escapes = 0;
  for (const unsigned char ch : tail)
    escapes += table[ch].length == 3 && !std::isalnum(ch);
  if (value.size() > available || escapes > (available - value.size()) / 2)
    throw std::length_error("Encoded URL exceeds the string size limit");
  return value.size() + 2 * escapes;
}

char *write_url_encoded(char *out, std::string_view value, bool space_as_plus) {
  const auto &table = url_bytes[space_as_plus];
  for (const unsigned char ch : value) {
    const auto &code = table[ch];
    if (code.length == 1) *out++ = code.bytes[0];
    else if (std::isalnum(ch)) *out++ = static_cast<char>(ch);
    else {
      std::memcpy(out, code.bytes, 3);
      out += 3;
    }
  }
  return out;
}

// The cached prefix often contains short, mixed fields. Use the plain
// run up to the first escape there. On the exact-size pass through long
// fields only test whole blocks, just as in url_encoded_size.
template <bool Cached = false>
char *write_query_field(char *out, std::string_view value) {
#if defined(__aarch64__) && defined(__ARM_NEON)
  while (value.size() >= 16) {
    const auto bytes = vld1q_u8(reinterpret_cast<const std::uint8_t *>(value.data()));
    const auto plain = plain_url_mask(bytes, true);
    unsigned count = 16;
    if constexpr (Cached) {
      static constexpr std::uint8_t lanes[16]{
          0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15};
      const auto index = vminvq_u8(vorrq_u8(plain, vld1q_u8(lanes)));
      if (index < 8) break;
      count = std::min<unsigned>(index, 16);
    } else if (!vminvq_u8(plain)) {
      break;
    }
    // Encoding never shrinks the input. Any bytes stored past the plain
    // run fit and are overwritten by the scalar encoder.
    const auto plus = vbslq_u8(vceqq_u8(bytes, vdupq_n_u8(' ')), vdupq_n_u8('+'), bytes);
    vst1q_u8(reinterpret_cast<std::uint8_t *>(out), plus);
    out += count;
    value.remove_prefix(count);
    if (count != 16) break;
  }
#endif
  return write_url_encoded(out, value, true);
}

void write_percent_triplets(char *out, std::string_view value) {
#if defined(__aarch64__) && defined(__ARM_NEON)
  const auto hex = vld1q_u8(reinterpret_cast<const std::uint8_t *>("0123456789ABCDEF"));
  while (value.size() >= 16) {
    const auto bytes = vld1q_u8(reinterpret_cast<const std::uint8_t *>(value.data()));
    const uint8x16x3_t triplets{{vdupq_n_u8('%'), vqtbl1q_u8(hex, vshrq_n_u8(bytes, 4)),
                                 vqtbl1q_u8(hex, vandq_u8(bytes, vdupq_n_u8(15)))}};
    vst3q_u8(reinterpret_cast<std::uint8_t *>(out), triplets);
    value.remove_prefix(16);
    out += 48;
  }
#endif
  for (const unsigned char ch : value) {
    std::memcpy(out, url_bytes[0][ch].bytes, 3);
    out += 3;
  }
}
} // namespace

std::string url_encode(std::string_view value, bool space_as_plus) {
  if (value.empty()) return {};
  if (value.size() <= 8) {
    const auto &table = url_bytes[space_as_plus];
    if (value.size() == 1) {
      const auto ch = static_cast<unsigned char>(value.front());
      const auto &code = table[ch];
      if (code.length == 1) return std::string(1, code.bytes[0]);
      if (std::isalnum(ch)) return std::string(1, static_cast<char>(ch));
      return std::string(code.bytes, 3);
    }
    // Each store writes a whole entry. The next byte replaces its length
    // field, and the last store has one spare byte past the longest encoding.
    static_assert(sizeof(UrlByte) == 4);
    std::array<char, 8 * 3 + 1> buffer;
    char *end = buffer.data();
    for (const unsigned char ch : value) {
      const auto &code = table[ch];
      std::memcpy(end, &code, sizeof(code));
      if (code.length == 3 && std::isalnum(ch)) *end++ = static_cast<char>(ch);
      else end += code.length;
    }
    return std::string(buffer.data(), static_cast<std::size_t>(end - buffer.data()));
  }
  std::string output;
  const auto size = url_encoded_size(value, space_as_plus, output.max_size());
  if (size == value.size()) {
    output.assign(value);
    if (space_as_plus) std::replace(output.begin(), output.end(), ' ', '+');
  } else {
    output.resize(size);
    if ((size - value.size()) / 2 == value.size()) {
      // Every input byte expanded to a percent triplet in the size pass.
      write_percent_triplets(output.data(), value);
    } else {
      write_url_encoded(output.data(), value, space_as_plus);
    }
  }
  return output;
}

namespace {
// Decoding never grows the input. The caller supplies a buffer at least as
// large as the encoded bytes and uses the advanced pointer as the new end.
const char *decode_url_escapes(std::string_view value, bool plus_as_space,
                               char *&out) {
  const char *input = value.data();
  const char *const end = input + value.size();
  while (input != end) {
    const char ch = *input++;
    if (ch == '%') {
      if (end - input < 2) return "Truncated percent escape";
      const int high = detail::hex_values[static_cast<unsigned char>(input[0])];
      const int low = detail::hex_values[static_cast<unsigned char>(input[1])];
      if ((high | low) > 15) return "Invalid percent escape";
      *out++ = static_cast<char>((high << 4) | low);
      input += 2;
    } else {
      *out++ = plus_as_space && ch == '+' ? ' ' : ch;
    }
  }
  return nullptr;
}

bool decode_query_field(std::string_view value, std::string &output,
                        bool escaped) {
  std::array<char, 64> buffer;
  if (escaped && value.size() <= buffer.size()) {
    auto *end = buffer.data();
    if (decode_url_escapes(value, true, end)) return false;
    value = {buffer.data(), static_cast<std::size_t>(end - buffer.data())};
    escaped = false;
  }
  // Reserve the known bound explicitly to avoid geometric growth when a
  // field is just larger than the inline string storage.
  if (value.size() > output.capacity()) output.reserve(value.size());
  if (!escaped) {
    output.assign(value);
    return true;
  }
  output.resize(value.size());
  auto *end = output.data();
  if (decode_url_escapes(value, true, end)) return false;
  output.resize(static_cast<std::size_t>(end - output.data()));
  return true;
}
// Walk short fields once, recording which side of the first equals sign
// requires decoding. Plain queries omit escape tracking entirely.
template <bool Decode>
void append_short_query_fields(Params &result, std::string_view query) {
  std::size_t start = 0, equal = std::string_view::npos;
  bool encoded_key = false, encoded_value = false;
  for (std::size_t i = 0; i <= query.size(); ++i) {
    const char ch = i == query.size() ? '&' : query[i];
    if (ch == '&') {
      if (i != start) {
        const auto key = query.substr(start, std::min(equal, i) - start);
        const auto value = equal < i ? query.substr(equal + 1, i - equal - 1)
                                     : std::string_view{};
        if (Decode && (encoded_key || encoded_value)) {
          auto &[decoded_key, decoded_value] = result.emplace_back();
          if (!decode_query_field(key, decoded_key, encoded_key) ||
              !decode_query_field(value, decoded_value, encoded_value))
            result.pop_back();
        } else {
          result.emplace_back(key, value);
        }
      }
      start = i + 1;
      equal = std::string_view::npos;
      encoded_key = encoded_value = false;
    } else if (ch == '=' && equal == std::string_view::npos) {
      equal = i;
    } else if (Decode && (ch == '%' || ch == '+')) {
      if (equal == std::string_view::npos) encoded_key = true;
      else encoded_value = true;
    }
  }
}
} // namespace

Result<std::string> url_decode(std::string_view value, bool plus_as_space) {
  if (value.find('%') == std::string_view::npos) {
    const auto plus = plus_as_space ? value.find('+') : std::string_view::npos;
    if (plus == std::string_view::npos) return std::string(value);
    std::string output(value);
    std::replace(output.data() + plus, output.data() + output.size(), '+', ' ');
    return output;
  }
  std::array<char, 64> buffer;
  if (value.size() <= buffer.size()) {
    auto *end = buffer.data();
    if (const auto *error = decode_url_escapes(value, plus_as_space, end))
      return ErrorInfo{Error::invalid_url, error};
    return std::string(buffer.data(), static_cast<std::size_t>(end - buffer.data()));
  }
  std::string output(value.size(), '\0');
  auto *end = output.data();
  if (const auto *error = decode_url_escapes(value, plus_as_space, end))
    return ErrorInfo{Error::invalid_url, error};
  output.resize(static_cast<std::size_t>(end - output.data()));
  return output;
}

Params parse_query(std::string_view query) {
  Params result;
  if (!query.empty() && query.front() == '?') query.remove_prefix(1);
  if (query.empty()) return result;
  if (query.size() <= 32) {
    unsigned escapes = 0, fields = 1;
    for (const char ch : query) {
      fields += ch == '&';
      escapes |= ch == '%' || ch == '+';
    }
    result.reserve(fields);
    if (fields == 1 && !escapes) {
      const auto equal = query.find('=');
      const auto value = equal == std::string_view::npos ? std::string_view{}
                                                        : query.substr(equal + 1);
      result.emplace_back(query.substr(0, equal), value);
    } else if (escapes) {
      append_short_query_fields<true>(result, query);
    } else {
      append_short_query_fields<false>(result, query);
    }
    return result;
  }
  // Keep one cursor for the next escape, skipping whole runs of plain fields.
#if defined(__aarch64__) && defined(__ARM_NEON)
  auto next_escape = detail::find_byte_pair<'%', '+'>(query);
#else
  // Let libc select its optimized search for the initial, potentially long
  // plain span. Later scans stop at the next escape of either kind.
  auto next_escape = std::min(query.find('%'), query.find('+'));
#endif
  const auto advance_escape = [&](std::size_t from) {
    const auto rest = query.substr(from);
    const auto offset = detail::find_byte_pair<'%', '+'>(rest);
    next_escape = offset == std::string_view::npos ? offset : from + offset;
  };
  // Reuse the first separator for both capacity and parsing. A single-field
  // query needs no separator count.
  auto end = query.find('&');
  if (end == std::string_view::npos) {
    result.reserve(1);
  } else {
    const auto rest = query.substr(end + 1);
    result.reserve(2 + detail::count_byte<'&'>(rest));
  }
  std::size_t start = 0;
  for (;;) {
    const auto part = query.substr(start, end == std::string_view::npos
                                             ? query.size() - start
                                             : end - start);
    if (!part.empty()) {
#if defined(__aarch64__) && defined(__ARM_NEON)
      // With a single delimiter the two vector comparisons fold into one.
      const auto equal = detail::find_byte_pair<'=', '='>(part);
#else
      const auto equal = part.find('=');
#endif
      const auto key = part.substr(0, equal);
      const auto value = equal == std::string_view::npos ? std::string_view{}
                                                        : part.substr(equal + 1);
      if (next_escape >= end) {
        result.emplace_back(key, value);
      } else {
        auto &[decoded_key, decoded_value] = result.emplace_back();
        const auto key_end = start + key.size();
        const bool encoded_key = next_escape < key_end;
        if (encoded_key) advance_escape(key_end);
        const bool encoded_value = next_escape < end;
        if (!decode_query_field(key, decoded_key, encoded_key) ||
            !decode_query_field(value, decoded_value, encoded_value))
          result.pop_back();
        if (encoded_value && end != std::string_view::npos) advance_escape(end + 1);
      }
    }
    if (end == std::string_view::npos) break;
    start = end + 1;
    end = query.find('&', start);
  }
  return result;
}

std::string make_query(const Params &params) {
  std::string output;
  if (params.empty()) return output;
  // Cache complete pairs while their worst-case encoding fits. This
  // avoids scanning the same bytes twice, even for a longer query whose
  // suffix still needs an exact size pass.
  std::array<char, 768> prefix;
  auto *end = prefix.data();
  auto remaining = std::span(params);
  while (!remaining.empty()) {
    const auto space = static_cast<std::size_t>(prefix.data() + prefix.size() - end);
    const std::string_view key = remaining.front().first;
    const std::string_view value = remaining.front().second;
    if (space < 2) break;
    const auto limit = (space - 2) / 3;
    if (key.size() > limit || value.size() > limit - key.size()) break;
    if (end != prefix.data()) *end++ = '&';
    end = write_query_field<true>(end, key);
    *end++ = '=';
    end = write_query_field<true>(end, value);
    remaining = remaining.subspan(1);
  }
  const auto used = static_cast<std::size_t>(end - prefix.data());
  if (remaining.empty()) return std::string(prefix.data(), used);
  // One equals sign per pair and an ampersand before all but the first.
  const auto separators = remaining.size() - (used == 0 ? 1 : 0);
  const auto room = output.max_size() - used;
  if (remaining.size() > room || separators > room - remaining.size())
    throw std::length_error("Encoded query exceeds the string size limit");
  std::size_t size = used + remaining.size() + separators;
  for (const auto &[key, value] : remaining) {
    size += url_encoded_size(key, true, output.max_size() - size);
    size += url_encoded_size(value, true, output.max_size() - size);
  }
  output.resize(size);
  std::memcpy(output.data(), prefix.data(), used);
  char *out = output.data() + used;
  for (const auto &field : remaining) {
    if (out != output.data()) *out++ = '&';
    out = write_query_field(out, field.first);
    *out++ = '=';
    out = write_query_field(out, field.second);
  }
  return output;
}

namespace {

// Consume a complete semicolon-delimited parameter. A semicolon inside a
// quoted string is data, including when the preceding quote was escaped.
std::optional<std::string_view> next_parameter(std::string_view &remaining) {
  if (remaining.empty()) return std::nullopt;
  std::size_t end = 0;
  for (;;) {
    const auto next = detail::find_byte_pair<';', '"'>(remaining.substr(end));
    if (next == std::string_view::npos) {
      end = remaining.size();
      break;
    }
    end += next;
    if (remaining[end] == ';') break;
    ++end;
    for (;;) {
      const auto special = detail::find_byte_pair<'"', '\\'>(remaining.substr(end));
      if (special == std::string_view::npos) {
        remaining = {};
        return std::nullopt;
      }
      end += special + 1;
      if (remaining[end - 1] == '"') break;
      if (end < remaining.size()) ++end;
    }
  }
  const auto token = remaining.substr(0, end);
  remaining.remove_prefix(end + (end < remaining.size()));
  return detail::trim_whitespace(token);
}

// Unknown parameters still need quote validation, but no owned copy.
bool decode_header_parameter(std::string_view value, std::string *output) {
  value = detail::trim_whitespace(value);
  if (!value.empty() && value.front() == '"') {
    if (value.size() < 2 || value.back() != '"') return false;
    if (!output) return true;
    value.remove_prefix(1);
    value.remove_suffix(1);
    const auto first_escape = value.find('\\');
    if (first_escape != std::string_view::npos) {
      std::string decoded;
      decoded.reserve(value.size());
      decoded.append(value.substr(0, first_escape));
      for (auto index = first_escape; index < value.size(); ++index) {
        if (value[index] == '\\' && index + 1 < value.size()) ++index;
        decoded.push_back(value[index]);
      }
      *output = std::move(decoded);
      return true;
    }
  }
  if (output) *output = std::string(value);
  return true;
}

} // namespace

Result<std::string> detail::multipart_boundary_parameter(std::string_view content_type) {
  auto type = next_parameter(content_type);
  if (!type || !iequals(*type, "multipart/form-data"))
    return ErrorInfo{Error::multipart, "Content-Type is not multipart/form-data"};
  while (auto token = next_parameter(content_type)) {
    const auto equal = token->find('=');
    if (equal != std::string_view::npos &&
        iequals(trim_whitespace(token->substr(0, equal)), "boundary")) {
      std::string boundary;
      if (!decode_header_parameter(token->substr(equal + 1), &boundary))
        return ErrorInfo{Error::multipart, "Unterminated quoted parameter"};
      return boundary;
    }
  }
  return ErrorInfo{Error::multipart, "Missing multipart boundary"};
}

namespace detail {
namespace {
ErrorInfo parse_multipart_disposition(std::string_view value, MultipartPart *part,
                                      bool require_form_data) {
  // The writer's two common forms need only a single quoted-string scan.
  // Leave escapes, extensions and non-canonical spacing to the general parser.
  constexpr std::string_view prefix = "form-data; name=\"";
  constexpr std::string_view file = "; filename=\"";
  if (value.starts_with(prefix)) {
    const auto fields = value.substr(prefix.size());
    const auto end = find_byte_pair<'"', '\\'>(fields);
    if (end != std::string_view::npos && fields[end] == '"') {
      const auto rest = fields.substr(end + 1);
      if (rest.empty()) {
        if (part) part->name = std::string(fields.substr(0, end));
        return {};
      }
      if (rest.starts_with(file) && rest.size() > file.size() && rest.back() == '"') {
        const auto filename = rest.substr(file.size(), rest.size() - file.size() - 1);
        if (find_byte_pair<'"', '\\'>(filename) == std::string_view::npos) {
          if (part) part->name = std::string(fields.substr(0, end));
          if (part) part->filename = std::string(filename);
          return {};
        }
      }
    }
  }
  auto type = next_parameter(value);
  if (require_form_data && (!type || !iequals(*type, "form-data")))
    return {Error::multipart, "Unsupported multipart content disposition"};
  while (auto token = next_parameter(value)) {
    const auto equal = token->find('=');
    if (equal == std::string_view::npos) continue;
    const auto key = trim_whitespace(token->substr(0, equal));
    std::string *output = nullptr;
    if (part) {
      if (iequals(key, "name")) output = &part->name;
      else if (iequals(key, "filename")) output = &part->filename;
    }
    if (!decode_header_parameter(token->substr(equal + 1), output))
      return {Error::multipart, "Unterminated quoted parameter"};
  }
  return {};
}

// Streaming enforces one form-data disposition and an unambiguous
// content type. The buffered reader has historically been more permissive.
template <bool Strict>
ErrorInfo parse_part_head(std::string_view input, MultipartPart *part) {
  auto lf = input.find('\n');
  if (part && !input.empty() && input.size() <= 4096) {
    const auto count = lf == std::string_view::npos ? 1 :
        2 + count_byte<'\n'>(input.substr(lf + 1));
    part->headers.reserve(count);
  }
  std::size_t dispositions = 0;
  std::size_t content_types = 0;
  std::size_t cursor = 0;
  while (cursor < input.size()) {
    if (lf != std::string_view::npos && (lf == cursor || input[lf - 1] != '\r')) {
      if (Strict) return ErrorInfo{Error::multipart, "Bare LF in multipart header"};
      const auto crlf = input.find("\r\n", lf + 1);
      lf = crlf == std::string_view::npos ? crlf : crlf + 1;
    }
    const auto line_end = lf == std::string_view::npos ? input.size() : lf - 1;
    const auto line = input.substr(cursor, line_end - cursor);
    const auto colon = line.find(':');
    if (colon == std::string_view::npos)
      return ErrorInfo{Error::multipart, "Malformed multipart header"};
    const auto name = trim_whitespace(line.substr(0, colon));
    const auto value = trim_whitespace(line.substr(colon + 1));
    const bool is_disposition =
        name == "Content-Disposition" || iequals(name, "Content-Disposition");
    const bool is_type = name == "Content-Type" || iequals(name, "Content-Type");
    if ((!is_disposition && !is_type && !valid_header_name(name)) ||
        !valid_header_value(value))
      return ErrorInfo{Error::multipart, "Invalid multipart header"};
    if (part) ServerAccess::append(part->headers, name, value);
    if (is_type) {
      ++content_types;
      if (part) part->content_type = std::string(value);
    } else if (is_disposition) {
      ++dispositions;
      if (auto error = parse_multipart_disposition(value, part, Strict))
        return error;
    }
    if (lf == std::string_view::npos) break;
    cursor = lf + 1;
    lf = input.find('\n', cursor);
  }
  if (Strict && dispositions != 1)
    return ErrorInfo{Error::multipart,
                     "Multipart part requires one Content-Disposition"};
  if (Strict && content_types > 1)
    return ErrorInfo{Error::multipart,
                     "Multipart part has ambiguous Content-Type headers"};
  return {};
}

} // namespace

ErrorInfo parse_multipart_head(std::string_view fields, MultipartPart *part) {
  return parse_part_head<true>(fields, part);
}
} // namespace detail

bool detail::valid_multipart_boundary(std::string_view boundary) noexcept {
  if (boundary.empty() || boundary.size() > 70 || boundary.back() == ' ')
    return false;
  constexpr std::string_view punctuation = "'()+_,-./:=? ";
  return std::ranges::all_of(boundary, [&](unsigned char ch) {
    return (ch >= '0' && ch <= '9') || (ch >= 'A' && ch <= 'Z') ||
           (ch >= 'a' && ch <= 'z') ||
           (ch >= 128 ? std::isalnum(ch) != 0
                      : punctuation.find(static_cast<char>(ch)) != std::string_view::npos);
  });
}

// The first CR is usually the delimiter. For binary or line-oriented
// uploads, filter the remaining positions by both ends of the delimiter
// before comparing the full boundary. All loads stay inside the input.
std::size_t detail::find_multipart_delimiter(std::string_view bytes,
                                              std::string_view delimiter) noexcept {
#if defined(__aarch64__) && defined(__ARM_NEON)
  if (bytes.size() < delimiter.size()) return std::string_view::npos;
  const auto candidates = bytes.size() - delimiter.size() + 1;
  auto start = bytes.substr(0, candidates).find('\r');
  if (start == std::string_view::npos || bytes.substr(start).starts_with(delimiter))
    return start;
  ++start;
  const auto matches = [&](const std::uint8_t *p) {
    return vandq_u8(vceqq_u8(vld1q_u8(p), vdupq_n_u8('\r')),
                    vceqq_u8(vld1q_u8(p + delimiter.size() - 1),
                             vdupq_n_u8(static_cast<unsigned char>(delimiter.back()))));
  };
  while (candidates - start >= 64) {
    const auto *p = reinterpret_cast<const std::uint8_t *>(bytes.data() + start);
    const auto first = vorrq_u8(matches(p), matches(p + 16));
    const auto second = vorrq_u8(matches(p + 32), matches(p + 48));
    if (vmaxvq_u8(vorrq_u8(first, second))) break;
    start += 64;
  }
  return bytes.find(delimiter, start);
#else
  return bytes.find(delimiter);
#endif
}

// Pre-size only from complete delimiters in a bounded prefix, after validating
// the first header. A hint never determines where the parser consumes input.
std::size_t detail::multipart_reserve_hint(std::string_view bytes,
                                           std::string_view delimiter,
                                           std::size_t limit, bool events) noexcept {
  bytes = bytes.substr(0, 8192);
  limit = std::min<std::size_t>(limit, 32);
  std::size_t size = 0;
  for (std::size_t i = 0; i < limit; ++i) {
    const auto end = find_multipart_delimiter(bytes.substr(0, 1024), delimiter);
    if (end == std::string_view::npos || (i && end < 4)) break;
    const auto rest = bytes.substr(end + delimiter.size());
    const bool last = rest.starts_with("--");
    if (!last && !rest.starts_with("\r\n")) break;
    // A complete part always emits begin and end. Empty payloads can only
    // follow the header terminator (or start at offset zero for the first).
    if (events) {
      const bool has_data = i == 0 ? end != 0 : !bytes.substr(0, end).ends_with("\r\n\r\n");
      size += has_data ? 3 : 2;
    } else {
      ++size;
    }
    if (last) {
      if (!events || size == (i + 1) * 3) return size;
      break;
    }
    bytes = rest.substr(2);
  }
  // On partial input use a lower bound and keep geometric growth. Both
  // callers already have enough bytes for at least two entries.
  return std::bit_ceil(std::max<std::size_t>(size, 2));
}

Result<MultipartForm> parse_multipart(std::string_view body,
                                     std::string_view content_type,
                                     std::size_t max_parts) {
  auto boundary = detail::multipart_boundary_parameter(content_type);
  if (!boundary) return boundary.error();
  if (boundary->empty())
    return ErrorInfo{Error::multipart, "Missing multipart boundary"};
  if (!detail::valid_multipart_boundary(*boundary))
    return ErrorInfo{Error::multipart, "Invalid multipart boundary"};
  const std::string delimiter = "\r\n--" + *boundary;
  const auto marker = std::string_view(delimiter).substr(2);
  MultipartForm parts;
  auto begin = body.find(marker);
  bool closed = false;
  while (begin != std::string_view::npos) {
    begin += marker.size();
    if (body.substr(begin, 2) == "--") {
      closed = true;
      break;
    }
    if (body.substr(begin, 2) != "\r\n") {
      return ErrorInfo{Error::multipart, "Malformed multipart delimiter"};
    }
    begin += 2;
    const auto header_end = body.find("\r\n\r\n", begin);
    if (header_end == std::string_view::npos) {
      return ErrorInfo{Error::multipart, "Incomplete multipart headers"};
    }
    MultipartPart part;
    const auto fields = body.substr(begin, header_end - begin);
    if (auto error = detail::parse_part_head<false>(fields, &part)) return error;
    const auto content_begin = header_end + 4;
    const auto length = detail::find_multipart_delimiter(
        body.substr(content_begin), delimiter);
    if (length == std::string_view::npos)
      return ErrorInfo{Error::multipart, "Incomplete multipart body"};
    const auto next = content_begin + length;
    if (parts.empty() && length < 1024 && max_parts > 1 &&
        body.substr(next + delimiter.size(), 2) == "\r\n")
      parts.reserve(detail::multipart_reserve_hint(
          body.substr(next), delimiter, max_parts, false));
    part.content = std::string(body.substr(content_begin, length));
    parts.push_back(std::move(part));
    if (parts.size() > max_parts) {
      return ErrorInfo{Error::multipart, "Too many multipart parts"};
    }
    begin = next + 2;
  }
  if (!closed)
    return ErrorInfo{Error::multipart, "Multipart body has no closing delimiter"};
  return parts;
}

namespace {
// Two hexadecimal 64-bit values, preceded by the fixed boundary prefix.
using BoundaryBuffer = std::array<char, 7 + 2 * 16>;

std::string_view generate_boundary(BoundaryBuffer &buffer) {
  static thread_local std::mt19937_64 generator(std::random_device{}());
  constexpr std::string_view prefix = "chhttp-";
  std::memcpy(buffer.data(), prefix.data(), prefix.size());
  const auto end = buffer.data() + buffer.size();
  const auto first = std::to_chars(buffer.data() + prefix.size(), end, generator(), 16);
  const auto second = std::to_chars(first.ptr, end, generator(), 16);
  return {buffer.data(), static_cast<std::size_t>(second.ptr - buffer.data())};
}

constexpr std::string_view disposition = "\r\nContent-Disposition: form-data; name=\"";
constexpr std::string_view filename_prefix = "\"; filename=\"";
constexpr std::string_view parameter_end = "\"\r\n";

using PartPrefix = std::array<char, 2 + 70 + disposition.size()>;

std::string_view part_prefix(PartPrefix &storage, std::string_view boundary) {
  // The boundary has already been validated and is at most 70 bytes.
  std::memcpy(storage.data(), "--", 2);
  std::memcpy(storage.data() + 2, boundary.data(), boundary.size());
  std::memcpy(storage.data() + 2 + boundary.size(), disposition.data(), disposition.size());
  return {storage.data(), 2 + boundary.size() + disposition.size()};
}

bool custom_part_header(std::string_view name, std::string_view value) {
  return name != "Content-Type" && name != "Content-Disposition" &&
         !detail::iequals(name, "Content-Type") &&
         !detail::iequals(name, "Content-Disposition") &&
         detail::valid_header_name(name) && detail::valid_header_value(value);
}

// Include both the disposition and the empty line before the payload.
// Streamed forms can compute Content-Length without materializing headers.
std::size_t measure_multipart_head(std::size_t boundary_size,
                                   const MultipartPart &part, bool &plain_parameters) {
  std::size_t capacity = 2 + boundary_size + disposition.size() + parameter_end.size() + 2;
  const auto add_size = [&](std::size_t size) {
    if (size > std::string{}.max_size() - capacity)
      throw std::length_error("Multipart body is too large");
    capacity += size;
  };
  const auto parameter_size = [&](std::string_view value) {
    std::size_t omitted = 0;
    std::size_t escapes = 0;
    for (char ch : value) {
      omitted += ch == '\r' || ch == '\n';
      escapes += ch == '\\' || ch == '"';
    }
    plain_parameters &= (omitted | escapes) == 0;
    add_size(value.size() - omitted);
    if (escapes) add_size(escapes);
  };
  parameter_size(part.name);
  if (!part.filename.empty()) {
    add_size(filename_prefix.size());
    parameter_size(part.filename);
  }
  if (!part.content_type.empty()) {
    add_size(16);
    add_size(part.content_type.size());
  }
  for (const auto &[name, value] : part.headers) {
    if (custom_part_header(name, value)) {
      add_size(name.size());
      add_size(value.size());
      add_size(4);
    }
  }
  return capacity;
}

void append_multipart_head(std::string &body, std::string_view prefix,
                           const MultipartPart &part, bool plain_parameters) {
  // Reuse the sizing pass to copy ordinary names and filenames verbatim.
  const auto append_parameter = [&](std::string_view value) {
    if (plain_parameters) {
      if (value.size() == 1) body.push_back(value.front());
      else body.append(value);
      return;
    }
    // Process escaped parameters in bounded runs so the string size and
    // terminator are updated once per run, not once per byte.
    std::array<char, 256> escaped;
    while (!value.empty()) {
      const auto run = value.substr(0, escaped.size() / 2);
      auto *out = escaped.data();
      for (const char ch : run) {
        if (ch == '\r' || ch == '\n') continue;
        if (ch == '\\' || ch == '"') *out++ = '\\';
        *out++ = ch;
      }
      body.append(escaped.data(), static_cast<std::size_t>(out - escaped.data()));
      value.remove_prefix(run.size());
    }
  };
  body.append(prefix);
  append_parameter(part.name);
  if (!part.filename.empty()) {
    body.append(filename_prefix);
    append_parameter(part.filename);
  }
  body.append(parameter_end);
  if (!part.content_type.empty()) {
    body.append("Content-Type: ");
    body.append(part.content_type);
    body.append("\r\n");
  }
  for (const auto &[name, value] : part.headers) {
    if (custom_part_header(name, value)) {
      body.append(name);
      body.append(": ");
      body.append(value);
      body.append("\r\n");
    }
  }
  body.append("\r\n");
}

} // namespace

std::size_t detail::multipart_head_size(std::size_t boundary_size,
                                        const MultipartPart &part) {
  bool plain = true;
  return measure_multipart_head(boundary_size, part, plain);
}

void detail::format_multipart_head(std::string &output, std::string_view boundary,
                                   const MultipartPart &part) {
  bool plain = true;
  const auto length = measure_multipart_head(boundary.size(), part, plain);
  output.clear();
  output.reserve(length);
  PartPrefix storage;
  append_multipart_head(output, part_prefix(storage, boundary), part, plain);
}

std::pair<std::string, std::string>
make_multipart(const MultipartForm &parts, std::string requested) {
  BoundaryBuffer generated;
  const auto boundary = detail::valid_multipart_boundary(requested)
                            ? std::string_view(requested) : generate_boundary(generated);
  std::string body;
  std::size_t capacity = boundary.size() + 6;
  bool plain = true;
  for (const auto &part : parts) {
    const auto head = measure_multipart_head(boundary.size(), part, plain);
    if (body.max_size() - capacity < 2 || head > body.max_size() - capacity - 2 ||
        part.content.size() > body.max_size() - capacity - head - 2)
      throw std::length_error("Multipart body is too large");
    capacity += head + part.content.size() + 2;
  }
  // Reuse the same delimiter and disposition prefix for every part.
  PartPrefix storage;
  const auto prefix_view = part_prefix(storage, boundary);
  body.reserve(capacity);
  for (const auto &part : parts) {
    append_multipart_head(body, prefix_view, part, plain);
    body.append(part.content);
    body.append("\r\n");
  }
  body.append(prefix_view.substr(0, 2 + boundary.size()));
  body.append("--\r\n");
  constexpr std::string_view prefix = "multipart/form-data; boundary=";
  std::string type(prefix.size() + boundary.size(), '\0');
  std::memcpy(type.data(), prefix.data(), prefix.size());
  std::memcpy(type.data() + prefix.size(), boundary.data(), boundary.size());
  return {std::move(type), std::move(body)};
}

std::string mime_type(const std::filesystem::path &path) {
  // Lower-cased extension keys are short, so the lookup runs entirely on a stack
  // buffer and never allocates for the common static-file response.
  static const std::unordered_map<std::string_view, std::string_view> types{
      {".html", "text/html; charset=utf-8"}, {".htm", "text/html; charset=utf-8"},
      {".css", "text/css; charset=utf-8"},   {".js", "text/javascript; charset=utf-8"},
      {".json", "application/json"},        {".xml", "application/xml"},
      {".txt", "text/plain; charset=utf-8"},{".csv", "text/csv; charset=utf-8"},
      {".svg", "image/svg+xml"},            {".png", "image/png"},
      {".jpg", "image/jpeg"},               {".jpeg", "image/jpeg"},
      {".gif", "image/gif"},                {".webp", "image/webp"},
      {".ico", "image/x-icon"},             {".pdf", "application/pdf"},
      {".wasm", "application/wasm"},        {".zip", "application/zip"},
      {".gz", "application/gzip"},          {".mp3", "audio/mpeg"},
      {".mp4", "video/mp4"},                {".woff", "font/woff"},
      {".woff2", "font/woff2"}};
  constexpr std::string_view fallback = "application/octet-stream";
  const auto extension = path.extension().native();
  std::array<char, 16> key{};
  std::size_t length = 0;
  for (const auto value : extension) {
    const auto wide = static_cast<unsigned long long>(value);
    if (wide > 0x7f || length == key.size()) return std::string(fallback);
    const auto ch = static_cast<char>(wide);
    key[length++] = ch >= 'A' && ch <= 'Z' ? static_cast<char>(ch + ('a' - 'A')) : ch;
  }
  const auto found = types.find(std::string_view(key.data(), length));
  return found == types.end() ? std::string(fallback) : std::string(found->second);
}

std::string status_reason(int status) {
  return std::string(detail::status_reason_view(status));
}

namespace detail {

std::string_view status_reason_view(int status) noexcept {
  switch (status) {
  case 100: return "Continue";
  case 101: return "Switching Protocols";
  case 102: return "Processing";
  case 103: return "Early Hints";
  case 200: return "OK";
  case 201: return "Created";
  case 202: return "Accepted";
  case 203: return "Non-Authoritative Information";
  case 204: return "No Content";
  case 205: return "Reset Content";
  case 206: return "Partial Content";
  case 207: return "Multi-Status";
  case 208: return "Already Reported";
  case 226: return "IM Used";
  case 300: return "Multiple Choices";
  case 301: return "Moved Permanently";
  case 302: return "Found";
  case 303: return "See Other";
  case 304: return "Not Modified";
  case 305: return "Use Proxy";
  case 307: return "Temporary Redirect";
  case 308: return "Permanent Redirect";
  case 400: return "Bad Request";
  case 401: return "Unauthorized";
  case 402: return "Payment Required";
  case 403: return "Forbidden";
  case 404: return "Not Found";
  case 405: return "Method Not Allowed";
  case 406: return "Not Acceptable";
  case 407: return "Proxy Authentication Required";
  case 408: return "Request Timeout";
  case 409: return "Conflict";
  case 410: return "Gone";
  case 411: return "Length Required";
  case 412: return "Precondition Failed";
  case 413: return "Payload Too Large";
  case 414: return "URI Too Long";
  case 415: return "Unsupported Media Type";
  case 416: return "Range Not Satisfiable";
  case 417: return "Expectation Failed";
  case 418: return "I'm a teapot";
  case 421: return "Misdirected Request";
  case 422: return "Unprocessable Content";
  case 423: return "Locked";
  case 424: return "Failed Dependency";
  case 425: return "Too Early";
  case 426: return "Upgrade Required";
  case 428: return "Precondition Required";
  case 429: return "Too Many Requests";
  case 431: return "Request Header Fields Too Large";
  case 451: return "Unavailable For Legal Reasons";
  case 500: return "Internal Server Error";
  case 501: return "Not Implemented";
  case 502: return "Bad Gateway";
  case 503: return "Service Unavailable";
  case 504: return "Gateway Timeout";
  case 505: return "HTTP Version Not Supported";
  case 506: return "Variant Also Negotiates";
  case 507: return "Insufficient Storage";
  case 508: return "Loop Detected";
  case 510: return "Not Extended";
  case 511: return "Network Authentication Required";
  default: return "Unknown";
  }
}

} // namespace detail

Result<ContentRange> parse_content_range(std::string_view value) {
  const auto trim_ows = [](std::string_view text) {
    while (!text.empty() && (text.front() == ' ' || text.front() == '\t'))
      text.remove_prefix(1);
    while (!text.empty() && (text.back() == ' ' || text.back() == '\t'))
      text.remove_suffix(1);
    return text;
  };
  const auto parse_number = [](std::string_view text, std::uint64_t &number) {
    if (text.empty())
      return false;
    const auto parsed =
        std::from_chars(text.data(), text.data() + text.size(), number);
    return parsed.ec == std::errc{} && parsed.ptr == text.data() + text.size();
  };

  value = trim_ows(value);
  const auto space = value.find(' ');
  if (space == std::string_view::npos || space == 0)
    return ErrorInfo{Error::protocol, "Malformed Content-Range"};
  const auto unit = value.substr(0, space);
  if (!detail::valid_header_name(unit))
    return ErrorInfo{Error::protocol, "Invalid Content-Range unit"};
  auto range = value.substr(space + 1);
  if (range.empty() || range.front() == ' ' || range.front() == '\t' ||
      range.find_first_of(" \t") != std::string_view::npos)
    return ErrorInfo{Error::protocol, "Invalid Content-Range whitespace"};
  const auto slash = range.find('/');
  if (slash == std::string_view::npos || slash == 0 ||
      range.find('/', slash + 1) != std::string_view::npos)
    return ErrorInfo{Error::protocol, "Malformed Content-Range bounds"};

  ContentRange result;
  result.unit = std::string(unit);
  const auto bounds = range.substr(0, slash);
  const auto total_text = range.substr(slash + 1);
  if (total_text.empty())
    return ErrorInfo{Error::protocol, "Content-Range total is empty"};
  if (total_text != "*") {
    std::uint64_t total = 0;
    if (!parse_number(total_text, total))
      return ErrorInfo{Error::protocol, "Invalid Content-Range total"};
    result.total = total;
  }

  if (bounds == "*") {
    if (!result.total)
      return ErrorInfo{Error::protocol,
                       "Unsatisfied Content-Range requires a total"};
    return result;
  }
  const auto dash = bounds.find('-');
  if (dash == std::string_view::npos || dash == 0 ||
      dash + 1 == bounds.size() ||
      bounds.find('-', dash + 1) != std::string_view::npos)
    return ErrorInfo{Error::protocol, "Malformed Content-Range interval"};
  std::uint64_t first = 0;
  std::uint64_t last = 0;
  if (!parse_number(bounds.substr(0, dash), first) ||
      !parse_number(bounds.substr(dash + 1), last))
    return ErrorInfo{Error::protocol, "Invalid Content-Range interval"};
  if (first > last)
    return ErrorInfo{Error::protocol, "Content-Range begins after it ends"};
  if (result.total && last >= *result.total)
    return ErrorInfo{Error::protocol, "Content-Range exceeds its total"};
  result.first = first;
  result.last = last;
  return result;
}

Result<std::string> format_byte_range(std::uint64_t first,
                                      std::optional<std::uint64_t> last) {
  if (last && first > *last)
    return ErrorInfo{Error::invalid_argument,
                     "Byte range begins after it ends"};
  return "bytes=" + std::to_string(first) + "-" +
         (last ? std::to_string(*last) : std::string{});
}

Result<std::string> format_content_range(std::uint64_t first,
                                         std::uint64_t last,
                                         std::optional<std::uint64_t> total) {
  if (first > last)
    return ErrorInfo{Error::invalid_argument,
                     "Content range begins after it ends"};
  if (total && last >= *total)
    return ErrorInfo{Error::invalid_argument,
                     "Content range exceeds its total"};
  return "bytes " + std::to_string(first) + "-" + std::to_string(last) + "/" +
         (total ? std::to_string(*total) : std::string{"*"});
}

Result<void> set_byte_range(Headers &headers, std::uint64_t first,
                            std::optional<std::uint64_t> last,
                            std::string_view if_range) {
  auto range = format_byte_range(first, last);
  if (!range)
    return range.error();
  if (!if_range.empty()) {
    if (!detail::valid_header_value(if_range))
      return ErrorInfo{Error::invalid_argument,
                       "If-Range contains invalid characters"};
    if (if_range.starts_with("W/") || if_range.starts_with("w/"))
      return ErrorInfo{Error::invalid_argument,
                       "If-Range requires a strong entity tag or HTTP date"};
  }
  headers.set("Range", std::move(*range));
  if (!if_range.empty())
    headers.set("If-Range", std::string(if_range));
  else
    headers.erase("If-Range");
  return {};
}

std::string basic_auth(std::string_view username, std::string_view password) {
  return "Basic " + detail::base64_encode(std::string(username) + ":" +
                                          std::string(password));
}

std::string bearer_auth(std::string_view token) {
  return "Bearer " + std::string(token);
}

Result<DigestChallenge> parse_digest_challenge(std::string_view value) {
  while (!value.empty() &&
         std::isspace(static_cast<unsigned char>(value.front())))
    value.remove_prefix(1);
  const auto first_space = value.find(' ');
  if (first_space == std::string_view::npos ||
      !detail::iequals(value.substr(0, first_space), "Digest")) {
    return ErrorInfo{Error::protocol, "Authentication challenge is not Digest"};
  }
  value.remove_prefix(first_space + 1);
  std::unordered_map<std::string, std::string> parameters;
  std::size_t cursor = 0;
  while (cursor < value.size()) {
    while (cursor < value.size() &&
           (value[cursor] == ',' ||
            std::isspace(static_cast<unsigned char>(value[cursor]))))
      ++cursor;
    const auto key_begin = cursor;
    while (cursor < value.size() && value[cursor] != '=' &&
           value[cursor] != ',')
      ++cursor;
    if (cursor >= value.size() || value[cursor] != '=') {
      return ErrorInfo{Error::protocol, "Malformed Digest challenge"};
    }
    auto key = detail::lower(detail::trim(value.substr(key_begin,
                                                       cursor - key_begin)));
    ++cursor;
    std::string parameter;
    if (cursor < value.size() && value[cursor] == '"') {
      ++cursor;
      bool closed = false;
      while (cursor < value.size()) {
        const char ch = value[cursor++];
        if (ch == '"') {
          closed = true;
          break;
        }
        if (ch == '\\' && cursor < value.size()) parameter.push_back(value[cursor++]);
        else parameter.push_back(ch);
      }
      if (!closed)
        return ErrorInfo{Error::protocol, "Unterminated Digest parameter"};
    } else {
      const auto end = value.find(',', cursor);
      parameter = detail::trim(value.substr(
          cursor, end == std::string_view::npos ? value.size() - cursor
                                                : end - cursor));
      cursor = end == std::string_view::npos ? value.size() : end;
    }
    parameters[std::move(key)] = std::move(parameter);
  }
  DigestChallenge challenge;
  challenge.realm = parameters["realm"];
  challenge.nonce = parameters["nonce"];
  challenge.opaque = parameters["opaque"];
  if (parameters.contains("algorithm"))
    challenge.algorithm = parameters["algorithm"];
  challenge.qop = parameters["qop"];
  challenge.stale = detail::iequals(parameters["stale"], "true");
  if (challenge.realm.empty() || challenge.nonce.empty()) {
    return ErrorInfo{Error::protocol,
                     "Digest challenge is missing realm or nonce"};
  }
  return challenge;
}

Result<std::string> digest_auth(
    std::string_view method, std::string_view uri, std::string_view username,
    std::string_view password, const DigestChallenge &challenge,
    std::uint32_t nonce_count, std::string cnonce) {
#ifndef CHHTTP_HAS_CRYPTO
  (void)method;
  (void)uri;
  (void)username;
  (void)password;
  (void)challenge;
  (void)nonce_count;
  (void)cnonce;
  return ErrorInfo{Error::tls_unavailable,
                   "Digest authentication requires OpenSSL"};
#else
  auto algorithm = detail::lower(challenge.algorithm);
  bool session_algorithm = false;
  if (algorithm.ends_with("-sess")) {
    session_algorithm = true;
    algorithm.resize(algorithm.size() - 5);
  }
  const char *digest_name = nullptr;
  if (algorithm == "md5") digest_name = "MD5";
  else if (algorithm == "sha-256") digest_name = "SHA256";
  else if (algorithm == "sha-512-256") digest_name = "SHA512-256";
  else
    return ErrorInfo{Error::protocol,
                     "Unsupported Digest algorithm: " + challenge.algorithm};

  EVP_MD *digest = EVP_MD_fetch(nullptr, digest_name, nullptr);
  if (!digest)
    return ErrorInfo{Error::internal, "Unable to load Digest hash algorithm"};
  struct DigestGuard {
    EVP_MD *value;
    ~DigestGuard() { EVP_MD_free(value); }
  } guard{digest};
  const auto hash = [&](std::string_view input) -> Result<std::string> {
    EVP_MD_CTX *context = EVP_MD_CTX_new();
    if (!context)
      return ErrorInfo{Error::internal, "Unable to allocate Digest context"};
    std::array<unsigned char, EVP_MAX_MD_SIZE> output{};
    unsigned output_size = 0;
    const bool ok = EVP_DigestInit_ex(context, digest, nullptr) == 1 &&
                    EVP_DigestUpdate(context, input.data(), input.size()) == 1 &&
                    EVP_DigestFinal_ex(context, output.data(), &output_size) == 1;
    EVP_MD_CTX_free(context);
    if (!ok) return ErrorInfo{Error::internal, "Digest hash failed"};
    constexpr char hex[] = "0123456789abcdef";
    std::string encoded(output_size * 2, '\0');
    for (unsigned index = 0; index < output_size; ++index) {
      encoded[index * 2] = hex[output[index] >> 4];
      encoded[index * 2 + 1] = hex[output[index] & 0x0f];
    }
    return encoded;
  };
  if (cnonce.empty()) cnonce = detail::random_boundary();
  auto ha1 = hash(std::string(username) + ":" + challenge.realm + ":" +
                  std::string(password));
  if (!ha1) return ha1.error();
  if (session_algorithm) {
    ha1 = hash(*ha1 + ":" + challenge.nonce + ":" + cnonce);
    if (!ha1) return ha1.error();
  }
  auto ha2 = hash(std::string(method) + ":" + std::string(uri));
  if (!ha2) return ha2.error();

  std::string selected_qop;
  if (!challenge.qop.empty()) {
    for (const auto &candidate : detail::split_tokens(challenge.qop, ',')) {
      if (detail::iequals(candidate, "auth")) {
        selected_qop = "auth";
        break;
      }
    }
    if (selected_qop.empty())
      return ErrorInfo{Error::protocol,
                       "Digest qop=auth-int is not supported for streamed bodies"};
  }
  std::ostringstream nonce_stream;
  nonce_stream << std::hex << std::setw(8) << std::setfill('0') << nonce_count;
  const std::string nonce_value = nonce_stream.str();
  const std::string response_input =
      selected_qop.empty()
          ? *ha1 + ":" + challenge.nonce + ":" + *ha2
          : *ha1 + ":" + challenge.nonce + ":" + nonce_value + ":" +
                cnonce + ":" + selected_qop + ":" + *ha2;
  auto response = hash(response_input);
  if (!response) return response.error();
  const auto quote = [](std::string_view input) {
    std::string output;
    output.reserve(input.size() + 2);
    output.push_back('"');
    for (const char ch : input) {
      if (ch == '"' || ch == '\\') output.push_back('\\');
      output.push_back(ch);
    }
    output.push_back('"');
    return output;
  };
  std::string authorization =
      "Digest username=" + quote(username) + ", realm=" + quote(challenge.realm) +
      ", nonce=" + quote(challenge.nonce) + ", uri=" + quote(uri) +
      ", response=" + quote(*response) + ", algorithm=" + challenge.algorithm;
  if (!challenge.opaque.empty())
    authorization += ", opaque=" + quote(challenge.opaque);
  if (!selected_qop.empty())
    authorization += ", qop=" + selected_qop + ", nc=" + nonce_value +
                     ", cnonce=" + quote(cnonce);
  return authorization;
#endif
}

namespace {
template <bool Stream = false>
auto format_sse_fields(std::string_view data, std::string_view type,
                       std::string_view id,
                       std::optional<std::chrono::milliseconds> retry_delay,
                       std::size_t end, detail::BorrowedStreamSink *sink = nullptr) {
  // One data prefix and two trailing LFs. Each embedded LF adds one
  // more "data: " prefix. Check the total before writing any bytes.
  std::size_t capacity = 8;
  const auto maximum = std::string{}.max_size();
  const auto add = [&](std::size_t size) {
    if (size > maximum - capacity)
      throw std::length_error("SSE event is too large");
    capacity += size;
  };
  const auto newlines = end == std::string_view::npos ? 0 :
      1 + detail::count_byte<'\n'>(data.substr(end + 1));
  add(data.size());
  if (newlines > (maximum - capacity) / 6)
    throw std::length_error("SSE event is too large");
  capacity += newlines * 6;
  if (!type.empty()) { add(8); add(type.size()); }
  if (!id.empty()) { add(5); add(id.size()); }
  using Rep = std::chrono::milliseconds::rep;
  std::array<char, std::numeric_limits<Rep>::digits10 + 3> digits;
  std::string_view retry;
  if (retry_delay) {
    const auto converted = std::to_chars(digits.data(), digits.data() + digits.size(),
                                         retry_delay->count());
    retry = {digits.data(), static_cast<std::size_t>(converted.ptr - digits.data())};
    add(8);
    add(retry.size());
  }
  const auto compose = [&](char *out, bool header_only) {
    const auto copy = [&](std::string_view value) {
      if (value.empty()) return;
      std::memcpy(out, value.data(), value.size());
      out += value.size();
    };
    if (!type.empty()) {
      copy("event: ");
      copy(type);
      *out++ = '\n';
    }
    if (!id.empty()) {
      copy("id: ");
      copy(id);
      *out++ = '\n';
    }
    if (retry_delay) {
      copy("retry: ");
      copy(retry);
      *out++ = '\n';
    }
    copy("data: ");
    if (header_only) return;
    if (newlines > data.size() / 12) {
      for (const char ch : data) {
        if (ch == '\n') copy("\ndata: ");
        else *out++ = ch;
      }
      copy("\n\n");
    } else {
      std::size_t start = 0;
      while (end != std::string_view::npos) {
        copy(data.substr(start, end - start));
        copy("\ndata: ");
        start = end + 1;
        end = data.find('\n', start);
      }
      copy(data.substr(start));
      copy("\n\n");
    }
  };
  if constexpr (Stream) {
    if (capacity <= detail::PreparedField::limit) {
      return sink->generate(capacity, false, [&](char *out) { compose(out, false); });
    }
    if (!newlines && capacity <= detail::BorrowedStreamSink::event_limit) {
      std::array<char, detail::BorrowedStreamSink::event_prefix> head;
      const auto length = capacity - data.size() - 2;
      if (length <= head.size()) {
        compose(head.data(), true);
        if (auto sent = sink->try_event({head.data(), length}, data))
          return std::move(*sent);
      }
    }
  }
  // Leave a large single-line payload out of resize() so it is written once.
  const bool append_data = data.size() > 1024 && !newlines;
  std::string output(append_data ? 0 : capacity, '\0');
  if (append_data) {
    output.reserve(capacity);
    output.resize(capacity - data.size() - 2);
  }
  compose(output.data(), append_data);
  if (append_data) output.append(data).append("\n\n");
  if constexpr (Stream) return sink->write(std::move(output));
  else return output;
}

std::string format_sse_data(std::string_view data) {
  if (data.empty()) return "data: \n\n";
  const auto end = data.find('\n');
  if (end != std::string_view::npos) return format_sse_fields(data, {}, {}, {}, end);
  if (data.size() <= 1024) {
    std::string line(data.size() + 8, '\0');
    std::memcpy(line.data(), "data: ", 6);
    std::memcpy(line.data() + 6, data.data(), data.size());
    std::memcpy(line.data() + 6 + data.size(), "\n\n", 2);
    return line;
  }
  std::string line;
  if (data.size() > line.max_size() - 8)
    throw std::length_error("SSE event is too large");
  line.reserve(data.size() + 8);
  line.append("data: ").append(data).append("\n\n");
  return line;
}
} // namespace

std::string format_sse(const SseEvent &event) {
  if (event.event.empty() && event.id.empty() && !event.retry)
    return format_sse_data(event.data);
  return format_sse_fields(event.data, event.event, event.id, event.retry, event.data.find('\n'));
}

Task<bool> SseWriter::send(const SseEvent &event) {
  try {
    if (auto *sink = detail::BorrowedStreamSink::get(writer_.sink_.get()))
      return format_sse_fields<true>(event.data, event.event, event.id, event.retry,
                                      event.data.find('\n'), sink);
    if (!writer_.sink_) return failed_stream_operation();
    return writer_.sink_->write(format_sse(event));
  } catch (...) {
    return failed_stream_operation(std::current_exception());
  }
}

Task<bool> SseWriter::data(std::string_view value) {
  try {
    if (value.size() <= detail::BorrowedStreamSink::event_limit - 8) {
      if (auto *sink = detail::BorrowedStreamSink::get(writer_.sink_.get()))
        return format_sse_fields<true>(value, {}, {}, {}, value.find('\n'), sink);
    }
    if (!writer_.sink_) return failed_stream_operation();
    return writer_.sink_->write(format_sse_data(value));
  } catch (...) {
    return failed_stream_operation(std::current_exception());
  }
}

Task<bool> SseWriter::comment(std::string_view value) {
  try {
    if (value.size() <= detail::BorrowedStreamSink::event_limit - 4) {
      if (auto *sink = detail::BorrowedStreamSink::get(writer_.sink_.get())) {
        if (value.size() <= detail::PreparedField::limit - 4) {
          return sink->generate(value.size() + 4, false, [&](char *out) {
            std::memcpy(out, ": ", 2);
            if (!value.empty()) std::memcpy(out + 2, value.data(), value.size());
            std::memcpy(out + 2 + value.size(), "\n\n", 2);
          });
        }
        if (auto sent = sink->try_event(": ", value)) return std::move(*sent);
      }
    }
    std::string line;
    if (value.size() > line.max_size() - 4)
      throw std::length_error("SSE comment is too large");
    line.reserve(value.size() + 4);
    line.append(": ").append(value).append("\n\n");
    return writer_.write_owned(std::move(line));
  } catch (...) {
    return failed_stream_operation(std::current_exception());
  }
}

} // namespace chhttp

namespace chhttp::detail {

std::string lower(std::string_view value) {
  std::string output(value);
  std::ranges::transform(output, output.begin(), [](unsigned char ch) {
    return static_cast<char>(ch >= 'A' && ch <= 'Z' ? ch + ('a' - 'A') : ch);
  });
  return output;
}

std::string_view trim_whitespace(std::string_view value) noexcept {
  const auto whitespace = [](unsigned char ch) {
    return ch == ' ' || (ch >= '\t' && ch <= '\r') || (ch >= 128 && std::isspace(ch));
  };
  while (!value.empty() && whitespace(value.front())) value.remove_prefix(1);
  while (!value.empty() && whitespace(value.back())) value.remove_suffix(1);
  return value;
}

std::string trim(std::string_view value) {
  return std::string(trim_whitespace(value));
}

std::vector<std::string> split_tokens(std::string_view value, char separator) {
  std::vector<std::string> result;
  std::size_t start = 0;
  while (start <= value.size()) {
    const auto end = value.find(separator, start);
    auto part = trim(value.substr(start, end == std::string_view::npos
                                            ? value.size() - start
                                            : end - start));
    if (!part.empty()) result.push_back(std::move(part));
    if (end == std::string_view::npos) break;
    start = end + 1;
  }
  return result;
}

std::string random_boundary() {
  BoundaryBuffer generated;
  return std::string(generate_boundary(generated));
}

namespace {
std::size_t url_scheme_end(std::string_view value) noexcept {
  const auto alpha = [](char ch) { return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z'); };
  if (value.empty() || !alpha(value.front())) return std::string_view::npos;
  const auto colon = value.find(':');
  if (colon == std::string_view::npos) return std::string_view::npos;
  for (char ch : value.substr(1, colon - 1))
    if (!alpha(ch) && !(ch >= '0' && ch <= '9') && ch != '+' && ch != '-' && ch != '.')
      return std::string_view::npos;
  return colon;
}

// RFC 3986 section 5.2.4. Empty path segments are significant; a token splitter
// cannot perform this operation without changing repeated/trailing slashes.
std::string remove_dot_segments(std::string_view path) {
  std::string output;
  output.reserve(path.size());
  const auto pop = [&] {
    const auto slash = output.rfind('/');
    output.resize(slash == std::string::npos ? 0 : slash);
  };
  while (!path.empty()) {
    if (path.starts_with("../")) path.remove_prefix(3);
    else if (path.starts_with("./")) path.remove_prefix(2);
    else if (path.starts_with("/./")) path.remove_prefix(2);
    else if (path == "/.") path = "/";
    else if (path.starts_with("/../")) { path.remove_prefix(3); pop(); }
    else if (path == "/..") { path = "/"; pop(); }
    else if (path == "." || path == "..") path = {};
    else {
      const auto next = path.find('/', path.front() == '/' ? 1 : 0);
      const auto count = next == std::string_view::npos ? path.size() : next;
      output.append(path.substr(0, count));
      path.remove_prefix(count);
    }
  }
  return output;
}

// Skip all slashes before the first possible "/." match. Searching for
// the dot first also lets paths without dots finish in one byte scan.
bool contains_slash_dot(std::string_view path) noexcept {
  const auto dot = path.find('.', 1);
  return dot != std::string_view::npos && path.find("/.", dot - 1) != std::string_view::npos;
}

std::string resolve_target(std::string_view base_target, std::string_view reference,
                           std::string *owned = nullptr) {
  if (reference.empty()) return std::string(base_target);
  if (reference.front() == '?') {
    std::string target(base_target.substr(0, base_target.find('?')));
    target.append(reference);
    return target;
  }

  const auto query = reference.find('?');
  const auto path = reference.substr(0, query);
  std::string target;
  if (path.front() == '/') {
    if (!contains_slash_dot(path)) {
      if (owned) {
        // Fragment removal may have shortened the view of the owned target.
        if (owned->size() != reference.size()) owned->resize(reference.size());
        return std::move(*owned);
      }
      return std::string(reference);
    }
    target = remove_dot_segments(path);
  } else {
    const auto base_path = base_target.substr(0, base_target.find('?'));
    target.assign(base_path.substr(0, base_path.rfind('/') + 1));
    target.append(path);
    if (contains_slash_dot(target)) target = remove_dot_segments(target);
  }
  if (query != std::string_view::npos) target.append(reference.substr(query));
  return target;
}

Result<ParsedUrl> relative_url(const ParsedUrl &base, std::string_view reference,
                               std::string *owned = nullptr) {
  reference = reference.substr(0, reference.find('#'));
  if (reference.starts_with("//"))
    return parse_url(std::string(base.scheme()).append(":").append(reference));
  auto target = resolve_target(base.target, reference, owned);
  if (invalid_url_bytes(target))
    return ErrorInfo{Error::invalid_url, "URL contains whitespace or control characters"};
  // A bracket inside a bracketed host can change meaning when serialized.
  // Reparse its wire form to preserve the canonical authority checks.
  if (base.host.starts_with('[')) return parse_url(base.origin() + target);
  return ParsedUrl{base, std::move(target)};
}

Result<ParsedUrl> absolute_url(std::string_view complete, std::size_t colon) {
  if (invalid_url_bytes(complete))
    return ErrorInfo{Error::invalid_url, "URL contains whitespace or control characters"};
  // Retain the existing diagnostics for malformed or unsupported schemes
  // whose first colon is followed by a later "://" separator.
  const auto scheme_end = complete.substr(colon).starts_with("://")
                              ? colon : complete.find("://", colon);
  if (scheme_end == std::string::npos || scheme_end == 0)
    return ErrorInfo{Error::invalid_url, "Malformed URL scheme"};
  ParsedUrl result;
  // Only four schemes are accepted. Store the transport and protocol
  // flags and materialize the canonical spelling when serializing a URL.
  const auto scheme = complete.substr(0, scheme_end);
  if (iequals(scheme, "https")) {
    result.secure = true;
  } else if (iequals(scheme, "http")) {
    result.secure = false;
  } else if (iequals(scheme, "wss")) {
    result.websocket = result.secure = true;
  } else if (iequals(scheme, "ws")) {
    result.websocket = true;
  } else {
    return ErrorInfo{Error::invalid_url, "Unsupported URL scheme: " + lower(scheme)};
  }
  const auto authority_begin = scheme_end + 3;
  // Find the authority boundary and reject userinfo in the same pass.
  std::size_t target_begin = authority_begin;
  while (target_begin < complete.size()) {
    const char ch = complete[target_begin];
    if (ch == '/' || ch == '?' || ch == '#' || ch == '@') break;
    ++target_begin;
  }
  const auto authority = complete.substr(authority_begin, target_begin - authority_begin);
  if (authority.empty() || (target_begin < complete.size() && complete[target_begin] == '@'))
    return ErrorInfo{Error::invalid_url, "URL has an invalid authority"};
  std::string_view port_text;
  if (authority.front() == '[') {
    const auto bracket = authority.find(']');
    if (bracket == std::string_view::npos || bracket == 1)
      return ErrorInfo{Error::invalid_url, "Malformed IPv6 URL host"};
    result.host = std::string(authority.substr(1, bracket - 1));
    if (bracket + 1 < authority.size()) {
      if (authority[bracket + 1] != ':')
        return ErrorInfo{Error::invalid_url, "Malformed URL authority"};
      port_text = authority.substr(bracket + 2);
    }
  } else {
    const auto colon = authority.rfind(':');
    if (colon != std::string_view::npos) {
      if (authority.find(':') != colon)
        return ErrorInfo{Error::invalid_url, "IPv6 URL hosts must use brackets"};
      result.host = std::string(authority.substr(0, colon));
      port_text = authority.substr(colon + 1);
    } else {
      result.host = std::string(authority);
    }
  }
  if (result.host.empty()) return ErrorInfo{Error::invalid_url, "URL has no host"};
  if (!port_text.empty()) {
    unsigned value = 0;
    const auto conversion = std::from_chars(port_text.data(),
                                            port_text.data() + port_text.size(), value);
    if (conversion.ec != std::errc{} ||
        conversion.ptr != port_text.data() + port_text.size() ||
        value > 65535 || value == 0) {
      return ErrorInfo{Error::invalid_url, "Invalid URL port"};
    }
    result.port = static_cast<std::uint16_t>(value);
  } else if (!authority.empty() && authority.back() == ':') {
    return ErrorInfo{Error::invalid_url, "URL port is empty"};
  } else {
    result.port = result.secure ? 443 : 80;
  }
  if (target_begin < complete.size() && complete[target_begin] != '#') {
    const auto fragment = complete.find('#', target_begin);
    result.target = complete.substr(target_begin, fragment == std::string::npos
                                                      ? std::string::npos
                                                      : fragment - target_begin);
  }
  if (result.target.empty()) result.target = "/";
  if (result.target.front() == '?') result.target.insert(result.target.begin(), '/');
  return result;
}

Result<ParsedUrl> resolve_from_base(std::string_view input, const ParsedUrl &base,
                                   std::string *owned) {
  if (const auto colon = url_scheme_end(input); colon != std::string_view::npos)
    return absolute_url(input, colon);
  if (base.host.starts_with('[')) return parse_url(input, base.origin() + base.target);
  return relative_url(base, input, owned);
}

} // namespace

Result<ParsedUrl> parse_url(std::string_view input, std::string_view base) {
  const auto colon = input.starts_with("https://") ? 5u
                     : input.starts_with("http://") ? 4u
                                                   : url_scheme_end(input);
  if (colon == std::string_view::npos) {
    if (base.empty()) return ErrorInfo{Error::invalid_url, "URL has no scheme"};
    auto parsed = parse_url(base);
    if (!parsed) return parsed.error();
    return relative_url(*parsed, input);
  }
  return absolute_url(input, colon);
}

Result<ParsedUrl> parse_url_from_base(std::string_view input, const ParsedUrl &base) {
  return resolve_from_base(input, base, nullptr);
}

Result<ParsedUrl> parse_owned_url_from_base(std::string input, const ParsedUrl &base) {
  return resolve_from_base(input, base, &input);
}

namespace {

// Render host and optional port directly into either the wire scratch
// buffer or the owning string used by redirects and proxies.
template <bool Borrow = false>
std::string_view format_authority(const ParsedUrl &url, std::string &storage,
                                  std::string_view scheme = {}, std::span<char> scratch = {}) {
  const bool bracketed = url.host.find(':') != std::string::npos;
  const bool default_port = url.port == (url.secure ? 443 : 80);
  if (Borrow && !bracketed && default_port) return url.host;
  const auto capacity = (scheme.empty() ? 0 : scheme.size() + 3) + url.host.size() +
                        (bracketed ? 2 : 0) + (default_port ? 0 : 6);
  const bool owning = !Borrow || capacity > scratch.size();
  if (owning) {
    storage.resize(capacity);
    scratch = storage;
  }
  auto *out = scratch.data();
  const auto append = [&](std::string_view bytes) {
    std::memcpy(out, bytes.data(), bytes.size());
    out += bytes.size();
  };
  if (!scheme.empty()) {
    append(scheme);
    append("://");
  }
  if (bracketed) *out++ = '[';
  append(url.host);
  if (bracketed) *out++ = ']';
  if (!default_port) {
    *out++ = ':';
    out = std::to_chars(out, out + 5, url.port).ptr;
  }
  const auto size = static_cast<std::size_t>(out - scratch.data());
  if (owning) {
    storage.resize(size);
    return storage;
  }
  return {scratch.data(), size};
}

} // namespace

std::string_view ParsedUrl::authority(std::span<char> scratch,
                                      std::string &fallback) const {
  return format_authority<true>(*this, fallback, {}, scratch);
}

std::string ParsedUrl::authority() const {
  std::string value;
  format_authority(*this, value);
  return value;
}

std::string ParsedUrl::origin() const {
  std::string value;
  format_authority(*this, value, scheme());
  return value;
}

bool valid_header_name(std::string_view value) noexcept {
  if (value.empty()) return false;
  for (const char ch : value)
    if (!token_characters[static_cast<unsigned char>(ch)]) return false;
  return true;
}

bool valid_header_value(std::string_view value) noexcept {
#if defined(__aarch64__) && defined(__ARM_NEON)
  if (value.size() >= 16) {
    const auto *end = value.data() + value.size() - 16;
    auto invalid = invalid_value_bytes(end);
    for (const char *p = value.data(); p < end; p += 16)
      invalid = vorrq_u8(invalid, invalid_value_bytes(p));
    return !vmaxvq_u8(invalid);
  }
#endif
  unsigned invalid = 0;
  for (const unsigned char ch : value)
    invalid |= (ch < 0x20 && ch != '\t') || ch == 0x7f;
  return invalid == 0;
}

bool header_value_has_token(std::string_view value,
                            std::string_view token) noexcept {
  for (;;) {
    const auto comma = value.find(',');
    auto candidate = value.substr(0, comma);
    while (!candidate.empty() &&
           (candidate.front() == ' ' || candidate.front() == '\t'))
      candidate.remove_prefix(1);
    while (!candidate.empty() &&
           (candidate.back() == ' ' || candidate.back() == '\t'))
      candidate.remove_suffix(1);
    if (!candidate.empty() && iequals(candidate, token)) return true;
    if (comma == std::string_view::npos) break;
    value.remove_prefix(comma + 1);
  }
  return false;
}

bool has_token(const Headers &headers, std::string_view name,
               std::string_view token) {
  for (const auto &[key, value] : headers) {
    if (iequals(key, name) && header_value_has_token(value, token)) return true;
  }
  return false;
}

void base64_encode_blocks(std::string_view value, char *output) noexcept {
  constexpr auto lanes = base64_batch_triples;
  const auto blocks = value.size() / (3 * lanes) * lanes;
#if defined(__aarch64__) && defined(__ARM_NEON)
  if (blocks) {
    const auto table = vld1q_u8_x4(
        reinterpret_cast<const std::uint8_t *>(base64_alphabet.data()));
    const auto sextet_mask = vdupq_n_u8(63);
    const auto encode_block = [&](std::size_t block) {
      const auto input = vld3q_u8(
          reinterpret_cast<const std::uint8_t *>(value.data() + block * 3));
      const auto a = input.val[0], b = input.val[1], c = input.val[2];
      uint8x16x4_t encoded;
      encoded.val[0] = vqtbl4q_u8(table, vshrq_n_u8(a, 2));
      encoded.val[1] = vqtbl4q_u8(table, vandq_u8(sextet_mask,
          vsliq_n_u8(vshrq_n_u8(b, 4), a, 4)));
      encoded.val[2] = vqtbl4q_u8(table, vandq_u8(sextet_mask,
          vsliq_n_u8(vshrq_n_u8(c, 6), b, 2)));
      encoded.val[3] = vqtbl4q_u8(table, vandq_u8(sextet_mask, c));
      vst4q_u8(reinterpret_cast<std::uint8_t *>(output + block * 4), encoded);
    };
    for (std::size_t block = 0; block < blocks; block += lanes)
      encode_block(block);
    if (blocks * 3 == value.size()) return;
    // For two or more trailing triples, overlap the last block instead of switching
    // to scalar lookups. The final load and store end at the exact bounds.
    const auto groups = value.size() / 3;
    if (groups - blocks >= 2) {
      encode_block(groups - lanes);
      return;
    }
  } else if (value.size() >= 24) {
    // A half-width load is enough for 8 to 15 groups.
    const auto table = vld1q_u8_x4(
        reinterpret_cast<const std::uint8_t *>(base64_alphabet.data()));
    const auto half = [&](std::size_t block) {
      const auto input = vld3_u8(
          reinterpret_cast<const std::uint8_t *>(value.data() + block * 3));
      const auto a = input.val[0], b = input.val[1], c = input.val[2];
      const auto mask = vdup_n_u8(63);
      uint8x8x4_t encoded;
      encoded.val[0] = vqtbl4_u8(table, vshr_n_u8(a, 2));
      encoded.val[1] = vqtbl4_u8(table, vand_u8(mask, vsli_n_u8(vshr_n_u8(b, 4), a, 4)));
      encoded.val[2] = vqtbl4_u8(table, vand_u8(mask, vsli_n_u8(vshr_n_u8(c, 6), b, 2)));
      encoded.val[3] = vqtbl4_u8(table, vand_u8(mask, c));
      vst4_u8(reinterpret_cast<std::uint8_t *>(output + block * 4), encoded);
    };
    half(0);
    if (value.size() > 24) half(value.size() / 3 - 8);
    return;
  }
#else
  // Arithmetic translation lets the compiler vectorize independent triples
  // without indexed loads from the alphabet.
  const auto encode = [](unsigned char sextet) -> char {
    unsigned char ch = sextet + 'A';
    if (sextet >= 26) ch = sextet + ('a' - 26);
    if (sextet >= 52) ch = sextet + ('0' - 52);
    if (sextet == 62) ch = '+';
    if (sextet == 63) ch = '/';
    return static_cast<char>(ch);
  };
  for (std::size_t block = 0; block < blocks; ++block) {
    const auto a = static_cast<unsigned char>(value[block * 3]);
    const auto b = static_cast<unsigned char>(value[block * 3 + 1]);
    const auto c = static_cast<unsigned char>(value[block * 3 + 2]);
    output[block * 4] = encode(a >> 2);
    output[block * 4 + 1] = encode(((a & 3) << 4) | (b >> 4));
    output[block * 4 + 2] = encode(((b & 15) << 2) | (c >> 6));
    output[block * 4 + 3] = encode(c & 63);
  }
#endif
  output += blocks * 4;
  value.remove_prefix(blocks * 3);
  for (std::size_t offset = 0; offset < value.size(); offset += 3) {
    base64_encode_triple(value.data() + offset, output);
    output += 4;
  }
}

std::string base64_encode(std::string_view value) {
  const auto groups = value.size() / 3 + (value.size() % 3 != 0);
  if (groups > std::string{}.max_size() / 4)
    throw std::length_error("Base64 output exceeds the string size limit");
  std::string output(groups * 4, '\0');
  const auto complete = value.size() - value.size() % 3;
  base64_encode_blocks(value.substr(0, complete), output.data());
  if (complete != value.size()) {
    std::array<char, 3> tail{};
    std::memcpy(tail.data(), value.data() + complete, value.size() - complete);
    base64_encode_triple(tail.data(), output.data() + complete / 3 * 4);
    output.back() = '=';
    if (value.size() - complete == 1) output[output.size() - 2] = '=';
  }
  return output;
}

namespace {
constexpr auto base64_decode_table = [] {
  std::array<unsigned char, 256> table{};
  table.fill(0xff);
  for (std::size_t i = 0; i < base64_alphabet.size(); ++i)
    table[static_cast<unsigned char>(base64_alphabet[i])] = static_cast<unsigned char>(i);
  return table;
}();

#if defined(__aarch64__) && defined(__ARM_NEON)
// Write one unpadded triple and return the OR of its sextets. Bit 7 marks
// a non-alphabet byte. A short input can check several quartets together.
unsigned decode_base64_triple(const char *bytes, char *out) noexcept {
  const auto *input = reinterpret_cast<const unsigned char *>(bytes);
  const auto a = base64_decode_table[input[0]], b = base64_decode_table[input[1]];
  const auto c = base64_decode_table[input[2]], d = base64_decode_table[input[3]];
  out[0] = static_cast<char>((a << 2) | (b >> 4));
  out[1] = static_cast<char>((b << 4) | (c >> 2));
  out[2] = static_cast<char>((c << 6) | d);
  return a | b | c | d;
}

Result<std::string> decode_base64_blocks(std::string_view value);

// A nonempty short input ends in exactly one complete or padded quartet.
// Invalid inputs fall through to the scalar validator for the original error.
template <std::size_t Size = 0>
Result<std::string> decode_short_base64(std::string_view value) {
  const auto size = Size ? Size : value.size();
  char bytes[(Size ? Size : 64) / 4 * 3];
  const auto last = size - 4;
  unsigned flags = 0;
  for (std::size_t i = 0; i < last; i += 4)
    flags |= decode_base64_triple(value.data() + i, bytes + i / 4 * 3);
  const auto *tail = value.data() + last;
  char *out = bytes + last / 4 * 3;
  const auto count = size / 4 * 3;
  if (tail[3] != '=') {
    flags |= decode_base64_triple(tail, out);
    if (flags < 64) return std::string(bytes, count);
  } else {
    const auto a = base64_decode_table[static_cast<unsigned char>(tail[0])];
    const auto b = base64_decode_table[static_cast<unsigned char>(tail[1])];
    flags |= a | b;
    out[0] = static_cast<char>((a << 2) | (b >> 4));
    if (tail[2] == '=') {
      if (flags < 64) return std::string(bytes, count - 2);
    } else {
      const auto c = base64_decode_table[static_cast<unsigned char>(tail[2])];
      out[1] = static_cast<char>((b << 4) | (c >> 2));
      if ((flags | c) < 64) return std::string(bytes, count - 1);
    }
  }
  return decode_base64_blocks(value);
}

#endif

Result<std::string> decode_base64_blocks(std::string_view value) {
  const auto &decode = base64_decode_table;
  std::string output(value.size() / 4 * 3, '\0');
  char *out = output.data();
  std::size_t offset = 0;
#if defined(__aarch64__) && defined(__ARM_NEON)
  if (value.size() >= 64) {
    const auto bulk_size = value.size() - (value.back() == '=' ? 4 : 0);
    // Two independent lookups cover ASCII '+' through 'z'. A bad byte
    // leaves a zero and the scalar path reports its precise error.
    constexpr unsigned first = '+';
    constexpr unsigned second = first + 64;
    // Bit 7 marks a valid sextet. Shift/insert discards it from the result.
    static constexpr auto alphabet = [] {
      std::array<std::uint8_t, 80> table{};
      for (std::size_t i = 0; i < base64_alphabet.size(); ++i)
        table[base64_alphabet[i] - first] = static_cast<std::uint8_t>(0x80 | i);
      return table;
    }();
    const auto low = vld1q_u8_x4(alphabet.data());
    const auto high = vld1q_u8(alphabet.data() + 64);
    const auto lookup = [&](uint8x16_t bytes) {
      return vorrq_u8(vqtbl4q_u8(low, vsubq_u8(bytes, vdupq_n_u8(first))),
                      vqtbl1q_u8(high, vsubq_u8(bytes, vdupq_n_u8(second))));
    };
    const auto decode_block = [&](std::size_t start) {
      const auto chars = vld4q_u8(
          reinterpret_cast<const std::uint8_t *>(value.data() + start));
      const auto a = lookup(chars.val[0]), b = lookup(chars.val[1]);
      const auto c = lookup(chars.val[2]), d = lookup(chars.val[3]);
      if (vminvq_u8(vandq_u8(vandq_u8(a, b), vandq_u8(c, d))) < 0x80) return false;
      uint8x16x3_t result;
      result.val[0] = vsliq_n_u8(vshrq_n_u8(b, 4), a, 2);
      result.val[1] = vsliq_n_u8(vshrq_n_u8(c, 2), b, 4);
      result.val[2] = vsliq_n_u8(d, c, 6);
      vst3q_u8(reinterpret_cast<std::uint8_t *>(output.data() + start / 4 * 3), result);
      return true;
    };
    for (; bulk_size - offset >= 64; offset += 64) {
      if (!decode_block(offset)) break;
    }
    // Overlap only validated quartets to cover a suffix. Keep the
    // scalar error and padding checks at the first unprocessed quartet.
    const auto tail = bulk_size - offset;
    if (offset && tail >= 8 && tail < 64 && decode_block(bulk_size - 64))
      offset = bulk_size;
    out += offset / 4 * 3;
  }
#endif
  for (; offset < value.size(); offset += 4) {
    const auto a = decode[static_cast<unsigned char>(value[offset])];
    const auto b = decode[static_cast<unsigned char>(value[offset + 1])];
    const auto c = decode[static_cast<unsigned char>(value[offset + 2])];
    const auto d = decode[static_cast<unsigned char>(value[offset + 3])];
    if ((a | b | c | d) < 64) {
      *out++ = static_cast<char>((a << 2) | (b >> 4));
      *out++ = static_cast<char>((b << 4) | (c >> 2));
      *out++ = static_cast<char>((c << 6) | d);
      continue;
    }
    // Padding is only legal in the final quartet. Preserve the decoder's
    // existing validation and acceptance of non-canonical unused pad bits.
    std::uint32_t bits = 0;
    int padding = 0;
    for (int index = 0; index < 4; ++index) {
      const char ch = value[offset + index];
      if (ch == '=') {
        if (index < 2 || offset + 4 != value.size())
          return ErrorInfo{Error::protocol, "Invalid Base64 padding"};
        ++padding;
        bits <<= 6;
      } else {
        const auto position = decode[static_cast<unsigned char>(ch)];
        if (position == 0xff || padding)
          return ErrorInfo{Error::protocol, "Invalid Base64 character"};
        bits = (bits << 6) | static_cast<std::uint32_t>(position);
      }
    }
    *out++ = static_cast<char>((bits >> 16) & 0xff);
    if (padding < 2) *out++ = static_cast<char>((bits >> 8) & 0xff);
    if (padding == 0) *out++ = static_cast<char>(bits & 0xff);
    // A quartet outside the alphabet can only succeed at the padded tail.
    output.resize(static_cast<std::size_t>(out - output.data()));
    return output;
  }
  return output;
}

} // namespace

Result<std::string> base64_decode(std::string_view value) {
  if (value.size() % 4 != 0)
    return ErrorInfo{Error::protocol, "Invalid Base64 length"};
#if defined(__aarch64__) && defined(__ARM_NEON)
  if (value.size() < 64 || (value.size() == 64 && value.back() == '=')) {
    if (value.empty()) return std::string{};
    switch (value.size()) {
    case 4: return decode_short_base64<4>(value);
    case 8: return decode_short_base64<8>(value);
    case 12: return decode_short_base64<12>(value);
    case 16: return decode_short_base64<16>(value);
    case 32: return decode_short_base64<32>(value);
    case 64: return decode_short_base64<64>(value);
    default: return decode_short_base64(value);
    }
  }
#endif
  return decode_base64_blocks(value);
}

std::string sha1_base64(std::string_view value) {
#ifdef CHHTTP_HAS_CRYPTO
  std::array<unsigned char, SHA_DIGEST_LENGTH> digest{};
  SHA1(reinterpret_cast<const unsigned char *>(value.data()), value.size(),
       digest.data());
  return base64_encode(std::string_view(
      reinterpret_cast<const char *>(digest.data()), digest.size()));
#else
  (void)value;
  return {};
#endif
}

std::string websocket_accept(std::string_view key) {
  return sha1_base64(std::string(key) + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11");
}

ErrorInfo make_error(Error code, std::string message, int system_code,
                     long tls_code) {
  return ErrorInfo{code, std::move(message), system_code, tls_code};
}

bool path_is_within(const std::filesystem::path &root,
                    const std::filesystem::path &candidate) {
  return path_is_within_canonical(std::filesystem::weakly_canonical(root),
                                 candidate);
}

bool path_is_within_canonical(const std::filesystem::path &canonical_root,
                              const std::filesystem::path &candidate) {
  const auto normalized_candidate = std::filesystem::weakly_canonical(candidate);
  auto root_it = canonical_root.begin();
  auto candidate_it = normalized_candidate.begin();
  for (; root_it != canonical_root.end(); ++root_it, ++candidate_it) {
    if (candidate_it == normalized_candidate.end() || *root_it != *candidate_it)
      return false;
  }
  return true;
}

#ifdef CHHTTP_HAS_COMPRESSION
// This is called only after a successful one-shot encode. Reuse the source
// string when the output fits without pinning a disproportionately large buffer.
static std::string encoded_bytes(const char *data, std::size_t size,
                                 std::string *reuse, std::size_t max_capacity) {
  if (reuse && size > std::string{}.capacity() && size <= reuse->capacity() &&
      reuse->capacity() <= max_capacity) {
    reuse->assign(data, size);
    return std::move(*reuse);
  }
  return std::string(data, size);
}

template <bool encode>
static Result<std::string> zlib_transform(std::string_view input,
                                          int window_bits, std::size_t max_output,
                                          std::string *reuse = nullptr) {
  z_stream stream{};
  int init = encode ? deflateInit2(&stream, Z_DEFAULT_COMPRESSION, Z_DEFLATED,
                                   window_bits, 8, Z_DEFAULT_STRATEGY)
                    : inflateInit2(&stream, window_bits);
  if (init != Z_OK) return ErrorInfo{Error::compression, "zlib initialization failed"};
  struct Guard {
    z_stream *stream;
    ~Guard() { encode ? deflateEnd(stream) : inflateEnd(stream); }
  } guard{&stream};
  stream.next_in = reinterpret_cast<Bytef *>(const_cast<char *>(input.data()));
  stream.avail_in = static_cast<uInt>(std::min<std::size_t>(input.size(), UINT_MAX));
  std::string output;
  // zlib reports the initialized prefix through avail_out.
  std::array<char, 32 * 1024> buffer;
  int result = Z_OK;
  do {
    stream.next_out = reinterpret_cast<Bytef *>(buffer.data());
    stream.avail_out = static_cast<uInt>(buffer.size());
    const auto available = stream.avail_in;
    result = encode ? deflate(&stream, Z_FINISH) : inflate(&stream, Z_FINISH);
    // Z_FINISH avoids creating an inflate window for a complete block.
    // When the stream is incomplete, continue only if inflate made progress.
    if (!encode && result == Z_BUF_ERROR &&
        (available != stream.avail_in || stream.avail_out != buffer.size()))
      result = Z_OK;
    if (result != Z_OK && result != Z_STREAM_END &&
        !(encode && result == Z_BUF_ERROR)) {
      return ErrorInfo{Error::compression, stream.msg ? stream.msg : "zlib failure"};
    }
    const auto size = buffer.size() - stream.avail_out;
    if (encode && output.empty()) {
      if (result == Z_STREAM_END)
        return encoded_bytes(buffer.data(), size, reuse, 2 * size);
      // A second block is needed. Include wrapper and block overhead
      // without reserving for the entire input.
      const auto portion = std::min(input.size(), 2 * buffer.size());
      output.reserve(deflateBound(&stream, static_cast<uLong>(portion)));
    }
    output.append(buffer.data(), size);
    if (output.size() > max_output) {
      return ErrorInfo{Error::body_too_large, "Decompressed body exceeds limit"};
    }
  } while (result != Z_STREAM_END);
  return output;
}

static std::size_t block_bound(std::size_t size, bool brotli) {
  return brotli ? BrotliEncoderMaxCompressedSize(size) : ZSTD_compressBound(size);
}

static Result<std::size_t> encode_block(std::string_view input, bool brotli,
                                        std::span<char> output) {
  if (brotli) {
    auto size = output.size();
    if (BrotliEncoderCompress(BROTLI_DEFAULT_QUALITY, BROTLI_DEFAULT_WINDOW,
                              BROTLI_MODE_GENERIC, input.size(),
                              reinterpret_cast<const uint8_t *>(input.data()), &size,
                              reinterpret_cast<uint8_t *>(output.data())) != BROTLI_TRUE)
      return ErrorInfo{Error::compression, "Brotli compression failed"};
    return size;
  }
  const auto size = ZSTD_compress(output.data(), output.size(), input.data(), input.size(), 3);
  if (ZSTD_isError(size)) return ErrorInfo{Error::compression, ZSTD_getErrorName(size)};
  return size;
}

// Keep the bounded scratch block off the stack for large and zlib inputs.
template <std::size_t N>
#if defined(__GNUC__) || defined(__clang__)
[[gnu::noinline]]
#endif
static Result<std::string> encode_short(std::string_view input, bool brotli,
                                        std::size_t bound, std::string *reuse) {
  std::array<char, N> buffer;
  auto size = encode_block(input, brotli, {buffer.data(), bound});
  if (!size) return size.error();
  return encoded_bytes(buffer.data(), *size, reuse, bound);
}

static Result<std::string> compress_block(std::string_view input, bool brotli,
                                          std::string *reuse, CompressedBlock *separate) {
  const auto bound = block_bound(input.size(), brotli);
  constexpr auto small = ZSTD_COMPRESSBOUND(2048);
  if (bound <= small) return encode_short<small>(input, brotli, bound, reuse);
  constexpr auto medium = ZSTD_COMPRESSBOUND(16 * 1024);
  if (bound <= medium) return encode_short<medium>(input, brotli, bound, reuse);
  if (separate) {
    auto bytes = std::make_unique_for_overwrite<char[]>(bound);
    auto size = encode_block(input, brotli, {bytes.get(), bound});
    if (!size) return size.error();
    // Inline results need no separate backing allocation during the send.
    if (*size <= std::string{}.capacity()) return std::string(bytes.get(), *size);
    separate->bytes = std::move(bytes);
    separate->size = *size;
    return std::string{};
  }
  std::string output(bound, '\0');
  auto size = encode_block(input, brotli, {output.data(), bound});
  if (!size) return size.error();
  output.resize(*size);
  return output;
}

static Result<std::string> compress_impl(std::string_view input, std::string_view encoding,
                                         std::string *reuse, CompressedBlock *separate) {
  constexpr auto unlimited = std::numeric_limits<std::size_t>::max();
  if (iequals(encoding, "gzip"))
    return zlib_transform<true>(input, MAX_WBITS + 16, unlimited, reuse);
  if (iequals(encoding, "deflate"))
    return zlib_transform<true>(input, MAX_WBITS, unlimited, reuse);
  const bool brotli = iequals(encoding, "br");
  if (brotli || iequals(encoding, "zstd"))
    return compress_block(input, brotli, reuse, separate);
  return ErrorInfo{Error::compression, "Unsupported content encoding"};
}

bool compress_response(std::string &body, std::string_view encoding,
                       CompressedBlock *separate) {
  auto result = compress_impl(body, encoding, &body, separate);
  if (!result) return false;
  // With a separate block the result is empty. Release the input before
  // suspending on a slow write in either case.
  body.swap(*result);
  return true;
}
#endif

Result<std::string> compress(std::string_view input, std::string_view encoding) {
#ifdef CHHTTP_HAS_COMPRESSION
  return compress_impl(input, encoding, nullptr, nullptr);
#else
  (void)input;
  (void)encoding;
  return ErrorInfo{Error::compression, "Unsupported content encoding"};
#endif
}

Result<std::string> decompress(std::string_view input, std::string_view encoding,
                               std::size_t max_output) {
#ifdef CHHTTP_HAS_COMPRESSION
  if (iequals(encoding, "gzip"))
    return zlib_transform<false>(input, MAX_WBITS + 16, max_output);
  if (iequals(encoding, "deflate"))
    return zlib_transform<false>(input, MAX_WBITS, max_output);
  if (iequals(encoding, "br")) {
    BrotliDecoderState *state = BrotliDecoderCreateInstance(nullptr, nullptr, nullptr);
    if (!state) return ErrorInfo{Error::compression, "Brotli allocation failed"};
    struct Guard { BrotliDecoderState *state; ~Guard() { BrotliDecoderDestroyInstance(state); } } guard{state};
    const uint8_t *next_in = reinterpret_cast<const uint8_t *>(input.data());
    size_t available_in = input.size();
    std::string output;
    std::array<uint8_t, 32 * 1024> buffer;
    while (true) {
      uint8_t *next_out = buffer.data();
      size_t available_out = buffer.size();
      const auto result = BrotliDecoderDecompressStream(
          state, &available_in, &next_in, &available_out, &next_out, nullptr);
      output.append(reinterpret_cast<char *>(buffer.data()),
                    buffer.size() - available_out);
      if (output.size() > max_output)
        return ErrorInfo{Error::body_too_large, "Decompressed body exceeds limit"};
      if (result == BROTLI_DECODER_RESULT_SUCCESS) return output;
      if (result == BROTLI_DECODER_RESULT_ERROR ||
          (result == BROTLI_DECODER_RESULT_NEEDS_MORE_INPUT && available_in == 0))
        return ErrorInfo{Error::compression, "Invalid Brotli body"};
    }
  }
  if (iequals(encoding, "zstd")) {
    const auto declared = ZSTD_getFrameContentSize(input.data(), input.size());
    if (declared != ZSTD_CONTENTSIZE_UNKNOWN && declared != ZSTD_CONTENTSIZE_ERROR) {
      if (declared > max_output)
        return ErrorInfo{Error::body_too_large, "Decompressed body exceeds limit"};
      std::string output(static_cast<std::size_t>(declared), '\0');
      const auto size = ZSTD_decompress(output.data(), output.size(), input.data(), input.size());
      if (ZSTD_isError(size)) return ErrorInfo{Error::compression, ZSTD_getErrorName(size)};
      output.resize(size);
      return output;
    }
    return ErrorInfo{Error::compression, "Zstd frame has no declared size"};
  }
#else
  (void)input;
  (void)encoding;
  (void)max_output;
#endif
  return ErrorInfo{Error::compression, "Unsupported content encoding"};
}

std::string select_encoding(std::string_view accept_encoding) {
  constexpr std::array<std::string_view, 4> supported{
      "br", "zstd", "gzip", "deflate"};
  std::array<int, supported.size()> explicit_quality{};
  explicit_quality.fill(-1);
  int wildcard_quality = -1;
  const auto trim_view = [](std::string_view value) {
    while (!value.empty() && (value.front() == ' ' || value.front() == '\t')) value.remove_prefix(1);
    while (!value.empty() && (value.back() == ' ' || value.back() == '\t')) value.remove_suffix(1);
    return value;
  };
  const auto parse_quality = [](std::string_view number) {
    if (number.empty() || (number.front() != '0' && number.front() != '1')) return 0;
    int result = (number.front() - '0') * 1000;
    if (number.size() == 1) return result;
    if (number[1] != '.' || number.size() > 5) return 0;
    int scale = 100;
    for (char ch : number.substr(2)) {
      if (ch < '0' || ch > '9' || (number.front() == '1' && ch != '0')) return 0;
      result += (ch - '0') * scale;
      scale /= 10;
    }
    return result;
  };
  while (!accept_encoding.empty()) {
    const auto comma = accept_encoding.find(',');
    const auto item = trim_view(accept_encoding.substr(0, comma));
    accept_encoding.remove_prefix(comma == std::string_view::npos ? accept_encoding.size() : comma + 1);
    const auto semicolon = item.find(';');
    const auto coding = trim_view(item.substr(0, semicolon));
    int quality = 1000;
    bool seen_quality = false;
    std::size_t parameter = semicolon;
    while (parameter != std::string::npos) {
      const auto next = item.find(';', parameter + 1);
      const auto value = trim_view(item.substr(
          parameter + 1, next == std::string::npos
                             ? std::string_view::npos
                             : next - parameter - 1));
      const auto equal = value.find('=');
      if (iequals(trim_view(value.substr(0, equal)), "q")) {
        if (seen_quality || equal == std::string_view::npos) { quality = 0; break; }
        seen_quality = true;
        quality = parse_quality(trim_view(value.substr(equal + 1)));
      }
      parameter = next;
    }
    if (coding == "*") wildcard_quality = std::max(wildcard_quality, quality);
    for (std::size_t index = 0; index < supported.size(); ++index)
      if (iequals(coding, supported[index]))
        explicit_quality[index] =
            std::max(explicit_quality[index], quality);
  }
  int selected_quality = 0;
  std::string selected;
  for (std::size_t index = 0; index < supported.size(); ++index) {
    const int quality = explicit_quality[index] >= 0
                               ? explicit_quality[index]
                               : wildcard_quality;
    if (quality > selected_quality) {
      selected_quality = quality;
      selected = supported[index];
    }
  }
  return selected;
}

} // namespace chhttp::detail
