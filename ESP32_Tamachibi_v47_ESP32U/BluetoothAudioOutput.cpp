#include "BluetoothAudioOutput.h"

#include <Arduino.h>
#include <Preferences.h>
#include <esp_gap_bt_api.h>
#include <cstring>

namespace {
// The magnitude can exceed INT32_MAX when interpolating between opposite
// full-scale samples. Its unsigned product still fits in 32 bits.
int16_t interpolateSample(int16_t previous, int16_t current, uint32_t phase) {
  const int32_t delta = static_cast<int32_t>(current) - previous;
  const uint32_t magnitude = static_cast<uint32_t>(delta < 0 ? -delta : delta);
  const int32_t step = static_cast<int32_t>((magnitude * phase) / 44100UL);
  return static_cast<int16_t>(previous + (delta < 0 ? -step : step));
}
}  // namespace

BluetoothAudioOutput *BluetoothAudioOutput::active_ = nullptr;

bool BluetoothAudioOutput::HeadphoneSource::connectHeadphones(
    esp_bd_addr_t address) {
  memcpy(peer_bd_addr, address, ESP_BD_ADDR_LEN);
  set_auto_reconnect(address, 0);
  return reconnect();
}

BluetoothAudioOutput::BluetoothAudioOutput() {
  hertz = static_cast<uint16_t>(kBluetoothSampleRate);
  channels = 2;
  gainF2P6 = 1U << 6;
}

BluetoothAudioOutput::~BluetoothAudioOutput() {
  disconnect();
  if (active_ == this) active_ = nullptr;
}

BluetoothAudioOutput::Events BluetoothAudioOutput::events() const {
  portENTER_CRITICAL(&mux_);
  Events result = {scanActive_, scanSeen_, wantPeer_, scanEventMs_,
                   connectionEvents_, connectionState_};
  portEXIT_CRITICAL(&mux_);
  return result;
}

void BluetoothAudioOutput::setRequests(bool acceptDevices, bool wantPeer) {
  portENTER_CRITICAL(&mux_);
  acceptDevices_ = acceptDevices;
  wantPeer_ = wantPeer;
  portEXIT_CRITICAL(&mux_);
}

bool BluetoothAudioOutput::begin() {
  if (active_ && active_ != this) return false;
  if (!bluetoothStarted_ || pairingState_ == PairingState::Off ||
      pairingState_ == PairingState::Failed) {
    if (!startPairing()) return false;
    reconnectSaved_ = hasSaved_;
  }
  clearPcm(true);
  havePrevious_ = false;
  resamplePhase_ = static_cast<uint32_t>(inputRate_);
  return true;
}

// Scan without the library's cached-address reconnect. A previously paired
// device may be unavailable, and discovery alone does not establish A2DP.
bool BluetoothAudioOutput::startPairing() {
  if (active_ && active_ != this) return false;
  active_ = this;
  const uint32_t now = millis();
  if (!bluetoothStarted_) {
    beginScan(now);
    source_.set_local_name("Tamachibi Audio");
    source_.set_valid_cod_service(ESP_BT_COD_SRVC_RENDERING |
                                  ESP_BT_COD_SRVC_AUDIO |
                                  ESP_BT_COD_SRVC_TELEPHONY);
    source_.set_ssp_enabled(true);
    // Legacy headsets commonly use 0000; try 1234 on the second attempt.
    source_.set_pin_code("0000", ESP_BT_PIN_TYPE_VARIABLE);
    source_.set_auto_reconnect(false);
    source_.set_ssid_callback(selectAudioSink);
    source_.set_discovery_mode_callback(discoveryChanged);
    source_.set_on_connection_state_changed(connectionChanged, this);
    source_.set_data_callback(provideAudio);
    bluetoothStarted_ = true;
    source_.start();
    loadSavedDevice();
    return true;
  }

  const Events current = events();
  if (pairingState_ == PairingState::Disconnecting) {
    afterDisconnect_ = AfterDisconnect::Scan;
    return true;
  }
  if (pairingState_ == PairingState::Connected ||
      pairingState_ == PairingState::Connecting ||
      pairingState_ == PairingState::RetryWait ||
      current.connection != ESP_A2D_CONNECTION_STATE_DISCONNECTED) {
    setRequests(false, false);
    afterDisconnect_ = AfterDisconnect::Scan;
    pairingState_ = PairingState::Disconnecting;
    stateSince_ = now;
    source_.disconnect();
    return true;
  }
  if (pairingState_ == PairingState::StoppingScan)
    source_.cancel_discovery();
  beginScan(now);
  return true;
}

