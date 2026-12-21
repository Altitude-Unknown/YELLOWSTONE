# Yellowstone Telemetry System Manual

Living manual for the Yellowstone LoRa telemetry airborne unit, ground unit, and desktop GUI.

Last updated: 2026-06-30

## System Overview

The Yellowstone system has three main pieces:

- **Airborne firmware:** `Airborne_YELLOWSTONE_dev/Airborne_YELLOWSTONE_dev.ino`
- **Ground firmware:** `Ground_YELLOWSTONE_dev/Ground_YELLOWSTONE_dev.ino`
- **Desktop ground-station GUI:** `yellowstone_ground_station.py`

The airborne unit reads GNSS data, builds telemetry payloads, transmits them by LoRa, and optionally logs to SD. The ground unit receives LoRa telemetry, prints CSV rows over USB serial, and optionally logs to SD. The desktop GUI reads ground serial CSV rows, displays live telemetry, exports data, creates a live browser map, and can send a guarded cutdown command.

The cutdown command path is:

```text
Ground Station GUI -> Ground YELLOWSTONE -> LoRa -> Airborne YELLOWSTONE -> SHERPA UART -> ICARUS cutdown PCB
```

## Hardware Target

Current firmware builds for:

```text
adafruit:samd:adafruit_feather_m0
```

Common upload command:

```bash
arduino-cli upload -p /dev/cu.usbmodem1101 --fqbn adafruit:samd:adafruit_feather_m0 "path/to/sketch"
```

Port names vary by computer and OS.

## Shared Yellowstone Pinout

| Function | Feather Pin | Notes |
| --- | --- | --- |
| LoRa CS | D8 | RFM95 chip select |
| LoRa DIO0 / IRQ | D3 | RadioHead interrupt pin |
| LoRa RST | D9 | RFM95 reset |
| SD CS | D10 | Yellowstone SD card chip select |
| SPI MOSI | Feather MOSI | Shared by LoRa and SD |
| SPI MISO | Feather MISO | Shared by LoRa and SD |
| SPI SCK | Feather SCK | Shared by LoRa and SD |
| I2C SDA | Feather SDA | GNSS / sensors |
| I2C SCL | Feather SCL | GNSS / sensors |

Additional hardware detail is kept in:

```text
HARDWARE.md
```

## LoRa Settings

Airborne and ground firmware both use (from `yellowstone_protocol.h`, shared
by both sketches):

```text
Frequency: 915.0 MHz
Modem: LoRa, 500 kHz bandwidth, SF12, CR 4/8, CRC on (registers 0x98 0xC4 0x04)
Preamble length: 12
Tx power: 20 dBm (100 mW; RadioHead's PA_BOOST maximum)
Listen before talk: CAD, up to 3 s
```

Until 2026-12-20 the boards used 125 kHz (`Bw125Cr48Sf4096`). A single-channel
system at 125 kHz with 3 s packets is not allowed under FCC Part 15.247 without
an amateur license; at 500 kHz it is a digital transmission system (DTS), which
Part 15.247(a)(2) allows on one channel. The cost is about 7 dB of receive
sensitivity (roughly half the range in free space), which still leaves a
large margin for a balloon in line of sight. A telemetry packet now takes about
0.8 s on air instead of 3.2 s, and 500 kHz tolerates more crystal drift in the
cold.

Both boards must run firmware from 2026-12-20 or newer: older boards use the
old settings and can't hear the new ones.

## Pairing

Every packet carries a flight ID and a 32-bit SipHash tag made with a 128-bit
key shared by one airborne and one ground board. A ground station only shows
its own balloon's telemetry, and the airborne board only acts on cutdown
commands from its own ground station. Unpaired boards use flight ID 0 and a
shared all-zero key, so they work together on the bench but offer no
protection.

Pair with the Ground Station app: **Boards > Pair Boards...** with both boards
plugged in by USB. Or by hand, on each board's USB serial port:

```text
SETPAIR,<flight 1-254>,<32 hex digits>   -> PAIR,OK flight=<id> fp=<8 hex>
PAIR                                     -> PAIR flight=<id> fp=<8 hex>
SETPAIR,0                                -> unpair
```

