#pragma once
// ProjectBCI (BROKE-296): BCI Clock Sink rows. One writer (the Wwise audio
// thread, in OnFrameEnd), any number of readers (the game's main thread) via
// snapshot(). Fixed-size circular buffer; each slot carries a sequence number
// so a reader can drop a row the writer overwrote while it was being copied.
//
// Notes for readers of this ring:
// - The plain Row copy under the seqlock (push's `s.row = r`, snapshot's
//   `Row r = s.row`) is a deliberate, benign data race. The fences stop the
//   copy being reordered across the sequence checks, and on MSVC x64/ARM64 a
//   torn copy is always caught by the re-check. Formally it is UB in ISO C++.
// - snapshot() silently skips torn or lapped rows, so the rows it returns are
//   not guaranteed to be consecutive frames. Align rows by sample_tick /
//   written_frames; never assume row k+1 is the frame after row k.
// - ring() is a function-local static, so there is one ring per module. It
//   only works when the sink is compiled into the same module as its reader
//   (the BCI_CLOCK_SINK_IN_GAME unity build in the GDExtension), never when
//   the sink is loaded as a separate dynamic Wwise plug-in.
#include <atomic>
#include <cstdint>

namespace bci_clock_sink
{
struct Row
{
	int64_t session;            // sink Init count when this row was written
	int64_t qpc_now;            // QueryPerformanceCounter at OnFrameEnd
	int64_t written_frames;     // frames handed to the device this session
	int64_t padding_frames;     // IAudioClient::GetCurrentPadding
	int64_t device_pos_frames;  // IAudioClock::GetPosition in frames (-1 if failed)
	int64_t device_pos_qpc_100ns; // its QPC stamp, 100 ns units
	int64_t sample_tick;        // AK::SoundEngine::GetSampleTick() at OnFrameEnd
	int32_t starved;            // padding hit 0 since the last frame
	int32_t pad_;
};

constexpr uint32_t CAP = 512;   // ~11 s of 1024-frame buffers at 48 kHz

struct Slot
{
	std::atomic<uint64_t> seq{ 0 };   // odd while being written
	Row row{};
};

struct Ring
{
	Slot slots[CAP];
	std::atomic<uint64_t> head{ 0 };  // rows ever written
	std::atomic<int64_t> session{ 0 };
	std::atomic<int64_t> rate{ 0 };
	std::atomic<int64_t> buffer_frames{ 0 };
	std::atomic<int64_t> init_hresult{ 0 };
	std::atomic<bool> active{ false };   // a sink session is running

	void push(const Row& r)
	{
		const uint64_t h = head.load(std::memory_order_relaxed);
		Slot& s = slots[h % CAP];
		const uint64_t seq = s.seq.load(std::memory_order_relaxed);
		s.seq.store(seq + 1, std::memory_order_release);   // odd: writing
		std::atomic_thread_fence(std::memory_order_release);
		s.row = r;
		s.seq.store(seq + 2, std::memory_order_release);   // even: done
		head.store(h + 1, std::memory_order_release);
	}

	// Copies up to max_rows of the newest rows, oldest first; returns the count.
	// Never more than CAP rows: older indices have been overwritten.
	int snapshot(Row* out, int max_rows) const
	{
		if (max_rows <= 0)
			return 0;
		const uint64_t h = head.load(std::memory_order_acquire);
		uint64_t n = h < (uint64_t)max_rows ? h : (uint64_t)max_rows;
		if (n > CAP)
			n = CAP;
		int got = 0;
		for (uint64_t i = h - n; i < h; i++)
		{
			const Slot& s = slots[i % CAP];
			// Row i is the (i / CAP + 1)-th write into its slot, so a finished
			// row i has exactly this sequence number. Anything else is a write
			// in progress or a later lap of the writer.
			const uint64_t want = 2 * (i / CAP + 1);
			const uint64_t a = s.seq.load(std::memory_order_acquire);
			if (a != want)
				continue;
			Row r = s.row;
			std::atomic_thread_fence(std::memory_order_acquire);
			if (s.seq.load(std::memory_order_relaxed) != a)
				continue;
			out[got++] = r;
		}
		return got;
	}
};

inline Ring& ring()
{
	static Ring r;
	return r;
}
} // namespace bci_clock_sink
