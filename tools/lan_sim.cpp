// Game-free LAN check. Run one copy as host and one as client, on one PC or two:
//   coop_lan_sim host
//   coop_lan_sim client            (finds the host by LAN broadcast)
//   coop_lan_sim client 192.168.1.20
//   coop_lan_sim walk <x> <y> <z> [addr]   client walking a 3 m circle around a
//                                          point, to drive the in-game puppet
// Everything a real player sends, on a schedule (any mode):
//   --at <s> <action>    stand crouch prone aim aim-off fire reload melee jump combat combat-off
//                        weapon=<name|0xid|none> clip=<rounds> throw=<name|0xid> health=<0-100>
//                        look=<yaw>:<pitch> gesture=<name|0xid|none> pad=0x<mask>
//                        help help-off (hold the pick-up key; needs --downed)
//   --downed             the simulated player can be knocked down (health=1) and pick the other one up
//   --show               print what changes in the states received
//   --seconds <n>        how long to run
//   --go <file>          every schedule above and below stands at 0 s until this file exists; once it is gone again,
//                        the simulated player says goodbye and ends
//   coop_lan_sim follow 127.0.0.1 --at 5 crouch --at 8 weapon=0x226cdcf298320a8c --at 10 aim --at 11 fire
// The client walks away from the host; once far enough it auto-holds teleport
// and should land back behind the host.
#include "core/roster.h"
#include "core/session.h"
#include "core/relay.h"
#include "core/teleport.h"
#include "sim_player.h"
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstdio>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <windows.h>

using namespace coop;

