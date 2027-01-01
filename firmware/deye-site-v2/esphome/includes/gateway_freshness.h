#pragma once
#include <cstdint>
#include <string>

// Arrival, acceptance of a complete value group and the retained HA stamp
// are independent. Retrying MQTT must never extend the life of a sample.
struct GatewayFreshness {
    bool seen = false;
    bool ready = false;
    bool announced = false;
    bool announced_online = false;
    uint32_t last_rx = 0;
    uint32_t last_stamp = 0;

    bool expire(uint32_t now, uint32_t lifetime) {
        if (!seen || now - last_rx <= lifetime) return false;
        invalidate();
        return true;
    }

    void invalidate() {
        seen = ready = false;
    }

    bool sample(uint32_t now) {
        bool first = !seen;
        seen = true;
        last_rx = now;
        return first;
    }

    template<class Send>
    void service(uint32_t now, Send send) {
        const bool online = seen && ready;
        if (announced && online == announced_online && now - last_stamp < 30000) return;
        if (send(online ? "online" : "offline")) {
            announced_online = online;
            announced = true;
            last_stamp = now;
        }
    }
};

// HA defaults to online/offline. Never bind a poll alarm to the availability
// of the very data it diagnoses. A transport outage still gates all entities.
inline std::string gateway_availability(const std::string& device, const std::string& group = {}) {
    std::string s = R"("availability":[{"topic":")" + device + R"("})";
    if (!group.empty()) s += R"(,{"topic":")" + group + R"("})";
    return s + R"(],"availability_mode":"all")";
}
