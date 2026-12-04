#include "Render/Native.h"

#include "Hooks.h"
#include "Portal/LightOcclusion.h"
#include "Portal/PortalManager.h"

// The light of another space with the game's own lighting shader.
//
// BSLightingShader::SetupGeometry (ID 107300) fills each draw's constants from:
// - the pass's lights: sceneLights[0] is the directional light ("sun"), sceneLights[1..] the point
//   lights, the first numShadowLights of them shadow-casting;
// - how many of those to upload, from the shader's current raw technique (bits 3-5 point lights,
//   bits 6-8 shadow lights; read at +0x94 and handed to ID 107313). The vertex and pixel shaders
//   don't depend on these bits (ID 108699 / 108700 mask them out), so changing them only changes
//   how many lights are uploaded;
// - the directional ambient, from the engine's global transform at ID 390984.
// For a pass that should be lit by another space, all three are swapped for the length of the
// engine's call and put back right after.
//
// Two kinds of pass get this:
// - the portal pass (its accumulator draws with the portal light scene, State slot 3): the engine
//   pairs lights with shapes against the main camera only, and most of the portal's shapes came
//   with no point light at all (docs/ENGINE.md, "Light scenes"). They get the nearest lights of the portal
//   scene that reach them, as the fork's strict-light path does.
// - shapes of a room merged into the world: lit by the room's lights (they stay in the portal
//   scene, so they don't light the street), and by the room's own sun and ambient when the
//   manager sends them (SetMergedLighting), scaled down as seen from outdoors.
namespace
{
	using Render::Native::LightingSwap;

	constexpr std::uint32_t kPortalSceneSlot = 3;
	constexpr int           kMaxPointLights = 7;  // three technique bits; the shader's arrays hold 7

	// SetPortalShadowLights: at most four, one per mask channel. Render thread.
	std::vector<RE::BSShadowLight*> mappedShadowLights;

	std::mutex                            lightingLock;
	std::optional<std::array<float, 19>> mergedLighting;  // under lightingLock
	std::optional<std::array<float, 10>> mergedFog;       // under lightingLock

	struct Stats
	{
		std::uint64_t portalPasses = 0;
		std::uint64_t mergedPasses = 0;
		std::uint64_t lightsGiven = 0;
		std::uint64_t ownLight = 0;  // merged passes lit with the room's own sun and ambient
		std::uint64_t ownFog = 0;    // merged passes fogged with the street's fog
	} stats;

	// The fog the lighting shader's technique setup (ID 107320, from SetupTechnique) uploads: the
	// active light scene's fog property (ID 105637 by the scene index at ID 390982). Fields read
	// there: near colour +0x38, far colour +0x44, near +0x50, far +0x54, power +0x84, most +0x88.
	constexpr std::size_t kFogBegin = 0x38;
	constexpr std::size_t kFogEnd = 0x8C;

	std::byte* ActiveFog()
	{
		static REL::Relocation<std::uint8_t*>    sceneIndex{ REL::RelocationID(513241, 390982) };
		static REL::Relocation<void* (*)(int)> fogOf{ REL::RelocationID(98984, 105637) };
		return static_cast<std::byte*>(fogOf(*sceneIndex.get()));
	}

	// The technique SetupAndDrawPass (ID 107644) last set up: the one being drawn, as it was passed
	// to it, set before the shader's SetupGeometry.
	std::uint32_t* LastTechnique()
	{
		static REL::Relocation<std::uint32_t*> lastTechnique{ REL::RelocationID(528320, 415272) };
		return lastTechnique.get();
	}

	// The directional ambient transform the lighting shader's setup reads (rotation, translation, scale).
	RE::NiTransform& AmbientTransform()
	{
		static REL::Relocation<RE::NiTransform*> transform{ REL::RelocationID(513243, 390984) };
		return *transform.get();
	}

