"""Receive-only Link recording and health logging. No battery commands."""
import argparse
from datetime import datetime, timezone
import json
import os
from pathlib import Path
import shutil
import queue
import socket
import sys
import time

RUN = Path("/run/sniff-capture")
PREFIX = "bms-link-recorder"
TOPICS = (
    "bms-link-sniffer/status", "bms-link-sniffer/sensor/uptime/state",
    "bms-link-sniffer/sensor/link_frames_total/state",
    "bms-link-sniffer/binary_sensor/+/state",
    "deye-bms-can/status", "deye-bms-can/sensor/uptime/state",
    "deye_bms/limit/i_charge", "deye_bms/limit/i_discharge",
    "deye_bms/can/module_count", "deye_bms/can/alarm_summary",
    "deye_bms/fresh/351", "deye_bms/fresh/359",
    "deye_bms/rs485/stack/analog_packs", "deye_bms/rs485/stack/alarm_packs",
)


def stamp(ns):
    # Never read the seconds and fraction separately or round into the next second.
    seconds, fraction = divmod(ns, 1_000_000_000)
    dt = datetime.fromtimestamp(seconds, timezone.utc)
    return dt.strftime("%Y-%m-%d"), dt.strftime("%H:%M:%S") + f".{fraction // 1_000_000:03d}"


def watchdog():
    address = os.getenv("NOTIFY_SOCKET")
    if address:
        with socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM) as sock:
            sock.sendto(b"WATCHDOG=1", address.replace("@", "\0", 1) if address.startswith("@") else address)


class Log:
    """Follow rename/create rotation. Keep the old descriptor until replacement exists."""
    def __init__(self, path):
        self.path = path
        self.file = None
        self.identity = None
        self.missing_since = None
        self.refresh()

    def refresh(self):
        try:
            st = self.path.stat()
        except FileNotFoundError:
            if self.file:
                # A normal rename/create is brief. Never stay on an orphaned file.
                if self.missing_since is None:
                    self.missing_since = time.monotonic()
                if time.monotonic() - self.missing_since < 3:
                    return False
                raise
        else:
            self.missing_since = None
            if self.identity == (st.st_dev, st.st_ino):
                return False
        new = self.path.open("a", encoding="ascii", buffering=1, errors="backslashreplace")
        st = os.fstat(new.fileno())
        old, self.file = self.file, new
        self.identity = st.st_dev, st.st_ino
        if old:
            old.close()
        return True

    def close(self):
        self.file.close()


class Capture(Log):
    def __init__(self, path, start):
        self.start = start
        self.day = None
        self.reason = "start"
        super().__init__(path)

    def follow(self):
        if self.refresh():
            self.reason = "rotation"

    def record(self, data, wall_ns, mono_ns):
        day, tod = stamp(wall_ns)
        elapsed = (mono_ns - self.start) / 1e9
        if self.reason or day != self.day:
            reason = self.reason or "utc-day"
            self.file.write(f"=== fine-time listener {reason} {day} {tod} UTC elapsed={elapsed:.3f} ===\n")
            self.day, self.reason = day, None
        self.file.write(f"{tod} {elapsed:9.3f} {len(data):4d} {data.hex()}\n")


def snapshot(directory, state, last, count):
    tmp = directory / "heartbeat.tmp"
    tmp.write_text(json.dumps(dict(state=state, tick=time.monotonic(), last=last,
                                   bytes=count, pid=os.getpid())) + "\n")
    tmp.replace(directory / "heartbeat.json")


def capture(path, device, run=RUN):
    import serial
    # Set the line states before opening. Never send or probe on the Link bus.
    port = serial.Serial(port=None, baudrate=9600, timeout=0.2, exclusive=True)
    port.port = str(device)
    port.rts = port.dtr = False
    last, count, due = None, 0, 0
    log = None
    try:
        try:
            port.open()
        except (OSError, serial.SerialException):
            snapshot(run, "serial_error", last, count)
            raise serial.SerialException("serial open failed")
        start = time.monotonic_ns()
        log = Capture(path, start)
        while True:
            try:
                n = port.in_waiting
                data = port.read(n) if n else b""
            except (OSError, serial.SerialException):
                snapshot(run, "serial_error", last, count)
                raise serial.SerialException("serial receive failed")
            now = time.monotonic_ns()
            if data:
                log.record(data, time.time_ns(), now)
                last = now / 1e9
                count += len(data)
            if now >= due:
                log.follow()
                snapshot(run, "running", last, count)
                watchdog()
                due = now + 1_000_000_000
            if not data:
                time.sleep(0.002)
    except serial.SerialException:
        raise
    except OSError:
        snapshot(run, "storage_error", last, count)
        raise
    finally:
        port.close()
        if log:
            log.close()


