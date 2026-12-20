#include "audio/MidiBackend.h"
#include "audio/AlgoMidiRenderer.h"

namespace music::audio {

MidiConfig make_default_midi_config()
{
	return MidiConfig{};
}

std::unique_ptr<IMidiRenderer> create_midi_renderer()
{
	return std::make_unique<AlgoMidiRenderer>();
}

} // namespace music::audio