	// The SSAO composite (BSImagespaceShader::RenderSSAO, ID 107245) fogs the whole picture by
	// depth with the active scene's fog: with the street merged into an interior, the interior's
	// (near, black) turned the distant mountains seen through the doorway black. While the street's
	// fog is set, the composite gets a copy of the fog property carrying it; the interior itself
	// lies well inside the street's fog distance and is barely touched. Only then: the composite
	// fogs every pixel alike, and a room merged into the street (its own fog set for its shapes)
	// would have fogged the street as the room.
	struct CompositeFogHook
	{
		static void* Thunk(int a_index)
		{
			auto* property = static_cast<std::byte*>(func(a_index));
			std::optional<std::array<float, 10>> fog;
			{
				std::scoped_lock lock(lightingLock);
				fog = mergedFog;
			}
			auto*      here = RE::PlayerCharacter::GetSingleton()->GetParentCell();
			const bool streetMerged = here && here->IsInteriorCell();
			if (!property || !fog || !streetMerged || !Render::Native::MergedDoorSet()) {
				return property;
			}
			alignas(16) static std::byte copy[0x90];
			std::memcpy(copy, property, sizeof(copy));
			const auto put = [&](std::size_t a_offset, float a_value) { std::memcpy(copy + a_offset, &a_value, sizeof(float)); };
			for (int i = 0; i < 3; ++i) {
				put(0x38 + 4 * i, (*fog)[4 + i]);
				put(0x44 + 4 * i, (*fog)[7 + i]);
			}
			put(0x50, (*fog)[0]);
			put(0x54, (*fog)[1]);
			put(0x84, (*fog)[2]);
			put(0x88, (*fog)[3]);
			return copy;
		}
		static inline REL::Relocation<decltype(Thunk)> func;
	};

	// Snow's subsurface scattering (BSImagespaceShader::RenderSnowSSS, ID 107267, called from
	// Main::RenderWorld) lights the picture's snow pixels again, with the world scene's sun colour
	// in the game's default mode (iSnowSSSColorMode 2, the global at ID 391589). Indoors that sun is
	// the interior's: the snow seen through a doorway lay in shades of black, and land covered in
	// snow, which gets its light only from this pass, was black outright. While the street is
	// merged in, the pass gets the street's sun colour, as the street's shapes do (LightingSwap).
	struct SnowSSSHook
	{
		static std::int32_t Thunk(void* a_shader, std::int32_t a_target, std::uint32_t a_flags)
		{
			std::optional<std::array<float, 19>> lighting;
			{
				std::scoped_lock lock(lightingLock);
				lighting = mergedLighting;
			}
			auto* here = RE::PlayerCharacter::GetSingleton()->GetParentCell();
			if (!lighting || !here || !here->IsInteriorCell() || !Render::Native::MergedDoorSet()) {
				return func(a_shader, a_target, a_flags);
			}
			static REL::Relocation<RE::ShadowSceneNode**> world{ REL::RelocationID(513211, 390951) };
			auto&       diffuse = (*world)->GetRuntimeData().sunLight->light->GetLightRuntimeData().diffuse;
			const auto  own = diffuse;
			const float scale = (*lighting)[18];
			diffuse = { (*lighting)[0] * scale, (*lighting)[1] * scale, (*lighting)[2] * scale };
			const auto result = func(a_shader, a_target, a_flags);
			diffuse = own;
			return result;
		}
		static inline REL::Relocation<decltype(Thunk)> func;
	};

	struct ScaledLight
	{
		RE::NiLight* light;
		RE::NiColor  diffuse;
	};
}

struct Render::Native::LightingSwap::Saved
{
	RE::BSRenderPass*     pass = nullptr;
	RE::BSLightingShader* shader = nullptr;
	RE::BSLight**         sceneLights = nullptr;
	std::uint8_t          numLights = 0;
	std::uint8_t          numShadowLights = 0;
	std::uint32_t         technique = 0;
	RE::BSLight*          lights[1 + kMaxPointLights]{};
	ScaledLight           scaled[kMaxPointLights]{};
	int                   scaledCount = 0;

	std::byte*                             fog = nullptr;  // the fog property changed for this pass
	std::array<std::byte, kFogEnd - kFogBegin> fogBytes{};

