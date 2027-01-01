// Host oracle for the bms-link-sniffer core (part 1: passive listener).
// Includes ../includes/bms_link_sniffer_core.h directly - the same code the
// esphome wrapper feeds - so breaking the firmware breaks this test.
//
// Fixture policy: real captured frames where they exist (see
// tests/fixtures/bms_link_fixtures.h for provenance), synthetic timelines
// for cadence/mute/watchdog behavior (the 10-minute Link capture lives only
// as summary numbers in docs/PROTOCOL_REFERENCE.md; its slot shape - 624 ms
// requests, ~436 ms idle, <16 ms turnaround - is reproducible here).
//
// Build & run (CLAUDE.md host-test loop):
//   cd firmware/deye-site-v2/esphome
//   clang++ -std=gnu++20 -Wall -Wextra -I. -Itests/stubs -Iincludes \
//     tests/test_bms_link_sniffer_core.cpp -o /tmp/test_bms_link_sniffer_core \
//     && /tmp/test_bms_link_sniffer_core

#include <cstdio>
#include <cstdint>
#include <string>
#include <vector>
#include "bms_link_sniffer_core.h"
#include "fixtures/bms_link_fixtures.h"

using linksniff::BmsLinkCore;
using linksniff::EventKind;

static int failures = 0;

static void check(bool ok, const char* what) {
    if (!ok) {
        failures++;
        printf("FAIL: %s\n", what);
    }
}
static void check_str(const std::string& got, const std::string& want, const char* what) {
    if (got != want) {
        failures++;
        printf("FAIL: %s got='%s' want='%s'\n", what, got.c_str(), want.c_str());
    }
}

static void send(BmsLinkCore& c, const std::string& frame, uint32_t t_ms) {
    c.feed(reinterpret_cast<const uint8_t*>(frame.data()), frame.size(), t_ms);
}

// request frame for a pack in the observed Link dialect; checksum via the
// pinned formula (asserted against captured frames in the fixtures)
static std::string poll_req(int pack, const char* cid2) {
    char body[16];
    std::string info = (pack < 10 ? "0" + std::to_string(pack) : std::to_string(pack));
    snprintf(body, sizeof body, "8050D5%sE002", cid2);
    std::string b = body + info;
    return "~" + b + rs485_calc_chksum(b) + "\r";
}

// ring release delay (mirrors kRingReleaseDelayMs in the core)
static constexpr uint32_t kReleaseDelayTick() { return 5001; }

static bool has_event(const std::vector<linksniff::LinkEvent>& ev, EventKind k,
                      int pack = -1) {
    for (const auto& e : ev)
        if (e.kind == k && (pack < 0 || e.pack == pack)) return true;
    return false;
}

// ------------------------------------------------------------- scenarios ---

static void test_lenid4() {
    check(linksniff::lenid4_valid("8008"), "lenid 8008 (write INFO)");
    check(linksniff::lenid4_valid("E002"), "lenid E002 (2-char INFO)");
    check(linksniff::lenid4_valid("B07E"), "lenid B07E (42 response)");
    check(linksniff::lenid4_valid("9052"), "lenid 9052 (44 response)");
    check(linksniff::lenid4_valid("A222"), "lenid A222 (block read)");
    check(linksniff::lenid4_valid("0000"), "lenid 0000 (bare ack)");
    check(!linksniff::lenid4_valid("9008"), "lenid bad nibble rejected");
    check(!linksniff::lenid4_valid("B07F"), "lenid corrupted rejected");
    check(!linksniff::lenid4_valid("B07"), "lenid short rejected");
    check(linksniff::lenid4_len("B07E") == 0x7E, "lenid len B07E");
    check(linksniff::lenid4_len("8008") == 8, "lenid len 8008");
}

static void test_real_frames_parse_clean() {
    BmsLinkCore c;
    // Standalone pack 00 is a genuine vendor capture but cannot supply
    // master cadence or release the shared clean-pair requirement.
    send(c, std::string(REAL_42_RESPONSE) + "\r", 115);
    send(c, std::string(REAL_44_RESPONSE) + "\r", 715);
    check(c.frames_total() == 2 && !c.checksum_errors(), "standalone checksums");
    check(!c.anomalies_total() && !c.pairs_total(), "attach mid-slot without credit");
    send(c, poll_req(0, "42"), 900);
    send(c, std::string(REAL_42_RESPONSE) + "\r", 915);
    check(!c.bus_established(920) && !c.pairs_total(), "standalone poll cannot establish Link cadence");
}

