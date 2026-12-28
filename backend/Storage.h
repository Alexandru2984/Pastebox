#pragma once
// Storage shares. The database has a fixed maximum size, so no single client and
// no permanent content may take all of it. Rejections happen before any write.
#include "Security.h"
#include <drogon/orm/DbClient.h>
#include <fcntl.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/rand.h>
#include <unistd.h>
#include <stdexcept>

namespace storage {
constexpr int64_t PAGE_SIZE = 4096;
// Every paste and revision costs at least one page: row, tags and indexes.
constexpr int64_t ROW_COST = PAGE_SIZE;

inline int64_t maxPages() {
    static const int64_t pages = std::stoll(security::env("PASTEBOX_MAX_PAGES", "65536")); // 256 MiB
    return pages;
}
inline int64_t capacity() { return maxPages() * PAGE_SIZE; }
inline int64_t cost(const std::string &content) { return static_cast<int64_t>(content.size()) + ROW_COST; }

// The key keeps client addresses out of the database and of its backups.
inline const std::string &clientKey() {
    static const std::string key = [] {
        const auto path = security::env("PASTEBOX_CLIENT_KEY_FILE", "client.key");
        std::string bytes(32, '\0');
        int file = open(path.c_str(), O_RDONLY | O_CLOEXEC);
        if (file < 0 && errno == ENOENT) {
            if (RAND_bytes(reinterpret_cast<unsigned char *>(bytes.data()), 32) != 1) throw std::runtime_error("RNG failed");
            file = open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
            const bool saved = file >= 0 && write(file, bytes.data(), 32) == 32 && fsync(file) == 0;
            if (file >= 0) close(file);
            if (!saved) throw std::runtime_error("Cannot create the client key file");
            return bytes;
        }
        const bool loaded = file >= 0 && read(file, bytes.data(), 32) == 32;
        if (file >= 0) close(file);
        if (!loaded) throw std::runtime_error("Cannot read the client key file");
        return bytes;
    }();
    return key;
}
// One IPv4 address, or one IPv6 /48: a single subscriber can hold a whole /48.
inline std::string client(const drogon::HttpRequestPtr &req) {
    const auto network = security::network(security::clientIp(req), 48);
    unsigned char mac[EVP_MAX_MD_SIZE];
    unsigned int size = 0;
    if (!HMAC(EVP_sha256(), clientKey().data(), static_cast<int>(clientKey().size()),
              reinterpret_cast<const unsigned char *>(network.data()), network.size(), mac, &size))
        throw std::runtime_error("Client identity failed");
    static const char *digits = "0123456789abcdef";
    std::string out;
    for (unsigned int i = 0; i < 16; ++i) { out += digits[mac[i] >> 4]; out += digits[mac[i] & 15]; }
    return out;
}

enum class Verdict { ok, clientFull, permanentFull, full };
// Call inside the transaction that writes. The single database connection
// serializes transactions, so concurrent requests cannot share one allowance.
inline Verdict check(const drogon::orm::DbClientPtr &db, const std::string &client, int64_t added, bool permanent) {
    const auto pages = db->execSqlSync("SELECT (SELECT page_count FROM pragma_page_count) - "
                                       "(SELECT freelist_count FROM pragma_freelist_count) AS used");
    const auto used = pages[0]["used"].as<int64_t>() * PAGE_SIZE;
    // Keep a small reserve, so edits, view counters and cleanup never hit the hard limit.
    if (used + added > capacity() / 64 * 63) return Verdict::full;
    const auto held = db->execSqlSync(
        "SELECT COALESCE((SELECT SUM(bytes) FROM pastes WHERE client_hash=?),0)+"
        "COALESCE((SELECT SUM(r.bytes) FROM pastes p JOIN paste_revisions r ON r.paste_id=p.id WHERE p.client_hash=?),0) AS bytes",
        client, client)[0]["bytes"].as<int64_t>();
    // Normally 1/16 of the capacity (16 MiB). Above 75% use, 1/256 (1 MiB).
    const auto share = used + added > capacity() / 4 * 3 ? capacity() / 256 : capacity() / 16;
    if (held + added > share) return Verdict::clientFull;
    if (permanent) {
        const auto kept = db->execSqlSync(
            "SELECT COALESCE((SELECT SUM(bytes) FROM pastes WHERE expires_at IS NULL),0)+"
            "COALESCE((SELECT SUM(r.bytes) FROM pastes p JOIN paste_revisions r ON r.paste_id=p.id WHERE p.expires_at IS NULL),0) AS bytes"
            )[0]["bytes"].as<int64_t>();
        // The other half always drains by itself within the longest expiration.
        if (kept + added > capacity() / 2) return Verdict::permanentFull;
    }
    return Verdict::ok;
}
}
