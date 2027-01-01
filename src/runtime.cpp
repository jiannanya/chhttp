#include "detail.hpp"
#include <chtcp/detail/transport_impl.hpp>

template struct chtcp::detail::Transport<chhttp::detail::HttpTransport>;

namespace chhttp::detail {
using chtcp::detail::write_budget;
using chtcp::detail::write_buffer;
using chtcp::detail::write_buffers;
using chtcp::detail::write_cost;
using chtcp::detail::WriteProbe;

unsigned HttpTransport::Framing::gather(io::Buffer *buffers, std::string_view data,
                                        std::string_view tail, std::size_t offset) const {
  unsigned count;
  if (chunk_header_size) {
    // An owned chunk can stay in place after a partial write. Resume
    // anywhere in its hexadecimal prefix, data or final CRLF.
    const std::string_view header{chunk_header.data(), chunk_header_size};
    const auto end = header.size() + data.size();
    std::string_view suffix = "\r\n";
    count = 0;
    if (offset < end)
      count = write_buffers(buffers, header, data, offset);
    else
      suffix.remove_prefix(offset - end);
    buffers[count++] = write_buffer(suffix);
  } else {
    count = write_buffers(buffers, data, tail, offset);
  }
  return count;
}

bool WriteAwaiter::probe_stream(bool chunked) {
  offset = 0;
  if (chunked) queue_chunk();
  // Probe a bounded prefix of a fixed-length stream. For a chunk, the
  // range is already bounded by the producer's 64 KiB block size.
  const std::string_view header(framing.chunk_header.data(), framing.chunk_header_size);
  const auto head = chunked ? header : data.substr(0, probe_payload);
  const auto state =
      Transport::probe_tcp_write(*connection, head, offset, result,
                                 chunked ? data : std::string_view{}, chunked ? "\r\n" : "");
  return state == WriteProbe::complete && (result || chunked || offset == data.size());
}

std::string WriteAwaiter::stream_suffix(std::string_view following) const {
  if (!framing.chunk_header_size) return std::string(data.substr(offset));
  std::string bytes;
  bytes.reserve(framing.chunk_header_size + data.size() + 2 - offset + following.size());
  auto skip = offset;
  for (auto part : {std::string_view(framing.chunk_header.data(), framing.chunk_header_size), data,
                    std::string_view("\r\n")}) {
    if (skip >= part.size()) {
      skip -= part.size();
    } else {
      bytes.append(part.substr(skip));
      skip = 0;
    }
  }
  bytes.append(following);
  return bytes;
}

// Preserve the producer's HTTP chunk boundaries while borrowing an SSE
// event's single data line. Only an unsent suffix needs its own storage.
bool WriteAwaiter::probe_event(std::string_view prefix, bool chunked, std::string &pending) {
  constexpr auto limit = BorrowedStreamSink::block_limit;
  constexpr auto blocks = BorrowedStreamSink::event_blocks;
  static_assert(blocks * 3 + 2 <= 16);
  if (data.size() > blocks * limit || prefix.size() > BorrowedStreamSink::event_prefix)
    return false;
  auto left = prefix.size() + data.size() + 2;
  if (left > blocks * limit) return false;
  if (!connection->open() || connection->pending_write_) {
    result = {connection->open() ? WriteStatus::busy : WriteStatus::closed};
    return true;
  }
  // Each boundary adds a header, a trailer and at most one split of
  // the three borrowed ranges (event fields, data, final blank line).
  std::array<std::array<char, 7>, blocks> headers;
  io::Buffer buffers[blocks * 3 + 2];
  unsigned count = 0;
  unsigned cost = 0;
  std::size_t total = 0;
  std::array<std::string_view, 3> ranges{prefix, data, "\n\n"};
  unsigned current = 0;
  for (unsigned i = 0; left; ++i) {
    if (connection->immediate_writes_ + cost >= write_budget) return false;
    std::size_t part = chunked ? std::min(left, limit) : left;
    left -= part;
    auto length = part;
    if (chunked) {
      const auto n = chunk_prefix(headers[i], part);
      buffers[count++] = write_buffer({headers[i].data(), n});
      length += n + 2;
    }
    total += length;
    cost += write_cost(length);
    while (part) {
      auto &range = ranges[current];
      const auto bytes = range.substr(0, part);
      if (!bytes.empty()) buffers[count++] = write_buffer(bytes);
      part -= bytes.size();
      range.remove_prefix(bytes.size());
      if (range.empty()) ++current;
    }
    if (chunked) buffers[count++] = write_buffer("\r\n");
  }
  offset = 0;
  if (Transport::try_buffers(*connection, buffers, count, total, cost, offset, result) ==
      WriteProbe::complete)
    return true;
  auto skip = offset;
  pending.reserve(total - skip);
  for (unsigned i = 0; i < count; ++i) {
    const std::string_view bytes{buffers[i].base, buffers[i].len};
    const auto used = std::min(skip, bytes.size());
    pending.append(bytes.substr(used));
    skip -= used;
  }
  return false;
}

} // namespace chhttp::detail

namespace chhttp {
Task<void> sleep_for(std::chrono::milliseconds duration) {
  co_await chtcp::detail::SleepAwaiter{duration};
}
} // namespace chhttp
