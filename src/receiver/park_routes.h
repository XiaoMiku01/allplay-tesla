#pragma once

#include "park_video.h"
#include <mutex>
#include <utility>

namespace allplay {

// Sharing the decoder does not give a previous controller permission to stop,
// seek or inspect an item loaded by the new controller.
class ParkRoutes {
    enum class Source { None, AirPlay, Dlna };
    struct Shared {
        explicit Shared(std::shared_ptr<ParkVideo> p) : player(std::move(p)) {}
        std::shared_ptr<ParkVideo> player;
        std::mutex mutex;
        Source owner = Source::None;
    };
    class Route final : public ParkVideo {
        std::shared_ptr<Shared> shared;
        Source source;

        template<class F> void control(F fn) {
            std::lock_guard<std::mutex> guard(shared->mutex);
            if (source == shared->owner) fn(*shared->player);
        }
    public:
        Route(std::shared_ptr<Shared> s, Source id) : shared(std::move(s)), source(id) {
            if (source == Source::AirPlay) createProxy = shared->player->createProxy;
        }
        bool allowed() const override { return shared->player->allowed(); }
        void permitUntil(uint64_t ms) override { shared->player->permitUntil(ms); }
        bool load(const std::string& url, double seconds) override {
            return loadWithResources(url, seconds, {});
        }
        bool loadWithResources(const std::string& url, double seconds,
                               std::shared_ptr<ParkResources> resources) override {
            std::lock_guard<std::mutex> guard(shared->mutex);
            if (source == Source::Dlna && resources &&
                (!resources->phoneMedia || resources->proxy || resources->fetch)) return false;
            if (source == Source::AirPlay && resources && resources->phoneMedia) return false;
            if (!shared->player->loadWithResources(url, seconds, std::move(resources))) return false;
            shared->owner = source;
            return true;
        }
        void show() override { control([](auto& p) { p.show(); }); }
        void mute(bool on) override { control([on](auto& p) { p.mute(on); }); }
        void volume(unsigned v) override { control([v](auto& p) { p.volume(v); }); }
        void play(bool on) override { control([on](auto& p) { p.play(on); }); }
        void seek(double t) override { control([t](auto& p) { p.seek(t); }); }
        void stop() override {
            control([this](auto& p) {
                p.stop();
                shared->owner = Source::None;
            });
        }
        ParkState state() const override {
            std::lock_guard<std::mutex> guard(shared->mutex);
            return shared->owner == source ? shared->player->state() : ParkState{};
        }
    };

public:
    std::shared_ptr<ParkVideo> airplay, dlna;
    explicit ParkRoutes(std::shared_ptr<ParkVideo> player) {
        auto shared = std::make_shared<Shared>(std::move(player));
        airplay = std::make_shared<Route>(shared, Source::AirPlay);
        dlna = std::make_shared<Route>(shared, Source::Dlna);
    }
};
} // namespace allplay
