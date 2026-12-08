#pragma once

#include <Arduino.h>
#include <NimBLEDevice.h>

#include <string>

#include "config_store.h"
#include "zpl_tracker.h"

class PrinterLink;

// NimBLE GATT peripheral that emulates the Zebra ZD421 parser profile and
// forwards WRITE payloads to the printer link.
class BlePrinter {
 public:
  bool begin(const Config& config, PrinterLink* link,
             console::LogLevel logLevel);
  bool startAdvertising();

  void poll();  // call frequently: finishes idle job-summary logging

  void setLogLevel(console::LogLevel level) { logLevel_ = level; }

  bool isConnected() const { return connected_; }
  bool isAdvertising() const;
  const std::string& peerAddress() const { return peerAddress_; }
  std::uint16_t mtu() const { return mtu_; }
  std::uint32_t failedJobs() const { return failedJobs_; }
  // Negotiated BLE connection interval in 1.25 ms units; 0 means not connected.
  std::uint16_t connInterval() const { return connInterval_; }

  void notifyFromPrinter(const std::uint8_t* data, std::size_t length);

 private:
  class ServerCallbacks;
  class WriteCallbacks;

  void handleConnect(NimBLEConnInfo& connInfo);
  void handleDisconnect(NimBLEConnInfo& connInfo, int reason);
  void handleConnParamsUpdate(NimBLEConnInfo& connInfo);
  void logConnParams(const char* prefix) const;
  void handleMtuChange(std::uint16_t mtu);
  void handleWrite(NimBLECharacteristic* characteristic);
  void trackQueued(const std::uint8_t* data, std::size_t length);
  void failJob(const char* reason, std::size_t droppedBytes);

  PrinterLink* link_ = nullptr;
  NimBLEServer* server_ = nullptr;
  NimBLECharacteristic* writeChar_ = nullptr;
  NimBLECharacteristic* readChar_ = nullptr;

  std::string deviceName_;
  std::string peerAddress_;
  std::uint16_t connHandle_ = 0;
  std::uint16_t connInterval_ = 0;  // 1.25 ms units, 0 = not connected
  std::uint16_t connLatency_ = 0;
  std::uint16_t connTimeout_ = 0;  // 10 ms units
  std::uint16_t mtu_ = 23;
  bool connected_ = false;
  bool subscribed_ = false;
  bool jobFailed_ = false;
  bool linkTunePending_ = false;    // conn-param/DLE request not yet sent
  bool linkTuneRequested_ = false;  // request sent on this connection
  std::uint32_t connectedAtMs_ = 0;
  // Guards linkTunePending_, linkTuneRequested_ and connectedAtMs_.
  // connHandle_ is copied inside it in poll(); safe because handleConnect
  // writes it before setting linkTunePending_. connected_ is not guarded.
  portMUX_TYPE linkTuneMux_ = portMUX_INITIALIZER_UNLOCKED;
  std::uint32_t failedJobs_ = 0;

  // Persists across connections on purpose: the printer stream persists.
  // Fed only with bytes accepted into the printer queue.
  zpl::Tracker zpl_;

  console::LogLevel logLevel_ = console::LogLevel::Info;

  bool jobOpen_ = false;
  std::uint32_t jobBytes_ = 0;
  std::uint32_t jobWrites_ = 0;
  std::uint32_t lastWriteMs_ = 0;
  std::uint32_t jobStartMs_ = 0;
};
