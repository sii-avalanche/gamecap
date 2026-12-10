// Keeps the recording encoder on the codec chosen in the plugin settings
// (HEVC by default: clearly smaller files than H.264 at the same quality
// level, and supported by every hardware encoder of the last several years).
#pragma once

#include "config.h"

namespace gamecap {

// Points the current OBS profile's recording encoder at the configured
// codec, if a hardware encoder for it exists on this machine. Returns true
// when the profile was changed. OBS builds its encoders from the profile
// when it starts, so a change made later applies after a restart of OBS.
bool apply_codec_policy(const Config &cfg);

// Sets the output (scaled) resolution of the current OBS profile so that
// recordings are cfg.record_height lines high, in the shape of the canvas
// and never larger than it, and has OBS take the new size at once. Returns
// true when the resolution was changed. Nothing is changed while an output
// is running, because OBS cannot change its video settings then.
bool apply_resolution_policy(const Config &cfg);

} // namespace gamecap
