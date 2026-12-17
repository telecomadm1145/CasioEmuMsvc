#pragma once

#include <condition_variable>
#include <mutex>
#include <queue>
#include <thread>

namespace casioemu {
	// A waiting execution or debugger thread cannot be repeatedly barged by
	// the previous owner. The current thread may recursively acquire the lock.
	class FairRecursiveMutex {
		std::mutex m;
		std::thread::id holding;
		int recursive_count;
		std::queue<std::condition_variable> waiting;

	public:
		FairRecursiveMutex();
		~FairRecursiveMutex();
		void lock();
		void unlock();
	};
} // namespace casioemu
