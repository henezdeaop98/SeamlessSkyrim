# Second view: each space drawn by the game's own world render, from where it is

Status: started (crossing branch, 2026-12-03). Replaces render-merge (APPROACHES.md, 3 and 9) once
it works; approach 8 there ("a second full render", not tried) made concrete.

## Where it stands

- Built on the portal pass (APPROACHES.md, 1), not from scratch: the room already stays unmerged
  under the portal's own root with its own light scene, ambient and directional. Walking a few
  units back and forth at Riverwood's Sleeping Giant (every frame captured), the merged room
  flickered on nearly every frame (pelts, rugs, bottles, a spit, a pillar); the portal pass was
  steady.
- The portal pass lost the alpha-tested parallax shapes (rugs, pelts): no such shader variant
  (ENGINE.md, alpha test). Fixed; with `[Portals] bMerge=0` the rooms seen from the street are
  drawn by it.
- Next: the room's lighting as the world render has it, in this order:
  1. the room's shadow-casting lights: their shadow maps and a shadow mask from the pass's own
     depth (the pass now reads the main view's mask, made for the street);
  2. ambient occlusion over the pass's picture;
  3. the room's fog and image space;
  4. Community Shaders (phase 1 below).

## Why

Render-merge moves the other space's 3D into the player's scene and lets one pass draw both,
masked per pixel at the doorway. Looking in through a door, objects and NPC body parts flicker,
go missing or float (bottles without their shelf) until the player has crossed, on the game's own
shaders as much as with Community Shaders, after every shader has compiled, with the bounds and
the per-shape space checked clean every two seconds (`[Debug] bDoorwayAudit`, 2026-12-03). What is
left to blame is the merge itself: 3D moved away from where the engine keeps everything else about
it (physics, animation, fades, actor process, particles, lights), and one set of frame-wide
conditions (sun, ambient, fog, image space, Community Shaders' per-frame data) stretched over two
spaces by per-shape overrides.

The second view keeps each space where the engine put it and draws it the way the engine draws the
space it is in, with that space's conditions, then puts the picture in the doorway.

## The idea

- The space behind the door stays attached and live at its own coordinates, under the portal's
  private root with its own light scene (RemoteCell without merge: what the portal pass uses today).
  Nothing of it is moved, re-parented, re-bounded or re-listed.
- Each frame a doorway is in view, before the main view: the game's world render (depth prepass,
  shadow maps, shadow masks, `Main::RenderWorld` with Community Shaders' deferred pass) runs a second
  time for the space behind the door, from the main camera carried through the door pair, into
  targets of ours, scissored to the doorway's rectangle on screen.
- Around that render, everything the engine and Community Shaders hold once per frame is swapped to
  the other space's values and put back after: a **space context** (below). This is "two sets of
  conditions at once": not two values in the engine, but each render seeing its own.
- The picture is put into the main view in the doorway with depth (the door plane, later the
  picture's own depth carried back through the door pair), before blended shapes, so mist, glow and
  rain in front of the doorway cover it as they would the world.
- Crossing stays as it is (APPROACHES.md, 2; LIVE-SPACES.md): the two spaces swap roles; the
  picture of the space left starts the next frame.

The portal pass (APPROACHES.md, 1) is the same shape with the menu-3D recipe instead of the world
render: no deferred lighting, no AO, no sky, no fog. The second view is that pass upgraded to the
real render, not new machinery.

## The space context: what is single, and has to be swapped around the second render

Engine (from ENGINE.md; addresses to be confirmed on 1.6.1170):

| State | Where | Note |
|---|---|---|
| World light scene | `shadowSceneNode[0]` / `BSShaderManager::State` slot | the room's scene instead |
| Main camera, culling processes | ID 403513 (+0x128), ID 415016 / 415022 | the carried camera |
| Main accumulators | depth prepass ID 415008, the world's | ours, emptied after each submit (crash otherwise) |
| Interior / sun flag | frame setup ID 36561 + 0x37B (`TES::interiorCell`, worldspace flags) | the drawn space's |
| Sun shadow light | `ShadowSceneNode::sunShadowDirLight` and its cascades | per scene already (ID 106320) |
| Sky mode, weather, sun | `Sky` (`Sky::SetMode`, ID 26222) | interior: no sky; looking out: the street's |
| Image space, fog, ambient | cell lighting / weather, the fog property | the drawn space's |
| Render targets | ID 411451 (77453 / 77454), main / depth / normals | ours, same size as main |
| Snow relight, SSAO composite | IDs 107267, 107245 read the world scene's sun and fog | the drawn space's |

Community Shaders (fork; it hooks `Main::RenderWorld` and starts its deferred pass from it,
`Deferred.cpp`):

| Feature | Problem with a second world render each frame | Plan |
|---|---|---|
| Shared data / feature buffer | built once per frame from the first pass | `BeginPass` / `EndPass` exist for the portal pass: extend to the full set |
| Deferred G-buffers | screen-sized, overwritten | second view first, main view after; or own set |
| SSGI, TAA / upscaler, frame generation | history per frame: the second render pollutes it | off in the second view, or a history of its own |
| Histogram Auto Exposure | meters the frame | the main view only; the doorway exposed by the main view's |
| Dynamic Cubemaps, IBL, Skylighting | captured for "the" space | per space (the fork's stage 1 started this) |
| Screen-space shadows, AO | screen-space, depth of the view | run on the second view's own depth |
| Light Limit Fix clusters | built per view from the camera | rebuilt for the second view |

## Read from the running game (AE 1.6.1170, 2026-12-03; tools/engine/disasm.py, rtti.py)

`Main::RenderWorld` (107142) culls nothing: it draws what `RenderPlayerView` (36559) put in a few
globals beforehand. Named by RTTI in the running game:

| ID | What | Read by |
|---|---|---|
| 415009 | `BSShaderAccumulator`, the world's (main) | RenderWorld (+0x5F, its draw lists), RenderPlayerView (+0x869..0x89D emptied after) |
| 415008 | `BSShaderAccumulator`, the depth prepass's | RenderDepth 107139 (+0x15D) |
| 415013 | `BSShaderAccumulator`, a third (blended / first person, to confirm) | RenderWorld (+0x349, +0x406) |
| 415032 = 403513 | `SceneGraph`, the world root (camera at +0x128) | RenderWorld, RenderDepth (+0x164), the cull |
| 415007 | `NiCamera` (the view's) | RenderPlayerView +0x272 (77506, camera into the renderer state) |
| 415031 | `BSFadeNode` (the sky's root, to confirm) | RenderWorld, RenderDepth (+0x56, vfunc 0x18) |
| 415034 | `Sun` | RenderWorld +0x7B, +0x5FB (26355 / 26353 around the draw) |
| 414660 | `ImageSpaceManager` | RenderWorld (+0x1DC, AO 107245) |
| 415022 / 415016 | culling processes (array / count) | RenderPlayerView (cull) |
| 411451 | render target manager (77453 colour, 77454 depth) | everything that binds a target |

The cull runs as jobs (69349 with callbacks 36643 and 36655, job lists in 414944 / 403531).

So a second world render is: cull the room's root with the carried camera into accumulators of our
own (made like 415009 / 415008: same renderMode, the room's light scene), point those globals at
them and at the carried camera, call depth (107139), shadow masks (107140) and RenderWorld
(107142), put the globals back. Not from inside `Main::RenderWorld` (the portal pass runs there
today, RenderWorldHook): before the main view, in RenderPlayerViewHook. Where it draws: RenderWorld
binds the main targets itself (77453), so either the second view draws into the main targets first
and is copied out before the main view draws over them, or 77453 is remapped for its length.

## Phases, each one ending in something seen in game

0. **Spike: can the world render run twice?** Game's own shaders first (Community Shaders off,
   which isolates the engine), street -> room only. Room not merged; before `RenderPlayerView`'s
   world draw, swap light scene, camera and accumulators, run depth + world draw into our targets,
   put the picture on the doorway's quad. Success: Riverwood's Sleeping Giant seen from the street,
   whole and steady, no crash for 10 minutes of walking in and out. Measure CPU and GPU cost.
1. **Community Shaders in the spike:** the fork's `BeginPass` / `EndPass` widened to the deferred
   pass; temporal features off in the second view. Success: same doors, CS on, no flicker, no
   corruption of the main view (SSGI, TAA, exposure steady).
2. **The room's own conditions:** interior fog, ambient, image space; then a per-space cache for
   CS (cubemaps, IBL).
3. **Depth and blending:** the picture's depth through the door pair, so fog, particles, the
   player and the door leaf in the doorway sort correctly; the walk through the doorway (camera
   on the door plane: switch views at the crossing frame).
4. **Looking out (room -> street):** the blocker of approach 8 (outdoors switched off indoors).
   Approach 9 showed what survives indoors: here it has to be live for a render of its own. Until
   then the street stays merged into the interior (approach 9).
5. Remove render-merge for rooms seen from the street; gates and room -> room last.

## Unknowns, with the experiment for each

1. Is `Main::RenderWorld` (107142) re-entrant enough to run for a second scene in the same frame,
   or must the second view be built from its parts (StartAccumulating, AO, PostResolveDepth)?
   Read its calls on 1.6.1170 from the running game (scratchpad memcalls.py), list every global it
   reads.
2. Which globals does the frame setup (36561) compute once that the second view needs different
   (sun flag, fog, image space)?
3. Cost: an interior's draw passes at ~1.4 us each on the main thread (ENGINE.md); Riverwood's inn
   is ~3000 shapes: up to ~4 ms of main thread with the doorway in view. MergedCull's portal-graph
   cull applies unchanged (the doorway's frustum), and the scissor keeps GPU to the doorway's pixels.
4. Which Community Shaders features break with two world renders per frame, found by running the
   spike with CS on and each feature toggled.
