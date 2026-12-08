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
// False when 8 ids are tracked already or the id is 0. True if already tracked.
bool track(unsigned int playing_id);
void untrack(unsigned int playing_id);
// The snapshot dictionary (schema v1, documented in doc_classes/Wwise.xml).
godot::Dictionary snapshot();
} // namespace bci_audio_clock
