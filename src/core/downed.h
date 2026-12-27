// Knocked down instead of dead: with a partner on their feet, a deadly hit leaves you on the ground for a while, and
// the partner picks you up by holding a key next to you. Each PC decides about its own player only and repeats its
// state in every PlayerState, so a lost packet changes nothing. Game-free (tests/tests.cpp).
// The idea and the times follow "downed + revive" of Twelve Weeks by Kellie and its version in No One Left.
#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <string>

namespace coop {

struct DownWire {
    bool known = false;     // the sender's version has this (an older one sends nothing)
    bool down = false;
    bool helping = false;   // picking the other player up right now
    uint8_t count = 0;      // the sender's downs so far, 0 = none
    uint8_t left = 0;       // seconds until the sender dies
    uint8_t raised = 0;     // the receiver's down (its count) that the sender has finished picking up, 0 = none
};

struct DownIn {
    uint64_t now = 0;
    bool usable = false;       // playing: no pause menu
    int health = -1;           // our own, -1 = not known
    DownWire partner;          // known = false: none, or one without this feature
    float distance = 1e9f;     // to the partner
    bool held = false;         // the pick-up key
};
struct DownOut {
    bool guard = false;        // a deadly hit must not kill
    bool down = false, helping = false, die = false;
    bool rise = false;         // just picked up: stand up
    int health = 0;            // above 0: set our health to this
    std::wstring text; float progress = -1.f;
    const char* event = nullptr;   // for the log
};

class Downed {
public:
    static constexpr float kReach = 2.2f, kReachKeep = 3.f, kPickUpS = 5.f, kBleedS = 30.f;
    static constexpr int kDownHealth = 50, kUpHealth = 40;

    DownWire Wire() const {
        DownWire w; w.known = true; w.down = state_ != State::Up; w.helping = help_ > 0.f; w.count = count_; w.raised = raised_;
        w.left = static_cast<uint8_t>(std::ceil(std::max(0.f, left_)));
        return w;
    }
    bool Active() const { return state_ != State::Up || help_ > 0.f; }
    void Reset() { state_ = State::Up; left_ = help_ = 0.f; revives_ = 0; graceUntil_ = riseUntil_ = 0; }   // a load, a restart, no partner

    DownOut Tick(const DownIn& in) {
        DownOut o;
        float dt = last_ && in.now > last_ ? std::min<float>(static_cast<float>(in.now - last_), 250.f) / 1000.f : 0.f;   // a stall finishes nothing
        last_ = in.now;
        const DownWire& p = in.partner;
        if (raised_ && (!p.down || p.count != raised_)) raised_ = 0;                // they know
        const bool lies = p.known && p.down && p.count != raised_;
        o.guard = p.known && !lies && state_ != State::Dead;
        if (state_ == State::Down) o.guard = true;
        if (!in.usable) { help_ = 0.f; o.down = state_ == State::Down; return o; }
        if (state_ == State::Up) Up(in, o, dt, lies);
        else if (state_ == State::Down) Down(in, o, dt, lies);
        if (state_ == State::Dead) { o.guard = o.down = false; o.die = true; }
        o.rise = state_ == State::Up && in.now < riseUntil_;
        return o;
    }

private:
    enum class State { Up, Down, Dead };
    void Up(const DownIn& in, DownOut& o, float dt, bool lies) {
        if (in.now < graceUntil_) { if (in.health >= 0 && in.health < kUpHealth) o.health = kUpHealth; }   // the enemies around may not undo the pick-up at once
        else if (o.guard && in.health >= 0 && in.health <= 1) {
            state_ = State::Down; if (!++count_) count_ = 1;
            left_ = kBleedS * (1.f - std::min(0.25f * static_cast<float>(revives_), 0.5f));   // less time after each pick-up
            pool_ = false; graceUntil_ = 0; help_ = 0.f; o.down = true; o.health = kDownHealth; o.event = "knocked down";
            return;
        }
        if (!in.held) blocked_ = false;
        const bool hurt = in.health >= 0 && helpHealth_ >= 0 && in.health < helpHealth_;
        if (!lies || in.distance > (help_ > 0.f ? kReachKeep : kReach) || !in.held || blocked_ || hurt) {
            if (help_ > 0.f) { o.event = hurt ? "pick-up broken off by a hit" : "pick-up broken off"; blocked_ = in.held; }
            help_ = 0.f; helpHealth_ = -1;
        } else {
            if (help_ <= 0.f) o.event = "picking the partner up";
            help_ += std::max(dt, 0.001f); helpHealth_ = in.health;
            if (help_ >= kPickUpS) { raised_ = in.partner.count; help_ = 0.f; helpHealth_ = -1; blocked_ = true; o.event = "partner picked up"; return; }
        }
        if (!lies) return;
        const std::wstring left = L" (" + std::to_wstring(in.partner.left) + L" s)";
        o.helping = help_ > 0.f;
        if (o.helping) { o.text = L"Helping your partner up"; o.progress = help_ / kPickUpS; }
        else o.text = (in.distance <= kReach ? L"Hold {key} to help your partner up" : L"Your partner is down, go to them") + left;
    }
    void Down(const DownIn& in, DownOut& o, float dt, bool lies) {
        o.down = true;
        if (in.partner.known && in.partner.raised == count_) {
            state_ = State::Up; ++revives_; left_ = 0.f; o.down = false; o.health = kUpHealth;
            graceUntil_ = in.now + 2000; riseUntil_ = in.now + 3000; o.event = "picked up by the partner";
            return;
        }
        // Lying there she has kDownHealth. Once that has arrived, every hit costs time instead, and is given back.
        if (in.health >= kDownHealth) pool_ = true;
        else if (in.health >= 0) { if (pool_) left_ -= static_cast<float>(kDownHealth - in.health) * 0.01f * kBleedS; pool_ = false; o.health = kDownHealth; }
        const bool helped = in.partner.known && in.partner.helping;
        if (!helped) left_ -= dt;
        if (left_ <= 0.f || lies) { state_ = State::Dead; left_ = 0.f; o.health = 0; o.event = lies ? "both down" : "bled out"; return; }
        o.text = helped ? L"Your partner is helping you up" : L"You are down. Your partner can help you up (" + std::to_wstring(static_cast<int>(std::ceil(left_))) + L" s)";
    }

    State state_ = State::Up;
    uint64_t last_ = 0, graceUntil_ = 0, riseUntil_ = 0;
    float left_ = 0.f, help_ = 0.f;
    int revives_ = 0, helpHealth_ = -1;
    uint8_t count_ = 0, raised_ = 0;
    bool pool_ = false, blocked_ = false;
};

} // namespace coop
