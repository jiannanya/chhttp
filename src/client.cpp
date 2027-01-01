#include "detail.hpp"

#ifdef CHHTTP_HAS_TLS
#include <openssl/err.h>
#include <openssl/pem.h>
#ifdef _WIN32
#include <windows.h>
#include <wincrypt.h>
#endif
#endif

#include <fstream>
#include <map>
#include <mutex>
#include <unordered_map>

namespace chhttp::detail {

#ifdef CHHTTP_HAS_TLS
namespace {

bool load_windows_roots(SSL_CTX *context) {
#ifdef _WIN32
  HCERTSTORE store = CertOpenSystemStoreA(0, "ROOT");
  if (!store) return false;
  PCCERT_CONTEXT certificate_context = nullptr;
  X509_STORE *target = SSL_CTX_get_cert_store(context);
  while ((certificate_context =
              CertEnumCertificatesInStore(store, certificate_context)) != nullptr) {
    const unsigned char *encoded = certificate_context->pbCertEncoded;
    X509 *certificate = d2i_X509(nullptr, &encoded,
                                 certificate_context->cbCertEncoded);
    if (certificate) {
      X509_STORE_add_cert(target, certificate);
      X509_free(certificate);
      ERR_clear_error();
    }
  }
  CertCloseStore(store, 0);
  return true;
#else
  (void)context;
  return false;
#endif
}

std::string read_file(const std::filesystem::path &path) {
  std::ifstream input(path, std::ios::binary);
  if (!input) return {};
  return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

bool use_certificate_pem(SSL_CTX *context, std::string_view pem) {
  BIO *bio = BIO_new_mem_buf(pem.data(), static_cast<int>(pem.size()));
  if (!bio) return false;
  X509 *certificate = PEM_read_bio_X509_AUX(bio, nullptr, nullptr, nullptr);
  bool ok = certificate && SSL_CTX_use_certificate(context, certificate) == 1;
  X509_free(certificate);
  while (ok) {
    X509 *chain = PEM_read_bio_X509(bio, nullptr, nullptr, nullptr);
    if (!chain) {
      ERR_clear_error();
      break;
    }
    if (SSL_CTX_add_extra_chain_cert(context, chain) != 1) {
      X509_free(chain);
      ok = false;
    }
  }
  BIO_free(bio);
  return ok;
}

bool use_private_key_pem(SSL_CTX *context, std::string_view pem,
                         std::string_view password = {}) {
  BIO *bio = BIO_new_mem_buf(pem.data(), static_cast<int>(pem.size()));
  if (!bio) return false;
  std::string pass(password);
  EVP_PKEY *key = PEM_read_bio_PrivateKey(
      bio, nullptr, nullptr, pass.empty() ? nullptr : pass.data());
  const bool ok = key && SSL_CTX_use_PrivateKey(context, key) == 1;
  EVP_PKEY_free(key);
  BIO_free(bio);
  return ok;
}

bool configure_ciphers(SSL_CTX *context, const std::string &ciphers) {
  if (ciphers.empty()) return true;
  return SSL_CTX_set_cipher_list(context, ciphers.c_str()) == 1;
}

} // namespace

SSL_CTX *create_client_tls_context(const TlsClientOptions &options,
                                   ErrorInfo &error) {
  SSL_CTX *context = SSL_CTX_new(TLS_client_method());
  if (!context) {
    error = {Error::tls_configuration, "Unable to create TLS client context", 0,
             static_cast<long>(ERR_get_error())};
    return nullptr;
  }
  SSL_CTX_set_min_proto_version(context, TLS1_2_VERSION);
  SSL_CTX_set_options(context, SSL_OP_NO_COMPRESSION);
  SSL_CTX_set_verify(context, options.verify_peer ? SSL_VERIFY_PEER
                                                   : SSL_VERIFY_NONE,
                     nullptr);
  bool ok = true;
  if (options.verify_peer && options.use_system_certificates) {
    const bool defaults = SSL_CTX_set_default_verify_paths(context) == 1;
    const bool windows = load_windows_roots(context);
    const bool has_explicit_roots =
        !options.ca_file.empty() || !options.ca_directory.empty();
    ok = defaults || windows || has_explicit_roots;
    if (has_explicit_roots) ERR_clear_error();
  }
  if (ok && !options.ca_file.empty())
    ok = SSL_CTX_load_verify_locations(context, options.ca_file.string().c_str(),
                                       nullptr) == 1;
  if (ok && !options.ca_directory.empty())
    ok = SSL_CTX_load_verify_locations(
             context, nullptr, options.ca_directory.string().c_str()) == 1;
  if (ok) ok = configure_ciphers(context, options.ciphers);
  if (ok && !options.certificate_pem.empty())
    ok = use_certificate_pem(context, options.certificate_pem);
  else if (ok && !options.certificate_file.empty())
    ok = SSL_CTX_use_certificate_chain_file(
             context, options.certificate_file.string().c_str()) == 1;
  if (ok && !options.private_key_pem.empty())
    ok = use_private_key_pem(context, options.private_key_pem);
  else if (ok && !options.private_key_file.empty())
    ok = SSL_CTX_use_PrivateKey_file(context,
                                     options.private_key_file.string().c_str(),
                                     SSL_FILETYPE_PEM) == 1;
  if (ok && (!options.private_key_pem.empty() || !options.private_key_file.empty()))
    ok = SSL_CTX_check_private_key(context) == 1;
  if (!ok) {
    error = {Error::tls_configuration, "Unable to configure TLS client context",
             0, static_cast<long>(ERR_get_error())};
    SSL_CTX_free(context);
    return nullptr;
  }
  return context;
}

SSL_CTX *create_server_tls_context(const TlsServerOptions &options,
                                   ErrorInfo &error) {
  SSL_CTX *context = SSL_CTX_new(TLS_server_method());
  if (!context) {
    error = {Error::tls_configuration, "Unable to create TLS server context", 0,
             static_cast<long>(ERR_get_error())};
    return nullptr;
  }
  SSL_CTX_set_min_proto_version(context, TLS1_2_VERSION);
  SSL_CTX_set_options(context, SSL_OP_NO_COMPRESSION);
  bool ok = configure_ciphers(context, options.ciphers);
  if (ok && !options.certificate_pem.empty())
    ok = use_certificate_pem(context, options.certificate_pem);
  else if (ok && !options.certificate_file.empty())
    ok = SSL_CTX_use_certificate_chain_file(
             context, options.certificate_file.string().c_str()) == 1;
  std::string password;
  if (!options.private_key_password_file.empty())
    password = trim(read_file(options.private_key_password_file));
  if (ok && !options.private_key_pem.empty())
    ok = use_private_key_pem(context, options.private_key_pem, password);
  else if (ok && !options.private_key_file.empty()) {
    const auto pem = read_file(options.private_key_file);
    ok = !pem.empty() && use_private_key_pem(context, pem, password);
  }
  if (ok) ok = SSL_CTX_check_private_key(context) == 1;
  if (ok && !options.client_ca_file.empty())
    ok = SSL_CTX_load_verify_locations(
             context, options.client_ca_file.string().c_str(), nullptr) == 1;
  if (ok && options.require_client_certificate)
    SSL_CTX_set_verify(context,
                       SSL_VERIFY_PEER | SSL_VERIFY_FAIL_IF_NO_PEER_CERT,
                       nullptr);
  if (!ok) {
    error = {Error::tls_configuration, "Unable to configure TLS server context",
             0, static_cast<long>(ERR_get_error())};
    SSL_CTX_free(context);
    return nullptr;
  }
  return context;
}
#endif

} // namespace chhttp::detail

namespace chhttp {
namespace {

bool idempotent_method(std::string_view method) {
  return detail::iequals(method, "GET") || detail::iequals(method, "HEAD") ||
         detail::iequals(method, "OPTIONS");
}

TransferPhase connection_phase(const ErrorInfo &error) noexcept {
  switch (error.code) {
  case Error::resolve:
    return TransferPhase::resolve;
  case Error::tls_unavailable:
  case Error::tls_configuration:
  case Error::tls_handshake:
  case Error::tls_verification:
    return TransferPhase::tls_handshake;
  default:
    return TransferPhase::connect;
  }
}

// Construct the outgoing error here. Passing each intermediate ErrorInfo by
// value reserves space for multiple error paths in a suspended request.
template <class Failure>
ErrorInfo with_transfer(Failure &&failure, TransferPhase phase,
                        std::uint64_t uploaded = 0,
                        std::uint64_t downloaded = 0,
                        bool response_started = false) {
  ErrorInfo error(std::forward<Failure>(failure));
  error.transfer = TransferContext{phase, uploaded, downloaded, response_started};
  return error;
}

ErrorInfo transfer_failure(Error code, const char *message, TransferPhase phase,
                           std::uint64_t uploaded = 0,
                           std::uint64_t downloaded = 0,
                           bool response_started = false) {
  return with_transfer(ErrorInfo{code, message}, phase, uploaded, downloaded,
                       response_started);
}

struct PoolWaiter;

// One libuv timer drives both deferred notifications and the earliest
// outstanding deadline. Equal deadlines retain insertion order.
struct PoolTimer {
  using Deadlines = std::multimap<std::uint64_t, PoolWaiter *>;
  uv_timer_t handle{};
  std::size_t users{0};
  PoolWaiter *first{nullptr};
  PoolWaiter *last{nullptr};
  Deadlines deadlines;

