# Changelog

## Latest

- Higher frame rate indoors looking out through a doorway, which no longer drops the longer you
  play.
- The street seen from inside reaches as far round as outside (your `uGridsToLoad`), without a ring
  of gaps round it.
- The street seen from inside has its distant mountains and land behind it.
- The street seen from inside has its drifting mist, motes and chimney smoke (still fainter than
  outside).
- The street seen from inside has the outdoors' colour and brightness grading instead of the
  room's (not with Community Shaders, AE only).
- The street seen from inside has the outdoor weather's fog, instead of standing out crisp and
  dark in a storm.
- Rain and snow fall in the street seen through a doorway from inside, and not in the room, also
  with an interior weather mod such as Helios.
- The street seen from inside is sunlit as it is outside, instead of grey in the shade (with an
  interior lighting mod such as Helios).
- With an interior weather mod (Helios), the street seen from inside keeps the outdoor weather's
  light instead of the room's.
- The street seen from inside has its road, rocks and porches, instead of black ground under
  floating stones (the Sleeping Giant Inn).
- Without Community Shaders, a room seen through its doorway has the shadows of its fire and
  candles (the Sleeping Giant Inn; not on SE 1.5.97).
- Without Community Shaders, rugs and pelts inside a building no longer go missing from its
  open doorway with merging switched off (the Sleeping Giant Inn).
- Walking through a door while it stands open, its leaf no longer jumps to the other side of the
  doorway (the Sleeping Giant Inn, the Riverwood Trader).
- For plugin authors: another plugin can push seamless doors open and shut itself, such as a door
  that swings as the player walks into it (docs/DOOR-DRIVE.md).

## 0.11.1

- People no longer show in a doorway's picture.
- People standing at a door no longer sink waist-deep into its porch or step when the player
  walks through (the Frozen Hearth in Winterhold).
- The street seen from inside has the same light as outside at dusk and dawn (with Sky Sync),
  instead of sunset orange after the sun has set.

## 0.11.0

- **Things thrown, dropped or rolled into an open doorway come out on the other side** (not
  through city gates).
- **What the player holds (grab key) comes along through a door.**
- **The Community Shaders 2.0 patch is for 2.0.1** (was 2.0.0-pr3286).
- Shorter hitch walking out of a building: ~48 ms instead of ~55, the first time after loading a
  game ~72 instead of ~89.
- No wrongly lit frame when walking through a door.
- People seen through a doorway are no longer drawn as a head without a body for a frame.
- With Image Based Lighting, the street no longer goes dark for a few frames after walking out.
- Open Shaders: distant trees seen through a doorway are no longer black.
- Nordic barrows with the small iron double door show the barrow through the doorway instead of
  black (Shroud Hearth Barrow).
- Walking out soon after loading a game inside no longer drops the street's hanging signs or the
  wheels off its carts.
- No hang on trips with a loading screen (fast travel, `coc`, `moveto`).
- No crash walking out of a building soon after loading a game inside.
- No crash loading a save while a room is shown behind a door.
- No crash on saving with a small `uInterior Cell Buffer`.

## 0.10.1

- No stop at startup when another mod has hooked the engine's culling or the weather's sound.
- The log names the Skyrim and SKSE versions.

## 0.10.0

- **Indoors, the street's rain is heard through an open doorway**, fading deeper into the room.
- **The third-person camera can pass through an open doorway behind the player.**
- No more occasional hang as a room appears in an opened doorway.
- Loose items seen through a doorway no longer, rarely, end up in a pile somewhere else.
- Distant mountains seen through a city gate stay in the haze after a nearby room was shown.

## 0.9.4

- No stop at startup with Precision when another mod has patched the physics step.
- With Faster Objects, a room appearing in a doorway no longer shows the sky for a frame or two.
- Markarth's Warrens shows through its doorway again instead of the sky.
- Dragonsreach no longer shows a flat, too bright copy of the hall while it loads.

## 0.9.3

- Rain and snow seen through a doorway fall with the street's wind.
- With several doorways open, each shows its own light and fog.
- The door menu's sliders are translated.
- When the plugin can't hook the game, it stops at startup with the reason in the log instead of
  failing silently.
- No geometry missing after a quickload.

## 0.9.2

- A locked house's door can be opened from inside and walked out of without a loading screen; it
  stays locked behind the player.

## 0.9.1

- The light through an open street door no longer builds up until the screen turns white
  (Bottled Shaders, at night).
- A room's own light no longer falls out onto the street.

## 0.9.0

### Support

- **Patches for Community Shaders 2.0.0-pr3286 (was rc.2) and Bottled Shaders 2.0.7 (was
  2.0.3).**

### Walking through doors

- **Indoors, the rooms behind the nearest other doors stay loaded and show in their doorways.**
- **No jump of the view or the body on arriving through a doorway**; a street door can be backed
  into.
- Walking back through Whiterun's gate works a second after leaving instead of after ~4 s.
- About half the hitch at city gates and shop doors.
- Running into a doorway before its room has loaded holds the player there instead of showing the
  back of the door.

### Light through doorways

- **The street's light through an open door matches how bright the street is, and its weather.**
- At night the ground just outside an open door is lit like the floor inside, and a room's light
  falls out onto the street.

### Doors

- A swinging door no longer turns into the far side's door at the start and end of the swing.
- Doorways keep their pictures behind the journal, the inventory and the wait menu.
- The door menu can move a door that sticks into its frame.

### People

