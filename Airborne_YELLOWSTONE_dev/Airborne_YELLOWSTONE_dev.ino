#include <Wire.h>
#include <SPI.h>
#include <SD.h>
#include <RH_RF95.h>
#include <Adafruit_SleepyDog.h>
#include <SparkFun_u-blox_GNSS_Arduino_Library.h>
#include "yellowstone_protocol.h"
#include "yellowstone_pairing.h"

// ---------------- Pins ----------------
#define RFM95_CS   8
#define RFM95_INT  3
#define RFM95_RST  9
#define SD_CS      10

#define TELEMETRY_INTERVAL_MS 8000
#define SHERPA_BAUD 115200

// Yellowstone routes the SHERPA UART through SAMD21 PB22/PB23:
//   PB22 / package pin 37 / Arduino D30 = Serial5 TX
//   PB23 / package pin 38 / Arduino D31 = Serial5 RX
// The Feather M0 core's default Serial1 is PA10/PA11, not this connector.
#define SHERPA_SERIAL Serial5

// The I2C driver in this core has no timeout, so a stuck GPS or pressure
// sensor would hang the board (and the cutdown path) forever. The watchdog
// restarts it instead. 16 s is the SAMD21 maximum and leaves room for the
// longest blocking step (SD card start, about 2 s; a CAD wait plus a packet,
// about 4 s).
const int WATCHDOG_MS = 16000;

// Parts that fail at boot are retried while flying.
const uint32_t GPS_RETRY_MS = 15000;
const uint32_t LORA_RETRY_MS = 10000;
const uint32_t SD_RETRY_MS = 60000;
const uint8_t TX_TIMEOUTS_BEFORE_RESET = 3;

RH_RF95 rf95(RFM95_CS, RFM95_INT);

// ---------------- GPS ----------------
SFE_UBLOX_GNSS gps;

// The portable u-blox navigation model is limited to 12 km. A balloon needs
// an airborne model: AIRBORNE2g supports the expected HAB dynamics and a
// 50 km altitude envelope, which covers a 100,000 ft (30.5 km) flight.
const dynModel GPS_DYNAMIC_MODEL = DYN_MODEL_AIRBORNE2g;

// ---------------- Pressure sensor ----------------
// YELLOWSTONE boards carry an MS5611-01BA03 (marking 561101BA03), although
// the PCB's part attribute says MS5607. The two chips share a footprint and
// commands but scale pressure differently: MS5607 math on an MS5611 reads
// double (about 1670 hPa on the bench). This driver uses the datasheet
// formulas, second-order temperature compensation included, for the fitted
// chip. Set this to false only on a board that really has an MS5607.
const bool BARO_IS_MS5611 = true;
uint16_t baroProm[8];
// The MS5611 is rated down to 10 mbar (about 31 km). Readings below that are
// still sent, flagged as beyond the rating; below 1 mbar they are dropped.
const float PRESSURE_RATED_MIN_PA = 1000.0f;
const float PRESSURE_ACCEPT_MIN_PA = 100.0f;
const float PRESSURE_ACCEPT_MAX_PA = 120000.0f;

// ---------------- Cutdown acknowledgement ----------------
// After ICARUS confirms a cutdown, tell the ground a few times, 2 s apart
// (the ground listens between its own repeats). Each further copy of that
// cutdown command heard from the ground is answered at once as well, and
// every telemetry packet carries the "cutdown confirmed" flag from then on.
const uint8_t ACK_BURST_COUNT = 3;
const uint16_t ACK_BURST_INTERVAL_MS = 2000;

const char FIRMWARE_ID[] = "airborne-2026.12.20";
char AIRBORNE_LOG_FILE[] = "AIRLOG4.CSV";
char EVENT_LOG_FILE[] = "EVENTS.TXT";

YsPayload txData;

uint32_t lastSend = 0;
uint32_t txPacketCount = 0;
uint32_t txFailCount = 0;
uint8_t consecutiveTxTimeouts = 0;
char sherpaLine[64];
uint8_t sherpaLineLen = 0;

uint32_t lastCutdownSequence = 0;
uint32_t cutdownCount = 0;
uint32_t confirmedSequence = 0;
uint32_t confirmedAcceptedCount = 0;
uint8_t ackRepeatsRemaining = 0;
uint32_t nextAckTxMs = 0;
uint32_t acksSent = 0;
uint32_t rejectedCommands = 0;
bool cutdownForwarded = false;
bool cutdownConfirmed = false;

