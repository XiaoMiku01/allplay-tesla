#include "park_player.h"
#include "park_audio.h"
#include "park_http.h"

#include <atomic>
#include <cassert>
#include <chrono>
#include <thread>

using namespace std::chrono_literals;

namespace {
using Clock = std::chrono::steady_clock;
uint64_t nowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        Clock::now().time_since_epoch()).count();
}

template<class Predicate>
void waitFor(Predicate done) {
    const auto deadline = Clock::now() + 2s;
    while (!done()) {
        assert(Clock::now() < deadline);
        std::this_thread::sleep_for(1ms);
    }
}

// Match the audio lead on Apple's 960x720 BipBop HLS rendition. Exercise the
// real av_seek_frame time-base conversion with a deterministic seek window.
void checkHlsStart() {
    using allplay::detail::seekParkVideo;
    constexpr double origin = 9.904222;
    constexpr int64_t videoStart = 900000;
    struct Probe { int calls = 0; int64_t pts = 0; } probe;
    AVInputFormat hls{};
    hls.name = "hls";
    hls.flags = AVFMT_NOGENSEARCH | AVFMT_NOBINSEARCH;
    hls.read_seek = [](AVFormatContext* ctx, int stream, int64_t pts, int flags) {
        assert(stream == 1 && (flags & AVSEEK_FLAG_BACKWARD));
        auto& p = *static_cast<Probe*>(ctx->opaque);
        ++p.calls;
        p.pts = pts;
        return pts < videoStart ? AVERROR(EIO) : 0;
    };
    auto* ctx = avformat_alloc_context();
    assert(ctx);
    ctx->iformat = &hls;
    ctx->opaque = &probe;
    auto* audio = avformat_new_stream(ctx, nullptr);
    auto* video = avformat_new_stream(ctx, nullptr);
    assert(audio && video);
    audio->codecpar->codec_type = AVMEDIA_TYPE_AUDIO;
    audio->time_base = {1, 48000};
    video->codecpar->codec_type = AVMEDIA_TYPE_VIDEO;
    video->time_base = {1, 90000};
    video->start_time = videoStart;

    for (double offset : {0., .001, .010, .033, .050, .075, .090, .095}) {
        assert(seekParkVideo(*ctx, *video, origin, offset, true) == 0);
        assert(probe.calls == 0);
    }
    assert(seekParkVideo(*ctx, *video, origin, .096, true) == 0);
    assert(probe.calls == 1 && probe.pts == 900020);
    assert(seekParkVideo(*ctx, *video, origin, 12., false) == 0);
    assert(probe.calls == 2 && probe.pts == 1971380);
    assert(seekParkVideo(*ctx, *video, origin, 0., false) == 0);
    assert(probe.calls == 3 && probe.pts == videoStart);
    video->start_time = AV_NOPTS_VALUE;
    assert(seekParkVideo(*ctx, *video, origin, .001, true) < 0);
    assert(probe.calls == 4); // do not suppress real demuxer errors
    avformat_free_context(ctx);
}

std::atomic<unsigned> opens{0}, closes{0}, clears{0};
} // namespace

// Keep the real player worker and cancellation paths. The test source never
// connects to the network or requires a VA display or an ALSA device.
namespace allplay {
struct ParkAudio::State {};
ParkAudio::ParkAudio() = default;
ParkAudio::~ParkAudio() = default;
void ParkAudio::permitUntil(uint64_t) {}
bool ParkAudio::write(const int16_t*, size_t) { assert(false); return false; }
void ParkAudio::clear() { ++clears; }

int ParkHttp::open(AVFormatContext**, const std::string& url) {
    auto cancelled = [&] { return cancel_.callback(cancel_.opaque) != 0; };
    if (resources_) {
        ParkResource bytes;
        assert(resources_->fetch(url, bytes, cancelled));
    }
    ++opens;
    waitFor(cancelled);
    return AVERROR_EXIT;
}
void ParkHttp::close(AVFormatContext**) { ++closes; }
} // namespace allplay

int main() {
    checkHlsStart();
    allplay::ParkPlayer player(nullptr, -1);
    auto resources = std::make_shared<allplay::ParkResources>();
    std::weak_ptr<allplay::ParkResources> old = resources;
    std::atomic<int> fetched{0};
    resources->fetch = [&](const std::string& url, auto&, const auto& cancelled) {
        ++fetched;
        return url == "app://media" && !cancelled();
    };
    assert(!player.loadWithResources("app://media", 0, resources));
    player.permitUntil(nowMs() + 5000);
    assert(player.loadWithResources("app://media", 0, std::move(resources)));
    waitFor([] { return opens == 1; });
    assert(fetched == 1 && !old.expired());
    player.play(true);
    player.seek(.010);
    const auto permission = player.permissionGeneration();
    assert(permission && player.state().volume == 100);
    player.volume(25);
    player.volume(101);
    assert(player.state().volume == 25);
    const auto before = clears.load();
    player.mute(true);
    auto state = player.state();
    assert(state.active && state.visible && state.muted && state.playWhenReady);
    assert(!state.prepared && !state.playing && clears == before + 1);
    player.mute(false);
    assert(!player.state().muted);
    player.mute(true);

    // A replacement must not inherit resources, mute state, play intent, or
    // the error produced when the retired HTTP operation was interrupted.
    assert(player.load("https://example.invalid/video.mp4", 1));
    waitFor([] { return opens == 2; });
    state = player.state();
    assert(old.expired() && fetched == 1 && closes == 1);
    assert(state.active && !state.muted && !state.playWhenReady && !state.error);
    assert(state.volume == 100);
    player.play(true);
    player.mute(true);
    player.permitUntil(0);
    waitFor([] { return closes == 2; });
    assert(!player.allowed() && !player.frame() && !player.permissionGeneration());
    player.permitUntil(nowMs() + 5000);
    assert(player.permissionGeneration() && permission != player.permissionGeneration());
    player.play(true);
    player.mute(true);
    state = player.state();
    assert(!state.active && !state.muted && !state.playWhenReady && !state.error);
}
