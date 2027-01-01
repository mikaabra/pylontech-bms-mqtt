// Host oracle for the deye-bms-can RS485 handler state machine
// (pylontech_rs485.h) - the external gateway-feedback round, pinned
// permanently at handler level through the stub UART:
//   - feedback P2 #2: ONE checksum-valid-but-unparseable alarm response
//     must NOT drop the battery's previous valid alarms from stack totals;
//     stale data goes unavailable independently of the 10-strike poll-alarm
//     transition in handle_alarm_failure (the reproduced failure was an
//     active pack_undervolt disappearing while the poll alarm stayed OFF).
//   - feedback P2 #3: freshness and the online mark belong to the DECODED
//     branch - repeated checksum-valid-but-unusable analog responses must
//     never keep the channel "online"; the stale clock advances only on
//     real decodes and the poll alarm still counts the failures.
//
// Build & run (from firmware/deye-site-v2/esphome):
//   clang++ -std=gnu++20 -Wall -Wextra -Itests/stubs -iquote ../../shared/esphome \
//     -Iincludes tests/test_pylontech_rs485_handler.cpp -o /tmp/test_rs485_handler \
//     && /tmp/test_rs485_handler

#define USE_MQTT
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "esphome.h"   // host stub umbrella (tests/stubs/esphome.h)
#include "pylontech_rs485.h"
#include "fixtures/pylontech_frame_fixtures.h"

static int failures = 0;

static void check(bool ok, const char* what) {
    if (!ok) {
        failures++;
        printf("FAIL: %s\n", what);
    }
}

static bool seen_topic_payload(const char* suffix, const char* payload) {
    size_t n = strlen(suffix);
    for (size_t i = 0; i < g_pub_topics.size(); i++) {
        if (g_pub_topics[i].size() >= n &&
            g_pub_topics[i].compare(g_pub_topics[i].size() - n, n, suffix) == 0 &&
            g_pub_messages[i] == payload) return true;
    }
    return false;
}

static bool seen_topic_payload_contains(const char* suffix, const char* needle) {
    size_t n = strlen(suffix);
    for (size_t i = 0; i < g_pub_topics.size(); i++) {
        if (g_pub_topics[i].size() >= n &&
            g_pub_topics[i].compare(g_pub_topics[i].size() - n, n, suffix) == 0 &&
            g_pub_messages[i].find(needle) != std::string::npos) return true;
    }
    return false;
}

static void reset_capture() {
    g_pub_messages.clear();
    g_pub_topics.clear();
}

// response frame: "~" + 12-char envelope + DATA + chksum + "\r".
// Envelope carries the expected address at [3..4] and error code "00" at
// [7..8]; data starts at [13] - exactly where the handler cuts it.
// A body of anything-but-data makes checksum validation pass while the
// data section stays unusable: the feedback's "checksum-valid but
// dataless/garbage" class.
static std::string response_frame(const std::string& data) {
    unsigned n = data.size();
    unsigned c = (16 - ((n + (n >> 4) + (n >> 8)) & 15)) & 15;
    char header[13];
    snprintf(header, sizeof header, "20014600%X%03X", c, n);
    std::string body = header + data;
    return "~" + body + rs485_calc_chksum(body) + "\r";
}

static const std::string GOOD_ANALOG =
    "000010" "0C800C800C800C800C800C800C800C80" "0C800C800C800C800C800C800C800C80"
    "060B340B2F0B2E0B300B4D0B4B000014001F40014E2000080103E8";
static const std::string GOOD_ALARM = std::string(ALARM_FULL).replace(2,2,"00").replace(38,2,"060000");

struct TH {
    esphome::uart::UARTComponent uart;
    PylontechRS485 h;
    TH(int count = 1) : h(&uart, "rs/test", count, 1, "rs/test/status") {}
    void feed(const std::string& s) { uart.rx.insert(uart.rx.end(), s.begin(), s.end()); }
};

// one analog poll round at t: arm, TX, feed response, read it up.
// Each tick drains at most 64 bytes.
static void run_analog_cycle(TH& th, const std::string& resp, uint32_t t) {
    g_ms = t;
    th.h.tick();              // state 0 -> 1 (analog gate passes)
    th.h.tick();              // state 1: TX request -> 2
    if (!resp.empty()) th.feed(resp);
    th.h.tick();              // read up to 64 bytes
    th.h.tick();
    if (resp.size() > 128) th.h.tick();
}

// one alarm poll round at t; the caller must have just completed the
// analog cycle at the same t (state 0, analog not due, alarm gate armed)
static void run_alarm_cycle(TH& th, const std::string& resp, uint32_t t) {
    g_ms = t;
    th.h.tick();              // state 0 -> 3
    th.h.tick();              // state 3: TX alarm request -> 4
    if (!resp.empty()) th.feed(resp);
    th.h.tick();
    th.h.tick();              // process + compute_stack_totals -> state 0
}

