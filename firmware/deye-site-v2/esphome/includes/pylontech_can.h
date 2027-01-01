#pragma once
#include "esphome.h"
#include "mqtt_helpers.h"
#include "hysteresis.h"
#include "availability.h"
#include "gateway_freshness.h"
#include "breadcrumbs.h"
#include "pylontech_protocol.h"

#ifdef USE_MQTT

#include <cstring>

class PylontechCAN {
public:
    PylontechCAN(const char* mqtt_prefix, int num_batteries, const char* device_status_topic)
        : can_prefix_(mqtt_prefix)
        , num_batteries_(num_batteries)
        , device_status_topic_(device_status_topic)
        , availability_((std::string(mqtt_prefix) + "/status").c_str())
    {
    }

    void handle_0x351(const std::vector<uint8_t>& x) {
        bc_mark(BC_CAN_FRAME, 0x51);
        BcScopeGuard bc_frame_guard_;
        frame_count_++;

        if (x.size() < 8) { error_count_++; return; }

        float v_charge_max = can_le_u16(x[0], x[1]) / 10.0f;
        // V1.2 specifies signed limits. This installation accepts only
        // nonnegative magnitudes and uses Shoto's low-voltage extension.
        float i_charge_lim = static_cast<int16_t>(can_le_u16(x[2], x[3])) / 10.0f;
        float i_dis_lim = static_cast<int16_t>(can_le_u16(x[4], x[5])) / 10.0f;
        float v_low_lim = can_le_u16(x[6], x[7]) / 10.0f;

        if (v_charge_max >= 30.0f && v_charge_max <= 65.0f &&
            v_low_lim >= 30.0f && v_low_lim <= 65.0f &&
            i_charge_lim >= 0.0f && i_charge_lim <= 500.0f &&
            i_dis_lim >= 0.0f && i_dis_lim <= 500.0f) {

            if (note_frame_(Limits)) { limits_dirty_ = true; }
            uint32_t now = millis();
            bool heartbeat = (now - hys_v_charge_max_.last_publish >= 60000);
            // The input resolution is 0.1. Equality on consistently scaled
            // values catches a one-step change even when subtraction rounds down.
            bool changed = hys_v_charge_max_.first ||
                           v_charge_max != hys_v_charge_max_.last_val ||
                           v_low_lim != hys_v_low_.last_val ||
                           i_charge_lim != hys_i_charge_.last_val ||
                           i_dis_lim != hys_i_discharge_.last_val ||
                           limits_dirty_;

            if (changed || heartbeat) {
                char val[16];
                bool ok = true;
                snprintf(val, sizeof(val), "%.1f", v_charge_max);
                ok = publish_grouped(ok, "/limit/v_charge_max", val);
                snprintf(val, sizeof(val), "%.1f", v_low_lim);
                ok = publish_grouped(ok, "/limit/v_low", val);
                snprintf(val, sizeof(val), "%.1f", i_charge_lim);
                ok = publish_grouped(ok, "/limit/i_charge", val);
                snprintf(val, sizeof(val), "%.1f", i_dis_lim);
                ok = publish_grouped(ok, "/limit/i_discharge", val);

                if (ok) {
                    hys_v_charge_max_.last_val = v_charge_max;
                    hys_v_charge_max_.last_publish = now;
                    hys_v_charge_max_.first = false;
                    hys_v_low_.last_val = v_low_lim;
                    hys_v_low_.last_publish = now;
                    hys_v_low_.first = false;
                    hys_i_charge_.last_val = i_charge_lim;
                    hys_i_charge_.last_publish = now;
                    hys_i_charge_.first = false;
                    hys_i_discharge_.last_val = i_dis_lim;
                    hys_i_discharge_.last_publish = now;
                    hys_i_discharge_.first = false;
                    fresh_[Limits].ready = true;
                    limits_dirty_ = false;
                } else {
                    limits_dirty_ = true;
                }
            }
        } else {
            // Discarded limits or SOC must be visible even on an otherwise live bus.
            error_count_++;
        }
    }

    void handle_0x355(const std::vector<uint8_t>& x) {
        bc_mark(BC_CAN_FRAME, 0x55);
        BcScopeGuard bc_frame_guard_;
        frame_count_++;

        if (x.size() < 4) { error_count_++; return; }

        uint16_t soc = can_le_u16(x[0], x[1]);
        uint16_t soh = can_le_u16(x[2], x[3]);

        if (soc <= 100 && soh <= 100) {
            if (note_frame_(Soc)) { hys_soc_.first = hys_soh_.first = true; }
            uint32_t now = millis();
            bool heartbeat = (now - last_soc_publish_ >= 60000);
            bool ok = true;

            if (hys_soc_.first || abs((int)soc - (int)hys_soc_.last_val) >= 1 || heartbeat) {
                char val[8];
                snprintf(val, sizeof(val), "%d", soc);
                ok = publish_grouped(ok, "/soc", val);
                if (ok) {
                    hys_soc_.last_val = soc;
                    hys_soc_.first = false;
                }
            }
            if (hys_soh_.first || abs((int)soh - (int)hys_soh_.last_val) >= 1 || heartbeat) {
                char val[8];
                snprintf(val, sizeof(val), "%d", soh);
                ok = publish_grouped(ok, "/soh", val);
                if (ok) {
                    hys_soh_.last_val = soh;
                    hys_soh_.first = false;
                }
            }
            if (ok) fresh_[Soc].ready = true;
            if (heartbeat && ok) {
                last_soc_publish_ = now;
            }
        } else {
            // Discarded limits or SOC must be visible even on an otherwise live bus.
            error_count_++;
        }
    }

