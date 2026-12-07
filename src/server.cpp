#include "chronotrace/server.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <list>
#include <memory>
#include <mutex>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "chronotrace/assets.hpp"

#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <winsock2.h>
#  include <ws2tcpip.h>
#else
#  include <arpa/inet.h>
#  include <netdb.h>
#  include <netinet/in.h>
#  include <netinet/tcp.h>
#  include <poll.h>
#  include <sys/socket.h>
#  include <sys/time.h>
#  include <sys/types.h>
#  include <unistd.h>
#endif

namespace chronotrace {

namespace {

// ---- portable socket layer ---------------------------------------------------------

#if defined(_WIN32)
using socket_t = SOCKET;
constexpr socket_t kInvalidSocket = INVALID_SOCKET;
constexpr int kShutdownBoth = SD_BOTH;
void close_socket(socket_t s) noexcept { ::closesocket(s); }
[[nodiscard]] std::string last_socket_error() { return "winsock error " + std::to_string(::WSAGetLastError()); }
#else
using socket_t = int;
constexpr socket_t kInvalidSocket = -1;
constexpr int kShutdownBoth = SHUT_RDWR;
void close_socket(socket_t s) noexcept { ::close(s); }
[[nodiscard]] std::string last_socket_error() { return std::strerror(errno); }
#endif

void shutdown_socket(socket_t s) noexcept { ::shutdown(s, kShutdownBoth); }

[[nodiscard]] bool send_all(socket_t s, const std::byte* data, std::size_t size) noexcept {
  while (size > 0) {
    const std::size_t chunk = std::min<std::size_t>(size, std::size_t{1} << 20);
#if defined(_WIN32)
    const int n = ::send(s, reinterpret_cast<const char*>(data), static_cast<int>(chunk), 0);
    if (n == SOCKET_ERROR || n == 0) return false;
#else
    const ssize_t n = ::send(s, data, chunk, MSG_NOSIGNAL);
    if (n < 0) {
      if (errno == EINTR) continue;
      return false;
    }
    if (n == 0) return false;
#endif
    data += n;
    size -= static_cast<std::size_t>(n);
  }
  return true;
}

// >0 bytes received, 0 orderly close, <0 error / timeout.
[[nodiscard]] long recv_some(socket_t s, void* buf, std::size_t cap) noexcept {
#if defined(_WIN32)
  const int n = ::recv(s, static_cast<char*>(buf), static_cast<int>(std::min<std::size_t>(cap, 1u << 20)), 0);
  return n == SOCKET_ERROR ? -1 : n;
#else
  for (;;) {
    const ssize_t n = ::recv(s, buf, cap, 0);
    if (n < 0 && errno == EINTR) continue;
    return static_cast<long>(n);
  }
#endif
}

[[nodiscard]] bool recv_exact(socket_t s, void* buf, std::size_t size) noexcept {
  auto* p = static_cast<std::uint8_t*>(buf);
  while (size > 0) {
    const long n = recv_some(s, p, size);
    if (n <= 0) return false;
    p += n;
    size -= static_cast<std::size_t>(n);
  }
  return true;
}

void set_recv_timeout(socket_t s, unsigned milliseconds) noexcept {
#if defined(_WIN32)
  const DWORD ms = milliseconds;
  ::setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&ms), sizeof(ms));
#else
  timeval tv{};
  tv.tv_sec = static_cast<time_t>(milliseconds / 1000);
  tv.tv_usec = static_cast<suseconds_t>((milliseconds % 1000) * 1000);
  ::setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
#endif
}

void set_no_delay(socket_t s) noexcept {
  const int one = 1;
  ::setsockopt(s, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&one), sizeof(one));
}

// ---- SHA-1 and Base64 (WebSocket handshake) ------------------------------------------

