#pragma once
#include <string>
#include <vector>
#include <cstdint>
#include <cstring>
#include <cerrno>
#include <cstdlib>

// Strict hex parsing with full validation.
// Returns false if the string is empty, contains non-hex characters,
// or causes overflow. Unlike strtol(..., nullptr, 16), this distinguishes
// "ZZ" (invalid) from "00" (valid zero) by checking the endptr.
// Also rejects strtoul's acceptance of leading whitespace and signs
// by requiring every character to be [0-9A-Fa-f] before parsing.
inline bool parse_hex(const std::string& s, unsigned long& out) {
    if (s.empty()) return false;
    for (char c : s) {
        if (!((c >= '0' && c <= '9') || (c >= 'A' && c <= 'F') || (c >= 'a' && c <= 'f')))
            return false;
    }
    char* end = nullptr;
    errno = 0;
    out = strtoul(s.c_str(), &end, 16);
    return errno == 0 && static_cast<size_t>(end - s.c_str()) == s.size();
}

// Decode a Pylontech RS485 temperature field (0.1K units) to Celsius.
// The subtraction must be signed: in 32-bit unsigned arithmetic a
// sub-zero raw value (e.g. 2631 = -10.0C) wraps to ~4.29e8 and the
// -40..100C range filters then drop the reading. Shared with the host
// oracle in ../tests/test_rs485_temp_decode.cpp - change them together.
inline float rs485_temp_to_celsius(unsigned long raw) {
    return ((int32_t)raw - 2731) / 10.0f;
}

// Pylontech CAN frame IDs
static const uint32_t CAN_ID_351 = 0x351;
static const uint32_t CAN_ID_355 = 0x355;
static const uint32_t CAN_ID_359 = 0x359;
static const uint32_t CAN_ID_35C = 0x35C;
static const uint32_t CAN_ID_370 = 0x370;

inline uint16_t can_le_u16(uint8_t b0, uint8_t b1) {
    return (uint16_t)b0 | ((uint16_t)b1 << 8);
}

// RS485 checksum: sum all bytes, take two's complement of low 16 bits
inline std::string rs485_calc_chksum(const std::string& frame) {
    uint32_t total = 0;
    for (char c : frame) total += (uint8_t)c;
    uint16_t chk = (~total + 1) & 0xFFFF;
    char buf[5];
    snprintf(buf, sizeof(buf), "%04X", chk);
    return std::string(buf);
}

// Build Pylontech RS485 command frame
inline std::string rs485_make_cmd(int addr, int cid2, int batt_num) {
    char frame[32];
    char info[3];
    snprintf(info, sizeof(info), "%02X", batt_num);
    int info_hex_len = 2;
    int len_digit_sum = (info_hex_len / 256) + ((info_hex_len / 16) % 16) + (info_hex_len % 16);
    int lchksum = (~len_digit_sum + 1) & 0xF;
    char lenid[5];
    snprintf(lenid, sizeof(lenid), "%X%03X", lchksum, info_hex_len);
    snprintf(frame, sizeof(frame), "20%02X46%02X%s%s", addr, cid2, lenid, info);
    std::string result = "~";
    result += frame;
    result += rs485_calc_chksum(frame);
    result += "\r";
    return result;
}

// Verify Pylontech RS485 response checksum
inline bool rs485_verify_checksum(const std::string& response) {
    if (response.length() < 6) return false;
    std::string frame = response.substr(1, response.length() - 6);
    std::string recv_chk = response.substr(response.length() - 5, 4);
    uint32_t total = 0;
    for (char c : frame) total += (uint8_t)c;
    uint16_t calc = (~total + 1) & 0xFFFF;
    char expected[5];
    snprintf(expected, sizeof(expected), "%04X", calc);
    return recv_chk == std::string(expected);
}

