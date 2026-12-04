#include "Portal/PortalManager.h"

#include "Bridge/AgentMode.h"
#include "Bridge/FrameHooks.h"
#include "Bridge/Perf.h"
#include "Hooks.h"
#include "Paths.h"

#include "Portal/CameraLimit.h"
#include "Portal/CullingProcess.h"
#include "Portal/Pristine.h"
#include "Portal/DoorPair.h"
#include "Portal/DoorDriveApi.h"
#include "Portal/DoorUse.h"
#include "Portal/DoorwaySnapshot.h"
#include "Portal/ItemTravel.h"
#include "Portal/LightOcclusion.h"
#include "Portal/LightScene.h"
#include "Portal/MergedCull.h"
#include "Portal/NpcTravel.h"
#include "Portal/PortalRender.h"
#include "Portal/Travel.h"
#include "Portal/RemoteCell.h"
#include "Portal/ShapeSet.h"
#include "Portal/StreetLOD.h"
#include "Portal/WaterReflections.h"
#include "Portal/WeatherSounds.h"
#include "Probe.h"
#include "Render/Backend.h"
#include "Render/DoorwayPlanes.h"
#include "Render/ShaderData.h"

#include <Windows.h>

namespace
{
	// Walking into a merged room (from outdoors) without the game switching into it at the door: the
	// room's collision is copied into the world (RemoteCell::MergeCollision), and the game switches
	// into the room only where the doorway can't be seen (see Approach). Seen from inside, the
	// doorway shows the game's own outdoors (its shadows, distant land and sky), not a picture drawn
	// by this plugin. [Portals] bWalkIntoRooms, off by default: every switch in the middle of a room
	// showed (a long frame, the light stepping, the player's own head for a frame), it happened far
	// more often than walking through doors does (58 times in seven minutes of play), and the room's
	// people, in another cell than the player, can't see, greet or fight them meanwhile.
	bool            walkIntoRooms = false;
	constexpr float kMinRoomDepth = 120.0f;        // the switch into the room never happens closer to the door
	constexpr float kRoomSwitchOutDepth = 180.0f;  // walking towards the door, outdoors from here on whatever the view
	// ... and from this near on with the doorway in view. Not from anywhere it could be seen: every
	// switch is a visible step (a long frame, the light changing), and switched out from across the
	// room (the doorway seen 300-550 units away), the player was switched straight back in by the
	// rules below (upstairs, far from the door, the doorway turned away from): 58 switches in seven
	// minutes of play, the Hall of the Dead's stairs once a second.
	constexpr float kRoomSwitchOutViewDepth = 350.0f;
	constexpr float kApproachSeconds = 0.25f;  // walking towards the door this long counts as heading out
	float           approachingFor = 0.0f;
	constexpr float kUpstairsHeight = 60.0f;       // feet this far above the doorway's floor: in the room itself (see Approach)
	// Doorway "in view": its corners within the screen widened by this much (a fraction of it).
	// Switching out needs it seen with the smaller margin, switching in unseen with the larger one,
	// so turning at the edge doesn't switch back and forth.
	constexpr float kSeenMargin = 0.15f;
	constexpr float kUnseenMargin = 0.35f;
	constexpr float kUnseenSeconds = 3.0f;    // the doorway unseen this long before the switch into the room
	float           doorwayUnseenFor = 0.0f;
	bool            playerInRoom = false;  // last frame: walking in a room walked into (see Approach)

	// A save made while walking in such a room (Manager::NoteRoomForSave): the outdoor door and where
	// the player is, in the room's own space.
	struct RoomSave
	{
		RE::FormID   door = 0;
		RE::NiPoint3 position;
		float        yaw = 0.0f;
	};
	std::optional<RoomSave> roomToSave;  // for the save being written
	std::optional<RoomSave> roomLoaded;  // from the save just loaded
	constexpr std::uint32_t kRoomRecord = 'ROOM';
	constexpr std::uint32_t kRoomRecordVersion = 1;

	// Whether the doorway (its opening, at the door's plane) is on screen or close to it. Walls in
	// between aren't considered: seen through one, the switch outdoors happens a bit early.
	bool DoorwayInView(const Portal::Doors::Mapping& a_mapping, float a_margin)
	{
		auto* camera = RE::Main::WorldRootCamera();
		if (!camera) {
			return true;
		}
		const RE::NiPoint3 right{ a_mapping.inward.y, -a_mapping.inward.x, 0.0f };
		const RE::NiPoint3 up{ 0.0f, 0.0f, 1.0f };
		float              minX = FLT_MAX, maxX = -FLT_MAX, minY = FLT_MAX, maxY = -FLT_MAX;
		int                behind = 0;
		for (const float sx : { -1.0f, 1.0f }) {
			for (const float sz : { -1.0f, 1.0f }) {
				const auto corner = a_mapping.sourceCenter + right * (sx * a_mapping.halfWidth) + up * (sz * a_mapping.halfHeight);
				float      x = 0.0f, y = 0.0f, z = 0.0f;
				camera->WorldPtToScreenPt3(corner, x, y, z, 1e-5f);
				if (z < 0.0f) {
					++behind;
					continue;
				}
				minX = std::min(minX, x);
				maxX = std::max(maxX, x);
				minY = std::min(minY, y);
				maxY = std::max(maxY, y);
			}
		}
		if (behind == 4) {
			return false;
		}
		if (behind > 0) {
			return true;  // partly behind the camera: the doorway is right at it
		}
		return maxX >= -a_margin && minX <= 1.0f + a_margin && maxY >= -a_margin && minY <= 1.0f + a_margin;
	}

	// The reach of a portal's door: the space behind it loads kLoadAhead further out ([Portals]
	// iDoorOpenDistance; it was the distance doors swung open at, before they were opened by use).
	float           doorOpenRadius = 450.0f;
	constexpr float kMinDoorOpenRadius = 150.0f;
	constexpr float kMaxDoorOpenRadius = 1000.0f;
	// The other side starts loading this much further out than the door opens (time to load it
	// while walking up) and is let go further out still (hysteresis, so standing at the boundary
	// doesn't attach/detach every frame). Both follow the door distance: loading at a fixed 1200
	// units, a shop merely walked past was loaded and held while the door walked to waited.
	constexpr float kLoadAhead = 300.0f;
	constexpr float kReleaseBeyond = 400.0f;
	// Few doors around the player (the scan, NearestPortalDoor): nothing competes for what is loaded,
	// so it is loaded from much further out without spaces being swapped as the player moves.
	// Outdoors the kept rooms reach further (warmReach); indoors, where one space is loaded, and
	// outdoors near a door into another worldspace, the shown one does (farActivate, 0 when it
	// doesn't apply).
	bool            sparse = false;
	float           farActivate = 0.0f;
	float           NearRadius() { return doorOpenRadius + kLoadAhead; }
	float           ActivateRadius() { return std::max(NearRadius(), farActivate); }
	float           ReleaseRadius() { return ActivateRadius() + kReleaseBeyond; }
	// A different door must be this much closer before we switch portals.
	constexpr float kSwitchMargin = 200.0f;
	// How long after a space behind a door is attached its references skip the engine's fade-in
	// (merged, SkipFadeIn takes over): long enough for those loaded last.
	constexpr float kShowAtOnceSeconds = 3.0f;
	// Walking "into" the door: horizontal distance to the door's centre while facing it.
	constexpr float kCrossDistance = 90.0f;
	constexpr float kRetryCooldown = 5.0f;

	bool                                   enabled = false;
	bool                                   hooksInstalled = false;  // see Install
	// Render-merge: from outside, the interior behind the door is hung into the world scene and
	// drawn by the main pass (the patched Community Shaders masks the two spaces against each
	// other) instead of the separate portal pass.
	bool                                   mergeEnabled = true;
	// Prototype (docs/APPROACHES.md, 9): the street merged into the interior the player is in, so the
	// view out is drawn by the game's main pass instead of the portal pass. [Portals] bMergeOutdoors.
	bool                                   mergeOutdoors = true;
	// The room behind a door between two interiors merged into the one the player is in, rather than
	// drawn by the portal pass, whose reduced render (no deferred lighting, ambient occlusion or
	// fog) set it apart from the room around the doorway. [Portals] bMergeInteriors.
	bool                                   mergeInteriors = true;
	Portal::RemoteCell                     remote;  // the space shown behind the portal's door
	// Interiors behind other doors near the player, attached out of sight, so that their doorway
	// opens at once when it becomes the nearest instead of waiting for the space to load. Only
	// interiors: a street kept beside the shown one would share cells with it. Those whose door is
	// open are also merged beside the shown room (besideRooms). Also, out of sight and paused, the
	// rooms behind the other doors of the space just walked out of (RemoteCell::keptBehind).
	std::vector<Portal::RemoteCell> warm;
	// How near their door must be. Let go only kWarmMargin further out, so
	// walking along that boundary doesn't attach and let go of the same room over and over.
	constexpr float                 kWarmDistance = 2000.0f;
	constexpr float                 kWarmMargin = 400.0f;
	// With few doors around (sparse), rooms are kept from this many times as far: warmReach.
	constexpr float                 kSparseReach = 2.0f;
	float                           warmReach = kWarmDistance;
	// Up to this many spaces behind doors within reach (or as many as are loaded at once, if more)
	// count as few.
	constexpr std::size_t           kFewDoors = 3;
	// One attach at a time, a few times a second at most: each makes a long frame (3-10 ms in
	// Whiterun's market, more for a room whose 3D has to be loaded).
	constexpr float                 kWarmAttachSeconds = 0.5f;
	float                           warmAttachTimer = 0.0f;
	// [Portals] iShownRooms: how many rooms behind doors are active at once, the shown one
	// (the nearest door's) included: kept loaded (warm), and those whose door is open drawn in their
	// doorway beside it, as many as the render backend can mask (Render::Backend::MergedRooms).
	// Kept loaded and drawn were two settings; a room kept loaded but drawn as a picture was only
	// ever a wait cut short.
	int                             shownRoomsSetting = 2;
	// [Portals] bPauseUnseenRooms: a kept room nobody can see (kept out of sight, or merged beside
	// the shown one with its doorway off screen) is paused: not stepped, lights not updated, not
	// drawn, its people not on screen. Facing away, each kept room cost about 1 ms a frame.
	bool                            pauseUnseen = true;
	// [Portals] bLiveShapeSpace: which space a shape is in, read off the scene graph (LiveSpaceOf);
	// 0: from the listing, as before. Read on the main thread only (renderThread, set by Update).
	bool                            liveShapeSpace = true;
	DWORD                           renderThread = 0;
	// [Debug] bDoorwayAudit: the listing's answers compared with the scene graph's, and the merged
	// rooms' bounds checked (AuditMergedRooms). Diagnostics.
	bool                            doorwayAudit = false;
	// Out of sight this long before a room merged beside the shown one pauses, so that looking
	// around past its doorway doesn't pause and wake it every few frames. Waking is at once.
	constexpr float                 kPauseAfterSeconds = 0.5f;

	// The shapes of a merged space, listed anew now and then (NPCs change clothes, things get
	// dropped), a few roots per frame: done whole in one frame it was ~3 ms twice a second with
	// a street merged in, felt as judder. Each root's bounds the engine fixed since the merge are
	// unfixed on the way (see MovedBounds::Unfix).
	struct MarkPass
	{
		struct Root
		{
			RE::NiPointer<RE::NiAVObject> node;
			const RE::TESObjectCELL*      cell = nullptr;  // a merged cell's 3D; null: the distant land's
		};
		std::vector<Root>                          roots;
		std::size_t                                next = 0;
		Portal::ShapeSet                           shapes;
		std::vector<RE::NiPointer<RE::BSGeometry>> strays;
		std::vector<const RE::BSGeometry*>         straysBefore;  // hidden by the last pass: looked at again
	};

	// What a room merged into the world needs while it is drawn there, besides its cells
	// (RemoteCell): its doors, its listed shapes, its light, its people's 3D. Kept apart from the
	// cells so that a room handed from being shown beside the nearest door to being the shown one
	// (or back) is drawn on as it was: nothing swung shut, listed again or unlit for a frame.
	struct MergedRoom
	{
		bool                    marked = false;  // listed at least once in this merge (MarkMergedShapes)
		float                   markTimer = 0.0f;
		std::optional<MarkPass> markPass;
		Portal::ShapeSet        shapes;  // main thread only (see roomsBySlot)
		// Skinned shapes hidden for their stray bones (see HasStrayBones).
		std::vector<RE::NiPointer<RE::BSGeometry>> strays;
		// Shader properties whose "casts shadows" was taken off while merged (FinishMarkPass).
		std::vector<RE::NiPointer<RE::BSShaderProperty>> unshadowed;
		float                                lightingTimer = 0.0f;
		std::optional<std::array<float, 19>> lighting;
		RE::FormID                           door = 0;         // the door in the player's space it is merged behind
		float                                daylight = 0.0f;  // as sent (Render::Backend::SetMergedDaylight)
		// Between two interiors, as sent: the player's space's light into the room, and the room's out.
		std::array<float, 3>                 lightIn{};
		std::array<float, 3>                 lightOut{};
		// Actor 3D moved out of its cell's actor node while merged, with the node to put it back in.
		std::vector<std::pair<RE::NiPointer<RE::NiAVObject>, RE::NiPointer<RE::NiNode>>> actors;
		float                                seconds = 0.0f;  // since the merge began
		Portal::Doors::OpenState             sourceDoor;
		Portal::Doors::OpenState             linkedDoor;
		float                                swing = 0.0f;   // 0..1, how far the source door has swung open
		bool                                 opening = false;  // the swing's direction (SwingStep)
		// The source door's leaves, not masked at the doorway (IsUnmaskedShape). Main thread only.
		std::vector<const RE::BSGeometry*>    doorShapes;
		std::vector<Portal::Doors::OpenState> extraDoors;
		bool                                 extraScanned = false;
		// Updates left with its cells parked behind its doorway's picture (see Reveal).
		int                                  revealIn = 0;
	};
	std::unique_ptr<MergedRoom> primaryRoom = std::make_unique<MergedRoom>();  // remote's, while merged
	// How far a door has swung before loose things pass its doorway (ItemTravel).
	constexpr float kPassableSwing = 0.8f;

	// A room that takes over from its doorway's picture is drawn only after this many frames merged:
	// meanwhile the doorway is masked and the picture stays. Occlusion culling that reads earlier
	// frames' depth (Faster Objects' Hi-Z: three frames of readback) had the street's shapes behind
	// the doorway there, unmasked under the picture, and left out most of the room for a frame or
	// two: the Drunken Huntsman's back wall, ladder and hearth missing, the sky in their place.
	constexpr int kRevealFrames = 4;

	// Where a space merged through a_portal stands.
	Portal::RemoteCell::Placement PlacementOf(const Portal::Manager::Active& a_portal, const Portal::Doors::Mapping& a_mapping)
	{
		using RE::TESForm;
		auto*      source = TESForm::LookupByID<RE::TESObjectREFR>(a_portal.sourceDoor);
		auto*      linked = TESForm::LookupByID<RE::TESObjectREFR>(a_portal.linkedDoor);
		const auto key = Portal::Doors::CorrectionDoor(source, linked)->GetFormID();
		auto       toSource = a_mapping.toLinked.Invert();
		// A pair's two doors can be the same door placed at different sizes: Understone Keep's is 0.9
		// on the street, 1.0 inside. Seen from inside, the street's doorway was smaller than the
		// keep's, and through the keep's the street's facade around it showed, where the keep's own
		// door frame stands. The street seen from inside is drawn larger by their ratio, around its
		// door, so that the two doorways are one. Far off it looks the same (as much larger as it is
		// further away); close to the doorway it shrinks back on walking out. Only the street: a room
		// seen from outside is walked into on its collision, which can't be scaled.
		if (!a_portal.cell->IsInteriorCell() && source->GetBaseObject() == linked->GetBaseObject()) {
			const float ratio = Portal::Doors::Size(source).halfHeight / Portal::Doors::Size(linked).halfHeight;
			if (std::abs(ratio - 1.0f) > 0.01f) {
				const auto      center = Portal::Doors::Center(linked);
				RE::NiTransform grow;
				grow.scale = ratio;
				grow.translate = center - center * ratio;
				toSource = toSource * grow;
			}
		}
		return { toSource, a_portal.sourceDoor, Portal::Doors::Correction(key), Portal::Doors::Shift(key) };
	}

	// A kept room (in warm, by its cell) merged beside the shown one, through its nearest door.
	struct BesideRoom
	{
		RE::TESObjectCELL*          cell = nullptr;
		RE::FormID                  sourceDoor = 0;
		RE::FormID                  linkedDoor = 0;
		int                         slot = 0;  // with the render backend, 1..3
		std::unique_ptr<MergedRoom> state;
		bool                        seen = true;     // its doorway in the last player view (BeforePlayerView)
		float                       unseen = 0.0f;   // seconds since it was
		bool                        paused = false;  // see pauseUnseen; its cells parked meanwhile
	};
	std::vector<BesideRoom> besideRooms;

	bool BesideDoor(RE::FormID a_door)
	{
		return std::ranges::any_of(besideRooms, [&](const BesideRoom& a_room) { return a_room.sourceDoor == a_door; });
	}

	// A kept space let go, shown beside the nearest door or not.
	std::vector<Portal::RemoteCell>::iterator LetGoKept(std::vector<Portal::RemoteCell>::iterator a_space, std::string_view a_why);
	std::mutex                             activeLock;
	std::optional<Portal::Manager::Active> active;
	RE::FormID                             failedCell = 0;
	float                                  failedCooldown = 0.0f;
	float                                  crossCooldown = 0.0f;
	// After handing a cell to the engine's door transition, don't grab it back while the
	// transition is still pending (the next frame re-attached it right before the engine took it).
	float                                  attachHoldoff = 0.0f;
	std::string                            lastEvent = "none";
	std::optional<float>                   approachLimit;  // camera pull-in this frame, see Approach
	bool                                   worldDoors = true;  // [Portals] bWorldDoors

	struct Candidate
	{
		RE::TESObjectREFR* door;
		RE::FormID         linkedDoor;
		RE::TESObjectCELL* cell;
		float              distance;
		float              rank;  // see Rank
	};

	// The direction the player last moved in (horizontal, unit; zero until they have, in this
	// space): the door walked towards is the likelier one to be walked through.
	RE::NiPoint3    heading;
	RE::NiPoint3    headingFrom;
	// Half the switch margin: turning round between two doors equally far changes their order by
	// twice this, which by itself must not swap what is loaded.
	constexpr float kHeadingNudge = kSwitchMargin / 2.0f;

	void TrackHeading(const RE::NiPoint3& a_position)
	{
		auto step = a_position - headingFrom;
		step.z = 0.0f;
		const float length = step.Length();
		// Over a few frames' worth of walking: a frame's step is too short to give a direction.
		if (length < 32.0f) {
			return;
		}
		headingFrom = a_position;
		// A jump is a teleport or a crossing into another space's coordinates, no direction.
		heading = length > 500.0f ? RE::NiPoint3() : step / length;
	}

	bool Outdoors(RE::TESObjectREFR* a_door);

	// A city gate (outdoors, into another worldspace) is many times a house door's size and seen
	// from far down the road: it counts as nearer than it is, in which door is shown and in how far
	// out its space loads and is let go. Not by a fixed amount: a house door must still win when
	// walked up to near a gate (it has to be the shown one to be walked through), and at a quarter
	// of the distance it does unless it stands within four times the switch margin of the gate
	// (kSwitchMargin / kGateWeight).
	constexpr float kGateWeight = 0.25f;

	// a_door's distance from a_origin as the reaches and the order of doors count it.
	float Reach(const RE::NiPoint3& a_origin, RE::TESObjectREFR* a_door, RE::TESObjectREFR* a_linked)
	{
		const float distance = a_origin.GetDistance(a_door->GetPosition());
		return Outdoors(a_door) && Outdoors(a_linked) ? distance * kGateWeight : distance;
	}

	// What doors are ordered by: the reach, a little less for a door ahead of the player and a
	// little more for one behind.
	float Rank(const RE::NiPoint3& a_origin, RE::TESObjectREFR* a_door, RE::TESObjectREFR* a_linked)
	{
		const auto to = a_door->GetPosition() - a_origin;
		return Reach(a_origin, a_door, a_linked) - kHeadingNudge * heading.Dot(to) / std::max(to.Length(), 1.0f);
	}

	// Load doors into another space: outside -> interior, interior -> outside or another interior,
	// and from one worldspace into another (a walled city's gate). Exterior doors within one
	// worldspace aren't portals: both ends are in the scene already.
	// The door at the other end of a_ref when a_ref leads into another space this way, whether or
	// not its pair lies flat (PortalLink).
	// A locked door stays a door: closed, solid, to be picked or opened with its key. Unless every
	// door is to stand open (DoorUse's force), or the engine lets the player through without key or
	// pick (from inside a house, ENGINE.md, Doors): that one opens like any other, but only when
	// used (StandsOpen). Opened, it stays a portal door until it shuts: walked out through it, the
	// player meets the street side's lock, and the open door would have been taken from under them.
	bool LockedForPlayer(RE::TESObjectREFR* a_door)
	{
		using Unlocks_t = bool(RE::TESObjectREFR*, RE::TESObjectREFR*, bool, bool);
		static REL::Relocation<Unlocks_t> passesLock{ REL::RelocationID(17529, 17930) };
		return a_door->IsLocked() && Portal::DoorUse::GetForce() != Portal::DoorUse::Force::kAllOpen && !Portal::DoorUse::Used(a_door->GetFormID()) &&
		       !passesLock(a_door, RE::PlayerCharacter::GetSingleton(), true, true);
	}

	RE::NiPointer<RE::TESObjectREFR> SpaceLink(RE::TESObjectREFR* a_ref, RE::TESObjectCELL* a_here)
	{
		auto* base = a_ref ? a_ref->GetBaseObject() : nullptr;
		if (!base || !base->Is(RE::FormType::Door) || a_ref->IsDisabled() || !a_ref->Get3D() || LockedForPlayer(a_ref)) {
			return nullptr;
		}
		// A marker door is no doorway: unseen, used by scripts (Riften's prison marker, which takes
		// an arrested player to the jail). Its portal stood in the open street, next to the keep.
		if (static_cast<RE::TESObject*>(base)->IsMarker()) {
			return nullptr;
		}
		// Nor is an automatic door (a cave mouth): nobody uses it, the engine sends the player
		// through from a distance (ENGINE.md, Doors). Taken for a seamless door, its activation
		// was swallowed as a use, and the Mist menu the engine had opened for the trip stayed open
		// over the HUD and every other menu.
		if (base->As<RE::TESObjectDOOR>()->flags.any(RE::TESObjectDOOR::Flag::kAutomatic)) {
			return nullptr;
		}
		auto* teleport = a_ref->extraList.GetByType<RE::ExtraTeleport>();
		auto  linked = teleport && teleport->teleportData ? teleport->teleportData->linkedDoor.get() : nullptr;
		if (!linked) {
			return nullptr;
		}
		// A persistent exterior door whose cell isn't loaded (a game loaded indoors) has no
		// parent cell yet; it stands outdoors in its worldspace.
		auto*       cell = linked->GetParentCell();
		auto* const linkedWorld = cell ? (cell->IsInteriorCell() ? nullptr : cell->GetRuntimeData().worldSpace) : linked->GetWorldspace();
		const bool  sameWorld = linkedWorld && !a_here->IsInteriorCell() && (!worldDoors || linkedWorld == a_here->GetRuntimeData().worldSpace);
		if ((!cell && !linkedWorld) || cell == a_here || sameWorld) {
			return nullptr;
		}
		return linked;
	}

	// The door at the other end of a_ref when a_ref would be a portal door, the menu's switch aside.
	RE::NiPointer<RE::TESObjectREFR> PortalLink(RE::TESObjectREFR* a_ref, RE::TESObjectCELL* a_here)
	{
		auto linked = SpaceLink(a_ref, a_here);
		// Either end lying in the floor: the pair is climbed (a trapdoor above a ladder), there is
		// no doorway to walk through or to map onto the other (the College of Winterhold's yard
		// trapdoor into the Midden). It stays an ordinary door with its loading screen: without a
		// portal nothing has loaded the space behind it to cross into.
		if (linked && (Portal::Doors::LiesFlat(a_ref) || Portal::Doors::LiesFlat(linked.get()))) {
			return nullptr;
		}
		return linked;
	}

	// The interiors behind portal doors within reach of the last scan, best ranked first, each once
	// (several doors can lead into one inn). Only collected while spaces are kept warm.
	struct WarmTarget
	{
		RE::FormID cell;
		float      distance;
		float      rank;    // see Rank
		RE::FormID door;    // the nearest door into it, in the player's space
		RE::FormID linked;  // its other end, in the cell
	};
	std::vector<WarmTarget> warmTargets;

	// The space a cell belongs to, as RemoteCell::keptBehind names it: an interior, or the outdoors of
	// a worldspace.
	RE::FormID SpaceOf(const RE::TESObjectCELL* a_cell)
	{
		return a_cell->IsInteriorCell() ? a_cell->GetFormID() : a_cell->GetRuntimeData().worldSpace->GetFormID();
	}

	// The portal door to show, within ActivateRadius; also sets warmTargets, sparse and the reaches
	// that follow from it.
	std::optional<Candidate> NearestPortalDoor(RE::PlayerCharacter* a_player)
	{
		warmTargets.clear();
		struct Found
		{
			RE::TESObjectREFR* door;
			RE::NiPointer<RE::TESObjectREFR> linked;
			RE::TESObjectCELL* cell;  // null: an exterior cell not loaded yet
			float              distance;
			float              reach;  // see Reach
			float              rank;
		};
		std::vector<Found> found;
		auto*              here = a_player->GetParentCell();
		const auto         origin = a_player->GetPosition();
		const bool         outdoors = !here->IsInteriorCell();
		const bool         collectWarm = shownRoomsSetting > 1;
		const float        farReach = outdoors ? kWarmDistance * kSparseReach : kWarmDistance;
		RE::TES::GetSingleton()->ForEachReferenceInRange(a_player, farReach + kWarmMargin, [&](RE::TESObjectREFR* a_ref) {
			auto linked = PortalLink(a_ref, here);
			if (!linked) {
				return RE::BSContainer::ForEachResult::kContinue;
			}
			// Switched off in the menu: an ordinary door (stored under either of the pair).
			if (Portal::Doors::PortalOff(a_ref->GetFormID()) || Portal::Doors::PortalOff(linked->GetFormID())) {
				return RE::BSContainer::ForEachResult::kContinue;
			}
			found.push_back({ a_ref, linked, linked->GetParentCell(), origin.GetDistance(a_ref->GetPosition()), Reach(origin, a_ref, linked.get()), Rank(origin, a_ref, linked.get()) });
			return RE::BSContainer::ForEachResult::kContinue;
		});
		{
			// Spaces, not doors: an inn's two doors load one room.
			const auto spaces = [&](float a_within) {
				std::vector<RE::FormID> ids;
				for (const auto& door : found) {
					const auto id = door.cell ? door.cell->GetFormID() : door.linked->GetFormID();
					if (door.distance <= a_within && std::ranges::find(ids, id) == ids.end()) {
						ids.push_back(id);
					}
				}
				return ids.size();
			};
			// Between the reach and the scan's margin beyond it, as it was: a door at the edge
			// doesn't change the reach, and with it what is loaded, back and forth.
			const auto few = std::max(kFewDoors, static_cast<std::size_t>(shownRoomsSetting));
			if (spaces(farReach) > few) {
				sparse = false;
			} else if (spaces(FLT_MAX) <= few) {
				sparse = true;
			}
			// Outdoors a kept room stands in for loading the shown one early, but only interiors are
			// kept: a city gate's worldspace was loaded at the near reach, its low-detail stand-in seen
			// through the open gate until then.
			const bool worldDoor = std::ranges::any_of(found, [&](const Found& a_door) {
				return a_door.distance <= farReach && (!a_door.cell || !a_door.cell->IsInteriorCell());
			});
			farActivate = sparse && (!outdoors || worldDoor) ? farReach : 0.0f;
			warmReach = sparse && outdoors ? farReach : kWarmDistance;
		}
		const Found* best = nullptr;
		for (const auto& door : found) {
			if (collectWarm && door.cell && door.cell->IsInteriorCell()) {
				// A room with two doors: which room is kept goes by the better rank of the two, but
				// the door it is shown through is the nearer one. Taken by rank as well, the door
				// changed as the player turned on the spot, to one out of reach, and the room's open
				// doorway in front of them went shut.
				const auto room = std::ranges::find(warmTargets, door.cell->GetFormID(), &WarmTarget::cell);
				if (room == warmTargets.end()) {
					warmTargets.push_back({ door.cell->GetFormID(), door.distance, door.rank, door.door->GetFormID(), door.linked->GetFormID() });
				} else {
					room->rank = std::min(room->rank, door.rank);
					if (door.distance < room->distance) {
						room->distance = door.distance;
						room->door = door.door->GetFormID();
						room->linked = door.linked->GetFormID();
					}
				}
			}
			if (door.reach <= ActivateRadius() && (!best || door.rank < best->rank)) {
				best = &door;
			}
		}
		std::ranges::sort(warmTargets, {}, &WarmTarget::rank);
		if (!best) {
			return std::nullopt;
		}
		auto* cell = best->cell;
		if (!cell) {
			// Loaded for the nearest door only: done for every door in range, every scan, it could
			// go to disk for cells nobody was walking towards.
			auto* world = best->linked->GetWorldspace();
			SEAMLESS_ASSERT(world);  // chosen above only with a worldspace when it has no cell
			const auto pos = best->linked->GetPosition();
			cell = world->LoadCell(static_cast<std::int16_t>(std::floor(pos.x / 4096.0f)), static_cast<std::int16_t>(std::floor(pos.y / 4096.0f)));
			if (!cell) {
				return std::nullopt;
			}
		}
		return Candidate{ best->door, best->linked->GetFormID(), cell, best->distance, best->rank };
	}

	// The scan above walks every reference within ActivateRadius; doors don't come and go that
	// fast, so it runs a few times a second and the result is looked up again in between.
	constexpr float kScanSeconds = 0.2f;
	float           scanTimer = 0.0f;
	struct ScannedDoor
	{
		RE::FormID door;
		RE::FormID linkedDoor;
		RE::FormID cell;
	};
	std::optional<ScannedDoor> scanned;
	RE::FormID                 scannedSpace = 0;  // SpaceOf the player's cell at the scan

	std::optional<Candidate> CandidateDoor(RE::PlayerCharacter* a_player, float a_delta)
	{
		// Scanned anew at once in another space: until then the last scan's rooms (warmTargets) are
		// behind the doors of the space walked out of, and a kept room would be taken for one of this
		// space's and merged beside through the other space's door.
		const auto space = SpaceOf(a_player->GetParentCell());
		if ((scanTimer -= a_delta) <= 0.0f || space != scannedSpace) {
			scanTimer = kScanSeconds;
			scannedSpace = space;
			const auto found = NearestPortalDoor(a_player);
			scanned = found ? std::optional(ScannedDoor{ found->door->GetFormID(), found->linkedDoor, found->cell->GetFormID() }) : std::nullopt;
			return found;
		}
		if (!scanned) {
			return std::nullopt;
		}
		// By ID: a door is a temporary reference of its cell and goes with it.
		auto* door = RE::TESForm::LookupByID<RE::TESObjectREFR>(scanned->door);
		auto* cell = RE::TESForm::LookupByID<RE::TESObjectCELL>(scanned->cell);
		if (!door || !door->Get3D() || !cell) {
			return std::nullopt;
		}
		auto*      linked = RE::TESForm::LookupByID<RE::TESObjectREFR>(scanned->linkedDoor);
		const auto origin = a_player->GetPosition();
		// A teleport between scans leaves the last scan's door far behind: attached, it was let go
		// at once as walked away from, and attached again, every frame until the next scan.
		if (Reach(origin, door, linked) > ActivateRadius()) {
			return std::nullopt;
		}
		return Candidate{ door, scanned->linkedDoor, cell, origin.GetDistance(door->GetPosition()), Rank(origin, door, linked) };
	}

	RE::TESObjectREFR* Lookup(RE::FormID a_id)
	{
		return RE::TESForm::LookupByID<RE::TESObjectREFR>(a_id);
	}

	void SetActive(std::optional<Portal::Manager::Active> a_active)
	{
		std::scoped_lock lock(activeLock);
		active = a_active;
	}

	std::optional<Portal::Manager::Active> GetActive()
	{
		std::scoped_lock lock(activeLock);
		return active;
	}

	// The source door stands open while its portal is shown: the player can walk into the doorway.
	Portal::Doors::OpenState openDoor;
	// A city gate's far gate (OpenDoor): the cells of both worldspaces share one Havok world, and
	// the other worldspace's gate, closed, stands a few units behind the player's own.
	Portal::Doors::OpenState openFarGate;
	float                    openDoorSwing = 0.0f;  // 0..1, how far the panel has swung open

	// The room's door is the one swung from both sides of a doorway: from outside as part of the
	// merged room, from inside as the portal's door. Walking through hands it from one to the
	// other; closing it and swinging it open again from scratch swept it through the view of a
	// player standing in the doorway. A door let go of is left open for a moment, and the next
	// opener of the same door takes it over where it is.
	//
	// Several at once: walking out, the room's door is let go of by the crossing, and the street
	// door the same frame by the merge taking over from the portal. With one slot the second
	// replaced the first, and the room's door, seen from the street, swung open again from shut
	// through the camera standing in the doorway.
	// Where a door's swing stands: its progress and direction (SwingStep). The two go together: the
	// progress means a different opening on the opening curve than on the shutting one, and a door
	// taken over half open with the shutting direction (the merge taking it from the portal, every
	// opener starting out "shutting") jumped back nearly shut and swung open a second time.
	struct SwingState
	{
		float amount = 0.0f;
		bool  opening = false;
	};

	struct LetGo
	{
		SwingState swing;
		float seconds = 0.0f;  // since it was let go of
	};
	std::unordered_map<RE::FormID, LetGo> letGo;

	void LetGoOf(RE::FormID a_door, float a_amount, bool a_opening)
	{
		letGo[a_door] = { { a_amount, a_opening }, 0.0f };
	}

	RE::TESObjectREFR* LinkedOf(RE::TESObjectREFR* a_door)
	{
		auto* teleport = a_door ? a_door->extraList.GetByType<RE::ExtraTeleport>() : nullptr;
		return teleport && teleport->teleportData ? teleport->teleportData->linkedDoor.get().get() : nullptr;
	}

	// Where to start a door's swing: where it was left, if it was just let go of. Or where its pair's
	// other door was left: a house door's pair shows the door on the player's side, so walking
	// through the doorway hands the swing from one door to the other, and the one walked away from
	// goes back shut (hidden in the doorway behind the one swung).
	SwingState TakeOver(RE::FormID a_door)
	{
		auto it = letGo.find(a_door);
		if (it == letGo.end()) {
			auto* linked = LinkedOf(Lookup(a_door));
			it = linked ? letGo.find(linked->GetFormID()) : letGo.end();
			if (it == letGo.end()) {
				return {};
			}
			Portal::Doors::Unswing(it->first);
		}
		const auto swing = it->second.swing;
		letGo.erase(it);
		return swing;
	}

	void ExpireLetGo(float a_delta)
	{
		for (auto it = letGo.begin(); it != letGo.end();) {
			if ((it->second.seconds += a_delta) > 3.0f) {
				Portal::Doors::Unswing(it->first);
				it = letGo.erase(it);
			} else {
				++it;
			}
		}
	}

	// Far enough past ReleaseRadius (fast travel on horseback), a door still swinging is let go
	// anyway. Past it, by reach (Reach), as ReleaseRadius is: a fixed distance stood inside a gate's
	// release reach and a sparse street's, and those were let go at once, swinging or not.
	constexpr float kForceReleaseBeyond = 1350.0f;
	bool            doorWanted = false;  // the portal's door swings towards open (else towards shut): Wanted
	bool            shuttingToRelease = false;  // the portal's door, to stay open, swings shut before its space is let go

	// How far open a_door is a_t of the way through its swing (0 .. 1), a_opening or shutting: its own
	// animation's (Doors::SwingAmount), as when the game opens it.
	float SwingEase(RE::TESObjectREFR* a_door, float a_t, bool a_opening)
	{
		return Portal::Doors::SwingAmount(a_door, a_t, a_opening);
	}

	// One step of a_door's swing progress towards a_wanted, its direction kept in a_opening. Turned
	// round half way, the progress is taken from where the other direction's animation is as far
	// open: kept as it was, the door jumped.
	float SwingStep(RE::TESObjectREFR* a_door, float a_t, bool& a_opening, bool a_wanted, float a_delta)
	{
		if (a_wanted != a_opening && a_t > 0.0f && a_t < 1.0f) {
			const float amount = SwingEase(a_door, a_t, a_opening);
			float       best = a_t, bestOff = FLT_MAX;
			for (int i = 0; i <= 200; ++i) {
				const float t = static_cast<float>(i) / 200.0f;
				if (const float off = std::abs(SwingEase(a_door, t, a_wanted) - amount); off < bestOff) {
					bestOff = off;
					best = t;
				}
			}
			a_t = best;
		}
		a_opening = a_wanted;
		const float step = a_delta / Portal::Doors::SwingSeconds(a_door, a_wanted);
		return std::clamp(a_t + (a_wanted ? step : -step), 0.0f, 1.0f);
	}

	// Door drive: the swing progress (SwingStep's a_t) at which a_door's opening animation stands
	// a_amount open. A driven door keeps its progress so, not the amount itself: let go, its own
	// swing took the amount for a progress and jumped (shutting from elsewhere along its animation).
	float DrivenProgress(RE::TESObjectREFR* a_door, float a_amount)
	{
		if (a_amount <= 0.0f || a_amount >= 1.0f) {
			return a_amount;
		}
		float best = a_amount, bestOff = FLT_MAX;
		for (int i = 1; i < 200; ++i) {
			const float t = static_cast<float>(i) / 200.0f;
			if (const float off = std::abs(SwingEase(a_door, t, true) - a_amount); off < bestOff) {
				bestOff = off;
				best = t;
			}
		}
		return best;
	}

	bool openDoorOpening = false;  // the direction of openDoorSwing (SwingStep)

