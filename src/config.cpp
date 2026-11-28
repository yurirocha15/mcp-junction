#include "config.hpp"

#include "naming.hpp"

#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <initializer_list>
#include <limits>
#include <set>
#include <sstream>
#include <string_view>

namespace junction {

ConfigError::ConfigError(const std::string& source, const std::string& key, const std::string& message)
    : std::runtime_error(source + ": " + (key.empty() ? std::string() : key + ": ") + message),
      key_(key) {}

std::optional<std::string> process_env(const std::string& name) {
    const char* value = std::getenv(name.c_str());  // NOLINT(concurrency-mt-unsafe): read at start
    if (value == nullptr) {
        return std::nullopt;
    }
    return std::string(value);
}

void check_file_is_private(const std::filesystem::path& path, const std::string& key) {
    struct stat info{};
    if (::stat(path.c_str(), &info) != 0) {
        throw ConfigError(path.string(), key,
                          std::string("cannot read the file: ") + std::strerror(errno));
    }
    if (!S_ISREG(info.st_mode)) {
        throw ConfigError(path.string(), key, "not a regular file");
    }
    if (info.st_uid != ::geteuid() && info.st_uid != 0) {
        throw ConfigError(path.string(), key,
                          "owned by another user; it must belong to this user or root");
    }
    if ((info.st_mode & (S_IWGRP | S_IWOTH)) != 0) {
        throw ConfigError(path.string(), key,
                          "its group or other users may write it; remove that permission");
    }
}

namespace {

/// Reads one JSON object of the configuration, naming keys by their dotted path.
class Section {
   public:
    Section(const std::string& source, const nlohmann::json& object, std::string path,
            std::initializer_list<std::string_view> allowed)
        : source_(source), object_(object), path_(std::move(path)) {
        if (!object_.is_object()) {
            throw ConfigError(source_, path_, "must be an object");
        }
        for (const auto& item : object_.items()) {
            if (std::find(allowed.begin(), allowed.end(), item.key()) == allowed.end()) {
                throw ConfigError(source_, key(item.key()), "unknown key");
            }
        }
    }

    [[nodiscard]] std::string key(std::string_view name) const {
        return path_.empty() ? std::string(name) : path_ + "." + std::string(name);
    }

    [[nodiscard]] const nlohmann::json* find(std::string_view name) const {
        const auto it = object_.find(std::string(name));
        return it == object_.end() ? nullptr : &*it;
    }

    void read(std::string_view name, std::string& out) const {
        if (const auto* value = find(name)) {
            if (!value->is_string()) {
                throw ConfigError(source_, key(name), "must be a string");
            }
            out = value->get<std::string>();
        }
    }

    void read(std::string_view name, bool& out) const {
        if (const auto* value = find(name)) {
            if (!value->is_boolean()) {
                throw ConfigError(source_, key(name), "must be true or false");
            }
            out = value->get<bool>();
        }
    }

    template <typename Integer>
    void read(std::string_view name, Integer& out, std::uint64_t min, std::uint64_t max) const {
        if (const auto* value = find(name)) {
            if (!value->is_number_unsigned() &&
                !(value->is_number_integer() && value->get<std::int64_t>() >= 0)) {
                throw ConfigError(source_, key(name), "must be a whole number of at least 0");
            }
            const auto number = value->get<std::uint64_t>();
            if (number < min || number > max) {
                throw ConfigError(
                    source_, key(name),
                    "must be between " + std::to_string(min) + " and " + std::to_string(max));
            }
            out = static_cast<Integer>(number);
        }
    }

    void read(std::string_view name, double& out, double min, double max) const {
        if (const auto* value = find(name)) {
            if (!value->is_number()) {
                throw ConfigError(source_, key(name), "must be a number");
            }
            const auto number = value->get<double>();
            if (!(number >= min && number <= max)) {
                std::ostringstream text;
                text << "must be between " << min << " and " << max;
                throw ConfigError(source_, key(name), text.str());
            }
            out = number;
        }
    }

    void read_ms(std::string_view name, std::chrono::milliseconds& out, std::uint64_t min,
                 std::uint64_t max) const {
        std::uint64_t value = static_cast<std::uint64_t>(out.count());
        read(name, value, min, max);
        out = std::chrono::milliseconds(static_cast<std::int64_t>(value));
    }