uint8_t consecutiveGpsMisses = 0;
uint8_t lastGpsSecond = 255;
bool gpsReady = false;
uint32_t lastGpsAttemptMs = 0;

bool sdReady = false;
uint32_t lastSdAttemptMs = 0;

bool pressureReady = false;
uint8_t pressureAddress = 0;
float lastPressureAltitudeM = 0.0f;
uint32_t lastPressureSampleMs = 0;

bool loraReady = false;
uint32_t lastLoraAttemptMs = 0;

bool watchdogReset = false;
uint8_t resetCause = 0;

uint32_t pingCount = 0;
uint32_t lastPingSequence = 0;
int16_t lastPingRssi = 0;
char usbLine[72];
uint8_t usbLineLen = 0;

void print2Digits(Print &out, uint8_t value) {
  if (value < 10) out.print("0");
  out.print(value);
}

int16_t clampInt16(float value) {
  if (value > 32767.0f) return 32767;
  if (value < -32768.0f) return -32768;
  return static_cast<int16_t>(lroundf(value));
}

bool timeReached(uint32_t now, uint32_t when) {
  return static_cast<int32_t>(now - when) >= 0;
}

// ---------------- Pressure sensor driver ----------------
bool baroCommand(uint8_t cmd) {
  Wire.beginTransmission(pressureAddress);
  Wire.write(cmd);
  return Wire.endTransmission() == 0;
}

bool baroRead(uint8_t reg, uint8_t *buf, uint8_t len) {
  if (!baroCommand(reg)) return false;
  if (Wire.requestFrom(pressureAddress, len) != len) return false;
  for (uint8_t i = 0; i < len; i++) buf[i] = Wire.read();
  return true;
}

uint8_t baroCrc4() {
  uint16_t remainder = 0;
  for (uint8_t i = 0; i < 16; i++) {
    uint16_t word = baroProm[i / 2];
    if (i / 2 == 7) word &= 0xFF00;
    remainder ^= (i & 1) ? (word & 0xFF) : (word >> 8);
    for (uint8_t bit = 0; bit < 8; bit++) {
      remainder = (remainder & 0x8000) ? (remainder << 1) ^ 0x3000 : remainder << 1;
    }
  }
  return (remainder >> 12) & 0xF;
}

// Reset the sensor and read its factory calibration (PROM), checking the CRC.
bool baroConnect() {
  if (!baroCommand(0x1E)) return false;
  delay(5);
  for (uint8_t i = 0; i < 8; i++) {
    uint8_t data[2];
    if (!baroRead(0xA0 + 2 * i, data, 2)) return false;
    baroProm[i] = (uint16_t(data[0]) << 8) | data[1];
  }
  for (uint8_t i = 1; i <= 6; i++) {
    if (baroProm[i] == 0 || baroProm[i] == 0xFFFF) return false;
  }
  return baroCrc4() == (baroProm[7] & 0xF);
}

bool baroConversion(uint8_t cmd, uint32_t &result) {
  if (!baroCommand(cmd)) return false;
  delay(10);  // OSR 4096 takes up to 9.04 ms
  uint8_t data[3];
  if (!baroRead(0x00, data, 3)) return false;
  result = (uint32_t(data[0]) << 16) | (uint32_t(data[1]) << 8) | data[2];
  return result != 0 && result != 0xFFFFFF;
}

// One pressure (Pa) and temperature (C) reading; about 20 ms.
bool readBarometer(float &pressurePa, float &temperatureC) {
  uint32_t d1, d2;
  if (!baroConversion(0x48, d1) || !baroConversion(0x58, d2)) return false;

  const double dt = double(d2) - double(baroProm[5]) * 256.0;
  double temp = 2000.0 + dt * baroProm[6] / 8388608.0;
  double off = double(baroProm[2]) * (BARO_IS_MS5611 ? 65536.0 : 131072.0)
             + dt * baroProm[4] / (BARO_IS_MS5611 ? 128.0 : 64.0);
  double sens = double(baroProm[1]) * (BARO_IS_MS5611 ? 32768.0 : 65536.0)
              + dt * baroProm[3] / (BARO_IS_MS5611 ? 256.0 : 128.0);
  if (temp < 2000.0) {
    const double delta = (temp - 2000.0) * (temp - 2000.0);
    double off2 = delta * (BARO_IS_MS5611 ? 2.5 : 61.0 / 16.0);
    double sens2 = delta * (BARO_IS_MS5611 ? 1.25 : 2.0);
    if (temp < -1500.0) {
      const double cold = (temp + 1500.0) * (temp + 1500.0);
      off2 += cold * (BARO_IS_MS5611 ? 7.0 : 15.0);
      sens2 += cold * (BARO_IS_MS5611 ? 5.5 : 8.0);
    }
    temp -= dt * dt / 2147483648.0;
    off -= off2;
    sens -= sens2;
  }
  pressurePa = float((double(d1) * sens / 2097152.0 - off) / 32768.0);
  temperatureC = float(temp / 100.0);
  return true;
}

