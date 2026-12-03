#include "Portal/Travel.h"
#include <unordered_set>
#include "Portal/RemoteCell.h"

#include "Bridge/AgentMode.h"
#include "Bridge/FrameHooks.h"
#include "Bridge/Perf.h"
#include "Bridge/Sampler.h"
#include "Hooks.h"
#include "Paths.h"
#include "Portal/CameraLimit.h"
#include "Portal/CullingProcess.h"
#include "Portal/ItemTravel.h"
#include "Portal/LightScene.h"
#include "Portal/NpcTravel.h"
#include "Portal/PlayerSpace.h"
#include "Probe.h"
#include "Render/Backend.h"

namespace
{
	using Clock = std::chrono::steady_clock;

	// ID 13363 (TES: show/hide the loading screen) returns without showing it while this is set.
	REL::Relocation<bool*> skipLoadScreen{ REL::RelocationID(514187, 400337) };
	// Set while the loading screen is up (written by ID 13363).
	REL::Relocation<bool*> loadScreenUp{ REL::RelocationID(514186, 400336) };

	struct Trace
	{
		bool                     running = false;
		Clock::time_point        start;
		Clock::time_point        lastFrame;
		RE::FormID               fromCell = 0;
		RE::FormID               door = 0;
		std::uint32_t            frames = 0;
		double                   worstFrameMs = 0.0;
		double                   arrivedMs = -1.0;
		std::vector<std::string> events;
	};
	Trace                                  trace;
	json                                   lastResult;
	std::filesystem::path                  profileFile;       // diagnostics: the next transition is sampled (Sampler) into this file
	bool                                   profileAllThreads = false;  // ... the job threads too
	// Diagnostics, agent sessions only ([Portals] sProfileCrossingsTo): every crossing is sampled
	// for kProfileAllSeconds into a numbered file in this folder. The long frames come up to a few
	// seconds after the crossing, beyond the bridge command's one and a half.
	std::filesystem::path                  profileAllTo;
	constexpr double                       kProfileAllSeconds = 5.0;
	std::optional<Portal::Manager::Active> pending;
	// `pending` for the present thread, which mustn't take `lock`: the main thread holds it through
	// every teleport, also one with a loading screen, whose frames are presented from another thread
	// while the main thread waits for the loads; that wait never ended (a moveto out of a building).
	std::atomic<bool>                      pendingSet = false;
	bool                                   pendingLimitsCamera = true;
	float                                  pendingCameraFloor = 0.0f;
	bool                                   pendingExact = false;  // see Request
	std::optional<RE::NiPoint3>            exactArrival;          // see Begin
	std::optional<RE::NiPoint3>            mappedPlace;           // where the trip carries the player, exactly
	bool                                   settleMapped = false;  // ... and they are put there after the teleport (ProcessTeleportHook)
	constexpr float                        kCameraEaseSeconds = 0.3f;
	constexpr float                        kArrivalStep = 12.0f;
	constexpr float                        kPlayerRadius = 20.0f;
	std::optional<float>                   arrivalYaw;  // heading to set once the teleport has run
	// The doorway the player came out of: the camera is let out again as they walk away from it.
	struct Arrival
	{
		RE::NiPoint3      center;
		RE::NiPoint3      inward;
		Clock::time_point at;
		RE::FormID        door = 0;  // the doorway came out of, kept open until the player is through
		bool              limitCamera = true;  // the camera was pulled in and is let out again
		float             cameraFloor = 0.0f;  // ... but never closer than this
		float             clear = 0.0f;  // depth at which the player no longer touches the door
		float             halfWidth = 0.0f, halfHeight = 0.0f;  // of the doorway
		std::optional<float> firstDepth;  // where the player stood in the first frame after it
		std::optional<Clock::time_point> released;  // when the doorway behind got its own camera stop
	};
	std::optional<Arrival> arrival;
	bool                   leftExterior = false;  // the trip in progress began outdoors
	RE::TESObjectCELL*     tripTo = nullptr;      // where the trip in progress goes (the door pair's cell)
	// Through a city gate: the cell of the gate walked through, which the view back will show.
	RE::TESObjectCELL*     gateSide = nullptr;
	// After a trip through a city gate, the cells of the worldspace left are purged (Update) once
	// the loads the trip set off are done, and only then is the view back attached. Purged and
	// attached in the frame of arrival, with references of the new space still loading on worker
	// threads (the trip doesn't wait for them, WaitForLoadsHook), the engine crashed now and then
	// (ID 15328 in a loader task, ID 35567 under RemoteCell::AttachOne: the save's change-form
	// list both go through, half rebuilt).
	std::optional<std::chrono::steady_clock::time_point> purgeDeadline;
	constexpr std::chrono::milliseconds                   kPurgeWaitMax{ 4000 };
	// The view back through a gate whose side was kept (no purge): a few frames after the arrival,
	// not in its frame, which is long already.
	constexpr float kGateSideHoldoff = 0.1f;

	// Whether the task pool (*ID 411121) has loads queued or running: what ID 75708 waits for
	// (its pending count, vfunc 0x80; its queue's, vfunc 0x18 of the object at +0xE0; and the
	// optional check at +0xF0).
	bool LoadsPending()
	{
		static REL::Relocation<std::byte**> pool{ REL::RelocationID(524542, 411121) };
		auto* taskPool = *pool;
		if (!taskPool) {
			return false;
		}
		using Count_t = std::int32_t (*)(void*);
		const auto Vfunc = [](void* a_object, std::size_t a_offset) { return reinterpret_cast<Count_t>((*reinterpret_cast<std::uintptr_t**>(a_object))[a_offset / 8]); };
		if (Vfunc(taskPool, 0x80)(taskPool) != 0) {
			return true;
		}
		if (auto* queue = *reinterpret_cast<void**>(taskPool + 0xE0); queue && Vfunc(queue, 0x18)(queue) != 0) {
			return true;
		}
		auto* extra = *reinterpret_cast<std::int32_t (**)()>(taskPool + 0xF0);
		return extra && extra() != 0;
	}
	std::recursive_mutex                   lock;

	double Ms(Clock::duration a_duration)
	{
		return std::chrono::duration<double, std::milli>(a_duration).count();
	}

	std::string OpenMenus()
	{
		auto*       ui = RE::UI::GetSingleton();
		std::string open;
		for (const std::string_view name : { RE::LoadingMenu::MENU_NAME, RE::FaderMenu::MENU_NAME, std::string_view("LoadWaitSpinner") }) {
			if (ui && ui->IsMenuOpen(name)) {
				open += std::format("{} ", name);
			}
		}
		return open;
	}

	void Note(const std::string& a_what)
	{
		const auto at = Ms(Clock::now() - trace.start);
		trace.events.push_back(std::format("{:7.1f} ms: {}", at, a_what));
		logger::info("travel: {:7.1f} ms: {}", at, a_what);
	}

	// The door the player came out of stands open behind them, like the one they walked into,
	// until they have stepped out of its way (CameraLimit): no collision (they are standing in its
	// doorway, the camera just behind them), not drawn.
	Portal::Doors::OpenState arrivalDoor;

	void SetArrivalDoorOpen(bool a_open)
	{
		if (a_open && arrival) {
			Portal::Doors::Open(RE::TESForm::LookupByID<RE::TESObjectREFR>(arrival->door), arrivalDoor, true);
		} else if (!a_open) {
			Portal::Doors::Close(arrivalDoor);
		}
	}

	// How far a door's collision reaches past its centre (a_center) towards a_inward, at a_height: a
	// ray from that side back through the door, to the first body of a thing (not a person, not the land). Not only
	// the door's own: a gate's thick arch may be a static of its own, and placed short of it the
	// player was pushed out of it just the same.
	std::optional<float> CollisionReach(RE::TESObjectREFR* a_door, const RE::NiPoint3& a_center, const RE::NiPoint3& a_inward, float a_height)
	{
		auto* cell = a_door ? a_door->GetParentCell() : nullptr;
		auto* world = cell ? cell->GetbhkWorld() : nullptr;
		if (!world) {
			return std::nullopt;
		}
		constexpr float kSpan = 80.0f;
		const float     scale = RE::bhkWorld::GetWorldScale();
		RE::NiPoint3    from = a_center + a_inward * kSpan;
		RE::NiPoint3    to = a_center - a_inward * kSpan;
		from.z = to.z = a_height;
		for (int i = 0; i < 8; ++i) {
			RE::bhkPickData pick;
			pick.rayInput.from = RE::hkVector4(from.x * scale, from.y * scale, from.z * scale, 0.0f);
			pick.rayInput.to = RE::hkVector4(to.x * scale, to.y * scale, to.z * scale, 0.0f);
			pick.rayInput.filterInfo.SetCollisionLayer(RE::COL_LAYER::kCharController);
			if (!world->PickObject(pick) || !pick.rayOutput.HasHit()) {
				return std::nullopt;
			}
			const auto hit = from + (to - from) * pick.rayOutput.hitFraction;
			auto*      ref = RE::TESHavokUtilities::FindCollidableRef(*pick.rayOutput.rootCollidable);
			if (ref && !ref->As<RE::Actor>()) {
				return (hit.x - a_center.x) * a_inward.x + (hit.y - a_center.y) * a_inward.y;
			}
			from = hit - a_inward;  // someone in the doorway, or the land rising there
			if ((from - to).Dot(a_inward) <= 0.0f) {
				return std::nullopt;
			}
		}
		return std::nullopt;
	}

	// The floor's height under a_place in a_cell, from a step above it to a_below under it.
	std::optional<float> FloorUnder(RE::TESObjectCELL* a_cell, const RE::NiPoint3& a_place, float a_below)
	{
		constexpr float kStep = 30.0f;
		const float     scale = RE::bhkWorld::GetWorldScale();
		RE::bhkPickData pick;
		pick.rayInput.from = RE::hkVector4(a_place.x * scale, a_place.y * scale, (a_place.z + kStep) * scale, 0.0f);
		pick.rayInput.to = RE::hkVector4(a_place.x * scale, a_place.y * scale, (a_place.z - a_below) * scale, 0.0f);
		pick.rayInput.filterInfo.SetCollisionLayer(RE::COL_LAYER::kCharController);
		if (!a_cell->GetbhkWorld()->PickObject(pick) || !pick.rayOutput.HasHit()) {
			return std::nullopt;
		}
		return a_place.z + kStep - (kStep + a_below) * pick.rayOutput.hitFraction;
	}

