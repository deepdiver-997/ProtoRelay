#ifndef MAIL_SYSTEM_WEBMAIL_API_AUTH_REQUEST_VALIDATION_H
#define MAIL_SYSTEM_WEBMAIL_API_AUTH_REQUEST_VALIDATION_H

#include "framework/http/http_types.hpp"

#include <algorithm>
#include <cctype>
#include <string_view>

namespace mail_system::webmail::api {

inline bool auth_request_is_same_origin(const pr::http::HttpRequest& req, std::string_view auth_origin) {
    const auto* origin = req.find_header("origin");
    if (origin && (auth_origin.empty() || *origin != auth_origin)) return false;
    const auto* site = req.find_header("sec-fetch-site");
    return !site || *site == "same-origin";
}

inline bool auth_request_is_json(const pr::http::HttpRequest& req) {
    const auto* type = req.find_header("content-type");
    if (!type) return false;
    auto media = std::string_view(*type).substr(0, type->find(';'));
    const auto first = media.find_first_not_of(" \t");
    if (first == std::string_view::npos) return false;
    media = media.substr(first, media.find_last_not_of(" \t") - first + 1);
    constexpr std::string_view json = "application/json";
    return std::equal(media.begin(), media.end(), json.begin(), json.end(),
                      [](unsigned char c, char expected) { return std::tolower(c) == expected; });
}

} // namespace mail_system::webmail::api

#endif // MAIL_SYSTEM_WEBMAIL_API_AUTH_REQUEST_VALIDATION_H