Both boards of a pair show the same `fp` (fingerprint). The key itself is never
printed. **Uploading firmware erases the pairing**: pair again after every
firmware update. The app warns in red when the ground station is unpaired, and
the status bar names any other flight it hears.

## Telemetry Payload

The binary LoRa payload includes:

- Magic: `0x5953` (`YS`)
- Version: `4`
- Status flags (GPS valid, pressure valid, watchdog restart, pressure below
  the sensor rating, GPS missing, SD off, cutdown forwarded, cutdown confirmed)
- Flight ID
- Transmit counter since boot (gaps show lost packets)
- Latitude and longitude in degrees x `10^7`
- GPS altitude in meters above mean sea level (32-bit)
- Ground speed in cm/s
- Heading in tenths of a degree
- Static pressure in pascals
- 1976 Standard Atmosphere pressure altitude in meters (32-bit, valid to 47 km,
  converted to geometric height so it compares directly with GPS altitude)
- Pressure-altitude vertical speed in cm/s
- Pressure-sensor temperature in centi-degrees C
- UTC date/time fields
- GPS fix type
- Satellite count
- SipHash tag (see Pairing)

The LoRa payload uses compact metric/SI values. Airborne and ground CSV logs
include both metric and US-standard conversions.

## Airborne Unit

### Airborne Responsibilities

- Initialize SD logging.
- Initialize I2C GNSS.
- Initialize the MS5611 pressure sensor at I2C `0x76`, then `0x77` (its own
  driver in the sketch; see below).
- Initialize RFM95 LoRa.
- Read GNSS PVT data.
- Transmit telemetry payload every `8000 ms`, with or without a GPS (pressure
  only when the GPS is missing).
- Listen for ground command packets between telemetry transmissions.
- Forward accepted cutdown commands to SHERPA over the Feather M0 `Serial5`
  UART at `115200 baud`.
- Log airborne telemetry to `AIRLOG4.CSV` and cutdown events to `EVENTS.TXT`
  when SD is available.
- Retry a missing GPS (every 15 s), radio (10 s) or SD card (60 s) in flight.
- Run a 16 s watchdog: a hung I2C bus or radio restarts the board instead of
  silencing it. Telemetry flags a watchdog restart; `STATUS` shows `reset=`.

### Airborne Startup Messages

Possible serial messages:

```text
Airborne SD logging ready
Airborne SD not found; will retry
GPS not found; will retry
MS5611 pressure sensor ready at 0x76
MS5611 pressure sensor ready at 0x77
Pressure sensor not found at 0x76 or 0x77; pressure telemetry disabled
LoRa init failed; will retry
LoRa ready: 500 kHz SF12 (Part 15 DTS)
WARNING: not paired. Any unpaired YELLOWSTONE ground station can cut this balloon down.
SHERPA UART ready
Command forwarded to SHERPA: CUTDOWN seq=12
```

### Pressure Sensor: MS5611, Not MS5607

The fitted pressure sensor is an MS5611-01BA03 (marking `561101BA03`), even
though the PCB part attribute says MS5607 (MS560702BA03-50). The chips share a
footprint and commands but scale pressure differently. Up to 2026-12-15 the
airborne firmware used the MS5x library's default MS5607 math, so it reported
**twice the real pressure** (about 1670 hPa on a bench at 837 hPa), and pressure
altitude was wrong. The firmware now reads the sensor with its own driver
(`readBarometer()`): datasheet formulas with second-order temperature
compensation, and the PROM CRC checked at startup. `BARO_IS_MS5611` selects the
chip. The ASCEND Board Test app fails any board whose pressure is not a real
bench value, which catches a mismatch either way.

### Airborne Board-Test Commands

The airborne firmware answers these USB serial commands, one reply line each
(used by the ASCEND Board Test app in the RC-Airplane repository):

