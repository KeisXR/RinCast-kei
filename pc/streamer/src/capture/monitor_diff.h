// Whether a monitor changed under a running desktop stream: what was streamed against what
// EnumerateMonitors() sees now. Kept apart from the platform code so pc/streamer/tests can
// check it on the host.
#pragma once

#include <algorithm>
#include <cmath>
#include <string>
#include <vector>

#include "monitors.h"

namespace rcs {

// The same monitor, but its picture now comes in a different size, way round or colour space:
// a stream configured for the old one has to start over.
inline bool MonitorModeChanged(const MonitorInfo& before, const MonitorInfo& now) {
    return before.width != now.width || before.height != now.height || before.rotation != now.rotation ||
           before.hdrEnabled != now.hdrEnabled ||
           (now.hdrEnabled && std::fabs(before.sdrWhiteNits - now.sdrWhiteNits) > 0.5f) ||
           before.index != now.index;
}

struct MonitorDiff {
    bool changed = false;            // the running streams have to restart
    std::vector<std::string> keep;   // streamed monitors that are still there, in the old order
};

// streamed: the monitors with running streams. now: what is attached now. all: the headset asked
// for every monitor, so one that appeared joins in.
inline MonitorDiff DiffMonitors(const std::vector<MonitorInfo>& streamed, const std::vector<MonitorInfo>& now,
                                bool all) {
    MonitorDiff d;
    for (const auto& s : streamed) {
        auto it = std::find_if(now.begin(), now.end(), [&](const MonitorInfo& m) { return m.id == s.id; });
        if (it == now.end()) {
            d.changed = true;  // unplugged
            continue;
        }
        if (MonitorModeChanged(s, *it)) d.changed = true;
        d.keep.push_back(s.id);
    }
    if (all && !streamed.empty()) {
        for (const auto& m : now) {
            const bool known = std::any_of(streamed.begin(), streamed.end(), [&](const MonitorInfo& s) { return s.id == m.id; });
            if (!known) d.changed = true;  // plugged in
        }
    }
    return d;
}

}  // namespace rcs
