// YELLOWSTONE radio protocol, shared by the airborne and ground firmware and
// by the SHERPA -> ICARUS cutdown link.
//
// This file is kept byte-for-byte identical in Airborne_YELLOWSTONE_dev/,
// Ground_YELLOWSTONE_dev/, SHERPA_Cutdown_Bridge/ and ICARUS_Cutdown_Receiver/
// (Arduino can't include files from outside a sketch folder).
// test_yellowstone_ground_station.py checks that the copies match, so edit one
// and copy it over the others.
//
// It has no Arduino dependencies, so the tests also compile it on a computer.
#pragma once

#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

// ---------------- Radio ----------------
// Unlicensed (FCC Part 15.247) operation at 915 MHz: a single-channel system
// must be a digital transmission system with at least 500 kHz of bandwidth.
// LoRa at 500 kHz, SF12, CR 4/8, explicit header, CRC on. Symbols are 8.2 ms,
// so the low-data-rate optimisation is off. A 54-byte telemetry packet takes
// about 0.79 s on air (the old 125 kHz setting took 3.2 s and was not Part 15
// compliant).
//   RegModemConfig1 0x98: BW 500 kHz (0x90) | CR 4/8 (0x08) | explicit header
//   RegModemConfig2 0xC4: SF12 (0xC0) | payload CRC on (0x04)
//   RegModemConfig3 0x04: AGC auto on, LDRO off
#define YS_MODEM_CONFIG_1 0x98
#define YS_MODEM_CONFIG_2 0xC4
#define YS_MODEM_CONFIG_3 0x04
#define YS_FREQUENCY_MHZ 915.0
#define YS_PREAMBLE_SYMBOLS 12
// RadioHead caps PA_BOOST at 20 dBm (100 mW); asking for more changes nothing.
#define YS_TX_POWER_DBM 20
// Listen before talk: wait up to this long for a clear channel before sending.
#define YS_CAD_TIMEOUT_MS 3000
#define YS_TX_DONE_TIMEOUT_MS 3000

// ---------------- Packets ----------------
const uint16_t YS_PAYLOAD_MAGIC = 0x5953;  // "YS"
const uint8_t YS_PAYLOAD_VERSION = 4;
const uint16_t YS_COMMAND_MAGIC = 0x5943;  // "YC"
const uint8_t YS_COMMAND_VERSION = 2;
const uint16_t YS_ACK_MAGIC = 0x5941;      // "YA"
const uint8_t YS_ACK_VERSION = 2;

const uint8_t YS_COMMAND_CUTDOWN = 1;
// A harmless link test (board test app): counted, never forwarded to SHERPA.
// It is tagged with the unpaired key, so it works between any two boards.
const uint8_t YS_COMMAND_PING = 2;
const uint8_t YS_ACK_ICARUS_CUTDOWN = 1;

// Telemetry status flags.
const uint8_t YS_FLAG_GPS_VALID = 0x01;        // 3D fix; position fields valid
const uint8_t YS_FLAG_PRESSURE_VALID = 0x02;
const uint8_t YS_FLAG_WATCHDOG_RESET = 0x04;   // this boot followed a watchdog reset
const uint8_t YS_FLAG_PRESSURE_BEYOND_SPEC = 0x08; // below the MS5611's 10 mbar rating
const uint8_t YS_FLAG_GPS_MISSING = 0x10;      // no GPS module answering on I2C
const uint8_t YS_FLAG_SD_OFF = 0x20;           // airborne SD log not writing
const uint8_t YS_FLAG_CUTDOWN_FORWARDED = 0x40; // a cutdown went to SHERPA this boot
const uint8_t YS_FLAG_CUTDOWN_CONFIRMED = 0x80; // ICARUS acknowledged it this boot

struct YsPayload {
  uint16_t magic;
  uint8_t version;
  uint8_t flags;
  uint8_t flightId;
  uint32_t txCount;          // airborne packet counter since boot (gaps = lost packets)
  int32_t lat;               // degrees * 10^7
  int32_t lon;               // degrees * 10^7
  int32_t gpsAltM;           // meters above mean sea level
  uint16_t speedCms;         // ground speed, cm/s
  uint16_t heading;          // tenths of a degree
  uint32_t pressurePa;       // pascals
  int32_t pressureAltM;      // 1976 Standard Atmosphere pressure altitude, meters
  int16_t verticalSpeedCms;  // pressure-altitude vertical speed, cm/s
  int16_t pressureTempCentiC; // sensor temperature, centi-degrees C
  uint16_t year;
  uint8_t month;
  uint8_t day;
  uint8_t hour;
  uint8_t minute;
  uint8_t second;
  uint8_t fixType;
  uint8_t sats;
  uint32_t tag;              // keyed SipHash of everything above
} __attribute__((packed));