void BluetoothAudioOutput::beginScan(uint32_t now) {
  portENTER_CRITICAL(&mux_);
  deviceCount_ = 0;
  acceptDevices_ = true;
  wantPeer_ = false;
  portEXIT_CRITICAL(&mux_);
  afterDisconnect_ = AfterDisconnect::None;
  attempts_ = 0;
  reconnectSaved_ = usingSaved_ = false;
  pairingState_ = PairingState::Starting;
  stateSince_ = now;
  lastScanRequest_ = now - 1500UL;
  lastScanProgress_ = now;
}

uint8_t BluetoothAudioOutput::deviceCount() const {
  portENTER_CRITICAL(&mux_);
  const uint8_t count = deviceCount_;
  portEXIT_CRITICAL(&mux_);
  return count;
}

bool BluetoothAudioOutput::copyDeviceName(uint8_t index, char *destination,
                                           size_t capacity) const {
  if (!destination || capacity == 0) return false;
  portENTER_CRITICAL(&mux_);
  const bool found = index < deviceCount_;
  if (found) {
    strncpy(destination, devices_[index].name, capacity - 1);
    destination[capacity - 1] = '\0';
  } else {
    destination[0] = '\0';
  }
  portEXIT_CRITICAL(&mux_);
  return found;
}

bool BluetoothAudioOutput::copyActiveDeviceName(char *destination,
                                                size_t capacity) const {
  if (!destination || capacity == 0) return false;
  destination[0] = '\0';
  if (pairingState_ != PairingState::StoppingScan &&
      pairingState_ != PairingState::Connecting &&
      pairingState_ != PairingState::RetryWait &&
      pairingState_ != PairingState::Connected &&
      !(pairingState_ == PairingState::Disconnecting &&
        afterDisconnect_ == AfterDisconnect::Connect))
    return false;
  strncpy(destination, target_.name, capacity - 1);
  destination[capacity - 1] = '\0';
  return destination[0] != '\0';
}

bool BluetoothAudioOutput::selectDevice(uint8_t index) {
  Device selected;
  portENTER_CRITICAL(&mux_);
  const bool found = index < deviceCount_;
  if (found) selected = devices_[index];
  portEXIT_CRITICAL(&mux_);
  if (!found) return false;
  return queueDevice(selected, false);
}

bool BluetoothAudioOutput::queueDevice(const Device &selected, bool saved) {
  const Events current = events();
  if (pairingState_ == PairingState::Connected &&
      memcmp(target_.address, selected.address, ESP_BD_ADDR_LEN) == 0)
    return false;

  const bool linkInProgress =
      pairingState_ == PairingState::Connected ||
      pairingState_ == PairingState::Connecting ||
      pairingState_ == PairingState::RetryWait ||
      pairingState_ == PairingState::Disconnecting ||
      current.connection != ESP_A2D_CONNECTION_STATE_DISCONNECTED;
  setRequests(false, false);
  target_ = selected;
  reconnectSaved_ = false;
  usingSaved_ = saved;
  attempts_ = 0;
  if (current.scanning || pairingState_ == PairingState::Starting ||
      pairingState_ == PairingState::Searching)
    source_.cancel_discovery();
  stateSince_ = millis();
  lastScanCancel_ = stateSince_;
  if (linkInProgress) {
    afterDisconnect_ = AfterDisconnect::Connect;
    pairingState_ = PairingState::Disconnecting;
    source_.disconnect();
  } else {
    pairingState_ = PairingState::StoppingScan;
  }
  return true;
}

