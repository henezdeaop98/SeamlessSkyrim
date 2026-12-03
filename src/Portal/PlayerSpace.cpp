#include "Portal/PlayerSpace.h"

#include "Paths.h"
#include "Portal/RemoteCell.h"
#include "Portal/Travel.h"

// The player's change of space into the street, our own (crossing branch, AE 1.6.1170 only).
//
// The engine's player move (ID 40744) calls ID 13317 to make the worldspace the current space: let go
// of the interior, set up the grid of cells around the player, attach what isn't attached, re-create
// the lights of every attached cell, set the sky's mode and the grid's globals. On a seamless walk
// out the street is attached already (handed over by RemoteCell), so most of that is building again
// what is there. This routine is ID 13317 step by step, run by us: each engine step is called through
// ID 13317's own call site (so every hook on it, ours and other mods', still runs), and the steps that
// only rebuild what a walk out hands over are left out. Anything else (another game build, a change of
// space we didn't start) goes the engine's way.
//
// Steps left out on a seamless walk out:
// - re-creating the lights of the cells handed over attached (ID 19059 per cell): their lights were
//   handed to the world scene as they were (RemoteCell::GiveStreetLights);
// - re-creating the sky cell's lights when it was attached before the crossing.

namespace
{
	using Clock = std::chrono::steady_clock;

	constexpr std::uint32_t kInvalid = 0x7FFFFFFF;
	constexpr std::size_t   kLength = 0x79D;  // through its ret
	constexpr std::uint64_t kFingerprint = 0x480f08edc707802bull;
	// Every call site of ID 13317 the routine calls through (offsets from its start, 1.6.1170).
	constexpr std::array<std::uint16_t, 61> kSites{ 0x01E, 0x04F, 0x065, 0x078, 0x082, 0x0BC, 0x0F4, 0x135, 0x159, 0x17D, 0x187, 0x1AF, 0x1B4, 0x1C5, 0x1E4,
		0x1F3, 0x2E8, 0x308, 0x313, 0x34C, 0x392, 0x3A0, 0x3AC, 0x3BA, 0x3CB, 0x3E3, 0x3E8, 0x3F4, 0x3F9, 0x40E, 0x420, 0x42C, 0x43E, 0x452, 0x463, 0x480,
		0x48A, 0x4A0, 0x4AC, 0x4B8, 0x4C4, 0x4D5, 0x4DE, 0x509, 0x519, 0x52C, 0x534, 0x54E, 0x564, 0x56C, 0x599, 0x5AE, 0x5D1, 0x5E6, 0x5F9, 0x621, 0x67E,
		0x69F, 0x6AF, 0x74E, 0x781 };

	bool          enabled = false;  // [Portals] bOwnSpaceChange (off by default: no gain measured yet)
	std::uintptr_t engine = 0;     // ID 13317

	template <class R = void, class... A>
	R Step(std::uint16_t a_site, A... a_args)
	{
		const auto site = engine + a_site;
		const auto target = site + 5 + *reinterpret_cast<const std::int32_t*>(site + 1);
		return reinterpret_cast<R (*)(A...)>(target)(a_args...);
	}

	template <class T>
	T& Global(std::uint32_t a_rva)
	{
		return *reinterpret_cast<T*>(REL::Module::get().base() + a_rva);
	}

	template <class T>
	T& At(std::uintptr_t a_object, std::uint32_t a_offset)
	{
		return *reinterpret_cast<T*>(a_object + a_offset);
	}

	std::uint8_t State(std::uintptr_t a_cell) { return At<std::uint8_t>(a_cell, 0x44); }

	std::uintptr_t Main()
	{
		return *reinterpret_cast<std::uintptr_t*>(Global<std::uintptr_t>(0x20F8928));
	}

	bool NoAIWait()
	{
		return ((At<std::uint32_t>(Global<std::uintptr_t>(0x317ABA8), 0x340) >> 1) & 1) != 0;
	}