// Validate basic RS485 response structure
inline std::string rs485_validate_response(const std::string& response, int expected_addr, int expected_pack = -1) {
    char msg[64];
    if (response.length() < 18 || response.substr(7, 2) != "00") {
        snprintf(msg, sizeof(msg), "error code=%s len=%d",
                 response.length() >= 9 ? response.substr(7, 2).c_str() : "?", (int)response.length());
        return std::string(msg);
    }
    unsigned long resp_addr_ul;
    if (!parse_hex(response.substr(3, 2), resp_addr_ul)) {
        return std::string("address parse error");
    }
    int resp_addr = (int)resp_addr_ul;
    if (resp_addr != expected_addr) {
        snprintf(msg, sizeof(msg), "address mismatch (expected %d, got %d)", expected_addr, resp_addr);
        return std::string(msg);
    }
    if (!rs485_verify_checksum(response)) {
        return std::string("checksum mismatch");
    }
    if (response.compare(0, 3, "~20") != 0 || response.back() != '\r' || response.substr(5, 2) != "46")
        return "unexpected gateway envelope";
    if (response.find_first_not_of("0123456789ABCDEFabcdef", 1) != response.size() - 1)
        return "invalid envelope hex";
    unsigned long lenid;
    if (!parse_hex(response.substr(9, 4), lenid) || (lenid & 0xFFF) != response.size() - 18 ||
        (lenid & 1) || ((lenid + (lenid >> 4) + (lenid >> 8) + (lenid >> 12)) & 15))
        return "bad LENID";
    // The address identifies the gateway's peer. INFO[1] identifies the pack.
    unsigned long pack;
    if (expected_pack >= 0 && (response.size() < 22 || !parse_hex(response.substr(15, 2), pack) ||
                              pack != static_cast<unsigned long>(expected_pack)))
        return "unexpected pack";
    return "";
}

// Build stack cells string from per-battery cells (e.g., "B0C3,B1C7")
inline std::string build_stack_cells_string(const std::vector<std::string>& batt_cells, int num_batteries) {
    std::string result;
    for (int b = 0; b < num_batteries; b++) {
        const std::string& cells = batt_cells[b];
        if (cells.empty()) continue;
        size_t pos = 0;
        size_t comma_pos;
        while ((comma_pos = cells.find(',', pos)) != std::string::npos) {
            std::string cell = cells.substr(pos, comma_pos - pos);
            if (!result.empty()) result += ",";
            result += "B" + std::to_string(b) + "C" + cell;
            pos = comma_pos + 1;
        }
        std::string cell = cells.substr(pos);
        if (!cell.empty()) {
            if (!result.empty()) result += ",";
            result += "B" + std::to_string(b) + "C" + cell;
        }
    }
    return result;
}

// Per-battery data storage
struct BatteryData {
    float cell_voltages[16] = {};
    float cell_temps[6] = {-999.0f, -999.0f, -999.0f, -999.0f, -999.0f, -999.0f};
    float current = 0.0f;
    float voltage = 0.0f;
    float soc = 0.0f;
    float remain_ah = 0.0f;
    float total_ah = 0.0f;
    int cycles = 0;
    int balancing_count = 0;
    std::string balancing_cells;
    int overvolt_count = 0;
    std::string overvolt_cells;
    std::string alarms;
    std::string warnings;
    std::string state;
    bool charge_mosfet = false;
    bool discharge_mosfet = false;
    bool lmcharge_mosfet = false;
    bool soc_alarm = false;
    std::string alarm_info;
    bool cw_active = false;
    std::string cw_cells;
    bool has_analog = false;
    bool has_alarm = false;
    int analog_poll_failures = 0;
    bool analog_poll_alarm = false;
    int alarm_poll_failures = 0;
    bool alarm_poll_alarm = false;
};