  void enqueue(PoolWaiter &waiter);
  void arm();
  static void resume(uv_timer_t *handle);
};

struct PoolWaiter {
  PoolTimer *timer{nullptr};
  PoolWaiter *ready_next{nullptr};
  PoolTimer::Deadlines::iterator expiry;
  std::coroutine_handle<> continuation;
  bool notified{false};
  bool queued{false};
  bool slot_notified{false};
  int init_status{0};
  PoolWaiter *previous{nullptr};
  PoolWaiter *next{nullptr};
  detail::Runtime *runtime{nullptr};

  void notify(bool eager = false) {
    if (notified) return;
    notified = true;
    // A release can wake another request which releases its own slot.
    // Never resume the entire chain on the current coroutine's stack.
    if (expiry != timer->deadlines.end()) timer->deadlines.erase(expiry);
    if (eager && !timer->first && detail::after_read(continuation)) return;
    timer->enqueue(*this);
    if (timer->first == this) timer->arm();
  }
};

void PoolTimer::enqueue(PoolWaiter &waiter) {
  if (last) last->ready_next = &waiter;
  else first = &waiter;
  last = &waiter;
}

void PoolTimer::arm() {
  if (first) {
    uv_timer_start(&handle, &PoolTimer::resume, 0, 0);
  } else if (!deadlines.empty()) {
    const auto when = deadlines.begin()->first;
    const auto now = uv_now(handle.loop);
    uv_timer_start(&handle, &PoolTimer::resume, when > now ? when - now : 0, 0);
  }
}

void PoolTimer::resume(uv_timer_t *handle) {
  auto *batch = static_cast<PoolTimer *>(handle->data);
  const auto now = uv_now(handle->loop);
  while (!batch->deadlines.empty() && batch->deadlines.begin()->first <= now) {
    const auto it = batch->deadlines.begin();
    auto *waiter = it->second;
    batch->deadlines.erase(it);
    waiter->notified = true;
    batch->enqueue(*waiter);
  }
  auto *next = std::exchange(batch->first, nullptr);
  batch->last = nullptr;
  batch->arm();
  // Detach this batch first. A continuation can register more waits,
  // schedule a new batch or close the timer.
  while (next) {
    auto *waiter = next;
    next = waiter->ready_next;
    waiter->notified = true;
    waiter->continuation.resume();
  }
}

// A running task keeps its wait node alive. All queue operations run on
// the owning loop, including removal after a cancellation.
struct PoolQueue {
  PoolWaiter *first{nullptr};
  PoolWaiter *last{nullptr};

  bool empty() const noexcept { return !first; }

  void push(PoolWaiter &waiter) noexcept {
    waiter.queued = true;
    waiter.previous = last;
    if (last) last->next = &waiter;
    else first = &waiter;
    last = &waiter;
  }

  void erase(PoolWaiter &waiter) noexcept {
    if (waiter.previous) waiter.previous->next = waiter.next;
    else first = waiter.next;
    if (waiter.next) waiter.next->previous = waiter.previous;
    else last = waiter.previous;
    waiter.previous = waiter.next = nullptr;
    waiter.queued = false;
  }
};

std::optional<std::chrono::steady_clock::time_point>
effective_deadline(const RequestOptions &options) {
  auto result = options.deadline;
  if (options.total_timeout) {
    const auto relative = std::chrono::steady_clock::now() +
                          *options.total_timeout;
    if (!result || relative < *result) result = relative;
  }
  return result;
}

Result<std::chrono::milliseconds> limited_timeout(
    std::chrono::milliseconds timeout,
    const std::optional<std::chrono::steady_clock::time_point> &deadline) {
  if (!deadline) return std::max(timeout, 1ms);
  const auto now = std::chrono::steady_clock::now();
  if (*deadline <= now)
    return ErrorInfo{Error::timeout, "Request deadline exceeded"};
  const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
      *deadline - now);
  return std::max(std::min(timeout, remaining), 1ms);
}

// Keep the child frame alive through the parent's return_value call.
// Its response can move straight into the result without another slot
// in each enclosing coroutine. The inherited awaiter owns the frame.
struct PendingResponse : Task<ResponseResult>::Awaiter {
  explicit PendingResponse(Task<ResponseResult> task)
      : Awaiter(std::move(task).operator co_await()) {}
  auto &await_resume() const {
    if (!frame) throw std::logic_error("Empty chhttp::Task");
    auto &state = frame.promise().state;
    if (state.exception) std::rethrow_exception(state.exception);
    return state.value.data;
  }
};

Task<ResponseResult> empty_async_client() {
  co_return ErrorInfo{Error::internal, "Empty async client"};
}

} // namespace

class AsyncClient::Impl {
public:
  struct Lease {
    std::shared_ptr<detail::Connection> connection;
    bool reused{false};
  };

  class RequestControl
      : public std::enable_shared_from_this<RequestControl> {
  public:
    // Membership in AsyncClient::Impl's list of live requests. The links live
    // inside the block that is already allocated for every request, so
    // registration costs no second node allocation; they are only ever touched
    // while Impl::mutex is held, and a request unlinks itself before it can be
    // destroyed.
    RequestControl *link_prev{nullptr};
    RequestControl *link_next{nullptr};
    // A pinned control remains usable by a concurrent cancellation after
    // the request has released its inputs and unlinked itself.
    std::shared_ptr<Impl> owner;

    void bind(const std::shared_ptr<detail::Connection> &connection) {
      bool close = false;
      {
        std::lock_guard lock(owner->mutex);
        close = bind_locked(connection);
      }
      if (close) connection->close();
    }

    bool bind_locked(const std::shared_ptr<detail::Connection> &connection) {
      connection_ = connection;
      return cancelled();
    }

    // Only the loop binds connections. Retries and redirects release
    // their lease before looking up the next one.
    void unbind_locked() { connection_.reset(); }
    void unbind() {
      std::lock_guard lock(owner->mutex);
      unbind_locked();
    }

    void cancel() {
      cancelled_.store(true, std::memory_order_release);
      std::shared_ptr<detail::Connection> connection;
      std::shared_ptr<detail::Runtime> runtime;
      {
        std::lock_guard lock(owner->mutex);
        connection = connection_.lock();
        if (waiter_) runtime = waiter_->runtime->shared_from_this();
      }
      if (connection) connection->close();
      // Never post the wait node itself. It may have resumed and gone away
      // by the time the loop processes a cross-thread cancellation.
      if (runtime) runtime->post([weak = weak_from_this()] {
        if (auto control = weak.lock(); control && control->waiter_)
          control->waiter_->notify();
      });
    }

    void set_waiter(PoolWaiter *waiter) {
      std::lock_guard lock(owner->mutex);
      waiter_ = waiter;
      if (waiter && cancelled_.load(std::memory_order_acquire)) waiter->notify();
    }

    [[nodiscard]] bool cancelled() const noexcept {
      return cancelled_.load(std::memory_order_acquire);
    }

    // The current hop must use its notification or hand it on.
    bool slot_notified{};

  private:
    std::atomic_bool cancelled_{false};
    std::weak_ptr<detail::Connection> connection_;
    PoolWaiter *waiter_{nullptr};
  };

