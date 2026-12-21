#include <atomic>
#include <WiFi.h>
#include <esp_now.h>
#include <esp_wifi.h>
#include "yellowstone_protocol.h"
#include "yellowstone_pairing.h"

// SHERPA is an ESP32-C3 board plugged into Airborne YELLOWSTONE.
// Airborne sends: SHERPA,CUTDOWN,<sequence>
// SHERPA forwards a tagged ESP-NOW packet for ICARUS and reports ICARUS's
// acknowledgement back as: ICARUS,ACK,<sequence>,accepted,<count>
//
// SHERPA and ICARUS share their own pairing (yellowstone_pairing.h), separate
// from the LoRa pair. ICARUS ignores commands from any other SHERPA.
//
// USB commands: INFO, SHERPA,STATUS, PAIR, SETPAIR,<id>,<32 hex>, and
// SHERPA,CUTDOWN,<sequence> (bench test: fires ICARUS).

#define YELLOWSTONE_BAUD 115200
#define YELLOWSTONE_RX_PIN 20  // ESP32-C3 RXD, connected to SHERPA RX-YELLOWSTONE
#define YELLOWSTONE_TX_PIN 21  // ESP32-C3 TXD, connected to SHERPA TX-YELLOWSTONE
#define LED_ARM_PIN 5
#define LED_WIFI_PIN 7
#define LED_FAULT_PIN 10

const char FIRMWARE_ID[] = "sherpa-2026.12.20";
const uint8_t ESPNOW_CHANNEL = 1;
const uint8_t ESPNOW_REPEATS = 5;
const uint16_t ESPNOW_REPEAT_DELAY_MS = 100;

HardwareSerial YellowstoneSerial(1);

const uint8_t broadcastPeer[ESP_NOW_ETH_ALEN] = {
  0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF
};

// ESP-NOW callbacks run in the Wi-Fi task: they only queue the packet, and
// loop() handles it, so no state is shared between tasks.
struct ReceivedPacket {
  uint8_t data[32];
  uint8_t len;
};
QueueHandle_t rxQueue = nullptr;

char commandLine[64];
uint8_t commandLineLen = 0;
char usbLine[72];
uint8_t usbLineLen = 0;
uint32_t lastForwardedSequence = 0;
uint32_t lastAckSequence = 0;
uint32_t lastAckAcceptedCount = 0;
uint32_t forwardCount = 0;
uint32_t foreignAckCount = 0;
uint32_t lastHeartbeatMs = 0;
std::atomic<uint32_t> espNowSendOk{0};
std::atomic<uint32_t> espNowSendFail{0};
std::atomic<uint32_t> droppedPacketCount{0};
bool espNowReady = false;

void setLed(uint8_t pin, bool on) {
  pinMode(pin, OUTPUT);
  digitalWrite(pin, on ? HIGH : LOW);
}

void blinkLed(uint8_t pin, uint8_t count, uint16_t ms) {
  for (uint8_t i = 0; i < count; i++) {
    setLed(pin, true);
    delay(ms);
    setLed(pin, false);
    delay(ms);
  }
}

void onEspNowSend(const wifi_tx_info_t *info, esp_now_send_status_t status) {
  (void)info;
  if (status == ESP_NOW_SEND_SUCCESS) {
    espNowSendOk++;
  } else {
    espNowSendFail++;
  }
}

void onEspNowReceive(const esp_now_recv_info_t *info, const uint8_t *data, int len) {
  (void)info;
  if (len <= 0 || len > static_cast<int>(sizeof(ReceivedPacket::data))) return;
  ReceivedPacket packet;
  memcpy(packet.data, data, len);
  packet.len = static_cast<uint8_t>(len);
  if (xQueueSend(rxQueue, &packet, 0) != pdTRUE) droppedPacketCount++;
}

bool initEspNow() {
  WiFi.mode(WIFI_STA);
  WiFi.disconnect(false, true);
  esp_wifi_set_channel(ESPNOW_CHANNEL, WIFI_SECOND_CHAN_NONE);

  if (esp_now_init() != ESP_OK) {
    Serial.println("SHERPA,ERROR,ESPNOW_INIT_FAILED");
    setLed(LED_FAULT_PIN, true);
    return false;
  }

  esp_now_register_send_cb(onEspNowSend);
  esp_now_register_recv_cb(onEspNowReceive);

  esp_now_peer_info_t peer = {};
  memcpy(peer.peer_addr, broadcastPeer, sizeof(broadcastPeer));
  peer.ifidx = WIFI_IF_STA;
  peer.channel = ESPNOW_CHANNEL;
  peer.encrypt = false;
  if (esp_now_add_peer(&peer) != ESP_OK) {
    Serial.println("SHERPA,ERROR,ESPNOW_ADD_PEER_FAILED");
    setLed(LED_FAULT_PIN, true);
    return false;
  }

  setLed(LED_WIFI_PIN, true);
  Serial.print("SHERPA,READY,MAC,");
  Serial.println(WiFi.macAddress());
  return true;
}