// ---------------------------------------------------------------------------
// RS485 INFO payload decoders (CID2 0x42 analog / 0x44 alarm).
// Pure, host-testable: no ESPHome dependencies. Layouts pinned in
// docs/PROTOCOL_REFERENCE.md ("CID2=0x42 Analog Data Response" /
// "CID2=0x44 Alarm Data Response"). Oracle: ../tests/test_rs485_info_decode.cpp
// - change them together.
//
// The handler in pylontech_rs485.h maps Rs485AnalogResult::status to the
// specific poll failure (bad-hex stage vs truncated frame) and commits
// BatteryData fields only on success, so a failed decode can never
// overwrite good values - keep that split when editing either side.
// ---------------------------------------------------------------------------

enum class Rs485AnalogStatus {
    Ok,
    TooShort,
    BadNumCells,
    BadCellVolt,
    BadTemp,
    BadTail,
    Truncated,
    NoVoltage,
};

struct Rs485AnalogResult {
    Rs485AnalogStatus status = Rs485AnalogStatus::Ok;
    int cells_read = 0;
    int num_cells = 0;
    int temps_read = 0;
    int num_temps = 0;
    bool current_read = false;
    bool voltage_read = false;
    bool remain_read = false;
    bool total_read = false;
    bool cycles_read = false;
};

