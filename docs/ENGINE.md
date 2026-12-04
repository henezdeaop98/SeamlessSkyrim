# Engine facts

Skyrim AE 1.7.104, IDs from the Address Library; where SE 1.5.97, AE 1.6.1170 and AE 1.6.353 differ is at
the end. These were expensive to find. Add new ones in the same change that needed them.

## Cells and spaces

- **One current space.** The engine runs either one interior (`TES::interiorCell`) or one exterior
  grid (`TES::gridCells` plus LOD). Rendering, lighting, AI, Havok stepping, sky and weather all
  follow it. Everything here is about keeping a second space alive beside it.
- **Leaving a cell** detaches it, and its actors leave high process. Its references stay in
  memory.
  - The first probe (Dragonsreach → street → Bannered Mare) saw cells drop to `DataLoaded` with
    their 3D freed.
  - Interiors in the interior buffer have since been seen keeping their 3D (state Unattached,
    3D yes), and an attach then has nothing to build.
- **Preloading:** the engine loads the data of interiors linked from nearby doors
  (`bPreloadLinkedInteriors`), so exterior → interior targets are in memory early.
- **Interior → exterior:** the linked door is a persistent reference with no parent cell until
  the exterior loads, so its cell has to be resolved and loaded by us.
- **Attaching a cell that isn't current** (reversed from `TES::SetCurrentCell`):
  - ID 19111 (cell) loads its temporary references.
  - ID 18976 (cell, node) attaches it under any parent node; `SetCurrentCell` passes
    `TES::objRoot`. The cell gets its own `bhkWorld`.
  - ID 19063 (cell, true) finishes: state Attached, actors in high process with 3D. Its gate
    (ID 13308) only checks the cell's state, not whether the cell is current.
  - The attach also installs the cell's room graph in the world light scene
    (`ShadowSceneNode::SetPortalGraph`, slot 0): put the world's back, or the main view culls
    with the other cell's rooms (actors vanish, crashes).
- **Fading in** goes by the `BSFadeNode` at a reference's 3D root (`currentFade`, ID 19384 takes
  the 3D), and only in the cells the player is in: a remote cell's freshly loaded references stay
  at 0 unless shown by hand (`ShowFadedIn`, the topmost fade nodes only). Fade nodes inside
  another one (a model in a model: 23 in Whiterun's nine market cells) stood at 1 untouched.
- **Detaching:** take the cell's 3D off our root first, then call ID 19130 (cell, true).
  Detached with the 3D still under our root, it took `objRoot`'s first child instead, the
  temporary node manager (`TES+0x98`). The game then crashed in its update (`NiAVObject::Update`
  from ID 13292).
- **A trip with the loading screen into a cell we hold attached** (Fort Greymoor's trapdoor into
  the prison merged behind another door): the engine makes it the player's cell as it is. Detached
  after that (released on arrival), the frame never ended: the current interior's update (ID
  18889, only for a cell in state Attached) signals frame event 13 (ID 69514), and a job of the
  frame (ID 39068) waits for it (ID 69516) while Main::Update waits for the jobs (ID 35409).
  Release before the trip (`BeforeEngineTrip`).
- **Interior buffer** (`TES+0xC8`): detaching puts a cell at its front, and the one falling off
  the end is unloaded by ID 13721. ID 13721 has about 25 callers, and a cell we still hold must
  not go through any of them: hooked at its entry (`RemoteCell::InstallGridHook`). A held cell
  unloaded the same way crashed in ID 13292.
  - Its size is `uInterior Cell Buffer` (ID 358814). Entering an interior puts it at the front
    (`TES::SetCurrentCell` + 0x778), so the engine never pushes out the player's own. Our detach
    of a room let go of while the player stays can: at size 1, the next frame crashed (the sky
    update, or the player's animation graph, whose Havok world at `BShkbAnimationGraph` + 0x238
    was the unloaded cell's). Kept loaded too while we detach (`KeepHeld`). `get_state` shows
    `player.havok`: the cell's world and each graph's, which must match.
- **Persistent references** (a town's houses, porches, paving) belong to the worldspace's
  persistent cell. The grid hangs their 3D under the cell they stand in, and takes it off some
  frames after the player goes inside.
  - Loaded at game start, the save has them with 3D.
  - Loaded indoors after the player was outdoors in the same session, those around the door
    have no 3D, so there is no collision under the door either. `RemoteCell::PersistentIn` queues
    them, but not doors. Launched with a save in Tamriel, so do WhiterunWorld's (137 at its gate).
  - **Queuing a reference's 3D** as `TESObjectREFR::Enable` (ID 19800) does: ID 13057 (`*ID 400332`
    the model loader, ref, priority ID 13321 (TES, its cell, 0), false); read on the loader
    threads, set on the main thread. It counts the reference in its cell's
    `loadedData->queuedRefCount` (ID 19151): a cell without loaded data (a reference still filed
    under the persistent cell) crashed there. Both ends of the task (`QueuedReference` vtable
    slot 12, ID 13022, which sets the 3D, and slot 20 → ID 13023) count it off again (ID 19152),
    with 3D or without, so a reference whose model doesn't load doesn't hold the cell's count up.
    `Load3D(true)` is not a request to queue: it is what the loader threads call, and parks the
    3D in thread-local storage. `Load3D(false)` on the main thread: ~6 ms each from disk.
  - 3D loaded while its cell isn't attached (`Load3D`, also `Set3D` again) hangs nowhere, and the
    engine's later attach of the cell leaves it so: it hangs only the 3D it loads itself. ID 19165
    (cell, ref, true, false) hangs one reference's 3D into its cell, as the cell attach does for
    each (ID 18976 → ID 19187); the cell must have its 3D. Also after the engine's own trip with
    its loading screen: a street let go just before it came back without them (Riften's canal
    walk outside Beggar's Row, the player in the canal).
  - ID 19165 reads the cell's portal graph (ID 19167: the cell's own, else its worldspace's, ID
    20513 = `TESWorldSpace::portalGraph`). Loading a save clears the worldspace's graph, then
    moves the save's actors into their cells (ID 19799), hanging the 3D of any that has 3D into a
    cell ID 13308 (TES, cell, false) counts as loaded: kBuilding3D to kAttached. An elk with 3D in
    an unattached Tamriel cell crashed that (`RemoteCell::UnloadDetachedExteriors`).
  - Walking out once, Markarth's ground statics (`MrkDocksideLand01`, temporary references of
    MarkarthMines) became persistent references of a runtime cell `FF000A96 'Wilderness'`, whose 3D
    hangs under `TES::objRoot` outdoors. Why isn't known.
  - WhiterunWorld has such a runtime cell too (`FF000A96`, its node at cell 0,0 under `objRoot`):
    Dragonsreach's entrance (00056ABF), its bridge and the walls round it are filed under it. It
    counts as attached only some frames after the player arrives outdoors. ID 19165 hangs a
    reference into it, and that survives loading a save.
  - A persistent reference with 3D that hangs nowhere stays so: no attach and no load of a save
    hangs or reloads it (the engine sees it has 3D). Bridge `scene_check` lists them ("hangs
    nowhere"); `re_call 19165 [{cell}, {ref}, {bool: true}, {bool: false}]` puts one back.
- **Land meshes** are built only when a cell is loaded into the engine's own grid (IDs 13285 and
  13427 call it right after 19063). A remote cell needs it called itself (`RemoteCell::AttachOne`),
  ~1 ms a land; it can come frames after the attach.
- **`TESWorldSpace::LoadCell`** reads a cell that isn't in memory from the plugin files on the
  calling thread (ID 20456 `TESFile::SeekCell`, the land's record decompressed): 3-6 ms for a
  Tamriel cell outside Whiterun's gate; a cell in memory is only looked up. `RemoteCell::Read`
  spreads it over the frames before an attach.
- **A cell read from the files and never attached** (`LoadCell`, with or without ID 19111's
  temporary references) crashed the AI update (ID 36031 under 35600 -> 35567), also after
  loading a game. Attached and detached again (IDs 18976, 19063, 19130) it stays kUnattached like
  a cell walked past.
- **A reference's 3D is a copy of a loaded one of the same model, as it is at that moment.** A
  shape hidden with `SetAppCulled` in the first instance of a model (loading a save inside The
  Drunken Huntsman: its own two doors) comes hidden in every instance loaded after (every Whiterun
  dragon door of the street attached next: leaves, handles and backing), through
  `NiObject::CreateClone` (vfunc 0x17). A collision layer too: `bhkRigidBody`'s CreateClone (ID
  78068) builds the copy's Havok body from the original's cinfo (Warmaiden's inside door came
  non-collidable, layer 15, while the inn's door was held walkable). The collision object's flags
  too: Warmaiden's inner doors, loaded while the inn's (same model) were stilled for its merge
  (`kActive` and `kSyncOnUpdate` off), came stilled, their bodies left where the inn's doors stand,
  and couldn't be used. A leaf's turn and a shape drawn two-sided would come the same way (not
  seen). What the portals change in a door's 3D goes
  through `Portal::Pristine`, which makes copies as before the change.

## Doors

- **A door's teleport marker isn't always square to the door.** Solitude's gate, city side:
  48° off for one of the two load-door pairs standing there (00101D9D/00101D9E), 1.4° for the
  other (00037F1B/0001C386). Markarth's Smelter Overseer's House, street side: 17°. Whiterun's
  shops: 4-11°. Most doors: under 1°. The doorway mapping takes each door's facing from its panel
  and only the side from the marker (`Doors::Compute`).
- **A load door's object bounds (OBND) are not its panel.** Its mesh also carries a box behind the
  panel that hides the void behind a shut door (`DoorToBlack*` shapes; textured as wood beams in a
  PBR replacer), handles, sometimes a frame or a piece of wall. The Nordic barrows' small load door
  (`NorDoorSmLoad01`, `Object03:3`) has it as an unlit effect-shader box whose walls start 12 units
  in front of the panel and reach 25 behind; the fork masks only Lighting and Utility shapes, so a
  merged room's box is drawn on the street's side of the doorway. Whiterun's `WRShackDoor01` is 51
  units deep in its bounds for an 8 unit panel, Belethor's dragon door 39 for 7. The two doors of
  a pair carry the box on opposite sides, so a mapping centred on the bounds put doorways 20-30
  units off (hand-made "further in" corrections of about -20 were making up for it). The panel is
  measured from the mesh (`Doors::Measure`): the leaves are the targets of the root's
  `NiMultiTargetTransformController`; vertices come from `BSGraphics::TriShape::rawVertexData` /
  `rawIndexData` (kept in memory for these meshes; position first, 4 floats, stride
  `(vertexDesc & 0xF) * 4`); along the thin axis the faces are the outermost 1-unit slices
  holding at least a quarter of the most surface facing that way, so handles hardly count.
- **A door's model isn't always upright.** Castle Dour's doors (`SDoorJail02Load.nif`, 00025199
  and 000223B2) are modelled lying down, y up; their references are turned 90° about x to stand
  them up. The door code works in the model turned so its z is up (`Upright` in `DoorPair.cpp`).
  Bridge `ref_3d` prints each node's local rotation.