  struct CancelRequest {
    std::weak_ptr<RequestControl> control;
    void operator()() const {
      if (auto request = control.lock()) request->cancel();
    }
  };

  using Consumer = detail::HttpReadOptions::Consumer;
  struct Callbacks {
    Callbacks() = default;
    explicit Callbacks(RequestOptions &options)
        : on_response_head(std::move(options.on_response_head)),
          on_upload_progress(std::move(options.on_upload_progress)),
          progress(options) {}

    decltype(RequestOptions::on_response_head) on_response_head;
    ProgressHandler on_upload_progress;
    detail::DownloadProgress progress;
  };

  struct StopWatch {
    std::stop_token token;
    std::optional<std::stop_callback<CancelRequest>> registration;
  };

  // Timeout-only requests need none of the callback storage.
  struct Limits {
    std::chrono::milliseconds connect_timeout;
    std::chrono::milliseconds write_timeout;
    detail::HttpReadLimits read;

    explicit Limits(const ClientOptions &client, const RequestOptions &options = {})
        : connect_timeout(options.connect_timeout.value_or(client.connect_timeout)),
          write_timeout(options.write_timeout.value_or(client.write_timeout)),
          read{.max_body_size = options.max_response_body_size.value_or(client.max_response_body_size),
               .read_timeout = options.read_timeout.value_or(client.read_timeout),
               .header_timeout = options.header_timeout,
               .first_body_byte_timeout = options.first_body_byte_timeout,
               .idle_timeout = options.idle_timeout,
               .auto_decompress = options.auto_decompress.value_or(client.auto_decompress)} {}

    static bool overridden(const RequestOptions &options) {
      return options.connect_timeout || options.read_timeout || options.write_timeout ||
             options.header_timeout || options.first_body_byte_timeout || options.idle_timeout ||
             options.max_response_body_size || options.auto_decompress;
    }
  };

  struct Settings {
    const Limits *limits{};
    Consumer *consumer{};
    Callbacks *extra{};
    std::optional<std::chrono::steady_clock::time_point> deadline;
    std::shared_ptr<std::atomic_bool> cancellation;
    StopWatch *watch{};

    explicit Settings(RequestOptions &options)
        : cancellation(std::move(options.cancellation)) {}

    bool stop_requested() const { return watch && watch->token.stop_requested(); }

    void attach_consumer(detail::HttpReadOptions &read, int status) const {
      if (!consumer || !consumer->index()) return;
      // Keep a fresh copy for each redirect and authentication challenge.
      // A final response can take even a large capture without copying it.
      if (detail::may_replay_request(status)) read.on_data = *consumer;
      else read.on_data = std::move(*consumer);
    }
  };

  static bool needs_extra_callbacks(const RequestOptions &options) {
    return options.on_response_head || options.on_upload_progress ||
           options.on_download_progress || options.on_progress;
  }

  // A null key uses the client's home pool. Borrow the other keys from
  // the current hop's URL. Only a newly inserted map entry copies a host.
  using PoolKey = const detail::UrlOrigin *;

  struct OriginHash {
    std::size_t operator()(const detail::UrlOrigin &origin) const noexcept {
      const auto scheme = static_cast<unsigned>(origin.secure) |
                          (static_cast<unsigned>(origin.websocket) << 1);
      return std::hash<std::string>{}(origin.host) ^
             ((static_cast<std::size_t>(origin.port) << 2) | scheme);
    }
  };
  struct OriginEqual {
    bool operator()(const detail::UrlOrigin &a, const detail::UrlOrigin &b) const noexcept {
      return a.same_origin(b);
    }
  };
  template <class T>
  using OriginMap = std::unordered_map<detail::UrlOrigin, T, OriginHash, OriginEqual>;

  struct PoolAwaiter {
    Impl *owner;
    PoolKey key;
    RequestControl &control;
    const Settings &options;
    PoolWaiter waiter{};

    bool await_ready() const noexcept { return false; }
    bool await_suspend(std::coroutine_handle<> continuation) {
      waiter.continuation = continuation;
      waiter.runtime = owner->runtime.get();
      const bool timed = options.deadline || options.cancellation;
      // Finish any throwing allocations before attaching a handle to libuv.
      std::unique_ptr<PoolTimer> fresh;
      if (!owner->wakeups) fresh = std::make_unique<PoolTimer>();
      auto &queue = key ? owner->pool_waiters[*key] : owner->home_waiters;
      auto *timer = fresh ? fresh.get() : owner->wakeups;
      waiter.timer = timer;
      waiter.expiry = timer->deadlines.end();
      if (timed) {
        const auto delay = options.cancellation ? 1ms : std::max(1ms,
            std::chrono::ceil<std::chrono::milliseconds>(
                *options.deadline - std::chrono::steady_clock::now()));
        const auto when = uv_now(owner->runtime->loop()) + static_cast<std::uint64_t>(delay.count());
        waiter.expiry = timer->deadlines.emplace_hint(timer->deadlines.end(), when, &waiter);
      }
      if (fresh) {
        waiter.init_status = uv_timer_init(owner->runtime->loop(), &fresh->handle);
        if (waiter.init_status != 0) {
          if (queue.empty() && key) owner->pool_waiters.erase(*key);
          return false;
        }
        fresh->handle.data = fresh.get();
        owner->wakeups = fresh.release();
      }
      ++timer->users;
      queue.push(waiter);
      control.slot_notified = false;
      if (timed && !timer->first && waiter.expiry == timer->deadlines.begin())
        timer->arm();
      control.set_waiter(&waiter);
      return true;
    }

    int await_resume() {
      if (waiter.init_status != 0) return waiter.init_status;
      control.set_waiter(nullptr);
      if (--waiter.timer->users == 0) {
        owner->wakeups = nullptr;
        uv_close(reinterpret_cast<uv_handle_t *>(&waiter.timer->handle),
                 [](uv_handle_t *handle) { delete static_cast<PoolTimer *>(handle->data); });
      }
      if (waiter.queued) {
        if (!key) owner->home_waiters.erase(waiter);
        else {
          const auto found = owner->pool_waiters.find(*key);
          found->second.erase(waiter);
          if (found->second.empty()) owner->pool_waiters.erase(found);
        }
      }
      control.slot_notified = waiter.slot_notified;
      return 0;
    }
  };

  static ErrorInfo failed_wait(int status) {
    return with_transfer(ErrorInfo{Error::internal, "Unable to initialize connection wait", status},
                         TransferPhase::connect);
  }

  static void wake_first(PoolQueue &queue, bool eager) {
    while (!queue.empty()) {
      auto *waiter = queue.first;
      queue.erase(*waiter);
      if (!waiter->notified) {
        waiter->slot_notified = true;
        waiter->notify(eager);
        break;
      }
    }
  }

  void wake_pool_waiter(PoolKey key, bool eager = false) {
    if (!key) return wake_first(home_waiters, eager);
    const auto found = pool_waiters.find(*key);
    if (found == pool_waiters.end()) return;
    wake_first(found->second, eager);
    if (found->second.empty()) pool_waiters.erase(found);
  }

  void release_slot(PoolKey key) {
    {
      std::lock_guard lock(mutex);
      if (!key) {
        if (home.count != 0 && --home.count == 0) home = {};
      } else {
        const auto found = pool.find(*key);
        if (found != pool.end() && found->second.count != 0 && --found->second.count == 0)
          pool.erase(found);
      }
    }
    wake_pool_waiter(key);
  }