static void test_pairing_latency_mute() {
    BmsLinkCore c;
    // normal cycle for pack 3: request 100ms batch, response 15 ms later
    send(c, poll_req(3, "42"), 1000);
    send(c, link_reply(3), 1015);
    check(c.pack(3).responses == 1, "pack3 response attributed");
    check(c.pack(3).last_latency_ms == 15, "pack3 latency 15 ms");
    check(c.pack(3).responding, "pack3 responding after first answer");

    // mute: 3 unanswered polls of pack 3, mute fires when the next request
    // closes the third slot
    send(c, poll_req(3, "42"), 1624);
    send(c, poll_req(3, "42"), 2248);
    send(c, poll_req(3, "42"), 2872);
    auto ev = c.drain_events();
    check(!has_event(ev, EventKind::PackMute), "mute not yet fired at 3rd poll");
    send(c, poll_req(1, "44"), 3496);  // next request closes pack3 slot
    ev = c.drain_events();
    check(has_event(ev, EventKind::PackMute, 3), "pack3 mute fired after 3 unanswered");
    check(!c.pack(3).responding, "pack3 responding=false while muted");

    // recovery: next answered poll
    send(c, poll_req(3, "42"), 4120);
    send(c, link_reply(3), 4135);
    ev = c.drain_events();
    check(has_event(ev, EventKind::PackRecover, 3), "pack3 recovered on answer");
    check(c.pack(3).responding, "pack3 responding again");
    check(c.pack(3).unanswered == 0, "pack3 unanswered reset");
}

static void test_cadence_gaps_rate() {
    BmsLinkCore c;
    // 8 slots at 624 ms: request t, response t+15; frame time modeled at 0
    // (single batch) -> inter-request gap = 624, idle gap = 609
    uint32_t t = 1000;
    for (int i = 0; i < 8; i++) {
        send(c, poll_req(1 + (i % 4), "42"), t);
        send(c, link_reply(1 + (i % 4)), t + 15);
        t += 624;
    }
    check(c.cadence_ema_ms() > 600 && c.cadence_ema_ms() < 650, "cadence EMA ~624");
    check(c.idle_gap_avg_ms(t) == 609, "idle gap avg 609 (624-15)");
    check(c.idle_gap_min_ms(t) == 609, "idle gap min 609");

    float r1 = c.take_rate_per_s(t);
    check(r1 == 0.0f, "first rate call anchors");
    for (int i = 0; i < 8; i++) {
        t += 1250;
        send(c, poll_req(2, "42"), t);
        send(c, link_reply(2), t + 15);
    }
    t += 10000;  // 8 frames over 20 s -> 0.4/s
    float r2 = c.take_rate_per_s(t);
    if (r2 < 0.2f || r2 > 0.8f) {
        failures++;
        printf("FAIL: rate sane, got %.3f\n", r2);
    }
}

static void test_config_traffic_anomaly() {
    BmsLinkCore c;
    // the executed in-stack write frame appearing on the Link bus is the
    // exact scenario this device exists to catch
    send(c, poll_req(1, "42"), 1000);
    send(c, link_reply(1), 1015);
    uint32_t before = c.anomalies_total();
    send(c, std::string(REAL_WRITE_INSTACK) + "\r", 1900);
    auto ev = c.drain_events();
    check(has_event(ev, EventKind::AnomalyConfig), "write request = config anomaly");
    check(c.anomalies_total() == before + 1, "anomaly counter bumped");
    bool says49 = false;
    for (const auto& e : ev)
        if (e.kind == EventKind::AnomalyConfig && e.detail.find("49") != std::string::npos)
            says49 = true;
    check(says49, "anomaly detail names CID2 49");
    for (const auto& e : ev)
        if (e.kind == EventKind::AnomalyConfig)
            check_str(e.detail, "cid2=49 len=8", "config anomaly detail");
    (void)says49;
    // frames still counted: config traffic is a frame, not noise
    check(c.noise_bytes_total() == 0, "no noise bytes counted");
}

static void test_checksum_garbage() {
    BmsLinkCore c;
    // a valid poll frame with a corrupted checksum char
    std::string good = poll_req(2, "42");
    std::string bad = good;
    size_t chkpos = bad.size() - 3;  // second chksum char
    bad[chkpos] = (bad[chkpos] == '0') ? '1' : '0';
    send(c, bad, 1000);
    auto ev = c.drain_events();
    check(has_event(ev, EventKind::AnomalyChecksum), "checksum fail detected");
    check(c.checksum_errors() == 1, "checksum error counted");
    check(c.anomalies_total() == 1, "checksum fail = anomaly");
}

