#include "ble_printer.h"

#include <algorithm>

#include "printer_link.h"

namespace {

constexpr const char* kZebraServiceUuid = "38eb4a80-c570-11e3-9507-0002a5d5c51b";
constexpr const char* kZebraWriteUuid = "38eb4a82-c570-11e3-9507-0002a5d5c51b";
constexpr const char* kZebraReadUuid = "38eb4a81-c570-11e3-9507-0002a5d5c51b";
constexpr const char* kDeviceInfoServiceUuid = "180A";

constexpr std::uint8_t kReadInitialValue[3] = {0x02, '0', 0x03};

constexpr std::uint16_t kRequestedConnInterval = 12;  // 12 * 1.25 ms = 15 ms

// Wait before asking for 15 ms / 251-byte packets: some phones drop the
// link (reason 0x23e) if the peripheral starts an update during setup.
constexpr std::uint32_t kLinkTuneDelayMs = 2000;

constexpr std::uint32_t kMinJobBytesForLinkCheck = 1024;  // skip status queries and tiny commands

void printEscaped(const std::uint8_t* data, std::size_t length) {
  for (std::size_t i = 0; i < length; ++i) {
    const std::uint8_t byte = data[i];
    if (byte >= 0x20 && byte <= 0x7e) {
      Serial.write(byte);
    } else {
      Serial.printf("\\x%02x", byte);
    }
  }
}

const char* disconnectReasonText(int reason) {
  if (reason < 0x200 || reason > 0x2ff) {
    return "host error";
  }
  const int hci = reason - 0x200;
  switch (hci) {
    case 0x08:
      return "link lost (supervision timeout: range or radio interference)";
    case 0x13:
      return "client closed the connection";
    case 0x16:
      return "bridge closed the connection";
    case 0x22:
      return "link-layer response timeout";
    case 0x3e:
      return "connection failed to establish";
    default:
      return "other HCI reason";
  }
}

}  // namespace

class BlePrinter::ServerCallbacks : public NimBLEServerCallbacks {
 public:
  explicit ServerCallbacks(BlePrinter* owner) : owner_(owner) {}

  void onConnect(NimBLEServer* server, NimBLEConnInfo& connInfo) override {
    (void)server;
    owner_->handleConnect(connInfo);
  }

  void onDisconnect(NimBLEServer* server, NimBLEConnInfo& connInfo,
                    int reason) override {
    (void)server;
    owner_->handleDisconnect(connInfo, reason);
  }

  void onMTUChange(std::uint16_t mtu, NimBLEConnInfo& connInfo) override {
    (void)connInfo;
    owner_->handleMtuChange(mtu);
  }

  void onConnParamsUpdate(NimBLEConnInfo& connInfo) override {
    owner_->handleConnParamsUpdate(connInfo);
  }

 private:
  BlePrinter* owner_;
};

class BlePrinter::WriteCallbacks : public NimBLECharacteristicCallbacks {
 public:
  explicit WriteCallbacks(BlePrinter* owner) : owner_(owner) {}

  void onWrite(NimBLECharacteristic* characteristic,
               NimBLEConnInfo& connInfo) override {
    (void)connInfo;
    owner_->handleWrite(characteristic);
  }

  void onSubscribe(NimBLECharacteristic* characteristic,
                   NimBLEConnInfo& connInfo, std::uint16_t subValue) override {
    (void)characteristic;
    (void)connInfo;
    owner_->subscribed_ = (subValue & 0x01) != 0;
    if (owner_->logLevel_ >= console::LogLevel::Info) {
      Serial.printf("ble: client %s notifications\n",
                    subValue != 0 ? "enabled" : "disabled");
    }
  }

 private:
  BlePrinter* owner_;
};

