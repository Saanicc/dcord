// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once
#include <string>
namespace discord {
inline std::string short_login_detail(const std::string &body)
{
    std::string out;
    for (unsigned char c : body) {
        if (out.size() == 96) break;
        out += c >= 32 && c <= 126 ? static_cast<char>(c) : ' ';
    }
    return out;
}
// Keep the error's tail so a shortened install path cannot hide the I/O reason.
inline std::string short_key_error(const std::string &error)
{
    return error.size() <= 96 ? short_login_detail(error)
                              : "..." + short_login_detail(error.substr(error.size() - 93));
}
inline std::string login_failure(bool has_key, const std::string &key_error, int status,
                                 const std::string &body)
{
    if (status <= 0) return "Core not answering";
    if (!has_key) return key_error.empty() ? "No core key: /app0/control.key missing or short"
                                          : "No core key: " + short_key_error(key_error);
    const std::string detail = short_login_detail(body);
    std::string compact;
    for (char c : detail) if (c != ' ') compact += c;
    std::string failure = status == 403 && (compact == "key" || compact.find("\"error\":\"key\"") != std::string::npos)
        ? "403 " + detail + ": core rejected app key"
        : std::to_string(status) + (detail.empty() ? std::string() : ": " + detail);
    if (status == 403 && !key_error.empty()) failure += ": " + short_key_error(key_error);
    return failure;
}
}