// ---- 1. one bad alarm frame preserves the previous valid alarms -----------

static void test_bad_alarm_frame_preserves_totals() {
    TH th;
    const std::string good_alarm = response_frame(GOOD_ALARM);
    const std::string bad_alarm = response_frame(std::string(GOOD_ALARM).substr(0, 66));

    // round A: healthy analog + a full alarm frame (pack_undervolt active)
    run_analog_cycle(th, response_frame(GOOD_ANALOG), 40000);
    run_alarm_cycle(th, good_alarm, 40000);
    th.h.publish_data();       // rotate 1: repair stamps + stack values land
    check(seen_topic_payload_contains("stack/alarms", "pack_undervolt"),
          "good frame: stack alarms published with the pack's active alarms");
    check(seen_topic_payload("battery0/alarm_poll_alarm", "OFF"),
          "repair pass stamps the alarm poll OFF (healthy)");

    check(seen_topic_payload("battery0/cw_cells", "3,5") &&
          seen_topic_payload("battery0/soc_alarm", "1") &&
          seen_topic_payload("battery0/alarm_info", GOOD_ALARM.c_str()), "alarm data reaches MQTT");

    // round B: ONE checksum-valid, unparseable alarm response
    reset_capture();
    run_analog_cycle(th, response_frame(GOOD_ANALOG), 70000);
    run_alarm_cycle(th, bad_alarm, 70000);
    th.h.publish_data();       // rotate 2 (stack pass rests)
    th.h.publish_data();       // rotate 3 (stack pass runs)
    check(!seen_topic_payload("stack/alarms", ""),
          "THE PIN: one bad frame does not empty the stack alarms");
    check(seen_topic_payload_contains("battery0/alarm_poll_alarm", "OFF"),
          "the poll alarm is still OFF after a single failure (10-strike rule)");
    check(!seen_topic_payload("battery0/alarm_poll_alarm", "ON"),
          "no premature alarm poll ON");

    // Nine more misses trip the separate alarm. Never emit a false clear.
    reset_capture();
    for (int k = 0; k < 9; k++) {
        uint32_t t = 100000 + k * 30000;
        run_analog_cycle(th, response_frame(GOOD_ANALOG), t);
        run_alarm_cycle(th, bad_alarm, t);
    }
    check(seen_topic_payload("battery0/alarm_poll_alarm", "ON"),
          "ten strikes: the alarm poll alarm goes ON (explicit stale)");
    th.h.publish_data();       // rotate 4
    th.h.publish_data();       // rotate 5: stack pass with has_alarm=false
    th.h.check_stale();
    check(!seen_topic_payload("stack/alarms", "") && seen_topic_payload("stack/alarm_status","offline"),
          "expired alarm data is unavailable, never a false clear");
    reset_capture();
}

// ---- 2. garbage analog responses go stale, never online -------------------

static void test_garbage_analog_goes_stale() {
    TH th;
    const std::string garbage = response_frame(std::string(80, 'G'));

    // ten checksum-valid but unusable analog responses
    for (int k = 0; k < 10; k++)
        run_analog_cycle(th, garbage, 10000 * (k + 1));
    check(seen_topic_payload("battery0/poll_alarm", "ON"),
          "ten unusable analogs trip the poll alarm");
    check(!seen_topic_payload("/status", "online"),
          "THE PIN: garbage responses never marked the channel online");
    check(!seen_topic_payload("/status", "offline"),
          "and no bogus offline claim either - the tracker simply stayed stale");

    // control: one real decode brings the channel online
    run_analog_cycle(th, response_frame(GOOD_ANALOG), 110000);
    check(seen_topic_payload("/status", "online"),
          "a real decode marks the channel online");
    check(seen_topic_payload("battery0/poll_alarm", "OFF"),
          "and the recovery decode clears the poll alarm (OFF published on parse)");

    g_ms = 201000;             // 91 s of silence since the last DECODE
    th.h.check_stale();
    check(seen_topic_payload("/status", "offline"),
          "the stale clock, fed only by decodes, times the channel out");
    reset_capture();
}

