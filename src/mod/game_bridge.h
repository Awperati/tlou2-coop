// Everything that touches TLOU2's memory lives here.
// Addresses come from config/offsets.ini as byte patterns + field offsets,
// so new reverse-engineering results drop in without a rebuild.
// Each feature reports whether it is mapped; unmapped features are no-ops.
#pragma once
#include "core/gesturesync.h"
#include "core/config.h"
#include "core/protocol.h"
#include "core/clonedrive.h"
#include "core/combatsync.h"
#include "core/traversal.h"
#include "core/combat.h"
#include "core/weaponsync.h"
#include <atomic>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

namespace coop {

struct BridgeFeatures {
    bool localPlayer = false;   // read the player's position/yaw/health
    bool teleport = false;      // write the player's position
    bool puppet = false;        // drive the companion NPC as a remote player
    bool worldPack = false;     // know which chapter is loaded
    bool objective = false;     // know the current objective / transition
    bool combat = false;        // know when enemies are engaged
};

unsigned long long LoadRequestAt();   // tick of the game's last load request (restart, death, level); 0 = none yet

class GameBridge {
public:
    bool Init(const Ini& offsets);
    void Shutdown();   // undo code patches; call before the DLL unloads

    // Companion (M3). Both run on a game fiber and log what they find.
    void QueueBuddyReport();
    void QueueBuddyTeleport(const Vec3& pos, float yaw);