[[nodiscard]] std::array<std::uint8_t, 20> sha1(std::string_view data) {
  std::uint32_t h[5] = {0x67452301u, 0xEFCDAB89u, 0x98BADCFEu, 0x10325476u, 0xC3D2E1F0u};
  std::string msg(data);
  const std::uint64_t bit_len = static_cast<std::uint64_t>(data.size()) * 8u;
  msg.push_back(static_cast<char>(0x80));
  while (msg.size() % 64 != 56) msg.push_back('\0');
  for (int i = 7; i >= 0; --i) msg.push_back(static_cast<char>((bit_len >> (i * 8)) & 0xFFu));

  auto rol = [](std::uint32_t v, int n) { return (v << n) | (v >> (32 - n)); };
  for (std::size_t off = 0; off < msg.size(); off += 64) {
    std::uint32_t w[80];
    for (int i = 0; i < 16; ++i) {
      const auto* b = reinterpret_cast<const std::uint8_t*>(msg.data()) + off + static_cast<std::size_t>(i) * 4;
      w[i] = (std::uint32_t{b[0]} << 24) | (std::uint32_t{b[1]} << 16) | (std::uint32_t{b[2]} << 8) | std::uint32_t{b[3]};
    }
    for (int i = 16; i < 80; ++i) w[i] = rol(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);

    std::uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
    for (int i = 0; i < 80; ++i) {
      std::uint32_t f = 0;
      std::uint32_t k = 0;
      if (i < 20) {
        f = (b & c) | (~b & d);
        k = 0x5A827999u;
      } else if (i < 40) {
        f = b ^ c ^ d;
        k = 0x6ED9EBA1u;
      } else if (i < 60) {
        f = (b & c) | (b & d) | (c & d);
        k = 0x8F1BBCDCu;
      } else {
        f = b ^ c ^ d;
        k = 0xCA62C1D6u;
      }
      const std::uint32_t temp = rol(a, 5) + f + e + k + w[i];
      e = d;
      d = c;
      c = rol(b, 30);
      b = a;
      a = temp;
    }
    h[0] += a;
    h[1] += b;
    h[2] += c;
    h[3] += d;
    h[4] += e;
  }

  std::array<std::uint8_t, 20> out{};
  for (int i = 0; i < 5; ++i) {
    out[static_cast<std::size_t>(i) * 4 + 0] = static_cast<std::uint8_t>(h[i] >> 24);
    out[static_cast<std::size_t>(i) * 4 + 1] = static_cast<std::uint8_t>(h[i] >> 16);
    out[static_cast<std::size_t>(i) * 4 + 2] = static_cast<std::uint8_t>(h[i] >> 8);
    out[static_cast<std::size_t>(i) * 4 + 3] = static_cast<std::uint8_t>(h[i]);
  }
  return out;
}

[[nodiscard]] std::string base64(const std::uint8_t* data, std::size_t size) {
  static constexpr char kAlphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string out;
  out.reserve((size + 2) / 3 * 4);
  std::size_t i = 0;
  for (; i + 2 < size; i += 3) {
    const std::uint32_t v = (std::uint32_t{data[i]} << 16) | (std::uint32_t{data[i + 1]} << 8) | data[i + 2];
    out.push_back(kAlphabet[(v >> 18) & 63]);
    out.push_back(kAlphabet[(v >> 12) & 63]);
    out.push_back(kAlphabet[(v >> 6) & 63]);
    out.push_back(kAlphabet[v & 63]);
  }
  if (i + 1 == size) {
    const std::uint32_t v = std::uint32_t{data[i]} << 16;
    out.push_back(kAlphabet[(v >> 18) & 63]);
    out.push_back(kAlphabet[(v >> 12) & 63]);
    out += "==";
  } else if (i + 2 == size) {
    const std::uint32_t v = (std::uint32_t{data[i]} << 16) | (std::uint32_t{data[i + 1]} << 8);
    out.push_back(kAlphabet[(v >> 18) & 63]);
    out.push_back(kAlphabet[(v >> 12) & 63]);
    out.push_back(kAlphabet[(v >> 6) & 63]);
    out.push_back('=');
  }
  return out;
}

[[nodiscard]] std::string websocket_accept_key(std::string_view client_key) {
  const std::string input = std::string(client_key) + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
  const auto digest = sha1(input);
  return base64(digest.data(), digest.size());
}

// ---- WebSocket framing -----------------------------------------------------------------

using Packet = std::shared_ptr<const std::vector<std::byte>>;

constexpr std::uint8_t kOpContinuation = 0x0;
constexpr std::uint8_t kOpText = 0x1;
constexpr std::uint8_t kOpBinary = 0x2;
constexpr std::uint8_t kOpClose = 0x8;
constexpr std::uint8_t kOpPing = 0x9;
constexpr std::uint8_t kOpPong = 0xA;
constexpr std::size_t kMaxClientMessage = 1u << 20;  // clients only send tiny requests

