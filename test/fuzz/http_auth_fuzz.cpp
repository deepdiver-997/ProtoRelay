#include "framework/http/http_parser.h"
#include "mail_system/back/webmail/api/auth_request_validation.h"

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <string>
#include <string_view>

namespace {

std::string take_line(std::string_view& input) {
    const auto newline = input.find('\n');
    auto line = input.substr(0, newline);
    input.remove_prefix(newline == std::string_view::npos ? input.size() : newline + 1);
    if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
    return std::string(line);
}

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    if (!size || size > 16 * 1024) return 0;
    std::string_view input(reinterpret_cast<const char*>(data), size);
    pr::http::HttpRequest req;
    if (!pr::http::parse_request_line(take_line(input), req)) return 0;
    while (!input.empty()) {
        const auto line = take_line(input);
        if (line.empty()) break;
        if (!pr::http::parse_header_line(line, req)) return 0;
    }

    bool chunked = false, has_body = false;
    size_t length = 0;
    if (!pr::http::determine_body_framing(req, chunked, length, has_body)) return 0;
    if (has_body != (chunked || length != 0) || (chunked && length != 0)) std::abort();

    if (req.method == "POST" && (req.path == "/api/login" || req.path == "/api/logout")) {
        namespace api = mail_system::webmail::api;
        constexpr std::string_view auth_origin = "https://mail.fixture.test";
        const auto* origin = req.find_header("origin");
        const auto* site = req.find_header("sec-fetch-site");
        const bool same_origin = api::auth_request_is_same_origin(req, auth_origin);
        if (same_origin && ((origin && *origin != auth_origin) || (site && *site != "same-origin"))) std::abort();
        if (origin && api::auth_request_is_same_origin(req, {})) std::abort();
        if (api::auth_request_is_json(req) && !req.find_header("content-type")) std::abort();
    }
    return 0;
}
