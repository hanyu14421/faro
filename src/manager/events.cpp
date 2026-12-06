// Faro — state-change event publishing for `subscribe`.
// SPDX-License-Identifier: MIT
#include <map>
#include <string>
#include <utility>

#include "faro/service.h"
#include "ipc/json.hpp"
#include "manager/manager.hpp"

namespace faro {
namespace {

#if defined(__cpp_lib_to_underlying) && __cpp_lib_to_underlying >= 202110L
std::string state_number(enum faro_state state)
{
    return std::to_string(std::to_underlying(state));
}
#else
std::string state_number(enum faro_state state)
{
    return std::to_string(static_cast<int>(state));
}
#endif

std::string snapshot_of(const Unit &u)
{
    return state_number(u.svc.state) + "/" + state_number(u.svc.target) + "/" +
           std::to_string(u.svc.failed) + "/" + std::to_string(u.svc.generation) + "/" +
           std::to_string(u.svc.pid);
}

std::string unit_event(const Unit &u, uint64_t seq)
{
    return "{\"event\":\"unit\",\"unit\":" + quote(u.key) + ",\"state\":" +
           quote(faro_state_name(u.svc.state)) + ",\"target\":" +
           quote(faro_state_name(u.svc.target)) + ",\"failed\":" +
           (u.svc.failed != 0 ? "true" : "false") + ",\"pid\":" + std::to_string(u.svc.pid) +
           ",\"generation\":" + std::to_string(u.svc.generation) +
           ",\"seq\":" + std::to_string(seq) + "}";
}

}  // namespace

void Manager::set_event_sink(EventSink sink)
{
    event_sink_ = std::move(sink);
}

void Manager::publish_events()
{
    std::map<std::string, std::string> seen;

    for (const Unit &u : units_) {
        std::string snap = snapshot_of(u);
        auto it = shadow_.find(u.key);

        if (it != shadow_.end() && it->second == snap) {
            seen[u.key] = snap;
            continue;
        }
        seen[u.key] = snap;
        if (event_sink_) {
            event_sink_(unit_event(u, ++event_seq_));
        }
    }
    for (const auto &kv : shadow_) {
        if (seen.count(kv.first) == 0 && event_sink_) {
            event_sink_("{\"event\":\"unit-removed\",\"unit\":" + quote(kv.first) +
                        ",\"seq\":" + std::to_string(++event_seq_) + "}");
        }
    }
    shadow_.swap(seen);
}

std::string Manager::snapshot_events() const
{
    std::string out;

    for (const Unit &u : units_) {
        if (!out.empty()) {
            out.push_back('\n');
        }
        out += unit_event(u, 0);
    }
    return out;
}

}  // namespace faro