void BluetoothAudioOutput::loadSavedDevice() {
  Preferences prefs;
  if (!prefs.begin("tama-bt", true)) return;
  if (prefs.getBytesLength("addr") == ESP_BD_ADDR_LEN &&
      prefs.getBytes("addr", saved_.address, ESP_BD_ADDR_LEN) == ESP_BD_ADDR_LEN) {
    const esp_bd_addr_t empty = {};
    hasSaved_ = memcmp(saved_.address, empty, ESP_BD_ADDR_LEN) != 0;
    if (hasSaved_) {
      prefs.getString("name", saved_.name, sizeof(saved_.name));
      if (!saved_.name[0]) strcpy(saved_.name, "Last headphones");
    }
  }
  prefs.end();
}

void BluetoothAudioOutput::saveSelectedDevice() {
  if (hasSaved_ &&
      memcmp(saved_.address, target_.address, ESP_BD_ADDR_LEN) == 0) return;
  saved_ = target_;
  hasSaved_ = true;
  Preferences prefs;
  if (!prefs.begin("tama-bt", false)) return;
  prefs.putBytes("addr", saved_.address, ESP_BD_ADDR_LEN);
  prefs.putString("name", saved_.name);
  prefs.end();
}

void BluetoothAudioOutput::issueConnection(uint32_t now) {
  const Events current = events();
  attemptEvents_ = current.connectionCount;
  setRequests(false, true);
  // The library's reconnect API uses this address and updates its own A2DP
  // state machine. Zero automatic retries leaves retry timing to the player.
  pairingState_ = PairingState::Connecting;
  stateSince_ = now;
  ++attempts_;
  source_.set_pin_code(attempts_ == 1 ? "0000" : "1234",
                       ESP_BT_PIN_TYPE_VARIABLE);
  Serial.printf("[bt] Connecting to %s (attempt %u)\n", target_.name,
                static_cast<unsigned>(attempts_));
  if (!source_.connectHeadphones(target_.address)) failConnection(false);
}

void BluetoothAudioOutput::failConnection(bool cancel) {
  Serial.println("[bt] Connection failed");
  setRequests(false, false);
  if (cancel) source_.disconnect();
  if (usingSaved_) {
    usingSaved_ = false;
    afterDisconnect_ = AfterDisconnect::Scan;
    pairingState_ = PairingState::Disconnecting;
    stateSince_ = millis();
  } else {
    pairingState_ = PairingState::Failed;
  }
}

void BluetoothAudioOutput::disconnect() {
  const Events current = events();
  const bool cancelScan = current.scanning ||
      pairingState_ == PairingState::Starting ||
      pairingState_ == PairingState::Searching ||
      pairingState_ == PairingState::StoppingScan;
  const bool cancelLink = pairingState_ == PairingState::Connecting ||
      pairingState_ == PairingState::Connected ||
      pairingState_ == PairingState::RetryWait ||
      pairingState_ == PairingState::Disconnecting ||
      current.connection != ESP_A2D_CONNECTION_STATE_DISCONNECTED;
  setRequests(false, false);
  pairingState_ = PairingState::Off;
  afterDisconnect_ = AfterDisconnect::None;
  reconnectSaved_ = usingSaved_ = false;
  if (bluetoothStarted_) {
    if (cancelScan) source_.cancel_discovery();
    if (cancelLink) source_.disconnect();
  }
  stop();
}

bool BluetoothAudioOutput::isConnected() const {
  portENTER_CRITICAL(&mux_);
  const bool result = connected_ && wantPeer_;
  portEXIT_CRITICAL(&mux_);
  return result;
}

const char *BluetoothAudioOutput::connectionStatus() const {
  if (isConnected()) return "CONNECTED";
  switch (pairingState_) {
    case PairingState::Starting: return "STARTING";
    case PairingState::Searching: return "SEARCHING";
    case PairingState::StoppingScan:
    case PairingState::Connecting:
    case PairingState::RetryWait: return "CONNECTING";
    case PairingState::Connected: return "RECONNECTING";
    case PairingState::Disconnecting: return "DISCONNECTING";
    case PairingState::Failed: return "FAILED";
    default: return "OFF";
  }
}