static void test_alarm_wire_diagnostics() {
    TH th;
    reset_capture();
    auto expect = [](const char* verdict, const std::string& raw) {
        std::string expected = std::string(verdict) + " ";
        for (unsigned char c : raw) {
            char hex[3];
            snprintf(hex, sizeof hex, "%02X", c);
            expected += hex;
        }
        check(seen_topic_payload("battery0/alarm_frame", expected.c_str()), verdict);
    };
    const auto invalid = response_frame(std::string(GOOD_ALARM).substr(0, 66));
    run_analog_cycle(th, response_frame(GOOD_ANALOG), 40000);
    run_alarm_cycle(th, invalid, 40000);
    th.h.publish_data();
    expect("layout", invalid);
    check(!seen_topic_payload("battery0/alarm_info", GOOD_ALARM.c_str()), "no valid INFO from rejected frame");
    reset_capture();
    const auto valid = response_frame(GOOD_ALARM);
    run_analog_cycle(th, response_frame(GOOD_ANALOG), 80000);
    run_alarm_cycle(th, valid, 80000);
    g_pub_accept = false;
    th.h.publish_data();
    g_pub_accept = true;
    th.h.publish_data();
    expect("ok", valid);
    reset_capture();
    th.h.publish_data();
    check(!seen_topic_payload_contains("battery0/alarm_frame", "ok"), "one send per sample");
    std::string bad = valid;
    bad[15] = '\0';
    run_analog_cycle(th, response_frame(GOOD_ANALOG), 120000);
    run_alarm_cycle(th, bad, 120000);
    th.h.publish_data();
    expect("envelope", bad);
    reset_capture();
    run_analog_cycle(th, response_frame(GOOD_ANALOG), 160000);
    run_alarm_cycle(th, "abc", 160000);
    g_ms += 1600;
    th.h.tick();
    th.h.publish_data();
    expect("timeout", "abc");
    reset_capture();
}

static void test_pack_freshness() {
    TH th;
    reset_capture();
    auto analog = response_frame(GOOD_ANALOG);
    auto alarm = response_frame(GOOD_ALARM);
    auto poll = [&](uint32_t t) {
        run_analog_cycle(th, analog, t);
        run_alarm_cycle(th, alarm, t);
        th.h.publish_data();
        th.h.check_stale();
    };
    poll(40000);
    check(seen_topic_payload("stack/analog_status","online") && seen_topic_payload("stack/alarm_status","online"),
          "complete first snapshot");
    reset_capture();
    g_ms = 116000;
    th.h.publish_data();
    th.h.check_stale();
    check(seen_topic_payload("battery0/alarm_status","offline") && seen_topic_payload("battery0/analog_status","online")
          && seen_topic_payload("stack/alarm_packs","0"), "alarms expire before analog");
    reset_capture();
    g_ms = 131000;
    th.h.check_stale();
    check(seen_topic_payload("battery0/analog_status","offline"), "analog expired");
    reset_capture();
    poll(160000);
    check(seen_topic_payload("battery0/cell01","3.200") && seen_topic_payload("battery0/alarm_info",GOOD_ALARM.c_str())
          && seen_topic_payload("stack/analog_status","online") && seen_topic_payload("stack/alarm_status","online"),
          "identical values sent again on recovery");
    for (size_t offset : {6,110}) {
        reset_capture();
        run_analog_cycle(th, response_frame(std::string(GOOD_ANALOG).replace(offset,4,"0000")),g_ms+40000);
        th.h.publish_data();
        th.h.check_stale();
        check(seen_topic_payload("battery0/analog_status","offline") && !seen_topic_payload_contains("battery0/soc",""),
              "zero cell or capacity invalidates snapshot immediately");
        poll(g_ms+40000);
    }
    reset_capture();
    TH refused;
    run_analog_cycle(refused,analog,40000);
    g_pub_refuse_after = g_pub_total + 15;
    refused.h.publish_data();
    g_pub_refuse_after = -1;
    refused.h.check_stale();
    check(seen_topic_payload("battery0/analog_status","offline"),"partial snapshot remains offline");
    reset_capture();
    refused.h.publish_data();
    refused.h.check_stale();
    check(seen_topic_payload_contains("battery0/temp6","") && seen_topic_payload("battery0/analog_status","online"),
          "last missing values accepted before going online");
    reset_capture();
    TH other;
    run_analog_cycle(other, response_frame(std::string(GOOD_ANALOG).replace(2,2,"01")),40000);
    run_alarm_cycle(other, response_frame(std::string(GOOD_ALARM).replace(2,2,"01")),40000);
    other.h.publish_data();
    check(seen_topic_payload("stack/analog_packs","0") && seen_topic_payload("stack/alarm_packs","0"),
          "correct peer, wrong inner pack rejected");
    for (int i : {0,4,8,11}) {
        auto body = analog.substr(1,analog.size()-6);
        body[i] = 'F';
        check(!rs485_validate_response("~" + body + rs485_calc_chksum(body) + "\r",1,0).empty(),
              "reject bad VER/CID1/LENID even with a recomputed checksum");
    }
    reset_capture();
    TH pair(2);
    run_analog_cycle(pair,analog,11000);
    run_analog_cycle(pair,response_frame(std::string(GOOD_ANALOG).replace(2,2,"01")),22000);
    pair.h.publish_data();
    pair.h.check_stale();
    check(seen_topic_payload("stack/analog_packs","2"),"two pack baseline");
    reset_capture();
    g_ms = 102000;
    pair.h.publish_data();
    pair.h.check_stale();
    check(seen_topic_payload("battery0/analog_status","offline") && seen_topic_payload("battery1/analog_status","online")
          && seen_topic_payload("stack/analog_status","offline") && seen_topic_payload("stack/analog_packs","1")
          && !seen_topic_payload_contains("stack/current",""), "one good pack cannot revive a stale peer or stack");
    reset_capture();
}

