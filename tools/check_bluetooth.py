"""Exercise headphone selection and A2DP lifecycle with a simulated ESP32 stack.

Run with python3 tools/check_bluetooth.py. This is a host test, not a firmware
build or a substitute for pairing real headphones.
"""
from pathlib import Path
from tempfile import TemporaryDirectory
import subprocess

ROOT = Path(__file__).resolve().parents[1]
SRC = ROOT / "ESP32_Tamachibi_v47_ESP32U"

STUBS = {
    "Arduino.h": r"""
#pragma once
#include <cstdint>
uint32_t millis();
struct FakeSerial {
  void println(const char *) {}
  void printf(const char *, ...) {}
};
extern FakeSerial Serial;
""",
    "freertos/FreeRTOS.h": r"""
#pragma once
using portMUX_TYPE = int;
#define portMUX_INITIALIZER_UNLOCKED 0
#define portENTER_CRITICAL(p) ((void)(p))
#define portEXIT_CRITICAL(p) ((void)(p))
""",
    "AudioOutput.h": r"""
#pragma once
#include <cstdint>
class AudioOutput {
public:
  virtual ~AudioOutput() = default;
  virtual bool begin() { return false; }
  virtual bool SetRate(int) { return true; }
  virtual bool SetChannels(int) { return true; }
  virtual bool SetGain(float gain) {
    gainF2P6 = static_cast<uint8_t>(gain * 64); return true;
  }
  virtual bool ConsumeSample(int16_t[2]) { return false; }
  virtual bool stop() { return true; }
protected:
  uint16_t hertz = 0;
  uint8_t channels = 2, gainF2P6 = 64;
  void MakeSampleStereo16(int16_t s[2]) { if (channels == 1) s[1] = s[0]; }
  int16_t Amplify(int16_t s) {
    int32_t v = (static_cast<int32_t>(s) * gainF2P6) >> 6;
    return static_cast<int16_t>(v < -32767 ? -32767 : v > 32767 ? 32767 : v);
  }
};
""",
    "BluetoothA2DPSource.h": r"""
#pragma once
#include <cstdint>
#include <cstring>
using esp_bd_addr_t = uint8_t[6];
constexpr int ESP_BD_ADDR_LEN = 6;
enum esp_a2d_connection_state_t {
  ESP_A2D_CONNECTION_STATE_DISCONNECTED, ESP_A2D_CONNECTION_STATE_CONNECTING,
  ESP_A2D_CONNECTION_STATE_CONNECTED, ESP_A2D_CONNECTION_STATE_DISCONNECTING
};
enum esp_bt_gap_discovery_state_t {
  ESP_BT_GAP_DISCOVERY_STOPPED, ESP_BT_GAP_DISCOVERY_STARTED
};
constexpr int ESP_BT_COD_SRVC_RENDERING = 1, ESP_BT_COD_SRVC_AUDIO = 2,
              ESP_BT_COD_SRVC_TELEPHONY = 4, ESP_BT_PIN_TYPE_VARIABLE = 0;
struct FakeBt {
  bool (*found)(const char *, esp_bd_addr_t, int) = nullptr;
  void (*discovery)(esp_bt_gap_discovery_state_t) = nullptr;
  void (*connection)(esp_a2d_connection_state_t, void *) = nullptr;
  void *context = nullptr;
  int32_t (*audio)(uint8_t *, int32_t) = nullptr;
  esp_a2d_connection_state_t state = ESP_A2D_CONNECTION_STATE_DISCONNECTED;
  esp_bd_addr_t selected = {};
  char pin[5] = {};
  int starts = 0, scans = 0, cancels = 0, connects = 0, disconnects = 0;
  int volumes = 0;
  bool acceptConnect = true;
};
extern FakeBt bt;
class BluetoothA2DPSource {
public:
  void set_local_name(const char *) {}
  void set_valid_cod_service(int) {}
  void set_ssp_enabled(bool) {}
  void set_pin_code(const char *pin, int) {
    std::strncpy(bt.pin, pin, sizeof(bt.pin) - 1);
  }
  void set_auto_reconnect(bool) {}
  void set_auto_reconnect(esp_bd_addr_t address, int) {
    std::memcpy(last, address, ESP_BD_ADDR_LEN);
  }
  void set_ssid_callback(bool (*f)(const char *, esp_bd_addr_t, int)) { bt.found = f; }
  void set_discovery_mode_callback(void (*f)(esp_bt_gap_discovery_state_t)) {
    bt.discovery = f;
  }
  void set_on_connection_state_changed(void (*f)(esp_a2d_connection_state_t, void *),
                                       void *ctx) { bt.connection = f; bt.context = ctx; }
  void set_data_callback(int32_t (*f)(uint8_t *, int32_t)) { bt.audio = f; }
  void start() { ++bt.starts; }
  void cancel_discovery() { ++bt.cancels; }
  bool reconnect() {
    if (std::memcmp(peer_bd_addr, last, ESP_BD_ADDR_LEN)) return false;
    std::memcpy(bt.selected, last, ESP_BD_ADDR_LEN);
    ++bt.connects;
    return bt.acceptConnect;
  }
  void disconnect() { ++bt.disconnects; }
  bool is_connected() { return bt.state == ESP_A2D_CONNECTION_STATE_CONNECTED; }
  void set_volume(uint8_t) { ++bt.volumes; }
protected:
  esp_bd_addr_t peer_bd_addr = {};
private:
  esp_bd_addr_t last = {};
};
""",
    "Preferences.h": r"""
#pragma once
#include <cstddef>
#include <cstdint>
#include <cstring>
struct FakePrefs {
  bool valid = false;
  uint8_t address[6] = {};
  char name[33] = {};
  int writes = 0;
};
extern FakePrefs prefs;
class Preferences {
public:
  bool begin(const char *, bool readOnly) { return !readOnly || prefs.valid; }
  void end() {}
  size_t getBytesLength(const char *) { return prefs.valid ? 6 : 0; }
  size_t getBytes(const char *, void *out, size_t n) {
    if (!prefs.valid || n < 6) return 0;
    std::memcpy(out, prefs.address, 6); return 6;
  }
  size_t getString(const char *, char *out, size_t n) {
    if (!n) return 0;
    std::strncpy(out, prefs.name, n - 1); out[n - 1] = 0;
    return std::strlen(out);
  }
  size_t putBytes(const char *, const void *in, size_t n) {
    if (n != 6) return 0;
    std::memcpy(prefs.address, in, 6); prefs.valid = true; ++prefs.writes; return 6;
  }
  size_t putString(const char *, const char *in) {
    std::strncpy(prefs.name, in, sizeof(prefs.name) - 1);
    return std::strlen(prefs.name);
  }
};
""",
    "esp_gap_bt_api.h": r"""
#pragma once
constexpr int ESP_BT_INQ_MODE_GENERAL_INQUIRY = 0;
int esp_bt_gap_start_discovery(int, int, int);
""",
}