void readPressureTelemetry(YsPayload &data) {
  data.pressurePa = 0;
  data.pressureAltM = 0;
  data.verticalSpeedCms = 0;
  data.pressureTempCentiC = 0;

  if (!pressureReady) return;

  float pressurePa, temperatureC;
  if (!readBarometer(pressurePa, temperatureC)) return;
  if (pressurePa < PRESSURE_ACCEPT_MIN_PA || pressurePa > PRESSURE_ACCEPT_MAX_PA) return;

  float altitudeM = ysPressureAltitudeMeters(pressurePa);
  uint32_t sampleMs = millis();
  float verticalSpeedCms = 0.0f;
  if (lastPressureSampleMs != 0) {
    uint32_t elapsedMs = sampleMs - lastPressureSampleMs;
    if (elapsedMs > 0) {
      verticalSpeedCms = (altitudeM - lastPressureAltitudeM) * 100000.0f / elapsedMs;
    }
  }

  lastPressureAltitudeM = altitudeM;
  lastPressureSampleMs = sampleMs;
  data.pressurePa = static_cast<uint32_t>(lroundf(pressurePa));
  data.pressureAltM = static_cast<int32_t>(lroundf(altitudeM));
  data.verticalSpeedCms = clampInt16(verticalSpeedCms);
  data.pressureTempCentiC = clampInt16(temperatureC * 100.0f);
  data.flags |= YS_FLAG_PRESSURE_VALID;
  if (pressurePa < PRESSURE_RATED_MIN_PA) data.flags |= YS_FLAG_PRESSURE_BEYOND_SPEC;
}

bool tryPressureSensorAddress(uint8_t addr) {
  pressureAddress = addr;
  if (baroConnect()) return true;

  Serial.print("No barometer at 0x");
  Serial.println(addr, HEX);
  pressureAddress = 0;
  return false;
}

void initPressureSensor() {
  pressureReady = tryPressureSensorAddress(0x76) || tryPressureSensorAddress(0x77);
  if (!pressureReady) {
    Serial.println("Pressure sensor not found at 0x76 or 0x77; pressure telemetry disabled");
    return;
  }

  Serial.print(BARO_IS_MS5611 ? "MS5611" : "MS5607");
  Serial.print(" pressure sensor ready at 0x");
  Serial.println(pressureAddress, HEX);
}

// ---------------- SD logging ----------------
void printTelemetryCsv(Print &out, const YsPayload &data) {
  float lat = data.lat / 10000000.0f;
  float lon = data.lon / 10000000.0f;
  float heading = data.heading / 10.0f;
  float gps_alt_ft = data.gpsAltM * 3.28084f;
  float speed_mps = data.speedCms / 100.0f;
  float speed_mph = speed_mps * 2.23694f;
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
  out.print(data.txCount);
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
  out.print(data.flags);
  out.print(",");
  out.print(millis() / 1000UL);
  out.println();
}

void logAirborneTelemetry(const YsPayload &data) {
  if (!sdReady) return;

  File logFile = SD.open(AIRBORNE_LOG_FILE, FILE_WRITE);
  if (!logFile) {
    sdReady = false;  // retried every SD_RETRY_MS
    Serial.println("Airborne SD log open failed");
    return;
  }

  printTelemetryCsv(logFile, data);
  logFile.close();
}

// One line per cutdown event, for the post-flight record:
// uptime_s,packet,event,sequence
void logEvent(const char *event, uint32_t sequence) {
  Serial.print("EVENT,");
  Serial.print(event);
  Serial.print(",");
  Serial.println(sequence);
  if (!sdReady) return;

  File f = SD.open(EVENT_LOG_FILE, FILE_WRITE);
  if (!f) return;
  f.print(millis() / 1000UL);
  f.print(",");
  f.print(txPacketCount);
  f.print(",");
  f.print(event);
  f.print(",");
  f.println(sequence);
  f.close();
}

