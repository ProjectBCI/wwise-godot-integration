// ProjectBCI (BROKE-296): native audio clock. See bci_audio_clock.h and the
// get_audio_clock() entry in doc_classes/Wwise.xml for the snapshot schema.
//
// Two producers write lock-free rings on the Wwise audio thread:
// - the BCI Clock Sink (plugins/BCIClockSink): one row per frame, with the
//   device position and its QPC stamp (bci_clock_sink::ring());
// - on_begin_render below: one row per buffer per tracked playing_id, with
//   the music segment state and the buffer's sample tick.
// snapshot() reads both and converts QPC to Time.get_ticks_usec().
#include "bci_audio_clock.h"
#include "../../../../../plugins/BCIClockSink/SoundEnginePlugin/BCIClockSinkRing.h"

#include <AK/SoundEngine/Common/AkCallback.h>
#include <AK/SoundEngine/Common/AkSoundEngine.h>
#include <atomic>
#include <cstdint>
#include <godot_cpp/classes/time.hpp>
#include <godot_cpp/variant/dictionary.hpp>
#include <godot_cpp/variant/packed_float32_array.hpp>
#include <godot_cpp/variant/packed_int32_array.hpp>
#include <godot_cpp/variant/packed_int64_array.hpp>
#include <vector>
#if defined(_WIN32)
#include <windows.h>
#endif

namespace bci_audio_clock
{
namespace detail
{
constexpr int MAX_TRACKED = 8;
constexpr uint32_t SEG_CAP = 512;   // ~11 s of 1024-frame buffers at 48 kHz

struct SegRow
{
	uint64_t key;          // Track::key when written (generation << 32 | playing_id)
	int64_t sample_tick;   // AK::SoundEngine::GetSampleTick() at BeginRender
	int32_t pos_ms;        // AkSegmentInfo::iCurrentPosition, extrapolate = false
	int32_t active_ms;     // AkSegmentInfo::iActiveDuration
	float beat_s;
	float bar_s;
	int32_t result;        // AKRESULT of GetPlayingSegmentInfo
	int32_t instance;      // segment instance counter (see Track)
};

struct SegSlot
{
	std::atomic<uint64_t> seq{ 0 };   // odd while being written
	SegRow row{};
};

// Same single-writer seqlock ring as bci_clock_sink::Ring (see the notes in
// BCIClockSinkRing.h): head and the slot sequence numbers only ever grow, so a
// reader can require the exact sequence of row i and drop lapped rows.
struct SegRing
{
	SegSlot slots[SEG_CAP];
	std::atomic<uint64_t> head{ 0 };

	void push(const SegRow& r)
	{
		const uint64_t h = head.load(std::memory_order_relaxed);
		SegSlot& s = slots[h % SEG_CAP];
		const uint64_t seq = s.seq.load(std::memory_order_relaxed);
		s.seq.store(seq + 1, std::memory_order_release);
		std::atomic_thread_fence(std::memory_order_release);
		s.row = r;
		s.seq.store(seq + 2, std::memory_order_release);
		head.store(h + 1, std::memory_order_release);
	}

