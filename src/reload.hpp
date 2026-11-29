#pragma once

#include "config.hpp"

#include <string>
#include <vector>

namespace junction {

/// The keys in which a new configuration differs from the one a gateway runs with.
struct ConfigChanges {
    /// Keys a running gateway applies at once: `log_level`, `auth.tokens`,
    /// `limits.max_inflight_calls`, `limits.max_inflight_per_upstream`, `limits.call_timeout_ms`,
    /// `limits.memory_budget_bytes`, `limits.amplification` and `upstreams.<id>.max_inflight`.
    std::vector<std::string> live;
    /// Keys whose new value takes effect only when the gateway starts again.
    std::vector<std::string> restart;
};

/// Compares @p next with @p running, key by key. Turning client authentication on or off, and
/// adding, removing or changing an upstream other than in its `max_inflight`, take a restart.
ConfigChanges compare_configs(const Config& running, const Config& next);

/// What a reload did.
struct ReloadResult {
    bool applied = false;
    ConfigChanges changes;
    /// Why the gateway kept its configuration; empty when it applied the new one.
    std::string error;
};

}  // namespace junction