    void handle_0x359(const std::vector<uint8_t>& x) {
        bc_mark(BC_CAN_FRAME, 0x59);
        BcScopeGuard bc_frame_guard_;
        frame_count_++;

        if (x.size() < 8) { error_count_++; return; }

        if (note_frame_(Alarm)) { alarms_dirty_ = true; flags_published_ = false; }

        uint64_t flags = 0;
        for (int i = 7; i >= 0; i--) {
            flags = (flags << 8) | x[i];
        }

        uint8_t prot0 = x[0];
        prot_overvolt_ = (prot0 & 0x02) != 0;
        prot_undervolt_ = (prot0 & 0x04) != 0;
        prot_overtemp_ = (prot0 & 0x08) != 0;
        prot_undertemp_ = (prot0 & 0x10) != 0;
        prot_discharge_overcurrent_ = (prot0 & 0x80) != 0;

        uint8_t prot1 = x[1];
        prot_charge_overcurrent_ = (prot1 & 0x01) != 0;
        // Pylontech CAN V1.2 Table 2: system error is bit 3, not bit 7.
        // Unverified on Shoto packs - see PROTOCOL_REFERENCE.md; raw /flags is ground truth
        prot_system_error_ = (prot1 & 0x08) != 0;

        uint8_t warn2 = x[2];
        warn_high_voltage_ = (warn2 & 0x02) != 0;
        warn_low_voltage_ = (warn2 & 0x04) != 0;
        warn_high_temp_ = (warn2 & 0x08) != 0;
        warn_low_temp_ = (warn2 & 0x10) != 0;
        warn_high_discharge_current_ = (warn2 & 0x80) != 0;

        uint8_t warn3 = x[3];
        warn_high_charge_current_ = (warn3 & 0x01) != 0;
        // Pylontech CAN V1.2 Table 4: internal comms fail is bit 3, not bit 7.
        // Unverified on Shoto packs - see PROTOCOL_REFERENCE.md; raw /flags is ground truth
        warn_comms_fail_ = (warn3 & 0x08) != 0;

        module_count_ = x[4];
        status_byte7_ = x[7];

        uint32_t now = millis();
        bool changed = !flags_published_ || flags != last_flags_value_;
        bool heartbeat = (now - last_flags_publish_ >= 60000);

        if (changed || heartbeat) {
            char buf[32];
            snprintf(buf, sizeof(buf), "0x%016llX", flags);
            if (publish_topic("/flags", buf)) {
                flags_published_ = true;
                last_flags_value_ = flags;
                last_flags_publish_ = now;
            }
        }
    }

    void handle_0x35C(const std::vector<uint8_t>& x) {
        bc_mark(BC_CAN_FRAME, 0x5C);
        BcScopeGuard bc_frame_guard_;
        frame_count_++;

        // Pylontech V1.2 table 5 uses byte 0. Shoto pads it to 8 bytes.
        if (x.size() != 1 && x.size() != 2 && x.size() != 8) { error_count_++; return; }

        if (note_frame_(Charge)) { charge_dirty_ = true; }
        charge_flags_ = x[0] & 0xF8;
    }