// Decode a 0x42 (analog) INFO payload. `data` is the INFO section with the
// trailing CHKSUM stripped, exactly as the handler extracts it. On Ok the
// decode fields (cell_voltages, cell_temps, current, voltage, remain_ah,
// total_ah, cycles) are written to `out`; on any other status `out` is
// untouched. Extra cells/temps beyond the 16/6 storage caps are counted
// and skipped so the tail fields still land at the right offset.
// Signed wire convention preserved: current is a signed 16-bit value
// (raw > 0x7FFF wraps negative); temperatures decode via
// rs485_temp_to_celsius (0.1K units, signed subtraction).
inline Rs485AnalogResult rs485_parse_analog_info(const std::string& data, BatteryData& out) {
    Rs485AnalogResult r;
    unsigned long hex_val;

    if (data.length() < 6) {
        r.status = Rs485AnalogStatus::TooShort;
        return r;
    }

    size_t idx = 4;
    if (!parse_hex(data.substr(idx, 2), hex_val)) {
        r.status = Rs485AnalogStatus::BadNumCells;
        return r;
    }
    int num_cells = (int)hex_val;
    r.num_cells = num_cells;
    idx += 2;
    int reported_cells = num_cells;

    float temp_cell_voltages[16] = {};
    float temp_cell_temps[6] = {-999.0f, -999.0f, -999.0f, -999.0f, -999.0f, -999.0f};
    float temp_current = 0.0f, temp_voltage = 0.0f;
    float temp_remain_ah = 0.0f, temp_total_ah = 0.0f;
    int temp_cycles = 0;
    // completeness tracking: a truncated frame must not be committed,
    // or missing fields overwrite good values with zeros
    int num_temps = 0;
    bool temp_count_read = false;

    for (int cell = 0; cell < num_cells && cell < 16 && data.length() >= idx + 4; cell++) {
        if (!parse_hex(data.substr(idx, 4), hex_val)) {
            r.status = Rs485AnalogStatus::BadCellVolt;
            return r;
        }
        temp_cell_voltages[cell] = hex_val / 1000.0f;
        idx += 4;
        r.cells_read++;
    }
    idx += (reported_cells > 16) ? (reported_cells - 16) * 4 : 0;

    if (data.length() >= idx + 2) {
        if (!parse_hex(data.substr(idx, 2), hex_val)) {
            r.status = Rs485AnalogStatus::BadTemp;
            return r;
        }
        num_temps = (int)hex_val;
        r.num_temps = num_temps;
        idx += 2;
        temp_count_read = true;
        int reported_temps = num_temps;
        for (int t = 0; t < num_temps && t < 6 && data.length() >= idx + 4; t++) {
            if (!parse_hex(data.substr(idx, 4), hex_val)) {
                r.status = Rs485AnalogStatus::BadTemp;
                return r;
            }
            temp_cell_temps[t] = rs485_temp_to_celsius(hex_val);
            idx += 4;
            r.temps_read++;
        }
        idx += (reported_temps > 6) ? (reported_temps - 6) * 4 : 0;
    }

    if (data.length() >= idx + 4) {
        if (!parse_hex(data.substr(idx, 4), hex_val)) {
            r.status = Rs485AnalogStatus::BadTail;
            return r;
        }
        int raw = (int)hex_val;
        if (raw > 0x7FFF) raw -= 0x10000;
        temp_current = raw / 100.0f;
        idx += 4;
        r.current_read = true;
    }
    if (data.length() >= idx + 4) {
        if (!parse_hex(data.substr(idx, 4), hex_val)) {
            r.status = Rs485AnalogStatus::BadTail;
            return r;
        }
        temp_voltage = hex_val / 100.0f;
        idx += 4;
        r.voltage_read = true;
    }
    if (data.length() >= idx + 4) {
        if (!parse_hex(data.substr(idx, 4), hex_val)) {
            r.status = Rs485AnalogStatus::BadTail;
            return r;
        }
        temp_remain_ah = hex_val / 100.0f;
        idx += 4;
        r.remain_read = true;
    }
    if (r.remain_read) idx += 2;  // custom byte between remain and total capacity
    if (data.length() >= idx + 4) {
        if (!parse_hex(data.substr(idx, 4), hex_val)) {
            r.status = Rs485AnalogStatus::BadTail;
            return r;
        }
        temp_total_ah = hex_val / 100.0f;
        idx += 4;
        r.total_read = true;
    }
    if (data.length() >= idx + 4) {
        if (!parse_hex(data.substr(idx, 4), hex_val)) {
            r.status = Rs485AnalogStatus::BadTail;
            return r;
        }
        temp_cycles = (int)hex_val;
        r.cycles_read = true;
    }

    // all reported sections must have been read before committing;
    // a truncated frame would otherwise zero out live values and
    // clear an active poll alarm
    bool frame_complete = r.cells_read == (num_cells < 16 ? num_cells : 16)
        && temp_count_read
        && r.temps_read == (num_temps < 6 ? num_temps : 6)
        && r.current_read && r.voltage_read && r.remain_read
        && r.total_read && r.cycles_read;
    if (!frame_complete) {
        r.status = Rs485AnalogStatus::Truncated;
        return r;
    }

    // A real post-reset 0x42 returned a valid checksum and zero for all
    // cell and pack voltages. It cannot establish telemetry freshness.
    bool any_voltage = false;
    for (int i = 0; i < r.cells_read; ++i) any_voltage |= temp_cell_voltages[i] > 0;
    if (!any_voltage || temp_voltage == 0) {
        r.status = Rs485AnalogStatus::NoVoltage;
        return r;
    }

    memcpy(out.cell_voltages, temp_cell_voltages, sizeof(temp_cell_voltages));
    for (int t = 0; t < 6; t++) out.cell_temps[t] = temp_cell_temps[t];
    out.current = temp_current;
    out.voltage = temp_voltage;
    out.remain_ah = temp_remain_ah;
    out.total_ah = temp_total_ah;
    out.cycles = temp_cycles;
    return r;
}

// Production profile. Keep the general INFO reader separate from the
// 16S/6T gateway contract. Zero remaining capacity is a real empty pack.
inline bool gateway_analog_valid(const Rs485AnalogResult& r, const BatteryData& b) {
    if (r.status != Rs485AnalogStatus::Ok || r.num_cells != 16 || r.num_temps != 6 ||
        b.total_ah <= 0 || b.remain_ah > b.total_ah || b.voltage <= 0.1f || b.voltage > 100.0f) return false;
    for (float v : b.cell_voltages) if (v <= 0.1f || v > 5.0f) return false;
    for (float t : b.cell_temps) if (t <= -40.0f || t >= 100.0f) return false;
    return true;
}

