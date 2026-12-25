#pragma once

namespace obsmp {

void registerDesktopExcludeSource();
/// Notify active 'Audio Output Capture (No Music)' sources when the dock's Output device changes
/// ("" = system default, "__mute__" = off, or exact Windows device friendly name).
void notifyMusicOutputDevice(const char *deviceName);

} // namespace obsmp