    void handle_0x370(const std::vector<uint8_t>& x) {
        bc_mark(BC_CAN_FRAME, 0x70);
        BcScopeGuard bc_frame_guard_;
        frame_count_++;

        if (x.size() < 8) { error_count_++; return; }

        // 0x370 temperatures are int16 0.1C, two's complement like the signed
        // 0x356 fields in the Pylontech V1.2 spec; decode signed so sub-zero
        // values don't wrap to ~6500C and trip the sanity gate. Signedness is
        // an assumption - untestable without a real fault/sub-zero weather;
        // positive readings are identical either way.
        float t1 = ((int16_t)can_le_u16(x[0], x[1])) / 10.0f;
        float t2 = ((int16_t)can_le_u16(x[2], x[3])) / 10.0f;
        float tmin = (t1 <= t2) ? t1 : t2;
        float tmax = (t1 > t2) ? t1 : t2;

        float v1 = can_le_u16(x[4], x[5]) / 1000.0f;
        float v2 = can_le_u16(x[6], x[7]) / 1000.0f;

        uint32_t now = millis();
        bool temp_heartbeat = (now - last_temp_publish_ >= 60000);
        bool cell_heartbeat = (now - last_cell_publish_ >= 60000);
        char val[16];

        // -40..100C sanity gate matches the RS485 handler; readings outside it
        // indicates a broken sensor, not an extreme battery - filter silently
        if (tmin >= -40.0f && tmax <= 100.0f) {
            if (note_frame_(Temperatures)) temps_dirty_ = true;
            bool temp_changed = hys_temp_min_.first ||
                                (fabs(tmin - hys_temp_min_.last_val) >= 0.5f) ||
                                (fabs(tmax - hys_temp_max_.last_val) >= 0.5f) ||
                                temps_dirty_;
            if (temp_changed || temp_heartbeat) {
                snprintf(val, sizeof(val), "%.1f", tmin);
                bool ok_t = publish_topic("/ext/temp_min", val);
                snprintf(val, sizeof(val), "%.1f", tmax);
                ok_t = publish_topic("/ext/temp_max", val) && ok_t;
                if (ok_t) {
                    hys_temp_min_.last_val = tmin;
                    hys_temp_min_.first = false;
                    hys_temp_max_.last_val = tmax;
                    hys_temp_max_.first = false;
                    last_temp_publish_ = now;
                    fresh_[Temperatures].ready = true;
                    temps_dirty_ = false;
                } else {
                    temps_dirty_ = true;
                }
            }
        } else {
            // Count individual rejects even before the temperature pair expires.
            error_count_++;
        }

        float vmin = 0, vmax = 0;
        bool v1_valid = (v1 >= 2.0f && v1 <= 4.5f);
        bool v2_valid = (v2 >= 2.0f && v2 <= 4.5f);

        // Gateway feedback P2: a lone surviving extreme must NOT be copied
        // into both minimum and maximum - that manufactured a zero delta
        // and published an apparently-balanced battery. The pair publishes
        // only when BOTH extremes validate (a half-invalid frame is a
        // broken sensor read, not a balanced pack); the last committed
        // values stay until a clean frame arrives.
        if (v1_valid && v2_valid) {
            if (note_frame_(Cells)) cells_dirty_ = true;
            vmin = (v1 < v2) ? v1 : v2;
            vmax = (v1 > v2) ? v1 : v2;

            bool cell_changed = hys_cell_v_min_.first ||
                                (fabs(vmin - hys_cell_v_min_.last_val) >= 0.005f) ||
                                (fabs(vmax - hys_cell_v_max_.last_val) >= 0.005f) ||
                                cells_dirty_;
            if (cell_changed || cell_heartbeat) {
                float delta = vmax - vmin;
                snprintf(val, sizeof(val), "%.3f", vmin);
                bool ok_c = publish_topic("/ext/cell_v_min", val);
                snprintf(val, sizeof(val), "%.3f", vmax);
                ok_c = publish_topic("/ext/cell_v_max", val) && ok_c;
                snprintf(val, sizeof(val), "%.3f", delta);
                ok_c = publish_topic("/ext/cell_v_delta", val) && ok_c;
                if (ok_c) {
                    hys_cell_v_min_.last_val = vmin;
                    hys_cell_v_min_.first = false;
                    hys_cell_v_max_.last_val = vmax;
                    hys_cell_v_max_.first = false;
                    last_cell_publish_ = now;
                    fresh_[Cells].ready = true;
                    cells_dirty_ = false;
                } else {
                    cells_dirty_ = true;
                }
            }
        } else {
            // a half-invalid cell extreme publishes nothing (P2 #4), which
            // freezes min/max/delta at their last values - a permanently
            // broken extreme would otherwise be invisible, so count it
            error_count_++;
        }
    }

    void check_stale() {
        bc_mark(BC_CHECK_STALE);
        BcScopeGuard bc_stale_guard_;
        uint32_t now = millis();

        expire_groups_(now);
        for (size_t i = 0; i < GroupCount; ++i) {
            fresh_[i].service(now, [&](const char* value) {
                bool ok = esphome::mqtt::global_mqtt_client->publish(
                    can_prefix_ + group_suffix_[i], std::string(value), 0, true);
                can_pacer_.pace();
                return ok;
            });
        }
        if (!has_can_rx_) {
            if (!availability_.stale) availability_.mark_stale(esphome::mqtt::global_mqtt_client);
            return;
        }

        uint32_t elapsed = now - last_can_rx_;

        if (elapsed > 30000 && !availability_.stale) {
            availability_.mark_stale(esphome::mqtt::global_mqtt_client);
            has_can_rx_ = false;
        }

        // the availability topic is maintained solely by the checked
        // AvailabilityTracker heartbeat (10s, both states) — the former
        // 10-minute duplicate publish here was unchecked and bypassed it
    }