  Impl(std::string url, ClientOptions client_options)
      : runtime(std::make_shared<detail::Runtime>()), options(std::move(client_options)),
        base_url(detail::parse_url(url)) {}

  ~Impl() {
    std::vector<std::shared_ptr<detail::Connection>> connections;
    {
      std::lock_guard lock(mutex);
      for (auto &entry : home.idle) connections.push_back(std::move(entry));
      for (auto &[_, origin] : pool)
        for (auto &entry : origin.idle) connections.push_back(entry);
      for (auto &connection : active)
        if (connection) connections.push_back(connection);
      pool.clear();
      active.clear();
    }
    for (auto &connection : connections) connection->close();
#ifdef CHHTTP_HAS_TLS
    if (tls_context) SSL_CTX_free(tls_context);
#endif
    detail::stop_runtime(std::move(runtime));
  }

  enum class Acquisition { reused, reserved, wait };

  // Check and reserve under the same lock. A reused lease needs none of
  // the coroutine storage for DNS, proxy negotiation or TLS setup.
  Acquisition try_acquire(PoolKey key, RequestControl &control,
                          Lease &lease) {
    std::lock_guard lock(mutex);
    auto &origin = key ? pool[*key] : home;
    auto &entries = origin.idle;
    auto &count = origin.count;
    while (!entries.empty()) {
      lease.connection = std::move(entries.back());
      entries.pop_back();
      if (lease.connection && lease.connection->open()) {
        lease.connection->cancel_http_cleanup();
        lease.reused = true;
        control.slot_notified = false;
        detail::add_active(active, lease.connection);
        if (control.bind_locked(lease.connection)) lease.connection->close();
        return Acquisition::reused;
      }
      lease = {};
      if (count != 0) --count;
    }
    if (options.max_connections_per_origin != 0 &&
        count >= options.max_connections_per_origin)
      return Acquisition::wait;
    ++count;
    control.slot_notified = false;
    return Acquisition::reserved;
  }

  Task<Result<Lease>> open_reserved(
      const detail::ParsedUrl &url, PoolKey key,
      RequestControl &control,
      const Settings &request_options) {
    const auto cancelled = [&] {
      if (request_options.cancellation && *request_options.cancellation)
        control.cancel();
      return control.cancelled();
    };
    const auto fail = [&](auto &&error) -> Result<Lease> {
      release_slot(key);
      return std::forward<decltype(error)>(error);
    };

    // The endpoint and connect result are only needed until the socket opens.
    // The CONNECT request can then use the same coroutine storage.
    std::shared_ptr<detail::Connection> connection;
    {
      std::optional<detail::ParsedUrl> proxy;
      if (!options.proxy.url.empty()) {
        auto parsed_proxy = detail::parse_url(options.proxy.url);
        if (!parsed_proxy) co_return fail(parsed_proxy.error());
        if (parsed_proxy->secure)
          co_return fail(
              ErrorInfo{Error::proxy, "TLS proxies are not supported"});
        proxy = std::move(*parsed_proxy);
      }
      auto connect_timeout = limited_timeout(
          request_options.limits->connect_timeout,
          request_options.deadline);
      if (!connect_timeout) co_return fail(connect_timeout.error());
      const auto &endpoint = proxy ? *proxy : url;
      auto connected = co_await detail::Connection::connect(
          runtime, endpoint.host, endpoint.port, *connect_timeout,
          [&control](const auto &connection) { control.bind(connection); });
      if (!connected) co_return fail(connected.error());
      connection = std::move(*connected);
    }
    const auto fail_connection = [&](auto &&error) -> Result<Lease> {
      control.unbind();
      connection->close();
      release_slot(key);
      return std::forward<decltype(error)>(error);
    };
    if (cancelled())
      co_return fail_connection(
          ErrorInfo{Error::cancelled, "Request cancelled"});
    if (auto socket_option_error = connection->set_no_delay(options.tcp_no_delay)) {
      co_return fail_connection(std::move(socket_option_error));
    }

    if (!options.proxy.url.empty() && url.secure) {
      {
        detail::OutgoingRequest tunnel;
        tunnel.method = "CONNECT";
        const auto target = url.authority();
        tunnel.headers.set("Host", target);
        if (!options.proxy.username.empty())
          tunnel.headers.set("Proxy-Authorization",
                             basic_auth(options.proxy.username,
                                        options.proxy.password));
        auto write_timeout = limited_timeout(
            request_options.limits->write_timeout,
            request_options.deadline);
        if (!write_timeout) co_return fail_connection(write_timeout.error());
        auto write_error = co_await detail::write_request(
            connection, tunnel, target, *write_timeout);
        if (write_error) {
          co_return fail_connection(std::move(write_error));
        }
      }
      detail::ReadBuffer tunnel_buffer;
      const detail::HttpReadLimits tunnel_limits{
          .max_body_size = 1024 * 1024,
          .read_timeout = request_options.limits->read.read_timeout,
          .header_timeout = request_options.limits->read.header_timeout};
      auto response = co_await detail::read_response(
          connection, tunnel_buffer, "CONNECT",
          {.limits = tunnel_limits, .deadline = request_options.deadline,
           .cancelled = cancelled});
      if (!response || response->status != 200) {
        co_return fail_connection(
            response ? ErrorInfo{Error::proxy,
                                 "HTTPS CONNECT proxy rejected tunnel"}
                     : response.error());
      }
    }

    if (url.secure) {
#ifdef CHHTTP_HAS_TLS
      ErrorInfo context_error;
      if (!tls_context)
        tls_context = detail::create_client_tls_context(options.tls, context_error);
      if (!tls_context) {
        co_return fail_connection(std::move(context_error));
      }
      const auto &server_name =
          options.tls.server_name.empty() ? url.host : options.tls.server_name;
      auto tls_error = connection->enable_tls(tls_context, false, server_name);
      auto handshake_timeout = limited_timeout(
          request_options.limits->connect_timeout,
          request_options.deadline);
      if (!handshake_timeout)
        co_return fail_connection(handshake_timeout.error());
      if (!tls_error)
        tls_error = co_await connection->handshake(*handshake_timeout);
      if (tls_error) {
        co_return fail_connection(std::move(tls_error));
      }
#else
      co_return fail_connection(
          ErrorInfo{Error::tls_unavailable, "TLS support is disabled"});
#endif
    }
    {
      std::lock_guard lock(mutex);
      detail::add_active(active, connection);
    }
    co_return Lease{std::move(connection), false};
  }

  void release(Lease &&held, RequestControl &control,
               PoolKey key, bool reusable = false) {
    // Move here so each call site only passes a reference from the coroutine.
    auto lease = std::move(held);
    bool eager = false;
    {
      std::lock_guard lock(mutex);
      control.unbind_locked();
      detail::remove_active(active, *lease.connection);
      if (reusable && options.keep_alive && lease.connection->open()) {
        auto &entries = (key ? pool[*key] : home).idle;
        if (entries.size() < options.connection_pool_size) {
          // Maintain overlap when there would be only one outstanding
          // exchange. A busy pool can amortize a full batch on the timer.
          eager = active.size() == 1;
          lease.connection->schedule_http_cleanup();
          entries.push_back(std::move(lease.connection));
        }
      }
    }
    if (lease.connection) {
      lease.connection->close();
      release_slot(key);
    } else {
      wake_pool_waiter(key, eager);
    }
  }

  // The regular merge keeps only the first value of each default field
  // and always replaces Host. Borrow only a set already in that form.
  bool unique_defaults() const {
    const auto &fields = options.default_headers;
    if (fields.size() > detail::DefaultRequestHeaders::merge_limit ||
        fields.contains("Host")) return false;
    for (auto field = fields.begin(); field != fields.end(); ++field) {
      for (auto it = fields.begin(); it != field; ++it)
        if (detail::iequals(it->first, field->first)) return false;
    }
    return true;
  }