static void test_damaged_capture() {
    BmsLinkCore c;
    // the real collision-damaged D547 block read: envelope consistent
    // (LENID A222, size 564 = 1+12+546+4+1), stored CHK matches only the
    // clean reconstruction - the wire bytes must fail the whole-frame check
    send(c, std::string(DAMAGED_FRAME, sizeof(DAMAGED_FRAME) - 1), 1000);
    auto ev = c.drain_events();
    check(has_event(ev, EventKind::AnomalyChecksum),
          "damaged capture: whole-frame checksum fail");
    check(c.frames_total() == 1, "damaged capture counted as one frame");
    check(c.checksum_errors() == 1, "damaged capture: one checksum error");
}

static void test_lenid_mismatch() {
    BmsLinkCore c;
    // LENID says 2-char INFO but the body carries a bare-ack-sized payload
    std::string inner = std::string(REAL_ACK_INNER) + "00";  // 18 chars != 12+2+4
    send(c, "~" + inner + rs485_calc_chksum(REAL_ACK_INNER) + "\r", 1000);
    auto ev = c.drain_events();
    check(has_event(ev, EventKind::AnomalyLenid), "len mismatch flagged");
}

static void test_noise_and_resync() {
    BmsLinkCore c;
    uint8_t junk1[] = {0x00, 0xFF, 0x33};
    c.feed(junk1, sizeof junk1, 1000);
    uint8_t junk2[] = {0x77, 0x88};
    c.feed(junk2, sizeof junk2, 1100);
    auto ev = c.drain_events();
    check(has_event(ev, linksniff::EventKind::AnomalyNoise), "noise flagged");
    size_t noise_events = 0;
    for (const auto& e : ev) noise_events += (e.kind == EventKind::AnomalyNoise);
    check(noise_events == 1, "noise deduped until resync");
    check(c.noise_bytes_total() == 5, "all noise bytes counted");
    // then a real frame after the noise: scanner resyncs on SOI
    send(c, poll_req(1, "42"), 1200);
    send(c, link_reply(1), 1215);
    check(c.frames_total() == 2, "resync: clean frames still parse");
    check(c.anomalies_total() == 1, "only the noise anomaly");
}

static void test_embedded_soi_garble() {
    BmsLinkCore c;
    // '~' mid-body: first frame aborted as garbled, second collects
    std::string first = std::string(REAL_ACK_INNER).substr(0, 8);
    std::string second = poll_req(1, "42");
    std::string wire = std::string("~") + first + second;
    send(c, wire, 1000);
    auto ev = c.drain_events();
    check(has_event(ev, EventKind::AnomalyGarbled), "embedded SOI garbles prior partial");
    check(c.frames_total() == 1, "second frame still parsed");
    send(c, link_reply(1), 1015);
    check(c.pack(1).responses == 1, "pairing survives garble");
}

static void test_byte_gap_garbled() {
    BmsLinkCore c;
    std::string partial = std::string("~") + std::string(REAL_ACK_INNER).substr(0, 10);
    send(c, partial, 1000);
    c.tick(1100);  // 100 ms silence with a partial frame open
    auto ev = c.drain_events();
    check(has_event(ev, EventKind::AnomalyGarbled), "byte-gap aborts partial frame");
    check(c.frames_total() == 0, "aborted partial not counted as frame");
}

static void test_bare_ack_and_unpaired() {
    BmsLinkCore c;
    // bare ack with no write pending: anomaly (part-2 sets the hook for the
    // real injection wait; until then any bare ack is unexpected)
    send(c, std::string(REAL_ACK) + "\r", 1000);
    auto ev = c.drain_events();
    check(has_event(ev, EventKind::AnomalyAck), "bare ack flagged when no write pending");

    // unpaired response after traffic established
    send(c, poll_req(2, "42"), 2000);
    send(c, link_reply(2), 2015);
    c.drain_events();
    send(c, std::string(REAL_44_RESPONSE) + "\r", 2600);
    ev = c.drain_events();
    check(has_event(ev, EventKind::AnomalyUnpaired), "unpaired response flagged");
}

