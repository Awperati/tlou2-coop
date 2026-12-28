#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <utility>
// Unit tests for the game-independent core. Run: build\coop_tests.exe
#include "core/pauserule.h"
#include "core/config.h"
#include "core/protocol.h"
#include "core/relay.h"
#include "core/clonedrive.h"
#include "core/combatsync.h"
#include "core/clocksync.h"
#include "core/faceforce.h"
#include "core/lossy_proxy.h"
#include "core/sections.h"
#include "core/gesturesync.h"
#include "core/pickups.h"
#include "core/roster.h"
#include "core/session.h"
#include "core/teleport.h"
#include "core/traversal.h"
#include "core/viewmodel.h"
#include "core/yawwrap.h"
#include "core/combat.h"
#include "core/weaponsync.h"
#include "../tools/sim_player.h"
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <random>
#include <thread>

using namespace coop;

static int g_fail = 0, g_pass = 0;
#define CHECK(x) do { if (x) ++g_pass; else { ++g_fail; std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #x); } } while (0)

static void SleepMs(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }

// Network test ports, picked anew for each run (10-20 07:43: two predeploy runs at once failed on the same fixed
// loopback ports, 9-30 checks). Each run gets its own block of 200 ports in 20000-39999.
static uint16_t TP(uint16_t base) {
    static const uint16_t off = static_cast<uint16_t>(20000 + (std::random_device{}() % 100) * 200);
    return static_cast<uint16_t>(off + (base - 47800));
}

static void TestTeleportUnknownObjective() {
    TeleportConfig cfg;
    Objective o; o.isTransition = 1;   // spot not mapped: 0,0,0
    auto t = ComputeTeleportTarget({-366.f, -3.4f, -70.f}, 0.f, &o, 1, cfg);
    CHECK(Distance(t.pos, {-366.f, -3.4f, -70.f}) < 5.f);
    o.pos = {10.f, 0.f, 10.f};
    t = ComputeTeleportTarget({-366.f, -3.4f, -70.f}, 0.f, &o, 1, cfg);
    CHECK(Distance(t.pos, o.pos) < 5.f);
}

static void TestStickWorld() {
    {   // live clone: world = -stick
        float sx, sy; StickForWorld(0.57f, -0.82f, 3.14159265f, sx, sy);
        CHECK(std::fabs(sx + 0.57f) < 1e-3f && std::fabs(sy - 0.82f) < 1e-3f);
        CHECK(std::fabs(std::remainder(StickTheta(0.99f, -0.16f, -0.99f, 0.16f) - 3.14159265f, 6.2831853f)) < 1e-3f);
    }
    for (float th : {0.f, 1.f, -2.5f, 3.f}) {
        // a stick pushed half right, half forward, seen in the world rotated by th
        float sx = 0.6f, sy = -0.8f;
        float re = sx, im = sy;
        float wx = re * std::cos(th) - im * std::sin(th), wz = re * std::sin(th) + im * std::cos(th);
        float t = StickTheta(sx, sy, wx, wz);
        float ox, oy; StickForWorld(wx, wz, t, ox, oy);
        CHECK(std::fabs(ox - sx) < 1e-4f && std::fabs(oy - sy) < 1e-4f);
    }
}

static void TestMoving() {
    CHECK(!IsMoving({0, 0, 0}, {0.02f, 0, 0}, 100));   // 0.2 m/s: standing
    CHECK(IsMoving({0, 0, 0}, {0.15f, 0, 0}, 100));    // 1.5 m/s: walking
    CHECK(!IsMoving({0, 0, 0}, {0, 3.f, 0}, 100));     // vertical only (a drop): not moving
    CHECK(!IsMoving({0, 0, 0}, {1, 0, 0}, 0));
}

static void TestShots() {
    ShotCounter one;
    CHECK(one.Update(true, 0) && !one.Update(true, 400) && !one.Update(true, 900));   // held: one shot
    ShotCounter c; c.repeatMs = 300;
    CHECK(!c.Update(false, 0));
    CHECK(c.Update(true, 100));          // press
    CHECK(!c.Update(true, 300));         // still held, too soon
    CHECK(c.Update(true, 400));          // held 300 ms: automatic fire repeats
    CHECK(!c.Update(false, 500));
    CHECK(c.Update(true, 520));          // a new press counts at once
    CHECK(c.shots == 3);
    CHECK(NewShots(3, 3) == 0);
    CHECK(NewShots(254, 1) == 3);        // wraps, capped at 3
    CHECK(NewShots(255, 0) == 1);
    CHECK(NewShots(0, 8) == 3);          // a gap
    CHECK(NewShots(0, 200) == 0);        // too far for a gap
    CHECK(NewShots(2, 0) == 0);          // the partner joined again and counts from 0
}

static void TestProtocolRoundTrip() {
    PlayerState s; s.tick = 42; s.pos = {1, 2, 3}; s.yaw = 1.5f; s.health = 77; s.character = CharacterId::Dina;
    s.shots = 250; s.shotTarget = 0x1122334455667788ull; s.padHeld = 0x8000000000000201ull;
    s.aimYaw = -1.25f; s.aimPitch = 0.5f; s.gesture = 0xD8AD71F5DB29687Full; s.state = kStateJump;
    s.weapon = 0xABCDEF0123456789ull; s.throws = 4000000000u;
    Writer w; Write(w, s);
    Reader r(w.data().data(), w.data().size());
    PlayerState o; CHECK(Read(r, o));
    CHECK(o.tick == 42 && o.pos.z == 3 && o.health == 77 && o.character == CharacterId::Dina);
    CHECK(o.shots == 250 && o.shotTarget == 0x1122334455667788ull && o.padHeld == 0x8000000000000201ull);
    CHECK(o.aimYaw == -1.25f && o.aimPitch == 0.5f);
    CHECK(o.gesture == 0xD8AD71F5DB29687Full && o.state == kStateJump);
    CHECK(o.weapon == 0xABCDEF0123456789ull && o.throws == 4000000000u);
    // A sender without the combat tail (weapon/throws last): no weapon, no clip.
    const size_t kCombat = 23, kWeapon = 16;
    { Reader r3(w.data().data(), w.data().size() - kCombat); PlayerState g; CHECK(Read(r3, g) && g.state == kStateJump && g.throws == 4000000000u && g.combat == CombatWire{} && g.combat.clip == -1); }
    // A sender without the state field (gesture last): the state reads as unknown.
    { Reader r2(w.data().data(), w.data().size() - kCombat - kWeapon - 8); PlayerState g; CHECK(Read(r2, g) && g.state == 0 && g.gesture == 0xD8AD71F5DB29687Full); }
    // An older sender stops after the aim: the gesture reads as none.
    Reader oldR(w.data().data(), w.data().size() - kCombat - kWeapon - 16);
    PlayerState old; CHECK(Read(oldR, old) && old.gesture == 0 && old.state == 0 && old.aimPitch == 0.5f);

    // Truncated input must fail cleanly, never read past the end.
    Reader shortR(w.data().data(), 5);
    PlayerState bad; CHECK(!Read(shortR, bad));

    Objective ob; ob.id = 9; ob.label = "Exit"; ob.isTransition = 1;
    Writer w2; Write(w2, ob);
    Reader r2(w2.data().data(), w2.data().size());
    Objective ob2; CHECK(Read(r2, ob2) && ob2.label == "Exit" && ob2.isTransition == 1);

    CHECK(SeqNewer(1, 65535));
    CHECK(!SeqNewer(65535, 1));

    // M7 events round-trip; an unknown restart reason is rejected.
    { Writer w; Write(w, CheckpointEvent{9, "task-x"}); Reader rr(w.data().data(), w.data().size()); CheckpointEvent e; CHECK(Read(rr, e) && e.seq == 9 && e.task == "task-x"); }
    { Writer w; w.u32(1); w.u8(5); Reader rr(w.data().data(), w.data().size()); RestartEvent e; CHECK(!Read(rr, e)); }
    {   // pause menus of both players (core/pauserule.h)
        using T = PauseEffect::Text;
        CHECK(ParsePauseMode("true") == PauseMode::Any && ParsePauseMode("ANY") == PauseMode::Any && ParsePauseMode("All") == PauseMode::All && ParsePauseMode("false") == PauseMode::Off && ParsePauseMode("off") == PauseMode::Off);
        for (auto m : {PauseMode::Off, PauseMode::Any, PauseMode::All}) for (int i = 0; i < 8; ++i) {
            const PauseState s{(i & 1) != 0, (i & 2) != 0, (i & 4) != 0}; const auto e = DecidePause(m, s);
            const bool both = s.ownMenu && s.partnerMenu;
            const bool stopped = !s.linked || m == PauseMode::Off ? s.ownMenu : m == PauseMode::Any ? s.ownMenu || s.partnerMenu : both;
            CHECK(e.worldStopped == stopped);
            CHECK(!(e.stopWorld && s.ownMenu));                     // the menu can open only while we do not hold the game
            CHECK(e.runBehindMenu == (s.linked && m == PauseMode::All && s.ownMenu && !s.partnerMenu));
            CHECK(e.noFocusPause == (s.linked && m == PauseMode::All));
            CHECK((e.text == T::PartnerPaused) == (s.linked && m == PauseMode::Any && s.partnerMenu));
        }
        Writer w; w.u8(1); Reader old(w.data().data(), w.data().size()); PauseEvent e; e.mode = 1; CHECK(Read(old, e) && e.paused == 1 && e.mode == 1);
        Writer w2; Write(w2, PauseEvent{0, 2}); Reader r2(w2.data().data(), w2.data().size()); CHECK(Read(r2, e) && e.paused == 0 && e.mode == 2);
    }
    { Writer w; Write(w, PauseEvent{1}); Reader rr(w.data().data(), w.data().size()); PauseEvent e; CHECK(Read(rr, e) && e.paused == 1); }
}

static void TestTeleportHold() {
    TeleportConfig cfg; cfg.holdSeconds = 1.0f; cfg.farDistance = 10; cfg.cooldownSeconds = 2;
    TeleportController t(cfg);
    TeleportController::Inputs in;
    in.dt = 0.1f; in.selfPos = {0, 0, 0}; in.anchorPos = {5, 0, 0}; in.anchorValid = true;

    CHECK(!t.Update(in));
    CHECK(t.state() == PromptState::Hidden);          // close to partner: no prompt

    in.anchorPos = {50, 0, 0};
    CHECK(!t.Update(in));
    CHECK(t.state() == PromptState::Available);

    in.holdPressed = true;
    int fired = 0;
    for (int i = 0; i < 12; ++i) fired += t.Update(in);
    CHECK(fired == 1);                                  // fires once after 1 s

    for (int i = 0; i < 40; ++i) fired += t.Update(in); // still held through cooldown
    CHECK(fired == 1);                                  // must release first

    in.holdPressed = false; t.Update(in);
    in.holdPressed = true; t.Update(in); t.Update(in);
    CHECK(t.state() == PromptState::Charging);

    in.holdPressed = false; t.Update(in);
    CHECK(t.progress() == 0.f);                         // letting go resets the bar

    cfg.blockInCombat = true; t.setConfig(cfg);
    in.inCombat = true;
    t.Update(in);
    CHECK(t.state() == PromptState::Blocked);
}

static void TestTransitionGate() {
    Objective o; o.pos = {0, 0, 0}; o.radius = 5; o.isTransition = 1;
    TransitionGate g;
    g.Begin(o);
    g.ReportPosition(0, {1, 0, 0});
    g.ReportPosition(1, {100, 0, 0});
    CHECK(!g.Ready(0.1f));
    CHECK(g.Stragglers().size() == 1 && g.Stragglers()[0] == 1);
    g.MarkTeleported(1);
    CHECK(g.Ready(0.1f));

    TeleportConfig cfg; cfg.transitionForceSeconds = 1.0f;
    TransitionGate g2(cfg);
    g2.Begin(o);
    g2.ReportPosition(1, {100, 0, 0});
    CHECK(!g2.Ready(0.5f));
    CHECK(g2.Ready(0.6f));
}

static void TestTeleportTarget() {
    TeleportConfig cfg; cfg.behindOffset = 2;
    auto a = ComputeTeleportTarget({10, 0, 10}, 0, nullptr, 1, cfg);
    auto b = ComputeTeleportTarget({10, 0, 10}, 0, nullptr, 2, cfg);
    CHECK(a.pos.z < 10);                  // behind the anchor
    CHECK(a.pos.x != b.pos.x);            // slots don't stack
    Objective o; o.id = 3; o.pos = {0, 5, 0}; o.isTransition = 1;
    auto c = ComputeTeleportTarget({10, 0, 10}, 0, &o, 1, cfg);
    CHECK(c.objectiveId == 3 && c.pos.y == 5);
}

static void TestRoster() {
    Ini ini;
    ini.LoadText(
        "[character.ellie]\nweapons = pistol, bow\n"
        "[character.dina]\nweapons = pistol\n"
        "[character.lev]\nweapons = bow\nlook = lev-player\nlook.world-santa-barbara = lev-player-santa-barbara\n"
        "[chapter.world-seattle-arrival]\nprotagonist = ellie\ncompanions = dina\n"
        "[chapter.world-find-nora]\nprotagonist = ellie\ncompanions =\n");
    Roster r; r.Load(ini);
    std::mt19937 rng(1);
    CHECK(r.character(CharacterId::Ellie)->weapons.size() == 2);
    CHECK(r.character(CharacterId::Lev)->LookFor("world-rogue") == "lev-player");
    CHECK(r.character(CharacterId::Lev)->LookFor("world-santa-barbara") == "lev-player-santa-barbara");
    CHECK(r.character(CharacterId::Dina)->LookFor("world-rogue").empty());
    CHECK(r.AssignForSlot("world-seattle-arrival", 1, CharacterId::Lev, rng) == CharacterId::Dina);
    CHECK(r.AssignForSlot("world-find-nora", 1, CharacterId::Lev, rng) == CharacterId::Lev);
    for (int i = 0; i < 20; ++i) {
        auto c = r.AssignForSlot("world-find-nora", 1, CharacterId::None, rng);
        CHECK(c != CharacterId::Ellie && c != CharacterId::None);  // random, never the protagonist
    }
}