	struct Timer
	{
		std::vector<std::pair<const char*, float>> steps;
		Clock::time_point                          last = Clock::now();
		void Mark(const char* a_name)
		{
			const auto now = Clock::now();
			steps.emplace_back(a_name, std::chrono::duration<float, std::milli>(now - last).count());
			last = now;
		}
		std::string Text() const
		{
			std::string text;
			for (const auto& [name, ms] : steps) {
				if (ms >= 0.05f) {
					text += std::format("{}{} {:.1f}", text.empty() ? "" : ", ", name, ms);
				}
			}
			return text;
		}
	};

	// ID 13317, from its 1.6.1170 code. a_tes: TES (rdi), a_position: where the player goes (r15).
	void EnterWorldSpace(std::uintptr_t a_tes, const RE::NiPoint3* a_position)
	{
		Timer       timer;
		const auto& handed = Portal::RemoteCell::HandedOver();
		const auto  isHanded = [&](std::uintptr_t a_cell) {
			return std::ranges::find(handed, reinterpret_cast<RE::TESObjectCELL*>(a_cell)) != handed.end();
		};
		const auto grid = [&] { return At<std::uintptr_t>(a_tes, 0x78); };
		const auto gridSize = [] { return Global<std::uint32_t>(0x1FD6EB0); };
		const auto worldSpace = [&] { return At<std::uintptr_t>(a_tes, 0x148); };

		// The sky cell's state before anything happens: attached already, its lights are there.
		bool skyAttachedBefore = false;
		if (worldSpace()) {
			const auto sky = Step<std::uintptr_t>(0x5D1, worldSpace());
			skyAttachedBefore = sky && State(sky) == 7;
		}

		Step(0x01E, std::uint64_t{ 0 });
		At<std::uint8_t>(Main(), 0xC5F9) = 1;
		const auto interior = At<std::uintptr_t>(a_tes, 0xC0);
		if (interior) {
			Step(0x04F, Global<std::uintptr_t>(0x2033060));
			const auto sceneGraph = At<std::uintptr_t>(Global<std::uintptr_t>(0x2033060), 0x228);
			if (sceneGraph == Step<std::uintptr_t>(0x065, interior)) {
				Step(0x078, Global<std::uintptr_t>(0x2033060), std::uint64_t{ 0 });  // SetPortalGraph(null)
			}
			Step(0x082, interior, true);  // detach (kept: RemoteCell's keepInteriorOnExit)
			bool buffered = false;
			const auto count = Global<std::uint32_t>(0x1FD4750);
			const auto buffer = At<std::uintptr_t*>(a_tes, 0xC8);
			for (std::uint32_t i = 0; i < count; ++i) {
				if (buffer[i] == interior) {
					buffered = true;
					break;
				}
			}
			if (buffered) {
				Step(0x1F3, interior, true, std::uint64_t{ 0 });
			} else {
				Step(0x0BC, Global<std::uintptr_t>(0x20F6320), interior);
			}
			At<std::uintptr_t>(a_tes, 0xC0) = 0;
			timer.Mark("interior let go");
			if (!NoAIWait()) {
				const auto invalidCentre = [&] {
					At<std::uint32_t>(a_tes, 0xB0) = kInvalid;
					At<std::uint32_t>(a_tes, 0xB4) = kInvalid;
					At<std::uint32_t>(a_tes, 0xB8) = kInvalid;
					At<std::uint32_t>(a_tes, 0xBC) = kInvalid;
				};
				if (At<std::uint32_t>(a_tes, 0xE0) != kInvalid) {
					// A grid kept from before (the street left attached): back to its centre.
					if (Step<bool>(0x0F4, grid())) {
						At<std::uint32_t>(a_tes, 0xB0) = At<std::uint32_t>(a_tes, 0xE0);
						At<std::uint32_t>(a_tes, 0xB4) = At<std::uint32_t>(a_tes, 0xE4);
						if (Global<std::uintptr_t>(0x20F6320)) {
							if (const auto main = Main()) {
								Step(0x135, main);
							}
							const auto size = gridSize();
							for (std::uint32_t x = 0; x < size; ++x) {
								for (std::uint32_t y = 0; y < size; ++y) {
									const auto cell = *Step<std::uintptr_t*>(0x159, grid(), x, y);
									if (cell && State(cell) == 4) {
										Step(0x17D, grid(), At<std::uintptr_t>(a_tes, 0x80), x, y);
										Step(0x187, cell, std::uint64_t{ 0 });
									}
								}
							}
							if (const auto main = Main()) {
								Step(0x1AF, main, std::uint64_t{ 0 });
							}
							Step(0x1B4);
							if (worldSpace()) {
								Step(0x1C5, worldSpace());
							}
							struct
							{
								float         time = 0.0f;
								std::uint32_t flags = 0;
							} update;
							Step(0x1E4, At<std::uintptr_t>(a_tes, 0x88), &update);
						}
					} else {
						invalidCentre();
					}
					At<std::uint32_t>(a_tes, 0xE0) = kInvalid;
					At<std::uint32_t>(a_tes, 0xE4) = kInvalid;
				} else {
					// The cell under the player, if it has land there: its centre stays.
					const auto cellX = static_cast<int>(std::floor(a_position->x)) >> 12;
					const auto cellY = static_cast<int>(std::floor(a_position->y)) >> 12;
					const auto cell = Step<std::uintptr_t>(0x2E8, a_tes, cellX, cellY);
					bool       kept = false;
					if (cell && State(cell) >= 3 && State(cell) <= 7) {
						const auto land = Step<std::uintptr_t>(0x308, cell);
						kept = Step<std::uintptr_t>(0x313, land, a_position) != 0;
					}
					if (!kept) {
						invalidCentre();
					}
				}
			}
			Step(0x34C, Global<std::uintptr_t>(0x2033060));  // the world scene's lights (hooked: kept)
			timer.Mark("grid centre");
		}
		const bool noAIWait = NoAIWait();
		if (Global<std::uint8_t>(0x1FD4738) && interior &&
			static_cast<int>(At<std::uint32_t>(interior, 0x94) - At<std::uint32_t>(interior, 0x98)) > static_cast<int>(Global<std::uint32_t>(0x1FD4C60))) {
			const auto world = worldSpace();
			Step(0x392, a_tes);
			Step(0x3A0, a_tes, world, true);
		}
		Step(0x3AC, Global<std::uintptr_t>(0x20F8978));
		Step(0x3BA, a_tes, a_position, true);  // the grid (cells handed over are taken as they are)
		timer.Mark("grid");
		if (worldSpace()) {
			const auto terrain = Step<std::uintptr_t>(0x3CB, worldSpace());
			std::uint32_t one = 1;
			Step(0x3E3, terrain, a_position, &one);
		}
		Step(0x3E8);
		Step(0x3F4, Global<std::uintptr_t>(0x31874F8));
		Step(0x3F9);
		timer.Mark("terrain");
		{
			const auto centre = Step<std::uintptr_t>(0x40E, a_tes, At<std::uint32_t>(a_tes, 0xB0), At<std::uint32_t>(a_tes, 0xB4));
			if (Step<bool>(0x420, Global<std::uintptr_t>(0x20F6A28), centre)) {
				const auto location = Step<std::uintptr_t>(0x42C, centre);
				Step(0x43E, true, location, std::uint64_t{ 0 }, true);
			}
		}
		if (const auto main = Main()) {
			Step(0x452, main);
		}
		timer.Mark("location");
		if (worldSpace()) {
			const auto sky = Step<std::uintptr_t>(0x463, worldSpace());
			if (sky && State(sky) != 7) {
				Step(0x480, sky, At<std::uintptr_t>(a_tes, 0x80));
				Step(0x48A, sky, std::uint64_t{ 0 });
			}
		}
		timer.Mark("sky cell");
		if (!noAIWait) {
			const auto processLists = Global<std::uintptr_t>(0x20F69B0);
			Step(0x4A0, Global<std::uintptr_t>(0x3275DF0), std::uint64_t{ 4 });
			Step(0x4AC, processLists);
			Step(0x4B8, Global<std::uintptr_t>(0x20F69B0));
			Step(0x4C4, Global<std::uintptr_t>(0x20F69B0));
			Step(0x4D5, Global<std::uintptr_t>(0x3275DF0), std::uint64_t{ 4 });
		}
		timer.Mark("process lists");
		Step(0x4DE, grid());
		{
			const auto tes = Global<std::uintptr_t>(0x31872C8);
			const auto size = gridSize();
			for (std::uint32_t x = 0; x < size; ++x) {
				for (std::uint32_t y = 0; y < size; ++y) {
					const auto cell = *Step<std::uintptr_t*>(0x509, At<std::uintptr_t>(tes, 0x78), x, y);
					if (!cell) {
						continue;
					}
					const auto land = Step<std::uintptr_t>(0x519, cell);
					if (land && At<std::uintptr_t>(land, 0x40)) {
						Step(0x534, Step<std::uintptr_t>(0x52C, cell));
					}
				}
			}
		}
		Step(0x54E, a_tes);
		if (const auto main = Main()) {
			Step(0x564, main, std::uint64_t{ 0 });
		}
		Step(0x56C, a_tes);
		timer.Mark("land");
		int relit = 0, keptLit = 0;
		{
			const auto size = gridSize();
			for (std::uint32_t x = 0; x < size; ++x) {
				for (std::uint32_t y = 0; y < size; ++y) {
					const auto cell = *Step<std::uintptr_t*>(0x599, grid(), x, y);
					if (cell && State(cell) == 7) {
						if (isHanded(cell)) {
							++keptLit;
							continue;
						}
						Step(0x5AE, cell, true);
						++relit;
					}
				}
			}
		}
		if (worldSpace()) {
			const auto sky = Step<std::uintptr_t>(0x5D1, worldSpace());
			if (sky && State(sky) == 7) {
				if (skyAttachedBefore) {
					++keptLit;
				} else {
					Step(0x5E6, sky, true);
					++relit;
				}
			}
		}
		timer.Mark("lights");
		Step(0x5F9, Global<std::uintptr_t>(0x2033060), true, true);
		{
			const auto sky = At<std::uintptr_t>(a_tes, 0x100);
			if (At<std::uint32_t>(sky, 0x1BC) != 0) {
				bool           interiorLit = false;
				std::uint32_t  mode = 3;
				std::uintptr_t lighting = 0;
				if (worldSpace()) {
					interiorLit = Step<bool>(0x621, worldSpace());
					lighting = At<std::uintptr_t>(worldSpace(), 0x160);
					if (lighting) {
						mode = interiorLit ? 1 : 2;
					}
				}
				auto& flags = At<std::uint32_t>(sky, 0x1DC);
				flags = interiorLit ? (flags | 0x80) : (flags & ~0x80u);
				At<std::uintptr_t>(sky, 0x28) = lighting;
				Step(0x67E, sky, std::uint64_t{ mode });
			}
		}
		if (At<std::uint8_t>(a_tes, 0x137) || At<std::uint8_t>(a_tes, 0x138)) {
			Step(0x69F, false, std::uint64_t{ 0 }, std::uint64_t{ 0 }, true);
		}
		if (At<std::uint8_t>(a_tes, 0x13C)) {
			Step(0x6AF, std::uint64_t{ 0 });
		}
		At<std::uint8_t>(Global<std::uintptr_t>(0x20F8978), 0xC6) = 1;
		{
			const float base = Global<float>(0x2033080);
			Global<std::uint32_t>(0x332A398) = gridSize();
			Global<std::uint8_t>(0x20F6A45) = 0;
			Global<std::uint8_t>(0x332A394) = 0;
			const float half = Global<float>(0x1AD285C), cellSize = Global<float>(0x17A8104);
			const float x = (static_cast<float>(static_cast<std::int32_t>(At<std::uint32_t>(a_tes, 0xB0))) + half) * cellSize;
			const float y = (static_cast<float>(static_cast<std::int32_t>(At<std::uint32_t>(a_tes, 0xB4))) + half) * cellSize;
			Global<float>(0x2033118) = base;
			Global<float>(0x2033110) = x;
			Global<float>(0x2033108) = x;
			Global<float>(0x2033114) = y;
			Global<float>(0x203310C) = y;
			bool water = false;
			if (worldSpace()) {
				water = At<std::uintptr_t>(Step<std::uintptr_t>(0x74E, worldSpace()), 0x10) != 0;
			}
			Global<std::uint8_t>(0x332A38A) = water ? 1 : 0;
		}
		if (!NoAIWait()) {
			Step(0x781, Global<std::uintptr_t>(0x20F8938));  // pathing wait (hooked: skipped)
		}
		timer.Mark("sky and globals");
		logger::info("space: into the street our way: {} cell(s) kept lit, {} lit anew ({})", keptLit, relit, timer.Text());
	}