    void publish_diagnostics() {
        bc_mark(BC_CAN_DIAG);
        BcScopeGuard bc_diag_guard_;
        char payload[16];
        uint32_t now = millis();

        // both-state heartbeat (10s cadence): a dropped availability stamp
        // has no other retry path on the CAN channel
        availability_.heartbeat(esphome::mqtt::global_mqtt_client);

        expire_groups_(now);
        if (fresh_[Charge].seen) {
            if (charge_flags_ != last_charge_state_ || (now - last_charge_publish_ >= 60000) ||
                charge_dirty_) {
                bool ok = publish_mqtt_bool("/can/charge_enabled", charge_flags_ & 0x80);
                ok = publish_mqtt_bool("/can/discharge_enabled", charge_flags_ & 0x40) && ok;
                ok = publish_mqtt_bool("/can/force_charge", charge_flags_ & 0x20) && ok;
                ok = publish_mqtt_bool("/can/force_charge_ii", charge_flags_ & 0x10) && ok;
                ok = publish_mqtt_bool("/can/request_full_charge", charge_flags_ & 0x08) && ok;
                if (ok) {
                    last_charge_state_ = charge_flags_;
                    last_charge_publish_ = now;
                    fresh_[Charge].ready = true;
                    charge_dirty_ = false;
                } else {
                    charge_dirty_ = true;
                }
            }
        }

        if (now - last_diag_publish_ >= 60000 || diag_dirty_) {
            bool ok = true;
            snprintf(payload, sizeof(payload), "%d", frame_count_);
            ok = publish_grouped(ok, "/diag/frame_count", payload);
            snprintf(payload, sizeof(payload), "%d", error_count_);
            ok = publish_grouped(ok, "/diag/error_count", payload);
            snprintf(payload, sizeof(payload), "%lu", (unsigned long)esp_get_free_heap_size());
            ok = publish_grouped(ok, "/diag/free_heap", payload);
            if (ok) {
                last_diag_publish_ = now;
                diag_dirty_ = false;
            } else {
                diag_dirty_ = true;
            }
        }

        if (!fresh_[Alarm].seen) return;

        uint32_t current_state = 0;
        if (prot_overvolt_) current_state |= (1 << 0);
        if (prot_undervolt_) current_state |= (1 << 1);
        if (prot_overtemp_) current_state |= (1 << 2);
        if (prot_undertemp_) current_state |= (1 << 3);
        if (prot_discharge_overcurrent_) current_state |= (1 << 4);
        if (prot_charge_overcurrent_) current_state |= (1 << 5);
        if (prot_system_error_) current_state |= (1 << 6);
        if (warn_high_voltage_) current_state |= (1 << 7);
        if (warn_low_voltage_) current_state |= (1 << 8);
        if (warn_high_temp_) current_state |= (1 << 9);
        if (warn_low_temp_) current_state |= (1 << 10);
        if (warn_high_discharge_current_) current_state |= (1 << 11);
        if (warn_high_charge_current_) current_state |= (1 << 12);
        if (warn_comms_fail_) current_state |= (1 << 13);
        current_state |= ((uint32_t)module_count_ << 16);
        current_state |= ((uint32_t)status_byte7_ << 24);

        bool state_changed = (current_state != last_decoded_state_);
        bool heartbeat = (now - last_decoded_publish_ >= 60000);

        if (state_changed || heartbeat || alarms_dirty_) {
            bool ok = true;
            ok = publish_mqtt_bool("/can/prot_overvolt", prot_overvolt_) && ok;
            ok = publish_mqtt_bool("/can/prot_undervolt", prot_undervolt_) && ok;
            ok = publish_mqtt_bool("/can/prot_overtemp", prot_overtemp_) && ok;
            ok = publish_mqtt_bool("/can/prot_undertemp", prot_undertemp_) && ok;
            ok = publish_mqtt_bool("/can/prot_discharge_overcurrent", prot_discharge_overcurrent_) && ok;
            ok = publish_mqtt_bool("/can/prot_charge_overcurrent", prot_charge_overcurrent_) && ok;
            ok = publish_mqtt_bool("/can/prot_system_error", prot_system_error_) && ok;

            ok = publish_mqtt_bool("/can/warn_high_voltage", warn_high_voltage_) && ok;
            ok = publish_mqtt_bool("/can/warn_low_voltage", warn_low_voltage_) && ok;
            ok = publish_mqtt_bool("/can/warn_high_temp", warn_high_temp_) && ok;
            ok = publish_mqtt_bool("/can/warn_low_temp", warn_low_temp_) && ok;
            ok = publish_mqtt_bool("/can/warn_high_discharge_current", warn_high_discharge_current_) && ok;
            ok = publish_mqtt_bool("/can/warn_high_charge_current", warn_high_charge_current_) && ok;
            ok = publish_mqtt_bool("/can/warn_comms_fail", warn_comms_fail_) && ok;

            snprintf(payload, sizeof(payload), "%d", module_count_);
            ok = publish_grouped(ok, "/can/module_count", payload);
            snprintf(payload, sizeof(payload), "%d", status_byte7_);
            ok = publish_grouped(ok, "/can/status_byte7", payload);

            std::string summary = compute_alarm_summary();
            ok = publish_grouped(ok, "/can/alarm_summary", summary.c_str());

            if (ok) {
                last_decoded_state_ = current_state;
                last_decoded_publish_ = now;
                fresh_[Alarm].ready = flags_published_;
                alarms_dirty_ = !flags_published_;
            } else {
                // a partial group leaves the wire disagreeing with the
                // committed state (an OFF that landed, an ON that did not):
                // stay dirty so the next pass repairs the wire regardless
                // of what the observed value does next
                alarms_dirty_ = true;
            }
        }
    }

    // Once per connection: state resets only; publishing lives in the
    // resumable checked stream of publish_discovery().
    void on_mqtt_connect() {
        for (auto& f : fresh_) { f.invalidate(); f.announced = false; }
        reset_value_hysteresis();
        last_diag_publish_ = 0;
        restart_discovery();
    }

    void restart_discovery() { disc_pos_ = 0; }

    // short MQTT gap (< 6s debounce): discovery survives (retained), but
    // value updates lost during the outage must be re-sent
    void on_short_reconnect() {
        availability_.on_connect(esphome::mqtt::global_mqtt_client);
        for (auto& f : fresh_) { f.invalidate(); f.announced = false; }
        reset_value_hysteresis();
    }

