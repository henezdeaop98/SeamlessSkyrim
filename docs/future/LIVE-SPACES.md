# Live spaces: two spaces the engine holds as loaded, and a crossing that only moves the player

Status: plan, not started (crossing branch, 2026-12-03). Engine facts below were read on AE 1.6.1170
from the running game (the call lists of IDs 40744, 13316 and 13317); names marked (guess) are not
confirmed.

## The idea

Today a crossing runs the engine's whole change of space (`TES::SetCurrentCell` into an interior, ID
13317 out to a street) inside its door teleport (ID 40438 -> 40744), with hooks cutting the parts
that rebuild what is already there (APPROACHES.md, 2). What is left is still one long frame: every
system that assumes "one current space" is re-pointed at once, and every listener is told at once.

Instead: both spaces are loaded *as far as the engine is concerned*, all the time the player is near
the door. The spaces stay where they are (an interior at its own coordinates, joined to the street
by the door mapping, as now). The crossing becomes our own routine, `SetPlayerSpace`, which changes
only what has to change in the same frame, and moves everything else to the frames before and after.

## What is already "loaded" today (RemoteCell)

| | Space behind the door |
|---|---|
| Cell state | kAttached (IDs 18976, 19063 on our root) |
| Its people | high process, full AI (`MoveToHigh`; the engine doesn't demote them while attached) |
| Physics | its own `bhkWorld`, stepped by us in the engine's own Havok job |
| Lights | its own light scene (`LightScene`), handed over as they are on crossing |
| Drawn | merged into the player's scene by the door mapping (the main pass draws it) |

So the second space is mostly live already. What the engine doesn't have is the idea that it is
*one of the spaces the game is in*.

## What is single in the engine

Each row: who holds it, how a crossing changes it now, and when it has to change.

| State | Where | Changed now by | Must change |
|---|---|---|---|
| The current space | `TES::interiorCell`, grid (`TES::gridCells`), worldspace | 13316 / 13317 / 13315 | in the flip |
| The player's cell | player's `parentCell`, its cell's reference lists | 40744: + 0xF2 ID 19032 (leave cell), + 0x19B ID 19411 (`AddReference`, which also sends the cell change) | in the flip |
| The player's physics | character controller and animation graph in the cell's `bhkWorld` (`BShkbAnimationGraph` + 0x238) | `InitHavok` inside 19411; 40744 + 0x53B ID 37507 (controller steps) | in the flip |
| The stepped world | `*ID 400440`, the job ID 18870 / 18897 | the change of space | in the flip (we already step the other one, so either can be "ours") |
| Scene root and culling | `TES::objRoot`; the world scene's room graph (`ShadowSceneNode::SetPortalGraph`, ID 106385) | 13316 + 0x37C (null), attach + 0x140; 13317 + 0x78 | in the flip |
| World light scene | `shadowSceneNode[0]` lights | 13317 + 0x34C `RemoveAllLights` (106338); attaches queue lights | early (lights are moved as they are today) |
| Sky and weather mode | `Sky` (interior or exterior), sun, image space | 40744 + 0x179 / + 0x183 (Sky, ID 26227 guess: set mode) | in the flip; the first frame lit wrongly is likely this (FrameHooks hides it) |
| Outdoor systems | terrain / LOD (`BGSTerrainManager::Update`, 31802), grass (15375 `RemoveCellGrass`), world-map clouds (53142), water | 13316 / 13317 | early (the merged street keeps them live indoors already) or late |
| Cell buffers | interior buffer (`TES` + 0xC8), exterior buffer (+0xD0) | 13316 + 0x778 (13435), unloads 13721 | late, guarded (KeepHeld) |
| Detach of the space left | 19130 / 19046 per cell | 13316 + 0x3A1, + 0x50E, + 0x58E; 13317 + 0x82, + 0x1F3 | never (hooked away today: keepGridOnEntry, keepInteriorOnExit, RoomLeftDetachHook) |
| Attach of the space entered | 18976, 19063, 19059 (ref lights), 18978 | 13316 + 0x66B.. + 0x76D; 13317 + 0x480.. | never (it is attached: RoomAttachHook does the leftovers) |
| Location, music, quests, mods | the player's cell event (`BGSActorCellEvent`), ID 19411 + 0x257 -> 40466 -> 20039 sinks; `GetLocation` (18905) | inside 19411 | late: a frame or more after the flip, spread |
| Waits | task pool (75708), pathing (30451), job list (13291 + 0x205) | 13316 / 13317 / 40438 | skipped (hooked today) |
| Fades | `BSFadeNode` fade-in only in the player's cells | after the change | late (ShowAtOnce today) |
| Actors' process lists | ID 41313 / 41314 / 41315 after the attach (guess: process lists re-sorted for the new space) | 13316 + 0x6A0.. 0x6EF; 13317 + 0x4AC.. | unknown: find out |
| Havok world locks | IDs 77905 / 77906 / 77908 / 77909 around attaches (guess: world write lock / unlock) | 13316, 13317 | with whatever they guard |

## The crossing as our own routine

**Before (while the player walks up to the door, a few ms a frame):**
- Space behind the door attached and live (as now), its lights in its own scene, ready to be handed.
- Outdoor systems kept running for the street (as the merge does indoors already).
- The new space's room graph, sky parameters and image space worked out in advance.

**The flip (one frame, the target: a normal frame):**
1. Player out of the old cell's lists and into the new one's, *without* sending the cell change.
2. The player's controller and graph into the new cell's `bhkWorld`; position set by the door mapping.
3. `TES` current interior / grid / worldspace set; the engine steps the new world, we step the old.
4. Scene root, room graph and light scenes swapped (lights as they are).
5. Sky mode and image space set before the frame is drawn.

**After (spread over the next frames):**
- The player's cell change and location change sent to listeners (quests, music, mods).
- Fades, buffers, outdoor systems that weren't needed in the flip.

## Unknowns to settle first, each with an experiment

1. **Where today's frame goes on this load order:** the Sampler profiles (crossing branch writes one
   per crossing, `tools/crossing_report.py`). Decides what the flip must beat.
2. **Can the cell change be sent late?** Hook ID 19411's dispatch (+0x257 -> 40466) during a seamless
   crossing, queue it, send it two frames later; watch quests that react to entering (a shop's
   greeting, a location's discovery), music, and DynDOLOD.
3. **What 41313 / 41314 / 41315 do** (process lists?), and what breaks if they run a frame late.
4. **What sets the sky mode**, and whether setting it in the flip removes the wrongly lit first frame
   (then `FrameHooks`' repeated frame can go).
5. **Moving the player between two attached cells without 13316 / 13317:** ID 19411 alone (it does
   the reference lists and `InitHavok`), then the `TES` fields by hand. Crash risks recorded in
   ENGINE.md: the room graph left null (actor cull crash), the interior buffer pushing out a held
   cell, the player's graph in the wrong Havok world, the sky cell attached twice.

## Phases

1. Measure (profiles) and settle unknowns 2-4 as hooks on today's crossing: each makes the frame
   shorter even if the rest never comes.
2. `SetPlayerSpace` for street -> room only, behind an ini switch, falling back to today's crossing.
3. Room -> street, then room -> room. City gates (worldspace change) last.
