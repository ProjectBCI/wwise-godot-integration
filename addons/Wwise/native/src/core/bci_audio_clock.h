#pragma once
// ProjectBCI (BROKE-296): the audio clock behind Wwise.get_audio_clock(),
// Wwise.track_music() and Wwise.untrack_music(). Reads the BCI Clock Sink ring
// (plugins/BCIClockSink, compiled into this unity build) and a per-track ring
// of music segment state written from a BeginRender global callback.
#include <godot_cpp/variant/dictionary.hpp>

namespace bci_audio_clock
{
// Call once after AK::SoundEngine::Init succeeded / before AK::SoundEngine::Term.
// Never from inside a Wwise callback.
void start();
void stop();
// Main thread only. False (with an error) when the engine is not initialized or
// 8 ids are tracked already; false for id 0; true if already tracked. A slot
// also frees itself ~1 s after its music stops answering (see Wwise.xml).
bool track(unsigned int playing_id);
// Main thread only.
void untrack(unsigned int playing_id);
// Main thread only: reuses static scratch buffers across calls. The snapshot
// dictionary (schema v1, documented in doc_classes/Wwise.xml). max_rows 0 =
// everything in the rings; N > 0 = at most the newest N sink rows and the
// newest N rows per tracked id.
godot::Dictionary snapshot(int max_rows = 0);
} // namespace bci_audio_clock