[[nodiscard]] Packet make_ws_frame(std::uint8_t opcode, std::span<const std::byte> payload) {
  auto frame = std::make_shared<std::vector<std::byte>>();
  frame->reserve(payload.size() + 10);
  frame->push_back(static_cast<std::byte>(0x80u | opcode));  // FIN + opcode, server frames are unmasked
  const std::size_t n = payload.size();
  if (n < 126) {
    frame->push_back(static_cast<std::byte>(n));
  } else if (n <= 0xFFFF) {
    frame->push_back(static_cast<std::byte>(126));
    frame->push_back(static_cast<std::byte>((n >> 8) & 0xFF));
    frame->push_back(static_cast<std::byte>(n & 0xFF));
  } else {
    frame->push_back(static_cast<std::byte>(127));
    for (int i = 7; i >= 0; --i) frame->push_back(static_cast<std::byte>((static_cast<std::uint64_t>(n) >> (i * 8)) & 0xFF));
  }
  frame->insert(frame->end(), payload.begin(), payload.end());
  return frame;
}

// ---- one client connection ---------------------------------------------------------------

class Connection final : public WsClient {
 public:
  Connection(socket_t sock, std::uint64_t id, std::size_t max_queue_bytes)
      : sock_(sock), id_(id), max_queue_bytes_(max_queue_bytes) {}

  Connection(const Connection&) = delete;
  Connection& operator=(const Connection&) = delete;

  ~Connection() override {
    shutdown();
    writer_.request_stop();
    if (writer_.joinable()) writer_.join();
    close_socket(sock_);
  }

  bool send(std::span<const std::byte> message) override { return enqueue(make_ws_frame(kOpBinary, message)); }
  [[nodiscard]] std::uint64_t id() const noexcept override { return id_; }
  [[nodiscard]] socket_t socket() const noexcept { return sock_; }

  bool enqueue(Packet packet) {
    bool overflow = false;
    {
      std::lock_guard lock(mu_);
      if (closed_) return false;
      if (queued_bytes_ + packet->size() > max_queue_bytes_) {
        overflow = true;
      } else {
        queued_bytes_ += packet->size();
        queue_.push_back(std::move(packet));
      }
    }
    if (overflow) {
      shutdown();
      return false;
    }
    cv_.notify_one();
    return true;
  }

  void start_writer() {
    writer_ = std::jthread([this](std::stop_token st) { writer_loop(st); });
  }

  // Stop accepting packets, drop whatever is queued and unblock every thread.
  void shutdown() noexcept {
    {
      std::lock_guard lock(mu_);
      closed_ = true;
      queue_.clear();
      queued_bytes_ = 0;
    }
    live.store(false, std::memory_order_release);
    cv_.notify_all();
    shutdown_socket(sock_);
  }

  // Let the writer flush what is queued (e.g. a close frame), then shut down.
  void close_after_flush() {
    {
      std::lock_guard lock(mu_);
      close_after_flush_ = true;
    }
    cv_.notify_all();
  }

  bool wait_closed(std::chrono::milliseconds timeout) {
    std::unique_lock lock(mu_);
    return cv_.wait_for(lock, timeout, [&] { return closed_; });
  }

  std::atomic<bool> live{false};

 private:
  void writer_loop(const std::stop_token& st) {
    std::deque<Packet> local;
    for (;;) {
      {
        std::unique_lock lock(mu_);
        cv_.wait(lock, st, [&] { return !queue_.empty() || closed_ || close_after_flush_; });
        if (closed_ || st.stop_requested()) return;
        if (queue_.empty()) {
          if (close_after_flush_) {
            lock.unlock();
            shutdown();
            return;
          }
          continue;
        }
        local.swap(queue_);
        queued_bytes_ = 0;
      }
      for (const Packet& p : local) {
        if (!send_all(sock_, p->data(), p->size())) {
          shutdown();
          return;
        }
      }
      local.clear();
    }
  }

  socket_t sock_;
  std::uint64_t id_;
  std::size_t max_queue_bytes_;

