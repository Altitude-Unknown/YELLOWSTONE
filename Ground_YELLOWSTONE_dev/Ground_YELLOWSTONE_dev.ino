#include <SPI.h>
#include <SD.h>
#include <RH_RF95.h>
#include <Adafruit_SleepyDog.h>
#include "yellowstone_protocol.h"
#include "yellowstone_pairing.h"

#define RFM95_CS   8
#define RFM95_INT  3
#define RFM95_RST  9
#define SD_CS      10

RH_RF95 rf95(RFM95_CS, RFM95_INT);

const char FIRMWARE_ID[] = "ground-2026.12.20";
char GROUND_LOG_FILE[] = "GNDLOG4.CSV";
const int WATCHDOG_MS = 16000;
const uint32_t LORA_RETRY_MS = 5000;
const uint32_t SD_RETRY_MS = 60000;

// A cutdown is sent up to 12 times, 3 s apart. The radio is half duplex, so
// between copies the ground listens: the airborne board answers each copy it
// hears once ICARUS has confirmed, and the ground stops as soon as an ack
// for this sequence arrives. After the last copy it listens a while longer.
const uint8_t CUTDOWN_REPEAT_COUNT = 12;
const uint16_t CUTDOWN_REPEAT_INTERVAL_MS = 3000;
const uint16_t CUTDOWN_FINAL_LISTEN_MS = 6000;
// Pings (board test) expect no answer.
const uint8_t PING_REPEAT_COUNT = 4;
const uint16_t PING_REPEAT_INTERVAL_MS = 1000;

const char CSV_HEADER[] =
    "lat,lon,gps_alt_m,gps_alt_ft,ground_speed_mps,ground_speed_mph,vertical_speed_mps,"
    "vertical_speed_fpm,heading_deg,pressure_pa,pressure_hpa,pressure_inhg,pressure_alt_m,"
    "pressure_alt_ft,pressure_temp_c,pressure_temp_f,rssi,packet,date_utc,time_utc,fix_type,"
    "sats,gps_valid,pressure_valid,snr_db,flight_id,tx_count,flags";

struct OutgoingCommand {
  bool active;
  uint8_t type;
  const char *label;
  YsCommand packet;
  uint8_t repeatsLeft;
  uint16_t intervalMs;
  uint16_t finalListenMs;
  uint8_t sent;
  uint8_t failed;
  uint32_t nextTxMs;
  uint32_t doneAtMs;
  bool acked;
};

OutgoingCommand outgoing;
YsPayload rxData;
uint32_t packetCount = 0;
uint32_t badPacketCount = 0;
uint32_t foreignPacketCount = 0;
uint32_t commandSequence = 0;
char serialCommandLine[72];
uint8_t serialCommandLen = 0;
bool sdReady = false;
uint32_t lastSdAttemptMs = 0;
bool loraReady = false;
uint32_t lastLoraAttemptMs = 0;

bool timeReached(uint32_t now, uint32_t when) {
  return static_cast<int32_t>(now - when) >= 0;
}

void configureLoRa() {
  static const RH_RF95::ModemConfig modem = {
    YS_MODEM_CONFIG_1, YS_MODEM_CONFIG_2, YS_MODEM_CONFIG_3
  };
  rf95.setFrequency(YS_FREQUENCY_MHZ);
  rf95.setModemRegisters(&modem);
  rf95.setPreambleLength(YS_PREAMBLE_SYMBOLS);
  rf95.setTxPower(YS_TX_POWER_DBM, false);
  rf95.setCADTimeout(YS_CAD_TIMEOUT_MS);
}

bool startLoRa() {
  lastLoraAttemptMs = millis();
  pinMode(RFM95_RST, OUTPUT);
  digitalWrite(RFM95_RST, HIGH);
  delay(10);
  digitalWrite(RFM95_RST, LOW);
  delay(10);
  digitalWrite(RFM95_RST, HIGH);
  delay(10);
  if (!rf95.init()) return false;
  configureLoRa();
  return true;
}