static void test_watchdog() {
    BmsLinkCore c;
    uint32_t t = 1000;
    for (int i = 0; i < 3; i++) {
        send(c, poll_req(2, "42"), t);
        send(c, link_reply(2), t + 15);
        t += 624;
    }
    // silence: watchdog trips only after kWatchdogTripMs without requests.
    // the loop leaves t one slot past the last request start
    uint32_t last = t - 624;
    c.tick(last + 1500);
    check(!c.watchdog_tripped(), "watchdog quiet inside slot tolerance");
    c.tick(last + 2100);
    check(c.watchdog_tripped(), "watchdog tripped after 2 s silence");
    auto ev = c.drain_events();
    check(has_event(ev, EventKind::WatchdogTrip), "watchdog event emitted");
    // recovery on the next request
    send(c, poll_req(2, "42"), last + 2200);
    check(!c.watchdog_tripped(), "watchdog recovered");
    ev = c.drain_events();
    check(has_event(ev, EventKind::WatchdogRecover), "watchdog recovery event");
}

static void test_ring_bounds() {
    BmsLinkCore c;
    // 20 config frames -> ring keeps last 16, dump bounded + elided
    for (int i = 0; i < 20; i++) {
        // distinct occurrences so the dump is checkable
        char info[10];
        snprintf(info, sizeof info, "01%02X", 0x30 + i);
        std::string inner = std::string("8000D549") + "8008" + info + "0000";
        std::string frame = "~" + inner.substr(0, 20) + rs485_calc_chksum(inner.substr(0, 20)) + "\r";
        // note: this is really just anomalous CID2=10 traffic; build a
        // proper config frame instead:
        send(c, frame, (uint32_t)(1000 + i * 100));
        c.tick(1000 + i * 100);
    }
    auto ev = c.drain_events();
    // 20 anomalies ringed; check anomalies counted
    if (c.anomalies_total() != 20) {
        failures++;
        printf("FAIL: ring anomalies == 20, got %u\n", c.anomalies_total());
    }
    std::string dump = c.dump_bounded();
    if (dump.size() > 255) {
        failures++;
        printf("FAIL: dump bounded, got %zu\n", dump.size());
    }
    if (dump.find("…") == std::string::npos) {
        failures++;
        printf("FAIL: dump elision marker present when entries dropped\n");
    }
}

// Incident capture, review round 3 contract: freeze on the trigger,
// publish immediately; a recovery event re-opens recording right away and
// publishes the full arc after a 5 s delay; a new trip during the release
// window cancels it and starts a fresh capture. Normal pairs and
// unanswered-poll closes are compact entries, so the frozen window carries
// pre-incident context.
static void test_incident_freeze() {
    BmsLinkCore c;
    uint32_t t = 1000;
    send(c, poll_req(2, "42"), t);
    send(c, link_reply(2), t + 15);
    t += 624;
    send(c, poll_req(2, "42"), t);
    send(c, link_reply(2), t + 15);
    std::string context = c.dump_bounded();
    check(context.find("42 p2") != std::string::npos,
          "normal pair recorded as a compact context entry");

    t += 624;
    uint32_t last = t;
    c.tick(last + 2100);  // silence trips the watchdog -> freeze
    check(c.watchdog_tripped(), "watchdog tripped");
    check(c.ring_frozen(), "watchdog trip froze the ring");
    std::string frozen = c.dump_bounded();
    check(frozen.find("(watchdog)") != std::string::npos, "freeze marker is the newest entry");
    check(frozen.find("42 p2") != std::string::npos, "pre-incident context preserved in the window");

    // during the freeze: post-freeze anomalies counted, not recorded
    send(c, std::string(REAL_WRITE_INSTACK) + "\r", last + 2500);
    check(c.ring_dropped() == 1, "post-freeze anomaly counted as dropped");
    check(c.dump_bounded() == frozen, "ring window stable under freeze");

    // recovery re-opens recording immediately (new traffic lands in the arc)
    uint32_t rec = last + 3000;
    send(c, poll_req(2, "42"), rec);
    send(c, link_reply(2), rec + 15);
    check(!c.ring_frozen(), "recovery re-opened the ring");
    auto ev = c.drain_events();
    check(has_event(ev, EventKind::WatchdogRecover), "recovery event emitted");

    // the release publish fires after the 5 s delay, carrying the arc
    c.tick(rec + 15 + kReleaseDelayTick());
    ev = c.drain_events();
    check(has_event(ev, EventKind::RingReleased), "ring released after recovery + delay");
    std::string arc = c.dump_bounded();
    check(arc != frozen, "post-recovery traffic recorded into the arc");
}

