# Yellowstone Ground Station

Cross-platform Python/Tkinter GUI for the Yellowstone ground unit.

For the full Yellowstone airborne, ground, and GUI operating manual, see [MANUAL.md](MANUAL.md).

## Features

- Reads Yellowstone CSV telemetry from the ground board serial port.
- Shows a spreadsheet-style telemetry table.
- Shows live telemetry summary values in metric and imperial units.
- Shows GPS altitude, pressure altitude, corrected pressure altitude, pressure,
  temperature, and vertical speed.
- Computes payload range and bearing from a user-entered launch location.
- Sends a confirmed cutdown command through Ground YELLOWSTONE to Airborne
  YELLOWSTONE, which forwards it to SHERPA over UART for ICARUS.
- Generates a live Leaflet/OpenStreetMap page in `yellowstone_live_site`.
- Can publish the map folder to Netlify using Netlify CLI settings.
- Saves every packet and status line as it arrives to `flight_logs/`
  (`Export > Open Flight Logs Folder`), so a crash loses nothing.
- Shows the time since the last packet (red after 26 s), the packet loss rate,
  RSSI and SNR, and the airborne board's status flags.
- Reconnects on its own if the USB link drops, and never sends a cutdown that
  was queued before the link dropped.
- Pairs an airborne and a ground board (`Boards > Pair Boards...`); see
  MANUAL.md.

## Run From Source

Install Python 3 and then:

```bash
cd "YELLOWSTONE Project"
python3 -m pip install -r requirements.txt
python3 yellowstone_ground_station.py
```

On Windows, use `python` instead of `python3` if needed.

## Serial Data Format

The GUI expects the ground Yellowstone board to output:

```text
lat,lon,gps_alt_m,gps_alt_ft,ground_speed_mps,ground_speed_mph,vertical_speed_mps,vertical_speed_fpm,heading_deg,pressure_pa,pressure_hpa,pressure_inhg,pressure_alt_m,pressure_alt_ft,pressure_temp_c,pressure_temp_f,rssi,packet,date_utc,time_utc,fix_type,sats,gps_valid,pressure_valid,snr_db,flight_id,tx_count,flags
```

Rows from ground firmware older than 2026-12-20 (without the last four fields)
are still read.

Rows with `gps_valid` equal to `0` are shown in the table but are not added to the map trail.

Pressure telemetry may still be valid when `gps_valid` is `0`.

## Cutdown Command

When connected to the ground Yellowstone serial port, the GUI enables **Send
Cutdown**. Pressing it asks for confirmation, then sends:

```text
CMD,CUTDOWN
```

The ground board transmits a LoRa command to Airborne YELLOWSTONE. Airborne
forwards accepted commands to SHERPA over the Yellowstone PB22/PB23 `Serial5`
UART as:

```text
SHERPA,CUTDOWN,<sequence>
```

When ICARUS accepts the command, the acknowledgement returns through SHERPA,
Airborne, and Ground. The ground board prints:

```text
STATUS,ICARUS_ACK,<sequence>,accepted,<count>,rssi,<rssi>,snr,<snr>
```

The GUI shows that acknowledgement in the Cutdown panel. If the ground station
finishes its 12 copies without hearing an ack, the panel says so; the cutdown
may still have fired, and the airborne telemetry's "ICARUS confirmed a cutdown"
note under Payload shows it once a packet gets through.

## Netlify Publishing

The app writes a static site to:

```text
yellowstone_live_site
```

For Netlify publishing from the GUI, install Node.js so `npx` is available. Then enter:

- Netlify Site ID
- Netlify Auth Token
- Publish interval

The GUI runs:

```bash
npx netlify-cli deploy --prod --dir yellowstone_live_site --site SITE_ID
```

with the token in the `NETLIFY_AUTH_TOKEN` environment variable, so other
programs can't read it from the command line. Only one publish runs at a time.
The settings file holding the token is readable only by your user account.

Users can change the Site ID and Auth Token to publish to their own Netlify site.
