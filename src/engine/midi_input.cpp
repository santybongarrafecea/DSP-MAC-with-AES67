#include "engine/midi_input.hpp"

#include <cstdio>

#ifdef __APPLE__
#include <CoreMIDI/CoreMIDI.h>
#endif

namespace dspaes::engine {

namespace {
std::string describe_midi(const uint8_t* d, size_t len) {
  if (len == 0) return {};
  const int st = d[0] & 0xF0, ch = (d[0] & 0x0F) + 1;
  char buf[96];
  if (st == 0xB0 && len >= 3) std::snprintf(buf, sizeof buf, "CC %d = %d (canal %d)", d[1], d[2], ch);
  else if (st == 0x90 && len >= 3 && d[2] > 0) std::snprintf(buf, sizeof buf, "Nota %d vel %d (canal %d)", d[1], d[2], ch);
  else if ((st == 0x80 || st == 0x90) && len >= 3) std::snprintf(buf, sizeof buf, "Nota %d off (canal %d)", d[1], ch);
  else if (st == 0xC0 && len >= 2) std::snprintf(buf, sizeof buf, "Program %d (canal %d)", d[1] + 1, ch);
  else if (st == 0xE0 && len >= 3) std::snprintf(buf, sizeof buf, "Pitch %d (canal %d)", (d[2] << 7 | d[1]) - 8192, ch);
  else std::snprintf(buf, sizeof buf, "0x%02X (%zu bytes)", d[0], len);
  return buf;
}
}  // namespace

void MidiInput::on_bytes(const uint8_t* data, size_t len) {
  if (len == 0 || data[0] >= 0xF8) return;  // reloj y active sensing: no cuentan
  messages_.fetch_add(1);
  std::lock_guard<std::mutex> lk(mu_);
  last_ = describe_midi(data, len);
}

std::string MidiInput::last() const {
  std::lock_guard<std::mutex> lk(mu_);
  return last_;
}

#ifndef __APPLE__

struct MidiInput::Impl {};
std::vector<std::string> list_midi_inputs() { return {}; }
MidiInput::MidiInput() = default;
MidiInput::~MidiInput() = default;
bool MidiInput::open(const std::string&, std::string& error) {
  error = "MIDI solo está disponible en macOS por ahora";
  return false;
}
void MidiInput::close() {}

#else

namespace {
std::string endpoint_name(MIDIEndpointRef e) {
  CFStringRef s = nullptr;
  if (MIDIObjectGetStringProperty(e, kMIDIPropertyDisplayName, &s) != noErr || !s) return {};
  char buf[256] = {0};
  CFStringGetCString(s, buf, sizeof buf, kCFStringEncodingUTF8);
  CFRelease(s);
  return buf;
}
}  // namespace

struct MidiInput::Impl {
  MIDIClientRef client = 0;
  MIDIPortRef port = 0;
};

std::vector<std::string> list_midi_inputs() {
  std::vector<std::string> out;
  const ItemCount n = MIDIGetNumberOfSources();
  for (ItemCount i = 0; i < n; ++i) {
    const auto name = endpoint_name(MIDIGetSource(i));
    if (!name.empty()) out.push_back(name);
  }
  return out;
}

MidiInput::MidiInput() : impl_(new Impl) {}
MidiInput::~MidiInput() {
  close();
  delete impl_;
}

static void midi_read(const MIDIPacketList* list, void* ref, void*) {
  auto* self = static_cast<MidiInput*>(ref);
  const MIDIPacket* p = &list->packet[0];
  for (UInt32 i = 0; i < list->numPackets; ++i) {
    // Un paquete puede traer varios mensajes seguidos; se toman de a uno.
    size_t k = 0;
    while (k < p->length) {
      const uint8_t s = p->data[k];
      size_t len = 1;
      if (s >= 0xF8) len = 1;
      else if (s == 0xF0) {
        len = p->length - k;  // sysex: el resto del paquete
      } else {
        const int hi = s & 0xF0;
        len = (hi == 0xC0 || hi == 0xD0) ? 2 : 3;
      }
      if (k + len > p->length) len = p->length - k;
      self->on_bytes(p->data + k, len);
      k += len;
    }
    p = MIDIPacketNext(p);
  }
}

bool MidiInput::open(const std::string& name, std::string& error) {
  close();
  if (name.empty()) return true;
  OSStatus st = MIDIClientCreate(CFSTR("DSP AES67"), nullptr, nullptr, &impl_->client);
  if (st != noErr) {
    error = "no pude abrir Core MIDI (error " + std::to_string(int(st)) + ")";
    return false;
  }
  st = MIDIInputPortCreate(impl_->client, CFSTR("entrada"), &midi_read, this, &impl_->port);
  if (st != noErr) {
    error = "no pude crear la entrada MIDI (error " + std::to_string(int(st)) + ")";
    close();
    return false;
  }
  int connected = 0;
  const ItemCount n = MIDIGetNumberOfSources();
  for (ItemCount i = 0; i < n; ++i) {
    const auto src = MIDIGetSource(i);
    const auto nm = endpoint_name(src);
    if (name == "*" || nm == name || (!nm.empty() && nm.find(name) != std::string::npos)) {
      if (MIDIPortConnectSource(impl_->port, src, nullptr) == noErr) ++connected;
    }
  }
  if (connected == 0) {
    error = "no encuentro la entrada MIDI \"" + name + "\"";
    close();
    return false;
  }
  open_ = true;
  return true;
}

void MidiInput::close() {
  if (impl_->port) MIDIPortDispose(impl_->port);
  if (impl_->client) MIDIClientDispose(impl_->client);
  impl_->port = 0;
  impl_->client = 0;
  open_ = false;
}

#endif

}  // namespace dspaes::engine
