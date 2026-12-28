#pragma once

#include <atomic>

/* "Zoominator Outro": the closing shot of a Reel. Its hotkey (or button) plays the split overlay and, while the
 * screen is covered, shows a direct-message chat over everything: the webcam in a circle, two messages from the
 * page and then the message the viewer is invited to send. The same key brings the scene back. */
namespace zoominator_outro {

/* Registers the source type. Call once from obs_module_load. */
void registerSource();

/* True while the closing shot is on screen. The plugin then leaves the layer order and the webcam's place alone.
 */
inline std::atomic<bool> active{false};

} // namespace zoominator_outro
