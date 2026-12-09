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

} // namespace gamecap