void BluetoothAudioOutput::service() {
  if (!bluetoothStarted_) return;
  const uint32_t now = millis();
  const Events current = events();

  switch (pairingState_) {
    case PairingState::Starting:
    case PairingState::Searching:
      if (current.scanning) {
        if (pairingState_ == PairingState::Starting)
          Serial.println("[bt] Discovery started");
        pairingState_ = PairingState::Searching;
        lastScanProgress_ = now;
        if (reconnectSaved_) {
          reconnectSaved_ = false;
          queueDevice(saved_, true);
        }
      } else {
        // The library starts its first scan asynchronously after stack setup.
        // Later scans are restarted here if the library stopped discovery.
        const bool readyToRequest = current.scanSeen ||
            now - stateSince_ >= 15000UL;
        if (readyToRequest && now - current.scanTime >= 800UL &&
            now - lastScanRequest_ >= 1500UL) {
          lastScanRequest_ = now;
          esp_bt_gap_start_discovery(ESP_BT_INQ_MODE_GENERAL_INQUIRY, 10, 0);
        }
        if (now - lastScanProgress_ >= 45000UL) {
          Serial.println("[bt] Discovery failed to start or resume");
          setRequests(false, false);
          source_.cancel_discovery();
          pairingState_ = PairingState::Failed;
        }
      }
      break;
    case PairingState::StoppingScan:
      if (current.scanning) {
        if (now - stateSince_ >= 10000UL) {
          failConnection(false);
        } else if (now - lastScanCancel_ >= 1000UL) {
          source_.cancel_discovery();
          lastScanCancel_ = now;
        }
      } else if (now - stateSince_ >= 350UL) {
        issueConnection(now);
      }
      break;
    case PairingState::Connecting:
      if (current.connection == ESP_A2D_CONNECTION_STATE_CONNECTED) {
        Serial.printf("[bt] Connected to %s\n", target_.name);
        pairingState_ = PairingState::Connected;
        attempts_ = 0;
        usingSaved_ = false;
        saveSelectedDevice();
      } else if (current.connectionCount != attemptEvents_ &&
                 current.connection == ESP_A2D_CONNECTION_STATE_DISCONNECTED) {
        if (attempts_ < 2) {
          pairingState_ = PairingState::RetryWait;
          stateSince_ = now;
        } else {
          failConnection(false);
        }
      } else if (now - stateSince_ >= 20000UL) {
        failConnection(true);
      }
      break;
    case PairingState::RetryWait:
      if (current.connection == ESP_A2D_CONNECTION_STATE_CONNECTED) {
        Serial.printf("[bt] Connected to %s\n", target_.name);
        pairingState_ = PairingState::Connected;
        attempts_ = 0;
        usingSaved_ = false;
        saveSelectedDevice();
      } else if (current.connection == ESP_A2D_CONNECTION_STATE_DISCONNECTED &&
                 now - stateSince_ >= 1200UL) {
        issueConnection(now);
      } else if (now - stateSince_ >= 20000UL) {
        failConnection(true);
      }
      break;
    case PairingState::Connected:
      if (current.connection != ESP_A2D_CONNECTION_STATE_CONNECTED) {
        Serial.println("[bt] Link lost, retrying");
        pairingState_ = PairingState::RetryWait;
        stateSince_ = now;
        attempts_ = 0;
      }
      break;
    case PairingState::Disconnecting:
      if (current.connection == ESP_A2D_CONNECTION_STATE_DISCONNECTED &&
          now - stateSince_ >= 500UL) {
        const AfterDisconnect next = afterDisconnect_;
        afterDisconnect_ = AfterDisconnect::None;
        if (next == AfterDisconnect::Scan) {
          beginScan(now);
        } else if (next == AfterDisconnect::Connect) {
          pairingState_ = PairingState::StoppingScan;
          stateSince_ = lastScanCancel_ = now;
        } else {
          pairingState_ = PairingState::Off;
        }
      } else if (now - stateSince_ >= 10000UL) {
        failConnection(true);
      }
      break;
    default:
      break;
  }

  portENTER_CRITICAL(&mux_);
  const bool syncVolume = volumeSyncPending_ && connected_ && wantPeer_;
  if (syncVolume) volumeSyncPending_ = false;
  portEXIT_CRITICAL(&mux_);
  if (syncVolume && source_.is_connected()) {
    const uint8_t currentVolume = bluetoothVolume_;
    source_.set_volume(currentVolume == 127 ? 126 : currentVolume + 1);
    source_.set_volume(currentVolume);
  }
}

