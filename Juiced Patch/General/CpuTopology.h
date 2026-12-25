#pragma once
#include <cstdint>
#include <vector>

// Knows which cores share the big L3 (AMD X3D) and keeps the game's busiest threads on separate cores of it.
namespace CpuTopology
{
	struct LogicalCpu {
		uint32_t setId = 0;      // Windows CPU set id
		uint16_t group = 0;
		uint8_t number = 0;      // logical processor inside the group
		uint8_t core = 0;        // same value = SMT siblings
		uint8_t efficiency = 0;  // higher = faster core (Intel hybrid)
		int cache = -1;          // index of the L3 it belongs to
		uint32_t cacheBytes = 0;
	};

	struct Plan {
		bool restrict = false;           // only when one L3 is clearly bigger than the others
		uint32_t cacheBytes = 0;         // the L3 the game runs on
		int cacheCount = 0;
		std::vector<uint32_t> setIds;    // every cpu of that L3
		std::vector<LogicalCpu> cores;   // one logical cpu per physical core, fastest ones only
	};

	Plan MakePlan(const std::vector<LogicalCpu>& cpus);
	std::vector<LogicalCpu> ReadCpus();
	void Init();
}
