// Host oracle for the RS485 INFO payload decoders, pinned to the REAL
// firmware code: it includes ../includes/pylontech_protocol.h and calls
// rs485_parse_analog_info() / rs485_parse_alarm_info() - the same functions
// pylontech_rs485.h uses - so breaking the firmware decode breaks this test.
//
// Fixtures are crafted per the layout tables in
// docs/PROTOCOL_REFERENCE.md ("CID2=0x42 Analog Data Response" /
// "CID2=0x44 Alarm Data Response"), including the documented gotchas:
// extra cells/temps beyond the 16/6 storage caps are skipped (tail fields
// must still land at the right offset), a truncated analog frame must not
// commit anything, short alarm frames must also fail atomically,
// and balancing bitmaps only
// count when the Balance On bit is set.
//
// Build & run (any host compiler, any platform):
//   cd firmware/deye-site-v2/esphome
//   clang++ -std=gnu++20 -Iincludes -o /tmp/rs485_info_test tests/test_rs485_info_decode.cpp
//   /tmp/rs485_info_test ; echo "exit=$?"   (exit 0 = pass)

#include <cstdio>
#include <cmath>
#include <string>
#include "pylontech_protocol.h"
#include "fixtures/pylontech_frame_fixtures.h"  // ANALOG_FULL/ALARM_FULL live here now

static int failures = 0;

static void check(bool ok, const char* what) {
    if (!ok) {
        failures++;
        printf("FAIL: %s\n", what);
    }
}

static void check_float(float got, float want, const char* what) {
    if (std::fabs(got - want) > 0.01f) {
        failures++;
        printf("FAIL: %s got=%.3f want=%.3f\n", what, got, want);
    }
}

static void check_str(const std::string& got, const char* want, const char* what) {
    if (got != want) {
        failures++;
        printf("FAIL: %s got='%s' want='%s'\n", what, got.c_str(), want);
    }
}

// ---------------------------------------------------------------- 0x42 ----


static void test_analog_full() {
    BatteryData out;
    Rs485AnalogResult r = rs485_parse_analog_info(ANALOG_FULL, out);
    check(r.status == Rs485AnalogStatus::Ok, "analog full: status Ok");
    check(r.cells_read == 10 && r.num_cells == 10, "analog full: cells_read");
    check(r.temps_read == 4 && r.num_temps == 4, "analog full: temps_read");
    check(r.current_read && r.voltage_read && r.remain_read && r.total_read && r.cycles_read,
          "analog full: tail flags");
    check_float(out.cell_voltages[0], 3.200f, "analog full: cell 1");
    check_float(out.cell_voltages[9], 3.272f, "analog full: cell 10");
    check_float(out.cell_temps[0], 20.8f, "analog full: temp 1");
    check_float(out.cell_temps[1], 0.0f, "analog full: temp 2");
    check_float(out.cell_temps[2], -10.0f, "analog full: temp 3 sub-zero");
    check_float(out.cell_temps[3], 23.2f, "analog full: temp 4");
    check_float(out.cell_temps[4], -999.0f, "analog full: unset temp stays -999");
    check_float(out.current, -2.00f, "analog full: signed current");
    check_float(out.voltage, 134.31f, "analog full: voltage");
    check_float(out.remain_ah, 80.00f, "analog full: remain");
    check_float(out.total_ah, 200.00f, "analog full: total");
    check(out.cycles == 100, "analog full: cycles");
}

// 17 cells and 7 temps reported: storage caps at 16/6, the extras must be
// skipped so current/voltage/ah/cycles still land at the right offset
static const char* ANALOG_OVERSIZE =
    "0001"
    "11"
    "0C800C880C900C980CA00CA80CB00CB80CC00CC80CD00CD80CE00CE80CF00CF80D00"
    "07"
    "0B7B0B7B0B7B0B7B0B7B0B7B0B7B"
    "0000"
    "0064"
    "0000"
    "00"
    "0000"
    "0000";

static void test_analog_oversize() {
    BatteryData out;
    Rs485AnalogResult r = rs485_parse_analog_info(ANALOG_OVERSIZE, out);
    check(r.status == Rs485AnalogStatus::Ok, "analog oversize: status Ok");
    check(r.cells_read == 16 && r.num_cells == 17, "analog oversize: 16 of 17 cells");
    check(r.temps_read == 6 && r.num_temps == 7, "analog oversize: 6 of 7 temps");
    check_float(out.cell_voltages[15], 3.320f, "analog oversize: 16th cell value");
    check_float(out.voltage, 1.00f, "analog oversize: tail voltage lands after skips");
    check_float(out.current, 0.0f, "analog oversize: tail current");
    check(out.cycles == 0, "analog oversize: tail cycles");
}