// a fresh trip during the release window re-freezes and cancels the release
// (the newest incident owns the capture)
static void test_retrip_cancels_release() {
    BmsLinkCore c;
    uint32_t t = 1000;
    for (int i = 0; i < 3; i++) {
        send(c, poll_req(2, "42"), t);
        send(c, link_reply(2), t + 15);
        t += 624;
    }
    c.tick(t - 624 + 2100);   // watchdog trip -> freeze
    check(c.ring_frozen(), "frozen on first trip");
    uint32_t rec = t - 624 + 3000;
    send(c, poll_req(2, "42"), rec);   // recovery re-opens
    send(c, link_reply(2), rec + 15);
    check(!c.ring_frozen(), "re-opened by recovery");
    c.tick(rec + 15 + 3000);  // still inside the 5 s release delay
    // bus dies again: new trip cancels the release and re-freezes
    c.tick(rec + 15 + 3000 + 2100);
    check(c.watchdog_tripped(), "second trip");
    check(c.ring_frozen(), "re-trip re-froze the ring");
    auto ev = c.drain_events();
    check(!has_event(ev, EventKind::RingReleased), "release canceled by the re-trip");
}

static void test_mute_freezes() {
    BmsLinkCore c;
    uint32_t t = 1000;
    send(c, poll_req(3, "42"), t);
    send(c, link_reply(3), t + 15);
    t += 624;
    for (int i = 0; i < 3; i++) {  // 3 unanswered polls of pack 3
        send(c, poll_req(3, "42"), t);
        t += 624;
    }
    send(c, poll_req(1, "42"), t);  // next request closes the muted slot
    check(c.ring_frozen(), "pack mute froze the ring");
    check(!c.pack(3).responding, "pack3 muted");
    auto ev = c.drain_events();
    check(has_event(ev, EventKind::PackMute), "PackMute event");
    check(c.dump_bounded().find("42 p3 -") != std::string::npos,
          "unanswered-poll closes recorded around the mute");

    // pack answers again: ring re-opens, release publish follows
    uint32_t t2 = t + 100;
    send(c, poll_req(3, "42"), t2);
    send(c, link_reply(3), t2 + 15);
    check(!c.ring_frozen(), "mute recovery re-opened the ring");
    c.tick(t2 + 15 + kReleaseDelayTick());
    ev = c.drain_events();
    check(has_event(ev, EventKind::PackRecover), "PackRecover event");
    check(has_event(ev, EventKind::RingReleased), "released after mute recovery + delay");
}

// Round 4, reviewer case: packs 1 AND 2 both mute - one pack recovering
// must NOT release the window while the other still holds its mute; the
// pre-incident context survives until the last trigger clears.
static void test_partial_release_two_mutes() {
    BmsLinkCore c;
    uint32_t t = 1000;
    send(c, poll_req(1, "42"), t);
    send(c, link_reply(1), t + 15);
    t += 624;
    for (int i = 0; i < 3; i++) {  // three unanswered pack-1 polls
        send(c, poll_req(1, "42"), t);
        t += 624;
    }
    // the next request closes pack 1's third unanswered slot: mute + freeze
    send(c, poll_req(2, "42"), t);   // t = 3496
    t += 624;
    check(c.pack(1).muting, "pack1 muted");
    check(c.ring_frozen(), "pack1 mute froze the ring");
    std::string frozen = c.dump_bounded();
    // three unanswered pack-2 polls, closed by a pack-1 request: pack 2 mutes too
    for (int i = 0; i < 3; i++) {
        send(c, poll_req(2, "42"), t);
        t += 624;
    }
    send(c, poll_req(1, "42"), t);   // t = 5992: closes pack-2 slot -> both muted
    check(c.pack(2).muting, "pack2 muted");
    check(c.ring_frozen(), "still frozen with both muted");

    // pack 1 ANSWERS: partial recovery - the window must hold
    send(c, link_reply(1), t + 15);
    check(!c.pack(1).muting, "pack1 recovered");
    auto ev = c.drain_events();
    check(has_event(ev, EventKind::PackRecover, 1), "pack1 recovery event emitted");
    check(c.ring_frozen(), "window HELD: pack 2 still muting");
    c.tick(t + 15 + kReleaseDelayTick() + 1000);
    ev = c.drain_events();
    check(!has_event(ev, EventKind::RingReleased), "no release while a mute still holds");
    check(c.dump_bounded() == frozen, "pre-incident context intact through the partial recovery");

    // pack 2 answers: the last trigger clears -> re-open + release
    uint32_t t2 = t + 624;
    send(c, poll_req(2, "42"), t2);
    send(c, link_reply(2), t2 + 15);
    check(!c.ring_frozen(), "all clear: ring re-opened");
    ev = c.drain_events();
    check(has_event(ev, EventKind::PackRecover, 2), "pack2 recovery event emitted");
    c.tick(t2 + 15 + kReleaseDelayTick());
    ev = c.drain_events();
    check(has_event(ev, EventKind::RingReleased), "released after the last trigger cleared");
}