	// Queues the engine's own door teleport, without its fade and loading screen, and points it at
	// the place the player is walking to on the other side instead of the door's marker.
	void SendDelayedEvents(std::string_view a_why);

	// The sky kept live indoors. Going in, the sky lets go of its clouds' (and other objects')
	// textures; coming out, its first update loads them again from disk and uploads them (~20 ms of
	// the walk-out's frame: Sky::Update -> ... -> ReadFile, d3d11). Held here from walking in until the
	// first sky update outside, they are still loaded when asked for again.
	bool                                         holdSkyTextures = true;  // [Portals] bHoldSkyTextures
	std::vector<RE::NiPointer<RE::NiTexture>>    heldSkyTextures;

	void HoldSkyTextures()
	{
		heldSkyTextures.clear();
		auto* sky = RE::Sky::GetSingleton();
		if (!holdSkyTextures || !sky) {
			return;
		}
		std::unordered_set<RE::NiTexture*> seen;
		const auto hold = [&](RE::NiTexture* a_texture) {
			if (a_texture && seen.insert(a_texture).second) {
				heldSkyTextures.emplace_back(a_texture);
			}
		};
		const auto holdShape = [&](RE::BSGeometry* a_shape) {
			auto* property = a_shape ? a_shape->GetGeometryRuntimeData().shaderProperty.get() : nullptr;
			if (auto* skyShader = property ? netimmerse_cast<RE::BSSkyShaderProperty*>(property) : nullptr) {
				hold(skyShader->pBaseTexture);
				hold(skyShader->pBlendTexture);
			}
		};
		for (RE::NiAVObject* root : { static_cast<RE::NiAVObject*>(sky->root.get()), static_cast<RE::NiAVObject*>(sky->moonsRoot.get()) }) {
			if (root) {
				RE::BSVisit::TraverseScenegraphGeometries(root, [&](RE::BSGeometry* a_shape) {
					holdShape(a_shape);
					return RE::BSVisit::BSVisitControl::kContinue;
				});
			}
		}
		if (auto* clouds = sky->clouds) {
			for (std::uint32_t i = 0; i < RE::Clouds::kTotalLayers; ++i) {
				holdShape(clouds->clouds[i].get());
				hold(clouds->transTexture[i].get());
			}
		}
		// The weather's texture list (AE 1.6.1170): Sky::Update (ID 26229) -> ID 26246 + 0x20C hands
		// ID 26327 the current weather's list (weather + 0x8A0, its array at + 0x20). ID 26327 lets go
		// of the previous list's textures (each entry's + 0x40) and loads the new list's by name
		// (ID 106984: entry + 0x38 -> ID 105640). The list in use is kept in ID 414867. Indoors there
		// is no weather list, so the street's textures were freed going in and read from disk coming out.
		if (REL::Module::IsAE() && REL::Module::get().version() >= SKSE::RUNTIME_SSE_1_6_629) {
			REL::Relocation<std::uintptr_t*> activeList{ REL::ID(414867) };
			if (const auto list = *activeList.get()) {
				const auto data = *reinterpret_cast<std::uintptr_t**>(list + 0x8);
				const auto size = *reinterpret_cast<std::uint32_t*>(list + 0x18);
				for (std::uint32_t i = 0; data && i < size && i < 256; ++i) {
					if (data[i]) {
						hold(*reinterpret_cast<RE::NiTexture**>(data[i] + 0x40));
					}
				}
				Note(std::format("the weather's texture list has {} entries", size));
			}
		}
		Note(std::format("{} sky texture(s) held while indoors", heldSkyTextures.size()));
	}

	void LetGoOfSkyTextures(std::string_view a_why)
	{
		if (!heldSkyTextures.empty()) {
			logger::info("travel: {} sky texture(s) let go ({})", heldSkyTextures.size(), a_why);
			heldSkyTextures.clear();
		}
	}

	void Begin(const Portal::Manager::Active& a_portal, bool a_limitCamera)
	{
		// The last crossing's, if it was only a frame or two ago: told before this one's.
		SendDelayedEvents("before the next crossing");
		// The grid this space hands over or takes back is whole when the crossing looks at it.
		Portal::RemoteCell::AttachDeferredGrid(true);
		auto*                  player = RE::PlayerCharacter::GetSingleton();
		auto*                  door = RE::TESForm::LookupByID<RE::TESObjectREFR>(a_portal.sourceDoor);
		auto*                  base = door && door->GetBaseObject() ? door->GetBaseObject()->As<RE::TESObjectDOOR>() : nullptr;
		Portal::Doors::Mapping mapping;
		try {
			mapping = Portal::Doors::Compute(a_portal);
		} catch (const std::exception& e) {
			logger::warn("travel: door pair unusable: {}", e.what());
			return;
		}
		if (!base) {
			return;
		}
		trace = {};
		trace.running = true;
		trace.start = trace.lastFrame = Clock::now();
		trace.door = door->GetFormID();
		Perf::AddCount("crossing", 1.0);
		FrameHooks::CaptureEventFrames(L"crossing", 16);
		if (!profileFile.empty()) {
			Sampler::Start(profileFile, 1.5, profileAllThreads);
			profileFile.clear();
		} else if (!profileAllTo.empty() && !Sampler::Running()) {
			static int crossings = 0;
			const auto file = profileAllTo / std::format("crossing_{:02}.txt", ++crossings);
			Sampler::Start(file, kProfileAllSeconds);
			Note(std::format("sampling the main thread into {}", file.string()));
		}
		trace.fromCell = player->GetParentCell() ? player->GetParentCell()->GetFormID() : 0;
		Note(std::format("crossing door {:08X} from {} (menus: {})", trace.door, Probe::DescribeCell(player->GetParentCell()), OpenMenus()));

		// The cell goes back to the engine first: the teleport attaches it as the current cell.
		// Into, out of or within a building: the rooms kept behind the other doors of the space left
		// stay. Through a city gate they go, as before: the land behind the gate is a load of its own.
		// While the space walked into is still behind its door.
		Portal::ItemTravel::BeforeCrossing(a_portal, mapping);
		auto* leaving = player->GetParentCell();
		const bool keepRooms = leaving && a_portal.cell && (leaving->IsInteriorCell() || a_portal.cell->IsInteriorCell());
		Portal::Manager::ReleaseAll("player walked through the doorway", 3.0f, a_portal.cell != nullptr, keepRooms);

		*skipLoadScreen = true;
		// What activating a load door does for the player (TESObjectDOOR::HandleOpen, ID 17926):
		// start a fade to black whose callback then calls ID 17924, which queues the teleport
		// (PlayerCharacter::queuedTargetLoc, ID 40442). Doors flagged "automatic" skip the fade and
		// call ID 17924 directly; an open doorway has no reason to wait either.
		REL::Relocation<void (*)(RE::TESObjectDOOR*, RE::RefHandle*)> teleportThroughDoor{ REL::RelocationID(17523, 17924) };
		RE::RefHandle                                                handle = door->GetHandle().native_handle();
		auto&                                                        queued = player->GetPlayerRuntimeData().queuedTargetLoc;
		teleportThroughDoor(base, &handle);
		// Everything below overwrites the queued teleport and treats the next frame as the arrival.
		SEAMLESS_ASSERT(queued.isValid);

		// The queued teleport puts the player on the door's marker. Seamless: they come out where
		// they walked in, mapped through the door pair, facing the same way relative to the door.
		auto&      queuedPos = queued.location;
		auto&      queuedAngle = queued.angle;
		const auto marker = queuedPos;

		RE::NiPoint3 inwardInside = mapping.toLinked.rotate * mapping.inward;
		inwardInside.z = 0.0f;
		inwardInside.Unitize();
		// The engine's teleport is sent a little further in than the exact mapping, clear of the far
		// door's plane; it settles the player somewhere near that (ENGINE.md). They are put where
		// the mapping has them afterwards (settleMapped).
		mappedPlace = mapping.toLinked * player->GetPosition();
		queuedPos = *mappedPlace + (pendingExact ? RE::NiPoint3{} : inwardInside * kArrivalStep);
		if (!pendingExact) {
			// Carried through before reaching the door (in first person as soon as the camera reaches
			// the doorway's picture, PortalManager's Approach), the mapped position is still short
			// of the far door: inside the far building's wall. A little past its plane instead.
			constexpr float kPastFarDoor = 2.0f;
			const auto      farCenter = mapping.toLinked * mapping.sourceCenter;
			float           wanted = kPastFarDoor;
			// A city gate is thick, its collision reaching well past the plane: come out there, the
			// engine pushed the player out of it to whichever side was nearer, and put on the gate's
			// far side (in front of Whiterun's gate, walking out of the city) the next step carried
			// them through again. Past its collision instead, by about the player's radius.
			auto* here = player->GetParentCell();
			if (here && !here->IsInteriorCell() && a_portal.cell && !a_portal.cell->IsInteriorCell()) {
				if (const auto reach = CollisionReach(RE::TESForm::LookupByID<RE::TESObjectREFR>(a_portal.linkedDoor), farCenter, inwardInside, queuedPos.z + 60.0f)) {
					wanted = std::max(wanted, *reach + kPlayerRadius);
				}
			}
			const float past = (queuedPos.x - farCenter.x) * inwardInside.x + (queuedPos.y - farCenter.y) * inwardInside.y;
			if (past < wanted) {
				queuedPos += inwardInside * (wanted - past);
			}
		}
		// Height: walking into a merged doorway, the player is on the exterior's ground behind the
		// door (inside the building's shell), which needn't be level with the room's floor; arriving
		// 160 units up put them on Alvor's upper floor. Near the door the floor is the marker's.
		exactArrival.reset();
		if (!pendingExact) {
			queuedPos.z = std::clamp(queuedPos.z, marker.z - 16.0f, marker.z + 48.0f);
		} else if (a_portal.cell && !a_portal.cell->IsInteriorCell()) {
			// Walking out of a room into its merged copy: the place is inside the house's shell,
			// solid until the room is merged and the passage opened after the teleport. Sent there,
			// the engine looked for a free place for 1.2 s and put the player on the ground under
			// the house. They go to the door's marker, and are moved once the room is there.
			exactArrival = queuedPos + RE::NiPoint3{ 0.0f, 0.0f, 4.0f };
			queuedPos = marker;
		}
		auto* from = RE::PlayerCharacter::GetSingleton()->GetParentCell();
		leftExterior = from && !from->IsInteriorCell();
		if (leftExterior && a_portal.cell && a_portal.cell->IsInteriorCell()) {
			HoldSkyTextures();
		}
		tripTo = a_portal.cell;
		gateSide = leftExterior && tripTo && !tripTo->IsInteriorCell() && door->GetParentCell() && !door->GetParentCell()->IsInteriorCell() ?
		               door->GetParentCell() :
		               nullptr;
		arrival = Arrival{ mapping.toLinked * mapping.sourceCenter, inwardInside, Clock::now(), a_portal.linkedDoor, a_limitCamera, pendingCameraFloor,
			mapping.halfDepth + kPlayerRadius, mapping.halfWidth, mapping.halfHeight };
		// Not through a city gate: the place carried to is inside the far gate's thick collision,
		// which isn't a doorway's to open.
		settleMapped = !pendingExact && !(leftExterior && a_portal.cell && !a_portal.cell->IsInteriorCell());
		queuedAngle = { player->GetAngleX(), 0.0f, player->GetAngleZ() + mapping.yawDelta };
		arrivalYaw = queuedAngle.z;
		Note(std::format("teleport queued: ({:.0f},{:.0f},{:.0f}) yaw {:.1f} instead of marker ({:.0f},{:.0f},{:.0f})", queuedPos.x,
			queuedPos.y, queuedPos.z, RE::rad_to_deg(queuedAngle.z), marker.x, marker.y, marker.z));
	}

