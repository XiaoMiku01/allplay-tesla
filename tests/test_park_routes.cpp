#include "park_routes.h"
#include <cassert>

using namespace allplay;

struct Video final : ParkVideo {
    ParkState item;
    bool permitted = true;
    bool allowed() const override { return permitted; }
    void permitUntil(uint64_t ms) override {
        permitted = ms != 0;
        if (!permitted) stop();
    }
    bool load(const std::string& url, double seconds) override {
        if (url.empty() || !permitted) return false;
        item = {};
        item.active = true;
        item.position = seconds;
        return true;
    }
    void mute(bool flag) override { item.muted = flag; }
    void volume(unsigned v) override { item.volume = v; }
    void show() override { item.visible = true; }
    void play(bool flag) override { item.playing = flag; }
    void seek(double seconds) override { item.position = seconds; }
    void stop() override { item = {}; }
    ParkState state() const override { return item; }
};

int main() {
    auto player = std::make_shared<Video>();
    player->createProxy = [](const auto&...) { return std::shared_ptr<const ParkProxy>{}; };
    ParkRoutes routes(player);
    auto& a = *routes.airplay;
    auto& d = *routes.dlna;
    assert(a.createProxy && !d.createProxy);
    auto resources = std::make_shared<ParkResources>();
    assert(a.loadWithResources("a", 1, resources));
    assert(!d.loadWithResources("d", 4, resources));
    assert(!d.load("", 2));
    d.stop();
    assert(a.state().active && !d.state().active && a.state().position == 1);
    assert(d.load("d", 2));
    d.play(true);
    d.show();
    d.mute(true);
    d.volume(55);
    a.stop();
    a.play(false);
    a.mute(false);
    a.volume(0);
    a.seek(5);
    assert(!a.state().active && d.state().visible && d.state().playing);
    assert(d.state().muted && d.state().volume == 55 && d.state().position == 2);
    assert(a.load("a", 3));
    d.stop();
    assert(a.state().active && !d.state().active);
    player->permitUntil(0);
    assert(!d.allowed() && !a.allowed() && !a.state().active);
    assert(!d.load("d", 4));
    player->permitUntil(100);
    assert(!d.state().active && !a.state().active);
}
