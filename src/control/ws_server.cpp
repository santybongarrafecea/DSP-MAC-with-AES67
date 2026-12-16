#include "control/ws_server.hpp"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstring>

namespace dspaes::control {

// ---------- SHA-1 y base64 (solo para el handshake) ----------

void sha1(const uint8_t* data, size_t len, uint8_t out[20]) {
  uint32_t h[5] = {0x67452301, 0xEFCDAB89, 0x98BADCFE, 0x10325476, 0xC3D2E1F0};
  std::vector<uint8_t> msg(data, data + len);
  const uint64_t bits = uint64_t(len) * 8;
  msg.push_back(0x80);
  while (msg.size() % 64 != 56) msg.push_back(0);
  for (int i = 7; i >= 0; --i) msg.push_back(uint8_t(bits >> (i * 8)));
  auto rol = [](uint32_t x, int n) { return (x << n) | (x >> (32 - n)); };
  for (size_t off = 0; off < msg.size(); off += 64) {
    uint32_t w[80];
    for (int i = 0; i < 16; ++i) {
      w[i] = uint32_t(msg[off + size_t(i) * 4]) << 24 | uint32_t(msg[off + size_t(i) * 4 + 1]) << 16 |
             uint32_t(msg[off + size_t(i) * 4 + 2]) << 8 | uint32_t(msg[off + size_t(i) * 4 + 3]);
    }
    for (int i = 16; i < 80; ++i) w[i] = rol(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
    uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
    for (int i = 0; i < 80; ++i) {
      uint32_t f, k;
      if (i < 20) {
        f = (b & c) | (~b & d);
        k = 0x5A827999;
      } else if (i < 40) {
        f = b ^ c ^ d;
        k = 0x6ED9EBA1;
      } else if (i < 60) {
        f = (b & c) | (b & d) | (c & d);
        k = 0x8F1BBCDC;
      } else {
        f = b ^ c ^ d;
        k = 0xCA62C1D6;
      }
      const uint32_t tmp = rol(a, 5) + f + e + k + w[i];
      e = d;
      d = c;
      c = rol(b, 30);
      b = a;
      a = tmp;
    }
    h[0] += a;
    h[1] += b;
    h[2] += c;
    h[3] += d;
    h[4] += e;
  }
  for (int i = 0; i < 5; ++i) {
    out[i * 4] = uint8_t(h[i] >> 24);
    out[i * 4 + 1] = uint8_t(h[i] >> 16);
    out[i * 4 + 2] = uint8_t(h[i] >> 8);
    out[i * 4 + 3] = uint8_t(h[i]);
  }
}

std::string base64_encode(const uint8_t* d, size_t len) {
  static const char* tbl = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string out;
  for (size_t i = 0; i < len; i += 3) {
    const uint32_t v = uint32_t(d[i]) << 16 | (i + 1 < len ? uint32_t(d[i + 1]) << 8 : 0) |
                       (i + 2 < len ? uint32_t(d[i + 2]) : 0);
    out += tbl[(v >> 18) & 63];
    out += tbl[(v >> 12) & 63];
    out += i + 1 < len ? tbl[(v >> 6) & 63] : '=';
    out += i + 2 < len ? tbl[v & 63] : '=';
  }
  return out;
}

bool base64_decode(const std::string& t, std::string& out) {
  auto val = [](char c) -> int {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+' || c == '-') return 62;
    if (c == '/' || c == '_') return 63;
    return -1;
  };
  out.clear();
  uint32_t acc = 0;
  int bits = 0;
  for (char c : t) {
    if (c == '=' || c == '\n' || c == '\r' || c == ' ') continue;
    const int v = val(c);
    if (v < 0) return false;
    acc = (acc << 6) | uint32_t(v);
    bits += 6;
    if (bits >= 8) {
      bits -= 8;
      out.push_back(char((acc >> bits) & 0xff));
    }
  }
  return true;
}

std::string websocket_accept_key(const std::string& key) {
  const std::string s = key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
  uint8_t h[20];
  sha1(reinterpret_cast<const uint8_t*>(s.data()), s.size(), h);
  return base64_encode(h, 20);
}

// ---------- servidor ----------

namespace {
void set_nonblock(int fd) { fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK); }

std::string lower(std::string s) {
  for (auto& c : s) c = char(std::tolower(static_cast<unsigned char>(c)));
  return s;
}

std::string header_value(const std::string& req, const std::string& name) {
  const std::string l = lower(req);
  const std::string key = "\r\n" + lower(name) + ":";
  const auto p = l.find(key);
  if (p == std::string::npos) return "";
  auto start = p + key.size();
  const auto end = req.find("\r\n", start);
  while (start < end && (req[start] == ' ' || req[start] == '\t')) ++start;
  return req.substr(start, end - start);
}
}  // namespace

WsServer::~WsServer() { stop(); }

bool WsServer::start(const std::string& bind_addr, uint16_t port, Callbacks cb, int tick_ms,
                     std::string& error) {
  cb_ = std::move(cb);
  tick_ms_ = tick_ms > 0 ? tick_ms : 50;
  listen_fd_ = socket(AF_INET, SOCK_STREAM, 0);
  if (listen_fd_ < 0) {
    error = std::string("socket: ") + std::strerror(errno);
    return false;
  }
  int one = 1;
  setsockopt(listen_fd_, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
  sockaddr_in a{};
  a.sin_family = AF_INET;
  a.sin_port = htons(port);
  if (inet_pton(AF_INET, bind_addr.c_str(), &a.sin_addr) != 1) {
    error = "dirección inválida: " + bind_addr;
    return false;
  }
  if (bind(listen_fd_, reinterpret_cast<sockaddr*>(&a), sizeof a) < 0) {
    error = "no pude abrir el puerto " + std::to_string(port) + ": " + std::strerror(errno);
    close(listen_fd_);
    listen_fd_ = -1;
    return false;
  }
  listen(listen_fd_, 16);
  set_nonblock(listen_fd_);
  socklen_t alen = sizeof a;
  getsockname(listen_fd_, reinterpret_cast<sockaddr*>(&a), &alen);
  port_ = ntohs(a.sin_port);
  if (pipe(wake_pipe_) != 0) {
    error = "pipe falló";
    return false;
  }
  set_nonblock(wake_pipe_[0]);
  set_nonblock(wake_pipe_[1]);
  running_ = true;
  thread_ = std::thread([this] { loop(); });
  return true;
}

void WsServer::stop() {
  if (!running_.exchange(false)) return;
  const char b = 0;
  (void)!write(wake_pipe_[1], &b, 1);
  if (thread_.joinable()) thread_.join();
  for (auto& [id, c] : clients_) close(c.fd);
  clients_.clear();
  close(listen_fd_);
  close(wake_pipe_[0]);
  close(wake_pipe_[1]);
  listen_fd_ = wake_pipe_[0] = wake_pipe_[1] = -1;
}

std::string WsServer::frame(uint8_t opcode, const std::string& payload) {
  std::string f;
  f += char(0x80 | opcode);
  const size_t n = payload.size();
  if (n < 126) {
    f += char(n);
  } else if (n < 65536) {
    f += char(126);
    f += char(n >> 8);
    f += char(n & 0xFF);
  } else {
    f += char(127);
    for (int i = 7; i >= 0; --i) f += char((uint64_t(n) >> (i * 8)) & 0xFF);
  }
  f += payload;
  return f;
}

void WsServer::send(ClientId id, const std::string& text) {
  {
    std::lock_guard<std::mutex> lk(mutex_);
    auto it = clients_.find(id);
    if (it == clients_.end() || !it->second.websocket) return;
    // Si un cliente lento acumula mucho, se lo desconecta en vez de crecer sin límite.
    if (it->second.out.size() > (8u << 20)) {
      it->second.closing = true;
      return;
    }
    it->second.out += frame(0x1, text);
  }
  const char b = 0;
  (void)!write(wake_pipe_[1], &b, 1);
}

void WsServer::send_binary(ClientId id, const std::string& data) {
  {
    std::lock_guard<std::mutex> lk(mutex_);
    auto it = clients_.find(id);
    if (it == clients_.end() || !it->second.websocket) return;
    // Video: si el cliente no da abasto, se descartan cuadros en vez de acumularlos.
    if (it->second.out.size() > (1u << 20)) return;
    it->second.out += frame(0x2, data);
  }
  const char b = 0;
  (void)!write(wake_pipe_[1], &b, 1);
}

void WsServer::broadcast(const std::string& text) {
  const std::string f = frame(0x1, text);
  {
    std::lock_guard<std::mutex> lk(mutex_);
    for (auto& [id, c] : clients_) {
      if (!c.websocket) continue;
      if (c.out.size() > (8u << 20)) {
        c.closing = true;
        continue;
      }
      c.out += f;
    }
  }
  const char b = 0;
  (void)!write(wake_pipe_[1], &b, 1);
}

size_t WsServer::client_count() const {
  std::lock_guard<std::mutex> lk(mutex_);
  size_t n = 0;
  for (const auto& [id, c] : clients_) n += c.websocket ? 1 : 0;
  return n;
}

void WsServer::handle_http(ClientId id, Client& c) {
  const auto end = c.in.find("\r\n\r\n");
  if (end == std::string::npos) {
    if (c.in.size() > 16384) c.closing = true;
    return;
  }
  const std::string req = c.in.substr(0, end + 4);
  c.in.erase(0, end + 4);
  const auto sp1 = req.find(' ');
  const auto sp2 = req.find(' ', sp1 + 1);
  std::string path = sp1 == std::string::npos ? "/" : req.substr(sp1 + 1, sp2 - sp1 - 1);
  const auto q = path.find('?');
  if (q != std::string::npos) path.resize(q);

  const std::string key = header_value(req, "Sec-WebSocket-Key");
  if (!key.empty() && lower(header_value(req, "Upgrade")) == "websocket") {
    std::lock_guard<std::mutex> lk(mutex_);
    c.out += "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
             "Sec-WebSocket-Accept: " + websocket_accept_key(key) + "\r\n\r\n";
    c.websocket = true;
    return;
  }

  if (path == "/") path = "/index.html";
  const auto it = files_.find(path);
  std::string resp;
  if (it == files_.end()) {
    const std::string body = "No encontrado\n";
    resp = "HTTP/1.1 404 Not Found\r\nContent-Type: text/plain; charset=utf-8\r\nContent-Length: " +
           std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
  } else {
    resp = "HTTP/1.1 200 OK\r\nContent-Type: " + it->second.content_type +
           "\r\nCache-Control: no-cache\r\nContent-Length: " + std::to_string(it->second.body.size()) +
           "\r\nConnection: close\r\n\r\n" + it->second.body;
  }
  std::lock_guard<std::mutex> lk(mutex_);
  c.out += resp;
  c.closing = true;  // se cierra cuando termine de enviar
  (void)id;
}

void WsServer::handle_ws(ClientId id, Client& c) {
  while (true) {
    if (c.in.size() < 2) return;
    const auto* b = reinterpret_cast<const uint8_t*>(c.in.data());
    const bool fin = b[0] & 0x80;
    const uint8_t op = b[0] & 0x0F;
    const bool masked = b[1] & 0x80;
    uint64_t len = b[1] & 0x7F;
    size_t pos = 2;
    if (len == 126) {
      if (c.in.size() < 4) return;
      len = uint64_t(b[2]) << 8 | b[3];
      pos = 4;
    } else if (len == 127) {
      if (c.in.size() < 10) return;
      len = 0;
      for (int i = 0; i < 8; ++i) len = len << 8 | b[2 + i];
      pos = 10;
    }
    if (len > (64u << 20)) {  // un show con muchos plugins y escenas puede pesar varios MB
      c.closing = true;
      return;
    }
    const size_t need = pos + (masked ? 4 : 0) + size_t(len);
    if (c.in.size() < need) return;
    std::string payload = c.in.substr(pos + (masked ? 4 : 0), size_t(len));
    if (masked) {
      const uint8_t* m = b + pos;
      for (size_t i = 0; i < payload.size(); ++i) payload[i] = char(payload[i] ^ m[i % 4]);
    }
    c.in.erase(0, need);

    if (op == 0x8) {  // close
      std::lock_guard<std::mutex> lk(mutex_);
      c.out += frame(0x8, "");
      c.closing = true;
      return;
    }
    if (op == 0x9) {  // ping
      std::lock_guard<std::mutex> lk(mutex_);
      c.out += frame(0xA, payload);
      continue;
    }
    if (op == 0xA) continue;
    if (op == 0x1 || op == 0x2 || op == 0x0) {
      c.frag += payload;
      if (!fin) continue;
      std::string msg;
      msg.swap(c.frag);
      if (cb_.on_message) cb_.on_message(id, msg);
    }
  }
}

void WsServer::loop() {
  auto next_tick = std::chrono::steady_clock::now();
  while (running_) {
    std::vector<pollfd> fds;
    std::vector<ClientId> ids;
    fds.push_back({listen_fd_, POLLIN, 0});
    fds.push_back({wake_pipe_[0], POLLIN, 0});
    {
      std::lock_guard<std::mutex> lk(mutex_);
      for (auto& [id, c] : clients_) {
        short ev = POLLIN;
        if (!c.out.empty()) ev |= POLLOUT;
        fds.push_back({c.fd, ev, 0});
        ids.push_back(id);
      }
    }
    const auto now = std::chrono::steady_clock::now();
    int timeout = int(std::chrono::duration_cast<std::chrono::milliseconds>(next_tick - now).count());
    if (timeout < 0) timeout = 0;
    poll(fds.data(), nfds_t(fds.size()), timeout);
    if (!running_) break;

    if (fds[1].revents & POLLIN) {
      char buf[256];
      while (read(wake_pipe_[0], buf, sizeof buf) > 0) {
      }
    }
    if (fds[0].revents & POLLIN) {
      while (true) {
        const int fd = accept(listen_fd_, nullptr, nullptr);
        if (fd < 0) break;
        set_nonblock(fd);
        int one = 1;
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
#ifdef SO_NOSIGPIPE
        setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#endif
        std::lock_guard<std::mutex> lk(mutex_);
        Client c;
        c.fd = fd;
        clients_[next_id_++] = std::move(c);
      }
    }

    std::vector<ClientId> opened, closed;
    for (size_t k = 0; k < ids.size(); ++k) {
      const ClientId id = ids[k];
      const short re = fds[k + 2].revents;
      auto it = clients_.find(id);  // solo este hilo agrega o borra clientes
      if (it == clients_.end()) continue;
      Client& c = it->second;
      if (re & (POLLIN | POLLHUP | POLLERR)) {
        char buf[16384];
        while (true) {
          const ssize_t n = recv(c.fd, buf, sizeof buf, 0);
          if (n > 0) {
            c.in.append(buf, size_t(n));
            continue;
          }
          if (n == 0 || (errno != EAGAIN && errno != EWOULDBLOCK)) c.closing = true, c.out.clear();
          break;
        }
        const bool was_ws = c.websocket;
        if (!c.websocket) handle_http(id, c);
        if (c.websocket && !was_ws) opened.push_back(id);
        if (c.websocket) handle_ws(id, c);
      }
      {
        std::lock_guard<std::mutex> lk(mutex_);
        while (!c.out.empty()) {
#ifdef MSG_NOSIGNAL
          const ssize_t n = ::send(c.fd, c.out.data(), c.out.size(), MSG_NOSIGNAL);
#else
          const ssize_t n = ::send(c.fd, c.out.data(), c.out.size(), 0);
#endif
          if (n > 0) {
            c.out.erase(0, size_t(n));
            continue;
          }
          if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
          c.out.clear();
          c.closing = true;
          break;
        }
        if (c.closing && c.out.empty()) closed.push_back(id);
      }
    }
    for (const ClientId id : opened) {
      if (cb_.on_open) cb_.on_open(id);
    }
    for (const ClientId id : closed) {
      bool was_ws;
      {
        std::lock_guard<std::mutex> lk(mutex_);
        auto it = clients_.find(id);
        if (it == clients_.end()) continue;
        was_ws = it->second.websocket;
        close(it->second.fd);
        clients_.erase(it);
      }
      if (was_ws && cb_.on_close) cb_.on_close(id);
    }
    if (std::chrono::steady_clock::now() >= next_tick) {
      next_tick += std::chrono::milliseconds(tick_ms_);
      if (next_tick < std::chrono::steady_clock::now()) {
        next_tick = std::chrono::steady_clock::now() + std::chrono::milliseconds(tick_ms_);
      }
      if (cb_.on_tick) cb_.on_tick();
    }
  }
}

}  // namespace dspaes::control