- **Doors lying in a floor or ceiling** (trapdoors, hatches, floor grates, Dwemer lift platforms)
  are load doors like any other: the College of Winterhold's yard trapdoor (0002BCE6) into the
  Midden. Their base object's bounds tell them (the extent along the axis the reference's angles
  turn upwards under half the narrower one across; `Doors::LiesFlat`), loaded or not:
  `WinterholdTrapdoor01` 96 x 96 x 33, `ShipTrapdoor01` modelled standing and laid down. The
  ladders below them (`TrapdoorLadder01`, 114 x 118 x 397) look like standing doors.
- **A reference's rotation from its angles** is CommonLib's `NiMatrix3(angles)`
  (`SetEulerAnglesXYZ`, = Rx(-x) Ry(-y) Rz(-z)), checked against the 3D's on Ilinalta's Deep's
  tilted trapdoor (00015E11, -30.7, -66.1, 308.4), which `EulerAnglesToAxesZXY` stood upright.
- **A door's mesh can hold the wall around its panel.** Riften's `RiftenRWDoorLoad01` (base
  0006F267, e.g. Elgrim's Elixirs) carries the stone frame filling the room's arch, wider than the
  panel; the room's own wall has an arch-shaped hole. Hiding a door means hiding its leaves (the
  animated nodes), not its whole 3D: hidden whole, the doorway was a hole into the void.
- **What closes a doorway** (a panel behind the door hiding the void: Belethor's, from a mod; the
  cap inside Solitude's Hall of the Dead's arch, `SMdDEntSol01.nif`) can be one shape with the
  frame and reveals round it, so culling shapes takes the frame too. Nothing culls them: beyond the
  door plane and seen through the doorway, the doorway mask already leaves them out per pixel.
- **The doorway mask's plane** lies `Render::Doorway::kMargin` (5 units) beyond the door's
  middle, so the two spaces' frames don't z-fight. A panel shut on the plane is drawn by
  neither space: the world's shut door was cut away (the sky showed). Shut, the mask is sent from
  behind the panel (`UpdateMerged`); open, the player's door is drawn unmasked.
- **City gates are animated doors.** Their meshes have two leaves turned by a
  `NiMultiTargetTransformController`, like a house door: Whiterun's `WRDoorMainGate01.nif`
  (`FrontGateDoor06`/`08`), Riften's `RTMainGate01.nif` (`DoorL`/`DoorR`), Solitude's
  `SGateDoor.nif` (`SGateDoorLeft`/`Right`).
- **Behind a city gate the player's own worldspace has a stand-in** for the other side, seen
  through the gateway once the gate is gone: Tamriel holds simple copies of Whiterun's and
  Riften's houses behind their gates, and Whiterun's worldspace its land beyond. Solitude's
  gatehouse is walled up behind its gate on both sides (`SMainGate.nif` in Tamriel).
- **A door's swing is its NIF's `Open` and `Close` sequences** (on the 3D root's
  `NiControllerManager`). An interpolator can be sampled at any key time with
  `NiInterpolator::Update1` into an `NiQuatTransform` (translate, quaternion, scale; CommonLib
  only declares it). Whiterun's house doors: 0.6 s each; `Open` stands still for the first
  0.15 s, then eases in and out; `Close` eases in and out. Portal doors replay them
  (`Doors::SwingAmount`), turned by the pair's own angle and towards the side they open into.
- **A door's open and close sounds** are its base form's `TESObjectDOOR::openSound` and
  `closeSound`; `BSAudioManager::GetSoundHandle`, then `SetPosition`/`SetObjectToFollow`, `Play`.
  An NPC using a load door gets its open sound from `TESObjectDOOR::Activate` (ID 17922, vfunc
  0x37, on the AI's thread) at +0x491 (SE 17521 +0x47F), whether the door was reached for or
  walked through: no handle there and `SetPosition`/`Play` do nothing.
- **A door's prompt:** `TESObjectDOOR::GetActivateText` (vfunc 0x4C, ID 17923) gets the door
  reference as its second argument (CommonLib calls it the activator). It writes
  `"<verb>\n<name>"`, with `"\n<lock word><level>"` after it for a locked door; the name is the
  destination's for a load door, the reference's display name for any other. The HUD asks again
  only when the crosshair update (ID 40620) sees the target change and sets
  `playerFlags.shouldUpdateCrosshair`; setting that flag yourself makes it ask the next frame.
- **Locked doors the player passes anyway:** `TESObjectDOOR::Activate` asks ID 17930 (SE 17529;
  door, actor, bool, bool, Activate passes true, true) whether the actor gets through a locked
  door without key or pick; then it takes them through and leaves both doors locked. For the
  player it is true where the door leads outdoors or into a public interior (cell flag 0x20; the
  lock data ID 17208 builds has the destination cell at +0x28): out of a locked house, not in.
  Measured: Smelter Overseer's House, both doors locked, true for 00016F18 inside, false for
  00016E40 outside. The console's `lock` didn't lock a door (`unlock` works).
- **Automatic load doors** (base door flag 2, `AutoLoadDoor01` 00031897: cave mouths, 307 of the
  2052 load doors in Skyrim.esm and the DLCs): nobody uses them. Loading the door's 3D (ID 17934)
  puts a `BSPlayerDistanceCheckController` on it with the callback ID 17933: with the player
  ~350 units from the 3D it opens `Mist Menu` and `Fader Menu`, the fade's callback activates the
  door for the player, and the arrival closes both menus (no loading screen, 0.5 s).
  - With the activation swallowed the Mist menu stays open: the HUD and every other menu are no
    longer drawn (only the cursor), until a game is loaded.
  - The distance is to the 3D where it stands: the door of a space merged behind a doorway fires
    from the player's side of it.
  - Moved into range (`move_to`) the player isn't sent through; walking in from outside is.

## Crossing: the engine's teleport

- **The teleport's cost** (ID 40438, loading screen and waits skipped): 15-40 ms into an interior,
  25-60 ms out to a street seen before, ~57 ms out of Belethor's the first time after a load
  (170 ms before `RemoteCell::Prewarm`).
- **A teleport with its loading screen** (`moveto`, `coc`, fast travel, a door taken the engine's
  way) runs inside ID 40438 on the main thread, which waits there for the task pool; the loading
  screen's frames are presented from another thread meanwhile. A lock held through the teleport
  and taken in `Present` hung the game for good (a `moveto` out of the Frozen Hearth).
- **The change into an exterior** (ID 13317) sets the grid up around the arrival cell
  (13288 -> 13428 -> 13430) and calls ID 13427 for *every* grid cell: `TESWorldSpace::LoadCell`
  (from the plugin files if not in memory), the attach if the cell isn't in the grid yet, then
  `GetLand()` and `LoadVertices(true, true)` on its land, which reads (ID 18748) and builds
  (ID 18750) a land not loaded yet and leaves a built one alone, then the cell's auto water
  (+0x1C0, `BGSAutoWater::GeneratePlaceableWaterForCell`, once per cell: `autoWaterLoaded`), which
  needs the cell's 3D: for a cell whose attach was skipped it crashed (ID 19736 + 0x22D, Winterhold's
  coast). Each frame every cell in the grid, attached or not, gets a job that reads its references
  (ID 15963 -> 18871 -> 18889 + 0x14A, `loadedData`): a grid cell still loading (kDataLoaded, after
  a walk out soon after loading a game with the load waits skipped) and left unattached crashed it.
  A city worldspace's cells take
  their land from the parent's: `cellLand` is null until `GetLand()` makes it (flags 0x400 with
  the record found, 0x40F once loaded). It also demands the world map's clouds (ID 53142 + 0x272,
  `BSModelDB::Demand` into a global emptied indoors; the path from ID 20495, by default
  `Meshes\Sky\SkyrimWorldMapCloudBank.nif`): ~25 ms from disk.
  - Coming from an interior, it re-uses the grid buffered when the player went in
    (`TES::saveGridX/Y`, +0xE0) only if every grid cell is kUnattached (ID 15951, called at
    13317+0xF4); then it attaches the kUnattached ones and leaves attached ones alone. Otherwise it
    sets the worldspace up anew and sleeps until the task pool's loads are done (ID 75708, 50 ms
    at a time). Street cells handed over still attached failed that check and made the walk out
    slower than detaching them (`GridReadyHook` accepts them).
  - With no grid buffered (the first walk out after loading a game indoors: `saveGridX` is
    0x7FFFFFFF) the grid is set up anew, and ID 13427 attaches every cell that isn't kAttached
    *in its grid slot* (ID 15950), whatever the cell's own state: the slots are empty, so a cell
    attached by us was attached a second time (ID 15962 at +0x13A, the attach event sent for each
    reference again). `GridAttachHook` skips that attach.
    - A cell enters the engine's buffer of loaded exterior cells through ID 13434 (TES, cell):
      called for a cell attached in its slot (13427 + 0xCF) and for each cell the grid attached
      (ID 13430 + 0x346, those in state kAttaching). Loading a save unloads the cells in the
      buffer. An attached cell in a grid slot but not in the buffer stayed attached through the
      load and crashed it (ID 19165, an actor's 3D hung into it, the worldspace's room graph gone).
    - `TES::SetWorldSpace` (ID 13315, run when no worldspace is set) attaches the new
      worldspace's sky cell without looking at its state (+0x1C6), and makes the worldspace's
      room graph if it has none (ID 20514). ID 13288 + 0xCCE attaches the sky cell again unless
      it is kAttached.
    - ID 13430 + 0x364 (ID 18234 on `TESWorldSpace` + 0x250) then moves the worldspace's
      persistent actors into their cells (ID 20541 -> 19411).
    - The attach in a slot is ID 15962 (grid, root, x, y), which calls ID 18976 (cell, root); ID
      13430 then finishes each cell left kAttaching (6): ID 19063 (cell, flag at ID 400336 == 0),
      ID 13434, and an update of the cell's 3D (ID 18978) when its word at + 0x124 is 0. Mods'
      attach sinks (DynDOLOD) make it ~1 ms a cell in Whiterun. The first walk out leaves the
      grid's edge to one cell a frame afterwards (`RemoteCell::AttachDeferredGrid`): ~89 -> ~72 ms.
    - What remains of that frame is mostly the player's cell change sent to every mod
      (ID 19411 + 0x257 -> 40466 -> DynDOLOD, ~16 ms for the nine cells handed over) and a wait
      for a job list (ID 13291 + 0x205 on ID 400397, ~8 ms).
  - Coming from an interior it first detaches it (+0x82: ID 19130 (cell, true)), then, the cell
    found in the interior buffer, demotes its actors (ID 19046), or else unloads it (ID 13721).
    With `bPreemptivelyUnloadCells:General` set (off by default) and more than
    `iLargeIntRefCount:General` (1000) references in the interior, it then purges every buffered
    cell and sets the worldspace up anew (+0x392: `PurgeBufferedCells`, `SetWorldSpace`).