	// Newest rows, oldest first; torn or lapped rows are skipped, so align
	// rows by sample_tick, never by index.
	int snapshot(SegRow* out, int max_rows) const
	{
		if (max_rows <= 0)
			return 0;
		const uint64_t h = head.load(std::memory_order_acquire);
		uint64_t n = h < (uint64_t)max_rows ? h : (uint64_t)max_rows;
		if (n > SEG_CAP)
			n = SEG_CAP;
		int got = 0;
		for (uint64_t i = h - n; i < h; i++)
		{
			const SegSlot& s = slots[i % SEG_CAP];
			// Row i is the (i / SEG_CAP + 1)-th write into its slot.
			const uint64_t want = 2 * (i / SEG_CAP + 1);
			const uint64_t a = s.seq.load(std::memory_order_acquire);
			if (a != want)
				continue;
			SegRow r = s.row;
			std::atomic_thread_fence(std::memory_order_acquire);
			if (s.seq.load(std::memory_order_relaxed) != a)
				continue;
			out[got++] = r;
		}
		return got;
	}
};

struct Track
{
	// generation << 32 | playing_id; 0 = free slot. A new generation on every
	// track() keeps a re-used slot's old rows (and a row the audio thread was
	// still writing for the old id) out of the new id's history: the reader
	// keeps only rows whose key equals the current key. The ring itself is
	// never reset, so its exact-sequence check stays valid.
	std::atomic<uint64_t> key{ 0 };
	SegRing ring;
	// Audio thread only. Reset when the callback sees a new key. The instance
	// counter goes +1 when the position goes backwards or the active duration
	// changes, so a same-length replay is still a new instance.
	uint64_t writer_key = 0;
	int32_t last_pos = 0;
	int32_t last_active = -1;
	int32_t instance = 0;
};

Track g_tracks[MAX_TRACKED];
std::atomic<uint32_t> g_generation{ 0 };
std::atomic<bool> g_registered{ false };

inline uint32_t key_id(uint64_t key) { return (uint32_t)(key & 0xffffffffu); }

void AKSOUNDENGINE_CALL on_begin_render(AkGlobalPluginContextPtr, AkGlobalCallbackLocation, void*)
{
	const int64_t tick = (int64_t)AK::SoundEngine::GetSampleTick();
	for (Track& t : g_tracks)
	{
		const uint64_t key = t.key.load(std::memory_order_acquire);
		const uint32_t id = key_id(key);
		if (id == 0)
			continue;
		if (key != t.writer_key)
		{
			t.writer_key = key;
			t.last_pos = 0;
			t.last_active = -1;
			t.instance = 0;
		}
		AkSegmentInfo info{};
		const AKRESULT res = AK::SoundEngine::GetPlayingSegmentInfo((AkPlayingID)id, info, false);
		if (res == AK_Success)
		{
			const int32_t pos = (int32_t)info.iCurrentPosition;
			const int32_t act = (int32_t)info.iActiveDuration;
			if (t.last_active >= 0 && (pos < t.last_pos || act != t.last_active))
				t.instance++;
			t.last_pos = pos;
			t.last_active = act;
		}
		SegRow row;
		row.key = key;
		row.sample_tick = tick;
		row.pos_ms = (int32_t)info.iCurrentPosition;
		row.active_ms = (int32_t)info.iActiveDuration;
		row.beat_s = (float)info.fBeatDuration;
		row.bar_s = (float)info.fBarDuration;
		row.result = (int32_t)res;
		row.instance = t.instance;
		t.ring.push(row);
	}
}

// Offset to add to a QPC-timeline microsecond value to get Time.get_ticks_usec().
// IAudioClock's QPC position is in 100 ns units of the QPC timeline, so its
// microseconds are value / 10. Sampled back to back on every snapshot, so
// nothing is assumed about where Godot's ticks start.
int64_t qpc_usec_to_ticks_offset()
{
#if defined(_WIN32)
	LARGE_INTEGER f, q;
	QueryPerformanceFrequency(&f);
	QueryPerformanceCounter(&q);
	const int64_t ticks = (int64_t)godot::Time::get_singleton()->get_ticks_usec();
	const int64_t freq = (int64_t)f.QuadPart;
	const int64_t qpc = (int64_t)q.QuadPart;
	// Split to stay exact in integers: (qpc % freq) * 1e6 fits easily in int64.
	const int64_t qpc_usec_now = (qpc / freq) * 1000000 + (qpc % freq) * 1000000 / freq;
	return ticks - qpc_usec_now;
#else
	return 0;
#endif
}
} // namespace detail

void start()
{
	using namespace detail;
	if (g_registered.load())
		return;
	for (Track& t : g_tracks)
		t.key.store(0);
	g_registered.store(AK::SoundEngine::RegisterGlobalCallback(
							   &on_begin_render, AkGlobalCallbackLocation_BeginRender) == AK_Success);
}

void stop()
{
	using namespace detail;
	if (!g_registered.load())
		return;
	AK::SoundEngine::UnregisterGlobalCallback(&on_begin_render, AkGlobalCallbackLocation_BeginRender);
	g_registered.store(false);
	for (Track& t : g_tracks)
		t.key.store(0);
}

bool track(unsigned int playing_id)
{
	using namespace detail;
	if (playing_id == 0)
		return false;
	for (Track& t : g_tracks)
		if (key_id(t.key.load(std::memory_order_acquire)) == playing_id)
			return true;
	uint32_t gen = g_generation.fetch_add(1) + 1;
	if (gen == 0)   // wrapped: 0 is reserved so a live key is never 0
		gen = g_generation.fetch_add(1) + 1;
	const uint64_t key = ((uint64_t)gen << 32) | (uint64_t)playing_id;
	for (Track& t : g_tracks)
	{
		uint64_t expected = 0;
		// Claim a free slot. The audio thread resets its own per-track state
		// when it sees the new key; nothing here races with it.
		if (t.key.compare_exchange_strong(expected, key, std::memory_order_acq_rel))
			return true;
	}
	return false;
}

void untrack(unsigned int playing_id)
{
	using namespace detail;
	if (playing_id == 0)
		return;
	for (Track& t : g_tracks)
	{
		uint64_t cur = t.key.load(std::memory_order_acquire);
		if (key_id(cur) == playing_id)
			t.key.compare_exchange_strong(cur, 0, std::memory_order_acq_rel);
	}
}

godot::Dictionary snapshot()
{
	using namespace detail;
	using namespace godot;

	bci_clock_sink::Ring& ring = bci_clock_sink::ring();
	AkAudioSettings settings{};
	if (AK::SoundEngine::IsInitialized())
		AK::SoundEngine::GetAudioSettings(settings);

	Dictionary d;
	d["version"] = 1;
	d["sample_rate"] = (int64_t)settings.uNumSamplesPerSecond;
	d["frame_size"] = (int64_t)settings.uNumSamplesPerFrame;
	const bool active = ring.active.load();
	d["source"] = active ? "sink" : "none";
	const int64_t session = ring.session.load();
	d["session"] = session;
	d["buffer_frames"] = (int64_t)ring.buffer_frames.load();

	// A local buffer (not a function-local static), so a call from any thread is safe.
	std::vector<bci_clock_sink::Row> rows;
	int n = 0;
	if (active)
	{
		rows.resize(bci_clock_sink::CAP);
		n = ring.snapshot(rows.data(), (int)bci_clock_sink::CAP);
	}
	const int64_t off = qpc_usec_to_ticks_offset();
	PackedInt64Array ticks, dev, st, wr;
	PackedInt32Array starved;
	int64_t stream_offset = 0, pipeline = 0;
	for (int i = 0; i < n; i++)
	{
		const bci_clock_sink::Row& r = rows[i];
		// Rows from an older sink session (before a device change / re-init)
		// are on another stream clock: never mix them in.
		if (r.session != session || r.device_pos_frames < 0)
			continue;
		ticks.push_back(r.device_pos_qpc_100ns / 10 + off);
		dev.push_back(r.device_pos_frames);
		st.push_back(r.sample_tick);
		wr.push_back(r.written_frames);
		starved.push_back(r.starved);
		// Rows are oldest first, so the last assignment is the newest row.
		stream_offset = r.written_frames - r.sample_tick;
		pipeline = r.written_frames - r.device_pos_frames;
	}
	Dictionary sink;
	sink["ticks_usec"] = ticks;
	sink["device_frame"] = dev;
	sink["sample_tick"] = st;
	sink["written_frames"] = wr;
	sink["starved"] = starved;
	d["sink"] = sink;
	d["stream_offset"] = stream_offset;
	d["pipeline_frames"] = pipeline;

	Dictionary music;
	std::vector<SegRow> seg(SEG_CAP);
	for (Track& t : g_tracks)
	{
		const uint64_t key = t.key.load(std::memory_order_acquire);
		const uint32_t id = key_id(key);
		if (id == 0)
			continue;
		const int m = t.ring.snapshot(seg.data(), (int)SEG_CAP);
		PackedInt64Array mt;
		PackedInt32Array pos, act, res, inst;
		PackedFloat32Array beat, bar;
		for (int i = 0; i < m; i++)
		{
			const SegRow& r = seg[i];
			if (r.key != key)   // a row of an earlier id in this slot
				continue;
			mt.push_back(r.sample_tick);
			pos.push_back(r.pos_ms);
			act.push_back(r.active_ms);
			beat.push_back(r.beat_s);
			bar.push_back(r.bar_s);
			res.push_back(r.result);
			inst.push_back(r.instance);
		}
		Dictionary e;
		e["sample_tick"] = mt;
		e["segment_pos_ms"] = pos;
		e["active_ms"] = act;
		e["segment_instance"] = inst;
		e["beat_s"] = beat;
		e["bar_s"] = bar;
		e["result"] = res;
		music[(int64_t)id] = e;
	}
	d["music"] = music;
	return d;
}
} // namespace bci_audio_clock