	bool seamlessTeleport = false;  // true while ID 40438 carries out a teleport we queued

	// ID 40438 + 0x927: after a door teleport it asks BGSSaveLoadManager (ID 35769) for the
	// "autosave on travel". Saving stalls the next frames, which in a doorway you just walk
	// through is a stutter; trips with a loading screen still save.
	struct TravelAutosaveHook
	{
		static void Thunk(void* a_manager, std::uint32_t a_flags)
		{
			if (seamlessTeleport) {
				Note("autosave for this trip skipped");
				return;
			}
			func(a_manager, a_flags);
		}
		static inline REL::Relocation<decltype(Thunk)> func;
	};

	// Diagnostics: each part of the stutter can be put back to compare (travel_options).
	bool skipLoadWait = true;
	bool keepStreet = true;  // see RemoteCell::keepGridOnEntry
	bool keepGate = true;    // see RemoteCell::keepGateSide
	bool moveLights = true;  // see RemoteCell::TakeStreetLights
	bool skipLoadScreenClose = true;

	// ID 40438 + 0x8B2: after a door teleport, waits until the task pool (*ID 411121, ID 75708)
	// has finished every queued load, i.e. the new space is complete before the loading screen
	// goes away. Going outside that was ~470 ms of a ~610 ms stall. Seamless, the remaining
	// references stream in over the next frames like they do while walking around outdoors.
	struct WaitForLoadsHook
	{
		static std::uint64_t Thunk(void* a_taskPool, std::uint32_t a_level)
		{
			if (seamlessTeleport && skipLoadWait) {
				Note("waiting for queued loads skipped");
				return 0;
			}
			return func(a_taskPool, a_level);
		}
		static inline REL::Relocation<decltype(Thunk)> func;
	};

	// The change into an exterior (ID 13317) sets the worldspace up anew when the game's grid isn't
	// set up yet (the first trip outdoors after loading a save made indoors), and then waits for
	// the task pool twice (+0x4A0, +0x4D5), until the whole grid around the player has loaded: the
	// first walk out took 1.2 to 1.4 s, a frozen frame. The cells around the door are attached
	// already (handed over from the doorway's view, RemoteCell::Release); the rest streams in over
	// the next frames, as in the trips after it.
	struct GridLoadWaitHook
	{
		static std::uint64_t Thunk(void* a_taskPool, std::uint32_t a_level)
		{
			if (seamlessTeleport && skipLoadWait && !Portal::RemoteCell::HandedOver().empty()) {
				Note("waiting for the outdoor grid to load skipped");
				return 0;
			}
			return func(a_taskPool, a_level);
		}
		static inline REL::Relocation<decltype(Thunk)> func;
	};

	// The change into an interior (TES::SetCurrentCell) waits for the task pool as well (+0x6CB,
	// +0x700). It used to find nothing queued: detaching the street's cells cancelled their loads.
	// With the street kept attached (RemoteCell::keepGridOnEntry) what is still streaming in out
	// there goes on, and the wait for it was 66 ms of walking into Belethor's. The room walked into
	// has been on screen behind its door: nothing of it is waited for.
	struct InteriorLoadWaitHook
	{
		static std::uint64_t Thunk(void* a_taskPool, std::uint32_t a_level)
		{
			if (seamlessTeleport && skipLoadWait && Portal::RemoteCell::keepGridOnEntry) {
				Note("waiting for the street's loads skipped");
				return 0;
			}
			return func(a_taskPool, a_level);
		}
		static inline REL::Relocation<decltype(Thunk)> func;
	};

	// Both changes of space end by waiting until every queued pathing request is done (ID 13317 +
	// 0x781, TES::SetCurrentCell + 0x7E5: ID 30451 on ID 400442, which sleeps until the pathing
	// thread has caught up, ID 91402). Usually nothing; with a market's people asking for paths,
	// 45 to 180 ms of walking out of Belethor's, four trips in eight. The requests are finished a
	// moment later as in any other frame; nothing a seamless trip changes makes them wrong (no
	// cell, and so no navmesh, is attached or detached by it).
	struct PathingWaitHook
	{
		static void Thunk(void* a_pathing)
		{
			if (seamlessTeleport && skipLoadWait) {
				Note("waiting for the pathing requests skipped");
				return;
			}
			func(a_pathing);
		}
		static inline REL::Relocation<decltype(Thunk)> func;
	};

	// ID 40438 + 0x952: closes the loading screen (ID 13363 with "show" false), which ends with
	// two Sleep(30) calls, 60 ms of every trip. With the loading screen never shown (ID 400337
	// makes the "show" call return straight away) there is nothing to close.
	struct CloseLoadScreenHook
	{
		static bool Thunk(bool a_show, void* a_arg2, bool a_arg3, bool a_arg4)
		{
			if (seamlessTeleport && skipLoadScreenClose && !a_show && !*loadScreenUp) {
				Note("closing the loading screen skipped");
				return false;
			}
			return func(a_show, a_arg2, a_arg3, a_arg4);
		}
		static inline REL::Relocation<decltype(Thunk)> func;
	};

	// TES::SetCurrentCell (ID 13316) + 0x273: when no loading screen is up it draws one more frame
	// (Main::Draw, ID 36555) of the space being left, in the middle of the transition: ~15 ms and
	// a frame nobody should see (the next one is already drawn from the other side).
	bool skipExtraFrame = true;

	// The lights of the space walked into are queued on arrival, and the world scene's light update
	// takes each in with a cull of the scene for the shapes it lights (~0.27 ms a light): Understone
	// Keep's ~150 were ~40 ms of the teleport's frame. For a few frames after a seamless trip the
	// update takes the nearest ones first, a few per frame, and the rest wait in the queue.
	// Our light scenes too: the space walked out of is attached again in the frame of arrival, and
	// taking in its lights (Riften's jail ~175, Understone Keep's ~150) was 20-35 ms of it. Only
	// after a trip, when that space is behind the player: a room shown at its door while the player
	// looks at it takes its lights in at once, or they came on one after another in the doorway.
	constexpr int     kLightsPerUpdate = 32;
	constexpr int     kSpreadFrames = 30;
	int               spreadFrames = 0;
	bool              spreadLights = true;
	std::atomic<int>  lightsHeld = 0;  // diagnostics: held back in the last update

	template <class F>
	void UpdateLightsSpread(RE::ShadowSceneNode* a_scene, void* a_arg, F&& a_update)
	{
		const bool world = a_scene == RE::BSShaderManager::State::GetSingleton().shadowSceneNode[0];
		if (!spreadLights || spreadFrames <= 0 || (!world && !Portal::LightScene::IsOurs(a_scene))) {
			a_update(a_scene, a_arg);
			return;
		}
		auto&                                   data = a_scene->GetRuntimeData();
		std::vector<RE::NiPointer<RE::BSLight>> held;
		std::unordered_set<const RE::BSLight*>  removing;
		{
			RE::BSSpinLockGuard locker(data.lightQueueLock);
			auto&               queue = data.lightQueueAdd;
			// A light queued whose NiLight the scene has active already is only walked for again
			// (ID 106335 + 0x10D), and the engine queues one for each light that changed scene with its
			// space (RemoteCell's hand-overs): ~4 ms of a crossing for pairs the same update makes
			// anyway, from the space's shapes as new geometry.
			{
				RE::BSTArray<RE::NiPointer<RE::BSLight>> fresh;
				for (auto& light : queue) {
					const auto same = [&](const auto& a_active) { return a_active && light && a_active->light == light->light; };
					if (const auto active = std::ranges::find_if(data.activeLights, same); active != data.activeLights.end()) {
						(*active)->dynamic = light->dynamic;  // what the update takes from the second one
					} else if (std::ranges::none_of(data.activeShadowLights, same)) {
						fresh.push_back(light);
					}
				}
				queue = std::move(fresh);
			}
			if (queue.size() > kLightsPerUpdate) {
				const auto at = RE::PlayerCharacter::GetSingleton()->GetPosition();
				// The arrival queues each light twice; the update takes in the first and, for the
				// second, walks the scene for the first's shapes again.
				std::vector<RE::NiPointer<RE::BSLight>> all;
				std::unordered_set<const RE::NiLight*>  queued;
				for (auto& light : queue) {
					if (!light || !light->light || queued.insert(light->light.get()).second) {
						all.push_back(light);
					}
				}
				const auto distance = [&](const RE::NiPointer<RE::BSLight>& a_light) {
					return a_light && a_light->light ? a_light->light->world.translate.GetSquaredDistance(at) : 0.0f;
				};
				std::ranges::stable_sort(all, {}, distance);
				queue.clear();
				for (std::size_t i = 0; i < all.size(); ++i) {
					if (i < kLightsPerUpdate) {
						queue.push_back(all[i]);
					} else {
						held.push_back(all[i]);
					}
				}
			}
			for (auto& light : data.lightQueueRemove) {
				removing.insert(light.get());
			}
		}
		lightsHeld = static_cast<int>(held.size());
		a_update(a_scene, a_arg);
		if (!held.empty()) {
			RE::BSSpinLockGuard locker(data.lightQueueLock);
			for (auto& light : held) {
				// Removed meanwhile (the space left again): not taken in later.
				if (!removing.contains(light.get())) {
					data.lightQueueAdd.push_back(light);
				}
			}
		}
	}