```text
INFO      -> INFO role=airborne fw=airborne-2026.12.15 clock=crystal board_test
STATUS    -> STATUS tx=<packets sent> pings=<pings heard> lastping=<seq> pingrssi=<dBm> cutdowns=<n> gps=OK baro=OK lora=OK sd=OK running=1
GPS       -> GPS gps=OK fix=<0-5> sats=<n>
SELFTEST  -> SELFTEST gps=OK fix=.. sats=.. baro=OK addr=0x76 pa=<Pa> tc=<centi-C> lora=OK sd=OK|NOCARD|WRITE|READ clock=crystal|crystalless
SEND      -> SEND,OK (transmits a telemetry packet now)
```

`SELFTEST` writes `BTEST.TXT` to the SD card, reads it back and deletes it.
`clock=crystalless` means the firmware was built with `-DCRYSTALLESS`.

Without a GPS or a working LoRa radio, the board still doesn't transmit
telemetry (as before), but it now keeps answering these commands instead of
hanging silently.

Ground sends `PING` commands (command type 2) for the board test's radio
check. Airborne counts them and prints `STATUS,PING_RX,<seq>,rssi,<dBm>`. It
never forwards a ping to SHERPA.

### Building Airborne for the Altitude Bootloader

The Altitude Unknown YELLOWSTONE board definition uses the `feather_m0_express`
variant, which has no `Serial5` (the SHERPA UART), so the airborne firmware is
built as a Feather M0, with the YELLOWSTONE USB IDs:

```bash
arduino-cli compile --clean --fqbn adafruit:samd:adafruit_feather_m0 \
  --build-property build.vid=0x1209 --build-property build.pid=0xA5C2 \
  --build-property 'build.usb_product="Altitude YELLOWSTONE M0"' \
  --build-property 'build.usb_manufacturer="Altitude Unknown"' \
  Airborne_YELLOWSTONE_dev
```

For a crystalless build, add the board's full `build.extra_flags` plus
`-DCRYSTALLESS`. Always pass `--clean`, or the cached core keeps the previous
clock and USB settings.

### Airborne to SHERPA UART

Connect Airborne YELLOWSTONE `Serial5` to the SHERPA UART connector. On the
Yellowstone Feather M0 target, this is the PB22/PB23 UART:

```text
PB22 / SAMD21 package pin 37 / Arduino D30 = Serial5 TX
PB23 / SAMD21 package pin 38 / Arduino D31 = Serial5 RX
```

Do not use the Feather M0 core's default `Serial1` for this connector;
`Serial1` is PA10/PA11 and does not reach the Yellowstone SHERPA UART pins.

```text
Airborne TX -> SHERPA RX-YELLOWSTONE
Airborne RX -> SHERPA TX-YELLOWSTONE
Airborne GND -> SHERPA GND
```

When a valid ground command is received, Airborne writes one ASCII line:

```text
SHERPA,CUTDOWN,<sequence>
```

Airborne forwards every copy of a cutdown command it hears, so one lost UART
line doesn't stop the cutdown. Until ICARUS acknowledges a sequence, SHERPA
sends it to ICARUS again with every copy; after that, SHERPA answers each copy
by repeating the ICARUS ack line to Airborne.

When SHERPA reports that ICARUS acknowledged a cutdown sequence, Airborne sends
a LoRa acknowledgement 3 times, 2 s apart, and answers every further copy of
that command at once (the ground listens between its copies). From then on
every telemetry packet also carries the "cutdown confirmed" flag, so the ground
learns of it even if every ack packet is lost.

## SHERPA Cutdown Bridge

Firmware:

```text
SHERPA_Cutdown_Bridge/SHERPA_Cutdown_Bridge.ino
```

Target:

```text
esp32:esp32:esp32c3:CDCOnBoot=cdc
```

SHERPA listens to Airborne YELLOWSTONE over UART and forwards accepted cutdown
commands to ICARUS over ESP-NOW on channel `1`.

### SHERPA and ICARUS Pairing

ESP-NOW is a broadcast: before 2026-12-20, any team's SHERPA could fire any
ICARUS in range, for example at a shared launch site. Now SHERPA and ICARUS
share a flight ID and a 128-bit key (the same `PAIR` / `SETPAIR` USB commands
as the YELLOWSTONE boards; see Pairing). Every ESP-NOW packet (version 2)
carries the flight ID and a SipHash tag, and ICARUS fires only on commands
with its own pair's tag. SHERPA likewise ignores acks from other ICARUS boards.

