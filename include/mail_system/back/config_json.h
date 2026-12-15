#ifndef MAIL_SYSTEM_CONFIG_JSON_H
#define MAIL_SYSTEM_CONFIG_JSON_H

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <limits>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>
#include <nlohmann/json.hpp>

namespace mail_system::config_json {

using Json = nlohmann::json;

// Paths are schema names and numeric array indexes only. Unrecognized keys,
// user-defined map keys, filenames and values can all contain secrets.
[[noreturn]] inline void fail(const std::string& path, const char* reason) {
    throw std::invalid_argument(path + ": " + reason);
}

inline void fields(const Json& value, const std::string& path,
                   std::initializer_list<std::string_view> allowed) {
    if (!value.is_object()) fail(path, "expected object");
    for (auto it = value.begin(); it != value.end(); ++it) {
        if (std::find(allowed.begin(), allowed.end(), std::string_view(it.key())) == allowed.end())
            fail(path, "unknown option");
    }
}

inline const Json& require(const Json& object, const char* key, const std::string& path) {
    const auto it = object.find(key);
    if (it == object.end()) fail(path + "." + key, "required option");
    return *it;
}

inline const Json& array(const Json& value, const std::string& path) {
    if (!value.is_array()) fail(path, "expected array");
    return value;
}

inline std::string index(const std::string& path, size_t position) {
    return path + "[" + std::to_string(position) + "]";
}

template<class T>
T get(const Json& value, const std::string& path) {
    if constexpr (std::is_same_v<T, std::string>) {
        if (!value.is_string()) fail(path, "expected string");
    } else if constexpr (std::is_same_v<T, bool>) {
        if (!value.is_boolean()) fail(path, "expected boolean");
    } else if constexpr (std::is_integral_v<T>) {
        if (!value.is_number_integer()) fail(path, "expected integer");
        if (!value.is_number_unsigned() && value.get<int64_t>() < 0) {
            if constexpr (std::is_signed_v<T>) {
                if (value.get<int64_t>() < std::numeric_limits<T>::lowest()) fail(path, "integer out of range");
                return value.get<T>();
            } else {
                fail(path, "integer out of range");
            }
        }
        if (value.get<uint64_t>() > static_cast<uint64_t>(std::numeric_limits<T>::max()))
            fail(path, "integer out of range");
    } else if constexpr (std::is_same_v<T, std::vector<std::string>>) {
        array(value, path);
        for (size_t i = 0; i < value.size(); ++i)
            if (!value[i].is_string()) fail(index(path, i), "expected string");
    } else {
        static_assert(!sizeof(T), "unsupported configuration type");
    }
    return value.get<T>();
}

template<class T>
void read(const Json& object, const char* key, const std::string& path, T& value) {
    const auto it = object.find(key);
    if (it != object.end()) value = get<T>(*it, path + "." + key);
}

template<class T>
T required(const Json& object, const char* key, const std::string& path) {
    return get<T>(require(object, key, path), path + "." + key);
}

inline std::string nonempty(const Json& object, const char* key, const std::string& path) {
    auto value = required<std::string>(object, key, path);
    if (value.empty()) fail(path + "." + key, "expected nonempty string");
    return value;
}

template<class T>
void bounded(const Json& object, const char* key, const std::string& path,
             T& value, uint64_t min, uint64_t max) {
    if (!object.contains(key)) return;
    read(object, key, path, value);
    const auto number = static_cast<uint64_t>(value);
    if (number < min || number > max) fail(path + "." + key, "integer out of range");
}

inline std::string resolve(const std::string& base_dir, const std::string& value, const std::string& path) {
    if (value.find('\0') != std::string::npos) fail(path, "invalid path");
    if (value.empty()) return {};
    return (std::filesystem::path(base_dir) / value).lexically_normal().string();
}

inline void require_file(const std::string& filename, const std::string& path) {
    std::error_code error;
    if (filename.empty() || filename.find('\0') != std::string::npos ||
        !std::filesystem::is_regular_file(filename, error))
        fail(path, "expected readable configuration file");
}

inline Json read_file(const std::string& filename, const std::string& path) {
    require_file(filename, path);
    std::ifstream input(filename);
    if (!input) fail(path, "could not read configuration file");
    auto json = Json::parse(input, nullptr, false);
    if (json.is_discarded()) fail(path, "invalid JSON");
    return json;
}

inline void version(const Json& object, const std::string& path) {
    if (required<unsigned>(object, "config_version", path) != 2)
        fail(path + ".config_version", "expected version 2");
}

} // namespace mail_system::config_json
#endif
