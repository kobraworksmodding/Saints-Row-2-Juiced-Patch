#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#define NOMINMAX
#undef _WIN32_WINNT
#undef WINVER
#define _WIN32_WINNT 0x0A00 // for the CPU set structures, the functions are looked up at runtime
#define WINVER 0x0A00
#include <windows.h>
#include <tlhelp32.h>
#include <algorithm>
#include <map>
#include <set>
#include <thread>
#include "CpuTopology.h"
#ifndef CPUTOPOLOGY_TEST
#include "../FileLogger.h"
#include "../GameConfig.h"
#endif

namespace CpuTopology
{
	using GetSystemCpuSetInformation_t = BOOL(WINAPI*)(PSYSTEM_CPU_SET_INFORMATION, ULONG, PULONG, HANDLE, ULONG);
	using SetProcessDefaultCpuSets_t = BOOL(WINAPI*)(HANDLE, const ULONG*, ULONG);
	using GetLogicalProcessorInformationEx_t = BOOL(WINAPI*)(LOGICAL_PROCESSOR_RELATIONSHIP, PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX, PDWORD);

	template <typename T>
	static T Kernel(const char* name)
	{
		return reinterpret_cast<T>(reinterpret_cast<void*>(GetProcAddress(GetModuleHandleA("kernel32.dll"), name)));
	}

	std::vector<LogicalCpu> ReadCpus()
	{
		std::vector<LogicalCpu> cpus;
		const auto getSets = Kernel<GetSystemCpuSetInformation_t>("GetSystemCpuSetInformation");
		const auto getInfo = Kernel<GetLogicalProcessorInformationEx_t>("GetLogicalProcessorInformationEx");
		if (!getSets || !getInfo)
			return cpus; // before Windows 10

		ULONG size = 0;
		getSets(nullptr, 0, &size, GetCurrentProcess(), 0);
		std::vector<BYTE> buffer(size);
		if (!size || !getSets(reinterpret_cast<PSYSTEM_CPU_SET_INFORMATION>(buffer.data()), size, &size, GetCurrentProcess(), 0))
			return cpus;
		for (ULONG at = 0; at < size;) {
			const auto* info = reinterpret_cast<const SYSTEM_CPU_SET_INFORMATION*>(buffer.data() + at);
			if (!info->Size)
				break;
			if (info->Type == CpuSetInformation) {
				LogicalCpu cpu;
				cpu.setId = info->CpuSet.Id;
				cpu.group = info->CpuSet.Group;
				cpu.number = info->CpuSet.LogicalProcessorIndex;
				cpu.core = info->CpuSet.CoreIndex;
				cpu.efficiency = info->CpuSet.EfficiencyClass;
				cpus.push_back(cpu);
			}
			at += info->Size;
		}

		DWORD bytes = 0;
		getInfo(RelationCache, nullptr, &bytes);
		buffer.assign(bytes, 0);
		if (!bytes || !getInfo(RelationCache, reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(buffer.data()), &bytes))
			return {};
		int index = 0;
		for (DWORD at = 0; at < bytes;) {
			const auto* info = reinterpret_cast<const SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX*>(buffer.data() + at);
			if (!info->Size)
				break;
			if (info->Relationship == RelationCache && info->Cache.Level == 3) {
				for (auto& cpu : cpus) {
					// a 32-bit process gets a 32-bit mask, processors above that keep "no L3 known"
					if (cpu.group == info->Cache.GroupMask.Group && cpu.number < sizeof(KAFFINITY) * 8 &&
						(info->Cache.GroupMask.Mask >> cpu.number) & 1) {
						cpu.cache = index;
						cpu.cacheBytes = info->Cache.CacheSize;
					}
				}
				++index;
			}
			at += info->Size;
		}
		return cpus;
	}

	Plan MakePlan(const std::vector<LogicalCpu>& cpus)
	{
		struct Cache { uint32_t bytes = 0; std::set<std::pair<int, int>> cores; };
		Plan plan;
		std::map<int, Cache> caches;
		for (const auto& cpu : cpus) {
			if (cpu.cache < 0)
				continue;
			caches[cpu.cache].bytes = cpu.cacheBytes;
			caches[cpu.cache].cores.insert({ cpu.group, cpu.core });
		}
		if (caches.empty())
			return plan;
		plan.cacheCount = static_cast<int>(caches.size());

		int best = caches.begin()->first;
		uint32_t smallest = UINT32_MAX;
		for (const auto& [id, cache] : caches) {
			if (cache.bytes > caches[best].bytes)
				best = id;
			smallest = std::min(smallest, cache.bytes);
		}
		plan.cacheBytes = caches[best].bytes;
		// 7900X3D / 7950X3D / 9950X3D: one CCD has 96 MB and the other 32. The game keeps ~7 threads
		// busy, a smaller cluster (mobile chips with 4 fast cores) would only get crowded.
		plan.restrict = caches.size() > 1 && plan.cacheBytes / 2 >= smallest && caches[best].cores.size() >= 6;

		uint8_t fastest = 0;
		for (const auto& cpu : cpus)
			if (cpu.cache == best)
				fastest = std::max(fastest, cpu.efficiency);
		std::set<std::pair<int, int>> seen;
		for (const auto& cpu : cpus) {
			if (cpu.cache != best)
				continue;
			plan.setIds.push_back(cpu.setId);
			if (cpu.efficiency == fastest && seen.insert({ cpu.group, cpu.core }).second)
				plan.cores.push_back(cpu);
		}
		return plan;
	}

#ifndef CPUTOPOLOGY_TEST
	static uint64_t ThreadTime(HANDLE thread)
	{
		FILETIME created, exited, kernel, user;
		if (!GetThreadTimes(thread, &created, &exited, &kernel, &user))
			return 0;
		return ((uint64_t(kernel.dwHighDateTime) << 32) | kernel.dwLowDateTime) +
			((uint64_t(user.dwHighDateTime) << 32) | user.dwLowDateTime);
	}

