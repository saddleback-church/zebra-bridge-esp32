#include <Arduino.h>
#include <esp_system.h>
#include <esp_task_wdt.h>

#include <string>

#include "ble_printer.h"
#include "board_config.h"
#include "config_store.h"
#include "console.h"
#include "printer_link.h"

namespace {

#if defined(CONFIG_IDF_TARGET_ESP32S3)
constexpr console::Target kTarget = console::Target::Esp32S3;
#elif defined(CONFIG_IDF_TARGET_ESP32C3)
constexpr console::Target kTarget = console::Target::Esp32C3;
#else
constexpr console::Target kTarget = console::Target::Esp32;
#endif

constexpr std::uint32_t kHealthCheckIntervalMs = 10000;
constexpr std::uint32_t kDataFlickerMs = 30;

ConfigStore configStore;
Config config;
PrinterLink printerLink;
BlePrinter blePrinter;

std::uint32_t flickerUntil = 0;
std::uint32_t lastHealthCheck = 0;
volatile bool bootComplete = false;

bool ledActiveLow = false;
int ledPin = -1;

void setLed(bool on) {
  if (ledPin < 0) {
    return;
  }
#if ZB_LED_RGB
  // Onboard WS2812 (ESP32-S3 SuperMini): dim green.
  neopixelWrite(ledPin, 0, on ? 24 : 0, 0);
#else
  const bool level = ledActiveLow ? !on : on;
  digitalWrite(ledPin, level ? HIGH : LOW);
#endif
}

void updateLed() {
  const std::uint32_t now = millis();
  if (blePrinter.isConnected()) {
    setLed(true);
  } else if (!printerLink.printerAttached()) {
    // USB host without a detected printer: 100 ms on every 2 s. No-op on the
    // UART backend, where printerAttached() is always true.
    setLed((now % 2000) < 100);
  } else if (blePrinter.isAdvertising()) {
    setLed((now / 1000) % 2 == 0);  // slow blink, 1 s toggle
  } else {
    setLed((now / 100) % 2 == 0);  // fast blink, 100 ms toggle
  }
  if (now < flickerUntil) {
    setLed(false);
  }
}

// Keeps the fast boot blink running while setup() performs the blocking BLE
// initialization. Deletes itself once setup() completes.
void bootLedTask(void*) {
  while (!bootComplete) {
    setLed((millis() / 100) % 2 == 0);
    vTaskDelay(pdMS_TO_TICKS(100));
  }
  vTaskDelete(nullptr);
}

void printHelp() {
  Serial.println("commands:");
  Serial.println("  help");
  Serial.println("  show");
  Serial.println("  set name <text>            1..29 printable ASCII chars");
  Serial.println("  set serial <text>          1..32 printable ASCII chars");
  Serial.println("  set baud <n>               1200 2400 4800 9600 14400 19200 28800 38400 57600 115200");
  Serial.println("  set flow <none|xonxoff|cts>");
  Serial.println("  set tx|rx|cts|led <gpio>   -1 disables cts/led");
  Serial.println("  set ledlow <0|1>");
  Serial.println("  set log <error|info|debug>");
  Serial.println("  test                       queue a ZPL test label");
  Serial.println("  reset-config               erase the zbridge NVS namespace");
  Serial.println("  reboot");
}

void printConfig() {
  const char* unused = printerLink.isUsb() ? " (unused: usb)" : "";
  Serial.printf("config source: %s hash 0x%08x\n", buildConfigSource(),
                static_cast<unsigned>(buildConfigHash()));
  Serial.println("config:");
  Serial.printf("  name:    %s\n", config.name.c_str());
  Serial.printf("  serial:  %s\n", config.serial.c_str());
  Serial.printf("  baud:    %u%s\n", static_cast<unsigned>(config.baud),
                unused);
  Serial.printf("  flow:    %s%s\n", console::flowModeName(config.flow),
                unused);
  Serial.printf("  tx:      %d%s\n", config.txPin, unused);
  Serial.printf("  rx:      %d%s\n", config.rxPin, unused);
  Serial.printf("  cts:     %d%s\n", config.ctsPin, unused);
  Serial.printf("  led:     %d\n", config.ledPin);
  Serial.printf("  ledlow:  %d\n", config.ledActiveLow ? 1 : 0);
  Serial.printf("  log:     %s\n", console::logLevelName(config.log));
}

void printShow() {
  Serial.printf("uptime: %lu s\n",
                static_cast<unsigned long>(millis() / 1000));
  if (blePrinter.isConnected()) {
    Serial.printf("connected: y (%s)\n", blePrinter.peerAddress().c_str());
  } else {
    Serial.println("connected: n");
  }
  Serial.printf("mtu: %u\n", blePrinter.mtu());
  if (blePrinter.connInterval() != 0) {
    const std::uint32_t ms100 =
        static_cast<std::uint32_t>(blePrinter.connInterval()) * 125u;
    Serial.printf("conn interval: %u.%02u ms\n",
                  static_cast<unsigned>(ms100 / 100),
                  static_cast<unsigned>(ms100 % 100));
  } else {
    Serial.println("conn interval: -");
  }
  Serial.printf("ble bytes: %lu\n",
                static_cast<unsigned long>(printerLink.bytesFromBle()));
  Serial.printf("printer bytes: %lu\n",
                static_cast<unsigned long>(printerLink.bytesToPrinter()));
  Serial.printf("dropped: %lu\n",
                static_cast<unsigned long>(printerLink.bytesDropped()));
  Serial.printf("failed jobs: %lu\n",
                static_cast<unsigned long>(blePrinter.failedJobs()));
  Serial.printf("queue fill: %u / %u\n",
                static_cast<unsigned>(printerLink.queueFill()),
                static_cast<unsigned>(printerLink.queueCapacity()));
  if (printerLink.isUsb()) {
    if (printerLink.printerAttached()) {
      Serial.printf("printer: usb attached VID:PID=%04x:%04x\n",
                    static_cast<unsigned>(printerLink.usbVid()),
                    static_cast<unsigned>(printerLink.usbPid()));
    } else {
      Serial.println("printer: usb not attached");
    }
    if (printerLink.deviceId()[0] != '\0') {
      Serial.printf("printer id: %s\n", printerLink.deviceId());
    }
    Serial.println("xoff: n/a");
  } else {
    Serial.printf("xoff: %s\n", printerLink.isPaused() ? "yes" : "no");
  }
  Serial.printf("writes: %lu\n",
                static_cast<unsigned long>(printerLink.writeCount()));
  printConfig();
}

void queueTestLabel() {
  std::string label = "^XA\n";
  label += "^FO50,50^A0N,40,40^FDZebra Bridge Test^FS\n";
  label += "^FO50,110^A0N,28,28^FD";
  label += config.serial;
  label += "^FS\n^XZ\n";

  const std::size_t queued = printerLink.enqueue(label.c_str(),
                                                 PrinterLink::kWriteBlockTimeoutMs);
  if (queued == label.size()) {
    Serial.printf("test label queued (%u bytes)\n",
                  static_cast<unsigned>(queued));
  } else {
    Serial.printf("error: test label only partially queued (%u of %u bytes)\n",
                  static_cast<unsigned>(queued),
                  static_cast<unsigned>(label.size()));
  }
}

void processCommand(const std::string& line) {
  const console::ParsedCommand command = console::parse(line, kTarget);

  switch (command.command) {
    case console::Command::None:
      return;

    case console::Command::Invalid:
      Serial.printf("error: %s\n", command.error.c_str());
      return;

    case console::Command::Help:
      printHelp();
      return;

    case console::Command::Show:
      printShow();
      return;

    case console::Command::Test:
      queueTestLabel();
      return;

    case console::Command::ResetConfig:
      configStore.clear();
      Serial.println("config erased; reboot to apply");
      return;

    case console::Command::Reboot:
      Serial.println("rebooting...");
      Serial.flush();
      delay(100);
      esp_restart();
      return;

    case console::Command::SetName:
      config.name = command.text;
      break;
    case console::Command::SetSerial:
      config.serial = command.text;
      break;
    case console::Command::SetBaud:
      config.baud = command.number;
      break;
    case console::Command::SetFlow:
      config.flow = command.flow;
      printerLink.setFlowMode(config.flow);
      break;
    case console::Command::SetTx:
      config.txPin = command.gpio;
      break;
    case console::Command::SetRx:
      config.rxPin = command.gpio;
      break;
    case console::Command::SetCts:
      config.ctsPin = command.gpio;
      break;
    case console::Command::SetLed:
      config.ledPin = command.gpio;
      break;
    case console::Command::SetLedLow:
      config.ledActiveLow = command.flag;
      ledActiveLow = command.flag;
      break;
    case console::Command::SetLog:
      config.log = command.log;
      blePrinter.setLogLevel(command.log);
      break;
  }

  configStore.save(config);
  Serial.println("saved; reboot to apply");
}

void readConsole() {
  static std::string line;
  static bool discarding = false;

  while (Serial.available() > 0) {
    const int value = Serial.read();
    if (value < 0) {
      break;
    }
    const char character = static_cast<char>(value);

    if (character == '\r' || character == '\n') {
      if (!discarding && !line.empty()) {
        processCommand(line);
      }
      line.clear();
      discarding = false;
      continue;
    }

    if (discarding) {
      continue;
    }

    if (line.size() >= console::kMaxLineLength) {
      line.clear();
      discarding = true;
      Serial.println("error: line exceeds 128 characters");
      continue;
    }
    line.push_back(character);
  }
}

void applyUniqueIdentity(Config& config) {
  if (config.name != ZB_DEFAULT_NAME && config.serial != ZB_DEFAULT_SERIAL) {
    return;
  }

  std::uint8_t mac[6] = {0};
  if (esp_read_mac(mac, ESP_MAC_BT) != ESP_OK) {
    Serial.println("warn: cannot read BT MAC; keeping default name/serial");
    return;
  }

  if (config.name == ZB_DEFAULT_NAME) {
    char suffix[7];
    snprintf(suffix, sizeof(suffix), "%02X%02X%02X",
             static_cast<unsigned>(mac[3]), static_cast<unsigned>(mac[4]),
             static_cast<unsigned>(mac[5]));
    config.name = std::string(ZB_DEFAULT_NAME) + "-" + suffix;
  }

  if (config.serial == ZB_DEFAULT_SERIAL) {
    char suffix[13];
    snprintf(suffix, sizeof(suffix), "%02X%02X%02X%02X%02X%02X",
             static_cast<unsigned>(mac[0]), static_cast<unsigned>(mac[1]),
             static_cast<unsigned>(mac[2]), static_cast<unsigned>(mac[3]),
             static_cast<unsigned>(mac[4]), static_cast<unsigned>(mac[5]));
    config.serial = std::string("ZD421-EMULATION-") + suffix;
  }

  Serial.printf(
      "warn: default name/serial replaced with MAC-derived %s / %s; give each "
      "bridge a unique name and serial in bridge.ini\n",
      config.name.c_str(), config.serial.c_str());
}

}  // namespace