	RE::NiDirectionalLight* sun = nullptr;
	RE::NiColor             sunDiffuse;
	float                   sunFade = 0.0f;
	RE::NiPoint3            sunDirection;
	RE::NiMatrix3           sunRotate;
	bool                    ambientSwapped = false;
	RE::NiTransform         ambient;
};

namespace
{
	// SetupGeometry calls never nest; one set of saved state does.
	// ---- the street's sun shadows indoors ----
	// The engine draws the sun's shadow maps and the screen's shadow mask only outdoors: the frame
	// setup (ID 36561 + 0x374) marks the frame sunless when TES has an interior cell, or when the
	// worldspace has no sky. Through a shop's doorway the street then lay in flat light, without
	// a shadow of its own. While the street is merged in, the interior check is skipped and the
	// worldspace asked instead is one with a sky, as Community Shaders' Interior Sun does for an
	// interior flagged for it (the shadow light is pointed at the outdoor sun by the manager,
	// AimSunShadow). Without Community Shaders only: its Interior Sun hooks the same sites.
	std::atomic<bool> streetSun = false;
	bool              streetSunHooked = false;

	RE::TESWorldSpace* FakeWorldSpace(bool a_sky)
	{
		// Only its flags are read there.
		alignas(RE::TESWorldSpace) static std::byte sky[sizeof(RE::TESWorldSpace)]{};
		alignas(RE::TESWorldSpace) static std::byte noSky[sizeof(RE::TESWorldSpace)]{};
		static const bool once = [] {
			reinterpret_cast<RE::TESWorldSpace*>(noSky)->flags.set(RE::TESWorldSpace::Flag::kNoSky, RE::TESWorldSpace::Flag::kFixedDimensions);
			return true;
		}();
		(void)once;
		return reinterpret_cast<RE::TESWorldSpace*>(a_sky ? sky : noSky);
	}

	struct SunWorldSpaceHook
	{
		static RE::TESWorldSpace* Thunk(RE::TES* a_tes)
		{
			if (a_tes->interiorCell) {
				return FakeWorldSpace(streetSun);
			}
			// Starting a new game there is briefly neither an interior nor a worldspace; the patched
			// site reads the flags unconditionally.
			auto* world = func(a_tes);
			return world ? world : FakeWorldSpace(false);
		}
		static inline REL::Relocation<decltype(Thunk)> func;
	};

	void InstallStreetSunHooks()
	{
		if (::GetModuleHandleW(L"CommunityShaders.dll")) {
			return;
		}
		const REL::Relocation<std::uintptr_t> setup{ REL::RelocationID(35562, 36561) };
		const auto interiorJump = setup.address() + REL::Relocate(0x397, 0x37B);
		const auto firstCall = setup.address() + REL::Relocate(0x399, 0x37D);
		const auto secondCall = setup.address() + REL::Relocate(0x3AE, 0x392);
		const REL::RelocationID getWorldSpace{ 13169, 13314 };
		Hooks::Require(*reinterpret_cast<const std::uint8_t*>(interiorJump) == 0x75, "native backend: street sun: the frame setup's interior check");
		Hooks::RequireCall(firstCall, getWorldSpace, "native backend: street sun (1)");
		Hooks::RequireCall(secondCall, getWorldSpace, "native backend: street sun (2)");
		auto& trampoline = SKSE::GetTrampoline();
		SunWorldSpaceHook::func = trampoline.write_call<5>(firstCall, SunWorldSpaceHook::Thunk);
		trampoline.write_call<5>(secondCall, SunWorldSpaceHook::Thunk);
		REL::safe_fill(interiorJump, REL::NOP, 2);
		streetSunHooked = true;
		logger::info("native backend: street sun hooks installed");
	}

	Render::Native::LightingSwap::Saved storage;
	bool                                storageInUse = false;

	struct Candidate
	{
		float     distance;
		RE::BSLight* light;
	};

