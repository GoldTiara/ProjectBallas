// SPDX-License-Identifier: GPL-3.0-or-later
//
// Addresses and structure offsets of the game's gameplay state and script
// engine (SLUS-20946), used by the developer menu (src/game/dev_tools.*).
// docs/ENGINE_MAP.md ("Gameplay state and the script engine") says how each
// was found. Names follow the game's own class names where the layout
// matches the well-known PC build of the same engine; the disc has no
// symbols.
//
// Only numbers live here: no code or data from the game.
#pragma once
#include <cstdint>

namespace ballas::game::sa {

namespace gameplay {

constexpr uint32_t kGp = 0x0066B870;  // the gp register the game's code runs with

// The script engine (CTheScripts). MAIN.SCM is read to kScriptSpace (main
// part 200000 bytes, then the mission being played).
constexpr uint32_t kScriptSpace = 0x006B2770;
constexpr uint32_t kScriptSpaceSize = 270000;
constexpr uint32_t kScriptsArray = 0x006AD370;  // CRunningScript[96]
constexpr uint32_t kScriptCount = 96;
constexpr uint32_t kActiveScriptsGp = 0x0418;  // CRunningScript* head of the active list
constexpr uint32_t kIdleScriptsGp = 0x041C;
// Functions.
constexpr uint32_t kScriptsProcess = 0x001F9E30;  // CTheScripts::Process(): runs every active script once a frame
constexpr uint32_t kStartNewScript = 0x001F9C60;  // (ip) -> CRunningScript*: takes an idle script, starts it at ip
constexpr uint32_t kScriptInit = 0x001F8680;      // CRunningScript::Init(this)

// CRunningScript (0xE0 bytes, same layout as the PC build).
namespace script {
constexpr uint32_t kNext = 0x00;
constexpr uint32_t kPrev = 0x04;
constexpr uint32_t kName = 0x08;    // char[8]
constexpr uint32_t kBaseIp = 0x10;  // a negative jump target is relative to it
constexpr uint32_t kIp = 0x14;
constexpr uint32_t kLocals = 0x3C;  // 32 words
constexpr uint32_t kActive = 0xC4;  // uint8
constexpr uint32_t kIsMission = 0xDC;
constexpr uint32_t kSize = 0xE0;
}  // namespace script

// Global script variables the developer menu reads (byte offsets into
// kScriptSpace, as MAIN.SCM's opcodes address them).
constexpr uint32_t kGlobalPlayerChar = 0x18;   // $PLAYER_CHAR: the player's handle (0053 create_player)
constexpr uint32_t kGlobalPlayerActor = 0x1C;  // $PLAYER_ACTOR: the player's ped handle (01F5 get_player_char)
constexpr uint32_t kGlobalOnMission = 0x674;   // $ONMISSION: 1 while a mission runs (0180 set_on_mission_flag_to)

// CClock (gp-relative). CClock::Initialise is 0x22CD20, SetGameClock(h, m, day) 0x22CD60.
constexpr uint32_t kClockMsPerMinuteGp = 0x06AC;  // uint32
constexpr uint32_t kClockLastTickGp = 0x06B0;     // uint32
constexpr uint32_t kClockHoursGp = 0x06BC;        // uint8
constexpr uint32_t kClockMinutesGp = 0x06C0;      // uint8
constexpr uint32_t kClockSecondsGp = 0x06C4;      // uint16 (game seconds of the minute, 0-59)

// CWeather (gp-relative int16s). ForceWeather 0x2BDF50 sets the forced type,
// ForceWeatherNow 0x2BDF60 sets all three, ReleaseWeather 0x2BDFC0 sets the
// forced type to -1.
constexpr uint32_t kWeatherOldGp = 0x0C34;
constexpr uint32_t kWeatherNewGp = 0x0C38;
constexpr uint32_t kWeatherForcedGp = 0x0C3C;

// CTimer (gp-relative floats).
constexpr uint32_t kTimeStepGp = 0x0944;

// The ped pool (CPools::ms_pPedPool at gp + kPedPoolGp): objects, byte map,
// size. A ped handle is (index << 8) | the slot's byte map flags.
constexpr uint32_t kPedPoolGp = 0x0828;
constexpr uint32_t kPedSize = 0x810;
// CPed / CPlaceable.
constexpr uint32_t kPlaceableMatrix = 0x14;  // CMatrix*: right, up, at, position (4 floats each)

}  // namespace gameplay

// Script opcodes (MAIN.SCM bytecode) the developer menu uses. Parameters
// are written by scm::Writer; a set high bit (0x8000) negates a condition.
namespace op {
constexpr uint16_t kNop = 0x0000;
constexpr uint16_t kWait = 0x0001;              // (ms)
constexpr uint16_t kGoto = 0x0002;              // (label)
constexpr uint16_t kAddFloatLocal = 0x000B;     // (local float, value)
constexpr uint16_t kGotoIfFalse = 0x004D;       // (label)
constexpr uint16_t kTerminate = 0x004E;
constexpr uint16_t kSetCharCoordinates = 0x00A1;  // (char, x, y, z); moves the car when the char is in one
constexpr uint16_t kCreateCar = 0x00A5;         // (model, x, y, z) -> car
constexpr uint16_t kSetTimeOfDay = 0x00C0;      // (hours, minutes)
constexpr uint16_t kAndOr = 0x00D6;             // (count/kind of the conditions that follow)
constexpr uint16_t kIsCharInAnyCar = 0x00DF;    // (char)
constexpr uint16_t kAddScore = 0x0109;          // (player, money)
constexpr uint16_t kAlterWantedLevel = 0x010D;  // (player, level)
constexpr uint16_t kClearWantedLevel = 0x0110;  // (player)
constexpr uint16_t kSetTimeScale = 0x015D;      // (scale)
constexpr uint16_t kDoFade = 0x016A;            // (ms, 0 out / 1 in)
constexpr uint16_t kGetCharHeading = 0x0172;    // (char) -> float
constexpr uint16_t kSetCarHeading = 0x0175;     // (car, float)
constexpr uint16_t kGiveWeaponToChar = 0x01B2;  // (char, weapon type, ammo)
constexpr uint16_t kSetPlayerControl = 0x01B4;  // (player, on)
constexpr uint16_t kForceWeatherNow = 0x01B6;   // (type)
constexpr uint16_t kReleaseWeather = 0x01B7;
constexpr uint16_t kMarkCarAsNoLongerNeeded = 0x01C3;  // (car)
constexpr uint16_t kSetMaxWantedLevel = 0x01F0;  // (level)
constexpr uint16_t kSetCharHealth = 0x0223;      // (char, health)
constexpr uint16_t kRequestModel = 0x0247;       // (model)
constexpr uint16_t kHasModelLoaded = 0x0248;     // (model)
constexpr uint16_t kMarkModelAsNoLongerNeeded = 0x0249;  // (model)
constexpr uint16_t kSetCharProofs = 0x02AB;      // (char, bullet, fire, explosion, collision, melee)
constexpr uint16_t kGetGroundZ = 0x02CE;         // (x, y, z) -> float
constexpr uint16_t kLoadCutscene = 0x02E4;       // (name)
constexpr uint16_t kStartCutscene = 0x02E7;
constexpr uint16_t kHasCutsceneFinished = 0x02E9;
constexpr uint16_t kClearCutscene = 0x02EA;
constexpr uint16_t kRestoreCameraJumpcut = 0x02EB;
constexpr uint16_t kAddArmourToChar = 0x035F;    // (char, amount)
constexpr uint16_t kSetCameraBehindPlayer = 0x0373;
constexpr uint16_t kLoadAllModelsNow = 0x038B;
constexpr uint16_t kStoreCarCharIsInNoSave = 0x03C0;  // (char) -> car
constexpr uint16_t kActivateSaveMenu = 0x03D8;   // opens the save screen, as a safehouse's save point does
constexpr uint16_t kLoadScene = 0x03CB;          // (x, y, z)
constexpr uint16_t kLaunchMission = 0x0417;      // (mission index): load_and_launch_mission_internal
constexpr uint16_t kFailCurrentMission = 0x045C;
constexpr uint16_t kSelectInterior = 0x04BB;     // (interior)
constexpr uint16_t kRequestCollision = 0x04E4;    // (x, y)
constexpr uint16_t kGetOffsetFromCharInWorld = 0x04C4;  // (char, dx, dy, dz) -> x, y, z
constexpr uint16_t kHasCutsceneLoaded = 0x06B9;
constexpr uint16_t kTaskJetpack = 0x07A7;        // (char)
constexpr uint16_t kSetCharInterior = 0x0860;    // (char, interior)
constexpr uint16_t kFixCar = 0x0A30;             // (car)
}  // namespace op

}  // namespace ballas::game::sa
