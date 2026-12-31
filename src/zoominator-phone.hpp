#pragma once

#include <obs.h>

/* The phone as webcam, through the DroidCam OBS plugin. Its source is driven by pressing its own property buttons,
 * the same ones a user presses; nothing of that plugin is linked or copied. UI thread only. */
namespace zoominator_phone {

/* The first DroidCam source, or null; the caller releases it. */
obs_source_t *findSource();

enum class State { Missing, Off, Waiting, On };
State state();

/* Deactivate, refresh the device list, activate. True when DroidCam ends up activated. */
bool reconnect();

/* After OBS has loaded: tries reconnect() every few seconds while there is no picture, a limited number of times. */
void watchAtStart();

} // namespace zoominator_phone
