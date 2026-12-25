#include "CrowdDensity.h"

#include <windows.h>
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <safetyhook.hpp>

#include "../FileLogger.h"
#include "../GameConfig.h"
#include "../Patcher/patch.h"
#include "../Render/Render3D.h"

namespace CrowdDensity
{
	// The game shares its distance constants between unrelated systems, so the operands are pointed at these instead.
	static double maxSpawnDistSq = 115.0 * 115.0;    // was 90 m
	static float visibleSpawnDistSq = 95.f * 95.f;   // was 70 m: nearer than this nobody spawns in plain sight
	static float occludedSpawnDistSq = 25.f * 25.f;  // was 10 m: on screen but behind something
	static float despawnDistSq = 120.f * 120.f;      // was 90 m
	static double pathSearchRadius = 90.0;           // was 70 m
	static double viewEdgeSpawnRadius = 115.0;       // was 90 m
	static double distantPedSpawnDist = 135.0;       // was 110 m
	static double distantPedDespawnDist = 115.0;     // was 90 m

	static float maxLocalDensity = 0.012f;           // was 0.003 people per square metre, less than 4 within 20 m

	struct Expected {
		uintptr_t address;
		uint8_t size;
		uint8_t bytes[8];
	};

	// Every instruction touched below. If one differs this isn't the exe the offsets were taken from.
	static const Expected expected[] = {
		{ 0x009371F2, 3, { 0x8D, 0x70, 0x1A } },
		{ 0x009371FB, 5, { 0xBE, 0x1A, 0x00, 0x00, 0x00 } },
		{ 0x00937A52, 3, { 0x8D, 0x70, 0x1A } },
		{ 0x00937A5B, 5, { 0xBE, 0x1A, 0x00, 0x00, 0x00 } },
		{ 0x009380FD, 3, { 0x8D, 0x58, 0x1A } },
		{ 0x0093D270, 5, { 0xB8, 0x1A, 0x00, 0x00, 0x00 } },
		{ 0x0093D2C3, 5, { 0xB8, 0x0C, 0x00, 0x00, 0x00 } },
		{ 0x00937FDF, 5, { 0xB8, 0x4B, 0x00, 0x00, 0x00 } },
		{ 0x00929111, 5, { 0xBF, 0x4B, 0x00, 0x00, 0x00 } },
		{ 0x00929166, 3, { 0x83, 0xC1, 0x4B } },
		{ 0x00929291, 5, { 0xB8, 0x22, 0x00, 0x00, 0x00 } },
		{ 0x00929297, 3, { 0x8D, 0x70, 0xF2 } },
		{ 0x0092929C, 6, { 0x8D, 0x70, 0xE4, 0x8D, 0x41, 0x2E } },
		{ 0x00938265, 8, { 0x3B, 0xC3, 0x0F, 0x8E, 0xAE, 0x00, 0x00, 0x00 } },
		{ 0x0093640B, 6, { 0xD8, 0x1D, 0x9C, 0x82, 0xE8, 0x00 } },
		{ 0x0093637F, 6, { 0xDC, 0x15, 0x70, 0xC6, 0xE5, 0x00 } },
		{ 0x00936142, 6, { 0xD9, 0x05, 0x0C, 0xCB, 0xE5, 0x00 } },
		{ 0x009361D3, 6, { 0xD9, 0x05, 0x54, 0x0C, 0xDD, 0x00 } },
		{ 0x009383CC, 6, { 0xD9, 0x05, 0x04, 0xCB, 0xE5, 0x00 } },
		{ 0x00937EDE, 6, { 0xDC, 0x0D, 0x78, 0xC6, 0xE5, 0x00 } },
		{ 0x00937422, 6, { 0xDC, 0x0D, 0x78, 0xC6, 0xE5, 0x00 } },
		{ 0x00936B4E, 6, { 0xDC, 0x0D, 0xC8, 0xC6, 0xE5, 0x00 } },
		{ 0x00B7CE4C, 6, { 0xDD, 0x05, 0xB8, 0xCB, 0xE5, 0x00 } },
		{ 0x00B7CE66, 6, { 0xDC, 0x0D, 0xC8, 0xC6, 0xE5, 0x00 } },
		{ 0x00E88A1C, 4, { 0x0C, 0x00, 0x00, 0x00 } },
	};

