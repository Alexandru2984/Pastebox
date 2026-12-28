#pragma once
#include <drogon/drogon.h>
#include <arpa/inet.h>
#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <mutex>
#include <unordered_map>

namespace security {
inline std::string env(const char *name, const std::string &fallback = "") {
    const char *value = std::getenv(name);
    return value && *value ? value : fallback;
}
inline std::string clientIp(const drogon::HttpRequestPtr &req) {
    const auto peer = req->peerAddr().toIp();
    // Opt in only when nginx overwrites X-Real-IP. Never use the first XFF value.
    if (env("PASTEBOX_TRUST_PROXY") == "1" &&
        (peer == "127.0.0.1" || peer == "::1")) {
        const auto &ip = req->getHeader("X-Real-IP");
        unsigned char address[16];
        if (inet_pton(AF_INET, ip.c_str(), address) == 1 ||
            inet_pton(AF_INET6, ip.c_str(), address) == 1) return ip;
    }
    return peer;
}
// The first `prefix` bits of an IPv6 address, or the whole IPv4 address. One IPv6
// subscriber has at least 2^64 addresses, so a full address does not identify a client.
inline std::string network(const std::string &ip, int prefix) {
    unsigned char address[16];
    if (inet_pton(AF_INET6, ip.c_str(), address) != 1) return ip;
    static const unsigned char mapped[12] = {0,0,0,0,0,0,0,0,0,0,0xff,0xff};
    char text[INET6_ADDRSTRLEN];
    if (std::equal(mapped, mapped + 12, address))
        return inet_ntop(AF_INET, address + 12, text, sizeof(text)) ? text : ip;
    std::fill(address + prefix / 8, address + 16, 0);
    return inet_ntop(AF_INET6, address, text, sizeof(text)) ? std::string(text) + "/" + std::to_string(prefix) : ip;
}
class Limiter {
    struct Bucket { double tokens; std::chrono::steady_clock::time_point last; };
    std::mutex mutex;
    std::unordered_map<std::string, Bucket> buckets;
    std::chrono::steady_clock::time_point lastCleanup{};
public:
    bool allow(const std::string &key, double rate, double burst) {
        std::lock_guard<std::mutex> lock(mutex);
        auto now = std::chrono::steady_clock::now();
        // A refilled bucket carries no information. Dropping it keeps the table small,
        // so many short-lived clients cannot lock out everybody else.
        if (now - lastCleanup > std::chrono::seconds(buckets.size() >= 10000 ? 1 : 60)) {
            for (auto it = buckets.begin(); it != buckets.end();) {
                const auto idle = std::chrono::duration<double>(now - it->second.last).count();
                if (it->second.tokens + idle * rate >= burst) it = buckets.erase(it);
                else ++it;
            }
            lastCleanup = now;
        }
        auto it = buckets.find(key);
        if (it == buckets.end()) {
            if (buckets.size() >= 10000) return false;
            it = buckets.emplace(key, Bucket{burst, now}).first;
        }
        auto &bucket = it->second;
        bucket.tokens = std::min(burst, bucket.tokens +
            std::chrono::duration<double>(now - bucket.last).count() * rate);
        bucket.last = now;
        if (bucket.tokens < 1) return false;
        bucket.tokens -= 1;
        return true;
    }
};
inline drogon::HttpResponsePtr error(drogon::HttpStatusCode code, const std::string &message) {
    Json::Value json; json["error"] = message;
    auto response = drogon::HttpResponse::newHttpJsonResponse(json);
    response->setStatusCode(code);
    return response;
}
}