bool BlePrinter::begin(const Config& config, PrinterLink* link,
                       console::LogLevel logLevel) {
  link_ = link;
  logLevel_ = logLevel;
  deviceName_ = config.name;

  bool initialized = false;
  for (int attempt = 1; attempt <= 3; ++attempt) {
    if (NimBLEDevice::init(deviceName_)) {
      initialized = true;
      break;
    }
    Serial.printf("error: BLE init attempt %d failed\n", attempt);
    NimBLEDevice::deinit(true);
    delay(500);
  }
  if (!initialized) {
    return false;
  }

  if (!NimBLEDevice::setMTU(517)) {
    Serial.println("warn: could not set preferred MTU 517");
  }
  NimBLEDevice::setSecurityAuth(false, false, false);

  server_ = NimBLEDevice::createServer();
  if (server_ == nullptr) {
    Serial.println("error: cannot create BLE server");
    return false;
  }
  server_->setCallbacks(new ServerCallbacks(this));

  NimBLEService* zebraService = server_->createService(kZebraServiceUuid);
  if (zebraService == nullptr) {
    Serial.println("error: cannot create Zebra service");
    return false;
  }

  writeChar_ = zebraService->createCharacteristic(
      kZebraWriteUuid, NIMBLE_PROPERTY::WRITE | NIMBLE_PROPERTY::WRITE_NR,
      512);
  if (writeChar_ == nullptr) {
    Serial.println("error: cannot create write characteristic");
    return false;
  }
  writeChar_->setCallbacks(new WriteCallbacks(this));

  readChar_ = zebraService->createCharacteristic(
      kZebraReadUuid, NIMBLE_PROPERTY::READ | NIMBLE_PROPERTY::NOTIFY);
  if (readChar_ == nullptr) {
    Serial.println("error: cannot create read characteristic");
    return false;
  }
  readChar_->setCallbacks(new WriteCallbacks(this));
  readChar_->setValue(kReadInitialValue, sizeof(kReadInitialValue));

  if (!zebraService->start()) {
    Serial.println("error: cannot start Zebra service");
    return false;
  }

  NimBLEService* deviceInfo = server_->createService(kDeviceInfoServiceUuid);
  if (deviceInfo == nullptr) {
    Serial.println("error: cannot create device information service");
    return false;
  }

  struct InfoCharacteristic {
    const char* uuid;
    const char* value;
  };
  const InfoCharacteristic info[] = {
      {"2A29", "Zebra Technologies"},
      {"2A24", "ZD421"},
      {"2A25", config.serial.c_str()},
      {"2A26", "V1.0.0"},
      {"2A27", "1.0"},
      {"2A28", "1.0"},
  };
  for (const auto& entry : info) {
    NimBLECharacteristic* characteristic =
        deviceInfo->createCharacteristic(entry.uuid, NIMBLE_PROPERTY::READ);
    if (characteristic == nullptr) {
      Serial.println("error: cannot create device information characteristic");
      return false;
    }
    characteristic->setValue(entry.value);
  }
  if (!deviceInfo->start()) {
    Serial.println("error: cannot start device information service");
    return false;
  }

  return startAdvertising();
}

bool BlePrinter::startAdvertising() {
  NimBLEAdvertising* advertising = NimBLEDevice::getAdvertising();
  if (advertising == nullptr) {
    return false;
  }

  NimBLEAdvertisementData advertisement;
  advertisement.setFlags(BLE_HS_ADV_F_DISC_GEN |
                         BLE_HS_ADV_F_BREDR_UNSUP);
  if (!advertisement.addServiceUUID(NimBLEUUID(kZebraServiceUuid))) {
    Serial.println("error: cannot add Zebra service UUID to advertisement");
    return false;
  }
  if (!advertisement.addTxPower()) {
    Serial.println("error: cannot add TX power to advertisement");
    return false;
  }

  NimBLEAdvertisementData scanResponse;
  if (!scanResponse.setName(deviceName_, true)) {
    Serial.println("error: cannot add local name to scan response");
    return false;
  }

  if (advertisement.getPayload().size() > 31 ||
      scanResponse.getPayload().size() > 31) {
    Serial.println("error: advertisement data exceeds 31 bytes");
    return false;
  }

  advertising->setConnectableMode(BLE_GAP_CONN_MODE_UND);
  advertising->setDiscoverableMode(BLE_GAP_DISC_MODE_GEN);
  advertising->enableScanResponse(true);
  if (!advertising->setAdvertisementData(advertisement) ||
      !advertising->setScanResponseData(scanResponse)) {
    Serial.println("error: cannot set advertisement data");
    return false;
  }

  const bool started = advertising->start();
  if (started && logLevel_ >= console::LogLevel::Info) {
    Serial.printf("ble: advertising as %s\n", deviceName_.c_str());
  }
  return started;
}

void BlePrinter::handleConnect(NimBLEConnInfo& connInfo) {
  connected_ = true;
  subscribed_ = false;
  jobFailed_ = false;
  connHandle_ = connInfo.getConnHandle();
  mtu_ = connInfo.getMTU();
  connInterval_ = connInfo.getConnInterval();
  connLatency_ = connInfo.getConnLatency();
  connTimeout_ = connInfo.getConnTimeout();
  peerAddress_ = connInfo.getAddress().toString();

  if (logLevel_ >= console::LogLevel::Info) {
    Serial.printf("ble: connected to %s\n", peerAddress_.c_str());
    Serial.printf("ble: MTU %u\n", mtu_);
    logConnParams("ble: conn");
  }

  portENTER_CRITICAL(&linkTuneMux_);
  linkTuneRequested_ = false;
  connectedAtMs_ = millis();
  linkTunePending_ = true;
  portEXIT_CRITICAL(&linkTuneMux_);
}