	// In the teleport (ID 40744): the arrival's lights.
	struct TeleportLightsHook
	{
		static void Thunk(RE::ShadowSceneNode* a_scene, void* a_arg)
		{
			if (seamlessTeleport) {
				spreadFrames = kSpreadFrames;
			}
			UpdateLightsSpread(a_scene, a_arg, [](RE::ShadowSceneNode* a_s, void* a_a) { func(a_s, a_a); });
			if (lightsHeld > 0) {
				Note(std::format("{} light(s) left queued for the next frames", lightsHeld.load()));
			}
		}
		static inline REL::Relocation<decltype(Thunk)> func;
	};

	// Every frame (ID 106337, for each registered light scene).
	struct FrameLightsHook
	{
		static void Thunk(RE::ShadowSceneNode* a_scene, void* a_arg)
		{
			const bool        world = a_scene == RE::BSShaderManager::State::GetSingleton().shadowSceneNode[0];
			const Perf::Scope scope(world ? "lights: world" : "lights: other");
			if (world) {
				Portal::RemoteCell::RefreshStreetLights();
			}
			UpdateLightsSpread(a_scene, a_arg, [](RE::ShadowSceneNode* a_s, void* a_a) { func(a_s, a_a); });
			if (world && spreadFrames > 0) {
				--spreadFrames;
			}
		}
		static inline REL::Relocation<decltype(Thunk)> func;
	};

	struct ExtraFrameHook
	{
		static void Thunk(void* a_main)
		{
			if (seamlessTeleport && skipExtraFrame) {
				Note("extra frame inside SetCurrentCell skipped");
				return;
			}
			func(a_main);
		}
		static inline REL::Relocation<decltype(Thunk)> func;
	};

	// Hair and cloth simulated by SMP (hdtSMP64 / FSMP) keep their last positions for a few frames
	// after a teleport, drawn stretched from the old place to the new one. SMP resets its
	// simulation when the loading screen closes, which a seamless trip never shows; it is told
	// the same way, with the menu events alone.
	//
	// Only SMP's own listeners hear them: sent to all, other mods did their loading-screen work on
	// every trip (FasterTextures, seen in the exit's teleport frame).
	void ResetClothPhysics()
	{
		static const auto smp = []() -> std::pair<std::uintptr_t, std::uintptr_t> {
			auto* module = ::GetModuleHandleW(L"hdtsmp64.dll");
			if (!module) {
				return {};
			}
			const auto  base = reinterpret_cast<std::uintptr_t>(module);
			const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
			const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
			return { base, base + nt->OptionalHeader.SizeOfImage };
		}();
		auto* ui = RE::UI::GetSingleton();
		auto* source = ui ? ui->GetEventSource<RE::MenuOpenCloseEvent>() : nullptr;
		if (!source || !smp.first) {
			return;
		}
		const RE::MenuOpenCloseEvent opened{ RE::LoadingMenu::MENU_NAME, true };
		const RE::MenuOpenCloseEvent closed{ RE::LoadingMenu::MENU_NAME, false };
		RE::BSSpinLockGuard          locker(source->lock);
		for (auto* sink : source->sinks) {
			const auto vtable = sink ? *reinterpret_cast<const std::uintptr_t*>(sink) : 0;
			if (vtable >= smp.first && vtable < smp.second) {
				sink->ProcessEvent(&opened, source);
				sink->ProcessEvent(&closed, source);
			}
		}
	}

	// Main::Update (ID 36564) processes the player's queued teleport as its first step
	// (+0x6E: ID 40438).
	std::atomic<bool> arrivalFrame = false;  // the next frame drawn is the first in the new space