void print2Digits(Print &out, uint8_t value) {
  if (value < 10) out.print("0");
  out.print(value);
}

void printTelemetryCsv(Print &out, const YsPayload &data, int rssi, int snr, uint32_t packetNumber) {
  float lat = data.lat / 10000000.0f;
  float lon = data.lon / 10000000.0f;
  float heading = data.heading / 10.0f;
  float gps_alt_ft = data.gpsAltM * 3.28084f;
  float speed_mps = data.speedCms / 100.0f;   // cm/s -> m/s
  float speed_mph = speed_mps * 2.23694f;     // m/s -> mph
  float vertical_speed_mps = data.verticalSpeedCms / 100.0f;
  float vertical_speed_fpm = vertical_speed_mps * 196.8504f;
  float pressure_hpa = data.pressurePa / 100.0f;
  float pressure_inhg = data.pressurePa * 0.0002952998f;
  float pressure_alt_ft = data.pressureAltM * 3.28084f;
  float pressure_temp_c = data.pressureTempCentiC / 100.0f;
  float pressure_temp_f = pressure_temp_c * 1.8f + 32.0f;

  out.print(lat, 7);
  out.print(",");
  out.print(lon, 7);
  out.print(",");
  out.print(data.gpsAltM);
  out.print(",");
  out.print(gps_alt_ft, 1);
  out.print(",");
  out.print(speed_mps, 2);
  out.print(",");
  out.print(speed_mph, 2);
  out.print(",");
  out.print(vertical_speed_mps, 2);
  out.print(",");
  out.print(vertical_speed_fpm, 0);
  out.print(",");
  out.print(heading, 1);
  out.print(",");
  out.print(data.pressurePa);
  out.print(",");
  out.print(pressure_hpa, 2);
  out.print(",");
  out.print(pressure_inhg, 4);
  out.print(",");
  out.print(data.pressureAltM);
  out.print(",");
  out.print(pressure_alt_ft, 1);
  out.print(",");
  out.print(pressure_temp_c, 2);
  out.print(",");
  out.print(pressure_temp_f, 2);
  out.print(",");
  out.print(rssi);
  out.print(",");
  out.print(packetNumber);
  out.print(",");
  out.print(data.year);
  out.print("-");
  print2Digits(out, data.month);
  out.print("-");
  print2Digits(out, data.day);
  out.print(",");
  print2Digits(out, data.hour);
  out.print(":");
  print2Digits(out, data.minute);
  out.print(":");
  print2Digits(out, data.second);
  out.print(",");
  out.print(data.fixType);
  out.print(",");
  out.print(data.sats);
  out.print(",");
  out.print((data.flags & YS_FLAG_GPS_VALID) ? "1" : "0");
  out.print(",");
  out.print((data.flags & YS_FLAG_PRESSURE_VALID) ? "1" : "0");
  out.print(",");
  out.print(snr);
  out.print(",");
  out.print(data.flightId);
  out.print(",");
  out.print(data.txCount);
  out.print(",");
  out.println(data.flags);
}

void initGroundLog() {
  lastSdAttemptMs = millis();
  pinMode(SD_CS, OUTPUT);
  digitalWrite(SD_CS, HIGH);

  sdReady = SD.begin(SD_CS);
  if (!sdReady) {
    Serial.println("Ground SD not found; will retry");
    return;
  }

  if (!SD.exists(GROUND_LOG_FILE)) {
    File logFile = SD.open(GROUND_LOG_FILE, FILE_WRITE);
    if (logFile) {
      logFile.println(CSV_HEADER);
      logFile.close();
    }
  }

  Serial.println("Ground SD logging ready");
}