int main(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);   // keep the output when a test stops this program early
    std::string mode = argc > 1 ? argv[1] : "host";
    // walk x y z [addr]: a 3 m circle at 1.5 m/s. line x y z heading len speed [addr]: back
    // and forth along a straight line (heading in radians, x += sin, z += cos), 2 s stop at each end.
    // hostwalk / hostline: the same motion, but the sim is the host (tests the partner's side).
    // follow [addr]: client that stands 2 m behind the host for an hour (a stand-in partner for solo tests).
    // hostfollow: the same as host, 2 m behind the client.
    bool asHost = mode.rfind("host", 0) == 0 && mode.size() > 4;
    if (asHost) mode = mode.substr(4);
    bool line = mode == "line";
    bool walk = mode == "walk" || line;
    bool follow = mode == "follow";
    if (follow) mode = asHost ? "host" : "client";
    Vec3 origin;
    float heading = 0.f, lineLen = 8.f, lineSpeed = 1.5f;
    if (walk) {
        if (argc < (line ? 8 : 5)) { std::printf(line ? "line needs x y z heading len speed\n" : "walk needs x y z\n"); return 1; }
        origin = {static_cast<float>(std::atof(argv[2])), static_cast<float>(std::atof(argv[3])), static_cast<float>(std::atof(argv[4]))};
        if (line) { heading = static_cast<float>(std::atof(argv[5])); lineLen = static_cast<float>(std::atof(argv[6])); lineSpeed = static_cast<float>(std::atof(argv[7])); }
        mode = asHost ? "host" : "client";
    }
    const int addrArg = line ? 8 : walk ? 5 : 2;
    // M6 test options (after the address):
    //   --hit <spawner> <amount> <at s>      client: report damage to that enemy at time <at>
    //   --enemy <spawner> <health> <dead s>  host: send that enemy's state, dead from <dead s> on
    struct Hit { uint64_t sid; float amount; float at; bool sent = false; bool alert = false; bool spawned = false; };
    std::vector<Hit> hits;
    std::string enemyName; float enemyHp = 0, enemyDeadAt = 1e9f, combatFrom = 1e9f, combatTo = 1e9f;
    auto fnv = [](const std::string& n) { uint64_t h = 0xcbf29ce484222325ull; for (unsigned char c : n) { h ^= c; h *= 0x100000001b3ull; } return h; };
    for (int i = 1; i + 2 < argc; ++i) {   // --combat/--alert take 2 values, --hit/--enemy 3
        std::string a = argv[i];
        if (a == "--hit" && i + 3 < argc) hits.push_back({fnv(argv[i + 1]), static_cast<float>(std::atof(argv[i + 2])), static_cast<float>(std::atof(argv[i + 3]))});
        if (a == "--enemy" && i + 3 < argc) { enemyName = argv[i + 1]; enemyHp = static_cast<float>(std::atof(argv[i + 2])); enemyDeadAt = static_cast<float>(std::atof(argv[i + 3])); }
        // --combat <from s> <to s>: host flags the --enemy as in combat in that window
        if (a == "--combat") { combatFrom = static_cast<float>(std::atof(argv[i + 1])); combatTo = static_cast<float>(std::atof(argv[i + 2])); }
        // --alert <spawner> <at s>: client reports that enemy spotted it
        if (a == "--alert") hits.push_back({fnv(argv[i + 1]), 0.f, static_cast<float>(std::atof(argv[i + 2])), false, true});
        // --spawned <spawner> <at s>: client reports that enemy as alive only on its PC
        if (a == "--spawned") hits.push_back({fnv(argv[i + 1]), 0.f, static_cast<float>(std::atof(argv[i + 2])), false, false, true});
    }
    // M7: --restart <at s> <0 host restarted | 1 partner died>, --pause <from s> <to s>
    float restartAt = 1e9f, pauseFrom = 1e9f, pauseTo = 1e9f; int restartReason = 0; bool restartSent = false; int pauseSent = 0;
    for (int i = 1; i + 2 < argc; ++i) {
        std::string a = argv[i];
        if (a == "--restart") { restartAt = static_cast<float>(std::atof(argv[i + 1])); restartReason = std::atoi(argv[i + 2]); }
        if (a == "--pause") { pauseFrom = static_cast<float>(std::atof(argv[i + 1])); pauseTo = static_cast<float>(std::atof(argv[i + 2])); }
    }
    // --pausemode <1 any | 2 all>: as host, the pause setting the game must take over. Sent once after the join, like the mod does.
    int pauseMode = 1; bool modeSent = true;
    for (int i = 1; i + 1 < argc; ++i) if (std::string(argv[i]) == "--pausemode") { pauseMode = std::atoi(argv[i + 1]); modeSent = false; }
    // --fire <every s> [target]: aim and fire a shot every <every s> (target = enemy spawner
    // name or "none"). --aim <from s> <to s>: aim flag in that window (default: with --fire).
    float fireEvery = 0.f, aimFrom = 1e9f, aimTo = 1e9f, nextFire = 3.f; uint64_t fireTarget = 0;
    for (int i = 1; i + 1 < argc; ++i) {
        std::string a = argv[i];
        if (a == "--fire") {
            fireEvery = static_cast<float>(std::atof(argv[i + 1]));
            if (i + 2 < argc && argv[i + 2][0] != '-' && std::string(argv[i + 2]) != "none") fireTarget = fnv(argv[i + 2]);
            aimFrom = 0.f; aimTo = 1e9f;
        }
        if (a == "--aim" && i + 2 < argc) { aimFrom = static_cast<float>(std::atof(argv[i + 1])); aimTo = static_cast<float>(std::atof(argv[i + 2])); }
    }
    // --at / --show / --seconds: see the top of this file.
    SimPlayer sim; bool scripted = false, show = false, downs = false; Downed downed; float runSeconds = follow ? 3600.f : line ? 45.f : 30.f;
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "--at") {
            SimAction act;
            if (i + 2 >= argc || !ParseSimAction(argv[i + 1], argv[i + 2], act)) { std::printf("bad --at %s %s\n", i + 1 < argc ? argv[i + 1] : "", i + 2 < argc ? argv[i + 2] : ""); return 1; }
            sim.Add(act); scripted = true; i += 2;
        } else if (a == "--show") show = true;
        else if (a == "--downed") downs = scripted = true;
        else if (a == "--seconds" && (i + 1 >= argc || !ParseSimNumber(argv[++i], runSeconds) || runSeconds <= 0 || runSeconds > 86400)) { std::printf("bad --seconds\n"); return 1; }
    }
    std::string goFile;
    for (int i = 1; i + 1 < argc; ++i) if (std::string(argv[i]) == "--go") goFile = argv[i + 1];
    if (scripted && (fireEvery > 0.f || aimFrom < 1e9f)) { std::printf("--at does not mix with --fire and --aim\n"); return 1; }
    // --relay <addr> <port> <secret> (M8): host registers with the relay, client joins through it.
    std::string relayAddr, relaySecret; uint16_t relayPort = kRelayDefaultPort;
    for (int i = 1; i + 3 < argc; ++i)
        if (std::string(argv[i]) == "--relay") { relayAddr = argv[i + 1]; relayPort = static_cast<uint16_t>(std::atoi(argv[i + 2])); relaySecret = argv[i + 3]; }
    // --orders <file>: lines a test adds while this runs. hit <spawner> <amount> | alert <spawner> (as client),
    // enemy <spawner> <health> [combat] (as host, repeated from then on; health 0: dead), pause <0|1>,
    // restart <reason>, stay <x> <y> <z> <yaw> (follow: stand there instead), or an action as after --at.
    std::string ordersFile; bool stay = false; size_t ordersDone = 0; std::map<uint64_t, EnemyState> hostEnemies; ULONGLONG hostEnemiesAt = 0;
    for (int i = 1; i + 1 < argc; ++i) if (std::string(argv[i]) == "--orders") { ordersFile = argv[i + 1]; scripted = true; }
    size_t statesIn = 0;
    size_t enemyMsgs = 0, enemyCount = 0, enemyDead = 0;
    ULONGLONG enemySentAt = 0;
    Session s;
    PlayerState me; me.character = mode == "host" ? CharacterId::Ellie : CharacterId::Dina;
    CharacterId as = CharacterId::Dina;
    for (int i = 1; i + 1 < argc; ++i) if (std::string(argv[i]) == "--as") me.character = as = CharacterFromName(argv[i + 1]);
    PlayerState other; bool haveOther = false;
    TeleportConfig tc; tc.farDistance = 20; tc.holdSeconds = 1.0f;
    TeleportController tp(tc);

    ULONGLONG start = GetTickCount64();
    Session::Callbacks cb;
    cb.onPeerJoined = [](uint8_t slot, const Hello& h) { std::printf("[host] %s joined as slot %u\n", h.playerName.c_str(), slot); };
    cb.onPeerLeft = [](uint8_t slot) { std::printf("slot %u left\n", slot); };
    cb.onWelcome = [](const Welcome& w) { std::printf("[client] welcomed, slot %u\n", w.slot); };
    cb.onPlayerState = [&](uint8_t, const PlayerState& p) {
        if (show) if (std::string d = DescribeStateChange(other, p); !d.empty()) std::printf("t=%.2f got%s\n", (GetTickCount64() - start) / 1000.f, d.c_str());
        other = p; haveOther = true; ++statesIn;
    };
    cb.onTeleportRequest = [&](uint8_t slot) {
        auto t = ComputeTeleportTarget(me.pos, me.yaw, nullptr, slot, tc);
        std::printf("[host] slot %u asked to teleport -> (%.1f, %.1f)\n", slot, t.pos.x, t.pos.z);
        s.SendTeleportTo(slot, t);
    };
    cb.onTeleportTo = [&](const TeleportTo& t) {
        me.pos = t.pos;
        std::printf("[client] teleported to (%.1f, %.1f)\n", t.pos.x, t.pos.z);
    };
    cb.onEnemyStates = [&](const std::vector<EnemyState>& v) {
        ++enemyMsgs; enemyCount = v.size(); enemyDead = 0;
        for (auto& e : v) {
            if (e.flags & kEnemyDead) ++enemyDead;
            for (auto& h : hits) if (h.sid == e.sid && enemyMsgs % 10 == 1) std::printf("[client] enemy %016llx health %.1f%s\n", (unsigned long long)e.sid, e.health, (e.flags & kEnemyDead) ? " dead" : "");
        }
    };
    cb.onEnemyDamage = [](uint8_t slot, const EnemyDamage& d) { std::printf("[host] slot %u hit %016llx for %.1f%s\n", slot, (unsigned long long)d.sid, d.amount, (d.flags & kReportAlert) ? " (alert)" : ""); };
    cb.onCheckpointWritten = [](const CheckpointEvent& e) { std::printf("[client] host checkpoint #%u '%s'\n", e.seq, e.task.c_str()); };
    cb.onCheckpointRestart = [](uint8_t slot, const RestartEvent& e) { std::printf("slot %u restart #%u reason %d\n", slot, e.seq, (int)e.reason); };
    cb.onPaused = [](uint8_t slot, const PauseEvent& e) { std::printf("slot %u %s\n", slot, e.paused ? "paused" : "resumed"); };
    cb.onObjective = [](const Objective& o) {
        std::printf("[client] objective '%s' at (%.1f, %.1f, %.1f) transition=%u\n", o.label.c_str(), o.pos.x, o.pos.y, o.pos.z, o.isTransition);
    };
    s.setCallbacks(cb);

    if (mode == "host" && !relayAddr.empty()) {
        if (!s.StartHostViaRelay("lan-sim", relayAddr, relayPort, 2, relaySecret)) { std::printf("cannot start relay host\n"); return 1; }
        std::printf("hosting through relay %s:%u\n", relayAddr.c_str(), relayPort);
    } else if (mode == "host") {
        if (!s.StartHost("lan-sim", kDefaultPort, 2)) { std::printf("cannot bind UDP %u\n", kDefaultPort); return 1; }
        std::printf("hosting on UDP %u, discovery on %u\n", kDefaultPort, kDiscoveryPort);
    } else {
        std::string addr = argc > addrArg && argv[addrArg][0] != '-' ? argv[addrArg] : "";
        uint16_t port = kDefaultPort;
        if (!relayAddr.empty()) { addr = relayAddr; port = relayPort; s.SetRelaySecret(relaySecret); std::printf("joining through relay %s:%u\n", addr.c_str(), port); }
        if (addr.empty()) {
            std::printf("searching LAN...\n");
            auto found = Session::Discover(2000);
            if (found.empty()) { std::printf("no host found\n"); return 1; }
            addr = found[0].address; port = found[0].info.gamePort;
            std::printf("found '%s' at %s\n", found[0].info.sessionName.c_str(), addr.c_str());
        }
        Hello h; h.playerName = "sim-client"; h.wanted = as;
        if (!s.StartClient(addr, port, h)) return 1;
    }

    start = GetTickCount64();
    ULONGLONG last = start, sentAt = 0;
    ULONGLONG goAt = goFile.empty() ? start : 0;
    int teleports = 0;
    while (GetTickCount64() - start < static_cast<ULONGLONG>(runSeconds * 1000.f)) {
        ULONGLONG now = GetTickCount64();
        float dt = (now - last) / 1000.f; last = now;
        s.Poll();
        if (follow) {
            if (haveOther && !stay) { me.pos = {other.pos.x - std::sin(other.yaw) * 2.f, other.pos.y, other.pos.z - std::cos(other.yaw) * 2.f}; me.yaw = other.yaw; }
        } else if (line) {
            float leg = lineLen / lineSpeed, cycle = 2.f * (leg + 2.f);
            float u = std::fmod((now - start) / 1000.f, cycle);
            bool back = u >= leg + 2.f;
            if (back) u -= leg + 2.f;
            float d = u < 2.f ? 0.f : (std::min)(lineLen, (u - 2.f) * lineSpeed);   // 2 s stop, then the leg
            if (back) d = lineLen - d;
            me.pos = {origin.x + std::sin(heading) * d, origin.y, origin.z + std::cos(heading) * d};
            me.yaw = back ? heading + 3.14159265f : heading;
        } else if (walk) {
            float a = (now - start) / 2000.f;          // 0.5 rad/s: 1.5 m/s on a 3 m circle (a walk)
            me.pos = {origin.x + 3.f * std::cos(a), origin.y, origin.z + 3.f * std::sin(a)};
            me.yaw = -a;
        } else if (mode != "host") {
            me.pos.x += 8.f * dt;                     // client wanders off
        }
        if (!goFile.empty()) {
            const bool there = GetFileAttributesA(goFile.c_str()) != INVALID_FILE_ATTRIBUTES;
            if (there && !goAt) goAt = now;
            else if (!there && goAt) break;
        }
        const ULONGLONG clock = goAt ? now - goAt : 0;
        float tsec = clock / 1000.f;
        me.flags = (tsec >= aimFrom && tsec < aimTo) ? 1 : 0;
        if (fireEvery > 0.f && tsec >= nextFire) {
            nextFire += fireEvery; ++me.shots; me.shotTarget = fireTarget;
            std::printf("t=%.1f shot %u\n", tsec, me.shots);
        }
        static bool charSent = false;
        if (follow && !asHost && !charSent && s.connected()) { s.SendCharacterSelect(as); charSent = true; }
        if (!ordersFile.empty() && s.connected()) if (std::ifstream in(ordersFile, std::ios::binary); in) {
            std::string all((std::istreambuf_iterator<char>(in)), {});
            for (size_t end; (end = all.find('\n', ordersDone)) != std::string::npos; ordersDone = end + 1) {
                std::istringstream l(all.substr(ordersDone, end - ordersDone)); std::string what, name; l >> what; float v = 0; int n = 0;
                if (what == "hit" && l >> name >> v) { s.SendEnemyDamage({fnv(name), v, 0}); hits.push_back({fnv(name), v, 0.f, true}); }   // in hits: its health is printed
                else if (what == "alert" && l >> name) s.SendEnemyDamage({fnv(name), 0.f, kReportAlert});
                else if (what == "enemy" && l >> name >> v) { l >> n; hostEnemies[fnv(name)] = {fnv(name), v, static_cast<uint8_t>(v <= 0 ? kEnemyDead : n ? kEnemyCombat : 0)}; }
                else if (what == "stay" && l >> me.pos.x >> me.pos.y >> me.pos.z >> me.yaw) stay = true;
                else if (what == "pause" && l >> n) s.SendPaused({static_cast<uint8_t>(n != 0), static_cast<uint8_t>(pauseMode)});
                else if (what == "restart" && l >> n) s.SendCheckpointRestart({1, n ? RestartReason::PartnerDied : RestartReason::HostRestarted});
                else { SimAction act; if (ParseSimAction(std::to_string(tsec).c_str(), what, act)) sim.Add(act); else what += " ?"; }
                std::printf("t=%.2f order %s\n", tsec, what.c_str());
            }
        }
        if (!hostEnemies.empty() && mode == "host" && now - hostEnemiesAt > 200) {
            hostEnemiesAt = now; std::vector<EnemyState> v; for (auto& [sid, e] : hostEnemies) v.push_back(e);
            s.SendEnemyStates(v);
        }
        if (scripted) for (const auto& l : sim.Update(clock, me)) std::printf("t=%.2f %s\n", tsec, l.c_str());
        if (downs) {
            DownIn in; in.now = now; in.usable = true; in.health = me.health; in.held = sim.Helping();
            if (haveOther) { in.partner = other.down; in.distance = Distance(other.pos, me.pos); }
            DownOut o = downed.Tick(in);
            if (o.event) std::printf("t=%.2f downed: %s\n", tsec, o.event);
            if (o.health > 0) sim.SetHealth(o.health);
            if (o.die) { sim.SetHealth(100); downed.Reset(); }   // back at a checkpoint
            me.down = downed.Wire();
        }
        if (!scripted || now - sentAt >= 50) { s.SendPlayerState(me); sentAt = now; }   // scripted: as often as the mod
        for (auto& h : hits) if (!h.sent && tsec >= h.at && s.connected()) { s.SendEnemyDamage({h.sid, h.amount, static_cast<uint8_t>(h.alert ? kReportAlert : h.spawned ? kReportSpawned : 0)}); h.sent = true; std::printf("[client] t=%.1f reported a %.1f hit\n", tsec, h.amount); }
        if (!restartSent && tsec >= restartAt && s.connected()) {
            restartSent = true;
            s.SendCheckpointRestart({1, restartReason ? RestartReason::PartnerDied : RestartReason::HostRestarted});
            std::printf("t=%.1f sent restart (reason %d)\n", tsec, restartReason);
        }
        if (!modeSent && s.connected() && tsec > 1) { modeSent = true; s.SendPaused({0, static_cast<uint8_t>(pauseMode)}); }
        int wantPause = tsec >= pauseFrom && tsec < pauseTo ? 1 : (tsec >= pauseTo ? 2 : 0);
        if (wantPause != pauseSent && s.connected()) {
            pauseSent = wantPause;
            s.SendPaused({static_cast<uint8_t>(wantPause == 1), static_cast<uint8_t>(pauseMode)});
            std::printf("t=%.1f sent %s\n", tsec, wantPause == 1 ? "pause" : "resume");
        }
        if (!enemyName.empty() && mode == "host" && now - enemySentAt > 200) {
            enemySentAt = now;
            s.SendEnemyStates({{fnv(enemyName), tsec >= enemyDeadAt ? 0.f : enemyHp, static_cast<uint8_t>(tsec >= enemyDeadAt ? kEnemyDead : (tsec >= combatFrom && tsec < combatTo ? kEnemyCombat : 0))}});
        }

        if (!walk && mode != "host" && s.connected() && haveOther) {
            TeleportController::Inputs in;
            in.dt = dt; in.selfPos = me.pos; in.anchorPos = other.pos; in.anchorValid = true;
            in.holdPressed = tp.state() != PromptState::Hidden;   // "player" holds as soon as prompted
            if (tp.Update(in)) { s.SendTeleportRequest(); ++teleports; std::printf("[client] hold complete, requesting\n"); }
        }
        Sleep(16);
    }
    std::printf("states received %zu\n", statesIn);
    std::printf("done. teleports requested: %d, rtt %u ms, enemy packets %zu (last %zu enemies, %zu dead)\n", teleports, s.rttMs(0), enemyMsgs, enemyCount, enemyDead);
    return 0;
}