TEST = r"""
#include "BluetoothAudioOutput.h"
#include <Preferences.h>
#include <cassert>
#include <cstring>
#include <iostream>
FakeBt bt;
FakePrefs prefs;
#include <Arduino.h>
FakeSerial Serial;
static uint32_t clockMs = 0;
uint32_t millis() { return clockMs; }
int esp_bt_gap_start_discovery(int, int, int) { ++bt.scans; return 0; }
static void advance(BluetoothAudioOutput &out, uint32_t ms) {
  clockMs += ms; out.service();
}
static void scan(bool started) {
  assert(bt.discovery);
  bt.discovery(started ? ESP_BT_GAP_DISCOVERY_STARTED : ESP_BT_GAP_DISCOVERY_STOPPED);
}
static void link(esp_a2d_connection_state_t state) {
  assert(bt.connection);
  bt.state = state;
  bt.connection(state, bt.context);
}
static void found(const char *name, uint8_t id) {
  esp_bd_addr_t address = {id, 2, 3, 4, 5, 6};
  assert(bt.found && !bt.found(name, address, -45));
}
static bool status(BluetoothAudioOutput &out, const char *expected) {
  return std::strcmp(out.connectionStatus(), expected) == 0;
}
int main() {
  {
    BluetoothAudioOutput out;
    assert(status(out, "OFF"));
    assert(out.startPairing() && bt.starts == 1 && status(out, "STARTING"));
    // A delayed stack startup must not be reported as connected.
    advance(out, 5000);
    assert(!out.isConnected() && status(out, "STARTING") && bt.scans == 0);
    scan(true); advance(out, 1);
    assert(status(out, "SEARCHING"));
    found("First headphones", 1);
    found("My headphones", 2);
    found("My headphones", 2);
    assert(out.deviceCount() == 2 && bt.connects == 0);
    char name[33] = {};
    assert(out.copyDeviceName(1, name, sizeof(name)));
    assert(std::strcmp(name, "My headphones") == 0);
    assert(!out.selectDevice(2));
    assert(out.selectDevice(1) && bt.cancels == 1);
    assert(out.copyActiveDeviceName(name, sizeof(name)));
    assert(std::strcmp(name, "My headphones") == 0);
    advance(out, 1000);
    assert(bt.connects == 0 && status(out, "CONNECTING"));
    scan(false); advance(out, 350);
    assert(bt.connects == 1 && bt.selected[0] == 2);
    assert(std::strcmp(bt.pin, "0000") == 0);
    link(ESP_A2D_CONNECTION_STATE_CONNECTING); advance(out, 1);
    assert(!out.isConnected() && status(out, "CONNECTING"));
    link(ESP_A2D_CONNECTION_STATE_CONNECTED); advance(out, 1);
    assert(out.isConnected() && status(out, "CONNECTED") && bt.volumes == 2);
    assert(prefs.valid && prefs.address[0] == 2 && prefs.writes == 1);
    assert(std::strcmp(prefs.name, "My headphones") == 0);
    assert(out.begin());
    int16_t sample[2] = {1000, -1000};
    assert(out.ConsumeSample(sample));
    uint8_t pcm[4] = {};
    assert(bt.audio && bt.audio(pcm, 4) == 4);
    assert(pcm[0] || pcm[1] || pcm[2] || pcm[3]);
    int16_t fullScale[2] = {32767, -32768};
    int16_t opposite[2] = {-32768, 32767};
    assert(out.ConsumeSample(fullScale) && out.ConsumeSample(opposite));
    // A dropped link retries the same explicitly selected address.
    link(ESP_A2D_CONNECTION_STATE_DISCONNECTED); advance(out, 1);
    assert(!out.isConnected() && status(out, "CONNECTING"));
    advance(out, 1200);
    assert(bt.connects == 2 && bt.selected[0] == 2);
    assert(std::strcmp(bt.pin, "0000") == 0);
    link(ESP_A2D_CONNECTION_STATE_DISCONNECTED); advance(out, 1);
    advance(out, 1200);
    assert(bt.connects == 3);
    assert(std::strcmp(bt.pin, "1234") == 0);
    link(ESP_A2D_CONNECTION_STATE_DISCONNECTED); advance(out, 1);
    assert(status(out, "FAILED"));
    assert(out.startPairing());
    advance(out, 1500);
    assert(bt.scans > 0);
    scan(true); advance(out, 1);
    assert(status(out, "SEARCHING") && out.deviceCount() == 0);
    found("My headphones", 2);
    assert(out.selectDevice(0));
    scan(false); advance(out, 350);
    link(ESP_A2D_CONNECTION_STATE_CONNECTED); advance(out, 1);
    assert(out.isConnected());
    // Switching devices must disconnect the current link first.
    // A second result was not in this scan, so rescan and add both.
    assert(out.startPairing() && status(out, "DISCONNECTING"));
    assert(bt.disconnects > 0);
    link(ESP_A2D_CONNECTION_STATE_DISCONNECTED); advance(out, 500);
    scan(true); advance(out, 1);
    found("First headphones", 1); found("My headphones", 2);
    assert(out.selectDevice(0));
    scan(false); advance(out, 350);
    assert(bt.selected[0] == 1);
    link(ESP_A2D_CONNECTION_STATE_CONNECTING); advance(out, 20000);
    assert(status(out, "FAILED") && !out.isConnected());
    int cancels = bt.disconnects;
    // A late connection after a timeout is rejected.
    link(ESP_A2D_CONNECTION_STATE_CONNECTED);
    assert(!out.isConnected() && bt.disconnects == cancels + 1);
    link(ESP_A2D_CONNECTION_STATE_DISCONNECTED);
    out.disconnect();
    assert(status(out, "OFF"));
    // A discovery event arriving after exit is cancelled.
    cancels = bt.cancels;
    scan(true);
    assert(bt.cancels == cancels + 1);
  }
  // Simulate a reboot. The last successful headset is tried directly.
  bt = FakeBt{};
  {
    BluetoothAudioOutput out;
    assert(out.begin());
    scan(true); advance(out, 1);
    assert(status(out, "CONNECTING"));
    scan(false); advance(out, 350);
    assert(bt.connects == 1 && bt.selected[0] == 2);
    link(ESP_A2D_CONNECTION_STATE_CONNECTED); advance(out, 1);
    assert(out.isConnected() && prefs.writes == 1);
  }
  // A scan that never reports its stopped event must not hang forever.
  bt = FakeBt{};
  {
    BluetoothAudioOutput out;
    assert(out.startPairing());
    scan(true); advance(out, 1);
    found("My headphones", 2);
    assert(out.selectDevice(0));
    advance(out, 10001);
    assert(status(out, "FAILED") && bt.connects == 0);
  }
  // A missing saved headset falls back to discovery.
  bt = FakeBt{};
  {
    BluetoothAudioOutput out;
    assert(out.begin());
    scan(true); advance(out, 1);
    scan(false); advance(out, 350);
    link(ESP_A2D_CONNECTION_STATE_DISCONNECTED); advance(out, 1);
    advance(out, 1200);
    link(ESP_A2D_CONNECTION_STATE_DISCONNECTED); advance(out, 1);
    assert(status(out, "DISCONNECTING"));
    advance(out, 500);
    scan(true); advance(out, 1);
    assert(status(out, "SEARCHING"));
  }
  std::cout << "Bluetooth checks passed: selection, status, retry, "
               "rescan, timeout, late events and PCM output\n";
}
"""

with TemporaryDirectory() as tmp:
    base = Path(tmp)
    for name, content in STUBS.items():
        path = base / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(content)
    test = base / "test.cpp"
    test.write_text(TEST)
    exe = base / "test"
    subprocess.run([
        "g++", "-std=c++17", "-Wall", "-Wextra", "-Werror",
        "-I" + str(base), "-I" + str(SRC),
        str(SRC / "BluetoothAudioOutput.cpp"), str(test), "-o", str(exe)
    ], check=True)
    subprocess.run([str(exe)], check=True)
