// Random utilities for safe, reusable randomness across the project
#pragma once

#include <chrono>
#include <cstdint>
#include <random>
#include <string>
#include <string_view>
#include <thread>

namespace util {
	class Random {
	public:
		static inline std::mt19937_64& engine() {
			thread_local std::mt19937_64 rng;
			thread_local bool initialized = false;
			if (!initialized) {
				std::uint64_t seed = 0;
				try {
					std::random_device rd;
					seed ^= static_cast<std::uint64_t>(rd());
					seed ^= (static_cast<std::uint64_t>(rd()) << 32);
				}
				catch (...) {
					// Fallback: combine time and address entropy
				}
				seed ^= static_cast<std::uint64_t>(
					std::chrono::high_resolution_clock::now().time_since_epoch().count());
				seed ^= reinterpret_cast<std::uintptr_t>(&seed);
				seed ^= static_cast<std::uint64_t>(std::hash<std::thread::id>{}(std::this_thread::get_id()));
				rng.seed(seed);
				initialized = true;
			}
			return rng;
		}

		// Makes this thread's sequence reproducible (headless tests and traces).
		static inline void seed(std::uint64_t value) {
			engine().seed(value);
		}

		// Uniform value in [0, range), range >= 1. std::uniform_int_distribution
		// maps engine output differently in each standard library, so seeded
		// sequences (power-on RAM, headless traces) would differ between MSVC,
		// libc++ (Android) and libstdc++. This is the mapping of MSVC's
		// distribution for a 64-bit engine (Lemire's method, _Rng_from_urng_v2):
		// the high word of x * range, redrawing x while the low word is below
		// (2^64 - range) mod range. core-check compares it with MSVC's.
		static inline std::uint64_t below(std::mt19937_64& rng, std::uint64_t range) {
			std::uint64_t low;
			std::uint64_t high = MultiplyWide(rng(), range, low);
			if (low < range) {
				const std::uint64_t threshold = (0 - range) % range;
				while (low < threshold) high = MultiplyWide(rng(), range, low);
			}
			return high;
		}

		static inline void fillRandomBytes(std::uint8_t* buffer, std::size_t size) {
			auto& rng = engine();
			for (std::size_t i = 0; i < size; ++i) {
				buffer[i] = static_cast<std::uint8_t>(below(rng, 256));
			}
		}
		template <class T>
		static inline T getRandomObject() {
			T d;
			fillRandomBytes((std::uint8_t*)&d, sizeof(d));
			return d;
		}

		static inline std::uint32_t uniform_uint32(std::uint32_t min_inclusive, std::uint32_t max_inclusive) {
			auto& rng = engine();
			if (max_inclusive - min_inclusive == UINT32_MAX)
				return static_cast<std::uint32_t>(rng()); // MSVC takes the low bits of one draw
			return min_inclusive + static_cast<std::uint32_t>(below(rng, std::uint64_t(max_inclusive - min_inclusive) + 1));
		}

		static inline std::string random_string(std::size_t length, std::string_view charset = "0123456789abcdefghijklmnopqrstuvwxyz") {
			if (charset.empty() || length == 0)
				return std::string();
			std::string out;
			out.resize(length);
			auto& rng = engine();
			for (std::size_t i = 0; i < length; ++i) {
				out[i] = charset[static_cast<std::size_t>(below(rng, charset.size()))];
			}
			return out;
		}

	private:
		// 64 x 64 -> 128-bit product: returns the high word, low word in low.
		static inline std::uint64_t MultiplyWide(std::uint64_t a, std::uint64_t b, std::uint64_t& low) {
#if defined(__SIZEOF_INT128__)
			const unsigned __int128 product = static_cast<unsigned __int128>(a) * b;
			low = static_cast<std::uint64_t>(product);
			return static_cast<std::uint64_t>(product >> 64);
#else
			const std::uint64_t a0 = a & 0xFFFFFFFFu, a1 = a >> 32, b0 = b & 0xFFFFFFFFu, b1 = b >> 32;
			const std::uint64_t p00 = a0 * b0, p01 = a0 * b1, p10 = a1 * b0, p11 = a1 * b1;
			const std::uint64_t middle = (p00 >> 32) + (p01 & 0xFFFFFFFFu) + (p10 & 0xFFFFFFFFu);
			low = (middle << 32) | (p00 & 0xFFFFFFFFu);
			return p11 + (p01 >> 32) + (p10 >> 32) + (middle >> 32);
#endif
		}
	};
} // namespace util