void initAirborneLog() {
  lastSdAttemptMs = millis();
  pinMode(SD_CS, OUTPUT);
  digitalWrite(SD_CS, HIGH);

  sdReady = SD.begin(SD_CS);
  if (!sdReady) {
    Serial.println("Airborne SD not found; will retry");
    return;
  }

  if (!SD.exists(AIRBORNE_LOG_FILE)) {
    File logFile = SD.open(AIRBORNE_LOG_FILE, FILE_WRITE);
    if (logFile) {
      logFile.println("lat,lon,gps_alt_m,gps_alt_ft,ground_speed_mps,ground_speed_mph,vertical_speed_mps,vertical_speed_fpm,heading_deg,pressure_pa,pressure_hpa,pressure_inhg,pressure_alt_m,pressure_alt_ft,pressure_temp_c,pressure_temp_f,packet,date_utc,time_utc,fix_type,sats,gps_valid,pressure_valid,flags,uptime_s");
      logFile.close();
    }
  }

  Serial.println("Airborne SD logging ready");
}

void retrySdIfNeeded() {
  if (sdReady || ackRepeatsRemaining > 0) return;
  if (millis() - lastSdAttemptMs < SD_RETRY_MS) return;
  SD.end();
  initAirborneLog();
}

// ---------------- GPS ----------------
void configureGps() {
  gps.setI2COutput(COM_TYPE_UBX);

  // Apply this on every boot/recovery instead of saving it to GPS flash.
  // That guarantees the flight-safe model even if another tool changes the
  // receiver configuration, without adding unnecessary flash write cycles.
  if (!gps.setDynamicModel(GPS_DYNAMIC_MODEL)) {
    Serial.println("GPS airborne dynamic-model setup failed");
    return;
  }

  if (gps.getDynamicModel() != GPS_DYNAMIC_MODEL) {
    Serial.println("GPS airborne dynamic-model verification failed");
    return;
  }

  Serial.println("GPS dynamic model: AIRBORNE2g (50 km envelope)");
}

bool startGps() {
  lastGpsAttemptMs = millis();
  if (!gps.begin()) return false;
  Watchdog.reset();
  configureGps();
  return true;
}

void retryGpsIfNeeded() {
  if (gpsReady || ackRepeatsRemaining > 0) return;
  if (millis() - lastGpsAttemptMs < GPS_RETRY_MS) return;
  gpsReady = startGps();
  Serial.println(gpsReady ? "GPS found" : "GPS still not found");
}

void recoverGpsIfNeeded(bool freshGps, uint8_t gpsSecond) {
  bool gpsClockRunning = (gpsSecond != lastGpsSecond);
  lastGpsSecond = gpsSecond;

  if (freshGps || gpsClockRunning) {
    consecutiveGpsMisses = 0;
    return;
  }

  if (consecutiveGpsMisses < 255) consecutiveGpsMisses++;
  if (consecutiveGpsMisses < 5) return;

  Serial.println("GPS stale; attempting GPS recovery");
  if (startGps()) {
    Serial.println("GPS recovery succeeded");
  } else {
    Serial.println("GPS recovery failed");
  }
  consecutiveGpsMisses = 0;
}

// ---------------- LoRa ----------------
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
  consecutiveTxTimeouts = 0;
  return true;
}

void retryLoRaIfNeeded() {
  if (loraReady) return;
  if (millis() - lastLoraAttemptMs < LORA_RETRY_MS) return;
  loraReady = startLoRa();
  Serial.println(loraReady ? "LoRa ready" : "LoRa init failed; will retry");
}

// Sends one packet: waits for a clear channel, then for the end of the
// transmission. Returns false if either times out. Repeated transmit
// timeouts mean the radio has stopped answering, so it is restarted.
bool radioSend(const void *packet, uint8_t len) {
  Watchdog.reset();
  if (!rf95.send(reinterpret_cast<const uint8_t *>(packet), len)) {
    txFailCount++;
    return false;  // channel stayed busy
  }
  if (rf95.waitPacketSent(YS_TX_DONE_TIMEOUT_MS)) {
    consecutiveTxTimeouts = 0;
    return true;
  }
  txFailCount++;
  rf95.setModeIdle();
  if (++consecutiveTxTimeouts >= TX_TIMEOUTS_BEFORE_RESET) {
    Serial.println("LoRa stopped finishing transmissions; restarting it");
    loraReady = false;
    lastLoraAttemptMs = millis() - LORA_RETRY_MS;
  }
  return false;
}

