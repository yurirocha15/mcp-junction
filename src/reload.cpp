#include "reload.hpp"

#include <map>
#include <utility>

namespace junction {

namespace {

void note(std::vector<std::string>& keys, bool changed, std::string key) {
    if (changed) {
        keys.push_back(std::move(key));
    }
}

}  // namespace

ConfigChanges compare_configs(const Config& running, const Config& next) {
    ConfigChanges changes;
    auto& live = changes.live;
    auto& restart = changes.restart;

    note(restart, running.listen_host != next.listen_host, "listen.host");
    note(restart, running.listen_port != next.listen_port, "listen.port");
    note(restart, running.insecure_bind != next.insecure_bind, "listen.insecure_bind");
    note(restart, running.allowed_origins != next.allowed_origins, "listen.allowed_origins");
    note(restart, running.allowed_hosts != next.allowed_hosts, "listen.allowed_hosts");
    if (running.listen_tls && next.listen_tls) {
        // The listener takes a new certificate, key, client authorities and minimum version for
        // the connections it accepts next; it switches between TLS and plain TCP only at start.
        auto same_interval = *next.listen_tls;
        same_interval.check_interval = running.listen_tls->check_interval;
        note(live, *running.listen_tls != same_interval, "listen.tls");
        note(restart, running.listen_tls->check_interval != next.listen_tls->check_interval,
             "listen.tls.check_interval_ms");
    } else {
        note(restart, running.listen_tls.has_value() != next.listen_tls.has_value(), "listen.tls");
    }

    note(restart, running.admin_enabled != next.admin_enabled, "admin.enabled");
    note(restart, running.admin_host != next.admin_host, "admin.host");
    note(restart, running.admin_port != next.admin_port, "admin.port");
    note(restart, running.admin_insecure_bind != next.admin_insecure_bind, "admin.insecure_bind");

    // The listener checks tokens only when it started with authentication.
    if (running.authenticates() != next.authenticates()) {
        restart.emplace_back("auth.tokens");
    } else {
        note(live, running.client_tokens != next.client_tokens, "auth.tokens");
    }
    note(restart, running.client_oauth != next.client_oauth, "auth.oauth");

    note(restart, running.io_threads != next.io_threads, "io_threads");
    note(live, running.log_level != next.log_level, "log_level");

    note(restart, running.clients_per_upstream != next.clients_per_upstream,
         "limits.clients_per_upstream");
    note(live, running.max_inflight_calls != next.max_inflight_calls, "limits.max_inflight_calls");
    note(live, running.max_inflight_per_upstream != next.max_inflight_per_upstream,
         "limits.max_inflight_per_upstream");
    note(restart, running.max_result_bytes != next.max_result_bytes, "limits.max_result_bytes");
    note(live, running.amplification != next.amplification, "limits.amplification");
    note(live, running.memory_budget_bytes != next.memory_budget_bytes, "limits.memory_budget_bytes");
    note(restart, running.max_catalog_items != next.max_catalog_items, "limits.max_catalog_items");
    note(restart, running.max_catalog_bytes != next.max_catalog_bytes, "limits.max_catalog_bytes");
    note(restart, running.max_entry_bytes != next.max_entry_bytes, "limits.max_entry_bytes");
    note(restart, running.max_description_chars != next.max_description_chars,
         "limits.max_description_chars");
    note(restart, running.max_stdio_children != next.max_stdio_children, "limits.max_stdio_children");
    note(restart, running.page_size != next.page_size, "limits.page_size");
    note(live, running.call_timeout != next.call_timeout, "limits.call_timeout_ms");
    note(restart, running.drain_timeout != next.drain_timeout, "limits.drain_timeout_ms");
    note(restart, running.upstream_close_timeout != next.upstream_close_timeout,
         "limits.upstream_close_timeout_ms");
    note(restart, running.shutdown_timeout != next.shutdown_timeout, "limits.shutdown_timeout_ms");
    note(restart, running.restart_backoff_initial != next.restart_backoff_initial,
         "limits.restart_backoff_initial_ms");
    note(restart, running.restart_backoff_max != next.restart_backoff_max,
         "limits.restart_backoff_max_ms");
    note(restart, running.circuit_failure_threshold != next.circuit_failure_threshold,
         "limits.circuit_failure_threshold");
    note(restart, running.circuit_open_time != next.circuit_open_time, "limits.circuit_open_ms");

    std::map<std::string, const UpstreamConfig*> before;
    std::map<std::string, const UpstreamConfig*> after;
    for (const auto& upstream : running.upstreams) {
        before.emplace(upstream.id, &upstream);
    }
    for (const auto& upstream : next.upstreams) {
        after.emplace(upstream.id, &upstream);
    }
    for (const auto& [id, upstream] : before) {
        if (!after.contains(id)) {
            restart.push_back("upstreams." + id);
        }
    }
    for (const auto& [id, upstream] : after) {
        const auto found = before.find(id);
        if (found == before.end()) {
            restart.push_back("upstreams." + id);
            continue;
        }
        UpstreamConfig same_limit = *upstream;
        same_limit.max_inflight = found->second->max_inflight;
        if (same_limit != *found->second) {
            restart.push_back("upstreams." + id);
        } else {
            note(live, upstream->max_inflight != found->second->max_inflight,
                 "upstreams." + id + ".max_inflight");
        }
    }
    return changes;
}

}  // namespace junction
