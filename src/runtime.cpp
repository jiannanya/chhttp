#include "detail.hpp"

#ifdef CHHTTP_HAS_TLS
#include <openssl/buffer.h>
#include <openssl/err.h>
#include <openssl/x509v3.h>
#endif

#include <atomic>
#include <cerrno>
#include <cstring>
#include <limits>

namespace chhttp::detail {
namespace {

thread_local Runtime *active_runtime = nullptr;
thread_local std::coroutine_handle<> *following_read{};

// Keep scratch space bounded even when every client owns a separate loop.
// Prefer the last successful slot to avoid moving hot buffers between cores.
// A callback never waits for another reader to release a slot. The
// retention flag only limits the number of suspended borrowers. Each
// slot's busy flag synchronizes access to its data and retained bit.
constinit std::atomic_flag retained_block{};

struct ReadBlock {
  alignas(128) std::atomic_flag busy{};
  // Only accessed by the exclusive owner while busy.
  bool retained{};
  alignas(128) char data[read_block_size];

  char *acquire() noexcept {
    if (busy.test(std::memory_order_relaxed) ||
        busy.test_and_set(std::memory_order_acquire)) return nullptr;
    return data;
  }
  bool retain() noexcept {
    if (retained) return true;
    if (retained_block.test(std::memory_order_relaxed) ||
        retained_block.test_and_set(std::memory_order_relaxed)) return false;
    retained = true;
    return true;
  }
  void release() noexcept {
    if (retained) {
      retained = false;
      retained_block.clear(std::memory_order_relaxed);
    }
    busy.clear(std::memory_order_release);
  }
};
// Concurrent loops may still be parsing a complete first read when
// another socket becomes ready. Four zero-initialized blocks cover that
// overlap without adding storage per runtime or per connection.
constexpr unsigned immediate_blocks = 4;
// At most one block can be retained across an awaited body callback,
// including a block that initially held the HTTP head. The extra slot
// leaves four available for immediate readers even if that callback stalls.
constinit ReadBlock read_blocks[immediate_blocks + 1]{};
thread_local unsigned preferred_block = 0;

std::uint64_t timeout_ms(std::chrono::milliseconds value) {
  return static_cast<std::uint64_t>(std::max<std::int64_t>(1, value.count()));
}

std::string uv_message(int status) {
  const char *message = uv_strerror(status);
  return message ? std::string(message) : std::string("libuv error");
}

} // namespace

Runtime::Runtime() {
  const int loop_status = uv_loop_init(&loop_);
  if (loop_status != 0)
    throw std::runtime_error("uv_loop_init failed: " + uv_message(loop_status));
  async_.data = this;
  const int async_status = uv_async_init(&loop_, &async_, &Runtime::async_callback);
  if (async_status != 0) {
    uv_loop_close(&loop_);
    throw std::runtime_error("uv_async_init failed: " + uv_message(async_status));
  }
  auto ready = ready_.get_future();
  thread_ = std::thread([this] {
    thread_id_ = std::this_thread::get_id();
    active_runtime = this;
    ready_.set_value();
    uv_run(&loop_, UV_RUN_DEFAULT);
    active_runtime = nullptr;
  });
  ready.wait();
}

Runtime::~Runtime() { stop(); }

void Runtime::post_remote(std::function<void()> callback) {
  if (!callback) return;
  {
    std::lock_guard lock(queue_mutex_);
    if (stopping_) return;
    queue_.push_back(std::move(callback));
  }
  uv_async_send(&async_);
}

void Runtime::async_callback(uv_async_t *handle) {
  static_cast<Runtime *>(handle->data)->drain();
}

void Runtime::drain() {
  // Swap whole batches under the lock and run them on the loop. Small
  // batches reuse the two vectors without allocating on every wake-up.
  {
    std::lock_guard lock(queue_mutex_);
    std::swap(drain_scratch_, queue_);
  }
  for (auto &callback : drain_scratch_) {
    try {
      callback();
    } catch (...) {
    }
  }
  // Bound the storage retained by each batch after a burst of remote posts.
  // Destroy callbacks outside the lock, including on the release path.
  constexpr std::size_t retained = 4096 / sizeof(std::function<void()>);
  if (drain_scratch_.capacity() > retained)
    decltype(drain_scratch_){}.swap(drain_scratch_);
  else
    drain_scratch_.clear();
}

void Runtime::stop() {
  if (stopping_.exchange(true)) {
    if (thread_.joinable() && !on_loop_thread()) thread_.join();
    return;
  }
  {
    std::lock_guard lock(queue_mutex_);
    queue_.push_back([this] {
      if (!uv_is_closing(reinterpret_cast<uv_handle_t *>(&async_)))
        uv_close(reinterpret_cast<uv_handle_t *>(&async_), nullptr);
    });
  }
  uv_async_send(&async_);
  if (thread_.joinable() && !on_loop_thread()) thread_.join();
  uv_loop_close(&loop_);
}

bool Runtime::on_loop_thread() const noexcept {
  return thread_id_ == std::this_thread::get_id();
}

Runtime *current_runtime() noexcept { return active_runtime; }

bool after_read(std::coroutine_handle<> continuation) noexcept {
  if (!following_read || *following_read) return false;
  *following_read = continuation;
  return true;
}

void stop_runtime(std::shared_ptr<Runtime> runtime) noexcept {
  if (!runtime) return;
  if (!runtime->on_loop_thread()) {
    runtime->stop();
    return;
  }
  try {
    auto shutdown_runtime = runtime;
    std::thread([shutdown_runtime = std::move(shutdown_runtime)] {
      shutdown_runtime->stop();
    }).detach();
    runtime.reset();
  } catch (...) {
    // Retain the runtime if the shutdown handoff cannot allocate a thread. This
    // is preferable to destroying a live libuv loop from its own callback.
    static std::mutex retained_mutex;
    static std::vector<std::shared_ptr<Runtime>> retained;
    std::lock_guard lock(retained_mutex);
    retained.push_back(std::move(runtime));
  }
}

bool Connection::PendingRead::await_suspend(std::coroutine_handle<> handle) {
  continuation = handle;
  if (connection->runtime_->on_loop_thread()) return start();
  auto runtime = connection->runtime_;
  runtime->post([this, handle] {
    if (!start()) handle.resume();
  });
  return true;
}

Result<Connection::ReadChunk> Connection::PendingRead::await_resume() {
  if (completion) return std::move(*completion);
  if (concurrent) return ErrorInfo{Error::read, "Concurrent reads are not supported"};
  if (start_error)
    return ErrorInfo{Error::read, "Unable to start read: " + uv_message(start_error),
                     start_error};
  return ReadChunk::closed();
}

bool Connection::PendingRead::start() {
  if (!connection->open()) return false;
  if (connection->pending_read_) {
    concurrent = true;
    return false;
  }
  // The running Task keeps this awaiter alive until it is resumed. libuv
  // stores the connection, and completion unlinks the awaiter before resuming.
  connection->pending_read_ = this;
  uv_timer_start(&connection->read_timer_, &Connection::read_timeout,
                 timeout_ms(timeout), 0);
  const int status = uv_read_start(
      reinterpret_cast<uv_stream_t *>(&connection->tcp_),
      &Connection::allocate, &Connection::read_callback);
  if (status != 0) {
    connection->pending_read_ = nullptr;
    uv_timer_stop(&connection->read_timer_);
    start_error = status;
    return false;
  }
  return true;
}

struct Connection::PendingConnect {
  struct Lookup {
    uv_getaddrinfo_t request{};
    std::string service;
  };
  Lookup *lookup{nullptr};
  uv_connect_t connector{};
  std::shared_ptr<PendingConnect> self_keep;
  std::shared_ptr<Connection> connection;
  std::coroutine_handle<> continuation;
  Result<std::shared_ptr<Connection>> result{
      ErrorInfo{Error::internal, "Connect not completed"}};
  std::string host;
  // Resolved candidates stay alive while the caller walks the list. libuv binds
  // a socket to one address family on first use, so each candidate is attempted
  // on its own connection instead of reusing a handle across families.
  struct FreeAddresses {
    void operator()(addrinfo *value) const noexcept { uv_freeaddrinfo(value); }
  };
  std::unique_ptr<addrinfo, FreeAddresses> addresses;
  const sockaddr *address{nullptr};
  addrinfo *next{nullptr};
  bool completed{false};
};

Connection::Connection(std::shared_ptr<Runtime> runtime)
    : runtime_(std::move(runtime)) {}

Connection::~Connection() {
#ifdef CHHTTP_HAS_TLS
  if (ssl_) SSL_free(ssl_);
#endif
}

namespace {

// Keep the selected address or the resolver request in the same allocation
// as its owner. A late callback may outlive the connect coroutine.
template <typename Address>
auto literal_connect(const Address &value) {
  struct Direct : Connection::PendingConnect { Address storage; };
  auto pending = std::make_shared<Direct>();
  pending->storage = value;
  pending->address = reinterpret_cast<const sockaddr *>(&pending->storage);
  return pending;
}

std::shared_ptr<Connection::PendingConnect> prepare_connect(
    const std::string &host, std::uint16_t port) {
  // Let the system resolver handle scoped IPv6 and noncanonical forms.
  if (host.find(':') != std::string::npos) {
    sockaddr_in6 address{};
    if (host.find('%') == std::string::npos &&
        uv_ip6_addr(host.c_str(), port, &address) == 0)
      return literal_connect(address);
  } else if (!host.empty() && host.front() >= '0' && host.front() <= '9') {
    sockaddr_in address{};
    if (uv_ip4_addr(host.c_str(), port, &address) == 0)
      return literal_connect(address);
  }
  struct Resolving : Connection::PendingConnect { Lookup dns; };
  auto pending = std::make_shared<Resolving>();
  pending->dns.service = std::to_string(port);
  pending->lookup = &pending->dns;
  return pending;
}

std::string describe_address(const sockaddr *address) {
  char text[INET6_ADDRSTRLEN]{};
  if (address && address->sa_family == AF_INET)
    uv_ip4_name(reinterpret_cast<const sockaddr_in *>(address), text, sizeof(text));
  else if (address && address->sa_family == AF_INET6)
    uv_ip6_name(reinterpret_cast<const sockaddr_in6 *>(address), text, sizeof(text));
  return text;
}

void start_tcp_connect(Connection::PendingConnect *pending) {
  auto connection = pending->connection;
  pending->connector.data = pending;
  const int status = uv_tcp_connect(
      &pending->connector, &connection->tcp_, pending->address,
      [](uv_connect_t *request, int status) {
        auto *pending = static_cast<Connection::PendingConnect *>(request->data);
        auto self = pending->self_keep;
        auto connection = pending->connection;
        if (!pending->completed) {
          if (status == 0)
            connection->finish_connect(connection);
          else
            connection->finish_connect(ErrorInfo{
                Error::connect,
                "Unable to connect to " + pending->host + " (" +
                    describe_address(pending->address) + "): " +
                    uv_message(status),
                status});
        }
        pending->self_keep.reset();
      });
  if (status != 0) {
    connection->finish_connect(ErrorInfo{
        Error::connect,
        "Unable to start connection to " + pending->host + " (" +
            describe_address(pending->address) + "): " + uv_message(status),
        status});
    pending->self_keep.reset();
  }
}

struct ConnectAwaiter {
  const std::shared_ptr<Connection::PendingConnect> &pending;
  std::chrono::milliseconds timeout;
  const std::function<void(const std::shared_ptr<Connection> &)> &observer;