  void prepare_request(const detail::ParsedUrl &url, detail::OutgoingRequest &request,
                       [[maybe_unused]] bool auto_decompress,
                       bool allow_automatic_auth) {
    for (const auto &[name, value] : options.default_headers) {
      if (!allow_automatic_auth &&
          (detail::iequals(name, "Authorization") ||
           detail::iequals(name, "Cookie")))
        continue;
      if (!request.headers.contains(name)) request.headers.add(name, value);
    }
#ifdef CHHTTP_HAS_COMPRESSION
    const bool add_encoding = auto_decompress && !request.headers.contains("Accept-Encoding");
    // With zero or one initial field, appending both generated fields would
    // grow the vector twice. A supplied Host needs no extra slot.
    if (add_encoding && request.headers.size() < 2 && !request.headers.contains("Host"))
      request.headers.reserve(request.headers.size() + 2);
#endif
    request.headers.set("Host", url.authority());
    request.keep_alive = options.keep_alive;
#ifdef CHHTTP_HAS_COMPRESSION
    if (add_encoding)
      request.headers.add("Accept-Encoding", detail::accepted_encodings);
#endif
    if (allow_automatic_auth && !request.headers.contains("Authorization")) {
      switch (options.authentication.type) {
      case AuthenticationType::basic:
        request.headers.set("Authorization",
                            basic_auth(options.authentication.username,
                                       options.authentication.password));
        break;
      case AuthenticationType::bearer:
        request.headers.set("Authorization",
                            bearer_auth(options.authentication.token));
        break;
      default:
        break;
      }
    }
    if (!options.proxy.url.empty() && !url.secure &&
        !options.proxy.username.empty())
      request.headers.set(
          "Proxy-Authorization",
          basic_auth(options.proxy.username, options.proxy.password));
  }

  // The wire target and generated fields are consumed before write_request
  // returns. Keep their temporary storage out of the exchange coroutine.
  detail::Connection::BufferedWrite submit_request(
      const std::shared_ptr<detail::Connection> &connection, const detail::OutgoingRequest &request,
      const detail::ParsedUrl &url, const Settings &request_options,
      std::chrono::milliseconds timeout, bool auto_decompress, bool redirected,
      std::uint64_t &uploaded) {
    ProgressHandler upload_progress;
    if (request.stream || !request.body.empty()) {
      upload_progress = [&](const TransferProgress &progress) {
        uploaded = progress.transferred;
        const auto *cb = request_options.extra;
        return !cb || !cb->on_upload_progress || cb->on_upload_progress(progress);
      };
    }
    std::string proxy_target;
    std::string_view wire_target = url.target;
    if (!options.proxy.url.empty() && !url.secure) {
      proxy_target = url.origin() + url.target;
      wire_target = proxy_target;
    }
    const detail::DefaultRequestHeaders generated{
        (generate_headers || request.inherit_headers) ? &url : nullptr,
        auto_decompress, redirected, request.inherit_headers ? &options.default_headers : nullptr};
    return detail::write_request(
        connection, request, wire_target, timeout, std::move(upload_progress), generated);
  }

  // Parsing a challenge or redirect is synchronous. Keep these temporary
  // results off the coroutine frame reserved by every ordinary request.
  ErrorInfo prepare_digest(detail::OutgoingRequest &request, const detail::ParsedUrl &url,
                           const Response &response, bool &digest_attempted) {
    const auto *field = detail::find_header(response.headers, "WWW-Authenticate");
    if (!field) return {};
    auto challenge = parse_digest_challenge(*field);
    if (challenge) {
      auto authorization = digest_auth(
          request.method, url.target, options.authentication.username,
          options.authentication.password, *challenge);
      if (!authorization) return authorization.error();
      request.headers.set("Authorization", std::move(*authorization));
      digest_attempted = true;
    }
    return {};
  }

  ErrorInfo prepare_redirect(detail::OutgoingRequest &request, detail::ParsedUrl &url,
                             const Response &response, std::string_view location,
                             bool &allow_automatic_auth) {
    const auto reference = location.substr(0, location.find('#'));
    auto next_url = detail::parse_url_from_base(reference, url);
    if (!next_url) return next_url.error();
    const bool same_origin = next_url->same_origin(url);
    if (!same_origin) {
      request.headers.erase("Authorization");
      request.headers.erase("Cookie");
    }
    if ((response.status == 303 && !detail::iequals(request.method, "HEAD")) ||
        ((response.status == 301 || response.status == 302) &&
         detail::iequals(request.method, "POST"))) {
      request.method = "GET";
      std::string{}.swap(request.body);
      request.clear_stream();
      request.headers.erase("Content-Type");
      request.headers.erase("Content-Length");
      request.headers.erase("Transfer-Encoding");
      request.headers.erase("Expect");
    }
    url = std::move(*next_url);
    allow_automatic_auth = same_origin && allow_automatic_auth;
    return {};
  }

  struct RequestInput {
    detail::OutgoingRequest request;
    detail::ParsedUrl url;
    Settings options;

    RequestInput(RequestOptions &settings, Request &&input)
        : request{.method = std::move(input.method),
                  .version = input.version,
                  .keep_alive = input.keep_alive,
                  .count_upload_only = !settings.on_upload_progress,
                  .headers = std::move(input.headers),
                  .body = std::move(input.body)},
          url{.target = std::move(input.target)}, options(settings) {}

    RequestInput(RequestOptions &settings,
                 const char *method, std::string &&target, Headers &&headers)
        : request{.method = method, .headers = std::move(headers)},
          url{.target = std::move(target)}, options(settings) {}

    RequestInput(RequestOptions &settings,
                 const char *method, std::string &&target, Headers &&headers,
                 std::string &&body, std::string &&content_type)
        : RequestInput(settings, method, std::move(target), std::move(headers)) {
      request.body = std::move(body);
      request.headers.set("Content-Type", std::move(content_type));
    }
  };

  struct Operation : RequestControl {
    template <class... Args>
    explicit Operation(const ClientOptions &, RequestOptions &settings, Args &&...args)
        : input(std::in_place, settings, std::forward<Args>(args)...) {}
    std::optional<RequestInput> input;

    PoolKey key() const {
      return input->url.same_origin(*owner->base_url) ? nullptr : &input->url;
    }
  };

  struct LimitedOperation : Operation {
    Limits limits;
    template <class... Args>
    explicit LimitedOperation(const ClientOptions &client, RequestOptions &settings,
                              Args &&...args)
        : Operation(client, settings, std::forward<Args>(args)...), limits(client, settings) {
      input->options.limits = &limits;
    }
  };

  template <class Base> struct WithStop : Base {
    StopWatch watch;
    template <class... Args>
    WithStop(const ClientOptions &client, RequestOptions &settings, Args &&...args)
        : Base(client, settings, std::forward<Args>(args)...),
          watch{std::move(settings.stop_token), std::nullopt} {
      this->input->options.watch = &watch;
    }
  };

  // Most streaming requests only supply a body consumer. Store it apart
  // from the optional response head and transfer progress handlers.
  template <class Base> struct WithConsumer : Base {
    Consumer consumer;
    template <class... Args>
    WithConsumer(const ClientOptions &client, RequestOptions &settings, Args &&...args)
        : Base(client, settings, std::forward<Args>(args)...) {
      if (settings.on_data) consumer = std::move(settings.on_data);
      else if (settings.on_data_async) consumer = std::move(settings.on_data_async);
      this->input->options.consumer = &consumer;
    }
  };

  template <class Base> struct WithCallbacks : Base {
    Callbacks callbacks;
    template <class... Args>
    explicit WithCallbacks(const ClientOptions &client, RequestOptions &settings,
                           Args &&...args)
        : Base(client, settings, std::forward<Args>(args)...),
          callbacks(settings) {
      this->input->options.extra = &callbacks;
    }
  };