	// The nearest lights of a_scene whose radius reaches the shape.
	int PickLights(RE::ShadowSceneNode* a_scene, const RE::BSGeometry* a_shape, RE::BSLight** a_out)
	{
		static std::vector<Candidate> candidates;
		candidates.clear();
		const auto& bound = a_shape->worldBound;
		const auto  consider = [&](RE::BSLight* a_light) {
			auto* ni = a_light ? a_light->light.get() : nullptr;
			if (!ni) {
				return;
			}
			const float distance = ni->world.translate.GetDistance(bound.center) - bound.radius;
			if (distance < ni->GetLightRuntimeData().radius.x) {
				candidates.push_back({ distance, a_light });
			}
		};
		auto& data = a_scene->GetRuntimeData();
		for (auto& light : data.activeLights) {
			consider(light.get());
		}
		for (auto& light : data.activeShadowLights) {
			consider(light.get());
		}
		const auto count = std::min<std::size_t>(candidates.size(), kMaxPointLights);
		std::partial_sort(candidates.begin(), candidates.begin() + count, candidates.end(), [](const Candidate& a, const Candidate& b) { return a.distance < b.distance; });
		for (std::size_t i = 0; i < count; ++i) {
			a_out[i] = candidates[i].light;
		}
		return static_cast<int>(count);
	}
}

namespace Render::Native
{
	void SetPortalShadowLights(std::span<RE::BSShadowLight* const> a_lights)
	{
		SEAMLESS_ASSERT(a_lights.size() <= 4);
		mappedShadowLights.assign(a_lights.begin(), a_lights.end());
	}