// Tells Airborne YELLOWSTONE that ICARUS accepted this sequence.
void reportAckToYellowstone() {
  YellowstoneSerial.print("ICARUS,ACK,");
  YellowstoneSerial.print(lastAckSequence);
  YellowstoneSerial.print(",accepted,");
  YellowstoneSerial.println(lastAckAcceptedCount);
}

void handleIcarusPacket(const ReceivedPacket &rx) {
  if (rx.len != sizeof(YsIcarusAck)) return;
  YsIcarusAck packet;
  memcpy(&packet, rx.data, sizeof(packet));
  if (packet.magic != YS_ICARUS_MAGIC || packet.version != YS_ICARUS_VERSION ||
      packet.message != YS_ICARUS_MESSAGE_ACK || packet.sequence == 0) {
    return;
  }
  if (packet.flightId != ysPairing.flightId ||
      packet.tag != ysTag(ysPairing.key, &packet, sizeof(packet))) {
    // Another team's ICARUS (or one with a different pairing).
    foreignAckCount++;
    Serial.print("SHERPA,FOREIGN_ACK,flight,");
    Serial.println(packet.flightId);
    return;
  }
  if (packet.sequence == lastAckSequence) return;  // the rest of ICARUS's burst

  lastAckSequence = packet.sequence;
  lastAckAcceptedCount = packet.acceptedCount;
  reportAckToYellowstone();

  Serial.print("SHERPA,ICARUS_ACK,seq,");
  Serial.print(packet.sequence);
  Serial.print(",accepted,");
  Serial.println(packet.acceptedCount);
}

void sendCutdownToIcarus(uint32_t sequence) {
  if (sequence == 0) return;

  if (sequence == lastAckSequence) {
    // ICARUS already accepted it. Airborne sends one line per LoRa copy it
    // hears, so report the ack again in case a UART line was lost.
    Serial.print("SHERPA,ALREADY_ACKED,");
    Serial.println(sequence);
    reportAckToYellowstone();
    return;
  }

  // Not acknowledged yet: send it again, even if this sequence was already
  // forwarded. ICARUS fires only once per sequence and re-acks repeats, so a
  // burst that ICARUS missed is retried with every copy the ground sends.
  YsIcarusCommand packet;
  packet.magic = YS_ICARUS_MAGIC;
  packet.version = YS_ICARUS_VERSION;
  packet.command = YS_ICARUS_COMMAND_CUTDOWN;
  packet.flightId = ysPairing.flightId;
  packet.sequence = sequence;
  packet.tag = ysTag(ysPairing.key, &packet, sizeof(packet));

  bool repeat = (sequence == lastForwardedSequence);
  lastForwardedSequence = sequence;
  forwardCount++;
  uint32_t okBefore = espNowSendOk;
  uint32_t failBefore = espNowSendFail;

  for (uint8_t i = 0; i < ESPNOW_REPEATS; i++) {
    esp_err_t result = esp_now_send(broadcastPeer, reinterpret_cast<uint8_t *>(&packet), sizeof(packet));
    if (result != ESP_OK) {
      Serial.print("SHERPA,ERROR,ESPNOW_SEND_RESULT,");
      Serial.println(result);
    }
    delay(ESPNOW_REPEAT_DELAY_MS);
  }

  blinkLed(LED_ARM_PIN, 2, 50);

  Serial.print(repeat ? "SHERPA,CUTDOWN_REFORWARDED," : "SHERPA,CUTDOWN_FORWARDED,");
  Serial.print(sequence);
  Serial.print(",ok_delta,");
  Serial.print(espNowSendOk - okBefore);
  Serial.print(",fail_delta,");
  Serial.println(espNowSendFail - failBefore);
}

bool parseCutdownLine(const char *line, uint32_t &sequence) {
  const char prefix[] = "SHERPA,CUTDOWN,";
  if (strncmp(line, prefix, sizeof(prefix) - 1) != 0) return false;

  char *end = nullptr;
  unsigned long parsed = strtoul(line + sizeof(prefix) - 1, &end, 10);
  if (end == line + sizeof(prefix) - 1 || *end != '\0') return false;
  sequence = static_cast<uint32_t>(parsed);
  return sequence != 0;
}

void processYellowstoneLine(const char *line) {
  Serial.print("SHERPA,UART_RX,");
  Serial.println(line);

  uint32_t sequence = 0;
  if (parseCutdownLine(line, sequence)) {
    sendCutdownToIcarus(sequence);
    return;
  }

  Serial.print("SHERPA,IGNORED_UART,");
  Serial.println(line);
}

