#include <atomic>
#include <WiFi.h>
#include <esp_now.h>
#include <esp_wifi.h>
#include "yellowstone_protocol.h"
#include "yellowstone_pairing.h"

// ICARUS receives ESP-NOW cutdown commands from SHERPA and fires the cutdown
// MOSFET outputs for a bounded burn window.
//
// It only acts on commands tagged with its own pairing key (shared with its
// SHERPA; see yellowstone_pairing.h), so another team's SHERPA can't fire it.
//
// USB commands: INFO, STATUS, PAIR, SETPAIR,<id>,<32 hex>

#define CUTDOWN_MAIN_PIN 10
#define CUTDOWN_BACKUP_PIN 11
#define LED_PIN 22
#define TEST_PIN 23

const char FIRMWARE_ID[] = "icarus-2026.12.20";
const uint8_t ESPNOW_CHANNEL = 1;
const uint32_t CUTDOWN_BURN_MS = 8000;
const uint8_t ACK_REPEAT_COUNT = 5;
const uint16_t ACK_REPEAT_DELAY_MS = 60;
// A repeat of an already accepted sequence means SHERPA missed the ack:
// answer again, but at most this often.
const uint16_t REACK_MIN_INTERVAL_MS = 500;

const uint8_t broadcastPeer[ESP_NOW_ETH_ALEN] = {
  0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF
};

// ESP-NOW delivers packets in the Wi-Fi task. The callback only copies them
// into this queue; loop() does all the work, so no state is shared between
// tasks.
struct ReceivedPacket {
  uint8_t data[32];
  uint8_t len;
  uint8_t mac[6];
};
QueueHandle_t rxQueue = nullptr;
std::atomic<uint32_t> rxPacketCount{0};
std::atomic<uint32_t> droppedPacketCount{0};

uint32_t lastAcceptedSequence = 0;
uint32_t lastReackMs = 0;
uint32_t cutdownStartedMs = 0;
uint32_t lastHeartbeatMs = 0;
uint32_t acceptedPacketCount = 0;
uint32_t duplicatePacketCount = 0;
uint32_t rejectedPacketCount = 0;
uint32_t foreignPacketCount = 0;
bool cutdownActive = false;
bool espNowReady = false;
char usbLine[72];
uint8_t usbLineLen = 0;

void setLed(bool on) {
  digitalWrite(LED_PIN, on ? HIGH : LOW);
}

void setCutdownOutputs(bool on) {
  digitalWrite(CUTDOWN_MAIN_PIN, on ? HIGH : LOW);
  digitalWrite(CUTDOWN_BACKUP_PIN, on ? HIGH : LOW);
}

void printMac(const uint8_t *mac) {
  for (uint8_t i = 0; i < 6; i++) {
    if (i) Serial.print(":");
    if (mac[i] < 16) Serial.print("0");
    Serial.print(mac[i], HEX);
  }
}

void onEspNowReceive(const esp_now_recv_info_t *info, const uint8_t *data, int len) {
  rxPacketCount++;
  if (len <= 0 || len > static_cast<int>(sizeof(ReceivedPacket::data))) {
    droppedPacketCount++;
    return;
  }
  ReceivedPacket packet;
  memcpy(packet.data, data, len);
  packet.len = static_cast<uint8_t>(len);
  memcpy(packet.mac, info->src_addr, sizeof(packet.mac));
  if (xQueueSend(rxQueue, &packet, 0) != pdTRUE) droppedPacketCount++;
}

