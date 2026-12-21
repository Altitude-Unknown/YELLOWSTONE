import csv
import queue
import shutil
import subprocess
import tempfile
import unittest
from dataclasses import asdict
from io import StringIO
from pathlib import Path

from yellowstone_ground_station import (
    CSV_FIELDS,
    EXPORT_FIELDS,
    FLAG_CUTDOWN_CONFIRMED,
    FLAG_GPS_MISSING,
    SERIAL_COMMAND_TERMINATOR,
    FlightLog,
    PacketStats,
    SerialReader,
    TelemetryPoint,
    drain_queue,
    flag_notes,
    netlify_command,
    pair_board,
    pair_group,
    parse_status_fields,
    parse_telemetry_line,
    write_text_atomic,
)

REPO = Path(__file__).resolve().parent
LEGACY_ROW = ("46.1234567,-110.1234567,1500,4921.3,1.00,2.24,0.50,98,90.0,84000,840.00,24.8051,"
              "1600,5249.3,20.00,68.00,-80,1,2026-07-15,19:35:16,3,9,1,1")
NEW_ROW = LEGACY_ROW + ",9,17,42,195"


class FakeSerial:
    def __init__(self):
        self.data = bytearray()
        self.flushed = False

    def write(self, data):
        self.data.extend(data)
        return len(data)

    def flush(self):
        self.flushed = True