// M8: a host and a partner meet through the relay; a stranger with the wrong secret cannot join;
// oversize frames and floods are dropped.
// Catch-up: a clone that walks 20 % slower than the other player on the same stick. Without the
// pull her lag grows without bound; with it, it settles under a metre.
// Stick calibration from motion: the clone's real mapping is off by 100 degrees; after a few
// steady-command measurements theta converges and she walks where asked.
static void TestThetaFromMotion() {
    const float truth = 3.14159265f - 1.745f;   // the engine's real stick -> world turn
    float theta = 3.14159265f;                   // our starting guess (world = -stick)
    for (int i = 0; i < 8; ++i) {
        float wantX = std::sin(0.3f * i), wantZ = std::cos(0.3f * i);
        float sx, sy; StickForWorld(wantX, wantZ, theta, sx, sy);
        // the engine turns the stick by truth: invert StickForWorld's convention with it
        float c = std::cos(truth), s = std::sin(truth);
        float movedX = c * sx - s * sy, movedZ = s * sx + c * sy;
        float meas = ThetaFromMotion(theta, wantX, wantZ, movedX, movedZ);
        theta = std::remainder(theta + 0.5f * std::remainder(meas - theta, 6.2831853f), 6.2831853f);
    }
    float err = std::fabs(std::remainder(theta - truth, 6.2831853f));
    std::printf("  theta from motion: error after 8 steps %.3f rad\n", err);
    CHECK(err < 0.02f);
}

// Calibration replay: a mouse-and-keyboard walk (8-way keys, mouse turning), a clone whose real
// stick turn is 0.8 rad off our start (as measured live, theta ~2.35) and who turns with a 0.35 s
// lag. Returns {theta error at the end, mean distance clone-partner over the last 30 s}.
static std::pair<float, float> RunCalibration(ThetaCalibrator cal, unsigned seed) {
    const float truth = 2.35f, dt = 1.f / 60.f, speed = 1.5f, tau = 0.35f;
    float px = 0, pz = 0, cx = 0, cz = 0, vx = 0, vz = 0, heading = 0, keyAng = 0, sumErr = 0;
    int nErr = 0; unsigned long long snapAt = 0; unsigned r = seed;
    auto rnd = [&r]() { r = r * 1103515245u + 12345u; return (r >> 8) / 16777216.f; };
    float nextKey = 0, turnRate = 0;
    for (int i = 0; i < 60 * 90; ++i) {
        float t = i * dt; unsigned long long now = static_cast<unsigned long long>(t * 1000);
        if (t >= nextKey) { keyAng = 0.785398f * static_cast<int>(rnd() * 8); turnRate = (rnd() - 0.5f) * 1.2f; nextKey = t + 1.f + 2.f * rnd(); }
        heading += turnRate * dt;                                   // the mouse turns the camera
        float cmdX = std::sin(heading + keyAng), cmdZ = std::cos(heading + keyAng);
        px += cmdX * speed * dt; pz += cmdZ * speed * dt;          // the partner walks exactly there
        // as live: the catch-up pull (and sprint) on top of the partner's direction
        bool sprint = CloneCatchUp(cmdX, cmdZ, px - cx, pz - cz, 0.5f, 0.3f, cmdX, cmdZ);
        float sx, sy; StickForWorld(cmdX, cmdZ, cal.theta, sx, sy);
        float c = std::cos(truth), s = std::sin(truth), sp = speed * (sprint ? 1.6f : 1.f);
        float wantVx = (c * sx - s * sy) * sp, wantVz = (s * sx + c * sy) * sp;
        vx += (wantVx - vx) * dt / tau; vz += (wantVz - vz) * dt / tau;   // she turns and speeds up gradually
        cx += vx * dt; cz += vz * dt;
        float ex = px - cx, ez = pz - cz, d = std::sqrt(ex * ex + ez * ez);
        if (d > 4.f) { cx = px; cz = pz; snapAt = now; }            // the drift snap
        cal.Update(now, sx, sy, cmdX, cmdZ, cx, cz, snapAt);
        if (t > 60) { sumErr += d; ++nErr; }
    }
    return {std::fabs(std::remainder(cal.theta - truth, 6.2831853f)), sumErr / nErr};
}

// Catch-up pull compared from the same start: theta already right, her speed 15 % low on random
// stretches (walls, slopes), mouse-and-keyboard walks. mode 0 = no pull, 1 = pull, 2 = pull paused 0.3 s
// after a turn of more than 60 degrees. Returns {p95 m, snaps}.
static std::pair<float, int> RunPull(int mode, unsigned seed) {
    const float truth = 2.35f, dt = 1.f / 60.f, speed = 1.5f, tau = 0.35f;
    float px = 0, pz = 0, cx = 0, cz = 0, vx = 0, vz = 0, heading = 0, keyAng = 0, slow = 1.f, nextSlow = 0;
    int snaps = 0; unsigned r = seed; std::vector<float> errs;
    auto rnd = [&r]() { r = r * 1103515245u + 12345u; return (r >> 8) / 16777216.f; };
    float nextKey = 0, turnRate = 0, lastCx = 0, lastCz = 1, pauseUntil = -1;
    for (int i = 0; i < 60 * 60; ++i) {
        float t = i * dt;
        if (t >= nextKey) { keyAng = 0.785398f * static_cast<int>(rnd() * 8); turnRate = (rnd() - 0.5f) * 1.2f; nextKey = t + 1.f + 2.f * rnd(); }
        if (t >= nextSlow) { slow = rnd() < 0.4f ? 0.85f : 1.f; nextSlow = t + 1.f + 2.f * rnd(); }
        heading += turnRate * dt;
        float cmdX = std::sin(heading + keyAng), cmdZ = std::cos(heading + keyAng);
        if (cmdX * lastCx + cmdZ * lastCz < 0.5f) pauseUntil = t + 0.3f;   // turned more than 60 degrees
        lastCx = cmdX; lastCz = cmdZ;
        px += cmdX * speed * dt; pz += cmdZ * speed * dt;
        if (mode == 1 || (mode == 2 && t >= pauseUntil)) CloneCatchUp(cmdX, cmdZ, px - cx, pz - cz, 0.5f, 0.3f, cmdX, cmdZ);
        float sx, sy; StickForWorld(cmdX, cmdZ, truth, sx, sy);
        float c = std::cos(truth), s = std::sin(truth);
        float wantVx = (c * sx - s * sy) * speed * slow, wantVz = (s * sx + c * sy) * speed * slow;
        vx += (wantVx - vx) * dt / tau; vz += (wantVz - vz) * dt / tau;
        cx += vx * dt; cz += vz * dt;
        float d = std::sqrt((px - cx) * (px - cx) + (pz - cz) * (pz - cz));
        if (d > 4.f) { cx = px; cz = pz; ++snaps; }
        if (t > 5) errs.push_back(d);
    }
    std::sort(errs.begin(), errs.end());
    return {errs[static_cast<size_t>(errs.size() * 0.95)], snaps};
}

static void TestCatchUpModes() {
    const char* names[] = {"no pull", "pull", "pull, paused after turns"};
    float p95[3] = {}; int snaps[3] = {};
    for (int m = 0; m < 3; ++m) for (unsigned seed = 1; seed <= 5; ++seed) { auto r = RunPull(m, seed); p95[m] += r.first / 5; snaps[m] += r.second; }
    for (int m = 0; m < 3; ++m) std::printf("  catch-up %s: p95 %.2f m, snaps %d\n", names[m], p95[m], snaps[m]);
    CHECK(p95[1] <= p95[0] && snaps[1] <= snaps[0]);   // the pull must not make it worse
}

static void TestArriveStick() {
    float x, z;
    ArriveStick(0.2f, 0.1f, x, z); CHECK(x == 0 && z == 0);                 // close enough: stand
    ArriveStick(2.f, 0.f, x, z); CHECK(x > 0.65f && x <= 0.7f && z == 0);    // far: capped walk toward
    ArriveStick(0.f, -0.5f, x, z); CHECK(z < 0 && std::fabs(z) >= 0.3f);     // near: slow, still moving
    ArriveStick(5.f, 0.f, x, z); CHECK(x == 0);                              // too far: leave it to the snap
}

static void TestThetaCalibratorReplay() {
    struct P { unsigned settle, window; float gain; };
    const P grid[] = {{600, 800, 0.4f}, {500, 700, 0.4f}, {300, 500, 0.4f}, {500, 700, 0.6f}, {800, 1000, 0.4f}, {300, 600, 0.25f}};
    for (const auto& g : grid) {
        float th = 0, pe = 0;
        for (unsigned seed = 1; seed <= 5; ++seed) {
            ThetaCalibrator cal; cal.settleMs = g.settle; cal.windowMs = g.window; cal.gain = g.gain;
            auto r = RunCalibration(cal, seed); th += r.first; pe += r.second;
        }
        std::printf("  calibration settle %u window %u gain %.2f: theta error %.3f rad, path error %.2f m\n", g.settle, g.window, g.gain, th / 5, pe / 5);
    }
    ThetaCalibrator def;   // the defaults must converge
    float th = 0, pe = 0;
    for (unsigned seed = 1; seed <= 5; ++seed) { auto r = RunCalibration(def, seed); th += r.first; pe += r.second; }
    CHECK(th / 5 < 0.1f);
    CHECK(pe / 5 < 1.0f);
}

// Pickups: each loot rule on sample names, and the event payload round trip.
static void TestThetaSettledGuard() {
    ThetaCalibrator cal; cal.theta = 3.13f; cal.MarkSettled();
    CHECK(cal.Settled());
    // A steady command, but she moves 1.2 rad off (blocked / scripted): rejected once settled.
    float cx = -0.93f, cz = 0.38f, sx, sy; StickForWorld(cx, cz, cal.theta, sx, sy);
    float ang = std::atan2(cz, cx) + 1.2f, x = 0, z = 0; bool changed = false;
    for (unsigned long long t = 0; t < 3000; t += 16) { x += std::cos(ang) * 1.5f * 0.016f; z += std::sin(ang) * 1.5f * 0.016f; changed |= cal.Update(t, sx, sy, cx, cz, x, z, 0); }
    CHECK(!changed && std::fabs(cal.theta - 3.13f) < 1e-4f);
}

static void TestJumpDetector() {
    JumpDetector j; bool any = false, during = false;
    // Walk at 1.5 m/s; a real-size jump (14:04 log: 1.5 m/s up while hopping forward at 2.6 m/s), land,
    // walk on, then a ramp rising 1.0 m/s at 3 m/s (a sprint up a steep ramp).
    float y = 0, x = 0;
    for (unsigned long long t = 0; t < 4000; t += 16) {
        x += ((t >= 1000 && t < 1400) ? 2.6f : (t >= 2500 ? 3.f : 1.5f)) * 0.016f;
        if (t >= 1000 && t < 1200) y += 1.5f * 0.016f;
        if (t >= 1200 && t < 1400) y -= 1.5f * 0.016f;
        if (t >= 2500) y += 1.0f * 0.016f;
        bool f = j.Update(t, y, x, 0.f);
        if (f && t < 1000) any = true;          // nothing before the jump
        if (f && t >= 1000 && t < 1400) during = true;
        if (f && t >= 1700) any = true;          // not on the ramp
    }
    CHECK(during && !any);
}

