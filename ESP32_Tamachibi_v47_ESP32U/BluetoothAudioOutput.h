#pragma once

#include <AudioOutput.h>
#include <BluetoothA2DPSource.h>
#include <freertos/FreeRTOS.h>
#include <stddef.h>
#include <stdint.h>

// Bridges the MP3 decoder to the ESP32 Bluetooth A2DP source. Discovery and
// connection are driven separately so the user can select a specific headset.
class BluetoothAudioOutput final : public AudioOutput {
public:
  BluetoothAudioOutput();
  ~BluetoothAudioOutput() override;

  bool begin() override;
  bool SetRate(int hz) override;
  bool SetChannels(int channels) override;
  bool SetGain(float gain) override;
  bool ConsumeSample(int16_t sample[2]) override;
  bool stop() override;

  bool startPairing();
  bool selectDevice(uint8_t index);
  void disconnect();
  void service();
  bool isConnected() const;
  const char *connectionStatus() const;
  uint8_t deviceCount() const;
  bool copyDeviceName(uint8_t index, char *destination, size_t capacity) const;
  bool copyActiveDeviceName(char *destination, size_t capacity) const;

private:
  static constexpr uint32_t kBluetoothSampleRate = 44100UL;
  static constexpr uint32_t kRingFrames = 4096UL;
  static constexpr uint32_t kRingMask = kRingFrames - 1;
  static constexpr uint8_t kMaxDevices = 16;

  enum class PairingState : uint8_t {
    Off, Starting, Searching, StoppingScan, Connecting, RetryWait,
    Connected, Disconnecting, Failed
  };
  enum class AfterDisconnect : uint8_t { None, Scan, Connect };

  struct Device {
    char name[33] = {};
    esp_bd_addr_t address = {};
  };
  struct Events {
    bool scanning;
    bool scanSeen;
    bool wantPeer;
    uint32_t scanTime;
    uint32_t connectionCount;
    esp_a2d_connection_state_t connection;
  };

  // The library also uses peer_bd_addr when stopping a media stream.
  class HeadphoneSource final : public BluetoothA2DPSource {
  public:
    bool connectHeadphones(esp_bd_addr_t address);
  };

  static BluetoothAudioOutput *active_;
  HeadphoneSource source_;
  mutable portMUX_TYPE mux_ = portMUX_INITIALIZER_UNLOCKED;
  int16_t pcmRing_[kRingFrames * 2] = {};
  uint32_t readFrame_ = 0, writeFrame_ = 0;
  bool feedEnabled_ = false, connected_ = false;
  bool acceptDevices_ = false, wantPeer_ = false;
  bool scanActive_ = false, scanSeen_ = false;
  uint32_t scanEventMs_ = 0, connectionEvents_ = 0;
  esp_a2d_connection_state_t connectionState_ =
      ESP_A2D_CONNECTION_STATE_DISCONNECTED;
  Device devices_[kMaxDevices];
  uint8_t deviceCount_ = 0;
  bool volumeSyncPending_ = false;

  // These fields are owned by the game loop. Callbacks only update the
  // fields above while holding mux_.
  PairingState pairingState_ = PairingState::Off;
  AfterDisconnect afterDisconnect_ = AfterDisconnect::None;
  Device target_, saved_;
  bool hasSaved_ = false, reconnectSaved_ = false, usingSaved_ = false;
  uint32_t stateSince_ = 0, lastScanRequest_ = 0, attemptEvents_ = 0;
  uint32_t lastScanProgress_ = 0, lastScanCancel_ = 0;
  uint8_t attempts_ = 0;
  uint8_t bluetoothVolume_ = 0;
  bool bluetoothStarted_ = false, havePrevious_ = false;
  int inputRate_ = static_cast<int>(kBluetoothSampleRate);
  uint32_t resamplePhase_ = kBluetoothSampleRate;
  int16_t previousLeft_ = 0, previousRight_ = 0;

  static int32_t provideAudio(uint8_t *data, int32_t byteCount);
  static bool selectAudioSink(const char *name, esp_bd_addr_t address, int rssi);
  static void connectionChanged(esp_a2d_connection_state_t state, void *context);
  static void discoveryChanged(esp_bt_gap_discovery_state_t state);

  Events events() const;
  void setRequests(bool acceptDevices, bool wantPeer);
  void beginScan(uint32_t now);
  bool queueDevice(const Device &device, bool saved);
  void loadSavedDevice();
  void saveSelectedDevice();
  void issueConnection(uint32_t now);
  void failConnection(bool cancel);
  int32_t fillAudio(uint8_t *data, int32_t byteCount);
  void clearPcm(bool enableFeed);
};
