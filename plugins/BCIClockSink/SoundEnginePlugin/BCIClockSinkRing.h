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
#include <cstring>
#include <mutex>

namespace bci_clock_sink
{
// BROKE-323: the output device of one sink session, written once by Init (never
// on the real-time thread) and read by the game's main thread. UTF-8, NUL
// terminated, truncated to fit; "" = unknown.
// - id: Windows IMMDevice::GetId; macOS kAudioDevicePropertyDeviceUID.
// - name: Windows PKEY_Device_FriendlyName; macOS kAudioObjectPropertyName.
// - bus: Windows the PARENT adapter's enumerator (USB, HDAUDIO, BTHENUM,
//   BTHLEDEVICE, ...; never the endpoint's own SWD/MMDEVAPI). macOS the
//   transport type: Bluetooth, BluetoothLE, BuiltIn, USB, HDMI, DisplayPort,
//   Thunderbolt, PCI, FireWire, AirPlay, AVB, Aggregate, Virtual.
// - form_factor: Windows PKEY_AudioEndpoint_FormFactor (Speakers, Headphones,
//   Headset, ...). macOS built-in output only: the data source at Init
//   (Headphones / Speakers).
struct DeviceInfo
{
	int64_t session = 0;   // the sink session this describes; 0 = none yet
	char id[256] = {};
	char name[256] = {};
	char bus[64] = {};
	char form_factor[64] = {};
};

// Copies src (may be null) into a fixed char array, truncated, NUL terminated.
// Truncation may cut a UTF-8 sequence; the reader decodes leniently.
template <size_t N>
inline void copy_str(char (&dst)[N], const char* src)
{
	dst[0] = 0;
	if (!src)
		return;
	std::strncpy(dst, src, N - 1);
	dst[N - 1] = 0;
}

// Windows = WASAPI sink, macOS = Core Audio AUHAL sink (BROKE-301). macOS
// stamps include the output latency (device + safety offset + stream + AU);
// the Windows IAudioClock position does not.
struct Row
{
	int64_t session;            // sink Init count when this row was written
	int64_t qpc_now;            // at OnFrameEnd. Windows: raw QPC ticks. macOS: host (mach) usec x 10. Unread.
	int64_t written_frames;     // frames handed to the device this session (macOS: to the FIFO, incl. prefill/silence)
	int64_t padding_frames;     // Windows: IAudioClient::GetCurrentPadding. macOS: FIFO fill
	int64_t device_pos_frames;  // Windows: IAudioClock::GetPosition in frames. macOS: real FIFO frames pulled
	                            // before the latest render buffer. -1 = no position
	int64_t device_pos_qpc_100ns; // its stamp, 100 ns units. Windows: the position's QPC stamp. macOS: that
	                            // buffer's mHostTime + output latency, host usec x 10. -1 = none
	int64_t sample_tick;        // AK::SoundEngine::GetSampleTick() at OnFrameEnd
	int32_t starved;            // Windows: padding hit 0 since the last frame. macOS: FIFO empty or a render ran short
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

	// BROKE-323. A mutex, not a seqlock: Init writes it once per session and
	// the main thread reads it once per snapshot; neither is real-time.
	void set_device(const DeviceInfo& info)
	{
		std::lock_guard<std::mutex> lock(device_mutex_);
		device_ = info;
	}

	DeviceInfo device() const
	{
		std::lock_guard<std::mutex> lock(device_mutex_);
		return device_;
	}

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

private:
	mutable std::mutex device_mutex_;
	DeviceInfo device_{};
};

inline Ring& ring()
{
	static Ring r;
	return r;
}
} // namespace bci_clock_sink