static void test_analog_truncated_atomic() {
    // cut right after the pack-voltage field: frame_complete must fail and
    // NOTHING may be committed into out
    std::string data(ANALOG_FULL, 72);
    BatteryData out;
    out.cell_voltages[0] = 9.9f;
    out.total_ah = 5.0f;
    Rs485AnalogResult r = rs485_parse_analog_info(data, out);
    check(r.status == Rs485AnalogStatus::Truncated, "analog truncated: status Truncated");
    check(r.cells_read == 10 && r.temps_read == 4, "analog truncated: partial counts reported");
    check(r.current_read && r.voltage_read && !r.remain_read, "analog truncated: remain missing");
    check_float(out.cell_voltages[0], 9.9f, "analog truncated: out untouched (pre-poison cell)");
    check_float(out.total_ah, 5.0f, "analog truncated: out untouched (pre-poison total)");
}

static void test_analog_bad_hex() {
    std::string badcell = std::string(ANALOG_FULL);
    badcell.replace(6, 4, "GGGG");
    BatteryData out;
    check(rs485_parse_analog_info(badcell, out).status == Rs485AnalogStatus::BadCellVolt,
          "analog bad hex: cell voltage");

    std::string badnum = std::string(ANALOG_FULL);
    badnum.replace(4, 2, "ZZ");
    check(rs485_parse_analog_info(badnum, out).status == Rs485AnalogStatus::BadNumCells,
          "analog bad hex: num_cells");

    check(rs485_parse_analog_info("0001", out).status == Rs485AnalogStatus::TooShort,
          "analog short: TooShort");
    check(rs485_parse_analog_info("", out).status == Rs485AnalogStatus::TooShort,
          "analog empty: TooShort");
}

// ---------------------------------------------------------------- 0x44 ----

// cells: #3 overvolt (0x02), #5 undervolt (0x01 - not an overvolt)
// status: charge_overcurrent (0x02), module voltage 0x01 (pack_undervolt)
// ext: Balance On (0x01), voltage_status 0x2B, SOC alarm and gyro failure,
// mosfets 0x07 (all on), balancing bitmaps 55 (1,3,5,7) / AA (10,12,14,16),
// final state byte 0x0B (Discharge,Charge,Full)

static void test_alarm_full() {
    BatteryData out;
    check(rs485_parse_alarm_info(ALARM_FULL, out), "alarm full: parse ok");
    check(out.overvolt_count == 1, "alarm full: overvolt count");
    check_str(out.overvolt_cells, "3", "alarm full: overvolt cells");
    check(out.balancing_count == 8, "alarm full: balancing count");
    check_str(out.balancing_cells, "1,10,3,12,5,14,7,16",
              "alarm full: balancing cells (per-bit interleave of the two bitmaps "
              "- original iteration order, preserved deliberately)");
    check(out.discharge_mosfet && out.charge_mosfet && out.lmcharge_mosfet, "alarm full: mosfets");
    check_str(out.warnings, "cell_overvolt_alarm,soc_alarm,gyro_failure_alarm,cell_undervolt_5",
              "alarm full: XML warnings and GB cell warning");
    check_str(out.alarms, "cell_overvolt_protect,cell_undervolt_protect,pack_overvolt_protect,charge_overcurrent,pack_undervolt",
              "alarm full: all protects and GB current/voltage statuses");
    check(out.cw_active, "alarm full: cw active");
    check_str(out.cw_cells, "3,5", "alarm full: cw cells");
    check_str(out.state, "Discharge,Charge,Full", "alarm full: state");
}

static void test_alarm_module_overvolt() {
    std::string data = std::string(ALARM_FULL);
    data.replace(50, 2, "02");  // module voltage byte: 0x01 -> 0x02
    BatteryData out;
    check(rs485_parse_alarm_info(data, out), "alarm module-overvolt: parse ok");
    check_str(out.alarms, "cell_overvolt_protect,cell_undervolt_protect,pack_overvolt_protect,charge_overcurrent,pack_overvolt",
              "alarm module-overvolt: pack_overvolt is an alarm from the status byte");
    check_str(out.overvolt_cells, "3", "alarm module-overvolt: rest of decode unchanged");
}