	// A door outdoors, also one whose exterior cell isn't loaded (a persistent door, a game loaded
	// indoors).
	bool Outdoors(RE::TESObjectREFR* a_door)
	{
		auto* cell = a_door ? a_door->GetParentCell() : nullptr;
		return cell ? !cell->IsInteriorCell() : a_door && a_door->GetWorldspace();
	}

	// Of a pair's two doors, the one in the space the pair opens into (Doors::SwingingDoor).
	RE::FormID SwingingDoorOf(RE::TESObjectREFR* a_source, RE::TESObjectREFR* a_linked)
	{
		return Portal::Doors::SwingingDoor(a_source->GetFormID(), Outdoors(a_source), a_linked->GetFormID(), Outdoors(a_linked));
	}

	// The pair opens into the space behind a_source, away from whoever stands at it.
	bool OpensAway(RE::TESObjectREFR* a_source, RE::TESObjectREFR* a_linked)
	{
		return SwingingDoorOf(a_source, a_linked) == a_linked->GetFormID();
	}

	// ---- what opens a door -------------------------------------------------------------------
	// A door doesn't open as the player comes near. It opens when someone uses it (DoorUse: the
	// player, an NPC reaching for it) and shuts a few seconds after; it stands open for good when
	// it is a city gate, set to stand open always (never seen open, its doorway shows the plain
	// colour until the space behind is there), or every door is to (the global force).
	// Forced shut, only a use opens it.

	// A city gate: outdoors on both sides.
	bool Gate(RE::TESObjectREFR* a_door, RE::TESObjectREFR* a_linked)
	{
		return Outdoors(a_door) && Outdoors(a_linked);
	}

	bool MergePending();

	// The space behind the door is drawn in its doorway (merged, the portal ready, or a room beside),
	// not a stand-in's picture.
	bool SpaceShown(RE::FormID a_door)
	{
		const auto portal = GetActive();
		return (portal && portal->sourceDoor == a_door && (remote.merged || (Portal::Manager::ReadyPortal() && !MergePending()))) || BesideDoor(a_door);
	}

	// A door out of a building (a_door indoors, its pair outdoors) shows the street only live, never
	// a picture of it: the street's pictures, taken from inside and drawn with their depth, broke up
	// into streaks seen from beside the doorway, and drawn flat they looked nothing like the street.
	// So such a door opens from inside only once its street is shown (StandsOpen), and has no
	// stand-in.
	bool StreetShownLive(RE::TESObjectREFR* a_door, bool a_linkedOutdoors)
	{
		return !Outdoors(a_door) && a_linkedOutdoors;
	}

	// The pair stands open whoever uses it (it can't be shut), and already before the space behind
	// it is there: it is never seen shut, so never seen opening either. a_door: the one in the
	// player's space; its linked door needn't be loaded.
	// Either door of the pair is locked. Such a pair is a portal only where the player gets through
	// all the same (LockedForPlayer), and opens only when they use it: standing open by itself, a
	// locked house's door was open from inside and shut from the street.
	// Door drive (DoorDriveApi.h): a companion plugin pushes the player's doors open and shut. The
	// player's use of a seamless door does nothing then, and a house door set to stand open always
	// doesn't: it is pushed like any other (snapped open, it fought the companion's push).
	bool doorDriver = false;

	bool PairLocked(RE::TESObjectREFR* a_door, RE::FormID a_linked)
	{
		auto* linked = Lookup(a_linked);
		return a_door->IsLocked() || (linked && linked->IsLocked());
	}

	bool OpenFromAfar(RE::TESObjectREFR* a_door, RE::FormID a_linked, bool a_linkedOutdoors)
	{
		using Portal::DoorUse::Force;
		switch (Portal::DoorUse::GetForce()) {
		case Force::kAllOpen:
			return true;
		case Force::kAllShut:
			return false;
		case Force::kNone:
			break;
		}
		if (PairLocked(a_door, a_linked)) {
			return false;
		}
		const bool outdoors = Outdoors(a_door);
		const auto key = Portal::Doors::CorrectionDoor(a_door->GetFormID(), outdoors, a_linked, a_linkedOutdoors);
		return (outdoors && a_linkedOutdoors) ||
		       (!doorDriver && !StreetShownLive(a_door, a_linkedOutdoors) && Portal::Doors::AlwaysOpen(key));
	}

	bool OpenFromAfar(RE::TESObjectREFR* a_door, RE::TESObjectREFR* a_linked)
	{
		return OpenFromAfar(a_door, a_linked->GetFormID(), Outdoors(a_linked));
	}

	// The pair stands open whoever uses it (it can't be shut): from afar, or set to stand open always
	// and its space shown. A door out of a building has no stand-in (StreetShownLive), so it is seen
	// shut until its street comes and swings open then (OpenFromAfar's are shown open at once).
	bool StandsOpen(RE::TESObjectREFR* a_door, RE::FormID a_linked, bool a_linkedOutdoors)
	{
		if (OpenFromAfar(a_door, a_linked, a_linkedOutdoors)) {
			return true;
		}
		const bool outdoors = Outdoors(a_door);
		const auto key = Portal::Doors::CorrectionDoor(a_door->GetFormID(), outdoors, a_linked, a_linkedOutdoors);
		return Portal::DoorUse::GetForce() == Portal::DoorUse::Force::kNone && !PairLocked(a_door, a_linked) && !doorDriver && Portal::Doors::AlwaysOpen(key) && SpaceShown(a_door->GetFormID());
	}

	bool StandsOpen(RE::TESObjectREFR* a_door, RE::TESObjectREFR* a_linked)
	{
		return StandsOpen(a_door, a_linked->GetFormID(), Outdoors(a_linked));
	}

	// ---- door drive (DoorDriveApi.h) ----------------------------------------------------------
	// A companion plugin pushes the pair at the player open and shut itself: how far open, and
	// (Doors::LatchSwing) the space it opens into. One pair at a time: the player's.
	struct Drive
	{
		RE::FormID a = 0, b = 0;
		float      amount = 0.0f;
		bool       on = false;
	};
	Drive drive;

	std::optional<float> DrivenAmount(RE::FormID a_door, RE::FormID a_linked)
	{
		if (drive.on && ((drive.a == a_door && drive.b == a_linked) || (drive.a == a_linked && drive.b == a_door))) {
			return drive.amount;
		}
		return std::nullopt;
	}

	// The door last swung for the portal (OpenDoor or the primary merged room) and how far.
	struct ShownSwing
	{
		RE::FormID door = 0;
		float      amount = 0.0f;
	};
	ShownSwing shownSwing;

	// The pair's doors are to be open now.
	bool Wanted(RE::TESObjectREFR* a_door, RE::FormID a_linked, bool a_linkedOutdoors)
	{
		return StandsOpen(a_door, a_linked, a_linkedOutdoors) || Portal::DoorUse::Used(a_door->GetFormID()) || Portal::DoorUse::Used(a_linked) ||
		       DrivenAmount(a_door->GetFormID(), a_linked).value_or(0.0f) > 0.0f;
	}

	bool Wanted(RE::TESObjectREFR* a_door, RE::TESObjectREFR* a_linked)
	{
		return Wanted(a_door, a_linked->GetFormID(), Outdoors(a_linked));
	}

	RE::FormID openDoorSwung = 0;  // the door OpenDoor swings: the source, or the linked door seen through it
	// Its leaves, not masked at the doorway (IsUnmaskedShape, UpdateGateMask). Main thread only.
	std::vector<const RE::BSGeometry*> openDoorShapes;

	SwingState TakeOverDoor(RE::FormID a_door);

	void OpenDoor(RE::TESObjectREFR* a_door, const RE::NiPoint3& a_inward, float a_delta)
	{
		if (!a_door) {
			return;
		}
		// The player's side's door swings, off the portal image on its face (with the panel left in
		// place, the two fought over the same pixels), into the space the pair opens into: behind
		// the doorway, the portal's picture drawn behind its leaves (SwungAwayPlane). The far door
		// swung in the picture instead was a different door from the one standing shut there a
		// moment before, cut off at the door plane.
		// A city gate swings the gate in the space it opens into (Doors::SwingingDoor), the far one
		// in the portal's picture: the two gates stand apart, at two sizes (Whiterun's), and always
		// stand open; its leaves were hidden once, and the gateway stood empty.
		auto*      here = a_door->GetParentCell();
		const auto portal = GetActive();
		const bool gate = here && !here->IsInteriorCell() && portal && portal->cell && !portal->cell->IsInteriorCell();
		auto*      linked = portal ? Lookup(portal->linkedDoor) : nullptr;
		if (portal) {
			Portal::Doors::MatchHinges(*portal);  // both sides' doors hinge on one jamb
		}
		const bool farSwings = gate && linked && OpensAway(a_door, linked);
		auto*      swungDoor = farSwings ? linked : a_door;
		const auto swung = swungDoor->GetFormID();
		if (openDoor.door != a_door->GetFormID() || openDoorSwung != swung) {
			Portal::Doors::Unswing(openDoor.door);
			Portal::Doors::Unswing(openDoorSwung);
			const auto taken = TakeOverDoor(swung);
			openDoorSwing = taken.amount;
			openDoorOpening = taken.opening;
			openDoorSwung = swung;
		}
		letGo.erase(swung);  // held again: not to be put back shut when the let-go expires
		// Only from shut: the picture that makes a door open from afar is taken while it swings open
		// the first time, and snapped open then it jumped.
		const bool wasShut = openDoorSwing <= 0.0f;
		// Timed by the door that swings; the space behind, holding it, may still be loading.
		auto* timed = swungDoor->Get3D() ? swungDoor : a_door;
		openDoorSwing = SwingStep(timed, openDoorSwing, openDoorOpening, doorWanted, a_delta);
		if (doorWanted && wasShut && linked && OpenFromAfar(a_door, linked)) {
			openDoorSwing = 1.0f;  // stands open: never seen opening
		}
		const auto driven = linked ? DrivenAmount(a_door->GetFormID(), linked->GetFormID()) : std::nullopt;
		if (driven) {
			openDoorSwing = DrivenProgress(timed, *driven);
			openDoorOpening = true;
		} else if (linked && openDoorSwing <= 0.0f) {
			Portal::Doors::LatchSwing(a_door->GetFormID(), linked->GetFormID(), 0);  // let go and shut: its own way again
		}
		const float swingAmount = driven ? *driven : SwingEase(timed, openDoorSwing, openDoorOpening);
		shownSwing = { a_door->GetFormID(), openDoorSwing <= 0.0f ? 0.0f : swingAmount };
		openDoorShapes.clear();
		if (openDoorSwing <= 0.0f) {
			// Swung shut: an ordinary door again, solid, a gate shown. The portal isn't drawn on
			// it any more (DoorwayOpen); its quad lies on the panel's face.
			Portal::Doors::Unswing(a_door->GetFormID());
			Portal::Doors::Unswing(openDoorSwung);
			Portal::Doors::Close(openDoor);
			Portal::Doors::Close(openFarGate);
			remote.RestorePassage();
			return;
		}
		const auto settings = linked ? Portal::Doors::CorrectionDoor(a_door, linked)->GetFormID() : a_door->GetFormID();
		const bool hide = farSwings;
		if (openDoor.door == a_door->GetFormID() && openDoor.hidden != hide) {
			Portal::Doors::Unswing(openDoor.door);
		}
		Portal::Doors::Open(a_door, openDoor, hide, gate);
		// Walking out of Whiterun the player stood on its housing, 25 units short of the doorway,
		// once the view out was there, and wasn't carried through. The far gate is drawn by the
		// portal pass: swung open when it is the one that swings, else hidden.
		if (gate && linked) {
			Portal::Doors::Open(linked, openFarGate, !farSwings, true);
			if (const auto mapping = Portal::Doors::TryCompute(*portal)) {
				remote.ClearPassage(mapping->sourceCenter, mapping->inward, mapping->halfWidth, mapping->halfHeight);
			}
		} else {
			Portal::Doors::Close(openFarGate);
			remote.RestorePassage();
		}
		if (farSwings) {
			// Into the space behind, in its own coordinates (the portal pass draws it where it is).
			if (const auto mapping = Portal::Doors::TryCompute(*portal)) {
				Portal::Doors::Swing(linked, mapping->toLinked.rotate * mapping->inward, swingAmount, settings);
			}
		} else if (!hide) {
			const bool away = !gate && linked && OpensAway(a_door, linked);
			const auto into = away ? a_inward : a_inward * -1.0f;
			Portal::Doors::Swing(a_door, RE::NiPoint3{ into.x, into.y, 0.0f }, swingAmount, settings);
			Portal::Doors::LeafShapes(a_door, openDoorShapes);
		} else {
			Portal::Doors::Unswing(a_door->GetFormID());
		}
	}

	void CloseDoor()
	{
		if (openDoor.door) {
			LetGoOf(openDoorSwung ? openDoorSwung : openDoor.door, openDoorSwing, openDoorOpening);
		}
		openDoorSwing = 0.0f;
		openDoorSwung = 0;
		openDoorShapes.clear();
		Portal::Doors::Close(openDoor);
		Portal::Doors::Close(openFarGate);
		remote.RestorePassage();
	}

	bool MergeSupported()
	{
		return mergeEnabled && ::Render::Backend::CanMerge();
	}

	// Merging puts an interior into the exterior's scene. The other way round (the street, its land
	// and the distant LOD put into an interior's scene) is the mergeOutdoors prototype: indoors the
	// LOD stays loaded, only hidden, and the sky's dome stays in the scene (bridge outdoors_probe).
	// Between two interiors the room behind the door hangs in the player's interior (mergeInteriors).
	bool Mergeable(const RE::TESObjectCELL* a_here, const RE::TESObjectCELL* a_behindDoor)
	{
		if (!MergeSupported() || !a_here || !a_behindDoor) {
			return false;
		}
		const bool hereInside = a_here->IsInteriorCell(), behindInside = a_behindDoor->IsInteriorCell();
		return (!hereInside && behindInside) || (mergeOutdoors && hereInside && !behindInside) || (mergeInteriors && hereInside && behindInside);
	}

	// The portal's room is to be merged and isn't yet (its picture still being taken, or the player
	// not near enough): its doorway keeps its stand-in, and the portal pass draws only the capture
	// camera's picture. Shown meanwhile, the portal pass's room was flat and far brighter than merged
	// (Dragonsreach for the 3 s its picture was waited for), then changed at the merge. The
	// street seen from inside has no stand-in and keeps the portal pass.
	bool MergePending()
	{
		const auto portal = GetActive();
		auto*      here = RE::PlayerCharacter::GetSingleton()->GetParentCell();
		return portal && !remote.merged && portal->cell->IsInteriorCell() && Mergeable(here, portal->cell);
	}

	// A room merged into an interior: both spaces are interiors.
	bool MergedIndoors()
	{
		auto* here = RE::PlayerCharacter::GetSingleton()->GetParentCell();
		return remote.merged && remote.Cell() && remote.Cell()->IsInteriorCell() && here && here->IsInteriorCell();
	}

	// The street merged into the interior the player is in (mergeOutdoors), as opposed to a room
	// merged into the street.
	bool MergedOutdoors()
	{
		return remote.merged && remote.Cell() && !remote.Cell()->IsInteriorCell();
	}

	// A door into a room has its doorway picture taken with a camera of its own
	// (Portal::Snapshot::CaptureCamera), which only the portal pass can draw with: merged, the room
	// is drawn with the world, and it is merged as soon as it has loaded. Once per door (the
	// picture is kept), the merge waits for it: a moment for the room's late lights, then the
	// frames it takes. Merged anyway if it doesn't come.
	struct PictureWait
	{
		RE::FormID                                           door = 0;
		std::optional<std::chrono::steady_clock::time_point> since;
		bool                                                 gaveUp = false;
	};
	PictureWait    pictureWait;
	RE::FormID     pictureWanted = 0;  // of the render, this frame
	constexpr auto kPictureLightsSettle = std::chrono::milliseconds(300);
	// A big room takes a few dozen capture frames to measure its lights for (LightOcclusion).
	constexpr auto kPictureGiveUp = std::chrono::milliseconds(3000);

	// a_mergeable: the room would be merged now.
	bool WaitForPicture(const Portal::Manager::Active& a_portal, bool a_mergeable)
	{
		pictureWanted = 0;
		if (pictureWait.door != a_portal.sourceDoor) {
			pictureWait = { a_portal.sourceDoor };
		}
		// Also from another interior: taken from the merged room's main view instead, a picture had
		// its people in it.
		if (!a_mergeable || !a_portal.cell->IsInteriorCell()) {
			pictureWait.since.reset();
			return false;
		}
		auto* door = Lookup(a_portal.sourceDoor);
		if (pictureWait.gaveUp ||
			!Portal::Snapshot::CameraPictureWanted(a_portal.sourceDoor, Portal::Doors::Quad(door, RE::PlayerCharacter::GetSingleton()->GetPosition(), true))) {
			return false;
		}
		const auto now = std::chrono::steady_clock::now();
		if (!pictureWait.since) {
			pictureWait.since = now;
		}
		if (now - *pictureWait.since >= kPictureGiveUp) {
			pictureWait.gaveUp = true;
			logger::warn("portal: no doorway picture for door {:08X} from the capture camera; merged without", a_portal.sourceDoor);
			return false;
		}
		if (now - *pictureWait.since >= kPictureLightsSettle) {
			pictureWanted = a_portal.sourceDoor;
		}
		return true;
	}

	// ---- the doorway before the space behind it is there ------------------------------------
	// A door used to stay shut until the space behind it had loaded: on a slow computer, walked up
	// to and stood at, shut. A door that is to open (Wanted) now swings open whatever the load, and
	// its doorway shows a blurred picture of what was last seen through it (DoorwaySnapshot), or a
	// plain colour, until the real space takes over and the picture fades out. The door's collision
	// stays: there is nothing to walk into yet. A city gate shows its picture too (StandInSwinging).
	struct DoorwayStandIn
	{
		RE::FormID               linked = 0;
		RE::FormID               swinging = 0;        // of the pair, the one swung open (Doors::SwingingDoor)
		bool                     outdoors = false;    // the space behind is outdoors
		bool                     gate = false;        // outdoors on both sides
		bool                     picture = true;      // its doorway shows the picture (a gate only if set to)
		bool                     handedOver = false;  // the real space took the door over; the picture fades
		float                    swing = 0.0f;        // 0..1
		bool                     opening = false;     // the swing's direction (SwingStep)
		float                    fade = 1.0f;         // the picture's, once handed over
		// The door the player just came out of: its picture is of the space they were standing in a
		// moment ago, and that space fading in over it read as a delay, not as a door opening.
		// Handed over, the picture goes at once.
		bool                     cameThrough = false;
		// Through the door, away from the player, in the door's own cell's coordinates: that cell's 3D
		// moves when it is merged into another space or handed back. Kept as drawn, the street's doors
		// seen from inside Belethor's swung into their buildings once the player walked out (the
		// Bannered Mare's out of sight until its own portal took it over).
		RE::NiPoint3             inwardInCell;
		Portal::Doors::OpenState open;  // solid: the collision stays
	};
	std::unordered_map<RE::FormID, DoorwayStandIn> standIns;  // by the door in the player's space

	// a_room, just merged behind a_door or shown there again, waits parked behind the picture in its
	// doorway (kRevealFrames). With no picture there (the door just come through) nothing would hide
	// the wait: it is drawn at once.
	void Reveal(MergedRoom& a_room, Portal::RemoteCell& a_space, RE::FormID a_door)
	{
		const auto it = standIns.find(a_door);
		const bool picture = it != standIns.end() && !it->second.cameThrough;
		a_room.revealIn = picture ? kRevealFrames : 0;
		a_space.SetParked(picture);
	}

	// The room behind a_door is still parked behind its picture (Reveal): the picture stays opaque.
	bool Revealing(RE::FormID a_door)
	{
		if (const auto portal = GetActive(); portal && portal->sourceDoor == a_door && remote.merged) {
			return primaryRoom->revealIn > 0;
		}
		const auto beside = std::ranges::find(besideRooms, a_door, &BesideRoom::sourceDoor);
		return beside != besideRooms.end() && beside->state->revealIn > 0;
	}

	constexpr float                                kStandInFadeSeconds = 0.4f;

	// The doors that may stand open, found a few times a second: the references around the player
	// within kStandInReach, the doors set to stand open always and those used, wherever they are.
	struct StandInDoor
	{
		RE::FormID door;
		RE::FormID linked;
		bool       outdoors;  // the space behind is outdoors
	};
	std::vector<StandInDoor> standInDoors;
	float                    standInScanTimer = 0.0f;
	constexpr float          kStandInScanSeconds = 0.5f;
	// As far as a city's gate can be seen from inside it (Whiterun's from its market, Solitude's
	// down its main street), or the doors of a street forced open.
	constexpr float          kStandInReach = 6000.0f;
	// The player's cell standInDoors was found from. Walked through a door, the list from the space
	// left still held the door just used, its far side now the player's own room: until the next
	// scan it got a stand-in, and walked through backwards, the doorway showed the space the player
	// stood in (the room's picture looking out of it, the street's looking into it).
	RE::TESObjectCELL*       standInScanCell = nullptr;
	// The space merged into the player's when standInDoors was found (InView). Walked into a shop,
	// the scan at the cell change ran before the street was merged into it: the street's doors
	// that stand open (the Bannered Mare's) were seen shut until the next scan, half a second on.
	RE::TESObjectCELL*       standInScanMerged = nullptr;

	// The side a stand-in's door swings away from (a_viewer's), in the player's space: Swing reads
	// it against the door as drawn, which for a door of the merged space isn't where its own cell
	// puts it.
	RE::NiPoint3 AwayFrom(RE::TESObjectREFR* a_door, const RE::NiPoint3& a_viewer)
	{
		const auto c = Portal::Doors::ShownQuad(a_door, a_viewer);
		auto       normal = (c[1] - c[0]).Cross(c[2] - c[0]);
		normal.z = 0.0f;
		normal.Unitize();
		return normal.Dot(Portal::Doors::ShownCenter(a_door) - a_viewer) >= 0.0f ? normal : normal * -1.0f;
	}

	// How far behind a_gate (along a_inward) its far gate stands. By the references' origins: the
	// far gate's 3D isn't loaded yet. Both gates are placed the same way about their meshes, so
	// their origins stand apart as their doorways do.
	float GateDepth(RE::TESObjectREFR* a_gate, RE::FormID a_farGate, const RE::NiPoint3& a_inward)
	{
		return (Lookup(a_farGate)->GetPosition() - a_gate->GetPosition()).Dot(a_inward);
	}
	// Gates this close are one gateway seen from either side (Whiterun's, 20 units apart, one mesh
	// at two sizes). Solitude's stand 370 apart, the player's worldspace walling the passage up
	// between them.
	constexpr float kGatesApart = 150.0f;

	// Which of the pair a stand-in swings: its own door, as the portal does (swung into its picture,
	// the leaves pass behind it: unmasked, the picture can't be put behind them, KNOWN-ISSUES). A
	// gate with a picture: the one the portal would (Doors::SwingingDoor), the picture showing the far
	// one swung; without one, its own, or the gateway stood empty.
	// Through a city gate the player's own worldspace shows its low-detail copy of the city: drawn
	// in 3D, it sits right from any distance and angle, under the real sky and light. A picture
	// (one taken from 1000 units out, reprojected with its depth) smeared the gatehouse's walls
	// from close by and never looked like the street behind. Where that worldspace walls the
	// passage up (Solitude's gatehouse), the gate mask takes the wall away (StandInGatePassage). A
	// gate set to (Doors::PictureFromAfar) shows its picture, or the plain colour until it has one.
	RE::FormID StandInSwinging(RE::TESObjectREFR* a_door, DoorwayStandIn& a_standIn)
	{
		const auto id = a_door->GetFormID();
		const auto key = Portal::Doors::CorrectionDoor(id, Outdoors(a_door), a_standIn.linked, a_standIn.outdoors);
		a_standIn.picture = !a_standIn.gate || Portal::Doors::PictureFromAfar(key);
		return a_standIn.gate && a_standIn.picture ? Portal::Doors::SwingingDoor(id, Outdoors(a_door), a_standIn.linked, a_standIn.outdoors) : id;
	}

	// Shut again, the stand-in's door and, when the far door is the one swung, that one too: taken
	// over from a let-go (TakeOver), nothing else puts it back, and its cell's 3D, reused, showed
	// it standing open.
	void UnswingStandIn(RE::FormID a_door, const DoorwayStandIn& a_standIn)
	{
		Portal::Doors::Unswing(a_door);
		if (a_standIn.swinging && a_standIn.swinging != a_door && a_standIn.swinging != openDoorSwung) {
			Portal::Doors::Unswing(a_standIn.swinging);
		}
	}

	void DropStandIns()
	{
		for (auto& [door, standIn] : standIns) {
			if (!standIn.handedOver) {
				UnswingStandIn(door, standIn);
			}
			Portal::Doors::Close(standIn.open);
		}
		standIns.clear();
	}

	// In the space the player is in: their cell, or outdoors any cell of the same worldspace (the
	// cells around are walked between without a door, so their doors are as near as the cell's own).
	bool InPlayerSpace(RE::TESObjectREFR* a_door, RE::TESObjectCELL* a_here)
	{
		auto* cell = a_door ? a_door->GetParentCell() : nullptr;
		return cell && (cell == a_here || (!cell->IsInteriorCell() && !a_here->IsInteriorCell() && cell->GetRuntimeData().worldSpace == a_here->GetRuntimeData().worldSpace));
	}

	// In the player's space, or in the space merged into it (seen through a door): there a door set
	// to stand open always was drawn shut, the street seen from inside a shop showing the inn
	// across it with its door closed.
	bool InView(RE::TESObjectREFR* a_door, RE::TESObjectCELL* a_here)
	{
		return InPlayerSpace(a_door, a_here) || (remote.merged && a_door && std::ranges::find(remote.Cells(), a_door->GetParentCell()) != remote.Cells().end());
	}

	void ScanStandInDoors(RE::PlayerCharacter* a_player, RE::TESObjectCELL* a_here)
	{
		standInDoors.clear();
		const auto add = [&](RE::TESObjectREFR* a_door) {
			const auto linked = PortalLink(a_door, a_here);
			// A door out of a building shows the street only live (StreetShownLive).
			if (!linked || StreetShownLive(a_door, Outdoors(linked.get())) || Portal::Doors::PortalOff(a_door->GetFormID()) || Portal::Doors::PortalOff(linked->GetFormID()) ||
				std::ranges::any_of(standInDoors, [&](const StandInDoor& a_known) { return a_known.door == a_door->GetFormID(); })) {
				return;
			}
			standInDoors.push_back({ a_door->GetFormID(), linked->GetFormID(), Outdoors(linked.get()) });
		};
		RE::TES::GetSingleton()->ForEachReferenceInRange(a_player, kStandInReach, [&](RE::TESObjectREFR* a_ref) {
			add(a_ref);
			return RE::BSContainer::ForEachResult::kContinue;
		});
		// Stored under one door of the pair: either may be the one in the player's space.
		auto doors = Portal::Doors::AlwaysOpenDoors();
		std::ranges::copy(Portal::DoorUse::UsedDoors(), std::back_inserter(doors));
		for (const auto id : doors) {
			auto* door = Lookup(id);
			for (auto* candidate : { door, LinkedOf(door) }) {
				if (InView(candidate, a_here) && candidate->Get3D()) {
					add(candidate);
				}
			}
		}
	}

	void UpdateStandIns(RE::PlayerCharacter* a_player, RE::TESObjectCELL* a_here, float a_delta)
	{
		auto* merged = remote.merged ? remote.Cell() : nullptr;
		if ((standInScanTimer -= a_delta) <= 0.0f || a_here != standInScanCell || merged != standInScanMerged) {
			standInScanTimer = kStandInScanSeconds;
			standInScanCell = a_here;
			standInScanMerged = merged;
			ScanStandInDoors(a_player, a_here);
		}
		const auto real = SpaceShown;
		const auto origin = a_player->GetPosition();
		for (const auto& candidate : standInDoors) {
			auto* door = Lookup(candidate.door);
			// Not a door the portal holds open itself (swinging shut after its space was let go).
			if (standIns.contains(candidate.door) || !door || !door->Get3D() || real(candidate.door) || (openDoor.door == candidate.door && openDoorSwing > 0.0f) ||
				!Wanted(door, candidate.linked, candidate.outdoors)) {
				continue;
			}
			auto& standIn = standIns[candidate.door];
			standIn.linked = candidate.linked;
			standIn.outdoors = candidate.outdoors;
			standIn.gate = candidate.outdoors && Outdoors(door);
			standIn.cameThrough = Portal::Travel::ArrivalDoor() == candidate.door;
			standIn.swinging = StandInSwinging(door, standIn);
			const auto taken = TakeOver(standIn.swinging);
			standIn.swing = taken.amount;
			standIn.opening = taken.opening;
			if (StandsOpen(door, candidate.linked, candidate.outdoors)) {
				standIn.swing = 1.0f;  // stands open: never seen opening
			}
			standIn.inwardInCell = Portal::Doors::ToShown(door).rotate.Transpose() * AwayFrom(door, origin);
		}
		for (auto it = standIns.begin(); it != standIns.end();) {
			const auto id = it->first;
			auto&      standIn = it->second;
			auto*      door = Lookup(id);
			if (standIn.handedOver) {
				const bool portalHolds = openDoor.door == id && openDoorSwing > 0.0f;
				if (!real(id) && !portalHolds) {
					// The real space went while the picture was fading (the portal let go): the stand-in
					// holds the door again, from where the portal left it. Erased instead, the door had
					// no opener until the next frame made a new one: the box behind its panel and a
					// hidden near door back for a frame.
					standIn.handedOver = false;
					standIn.fade = 1.0f;
					const auto taken = TakeOver(standIn.swinging);
					standIn.swing = taken.amount;
					standIn.opening = taken.opening;
				} else if (Revealing(id)) {
					// Held as it is until the room's own picture has faded out over it.
					++it;
					continue;
				} else {
					standIn.fade -= a_delta / kStandInFadeSeconds;
					if (standIn.fade <= 0.0f || !real(id)) {
						Portal::Doors::Close(standIn.open);
						it = standIns.erase(it);
					} else {
						++it;
					}
					continue;
				}
			}
			if (!door || !door->Get3D() || !InView(door, a_here)) {
				UnswingStandIn(id, standIn);
				Portal::Doors::Close(standIn.open);
				it = standIns.erase(it);
				continue;
			}
			if (real(id)) {
				// The real space is there: whoever opens the door for it now takes it over where the
				// stand-in left it (the merged room's own door, standing in the same place, among them).
				LetGoOf(standIn.swinging, standIn.swing, standIn.opening);
				standIn.handedOver = true;
				standIn.fade = standIn.cameThrough ? 0.0f : 1.0f;
				++it;
				continue;
			}
			standIn.swing = SwingStep(door, standIn.swing, standIn.opening, Wanted(door, standIn.linked, standIn.outdoors), a_delta);
			if (StandsOpen(door, standIn.linked, standIn.outdoors)) {
				standIn.swing = 1.0f;
			}
			if (standIn.swing <= 0.0f) {
				UnswingStandIn(id, standIn);
				Portal::Doors::Close(standIn.open);
				it = standIns.erase(it);
				continue;
			}
			// The menu may have turned it round meanwhile.
			standIn.swinging = StandInSwinging(door, standIn);
			const bool farSwings = standIn.swinging != id;
			Portal::Doors::Open(door, standIn.open, farSwings, false, true);
			if (farSwings) {
				// Its door is the one behind, not there yet: this one is hidden, and the picture shows
				// the doorway open (the far door swung in it, if it was taken while that stood open).
				Portal::Doors::Unswing(id);
			} else {
				auto*      linked = Lookup(standIn.linked);
				const auto settings = linked ? Portal::Doors::CorrectionDoor(door, linked)->GetFormID() : id;
				// Into the space the pair opens into, as the portal swings it. A gate without a picture
				// swings its own leaves where the portal swings the far gate's: into the space behind.
				// Swung towards the player instead, the leaves jumped from one side of the gateway to
				// the other when the portal took the gate over. Not where the gates stand apart: there
				// its leaves would swing into the masked passage.
				const bool opensAway = Portal::Doors::SwingingDoor(id, Outdoors(door), standIn.linked, standIn.outdoors) == standIn.linked;
				const bool intoFar = opensAway && (!standIn.gate || GateDepth(door, standIn.linked, AwayFrom(door, origin)) <= kGatesApart);
				const auto away = Portal::Doors::ToShown(door).rotate * standIn.inwardInCell;
				Portal::Doors::Swing(door, intoFar ? away : away * -1.0f, SwingEase(door, standIn.swing, standIn.opening), settings);
			}
			++it;
		}
	}

	// The amount to start swinging a door at for the space behind it: where a stand-in holds it, or
	// where it was let go of. The space becomes ready in the middle of a frame (RemoteCell::Update),
	// after the stand-ins were updated: the portal's door handling took the door that frame, before
	// the stand-in had let go of it, and swung it open again from shut.
	SwingState TakeOverDoor(RE::FormID a_door)
	{
		for (auto& [id, standIn] : standIns) {
			if (!standIn.handedOver && standIn.swinging == a_door) {
				standIn.handedOver = true;
				standIn.fade = standIn.cameThrough ? 0.0f : 1.0f;
				letGo.erase(a_door);
				return { standIn.swing, standIn.opening };
			}
		}
		return TakeOver(a_door);
	}

	// The street's distant land, objects and trees (BGSTerrainManager's nodes under "LODRoot"),
	// shown in the interior and moved with the street.
	struct MergedLOD
	{
		RE::NiPointer<RE::NiNode>                                   root;
		RE::NiPointer<RE::NiNode>                                   parent;  // its own (the world scene)
		RE::NiTransform                                             local;
		std::vector<std::pair<RE::NiPointer<RE::NiAVObject>, bool>> culled;
		// The persistent references' nodes (RemoteCell::AdoptPersistent) moved and hung in with the
		// street, and where they were.
		struct Moved
		{
			RE::NiPointer<RE::NiAVObject> node;
			RE::NiPointer<RE::NiNode>     parent;
			RE::NiTransform               local;
		};
		std::vector<Moved>        persistent;
		RE::NiTransform           toSource;
		RE::NiPointer<RE::NiNode> branch;  // the interior's, where the street hangs (null: under the world scene)
		Portal::MovedBounds       bounds;  // of the LOD root (the engine's outdoor cells with it) and the persistent nodes
	};
	std::optional<MergedLOD> mergedLOD;

	// Hangs a_object into the interior's branch where it is drawn now.
	void HangInto(RE::NiNode* a_branch, RE::NiAVObject* a_object)
	{
		RE::NiPointer<RE::NiAVObject> keep(a_object);
		const auto                    world = a_object->world;
		if (a_object->parent) {
			a_object->parent->DetachChild(a_object);
		}
		a_branch->AttachChild(a_object, true);
		a_object->local = a_branch->world.Invert() * world;
		Portal::UpdateMoved(a_object);
	}

	// A town's houses, porches and paving are persistent references: their 3D hangs in a node of
	// the worldspace's persistent cell, not in the cells merged with the street, and moved with
	// none of them. Walked out and back in (the engine's grid had them, and took them off when
	// the player went inside), Belethor's porch and the market's paving were missing from the view
	// out, the bare land showing in their place. Nodes adopted later are taken on here as well.
	void MergePersistent()
	{
		if (!mergedLOD) {
			return;
		}
		int taken = 0;
		for (auto& node : remote.borrowedPersistent) {
			const bool known = std::ranges::any_of(mergedLOD->persistent, [&](const MergedLOD::Moved& a_moved) { return a_moved.node == node; });
			// Only while it still hangs where AdoptPersistent put it. 3D we loaded (PersistentIn) can
			// be hung into its cell by the engine afterwards (a mod's persistent references placed in
			// the street's cell): it moves with the cell, and moved here as well it stood the move's
			// distance beyond, out of sight (Markarth's mines: barrels, crates, pipes, scaffolding).
			if (known || node->parent != remote.Scene()) {
				continue;
			}
			mergedLOD->persistent.push_back({ node, RE::NiPointer<RE::NiNode>(node->parent), node->local });
			mergedLOD->bounds.Capture(node.get());
			mergedLOD->bounds.UnfixBeforeMove(node.get());
			node->local = mergedLOD->toSource * node->local;
			// HangInto keeps the node where it is drawn now: not updated, that was still the street's
			// place, and the moved ground and rocks stood there, out of the doorway's view.
			Portal::UpdateMoved(node.get());
			mergedLOD->bounds.Move(node.get(), mergedLOD->toSource);
			if (mergedLOD->branch) {
				HangInto(mergedLOD->branch.get(), node.get());
			}
			Portal::SettleMotion(node.get());
			++taken;
		}
		if (taken) {
			logger::info("portal: {} node(s) of persistent references merged with the street", taken);
		}
	}

	// Indoors the engine draws the sky's dome only in an interior that shows the sky (Sky::mode
	// kSkyDomeOnly: the Bannered Mare). Elsewhere (Understone Keep) the sky is in interior mode and
	// culled, and the street merged in had none behind it, only the clear colour. Such an interior
	// is given the dome the way the engine gives it to one that shows the sky (Sky::SetMode), for
	// as long as the street is merged.
	struct SkyModeChange
	{
		RE::TESObjectCELL* interior;
		RE::Sky::Mode      before;
	};
	std::optional<SkyModeChange> skyModeChange;

	void SetSkyMode(RE::Sky::Mode a_mode)
	{
		static REL::Relocation<void (*)(RE::Sky*, std::uint32_t)> setMode{ REL::RelocationID(25679, 26222) };
		setMode(RE::Sky::GetSingleton(), static_cast<std::uint32_t>(a_mode));
	}

	void ShowSkyDome()
	{
		auto* sky = RE::Sky::GetSingleton();
		if (skyModeChange || sky->mode.get() != RE::Sky::Mode::kInterior) {
			return;
		}
		skyModeChange = SkyModeChange{ RE::PlayerCharacter::GetSingleton()->GetParentCell(), sky->mode.get() };
		SetSkyMode(RE::Sky::Mode::kSkyDomeOnly);
	}

	void RestoreSkyMode()
	{
		if (!skyModeChange) {
			return;
		}
		// Only in the interior it was changed for: walked out, the engine has set the outdoors' mode.
		if (RE::PlayerCharacter::GetSingleton()->GetParentCell() == skyModeChange->interior && RE::Sky::GetSingleton()->mode.get() == RE::Sky::Mode::kSkyDomeOnly) {
			SetSkyMode(skyModeChange->before);
		}
		skyModeChange.reset();
	}

