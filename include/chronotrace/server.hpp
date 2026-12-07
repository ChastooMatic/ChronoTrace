// ChronoTrace - embedded HTTP + WebSocket server.
//
// One listening socket serves both the compiled dashboard (static assets
// embedded in the binary) and the live telemetry stream (RFC 6455 WebSocket on
// /ws). It is hand-written on top of BSD sockets / Winsock, so the single
// standalone binary has no network-library dependency.
//
// Threading: one acceptor thread, plus per connection a reader thread (HTTP
// parsing, WebSocket frame parsing, message dispatch) and a writer thread that
// drains a bounded outgoing queue. send() / broadcast() only enqueue, so a slow
// browser can never stall the telemetry pipeline; a client whose queue grows
// past ServerConfig::max_queue_bytes is disconnected.
//
// Security: the server binds to 127.0.0.1 by default. While bound to a loopback
// address it also rejects requests whose Host header is not a loopback name
// (DNS-rebinding protection) and WebSocket upgrades whose Origin header does not
// match the Host (cross-site WebSocket hijacking protection). Additional
// origins (e.g. the Vite dev server) can be allow-listed.

#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace chronotrace {

// A connected WebSocket client as seen by the application handler.
class WsClient {
 public:
  virtual ~WsClient() = default;

  // Queues one binary WebSocket message (which may contain several protocol
  // messages back to back). Never blocks on the network. Returns false when the
  // client is gone or was dropped for overflowing its queue.
  virtual bool send(std::span<const std::byte> message) = 0;

  [[nodiscard]] virtual std::uint64_t id() const noexcept = 0;
};

struct HttpRequest {
  std::string method;  // "GET" or "HEAD"
  std::string path;    // without query string
  std::string query;   // after '?', not decoded
};

struct HttpResponse {
  int status = 404;
  std::string content_type = "text/plain; charset=utf-8";
  std::vector<std::byte> body;
  std::vector<std::pair<std::string, std::string>> headers;  // extra headers
};

class IServerHandler {
 public:
  virtual ~IServerHandler() = default;

  // A WebSocket handshake completed. Runs on the connection's reader thread;
  // the client starts receiving broadcasts once this returns.
  virtual void on_open(WsClient& client) = 0;

  // A complete binary message arrived from the client.
  virtual void on_message(WsClient& client, std::span<const std::byte> message) = 0;

  // Dynamic HTTP routes. Return true if `response` was filled in; false lets the
  // server fall through to the embedded static assets.
  virtual bool on_http(const HttpRequest& request, HttpResponse& response) = 0;
};

struct ServerConfig {
  std::string bind_address = "127.0.0.1";
  std::uint16_t port = 7878;  // 0 = pick a free port (see Server::port())
  std::size_t max_clients = 16;
  std::size_t max_queue_bytes = 48u * 1024u * 1024u;
  std::vector<std::string> allowed_origins;  // exact Origin values, e.g. "http://localhost:5173"
};

class Server {
 public:
  Server(ServerConfig config, IServerHandler& handler);
  ~Server();

  Server(const Server&) = delete;
  Server& operator=(const Server&) = delete;

  // Binds, listens and starts the acceptor thread.
  [[nodiscard]] bool start(std::string& error);
  void stop();

  // Sends one binary WebSocket message to every client that finished its handshake.
  void broadcast(std::span<const std::byte> message);

  [[nodiscard]] std::uint16_t port() const noexcept;  // actual port after start()
  [[nodiscard]] std::size_t client_count() const;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace chronotrace