void logGroundTelemetry(const YsPayload &data, int rssi, int snr, uint32_t packetNumber) {
  if (!sdReady) return;

  File logFile = SD.open(GROUND_LOG_FILE, FILE_WRITE);
  if (!logFile) {
    sdReady = false;  // retried every SD_RETRY_MS
    Serial.println("Ground SD log open failed");
    return;
  }

  printTelemetryCsv(logFile, data, rssi, snr, packetNumber);
  logFile.close();
}

void retrySdIfNeeded() {
  if (sdReady || outgoing.active) return;
  if (millis() - lastSdAttemptMs < SD_RETRY_MS) return;
  SD.end();
  initGroundLog();
}

// ---------------- Commands to the airborne board ----------------
uint32_t nextCommandSequence() {
  uint32_t uptimeSequence = millis();
  if (uptimeSequence > commandSequence) {
    commandSequence = uptimeSequence;
  } else {
    commandSequence++;
  }
  if (commandSequence == 0) commandSequence = 1;
  return commandSequence;
}

void finishCommand() {
  // STATUS,<label>,<sequence>,sent,<n>,timeouts,<n>,acked,<0|1>
  Serial.print("STATUS,");
  Serial.print(outgoing.label);
  Serial.print(",");
  Serial.print(outgoing.packet.sequence);
  Serial.print(",sent,");
  Serial.print(outgoing.sent);
  Serial.print(",timeouts,");
  Serial.print(outgoing.failed);
  Serial.print(",acked,");
  Serial.println(outgoing.acked ? "1" : "0");
  outgoing.active = false;
}

void startCommand(uint8_t type, const char *label, uint8_t repeats,
                  uint16_t intervalMs, uint16_t finalListenMs) {
  if (outgoing.active) {
    // A new cutdown replaces anything in progress; report the old one first.
    finishCommand();
  }
  outgoing.active = true;
  outgoing.type = type;
  outgoing.label = label;
  outgoing.repeatsLeft = repeats;
  outgoing.intervalMs = intervalMs;
  outgoing.finalListenMs = finalListenMs;
  outgoing.sent = 0;
  outgoing.failed = 0;
  outgoing.acked = false;
  outgoing.nextTxMs = millis();

  YsCommand &command = outgoing.packet;
  command.magic = YS_COMMAND_MAGIC;
  command.version = YS_COMMAND_VERSION;
  command.command = type;
  command.flightId = ysPairing.flightId;
  command.sequence = nextCommandSequence();
  // Pings use the shared unpaired key so the board test works with any
  // reference; cutdowns use this pair's key.
  command.tag = ysTag(type == YS_COMMAND_PING ? YS_UNPAIRED_KEY : ysPairing.key,
                      &command, sizeof(command));

  if (type == YS_COMMAND_CUTDOWN) {
    Serial.print("STATUS,CUTDOWN_STARTED,");
    Serial.println(command.sequence);
  }
}

void serviceOutgoingCommand() {
  if (!outgoing.active) return;
  uint32_t now = millis();

  if (outgoing.repeatsLeft == 0) {
    if (outgoing.acked || timeReached(now, outgoing.doneAtMs)) finishCommand();
    return;
  }
  if (!timeReached(now, outgoing.nextTxMs)) return;

  Watchdog.reset();
  bool ok = rf95.send(reinterpret_cast<const uint8_t *>(&outgoing.packet), sizeof(outgoing.packet)) &&
            rf95.waitPacketSent(YS_TX_DONE_TIMEOUT_MS);
  if (ok) {
    outgoing.sent++;
  } else {
    outgoing.failed++;
    rf95.setModeIdle();
  }
  outgoing.repeatsLeft--;
  now = millis();
  outgoing.nextTxMs = now + outgoing.intervalMs;
  outgoing.doneAtMs = now + outgoing.finalListenMs;

  if (outgoing.type == YS_COMMAND_CUTDOWN) {
    Serial.print("STATUS,CUTDOWN_TX,");
    Serial.print(outgoing.packet.sequence);
    Serial.print(",copy,");
    Serial.print(outgoing.sent + outgoing.failed);
    Serial.print(",of,");
    Serial.print(CUTDOWN_REPEAT_COUNT);
    Serial.println(ok ? ",ok" : ",busy");
  }
  rf95.setModeRx();
}