static void test_alarm_state_bits() {
    // 0x10 = Standby
    std::string standby = std::string(ALARM_FULL);
    standby.replace(76, 2, "10");
    BatteryData out;
    check(rs485_parse_alarm_info(standby, out), "alarm states: standby parse ok");
    check_str(out.state, "Standby", "alarm states: 0x10 -> Standby");

    // 0x20 = Shutdown, from the vendor parameter file's mode-text table
    // (BMS073-H17-BL08-16S-en-US.xml - stronger evidence than our own doc,
    // per review). Confirm only if a pack is ever seen in shutdown; normal
    // traffic isn't expected to show the bit (the #36 captures are what
    // test it), so otherwise it stays unconfirmed.
    std::string shutdown = std::string(ALARM_FULL);
    shutdown.replace(76, 2, "20");
    check(rs485_parse_alarm_info(shutdown, out), "alarm states: shutdown parse ok");
    check_str(out.state, "Shutdown", "alarm states: bit 5 (Shutdown) decoded from documented layout");
}

static void test_alarm_balance_gated() {
    // Balance On is bit 0 of the ext byte: 0x02 sets Static Balance instead,
    // so the balancing bitmaps must NOT be counted
    std::string data = std::string(ALARM_FULL);
    data.replace(54, 2, "02");
    BatteryData out;
    check(rs485_parse_alarm_info(data, out), "alarm balance-gated: parse ok");
    check(out.balancing_count == 0, "alarm balance-gated: no balancing without Balance On");
    check_str(out.balancing_cells, "", "alarm balance-gated: cells empty");
    check(out.discharge_mosfet && out.charge_mosfet, "alarm balance-gated: mosfets still read");
    check_str(out.cw_cells, "3,5", "alarm balance-gated: cw unaffected");
}

static void test_alarm_atomic() {
    const std::string good = ALARM_FULL;
    BatteryData out;
    check(rs485_parse_alarm_info(good, out), "alarm seed");
    auto reject = [&](std::string data) {
        check(!rs485_parse_alarm_info(data, out), "bad alarm rejected");
        check(out.soc_alarm && out.cw_cells == "3,5" && out.balancing_count == 8 &&
              out.alarm_info == good && out.alarms.find("pack_undervolt") != std::string::npos,
              "bad alarm preserves previous data");
    };
    for (size_t n = 0; n < good.size(); ++n) reject(good.substr(0, n));
    for (size_t i = 0; i < good.size(); ++i) reject(std::string(good).replace(i, 1, "G"));
    for (size_t pos : {4, 38, 52}) reject(std::string(good).replace(pos, 2, "FF"));
    reject(good + "00");
}

static void test_observed_frames() {
    // Passive Link captures. Its outer protocol differs from the gateway.
    // Test the shared INFO layout and keep the original wire checksum.
    auto info = [](const std::string& frame) {
        check(rs485_verify_checksum(frame), "captured checksum");
        return frame.substr(13, frame.size() - 18);
    };
    BatteryData out;
    auto low = info("~8000D5009052000110000000000000000000000000000000000600000000000000000C000000000000040021000010EE0C\r");
    check(rs485_parse_alarm_info(low, out), "low SOC capture");
    check(out.soc_alarm && out.warnings == "soc_alarm" && out.alarms.empty() &&
          !out.cw_active && out.cw_cells.empty() && out.alarm_info == low,
          "SOC alarm never creates a cell 3 warning");
    auto high = info("~8000D5009052000110000000000000000000000002000000000600000000000000000C0101000000000000E7000802EDEA\r");
    check(rs485_parse_alarm_info(high, out), "high cell capture");
    check(!out.soc_alarm && out.warnings == "cell_overvolt_alarm" && out.alarms.empty() &&
          out.cw_cells == "12" && out.overvolt_cells == "12" && out.balancing_cells == "12",
          "real cell 12 warning, balance and Ext[1] agree");
    auto zero = info("~8000D500B07E0003100000000000000000000000000000000000000000000000000000000000000000060B340B2F0B2E0B300B4D0B4B0000000076EE047AA80100080103E8E45E\r");
    out.voltage = 52;
    check(rs485_parse_analog_info(zero, out).status == Rs485AnalogStatus::NoVoltage &&
          out.voltage == 52, "post-reset zeros cannot replace telemetry");
}