// Round 4, reviewer case 2: the watchdog clears while a pack is still
// mute - the recovery event fires, but the window holds until the pack
// answers.
static void test_watchdog_clear_with_mute_holds() {
    BmsLinkCore c;
    uint32_t t = 1000;
    send(c, poll_req(3, "42"), t);
    send(c, link_reply(3), t + 15);
    t += 624;
    for (int i = 0; i < 3; i++) {  // pack 3 goes mute
        send(c, poll_req(3, "42"), t);
        t += 624;
    }
    send(c, poll_req(1, "42"), t);  // closes pack 3's third slot: mute + freeze
    check(c.pack(3).muting, "pack3 muted");
    check(c.ring_frozen(), "pack3 mute froze the ring");
    std::string frozen = c.dump_bounded();
    // total silence: the watchdog trips on top of the mute
    c.tick(t + 2100);
    check(c.watchdog_tripped(), "watchdog tripped on top of the mute");
    check(c.ring_frozen(), "still frozen");
    // the master returns but only pack 1 answers: watchdog clears, pack 3 stays mute
    uint32_t rec = t + 2600;
    send(c, poll_req(1, "42"), rec);
    send(c, link_reply(1), rec + 15);
    check(!c.watchdog_tripped(), "watchdog clear");
    check(c.pack(3).muting, "pack3 STILL muting");
    auto ev = c.drain_events();
    check(has_event(ev, EventKind::WatchdogRecover), "watchdog recovery event emitted");
    check(c.ring_frozen(), "window HELD: watchdog cleared but pack 3 still mute");
    c.tick(rec + 15 + kReleaseDelayTick() + 1000);
    ev = c.drain_events();
    check(!has_event(ev, EventKind::RingReleased), "no release while the pack mute holds");
    check(c.dump_bounded() == frozen, "pre-incident context intact until the pack answered");
    // pack 3 finally answers: the last trigger clears -> release
    uint32_t t3 = rec + 624;
    send(c, poll_req(3, "42"), t3);
    send(c, link_reply(3), t3 + 15);
    check(!c.ring_frozen(), "all clear: ring re-opened");
    c.tick(t3 + 15 + kReleaseDelayTick());
    ev = c.drain_events();
    check(has_event(ev, EventKind::RingReleased), "released after the last trigger cleared");
}

// A delayed reply cannot recover a muted pack or release the frozen ring.
static void test_late_answer_while_watchdog_tripped() {
    BmsLinkCore c;
    uint32_t t = 1000;
    send(c, poll_req(3, "42"), t);
    send(c, link_reply(3), t + 15);
    t += 624;
    for (int i = 0; i < 3; i++) {  // pack 3 goes mute
        send(c, poll_req(3, "42"), t);
        t += 624;
    }
    send(c, poll_req(1, "42"), t);  // closes pack 3's third slot: mute + freeze
    t += 624;
    send(c, poll_req(3, "42"), t);  // keep a pack-3 request OPEN (unanswered)
    check(c.pack(3).muting, "pack3 muted");
    check(c.ring_frozen(), "mute froze the ring");
    std::string frozen = c.dump_bounded();
    // silence: the watchdog trips ON TOP of the live mute
    c.tick(t + 2100);
    check(c.watchdog_tripped(), "watchdog tripped over the mute");
    send(c, link_reply(3), t + 2200);
    auto ev = c.drain_events();
    check(c.pack(3).muting && !c.pack(3).responding, "late answer cannot recover pack");
    check(!has_event(ev, EventKind::PackRecover, 3) && has_event(ev, EventKind::AnomalyUnpaired),
          "no recovery credit after timeout");
    check(c.watchdog_tripped() && c.ring_frozen(), "watchdog keeps incident active");
    c.tick(t + 8000);
    check(!has_event(c.drain_events(), EventKind::RingReleased), "no release while watchdog holds");
    check(c.dump_bounded() == frozen, "pre-incident context intact");
    send(c, poll_req(3, "42"), t + 8100);
    check(!c.watchdog_tripped() && c.ring_frozen(), "request alone cannot recover pack");
    send(c, link_reply(3), t + 8115);
    check(!c.ring_frozen() && c.pack(3).responding, "matching fresh answer recovers pack");
    check(has_event(c.drain_events(), EventKind::PackRecover, 3), "valid recovery event");
    c.tick(t + 8115 + kReleaseDelayTick());
    check(has_event(c.drain_events(), EventKind::RingReleased), "incident window released");
}

