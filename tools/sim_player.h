// A scripted stand-in for a real player: fills every PlayerState field the mod reads from its own game, so a test
// can make "the other PC" crouch, aim, shoot, reload, throw, swing, jump or die at a set time. Movement comes from
// the caller (pos and yaw); velocity, stick and the moving flag are derived from it. Counters and flags go through
// the same senders the mod uses (CombatSender, ShotCounter, JumpFromState). Game-free so it can be unit-tested.
#pragma once
#include "core/combatsync.h"
#include "core/protocol.h"
#include "core/weaponsync.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

namespace coop {

struct SimAction {
    enum class Kind { Stance, Aim, Fire, Reload, Melee, Throw, Weapon, Clip, Jump, Health, Combat, Look, Gesture, Pad, Help };
    unsigned long long at = 0;   // ms since the start
    Kind kind = Kind::Stance;
    uint64_t id = 0;             // weapon, throwable, gesture, pad mask
    float a = 0, b = 0;          // stance, on/off, rounds, health, yaw and pitch
    std::string text;
};

// Names are hashed as the engine does; "0x..." is taken as the id itself and "none" as 0.
inline bool ParseSimId(const std::string& v, uint64_t& id) {
    if (v.empty()) return false;
    if (v == "none") { id = 0; return true; }
    if (v.rfind("0x", 0) != 0) { id = CombatFnv(v.c_str()); return true; }
    if (v.size() < 3 || v.size() > 18 || v.find_first_not_of("0123456789abcdefABCDEF", 2) != std::string::npos) return false;
    id = std::strtoull(v.c_str(), nullptr, 16);
    return true;
}
inline bool ParseSimNumber(const std::string& v, float& out) {
    char* end = nullptr;
    out = std::strtof(v.c_str(), &end);
    return !v.empty() && end && *end == 0 && std::isfinite(out);
}

// "crouch", "weapon=<name or 0xid>", "look=<yaw>:<pitch>" ... False when the action or its value is not known.
inline bool ParseSimAction(const std::string& seconds, const std::string& text, SimAction& out) {
    using K = SimAction::Kind;
    float at = 0;
    if (!ParseSimNumber(seconds, at) || at < 0 || at > 86400) return false;
    out = SimAction{};
    out.at = static_cast<unsigned long long>(at * 1000.f); out.text = text;
    size_t eq = text.find('=');
    const std::string name = text.substr(0, eq), value = eq == std::string::npos ? "" : text.substr(eq + 1);
    struct Plain { const char* name; K kind; float a; };
    static const Plain plain[] = {{"stand", K::Stance, 0}, {"crouch", K::Stance, 1}, {"prone", K::Stance, 2}, {"aim", K::Aim, 1},
        {"aim-off", K::Aim, 0}, {"fire", K::Fire, 0}, {"reload", K::Reload, 0}, {"melee", K::Melee, 0}, {"jump", K::Jump, 0},
        {"combat", K::Combat, 1}, {"combat-off", K::Combat, 0}, {"help", K::Help, 1}, {"help-off", K::Help, 0}};
    for (const auto& p : plain) if (name == p.name) { out.kind = p.kind; out.a = p.a; return eq == std::string::npos; }
    if (name == "weapon") { out.kind = K::Weapon; return ParseSimId(value, out.id); }
    if (name == "throw") { out.kind = K::Throw; return ParseSimId(value, out.id) && out.id; }
    if (name == "gesture") { out.kind = K::Gesture; return ParseSimId(value, out.id); }
    if (name == "pad") { out.kind = K::Pad; return value.rfind("0x", 0) == 0 && ParseSimId(value, out.id); }
    if (name == "clip") { out.kind = K::Clip; return ParseSimNumber(value, out.a) && out.a >= 0 && out.a <= 1000; }
    if (name == "health") { out.kind = K::Health; return ParseSimNumber(value, out.a) && out.a >= 0 && out.a <= 100; }
    if (name == "look") {
        out.kind = K::Look;
        size_t sep = value.find(':');
        return sep != std::string::npos && ParseSimNumber(value.substr(0, sep), out.a) && ParseSimNumber(value.substr(sep + 1), out.b);
    }
    return false;
}

class SimPlayer {
public:
    // Stick length 1 at this speed (m/s). Not measured in the game: slower motion gives a proportionally shorter stick.
    float fullStickSpeed = 3.f;

    void Add(const SimAction& a) {
        actions_.insert(std::upper_bound(actions_.begin() + static_cast<std::ptrdiff_t>(next_), actions_.end(), a,
                                         [](const SimAction& x, const SimAction& y) { return x.at < y.at; }), a);
    }
    bool Done() const { return next_ == actions_.size(); }
    bool Helping() const { return helping_; }   // holds the pick-up key
    void SetHealth(int h) { health_ = static_cast<uint8_t>(h); }

