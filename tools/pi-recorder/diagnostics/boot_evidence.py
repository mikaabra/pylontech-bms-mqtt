"""Small, private boot records. Never reads serial ports or broker credentials."""
import json
import os
from pathlib import Path
import re
import sys
import time
from uuid import UUID


KEEP = 16


def sync_dir(path):
    fd = os.open(path, os.O_RDONLY | os.O_DIRECTORY)
    try:
        os.fsync(fd)
    finally:
        os.close(fd)


def save(path, data, mode=0o600):
    tmp = path.with_suffix(path.suffix + ".tmp")
    with tmp.open("wb") as f:
        os.fchmod(f.fileno(), mode)
        f.write(data)
        f.flush()
        os.fsync(f.fileno())
    tmp.replace(path)
    sync_dir(path.parent)


def optional(path):
    try:
        return Path(path).read_bytes()
    except OSError as err:
        print(f"Unavailable: {err}", file=sys.stderr)
        return None


def encode(data):
    return (json.dumps(data, sort_keys=True) + "\n").encode()


def collect(root, runtime, boot, fsck, reset, watchdog):
    folder = root / boot
    folder.mkdir(mode=0o700, exist_ok=True)
    index = root / "index.json"
    state = json.loads(index.read_bytes()) if index.exists() else {"boots": [], "restarts": 0}
    boots = state["boots"]
    previous = None
    if not boots or boots[-1] != boot:
        if boots:
            state["restarts"] += 1
        boots.append(boot)
    if len(boots) > 1:
        previous = (root / boots[-2] / "stop.json").is_file()
    # A previous invocation may have captured the early log before it disappeared.
    log = folder / "fsck.log"
    if not log.exists() and fsck is not None:
        save(log, fsck)
    evidence = folder / "boot.json"
    if evidence.exists():
        report = json.loads(evidence.read_bytes())
    else:
        status = re.search(rb"fsck exited with status code (\d+)", log.read_bytes()) if log.exists() else None
        report = dict(boot_id=boot, restarts=state["restarts"], previous_stop_seen=previous,
                      reset_flags=("0x" + reset.hex()) if reset else None,
                      watchdog_bootstatus=watchdog.decode().strip() if watchdog else None,
                      fsck_exit=int(status[1]) if status else None,
                      observed_uptime_s=int(time.clock_gettime(time.CLOCK_BOOTTIME)))
        save(evidence, encode(report))
    # A unit stop and start during this boot must not look like a subsequent shutdown.
    (folder / "stop.json").unlink(missing_ok=True)
    sync_dir(folder)
    expired = boots[:-KEEP]
    state["boots"] = boots[-KEEP:]
    save(index, encode(state))
    for old in expired:
        target = root / str(UUID(old))
        for item in ("fsck.log", "boot.json", "stop.json"):
            (target / item).unlink(missing_ok=True)
        try:
            target.rmdir()
        except OSError as err:
            print(f"Kept unexpected files: {err}", file=sys.stderr)
    # Only non-sensitive status goes to the unprivileged reporter.
    public = {k: v for k, v in report.items() if k not in ("boot_id", "observed_uptime_s")}
    save(runtime / "summary.json", encode(public), 0o644)
    print("boot evidence", encode(report).decode().strip())


def main(action):
    root = Path(os.environ["STATE_DIRECTORY"])
    boot = str(UUID(Path("/proc/sys/kernel/random/boot_id").read_text().strip()))
    if action == "stop":
        save(root / boot / "stop.json", encode(dict(uptime_s=time.clock_gettime(time.CLOCK_BOOTTIME))))
    elif action == "start":
        collect(root, Path(os.environ["RUNTIME_DIRECTORY"]), boot,
                optional("/run/initramfs/fsck.log"),
                optional("/proc/device-tree/chosen/bootloader/rsts"),
                optional("/sys/class/watchdog/watchdog0/bootstatus"))
    else:
        raise SystemExit("Expected start or stop")


if __name__ == "__main__":
    main(sys.argv[1])