	// Gives every busy thread (sim, render, d3d, driver, shadow jobs) an ideal core of its own, so two of
	// them don't end up as SMT siblings fighting for one core. It's a hint, the scheduler can still move them.
	static void PlaceBusyThreads(std::vector<LogicalCpu> cores)
	{
		constexpr DWORD kInterval = 5000;
		constexpr uint64_t kBusy = uint64_t(kInterval) * 10000 / 5; // a fifth of a core
		std::map<DWORD, uint64_t> times;
		std::map<DWORD, size_t> placed;
		bool logged = false;
		for (;;) {
			Sleep(kInterval);
			std::map<DWORD, uint64_t> now;
			std::vector<std::pair<uint64_t, DWORD>> busy;
			const HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
			if (snapshot == INVALID_HANDLE_VALUE)
				continue;
			THREADENTRY32 entry{ sizeof(entry) };
			for (BOOL ok = Thread32First(snapshot, &entry); ok; ok = Thread32Next(snapshot, &entry)) {
				if (entry.th32OwnerProcessID != GetCurrentProcessId())
					continue;
				const HANDLE thread = OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, entry.th32ThreadID);
				if (!thread)
					continue;
				const uint64_t total = ThreadTime(thread);
				CloseHandle(thread);
				now[entry.th32ThreadID] = total;
				const auto last = times.find(entry.th32ThreadID);
				if (last != times.end() && total > last->second && total - last->second > kBusy)
					busy.push_back({ total - last->second, entry.th32ThreadID });
			}
			CloseHandle(snapshot);
			times = std::move(now);
			std::erase_if(placed, [&](const auto& item) { return !times.contains(item.first); });

			std::sort(busy.rbegin(), busy.rend());
			if (busy.size() > cores.size())
				busy.resize(cores.size());
			for (const auto& [used, id] : busy) {
				if (placed.contains(id))
					continue;
				std::vector<int> load(cores.size());
				for (const auto& [other, core] : placed)
					if (std::any_of(busy.begin(), busy.end(), [&](const auto& b) { return b.second == other; }))
						++load[core];
				// from the last core down, the first one also takes most interrupts
				size_t pick = cores.size() - 1;
				for (size_t i = cores.size(); i-- > 0;)
					if (load[i] < load[pick])
						pick = i;
				const HANDLE thread = OpenThread(THREAD_SET_INFORMATION, FALSE, id);
				if (!thread)
					continue;
				PROCESSOR_NUMBER ideal{ cores[pick].group, cores[pick].number, 0 };
				if (SetThreadIdealProcessorEx(thread, &ideal, nullptr))
					placed[id] = pick;
				CloseHandle(thread);
			}
			if (!logged && busy.size() > 2) {
				logged = true;
				for (const auto& [used, id] : busy)
					if (placed.contains(id))
						Logger::TypedLog("CPU", "Thread {} ({}% of a core) prefers CPU {}\n", id, used / (kInterval * 100), cores[placed[id]].number);
			}
		}
	}

	void Init()
	{
		if (!GameConfig::GetValue("Debug", "CacheAwareThreads", 1, "Finds the cores with the biggest L3 cache (AMD X3D). On chips where only half of the cores have it (7950X3D, 9950X3D...) the game stays on those, and the busiest threads get a core each on every CPU."))
			return;
		const auto cpus = ReadCpus();
		const Plan plan = MakePlan(cpus);
		if (plan.cores.empty()) {
			Logger::TypedLog("CPU", "Couldn't read the CPU cache layout, leaving threads alone.\n");
			return;
		}
		Logger::TypedLog("CPU", "{} logical CPUs, {} L3 cache(s), using the {} MB one with {} cores.\n",
			cpus.size(), plan.cacheCount, plan.cacheBytes >> 20, plan.cores.size());

		DWORD_PTR process = 0, system = 0;
		if (GetProcessAffinityMask(GetCurrentProcess(), &process, &system) && process != system) {
			Logger::TypedLog("CPU", "Affinity was already set from outside, leaving threads alone.\n");
			return;
		}
		if (plan.restrict) {
			const auto setDefault = Kernel<SetProcessDefaultCpuSets_t>("SetProcessDefaultCpuSets");
			std::vector<ULONG> ids(plan.setIds.begin(), plan.setIds.end());
			const bool ok = setDefault && setDefault(GetCurrentProcess(), ids.data(), static_cast<ULONG>(ids.size()));
			Logger::TypedLog("CPU", "Keeping the game on the big cache: {}\n", ok ? "OK" : "failed");
		}
		if (plan.cores.size() >= 4) {
			std::thread worker(PlaceBusyThreads, plan.cores);
			SetThreadPriority(worker.native_handle(), THREAD_PRIORITY_LOWEST);
			worker.detach();
		}
	}
#endif
}