// ---------------- Cutdown path ----------------
bool parseIcarusAckLine(const char *line, uint32_t &sequence, uint32_t &acceptedCount) {
  const char prefix[] = "ICARUS,ACK,";
  const char middle[] = ",accepted,";
  if (strncmp(line, prefix, sizeof(prefix) - 1) != 0) return false;

  char *end = nullptr;
  unsigned long parsedSequence = strtoul(line + sizeof(prefix) - 1, &end, 10);
  if (end == line + sizeof(prefix) - 1) return false;
  if (strncmp(end, middle, sizeof(middle) - 1) != 0) return false;

  char *countEnd = nullptr;
  unsigned long parsedCount = strtoul(end + sizeof(middle) - 1, &countEnd, 10);
  if (countEnd == end + sizeof(middle) - 1 || *countEnd != '\0') return false;

  sequence = static_cast<uint32_t>(parsedSequence);
  acceptedCount = static_cast<uint32_t>(parsedCount);
  return sequence != 0;
}

void queueIcarusAck(uint8_t repeats) {
  if (confirmedSequence == 0) return;
  if (ackRepeatsRemaining < repeats) ackRepeatsRemaining = repeats;
  nextAckTxMs = millis();
}

void processSherpaLine(const char *line) {
  Serial.print("SHERPA UART RX: ");
  Serial.println(line);

  uint32_t sequence = 0;
  uint32_t acceptedCount = 0;
  if (!parseIcarusAckLine(line, sequence, acceptedCount)) return;

  if (sequence == confirmedSequence) {
    // SHERPA re-reports the ack each time it sees a repeat of this cutdown.
    queueIcarusAck(1);
    return;
  }
  confirmedSequence = sequence;
  confirmedAcceptedCount = acceptedCount;
  cutdownConfirmed = true;
  logEvent("ICARUS_ACK", sequence);
  queueIcarusAck(ACK_BURST_COUNT);
}

void pollSherpaUart() {
  while (SHERPA_SERIAL.available()) {
    char ch = static_cast<char>(SHERPA_SERIAL.read());
    if (ch == '\r') continue;
    if (ch == '\n') {
      sherpaLine[sherpaLineLen] = '\0';
      if (sherpaLineLen > 0) processSherpaLine(sherpaLine);
      sherpaLineLen = 0;
      continue;
    }

    if (sherpaLineLen < sizeof(sherpaLine) - 1) {
      sherpaLine[sherpaLineLen++] = ch;
    } else {
      sherpaLineLen = 0;
      Serial.println("SHERPA UART line too long");
    }
  }
}

void serviceIcarusAckTx() {
  if (!loraReady || ackRepeatsRemaining == 0) return;
  if (!timeReached(millis(), nextAckTxMs)) return;

  YsAck ack;
  ack.magic = YS_ACK_MAGIC;
  ack.version = YS_ACK_VERSION;
  ack.ackType = YS_ACK_ICARUS_CUTDOWN;
  ack.flightId = ysPairing.flightId;
  ack.sequence = confirmedSequence;
  ack.acceptedCount = confirmedAcceptedCount;
  ack.tag = ysTag(ysPairing.key, &ack, sizeof(ack));

  bool sent = radioSend(&ack, sizeof(ack));
  ackRepeatsRemaining--;
  // Space the next copy from the end of this transmission, not its start.
  nextAckTxMs = millis() + ACK_BURST_INTERVAL_MS;
  if (sent) acksSent++;

  Serial.print("ICARUS ack ");
  Serial.print(sent ? "sent" : "NOT sent (channel busy)");
  Serial.print(": seq=");
  Serial.print(ack.sequence);
  Serial.print(" remaining=");
  Serial.println(ackRepeatsRemaining);
}

void forwardCutdownToSherpa(uint32_t sequence) {
  SHERPA_SERIAL.print("SHERPA,CUTDOWN,");
  SHERPA_SERIAL.println(sequence);

  Serial.print("Command forwarded to SHERPA: CUTDOWN seq=");
  Serial.println(sequence);
}

void handleCutdown(const YsCommand &command) {
  // Forward every copy: if one UART line is lost, the next copy gets
  // through. SHERPA ignores sequences it has already forwarded to ICARUS.
  forwardCutdownToSherpa(command.sequence);
  if (command.sequence != lastCutdownSequence) {
    lastCutdownSequence = command.sequence;
    cutdownCount++;
    cutdownForwarded = true;
    logEvent("CUTDOWN_RX", command.sequence);
  }
  // The ground is still repeating, so it hasn't heard our ack: answer now,
  // while it listens between repeats.
  if (command.sequence == confirmedSequence) queueIcarusAck(1);
}

