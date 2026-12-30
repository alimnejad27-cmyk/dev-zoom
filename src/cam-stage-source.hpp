#pragma once

/* "Zoominator Webcam Window": the webcam in a glass window with a moving colored rim and a soft glow, over the
 * place the webcam has in the scene. One hotkey grows it to the whole canvas and back, the other shows or hides
 * the window. The scene item is only read, never moved. */
namespace zoominator_stage {

/* Registers the source type. Call once from obs_module_load. */
void registerSource();

} // namespace zoominator_stage