    void read(std::string_view name, std::vector<std::string>& out) const {
        if (const auto* value = find(name)) {
            if (!value->is_array()) {
                throw ConfigError(source_, key(name), "must be a list of strings");
            }
            out.clear();
            for (const auto& entry : *value) {
                if (!entry.is_string()) {
                    throw ConfigError(source_, key(name), "must be a list of strings");
                }
                out.push_back(entry.get<std::string>());
            }
        }
    }

   private:
    const std::string& source_;
    const nlohmann::json& object_;
    std::string path_;
};

constexpr std::uint64_t g_MAX_COUNT = 1'000'000;
constexpr std::uint64_t g_MAX_BYTES = 64ULL * 1024 * g_MIB;
constexpr std::uint64_t g_MAX_MS = 24ULL * 60 * 60 * 1000;

std::string read_secret_file(const std::filesystem::path& path, const std::string& key) {
    check_file_is_private(path, key);
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        throw ConfigError(path.string(), key, "cannot read the file");
    }
    std::ostringstream text;
    text << in.rdbuf();
    std::string value = text.str();
    if (!value.empty() && value.back() == '\n') {
        value.pop_back();
        if (!value.empty() && value.back() == '\r') {
            value.pop_back();
        }
    }
    return value;
}

/// Resolves `${NAME}` (a variable of the gateway's environment) and `file:PATH` (the file's
/// text); any other value is taken as it is.
std::string resolve_value(const std::string& source, const std::string& key, const std::string& value,
                          const EnvLookup& env, std::vector<std::string>& secrets) {
    if (value.size() > 3 && value.rfind("${", 0) == 0 && value.back() == '}') {
        const std::string name = value.substr(2, value.size() - 3);
        auto resolved = env(name);
        if (!resolved) {
            throw ConfigError(source, key, "the environment variable " + name + " is not set");
        }
        secrets.push_back(*resolved);
        return *resolved;
    }
    if (value.rfind("file:", 0) == 0) {
        std::filesystem::path path(value.substr(5));
        if (path.is_relative()) {
            path = std::filesystem::path(source).parent_path() / path;
        }
        std::string resolved = read_secret_file(path, key);
        secrets.push_back(resolved);
        return resolved;
    }
    return value;
}

UpstreamProtocol parse_protocol(const std::string& source, const std::string& key,
                                const std::string& text) {
    if (text == "auto") {
        return UpstreamProtocol::eAuto;
    }
    if (text == "modern") {
        return UpstreamProtocol::eModern;
    }
    if (text == "legacy") {
        return UpstreamProtocol::eLegacy;
    }
    throw ConfigError(source, key, "must be \"auto\", \"modern\" or \"legacy\"");
}

UpstreamConfig parse_upstream(const std::string& source, const std::string& id,
                              const nlohmann::json& value, const Config& config, const EnvLookup& env,
                              std::vector<std::string>& secrets) {
    const Section section(source, value, "upstreams." + id,
                          {"command", "env", "cwd", "stderr", "url", "protocol", "required",
                           "max_restarts", "clients", "max_inflight"});
    if (!is_valid_upstream_id(id)) {
        throw ConfigError(source, "upstreams." + id,
                          "an upstream id holds 1 to 32 characters from a-z, 0-9 and '-'");
    }
    UpstreamConfig upstream;
    upstream.id = id;
    section.read("command", upstream.command);
    section.read("url", upstream.url);
    if (upstream.command.empty() == upstream.url.empty()) {
        throw ConfigError(source, section.key(""), "needs either \"command\" or \"url\", and not both");
    }
    if (upstream.launched() && upstream.command.front().empty()) {
        throw ConfigError(source, section.key("command"), "the program name is empty");
    }
    if (!upstream.launched()) {
        if (upstream.url.rfind("http://", 0) != 0) {
            throw ConfigError(source, section.key("url"), "only http:// URLs are supported");
        }
        for (const char* key : {"env", "cwd", "stderr", "max_restarts"}) {
            if (section.find(key) != nullptr) {
                throw ConfigError(source, section.key(key),
                                  "applies only to a server the gateway launches");
            }
        }
    }
    if (const auto* env_object = section.find("env")) {
        if (!env_object->is_object()) {
            throw ConfigError(source, section.key("env"), "must be an object of strings");
        }
        for (const auto& item : env_object->items()) {
            const std::string key = section.key("env") + "." + item.key();
            if (!item.value().is_string()) {
                throw ConfigError(source, key, "must be a string");
            }
            if (item.key().empty() || item.key().find('=') != std::string::npos) {
                throw ConfigError(source, key, "is not a valid variable name");
            }
            upstream.env[item.key()] =
                resolve_value(source, key, item.value().get<std::string>(), env, secrets);
        }
    }
    std::string cwd;
    section.read("cwd", cwd);
    if (!cwd.empty()) {
        upstream.cwd = cwd;
    }
    std::string stderr_mode = "discard";
    section.read("stderr", stderr_mode);
    if (stderr_mode != "discard" && stderr_mode != "log") {
        throw ConfigError(source, section.key("stderr"), "must be \"discard\" or \"log\"");
    }
    upstream.log_stderr = stderr_mode == "log";
    std::string protocol = "auto";
    section.read("protocol", protocol);
    upstream.protocol = parse_protocol(source, section.key("protocol"), protocol);
    section.read("required", upstream.required);
    section.read("max_restarts", upstream.max_restarts, 0, 1000);
    // A launched server keeps its state in its process, so a second process would split it:
    // a launched server gets one session unless its entry asks for more.
    upstream.clients = upstream.launched() ? 1 : config.clients_per_upstream;
    section.read("clients", upstream.clients, 1, 16);
    upstream.max_inflight = std::min(config.max_inflight_per_upstream, config.max_inflight_calls);
    section.read("max_inflight", upstream.max_inflight, 1, g_MAX_COUNT);
    return upstream;
}

}  // namespace