	LightingSwap::LightingSwap(RE::BSShader* a_shader, RE::BSRenderPass* a_pass)
	{
		if (storageInUse || !a_pass || !a_pass->geometry || a_pass->numLights < 1 || !a_pass->sceneLights || !a_pass->sceneLights[0]) {
			return;
		}
		auto&      state = RE::BSShaderManager::State::GetSingleton();
		auto*      portalScene = state.shadowSceneNode[kPortalSceneSlot];
		auto*      accumulator = RE::BSShaderAccumulator::GetCurrentAccumulator();
		auto*      scene = accumulator ? accumulator->GetRuntimeData().activeShadowSceneNode : nullptr;
		const bool portal = portalScene && scene == portalScene;
		const bool merged = !portal && scene && scene == state.shadowSceneNode[0] && MergedDoorSet() && Portal::Manager::IsMergedShape(a_pass->geometry) &&
		                    !Portal::Manager::IsPlayerShape(a_pass->geometry);
		if (!portal && !merged) {
			return;
		}
		std::optional<std::array<float, 19>> lighting;
		std::optional<std::array<float, 10>> fog;
		if (merged) {
			std::scoped_lock lock(lightingLock);
			lighting = mergedLighting;
			fog = mergedFog;
		}
		// The merged space's lights are in the portal scene, a street's too (adopted before the
		// merge). Left with the engine's pairing in the world scene, a street merged into an
		// interior was lit by the interior's lights by its door (the Bannered Mare's lamp over the
		// door lit the steps outside), and by none of its own.
		const float scale = lighting ? (*lighting)[18] : 1.0f;

		storageInUse = true;
		saved = &storage;
		auto& s = *saved;
		s = {};
		s.pass = a_pass;
		s.shader = static_cast<RE::BSLightingShader*>(a_shader);

		// The street merged into an interior: the interior's fog (near, black) turned the distant
		// mountains black. Fog is uploaded with the technique, not per shape, so the technique is
		// set up again with the street's fog in the scene's fog property; the destructor puts the
		// property back and makes the next pass set its technique up again.
		if (fog) {
			if (auto* property = ActiveFog()) {
				s.fog = property;
				std::memcpy(s.fogBytes.data(), property + kFogBegin, s.fogBytes.size());
				const auto put = [&](std::size_t a_offset, float a_value) { std::memcpy(property + a_offset, &a_value, sizeof(float)); };
				for (int i = 0; i < 3; ++i) {
					put(0x38 + 4 * i, (*fog)[4 + i]);
					put(0x44 + 4 * i, (*fog)[7 + i]);
				}
				put(0x50, (*fog)[0]);
				put(0x54, (*fog)[1]);
				put(0x84, (*fog)[2]);
				put(0x88, (*fog)[3]);
				// The technique SetupAndDrawPass set up, not the pass's own (passEnum): the street's
				// shapes are drawn with the sun's shadow bits added (PortalRender), and set up again
				// without them, the street through the Bannered Mare's door lay in flat light.
				a_shader->SetupTechnique(*LastTechnique());
				// Setting the technique up binds its default textures over the ones SetupAndDrawPass's
				// SetupMaterial bound just before: the street's land, whose textures are all the
				// material's, was drawn with the 16x16 default in every slot, black seen from inside.
				a_shader->SetupMaterial(a_pass->shaderProperty->material);
				++stats.ownFog;
			}
		}
		s.sceneLights = a_pass->sceneLights;
		s.numLights = a_pass->numLights;
		s.numShadowLights = a_pass->numShadowLights;
		s.technique = s.shader->currentRawTechnique;

		if (portalScene) {
			s.lights[0] = a_pass->sceneLights[0];
			const int count = PickLights(portalScene, a_pass->geometry, s.lights + 1);
			// The shader takes the first numShadowLights point lights as the shadow lights, each
			// through its mask channel (the light's maskIndex, ID 107313).
			const auto mapped = [](RE::BSLight* a_light) {
				return std::ranges::contains(mappedShadowLights, a_light);
			};
			const auto shadowCount = static_cast<std::uint32_t>(std::stable_partition(s.lights + 1, s.lights + 1 + count, mapped) - (s.lights + 1));
			// Shadow lights without a map of this pass: a shadow-casting light would shine through
			// walls, so it is dimmed by how much of it reaches the shape (LightOcclusion), as the fork does.
			for (int i = 0; i < count; ++i) {
				auto* ni = s.lights[1 + i]->light.get();
				float factor = scale;
				if (static_cast<std::uint32_t>(i) >= shadowCount && s.lights[1 + i]->IsShadowLight()) {
					factor *= Portal::LightOcclusion::Visibility(a_pass->geometry, ni);
				}
				if (factor != 1.0f) {
					auto& diffuse = ni->GetLightRuntimeData().diffuse;
					s.scaled[s.scaledCount++] = { ni, diffuse };
					diffuse = diffuse * factor;
				}
			}
			a_pass->sceneLights = s.lights;
			a_pass->numLights = static_cast<std::uint8_t>(1 + count);
			a_pass->numShadowLights = static_cast<std::uint8_t>(shadowCount);
			s.shader->currentRawTechnique = (s.technique & ~0x1F8u) | (static_cast<std::uint32_t>(count) << 3) | (shadowCount << 6);
			stats.lightsGiven += count;
		}
		if (lighting) {
			auto* sunLight = s.sceneLights[0]->light.get();
			s.sun = sunLight ? skyrim_cast<RE::NiDirectionalLight*>(sunLight) : nullptr;
			if (s.sun) {
				auto& data = s.sun->GetLightRuntimeData();
				auto& direction = s.sun->GetDirectionalLightRuntimeData().worldDir;
				s.sunDiffuse = data.diffuse;
				s.sunFade = data.fade;
				s.sunDirection = direction;
				s.sunRotate = s.sun->world.rotate;
				data.diffuse = { (*lighting)[0] * scale, (*lighting)[1] * scale, (*lighting)[2] * scale };
				data.fade = 1.0f;
				// The light shines along its direction; the array has the way towards it.
				const RE::NiPoint3 along{ -(*lighting)[3], -(*lighting)[4], -(*lighting)[5] };
				direction = along;
				for (int row = 0; row < 3; ++row) {
					s.sun->world.rotate.entry[row][0] = along[row];
				}
			}
			auto& ambient = AmbientTransform();
			s.ambient = ambient;
			s.ambientSwapped = true;
			for (int row = 0; row < 3; ++row) {
				for (int column = 0; column < 3; ++column) {
					ambient.rotate.entry[row][column] = (*lighting)[6 + row * 4 + column] * scale;
				}
				ambient.translate[row] = (*lighting)[9 + row * 4] * scale;
			}
			++stats.ownLight;
		}
		++(portal ? stats.portalPasses : stats.mergedPasses);
	}

