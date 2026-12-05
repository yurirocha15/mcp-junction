#include "metrics.hpp"

#include <cstdio>
#include <stdexcept>

namespace junction {

namespace {

constexpr std::array<std::string_view, g_REJECTION_COUNT> g_REJECTION_LABELS{"busy", "too_large",
                                                                             "shutting_down"};
constexpr std::array<std::string_view, g_DROPPED_COUNT> g_DROPPED_LABELS{"log", "resource_updated",
                                                                         "progress"};

std::string format_number(double value) {
    char text[64];
    std::snprintf(text, sizeof(text), "%.9g", value);
    return text;
}

void header(std::string& out, std::string_view name, std::string_view type, std::string_view help) {
    out.append("# HELP ").append(name).append(" ").append(help).append("\n");
    out.append("# TYPE ").append(name).append(" ").append(type).append("\n");
}

void sample(std::string& out, std::string_view name, std::string_view labels,
            const std::string& value) {
    out.append(name);
    if (!labels.empty()) {
        out.append("{").append(labels).append("}");
    }
    out.append(" ").append(value).append("\n");
}

std::string upstream_label(const std::string& id) { return "upstream=\"" + id + "\""; }

/// One metric with a sample per upstream: what @p value reads from that upstream's metrics.
template <typename Read>
void per_upstream(std::string& out,
                  const std::map<std::string, std::unique_ptr<UpstreamMetrics>, std::less<>>& upstreams,
                  std::string_view name, std::string_view type, std::string_view help, Read value) {
    header(out, name, type, help);
    for (const auto& [id, upstream] : upstreams) {
        sample(out, name, upstream_label(id), std::to_string(value(*upstream)));
    }
}

}  // namespace

std::string_view method_label(Method method) {
    switch (method) {
        case Method::eToolsCall:
            return "tools/call";
        case Method::ePromptsGet:
            return "prompts/get";
        case Method::eResourcesRead:
            return "resources/read";
        case Method::eCompletion:
            return "completion/complete";
    }
    return "tools/call";
}

std::string_view outcome_label(Outcome outcome) {
    switch (outcome) {
        case Outcome::eOk:
            return "ok";
        case Outcome::eUpstreamError:
            return "upstream_error";
        case Outcome::eUnavailable:
            return "unavailable";
        case Outcome::eTimeout:
            return "timeout";
        case Outcome::eBusy:
            return "busy";
        case Outcome::eTooLarge:
            return "too_large";
        case Outcome::eShuttingDown:
            return "shutting_down";
        case Outcome::eCancelled:
            return "cancelled";
    }
    return "ok";
}

void Histogram::observe(std::chrono::nanoseconds duration) {
    const double seconds = std::chrono::duration<double>(duration).count();
    std::size_t bucket = 0;
    while (bucket < g_BOUNDS.size() && seconds > g_BOUNDS[bucket]) {
        ++bucket;
    }
    buckets_[bucket].fetch_add(1, std::memory_order_relaxed);
    count_.fetch_add(1, std::memory_order_relaxed);
    sum_ns_.fetch_add(static_cast<std::uint64_t>(duration.count() < 0 ? 0 : duration.count()),
                      std::memory_order_relaxed);
}

void Histogram::render(std::string& out, std::string_view name, std::string_view labels) const {
    std::uint64_t cumulative = 0;
    const std::string bucket_name = std::string(name) + "_bucket";
    for (std::size_t i = 0; i <= g_BOUNDS.size(); ++i) {
        cumulative += buckets_[i].load(std::memory_order_relaxed);
        const std::string bound = i < g_BOUNDS.size() ? format_number(g_BOUNDS[i]) : "+Inf";
        sample(out, bucket_name, std::string(labels) + ",le=\"" + bound + "\"",
               std::to_string(cumulative));
    }
    const double sum = static_cast<double>(sum_ns_.load(std::memory_order_relaxed)) / 1e9;
    sample(out, std::string(name) + "_sum", labels, format_number(sum));
    sample(out, std::string(name) + "_count", labels,
           std::to_string(count_.load(std::memory_order_relaxed)));
}

Metrics::Metrics(const std::vector<std::string>& upstream_ids) {
    for (const auto& id : upstream_ids) {
        upstreams_.emplace(id, std::make_unique<UpstreamMetrics>());
    }
}

UpstreamMetrics& Metrics::upstream(std::string_view id) {
    const auto it = upstreams_.find(id);
    if (it == upstreams_.end()) {
        throw std::out_of_range("no metrics for upstream " + std::string(id));
    }
    return *it->second;
}

std::string Metrics::render() const {
    std::string out;
    header(out, "junction_calls_total", "counter", "Calls forwarded to upstreams, by how they ended.");
    for (const auto& [id, upstream] : upstreams_) {
        for (std::size_t m = 0; m < g_METHOD_COUNT; ++m) {
            for (std::size_t o = 0; o < g_OUTCOME_COUNT; ++o) {
                const auto value = upstream->calls[m][o].load(std::memory_order_relaxed);
                if (value == 0) {
                    continue;
                }
                const std::string labels = upstream_label(id) + ",method=\"" +
                                           std::string(method_label(static_cast<Method>(m))) +
                                           "\",outcome=\"" +
                                           std::string(outcome_label(static_cast<Outcome>(o))) + "\"";
                sample(out, "junction_calls_total", labels, std::to_string(value));
            }
        }
    }
    header(
        out, "junction_call_seconds", "histogram",
        "Duration of forwarded calls: the whole handler (part=\"total\") and the wait for the upstream "
        "(part=\"upstream\").");
    for (const auto& [id, upstream] : upstreams_) {
        upstream->total_seconds.render(out, "junction_call_seconds",
                                       upstream_label(id) + ",part=\"total\"");
        upstream->upstream_seconds.render(out, "junction_call_seconds",
                                          upstream_label(id) + ",part=\"upstream\"");
    }
    per_upstream(out, upstreams_, "junction_upstream_up", "gauge",
                 "Whether the upstream is available (1) or not (0).",
                 [](const UpstreamMetrics& upstream) { return upstream.up.load(); });
    per_upstream(out, upstreams_, "junction_catalog_items", "gauge",
                 "Tools, prompts and resources listed for the upstream.",
                 [](const UpstreamMetrics& upstream) { return upstream.catalog_items.load(); });
    per_upstream(out, upstreams_, "junction_catalog_excluded_total", "counter",
                 "Catalog entries of the upstream left out.",
                 [](const UpstreamMetrics& upstream) { return upstream.catalog_excluded.load(); });
    per_upstream(out, upstreams_, "junction_catalog_trimmed_total", "counter",
                 "Descriptions cut to the configured length.",
                 [](const UpstreamMetrics& upstream) { return upstream.catalog_trimmed.load(); });
    per_upstream(out, upstreams_, "junction_catalog_stale", "gauge",
                 "Whether the upstream reported a changed list since the gateway read it (1); a "
                 "restart reads it again.",
                 [](const UpstreamMetrics& upstream) { return upstream.catalog_stale.load(); });
    per_upstream(out, upstreams_, "junction_upstream_restarts_total", "counter",
                 "Times a session with the upstream was started again after it was first ready.",
                 [](const UpstreamMetrics& upstream) { return upstream.restarts.load(); });
    header(out, "junction_stdio_children", "gauge",
           "Server processes the gateway launched that are running.");
    sample(out, "junction_stdio_children", "", std::to_string(stdio_children_.load()));
    header(out, "junction_dropped_notifications_total", "counter",
           "Upstream notifications the gateway does not pass on.");
    for (std::size_t k = 0; k < g_DROPPED_COUNT; ++k) {
        sample(out, "junction_dropped_notifications_total",
               "kind=\"" + std::string(g_DROPPED_LABELS[k]) + "\"", std::to_string(dropped_[k].load()));
    }
    header(out, "junction_rejected_calls_total", "counter",
           "Calls the gateway refused or failed itself.");
    for (std::size_t r = 0; r < g_REJECTION_COUNT; ++r) {
        sample(out, "junction_rejected_calls_total",
               "reason=\"" + std::string(g_REJECTION_LABELS[r]) + "\"",
               std::to_string(rejected_[r].load()));
    }
    header(out, "junction_auth_failures_total", "counter",
           "Client requests refused because their bearer token is not accepted.");
    sample(out, "junction_auth_failures_total", "", std::to_string(auth_failures_.load()));
    header(out, "junction_config_reloads_total", "counter",
           "Configuration reloads, applied or refused.");
    sample(out, "junction_config_reloads_total", "result=\"applied\"",
           std::to_string(reloads_[0].load()));
    sample(out, "junction_config_reloads_total", "result=\"refused\"",
           std::to_string(reloads_[1].load()));
    header(out, "junction_tls_reloads_total", "counter",
           "Loads of the client endpoint's certificate files after start, applied or refused.");
    sample(out, "junction_tls_reloads_total", "result=\"applied\"",
           std::to_string(tls_reloads_[0].load()));
    sample(out, "junction_tls_reloads_total", "result=\"refused\"",
           std::to_string(tls_reloads_[1].load()));
    header(out, "junction_oauth_key_fetches_total", "counter",
           "Fetches of the OAuth issuer's keys, done or failed.");
    sample(out, "junction_oauth_key_fetches_total", "result=\"done\"",
           std::to_string(key_fetches_[0].load()));
    sample(out, "junction_oauth_key_fetches_total", "result=\"failed\"",
           std::to_string(key_fetches_[1].load()));
    return out;
}

}  // namespace junction
