// SPDX-License-Identifier: GPL-3.0-or-later
//
// Addresses and structure offsets the PC control scheme reads and writes
// (SLUS-20946 v3.00): where the player is, what they are in, the camera and
// the pause flag. docs/CONTROLS.md says how each was found. Names follow the
// well-known PC build of the same engine where the layout matches it; the
// disc has no symbols.
//
// Only numbers live here: no code or data from the game.
#pragma once
#include <cstdint>

namespace ballas::game::sa::controls {

constexpr uint32_t kGp = 0x0066B870;  // the gp register the game's code runs with

// CWorld::Players[]: CPlayerInfo, 0x1BC bytes each, the CPlayerPed* first.
constexpr uint32_t kPlayers = 0x0070A160;
constexpr uint32_t kPlayerInfoSize = 0x1BC;

// CPed.
constexpr uint32_t kPedFlags = 0x4A4;           // first word of the ped flags (PC +0x46C)
constexpr uint32_t kPedFlagInVehicle = 1u << 8;  // bInVehicle: set once seated, cleared on getting out
constexpr uint32_t kPedVehicle = 0x5CC;         // CVehicle* the ped is in (PC +0x58C)

// CEntity / CVehicle.
constexpr uint32_t kEntityModel = 0x22;      // int16 model index (BMX 481, as on PC)
constexpr uint32_t kVehicleSubclass = 0x5D0;  // the PC build's vehicle subclass numbers (PC +0x594)
enum VehicleSubclass : uint32_t {
  kAutomobile = 0, kMonsterTruck = 1, kQuad = 2, kHeli = 3, kPlane = 4, kBoat = 5, kTrain = 6,
  kRcHeli = 7, kRcPlane = 8, kBike = 9, kBmx = 10, kTrailer = 11,
};

// TheCamera (CCamera) and its three CCams.
constexpr uint32_t kTheCamera = 0x006FF090;
constexpr uint32_t kCameraActiveCam = 0x59;  // uint8 index into the cams
constexpr uint32_t kCameraCams = 0x174;
constexpr uint32_t kCamSize = 0x238;
// CCam.
constexpr uint32_t kCamMode = 0x0C;          // int16, the PC build's mode numbers
// Minus the vertical angle. Writing the angles alone does not last: the
// follow cameras work them out again from their position (kCamFollowPoints).
constexpr uint32_t kCamTrueAlpha = 0xA4;
// kCamBeta again, in [0, 2 pi): the angle the camera ended its last frame at.
constexpr uint32_t kCamTrueBeta = 0xA0;
constexpr uint32_t kCamAlpha = 0xAC;         // vertical angle (radians; negative raises the camera to look down)
constexpr uint32_t kCamAlphaSpeed = 0xB0;
constexpr uint32_t kCamBeta = 0xBC;          // horizontal angle (radians, grows as the view turns left)
constexpr uint32_t kCamBetaSpeed = 0xC0;
// The view direction (unit vector) and the camera's position, kept in four
// places (source, its copy, and two points close to it). On foot the follow
// camera derives its angle from where it stands around the player each
// frame, so a mouse turn rotates these points about the player too.
constexpr uint32_t kCamFront = 0x190;
constexpr uint32_t kCamFollowPoints[] = {0x19C, 0x1A8, 0x1D8, 0x1E4};
constexpr uint32_t kCamTargetEntity = 0x21C;  // the ped on foot, the vehicle when driving
constexpr uint32_t kPlaceableMatrix = 0x14;   // CEntity: CMatrix*
constexpr uint32_t kMatrixForward = 0x10;     // CMatrix: forward axis (x, y, z)
constexpr uint32_t kMatrixPos = 0x30;         // CMatrix: position (x, y, z)
enum CamMode : int16_t {
  kModeBehindCar = 3, kModeFollowPed = 4, kModeSniper = 7, kModeRocketLauncher = 8, kModeFirstPerson = 16,
  kModeCamOnAString = 18, kModeBehindBoat = 22,
};

// Limits of the follow camera's vertical angle when the stick tilts it
// (measured: full stick for a second each way).
constexpr float kCamAlphaMin = -1.4835f;  // 85 degrees above the player
constexpr float kCamAlphaMax = 0.7854f;   // 45 degrees below

// CPad::Pads[0].NewState (CControllerState: int16 sticks -128..127 and
// buttons 0/255, PC layout), as the game filled it from the pad this frame.
constexpr uint32_t kPad0NewState = 0x007016C0;

// CTimer::m_UserPause (uint8, gp-relative): set while the pause menu is open.
constexpr uint32_t kUserPauseGp = 0x094C;

}  // namespace ballas::game::sa::controls