	struct ProcessTeleportHook
	{
		static void Thunk(RE::PlayerCharacter* a_player)
		{
			std::scoped_lock guard(lock);
			const auto before = Clock::now();
			seamlessTeleport = arrivalYaw.has_value();
			// The teleport resets the third-person camera to the player's head, from where it eases
			// back out over the next frames (unseen behind a loading screen). Its distance and
			// offsets are carried over instead.
			struct CameraPose
			{
				RE::NiPoint3 expected, actual;
				float        target, current, pitch;
				float        yawTarget, yawCurrent;
			};
			std::optional<CameraPose> cameraPose;
			auto*                     camera = RE::PlayerCamera::GetSingleton();
			// On a horse or a dragon too: their camera states are third-person states.
			auto*                     thirdPerson = Portal::CameraLimit::InThirdPerson() ? static_cast<RE::ThirdPersonState*>(camera->currentState.get()) : nullptr;
			if (seamlessTeleport && thirdPerson) {
				cameraPose = CameraPose{ thirdPerson->posOffsetExpected, thirdPerson->posOffsetActual, thirdPerson->targetZoomOffset, thirdPerson->currentZoomOffset,
					thirdPerson->pitchZoomOffset, thirdPerson->targetYaw, thirdPerson->currentYaw };
			}
			const auto  cameraOffset = camera->cameraRoot->world.translate - a_player->GetPosition();
			const float yawBefore = a_player->GetAngleZ();
			bool        gateKept = false;
			{
				const Perf::Scope scope(seamlessTeleport ? "teleport" : "teleport step");
				auto* from = a_player->GetParentCell();
				// Into a building only: set for a trip through a city gate as well, the city's lights were
				// handed to the other worldspace's scene.
				Portal::RemoteCell::keepGridOnEntry = seamlessTeleport && keepStreet && Portal::RemoteCell::handOverStreet && from && !from->IsInteriorCell() &&
				                                      tripTo && tripTo->IsInteriorCell();
				Portal::RemoteCell::keepGateSide = seamlessTeleport && keepGate && Portal::RemoteCell::gateHooks && Portal::RemoteCell::handOverStreet ? gateSide : nullptr;
				if (Portal::RemoteCell::keepGridOnEntry && moveLights) {
					Portal::RemoteCell::TakeStreetLights();
				} else if (Portal::RemoteCell::keepGateSide) {
					Portal::RemoteCell::TakeGateSideLights();
				}
				Portal::RemoteCell::keepInteriorOnExit = seamlessTeleport && Portal::RemoteCell::keepInterior && from && from->IsInteriorCell();
				Portal::RemoteCell::deferGridEdge = seamlessTeleport && from && from->IsInteriorCell();
				func(a_player);
				Portal::RemoteCell::deferGridEdge = false;
				gateKept = Portal::RemoteCell::keepGateSide && Portal::RemoteCell::GridKept();
				Portal::RemoteCell::keepGridOnEntry = false;
				Portal::RemoteCell::keepGateSide = nullptr;
				Portal::RemoteCell::keepInteriorOnExit = false;
				Portal::RemoteCell::ReturnHandedRoom();
				// The gate's side kept takes its lights along to the view back (RemoteCell::AttachOne).
				if (seamlessTeleport && !gateKept && a_player->GetParentCell() && !a_player->GetParentCell()->IsInteriorCell()) {
					Portal::RemoteCell::GiveStreetLights();
				}
			}
			if (std::exchange(seamlessTeleport, false)) {
				::Render::Backend::SpaceChanged();
				// The engine only resets the flag after its own short teleports. Ours is done now;
				// left set until the trace ended (3 s), a save loaded or a fast travel in that time
				// went without a loading screen.
				*skipLoadScreen = false;
			}
			if (cameraPose && arrivalYaw && !(arrival && arrival->limitCamera)) {
				// The offset turns with the player (heading: forward = (sin, cos)).
				const float turn = *arrivalYaw - yawBefore;
				const float c = std::cos(turn), sn = std::sin(turn);
				Portal::CameraLimit::Carry({ cameraOffset.x * c + cameraOffset.y * sn, -cameraOffset.x * sn + cameraOffset.y * c, cameraOffset.z }, 0.6f);
			}
			if (cameraPose && camera->currentState.get() == thirdPerson) {
				thirdPerson->posOffsetExpected = cameraPose->expected;
				thirdPerson->posOffsetActual = cameraPose->actual;
				thirdPerson->targetZoomOffset = cameraPose->target;
				thirdPerson->currentZoomOffset = cameraPose->current;
				thirdPerson->pitchZoomOffset = cameraPose->pitch;
			}
			if (arrivalYaw) {
				Note(std::format("teleport step took {:.1f} ms", Ms(Clock::now() - before)));
				// ID 40744 doesn't keep the angles we queued (it faces the player along the marker);
				// set them now, then let the camera catch up before this frame is drawn instead of
				// showing one frame from where it was left.
				a_player->SetAngle({ a_player->GetAngleX(), 0.0f, *arrivalYaw });
				// The third-person camera eases its own heading towards the player's (currentYaw
				// follows targetYaw). Turned with the player by the trip, the camera started up to
				// 20 degrees behind and swung round over the first frames in the new space: the
				// view jerked right after walking through. Its headings turn with the player too.
				if (cameraPose && camera->currentState.get() == thirdPerson) {
					const float turn = *arrivalYaw - yawBefore;
					thirdPerson->targetYaw = cameraPose->yawTarget + turn;
					thirdPerson->currentYaw = cameraPose->yawCurrent + turn;
				}
				Note(std::format("heading set to {:.1f}, now {:.1f}", RE::rad_to_deg(*arrivalYaw), RE::rad_to_deg(a_player->GetAngleZ())));
				const Perf::Scope arrivalScope("arrival");
				arrivalYaw.reset();
				// Before the space just left is attached below, which forgets them.
				Portal::RemoteCell::HangHandedPersistent();
				// The space just left is attached (and merged, with the doorway passable) before the
				// camera is placed: otherwise the camera, behind the player in that doorway, collides
				// with the building's shell and starts at the player's head for two frames.
				Portal::Manager::EndHoldoff();
				if (auto* cell = a_player->GetParentCell(); cell && !cell->IsInteriorCell()) {
					if (leftExterior && gateKept) {
						// The nine cells round the gate walked through stayed attached as they were
						// (RemoteCell::keepGateSide): the view back takes them in a few frames.
						Note("the cells round the gate left kept attached for the view back");
						Portal::Manager::EndHoldoff(kGateSideHoldoff);
					} else if (leftExterior) {
						// Through a city gate, from one worldspace into another: the engine takes the
						// cells of the worldspace just left half apart (their land's 3D and most
						// buildings are gone, the small things stay), and attached again like that
						// the view back through the gate was a town of floating barrels. Purged from
						// the cell buffer (the console's "pcb"), they load again in full: once the trip's
						// loads are done (Update), and the view back isn't attached before. The player
						// was held in the gate for ~4 s walking back.
						purgeDeadline = Clock::now() + kPurgeWaitMax;
						Portal::Manager::EndHoldoff(std::chrono::duration<float>(kPurgeWaitMax).count() + 1.0f);
					} else {
						Portal::Manager::Update(0.0f);
						if (exactArrival) {
							a_player->SetPosition(*exactArrival, true);
							// The camera (below) is placed from the player's head; left where the
							// marker put it until the frame's scene update, the frame of walking out
							// into a room was drawn from the door outside: a frame of bright street.
							a_player->Update3DPosition(true);
							for (const bool firstPerson : { false, true }) {
								if (auto* root = a_player->Get3D(firstPerson)) {
									RE::NiUpdateData update;
									root->Update(update);
								}
							}
							Note(std::format("moved into the merged room at ({:.0f},{:.0f},{:.0f})", exactArrival->x, exactArrival->y, exactArrival->z));
							exactArrival.reset();
							Portal::Manager::Update(0.0f);  // in the room now: its house's passage opened
						}
					}
				} else if (cell && !leftExterior && Portal::Manager::MergeInteriors()) {
					// From one interior into another, the room just left is merged back in now (a few
					// ms: it is still loaded): looking back, the doorway is open on it in the first
					// frame, and the image space is blended across the doorway from that frame on
					// (without the room there, the first frame took this room's alone).
					Portal::Manager::Update(0.0f);
				}
				// The teleport lifts the player onto the far door's threshold and pushes them out of
				// its collision, or sets them down 12 units further in (kArrivalStep): the body jumped
				// in the frame of arrival, seen in third person (out of the Hall of the Elements ~18
				// units forward, 7 aside, 10 up). They are put where they walked to. In the doorway that
				// is short of the far door, behind its plane: the door and what closes the doorway
				// behind it are out of the way first, and their height is held there
				// (Manager::ArrivedThrough). Further in (a merged room is walked into before the trip)
				// they stand on the floor under that place, or where the teleport set them down: it
				// leaves them 10 above a floor they were sent onto exactly, to drop in the next frames.
				if (std::exchange(settleMapped, false)) {
					SetArrivalDoorOpen(true);
					auto        place = *mappedPlace;
					const float depth = (place.x - arrival->center.x) * arrival->inward.x + (place.y - arrival->center.y) * arrival->inward.y;
					if (depth >= arrival->clear) {
						place.z = FloorUnder(a_player->GetParentCell(), place, 64.0f).value_or(a_player->GetPositionZ());
					}
					a_player->SetPosition(place, true);
					Portal::Manager::ArrivedThrough(arrival->door, arrival->center, -arrival->inward, arrival->halfWidth, arrival->halfHeight);
					Note(std::format("put where walked to: ({:.0f},{:.0f},{:.0f}), {:.1f} past the door", place.x, place.y, place.z, depth));
				}
				// The player's 3D at the place of arrival before the camera is placed from its head: left
				// where the teleport put it until the frame's scene update, the first frame in the new
				// space was drawn from behind the player's head, their hair in the picture.
				a_player->Update3DPosition(true);
				for (const bool firstPerson : { false, true }) {
					if (auto* root = a_player->Get3D(firstPerson)) {
						RE::NiUpdateData update;
						root->Update(update);
					}
				}
				// The sky (the sun's and the ambient light's colours) is updated at the start of a
				// frame, before the crossing: the first frame in the new space was lit with the old
				// one's. Into a room from the street, the room was lit by the outdoor sun for a frame.
				{
					static REL::Relocation<void (*)(RE::Sky*, float)> updateSky{ REL::RelocationID(25682, 26229) };
					if (auto* sky = RE::Sky::GetSingleton()) {
						const auto skyStart = Clock::now();
						updateSky(sky, 0.0f);
						Note(std::format("sky update took {:.1f} ms ({} sky texture(s) held)", Ms(Clock::now() - skyStart), heldSkyTextures.size()));
						if (auto* here = a_player->GetParentCell(); here && !here->IsInteriorCell()) {
							LetGoOfSkyTextures("outside again, the sky has its own");
						}
						auto* scene = RE::BSShaderManager::State::GetSingleton().shadowSceneNode[0];
						auto* sun = scene && scene->GetRuntimeData().sunLight ? scene->GetRuntimeData().sunLight->light.get() : nullptr;
						if (sun) {
							const auto& diffuse = sun->GetLightRuntimeData().diffuse;
							Note(std::format("sky updated: sun ({:.2f},{:.2f},{:.2f})", diffuse.red, diffuse.green, diffuse.blue));
						}
					}
				}
				// Where the player comes out elsewhere than the trip carries them to (in height onto
				// the floor of a merged room; through a city gate wherever the teleport settles them,
				// ID 40744 + 0xD8, + 0x4F0), the camera starts where the carried place puts it and
				// catches up. Through a city gate only in height: the place carried to is inside the
				// far gate, the camera would look at its planks.
				if (mappedPlace) {
					auto jump = *mappedPlace - a_player->GetPosition();
					mappedPlace.reset();
					auto* here = a_player->GetParentCell();
					if (leftExterior && here && !here->IsInteriorCell()) {
						jump.x = jump.y = 0.0f;
					}
					Portal::CameraLimit::Ease(jump, kCameraEaseSeconds);
					Note(std::format("camera eased in from ({:.0f},{:.0f},{:.0f})", jump.x, jump.y, jump.z));
				}
				const auto cameraStart = Clock::now();
				RE::PlayerCamera::GetSingleton()->Update();
				// The image space follows the camera; set before the camera had moved (by the
				// Manager::Update above, from the door outside), a room walked out into was drawn for
				// one frame with the outdoors' and flashed white.
				Portal::Manager::UpdateImageSpace();
				Note(std::format("image space blended: {}", Portal::Manager::ToneBlendOn()));
				// Taking the space over, the engine fades its references in (behind a loading screen,
				// unseen): the room or street the player had been looking into faded out and in again.
				Portal::NpcTravel::ShowAtOnce(a_player->GetParentCell(), 2.0f);
				// A walk the bridge is steering would turn the player back towards its old goal.
				FrameHooks::StopWalk("travelled through a door");
				SetArrivalDoorOpen(true);
				// Indoors the view back out isn't needed in the frame of arrival (the camera faces
				// into the room), and attaching the street costs ~15 ms on top of the engine's own
				// ~35 ms for the change of space: a few frames later the two don't add up to one
				// long frame. Unless the street is merged into the room: the street's houses stand
				// around the room then and shade it, and the frames before were lit without them.
				// (Through a city gate the view back waits for the purge, Update.)
				if (!purgeDeadline) {
					auto* cell = a_player->GetParentCell();
					Portal::Manager::EndHoldoff(cell && cell->IsInteriorCell() && !Portal::Manager::MergeEnabled() ? 0.15f : 0.0f);
				}
				ResetClothPhysics();
				Portal::ItemTravel::AfterCrossing();
				arrivalFrame = true;
				Note(std::format("camera updated ({:.1f} ms)", Ms(Clock::now() - cameraStart)));
			}
		}
		static inline REL::Relocation<decltype(Thunk)> func;
	};
	// Main::Update (ID 36564), the call returning to +0xAC4 (SE: the call at +0x5E8): the wait for
	// the frame's jobs (ID 35409), after the frame has been drawn. A crossing is carried out here, at the very end of the frame it was detected in,
	// rather than at the start of the next one: everything the engine updates once per frame for
	// the space the player is in (sky and ambient, image space, cloth physics, the camera) then
	// runs for the new space before its first frame is drawn. Done at the start of a frame, that
	// first frame was drawn with the old space's lighting.
	// The doorway come out of means nothing in a world the game has since replaced (a save loaded,
	// fast travel, a door taken with its loading screen): measured against it there, the camera was
	// held at the player's head, their body hidden, wherever they stood on the far side of its plane.
	void ForgetArrival()
	{
		std::scoped_lock guard(lock);
		Portal::RemoteCell::ForgetDeferredGrid();
		SetArrivalDoorOpen(false);
		arrival.reset();
		pending.reset();
		pendingSet = false;
		exactArrival.reset();
		mappedPlace.reset();
		settleMapped = false;
	}

	// ---- the player's cell and location change, told late (docs/future/LIVE-SPACES.md) ----------
	// PlayerCharacter::SetParentCell (ID 40466, the player's TESObjectREFR vfunc 0x98, called by
	// ID 19411 + 0x251 in the teleport) sets the player's cell and location and tells every listener:
	// + 0x75 and + 0xC1 send the BGSActorCellEvent "left" and "entered" (ID 41034, the player's event
	// source at + 0x2D8; DynDOLOD and other plugins), + 0x154 the TESActorLocationChangeEvent (ID
	// 20039, ScriptEventSourceHolder + 0x108; scripts, Light Placer). Read off AE 1.6.1170. In a
	// seamless crossing the sends are held and made iDelayCellEvents frames later, in order: what the
	// listeners do then is not in the crossing's frame. The player's cell and location are set at once
	// as before; only the telling waits.
	int delayCellEventFrames = 2;  // [Portals] iDelayCellEvents; 0: told in the crossing's frame
	struct CellEvent
	{
		std::uint32_t actor;  // RefHandle
		RE::FormID    cell;
		std::uint32_t flags;  // 1: left, 0: entered
	};
	static_assert(sizeof(CellEvent) == 12);
	struct LocationEvent
	{
		RE::TESObjectREFR* actor;
		RE::BGSLocation*   oldLocation;
		RE::BGSLocation*   newLocation;
	};
	struct DelayedEvent
	{
		void*                             source;
		std::optional<CellEvent>          cell;
		RE::NiPointer<RE::TESObjectREFR>  actor;  // of a location event, held meanwhile
		RE::BGSLocation*                  oldLocation = nullptr;
		RE::BGSLocation*                  newLocation = nullptr;
	};
	std::vector<DelayedEvent> delayedEvents;
	int                       delayedFor = 0;  // frames left
	bool                      tellingCrossingEvents = false;
	bool                      lastGoodSpotFix = false;  // the sites below were found as read

