#include "park_resources.h"
#include <atomic>
#include <chrono>
#include <string_view>

namespace allplay {
using namespace core::bplist;

bool parkAppUrl(const std::string& url) {
    const auto end = url.find(':');
    if (!end || end > 64 || end + 1 == url.size() || url.size() > 8192) return false;
    for (unsigned char c : url) if (c <= 32 || c == 127 || c == '\\') return false;
    std::string scheme = url.substr(0, end);
    for (auto& c : scheme) if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
    if (scheme.front() < 'a' || scheme.front() > 'z' ||
        scheme.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789+.-") != scheme.npos)
        return false;
    for (auto reserved : {"http", "https", "file", "data", "content", "asset", "android.resource",
                          "rawresource", "skd", "blob", "javascript", "ftp", "sftp", "gopher",
                          "tcp", "udp", "tls", "rtp", "rtsp", "rtmp", "crypto", "concat", "pipe",
                          "unix", "subfile", "cache", "async", "fd", "smb", "ssh", "ws", "wss"})
        if (scheme == reserved) return false;
    return true;
}

std::shared_ptr<ParkResources> ParkResourceChannel::resources(std::shared_ptr<const ParkProxy> proxy) {
    auto resources = std::make_shared<ParkResources>();
    resources->proxy = std::move(proxy);
    resources->fetch = [channel = shared_from_this()](const std::string& url, ParkResource& out,
                                                      const ParkResources::Cancel& cancel) {
        return channel->request(url, out, cancel);
    };
    return resources;
}

bool ParkResourceChannel::request(const std::string& url, ParkResource& out,
                                  const ParkResources::Cancel& cancel) {
    using namespace std::chrono_literals;
    static std::atomic<uint64_t> next{1};
    out = {};
    if (!parkAppUrl(url) || !cancel || cancel()) return false;
    std::unique_lock<std::mutex> lock(mutex_);
    if (!send_ || pending_) return false;
    const auto id = next.fetch_add(1);
    if (!send_(id, url)) return false;
    pending_ = id;
    url_ = url;
    const auto until = std::chrono::steady_clock::now() + 8s;
    while (pending_ && !result_ && std::chrono::steady_clock::now() < until && !cancel())
        wake_.wait_for(lock, 40ms);
    pending_ = 0;
    url_.clear();
    auto result = std::move(result_);
    if (!send_ || cancel() || !result) return false;
    if (result->type == NodeType::Str) out.redirect = std::move(result->str);
    else out.bytes = std::move(result->data);
    return true;
}

bool ParkResourceChannel::answer(const NodePtr& response) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!pending_ || result_ || uintOf(dictGet(response, "FCUP_Response_RequestID")) != pending_)
        return false;
    const auto url = dictGet(response, "FCUP_Response_URL");
    if (url && strOf(url) != url_) return false;
    const auto status = dictGet(response, "FCUP_Response_StatusCode");
    const auto code = uintOf(status);
    const auto bytes = dictGet(response, "FCUP_Response_Data");
    const bool valid = status && (status->type == NodeType::Uint || status->type == NodeType::Int) &&
                       !boolOf(dictGet(response, "FCUP_Response_IsContentKeyRequest"));
    // Return the location for validation by the normal AVIO policy. Do not
    // accept any other headers from an app or forward them to the origin.
    if (valid && (code == 301 || code == 302 || code == 303 || code == 307 || code == 308)) {
        auto headers = dictGet(response, "FCUP_Response_Headers");
        auto location = dictGet(headers, "Location");
        if (!location) location = dictGet(headers, "location");
        if (location && location->type == NodeType::Str && !location->str.empty() &&
            location->str.size() <= 8192 && location->str.find('\0') == std::string::npos)
            result_ = location;
    } else if (valid && (code == 0 || (code >= 200 && code < 300)) &&
               bytes && bytes->type == NodeType::Data && !bytes->data.empty() &&
               bytes->data.size() <= 7 * 1024 * 1024) {
        result_ = bytes;
    }
    if (!result_) pending_ = 0;
    wake_.notify_one();
    return true;
}

void ParkResourceChannel::close() {
    std::lock_guard<std::mutex> lock(mutex_);
    send_ = {};
    pending_ = 0;
    result_.reset();
    wake_.notify_all();
}

} // namespace allplay
