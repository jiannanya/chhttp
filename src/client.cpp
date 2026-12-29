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
#include <list>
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

bool redirect_status(int status) {
  return status == 301 || status == 302 || status == 303 || status == 307 ||
         status == 308;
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

  void bind(const std::shared_ptr<detail::Connection> &connection) {
    bool close = false;
    {
      std::lock_guard lock(mutex_);
      connection_ = connection;
      close = cancelled_.load(std::memory_order_acquire);
    }
    if (close) connection->close();
  }

  void unbind(const std::shared_ptr<detail::Connection> &connection) {
    std::lock_guard lock(mutex_);
    if (connection_.lock() == connection) connection_.reset();
  }

  void cancel() {
    cancelled_.store(true, std::memory_order_release);
    std::shared_ptr<detail::Connection> connection;
    std::function<void()> wakeup;
    {
      std::lock_guard lock(mutex_);
      connection = connection_.lock();
      wakeup = wakeup_;
    }
    if (connection) connection->close();
    if (wakeup) wakeup();
  }

  void set_wakeup(std::function<void()> callback) {
    std::function<void()> wakeup;
    {
      std::lock_guard lock(mutex_);
      wakeup_ = std::move(callback);
      if (cancelled_.load(std::memory_order_acquire)) wakeup = wakeup_;
    }
    if (wakeup) wakeup();
  }

  [[nodiscard]] bool cancelled() const noexcept {
    return cancelled_.load(std::memory_order_acquire);
  }

  // Only the I/O loop accesses this notification. It is cleared when a slot
  // is acquired, or handed on when the request exits without acquiring one.
  std::string notified_origin;

private:
  mutable std::mutex mutex_;
  std::weak_ptr<detail::Connection> connection_;
  std::function<void()> wakeup_;
  std::atomic_bool cancelled_{false};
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

  struct PoolWaiter;
  using PoolQueue = std::list<std::shared_ptr<PoolWaiter>>;

  struct PoolWaiter {
    uv_timer_t timer{};
    std::shared_ptr<PoolWaiter> self_keep;
    std::coroutine_handle<> continuation;
    bool completed{false};
    bool notified{false};
    bool queued{false};
    bool slot_notified{false};
    PoolQueue::iterator position;
    ErrorInfo error;

    void notify() {
      if (completed || notified) return;
      notified = true;
      // Defer resumption so releasing many leases cannot recursively resume
      // the entire connection queue on the current coroutine's stack.
      uv_timer_start(&timer, &PoolWaiter::ready, 0, 0);
    }

    static void ready(uv_timer_t *timer) {
      auto *waiter = static_cast<PoolWaiter *>(timer->data);
      if (waiter->completed) return;
      waiter->completed = true;
      uv_timer_stop(timer);
      uv_close(reinterpret_cast<uv_handle_t *>(timer), [](uv_handle_t *handle) {
        static_cast<PoolWaiter *>(handle->data)->self_keep.reset();
      });
      waiter->continuation.resume();
    }
  };

  struct PoolAwaiter {
    Impl *owner;
    const std::string &key;
    std::shared_ptr<RequestControl> control;
    const RequestOptions &options;
    std::shared_ptr<PoolWaiter> waiter = std::make_shared<PoolWaiter>();

    bool await_ready() const noexcept { return false; }
    bool await_suspend(std::coroutine_handle<> continuation) {
      waiter->continuation = continuation;
      const auto status = uv_timer_init(owner->runtime->loop(), &waiter->timer);
      if (status != 0) {
        waiter->error = {Error::internal, "Unable to initialize connection wait", status};
        return false;
      }
      waiter->timer.data = waiter.get();
      waiter->self_keep = waiter;
      auto &queue = owner->pool_waiters[key];
      waiter->position = queue.insert(queue.end(), waiter);
      waiter->queued = true;
      control->notified_origin.clear();
      if (options.deadline || options.cancellation) {
        const auto delay = options.cancellation ? 1ms : std::max(1ms,
            std::chrono::ceil<std::chrono::milliseconds>(
                *options.deadline - std::chrono::steady_clock::now()));
        uv_timer_start(&waiter->timer, &PoolWaiter::ready,
                         static_cast<std::uint64_t>(delay.count()), 0);
      }
      control->set_wakeup([runtime = owner->runtime,
                            weak = std::weak_ptr<PoolWaiter>(waiter)] {
        runtime->post([weak] {
          if (auto pending = weak.lock()) pending->notify();
        });
      });
      return true;
    }

    ErrorInfo await_resume() {
      control->set_wakeup({});
      if (waiter->queued) {
        const auto found = owner->pool_waiters.find(key);
        found->second.erase(waiter->position);
        waiter->queued = false;
        if (found->second.empty()) owner->pool_waiters.erase(found);
      }
      if (waiter->slot_notified) control->notified_origin = key;
      return std::move(waiter->error);
    }
  };

  void wake_pool_waiter(const std::string &key) {
    const auto found = pool_waiters.find(key);
    if (found == pool_waiters.end()) return;
    while (!found->second.empty()) {
      auto waiter = std::move(found->second.front());
      found->second.pop_front();
      waiter->queued = false;
      if (!waiter->completed && !waiter->notified) {
        waiter->slot_notified = true;
        waiter->notify();
        break;
      }
    }
    if (found->second.empty()) pool_waiters.erase(found);
  }

  void release_slot(const std::string &key) {
    {
      std::lock_guard lock(mutex);
      const auto found = connection_counts.find(key);
      if (found != connection_counts.end() && found->second != 0 &&
          --found->second == 0) {
        connection_counts.erase(found);
        pool.erase(key);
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
      for (auto &[_, entries] : pool)
        for (auto &entry : entries) connections.push_back(entry);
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

  std::string pool_key(const detail::ParsedUrl &url) const {
    // Every pool belongs to one client with fixed proxy options. Use a short,
    // nonempty key for its configured origin; absolute origins contain "://".
    if (url.same_origin(*base_url))
      return "/";
    return url.origin();
  }

  enum class Acquisition { reused, reserved, wait };

  // Check and reserve under the same lock. A reused lease needs none of
  // the coroutine storage for DNS, proxy negotiation or TLS setup.
  Acquisition try_acquire(const std::string &key, RequestControl &control,
                          Lease &lease) {
    std::lock_guard lock(mutex);
    auto &entries = pool[key];
    while (!entries.empty()) {
      lease.connection = std::move(entries.back());
      entries.pop_back();
      if (lease.connection && lease.connection->open()) {
        lease.connection->cancel_http_cleanup();
        lease.reused = true;
        control.notified_origin.clear();
        detail::add_active(active, lease.connection);
        control.bind(lease.connection);
        return Acquisition::reused;
      }
      lease = {};
      auto &count = connection_counts[key];
      if (count != 0) --count;
    }
    auto &count = connection_counts[key];
    if (options.max_connections_per_origin != 0 &&
        count >= options.max_connections_per_origin)
      return Acquisition::wait;
    ++count;
    control.notified_origin.clear();
    return Acquisition::reserved;
  }

  Task<Result<Lease>> open_reserved(
      const detail::ParsedUrl &url, const std::string &key,
      const std::shared_ptr<RequestControl> &control,
      const RequestOptions &request_options) {
    const auto cancelled = [&] {
      if (request_options.cancellation && *request_options.cancellation)
        control->cancel();
      return control->cancelled();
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
          request_options.connect_timeout.value_or(options.connect_timeout),
          request_options.deadline);
      if (!connect_timeout) co_return fail(connect_timeout.error());
      const auto &endpoint = proxy ? *proxy : url;
      auto connected = co_await detail::Connection::connect(
          runtime, endpoint.host, endpoint.port, *connect_timeout,
          [control](const auto &connection) { control->bind(connection); });
      if (!connected) co_return fail(connected.error());
      connection = std::move(*connected);
    }
    const auto fail_connection = [&](auto &&error) -> Result<Lease> {
      control->unbind(connection);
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
        Request tunnel;
        tunnel.method = "CONNECT";
        tunnel.target = url.authority();
        tunnel.headers.set("Host", url.authority());
        if (!options.proxy.username.empty())
          tunnel.headers.set("Proxy-Authorization",
                             basic_auth(options.proxy.username,
                                        options.proxy.password));
        auto write_timeout = limited_timeout(
            request_options.write_timeout.value_or(options.write_timeout),
            request_options.deadline);
        if (!write_timeout) co_return fail_connection(write_timeout.error());
        auto write_error = co_await detail::write_request(
            connection, tunnel, tunnel.target, *write_timeout);
        if (write_error) {
          co_return fail_connection(std::move(write_error));
        }
      }
      detail::ReadBuffer tunnel_buffer;
      auto response = co_await detail::read_response(
          connection, tunnel_buffer, "CONNECT",
          {.max_body_size = 1024 * 1024,
           .read_timeout = request_options.read_timeout.value_or(
               options.read_timeout),
           .header_timeout = request_options.header_timeout,
           .deadline = request_options.deadline,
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
          request_options.connect_timeout.value_or(options.connect_timeout),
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

  void release(Lease &&held, const std::string &key, bool reusable = false) {
    // Move here so each call site only passes a reference from the coroutine.
    auto lease = std::move(held);
    {
      std::lock_guard lock(mutex);
      detail::remove_active(active, *lease.connection);
      if (reusable && options.keep_alive && lease.connection->open()) {
        auto &entries = pool[key];
        if (entries.size() < options.connection_pool_size) {
          lease.connection->schedule_http_cleanup();
          entries.push_back(std::move(lease.connection));
        }
      }
    }
    if (lease.connection) {
      lease.connection->close();
      release_slot(key);
    } else {
      wake_pool_waiter(key);
    }
  }

  void prepare_request(const detail::ParsedUrl &url, Request &request,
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
      const std::shared_ptr<detail::Connection> &connection, const Request &request,
      const detail::ParsedUrl &url, const RequestOptions &request_options,
      std::chrono::milliseconds timeout, bool auto_decompress, bool redirected,
      std::uint64_t &uploaded) {
    ProgressHandler upload_progress;
    if (request.body_stream || !request.body.empty()) {
      upload_progress = [&](const TransferProgress &progress) {
        uploaded = progress.transferred;
        return !request_options.on_upload_progress ||
               request_options.on_upload_progress(progress);
      };
    }
    std::string proxy_target;
    std::string_view wire_target = url.target;
    if (!options.proxy.url.empty() && !url.secure) {
      proxy_target = url.origin() + url.target;
      wire_target = proxy_target;
    }
    return detail::write_request(
        connection, request, wire_target, timeout, std::move(upload_progress),
        {request.headers.empty() ? &url : nullptr, auto_decompress, redirected});
  }

  // Parsing a challenge or redirect is synchronous. Keep these temporary
  // results off the coroutine frame reserved by every ordinary request.
  ErrorInfo prepare_digest(Request &request, const detail::ParsedUrl &url,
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

  ErrorInfo prepare_redirect(Request &request, detail::ParsedUrl &url,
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
      request.body_stream = {};
      request.body_stream_length.reset();
      request.headers.erase("Content-Type");
      request.headers.erase("Content-Length");
      request.headers.erase("Transfer-Encoding");
      request.headers.erase("Expect");
    }
    url = std::move(*next_url);
    allow_automatic_auth = same_origin && allow_automatic_auth;
    return {};
  }

  Task<ResponseResult> exchange(detail::ParsedUrl &url, Request &request,
                                const RequestOptions &request_options,
                                const std::shared_ptr<RequestControl> &control) {
    const auto cancelled = [&] {
      if (request_options.cancellation && *request_options.cancellation)
        control->cancel();
      return control->cancelled();
    };
    const bool auto_decompress =
        request_options.auto_decompress.value_or(options.auto_decompress);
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
        // prepare_request always adds Host. Leave the set empty only when
        // submit_request can generate all fields while serializing this hop.
        if (request.headers.empty() && options.default_headers.empty() &&
            options.proxy.url.empty() && options.authentication.type == AuthenticationType::none)
          request.keep_alive = options.keep_alive;
        else
          prepare_request(url, request, auto_decompress, allow_automatic_auth);
      }
      co_await detail::resume_on(runtime);
      Lease lease;
      const auto key = pool_key(url);
      for (;;) {
        if (cancelled())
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
          auto opened = co_await open_reserved(url, key, control, request_options);
          if (!opened)
            co_return with_transfer(opened.error(), connection_phase(opened.error()));
          lease = std::move(*opened);
          break;
        }
        if (auto error = co_await PoolAwaiter{this, key, control, request_options}; error)
          co_return with_transfer(std::move(error), connection_phase(error));
      }
      if (cancelled()) {
        control->unbind(lease.connection);
        release(std::move(lease), key);
        co_return transfer_failure(
            Error::cancelled, "Request cancelled",
            TransferPhase::connect);
      }
      // Only the byte count crosses over from upload to response delivery.
      std::uint64_t uploaded = 0;
      {
        auto write_timeout = limited_timeout(
            request_options.write_timeout.value_or(options.write_timeout),
            request_options.deadline);
        if (!write_timeout) {
          control->unbind(lease.connection);
          release(std::move(lease), key);
          co_return with_transfer(write_timeout.error(),
                                  TransferPhase::request_head);
        }
        auto write_error = co_await submit_request(
            lease.connection, request, url, request_options, *write_timeout,
            auto_decompress, redirects != 0, uploaded);
        if (!runtime->on_loop_thread()) co_await detail::resume_on(runtime);
        if (write_error) {
          const bool retry = lease.reused && !retried &&
                             idempotent_method(request.method) &&
                             !request.body_stream;
          control->unbind(lease.connection);
          release(std::move(lease), key);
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
      // Keep each callback small enough for std::function's inline storage.
      struct {
        std::uint64_t downloaded = 0;
        bool started = false;
        bool head_accepted = false;
      } delivery;
      detail::HttpReadOptions read_options{
          .max_header_size = 64 * 1024,
          .max_body_size = request_options.max_response_body_size.value_or(
              options.max_response_body_size),
          .read_timeout =
              request_options.read_timeout.value_or(options.read_timeout),
          .header_timeout = request_options.header_timeout,
          .first_body_byte_timeout = request_options.first_body_byte_timeout,
          .idle_timeout = request_options.idle_timeout,
          .deadline = request_options.deadline,
          .auto_decompress = auto_decompress,
          .cancelled = cancelled,
          .on_response_head =
              [&](int status, unsigned version, const Headers &headers, bool keep_alive) {
                if (request_options.on_response_head) {
                  ResponseHead head{.status = status, .version = version,
                                    .headers = headers, .keep_alive = keep_alive};
                  delivery.started = true;
                  delivery.head_accepted = request_options.on_response_head(head);
                } else {
                  delivery.started = delivery.head_accepted = true;
                }
                return delivery.head_accepted;
              },
          .on_data = request_options.on_data,
          .on_data_async = request_options.on_data_async,
          .on_progress =
              [&](const TransferProgress &progress) {
                delivery.downloaded = progress.transferred;
                if (request_options.on_download_progress)
                  return request_options.on_download_progress(progress);
                return !request_options.on_progress ||
                       request_options.on_progress(progress.transferred,
                                                   progress.total.value_or(0));
              }};
      auto response = co_await detail::read_response(
          lease.connection, lease.connection->http_input, request.method, read_options,
          &request.body);
      if (!runtime->on_loop_thread()) co_await detail::resume_on(runtime);
      if (!response) {
        const bool retry = !delivery.started && lease.reused && !retried &&
                           idempotent_method(request.method) &&
                           !request.body_stream;
        control->unbind(lease.connection);
        release(std::move(lease), key);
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
        co_return with_transfer(response.error(),
                                delivery.head_accepted
                                    ? TransferPhase::response_body
                                    : TransferPhase::response_head,
                                uploaded, delivery.downloaded, delivery.started);
      }
      if (cancelled()) {
        control->unbind(lease.connection);
        release(std::move(lease), key);
        co_return transfer_failure(
            Error::cancelled, "Request cancelled",
            TransferPhase::response_body, uploaded, delivery.downloaded,
            delivery.started);
      }

      const bool reusable = request.keep_alive && response->keep_alive;
      control->unbind(lease.connection);
      release(std::move(lease), key, reusable);

      if (response->status == 401 && !digest_attempted &&
          allow_automatic_auth &&
          options.authentication.type == AuthenticationType::digest) {
        if (auto error = prepare_digest(request, url, *response, digest_attempted))
          co_return error;
        if (digest_attempted) {
          retried = false;
          continue;
        }
      }

      const auto *location = options.follow_redirects && redirect_status(response->status)
          ? detail::find_header(response->headers, "Location") : nullptr;
      if (location) {
        if (redirects >= options.max_redirects)
          co_return ErrorInfo{Error::redirect_limit,
                              "HTTP redirect limit exceeded"};
        if (auto error = prepare_redirect(request, url, *response, *location,
                                          allow_automatic_auth))
          co_return error;
        ++redirects;
        digest_attempted = false;
        retried = false;
        continue;
      }
      co_return response;
    }
  }

  struct RequestInput {
    Request request;
    RequestOptions options;

    RequestInput(Request &&input, RequestOptions &&settings)
        : request(std::move(input)), options(std::move(settings)) {}

    RequestInput(const char *method, std::string &&target, Headers &&headers,
                 RequestOptions &&settings)
        : request{.method = method, .target = std::move(target),
                  .headers = std::move(headers)}, options(std::move(settings)) {}

    RequestInput(const char *method, std::string &&target, Headers &&headers,
                 RequestOptions &&settings, std::string &&body, std::string &&content_type)
        : RequestInput(method, std::move(target), std::move(headers), std::move(settings)) {
      request.body = std::move(body);
      request.headers.set("Content-Type", std::move(content_type));
    }
  };

  // Construct the queued input directly without moving an intermediate
  // request and every callback through another public method.
  template <class... Args>
  static Task<ResponseResult> submit(const std::shared_ptr<Impl> &owner, Args &&...args) {
    if (!owner) return empty_async_client();
    return owner->request(std::make_optional<RequestInput>(std::forward<Args>(args)...), owner);
  }

  Task<ResponseResult> request(std::optional<RequestInput> input,
                               std::shared_ptr<Impl> owner) {
    // Release the client when the operation completes, even if its completed
    // Task is kept by the caller. The coroutine parameter is then empty.
    const auto lifetime = std::move(owner);
    // The outer task owns the inputs even while queued. Lend them to exchange
    // and release callbacks and payloads before publishing a retained result.
    struct ReleaseInput {
      std::optional<RequestInput> &input;
      ~ReleaseInput() { input.reset(); }
    } release{input};
    auto &[request, request_options] = *input;
    if (!base_url)
      co_return base_url.error();
    if (request_options.on_data && request_options.on_data_async)
      co_return ErrorInfo{Error::invalid_argument,
                          "Configure either on_data or on_data_async"};
    if (request_options.on_download_progress && request_options.on_progress)
      co_return ErrorInfo{
          Error::invalid_argument,
          "Configure either on_download_progress or on_progress"};
    if (request.body_stream && !request.body.empty())
      co_return ErrorInfo{
          Error::invalid_argument,
          "Configure either a buffered or streamed request body"};
    if (!request.body_stream && request.body_stream_length)
      co_return ErrorInfo{Error::invalid_argument,
                          "A streamed body length requires a body producer"};
    request_options.deadline = effective_deadline(request_options);
    auto control = std::make_shared<RequestControl>();
    struct Registration {
      Impl *owner;
      RequestControl *control;
      ~Registration() {
        {
          std::lock_guard lock(owner->mutex);
          owner->unlink(control);
        }
        // Cancellation/deadline can race any check between wakeup and slot
        // acquisition. Keep notification ownership until acquisition or exit.
        if (!control->notified_origin.empty())
          owner->wake_pool_waiter(control->notified_origin);
      }
    };
    {
      std::lock_guard lock(mutex);
      link(control.get());
    }
    // Remove exactly this request on success, cancellation, validation error,
    // or exception; registering a burst no longer scans every live request.
    Registration registration{this, control.get()};
    std::stop_callback stop_callback(
        request_options.stop_token, [control] { control->cancel(); });
    if (request_options.cancellation && *request_options.cancellation)
      control->cancel();
    // Only the parsed URL survives a pool wait. Drop the parse result first.
    detail::ParsedUrl target;
    {
      auto url = detail::parse_owned_url_from_base(std::move(request.target), *base_url);
      if (!url) co_return url.error();
      target = std::move(*url);
    }
    if (control->cancelled())
      co_return transfer_failure(Error::cancelled, "Request cancelled", TransferPhase::none);
    if (request_options.deadline &&
        std::chrono::steady_clock::now() >= *request_options.deadline)
      co_return transfer_failure(Error::timeout, "Request deadline exceeded", TransferPhase::none);
    // Do not allocate a full exchange frame for every queued request. A
    // saturated origin waits in this smaller frame, using the existing pool
    // wakeups; try_acquire() still owns slot reservation and rechecks availability.
    if (options.max_connections_per_origin != 0) {
      const std::string key = pool_key(target);
      for (;;) {
        bool full = false;
        {
          std::lock_guard lock(mutex);
          const auto count = connection_counts.find(key);
          const auto idle = pool.find(key);
          full = count != connection_counts.end() &&
                 count->second >= options.max_connections_per_origin &&
                 (idle == pool.end() || idle->second.empty());
        }
        if (!full) break;
        if (!runtime->on_loop_thread()) {
          co_await detail::resume_on(runtime);
          continue; // Recheck on the loop to avoid a lost wakeup.
        }
        if (request_options.cancellation && *request_options.cancellation)
          control->cancel();
        if (control->cancelled())
          co_return transfer_failure(
              Error::cancelled, "Request cancelled while queued", TransferPhase::connect);
        if (request_options.deadline &&
            std::chrono::steady_clock::now() >= *request_options.deadline)
          co_return transfer_failure(
              Error::timeout, "Request deadline exceeded in connection queue", TransferPhase::connect);
        if (auto error = co_await PoolAwaiter{this, key, control, request_options}; error)
          co_return with_transfer(std::move(error), TransferPhase::connect);
      }
    }
    co_return co_await exchange(target, request, request_options, control);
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
  Result<detail::ParsedUrl> base_url;
  std::mutex mutex;
  using IdleConnections = std::vector<std::shared_ptr<detail::Connection>>;
  std::unordered_map<std::string, IdleConnections> pool;
  std::unordered_map<std::string, std::size_t> connection_counts;
  // Accessed exclusively from the libuv loop.
  std::unordered_map<std::string, PoolQueue> pool_waiters;
  detail::ActiveConnections active;
  // Guarded by `mutex`.
  RequestControl *controls_head{nullptr};
  RequestControl *controls_tail{nullptr};
#ifdef CHHTTP_HAS_TLS
  SSL_CTX *tls_context{nullptr};
#endif
};

AsyncClient::AsyncClient(std::string base_url, ClientOptions options)
    : impl_(std::make_shared<Impl>(std::move(base_url), std::move(options))) {}
AsyncClient::~AsyncClient() {
  if (impl_) impl_->cancel();
}
AsyncClient::AsyncClient(AsyncClient &&) noexcept = default;
AsyncClient &AsyncClient::operator=(AsyncClient &&other) noexcept {
  if (this != &other) {
    if (impl_) impl_->cancel();
    impl_ = std::move(other.impl_);
  }
  return *this;
}

Task<ResponseResult> AsyncClient::request(Request request,
                                          RequestOptions options) {
  return Impl::submit(impl_, std::move(request), std::move(options));
}

Task<ResponseResult> AsyncClient::get(std::string target, Headers headers,
                                      RequestOptions options) {
  return Impl::submit(impl_, "GET", std::move(target), std::move(headers),
                      std::move(options));
}

Task<ResponseResult> AsyncClient::head(std::string target, Headers headers,
                                      RequestOptions options) {
  return Impl::submit(impl_, "HEAD", std::move(target), std::move(headers),
                      std::move(options));
}

Task<ResponseResult> AsyncClient::post(std::string target, std::string body,
                                       std::string content_type,
                                       Headers headers,
                                       RequestOptions options) {
  return Impl::submit(impl_, "POST", std::move(target), std::move(headers),
                      std::move(options), std::move(body), std::move(content_type));
}

Task<ResponseResult> AsyncClient::put(std::string target, std::string body,
                                      std::string content_type,
                                      Headers headers,
                                      RequestOptions options) {
  return Impl::submit(impl_, "PUT", std::move(target), std::move(headers),
                      std::move(options), std::move(body), std::move(content_type));
}

Task<ResponseResult> AsyncClient::patch(std::string target, std::string body,
                                        std::string content_type,
                                        Headers headers,
                                        RequestOptions options) {
  return Impl::submit(impl_, "PATCH", std::move(target), std::move(headers),
                      std::move(options), std::move(body), std::move(content_type));
}

Task<ResponseResult> AsyncClient::del(std::string target, Headers headers,
                                      RequestOptions options) {
  return Impl::submit(impl_, "DELETE", std::move(target), std::move(headers),
                      std::move(options));
}

void AsyncClient::cancel() {
  if (impl_) impl_->cancel();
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