    // s.pos, s.yaw and s.character are the caller's; everything else is written here. Returns the actions done now,
    // one line each ("fire: refused, clip empty" when a real player could not have done it).
    std::vector<std::string> Update(unsigned long long now, PlayerState& s) {
        std::vector<std::string> log;
        if (reloading_ && now >= reloadUntil_) reloading_ = false;
        else if (reloading_ && now + 200 >= reloadUntil_) clip_ = clipSize_;   // the clip fills before the animation ends
        for (; next_ < actions_.size() && actions_[next_].at <= now; ++next_) {
            const char* refused = Do(now, actions_[next_]);
            log.push_back(actions_[next_].text + (refused ? std::string(": refused, ") + refused : std::string()));
        }
        if (throwAt_ && now >= throwAt_) { throwAt_ = 0; ++throws_; aimAfterThrowUntil_ = now + 400; }   // nobody lets go of aim in the same instant

        Motion(now, s);
        const bool aimThrow = throwAt_ != 0, firing = now < firingUntil_, aim = aiming_ || aimThrow || now < aimAfterThrowUntil_;
        s.tick = ++tick_;
        s.stance = stance_; s.health = health_; s.gesture = gesture_;
        s.state = now < jumpUntil_ ? kStateJump : now < meleeUntil_ ? kStateMelee : aim ? kStateGunMove : kStateMove;
        s.aimYaw = looked_ ? lookYaw_ : s.yaw; s.pitch = s.aimPitch = lookPitch_;
        s.flags = static_cast<uint8_t>((aim ? 1 : 0) | (firing ? 2 : 0) | (combat_ ? 4 : 0) | (health_ == 0 ? 8 : 0) |
                                       (moving_ ? kMoving : 0) | (jump_.Update(now, s.state) ? kJumped : 0));
        s.weapon = aimThrow ? throwable_ : weapon_; s.throws = throws_;
        shots_.Update(firing, now); s.shots = shots_.shots;
        s.padHeld = kPadAlways | pad_ | (aim ? kPadLT : 0) | (now < triggerUntil_ ? kPadRT : 0) |
                    (now < buttonXUntil_ ? kPadX : 0) | (now < buttonAUntil_ ? 0x20ull : 0) | (now < buttonBUntil_ ? 0x80ull : 0);

        CombatReading r;
        r.weapon = s.weapon; r.grenade = aimThrow ? throwable_ : 0;
        r.clip = weapon_ && !aimThrow ? clip_ : -1; r.total = r.clip;
        r.aiming = aim; r.aimingThrowable = aimThrow; r.reloading = reloading_; r.firing = firing;
        r.switching = now < switchUntil_; r.state = s.state;
        combatSender_.useThrowCount = true; combatSender_.throwCount = throws_;
        s.combat = combatSender_.Update(now, r);
        return log;
    }

private:
    static constexpr uint64_t kPadAlways = 1ull << 63;   // set in every raw pad reading
    // Null when done, else why a real player could not do it now.
    const char* Do(unsigned long long now, const SimAction& a) {
        using K = SimAction::Kind;
        if (health_ == 0 && a.kind != K::Health) return "dead";
        switch (a.kind) {
        case K::Stance:
            if (stance_ != static_cast<uint8_t>(a.a)) buttonBUntil_ = now + (a.a == 2 ? 1000 : 150);   // a tap; prone is a hold
            stance_ = static_cast<uint8_t>(a.a); break;
        case K::Aim: aiming_ = a.a != 0; break;
        case K::Fire:
            if (!weapon_) return "no weapon";
            if (reloading_) return "reloading";
            if (throwAt_) return "throwing";
            if (clip_ <= 0) return "clip empty";
            --clip_; triggerUntil_ = now + 100; firingUntil_ = now + 1000; break;   // player-is-firing? stays on ~1 s per shot
        case K::Reload:
            if (!weapon_) return "no weapon";
            if (reloading_) return "reloading";
            if (clip_ >= clipSize_) return "clip full";
            reloading_ = true; reloadUntil_ = now + 2000; buttonXUntil_ = now + 100; break;
        case K::Melee: meleeUntil_ = now + 600; buttonXUntil_ = now + 100; break;
        case K::Throw:
            if (reloading_) return "reloading";
            if (throwAt_) return "throwing";
            throwable_ = a.id; throwAt_ = now + 700; break;   // aimed first, thrown at the end
        case K::Weapon:
            if (a.id != weapon_) switchUntil_ = now + 700;
            weapon_ = a.id; clip_ = clipSize_; reloading_ = false; break;
        case K::Clip: clip_ = static_cast<int>(a.a); clipSize_ = (std::max)(clip_, clipSize_); break;
        case K::Jump: jumpUntil_ = now + 500; buttonAUntil_ = now + 150; break;
        case K::Health: health_ = static_cast<uint8_t>(a.a); if (!health_) { aiming_ = reloading_ = false; throwAt_ = aimAfterThrowUntil_ = 0; } break;
        case K::Combat: combat_ = a.a != 0; break;
        case K::Look: looked_ = true; lookYaw_ = a.a; lookPitch_ = a.b; break;
        case K::Gesture: gesture_ = a.id; break;
        case K::Pad: pad_ = a.id; break;
        case K::Help: helping_ = a.a != 0; break;
        }
        return nullptr;
    }
    // Same 100 ms window as the mod's own moving test. A jump of the caller's spot (teleport) is not motion.
    void Motion(unsigned long long now, PlayerState& s) {
        if (!haveRef_) { haveRef_ = true; refAt_ = now; ref_ = s.pos; }
        if (now - refAt_ >= 100) {
            const unsigned dt = static_cast<unsigned>(now - refAt_);
            const float k = 1000.f / static_cast<float>(dt);
            vel_ = {(s.pos.x - ref_.x) * k, (s.pos.y - ref_.y) * k, (s.pos.z - ref_.z) * k};
            const float speed = std::sqrt(vel_.x * vel_.x + vel_.z * vel_.z);
            moving_ = IsMoving(ref_, s.pos, dt) && speed < 15.f;
            if (!moving_) vel_ = {};
            const float len = moving_ ? (std::min)(1.f, speed / fullStickSpeed) / speed : 0.f;
            stickX_ = vel_.x * len; stickZ_ = vel_.z * len;
            refAt_ = now; ref_ = s.pos;
        }
        s.vel = vel_; s.moveX = stickX_; s.moveZ = stickZ_;
    }