	struct EnterWorldSpaceHook
	{
		static void Thunk(std::uintptr_t a_tes, const RE::NiPoint3* a_position)
		{
			// Out of a building on a seamless crossing, the street handed over: not through a city gate.
			if (enabled && Portal::Travel::SeamlessCrossingInProgress() && At<std::uintptr_t>(a_tes, 0xC0) && !Portal::RemoteCell::HandedOver().empty()) {
				EnterWorldSpace(a_tes, a_position);
				return;
			}
			func(a_tes, a_position);
		}
		static inline REL::Relocation<decltype(Thunk)> func;
	};

	bool CodeAsRead(std::uintptr_t a_function)
	{
		std::array<std::uint8_t, kLength> code;
		std::memcpy(code.data(), reinterpret_cast<const void*>(a_function), kLength);
		for (const auto site : kSites) {
			if (code[site] != 0xE8) {
				logger::warn("space: ID 13317 + {:#x} isn't a call", site);
				return false;
			}
			std::memset(code.data() + site + 1, 0, 4);
		}
		std::uint64_t hash = 0xcbf29ce484222325ull;
		for (const auto byte : code) {
			hash = (hash ^ byte) * 0x100000001b3ull;
		}
		if (hash != kFingerprint) {
			logger::warn("space: ID 13317 isn't the code read off 1.6.1170 ({:016x})", hash);
			return false;
		}
		return true;
	}
}