  // Keep producer storage in the same allocation as the operation without
  // reserving a function and a length in every GET and buffered upload.
  template <class Base> struct WithStream : Base {
    detail::OutgoingRequest::Stream stream;
    WithStream(const ClientOptions &client, RequestOptions &settings, Request &&request)
        : Base(client, settings, std::move(request)),
          stream{std::move(request.body_stream), request.body_stream_length} {
      if (stream.produce) this->input->request.stream = &stream;
    }
  };
  using ConfiguredOperation =
      WithStream<WithCallbacks<WithConsumer<WithStop<LimitedOperation>>>>;

  // A forwarded server request can own data captured by an upload or
  // progress callback. Keep that storage in the same allocation, only
  // for the requests that bring it along.
  struct ForwardedOperation final : ConfiguredOperation {
    std::string path;
    Params query;
    PathParams path_params;
    MultipartForm files;
    std::string remote_address;

    ForwardedOperation(const ClientOptions &client, RequestOptions &settings, Request &&request)
        : ConfiguredOperation(client, settings, std::move(request)),
          path(std::move(request.path)), query(std::move(request.query)),
          path_params(std::move(request.path_params)), files(std::move(request.files)),
          remote_address(std::move(request.remote_address)) {}
  };

  // Move registration with the operation when it leaves the connection
  // queue. Completion releases the user input even if a cancel() traversal
  // still holds a reference to the control block.
  struct Registration {
    std::shared_ptr<Operation> operation;

    explicit Registration(std::shared_ptr<Operation> control) noexcept
        : operation(std::move(control)) {}
    Registration(Registration &&) noexcept = default;
    ~Registration() {
      if (!operation) return;
      auto &owner = operation->owner;
      const auto &settings = operation->input->options;
      if (settings.watch) settings.watch->registration.reset();
      {
        std::lock_guard lock(owner->mutex);
        owner->unlink(operation.get());
        --owner->outstanding;
      }
      // Pass on a notification if cancellation or expiry won before use.
      if (operation->slot_notified) owner->wake_pool_waiter(operation->key());
      if (settings.consumer) *settings.consumer = {};
      if (settings.extra) *settings.extra = {};
      operation->input->request.clear_stream();
      operation->input.reset();
    }
  };

  ErrorInfo validate(const RequestOptions &options) const {
    if (!base_url) return base_url.error();
    if (options.on_data && options.on_data_async)
      return {Error::invalid_argument, "Configure either on_data or on_data_async"};
    if (options.on_download_progress && options.on_progress)
      return {Error::invalid_argument, "Configure either on_download_progress or on_progress"};
    return {};
  }

  ErrorInfo prepare(Operation &control, const RequestOptions &submitted) const {
    auto &input = *control.input;
    auto &request_options = input.options;
    if (!request_options.limits) request_options.limits = &defaults;
    request_options.deadline = effective_deadline(submitted);
    if (auto *watch = request_options.watch; watch && watch->token.stop_possible())
      watch->registration.emplace(watch->token, CancelRequest{control.weak_from_this()});
    if (request_options.cancellation && *request_options.cancellation)
      control.cancel();
    auto url = detail::parse_owned_url_from_base(std::move(input.url.target), *base_url);
    if (!url) return url.error();
    input.url = std::move(*url);
    if (control.cancelled())
      return transfer_failure(Error::cancelled, "Request cancelled", TransferPhase::none);
    if (request_options.deadline &&
        std::chrono::steady_clock::now() >= *request_options.deadline)
      return transfer_failure(Error::timeout, "Request deadline exceeded", TransferPhase::none);
    return {};
  }

  static Task<ResponseResult> rejected(ErrorInfo error) {
    co_return error;
  }

  static Task<ResponseResult> failed(std::exception_ptr error) {
    std::rethrow_exception(error);
    co_return ResponseResult{};
  }

  template <class Base, class... Args>
  static std::shared_ptr<Operation> make_operation(const ClientOptions &client,
                                                   RequestOptions &settings, Args &&...args) {
    if (settings.stop_token.stop_possible())
      return std::make_shared<WithStop<Base>>(client, settings, std::forward<Args>(args)...);
    return std::make_shared<Base>(client, settings, std::forward<Args>(args)...);
  }

  template <class Base, class... Args>
  static std::shared_ptr<Operation> allocate(const ClientOptions &client,
                                             RequestOptions &settings, Args &&...args) {
    const bool consumer = settings.on_data || settings.on_data_async;
    if (needs_extra_callbacks(settings)) {
      if (!consumer)
        return make_operation<WithCallbacks<Base>>(client, settings, std::forward<Args>(args)...);
      return make_operation<WithCallbacks<WithConsumer<Base>>>(
          client, settings, std::forward<Args>(args)...);
    }
    if (consumer)
      return make_operation<WithConsumer<Base>>(client, settings, std::forward<Args>(args)...);
    return make_operation<Base>(client, settings, std::forward<Args>(args)...);
  }

  template <class... Args>
  static Task<ResponseResult> submit(const std::shared_ptr<Impl> &owner, RequestOptions &&settings,
                                     const char *method, Args &&...args) {
    if (!owner) return empty_async_client();
    if (auto error = owner->validate(settings)) return rejected(std::move(error));
    return submit_impl(owner, settings, method, std::forward<Args>(args)...);
  }

  template <class Plain = Operation, class Limited = LimitedOperation, class... Args>
  static Task<ResponseResult> submit_impl(const std::shared_ptr<Impl> &owner,
                                          RequestOptions &settings, Args &&...args) {
    auto op = Limits::overridden(settings)
        ? allocate<Limited>(owner->options, settings, std::forward<Args>(args)...)
        : allocate<Plain>(owner->options, settings, std::forward<Args>(args)...);
    return start(owner, settings, std::move(op));
  }

  static Task<ResponseResult> submit_full(const std::shared_ptr<Impl> &owner,
                                           Request &&request, RequestOptions &&settings) {
    if (!owner) return empty_async_client();
    if (auto error = owner->validate(settings)) return rejected(std::move(error));
    if (request.body_stream && !request.body.empty())
      return rejected({Error::invalid_argument,
                       "Configure either a buffered or streamed request body"});
    if (!request.body_stream && request.body_stream_length)
      return rejected({Error::invalid_argument,
                       "A streamed body length requires a body producer"});
    if (!request.query.empty() || !request.path_params.empty() ||
        !request.files.empty() || !request.remote_address.empty() || request.path != "/")
      return start(owner, settings, std::make_shared<ForwardedOperation>(
                              owner->options, settings, std::move(request)));
    if (request.body_stream)
      return submit_impl<WithStream<Operation>, WithStream<LimitedOperation>>(
          owner, settings, std::move(request));
    return submit_impl(owner, settings, std::move(request));
  }

  static Task<ResponseResult> start(const std::shared_ptr<Impl> &owner,
                                    const RequestOptions &submitted,
                                    std::shared_ptr<Operation> control) {
    try {
      control->owner = owner;
      bool may_queue;
      {
        std::lock_guard lock(owner->mutex);
        owner->link(control.get());
        const auto count = ++owner->outstanding;
        const auto limit = owner->options.max_connections_per_origin;
        may_queue = limit && count > limit;
      }
      Registration live(std::move(control));
      if (auto error = owner->prepare(*live.operation, submitted)) return rejected(std::move(error));
      // Fewer live requests than slots cannot saturate an origin. The loop
      // still checks and reserves the connection atomically in try_acquire.
      if (may_queue && owner->full(live.operation->key()))
        return owner->wait_for_slot(std::move(live));
      return owner->exchange(std::move(live));
    } catch (...) {
      return failed(std::current_exception());
    }
  }

  // Only the I/O loop mutates the pools. A submitter on another
  // thread takes the lock for its initial queue decision.
  bool full(PoolKey key) {
    std::lock_guard lock(mutex);
    return at_limit(key);
  }

  bool at_limit(PoolKey key) const {
    const auto saturated = [&](const OriginPool &origin) {
      return origin.idle.empty() && origin.count >= options.max_connections_per_origin;
    };
    if (!key) return saturated(home);
    const auto found = pool.find(*key);
    return found != pool.end() && saturated(found->second);
  }