- **The change of worldspace** (`TES::SetWorldSpace`, ID 13315; a city gate):
  - + 0x162: ID 18233 on the worldspace left + 0x250 (its persistent references by cell) calls ID
    18237 (that, x, y) for every cell it has (11 by 11 round Whiterun): each persistent reference
    standing there lets go of its 3D (ID 12358 -> `Set3D`) and leaves its cell (ID 19032). The
    city's road (`WRMainRoadPlains`) is one: kept cells without it, the player fell through.
  - + 0x22E: ID 15939 runs ID 15955 for each grid cell: ID 19130 (cell, true), then the grid
    slot cleared. Skipping both for the nine cells round the gate (`GateSideDetachHook`,
    `GateSidePersistentHook`) leaves them whole for the view back; their Havok world active flag
    set again as for the street kept on walking in. The other cells stay in the buffer half apart
    and the engine attaches them again on the trip back.
- **The change into an interior** (`TES::SetCurrentCell`, ID 13316), coming from outdoors:
  - It detaches every attached cell of the grid (+0x50E: ID 19130 (cell, false), uGridsToLoad
    squared) and the worldspace's sky cell (+0x58E, (cell, true)): 18 ms and up to 26 ms walking
    into Belethor's. The cells stay loaded (kUnattached); walking out, ID 13317 attaches them
    again, the sky cell too unless it is attached (+0x480).
  - Then it waits for the task pool (+0x6CB, +0x700: ID 75708). Usually nothing is queued: a
    cell's detach cancels its loads (ID 13059). With the grid kept attached the wait was 66 ms.
  - Can be skipped for a seamless walk in (`RemoteCell::keepGridOnEntry`, `GridDetachHook`): the
    street behind the door takes the cells as they are, and hands them back attached on the way
    out. The change still leaves the worldspace's Havok world inactive (`bhkWorld` + 0xC701 = 0,
    `portal_status` `havok.remoteActive`): stepped, it moves nothing, and the street's people
    stood still, now and then jumping along their paths. Detached and attached again by
    `RemoteCell::AttachOne` it was active (which call sets it isn't looked up); kept, it is set by
    hand as 18976 + 0xCE sets it.
- **Detaching or attaching a cell tells every mod's sink about each reference** (ID 19188 or
  19187 -> ID 19362, the cell attach/detach event). In the test load order DynDOLOD's sink is
  most of a cell's attach: 10 of 14 profile samples under ID 19362 on a first walk out.
- **Walking out with every grid cell already attached, nothing installs the world scene's room
  graph**: ID 13317 + 0x78 takes the interior's out, and the next engine attach of a cell would
  install the worldspace's (ID 20513, `TESWorldSpace` + 0x130; a cell's own if it has one, ID
  18976 + 0xFE). The first frame's actor cull then read a null graph (a crash; see Light scenes).
  `GridReadyHook` installs it, before the cells' lights are queued (+0x590).
- **Where a persistent reference's 3D hangs follows the cells' attach state.** With the street's
  cells detached on going indoors, it ends up in one node of the persistent cell's, off the
  scene. Kept attached, each stays under the cell it hangs in, which isn't always the cell it
  stands in (192 of Whiterun's stood in the nine cells round the Bannered Mare's door and hung
  in cells beyond them).
- **The exterior cell buffer** (`TES::exteriorBuffer`, +0xD0, `uExterior Cell Buffer` slots) lists
  the loaded exterior cells, attached ones first, packed (ID 13368, on a detach, stops at the
  first empty slot). ID 13434 puts a cell at its front and unloads the one pushed off the end.
  ID 13721 doesn't take the cell it unloads out of the buffer; the engine empties the slot
  itself. A cell made at runtime (Markarth's 'Wilderness') is freed by the unload: left in its
  slot, the next load unloaded it again (ID 19130 + 0x891 on freed memory).
- **Two worldspaces can share a sky cell** (Windhelm's and Solitude's). Changing between them,
  `TES::SetWorldSpace` (ID 13315 + 0x1EB) gives it the new worldspace's room graph (ID 19168)
  without looking whether it is loaded: unloaded before, a crash.
- **What the engine's attach of the cell walked into does beyond attaching** (`TES::SetCurrentCell`
  + 0x66B: ID 18976; + 0x6AA: ID 19063), for a cell that is attached already: hangs its 3D under
  `TES::objRoot`; for an interior sets its Havok world's active flag (18976 + 0xCE: `bhkWorld` +
  0xC701 = tcl is off, the byte at ID 400334); installs its room graph in the world scene (+0x140, not for
  a cell with form flag 0x2000). The rest is per reference (ID 19187, 19280: 3D queued, events to
  every mod's sink) and the cell's state. Both calls skipped for a room handed over attached
  (`RoomAttachHook`), the three things done by hand.
- **Walking out, the interior's detach and its actors' demotion are two calls** (ID 13317 + 0x82:
  ID 19130 (cell, true); + 0x1F3: ID 19046 (cell, true, false), when the cell is in the interior
  buffer, which the cell the player is in always is). Both skipped (`InteriorDetachHook`), the cell
  goes on as a cell attached behind a door.
- **A detached interior loses its references' 3D after a while**, its cell node staying (3D=yes):
  Arcadia's Cauldron, let go on walking into Belethor's and attached again 20 s later, took 4.7 s
  to load. Belethor's, detached by the teleport and attached again in the same frame, was whole.
- **Both changes of space end by waiting for the pathing thread** (ID 13317 + 0x781, on SE a jump
  at + 0x5FF; `TES::SetCurrentCell` + 0x7E5: ID 30451 on ID 400442, sleeping until every queued
  request is done, ID 91402). Walking out into Whiterun's market it was nothing or 45-180 ms, four
  trips in eight. Skipped for a seamless trip (`PathingWaitHook`).
- **Every change of the player's space** goes through `TES::SetCurrentCell` (ID 13316) or ID 13317.
  Their callers: the teleport (ID 40744 + 0x14E / + 0x16E, after `TES::SetWorldSpace` at + 0x15F),
  IDs 36641, 36642, 36549 (not on SE) and 35652. The player's cell event (the manager's cell sink,
  which lets go of what is held) came before them on a console `moveto` out of a room, after them
  when sent to jail from the street.
- **Jail:** `Actor::GoToPrison` (player vfunc 0xB9, ID 40655) and `ServePrisonTime` (0xBA, ID 40657).
- **Teleports** onto a point below the land are lifted onto it (ID 37507 + 0xCEA).
- **The door teleport moves the player off the place queued** (ID 40744): +10 units up (+0xD8),
  then up to 100 steps of the character controller (ID 37507 at +0x4F0) until it stops falling,
  skipped only on a flying mount (ID 37901). The steps stop after the first unless the player
  is falling or inside something. Walking out of the Hall of the Elements the player came out on
  the yard door's threshold (10 above the place sent, a ray finds floor there) and ~10 aside, out
  of the far door's collision, which the place overlaps; with collision off (tcl) set down on the
  floor, 30 down, 44 aside. Sent exactly onto a floor it leaves them 10 above it, to drop in the
  next frames. `Travel.cpp` puts the player where they walked to afterwards (`settleMapped`), not
  through a city gate.
- **A character controller with its gravity at 0 still sinks** towards the ground it finds below:
  44 units in two seconds under the Hall of the Elements' yard doorway, slowing as it nears it.
  Zeroing its downward velocity each frame doesn't stop it (`HoldPassageHeight` puts the player
  back up).
- **`PlayerControls::data.moveInputVec`** (x right, y forward, relative to the player's heading)
  holds the movement keys' input and can be written each frame to steer (the bridge's backwards
  walk). Autorun (`autoMove`) is separate from it.
- **ID 400334 is the console's tcl** (1 = collision off; ID 13375 toggles it and sets the current
  Havok world's active byte, +0xC701, to its inverse). It survives loading a save.
- **A mod's hook in a profile isn't necessarily the mod's work.** Walking in or out of Whiterun's
  shops (2026-11-16), ~25 ms of the teleport sat under `po3_LightPlacer` (ID 19411+0x257 ->
  Light Placer -> ID 40466 -> ID 20039): 20039 dispatches the cell change to every mod's sink.
  There, ZeroBountyHostilityFix called `PlayerPayCrimeGold` 78 times per cell change, and
  PlayerPayCrimeGoldTweak re-read its INI and wrote two log lines on each call. Look below 20039
  before blaming Light Placer.
- **DynDOLOD does its work for newly attached cells either in the attach event's sink or in the
  player's cell change** (ID 19411 -> 40466 -> 41034 -> DynDOLOD, ~16 ms for Whiterun's grid):
  cells attached while the player was indoors moved it from the first to the second, the same
  time in all.
- **Reading the back buffer before `Present` waits for the GPU** (`Map` of a staging copy): ~3 ms
  a frame, ~7 ms in a crossing's frame. A flash guard did that for the 10 frames after each
  crossing, holding back a frame drawn almost white on the first walk outdoors of a session. That
  frame no longer came (two fresh launches walking out of Belethor's, brightness logged, 2026-11-30)
  and the guard is gone: 35 ms over the 10 frames after walking in, 18 ms after walking out.
- **The first frame drawn in the new space is lit wrongly**, the next one right: walking out of
  Belethor's the street had no sun shadows and was flat and bright (dark with the upscaler's
  history blended in), walking in the room was darker and stood in the street's haze. Seen on
  screen as well (recorded). In that frame the camera, its projection, the sun and directional
  ambient, the sun shadow light's cascades, the lights and the shapes' doorway tags are the new
  space's. Not the cause: Faster Shadows, the upscaler's history (reset in the fork for a test),
  the lights' spread, the player's 3D and camera update at arrival. The sun shadow light's
  `sunVector` still points the old space's way in it (the engine takes it from its light in its
  next update); set at arrival, nothing changed. `FrameHooks` shows the frame before again in its
  place.