void setup() {
  Serial.begin(115200);
  delay(200);

  configStore.begin();
  config = configStore.load();
  applyUniqueIdentity(config);

  ledPin = config.ledPin;
  ledActiveLow = config.ledActiveLow;
  if (ledPin >= 0) {
#if !ZB_LED_RGB
    pinMode(ledPin, OUTPUT);
#endif
    setLed(false);
    xTaskCreate(bootLedTask, "led_boot", 2048, nullptr, 1, nullptr);
  }

  Serial.println();
  Serial.println("zebra-bridge-esp32 starting");
  printConfig();
  if (printerLink.isUsb()) {
    Serial.println("printer link: usb host (GPIO19 D-, GPIO20 D+)");
  }

  esp_task_wdt_init(10, true);

  printerLink.setRxCallback(
      [](const std::uint8_t* data, std::size_t length) {
        blePrinter.notifyFromPrinter(data, length);
      });
  if (!printerLink.begin(config)) {
    Serial.println("error: printer link init failed");
  }

  if (!blePrinter.begin(config, &printerLink, config.log)) {
    Serial.println("error: BLE init failed after 3 attempts; restarting");
    bootComplete = true;
    for (int i = 0; i < 20; ++i) {
      setLed((i % 2) == 0);
      delay(100);
    }
    esp_restart();
  }

  esp_task_wdt_add(nullptr);

  lastHealthCheck = millis();
  bootComplete = true;
  Serial.println("ready");
}

void loop() {
  esp_task_wdt_reset();

  readConsole();
  blePrinter.poll();

  if (printerLink.takeActivity()) {
    flickerUntil = millis() + kDataFlickerMs;
  }
  updateLed();

  const std::uint32_t now = millis();
  if (now - lastHealthCheck >= kHealthCheckIntervalMs) {
    lastHealthCheck = now;
    if (!blePrinter.isConnected() && !blePrinter.isAdvertising()) {
      Serial.println("warn: advertising stopped; restarting");
      blePrinter.startAdvertising();
    }
  }

  delay(2);
}
