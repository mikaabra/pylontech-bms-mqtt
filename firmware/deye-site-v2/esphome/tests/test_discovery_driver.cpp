// Desktop oracle for the two-stream discovery driver — the layer the
// 2026-11-01 hand-trace missed (review blocker 1: a done stream reset its
// cursor at completion, replayed itself every tick, and starved the second
// handler; 132 ticks / 2,637 messages instead of 15 / 297).
//
// This models the per-stream cursor contract that publish_discovery()
// implements and the exact 3s-tick driver from the yaml. Drift risk: the
// real streams supply counts, then rejection and restart use the model — the CONTRACT below must stay
// mirrored in the handlers and in the yaml lambda.
//
// Contract (fixed semantics):
//   - pass(): resumes from disc_pos_; every due site consumes one budget
//     slot and publishes; budget exhaustion or a rejected publish returns
//     false with the cursor unchanged (retry-point resume).
//   - A COMPLETED stream keeps disc_pos_ at the end: a re-call skips every
//     site, consumes zero budget, and returns true.
//   - Only on_mqtt_connect() (new latched connection) and the button rewind
//     the cursor — sites queued but undelivered during a disconnect are
//     discarded by the drain task, so a reconnect must resend from the top.
#define USE_MQTT
#include "esphome.h"
#include "pylontech_can.h"
#include "pylontech_rs485.h"

#include <cassert>
#include <cstdio>
#include <set>

struct FakeStream {
    explicit FakeStream(int site_count) : sites(site_count) {}

    int sites;
    int pos = 0;
    int reject_at = -1;  // pool rejection at this site (-1 = none)
    int publish_count = 0;
    std::set<int> sent;

    bool pass(PublishBudget &budget) {
        while (pos < sites) {
            if (!budget.take()) return false;
            if (pos == reject_at) return false;
            pos++;
            publish_count++;
            sent.insert(pos);
        }
        return true;
    }

    void restart() { pos = 0; }
};

struct OldBugStream {
    // negative control: the pre-fix semantics that reset the cursor at
    // completion, making every re-call replay the full stream
    FakeStream s;
    bool pass(PublishBudget &budget) {
        bool done = s.pass(budget);
        if (done) s.restart();
        return done;
    }
};

// Mirrors the yaml 3s tick for the discovery machinery
struct Driver {
    FakeStream can, rs485;
    bool discovery_published = false;
    bool discovery_started = false;
    int disconnect_count = 0;
    bool mqtt_was_connected = false;

    Driver(int can_sites, int rs485_sites) : can{can_sites}, rs485{rs485_sites} {}

    void tick(bool connected) {
        if (connected) {
            if (mqtt_was_connected && disconnect_count > 0) {
                // short-gap branch: values are re-sent by on_short_reconnect,
                // and an in-flight discovery is rewound — up to 29 accepted
                // messages may have been discarded by the drain task during
                // the gap, so resuming mid-cursor could leave permanent holes
                if (!discovery_published) {
                    can.restart();
                    rs485.restart();
                }
            }
            mqtt_was_connected = true;
            disconnect_count = 0;
            if (!discovery_started) {
                discovery_started = true;
                can.restart();  // on_mqtt_connect(): cursor rewind per new connection
                rs485.restart();
                return;  // initial tick reserved for group availability
            }
            if (!discovery_published) {
                PublishBudget budget(20);
                bool can_ok = can.pass(budget);
                bool rs485_ok = rs485.pass(budget);
                discovery_published = can_ok && rs485_ok;
            }
        } else if (mqtt_was_connected) {
            disconnect_count++;
            if (disconnect_count >= 2) {
                discovery_published = false;
                discovery_started = false;
                mqtt_was_connected = false;
            }
        }
    }

    // exact mirror of the yaml Re-publish HA Discovery lambda
    void button_blast() {
        can.restart();
        rs485.restart();
        PublishBudget budget(250);
        can.pass(budget);
        if (budget.remaining > 0) rs485.pass(budget);
        // an incomplete blast is resumed by the 3s tick until it completes
        discovery_published = false;
    }
};