  std::mutex mu_;
  std::condition_variable_any cv_;
  std::deque<Packet> queue_;
  std::size_t queued_bytes_ = 0;
  bool closed_ = false;
  bool close_after_flush_ = false;

  std::jthread writer_;  // last member: joined first
};

// ---- HTTP helpers ----------------------------------------------------------------------------

struct ParsedRequest {
  std::string method;
  std::string target;
  std::string path;
  std::string query;
  std::vector<std::pair<std::string, std::string>> headers;  // names lower-cased
};

[[nodiscard]] std::string to_lower(std::string_view s) {
  std::string out(s);
  for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return out;
}

[[nodiscard]] std::string_view trim(std::string_view s) {
  while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.remove_prefix(1);
  while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r')) s.remove_suffix(1);
  return s;
}

[[nodiscard]] std::string header_value(const ParsedRequest& req, std::string_view name) {
  for (const auto& [k, v] : req.headers) {
    if (k == name) return v;
  }
  return {};
}

[[nodiscard]] bool read_http_head(socket_t s, std::string& head) {
  head.clear();
  char buf[2048];
  while (head.size() < 16 * 1024) {
    const long n = recv_some(s, buf, sizeof(buf));
    if (n <= 0) return false;
    head.append(buf, static_cast<std::size_t>(n));
    if (head.find("\r\n\r\n") != std::string::npos) return true;
  }
  return false;
}

[[nodiscard]] bool parse_request(const std::string& head, ParsedRequest& req) {
  const std::size_t line_end = head.find("\r\n");
  if (line_end == std::string::npos) return false;
  const std::string_view line(head.data(), line_end);
  const std::size_t sp1 = line.find(' ');
  if (sp1 == std::string_view::npos) return false;
  const std::size_t sp2 = line.find(' ', sp1 + 1);
  if (sp2 == std::string_view::npos) return false;
  req.method = std::string(line.substr(0, sp1));
  req.target = std::string(line.substr(sp1 + 1, sp2 - sp1 - 1));
  if (req.target.empty() || req.target.front() != '/') return false;
  const std::size_t q = req.target.find('?');
  req.path = q == std::string::npos ? req.target : req.target.substr(0, q);
  req.query = q == std::string::npos ? std::string() : req.target.substr(q + 1);

  std::size_t pos = line_end + 2;
  while (pos < head.size()) {
    const std::size_t eol = head.find("\r\n", pos);
    if (eol == std::string::npos || eol == pos) break;
    const std::string_view h(head.data() + pos, eol - pos);
    const std::size_t colon = h.find(':');
    if (colon != std::string_view::npos) {
      req.headers.emplace_back(to_lower(trim(h.substr(0, colon))), std::string(trim(h.substr(colon + 1))));
    }
    pos = eol + 2;
  }
  return true;
}

[[nodiscard]] std::string_view status_text(int status) noexcept {
  switch (status) {
    case 101: return "Switching Protocols";
    case 200: return "OK";
    case 400: return "Bad Request";
    case 403: return "Forbidden";
    case 404: return "Not Found";
    case 405: return "Method Not Allowed";
    case 500: return "Internal Server Error";
    case 503: return "Service Unavailable";
    default: return "Unknown";
  }
}

bool send_http(socket_t s, int status, std::string_view content_type, std::span<const std::byte> body,
               const std::vector<std::pair<std::string, std::string>>& extra, bool head_only) {
  std::string head = "HTTP/1.1 " + std::to_string(status) + " " + std::string(status_text(status)) + "\r\n";
  head += "Content-Type: " + std::string(content_type) + "\r\n";
  head += "Content-Length: " + std::to_string(body.size()) + "\r\n";
  head += "Cache-Control: no-store\r\nX-Content-Type-Options: nosniff\r\nReferrer-Policy: no-referrer\r\nConnection: close\r\n";
  for (const auto& [k, v] : extra) head += k + ": " + v + "\r\n";
  head += "\r\n";
  if (!send_all(s, reinterpret_cast<const std::byte*>(head.data()), head.size())) return false;
  return head_only || body.empty() || send_all(s, body.data(), body.size());
}

bool send_text(socket_t s, int status, std::string_view text, bool head_only = false) {
  return send_http(s, status, "text/plain; charset=utf-8",
                   std::span<const std::byte>(reinterpret_cast<const std::byte*>(text.data()), text.size()), {}, head_only);
}