- NPCs walk through every open doorway that shows its room instead of popping across.
- NPCs in a street seen from indoors no longer fall through the ground (College of Winterhold).
- NPCs walking through an open door no longer play its sound; opening a shut one plays it once.

## 0.8.0

### Walking through doors

- **Walking into a building, the street and the neighbouring rooms stay loaded**, and the
  building's lights no longer go out and come back.
- **Much shorter hitch walking through street doors**, and no more stalls of up to 180 ms
  walking out.
- No long frame looking back out after walking in through a city gate.
- Whiterun Stables can be walked out of instead of stopping the player short of the door.

### Without Community Shaders

- **The street seen from inside is textured and lit as outside**, with its rain and snow.

### Doors

- People on a street seen from inside walk instead of jumping every few seconds.
- A building's other open doorway no longer shows as a black panel (the Drunken Huntsman).
- Mist and particles in front of a doorway are drawn over its picture.
- Candle flames of a room behind a door no longer float in the player's room.

### Installer and patches

- In Vortex the installer asks which shader mod you use instead of preselecting "None of these".
- Community Shaders 1.9.1 patch: includes Community Shaders' later fix for a race in its PBR
  materials.

## 0.7.3

- **Patch for Open Shaders 2.23.1.**
- A doorway across a foggy street sits in the haze instead of standing out black.
- An open street door swings shut before the next door's street loads.
- No crash loading a save after a street was shown behind a door.
- No black screen taking a trapdoor into a room shown behind another door; tilted trapdoors open
  again.

## 0.7.2

- The street's daylight falls in through an open door onto the entrance.
- No crash from water added after a loading screen.

## 0.7.1

- Trapdoors and hatches keep their loading screen.
- People across the street seen from inside no longer blink every half second.
- Without Community Shaders, the street seen from inside has sun shadows.

## 0.7.0

### Support

- **Patches for Bottled Shaders 2.0.3 and Community Shaders 2.0.0-rc.2**; in MO2 the installer
  picks the one that fits.
- **Runs on Skyrim AE 1.6.353.**
- The in-game menu is in French, German, Italian, Spanish, Polish, Russian, Japanese and Chinese.

### Doors

- **A room seen from another interior looks and is lit as from inside.**
- A seamless door's prompt says "Open Door" and "Close Door".
- The street seen from inside is lit by the sky as outside.
- Fires and particles in a room seen from the street move instead of standing still or missing.
- A door set to always open stands open before its room has loaded.

### City gates

- **Walking out through a city gate takes the player out** instead of stopping them or sending
  them back in.
- Running back in right after walking out lands in the city.
- Walking behind or above a gate no longer takes the player through it.

### Fixes

- People walked into no longer fade in after the crossing.
- With frame generation, no smeared frame when walking through a doorway.
- No flash of the shop door's prompt when walking out.
- With ENB, no faint lines over the city's shadows seen through its gate.
- Without Community Shaders: no crash looking at Whiterun's gate, sun shadows through doorways
  and gates, foliage with its cut-outs instead of solid cards, and no shapes missing for a frame.

## 0.6.1

- **Cave mouths and other automatic load doors work again, and the HUD no longer disappears.**
- An automatic door in a street seen through a doorway no longer takes the player through from
  inside (AE 1.7.104).

## 0.6.0

### Doors

- **NPCs walk through open doorways at their own pace and carry on.**
- Doors swing with their own animations.
- Exterior doors seen from inside stay shut until the outside has loaded, then swing open.

### City gates

- **Until the city behind a gate loads, the gate shows its low-detail city**: no more brick wall
  in Solitude's gate.
- Shadows seen through a gate match the city's.
- The city behind a gate loads from further away, and before the doors around it.
- Whiterun's gate view no longer sits offset.
- A gate's leaves swing the same way on both sides.

### Performance

- Shorter hitches: Whiterun's gate 21 ms instead of 79, leaving Understone Keep 30 instead of 96,
  and no 200 ms hitch on the first walk out after loading.
- Doorways cost less GPU time (2.35 ms instead of 3.96 at Solitude's gate).
- A list in rooms behind doors no longer grows every frame.

### Fixes

- **Items dropped in a room no longer vanish after walking out and back in.**
- Doors keep their leaves, handles and collision after loading a save inside.
- Doors in a room no longer have misplaced collision after it was seen from the street.
- Whiterun's gate no longer lags a frame behind, and guards no longer fall through its road.
- No blue tint a few steps past a shop door.
- A doorway just walked through shows its space without a fade.
- An always-open exterior door is open on the first frame inside.

## 0.5.0

### Doors

- **Doors open when used, without a loading screen, and shut when used again or when nobody
  stands in them.**
- Doors bounce off their frame and play their own sounds.
- NPCs open shut doors and walk through open ones.
- New setting **Doors** (`iForceDoors`): as set per door, all open, or all shut.
- Walking into a doorway before its space has loaded goes through with a loading screen.
- Door tunings from the in-game menu are kept in `SeamlessSkyrim_Doors_User.ini` and survive
  updates.

### City gates

- City gates swing open.
- A gate shows its picture until the city behind it has loaded.
- Sharper pictures of gates and double doors.
- Walking back through a gate just come out of no longer leaves you in the low-detail city.

### Looks

- **Rain and snow fall in the street seen through a doorway or gate.**
- A doorway's view is as sharp as the scene around it with upscaling or TAA.
- The outdoors seen through a door has sun shadows.

### Fixes

- The Ratway's doorway no longer shows Riften's canal.
- A door placed at a different size on each side looks like one doorway.
- Riften's arched doors leave no hole in the wall.