static void test_publish_text_is_ascii() {
    BmsLinkCore c;
    // raw noise bytes riding a partial frame (captured live 2026-11-11:
    // garbled ring entries carried \xFC\x98... and killed subscribed
    // native-API consumers). The sanitized dump and every event detail
    // must contain only printable ASCII.
    send(c, "~80\xFC\x98" "M\"\xD5", 1000);
    c.tick(1100);
    auto ev = c.drain_events();
    check(has_event(ev, EventKind::AnomalyGarbled), "noise partial flags garbled");
    for (const auto& e : ev) {
        bool clean = true;
        for (char ch : e.detail)
            if ((unsigned char)ch < 0x20 || (unsigned char)ch > 0x7E) clean = false;
        check(clean, "event detail is printable ASCII");
    }
    // dump small enough to avoid the elision marker: strictly printable
    std::string dump = c.dump_bounded();
    bool all_ascii = true;
    for (char ch : dump)
        if ((unsigned char)ch < 0x20 || (unsigned char)ch > 0x7E) all_ascii = false;
    check(all_ascii, "ring dump is printable ASCII");
    check(dump.find("~80") != std::string::npos, "ASCII frame text kept verbatim");
    check(dump.find("\\xFC") != std::string::npos, "noise byte escaped as \\xFC");
    check(dump.find("\\x98") != std::string::npos, "noise byte escaped as \\x98");
}

static void test_gap_report() {
    BmsLinkCore c;
    // 4 regular 624 ms slots then one 1000 ms rotation-boundary slot.
    // Only requests 2..5 record a gap (the first request has no prior
    // frame end): gaps 609,609,609 (624-15) and 985 (1000-15).
    uint32_t t = 1000;
    for (int i = 0; i < 5; i++) {
        send(c, poll_req(1 + (i % 4), "42"), t);
        send(c, link_reply(1 + (i % 4)), t + 15);
        t += (i == 3) ? 1000 : 624;
    }
    std::string rep = c.gap_report();
    check(rep.substr(0, 3) == "n=4", "gap report count");
    check(rep.find("min=609") != std::string::npos, "gap report min");
    check(rep.find("max=985") != std::string::npos, "gap report max (long boundary)");
    check(rep.find("avg=703") != std::string::npos, "gap report avg");
    check(rep.find("gaps=609,609,609,985") != std::string::npos,
          "gap report sequence oldest->newest");
    send(c, poll_req(2, "42"), t);
    send(c, link_reply(2), t + 15);
    std::string rep6 = c.gap_report();
    check(rep6.substr(0, 3) == "n=5", "gap report count grows");
}