void readYellowstoneUart() {
  while (YellowstoneSerial.available()) {
    char ch = static_cast<char>(YellowstoneSerial.read());
    if (ch == '\r') continue;
    if (ch == '\n') {
      commandLine[commandLineLen] = '\0';
      if (commandLineLen > 0) processYellowstoneLine(commandLine);
      commandLineLen = 0;
      continue;
    }

    if (commandLineLen < sizeof(commandLine) - 1) {
      commandLine[commandLineLen++] = ch;
    } else {
      commandLineLen = 0;
      Serial.println("SHERPA,ERROR,UART_LINE_TOO_LONG");
      setLed(LED_FAULT_PIN, true);
    }
  }
}

void printStatus(const char *prefix) {
  Serial.print(prefix);
  Serial.print(millis());
  Serial.print(",last_sequence,");
  Serial.print(lastForwardedSequence);
  Serial.print(",forwards,");
  Serial.print(forwardCount);
  Serial.print(",espnow_ok,");
  Serial.print(espNowSendOk.load());
  Serial.print(",espnow_fail,");
  Serial.print(espNowSendFail.load());
  Serial.print(",last_ack_sequence,");
  Serial.print(lastAckSequence);
  Serial.print(",foreign_acks,");
  Serial.print(foreignAckCount);
  Serial.print(",dropped,");
  Serial.print(droppedPacketCount.load());
  Serial.print(",flight,");
  Serial.println(ysPairing.flightId);
}

void processUsbLine(const char *line) {
  if (ysHandlePairCommand(line)) return;

  if (strcmp(line, "INFO") == 0) {
    Serial.print("INFO role=sherpa fw=");
    Serial.print(FIRMWARE_ID);
    Serial.print(" espnow=");
    Serial.print(espNowReady ? "OK" : "FAIL");
    Serial.print(" ");
    ysPrintPairing(Serial);
    Serial.println();
    return;
  }

  uint32_t sequence = 0;
  if (parseCutdownLine(line, sequence)) {
    Serial.print("SHERPA,USB_TEST_RX,");
    Serial.println(line);
    sendCutdownToIcarus(sequence);
    return;
  }

  if (strcmp(line, "SHERPA,STATUS") == 0 || strcmp(line, "STATUS") == 0) {
    Serial.print("SHERPA,STATUS,mac,");
    Serial.print(WiFi.macAddress());
    Serial.print(",ms,");
    printStatus("");
    return;
  }

  Serial.print("SHERPA,IGNORED_USB,");
  Serial.println(line);
}

void readUsbDebug() {
  while (Serial.available()) {
    char ch = static_cast<char>(Serial.read());
    if (ch == '\r') continue;
    if (ch == '\n') {
      usbLine[usbLineLen] = '\0';
      if (usbLineLen > 0) processUsbLine(usbLine);
      usbLineLen = 0;
      continue;
    }

    if (usbLineLen < sizeof(usbLine) - 1) {
      usbLine[usbLineLen++] = ch;
    } else {
      usbLineLen = 0;
      Serial.println("SHERPA,ERROR,USB_LINE_TOO_LONG");
      setLed(LED_FAULT_PIN, true);
    }
  }
}

void printHeartbeat() {
  uint32_t now = millis();
  if (now - lastHeartbeatMs < 2000) return;
  lastHeartbeatMs = now;
  printStatus("SHERPA,HEARTBEAT,ms,");
}

void setup() {
  setLed(LED_ARM_PIN, false);
  setLed(LED_WIFI_PIN, false);
  setLed(LED_FAULT_PIN, false);

  Serial.begin(115200);
  delay(1500);
  Serial.println("SHERPA,BOOT");
  ysLoadPairing();
  if (!ysIsPaired()) {
    Serial.println("SHERPA,WARNING,NOT_PAIRED: this SHERPA can fire any unpaired ICARUS");
  }

  YellowstoneSerial.begin(YELLOWSTONE_BAUD, SERIAL_8N1, YELLOWSTONE_RX_PIN, YELLOWSTONE_TX_PIN);
  Serial.println("SHERPA,YELLOWSTONE_UART_READY");

  rxQueue = xQueueCreate(8, sizeof(ReceivedPacket));
  espNowReady = rxQueue && initEspNow();

  // A stalled loop restarts the chip (5 s task watchdog) instead of leaving
  // the cutdown path dead for the rest of the flight.
  enableLoopWDT();
}

void loop() {
  ReceivedPacket rx;
  while (rxQueue && xQueueReceive(rxQueue, &rx, 0) == pdTRUE) {
    handleIcarusPacket(rx);
  }
  readYellowstoneUart();
  readUsbDebug();
  printHeartbeat();
}