class GroundStationTests(unittest.TestCase):
    def test_export_fields_accept_complete_export_row(self):
        point = TelemetryPoint(
            46.0, -110.0, 1000, 3280.8, 1.0, 2.24, 0.5, 98.4, 90.0,
            90000, 900.0, 26.58, 1000, 3280.8, 20.0, 68.0, -80, 1,
            "2026-07-15", "19:35:16", 3, 6, 1, 1,
        )
        row = asdict(point)
        row.update({
            "corrected_pressure_alt_m": 1000.0,
            "corrected_pressure_alt_ft": 3280.8,
            "distance_km": 1.0,
            "distance_mi": 0.62,
            "distance_nm": 0.54,
            "bearing_deg_from_launch": 90.0,
            "altimeter_inhg": 29.92,
            "launch_name": "Test launch",
        })
        output = StringIO(newline="")
        writer = csv.DictWriter(output, fieldnames=EXPORT_FIELDS)
        writer.writeheader()
        writer.writerow(row)
        self.assertIn("Test launch", output.getvalue())

    def test_serial_command_uses_cross_platform_crlf_and_reports_bytes(self):
        commands = queue.Queue()
        output = queue.Queue()
        commands.put("CMD,CUTDOWN")
        reader = SerialReader("test", output, commands, None)
        fake = FakeSerial()

        reader.write_pending_commands(fake)

        expected = f"CMD,CUTDOWN{SERIAL_COMMAND_TERMINATOR}".encode("ascii")
        self.assertEqual(bytes(fake.data), expected)
        self.assertTrue(fake.flushed)
        self.assertEqual(output.get_nowait(), ("status", f"Sent command: CMD,CUTDOWN ({len(expected)} bytes)"))


    def test_parses_new_and_legacy_rows(self):
        new = parse_telemetry_line(NEW_ROW)
        self.assertEqual((new.snr_db, new.flight_id, new.tx_count, new.flags), (9, 17, 42, 195))
        self.assertEqual(len(NEW_ROW.split(",")), len(CSV_FIELDS))
        legacy = parse_telemetry_line(LEGACY_ROW)
        self.assertIsNone(legacy.tx_count)
        self.assertEqual(legacy.pressure_pa, 84000)
        with self.assertRaises(ValueError):
            parse_telemetry_line(LEGACY_ROW + ",9")

    def test_packet_stats_counts_losses_and_restarts(self):
        stats = PacketStats()
        for tx in (10, 11, 13, 14):
            self.assertFalse(stats.add(tx))
        self.assertEqual((stats.sent, stats.received, stats.lost), (5, 4, 1))
        self.assertTrue(stats.add(1))  # the airborne board rebooted
        self.assertEqual((stats.sent, stats.lost), (1, 0))
        self.assertFalse(stats.add(None))

    def test_flag_notes(self):
        self.assertEqual(flag_notes(None), [])
        notes = flag_notes(FLAG_GPS_MISSING | FLAG_CUTDOWN_CONFIRMED)
        self.assertIn("GPS module not answering", notes)
        self.assertIn("ICARUS confirmed a cutdown", notes)

    def test_status_fields(self):
        fields = parse_status_fields("INFO role=ground fw=ground-2026.12.20 lora=OK flight=17 fp=0a1b2c3d")
        self.assertEqual(fields["flight"], "17")
        self.assertEqual(fields["fp"], "0a1b2c3d")

    def test_drain_queue_drops_stale_commands(self):
        commands = queue.Queue()
        commands.put("CMD,CUTDOWN")
        drain_queue(commands)
        self.assertTrue(commands.empty())

    def test_atomic_write_and_flight_log(self):
        with tempfile.TemporaryDirectory() as tmp:
            target = Path(tmp) / "data.json"
            write_text_atomic(target, "one")
            write_text_atomic(target, "two")
            self.assertEqual(target.read_text(), "two")
            self.assertEqual(sorted(p.name for p in Path(tmp).iterdir()), ["data.json"])

            log = FlightLog(Path(tmp) / "logs")
            log.add_point(parse_telemetry_line(NEW_ROW))
            log.add_point(parse_telemetry_line(LEGACY_ROW))
            log.add_event("STATUS,ICARUS_ACK,5,accepted,1,rssi,-90")
            rows = list(csv.DictReader(open(log.csv_path, encoding="utf-8")))
            self.assertEqual(len(rows), 2)
            self.assertEqual(rows[0]["tx_count"], "42")
            self.assertIn("ICARUS_ACK", log.events_path.read_text())

    def test_netlify_token_not_on_command_line(self):
        cmd = netlify_command("/tmp/site", "site-id")
        self.assertNotIn("--auth", cmd)

    def test_pair_board(self):
        class PairSerial(FakeSerial):
            def __init__(self, replies):
                super().__init__()
                self.replies = list(replies)

            def __enter__(self):
                return self

            def __exit__(self, *exc):
                return False

            def reset_input_buffer(self):
                pass

            def readline(self):
                return self.replies.pop(0).encode() + b"\r\n" if self.replies else b""

        ok = PairSerial(["Sent #4 flight 0", "INFO role=airborne fw=x flight=0 fp=1", "PAIR,OK flight=17 fp=0a1b2c3d"])
        role, fp = pair_board("port", 17, "00" * 16, serial_factory=lambda port: ok, timeout_s=1)
        self.assertEqual((role, fp), ("airborne", "0a1b2c3d"))
        self.assertIn(b"SETPAIR,17," + b"00" * 16, bytes(ok.data))

        refused = PairSerial(["PAIR,ERROR,KEY"])
        with self.assertRaises(RuntimeError):
            pair_board("port", 17, "00" * 16, serial_factory=lambda port: refused, timeout_s=1)
        silent = PairSerial([])
        with self.assertRaises(RuntimeError):
            pair_board("port", 17, "00" * 16, serial_factory=lambda port: silent, timeout_s=0.2)

    def test_pair_group_uses_one_key_per_pair(self):
        calls = []

        def fake_pair(port, flight_id, key_hex):
            calls.append((port, flight_id, key_hex))
            role = {"/a": "airborne", "/g": "ground", "/s": "sherpa", "/i": "icarus"}[port]
            return role, "fp-" + key_hex[:4]

        ports = {"airborne": "/a", "ground": "/g", "sherpa": "/s", "icarus": "/i"}
        radio = pair_group(("airborne", "ground"), ports, 17, pair=fake_pair)
        cutdown = pair_group(("sherpa", "icarus"), ports, 17, pair=fake_pair)
        self.assertIn("paired as flight 17", radio[0])
        self.assertIn("SHERPA and ICARUS: paired", cutdown[0])
        self.assertEqual(calls[0][2], calls[1][2])
        self.assertEqual(calls[2][2], calls[3][2])
        self.assertNotEqual(calls[0][2], calls[2][2])  # separate keys for the two links

        swapped = pair_group(("sherpa", "icarus"), {"sherpa": "/a", "icarus": "/g"}, 17, pair=fake_pair)
        self.assertIn("Check the ports", swapped[1])

        def failing(port, flight_id, key_hex):
            raise RuntimeError("no answer")
        self.assertIn("pairing failed", pair_group(("sherpa", "icarus"), ports, 17, pair=failing)[0])


class FirmwareSourceTests(unittest.TestCase):
    SHARED = ("yellowstone_protocol.h", "yellowstone_pairing.h")

    def test_shared_headers_are_identical_in_both_sketches(self):
        for name in self.SHARED:
            reference = (REPO / "Airborne_YELLOWSTONE_dev" / name).read_bytes()
            for sketch in ("Ground_YELLOWSTONE_dev", "SHERPA_Cutdown_Bridge", "ICARUS_Cutdown_Receiver"):
                self.assertEqual((REPO / sketch / name).read_bytes(), reference,
                                 f"{sketch}/{name} differs from Airborne_YELLOWSTONE_dev/{name}")

    @unittest.skipUnless(shutil.which("c++"), "needs a C++ compiler")
    def test_protocol_header_natively(self):
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / "protocol_check"
            subprocess.run(["c++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-o", str(exe),
                            str(REPO / "tests" / "protocol_check.cpp")], check=True)
            result = subprocess.run([str(exe)], capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)


if __name__ == "__main__":
    unittest.main()
