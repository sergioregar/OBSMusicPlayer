#pragma once

namespace obsmp {

void registerAudioSource();
void ensureDedicatedMixerSource();
void disableObsMixerMonitoring();
void detachDedicatedMixerSource();
void shutdownAudioSource();

} // namespace obsmp