  // Task starts inline. Transfer registration to a local before the
  // first suspension so it is released before publishing the result.
  Task<ResponseResult> wait_for_slot(Registration &&incoming) {
    auto live = std::move(incoming);
    auto &control = *live.operation;
    const auto key = control.key();
    const auto &settings = control.input->options;
    co_await detail::resume_on(*runtime);
    while (at_limit(key)) {
      if (settings.cancellation && *settings.cancellation) control.cancel();
      // request_stop publishes the flag before visiting individual callbacks.
      // Do not enqueue another wait while a cancellation burst is draining.
      if (control.cancelled() || settings.stop_requested())
        co_return transfer_failure(
            Error::cancelled, "Request cancelled while queued", TransferPhase::connect);
      if (settings.deadline && std::chrono::steady_clock::now() >= *settings.deadline)
        co_return transfer_failure(
            Error::timeout, "Request deadline exceeded in connection queue", TransferPhase::connect);
      if (const int status = co_await PoolAwaiter{this, key, control, settings})
        co_return failed_wait(status);
    }
    PendingResponse active(exchange(std::move(live)));
    auto &data = co_await active;
    if (auto *error = std::get_if<ErrorInfo>(&data)) co_return std::move(*error);
    co_return std::move(std::get<Response>(data));
  }

  Task<ResponseResult> exchange(Registration &&incoming) {
    auto live = std::move(incoming);
    // The registration owns the client, including its loop, until completion.
    auto on_loop = detail::resume_on(*runtime);
    auto *const control = live.operation.get();
    auto &request = control->input->request;
    const auto &request_options = control->input->options;
    auto &url = control->input->url;
    const auto cancelled = [control] {
      const auto &flag = control->input->options.cancellation;
      if (flag && *flag) control->cancel();
      return control->cancelled();
    };
    const bool auto_decompress = request_options.limits->read.auto_decompress;
    std::size_t redirects = 0;
    bool digest_attempted = false;
    bool allow_automatic_auth = true;
    bool retried = false;
    // A follow-up request needs the same inputs, but no storage from the
    // previous response. Release each response before starting the next hop.
    for (;;) {
      if (!retried) {
        if (cancelled())
          co_return transfer_failure(Error::cancelled, "Request cancelled",
                                     TransferPhase::none);
        if (request_options.deadline &&
            std::chrono::steady_clock::now() >= *request_options.deadline)
          co_return transfer_failure(Error::timeout, "Request deadline exceeded",
                                     TransferPhase::none);
        request.inherit_headers = use_default_fields && !redirects &&
            request.headers.size() <= detail::DefaultRequestHeaders::merge_limit -
                                      options.default_headers.size();
        if (generate_headers || request.inherit_headers) {
          // Host is replaced on every hop. Leave the caller's other fields
          // in place and append generated fields during serialization.
          if (!request.headers.empty()) request.headers.erase("Host");
          request.keep_alive = options.keep_alive;
        } else {
          prepare_request(url, request, auto_decompress, allow_automatic_auth);
        }
      }
      co_await on_loop;
      Lease lease;
      const auto key = control->key();
      for (;;) {
        if (cancelled() || request_options.stop_requested())
          co_return transfer_failure(
              Error::cancelled, "Request cancelled while queued", TransferPhase::connect);
        if (request_options.deadline &&
            std::chrono::steady_clock::now() >= *request_options.deadline)
          co_return transfer_failure(
              Error::timeout, "Request deadline exceeded in connection queue",
              TransferPhase::connect);
        const auto state = try_acquire(key, *control, lease);
        if (state == Acquisition::reused) break;
        if (state == Acquisition::reserved) {
          auto opened = co_await open_reserved(url, key, *control, request_options);
          if (!opened)
            co_return with_transfer(opened.error(), connection_phase(opened.error()));
          lease = std::move(*opened);
          break;
        }
        if (const int status = co_await PoolAwaiter{this, key, *control, request_options})
          co_return failed_wait(status);
      }
      if (cancelled()) {
        release(std::move(lease), *control, key);
        co_return transfer_failure(
            Error::cancelled, "Request cancelled",
            TransferPhase::connect);
      }
      // Only the byte count crosses over from upload to response delivery.
      std::uint64_t uploaded = 0;
      {
        auto write_timeout = limited_timeout(
            request_options.limits->write_timeout,
            request_options.deadline);
        if (!write_timeout) {
          release(std::move(lease), *control, key);
          co_return with_transfer(write_timeout.error(),
                                  TransferPhase::request_head);
        }
        auto write_error = co_await submit_request(
            lease.connection, request, url, request_options, *write_timeout,
            auto_decompress, redirects != 0, uploaded);
        co_await on_loop;
        if (write_error) {
          const bool retry = lease.reused && !retried &&
                             idempotent_method(request.method) &&
                             !request.stream;
          release(std::move(lease), *control, key);
          if (cancelled())
            co_return transfer_failure(
                Error::cancelled, "Request cancelled",
                write_error.transfer ? write_error.transfer->phase
                                     : TransferPhase::request_body,
                uploaded);
          if (retry) {
            retried = true;
            continue;
          }
          const auto phase = write_error.transfer ? write_error.transfer->phase
                                                  : TransferPhase::request_body;
          co_return with_transfer(std::move(write_error), phase, uploaded);
        }
      }
      const auto *cb = request_options.extra;
      detail::ResponseDelivery delivery{cb ? &cb->on_response_head : nullptr};
      detail::HttpReadOptions read_options{
          .limits = request_options.limits->read,
          .deadline = request_options.deadline,
          .cancelled = cancelled,
          .delivery = &delivery,
          .progress = cb ? &cb->progress : nullptr};
      auto &buffer = lease.connection->http_input;
      detail::ResponseReader reader(request.method);
      while (reader.needs_input(buffer, read_options)) {
        auto pending = co_await reader.read(lease.connection, read_options);
        reader.receive(buffer, co_await pending);
      }
      if (reader.has_body()) {
        request_options.attach_consumer(read_options, reader.body_status());
        if (auto pending = reader.start_body(lease.connection, buffer, read_options,
                                             &request.body)) {
          auto body = co_await std::move(*pending);
          co_await on_loop;
          reader.finish(std::move(body), read_options);
        }
      }
      auto &result = reader.result;
      if (auto *error = std::get_if<ErrorInfo>(&result)) {
        const bool retry = !delivery.started && lease.reused && !retried &&
                           idempotent_method(request.method) &&
                           !request.stream;
        release(std::move(lease), *control, key);
        if (cancelled())
          co_return transfer_failure(
              Error::cancelled, "Request cancelled",
              delivery.head_accepted ? TransferPhase::response_body
                                     : TransferPhase::response_head,
              uploaded, delivery.downloaded, delivery.started);
        if (retry) {
          retried = true;
          continue;
        }
        co_return with_transfer(std::move(*error),
                                delivery.head_accepted
                                    ? TransferPhase::response_body
                                    : TransferPhase::response_head,
                                uploaded, delivery.downloaded, delivery.started);
      }
      if (cancelled()) {
        release(std::move(lease), *control, key);
        co_return transfer_failure(
            Error::cancelled, "Request cancelled",
            TransferPhase::response_body, uploaded, delivery.downloaded,
            delivery.started);
      }

      auto &response = std::get<Response>(result);
      const bool reusable = request.keep_alive && response.keep_alive;
      release(std::move(lease), *control, key, reusable);

      if (response.status == 401 && !digest_attempted &&
          allow_automatic_auth &&
          options.authentication.type == AuthenticationType::digest) {
        if (auto error = prepare_digest(request, url, response, digest_attempted))
          co_return error;
        if (digest_attempted) {
          retried = false;
          continue;
        }
      }

      const auto *location = options.follow_redirects && detail::redirect_status(response.status)
          ? detail::find_header(response.headers, "Location") : nullptr;
      if (location) {
        if (redirects >= options.max_redirects)
          co_return ErrorInfo{Error::redirect_limit,
                              "HTTP redirect limit exceeded"};
        // Materialize client fields only when a follow-up hop needs
        // to edit or strip them. Later hops use the ordinary policy path.
        if (request.inherit_headers)
          prepare_request(url, request, auto_decompress, allow_automatic_auth);
        if (auto error = prepare_redirect(request, url, response, *location,
                                          allow_automatic_auth))
          co_return error;
        ++redirects;
        digest_attempted = false;
        retried = false;
        continue;
      }
      co_return std::move(response);
    }
  }

