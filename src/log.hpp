#pragma once

#include <nlohmann/json.hpp>

#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace junction {

/// Replaces known secret values in text with `[redacted]`.
class Redactor {
   public:
    /// Remembers @p secret, and its JSON-escaped form. Values shorter than four characters are
    /// ignored: replacing them would garble ordinary text without hiding anything.
    void add(const std::string& secret);

    /// @p text with every remembered secret replaced.
    [[nodiscard]] std::string apply(std::string text) const;

    /// Replaces the remembered secrets in every string of @p value, keys included.
    void apply_to(nlohmann::json& value) const;

    [[nodiscard]] bool empty() const { return secrets_.empty(); }

   private:
    std::vector<std::string> secrets_;
};

enum class LogLevel {
    eDebug,
    eInfo,
    eWarn,
    eError
};

/// Parses `debug`, `info`, `warn` or `error`; anything else is eInfo.
LogLevel parse_log_level(std::string_view text);

/// Writes one JSON object per line: time, level, event and the event's fields, cleaned of
/// secrets. Safe to use from any thread.
class Logger {
   public:
    using Sink = std::function<void(std::string_view line)>;

    Logger(LogLevel level, Sink sink, std::shared_ptr<const Redactor> redactor);

    /// A logger that writes to standard error.
    static std::shared_ptr<Logger> to_stderr(LogLevel level, std::shared_ptr<const Redactor> redactor);

    void log(LogLevel level, std::string_view event, nlohmann::json fields = nlohmann::json::object());
    void debug(std::string_view event, nlohmann::json fields = nlohmann::json::object()) {
        log(LogLevel::eDebug, event, std::move(fields));
    }
    void info(std::string_view event, nlohmann::json fields = nlohmann::json::object()) {
        log(LogLevel::eInfo, event, std::move(fields));
    }
    void warn(std::string_view event, nlohmann::json fields = nlohmann::json::object()) {
        log(LogLevel::eWarn, event, std::move(fields));
    }
    void error(std::string_view event, nlohmann::json fields = nlohmann::json::object()) {
        log(LogLevel::eError, event, std::move(fields));
    }

    [[nodiscard]] bool enabled(LogLevel level) const { return level >= level_; }
    [[nodiscard]] const Redactor& redactor() const { return *redactor_; }

   private:
    LogLevel level_;
    Sink sink_;
    std::shared_ptr<const Redactor> redactor_;
    std::mutex mutex_;
};

}  // namespace junction