void BlePrinter::handleDisconnect(NimBLEConnInfo& connInfo, int reason) {
  (void)connInfo;
  connected_ = false;
  portENTER_CRITICAL(&linkTuneMux_);
  linkTunePending_ = false;
  linkTuneRequested_ = false;
  portEXIT_CRITICAL(&linkTuneMux_);
  subscribed_ = false;
  mtu_ = 23;
  connInterval_ = 0;
  connLatency_ = 0;
  connTimeout_ = 0;
  if (logLevel_ >= console::LogLevel::Info) {
    Serial.printf(
        "ble: disconnected from %s, reason 0x%03x (%s), %u bytes still "
        "queued\n",
        peerAddress_.c_str(), static_cast<unsigned>(reason),
        disconnectReasonText(reason),
        static_cast<unsigned>(link_ != nullptr ? link_->queueFill() : 0));
  }
  if (zpl_.labelOpen()) {
    Serial.println(
        "warn: client disconnected in the middle of a label (^XA without "
        "^XZ); the partial label stays queued and the printer may merge it "
        "with the next job");
  }
  startAdvertising();
}

void BlePrinter::handleConnParamsUpdate(NimBLEConnInfo& connInfo) {
  connInterval_ = connInfo.getConnInterval();
  connLatency_ = connInfo.getConnLatency();
  connTimeout_ = connInfo.getConnTimeout();
  logConnParams("ble: conn params updated:");
  bool linkTuneRequested;
  portENTER_CRITICAL(&linkTuneMux_);
  linkTuneRequested = linkTuneRequested_;
  portEXIT_CRITICAL(&linkTuneMux_);
  if (linkTuneRequested && connInterval_ > kRequestedConnInterval &&
      logLevel_ >= console::LogLevel::Info) {
    const std::uint32_t ms100 =
        static_cast<std::uint32_t>(connInterval_) * 125u;
    Serial.printf(
        "warn: central kept a %u.%02u ms interval (requested 15 ms); BLE "
        "throughput is lower\n",
        static_cast<unsigned>(ms100 / 100),
        static_cast<unsigned>(ms100 % 100));
  }
}

void BlePrinter::logConnParams(const char* prefix) const {
  if (logLevel_ < console::LogLevel::Info) {
    return;
  }
  const std::uint32_t ms100 = static_cast<std::uint32_t>(connInterval_) * 125u;
  Serial.printf("%s interval %u.%02u ms, latency %u, timeout %u ms\n", prefix,
                static_cast<unsigned>(ms100 / 100),
                static_cast<unsigned>(ms100 % 100),
                static_cast<unsigned>(connLatency_),
                static_cast<unsigned>(connTimeout_) * 10u);
}

void BlePrinter::handleMtuChange(std::uint16_t mtu) {
  mtu_ = mtu;
  if (logLevel_ >= console::LogLevel::Info) {
    Serial.printf("ble: MTU now %u\n", mtu_);
  }
}

bool BlePrinter::isAdvertising() const {
  NimBLEAdvertising* advertising = NimBLEDevice::getAdvertising();
  return advertising != nullptr && advertising->isAdvertising();
}

void BlePrinter::failJob(const char* reason, std::size_t droppedBytes) {
  jobFailed_ = true;
  ++failedJobs_;
  // Always printed regardless of the configured log level.
  Serial.printf(
      "error: job failed (%s), %u bytes dropped; disconnecting the client so "
      "the app sees the failure\n",
      reason, static_cast<unsigned>(droppedBytes));
  if (server_ != nullptr && connected_) {
    server_->disconnect(connHandle_);
  }
}

void BlePrinter::trackQueued(const std::uint8_t* data, std::size_t length) {
  if (length == 0) {
    return;
  }
  const std::size_t stacked = zpl_.feed(data, length);
  if (stacked > 0) {
    Serial.printf(
        "warn: new label (^XA) started before the previous one ended (%u "
        "times); the earlier label was cut off\n",
        static_cast<unsigned>(stacked));
  }
}

