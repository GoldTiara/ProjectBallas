# Controls

ProjectBallas has two keyboard schemes, chosen in the launcher's **Controls**
tab or in the settings file (`[controls] scheme = pc | ps2`). A connected
gamepad always works on top of either, with the PlayStation layout.

## PC scheme (default)

The PS2 game gives each pad button a different job depending on what the
player is doing: Cross sprints on foot and accelerates in a car, Square jumps
on foot and brakes in a car. A PC player expects one key per job instead (W
walks forward and accelerates). The PC version of the game solves this in its
control manager, which presses pad buttons per job and context; ProjectBallas
does the same on the host:

1. Every vblank the runner reads where the player is from guest memory
   (`game::read_player_view`, `src/game/player_view.*`): pause menu open, on
   foot, or seated in a vehicle and which kind.
2. `input::PcControls` (`src/input/pc_controls.*`, no SDL, unit tested in
   `tests/test_input.cpp`) turns the keys and mouse into the pad buttons that
   do each job in that context.
3. The mouse turns the camera. When the camera follows the player, on foot
   (mode 4) or in their vehicle (modes 3, 18 and 22, aimed at the vehicle),
   sideways motion is written straight into the camera's horizontal angle,
   so it turns exactly as far as the mouse moves, like on PC, at the same
   speed on foot and in vehicles; a vehicle camera then swings back behind
   the vehicle by itself, as with the stick. Earlier the vehicle cameras got
   the mouse as a stick push, which the game's dead zone and turn
   acceleration made feel slower than on foot. On foot the camera works its
   angle out again every frame from where it stands around the player, so
   the turn also rotates the camera's position points (+0x19C, +0x1A8,
   +0x1D8, +0x1E4) and the horizontal part of its view direction (+0x190)
   about the player; with only the angle written, the camera eased back
   each frame and jumped as the next turn came, more so while walking. The
   turn is applied once per game frame, at the start of its drawing
   (`kRenderFrame`, after that frame's logic), with everything the mouse
   moved since the last frame. Vertical motion, and all
   mouse motion while aiming, pushes the right stick: the follow camera
   eases its vertical angle back to the one the stick last set (kept
   somewhere not found yet), so only the stick moves it for good. The
   window's events are read every vblank, not only when a frame is shown,
   so at a low frame rate the mouse still reaches the game on its next
   frame.
4. The window hides the pointer and uses relative mouse motion while the game
   runs; it lets the pointer go in the pause menu, in the developer menu (F1)
   and when the window loses focus.

Settings: `mouse_sensitivity` (percent, 10-400, 100 = about 0.0025 radians a
pixel) and `invert_mouse_y`. The scheme needs the known executable
(SLUS-20946 v3.00); with another one the runner falls back to the PS2 scheme.

| When | Keys | Does (PS2 button) |
| --- | --- | --- |
| always | Esc | pause menu (Start) |
| always | V | camera view (Select) |
| always | Y / N | answer yes / no (d-pad right / left) |
| always | I J K L | turn the camera without a mouse (right stick) |
| on foot | W A S D | move (left stick); hold Left Alt to walk |
| on foot | Mouse | turn the camera |
| on foot | Space | sprint, swim (Cross) |
| on foot | Left Shift | jump, climb (Square) |
| on foot | F / Enter | enter a vehicle (Triangle) |
| on foot | Left mouse / Left Ctrl | attack, fire (Circle) |
| on foot | Right mouse | target, aim (R1) |
| on foot | Mouse wheel / Q E | previous / next weapon (L2 / R2) |
| on foot | Tab | action, centre the camera (L1) |
| on foot | C | crouch (L3) |
| on foot | Middle mouse | look behind (R3) |
| on foot | G / H | recruit / dismiss gang members (d-pad up / down) |
| on foot | arrows | d-pad |
| driving | W / S, Up / Down | accelerate / brake, reverse (Cross / Square) |
| driving | A D, Left / Right | steer (left stick) |
| driving | Keypad 8 / 5 | lean forward / back on motorbikes (left stick) |
| driving | Space | handbrake (R1) |
| driving | Left mouse | vehicle weapon (Circle) |
| driving | Left Ctrl / Left Alt | nitro, vehicle weapon (L1) |
| driving | Q / E | look left / right, both: behind (L2 / R2) |
| driving | H / Caps Lock | horn, siren (L3) |
| driving | R / mouse wheel | radio station (d-pad up / down) |
| driving | 2 | sub-mission (R3) |
| driving | F / Enter | get out (Triangle) |
| driving | Mouse | look around (right stick) |
| cycling | W | pedal, tap to go faster (Cross) |
| cycling | Left Shift / Left mouse | bunnyhop (Circle) |
| cycling | S, Space, A D, Q E, 2, F | as when driving |
| flying | W / S | thrust, climb / reverse, descend (Cross / Square) |
| flying | A D | roll (left stick) |
| flying | Keypad 8 / 5 or Up / Down | pitch (left stick) |
| flying | Q / E | rudder (L2 / R2) |
| flying | Left mouse / Left Alt | primary weapon (Circle) |
| flying | Left Ctrl | secondary weapon (L1) |
| flying | Space / 2 | hover / landing gear (L3 / R3) |
| menus | arrows, W A S D, mouse wheel | move (d-pad) |
| menus | Enter, Space, left mouse | select (Cross) |
| menus | Esc, Backspace, right mouse | back (Triangle) |
| menus | Q / E, Tab, F | L1 / R1, Square, Circle |

Keys and mouse buttons held when the pause menu opens or closes are ignored
until released. Esc goes back in the menu (Triangle), which closes it from the
top level; without this, the same Esc still held when play resumed pressed
Start and paused again, in a loop.

A mouse wheel notch becomes a press of 3 vblanks followed by a 3-vblank gap,
so the game (30 frames a second) sees each one; at most 4 notches queue.

## PS2 scheme

One key per pad button, the same in every context: W A S D left stick,
I J K L right stick, arrows d-pad, Space Cross, Left Shift Square, F Triangle,
E Circle, Q / R L1 / R1, Z / C L2 / R2, Enter Start, Backspace Select.

## What the scheme reads in the game

Constants in `src/game/sa_controls.h`. All were found with `--dump-ram`
(raw 32 MB main memory at chosen vblanks) and `--deterministic` runs whose
`--pad-script` differs in one input, then confirmed in the disassembly where
noted. Names follow the PC build where the layout matches it.

| What | Where | How it was found |
| --- | --- | --- |
| `CPad::Pads[0].NewState` | `0x7016C0` | int16s that were 0 / 255 with L1 up / held and -128 with the right stick left: sticks at +0..+6, L1 at +8 as in the PC `CControllerState`. A second copy follows at `0x7016E8`. |
| `TheCamera` | `0x6FF090` | The active cam index is the byte at +0x59, multiplied by 0x238 (`((i*9)*8-i)*8`) in many functions (e.g. `0x1343D0`); the cams start at +0x174. |
| `CCam` mode, angles | +0x0C, +0xAC / +0xBC | With the right stick held, beta (+0xBC) moved and its speed (+0xC0) was non-zero; the mode is 4 (follow ped) on foot and 18 (on a string) on the bike, as on PC. Alpha (+0xAC, speed +0xB0) moved with the stick's Y between -1.4835 and 0.7854. |
| `CCam` position and view direction | +0x19C, +0x1A8, +0x1D8, +0x1E4 / +0x190 | Comparing RAM after a right-stick turn with no turn: besides beta, true beta (+0xA0) and beta speed, these points moved around the player and the front vector's x, y became (-cos beta, -sin beta). Rotating them about the player with a mouse turn made the turn last exactly (1.0 radian queued, 1.0 kept), standing and walking. |
| `CCam` target entity | +0x21C | The only pointer in the camera that changed from the player ped to the bike when getting on. |
| `CWorld::Players` | `0x70A160` | Holds the player ped's address; referenced by many functions with a stride of 0x1BC (`((i*8-i)*16-i)*4`, e.g. `0x13F848`). |
| `CPed` in-vehicle flag, vehicle | +0x4A4 bit 8, +0x5CC | Bit 8 of the flags word set once seated (not while getting on), the vehicle pointer set at the same time. The vehicle's +0x468 points back at the ped (its driver). |
| `CVehicle` subclass | +0x5D0 | 10 on the BMX (model 481 at +0x22), with 9 (bike) at +0x5CC: the PC numbering (+0x594 / +0x590 there). Other vehicle kinds are assumed to follow the PC numbers. |
| `CTimer::m_UserPause` | gp + 0x94C (`0x66C1BC`) | Byte set while the pause menu is open; written only in `0x27B4B4`-`0x27B994` and read by the audio code to pause sound. |

Not found yet: where the follow camera keeps the vertical angle the stick set
(writing alpha, true alpha at +0xA4, the copies at `0x665A04`, gp + 0x554 and
the camera's front vector does not last; moving the camera's position points
up or down with it, as for the horizontal turn, is the next thing to try; the game eases back within about 20
vblanks). Finding it would let the mouse move the camera vertically directly
too.