    // Levels (M4): poll LevelMgr's loaded-level list and log loads/unloads.
    void PollLevels();
    void DumpLevels();        // detail for working out the Level layout
    // Story tasks: GameTaskGraphMgr (global, rva-relative) -> graphs -> active subnode.
    void DumpTasks();
    void PollTasks();
    // Cinematic (IGC) playing, from CinematicMgr as the cinematic-playing? native reads it.
    bool InCinematic();
    void PollCinematic();
    bool rawCinematic();
    // M5 research: log the dev-menu spawn-character list (DC data) and its gate.
    void QueueSpawnListDump();
    // Spawners in loaded levels (Level+256 -> {+8 EntitySpawner**, +16 count}); filter by text.
    void DumpSpawners(const std::string& filter);
    // Research: call a script native at <rva> with args on a game fiber and log its result.
    // Args: "sid:<name>" (FNV-1a symbol), numbers (0x.. or decimal). Build-pinned.
    void QueueNativeCall(const std::string& line);
    // Research: describe a process pointer; with here=true teleport it beside the player.
    void QueueProcess(uintptr_t proc, bool here, float metres = 2.f);
    // The process a spawner spawned: spawner+96 handle {node, id@+104}; process = *(node+8).
    void QueueSpawned(const std::string& spawner, bool here, float metres = 2.f);
    // Which NPC the network puppet drives: the story buddy (empty) or a spawner's NPC.
    void SetPuppetSpawner(const std::string& spawner) { puppetSpawner_ = spawner; }
    // Give the companion her AI back (partner left, session ended, mod unloading).
    void ReleasePuppet();
    // Self mode: stand this far ahead of the hidden player (out of the camera's NPC fade).
    void SetSelfOffset(float metres) { selfOffset_ = metres; }
    // Character+0x9BC: when set, the camera's near-NPC fade skips that character
    // (gate at the top of rva 0x1CE32A0). Lets the companion stand on the player's spot.
    void SetNoCameraFade(bool on) { noFade_ = on; noFadeLogged_ = false; }
    std::atomic<bool> noFade_{true};
    bool noFadeLogged_ = false, colliderOff_ = false, playerIgnoring_ = false, navIgnoreLogged_ = false;
    unsigned long long lastIgnoreAt_ = 0;
    uintptr_t noFadeOn_ = 0;
    // npc-move-to (native rva 0x63F0E0): walk/run an NPC (by name) to a point beside the player.
    void QueueMoveTo(const std::string& npcName, float metres, int motion, int goal = 0, bool inScript = true);
    // Which Npc* a script NPC argument resolves to (arg reader rva 0x3FF7D0).
    void QueueResolveNpcArg(const std::string& name);
    // Log the state-script context seen inside a script native call.
    void QueueScriptContextReport();
    // Research: list process pointers stored inside the player (children, attachments).
    void QueuePlayerLinks();
    // Hide/show the player's body, weapons and every prop object (hair, hood, backpack).
    void QueuePlayerVisible(bool visible, bool quiet = false);
    int WalkSubtreeSetVisible(uintptr_t root, bool visible, bool quiet = false);
    std::vector<uint32_t> playerAttachIds_;
    std::unordered_map<uint32_t, int> attachOwner_;   // attachable id -> 0 Dina, 1 player, 2 clone
    uint64_t hideSig_ = 0;
    std::atomic<int> stance_{0};          // 0 stand, 1 crouch, 2 prone
    std::atomic<bool> aiming_{false}, stanceQueued_{false};
    int lastDemeanor_ = -1;
    Vec3 moveRefPos_; unsigned long long moveRefAt_ = 0; bool movingNow_ = false, lastRemoteMoving_ = false;
    // standdem <n>: demeanor for a standing partner (-1 = uneasy where the level is tense). Default 0:
    // uneasy (1) made her flick between crouch and stand every second in the tunnels (recorded 06:49).
    int standDemeanor_ = 0;
    unsigned long long lastDemeanorAt_ = 0, stopSince_ = 0, lastDemOverrideLog_ = 0;
    uint32_t lastDemOverrides_ = 0;
    Vec3 stopTarget_;
    bool parked_ = false;
    // Shots (2026-10-17): this PC's trigger, counted for PlayerState, and the other PC's
    // shots replayed by its stand-in NPC (the buddy on the host, the host body on the partner).
    void PollFiring();
    void MirrorShots(const std::string& npc, uint64_t target, int n);
    ShotCounter shotCounter_;
    std::atomic<bool> firing_{false}, firingQueued_{false};
    std::atomic<float> aimYaw_{0}, aimPitch_{0};   // our aim direction (PollFiring)
    std::atomic<uint64_t> ownWeapon_{0};            // our weapon in hand, or the aimed throwable (PollFiring)
    uint32_t lastThrowsLogged_ = 0;
    std::atomic<float> cloneAimYaw_{0}, cloneAimPitch_{0};   // the other player's, for the clone
    bool cloneAimOverride_ = true;   // [clone] AimOverride: point the clone's camera with the aim override
    bool cloneAimSet_ = false;
    float cloneAimYawSign_ = 1.f, cloneAimPitchSign_ = -1.f;   // [clone] AimYawSign / AimPitchSign
    int cloneAimOrder_ = 0;          // [clone] AimOrder: 0 = override(pitch, yaw), 1 = override(yaw, pitch)
    std::atomic<uint8_t> shots_{0};
    std::atomic<uint64_t> shotTarget_{0};
    std::map<uint8_t, uint8_t> lastShotsSeen_;   // per remote slot
    unsigned long long lastShotLog_ = 0, lastTargetLog_ = 0;
    // A mirrored shot that hits an enemy must not count twice: the shooter's own PC already
    // reports its hit. Health before the stand-in's shot, kept for kFireGuardMs.
    std::mutex fireGuardMu_;
    std::map<uint64_t, std::pair<unsigned long long, float>> fireGuard_;
    bool FireGuardHp(uint64_t sid, float* hp);
    void SetFireGuardHp(uint64_t sid, float hp);
    Vec3 selfPrevPos_, selfVel_;
    unsigned long long selfPrevAt_ = 0, lastSelfLog_ = 0;
    float selfLead_ = 1.8f;   // metres ahead of a moving player to aim (move-to arrival slowdown)
    void SetSelfLead(float s) { selfLead_ = s; }
    float selfNudge_ = 0.f;   // fraction of her error pulled per tick by writing Process+0x130; no effect in game (overwritten), off
    bool selfDir_ = true;
    float remoteScale_ = 0.f;   // remotescale <s>: fixed speed scale for the remote body (0 = auto)
    bool remoteCatch_ = false, catchUp_ = false;   // remotecatch on|off: slowed run to close a walk lag (no gain, 07:36)
    bool remoteSnap_ = true;   // remotesnap on|off: snap her heading when she starts off facing away
    unsigned long long catchSince_ = 0;
    bool remoteDir_ = true;   // remote body: move-in-direction steering (off = move-to only)
    float selfDirLead_ = 1.5f;   // loop selftest 2026-10-14: 0.5 -> 1.6 m mean at a run, 2.0 -> 1.5 m
    bool dirActive_ = false, runGait_ = false;
    int lastGait_ = -1;
    float selfWalkSpeed_ = 1.4f, selfRunSpeed_ = 3.3f;   // her nominal pace per gait (m/s), see self log
    float selfSpeedGain_ = 1.0f;
    Vec3 lastDir_;   // heading of the last move-in-direction order
    int selfStyle_ = 1;   // 0: gait from her error, re-send every 300 ms; 1: gait from player speed + speed scale                          // m/s of pace change per metre ahead/behind
    float lastScale_ = 1.f; unsigned long long lastScaleAt_ = 0;
    Vec3 herPrevPos_, herVel_; unsigned long long herPrevAt_ = 0;     // steer with npc-move-in-direction while the player moves
    void SetSelfDir(bool on) { selfDir_ = on; }
    unsigned long long nudges_ = 0;
    void SetSelfNudge(float f) { selfNudge_ = f; }
    float selfOffset_ = 0.f;   // 0 = exact spot, needs noFade_
    unsigned long long lastAimAt_ = 0, lastFaceAt_ = 0;
    bool aimingNow_ = false;
    // Make every attachable in the world visible again (undo a bad hide).
    void QueueShowAllAttachables();
    void QueueAttachOwners();
    std::atomic<bool> cloneRespawnReq_{false};
    bool PartnerFar();        // reported spot > [clone] FarMetres from this PC's own player
    float cloneFarMetres_ = 150.f;
    unsigned long long partnerFarSince_ = 0;   // it must last: one wrong reading does not hide her
    Vec3 lastOwnSpot_; unsigned long long lastOwnSpotAt_ = 0;   // OriginGlitch
    std::mutex downMu_; DownOut downOrder_;
    std::atomic<bool> downQueued_{false}; std::atomic<int> downHealth_{-1}; std::atomic<unsigned long long> downHealthAt_{0};
    bool downGuard_ = false, downWant_ = false, downWas_ = false;   // game fiber only; downGuard_: the guard on the player is ours
    unsigned long long downGuardAt_ = 0, downPoseAt_ = 0, downKillAt_ = 0;
    bool partnerFar_ = false;
    void StartCollisionTest();
    void QueueFacePartner();
    unsigned long long collTestUntil_ = 0, lastClosePosLog_ = 0;
    float collMin_ = 1e9f;
    void QueueKillClone();   // debug: kill-entity 'player-2' (clonerespawn)
    // Show every attachable within 2.5 m of the companion and her own meshes; log names.
    void QueueShowCompanion(bool visible = true, float radius = 2.5f, bool quiet = false);
    // load-level / is-level-loaded? on a package name (e.g. dina-player-skel), logged.
    void QueueLoadPackage(const std::string& name, bool load, bool log = true);
    // Want an actor package (WantLoadInfo type 2), as level-dependent actors are loaded.
    void QueueLoadActor(const std::string& name);
    void QueueUnwant(const std::string& name, int times = 1);
    // Hide the story companion (meshes off, no collision, AI kept) or show her again.
    void QueueCompanionHidden(bool hidden, bool keepAi = false);
    // Plot moments of the story companion (clone mode): in a scripted anim
    // (npc-is-in-scripted-anim?, rva 0x63C270) or inside an action pack such as a boost or a door
    // (npc-get-entered-ap-type, rva 0x636280; 0 = none). Polled into these.
    void QueuePlotState(const std::string& npc);
    std::atomic<bool> plotScripted_{false};
    std::atomic<uint64_t> plotAp_{0};
    std::atomic<bool> plotQueued_{false};
    void QueuePlayerToBuddy(unsigned index);   // teleport player <index> onto the story companion's spot
    void QueueVoxNames();
    void QueueTreeOf(const std::string& spawner, int moveToOff = 0);
    void QueueRehome(const std::string& spawner, const std::string& levelName);
    void QueueSpawnWithLook(const std::string& spawner, const std::string& look, bool nearPlayer = false);
    bool MoveSpawnerTo(const std::string& spawner, const Vec3& at);   // script context
    // Spawn a plain NPC wearing a player look, make it friendly and drive it as the remote body.
    void DropRemoteBody(const std::string& spawner = {});
    void QueueRemoteBody(const std::string& spawner, const std::string& look);
    // M6 enemy sync, keyed by spawner-name FNV ids. Host: QueueEnemySnapshot collects
    // health/death of every spawned "npc-" spawner; TakeEnemyOut hands it to the session.
    // Partner: ApplyEnemyStates follows the host and reports local damage via TakeDamageOut.
    // partner = true: the partner's own scan. Enemies alive here that the host never listed
    // are reported (kReportSpawned) so the host spawns them too.
    void QueueEnemySnapshot(bool partner = false);
    std::vector<EnemyState> TakeEnemyOut();
    void ApplyEnemyStates(const std::vector<EnemyState>& v);
    void ApplyEnemyDamage(const EnemyDamage& d);
    std::vector<EnemyDamage> TakeDamageOut();
    void QueueNamePickups(std::vector<uintptr_t> procs);
    // Attack records from the attack hooks (core/combat.h): named on the game fiber and logged, alike ones merged.
    void QueueLogAttacks(std::vector<AttackRecord> recs, uint32_t droppedFromRing);
    std::vector<std::pair<uint64_t, std::string>> TakePickupOut();
    void QueuePickupCheck(uint64_t sid, const std::string& name, bool despawn);
    std::vector<std::pair<uint64_t, std::string>> pickupOut_;
    std::mutex enemyMu_;
    std::vector<EnemyState> enemyOut_;
    std::vector<EnemyDamage> damageOut_;
    std::map<uint64_t, bool> enemyAlive_;      // host: ids seen alive (dead ones keep being sent)
    std::map<uint64_t, float> enemyHostHp_;    // partner: last health the host sent
    std::map<uint64_t, unsigned long long> enemyHitAt_;   // partner: when a local hit was reported
    AlertLatch alertLatch_;                              // either side: one action per real alert
    std::atomic<bool> enemySnapBusy_{false};
    std::set<uint64_t> enemyHostKnown_;       // partner: every id the host ever sent
    std::set<uint64_t> enemySpawnReported_;   // partner: already reported as partner-only
    std::map<uint64_t, unsigned long long> enemySpawnTried_;   // either side: last spawn attempt
    std::string PickBodySpawner();   // script context
    void QueueAutoBody(const std::string& look);   // keep a live remote body wearing `look`
    void RunPickBody();   // pickbody: dry run of PickBodySpawner
    std::set<std::string> badBodySpawners_;
    std::wstring bodyFile_;   // tlou2-coop\body.txt: spawner of the current body, kept across reloads
    bool bodyFileChecked_ = false;
    // Partner's PC: speaker names of the host's character ("player", "ellie"). Their lines
    // are remapped to the body that stands in for the host (dialog facts hook).
    std::vector<std::string> hostSpeakers_;
    void MapHostSpeech(const std::string& bodySpawner);
    bool autoBodyBusy_ = false;
    int autoBodyTries_ = 0;
    unsigned long long autoBodyAt_ = 0;
    void QueueNpcState(const std::string& name, int faction);   // npcstate <npc> [faction]
    bool companionHidden_ = false, companionLogged_ = false;
    // Make the local player wear a No Return look (e.g. dina-player): load its packages, poll the request.
    // Packages from looks.ini (tools/looks.py); empty = the built-in Dina table.
    void StartLookSwap(const std::string& look, const std::vector<std::string>& packages = {});
    void PollLookSwap();
    std::string lookSwap_;
    unsigned long long lookSwapStart_ = 0, lookSwapLast_ = 0, lookShowAt_ = 0, lookTeleAt_ = 0;
    uint64_t lookTarget_ = 0;                  // the look the game accepted and has yet to put on
    bool lookRestarted_ = false;
    std::atomic<bool> lookRestart_{false};     // the look needs another skeleton: restart from the checkpoint once
    void ForgetSpawnLook();                    // player 0 is made with the level's own look again
    std::vector<std::string> lookPackages_;
    int lookStable_ = 0;
    bool LookPackagesLoaded();
    void QueueLookState();
    // Second player research (2026-10-17): the game's spawn with a look (rva 0xDBEF60) and a player index > 0.
    // The look's packages must be in.
    void QueueSpawnPlayer(unsigned index, const std::string& look, unsigned long long load);   // load: LoadRequestAt() when it was decided
    std::atomic<int> cloneSpawned_{0};   // the last spawn: 0 not run yet, 1 made, -1 no player
    void QueuePlayerTable();
    // Engine joypad slots: component 1 + 0x520, 0x2570 bytes each (sub_141D95E60). Slot 2 =
    // player 0's pad, slot 3 = player 1's. padmirror copies 2 into 3 each tick (input test).
    uintptr_t JoypadSlot(int slot);
    void TickPadMirror();
    bool padMirror_ = false;
    // clonedrive on|off: the other player's stick drives player 1 (slot 3).
    // Weapon actions (core/weaponsync.h): the partner's weapon, own-throw count and state, from their PlayerState.
    void SetCloneWeapon(uint64_t weapon, uint32_t throws, uint64_t state);
    bool cloneWeaponActions_ = true;            // [clone] WeaponActions: aim, fire, throws, melee and weapon copied
    void SetCloneMove(float x, float z, uint64_t held = 0, const Vec3* pos = nullptr, float yaw = 0, bool moving = false, int stance = -1, float aimYaw = 0, float aimPitch = 0, uint8_t flags = 0, uint64_t state = 0);
    std::atomic<bool> cloneAimingFlag_{false}, cloneFiringFlag_{false};
    // Stance sync ([clone] StanceSync): crouch is a toggle, so passing the B button through let the
    // clone's stance drift from the other PC's (crawling on one PC, crouching on the other, 12:06).
    // Instead B is pressed for her until her stance matches the other player's (0 stand, 1 crouch, 2 prone).
    bool cloneStanceSync_ = true;
    bool cloneCatchUpSprint_ = false;
    bool cloneStandTurn_ = true;          // [clone] StandTurn: standing, turn her to where the other player looks
    bool cloneLookAnswer_ = false;        // [clone] LookAnswer: answer her aim queries with their camera look always
    unsigned long long lastFaceYawLog_ = 0, lastStandTurn_ = 0, lastStandTurnLog_ = 0;
    bool faceTrace_ = false; unsigned long long lastFaceTrace_ = 0, lastLookMoveAt_ = 0; float lastTraceLook_ = 0;   // facetrace on|off
    float cloneStandTurnStep_ = 0.f;      // [clone] StandTurnStep: rad per 80 ms step (0 = one snap, the owner-checked baseline)
    bool cloneStandTurnToBody_ = false;   // [clone] StandTurnTo = camera (default; owner 13:30: "relative to the actual screen on PC-B") | body
    bool standTurning_ = false;
    JumpDetector jumpDet_;
    JumpFromState jumpState_;              // jump from the own player's "Jump" state (speed is the fallback)
    TraversalCopy traversal_;
    WeaponPress weaponPress_;                   // throw (RT) and melee (X) presses for the clone
    WeaponEquip weaponEquip_;                   // her weapon follows the partner's (script-context task only)
    std::atomic<uint64_t> partnerWeapon_{0};
    std::atomic<bool> equipBusy_{false};
    unsigned long long equipAt_ = 0;
    void QueueCloneEquip();
    bool cloneTraversal_ = false;
    uint32_t lastCamFaults_ = 0;
    unsigned long long lastBadSpotLog_ = 0;   // SetCloneMove: a broken spot from the other PC (SpotSane)
    unsigned long long jumpGraceUntil_ = 0, airborneSince_ = 0;   // no drift snap while she jumps/falls (position is jump-frame)
    bool cloneCameraAnswer_ = false;       // [clone] CameraAnswer: answer player 1's camera locator (off until seen live)
    unsigned long long lastCamAnswerLog_ = 0;
    bool cloneKickJumpProbes_ = true;      // [clone] KickJumpProbes: run her jump probes each tick (only with Traversal on)
    bool kickProbeFailLogged_ = false;          // [clone] Traversal: copy jumps/climbs as button presses (off: 10-20 07:20 crash)
    YawLead yawLead_;                      // partner camera yaw, led by its turn rate (guarded by cloneMu_)
    float cloneFaceLead_ = 0.15f;          // [clone] FaceLead: seconds of lead on the standing-turn target              // receiver: partner state -> button presses on the clone
    std::atomic<uint64_t> ownState_{0};    // own player state, sampled on the game fiber (PollGestures)
    std::atomic<bool> ownJumpSeen_{false};
    uint64_t lastOwnState_ = 0;
    bool jumpSentPrev_ = false;
    unsigned lastJumpDbgDt_ = 0;
    unsigned long long jumpTraceUntil_ = 0;
    float lastStateY_ = 0, maxRise_ = 0; unsigned long long lastStateYAt_ = 0, lastRiseLog_ = 0;
    bool cloneJumpedPrev_ = false;
    unsigned long long cloneJumpUntil_ = 0;
    bool cloneAnimLog_ = false;           // animlog on|off: log anim state changes (jump research)
    uint64_t lastAnimState_[2] = {};
    std::string lastAnimLayers_[2];      // animlog: active anim layers per player (idle fidget research)
    float lastY_ = 0; unsigned long long lastYAt_ = 0, lastVyLog_ = 0;
    bool cloneFaceForce_ = false;         // [clone] FaceForce: desired facing through her movement controller (leak into player 0 was the unlocked race; 10-20 live: none)
    bool cloneFaceStored_ = false;        // FaceForce = stored: through her stored facing (sub_140C34C80), no force globals, no lock
    unsigned cloneStandTurnMs_ = 80;     // [clone] StandTurnMs: ms between steps (0 = every tick)
    unsigned long long lastCmdMoveAt_ = 0, localMoveAt_ = 0, herWalkAt_ = 0, stickOnAt_ = 0;
    bool cloneCatchUp_ = true;            // [clone] CatchUp: steer toward the other player's spot
    float cloneAimSign_ = 1.f;            // [clone] AimSign: right stick direction that turns her toward the target yaw
    unsigned long long lastAimLog_ = 0, lastErrLog_ = 0;
    std::atomic<int> cloneWantStance_{-1};
    unsigned long long stanceBUntil_ = 0, stanceNextAt_ = 0;
    Vec3 cloneTarget_; float cloneTargetYaw_ = 0; bool cloneTargetMoving_ = false, cloneHasTarget_ = false;
    unsigned long long cloneFixAt_ = 0, cloneStillSince_ = 0, cloneNotMovingAt_ = 0, lastStaleStickLog_ = 0, cloneStickOnAt_ = 0, lastStrafeLog_ = 0, lastAimTurnAt_ = 0, lastAimTurnLog_ = 0;
    bool cloneStrafeForce_ = false;   // the controller force spins her while she walks (see strafeWrite)
    unsigned long long strafeWriteUntil_ = 0;
    bool cloneStrafeWrite_ = true;    // [clone] StrafeWrite: write her rotation per frame while they strafe
      // force her facing while she walks when they strafe (toggle: strafeforce on|off)
    bool cloneAimHold_ = true;   // [clone] AimHold: while they aim and she stands, write her body yaw = their aim yaw each frame
    bool cloneAimTurn_ = false;  // [clone] AimTurn: ONE same-spot turn when they start aiming off-heading (stepping resets her aim state)
    bool aimPrevNow_ = false, aimTurnedThisAim_ = false;
    unsigned long long lastAimStickLog_ = 0;
    bool cloneAimStick_ = false;  // [clone] AimStick: right-stick turn to their aim yaw also with the aim override on
    float aimStickSign_ = 1.f;
    unsigned long long aimSignCheckAt_ = 0;
    float lastAimSignErr_ = 0.f;
    std::mutex cloneMu_;
    std::atomic<uint64_t> cloneHeld_{0};
    Vec3 plotEndPos_; float plotEndYaw_ = 0; std::atomic<bool> plotEndReady_{false};   // host: send the partner here
    void TickCloneDrive();
    bool cloneDrive_ = false;
    bool logPadBits_ = false;          // padbits on|off: log this PC's held-button mask when it changes
    uint64_t lastPadHeld_ = 0;
    uint64_t cloneButtonMask_ = 0;     // [clone] Buttons: which held bits reach the clone (0 = none yet)
    bool cloneWorldStick_ = true;    // write the wanted world stick before her update: her body faces where she walks (user 11:25: "faces normally"; the rotation write bugged her animation)
    std::atomic<bool> cloneDriveQueued_{false};
    std::atomic<float> cloneMoveX_{0}, cloneMoveZ_{0};
    std::atomic<unsigned long long> cloneMoveAt_{0};
    bool cloneFaceSync_ = false;          // [clone] FaceSync: face where the other player faces
    unsigned long long lastFaceLog_ = 0;
    bool cloneThetaFromMotion_ = true;
    ThetaCalibrator thetaCal_;   // [clone] ThetaFromMotion: calibrate the stick from her real motion
    float lastCmdX_ = 0, lastCmdZ_ = 0, motionCmdX_ = 0, motionCmdZ_ = 0, motionStickX_ = 0, motionStickY_ = 0;
    Vec3 motionRef_; unsigned long long motionRefAt_ = 0, lastThetaLog_ = 0;
    float cloneTheta_ = 3.14159265f, lastStickX_ = 0, lastStickY_ = 0, prevStickX_ = 0, prevStickY_ = 0;
    int steadyTicks_ = 0;
    unsigned long long lastCloneLog_ = 0;
    std::atomic<bool> padMirrorQueued_{false};
    void IssueStop(const std::string& name);
    void ActiveCount();
    uintptr_t PlayerProcess(unsigned index);   // entry i of the player table, game fiber only
    bool PlayerSlotHeld(unsigned index);   // entry still holds a removed process: no spawn until a level load
    void QueuePlayerBeside(unsigned index, float metres);
    void QueuePlayerShow(unsigned index, bool visible = true);
    // Give player <index> a weapon with the game's give-player-weapon, run with GetPlayer() pointed at
    // that player. Empty name: the pistol in player 0's pistol slot (get-player-slotted-pistol).
    void QueueGiveWeapon(unsigned index, const std::string& name, int ammo);
    // Both players: basic melee weapon and attack animations of their own group. Works only after an event.
    void PollOwnMelee();
    void WantMelee();                          // load the animations of both groups
    void WakeOwnMelee();
    bool OwnMelee(unsigned index);
    bool ownMelee_ = true;
    unsigned long long meleeNext_ = 0, meleeAsked_ = 0, meleeGave_[2] = {};
    uint32_t meleeEvent_ = 0;
    int meleeTries_ = 0;
    std::atomic<uint32_t> meleeDone_{0};       // the event that is settled
    std::atomic<int> meleeGifts_[2] = {};      // gifts since the items were filled that are not selected yet
    std::atomic<bool> meleeBusy_{false}, meleeMissing_{false};
    // Idle gestures (nose wipe etc.): get-currently-playing-gesture (rva 0x7BB0E0) on 'player' and
    // 'player-2', layers 0-2, logged on change; simple-gesture (rva 0x187B110) plays one.
    void PollGestures();
    void QueuePlayGesture(const std::string& who, uint64_t gestureId);
    void QueueGestureEvent(unsigned index, uint64_t gestureId, int layer, bool simple);   // event to the process itself
    void QueueGestureDirect(unsigned index, uint64_t gestureId);   // sub_141DDA660 on player+0x54F8
    bool gestureLog_ = false;
    bool cloneGestureSync_ = true;              // [clone] GestureSync: the partner's idle gestures play on the clone
    std::atomic<uint64_t> ownGesture_{0};       // this PC's player 0, gesture layer 1 (sent in PlayerState)
    std::atomic<uint64_t> partnerGesture_{0};   // the partner's, from their state
    GestureSync gestureSync_;                   // which partner gesture to start on the clone
    void SetCloneGesture(uint64_t g) { partnerGesture_ = g; }
    uint64_t lastGesture_[2][3] = {};
    std::atomic<bool> gesturePollQueued_{false};
    void QueueWeaponInfo(unsigned index);
    // Combat animations on the clone (core/combatsync.h, 2026-10-21). TickCombat runs every 33 ms in the script
    // context: it reads our player's weapon state for PlayerState.combat and replays the partner's on the clone
    // (weapon draws and holsters, clip, reloads with the game's natives; aim, shots, throws and melee as her pad's
    // LT / RT / X, which TickCloneDrive adds to her buttons).
    void TickCombat();
    void SetCloneCombat(const CombatWire& w) { std::lock_guard lk(combatMu_); partnerCombat_ = w; partnerCombatAt_ = GetTickCount64Ms(); }
    CombatWire OwnCombat() { std::lock_guard lk(combatMu_); return ownCombat_; }
    bool cloneCombat_ = true;               // [clone] Combat: replay the partner's combat on the clone
    bool combatLog_ = false;                // combatlog on|off: every change of both readings, not just events
    // [clone] CombatFire = auto | pad | engine, CombatAim = auto | write | pad (0 auto, 1, 2 as listed). Her pad's
    // actions read nothing while this PC's game is behind other windows, so auto fires through the engine
    // (player-fire-weapon-at-reticle) and writes her joypad aim bytes then, and uses her pad while it is in front.
    int combatFireMode_ = 0, combatAimMode_ = 0;
    std::mutex combatMu_;
    CombatWire ownCombat_, partnerCombat_;  // guarded by combatMu_
    unsigned long long partnerCombatAt_ = 0;
    CombatSender combatSender_;
    CombatReplay combatReplay_;
    std::atomic<bool> combatQueued_{false}, cloneCombatAim_{false};
    std::atomic<unsigned long long> cloneTriggerUntil_{0}, cloneMeleeUntil_{0};
    CombatReading lastOwnCombat_, lastCloneCombat_;
    unsigned long long lastAmmoTopUp_ = 0, combatShotAskedAt_ = 0, combatReloadAskedAt_ = 0, combatDrawAskedAt_ = 0, combatThrowAskedAt_ = 0;
    uint64_t combatDrawAsked_ = 0;
    uint32_t cloneThrowsSeen_ = 0; unsigned long long combatThrowPressAt_ = 0;
    unsigned long long lastTriggerUntil_ = 0;
    bool throwHooks_ = false;               // the throw hooks are in: own throws come from them (PlayerThrows)
    static unsigned long long GetTickCount64Ms();
    // combattest aim|fire|melee|draw|holster|reload|clip|grenade [n|id] [ms]: drive the clone's combat without the partner.
    void CombatTest(const std::string& kind, uint64_t arg, unsigned ms) {
        std::lock_guard lk(combatMu_);
        combatTestKind_ = kind; combatTestWeapon_ = arg; combatTestLeft_ = kind == "fire" || kind == "melee" ? static_cast<int>(arg ? arg : 1) : 1;
        combatTestNextAt_ = 0; combatTestUntil_ = GetTickCount64Ms() + ms;
    }
    std::string combatTestKind_; uint64_t combatTestWeapon_ = 0; int combatTestLeft_ = 0;
    unsigned long long combatTestUntil_ = 0, combatTestNextAt_ = 0;
    void QueueCloneBody(unsigned index);
    void QueuePlayerProps(unsigned index);
    int ShowPlayerProps(uintptr_t player, bool visible);
    std::vector<uint8_t> MeshEntries(unsigned index);
    uint32_t ReadMeshMask(unsigned index, int* count);
    void QueueApplyMeshMask(unsigned index, uint32_t mask, int count);
    std::atomic<uint32_t> remoteMask_{0}; std::atomic<int> remoteMaskCount_{-1};
    std::set<uint64_t> variantMeshIds_;   // set once at start (looks.ini), read on the game fiber after
    void SetVariantMeshIds(std::set<uint64_t> ids) { variantMeshIds_ = std::move(ids); }   // the other PC's own player
    void QueueCloneMeshPoll();
    std::atomic<int> meshTotal_{-1}, meshVisible_{-1};
    bool HasPlayer(unsigned index) { return PlayerProcess(index) != 0; }
    void QueuePlayerJoypad(unsigned index, int joypad);
    void QueuePlayerLook(unsigned index, const std::string& look);
    // Clone look: want the look's actor packages (QueueLoadActor) and report when all are loaded.
    void WantCloneLook(const std::vector<std::string>& packages);
    void QueueCloneLookCheck();
    std::vector<std::string> clonePkgs_;
    std::atomic<bool> clonePkgsLoaded_{false}, clonePkgsQueued_{false};
    // Names of the buddy's demeanors (Npc+7776 count, +7784 defs; def+0 char* name).
    void QueueDemeanorNames();
    // Player stance, sampled on a game fiber (player-is-crouched?/prone?/aiming? natives).
    void PollStance();   // process ids of the player's weapons/flashlight
    size_t LoadedLevelCount() const { return levels_.size(); }
    const BridgeFeatures& features() const { return f_; }