void BlePrinter::handleWrite(NimBLECharacteristic* characteristic) {
  const NimBLEAttValue value = characteristic->getValue();

  if (logLevel_ >= console::LogLevel::Debug) {
    Serial.printf("ble: write %u bytes: ", value.size());
    printEscaped(value.data(), std::min<std::size_t>(value.size(), 64));
    Serial.println();
  }

  if (logLevel_ >= console::LogLevel::Info) {
    if (!jobOpen_) {
      jobOpen_ = true;
      jobBytes_ = 0;
      jobWrites_ = 0;
      jobStartMs_ = millis();
    }
    jobBytes_ += value.size();
    ++jobWrites_;
    lastWriteMs_ = millis();
  }

  if (link_ != nullptr) {
    link_->noteBleWrite(value.size());
    if (jobFailed_) {
      // Writes that arrive after a failure, before the disconnect completes.
      link_->noteDropped(value.size());
      return;
    }
    if (!link_->printerAttached()) {
      link_->noteDropped(value.size());
      failJob("printer not attached", value.size());
      return;
    }
    const std::size_t accepted =
        link_->enqueue(value.data(), value.size(),
                       PrinterLink::kWriteBlockTimeoutMs);
    trackQueued(value.data(), accepted);
    if (accepted < value.size()) {
      // enqueue() already counted the drop.
      failJob("print queue full", value.size() - accepted);
    }
  }
}

void BlePrinter::poll() {
  bool sendLinkTune = false;
  std::uint16_t linkTuneHandle = 0;
  portENTER_CRITICAL(&linkTuneMux_);
  if (connected_ && linkTunePending_ &&
      millis() - connectedAtMs_ >= kLinkTuneDelayMs) {
    linkTunePending_ = false;
    linkTuneRequested_ = true;
    linkTuneHandle = connHandle_;
    sendLinkTune = true;
  }
  portEXIT_CRITICAL(&linkTuneMux_);
  if (sendLinkTune && server_ != nullptr) {
    // Ask for a 15 ms interval (12 * 1.25 ms): Apple allows min == max ==
    // 15 ms, and it roughly doubles throughput versus 30 ms so multi-label
    // jobs reach the printer before the previous label finishes printing.
    // Also request 251-byte link-layer packets (data length extension).
    // NimBLE calls stay outside the critical section.
    if (logLevel_ >= console::LogLevel::Debug) {
      Serial.println("ble: requesting 15 ms interval and 251-byte packets");
    }
    server_->updateConnParams(linkTuneHandle, kRequestedConnInterval,
                              kRequestedConnInterval, 0, 500);
    server_->setDataLen(linkTuneHandle, 251);
  }
  if (jobOpen_ && millis() - lastWriteMs_ >= 2000) {
    jobOpen_ = false;
    if (logLevel_ >= console::LogLevel::Info) {
      const std::uint32_t elapsedMs = lastWriteMs_ - jobStartMs_;
      const std::uint32_t rate =
          elapsedMs > 0 ? static_cast<std::uint32_t>(
                              (static_cast<std::uint64_t>(jobBytes_) * 1000) /
                              elapsedMs)
                        : 0;
      Serial.printf("job: %u bytes in %u writes over %u ms (%u B/s)\n",
                    static_cast<unsigned>(jobBytes_),
                    static_cast<unsigned>(jobWrites_),
                    static_cast<unsigned>(elapsedMs),
                    static_cast<unsigned>(rate));

      const std::uint32_t linkRate =
          link_ != nullptr ? link_->linkBytesPerSecond() : 0;
      if (linkRate > 0 && jobBytes_ >= kMinJobBytesForLinkCheck) {
        const std::uint32_t wireMs = static_cast<std::uint32_t>(
            (static_cast<std::uint64_t>(jobBytes_) * 1000) / linkRate);
        Serial.printf(
            "job: printer link %u B/s, needs >= %u ms to send this job\n",
            static_cast<unsigned>(linkRate), static_cast<unsigned>(wireMs));
        if (static_cast<std::uint64_t>(wireMs) * 10 >=
            static_cast<std::uint64_t>(elapsedMs) * 9) {
          Serial.println(
              "warn: the printer UART, not BLE, limits this job; raise the "
              "printer and bridge baud (set baud 115200) for back-to-back "
              "labels");
        }
      }
    }
  }
}

void BlePrinter::notifyFromPrinter(const std::uint8_t* data,
                                   std::size_t length) {
  if (!connected_ || !subscribed_ || readChar_ == nullptr || length == 0) {
    return;
  }

  const std::size_t chunkSize = mtu_ > 3 ? mtu_ - 3 : 20;
  for (std::size_t offset = 0; offset < length; offset += chunkSize) {
    const std::size_t count = std::min(chunkSize, length - offset);
    if (!readChar_->notify(data + offset, count, connHandle_)) {
      if (logLevel_ >= console::LogLevel::Debug) {
        Serial.println("ble: notification failed");
      }
      break;
    }
  }
}