	// Where a space merged into the interior the player is in hangs: its statics branch (the one
	// holding the most shapes), so that it is culled into the main view with the interior's own
	// contents. Left under the world scene, only the sky was drawn through the doorway.
	// An interior built of rooms (Riften's jail) is culled through its portal graph: what lies
	// outside its rooms is tested against the view through the rooms' portals, and the space beyond
	// the door is outside all of them (only the sky, the water and the street's particles were
	// drawn). There it hangs in the room of the door it is seen through, and is culled with that
	// room's view. a_door: the interior's door the space is seen through; a_children: how many
	// objects the branch held.
	RE::NiNode* InteriorBranch(RE::TESObjectREFR* a_door, std::size_t& a_children)
	{
		auto* here = RE::PlayerCharacter::GetSingleton()->GetParentCell();
		auto* loaded = here->GetRuntimeData().loadedData;
		auto* interior3D = loaded && loaded->cell3D ? loaded->cell3D->AsNode() : nullptr;
		RE::NiNode* branch = nullptr;
		a_children = 0;
		for (auto* up = a_door && a_door->Get3D() ? a_door->Get3D()->parent : nullptr; up && !branch; up = up->parent) {
			if (auto* room = netimmerse_cast<RE::BSMultiBoundRoom*>(up)) {
				branch = room;
				a_children = room->GetChildren().size();
			}
		}
		if (interior3D && !branch) {
			for (auto& child : interior3D->GetChildren()) {
				auto* node = child ? child->AsNode() : nullptr;
				if (node && node->GetChildren().size() > a_children) {
					a_children = node->GetChildren().size();
					branch = node;
				}
			}
		}
		return branch;
	}

	// a_door: the interior's door the street is seen through.
	void MergeLOD(const RE::NiTransform& a_toSource, RE::TESObjectREFR* a_door)
	{
		Portal::StreetLOD::Show(remote.Cell(), a_toSource.Invert(), true);
		ShowSkyDome();
		auto* land = RE::BGSTerrainManager::GetLODRoot().get();
		auto* root = land ? land->parent : nullptr;
		if (!root || !root->parent) {
			logger::warn("portal: no LOD root to show in the interior");
			return;
		}
		MergedLOD state{ RE::NiPointer<RE::NiNode>(root), RE::NiPointer<RE::NiNode>(root->parent), root->local, {} };
		for (auto* node : { RE::BGSTerrainManager::GetLODLandRoot().get(), RE::BGSTerrainManager::GetLODObjectRoot().get(), RE::BGSTerrainManager::GetTreeNode().get() }) {
			if (node) {
				state.culled.emplace_back(RE::NiPointer<RE::NiAVObject>(node), node->GetAppCulled());
				node->SetAppCulled(false);
			}
		}
		// The LOD root's parent is the engine's objects root (TES::objRoot), which holds the outdoor
		// grid's cells as well when the player walked in from the street: everything in it moves.
		const auto moveBy = a_toSource * root->local.Invert();
		state.bounds.Capture(root);
		state.bounds.UnfixBeforeMove(root);
		root->local = a_toSource;
		// Updated before HangInto below, which keeps it where it is drawn now.
		Portal::UpdateMoved(root);
		state.bounds.Move(root, moveBy);
		std::size_t most = 0;
		RE::NiNode* branch = InteriorBranch(a_door, most);
		// In a room, the tree LOD (464 instanced shapes looking out of Mistveil Keep at Riften) came
		// into the sun's shadow map (Interior Sun) twice now and then; that batch's list then looped,
		// its last pass leading back to its first, and the game hung drawing it. Not through the
		// shadow maps' own culls of the LOD (left out, it still came in), nor through the main view's
		// lists (the shapes never pass through them): what adds them twice isn't known. Without the
		// distant trees the view out lacks only those (the street's own trees are real ones).
		if (netimmerse_cast<RE::BSMultiBoundRoom*>(branch)) {
			RE::BGSTerrainManager::GetTreeNode()->SetAppCulled(true);
		}
		if (branch) {
			HangInto(branch, root);
			for (auto* cell : remote.Cells()) {
				auto* cellLoaded = cell->GetRuntimeData().loadedData;
				if (auto* cell3D = cellLoaded ? cellLoaded->cell3D.get() : nullptr) {
					HangInto(branch, cell3D);
				}
			}
			state.branch.reset(branch);
		}
		state.toSource = a_toSource;
		logger::info("portal: distant LOD shown in the interior{}", branch ? std::format(", it and the street hung into the interior's {} of {} objects", netimmerse_cast<RE::BSMultiBoundRoom*>(branch) ? "room at the door" : "branch", most) : std::string());
		// The upscaler's motion vectors: moved in one step, the distant land and objects reached back to
		// where they were drawn outdoors, and with DLSS the view out was low resolution and shimmered.
		Portal::SettleMotion(root);
		mergedLOD = std::move(state);
		MergePersistent();
	}

	void UnmergeLOD()
	{
		const Perf::Scope scope("unmerge LOD");
		Portal::StreetLOD::Hide();
		RestoreSkyMode();
		if (!mergedLOD) {
			return;
		}
		for (auto& [node, parent, local] : mergedLOD->persistent | std::views::reverse) {
			if (node->parent != parent.get()) {
				if (node->parent) {
					node->parent->DetachChild(node.get());
				}
				parent->AttachChild(node.get(), true);
			}
			node->local = local;
			Portal::UpdateMoved(node.get());
			Portal::RecomputeBounds(node.get());
			Portal::SettleMotion(node.get());
		}
		for (auto& [node, culled] : mergedLOD->culled) {
			node->SetAppCulled(culled);
		}
		auto& root = mergedLOD->root;
		if (root->parent != mergedLOD->parent.get()) {
			if (root->parent) {
				root->parent->DetachChild(root.get());
			}
			mergedLOD->parent->AttachChild(root.get(), true);
		}
		root->local = mergedLOD->local;
		Portal::UpdateMoved(root.get());
		Portal::RecomputeBounds(root.get());
		Portal::SettleMotion(root.get());
		mergedLOD->bounds.Restore();
		mergedLOD.reset();
	}

	// Merged, the player walks into the doorway until the camera has followed them through it;
	// but behind an exterior door is the building's own collision (its volume is solid). Whatever
	// blocks the way in lets the player through while they are in the doorway: another door is
	// made non-collidable as an open door is; anything else is put in the player's controller's
	// system group, which the collision filter keeps from colliding with it (as with the player's
	// own bones). Made non-collidable for everyone, a building's porch went from under the people
	// standing on it too: they dropped to the ground below and stood in it waist-deep from then on
	// (the Frozen Hearth's in Winterhold).
	struct PassageBlocker
	{
		RE::FormID                                                          ref = 0;
		Portal::Doors::OpenState                                            door;     // a door
		std::vector<std::pair<RE::NiPointer<RE::NiAVObject>, std::uint32_t>> filters;  // anything else: its bodies' filter info as it was
	};
	std::vector<PassageBlocker> passage;
	float                       passageCheck = 0.0f;
	// How far in front of the doorway the passage was opened from (OpenPassage), and how long the
	// player walking in has been held back short of it.
	float passageReach = 25.0f;
	float heldShort = 0.0f;

	// With the building letting the player through, its floor (the threshold, often the porch too)
	// does as well, and the player dropped up to 90 units onto the ground under the building. While the
	// passage is open they are held at the height they had when it opened: no gravity, and no
	// falling as far as the engine's fall time and damage are concerned.
	std::optional<float> passageGravity;  // the controller's own value, to put back
	float                passageFloor = 0.0f;
	bool                 passageHeldThisFrame = false;

	void HoldPassageHeight(RE::PlayerCharacter* a_player, bool a_hold)
	{
		auto* controller = a_player->GetCharController();
		if (!controller) {
			// The saved value is kept for when the controller is back (a crossing's teleport can take
			// it away for a frame). Dropped here, the next hold saved the 0 it had set itself, and the
			// player walked out of the doorway with no gravity for good.
			return;
		}
		if (a_hold) {
			passageHeldThisFrame = true;
			if (!passageGravity) {
				passageGravity = controller->gravity;
				passageFloor = a_player->GetPositionZ();
			}
			controller->gravity = 0.0f;
			controller->fallTime = 0.0f;
			controller->fallStartHeight = passageFloor;
			RE::hkVector4 velocity;
			controller->GetLinearVelocityImpl(velocity);
			if (velocity.quad.m128_f32[2] < 0.0f) {
				velocity.quad.m128_f32[2] = 0.0f;
				controller->SetLinearVelocityImpl(velocity);
			}
			// Without gravity the controller still settles towards the ground it finds below (the
			// yard's under the Hall of the Elements' doorway: 44 units down in two seconds, 18 on
			// the walk in). Put back up.
			if (auto place = a_player->GetPosition(); place.z < passageFloor - 0.25f) {
				place.z = passageFloor;
				a_player->SetPosition(place, true);
			}
		} else if (passageGravity) {
			controller->gravity = *passageGravity;
			passageGravity.reset();
		}
	}

	RE::hkpCollidable& CollidableOf(RE::NiAVObject* a_object)
	{
		auto* body = a_object->collisionObject->AsBhkNiCollisionObject()->body->AsBhkRigidBody();
		return static_cast<RE::hkpRigidBody*>(body->referencedObject.get())->collidable;
	}

	// Through the engine's change of a layer (ID 78011), which hands the new filter info to the
	// Havok world (ID 77794) and keeps the system group when given none. It writes the info unlocked
	// too. It changes every collision object below a_object as well: each is set in turn, parents
	// first, from what was recorded before any of them changed.
	void SetFilter(RE::NiAVObject* a_object, std::uint32_t a_filter)
	{
		auto& info = CollidableOf(a_object).broadPhaseHandle.collisionFilterInfo;
		info.filter = a_filter;
		a_object->SetCollisionLayer(info.GetCollisionLayer());
	}

	bool InPassage(RE::FormID a_ref)
	{
		return std::ranges::contains(passage, a_ref, &PassageBlocker::ref);
	}

	void LetPlayerThrough(RE::PlayerCharacter* a_player, RE::TESObjectREFR* a_blocker)
	{
		auto& blocker = passage.emplace_back();
		blocker.ref = a_blocker->GetFormID();
		if (a_blocker->GetBaseObject()->Is(RE::FormType::Door)) {
			Portal::Doors::Open(a_blocker, blocker.door, false);
			return;
		}
		RE::CFilter own;
		a_player->GetCharController()->GetCollisionFilterInfo(own);
		assert(own.GetSystemGroup() != 0);
		RE::BSVisit::TraverseScenegraphObjects(a_blocker->Get3D(), [&](RE::NiAVObject* a_object) {
			const auto layer = a_object->GetCollisionLayer();
			if (layer != RE::COL_LAYER::kUnidentified && layer != RE::COL_LAYER::kNonCollidable) {
				blocker.filters.emplace_back(RE::NiPointer<RE::NiAVObject>(a_object), CollidableOf(a_object).broadPhaseHandle.collisionFilterInfo.filter);
			}
			return RE::BSVisit::BSVisitControl::kContinue;
		});
		for (const auto& [object, before] : blocker.filters) {
			RE::CFilter filter{ before };
			filter.SetSystemGroup(own.GetSystemGroup());
			SetFilter(object.get(), filter.filter);
			Portal::Pristine::FilterChanged(object.get(), before);
		}
	}

	void ClosePassage()
	{
		HoldPassageHeight(RE::PlayerCharacter::GetSingleton(), false);
		for (auto& blocker : passage) {
			Portal::Doors::Close(blocker.door);
			for (const auto& [object, before] : blocker.filters) {
				SetFilter(object.get(), before);
				Portal::Pristine::FilterBack(object.get());
			}
		}
		passage.clear();
		passageReach = 25.0f;
	}

	RE::TESObjectREFR* Blocker(RE::bhkWorld* a_world, const RE::NiPoint3& a_from, const RE::NiPoint3& a_to, float& a_fraction)
	{
		const float     scale = RE::bhkWorld::GetWorldScale();
		RE::bhkPickData pick;
		pick.rayInput.from = RE::hkVector4(a_from.x * scale, a_from.y * scale, a_from.z * scale, 0.0f);
		pick.rayInput.to = RE::hkVector4(a_to.x * scale, a_to.y * scale, a_to.z * scale, 0.0f);
		pick.rayInput.filterInfo.SetCollisionLayer(RE::COL_LAYER::kCharController);
		if (!a_world->PickObject(pick) || !pick.rayOutput.HasHit()) {
			return nullptr;
		}
		a_fraction = pick.rayOutput.hitFraction;
		return RE::TESHavokUtilities::FindCollidableRef(*pick.rayOutput.rootCollidable);
	}

	// a_center, a_inward: the doorway's centre and the horizontal direction through it, into what
	// stands behind it. a_front, a_behind: how far in front of the centre the search starts and how
	// far behind it ends.
	void OpenPassage(RE::PlayerCharacter* a_player, const RE::NiPoint3& a_center, const RE::NiPoint3& a_inward, float a_halfHeight, float a_front = 20.0f, float a_behind = 250.0f)
	{
		auto* cell = a_player->GetParentCell();
		auto* world = cell ? cell->GetbhkWorld() : nullptr;
		// (No controller for a frame of a crossing's teleport, see HoldPassageHeight: its system
		// group is what lets the player through.)
		if (!world || !a_player->GetCharController()) {
			return;
		}
		// Waist and knee height across the doorway, from just in front of it to a room's depth.
		const float floor = a_center.z - a_halfHeight;
		for (const float height : { 70.0f, 30.0f }) {
			auto from = a_center - a_inward * a_front;
			auto to = a_center + a_inward * a_behind;
			from.z = to.z = floor + height;
			for (int attempt = 0; attempt < 8; ++attempt) {
				float fraction = 1.0f;
				auto* blocker = Blocker(world, from, to, fraction);
				if (!blocker) {
					break;
				}
				const bool ofRoom = std::ranges::find(remote.Cells(), blocker->GetParentCell()) != remote.Cells().end();
				// (The player too, from a search started where they stand, held back short of the door.)
				if (Portal::Doors::IsOpen(blocker->GetFormID()) || InPassage(blocker->GetFormID()) || ofRoom || blocker == a_player) {
					// (Also the merged room's own collision copied into the world, MergeCollision: it
					// is meant to be there.)
					// A door held open can still stop the ray (Whiterun's doors have a body the layer
					// change doesn't reach) though not the player: what blocks the way is behind
					// it, and with the ray ending here it was never found (the Bannered Mare and the
					// houses around it couldn't be entered). The search goes on just past the hit: the
					// wall closing Sadri's Used Wares' doorway in Windhelm stands 2 units behind its
					// door's back face, and a step of 2 started the next ray on it, which missed it.
					from = from + (to - from) * fraction + a_inward * 0.1f;
					if ((to - from).Dot(a_inward) < 5.0f) {
						break;
					}
					continue;
				}
				if (blocker->As<RE::Actor>()) {
					// Someone standing in the doorway: they block it as anywhere else (made
					// non-collidable they could be walked through). Looked for again shortly.
					break;
				}
				logger::info("portal: doorway passage through {:08X} '{}'", blocker->GetFormID(), blocker->GetBaseObject() ? blocker->GetBaseObject()->GetName() : "");
				LetPlayerThrough(a_player, blocker);
			}
		}
	}

	// The doorway the player came out of (Travel). They arrive where they walked to, which is still
	// short of the door on this side: inside what closes this space off behind it (the building
	// around a street door, the wall behind a room's). It is kept open and the player at their
	// height, as in the doorway walked into, until they have stepped out of it.
	struct ArrivalHold
	{
		RE::FormID   door;
		RE::NiPoint3 center;  // of that door
		RE::NiPoint3 behind;  // horizontal, from this space into what stands behind that door
		float        halfWidth;
		float        halfHeight;
	};
	std::optional<ArrivalHold> arrivalHold;

	// Approach's own ends of a passage: not under someone still standing in the doorway they came
	// out of, which can be another door's than the portal's.
	void LeavePassage()
	{
		if (!passage.empty() && !arrivalHold) {
			ClosePassage();
		}
	}

	void UpdateArrivalHold(RE::PlayerCharacter* a_player, float a_delta)
	{
		if (!arrivalHold) {
			return;
		}
		const auto&     hold = *arrivalHold;
		const auto      offset = a_player->GetPosition() - hold.center;
		const float     depth = offset.x * hold.behind.x + offset.y * hold.behind.y;
		const float     side = std::abs(offset.x * hold.behind.y - offset.y * hold.behind.x);
		// As far out as Approach opens a passage for someone walking in (passageReach).
		constexpr float kClear = 25.0f;
		if (depth < -kClear || side > hold.halfWidth + 20.0f || std::abs(offset.z) > hold.halfHeight + 64.0f) {
			arrivalHold.reset();
			ClosePassage();
			return;
		}
		if (passage.empty() || (passageCheck -= a_delta) <= 0.0f) {
			passageCheck = 1.0f / 6.0f;
			OpenPassage(a_player, hold.center, hold.behind, hold.halfHeight, 20.0f, std::max(depth, 0.0f) + 40.0f);
		}
		// Also with nothing in the way: the void behind a room's door has no floor.
		HoldPassageHeight(a_player, true);
	}

	// ---- image space across the doorway --------------------------------------------------------
	// An interior and the outdoors have different image spaces (tone mapping, brightness, tint);
	// the engine switches when the player changes space. Through an open doorway that is a jump:
	// the room seen from the porch is drawn with the outdoor one, and darkens at once on walking
	// in. Instead the two are blended by where the camera is relative to the doorway, on both
	// sides of the crossing, through the manager's override.
	RE::ImageSpaceBaseData toneBlend;
	// The outdoors' as the engine last had it, with the weather and the hour it was taken in: it
	// holds for those. Kept for good, a save loaded indoors at night after a noon outdoors blended
	// the doorway with noon's, and lit the street seen from the room by noon's sun.
	RE::ImageSpaceBaseData toneOutdoors;
	const RE::TESWeather*  toneOutdoorsWeather = nullptr;
	float                  toneOutdoorsHour = 0.0f;  // in Calendar's hours passed
	bool                   toneOutdoorsLogged = false;
	RE::ImageSpaceBaseData toneIndoors;            // the interior the player is in, as the engine had it
	RE::TESObjectCELL*     toneIndoorsCell = nullptr;
	// What the engine shows in an interior without an image space of its own, for a room seen through
	// a doorway that has none.
	std::optional<RE::ImageSpaceBaseData> toneInteriorDefault;

	void ClearTone()
	{
		auto* manager = RE::ImageSpaceManager::GetSingleton();
		if (manager && manager->GetRuntimeData().overrideBaseData == &toneBlend) {
			manager->GetRuntimeData().overrideBaseData = nullptr;
		}
	}

	// The outdoors' image space before the player has been outdoors in this session (loaded indoors):
	// the current weather's for this part of the day. Without it the first walk outdoors had no blend
	// at all, and the street came in at twice the room's brightness at once.
	// The weather outdoors: indoors the sky's can be a mod's indoor copy (Helios), with a room's.
	const RE::ImageSpaceBaseData* WeatherImageSpace()
	{
		auto* sky = RE::Sky::GetSingleton();
		auto* weather = Portal::Render::OutdoorWeather() ? Portal::Render::OutdoorWeather() : sky ? (sky->currentWeather ? sky->currentWeather : sky->defaultWeather) : nullptr;
		if (!weather) {
			return nullptr;
		}
		using Time = RE::TESWeather::ColorTime;
		const float hour = sky->currentGameHour;
		const auto  time = hour < 5.0f || hour >= 21.0f ? Time::kNight : hour < 8.0f ? Time::kSunrise : hour < 17.0f ? Time::kDay : Time::kSunset;
		auto*       imageSpace = weather->imageSpaces[time];
		return imageSpace ? &imageSpace->data : nullptr;
	}

	const RE::ImageSpaceBaseData* OutdoorImageSpace()
	{
		// The hour only counts indoors: outdoors it is taken every frame, except while our own blend
		// is on (UpdateTone), and standing at a doorway for half an hour mustn't swap it for the
		// weather's.
		constexpr float kHoldsForHours = 0.5f;
		const bool      indoors = RE::PlayerCharacter::GetSingleton()->GetParentCell()->IsInteriorCell();
		const bool      holds = toneOutdoorsWeather && toneOutdoorsWeather == Portal::Render::OutdoorWeather() &&
		                        (!indoors || std::abs(RE::Calendar::GetSingleton()->GetHoursPassed() - toneOutdoorsHour) < kHoldsForHours);
		return holds ? &toneOutdoors : WeatherImageSpace();
	}

	const RE::ImageSpaceBaseData* CellImageSpace(RE::TESObjectCELL* a_cell)
	{
		auto* extra = a_cell ? a_cell->extraList.GetByType<RE::ExtraCellImageSpace>() : nullptr;
		return extra && extra->imageSpace ? &extra->imageSpace->data : nullptr;
	}

	// a_interiorDepth: how far the camera is inside the interior behind the doorway (negative: outside).
	// a_inDoorway: 1 with the camera in front of the doorway, falling to 0 beside, above or below it,
	// where the player's own space's image space applies alone.
	void UpdateTone(RE::TESObjectCELL* a_here, RE::TESObjectCELL* a_behindDoor, float a_interiorDepth, float a_inDoorway)
	{
		auto* manager = RE::ImageSpaceManager::GetSingleton();
		if (!manager || !a_here || !a_behindDoor || (!a_here->IsInteriorCell() && !a_behindDoor->IsInteriorCell()) || (Portal::RemoteCell::debugSkip & 64)) {
			ClearTone();
			return;
		}
		auto&      runtime = manager->GetRuntimeData();
		const bool ours = runtime.overrideBaseData == &toneBlend;
		if (runtime.overrideBaseData && !ours) {
			return;  // someone else's override (a script, the console)
		}
		const bool inside = a_here->IsInteriorCell();
		// Each side's own settings, never what the engine shows while our blend is on: that is our
		// blend itself. Taken from it, every frame blended the last frame's blend again, and when
		// the blend switched off the picture jumped back: the whole screen flashed near a doorway
		// (in first person, whose camera stays in the blend's range).
		// The outdoors' own only once the player has been out a while: taken in the first frames of the
		// first walk outdoors in a session, they were the engine's in-between values, and the blend
		// made of them darkened the street to near black for a second after it.
		static int framesOutdoors = 0;
		framesOutdoors = inside ? 0 : framesOutdoors + 1;
		if (!ours && runtime.currentBaseData && (inside || framesOutdoors > 30)) {
			if (inside) {
				toneIndoors = *runtime.currentBaseData;
				toneIndoorsCell = a_here;
				if (!CellImageSpace(a_here)) {
					toneInteriorDefault = toneIndoors;
				}
			} else {
				toneOutdoors = *runtime.currentBaseData;
				toneOutdoorsWeather = RE::Sky::GetSingleton()->currentWeather;
				toneOutdoorsHour = RE::Calendar::GetSingleton()->GetHoursPassed();
				if (!std::exchange(toneOutdoorsLogged, true)) {
					const auto* weather = WeatherImageSpace();
					const auto& e = toneOutdoors.hdr;
					logger::info("portal: outdoor image space eye adapt {:.2f}/{:.2f} white {:.2f} sun {:.2f} sky {:.2f} brightness {:.2f}; the weather's {:.2f}/{:.2f} {:.2f} {:.2f} {:.2f} {:.2f}",
						e.eyeAdaptSpeed, e.eyeAdaptStrength, e.white, e.sunlightScale, e.skyScale, toneOutdoors.cinematic.brightness, weather ? weather->hdr.eyeAdaptSpeed : -1.0f,
						weather ? weather->hdr.eyeAdaptStrength : -1.0f, weather ? weather->hdr.white : -1.0f, weather ? weather->hdr.sunlightScale : -1.0f,
						weather ? weather->hdr.skyScale : -1.0f, weather ? weather->cinematic.brightness : -1.0f);
				}
			}
		}
		// Just walked in, the engine's own is not known yet (our blend is on): the cell's.
		const auto* hereData = toneIndoorsCell == a_here ? &toneIndoors : CellImageSpace(a_here);
		if (!hereData && inside && toneInteriorDefault) {
			hereData = &*toneInteriorDefault;
		}
		if (a_behindDoor->IsInteriorCell() && inside) {
			// Between two interiors: each side's own, blended by where the camera is. The weight of the
			// room behind the door at a point is the same seen from either room (symmetric about the
			// door plane), so walking through changes nothing: before, the room walked into took its
			// own image space at once, a step in brightness and tint at the door.
			const auto* behindData = CellImageSpace(a_behindDoor);
			if (!behindData && toneInteriorDefault) {
				behindData = &*toneInteriorDefault;
			}
			constexpr float kHalfWidth = 135.0f;
			float           t = std::clamp((kHalfWidth - a_interiorDepth) / (2.0f * kHalfWidth), 0.0f, 1.0f);
			t = t * t * (3.0f - 2.0f * t) * a_inDoorway;
			if (!hereData || !behindData || t <= 0.0f) {
				ClearTone();
				return;
			}
			toneBlend = *hereData;
			const float* from = reinterpret_cast<const float*>(hereData);
			const float* to = reinterpret_cast<const float*>(behindData);
			float*       blend = reinterpret_cast<float*>(&toneBlend);
			for (std::size_t i = 0; i < offsetof(RE::ImageSpaceBaseData, depthOfField) / sizeof(float); ++i) {
				const bool adapt = i == offsetof(RE::ImageSpaceBaseData::HDR, eyeAdaptSpeed) / sizeof(float) || i == offsetof(RE::ImageSpaceBaseData::HDR, eyeAdaptStrength) / sizeof(float);
				if (!adapt) {
					blend[i] = from[i] + (to[i] - from[i]) * t;
				}
			}
			runtime.overrideBaseData = &toneBlend;
			return;
		}
		const auto* indoors = inside ? hereData : CellImageSpace(a_behindDoor);
		const auto* outdoorsData = OutdoorImageSpace();
		constexpr float kFrom = -150.0f, kTo = 120.0f;
		float           t = std::clamp((a_interiorDepth - kFrom) / (kTo - kFrom), 0.0f, 1.0f);
		t = t * t * (3.0f - 2.0f * t);
		t = inside ? 1.0f - (1.0f - t) * a_inDoorway : t * a_inDoorway;
		// The eye adaptation walked out with was the room's: the street came in far too bright and
		// took seconds to settle. A load door starts it afresh behind its loading screen; here it is
		// let catch up with the street at once in the first frames outdoors.
		constexpr int kAdaptSnapFrames = 15;
		const bool    snapAdapt = !inside && framesOutdoors <= kAdaptSnapFrames;
		constexpr float kSnapSpeed = 1000.0f;  // times the frame time: past 1, the shader's step is the whole way
		if (!indoors || !outdoorsData || (inside ? t >= 1.0f : t <= 0.0f)) {
			if (snapAdapt && (outdoorsData || ours || runtime.currentBaseData)) {
				if (outdoorsData) {
					toneBlend = *outdoorsData;
				} else if (!ours) {
					toneBlend = *runtime.currentBaseData;
				}
				toneBlend.hdr.eyeAdaptSpeed = kSnapSpeed;
				runtime.overrideBaseData = &toneBlend;
				return;
			}
			ClearTone();
			return;
		}
		const auto mix = [t](float a_out, float a_in) { return a_out + (a_in - a_out) * t; };
		toneBlend = inside ? *indoors : *outdoorsData;  // depth of field and the like: the current space's
		const float* outdoors = reinterpret_cast<const float*>(outdoorsData);
		const float* in = reinterpret_cast<const float*>(indoors);
		float*       blend = reinterpret_cast<float*>(&toneBlend);
		// HDR, cinematic and tint are plain floats (0x40 bytes).
		for (std::size_t i = 0; i < offsetof(RE::ImageSpaceBaseData, depthOfField) / sizeof(float); ++i) {
			// Eye adaptation's speed and strength stay the current space's own. On the first walk outdoors
			// of a session the engine starts its adaptation afresh (the white frame FrameHooks' flash
			// guard replaces), and with these blended it then settled near black for a second.
			const bool adapt = i == offsetof(RE::ImageSpaceBaseData::HDR, eyeAdaptSpeed) / sizeof(float) || i == offsetof(RE::ImageSpaceBaseData::HDR, eyeAdaptStrength) / sizeof(float);
			if (adapt) {
				continue;
			}
			blend[i] = mix(outdoors[i], in[i]);
		}
		if (snapAdapt) {
			toneBlend.hdr.eyeAdaptSpeed = kSnapSpeed;
		}
		runtime.overrideBaseData = &toneBlend;
	}

	RE::NiPoint3 CameraPosition()
	{
		auto* camera = RE::PlayerCamera::GetSingleton();
		if (!camera || !camera->cameraRoot) {
			return RE::PlayerCharacter::GetSingleton()->GetPosition();
		}
		// From the local transform the camera's Update just set: the world one follows only in the
		// frame's scene update, and right after a crossing it was still at the door left behind (the
		// image space chosen for there: a room walked out into flashed white for one frame).
		const auto* root = camera->cameraRoot.get();
		return root->parent ? root->parent->world * root->local.translate : root->local.translate;
	}

	// When to carry the player through, and what the camera may do meanwhile:
	// - merged (outside, the room drawn in the world): the player walks into the doorway and the
	//   crossing waits until the camera has followed them through it, so both are inside when the
	//   space changes;
	// - portal pass with a mergeable space on the other side (inside, going out): crossing as the
	//   player reaches the plane; the camera, still inside, is then in the merged room;
	// - portal pass otherwise (interior to interior): a camera left on the far side of a portal
	//   can't be drawn well (PortalRender's "camera behind" composite), so it is pulled in to reach
	//   the doorway together with the player (Portal::CameraLimit).
	// Returns the camera's distance limit for this frame.
	// Feet at the doorway's own height: no lower than a step below the panel's bottom edge, no
	// higher than its middle. Everything that decides by where the player stands against a doorway
	// also checks this; horizontally, a flat roof over the door is inside its width and depth.
	bool FeetAtDoorway(float a_feetZ, const Portal::Doors::Mapping& a_mapping)
	{
		const float bottom = a_mapping.sourceCenter.z - a_mapping.halfHeight;
		return a_feetZ >= bottom - 64.0f && a_feetZ <= bottom + a_mapping.halfHeight;
	}

	std::optional<float> Approach(RE::PlayerCharacter* a_player, const Portal::Manager::Active& a_portal, float a_delta)
	{
		playerInRoom = false;  // set again below while it holds
		// In portal mode the camera must still be in front of the portal quad (2 units in front of
		// the panel) when the crossing is carried out.
		constexpr float kCrossLead = 4.0f;
		constexpr float kPullInDistance = 400.0f;
		// Merged, the player behind the doorway is on the exterior's physics (no interior floor or
		// furniture there yet), so not for long, even with the camera turned to look back out.
		constexpr float kMergedMaxDepth = 250.0f;
		// The street merged into the interior: crossing out is as without merging; the doors are the merge's.
		const bool      merged = remote.merged && !MergedOutdoors();
		if (!merged && !MergedOutdoors() && openDoor.door != a_portal.sourceDoor) {
			return std::nullopt;
		}
		// A shut door is walked into, not through: the building behind it is left solid, and the
		// player isn't held at the doorway's height against it.
		if (remote.merged ? primaryRoom->swing <= 0.0f : openDoorSwing <= 0.0f) {
			LeavePassage();
			return std::nullopt;
		}
		const auto found = Portal::Doors::TryCompute(a_portal);
		if (!found) {
			return std::nullopt;
		}
		const auto& mapping = *found;
		const auto  DepthOf = [&](const RE::NiPoint3& a_point) {
			const auto offset = a_point - mapping.sourceCenter;
			return offset.x * mapping.inward.x + offset.y * mapping.inward.y;  // < 0: in front
		};
		const auto  offset = a_player->GetPosition() - mapping.sourceCenter;
		const float depth = DepthOf(a_player->GetPosition());
		const float side = std::abs(offset.x * mapping.inward.y - offset.y * mapping.inward.x);
		// Rooms walked into from outdoors (walkIntoRooms): the player is outdoors, on the room's
		// copied collision, while the doorway can be seen; the game switches into the room only
		// where it can't (nothing on screen changes then), and back outdoors as soon as it can
		// again, or the player comes near the door. Seen from inside, the doorway then always shows
		// the game's own outdoors.
		auto*      here = a_player->GetParentCell();
		const bool switching = walkIntoRooms && crossCooldown <= 0.0f && !(Portal::RemoteCell::debugSkip & 2048);
		if (merged && remote.CollisionMerged()) {
			const bool passing = depth > -90.0f && depth < 40.0f && side < mapping.halfWidth + 30.0f;
			remote.SetDoorwayPiecesPresent(!passing);
		}
		// Up the room's stairs the house around it is in the way: the parts of its collision above
		// the ground floor (its upper floors, the roof's beams) are bodies the passage through it
		// (OpenPassage) doesn't reach. Upstairs the player is in the room itself.
		const bool upstairs = a_player->GetPositionZ() > mapping.sourceCenter.z - mapping.halfHeight + kUpstairsHeight;
		bool       nearer = false;
		{
			static RE::FormID lastDoor = 0;
			static float      lastDepth = 0.0f;
			nearer = lastDoor == a_portal.sourceDoor && depth > lastDepth + 0.05f;
			lastDoor = a_portal.sourceDoor;
			lastDepth = depth;
			approachingFor = nearer ? approachingFor + a_delta : 0.0f;
			const bool heading = approachingFor >= kApproachSeconds;
			// Not while sitting, lying or in a conversation: the switch would carry the player out of it.
			const bool busy = a_player->AsActorState()->GetSitSleepState() != RE::SIT_SLEEP_STATE::kNormal || RE::MenuTopicManager::GetSingleton()->speaker;
			if (switching && !merged && !busy && here && here->IsInteriorCell() && !a_portal.cell->IsInteriorCell() && Mergeable(a_portal.cell, here) && depth < 0.0f &&
				openDoorSwing > 0.0f && !upstairs) {
				const bool inView = DoorwayInView(mapping, kSeenMargin);
				if ((inView && heading && -depth <= kRoomSwitchOutViewDepth) || (-depth <= kRoomSwitchOutDepth && heading)) {
					crossCooldown = 1.0f;
					logger::info("portal: switching outdoors {:.1f} short of the door, side {:.1f}{}", -depth, side, inView ? " (doorway in view)" : "");
					Portal::Travel::Request(a_portal, false, 0.0f, true);
					return std::nullopt;
				}
			}
		}
		playerInRoom = merged && remote.CollisionMerged() && depth > 0.0f;
		if (playerInRoom) {
			HoldPassageHeight(a_player, false);
			// The house around the room is solid (its collision fills its shell): off while the
			// player is in the room, also when they arrived in it from inside (above).
			if (passage.empty() || (passageCheck -= a_delta) <= 0.0f) {
				passageCheck = 1.0f / 6.0f;
				OpenPassage(a_player, mapping.sourceCenter, mapping.inward, mapping.halfHeight);
			}
			// Into the room where the doorway can't be seen, a little way in; and always before the
			// portal would be let go (far from its door), which takes the copied collision with it.
			const float doorDistance = a_player->GetPosition().GetDistance(mapping.sourceCenter);
			const bool  tooFar = doorDistance > ReleaseRadius() - 150.0f;
			// Unseen for a while, not just while turning: looking round a room with two doors (or
			// glancing away from one) switched in and out every second or two, each time a stutter.
			doorwayUnseenFor = DoorwayInView(mapping, kUnseenMargin) ? 0.0f : doorwayUnseenFor + a_delta;
			if (switching && ((depth >= kMinRoomDepth && (tooFar || doorwayUnseenFor >= kUnseenSeconds)) || upstairs)) {
				crossCooldown = 1.0f;
				attachHoldoff = 3.0f;
				logger::info("portal: switching into the room at depth {:.1f}, side {:.1f}{}", depth, side, tooFar ? " (far from the door)" : upstairs ? " (upstairs)" : "");
				Portal::Travel::Request(a_portal, false, 0.0f, true);
			}
			return std::nullopt;
		}
		// Behind the door plane counts too: someone who got past it while a crossing wasn't
		// possible yet (the cooldown) is standing in the void behind the doorway and must still be
		// carried through.
		if (depth < -kPullInDistance || depth > kMergedMaxDepth + 50.0f || side > mapping.halfWidth + 150.0f) {
			// Walked off the passage sideways: its building's collision back on under them.
			LeavePassage();
			return std::nullopt;
		}
		// Only at the doorway's own height. Walking over the flat roof of Whiterun's guard house by
		// the gate was within its door's width and depth, and carried the player inside. (In the
		// passage the player is held at the height they entered it with, HoldPassageHeight.)
		if (!FeetAtDoorway(a_player->GetPositionZ(), mapping)) {
			// A passage through the building (OpenPassage) must not stay open, its collision off,
			// under someone who isn't at the doorway.
			LeavePassage();
			return std::nullopt;
		}
		const float cameraDepth = DepthOf(CameraPosition());
		const bool  pullIn = !merged && !Mergeable(a_portal.cell, a_player->GetParentCell());
		// Only right at the threshold: the building's collision is also the porch and the steps in
		// front of the door, and with it gone earlier the player sank into the ground on the way up.
		// Whatever the mode: a door can stand against a wall that closes the void behind it
		// (Riften's jail; the Hall of the Elements' door up to the Arcanaeum, 4 units behind the
		// door's face, with nothing merged), and the player stopped short of the crossing.
		// Only on the way in: arrived through the door at its marker 9 units in front of it, the
		// player was held 10 units above the floor they were set down over (HoldPassageHeight).
		// Moving and steering in, not getting nearer: someone already stopped by the wall gets
		// no nearer. By the way they steer, not the way they face: backing or sidestepping into the
		// doorway, the wall behind the door stayed solid.
		const float  yaw = a_player->GetAngleZ();
		const auto&  controls = RE::PlayerControls::GetSingleton()->data;
		const auto   steer = controls.autoMove ? RE::NiPoint2{ 0.0f, 1.0f } : controls.moveInputVec;
		const float  steerLength = std::hypot(steer.x, steer.y);
		// Heading: forward = (sin, cos), right = (cos, -sin).
		const float  steerX = std::sin(yaw) * steer.y + std::cos(yaw) * steer.x;
		const float  steerY = std::cos(yaw) * steer.y - std::sin(yaw) * steer.x;
		const bool   walkingIn = a_player->IsMoving() && steerX * mapping.inward.x + steerY * mapping.inward.y > 0.5f * steerLength;
		// Held back further out, walking in and getting no nearer: the room's own wall can close the
		// doorway well in front of the door (Whiterun Stables: 26 units in front of its centre, the
		// player stopped 53 units out). The passage is then looked for from where the player stands.
		constexpr float kHeldReach = 90.0f;
		constexpr float kHeldSeconds = 0.15f;
		const bool      inLine = side <= mapping.halfWidth + 20.0f;
		heldShort = walkingIn && !nearer && inLine && depth > -kHeldReach ? heldShort + a_delta : 0.0f;
		if (heldShort >= kHeldSeconds && passage.empty()) {
			passageReach = std::max(25.0f, 5.0f - depth);
		}
		if (depth > -passageReach && inLine && (walkingIn || !passage.empty())) {
			// Seconds, not frames: counted per frame it looked again twice as often at 120 fps.
			if (passage.empty() || (passageCheck -= a_delta) <= 0.0f) {
				passageCheck = 1.0f / 6.0f;  // what the per-frame count came to at 60 fps
				OpenPassage(a_player, mapping.sourceCenter, mapping.inward, mapping.halfHeight, std::max(20.0f, passageReach - 5.0f));
			}
		} else if (depth < -(passageReach + 20.0f)) {
			LeavePassage();
			passageReach = 25.0f;
		}
		// With the room's collision copied in, its floor carries the player through the doorway.
		if (!passage.empty() && !remote.CollisionMerged()) {
			HoldPassageHeight(a_player, true);
		}
		if (merged && remote.CollisionMerged()) {
			return std::nullopt;  // not carried through at the door (see above)
		}
		const bool  inDoorway = side <= mapping.halfWidth + 20.0f;
		// Merged: behind the door plane the player walks on the exterior's ground inside the
		// building's shell (it sinks or rises there), so only a short way; the camera is eased in
		// on the last steps so that it is through the doorway by then, never closer than
		// kMergedCameraMin (the player stays in the picture).
		constexpr float kMergedCrossDepth = 60.0f;
		constexpr float kMergedCameraMin = 55.0f;
		// The portal quad lies on the door's face, half its thickness in front of the centre the
		// depth is measured from: a thick door (a city gate) is crossed that much earlier, or the
		// camera would be through the quad, looking at the gate's planks, before the player is.
		const float     lead = kCrossLead + mapping.halfDepth;
		// A gate's arrival marker can be within that distance of it: the player, just arrived and
		// standing there, was carried straight back, every two seconds. Only someone walking
		// towards the doorway is carried through.
		static RE::FormID lastDoor = 0;
		static float      lastDepth = 0.0f;
		const bool        approaching = lastDoor == a_portal.sourceDoor && depth > lastDepth + 0.05f;
		lastDoor = a_portal.sourceDoor;
		lastDepth = depth;
		// In first person nothing holds the camera back from the doorway (the stop at its plane,
		// CameraLimit, is the third-person camera's), and it is at the head, a little ahead of the
		// body and bobbing with each step: it got to the doorway's picture before the player did,
		// and from beyond it the room's own view showed the door from its far side, flashing with
		// every step close to the door. The player is carried through as soon as the camera's near
		// plane would reach the picture (behind the panel for a swinging door, in front for a gate).
		bool cameraAtPicture = false;
		if (auto* playerCamera = RE::PlayerCamera::GetSingleton(); !merged && playerCamera && playerCamera->IsInFirstPerson()) {
			const auto* worldCamera = RE::Main::WorldRootCamera();
			const float nearPlane = worldCamera ? worldCamera->GetRuntimeData2().viewFrustum.fNear : 15.0f;
			// A city gate (outdoors to outdoors) keeps its picture in front of its panel (PortalRender's IsGate).
			auto*       here = a_player->GetParentCell();
			const bool  gate = here && !here->IsInteriorCell() && !a_portal.cell->IsInteriorCell();
			const float pictureDepth = gate ? -(mapping.halfDepth + 2.0f) : mapping.halfDepth + 2.0f;
			const auto  cameraOffset = CameraPosition() - mapping.sourceCenter;
			const float cameraSide = std::abs(cameraOffset.x * mapping.inward.y - cameraOffset.y * mapping.inward.x);
			cameraAtPicture = cameraDepth + nearPlane + 2.0f >= pictureDepth && cameraSide <= mapping.halfWidth + 20.0f && inDoorway && approaching;
		}
		// Held back short of the threshold, walking into the doorway without getting nearer: through
		// Whiterun's gate the far side's road (with a mod's road meshes) stands a step above the
		// city's in the gateway, in the Havok world both share, and stopped the player 13 units
		// before the crossing, for good.
		static float heldFor = 0.0f;
		heldFor = !merged && walkingIn && inDoorway && depth >= -(lead + 30.0f) && !approaching ? heldFor + a_delta : 0.0f;
		// Come out of this doorway and not yet out of it, the player stands as far behind its plane as
		// they were short of the other side's when they were carried through: only walking back in
		// carries them back, not standing there.
		const bool      cameOut = arrivalHold && arrivalHold->door == a_portal.sourceDoor;
		const bool      cross = merged ? (depth >= 15.0f && cameraDepth >= 2.0f) || depth >= kMergedCrossDepth :
		                                 (depth >= -lead && inDoorway && (approaching || (depth >= 0.0f && !cameOut))) || cameraAtPicture || heldFor >= 0.2f;
		if (crossCooldown <= 0.0f && cross && !(Portal::RemoteCell::debugSkip & 2048)) {
			crossCooldown = 1.0f;
			attachHoldoff = 3.0f;
			logger::info("portal: crossing at depth {:.1f}, side {:.1f}, camera depth {:.1f}{}", depth, side, cameraDepth, merged ? " (merged)" : "");
			Portal::Travel::Request(a_portal, pullIn || merged, merged ? kMergedCameraMin : 0.0f);
		}
		if (merged) {
			return inDoorway || depth > 0.0f ? std::optional(kMergedCameraMin + std::max(0.0f, kMergedCrossDepth - depth)) : std::nullopt;
		}
		return pullIn ? std::optional(std::max(0.0f, -depth - lead)) : std::nullopt;
	}