	static bool IsKnownExe() {
		for (const auto& e : expected) {
			if (memcmp((const void*)e.address, e.bytes, e.size) != 0) {
				Logger::TypedLog(CHN_MOD, "CrowdedCity: unexpected bytes at 0x{:X}, leaving the crowd alone.\n", (unsigned int)e.address);
				return false;
			}
		}
		return true;
	}

	static void Redirect(uintptr_t operand, const volatile void* target) {
		patchDWord((void*)operand, (uint32_t)(uintptr_t)target);
	}

	void Init()
	{
		if (!GameConfig::GetValue("Gameplay", "CrowdedCity", 0, "More pedestrians and traffic, spawning further away. Costs CPU time; set to 0 for the original amounts."))
			return;
		// Stored in 8 bit operands, which is where the upper limits come from. The game has 150 NPC and 32 vehicle slots in total.
		const int total = std::clamp((int)GameConfig::GetValue("Gameplay", "CrowdedCityMaxNPCs", 120, "All NPCs together, 75-127. Default game value: 75"), 75, 127);
		const int peds = std::clamp((int)GameConfig::GetValue("Gameplay", "CrowdedCityPeds", 80, "Ambient pedestrians around you, 26-100. Default game value: 26"), 26, (std::min)(100, total - 20));
		const int vehicles = std::clamp((int)GameConfig::GetValue("Gameplay", "CrowdedCityVehicles", 20, "Moving traffic around you, 12-24. Default game value: 12"), 12, 24);

		if (!IsKnownExe())
			return;

		// Ambient pedestrian target. Co-op with a second player and versus modes use other operands and keep their values.
		patchByte((void*)(0x009371F2 + 2), (uint8_t)peds);
		patchDWord((void*)(0x009371FB + 1), peds);
		patchByte((void*)(0x00937A52 + 2), (uint8_t)peds);
		patchDWord((void*)(0x00937A5B + 1), peds);
		patchByte((void*)(0x009380FD + 2), (uint8_t)peds);
		patchDWord((void*)(0x0093D270 + 1), peds);

		// Ambient traffic target and the matching slots of the "ambient vehicle" category.
		patchDWord((void*)(0x0093D2C3 + 1), vehicles);
		patchDWord((void*)0x00E88A1C, vehicles);

		// Total NPC budget.
		patchDWord((void*)(0x00937FDF + 1), total);
		patchDWord((void*)(0x00929111 + 1), total);
		patchByte((void*)(0x00929166 + 2), (uint8_t)total);

		// Per-category NPC limits, recalculated by 0x929280: walkers, then drivers as an offset from the walkers.
		const int walkers = (std::max)(48, peds + 8);
		const int drivers = vehicles + vehicles / 2;
		patchDWord((void*)(0x00929291 + 1), walkers);
		patchByte((void*)(0x00929297 + 2), (uint8_t)(int8_t)(drivers - walkers));
		patchByte((void*)(0x0092929C + 2), (uint8_t)(int8_t)(6 - walkers)); // indoors
		patchByte((void*)(0x0092929F + 2), (uint8_t)(walkers - 2));         // indoors, added to 2

		// Spawns are refused where people already stand this close together.
		Redirect(0x0093640B + 2, &maxLocalDensity);

		// Only a few spawn attempts per frame, otherwise a target that can't be reached costs 3 * peds attempts every frame.
		static auto limit_attempts = safetyhook::create_mid(0x00938265, [](SafetyHookContext& ctx) {
			if ((int)ctx.eax > 6)
				ctx.eax = 6;
			});

		Redirect(0x0093637F + 2, &maxSpawnDistSq);
		Redirect(0x00936142 + 2, &visibleSpawnDistSq);
		Redirect(0x009361D3 + 2, &occludedSpawnDistSq);
		Redirect(0x009383CC + 2, &despawnDistSq);
		Redirect(0x00937EDE + 2, &pathSearchRadius);
		Redirect(0x00937422 + 2, &pathSearchRadius);
		Redirect(0x00936B4E + 2, &viewEdgeSpawnRadius);
		Redirect(0x00B7CE4C + 2, &distantPedSpawnDist);
		Redirect(0x00B7CE66 + 2, &distantPedDespawnDist);

		// ImprovedNPCDespawnRange keeps cars for 250 m; they would use up the traffic slots behind the player.
		Render3D::NPCDespawnDistance = despawnDistSq;
		Render3D::VehicleDespawnDistance = 170.f;

		Logger::TypedLog(CHN_MOD, "CrowdedCity: {} pedestrians, {} vehicles, {} NPCs in total.\n", peds, vehicles, total);
	}
}
