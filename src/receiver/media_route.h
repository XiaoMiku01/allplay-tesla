#pragma once

#include <mutex>
#include <string>

// A single receiver may play music and Siri at the same time. Keep one cabin
// route until the last PCM closes. A route provided by another app is borrowed.
class MediaRoute {
public:
    explicit MediaRoute(const char* socketPath) : path(socketPath) {}
    bool acquire();
    void release();
    void recover();
private:
    enum class State { error, absent, owned, shared, busy };
    const std::string path;
    std::mutex mutex;
    unsigned users = 0;
    bool owned = false;

    bool request(const char* command, std::string& reply) const;
    State status() const;
    void disableIfOwned();
};