  // Intrusive list of live requests, guarded by `mutex`. Registration and
  // removal stay O(1) without a per-request node, which matters because every
  // client request registers and unregisters exactly once.
  void link(RequestControl *control) noexcept {
    control->link_prev = controls_tail;
    control->link_next = nullptr;
    if (controls_tail)
      controls_tail->link_next = control;
    else
      controls_head = control;
    controls_tail = control;
  }
  void unlink(RequestControl *control) noexcept {
    if (control->link_prev)
      control->link_prev->link_next = control->link_next;
    else
      controls_head = control->link_next;
    if (control->link_next)
      control->link_next->link_prev = control->link_prev;
    else
      controls_tail = control->link_prev;
    control->link_prev = nullptr;
    control->link_next = nullptr;
  }

  void cancel() {
    std::vector<std::shared_ptr<detail::Connection>> connections;
    std::vector<std::shared_ptr<RequestControl>> request_controls;
    {
      std::lock_guard lock(mutex);
      connections = active;
      // Pinned under the lock: the raw links are only valid while their entry
      // is registered, and holding a reference is what keeps a concurrent
      // Registration destructor from freeing the control mid-iteration.
      for (auto *control = controls_head; control;
           control = control->link_next)
        request_controls.push_back(control->shared_from_this());
    }
    for (auto &control : request_controls) control->cancel();
    for (auto &connection : connections)
      if (connection) connection->close();
  }

  std::shared_ptr<detail::Runtime> runtime;
  ClientOptions options;
  const Limits defaults{options};
  const bool generate_headers = options.default_headers.empty() && options.proxy.url.empty() &&
                                options.authentication.type == AuthenticationType::none;
  const bool use_default_fields = !options.default_headers.empty() &&
      options.proxy.url.empty() && options.authentication.type == AuthenticationType::none &&
      unique_defaults();
  Result<detail::ParsedUrl> base_url;
  std::mutex mutex;
  using IdleConnections = std::vector<std::shared_ptr<detail::Connection>>;
  struct OriginPool {
    IdleConnections idle;
    std::size_t count{};
  };
  OriginPool home;
  OriginMap<OriginPool> pool;
  // Accessed exclusively from the libuv loop.
  PoolQueue home_waiters;
  OriginMap<PoolQueue> pool_waiters;
  PoolTimer *wakeups{nullptr};
  detail::ActiveConnections active;
  // Guarded by `mutex`.
  RequestControl *controls_head{nullptr};
  RequestControl *controls_tail{nullptr};
  std::size_t outstanding{0};
#ifdef CHHTTP_HAS_TLS
  SSL_CTX *tls_context{nullptr};
#endif
};

AsyncClient::AsyncClient(std::string base_url, ClientOptions options)
    : impl_(std::make_shared<Impl>(std::move(base_url), std::move(options))) {}
AsyncClient::~AsyncClient() { cancel(); }
AsyncClient::AsyncClient(AsyncClient &&) noexcept = default;
AsyncClient &AsyncClient::operator=(AsyncClient &&other) noexcept {
  if (this != &other) {
    cancel();
    impl_ = std::move(other.impl_);
  }
  return *this;
}

Task<ResponseResult> AsyncClient::request(Request request,
                                          RequestOptions options) {
  return Impl::submit_full(impl_, std::move(request), std::move(options));
}

Task<ResponseResult> AsyncClient::get(std::string target, Headers headers,
                                      RequestOptions options) {
  return Impl::submit(impl_, std::move(options), "GET", std::move(target), std::move(headers));
}

Task<ResponseResult> AsyncClient::head(std::string target, Headers headers,
                                      RequestOptions options) {
  return Impl::submit(impl_, std::move(options), "HEAD", std::move(target), std::move(headers));
}

Task<ResponseResult> AsyncClient::post(std::string target, std::string body,
                                       std::string content_type,
                                       Headers headers,
                                       RequestOptions options) {
  return Impl::submit(impl_, std::move(options), "POST", std::move(target),
                      std::move(headers), std::move(body), std::move(content_type));
}

Task<ResponseResult> AsyncClient::put(std::string target, std::string body,
                                      std::string content_type,
                                      Headers headers,
                                      RequestOptions options) {
  return Impl::submit(impl_, std::move(options), "PUT", std::move(target),
                      std::move(headers), std::move(body), std::move(content_type));
}

Task<ResponseResult> AsyncClient::patch(std::string target, std::string body,
                                        std::string content_type,
                                        Headers headers,
                                        RequestOptions options) {
  return Impl::submit(impl_, std::move(options), "PATCH", std::move(target),
                      std::move(headers), std::move(body), std::move(content_type));
}

Task<ResponseResult> AsyncClient::del(std::string target, Headers headers,
                                      RequestOptions options) {
  return Impl::submit(impl_, std::move(options), "DELETE", std::move(target), std::move(headers));
}

void AsyncClient::cancel() {
  // A close on the loop can synchronously run user code and release
  // the client. Keep its mutex alive through the last pinned control.
  if (auto owner = impl_) owner->cancel();
}

class Client::Impl {
public:
  Impl(std::string base_url, ClientOptions options)
      : client(std::move(base_url), std::move(options)) {}
  AsyncClient client;
};

Client::Client(std::string base_url, ClientOptions options)
    : impl_(std::make_unique<Impl>(std::move(base_url), std::move(options))) {}
Client::~Client() = default;
Client::Client(Client &&) noexcept = default;
Client &Client::operator=(Client &&) noexcept = default;

ResponseResult Client::request(Request request, RequestOptions options) {
  return impl_->client.request(std::move(request), std::move(options)).get();
}
ResponseResult Client::get(std::string target, Headers headers,
                           RequestOptions options) {
  return impl_->client.get(std::move(target), std::move(headers),
                           std::move(options)).get();
}
ResponseResult Client::head(std::string target, Headers headers,
                            RequestOptions options) {
  return impl_->client
      .head(std::move(target), std::move(headers), std::move(options))
      .get();
}
ResponseResult Client::post(std::string target, std::string body,
                            std::string content_type, Headers headers,
                            RequestOptions options) {
  return impl_->client
      .post(std::move(target), std::move(body), std::move(content_type),
            std::move(headers), std::move(options))
      .get();
}
ResponseResult Client::put(std::string target, std::string body,
                           std::string content_type, Headers headers,
                           RequestOptions options) {
  return impl_->client
      .put(std::move(target), std::move(body), std::move(content_type),
           std::move(headers), std::move(options))
      .get();
}
ResponseResult Client::patch(std::string target, std::string body,
                             std::string content_type, Headers headers,
                             RequestOptions options) {
  return impl_->client
      .patch(std::move(target), std::move(body), std::move(content_type),
             std::move(headers), std::move(options))
      .get();
}
ResponseResult Client::del(std::string target, Headers headers,
                           RequestOptions options) {
  return impl_->client.del(std::move(target), std::move(headers),
                           std::move(options)).get();
}
void Client::cancel() { impl_->client.cancel(); }

Task<Result<std::shared_ptr<WebSocket>>>
AsyncWebSocketClient::connect(std::string url, Headers headers,
                              ClientOptions options) {
  auto runtime = std::make_shared<detail::Runtime>();
  auto result = co_await detail::websocket_client_connect(
      runtime, std::move(url), std::move(headers), std::move(options));
  if (!result) detail::stop_runtime(std::move(runtime));
  // A successful connection retains the runtime in its WebSocket channel.
  co_return result;
}

} // namespace chhttp