void pollGroundCommand() {
  if (!rf95.available()) return;

  uint8_t buf[RH_RF95_MAX_MESSAGE_LEN];
  uint8_t len = sizeof(buf);
  if (!rf95.recv(buf, &len)) return;
  if (len != sizeof(YsCommand)) return;

  YsCommand command;
  memcpy(&command, buf, sizeof(command));
  if (command.magic != YS_COMMAND_MAGIC || command.version != YS_COMMAND_VERSION) return;

  if (command.command == YS_COMMAND_PING) {
    if (command.tag != ysTag(YS_UNPAIRED_KEY, &command, sizeof(command))) return;
    pingCount++;
    lastPingSequence = command.sequence;
    lastPingRssi = rf95.lastRssi();
    Serial.print("STATUS,PING_RX,");
    Serial.print(command.sequence);
    Serial.print(",rssi,");
    Serial.println(lastPingRssi);
    return;
  }

  if (command.command != YS_COMMAND_CUTDOWN) return;
  if (command.flightId != ysPairing.flightId ||
      command.tag != ysTag(ysPairing.key, &command, sizeof(command))) {
    // Another flight's ground station, or a ground station with a different
    // pairing. Never acted on.
    rejectedCommands++;
    Serial.print("STATUS,COMMAND_REJECTED,flight,");
    Serial.print(command.flightId);
    Serial.print(",seq,");
    Serial.println(command.sequence);
    return;
  }
  handleCutdown(command);
}

// ---------------- Telemetry ----------------
void buildTelemetry(YsPayload &data, bool &freshGps) {
  memset(&data, 0, sizeof(data));
  data.magic = YS_PAYLOAD_MAGIC;
  data.version = YS_PAYLOAD_VERSION;
  data.flightId = ysPairing.flightId;
  data.txCount = txPacketCount + 1;
  freshGps = false;

  if (gpsReady) {
    freshGps = gps.getPVT(250);
    Watchdog.reset();
    uint8_t fixType = gps.getFixType();
    bool gpsValid = (fixType >= 3);
    if (gpsValid) {
      data.flags |= YS_FLAG_GPS_VALID;
      data.lat = gps.getLatitude();
      data.lon = gps.getLongitude();
      data.gpsAltM = gps.getAltitudeMSL() / 1000;      // mm -> m above mean sea level
      data.speedCms = gps.getGroundSpeed() / 10;       // mm/s -> cm/s
      data.heading = gps.getHeading() / 10000;         // deg * 1e-5 -> tenths deg
    }
    data.year = gps.getYear();
    data.month = gps.getMonth();
    data.day = gps.getDay();
    data.hour = gps.getHour();
    data.minute = gps.getMinute();
    data.second = gps.getSecond();
    data.fixType = fixType;
    data.sats = gps.getSIV();
  } else {
    data.flags |= YS_FLAG_GPS_MISSING;
  }

  readPressureTelemetry(data);

  if (watchdogReset) data.flags |= YS_FLAG_WATCHDOG_RESET;
  if (!sdReady) data.flags |= YS_FLAG_SD_OFF;
  if (cutdownForwarded) data.flags |= YS_FLAG_CUTDOWN_FORWARDED;
  if (cutdownConfirmed) data.flags |= YS_FLAG_CUTDOWN_CONFIRMED;
  data.tag = ysTag(ysPairing.key, &data, sizeof(data));
}

void sendTelemetry() {
  bool freshGps = false;
  buildTelemetry(txData, freshGps);
  if (gpsReady) recoverGpsIfNeeded(freshGps, txData.second);

  lastSend = millis();
  if (!radioSend(&txData, sizeof(txData))) {
    Serial.println("Telemetry not sent (channel busy or radio timeout); retrying in 1 s");
    lastSend = millis() - TELEMETRY_INTERVAL_MS + 1000;
    return;
  }
  txPacketCount++;
  logAirborneTelemetry(txData);

  Serial.print("Sent #");
  Serial.print(txData.txCount);
  Serial.print(" flight ");
  Serial.print(txData.flightId);
  Serial.print(" | Alt: ");
  Serial.print(txData.gpsAltM);
  Serial.print(" m | Speed: ");
  Serial.print(txData.speedCms);
  Serial.print(" cm/s | Heading: ");
  Serial.print(txData.heading / 10.0);
  Serial.print(" deg | Pressure: ");
  Serial.print(txData.pressurePa);
  Serial.print(" Pa | Pressure altitude: ");
  Serial.print(txData.pressureAltM);
  Serial.print(" m | Vertical speed: ");
  Serial.print(txData.verticalSpeedCms / 100.0f);
  Serial.print(" m/s | Fix: ");
  Serial.print(txData.fixType);
  Serial.print(" | Sats: ");
  Serial.print(txData.sats);
  Serial.print(" | UTC: ");
  Serial.print(txData.year);
  Serial.print("-");
  print2Digits(Serial, txData.month);
  Serial.print("-");
  print2Digits(Serial, txData.day);
  Serial.print(" ");
  print2Digits(Serial, txData.hour);
  Serial.print(":");
  print2Digits(Serial, txData.minute);
  Serial.print(":");
  print2Digits(Serial, txData.second);
  Serial.print(" | flags 0x");
  Serial.print(txData.flags, HEX);
  Serial.print(" | GPS fresh: ");
  Serial.println(freshGps ? "yes" : "no");
}

