"""Receive-only Link recording and health logging. No battery commands."""
import argparse
import fcntl
import tempfile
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


def durable(file):
    file.flush()
    os.fsync(file.fileno())


def sync_directory(path):
    fd = os.open(path, os.O_RDONLY | os.O_DIRECTORY)
    try:
        os.fsync(fd)
    finally:
        os.close(fd)


def sidecar(path, kind):
    fd, name = tempfile.mkstemp(prefix=path.name + "." + kind + "-", dir=path.parent)
    return os.fdopen(fd, "w+b"), Path(name)


def isolate_tail(file, path):
    """Only a newline commits a record. Save every byte before trimming a torn suffix."""
    fd = file.fileno()
    size = end = os.fstat(fd).st_size
    while end:
        start = max(0, end - 65536)
        block = os.pread(fd, end - start, start)
        if len(block) != end - start:
            raise OSError("log changed during tail check")
        newline = block.rfind(b"\n")
        if newline >= 0:
            end = start + newline + 1
            break
        end = start
    if end == size:
        return
    saved, name = sidecar(path, "torn")
    with saved:
        pos = end
        while pos < size:
            block = os.pread(fd, min(65536, size - pos), pos)
            if not block:
                raise OSError("short read saving incomplete record")
            saved.write(block)
            pos += len(block)
        durable(saved)
    sync_directory(path.parent)
    if os.fstat(fd).st_size != size:
        raise OSError("log grew during tail recovery")
    os.ftruncate(fd, end)
    file.seek(0, os.SEEK_END)
    os.fsync(fd)
    print(f"saved {size-end} trailing bytes in {name}", file=sys.stderr)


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
        new = open(self.path, "a+", encoding="ascii", buffering=1, errors="backslashreplace",
                   opener=lambda path, flags: os.open(path, flags | os.O_NOFOLLOW, 0o640))
        try:
            fcntl.flock(new, fcntl.LOCK_EX | fcntl.LOCK_NB)
            isolate_tail(new, self.path)
            st = os.fstat(new.fileno())
        except BaseException:
            new.close()
            raise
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
        if self.refresh() and self.reason != "start":
            self.reason = "rotation"

    def record(self, data, wall_ns, mono_ns):
        day, tod = stamp(wall_ns)
        elapsed = (mono_ns - self.start) / 1e9
        if self.reason or day != self.day:
            reason = self.reason or "utc-day"
            self.file.write(f"=== fine-time listener {reason} {day} {tod} UTC elapsed={elapsed:.3f} ===\n")
            self.day, self.reason = day, None
        self.file.write(f"{tod} {elapsed:9.3f} {len(data):4d} {data.hex()}\n")


SYNCED = Path("/run/systemd/timesync/synchronized")
SECOND = 1_000_000_000


