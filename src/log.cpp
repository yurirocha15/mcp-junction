#include "log.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <iostream>

namespace junction {

namespace {

constexpr std::size_t g_MIN_SECRET_LENGTH = 4;
constexpr std::string_view g_REDACTED = "[redacted]";

void replace_all(std::string& text, const std::string& needle) {
    std::size_t at = 0;
    while ((at = text.find(needle, at)) != std::string::npos) {
        text.replace(at, needle.size(), g_REDACTED);
        at += g_REDACTED.size();
    }
}

std::string_view level_name(LogLevel level) {
    switch (level) {
        case LogLevel::eDebug:
            return "debug";
        case LogLevel::eInfo:
            return "info";
        case LogLevel::eWarn:
            return "warn";
        case LogLevel::eError:
            return "error";
    }
    return "info";
}

std::string utc_now() {
    const auto now = std::chrono::system_clock::now();
    const auto seconds = std::chrono::system_clock::to_time_t(now);
    const auto millis =
        std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count() % 1000;
    std::tm parts{};
    gmtime_r(&seconds, &parts);
    char text[32];
    const auto length = std::strftime(text, sizeof(text), "%Y-%m-%dT%H:%M:%S", &parts);
    char full[40];
    std::snprintf(full, sizeof(full), "%.*s.%03dZ", static_cast<int>(length), text,
                  static_cast<int>(millis));
    return full;
}

}  // namespace

void Redactor::add(const std::string& secret) {
    if (secret.size() < g_MIN_SECRET_LENGTH) {
        return;
    }
    const auto remember = [this](const std::string& text) {
        if (std::find(secrets_.begin(), secrets_.end(), text) == secrets_.end()) {
            secrets_.push_back(text);
        }
    };
    remember(secret);
    // The form the value takes inside a JSON string, without the quotes.
    const std::string escaped = nlohmann::json(secret).dump();
    remember(escaped.substr(1, escaped.size() - 2));
}

std::string Redactor::apply(std::string text) const {
    for (const auto& secret : secrets_) {
        replace_all(text, secret);
    }
    return text;
}

void Redactor::apply_to(nlohmann::json& value) const {
    if (secrets_.empty()) {
        return;
    }
    if (value.is_string()) {
        auto& text = value.get_ref<std::string&>();
        for (const auto& secret : secrets_) {
            if (text.find(secret) != std::string::npos) {
                text = apply(std::move(text));
                break;
            }
        }
    } else if (value.is_array()) {
        for (auto& item : value) {
            apply_to(item);
        }
    } else if (value.is_object()) {
        bool rename = false;
        for (auto& item : value.items()) {
            apply_to(item.value());
            rename = rename || apply(item.key()) != item.key();
        }
        if (rename) {
            nlohmann::json cleaned = nlohmann::json::object();
            for (auto& item : value.items()) {
                cleaned[apply(item.key())] = std::move(item.value());
            }
            value = std::move(cleaned);
        }
    }
}

LogLevel parse_log_level(std::string_view text) {
    if (text == "debug") {
        return LogLevel::eDebug;
    }
    if (text == "warn") {
        return LogLevel::eWarn;
    }
    if (text == "error") {
        return LogLevel::eError;
    }
    return LogLevel::eInfo;
}

Logger::Logger(LogLevel level, Sink sink, std::shared_ptr<const Redactor> redactor)
    : level_(level), sink_(std::move(sink)) {
    if (!redactor) {
        redactor = std::make_shared<const Redactor>();
    }
    redactor_.store(redactor.get(), std::memory_order_release);
    redactors_.push_back(std::move(redactor));
}

void Logger::add_secrets(const std::vector<std::string>& secrets) {
    std::scoped_lock lock(redactors_mutex_);
    const Redactor& current = redactor();
    auto next = std::make_shared<Redactor>(current);
    for (const auto& secret : secrets) {
        next->add(secret);
    }
    if (next->size() == current.size()) {
        return;
    }
    redactor_.store(next.get(), std::memory_order_release);
    redactors_.push_back(std::move(next));
}

std::shared_ptr<Logger> Logger::to_stderr(LogLevel level, std::shared_ptr<const Redactor> redactor) {
    return std::make_shared<Logger>(
        level, [](std::string_view line) { std::cerr << line << '\n'
                                                     << std::flush; },
        std::move(redactor));
}

void Logger::log(LogLevel level, std::string_view event, nlohmann::json fields) {
    if (!enabled(level)) {
        return;
    }
    nlohmann::json line = nlohmann::json::object();
    line["ts"] = utc_now();
    line["level"] = level_name(level);
    line["event"] = event;
    if (fields.is_object()) {
        for (auto& item : fields.items()) {
            line[item.key()] = std::move(item.value());
        }
    }
    std::string text =
        redactor().apply(line.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace));
    std::scoped_lock lock(mutex_);
    sink_(text);
}

}  // namespace junction