	// The player's "last good spot" (AE 1.6.1170): ID 40470 saves the player's position (+0x480) and
	// cell or worldspace (+0x990). At its end, the player's SetParentCell (ID 40466 + 0x440) sets bit
	// 0x10 of +0xBE2 when the new cell's worldspace isn't that saved one, and the next
	// PlayerCharacter::Update (ID 40447 + 0x6F6) then teleports the player back to the saved spot
	// (ID 40469). With the cell events sent in the crossing's frame, the saved spot is up to date by
	// then; with them delayed it is still the room walked out of, so the player was sent back inside.
	// Our crossing is a real move through a door, so: save the new spot, drop the flag.
	void SettleLastGoodSpot()
	{
		if (!lastGoodSpotFix) {
			return;
		}
		auto* const player = RE::PlayerCharacter::GetSingleton();
		auto&       flags = *reinterpret_cast<std::uint8_t*>(reinterpret_cast<std::uintptr_t>(player) + 0xBE2);
		const auto  saved = *reinterpret_cast<RE::TESForm**>(reinterpret_cast<std::uintptr_t>(player) + 0x990);
		const bool  flagged = (flags & 0x10) != 0;
		flags &= ~std::uint8_t{ 0x10 };
		using Save_t = void(RE::PlayerCharacter*);
		REL::Relocation<Save_t> save{ REL::ID(40470) };
		save(player);
		const auto now = *reinterpret_cast<RE::TESForm**>(reinterpret_cast<std::uintptr_t>(player) + 0x990);
		logger::info("travel: last good spot {:08X} -> {:08X}{}", saved ? saved->GetFormID() : 0, now ? now->GetFormID() : 0,
			flagged ? " (the engine had flagged a teleport back; dropped)" : "");
	}

	struct CellEventHook
	{
		static void Thunk(void* a_source, CellEvent* a_event)
		{
			if (seamlessTeleport && delayCellEventFrames > 0) {
				delayedEvents.push_back({ a_source, *a_event });
				delayedFor = delayCellEventFrames;
				return;
			}
			func(a_source, a_event);
		}
		static inline REL::Relocation<decltype(Thunk)> func;
	};

	struct LocationEventHook
	{
		static void Thunk(void* a_source, LocationEvent* a_event)
		{
			if (seamlessTeleport && delayCellEventFrames > 0) {
				delayedEvents.push_back({ a_source, std::nullopt, RE::NiPointer<RE::TESObjectREFR>(a_event->actor), a_event->oldLocation, a_event->newLocation });
				delayedFor = delayCellEventFrames;
				return;
			}
			func(a_source, a_event);
		}
		static inline REL::Relocation<decltype(Thunk)> func;
	};

	// ---- DIAGNOSTIC (crossing branch): who queues a teleport after a seamless crossing ----------
	// For kWatchSeconds after a crossing, a hardware data breakpoint (DR0) on the main thread watches
	// the player's queued-teleport valid flag; every write is logged with the writer's stack
	// (module+offset, resolved offline with tools/crossing_report.py's ID table).
	constexpr float kWatchSeconds = 3.0f;
	bool            watchTeleports = false;  // [Portals] bWatchTeleport
	std::atomic<std::uintptr_t> watchedAddress = 0;
	DWORD                       mainThreadId = 0;
	std::optional<Clock::time_point> watchUntil;
	PVOID                       watchHandler = nullptr;

	std::string DescribeAddress(std::uintptr_t a_address)
	{
		HMODULE module = nullptr;
		if (!::GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCWSTR>(a_address), &module)) {
			return std::format("?+{:X}", a_address);
		}
		wchar_t path[MAX_PATH]{};
		::GetModuleFileNameW(module, path, MAX_PATH);
		return std::format("{}+{:X}", std::filesystem::path(path).stem().string(), a_address - reinterpret_cast<std::uintptr_t>(module));
	}

	LONG CALLBACK WatchHandler(EXCEPTION_POINTERS* a_info)
	{
		if (a_info->ExceptionRecord->ExceptionCode != EXCEPTION_SINGLE_STEP || !(a_info->ContextRecord->Dr6 & 1) || !watchedAddress) {
			return EXCEPTION_CONTINUE_SEARCH;
		}
		a_info->ContextRecord->Dr6 = 0;
		void*      frames[24]{};
		const auto count = ::RtlCaptureStackBackTrace(0, static_cast<DWORD>(std::size(frames)), frames, nullptr);
		std::string stack = DescribeAddress(reinterpret_cast<std::uintptr_t>(a_info->ExceptionRecord->ExceptionAddress));
		for (USHORT i = 0; i < count; ++i) {
			stack += "," + DescribeAddress(reinterpret_cast<std::uintptr_t>(frames[i]));
		}
		logger::info("travel: WATCH queued teleport flag set to {} by {}", *reinterpret_cast<const std::uint8_t*>(watchedAddress.load()), stack);
		return EXCEPTION_CONTINUE_EXECUTION;
	}

	// From the main thread: a helper thread suspends it, sets or clears DR0, resumes it.
	void SetWatch(bool a_on)
	{
		if (!mainThreadId) {
			return;
		}
		if (!watchHandler) {
			watchHandler = ::AddVectoredExceptionHandler(1, WatchHandler);
		}
		auto* player = RE::PlayerCharacter::GetSingleton();
		watchedAddress = a_on ? reinterpret_cast<std::uintptr_t>(&player->GetPlayerRuntimeData().queuedTargetLoc.isValid) : 0;
		const auto address = watchedAddress.load();
		std::thread([address, a_on] {
			HANDLE thread = ::OpenThread(THREAD_GET_CONTEXT | THREAD_SET_CONTEXT | THREAD_SUSPEND_RESUME, FALSE, mainThreadId);
			if (!thread) {
				return;
			}
			::SuspendThread(thread);
			CONTEXT context{};
			context.ContextFlags = CONTEXT_DEBUG_REGISTERS;
			::GetThreadContext(thread, &context);
			context.Dr0 = a_on ? address : 0;
			// L0 enable, R/W0 = 01 (write), LEN0 = 00 (1 byte).
			context.Dr7 = a_on ? ((context.Dr7 & ~0xF0003ull) | 0x1 | (0x1ull << 16)) : (context.Dr7 & ~0xF0003ull);
			context.Dr6 = 0;
			::SetThreadContext(thread, &context);
			::ResumeThread(thread);
			::CloseHandle(thread);
		}).join();
	}

	// Main thread: the held sends made, in the order they were held.
	void SendDelayedEvents(std::string_view a_why)
	{
		if (delayedEvents.empty()) {
			return;
		}
		auto       events = std::move(delayedEvents);
		delayedEvents.clear();
		delayedFor = 0;
		const auto start = Clock::now();
		tellingCrossingEvents = true;
		for (auto& event : events) {
			if (event.cell) {
				CellEventHook::func(event.source, &*event.cell);
			} else {
				LocationEvent location{ event.actor.get(), event.oldLocation, event.newLocation };
				LocationEventHook::func(event.source, &location);
			}
		}
		tellingCrossingEvents = false;
		logger::info("travel: {} cell/location event(s) told {}: {:.1f} ms", events.size(), a_why, Ms(Clock::now() - start));
	}

	void InstallDelayedEvents()
	{
		if (!REL::Module::IsAE() || REL::Module::get().version() < SKSE::RUNTIME_SSE_1_6_629) {
			logger::info("travel: cell events told in the crossing's frame (sites read on AE 1.6.1170 only)");
			return;
		}
		const auto callsTo = [](std::uintptr_t a_site, REL::ID a_callee) {
			const auto* code = reinterpret_cast<const std::uint8_t*>(a_site);
			return code[0] == 0xE8 && a_site + 5 + *reinterpret_cast<const std::int32_t*>(code + 1) == a_callee.address();
		};
		REL::Relocation<std::uintptr_t> left{ REL::ID(40466), 0x75 };
		REL::Relocation<std::uintptr_t> entered{ REL::ID(40466), 0xC1 };
		REL::Relocation<std::uintptr_t> location{ REL::ID(40466), 0x154 };
		if (!callsTo(left.address(), REL::ID(41034)) || !callsTo(entered.address(), REL::ID(41034)) || !callsTo(location.address(), REL::ID(20039))) {
			logger::warn("travel: cell events told in the crossing's frame: ID 40466 isn't the code read off 1.6.1170");
			return;
		}
		CellEventHook::func = SKSE::GetTrampoline().write_call<5>(left.address(), CellEventHook::Thunk);
		SKSE::GetTrampoline().write_call<5>(entered.address(), CellEventHook::Thunk);
		LocationEventHook::func = SKSE::GetTrampoline().write_call<5>(location.address(), LocationEventHook::Thunk);
		// or byte [rdi+0xBE2], 0x10 at 40466 + 0x440; ID 40470 starts push rdi / sub rsp,30h.
		static constexpr std::uint8_t flagSet[] = { 0x80, 0x8F, 0xE2, 0x0B, 0x00, 0x00, 0x10 };
		static constexpr std::uint8_t saveHead[] = { 0x40, 0x57, 0x48, 0x83, 0xEC, 0x30 };
		REL::Relocation<std::uintptr_t> flagSite{ REL::ID(40466), 0x440 };
		lastGoodSpotFix = std::memcmp(reinterpret_cast<const void*>(flagSite.address()), flagSet, sizeof(flagSet)) == 0 &&
		                  std::memcmp(reinterpret_cast<const void*>(REL::ID(40470).address()), saveHead, sizeof(saveHead)) == 0;
		if (!lastGoodSpotFix) {
			logger::warn("travel: the player's last good spot isn't the code read off 1.6.1170; delayed events may send the player back");
		}
		logger::info("travel: cell and location events of a seamless crossing told {} frame(s) late (iDelayCellEvents)", delayCellEventFrames);
	}

	// Every trip of the game's own shows its loading screen; a seamless one never does (skipLoadScreen).
	struct LoadingScreenSink : RE::BSTEventSink<RE::MenuOpenCloseEvent>
	{
		RE::BSEventNotifyControl ProcessEvent(const RE::MenuOpenCloseEvent* a_event, RE::BSTEventSource<RE::MenuOpenCloseEvent>*) override
		{
			if (a_event->opening && a_event->menuName == RE::LoadingMenu::MENU_NAME) {
				// Told first, while the world they are about is still there.
				SendDelayedEvents("before a loading screen");
				LetGoOfSkyTextures("a loading screen");
				ForgetArrival();
			}
			return RE::BSEventNotifyControl::kContinue;
		}
	};

	struct EndOfFrameHook
	{
		static void Thunk()
		{
			func();
			Portal::RemoteCell::StepAtEndOfFrame();
			std::unique_lock guard(lock);
			if (pending) {
				const auto portal = *pending;
				pending.reset();
				pendingSet = false;
				if (watchUntil) {
					SetWatch(false);  // not our own queueing
					watchUntil.reset();
				}
				auto*      from = RE::PlayerCharacter::GetSingleton()->GetParentCell();
				const auto kind = std::format("{} -> {}", from && from->IsInteriorCell() ? "interior" : "exterior",
					portal.cell && portal.cell->IsInteriorCell() ? "interior" : "exterior");
				const auto started = Clock::now();
				{
					const Perf::Scope scope("crossing begin");
					Begin(portal, pendingLimitsCamera);
				}
				const auto begun = Clock::now();
				guard.unlock();
				ProcessTeleportHook::Thunk(RE::PlayerCharacter::GetSingleton());
				if (!delayedEvents.empty()) {
					SettleLastGoodSpot();
				}
				// One line per crossing, also outside agent sessions: what the crossing's frame cost on top.
				logger::info("travel: crossing {} took {:.1f} ms (begin {:.1f}, teleport and arrival {:.1f})", kind, Ms(Clock::now() - started),
					Ms(begun - started), Ms(Clock::now() - begun));
				if (watchTeleports) {
					mainThreadId = ::GetCurrentThreadId();
					SetWatch(true);
					watchUntil = Clock::now() + std::chrono::milliseconds(static_cast<int>(kWatchSeconds * 1000));
					logger::info("travel: WATCH armed on the queued teleport flag for {:.0f} s", kWatchSeconds);
				}
			}
		}
		static inline REL::Relocation<decltype(Thunk)> func;
	};

}