// First complete gateway alarm sweep, 2027-01-01 09:02:26 CET.
// Address 02 on the gateway's RS485 poll port. Each payload carries its own pack index.
static void test_gateway_alarm_frames() {
    const std::string replies[] = {
        "~200246009052000010000000000000000000000000000000000600000000000000000C0000000000000000A1000004EE12\r",
        "~200246009052000110000000000000000000000000000000000600000000000000000C0000000000000000A1000004EE11\r",
        "~200246009052000210000000000000000000000000000000000600000000000000000C0000000000000000A1000004EE10\r",
        "~200246009052000310000000000000000000000000000000000600000000000000000C0000000000000000A1000004EE0F\r",
        "~200246009052000410000000000000000000000000000000000600000000000000000C0000000000000000A1000004EE0E\r",
    };
    BatteryData out;
    for (size_t pack = 0; pack < 5; ++pack) {
        const auto& frame = replies[pack];
        check(frame.size() == 100 && frame.starts_with("~200246009052") &&
              rs485_validate_response(frame, 2, pack).empty(), "direct gateway frame");
        auto info = frame.substr(13, frame.size() - 18);
        check(info[3] == static_cast<char>('0' + pack) && rs485_parse_alarm_info(info, out) &&
              out.alarm_info == info, "gateway identity and INFO round trip");
        check(out.alarms.empty() && out.warnings.empty() && !out.cw_active &&
              !out.soc_alarm && !out.balancing_count && out.state == "Float",
              "gateway 16S/6T idle pack");
        check(out.discharge_mosfet && !out.charge_mosfet && !out.lmcharge_mosfet,
              "gateway 0xA1 MOSFET byte, high bits retained only in raw INFO");
    }
}

static void test_alarm_bits() {
    std::string data = std::string(ALARM_FULL).replace(6, 32, 32, '0')
        .replace(48, 4, "0000").replace(54, 24, 24, '0');
    BatteryData out;
    for (int i = 0; i < 12 * 8; ++i) {
        std::string sample = data;
        char mask[3];
        snprintf(mask, sizeof mask, "%02X", 1u << (i % 8));
        sample.replace(54 + 2 * (i / 8), 2, mask);
        check(rs485_parse_alarm_info(sample, out), "one-hot parse");
        std::string warn, protect;
        for (const auto& flag : BMS073_FLAGS)
            if (flag.byte * 8 + flag.bit == i) (flag.protect ? protect : warn) = flag.name;
        check(out.warnings == warn && out.alarms == protect && out.alarm_info == sample,
              "isolated extension bit and severity");
        check(out.soc_alarm == (i == 50) && !out.cw_active && out.balancing_count == 0,
              "no phantom cells or SOC");
        check(out.discharge_mosfet == (i == 64) && out.charge_mosfet == (i == 65) &&
              out.lmcharge_mosfet == (i == 66), "MOSFET isolation");
        if (i >= 72 && i < 88) {
            sample.replace(54, 2, "01");
            check(rs485_parse_alarm_info(sample, out) && out.balancing_count == 1 &&
                  out.balancing_cells == std::to_string(i - 71), "gated balance index");
        }
    }
    data.replace(40, 2, "02").replace(48, 2, "01").replace(62, 2, "01");
    check(rs485_parse_alarm_info(data, out) && out.warnings == "charge_current_alarm,temperature_status_1" &&
          out.alarms == "discharge_overcurrent", "Ext[4] is current, independent of GB fields");
    data.replace(54, 24, 24, 'F');
    check(rs485_parse_alarm_info(data, out) && out.alarms.size() <= 255 && out.warnings.size() <= 255 &&
          out.alarms.ends_with(",...") && out.warnings.ends_with(",...") && out.alarm_info == data,
          "bounded HA summaries retain full raw diagnostics");
}

static void test_alarm_bad_hex() {
    std::string bad = std::string(ALARM_FULL);
    bad.replace(6, 2, "GG");  // cell 1 status
    BatteryData out;
    out.overvolt_count = 42;
    check(!rs485_parse_alarm_info(bad, out), "alarm bad hex: parse fails");
    check(out.overvolt_count == 42, "alarm bad hex: out untouched");
    check(!rs485_parse_alarm_info("00010", out), "alarm short: too short fails");
}

int main() {
    check(std::string(ANALOG_FULL).length() == 86, "analog fixture length (86)");
    check(std::string(ANALOG_OVERSIZE).length() == 126, "analog oversize fixture length (126)");
    check(std::string(ALARM_FULL).length() == 78, "alarm fixture length (78)");

    test_analog_full();
    test_analog_oversize();
    test_analog_truncated_atomic();
    test_analog_bad_hex();
    test_alarm_full();
    test_alarm_module_overvolt();
    test_alarm_state_bits();
    test_alarm_balance_gated();
    test_alarm_atomic();
    test_observed_frames();
    test_gateway_alarm_frames();
    test_alarm_bits();
    test_alarm_bad_hex();
    if (failures == 0) {
        printf("all decoders passed\n");
        return 0;
    }
    printf("%d failures\n", failures);
    return 1;
}
