# Map of the game's gameplay state and script engine

What the in-game developer menu (F1, `src/game/dev_tools.*`,
`src/devmenu/`) needs from SLUS-20946: the script engine it runs its own
scripts through, and the state it shows. The constants are in
[`src/game/sa_gameplay.h`](../src/game/sa_gameplay.h). This page holds
addresses, offsets and counts only, nothing from the game itself.

## How it was found

A RAM dump in free roam (`--trace-frame 6600+1`, after the intro with the
pad script from the high-level renderer's captures) and the disassembly of
the executable. The script engine turned out to have the same layout as the
PC build of the same engine, so the PC's well-known structure served as a
guide, and every address below was checked in the PS2 code or in RAM.

- `CTheScripts::Init` (`0x1F8B30`) is the only code that references the
  text `main.scm`: it clears 270000 bytes at `0x6B2770` (the script space),
  reads MAIN.SCM there, puts the 96 `CRunningScript`s at `0x6AD370` (0xE0
  bytes each) on the idle list (`gp + 0x41C`) and empties the active list
  (`gp + 0x418`).
- `StartNewScript(ip)` (`0x1F9C60`) takes the first idle script, runs
  `CRunningScript::Init` (`0x1F8680`), sets its instruction pointer
  (`+0x14`), puts it at the head of the active list and sets its active flag
  (`+0xC4`). `0x1F9D00` is the variant that takes a given script index.
- `CTheScripts::Process` (`0x1F9E30`, called once a frame) walks the active
  list from its head and runs each script (`0x1FA780`).
- In the RAM dump the active list holds the game's usual scripts by name
  (`main`, `intro`, `help`, `flow`, ...), each with its instruction pointer
  inside the script space.

## The script engine

`CRunningScript` (0xE0 bytes): next and previous in its list (`+0x00`,
`+0x04`), name (`char[8]`, `+0x08`), base address (`+0x10`), instruction
pointer (`+0x14`), the call stack, 32 local variables (`+0x3C`), two timers
(`+0xBC`, `+0xC0`), the active flag (`+0xC4`) and the mission flag
(`+0xDC`).

Jumps in the bytecode take an int32: a positive target is an offset into the
script space, a negative one an offset from the script's base address. That
is what lets the menu run scripts that live outside the script space: the
bridge (`src/game/script_bridge.*`) writes the bytecode into a slot at
`0x80000` (the EE kernel's area, which the game never touches), starts it
with `StartNewScript` from an entry hook on `CTheScripts::Process`, and points
the script's base at the slot. The new script is at the head of the active
list, so it runs in that same Process call. A slot is free again once no
active script has its base there.

MAIN.SCM's header is a chain of jumps over its segments: global variables,
the model names, the missions (main script size, mission count, each
mission's offset in the file) and the streamed scripts. Each mission script
names itself near its start (`03A4 script_name`). The main script shows a
mission's title (`00BA print_big` with a text key from the GXT's MAIN table)
just before it launches it (`0417 load_and_launch_mission_internal`), which
is how the menu titles its mission list.

Global variables the menu uses (byte offsets into the script space):
`$PLAYER_CHAR` `0x18` (the player, from `0053 create_player`),
`$PLAYER_ACTOR` `0x1C` (the player's ped, from `01F5 get_player_char`) and
`$ONMISSION` `0x674` (from `0180 set_on_mission_flag_to`).

## Clock, weather, peds

- `CClock` (gp-relative): `Initialise(ms per minute)` at `0x22CD20` and
  `SetGameClock(hours, minutes, day)` at `0x22CD60` write the milliseconds
  per game minute (`gp + 0x6AC`, uint32), the last tick (`+0x6B0`), month
  and day (`+0x6B4`, `+0x6B8`), hours (`+0x6BC`, uint8), minutes (`+0x6C0`,
  uint8), seconds (`+0x6C4`, uint16) and the weekday (`+0x6C8`). The update
  just after rolls seconds into minutes into hours into days.
- `CWeather` (gp-relative int16s): old type `+0xC34`, new type `+0xC38`,
  forced type `+0xC3C` (-1: none). `ForceWeather` (`0x2BDF50`) sets the
  forced type, `ForceWeatherNow` (`0x2BDF60`) all three, `ReleaseWeather`
  (`0x2BDFC0`) clears the forced type. The weather region is `+0xC40`.
- The ped pool (`gp + 0x828`): objects, byte map, size (74 on the PS2);
  peds are 0x810 bytes. A ped handle is (index << 8) | the slot's flags, and
  a slot whose byte map entry has bit 7 set is free. `CPlaceable` keeps its
  matrix pointer at `+0x14` (right, forward, up, position).
- `CTimer`: the time step is the float at `gp + 0x944`.

## Data the menu reads from the disc

- `DATA/VEHICLES.IDE`, section `cars`: model id, model name, class, and the
  key of the display name in `TEXT/AMERICAN.GXT`.
- `TEXT/AMERICAN.GXT`: version 4 (8-bit text). A `TABL` list of tables
  (name, offset), MAIN first; each table has `TKEY` entries (text offset,
  key hash) and `TDAT` text. The key hash is the CRC-32 of the upper-cased
  key without the final inversion.
- `ANIM/CUTS.IMG`: a `VER2` archive; its `.CUT` entries name the cutscenes
  `02E4 load_cutscene` takes.

## Not yet mapped

- `CWorld::Players` and `CPlayerInfo` (money, wanted level, the player's
  vehicle): the menu changes them through script commands but cannot show
  them yet.
- Ped and vehicle fields (health, armour, vehicle health).
