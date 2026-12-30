#pragma once

#include "assets.hpp"
#include "core/types.hpp"
#include "web/server.hpp"
#include <atomic>
#include <httplib.h>
#include <string>
#include <string_view>

namespace kilncode::web_detail {

constexpr int kMaxSseStreams = 16;

struct Subscription {
    Fd socket;
    std::string input;
};

struct PeerBackoff {
    Clock::time_point retry_after{};
    int delay_ms = 250;
};

void reply(httplib::Response& res, Json data, int status = 200);
bool constant_time_eq(std::string_view a, std::string_view b);
void seed_common_env_secrets(Settings& cfg);
void seed_trusted_workspace_secrets(Settings& cfg);
void write_bounded(int fd, std::string_view data, int timeout_ms = 500);

bool check_local_request(const httplib::Request& req, httplib::Response& res,
                         const std::string& host, int port, const std::string& address,
                         const std::string& token, const char* auth_error);

bool acquire_sse_slot(std::atomic<int>& active_sse, httplib::Response& res);

} // namespace kilncode::web_detail