  bool await_ready() const noexcept { return false; }
  bool await_suspend(std::coroutine_handle<> continuation) {
    // connect() has already switched to the owning loop. An observer may
    // close the socket synchronously, before there is anything to await.
    start();
    if (pending->completed) return false;
    pending->continuation = continuation;
    return true;
  }

  void start() {
    auto *connection = pending->connection.get();
    connection->self_keep_ = pending->connection;
    int status = connection->initialize_on_loop();
    if (status != 0) {
      connection->pending_connect_ = pending;
      connection->finish_connect(ErrorInfo{Error::connect,
                                            "Unable to initialize TCP: " +
                                                uv_message(status),
                                            status});
      return;
    }
    connection->pending_connect_ = pending;
    pending->self_keep = pending;
    if (observer) observer(pending->connection);
    if (pending->completed) {
      pending->self_keep.reset();
      return;
    }
    uv_timer_start(&connection->read_timer_, &Connection::read_timeout,
                   timeout_ms(timeout), 0);

    if (!pending->lookup) {
      start_tcp_connect(pending.get());
      return;
    }

    pending->lookup->request.data = pending.get();
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;
    const int resolve_status = uv_getaddrinfo(
        connection->runtime_->loop(), &pending->lookup->request,
        [](uv_getaddrinfo_t *request, int resolve_status, addrinfo *addresses) {
          auto *pending = static_cast<Connection::PendingConnect *>(request->data);
          auto self = pending->self_keep;
          auto connection = pending->connection;
          pending->lookup = nullptr;
          pending->addresses.reset(addresses);
          if (pending->completed) {
            pending->self_keep.reset();
            return;
          }
          if (resolve_status != 0 || !addresses) {
            connection->finish_connect(ErrorInfo{
                Error::resolve,
                "Unable to resolve " + pending->host + ": " +
                    uv_message(resolve_status),
                resolve_status});
            pending->self_keep.reset();
            return;
          }
          pending->address = addresses->ai_addr;
          pending->next = addresses->ai_next;
          start_tcp_connect(pending);
        },
        pending->host.c_str(), pending->lookup->service.c_str(), &hints);
    if (resolve_status != 0) {
      connection->finish_connect(ErrorInfo{
          Error::resolve,
          "Unable to start DNS resolution: " + uv_message(resolve_status),
          resolve_status});
      pending->self_keep.reset();
    }
  }
  Result<std::shared_ptr<Connection>> await_resume() {
    return std::move(pending->result);
  }
};

} // namespace

Task<Result<std::shared_ptr<Connection>>>
Connection::connect(std::shared_ptr<Runtime> runtime, std::string host,
                    std::uint16_t port,
                    std::chrono::milliseconds timeout,
                    std::function<void(const std::shared_ptr<Connection> &)>
                        on_created) {
  if (!runtime->on_loop_thread()) co_await resume_on(runtime);
  // A host name can resolve to several addresses, and the first one is not
  // always reachable (for example when IPv6 is not routable). Walk the list so
  // a resolved-but-unreachable address cannot fail the whole request, and give
  // the remaining attempts the remaining share of the caller's budget.
  const auto deadline = std::chrono::steady_clock::now() +
                        std::max(timeout, std::chrono::milliseconds(1));
  auto pending = prepare_connect(host, port);
  pending->host = std::move(host);
  for (;;) {
    const auto remaining = std::chrono::ceil<std::chrono::milliseconds>(
        deadline - std::chrono::steady_clock::now());
    if (remaining <= std::chrono::milliseconds::zero())
      co_return ErrorInfo{Error::timeout, "Connection attempt timed out"};
    pending->connection = std::make_shared<Connection>(runtime);
    auto attempt = co_await ConnectAwaiter{pending, remaining, on_created};
    // A cancellation or timeout belongs to the caller, not the address.
    if (attempt || !pending->next || attempt.error().code == Error::cancelled ||
        attempt.error().code == Error::timeout)
      co_return attempt;

    auto next = std::make_shared<PendingConnect>();
    next->host = std::move(pending->host);
    next->addresses = std::move(pending->addresses);
    next->address = pending->next->ai_addr;
    next->next = pending->next->ai_next;
    pending = std::move(next);
  }
}

void Connection::finish_connect(Result<std::shared_ptr<Connection>> result) {
  auto pending = std::exchange(pending_connect_, {});
  if (!pending || pending->completed) return;
  pending->completed = true;
  if (read_timer_initialized_) uv_timer_stop(&read_timer_);
  pending->result = std::move(result);
  auto continuation = pending->continuation;
  if (pending->result)
    open_.store(true, std::memory_order_release);
  else
    close_on_loop();
  if (continuation) continuation.resume();
}

int Connection::initialize_on_loop() {
  int status = uv_tcp_init(runtime_->loop(), &tcp_);
  if (status != 0) return status;
  ++runtime_->sockets_;
  tcp_initialized_ = true;
  tcp_.data = this;
  status = uv_timer_init(runtime_->loop(), &read_timer_);
  if (status != 0) return status;
  read_timer_initialized_ = true;
  read_timer_.data = this;
  status = uv_timer_init(runtime_->loop(), &write_timer_);
  if (status != 0) return status;
  write_timer_initialized_ = true;
  write_timer_.data = this;
  return 0;
}

std::shared_ptr<Connection>
Connection::accept(std::shared_ptr<Runtime> runtime, uv_stream_t *listener) {
  auto connection = std::make_shared<Connection>(std::move(runtime));
  connection->self_keep_ = connection;
  const int status = connection->initialize_on_loop();
  if (status != 0) {
    connection->close_on_loop();
    return {};
  }
  if (uv_accept(listener, reinterpret_cast<uv_stream_t *>(&connection->tcp_)) !=
      0) {
    connection->close_on_loop();
    return {};
  }
  connection->open_.store(true, std::memory_order_release);
  sockaddr_storage peer{};
  int peer_size = sizeof(peer);
  if (uv_tcp_getpeername(&connection->tcp_, reinterpret_cast<sockaddr *>(&peer),
                         &peer_size) == 0) {
    char address[INET6_ADDRSTRLEN]{};
    if (peer.ss_family == AF_INET) {
      auto *value = reinterpret_cast<sockaddr_in *>(&peer);
      uv_ip4_name(value, address, sizeof(address));
      connection->remote_port_ = ntohs(value->sin_port);
    } else if (peer.ss_family == AF_INET6) {
      auto *value = reinterpret_cast<sockaddr_in6 *>(&peer);
      uv_ip6_name(value, address, sizeof(address));
      connection->remote_port_ = ntohs(value->sin6_port);
    }
    connection->remote_address_ = address;
  }
  return connection;
}

namespace {

enum class WriteProbe { complete, deferred, incomplete };
constexpr unsigned write_budget = 64;
constexpr unsigned write_cost(std::size_t size) {
  return size > 16 * 1024 ? 16 : 1;
}

uv_buf_t write_buffer(std::string_view bytes) noexcept {
  uv_buf_t buffer;
  buffer.base = const_cast<char *>(bytes.data());
  buffer.len = static_cast<decltype(buffer.len)>(bytes.size());
  return buffer;
}

// uv_try_write reports a byte count across both buffers. Rebuild the
// unsent range even when the partial write ended inside the second buffer.
unsigned write_buffers(uv_buf_t *buffers, std::string_view head,
                       std::string_view body, std::size_t offset) {
  if (offset >= head.size() && !body.empty()) {
    buffers[0] = write_buffer(body.substr(offset - head.size()));
    return 1;
  }
  buffers[0] = write_buffer(head.substr(offset));
  if (body.empty()) return 1;
  buffers[1] = write_buffer(body);
  return 2;
}

WriteProbe try_buffers(Connection &connection, uv_buf_t *buffers, unsigned count,
                       std::size_t size, unsigned cost, std::size_t &offset, WriteStatus &error) {
  const int status = uv_try_write(reinterpret_cast<uv_stream_t *>(&connection.tcp_),
                                 buffers, count);
  if (status >= 0) {
    offset = static_cast<std::size_t>(status);
    connection.immediate_writes_ += cost;
    return offset == size ? WriteProbe::complete : WriteProbe::incomplete;
  }
  if (status == UV_EAGAIN || status == UV_ENOSYS) return WriteProbe::incomplete;
  error = {WriteStatus::failed, status};
  return WriteProbe::complete;
}

template <bool Stream = false>
WriteProbe probe_tcp_write(Connection &connection, std::string_view data,
                           std::size_t &offset, WriteStatus &error,
                           std::string_view tail = {}) {
  if (!connection.open()) {
    error = {WriteStatus::closed};
    return WriteProbe::complete;
  }
  if (connection.pending_write_) {
    error = {WriteStatus::busy};
    return WriteProbe::complete;
  }
  // Only the stream probe supplies a bare chunk prefix and payload.
  // A shared loop keeps the smaller limit so other sockets can run.
  const bool chunked = Stream && !tail.empty();
  const auto size = data.size() + tail.size() + (chunked ? 2 : 0);
  if (connection.immediate_writes_ >= write_budget ||
      (size > WriteAwaiter::chunk_threshold &&
       (size > WriteAwaiter::probe_limit || !connection.sole_socket())))
    return WriteProbe::deferred;
  uv_buf_t buffers[Stream ? 3 : 2];
  auto count = write_buffers(buffers, data, tail, 0);
  if (chunked) buffers[count++] = write_buffer("\r\n");
  return try_buffers(connection, buffers, count, size, write_cost(size), offset, error);
}

} // namespace

ErrorInfo WriteStatus::error() const {
  switch (failure) {
  case closed: return {Error::write, "Connection is closed"};
  case busy: return {Error::write, "Concurrent writes are not supported"};
  case start_failed:
    return {Error::write, "Unable to start write: " + uv_message(status), status};
  case failed:
    return {Error::write, "Socket write failed: " + uv_message(status), status};
  case timeout: return {Error::timeout, "Socket write timed out", UV_ETIMEDOUT};
  case cancelled: return {Error::cancelled, "Connection closed"};
  default: return {};
  }
}

bool WriteAwaiter::probe_stream(bool chunked) {
  offset = 0;
  if (chunked) queue_chunk();
  // Probe a bounded prefix of a fixed-length stream. For a chunk, the
  // range is already bounded by the producer's 64 KiB block size.
  const std::string_view header(chunk_header.data(), chunk_header_size);
  const auto head = chunked ? header : data.substr(0, probe_payload);
  const auto state = probe_tcp_write<true>(*connection, head, offset, result,
                                            chunked ? data : std::string_view{});
  return state == WriteProbe::complete && (result || chunked || offset == data.size());
}

std::string WriteAwaiter::stream_suffix(std::string_view following) const {
  if (!chunk_header_size) return std::string(data.substr(offset));
  std::string bytes;
  bytes.reserve(chunk_header_size + data.size() + 2 - offset + following.size());
  auto skip = offset;
  for (auto part : {std::string_view(chunk_header.data(), chunk_header_size),
                    data, std::string_view("\r\n")}) {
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
  uv_buf_t buffers[blocks * 3 + 2];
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
  if (try_buffers(*connection, buffers, count, total, cost, offset, result) ==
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

bool WriteAwaiter::await_ready() {
  // A stream may already have tried the socket before acquiring its
  // lifetime guard. In that case queue only the unsent suffix.
  if (offset != unprobed) return false;
  offset = 0;
  return connection->on_loop_thread() &&
         probe_tcp_write(*connection, data, offset, result, tail) == WriteProbe::complete;
}

bool WriteAwaiter::await_suspend(std::coroutine_handle<> handle) {
  continuation = handle;
  owner = connection->shared_from_this();
  if (connection->on_loop_thread()) return start();
  auto runtime = connection->runtime();
  runtime->post([this] {
    if (!start()) continuation.resume();
  });
  return true;
}

bool WriteAwaiter::start(uv_write_t *submission) {
  if (!connection->open()) {
    result = {WriteStatus::closed};
    return false;
  }
  if (connection->pending_write_) {
    result = {WriteStatus::busy};
    return false;
  }
  if (!submission) {
    if (!request) request = std::make_unique<uv_write_t>();
    submission = request.get();
  }
  submission->data = this;
  connection->cleanup_scheduled_ = false;
  connection->pending_write_ = this;
  connection->immediate_writes_ = 0;
  uv_buf_t buffers[3];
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
  uv_timer_start(&connection->write_timer_, &Connection::write_timeout,
                 timeout_ms(timeout), 0);
  const int status = uv_write(
      submission, reinterpret_cast<uv_stream_t *>(&connection->tcp_),
      buffers, count, &Connection::write_callback);
  if (status == 0) return true;
  connection->pending_write_ = nullptr;
  uv_timer_stop(&connection->write_timer_);
  result = {WriteStatus::start_failed, status};
  return false;
}

Task<Result<Connection::ReadChunk>>
Connection::raw_read(std::chrono::milliseconds timeout, bool short_lived) {
  co_return co_await PendingRead{shared_from_this(), timeout, {}, nullptr, short_lived};
}

namespace {

char *try_read_block(bool short_lived) noexcept {
  if (short_lived) {
    for (unsigned i = 0; i < immediate_blocks; ++i) {
      const auto index = (preferred_block + i) % immediate_blocks;
      if (auto *bytes = read_blocks[index].acquire()) {
        preferred_block = index;
        return bytes;
      }
    }
  } else if (retained_block.test(std::memory_order_relaxed)) {
    return nullptr;
  }
  auto &last = read_blocks[immediate_blocks];
  auto *bytes = last.acquire();
  if (bytes && !short_lived && !last.retain()) {
    last.release();
    return nullptr;
  }
  return bytes;
}

} // namespace

bool Connection::ReadChunk::retain() noexcept {
  for (auto &slot : read_blocks)
    if (data() == slot.data) return slot.retain();
  // A heap fallback can be a full transport block for a tiny body.
  return false;
}

void Connection::ReadChunk::Release::operator()(char *bytes) const noexcept {
  for (auto &slot : read_blocks) {
    if (bytes == slot.data) {
      slot.release();
      return;
    }
  }
  delete[] bytes;
}

void Connection::allocate(uv_handle_t *handle, std::size_t suggested, uv_buf_t *buf) {
  const auto size = std::clamp<std::size_t>(suggested, 16 * 1024, read_block_size);
  auto *pending = static_cast<Connection *>(handle->data)->pending_read_;
  buf->base = pending ? try_read_block(pending->short_lived) : nullptr;
  if (!buf->base) buf->base = new (std::nothrow) char[size];
  buf->len = buf->base ? static_cast<decltype(buf->len)>(size) : 0;
}

void Connection::read_callback(uv_stream_t *stream, ssize_t count,
                               const uv_buf_t *buffer) {
  auto *connection = static_cast<Connection *>(stream->data);
  ReadChunk::Storage block(buffer->base);
  if (count > 0) {
    // A socket read already returned control to the loop. Count only
    // uninterrupted bursts of writes towards the fairness limit.
    connection->immediate_writes_ = 0;
    // A newly available pool slot can start the next request once
    // this read and all its continuations have fully unwound.
    std::coroutine_handle<> next{};
    auto *previous = std::exchange(following_read, &next);
    connection->finish_read(ReadChunk{std::move(block), static_cast<std::size_t>(count)});
    following_read = previous;
    if (next) next.resume();
    return;
  }
  if (count == UV_EOF) {
    connection->finish_read(Connection::ReadChunk::closed());
  } else if (count < 0) {
    connection->finish_read(ErrorInfo{
        Error::read, "Socket read failed: " + uv_message(static_cast<int>(count)),
        static_cast<int>(count)});
  }
}

#ifdef CHHTTP_HAS_TLS
namespace {
void release_idle_tls(SSL *ssl);
}
#endif

void Connection::schedule_http_cleanup() {
  if ((!http_input.large_for_idle() && !secure()) || !http_input.empty() ||
      !open() || pending_write_) return;
#ifdef CHHTTP_HAS_TLS
  if (ssl_ && (SSL_has_pending(ssl_) || BIO_ctrl_pending(SSL_get_rbio(ssl_))))
    return;
#endif
  // Reuse the inactive write timer between exchanges. Leave the read
  // timeout untouched. Hot connections reuse their buffers without churn.
  cleanup_scheduled_ = uv_timer_start(&write_timer_, [](uv_timer_t *timer) {
    auto *connection = static_cast<Connection *>(timer->data);
    connection->cleanup_scheduled_ = false;
    auto &input = connection->http_input;
    if (input.empty() && input.large_for_idle()) input = {};
#ifdef CHHTTP_HAS_TLS
    // OpenSSL retains buffers with pending data and recreates freed buffers
    // on the next read or write.
    if (connection->ssl_) release_idle_tls(connection->ssl_);
#endif
  }, 250, 0) == 0;
}

void Connection::cancel_http_cleanup() {
  if (!cleanup_scheduled_) return;
  cleanup_scheduled_ = false;
  if (!pending_write_ && !closing_) uv_timer_stop(&write_timer_);
}

void Connection::finish_read(Result<ReadChunk> result) {
  auto *pending = std::exchange(pending_read_, nullptr);
  if (!pending) return;
  if (cleanup_scheduled_) cancel_http_cleanup();
  uv_timer_stop(&read_timer_);
  // start() unlinks the pending read if uv_read_start fails.
  uv_read_stop(reinterpret_cast<uv_stream_t *>(&tcp_));
  // await_resume moves the result before this callback returns.
  pending->completion = &result;
  pending->continuation.resume();
}

void Connection::write_callback(uv_write_t *request, int status) {
  auto *pending = static_cast<WriteAwaiter *>(request->data);
  auto *connection = pending->connection;
  connection->pending_write_ = nullptr;
  if (!connection->closing_) uv_timer_stop(&connection->write_timer_);
  if (status != 0 && !pending->result)
    pending->result = {WriteStatus::failed, status};
  pending->continuation.resume();
}

void Connection::read_timeout(uv_timer_t *timer) {
  auto *connection = static_cast<Connection *>(timer->data);
  if (connection->pending_connect_) {
    auto pending = connection->pending_connect_;
    if (pending->lookup)
      uv_cancel(reinterpret_cast<uv_req_t *>(&pending->lookup->request));
    connection->finish_connect(
        ErrorInfo{Error::timeout, "Connection attempt timed out", UV_ETIMEDOUT});
  } else {
    connection->finish_read(
        ErrorInfo{Error::timeout, "Socket read timed out", UV_ETIMEDOUT});
  }
  connection->close_on_loop();
}

void Connection::write_timeout(uv_timer_t *timer) {
  auto *connection = static_cast<Connection *>(timer->data);
  if (auto *pending = connection->pending_write_)
    pending->result = {WriteStatus::timeout};
  connection->close_on_loop();
}

#ifdef CHHTTP_HAS_TLS
namespace {

// Large transfers on different connections often alternate on the same loop.
// Keep one reference per direction so the next socket can reuse empty storage.
// Each socket retains its own BIO, retry settings and any pending ciphertext.
struct LastBio {
  BIO *last = nullptr;

  ~LastBio() { BIO_free(last); }

  void forget(BIO *bio) {
    if (last == bio) BIO_free(std::exchange(last, nullptr));
  }

  static BUF_MEM *drained(BIO *bio) {
    BUF_MEM *storage = nullptr;
    if (BIO_ctrl_pending(bio) || BIO_get_close(bio) != BIO_CLOSE ||
        BIO_get_mem_ptr(bio, &storage) <= 0 ||
        !storage || storage->length)
      return nullptr;
    return storage;
  }

  void take(BIO *bio) {
    if (bio == last || BIO_method_type(bio) != BIO_TYPE_MEM || BIO_up_ref(bio) != 1)
      return;
    auto *previous = std::exchange(last, bio);
    if (!previous) return;
    auto *storage = drained(previous);
    if (storage && storage->max >= tls_record_size) {
      auto *destination = drained(bio);
      if (destination && destination->max < tls_record_size)
        transfer(previous, storage, bio);
    }
    BIO_free(previous);
  }

  static void transfer(BIO *from, BUF_MEM *storage, BIO *to) {
    // Detach only after a replacement exists. BIO_NOCLOSE keeps the old
    // storage alive until the receiving BIO takes ownership.
    ERR_set_mark();
    if (auto *empty = BUF_MEM_new()) {
      if (BIO_set_close(from, BIO_NOCLOSE) > 0 &&
          BIO_set_mem_buf(from, empty, BIO_CLOSE) > 0) {
        if (BIO_set_mem_buf(to, storage, BIO_CLOSE) <= 0) BUF_MEM_free(storage);
      } else {
        BIO_set_close(from, BIO_CLOSE);
        BUF_MEM_free(empty);
      }
    }
    ERR_pop_to_mark();
  }
};

thread_local LastBio last_input, last_output;

// OpenSSL can release its idle record buffers while the transport BIOs
// still retain peak capacity. Replace only empty, owned memory buffers.
void release_idle_tls(SSL *ssl) {
  if (!SSL_free_buffers(ssl)) return;
  for (auto *bio : {SSL_get_rbio(ssl), SSL_get_wbio(ssl)}) {
    if (!bio || BIO_method_type(bio) != BIO_TYPE_MEM) continue;
    auto *storage = LastBio::drained(bio);
    if (!storage || storage->max < tls_record_size) continue;
    ERR_set_mark();
    if (auto *empty = BUF_MEM_new()) {
      if (BIO_set_mem_buf(bio, empty, BIO_CLOSE) <= 0) BUF_MEM_free(empty);
    }
    ERR_pop_to_mark();
  }
}

// Finish using the record buffer before any coroutine can suspend. A read
// may need to flush TLS output even when it has already produced plaintext.
int read_tls_record(SSL *ssl, Connection::ReadChunk &chunk, bool short_lived) {
  // read_tls_input has returned the encrypted block. Reuse an available
  // slot for plaintext, falling back to an exact copy under contention.
  static_assert(Connection::tls_scratch_size <= read_block_size);
  Connection::ReadChunk::Storage block(try_read_block(short_lived));
  std::array<char, Connection::tls_scratch_size> scratch;
  auto *output = block ? block.get() : scratch.data();
  std::size_t count = 0;
  const int status = SSL_read_ex(ssl, output, scratch.size(), &count);
  if (status != 1) return SSL_get_error(ssl, status);
  chunk = block ? Connection::ReadChunk{std::move(block), count}
                : Connection::ReadChunk::copy_of({output, count});
  return SSL_ERROR_NONE;
}

Result<bool> feed_tls(SSL *ssl, std::string_view input, Error phase) {
  auto *bio = SSL_get_rbio(ssl);
  if (input.size() >= tls_record_size) last_input.take(bio);
  if (BIO_write(bio, input.data(), static_cast<int>(input.size())) <= 0)
    return ErrorInfo{phase, phase == Error::tls_handshake
                                ? "Unable to feed TLS handshake"
                                : "Unable to feed TLS input"};
  return true;
}

} // namespace

auto Connection::read_tls_input(std::chrono::milliseconds timeout, Error phase) {
  return read_immediate(timeout, [this, phase](std::string_view input) {
    return feed_tls(ssl_, input, phase);
  });
}

namespace {
constexpr int unread_record = -1;

// A read may borrow the caller's socket wait once. Further waits (a
// split record, TLS control traffic or a required flush) belong to read_next.
template <class Attempt>
Attempt read_record(Connection &socket, std::chrono::milliseconds timeout,
                    bool short_lived, const std::function<bool()> *cancelled) {
  Connection::ReadChunk chunk;
  const int ssl_error = read_tls_record(socket.ssl_, chunk, short_lived);
  const bool flush = BIO_ctrl_pending(SSL_get_wbio(socket.ssl_)) != 0;
  if constexpr (std::is_same_v<Attempt, Connection::RecordInput>) {
    if (ssl_error == SSL_ERROR_WANT_READ && !flush) {
      // Ciphertext is consumed synchronously, even with an awaited consumer.
      Connection::PendingRead input{socket.shared_from_this(), timeout, {}, nullptr, true};
      input.retain_plaintext = !short_lived;
      return input;
    }
  }
  if (chunk.empty() || flush)
    return socket.read_next(timeout, short_lived, cancelled, std::move(chunk), ssl_error);
  if (cancelled && *cancelled && (*cancelled)())
    return Connection::failed_read({Error::cancelled, "Request cancelled"});
  return Connection::ReadAttempt(std::move(chunk));
}
} // namespace

Connection::RecordInput Connection::read_encrypted(
    std::chrono::milliseconds timeout, bool short_lived) {
  if (!on_loop_thread()) return read(timeout, short_lived);
  return read_record<RecordInput>(*this, timeout, short_lived, nullptr);
}

Task<Result<Connection::ReadChunk>> Connection::read_next(
    std::chrono::milliseconds timeout, bool short_lived,
    const std::function<bool()> *cancelled, ReadChunk chunk, int ssl_error) {
  if (!runtime_->on_loop_thread()) co_await resume_on(runtime_);
  if (ssl_) {
    const auto stopped = [&] { return cancelled && *cancelled && (*cancelled)(); };
    if (ssl_error == unread_record) {
      if (stopped()) co_return ErrorInfo{Error::cancelled, "Request cancelled"};
      ssl_error = read_tls_record(ssl_, chunk, short_lived);
    }
    ErrorInfo error;
    for (;;) {
      if (chunk.empty() && ssl_error != SSL_ERROR_WANT_READ &&
          ssl_error != SSL_ERROR_WANT_WRITE && ssl_error != SSL_ERROR_ZERO_RETURN) {
        const auto code = ssl_error == SSL_ERROR_NONE ? 0L : static_cast<long>(ERR_get_error());
        error = {Error::read, "TLS read failed", ssl_error, code};
      }
      if (BIO_ctrl_pending(SSL_get_wbio(ssl_)) != 0) {
        if (auto flushed = co_await flush_tls(timeout)) error = std::move(flushed);
      }
      if (error || !chunk.empty()) break;
      if (ssl_error == SSL_ERROR_ZERO_RETURN) {
        chunk.eof = true;
        break;
      }
      if (ssl_error == SSL_ERROR_WANT_READ) {
        auto encrypted = co_await read_tls_input(timeout, Error::read);
        if (!encrypted) {
          error = encrypted.error();
          break;
        }
        if (!*encrypted) {
          chunk.eof = true;
          break;
        }
      }
      ssl_error = read_tls_record(ssl_, chunk, short_lived);
    }
    // HTTP checks cancellation around a whole read, with timeouts taking
    // precedence over cancellation.
    if (cancelled && error.code == Error::timeout)
      error.message = "Socket read timed out";
    else if (stopped())
      co_return ErrorInfo{Error::cancelled, "Request cancelled"};
    if (error) co_return error;
    co_return chunk;
  }
  co_return co_await PendingRead{shared_from_this(), timeout, {}, nullptr, short_lived};
}
#endif

Task<Result<Connection::ReadChunk>> Connection::read(
    std::chrono::milliseconds timeout, bool short_lived,
    [[maybe_unused]] const std::function<bool()> *cancelled) {
#ifdef CHHTTP_HAS_TLS
  if (!on_loop_thread() || secure())
    return read_next(timeout, short_lived, cancelled, {}, unread_record);
#endif
  return raw_read(timeout, short_lived);
}

Task<Result<Connection::ReadChunk>> Connection::failed_read(ErrorInfo error) {
  co_return error;
}

Connection::ReadAttempt Connection::RecordInput::await_resume() {
  if (auto *result = std::get_if<ReadAttempt>(&state)) return std::move(*result);
  auto &pending = std::get<PendingRead>(state);
  auto bytes = pending.await_resume();
  if (!bytes) return failed_read(bytes.error());
#ifdef CHHTTP_HAS_TLS
  if (!bytes->eof && pending.connection->ssl_) {
    auto &socket = *pending.connection;
    if (auto fed = feed_tls(socket.ssl_, bytes->view(), Error::read); !fed)
      return failed_read(fed.error());
    // Release the ciphertext block for reuse by the plaintext read.
    *bytes = {};
    return socket.start_read(pending.timeout, !pending.retain_plaintext);
  }
#endif
  return std::move(*bytes);
}

Connection::ReadAttempt Connection::start_read(
    std::chrono::milliseconds timeout, bool short_lived,
    const std::function<bool()> *cancelled) {
#ifdef CHHTTP_HAS_TLS
  if (on_loop_thread() && ssl_) {
    if (cancelled && *cancelled && (*cancelled)())
      return failed_read({Error::cancelled, "Request cancelled"});
    return read_record<ReadAttempt>(*this, timeout, short_lived, cancelled);
  }
#endif
  return read(timeout, short_lived, cancelled);
}

Task<ErrorInfo> Connection::write(std::string data,
                                  std::chrono::milliseconds timeout) {
  return write_impl(std::move(data), timeout);
}

Task<ErrorInfo> Connection::write_buffered(std::string_view data,
                                           std::chrono::milliseconds timeout) {
  return write_impl(data, timeout);
}

#ifdef CHHTTP_HAS_TLS
Connection::TlsWriteResult Connection::submit_tls(std::string_view &input) {
  const auto offered = std::min<std::size_t>(input.size(), 64 * 1024);
  std::size_t count = 0;
  if (offered >= tls_record_size) last_output.take(SSL_get_wbio(ssl_));
  const int status = SSL_write_ex(ssl_, input.data(), offered, &count);
  if (status == 1) {
    input.remove_prefix(count);
    return {SSL_ERROR_NONE, 0};
  }
  const int error = SSL_get_error(ssl_, status);
  const auto code = error == SSL_ERROR_WANT_READ || error == SSL_ERROR_WANT_WRITE
                        ? 0 : ERR_get_error();
  return {error, static_cast<long>(code)};
}

namespace {
Task<ErrorInfo> failed_write(ErrorInfo error) { co_return error; }
} // namespace

Connection::BufferedWrite Connection::stage_tls_record(
    std::string_view data, std::chrono::milliseconds timeout) {
  const bool drain = data.size() >= 3 * tls_record_size;
  const auto step = submit_tls(data);
  if (step.error != SSL_ERROR_NONE || !data.empty())
    return write_impl(std::string(data), timeout, step);
  // Drain complete transport blocks before the next record would grow
  // the BIO. Keep the short tail for the caller's final flush.
  if (drain) {
    ErrorInfo error;
    bool skip_probe = false;
    if (!try_flush_tls(error, skip_probe, true)) return flush_tls(timeout, skip_probe);
    if (error) return failed_write(std::move(error));
  }
  return {};
}
#endif

Connection::BufferedWrite Connection::start_write(
    std::string_view data, std::chrono::milliseconds timeout, Lifetime lifetime) {
#ifdef CHHTTP_HAS_TLS
  if (on_loop_thread() && ssl_ && !data.empty() && data.size() <= 64 * 1024) {
    const auto step = submit_tls(data);
    if (step.error != SSL_ERROR_NONE || !data.empty()) {
      // An unsuccessful submit leaves the entire offered range intact.
      // After a partial success only the unconsumed suffix is needed.
      if (lifetime == Lifetime::transient)
        return write_impl(std::string(data), timeout, step);
      return write_impl(data, timeout, step);
    }
    ErrorInfo error;
    bool skip_probe = false;
    if (!try_flush_tls(error, skip_probe)) return flush_tls(timeout, skip_probe);
    if (error) return failed_write(std::move(error));
    return {};
  }
#endif
  if (lifetime == Lifetime::transient) return write(std::string(data), timeout);
  return write_buffered(data, timeout);
}

template <class Bytes>
Task<ErrorInfo> Connection::write_impl(
    Bytes data, std::chrono::milliseconds timeout,
    [[maybe_unused]] std::optional<TlsWriteResult> submitted) {
  if (!runtime_->on_loop_thread()) co_await resume_on(runtime_);
#ifdef CHHTTP_HAS_TLS
  if (ssl_) {
    std::string_view input(data);
    while (!input.empty()) {
      if (!submitted) submitted = submit_tls(input);
      ErrorInfo flushed;
      bool skip_probe = false;
      if (!try_flush_tls(flushed, skip_probe))
        flushed = co_await flush_tls(timeout, skip_probe);
      if (flushed) co_return flushed;
      if (submitted->error == SSL_ERROR_WANT_READ) {
        auto encrypted = co_await read_tls_input(timeout, Error::write);
        if (!encrypted) co_return encrypted.error();
        if (!*encrypted)
          co_return ErrorInfo{Error::write, "TLS peer closed during write"};
      } else if (submitted->error != SSL_ERROR_NONE &&
                 submitted->error != SSL_ERROR_WANT_WRITE) {
        co_return ErrorInfo{Error::write, "TLS write failed", submitted->error, submitted->code};
      }
      submitted.reset();
    }
    if (BIO_ctrl_pending(SSL_get_wbio(ssl_)) != 0)
      co_return co_await flush_tls(timeout);
    co_return ErrorInfo{};
  }
#endif
  if (data.empty()) co_return ErrorInfo{};
  co_return co_await WriteAwaiter{this, data, timeout};
}

ErrorInfo Connection::set_no_delay(bool enabled) {
  if (!runtime_->on_loop_thread())
    return ErrorInfo{Error::internal,
                     "TCP options must be set on the owning libuv loop"};
  const int status = uv_tcp_nodelay(&tcp_, enabled ? 1 : 0);
  if (status != 0)
    return ErrorInfo{Error::connect,
                     "Unable to configure TCP_NODELAY: " + uv_message(status),
                     status};
  return {};
}

#ifdef CHHTTP_HAS_TLS
ErrorInfo Connection::enable_tls(SSL_CTX *context, bool server,
                                 std::string_view server_name) {
  if (!runtime_->on_loop_thread())
    return ErrorInfo{Error::tls_configuration,
                     "TLS must be initialized on the owning libuv loop"};
  ssl_ = SSL_new(context);
  if (!ssl_)
    return ErrorInfo{Error::tls_configuration, "Unable to allocate TLS state",
                     0, static_cast<long>(ERR_get_error())};
  // A transient TLS write may need a private copy on WANT_READ/WRITE.
  // Retries still supply exactly the same bytes and length.
  SSL_set_mode(ssl_, SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER);
  BIO *input = BIO_new(BIO_s_mem());
  BIO *output = BIO_new(BIO_s_mem());
  if (!input || !output) {
    if (input) BIO_free(input);
    if (output) BIO_free(output);
    SSL_free(ssl_);
    ssl_ = nullptr;
    return ErrorInfo{Error::tls_configuration, "Unable to allocate TLS BIO"};
  }
  BIO_set_mem_eof_return(input, -1);
  BIO_set_mem_eof_return(output, -1);
  SSL_set_bio(ssl_, input, output);
  tls_server_ = server;
  if (server) {
    SSL_set_accept_state(ssl_);
  } else {
    SSL_set_connect_state(ssl_);
    if (!server_name.empty()) {
      const std::string name(server_name);
      std::array<unsigned char, 16> address{};
      const bool is_ip_address =
          uv_inet_pton(AF_INET, name.c_str(), address.data()) == 0 ||
          uv_inet_pton(AF_INET6, name.c_str(), address.data()) == 0;
      if (!is_ip_address &&
          SSL_set_tlsext_host_name(ssl_, name.c_str()) != 1)
        return ErrorInfo{Error::tls_configuration, "Unable to configure SNI"};
      X509_VERIFY_PARAM *parameters = SSL_get0_param(ssl_);
      const int configured =
          is_ip_address
              ? X509_VERIFY_PARAM_set1_ip_asc(parameters, name.c_str())
              : X509_VERIFY_PARAM_set1_host(parameters, name.c_str(), name.size());
      if (configured != 1)
        return ErrorInfo{Error::tls_configuration,
                         "Unable to configure TLS hostname verification"};
    }
  }
  return {};
}

bool Connection::try_flush_tls(ErrorInfo &error, bool &skip_probe, bool staging) {
  BIO *output = SSL_get_wbio(ssl_);
  for (;;) {
    char *data = nullptr;
    const auto pending = BIO_get_mem_data(output, &data);
    if (pending == 0) return true;
    if (pending < 0) return false;
    if (staging && static_cast<std::size_t>(pending) < tls_scratch_size) return true;

    // Only the synchronous probe borrows BIO storage. Keep the same block
    // size and fairness limit as flush_tls for multi-record writes.
    const auto size = std::min<std::size_t>(pending, tls_scratch_size);
    std::size_t sent = 0;
    WriteStatus write;
    const auto probed = probe_tcp_write(*this, {data, size}, sent, write);
    if (write) error = write.error();
    if (probed == WriteProbe::deferred) return false;
    const auto consumed = error ? size : sent;
    if (consumed != 0) {
      std::array<char, tls_scratch_size> discard;
      const auto count = static_cast<int>(consumed);
      if (BIO_read(output, discard.data(), count) != count && !error) {
        error = {Error::write, "Unable to consume sent TLS output"};
        return true;
      }
    }
    if (probed == WriteProbe::incomplete) {
      skip_probe = true;
      return false;
    }
    if (error || size == static_cast<std::size_t>(pending)) return true;
  }
}

Task<ErrorInfo> Connection::flush_tls(std::chrono::milliseconds timeout,
                                     bool skip_probe) {
  BIO *output = SSL_get_wbio(ssl_);
  std::string ciphertext;
  std::unique_ptr<uv_write_t> request;
  while (const auto pending = BIO_ctrl_pending(output)) {
    const auto size = std::min<std::size_t>(pending, tls_scratch_size);
    if (ciphertext.size() < size) ciphertext.resize(size);
    const int count = BIO_read(output, ciphertext.data(), static_cast<int>(size));
    if (count <= 0) break;
    const std::string_view bytes(ciphertext.data(), static_cast<std::size_t>(count));
    WriteAwaiter write{this, bytes, timeout, skip_probe};
    write.request.swap(request);
    auto error = co_await write;
    write.request.swap(request);
    if (error) co_return error;
    skip_probe = false;
  }
  co_return ErrorInfo{};
}

Task<ErrorInfo> Connection::handshake(std::chrono::milliseconds timeout) {
  if (!ssl_)
    co_return ErrorInfo{Error::tls_configuration, "TLS is not initialized"};
  for (;;) {
    const int status = SSL_do_handshake(ssl_);
    const int ssl_error =
        status == 1 ? SSL_ERROR_NONE : SSL_get_error(ssl_, status);
    const auto tls_code =
        ssl_error != SSL_ERROR_NONE && ssl_error != SSL_ERROR_WANT_READ &&
                ssl_error != SSL_ERROR_WANT_WRITE
            ? ERR_get_error()
            : 0;
    if (auto flushed = co_await flush_tls(timeout)) co_return flushed;
    if (status == 1) co_return ErrorInfo{};
    if (ssl_error == SSL_ERROR_WANT_WRITE) continue;
    if (ssl_error == SSL_ERROR_WANT_READ) {
      auto encrypted = co_await read_tls_input(timeout, Error::tls_handshake);
      if (!encrypted) co_return encrypted.error();
      if (!*encrypted)
        co_return ErrorInfo{Error::tls_handshake, "TLS peer closed during handshake"};
      continue;
    }
    const long verification = SSL_get_verify_result(ssl_);
    if (!tls_server_ && verification != X509_V_OK)
      co_return ErrorInfo{Error::tls_verification,
                          X509_verify_cert_error_string(verification), ssl_error,
                          verification};
    co_return ErrorInfo{Error::tls_handshake, "TLS handshake failed", ssl_error,
                        static_cast<long>(tls_code)};
  }
}
#endif

void Connection::close() {
  if (!runtime_) return;
  open_.store(false, std::memory_order_release);
  auto self = shared_from_this();
  runtime_->post([self] { self->close_on_loop(); });
}

void Connection::close_on_loop() {
  if (closing_) return;
  closing_ = true;
#ifdef CHHTTP_HAS_TLS
  if (ssl_) {
    last_input.forget(SSL_get_rbio(ssl_));
    last_output.forget(SSL_get_wbio(ssl_));
  }
#endif
  open_.store(false, std::memory_order_release);
  if (pending_read_)
    finish_read(ErrorInfo{Error::cancelled, "Connection closed"});
  // uv_close cancels queued writes. Only the write callback may resume
  // the owner of their buffers, after libuv has finished using them.
  if (pending_write_ && !pending_write_->result)
    pending_write_->result = {WriteStatus::cancelled};
  if (pending_connect_)
    finish_connect(ErrorInfo{Error::cancelled, "Connection closed"});
  closing_handles_ = 0;
  const auto close_handle = [this](uv_handle_t *handle) {
    if (!uv_is_closing(handle)) {
      ++closing_handles_;
      uv_close(handle, &Connection::close_callback);
    }
  };
  if (tcp_initialized_) {
    --runtime_->sockets_;
    close_handle(reinterpret_cast<uv_handle_t *>(&tcp_));
  }
  if (read_timer_initialized_)
    close_handle(reinterpret_cast<uv_handle_t *>(&read_timer_));
  if (write_timer_initialized_)
    close_handle(reinterpret_cast<uv_handle_t *>(&write_timer_));
  if (closing_handles_ == 0) self_keep_.reset();
}

void Connection::close_callback(uv_handle_t *handle) {
  auto *connection = static_cast<Connection *>(handle->data);
  if (connection && --connection->closing_handles_ == 0)
    connection->self_keep_.reset();
}

bool Connection::open() const noexcept {
  return open_.load(std::memory_order_acquire);
}

bool Connection::secure() const noexcept {
#ifdef CHHTTP_HAS_TLS
  return ssl_ != nullptr;
#else
  return false;
#endif
}

std::string Connection::remote_address() const { return remote_address_; }
std::uint16_t Connection::remote_port() const noexcept { return remote_port_; }

Listener::Listener(std::shared_ptr<Runtime> runtime)
    : runtime_(std::move(runtime)) {}

Listener::~Listener() = default;

Result<std::shared_ptr<Listener>>
Listener::create(std::shared_ptr<Runtime> runtime, std::string host,
                 std::uint16_t port, int backlog, AcceptCallback callback,
                 bool reuse_address) {
  auto listener = std::shared_ptr<Listener>(new Listener(std::move(runtime)));
  std::promise<ErrorInfo> completed;
  auto future = completed.get_future();
  listener->runtime_->post([listener, host = std::move(host), port, backlog,
                            callback = std::move(callback),
                            reuse_address, &completed]() mutable {
    listener->self_keep_ = listener;
    sockaddr_storage address{};
    int status = host.find(':') != std::string::npos
                     ? uv_ip6_addr(host.c_str(), port,
                                   reinterpret_cast<sockaddr_in6 *>(&address))
                     : uv_ip4_addr(host.c_str(), port,
                                   reinterpret_cast<sockaddr_in *>(&address));
    if (status != 0) {
      listener->self_keep_.reset();
      completed.set_value(ErrorInfo{Error::connect,
                                    "Invalid listen address " + host + ": " +
                                        uv_message(status),
                                    status});
      return;
    }
    status = uv_tcp_init_ex(listener->runtime_->loop(), &listener->tcp_,
                            address.ss_family);
    if (status != 0) {
      listener->self_keep_.reset();
      completed.set_value(ErrorInfo{Error::internal,
                                    "Unable to initialize listener: " +
                                        uv_message(status),
                                    status});
      return;
    }
    listener->initialized_ = true;
    listener->tcp_.data = listener.get();
    if (reuse_address) {
      uv_os_fd_t descriptor{};
      status = uv_fileno(
          reinterpret_cast<const uv_handle_t *>(&listener->tcp_), &descriptor);
      if (status == 0) {
        const int enabled = 1;
#ifdef _WIN32
        if (setsockopt(reinterpret_cast<SOCKET>(descriptor), SOL_SOCKET,
                       SO_REUSEADDR,
                       reinterpret_cast<const char *>(&enabled),
                       sizeof(enabled)) != 0)
          status = uv_translate_sys_error(WSAGetLastError());
#else
        if (setsockopt(static_cast<int>(descriptor), SOL_SOCKET, SO_REUSEADDR,
                       &enabled, sizeof(enabled)) != 0)
          status = uv_translate_sys_error(errno);
#endif
      }
    }
    if (status == 0)
      status = uv_tcp_bind(&listener->tcp_,
                           reinterpret_cast<const sockaddr *>(&address), 0);
    if (status == 0) {
      listener->callback_ = std::move(callback);
      status = uv_listen(reinterpret_cast<uv_stream_t *>(&listener->tcp_), backlog,
                         &Listener::connection_callback);
    }
    if (status == 0) {
      sockaddr_storage bound{};
      int size = sizeof(bound);
      if (uv_tcp_getsockname(&listener->tcp_,
                             reinterpret_cast<sockaddr *>(&bound), &size) == 0) {
        listener->port_ = bound.ss_family == AF_INET
                              ? ntohs(reinterpret_cast<sockaddr_in *>(&bound)->sin_port)
                              : ntohs(reinterpret_cast<sockaddr_in6 *>(&bound)->sin6_port);
      }
      completed.set_value({});
    } else {
      completed.set_value(ErrorInfo{Error::connect,
                                    "Unable to listen on " + host + ": " +
                                        uv_message(status),
                                    status});
      listener->close();
    }
  });
  auto error = future.get();
  if (error) return error;
  return listener;
}

void Listener::connection_callback(uv_stream_t *server, int status) {
  if (status != 0) return;
  auto *listener = static_cast<Listener *>(server->data);
  auto connection = Connection::accept(listener->runtime_, server);
  if (connection && listener->callback_) listener->callback_(std::move(connection));
}

void Listener::close() {
  if (!runtime_) return;
  auto self = shared_from_this();
  runtime_->post([self] {
    if (!self->initialized_ || self->closing_) return;
    self->closing_ = true;
    uv_close(reinterpret_cast<uv_handle_t *>(&self->tcp_),
             &Listener::close_callback);
  });
}

void Listener::close_callback(uv_handle_t *handle) {
  auto *listener = static_cast<Listener *>(handle->data);
  listener->self_keep_.reset();
}

} // namespace chhttp::detail

namespace chhttp {
namespace {

struct SleepState {
  uv_timer_t timer{};
  std::shared_ptr<SleepState> self_keep;
  std::coroutine_handle<> continuation;
};

struct SleepAwaiter {
  std::chrono::milliseconds duration;
  std::shared_ptr<SleepState> state{std::make_shared<SleepState>()};
  bool await_ready() const noexcept { return duration.count() <= 0; }
  void await_suspend(std::coroutine_handle<> continuation) {
    state->continuation = continuation;
    if (auto *runtime = detail::current_runtime()) {
      state->self_keep = state;
      state->timer.data = state.get();
      uv_timer_init(runtime->loop(), &state->timer);
      uv_timer_start(
          &state->timer,
          [](uv_timer_t *timer) {
            uv_timer_stop(timer);
            uv_close(reinterpret_cast<uv_handle_t *>(timer), [](uv_handle_t *handle) {
              auto *state = static_cast<SleepState *>(handle->data);
              auto self = state->self_keep;
              state->self_keep.reset();
              state->continuation.resume();
            });
          },
          static_cast<std::uint64_t>(std::max<std::int64_t>(1, duration.count())),
          0);
    } else {
      auto state_copy = state;
      std::thread([state_copy, duration = duration] {
        std::this_thread::sleep_for(duration);
        state_copy->continuation.resume();
      }).detach();
    }
  }
  void await_resume() const noexcept {}
};

} // namespace

Task<void> sleep_for(std::chrono::milliseconds duration) {
  co_await SleepAwaiter{duration};
}

} // namespace chhttp
