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
#include <charconv>
#include <fstream>
#include <iomanip>
#include <limits>
#include <stdexcept>

namespace chhttp {

Headers::Headers(std::initializer_list<value_type> values) : values_(values) {}

void Headers::add(std::string name, std::string value) {
  values_.emplace_back(std::move(name), std::move(value));
}

void Headers::set(std::string name, std::string value) {
  erase(name);
  add(std::move(name), std::move(value));
}

bool Headers::erase(std::string_view name) {
  const auto old_size = values_.size();
  std::erase_if(values_, [&](const value_type &item) {
    return detail::iequals(item.first, name);
  });
  return values_.size() != old_size;
}

void Headers::reserve(std::size_t count) { values_.reserve(count); }

bool Headers::contains(std::string_view name) const {
  return std::ranges::any_of(values_, [&](const value_type &item) {
    return detail::iequals(item.first, name);
  });
}

std::string Headers::get(std::string_view name, std::string_view fallback) const {
  const auto found = std::ranges::find_if(values_, [&](const value_type &item) {
    return detail::iequals(item.first, name);
  });
  return found == values_.end() ? std::string(fallback) : found->second;
}

std::vector<std::string> Headers::get_all(std::string_view name) const {
  std::vector<std::string> result;
  for (const auto &[key, value] : values_) {
    if (detail::iequals(key, name)) {
      result.push_back(value);
    }
  }
  return result;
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
#ifdef __cpp_rtti
    // Keep custom sinks and no-RTTI builds on the owning interface.
    if (!data.empty() && data.size() <= detail::SmallStreamSink::limit) {
      const auto *type = detail::SmallStreamSink::response_type.load(std::memory_order_relaxed);
      auto *sink = sink_.get();
      if (type && &typeid(*sink) == type)
        return static_cast<detail::SmallStreamSink *>(sink)->write_small(data);
    }
#endif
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

std::size_t url_encoded_size(std::string_view value, bool space_as_plus,
                             std::size_t available) {
  const auto &table = url_bytes[space_as_plus];
  std::size_t escapes = 0;
  for (const unsigned char ch : value)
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
    result.reserve(2 + static_cast<std::size_t>(std::count(rest.begin(), rest.end(), '&')));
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
  const auto encode = [](char *out, const auto &field) {
    out = write_url_encoded(out, field.first, true);
    *out++ = '=';
    return write_url_encoded(out, field.second, true);
  };
  std::array<char, 768> prefix;
  auto *end = prefix.data();
  auto remaining = std::span(params);
  while (!remaining.empty()) {
    const auto space = static_cast<std::size_t>(prefix.data() + prefix.size() - end);
    if (space < 2) break;
    const auto limit = (space - 2) / 3;
    const auto &[key, value] = remaining.front();
    if (key.size() > limit || value.size() > limit - key.size()) break;
    if (end != prefix.data()) *end++ = '&';
    end = encode(end, remaining.front());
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
    out = encode(out, field);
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

Result<std::string> decode_header_parameter(std::string_view value) {
  value = detail::trim_whitespace(value);
  if (value.empty() || value.front() != '"') return std::string(value);
  if (value.size() < 2 || value.back() != '"')
    return ErrorInfo{Error::multipart, "Unterminated quoted parameter"};
  value.remove_prefix(1);
  value.remove_suffix(1);
  const auto first_escape = value.find('\\');
  if (first_escape == std::string_view::npos) return std::string(value);
  std::string decoded;
  decoded.reserve(value.size());
  decoded.append(value.substr(0, first_escape));
  for (auto index = first_escape; index < value.size(); ++index) {
    if (value[index] == '\\' && index + 1 < value.size()) ++index;
    decoded.push_back(value[index]);
  }
  return decoded;
}

} // namespace

Result<std::string> detail::multipart_boundary_parameter(std::string_view content_type) {
  auto type = next_parameter(content_type);
  if (!type || !iequals(*type, "multipart/form-data"))
    return ErrorInfo{Error::multipart, "Content-Type is not multipart/form-data"};
  while (auto token = next_parameter(content_type)) {
    const auto equal = token->find('=');
    if (equal != std::string_view::npos &&
        iequals(trim_whitespace(token->substr(0, equal)), "boundary"))
      return decode_header_parameter(token->substr(equal + 1));
  }
  return ErrorInfo{Error::multipart, "Missing multipart boundary"};
}

ErrorInfo detail::parse_multipart_disposition(std::string_view value, MultipartPart &part,
                                              bool require_form_data) {
  auto type = next_parameter(value);
  if (require_form_data && (!type || !iequals(*type, "form-data")))
    return {Error::multipart, "Unsupported multipart content disposition"};
  while (auto token = next_parameter(value)) {
    const auto equal = token->find('=');
    if (equal == std::string_view::npos) continue;
    auto decoded = decode_header_parameter(token->substr(equal + 1));
    if (!decoded) return decoded.error();
    const auto key = trim_whitespace(token->substr(0, equal));
    if (iequals(key, "name")) part.name = std::move(*decoded);
    else if (iequals(key, "filename")) part.filename = std::move(*decoded);
  }
  return {};
}

bool detail::valid_multipart_boundary(std::string_view boundary) noexcept {
  if (boundary.empty() || boundary.size() > 70 || boundary.back() == ' ')
    return false;
  constexpr std::string_view punctuation = "'()+_,-./:=? ";
  return std::ranges::all_of(boundary, [&](unsigned char ch) {
    return std::isalnum(ch) || punctuation.find(static_cast<char>(ch)) !=
                                   std::string_view::npos;
  });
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
    if (!fields.empty() && fields.size() <= 4096)
      part.headers.reserve(1 + static_cast<std::size_t>(std::count(fields.begin(), fields.end(), '\n')));
    std::size_t line_start = begin;
    while (line_start < header_end) {
      const auto line_end = body.find("\r\n", line_start);
      const auto effective_end = std::min(line_end, header_end);
      const auto line = body.substr(line_start, effective_end - line_start);
      const auto colon = line.find(':');
      if (colon == std::string_view::npos) {
        return ErrorInfo{Error::multipart, "Malformed multipart header"};
      }
      const auto name = detail::trim_whitespace(line.substr(0, colon));
      const auto value = detail::trim_whitespace(line.substr(colon + 1));
      if (!detail::valid_header_name(name) || !detail::valid_header_value(value))
        return ErrorInfo{Error::multipart, "Invalid multipart header"};
      part.headers.add(std::string(name), std::string(value));
      if (detail::iequals(name, "Content-Type")) part.content_type = value;
      else if (detail::iequals(name, "Content-Disposition")) {
        if (auto error = detail::parse_multipart_disposition(value, part, false))
          return error;
      }
      if (line_end == std::string_view::npos || line_end >= header_end) break;
      line_start = line_end + 2;
    }
    const auto content_begin = header_end + 4;
    const auto next = body.find(delimiter, content_begin);
    if (next == std::string_view::npos) {
      return ErrorInfo{Error::multipart, "Incomplete multipart body"};
    }
    part.content.assign(body.substr(content_begin, next - content_begin));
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

std::pair<std::string, std::string>
make_multipart(const MultipartForm &parts, std::string boundary) {
  if (!detail::valid_multipart_boundary(boundary)) boundary = detail::random_boundary();
  std::string body;
  std::size_t capacity = 0;
  const auto add_size = [&](std::size_t size) {
    if (size > body.max_size() - capacity)
      throw std::length_error("Multipart body is too large");
    capacity += size;
  };
  constexpr std::string_view disposition = "\r\nContent-Disposition: form-data; name=\"";
  constexpr std::string_view filename = "\"; filename=\"";
  constexpr std::string_view parameter_end = "\"\r\n";
  bool plain_parameters = true;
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
  add_size(boundary.size());
  add_size(6); // closing delimiter
  for (const auto &part : parts) {
    // Boundary prefix, disposition, closing quote, header/body separator and
    // the CRLF after the content. Boundary length is at most 70 bytes.
    add_size(2 + boundary.size() + disposition.size() + parameter_end.size() + 4);
    parameter_size(part.name);
    if (!part.filename.empty()) {
      add_size(filename.size());
      parameter_size(part.filename);
    }
    if (!part.content_type.empty()) {
      add_size(16);
      add_size(part.content_type.size());
    }
    for (const auto &[name, value] : part.headers) {
      if (!detail::iequals(name, "Content-Disposition") &&
          !detail::iequals(name, "Content-Type") &&
          detail::valid_header_name(name) && detail::valid_header_value(value)) {
        add_size(name.size());
        add_size(value.size());
        add_size(4);
      }
    }
    add_size(part.content.size());
  }
  // Reuse the sizing pass to copy ordinary names and filenames verbatim.
  const auto append_parameter = [&](std::string_view value) {
    if (plain_parameters) {
      if (value.size() == 1) body.push_back(value.front());
      else body.append(value);
      return;
    }
    for (const char ch : value) {
      if (ch == '\r' || ch == '\n') continue;
      if (ch == '\\' || ch == '"') body.push_back('\\');
      body.push_back(ch);
    }
  };
  body.reserve(capacity);
  for (const auto &part : parts) {
    body.append("--");
    body.append(boundary);
    body.append(disposition);
    append_parameter(part.name);
    if (!part.filename.empty()) {
      body.append(filename);
      append_parameter(part.filename);
    }
    body.append(parameter_end);
    if (!part.content_type.empty()) {
      body.append("Content-Type: ");
      body.append(part.content_type);
      body.append("\r\n");
    }
    for (const auto &[name, value] : part.headers) {
      if (!detail::iequals(name, "Content-Disposition") &&
          !detail::iequals(name, "Content-Type") &&
          detail::valid_header_name(name) &&
          detail::valid_header_value(value)) {
        body.append(name);
        body.append(": ");
        body.append(value);
        body.append("\r\n");
      }
    }
    body.append("\r\n");
    body.append(part.content);
    body.append("\r\n");
  }
  body.append("--");
  body.append(boundary);
  body.append("--\r\n");
  return {"multipart/form-data; boundary=" + boundary, std::move(body)};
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
std::string format_sse_fields(std::string_view data, std::string_view type,
                              std::string_view id,
                              std::optional<std::chrono::milliseconds> retry_delay) {
  if (data.empty() && type.empty() && id.empty() && !retry_delay)
    return "data: \n\n";
  std::string output;
  // Reserve the data and its line prefixes up front. Checked additions retain
  // string's length_error behavior instead of wrapping for oversized inputs.
  std::size_t capacity = 1;
  const auto add = [&](std::size_t size) {
    if (size > output.max_size() - capacity)
      throw std::length_error("SSE event is too large");
    capacity += size;
  };
  auto end = data.find('\n');
  const auto newlines = end == std::string_view::npos ? 0 :
      static_cast<std::size_t>(std::count(data.begin(), data.end(), '\n'));
  add(data.size() - newlines);
  const auto lines = newlines + 1;
  if (lines > (output.max_size() - capacity) / 7)
    throw std::length_error("SSE event is too large");
  add(lines * 7);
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
  output.reserve(capacity);
  if (!type.empty()) {
    output.append("event: ");
    output.append(type);
    output.push_back('\n');
  }
  if (!id.empty()) {
    output.append("id: ");
    output.append(id);
    output.push_back('\n');
  }
  if (retry_delay) {
    output.append("retry: ");
    output.append(retry);
    output.push_back('\n');
  }
  std::size_t start = 0;
  output.append("data: ");
  while (end != std::string_view::npos) {
    output.append(data.substr(start, end - start));
    output.append("\ndata: ");
    start = end + 1;
    end = data.find('\n', start);
  }
  output.append(data.substr(start));
  output.append("\n\n");
  return output;
}
} // namespace

std::string format_sse(const SseEvent &event) {
  return format_sse_fields(event.data, event.event, event.id, event.retry);
}

Task<bool> SseWriter::send(const SseEvent &event) {
  try {
    return writer_.write_owned(format_sse(event));
  } catch (...) {
    return failed_stream_operation(std::current_exception());
  }
}

Task<bool> SseWriter::data(std::string_view value) {
  try {
    if (value.empty()) return writer_.write_owned("data: \n\n");
    if (value.size() <= 1024 && value.find('\n') == std::string_view::npos) {
      std::string line(value.size() + 8, '\0');
      std::memcpy(line.data(), "data: ", 6);
      if (!value.empty()) std::memcpy(line.data() + 6, value.data(), value.size());
      std::memcpy(line.data() + 6 + value.size(), "\n\n", 2);
      return writer_.write_owned(std::move(line));
    }
    return writer_.write_owned(format_sse_fields(value, {}, {}, {}));
  } catch (...) {
    return failed_stream_operation(std::current_exception());
  }
}

Task<bool> SseWriter::comment(std::string_view value) {
  std::string line = ": ";
  line.append(value);
  line.append("\n\n");
  co_return co_await writer_.write_owned(std::move(line));
}

} // namespace chhttp

namespace chhttp::detail {

bool iequals(std::string_view lhs, std::string_view rhs) noexcept {
  if (lhs.size() != rhs.size()) return false;
  // Field names and values are overwhelmingly already lower-case on the wire, so
  // the equal-byte case is taken without any folding work; only a mismatch pays
  // for the ASCII case fold.
  for (std::size_t index = 0; index < lhs.size(); ++index) {
    auto left = static_cast<unsigned char>(lhs[index]);
    auto right = static_cast<unsigned char>(rhs[index]);
    if (left == right) continue;
    // A case-only mismatch differs by bit 5 and must still be a letter:
    // punctuation such as '[' and '{' must never compare equal.
    if ((left ^ right) != 0x20) return false;
    const auto folded = static_cast<unsigned char>(left | 0x20);
    if (folded < 'a' || folded > 'z') return false;
  }
  return true;
}

bool istarts_with(std::string_view value, std::string_view prefix) noexcept {
  if (prefix.size() > value.size()) return false;
  for (std::size_t index = 0; index < prefix.size(); ++index) {
    auto left = static_cast<unsigned char>(prefix[index]);
    auto right = static_cast<unsigned char>(value[index]);
    if (left == right) continue;
    // A case-only mismatch differs by bit 5 and must still be a letter:
    // punctuation such as '[' and '{' must never compare equal.
    if ((left ^ right) != 0x20) return false;
    const auto folded = static_cast<unsigned char>(left | 0x20);
    if (folded < 'a' || folded > 'z') return false;
  }
  return true;
}

const std::string *find_header(const Headers &headers,
                               std::string_view name) noexcept {
  for (const auto &entry : headers) {
    if (iequals(entry.first, name)) return &entry.second;
  }
  return nullptr;
}

std::string lower(std::string_view value) {
  std::string output(value);
  std::ranges::transform(output, output.begin(), [](unsigned char ch) {
    return static_cast<char>(ch >= 'A' && ch <= 'Z' ? ch + ('a' - 'A') : ch);
  });
  return output;
}

std::string_view trim_whitespace(std::string_view value) noexcept {
  while (!value.empty() && std::isspace(static_cast<unsigned char>(value.front())))
    value.remove_prefix(1);
  while (!value.empty() && std::isspace(static_cast<unsigned char>(value.back())))
    value.remove_suffix(1);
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
  static thread_local std::mt19937_64 generator(std::random_device{}());
  std::array<char, 32> digits{};
  const auto first = std::to_chars(digits.data(), digits.data() + digits.size(), generator(), 16);
  const auto second = std::to_chars(first.ptr, digits.data() + digits.size(), generator(), 16);
  std::string result;
  result.reserve(7 + static_cast<std::size_t>(second.ptr - digits.data()));
  result.append("chhttp-");
  result.append(digits.data(), static_cast<std::size_t>(second.ptr - digits.data()));
  return result;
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
    return parse_url(base.scheme + ":" + std::string(reference));
  auto target = resolve_target(base.target, reference, owned);
  if (invalid_url_bytes(target))
    return ErrorInfo{Error::invalid_url, "URL contains whitespace or control characters"};
  // A bracket inside a bracketed host can change meaning when serialized.
  // Reparse its wire form to preserve the canonical authority checks.
  if (base.host.starts_with('[')) return parse_url(base.origin() + target);
  return ParsedUrl{base.scheme, base.host, base.port, std::move(target), base.secure};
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
  // Match the supported schemes directly and store the canonical spelling.
  const auto scheme = complete.substr(0, scheme_end);
  if (iequals(scheme, "https")) {
    result.scheme = "https";
    result.secure = true;
  } else if (iequals(scheme, "http")) {
    result.scheme = "http";
  } else if (iequals(scheme, "wss")) {
    result.scheme = "wss";
    result.secure = true;
  } else if (iequals(scheme, "ws")) {
    result.scheme = "ws";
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

std::string ParsedUrl::authority() const {
  const bool bracketed = host.find(':') != std::string::npos;
  const bool default_port = (secure && port == 443) || (!secure && port == 80);
  std::string value;
  value.reserve(host.size() + (bracketed ? 2 : 0) + (default_port ? 0 : 6));
  if (bracketed) value.push_back('[');
  value += host;
  if (bracketed) value.push_back(']');
  if (!default_port) {
    value.push_back(':');
    value += std::to_string(port);
  }
  return value;
}

std::string ParsedUrl::origin() const {
  const bool bracketed = host.find(':') != std::string::npos;
  const bool default_port = (secure && port == 443) || (!secure && port == 80);
  std::string value;
  value.reserve(scheme.size() + host.size() + (bracketed ? 2 : 0) +
                (default_port ? 3 : 9));
  value += scheme;
  value += "://";
  if (bracketed) value.push_back('[');
  value += host;
  if (bracketed) value.push_back(']');
  if (!default_port) {
    value.push_back(':');
    value += std::to_string(port);
  }
  return value;
}

namespace {

// Field-name and field-value validation run once per header in both directions,
// so each byte is classified with a single indexed load instead of scanning the
// separator set. The tables are built at compile time and shared by every
// translation unit; no architecture-specific instruction is involved.
constexpr std::array<bool, 256> make_token_character_table() {
  std::array<bool, 256> table{};
  constexpr std::string_view separators = "()<>@,;:\\\"/[]?={} \t";
  for (std::size_t code = 0; code < table.size(); ++code) {
    const auto ch = static_cast<char>(code);
    table[code] = code > 0x20 && code < 0x7f &&
                  separators.find(ch) == std::string_view::npos;
  }
  return table;
}

inline constexpr auto token_characters = make_token_character_table();

} // namespace

bool valid_header_name(std::string_view value) noexcept {
  if (value.empty()) return false;
  for (const char ch : value)
    if (!token_characters[static_cast<unsigned char>(ch)]) return false;
  return true;
}

bool valid_header_value(std::string_view value) noexcept {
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
          vorrq_u8(vshlq_n_u8(a, 4), vshrq_n_u8(b, 4))));
      encoded.val[2] = vqtbl4q_u8(table, vandq_u8(sextet_mask,
          vorrq_u8(vshlq_n_u8(b, 2), vshrq_n_u8(c, 6))));
      encoded.val[3] = vqtbl4q_u8(table, vandq_u8(sextet_mask, c));
      vst4q_u8(reinterpret_cast<std::uint8_t *>(output + block * 4), encoded);
    };
    for (std::size_t block = 0; block < blocks; block += lanes)
      encode_block(block);
    if (blocks * 3 == value.size()) return;
    // For a long tail, repeat part of the last block instead of switching
    // to scalar lookups. The final load and store end at the exact bounds.
    const auto groups = value.size() / 3;
    if (groups - blocks >= 6) {
      encode_block(groups - lanes);
      return;
    }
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
  std::string output;
  const auto groups = value.size() / 3 + (value.size() % 3 != 0);
  if (groups > output.max_size() / 4)
    throw std::length_error("Base64 output exceeds the string size limit");
  output.resize(groups * 4);
  const auto complete = value.size() - value.size() % 3;
  base64_encode_blocks(value.substr(0, complete), output.data());
  if (complete != value.size()) {
    std::array<char, 3> tail{};
    std::memcpy(tail.data(), value.data() + complete, value.size() - complete);
    base64_encode_blocks(std::string_view(tail.data(), tail.size()),
                          output.data() + complete / 3 * 4);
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
    // Two table lookups cover the ASCII interval from '+' through 'z'.
    // Out-of-range bytes keep the invalid sentinel. The scalar path locates
    // the first bad character and decodes the final padded quartet.
    constexpr unsigned first = '+';
    constexpr unsigned second = first + 64;
    const auto low = vld1q_u8_x4(decode.data() + first);
    const auto high = vld1q_u8(decode.data() + second);
    const auto lookup = [&](uint8x16_t bytes) {
      const auto low_result = vqtbx4q_u8(vdupq_n_u8(0xff), low,
                                         vsubq_u8(bytes, vdupq_n_u8(first)));
      return vqtbx1q_u8(low_result, high, vsubq_u8(bytes, vdupq_n_u8(second)));
    };
    const auto decode_block = [&](std::size_t start) {
      const auto chars = vld4q_u8(
          reinterpret_cast<const std::uint8_t *>(value.data() + start));
      const auto a = lookup(chars.val[0]), b = lookup(chars.val[1]);
      const auto c = lookup(chars.val[2]), d = lookup(chars.val[3]);
      if (vmaxvq_u8(vorrq_u8(vorrq_u8(a, b), vorrq_u8(c, d))) >= 64) return false;
      uint8x16x3_t result;
      result.val[0] = vorrq_u8(vshlq_n_u8(a, 2), vshrq_n_u8(b, 4));
      result.val[1] = vorrq_u8(vshlq_n_u8(b, 4), vshrq_n_u8(c, 2));
      result.val[2] = vorrq_u8(vshlq_n_u8(c, 6), d);
      vst3q_u8(reinterpret_cast<std::uint8_t *>(output.data() + start / 4 * 3), result);
      return true;
    };
    for (; bulk_size - offset >= 64; offset += 64) {
      if (!decode_block(offset)) break;
    }
    // Repeat only validated quartets to cover a long suffix. Keep the
    // scalar error and padding checks at the first unprocessed quartet.
    const auto tail = bulk_size - offset;
    if (offset && tail >= 24 && tail < 64 && decode_block(bulk_size - 64))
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
static Result<std::string> zlib_transform(std::string_view input, bool encode,
                                          int window_bits,
                                          std::size_t max_output) {
  z_stream stream{};
  int init = encode ? deflateInit2(&stream, Z_DEFAULT_COMPRESSION, Z_DEFLATED,
                                   window_bits, 8, Z_DEFAULT_STRATEGY)
                    : inflateInit2(&stream, window_bits);
  if (init != Z_OK) return ErrorInfo{Error::compression, "zlib initialization failed"};
  struct Guard {
    z_stream *stream;
    bool encode;
    ~Guard() { encode ? deflateEnd(stream) : inflateEnd(stream); }
  } guard{&stream, encode};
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
    output.append(buffer.data(), buffer.size() - stream.avail_out);
    if (output.size() > max_output) {
      return ErrorInfo{Error::body_too_large, "Decompressed body exceeds limit"};
    }
  } while (result != Z_STREAM_END);
  return output;
}
#endif

Result<std::string> compress(std::string_view input, std::string_view encoding) {
#ifdef CHHTTP_HAS_COMPRESSION
  const auto normalized = lower(encoding);
  if (normalized == "gzip") {
    return zlib_transform(input, true, MAX_WBITS + 16,
                          std::numeric_limits<std::size_t>::max());
  }
  if (normalized == "deflate") {
    return zlib_transform(input, true, MAX_WBITS,
                          std::numeric_limits<std::size_t>::max());
  }
  if (normalized == "br") {
    size_t output_size = BrotliEncoderMaxCompressedSize(input.size());
    std::string output(output_size, '\0');
    if (BrotliEncoderCompress(BROTLI_DEFAULT_QUALITY, BROTLI_DEFAULT_WINDOW,
                              BROTLI_MODE_GENERIC, input.size(),
                              reinterpret_cast<const uint8_t *>(input.data()),
                              &output_size,
                              reinterpret_cast<uint8_t *>(output.data())) != BROTLI_TRUE) {
      return ErrorInfo{Error::compression, "Brotli compression failed"};
    }
    output.resize(output_size);
    return output;
  }
  if (normalized == "zstd") {
    // Short frames can fit directly in the returned string's inline storage.
    if (input.size() <= 64) {
      std::array<char, ZSTD_COMPRESSBOUND(64)> buffer;
      const auto size = ZSTD_compress(buffer.data(), buffer.size(), input.data(), input.size(), 3);
      if (ZSTD_isError(size)) return ErrorInfo{Error::compression, ZSTD_getErrorName(size)};
      return std::string(buffer.data(), size);
    }
    std::string output(ZSTD_compressBound(input.size()), '\0');
    const auto size = ZSTD_compress(output.data(), output.size(), input.data(), input.size(), 3);
    if (ZSTD_isError(size)) return ErrorInfo{Error::compression, ZSTD_getErrorName(size)};
    output.resize(size);
    return output;
  }
#else
  (void)input;
  (void)encoding;
#endif
  return ErrorInfo{Error::compression, "Unsupported content encoding"};
}

Result<std::string> decompress(std::string_view input, std::string_view encoding,
                               std::size_t max_output) {
#ifdef CHHTTP_HAS_COMPRESSION
  const auto normalized = lower(encoding);
  if (normalized == "gzip") return zlib_transform(input, false, MAX_WBITS + 16, max_output);
  if (normalized == "deflate") return zlib_transform(input, false, MAX_WBITS, max_output);
  if (normalized == "br") {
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
  if (normalized == "zstd") {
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
