// coop.dll: the co-op runtime. version.dll (loader.cpp) loads a shadow copy of it
// and calls CoopStart/CoopStop, so a rebuilt coop.dll hot-reloads in the running game.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <tlhelp32.h>
#include <psapi.h>
#include <share.h>
#include <urlmon.h>
#include <wininet.h>
#include <cstdio>
#include <xinput.h>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <map>
#include <set>
#include <random>
#include <string>
#include <sstream>
#include <thread>

#include "core/config.h"
#include "core/roster.h"
#include "mod/pause_control.h"
#include "mod/partner_actions.h"
#include "core/pauserule.h"
#include "core/session.h"
#include "core/relay.h"
#include "core/pickups.h"
#include "core/teleport.h"
#include "core/faceforce.h"
#include "core/sections.h"
#include "mod/fiber_hook.h"
#include "mod/game_bridge.h"
#include "mod/log.h"
#include "mod/main_thread.h"
#include "mod/input_inject.h"
#include "mod/overlay.h"
#include "version/game_version.h"

using namespace coop;

namespace {

std::atomic<bool> g_run{false};
bool g_reloaded = false;
// Heap-allocated and never destroyed: a joinable std::thread destroyed during process
// exit calls std::terminate (seen as a second crash dump after a game crash).
std::thread* g_thread = nullptr;
HMODULE g_self = nullptr;

std::wstring ModDir() {
    wchar_t p[MAX_PATH]; GetModuleFileNameW(nullptr, p, MAX_PATH);   // game folder
    std::wstring s(p);
    return s.substr(0, s.find_last_of(L"\\/") + 1);
}

std::string Narrow(const std::wstring& w) {
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, nullptr, 0, nullptr, nullptr);
    std::string s(n > 0 ? n - 1 : 0, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, s.data(), n, nullptr, nullptr);
    return s;
}

std::wstring Wide(const std::string& s) {
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, nullptr, 0);
    std::wstring w(n > 0 ? n - 1 : 0, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, w.data(), n);
    return w;
}

int ParseKey(const std::string& name) {
    auto n = Lower(Trim(name));
    if (n.empty()) return 'T';
    if (n.size() == 1 && std::isalnum(static_cast<unsigned char>(n[0]))) return std::toupper(n[0]);
    if (n[0] == 'f' && n.size() <= 3) { int f = std::atoi(n.c_str() + 1); if (f >= 1 && f <= 12) return VK_F1 + f - 1; }
    if (n == "space") return VK_SPACE;
    if (n == "tab") return VK_TAB;
    try { return std::stoi(n, nullptr, 0); } catch (...) { return 'T'; }
}

WORD ParsePad(const std::string& name) {
    auto n = Lower(Trim(name));
    if (n == "back") return XINPUT_GAMEPAD_BACK;
    if (n == "lb") return XINPUT_GAMEPAD_LEFT_SHOULDER;
    if (n == "rb") return XINPUT_GAMEPAD_RIGHT_SHOULDER;
    if (n == "ls") return XINPUT_GAMEPAD_LEFT_THUMB;
    if (n == "rs") return XINPUT_GAMEPAD_RIGHT_THUMB;
    return 0;
}

using XInputGetStateFn = DWORD(WINAPI*)(DWORD, XINPUT_STATE*);
XInputGetStateFn LoadXInput() {
    HMODULE m = LoadLibraryW(L"xinput1_4.dll");
    if (!m) m = LoadLibraryW(L"xinput9_1_0.dll");
    return m ? reinterpret_cast<XInputGetStateFn>(GetProcAddress(m, "XInputGetState")) : nullptr;
}

std::wstring KeyLabel(const std::string& key) { return Wide(Trim(key).empty() ? "T" : Trim(key)); }

// Which input stacks the game has loaded: tells us where synthetic input can enter.
void LogInputModules() {
    const wchar_t* names[] = {L"xinput1_4.dll", L"xinput1_3.dll", L"xinput9_1_0.dll", L"GameInput.dll",
                              L"dinput8.dll", L"hid.dll", L"steam_api64.dll", L"libScePad.dll", L"PlayStationSdk.dll"};
    for (auto* n : names) Log("module %ls: %s", n, GetModuleHandleW(n) ? "loaded" : "-");
    RAWINPUTDEVICE devs[16]; UINT count = 16;
    UINT got = GetRegisteredRawInputDevices(devs, &count, sizeof(RAWINPUTDEVICE));
    for (UINT i = 0; i < got && i < 16; ++i)
        Log("raw input: usagePage 0x%X usage 0x%X flags 0x%X", devs[i].usUsagePage, devs[i].usUsage, devs[i].dwFlags);
}

// Self-puppet survives hot reloads and restarts through a marker file: without it, every
// redeploy dropped the mode and the companion wandered off with her AI back.
void SetSelfPuppetMarker(const std::wstring& dir, bool on) {
    std::wstring path = dir + L"tlou2-coop\\selfpuppet.on";
    if (on) { if (FILE* f = _wfopen(path.c_str(), L"wb")) fclose(f); }
    else DeleteFileW(path.c_str());
}

// Simple "<name> on|off" switches (one table instead of one else-if each: the command chain hit the compiler's
// nesting limit, C1061, 10-20).
static bool HandleToggle(const std::string& line, GameBridge& b) {
    struct T { const char* name; bool GameBridge::* flag; };
    static const T kToggles[] = {
        {"camanswer", &GameBridge::cloneCameraAnswer_}, {"traversal", &GameBridge::cloneTraversal_},
        {"standturn", &GameBridge::cloneStandTurn_}, {"animlog", &GameBridge::cloneAnimLog_},
        {"facetrace", &GameBridge::faceTrace_}, {"gesturesync", &GameBridge::cloneGestureSync_},
        {"gesturelog", &GameBridge::gestureLog_}, {"lookanswer", &GameBridge::cloneLookAnswer_},
        {"catchup", &GameBridge::cloneCatchUp_}, {"combatsync", &GameBridge::cloneCombat_},
        {"combatlog", &GameBridge::combatLog_}, {"weaponactions", &GameBridge::cloneWeaponActions_},
        {"strafeforce", &GameBridge::cloneStrafeForce_}, {"strafewrite", &GameBridge::cloneStrafeWrite_}, {"aimhold", &GameBridge::cloneAimHold_}, {"aimturn", &GameBridge::cloneAimTurn_}, {"aimstick", &GameBridge::cloneAimStick_},
    };
    if (line.rfind("goto ", 0) == 0) {   // goto <x> <y> <z> <yaw>: our player there (tests)
        std::istringstream in(line.substr(5)); TeleportTo t; if (in >> t.pos.x >> t.pos.y >> t.pos.z >> t.yaw) b.TeleportLocalPlayer(t); return true;
    }
    if (line == "facepartner") { b.QueueFacePartner(); return true; }
    if (line == "collisiontest") { b.StartCollisionTest(); return true; }
    if (line == "clonerespawn") { b.QueueKillClone(); b.cloneRespawnReq_ = true; Log("clonerespawn: player 1 removed, spawning her again (debug)"); return true; }
    if (line.rfind("hurt ", 0) == 0) { std::istringstream in(line.substr(5)); std::string npc; int n = 0; if (in >> npc >> n) b.QueueHurt(npc, n); return true; }   // hurt <npc> <damage>: that NPC hits our player
    for (const auto& t : kToggles) {
        std::string n = t.name;
        if (line == n + " on" || line == n + " off") { b.*(t.flag) = line == n + " on"; Log("%s: %s", t.name, b.*(t.flag) ? "on" : "off"); return true; }
    }
    return false;
}

// Combat rules (core/combat.h), [combat] in coop.ini and the "combat" command.
static CombatRules g_combatRules;
static bool HandleCombatCommand(const std::string& line) {
    if (line != "combat" && line.rfind("combat ", 0) != 0) return false;
    struct R { const char* name; bool CombatRules::* flag; };
    static const R kRules[] = {{"friendlyfire", &CombatRules::friendlyFire}, {"clonetakes", &CombatRules::cloneTakesDamage}, {"clonedeals", &CombatRules::cloneDealsDamage}};
    for (const auto& r : kRules) {
        std::string n = std::string("combat ") + r.name;
        if (line == n + " on" || line == n + " off") { g_combatRules.*(r.flag) = line == n + " on"; SetCombatRules(g_combatRules); }
    }
    if (line == "combat log all") SetAttackLogAll(true);
    if (line == "combat log players") SetAttackLogAll(false);
    uint32_t c[4]; AttackCounts(c);
    Log("combat: friendly fire %s, clone takes damage %s, clone deals damage %s; attacks allowed %u, dropped: clone hit %u, friendly fire %u, clone's hits %u",
        g_combatRules.friendlyFire ? "on" : "off", g_combatRules.cloneTakesDamage ? "on" : "off", g_combatRules.cloneDealsDamage ? "on" : "off", c[0], c[1], c[2], c[3]);
    return true;
}