class Timeline:
    """Stage early observations until systemd-timesyncd has a UTC anchor."""
    MAX_ROWS = 4096
    MAX_BYTES = 2 * 1024**2
    WAIT = 90 * SECOND

    def __init__(self, log):
        self.log = log
        self.start = time.monotonic_ns()
        self.pending = None
        self.rows = 0
        self.provisional = False
        self.anchor = None
        self.offset = None
        self.next_sync = self.start + 10 * SECOND
        self.synced = SYNCED.exists()

    def record(self, wall, mono, *fields):
        if not self.synced and not self.provisional:
            if self.pending is None:
                self.pending, self.name = sidecar(self.log.path, "startup")
                print(f"waiting for UTC, staging in {self.name}", flush=True)
            self.pending.write(json.dumps([wall, mono, *fields]).encode("ascii") + b"\n")
            self.pending.flush()
            self.rows += 1
            if self.rows >= self.MAX_ROWS or self.pending.tell() >= self.MAX_BYTES:
                self.tick()
            return
        self.emit(wall, mono, fields)

    def emit(self, wall, mono, fields):
        # A queued MQTT observation may also predate the first good UTC sample.
        if self.anchor and mono <= self.anchor[0]:
            wall = mono + self.anchor[1]
        offset = wall - mono
        if self.offset is not None and abs(offset - self.offset) >= SECOND // 2:
            self.mark("clock-step", wall, mono, offset - self.offset)
        self.offset = offset
        if isinstance(self.log, Capture):
            self.log.record(bytes.fromhex(fields[0]), wall, mono)
        else:
            append_health(self.log, wall, *fields)

    def mark(self, reason, wall, mono, delta=0):
        day, tod = stamp(wall)
        detail = f"monotonic_ns={mono} delta_ns={delta:+d}"
        if isinstance(self.log, Capture):
            elapsed = (mono - self.log.start) / SECOND
            self.log.file.write(f"=== fine-time listener {reason} {day} {tod} UTC "
                                f"elapsed={elapsed:.3f} {detail} ===\n")
        else:
            append_health(self.log, wall, PREFIX + "/clock", f"{reason} {detail}")

    def tick(self):
        if isinstance(self.log, Capture):
            self.log.follow()
        else:
            self.log.refresh()
        # Sample *after* observing the flag. The clock may just have jumped.
        ready = self.synced or SYNCED.exists()
        now = time.monotonic_ns()
        expired = self.pending and (now - self.start >= self.WAIT or
                                    self.rows >= self.MAX_ROWS or
                                    self.pending.tell() >= self.MAX_BYTES)
        if not self.synced and (ready or expired):
            wall = time.time_ns()
            if ready:
                self.anchor = now, wall - now
            self.synced, self.provisional = ready, not ready
            if self.pending:
                self.pending.seek(0)
                for i, line in enumerate(self.pending):
                    raw, mono, *fields = json.loads(line)
                    if i == 0:
                        first = mono + self.anchor[1] if ready else raw
                        self.mark("backfilled" if ready else "unsynced", first, mono, first - raw)
                    self.emit(raw, mono, fields)
                # Retain the staging file on any replay or sync error.
                durable(self.log.file)
                sync_directory(self.log.path.parent)
                self.pending.close()
                self.pending = None
                self.name.unlink()
            if ready:
                delta = wall - now - self.offset if self.offset is not None else 0
                self.mark("clock-sync", wall, now, delta)
                self.offset = wall - now
        if now >= self.next_sync:
            durable(self.pending or self.log.file)
            if self.pending:
                sync_directory(self.log.path.parent)
            self.next_sync = now + 10 * SECOND

    def close(self):
        try:
            if self.pending:
                self.pending.close()
        finally:
            self.log.close()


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
        log = Timeline(Capture(path, start))
        while True:
            try:
                n = port.in_waiting
                data = port.read(n) if n else b""
            except (OSError, serial.SerialException):
                snapshot(run, "serial_error", last, count)
                raise serial.SerialException("serial receive failed")
            now = time.monotonic_ns()
            if data:
                log.record(time.time_ns(), now, data.hex())
                last = now / 1e9
                count += len(data)
            if now >= due:
                log.tick()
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
    clean = payload.replace("\0", "\\x00").replace("\r", "\\r").replace("\n", "\\n")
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
        events.put((time.time_ns(), time.monotonic_ns(), PREFIX + "/status", "online"))

    def message(c, userdata, m):
        # A retained replay must never masquerade as a new field measurement.
        if not m.retain:
            events.put((time.time_ns(), time.monotonic_ns(), m.topic, m.payload.decode(errors="replace")))

    def disconnected(c, userdata, rc):
        events.put((time.time_ns(), time.monotonic_ns(), PREFIX + "/status", "offline"))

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
        if event and event[2] == PREFIX + "/status":
            due = announce = 0
        try:
            if log is None:
                log = Timeline(Log(path))
            if event:
                log.record(*event)
            if now < due:
                continue
            log.tick()
            state = health(RUN, device, now, shutil.disk_usage(path.parent).free)
            if state != prior or now >= announce:
                log.record(time.time_ns(), time.monotonic_ns(), PREFIX + "/health", state)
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
