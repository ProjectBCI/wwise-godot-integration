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
inline int64_t host_ticks_to_usec(uint64_t ticks)
{
	static mach_timebase_info_data_t tb = [] { mach_timebase_info_data_t t{}; mach_timebase_info(&t); return t; }();
	return mach_to_usec(ticks, tb.numer, tb.denom);
}

inline int64_t host_now_usec()
{
	return host_ticks_to_usec(mach_absolute_time());
}
#endif

// One writer (the Core Audio render thread), one reader (the Wwise audio
// thread): a frames/host-time pair published with a sequence number, so the
// reader never mixes halves of two publishes. Same benign-race pattern as
// BCIClockSinkRing.h (the plain copy is fenced and re-checked).
struct PosStamp
{
	std::atomic<uint64_t> seq{ 0 };   // odd while being written, 0 = never
	int64_t frames = 0;
	int64_t host_usec = 0;

	void publish(int64_t in_frames, int64_t in_host_usec)
	{
		const uint64_t s = seq.load(std::memory_order_relaxed);
		seq.store(s + 1, std::memory_order_release);
		std::atomic_thread_fence(std::memory_order_release);
		frames = in_frames;
		host_usec = in_host_usec;
		seq.store(s + 2, std::memory_order_release);
	}

	bool read(int64_t& out_frames, int64_t& out_host_usec) const
	{
		for (int tries = 0; tries < 4; tries++)
		{
			const uint64_t a = seq.load(std::memory_order_acquire);
			if (a == 0)
				return false;
			if (a & 1)
				continue;
			const int64_t f = frames;
			const int64_t h = host_usec;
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