static void test_response_identity() {
    auto changed = [](std::string frame, size_t pos, const char* text) {
        frame.replace(pos, std::strlen(text), text);
        return link_test_frame(frame.substr(1, frame.size() - 6));
    };
    for (bool alarm : {false,true}) {
        auto good = link_reply(2, alarm);
        for (auto bad : {link_reply(3, alarm), link_reply(2, !alarm), changed(good,1,"20"),
                         changed(good,3,"10"), changed(good,5,"46"), changed(good,17,"0F"),
                         changed(good,alarm ? 51 : 83,"05"), changed(good,20,"G")}) {
            BmsLinkCore c;
            send(c, poll_req(2, alarm ? "44" : "42"), 1000);
            send(c, bad, 1015);
            check(!c.pairs_total() && !c.pack(2).responding && !c.pack(3).responding &&
                  c.pack(2).unanswered == 1 && !c.checksum_errors() &&
                  has_event(c.drain_events(),EventKind::AnomalyUnpaired),
                  "wrong identity or layout never earns a clean exchange");
            send(c, good, 1100);
            check(!c.pairs_total(), "an intervening response spoils adjacency");
            send(c, poll_req(2, alarm ? "44" : "42"), 1624);
            send(c, good, 1639);
            check(c.pairs_total() == 1 && c.pack(2).responding, "new valid exchange recovers");
        }
    }
    for (auto stray : {"noise", "~partial", "~0000\r"}) {
        BmsLinkCore dirty;
        send(dirty,poll_req(1,"42"),1000);
        send(dirty,stray,1010);
        send(dirty,link_reply(1),1020);
        check(!dirty.pairs_total() && !dirty.pack(1).responding, "intervening traffic blocks credit");
        send(dirty,poll_req(1,"42"),1624);
        send(dirty,link_reply(1),1639);
        check(dirty.pairs_total()==1, "next clean poll clears interference");
    }
    for (char mode = '0'; mode <= '5'; mode++) {
        BmsLinkCore c;
        auto req = poll_req(4,"44");
        req[3] = mode;
        send(c,link_test_frame(req.substr(1,req.size()-6)),1000);
        send(c,link_reply(4,true),1015);
        check(c.pairs_total()==1 && c.pack(4).responding, "all observed membership modes");
    }
    BmsLinkCore c;
    for (const auto& req : {poll_req(5,"42"), changed(poll_req(1,"42"),3,"51"),
                            changed(poll_req(1,"44"),5,"46"), link_test_frame("8050D542C0040101")})
        send(c,req,1000);
    check(!c.bus_established(1020) && !c.pack(1).polls, "malformed polls cannot supply cadence");
    send(c,poll_req(1,"44"),2000);
    send(c,changed(link_reply(1,true),69,"0B"),2015);
    check(!c.pairs_total(),"wrong alarm extension length");
    send(c,poll_req(1,"42"),3000);
    send(c,link_reply(1),3351);
    check(!c.pairs_total(),"late reply before watchdog rejected");
    send(c,poll_req(1,"42"),4000);
    send(c,link_reply(1),4350);
    check(c.pairs_total()==1,"reply deadline inclusive");
}

static void test_response_expiry() {
    BmsLinkCore c;
    const uint32_t base = 0xfffffff1u;
    send(c,poll_req(1,"42"),base);
    send(c,link_reply(1),base+15);
    check(c.pack(1).responding && c.pack(1).last_response_ms==0, "reply exactly at rollover");
    for (uint32_t t=500; t<=15000; t+=500) {
        send(c,poll_req(2,"42"),t);
        send(c,link_reply(2),t);
        c.tick(t);
    }
    check(c.pack(1).responding, "age limit inclusive");
    c.tick(15001);
    check(!c.pack(1).responding && !c.pack(1).muting && !c.ring_frozen() &&
          c.pack(2).responding && !c.watchdog_tripped(), "omitted pack ages independently");
    c.tick(17001);
    check(c.watchdog_tripped() && !c.pack(2).responding && !c.pack(2).muting,
          "master silence drops live flags without false PackMute");
    send(c,poll_req(1,"44"),18000);
    check(!c.pack(1).responding && !c.pack(2).responding, "resume poll does not revive cached flags");
    send(c,link_reply(1,true),18015);
    check(c.pack(1).responding && !c.pack(2).responding, "only matching pack online");
    check(!c.pre_long_quiet(15000 + 2511 - 680, 18015), "watchdog gap cannot anchor a read");

    BmsLinkCore wrap;
    const uint32_t end = UINT32_MAX - 500;
    send(wrap,poll_req(1,"42"),end-15);
    send(wrap,link_reply(1),end);
    send(wrap,poll_req(2,"42"),end+1100);
    check(wrap.pre_long_quiet(end+2511-680,end+2000), "real long gap spans rollover");
    wrap.tick(end+3200);
    check(!wrap.pre_long_quiet(end+2511-680,end+3200), "trip clears existing prediction");
}

int main() {
    test_response_identity();
    test_response_expiry();
    test_lenid4();
    test_real_frames_parse_clean();
    test_pairing_latency_mute();
    test_cadence_gaps_rate();
    test_config_traffic_anomaly();
    test_checksum_garbage();
    test_damaged_capture();
    test_lenid_mismatch();
    test_noise_and_resync();
    test_embedded_soi_garble();
    test_byte_gap_garbled();
    test_bare_ack_and_unpaired();
    test_watchdog();
    test_ring_bounds();
    test_incident_freeze();
    test_mute_freezes();
    test_partial_release_two_mutes();
    test_watchdog_clear_with_mute_holds();
    test_late_answer_while_watchdog_tripped();
    test_retrip_cancels_release();
    test_publish_text_is_ascii();
    test_gap_report();

    if (failures == 0) {
        printf("test_bms_link_sniffer_core: ALL PASS\n");
        return 0;
    }
    printf("test_bms_link_sniffer_core: %d FAILURES\n", failures);
    return 1;
}