def health(run, device, now, free):
    if not device.exists():
        return "adapter_missing"
    if free < 1024**3:
        return "low_storage"
    try:
        beat = json.loads((run / "heartbeat.json").read_text())
    except (OSError, ValueError):
        return "no_heartbeat"
    # Another process can publish between taking 'now' and reading the file.
    if not -1 <= now - beat["tick"] < 6:
        return "stalled"
    if beat["state"] != "running":
        return beat["state"]
    if beat["last"] is None or now - beat["last"] >= 5:
        return "rx_silent"
    return "ok"


def append_health(log, ns, topic, payload):
    day, tod = stamp(ns)
    clean = payload.replace("\r", "\\r").replace("\n", "\\n")
    log.file.write(f"{day}T{tod[:8]}Z {topic} {clean}\n")


def monitor(path, device):
    import paho.mqtt.client as mqtt
    cfg = json.loads((Path(os.environ["CREDENTIALS_DIRECTORY"]) / "broker.json").read_text())
    events = queue.SimpleQueue()
    client = mqtt.Client()
    client.username_pw_set(cfg["user"], cfg["password"])
    client.will_set(PREFIX + "/status", "offline", qos=1, retain=True)

    def connected(c, userdata, flags, rc):
        if rc:
            print(f"broker rejected connection ({rc})", file=sys.stderr)
            return
        c.subscribe([(topic, 0) for topic in TOPICS])
        events.put((time.time_ns(), PREFIX + "/status", "online"))

    def message(c, userdata, m):
        # A retained replay must never masquerade as a new field measurement.
        if not m.retain:
            events.put((time.time_ns(), m.topic, m.payload.decode(errors="replace")))

    def disconnected(c, userdata, rc):
        events.put((time.time_ns(), PREFIX + "/status", "offline"))

    client.on_connect, client.on_message, client.on_disconnect = connected, message, disconnected
    client.connect_async(cfg["host"], int(cfg["port"]), 30)
    client.loop_start()
    log = None
    prior, due, announce = None, 0, 0
    while True:
        try:
            event = events.get(timeout=0.5)
        except queue.Empty:
            event = None
        now = time.monotonic()
        if event and event[1] == PREFIX + "/status":
            due = announce = 0
        try:
            if log is None:
                log = Log(path)
            if event:
                append_health(log, *event)
            if now < due:
                continue
            log.refresh()
            state = health(RUN, device, now, shutil.disk_usage(path.parent).free)
            if state != prior or now >= announce:
                append_health(log, time.time_ns(), PREFIX + "/health", state)
        except OSError as exc:
            state = "storage_error"
            if state != prior:
                print(f"health log error: {exc}", file=sys.stderr)
            if log:
                try:
                    log.close()
                except OSError:
                    pass
                log = None
        if state != prior:
            print("capture health", state, flush=True)
        if state != prior or now >= announce:
            if client.is_connected():
                client.publish(PREFIX + "/health", state, qos=1, retain=True)
                client.publish(PREFIX + "/status", "online", qos=1, retain=True)
            announce = now + 60
        prior, due = state, now + 2
        watchdog()


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("mode", choices=["capture", "monitor"])
    parser.add_argument("file", type=Path)
    parser.add_argument("device", type=Path)
    args = parser.parse_args()
    if args.device.parent != Path("/dev/serial/by-id") or not args.device.name.startswith("usb-FTDI_FT232R_"):
        parser.error("Expected the dedicated FT232R adapter by ID")
    (capture if args.mode == "capture" else monitor)(args.file, args.device)