static void TestTraversalCopy() {
    auto fnv = [](const char* n) { uint64_t h = 0xCBF29CE484222325ull; for (; *n; ++n) { h ^= static_cast<uint8_t>(*n); h *= 0x100000001B3ull; } return h; };
    for (const auto& s : kTraversalStates) CHECK(fnv(s.name) == s.id);   // ids are FNV-1a of the state names
    const uint64_t move = fnv("Move"), ledge = fnv("Edge"), ladder = fnv("Ladder"), slide = fnv("Slide"), shimmy = fnv("WallShimmy");
    TraversalCopy c; unsigned long long t = 0;
    CHECK(!c.Update(t, move) && c.Held(t) == 0);
    auto* j = c.Update(t += 16, ledge);                       // climb a ledge: A for 150 ms
    CHECK(j && j->kind == Traversal::Climb && c.Held(t) == 0x20 && c.Held(t + 149) == 0x20 && c.Held(t + 151) == 0);
    CHECK(!c.Update(t += 16, ledge));                          // still on the ledge: no second press
    CHECK(!c.Update(t += 16, shimmy) && c.Held(t + 200) == 0); // shimmy: follow only
    CHECK(c.Update(t += 400, move) == nullptr);
    auto* l = c.Update(t += 16, ladder); CHECK(l && c.Held(t) == 0x10);
    c.Update(t += 1000, move);
    CHECK(!c.Update(t += 16, slide) && c.Held(t) == 0);       // mud slides start by themselves: follow only
    c.Update(t += 500, move);
    auto* e = c.Update(t += 16, fnv("Evade")); CHECK(e && e->kind == Traversal::Dodge && c.Held(t) == 0x100);
    CHECK(FindTraversal(move) == nullptr);
    // Gating by her own state: no second jump while she is already in the air, LedgeDrop (B) only while she hangs.
    TraversalCopy g; unsigned long long u = 10000;
    g.Update(u, move); g.Update(u += 16, fnv("Jump"));
    CHECK(g.Held(u, move) == 0x20 && g.Held(u, fnv("Jump")) == 0 && g.Held(u, fnv("Fall")) == 0);
    g.Update(u += 500, fnv("Edge")); g.Update(u += 500, fnv("LedgeDrop"));
    CHECK(g.Held(u, move) == 0 && g.Held(u, fnv("Edge")) == 0x80 && g.Held(u, fnv("WallShimmy")) == 0x80);
    g.Update(u += 500, move); g.Update(u += 16, fnv("Edge"));
    CHECK(g.Held(u, move) == 0x20 && g.Held(u, fnv("Edge")) == 0);   // already hanging: no climb press
    // Jumping onto a rope or zipline: only the jump presses (the game grabs the rope out of the jump).
    TraversalCopy r; unsigned long long v = 20000;
    r.Update(v, move); CHECK(r.Update(v += 16, fnv("Jump")) != nullptr);
    CHECK(r.Update(v += 300, fnv("FreeRope")) == nullptr && r.Held(v, fnv("FreeRope")) == 0);
    r.Update(v += 2000, move); r.Update(v += 16, fnv("Jump"));
    CHECK(r.Update(v += 300, fnv("Zipline")) == nullptr && r.Held(v) == 0);
    // The press word (review 10-20): every state and a deadline 300 days of uptime in round-trip.
    for (const auto& st : kTraversalStates) {
        uint64_t w = TraversalCopy::Pack(&st, 25'920'000'000ull);
        CHECK(TraversalCopy::Active(w) == &st && (w & TraversalCopy::kUntilMask) == 25'920'000'000ull);
    }
    CHECK(TraversalCopy::Active(0) == nullptr);
}

static void TestYawWrap() {
    // Targets near the +-pi wrap: shortest arc, strafing decided the same on both sides.
    for (float target : {3.0f, -3.0f, 3.14f, -3.14f, 0.1f}) {
        for (float d : {-0.3f, -0.05f, 0.f, 0.05f, 0.3f}) {
            float body = target + d;
            CHECK(std::fabs(YawDiff(body, target) - d) < 1e-3f);
            CHECK(std::fabs(YawDiff(body, target)) <= 3.1416f);
        }
        // Walking along their body: not strafing. Walking back or sideways: strafing.
        CHECK(!IsStrafing(target, std::sin(target), std::cos(target)));
        CHECK(IsStrafing(target, std::sin(target + 1.5f), std::cos(target + 1.5f)));
        CHECK(IsStrafing(target, std::sin(target - 3.0f), std::cos(target - 3.0f)));
        CHECK(!IsStrafing(target, 0.1f, 0.1f));   // stick below the threshold
    }
    CHECK(std::fabs(YawDiff(3.1f, -3.1f) - (-0.0832f)) < 1e-3f);   // across the wrap, not 6.2
}

static void TestSections() {
    // Exploration: story order from roster.ini's chapter order.
    ExploredLog log({"world-patrol", "world-seattle-arrival", "world-watchtower", "world-theater"});
    Section patrol{"world-patrol", "pat-start"}, arrive{"world-seattle-arrival", "sea-hub"}, tower{"world-watchtower", "wat-climb"},
            towerLater{"world-watchtower", "wat-top"}, theater{"world-theater", "thr-lobby"}, odd{"world-unknown", "x"};
    CHECK(log.Visit(patrol) && log.Visit(arrive) && log.Visit(tower) && !log.Visit(tower));
    CHECK(log.Classify(tower, tower) == SectionWhere::Same);
    CHECK(log.Classify(tower, arrive) == SectionWhere::Explored);            // visited
    CHECK(log.Classify(tower, Section{"world-patrol", "pat-other"}) == SectionWhere::Explored);   // earlier chapter
    CHECK(log.Classify(tower, towerLater) == SectionWhere::Unexplored);      // later task in the furthest chapter
    CHECK(log.Classify(tower, theater) == SectionWhere::Unexplored);         // later chapter
    CHECK(log.Classify(tower, odd) == SectionWhere::Unexplored);             // unknown chapter: warn
    CHECK(log.Classify(tower, Section{}) == SectionWhere::Unknown);
    // Saved and loaded.
    const auto path = (std::filesystem::temp_directory_path() / "coop_explored_test.txt").string();
    CHECK(log.Save(path));
    ExploredLog back({"world-patrol", "world-seattle-arrival", "world-watchtower", "world-theater"});
    CHECK(back.Load(path) && back.size() == 3 && back.Visited(arrive) && back.Classify(tower, theater) == SectionWhere::Unexplored);
    std::filesystem::remove(path);
    // Over the wire.
    Section w{"world-theater", "thr-lobby", 0x1122334455667788ull, 0x99AABBCCDDEEFF00ull}, r;
    CHECK(SectionFromArgs(SectionArgs(w), r) && r.sameAs(w) && r.findA == w.findA && r.findB == w.findB);
    Section ids{"world-watchtower", "wat-freeway-checkpoint"}; SectionFindIds(ids);   // live values 10-21
    CHECK(ids.findA == 0xa0c7ce407357e715ull && ids.findB == 0xc295ac90963bc018ull);
    auto cut = SectionArgs(w); cut.resize(cut.size() - 3);
    CHECK(!SectionFromArgs(cut, r) && r.sameAs(w));                          // truncated: rejected, untouched

    // The prompt. Explored: one press goes, after the 5 s settle.
    SectionPrompt p; unsigned long long t = 1000;
    CHECK(!p.Update(t, tower, arrive, SectionWhere::Explored, false) && p.state() == SectionPrompt::State::Hidden);
    CHECK(!p.Update(t += 4900, tower, arrive, SectionWhere::Explored, true) && p.state() == SectionPrompt::State::Hidden);   // too early
    CHECK(!p.Update(t += 200, tower, arrive, SectionWhere::Explored, false) && p.state() == SectionPrompt::State::Offer);
    CHECK(p.Update(t += 500, tower, arrive, SectionWhere::Explored, true) && p.target().sameAs(arrive));
    CHECK(!p.Update(t += 6000, tower, arrive, SectionWhere::Explored, false) && p.state() == SectionPrompt::State::Hidden);  // not again
    CHECK(!p.Update(t += 100, tower, arrive, SectionWhere::Explored, true));   // taken already: no second jump
    // Unexplored: first press asks, second press goes; no answer to the question goes back to the offer.
    SectionPrompt q; t = 100000;
    q.Update(t, tower, theater, SectionWhere::Unexplored, false);
    q.Update(t += 5000, tower, theater, SectionWhere::Unexplored, false);
    CHECK(q.state() == SectionPrompt::State::Offer);
    CHECK(!q.Update(t += 100, tower, theater, SectionWhere::Unexplored, true) && q.state() == SectionPrompt::State::Confirm);
    CHECK(!q.Update(t += 10001, tower, theater, SectionWhere::Unexplored, false) && q.state() == SectionPrompt::State::Offer);
    CHECK(!q.Update(t += 100, tower, theater, SectionWhere::Unexplored, true) && q.state() == SectionPrompt::State::Confirm);
    CHECK(q.Update(t += 100, tower, theater, SectionWhere::Unexplored, true));
    // An offer nobody answers stays down for that section; the partner moving on offers the new one.
    SectionPrompt d; t = 200000;
    d.Update(t, tower, arrive, SectionWhere::Explored, false);
    d.Update(t += 5000, tower, arrive, SectionWhere::Explored, false);
    CHECK(d.state() == SectionPrompt::State::Offer);
    d.Update(t += 30000, tower, arrive, SectionWhere::Explored, false);
    CHECK(d.state() == SectionPrompt::State::Hidden);
    d.Update(t += 60000, tower, arrive, SectionWhere::Explored, false);
    CHECK(d.state() == SectionPrompt::State::Hidden);
    // The key still works after the offer timed out: explored goes at once.
    { SectionPrompt e = d; CHECK(e.Update(t + 1, tower, arrive, SectionWhere::Explored, true)); }
    // Unexplored asks first (10-21 10:16: the press after the timeout did nothing).
    { SectionPrompt e = d; CHECK(!e.Update(t + 1, tower, arrive, SectionWhere::Unexplored, true) && e.state() == SectionPrompt::State::Confirm);
      CHECK(e.Update(t + 2, tower, arrive, SectionWhere::Unexplored, true)); }
    d.Update(t += 100, tower, patrol, SectionWhere::Explored, false);
    d.Update(t += 5000, tower, patrol, SectionWhere::Explored, false);
    CHECK(d.state() == SectionPrompt::State::Offer && d.target().sameAs(patrol));
    // Back together: nothing shown.
    CHECK(!d.Update(t += 100, patrol, patrol, SectionWhere::Same, true) && d.state() == SectionPrompt::State::Hidden);
}

static void TestFreshHeld() {
    // Fire (RT 0x2000) held when the partner's packets stop: released after 500 ms, like the stick.
    CHECK(FreshHeld(0x2000, 0) == 0x2000 && FreshHeld(0x2000, 500) == 0x2000);
    CHECK(FreshHeld(0x2000, 501) == 0 && FreshHeld(0x2220, 10000) == 0);
    CHECK(FreshHeld(0x20, 900, 1000) == 0x20);
}

static void TestTraversalThreads() {
    // Smoke test: Update on one thread (network), Held on another (game job), as in the bridge. Each step k
    // presses a different button at time k*1000 (Jump A, Evade LB, Ladder Y); a reader that saw step k1
    // before and k2 after its Held call may only get 0 or a step's button in [k1, k2 + 1] (a step's press is
    // stored before its number). The press is one atomic word, so it cannot tear by construction; the old
    // two-field version showed no tear here either on x64 (the window is a few instructions), so this guards
    // the logic under concurrency, not the tear itself.
    auto fnv = [](const char* n) { uint64_t h = 0xCBF29CE484222325ull; for (; *n; ++n) { h ^= static_cast<uint8_t>(*n); h *= 0x100000001B3ull; } return h; };
    const uint64_t states[3] = {fnv("Jump"), fnv("Evade"), fnv("Ladder")}, buttons[3] = {0x20, 0x100, 0x10};
    const uint64_t move = fnv("Move");
    TraversalCopy c;
    std::atomic<long> step{-1};
    std::atomic<bool> stop{false}, started{false};
    long bad = 0, reads = 0;
    std::thread reader([&] {
        started = true;
        while (!stop) {
            long k1 = step.load();
            if (k1 < 0) continue;
            uint64_t b = c.Held(static_cast<unsigned long long>(k1) * 1000);
            long k2 = step.load();
            ++reads;
            if (!b) continue;
            bool ok = false;
            for (long k = k1; k <= k2 + 1 && !ok; ++k) ok = b == buttons[k % 3];   // +1: published after its Update
            if (!ok) ++bad;
        }
    });
    while (!started) std::this_thread::yield();   // a busy machine could finish the writes before the reader runs
    for (long k = 0; k < 200000; ++k) {
        if (k % 1000 == 0) std::this_thread::yield();
        c.Update(static_cast<unsigned long long>(k) * 1000, move);           // leave the state, then enter the next
        c.Update(static_cast<unsigned long long>(k) * 1000, states[k % 3]);
        step.store(k);
    }
    stop = true; reader.join();
    CHECK(bad == 0);
    CHECK(reads > 0);
}

static void TestClockSync() {
    // Peer clock 6450 ms ahead (as PC A vs PC B on 10-20); one-way delays with queueing jitter, sometimes
    // lopsided. The min-rtt sample must land within its own half round trip of the truth.
    const int64_t truth = 6450;
    ClockSync c; CHECK(!c.Has() && c.OffsetMs() == 0);
    const int up[] = {3, 40, 5, 2, 60, 9, 4, 30, 2, 25}, down[] = {3, 2, 50, 3, 1, 9, 30, 4, 2, 1};
    int64_t ours = 1'000'000;
    for (int i = 0; i < 10; ++i) {
        int64_t peerAnswer = ours + up[i] + truth;      // the peer stamps its clock when it answers
        int64_t arrive = ours + up[i] + down[i];        // our clock when the pong arrives
        c.Add(static_cast<uint32_t>(up[i] + down[i]), arrive, peerAnswer);
        ours += 1000;
    }
    // Best kept sample: rtt 4 (2 + 2) among the last eight -> error at most 2 ms.
    CHECK(c.Has() && std::llabs(c.OffsetMs() - truth) <= 2 && c.OneWayMs() == 2);
    CHECK(c.ToOurs(5'000'000 + truth) - 5'000'000 == c.ToOurs(truth) - 0);
    // Only the last eight count: an old perfect sample drops out.
    ClockSync d; d.Add(0, 100, 100 + 500);
    for (int i = 0; i < 8; ++i) d.Add(20, 1000 + i, 1000 + i + 300);
    CHECK(d.OffsetMs() == 300 + 10);   // rtt 20 -> half 10 credited back
}

static void TestGestureSync() {
    // End to end through the wire: the sender's gesture goes out in PlayerState every 50 ms, the
    // receiver's GestureSync (polled every 100 ms) says what to start on the clone.
    const uint64_t wipe = 0xD8AD71F5DB29687Full, other = 0xD38B965AB3B93C98ull, door = 0x1111ull;
    struct Step { int fromMs, toMs; uint64_t g; bool moving; };
    // wipe 3 s; idle; wipe again; a second idle gesture; a gesture while walking that goes on after they stop.
    const Step script[] = {{0, 1000, 0, false}, {1000, 4300, wipe, false}, {4300, 9000, 0, false}, {9000, 12000, wipe, false},
                           {12000, 13000, 0, false}, {13000, 15500, other, false}, {15500, 16000, 0, false},
                           {16000, 17000, door, true}, {17000, 18000, door, false}, {18000, 19000, 0, false}};
    GestureSync sync;
    uint64_t cloneNow = 0, cloneUntil = 0;
    std::vector<std::pair<int, uint64_t>> started;
    PlayerState last;
    for (int t = 0; t < 19000; t += 50) {
        PlayerState s;
        for (const auto& st : script) if (t >= st.fromMs && t < st.toMs) { s.gesture = st.g; s.flags = st.moving ? kMoving : 0; }
        Writer w; Write(w, s);
        Reader r(w.data().data(), w.data().size());
        CHECK(Read(r, last) && last.gesture == s.gesture);
        if (cloneUntil && static_cast<uint64_t>(t) >= cloneUntil) { cloneNow = 0; cloneUntil = 0; }
        if (t % 100 == 0) if (uint64_t g = sync.Update(last.gesture, (last.flags & kMoving) != 0, cloneNow)) {
            started.push_back({t, g}); cloneNow = g; cloneUntil = t + 3000;
        }
    }
    CHECK(started.size() == 4);
    if (started.size() == 4) {
        CHECK(started[0].second == wipe && started[0].first == 1000);      // at once
        CHECK(started[1].second == wipe && started[1].first == 9000);      // the same id again, after an end
        CHECK(started[2].second == other && started[2].first == 13000);
        CHECK(started[3].second == door && started[3].first == 17000);     // not while they walk; once they stand
    }
    // Off: nothing starts; a gesture she already plays is not restarted.
    GestureSync off; CHECK(off.Update(wipe, false, 0, false) == 0);
    GestureSync same; CHECK(same.Update(wipe, false, wipe) == 0 && same.Update(wipe, false, 0) == 0);
}

// Combat sync (core/combatsync.h): the partner's weapon state through the wire onto the clone.
static void TestCombatSync() {
    const uint64_t pistol = CombatFnv("pistol-a-semi-auto"), rifle = CombatFnv("rifle-rembrandt-bolt"), molotov = CombatFnv("molotov");
    {   // Round trip of the tail.
        PlayerState s; s.combat.weapon = pistol; s.combat.grenade = molotov; s.combat.clip = 7; s.combat.flags = kCombatAim | kCombatReload;
        s.combat.fireSeq = 255; s.combat.throwSeq = 3; s.combat.reloadSeq = 9; s.combat.meleeSeq = 1;
        Writer w; Write(w, s); Reader r(w.data().data(), w.data().size()); PlayerState o;
        CHECK(Read(r, o) && o.combat == s.combat && r.remaining() == 0);
        PlayerState neg; neg.combat.clip = -1; Writer w2; Write(w2, neg); Reader r2(w2.data().data(), w2.data().size()); PlayerState o2;
        CHECK(Read(r2, o2) && o2.combat.clip == -1);
    }
    {   // Sender: shots from clip drops, not from the reload refill or a weapon change; throws; reloads; melee.
        CombatSender snd; CombatReading r; unsigned long long t = 1000;
        r.weapon = pistol; r.clip = 12; r.total = 40; snd.Update(t, r);
        for (int i = 0; i < 3; ++i) { t += 33; r.firing = true; r.clip = 11 - i; snd.Update(t, r); CHECK(snd.shots == 1); t += 300; r.firing = i < 2; snd.Update(t, r); CHECK(snd.shots == 0); }
        CHECK(snd.wire.fireSeq == 3 && snd.wire.throwSeq == 0);
        t += 33; r.reloading = true; snd.Update(t, r); CHECK(snd.reloaded && snd.wire.reloadSeq == 1 && (snd.wire.flags & kCombatReload));
        t += 33; r.clip = 12; snd.Update(t, r); CHECK(snd.shots == 0);      // refill while reloading
        t += 33; r.reloading = false; snd.Update(t, r); CHECK(snd.shots == 0 && snd.wire.reloadSeq == 1);
        t += 33; r.clip = 10; snd.Update(t, r); CHECK(snd.shots == 2 && snd.wire.fireSeq == 5);   // two shots between polls
        t += 33; r.weapon = rifle; r.clip = 4; snd.Update(t, r); CHECK(snd.shots == 0 && snd.wire.weapon == rifle && snd.wire.clip == 4);
        t += 33; r.clip = 9; snd.Update(t, r); CHECK(snd.shots == 0);       // clip up: a pickup, not a shot
        // A molotov: aimed (no clip), then thrown (player-is-firing? turns on); the in-hand weapon is unknown.
        t += 33; r.weapon = 0; r.clip = -1; r.firing = false; r.aimingThrowable = true; r.grenade = molotov; snd.Update(t, r);
        CHECK((snd.wire.flags & kCombatAimThrow) && snd.wire.grenade == molotov && snd.wire.clip == -1);
        t += 33; r.aimingThrowable = false; r.grenade = 0; snd.Update(t, r);   // the aim ends a poll before the throw shows
        t += 33; r.firing = true; snd.Update(t, r); CHECK(snd.threw && snd.wire.throwSeq == 1);
        t += 33; snd.Update(t, r); CHECK(!snd.threw);                       // held: once
        t += 2000; r.firing = false; snd.Update(t, r); t += 33; r.firing = true; snd.Update(t, r); CHECK(!snd.threw);   // long after: no throwable
        {   // With the throw hooks: the hook count, not the firing heuristic.
            CombatSender hk; hk.useThrowCount = true; hk.throwCount = 7; CombatReading q; hk.Update(1, q);
            q.firing = true; q.aimingThrowable = true; hk.Update(40, q); CHECK(!hk.threw && hk.wire.throwSeq == 0);
            hk.throwCount = 8; hk.Update(80, q); CHECK(hk.threw && hk.wire.throwSeq == 1);
            hk.Update(120, q); CHECK(!hk.threw);
        }
        t += 33; r.firing = false; r.state = kStateMelee; snd.Update(t, r); CHECK(snd.swung && snd.wire.meleeSeq == 1 && (snd.wire.flags & kCombatMelee));
        t += 33; snd.Update(t, r); CHECK(!snd.swung);
    }
    {   // Wire with loss onto the clone: a fight of shots, a reload, a switch, a throw and a holster.
        CombatSender snd; CombatReplay rep; CombatReading me, her;
        me.weapon = pistol; me.clip = 8;
        her.weapon = 0; her.clip = -1;
        PlayerState got; bool have = false;
        int presses = 0, reloads = 0, draws = 0, holsters = 0, throws = 0, lostPackets = 0;
        unsigned long long lastPressAt = 0, minGap = ~0ull, firstShotAt = 0, firstPressAt = 0;
        bool prevTrig = false;
        unsigned seed = 12345;
        for (unsigned long long t = 1000; t < 12000; t += 16) {
            // Partner script (their own game); at(x): the tick that crosses x ms.
            auto at = [t](unsigned long long x) { return t >= x && t < x + 16; };
            if (at(2000) || at(2300) || at(2600) || at(2900)) { --me.clip; if (!firstShotAt) firstShotAt = t; }   // 4 shots, 0.3 s apart
            me.aiming = t >= 1800 && t < 3500;
            if (at(4000)) me.reloading = true;
            if (at(5600)) { me.reloading = false; me.clip = 8; }
            if (at(6000)) { me.weapon = rifle; me.clip = 4; }
            if (at(7000)) { me.weapon = 0; me.clip = -1; me.aimingThrowable = true; me.grenade = molotov; }
            if (at(7800)) { me.aimingThrowable = false; me.grenade = 0; me.firing = true; }
            if (at(8200)) me.firing = false;
            // Sender polls every 32 ms (every other 16 ms tick), sends every tick; ~25 % of datagrams lost.
            bool even = (t / 16) % 2 == 0;
            if (even) snd.Update(t, me);
            PlayerState s; s.combat = snd.wire;
            Writer w; Write(w, s);
            seed = seed * 1103515245u + 12345u;
            if ((seed >> 16) % 4 == 0) ++lostPackets;
            else { Reader r(w.data().data(), w.data().size()); CHECK(Read(r, got)); have = true; }
            if (!have || even) continue;
            // The clone: draws land at once, her clip follows setClip, an RT press fires one round.
            CombatActions a = rep.Update(t, got.combat, her, true);
            if (a.draw) { ++draws; her.weapon = a.draw; her.clip = 0; }
            if (a.holster) { ++holsters; her.weapon = 0; her.clip = -1; }
            if (a.setClip >= 0) her.clip = a.setClip;
            if (a.reload) ++reloads;
            bool trig = a.triggerUntil > t;
            if (trig && !prevTrig) {
                if (her.clip > 0) { ++presses; --her.clip; } else if (her.clip < 0) ++throws;
                if (!firstPressAt) firstPressAt = t;
                if (lastPressAt) minGap = (std::min)(minGap, t - lastPressAt);
                lastPressAt = t;
            }
            prevTrig = trig;
        }
        CHECK(lostPackets > 50);
        CHECK(presses == 4);                       // every shot, none twice, through the loss
        CHECK(firstPressAt && firstPressAt - firstShotAt <= 300);   // the owner's 0.3 s
        CHECK(minGap >= 100);                      // released between presses (semi-automatic)
        CHECK(reloads == 1 && throws == 1 && holsters == 1);
        CHECK(draws == 2);                         // the pistol, then the rifle
    }
    {   // a position on a moving object: the object's place and turn (a quarter turn to the left), then our own
        Vec3 w = ToWorld({10, 0, 5}, {0, 0.70710678f, 0, 0.70710678f}, {1, 2, 0});
        CHECK(std::fabs(w.x - 10) < 1e-4f && std::fabs(w.y - 2) < 1e-4f && std::fabs(w.z - 4) < 1e-4f);
        w = ToWorld({10, 0, 5}, {0, 0, 0, 0}, {1, 2, 3}); CHECK(w.x == 1 && w.y == 2 && w.z == 3);   // no object
    }
    {   // Stale news: nothing held; what happened meanwhile does not replay when news comes back.
        CombatReplay rep; CombatWire p; CombatReading her; her.weapon = pistol; her.clip = 5;
        p.weapon = pistol; p.clip = 5; p.flags = kCombatAim;
        CombatActions a = rep.Update(1000, p, her, true); CHECK(a.aim);
        p.fireSeq = 3; p.reloadSeq = 1;
        a = rep.Update(1100, p, her, false); CHECK(!a.aim && a.triggerUntil <= 1100 && !a.reload);
        a = rep.Update(1200, p, her, true); CHECK(a.triggerUntil <= 1200 && !a.reload && rep.PendingShots() == 0);
        // The first wire seen is the baseline: counts from before are history.
        CombatReplay fresh; CombatWire q; q.weapon = pistol; q.clip = 5; q.fireSeq = 40; q.reloadSeq = 7;
        a = fresh.Update(1000, q, her, true); CHECK(a.triggerUntil == 0 && !a.reload);
        q.fireSeq = 41; a = fresh.Update(1033, q, her, true); CHECK(a.triggerUntil > 1033);
        // Engine fire mode: a shot is a fire action, no RT.
        CombatReplay eng; eng.padFire = false; CombatWire e; e.weapon = pistol; e.clip = 5;
        eng.Update(1000, e, her, true); e.fireSeq = 1; a = eng.Update(1033, e, her, true); CHECK(a.fire == 1 && a.triggerUntil == 0);
        // No clip write while her replayed round is on its way (the mirror must not take it first).
        CombatReplay hold; CombatWire h; h.weapon = pistol; h.clip = 5; CombatReading hh; hh.weapon = pistol; hh.clip = 5;
        hold.Update(1000, h, hh, true); h.fireSeq = 1; h.clip = 4;
        a = hold.Update(1033, h, hh, true); CHECK(a.triggerUntil > 1033 && a.setClip < 0);
        a = hold.Update(1133, h, hh, true); CHECK(a.setClip < 0);
        a = hold.Update(1700, h, hh, true); CHECK(a.setClip == 4);          // she never fired: back in line with the partner
        // Her game put the idle weapon away before the partner's did: no redraw until the partner uses it again.
        CombatReplay idle; CombatWire iw; iw.weapon = pistol; iw.clip = 5; CombatReading ih; ih.weapon = 0; ih.clip = -1;
        a = idle.Update(1000, iw, ih, true); CHECK(a.draw == pistol);          // the partner holds it: drawn once
        ih.weapon = pistol; ih.clip = 5; a = idle.Update(1500, iw, ih, true); CHECK(!a.draw);
        ih.weapon = 0; ih.clip = -1; a = idle.Update(9600, iw, ih, true); CHECK(!a.draw && !a.holster);   // she put it away herself
        iw.flags = kCombatAim; a = idle.Update(12000, iw, ih, true); CHECK(a.draw == pistol);   // the partner aims again
        // Throwable selection follows the partner's aimed grenade once per change.
        CombatReplay g; CombatWire gw; gw.grenade = molotov; a = g.Update(1000, gw, her, true); CHECK(a.selectGrenade == molotov);
        a = g.Update(1033, gw, her, true); CHECK(a.selectGrenade == 0);
        // The partner left and joined again: their counts start at 0, and nothing happened.
        CombatReplay again; CombatWire old; old.weapon = pistol; old.clip = 5; old.fireSeq = 4; old.throwSeq = old.reloadSeq = 1; old.meleeSeq = 2;
        CombatReading ah; ah.weapon = pistol; ah.clip = 5; again.Update(1000, old, ah, true);
        CombatWire joined; joined.weapon = pistol; joined.clip = 5;
        a = again.Update(5000, joined, ah, true); CHECK(!a.triggerUntil && !a.meleeUntil && !a.reload && again.PendingShots() == 0);
        joined.reloadSeq = 1; a = again.Update(5033, joined, ah, true); CHECK(a.reload);   // their first real one counts
        // Enemies are alert: her game draws again what she put away for the partner. Asked once per change of theirs.
        CombatReplay tug; CombatWire none; CombatReading th; th.weapon = pistol; th.clip = 5;
        a = tug.Update(1000, none, th, true); CHECK(a.holster);
        a = tug.Update(2300, none, th, true); CHECK(a.holster);                // refused: asked again
        th.weapon = 0; th.clip = -1; a = tug.Update(2900, none, th, true); CHECK(!a.holster);
        th.weapon = pistol; th.clip = 5; for (unsigned long long t = 3300; t < 9000; t += 33) { a = tug.Update(t, none, th, true); CHECK(!a.holster); }
        none.weapon = pistol; none.clip = 5; tug.Update(9000, none, th, true); none = CombatWire{};
        a = tug.Update(10300, none, th, true); CHECK(a.holster);               // the partner put theirs away again
    }
}

static void TestCameraLocatorFor() {
    float l[8]; Vec3 her{-67.6f, -6.8f, -205.0f};
    for (float yaw : {0.f, 1.2f, -2.9f, 3.1f}) {
        CameraLocatorFor(her, yaw, l);
        float qy = l[5], qw = l[7];
        float back = std::atan2(2.f * (qw * qy), 1.f - 2.f * (qy * qy));   // YawFromQuat for a pure yaw
        CHECK(std::fabs(std::remainder(back - yaw, 6.2831853f)) < 1e-4f);
        float dx = her.x - l[0], dz = her.z - l[2];                      // the camera sits behind her, looking at her
        CHECK(std::fabs(std::remainder(std::atan2(dx, dz) - yaw, 6.2831853f)) < 1e-3f && l[1] > her.y && l[3] == 1.f);
    }
}

static void TestCloneSpotBroken() {
    Vec3 partner{-67.6f, -6.8f, -205.0f};
    CHECK(!CloneSpotBroken({-69.0f, -6.8f, -203.5f}, partner));       // 2 m behind: fine
    CHECK(CloneSpotBroken({0.2f, -0.3f, 0.1f}, partner));              // at the world origin (10-20 07:20)
    CHECK(SpotSane(partner));                                          // a real spot
    CHECK(!SpotSane({-55105.9f, 5.0e34f, 4.2e12f}));                    // sent mid-reload (10-21 07:31, crashed PC B)
    CHECK(!SpotSane({std::nanf(""), 0.f, 0.f}));
    CHECK(!SpotSane({0.f, INFINITY, 0.f}));
    CHECK(CloneSpotBroken({-67.6f, -290.0f, -205.0f}, partner));      // falling out of the world
    CHECK(NearOrigin({0, 0, 0}) && !NearOrigin(partner));
}

static void TestYawLead() {
    YawLead y; unsigned long long t = 0; float yaw = 3.0f;
    // A camera turning at 2 rad/s, sampled every 100 ms: the prediction leads the last sample.
    // Packets come every ~33 ms and repeat the yaw between samples (the rate must not triple).
    for (int i = 0; i < 10; ++i) { for (int k = 0; k < 3; ++k) y.Add(t + 33 * k, yaw); t += 100; yaw = std::remainder(yaw + 0.2f, 6.2831853f); }
    t -= 100; yaw = std::remainder(yaw - 0.2f, 6.2831853f);
    float p = y.Predict(t);
    float lead = std::remainder(p - yaw, 6.2831853f);
    CHECK(lead > 0.2f && lead < 0.35f);                    // ~2 rad/s x 0.15 s, across the +-pi wrap
    // The camera stops: within 250 ms the prediction falls back to the last yaw (no overshoot).
    for (int i = 0; i < 4; ++i) { t += 100; y.Add(t, yaw); }
    CHECK(std::fabs(std::remainder(y.Predict(t) - yaw, 6.2831853f)) < 1e-3f);
    // A turn the other way leads the other way.
    YawLead z; unsigned long long u = 0; float w = 0;
    for (int i = 0; i < 6; ++i) { z.Add(u, w); u += 100; w -= 0.1f; }
    CHECK(std::remainder(z.Predict(u - 100) - (w + 0.1f), 6.2831853f) < -0.1f);
}

static void TestJumpFromState() {
    auto fnv = [](const char* n) { uint64_t h = 0xCBF29CE484222325ull; for (; *n; ++n) { h ^= static_cast<uint8_t>(*n); h *= 0x100000001B3ull; } return h; };
    CHECK(fnv("Jump") == kStateJump && fnv("Fall") == kStateFall && fnv("Move") == kStateMove && fnv("Edge") == kStateEdge);
    JumpFromState j; int edges = 0; bool prev = false;
    // Move, Jump (0.5 s), Fall, Move, a ladder climb, Move, Jump again.
    for (unsigned long long t = 0; t < 4000; t += 16) {
        uint64_t s = t < 500 ? kStateMove : t < 1000 ? kStateJump : t < 1300 ? kStateFall : t < 2000 ? kStateMove
                   : t < 2800 ? kStateLadder : t < 3500 ? kStateMove : kStateJump;
        bool f = j.Update(t, s);
        if (f && !prev) ++edges;
        CHECK(!f || (t >= 500 && t < 820) || t >= 3500);
        prev = f;
    }
    CHECK(edges == 2);
}

static void TestFaceForceParse() {
    // Default and the owner-tested fix (10-20): stored, no globals.
    CHECK(ParseFaceForce("").force && ParseFaceForce("").stored);
    CHECK(ParseFaceForce(" Stored ").stored);
    for (const char* on : {"globals", "on", "true", "1", "GLOBALS"}) { auto m = ParseFaceForce(on); CHECK(m.force && !m.stored); }
    for (const char* off : {"off", "false", "0", "no", "OFF"}) { auto m = ParseFaceForce(off); CHECK(!m.force && !m.stored); }
}

static void TestPickupClass() {
    PickupPolicy p;
    CHECK(std::string(p.Class("item-pickup-ammo-pistol-1230")) == "loot (shared in mixed)");
    CHECK(std::string(p.Class("obj-col-journal-12")) == "collectible (per player)");
    CHECK(std::string(p.Class("obj-the-door-key")) == "story item (always shared)");
}

static void TestPickupPolicy() {
    // Real pickup names from world-watchtower.psarc (pak68/*-ingame.pak).
    const char* loot[] = {"item-pickup-ammo-pistol-1230", "item-pickup-alcohol-small-96", "item-pickup-explosive-large-39",
                          "item-pickup-parts-medium-196", "item-pickup-supplements-small-371", "item-pickup-ammo-rifle-1248"};
    const char* collect[] = {"coll-wat-approach-tower-letter", "obj-col-the-soldier-note-1", "card-ai", "int-wat-shambler-journal-1",
                             "wat-freeway-under-bridge-execution-note",
                             // Seattle levels (world-seattle-arrival / world-theater, 2026-10-20)
                             "collect-sea-hub-generator-note-1", "collectible-sea-isaac-letter-1", "collectible-sea-horse-fedra-census-1",
                             "coll-manual-stealth", "collectible-sea-horse-pet-store-key-1"};
    const char* story[] = {"obj-the-radio-door-key-1", "the-auditorium-keys", "obj-the-seattle-map-2", "sea-hub-pet-store-key", "ss-sea-horse-pet-key"};
    PickupPolicy p;
    for (auto n : loot) CHECK(!p.Despawn(n));                  // log: never remove
    p.rule = LootRule::Shared;
    for (auto n : loot) CHECK(p.Despawn(n));
    for (auto n : collect) CHECK(p.Despawn(n));
    p.rule = LootRule::PerPlayer;
    for (auto n : loot) CHECK(!p.Despawn(n));
    for (auto n : collect) CHECK(!p.Despawn(n));
    for (auto n : story) CHECK(p.Despawn(n));                  // story items and keys always shared
    p.rule = LootRule::Mixed;
    for (auto n : loot) CHECK(p.Despawn(n));
    for (auto n : collect) CHECK(!p.Despawn(n));
    for (auto n : story) CHECK(p.Despawn(n));
    CHECK(PickupPolicy::Parse("mixed") == LootRule::Mixed && PickupPolicy::Parse("x") == LootRule::Log);
    CHECK(PickupPolicy::Split(" a-, b ,c").size() == 3);
    uint64_t sid = 0; std::string name;
    CHECK(ReadPickupArgs(PickupArgs(0x1122334455667788ull, "item-pickup-rag-4"), sid, name));
    CHECK(sid == 0x1122334455667788ull && name == "item-pickup-rag-4");
}

// Alerts: one report per real alert, even when the other side never takes it.
static void TestAlertLatch() {
    struct Sample { float t; bool here, host; };
    auto stream = [](float until, auto fn) { std::vector<Sample> v; for (float t = 0; t < until; t += 0.1f) v.push_back(fn(t)); return v; };
    auto oldRule = [](const std::vector<Sample>& v) {   // level-based, 5 s throttle (before 2026-10-19)
        int reports = 0; float last = -100.f;
        for (auto& s : v) if (s.here != s.host && s.t - last > 5.f) { last = s.t; if (!s.host) ++reports; }
        return reports;
    };
    auto newRule = [](const std::vector<Sample>& v, int& hunts) {
        AlertLatch l; int reports = 0; hunts = 0;
        for (auto& s : v) {
            auto a = l.Update(42, s.here, s.host);
            if (a == AlertLatch::Act::ReportToHost) ++reports;
            if (a == AlertLatch::Act::HuntHostBody) ++hunts;
        }
        return reports;
    };
    int hunts = 0;
    // A: spotted at 2 s, the host never takes it (30 s)
    auto a = stream(30, [](float t) { return Sample{t, t >= 2, false}; });
    std::printf("  alerts A (host never takes it): old %d reports, new %d\n", oldRule(a), newRule(a, hunts));
    CHECK(oldRule(a) >= 5);
    CHECK(newRule(a, hunts) == 1);
    // B: combat here 2-15 s, out of combat, spotted again at 20 s; the host joins at 4-15 s
    auto b = stream(30, [](float t) { bool here = (t >= 2 && t < 15) || t >= 20; return Sample{t, here, t >= 4 && t < 15}; });
    CHECK(newRule(b, hunts) == 2);
    CHECK(hunts == 0);
    // C: the host alerts at 5-12 s; the partner's enemy never enters combat
    auto c = stream(20, [](float t) { return Sample{t, false, t >= 5 && t < 12}; });
    CHECK(newRule(c, hunts) == 0);
    CHECK(hunts == 1);
}

static void TestCloneCatchUp() {
    auto run = [](bool pull) {
        float px = 0, pz = 0, cx = 0, cz = 0, worst = 0, last = 0;
        const float dt = 1.f / 30.f, speed = 1.5f;   // a walk, m/s, at full stick
        for (int i = 0; i < 30 * 10; ++i) {          // 10 s, a turn at 5 s
            float wx = i < 150 ? 0.f : 1.f, wz = i < 150 ? 1.f : 0.f;
            px += wx * speed * dt; pz += wz * speed * dt;
            float sx = wx, sz = wz;
            bool sprint = pull && CloneCatchUp(wx, wz, px - cx, pz - cz, 0.5f, 0.3f, sx, sz);
            float v = 0.8f * speed * (sprint ? 1.6f : 1.f);   // her walk is 20 % slow; sprint is 1.6x
            cx += sx * v * dt; cz += sz * v * dt;
            last = std::sqrt((px - cx) * (px - cx) + (pz - cz) * (pz - cz));
            if (i > 60 && last > worst) worst = last;
        }
        return std::make_pair(worst, last);
    };
    auto off = run(false), on = run(true);
    std::printf("  catch-up: lag without %.2f m (end %.2f), with %.2f m (end %.2f)\n", off.first, off.second, on.first, on.second);
    CHECK(off.second > 2.f);
    CHECK(on.first < 2.f);
    CHECK(on.second < off.second / 2);
    float ox, oz; CloneCatchUp(0, 0, 0.1f, 0.1f, 0.5f, 0.3f, ox, oz);
    CHECK(ox == 0 && oz == 0);   // inside the deadzone: no pull
}

static void TestRelaySession() {
    Relay relay;
    CHECK(relay.Start(TP(47960), "correct-horse", 300));
    Session host, client, stranger;
    bool welcomed = false, strangerWelcomed = false, gotState = false, gotTeleport = false;
    Session::Callbacks hcb;
    hcb.onPlayerState = [&](uint8_t slot, const PlayerState& s) { if (slot == 1 && s.pos.x == 7) gotState = true; };
    hcb.onTeleportRequest = [&](uint8_t slot) { TeleportTo t; t.pos = {1, 2, 3}; host.SendTeleportTo(slot, t); };
    host.setCallbacks(hcb);
    Session::Callbacks ccb;
    ccb.onWelcome = [&](const Welcome& w) { welcomed = w.slot == 1; };
    ccb.onTeleportTo = [&](const TeleportTo& t) { gotTeleport = t.pos.y == 2; };
    client.setCallbacks(ccb);
    Session::Callbacks scb;
    scb.onWelcome = [&](const Welcome&) { strangerWelcomed = true; };
    stranger.setCallbacks(scb);

    CHECK(host.StartHostViaRelay("relay-test", "127.0.0.1", TP(47960), 3, "correct-horse"));
    Hello h; h.playerName = "p2";
    client.SetRelaySecret("correct-horse");
    CHECK(client.StartClient("127.0.0.1", TP(47960), h));
    stranger.SetRelaySecret("wrong-secret");
    CHECK(stranger.StartClient("127.0.0.1", TP(47960), h));
    bool requested = false;
    for (int i = 0; i < 600 && !(gotState && gotTeleport); ++i) {
        relay.Poll(); host.Poll(); client.Poll(); stranger.Poll();
        if (client.connected()) {
            PlayerState s; s.pos = {7, 0, 0};
            client.SendPlayerState(s);
            if (!requested) { client.SendTeleportRequest(); requested = true; }
        }
        SleepMs(5);
    }
    CHECK(host.relayRegistered());
    CHECK(welcomed);
    CHECK(gotState);
    CHECK(gotTeleport);
    CHECK(!strangerWelcomed);
    CHECK(host.peerCount() == 1);
    CHECK(relay.stats().droppedSecret > 0);

    uint64_t over = relay.stats().droppedOversize;
    CHECK(RelayTestSend(TP(47960), std::vector<uint8_t>(kRelayMaxFrame + 100, 0x43)));
    for (int i = 0; i < 20; ++i) { relay.Poll(); SleepMs(2); }
    CHECK(relay.stats().droppedOversize == over + 1);
    host.Stop(); client.Stop(); stranger.Stop(); relay.Stop();

    Relay slow;   // rate limit: 20 packets/s per sender, burst 40
    CHECK(slow.Start(TP(47961), "correct-horse", 20));
    CHECK(RelayTestSend(TP(47961), RelaySecretFrame(kRelayJoin, "correct-horse"), 200));
    for (int i = 0; i < 50; ++i) { slow.Poll(); SleepMs(2); }
    CHECK(slow.stats().droppedRate >= 100);
    CHECK(slow.partners() == 1);
    slow.Stop();
}

static void TestDowned() {
    // Two players, 16 ms rounds, each one's state arriving at the other in the next round.
    Downed a, b; DownWire wa, wb; int ha = 100, hb = 100; float dist = 1.f; bool hold = false; uint64_t t = 1000; DownOut oa, ob;
    auto run = [&](int ms) {
        for (int i = 0; i < ms; i += 16) {
            t += 16;
            DownIn ia; ia.now = t; ia.usable = true; ia.health = ha; ia.partner = wb; ia.distance = dist;
            DownIn ib = ia; ib.health = hb; ib.partner = wa; ib.held = hold;
            oa = a.Tick(ia); ob = b.Tick(ib); wa = a.Wire(); wb = b.Wire();
            if (oa.health) ha = oa.health;
            if (ob.health) hb = ob.health;
        }
    };
    DownIn alone; alone.now = 1; alone.usable = true; alone.health = 1;
    CHECK(!Downed().Tick(alone).guard && !Downed().Tick(alone).down);   // no partner, or one with an older version: dies as always
    run(100); CHECK(oa.guard && ob.guard && !oa.down);
    ha = 1; run(16); CHECK(oa.down && ha == Downed::kDownHealth);
    run(100); CHECK(!ob.guard && !ob.text.empty());                     // the one left standing can die
    float before = wa.left; run(2000); ha -= 20; run(32); CHECK(wa.left <= before - 7 && ha == 50);   // 2 s and a hit worth 6 s
    dist = 5.f; hold = true; run(6000); CHECK(oa.down && !ob.helping);  // too far
    dist = 1.f; uint8_t left = wa.left; run(4000); CHECK(ob.helping && wa.left >= left - 1);   // time stands still
    hb -= 10; run(32); CHECK(!ob.helping); run(6000); CHECK(oa.down);  // a hit breaks it off until the key is pressed again
    hold = false; run(32); hold = true; run(5200);
    CHECK(!oa.down && ha == Downed::kUpHealth && !ob.helping && !wa.down); run(3100); CHECK(!oa.rise && oa.guard && ob.guard && wb.raised == 0);
    hold = false; ha = 0; run(16); CHECK(oa.down); run(16); CHECK(wa.left <= 23 && wa.count == 2);   // the second time is shorter
    run(24000); CHECK(oa.die && !oa.guard);
    a.Reset(); ha = 100; run(100); CHECK(!oa.die && oa.guard);
    ha = 1; run(48); hb = 1; CHECK(oa.down && !ob.guard);               // the other one down as well: the game's own death there
    b.Reset(); wb = b.Wire(); wb.down = true; wb.count = 9; DownIn i; i.now = t += 16; i.usable = true; i.health = 50; i.partner = wb; CHECK(a.Tick(i).die);
    PlayerState s; s.down = {true, true, false, 7, 21, 3}; Writer w; Write(w, s); Reader r(w.data().data(), w.data().size()); PlayerState got;
    CHECK(Read(r, got) && got.down.known && got.down.down && !got.down.helping && got.down.count == 7 && got.down.left == 21 && got.down.raised == 3);
    auto old = w.data(); old.resize(old.size() - 4); Reader ro(old.data(), old.size()); CHECK(Read(ro, got) && !got.down.known);
    CHECK(OriginGlitch({1166, -12, 61}, {0, -1, 0}) && !OriginGlitch({10, 0, 5}, {0, 0, 0}) && !OriginGlitch({1166, -12, 61}, {1160, -12, 60}));
}

static void TestLossySession() {
    // Backlog #3 (10-20): host <- lossy proxy (25 % drop, 15 % held 40 ms so later packets overtake)
    // <- client, on loopback. The handshake must get through, reliable events must arrive exactly
    // once, player states must keep flowing and never go backwards, and a 2 s blackout (under the
    // 10 s peer timeout) must not drop the partner.
    LossyProxy proxy;
    CHECK(proxy.Start(TP(47981), "127.0.0.1", TP(47980), 25, 15, 40, 7));
    Session host, client;
    bool welcomed = false;
    int statesGot = 0, backwards = 0; uint32_t lastTick = 0; bool any = false;
    std::map<uint32_t, int> events;
    Session::Callbacks hcb;
    hcb.onPlayerState = [&](uint8_t, const PlayerState& s) { if (any && s.tick < lastTick) ++backwards; lastTick = s.tick; any = true; ++statesGot; };
    hcb.onWorldEvent = [&](uint8_t, const WorldEvent& e) { ++events[e.eventId]; };
    host.setCallbacks(hcb);
    Session::Callbacks ccb;
    ccb.onWelcome = [&](const Welcome&) { welcomed = true; };
    client.setCallbacks(ccb);
    CHECK(host.StartHost("lossy", TP(47980), 2, false));
    Hello h; h.playerName = "p2";
    CHECK(client.StartClient("127.0.0.1", TP(47981), h));
    uint32_t tick = 1; int sentStates = 0, sentEvents = 0;
    auto run = [&](int ms, bool send) {
        for (uint64_t end = NowMs() + ms; NowMs() < end;) {
            proxy.Poll(); host.Poll(); proxy.Poll(); client.Poll();
            if (send && client.connected()) {
                PlayerState s; s.tick = tick++; client.SendPlayerState(s); ++sentStates;
                if (sentEvents < 40 && tick % 7 == 0) { WorldEvent e; e.eventId = 1000 + sentEvents++; client.SendWorldEvent(e); }
            }
            SleepMs(5);
        }
    };
    run(4000, true);
    CHECK(welcomed);
    CHECK(host.peerCount() == 1);
    int beforeBlackout = statesGot;
    CHECK(statesGot > sentStates / 3);          // ~75 % of states arrive; at least a third
    proxy.SetBlackout(true); run(2000, true); proxy.SetBlackout(false);
    run(3000, true);
    run(1500, false);                            // let resends finish
    CHECK(host.peerCount() == 1 && client.connected());
    CHECK(statesGot > beforeBlackout + 50);      // states flow again after the blackout
    CHECK(backwards == 0);                       // reordered stale states were not delivered
    CHECK(host.staleStatesDropped() > 0);        // and some were reordered (the filter was exercised)
    int once = 0; for (auto& [id, n] : events) once += n == 1;
    CHECK(sentEvents == 40 && static_cast<int>(events.size()) == 40 && once == 40);
    std::printf("  lossy link: %d/%d states (%llu stale dropped), %zu/40 events once, proxy dropped %llu delayed %llu\n",
                statesGot, sentStates, static_cast<unsigned long long>(host.staleStatesDropped()), events.size(),
                static_cast<unsigned long long>(proxy.stats().dropped), static_cast<unsigned long long>(proxy.stats().delayed));
    host.Stop(); client.Stop(); proxy.Stop();
}

static void TestSimPlayer() {
    SimAction a;
    CHECK(ParseSimAction("1.5", "crouch", a) && a.at == 1500 && a.a == 1);
    CHECK(ParseSimAction("0", "weapon=0x226cdcf298320a8c", a) && a.id == 0x226cdcf298320a8cull);
    CHECK(ParseSimAction("0", "weapon=none", a) && a.id == 0);
    CHECK(ParseSimAction("0", "throw=molotov", a) && a.id == CombatFnv("molotov"));
    CHECK(ParseSimAction("0", "look=1.5:-0.25", a) && a.a == 1.5f && a.b == -0.25f);
    for (const char* bad : {"", "crouc", "crouch=1", "weapon", "weapon=", "weapon=0x", "weapon=0xzz", "throw=none", "clip=-1", "clip=x", "health=101", "look=1", "pad=20"})
        CHECK(!ParseSimAction("0", bad, a));
    CHECK(!ParseSimAction("-1", "crouch", a) && !ParseSimAction("x", "crouch", a) && !ParseSimAction("nan", "crouch", a));

    // One script through a real session, both ways round: every field has to arrive as it was sent, and the mod's own
    // receiver has to turn it into the same actions on the clone.
    for (bool fromHost : {false, true}) {
        Session host, client; PlayerState got; bool any = false;
        Session::Callbacks cb; cb.onPlayerState = [&](uint8_t, const PlayerState& p) { got = p; any = true; };
        (fromHost ? client : host).setCallbacks(cb);
        const uint16_t port = TP(static_cast<uint16_t>(fromHost ? 47931 : 47930));
        CHECK(host.StartHost("sim", port, 2)); CHECK(client.StartClient("127.0.0.1", port, Hello{"sim", CharacterId::Dina}));
        for (int i = 0; i < 300 && !client.connected(); ++i) { host.Poll(); client.Poll(); std::this_thread::sleep_for(std::chrono::milliseconds(5)); }
        CHECK(client.connected());
        Session& tx = fromHost ? host : client;

        SimPlayer sim; PlayerState me; me.character = CharacterId::Dina;
        auto at = [&](const char* s, const char* what) { SimAction x; CHECK(ParseSimAction(s, what, x)); sim.Add(x); };
        at("3", "fire"); at("1", "weapon=0x226cdcf298320a8c"); at("2", "aim"); at("0.2", "crouch"); at("0.5", "fire");   // any order
        at("5", "reload"); at("5.5", "fire"); at("8", "aim-off"); at("8.5", "melee"); at("10", "throw=molotov"); at("12", "jump");
        at("13", "prone"); at("14", "stand"); at("15", "health=0"); at("15.5", "fire");
        CombatReplay replay; CombatReading clone; clone.weapon = 0x226cdcf298320a8cull; clone.clip = 6;
        int fired = 0, reloads = 0, refused = 0, missing = 0, wrong = 0; bool aimed = false, crouched = false, proned = false, jumped = false, molotov = false, stillAiming = false, stick = false, stopped = false;
        for (unsigned long long now = 0; now <= 16000; now += 50) {
            const float d = now < 4000 ? now * 0.0015f : 6.f;   // 1.5 m/s along x, then still
            me.pos = {d, 2, 3}; me.yaw = 1.57f;
            for (const auto& l : sim.Update(now, me)) if (l.find("refused") != std::string::npos) ++refused;
            any = false; tx.SendPlayerState(me);
            for (int i = 0; i < 200 && !any; ++i) { host.Poll(); client.Poll(); if (!any) std::this_thread::sleep_for(std::chrono::milliseconds(1)); }
            if (!any) { ++missing; continue; }
            Writer w1, w2; Write(w1, me); Write(w2, got);
            if (w1.data() != w2.data()) ++wrong;
            CombatActions act = replay.Update(now + 1, got.combat, clone, true);
            if (act.triggerUntil == now + 1 + 70 && now < 9000) ++fired;
            if (act.reload) ++reloads;
            if (now == 2500) aimed = act.aim && (got.flags & 1) && got.state == kStateGunMove && (got.padHeld & kPadLT);
            if (now == 1500) { crouched = got.stance == 1; stick = (got.flags & kMoving) && std::fabs(got.moveX - 0.5f) < 0.01f && got.moveZ == 0; }
            if (now == 4500) stopped = !(got.flags & kMoving) && got.moveX == 0 && got.combat.clip == 5;
            if (now == 10300) molotov = got.combat.grenade == CombatFnv("molotov") && (got.combat.flags & kCombatAimThrow) && got.throws == 0;
            if (now == 10800) stillAiming = got.throws == 1 && got.combat.throwSeq == 1 && (got.combat.flags & kCombatAim);
            if (now == 12100) jumped = (got.flags & kJumped) && got.state == kStateJump;
            if (now == 13500) proned = got.stance == 2;
        }
        CHECK(missing == 0); CHECK(wrong == 0);
        CHECK(aimed); CHECK(crouched); CHECK(stick); CHECK(stopped); CHECK(molotov); CHECK(stillAiming); CHECK(jumped); CHECK(proned);
        CHECK(fired == 1); CHECK(reloads == 1);
        CHECK(refused == 3);   // unarmed, while reloading, dead
        CHECK(got.combat.fireSeq == 1 && got.combat.reloadSeq == 1 && got.combat.meleeSeq == 1 && got.combat.throwSeq == 1 && got.throws == 1 && got.shots == 1);
        CHECK(got.combat.clip == 6 && got.stance == 0 && got.health == 0 && (got.flags & 8) && sim.Done());
    }
    {   // Neither a drift below the moving speed nor a teleport is motion: no stick, no velocity.
        SimPlayer sim; PlayerState me;
        for (unsigned long long now = 0; now <= 1000; now += 50) { me.pos.x = now * 0.0003f; sim.Update(now, me); CHECK(me.moveX == 0 && me.vel.x == 0 && !(me.flags & kMoving)); }
        me.pos.x = 50; sim.Update(1100, me); CHECK(me.moveX == 0 && me.vel.x == 0 && !(me.flags & kMoving));
    }
    PlayerState x, y; CHECK(DescribeStateChange(x, y).empty());
    y.stance = 1; y.combat.fireSeq = 2; y.pos.x = 9; CHECK(DescribeStateChange(x, y) == " stance=1 fired=2");
}

static void TestLoopbackSession() {
    Session host, client;
    bool welcomed = false, gotState = false, gotTeleport = false, gotRequest = false;
    size_t gotEnemies = 0; bool gotDamage = false;
    bool gotCheckpoint = false, gotHostRestart = false, gotDeathAsk = false, gotPauseOnHost = false, gotPauseOnClient = false;
    Session::Callbacks hcb;
    hcb.onPlayerState = [&](uint8_t slot, const PlayerState& s) { gotState = slot == 1 && s.pos.x == 7; };
    hcb.onTeleportRequest = [&](uint8_t slot) {
        gotRequest = true;
        TeleportTo t; t.pos = {1, 2, 3};
        host.SendTeleportTo(slot, t);
    };
    hcb.onEnemyDamage = [&](uint8_t slot, const EnemyDamage& d) { gotDamage = slot == 1 && d.sid == 0xabcdef0123456789ull && d.amount == 12.5f; };
    hcb.onCheckpointRestart = [&](uint8_t slot, const RestartEvent& e) { gotDeathAsk = slot == 1 && e.reason == RestartReason::PartnerDied && e.seq == 3; };
    hcb.onPaused = [&](uint8_t slot, const PauseEvent& e) { gotPauseOnHost = slot == 1 && e.paused == 1; };
    host.setCallbacks(hcb);
    Session::Callbacks ccb;
    ccb.onWelcome = [&](const Welcome& w) { welcomed = w.slot == 1; };
    ccb.onTeleportTo = [&](const TeleportTo& t) { gotTeleport = t.pos.y == 2; };
    ccb.onEnemyStates = [&](const std::vector<EnemyState>& v) { for (auto& e : v) if (e.health == 40.f && (e.flags & kEnemyDead) == (e.sid & 1)) ++gotEnemies; };
    ccb.onCheckpointWritten = [&](const CheckpointEvent& e) { gotCheckpoint = e.seq == 7 && e.task == "wat-freeway-checkpoint"; };
    ccb.onCheckpointRestart = [&](uint8_t slot, const RestartEvent& e) { gotHostRestart = slot == 0 && e.reason == RestartReason::HostRestarted && e.seq == 2; };
    ccb.onPaused = [&](uint8_t slot, const PauseEvent& e) { gotPauseOnClient = slot == 0 && e.paused == 0; };
    client.setCallbacks(ccb);

    CHECK(host.StartHost("test", TP(47890), 2, false));
    Hello h; h.playerName = "p2";
    CHECK(client.StartClient("127.0.0.1", TP(47890), h));

    bool requested = false;
    for (int i = 0; i < 600 && !(gotState && gotTeleport); ++i) {
        host.Poll(); client.Poll();
        if (client.connected()) {
            PlayerState s; s.pos = {7, 0, 0};
            client.SendPlayerState(s);
            if (!requested) { client.SendTeleportRequest(); requested = true; }
        }
        SleepMs(5);
    }
    if (!(gotState && gotTeleport) || host.peerCount() != 1) std::printf("  debug: welcomed=%d connected=%d slot=%u hostPeers=%zu role=%d\n", welcomed, client.connected(), client.localSlot(), host.peerCount(), (int)client.role());
    CHECK(welcomed);
    CHECK(gotState);
    CHECK(gotRequest);
    CHECK(gotTeleport);
    CHECK(host.peerCount() == 1);

    // M6: 170 enemies go out in 3 packets; one damage report comes back.
    std::vector<EnemyState> enemies(170);
    for (size_t i = 0; i < enemies.size(); ++i) enemies[i] = {static_cast<uint64_t>(i), 40.f, static_cast<uint8_t>(i & 1)};
    host.SendEnemyStates(enemies);
    client.SendEnemyDamage({0xabcdef0123456789ull, 12.5f});
    for (int i = 0; i < 400 && !(gotEnemies >= 170 && gotDamage); ++i) { host.Poll(); client.Poll(); SleepMs(5); }
    CHECK(gotEnemies == 170);
    CHECK(gotDamage);

    // M7: checkpoint, restart both ways, pause both ways.
    host.SendCheckpointWritten({7, "wat-freeway-checkpoint"});
    host.SendCheckpointRestart({2, RestartReason::HostRestarted});
    host.SendPaused({0});
    client.SendCheckpointRestart({3, RestartReason::PartnerDied});
    client.SendPaused({1});
    for (int i = 0; i < 400 && !(gotCheckpoint && gotHostRestart && gotDeathAsk && gotPauseOnHost && gotPauseOnClient); ++i) { host.Poll(); client.Poll(); SleepMs(5); }
    CHECK(gotCheckpoint);
    CHECK(gotHostRestart);
    CHECK(gotDeathAsk);
    CHECK(gotPauseOnHost);
    CHECK(gotPauseOnClient);

    // The host restarts: the client rejoins on its own.
    host.Stop();
    welcomed = false;
    for (int i = 0; i < 50; ++i) { client.Poll(); SleepMs(5); }
    CHECK(!client.connected());
    CHECK(host.StartHost("test", TP(47890), 2, false));
    for (int i = 0; i < 600 && !client.connected(); ++i) { host.Poll(); client.Poll(); SleepMs(5); }
    CHECK(client.connected());
    CHECK(welcomed);

    // A third player is rejected when MaxPlayers = 2.
    Session extra; std::string why;
    Session::Callbacks ecb; ecb.onRejected = [&](const std::string& r) { why = r; };
    extra.setCallbacks(ecb);
    extra.StartClient("127.0.0.1", TP(47890), h);
    for (int i = 0; i < 600 && why.empty(); ++i) { host.Poll(); client.Poll(); extra.Poll(); SleepMs(5); }
    CHECK(!why.empty());
}

// Viewmodel transform (2026-10-20): seen from the eye, a point keeps its screen direction scaled by k
// (a narrower field of view) and comes s times closer; ScaleAbout keeps its centre fixed.
static void TestViewmodelTransform() {
    using namespace coop::vm;
    float c[3] = {1, 2, 3}, out[3];
    Apply(ScaleAbout(c, 0.3f), c, out);
    CHECK(std::fabs(out[0] - 1) < 1e-5f && std::fabs(out[1] - 2) < 1e-5f && std::fabs(out[2] - 3) < 1e-5f);
    // Camera at (5, 1.6, -2) looking along world -x, up +y, right = fwd x up... any orthonormal frame works.
    float eye[3] = {5, 1.6f, -2}, fwd[3] = {-1, 0, 0}, up[3] = {0, 1, 0}, right[3] = {0, 0, -1};
    float k = FovRatio(100.f, 70.f), s = 0.25f;
    CHECK(k > 1.6f && k < 1.8f);
    Mat34 a = ViewmodelTransform(eye, right, up, fwd, k, s);
    auto cam = [&](const float p[3], float o[3]) {
        float d[3] = {p[0] - eye[0], p[1] - eye[1], p[2] - eye[2]};
        o[0] = d[0] * right[0] + d[1] * right[1] + d[2] * right[2];
        o[1] = d[0] * up[0] + d[1] * up[1] + d[2] * up[2];
        o[2] = d[0] * fwd[0] + d[1] * fwd[1] + d[2] * fwd[2];
    };
    float p[3] = {4.4f, 1.3f, -1.75f}, q[3], pc[3], qc[3];   // a gun 0.6 m ahead, low right
    Apply(a, p, q); cam(p, pc); cam(q, qc);
    CHECK(std::fabs(qc[2] - s * pc[2]) < 1e-4f);                        // s times closer
    CHECK(std::fabs(qc[0] / qc[2] - k * pc[0] / pc[2]) < 1e-4f);       // screen x scaled by k
    CHECK(std::fabs(qc[1] / qc[2] - k * pc[1] / pc[2]) < 1e-4f);       // screen y scaled by k
    Apply(a, eye, out);
    CHECK(std::fabs(out[0] - eye[0]) < 1e-5f && std::fabs(out[1] - eye[1]) < 1e-5f && std::fabs(out[2] - eye[2]) < 1e-5f);
    // Composition: a skinning matrix moved by a, applied to a bind-space vertex, lands at a * (m * v).
    Mat34 m = {{0, -1, 0, 4.5f, 1, 0, 0, 1.2f, 0, 0, 1, -1.9f}};
    float v[3] = {0.1f, 0.05f, 0.2f}, mv[3], amv[3], mv2[3];
    Apply(m, v, mv); Apply(a, mv, amv); Apply(Mul(a, m), v, mv2);
    CHECK(std::fabs(amv[0] - mv2[0]) < 1e-5f && std::fabs(amv[1] - mv2[1]) < 1e-5f && std::fabs(amv[2] - mv2[2]) < 1e-5f);
    // Only the view direction matters: ViewmodelAlong equals ViewmodelTransform.
    Mat34 b = ViewmodelAlong(eye, fwd, k, s);
    for (int i = 0; i < 12; ++i) CHECK(std::fabs(a.m[i] - b.m[i]) < 1e-5f);
    // Object space: a world transform applied to object-space points through the locator.
    float lp[3] = {-67.6f, -6.8f, -205.f}, lq[4] = {0, std::sin(0.4f), 0, std::cos(0.4f)};
    Mat34 l = FromPosQuat(lp, lq), li = InverseRigid(l), back = Mul(li, l);
    for (int i = 0; i < 12; ++i) CHECK(std::fabs(back.m[i] - Identity34().m[i]) < 1e-5f);
    float vo[3] = {0.2f, 1.4f, 0.3f}, w1[3], w2[3], t1[3];
    Apply(InObjectSpace(a, l), vo, t1); Apply(l, t1, w1);   // object-space change, then to world
    Apply(l, vo, t1); Apply(a, t1, w2);                      // to world, then the world change
    CHECK(std::fabs(w1[0] - w2[0]) < 1e-4f && std::fabs(w1[1] - w2[1]) < 1e-4f && std::fabs(w1[2] - w2[2]) < 1e-4f);
    // The engine's row-vector 4x4 with scale: same point either way, and a true inverse.
    float r4[16] = {0.f, 0, -1.2f, 0,   0, 1.2f, 0, 0,   1.2f, 0, 0, 0,   -67.6f, -6.8f, -205.f, 1};
    Mat34 ls = FromRowVector4x4(r4), lsi = InverseAffine(ls), b2 = Mul(lsi, ls);
    float pr[3] = {0.3f, 1.1f, -0.2f}, rv[3], cv[3];
    for (int i = 0; i < 3; ++i) rv[i] = pr[0] * r4[0 + i] + pr[1] * r4[4 + i] + pr[2] * r4[8 + i] + r4[12 + i];   // row vector * 4x4
    Apply(ls, pr, cv);
    CHECK(std::fabs(rv[0] - cv[0]) < 1e-4f && std::fabs(rv[1] - cv[1]) < 1e-4f && std::fabs(rv[2] - cv[2]) < 1e-4f);
    for (int i = 0; i < 12; ++i) CHECK(std::fabs(b2.m[i] - Identity34().m[i]) < 1e-4f);
    Apply(InObjectSpaceAffine(a, ls), pr, t1); Apply(ls, t1, w1);
    Apply(ls, pr, t1); Apply(a, t1, w2);
    CHECK(std::fabs(w1[0] - w2[0]) < 1e-3f && std::fabs(w1[1] - w2[1]) < 1e-3f && std::fabs(w1[2] - w2[2]) < 1e-3f);
}

// Head-turn limit: the camera's yaw is held within the limit of the body's facing; pitch is kept.
static void TestClampYaw() {
    using namespace coop::vm;
    const float deg = 3.14159265f / 180.f;
    auto camQuat = [](float yaw, float pitch, float q[4]) {   // forward (cos p sin y, sin p, cos p cos y)
        float a = -pitch;   // about x: +z goes to (0, -sin a, cos a)
        float qy[4] = {0, std::sin(yaw / 2), 0, std::cos(yaw / 2)}, qx[4] = {std::sin(a / 2), 0, 0, std::cos(a / 2)};
        q[0] = qy[3] * qx[0] + qy[0] * qx[3] + qy[1] * qx[2] - qy[2] * qx[1];
        q[1] = qy[3] * qx[1] - qy[0] * qx[2] + qy[1] * qx[3] + qy[2] * qx[0];
        q[2] = qy[3] * qx[2] + qy[0] * qx[1] - qy[1] * qx[0] + qy[2] * qx[3];
        q[3] = qy[3] * qx[3] - qy[0] * qx[0] - qy[1] * qx[1] - qy[2] * qx[2];
    };
    auto pitchOf = [](const float q[4]) { return std::asin(2 * (q[1] * q[2] - q[3] * q[0])); };   // forward y
    float q[4];
    camQuat(10 * deg, 20 * deg, q);
    CHECK(std::fabs(YawOfQuat(q) - 10 * deg) < 1e-4f);
    CHECK(std::fabs(pitchOf(q) - 20 * deg) < 1e-4f);
    CHECK(ClampYaw(q, 0, 65 * deg) == 0);                                  // inside: untouched
    camQuat(150 * deg, -30 * deg, q);                                       // looking back over the right shoulder
    float t = ClampYaw(q, 40 * deg, 65 * deg);
    CHECK(std::fabs(t + 45 * deg) < 1e-3f);
    CHECK(std::fabs(YawOfQuat(q) - 105 * deg) < 1e-3f);                     // body 40 + 65
    CHECK(std::fabs(pitchOf(q) + 30 * deg) < 1e-3f);                        // pitch kept
    camQuat(-170 * deg, 0, q);                                              // across the +-180 seam
    ClampYaw(q, 170 * deg, 65 * deg);                                       // -170 is 20 deg from 170: inside
    CHECK(std::fabs(WrapPi(YawOfQuat(q) + 170 * deg)) < 1e-3f);
    camQuat(60 * deg, 0, q);
    ClampYaw(q, 170 * deg, 65 * deg);                                       // 110 deg off: to 170 - 65
    CHECK(std::fabs(YawOfQuat(q) - 105 * deg) < 1e-3f);
    float n = q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3];
    CHECK(std::fabs(n - 1) < 1e-4f);
}

// Smooth head lock: soft edge, no snap when it starts past the limit, eased release.
static void TestYawLimiter() {
    using namespace coop::vm;
    const float deg = 3.14159265f / 180.f, L = 65 * deg, m = 12 * deg;
    CHECK(SoftLimit(30 * deg, L, m) == 30 * deg);                                  // inside the knee: untouched
    float prev = 0;
    for (float d = 0; d < 180 * deg; d += 1 * deg) {                               // monotonic, below the limit
        float o = SoftLimit(d, L, m);
        CHECK(o >= prev - 1e-6f && o < L);
        prev = o;
    }
    CHECK(std::fabs(SoftLimit(-100 * deg, L, m) + SoftLimit(100 * deg, L, m)) < 1e-6f);
    YawLimiter y;
    CHECK(y.Step(100 * deg, false, L, 0.016f, 180 * deg, 300 * deg, m) == 100 * deg);   // unlocked: free
    float first = y.Step(100 * deg, true, L, 0.016f, 180 * deg, 300 * deg, m);          // lock starts 100 deg off
    CHECK(first > 90 * deg);                                                             // no snap to 65
    float o = first;
    for (int i = 0; i < 60; ++i) o = y.Step(100 * deg, true, L, 0.016f, 180 * deg, 300 * deg, m);
    CHECK(o < L && o > 55 * deg);                                                        // settled at the soft limit
    float r1 = y.Step(100 * deg, false, L, 0.016f, 180 * deg, 300 * deg, m);            // released
    CHECK(r1 < 75 * deg);                                                                // eases out, no jump to 100
    for (int i = 0; i < 60; ++i) r1 = y.Step(100 * deg, false, L, 0.016f, 180 * deg, 300 * deg, m);
    CHECK(std::fabs(r1 - 100 * deg) < 1e-5f);                                            // back to free
}

// Friendly fire (owner 10-21: PC B's molotov burned the clone of PC A's Ellie on PC B only).
static void TestCombatRules() {
    const CombatRules def;
    // On each PC: 0 = our player, 1 = the clone, -1 = an enemy or other non-player.
    CHECK(JudgeAttack(def, 1, 0) == AttackVerdict::DropCloneVictim);     // PC B: Dina's molotov at Ellie's clone
    CHECK(JudgeAttack(def, 1, -1) == AttackVerdict::DropCloneVictim);    // an enemy shoots the clone: her own PC owns her health
    CHECK(JudgeAttack(def, 0, 1) == AttackVerdict::DropFriendlyFire);    // PC A: the clone's molotov / bullet / melee at Ellie
    CHECK(JudgeAttack(def, -1, 1) == AttackVerdict::DropCloneAttacker);  // the clone hits an enemy: counted on her own PC
    CHECK(JudgeAttack(def, -1, 0) == AttackVerdict::Allow);              // our player hits an enemy
    CHECK(JudgeAttack(def, 0, -1) == AttackVerdict::Allow);              // an enemy hits our player
    CHECK(JudgeAttack(def, 0, 0) == AttackVerdict::Allow);               // our own molotov at our feet still hurts
    CHECK(JudgeAttack(def, -1, -1) == AttackVerdict::Allow);             // enemies among themselves
    CHECK(JudgeAttack(def, 1, 1) == AttackVerdict::DropCloneVictim);
    // No player 1 (clone mode off): nothing resolves to 1, nothing is dropped.
    for (int v : {-1, 0}) for (int a : {-1, 0}) CHECK(JudgeAttack(def, v, a) == AttackVerdict::Allow);
    // Switches.
    CombatRules ff; ff.friendlyFire = true;
    CHECK(JudgeAttack(ff, 0, 1) == AttackVerdict::Allow && JudgeAttack(ff, 1, 0) == AttackVerdict::DropCloneVictim);
    CombatRules takes; takes.cloneTakesDamage = true;
    CHECK(JudgeAttack(takes, 1, 0) == AttackVerdict::Allow && JudgeAttack(takes, 0, 1) == AttackVerdict::DropFriendlyFire);
    CombatRules deals; deals.cloneDealsDamage = true;
    CHECK(JudgeAttack(deals, -1, 1) == AttackVerdict::Allow && JudgeAttack(deals, 0, 1) == AttackVerdict::DropFriendlyFire);
    // The owner's molotov on both PCs: Dina (PC B's player 0) throws at Ellie. On PC B Ellie is the clone,
    // on PC A (once throws are mirrored) Dina is the clone. Neither PC lets a point of damage through.
    struct Pc { int ellie, dina; } pcA{0, 1}, pcB{1, 0};
    for (Pc pc : {pcA, pcB}) CHECK(JudgeAttack(def, pc.ellie, pc.dina) != AttackVerdict::Allow);
    // ... and Ellie can't hurt Dina either way round.
    for (Pc pc : {pcA, pcB}) CHECK(JudgeAttack(def, pc.dina, pc.ellie) != AttackVerdict::Allow);
}

// Enemy health stays the same on both PCs when each hit counts on the shooter's PC only. Host = PC A,
// partner = PC B. A partner hit is seen on PC B (health drop), reported to the host (EnemyDamage) and
// applied there; the host's hits apply on PC A and reach PC B in EnemyStates. Each shot also lands
// on the shooter's clone on the other PC; JudgeAttack decides whether that copy counts.
static void TestCombatEnemyConsistency() {
    auto run = [](const CombatRules& r) {
        float host = 100.f, partner = 100.f;
        struct Shot { bool byHost; float dmg; } shots[] = {{false, 30.f}, {true, 25.f}, {false, 20.f}};
        for (const auto& s : shots) {
            // On the shooter's PC the shooter is player 0; on the other PC the same shot comes from the clone.
            float& own = s.byHost ? host : partner;
            float& other = s.byHost ? partner : host;
            if (JudgeAttack(r, -1, 0) == AttackVerdict::Allow) own -= s.dmg;
            if (JudgeAttack(r, -1, 1) == AttackVerdict::Allow) other -= s.dmg;   // the clone's copy
            if (!s.byHost) host -= s.dmg;          // partner's report to the host
            partner = host;                        // EnemyStates: the host's value wins
        }
        return host;
    };
    CHECK(std::fabs(run(CombatRules{}) - 25.f) < 1e-3f);                       // 100 - 30 - 25 - 20
    CombatRules twice; twice.cloneDealsDamage = true;
    CHECK(run(twice) < 25.f - 1.f);                                           // without the drop hits count twice
}

static void TestAttackRing() {
    AttackRing<4> ring;
    AttackRecord a; a.type = 1;
    for (int i = 0; i < 6; ++i) { a.type = static_cast<uint32_t>(i); ring.Push(a); }
    CHECK(ring.dropped == 2);   // full at 4: the newest are dropped, never the hooks blocked
    AttackRecord o; int n = 0; uint32_t last = 99;
    while (ring.Pop(o)) { CHECK(n == 0 || o.type == last + 1); last = o.type; ++n; }
    CHECK(n == 4 && last == 3);
    ring.Push(a); CHECK(ring.Pop(o) && o.type == 5 && !ring.Pop(o));
    AttackRecord quiet; CHECK(!AttackWorthLogging(quiet));          // enemy on enemy, allowed
    quiet.victim = 0; CHECK(AttackWorthLogging(quiet));             // anything at our player
    AttackRecord drop; drop.verdict = AttackVerdict::DropCloneAttacker; CHECK(AttackWorthLogging(drop));
    CHECK(std::string(VerdictName(AttackVerdict::DropFriendlyFire)).find("friendly") != std::string::npos);
}

// Weapon actions on the clone (core/weaponsync.h), end to end through the wire: the sender's weapon, throw count
// and state go out in PlayerState every 50 ms; the receiver decides what to give her and what to press.
static void TestWeaponSync() {
    const uint64_t pistol = 0x1111, molotov = 0x2222, brick = 0x3333;
    // Equip: give/draw the partner's weapon until she holds it, every 1.5 s, at most 4 tries per id.
    WeaponEquip eq;
    CHECK(eq.Update(0, 0, 0) == 0);                       // unarmed partner: leave her be
    CHECK(eq.Update(100, pistol, 0) == pistol);           // first try at once
    CHECK(eq.Update(600, pistol, 0) == 0);                // too soon
    CHECK(eq.Update(1700, pistol, 0) == pistol);          // retry
    CHECK(eq.Update(2000, pistol, pistol) == 0);          // she holds it
    CHECK(eq.Update(2100, molotov, pistol) == molotov);   // the partner switched: at once
    int tries = 1;
    for (unsigned long long t = 2200; t < 20000; t += 100) if (eq.Update(t, molotov, pistol)) ++tries;
    CHECK(tries == WeaponEquip::kMaxTries);               // gives up on a weapon she can't take
    CHECK(eq.Update(20100, brick, pistol) == brick);      // a new id tries again
    CHECK(eq.Update(20200, 0, brick) == 0);

    // Presses over the wire: throws at 1 s and 3 s, a melee swing 5-5.6 s, a restart of their game at 8 s
    // (count back to 0), a throw after it at 9 s.
    struct Step { int fromMs; uint32_t throws; uint64_t state; uint64_t weapon; };
    const Step script[] = {{0, 7, 0, pistol}, {1000, 8, 0, molotov}, {3000, 9, 0, molotov}, {5000, 9, wstate::Melee, 0},
                           {5600, 9, 0, 0}, {8000, 0, 0, 0}, {9000, 1, 0, brick}};
    WeaponPress press;
    std::vector<int> rtOn, xOn;
    bool rtPrev = false, xPrev = false;
    for (int t = 0; t < 10000; t += 50) {
        PlayerState s;
        for (const auto& st : script) if (t >= st.fromMs) { s.throws = st.throws; s.state = st.state; s.weapon = st.weapon; }
        Writer w; Write(w, s);
        Reader r(w.data().data(), w.data().size());
        PlayerState got;
        CHECK(Read(r, got) && got.throws == s.throws && got.weapon == s.weapon && got.state == s.state);
        press.UpdateThrows(t, got.throws);
        press.UpdateState(t, got.state);
        for (int f = 0; f < 50; f += 16) {   // her drive reads the presses every frame
            uint64_t h = press.Held(t + f, 0);
            bool rt = (h & kPadRT) != 0, x = (h & kPadX) != 0;
            if (rt && !rtPrev) rtOn.push_back(t + f);
            if (x && !xPrev) xOn.push_back(t + f);
            rtPrev = rt; xPrev = x;
        }
    }
    CHECK(rtOn.size() == 3);   // the first count (7) and the restart only resync
    if (rtOn.size() == 3) CHECK(rtOn[0] == 1000 && rtOn[1] == 3000 && rtOn[2] == 9000);
    CHECK(xOn.size() == 1 && !xOn.empty() && xOn[0] == 5000);
    // No X while she is already swinging; RT is not gated.
    WeaponPress p2;
    p2.UpdateState(0, 0); p2.UpdateState(100, wstate::Melee);
    CHECK(p2.Held(150, wstate::Melee) == 0 && p2.Held(150, 0) == kPadX && p2.Held(300, 0) == 0);
    p2.UpdateThrows(0, 5); p2.UpdateThrows(400, 6);
    CHECK(p2.Held(450, wstate::Melee) == kPadRT && p2.Held(600, 0) == 0);
    // An older sender (no weapon tail) reads as unarmed with no throws.
    PlayerState old; old.state = 0x77;
    Writer w; Write(w, old);
    std::vector<uint8_t> cut(w.data().begin(), w.data().end() - 16);
    Reader r(cut.data(), cut.size());
    PlayerState got; got.weapon = 9; got.throws = 9;
    CHECK(Read(r, got) && got.state == 0x77 && got.weapon == 0 && got.throws == 0);
}

int main() {
    TestProtocolRoundTrip();
    TestShots();
    TestMoving();
    TestStickWorld();
    TestTeleportUnknownObjective();
    TestTeleportHold();
    TestTransitionGate();
    TestTeleportTarget();
    TestRoster();
    TestLoopbackSession();
    TestSimPlayer();
    TestRelaySession();
    TestCloneCatchUp();
    TestAlertLatch();
    TestThetaFromMotion();
    TestThetaCalibratorReplay();
    TestPickupPolicy();
    TestPickupClass();
    TestFaceForceParse();
    TestJumpFromState();
    TestYawLead();
    TestCloneSpotBroken();
    TestCameraLocatorFor();
    TestGestureSync();
    TestCombatSync();
    TestClockSync();
    TestLossySession();
    TestDowned();
    TestTraversalCopy();
    TestTraversalThreads();
    TestFreshHeld();
    TestYawWrap();
    TestSections();
    TestJumpDetector();
    TestThetaSettledGuard();
    TestArriveStick();
    TestCatchUpModes();
    TestViewmodelTransform();
    TestClampYaw();
    TestYawLimiter();
    TestCombatRules();
    TestCombatEnemyConsistency();
    TestAttackRing();
    TestWeaponSync();
    std::printf("%d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