namespace Portal::PlayerSpace
{
	void Install()
	{
		const auto ini = Paths::PluginDirectory() / "SeamlessSkyrim.ini";
		enabled = ::GetPrivateProfileIntW(L"Portals", L"bOwnSpaceChange", 0, ini.c_str()) != 0;
		if (!enabled) {
			logger::info("space: the engine changes into the street (bOwnSpaceChange=0)");
			return;
		}
		if (!REL::Module::IsAE() || REL::Module::get().version() != REL::Version(1, 6, 1170, 0)) {
			logger::info("space: the engine changes into the street (our own change read on AE 1.6.1170 only)");
			enabled = false;
			return;
		}
		engine = REL::ID(13317).address();
		REL::Relocation<std::uintptr_t> site{ REL::ID(40744), 0x16E };
		const auto* code = reinterpret_cast<const std::uint8_t*>(site.address());
		if (code[0] != 0xE8 || site.address() + 5 + *reinterpret_cast<const std::int32_t*>(code + 1) != engine || !CodeAsRead(engine)) {
			logger::warn("space: the engine changes into the street (ID 40744 + 0x16E or ID 13317 not as read)");
			enabled = false;
			return;
		}
		EnterWorldSpaceHook::func = SKSE::GetTrampoline().write_call<5>(site.address(), EnterWorldSpaceHook::Thunk);
		logger::info("space: walking out, our own change into the street (bOwnSpaceChange)");
	}
}
