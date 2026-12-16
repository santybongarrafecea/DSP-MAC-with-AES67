// Servidor HTTP + WebSocket mínimo, sin dependencias. Sirve la UI web y el canal de
// control. Corre en un solo hilo propio; los callbacks se llaman desde ese hilo.
#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace dspaes::control {

// Clave de respuesta del handshake (RFC 6455): base64(sha1(key + GUID)).
std::string websocket_accept_key(const std::string& client_key);
std::string base64_encode(const uint8_t* data, size_t len);
// false si el texto no es base64 válido.
bool base64_decode(const std::string& text, std::string& out);
void sha1(const uint8_t* data, size_t len, uint8_t out[20]);

struct StaticFile {
  std::string content_type;
  std::string body;
};

class WsServer {
 public:
  using ClientId = uint64_t;
  struct Callbacks {
    std::function<void(ClientId)> on_open;
    std::function<void(ClientId, const std::string&)> on_message;
    std::function<void(ClientId)> on_close;
    std::function<void()> on_tick;  // cada tick_ms, para meters
  };

  ~WsServer();
  // bind_addr "0.0.0.0" para aceptar desde el celular o la tablet en la misma red.
  bool start(const std::string& bind_addr, uint16_t port, Callbacks cb, int tick_ms,
             std::string& error);
  void stop();
  uint16_t port() const { return port_; }

  void add_file(const std::string& path, StaticFile f) { files_[path] = std::move(f); }

  // Se pueden llamar desde cualquier hilo.
  void send(ClientId id, const std::string& text);
  void send_binary(ClientId id, const std::string& data);
  void broadcast(const std::string& text);
  size_t client_count() const;

 private:
  struct Client {
    int fd = -1;
    bool websocket = false;
    bool closing = false;
    std::string in, out;
    std::string frag;  // mensaje fragmentado en curso
  };
  void loop();
  void handle_http(ClientId id, Client& c);
  void handle_ws(ClientId id, Client& c);
  static std::string frame(uint8_t opcode, const std::string& payload);

  int listen_fd_ = -1;
  int wake_pipe_[2] = {-1, -1};
  uint16_t port_ = 0;
  int tick_ms_ = 50;
  Callbacks cb_;
  std::map<std::string, StaticFile> files_;
  mutable std::mutex mutex_;  // protege clients_[...].out
  std::map<ClientId, Client> clients_;
  ClientId next_id_ = 1;
  std::atomic<bool> running_{false};
  std::thread thread_;
};

}  // namespace dspaes::control