This is a separate pair from the two YELLOWSTONE radios, with its own key, so
re-pairing the radios never breaks the cutdown chain. Pair both pairs at once
in the Ground Station app (**Boards > Pair Boards...**, all four boards on USB),
or either pair alone. SHERPA and ICARUS keep their pairing in NVS, so it
survives firmware uploads (but not a full flash erase).

Unpaired, both use flight 0 with the shared bench key and still work together,
and print a warning at boot. Both must run 2026-12-20 firmware or newer: the
packet format changed.

Always fire one bench cutdown through the whole chain after pairing. A SHERPA
and ICARUS with different pairings fail safe (nothing fires), and the ground
then reports no ICARUS ack. `ICARUS,REJECTED_FOREIGN` on the ICARUS USB port
shows it.

USB commands: `INFO` (`role=sherpa`), `SHERPA,STATUS`, `PAIR`, `SETPAIR,...`,
and `SHERPA,CUTDOWN,<sequence>` (bench test: fires ICARUS).

USB debug messages include:

```text
SHERPA,BOOT
SHERPA,YELLOWSTONE_UART_READY
SHERPA,READY,MAC,80:F1:B2:F0:1B:3C
SHERPA,UART_RX,SHERPA,CUTDOWN,12347
SHERPA,CUTDOWN_FORWARDED,12347,ok_delta,5,fail_delta,0
SHERPA,CUTDOWN_REFORWARDED,12347,ok_delta,5,fail_delta,0   (no ack yet; sent again)
SHERPA,ICARUS_ACK,seq,12347,accepted,1
SHERPA,ALREADY_ACKED,12347                                  (ack re-sent to Airborne)
SHERPA,FOREIGN_ACK,flight,42
SHERPA,HEARTBEAT,ms,12996,last_sequence,12347,forwards,1,espnow_ok,5,espnow_fail,0,last_ack_sequence,12347,foreign_acks,0,dropped,0,flight,17
```

A stalled loop restarts SHERPA after 5 s (task watchdog).

### Flashing SHERPA

Compile:

```bash
arduino-cli compile --fqbn esp32:esp32:esp32c3:CDCOnBoot=cdc "SHERPA_Cutdown_Bridge"
```

Upload:

```bash
arduino-cli upload -p /dev/cu.usbmodem1201 --fqbn esp32:esp32:esp32c3:CDCOnBoot=cdc "SHERPA_Cutdown_Bridge"
```

Port names vary by computer and OS.

## ICARUS Cutdown Receiver

Firmware:

```text
ICARUS_Cutdown_Receiver/ICARUS_Cutdown_Receiver.ino
```

Target:

```text
esp32:esp32:esp32c6:CDCOnBoot=cdc
```

ICARUS listens for SHERPA ESP-NOW packets on channel `1`. When it receives a
cutdown packet tagged with its own pairing key (see SHERPA and ICARUS Pairing)
and a new sequence number, it acknowledges it, then drives:

```text
GPIO10 -> main cutdown MOSFET
GPIO11 -> backup cutdown MOSFET
```

Both MOSFET outputs are held high for `8000 ms`, then forced low. Duplicate
packets with the same sequence number never restart the burn timer; they are
answered with the ack again (at most every 500 ms), because a repeat means
SHERPA missed it. Packets from other flights are counted and never fire.

A 5 s task watchdog restarts ICARUS if its loop ever stalls, so the burn
outputs can't be left on (a restart drives them low). The outputs are set low
before they are made outputs at boot.

USB commands: `INFO` (`role=icarus`), `STATUS`, `PAIR`, `SETPAIR,...`.

USB debug messages include:

```text
ICARUS,BOOT
ICARUS,READY,MAC,...
ICARUS,CUTDOWN_RX,seq,12347,from,80:f1:b2:f0:1b:3c
ICARUS,ACK_SENT,seq,12347,accepted,1
ICARUS,CUTDOWN_ACTIVE,seq,12347,duration_ms,8000
ICARUS,CUTDOWN_COMPLETE,seq,12347
ICARUS,REJECTED_FOREIGN,flight,42,from,...
ICARUS,HEARTBEAT,ms,12000,active,0,last_sequence,12347,rx,5,accepted,1,duplicates,4,rejected,0,foreign,0,dropped,0,flight,17
```

### ICARUS Acknowledgement Path

After accepting a new cutdown sequence (and again for each repeat of it),
ICARUS sends a tagged ESP-NOW acknowledgement back toward SHERPA. The full return path is:

```text
ICARUS -> ESP-NOW broadcast ack -> SHERPA -> UART -> Airborne
Airborne -> LoRa ack (between the ground's repeats) -> Ground -> USB STATUS line -> GUI
```

Ground prints:

```text
STATUS,ICARUS_ACK,<sequence>,accepted,<count>,rssi,<rssi>,snr,<snr>
```

The GUI displays this in the Cutdown panel as the confirmation that ICARUS
received and accepted the cutdown command.

### Flashing ICARUS

Compile:

```bash
arduino-cli compile --fqbn esp32:esp32:esp32c6:CDCOnBoot=cdc "ICARUS_Cutdown_Receiver"
```

Upload:

```bash
arduino-cli upload -p /dev/cu.usbmodemXXXX --fqbn esp32:esp32:esp32c6:CDCOnBoot=cdc "ICARUS_Cutdown_Receiver"
```

### Airborne SD Log

File:

```text
AIRLOG4.CSV
```

Columns:

```text
lat,lon,gps_alt_m,gps_alt_ft,ground_speed_mps,ground_speed_mph,vertical_speed_mps,vertical_speed_fpm,heading_deg,pressure_pa,pressure_hpa,pressure_inhg,pressure_alt_m,pressure_alt_ft,pressure_temp_c,pressure_temp_f,packet,date_utc,time_utc,fix_type,sats,gps_valid,pressure_valid,flags,uptime_s
```

`EVENTS.TXT` gets one line per cutdown event:
`uptime_s,packet,event,sequence`, where event is `CUTDOWN_RX`, `ICARUS_ACK` or
`WATCHDOG_RESET`.

### Flashing Airborne Firmware

Compile:

```bash
arduino-cli compile --fqbn adafruit:samd:adafruit_feather_m0 "YELLOWSTONE Project/Airborne_YELLOWSTONE_dev"
```

Upload:

```bash
arduino-cli upload -p /dev/cu.usbmodem1101 --fqbn adafruit:samd:adafruit_feather_m0 "YELLOWSTONE Project/Airborne_YELLOWSTONE_dev"
```

## Ground Unit

### Ground Responsibilities

- Initialize SD logging.
- Initialize RFM95 LoRa.
- Receive binary telemetry payloads.
- Reject payloads with bad size, magic, or version.
- Report (never display) packets from other flights as `STATUS,FOREIGN_PACKET`.
- Print valid telemetry as CSV over USB serial.
- Log valid telemetry to `GNDLOG4.CSV` when SD is available.
- Accept `CMD,CUTDOWN` from the desktop GUI over USB serial.
- Transmit the cutdown command up to 12 times, 3 s apart, listening for the
  ICARUS ack in between, and stop as soon as it arrives.
- Keep answering USB if the radio fails to start, and retry it.

### Ground Startup Messages

Possible serial messages:

```text
Ground SD logging ready
Ground SD not found; will retry
LoRa init failed; will retry
Ground station ready
LoRa ready: 500 kHz SF12 (Part 15 DTS)
WARNING: not paired. Pair this ground station with its airborne board.
```

### Ground Serial CSV Format

The desktop GUI expects:

```text
lat,lon,gps_alt_m,gps_alt_ft,ground_speed_mps,ground_speed_mph,vertical_speed_mps,vertical_speed_fpm,heading_deg,pressure_pa,pressure_hpa,pressure_inhg,pressure_alt_m,pressure_alt_ft,pressure_temp_c,pressure_temp_f,rssi,packet,date_utc,time_utc,fix_type,sats,gps_valid,pressure_valid,snr_db,flight_id,tx_count,flags
```

