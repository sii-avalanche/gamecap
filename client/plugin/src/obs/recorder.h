// Ties the pieces together: hooks the recording output, owns the capture
// session and drives segment splitting.
#pragma once

#include <string>

#include <obs.h>

#include "config.h"

namespace gamecap {

void recorder_init();
void recorder_shutdown();

// Frontend is about to start recording: configure splitting and arm a
// session on the recording output.
void recorder_on_recording_starting();

// Arms a capture session on `output`. The output must not have started yet.
// Used directly by the headless integration test.
bool recorder_arm(obs_output_t *output, const Config &cfg);

// Directory of the armed / running session, or "" when there is none.
std::string recorder_session_dir();

} // namespace gamecap