    bool publish_discovery(PublishBudget &budget) {
        if (!esphome::mqtt::global_mqtt_client || !esphome::mqtt::global_mqtt_client->is_connected()) return false;
        bc_mark(BC_PUB_DISC);
        BcScopeGuard bc_disc_guard_;
        int ord = 0;

        // Availability stamp leads the checked stream; the cursor skips
        // sites an earlier pass already landed.
        ord++;
        if (ord > disc_pos_) {
            if (!budget.take() || !availability_.on_connect(esphome::mqtt::global_mqtt_client)) return false;
            disc_pos_ = ord;
        }

        char topic[160];
        char payload[768];

        const char* device_json = R"("device":{"identifiers":["deye_bms_can"],"name":"Deye BMS CAN","manufacturer":"Pylontech","model":"BMS CAN"})";
        const auto device_avail = gateway_availability(device_status_topic_);
        auto group_avail = [&](Group group) {
            return gateway_availability(device_status_topic_, can_prefix_ + group_suffix_[group]);
        };

        snprintf(topic, sizeof(topic), "homeassistant/sensor/deye_bms/can_soc/config");
        ord++;
        if (ord > disc_pos_) {
            if (build_ha_sensor_payload(payload, sizeof(payload), "BMS SOC", (can_prefix_ + "/soc").c_str(), "deye_bms_can_soc", "%", "battery", "measurement", group_avail(Soc).c_str(), device_json)) {
                if (!budget.take() || !esphome::mqtt::global_mqtt_client->publish(std::string(topic), std::string(payload), 0, true)) return false;
            }
            disc_pos_ = ord;
        }

        snprintf(topic, sizeof(topic), "homeassistant/sensor/deye_bms/can_soh/config");
        ord++;
        if (ord > disc_pos_) {
            if (build_ha_sensor_payload(payload, sizeof(payload), "BMS SOH", (can_prefix_ + "/soh").c_str(), "deye_bms_can_soh", "%", "battery", "measurement", group_avail(Soc).c_str(), device_json, "mdi:battery-heart-variant")) {
                if (!budget.take() || !esphome::mqtt::global_mqtt_client->publish(std::string(topic), std::string(payload), 0, true)) return false;
            }
            disc_pos_ = ord;
        }

        const char* limit_sensors[][4] = {
            {"v_charge_max", "BMS Charge Voltage Max", "V", "voltage"},
            {"v_low", "BMS Discharge Voltage Min", "V", "voltage"},
            {"i_charge", "BMS Charge Current Limit", "A", "current"},
            {"i_discharge", "BMS Discharge Current Limit", "A", "current"},
        };
        for (int i = 0; i < 4; i++) {
            char uid[64];
            snprintf(uid, sizeof(uid), "deye_bms_can_%s", limit_sensors[i][0]);
            char st[80];
            snprintf(st, sizeof(st), "%s/limit/%s", can_prefix_.c_str(), limit_sensors[i][0]);
            snprintf(topic, sizeof(topic), "homeassistant/sensor/deye_bms/can_%s/config", limit_sensors[i][0]);
            ord++;
            if (ord > disc_pos_) {
                if (build_ha_sensor_payload(payload, sizeof(payload), limit_sensors[i][1], st, uid, limit_sensors[i][2], limit_sensors[i][3], "measurement", group_avail(Limits).c_str(), device_json)) {
                    if (!budget.take() || !esphome::mqtt::global_mqtt_client->publish(std::string(topic), std::string(payload), 0, true)) return false;
                }
                disc_pos_ = ord;
            }
        }

        const char* ext_sensors[][4] = {
            {"cell_v_min", "BMS Cell Voltage Min", "V", "voltage"},
            {"cell_v_max", "BMS Cell Voltage Max", "V", "voltage"},
            {"cell_v_delta", "BMS Cell Voltage Delta", "V", "voltage"},
            {"temp_min", "BMS Temperature Min", "°C", "temperature"},
            {"temp_max", "BMS Temperature Max", "°C", "temperature"},
        };
        for (int i = 0; i < 5; i++) {
            char uid[64];
            snprintf(uid, sizeof(uid), "deye_bms_can_%s", ext_sensors[i][0]);
            char st[80];
            snprintf(st, sizeof(st), "%s/ext/%s", can_prefix_.c_str(), ext_sensors[i][0]);
            snprintf(topic, sizeof(topic), "homeassistant/sensor/deye_bms/can_%s/config", ext_sensors[i][0]);
            ord++;
            if (ord > disc_pos_) {
                if (build_ha_sensor_payload(payload, sizeof(payload), ext_sensors[i][1], st, uid, ext_sensors[i][2], ext_sensors[i][3], "measurement", group_avail(i < 3 ? Cells : Temperatures).c_str(), device_json)) {
                    if (!budget.take() || !esphome::mqtt::global_mqtt_client->publish(std::string(topic), std::string(payload), 0, true)) return false;
                }
                disc_pos_ = ord;
            }
        }

        snprintf(topic, sizeof(topic), "homeassistant/sensor/deye_bms/can_flags/config");
        ord++;
        if (ord > disc_pos_) {
            if (build_ha_sensor_payload(payload, sizeof(payload), "BMS Flags Raw", (can_prefix_ + "/flags").c_str(), "deye_bms_can_flags", "", "", "", group_avail(Alarm).c_str(), device_json, "mdi:flag", "diagnostic")) {
                if (!budget.take() || !esphome::mqtt::global_mqtt_client->publish(std::string(topic), std::string(payload), 0, true)) return false;
            }
            disc_pos_ = ord;
        }

        snprintf(topic, sizeof(topic), "homeassistant/sensor/deye_bms/can_free_heap/config");
        ord++;
        if (ord > disc_pos_) {
            if (build_ha_sensor_payload(payload, sizeof(payload), "ESP Free Heap", (can_prefix_ + "/diag/free_heap").c_str(), "deye_bms_can_free_heap", "bytes", "", "", device_avail.c_str(), device_json, "mdi:memory", "diagnostic")) {
                if (!budget.take() || !esphome::mqtt::global_mqtt_client->publish(std::string(topic), std::string(payload), 0, true)) return false;
            }
            disc_pos_ = ord;
        }

        snprintf(topic, sizeof(topic), "homeassistant/sensor/deye_bms/can_frame_count/config");
        ord++;
        if (ord > disc_pos_) {
            if (build_ha_sensor_payload(payload, sizeof(payload), "CAN Frame Count", (can_prefix_ + "/diag/frame_count").c_str(), "deye_bms_can_frame_count", "", "", "", device_avail.c_str(), device_json, "mdi:counter", "diagnostic")) {
                if (!budget.take() || !esphome::mqtt::global_mqtt_client->publish(std::string(topic), std::string(payload), 0, true)) return false;
            }
            disc_pos_ = ord;
        }

        snprintf(topic, sizeof(topic), "homeassistant/sensor/deye_bms/can_error_count/config");
        ord++;
        if (ord > disc_pos_) {
            if (build_ha_sensor_payload(payload, sizeof(payload), "CAN Error Count", (can_prefix_ + "/diag/error_count").c_str(), "deye_bms_can_error_count", "", "", "", device_avail.c_str(), device_json, "mdi:alert-circle", "diagnostic")) {
                if (!budget.take() || !esphome::mqtt::global_mqtt_client->publish(std::string(topic), std::string(payload), 0, true)) return false;
            }
            disc_pos_ = ord;
        }

        snprintf(topic, sizeof(topic), "homeassistant/sensor/deye_bms/can_module_count/config");
        ord++;
        if (ord > disc_pos_) {
            if (build_ha_sensor_payload(payload, sizeof(payload), "CAN Module Count", (can_prefix_ + "/can/module_count").c_str(), "deye_bms_can_module_count", "", "", "", group_avail(Alarm).c_str(), device_json, "mdi:battery-multiple")) {
                if (!budget.take() || !esphome::mqtt::global_mqtt_client->publish(std::string(topic), std::string(payload), 0, true)) return false;
            }
            disc_pos_ = ord;
        }

        snprintf(topic, sizeof(topic), "homeassistant/sensor/deye_bms/can_status_byte7/config");
        ord++;
        if (ord > disc_pos_) {
            if (build_ha_sensor_payload(payload, sizeof(payload), "CAN Status Byte 7", (can_prefix_ + "/can/status_byte7").c_str(), "deye_bms_can_status_byte7", "", "", "", group_avail(Alarm).c_str(), device_json, "mdi:information-outline", "diagnostic")) {
                if (!budget.take() || !esphome::mqtt::global_mqtt_client->publish(std::string(topic), std::string(payload), 0, true)) return false;
            }
            disc_pos_ = ord;
        }

        snprintf(topic, sizeof(topic), "homeassistant/sensor/deye_bms/can_alarm_summary/config");
        ord++;
        if (ord > disc_pos_) {
            if (build_ha_sensor_payload(payload, sizeof(payload), "CAN Alarm Summary", (can_prefix_ + "/can/alarm_summary").c_str(), "deye_bms_can_alarm_summary", "", "", "", group_avail(Alarm).c_str(), device_json, "mdi:alert")) {
                if (!budget.take() || !esphome::mqtt::global_mqtt_client->publish(std::string(topic), std::string(payload), 0, true)) return false;
            }
            disc_pos_ = ord;
        }

        const char* bin_names[][3] = {
            {"charge_enabled", "CAN Charge Enabled", "mdi:battery-charging"},
            {"discharge_enabled", "CAN Discharge Enabled", "mdi:battery-minus"},
            {"force_charge", "CAN Force Charge Request I", "mdi:battery-alert"},
            {"force_charge_ii", "CAN Force Charge Request II", "mdi:battery-alert"},
            {"request_full_charge", "CAN Request Full Charge", "mdi:battery-charging"},
        };
        for (size_t i = 0; i < sizeof(bin_names) / sizeof(*bin_names); i++) {
            char uid[64];
            snprintf(uid, sizeof(uid), "deye_bms_can_%s", bin_names[i][0]);
            char st[80];
            snprintf(st, sizeof(st), "%s/can/%s", can_prefix_.c_str(), bin_names[i][0]);
            snprintf(topic, sizeof(topic), "homeassistant/binary_sensor/deye_bms/can_%s/config", bin_names[i][0]);
            ord++;
            if (ord > disc_pos_) {
                if (build_ha_binary_sensor_payload(payload, sizeof(payload), bin_names[i][1], st, uid, "", bin_names[i][2], "1", "0", group_avail(Charge).c_str(), device_json)) {
                    if (!budget.take() || !esphome::mqtt::global_mqtt_client->publish(std::string(topic), std::string(payload), 0, true)) return false;
                }
                disc_pos_ = ord;
            }
        }

        const char* prot_names[][3] = {
            {"prot_overvolt", "CAN Protection Overvolt", "mdi:flash-alert"},
            {"prot_undervolt", "CAN Protection Undervolt", "mdi:flash-off"},
            {"prot_overtemp", "CAN Protection Overtemp", "mdi:thermometer-alert"},
            {"prot_undertemp", "CAN Protection Undertemp", "mdi:snowflake-alert"},
            {"prot_discharge_overcurrent", "CAN Protection Discharge OC", "mdi:current-dc"},
            {"prot_charge_overcurrent", "CAN Protection Charge OC", "mdi:current-dc"},
            {"prot_system_error", "CAN Protection System Error", "mdi:alert-circle"},
        };
        for (int i = 0; i < 7; i++) {
            char uid[64];
            snprintf(uid, sizeof(uid), "deye_bms_can_%s", prot_names[i][0]);
            char st[80];
            snprintf(st, sizeof(st), "%s/can/%s", can_prefix_.c_str(), prot_names[i][0]);
            snprintf(topic, sizeof(topic), "homeassistant/binary_sensor/deye_bms/can_%s/config", prot_names[i][0]);
            ord++;
            if (ord > disc_pos_) {
                if (build_ha_binary_sensor_payload(payload, sizeof(payload), prot_names[i][1], st, uid, "problem", prot_names[i][2], "1", "0", group_avail(Alarm).c_str(), device_json)) {
                    if (!budget.take() || !esphome::mqtt::global_mqtt_client->publish(std::string(topic), std::string(payload), 0, true)) return false;
                }
                disc_pos_ = ord;
            }
        }

        const char* warn_names[][3] = {
            {"warn_high_voltage", "CAN Warning High Voltage", "mdi:flash"},
            {"warn_low_voltage", "CAN Warning Low Voltage", "mdi:flash-outline"},
            {"warn_high_temp", "CAN Warning High Temp", "mdi:thermometer-high"},
            {"warn_low_temp", "CAN Warning Low Temp", "mdi:thermometer-low"},
            {"warn_high_discharge_current", "CAN Warning High Discharge", "mdi:current-dc"},
            {"warn_high_charge_current", "CAN Warning High Charge", "mdi:current-dc"},
        };
        for (int i = 0; i < 6; i++) {
            char uid[64];
            snprintf(uid, sizeof(uid), "deye_bms_can_%s", warn_names[i][0]);
            char st[80];
            snprintf(st, sizeof(st), "%s/can/%s", can_prefix_.c_str(), warn_names[i][0]);
            snprintf(topic, sizeof(topic), "homeassistant/binary_sensor/deye_bms/can_%s/config", warn_names[i][0]);
            ord++;
            if (ord > disc_pos_) {
                if (build_ha_binary_sensor_payload(payload, sizeof(payload), warn_names[i][1], st, uid, "", warn_names[i][2], "1", "0", group_avail(Alarm).c_str(), device_json)) {
                    if (!budget.take() || !esphome::mqtt::global_mqtt_client->publish(std::string(topic), std::string(payload), 0, true)) return false;
                }
                disc_pos_ = ord;
            }
        }

        snprintf(topic, sizeof(topic), "homeassistant/binary_sensor/deye_bms/can_warn_comms_fail/config");
        ord++;
        if (ord > disc_pos_) {
            if (build_ha_binary_sensor_payload(payload, sizeof(payload), "CAN Warning Comms Fail", (can_prefix_ + "/can/warn_comms_fail").c_str(), "deye_bms_can_warn_comms_fail", "problem", "mdi:lan-disconnect", "1", "0", group_avail(Alarm).c_str(), device_json)) {
                if (!budget.take() || !esphome::mqtt::global_mqtt_client->publish(std::string(topic), std::string(payload), 0, true)) return false;
            }
            disc_pos_ = ord;
        }
        // done streams keep disc_pos_ at the end: a re-call skips every
        // site and returns true consuming no budget. Restarting the cursor
        // here would replay the whole stream every tick and starve the
        // second handler (review blocker 1). Only on_mqtt_connect (new
        // connection) and restart_discovery (button) rewind it.
        return true;
    }

private:
    std::string can_prefix_;
    int num_batteries_;
    std::string device_status_topic_;
    AvailabilityTracker availability_;
    enum Group { Limits, Soc, Alarm, Charge, Cells, Temperatures, GroupCount };
    static constexpr const char* group_suffix_[GroupCount] = {
        "/fresh/351", "/fresh/355", "/fresh/359", "/fresh/35c", "/fresh/370_cells", "/fresh/370_temps"
    };
    GatewayFreshness fresh_[GroupCount];