Rows with `gps_valid` set to `0` are shown in the table but are not added to the live map trail.

`packet` counts packets the ground received; `tx_count` is the airborne
board's own counter, so gaps in it are lost packets (the GUI shows the loss
rate, and notices when the counter restarts because the airborne board
rebooted). The GUI also reads the 24-field rows of older ground firmware.

### Ground Serial Commands

The GUI sends cutdown requests to the Ground YELLOWSTONE as:

```text
CMD,CUTDOWN
```

The ground board responds with:

```text
STATUS,CUTDOWN_STARTED,<sequence>
STATUS,CUTDOWN_TX,<sequence>,copy,<n>,of,12,ok|busy      (one per copy)
STATUS,ICARUS_ACK,<sequence>,accepted,<n>,rssi,<r>,snr,<s> (when confirmed)
STATUS,CUTDOWN_SENT,<sequence>,sent,<n>,timeouts,<n>,acked,<0|1>
```

It sends the same sequence number each time, keeps printing telemetry while it
repeats, and stops early when the ack arrives. `acked,0` means no ack was heard;
the cutdown may still have happened, so watch the descent rate and the payload
flags.

For the board test, ground also answers:

```text
INFO      -> INFO role=ground fw=ground-2026.12.20 clock=crystal packets=<n> bad=<n> foreign=<n> lora=OK sd=OK flight=<id> fp=<8 hex>
CMD,PING  -> STATUS,PING_SENT,<sequence>,sent,<n>,timeouts,<n>,acked,0   (4 harmless PING packets)
PAIR, SETPAIR,...  (see Pairing)
```

### Pressure Telemetry Verification

Pressure telemetry was verified end to end on `2026-06-24`:

- The integrated airborne firmware reported live pressure, pressure altitude,
  and pressure validity on the USB debug stream.
- The ground firmware received those same values over LoRa and printed them in
  the version-3 CSV stream.
- During this bench test, pressure data was valid even when GPS had no lock,
  so `pressure_valid` can be `1` while `gps_valid` is `0`.

### 2026-06-25 Bench Verification

During follow-up bench work on `2026-06-25`:

- The airborne board transmitted live telemetry with pressure, pressure
  altitude, pressure temperature, packet count, and vertical speed.
- The ground board received those packets and printed valid version-3 CSV rows
  with incrementing packet numbers.
- The desktop GUI successfully connected to the ground board after all other
  serial monitors were closed.
- An immediate GUI disconnect after pressing `Connect` was traced to serial-port
  contention, not a telemetry-format problem.

During this bench test the airborne GPS still had no indoor lock, so the system
was working even though GPS fields remained zero.

### Ground SD Log

File:

```text
GNDLOG4.CSV
```

The file uses the same CSV fields as the serial output.

### Flashing Ground Firmware

Compile:

```bash
arduino-cli compile --fqbn adafruit:samd:adafruit_feather_m0 "YELLOWSTONE Project/Ground_YELLOWSTONE_dev"
```

Upload:

```bash
arduino-cli upload -p /dev/cu.usbmodem1101 --fqbn adafruit:samd:adafruit_feather_m0 "YELLOWSTONE Project/Ground_YELLOWSTONE_dev"
```

## Desktop Ground Station GUI

Main file:

```text
yellowstone_ground_station.py
```

### GUI Features

- Reads Yellowstone CSV telemetry from the ground board serial port.
- Shows a telemetry table.
- Shows live telemetry summary values.
- Sends a confirmed cutdown command to the ground board.
- Writes live map data to `yellowstone_live_site`.
- Opens a browser Leaflet/OpenStreetMap live map.
- Exports CSV.
- Exports KML.
- Can publish the live site folder to Netlify using Netlify CLI.

### Running From Source

Install dependencies:

```bash
cd "YELLOWSTONE Project"
python3 -m pip install -r requirements.txt
```

Run:

```bash
python3 yellowstone_ground_station.py
```

### GUI Connection Flow