	// The merged room's collision copied into a_world, placed like the room (RemoteCell::MergeCollision).
	void MergeRoomCollision(const Portal::Manager::Active& a_portal, RE::bhkWorld* a_world)
	{
		const auto   mapping = Portal::Doors::Compute(a_portal);
		RE::NiPoint3 inward = mapping.toLinked.rotate * RE::NiPoint3{ mapping.inward.x, mapping.inward.y, 0.0f };
		inward.z = 0.0f;
		inward.Unitize();
		remote.MergeCollision(mapping.toLinked.Invert(), a_world, a_portal.linkedDoor, mapping.toLinked * mapping.sourceCenter, inward);
	}

	// ---- using things in a room walked into ----------------------------------------------------
	// In a room walked into from outdoors the player is still outdoors (RemoteCell::MergeCollision);
	// its people and things are in the room's own Havok world, which the crosshair doesn't look
	// into: nothing could be talked to, opened or taken. The pick is repeated in the room's world
	// along the same line, mapped into the room. Using what it finds switches into the room first
	// (Travel, exact: nothing on screen changes), and the use follows on arrival.
	RE::ObjectRefHandle                   pendingUse;
	std::chrono::steady_clock::time_point pendingUseAt;

	// How far beyond the camera's distance from the player the room's things can be reached
	// (the engine's activation reach is about this).
	constexpr float kUseReach = 180.0f;

	void PickInRoom(RE::CrosshairPickData* a_pick, const RE::NiPoint3& a_origin, const RE::NiPoint3& a_direction)
	{
		const auto portal = Portal::Manager::ReadyPortal();
		auto*      roomWorld = remote.Cell() ? remote.Cell()->GetbhkWorld() : nullptr;
		if (!portal || !remote.merged || !remote.CollisionMerged() || !roomWorld) {
			return;
		}
		const auto found = Portal::Doors::TryCompute(*portal);
		if (!found) {
			return;
		}
		const auto&        mapping = *found;
		auto*              player = RE::PlayerCharacter::GetSingleton();
		const float        reach = kUseReach + a_origin.GetDistance(player->GetPosition() + RE::NiPoint3{ 0.0f, 0.0f, 120.0f });
		RE::NiPoint3       direction = mapping.toLinked.rotate * a_direction;
		direction.Unitize();
		const RE::NiPoint3 from = mapping.toLinked * a_origin;
		const RE::NiPoint3 to = from + direction * reach;
		const float        scale = RE::bhkWorld::GetWorldScale();
		RE::bhkPickData    pick;
		pick.rayInput.from = RE::hkVector4(from.x * scale, from.y * scale, from.z * scale, 0.0f);
		pick.rayInput.to = RE::hkVector4(to.x * scale, to.y * scale, to.z * scale, 0.0f);
		pick.rayInput.filterInfo.SetCollisionLayer(RE::COL_LAYER::kItemPick);
		if (!roomWorld->PickObject(pick) || !pick.rayOutput.HasHit()) {
			return;
		}
		auto* ref = RE::TESHavokUtilities::FindCollidableRef(*pick.rayOutput.rootCollidable);
		if (!ref || ref == player || ref->GetFormID() == portal->linkedDoor) {
			return;
		}
		const float distance = reach * pick.rayOutput.hitFraction;
		// What the world's own pick found, unless it is further away.
		auto* const raw = reinterpret_cast<std::uint8_t*>(a_pick);
		auto&       target = *reinterpret_cast<RE::ObjectRefHandle*>(raw + 0x04);
		auto&       targetActor = *reinterpret_cast<RE::ObjectRefHandle*>(raw + 0x08);
		auto&       point = *reinterpret_cast<RE::NiPoint3*>(raw + 0x10);
		if (target.get() && point.GetDistance(a_origin) < distance) {
			return;
		}
		target = ref->GetHandle();
		targetActor = ref->As<RE::Actor>() ? ref->GetHandle() : RE::ObjectRefHandle();
		point = mapping.toLinked.Invert() * (from + direction * distance);
	}

	// The far end of a door the player's use is the manager's (DoorActivateHook): a seamless
	// door, seen from the player's space. Null for any other.
	RE::TESObjectREFR* UsedPairOf(RE::TESObjectREFR* a_door)
	{
		auto* here = RE::PlayerCharacter::GetSingleton()->GetParentCell();
		auto  linked = here ? PortalLink(a_door, here) : nullptr;
		if (!linked || Portal::Doors::PortalOff(a_door->GetFormID()) || Portal::Doors::PortalOff(linked->GetFormID())) {
			return nullptr;
		}
		return linked.get();
	}

	// The door's own open or close sound (its base form's), from the door of the pair in the
	// player's space: the other one stands in a space drawn moved, or not at all, and was heard
	// from wherever its cell has it.
	void PlayDoorSound(RE::FormID a_door, RE::FormID a_linked, bool a_open)
	{
		auto* here = RE::PlayerCharacter::GetSingleton()->GetParentCell();
		for (const auto id : { a_door, a_linked }) {
			auto* door = Lookup(id);
			auto* base = door ? door->GetBaseObject() : nullptr;
			auto* form = base ? base->As<RE::TESObjectDOOR>() : nullptr;
			auto* sound = form ? (a_open ? form->openSound : form->closeSound) : nullptr;
			if (!sound || !door->Get3D() || !InPlayerSpace(door, here)) {
				continue;
			}
			RE::BSSoundHandle handle;
			if (RE::BSAudioManager::GetSingleton()->GetSoundHandle(handle, sound)) {
				handle.SetPosition(door->GetPosition());
				handle.SetObjectToFollow(door->Get3D());
				handle.Play();
			}
			return;
		}
	}

	// Open because the player or an NPC used it, so using it shuts it.
	bool ClosableDoor(RE::TESObjectREFR* a_door)
	{
		auto* linked = LinkedOf(a_door);
		return linked && Portal::DoorUse::Used(a_door->GetFormID()) && !StandsOpen(a_door, linked);
	}

	// An open doorway has no collision for the crosshair to find its door by (Doors::Open): a door
	// opened by a use is found by its doorway, which the crosshair passes through, to be shut.
	void PickOpenDoorway(RE::CrosshairPickData* a_pick, const RE::NiPoint3& a_origin, const RE::NiPoint3& a_direction)
	{
		auto*      player = RE::PlayerCharacter::GetSingleton();
		auto*      here = player->GetParentCell();
		const auto used = Portal::DoorUse::UsedDoors();
		if (used.empty() || !here) {
			return;
		}
		auto direction = a_direction;
		direction.Unitize();
		auto* const raw = reinterpret_cast<std::uint8_t*>(a_pick);
		auto&       target = *reinterpret_cast<RE::ObjectRefHandle*>(raw + 0x04);
		auto&       targetActor = *reinterpret_cast<RE::ObjectRefHandle*>(raw + 0x08);
		auto&       point = *reinterpret_cast<RE::NiPoint3*>(raw + 0x10);
		float       nearest = target.get() ? point.GetDistance(a_origin) : kUseReach + a_origin.GetDistance(player->GetPosition() + RE::NiPoint3{ 0.0f, 0.0f, 120.0f });
		RE::TESObjectREFR* found = nullptr;
		RE::NiPoint3       at;
		for (const auto id : used) {
			auto* door = Lookup(id);
			if (!door || !door->Get3D() || !InPlayerSpace(door, here) || !Portal::Doors::IsOpen(id) || !ClosableDoor(door)) {
				continue;
			}
			const auto  c = Portal::Doors::ShownQuad(door, a_origin);
			const auto  across = c[1] - c[0];
			const auto  up = c[2] - c[0];
			const auto  normal = across.Cross(up);
			const float facing = normal.Dot(direction);
			if (std::abs(facing) < 1e-4f) {
				continue;
			}
			const float distance = normal.Dot(c[0] - a_origin) / facing;
			if (distance <= 0.0f || distance >= nearest) {
				continue;
			}
			const auto  hit = a_origin + direction * distance;
			const float u = (hit - c[0]).Dot(across) / across.SqrLength();
			const float v = (hit - c[0]).Dot(up) / up.SqrLength();
			if (u < 0.0f || u > 1.0f || v < 0.0f || v > 1.0f) {
				continue;
			}
			nearest = distance;
			found = door;
			at = hit;
		}
		if (found) {
			target = found->GetHandle();
			targetActor = {};
			point = at;
		}
	}

	// PlayerCharacter's crosshair update (ID 40620) calling its pick (ID 26127) at +0x1E7.
	struct CrosshairPickHook
	{
		static void Thunk(RE::CrosshairPickData* a_pick, RE::bhkWorld* a_world, RE::NiPoint3* a_origin, RE::NiPoint3* a_direction)
		{
			func(a_pick, a_world, a_origin, a_direction);
			if (a_pick && a_origin && a_direction) {
				PickInRoom(a_pick, *a_origin, *a_direction);
				PickOpenDoorway(a_pick, *a_origin, *a_direction);
			}
		}
		static inline REL::Relocation<decltype(Thunk)> func;
	};

	// PlayerCharacter::ActivatePickRef (ID 40548) using the picked reference (ID 19796 at +0x10D).
	struct UseHook
	{
		static bool Thunk(RE::TESObjectREFR* a_ref, RE::TESObjectREFR* a_activator, std::uint8_t a_arg2, RE::TESBoundObject* a_object, std::int32_t a_count, bool a_defaultOnly)
		{
			const auto portal = Portal::Manager::ReadyPortal();
			const bool inRoom = a_ref && portal && remote.merged && remote.CollisionMerged() &&
			                    std::ranges::find(remote.Cells(), a_ref->GetParentCell()) != remote.Cells().end();
			if (inRoom && a_activator == RE::PlayerCharacter::GetSingleton()) {
				if (crossCooldown <= 0.0f) {
					crossCooldown = 1.0f;
					attachHoldoff = 3.0f;
					pendingUse = a_ref->GetHandle();
					pendingUseAt = std::chrono::steady_clock::now();
					logger::info("portal: {:08X} used in the room walked into: switching into the room first", a_ref->GetFormID());
					Portal::Travel::Request(*portal, false, 0.0f, true);
				}
				return true;
			}
			return func(a_ref, a_activator, a_arg2, a_object, a_count, a_defaultOnly);
		}
		static inline REL::Relocation<decltype(Thunk)> func;
	};

	// The actor's 3D position update (ID 37995, every frame for each actor in high process, on the
	// job threads) hangs its 3D into its cell's node for actors whenever it hangs elsewhere (ID 19165,
	// which queues the attach). A merged room's people hang directly under their cell's 3D, where the
	// scene's cull reaches them (UpdateMerged): the engine moved them back every frame, and they were
	// hung again every frame. Only UpdateMerged hangs an actor there, so that alone tells them apart,
	// without asking the manager from a job thread. One walked out into the street has a new cell
	// and is hung into it as usual.
	struct ActorHangHook
	{
		static void Thunk(RE::TESObjectCELL* a_cell, RE::TESObjectREFR* a_ref, bool a_arg3, bool a_arg4)
		{
			auto* loaded = a_cell->GetRuntimeData().loadedData;
			auto* object = a_ref->Get3D();
			if (loaded && loaded->cell3D && object && object->parent == loaded->cell3D.get()) {
				return;
			}
			func(a_cell, a_ref, a_arg3, a_arg4);
		}
		static inline REL::Relocation<decltype(Thunk)> func;
	};

	// Per frame: the use waiting for the switch into its room.
	void FinishPendingUse()
	{
		auto ref = pendingUse.get();
		if (!ref) {
			pendingUse.reset();
			return;
		}
		auto* player = RE::PlayerCharacter::GetSingleton();
		if (player->GetParentCell() == ref->GetParentCell()) {
			pendingUse.reset();
			ref->ActivateRef(player, 0, nullptr, 1, false);
		} else if (std::chrono::steady_clock::now() - pendingUseAt > std::chrono::seconds(3)) {
			pendingUse.reset();
		}
	}

	// On the thread of an NPC's door use (the AI's): the door that makes no open sound
	// (DoorUseSoundHook).
	thread_local RE::FormID silentDoor = 0;

	// Using a seamless door opens it, or shuts it again if it was opened by a use; never the
	// engine's trip through it with a loading screen (walking through the open doorway is the
	// trip). One that stands open (a city gate, set to stand open always, all doors forced open)
	// can't be shut. Also right after its lock was picked, when the engine uses the door itself.
	struct DoorActivateHook
	{
		static bool Thunk(RE::TESObjectDOOR* a_door, RE::TESObjectREFR* a_target, RE::TESObjectREFR* a_activator, std::uint8_t a_arg3, RE::TESBoundObject* a_object, std::int32_t a_count)
		{
			if (auto* linked = enabled && a_target && a_activator == RE::PlayerCharacter::GetSingleton() ? UsedPairOf(a_target) : nullptr) {
				const auto id = a_target->GetFormID();
				if (doorDriver && !a_target->IsLocked()) {
					return true;  // pushed open by walking into it (door drive), not used
				}
				if (StandsOpen(a_target, linked)) {
					logger::info("portal: door {:08X} used: stands open", id);
				} else if (Portal::DoorUse::Used(id)) {
					if (Portal::DoorUse::Shut(id)) {
						PlayDoorSound(id, linked->GetFormID(), false);
					}
				} else if (Portal::DoorUse::Use(id, linked->GetFormID())) {
					PlayDoorSound(id, linked->GetFormID(), true);
				}
				return true;
			}
			// An NPC's use of a load door is the engine's (it moves them through), and so is its open
			// sound (DoorUseSoundHook). A seamless door that is open, or opens as the NPC reaches for it
			// (NoteActorUses, which sounds it), makes none: walking through the open doorway of the
			// College of Winterhold's Arcanaeum, every NPC sounded the door opening.
			const auto id = a_target->GetFormID();
			silentDoor = enabled && a_activator != RE::PlayerCharacter::GetSingleton() && (Portal::DoorUse::StandsOpen(id) || Portal::DoorUse::Used(id)) ? id : 0;
			const bool used = func(a_door, a_target, a_activator, a_arg3, a_object, a_count);
			silentDoor = 0;
			return used;
		}
		static inline REL::Relocation<decltype(Thunk)> func;
	};

	// TESObjectDOOR::Activate (ID 17922) getting the open sound of a load door an NPC uses, at
	// +0x491. Without a handle the engine's SetPosition and Play do nothing, as when it has no voice
	// left.
	struct DoorUseSoundHook
	{
		static bool Thunk(RE::BSAudioManager* a_manager, RE::BSSoundHandle& a_handle, RE::BSISoundDescriptor* a_descriptor, std::uint32_t a_flags)
		{
			if (silentDoor) {
				return false;
			}
			return func(a_manager, a_handle, a_descriptor, a_flags);
		}
		static inline REL::Relocation<decltype(Thunk)> func;
	};

	// An automatic door sends the player through when they come near its 3D (ENGINE.md, Doors).
	// The 3D of a space shown behind a doorway stands where the doorway shows it: a cave mouth in
	// the street merged into a building came within reach of the player inside, who was taken
	// through a door of a space they weren't in. Only a door in the player's own space does that.
	struct AutoDoorHook
	{
		using Callback = void(RE::NiAVObject*, std::uint32_t, bool);

		static void Near(RE::NiAVObject* a_object, std::uint32_t a_distance, bool a_within)
		{
			if (InPlayerSpace(RE::TESObjectREFR::FindReferenceFor3D(a_object), RE::PlayerCharacter::GetSingleton()->GetParentCell())) {
				engine(a_object, a_distance, a_within);
			}
		}

		static void Thunk(RE::NiTimeController* a_controller, Callback* a_callback)
		{
			engine = a_callback;
			func(a_controller, Near);
		}
		static inline Callback*                        engine;
		static inline REL::Relocation<decltype(Thunk)> func;
	};

	// The player is about to take a_door the engine's way (its loading screen): the engine gets the
	// cells it leads into, not ones attached under our scene.
	void BeforeEngineTrip(RE::TESObjectREFR* a_door)
	{
		auto* teleport = a_door->extraList.GetByType<RE::ExtraTeleport>();
		auto  linked = teleport && teleport->teleportData ? teleport->teleportData->linkedDoor.get() : nullptr;
		auto* cell = linked ? linked->GetParentCell() : nullptr;
		// The shown space is let go before the engine goes into it: through the portal's own door,
		// or through another door into the same space (Fort Greymoor's trapdoor into the prison,
		// merged behind the wooden door below). Let go only on arrival, the cell the engine had
		// just made the player's was detached under it: its update no longer signalled the frame
		// event the next job waits for (ID 18889's, event 13), and the frame never ended.
		const auto portal = GetActive();
		if (portal && (a_door->GetFormID() == portal->sourceDoor || (cell && std::ranges::contains(remote.Cells(), cell)))) {
			attachHoldoff = 3.0f;
			Portal::Manager::ReleaseAll("player took a door into the shown space the engine's way");
		}
		// A door into a space kept out of sight leads the engine into a cell attached under our
		// scene: it is let go first.
		if (cell) {
			if (const auto kept = std::ranges::find(warm, cell, &Portal::RemoteCell::Cell); kept != warm.end()) {
				LetGoKept(kept, "player took a door into it");
				attachHoldoff = std::max(attachHoldoff, 3.0f);
			}
		}
	}

	class ActivateSink final : public RE::BSTEventSink<RE::TESActivateEvent>
	{
	public:
		RE::BSEventNotifyControl ProcessEvent(const RE::TESActivateEvent* a_event, RE::BSTEventSource<RE::TESActivateEvent>*) override
		{
			// Opened or shut (DoorActivateHook), not travelled through.
			if (a_event && a_event->objectActivated && a_event->actionRef.get() == RE::PlayerCharacter::GetSingleton() && UsedPairOf(a_event->objectActivated.get())) {
				return RE::BSEventNotifyControl::kContinue;
			}
			// The player used a door the normal way.
			if (a_event && a_event->objectActivated && a_event->actionRef.get() == RE::PlayerCharacter::GetSingleton()) {
				BeforeEngineTrip(a_event->objectActivated.get());
			}
			return RE::BSEventNotifyControl::kContinue;
		}
	} activateSink;

	// A doorway standing open while the space behind it isn't there to walk into (a stand-in: its
	// picture, the space still loading) is walked through all the same. Its door stays solid;
	// walking into it, the player is taken through the engine's way, with its loading screen.
	// Without this they could only stand at the open doorway and wait.
	//
	// A city gate onto the player's own worldspace (the view back right after a trip through it, which
	// waits for the purge, Travel) holds nobody back: its passage leads on into that worldspace's
	// low-detail copy of the city. There the player is held in the gateway, short of its plane,
	// until the city is there (seconds); a loading screen for it read worse than a short stop. Only
	// someone already well past the plane (beyond the hold's reach) or held for longer than any
	// purge takes is taken the engine's way.
	struct Pressing
	{
		RE::FormID door = 0;
		float      depth = 0.0f;
		float      held = 0.0f;  // seconds walked into it without getting nearer
	} pressing;
	float gateHeld = 0.0f;  // seconds held in a gateway in a row

	void WalkIntoStandIns(RE::PlayerCharacter* a_player, RE::TESObjectCELL* a_here, float a_delta)
	{
		// From the doorway's centre out: the door's panel plus what may stop the player short of it
		// (a city gate's arch reaches well past its panel).
		constexpr float kReach = 120.0f;
		// Held back (by the door, or anything in front of it) rather than still walking up to it.
		constexpr float kHeldSpeed = 30.0f;
		constexpr float kHeldSeconds = 0.15f;
		// A gate: where the player is held, before its panel (a capsule's width, so the body doesn't
		// reach through); someone further in than this past it was already in the copy.
		constexpr float kGateStop = 30.0f;
		constexpr float kGateDeep = 150.0f;
		// Further in than this, someone in line with the gate is elsewhere in the worldspace (beyond
		// the city's walls, under an arch further along the road), not in its passage.
		constexpr float kGateDeepMax = 600.0f;
		constexpr float kGateHoldMax = 8.0f;  // the purge waits 4 s at most, the attach follows
		RE::FormID  door = 0;
		float       depth = 0.0f;
		bool        past = false;
		bool        heldInGate = false;
		const float yaw = a_player->GetAngleZ();
		const auto  facing = RE::NiPoint3{ std::sin(yaw), std::cos(yaw), 0.0f };
		const auto  position = a_player->GetPosition();
		for (const auto& [id, standIn] : standIns) {
			auto* ref = Lookup(id);
			if (standIn.handedOver || standIn.swing < 0.5f || !ref || !ref->Get3D() || !InPlayerSpace(ref, a_here) || LockedForPlayer(ref)) {
				continue;
			}
			const auto  center = Portal::Doors::Center(ref);
			const auto  size = Portal::Doors::Size(ref);
			if (standIn.gate && !standIn.picture) {
				// The gate's outside is where the far gate's teleport puts whoever comes out (AwayFrom
				// turns with the player, so the plane could never be passed by it; the stand-in's side
				// as made faced the city when made in the frame of a trip out, before the player was
				// moved). Also within the crossing's cooldown: run straight back in after a trip out,
				// the player was through before it ended.
				auto inward = center - LinkedOf(ref)->extraList.GetByType<RE::ExtraTeleport>()->teleportData->position;
				inward.z = 0.0f;
				inward.Unitize();
				const auto  offset = position - center;
				const float d = offset.x * inward.x + offset.y * inward.y;  // < 0: in front
				const float side = std::abs(offset.x * inward.y - offset.y * inward.x);
				const float stop = -(size.halfDepth + kGateStop);
				// Feet within the opening's height: not on the wall above it, nor in a river below.
				const float bottom = center.z - size.halfHeight;
				if (side > size.halfWidth || d <= stop || d > stop + kGateDeepMax || position.z < bottom - 64.0f || position.z > center.z + size.halfHeight) {
					continue;
				}
				if (d > stop + kGateDeep || gateHeld >= kGateHoldMax) {
					door = id;
					depth = d;
					past = true;
					break;
				}
				auto held = position - inward * (d - stop);
				held.z = position.z;
				a_player->SetPosition(held, true);
				heldInGate = true;
				continue;
			}
			// Its space attached and still loading (a shop's first load, ~3.5 s): held short of the
			// doorway the same way. Let into it, the player stood against the wooden panel behind the
			// door, the camera past the doorway's picture showing that panel until the room came.
			const auto active = GetActive();
			const auto loading = active && active->sourceDoor == id && remote.Attached() ? Portal::Doors::TryCompute(*active) : std::nullopt;
			if (loading) {
				const auto  offset = position - loading->sourceCenter;
				const float d = offset.x * loading->inward.x + offset.y * loading->inward.y;  // < 0: in front
				const float side = std::abs(offset.x * loading->inward.y - offset.y * loading->inward.x);
				const float stop = -(loading->halfDepth + kGateStop);
				if (side <= loading->halfWidth && d > stop && d <= stop + kGateDeep && FeetAtDoorway(position.z, *loading)) {
					if (gateHeld >= kGateHoldMax) {
						door = id;
						depth = d;
						past = true;
						break;
					}
					auto held = position - loading->inward * (d - stop);
					held.z = position.z;
					a_player->SetPosition(held, true);
					heldInGate = true;
				}
				continue;
			}
			if (crossCooldown > 0.0f) {
				continue;
			}
			auto inward = AwayFrom(ref, position);
			inward.z = 0.0f;
			inward.Unitize();
			const auto  offset = position - center;
			const float d = offset.x * inward.x + offset.y * inward.y;  // < 0: in front
			const float side = std::abs(offset.x * inward.y - offset.y * inward.x);
			const float bottom = center.z - size.halfHeight;
			if (a_player->IsMoving() && d >= -(size.halfDepth + kReach) && side <= size.halfWidth && position.z >= bottom - 64.0f &&
				position.z <= bottom + size.halfHeight && facing.Dot(inward) > 0.5f) {
				door = id;
				depth = d;
				break;
			}
		}
		gateHeld = heldInGate ? gateHeld + a_delta : 0.0f;
		if (!past) {
			if (!door || door != pressing.door) {
				pressing = { door, depth, 0.0f };
				return;
			}
			pressing.held = depth - pressing.depth < kHeldSpeed * a_delta ? pressing.held + a_delta : 0.0f;
			pressing.depth = depth;
			if (pressing.held < kHeldSeconds) {
				return;
			}
		}
		pressing = {};
		gateHeld = 0.0f;
		crossCooldown = 1.0f;
		auto* ref = Lookup(door);
		logger::info("portal: door {:08X} walked into before the space behind it was there: taken the engine's way", door);
		BeforeEngineTrip(ref);
		Portal::Travel::ThroughDoor(ref);
	}

	class CellSink final : public RE::BSTEventSink<RE::BGSActorCellEvent>
	{
	public:
		RE::BSEventNotifyControl ProcessEvent(const RE::BGSActorCellEvent* a_event, RE::BSTEventSource<RE::BGSActorCellEvent>*) override
		{
			// The player arrived in another space (a door transition, a teleport): the engine owns the
			// cells there now. Walking from one exterior cell into the next is not that.
			const auto portal = GetActive();
			// Told late, after a seamless crossing (Travel's iDelayCellEvents): that crossing let go of
			// what was shown at the doorway already, and its arrival has attached the space walked out
			// of since. Let go again here, the street was released (~29 ms) and attached again (~13 ms)
			// two frames after every walk into a building.
			if (Portal::Travel::TellingCrossingEvents()) {
				return RE::BSEventNotifyControl::kContinue;
			}
			if (a_event && a_event->flags.all(RE::BGSActorCellEvent::CellFlag::kEnter) && portal) {
				const auto* cell = RE::TESForm::LookupByID<RE::TESObjectCELL>(a_event->cellID);
				// Through a city gate the player arrives in the portal's worldspace, not necessarily
				// in the very cell its door is in.
				const bool portalWorld = cell && portal->cell && !cell->IsInteriorCell() && !portal->cell->IsInteriorCell() &&
				                         cell->GetRuntimeData().worldSpace == portal->cell->GetRuntimeData().worldSpace;
				if (cell && (cell->IsInteriorCell() || cell == portal->cell || portalWorld)) {
					Portal::Manager::ReleaseAll("player entered another space");
				}
			}
			return RE::BSEventNotifyControl::kContinue;
		}
	} cellSink;
}

namespace Portal::Manager
{
	void Install()
	{
		const auto ini = Paths::PluginDirectory() / "SeamlessSkyrim.ini";
		enabled = ::GetPrivateProfileIntW(L"Portals", L"bEnabled", 1, ini.c_str()) != 0;
		mergeEnabled = ::GetPrivateProfileIntW(L"Portals", L"bMerge", 1, ini.c_str()) != 0;
		worldDoors = ::GetPrivateProfileIntW(L"Portals", L"bWorldDoors", 1, ini.c_str()) != 0;
		SetDoorOpenDistance(static_cast<float>(::GetPrivateProfileIntW(L"Portals", L"iDoorOpenDistance", 450, ini.c_str())));
		Portal::DoorUse::SetForce(static_cast<Portal::DoorUse::Force>(std::clamp(static_cast<int>(::GetPrivateProfileIntW(L"Portals", L"iForceDoors", 0, ini.c_str())), 0, 2)));
		Portal::Snapshot::SetPictureHeight(static_cast<int>(::GetPrivateProfileIntW(L"Portals", L"iDoorwayPictureHeight", 128, ini.c_str())));
		walkIntoRooms = ::GetPrivateProfileIntW(L"Portals", L"bWalkIntoRooms", 0, ini.c_str()) != 0;
		mergeOutdoors = ::GetPrivateProfileIntW(L"Portals", L"bMergeOutdoors", 1, ini.c_str()) != 0;
		mergeInteriors = ::GetPrivateProfileIntW(L"Portals", L"bMergeInteriors", 1, ini.c_str()) != 0;
		{
			wchar_t buffer[32]{};
			::GetPrivateProfileStringW(L"Portals", L"fDoorwayLight", L"4", buffer, static_cast<DWORD>(std::size(buffer)), ini.c_str());
			SetDoorwayLight(std::wcstof(buffer, nullptr));
			::GetPrivateProfileStringW(L"Portals", L"fStreetDoorwayLight", L"8", buffer, static_cast<DWORD>(std::size(buffer)), ini.c_str());
			SetStreetDoorwayLight(std::wcstof(buffer, nullptr));
		}
		Portal::RemoteCell::slowLoadMs = static_cast<int>(::GetPrivateProfileIntW(L"Portals", L"iSlowLoadMs", 0, ini.c_str()));
		// Diagnostics: RemoteCell::debugSkip from the start (the bridge's portal_debug sets it later).
		Portal::RemoteCell::debugSkip = static_cast<std::uint32_t>(::GetPrivateProfileIntW(L"Portals", L"iDebugSkip", 0, ini.c_str()));
		// 0 off, 1 the merged room left out whole when it can't be seen, 2 also shape by shape.
		MergedCull::SetMode(static_cast<MergedCull::Mode>(std::clamp(static_cast<int>(::GetPrivateProfileIntW(L"Portals", L"iMergedCull", 2, ini.c_str())), 0, 2)));
		// The same for the street merged into an interior, at most; off, it changes the sun's shadows
		// (see MergedCull::SetStreetMode).
		MergedCull::SetStreetMode(static_cast<MergedCull::Mode>(std::clamp(static_cast<int>(::GetPrivateProfileIntW(L"Portals", L"iMergedCullStreet", 0, ini.c_str())), 0, 2)));
		// iWarmPortals (rooms kept loaded) was replaced by iShownRooms; an ini that still has only the
		// old key keeps its count.
		const int keptBefore = static_cast<int>(::GetPrivateProfileIntW(L"Portals", L"iWarmPortals", 2, ini.c_str()));
		SetShownRooms(static_cast<int>(::GetPrivateProfileIntW(L"Portals", L"iShownRooms", keptBefore, ini.c_str())));
		pauseUnseen = ::GetPrivateProfileIntW(L"Portals", L"bPauseUnseenRooms", 1, ini.c_str()) != 0;
		liveShapeSpace = ::GetPrivateProfileIntW(L"Portals", L"bLiveShapeSpace", 1, ini.c_str()) != 0;
		doorwayAudit = ::GetPrivateProfileIntW(L"Debug", L"bDoorwayAudit", 0, ini.c_str()) != 0;
		logger::info("portal: shapes' space {}{}", liveShapeSpace ? "read off the scene graph" : "from the listing (bLiveShapeSpace=0)", doorwayAudit ? ", doorway audit on" : "");
		// Precision patches the engine's world step loop (ID 77851 + 0x407) with a pre-step hook
		// that takes its own locks for whichever world is stepped; stepping a second world in the
		// step job deadlocked the game in that hook (main thread waiting for the job, ID 35409).
		// Without stepping, NPCs behind the door don't move physically until the player is there.
		// [Portals] iStepRemoteHavok: 0 = never (NPCs behind a door hang in the air, arms out),
		// 1 = inside the engine's step job, 2 = on the main thread at the end of the frame.
		// Default: 2 with Precision loaded (see RemoteCell::StepAtEndOfFrame), else 1.
		const bool precision = ::GetModuleHandleW(L"Precision.dll") != nullptr;
		const int  step = ::GetPrivateProfileIntW(L"Portals", L"iStepRemoteHavok", -1, ini.c_str());
		const int  stepMode = step < 0 ? (precision ? 2 : 1) : step;
		const bool stepRemote = stepMode != 0;
		Portal::RemoteCell::stepInJob = stepMode == 1;
		Portal::RemoteCell::stepExterior = ::GetPrivateProfileIntW(L"Portals", L"bStepExteriorFromInside", 1, ini.c_str()) != 0;
		Portal::RemoteCell::handOverStreet = ::GetPrivateProfileIntW(L"Portals", L"bHandOverStreet", 1, ini.c_str()) != 0;
		logger::info("portal: remote Havok stepping mode {}{}", stepMode, precision ? " (Precision is loaded)" : "");
		// The hooks below patch engine code in the draw, cull, physics and travel paths. With
		// portals off they did nothing yet were all there, one more thing to clash with other
		// mods' hooks (as with Precision's in the physics step). They can't be put in later when
		// portals are switched on: the physics step's call site runs on job threads, and code
		// can't be patched safely under them. Agent sessions get them always (portals_enable).
		hooksInstalled = enabled || AgentMode::Enabled();
		if (!hooksInstalled) {
			logger::info("portal: off in {}; no hooks installed (switching on needs a restart)", ini.string());
			return;
		}
		// Before anything asks whether a room can be merged (Mergeable).
		::Render::Backend::Install();
		Portal::RemoteCell::InstallStepHook(stepRemote);
		Portal::RemoteCell::InstallGridHook();
		Portal::Render::Install();
		Portal::Render::Prewarm();
		Portal::Snapshot::Prewarm();
		Portal::Travel::Install();
		Portal::CullingProcess::Install();
		Portal::CameraLimit::Install();
		Portal::StreetLOD::Install();
		Portal::WaterReflections::Install();
		Portal::WeatherSounds::Install();
		MergedCull::Install();
		Portal::Doors::InstallPromptHook(::GetPrivateProfileIntW(L"Portals", L"bPromptNamesDoor", 1, ini.c_str()) != 0);
		RE::ScriptEventSourceHolder::GetSingleton()->AddEventSink<RE::TESActivateEvent>(&activateSink);
		{
			REL::Relocation<std::uintptr_t> vtable{ RE::VTABLE_TESObjectDOOR[0] };
			DoorActivateHook::func = vtable.write_vfunc(0x37, DoorActivateHook::Thunk);
			REL::Relocation<std::uintptr_t> soundSite{ REL::RelocationID(17521, 17922), REL::Relocate(0x47F, 0x491) };
			Hooks::RequireCall(soundSite.address(), REL::RelocationID(66404, 67666), "portal: an NPC's door sound");
			DoorUseSoundHook::func = SKSE::GetTrampoline().write_call<5>(soundSite.address(), DoorUseSoundHook::Thunk);
		}
		{
			REL::Relocation<std::uintptr_t> pickSite{ REL::RelocationID(39534, 40620), Hooks::Offset(0x214, 0x1D5, 0x1D5, 0x1E7) };
			Hooks::RequireCall(pickSite.address(), REL::RelocationID(25591, 26127), "portal: crosshair pick");
			CrosshairPickHook::func = SKSE::GetTrampoline().write_call<5>(pickSite.address(), CrosshairPickHook::Thunk);
			REL::Relocation<std::uintptr_t> useSite{ REL::RelocationID(39471, 40548), REL::Relocate(0x135, 0x10D) };
			Hooks::RequireCall(useSite.address(), REL::RelocationID(19369, 19796), "portal: use of the picked reference");
			UseHook::func = SKSE::GetTrampoline().write_call<5>(useSite.address(), UseHook::Thunk);
			REL::Relocation<std::uintptr_t> hangSite{ REL::RelocationID(36970, 37995), REL::Relocate(0x298, 0x279) };
			Hooks::RequireCall(hangSite.address(), REL::RelocationID(18683, 19165), "portal: actor hung into its cell");
			ActorHangHook::func = SKSE::GetTrampoline().write_call<5>(hangSite.address(), ActorHangHook::Thunk);
			REL::Relocation<std::uintptr_t> autoDoorSite{ REL::RelocationID(17532, 17934), 0xE4 };
			Hooks::RequireCall(autoDoorSite.address(), REL::RelocationID(39141, 40200), "portal: automatic door's distance callback");
			AutoDoorHook::func = SKSE::GetTrampoline().write_call<5>(autoDoorSite.address(), AutoDoorHook::Thunk);
		}
		// Not CommonLib's AsBGSActorCellEventSource: it says +0x2D8 for every AE before 1.7.99, but
		// before 1.6.629 the source is at +0x2D0 as on SE (read off a 1.6.353 player), and its lock
		// read 8 bytes off never came free: the game hung before the main menu.
		auto* player = RE::PlayerCharacter::GetSingleton();
		auto* cellEvents = reinterpret_cast<RE::BSTEventSource<RE::BGSActorCellEvent>*>(reinterpret_cast<std::uintptr_t>(player) + Hooks::Offset(0x2D0, 0x2D0, 0x2D8, 0x2E0));
		cellEvents->AddEventSink(&cellSink);
		logger::info("portal: manager installed, {} ({})", enabled ? "enabled" : "disabled", ini.string());
	}

