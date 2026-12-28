#pragma once

#include <atomic>

/* "Zoominator Outro": the closing shot of a Reel. Its hotkey (or button) brings a direct-message chat over
 * everything, behind two slanted halves carrying the page name, or from the bottom: the webcam in a circle, two messages from the page and then the message the viewer is invited to
 * send. The same key takes it away. */
namespace zoominator_outro {

/* Registers the source type. Call once from obs_module_load. */
void registerSource();

/* True while the closing shot is on screen. The plugin then leaves the layer order and the webcam's place alone.
 */
inline std::atomic<bool> active{false};

} // namespace zoominator_outro