- **Each trip through Riften's south gate leaks about 2.5 GB of GPU textures** in the test load
  order (private bytes 15 GB after loading, 31 GB after ten trips; crashes after many trips came
  with the machine's memory nearly used up). Not SeamlessSkyrim's: the same with the engine's own
  trip and its loading screen, the portal hooks not installed, and with Community Shaders, Faster
  Textures, Engine Fixes' texture patch and 88 of the 91 SKSE plugins removed (left:
  SeamlessSkyrim for the bridge, trainwreck, HDT-SMP; without HDT-SMP this load order crashes on
  faces at load, ID 69192). Bridge `gpu_live` shows textures the engine still holds through
  materials after leaving for an empty cell and `pcb`, and ones whose `NiSourceTexture` and
  renderer texture are freed but whose D3D texture and view stay alive with no outside reference,
  also after `ClearState` and `Flush`. Not tried: the game without SKSE.

## Simulation

- **SMP hair and cloth** (hdtSMP64 / FSMP) keep their last positions after a teleport and are
  drawn stretched from the old place to the new one; SMP resets on the loading menu closing.
  `ResetClothPhysics` sends a loading-menu open and close to SMP's own sinks only (the sink's
  vtable inside `hdtsmp64.dll`): sent to every sink, FasterTextures did its loading-screen work
  on each trip.
- **An actor's 3D is hung back into its cell every frame:** the 3D position update (ID 37995, for
  every actor in high process, on the job threads; +0x279) calls ID 19165 (cell, actor, true, ..),
  which, when the 3D's parent isn't the cell's node for actors (ID 19339), queues the move there
  (ID 19415, a per-thread queue run by ID 19416 → ID 19414 `AttachChild`).
- **Moving a cell's 3D moves the bone bodies of its people, not its fixed bodies.** A node with a
  collision object leaves its world transform to that object (`NiAVObject::UpdateWorldData`, ID
  70539 + 0x8B: the object's vfunc +0x130). A fixed body of a static stays where it is: a street
  merged into a room has its brazier's body at the street's coordinates, its shape at the room's.
  A blend collision object (ID 78910: the bones of people and animals, the weapons they carry,
  ~500 in Whiterun's market) sets its body from the node (ID 78178 -> 78082) and the broadphase
  moves the body across the world (ID 61802 -> 64680): 80% of the update of a moved street, and
  most of moving Riften's street out of the jail on walking out (70-270 ms).
  - Which way a blend object goes is its `heirGain` (+0x28) and a thread-local mode (TLS + 0x9E8):
    gain 1, body from node, unless the mode is 2 (node from body, ID 78177); gain 0 and mode 1,
    nothing. `NiUpdateData::kDisableCollision` changes none of it.
  - Taken off its node for an update, the node works its transform out itself; the body follows at
    the person's own next update (`Portal::UpdateMoved`). That update runs on the job threads of
    the frame after the merge (ID 37371 / 41381 -> 70740 -> 70539 -> 78910): after walking into
    Belethor's the main thread waited ~15 ms for them at the end of that frame (ID 35409). Moved
    by the merge's own update instead (`moveBodies`), the crossing's frame was ~8 ms longer.
- **An update with a loose item's collision active reads its place back from its body** (ID 70539
  → 78177 → 78382 → ID 19826). If the body is outside the item's cell (in an interior, below its
  floor), ID 19826 treats the item as fallen out and moves it to another cell (ID 19799), or
  sets it down on one reference of its cell (ID 19075 → 19076, from the cell's grid corner, or
  the origin indoors): every item it catches lands on that same spot, a pile. Loose items' bodies
  are asleep once loaded (fresh or from the exterior buffer), stay asleep through
  `Update3DPosition(true)`, stepping the street from indoors and the table under them disabled.
  `hkpEntity::Deactivate`
  is ID 60097 / 60850 (island's `activeMark` = awake). A
  created item (FF id) has its form ID cleared there (ID 36459) and isn't saved. Put a moved cell
  back with its loose items stilled, give them their flags back afterwards, and put a body that
  moved meanwhile back at its item (`Unmerge`).
- **Moving a loose thing with its 3D into another attached cell:** `MoveTo` (ID 56626) disables a
  non-actor, which frees its 3D, and enables it again (a reload). ID 19799 (ref, interior, worldspace)
  keeps the 3D but ends with `DetachHavok` (vfunc 0x65), the body in no world; the engine uses it
  for actors and for things crossing exterior cells (one world). `TESObjectCELL::AddReference` (ID
  19411, SE 19000; cell, ref, false) does the whole move: out of the old cell's lists, into the new
  one's, `InitHavok` (the body into the new cell's world unless it is in it) and the 3D under the
  new cell's node (ID 19413). Not for a persistent cell (the reference stays in the old one too).
  `SetPosition` (ID 19790) and `SetAngle` only write the reference.
- **A loose thing's 3D hangs under its cell's `DynamicNode` while its body is awake** (the only
  loose things the engine updates each frame) and under the node for still things while it sleeps;
  the engine moves it at each waking and falling asleep. `AddReference` hung a thing whose
  collision object was stilled (`kActive` off) with the still ones: awake there, its 3D stayed put
  while its body moved on, until it next slept and woke. ID 19414 (SE 19003; cell, ref, node)
  hangs it under a given node. With the collision object's flags on during `AddReference`, the
  thing landed thousands of units off (the body set from a node not yet placed). In a cell merged
  behind a door, a thing under `DynamicNode` wasn't drawn (the user's report; the main view's cull
  leaves that slot out, Culling): there it hangs with the still ones and goes under `DynamicNode`
  when the space is let go (`ItemTravel`).
- **Ownership:** a reference without an owner of its own is its cell's owner's (`GetOwner`), so
  moved into an owned cell it becomes that owner's; `SetOwner` gives it one of its own.
- **Body and node:** `bhkRigidBody::GetTransform` / `SetPositionAndRotation` (vfunc 0x3A / 0x37) speak
  of the node's transform in Havok units, for a `bhkRigidBodyT` too (it applies its own offset:
  body = node x offset). The sync (ID 78378) does nothing with `kSyncOnUpdate` clear; with `kReset`
  it sets the body from the node; with `kActive` the node from the body (ID 78177 -> 78382, which
  writes the local transform against the parent's world with `kSetLocal`, and calls ID 19826 only
  with `kNotify`). ID 19826 changes a thing's cell only while the player is outdoors.
- **The player's hold on a loose thing** (the grab key): `PlayerCharacter::StartGrabObject` (ID
  40552) takes the crosshair's reference and calls ID 40555 (SE 39478; player, ref, type 1, distance,
  false), which makes one `bhkMouseSpringAction` in the world of the *reference's* cell, on the
  crosshair's `targetCollider` if it has one (whoever's body that is), else where a ray from the
  eye lands on the reference, and measures `grabDistance` anew. It changes nothing on the body (no
  layer, no motion type). The update (ID 40556, from `PlayerCharacter::Update` with grab type 1)
  sets the springs' target to eye + direction x `grabDistance`, shortened by a ray in the
  *player's* world, and lets go (`DestroyMouseSprings`, ID 40557) when the handle is gone, the
  player stands on the thing, or the thing is too far from the target. Nothing on the teleport's
  path lets go. After loading a save the engine takes hold again with ID 40555 (ID 40542).
- **High process:** `Actor::MoveToHigh()` on a remote cell's actors is accepted, and they aren't
  demoted while the cell stays attached.
- **An NPC's graph `Speed` is pulled, not set:** each graph update reads it from the actor's
  movement through `BSTAnimationGraphDataChannel<Actor, float, ActorSpeedChannel>` (vtable AE
  207549 / SE 260606, slot 1 `PollChannelUpdateImpl` stores it at +0x18; the actor is at +0x28),
  so `SetGraphVariableFloat("Speed")` is overwritten; an actor moved by `SetPosition` walks in place
  with its legs still. `TurnDelta`'s channel is ActorTurnDeltaChannel (207559). Writes inside
  `Actor::UpdateAnimation` (ID 37361, after its ID 37364) never ran for NPCs.
- **AI after being moved:** an NPC held on a path of our own for a second (`SetPosition` every
  frame) stood 1-2 s at the end before its AI walked on; `EvaluatePackage(true, false)` then gets
  it going within ~0.1 s, except now and then the first one after a load.
- **NPCs through a load door:** one following close behind another is moved through without
  `MovementMessageActivateDoor`'s idle call (the door idle hook doesn't see it), sometimes from
  more than 200 units in front of the door. After the move the AI's path goes on from the door's
  marker.
- **Havok:** the engine steps only the current space's world (`*ID 400440`, in the jobs
  ID 18870 / 18897), with `bhkWorld` vfunc 0x32 (arg 0).
  - Stepping a second world from the main thread, beside that job, corrupted memory: it is
    stepped in the same job, right after the engine's.
  - With Precision loaded, that froze the game; it is stepped at the end of the frame instead.
  - A street's world (seen from indoors) is stepped at the end of the frame in either mode; in
    the job it was never tried.
  - `bhkWorld+0xC701` is the active flag, read only by the step.
  - A worldspace's world (`bhkWorldM`) holds only what lies within its broadphase, ±73728 units
    around a centre (+0xC5B0, Havok units) that the engine moves along with the player for the
    world it steps (ID 19196 → ID 78632, which shifts only past a threshold, through ID 77837).
    Outside it every body overlaps every other (~100 collision entries on one NPC), contacts give
    no support, and NPCs fall through the floor while a ray down still hits it. Seen from indoors
    at the College of Winterhold (x 114000) the street lay outside until re-centred (`Recenter`).
    Re-centred only when first stepped, a street not stepped yet indoors (Winterhold, after loading
    a game inside) still lay outside when walked out to: the engine's first steps broke breakable
    constraints, hanging signs fell and cart wheels came off. Now re-centred from its attach.
