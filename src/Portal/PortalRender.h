#pragma once

// Draws the active portal (Portal::Manager) every frame, inside the engine's own frame: right
// after the world is drawn, the remote cell is rendered from the main camera mirrored through the
// door pair (same cull -> submit sequence as the engine's menu-3D renderer, ID 52727), and that
// image is put into the scene at the source door, depth-tested, so the rest of the frame (first
// person, post-processing, UI) treats it like any other part of the world.
namespace Portal::Render
{
	// Once, at kDataLoaded (after Community Shaders installed its hooks at the same call sites).
	void Install();
	// Once, at kDataLoaded: the doorway's shaders compiled and its render targets made, behind the
	// startup screen. Made on first use, they took the first doorway of a session (~15 ms
	// compiling, more creating two screen-sized targets), right as the player walked through.
	void Prewarm();

	// Bridge thread: saves the raw portal image of the next rendered frame to a file.
	json RenderToFile(const std::string& a_path);

	// Diagnostics of the last frame a portal was drawn in.
	json LastFrame();
	json ActorCullStats();

	// Diagnostics: the outdoors' light as the last snapshot holds it and as worked out from the weather.
	json OutdoorLightingProbe();

	// The weather outdoors, also while the player is inside, where the sky's can be a mod's indoor
	// copy of it (TrackOutdoorWeather). Null before the first frame drawn.
	[[nodiscard]] RE::TESWeather* OutdoorWeather();
	// In a climate's or a region's weather list: a weather the world picks outdoors.
	[[nodiscard]] bool IsListedWeather(const RE::TESWeather* a_weather);

	// Diagnostics: scale the portal's ambient / directional light, bypass the Community Shaders hook.
	json SetLightDebug(const json& a_settings);

	// Main thread: the actor counts as on screen this frame, whatever the engine's visibility test
	// (ID 40335) decided. That test fails every actor of a space shown behind a door.
	void ShowActor(RE::Actor* a_actor);

	// Rain and snow drawn in the portal pass of an outdoor space (a city gate's), on by default.
	[[nodiscard]] bool Precipitation();
	void               SetPrecipitation(bool a_shown);

	// Diagnostics: the doorway's picture tinted red, to tell whether a flash is in it.
	[[nodiscard]] bool TintDoorway();
	void               SetTintDoorway(bool a_tint);

	// Diagnostics (bridge: portal_switches): parts of the portal's work left out, to find which one
	// causes a whole-screen flash.
	struct DebugSwitches
	{
		bool skipPortalPass = false;        // no portal pass at all
		bool skipComposite = false;         // the pass drawn, the picture not put into the doorway
		bool skipMotion = false;            // no motion vectors for the doorway
		bool skipCommunityShaders = false;  // no hand-over of lighting, clip and IBL to Community Shaders
		bool lateStandIns = false;          // the other doors' doorway pictures drawn after the whole world, as before
	};
	[[nodiscard]] DebugSwitches GetDebugSwitches();
	void                        SetDebugSwitches(const DebugSwitches& a_switches);

	// Render-merge: an interior's directional light and directional ambient as the patched Community
	// Shaders takes them (SeamlessPortal_SetMergedLighting), rotated by a_rotation (the interior's
	// placement in the world). Main thread. a_altitude: for the street (a_cell exterior), its height
	// above its water level at the door (StreetSun).
	[[nodiscard]] std::optional<std::array<float, 19>> MergedLighting(RE::TESObjectCELL* a_cell, const RE::NiMatrix3& a_rotation, float a_altitude);

	// The outdoors' distance fog for the street merged into an interior (the interior's fog,
	// a few thousand units deep and dark, turned the distant mountains black): near, far, power,
	// most it covers, near colour, far colour. From the weather, as WeatherLighting.
	[[nodiscard]] std::optional<std::array<float, 10>> MergedFog();
	// The outdoors' directional ambient for a surface facing a_normal (world), from the weather.
	[[nodiscard]] std::optional<RE::NiColor> OutdoorAmbient(const RE::NiPoint3& a_normal);
	// The light on the street's ground at a_cell (exterior): the outdoor ambient from above and the
	// sun by its height, times a_sunScale (the image space's sunlight scale, as the street is lit).
	// The street's light through a doorway before the street has been measured as drawn.
	// a_altitude as MergedLighting's.
	[[nodiscard]] std::optional<RE::NiColor> StreetGroundLight(RE::TESObjectCELL* a_cell, float a_sunScale, float a_altitude);
	// The same for a room merged into the street: the interior's own fog (its lighting, or its
	// lighting template's where it inherits), laid out as MergedFog.
	[[nodiscard]] std::optional<std::array<float, 10>> CellFog(RE::TESObjectCELL* a_cell);
}