    std::optional<PlayerState> ReadLocalPlayer(uint32_t tick);
    bool TeleportLocalPlayer(const TeleportTo& t);
    // selfMode: s is the local player (self puppet); otherwise a remote player (any slot, incl. the host = 0).
    bool DrivePuppet(uint8_t slot, const PlayerState& s, bool selfMode = false);
    std::string CurrentWorldPack();
    std::string CurrentTask() const { return taskName_; }
    std::string CurrentChapterWorld() const { return chapterWorld_; }
    // Section sync (core/sections.h, owner 10-21). The two ids task-find / task-play-debug! take for the
    // current task, found on the sender by trying the ids the task natives report until task-find returns the
    // current task node. Script context; result in sectionFindA_/B_ for the task named in sectionIdsTask_.
    void QueueReadSectionIds();
    void QueueJumpToSection(uint64_t a, uint64_t b);   // task-play-debug!(a, b, 0): the task from its start
    std::atomic<uint64_t> sectionFindA_{0}, sectionFindB_{0};
    std::atomic<unsigned long long> taskChangeAt_{0};    // tick of the last 'task:' change (story section)
    std::set<uint64_t> wantedActors_;   // packages the mod asked for (QueueLoadActor)
    std::atomic<unsigned long long> levelChangeAt_{0};   // tick of the last level package add/remove
    std::atomic<bool> cloneApart_{false};   // the partner is in another section: don't drive or snap her there
    std::mutex sectionMu_;
    std::string sectionIdsTask_;
    // M7 actions. task-restart-from-continue (native 0x427500, no args) runs
    // GameRestartCheckpoint(0, 1), like the pause menu's Restart Checkpoint.
    // pause-game-clock 0x41A060 / unpause-game-clock 0x427B40 freeze gameplay time.
    void QueueRestartFromCheckpoint();
    void QueueGameClock(bool paused);
    // game-paused? (native 0xD3D240) without a script call, so it works while scripts are
    // stopped: clock component 1 +0xF8 time scale is 0, or byte [0x143603768]+99 is set.
    // std::nullopt if the fields can't be read.
    std::optional<bool> IsPaused() const;
    // Knocked down and picked up (core/downed.h). Asked for in every round of the main loop; the latest one counts.
    void OrderDown(const DownOut& o);
    void QueueHurt(const std::string& npc, int amount);   // test: that NPC deals this damage to our player
    int OwnHealth() const { return GetTickCount64Ms() - downHealthAt_ < 600 ? downHealth_.load() : -1; }
    std::optional<Objective> CurrentObjective();
    bool InCombat();
    bool GameWindowFocused() const;