bool BluetoothAudioOutput::SetRate(int hz) {
  // MP3 supports rates up to 48 kHz. Resample those to A2DP's 44.1 kHz PCM.
  if (hz < 8000 || hz > 48000) return false;
  if (inputRate_ != hz) {
    inputRate_ = hz;
    havePrevious_ = false;
    resamplePhase_ = static_cast<uint32_t>(inputRate_);
  }
  hertz = static_cast<uint16_t>(hz);
  return true;
}

bool BluetoothAudioOutput::SetChannels(int channelCount) {
  if (channelCount < 1 || channelCount > 2) return false;
  channels = static_cast<uint8_t>(channelCount);
  return true;
}

bool BluetoothAudioOutput::SetGain(float gain) {
  const float clippedGain = gain < 0.0f ? 0.0f : gain > 0.9f ? 0.9f : gain;
  bluetoothVolume_ = static_cast<uint8_t>(
      clippedGain * (127.0f / 0.9f) + 0.5f);
  if (isConnected()) source_.set_volume(bluetoothVolume_);
  return AudioOutput::SetGain(gain);
}

bool BluetoothAudioOutput::ConsumeSample(int16_t sample[2]) {
  if (!sample) return false;
  MakeSampleStereo16(sample);

  int16_t generated[8][2];
  uint8_t generatedFrames = 0;
  uint32_t nextPhase = resamplePhase_;

  if (!havePrevious_) {
    generated[0][0] = Amplify(sample[0]);
    generated[0][1] = Amplify(sample[1]);
    generatedFrames = 1;
    nextPhase = static_cast<uint32_t>(inputRate_);
  } else {
    while (nextPhase <= kBluetoothSampleRate && generatedFrames < 8) {
      generated[generatedFrames][0] = Amplify(
          interpolateSample(previousLeft_, sample[0], nextPhase));
      generated[generatedFrames][1] = Amplify(
          interpolateSample(previousRight_, sample[1], nextPhase));
      ++generatedFrames;
      nextPhase += static_cast<uint32_t>(inputRate_);
    }
    nextPhase -= kBluetoothSampleRate;
  }

  bool accepted = false;
  portENTER_CRITICAL(&mux_);
  const uint32_t buffered = writeFrame_ - readFrame_;
  const uint32_t freeFrames = buffered <= kRingFrames
                                  ? kRingFrames - buffered
                                  : 0;
  if (feedEnabled_ && freeFrames >= generatedFrames) {
    for (uint8_t i = 0; i < generatedFrames; ++i) {
      const uint32_t slot = writeFrame_ & kRingMask;
      pcmRing_[slot * 2] = generated[i][0];
      pcmRing_[slot * 2 + 1] = generated[i][1];
      ++writeFrame_;
    }
    accepted = true;
  }
  portEXIT_CRITICAL(&mux_);

  // Returning false applies backpressure without losing the MP3 decoder's
  // pending sample. It also leaves the player controls responsive while the
  // headphones are still connecting.
  if (!accepted) return false;

  previousLeft_ = sample[0];
  previousRight_ = sample[1];
  havePrevious_ = true;
  resamplePhase_ = nextPhase;
  return true;
}

bool BluetoothAudioOutput::stop() {
  clearPcm(false);
  havePrevious_ = false;
  resamplePhase_ = static_cast<uint32_t>(inputRate_);
  return true;
}

int32_t BluetoothAudioOutput::provideAudio(uint8_t *data, int32_t byteCount) {
  if (!data || byteCount <= 0) return 0;
  if (active_) return active_->fillAudio(data, byteCount);
  memset(data, 0, static_cast<size_t>(byteCount));
  return byteCount;
}