bool initEspNow() {
  WiFi.mode(WIFI_STA);
  WiFi.disconnect(false, true);
  esp_wifi_set_channel(ESPNOW_CHANNEL, WIFI_SECOND_CHAN_NONE);

  if (esp_now_init() != ESP_OK) {
    Serial.println("ICARUS,ERROR,ESPNOW_INIT_FAILED");
    return false;
  }

  if (esp_now_register_recv_cb(onEspNowReceive) != ESP_OK) {
    Serial.println("ICARUS,ERROR,ESPNOW_RECV_CB_FAILED");
    return false;
  }

  esp_now_peer_info_t peer = {};
  memcpy(peer.peer_addr, broadcastPeer, sizeof(broadcastPeer));
  peer.ifidx = WIFI_IF_STA;
  peer.channel = ESPNOW_CHANNEL;
  peer.encrypt = false;
  if (esp_now_add_peer(&peer) != ESP_OK) {
    Serial.println("ICARUS,ERROR,ESPNOW_ADD_PEER_FAILED");
    return false;
  }

  Serial.print("ICARUS,READY,MAC,");
  Serial.println(WiFi.macAddress());
  return true;
}

void sendAckToSherpa(uint32_t sequence) {
  YsIcarusAck packet;
  packet.magic = YS_ICARUS_MAGIC;
  packet.version = YS_ICARUS_VERSION;
  packet.message = YS_ICARUS_MESSAGE_ACK;
  packet.flightId = ysPairing.flightId;
  packet.sequence = sequence;
  packet.acceptedCount = acceptedPacketCount;
  packet.tag = ysTag(ysPairing.key, &packet, sizeof(packet));

  for (uint8_t i = 0; i < ACK_REPEAT_COUNT; i++) {
    esp_now_send(broadcastPeer, reinterpret_cast<uint8_t *>(&packet), sizeof(packet));
    delay(ACK_REPEAT_DELAY_MS);
  }
  lastReackMs = millis();

  Serial.print("ICARUS,ACK_SENT,seq,");
  Serial.print(sequence);
  Serial.print(",accepted,");
  Serial.println(acceptedPacketCount);
}

void startCutdown(uint32_t sequence) {
  if (cutdownActive) {
    Serial.print("ICARUS,IGNORED_ALREADY_FIRING,seq,");
    Serial.println(sequence);
    return;
  }

  cutdownActive = true;
  cutdownStartedMs = millis();
  setCutdownOutputs(true);
  setLed(true);

  Serial.print("ICARUS,CUTDOWN_ACTIVE,seq,");
  Serial.print(sequence);
  Serial.print(",duration_ms,");
  Serial.println(CUTDOWN_BURN_MS);
}

void handlePacket(const ReceivedPacket &rx) {
  if (rx.len != sizeof(YsIcarusCommand)) {
    rejectedPacketCount++;
    return;
  }
  YsIcarusCommand packet;
  memcpy(&packet, rx.data, sizeof(packet));
  if (packet.magic != YS_ICARUS_MAGIC || packet.version != YS_ICARUS_VERSION ||
      packet.command != YS_ICARUS_COMMAND_CUTDOWN || packet.sequence == 0) {
    rejectedPacketCount++;
    return;
  }
  if (packet.flightId != ysPairing.flightId ||
      packet.tag != ysTag(ysPairing.key, &packet, sizeof(packet))) {
    // Another team's SHERPA, or a SHERPA with a different pairing: never fire.
    foreignPacketCount++;
    Serial.print("ICARUS,REJECTED_FOREIGN,flight,");
    Serial.print(packet.flightId);
    Serial.print(",from,");
    printMac(rx.mac);
    Serial.println();
    return;
  }

  if (packet.sequence == lastAcceptedSequence) {
    duplicatePacketCount++;
    // SHERPA is still sending this sequence, so it hasn't heard our ack.
    if (millis() - lastReackMs >= REACK_MIN_INTERVAL_MS) sendAckToSherpa(packet.sequence);
    return;
  }

  lastAcceptedSequence = packet.sequence;
  acceptedPacketCount++;
  Serial.print("ICARUS,CUTDOWN_RX,seq,");
  Serial.print(packet.sequence);
  Serial.print(",from,");
  printMac(rx.mac);
  Serial.println();

  // Acknowledge first (it means "accepted"), then fire: if the burn current
  // browns the board out, SHERPA has still heard that the command arrived.
  sendAckToSherpa(packet.sequence);
  startCutdown(packet.sequence);
}

