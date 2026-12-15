// Entradas MIDI (Core MIDI). Por ahora se eligen y se muestra la actividad; el mapeo a
// controles del mixer viene después. En Linux no hay dispositivos.
#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

namespace dspaes::engine {

std::vector<std::string> list_midi_inputs();

class MidiInput {
 public:
  MidiInput();
  ~MidiInput();
  MidiInput(const MidiInput&) = delete;
  MidiInput& operator=(const MidiInput&) = delete;

  // name: nombre exacto o parte; "*" = todas las entradas.
  bool open(const std::string& name, std::string& error);
  void close();
  bool is_open() const { return open_; }
  uint64_t messages() const { return messages_.load(); }
  // Último mensaje en texto ("CC 7 = 100 (canal 1)"), para mostrar en la UI.
  std::string last() const;

  // Usado por el callback de Core MIDI.
  void on_bytes(const uint8_t* data, size_t len);

 private:
  struct Impl;
  Impl* impl_ = nullptr;
  bool open_ = false;
  std::atomic<uint64_t> messages_{0};
  mutable std::mutex mu_;
  std::string last_;
};

}  // namespace dspaes::engine