bool is_loopback_host(const std::string& host) {
    return host == "localhost" || host == "::1" || host == "[::1]" || host.rfind("127.", 0) == 0;
}

double memory_bound_bytes(std::size_t inflight_calls, double amplification, std::size_t message_cap) {
    return static_cast<double>(inflight_calls) * amplification * static_cast<double>(message_cap);
}

void check_memory_budget(const Config& config, std::size_t message_cap) {
    const double bound =
        memory_bound_bytes(config.max_inflight_calls, config.amplification, message_cap);
    if (bound > static_cast<double>(config.memory_budget_bytes)) {
        std::ostringstream text;
        text.precision(1);
        text << std::fixed << config.max_inflight_calls << " calls x " << config.amplification << " x "
             << static_cast<double>(message_cap) / static_cast<double>(g_MIB)
             << " MiB = " << bound / static_cast<double>(g_MIB)
             << " MiB exceeds limits.memory_budget_bytes ("
             << static_cast<double>(config.memory_budget_bytes) / static_cast<double>(g_MIB)
             << " MiB); lower limits.max_inflight_calls or limits.max_result_bytes";
        throw ConfigError(config.source, "limits.max_inflight_calls", text.str());
    }
}

Config parse_config(const nlohmann::json& document, const std::string& source, const EnvLookup& env) {
    Config config;
    config.source = source;
    const Section root(source, document, "",
                       {"listen", "admin", "io_threads", "log_level", "limits", "upstreams"});

    if (const auto* listen = root.find("listen")) {
        const Section section(source, *listen, "listen",
                              {"host", "port", "insecure_bind", "allowed_origins", "allowed_hosts"});
        section.read("host", config.listen_host);
        section.read("port", config.listen_port, 0, 65535);
        section.read("insecure_bind", config.insecure_bind);
        section.read("allowed_origins", config.allowed_origins);
        section.read("allowed_hosts", config.allowed_hosts);
    }
    if (const auto* admin = root.find("admin")) {
        const Section section(source, *admin, "admin", {"enabled", "host", "port", "insecure_bind"});
        section.read("enabled", config.admin_enabled);
        section.read("host", config.admin_host);
        section.read("port", config.admin_port, 0, 65535);
        section.read("insecure_bind", config.admin_insecure_bind);
    }
    root.read("io_threads", config.io_threads, 1, 64);
    root.read("log_level", config.log_level);
    if (config.log_level != "debug" && config.log_level != "info" && config.log_level != "warn" &&
        config.log_level != "error") {
        throw ConfigError(source, "log_level", "must be \"debug\", \"info\", \"warn\" or \"error\"");
    }
    if (const auto* limits = root.find("limits")) {
        const Section section(source, *limits, "limits",
                              {"clients_per_upstream",
                               "max_inflight_calls",
                               "max_inflight_per_upstream",
                               "max_result_bytes",
                               "amplification",
                               "memory_budget_bytes",
                               "max_catalog_items",
                               "max_catalog_bytes",
                               "max_entry_bytes",
                               "max_description_chars",
                               "max_stdio_children",
                               "page_size",
                               "call_timeout_ms",
                               "drain_timeout_ms",
                               "upstream_close_timeout_ms",
                               "shutdown_timeout_ms",
                               "restart_backoff_initial_ms",
                               "restart_backoff_max_ms",
                               "circuit_failure_threshold",
                               "circuit_open_ms"});
        section.read("clients_per_upstream", config.clients_per_upstream, 1, 16);
        section.read("max_inflight_calls", config.max_inflight_calls, 1, g_MAX_COUNT);
        section.read("max_inflight_per_upstream", config.max_inflight_per_upstream, 1, g_MAX_COUNT);
        section.read("max_result_bytes", config.max_result_bytes, g_KIB, g_MAX_BYTES);
        section.read("amplification", config.amplification, 1.0, 1000.0);
        section.read("memory_budget_bytes", config.memory_budget_bytes, g_MIB, g_MAX_BYTES);
        section.read("max_catalog_items", config.max_catalog_items, 1, g_MAX_COUNT);
        section.read("max_catalog_bytes", config.max_catalog_bytes, g_KIB, g_MAX_BYTES);
        section.read("max_entry_bytes", config.max_entry_bytes, 256, g_MAX_BYTES);
        section.read("max_description_chars", config.max_description_chars, 1, g_MAX_COUNT);
        section.read("max_stdio_children", config.max_stdio_children, 1, 4096);
        section.read("page_size", config.page_size, 0, g_MAX_COUNT);
        section.read_ms("call_timeout_ms", config.call_timeout, 1, g_MAX_MS);
        section.read_ms("drain_timeout_ms", config.drain_timeout, 0, g_MAX_MS);
        section.read_ms("upstream_close_timeout_ms", config.upstream_close_timeout, 0, g_MAX_MS);
        section.read_ms("shutdown_timeout_ms", config.shutdown_timeout, 1, g_MAX_MS);
        section.read_ms("restart_backoff_initial_ms", config.restart_backoff_initial, 1, g_MAX_MS);
        section.read_ms("restart_backoff_max_ms", config.restart_backoff_max, 1, g_MAX_MS);
        section.read("circuit_failure_threshold", config.circuit_failure_threshold, 1, g_MAX_COUNT);
        section.read_ms("circuit_open_ms", config.circuit_open_time, 1, g_MAX_MS);
    }
    if (config.restart_backoff_max < config.restart_backoff_initial) {
        throw ConfigError(source, "limits.restart_backoff_max_ms",
                          "must not be below restart_backoff_initial_ms");
    }
    if (config.drain_timeout + config.upstream_close_timeout >= config.shutdown_timeout) {
        throw ConfigError(source, "limits.shutdown_timeout_ms",
                          "must be longer than drain_timeout_ms plus upstream_close_timeout_ms");
    }

    const auto* upstreams = root.find("upstreams");
    if (upstreams == nullptr || !upstreams->is_object() || upstreams->empty()) {
        throw ConfigError(source, "upstreams", "must be an object naming at least one upstream");
    }
    for (const auto& item : upstreams->items()) {
        config.upstreams.push_back(
            parse_upstream(source, item.key(), item.value(), config, env, config.secrets));
    }

    std::size_t children = 0;
    for (const auto& upstream : config.upstreams) {
        if (upstream.launched()) {
            children += upstream.clients;
        }
    }
    if (children > config.max_stdio_children) {
        throw ConfigError(source, "limits.max_stdio_children",
                          "the launched upstreams need " + std::to_string(children) +
                              " processes, more than " + std::to_string(config.max_stdio_children));
    }

    if (!is_loopback_host(config.listen_host) && !config.insecure_bind) {
        throw ConfigError(
            source, "listen.host",
            "a non-loopback address needs listen.insecure_bind: true, since the gateway does not "
            "authenticate its clients");
    }
    if (config.admin_enabled && !is_loopback_host(config.admin_host) && !config.admin_insecure_bind) {
        throw ConfigError(source, "admin.host",
                          "a non-loopback address needs admin.insecure_bind: true");
    }
    check_memory_budget(config, config.response_cap_bytes());
    return config;
}

Config load_config_file(const std::filesystem::path& path, const EnvLookup& env) {
    check_file_is_private(path, "");
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        throw ConfigError(path.string(), "", "cannot read the file");
    }
    nlohmann::json document;
    try {
        document = nlohmann::json::parse(in);
    } catch (const nlohmann::json::parse_error& error) {
        throw ConfigError(path.string(), "", std::string("not valid JSON: ") + error.what());
    }
    return parse_config(document, path.string(), env);
}

}  // namespace junction
