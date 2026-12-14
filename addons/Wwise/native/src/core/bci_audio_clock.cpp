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
#include "../../../../../plugins/BCIClockSink/SoundEnginePlugin/BCIClockSinkMath.h"

#include <AK/SoundEngine/Common/AkCallback.h>
#include <AK/SoundEngine/Common/AkSoundEngine.h>
#include <atomic>
#include <cstdint>
#include <godot_cpp/classes/time.hpp>
#include <godot_cpp/variant/dictionary.hpp>
#include <godot_cpp/variant/packed_float32_array.hpp>
#include <godot_cpp/variant/packed_int32_array.hpp>
#include <godot_cpp/variant/packed_int64_array.hpp>
#include <godot_cpp/variant/utility_functions.hpp>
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
// Consecutive non-success GetPlayingSegmentInfo results (after a first success)
// that free a track slot: ~1 s at 1024 samples / 48 kHz.
constexpr int32_t AUTO_UNTRACK_FAILS = 48;

struct SegRow
{
	uint64_t key;          // Track::key when written (generation << 32 | playing_id)
	int64_t sample_tick;   // AK::SoundEngine::GetSampleTick() at BeginRender
	int32_t pos_ms;        // AkSegmentInfo::iCurrentPosition, extrapolate = false
	int32_t active_ms;     // AkSegmentInfo::iActiveDuration (0 = "nothing" segment)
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
	// Audio thread only; reset when the callback sees a new key.
	// Instance counter: the first non-zero segment ever is instance 0. +1 on a
	// change between two non-zero segments (position went backwards or the
	// active duration changed, so a same-length replay counts), and +1 on the
	// first non-zero row after a "nothing" gap (active_ms == 0) if a non-zero
	// segment was seen before the gap. "Nothing" rows never move last_*.
	uint64_t writer_key = 0;
	int32_t last_pos = 0;
	int32_t last_active = 0;
	int32_t instance = 0;
	bool seen_segment = false;   // a non-zero segment was seen for this key
	bool in_gap = false;         // "nothing" rows since the last non-zero segment
	bool seen_success = false;   // GetPlayingSegmentInfo succeeded once for this key
	int32_t fail_run = 0;        // consecutive non-success results since then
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
		uint64_t key = t.key.load(std::memory_order_acquire);
		const uint32_t id = key_id(key);
		if (id == 0)
			continue;
		if (key != t.writer_key)
		{
			t.writer_key = key;
			t.last_pos = 0;
			t.last_active = 0;
			t.instance = 0;
			t.seen_segment = false;
			t.in_gap = false;
			t.seen_success = false;
			t.fail_run = 0;
		}
		AkSegmentInfo info{};
		const AKRESULT res = AK::SoundEngine::GetPlayingSegmentInfo((AkPlayingID)id, info, false);
		bool release = false;
		if (res == AK_Success)
		{
			t.seen_success = true;
			t.fail_run = 0;
			const int32_t pos = (int32_t)info.iCurrentPosition;
			const int32_t act = (int32_t)info.iActiveDuration;
			if (act == 0)
			{
				// "Nothing" segment (playlist pre-entry, after the last segment):
				// all fields 0. Record it, but leave the instance state alone.
				if (t.seen_segment)
					t.in_gap = true;
			}
			else
			{
				if (t.seen_segment && (t.in_gap || pos < t.last_pos || act != t.last_active))
					t.instance++;
				t.seen_segment = true;
				t.in_gap = false;
				t.last_pos = pos;
				t.last_active = act;
			}
		}
		else if (t.seen_success && ++t.fail_run >= AUTO_UNTRACK_FAILS)
		{
			// The music stopped answering: free the slot after this row. Never
			// before a first success (playback start can fail for a few buffers).
			release = true;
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
		if (release)
		{
			// From the key read above only: if the main thread already
			// untracked or re-used the slot, this fails and changes nothing.
			t.key.compare_exchange_strong(key, 0, std::memory_order_acq_rel);
		}
	}
}

// Offset to add to a QPC-timeline microsecond value to get Time.get_ticks_usec().
// IAudioClock's QPC position is in 100 ns units of the QPC timeline, so its
// microseconds are value / 10. Sampled back to back on every snapshot, so
// nothing is assumed about where Godot's ticks start. On macOS the host clock
// is mach time instead of QPC (bci_clock_sink::host_now_usec(), BCIClockSinkMath.h).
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
#elif defined(__APPLE__)
	// The macOS sink stamps rows in mach-time microseconds x 10 (the "_100ns"
	// fields keep their Windows unit), so the reader adds the same kind of
	// offset: Godot's ticks minus mach microseconds, sampled back to back.
	const int64_t ticks = (int64_t)godot::Time::get_singleton()->get_ticks_usec();
	return ticks - bci_clock_sink::host_now_usec();
#else
	return 0;
#endif
}

inline bool sink_row_valid(const bci_clock_sink::Row& r, int64_t session)
{
	// Rows from an older sink session (before a device change / re-init) are
	// on another stream clock: never mix them in. Rows without a device
	// position carry no clock.
	return r.session == session && r.device_pos_frames >= 0;
}
} // namespace detail