// ---------------- USB board-test commands ----------------
// One line per command, one reply line each (used by the ASCEND Board Test
// app and the Ground Station app). These never transmit a cutdown.
//   INFO      -> INFO role=airborne fw=... clock=crystal|crystalless board_test flight=.. fp=..
//   STATUS    -> counters and the state of each part
//   GPS       -> live fix type and satellites
//   SELFTEST  -> re-checks GPS, pressure sensor, LoRa chip and SD write/read
//   SEND      -> transmit a telemetry packet now
//   PAIR / SETPAIR,... -> see yellowstone_pairing.h

const char *clockSource() {
#ifdef CRYSTALLESS
  return "crystalless";
#else
  return "crystal";
#endif
}

const char *resetCauseName() {
  if (resetCause & 0x20) return "watchdog";
  if (resetCause & 0x40) return "software";
  if (resetCause & 0x10) return "reset_pin";
  if (resetCause & 0x06) return "brownout";
  if (resetCause & 0x01) return "power_on";
  return "unknown";
}

bool loraChipAnswers() {
  return rf95.spiRead(0x42) == 0x12;  // RFM95 (SX1276) version register
}

const char *sdSelfTest() {
  SD.end();
  initAirborneLog();
  if (!sdReady) return "NOCARD";

  char testFile[] = "BTEST.TXT";
  SD.remove(testFile);
  File f = SD.open(testFile, FILE_WRITE);
  if (!f) return "WRITE";
  char token[16];
  snprintf(token, sizeof(token), "YS%lu", static_cast<unsigned long>(millis()));
  f.print(token);
  f.close();

  f = SD.open(testFile, FILE_READ);
  if (!f) return "READ";
  char back[16] = {0};
  f.read(back, sizeof(back) - 1);
  f.close();
  SD.remove(testFile);
  return strcmp(back, token) == 0 ? "OK" : "READ";
}

void printGpsState(Print &out) {
  out.print(" gps=");
  out.print(gpsReady ? "OK" : "NONE");
  out.print(" fix=");
  out.print(gpsReady ? gps.getFixType() : 0);
  out.print(" sats=");
  out.print(gpsReady ? gps.getSIV() : 0);
}

void runSelfTest() {
  if (!gpsReady) gpsReady = startGps();
  Watchdog.reset();
  if (!pressureReady) initPressureSensor();
  if (!loraReady) loraReady = startLoRa();

  float pressurePa = 0.0f;
  float temperatureC = 0.0f;
  bool pressureRead = false;
  if (pressureReady) pressureRead = readBarometer(pressurePa, temperatureC);

  Watchdog.reset();
  const char *sd = sdSelfTest();
  Watchdog.reset();
  bool lora = loraReady && loraChipAnswers();

  Serial.print("SELFTEST");
  printGpsState(Serial);
  Serial.print(" baro=");
  Serial.print(!pressureReady ? "NONE" : (pressureRead ? "OK" : "NOREAD"));
  Serial.print(" addr=0x");
  Serial.print(pressureAddress, HEX);
  Serial.print(" pa=");
  Serial.print(static_cast<long>(lroundf(pressurePa)));
  Serial.print(" tc=");
  Serial.print(static_cast<long>(lroundf(temperatureC * 100.0f)));
  Serial.print(" lora=");
  Serial.print(lora ? "OK" : "FAIL");
  Serial.print(" sd=");
  Serial.print(sd);
  Serial.print(" clock=");
  Serial.println(clockSource());
}

