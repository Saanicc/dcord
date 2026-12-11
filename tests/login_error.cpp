// SPDX-License-Identifier: AGPL-3.0-or-later
#include "discord/login_error.hpp"
#include <cassert>
int main()
{
    using discord::login_failure;
    assert(login_failure(true, "", 0, "") == "Core not answering");
    assert(login_failure(false, "install folder not found", 0, "") == "Core not answering");
    assert(login_failure(false, "", -1, "") == "Core not answering");
    assert(login_failure(true, "install folder not found", 403, "key") ==
           "403 key: core rejected app key: install folder not found");
    assert(login_failure(true, "key unreadable", 403, "local only") == "403: local only: key unreadable");
    assert(login_failure(false, "key unreadable", 200, "") == "No core key: key unreadable");
    assert(login_failure(true, "", 403, "key") == "403 key: core rejected app key");
    assert(login_failure(true, "", 403, "local only") == "403: local only");
    assert(login_failure(true, "", 403, "native app only") == "403: native app only");
    assert(login_failure(true, "", 403, "host\n") == "403: host ");
    assert(login_failure(true, "", 403, R"({"error":"key"})").find("core rejected app key") != std::string::npos);
    assert(login_failure(true, "", 403, R"({"error":"other"})") == R"(403: {"error":"other"})");
    assert(login_failure(true, "", 409, "busy\n") == "409: busy ");
    assert(login_failure(false, "install folder unresolved", 403, "key").find("install folder unresolved") != std::string::npos);
    assert(discord::short_login_detail(std::string(200, 'x')).size() == 96);
}