	LightingSwap::~LightingSwap()
	{
		if (!saved) {
			return;
		}
		auto& s = *saved;
		s.pass->sceneLights = s.sceneLights;
		s.pass->numLights = s.numLights;
		s.pass->numShadowLights = s.numShadowLights;
		s.shader->currentRawTechnique = s.technique;
		for (int i = 0; i < s.scaledCount; ++i) {
			s.scaled[i].light->GetLightRuntimeData().diffuse = s.scaled[i].diffuse;
		}
		if (s.sun) {
			auto& data = s.sun->GetLightRuntimeData();
			data.diffuse = s.sunDiffuse;
			data.fade = s.sunFade;
			s.sun->GetDirectionalLightRuntimeData().worldDir = s.sunDirection;
			s.sun->world.rotate = s.sunRotate;
		}
		if (s.ambientSwapped) {
			AmbientTransform() = s.ambient;
		}
		if (s.fog) {
			std::memcpy(s.fog + kFogBegin, s.fogBytes.data(), s.fogBytes.size());
			// SetupAndDrawPass (ID 107644) sets a technique up only when it differs from the last
			// one (ID 415272); forgotten, the next shape sets it up again, with the world's fog.
			*LastTechnique() = 0;
		}
		storageInUse = false;
	}

	void SetMergedLighting(const float* a_lighting)
	{
		std::scoped_lock lock(lightingLock);
		if (a_lighting) {
			std::array<float, 19> values;
			std::copy_n(a_lighting, values.size(), values.begin());
			mergedLighting = values;
		} else {
			mergedLighting.reset();
		}
	}

	void SetStreetSun(bool a_on)
	{
		streetSun = a_on;
	}

	bool StreetSunOn()
	{
		return streetSunHooked && streetSun;
	}

	void InstallLightingHooks()
	{
		InstallStreetSunHooks();
		REL::Relocation<std::uintptr_t> site{ REL::RelocationID(100520, 107245), REL::Relocate(0xC37, 0xD26) };
		Hooks::RequireCall(site.address(), REL::RelocationID(98984, 105637), "native backend: SSAO composite's fog");
		CompositeFogHook::func = SKSE::GetTrampoline().write_call<5>(site.address(), CompositeFogHook::Thunk);
		REL::Relocation<std::uintptr_t> snowSite{ REL::RelocationID(100424, 107142), REL::Relocate(0x1F0, 0x21D) };
		Hooks::RequireCall(snowSite.address(), REL::RelocationID(100537, 107267), "native backend: snow's subsurface scattering");
		SnowSSSHook::func = SKSE::GetTrampoline().write_call<5>(snowSite.address(), SnowSSSHook::Thunk);
	}

	void SetMergedFog(const float* a_fog)
	{
		std::scoped_lock lock(lightingLock);
		if (a_fog) {
			std::array<float, 10> values;
			std::copy_n(a_fog, values.size(), values.begin());
			mergedFog = values;
		} else {
			mergedFog.reset();
		}
	}

	json DescribeLighting()
	{
		bool own = false;
		bool fog = false;
		{
			std::scoped_lock lock(lightingLock);
			own = mergedLighting.has_value();
			fog = mergedFog.has_value();
		}
		return {
			{ "mergedOwnLighting", own },
			{ "portalPasses", stats.portalPasses },
			{ "mergedPasses", stats.mergedPasses },
			{ "lightsGiven", stats.lightsGiven },
			{ "ownLightPasses", stats.ownLight },
			{ "mergedFog", fog },
			{ "ownFogPasses", stats.ownFog },
		};
	}
}
