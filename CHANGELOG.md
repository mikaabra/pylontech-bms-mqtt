# Changelog

All notable changes to this project will be documented in this file.

The format is based on [Keep a Changelog](https://keepachangelog.com/en/1.0.0/).

---

## [Unreleased]

### Fixed in the v2 gateway

- Corrected BMS073 voltage and SOC flag offsets. Historical CW cell numbers were derived from pack diagnostics. See the [migration notes](docs/PROTOCOL_REFERENCE.md#migration-and-field-verification-2027-01-01) before comparing histories.
- Added all XML warning and protection bits, per-pack SOC and raw INFO topics, and validation of truncated alarms and post-reset zero voltage samples.
- Added CAN force-charge II and full-charge request topics. Fixed first zero flags, module mismatches, missed one-step limit changes and diagnostic accounting for rejected limits and SOC.

### Planned
- Hardware testing with Waveshare ESP32-S3-RS485-CAN board
- Validate ESPHome firmware as drop-in replacement for Python scripts

---

## [2026-01-03] - Balancing Detection Fix & Debug Logging

### Fixed
- **RS485 balancing detection** - Fixed byte offset calculation for balance flags
  - Status section has 3 header bytes (Current, PackVolt, Count) before Ext_Bit data
  - Balance flags at ByteIndex 9-10 are now correctly read from `ext_bit_start + 18`
  - Previously was reading wrong bytes, causing incorrect cell balancing reports
- **ESPHome balancing detection** - Same fix applied to ESPHome config
- **ESPHome CW flag detection** - Added Cell Warning flag detection matching Python script

### Added
- **Debug logging** (`--debug-log FILE`) for RS485 monitor
  - Logs balancing flag changes: `BAL+` (started), `BAL-` (stopped)
  - Logs overvolt flag changes: `OV+`, `OV-`
  - Logs Cell Warning flag changes: `CW+`, `CW-`
  - Logs battery state transitions: `STATE Charge -> Float`
  - Includes cell voltages at time of change
  - Initial state logged on startup (`INIT`)
  - Example output:
    ```
    2026-01-03 08:06:43 B0 INIT  STATE=Full
    2026-01-03 08:15:00 B1 BAL+ C3=3.501V C7=3.502V
    2026-01-03 08:15:00 B1 CW+  C3=3.501V C7=3.502V
    2026-01-03 08:16:00 B1 BAL- C3=3.500V
    2026-01-03 08:20:00 B2 STATE Charge -> Float
    ```
- **CW flag detection** - Added detection for "Cell Warning" flag (correlates with CW=Y on BMS display)
  - Shows in terminal output: `CW=Y: cells [3, 7]` or `CW=N`
  - Raw bytes displayed for protocol analysis
- **MQTT display script** (`mqtt_display.py`) - Console monitor that subscribes to MQTT
  - Provides same console output view as Python scripts after ESP32 migration
  - Shows CAN data, per-battery details, cell voltages, balancing cells, CW flags
  - Usage: `./mqtt_display.py` or `./mqtt_display.py --host 192.168.200.217`
- **Balancing cells list** - MQTT now publishes which specific cells are balancing
  - New topics: `battery{N}/balancing_cells`, `stack/balancing_cells`
  - Format: comma-separated cell numbers (e.g., "3,7,12") or stack format ("B0C3,B1C7")
- **CW flag MQTT publishing** - Added `cw_active` and `cw_cells` topics
  - New topics: `battery{N}/cw_active`, `battery{N}/cw_cells`
- **Overvolt cell tracking** - MQTT now publishes which cells are in overvolt state
  - Per-battery: `battery{N}/overvolt_count`, `battery{N}/overvolt_active`, `battery{N}/overvolt_cells`
  - Stack-level: `stack/overvolt_count`, `stack/overvolt_active`, `stack/overvolt_cells`
  - Format matches balancing cells (e.g., "3,7" for battery, "B0C3,B1C7" for stack)
  - HA discovery for all new sensors
- **Configurable battery count** - Both Python scripts and ESPHome support variable battery counts
  - Python: `--batteries N` CLI arg or `NUM_BATTERIES` env var (default: 3)
  - ESPHome: `num_batteries` substitution in config
- **Modbus-TCP configurability** - Made `deye_modbus2mqtt.py` fully configurable
  - Environment variables: `MQTT_PREFIX`, `DEVICE_ID`, `DEVICE_NAME`, `DEVICE_MODEL`, `DEVICE_MANUFACTURER`
  - CLI arguments: `--mqtt-prefix`, `--device-id`, `--device-name`, etc.
  - Solarman history preservation: `--solarman-prefix`, `--solarman-serial`
  - Entities can match existing Solarman unique_ids for seamless migration

### Changed
- RS485 terminal output now shows raw status bytes with position labels for protocol debugging
- Balancing cells only reported when "Balance On" flag is set (prevents false positives)

### ESPHome
- Added `balancing_cells` and `stack/balancing_cells` MQTT topics (matching Python)
- Added overvolt tracking: `overvolt_count`, `overvolt_active`, `overvolt_cells` (per-battery and stack)
- Self-contained HA discovery - ESPHome now publishes all discovery configs on MQTT connect
- Fixed hardcoded battery count - now uses `num_batteries` substitution
- Fixed ESP-IDF compilation issues (replaced Arduino String with snprintf)
- Added std::set include for alarm/warning handling

---

## [2026-01-02] - Deye Inverter Modbus Support

### Added
- **Deye Inverter Modbus-TCP bridge** (`deye_modbus2mqtt.py`)
  - Polls Deye SG04LP3 (and compatible) inverters via Modbus-TCP gateway
  - 60+ sensors: PV, battery, grid, load, temperatures, energy totals
  - Three scan groups (fast/normal/slow) for efficient polling
  - Can preserve existing HA entity history by using same unique_ids
  - New systemd service: `deye-modbus2mqtt.service`
- Added `pymodbus` to requirements.txt

### Technical Details
- Tested with Deye SUN-12K-SG04LP3-EU via Waveshare Modbus-TCP gateway
- Uses pymodbus 3.x API with keyword arguments
- Temperature registers use offset -100 for Celsius conversion
- 32-bit registers use little-endian word order

---

## [2026-01-01] - RS485 Alarm Decoder Fix & Capacity Monitoring

### Added
- **Battery capacity monitoring** - Added `remain_ah` and `total_ah` sensors to MQTT/Home Assistant
  - These are BMS-reported values (not calculated), same as shown in terminal output
  - New MQTT topics: `battery{N}/remain_ah`, `battery{N}/total_ah`
  - Home Assistant discovery for "Battery N Remaining Capacity" and "Battery N Total Capacity"

### Fixed
- **False alarm reports at 100% SOC** - The alarm decoder was incorrectly reporting
  `module_overvolt` and `module_undervolt` when batteries were fully charged
- Cell overvoltage at 100% SOC is now correctly treated as a warning (informational),
  not an alarm (problem)
- **Balancing detection** - Was incorrectly looking for 0x80 bit in per-cell status bytes.
  Now correctly reads Balance1-16 flags from ByteIndex 9-10 of status section per BMS XML spec

### Added
- **BMS State monitoring** - Shows operating state per battery (Charge, Discharge, Float, Full, Standby, Shutdown)
- **MOSFET status monitoring** - Shows which MOSFETs are on (DCHG, CHG, LMCHG)
  - When MOSFETs are off, battery is isolated from bus and reports open-circuit voltage
  - Explains voltage discrepancies between parallel batteries at different charge states
- New MQTT topics: `battery{N}/state`, `battery{N}/charge_mosfet`, `battery{N}/discharge_mosfet`
- Home Assistant discovery for state sensor and MOSFET binary sensors

### Changed
- Rewrote `decode_alarm_response()` with correct byte/bit positions from BMS XML
- Separated `warnings` (informational) from `protections` (actual problems)
- Only undervolt protections and pack-level issues are now reported as alarms
- Added documentation of the status byte layout from BMS protocol
- Added "Balance On" and "Static Balance" flag reading from ByteIndex 0
- Terminal output now shows state in battery header (e.g., `[Charge]`, `[Float]`)
- Terminal output shows MOSFET status (e.g., `[FETs: DCHG+CHG+LMCHG]` or `[FETs: OFF - ISOLATED]`)

### ESPHome
- **Full feature parity** - ESPHome config now matches all Python script fixes:
  - Fixed balancing detection (reads ByteIndex 9-10, not per-cell 0x80 bit)
  - Added MOSFET status (charge, discharge, lmcharge)
  - Added BMS state (Charge, Discharge, Float, Full, Standby, Shutdown)
  - Added warnings sensor (separate from alarms)
  - Added capacity sensors (remain_ah, total_ah)
  - Separated warnings from alarms (cell_overvolt at 100% SOC is warning, not alarm)

---

## [2025-12-31] - Security & Usability Improvements

### Added
- **LICENSE file** - MIT license for open source distribution
- **Quick Start section** in README - 5-step guide to get running quickly

### Changed
- **systemd services** now run as dedicated `pylon` user instead of root
- **Security hardening** added to systemd services:
  - `NoNewPrivileges=true`
  - `ProtectSystem=strict`
  - `ProtectHome=true`
  - `PrivateTmp=true`
- Installation path changed to `/opt/pylontech-bms-mqtt` for production deployments
- README updated with user creation and installation instructions

### Security
- Services no longer run as root, reducing attack surface
- Dedicated service user `pylon` with minimal permissions (dialout, can groups only)

---

## [2025-12-31] - ESPHome Full Implementation

### Changed
- **ESPHome Configuration** - Complete rewrite to match Python scripts exactly
  - Full CAN decoding (0x351, 0x355, 0x359, 0x370 frames)
  - Full RS485 decoding (analog data + alarms)
  - RS485 temperature reading (6 sensors per battery)
  - RS485 per-battery current measurement
  - Stack totals calculation (voltage, current, cell min/max)
  - Alarm and protection flag decoding
  - Balancing status monitoring
  - MQTT topics identical to Python scripts (`deye_bms/` and `deye_bms/rs485/`)
  - Ready as drop-in replacement when ESP32 hardware arrives

---

## [2025-12-31] - Initial Release

### Added
- **CAN Bus Bridge** (`pylon_can2mqtt.py`)
  - Decodes Pylontech CAN protocol (0x351, 0x355, 0x359, 0x370)
  - Publishes to MQTT with Home Assistant auto-discovery
  - Rate limiting with hysteresis to reduce traffic
  - Last Will Testament for availability tracking
  - Auto-reconnect on MQTT/CAN failures

- **RS485 Monitor** (`pylon_rs485_monitor.py`)
  - Reads individual cell voltages (48 cells across 3 batteries)
  - Reads per-battery temperatures (6 sensors each)
  - Reports balancing status per cell
  - Reports alarm conditions and protection flags
  - Cycle count tracking
  - Home Assistant MQTT Discovery integration
  - Configurable polling interval

- **Debug Tools**
  - `pylon_decode.py` - CAN frame decoder with repeat suppression
  - `show_discharge_limits.sh` - Analyze discharge limits from candump logs

- **ESPHome Configuration**
  - Configuration for Waveshare ESP32-S3-RS485-CAN board
  - CAN bus integration at 500kbps
  - RS485 support (prepared for future use)

- **Documentation**
  - README.md with installation and usage instructions
  - HLD.md - High-level architecture design
  - LLD.md - Low-level protocol and implementation details
  - CHANGELOG.md - This file

### Technical Details
- Tested with 3× Shoto SDA10-48200 (16S LFP) in parallel
- Raspberry Pi 4 with Openmoko USB-CAN adapter (gs_usb compatible)
- FTDI USB-RS485 adapter
- paho-mqtt v2.x compatibility
- Python 3.x required

---

## Development Diary

### 2025-12-31

**Session: RS485 MQTT Integration & GitHub Setup**

Started with working CAN and RS485 monitoring scripts. Goal was to add Home Assistant MQTT discovery to the RS485 monitor.

**RS485 MQTT Discovery Implementation:**
- Added `Publisher` class with hysteresis and rate limiting (ported from CAN script)
- Created HA discovery configs for:
  - Stack-level sensors (9 sensors)
  - Per-battery sensors (10 per battery)
  - Individual cell voltages (16 per battery)
  - Temperature sensors (6 per battery)
  - Binary sensors for balancing status
- Total: ~105 entities auto-discovered in Home Assistant
- Added `--quiet` flag for daemon mode
- Fixed message flush delay before disconnect

**Credential Cleanup:**
- Removed hardcoded MQTT credentials from all scripts
- Now uses environment variables: `MQTT_HOST`, `MQTT_PORT`, `MQTT_USER`, `MQTT_PASS`
- Updated ESPHome README with placeholder values
- Created `.gitignore` to exclude secrets and build artifacts

**GitHub Repository Setup:**
- Generated SSH key for Pi
- Created repository: `mikaabra/pylontech-bms-mqtt`
- Initial commit with all scripts and documentation

**Key Decisions:**
- RS485 sensors as separate HA device from CAN sensors (allows future hardware separation)
- 5-second minimum interval for individual cell voltages (reduce HA database load)
- 2mV hysteresis on cell voltages (reduce noise)

**Documentation & Discoverability Improvements:**
- Added `requirements.txt` for easy pip install
- Added ready-to-use systemd service files in `systemd/`
- Expanded README with:
  - Hardware compatibility list (tested batteries, interfaces)
  - Detailed CAN and RS485 setup instructions
  - Comprehensive troubleshooting guide
  - Contributing section
- Added `docs/HLD.md` - High-level design with architecture diagrams
- Added `docs/LLD.md` - Low-level protocol specifications
- Added GitHub topics for discoverability

**Session: ESPHome Full Implementation**

Reviewed ESPHome config and identified gaps compared to Python scripts. Complete rewrite to achieve feature parity.

**ESPHome Changes:**
- Rewrote `esphome/deye-bms-can.yaml` from scratch
- Added full CAN frame decoding matching `pylon_can2mqtt.py`:
  - 0x351: Voltage/current limits
  - 0x355: SOC/SOH
  - 0x359: Status flags
  - 0x370: Cell extremes and temperatures
- Added full RS485 protocol implementation matching `pylon_rs485_monitor.py`:
  - CID2=0x42 analog data (cells, temps, current, SOC, cycles)
  - CID2=0x44 alarm data (protection flags, balancing status)
- Added stack-level calculations:
  - Stack voltage (average of batteries)
  - Stack current (sum of batteries)
  - Stack cell min/max across all batteries
  - Total balancing cell count
- MQTT topic structure now identical to Python scripts
- Uses esp-idf framework for ESP32-S3 compatibility

**Key Implementation Details:**
- RS485 UART on GPIO43 (TX) / GPIO44 (RX)
- CAN on GPIO15 (TX) / GPIO16 (RX) at 500kbps
- 30-second RS485 polling interval
- Configurable via substitutions (num_batteries, pylontech_addr)

**Next Steps:**
- Test with actual ESP32-S3-RS485-CAN hardware when it arrives

**Session: RS485 Alarm Decoder Bug Fix**

User reported false alarms ("overvolt" and "undervolt") at 100% SOC. Investigation revealed:

**Root Cause:**
- Status byte bit interpretation was completely wrong
- Code was treating byte 3 bits as `module_overvolt` (bit 0) and `module_undervolt` (bit 1)
- Actually, bit 0 = Cell OV Alarm, bit 1 = Cell OV Protect (both normal at 100%)
- When status_byte = 0x03, both flags were set, causing false reports

**Investigation Process:**
1. Read BMS XML file (`BMS073-H17-BL08-16S-en-US.xml`) for protocol documentation
2. Found status byte layout: ByteIndex 1 has voltage flags, ByteIndex 2 has temp flags
3. Captured raw RS485 responses to verify byte positions
4. Correlated with display values (OV=Y, OVP=Y = bits 0+1 for Cell OV Alarm+Protect)

**Fix:**
- Rewrote decoder with correct bit meanings from XML
- Separated `warnings` (informational) from `protections` (problems)
- Cell OV at 100% SOC is now a warning, not an alarm
- Only undervolt and pack-level protections are real alarms

**Lesson Learned:**
- Protocol reverse-engineering needs verification against actual device behavior
- BMS XML files contain valuable protocol documentation

---

**Session: Security & Usability Audit**

Reviewed project for reliability, security, and newcomer experience. Identified several improvements.

**Changes Made:**
- Added MIT LICENSE file (was mentioned in README but missing)
- Added Quick Start section - 5 commands to get running
- Rewrote systemd services for security:
  - Run as dedicated `pylon` user (not root)
  - Added systemd hardening options
  - Changed working directory to /opt for production installs
- Updated README with user creation and permission setup

**Security Considerations Reviewed:**
- Credentials already in environment variables (good)
- MQTT TLS not implemented (low priority - typically internal network)
- Input validation present on CAN values (sanity ranges)
- RS485 protocol decoding is defensive

---

*Template for future entries:*

```markdown
### YYYY-MM-DD

**Session: Brief Title**

Summary of what was worked on.

**Changes:**
- Item 1
- Item 2

**Issues Encountered:**
- Issue and resolution

**Next Steps:**
- Planned work
```