	bool HooksInstalled()
	{
		return hooksInstalled;
	}

	void SetEnabled(bool a_enabled)
	{
		if (a_enabled && !hooksInstalled) {
			logger::warn("portal: can't be switched on in this session (off in the ini at startup)");
			return;
		}
		enabled = a_enabled;
		logger::info("portal: {}", enabled ? "enabled" : "disabled");
	}

	bool Enabled()
	{
		return enabled;
	}

	namespace
	{
		// Someone who walked out of the merged room: their 3D must not stay under its (moved)
		// cell, or it is drawn tens of thousands of units away until the engine happens to
		// rebuild it; out on the street they were invisible for a second. It goes into the
		// actors' node of the cell they are in now. Also while the room is paused: they walk on.
		void ReturnLeavers(MergedRoom& a_room, const Portal::RemoteCell& a_space)
		{
			std::erase_if(a_room.actors, [&](auto& a_entry) {
				auto& [object, holder] = a_entry;
				auto* owner = object->GetUserData();
				auto* cell = owner ? owner->GetParentCell() : nullptr;
				if (!cell || std::ranges::find(a_space.Cells(), cell) != a_space.Cells().end()) {
					return false;
				}
				auto* loaded = cell->GetRuntimeData().loadedData;
				auto* cellNode = loaded && loaded->cell3D ? loaded->cell3D->AsNode() : nullptr;
				auto* mergedNode = holder->parent;
				if (cellNode && mergedNode && object->parent == mergedNode) {
					// The same slot as the holder's in its own cell (the node of the actors).
					std::uint32_t slot = 0;
					for (auto& child : mergedNode->GetChildren()) {
						if (child.get() == holder.get()) {
							break;
						}
						++slot;
					}
					auto* actors = slot < cellNode->GetChildren().size() && cellNode->GetChildren()[slot] ? cellNode->GetChildren()[slot]->AsNode() : nullptr;
					if (actors) {
						mergedNode->DetachChild(object.get());
						actors->AttachChild(object.get(), true);
						RE::NiUpdateData update;
						object->Update(update);
					}
				}
				return true;
			});
		}

		void UpdateMerged(MergedRoom& a_room, Portal::RemoteCell& a_space, const Active& a_portal, int a_slot, bool a_wanted, float a_delta,
			std::vector<MergedCull::Room>& a_culls);
		void EndMerged(MergedRoom& a_room, int a_slot);
		void SetShownCells(bool a_shown);
		bool DoorShut();
		void PublishRooms();
		void ForgetSpaces();
		void AuditMergedRooms(float a_delta);
		void TakeBeside(const RE::TESObjectCELL* a_cell);
		void HideBesideOf(const RE::TESObjectCELL* a_cell, std::string_view a_why);
		bool DemoteShown(RE::TESObjectCELL* a_here, const Active& a_portal);
		void UpdateBeside(RE::TESObjectCELL* a_here, float a_delta, std::vector<MergedCull::Room>& a_culls);
		Portal::RemoteCell* KeptSpace(const RE::TESObjectCELL* a_cell);
		void UpdateGateMask(RE::TESObjectCELL* a_here);
	}

	namespace
	{
		void ReleaseWarm(std::string_view a_reason)
		{
			while (!warm.empty()) {
				LetGoKept(warm.begin(), a_reason);
			}
		}

		// The interiors to keep warm: the nearest of warmTargets within a_reach, as many as there is
		// room for beside the shown space, not that one.
		std::vector<RE::FormID> WarmWanted(float a_reach)
		{
			std::vector<RE::FormID> wanted;
			const auto              shown = GetActive();
			for (const auto& target : warmTargets) {
				if (std::cmp_greater_equal(wanted.size() + 1, shownRoomsSetting)) {
					break;
				}
				if (target.distance <= a_reach && (!shown || shown->cell->GetFormID() != target.cell)) {
					wanted.push_back(target.cell);
				}
			}
			return wanted;
		}

		// How far the nearest door into a_cell was at the last scan (beyond any reach if none was).
		float WarmDistanceOf(RE::FormID a_cell)
		{
			const auto target = std::ranges::find(warmTargets, a_cell, &WarmTarget::cell);
			return target != warmTargets.end() ? target->distance : FLT_MAX;
		}

		// The same by Rank: which of two rooms is kept.
		float WarmRankOf(RE::FormID a_cell)
		{
			const auto target = std::ranges::find(warmTargets, a_cell, &WarmTarget::cell);
			return target != warmTargets.end() ? target->rank : FLT_MAX;
		}

		std::vector<Portal::RemoteCell>::iterator LetGoWarm(std::vector<Portal::RemoteCell>::iterator a_space, std::string_view a_why)
		{
			return LetGoKept(a_space, a_why);
		}

		// A kept room of the space the player walked out of, out of sight and still, but attached. Let
		// go on walking into a building, the engine freed their references' 3D within seconds, and
		// walking out again each was attached anew (a 26 ms frame) and loaded from disk for seconds
		// before its doorway showed it (Arcadia's Cauldron after a visit to Belethor's: 4.7 s).
		void Park(Portal::RemoteCell& a_space)
		{
			if (a_space.merged) {
				// Hung under the world's root or into the interior left, it would be moved along with
				// that space when it is merged into the one walked into.
				HideBesideOf(a_space.Cell(), "player is in another space");
				a_space.Unmerge();
				a_space.SetParked(false);
				logger::info("portal: {} kept behind its door while the player is in another space", Probe::DescribeCell(a_space.Cell()));
			}
			a_space.SetPaused(true);
		}

		void ParkWarm()
		{
			for (auto& space : warm) {
				Park(space);
				space.keptAway = 0.0f;
			}
		}

		// The rooms kept behind the doors of the space walked out of stay for as long as that space is
		// shown behind the door come in through, and this long after (it is attached a moment after
		// the arrival): deep in the building, or gone on into another space, they are let go.
		constexpr float kKeptAwaySeconds = 5.0f;

