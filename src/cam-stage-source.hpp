#pragma once

#include <cstdint>

/* "Zoominator Webcam Window": the webcam in a glass window with a moving colored rim and a soft glow, over the
 * place the webcam has in the scene. One hotkey grows it to a large window and back, the other shows or hides it.
 * The scene item is only read, never moved. The settings are Zoominator's (the Webcam tab). */
namespace zoominator_stage {

struct Config {
	bool on = false;                             /* the "Glass window" frame style is chosen */
	uint32_t colorA = 0, colorB = 0, colorC = 0; /* 0xAARRGGBB */
	int rim = 10, glow = 70, glowPct = 80, corner = 55, swing = 8, durationMs = 700;
	int fullW = 90, fullH = 60, fullY = 50; /* the large window: size and center height, % of the canvas */
};

/* Registers the source type. Call once from obs_module_load. */
void registerSource();

/* UI thread. Takes the settings and shows or takes away the window in the current scene accordingly. Cheap when
 * nothing changed, so it runs on a timer. */
void configure(const Config &config);

/* Plays the large window and back, as the hotkey does. */
void playFull();

} // namespace zoominator_stage