    void expire_groups_(uint32_t now) {
        for (auto& group : fresh_) group.expire(now, 30000);
    }

    bool note_frame_(Group group) {
        last_can_rx_ = millis();
        has_can_rx_ = true;
        availability_.mark_online(esphome::mqtt::global_mqtt_client);
        fresh_[group].expire(last_can_rx_, 30000);
        return fresh_[group].sample(last_can_rx_);
    }
    PublishPacer can_pacer_;
    int disc_pos_ = 0;

    uint32_t last_can_rx_ = 0;
    bool has_can_rx_ = false;
    int frame_count_ = 0;
    int error_count_ = 0;

    HysteresisFloat hys_v_charge_max_;
    HysteresisFloat hys_v_low_;
    HysteresisFloat hys_i_charge_;
    HysteresisFloat hys_i_discharge_;

    HysteresisInt hys_soc_;
    HysteresisInt hys_soh_;
    uint32_t last_soc_publish_ = 0;

    bool flags_published_ = false;
    uint64_t last_flags_value_ = 0;
    uint32_t last_flags_publish_ = 0;

    uint8_t charge_flags_ = 0;
    uint8_t last_charge_state_ = 0xFF;
    uint32_t last_charge_publish_ = 0;

    HysteresisFloat hys_temp_min_;
    HysteresisFloat hys_temp_max_;
    HysteresisFloat hys_cell_v_min_;
    HysteresisFloat hys_cell_v_max_;
    uint32_t last_temp_publish_ = 0;
    uint32_t last_cell_publish_ = 0;

