// Native checks for yellowstone_protocol.h (run by test_yellowstone_ground_station.py).
#include <stdio.h>
#include <math.h>
#include "../Airborne_YELLOWSTONE_dev/yellowstone_protocol.h"

static int failures = 0;
#define CHECK(cond, ...) do { if (!(cond)) { printf("FAIL: " __VA_ARGS__); printf("\n"); failures++; } } while (0)

int main() {
  // Packet sizes are part of the over-the-air format.
  CHECK(sizeof(YsPayload) == 50, "payload size %zu", sizeof(YsPayload));
  CHECK(sizeof(YsCommand) == 13, "command size %zu", sizeof(YsCommand));
  CHECK(sizeof(YsAck) == 17, "ack size %zu", sizeof(YsAck));
  CHECK(sizeof(YsIcarusCommand) == 15, "icarus command size %zu", sizeof(YsIcarusCommand));
  CHECK(sizeof(YsIcarusAck) == 19, "icarus ack size %zu", sizeof(YsIcarusAck));

  // SipHash-2-4 reference vector (Aumasson & Bernstein, 15-byte message).
  uint8_t key[16], msg[15];
  for (int i = 0; i < 16; i++) key[i] = (uint8_t)i;
  for (int i = 0; i < 15; i++) msg[i] = (uint8_t)i;
  uint64_t h = ysSipHash24(key, msg, 15);
  CHECK(h == 0xa129ca6149be45e5ULL, "siphash 15 bytes = %016llx", (unsigned long long)h);
  h = ysSipHash24(key, msg, 0);
  CHECK(h == 0x726fdb47dd0e0e31ULL, "siphash empty = %016llx", (unsigned long long)h);
  h = ysSipHash24(key, msg, 8);
  CHECK(h == 0x93f5f5799a932462ULL, "siphash 8 bytes = %016llx", (unsigned long long)h);

  // A different key or flight ID changes the tag.
  YsCommand c = {YS_COMMAND_MAGIC, YS_COMMAND_VERSION, YS_COMMAND_CUTDOWN, 17, 123456, 0};
  uint32_t t1 = ysTag(key, &c, sizeof(c));
  key[0] ^= 1;
  CHECK(ysTag(key, &c, sizeof(c)) != t1, "key change keeps tag");
  key[0] ^= 1;
  c.flightId = 18;
  CHECK(ysTag(key, &c, sizeof(c)) != t1, "flight change keeps tag");

  // Pairing parser.
  YsPairing p;
  CHECK(ysParseSetPair("SETPAIR,17,000102030405060708090a0b0c0d0e0f", p) == nullptr, "valid pair rejected");
  CHECK(p.flightId == 17 && p.key[15] == 0x0f && p.key[1] == 0x01, "pair parsed wrong");
  CHECK(ysParseSetPair("SETPAIR,0", p) == nullptr && p.flightId == 0, "unpair rejected");
  CHECK(ysParseSetPair("SETPAIR,255,000102030405060708090a0b0c0d0e0f", p) != nullptr, "id 255 accepted");
  CHECK(ysParseSetPair("SETPAIR,17,0001", p) != nullptr, "short key accepted");
  CHECK(ysParseSetPair("SETPAIR,17,000102030405060708090a0b0c0d0e0f00", p) != nullptr, "long key accepted");
  CHECK(ysParseSetPair("SETPAIR,17,00000000000000000000000000000000", p) != nullptr, "zero key accepted");
  CHECK(ysParseSetPair("SETPAIR,17,zz0102030405060708090a0b0c0d0e0f", p) != nullptr, "bad hex accepted");
  CHECK(ysParseSetPair("SETPAIR,17", p) != nullptr, "missing key accepted");

  // Pressure altitude against the 1976 Standard Atmosphere table.
  // Geometric heights from the 1976 Standard Atmosphere tables.
  struct { float pa, m, tol; } pts[] = {
    {101325.0f, 0.0f, 1.0f}, {89874.6f, 1000.0f, 2.0f}, {22699.9f, 11000.0f, 3.0f},
    {5529.3f, 20000.0f, 5.0f}, {1197.0f, 30000.0f, 10.0f}, {498.52f, 36000.0f, 15.0f},
    {287.14f, 40000.0f, 20.0f},
  };
  for (auto &pt : pts) {
    float m = ysPressureAltitudeMeters(pt.pa);
    CHECK(fabsf(m - pt.m) <= pt.tol, "%.2f Pa -> %.1f m, expected %.0f", pt.pa, m, pt.m);
  }
  // Continuous at the layer boundaries.
  const float bounds[] = {22632.06f, 5474.889f, 868.0187f, 110.9063f};
  for (float b : bounds) {
    float lo = ysPressureAltitudeMeters(b * 1.0001f), hi = ysPressureAltitudeMeters(b * 0.9999f);
    CHECK(hi > lo && hi - lo < 5.0f, "jump at %.1f Pa: %.1f -> %.1f", b, lo, hi);
  }

  if (failures) return 1;
  printf("protocol checks passed\n");
  return 0;
}