void CoopMain() {
    const std::wstring dir = ModDir();
    Ini cfg, rosterIni, offsets;
    cfg.LoadFile(Narrow(dir + L"tlou2-coop\\coop.ini"));
    rosterIni.LoadFile(Narrow(dir + L"tlou2-coop\\roster.ini"));
    offsets.LoadFile(Narrow(dir + L"tlou2-coop\\offsets.ini"));
    LogOpen(dir + Wide(cfg.get("debug", "LogFile", "tlou2-coop.log")));
    LogCapture(Lower(cfg.get("session", "Mode", "host")) == "client" && cfg.getBool("debug", "SendLogToHost", true));
    Log("TLOU2 Co-op starting. Mode=%s, build %s %s", cfg.get("session", "Mode", "host").c_str(), __DATE__, __TIME__);

    Roster roster; roster.Load(rosterIni);
    // Look package lists, generated by tools/looks.py from characters.bin.
    Ini looksIni;
    looksIni.LoadFile(Narrow(dir + L"tlou2-coop\\looks.ini"));
    auto lookPackages = [&looksIni](const std::string& look) {
        std::vector<std::string> out;
        std::string sec = "look." + look;
        if (!looksIni.section(sec)) return out;
        out.push_back(looksIni.get(sec, "skel"));
        for (const char* key : {"parts", "deps"})
            for (auto& p : SplitList(looksIni.get(sec, key))) out.push_back(p);
        return out;
    };
    // Look parts that are state variants (hood up/down, bandages, the backpack gas can): only these are
    // mirrored from the other PC's own player onto the clone. Mesh ids are the FNV-1a of the part names
    // (clonebody ids resolved against looks.ini, 11:40). Head, body, hair, backpack stay visible.
    std::set<uint64_t> variantIds;
    {
        std::set<uint64_t>& ids = variantIds;
        auto Fnv1a64 = [](const std::string& t) { uint64_t h = 0xcbf29ce484222325ull; for (unsigned char ch : t) { h ^= ch; h *= 0x100000001b3ull; } return h; };
        for (const auto& sec : looksIni.sections()) {
            if (sec.rfind("look.", 0) != 0) continue;
            for (const auto& part : SplitList(looksIni.get(sec, "parts")))
                if (part.find("hood") != std::string::npos || part.find("bandage") != std::string::npos ||
                    part.find("gas-can") != std::string::npos || part.find("nocloth") != std::string::npos)
                    ids.insert(Fnv1a64(part));
        }
    }
    Log("roster: %zu characters, %zu chapters", roster.Playable().size(), roster.chapterCount());

    TeleportConfig tc;
    tc.holdSeconds = cfg.getFloat("teleport", "HoldSeconds", 1.5f);
    tc.farDistance = cfg.getFloat("teleport", "FarDistance", 35.f);
    tc.cooldownSeconds = cfg.getFloat("teleport", "CooldownSeconds", 5.f);
    tc.blockInCombat = cfg.getBool("teleport", "BlockInCombat", false);
    tc.transitionForceSeconds = cfg.getFloat("teleport", "TransitionForceSeconds", 0.f);
    const int holdKey = ParseKey(cfg.get("teleport", "HoldKey", "T"));
    const WORD holdPad = ParsePad(cfg.get("teleport", "HoldPad", "back"));
    const bool pressMode = cfg.getBool("accessibility", "PressInsteadOfHold", false);
    const std::wstring keyLabel = KeyLabel(cfg.get("teleport", "HoldKey", "T"));
    auto xinput = LoadXInput();

    OverlayOptions oo;
    oo.speak = cfg.getBool("accessibility", "SpeakPrompts", false);
    oo.sounds = cfg.getBool("accessibility", "SoundCues", false);
    OverlayStart(oo);

    // Let the engine finish booting before scanning memory.
    for (int i = 0; i < (g_reloaded ? 0 : 100) && g_run; ++i) Sleep(100);
    // Before the first hook and any change in the game: is everything the mod needs there?
    if (std::string missing; !FindGameAddresses(&missing) || (!HookMemoryReady() && (missing = "no free memory near the exe for the hooks", true))) {
        Log("This game version is not supported, the mod does nothing. Missing: %s", missing.c_str());
        OverlaySetInGame(true);
        OverlayNotify(L"TLOU2 Co-op: this game version is not supported. The mod is off.", 15000);
        while (g_run) Sleep(100);
        OverlayStop();
        LogClose();
        return;
    }
    GameBridge bridge;
    bridge.SetVariantMeshIds(variantIds);   // look variant meshes mirrored from the other PC (hood etc.)
    bridge.Init(offsets);
    if (cfg.getBool("debug", "InputInject", true)) InputInjectInstall();

    Session session;
    std::mt19937 rng{std::random_device{}()};
    const bool isHost = Lower(cfg.get("session", "Mode", "host")) != "client";
    const uint16_t port = static_cast<uint16_t>(cfg.getInt("session", "Port", kDefaultPort));
    CharacterId wanted = CharacterFromName(cfg.get("character", "Character", "random"));
    CharacterId myCharacter = CharacterId::None;
    // Remote body: an NPC wearing the other player's look, driven by their positions.
    // [body] Auto = client (the partner's PC shows the host this way), always, or off.
    std::string bodyAuto = Lower(cfg.get("body", "Auto", "client"));
    const bool cloneOnAtStart = cfg.getBool("clone", "Enabled", true);   // clone mode: no NPC stand-in bodies
    std::string bodyLook = cfg.get("body", "HostLook", "ellie-seattle");
    ULONGLONG bodyCheckAt = 0;
    // M6: enemy health/death follows the host ([sync] Enemies).
    bool syncEnemies = cfg.getBool("sync", "Enemies", true);
    ULONGLONG enemySnapAt = 0;
    // M7 (log-only for now): checkpoint writes/restarts and pause are sent to the other side,
    // which only logs them and shows a note. Acting on them (partner restart, game-clock
    // pause) waits for an in-game test with the user.
    uint32_t cpWritesSeen = 0, cpRestartsSeen = 0;
    // [sync] Checkpoints: the partner restarts when the host does; a partner's death makes the
    // host restart both. [sync] Pause: core/pauserule.h.
    const bool syncCheckpoints = cfg.getBool("sync", "Checkpoints", true);
    PauseMode pauseMode = ParsePauseMode(cfg.get("sync", "Pause", "any"));   // the host's counts for both (core/pauserule.h)
    bool partnerMenu = false;           // their pause menu is open
    int ownMenuSent = -1;               // what we last told them about ours, -1 = nothing yet
    PauseEffect pauseNow;
    int pausedSeen = -1;                // this game stands still, for whatever reason
    ULONGLONG letMenuUntil = 0, pressStartAt = 0;   // our player wants the menu while the partner's pause holds the game
    bool menuKeyWas = false, focusAsked = false;
    // Knocked down instead of dead while the partner can help (core/downed.h). Off by itself with an older partner.
    const bool syncDowned = cfg.getBool("sync", "Downed", true);
    const int reviveKey = ParseKey(cfg.get("sync", "ReviveKey", "E"));
    const std::wstring reviveLabel = Wide(cfg.get("sync", "ReviveKey", "E"));
    Downed downed;
    uint32_t downRestartsSeen = 0;
    ULONGLONG downOrderUntil = 0;
    uint32_t restartsToIgnore = 0;      // restarts we caused ourselves: don't report them back
    ULONGLONG ownRestartAt = 0;         // partner: when it last restarted (death or ours)
    bridge.bodyFile_ = dir + L"tlou2-coop\\body.txt";
    // [clone] Buttons: hex mask of the partner's held buttons the clone gets. Measured on PC B
    // (padbits, 2026-10-18): A 0x20 (jump), B 0x80 (crouch), LB 0x100 (sprint). Only movement
    // buttons belong here; item/weapon buttons crashed the game with two players.
    // Spawning player 1 starts the game's HUD2 for her; a level load in flight made its widget lookup read null
    // (PC B 09:37:35 crash). Wait this long after the last level package change, and while the partner is in another section.
    const unsigned cloneSpawnQuietMs = static_cast<unsigned>(std::max(0.f, cfg.getFloat("clone", "SpawnQuietSeconds", 20.f)) * 1000.f);
    const bool cloneSpawnWaitTask = cfg.getBool("clone", "SpawnWaitTask", true);   // also wait SpawnQuietSeconds after the last story task change
    bridge.cloneStanceSync_ = cfg.getBool("clone", "StanceSync", true);
    bridge.cloneCatchUp_ = cfg.getBool("clone", "CatchUp", true);
    bridge.cloneCatchUpSprint_ = cfg.getBool("clone", "CatchUpSprint", false);
    bridge.cloneStandTurn_ = cfg.getBool("clone", "StandTurn", true);
    bridge.cloneTraversal_ = cfg.getBool("clone", "Traversal", false);
    bridge.cloneCameraAnswer_ = cfg.getBool("clone", "CameraAnswer", false);
    bridge.cloneKickJumpProbes_ = cfg.getBool("clone", "KickJumpProbes", true);
    bridge.cloneFaceLead_ = cfg.getFloat("clone", "FaceLead", 0.15f);
    bridge.cloneGestureSync_ = cfg.getBool("clone", "GestureSync", true);
    bridge.cloneCombat_ = cfg.getBool("clone", "Combat", true);   // core/combatsync.h: the partner's aim, shots, reloads, throws on the clone
    { auto f = cfg.get("clone", "CombatFire", "auto"), m = cfg.get("clone", "CombatAim", "auto");
      bridge.combatFireMode_ = f == "pad" ? 1 : f == "engine" ? 2 : 0; bridge.combatAimMode_ = m == "write" ? 1 : m == "pad" ? 2 : 0; }
    bridge.cloneWeaponActions_ = cfg.getBool("clone", "WeaponActions", true);
    g_combatRules.friendlyFire = cfg.getBool("combat", "FriendlyFire", false);
    g_combatRules.cloneTakesDamage = cfg.getBool("combat", "CloneTakesDamage", false);
    g_combatRules.cloneDealsDamage = cfg.getBool("combat", "CloneDealsDamage", false);
    SetCombatRules(g_combatRules);
    {   // [clone] FaceForce = stored | globals (on, true) | off (false, no): core/faceforce.h
        auto ffm = ParseFaceForce(cfg.get("clone", "FaceForce", "stored"));
        bridge.cloneFaceForce_ = ffm.force; bridge.cloneFaceStored_ = ffm.stored;
    }
    bridge.cloneStandTurnStep_ = cfg.getFloat("clone", "StandTurnStep", 0.f);
    bridge.cloneStandTurnMs_ = static_cast<unsigned>(cfg.getInt("clone", "StandTurnMs", 80));
    bridge.cloneStandTurnToBody_ = Lower(cfg.get("clone", "StandTurnTo", "body")) == "body";
    bridge.cloneLookAnswer_ = cfg.getBool("clone", "LookAnswer", false);
    bridge.cloneThetaFromMotion_ = cfg.getBool("clone", "ThetaFromMotion", true);
    bridge.cloneFaceSync_ = cfg.getBool("clone", "FaceSync", false);
    bridge.cloneAimSign_ = cfg.getFloat("clone", "AimSign", 1.f);
    bridge.cloneAimOverride_ = cfg.getBool("clone", "AimOverride", true);
    bridge.cloneAimTurn_ = cfg.getBool("clone", "AimTurn", false);
    bridge.cloneAimHold_ = cfg.getBool("clone", "AimHold", true);
    bridge.cloneFarMetres_ = cfg.getFloat("clone", "FarMetres", 150.f);
    bridge.cloneStrafeWrite_ = cfg.getBool("clone", "StrafeWrite", true);
    bridge.cloneAimStick_ = cfg.getBool("clone", "AimStick", false);
    bridge.aimStickSign_ = bridge.cloneAimSign_;
    bridge.cloneAimOrder_ = cfg.getInt("clone", "AimOrder", 0);
    bridge.cloneAimYawSign_ = cfg.getFloat("clone", "AimYawSign", 1.f);
    bridge.cloneAimPitchSign_ = cfg.getFloat("clone", "AimPitchSign", -1.f);
    try { bridge.cloneButtonMask_ = std::stoull(cfg.get("clone", "Buttons", "1F0"), nullptr, 16); } catch (...) { bridge.cloneButtonMask_ = 0x1F0; }
    // Partner's own setup on joining ([character] AutoLook): wear their character's look,
    // and hide the story companion when they are playing that companion. Applied in the loop.
    const bool autoLook = cfg.getBool("character", "AutoLook", true);
    std::string pendingLook;
    bool pendingCompanionOff = false;

    std::map<uint8_t, PlayerState> remote;
    std::optional<Objective> objective;
    TeleportController teleporter(tc);
    TransitionGate gate(tc);

    // Section sync (core/sections.h): the partner's story section and this PC's saved exploration.
    Section partnerSection, mySection;
    ExploredLog explored;
    {   // chapter story order = roster.ini's [chapter.*] order
        std::vector<std::string> order;
        std::ifstream rf(dir + L"tlou2-coop\\roster.ini");
        for (std::string line; std::getline(rf, line);) if (line.rfind("[chapter.", 0) == 0 && line.find(']') != std::string::npos) order.push_back(Lower(line.substr(9, line.find(']') - 9)));
        explored.SetChapterOrder(order);
        explored.Load(Narrow(dir + L"tlou2-coop\\explored.txt"));
        Log("section: %zu sections explored on this PC, %zu chapters in story order", explored.size(), order.size());
    }
    SectionPrompt sectionPrompt;
    // Our mesh mask (hood up/down) goes out again at once when the partner (re)joins: a restarted PC dressed
    // its new clone with every mesh showing and waited up to 30 s for the periodic send (owner 10-21: hood up).
    bool resendMask = false;
    const int sectionKey = ParseKey(cfg.get("sync", "SectionKey", "F9"));
    const bool sectionSync = cfg.getBool("sync", "SectionSync", true);
    bool sectionCmdPress = false;
    SectionPrompt::State prevSectionState = SectionPrompt::State::Hidden;
    bool sectionKeyPrev = false;
    unsigned long long lastSectionSend = 0;
    bool sectionJumped = false;          // our jump respawns our player: dress her again once the new task is in
    unsigned long long selfRedressAt = 0;
    Session::Callbacks cb;
    cb.onPeerJoined = [&](uint8_t slot, const Hello& h) {
        Log("player %u joined: %s", slot, h.playerName.c_str());
        resendMask = true; lastSectionSend = 0;
        OverlayNotify(Wide(h.playerName) + L" joined");
        OverlayCue(2);
        if (objective) session.SendObjective(*objective);
    };
    cb.onPeerLeft = [&](uint8_t slot) {
        Log("player %u left", slot);
        remote.erase(slot);
        partnerSection = {};
        bridge.ReleasePuppet();
        gate.ForgetPlayer(slot);
        OverlayNotify(slot == 0 ? L"Host left the session" : L"Your partner left");
        OverlayCue(3);
    };
    // The partner's setup depends on the chapter, so it waits for one: joining from the title
    // screen picked a random character (tommy) and no look (2026-10-17). Re-run when the chapter changes.
    uint8_t mySlot = 0;
    std::string setupPack;
    // keep: dress the same character again (a section jump respawned our player as Ellie, owner 10-21 07:3x).
    auto setupPartner = [&](const std::string& pack, bool keep = false) {
        setupPack = pack;
        if (!keep || myCharacter == CharacterId::None) {
            myCharacter = roster.AssignForSlot(pack, mySlot, wanted, rng);
            session.SendCharacterSelect(myCharacter);
        }
        Log("partner setup: slot %u, character %s (chapter '%s')%s", mySlot, CharacterName(myCharacter), pack.c_str(), keep ? ", dressed again after a section jump" : "");
        if (autoLook) {
            const ChapterRule* rule = roster.chapter(pack);
            bool companion = rule && mySlot >= 1 && mySlot <= rule->companions.size();
            const CharacterInfo* info = roster.character(myCharacter);
            pendingLook = info ? info->LookFor(Lower(pack)) : std::string();
            pendingCompanionOff = companion;
            // The host's character speaks from the body that stands in for the host.
            bridge.hostSpeakers_ = {"player"};
            if (rule && rule->protagonist != CharacterId::None) bridge.hostSpeakers_.push_back(CharacterName(rule->protagonist));
            Log("autolook: look '%s'%s", pendingLook.c_str(), companion ? ", story companion off" : "");
        }
        OverlayNotify(L"You are " + Wide(CharacterName(myCharacter)));
    };
    auto inChapter = [](const std::string& pack) { return !pack.empty() && pack != "world-game-start"; };
    cb.onWelcome = [&](const Welcome& w) {
        mySlot = w.slot;
        resendMask = true; lastSectionSend = 0;
        auto pack = bridge.CurrentWorldPack();
        Log("joined as slot %u (chapter '%s')", w.slot, pack.c_str());
        OverlayNotify(L"Connected to the host");
        if (inChapter(pack)) setupPartner(pack);
        else Log("partner setup: waiting for a chapter to load");
    };
    std::FILE* partnerLog = nullptr;
    cb.onLogText = [&](uint8_t, const std::string& text) {
        if (!partnerLog) partnerLog = _wfsopen((dir + L"tlou2-coop.partner.log").c_str(), L"a", _SH_DENYNO);
        if (partnerLog) { std::fputs(text.c_str(), partnerLog); std::fflush(partnerLog); }
    };
    // A rejection is usually passing ("Session is full" while the host still counts our old self
    // after a reload, 2026-10-18 10:31): try again in 5 s instead of giving up for good.
    ULONGLONG rejoinAt = 0;
    cb.onRejected = [&](const std::string& why) { Log("rejected: %s (trying again in 5 s)", why.c_str()); OverlayNotify(L"Could not join: " + Wide(why)); rejoinAt = GetTickCount64() + 5000; };
    cb.onPlayerState = [&](uint8_t slot, const PlayerState& s) {
        remote[slot] = s;
        if (isHost) gate.ReportPosition(slot, s.pos);
        if (!cloneOnAtStart && !bridge.cloneDrive_ && (bodyAuto == "always" || (bodyAuto == "client" && !isHost && slot == 0)) && GetTickCount64() - bodyCheckAt > 3000) {
            bodyCheckAt = GetTickCount64();
            bridge.QueueAutoBody(bodyLook);
        }
        bridge.SetCloneMove(s.moveX, s.moveZ, s.padHeld, &s.pos, s.yaw, (s.flags & kMoving) != 0, s.stance, s.aimYaw, s.aimPitch, s.flags, s.state);
        bridge.SetCloneWeapon(s.weapon, s.throws, s.state);
        bridge.SetCloneGesture(s.gesture);
        bridge.SetCloneCombat(s.combat);
        if (!cloneOnAtStart && !bridge.cloneDrive_) bridge.DrivePuppet(slot, s);   // clone mode never puppets the story companion
    };
    cb.onObjective = [&](const Objective& o) { objective = o; };
    cb.onTeleportRequest = [&](uint8_t slot) {
        auto self = bridge.ReadLocalPlayer(0);
        if (!self) { Log("teleport request from %u ignored: host position unknown", slot); return; }
        auto t = ComputeTeleportTarget(self->pos, self->yaw, objective ? &*objective : nullptr, slot, tc);
        session.SendTeleportTo(slot, t);
        gate.MarkTeleported(slot);
        Log("teleporting player %u to %.1f %.1f %.1f", slot, t.pos.x, t.pos.y, t.pos.z);
    };
    cb.onTeleportTo = [&](const TeleportTo& t) {
        bool ok = bridge.TeleportLocalPlayer(t);
        Log("teleport to %.1f %.1f %.1f: %s", t.pos.x, t.pos.y, t.pos.z, ok ? "done" : "not mapped yet");
        OverlayCue(1);
    };
    CharacterId partnerChar = CharacterId::None;
    cb.onCharacterSelect = [&](uint8_t slot, CharacterId c) { Log("player %u is %s", slot, CharacterName(c)); partnerChar = c; };
    cb.onEnemyStates = [&](const std::vector<EnemyState>& v) { if (syncEnemies) bridge.ApplyEnemyStates(v); };
    cb.onEnemyDamage = [&](uint8_t, const EnemyDamage& d) { if (syncEnemies) bridge.ApplyEnemyDamage(d); };
    PickupPolicy pickupPolicy;   // [sync] Pickups = log (default) | shared | perplayer | mixed
    pickupPolicy.rule = PickupPolicy::Parse(Lower(cfg.get("sync", "Pickups", "log")));
    {   // classes from config/pickups.ini (real names from the level data); defaults match it
        Ini pk; if (pk.LoadFile(Narrow(dir + L"tlou2-coop\\pickups.ini"))) {
            if (auto v = PickupPolicy::Split(pk.get("pickups", "AlwaysShared", "")); !v.empty()) pickupPolicy.alwaysShared = v;
            if (auto v = PickupPolicy::Split(pk.get("pickups", "PerPlayer", "")); !v.empty()) pickupPolicy.perPlayer = v;
        }
    }
    cb.onWorldEvent = [&](uint8_t, const WorldEvent& e) {
        uint64_t sid = 0; std::string name;
        if (e.eventId == kWorldSection) {
            Section s;
            if (SectionFromArgs(e.args, s) && !s.sameAs(partnerSection)) Log("section: partner is in '%s' / '%s' (find %016llx %016llx)", s.world.c_str(), s.task.c_str(), static_cast<unsigned long long>(s.findA), static_cast<unsigned long long>(s.findB));
            if (SectionFromArgs(e.args, s)) partnerSection = s;
            return;
        }
        if (e.eventId == kWorldMeshMask && e.args.size() >= 5) {
            uint32_t mask; std::memcpy(&mask, e.args.data() + 1, 4);
            bridge.remoteMask_ = mask; bridge.remoteMaskCount_ = e.args[0];
            bridge.QueueApplyMeshMask(1, mask, e.args[0]);
            return;
        }
        if (e.eventId == kWorldPickupTaken && ReadPickupArgs(e.args, sid, name)) {
            Log("pickup: '%s' is a %s", name.c_str(), pickupPolicy.Class(name));
            bridge.QueuePickupCheck(sid, name, pickupPolicy.Despawn(name));
        }
    };
    cb.onCheckpointWritten = [&](const CheckpointEvent& e) { Log("m7: host wrote checkpoint #%u (task '%s')", e.seq, e.task.c_str()); };
    cb.onCheckpointRestart = [&](uint8_t slot, const RestartEvent& e) {
        bool hostRestarted = e.reason == RestartReason::HostRestarted;
        Log("m7: slot %u %s (#%u)", slot, hostRestarted ? "host restarted from its checkpoint" : "partner died, asks for a restart", e.seq);
        OverlayNotify(hostRestarted ? L"Host restarted from the checkpoint" : L"Your partner died - restarting");
        if (!syncCheckpoints) return;
        if (!isHost && hostRestarted) {
            // Our own death restart a moment ago already put us back at the checkpoint.
            if (GetTickCount64() - ownRestartAt < 8000) { Log("m7: already restarted %llu ms ago, skipped", GetTickCount64() - ownRestartAt); return; }
            ++restartsToIgnore;
            bridge.QueueRestartFromCheckpoint();
        } else if (isHost && !hostRestarted) {
            bridge.QueueRestartFromCheckpoint();   // reported to the partner by the restart hook
        }
    };
    cb.onPaused = [&](uint8_t slot, const PauseEvent& e) {
        if (!isHost && (e.mode == static_cast<uint8_t>(PauseMode::Any) || e.mode == static_cast<uint8_t>(PauseMode::All))) pauseMode = static_cast<PauseMode>(e.mode);
        if (partnerMenu == static_cast<bool>(e.paused)) return;
        partnerMenu = e.paused != 0;
        Log("pause: player %u %s the pause menu", slot, partnerMenu ? "opened" : "closed");
        if (pauseMode == PauseMode::All) OverlayNotify(partnerMenu ? L"Your partner is in the pause menu. The game goes on." : L"Your partner is back.");
    };
    session.setCallbacks(cb);

    std::string updateHost;   // partner: the host's address, for the coop.dll auto-update
    // M8 relay (off unless RelayAddress / RelaySecret are set): play across networks through coop_relay.exe.
    std::string relayAddr = cfg.get("session", "RelayAddress", ""), relaySecret = cfg.get("session", "RelaySecret", "");
    uint16_t relayPort = static_cast<uint16_t>(cfg.getInt("session", "RelayPort", kRelayDefaultPort));
    if (isHost && !relayAddr.empty()) {
        if (relaySecret.size() < 8) Log("relay: RelaySecret must be 8+ characters; not hosting through %s", relayAddr.c_str());
        else if (!session.StartHostViaRelay(cfg.get("session", "SessionName", "TLOU2 Co-op"), relayAddr, relayPort,
                                            static_cast<uint8_t>(cfg.getInt("session", "MaxPlayers", 2)), relaySecret))
            Log("relay: could not start hosting through %s:%u", relayAddr.c_str(), relayPort);
        else { Log("hosting through relay %s:%u", relayAddr.c_str(), relayPort); OverlayNotify(L"Co-op session open through the relay."); }
    } else if (isHost) {
        if (!session.StartHost(cfg.get("session", "SessionName", "TLOU2 Co-op"), port,
                               static_cast<uint8_t>(cfg.getInt("session", "MaxPlayers", 2)))) {
            Log("could not open UDP port %u", port);
            OverlayNotify(L"Co-op: could not open the network port");
        } else {
            Log("hosting on UDP %u", port);
            OverlayNotify(L"Co-op session open. Waiting for a partner.");
        }
    } else {
        std::string addr = cfg.get("session", "HostAddress");
        updateHost = addr;
        uint16_t hostPort = port;
        if (!relaySecret.empty()) {   // join through the relay
            session.SetRelaySecret(relaySecret);
            if (!relayAddr.empty()) addr = relayAddr;
            hostPort = relayPort;
            Log("relay: joining through %s:%u", addr.c_str(), hostPort);
        }
        while (addr.empty() && g_run) {
            OverlaySetStatus(L"Searching LAN for a host...");
            auto hosts = Session::Discover(1500);
            if (!hosts.empty()) { addr = hosts[0].address; hostPort = hosts[0].info.gamePort; Log("found host %s (%s)", addr.c_str(), hosts[0].info.sessionName.c_str()); }
        }
        Hello hello; hello.playerName = cfg.get("session", "PlayerName", "Player"); hello.wanted = wanted;
        updateHost = addr;
        if (!session.StartClient(addr, hostPort, hello)) Log("could not start client to %s", addr.c_str());
        else Log("joining host %s:%u", addr.c_str(), hostPort);
    }
    ULONGLONG lastJoinWait = GetTickCount64();
    bool selfMovingLogged = false;
    std::string cloneLook; int cloneStage = 0; bool cloneAuto = false;   // cloneAuto: made because she was not found, not by a command
    ULONGLONG cloneAt = 0, cloneWaitStart = 0;
    const bool cloneEnabled = cfg.getBool("clone", "Enabled", true);   // on unless a coop.ini says otherwise (user, 2026-10-18)
    ULONGLONG lastCloneCheck = 0, player0Since = 0; uint64_t lastApLogged = 0; bool lastScriptedLogged = false;
    // Action-pack types that should not take the companion's place from the clone (cover-like).
    std::set<uint64_t> ignoredAps;
    const bool useActionPacks = cfg.getBool("clone", "UseActionPacks", false);
    for (auto& t : SplitList(cfg.get("clone", "IgnoreActionPacks", ""))) { try { ignoredAps.insert(std::stoull(t, nullptr, 16)); } catch (...) {} } // Parts of a new look come up hidden and arrive over several seconds; one show call left late parts
    // hidden (torso, then arms, after re-dresses, 2026-10-19). Show her again at these times.
    // Poll every 0.5 s for up to 15 s after a look change: show any hidden mesh, stop once her mesh
    // counts have not changed for 2 s (timed retries can miss a slow load).
    ULONGLONG redressAt = 0, bodyPollUntil = 0, bodyPollAt = 0, bodyStableSince = 0; int bodyLastT = -2, bodyLastV = -2;
    auto scheduleShows = [&](ULONGLONG t) { bodyPollUntil = t + 15000; bodyPollAt = t + 500; bodyStableSince = 0; bodyLastT = bodyLastV = -2; };
    ULONGLONG plotSimUntil = 0; bool cloneSetUp = false, cloneCineShown = false, cloneSpeechSet = false, cloneSpeechCine = false;

    uint32_t tick = 0;
    ULONGLONG last = GetTickCount64(), lastSend = 0, lastStatus = 0, lastDiscover = 0;
    uintptr_t lastPlayerObj = 1;
    ULONGLONG lastPosLog = 0, lastCmdPoll = 0, lastLevelPoll = 0, lastHide = 0, lastStance = 0, lastFiring = 0, lastPackCheck = 0, lastLogSend = 0, lastUpdateCheck = 0;
    const bool autoUpdate = cfg.getBool("session", "AutoUpdateFromHost", true);
    bool mainHooked = false, testWasDown = false;
    std::string keepLoad;   // package re-requested every 200 ms (want-loads look rebuilt each frame)
    unsigned long long keepLoadLog = 0;
    bool companionOff = GetFileAttributesW((dir + L"tlou2-coop\\companion.off").c_str()) != INVALID_FILE_ATTRIBUTES;
    unsigned long long companionAt = 0;
    bool selfPuppet = GetFileAttributesW((dir + L"tlou2-coop\\selfpuppet.on").c_str()) != INVALID_FILE_ATTRIBUTES;
    if (selfPuppet) Log("selfpuppet: on (restored)");
    const int testKey = cfg.get("debug", "TestTeleportKey", "F10").empty() ? 0 : ParseKey(cfg.get("debug", "TestTeleportKey", "F10"));
    bool prevPressed = false, toggled = false;
    PromptState prevPrompt = PromptState::Hidden;
    unsigned long long faceWatchUntil = 0;   // facewatch report time
    unsigned long long lastGesturePoll = 0, lastClockLog = 0;

    while (g_run) {
        ULONGLONG now = GetTickCount64();
        float dt = static_cast<float>(now - last) / 1000.f;
        last = now;
        ++tick;
        session.Poll();
        if (!isHost && rejoinAt && now >= rejoinAt) {
            rejoinAt = 0;
            Hello again; again.playerName = cfg.get("session", "PlayerName", "Player"); again.wanted = wanted;
            if (session.StartClient(relaySecret.empty() ? updateHost : (relayAddr.empty() ? updateHost : relayAddr), relaySecret.empty() ? port : relayPort, again)) Log("joining host %s:%u again", updateHost.c_str(), port);
        }
        // No answer from the host: say so, so a blocked network shows up in the log (a VPN
        // blocking the LAN looked like nothing at all, 2026-10-17).
        if (!isHost && !session.connected() && now - lastJoinWait > 10000) {
            lastJoinWait = now;
            Log("still no answer from the host at %s (same network? VPN or firewall on the host?)", cfg.get("session", "HostAddress").c_str());
            OverlaySetStatus(L"Co-op: no answer from the host yet");
        }
        if (syncEnemies) {
            ULONGLONG nowE = GetTickCount64();
            if (isHost && session.peerCount() > 0 && nowE - enemySnapAt > 200) { enemySnapAt = nowE; bridge.QueueEnemySnapshot(); }
            if (!isHost && session.connected() && nowE - enemySnapAt > 2000) { enemySnapAt = nowE; bridge.QueueEnemySnapshot(true); }
            if (auto v = bridge.TakeEnemyOut(); !v.empty()) session.SendEnemyStates(v);
            for (const auto& d : bridge.TakeDamageOut()) session.SendEnemyDamage(d);
        }
        if (auto picked = TakePickedUp(); !picked.empty()) bridge.QueueNamePickups(std::move(picked));
        {   // attack hook records (friendly fire): logged twice a second
            static ULONGLONG atkAt = 0;
            if (now - atkAt > 500) { atkAt = now; uint32_t lost = 0; if (auto recs = TakeAttackRecords(&lost); !recs.empty() || lost) bridge.QueueLogAttacks(std::move(recs), lost); }
        }
        // Our own player's visible-mesh set (hood up/down and the like): tell the other PC when it changes.
        static ULONGLONG maskAt = 0; static uint32_t lastMask = ~0u; static int lastCount = -2;
        if (cloneEnabled && session.connected() && (now - maskAt > 1000 || resendMask)) {
            maskAt = now;
            int cnt = -1; uint32_t mk = bridge.ReadMeshMask(0, &cnt);
            if (cnt > 0 && (mk != lastMask || cnt != lastCount || resendMask || now % 30000 < 1000)) {
                resendMask = false;
                lastMask = mk; lastCount = cnt;
                WorldEvent we; we.eventId = kWorldMeshMask; we.args.resize(5); we.args[0] = static_cast<uint8_t>(cnt); std::memcpy(we.args.data() + 1, &mk, 4);
                session.SendWorldEvent(we);
            }
        }
        for (const auto& [sid, name] : bridge.TakePickupOut()) {
            if (!session.connected()) continue;
            WorldEvent we; we.eventId = kWorldPickupTaken; we.args = PickupArgs(sid, name);
            session.SendWorldEvent(we);
        }
        if (uint32_t w = CheckpointWrites(); w != cpWritesSeen) {
            cpWritesSeen = w;
            Log("checkpoint: written (#%u, task '%s')", w, bridge.CurrentTask().c_str());
            if (isHost && session.peerCount() > 0) session.SendCheckpointWritten({w, bridge.CurrentTask()});
        }
        if (uint32_t r = CheckpointRestarts(); r != cpRestartsSeen) {
            cpRestartsSeen = r;
            Log("checkpoint: restart (#%u)", r);
            if (!isHost) ownRestartAt = GetTickCount64();
            if (restartsToIgnore) { --restartsToIgnore; Log("m7: restart #%u was asked for by the host, not reported back", r); }
            else if (session.connected()) session.SendCheckpointRestart({r, isHost ? RestartReason::HostRestarted : RestartReason::PartnerDied});
        }
        static const bool actionsReady = PartnerActionsInit(); (void)actionsReady;   // the search takes a moment: here, not in a frame of the game
        {   // Pause menus of both players (core/pauserule.h, mod/pause_control.h)
            const ULONGLONG pt = GetTickCount64();
            const bool linked = (isHost ? session.peerCount() > 0 : session.connected()) && PauseControlInit();
            if (!linked) { partnerMenu = false; ownMenuSent = -1; }
            const bool ownMenu = PauseMenuOpen() == 1;
            if (linked && ownMenuSent != static_cast<int>(ownMenu)) {
                ownMenuSent = ownMenu;
                session.SendPaused({static_cast<uint8_t>(ownMenu), static_cast<uint8_t>(pauseMode)});
                Log("pause: told the partner our pause menu is %s", ownMenu ? "open" : "closed");
            }
            const PauseEffect e = DecidePause(pauseMode, {linked, ownMenu, partnerMenu});
            // Held by the partner's pause, the game does not open our menu. Start, Esc or a lost focus let it go for a moment.
            const bool front = bridge.GameWindowFocused();
            bool menuKey = front && (GetAsyncKeyState(VK_ESCAPE) & 0x8000);
            if (XINPUT_STATE xs{}; !menuKey && xinput && xinput(0, &xs) == ERROR_SUCCESS) menuKey = (xs.Gamepad.wButtons & XINPUT_GAMEPAD_START) != 0;
            if (front || !e.stopWorld) focusAsked = false;
            if (e.stopWorld && pt >= letMenuUntil) {
                if (menuKeyWas && !menuKey) { letMenuUntil = pt + 1500; pressStartAt = pt + 200; Log("pause: our player asks for the menu"); }   // on release, so the press below is a new one
                else if (!front && !focusAsked) { focusAsked = true; letMenuUntil = pt + 1500; }   // the game opens its menu by itself, if the player wants that
            }
            menuKeyWas = menuKey;
            if (!e.stopWorld) letMenuUntil = pressStartAt = 0;
            if (pressStartAt && pt >= pressStartAt) { pressStartAt = 0; InputScriptAdd("press start"); }
            PauseStopWorld(bridge, e.stopWorld && pt >= letMenuUntil);
            PauseRunBehindMenu(e.runBehindMenu);
            if (e.runBehindMenu) bridge.QueueBlockOwnControls();
            PauseForceFocusSetting(bridge, e.noFocusPause);
            bridge.worldStopped_ = e.worldStopped;
            pauseNow = e;
            if (const auto p = bridge.IsPaused(); p && static_cast<int>(*p || e.worldStopped) != pausedSeen) {
                const bool first = pausedSeen < 0;
                pausedSeen = *p || e.worldStopped;
                if (!first) Log("m7: local game %s", pausedSeen ? "paused" : "resumed");
            }
        }

        auto self = bridge.ReadLocalPlayer(tick);
        {   // co-op pop-ups only once a player is loaded in a chapter (not on the logos or the title screen)
            std::string w = Lower(bridge.CurrentChapterWorld());
            OverlaySetInGame(self.has_value() && !w.empty() && w != "world-game-start");
        }
        std::wstring downText; float downProgress = -1.f;
        if (syncDowned) {
            const bool linked = isHost ? session.peerCount() == 1 : session.connected();
            const uint32_t restarts = CheckpointRestarts();
            if (!self || !linked || bridge.InCinematic() || restarts != downRestartsSeen) downed.Reset();
            downRestartsSeen = restarts;
            DownIn in;
            in.now = now; in.usable = self && linked && pausedSeen != 1; in.health = bridge.OwnHealth();
            if (auto p = remote.find(isHost ? 1 : 0); linked && self && p != remote.end() && !bridge.cloneApart_.load() && !bridge.InCinematic()) {
                in.partner = p->second.down; in.distance = Distance(p->second.pos, self->pos);
            }
            in.held = bridge.GameWindowFocused() && (GetAsyncKeyState(reviveKey) & 0x8000);
            if (XINPUT_STATE xs{}; xinput && xinput(0, &xs) == ERROR_SUCCESS && (xs.Gamepad.wButtons & XINPUT_GAMEPAD_Y)) in.held = true;
            if (pauseNow.runBehindMenu) in.held = false;   // our controls are off
            DownOut o = downed.Tick(in);
            if (o.event) Log("downed: %s (health %d, partner %.1f m away)", o.event, in.health, in.distance > 1e8f ? -1.f : in.distance);
            if (in.partner.known || downed.Active()) downOrderUntil = now + 1000;   // a second longer, so that everything is let go
            if (self && now < downOrderUntil) bridge.OrderDown(o);
            downText = o.text; downProgress = o.progress;
            if (auto at = downText.find(L"{key}"); at != std::wstring::npos) downText.replace(at, 5, reviveLabel + L" (Y)");
        }
        if (self) {
            self->character = myCharacter;
            if (syncDowned) self->down = downed.Wire();
            if (bool mv = (self->flags & kMoving) != 0; mv != selfMovingLogged) { selfMovingLogged = mv; Log("self: %s (stick world %.2f %.2f)", mv ? "moving" : "stopped", self->moveX, self->moveZ); }
            if (now - lastSend >= 50) { session.SendPlayerState(*self); lastSend = now; }
            if (isHost) gate.ReportPosition(0, self->pos);
        }

        if (isHost) {
            auto o = bridge.CurrentObjective();
            if (o && (!objective || o->id != objective->id || o->isTransition != objective->isTransition)) {
                objective = o;
                session.SendObjective(*o);
                if (o->isTransition && session.peerCount()) {
                    gate.Begin(*o);
                    Log("transition held until everyone arrives");
                }
            }
            // Holding the engine's level load needs a hook (see docs/ROADMAP.md, M4).
            if (gate.active() && gate.Ready(dt)) Log("transition released");
        }

        // Hold-to-teleport input (keyboard when focused, or controller).
        bool pressed = false;
        if (bridge.GameWindowFocused() && (GetAsyncKeyState(holdKey) & 0x8000)) pressed = true;
        if (xinput && holdPad) {
            XINPUT_STATE xs{};
            if (xinput(0, &xs) == ERROR_SUCCESS && (xs.Gamepad.wButtons & holdPad)) pressed = true;
        }
        if (pressMode) { if (pressed && !prevPressed) toggled = !toggled; prevPressed = pressed; pressed = toggled; }

        // No teleport prompt while a cinematic plays: it owns the characters. None while the partner is in another
        // section either: their spot is in a level we don't have (the F9 section jump is the way there).
        if (pauseNow.text == PauseEffect::Text::PartnerPaused) OverlaySetPrompt(L"Your partner paused the game. Everyone must continue.", -1);
        else if (pauseNow.text == PauseEffect::Text::GameGoesOn) OverlaySetPrompt(L"The game goes on: your partner is still playing.", -1);
        else if (!downText.empty()) OverlaySetPrompt(downText, downProgress);
        else if (self && session.connected() && !bridge.InCinematic() && !bridge.cloneApart_.load()) {
            TeleportController::Inputs in;
            in.dt = dt;
            in.selfPos = self->pos;
            in.holdPressed = pressed;
            in.inCombat = bridge.InCombat();
            in.dead = self->flags & 8;
            in.objective = (!isHost && objective) ? &*objective : nullptr;
            auto anchor = remote.find(isHost ? 1 : 0);
            if (anchor != remote.end()) { in.anchorPos = anchor->second.pos; in.anchorValid = true; }

            if (teleporter.Update(in)) {
                toggled = false;
                if (isHost && anchor != remote.end()) {
                    bridge.TeleportLocalPlayer(ComputeTeleportTarget(anchor->second.pos, anchor->second.yaw, nullptr, 0, tc));
                } else {
                    session.SendTeleportRequest();
                }
                OverlayCue(1);
            }
            auto st = teleporter.state();
            const std::wstring verb = pressMode ? L"Press " : L"Hold ";
            if (st == PromptState::Available) OverlaySetPrompt(verb + keyLabel + L" to teleport to your partner", -1);
            else if (st == PromptState::Charging) OverlaySetPrompt(verb + keyLabel + L" to teleport to your partner", teleporter.progress());
            else if (st == PromptState::Blocked) OverlaySetPrompt(std::wstring(L"Teleport unavailable: ") + Wide(teleporter.reason()), -1);
            else OverlayClearPrompt();
            if (st == PromptState::Available && prevPrompt == PromptState::Hidden) OverlayCue(0);
            prevPrompt = st;
        } else {
            OverlayClearPrompt();
        }

        // Section sync (core/sections.h): track and save this PC's story section, send it, and offer the partner's.
        if (sectionSync) {
            Section cur{Lower(bridge.CurrentChapterWorld()), bridge.CurrentTask()};
            if (cur.world == "world-game-start") cur = {};   // the title screen is no section to offer or record
            if (!cur.valid()) mySection = {};
            else if (!cur.sameAs(mySection)) {
                mySection = cur;
                SectionFindIds(mySection);   // from the names; the live read below confirms them
                if (explored.Visit(cur)) explored.Save(Narrow(dir + L"tlou2-coop\\explored.txt"));
                bridge.QueueReadSectionIds();
                lastSectionSend = 0;
                if (sectionJumped) { sectionJumped = false; selfRedressAt = now + 3000; }
                // A new task can respawn the story companion with her AI on; the passive set-up ran only once
                // (QueueCompanionHidden), so the 2 s re-hide now redoes it.
                bridge.companionLogged_ = false;
            }
            {   // the ids arrive from a script call once read
                std::lock_guard lk(bridge.sectionMu_);
                if (bridge.sectionIdsTask_ == mySection.task && (bridge.sectionFindA_ || bridge.sectionFindB_) && (mySection.findA != bridge.sectionFindA_ || mySection.findB != bridge.sectionFindB_)) {
                    Log("section: live ids differ from the name hashes; using the live ones");
                    mySection.findA = bridge.sectionFindA_; mySection.findB = bridge.sectionFindB_; lastSectionSend = 0;
                }
            }
            bool linked = session.connected() && (!isHost || session.peerCount() > 0);
            if (linked && mySection.valid() && now - lastSectionSend >= 10000) {
                lastSectionSend = now;
                WorldEvent we; we.eventId = kWorldSection; we.args = SectionArgs(mySection);
                session.SendWorldEvent(we);
            }
            if (!linked) partnerSection = {};
            bool keyDown = sectionKey && bridge.GameWindowFocused() && (GetAsyncKeyState(sectionKey) & 0x8000);
            bool press = (keyDown && !sectionKeyPrev) || sectionCmdPress;
            sectionKeyPrev = keyDown; sectionCmdPress = false;
            SectionWhere where = explored.Classify(mySection, partnerSection);
            bool apart = (partnerSection.valid() && mySection.valid() && !partnerSection.sameAs(mySection)) || bridge.PartnerFar();
            if (apart != bridge.cloneApart_.load()) {
                bridge.cloneApart_ = apart;
                Log("section: %s", apart ? "partner in another section: their clone hidden and not driven here" : "same section again: clone back");
                if (bridge.cloneDrive_) bridge.QueuePlayerShow(1, !apart);
            }
            if (sectionPrompt.Update(now, mySection, partnerSection, where, press)) {
                Section t = sectionPrompt.target();
                if (partnerSection.sameAs(t) && (partnerSection.findA || partnerSection.findB)) { t.findA = partnerSection.findA; t.findB = partnerSection.findB; }
                if (!t.findA && !t.findB) SectionFindIds(t);
                if (t.findA || t.findB) {
                    Log("section: going to the partner's section '%s' / '%s' (%s)", t.world.c_str(), t.task.c_str(), where == SectionWhere::Explored ? "explored before" : "unexplored, confirmed");
                    OverlayNotify(L"Going to your partner's section");
                    bridge.QueueJumpToSection(t.findA, t.findB);
                    sectionJumped = true;
                } else {
                    Log("section: can't go to '%s' / '%s': its task ids did not come with it", t.world.c_str(), t.task.c_str());
                    OverlayNotify(L"Can't go to your partner's section yet (its task is unknown)");
                }
            }
            auto ss = sectionPrompt.state();
            const std::wstring sk = Wide(cfg.get("sync", "SectionKey", "F9"));
            const std::wstring offer = L"Your partner is in a different section of the game. Press " + sk + L" to go to their section.";
            const std::wstring confirm = L"This area is beyond anywhere you've explored before. Do you still wish to continue? Press " + sk + L" again.";
            if (ss != prevSectionState) {
                if (ss == SectionPrompt::State::Offer) { OverlayNotify(offer); Log("section: offering '%s' / '%s' (%s)", sectionPrompt.target().world.c_str(), sectionPrompt.target().task.c_str(), where == SectionWhere::Explored ? "explored" : "unexplored"); }
                if (ss == SectionPrompt::State::Confirm) { OverlayNotify(confirm); Log("section: asked to confirm an unexplored section"); }
                prevSectionState = ss;
            }
            if (ss == SectionPrompt::State::Offer) OverlaySetPrompt(offer, -1);
            else if (ss == SectionPrompt::State::Confirm) OverlaySetPrompt(confirm, -1);
        }

        if (!mainHooked) mainHooked = MainThreadInit();

        // Command file: lets a developer drive tests without touching the game window.
        bool cmdTeleport = false;
        if (now - lastCmdPoll >= 500) {
            lastCmdPoll = now;
            std::wstring cmdPath = dir + L"tlou2-coop\\cmd.txt";
            Ini cmd;
            if (GetFileAttributesW(cmdPath.c_str()) != INVALID_FILE_ATTRIBUTES) {
                std::string text;
                if (FILE* f = _wfopen(cmdPath.c_str(), L"rb")) {
                    static char b[16384]; size_t n = fread(b, 1, sizeof(b) - 1, f); fclose(f); text.assign(b, n);
                }
                DeleteFileW(cmdPath.c_str());
                // One command per line (or ';'). Input lines queue up and play in order.
                for (char& c : text) if (c == ';' || c == '\r') c = '\n';
                for (auto& raw : SplitList(text, '\n')) {
                    std::string line = Lower(Trim(raw));
                    Log("command: %s", line.c_str());
                    if (HandleToggle(line, bridge) || HandleCombatCommand(line)) {}   // "<switch> on|off" for the simple clone switches
                    else if (line == "teleport") cmdTeleport = true;
                    else if (line == "modules") LogInputModules();
                    else if (line == "inputstats") InputLogStats();
                    else if (line == "fiberstats") FiberLogStats();
                    else if (line == "buddy") bridge.QueueBuddyReport();
                    else if (line == "levels") bridge.DumpLevels();
                    else if (line == "tasks") bridge.DumpTasks();
                    else if (line == "spawnlist") bridge.QueueSpawnListDump();
                    else if (line.rfind("native ", 0) == 0) bridge.QueueNativeCall(line.substr(7));
                    else if (line == "scriptctx") bridge.QueueScriptContextReport();
                    else if (line == "links") bridge.QueuePlayerLinks();
                    else if (line == "hideplayer") bridge.QueuePlayerVisible(false);
                    // Reverse puppet: this PC's story companion follows the (hidden) local
                    // player, so the partner sees the companion where they move.
                    else if (line == "selfpuppet on") { selfPuppet = true; bridge.QueuePlayerVisible(false); SetSelfPuppetMarker(dir, true); Log("selfpuppet: on"); }
                    else if (line == "selfpuppet off") { selfPuppet = false; bridge.ReleasePuppet(); bridge.QueuePlayerVisible(true); SetSelfPuppetMarker(dir, false); Log("selfpuppet: off"); }
                    else if (line == "showplayer") bridge.QueuePlayerVisible(true);
                    else if (line == "showall") bridge.QueueShowAllAttachables();
                    else if (line == "attachowners") bridge.QueueAttachOwners();
                    else if (line == "showcompanion") bridge.QueueShowCompanion();
                    else if (line.rfind("openfiles", 0) == 0) {
                        // Read-only: which files this process has open (e.g. mounted .psarc archives).
                        std::string flt = line.size() > 10 ? Trim(line.substr(10)) : std::string();
                        int n = 0;
                        for (uintptr_t hv = 4; hv < 0x20000; hv += 4) {
                            HANDLE fh = reinterpret_cast<HANDLE>(hv);
                            if (GetFileType(fh) != FILE_TYPE_DISK) continue;
                            wchar_t wp[1024];
                            DWORD len = GetFinalPathNameByHandleW(fh, wp, 1024, 0);
                            if (!len || len >= 1024) continue;
                            char p[2048]; WideCharToMultiByte(CP_UTF8, 0, wp, -1, p, sizeof(p), nullptr, nullptr);
                            std::string s = p, low = s;
                            for (auto& ch : low) ch = static_cast<char>(tolower(static_cast<unsigned char>(ch)));
                            if (!flt.empty() && low.find(flt) == std::string::npos) continue;
                            Log("openfile %llx %s", static_cast<unsigned long long>(hv), s.c_str()); ++n;
                        }
                        Log("openfiles: %d matching '%s'", n, flt.c_str());
                    }
                    else if (line.rfind("keepload ", 0) == 0) { keepLoad = Trim(line.substr(9)); Log("keepload: %s", keepLoad.c_str()); }
                    else if (line == "keepload") { keepLoad.clear(); Log("keepload: off"); }
                    else if (line.rfind("copymem ", 0) == 0) {   // copymem <hex dst> <hex src> <bytes>: research only
                        std::istringstream ss(line.substr(8)); std::string d, s; size_t n = 0; ss >> d >> s >> n;
                        uintptr_t dst = std::stoull(d, nullptr, 16), src = std::stoull(s, nullptr, 16);
                        n = std::min<size_t>(n, 64);
                        uint8_t buf[64]; SIZE_T got = 0, put = 0;
                        bool ok = n && ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<void*>(src), buf, n, &got) && got == n &&
                                  WriteProcessMemory(GetCurrentProcess(), reinterpret_cast<void*>(dst), buf, n, &put) && put == n;
                        Log("copymem %llx <- %llx (%zu bytes): %s", static_cast<unsigned long long>(dst), static_cast<unsigned long long>(src), n, ok ? "ok" : "FAILED");
                    }
                    else if (line.rfind("poke32 ", 0) == 0) {   // poke32 <hex addr> <value>: research only
                        std::istringstream ss(line.substr(7)); std::string a, v; ss >> a >> v;
                        uintptr_t addr = std::stoull(a, nullptr, 16); uint32_t val = static_cast<uint32_t>(std::stoul(v, nullptr, 0));
                        SIZE_T n = 0;
                        bool ok = WriteProcessMemory(GetCurrentProcess(), reinterpret_cast<void*>(addr), &val, 4, &n) && n == 4;
                        Log("poke32 %llx = %u: %s", static_cast<unsigned long long>(addr), val, ok ? "ok" : "FAILED");
                    }
                    else if (line.rfind("peek ", 0) == 0) {   // peek <hex addr> [bytes]: read-only memory dump
                        std::istringstream ss(line.substr(5)); std::string a; size_t n = 64; ss >> a >> n;
                        uintptr_t addr = std::stoull(a, nullptr, 16); n = std::min<size_t>(n, 512);
                        std::vector<uint8_t> buf(n);
                        SIZE_T got = 0;
                        if (!ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<void*>(addr), buf.data(), n, &got)) { Log("peek %llx: unreadable", static_cast<unsigned long long>(addr)); }
                        for (size_t o = 0; o < got; o += 16) {
                            char hex[64] = {}; int p = 0;
                            for (size_t k = 0; k < 16 && o + k < got; ++k) p += snprintf(hex + p, sizeof(hex) - p, "%02x ", buf[o + k]);
                            Log("peek %llx: %s", static_cast<unsigned long long>(addr + o), hex);
                        }
                    }
                    else if (line.rfind("enginelog", 0) == 0) {   // enginelog off | all | <text filter>
                        std::string a = line.size() > 10 ? Trim(line.substr(10)) : std::string();
                        if (a.empty() || a == "off") SetEngineLog(0, ""); else if (a == "all") SetEngineLog(2, ""); else SetEngineLog(1, a);
                        Log("enginelog: %s", a.empty() ? "off" : a.c_str());
                    }
                    else if (line == "mounts") {
                        // Dearchiver mount list (head at rva 0x36A8658), as the game's own dump (sub_141271220)
                        // prints it: node+0 next, +64 file handle id, +184 char* mount point, +256 u16 order.
                        // Archive name: sub_14220DA60(*rva 0x383ED70, fh) -> entry; name at +104 (inline or pointer).
                        SIZE_T got = 0; uintptr_t node = 0;
                        ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<void*>(GameAddress(0x36A8658)), &node, 8, &got);
                        int n = 0;
                        for (; node && n < 200; ++n) {
                            uint8_t m[272] = {};
                            if (!ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<void*>(node), m, sizeof(m), &got)) break;
                            uintptr_t mp = *reinterpret_cast<uintptr_t*>(m + 184);
                            char point[128] = {};
                            if (mp) ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<void*>(mp), point, 127, &got);
                            Log("mount %d: at '%s' order %u fh %u", n, point, *reinterpret_cast<uint16_t*>(m + 256), *reinterpret_cast<uint32_t*>(m + 64));
                            node = *reinterpret_cast<uintptr_t*>(m);
                        }
                        Log("mounts: %d (dearchiver list)", n);
                        // GameLoading's mounted archives (game-loading.cpp): count at rva 0x9363E60, 16-byte
                        // entries at rva 0x9363E70 = {mount object*, flags}; object+8 = inline archive path.
                        uint64_t cnt = 0;
                        ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<void*>(GameAddress(0x9363E60)), &cnt, 8, &got);
                        for (uint64_t k = 0; k < cnt && k < 100; ++k) {
                            uintptr_t obj = 0;
                            ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<void*>(GameAddress(0x9363E70) + 16 * k), &obj, 8, &got);
                            char path[200] = {};
                            if (obj) ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<void*>(obj + 8), path, 199, &got);
                            const char* tail = std::strstr(path, "main/");
                            Log("archive %llu: %s", static_cast<unsigned long long>(k), obj ? (tail ? tail + 5 : path) : "(empty)");
                        }
                    }
                    else if (line.rfind("findwant ", 0) == 0) {
                        // LoadRegistry (*rva 0x3603788): want lists at +0 and +168, each {u32 count; ...; WantLoadInfo** at +8}.
                        // WantLoadInfo: +8 sid, +32 u16 type, +34 flags. Read-only.
                        std::string nm = Trim(line.substr(9));
                        uint64_t sid = 0xcbf29ce484222325ull; for (unsigned char ch : nm) { sid ^= ch; sid *= 0x100000001b3ull; }
                        uintptr_t reg = 0; SIZE_T got = 0;
                        ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<void*>(GameAddress(0x3603788)), &reg, 8, &got);
                        int hits = 0;
                        for (int li = 0; li < 2 && reg; ++li) {
                            uintptr_t lst = reg + (li == 0 ? 168 : 0);
                            uint32_t cnt = 0; uintptr_t arr = 0;
                            ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<void*>(lst), &cnt, 4, &got);
                            ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<void*>(lst + 8), &arr, 8, &got);
                            for (uint32_t k = 0; k < cnt && k < 4096; ++k) {
                                uintptr_t e = 0; uint8_t w[40] = {};
                                if (!ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<void*>(arr + 8 * k), &e, 8, &got) || !e) continue;
                                if (!ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<void*>(e), w, 40, &got)) continue;
                                if (*reinterpret_cast<uint64_t*>(w + 8) != sid) continue;
                                ++hits;
                                Log("findwant: '%s' in list %s entry %llx type %u flags %02x def %llx", nm.c_str(), li == 0 ? "+168" : "+0",
                                    static_cast<unsigned long long>(e), *reinterpret_cast<uint16_t*>(w + 32), w[34],
                                    static_cast<unsigned long long>(*reinterpret_cast<uint64_t*>(w + 16)));
                            }
                            Log("findwant: list %s has %u wants", li == 0 ? "+168" : "+0", cnt);
                        }
                        if (!hits) Log("findwant: '%s' not wanted", nm.c_str());
                    }
                    else if (line == "companion off" || line == "companion on") {
                        companionOff = line == "companion off";
                        std::wstring mk = dir + L"tlou2-coop\\companion.off";
                        if (companionOff) { if (HANDLE fh = CreateFileW(mk.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr); fh != INVALID_HANDLE_VALUE) CloseHandle(fh); }
                        else DeleteFileW(mk.c_str());
                        if (companionOff && selfPuppet) { selfPuppet = false; bridge.ReleasePuppet(); SetSelfPuppetMarker(dir, false); Log("selfpuppet: off (companion off)"); }
                        bridge.QueueCompanionHidden(companionOff);
                    }
                    else if (line == "voxnames") bridge.QueueVoxNames();
                    else if (line.rfind("rehome ", 0) == 0) {   // rehome <spawner> <level name>
                        std::istringstream ss(line.substr(7)); std::string sp, lv; ss >> sp >> lv;
                        if (!sp.empty() && !lv.empty()) bridge.QueueRehome(sp, lv);
                    }
                    else if (line.rfind("treeof", 0) == 0) bridge.QueueTreeOf(line.size() > 7 ? Trim(line.substr(7)) : std::string());
                    else if (line.rfind("reparent ", 0) == 0) {   // reparent <spawner> [mgr offset, default 448]
                        std::istringstream ss(line.substr(9)); std::string sp; int off = 448; ss >> sp >> off;
                        bridge.QueueTreeOf(sp, off);
                    }
                    else if (line.rfind("body ", 0) == 0) {   // body <spawner> <look>
                        std::istringstream ss(line.substr(5)); std::string sp, lk; ss >> sp >> lk;
                        if (!sp.empty() && !lk.empty()) bridge.QueueRemoteBody(sp, lk);
                    }
                    else if (line.rfind("npcstate ", 0) == 0) {   // npcstate <npc> [faction to set]
                        std::istringstream ss(line.substr(9)); std::string sp; int f = -1; ss >> sp >> f;
                        if (!sp.empty()) bridge.QueueNpcState(sp, f);
                    }
                    else if (line.rfind("spawnlook ", 0) == 0) {   // spawnlook <spawner> <look>
                        std::istringstream ss(line.substr(10)); std::string sp, lk; ss >> sp >> lk;
                        if (!sp.empty() && !lk.empty()) bridge.QueueSpawnWithLook(sp, lk);
                    }
                    else if (line == "lookstate") bridge.QueueLookState();
                    else if (line == "players") bridge.QueuePlayerTable();
                    else if (line == "activecount") bridge.ActiveCount();
                    else if (line.rfind("trace ", 0) == 0) {   // trace <name>|off: natives the scripts call on <name>
                        std::string who = Trim(line.substr(6));
                        auto fnvt = [](const std::string& t) { uint64_t h = 0xcbf29ce484222325ull; for (unsigned char ch : t) { h ^= ch; h *= 0x100000001b3ull; } return h; };
                        NativeTraceStart(who == "off" ? 0 : fnvt(who));
                        Log("trace: %s", who == "off" ? "off" : ("natives called on '" + who + "'").c_str());
                    }
                    else if (line == "tracedump") {
                        HMODULE exe = GetModuleHandleW(nullptr);
                        auto rows = NativeTraceDump();
                        std::string outs;
                        for (auto& [o, n] : rows) { char b[64]; snprintf(b, sizeof(b), " obj+%llx:%u", static_cast<unsigned long long>(o - reinterpret_cast<uintptr_t>(exe)), n); outs += b; }
                        Log("tracedump: %zu natives%s", rows.size(), outs.c_str());
                    }
                    else if (line == "padmirror on" || line == "padmirror off") {
                        bridge.padMirror_ = line == "padmirror on";
                        uintptr_t s2 = bridge.JoypadSlot(2), s3 = bridge.JoypadSlot(3);
                        Log("padmirror: %s (slot 2 %p, slot 3 %p)", bridge.padMirror_ ? "on" : "off", reinterpret_cast<void*>(s2), reinterpret_cast<void*>(s3));
                    }
                    else if (line.rfind("dumpslot ", 0) == 0) {   // dumpslot <slot> <name>: raw joypad slot to tlou2-coop\<name>.bin
                        std::istringstream ds(line.substr(9)); int sl = 2; std::string nm; ds >> sl >> nm;
                        uintptr_t a = bridge.JoypadSlot(sl);
                        static uint8_t buf[0x2570]; SIZE_T n = 0;
                        if (a && !nm.empty() && ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<void*>(a), buf, sizeof(buf), &n)) {
                            if (FILE* f = _wfopen((dir + L"tlou2-coop\\" + Wide(nm) + L".bin").c_str(), L"wb")) { fwrite(buf, 1, n, f); fclose(f); }
                            Log("dumpslot: slot %d -> %s.bin (%zu bytes)", sl, nm.c_str(), static_cast<size_t>(n));
                        }
                    }
                    else if (line == "padbits on" || line == "padbits off") { bridge.logPadBits_ = line == "padbits on"; Log("padbits: %s", bridge.logPadBits_ ? "on" : "off"); }
                    else if (line.rfind("combattest ", 0) == 0) {   // combattest <kind> [n|hex id] [ms]
                        std::istringstream ct(line.substr(11)); std::string kind, arg; unsigned ms = 3000; ct >> kind >> arg >> ms;
                        uint64_t v = 0; try { v = arg.empty() ? 0 : std::stoull(arg, nullptr, (kind == "draw" || kind == "grenade") ? 16 : 10); } catch (...) {}
                        bridge.CombatTest(kind, v, ms); Log("combattest: %s %llx for %u ms", kind.c_str(), static_cast<unsigned long long>(v), ms);
                    }
                    else if (line == "combatfire auto" || line == "combatfire pad" || line == "combatfire engine") { bridge.combatFireMode_ = line == "combatfire pad" ? 1 : line == "combatfire engine" ? 2 : 0; Log("%s", line.c_str()); }
                    else if (line == "combataim auto" || line == "combataim write" || line == "combataim pad") { bridge.combatAimMode_ = line == "combataim write" ? 1 : line == "combataim pad" ? 2 : 0; Log("%s", line.c_str()); }
                    else if (line.rfind("clonebuttons ", 0) == 0) { bridge.cloneButtonMask_ = std::stoull(Trim(line.substr(13)), nullptr, 16); Log("clonebuttons: mask %016llx", static_cast<unsigned long long>(bridge.cloneButtonMask_)); }
                    else if (line == "clonedrive on" || line == "clonedrive off") { bridge.cloneDrive_ = line == "clonedrive on"; if (!bridge.cloneDrive_) { SetCloneWorldStick(false, 0, 0); SetCloneRawStick(false, 0, 0); } Log("clonedrive: %s", bridge.cloneDrive_ ? "on (the other player's stick drives player 1)" : "off"); }
                    else if (line.rfind("clone ", 0) == 0) {   // clone <look>: spawn player 1 beside us wearing <look>
                        cloneLook = Trim(line.substr(6)); cloneStage = 1; cloneAuto = false; cloneAt = GetTickCount64();
                    }
                    else if (line.rfind("standdem ", 0) == 0) { bridge.standDemeanor_ = std::atoi(line.c_str() + 9); Log("standdem: %d", bridge.standDemeanor_); }
                    else if (line.rfind("playerlook ", 0) == 0) {   // playerlook <index> <look>
                        std::istringstream pl(line.substr(11)); unsigned idx = 1; std::string lk; pl >> idx >> lk;
                        if (!lk.empty()) { bridge.QueuePlayerLook(idx, lk); if (idx == 1) scheduleShows(GetTickCount64()); }
                    }
                    // redress: the fresh-spawn dressing on the existing clone. A look equal to the current one
                    // is ignored by the game (sub_140DBB490 compares with Player+384), so go through Ellie first.
                    else if (line == "redress") { bridge.QueuePlayerLook(1, "ellie-seattle"); redressAt = GetTickCount64() + 2500; Log("redress: Ellie first, then '%s'", cloneLook.c_str()); }
                    else if (line.rfind("playerjoy ", 0) == 0) {   // playerjoy <index> <joypad>
                        std::istringstream pj(line.substr(10)); unsigned idx = 1; int jp = 0; pj >> idx >> jp;
                        bridge.QueuePlayerJoypad(idx, jp);
                    }
                    else if (line.rfind("giveweapon", 0) == 0) {   // giveweapon [index] [name|-] [ammo]
                        std::istringstream gs(line.substr(10)); unsigned gi = 1; std::string gn; int ga = 30; gs >> gi >> gn >> ga;
                        if (gn == "-") gn.clear();
                        bridge.QueueGiveWeapon(gi, gn, ga);
                    }
                    else if (line.rfind("weaponinfo", 0) == 0) bridge.QueueWeaponInfo(1);
                    else if (line.rfind("meshdump ", 0) == 0) {   // meshdump <player index> <name>: draw-control entries to tlou2-coop\<name>.bin
                        std::istringstream md(line.substr(9)); unsigned mi = 1; std::string nm; md >> mi >> nm;
                        auto bytes = bridge.MeshEntries(mi);
                        if (!nm.empty() && !bytes.empty()) if (FILE* f = _wfopen((dir + L"tlou2-coop\\" + Wide(nm) + L".bin").c_str(), L"wb")) { fwrite(bytes.data(), 1, bytes.size(), f); fclose(f); }
                        Log("meshdump: player %u, %zu bytes -> %s.bin", mi, bytes.size(), nm.c_str());
                    }
                    else if (line.rfind("props", 0) == 0) bridge.QueuePlayerProps(line.size() > 6 ? static_cast<unsigned>(std::atoi(line.c_str() + 6)) : 1u);
                    else if (line.rfind("clonebody", 0) == 0) bridge.QueueCloneBody(line.size() > 10 ? static_cast<unsigned>(std::atoi(line.c_str() + 10)) : 1u);
                    else if (line.rfind("playershow ", 0) == 0) bridge.QueuePlayerShow(static_cast<unsigned>(std::atoi(line.c_str() + 11)));
                    else if (line.rfind("playertp ", 0) == 0) bridge.QueuePlayerBeside(static_cast<unsigned>(std::atoi(line.c_str() + 9)), 2.f);
                    else if (line.rfind("spawnplayer ", 0) == 0) {   // spawnplayer <index> <look>
                        std::istringstream sp(line.substr(12)); unsigned idx = 1; std::string art; sp >> idx >> art;
                        if (idx >= 1 && idx < 4 && !art.empty()) bridge.QueueSpawnPlayer(idx, art); else Log("spawnplayer: needs an index 1-3 and a look");
                    }
                    else if (line.rfind("speakermap", 0) == 0) {   // speakermap <from> <to> | speakermap clear
                        std::istringstream ss(line.substr(10)); std::string a, b; ss >> a >> b;
                        auto fnv = [](const std::string& s) { uint64_t h = 0xcbf29ce484222325ull; for (unsigned char ch : s) { h ^= ch; h *= 0x100000001b3ull; } return h; };
                        if (a == "clear" || a.empty()) { ClearSpeakerMap(); Log("speakermap: cleared"); }
                        else if (!b.empty()) { SetSpeakerMap(fnv(a), fnv(b)); Log("speakermap: %s -> %s", a.c_str(), b.c_str()); }
                    }
                    else if (line == "dialoglog on" || line == "dialoglog off") { SetDialogLog(line == "dialoglog on"); Log("%s", line.c_str()); }
                    else if (line.rfind("look ", 0) == 0) { std::string lk = Trim(line.substr(5)); bridge.StartLookSwap(lk, lookPackages(lk)); }
                    else if (line.rfind("unwant ", 0) == 0) {   // unwant <name> [times]
                        std::istringstream ss(line.substr(7)); std::string nm; int times = 1; ss >> nm >> times;
                        bridge.QueueUnwant(nm, std::clamp(times, 1, 2000));
                    }
                    else if (line.rfind("loadactor ", 0) == 0) bridge.QueueLoadActor(Trim(line.substr(10)));
                    else if (line.rfind("loadpkg ", 0) == 0) bridge.QueueLoadPackage(Trim(line.substr(8)), true);
                    else if (line.rfind("pkgloaded ", 0) == 0) bridge.QueueLoadPackage(Trim(line.substr(10)), false);
                    else if (line.rfind("selfoffset ", 0) == 0) { bridge.SetSelfOffset(std::stof(line.substr(11))); Log("selfoffset: %s m", line.substr(11).c_str()); }
                    else if (line.rfind("selfdirlead ", 0) == 0) { bridge.selfDirLead_ = std::stof(line.substr(12)); Log("selfdirlead: %s m", line.substr(12).c_str()); }
                    else if (line.rfind("selfspeed ", 0) == 0) {   // selfspeed <walk m/s> <run m/s> <gain>
                        std::istringstream ss(line.substr(10)); ss >> bridge.selfWalkSpeed_ >> bridge.selfRunSpeed_ >> bridge.selfSpeedGain_;
                        Log("selfspeed: walk %.2f run %.2f gain %.2f", bridge.selfWalkSpeed_, bridge.selfRunSpeed_, bridge.selfSpeedGain_);
                    }
                    else if (line.rfind("selfstyle ", 0) == 0) { bridge.selfStyle_ = std::stoi(line.substr(10)); Log("selfstyle: %d", bridge.selfStyle_); }
                    else if (line.rfind("remotescale ", 0) == 0) { bridge.remoteScale_ = std::stof(line.substr(12)); Log("remotescale: %.2f", bridge.remoteScale_); }
                    else if (line == "remotecatch on" || line == "remotecatch off") { bridge.remoteCatch_ = line == "remotecatch on"; Log("remotecatch: %s", line.substr(12).c_str()); }
                    else if (line == "remotesnap on" || line == "remotesnap off") { bridge.remoteSnap_ = line == "remotesnap on"; Log("remotesnap: %s", line.substr(11).c_str()); }
                    else if (line.rfind("bodyauto ", 0) == 0) { bodyAuto = Lower(Trim(line.substr(9))); Log("bodyauto: %s", bodyAuto.c_str()); }
                    else if (line.rfind("bodylook ", 0) == 0) { bodyLook = Trim(line.substr(9)); Log("bodylook: %s", bodyLook.c_str()); }
                    else if (line == "pickbody") bridge.RunPickBody();
                    else if (line == "remotedir on" || line == "remotedir off") { bridge.remoteDir_ = line == "remotedir on"; Log("remotedir: %s", line.substr(10).c_str()); }
                    else if (line == "selfdir on" || line == "selfdir off") { bridge.SetSelfDir(line == "selfdir on"); Log("selfdir: %s", line.substr(8).c_str()); }
                    else if (line.rfind("selfnudge ", 0) == 0) { bridge.SetSelfNudge(std::stof(line.substr(10))); Log("selfnudge: %s", line.substr(10).c_str()); }
                    else if (line.rfind("selflead ", 0) == 0) { bridge.SetSelfLead(std::stof(line.substr(9))); Log("selflead: %s m", line.substr(9).c_str()); }
                    else if (line == "nofade on" || line == "nofade off") { bridge.SetNoCameraFade(line == "nofade on"); Log("nofade: %s", line.substr(7).c_str()); }
                    else if (line == "demeanors") bridge.QueueDemeanorNames();
                    else if (line.rfind("npcarg ", 0) == 0) bridge.QueueResolveNpcArg(Trim(line.substr(7)));
                    else if (line.rfind("moveto ", 0) == 0 || line.rfind("movetox ", 0) == 0) {
                        bool owned = line.rfind("moveto ", 0) == 0;   // movetox: no script owner
                        std::istringstream ms(line.substr(owned ? 7 : 8)); std::string name; float m = 6.f; int motion = 1, goal = 0;
                        ms >> name >> m >> motion >> goal;
                        bridge.QueueMoveTo(name, m, motion, goal, owned);
                    }
                    else if (line == "release") bridge.ReleasePuppet();
                    // relay <addr> <port> <secret> | relay off: switch this run between the relay and LAN
                    // without touching coop.ini (a reload goes back to the ini's settings).
                    else if (line == "leaks") {   // per-reload growth audit (2026-10-19): live counts that must stay flat
                        DWORD pid = GetCurrentProcessId(), handles = 0; GetProcessHandleCount(GetCurrentProcess(), &handles);
                        int threads = 0, coopMods = 0;
                        if (HANDLE sn = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0); sn != INVALID_HANDLE_VALUE) {
                            THREADENTRY32 te{}; te.dwSize = sizeof(te);
                            for (BOOL ok = Thread32First(sn, &te); ok; ok = Thread32Next(sn, &te)) if (te.th32OwnerProcessID == pid) ++threads;
                            CloseHandle(sn);
                        }
                        if (HANDLE sn = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE, pid); sn != INVALID_HANDLE_VALUE) {
                            MODULEENTRY32W me{}; me.dwSize = sizeof(me);
                            for (BOOL ok = Module32FirstW(sn, &me); ok; ok = Module32NextW(sn, &me)) if (wcsstr(me.szModule, L"coop")) ++coopMods;
                            CloseHandle(sn);
                        }
                        size_t rwx = 0, rwxBytes = 0;
                        MEMORY_BASIC_INFORMATION mb{};
                        for (uintptr_t a = 0x10000; VirtualQuery(reinterpret_cast<void*>(a), &mb, sizeof(mb)) == sizeof(mb); a = reinterpret_cast<uintptr_t>(mb.BaseAddress) + mb.RegionSize) {
                            if (mb.State == MEM_COMMIT && mb.Type == MEM_PRIVATE && mb.Protect == PAGE_EXECUTE_READWRITE) { ++rwx; rwxBytes += mb.RegionSize; }
                            if (mb.RegionSize == 0) break;
                        }
                        PROCESS_MEMORY_COUNTERS_EX pm{}; GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pm), sizeof(pm));
                        int players = 0; for (unsigned i = 0; i < 4; ++i) if (bridge.HasPlayer(i)) ++players;
                        Log("leaks: threads %d, handles %lu, private %llu MB, RWX private regions %zu (%zu KB), trampoline slots %zu, coop modules %d, players %d, level packages %zu",
                            threads, handles, static_cast<unsigned long long>(pm.PrivateUsage >> 20), rwx, rwxBytes >> 10, TrampolineSlotsUsed(), coopMods, players, bridge.LoadedLevelCount());
                    }
                    else if (line.rfind("clonetheta ", 0) == 0) { bridge.cloneTheta_ = std::stof(line.substr(11)); Log("clonetheta: set to %.2f", bridge.cloneTheta_); }
                    else if (line == "worldstick on" || line == "worldstick off") { bridge.cloneWorldStick_ = line == "worldstick on"; if (!bridge.cloneWorldStick_) SetCloneWorldStick(false, 0, 0); Log("worldstick: %s", bridge.cloneWorldStick_ ? "on" : "off"); }
                    else if (line == "facesync on" || line == "facesync off") { bridge.cloneFaceSync_ = line == "facesync on"; Log("facesync: %s", bridge.cloneFaceSync_ ? "on" : "off"); }
                    else if (line == "standturnto body" || line == "standturnto camera") { bridge.cloneStandTurnToBody_ = line == "standturnto body"; Log("standturnto: %s", bridge.cloneStandTurnToBody_ ? "body" : "camera"); }
                    else if (line.rfind("standturnms ", 0) == 0) { bridge.cloneStandTurnMs_ = static_cast<unsigned>(atoi(line.c_str() + 12)); Log("standturnms: %u", bridge.cloneStandTurnMs_); }
                    else if (line.rfind("standturnstep ", 0) == 0) { bridge.cloneStandTurnStep_ = static_cast<float>(atof(line.c_str() + 14)); Log("standturnstep: %.2f rad", bridge.cloneStandTurnStep_); }
                    else if (line.rfind("jumptrace ", 0) == 0) { bridge.jumpTraceUntil_ = GetTickCount64() + 1000ull * static_cast<unsigned>(atoi(line.c_str() + 10)); Log("jumptrace: on"); }
                    else if (line == "facediff") { RequestFaceDiff(3); Log("facediff: next 3 forced updates"); }
                    else if (line == "faceptrs") Log("faceptrs:%s", FacePtrs().c_str());
                    else if (line == "joinpartner") { sectionCmdPress = true; Log("section: joinpartner (same as pressing the section key)"); }
                    else if (line == "sectionids") bridge.QueueReadSectionIds();
                    else if (line.rfind("gotosection ", 0) == 0) {   // gotosection <chapter without world-> <task>: test jump
                        std::istringstream gs(line.substr(12)); std::string ch, tk; gs >> ch >> tk;
                        auto fnv = [](const std::string& t) { uint64_t h = 0xcbf29ce484222325ull; for (unsigned char c : t) { h ^= c; h *= 0x100000001b3ull; } return h; };
                        if (!ch.empty() && !tk.empty()) { Log("section: gotosection '%s' / '%s'", ch.c_str(), tk.c_str()); bridge.QueueJumpToSection(fnv(ch), fnv(tk)); sectionJumped = true; }
                    }
                    else if (line.rfind("facelead ", 0) == 0) { bridge.cloneFaceLead_ = static_cast<float>(atof(line.c_str() + 9)); Log("facelead: %.2f s", bridge.cloneFaceLead_); }
                    else if (line.rfind("gesturedirect ", 0) == 0) bridge.QueueGestureDirect(1, std::stoull(line.substr(14), nullptr, 16));   // gesturedirect <0xid>: on player 1
                    else if (line.rfind("gestureev ", 0) == 0) {   // gestureev <0xid> [layer] [simple]: event straight to player 1
                        std::istringstream gs(line.substr(10)); std::string g, mode; int layer = 1; gs >> g >> layer >> mode;
                        bridge.QueueGestureEvent(1, std::stoull(g, nullptr, 16), layer, mode == "simple");
                    }
                    else if (line.rfind("gesture ", 0) == 0) {   // gesture <name|0xid> [player|player-2]: play an idle gesture (research)
                        std::istringstream gs(line.substr(8)); std::string g, who = "player-2"; gs >> g >> who;
                        uint64_t id = 0xcbf29ce484222325ull;
                        if (g.rfind("0x", 0) == 0) id = std::stoull(g, nullptr, 16); else for (unsigned char ch : g) { id ^= ch; id *= 0x100000001b3ull; }
                        bridge.QueuePlayGesture(who, id);
                    }
                    else if (line.rfind("facewatch", 0) == 0) {   // facewatch [ms] [ctl|glob]: who reads the clone's forced facing
                        std::istringstream fw(line.substr(9)); unsigned ms = 3000; std::string what; fw >> ms >> what;
                        auto slots = FaceWatchSlots(what != "glob", what != "ctl");
                        std::string err;
                        if (slots.empty()) Log("facewatch: nothing to watch (faceforce hook off or the clone's controller not seen yet)");
                        else if (HwWatchArm(slots, err)) { faceWatchUntil = GetTickCount64() + std::clamp(ms, 200u, 20000u); Log("facewatch: armed for %u ms on %s (%zu addresses)", ms, err.c_str(), slots.size()); }
                        else Log("facewatch: not armed: %s", err.c_str());
                    }
                    else if (line == "faceforce on" || line == "faceforce off" || line == "faceforce stored") {
                        bridge.cloneFaceForce_ = line != "faceforce off"; bridge.cloneFaceStored_ = line == "faceforce stored";
                        Log("faceforce: %s", bridge.cloneFaceStored_ ? "stored (her controller's stored facing, no globals)" : bridge.cloneFaceForce_ ? "on (force globals)" : "off");
                    }
                    else if (line.rfind("relay ", 0) == 0) {
                        std::istringstream rs(line.substr(6)); std::string a; rs >> a;
                        Hello h2; h2.playerName = cfg.get("session", "PlayerName", "Player"); h2.wanted = wanted;
                        if (a == "off") {
                            relayAddr.clear(); relaySecret.clear();
                            session.SetRelaySecret("");
                            bool ok = isHost ? session.StartHost(cfg.get("session", "SessionName", "TLOU2 Co-op"), port, static_cast<uint8_t>(cfg.getInt("session", "MaxPlayers", 2)))
                                             : session.StartClient(updateHost, port, h2);
                            Log("relay: off, back to LAN: %s", ok ? "ok" : "FAILED");
                        } else {
                            unsigned rp = kRelayDefaultPort; std::string sec; rs >> rp >> sec;
                            if (sec.size() < 8) Log("relay: secret must be 8+ characters");
                            else {
                                relayAddr = a; relayPort = static_cast<uint16_t>(rp); relaySecret = sec;
                                bool ok;
                                if (isHost) ok = session.StartHostViaRelay(cfg.get("session", "SessionName", "TLOU2 Co-op"), relayAddr, relayPort, static_cast<uint8_t>(cfg.getInt("session", "MaxPlayers", 2)), relaySecret);
                                else { session.SetRelaySecret(relaySecret); ok = session.StartClient(relayAddr, relayPort, h2); }
                                Log("relay: %s through %s:%u: %s", isHost ? "hosting" : "joining", relayAddr.c_str(), relayPort, ok ? "ok" : "FAILED");
                            }
                        }
                    }
                    else if (line.rfind("plotsim ", 0) == 0) { plotSimUntil = GetTickCount64() + 1000ull * std::stoul(Trim(line.substr(8))); Log("plotsim: test plot moment for %s s", Trim(line.substr(8)).c_str()); }
                    else if (line.rfind("dropbody ", 0) == 0) bridge.DropRemoteBody(Trim(line.substr(9)));
                    else if (line.rfind("puppet ", 0) == 0) {
                        std::string target = Trim(line.substr(7));
                        bridge.SetPuppetSpawner(target == "buddy" ? std::string() : target);
                        Log("puppet: now driving %s", target.c_str());
                    }
                    else if (line.rfind("spawned ", 0) == 0) {
                        std::istringstream ps(line.substr(8)); std::string name, mode; ps >> name >> mode;
                        if (mode == "far") bridge.QueueSpawned(name, true, 8.f);
                        else bridge.QueueSpawned(name, mode == "here");
                    }
                    else if (line.rfind("proc ", 0) == 0) {
                        std::istringstream ps(line.substr(5)); std::string addr, mode; ps >> addr >> mode;
                        bridge.QueueProcess(static_cast<uintptr_t>(std::stoull(addr, nullptr, 16)), mode == "here");
                    }
                    else if (line.rfind("spawners", 0) == 0) bridge.DumpSpawners(Trim(line.substr(8)));
                    else if (line == "cine") Log("cinematic: %s", bridge.InCinematic() ? "playing" : "not playing");
                    else if (line == "buddy here" && self) {
                        // 2 m to the player's right.
                        Vec3 p = {self->pos.x + std::cos(self->yaw) * 2.f, self->pos.y + 0.2f, self->pos.z - std::sin(self->yaw) * 2.f};
                        bridge.QueueBuddyTeleport(p, self->yaw);
                    }
                    else if (!InputScriptAdd(line)) Log("command not understood: %s", line.c_str());
                }
            }
        }

        // Solo test: teleport 3 m ahead through the engine. Proves M2 without a partner.
        bool testDown = cmdTeleport || (testKey && bridge.GameWindowFocused() && (GetAsyncKeyState(testKey) & 0x8000));
        if (testDown && !testWasDown && self) {
            TeleportTo t;
            t.yaw = self->yaw;
            t.pos = {self->pos.x + std::sin(self->yaw) * 3.f, self->pos.y + 0.2f, self->pos.z + std::cos(self->yaw) * 3.f};
            Log("test teleport from %.2f %.2f %.2f yaw %.2f", self->pos.x, self->pos.y, self->pos.z, self->yaw);
            bridge.TeleportLocalPlayer(t);
        }
        testWasDown = testDown;

        if (now - lastFiring >= 33) { lastFiring = now; bridge.PollFiring(); bridge.TickCombat(); }   // also samples the camera yaw sent for her facing (was 100 ms)
        bridge.TickPadMirror();
        bridge.TickCloneDrive();
        // Clone mode ([clone] Enabled): the other player is a real second player (player 1) on
        // this PC, wearing their look and driven by their stick and allowlisted buttons. The
        // story companion is hidden on the host except in cinematics (where the plot shows her);
        // the clone is hidden in cinematics instead. Respawned after a level load removes her.
        {   // the companion this game must hide is the character the partner plays (on their PC: the one they play)
            CharacterId c = isHost ? partnerChar : myCharacter;
            bridge.companionId_ = c == CharacterId::None ? 0 : CombatFnv(CharacterName(c));
        }
        if (cloneEnabled && now - lastCloneCheck >= 2000) {
            lastCloneCheck = now;
            bool linked = isHost ? session.peerCount() > 0 : session.connected();
            auto pack = bridge.CurrentWorldPack();
            bool chapter = !pack.empty() && pack != "world-game-start";
            // Wait for our own player: spawning player 1 during a level load (player 0 not there
            // yet) put the clone in slot 1 first, and the game asserted when player 0 spawned
            // (crash 11:17). Our player must have existed for 5 s.
            if (bridge.HasPlayer(0)) { if (!player0Since) player0Since = now; } else player0Since = 0;
            bool settled = player0Since && now - player0Since > 5000;
            if (linked && chapter && settled && cloneStage == 0) {
                // A partner that rejoins finds the clone still there (no respawn), so turn the
                // drive back on here too: without it the old NPC puppet took over story Dina (07:02).
                if (!bridge.cloneDrive_) { bridge.cloneDrive_ = true; bridge.ReleasePuppet(); Log("clone mode: partner back, clone drive on"); }
                // Once per mod start (an older clone may wear the wrong look), and again whenever a
                // level load has removed her.
                if (!cloneSetUp || !bridge.HasPlayer(1)) {
                    cloneSetUp = true;
                    std::string look = bodyLook;   // partner: the host's look
                    if (isHost) {
                        const CharacterInfo* info = roster.character(partnerChar);
                        look = info ? info->LookFor(Lower(pack)) : std::string();
                    }
                    if (look.empty()) look = "ellie-seattle";
                    cloneLook = look; cloneStage = 1; cloneAt = now; cloneAuto = true;
                    // A mod reload finds the clone from the last instance still there: dress that one
                    // instead of spawning another. Every reload spawned a new player 1 and orphaned the
                    // old one, until a state-script pool ran out and the game crashed (08:37, null+0x10
                    // in SsManager::OnSpawnStateScript after a day of reloads).
                    if (bridge.HasPlayer(1)) { cloneStage = 0; bridge.QueuePlayerShow(1); Log("clone mode: player 1 is still there from before the reload; keeping her as she is"); }   // re-dressing her on every reload lost her torso mesh (user 09:18)
                    bridge.cloneDrive_ = true;
                    bridge.DropRemoteBody();
                    Log("clone mode: spawning the other player as '%s'", look.c_str());
                }
                // Plot moments: a cinematic, or the story companion in a scripted anim or inside an
                // action pack (boost, door, squeeze; "trace dina" showed the level scripts polling
                // npc-is-in-scripted-anim? and npc-get-entered-ap-type on her). Then the story
                // companion does it herself and the clone steps aside; afterwards the clone takes
                // over from where she ended up.
                if (isHost && partnerChar != CharacterId::None) bridge.QueuePlotState(CharacterName(partnerChar));
                // npc-get-entered-ap-type gives 0 outside an action pack (sub_140636280), else the
                // type's name id. Cover is an action pack too; log every type seen so cover-like ones
                // can be told apart from traversal (boost, door, squeeze) and ignored.
                uint64_t apNow = bridge.plotAp_;
                if (apNow != lastApLogged || bridge.plotScripted_ != lastScriptedLogged) {
                    lastApLogged = apNow; lastScriptedLogged = bridge.plotScripted_;
                    Log("plot: companion scripted anim %d, action pack type %016llx", static_cast<int>(lastScriptedLogged), static_cast<unsigned long long>(apNow));
                }
                // Action packs (enum in the exe: Cover, Traversal, Cinematic, Turret, Perch, Vehicle,
                // Leap, Horse, Pullout, Entry, Positional, Search) are off as a trigger by default:
                // the query returns an id per pack instance rather than its type, so cover cannot be
                // told apart, and the companion's boosts and doors play as scripted anims anyway.
                // plotsim <s>: a test plot moment for that long (the swap without waiting for the story).
                bool plotMove = isHost && (now < plotSimUntil || bridge.plotScripted_ || (useActionPacks && apNow != 0 && !ignoredAps.count(apNow)));
                bool cine = bridge.InCinematic() || plotMove;
                if (cloneCineShown && !cine && isHost) bridge.QueuePlayerToBuddy(1);
                if (isHost && bridge.plotEndReady_.exchange(false)) {
                    TeleportTo t;
                    { std::lock_guard lk(bridge.cloneMu_); t.pos = bridge.plotEndPos_; t.yaw = bridge.plotEndYaw_; }
                    for (auto& [slot, st] : remote) session.SendTeleportTo(slot, t);
                    Log("clone mode: plot moment over, partner sent to the companion's spot %.1f %.1f %.1f", t.pos.x, t.pos.y, t.pos.z);
                }
                // Dialogue: the other player's character speaks from the clone (process user id
                // 'player-2', set at spawn; get-object-health on it read the clone's 100 against
                // the host's 83, 10:55). In cinematics the story characters speak for themselves.
                auto fnv64 = [](const std::string& t) { uint64_t h = 0xcbf29ce484222325ull; for (unsigned char ch : t) { h ^= ch; h *= 0x100000001b3ull; } return h; };
                if (bridge.HasPlayer(1) && (cine != cloneSpeechCine || !cloneSpeechSet)) {
                    cloneSpeechSet = true; cloneSpeechCine = cine;
                    std::vector<std::string> who;
                    if (isHost) { if (partnerChar != CharacterId::None) who.push_back(CharacterName(partnerChar)); }
                    else who = bridge.hostSpeakers_;
                    for (const auto& w : who) SetSpeakerMap(fnv64(w), fnv64(cine ? w : std::string("player-2")));
                    Log("clone mode: %zu speaker(s) now play from %s", who.size(), cine ? "themselves (cinematic)" : "the clone");
                }
                if (cine != cloneCineShown) {
                    cloneCineShown = cine;
                    bridge.QueuePlayerShow(1, !cine);
                    if (isHost) bridge.QueueCompanionHidden(!cine, true);
                    Log("clone mode: %s", cine ? (plotMove ? "companion plot move (scripted anim or action pack), story companion shown, clone hidden" : "cinematic, story companion shown, clone hidden") : "gameplay, clone shown, story companion hidden");
                } else if (isHost && !cine) bridge.QueueCompanionHidden(true, true);
            }
            if (!linked && bridge.cloneDrive_) { bridge.cloneDrive_ = false; SetCloneWorldStick(false, 0, 0); SetCloneRawStick(false, 0, 0); }
        }
        // clone <look>: want the look's packages, spawn player 1 with it once they are in, teleport her beside us, then
        // show her meshes. The packages load slowly or not at all while the game is in the background.
        if (redressAt && now >= redressAt) { redressAt = 0; bridge.QueuePlayerShow(1); if (!cloneLook.empty()) bridge.QueuePlayerLook(1, cloneLook); scheduleShows(now); }
        if (bodyPollUntil && now >= bodyPollAt) {
            bodyPollAt = now + 500;
            int t = bridge.meshTotal_.load(), v = bridge.meshVisible_.load();
            if (t == bodyLastT && v == bodyLastV && t >= 0) { if (!bodyStableSince) bodyStableSince = now; }
            else { bodyStableSince = 0; bodyLastT = t; bodyLastV = v; }
            if ((bodyStableSince && now - bodyStableSince >= 2000) || now >= bodyPollUntil) {
                Log("clonebody: settled at %d meshes, %d visible%s", t, v, now >= bodyPollUntil ? " (15 s limit)" : "");
                bodyPollUntil = 0;
            } else bridge.QueueCloneMeshPoll();
        }
        if (bridge.cloneRespawnReq_.exchange(false)) { cloneStage = 1; cloneAuto = false; cloneAt = now + 1500; }
        // "Not there" can be one wrong reading while the game moves her in memory. A second player 1 would share her controller.
        if ((cloneStage == 1 || cloneStage == 2) && cloneAuto && now >= cloneAt && bridge.HasPlayer(1)) {
            cloneStage = 0;
            Log("clone: player 1 is there after all, not making another one");
        }
        if (cloneStage && now >= cloneAt) {
            // A removed clone's handle stays in player 1's table entry, also after a level load (PC B 10:11, the
            // spawn then works). Spawning 0.5 s after a kill, while she was still being torn down, faulted and
            // froze PC A (08:04:57). So wait 5 s from first seeing the held entry.
            static ULONGLONG heldSince = 0;
            static bool spawnDeferred = false;
            ULONGLONG sinceLevel = bridge.levelChangeAt_ ? now - bridge.levelChangeAt_ : ~0ull;
            ULONGLONG sinceTask = bridge.taskChangeAt_ ? now - bridge.taskChangeAt_ : ~0ull;
            const bool busy = (cloneStage == 1 || cloneStage == 2) && (sinceLevel < cloneSpawnQuietMs || (cloneSpawnWaitTask && sinceTask < cloneSpawnQuietMs) || bridge.cloneApart_.load());
            if (busy) {
                if (!spawnDeferred) { spawnDeferred = true; Log("clone: spawn deferred (%s)", bridge.cloneApart_.load() ? "the partner is in another section" : "a level load or task change is less than the quiet time ago"); }
                cloneStage = 1; cloneAt = now + 500;   // a load drops what was wanted
            } else if (cloneStage == 1 && spawnDeferred) { spawnDeferred = false; Log("clone: level quiet for %llu ms and same section, spawning", sinceLevel == ~0ull ? 0ull : static_cast<unsigned long long>(sinceLevel)); }
            bool held = !busy && cloneStage == 1 && bridge.PlayerSlotHeld(1);
            if (!held) heldSince = 0; else if (!heldSince) heldSince = now;
            if (busy) {}
            else if (held && now - heldSince < 5000) {
                Log("clone: player 1's slot still holds a removed clone; spawning in %llu s", (5000 - (now - heldSince)) / 1000 + 1);
                cloneAt = now + 1000;
            }
            else if (cloneStage == 1) { bridge.WantCloneLook(lookPackages(cloneLook)); cloneStage = 2; cloneAt = now + 500; cloneWaitStart = now; }
            else if (cloneStage == 2) {   // while packages load the game makes no player
                bridge.QueueCloneLookCheck();
                if (bridge.clonePkgsLoaded_) { bridge.QueueSpawnPlayer(1, cloneLook); cloneStage = 3; cloneAt = now + 150; }   // teleport at once: at the world origin she can fall out of the map
                else if (now - cloneWaitStart > 30000) { cloneStage = 0; Log("clone: packages for '%s' still not loaded after 30 s; asking again", cloneLook.c_str()); }
                else cloneAt = now + 500;
            }
            else if (cloneStage == 3) {
                int made = bridge.cloneSpawned_;
                if (made > 0) { bridge.QueuePlayerBeside(1, 2.f); cloneStage = 4; cloneAt = now + 2000; }
                else if (made < 0) { cloneStage = 0; Log("clone: the game made no player 1; trying again"); }
                else cloneAt = now + 150;
            }
            else { bridge.QueuePlayerShow(1, !bridge.cloneApart_.load()); scheduleShows(now); cloneStage = 0; Log("clone: player 1 ready as '%s'%s", cloneLook.c_str(), bridge.cloneApart_.load() ? " (hidden: partner in another section)" : ""); }
        }
        if (!isHost && mySlot && now - lastPackCheck >= 2000) {
            lastPackCheck = now;
            auto pack = bridge.CurrentWorldPack();
            if (inChapter(pack) && pack != setupPack) { setupPartner(pack); selfRedressAt = 0; }
            else if (selfRedressAt && now >= selfRedressAt && inChapter(pack)) { selfRedressAt = 0; setupPartner(pack, true); }
        }
        // Partner: take the host's coop.dll from its file drop (tools/share.py, port 8765) when it
        // differs; the loader then hot-reloads it. Saves copying every build to PC B by hand.
        if (!isHost && autoUpdate && !updateHost.empty() && now - lastUpdateCheck >= 15000) {   // also while not connected: a protocol change must not strand the partner
            // Synchronous on this (mod) thread: a LAN fetch of ~0.7 MB is quick, and a detached
            // thread could outlive this DLL once the reload unloads it.
            lastUpdateCheck = now;
            // A unique query each time: the cached first download (an old build) kept coming back
            // and replaced newer copies on PC B (2026-10-18). share.py ignores the query.
            std::wstring url = L"http://" + Wide(updateHost) + L":8765/coop.dll?t=" + std::to_wstring(GetTickCount64());
            std::wstring tmp = dir + L"tlou2-coop\\coop.download.dll", cur = dir + L"tlou2-coop\\coop.dll";
            DeleteUrlCacheEntryW(url.c_str());
            if (URLDownloadToFileW(nullptr, url.c_str(), tmp.c_str(), 0, nullptr) == S_OK) {
                auto slurp = [](const std::wstring& f) { std::string b; if (FILE* h = _wfopen(f.c_str(), L"rb")) { char buf[65536]; size_t n; while ((n = fread(buf, 1, sizeof(buf), h)) > 0) b.append(buf, n); fclose(h); } return b; };
                std::string a = slurp(tmp), b = slurp(cur);
                // Written, not copied: CopyFile kept the download's timestamp and the loader, which
                // reloads on a timestamp change, never noticed (PC B, 2026-10-18 07:09).
                if (a.size() > 100000 && a != b) {
                    bool ok = false;
                    if (FILE* h = _wfopen(cur.c_str(), L"wb")) { ok = fwrite(a.data(), 1, a.size(), h) == a.size(); fclose(h); }
                    Log("autoupdate: new coop.dll from the host (%zu bytes): %s", a.size(), ok ? "written, reloading" : "write FAILED");
                }
                DeleteFileW(tmp.c_str());
            }
        }
        // Partner: send this log to the host (tlou2-coop.partner.log there).
        if (!isHost && session.connected() && now - lastLogSend >= 500) {
            lastLogSend = now;
            std::string batch;
            for (auto& ln : LogTakeLines()) {
                if (batch.size() + ln.size() > 900) { session.SendLogText(batch); batch.clear(); }
                batch += ln.substr(0, 250);
            }
            if (!batch.empty()) session.SendLogText(batch);
        }
        if (now - lastStance >= 200) {
            lastStance = now; bridge.PollStance(); bridge.PollLookSwap();
            if (!pendingLook.empty()) { bridge.StartLookSwap(pendingLook, lookPackages(pendingLook)); pendingLook.clear(); }
            if (pendingCompanionOff) {
                pendingCompanionOff = false;
                companionOff = true;
                std::wstring mk = dir + L"tlou2-coop\\companion.off";
                if (HANDLE fh = CreateFileW(mk.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr); fh != INVALID_HANDLE_VALUE) CloseHandle(fh);
                bridge.QueueCompanionHidden(true);
                // The hidden companion's lines play from the partner's own player instead
                // (dialog facts hook, sub_1403172A0). Her process name is the character name.
                auto fnv = [](const std::string& s) { uint64_t h = 0xcbf29ce484222325ull; for (unsigned char ch : s) { h ^= ch; h *= 0x100000001b3ull; } return h; };
                std::string who = CharacterName(myCharacter);
                SetSpeakerMap(fnv(who), fnv("player"));
                Log("autolook: '%s' dialogue now plays from the player", who.c_str());
            }
            if (companionOff && now - companionAt > 2000) { companionAt = now; bridge.QueueCompanionHidden(true); }
            if (!keepLoad.empty()) {
                bool logIt = now - keepLoadLog > 3000;
                if (logIt) keepLoadLog = now;
                bridge.QueueLoadPackage(keepLoad, true, logIt);
            }
        }
        if (selfPuppet && self) {
            bridge.DrivePuppet(0, *self, true);
            // The game re-shows weapons when they are drawn or swapped; re-hide each second.
            if (now - lastHide >= 1000) { lastHide = now; bridge.QueuePlayerVisible(false, true); }
        }

        if (now - lastLevelPoll >= 500) { lastLevelPoll = now; bridge.PollLevels(); bridge.PollTasks(); bridge.PollCinematic(); }
        if (now - lastGesturePoll >= 100) { lastGesturePoll = now; bridge.PollGestures(); }   // own gesture for the state, clone sync, gesturelog

        if (faceWatchUntil && now >= faceWatchUntil) {
            faceWatchUntil = 0;
            for (const auto& l : HwWatchReport()) Log("facewatch: %s", l.c_str());
            Log("facewatch: done;%s", FacePtrs().c_str());   // the controllers, to name the rdi values
        }
        if (self && now - lastPosLog >= 5000) {
            lastPosLog = now;
            Log("player pos %.2f %.2f %.2f yaw %.2f", self->pos.x, self->pos.y, self->pos.z, self->yaw);
        }

        if (bridge.needsDiscovery() && now - lastDiscover >= 1000) {
            lastDiscover = now;
            uintptr_t obj = bridge.PlayerObject();
            if (obj != lastPlayerObj) { Log("player object: %p", reinterpret_cast<void*>(obj)); lastPlayerObj = obj; }
            bridge.DiscoverTick();
        }

        // Peer clock (clocksync.h): logged every 30 s so the two PCs' logs can be lined up (10-20: PC B ran 6.45 s behind).
        if (now - lastClockLog >= 30000) {
            lastClockLog = now;
            for (uint8_t sl = 0; sl < 4; ++sl) { int64_t off; uint32_t oneWay; if (session.peerClock(sl, off, oneWay)) Log("net: peer %u clock %+lld ms vs ours (their log time - %lld ms = ours), one-way %u ms", sl, static_cast<long long>(off), static_cast<long long>(off), oneWay); }
        }
        if (now - lastStatus >= 500) {
            lastStatus = now;
            std::wstring s = L"Co-op ";
            if (isHost) s += L"host - " + std::to_wstring(session.peerCount()) + L" partner(s)";
            else if (session.connected()) s += L"client - ping " + std::to_wstring(session.rttMs(0)) + L" ms";
            else s += L"connecting...";
            if (!bridge.features().localPlayer) s += L" - game link not mapped";
            OverlaySetStatus(s);
        }
        Sleep(16);
    }
    session.Stop();
    HwWatchStop();
    PauseControlShutdown(bridge);
    PartnerActionsShutdown();
    if (!selfPuppet) bridge.ReleasePuppet();   // a reload keeps her; the new instance retakes her
    for (int i = 0; i < 20; ++i) Sleep(50);   // let the release run in a script call
    bridge.Shutdown();
    InputInjectRemove();
    MainThreadShutdown();
    OverlayStop();
    Log("TLOU2 Co-op stopped");
    LogClose();
}

} // namespace

extern "C" __declspec(dllexport) void CoopStart(int reloaded) {
    if (g_run) return;
    g_reloaded = reloaded != 0;
    g_run = true;
    g_thread = new std::thread(CoopMain);
}

// Called by the loader (never under the loader lock): stops and joins everything.
extern "C" __declspec(dllexport) void CoopStop() {
    if (!g_run) return;
    g_run = false;
    if (g_thread && g_thread->joinable()) g_thread->join();
    delete g_thread;
    g_thread = nullptr;
}

BOOL APIENTRY DllMain(HMODULE mod, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(mod);
        g_self = mod;
    } else if (reason == DLL_PROCESS_DETACH) {
        g_run = false;
        if (g_thread && g_thread->joinable()) g_thread->detach();   // process exit: never join here
    }
    return TRUE;
}