bool BluetoothAudioOutput::selectAudioSink(const char *name,
                                           esp_bd_addr_t address, int rssi) {
  (void)rssi;
  BluetoothAudioOutput *output = active_;
  if (!output || !name || !name[0]) return false;
  portENTER_CRITICAL(&output->mux_);
  if (output->acceptDevices_) {
    uint8_t index = 0;
    while (index < output->deviceCount_ &&
           memcmp(output->devices_[index].address, address, ESP_BD_ADDR_LEN) != 0)
      ++index;
    if (index < kMaxDevices) {
      if (index == output->deviceCount_) ++output->deviceCount_;
      Device &device = output->devices_[index];
      memcpy(device.address, address, ESP_BD_ADDR_LEN);
      strncpy(device.name, name, sizeof(device.name) - 1);
      device.name[sizeof(device.name) - 1] = '\0';
    }
  }
  portEXIT_CRITICAL(&output->mux_);
  // Let discovery continue until the player chooses a specific address.
  return false;
}

void BluetoothAudioOutput::connectionChanged(esp_a2d_connection_state_t state,
                                             void *context) {
  auto *output = static_cast<BluetoothAudioOutput *>(context);
  if (!output) return;
  portENTER_CRITICAL(&output->mux_);
  output->connectionState_ = state;
  output->connected_ = state == ESP_A2D_CONNECTION_STATE_CONNECTED;
  ++output->connectionEvents_;
  output->volumeSyncPending_ = output->connected_ && output->wantPeer_;
  const bool reject = output->connected_ && !output->wantPeer_;
  portEXIT_CRITICAL(&output->mux_);
  // A connection can finish after the user has cancelled the attempt.
  if (reject) output->source_.disconnect();
}

void BluetoothAudioOutput::discoveryChanged(
    esp_bt_gap_discovery_state_t state) {
  BluetoothAudioOutput *output = active_;
  if (!output) return;
  portENTER_CRITICAL(&output->mux_);
  output->scanActive_ = state == ESP_BT_GAP_DISCOVERY_STARTED;
  if (output->scanActive_) output->scanSeen_ = true;
  output->scanEventMs_ = millis();
  const bool cancel = output->scanActive_ && !output->acceptDevices_;
  portEXIT_CRITICAL(&output->mux_);
  // Startup can complete after the user has already left the player.
  if (cancel) output->source_.cancel_discovery();
}

int32_t BluetoothAudioOutput::fillAudio(uint8_t *data, int32_t byteCount) {
  memset(data, 0, static_cast<size_t>(byteCount));
  const int32_t alignedBytes = byteCount - (byteCount % 4);

  portENTER_CRITICAL(&mux_);
  for (int32_t offset = 0; offset < alignedBytes; offset += 4) {
    int16_t left = 0;
    int16_t right = 0;
    if (feedEnabled_ && connected_ && wantPeer_ && readFrame_ != writeFrame_) {
      const uint32_t slot = readFrame_ & kRingMask;
      left = pcmRing_[slot * 2];
      right = pcmRing_[slot * 2 + 1];
      ++readFrame_;
    }

    const uint16_t leftBits = static_cast<uint16_t>(left);
    const uint16_t rightBits = static_cast<uint16_t>(right);
    data[offset] = static_cast<uint8_t>(leftBits & 0xffU);
    data[offset + 1] = static_cast<uint8_t>(leftBits >> 8);
    data[offset + 2] = static_cast<uint8_t>(rightBits & 0xffU);
    data[offset + 3] = static_cast<uint8_t>(rightBits >> 8);
  }
  portEXIT_CRITICAL(&mux_);
  return byteCount;
}

void BluetoothAudioOutput::clearPcm(bool enableFeed) {
  portENTER_CRITICAL(&mux_);
  readFrame_ = 0;
  writeFrame_ = 0;
  feedEnabled_ = enableFeed;
  portEXIT_CRITICAL(&mux_);
}