// Exercise the real handler with all five packs. During startup impose a
// 29-send cap per value pass, then let the queue drain normally.
static void test_five_pack_boot() {
    TH th(5);
    reset_capture();
    auto frame = [](std::string info, int b) {
        info[3] = '0' + b;
        return response_frame(info);
    };
    for (int i = 0; i < 12; ++i) {
        uint32_t t = (i + 1) * 11000;
        run_analog_cycle(th, frame(GOOD_ANALOG, i % 5), t);
        if (i % 3 == 2) {
            run_alarm_cycle(th, frame(GOOD_ALARM,0), t);
            for (int b = 1; b < 5; ++b) {
                th.h.tick();  // state 3 sends the next request
                th.feed(frame(GOOD_ALARM,b));
                th.h.tick();
                th.h.tick();
            }
        }
        if (i < 6) g_pub_refuse_after = g_pub_total + 29;
        th.h.publish_data();
        th.h.check_stale();
        g_pub_refuse_after = -1;
        if (i < 4) check(!seen_topic_payload("stack/analog_status","online"), "no early stack");
    }
    check(th.h.get_total_refused() > 0, "queue limit exercised");
    check(seen_topic_payload("stack/analog_packs","5") && seen_topic_payload("stack/alarm_packs","5")
          && seen_topic_payload("stack/analog_status","online") && seen_topic_payload("stack/alarm_status","online"),
          "five pack stack converges after pressure");
    for (int i = 0; i < 5; ++i) {
        auto b = "battery" + std::to_string(i);
        check(seen_topic_payload((b+"/analog_status").c_str(),"online")
              && seen_topic_payload((b+"/alarm_status").c_str(),"online")
              && seen_topic_payload((b+"/cell16").c_str(),"3.200")
              && seen_topic_payload_contains((b+"/temp6").c_str(),"")
              && seen_topic_payload_contains((b+"/alarm_info").c_str(),""),
              "all five snapshots converge");
    }
    reset_capture();
}

static void test_analog_wire_diagnostics() {
    TH th;
    reset_capture();
    auto expect = [](const char* verdict, const std::string& bytes) {
        std::string expected = std::string(verdict) + " ";
        for (size_t i = 0; i < bytes.size() && i < 192; ++i) {
            char hex[3];
            snprintf(hex, sizeof hex, "%02X", static_cast<unsigned char>(bytes[i]));
            expected += hex;
        }
        if (bytes.size() > 192) expected += "...";
        check(seen_topic_payload("battery0/analog_frame", expected.c_str()), verdict);
        reset_capture();
    };
    auto wrong = response_frame(std::string(GOOD_ANALOG).replace(2,2,"04"));
    run_analog_cycle(th,wrong,11000);
    th.h.publish_data();
    expect("envelope",wrong);
    auto valid = std::string("\x00\xff",2) + response_frame(GOOD_ANALOG);
    run_analog_cycle(th,valid,22000);
    g_pub_accept = false;
    th.h.publish_data();
    g_pub_accept = true;
    th.h.publish_data();
    expect("ok",valid);
    th.h.publish_data();
    check(!seen_topic_payload_contains("battery0/analog_frame",""),"no duplicate analog send");
    auto bad = response_frame(std::string(GOOD_ANALOG).replace(6,4,"0000"));
    run_analog_cycle(th,bad,33000);
    th.h.publish_data();
    expect("layout",bad);
    std::string partial(193,'A');
    run_analog_cycle(th,partial,44000);
    th.h.tick();
    g_ms += 1600;
    th.h.tick();
    th.h.publish_data();
    expect("timeout",partial);
    std::string huge(1025,'X');
    run_analog_cycle(th,huge,g_ms + 11000);
    for (int i = 0; i < 14; ++i) th.h.tick();
    th.h.publish_data();
    expect("overflow",huge);
}

int main() {
    test_analog_wire_diagnostics();
    test_five_pack_boot();
    test_pack_freshness();
    test_alarm_wire_diagnostics();
    test_bad_alarm_frame_preserves_totals();
    test_garbage_analog_goes_stale();
    if (failures == 0)
        printf("rs485 handler oracle: all scenarios passed\n");
    else
        printf("rs485 handler oracle: %d FAILURES\n", failures);
    return failures ? 1 : 0;
}