    std::vector<SimAction> actions_; size_t next_ = 0;
    CombatSender combatSender_; ShotCounter shots_; JumpFromState jump_;
    Vec3 ref_, vel_; bool haveRef_ = false, moving_ = false; float stickX_ = 0, stickZ_ = 0;
    uint32_t tick_ = 0, throws_ = 0;
    uint8_t stance_ = 0, health_ = 100;
    bool aiming_ = false, reloading_ = false, combat_ = false, looked_ = false, helping_ = false;
    float lookYaw_ = 0, lookPitch_ = 0;
    uint64_t weapon_ = 0, throwable_ = 0, gesture_ = 0, pad_ = 0;
    int clip_ = 0, clipSize_ = 6;
    unsigned long long refAt_ = 0, reloadUntil_ = 0, throwAt_ = 0, aimAfterThrowUntil_ = 0, firingUntil_ = 0, triggerUntil_ = 0, meleeUntil_ = 0, jumpUntil_ = 0,
                       switchUntil_ = 0, buttonXUntil_ = 0, buttonAUntil_ = 0, buttonBUntil_ = 0;
};

// What changed between two received states, "" when nothing a test would look at did (position and stick are left out).
inline std::string DescribeStateChange(const PlayerState& a, const PlayerState& b) {
    std::string out; char buf[96];
    auto add = [&](const char* name, unsigned long long x, unsigned long long y, bool hex) {
        if (x == y) return;
        std::snprintf(buf, sizeof buf, hex ? " %s=%016llx" : " %s=%llu", name, y); out += buf;
    };
    add("character", static_cast<uint8_t>(a.character), static_cast<uint8_t>(b.character), false);
    add("health", a.health, b.health, false); add("stance", a.stance, b.stance, false);
    add("moving", (a.flags & kMoving) != 0, (b.flags & kMoving) != 0, false);
    add("jumped", (a.flags & kJumped) != 0, (b.flags & kJumped) != 0, false);
    add("dead", (a.flags & 8) != 0, (b.flags & 8) != 0, false);
    add("incombat", (a.flags & 4) != 0, (b.flags & 4) != 0, false);
    add("state", a.state, b.state, true); add("gesture", a.gesture, b.gesture, true); add("pad", a.padHeld, b.padHeld, true);
    add("weapon", a.combat.weapon, b.combat.weapon, true); add("grenade", a.combat.grenade, b.combat.grenade, true);
    if (a.combat.clip != b.combat.clip) { std::snprintf(buf, sizeof buf, " clip=%d", b.combat.clip); out += buf; }
    add("aim", a.combat.flags & kCombatAim, b.combat.flags & kCombatAim, false);
    add("reloading", (a.combat.flags & kCombatReload) != 0, (b.combat.flags & kCombatReload) != 0, false);
    add("fired", a.combat.fireSeq, b.combat.fireSeq, false); add("threw", a.combat.throwSeq, b.combat.throwSeq, false);
    add("reloads", a.combat.reloadSeq, b.combat.reloadSeq, false); add("swings", a.combat.meleeSeq, b.combat.meleeSeq, false);
    add("down", a.down.down, b.down.down, false); add("helped", a.down.helping, b.down.helping, false); add("raised", a.down.raised, b.down.raised, false);
    return out;
}

} // namespace coop