		void UpdateWarm(RE::TESObjectCELL* a_here, float a_delta)
		{
			if (shownRoomsSetting <= 1) {
				if (!warm.empty()) {
					ReleaseWarm("none kept");
				}
				return;
			}
			const auto hereSpace = SpaceOf(a_here);
			const auto shownSpace = remote.Attached() ? SpaceOf(remote.Cell()) : 0;
			// A room of the space walked out of that this one has a door into too is this one's now.
			for (auto& space : warm) {
				if (space.keptBehind != hereSpace && std::ranges::contains(warmTargets, space.Cell()->GetFormID(), &WarmTarget::cell)) {
					space.keptBehind = hereSpace;
				}
			}
			// Fewer kept than before (changed in the menu): the farthest go first, and those of the
			// space walked out of (no door here, ranked last) before any.
			while (std::cmp_greater_equal(warm.size(), shownRoomsSetting)) {
				LetGoWarm(std::ranges::max_element(warm, {}, [](const Portal::RemoteCell& a_space) { return WarmRankOf(a_space.Cell()->GetFormID()); }),
					"fewer kept");
			}
			for (auto it = warm.begin(); it != warm.end();) {
				if (!it->Healthy()) {
					it = LetGoWarm(it, "no longer attached under its scene");
				} else if (it->keptBehind != hereSpace) {
					it->keptAway = it->keptBehind == shownSpace ? 0.0f : it->keptAway + a_delta;
					if (it->keptAway > kKeptAwaySeconds) {
						it = LetGoWarm(it, "player is away from the space it opens on");
					} else {
						Park(*it);
						it->Update(a_delta);  // paused: only what is still loading
						++it;
					}
				} else if (WarmDistanceOf(it->Cell()->GetFormID()) > warmReach + kWarmMargin) {
					it = LetGoWarm(it, "out of reach");
				} else {
					// Merged beside the shown one and seen, it is drawn; any other kept room is out of sight.
					const auto beside = std::ranges::find(besideRooms, it->Cell(), &BesideRoom::cell);
					it->SetPaused(pauseUnseen && (beside == besideRooms.end() || beside->paused));
					it->Update(a_delta);
					++it;
				}
			}
			const auto kept = [](RE::FormID a_cell) {
				return std::ranges::any_of(warm, [&](const Portal::RemoteCell& a_space) { return a_space.Cell()->GetFormID() == a_cell; });
			};
			const auto wanted = WarmWanted(warmReach);
			const auto next = std::ranges::find_if(wanted, [&](RE::FormID a_cell) { return !kept(a_cell) && !(a_cell == failedCell && failedCooldown > 0.0f); });
			if (next == wanted.end() || (warmAttachTimer -= a_delta) > 0.0f || attachHoldoff > 0.0f) {
				return;
			}
			// The space shown, or about to be, loads first.
			if (const auto portal = GetActive(); portal && !(remote.Healthy() && remote.FullyLoaded())) {
				return;
			}
			auto* cell = RE::TESForm::LookupByID<RE::TESObjectCELL>(*next);
			if (!cell) {
				return;
			}
			// No room: the farthest kept room makes way, only for a door clearly nearer than its own.
			// Running along a street the order changes all the time; let go for every change, rooms
			// were attached and let go again a fifth of a second later.
			if (std::cmp_greater_equal(warm.size() + 1, shownRoomsSetting)) {
				const auto farthest = std::ranges::max_element(warm, {}, [](const Portal::RemoteCell& a_space) { return WarmRankOf(a_space.Cell()->GetFormID()); });
				if (farthest == warm.end() || WarmRankOf(*next) + kSwitchMargin >= WarmRankOf(farthest->Cell()->GetFormID())) {
					return;
				}
				LetGoWarm(farthest, "a nearer door");
			}
			warmAttachTimer = kWarmAttachSeconds;
			const auto         started = std::chrono::steady_clock::now();
			Portal::RemoteCell space;
			bool attachedKept = false;
			{
				const Perf::Scope scope("attach kept");
				attachedKept = space.Attach(cell, false, false);
			}
			if (attachedKept) {
				logger::info("portal: attached {} out of sight behind its door ({:.1f} ms)", Probe::DescribeCell(cell),
					std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - started).count());
				space.keptBehind = hereSpace;
				warm.push_back(std::move(space));
			} else {
				failedCell = *next;
				failedCooldown = kRetryCooldown;
				logger::info("portal: could not attach {} out of sight", Probe::DescribeCell(cell));
			}
		}
	}

	// The space shown behind the portal's door let go; the ones kept warm stay.
	void ReleaseShown(std::string_view a_reason, float a_holdoff = 0.0f, bool a_handOver = false);

	namespace
	{
		// The doors NPCs reached for (NpcTravel's door idle, on the AI's threads) open: a seamless
		// door, not a marker, its far end known.
		void NoteActorUses()
		{
			for (const auto id : Portal::DoorUse::TakeActorUses()) {
				auto* door = Lookup(id);
				auto* linked = LinkedOf(door);
				auto* base = door ? door->GetBaseObject() : nullptr;
				const bool locked = door && door->IsLocked() && Portal::DoorUse::GetForce() != Portal::DoorUse::Force::kAllOpen;
				if (!linked || !base || static_cast<RE::TESObject*>(base)->IsMarker() || locked || Doors::PortalOff(id) || Doors::PortalOff(linked->GetFormID()) ||
				    Doors::LiesFlat(door) || Doors::LiesFlat(linked)) {
					continue;
				}
				// One standing open (a city gate, set to stand open) may still be swinging open, short of
				// what the AI is told is open: reached for, it was sounded opening again.
				if (Portal::DoorUse::Use(id, linked->GetFormID()) && !StandsOpen(door, linked)) {
					PlayDoorSound(id, linked->GetFormID(), true);
				}
			}
		}

		// Both doors of every pair standing (nearly) open, for the AI: an NPC walks through those
		// without reaching for the door.
		void PublishOpenDoors()
		{
			constexpr float         kOpen = 0.9f;
			std::vector<RE::FormID> doors;
			const auto              add = [&](RE::FormID a_door, RE::FormID a_linked) {
				doors.push_back(a_door);
				doors.push_back(a_linked);
			};
			if (const auto portal = GetActive()) {
				if (remote.merged ? primaryRoom->swing >= kOpen : openDoor.door == portal->sourceDoor && openDoorSwing >= kOpen) {
					add(portal->sourceDoor, portal->linkedDoor);
				}
			}
			for (const auto& beside : besideRooms) {
				if (beside.state->swing >= kOpen) {
					add(beside.sourceDoor, beside.linkedDoor);
				}
			}
			for (const auto& [id, standIn] : standIns) {
				if (!standIn.handedOver && standIn.swing >= kOpen) {
					add(id, standIn.linked);
				}
			}
			Portal::DoorUse::PublishOpen(std::move(doors));
		}
	}

	void ReleaseAll(std::string_view a_reason, float a_holdoff, bool a_handOver, bool a_keepRooms)
	{
		{
			const Perf::Scope scope("release kept");
			if (a_keepRooms) {
				ParkWarm();
			} else {
				ReleaseWarm(a_reason);
			}
		}
		// A room behind another door is attached a moment after a crossing, not in its frame, long
		// as that is (the first walk out after loading a game: 3-14 ms of it).
		warmAttachTimer = kWarmAttachSeconds;
		const Perf::Scope scope("release shown");
		ReleaseShown(a_reason, a_holdoff, a_handOver);
	}

	void ReleaseShown(std::string_view a_reason, float a_holdoff, bool a_handOver)
	{
		attachHoldoff = std::max(attachHoldoff, a_holdoff);
		if (!remote.Attached() && !GetActive()) {
			return;
		}
		lastEvent = std::format("released: {}", a_reason);
		const auto started = std::chrono::steady_clock::now();
		struct Timing
		{
			std::chrono::steady_clock::time_point started;
			~Timing() { logger::info("portal: release took {:.1f} ms", std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - started).count()); }
		} timing{ started };
		logger::info("portal: {}", lastEvent);
		shuttingToRelease = false;
		CloseDoor();
		ClosePassage();
		if (remote.merged) {
			const Perf::Scope scope("release: end merged");
			EndMerged(*primaryRoom, 0);
		}
		primaryRoom = std::make_unique<MergedRoom>();
		Portal::StreetLOD::Hide();
		SetActive(std::nullopt);
		SetShownCells(false);
		// The camera casts into the space's Havok world until the next update sets it again: on
		// loading a save the camera moved before that, into the world of a cell already unloaded.
		Portal::CameraLimit::ClearMergedRoom();
		remote.Release(a_handOver);
		PublishRooms();
	}

	void ForgetDoors()
	{
		DropStandIns();
		for (const auto& [door, left] : letGo) {
			Portal::Doors::Unswing(door);
		}
		letGo.clear();
		standInDoors.clear();
		standInScanTimer = 0.0f;
		standInScanCell = nullptr;
		standInScanMerged = nullptr;
		Portal::DoorUse::Clear();
	}

	float OutdoorSunlightScale()
	{
		const auto* outdoors = OutdoorImageSpace();
		return outdoors ? outdoors->hdr.sunlightScale : 1.0f;
	}

	const RE::ImageSpaceBaseData* OutdoorToneData()
	{
		return OutdoorImageSpace();
	}

	void Update(float a_delta)
	{
		renderThread = ::GetCurrentThreadId();
		ForgetSpaces();
		AuditMergedRooms(a_delta);
		approachLimit.reset();
		Portal::Doors::UpdatePrompt();
		ExpireLetGo(a_delta);
		if (pendingUse) {
			FinishPendingUse();
		}
		static float forgetTimer = 0.0f;
		if ((forgetTimer -= a_delta) <= 0.0f) {
			forgetTimer = 5.0f;
			Doors::ForgetUnloaded();
		}
		failedCooldown -= a_delta;
		crossCooldown -= a_delta;
		attachHoldoff -= a_delta;
		{
			// The street walked in from is attached a few frames after the arrival, and takes the cells
			// the engine left attached for it. If none comes (its door switched off, the portals too),
			// they go back to how the engine leaves a street.
			static float gridKept = 0.0f;
			gridKept = Portal::RemoteCell::GridKept() ? gridKept + a_delta : 0.0f;
			if (gridKept > 3.0f) {
				Portal::RemoteCell::DropKeptGrid();
			}
		}
		{
			// Community Shaders' skylighting starts afresh around the street (its probes are kept by
			// position, and the player's jumps from the interior's coordinates to the street's) and
			// fades in over seconds: the street under roofs and porches was far too bright, darkening
			// slowly. A load door hides that behind its loading screen; here it is settled at once.
			auto*       cell = RE::PlayerCharacter::GetSingleton()->GetParentCell();
			static bool wasInside = false;
			const bool  inside = cell && cell->IsInteriorCell();
			if (cell && wasInside && !inside) {
				::Render::Backend::SettleSkylighting();
			}
			if (cell) {
				wasInside = inside;
			}
		}
		if (!enabled) {
			DropStandIns();
			ReleaseAll("disabled");
			Portal::DoorUse::Clear();
			// Otherwise only cleared at the end of an enabled frame: switched off in a doorway, the
			// blended image space and the camera's stop at the door plane stayed.
			ClearTone();
			Portal::CameraLimit::ClearPlane();
			Portal::CameraLimit::ClearFirstPersonStop();
			Portal::CameraLimit::ClearMergedRoom();
			return;
		}
		auto* player = RE::PlayerCharacter::GetSingleton();
		auto* here = player ? player->GetParentCell() : nullptr;
		if (!here) {
			return;
		}
		if (!here->IsInteriorCell() && Portal::RemoteCell::PersistentToHang()) {
			Portal::RemoteCell::HangHandedPersistent();
		}
		if (remote.Attached() && !remote.Healthy()) {
			ReleaseShown("remote cell no longer attached under the portal");
		}

		TrackHeading(player->GetPosition());
		NoteActorUses();
		for (const auto& [door, linked] : Portal::DoorUse::Update(a_delta)) {
			PlayDoorSound(door, linked, false);
		}
		const auto candidate = CandidateDoor(player, a_delta);
		if (const auto portal = GetActive()) {
			auto*       door = Lookup(portal->sourceDoor);
			auto*       linkedDoor = Lookup(portal->linkedDoor);
			const float reach = door && linkedDoor ? Reach(player->GetPosition(), door, linkedDoor) : FLT_MAX;
			// Another door into the same space counts too (an inn's kitchen door next to its front
			// door): the space is placed by the door pair, so it has to be the nearest door's.
			const bool  better = candidate && (candidate->cell != portal->cell || candidate->door->GetFormID() != portal->sourceDoor) &&
			                     candidate->rank + kSwitchMargin < (door && linkedDoor ? Rank(player->GetPosition(), door, linkedDoor) : FLT_MAX);
			// A shop closing for the night locks its door.
			const bool  off = Portal::Doors::PortalOff(portal->sourceDoor) || Portal::Doors::PortalOff(portal->linkedDoor);
			const bool  locked = door && LockedForPlayer(door);
			const char* end = reach > ReleaseRadius() ? "player walked away" : better ? "a closer door" : locked ? "door locked" :
			                  off                         ? "portal switched off for this door" :
			                                                nullptr;
			// Walking in a room walked into, the player stands on its copied collision: it isn't let
			// go under them. Approach switches into the room before the portal's reach ends.
			if (playerInRoom && remote.CollisionMerged()) {
				end = nullptr;
			}
			// A door a stand-in will hold open is let go open, to be taken over where it is: swung shut
			// first, it swung open again right after. A door out of a building has no stand-in
			// (StreetShownLive): let go open, it stood shut the next frame. It swings shut first, and
			// the next door's space comes only after. Its use is cut short only at the release: back
			// in reach while it swings, it swings open again and the portal stays.
			const bool wanted = door && linkedDoor && !off && !locked && Wanted(door, linkedDoor);
			const bool handOver = wanted && !StreetShownLive(door, Outdoors(linkedDoor));
			const bool shutFirst = end && wanted && !handOver;
			if (shutFirst != std::exchange(shuttingToRelease, shutFirst)) {
				// Read by the route riften-orphanage-door-bounce's checks.
				logger::info("portal: door {:08X} {}", portal->sourceDoor,
					shutFirst ? std::format("swings shut before its space is let go ({})", end) :
					            std::format("keeps its space{}", wanted ? ": swings open again" : ""));
				if (shutFirst ? !DoorShut() : wanted) {
					PlayDoorSound(portal->sourceDoor, portal->linkedDoor, !shutFirst);
				}
			}
			doorWanted = wanted && !shutFirst;
			if (end && (DoorShut() || handOver || reach > ReleaseRadius() + kForceReleaseBeyond)) {
				shuttingToRelease = false;
				if (!handOver) {
					// Left in use, it swung open by itself when its space was attached again within the
					// use's seconds.
					Portal::DoorUse::Shut(portal->sourceDoor);
				}
				if (better && candidate->cell == portal->cell && !remote.merged) {
					// The other door leads into the same space, which is attached already: only the
					// door pair changes. Let go and attached again, the doorway was empty for a third
					// of a second, every time the player walked between a shop's two doors.
					CloseDoor();
					SetActive(Active{ candidate->door->GetFormID(), candidate->linkedDoor, portal->cell, portal->generation });
					doorWanted = false;  // the other door's, until the next frame decides for this one
					// The street's distant land is placed by the door pair, as at the attach: kept, it
					// stood where the first door's pair put it, off the street seen through this one.
					if (const auto mapping = Doors::TryCompute(*GetActive()); mapping && here->IsInteriorCell() && !portal->cell->IsInteriorCell()) {
						Portal::StreetLOD::Show(portal->cell, mapping->toLinked, false);
					}
					lastEvent = std::format("switched to door {:08X} into the same space", candidate->door->GetFormID());
					logger::info("portal: {}", lastEvent);
				} else if (!(better && DemoteShown(here, *portal))) {
					ReleaseShown(end);
				}
			}
		}
		// Before the portal's own door handling: a door a stand-in held is handed over this frame.
		UpdateStandIns(player, here, a_delta);
		WalkIntoStandIns(player, here, a_delta);
		if (!GetActive() && candidate && attachHoldoff <= 0.0f && !(candidate->cell->GetFormID() == failedCell && failedCooldown > 0.0f) && Portal::RemoteCell::Read(candidate->cell)) {
			const auto attachStarted = std::chrono::steady_clock::now();
			bool       attached = false;
			if (const auto kept = std::ranges::find(warm, candidate->cell, &Portal::RemoteCell::Cell); kept != warm.end()) {
				// Attached out of sight already (UpdateWarm): only its light scene becomes the drawn one.
				// Merged beside the shown one already, it is drawn on as it was.
				TakeBeside(candidate->cell);
				std::swap(remote, *kept);
				warm.erase(kept);
				remote.SetParked(false);
				remote.SetPaused(false);
				remote.Show();
				attached = true;
				logger::info("portal: {} was kept behind its door{}", Probe::DescribeCell(candidate->cell), remote.FullyLoaded() ? ", loaded" : ", still loading");
			} else {
				const Perf::Scope scope("attach");
				attached = remote.Attach(candidate->cell, here->IsInteriorCell() && Mergeable(here, candidate->cell));
			}
			logger::info("portal: attach took {:.1f} ms", std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - attachStarted).count());
			if (attached) {
				SetActive(Active{ candidate->door->GetFormID(), candidate->linkedDoor, candidate->cell, remote.Generation() });
				// Decided for this door from the next frame on; kept from the last portal's (an inn's
				// door standing open), a shut door swung open for a moment as its space came.
				doorWanted = false;
				lastEvent = std::format("activated door {:08X} -> {}", candidate->door->GetFormID(), Probe::DescribeCell(candidate->cell));
				// Loaded behind a door, the engine faded the space's references in as they came:
				// the street opened with its market stalls missing for a fifth of a second.
				for (auto* cell : remote.Cells()) {
					NpcTravel::ShowAtOnce(cell, kShowAtOnceSeconds);
				}
				// Indoors, the street's distant LOD is placed for it from now on, not from the merge:
				// the engine's own update at the crossing, centred on the interior, showed the low LOD
				// town and land in the street's houses for the half second the portal's picture was
				// drawn before the merge.
				if (const auto mapping = Doors::TryCompute(*GetActive()); mapping && here->IsInteriorCell() && !candidate->cell->IsInteriorCell()) {
					Portal::StreetLOD::Show(candidate->cell, mapping->toLinked, false);
				}
			} else {
				failedCell = candidate->cell->GetFormID();
				failedCooldown = kRetryCooldown;
				lastEvent = std::format("could not attach {}", Probe::DescribeCell(candidate->cell));
			}
			logger::info("portal: {}", lastEvent);
		}
		UpdateWarm(here, a_delta);
		std::vector<MergedCull::Room> culls;
		if (const auto portal = GetActive()) {
			remote.Update(a_delta);
			// Also while the door is still swinging shut after the portal stopped being ready.
			if (const auto mapping = Doors::TryCompute(*portal); mapping && ((ActivePortal() && !MergePending()) || (openDoor.door == portal->sourceDoor && openDoorSwing > 0.0f))) {
				OpenDoor(Lookup(portal->sourceDoor), mapping->inward, a_delta);
			}
			// Loaded from further out than usual (farActivate), the space is only merged where it would
			// have been loaded: the street merged into an interior is drawn whole, seen or not (it
			// casts the sun's shadows, MergedCull), 2.6 ms a frame in Honningbrew Meadery's cellar.
			auto*      shownDoor = Lookup(portal->sourceDoor);
			const bool closeBy = shownDoor && player->GetPosition().GetDistance(shownDoor->GetPosition()) <= NearRadius();
			const bool mergeable = !remote.merged && closeBy && remote.Healthy() && remote.FullyLoaded() && Mergeable(here, portal->cell);
			// Not while the player is held at the doorway (WalkIntoStandIns): the picture is for later
			// visits, the room is wanted now.
			const bool waiting = WaitForPicture(*portal, mergeable) && gateHeld <= 0.0f;
			if (mergeable && !waiting) {
				CloseDoor();
				try {
					FrameHooks::CaptureEventFrames(L"merge", 40);
					const auto mergeStarted = std::chrono::steady_clock::now();
					const auto placement = PlacementOf(*portal, Doors::Compute(*portal));
					const auto toSource = placement.toSource;
					const Perf::Scope scope("merge");
					std::size_t       children = 0;
					auto*             parent = here->IsInteriorCell() && portal->cell->IsInteriorCell() ? InteriorBranch(Lookup(portal->sourceDoor), children) : nullptr;
					const auto        result = remote.Merge(placement, parent);
					Reveal(*primaryRoom, remote, portal->sourceDoor);
					if (walkIntoRooms && !MergedOutdoors()) {
						MergeRoomCollision(*portal, here->GetbhkWorld());
					}
					if (MergedOutdoors()) {
						MergeLOD(toSource, Lookup(portal->sourceDoor));
					}
					// The room's lights, still in the engine's scene from when it was the player's
					// space (walked out of it just now), into the portal's before the first frame:
					// adopted only in the next Update, the room was drawn once without them.
					remote.Update(0.0f);
					// The merged space's doors that stand open, open in the merge's own frame: the
					// stand-ins ran before it this frame, when those doors weren't in view yet.
					UpdateStandIns(player, here, 0.0f);
					logger::info("portal: merge took {:.1f} ms", std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - mergeStarted).count());
					logger::info("portal: merged {} into the world ({})", Probe::DescribeCell(portal->cell), result.dump());
				} catch (const std::exception& e) {
					logger::warn("portal: merge failed: {}", e.what());
				}
			}
			if (remote.merged) {
				PublishRooms();
				UpdateMerged(*primaryRoom, remote, *portal, 0, doorWanted, a_delta, culls);
				if (remote.CollisionMerged() && (Portal::RemoteCell::debugSkip & 8192)) {
					remote.ClearStandIns();  // diagnostics: without stand-ins
				} else if (const auto mapping = Doors::TryCompute(*portal); mapping && remote.CollisionMerged()) {
					remote.UpdateStandIns(mapping->toLinked.Invert(), here->GetbhkWorld());
				}
			}
			approachLimit = Approach(player, *portal, a_delta);
		}
		UpdateGateMask(here);
		UpdateBeside(here, a_delta, culls);
		MergedCull::Set(std::move(culls));
		PublishRooms();
		// The hold lasts only as long as Approach asks for it, frame by frame: left on by a path that
		// didn't close the passage (walking off it sideways, a crossing), the player walked on with
		// no gravity.
		UpdateArrivalHold(player, a_delta);
		if (!std::exchange(passageHeldThisFrame, false)) {
			HoldPassageHeight(player, false);
		}
		{
			// Merged, the room is drawn at the door (RemoteCell::Merge moves its 3D by the inverse
			// door mapping) while its Havok world stays where the cell has it.
			const auto      portal = ReadyPortal();
			RE::NiTransform toPhysics;
			std::optional<LightOcclusion::RoomDoor> roomDoor;
			if (const auto mapping = portal ? Doors::TryCompute(*portal) : std::nullopt) {
				roomDoor = LightOcclusion::RoomDoor{ mapping->toLinked * mapping->sourceCenter, mapping->toLinked.rotate * mapping->inward, mapping->halfWidth, mapping->halfHeight };
				if (remote.merged) {
					toPhysics = mapping->toLinked;
				}
			}
			if (portal && remote.merged) {
				// Lit from its own light scene by the patched Community Shaders, which the engine
				// doesn't cull or fade for this view.
				LightScene::PrepareForView();
			}
			auto* remoteCell = portal ? remote.Cell() : nullptr;
			LightOcclusion::SetWorld(0, remoteCell ? remoteCell->GetbhkWorld() : nullptr, toPhysics, roomDoor,
				remoteCell && remoteCell->IsInteriorCell());
			// Each room merged beside it in its own Havok world, from its own door.
			for (int slot = 1; slot < ::Render::Backend::kMaxMergedRooms; ++slot) {
				const auto beside = std::ranges::find(besideRooms, slot, &BesideRoom::slot);
				auto*      space = beside != besideRooms.end() ? KeptSpace(beside->cell) : nullptr;
				const auto mapping = space ? Doors::TryCompute(Active{ beside->sourceDoor, beside->linkedDoor, beside->cell, space->Generation() }) : std::nullopt;
				if (!mapping) {
					LightOcclusion::SetWorld(slot, nullptr);
					continue;
				}
				LightOcclusion::SetWorld(slot, beside->cell->GetbhkWorld(), mapping->toLinked,
					LightOcclusion::RoomDoor{ mapping->toLinked * mapping->sourceCenter, mapping->toLinked.rotate * mapping->inward, mapping->halfWidth, mapping->halfHeight }, true);
			}
		}
		SetShownCells(remote.merged || ActivePortal().has_value());
		if (const auto portal = ReadyPortal()) {
			std::vector<NpcTravel::Doorway> doorways{ { *portal, remote.Cells() } };
			for (const auto& beside : besideRooms) {
				if (const auto* space = KeptSpace(beside.cell); space && !beside.paused) {
					doorways.push_back({ Active{ beside.sourceDoor, beside.linkedDoor, beside.cell, space->Generation() }, space->Cells() });
				}
			}
			NpcTravel::Update(doorways);
		} else {
			NpcTravel::Reset();
		}
		{
			std::vector<ItemTravel::Doorway> doorways;
			if (const auto portal = ReadyPortal(); portal && remote.merged) {
				doorways.push_back({ *portal, &remote, primaryRoom->swing >= kPassableSwing });
			}
			for (const auto& beside : besideRooms) {
				if (auto* space = KeptSpace(beside.cell); space && space->merged && !beside.paused) {
					doorways.push_back({ Active{ beside.sourceDoor, beside.linkedDoor, beside.cell, space->Generation() }, space, beside.state->swing >= kPassableSwing });
				}
			}
			ItemTravel::Update(doorways, a_delta);
		}
		UpdateImageSpace();
		bool planeSet = false;
		bool stopSet = false;
		bool roomSet = false;
		if (const auto portal = ReadyPortal()) {
			const auto mapping = Doors::TryCompute(*portal);
			// Merged, a room or the street, the third-person camera can be in it: drawn as the
			// space it is in (UpdateMerged's cameraInside), it collides with that space.
			if (mapping && remote.merged) {
				Portal::CameraLimit::SetMergedRoom(mapping->sourceCenter, mapping->inward, mapping->halfWidth, mapping->halfHeight, remote.Cells(), mapping->toLinked,
					remote.Cell()->GetbhkWorld());
				roomSet = true;
			} else if (mapping) {
				Portal::CameraLimit::SetPlane(mapping->sourceCenter - mapping->inward * mapping->halfDepth, mapping->inward, mapping->halfWidth);
				planeSet = true;
			}
			if (mapping && (!remote.merged || MergedOutdoors())) {
				// Short of the doorway's picture by the camera's near distance (and a unit beyond
				// where walking in carries the player through, Approach, so that still happens).
				const auto* worldCamera = RE::Main::WorldRootCamera();
				const float nearPlane = worldCamera ? worldCamera->GetRuntimeData2().viewFrustum.fNear : 15.0f;
				const bool  gate = !here->IsInteriorCell() && !portal->cell->IsInteriorCell();
				const float pictureDepth = gate ? -(mapping->halfDepth + 2.0f) : mapping->halfDepth + 2.0f;
				Portal::CameraLimit::SetFirstPersonStop(mapping->sourceCenter, mapping->inward, mapping->halfWidth, pictureDepth - nearPlane - 1.0f);
				stopSet = true;
			}
		}
		if (!planeSet) {
			Portal::CameraLimit::ClearPlane();
		}
		if (!stopSet) {
			Portal::CameraLimit::ClearFirstPersonStop();
		}
		if (!roomSet) {
			Portal::CameraLimit::ClearMergedRoom();
		}
		PublishOpenDoors();
	}

	void UpdateImageSpace()
	{
		auto* player = RE::PlayerCharacter::GetSingleton();
		auto* here = player ? player->GetParentCell() : nullptr;
		bool  toned = false;
		const auto portal = ReadyPortal();
		if (const auto mapping = portal && here ? Doors::TryCompute(*portal) : std::nullopt) {
			const auto offset = CameraPosition() - mapping->sourceCenter;
			const float depth = offset.x * mapping->inward.x + offset.y * mapping->inward.y;
			// Only in front of the doorway: by depth alone, anyone level with the door's plane
			// (walking along the street past an open door, or teleported along it) had the whole
			// outdoors drawn with the interior's image space: a white flash.
			const float side = std::abs(offset.x * mapping->inward.y - offset.y * mapping->inward.x);
			const float above = std::abs(offset.z) - mapping->halfHeight;
			const auto  fade = [](float a_beyond) { return 1.0f - std::clamp(a_beyond / 100.0f, 0.0f, 1.0f); };
			// Walking in a merged room, the camera past the doorway's plane is in the room however far
			// to the side or upstairs: there the outdoor image space came back, and the room
			// brightened as soon as one walked along its wall. Only then: the plane runs on along the
			// street, and from anywhere beyond it the whole street took the room's image space.
			const float inRoom = playerInRoom ? std::clamp(depth / 50.0f, 0.0f, 1.0f) : 0.0f;
			const float inDoorway = std::max(fade(side - mapping->halfWidth) * fade(above), inRoom);
			// The source door's "inward" points away from the player's space: into the interior
			// from outside, out of it from inside.
			UpdateTone(here, portal->cell, here->IsInteriorCell() ? -depth : depth, inDoorway);
			toned = true;
		}
		if (!toned) {
			ClearTone();
		}
	}

	bool NoteRoomForSave()
	{
		const auto portal = ReadyPortal();
		if (!portal || !playerInRoom || !remote.CollisionMerged()) {
			roomToSave.reset();
			return false;
		}
		auto*      player = RE::PlayerCharacter::GetSingleton();
		const auto mapping = Doors::TryCompute(*portal);
		if (!mapping) {
			roomToSave.reset();
			return false;
		}
		roomToSave = RoomSave{ portal->sourceDoor, mapping->toLinked * player->GetPosition() + RE::NiPoint3{ 0.0f, 0.0f, 4.0f }, player->GetAngleZ() + mapping->yawDelta };
		// Kept as they are, the room and the passage through its house stay under the player while
		// the save is written. The spaces kept out of sight behind other doors must not go into it.
		ReleaseWarm("saving");
		attachHoldoff = std::max(attachHoldoff, 3.0f);
		logger::info("portal: saving in the room behind {:08X}: noted at ({:.0f},{:.0f},{:.0f}) in it", roomToSave->door, roomToSave->position.x, roomToSave->position.y,
			roomToSave->position.z);
		return true;
	}

	void SaveRoom(SKSE::SerializationInterface* a_interface)
	{
		if (!roomToSave) {
			return;
		}
		const auto room = *std::exchange(roomToSave, std::nullopt);
		if (a_interface->OpenRecord(kRoomRecord, kRoomRecordVersion)) {
			a_interface->WriteRecordData(room.door);
			a_interface->WriteRecordData(room.position.x);
			a_interface->WriteRecordData(room.position.y);
			a_interface->WriteRecordData(room.position.z);
			a_interface->WriteRecordData(room.yaw);
		}
	}

	void LoadRoom(SKSE::SerializationInterface* a_interface)
	{
		roomLoaded.reset();
		std::uint32_t type = 0, version = 0, length = 0;
		while (a_interface->GetNextRecordInfo(type, version, length)) {
			if (type != kRoomRecord || version != kRoomRecordVersion) {
				continue;
			}
			RoomSave   room;
			RE::FormID saved = 0;
			if (a_interface->ReadRecordData(saved) && a_interface->ReadRecordData(room.position.x) && a_interface->ReadRecordData(room.position.y) &&
				a_interface->ReadRecordData(room.position.z) && a_interface->ReadRecordData(room.yaw) && a_interface->ResolveFormID(saved, room.door)) {
				roomLoaded = room;
			}
		}
	}

	void ForgetRoom()
	{
		roomLoaded.reset();
	}

	void EnterRoomAfterLoad()
	{
		const auto room = std::exchange(roomLoaded, std::nullopt);
		auto*      door = room ? RE::TESForm::LookupByID<RE::TESObjectREFR>(room->door) : nullptr;
		if (door) {
			Travel::ThroughDoorTo(door, room->position, room->yaw);
		}
	}

	void ArrivedThrough(RE::FormID a_door, const RE::NiPoint3& a_center, const RE::NiPoint3& a_behind, float a_halfWidth, float a_halfHeight)
	{
		arrivalHold = ArrivalHold{ a_door, a_center, a_behind, a_halfWidth, a_halfHeight };
		passageCheck = 0.0f;
		// The height held is the one they arrive at, not one Approach took before they were placed.
		HoldPassageHeight(RE::PlayerCharacter::GetSingleton(), false);
		UpdateArrivalHold(RE::PlayerCharacter::GetSingleton(), 0.0f);
	}

	void EndHoldoff(float a_seconds)
	{
		attachHoldoff = a_seconds;
		// Just arrived: the door behind the player is looked for at once, not with a scan's delay.
		scanTimer = 0.0f;
	}

	const std::vector<RE::TESObjectCELL*>& RemoteCells()
	{
		return remote.Cells();
	}

	std::optional<float> CameraLimit()
	{
		return approachLimit;
	}

	std::optional<Active> ReadyPortal()
	{
		const auto portal = GetActive();
		return portal && remote.Healthy() && remote.FullyLoaded() ? portal : std::nullopt;
	}

	nlohmann::json RemoteRenderPasses(bool a_drop)
	{
		return remote.RenderPasses(a_drop);
	}

	void SetStepExterior(bool a_step)
	{
		RemoteCell::stepExterior = a_step;
	}

	bool StepExterior()
	{
		return RemoteCell::stepExterior;
	}

	float DoorOpenDistance()
	{
		return doorOpenRadius;
	}

	void SetDoorOpenDistance(float a_distance)
	{
		doorOpenRadius = std::clamp(a_distance, kMinDoorOpenRadius, kMaxDoorOpenRadius);
	}

	std::optional<Active> CurrentPortal()
	{
		return GetActive();
	}

	std::optional<DoorPair> NearestDoorPair(float a_radius)
	{
		auto* player = RE::PlayerCharacter::GetSingleton();
		auto* here = player ? player->GetParentCell() : nullptr;
		if (!here) {
			return std::nullopt;
		}
		std::optional<DoorPair> best;
		float                   bestDistance = 0.0f;
		const auto              origin = player->GetPosition();
		RE::TES::GetSingleton()->ForEachReferenceInRange(player, a_radius, [&](RE::TESObjectREFR* a_ref) {
			// A pair lying flat too: the menu says why it has no settings.
			if (const auto linked = SpaceLink(a_ref, here)) {
				const float distance = origin.GetDistance(a_ref->GetPosition());
				if (!best || distance < bestDistance) {
					best = DoorPair{ a_ref->GetFormID(), linked->GetFormID() };
					bestDistance = distance;
				}
			}
			return RE::BSContainer::ForEachResult::kContinue;
		});
		return best;
	}

	std::optional<DoorPair> DoorPairAt(float a_radius)
	{
		const auto portal = GetActive();
		// In the room walked into, the door is the portal's whatever else is nearer through its walls.
		if (portal && playerInRoom) {
			return DoorPair{ portal->sourceDoor, portal->linkedDoor };
		}
		const auto nearby = NearestDoorPair(a_radius);
		if (!portal) {
			return nearby;
		}
		auto*      door = Lookup(portal->sourceDoor);
		auto*      nearest = nearby ? Lookup(nearby->sourceDoor) : nullptr;
		const auto origin = RE::PlayerCharacter::GetSingleton()->GetPosition();
		if (nearest && (!door || origin.GetDistance(nearest->GetPosition()) < origin.GetDistance(door->GetPosition()))) {
			return nearby;
		}
		return DoorPair{ portal->sourceDoor, portal->linkedDoor };
	}

	bool Merged()
	{
		return remote.merged;
	}

	bool StreetMerged()
	{
		return MergedOutdoors();
	}

	const RE::NiTransform& StreetPlacement()
	{
		return remote.Placed().toSource;
	}

	namespace
	{
		bool streetEye = true;  // diagnostics: false = rooms seen from the street drawn as from inside
		// How strongly two interiors light each other through their doorway ([Portals] fDoorwayLight; 0:
		// not at all). 1 is the light as measured, which the tone map leaves all but black where a dim
		// room meets a bright one: the doorway's sides stayed dark against the bright hall in it.
		float doorwayLight = 4.0f;
		// How strongly the street lights a room through its open doorway ([Portals] fStreetDoorwayLight;
		// 0: not at all), against the street as drawn. 1, the light as measured, left the floor inside
		// the Bannered Mare's door all but black next to the market at noon: the room has no light
		// bouncing off the lit floor. At 8 its entrance looked lit by the street, by day and by night.
		float streetDoorwayLight = 8.0f;
		// The street as drawn against the light on its ground (Render::StreetGroundLight): measured
		// 0.14 at noon in the sun, 0.36 overcast, 0.2 at night (Whiterun, NAT).
		constexpr float kGroundToView = 0.2f;

		// Seen from the street, how far a room is drawn as an eye used to the street sees it rather
		// than as from inside: 0 within a few steps of its doorway, where walking in has to find the
		// room just as it is inside, 1 from across the street. a_inward: into the room.
		float FarWeight(const RE::NiPoint3& a_center, const RE::NiPoint3& a_inward)
		{
			constexpr float kNear = 250.0f;
			constexpr float kFar = 700.0f;
			const auto      offset = CameraPosition() - a_center;
			if (!streetEye || offset.x * a_inward.x + offset.y * a_inward.y >= 0.0f) {
				return 0.0f;
			}
			const float t = std::clamp((offset.Length() - kNear) / (kFar - kNear), 0.0f, 1.0f);
			return t * t * (3.0f - 2.0f * t);
		}

		// How bright an eye used to the view sees a_door's room, against the room as drawn from
		// inside. Each space is drawn as an eye adapted to it sees it; for an eye that adapts a third
		// of the way (exposure as luminance^-1/3), what is drawn goes as luminance^2/3, and the
		// exposures adapted to the two differ by the square root of their drawn brightnesses' ratio.
		// Adapting half way (the ratio itself) left a dim inn's doorway across the market black.
		// No brighter than from inside: at night, when the street is the darker, the room is left
		// as it is.
		float StreetEyeScale(RE::FormID a_door)
		{
			const auto scene = Portal::Snapshot::SceneBrightness();
			const auto room = Portal::Snapshot::RoomBrightness(a_door);
			return scene && room ? std::min(1.0f, std::sqrt(*room / *scene)) : 1.0f;
		}
	}

	float RoomLightScale(RE::FormID a_door)
	{
		auto* door = Lookup(a_door);
		if (!door || !door->Get3D()) {
			return 1.0f;
		}
		const auto  inward = AwayFrom(door, CameraPosition());
		const float away = FarWeight(Portal::Doors::ShownCenter(door), inward);
		return 1.0f + (StreetEyeScale(a_door) - 1.0f) * away;
	}

	json DescribeAdaptation()
	{
		json rooms = json::array();
		const auto describe = [&](const MergedRoom& a_room) {
			if (a_room.door) {
				const auto brightness = Portal::Snapshot::RoomBrightness(a_room.door);
				rooms.push_back({ { "door", std::format("{:08X}", a_room.door) }, { "brightness", brightness ? json(*brightness) : json() },
					{ "lightScale", 1.0f + (StreetEyeScale(a_room.door) - 1.0f) * a_room.daylight }, { "daylight", a_room.daylight }, { "lightIn", a_room.lightIn },
					{ "lightOut", a_room.lightOut } });
			}
		};
		if (remote.merged) {
			describe(*primaryRoom);
		}
		for (const auto& beside : besideRooms) {
			describe(*beside.state);
		}
		const auto scene = Portal::Snapshot::SceneBrightness();
		return { { "sceneBrightness", scene ? json(*scene) : json() }, { "rooms", rooms }, { "streetEye", streetEye } };
	}

	void SetStreetEye(bool a_on)
	{
		streetEye = a_on;
	}

	void SetDoorwayLight(float a_scale)
	{
		doorwayLight = a_scale;
	}

	void SetStreetDoorwayLight(float a_scale)
	{
		streetDoorwayLight = a_scale;
	}

	void SetMergeInteriors(bool a_on)
	{
		mergeInteriors = a_on;
		if (!a_on && MergedIndoors()) {
			ReleaseAll("merging interiors turned off");
		}
	}

	bool MergeInteriors()
	{
		return mergeInteriors;
	}

	std::optional<MeasuredDoorway> MergedDoorway()
	{
		auto* here = RE::PlayerCharacter::GetSingleton()->GetParentCell();
		std::vector<Active> rooms;
		if (const auto portal = ReadyPortal(); portal && remote.merged) {
			rooms.push_back(*portal);
		}
		for (const auto& beside : besideRooms) {
			if (const auto* space = KeptSpace(beside.cell); space && !beside.paused) {
				rooms.push_back({ beside.sourceDoor, beside.linkedDoor, beside.cell, space->Generation() });
			}
		}
		if (rooms.empty()) {
			return std::nullopt;
		}
		const auto cornersOf = [](const Doors::Mapping& a_mapping) {
			const RE::NiPoint3 right{ a_mapping.inward.y, -a_mapping.inward.x, 0.0f };
			const RE::NiPoint3 up{ 0.0f, 0.0f, a_mapping.halfHeight };
			const auto         across = right * a_mapping.halfWidth;
			const auto&        center = a_mapping.sourceCenter;
			return std::array{ center - across - up, center + across - up, center - across + up, center + across + up };
		};
		// One doorway a frame, in turn: each room's light is measured through its own.
		static std::size_t turn = 0;
		const auto         measured = turn++ % rooms.size();
		const auto&        room = rooms[measured];
		const auto         mapping = Doors::TryCompute(room);
		if (!mapping) {
			return std::nullopt;
		}
		MeasuredDoorway doorway{ cornersOf(*mapping), mapping->sourceCenter, mapping->inward, SpaceOf(here), SpaceOf(room.cell), !here->IsInteriorCell() };
		// Not the rest of the view: counted in it, another room's doorway is measured as the player's
		// space. From the street a room beside, lit by the street's light, as the street, which then
		// lights it the more (as the measured doorway's own rim did); indoors the bright street
		// through its doorway as the interior.
		for (std::size_t i = 0; i < rooms.size(); ++i) {
			const auto other = i != measured ? Doors::TryCompute(rooms[i]) : std::nullopt;
			if (other) {
				doorway.others.push_back(cornersOf(*other));
			}
		}
		return doorway;
	}

	RE::FormID PictureWanted()
	{
		const auto portal = GetActive();
		return portal && !remote.merged && portal->sourceDoor == pictureWanted ? pictureWanted : 0;
	}

	DoorPrompt Prompt(RE::FormID a_door)
	{
		auto* door = Lookup(a_door);
		// The door of a pair that stands in the space behind the doorway (the shop just walked out
		// of): its partner, in the player's space, is the one to use. The crosshair was on it as the
		// player crossed, and the HUD showed its engine prompt ("Open Whiterun") for a frame.
		auto* here = RE::PlayerCharacter::GetSingleton()->GetParentCell();
		if (door && enabled && here && !InPlayerSpace(door, here)) {
			auto* partner = LinkedOf(door);
			if (partner && InPlayerSpace(partner, here)) {
				return DoorPrompt::kNone;
			}
		}
		auto* linked = door && enabled ? UsedPairOf(door) : nullptr;
		return !linked                     ? DoorPrompt::kEngine :
		       StandsOpen(door, linked)    ? DoorPrompt::kNone :
		       DoorUse::Used(a_door)       ? DoorPrompt::kClose :
		                                     DoorPrompt::kOpen;
	}

	bool DoorwayOpen()
	{
		return openDoorSwing > 0.0f;
	}

	std::optional<OutdoorsDoorway> DoorwayToOutdoors()
	{
		auto*      here = RE::PlayerCharacter::GetSingleton()->GetParentCell();
		const auto portal = GetActive();
		if (!here || !here->IsInteriorCell() || !portal || portal->cell->IsInteriorCell()) {
			return std::nullopt;
		}
		// Merged, the street's door is swung by the merge (UpdateMerged); before, by OpenDoor.
		if (!remote.merged && openDoor.door != portal->sourceDoor) {
			return std::nullopt;
		}
		const float swing = remote.merged ? primaryRoom->swing : openDoorSwing;
		const bool  opening = remote.merged ? primaryRoom->opening : openDoorOpening;
		auto*       outside = Lookup(portal->linkedDoor);
		const auto  mapping = Doors::TryCompute(*portal);
		if (swing <= 0.0f || !mapping) {
			return std::nullopt;
		}
		return OutdoorsDoorway{ mapping->sourceCenter, SwingEase(Lookup(portal->sourceDoor), swing, opening), outside };
	}

	bool SkyDomeLent()
	{
		return skyModeChange && RE::PlayerCharacter::GetSingleton()->GetParentCell() == skyModeChange->interior;
	}

	bool ToneBlendOn()
	{
		auto* manager = RE::ImageSpaceManager::GetSingleton();
		return manager && manager->GetRuntimeData().overrideBaseData == &toneBlend;
	}

	std::optional<Active> ActivePortal()
	{
		return remote.merged || (RemoteCell::debugSkip & 32) ? std::nullopt : ReadyPortal();
	}

	bool PortalPassShown()
	{
		return ActivePortal() && !MergePending();
	}

	void SetMergeEnabled(bool a_enabled)
	{
		mergeEnabled = a_enabled;
		if (!a_enabled && remote.merged) {
			ReleaseAll("merging turned off");
		}
		logger::info("portal: merging {}", a_enabled ? "on" : "off");
	}

	bool MergeEnabled()
	{
		return mergeEnabled;
	}

	namespace
	{
		// Render-merge: the render backend (the patched Community Shaders, or the native one on the
		// game's own shaders; Render/Backend.h) masks the merged spaces and the player's against each
		// other; it needs each room's doorway every frame, and MergedRoomOf tells it per draw which
		// room a shape is in. What a merged room needs is in its MergedRoom: the shown room's is
		// primaryRoom (slot 0), the rooms merged beside it have theirs in besideRooms.
		bool mergedOwnLighting = true;  // diagnostics: false = lit like the world

		// A cell attached again right after the player left it (walking out through the doorway)
		// fades its references in over a second, so the room the camera is standing in is see-through.
		// It has been on screen all along (it was the current cell), so it is shown at full opacity.
		void SkipFadeIn(const Portal::RemoteCell& a_space)
		{
			for (auto* cell : a_space.Cells()) {
				auto* loaded = cell->GetRuntimeData().loadedData;
				if (auto* cell3D = loaded ? loaded->cell3D.get() : nullptr) {
					RE::BSVisit::TraverseScenegraphObjects(cell3D, [](RE::NiAVObject* a_object) {
						if (auto* fade = a_object->AsFadeNode()) {
							fade->GetRuntimeData().currentFade = 1.0f;
						}
						return RE::BSVisit::BSVisitControl::kContinue;
					});
				}
			}
		}

		// The door of the portal in use has swung shut (merged: the room's own door), so the
		// portal can be let go without a doorway left open onto nothing.
		bool DoorShut()
		{
			return remote.merged ? primaryRoom->swing <= 0.0f : openDoorSwing <= 0.0f;
		}

		// Some doorways have a second door in the same frame (Riverwood Trader: 00070E69, not a
		// load door); with the doorway open in the picture it would stand in it.
		void HideDoorsInDoorway(MergedRoom& a_room, RE::TESObjectREFR* a_source, const RE::NiPoint3& a_center)
		{
			auto* cell = a_source->GetParentCell();
			auto* world = cell ? cell->GetRuntimeData().worldSpace : nullptr;
			const auto visit = [&](RE::TESObjectCELL* a_cell) {
				if (!a_cell) {
					return;
				}
				a_cell->ForEachReference([&](RE::TESObjectREFR* a_ref) {
					auto* base = a_ref ? a_ref->GetBaseObject() : nullptr;
					if (a_ref && a_ref != a_source && base && base->Is(RE::FormType::Door) && a_ref->Get3D() &&
						a_ref->GetPosition().GetDistance(a_center) < 120.0f &&
						std::ranges::none_of(a_room.extraDoors, [&](const Doors::OpenState& a_open) { return a_open.door == a_ref->GetFormID(); })) {
						Doors::Open(a_ref, a_room.extraDoors.emplace_back(), true);
					}
					return RE::BSContainer::ForEachResult::kContinue;
				});
			};
			visit(cell);
			if (world && world->persistentCell != cell) {
				visit(world->persistentCell);
			}
		}

		void SendMergedLighting(int a_slot, const float* a_lighting)
		{
			::Render::Backend::SetMergedLighting(a_slot, a_lighting);
		}

		// The street merged into the interior gets the sun's light and shadows, through Community
		// Shaders' Interior Sun (the engine's sun shadow light, on as for an interior flagged for it).
		void SendInteriorSun(bool a_on)
		{
			::Render::Backend::SetInteriorSun(a_on);
		}

		// And its sky and distance through the doorway as outdoors (Community Shaders' Physical Sky):
		// the street's worldspace and how the street is placed in the interior (a_toInterior).
		void SendStreetSky(RE::TESWorldSpace* a_worldspace, const RE::NiTransform& a_toInterior)
		{
			::Render::Backend::SetStreetSky(a_worldspace, a_toInterior);
		}

		// The engine's sun shadow light shares the interior's directional light, so its shadows fall
		// the way the interior's light shines (in Belethor's: low, from the north-east). While the
		// street is merged in, the shadow light gets a light of its own pointed like the outdoor sun.
		// The interior's shapes keep the interior's direction; the shader leaves them unshadowed
		// (Community Shaders, SeamlessParams.w).
		RE::NiPointer<RE::NiDirectionalLight> streetSun;
		RE::NiPointer<RE::NiLight>            shadowLightOwn;  // the shadow light's own, to put back
		RE::BSShadowDirectionalLight*         shadowLightSwapped = nullptr;

		void AimSunShadow(const RE::NiPoint3* a_towardSun)
		{
			auto* world = RE::BSShaderManager::State::GetSingleton().shadowSceneNode[0];
			auto* shadow = world ? world->GetRuntimeData().sunShadowDirLight : nullptr;
			if (!a_towardSun || !shadow) {
				if (shadowLightSwapped && shadowLightSwapped == shadow && shadow->light == streetSun) {
					shadow->light = shadowLightOwn;
				}
				shadowLightSwapped = nullptr;
				shadowLightOwn.reset();
				return;
			}
			if (!streetSun) {
				streetSun.reset(RE::NiDirectionalLight::Create());
			}
			if (shadow->light != streetSun) {
				shadowLightOwn = shadow->light;
				shadowLightSwapped = shadow;
				if (shadowLightOwn) {
					streetSun->GetLightRuntimeData() = shadowLightOwn->GetLightRuntimeData();
				}
				shadow->light = streetSun;
			}
			// A directional light shines along its local +X.
			RE::NiPoint3 along = *a_towardSun * -1.0f;
			along.Unitize();
			RE::NiPoint3 side = along.UnitCross({ 0.0f, 0.0f, 1.0f });
			if (side.Length() < 0.5f) {
				side = { 1.0f, 0.0f, 0.0f };
			}
			const RE::NiPoint3 up = side.UnitCross(along);
			auto&              m = streetSun->local.rotate;
			for (int row = 0; row < 3; ++row) {
				m.entry[row][0] = along[row];
				m.entry[row][1] = side[row];
				m.entry[row][2] = up[row];
			}
			RE::NiUpdateData update;
			streetSun->Update(update);
			// The shadow light keeps its own copy of the direction and takes it from its light only
			// when the engine next updates it: for the first fifth of a second after the merge the
			// street's shadows fell from the sun as it stood before the street was turned to fit the
			// room.
			shadow->GetShadowDirectionalLightRuntimeData().sunVector = along;
		}

		void SendMergedFog(int a_slot, const float* a_fog)
		{
			::Render::Backend::SetMergedFog(a_slot, a_fog);
		}

		void SendMergedDoor(int a_slot, const float* a_door)
		{
			::Render::Backend::SetMergedDoor(a_slot, a_door);
		}

		bool gateMasked = false;  // room 0's doorway is the city gate's (UpdateGateMask)

		// Before the city behind a gate is there, the player's own worldspace shows through it, its
		// low-detail copy of the city (StandInSwinging). Where the two gates stand apart, that
		// worldspace's side of the gatehouse lies between them: Solitude's walls its passage up. Masked
		// up to the far gate, the copy of the street beyond shows. The nearest such gate, as there is
		// one mask.
		std::optional<float> StandInGatePassage(float (&a_door)[12])
		{
			const auto         eye = RE::PlayerCharacter::GetSingleton()->GetPosition();
			RE::TESObjectREFR* gate = nullptr;
			RE::TESObjectREFR* farGate = nullptr;
			for (const auto& [id, standIn] : standIns) {
				auto* door = RE::TESForm::LookupByID<RE::TESObjectREFR>(id);
				if (!standIn.gate || standIn.picture || !door->Get3D() || (gate && eye.GetDistance(door->GetPosition()) >= eye.GetDistance(gate->GetPosition()))) {
					continue;
				}
				gate = door;
				farGate = RE::TESForm::LookupByID<RE::TESObjectREFR>(standIn.linked);
			}
			if (!gate) {
				return std::nullopt;
			}
			const auto  inward = AwayFrom(gate, eye);
			const float depth = GateDepth(gate, farGate->GetFormID(), inward);
			// Close gates: the player's worldspace has its own passage behind them, and masked, the
			// passage's ceiling opened onto the sky.
			if (depth <= kGatesApart) {
				return std::nullopt;
			}
			const auto  center = Doors::Center(gate);
			const auto  size = Doors::Size(gate);
			const float values[12] = { center.x, center.y, center.z, inward.x, inward.y, 0.0f, inward.y, -inward.x, 0.0f, size.halfWidth, size.halfHeight, 0.0f };
			std::ranges::copy(values, a_door);
			// A little past the far gate: the gatehouse's wall stands about its plane.
			constexpr float kPastFarGate = 50.0f;
			return depth + kPastFarGate;
		}

		// Through a city gate the portal pass draws the other worldspace, and where it drew nothing
		// (the sky, beyond its few cells) the world's own shows: the two share their coordinates,
		// distant land and sky. Where the two gates stand apart, the world's own side of the
		// gatehouse lies in between, and showed instead (Solitude's: a brick wall where the sky
		// was). The gate is masked like a merged room's doorway, in room 0, which a gate's portal
		// leaves free; the world's shapes as far as the portal pass draws the other side: its cells
		// reach a whole cell past the far gate in every direction (RemoteCell::kNeighbourRadius).
		// Masked only up to the far gate, the world's outer arch around it stood in the sky as an
		// outline, the part of it beyond the far gate's plane.
		void UpdateGateMask(RE::TESObjectCELL* a_here)
		{
			std::optional<float> passage;
			float                door[12];
			const auto           portal = ActivePortal();
			if (portal && ::Render::Backend::CanMaskGate() && !a_here->IsInteriorCell() && !portal->cell->IsInteriorCell()) {
				if (const auto mapping = Doors::TryCompute(*portal)) {
					const auto  farGate = mapping->toLinked * mapping->sourceCenter - mapping->sourceCenter;
					const float depth = farGate.x * mapping->inward.x + farGate.y * mapping->inward.y;
					if (depth > ::Render::Doorway::kMargin) {
						constexpr float kCellSize = 4096.0f;
						passage = depth + kCellSize * Portal::RemoteCell::kNeighbourRadius;
						const float values[12] = { mapping->sourceCenter.x, mapping->sourceCenter.y, mapping->sourceCenter.z, mapping->inward.x, mapping->inward.y, 0.0f,
							mapping->inward.y, -mapping->inward.x, 0.0f, mapping->halfWidth, mapping->halfHeight, 0.0f };
						std::ranges::copy(values, door);
					}
				}
			}
			// A room's door swung open into the portal's picture: its leaves are drawn in front of the
			// picture (DrawDoorQuad puts it behind them), and the world's own shapes behind the doorway
			// are masked as far as they reach, as through a gate. Drawn over the picture, the Bee and
			// Barb's house showed the panel that closes its doorway from behind, a shut door in the open
			// one.
			std::vector<float> leaves;
			if (!passage && portal && ::Render::Backend::CanMaskGate() && openDoor.door == portal->sourceDoor) {
				auto*      source = Lookup(portal->sourceDoor);
				const auto mapping = Doors::TryCompute(*portal);
				const auto plane = mapping ? Doors::SwungAwayPlane(source, CameraPosition()) : std::nullopt;
				if (plane) {
					const auto& [nx, ny, nz, offset] = *plane;
					passage = offset - (nx * mapping->sourceCenter.x + ny * mapping->sourceCenter.y + nz * mapping->sourceCenter.z) + static_cast<float>(::Render::Doorway::kMargin);
					const float values[12] = { mapping->sourceCenter.x, mapping->sourceCenter.y, mapping->sourceCenter.z, mapping->inward.x, mapping->inward.y, 0.0f,
						mapping->inward.y, -mapping->inward.x, 0.0f, mapping->halfWidth, mapping->halfHeight, 0.0f };
					std::ranges::copy(values, door);
					for (const auto& leaf : Doors::SwungLeaves(source->GetFormID())) {
						leaves.insert(leaves.end(), { leaf.center.x, leaf.center.y, leaf.center.z, leaf.across.x, leaf.across.y, leaf.halfWidth, leaf.halfThickness, leaf.halfHeight });
					}
				}
			}
			// Room 0 is a merged room's while one is.
			if (!passage && !remote.merged && ::Render::Backend::CanMaskGate() && !a_here->IsInteriorCell()) {
				passage = StandInGatePassage(door);
			}
			if (passage) {
				SendMergedDoor(0, door);
				::Render::Backend::SetGatePassage(*passage);
				::Render::Backend::SetDoorLeaves(leaves.data(), static_cast<int>(leaves.size() / 8));
				gateMasked = true;
			} else if (std::exchange(gateMasked, false)) {
				if (!remote.merged) {
					SendMergedDoor(0, nullptr);
					::Render::Backend::SetDoorLeaves(nullptr, 0);
				}
				::Render::Backend::SetGatePassage(0.0f);
			}
		}

		// The shown cells are read by the actor cull (ID 40335, ActorCullHook), which also runs off
		// the main thread.
		std::mutex                            shownCellsLock;
		std::vector<const RE::TESObjectCELL*> shownCells;  // under shownCellsLock
		// The merged rooms by slot, as the renderer asks for them (MergedRoomOf, MergedRoomScene):
		// set again (PublishRooms) whenever a room is merged, handed from one role to the other, or let
		// go. These, each room's shapes and playerShapes are written in the manager's update and read
		// by the renderer, both on the main thread, so without a lock: MergedRoomOf is asked several
		// times for every draw.
		std::array<const MergedRoom*, ::Render::Backend::kMaxMergedRooms>   roomsBySlot{};
		std::array<RE::ShadowSceneNode*, ::Render::Backend::kMaxMergedRooms> scenesBySlot{};
		// The street is merged into an interior (room 0): the water drawn is the street's
		// (MergedRoomOf).
		bool streetMerged = false;

		// The kept space a room merged beside the shown one lives in.
		Portal::RemoteCell* KeptSpace(const RE::TESObjectCELL* a_cell)
		{
			const auto it = std::ranges::find(warm, a_cell, &Portal::RemoteCell::Cell);
			return it != warm.end() ? &*it : nullptr;
		}

		void PublishRooms()
		{
			ForgetSpaces();
			roomsBySlot.fill(nullptr);
			scenesBySlot.fill(nullptr);
			streetMerged = MergedOutdoors();
			if (remote.merged) {
				roomsBySlot[0] = primaryRoom.get();
				scenesBySlot[0] = remote.Scene();
			}
			for (const auto& beside : besideRooms) {
				if (auto* space = KeptSpace(beside.cell)) {
					roomsBySlot[beside.slot] = beside.state.get();
					scenesBySlot[beside.slot] = space->Scene();
				}
			}
		}

		void SetShownCells(bool a_shown)
		{
			std::scoped_lock lock(shownCellsLock);
			shownCells.clear();
			if (a_shown) {
				shownCells.assign(remote.Cells().begin(), remote.Cells().end());
			}
			// Their people are drawn as the shown room's are (ActorCullHook); a paused room's are off
			// screen, as the engine finds them.
			for (const auto& beside : besideRooms) {
				if (const auto* space = KeptSpace(beside.cell); space && !beside.paused) {
					shownCells.insert(shownCells.end(), space->Cells().begin(), space->Cells().end());
				}
			}
		}
		std::unordered_set<const RE::BSGeometry*> playerShapes;

		// Which space a shape is in, read off the scene graph when it is drawn: the nearest of the
		// spaces' roots above it (a merged cell's 3D, the street's distant land and persistent
		// references, the player's 3D, someone walking through a doorway). The listing (MarkPass)
		// is taken twice a second, spread over frames: a shape made in between (an NPC's armour or
		// head loaded late, a weapon drawn, an actor's 3D rebuilt) was the other space's until the
		// next listing and masked away in the doorway, and a freed shape's address, taken by a new
		// shape of the other space, kept the old one's answer. Asked several times for every draw:
		// answers are kept per node until the roots change or the next frame.
		// [Portals] bLiveShapeSpace=0: the listing decides, as before (for comparing).
		constexpr std::int8_t kSpaceWorld = -1;
		constexpr std::int8_t kSpacePlayer = -2;

		// Node to space, open-addressed (as ShapeSet, for the same reason); no erase, cleared whole.
		class NodeSpaces
		{
		public:
			void Clear()
			{
				if (count) {
					std::ranges::fill(keys, nullptr);
					count = 0;
				}
			}

			void Set(const RE::NiAVObject* a_node, std::int8_t a_space)
			{
				if ((count + 1) * 2 > keys.size()) {
					Grow();
				}
				auto i = Index(a_node);
				while (keys[i] && keys[i] != a_node) {
					i = (i + 1) & (keys.size() - 1);
				}
				if (!keys[i]) {
					keys[i] = a_node;
					++count;
				}
				spaces[i] = a_space;
			}

			[[nodiscard]] const std::int8_t* Find(const RE::NiAVObject* a_node) const
			{
				for (auto i = Index(a_node); keys[i]; i = (i + 1) & (keys.size() - 1)) {
					if (keys[i] == a_node) {
						return &spaces[i];
					}
				}
				return nullptr;
			}

		private:
			[[nodiscard]] std::size_t Index(const RE::NiAVObject* a_node) const
			{
				return static_cast<std::size_t>((reinterpret_cast<std::uintptr_t>(a_node) * 0x9E3779B97F4A7C15ull) >> (64 - std::countr_zero(keys.size())));
			}

			void Grow()
			{
				auto oldKeys = std::move(keys);
				auto oldSpaces = std::move(spaces);
				keys.assign(oldKeys.size() * 2, nullptr);
				spaces.assign(keys.size(), 0);
				count = 0;
				for (std::size_t i = 0; i < oldKeys.size(); ++i) {
					if (oldKeys[i]) {
						Set(oldKeys[i], oldSpaces[i]);
					}
				}
			}

			std::vector<const RE::NiAVObject*> keys = std::vector<const RE::NiAVObject*>(64);
			std::vector<std::int8_t>           spaces = std::vector<std::int8_t>(64);
			std::size_t                        count = 0;
		};

		NodeSpaces spaceRoots;
		NodeSpaces spaceKnown;  // nodes walked since the roots were set, with the space found
		bool       spaceRootsSet = false;

		// The scene graph or the rooms changed (a new frame, a room merged or let go): set again at
		// the next question.
		void ForgetSpaces()
		{
			spaceRootsSet = false;
		}

		struct SpaceMismatches
		{
			std::unordered_set<const RE::BSGeometry*> shapes;  // compared, never followed
			std::array<std::uint32_t, 3>              kinds{};  // room listed but the world's, the world's listed as a room's, player
			std::vector<std::string>                  samples;
		} spaceMismatches;

		std::string ObjectOwner(const RE::NiAVObject* a_object)
		{
			for (auto* up = a_object; up; up = up->parent) {
				if (auto* ref = up->GetUserData()) {
					auto* base = ref->GetBaseObject();
					return std::format("{:08X} {}", ref->GetFormID(), base && base->GetName() ? base->GetName() : "");
				}
			}
			return "no ref";
		}

		std::string SpaceName(std::int8_t a_space)
		{
			return a_space == kSpaceWorld ? "world" : a_space == kSpacePlayer ? "player" : std::format("room {}", a_space);
		}

		void NoteSpaceMismatch(const RE::BSGeometry* a_shape, std::int8_t a_listed, std::int8_t a_live)
		{
			if (!spaceMismatches.shapes.insert(a_shape).second || spaceMismatches.shapes.size() > 4096) {
				return;
			}
			const int kind = a_listed == kSpacePlayer || a_live == kSpacePlayer ? 2 : a_listed >= 0 ? 0 : 1;
			++spaceMismatches.kinds[kind];
			if (spaceMismatches.samples.size() < 10) {
				spaceMismatches.samples.push_back(std::format("'{}' of {} listed {}, is {}", a_shape->name.c_str(), ObjectOwner(a_shape), SpaceName(a_listed), SpaceName(a_live)));
			}
		}

		void SetSpaceRoots()
		{
			spaceRoots.Clear();
			spaceKnown.Clear();
			spaceRootsSet = true;
			auto* pc = RE::PlayerCharacter::GetSingleton();
			for (auto* root : { pc->Get3D(false), pc->Get3D(true) }) {
				if (root) {
					spaceRoots.Set(root, kSpacePlayer);
				}
			}
			const auto addSpace = [&](int a_slot, const Portal::RemoteCell& a_space) {
				for (auto* cell : a_space.Cells()) {
					auto* loaded = cell->GetRuntimeData().loadedData;
					if (auto* cell3D = loaded ? loaded->cell3D.get() : nullptr) {
						spaceRoots.Set(cell3D, static_cast<std::int8_t>(a_slot));
					}
				}
			};
			if (remote.merged && roomsBySlot[0] == primaryRoom.get()) {
				addSpace(0, remote);
				// The distant land and objects belong to the street (StartMarkPass).
				if (MergedOutdoors() && mergedLOD) {
					spaceRoots.Set(mergedLOD->root.get(), 0);
					for (const auto& moved : mergedLOD->persistent) {
						spaceRoots.Set(moved.node.get(), 0);
					}
				}
			}
			for (const auto& beside : besideRooms) {
				if (auto* space = KeptSpace(beside.cell); space && roomsBySlot[beside.slot] == beside.state.get()) {
					addSpace(beside.slot, *space);
				}
			}
			// People walking through a doorway belong to the space they are seen in (FinishMarkPass).
			for (int slot = 0; slot < static_cast<int>(roomsBySlot.size()); ++slot) {
				if (const auto* room = roomsBySlot[slot]) {
					std::vector<RE::NiAVObject*> withWorld, withRoom;
					Portal::NpcTravel::MergedOverrides(room->door, withWorld, withRoom);
					for (auto* object : withWorld) {
						spaceRoots.Set(object, kSpaceWorld);
					}
					for (auto* object : withRoom) {
						spaceRoots.Set(object, static_cast<std::int8_t>(slot));
					}
				}
			}
		}

		// What the listing says (MarkPass, playerShapes).
		std::int8_t ListedSpaceOf(const RE::BSGeometry* a_shape)
		{
			for (int slot = 0; slot < static_cast<int>(roomsBySlot.size()); ++slot) {
				if (roomsBySlot[slot] && roomsBySlot[slot]->shapes.contains(a_shape)) {
					return static_cast<std::int8_t>(slot);
				}
			}
			return playerShapes.contains(a_shape) ? kSpacePlayer : kSpaceWorld;
		}

		// Main thread only.
		std::int8_t LiveSpaceOf(const RE::BSGeometry* a_shape)
		{
			if (!spaceRootsSet) {
				SetSpaceRoots();
			}
			if (const auto* known = spaceKnown.Find(a_shape)) {
				return *known;
			}
			std::array<const RE::NiAVObject*, 48> walked;
			std::size_t                           count = 0;
			std::int8_t                           space = kSpaceWorld;
			for (const RE::NiAVObject* node = a_shape; node; node = node->parent) {
				if (const auto* root = spaceRoots.Find(node)) {
					space = *root;
					break;
				}
				if (const auto* known = spaceKnown.Find(node)) {
					space = *known;
					break;
				}
				if (count < walked.size()) {
					walked[count++] = node;
				}
			}
			for (std::size_t i = 0; i < count; ++i) {
				spaceKnown.Set(walked[i], space);
			}
			if (doorwayAudit) {
				if (const auto listed = ListedSpaceOf(a_shape); listed != space) {
					NoteSpaceMismatch(a_shape, listed, space);
				}
			}
			return space;
		}

		bool UseLiveSpace()
		{
			return liveShapeSpace && ::GetCurrentThreadId() == renderThread;
		}

		// Diagnostics ([Debug] bDoorwayAudit), every two seconds while a room is merged: whatever
		// would leave part of a merged room undrawn or drawn as the wrong space, whatever the camera.
		// - A shape whose bound isn't where the shape is (bound kept from before the move).
		// - A node whose bound doesn't hold a child's: culled with the node, the child is never looked at.
		// - A multibound box (room bounds, house blocks) away from what it holds: the box is what
		//   the cull tests, so its contents show only when the camera happens to see the box.
		// - Skinned shapes hidden for stray bones (HasStrayBones).
		// And the listing's wrong answers since the last report (LiveSpaceOf).
		void AuditMergedRooms(float a_delta)
		{
			static float timer = 0.0f;
			static int   clean = 0;
			if (!doorwayAudit || (timer -= a_delta) > 0.0f) {
				return;
			}
			timer = 2.0f;
			if (std::ranges::none_of(roomsBySlot, [](const MergedRoom* a_room) { return a_room != nullptr; })) {
				return;
			}
			const auto started = std::chrono::steady_clock::now();
			std::uint32_t objects = 0, staleShapes = 0, missedChildren = 0, boxesAway = 0, strays = 0;
			std::vector<std::string> samples;
			const auto sample = [&](std::string a_line) {
				if (samples.size() < 12) {
					samples.push_back(std::move(a_line));
				}
			};
			const auto audit = [&](RE::NiAVObject* a_root) {
				RE::BSVisit::TraverseScenegraphObjects(a_root, [&](RE::NiAVObject* a_object) {
					++objects;
					if (a_object->GetAppCulled()) {
						return RE::BSVisit::BSVisitControl::kContinue;
					}
					const auto& bound = a_object->worldBound;
					if (auto* shape = a_object->AsTriShape(); shape && !shape->GetGeometryRuntimeData().skinInstance && bound.radius > 0.0f) {
						const auto expected = shape->world * shape->GetModelData().modelBound.center;
						if (const float off = bound.center.GetDistance(expected); off > 50.0f + 0.1f * bound.radius) {
							++staleShapes;
							sample(std::format("shape '{}' of {}: bound {:.0f} from the shape", shape->name.c_str(), ObjectOwner(shape), off));
						}
					}
					if (auto* node = a_object->AsNode(); node && bound.radius > 0.0f) {
						for (auto& child : node->GetChildren()) {
							if (!child || child->GetAppCulled() || child->worldBound.radius <= 0.0f) {
								continue;
							}
							const float out = child->worldBound.center.GetDistance(bound.center) + child->worldBound.radius - bound.radius;
							if (out > 50.0f + 0.01f * bound.radius) {
								++missedChildren;
								sample(std::format("node '{}' of {}: '{}' sticks out of its bound by {:.0f}{}", node->name.c_str(), ObjectOwner(node), child->name.c_str(), out,
									node->GetFlags().any(RE::NiAVObject::Flag::kFixedBound) ? " (fixed bound)" : ""));
							}
						}
					}
					if (auto* multi = a_object->AsMultiBoundNode(); multi && bound.radius > 0.0f) {
						auto* data = multi->GetRuntimeData().multiBound.get();
						auto* box = data ? data->data.get() : nullptr;
						const auto type = box ? box->GetType() : 0;
						if (type == 1 || type == 2) {
							const auto* aabb = static_cast<RE::BSMultiBoundAABB*>(box);
							if (const float away = aabb->center.GetDistance(bound.center) - aabb->size.Length() - bound.radius; away > 200.0f) {
								++boxesAway;
								sample(std::format("box of '{}' of {}: {:.0f} away from what it holds", multi->name.c_str(), ObjectOwner(multi), away));
							}
						}
					}
					return RE::BSVisit::BSVisitControl::kContinue;
				});
			};
			for (int slot = 0; slot < static_cast<int>(roomsBySlot.size()); ++slot) {
				const auto* room = roomsBySlot[slot];
				if (!room) {
					continue;
				}
				strays += static_cast<std::uint32_t>(room->strays.size());
				for (const auto& stray : room->strays) {
					sample(std::format("room {}: '{}' of {} hidden for stray bones", slot, stray->name.c_str(), ObjectOwner(stray.get())));
				}
				const Portal::RemoteCell* space = slot == 0 && remote.merged && room == primaryRoom.get() ? &remote : nullptr;
				if (!space) {
					const auto beside = std::ranges::find_if(besideRooms, [&](const BesideRoom& a_beside) { return a_beside.state.get() == room; });
					space = beside != besideRooms.end() ? KeptSpace(beside->cell) : nullptr;
				}
				if (!space) {
					continue;
				}
				for (auto* cell : space->Cells()) {
					auto* loaded = cell->GetRuntimeData().loadedData;
					if (auto* cell3D = loaded ? loaded->cell3D.get() : nullptr) {
						audit(cell3D);
					}
				}
				if (slot == 0 && MergedOutdoors() && mergedLOD) {
					audit(mergedLOD->root.get());
				}
			}
			const auto& wrong = spaceMismatches;
			const bool  any = staleShapes || missedChildren || boxesAway || strays || !wrong.shapes.empty();
			if (any || ++clean >= 5) {
				clean = 0;
				logger::info("audit: merged rooms, {} objects in {:.1f} ms: {} stale shape bound(s), {} child(ren) outside their node's bound, {} multibound box(es) away, {} hidden for stray bones; "
							 "listing wrong for {} shape(s) ({} listed in a room but not in it, {} in a room but not listed, {} player) [{}]",
					objects, std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count(), staleShapes, missedChildren, boxesAway, strays,
					wrong.shapes.size(), wrong.kinds[0], wrong.kinds[1], wrong.kinds[2], liveShapeSpace ? "live lookup in use" : "listing in use");
				for (const auto& line : samples) {
					logger::info("audit:   {}", line);
				}
				for (const auto& line : wrong.samples) {
					logger::info("audit:   listing: {}", line);
				}
			}
			spaceMismatches = {};
		}

		// Skinned shapes whose bones are driven by something that doesn't know about the merge (SMP
		// hair and cloth physics keep simulating where the cell used to be) are stretched from the
		// moved actor back to the cell's own coordinates: one long streak across the view. They are
		// hidden while any of their bones is far from the skeleton they belong to. Not from the
		// doorway: people across Whiterun's market, 5000 units from the Bannered Mare's door, were
		// hidden for half a second and shown for the next, all the time.
		bool HasStrayBones(RE::BSGeometry* a_shape)
		{
			auto*      skin = a_shape->GetGeometryRuntimeData().skinInstance.get();
			const auto count = skin && skin->skinData && skin->rootParent ? skin->skinData->bones : 0;
			for (std::uint32_t i = 0; i < count; ++i) {
				if (auto* bone = skin->bones[i]; bone && bone->world.translate.GetDistance(skin->rootParent->world.translate) > 4000.0f) {
					return true;
				}
			}
			return false;
		}

		void ShowStrayShapes(MergedRoom& a_room)
		{
			for (auto& shape : a_room.strays) {
				Portal::Pristine::Show(shape.get());
			}
			a_room.strays.clear();
		}

		// a_street: the street merged into an interior, whose distant land and objects belong to it.
		MarkPass StartMarkPass(const MergedRoom& a_room, const Portal::RemoteCell& a_space, bool a_street)
		{
			MarkPass pass;
			for (const auto& shape : a_room.strays) {
				pass.straysBefore.push_back(shape.get());
			}
			// The distant land and objects belong to the street: seen only through the doorway.
			if (a_street && mergedLOD) {
				pass.roots.push_back({ RE::NiPointer<RE::NiAVObject>(mergedLOD->root.get()), nullptr });
				for (auto& moved : mergedLOD->persistent) {
					pass.roots.push_back({ RE::NiPointer<RE::NiAVObject>(moved.node.get()), nullptr });
				}
			}
			for (auto* cell : a_space.Cells()) {
				auto* loaded = cell->GetRuntimeData().loadedData;
				if (auto* cell3D = loaded ? loaded->cell3D.get() : nullptr) {
					pass.roots.push_back({ RE::NiPointer<RE::NiAVObject>(cell3D), cell });
				}
			}
			return pass;
		}

		// True once every root is done; roots are taken until a_budgetMs is spent (one at least).
		bool StepMarkPass(Portal::RemoteCell& a_space, MarkPass& a_pass, double a_budgetMs)
		{
			const auto started = std::chrono::steady_clock::now();
			while (a_pass.next < a_pass.roots.size()) {
				const auto& root = a_pass.roots[a_pass.next++];
				if (root.cell) {
					a_space.UnfixNewBounds(root.cell);
				} else if (mergedLOD) {
					mergedLOD->bounds.Unfix(root.node.get());
				}
				RE::BSVisit::TraverseScenegraphGeometries(root.node.get(), [&](RE::BSGeometry* a_shape) {
					a_pass.shapes.insert(a_shape);
					// A shape this pass's own hiding left culled is looked at again, or it was shown by
					// the next pass and hidden by the one after: on and off twice a second.
					const bool looked = !a_shape->GetAppCulled() || std::ranges::find(a_pass.straysBefore, a_shape) != a_pass.straysBefore.end();
					if (root.cell && looked && HasStrayBones(a_shape)) {
						a_pass.strays.emplace_back(a_shape);
					}
					return RE::BSVisit::BSVisitControl::kContinue;
				});
				if (std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count() >= a_budgetMs) {
					break;
				}
			}
			return a_pass.next >= a_pass.roots.size();
		}

		// a_door: the room's, in the player's space (people walked through it belong to the room or the
		// world as they are seen, NpcTravel).
		void FinishMarkPass(MergedRoom& a_room, MarkPass& a_pass, RE::FormID a_door, bool a_street)
		{
			auto& shapes = a_pass.shapes;
			ShowStrayShapes(a_room);
			for (auto& shape : a_pass.strays) {
				Portal::Pristine::Hide(shape.get());
			}
			a_room.strays = std::move(a_pass.strays);
			{
				std::vector<RE::NiAVObject*> withWorld, withRoom;
				Portal::NpcTravel::MergedOverrides(a_door, withWorld, withRoom);
				for (auto* object : withWorld) {
					RE::BSVisit::TraverseScenegraphGeometries(object, [&](RE::BSGeometry* a_shape) {
						shapes.erase(a_shape);
						return RE::BSVisit::BSVisitControl::kContinue;
					});
				}
				for (auto* object : withRoom) {
					RE::BSVisit::TraverseScenegraphGeometries(object, [&](RE::BSGeometry* a_shape) {
						shapes.insert(a_shape);
						return RE::BSVisit::BSVisitControl::kContinue;
					});
				}
			}
			std::unordered_set<const RE::BSGeometry*> player;
			auto*                                     pc = RE::PlayerCharacter::GetSingleton();
			for (auto* root : { pc->Get3D(false), pc->Get3D(true) }) {
				if (root) {
					RE::BSVisit::TraverseScenegraphGeometries(root, [&](RE::BSGeometry* a_shape) {
						player.insert(a_shape);
						return RE::BSVisit::BSVisitControl::kContinue;
					});
				}
			}
			// A merged room stands in the world at its door, and is often bigger than the house around
			// it: it cast the sun's shadow onto the street. It has its own lighting and no part in the
			// world's shadows: its shapes don't cast any while merged. (Leaving their shadow passes out
			// at the shader property, vfunc 0x2B, instead left the room undrawn altogether.)
			// The street merged into an interior keeps its shadows: they are the sun's shadows on it.
			if (!a_street && !(Portal::RemoteCell::debugSkip & 4096)) {  // 4096: diagnostics, the room's shadows kept
				for (const auto* shape : shapes) {
					auto* property = shape->GetGeometryRuntimeData().shaderProperty.get();
					if (property && property->flags.any(RE::BSShaderProperty::EShaderPropertyFlag::kCastShadows)) {
						property->flags.reset(RE::BSShaderProperty::EShaderPropertyFlag::kCastShadows);
						a_room.unshadowed.emplace_back(property);
					}
				}
			} else {
				for (auto& property : a_room.unshadowed) {
					property->flags.set(RE::BSShaderProperty::EShaderPropertyFlag::kCastShadows);
				}
				a_room.unshadowed.clear();
			}
			a_room.shapes = std::move(shapes);
			playerShapes = std::move(player);
		}

		// a_mark false: the merge ended, everything marked goes back. True: listed anew at once, in
		// this frame.
		void MarkMergedShapes(MergedRoom& a_room, Portal::RemoteCell* a_space, RE::FormID a_door, bool a_street, bool a_mark)
		{
			a_room.markPass.reset();
			if (a_mark && a_space) {
				auto pass = StartMarkPass(a_room, *a_space, a_street);
				StepMarkPass(*a_space, pass, std::numeric_limits<double>::infinity());
				FinishMarkPass(a_room, pass, a_door, a_street);
				return;
			}
			ShowStrayShapes(a_room);
			for (auto& property : a_room.unshadowed) {
				property->flags.set(RE::BSShaderProperty::EShaderPropertyFlag::kCastShadows);
			}
			a_room.unshadowed.clear();
			a_room.shapes.clear();
		}

		// The height above its water level of the street at a_portal's door in it, as Community Shaders'
		// Sky Sync dips the horizon for the player's height outdoors. 0 without a street.
		float StreetAltitude(const Active& a_portal)
		{
			const auto atDoor = [](RE::FormID a_door) -> std::optional<float> {
				auto* door = Lookup(a_door);
				auto* cell = door ? door->GetParentCell() : nullptr;
				auto* world = cell && !cell->IsInteriorCell() ? cell->GetRuntimeData().worldSpace : nullptr;
				return world ? std::optional(door->GetPositionZ() - world->GetDefaultWaterHeight()) : std::nullopt;
			};
			return atDoor(a_portal.linkedDoor).value_or(atDoor(a_portal.sourceDoor).value_or(0.0f));
		}

		// One merged room, every frame it is drawn. a_slot: its slot with the render backend, 0 for
		// the shown room (remote), which alone can be walked into and be the street merged into an
		// interior. a_wanted: its door swings towards open. Its cull is added to a_culls.
		void UpdateMerged(MergedRoom& a_room, Portal::RemoteCell& a_space, const Active& a_portal, int a_slot, bool a_wanted, float a_delta,
			std::vector<MergedCull::Room>& a_culls)
		{
			const auto found = Doors::TryCompute(a_portal);
			if (!found) {
				return;
			}
			const auto& mapping = *found;
			Doors::MatchHinges(a_portal);  // before the first Swing of the pair
			auto*       source = Lookup(a_portal.sourceDoor);
			auto*       linked = Lookup(a_portal.linkedDoor);
			const bool primary = a_slot == 0;
			if (a_room.revealIn > 0 && --a_room.revealIn == 0) {
				a_space.SetParked(false);
			}
			// The room is placed anew, live, when its place no longer follows from this door pair: a
			// door correction changed (the in-game menu), or the room was merged through another of
			// its doors (an inn's kitchen door, then shown through its front door). Left where the
			// first door put it, it stood off the doorway by however much it misfits its house.
			auto* here = RE::PlayerCharacter::GetSingleton()->GetParentCell();
			if (const auto placement = PlacementOf(a_portal, mapping); !a_space.Placed().SamePlace(placement)) {
				std::size_t children = 0;
				a_space.Remap(placement, here->IsInteriorCell() && a_portal.cell->IsInteriorCell() ? InteriorBranch(Lookup(a_portal.sourceDoor), children) : nullptr);
				if (primary && a_space.CollisionMerged()) {
					MergeRoomCollision(a_portal, here->GetbhkWorld());
				}
			}
			// Of the two doors standing in the same place, only the player's side's is drawn, swung into
			// the space the pair opens into (outwards by default, Doors::SwingingDoor), across the
			// doorway's plane when that is the merged space: its leaves aren't masked there
			// (IsUnmaskedShape). The other one is hidden, shut. With the door of the space it opens
			// into swung instead, the doorway's door changed to the other one, as lit there, at the
			// first and last frame of every swing (from inside Belethor's: dark wood, then the
			// street's sunlit blue), and its leaves were cut at the doorway's plane.
			const bool street = primary && MergedOutdoors();
			auto*      swung = source;
			const auto swingInto = OpensAway(source, linked) ? mapping.inward : mapping.inward * -1.0f;
			const auto settings = Doors::CorrectionDoor(source, linked)->GetFormID();
			if (a_room.swing == 0.0f) {
				const auto taken = TakeOverDoor(swung->GetFormID());
				a_room.swing = taken.amount;
				a_room.opening = taken.opening;
			}
			letGo.erase(swung->GetFormID());
			const bool wasShut = a_room.swing <= 0.0f;  // see OpenDoor
			a_room.swing = SwingStep(swung, a_room.swing, a_room.opening, a_wanted, a_delta);
			if (a_wanted && wasShut && OpenFromAfar(source, linked)) {
				a_room.swing = 1.0f;  // stands open: never seen opening
			}
			const auto driven = DrivenAmount(source->GetFormID(), linked->GetFormID());
			if (driven) {
				a_room.swing = DrivenProgress(swung, *driven);
				a_room.opening = true;
			} else if (a_room.swing <= 0.0f) {
				Doors::LatchSwing(source->GetFormID(), linked->GetFormID(), 0);  // let go and shut: its own way again
			}
			const float swingAmount = driven ? *driven : SwingEase(swung, a_room.swing, a_room.opening);
			if (primary) {
				shownSwing = { source->GetFormID(), a_room.swing <= 0.0f ? 0.0f : swingAmount };
			}
			// Shut, the doorway is a door again: solid, nothing to walk into.
			const bool shut = a_room.swing <= 0.0f;
			Doors::Open(source, a_room.sourceDoor, false, false, shut);
			Doors::Open(linked, a_room.linkedDoor, true, false, shut);
			Doors::Swing(swung, RE::NiPoint3{ swingInto.x, swingInto.y, 0.0f }, swingAmount, settings);
			Doors::LeafShapes(source, a_room.doorShapes);
			if (primary) {
				std::vector<float> leaves;
				for (const auto& leaf : Doors::SwungLeaves(source->GetFormID())) {
					leaves.insert(leaves.end(), { leaf.center.x, leaf.center.y, leaf.center.z, leaf.across.x, leaf.across.y, leaf.halfWidth, leaf.halfThickness, leaf.halfHeight });
				}
				::Render::Backend::SetDoorLeaves(leaves.data(), static_cast<int>(leaves.size() / 8));
			}
			if (!std::exchange(a_room.extraScanned, true)) {
				HideDoorsInDoorway(a_room, source, mapping.sourceCenter);
			}
			// At once in the merge's first frame (and after someone walked through the doorway,
			// RefreshMergedShapes); otherwise twice a second, spread over frames (MarkPass).
			if (!a_room.marked) {
				a_room.marked = true;
				a_room.markTimer = 0.5f;
				if (street) {
					MergePersistent();
				}
				const Perf::Scope scope("mark shapes");
				MarkMergedShapes(a_room, &a_space, a_portal.sourceDoor, street, true);
			} else if (!a_room.markPass && (a_room.markTimer -= a_delta) <= 0.0f) {
				a_room.markTimer = 0.5f;
				if (street) {
					MergePersistent();
				}
				a_room.markPass = StartMarkPass(a_room, a_space, street);
			}
			if (a_room.markPass && StepMarkPass(a_space, *a_room.markPass, 0.4)) {
				FinishMarkPass(a_room, *a_room.markPass, a_portal.sourceDoor, street);
				a_room.markPass.reset();
			}
			// Is the camera in the merged room? Behind the door plane alone doesn't say so: so is
			// the ground beside and behind the house, and from there the room was drawn in place
			// of the world. It is in the room when it is behind the plane and either the player
			// is in the doorway's passage (the camera follows them in), or the player is in front
			// of the door and seen by the camera through the doorway (they just walked out). Both at
			// the doorway's height: on the guard house's flat roof by Whiterun's gate, horizontally
			// "in the passage", the room was drawn and the world around it left out.
			// Only the shown room is walked into; the camera is never in one merged beside it.
			bool cameraInside = false;
			if (primary) {
				const auto depthOf = [&](const RE::NiPoint3& a_point) {
					return (a_point.x - mapping.sourceCenter.x) * mapping.inward.x + (a_point.y - mapping.sourceCenter.y) * mapping.inward.y;
				};
				const auto sideOf = [&](const RE::NiPoint3& a_point) {
					return std::abs((a_point.x - mapping.sourceCenter.x) * mapping.inward.y - (a_point.y - mapping.sourceCenter.y) * mapping.inward.x);
				};
				const auto  camera = CameraPosition();
				const auto  player = RE::PlayerCharacter::GetSingleton()->GetPosition();
				const float cameraDepth = depthOf(camera), playerDepth = depthOf(player);
				if (cameraDepth > 0.0f) {
					if (playerDepth >= 0.0f && a_space.CollisionMerged()) {
						// Walking in the room on its copied collision: the camera, kept out of the
						// room's walls by the same collision, is in it.
						cameraInside = true;
					} else if (playerDepth >= 0.0f) {
						cameraInside = sideOf(player) <= mapping.halfWidth + 40.0f && playerDepth <= 320.0f && FeetAtDoorway(player.z, mapping);
					} else {
						// Where the line from the camera to the player passes the door plane: in the
						// doorway's opening, not above it.
						const auto hit = camera + (player - camera) * (cameraDepth / (cameraDepth - playerDepth));
						cameraInside = sideOf(hit) <= mapping.halfWidth + 10.0f && std::abs(hit.z - mapping.sourceCenter.z) <= mapping.halfHeight + 10.0f;
					}
				}
			}
			// The mask's plane lies a little beyond the door's middle (Render::Doorway::kMargin): a panel
			// shut on it was drawn neither as the player's space nor as the merged one. Shut, the doorway
			// is masked from just behind the panel (the player's door stands in it), or the shut panel was
			// cut away with the space behind it, the sky showing. Not while open: the camera, walking
			// through, came to stand beyond the plane before the crossing, and the room wasn't masked at
			// all. (Not masked at all while shut, the renderer took the room for the world's: drawn
			// through the house's walls once the door opened again.)
			const float clear = mapping.halfDepth + static_cast<float>(::Render::Doorway::kMargin) + 1.0f;
			const float shift = a_room.swing <= 0.0f ? clear : 0.0f;
			const auto  center = mapping.sourceCenter + mapping.inward * shift;
			const float door[12] = { center.x, center.y, center.z, mapping.inward.x, mapping.inward.y, 0.0f, mapping.inward.y, -mapping.inward.x, 0.0f, mapping.halfWidth,
				mapping.halfHeight, cameraInside ? 1.0f : 0.0f };
			SendMergedDoor(a_slot, door);
			{
				MergedCull::Room cull;
				std::ranges::copy(door, cull.door);
				cull.sourceDoor = a_portal.sourceDoor;
				cull.cells = a_space.Cells();
				cull.doorShut = a_room.swing <= 0.0f;
				cull.street = street;
				if (cull.street && mergedLOD) {
					cull.roots.emplace_back(mergedLOD->root.get());
					for (const auto& moved : mergedLOD->persistent) {
						cull.roots.push_back(moved.node);
					}
				}
				a_culls.push_back(std::move(cull));
			}
			if (primary) {
				SendInteriorSun(street);
				SendStreetSky(street ? linked->GetWorldspace() : nullptr, mapping.toLinked.Invert());
			}
			// (Not when the remote cells' own update did the same this frame, still loading.)
			if ((a_room.seconds += a_delta) < 3.0f && !a_space.FadeForced()) {
				SkipFadeIn(a_space);
			}
			// The NPCs of a merged room. Their 3D hangs in the cell's actor node, which the scene's
			// cull leaves out (the engine draws the actors of the player's cells itself, one by one;
			// for a merged cell its per-actor pass reports them visible, yet nothing is drawn). Hung
			// directly under the cell's 3D they are culled and drawn like everything else in the
			// room; they go back where they were when the merge ends. The engine's "not visible"
			// flag and drawn bits are overridden as well (see ActorCullHook in PortalRender).
			// The engine would hang them back into the actors' node every frame (ActorHangHook keeps
			// it from doing so). Listed once each: listed every time they were hung, the list grew by
			// the room's people every frame (28000 entries after a minute in Whiterun's market).
			for (auto* cell : a_space.Cells()) {
				auto* loaded = cell->GetRuntimeData().loadedData;
				auto* cellNode = loaded && loaded->cell3D ? loaded->cell3D->AsNode() : nullptr;
				cell->ForEachReference([&](RE::TESObjectREFR* a_ref) {
					auto* actor = a_ref ? a_ref->As<RE::Actor>() : nullptr;
					if (auto* object = actor ? actor->Get3D() : nullptr) {
						Render::ShowActor(actor);
						if (cellNode && object->parent && object->parent != cellNode && object->parent->parent == cellNode) {
							if (std::ranges::find(a_room.actors, object, [](const auto& a_entry) { return a_entry.first.get(); }) == a_room.actors.end()) {
								a_room.actors.emplace_back(RE::NiPointer<RE::NiAVObject>(object), RE::NiPointer<RE::NiNode>(object->parent));
							}
							object->parent->DetachChild(object);
							cellNode->AttachChild(object, true);
						}
					}
					return RE::BSContainer::ForEachResult::kContinue;
				});
			}
			ReturnLeavers(a_room, a_space);
			if ((a_room.lightingTimer -= a_delta) <= 0.0f) {
				a_room.lightingTimer = 1.0f;  // the cell's lighting doesn't change, the world's state might be reset
				a_room.lighting = mergedOwnLighting ? Render::MergedLighting(a_portal.cell, mapping.toLinked.Invert().rotate, StreetAltitude(a_portal)) : std::nullopt;
			}
			{
				// Seen from across the street, the room is drawn as an eye used to the street sees
				// it, with the street's light falling in through its doorway; from a few steps away
				// as from inside (FarWeight). The street merged into a room is drawn as it is, and so is
				// a room merged into another: there is no street's light or eye to see it with.
				a_room.door = a_portal.sourceDoor;
				const bool  indoors = here->IsInteriorCell() && a_portal.cell->IsInteriorCell();
				const float away = street || indoors || cameraInside ? 0.0f : FarWeight(mapping.sourceCenter, mapping.inward);
				a_room.daylight = away;
				{
					// What comes in is the street as seen through the doorway: as bright as the eye
					// finds the view, tinted as the outdoors' light on a surface facing out of it. The tint
					// is the game's colour, the view measured off the drawn scene: taken into the shaders'
					// working space before its luminance, so that with Linear Lighting the light comes in
					// at the view's brightness with the hue it is drawn with.
					std::array<float, 3> daylight{};
					const auto           tint = away > 0.0f ? Render::OutdoorAmbient(mapping.inward * -1.0f).transform(::Render::Backend::ToWorking) : std::nullopt;
					const auto           view = Portal::Snapshot::SceneBrightness();
					const float          luminance = tint ? 0.2126f * tint->red + 0.7152f * tint->green + 0.0722f * tint->blue : 0.0f;
					if (view && luminance > 0.0f) {
						const float scale = *view * away / luminance;
						daylight = { tint->red * scale, tint->green * scale, tint->blue * scale };
					}
					// Two rooms joined by an open door light each other through it: each takes the other's
					// light in through the doorway, the merged room this one's and this one the merged
					// room's (Backend::SetHostDaylight). Each room's light is kept by room, not by side
					// (Snapshot::SpaceLight), so the same light falls the same way whichever room the
					// player is in, and walking through changes nothing.
					std::array<float, 3> host{};
					// Near the doorway, the street's light falls into the room, on either side of it:
					// lit by its own lights alone, the room's entrance lay dim and warm against the bright
					// street, from inside and from the steps. The same light from both sides, so walking
					// through changes nothing; from across the street the street eye's light above takes
					// over. As bright as the street is drawn (Snapshot::SpaceLight, kept by worldspace:
					// through the doorway from inside, all round from the steps, eased between the
					// two), so it follows the weather and the hour. Worked out from the weather
					// instead, the outdoor ambient on a wall facing the street lit the room as
					// brightly on a foggy day as at noon in the sun, and the light on the street's
					// ground was still a few times off between noon, fog and night.
					if (!indoors && streetDoorwayLight > 0.0f) {
						auto*      streetCell = street ? a_portal.cell : here;
						const auto measured = Portal::Snapshot::SpaceLight(SpaceOf(streetCell));
						std::array<float, 3> light{};
						if (measured) {
							light = *measured;
						} else {
							// Not yet measured (indoors, the doorway not yet seen). Worked out from the game's
							// colours: into the working space the measured light is in.
							const auto* outdoors = OutdoorImageSpace();
							if (const auto ground = Render::StreetGroundLight(streetCell, outdoors ? outdoors->hdr.sunlightScale : 1.0f, StreetAltitude(a_portal)).transform(::Render::Backend::ToWorking)) {
								light = { ground->red * kGroundToView, ground->green * kGroundToView, ground->blue * kGroundToView };
							}
						}
						// Only into the room. Not on the street's side as well, though the room's light,
						// boosted, left the floor inside brighter than the ground outside where that lies
						// in the building's shadow (the College of Winterhold's Hall of the Elements at
						// night): there it lit what the street is measured by, and ran away (Whiterun's
						// street at night measured 100000 within seconds, the screen white). Nor the room's
						// own light out onto the street, which barely showed.
						const float strength = SwingEase(swung, a_room.swing, a_room.opening) * streetDoorwayLight * (1.0f - away);
						auto&       into = street ? host : daylight;
						for (int i = 0; i < 3; ++i) {
							into[i] += light[i] * strength;
						}
					}
					if (indoors && doorwayLight > 0.0f) {
						const float open = SwingEase(swung, a_room.swing, a_room.opening) * doorwayLight;
						const auto  hereLight = Portal::Snapshot::SpaceLight(here->GetFormID());
						const auto  roomLight = Portal::Snapshot::SpaceLight(a_portal.cell->GetFormID());
						for (int i = 0; i < 3; ++i) {
							daylight[i] = hereLight ? (*hereLight)[i] * open : 0.0f;
							host[i] = roomLight ? (*roomLight)[i] * open : 0.0f;
						}
					}
					a_room.lightIn = daylight;
					a_room.lightOut = host;
					::Render::Backend::SetMergedDaylight(a_slot, daylight.data());
					::Render::Backend::SetHostDaylight(a_slot, indoors || street ? host.data() : nullptr);
				}
				auto lighting = a_room.lighting;
				if (lighting) {
					(*lighting)[18] = 1.0f + (StreetEyeScale(a_portal.sourceDoor) - 1.0f) * away;
					// Outdoors the engine multiplies the sun by the image space's sunlight scale (1.7 on a
					// clear day in Whiterun) before the shaders get it; the weather's colour alone left
					// the street a dull grey with barely visible shadows, next to the bright street
					// outside.
					if (street) {
						const auto* outdoors = OutdoorImageSpace();
						const float scale = outdoors ? outdoors->hdr.sunlightScale : 1.0f;
						for (int i = 0; i < 3; ++i) {
							(*lighting)[i] *= scale;
						}
					}
				}
				SendMergedLighting(a_slot, lighting ? lighting->data() : nullptr);
				if (primary) {
					if (street && lighting) {
						const RE::NiPoint3 towardSun{ (*lighting)[3], (*lighting)[4], (*lighting)[5] };
						AimSunShadow(&towardSun);
					} else {
						AimSunShadow(nullptr);
					}
				}
				// The merged space is fogged as its own: seen from the street, the hall of a keep a few
				// thousand units deep stood in the street's haze, bluish, where the doorway's picture
				// before the merge (and the hall once walked in) had the keep's own.
				const auto fog = street ? Render::MergedFog() : Render::CellFog(a_portal.cell);
				SendMergedFog(a_slot, fog ? fog->data() : nullptr);
				// Up to the doorway it is the street's air, or the interior's the player is in (the
				// shaders leave the street seen from it fogged as outdoors all the way). The same from
				// every room.
				const auto front = here->IsInteriorCell() ? Render::CellFog(here) : !streetEye ? std::nullopt : Render::MergedFog();
				::Render::Backend::SetFrontFog(front ? front->data() : nullptr);
			}
		}

		// Everything the renderer keeps for a slot. Room 0 is also a gate's or an unmerged door's
		// (UpdateGateMask), which sets only its doorway and leaves: with the light and fog of the room
		// shown there before left behind, the next doorway masked there would be lit and fogged as
		// that room.
		void ClearSlot(int a_slot)
		{
			SendMergedDoor(a_slot, nullptr);
			SendMergedLighting(a_slot, nullptr);
			SendMergedFog(a_slot, nullptr);
			::Render::Backend::SetMergedDaylight(a_slot, nullptr);
			::Render::Backend::SetHostDaylight(a_slot, nullptr);
			if (a_slot == 0) {
				::Render::Backend::SetDoorLeaves(nullptr, 0);
			}
		}

		// A merged room no longer drawn (let go, or no longer among those shown): everything its
		// drawing changed goes back. Its cells stay merged until released (RemoteCell::Release).
		void EndMerged(MergedRoom& a_room, int a_slot)
		{
			for (auto& [object, holder] : a_room.actors) {
				// Only if it is still where it was put (the engine may have reloaded or moved it).
				if (object->parent && holder->parent == object->parent) {
					object->parent->DetachChild(object.get());
					holder->AttachChild(object.get(), true);
				}
			}
			a_room.actors.clear();
			if (a_slot == 0) {
				UnmergeLOD();
				SendInteriorSun(false);
				SendStreetSky(nullptr, {});
				::Render::Backend::SetFrontFog(nullptr);
				AimSunShadow(nullptr);
			}
			// Set again by the next update for the rooms still merged.
			MergedCull::Set({});
			ClearSlot(a_slot);
			a_room.door = 0;
			a_room.daylight = 0.0f;
			a_room.lightIn = {};
			a_room.lightOut = {};
			a_room.lightingTimer = 0.0f;
			a_room.seconds = 0.0f;
			MarkMergedShapes(a_room, nullptr, 0, false, false);
			// The room's door, the one swung (UpdateMerged), left where it is to be taken over.
			for (const auto* state : { &a_room.sourceDoor, &a_room.linkedDoor }) {
				if (state->door && !state->hidden) {
					LetGoOf(state->door, a_room.swing, a_room.opening);
				}
			}
			a_room.swing = 0.0f;
			a_room.doorShapes.clear();
			Doors::Close(a_room.sourceDoor);
			Doors::Close(a_room.linkedDoor);
			for (auto& open : a_room.extraDoors) {
				Doors::Close(open);
			}
			a_room.extraDoors.clear();
			a_room.extraScanned = false;
			a_room.markTimer = 0.0f;
			a_room.marked = false;
		}

		// ---- rooms merged beside the shown one ([Portals] iShownRooms) -----------------------------
		// The rooms kept behind other doors (warm) whose door is near enough to open are merged too,
		// each drawn in its own doorway and lit by its own light (render backend slots 1..3); indoors
		// hung, as the shown room, into the room of the interior their door is in. View only: the
		// shown room alone is walked into, carries the camera limit, the passage through its house and
		// the image-space blend. Walking up to one of them makes it the
		// shown room without merging it again; the shown room left for a nearer door goes on beside it.

		int BesideWanted()
		{
			return std::max(0, std::min(shownRoomsSetting, ::Render::Backend::MergedRooms()) - 1);
		}

		int FreeSlot()
		{
			for (int slot = 1; slot < ::Render::Backend::MergedRooms(); ++slot) {
				if (std::ranges::none_of(besideRooms, [&](const BesideRoom& a_room) { return a_room.slot == slot; })) {
					return slot;
				}
			}
			return 0;
		}

		// Whether a line of sight from the camera, as it is now, could pass the room's doorway: the
		// doorway on screen or near it, and the camera in front of the door (beside or behind the
		// house none does). Walls in between aren't considered.
		bool DoorwaySeen(const BesideRoom& a_room, const Portal::RemoteCell& a_space)
		{
			auto* camera = RE::Main::WorldRootCamera();
			if (!camera) {
				return true;
			}
			const auto mapping = Doors::TryCompute(Active{ a_room.sourceDoor, a_room.linkedDoor, a_room.cell, a_space.Generation() });
			if (!mapping) {
				return true;
			}
			const auto      offset = camera->world.translate - mapping->sourceCenter;
			constexpr float kBehindSlack = 10.0f;
			return offset.x * mapping->inward.x + offset.y * mapping->inward.y < kBehindSlack && DoorwayInView(*mapping, kSeenMargin);
		}

		// Paused, the room keeps everything it is drawn with (doors swung, shapes listed, its
		// doorway and light with the renderer), so it is drawn again the moment it wakes. Its cells
		// are parked: the engine's cull doesn't walk them.
		void SetBesidePaused(BesideRoom& a_room, Portal::RemoteCell& a_space, bool a_paused)
		{
			a_room.paused = a_paused;
			a_space.SetParked(a_paused);
			a_space.SetPaused(a_paused);
			logger::info("portal: {} {} (doorway {})", Probe::DescribeCell(a_room.cell), a_paused ? "paused" : "woken", a_paused ? "out of sight" : "in sight");
		}

		// Not drawn any more: its door let go (a stand-in takes it over, picture and all), its cells
		// left out of the cull until it is shown again or let go.
		std::vector<BesideRoom>::iterator HideBeside(std::vector<BesideRoom>::iterator a_room, std::string_view a_why)
		{
			auto* space = KeptSpace(a_room->cell);
			logger::info("portal: {} no longer shown beside the nearest door ({})", Probe::DescribeCell(a_room->cell), a_why);
			EndMerged(*a_room->state, a_room->slot);
			if (space) {
				space->SetParked(true);
			}
			// Destroyed only once the renderer can't find it any more.
			auto dying = std::move(a_room->state);
			const auto next = besideRooms.erase(a_room);
			PublishRooms();
			return next;
		}

		// The space a merged-beside room lives in is let go, or becomes the shown one.
		void HideBesideOf(const RE::TESObjectCELL* a_cell, std::string_view a_why)
		{
			if (const auto it = std::ranges::find(besideRooms, a_cell, &BesideRoom::cell); it != besideRooms.end()) {
				HideBeside(it, a_why);
			}
		}

		// a_cell, kept, becomes the shown room: if it was merged beside, its drawing state goes with
		// it, so it is drawn on without a break.
		void TakeBeside(const RE::TESObjectCELL* a_cell)
		{
			const auto it = std::ranges::find(besideRooms, a_cell, &BesideRoom::cell);
			if (it == besideRooms.end()) {
				return;
			}
			ClearSlot(it->slot);
			auto* cell = it->cell;
			auto  previous = std::exchange(primaryRoom, std::move(it->state));
			besideRooms.erase(it);
			PublishRooms();
			logger::info("portal: {} goes on as the shown room", Probe::DescribeCell(cell));
		}

		// The shown room, merged, left for a nearer door: kept and drawn on beside the next one
		// instead of let go. False when it can't be (walked into, the street, no room for it).
		bool DemoteShown(RE::TESObjectCELL* a_here, const Active& a_portal)
		{
			if (BesideWanted() <= 0 || !remote.merged || MergedOutdoors() || !a_portal.cell || !a_portal.cell->IsInteriorCell() ||
				remote.CollisionMerged() || playerInRoom || !remote.FullyLoaded()) {
				return false;
			}
			if (!FreeSlot()) {
				// Every slot taken: the farthest of them makes room (the shown room's door was the nearest).
				const auto origin = RE::PlayerCharacter::GetSingleton()->GetPosition();
				const auto farthest = std::ranges::max_element(besideRooms, {}, [&](const BesideRoom& a_room) {
					auto* door = Lookup(a_room.sourceDoor);
					return door ? origin.GetDistance(door->GetPosition()) : FLT_MAX;
				});
				HideBeside(farthest, "the shown room goes beside");
			}
			const int slot = FreeSlot();
			if (!slot) {
				return false;
			}
			CloseDoor();
			ClosePassage();
			SetActive(std::nullopt);
			ClearSlot(0);
			Portal::RemoteCell space;
			std::swap(space, remote);
			space.keptBehind = SpaceOf(a_here);
			warm.push_back(std::move(space));
			besideRooms.push_back({ a_portal.cell, a_portal.sourceDoor, a_portal.linkedDoor, slot, std::exchange(primaryRoom, std::make_unique<MergedRoom>()) });
			PublishRooms();
			lastEvent = std::format("{} goes on beside the nearer door", Probe::DescribeCell(a_portal.cell));
			logger::info("portal: {}", lastEvent);
			return true;
		}

		void UpdateBeside(RE::TESObjectCELL* a_here, float a_delta, std::vector<MergedCull::Room>& a_culls)
		{
			struct Pick
			{
				Portal::RemoteCell* space;
				RE::FormID          door;
				RE::FormID          linked;
				float               distance;
			};
			std::vector<Pick> picks;
			const int         wanted = MergeSupported() ? BesideWanted() : 0;
			const auto        origin = RE::PlayerCharacter::GetSingleton()->GetPosition();
			for (auto& space : warm) {
				auto* cell = space.Cell();
				if (wanted <= 0 || !cell ||!cell->IsInteriorCell() || !space.Healthy() || !space.FullyLoaded() || !Mergeable(a_here, cell)) {
					continue;
				}
				// By the door nearest the player into it: one doorway per room, its 3D can be in one place.
				const auto target = std::ranges::find(warmTargets, cell->GetFormID(), &WarmTarget::cell);
				auto*      door = target != warmTargets.end() ? Lookup(target->door) : nullptr;
				auto*      linked = target != warmTargets.end() ? Lookup(target->linked) : nullptr;
				if (!door || !linked || !door->Get3D() || !linked->Get3D() || LockedForPlayer(door)) {
					continue;
				}
				// Drawn while its door is to be open (Wanted), and on while it swings shut.
				const auto  shown = std::ranges::find_if(besideRooms, [&](const BesideRoom& a_room) { return a_room.cell == cell && a_room.sourceDoor == door->GetFormID(); });
				const float distance = origin.GetDistance(door->GetPosition());
				if (!Wanted(door, linked) && (shown == besideRooms.end() || shown->state->swing <= 0.0f)) {
					continue;
				}
				picks.push_back({ &space, door->GetFormID(), linked->GetFormID(), distance });
			}
			std::ranges::sort(picks, {}, &Pick::distance);
			if (std::cmp_greater(picks.size(), wanted)) {
				picks.resize(wanted);
			}
			for (auto it = besideRooms.begin(); it != besideRooms.end();) {
				const bool picked = std::ranges::any_of(picks, [&](const Pick& a_pick) { return a_pick.space->Cell() == it->cell && a_pick.door == it->sourceDoor; });
				it = picked ? std::next(it) : HideBeside(it, wanted > 0 ? "door out of reach or others nearer" : "none to be shown");
			}
			// One merge a frame at most: each is a long frame.
			bool mergedOne = false;
			for (const auto& pick : picks) {
				auto* cell = pick.space->Cell();
				if (std::ranges::any_of(besideRooms, [&](const BesideRoom& a_room) { return a_room.cell == cell; })) {
					continue;
				}
				const int slot = FreeSlot();
				if (!slot) {
					break;
				}
				const Active portal{ pick.door, pick.linked, cell, pick.space->Generation() };
				auto         state = std::make_unique<MergedRoom>();
				try {
					// Paused as a room kept out of sight: the merge's update below takes its lights in.
					pick.space->SetPaused(false);
					if (!pick.space->merged) {
						if (mergedOne) {
							continue;
						}
						mergedOne = true;
						FrameHooks::CaptureEventFrames(L"merge", 40);
						const auto  started = std::chrono::steady_clock::now();
						std::size_t children = 0;
						auto*       parent = a_here->IsInteriorCell() ? InteriorBranch(Lookup(pick.door), children) : nullptr;
						const auto  result = pick.space->Merge(PlacementOf(portal, Doors::Compute(portal)), parent);
						Reveal(*state, *pick.space, pick.door);
						pick.space->Update(0.0f);
						logger::info("portal: merged {} beside the nearest door ({}, {:.1f} ms)", Probe::DescribeCell(cell), result.dump(),
							std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - started).count());
					} else {
						Reveal(*state, *pick.space, pick.door);
						logger::info("portal: {} shown beside the nearest door again", Probe::DescribeCell(cell));
					}
				} catch (const std::exception& e) {
					logger::warn("portal: could not merge {} beside the nearest door: {}", Probe::DescribeCell(cell), e.what());
					continue;
				}
				besideRooms.push_back({ cell, pick.door, pick.linked, slot, std::move(state) });
				PublishRooms();
			}
			for (auto& beside : besideRooms) {
				auto* space = KeptSpace(beside.cell);
				if (!space) {
					continue;
				}
				beside.unseen = beside.seen ? 0.0f : beside.unseen + a_delta;
				if (const bool pause = pauseUnseen && beside.unseen >= kPauseAfterSeconds; pause != beside.paused) {
					SetBesidePaused(beside, *space, pause);
				}
				if (beside.paused) {
					ReturnLeavers(*beside.state, *space);
					continue;
				}
				auto* door = Lookup(beside.sourceDoor);
				auto* linked = Lookup(beside.linkedDoor);
				const bool open = door && linked && Wanted(door, linked);
				UpdateMerged(*beside.state, *space, Active{ beside.sourceDoor, beside.linkedDoor, beside.cell, space->Generation() }, beside.slot, open, a_delta, a_culls);
			}
		}
	}

	void SetMergedOwnLighting(bool a_own)
	{
		mergedOwnLighting = a_own;
		primaryRoom->lightingTimer = 0.0f;
		for (auto& beside : besideRooms) {
			beside.state->lightingTimer = 0.0f;
		}
	}

	void RefreshMergedShapes(RE::FormID a_door)
	{
		if (primaryRoom->door == a_door) {
			primaryRoom->marked = false;
		}
		for (auto& beside : besideRooms) {
			if (beside.sourceDoor == a_door) {
				beside.state->marked = false;
			}
		}
	}

	int ShownRooms()
	{
		return shownRoomsSetting;
	}

	void SetShownRooms(int a_count)
	{
		shownRoomsSetting = std::clamp(a_count, 1, kMaxShownRooms);
	}

	bool PauseUnseenRooms()
	{
		return pauseUnseen;
	}

	void SetPauseUnseenRooms(bool a_pause)
	{
		pauseUnseen = a_pause;
	}

	std::vector<RE::TESObjectCELL*> MergedCells()
	{
		std::vector<RE::TESObjectCELL*> cells;
		if (remote.merged) {
			cells = remote.Cells();
		}
		for (const auto& beside : besideRooms) {
			if (const auto* space = KeptSpace(beside.cell); space && !beside.paused) {
				cells.insert(cells.end(), space->Cells().begin(), space->Cells().end());
			}
		}
		return cells;
	}

	int MergedRoomBehind(RE::FormID a_door)
	{
		const auto found = std::ranges::find_if(roomsBySlot, [&](const MergedRoom* a_room) { return a_room && a_room->door == a_door; });
		return found != roomsBySlot.end() ? static_cast<int>(found - roomsBySlot.begin()) : -1;
	}

	int MergedRoomOf(const RE::BSGeometry* a_shape)
	{
		if (UseLiveSpace()) {
			if (std::ranges::any_of(roomsBySlot, [](const MergedRoom* a_room) { return a_room != nullptr; })) {
				if (const auto space = LiveSpaceOf(a_shape); space >= 0) {
					return space;
				}
			}
		} else {
			for (int slot = 0; slot < static_cast<int>(roomsBySlot.size()); ++slot) {
				if (roomsBySlot[slot] && roomsBySlot[slot]->shapes.contains(a_shape)) {
					return slot;
				}
			}
		}
		// Water hangs under the water system, not in its cell's 3D, and only the space the player
		// is in has any: with the street merged into an interior it is the street's, with rooms
		// merged into the street the street's too, the player's space. Masked as the player's, the
		// street's canal running under the houses showed in the Ratway's doorway, over the steps
		// down behind it.
		if (streetMerged && netimmerse_cast<RE::BSWaterShaderProperty*>(a_shape->GetGeometryRuntimeData().shaderProperty.get())) {
			return 0;
		}
		// The weather's rain and snow too: they follow the camera into the interior, and fall only in
		// the street seen through the doorway.
		if (streetMerged) {
			const auto* precip = RE::Sky::GetSingleton()->precip;
			if (a_shape == precip->currentPrecip.get() || a_shape == precip->lastPrecip.get()) {
				return 0;
			}
		}
		return -1;
	}

	RE::ShadowSceneNode* MergedRoomScene(int a_slot)
	{
		return a_slot >= 0 && a_slot < static_cast<int>(scenesBySlot.size()) ? scenesBySlot[a_slot] : nullptr;
	}

	void BeforePlayerView()
	{
		ForgetSpaces();  // the update may have hung people and rooms elsewhere since the shadow passes
		for (auto& beside : besideRooms) {
			auto* space = KeptSpace(beside.cell);
			if (!space) {
				continue;
			}
			// With the camera as this view has it: it moved after the update that paused rooms.
			beside.seen = !pauseUnseen || DoorwaySeen(beside, *space);
			if (beside.paused && beside.seen) {
				// Turned towards it faster than the update noticed: woken for this view already, drawn
				// as it was paused (left out of this frame's cull, so whole), not missing.
				beside.unseen = 0.0f;
				SetBesidePaused(beside, *space, false);
				std::scoped_lock lock(shownCellsLock);
				shownCells.insert(shownCells.end(), space->Cells().begin(), space->Cells().end());
			}
			if (!beside.paused) {
				LightScene::PrepareUnshownForView(space->Scene());
			}
		}
	}

	bool IsPlayerShape(const RE::BSGeometry* a_shape)
	{
		return UseLiveSpace() ? LiveSpaceOf(a_shape) == kSpacePlayer : playerShapes.contains(a_shape);
	}

	RemoteCell* SpaceBehind(RE::FormID a_sourceDoor)
	{
		if (active && active->sourceDoor == a_sourceDoor && remote.Attached()) {
			return &remote;
		}
		const auto beside = std::ranges::find(besideRooms, a_sourceDoor, &BesideRoom::sourceDoor);
		return beside != besideRooms.end() ? KeptSpace(beside->cell) : nullptr;
	}

	bool IsUnmaskedShape(const RE::BSGeometry* a_shape)
	{
		return IsPlayerShape(a_shape) || ItemTravel::IsUnmaskedShape(a_shape) || std::ranges::contains(openDoorShapes, a_shape) ||
		       std::ranges::any_of(roomsBySlot, [&](const MergedRoom* a_room) { return a_room && std::ranges::contains(a_room->doorShapes, a_shape); });
	}

	bool IsShownRemoteCell(const RE::TESObjectCELL* a_cell)
	{
		std::scoped_lock lock(shownCellsLock);
		return std::ranges::find(shownCells, a_cell) != shownCells.end();
	}

	bool IsMergedShape(const RE::BSGeometry* a_shape)
	{
		return MergedRoomOf(a_shape) >= 0;
	}

	std::vector<DoorwayFill> StandIns()
	{
		std::vector<DoorwayFill> fills;
		for (const auto& [id, standIn] : standIns) {
			auto* door = Lookup(id);
			if (door && door->Get3D() && standIn.picture && (!standIn.handedOver || standIn.fade > 0.0f)) {
				fills.push_back({ id, standIn.outdoors, standIn.gate, standIn.handedOver ? standIn.fade : 1.0f });
			}
		}
		return fills;
	}

	std::optional<DoorwayFill> SnapshotChance()
	{
		// The doorway fully open on the real space for a moment: the room's late lights adopted,
		// the door done swinging.
		static std::optional<std::chrono::steady_clock::time_point> since;
		const auto portal = GetActive();
		const bool open = portal && !standIns.contains(portal->sourceDoor) &&
		                  (remote.merged ? primaryRoom->swing >= 1.0f : (ActivePortal() && openDoor.door == portal->sourceDoor && openDoorSwing >= 1.0f));
		if (!open) {
			since.reset();
			return std::nullopt;
		}
		const auto now = std::chrono::steady_clock::now();
		if (!since) {
			since = now;
		}
		if (now - *since < std::chrono::milliseconds(1500)) {
			return std::nullopt;
		}
		auto* here = RE::PlayerCharacter::GetSingleton()->GetParentCell();
		const bool outdoors = portal->cell && !portal->cell->IsInteriorCell();
		const bool gate = outdoors && here && !here->IsInteriorCell();
		// A city gate only when it shows one (StandInSwinging): a picture nobody sees is megabytes on disk.
		if (gate && !Portal::Doors::PictureFromAfar(Portal::Doors::CorrectionDoor(portal->sourceDoor, true, portal->linkedDoor, true))) {
			return std::nullopt;
		}
		// Nor the street from inside: shown only live (StreetShownLive).
		if (outdoors && !gate) {
			return std::nullopt;
		}
		return DoorwayFill{ portal->sourceDoor, outdoors, gate, 1.0f };
	}

	json MergedShapesReport(const RE::NiPoint3& a_near, float a_far)
	{
		std::vector<const RE::BSGeometry*> shapes;
		for (const auto* room : roomsBySlot) {
			if (room) {
				for (const auto* shape : room->shapes) {
					shapes.push_back(shape);
				}
			}
		}
		json out = json::array();
		for (auto* shape : shapes) {
			auto* geometry = const_cast<RE::BSGeometry*>(shape);
			const auto& world = geometry->world.translate;
			int farBones = 0, bones = 0;
			if (auto* skin = geometry->GetGeometryRuntimeData().skinInstance.get()) {
				bones = static_cast<int>(skin->skinData ? skin->skinData->bones : 0);
				for (int i = 0; i < bones; ++i) {
					if (auto* bone = skin->bones[i]; bone && bone->world.translate.GetDistance(a_near) > a_far) {
						++farBones;
					}
				}
			}
			const bool isFar = world.GetDistance(a_near) > a_far;
			if (isFar || farBones) {
				auto* top = geometry->parent;
				while (top && top->parent && !top->GetUserData()) {
					top = top->parent;
				}
				auto* ref = top ? top->GetUserData() : nullptr;
				out.push_back(std::format("{} '{}' ref {:08X} pos ({:.0f} {:.0f} {:.0f}) bones {}/{} far", geometry->GetRTTI() ? geometry->GetRTTI()->name : "?", geometry->name.c_str(),
					ref ? ref->GetFormID() : 0, world.x, world.y, world.z, farBones, bones));
			}
		}
		return out;
	}

	json SceneCheck(float a_radius)
	{
		// Things that stand still where their reference stands (no physics, no animation, not doors,
		// which the portal hides or swings): what a merge or a hand-over that went wrong leaves
		// hanging nowhere or in the wrong place.
		const auto still3D = [](RE::TESObjectREFR* a_ref) -> RE::NiAVObject* {
			auto* base = a_ref ? a_ref->GetBaseObject() : nullptr;
			if (!base || a_ref->IsDisabled() || a_ref->IsDeleted() || a_ref->As<RE::Actor>() ||
				!base->Is(RE::FormType::Static, RE::FormType::MovableStatic, RE::FormType::Tree, RE::FormType::Flora, RE::FormType::Furniture, RE::FormType::Container) ||
				static_cast<RE::TESObject*>(base)->IsMarker()) {
				return nullptr;
			}
			return a_ref->Get3D();
		};
		// In an interior built of rooms, what lies outside them hangs nowhere and is drawn through
		// the graph of the player's cell (ENGINE.md, Culling).
		auto*      playerLoaded = RE::PlayerCharacter::GetSingleton()->GetParentCell()->GetRuntimeData().loadedData;
		const auto* graph = playerLoaded ? playerLoaded->portalGraph.get() : nullptr;
		const auto inScene = [&](const RE::NiAVObject* a_object) {
			while (a_object->parent) {
				a_object = a_object->parent;
			}
			const auto listed = [&](const auto& a_list) { return std::ranges::any_of(a_list, [&](const auto& a_child) { return a_child.get() == a_object; }); };
			return a_object == RE::Main::WorldRootNode() || (graph && (listed(graph->alwaysRenderChildren) || listed(graph->pendingAlwaysRenderAdds)));
		};
		struct Part
		{
			int                      checked = 0;
			std::vector<std::string> problems;
		};
		// a_toWorld: where the space's own coordinates are drawn.
		const auto checkRef = [&](Part& a_part, RE::TESObjectREFR* a_ref, const RE::NiTransform& a_toWorld) {
			auto* object = still3D(a_ref);
			if (!object) {
				return;
			}
			++a_part.checked;
			const auto expected = a_toWorld * a_ref->GetPosition();
			const auto& at = object->world.translate;
			auto*       model = a_ref->GetBaseObject()->As<RE::TESModel>();
			const auto  name = std::format("{:08X} '{}'", a_ref->GetFormID(), model ? model->GetModel() : "");
			if (!inScene(object)) {
				a_part.problems.push_back(std::format("{} hangs nowhere", name));
			} else if (at.GetDistance(expected) > 50.0f) {
				a_part.problems.push_back(std::format("{} drawn at ({:.0f} {:.0f} {:.0f}), belongs at ({:.0f} {:.0f} {:.0f})", name, at.x, at.y, at.z, expected.x, expected.y, expected.z));
			}
		};
		// A door drawn without its leaves (Pristine): shapes hidden that no opener hid.
		const auto checkDoor = [&](Part& a_part, RE::TESObjectREFR* a_ref) {
			auto* base = a_ref->GetBaseObject();
			// An automatic door is a box the engine itself hides.
			if (!base || !base->Is(RE::FormType::Door) || a_ref->IsDisabled() || !a_ref->Get3D() || static_cast<RE::TESObject*>(base)->IsMarker() ||
				base->As<RE::TESObjectDOOR>()->flags.any(RE::TESObjectDOOR::Flag::kAutomatic)) {
				return;
			}
			++a_part.checked;
			if (const auto hidden = Doors::HiddenByNoOpener(a_ref)) {
				a_part.problems.push_back(std::format("door {:08X}: {} shape(s) hidden by no opener", a_ref->GetFormID(), hidden));
			}
		};
		const auto checkCellRefs = [&](Part& a_part, RE::TESObjectCELL* a_cell, const RE::NiPoint3& a_center, const RE::NiTransform& a_toWorld) {
			a_cell->ForEachReference([&](RE::TESObjectREFR* a_ref) {
				if (a_ref && a_ref->GetPosition().GetDistance(a_center) <= a_radius) {
					checkRef(a_part, a_ref, a_toWorld);
					checkDoor(a_part, a_ref);
				}
				return RE::BSContainer::ForEachResult::kContinue;
			});
		};
		const auto partJson = [](const Part& a_part) {
			const auto shown = std::min<std::size_t>(a_part.problems.size(), 40);
			return json{ { "checked", a_part.checked }, { "problemCount", a_part.problems.size() },
				{ "problems", std::vector<std::string>(a_part.problems.begin(), a_part.problems.begin() + shown) } };
		};

		// The player's own space, drawn where it stands.
		auto*      player = RE::PlayerCharacter::GetSingleton();
		auto*      here = player->GetParentCell();
		const auto center = player->GetPosition();
		Part       own;
		std::vector<RE::TESObjectCELL*> ownCells{ here };
		if (auto* tes = RE::TES::GetSingleton(); !here->IsInteriorCell() && tes->gridCells) {
			ownCells.clear();
			for (std::uint32_t x = 0; x < tes->gridCells->length; ++x) {
				for (std::uint32_t y = 0; y < tes->gridCells->length; ++y) {
					if (auto* cell = tes->gridCells->GetCell(x, y); cell && cell->IsAttached()) {
						ownCells.push_back(cell);
					}
				}
			}
			if (auto* world = here->GetRuntimeData().worldSpace; world && world->persistentCell) {
				ownCells.push_back(world->persistentCell);
			}
		}
		for (auto* cell : ownCells) {
			checkCellRefs(own, cell, center, RE::NiTransform());
		}
		json result{ { "cell", Probe::DescribeCell(here) }, { "here", partJson(own) }, { "merged", nullptr } };
		bool ok = own.problems.empty();

		// The space merged behind the door, drawn moved to the door.
		const auto portal = GetActive();
		if (portal && remote.merged) {
			const auto toSource = PlacementOf(*portal, Doors::Compute(*portal)).toSource;
			auto*      linked = Lookup(portal->linkedDoor);
			const auto linkedAt = linked->GetPosition();
			const bool street = !remote.Cell()->IsInteriorCell();
			Part       merged;
			for (auto* cell : remote.Cells()) {
				checkCellRefs(merged, cell, linkedAt, toSource);
			}
			if (auto* world = street ? remote.Cell()->GetRuntimeData().worldSpace : nullptr; world && world->persistentCell) {
				checkCellRefs(merged, world->persistentCell, linkedAt, toSource);
			}
			if (street) {
				// The land of each cell, by where its quads are drawn (horizontally: the move turns
				// only about the vertical).
				for (auto* cell : remote.Cells()) {
					auto* land = cell->GetRuntimeData().cellLand;
					auto* data = land ? land->loadedData : nullptr;
					auto* coordinates = cell->GetCoordinates();
					const auto cellCenter = toSource * RE::NiPoint3{ (coordinates->cellX + 0.5f) * 4096.0f, (coordinates->cellY + 0.5f) * 4096.0f, 0.0f };
					for (int quad = 0; data && quad < 4; ++quad) {
						auto* mesh = data->mesh[quad];
						if (!mesh) {
							continue;
						}
						++merged.checked;
						const auto& c = mesh->worldBound.center;
						if (!inScene(mesh)) {
							merged.problems.push_back(std::format("land of {:08X} quad {} hangs nowhere", cell->GetFormID(), quad));
						} else if (std::hypot(c.x - cellCenter.x, c.y - cellCenter.y) > 3000.0f) {
							merged.problems.push_back(std::format("land of {:08X} quad {} drawn around ({:.0f} {:.0f}), belongs around ({:.0f} {:.0f})", cell->GetFormID(), quad, c.x, c.y, cellCenter.x, cellCenter.y));
						}
					}
				}
				if (!mergedLOD) {
					merged.problems.push_back("the distant LOD isn't shown with the street");
				} else if (mergedLOD->root->world.translate.GetDistance(toSource.translate) > 1.0f) {
					const auto& at = mergedLOD->root->world.translate;
					merged.problems.push_back(std::format("the distant LOD drawn at ({:.0f} {:.0f} {:.0f}), belongs at ({:.0f} {:.0f} {:.0f})", at.x, at.y, at.z, toSource.translate.x,
						toSource.translate.y, toSource.translate.z));
				}
			}
			ok &= merged.problems.empty();
			result["merged"] = partJson(merged);
			result["merged"]["space"] = Probe::DescribeCell(remote.Cell());
			result["merged"]["street"] = street;
		}
		result["ok"] = ok;
		return result;
	}

	json MergeTest()
	{
		const auto portal = GetActive();
		if (!portal) {
			throw std::runtime_error("no active portal");
		}
		CloseDoor();
		return remote.Merge(PlacementOf(*portal, Doors::Compute(*portal)));
	}

	json Status()
	{
		const auto portal = GetActive();
		return {
			{ "enabled", enabled },
			{ "merged", remote.merged },
			{ "mergeEnabled", mergeEnabled },
			{ "doorUse", Portal::DoorUse::Status() },
			{ "standIns", [] {
				 json out = json::array();
				 for (const auto& [id, standIn] : standIns) {
					 out.push_back({ { "door", std::format("{:08X}", id) }, { "swinging", std::format("{:08X}", standIn.swinging) }, { "swing", standIn.swing },
						 { "fade", standIn.fade }, { "handedOver", standIn.handedOver }, { "outdoors", standIn.outdoors }, { "cameThrough", standIn.cameThrough } });
				 }
				 return out;
			 }() },
			{ "doorwayPictures", Portal::Snapshot::Describe() },
			{ "remoteStepping", RemoteCell::stepEnabled },
			{ "active", portal ? json{ { "sourceDoor", std::format("{:08X}", portal->sourceDoor) }, { "linkedDoor", std::format("{:08X}", portal->linkedDoor) }, { "mapping", [&] {
										 try {
											 const auto m = Portal::Doors::Compute(*portal);
											 return json{ { "center", { m.sourceCenter.x, m.sourceCenter.y, m.sourceCenter.z } }, { "inward", { m.inward.x, m.inward.y } },
												 { "halfWidth", m.halfWidth }, { "halfDepth", m.halfDepth }, { "yawDelta", m.yawDelta } };
										 } catch (const std::exception& e) {
											 return json(e.what());
										 }
									 }() } }
								: json(nullptr) },
			{ "remote", remote.Describe() },
			{ "lod", [] {
				 const auto count = [](RE::NiNode* a_node) {
					 int shapes = 0;
					 if (a_node) {
						 RE::BSVisit::TraverseScenegraphGeometries(a_node, [&](RE::BSGeometry*) {
							 ++shapes;
							 return RE::BSVisit::BSVisitControl::kContinue;
						 });
					 }
					 return a_node ? shapes : -1;
				 };
				 const auto* active = RE::BGSTerrainManager::GetActiveManager();
				 auto* tes = RE::TES::GetSingleton();
				 return json{ { "active", active && active->worldSpace ? active->worldSpace->GetFormEditorID() : "" }, { "grid", { tes->currentGridX, tes->currentGridY } },
					 { "staticDataLoaded", active && active->staticDataLoaded }, { "land", count(RE::BGSTerrainManager::GetLODLandRoot().get()) },
					 { "objects", count(RE::BGSTerrainManager::GetLODObjectRoot().get()) }, { "trees", count(RE::BGSTerrainManager::GetTreeNode().get()) } };
			 }() },
			{ "lastEvent", lastEvent },
			{ "lightScenes", LightScene::DescribeAll(remote.Cell3D()) },
			{ "warm", [] {
				 json out = json::array();
				 for (const auto& space : warm) {
					 out.push_back({ { "cell", Probe::DescribeCell(space.Cell()) }, { "healthy", space.Healthy() }, { "fullyLoaded", space.FullyLoaded() },
						 { "lights", space.adoptedLights }, { "paused", space.Paused() }, { "keptBehind", std::format("{:08X}", space.keptBehind) },
						 { "keptAway", space.keptAway } });
				 }
				 return json{ { "max", shownRoomsSetting }, { "distance", kWarmDistance }, { "sparse", sparse }, { "reach", warmReach }, { "activate", ActivateRadius() },
					 { "spaces", out }, { "targets", warmTargets.size() } };
			 }() },
			{ "shownRooms", [] {
				 json beside = json::array();
				 for (const auto& room : besideRooms) {
					 const auto* space = KeptSpace(room.cell);
					 beside.push_back({ { "cell", Probe::DescribeCell(room.cell) }, { "door", std::format("{:08X}", room.sourceDoor) }, { "slot", room.slot },
						 { "swing", room.state->swing }, { "shapes", room.state->shapes.size() }, { "seen", room.seen }, { "paused", room.paused },
						 { "lightScene", space ? LightScene::Describe(space->Scene(), space->Cell3D()) : json(nullptr) } });
				 }
				 json parked = json::array();
				 for (const auto& space : warm) {
					 if (space.Parked()) {
						 parked.push_back(Probe::DescribeCell(space.Cell()));
					 }
				 }
				 return json{ { "setting", shownRoomsSetting }, { "pauseUnseen", pauseUnseen }, { "beside", beside }, { "parked", parked },
					 { "backendRooms", ::Render::Backend::MergedRooms() } };
			 }() },
			{ "lightOcclusion", LightOcclusion::Describe() },
			{ "mergedCull", MergedCull::Describe() },
			{ "render", ::Render::Backend::Describe() },
			{ "npcTravel", NpcTravel::Status() },
			{ "itemTravel", ItemTravel::Status() },
			// Which Havok world the engine steps (*ID 400440) against the player's and the remote one.
			{ "havok", [] {
				 static REL::Relocation<RE::bhkWorld**> current{ REL::RelocationID(514280, 400440) };
				 auto*      here = RE::PlayerCharacter::GetSingleton()->GetParentCell();
				 const auto ptr = [](const void* a_p) { return std::format("{:X}", reinterpret_cast<std::uintptr_t>(a_p)); };
				 auto* remoteWorld = remote.Cell() ? remote.Cell()->GetbhkWorld() : nullptr;
				 return json{ { "stepped", ptr(*current) }, { "playerCell", ptr(here ? here->GetbhkWorld() : nullptr) }, { "remote", ptr(remoteWorld) },
					 // The flag the step reads (ENGINE.md, Havok): cleared, a world stepped does nothing.
					 { "remoteActive", remoteWorld ? *(reinterpret_cast<const std::uint8_t*>(remoteWorld) + 0xC701) : -1 } };
			 }() },
		};
	}
}