namespace Portal::Travel
{
	void Install()
	{
		Portal::PlayerSpace::Install();
		{
			// Unlisted: the way back to the engine detaching (and, through a gate, purging) what is
			// left behind, should keeping it attached turn out to go wrong in someone's game.
			const auto ini = Paths::PluginDirectory() / "SeamlessSkyrim.ini";
			keepStreet = ::GetPrivateProfileIntW(L"Portals", L"bKeepStreetOnEntry", 1, ini.c_str()) != 0;
			keepGate = ::GetPrivateProfileIntW(L"Portals", L"bKeepGateSide", 1, ini.c_str()) != 0;
			Portal::RemoteCell::keepRoomLeft = ::GetPrivateProfileIntW(L"Portals", L"bKeepRoomLeft", 1, ini.c_str()) != 0;
			logger::info("travel: room walked out of into another interior {} (bKeepRoomLeft)", Portal::RemoteCell::keepRoomLeft ? "kept attached" : "detached and attached again");
			holdSkyTextures = ::GetPrivateProfileIntW(L"Portals", L"bHoldSkyTextures", 1, ini.c_str()) != 0;
			watchTeleports = ::GetPrivateProfileIntW(L"Portals", L"bWatchTeleport", 0, ini.c_str()) != 0;
			delayCellEventFrames = static_cast<int>(::GetPrivateProfileIntW(L"Portals", L"iDelayCellEvents", 2, ini.c_str()));
			if (delayCellEventFrames > 0) {
				InstallDelayedEvents();
			} else {
				logger::info("travel: cell events told in the crossing's frame (iDelayCellEvents=0)");
			}
		}
		// Diagnostics (crossing branch): also outside agent sessions, so crossings in ordinary play
		// on another machine are sampled too.
		{
			wchar_t folder[MAX_PATH]{};
			const auto ini = Paths::PluginDirectory() / "SeamlessSkyrim.ini";
			if (::GetPrivateProfileStringW(L"Portals", L"sProfileCrossingsTo", L"", folder, MAX_PATH, ini.c_str()) > 0) {
				profileAllTo = folder;
				std::error_code error;
				std::filesystem::create_directories(profileAllTo, error);
			}
		}
		// The engine's teleport (ID 40438) reads its queue at +0x650 and the valid flag at +0x692 (SE:
		// +0x640, +0x682, and so does AE before 1.6.629; AE before 1.7.99: +0x648, +0x68A);
		// CommonLib's layout must agree, or Begin writes elsewhere.
		auto* player = RE::PlayerCharacter::GetSingleton();
		SEAMLESS_ASSERT(reinterpret_cast<std::uintptr_t>(&player->GetPlayerRuntimeData().queuedTargetLoc.isValid) - reinterpret_cast<std::uintptr_t>(player) == Hooks::Offset<std::uintptr_t>(0x682, 0x682, 0x68A, 0x692));
		REL::Relocation<std::uintptr_t> site{ REL::RelocationID(35565, 36564), REL::Relocate(0x53, 0x6E) };
		Hooks::RequireCall(site.address(), REL::RelocationID(39366, 40438), "travel: teleport");
		ProcessTeleportHook::func = SKSE::GetTrampoline().write_call<5>(site.address(), ProcessTeleportHook::Thunk);
		static LoadingScreenSink loadingScreen;
		RE::UI::GetSingleton()->AddEventSink<RE::MenuOpenCloseEvent>(&loadingScreen);
		REL::Relocation<std::uintptr_t> autosave{ REL::RelocationID(39366, 40438), REL::Relocate(0x897, 0x927) };
		Hooks::RequireCall(autosave.address(), REL::RelocationID(34859, 35769), "travel: autosave");
		TravelAutosaveHook::func = SKSE::GetTrampoline().write_call<5>(autosave.address(), TravelAutosaveHook::Thunk);
		const REL::RelocationID         kWaitForLoads(73972, 75708);
		REL::Relocation<std::uintptr_t> waitForLoads{ REL::RelocationID(39366, 40438), REL::Relocate(0x822, 0x8B2) };
		REL::Relocation<std::uintptr_t> closeLoadScreen{ REL::RelocationID(39366, 40438), REL::Relocate(0x8C3, 0x952) };
		const auto                      requireCall = [](std::uintptr_t a_site, REL::RelocationID a_id) { Hooks::RequireCall(a_site, a_id, std::format("travel: call to ID {}", a_id.id())); };
		requireCall(waitForLoads.address(), kWaitForLoads);
		WaitForLoadsHook::func = SKSE::GetTrampoline().write_call<5>(waitForLoads.address(), WaitForLoadsHook::Thunk);
		{
			const REL::RelocationID         kWaitForPathing(29619, 30451);
			REL::Relocation<std::uintptr_t> inSite{ REL::RelocationID(13171, 13316), REL::Relocate(0x64F, 0x7E5) };
			requireCall(inSite.address(), kWaitForPathing);
			PathingWaitHook::func = SKSE::GetTrampoline().write_call<5>(inSite.address(), PathingWaitHook::Thunk);
			// On SE the walk out ends with a jump to it, not a call.
			REL::Relocation<std::uintptr_t> outSite{ REL::RelocationID(13172, 13317), REL::Relocate(0x5FF, 0x781) };
			if (REL::Module::IsAE()) {
				requireCall(outSite.address(), kWaitForPathing);
				PathingWaitHook::func = SKSE::GetTrampoline().write_call<5>(outSite.address(), PathingWaitHook::Thunk);
			} else {
				const auto* code = reinterpret_cast<const std::uint8_t*>(outSite.address());
				Hooks::Require(code[0] == 0xE9 && outSite.address() + 5 + *reinterpret_cast<const std::int32_t*>(code + 1) == kWaitForPathing.address(),
					std::format("travel: jump to ID {}", kWaitForPathing.id()));
				PathingWaitHook::func = SKSE::GetTrampoline().write_branch<5>(outSite.address(), PathingWaitHook::Thunk);
			}
		}
		for (const auto offset : REL::Relocate(std::array{ 0x544, 0x579 }, std::array{ 0x6CB, 0x700 })) {
			REL::Relocation<std::uintptr_t> interiorWait{ REL::RelocationID(13171, 13316), offset };
			requireCall(interiorWait.address(), kWaitForLoads);
			InteriorLoadWaitHook::func = SKSE::GetTrampoline().write_call<5>(interiorWait.address(), InteriorLoadWaitHook::Thunk);
		}
		for (const auto offset : REL::Relocate(std::array{ 0x402, 0x437 }, std::array{ 0x4A0, 0x4D5 })) {
			REL::Relocation<std::uintptr_t> gridWait{ REL::RelocationID(13172, 13317), offset };
			requireCall(gridWait.address(), kWaitForLoads);
			GridLoadWaitHook::func = SKSE::GetTrampoline().write_call<5>(gridWait.address(), GridLoadWaitHook::Thunk);
		}
		requireCall(closeLoadScreen.address(), REL::RelocationID(13214, 13363));
		CloseLoadScreenHook::func = SKSE::GetTrampoline().write_call<5>(closeLoadScreen.address(), CloseLoadScreenHook::Thunk);
		REL::Relocation<std::uintptr_t> endOfFrame{ REL::RelocationID(35565, 36564), Hooks::Offset(0x5E8, 0xAA8, 0xAAD, 0xABF) };
		requireCall(endOfFrame.address(), REL::RelocationID(34554, 35409));
		EndOfFrameHook::func = SKSE::GetTrampoline().write_call<5>(endOfFrame.address(), EndOfFrameHook::Thunk);
		const REL::RelocationID         kUpdateLights(99701, 106335);
		REL::Relocation<std::uintptr_t> teleportLights{ REL::RelocationID(39657, 40744), REL::Relocate(0x3DC, 0x3D2) };
		REL::Relocation<std::uintptr_t> frameLights{ REL::RelocationID(99703, 106337), REL::Relocate(0x2B, 0x2B) };
		requireCall(teleportLights.address(), kUpdateLights);
		requireCall(frameLights.address(), kUpdateLights);
		TeleportLightsHook::func = SKSE::GetTrampoline().write_call<5>(teleportLights.address(), TeleportLightsHook::Thunk);
		FrameLightsHook::func = SKSE::GetTrampoline().write_call<5>(frameLights.address(), FrameLightsHook::Thunk);
		REL::Relocation<std::uintptr_t> extraFrame{ REL::RelocationID(13171, 13316), REL::Relocate(0x24C, 0x273) };
		requireCall(extraFrame.address(), REL::RelocationID(35556, 36555));
		ExtraFrameHook::func = SKSE::GetTrampoline().write_call<5>(extraFrame.address(), ExtraFrameHook::Thunk);
	}

	bool ArrivalFramePending()
	{
		return arrivalFrame.load();
	}

	bool SeamlessCrossingInProgress()
	{
		return seamlessTeleport;
	}

