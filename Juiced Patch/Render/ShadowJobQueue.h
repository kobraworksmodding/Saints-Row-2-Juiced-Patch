#pragma once
#include <windows.h>
#include <atomic>

// Hands a batch of jobs to the shadow threads. The render thread has nothing else to do until they're all done, so what matters
// is how fast they start: they get woken up before the batch is ready, look out for it for a moment and only sleep if it doesn't come.
class ShadowJobQueue
{
public:
	// a batch is on its way
	void Wake() {
		wakes.fetch_add(1, std::memory_order_release);
		wakes.notify_all();
	}

	// render thread, returns once every job is done. Workers take them last to first
	void Run(LONG count) {
		if (count <= 0)
			return;
		running.store(count, std::memory_order_relaxed);
		left.store(count, std::memory_order_release);
		Wake();
		for (int spins = 1; running.load(std::memory_order_acquire) > 0; ++spins) {
			if (spins % 256 == 0)
				SwitchToThread(); // in case a worker needs this core
			else
				YieldProcessor();
		}
	}

	// worker, returns the job to do or -1 when it's time to quit. Done() has to follow each one
	LONG Take() {
		for (;;) {
			const unsigned seen = wakes.load(std::memory_order_acquire);
			for (int spins = 0; spins < SpinCount; ++spins) {
				if (stop.load(std::memory_order_relaxed))
					return -1;
				LONG jobs = left.load(std::memory_order_acquire);
				while (jobs > 0)
					if (left.compare_exchange_weak(jobs, jobs - 1, std::memory_order_acq_rel))
						return jobs - 1;
				YieldProcessor();
			}
			wakes.wait(seen, std::memory_order_acquire);
		}
	}

	void Done() { running.fetch_sub(1, std::memory_order_acq_rel); }

	void Stop() {
		stop = true;
		Wake();
	}

private:
	static constexpr int SpinCount = 1000; // some tens of microseconds

	alignas(64) std::atomic<LONG> left = 0;    // not taken yet
	alignas(64) std::atomic<LONG> running = 0; // not finished yet
	alignas(64) std::atomic<unsigned> wakes = 0;
	std::atomic<bool> stop = false;
};