// Shoto BMS073-H17-BL08-16S-en-US.xml, teleSignal_Group / Ext_Bit.
// Zero-based byte positions in the extension, NOT ASCII hex offsets.
// Keep the Warn/Protect distinction even for rare protections.
struct Bms073Flag {
    uint8_t byte;
    uint8_t bit;
    bool protect;
    const char* name;
};

static constexpr Bms073Flag BMS073_FLAGS[] = {
    {0, 2, true, "static_balance_timeout"},
    {1, 0, false, "cell_overvolt_alarm"},
    {1, 1, true, "cell_overvolt_protect"},
    {1, 2, false, "cell_undervolt_alarm"},
    {1, 3, true, "cell_undervolt_protect"},
    {1, 4, false, "pack_overvolt_alarm"},
    {1, 5, true, "pack_overvolt_protect"},
    {1, 6, false, "pack_undervolt_alarm"},
    {1, 7, true, "pack_undervolt_protect"},
    {2, 0, false, "charge_overtemp_alarm"},
    {2, 1, true, "charge_overtemp_protect"},
    {2, 2, false, "charge_undertemp_alarm"},
    {2, 3, true, "charge_undertemp_protect"},
    {2, 4, false, "discharge_overtemp_alarm"},
    {2, 5, true, "discharge_overtemp_protect"},
    {2, 6, false, "discharge_undertemp_alarm"},
    {2, 7, true, "discharge_undertemp_protect"},
    {3, 0, false, "environment_overtemp_alarm"},
    {3, 1, true, "environment_overtemp_protect"},
    {3, 2, false, "environment_undertemp_alarm"},
    {3, 3, true, "environment_undertemp_protect"},
    {3, 4, true, "mosfet_overtemp_protect"},
    {3, 6, false, "fire_alarm"},
    {3, 7, false, "mosfet_overtemp_alarm"},
    {4, 0, false, "charge_current_alarm"},
    {4, 1, true, "charge_current_protect"},
    {4, 2, true, "secondary_charge_current_protect"},
    {4, 3, false, "discharge_current_alarm"},
    {4, 4, true, "discharge_current_protect"},
    {4, 5, true, "secondary_discharge_current_protect"},
    {4, 6, true, "short_circuit_protect"},
    {4, 7, true, "reverse_connection_protect"},
    {5, 0, true, "charge_current_lock"},
    {5, 1, true, "discharge_current_lock"},
    {5, 2, true, "short_circuit_lock"},
    {6, 2, false, "soc_alarm"},
    {6, 3, false, "zero_calibration_needed"},
    {6, 4, false, "gyro_uncalibrated"},
    {6, 5, true, "gyro_locked"},
    {7, 0, false, "voltage_difference_failure"},
    {7, 1, false, "ntc_failure"},
    {7, 2, false, "afe_failure"},
    {7, 3, false, "charge_mosfet_failure"},
    {7, 4, false, "discharge_mosfet_failure"},
    {7, 5, false, "communication_anti_theft"},
    {7, 6, false, "current_acquisition_failure"},
    {7, 7, false, "gyro_failure_alarm"},
};

// Keep MQTT summaries within HA's 255-character state limit. The complete
// INFO field remains available even if a large fault set exceeds this.
inline void append_alarm_label(std::string& list, const std::string& label) {
    if (list.size() >= 4 && list.compare(list.size() - 4, 4, ",...") == 0) return;
    if (list.empty() && label.size() <= 255) { list = label; return; }
    if (list.size() + 1 + label.size() > 251) {
        list += ",...";
        return;
    }
    if (!list.empty()) list += ",";
    list += label;
}

