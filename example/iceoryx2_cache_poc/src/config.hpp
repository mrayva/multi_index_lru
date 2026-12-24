/// Tiny CLI-flag / env-var config resolution shared by all four POC
/// binaries. Not a general-purpose argument parser: each option is resolved
/// individually via resolve_*(), with precedence CLI flag > env var >
/// hardcoded default. `resolve_*()` mutates `args` in place, removing the
/// flag (and its value) it matched so callers can still parse whatever
/// positional arguments remain afterward -- see client.cpp, which resolves
/// --service-name first and then dispatches its existing `get`/`put`/`erase`
/// manual-command syntax from what's left.
#pragma once

#include <cctype>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <optional>
#include <stdexcept>
#include <string>
#include <system_error>
#include <vector>

namespace poc::config {

inline std::optional<std::string> getenv_str(const char* name) {
    if (const char* v = std::getenv(name)) {
        return std::string(v);
    }
    return std::nullopt;
}

// Scans `args` for "--flag value" or "--flag=value", removing whichever form
// matched (both the flag and its value, for the two-token form) and
// returning the value. Leaves everything else in `args` untouched and in
// order. Throws if "--flag" appears with no following value.
inline std::optional<std::string> take_flag(std::vector<std::string>& args, const std::string& flag) {
    const std::string prefix = flag + "=";
    for (std::size_t i = 0; i < args.size(); ++i) {
        if (args[i] == flag) {
            if (i + 1 >= args.size()) {
                throw std::runtime_error("missing value for " + flag);
            }
            std::string value = args[i + 1];
            args.erase(args.begin() + static_cast<std::ptrdiff_t>(i), args.begin() + static_cast<std::ptrdiff_t>(i) + 2);
            return value;
        }
        if (args[i].rfind(prefix, 0) == 0) {
            std::string value = args[i].substr(prefix.size());
            args.erase(args.begin() + static_cast<std::ptrdiff_t>(i));
            return value;
        }
    }
    return std::nullopt;
}

inline std::string resolve_str(std::vector<std::string>& args, const std::string& flag, const char* env_name,
                                const std::string& default_value) {
    if (auto v = take_flag(args, flag)) {
        return *v;
    }
    return getenv_str(env_name).value_or(default_value);
}

// Parses the whole of `raw` as a T, throwing on anything std::stoul et al.
// would quietly accept: a value out of T's range (70000 as a port), a
// negative number for an unsigned T, or trailing garbage ("100abc").
template <typename T>
T parse_integer(const std::string& flag, const std::string& raw) {
    T value{};
    const auto [end, error] = std::from_chars(raw.data(), raw.data() + raw.size(), value);
    if (error != std::errc{} || end != raw.data() + raw.size()) {
        throw std::runtime_error("invalid or out-of-range integer value for " + flag + ": \"" + raw + "\"");
    }
    return value;
}

template <typename T>
T resolve_integer(std::vector<std::string>& args, const std::string& flag, const char* env_name, T default_value) {
    if (auto v = take_flag(args, flag)) {
        return parse_integer<T>(flag, *v);
    }
    if (auto v = getenv_str(env_name)) {
        return parse_integer<T>(env_name, *v);
    }
    return default_value;
}

inline std::uint16_t resolve_u16(std::vector<std::string>& args, const std::string& flag, const char* env_name,
                                  std::uint16_t default_value) {
    return resolve_integer<std::uint16_t>(args, flag, env_name, default_value);
}

inline std::size_t resolve_size(std::vector<std::string>& args, const std::string& flag, const char* env_name,
                                 std::size_t default_value) {
    return resolve_integer<std::size_t>(args, flag, env_name, default_value);
}

inline int resolve_int(std::vector<std::string>& args, const std::string& flag, const char* env_name,
                        int default_value) {
    return resolve_integer<int>(args, flag, env_name, default_value);
}

inline std::chrono::milliseconds resolve_millis(std::vector<std::string>& args, const std::string& flag,
                                                  const char* env_name, long default_ms) {
    return std::chrono::milliseconds(resolve_integer<long>(args, flag, env_name, default_ms));
}

// Accepts a bare flag, or "1"/"true"/"yes" (case-insensitive) as true and "0"/"false"/"no"
// as false; throws on anything else, same as the other resolve_*() throwing
// on an unparseable value (std::stoi et al.) rather than silently falling
// back to the default.
inline bool resolve_bool(std::vector<std::string>& args, const std::string& flag, const char* env_name,
                          bool default_value) {
    auto parse = [&flag](const std::string& raw) {
        std::string v;
        v.reserve(raw.size());
        for (char c : raw) {
            v.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
        }
        if (v == "1" || v == "true" || v == "yes") {
            return true;
        }
        if (v == "0" || v == "false" || v == "no") {
            return false;
        }
        throw std::runtime_error("invalid boolean value for " + flag + ": \"" + raw + "\"");
    };
    // A bare "--flag" (last argument, or followed by another "--option")
    // means true; it has no value for take_flag() to find.
    for (std::size_t i = 0; i < args.size(); ++i) {
        if (args[i] == flag && (i + 1 == args.size() || args[i + 1].rfind("--", 0) == 0)) {
            args.erase(args.begin() + static_cast<std::ptrdiff_t>(i));
            return true;
        }
    }
    if (auto v = take_flag(args, flag)) {
        return parse(*v);
    }
    if (auto v = getenv_str(env_name)) {
        return parse(*v);
    }
    return default_value;
}

}  // namespace poc::config