1. Flash ground firmware to the ground PCB.
2. Plug ground PCB into USB.
3. Launch GUI.
4. Refresh serial ports.
5. Select `/dev/cu.usbmodem...` or the matching serial device.
6. Click Connect.

Important:

- If the GUI connects and immediately disconnects, first make sure no Arduino
  serial monitor or other terminal session still has the ground-board port open.
7. Confirm table rows appear when airborne unit is transmitting.

### Live Map

The GUI writes live site files to:

```text
yellowstone_live_site
```

The browser map uses Leaflet and OpenStreetMap tiles, so internet access is needed for map tiles.

### Netlify Publishing

For Netlify publishing, install Node.js so `npx` is available. Then enter:

- Netlify Site ID
- Netlify Auth Token
- Publish interval

The GUI runs:

```bash
npx netlify-cli deploy --prod --dir yellowstone_live_site --site SITE_ID --auth TOKEN
```

## Diagnostic Sketches

These are bench-test sketches, not production firmware.

| Sketch | Purpose |
| --- | --- |
| `Yellowstone_Board_Diagnostic` | USB heartbeat, I2C line levels/scan, SD init, LoRa init |
| `Yellowstone_Ground_Rx_Diagnostic` | Ground LoRa receive heartbeat and packet counters, SD disabled |
| `Yellowstone_LoRa_Polling_Diagnostic` | Poll raw RFM95 IRQ flags over SPI to bypass DIO0/RadioHead available path |
| `Yellowstone_SD_Arduino_Test` | Minimal Arduino SD read/write test using `SD.begin(10)` |

Current lab debug history is in:

```text
DEBUG_NOTES.md
```

## Known Good I2C Results

Expected I2C devices observed on repaired/working boards:

| Address | Likely Device |
| --- | --- |
| `0x42` | u-blox GNSS |
| `0x76` | Pressure sensor |

If the I2C scanner reports every address from `0x01` through `0x7E`, the bus is electrically broken. In our tests this matched:

```text
SDA: LOW
SCL: HIGH
```

One board with this symptom was fixed by removing an incorrectly installed accel/gyro IC that was pulling SDA low.

## SD Troubleshooting

Yellowstone SD chip select is D10.

Minimal SD test:

```text
Yellowstone_SD_Arduino_Test/Yellowstone_SD_Arduino_Test.ino
```

Successful output:

```text
Initializing SD card...initialization done.
Writing to test.txt...done.
test.txt:
testing 1, 2, 3.
```

If SD is intermittent:

- Reseat card.
- Try known-good card.
- Inspect/reflow SD socket pins.
- Check SD socket VCC to 3.3V.
- Check SD socket GND to ground.
- Check SD CS to D10.
- Check MISO/MOSI/SCK continuity.

## LoRa Troubleshooting

If `rf95.init()` passes but no packets are received:

- Confirm known-good ground board receives from the same airborne unit.
- Run `Yellowstone_Ground_Rx_Diagnostic`.
- If counters stay at zero:

```text
heartbeat valid=0 invalid=0 recvFail=0
```

Then the firmware is alive but the RFM95 is not reporting received packets.

Primary suspects:

- RFM95 DIO0 / IRQ to Feather D3
- antenna / RF connector path
- RFM95 power and ground
- RFM95 edge solder joints
- damaged RFM95 module

If continuity and solder inspection look good, run:

```text
Yellowstone_LoRa_Polling_Diagnostic
```

Interpretation:

- Raw `RxDone` appears: RF is arriving; DIO0/interrupt path is suspect.
- Raw `RxDone` never appears: RF path, antenna, module health, or radio configuration is suspect.

## Maintenance Notes

Update this manual whenever:

- Pin mappings change.
- Payload format changes.
- Serial CSV format changes.
- GUI controls or export behavior changes.
- Netlify/live-map flow changes.
- A new diagnostic sketch is added.
- A board issue is fixed and becomes useful troubleshooting knowledge.

## License

Software and firmware: MIT ([LICENSE](LICENSE)). YELLOWSTONE hardware designs:
CERN-OHL-P-2.0 ([LICENSE-HARDWARE](LICENSE-HARDWARE)). See [LICENSING.md](LICENSING.md).
