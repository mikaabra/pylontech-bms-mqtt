"""Report OS uptime independently of the serial reader and MQTT capture process."""
from datetime import datetime, timezone
import json
import os
from pathlib import Path
import threading
import time


BASE = "bms-link-recorder/pi"
DEVICE = "bms_recorder_pi"
SUMMARY = Path("/run/pi-boot-evidence/summary.json")
SYNC = Path("/run/systemd/timesync/synchronized")


def discovery():
    for key, name, extra in [
        ("uptime", "Uptime", dict(device_class="duration", unit_of_measurement="s")),
        ("last_boot", "Last boot", dict(device_class="timestamp")),
        ("restarts", "Restarts", dict(icon="mdi:restart", json_attributes_topic=BASE + "/details")),
    ]:
        uid = DEVICE + "_" + key
        config = dict(name=name, unique_id=uid, default_entity_id="sensor." + uid,
                      device=dict(identifiers=[DEVICE], name="BMS recorder Pi"),
                      entity_category="diagnostic", state_topic=BASE + "/" + key,
                      availability_topic=BASE + "/status", expire_after=180, **extra)
        yield "homeassistant/sensor/" + uid + "/config", json.dumps(config)


def samples():
    yield "uptime", str(int(time.clock_gettime(time.CLOCK_BOOTTIME)))
    synced = SYNC.exists()
    if synced:
        # Kernel boot epoch stays stable across service and broker restarts.
        with open("/proc/stat") as stats:
            epoch = next(int(s.split()[1]) for s in stats if s.startswith("btime "))
        yield "last_boot", datetime.fromtimestamp(epoch, timezone.utc).isoformat()
    try:
        data = json.loads(SUMMARY.read_bytes())
    except (OSError, ValueError):
        data = {}
    if "restarts" in data:
        yield "restarts", str(data.pop("restarts"))
    yield "details", json.dumps(dict(data, clock_synchronized=synced))


def main():
    import paho.mqtt.client as mqtt

    cfg = json.loads((Path(os.environ["CREDENTIALS_DIRECTORY"]) / "broker.json").read_bytes())
    wake = threading.Event()
    client = mqtt.Client()
    client.username_pw_set(cfg["user"], cfg["password"])
    client.will_set(BASE + "/status", "offline", qos=1, retain=True)

    def connected(c, userdata, flags, rc):
        if rc:
            print("broker rejected connection", rc, flush=True)
            return
        c.subscribe("homeassistant/status")
        for topic, payload in discovery():
            c.publish(topic, payload, qos=1, retain=True)
        wake.set()

    def birth(c, userdata, msg):
        if msg.payload == b"online":
            wake.set()

    client.on_connect, client.on_message = connected, birth
    client.connect_async(cfg["host"], int(cfg["port"]), 30)
    client.loop_start()
    while True:
        wake.wait(60)
        wake.clear()
        if client.is_connected():
            client.publish(BASE + "/status", "online", qos=1, retain=True)
            for key, value in samples():
                # No retained measurement may reset HA's expiry after a restart.
                client.publish(BASE + "/" + key, value, qos=0, retain=False)


if __name__ == "__main__":
    main()