- **Collision filter:** `bhkCollisionFilter`'s pair filter is at vtable offset 0x10, its ray
  filter at 0x28. Havok returns `hkBool` through a hidden pointer: a `bool` signature crashed.
  - Two bodies of one non-zero system group (filter info bits 16-31) don't collide, whatever
    their layers: a building put in the player's controller's group lets the player through
    while NPCs still stand on its porch. Layer 15 (non-collidable) lets everyone through: NPCs
    on the porch dropped to the ground below and stood in it waist-deep once it came back.
  - `NiAVObject::SetCollisionLayerAndGroup` (ID 78011) hands the new info to the Havok world
    (ID 77794), writing it unlocked; it changes every collision object below the node too, and a
    0 layer or group leaves that part as it is (it can't put a group back to 0).
- **`bhkWorld::PickObject`** with a char-controller filter still hits bodies on the non-collidable
  layer (15): a door made walkable stops the ray, not the player. A ray started on a surface
  misses it. A house's own collision can close its doorway 2 units behind the door's back face
  (Sadri's Used Wares, Windhelm), a room's wall well in front of the door (Whiterun Stables: 26
  units in front of the door's centre, the player held 53 units out).
- **Third-person camera collision:** `PlayerCamera::CheckCameraCollision` (ID 50832) calls ID 33007
  (its only caller), which places a sphere phantom (layer 39, camera pick) at the head (ID 78771)
  and casts it with `hkpWorld::linearCast` (ID 61402, at +0x1CF; SE +0x1CB) into an
  `hkpAllCdPointCollector`, then walks the hits nearest first, skipping those whose node is
  app-culled (except layer 17). A walkable door (layer 15) doesn't stop it, unlike a ray. Behind a merged room's doorway it met the house around the room (Belethor's: 53
  units in), and from indoors the box behind the interior's door; `CameraLimit` drops those hits
  and runs the same cast again in the merged space's own Havok world (the phantom's transform,
  `hkpCdBody::motion`, moved there for the call), its hits mapped back into the engine's.
- **Line of sight:** ID 37761 (observer, target, mode), called by detection and combat (IDs 39639,
  39640, 41246, among twelve callers). ID 53829 (`HasLineOfSight`) only dispatches to it.
- **Conditions:** `GetInWorldspace` is ID 21475 and compares exactly. Conditions run through the
  script command table (ID 29924 + 0x691 calls the entry), so replacing the entry answers every
  condition.
- **Water:** `TESWaterSystem` (ID 400450) lists water objects (+0x20, each: +0x20 shape, +0x40
  reflection) and reflections (+0x38, each: +0x14 plane, +0x40 the material of the water it was
  made for, a plain pointer set by the constructor, ID 32158, called only from `AddWater` + 0x770).
  A water joining a reflection reads that material (`AddWater`, ID 32179 + 0x685: its +0x38
  texture is copied into the new water's material). The reflection outlives its first water
  whenever others joined: the material is freed and the next join reads freed memory. Seen with
  a street's water joining a room's reflection, and across a loading screen (launch, load in the
  Hall of the Elements, `coc WinterholdExterior05`: the sea's reflection, 93 waters on it, its
  material freed; not tried without the plugin). `WaterReflections` gives each reflection a
  reference on its material. `RemoveWater`
  (ID 32182) does nothing while the system is disabled (+0xB0). Bridge `water` lists both, and
  says `FREED` for such a material.
- **Shader materials:** the manager (ID 403555, lock ID 415284) keeps every shared material in a
  table (+0x14 capacity, +0x30 entries of key, material, next). `BSShaderProperty::SetMaterial`
  (ID 105544) looks the new one up (ID 107719: a slot with the same key is compared through the
  stored material's vtable +0x18) and releases the old (ID 107720: at zero references the entry
  with the material's key, +0x2C, is taken out and the material deleted). A material deleted any
  other way stays in the table, and the next lookup with its key calls into freed memory. A
  reference is added under the lock. Community Shaders' PBR materials have their vtable in its
  DLL. Bridge `materials` lists entries whose material is gone (AE only).

## Rendering a second view

- **Frame:** `Main::RenderPlayerView` (ID 36559) → shadow maps → `RenderDepth` (107139) →
  `RenderShadowmasks` (107140) → `RenderWorld` (107142, executes the accumulated draw lists) →
  `RenderFirstPersonView` (107129) → `RenderWaterEffects` (36560) → post.
- **The sky behind a doorway's picture is the main view's.** The composite writes the picture's
  depth, far where the portal pass drew nothing, and the main view's sky is drawn after it, into
  what is still far. With an interior weather mod (Helios: sky in full mode indoors, its indoor
  copy of the weather with the same clouds) the street seen from inside has the real clouds that
  way. The sky culled into the portal pass as well (moved to the portal camera) changed nothing:
  the main view's sky paints over it, the sky writes no depth.
- **Inside `Main::RenderWorld`:** `Renderer::StartAccumulating` (106437) draws the opaque world
  and the sky (ID 106583; Community Shaders ends its deferred pass after the blended decals at
  + 0x308), then ambient occlusion (107245), then `FinishAccumulatingPostResolveDepth` (106438,
  called at + 0x2DF, SE 100424 + 0x2B4) draws the blended shapes, effects and particles. What is
  put into the main target and depth before that call is covered by mist, glow and rain like a wall.
- **The main view's depth prepass** (`RenderDepth`) draws most statics with the Utility shader's
  shadow map technique (vertex descriptor 0xC000, RenderShadowmap | Clamped), skinned ones with
  RenderDepth (0x2004). The technique doesn't tell a shadow map from the main view; the depth
  target does (`RendererShadowState::depthStencil`, `kSHADOWMAPS` and the like).
- **Sun shadows indoors:** the frame setup (ID 36561, SE 35562) sets a "no sun" flag in the frame's
  render data (+0x51 of what ID 107121 returns) when `TES::interiorCell` is set (jne at +0x37B),
  or when `TES::GetWorldSpace` (ID 13314, SE 13169) has flag 0x40 or ID 20481 says so (calls at
  +0x37D and +0x392). With it clear indoors the engine draws the sun's shadow maps and mask. The
  lighting shader reads the mask only with `kShadowDir` (bit 13) and `kDefShadow` (bit 14) in its
  technique: outdoors every shape has both; indoors shapes have at most `kDefShadow`.
- **The technique being drawn:** `SetupAndDrawPass` (ID 107644) stores the technique it is given
  in ID 415272 (with the shader in ID 415273) before the shader's `SetupGeometry`; a hook that
  changes that argument changes it there, not in the pass's `passEnum`.
- **Matrices for a mask of one's own:** `RendererShadowState::cameraData` (`ViewData`) after a submit
  holds that submit's camera; `viewProjMat` maps camera-relative positions (`posAdjust`) as
  `v * M` (inverted, the same way back from depth). A `BSShadowDirectionalLight` cascade's
  `shadowmapDescriptors[i].lightTransform` maps absolute world positions as `v * M` to the map's uv
  (xy, 0..1) and depth (z); `endSplitDistances` / `startSplitDistances` are view distances along
  the camera's forward. The main view's depth prepass accumulator is ID 415008 (SE 528063).
- **Alpha test in the game's own lighting shader:** only the prepass cuts alpha-tested shapes; the
  lighting pass draws them with depth test EQUAL and a technique without `kDoAlphaTest` (bit 20),
  although `SetupAndDrawPass` gets `alphaTest` true and `RendererShadowState::alphaTestEnabled`
  and `alphaTestRef` are set. A pass without a prepass (the portal pass) draws leaves and grass as
  solid cards unless bit 20 is added to the technique; the game's shader package has those
  variants for the plain technique (1.5.97 checked) but not for parallax (bits 29:24 = 3 after
  `kTechniqueIDBase`; AE 1.6.1170): a parallax shape drawn with bit 20 comes out as nothing, with
  no error (Riverwood's inn's pelts). The variants load as they are first asked for:
  `BSShader::vertexShaders` / `pixelShaders` don't list one before that, so looking it up there
  says "missing" for all. A missing variant shows as `SetupTechnique` (vtable slot 2) returning
  false, after which the pass isn't drawn (`LightingTechniqueHook`). Community Shaders' lighting
  shader tests alpha anyway.
- **Camera data in the frame:** at the start of `RenderPlayerView` the NiCamera has this frame's
  transform but the renderer's camera data (`RendererShadowState::cameraData`) is still the last
  frame's; by `Main::RenderWorld` both are this frame's.
- **The main camera** is the world-root camera (ID 403513, camera at +0x128). `RenderPlayerView`
  pushes it into every light scene's culling process (ID 415016 count, ID 415022 array) and calls
  ID 107132 (camera).
- **Second views in the engine:** the local map (ID 16335 on), menu and inventory 3D (ID 52727),
  the cubemap camera (ID 107564 on), water reflections (the world a second time, with sky and LOD).
- **The menu-3D recipe** (ID 52727), which the portal pass uses:
  1. Culling context {accumulator, camera, scene}, then `BSCullingProcess::Process`.
  2. Set the render and depth targets: IDs 77453 / 77454, with the RenderTargetManager object
     `&ID 411451` as `this`.
  3. `Renderer::SubmitAccumulator(camera, accumulator, flags)`.
  - The accumulator (`BSShaderAccumulator::Create(0x63)`) must have an `activeShadowSceneNode`,
    or the lighting shader's `GetRenderPasses` crashes while culling.
  - It must be emptied after each submit, as `RenderPlayerView` does (ID 106597
    `ClearItemsList`, ID 106600 (acc, 6) and (acc, 5)), or stale passes crash the batch renderer.
  - ID 77386 (false) afterwards marks the engine's state cache dirty.
  - Render flags (`BSShaderAccumulator::RENDER_FLAG`): 0x1 jitters the projection like the main
    view's (`State::SetCameraData`, ID 77503: the cache entry is per camera and jitter); 0x400 calls
    `Renderer::UpdateViewPort(0, 0, true)` (ID 77240), the whole target, without dynamic
    resolution. Binding a target with "update viewport" (ID 77453) applies the render scale
    (`BSGraphics::State` ratios), as for the main view, which is drawn into the target's top-left
    part. The main view submits with 0x41.
- **Scissor:** `RendererShadowState::rasterStateScissorMode` (+0xA4) = 1 with
  `DIRTY_RASTER_CULL_MODE` (0x20) makes the state apply pick rasterizer states with the scissor on;
  the rectangle is whatever `RSSetScissorRects` last set on the immediate context (nothing in
  `SubmitAccumulator` sets one).
- **A node's bound is only what the scene update made it.** `NiNode::UpdateWorldBound` does nothing:
  the update merges children's bounds into a parent as it walks down, so a node made and hung by
  hand (`NiNode::Create`) keeps radius 0 at the origin, and a cull tests that bound first and drops
  all below it. The engine's cell nodes carry `kAlwaysDraw | kFixedBound` (flags 0x2800): a cull
  walks into them without a test. The persistent references the portal scene adopted hung under such
  a bare node: out of the Sleeping Giant's door, Riverwood's road ramp, rocks and the inn's porch were
  never drawn, and the bare land under them showed black. The bridge's `ref_chain` lists the
  nodes above a reference with their flags and bounds.
- **A culling camera narrows what is drawn, not where:** a shape the doorway-narrowed cull keeps is
  shaded across the whole target. At Solitude's gate the portal pass shaded 24 times the doorway's
  pixels (2.4 of its 3.5 ms GPU) until scissored to the doorway.
- **Draw submission costs ~1.4 µs per render pass** on the main thread (engine state, Community
  Shaders' hooks, D3D11), on the one immediate context: it can't move to another thread.
- **The sun's shadow maps** (`ShadowSceneNode::sunShadowDirLight`, a `BSShadowDirectionalLight`;
  every scene made with ID 106320 has one, sharing the scene's sun `NiDirectionalLight`):
  1. `UpdateCamera(camera)` (vtable +0x80, ID 108496) fits the cascades to the camera (ID 107132
     passes the world camera): split between the camera frustum's near and min(shadow distance,
     its far) by the practical split scheme (linear and logarithmic blended), so a near plane
     pushed out moves every split.
  2. `DirShadowLightCulling` (ID 108492, SE 101498; Community Shaders detours it for Interior Sun)
     culls job arrays (one `BSTArray` of top nodes per culling job, one job per entry of
     `fullFrustumCullingProcessArray`; the world's come from ID 106323) into the cascades'
     accumulators, then a last node list.
  3. `Accumulate(count, 0, nullptr)` (vtable +0x48; ID 107137).
  4. `Render(index)` (vtable +0x50; ID 107133) draws each cascade (ID 107604: binds the depth target
     slice, submits the cascade's accumulator with its own camera) into
     `kVOLUMETRIC_LIGHTING_SHADOWMAPS_ESRAM` when ID 391108 is 2 (it is in this game), then into
     `kSHADOWMAPS_ESRAM`, and writes the cascades' `lightTransform`s.
  Community Shaders builds its soft copy (Volumetric Shadows' VSM) from the shadow map bound at
  PS t4 when the main view's shadow mask is drawn, and reads `lightTransform` for t98.
  - So each cascade is drawn twice: 2 cascades at 2048 were ~27M pixels shaded, 0.8-0.9 ms GPU, for
    the portal pass. Its maps drawn at half size came out wrong (the ground beyond Solitude's gate
    all in shadow): the cascades are drawn for the engine's resolution. Fitted to the doorway's
    narrowed camera instead of the portal camera, the shadows cost 0.3 ms less main thread but
    0.25 ms more GPU (more pixels per caster).
- **Point and spot shadow lights (AE 1.6.1170 IDs):** the shadow map step (ID 107132) takes each
  of a scene's `activeShadowLights`:
  1. `UpdateCamera(camera)` (vtable +0x80) aims the light's own cameras; false when it can't reach
     the view.
  2. ID 106365 (scene, light, first slot, count) gives it slots in the scene's table of shadow maps
     (scene + 0x230, count + 0x240); ID 106367 empties the table and sets each light's `maskIndex`
     (+0x520) to 0xFF.
  3. `Accumulate(&slot, channel, scene)` (vtable +0x48) culls the casters and advances the slot.
  4. `Render(&index)` (vtable +0x50; ID 107604) takes slices of `kSHADOWMAPS` from a pool
     (ID 391715) when a descriptor's target is -1.
  - A spot light's Accumulate (ID 107602 + 0x156) ignores the scene it is given. It culls
    `shadowSceneNode[sceneGraphIndex]` (light + 0x554). A room's lights moved into our scene keep
    the world's index 0, and so culled the street into an empty map. A point light's (parabolic)
    culls the scene given. It walks only that scene's child 3 (+0x168: `children[3]`; the world
    scene's holds the cells), read whether or not the array is that long: a scene of ours with
    fewer children crashed in the spot light's cull on walking out of the Sleeping Giant.
  - The mask step (ID 107140 → 107141) walks the scene at ID 415033. It draws each light's channel
    (colour write mask by `maskIndex`) into `kSHADOW_MASK`, within the light's
    `projectedBoundingBox` (+0x544: left, right, top, bottom; the whole screen is (0, width,
    height, 0) from IDs 411459 / 411460). It reads depth from `depthStencils[ID 77457()]` (a
    different site from the one ID 77456's callers use) and gives the lights' slices back
    (vtable +0x60). It leaves the mask bound as the colour target with no depth target. SE IDs of
    107141 and 415033 are not known.
- **The lighting shader's shadow mask:** `SetupTechnique` (ID 107297 + 0x9C0) binds PS t14 from
  `renderTargets[kSHADOW_MASK].SRV` (ID 411404). It does so only with `kDefShadow` and either a
  shadow-light count (raw bits 8:6) or `kShadowDir`. The shader applies the mask only to the first
  `numShadowLights` point lights, each through channel `maskIndex` (ID 107313 sets
  `ShadowLightMaskSelect`).
  - The technique ID the batch renderer hands `SetupTechnique` is the raw technique plus
    0x4800002D (ID 107297 + 0xC). The low bits carry, so test the light counts after subtracting
    it.
- **Vanilla specular has no N·L:** `pow(N·H, shininess)` times the light, so a surface lit at a
  grazing angle (a low sun on tree needles) glints at full strength. In the world the shadow maps
  hide most of it; drawn without them, it shows.
- **Rain and snow** are one particle shape per weather (`Sky::precip->currentPrecip` /
  `lastPrecip`, under the world scene's "Weather" node), a cube that follows the camera.
  - The precipitation update (ID 26179, SE 25638; from `Sky::Update` and ID 26222) gives the
    emitter (`BSParticleShaderCubeEmitter`, the shader property's `particleEmitter`) density 0 and
    culls the shape unless `Sky::mode` is full: indoors nothing falls, shown or not.
  - Wind: `Sky::windSpeed` (the weathers' `windSpeed`/255, blended) and `windAngle` (radians,
    rolled from the weather's direction and range when the weather changes) are set by a step
    inlined in `Sky::Update` and standing alone as ID 26234 (SE 25687, `void(Sky*)`, no callers),
    both only in full mode. It sets `Flags::kUpdateWind` when the speed changes; only then does
    the precipitation update hand the emitter the wind (ID 26213 -> 18501:
    `windVelocity` = speed x (cos, sin) of the angle, in world coordinates; skipped when speed or
    angle is exactly 0). `Sky::Update` clears the flag at its end. After a load indoors both are 0.
  - The shape's bound doesn't say where it falls: the shader puts the cube round the camera, and
    the bound stands some 1600 units off it (+940 on each axis). Culled on it in a view of our
    own, the rain was drawn only when the view faced that corner; cull it with `kAllPass`.
  - A mod's interior weather (Helios) replaces the sky's weather indoors through
    `Sky::overrideWeather` with a copy of the outdoor one: the same cloud textures and colours,
    the room's light, no precipitation. `Sky::currentWeather` then is the copy, not the outdoors.
    Not always the copy of that weather: SkyrimStormRain forced indoors became Helios's
    SkyrimFog copy. The weather it replaced stays in `Sky::lastWeather`. The weathers the world
    picks outdoors are those in a climate's (`TESClimate::weatherList`) or a region's weather list
    (`TESRegionDataWeather::weatherTypes`): 215 with Azurite III and Helios.
  - The update makes the shapes only on a weather change: `Sky::flags & 3` or a global bit (ID
    403330 + 0x340, bit 1), at ID 26179 + 0x274. Then the current shape becomes the last, and ID
    18500 makes one from the current weather's precipitation (`TESWeather` + 0x8C8; none: the
    shape is let go). Walking in under Helios is such a change to a weather with none: the shapes
    are gone until the next change. Swapping the weathers in for an update doesn't make them.
  - The occlusion map (ID 26175, from `RenderPlayerView` after the shadow masks) is drawn every
    frame indoors too, from the main view's cull roots, as long as the weather has rain or snow.
    ID 26176 switches it (and clears it once).
  - Rain writes no depth: a picture put over the main view later covers the rain in front of it.
  - The shape's world bound is a point at the camera: the vertex shader spreads the drops over the
    cube. Drawn by `BSParticleShader` (vtable SE 305811 / AE 255421; `SetupGeometry`, slot 6, only
    sets constants: the draw comes after it, as for the other shaders).
- **Snow is lit again after the world draw:** `BSImagespaceShader::RenderSnowSSS` (ID 107267, SE
  100537; from `Main::RenderWorld` + 0x21D, SE 100424 + 0x1F0) relights the picture's snow pixels
  with a colour picked by the global at ID 391589 (`iSnowSSSColorMode`, 2 by default: the world
  scene's sun light diffuse, `ShadowSceneNode::sunLight`); the SSAO composite (ID 107245) does the
  same with its own mode (ID 391515). Gated by the byte at ID 391105.
- **`BSLightingShader::SetupTechnique` binds default textures** (a 16x16 placeholder) in the
  slots its technique uses. `SetupAndDrawPass` calls it before `SetupMaterial` (ID 107298, vfunc 4),
  which binds the material's; a technique set up again after that (for another fog) leaves the
  placeholder unless the material is set up again too. Land shows it most: all its textures are
  the material's, so it came out black.
- **Two-sided at runtime:** setting `kTwoSided` on a shape's `BSShaderProperty` takes effect at its
  next draw. Community Shaders' lighting shader turns the normals of faces seen from behind (fading
  out past ~10000 units), so they are lit as their own side. Load doors' leaves are often modelled
  from the front only (Markarth's Dwemer doors), since their back faced the other cell.

## Light scenes

- **Our own light scene:** a `ShadowSceneNode` built like the engine's (constructor ID 106320, on
  the engine heap) and registered in `BSShaderManager::State` slot 3 with ID 105635. Slot 0 is
  the world, 1 menu 3D, 2 and 3 are free. It must be registered: shaders look scenes up by
  index (ID 105637, slot → fog property), and an unregistered one crashed the first frame.
- **A cell's lights:** the attach puts them into the world light scene. They are moved into ours
  (`LightScene::Adopt`). On release, call `RemoveAllLights()` on ours, or walking into the cell
  registers every light twice.
- **Lights are culled and faded against the main camera only.** For another view set
  `BSLight::frustrumCull = 0` and `lodDimmer = 1` on each light before the cull.
- **Directional ambient** is one global, set per frame by `Sky::SetDirectionalAmbientColors`
  (ID 105643). Its raw inputs are at ID 414646 (0x48 bytes), the tint at IDs 390997-390999, the
  fresnel at ID 391000.
- **Sun light and fog:** every `ShadowSceneNode` has its own sun light and fog property. The lighting
  shader's technique setup (ID 107320) uploads the active scene's fog (ID 105637 by scene index:
  near colour +0x38, far colour +0x44, near +0x50, far +0x54, power +0x84, most +0x88). A scene of
  our own has none until it is written there.
- **The lighting shader's sun colour** is the light's diffuse x its fade x the current image space's
  HDR sunlight scale (`BSLightingShader::SetupGeometry`, ID 107300 + 0x595: `ImageSpaceManager`
  + 0xE0, `data.baseData.hdr.sunlightScale`). Indoors that is the room's image space, near 0 under
  Helios: another space's sun drawn from indoors needs the outdoors' scale put there for its draw.
- **No lasting eye adaptation.** The tone map multiplies by `avg.y / avg.x` (ISHDR blend), two
  copies of the frame's average luminance adapted at different speeds: once settled the exposure
  is 1. Interiors and the street are each authored to look right as drawn, so a room seen from a
  sunlit street is as bright as from inside it unless something dims it (`RoomLightScale`).
- **The image space:** `ImageSpaceManager` (ID 414660) + 0xA8 the current base data (a static of
  the exe), + 0xB0 an override (null unless set), + 0xC8 `data.baseData`, the frame's values: hdr
  (eye adapt speed, bloom blur radius, bloom threshold, bloom scale, receive bloom threshold,
  white, sunlight scale, sky scale, eye adapt strength), cinematic (saturation, brightness,
  contrast), tint (amount, r, g, b), depth of field. A weather's record values are not what runs:
  the storm's record said brightness 1.4, saturation 0.79; in game the outdoor cinematic was
  1, 1, 1, as the Sleeping Giant's.
- **The tone map** is ID 105674 + 0x178 (AE) calling ID 105676 `(ImageSpaceManager*, effect
  0x1E or 0x22, input target, output target, param)`, which binds the targets and runs the
  effect's Render with `data.baseData`. Community Shaders hooks the same call. The bloom passes
  run before it with the frame's bloom settings, so a second tone map can't add another space's
  bloom: in a storm outdoors (radius 5, threshold 0.1, scale 0.5) the haze it lays over the
  street is missing from the doorway (radius ~2, threshold ~0.18 near the door).
- **A street in the world scene** while the player is indoors registers one of its lights anew
  every frame. Adopting each into our scene crashed in the world scene's queued removal
  (ID 106335 → 106342).
- **A light's pairs with the shapes it lights belong to the light and the shapes, not the scene**
  (`BSLight::geomList` and each shape's shader property, ID 108283), and so does its culling
  process (`BSLight` + 0x128, 0x30230 bytes; ID 106401 makes one only for a light without, and
  its constructor, ID 76551, builds a 4096-entry free list with an interlocked exchange per entry:
  about half of taking a light in). A `BSLight` moved from one scene's `activeLights` into
  another's goes on as it is, with no update of either scene (`LightScene::Take`, `Give`).
  - Reparenting a shape's cell out of a scene and into another undoes its pairs; hung into a
    scene again, the scene's update pairs the new geometry with its active lights (ID 106350-
    106352). So a light must be in the active list before that update to cost nothing.
  - A reference that has its light already gets no new one on its cell's attach (ID 19678 looks at
    its `ExtraLight`); a cell's detach with the unload flag takes the lights away. The world scene
    gets a `BSLight` for a reference's `NiLight` when it has none, within the teleport out.
  - `RemoveLight` (ID 106332) only queues, and does nothing while the scene's byte at +0x300 is 0.
    The update's removal goes by the `NiLight`: a second `BSLight` for the same one, removed from
    the world scene, took the scene's own with it (18 of Whiterun's 53 street lights gone).
  - A shadow-casting light taken in builds culling processes for its shadow maps as well (ID 76551
    again): Belethor's four were ~4 ms in one frame.
  - The engine queues a second `BSLight` for each light of a space within a crossing; when the first
    is active already (moved in as it was), the update only walks the scene again for it. Dropped
    from the queue during the frames after a crossing (`UpdateLightsSpread`).
  - The update (ID 106335): the add queue (+0x160; a queued light whose `NiLight` is active already
    only walks again), a queue of lights to walk again (+0x190), the remove queue (+0x178), then
    the new geometry.
- **Taking in a light costs ~0.15-0.3 ms.** `AddLight` (ID 106327) only queues it; the scene's
  light update (ID 106335, per queued light ID 106342 → 106401, shadow lights 106400) builds a
  ~200 KB `BSParabolicCullingProcess` for it and walks the scene for the shapes it lights
  (ID 108282, pruned by `worldBound`). It dedupes by `BSLight::light` (the NiLight), not by
  BSLight. The patched Community Shaders still uses the world scene's per-shape lists (without
  them a room came out ~4% darker); our scenes don't need them.
- **Arriving in a cell queues each of its lights twice** in the world scene (Understone Keep: 306
  for 153). The update takes in the first and, finding the second's NiLight active, walks the
  scene for it again. The teleport (ID 40744 + 0x3D2) and every frame (ID 106337 + 0x2B) call the
  update; after a seamless trip `Travel.cpp` lets it take 32 lights at a time, nearest first, in
  the world scene and in ours (the space walked out of, attached again with its ~150 lights).
- **`ShadowSceneNode::SetPortalGraph` (ID 106385) with a different graph drops every light**
  (`RemoveAllLights`) and both queues. The engine's cell attach (ID 18976 + 0x140) calls it on
  the world scene with the attached cell's graph (`AttachGraphHook` skips it for our attaches).
  It also frees the old graph's list of occlusion shapes (`BSPortalGraph` + 0x10): before the
  skip, every remote attach left the street without its occlusion planes.
- **The world scene's graph must never be null in a frame:** the per-actor cull (ID 40335 ->
  ID 106433 + 0x28) reads it unchecked for every actor in the view frustum. It is set to null by
  `SetCurrentCell` + 0x37C (until the attach installs the new cell's), ID 13317 + 0x78 (walking
  out, the interior's), ID 19170 (an interior's loaded data freed while its graph is installed)
  and ID 20515 (the worldspace's graph released while installed). The attach installs null for a
  cell with no graph, but every interior has one, even with no rooms.

## Culling

- **What straddles an interior's portals hangs in a node of its own** (the parent of each
  portal's `BSPortalSharedNode`, under the cell's sixth child). The main view leaves that node
  out of a cell it culls; the rooms cull it through their portals. A merged interior hung in
  another interior's room is culled as a plain subtree, which walks into that node, and its merged
  rooms cull the shared nodes too (`RoomCullHook`): the shapes went into the main view's batches
  twice, a batch's pass list ran in a circle and the game hung in `BSBatchRenderer::RenderBatches`
  (ID 107642). While hung there the node is app-culled (`RemoteCell::Merge`).
- **The main view's cull** (ID 36643) doesn't walk the scene. It hands each loaded cell's 3D to
  jobs slot by slot, leaving out:
  - slots 0, 1 and 4;
  - the first child of slot 6, an interior's "Shared Portal Geometry", culled through the portal
    graph only.

  `NiNode` and `BSMultiBoundNode` OnVisible aren't called for those nodes. `BSMultiBoundRoom`'s
  (ID 75886) is.
- **Rooms and shared nodes:** a `BSMultiBoundRoom` (ID 75886) or `BSPortalSharedNode` (ID 76448)
  culls its children only when the process's portal graph lists it or the cull mode is kAllPass /
  kIgnoreMultiBounds.
- **A portal's shared geometry:** `BSPortal::portalSharedNode`; the portals are in
  `BSMultiBoundRoom::portalList`, the rooms in the cell's `loadedData->portalGraph->rooms`.
- **A portal's rectangle:** `BSOcclusionPlane::corners` is all zeros in a loaded cell. The
  rectangle is `translation + rotation * (±size.x, 0, ±size.y)`, in the cell's own coordinates
  (Understone Keep's and Mistveil Keep's portals; size taken as half extents, which is at worst
  too big). `entranceRoom` / `exitRoom` are the rooms on either side; rooms have no names.
- **A room's `worldBound`** can be huge (Understone Keep: radius ~93000, centred half way to the
  origin); its multibound (`QPointWithin`) is the one to test points with.
- **A cell's 3D root is a `BSMultiBoundNode`** whose `worldBound` the engine's update sets from
  its box, not from its children. An interior's box is a flat placeholder at the cell's corner
  (the Warrens: centre (2048, 2048, 0), half size 3072, no height), nowhere near its rooms.
- **Objects outside the rooms** (`BSPortalGraph::alwaysRenderChildren`) hang nowhere in the scene.
  The scene's cull with the graph (ID 106322) culls them one by one.
  - 3D finished after the cell's attach waits in `pendingAlwaysRenderAdds`. It is taken in only
    while the graph is the scene's, so in a cell attached behind a door it never is: most of
    Riften's jail, Mistveil Keep's dais steps.
- **In an interior with a portal graph,** the main view tests what lies outside the rooms against
  the view through the rooms' portals (the process's compound frustum; kIgnoreMultiBounds skips
  that test). A street hung outside the rooms isn't drawn.
  - Listed as always-render with the graph, it is drawn, but then it is also in the sun's shadow
    map, which crashed (EngineFixes' alpha test fix, a pass without a shader).
  - Hung under a room, it is culled with that room's view.
- **Dead ends found while looking for the interior's cull:**
  - The ID 415022 loop isn't a cull: ID 76557 only clears each process's collected geometry.
  - The cull in `RenderDepth` (ID 107139 + 0x710) is the player's skeleton.
  - `ShadowSceneNode` vfunc 0x34 (OnVisible) is never called for the world scene indoors.
- **Occlusion:** the per-object cull (ID 76553, a culling process's vtable slot 0x16) tests an
  object against the process's compound frustum (ID 76821), which holds the occlusion planes and
  boxes of the world scene's graph, unless the cull mode is kAllPass or kIgnoreMultiBounds; then
  only against the view (ID 76564). A room merged behind a street's cliff was hidden by them
  through its doorway (`MergedCull` culls merged cells ignoring multibounds).
- **Faster Objects' Hi-Z** (`SkyrimPrecombines.dll`, `[Occlusion] bHiZ`) culls fade nodes and
  shapes against the post-prepass depth of an earlier frame (3 readback slots), whatever the cull
  mode. A room merged into a doorway whose depth still held the unmasked street behind it lost its
  far walls for 1-2 frames (`kRevealFrames`). The fade-node and bound state is not the cause: all
  fine in those frames.
- **Tree LOD in an interior's room:** the street's distant tree LOD (`BSMultiStreamInstanceTriShape`,
  shader type 9) hung in a room of the interior came into the sun's shadow map (Interior Sun)
  twice now and then: that batch's pass list then led from its last pass back to its first, and
  `BSBatchRenderer::RenderBatches` (ID 107642, from ID 107133) drew it forever. Its shapes never
  pass through a process's AppendVirtual; keeping the LOD out of the shadow maps' culls, or
  `kCastShadows` off on their shader properties, didn't stop it.
- **The main view's culling process** is a `BSGeometryListCullingProcess` (vtable ID 196460, the
  process in ID 415022), not a `BSCullingProcess` (vtable ID 238422): a hook on one vtable misses
  the other.
- **`BSCullingProcess::AppendVirtual`** (vtable slot 0x18) is hooked by SkyrimPrecombines (Faster
  Objects); the original is ID 76556.
- **A switch node's hidden child** (`NiSwitchNode`, a coin bag or mushroom picked or not) is never
  updated: its world transform stays at the origin, and the switch node's bound takes it in.
- **A skinned shape's model bound is empty** (radius 0): its world bound is the union of each
  bone's bound (`NiSkinData` bone data, in bone space) placed by the bone, made anew by the
  animation update. Worked out from the shape's own node after a move, a person's body and clothes
  were culled for one frame, their head (`BSFaceGenNiNodeSkinned`) still drawn. A shape's bones can
  still be null while the person loads.
- **`BSCullingProcess`'s constructor** (AE ID 76551; SE ID 74802, its list in ID 74824) builds a
  free list of 4096 entries in the new object, each pushed onto a lock-free ring of 8192 slots
  (ring at +0x140 + 0x20010, indices from there +0x10004 tail, +0x10008 commit, +0x1000C reserve)
  with two locked compare-exchanges: ~8 ms of the frame walking out of Belethor's, ~2.7 ms walking
  in, for the land's water (ID 32179 + 0xEEF, from `BGSTerrainChunk::AttachWater`), the lights
  taken in (ID 106401) and each new `ShadowSceneNode`. Written directly (`CullingProcess.cpp`):
  0.1 ms.

## The outdoors seen from indoors

- **Distant LOD survives indoors:** Tamriel's terrain manager stays active with its LOD loaded.
  Its land, object and tree nodes are only culled (`SetAppCulled`). A second view culls them with those flags
  cleared for its cull (`GetLODLandRoot`, `GetLODObjectRoot`, `GetTreeNode`): the shapes are drawn
  at the submit, the flag only matters to the cull.
- **The sky stays in the world scene**, but drawn only in an interior that shows the sky: there
  `Sky::mode` is 2 (dome only; the Bannered Mare), elsewhere 1 (interior, the sky's nodes culled;
  Understone Keep in the base game). `Sky::SetMode` (ID 26222, SE 25679; `(Sky*, mode)`) sets the
  mode and culls or shows the nodes for it; the engine calls it on entering a cell. A mod can give
  an interior the sky (Understone Keep had it in the AE test load order; Honningbrew Meadery and
  Elgrim's Elixirs are in dome-only mode there too, portals off).
- **Weather sounds** play in full and dome-only mode only, through the whole space.
  `Sky::SetMode` drops the sky's sounds (ID 26290, a hard stop) and builds the current and last
  weather's again (ID 26264, flags 0x80A, 0xA for thunder; `Sky::skySoundList`, entries of 0x28:
  handle, weather +0x10, type +0x18, sound form +0x1C). The sky's sound update (ID 26235, SE 25688)
  stops them in interior mode, else sets each one's volume through ID 26217 (SE 25674,
  called only from there, at +0x406 and +0x53E in every AE build, SE +0x415 and +0x557;
  `(SkySound*, float)`: builds the handle if invalid, fade-in play over 1 s, `SetVolume` on a
  change). Rain's volume: the current weather's `(pct - begin) / (1 - begin)` past its
  precipitation begin, the last weather's `1 - pct / end` (begin, end = byte x 0.0039176475, end
  + 0.001). So walking out, the outdoors' sounds restart from silence over a second.
- **A sound's conditions** are judged on the player when the sound is built
  (`BGSStandardSoundDef::DoResolve`, ID 21324, from `GetSoundHandle`), not while it plays. Audio
  Overhaul for Skyrim keeps outdoor rain and wind to `IsInInterior == 0` (function 300), Reverb
  Interior Sounds Expansion adds muffled rain with `IsInInterior == 1`: indoors the sky's outdoor
  rain doesn't play, whatever its mode.
- **The street can stay attached** when the player goes in (the grid's nine cells).
- **Animated references are run only in the player's cells.** TES (ID 13325) does it each frame
  for the interior the player is in, or else for the grid's cells. A cell's animated references
  are `LOADED_CELL_DATA` +0x40 (added on 3D load by ID 19419 for references whose 3D has the BSX
  "animated" bit, removed by ID 19420), filled in any attached cell. Per frame the engine runs
  their animation graphs (ID 18900, `UpdateAnimation`) and, through ID 18891 / 18875, ID 18894:
  the fade check, a visible-room check, then `UpdateSelectedDownwardPass` of the 3D with the
  frame's time (ID 400333) and flags 2, which runs the controllers. The particle systems are not
  simulated there: the update returns flag 0x100 for a 3D with some, and ID 18894 then queues it
  (ID 19366, SE 18952; at most 200 a frame) for jobs that simulate them (ID 19387 per object).
  ID 18894 skips the references of a room merged into the street; the selective update plus that
  queue run them (`RemoteCell.cpp`, `AnimateReferences`). Without the queue a merged room's fire
  had no flames: the particles stayed where they were at the merge, and their bounds there (in the
  interior's coordinates) left them out of the native backend's doorway cut.
- **Grass is switched off indoors.** In an interior `BGSGrassManager` (ID 400452) has `enableGrass` (+0x88) false and no grass under its node (+0x68, in the world's `shadow scene node`). `AddCellGrass` (ID 15372) does nothing with grass off; with it on it loads a cell's grass from the buffer (ID 15373) or file (ID 15374) when one global byte is set, else generates it when another is (likely the grass ini switches; image + 0x1FD64C0 and + 0x1FD64A8 on AE 1.6.1170). No distance check against the player at its start.
- **Waterfalls** (`FXWaterfall*`) are `BSEffectShaderProperty` meshes scrolled by `BSEffectShaderPropertyFloatController`s, with particle systems for their mist; Riverwood's are persistent references, so their animated list is the world's persistent cell's.
- **Candle flames** are not shapes of their cell: every candle loaded feeds one particle system
  of the game's (`BSMasterParticleSystem`, `mpscandleflame01.nif`, no parent, at the origin), its
  add-on node (`BSValueNode`, `associatedObject`) listed in the system's `emitterObjs`. Each update
  the system drops the emitters only it still holds or that are hidden themselves (ID 76896; a
  hidden ancestor doesn't count) and emits from the nearest ones (ID 76893). Hiding a cell or
  masking its shapes leaves its flames burning; `MergedCull` takes the unseen candles of a merged
  room off the list and puts them back.
- **Street mist, chimney smoke, torch embers and forest motes** are shared particle systems too
  (`MPSMistStreet01.nif`, `MPSSmokeChimney01/02.nif`, `MPSTorchEmbers01.nif`, `mpsmotesforest01.nif`),
  fed by add-on nodes in the street's references (`FXMistStreet01`). They hang in the world scene
  at the origin and emit at the add-ons' coordinates, but only the player's view draws them: from
  inside, the street's were made and moved and never in the doorway (bridge `master_particles`).
- **Soft particles** read the depth from one of the world's depth copies (the `kPOST_ZPREPASS_COPY`
  or `kPOST_WATER_COPY` entry's `depthSRV`; which one wasn't told apart) while the depth target
  stays bound read-only. A second view's effects read the main view's depth unless those
  entries point at its own.
- **`ShadowSceneNode::particleNodes`** (+0x1C8) is only a queue: the light update (ID 106335)
  pairs each new particle node with lights and empties it every frame. It doesn't animate.
- **`BGSTerrainManager` layout:**
  - `updateNodes` are the level-32 nodes.
  - A node's `children` (+0x30) points to its 4 children inline, 0x50 apart, not to pointers.
  - The low 12 bits of `nodeState` hold one nibble per layer: terrain 0x00F, objects 0x0F0,
    trees 0xF00. The values are 2 none, 4 shown, 8 split into the children.
  - Object layers live on the level 16, 8 and 4 nodes, so a level-32 node without one is normal.

## SE 1.5.97 against AE 1.7.104

Found porting the plugin; each was checked in the code of both.

- Mostly the same code at different offsets. Where the compiler inlined differently:
  `BGSTerrainManager::Update` (SE 31017 / AE 31802) calls the node placement (31041 / 31828) once,
  where AE calls it three times; SE has the placement's body (a call to 31048 / 31835 with flags
  7 or 0x27, then three vcalls) inlined at the other two places.
- `Renderer::SetRenderTarget` AE 77453 is SE 75646, a wrapper that passes the Renderer object
  (ID 524907, AE 411393) and jumps to 75654. CommonLib pairs 77453 with 75654, which takes `this`
  in rcx; AE's 77453 ignores rcx and loads 411393 itself. Either way the object a caller passes is
  unused.
- Player layout: the actor cull's drawn bits at +0x274 (AE +0x27C); the teleport's queue at
  +0x640 and its valid flag at +0x682 (AE +0x650, +0x692). TES's worldspace at +0x140 (AE +0x148).
- Same in both: fog property fields (+0x38..+0x88), task pool (vfunc 0x80, +0xE0, +0xF0), the
  grid array (+0x10 size, +0x18 cells), ShadowSceneNode allocation 0x308, the Havok step call
  (`call [rax+0x190]` at +0x18 of SE 18440 / 18466), the actor cull's first 19 bytes, culling
  process vtable slots.
- ID 19384 (SE 18972), the reference fade update, takes the reference's 3D
  (`TESObjectREFR::Get3D2`, vfunc 0x70, at every call site), not the reference.

## AE 1.6.1170 against AE 1.7.104

- Same IDs (all of the plugin's exist in 1.6.1170's table); 5 of 33 hook sites at other offsets
  (`Hooks::Offset`), the rest identical, and so are the byte patterns the plugin checks.
- From 1.7.99 the player's runtime data sits 8 bytes later (CommonLib's
  `RUNTIME_SSE_1_7_99`): the teleport's queue at +0x648 and valid flag at +0x68A on 1.6.1170.

## AE 1.6.353 against AE 1.6.1170

- Same IDs; 5 of 36 hook sites at other offsets (the terrain update's placement calls, Main::Update's
  end-of-frame call), the rest and the byte patterns the plugin checks identical.
- Before 1.6.629 references are 8 bytes shorter, so the player's offsets are SE's: drawn bits at
  +0x274, teleport queue +0x640, valid flag +0x682.
- TES's worldspace is at +0x140 before 1.6.1130 (CommonLib's TES split), +0x148 after.
- PlayerCharacter's `BSTEventSource<BGSActorCellEvent>` is at +0x2D0 as on SE (0x58 each, then
  death +0x328, position +0x380); CommonLib's `AsBGSActorCellEventSource` says +0x2D8 for every AE
  before 1.7.99. Through it, `AddEventSink` spun forever on a lock word that wasn't one: the game
  hung before the main menu.
- `BSGraphics::State`'s runtime data starts at +0x60 as on 1.6.1170 (Halton points at +0xC4,
  dynamic resolution ratios at +0x104); CommonLib's `GetRuntimeData` takes SE's +0x58 before
  1.6.629 and reads a Halton point (5/9) as the width ratio.
- SKSE 2.1.5 refuses a declaration with `kVersionIndependent_StructsPost629`; SKSE 2.2 refuses one
  without it on 1.6.629+ unless it says no struct use (`kVersionIndependentEx_NoStructUse`). One DLL
  for both declares no struct use, as Community Shaders does.