    bool prot_overvolt_ = false;
    bool prot_undervolt_ = false;
    bool prot_overtemp_ = false;
    bool prot_undertemp_ = false;
    bool prot_discharge_overcurrent_ = false;
    bool prot_charge_overcurrent_ = false;
    bool prot_system_error_ = false;
    bool warn_high_voltage_ = false;
    bool warn_low_voltage_ = false;
    bool warn_high_temp_ = false;
    bool warn_low_temp_ = false;
    bool warn_high_discharge_current_ = false;
    bool warn_high_charge_current_ = false;
    bool warn_comms_fail_ = false;
    int module_count_ = 0;
    int status_byte7_ = 0;

    uint32_t last_decoded_state_ = 0;
    uint32_t last_decoded_publish_ = 0;
    uint32_t last_diag_publish_ = 0;

    // Partial-group latches (review follow-up on #112): when some members
    // of a publish group land and others are refused, the WIRE disagrees
    // with the last fully committed group; if the observed value then
    // returns to the committed one, neither change-detection nor the
    // delta gates would ever repair it - the repro: overvolt OFF landed,
    // overvolt returned, its ON correction waited for the heartbeat while
    // HA showed an active alarm as OFF. A group that failed (fully or
    // partially) stays dirty and re-attempts at every opportunity until a
    // COMPLETE retry succeeds. Single-topic publishes have no partial
    // landing (refused singles never touch the wire) and need no latch.
    bool limits_dirty_ = false;
    bool temps_dirty_ = false;
    bool cells_dirty_ = false;
    bool charge_dirty_ = false;
    bool diag_dirty_ = false;
    bool alarms_dirty_ = true;