    // Player found but position offset unknown: call ~1/s while the player moves.
    // Scores float3 fields that change like a walking character and logs the best.
    bool needsDiscovery() const { return player_.root && (!offPos_ || discoverForced_); }
    void DiscoverTick();
    uintptr_t PlayerObject() const { return follow(player_); }

private:
    struct Chain { uintptr_t root = 0; std::vector<uint32_t> hops; };
    bool resolveChain(const Ini& ini, const char* section, Chain& out);
    uintptr_t follow(const Chain& c) const;
    uintptr_t resolveFunction(const Ini& ini, const char* key);
    bool engineTeleport(uintptr_t target, const Vec3& pos, float yaw, uint64_t eventId = 0);

    BridgeFeatures f_;
    Chain player_, companion_, worldName_, objective_, combat_;
    uint32_t offPos_ = 0, offYaw_ = 0, offRot_ = 0, offHealth_ = 0, offVel_ = 0;
    uintptr_t fnEventSend_ = 0, fnBindingDefault_ = 0, fnBoundFrameCtor_ = 0, fnGetAnyBuddy_ = 0;
    uintptr_t findBuddyOnFiber();
public:
    std::atomic<uint64_t> companionId_{0};   // process name id of the partner's character, 0 = not known yet
private:
    uint64_t teleportEvent_ = 0, npcTeleportEvent_ = 0;
    uint32_t npcTeleportSlot_ = 0;
    float puppetMaxDistance_ = 40.f;
    std::string puppetSpawner_;
    float puppetTeleportDistance_ = 15.f;
    bool puppetAiOff_ = false;
    std::string puppetName_;
    std::string remoteBodySpawner_;   // NPC stand-in body (QueueRemoteBody); hidden by DropRemoteBody
    Vec3 lastMoveTarget_;
    Vec3 progressPos_;
    unsigned long long moveIssuedAt_ = 0, progressAt_ = 0;
    void SetNpcAi(const std::string& name, bool on);
    void IssueMoveTo(const std::string& name, const Vec3& pos, float yaw, int motion);
    void IssueMoveInDir(const std::string& name, const Vec3& dir, int motion);
    void SetSpeedScale(const std::string& name, float s);
    uintptr_t spawnedProcessOnFiber(const std::string& spawner);
    unsigned long long lastPuppet_ = 0, lastPuppetLog_ = 0;
    std::atomic<bool> puppetQueued_{false};
    bool engineTeleport_ = false, discoverForced_ = false;
    uint32_t offObjPos_ = 0, offObjRadius_ = 0, offObjTransition_ = 0;

    struct Snapshot { uintptr_t obj = 0; std::vector<uint8_t> self; std::vector<std::vector<uint8_t>> kids; std::vector<uintptr_t> kidPtrs; };
    Snapshot last_;
    std::map<uint64_t, int> scores_;   // key: (childIndex+1) << 32 | fieldOffset
    int discoverTicks_ = 0;

    uintptr_t componentTable_ = 0, taskMgr_ = 0, cinematicMgrPtr_ = 0, igcObjPtr_ = 0, igcArgPtr_ = 0;
    std::atomic<int> igcPlaying_{0};
    std::atomic<bool> igcQueued_{false};
    std::string cineRaw_;
    unsigned long long cineSeen_ = 0;
    std::atomic<bool> cinePlaying_{false};
    int cineState_ = -1;
    std::vector<uintptr_t> activeSubnodes_;
    std::string taskName_, chapterWorld_;
    Vec3 taskStartPos_;
    bool chapterChanged_ = false;
    std::vector<uint64_t> levels_;
    std::map<uint64_t, std::string> levelNames_;
    uintptr_t levelMgr() const;
    std::vector<std::pair<uint64_t, uintptr_t>> readLevels() const;
    std::string levelName(uint64_t sid, uintptr_t level);
};

} // namespace coop