struct YsCommand {
  uint16_t magic;
  uint8_t version;
  uint8_t command;
  uint8_t flightId;
  uint32_t sequence;
  uint32_t tag;
} __attribute__((packed));

struct YsAck {
  uint16_t magic;
  uint8_t version;
  uint8_t ackType;
  uint8_t flightId;
  uint32_t sequence;
  uint32_t acceptedCount;
  uint32_t tag;
} __attribute__((packed));

// ---------------- SHERPA -> ICARUS (ESP-NOW, channel 1) ----------------
// SHERPA and ICARUS have their own pairing (flight ID + key), separate from
// the LoRa pair, so re-pairing the radios never breaks the cutdown chain.
const uint32_t YS_ICARUS_MAGIC = 0x49535543UL;  // "ICUS"
const uint8_t YS_ICARUS_VERSION = 2;
const uint8_t YS_ICARUS_COMMAND_CUTDOWN = 1;
const uint8_t YS_ICARUS_MESSAGE_ACK = 2;

struct YsIcarusCommand {
  uint32_t magic;
  uint8_t version;
  uint8_t command;
  uint8_t flightId;
  uint32_t sequence;
  uint32_t tag;
} __attribute__((packed));

struct YsIcarusAck {
  uint32_t magic;
  uint8_t version;
  uint8_t message;
  uint8_t flightId;
  uint32_t sequence;
  uint32_t acceptedCount;
  uint32_t tag;
} __attribute__((packed));

// ---------------- SipHash-2-4 ----------------
// A keyed hash (a MAC) designed for short messages. Packets carry the low 32
// bits, so another team's ground station (different key) can't cut down this
// balloon, and corrupted or foreign packets are rejected.
static inline uint64_t ysRotl(uint64_t x, int b) {
  return (x << b) | (x >> (64 - b));
}

static inline uint64_t ysLoad64(const uint8_t *p) {
  uint64_t v = 0;
  for (int i = 7; i >= 0; i--) v = (v << 8) | p[i];
  return v;
}

#define YS_SIPROUND                                                     \
  do {                                                                  \
    v0 += v1; v1 = ysRotl(v1, 13); v1 ^= v0; v0 = ysRotl(v0, 32);       \
    v2 += v3; v3 = ysRotl(v3, 16); v3 ^= v2;                            \
    v0 += v3; v3 = ysRotl(v3, 21); v3 ^= v0;                            \
    v2 += v1; v1 = ysRotl(v1, 17); v1 ^= v2; v2 = ysRotl(v2, 32);       \
  } while (0)

static inline uint64_t ysSipHash24(const uint8_t key[16], const uint8_t *msg, size_t len) {
  const uint64_t k0 = ysLoad64(key);
  const uint64_t k1 = ysLoad64(key + 8);
  uint64_t v0 = 0x736f6d6570736575ULL ^ k0;
  uint64_t v1 = 0x646f72616e646f6dULL ^ k1;
  uint64_t v2 = 0x6c7967656e657261ULL ^ k0;
  uint64_t v3 = 0x7465646279746573ULL ^ k1;
  const size_t whole = len - (len % 8);
  for (size_t i = 0; i < whole; i += 8) {
    const uint64_t m = ysLoad64(msg + i);
    v3 ^= m;
    YS_SIPROUND;
    YS_SIPROUND;
    v0 ^= m;
  }
  uint64_t b = static_cast<uint64_t>(len) << 56;
  for (size_t i = 0; i < len % 8; i++) b |= static_cast<uint64_t>(msg[whole + i]) << (8 * i);
  v3 ^= b;
  YS_SIPROUND;
  YS_SIPROUND;
  v0 ^= b;
  v2 ^= 0xff;
  YS_SIPROUND;
  YS_SIPROUND;
  YS_SIPROUND;
  YS_SIPROUND;
  return v0 ^ v1 ^ v2 ^ v3;
}

// The tag covers every byte before the packet's trailing 32-bit tag field.
static inline uint32_t ysTag(const uint8_t key[16], const void *packet, size_t packetSize) {
  return static_cast<uint32_t>(
      ysSipHash24(key, static_cast<const uint8_t *>(packet), packetSize - sizeof(uint32_t)));
}