void processUsbCommand(const char *line) {
  if (ysHandlePairCommand(line)) return;

  if (strcmp(line, "INFO") == 0) {
    Serial.print("INFO role=airborne fw=");
    Serial.print(FIRMWARE_ID);
    Serial.print(" clock=");
    Serial.print(clockSource());
    Serial.print(" board_test ");
    ysPrintPairing(Serial);
    Serial.println();
  } else if (strcmp(line, "STATUS") == 0) {
    Serial.print("STATUS tx=");
    Serial.print(txPacketCount);
    Serial.print(" txfail=");
    Serial.print(txFailCount);
    Serial.print(" pings=");
    Serial.print(pingCount);
    Serial.print(" lastping=");
    Serial.print(lastPingSequence);
    Serial.print(" pingrssi=");
    Serial.print(lastPingRssi);
    Serial.print(" cutdowns=");
    Serial.print(cutdownCount);
    Serial.print(" confirmed=");
    Serial.print(confirmedSequence);
    Serial.print(" acks=");
    Serial.print(acksSent);
    Serial.print(" rejected=");
    Serial.print(rejectedCommands);
    Serial.print(" gps=");
    Serial.print(gpsReady ? "OK" : "NONE");
    Serial.print(" baro=");
    Serial.print(pressureReady ? "OK" : "NONE");
    Serial.print(" lora=");
    Serial.print(loraReady ? "OK" : "FAIL");
    Serial.print(" sd=");
    Serial.print(sdReady ? "OK" : "NONE");
    Serial.print(" reset=");
    Serial.print(resetCauseName());
    Serial.print(" uptime=");
    Serial.print(millis() / 1000UL);
    Serial.print(" ");
    ysPrintPairing(Serial);
    // running=1: the board is sending telemetry (it no longer needs the GPS).
    Serial.print(" running=");
    Serial.println(loraReady ? "1" : "0");
  } else if (strcmp(line, "GPS") == 0) {
    Serial.print("GPS");
    printGpsState(Serial);
    Serial.println();
  } else if (strcmp(line, "SELFTEST") == 0) {
    runSelfTest();
  } else if (strcmp(line, "SEND") == 0) {
    if (loraReady) {
      lastSend = millis() - TELEMETRY_INTERVAL_MS;
      Serial.println("SEND,OK");
    } else {
      Serial.println("SEND,NOT_RUNNING");
    }
  } else {
    Serial.print("STATUS,UNKNOWN_COMMAND,");
    Serial.println(line);
  }
}

void readUsbCommands() {
  while (Serial.available()) {
    char ch = static_cast<char>(Serial.read());
    if (ch == '\r') continue;
    if (ch == '\n') {
      usbLine[usbLineLen] = '\0';
      if (usbLineLen > 0) processUsbCommand(usbLine);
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

// ---------------- Setup ----------------
void setup() {
  resetCause = Watchdog.resetCause();
  watchdogReset = (resetCause & 0x20) != 0;
  Watchdog.enable(WATCHDOG_MS);

  Serial.begin(115200);
  SHERPA_SERIAL.begin(SHERPA_BAUD);
  ysLoadPairing();

  pinMode(RFM95_CS, OUTPUT);
  digitalWrite(RFM95_CS, HIGH);
  initAirborneLog();
  Watchdog.reset();

  // A missing GPS no longer silences the board: it sends pressure-only
  // telemetry, listens for cutdown commands and keeps retrying the GPS.
  Wire.begin();
  gpsReady = startGps();
  if (!gpsReady) Serial.println("GPS not found; will retry");
  Watchdog.reset();
  initPressureSensor();

  loraReady = startLoRa();
  Serial.println(loraReady ? "LoRa ready: 500 kHz SF12 (Part 15 DTS)" : "LoRa init failed; will retry");
  if (!ysIsPaired()) {
    Serial.println("WARNING: not paired. Any unpaired YELLOWSTONE ground station can cut this balloon down.");
  }
  if (watchdogReset) logEvent("WATCHDOG_RESET", 0);
  Serial.println("SHERPA UART ready");
}

// ---------------- Loop ----------------
void loop() {
  Watchdog.reset();
  readUsbCommands();
  pollSherpaUart();

  if (loraReady) {
    pollGroundCommand();
    serviceIcarusAckTx();
  } else {
    retryLoRaIfNeeded();
  }

  retryGpsIfNeeded();
  retrySdIfNeeded();

  if (loraReady && millis() - lastSend >= TELEMETRY_INTERVAL_MS) {
    sendTelemetry();
    pollSherpaUart();
  }
}
