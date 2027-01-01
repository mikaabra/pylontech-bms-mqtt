# Recorder Pi boot diagnostics

These optional services run alongside the passive recorder. Neither uses a serial port. They assume a single recorder Pi per broker, systemd-timesyncd, Debian Python 3 and paho-mqtt 1.6.x. The publisher uses the existing systemd broker credential. Its account must be able to publish to `bms-link-recorder/pi/#` and its own HA discovery topics, and subscribe to `homeassistant/status`.

## What to check after a restart

```sh
sudo journalctl --list-boots
sudo journalctl -b -1 -n 100 --no-pager
sudo journalctl -b -1 -k -o short-monotonic --no-pager
sudo journalctl -b -u pi-boot-evidence -u pi-uptime -o short-monotonic
sudo cat /var/lib/pi-boot-evidence/index.json
sudo ls -l /var/lib/pi-boot-evidence/$(cat /proc/sys/kernel/random/boot_id)
```

Early wall times can be wrong before synchronization. Compare monotonic times within a boot. Use the broker's independently stamped history to cross-check the interval between boots.

The journal drop-in targets 64 MiB total, 8 MiB per file and 1 GiB free space. Files rotate after at most seven days with a 30-day retention limit. Journald removes archived files and can exceed targets while active files are open. A 30-second sync interval reduces exposure to abrupt resets. The last messages before a hang can still be lost.

The root-only evidence directory keeps the last 16 observed boot IDs in observation order. Each directory has a boot report and the original initramfs filesystem check log when present. A stop marker means the service ran its stop hook. It cannot certify a complete shutdown. Reset flags and watchdog boot status are unmodified readings with no inferred cause. A software reboot can also set watchdog reset bits. Only the redacted summary is accessible to the separate publisher.

The HA device **BMS recorder Pi** has three diagnostic sensors.

- **Uptime** measures seconds since OS boot including suspend.
- **Last boot** uses the kernel boot epoch once the first time sync has been observed.
- **Restarts** starts at zero and increments for each subsequent distinct boot observed by the collector. Attributes include filesystem check exit status, reset flags, watchdog boot status, time sync and whether a previous stop was recorded.

The publisher sends non-retained state every minute and on reconnect or HA birth. Allow one publication cycle after discovery. MQTT last will and a three-minute expiry cover disconnects and silent publishers. Compare restarts and uptime to distinguish a Pi reboot from a broker or recorder restart. No HA alert or control is added.

## Install

Review these host-wide journal settings before applying. Test in this directory with `python3 -B -m unittest -v` and check for conflicting local service names, file paths and discovery IDs. Preserve any previous settings. Install the files as root.

```sh
install -d -m 0755 /opt/bms-recorder /etc/systemd/journald.conf.d
install -m 0644 90-pi-diagnostics.conf /etc/systemd/journald.conf.d/
systemctl restart systemd-journald
journalctl --flush
journalctl --sync
journalctl --directory=/var/log/journal/$(cat /etc/machine-id) --verify
install -m 0644 boot_evidence.py pi_uptime.py /opt/bms-recorder/
systemd-analyze verify pi-boot-evidence.service pi-uptime.service
install -m 0644 pi-boot-evidence.service pi-uptime.service /etc/systemd/system/
systemctl daemon-reload
systemctl enable --now pi-boot-evidence.service pi-uptime.service
cat /run/pi-boot-evidence/summary.json
```

Verify the retained discovery and two advancing uptime samples in HA. The boot evidence oneshot stays active with status exited.

## Rollback

Disable and stop only `pi-uptime` and `pi-boot-evidence`. Restore prior unit and journal settings or move these new files outside the configuration directories. Reload systemd and restart journald. Keep the journal and saved boot evidence. If retiring the device, clear only the three retained discovery configurations under `homeassistant/sensor/bms_recorder_pi_{uptime,last_boot,restarts}/config` and `bms-link-recorder/pi/status`. Leave the separate capture and MQTT logger topics intact.