// ---------------- Pairing ----------------
// A ground and an airborne board fly together when they share a flight ID
// (1-254) and a 128-bit key. Unpaired boards use flight ID 0 and an all-zero
// key, so any two unpaired boards still work together on the bench.
const uint8_t YS_UNPAIRED_FLIGHT_ID = 0;

struct YsPairing {
  uint8_t flightId;
  uint8_t key[16];
};

// Identifies a pairing without revealing the key: both boards of a pair show
// the same 8 hex digits.
static inline uint32_t ysFingerprint(const YsPairing &pairing) {
  uint8_t msg[5] = {'Y', 'S', 'F', 'P', pairing.flightId};
  return static_cast<uint32_t>(ysSipHash24(pairing.key, msg, sizeof(msg)));
}

static inline int ysHexNibble(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

// Parses "SETPAIR,<id>,<32 hex digits>" (or "SETPAIR,0" to unpair).
// Returns nullptr on success, else a short error code.
static inline const char *ysParseSetPair(const char *line, YsPairing &out) {
  const char prefix[] = "SETPAIR,";
  if (strncmp(line, prefix, sizeof(prefix) - 1) != 0) return "FORMAT";
  const char *p = line + sizeof(prefix) - 1;
  unsigned id = 0;
  int digits = 0;
  while (*p >= '0' && *p <= '9' && digits < 4) {
    id = id * 10 + static_cast<unsigned>(*p - '0');
    p++;
    digits++;
  }
  if (digits == 0 || id > 254) return "ID";
  memset(&out, 0, sizeof(out));
  out.flightId = static_cast<uint8_t>(id);
  if (id == YS_UNPAIRED_FLIGHT_ID) return *p == '\0' ? nullptr : "FORMAT";
  if (*p != ',') return "FORMAT";
  p++;
  bool anyNonZero = false;
  for (int i = 0; i < 16; i++) {
    const int hi = ysHexNibble(p[2 * i]);
    const int lo = hi < 0 ? -1 : ysHexNibble(p[2 * i + 1]);
    if (hi < 0 || lo < 0) return "KEY";
    out.key[i] = static_cast<uint8_t>((hi << 4) | lo);
    if (out.key[i]) anyNonZero = true;
  }
  if (p[32] != '\0') return "KEY";
  if (!anyNonZero) return "KEY";
  return nullptr;
}

// ---------------- Pressure altitude ----------------
// 1976 Standard Atmosphere, inverted from sea level to 47 km (and isothermal
// above that), so a burst at 33-40 km still reads correctly. The layers are
// defined in geopotential height; the result is converted to geometric height
// so it compares directly with GPS altitude (they differ by 140 m at 30 km).
static inline float ysGeopotentialAltitudeMeters(float pressurePa) {
  const float P0 = 101325.0f;
  const float P11 = 22632.06f;
  const float P20 = 5474.889f;
  const float P32 = 868.0187f;
  const float P47 = 110.9063f;
  const float G_OVER_R = 0.03416319f;  // g0 * M / R, kelvin per meter

  if (pressurePa >= P11) {  // troposphere, -6.5 K/km
    return 44330.77f * (1.0f - powf(pressurePa / P0, 0.1902632f));
  }
  if (pressurePa >= P20) {  // tropopause, isothermal 216.65 K
    return 11000.0f - (216.65f / G_OVER_R) * logf(pressurePa / P11);
  }
  if (pressurePa >= P32) {  // +1.0 K/km
    return 20000.0f + (216.65f / 0.001f) *
        (powf(pressurePa / P20, -0.001f / G_OVER_R) - 1.0f);
  }
  if (pressurePa >= P47) {  // +2.8 K/km
    return 32000.0f + (228.65f / 0.0028f) *
        (powf(pressurePa / P32, -0.0028f / G_OVER_R) - 1.0f);
  }
  if (pressurePa <= 1.0f) pressurePa = 1.0f;
  return 47000.0f - (270.65f / G_OVER_R) * logf(pressurePa / P47);  // isothermal 270.65 K
}

static inline float ysPressureAltitudeMeters(float pressurePa) {
  const float EARTH_RADIUS_M = 6356766.0f;
  const float h = ysGeopotentialAltitudeMeters(pressurePa);
  return EARTH_RADIUS_M * h / (EARTH_RADIUS_M - h);
}
