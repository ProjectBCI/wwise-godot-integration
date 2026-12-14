#pragma once
// ProjectBCI (BROKE-301): platform-neutral time helpers for the BCI Clock Sink.
// Host time is microseconds on the platform's monotonic clock: QPC on Windows,
// mach_absolute_time on macOS. These are the clocks Time.get_ticks_usec() uses,
// so the reader (bci_audio_clock.cpp) only adds a sampled offset.
#include <atomic>
#include <cstdint>

#if defined(__APPLE__)
#include <mach/mach_time.h>
#endif

namespace bci_clock_sink
{
// mach ticks -> microseconds, exact in integers: ticks * numer / denom is ns.
// Split by denom first so 30+ days of ticks never overflow.
inline int64_t mach_to_usec(uint64_t ticks, uint32_t numer, uint32_t denom)
{
	const uint64_t whole = ticks / denom;
	const uint64_t rem = ticks % denom;
	const uint64_t ns = whole * numer + rem * numer / denom;
	return (int64_t)(ns / 1000);
}

inline int64_t frames_to_usec(int64_t frames, double rate)
{
	if (rate <= 0.0)
		return 0;
	return (int64_t)((double)frames * 1000000.0 / rate + 0.5);
}

#if defined(__APPLE__)
// The first call initializes a function-local static (a guarded init plus a
// mach_timebase_info call), which is NOT real-time safe: the sink must call
// host_now_usec() once from Init(), before it starts the render thread.
inline int64_t host_ticks_to_usec(uint64_t ticks)
{
	static const mach_timebase_info_data_t tb = [] {
		mach_timebase_info_data_t t{};
		mach_timebase_info(&t);
		if (t.denom == 0)
		{
			t.numer = 1;
			t.denom = 1;
		}
		return t;
	}();
	return mach_to_usec(ticks, tb.numer, tb.denom);
}

inline int64_t host_now_usec()
{
	return host_ticks_to_usec(mach_absolute_time());
}
#endif

// One writer (the Core Audio render thread), one reader (the Wwise audio
// thread): a frames/host-time pair published with a sequence number, so the
// reader never mixes halves of two publishes. Same seqlock pattern as
// BCIClockSinkRing.h (the copy is fenced and re-checked); the payload fields
// are relaxed atomics so the race is fully defined (clang/TSan clean) while
// still compiling to plain loads/stores.
struct PosStamp
{
	std::atomic<uint64_t> seq{ 0 };   // odd while being written, 0 = never
	std::atomic<int64_t> frames{ 0 };
	std::atomic<int64_t> host_usec{ 0 };

	void publish(int64_t in_frames, int64_t in_host_usec)
	{
		const uint64_t s = seq.load(std::memory_order_relaxed);
		seq.store(s + 1, std::memory_order_release);
		std::atomic_thread_fence(std::memory_order_release);
		frames.store(in_frames, std::memory_order_relaxed);
		host_usec.store(in_host_usec, std::memory_order_relaxed);
		seq.store(s + 2, std::memory_order_release);
	}

	// Returns false if nothing was ever published OR the reader lost the race
	// with the writer on every try; either way the caller keeps its previous
	// value.
	bool read(int64_t& out_frames, int64_t& out_host_usec) const
	{
		for (int tries = 0; tries < 4; tries++)
		{
			const uint64_t a = seq.load(std::memory_order_acquire);
			if (a == 0)
				return false;
			if (a & 1)
				continue;
			const int64_t f = frames.load(std::memory_order_relaxed);
			const int64_t h = host_usec.load(std::memory_order_relaxed);
			std::atomic_thread_fence(std::memory_order_acquire);
			if (seq.load(std::memory_order_relaxed) == a)
			{
				out_frames = f;
				out_host_usec = h;
				return true;
			}
		}
		return false;
	}
};
} // namespace bci_clock_sink
