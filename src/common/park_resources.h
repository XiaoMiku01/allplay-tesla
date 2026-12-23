#pragma once

#include "park_video.h"
#include "bplist/bplist.h"

#include <condition_variable>
#include <mutex>

namespace allplay {

// A single demuxer reads one resource at a time. Control replies never block
// on media I/O. A late reply cannot satisfy a new item or another connection.
class ParkResourceChannel : public std::enable_shared_from_this<ParkResourceChannel> {
public:
    using Send = std::function<bool(uint64_t, const std::string&)>;
    explicit ParkResourceChannel(Send send) : send_(std::move(send)) {}
    std::shared_ptr<ParkResources> resources(std::shared_ptr<const ParkProxy> proxy);
    bool answer(const core::bplist::NodePtr& response);
    void close();

private:
    bool request(const std::string& url, ParkResource& out, const ParkResources::Cancel& cancel);
    std::mutex mutex_;
    std::condition_variable wake_;
    Send send_;
    uint64_t pending_ = 0;
    std::string url_;
    core::bplist::NodePtr result_;
};

} // namespace allplay
