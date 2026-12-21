// Pairing: flight ID + key, kept in the SAMD21's flash (YELLOWSTONE) or the
// ESP32's NVS (SHERPA, ICARUS).
//
// Kept byte-for-byte identical in all four sketch folders (the tests check
// this).
//
// USB commands (one reply line each):
//   PAIR                      -> PAIR flight=<id> fp=<8 hex>
//   SETPAIR,<id>,<32 hex>     -> PAIR,OK flight=<id> fp=<8 hex>   (or PAIR,ERROR,<why>)
//   SETPAIR,0                 -> unpair (flight 0, the shared bench key)
// The key is never printed. Both boards of a pair show the same fp.
//
// On YELLOWSTONE (SAMD21), uploading new firmware erases the flash page that
// holds the pairing, so pair both boards again after every firmware update
// (the Ground Station app's Pair Boards does this). SHERPA and ICARUS keep
// their pairing in NVS, which a normal firmware upload leaves alone.
#pragma once

#include <Arduino.h>
#if defined(ARDUINO_ARCH_ESP32)
#include <Preferences.h>
#else
#include <FlashStorage.h>
#endif
#include "yellowstone_protocol.h"

struct YsStoredPairing {
  uint32_t magic;
  YsPairing pairing;
  uint32_t check;
} __attribute__((packed));

const uint32_t YS_PAIRING_STORE_MAGIC = 0x52505359UL;  // "YSPR"
static const uint8_t YS_UNPAIRED_KEY[16] = {0};

#if defined(ARDUINO_ARCH_ESP32)
YsStoredPairing ysReadStoredPairing() {
  YsStoredPairing stored;
  memset(&stored, 0, sizeof(stored));
  Preferences prefs;
  if (prefs.begin("yspair", true)) {
    prefs.getBytes("pair", &stored, sizeof(stored));
    prefs.end();
  }
  return stored;
}

void ysWriteStoredPairing(const YsStoredPairing &stored) {
  Preferences prefs;
  if (prefs.begin("yspair", false)) {
    prefs.putBytes("pair", &stored, sizeof(stored));
    prefs.end();
  }
}
#else
FlashStorage(ysPairingStore, YsStoredPairing);

YsStoredPairing ysReadStoredPairing() {
  return ysPairingStore.read();
}

void ysWriteStoredPairing(const YsStoredPairing &stored) {
  ysPairingStore.write(stored);
}
#endif

YsPairing ysPairing;  // the pairing in use

uint32_t ysStoredCheck(const YsStoredPairing &stored) {
  return ysTag(YS_UNPAIRED_KEY, &stored, sizeof(stored));
}

void ysLoadPairing() {
  YsStoredPairing stored = ysReadStoredPairing();
  memset(&ysPairing, 0, sizeof(ysPairing));
  if (stored.magic == YS_PAIRING_STORE_MAGIC &&
      stored.check == ysStoredCheck(stored) &&
      stored.pairing.flightId <= 254) {
    ysPairing = stored.pairing;
  }
}

bool ysIsPaired() {
  return ysPairing.flightId != YS_UNPAIRED_FLIGHT_ID;
}

void ysPrintHex32(Print &out, uint32_t value) {
  for (int shift = 28; shift >= 0; shift -= 4) {
    out.print("0123456789abcdef"[(value >> shift) & 0xF]);
  }
}

void ysPrintPairing(Print &out) {
  out.print("flight=");
  out.print(ysPairing.flightId);
  out.print(" fp=");
  ysPrintHex32(out, ysFingerprint(ysPairing));
}

// Handles PAIR and SETPAIR lines; returns false for any other line.
bool ysHandlePairCommand(const char *line) {
  if (strcmp(line, "PAIR") == 0) {
    Serial.print("PAIR ");
    ysPrintPairing(Serial);
    Serial.println();
    return true;
  }
  if (strncmp(line, "SETPAIR", 7) != 0) return false;

  YsPairing wanted;
  const char *error = ysParseSetPair(line, wanted);
  if (error) {
    Serial.print("PAIR,ERROR,");
    Serial.println(error);
    return true;
  }

  YsStoredPairing stored;
  stored.magic = YS_PAIRING_STORE_MAGIC;
  stored.pairing = wanted;
  stored.check = ysStoredCheck(stored);
  ysWriteStoredPairing(stored);
  ysLoadPairing();
  if (memcmp(&ysPairing, &wanted, sizeof(wanted)) != 0) {
    Serial.println("PAIR,ERROR,FLASH");
    return true;
  }
  Serial.print("PAIR,OK ");
  ysPrintPairing(Serial);
  Serial.println();
  return true;
}