// 0x44 INFO = flags, pack, counted cells, counted temperatures, current,
// pack voltage, extension count, 11 status bytes and one mode byte.
// Validate the entire layout before modifying out. In particular a short
// record must never look like a healthy poll with the last byte as mode.
inline bool rs485_parse_alarm_info(const std::string& data, BatteryData& out) {
    uint8_t bytes[3 + 16 + 1 + 6 + 3 + 12];
    const size_t size = data.size() / 2;
    if (data.size() % 2 || size < 19 || size > sizeof(bytes)) return false;
    for (size_t i = 0; i < size; ++i) {
        unsigned long value;
        if (!parse_hex(data.substr(2 * i, 2), value)) return false;
        bytes[i] = static_cast<uint8_t>(value);
    }
    const size_t cells = bytes[2];
    if (!cells || cells > 16 || 3 + cells >= size) return false;
    const size_t temps = bytes[3 + cells];
    const size_t status = 4 + cells + temps;
    if (temps > 6 || size != status + 3 + 12 || bytes[status + 2] != 12) return false;
    const auto* ext = &bytes[status + 3];

    out.alarm_info = data;
    out.alarms.clear();
    out.warnings.clear();
    out.overvolt_cells.clear();
    out.overvolt_count = 0;
    out.cw_cells.clear();
    out.balancing_cells.clear();
    out.balancing_count = 0;
    out.state.clear();

    for (const auto& flag : BMS073_FLAGS) {
        if (ext[flag.byte] & (1u << flag.bit))
            append_alarm_label(flag.protect ? out.alarms : out.warnings, flag.name);
    }
    out.soc_alarm = (ext[6] & 0x04) != 0;
    out.discharge_mosfet = (ext[8] & 1) != 0;
    out.charge_mosfet = (ext[8] & 2) != 0;
    out.lmcharge_mosfet = (ext[8] & 4) != 0;

    // Legacy cw_* MQTT keys now describe actual nonzero GB cell statuses.
    // These are independent of balancing and of the LCD abbreviation CW.
    for (size_t i = 0; i < cells; ++i) {
        const auto code = bytes[3 + i];
        if (!code) continue;
        append_alarm_label(out.cw_cells, std::to_string(i + 1));
        if (code == 2) {
            ++out.overvolt_count;
            append_alarm_label(out.overvolt_cells, std::to_string(i + 1));
        } else if (code == 1) {
            append_alarm_label(out.warnings, "cell_undervolt_" + std::to_string(i + 1));
        } else {
            append_alarm_label(out.warnings, "cell_status_" + std::to_string(i + 1));
        }
    }
    out.cw_active = !out.cw_cells.empty();
    for (size_t i = 0; i < temps; ++i) {
        if (bytes[4 + cells + i])
            append_alarm_label(out.warnings, "temperature_status_" + std::to_string(i + 1));
    }

    // Preserve the established GB current / pack alarm policy separately
    // from Ext_Bit severities. Leave undocumented codes explicitly visible.
    const auto current = bytes[status], voltage = bytes[status + 1];
    if (current) append_alarm_label(out.alarms, current == 2 ? "charge_overcurrent" :
        current == 1 ? "discharge_overcurrent" : "unknown_current_status");
    if (voltage) append_alarm_label(out.alarms, voltage == 1 ? "pack_undervolt" :
        voltage == 2 ? "pack_overvolt" : "unknown_voltage_status");

    if (ext[0] & 1) {
        for (size_t bit = 0; bit < 8; ++bit) {
            for (size_t bank = 0; bank < 2; ++bank) {
                size_t index = bit + 8 * bank;
                if (index < cells && (ext[9 + bank] & (1u << bit))) {
                    ++out.balancing_count;
                    append_alarm_label(out.balancing_cells, std::to_string(index + 1));
                }
            }
        }
    }
    static constexpr const char* modes[] = {
        "Discharge", "Charge", "Float", "Full", "Standby", "Shutdown"
    };
    for (size_t i = 0; i < 6; ++i)
        if (ext[11] & (1u << i)) append_alarm_label(out.state, modes[i]);
    if (ext[11] & 0xC0) append_alarm_label(out.state, "Unknown");
    if (!ext[11]) out.state = "Idle";
    return true;
}