int main() {
    // Measure both real streams with the same five-pack configuration as the gateway.
    esphome::uart::UARTComponent uart;
    PylontechRS485 serial(&uart, "rs/test", 5, 1, "rs/test/status");
    PylontechCAN can("can/test", 5, "can/test/status");
    auto measure = [](auto& handler) {
        PublishBudget budget(1000);
        const auto before = g_pub_topics.size();
        assert(handler.publish_discovery(budget));
        const int sent = 1000 - budget.remaining;
        assert(handler.publish_discovery(budget));
        assert((int)(g_pub_topics.size() - before) == sent);
        return sent;
    };
    const int CAN_SITES = measure(can);
    const int RS485_SITES = measure(serial);
    const int sites = CAN_SITES + RS485_SITES;
    printf("Measured discovery CAN=%d RS485=%d\n", CAN_SITES, RS485_SITES);
    assert(CAN_SITES == 38 && RS485_SITES == 273);
    auto gate = [](const std::string& state, const std::string& status) {
        for (auto& m : g_pub_messages) {
            if (m.find("\"" + state + "\"") == std::string::npos) continue;
            assert(m.find("\"availability_mode\":\"all\"") != std::string::npos);
            assert(m.find("\"topic\":\"" + status + "\"") != std::string::npos);
            if (status == "rs/test/status") assert(m.find("},{\"topic\"") == std::string::npos);
            return;
        }
        printf("missing discovery %s\n", state.c_str());
        assert(false);
    };
    gate("rs/test/stack/alarms", "rs/test/stack/alarm_status");
    gate("rs/test/stack/current", "rs/test/stack/analog_status");
    gate("rs/test/stack/analog_packs", "rs/test/status");
    gate("rs/test/stack/alarm_packs", "rs/test/status");
    for (int i = 0; i < 5; ++i) {
        auto b = "rs/test/battery" + std::to_string(i);
        for (auto key : {"/cell01","/temp6","/cycles","/voltage"}) gate(b + key, b + "/analog_status");
        for (auto key : {"/alarm_info","/soc_alarm","/balancing_count"}) gate(b + key, b + "/alarm_status");
        gate(b + "/poll_alarm", "rs/test/status");
        gate(b + "/alarm_poll_alarm", "rs/test/status");
    }
    gate("can/test/soc", "can/test/fresh/355");
    gate("can/test/limit/i_charge", "can/test/fresh/351");
    gate("can/test/can/module_count", "can/test/fresh/359");
    gate("can/test/can/charge_enabled", "can/test/fresh/35c");
    gate("can/test/ext/temp_min", "can/test/fresh/370_temps");
    gate("can/test/ext/cell_v_min", "can/test/fresh/370_cells");
    const std::set<std::string> topics(g_pub_topics.begin(), g_pub_topics.end());
    assert(topics.size() == g_pub_topics.size());
    assert(topics.count("homeassistant/binary_sensor/deye_bms/can_force_charge_ii/config"));
    assert(topics.count("homeassistant/binary_sensor/deye_bms/can_request_full_charge/config"));
    for (int i = 0; i < 5; ++i) {
        const auto pack = "pylontech_rs485/batt" + std::to_string(i);
        assert(topics.count("homeassistant/sensor/" + pack + "_alarm_info/config"));
        assert(topics.count("homeassistant/binary_sensor/" + pack + "_soc_alarm/config"));
    }

    // 1. Clean convergence: one availability tick + 16 ticks, 311 discovery messages, no double-sends,
    //    and the done CAN stream never replays itself.
    Driver d(CAN_SITES, RS485_SITES);
    int ticks = 0;
    while (!d.discovery_published && ticks < 200) {
        d.tick(true);
        ticks++;
        assert(d.can.publish_count <= CAN_SITES);  // starvation would break this
    }
    assert(d.discovery_published);
    assert(ticks == 1 + (sites + 19) / 20);
    assert(d.can.publish_count == CAN_SITES);
    assert(d.rs485.publish_count == RS485_SITES);
    int total = d.can.publish_count + d.rs485.publish_count;
    assert(total == sites);
    assert((int) d.can.sent.size() == CAN_SITES);         // each site once
    assert((int) d.rs485.sent.size() == RS485_SITES);       // each site once
    d.tick(true);  // extra ticks after done: pure no-ops
    d.tick(true);
    assert(d.can.publish_count == CAN_SITES);
    assert(d.rs485.publish_count == RS485_SITES);

    // 2. Pool rejection mid-stream: progress stops without advancing the
    //    cursor; clearing the rejection resumes exactly where it stopped.
    Driver r(CAN_SITES, RS485_SITES);
    ticks = 0;
    while (!r.discovery_published && ticks < 200) { r.tick(true); ticks++; }
    assert(ticks == 1 + (sites + 19) / 20);
    // start fresh, reject rs485 site 100
    Driver x(CAN_SITES, RS485_SITES);
    x.rs485.reject_at = 100;
    x.can.reject_at = -1;
    for (int i = 0; i < 50; i++) x.tick(true);
    assert(!x.discovery_published);
    int stalled = x.rs485.publish_count;
    assert(stalled == 100);  // frozen at the rejection site across ticks
    x.rs485.reject_at = -1;
    ticks = 0;
    while (!x.discovery_published && ticks < 200) { x.tick(true); ticks++; }
    assert(x.discovery_published);
    assert((int) x.rs485.sent.size() == RS485_SITES);  // no duplicates after resume

    // 3. Negative control — the pre-fix completion reset: same driver, old
    //    stream semantics; convergence takes >100 ticks instead of 17.
    OldBugStream can_bug{FakeStream{CAN_SITES}}, rs_bug{FakeStream{RS485_SITES}};
    bool published = false;
    int bug_ticks = 0;
    while (!published && bug_ticks < 500) {
        PublishBudget budget(20);
        bool ok1 = can_bug.pass(budget);
        bool ok2 = rs_bug.pass(budget);
        published = ok1 && ok2;
        bug_ticks++;
    }
    assert(published);
    assert(bug_ticks == 274);  // 38 CAN sites leave two RS485 slots every two ticks
    assert(can_bug.s.publish_count + rs_bug.s.publish_count == 5479);

    // 4. Mid-stream reconnect rewinds both cursors (queue discard during
    //    the gap makes a resume-from-cursor lose sites).
    Driver m(CAN_SITES, RS485_SITES);
    for (int i = 0; i < 5; i++) m.tick(true);
    assert(!m.discovery_published);
    const int before = m.can.publish_count + m.rs485.publish_count;
    m.tick(false);  // debounce tick 1
    m.tick(false);  // debounce tick 2: latched disconnect
    assert(!m.discovery_started);
    for (int i = 0; i < 40 && !m.discovery_published; i++) m.tick(true);
    assert(m.discovery_published);
    // full protocol resend from the top after the rewind; duplicates of
    // the pre-gap sends are expected here (the queue discarded them)
    assert(m.can.publish_count + m.rs485.publish_count == before + sites);
    assert((int) m.rs485.sent.size() == RS485_SITES);

    // 5. Button blast after a completed discovery: budget 250 < 311 sites,
    //    so the blast stops partway (RS485 at 212); the tick must resume it
    //    and every site must land exactly once.
    Driver b(CAN_SITES, RS485_SITES);
    for (int i = 0; i < 1 + (sites + 19) / 20; i++) b.tick(true);
    assert(b.discovery_published);
    const int before_button = b.can.publish_count + b.rs485.publish_count;
    assert(before_button == sites);
    b.button_blast();
    assert(!b.discovery_published);          // yaml forces false after blast
    assert(b.rs485.pos == 250 - CAN_SITES);  // blast stopped partway: 212 of 273
    ticks = 0;
    while (!b.discovery_published && ticks < 200) { b.tick(true); ticks++; }
    assert(b.discovery_published);
    assert(ticks == 4);                       // 61 remaining sites at budget 20
    // within the blast+resume cycle every site landed exactly once: CAN
    // 38 by the blast, RS485 212 by the blast + 61 by the tick resume
    assert(b.can.publish_count == 2 * CAN_SITES);       // once at boot, once by blast
    assert(b.rs485.publish_count == 2 * RS485_SITES);    // once at boot, once by blast+resume
    assert((int) b.can.sent.size() == CAN_SITES);
    assert((int) b.rs485.sent.size() == RS485_SITES);
    (void) before_button;

    // 6. Short gap (single disconnected tick) during discovery rewinds the
    //    streams — the drain task may have discarded accepted-but-unsent
    //    sites, so a mid-cursor resume could leave permanent holes.
    Driver g(CAN_SITES, RS485_SITES);
    for (int i = 0; i < 5; i++) g.tick(true);
    assert(!g.discovery_published);
    const int before_gap = g.can.publish_count + g.rs485.publish_count;
    g.tick(false);   // one poll: below the 2-tick debounce latch...
    assert(g.disconnect_count == 1);
    g.tick(true);    // ...but the short-gap branch still runs
    assert(g.discovery_started);           // short gaps never clear the latch
    ticks = 0;
    while (!g.discovery_published && ticks < 200) { g.tick(true); ticks++; }
    assert(g.discovery_published);
    // rewound to the top: a full clean 311-site pass after the gap
    assert(g.can.publish_count + g.rs485.publish_count == before_gap + sites);

    printf("discovery driver oracle passed\n");
    return 0;
}