void start()
{
	using namespace detail;
	if (g_registered.load())
		return;
	const AKRESULT res = AK::SoundEngine::RegisterGlobalCallback(&on_begin_render, AkGlobalCallbackLocation_BeginRender);
	if (res != AK_Success)
	{
		godot::UtilityFunctions::push_error(
				"WwiseGodot: audio clock: RegisterGlobalCallback(BeginRender) failed, AKRESULT ", (int64_t)res);
		return;
	}
	g_registered.store(true);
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
	if (!g_registered.load())
	{
		godot::UtilityFunctions::push_error(
				"WwiseGodot: track_music(", (int64_t)playing_id, "): the sound engine is not initialized.");
		return false;
	}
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
	godot::UtilityFunctions::push_error("WwiseGodot: track_music(", (int64_t)playing_id, "): all ", MAX_TRACKED,
			" music slots are in use; call untrack_music() on one first.");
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

godot::Dictionary snapshot(int max_rows)
{
	using namespace detail;
	using namespace godot;

	// Scratch read buffers, reused across calls: snapshot() is main-thread only
	// (see bci_audio_clock.h), so plain function-local statics are safe.
	static std::vector<bci_clock_sink::Row> s_rows(bci_clock_sink::CAP);
	static std::vector<SegRow> s_seg(SEG_CAP);

	const int sink_want = (max_rows > 0 && max_rows < (int)bci_clock_sink::CAP) ? max_rows : (int)bci_clock_sink::CAP;
	const int seg_want = (max_rows > 0 && max_rows < (int)SEG_CAP) ? max_rows : (int)SEG_CAP;

	bci_clock_sink::Ring& ring = bci_clock_sink::ring();
	AkAudioSettings settings{};
	if (AK::SoundEngine::IsInitialized())
		AK::SoundEngine::GetAudioSettings(settings);

	Dictionary d;
	d["version"] = 2;   // 2 (BROKE-323): adds the device_* identity keys
	d["sample_rate"] = (int64_t)settings.uNumSamplesPerSecond;
	d["frame_size"] = (int64_t)settings.uNumSamplesPerFrame;
	const bool active = ring.active.load();
	const int64_t session = ring.session.load();
	d["session"] = session;
	d["buffer_frames"] = (int64_t)ring.buffer_frames.load();
	// The current session's output device; "" when unknown, or when the
	// record is from another session (a re-init that has not finished).
	const bci_clock_sink::DeviceInfo dev_info = ring.device();
	const bool have_dev = session > 0 && dev_info.session == session;
	d["device_id"] = have_dev ? String::utf8(dev_info.id) : String();
	d["device_name"] = have_dev ? String::utf8(dev_info.name) : String();
	d["device_bus"] = have_dev ? String::utf8(dev_info.bus) : String();
	d["device_form_factor"] = have_dev ? String::utf8(dev_info.form_factor) : String();

	const int n = active ? ring.snapshot(s_rows.data(), sink_want) : 0;
	int valid = 0;
	for (int i = 0; i < n; i++)
		if (sink_row_valid(s_rows[i], session))
			valid++;

	PackedInt64Array ticks, dev, st, wr;
	PackedInt32Array starved;
	int64_t stream_offset = 0, pipeline = 0;
	if (valid > 0)
	{
		const int64_t off = qpc_usec_to_ticks_offset();
		ticks.resize(valid);
		dev.resize(valid);
		st.resize(valid);
		wr.resize(valid);
		starved.resize(valid);
		int64_t* p_ticks = ticks.ptrw();
		int64_t* p_dev = dev.ptrw();
		int64_t* p_st = st.ptrw();
		int64_t* p_wr = wr.ptrw();
		int32_t* p_starved = starved.ptrw();
		int k = 0;
		for (int i = 0; i < n; i++)
		{
			const bci_clock_sink::Row& r = s_rows[i];
			if (!sink_row_valid(r, session))
				continue;
			p_ticks[k] = r.device_pos_qpc_100ns / 10 + off;
			p_dev[k] = r.device_pos_frames;
			p_st[k] = r.sample_tick;
			p_wr[k] = r.written_frames;
			p_starved[k] = r.starved;
			k++;
			// Rows are oldest first, so the last assignment is the newest row.
			stream_offset = r.written_frames - r.sample_tick;
			pipeline = r.written_frames - r.device_pos_frames;
		}
	}
	// "sink" only with at least one current-session row, so stream_offset and
	// pipeline_frames are never a placeholder 0 under source "sink".
	d["source"] = valid > 0 ? "sink" : "none";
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
	for (Track& t : g_tracks)
	{
		const uint64_t key = t.key.load(std::memory_order_acquire);
		const uint32_t id = key_id(key);
		if (id == 0)
			continue;
		const int m = t.ring.snapshot(s_seg.data(), seg_want);
		int count = 0;
		for (int i = 0; i < m; i++)
			if (s_seg[i].key == key)   // else a row of an earlier id in this slot
				count++;
		PackedInt64Array mt;
		PackedInt32Array pos, act, res, inst;
		PackedFloat32Array beat, bar;
		if (count > 0)
		{
			mt.resize(count);
			pos.resize(count);
			act.resize(count);
			inst.resize(count);
			beat.resize(count);
			bar.resize(count);
			res.resize(count);
			int64_t* p_mt = mt.ptrw();
			int32_t* p_pos = pos.ptrw();
			int32_t* p_act = act.ptrw();
			int32_t* p_inst = inst.ptrw();
			float* p_beat = beat.ptrw();
			float* p_bar = bar.ptrw();
			int32_t* p_res = res.ptrw();
			int k = 0;
			for (int i = 0; i < m; i++)
			{
				const SegRow& r = s_seg[i];
				if (r.key != key)
					continue;
				p_mt[k] = r.sample_tick;
				p_pos[k] = r.pos_ms;
				p_act[k] = r.active_ms;
				p_inst[k] = r.instance;
				p_beat[k] = r.beat_s;
				p_bar[k] = r.bar_s;
				p_res[k] = r.result;
				k++;
			}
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
