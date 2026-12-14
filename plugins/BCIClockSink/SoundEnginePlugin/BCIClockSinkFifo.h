#pragma once
// ProjectBCI (BROKE-301): lock-free single-producer single-consumer FIFO of
// interleaved float frames for the macOS BCI Clock Sink. The producer is the
// Wwise audio thread (Consume / OnFrameEnd), the consumer the Core Audio
// render callback. Storage is owned by the caller (the Wwise plug-in allocator).
#include <atomic>
#include <cstdint>
#include <cstring>

namespace bci_clock_sink
{
class Fifo
{
public:
	Fifo(float* in_storage, uint32_t in_capacity_frames, uint32_t in_channels)
		: m_data(in_storage), m_cap(in_capacity_frames), m_ch(in_channels) {}

	// Safe from any thread: m_read is loaded first, so the later m_write can
	// only be ahead of it; a stale m_read can overstate the fill, so clamp.
	uint32_t size() const
	{
		const uint64_t r = m_read.load(std::memory_order_acquire);
		const uint64_t w = m_write.load(std::memory_order_acquire);
		const uint64_t n = w - r;
		return n > m_cap ? m_cap : (uint32_t)n;
	}

	uint32_t space() const { return m_cap - size(); }

	// Producer. channels[c] is the c-th source channel (deinterleaved), for
	// c < num_src; FIFO channels past num_src are written as silence, and
	// source channels past the FIFO's channel count are dropped (the sink sets
	// its own channel config, so Wwise downmixes before Consume). Gain ramps
	// linearly: frame f gets g0 + dg * f. Returns the frames written (at most
	// space()); a truncated push drops the newest frames, so callers count
	// only the returned frames.
	uint32_t push_deinterleaved(const float* const* channels, uint32_t num_src, uint32_t frames, float g0, float dg)
	{
		const uint64_t w = m_write.load(std::memory_order_relaxed);
		const uint64_t r = m_read.load(std::memory_order_acquire);
		const uint32_t free_frames = m_cap - (uint32_t)(w - r);
		const uint32_t n = frames < free_frames ? frames : free_frames;
		for (uint32_t f = 0; f < n; f++)
		{
			float* dst = m_data + ((w + f) % m_cap) * m_ch;
			const float g = g0 + dg * (float)f;
			for (uint32_t c = 0; c < m_ch; c++)
				dst[c] = c < num_src ? channels[c][f] * g : 0.0f;
		}
		m_write.store(w + n, std::memory_order_release);
		return n;
	}

	// Producer: n frames of silence. Returns the frames written.
	uint32_t push_silence(uint32_t frames)
	{
		const uint64_t w = m_write.load(std::memory_order_relaxed);
		const uint64_t r = m_read.load(std::memory_order_acquire);
		const uint32_t free_frames = m_cap - (uint32_t)(w - r);
		const uint32_t n = frames < free_frames ? frames : free_frames;
		for (uint32_t f = 0; f < n; f++)
			std::memset(m_data + ((w + f) % m_cap) * m_ch, 0, sizeof(float) * m_ch);
		m_write.store(w + n, std::memory_order_release);
		return n;
	}

	// Consumer: up to `frames` interleaved frames into out. Returns the frames
	// copied; the caller zero-fills the rest.
	uint32_t pop(float* out, uint32_t frames)
	{
		const uint64_t r = m_read.load(std::memory_order_relaxed);
		const uint64_t w = m_write.load(std::memory_order_acquire);
		const uint32_t avail = (uint32_t)(w - r);
		const uint32_t n = frames < avail ? frames : avail;
		for (uint32_t f = 0; f < n; f++)
			std::memcpy(out + f * m_ch, m_data + ((r + f) % m_cap) * m_ch, sizeof(float) * m_ch);
		m_read.store(r + n, std::memory_order_release);
		return n;
	}

private:
	float* m_data;
	uint32_t m_cap;
	uint32_t m_ch;
	std::atomic<uint64_t> m_write{ 0 };
	std::atomic<uint64_t> m_read{ 0 };
};
} // namespace bci_clock_sink