constexpr std::string_view kFallbackHtml =
    "<!doctype html><html><head><meta charset=\"utf-8\"><title>ChronoTrace</title>"
    "<style>body{font:15px system-ui,sans-serif;background:#0d1117;color:#c9d1d9;max-width:44rem;margin:4rem auto;padding:0 1rem}"
    "code{background:#161b22;padding:.15rem .4rem;border-radius:4px}a{color:#58a6ff}</style></head><body>"
    "<h1>ChronoTrace is running</h1>"
    "<p>The telemetry server is up, but this binary was built without the dashboard assets.</p>"
    "<p>Build the frontend and rebuild: <code>cd web &amp;&amp; npm install &amp;&amp; npm run build</code>, then run "
    "<code>cmake --build --preset default</code> (or configure with Node.js on PATH so CMake does it for you).</p>"
    "<p>The raw API is available meanwhile: <a href=\"/api/status\">/api/status</a>, WebSocket <code>/ws</code>, "
    "<a href=\"/export.ctrace\">/export.ctrace</a>.</p></body></html>";

[[nodiscard]] bool is_loopback_name(std::string_view host) noexcept {
  return host == "localhost" || host == "127.0.0.1" || host == "[::1]" || host == "::1";
}

[[nodiscard]] std::string_view host_without_port(std::string_view host) noexcept {
  if (!host.empty() && host.front() == '[') {
    const std::size_t close = host.find(']');
    return close == std::string_view::npos ? host : host.substr(0, close + 1);
  }
  const std::size_t colon = host.rfind(':');
  return colon == std::string_view::npos ? host : host.substr(0, colon);
}

}  // namespace

// ---- Server::Impl ----------------------------------------------------------------------------------

struct Server::Impl {
  Impl(ServerConfig cfg, IServerHandler& h) : config(std::move(cfg)), handler(h) {
#if defined(_WIN32)
    WSADATA data{};
    winsock_ok = ::WSAStartup(MAKEWORD(2, 2), &data) == 0;
#endif
  }
  ~Impl() {
#if defined(_WIN32)
    if (winsock_ok) ::WSACleanup();
#endif
  }

  struct Worker {
    std::jthread thread;
    std::shared_ptr<std::atomic<bool>> done;
  };

  bool start(std::string& error);
  void stop();
  void accept_loop(const std::stop_token& st);
  void serve(const std::stop_token& st, const std::shared_ptr<Connection>& conn);
  void handle_http(socket_t s, const ParsedRequest& req);
  void handle_websocket(const std::stop_token& st, Connection& conn, const ParsedRequest& req);
  void read_loop(const std::stop_token& st, Connection& conn);
  bool host_allowed(const ParsedRequest& req) const;
  bool origin_allowed(const ParsedRequest& req) const;
  void remove_connection(const std::shared_ptr<Connection>& conn);
  void reap_workers();

  ServerConfig config;
  IServerHandler& handler;
#if defined(_WIN32)
  bool winsock_ok = false;
#endif

  socket_t listen_socket = kInvalidSocket;
  std::uint16_t bound_port = 0;
  bool loopback_only = false;
  std::atomic<std::uint64_t> next_id{1};

  mutable std::mutex mu;
  std::vector<std::shared_ptr<Connection>> connections;
  std::list<Worker> workers;
  std::jthread acceptor;
  bool running = false;
};