// Asked by the patched Community Shaders for every shape it draws while a space is merged in.
// (A marker bit in the shape's flags was tried first: bit 30 is in use on many exterior statics.)
// Diagnostics (dump_world): how often the patched Community Shaders asks, and how often the answer is yes.

extern "C" __declspec(dllexport) bool SeamlessPortal_IsMergedShape(RE::BSGeometry* a_shape)
{
	return Portal::Manager::IsMergedShape(a_shape);
}

// Asked by the patched Community Shaders for every shape it draws: what the shape is to the merged
// doorways (Render::ShapeTag), which its shaders mask and light by.
extern "C" __declspec(dllexport) std::uint32_t SeamlessPortal_ShapeTag(RE::BSRenderPass* a_pass)
{
	namespace Tag = ::Render::ShapeTag;
	std::uint32_t tag = 0;
	// A shadow map is drawn from a light, and a doorway mask taken through the camera's matrices
	// lands anywhere there. Told by the depth target: the technique doesn't say, the engine draws
	// most statics' depth for the main view with the shadow map technique too.
	switch (RE::BSGraphics::RendererShadowState::GetSingleton()->GetRuntimeData().depthStencil) {
	case RE::RENDER_TARGETS_DEPTHSTENCIL::kSHADOWMAPS_ESRAM:
	case RE::RENDER_TARGETS_DEPTHSTENCIL::kVOLUMETRIC_LIGHTING_SHADOWMAPS_ESRAM:
	case RE::RENDER_TARGETS_DEPTHSTENCIL::kSHADOWMAPS:
	case RE::RENDER_TARGETS_DEPTHSTENCIL::kPRECIPITATION_OCCLUSION_MAP:
		tag |= Tag::kLightView;
		break;
	default:
		break;
	}
	if (!::Render::Backend::AnyMerged()) {
		return tag;
	}
	// Which of the rooms merged at once, by its slot, as the doors and lights were sent.
	if (const int room = Portal::Manager::MergedRoomOf(a_pass->geometry); room >= 0) {
		tag |= Tag::kRemote | (static_cast<std::uint32_t>(room) << Tag::kRoomShift);
	}
	// The player walking through the doorway belongs to neither side: cut at the door plane, half
	// of them vanished on the way in. Nor does the doorway's door swung across it.
	if (Portal::Manager::IsUnmaskedShape(a_pass->geometry)) {
		tag |= Tag::kUnmasked;
	}
	return tag;
}