    // Commit-on-acceptance (gateway feedback P2, ported from the RS485
    // handler's #53 contract): async pool semantics make false =
    // refused/discarded, so callers must gate every hysteresis state
    // advance and timestamp on the acceptance result - a rejected value
    // retries on the next frame, never silently deferred to a heartbeat
    // boundary (up to 60 s with no update, the reproduced failure).
    bool publish_topic(const char* suffix, const char* value) {
        if (!esphome::mqtt::global_mqtt_client || !esphome::mqtt::global_mqtt_client->is_connected()) return false;
        bc_pub_begin();
        bool sent = esphome::mqtt::global_mqtt_client->publish(can_prefix_ + suffix, std::string(value));
        bc_pub_end();
        can_pacer_.pace();
        return sent;
    }

    void reset_value_hysteresis() {
        hys_v_charge_max_.reset();
        hys_v_low_.reset();
        hys_i_charge_.reset();
        hys_i_discharge_.reset();
        hys_soc_.reset();
        hys_soh_.reset();
        hys_temp_min_.reset();
        hys_temp_max_.reset();
        hys_cell_v_min_.reset();
        hys_cell_v_max_.reset();

        flags_published_ = false;
        last_flags_value_ = 0;
        last_flags_publish_ = 0;
        last_soc_publish_ = 0;
        last_temp_publish_ = 0;
        last_cell_publish_ = 0;
        last_charge_state_ = 0xFF;
        last_charge_publish_ = 0;
        last_decoded_state_ = 0;
        last_decoded_publish_ = 0;
        limits_dirty_ = false;
        temps_dirty_ = false;
        cells_dirty_ = false;
        charge_dirty_ = false;
        diag_dirty_ = false;
        alarms_dirty_ = true;
    }

    bool publish_mqtt_bool(const char* suffix, bool value) {
        return publish_topic(suffix, value ? "1" : "0");
    }

    // Group-commit helper: publish AND fold the result into ok_so_far.
    // The publish is always evaluated (left operand); the caller commits
    // its whole group only when every member accepted - a partial group
    // re-publishes idempotently on retry (retained values, duplicate
    // landing harmless), a partial commit would strand the refused tail.
    bool publish_grouped(bool ok_so_far, const char* suffix, const char* value) {
        return publish_topic(suffix, value) && ok_so_far;
    }

    std::string compute_alarm_summary() {
        std::string alarms;
        if (prot_overvolt_) { if (!alarms.empty()) alarms += ","; alarms += "P:OV"; }
        if (prot_undervolt_) { if (!alarms.empty()) alarms += ","; alarms += "P:UV"; }
        if (prot_overtemp_) { if (!alarms.empty()) alarms += ","; alarms += "P:OT"; }
        if (prot_undertemp_) { if (!alarms.empty()) alarms += ","; alarms += "P:UT"; }
        if (prot_discharge_overcurrent_) { if (!alarms.empty()) alarms += ","; alarms += "P:DOC"; }
        if (prot_charge_overcurrent_) { if (!alarms.empty()) alarms += ","; alarms += "P:COC"; }
        if (prot_system_error_) { if (!alarms.empty()) alarms += ","; alarms += "P:SYS"; }
        if (warn_high_voltage_) { if (!alarms.empty()) alarms += ","; alarms += "W:HV"; }
        if (warn_low_voltage_) { if (!alarms.empty()) alarms += ","; alarms += "W:LV"; }
        if (warn_high_temp_) { if (!alarms.empty()) alarms += ","; alarms += "W:HT"; }
        if (warn_low_temp_) { if (!alarms.empty()) alarms += ","; alarms += "W:LT"; }
        if (warn_high_discharge_current_) { if (!alarms.empty()) alarms += ","; alarms += "W:HDI"; }
        if (warn_high_charge_current_) { if (!alarms.empty()) alarms += ","; alarms += "W:HCI"; }
        if (warn_comms_fail_) { if (!alarms.empty()) alarms += ","; alarms += "W:COMM"; }
        if (module_count_ != num_batteries_) {
            char buf[32];
            if (!alarms.empty()) alarms += " ";
            snprintf(buf, sizeof(buf), "[%d/%d mods]", module_count_, num_batteries_);
            alarms += buf;
        }
        return alarms.empty() ? "OK" : alarms;
    }
};

#endif