bool Server::Impl::start(std::string& error) {
  if (running) return true;
#if defined(_WIN32)
  if (!winsock_ok) {
    error = "WSAStartup failed";
    return false;
  }
#endif
  addrinfo hints{};
  hints.ai_family = AF_UNSPEC;
  hints.ai_socktype = SOCK_STREAM;
  hints.ai_flags = AI_PASSIVE | AI_NUMERICSERV;
  addrinfo* result = nullptr;
  const std::string port_text = std::to_string(config.port);
  if (::getaddrinfo(config.bind_address.c_str(), port_text.c_str(), &hints, &result) != 0 || result == nullptr) {
    error = "cannot resolve bind address '" + config.bind_address + "'";
    return false;
  }

  std::string last_error = "no usable address";
  for (addrinfo* ai = result; ai != nullptr; ai = ai->ai_next) {
    socket_t s = ::socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
    if (s == kInvalidSocket) {
      last_error = last_socket_error();
      continue;
    }
#if defined(_WIN32)
    const BOOL exclusive = TRUE;  // never share the port with another process
    ::setsockopt(s, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&exclusive), sizeof(exclusive));
#else
    const int reuse = 1;
    ::setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
#endif
    if (::bind(s, ai->ai_addr, static_cast<int>(ai->ai_addrlen)) == 0 && ::listen(s, 16) == 0) {
      listen_socket = s;
      break;
    }
    last_error = last_socket_error();
    close_socket(s);
  }
  ::freeaddrinfo(result);

  if (listen_socket == kInvalidSocket) {
    error = "cannot listen on " + config.bind_address + ":" + port_text + " (" + last_error + ")";
    return false;
  }

  sockaddr_storage addr{};
#if defined(_WIN32)
  int len = static_cast<int>(sizeof(addr));
#else
  socklen_t len = sizeof(addr);
#endif
  bound_port = config.port;
  if (::getsockname(listen_socket, reinterpret_cast<sockaddr*>(&addr), &len) == 0) {
    if (addr.ss_family == AF_INET) {
      bound_port = ntohs(reinterpret_cast<sockaddr_in*>(&addr)->sin_port);
    } else if (addr.ss_family == AF_INET6) {
      bound_port = ntohs(reinterpret_cast<sockaddr_in6*>(&addr)->sin6_port);
    }
  }

  const std::string bind_lower = to_lower(config.bind_address);
  loopback_only = is_loopback_name(bind_lower) || bind_lower.rfind("127.", 0) == 0;
  running = true;
  acceptor = std::jthread([this](std::stop_token st) { accept_loop(st); });
  return true;
}

void Server::Impl::stop() {
  if (!running) return;
  running = false;
  acceptor.request_stop();
  if (acceptor.joinable()) acceptor.join();
  if (listen_socket != kInvalidSocket) {
    close_socket(listen_socket);
    listen_socket = kInvalidSocket;
  }

  std::vector<std::shared_ptr<Connection>> conns;
  {
    std::lock_guard lock(mu);
    conns = connections;
  }
  for (const auto& c : conns) c->shutdown();

  std::list<Worker> to_join;
  {
    std::lock_guard lock(mu);
    to_join.swap(workers);
  }
  to_join.clear();  // jthread destructors request stop and join

  std::lock_guard lock(mu);
  connections.clear();
}

void Server::Impl::reap_workers() {
  std::lock_guard lock(mu);
  for (auto it = workers.begin(); it != workers.end();) {
    if (it->done->load(std::memory_order_acquire)) {
      it = workers.erase(it);  // the thread has finished; join is immediate
    } else {
      ++it;
    }
  }
}

void Server::Impl::remove_connection(const std::shared_ptr<Connection>& conn) {
  std::lock_guard lock(mu);
  connections.erase(std::remove(connections.begin(), connections.end(), conn), connections.end());
}

void Server::Impl::accept_loop(const std::stop_token& st) {
  while (!st.stop_requested()) {
    reap_workers();

#if defined(_WIN32)
    WSAPOLLFD pfd{};
    pfd.fd = listen_socket;
    pfd.events = POLLRDNORM;
    const int ready = ::WSAPoll(&pfd, 1, 200);
#else
    pollfd pfd{};
    pfd.fd = listen_socket;
    pfd.events = POLLIN;
    const int ready = ::poll(&pfd, 1, 200);
#endif
    if (ready <= 0) continue;

    const socket_t client = ::accept(listen_socket, nullptr, nullptr);
    if (client == kInvalidSocket) continue;
    set_no_delay(client);

    std::size_t current = 0;
    {
      std::lock_guard lock(mu);
      current = connections.size();
    }
    if (current >= config.max_clients) {
      (void)send_text(client, 503, "too many clients\n");
      close_socket(client);
      continue;
    }

    auto conn = std::make_shared<Connection>(client, next_id.fetch_add(1), config.max_queue_bytes);
    auto done = std::make_shared<std::atomic<bool>>(false);
    std::lock_guard lock(mu);
    connections.push_back(conn);
    workers.emplace_back();
    Worker& worker = workers.back();
    worker.done = done;
    worker.thread = std::jthread([this, conn, done](std::stop_token token) {
      serve(token, conn);
      remove_connection(conn);
      done->store(true, std::memory_order_release);
    });
  }
}