// The light scene a merged room's shapes are lit from: rooms merged at once stand in the same
// place in their own coordinates, each has its own, and only one is registered with the engine.
extern "C" __declspec(dllexport) RE::ShadowSceneNode* SeamlessPortal_MergedRoomScene(int a_slot)
{
	return Portal::Manager::MergedRoomScene(a_slot);
}

namespace
{
	std::vector<Portal::RemoteCell>::iterator LetGoKept(std::vector<Portal::RemoteCell>::iterator a_space, std::string_view a_why)
	{
		Portal::Manager::HideBesideOf(a_space->Cell(), a_why);
		logger::info("portal: let go of {}, kept behind its door ({})", Probe::DescribeCell(a_space->Cell()), a_why);
		a_space->Release();
		return warm.erase(a_space);
	}
}

// ---- door drive: see Portal/DoorDriveApi.h and docs/DOOR-DRIVE.md ----------------------------------------

extern "C" __declspec(dllexport) void SeamlessPortal_SetDoorDriver(bool a_on)
{
	doorDriver = a_on;
	logger::info("portal: door drive {}", a_on ? "on: doors are pushed, not used" : "off");
}

extern "C" __declspec(dllexport) void SeamlessPortal_DriveDoor(std::uint32_t a_door, std::uint32_t a_linked, std::uint32_t a_into, float a_amount)
{
	Portal::Doors::LatchSwing(a_door, a_linked, a_into);
	if (a_amount < 0.0f) {
		if (DrivenAmount(a_door, a_linked)) {
			drive.on = false;
		}
		return;
	}
	drive = { a_door, a_linked, std::min(a_amount, 1.0f), true };
}

extern "C" __declspec(dllexport) bool SeamlessPortal_DoorInfo(SeamlessDoorInfo* a_out)
{
	SEAMLESS_ASSERT(a_out->version == kSeamlessDoorInfoVersion);
	const auto portal = GetActive();
	if (!portal) {
		return false;
	}
	auto* source = Lookup(portal->sourceDoor);
	auto* linked = Lookup(portal->linkedDoor);
	if (!source || !source->Get3D() || !linked) {
		return false;
	}
	const auto mapping = Portal::Doors::TryCompute(*portal);
	if (!mapping) {
		return false;
	}
	*a_out = {};
	a_out->version = kSeamlessDoorInfoVersion;
	a_out->sourceDoor = portal->sourceDoor;
	a_out->linkedDoor = portal->linkedDoor;
	a_out->ready = remote.merged || Portal::Manager::PortalPassShown();
	auto* here = source->GetParentCell();
	a_out->gate = here && !here->IsInteriorCell() && portal->cell && !portal->cell->IsInteriorCell();
	a_out->locked = source->IsLocked() || linked->IsLocked();
	a_out->amount = shownSwing.door == portal->sourceDoor ? shownSwing.amount : 0.0f;
	const auto settings = Portal::Doors::CorrectionDoor(source, linked)->GetFormID();
	a_out->swingDegrees = Portal::Doors::SwingDegrees(settings);
	a_out->opensInto = OpensAway(source, linked) ? portal->linkedDoor : portal->sourceDoor;
	const auto put = [](float* a_to, const RE::NiPoint3& a_p) {
		a_to[0] = a_p.x;
		a_to[1] = a_p.y;
		a_to[2] = a_p.z;
	};
	put(a_out->center, mapping->sourceCenter);
	put(a_out->inward, mapping->inward);
	a_out->halfWidth = mapping->halfWidth;
	a_out->halfHeight = mapping->halfHeight;
	a_out->halfDepth = mapping->halfDepth;
	for (const auto& edge : Portal::Doors::LeafEdges(source)) {
		if (a_out->leafCount == std::size(a_out->leaves)) {
			break;
		}
		auto& leaf = a_out->leaves[a_out->leafCount++];
		put(leaf.hinge, edge.hinge);
		put(leaf.freeEnd, edge.freeEnd);
		leaf.halfHeight = edge.halfHeight;
		leaf.halfThickness = edge.halfThickness;
	}
	return true;
}
