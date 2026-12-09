// Settings window. Implemented as the properties of a hidden source type so
// that OBS renders it with its own (themed, translated) properties dialog
// and the plugin needs no UI toolkit of its own.
#pragma once

namespace gamecap {

void settings_ui_register();

// Opens the settings window (UI thread).
void settings_ui_open();

} // namespace gamecap