// ---------------- USB commands ----------------
// CMD,CUTDOWN  -> STATUS,CUTDOWN_STARTED,<seq>, STATUS,CUTDOWN_TX,... per copy,
//                 STATUS,ICARUS_ACK,... if confirmed, then STATUS,CUTDOWN_SENT,...
// CMD,PING     -> STATUS,PING_SENT,<seq>,sent,<n>,timeouts,<n>,acked,0
// INFO, PAIR, SETPAIR,...
void processSerialCommand(const char *line) {
  if (ysHandlePairCommand(line)) return;

  if (strcmp(line, "CMD,CUTDOWN") == 0) {
    if (!loraReady) {
      Serial.println("STATUS,CUTDOWN_FAILED,RADIO_NOT_READY");
      return;
    }
    startCommand(YS_COMMAND_CUTDOWN, "CUTDOWN_SENT", CUTDOWN_REPEAT_COUNT,
                 CUTDOWN_REPEAT_INTERVAL_MS, CUTDOWN_FINAL_LISTEN_MS);
    return;
  }

  if (strcmp(line, "CMD,PING") == 0) {
    if (!loraReady) {
      Serial.println("STATUS,PING_FAILED,RADIO_NOT_READY");
      return;
    }
    if (outgoing.active && outgoing.type == YS_COMMAND_CUTDOWN) {
      Serial.println("STATUS,BUSY,CUTDOWN_IN_PROGRESS");
      return;
    }
    startCommand(YS_COMMAND_PING, "PING_SENT", PING_REPEAT_COUNT, PING_REPEAT_INTERVAL_MS, 0);
    return;
  }

  if (strcmp(line, "INFO") == 0) {
    Serial.print("INFO role=ground fw=");
    Serial.print(FIRMWARE_ID);
#ifdef CRYSTALLESS
    Serial.print(" clock=crystalless");
#else
    Serial.print(" clock=crystal");
#endif
    Serial.print(" packets=");
    Serial.print(packetCount);
    Serial.print(" bad=");
    Serial.print(badPacketCount);
    Serial.print(" foreign=");
    Serial.print(foreignPacketCount);
    Serial.print(" lora=");
    Serial.print(loraReady ? "OK" : "FAIL");
    Serial.print(" sd=");
    Serial.print(sdReady ? "OK" : "NONE");
    Serial.print(" ");
    ysPrintPairing(Serial);
    Serial.println();
    return;
  }

  Serial.print("STATUS,UNKNOWN_COMMAND,");
  Serial.println(line);
}

void readSerialCommands() {
  while (Serial.available()) {
    char ch = static_cast<char>(Serial.read());
    if (ch == '\r') continue;
    if (ch == '\n') {
      serialCommandLine[serialCommandLen] = '\0';
      if (serialCommandLen > 0) processSerialCommand(serialCommandLine);
      serialCommandLen = 0;
      continue;
    }

    if (serialCommandLen < sizeof(serialCommandLine) - 1) {
      serialCommandLine[serialCommandLen++] = ch;
    } else {
      serialCommandLen = 0;
      Serial.println("STATUS,COMMAND_TOO_LONG");
    }
  }
}