bool Server::Impl::host_allowed(const ParsedRequest& req) const {
  if (!loopback_only) return true;
  const std::string host = header_value(req, "host");
  if (host.empty()) return false;
  return is_loopback_name(to_lower(host_without_port(host)));
}

bool Server::Impl::origin_allowed(const ParsedRequest& req) const {
  const std::string origin = header_value(req, "origin");
  if (origin.empty()) return true;  // non-browser clients send no Origin
  const std::string host = header_value(req, "host");
  if (!host.empty() && (origin == "http://" + host || origin == "https://" + host)) return true;
  return std::find(config.allowed_origins.begin(), config.allowed_origins.end(), origin) != config.allowed_origins.end();
}

void Server::Impl::serve(const std::stop_token& st, const std::shared_ptr<Connection>& conn) {
  const socket_t s = conn->socket();
  set_recv_timeout(s, 10'000);  // slow-loris protection while reading the request head

  std::string head;
  if (!read_http_head(s, head)) {
    conn->shutdown();
    return;
  }
  ParsedRequest req;
  if (!parse_request(head, req)) {
    (void)send_text(s, 400, "bad request\n");
    conn->shutdown();
    return;
  }
  if (!host_allowed(req)) {
    (void)send_text(s, 403, "forbidden host\n");
    conn->shutdown();
    return;
  }

  const std::string upgrade = to_lower(header_value(req, "upgrade"));
  const std::string connection_hdr = to_lower(header_value(req, "connection"));
  if (upgrade == "websocket" && connection_hdr.find("upgrade") != std::string::npos) {
    handle_websocket(st, *conn, req);
  } else {
    handle_http(s, req);
    conn->shutdown();
  }
}

void Server::Impl::handle_http(socket_t s, const ParsedRequest& req) {
  const bool head_only = req.method == "HEAD";
  if (req.method != "GET" && !head_only) {
    (void)send_text(s, 405, "method not allowed\n");
    return;
  }

  HttpRequest request{req.method, req.path, req.query};
  HttpResponse response;
  bool handled = false;
  try {
    handled = handler.on_http(request, response);
  } catch (...) {
    (void)send_text(s, 500, "internal error\n", head_only);
    return;
  }
  if (handled) {
    (void)send_http(s, response.status, response.content_type, response.body, response.headers, head_only);
    return;
  }

  if (const assets::Asset* asset = assets::find(req.path)) {
    (void)send_http(s, 200, asset->mime,
                    std::span<const std::byte>(reinterpret_cast<const std::byte*>(asset->data), asset->size), {}, head_only);
    return;
  }
  if ((req.path == "/" || req.path == "/index.html") && assets::all().empty()) {
    (void)send_http(s, 200, "text/html; charset=utf-8",
                    std::span<const std::byte>(reinterpret_cast<const std::byte*>(kFallbackHtml.data()), kFallbackHtml.size()),
                    {}, head_only);
    return;
  }
  (void)send_text(s, 404, "not found\n", head_only);
}

void Server::Impl::handle_websocket(const std::stop_token& st, Connection& conn, const ParsedRequest& req) {
  const socket_t s = conn.socket();
  const std::string key = header_value(req, "sec-websocket-key");
  if (req.path != "/ws" || req.method != "GET" || key.empty() || header_value(req, "sec-websocket-version") != "13") {
    (void)send_text(s, req.path == "/ws" ? 400 : 404, "bad websocket request\n");
    conn.shutdown();
    return;
  }
  if (!origin_allowed(req)) {
    (void)send_text(s, 403, "origin not allowed\n");
    conn.shutdown();
    return;
  }

  const std::string response = "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                               "Sec-WebSocket-Accept: " + websocket_accept_key(key) + "\r\n\r\n";
  if (!send_all(s, reinterpret_cast<const std::byte*>(response.data()), response.size())) {
    conn.shutdown();
    return;
  }

  set_recv_timeout(s, 0);  // block indefinitely; stop() unblocks via shutdown()
  conn.start_writer();
  try {
    handler.on_open(conn);
  } catch (...) {
    conn.shutdown();
    return;
  }
  conn.live.store(true, std::memory_order_release);

  read_loop(st, conn);
  if (!conn.wait_closed(std::chrono::milliseconds(0))) {
    // Graceful close requested by the peer: give the writer a moment to flush the close frame.
    (void)conn.wait_closed(std::chrono::milliseconds(300));
  }
  conn.shutdown();
}

void Server::Impl::read_loop(const std::stop_token& st, Connection& conn) {
  const socket_t s = conn.socket();
  std::vector<std::byte> message;
  std::vector<std::byte> payload;
  bool in_fragment = false;
  std::uint8_t fragment_opcode = 0;

  while (!st.stop_requested()) {
    std::uint8_t h[2];
    if (!recv_exact(s, h, 2)) return;
    const bool fin = (h[0] & 0x80u) != 0;
    const std::uint8_t opcode = h[0] & 0x0Fu;
    const bool masked = (h[1] & 0x80u) != 0;
    std::uint64_t len = h[1] & 0x7Fu;
    if (len == 126) {
      std::uint8_t e[2];
      if (!recv_exact(s, e, 2)) return;
      len = (std::uint64_t{e[0]} << 8) | e[1];
    } else if (len == 127) {
      std::uint8_t e[8];
      if (!recv_exact(s, e, 8)) return;
      len = 0;
      for (std::uint8_t b : e) len = (len << 8) | b;
    }
    if (!masked) return;  // RFC 6455 5.1: clients must mask every frame
    std::uint8_t mask[4];
    if (!recv_exact(s, mask, 4)) return;
    if (len > kMaxClientMessage) return;

    payload.resize(static_cast<std::size_t>(len));
    if (len != 0 && !recv_exact(s, payload.data(), payload.size())) return;
    for (std::size_t i = 0; i < payload.size(); ++i) payload[i] ^= static_cast<std::byte>(mask[i & 3u]);

    if (opcode >= 0x8) {  // control frames
      if (!fin || len > 125) return;
      if (opcode == kOpClose) {
        const std::size_t echo = std::min<std::size_t>(payload.size(), 2);
        (void)conn.enqueue(make_ws_frame(kOpClose, std::span<const std::byte>(payload.data(), echo)));
        conn.close_after_flush();
        return;
      }
      if (opcode == kOpPing) (void)conn.enqueue(make_ws_frame(kOpPong, payload));
      continue;  // pongs and unknown control frames are ignored
    }

    if (opcode == kOpContinuation) {
      if (!in_fragment) return;
      message.insert(message.end(), payload.begin(), payload.end());
    } else if (opcode == kOpText || opcode == kOpBinary) {
      if (in_fragment) return;
      message = payload;
      fragment_opcode = opcode;
    } else {
      return;  // reserved opcode
    }
    if (message.size() > kMaxClientMessage) return;

    if (fin) {
      in_fragment = false;
      if (fragment_opcode == kOpBinary) {
        try {
          handler.on_message(conn, message);
        } catch (...) {
          return;
        }
      }
      message.clear();
    } else {
      in_fragment = true;
    }
  }
}

// ---- Server -------------------------------------------------------------------------------------------

Server::Server(ServerConfig config, IServerHandler& handler) : impl_(std::make_unique<Impl>(std::move(config), handler)) {}
Server::~Server() { stop(); }

bool Server::start(std::string& error) { return impl_->start(error); }
void Server::stop() { impl_->stop(); }

void Server::broadcast(std::span<const std::byte> message) {
  const Packet packet = make_ws_frame(kOpBinary, message);
  std::vector<std::shared_ptr<Connection>> targets;
  {
    std::lock_guard lock(impl_->mu);
    for (const auto& c : impl_->connections) {
      if (c->live.load(std::memory_order_acquire)) targets.push_back(c);
    }
  }
  for (const auto& c : targets) (void)c->enqueue(packet);
}

std::uint16_t Server::port() const noexcept { return impl_->bound_port; }

std::size_t Server::client_count() const {
  std::lock_guard lock(impl_->mu);
  std::size_t n = 0;
  for (const auto& c : impl_->connections) {
    if (c->live.load(std::memory_order_acquire)) ++n;
  }
  return n;
}

}  // namespace chronotrace