	bool TellingCrossingEvents()
	{
		return tellingCrossingEvents;
	}

	bool CrossingPending()
	{
		return pendingSet.load();
	}

	bool ConsumeArrivalFrame()
	{
		return arrivalFrame.exchange(false);
	}

	RE::FormID ArrivalDoor()
	{
		std::scoped_lock guard(lock);
		return arrival ? arrival->door : 0;
	}

	json SetOptions(const json& a_options)
	{
		skipLoadWait = a_options.value("skipLoadWait", skipLoadWait);
		skipLoadScreenClose = a_options.value("skipLoadScreenClose", skipLoadScreenClose);
		skipExtraFrame = a_options.value("skipExtraFrame", skipExtraFrame);
		spreadLights = a_options.value("spreadLights", spreadLights);
		keepStreet = a_options.value("keepStreet", keepStreet);
		keepGate = a_options.value("keepGate", keepGate);
		Portal::RemoteCell::keepInterior = a_options.value("keepInterior", Portal::RemoteCell::keepInterior);
		Portal::moveBodies = a_options.value("moveBodies", Portal::moveBodies);
		Portal::skipAttached = a_options.value("skipAttached", Portal::skipAttached);
		moveLights = a_options.value("moveLights", moveLights);
		Portal::CullingProcess::SetFast(a_options.value("fastCulling", Portal::CullingProcess::Fast()));
		Portal::RemoteCell::deferGrid = a_options.value("deferGrid", Portal::RemoteCell::deferGrid);
		Portal::RemoteCell::moveLights = moveLights;
		return { { "skipLoadWait", skipLoadWait }, { "skipLoadScreenClose", skipLoadScreenClose }, { "skipExtraFrame", skipExtraFrame },
			{ "spreadLights", spreadLights }, { "keepStreet", keepStreet }, { "keepGate", keepGate }, { "moveLights", moveLights }, { "keepInterior", Portal::RemoteCell::keepInterior }, { "moveBodies", Portal::moveBodies },
			{ "skipAttached", Portal::skipAttached }, { "fastCulling", Portal::CullingProcess::Fast() }, { "deferGrid", Portal::RemoteCell::deferGrid } };
	}

	void ThroughDoorTo(RE::TESObjectREFR* a_door, const RE::NiPoint3& a_position, float a_yaw)
	{
		auto* base = a_door && a_door->GetBaseObject() ? a_door->GetBaseObject()->As<RE::TESObjectDOOR>() : nullptr;
		SEAMLESS_ASSERT(base);
		REL::Relocation<void (*)(RE::TESObjectDOOR*, RE::RefHandle*)> teleportThroughDoor{ REL::RelocationID(17523, 17924) };
		RE::RefHandle handle = a_door->GetHandle().native_handle();
		auto&         queued = RE::PlayerCharacter::GetSingleton()->GetPlayerRuntimeData().queuedTargetLoc;
		teleportThroughDoor(base, &handle);
		SEAMLESS_ASSERT(queued.isValid);
		queued.location = a_position;
		queued.angle = { 0.0f, 0.0f, a_yaw };
		logger::info("travel: after loading, through door {:08X} to ({:.0f},{:.0f},{:.0f})", a_door->GetFormID(), a_position.x, a_position.y, a_position.z);
	}

	void ThroughDoor(RE::TESObjectREFR* a_door)
	{
		auto* base = a_door->GetBaseObject()->As<RE::TESObjectDOOR>();
		SEAMLESS_ASSERT(base);
		REL::Relocation<void (*)(RE::TESObjectDOOR*, RE::RefHandle*)> teleportThroughDoor{ REL::RelocationID(17523, 17924) };
		RE::RefHandle handle = a_door->GetHandle().native_handle();
		teleportThroughDoor(base, &handle);
		SEAMLESS_ASSERT(RE::PlayerCharacter::GetSingleton()->GetPlayerRuntimeData().queuedTargetLoc.isValid);
	}

	void Request(const Manager::Active& a_portal, bool a_limitCamera, float a_cameraFloor, bool a_exact)
	{
		std::scoped_lock guard(lock);
		pending = a_portal;
		pendingSet = true;
		pendingLimitsCamera = a_limitCamera;
		pendingCameraFloor = a_cameraFloor;
		pendingExact = a_exact;
	}

	void Update()
	{
		Sampler::SetMainThread();
		std::scoped_lock guard(lock);
		if (watchUntil && Clock::now() >= *watchUntil) {
			SetWatch(false);
			watchUntil.reset();
			logger::info("travel: WATCH disarmed");
		}
		if (!delayedEvents.empty() && --delayedFor <= 0) {
			SendDelayedEvents(std::format("{} frame(s) after the crossing", delayCellEventFrames));
		}
		Portal::RemoteCell::AttachDeferredGrid(false);
		if (purgeDeadline && (!LoadsPending() || Clock::now() >= *purgeDeadline)) {
			const bool timedOut = Clock::now() >= *purgeDeadline;
			purgeDeadline.reset();
			RE::TES::GetSingleton()->PurgeBufferedCells();
			Portal::Manager::EndHoldoff();
			Note(std::format("cells of the worldspace left purged{}", timedOut ? " (loads still pending)" : ""));
		}
		if (!trace.running) {
			return;
		}
		const auto now = Clock::now();
		const auto frameMs = Ms(now - trace.lastFrame);
		trace.lastFrame = now;
		++trace.frames;
		trace.worstFrameMs = std::max(trace.worstFrameMs, frameMs);
		auto*      player = RE::PlayerCharacter::GetSingleton();
		auto*      cell = player->GetParentCell();
		const auto menus = OpenMenus();
		if (frameMs > 40.0 || *loadScreenUp || !menus.empty()) {
			Note(std::format("frame {} took {:.1f} ms, load screen flag {}, menus: {}", trace.frames, frameMs, *loadScreenUp, menus));
		}
		if (trace.arrivedMs < 0.0 && cell && cell->GetFormID() != trace.fromCell) {
			trace.arrivedMs = Ms(now - trace.start);
			const auto pos = player->GetPosition();
			Note(std::format("arrived in {} at ({:.0f},{:.0f},{:.0f}) yaw {:.1f}", Probe::DescribeCell(cell), pos.x, pos.y, pos.z, RE::rad_to_deg(player->GetAngleZ())));
		}
		if (Ms(now - trace.start) > 3000.0) {
			trace.running = false;
			lastResult = {
				{ "door", std::format("{:08X}", trace.door) },
				{ "arrivedMs", trace.arrivedMs },
				{ "frames", trace.frames },
				{ "worstFrameMs", trace.worstFrameMs },
				{ "events", trace.events },
			};
			Note(std::format("trace done: arrived after {:.1f} ms, worst frame {:.1f} ms", trace.arrivedMs, trace.worstFrameMs));
		}
	}

	std::optional<float> CameraLimit()
	{
		std::scoped_lock guard(lock);
		if (!arrival) {
			return std::nullopt;
		}
		auto*       player = RE::PlayerCharacter::GetSingleton();
		const auto  offset = player->GetPosition() - arrival->center;
		const float depth = offset.x * arrival->inward.x + offset.y * arrival->inward.y;  // > 0: inside
		if (depth > 400.0f || Clock::now() - arrival->at > std::chrono::seconds(20)) {
			SetArrivalDoorOpen(false);
			arrival.reset();
			return std::nullopt;
		}
		// Out of the door's way, or turning back to it, the player gets its collision back, and the
		// door is drawn again. Walkable until the portal back through it was ready (up to seconds
		// outdoors, where the view back waits for the purge), the player could turn round and walk
		// back through: past a city gate into the street worldspace's low-detail copy of the city,
		// left there with no crossing back. Hidden as long, a door walked out of stood open with no
		// leaves in it. Turning back while still touching it, the player is pushed out of it on the
		// side they stand on, the one they came out on.
		if (arrivalDoor.door) {
			if (!arrival->firstDepth) {
				arrival->firstDepth = depth;  // the hold begins with the teleport, not with the request
			}
			constexpr float kTurnedBack = 4.0f;
			if (depth >= arrival->clear || depth < *arrival->firstDepth - kTurnedBack) {
				SetArrivalDoorOpen(false);
			}
		}
		// Once the portal back out through it is ready (drawn or merged), the door is held swung
		// open by the portal: hidden on top of that, the room's doorway had no door at all from
		// inside for as long as the player stayed near it.
		if (arrivalDoor.door) {
			if (const auto ready = Portal::Manager::ReadyPortal(); ready && ready->sourceDoor == arrival->door) {
				SetArrivalDoorOpen(false);
			}
		}
		if (!arrival->limitCamera) {
			return std::nullopt;
		}
		// Let out again as the player walks away from the doorway (see PortalManager's pull-in).
		// Only until the doorway behind is shown again: from then on the portal's own camera stop
		// (CameraLimit::SetPlane) keeps the camera on this side of it, or, merged, the camera
		// collides with the space behind (CameraLimit::SetMergedRoom). Held by depth alone, the
		// camera stayed at the player's head in a small room for as long as they stood near the
		// door (up to 20 s, then jumped out); it is let out at a steady pace instead.
		const float held = std::max(arrival->cameraFloor, depth - kArrivalStep);
		if (!arrival->released && Portal::Manager::ReadyPortal()) {
			arrival->released = Clock::now();
		}
		if (!arrival->released) {
			return held;
		}
		constexpr float kLetOutPerSecond = 500.0f;
		const float     let = held + kLetOutPerSecond * std::chrono::duration<float>(Clock::now() - *arrival->released).count();
		if (let > 1000.0f) {
			arrival->limitCamera = false;
			return std::nullopt;
		}
		return let;
	}

	void CloseArrivalDoor()
	{
		std::scoped_lock guard(lock);
		// `arrival` itself stays: the camera is still let out as before; only the door is shut.
		SetArrivalDoorOpen(false);
	}

	void ForgetTrip()
	{
		std::scoped_lock guard(lock);
		ForgetArrival();
		// The cells it was to purge are gone with the game they were loaded in; left to run, it
		// ended the holdoff that keeps the loaded game's first frames free of attaches.
		purgeDeadline.reset();
	}

	void ProfileNext(const std::filesystem::path& a_file, bool a_allThreads)
	{
		std::scoped_lock guard(lock);
		profileFile = a_file;
		profileAllThreads = a_allThreads;
	}

	json Status()
	{
		std::scoped_lock guard(lock);
		return { { "running", trace.running }, { "pending", pending.has_value() }, { "last", lastResult } };
	}
}
