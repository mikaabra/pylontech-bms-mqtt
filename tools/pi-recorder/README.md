# Passive Pi Link recorder

This recorder is independent of the ESPHome sniffer. It reads the master-end FT232R adapter at 9600 8N1. A separate service logs the ESPHome and gateway MQTT traffic. Neither service sends serial commands. Leave the ESP32 USB console closed.

## Format and timing

Each data row keeps the existing four fields.

```text
HH:MM:SS.mmm elapsed_seconds byte_count hex_bytes
```

The capture starts a new section at process start, first bytes in a rotated file and UTC date changes. Lines beginning with `===` carry the reason, UTC date and time, and elapsed seconds. Only a start resets the elapsed clock. Preserve the file order and skip these lines when decoding bytes. Reset incomplete frame buffers at a process restart. A frame can cross a day or rotation boundary. Keep both adjacent files for reconstruction.

The timestamp describes receipt of a chunk. Seconds and fractions come from one UTC clock sample. Use the monotonic second column to measure gaps within a run. In older sections a wall timestamp can appear one second early and the elapsed clock also depends on system time. Check for clock steps before comparing historical events.

The health log keeps UTC ISO timestamps, topic and value. The monitor ignores retained MQTT replays. A quiet broker can take a full telemetry cycle to populate the log. See `TOPICS` for the subscribed measurements. The monitor publishes only under `bms-link-recorder/`.

## Cold starts and interrupted appends

The listener reads immediately, even when the Pi has no usable wall clock. Both processes keep their watchdogs and the live MQTT health path running. Until systemd-timesyncd creates `/run/systemd/timesync/synchronized`, each writer stores observations in a private `<log>.startup-*` file beside its log. An empty or quiet main log is expected during this interval. Use the heartbeat to check capture progress.

On first sync, the writer computes each staged receipt time as the UTC anchor minus the monotonic interval since receipt. A `backfilled` marker gives the correction applied to the first record. The original serial data, chunk boundaries and elapsed times are preserved. The writer syncs the destination before removing the staging file. Clock markers in the health log use the local topic `bms-link-recorder/clock` and do not generate MQTT traffic.

If synchronization is still missing after 90 seconds, 4,096 records or 2 MiB (checked after each record), the writer releases the staged rows with an `unsynced` marker and continues logging provisional times. Treat those wall times as unverified until a `clock-sync` marker arrives. For a capture, use the marker's UTC plus the difference between row and marker elapsed seconds within that run. Preserve file order. A `clock-step` marks a change of at least 0.5 seconds in wall time relative to the monotonic clock. A later sync or clock step never rewrites earlier rows. Only the listener's `start` marker resets frame assembly.

On opening either file, the writer takes a nonblocking exclusive lock and checks for a final newline. It saves any unterminated suffix, including zero padding, verbatim in a private `<log>.torn-*` file. It syncs the saved file and directory before removing that suffix from the open log. It leaves complete rows and historical interior damage alone. The regular sync interval is ten seconds. An abrupt shutdown can still lose buffered data.

Keep any surviving sidecars with the incident records. They are outside logrotate. Startup files contain JSON lines of raw wall nanoseconds, monotonic nanoseconds, then capture hex or MQTT topic and payload. A crash during replay can leave a partly duplicated staging file. Compare it with the destination before any manual recovery. Do not mix monotonic epochs across boots. Neither process automatically injects old fragments into a new session.

## Interpreting health

Check retained `status` first. The monitor sets a last will of `offline`. When online it reports `health` on change and once a minute. Check the heartbeat age independently if the broker itself has restarted. No HA automation or phone notification is installed.

| Health | Meaning |
| --- | --- |
| ok | Listener heartbeat and incoming bytes are recent. No frame validation is implied. |
| rx_silent | Listener is alive but has no bytes yet or none for five seconds. Compare the independent sniffer frame counter and slot watchdog before concluding the bus went silent. |
| adapter_missing / serial_error | Check the by-ID symlink, USB connection and service journal. |
| no_heartbeat / stalled | Missing or invalid heartbeat, or its age reached six seconds. Check the capture service. |
| low_storage / storage_error | Less than 1 GiB free, or a file operation failed. Preserve incident data before cleanup. |

Both services send systemd watchdog notifications. The capture service continues heartbeats during bus silence. Broker loss cannot restart the serial reader. The monitor checks the capture heartbeat in tmpfs. For local checks use the following commands.

```sh
systemctl show sniff-capture bms-mqtt-logger -p ActiveState -p NRestarts -p WatchdogTimestamp
cat /run/sniff-capture/heartbeat.json
journalctl -u sniff-capture -u bms-mqtt-logger -n 25
tail -n 5 ~/bms-health.log
```

## Deployment

Use a Debian Pi with systemd credentials, logrotate, Python 3, pyserial 3.5 and paho-mqtt 1.6.x. The service account needs serial port permissions and write access to its home directory. Use a private staging directory. Never commit credentials, captures, rendered files or site identifiers.

1. Back up the current units, executable and rotation policy outside the repository with root-only access. Preserve the current logs. Confirm which adapter is the master-port FT232R by comparing `readlink -f` and the existing device. Never start a second reader on the physical port.
2. In the staged source directory run `python3 -B -m unittest -v`. Set `CAPTURE_FIXTURE` to a bounded copy of an existing capture to exercise replay. The Linux serial test uses a pseudo-terminal.
3. Put broker settings in `/etc/bms-recorder/broker.json` as root, mode 0600, parent 0700. Use a JSON object with fields `host`, `port`, `user`, `password`. Use credentials with access to the subscribed topics and publish access to the two recorder topics. Test connectivity without logging passwords.
4. Set `DEVICE` to the verified absolute FT232R by-ID path. Run as the service account, using sudo for the system files.

```sh
set -eu
umask 077
python3 -B render.py "$(id -un)" "$DEVICE" rendered
sudo systemd-analyze verify rendered/*.service
sudo install -d -m 0755 /opt/bms-recorder
sudo install -m 0644 recorder.py /opt/bms-recorder/
sudo install -m 0644 rendered/bms-captures /etc/logrotate.d/bms-captures
sudo logrotate -d /etc/logrotate.d/bms-captures
```

Confirm the dry run handles both paths. Rotation uses rename/create and delayed compression. The active file descriptor stays open until a replacement is available. The next older file is normally `.1`, with compressed files from `.2.gz` onward. A first transition from immediate compression can leave older compressed archives in place. Keep the existing size and retention limits of 512 MiB × 6 and 32 MiB × 8.

5. Arrange a short recording handover outside an incident. The service restart can lose a partial frame. Watch the ESPHome side independently. Install the units and restart once.

```sh
sudo install -m 0644 rendered/*.service /etc/systemd/system/
sudo systemctl daemon-reload
sudo systemctl enable sniff-capture bms-mqtt-logger
sudo systemctl restart sniff-capture bms-mqtt-logger
```

6. Verify both processes remain active beyond their watchdog intervals, both files grow, the capture date marker is correct, the serial stream contains valid request/reply pairs and the gateway topics are populated. On failure restore the backed-up executable, both units and rotation policy with their original permissions, reload systemd and restart the affected services. Leave captures in place. Check for stale MQTT health values if reverting to a version without a monitor.