void updateCutdownWindow() {
  if (!cutdownActive) return;
  if (millis() - cutdownStartedMs < CUTDOWN_BURN_MS) return;

  setCutdownOutputs(false);
  setLed(false);
  cutdownActive = false;

  Serial.print("ICARUS,CUTDOWN_COMPLETE,seq,");
  Serial.println(lastAcceptedSequence);
}

void printStatus(const char *prefix) {
  Serial.print(prefix);
  Serial.print(millis());
  Serial.print(",active,");
  Serial.print(cutdownActive ? 1 : 0);
  Serial.print(",last_sequence,");
  Serial.print(lastAcceptedSequence);
  Serial.print(",rx,");
  Serial.print(rxPacketCount.load());
  Serial.print(",accepted,");
  Serial.print(acceptedPacketCount);
  Serial.print(",duplicates,");
  Serial.print(duplicatePacketCount);
  Serial.print(",rejected,");
  Serial.print(rejectedPacketCount);
  Serial.print(",foreign,");
  Serial.print(foreignPacketCount);
  Serial.print(",dropped,");
  Serial.print(droppedPacketCount.load());
  Serial.print(",flight,");
  Serial.println(ysPairing.flightId);
}

void printHeartbeat() {
  uint32_t now = millis();
  if (now - lastHeartbeatMs < 2000) return;
  lastHeartbeatMs = now;
  printStatus("ICARUS,HEARTBEAT,ms,");
}

void processUsbLine(const char *line) {
  if (ysHandlePairCommand(line)) return;
  if (strcmp(line, "INFO") == 0) {
    Serial.print("INFO role=icarus fw=");
    Serial.print(FIRMWARE_ID);
    Serial.print(" espnow=");
    Serial.print(espNowReady ? "OK" : "FAIL");
    Serial.print(" ");
    ysPrintPairing(Serial);
    Serial.println();
    return;
  }
  if (strcmp(line, "STATUS") == 0) {
    printStatus("ICARUS,STATUS,ms,");
    return;
  }
  Serial.print("ICARUS,IGNORED_USB,");
  Serial.println(line);
}

void readUsb() {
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
    }
  }
}

void setup() {
  // Outputs low before they become outputs, so they never glitch on at boot.
  digitalWrite(CUTDOWN_MAIN_PIN, LOW);
  digitalWrite(CUTDOWN_BACKUP_PIN, LOW);
  pinMode(CUTDOWN_MAIN_PIN, OUTPUT);
  pinMode(CUTDOWN_BACKUP_PIN, OUTPUT);
  pinMode(LED_PIN, OUTPUT);
  pinMode(TEST_PIN, INPUT_PULLUP);
  setCutdownOutputs(false);
  setLed(false);

  Serial.begin(115200);
  delay(1500);
  Serial.println("ICARUS,BOOT");
  ysLoadPairing();
  if (!ysIsPaired()) {
    Serial.println("ICARUS,WARNING,NOT_PAIRED: any unpaired SHERPA can fire this cutdown");
  }

  rxQueue = xQueueCreate(8, sizeof(ReceivedPacket));
  espNowReady = rxQueue && initEspNow();
  if (!espNowReady) {
    Serial.println("ICARUS,FAULT,ESPNOW_NOT_READY");
  }

  // If loop() ever stalls (for example mid-burn), the 5 s task watchdog
  // restarts the chip, and a restart drives the burn outputs low.
  enableLoopWDT();
}

void loop() {
  ReceivedPacket rx;
  while (rxQueue && xQueueReceive(rxQueue, &rx, 0) == pdTRUE) {
    handlePacket(rx);
  }
  updateCutdownWindow();
  readUsb();
  printHeartbeat();
}