// ---------------- Receiving ----------------
void handleAck(const YsAck &ack, int rssi, int snr) {
  if (ack.ackType != YS_ACK_ICARUS_CUTDOWN || ack.sequence == 0) {
    badPacketCount++;
    return;
  }
  if (ack.flightId != ysPairing.flightId || ack.tag != ysTag(ysPairing.key, &ack, sizeof(ack))) {
    foreignPacketCount++;
    Serial.print("STATUS,FOREIGN_ACK,");
    Serial.print(ack.flightId);
    Serial.print(",rssi,");
    Serial.println(rssi);
    return;
  }

  Serial.print("STATUS,ICARUS_ACK,");
  Serial.print(ack.sequence);
  Serial.print(",accepted,");
  Serial.print(ack.acceptedCount);
  Serial.print(",rssi,");
  Serial.print(rssi);
  Serial.print(",snr,");
  Serial.println(snr);

  if (outgoing.active && outgoing.type == YS_COMMAND_CUTDOWN &&
      ack.sequence == outgoing.packet.sequence) {
    outgoing.acked = true;
    outgoing.repeatsLeft = 0;  // stop repeating; finishCommand reports it
  }
}

void handleTelemetry(const YsPayload &data, int rssi, int snr) {
  if (data.flightId != ysPairing.flightId || data.tag != ysTag(ysPairing.key, &data, sizeof(data))) {
    // Another flight (or our airborne board with a different pairing, for
    // example after a firmware update erased it). Shown, never mixed in.
    // STATUS,FOREIGN_PACKET,<flight>,rssi,<r>,pa,<pressure>,tx,<count>
    foreignPacketCount++;
    Serial.print("STATUS,FOREIGN_PACKET,");
    Serial.print(data.flightId);
    Serial.print(",rssi,");
    Serial.print(rssi);
    Serial.print(",pa,");
    Serial.print(data.pressurePa);
    Serial.print(",tx,");
    Serial.println(data.txCount);
    return;
  }

  packetCount++;
  printTelemetryCsv(Serial, data, rssi, snr, packetCount);
  logGroundTelemetry(data, rssi, snr, packetCount);
}

void receivePackets() {
  if (!rf95.available()) return;

  uint8_t buf[RH_RF95_MAX_MESSAGE_LEN];
  uint8_t len = sizeof(buf);
  if (!rf95.recv(buf, &len)) return;
  int rssi = rf95.lastRssi();
  int snr = rf95.lastSNR();

  if (len == sizeof(YsAck)) {
    YsAck ack;
    memcpy(&ack, buf, sizeof(ack));
    if (ack.magic == YS_ACK_MAGIC && ack.version == YS_ACK_VERSION) {
      handleAck(ack, rssi, snr);
      return;
    }
  }

  if (len == sizeof(YsPayload)) {
    memcpy(&rxData, buf, sizeof(rxData));
    if (rxData.magic == YS_PAYLOAD_MAGIC && rxData.version == YS_PAYLOAD_VERSION) {
      handleTelemetry(rxData, rssi, snr);
      return;
    }
  }

  // Wrong size or version: often an airborne board running older firmware.
  badPacketCount++;
}

void setup() {
  Watchdog.enable(WATCHDOG_MS);
  Serial.begin(115200);
  ysLoadPairing();

  pinMode(RFM95_CS, OUTPUT);
  digitalWrite(RFM95_CS, HIGH);
  initGroundLog();
  Watchdog.reset();

  // If the radio doesn't start, keep answering USB (INFO shows lora=FAIL)
  // and retry it.
  loraReady = startLoRa();

  Serial.println("Ground station ready");
  Serial.println(loraReady ? "LoRa ready: 500 kHz SF12 (Part 15 DTS)" : "LoRa init failed; will retry");
  if (!ysIsPaired()) {
    Serial.println("WARNING: not paired. Pair this ground station with its airborne board.");
  }
  Serial.println(CSV_HEADER);
}

void loop() {
  Watchdog.reset();
  readSerialCommands();

  if (!loraReady) {
    if (millis() - lastLoraAttemptMs >= LORA_RETRY_MS) {
      loraReady = startLoRa();
      Serial.println(loraReady ? "LoRa ready" : "LoRa init failed; will retry");
    }
    return;
  }

  serviceOutgoingCommand();
  receivePackets();
  retrySdIfNeeded();
}
