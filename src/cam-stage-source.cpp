#include "cam-stage-source.hpp"

#include <obs-module.h>
#include <obs-frontend-api.h>
#include <graphics/matrix4.h>
#include <util/platform.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <mutex>

#include "cam-ring-filter.hpp"
#include "plugin-support.h"
#include "zoominator-controller.hpp"

namespace zoominator_stage {
namespace {

constexpr const char *kId = "zoominator_cam_stage";
constexpr float kPi = 3.14159265f;
/* Turns per second of the colors round the rim. */
constexpr double kTurnsPerSecond = 0.22;

/* A value moving between 0 and 1. */
struct Slide {
	float from = 0.0f;
	float to = 0.0f;
	uint64_t start = 0;

	float at(uint64_t now, double seconds) const
	{
		const double passed = now > start ? (double)(now - start) / 1.0e9 : 0.0;
		const float step = (float)(passed / std::max(0.01, seconds));
		return to > from ? std::min(to, from + step) : std::max(to, from - step);
	}
	void go(float target, uint64_t now, double seconds)
	{
		from = at(now, seconds);
		to = target;
		start = now;
	}
};

struct Look {
	float colorA[4] = {}, colorB[4] = {}, colorC[4] = {};
	float rim = 9.0f, glow = 70.0f, glowStrength = 0.8f, corner = 0.55f, swing = 8.0f;
	double seconds = 0.7;
};

struct Data {
	obs_source_t *context = nullptr;
	gs_effect_t *effect = nullptr;
	gs_texrender_t *shot = nullptr; /* graphics thread only */

	std::mutex mutex; /* guards everything below */
	Look look;
	obs_sceneitem_t *cam = nullptr; /* the webcam's item in the current scene, held */
	Slide full;                     /* 0 = the window, 1 = the whole canvas */
	Slide shown;                    /* 0 = gone */

	obs_hotkey_id toggleKey = OBS_INVALID_HOTKEY_ID;
	obs_hotkey_id hideKey = OBS_INVALID_HOTKEY_ID;
};

float eased(float t)
{
	return t < 0.5f ? 4.0f * t * t * t : 1.0f - std::pow(-2.0f * t + 2.0f, 3.0f) / 2.0f;
}

/* ---- Showing and hiding (UI thread) ---- */

obs_sceneitem_t *findItem(obs_scene_t *scene, obs_source_t *source)
{
	struct Finder {
		obs_source_t *want;
		obs_sceneitem_t *found;
	} finder{source, nullptr};
	obs_scene_enum_items(
		scene,
		[](obs_scene_t *, obs_sceneitem_t *item, void *param) {
			auto *f = static_cast<Finder *>(param);
			if (obs_sceneitem_get_source(item) != f->want)
				return true;
			f->found = item;
			return false;
		},
		&finder);
	return finder.found;
}

/* Puts the window above the scene, with the titles and the split overlay staying above it. */
void raise(obs_scene_t *scene, obs_sceneitem_t *self)
{
	obs_sceneitem_set_order(self, OBS_ORDER_MOVE_TOP);
	for (const char *keep : {"zoominator_titles", "zoominator_split_overlay"}) {
		struct Finder {
			const char *id;
			obs_sceneitem_t *found;
		} finder{keep, nullptr};
		obs_scene_enum_items(
			scene,
			[](obs_scene_t *, obs_sceneitem_t *item, void *param) {
				auto *f = static_cast<Finder *>(param);
				const char *id = obs_source_get_id(obs_sceneitem_get_source(item));
				if (!id || strcmp(id, f->id) != 0)
					return true;
				f->found = item;
				return false;
			},
			&finder);
		if (finder.found)
			obs_sceneitem_set_order(finder.found, OBS_ORDER_MOVE_TOP);
	}
}

/* Finds the webcam in the current scene and brings the window to the front. False when either is missing. */
bool attach(Data *d)
{
	const QString name = ZoominatorController::instance().cam.sourceName;
	obs_source_t *camSource = name.isEmpty() ? nullptr : obs_get_source_by_name(name.toUtf8().constData());
	obs_source_t *sceneSource = obs_frontend_get_current_scene();
	obs_scene_t *scene = sceneSource ? obs_scene_from_source(sceneSource) : nullptr;
	obs_sceneitem_t *self = scene ? findItem(scene, d->context) : nullptr;
	obs_sceneitem_t *cam = scene && camSource && camSource != d->context ? findItem(scene, camSource) : nullptr;
	const bool found = self && cam;
	if (found) {
		obs_sceneitem_addref(cam);
		obs_sceneitem_t *previous = nullptr;
		{
			std::lock_guard<std::mutex> lock(d->mutex);
			previous = d->cam;
			d->cam = cam;
		}
		obs_sceneitem_release(previous);
		raise(scene, self);
	} else if (self) {
		obs_log(LOG_WARNING, "[Zoominator] webcam window: choose a webcam in Zoominator that is in this scene");
	}
	obs_source_release(sceneSource);
	obs_source_release(camSource);
	return found;
}

/* Lets go of the webcam at once. */
void reset(Data *d)
{
	obs_sceneitem_t *cam = nullptr;
	{
		std::lock_guard<std::mutex> lock(d->mutex);
		std::swap(cam, d->cam);
		d->full = {};
		d->shown = {};
	}
	obs_sceneitem_release(cam);
}

/* The whole canvas and back; from nothing, the webcam grows out of its own place. */
void toggleFull(Data *d)
{
	if (!attach(d))
		return;
	const uint64_t now = os_gettime_ns();
	std::lock_guard<std::mutex> lock(d->mutex);
	const double seconds = d->look.seconds;
	const bool there = d->shown.to > 0.5f;
	const bool full = there && d->full.to > 0.5f;
	if (!there) {
		d->shown.go(1.0f, now, seconds * 0.4);
		d->full.from = 0.0f;
		d->full.to = 1.0f;
		d->full.start = now;
		return;
	}
	d->full.go(full ? 0.0f : 1.0f, now, seconds);
}

/* Shows the window in the webcam's place, or takes it away from wherever it is. */
void toggleShown(Data *d)
{
	bool there = false;
	{
		std::lock_guard<std::mutex> lock(d->mutex);
		there = d->shown.to > 0.5f;
	}
	if (!there && !attach(d))
		return;
	const uint64_t now = os_gettime_ns();
	std::lock_guard<std::mutex> lock(d->mutex);
	const double seconds = d->look.seconds * 0.6;
	if (there) {
		d->shown.go(0.0f, now, seconds);
		return;
	}
	d->full = {};
	d->shown.go(1.0f, now, seconds);
}

/* Hotkeys arrive on their own thread; the work happens on the UI thread. */
template<void (*change)(Data *)> void task(void *param)
{
	auto *weak = static_cast<obs_weak_source_t *>(param);
	if (obs_source_t *source = obs_weak_source_get_source(weak)) {
		if (auto *d = static_cast<Data *>(obs_obj_get_data(source)))
			change(d);
		obs_source_release(source);
	}
	obs_weak_source_release(weak);
}

template<void (*change)(Data *)> void hotkey(void *data, obs_hotkey_id, obs_hotkey_t *, bool pressed)
{
	auto *d = static_cast<Data *>(data);
	if (pressed && obs_source_active(d->context))
		obs_queue_task(OBS_TASK_UI, task<change>, obs_source_get_weak_source(d->context), false);
}

template<void (*change)(Data *)> bool clicked(obs_properties_t *, obs_property_t *, void *data)
{
	if (data)
		change(static_cast<Data *>(data));
	return false;
}

/* The window does not follow to another scene. */
void frontendEvent(enum obs_frontend_event event, void *data)
{
	if (event == OBS_FRONTEND_EVENT_SCENE_CHANGED || event == OBS_FRONTEND_EVENT_SCENE_COLLECTION_CHANGING ||
	    event == OBS_FRONTEND_EVENT_SCRIPTING_SHUTDOWN)
		reset(static_cast<Data *>(data));
}

/* ---- Drawing (graphics thread) ---- */

void setColor(float out[4], long long value)
{
	vec4 color;
	vec4_from_rgba_srgb(&color, (uint32_t)value);
	out[0] = color.x;
	out[1] = color.y;
	out[2] = color.z;
	out[3] = 1.0f;
}

void setParam(gs_effect_t *effect, const char *name, float value)
{
	gs_effect_set_float(gs_effect_get_param_by_name(effect, name), value);
}

void setPair(gs_effect_t *effect, const char *name, float x, float y)
{
	vec2 value;
	vec2_set(&value, x, y);
	gs_effect_set_vec2(gs_effect_get_param_by_name(effect, name), &value);
}

/* Draws the webcam, cropped as its item is and without Zoominator's ring, into d->shot. */
bool shoot(Data *d, obs_source_t *cam, const obs_sceneitem_crop &crop, uint32_t &w, uint32_t &h)
{
	const int rw = (int)obs_source_get_width(cam) - crop.left - crop.right;
	const int rh = (int)obs_source_get_height(cam) - crop.top - crop.bottom;
	if (rw < 1 || rh < 1)
		return false;
	w = (uint32_t)rw;
	h = (uint32_t)rh;

	if (!d->shot)
		d->shot = gs_texrender_create(GS_RGBA, GS_ZS_NONE);
	gs_texrender_reset(d->shot);
	if (!gs_texrender_begin(d->shot, w, h))
		return false;
	vec4 clear;
	vec4_zero(&clear);
	gs_clear(GS_CLEAR_COLOR, &clear, 0.0f, 0);
	gs_ortho((float)crop.left, (float)(crop.left + rw), (float)crop.top, (float)(crop.top + rh), -100.0f, 100.0f);
	gs_blend_state_push();
	gs_blend_function_separate(GS_BLEND_SRCALPHA, GS_BLEND_INVSRCALPHA, GS_BLEND_ONE, GS_BLEND_INVSRCALPHA);
	const bool linear = gs_set_linear_srgb(true);
	const bool framebuffer = gs_framebuffer_srgb_enabled();
	gs_enable_framebuffer_srgb(true);
	zoominator_camring::bypass = true;
	obs_source_video_render(cam);
	zoominator_camring::bypass = false;
	gs_enable_framebuffer_srgb(framebuffer);
	gs_set_linear_srgb(linear);
	gs_blend_state_pop();
	gs_texrender_end(d->shot);
	return true;
}

void render(void *data, gs_effect_t *)
{
	auto *d = static_cast<Data *>(data);
	obs_video_info ovi = {};
	if (!obs_get_video_info(&ovi))
		return;

	Look look;
	obs_sceneitem_t *item = nullptr;
	float full = 0.0f, shown = 0.0f;
	const uint64_t now = os_gettime_ns();
	{
		std::lock_guard<std::mutex> lock(d->mutex);
		look = d->look;
		full = eased(d->full.at(now, look.seconds));
		shown = eased(d->shown.at(now, look.seconds * (d->shown.to > 0.5f && d->full.to > 0.5f ? 0.4 : 0.6)));
		if (shown > 0.0f && d->cam) {
			item = d->cam;
			obs_sceneitem_addref(item);
		}
	}
	if (!item)
		return;

	/* Where the webcam is now: read from its item, so the window follows the plugin's own layout. */
	matrix4 box;
	obs_sceneitem_get_box_transform(item, &box);
	obs_sceneitem_crop crop = {};
	obs_sceneitem_get_crop(item, &crop);
	vec2 scale = {};
	obs_sceneitem_get_scale(item, &scale);
	obs_source_t *cam = obs_source_get_ref(obs_sceneitem_get_source(item));
	obs_sceneitem_release(item);
	uint32_t pw = 0, ph = 0;
	const bool picture = cam && shoot(d, cam, crop, pw, ph);
	obs_source_release(cam);
	if (!picture)
		return;

	float winW = std::hypot(box.x.x, box.x.y);
	float winH = std::hypot(box.y.x, box.y.y);
	const float winX = box.t.x + (box.x.x + box.y.x) / 2.0f;
	const float winY = box.t.y + (box.x.y + box.y.y) / 2.0f;
	/* The ring turns the webcam into a circle in the middle of its item: the window is that square. */
	if (ZoominatorController::instance().cam.ringEnabled)
		winW = winH = std::min(winW, winH);
	else {
		/* Grown until the rounded corners cover the square corners of the webcam under the window. */
		const float lost = (1.0f - std::sqrt(0.5f)) * look.corner;
		const float pad = lost * std::min(winW, winH) / 2.0f / (1.0f - lost) + 1.0f;
		winW += 2.0f * pad;
		winH += 2.0f * pad;
	}

	const float cw = (float)ovi.base_width;
	const float ch = (float)ovi.base_height;
	const auto mix = [full](float from, float to) {
		return from + (to - from) * full;
	};
	const float grow = 0.85f + 0.15f * shown;
	const float w = mix(winW, cw) * grow;
	const float h = mix(winH, ch) * grow;
	const float x = mix(winX, cw / 2.0f);
	const float y = mix(winY, ch / 2.0f);
	const float unit = (float)std::min(ovi.base_width, ovi.base_height) / 1080.0f;
	/* The frame fades as the window reaches the edges of the canvas. */
	const float frame = 1.0f - std::clamp((full - 0.75f) / 0.25f, 0.0f, 1.0f);
	const float glow = look.glow * unit;
	const float margin = glow + 2.0f;
	/* A swing on the way, and a small one as the window appears. */
	const float degrees = look.swing * (std::sin(kPi * full) - (1.0f - shown));
	if (w < 1.0f || h < 1.0f)
		return;

	const float quadW = w + 2.0f * margin;
	const float quadH = h + 2.0f * margin;
	const float cover = std::max(w / (float)pw, h / (float)ph);

	gs_effect_set_texture_srgb(gs_effect_get_param_by_name(d->effect, "image"), gs_texrender_get_texture(d->shot));
	setPair(d->effect, "quad_size", quadW, quadH);
	setPair(d->effect, "window_size", w, h);
	setPair(d->effect, "uv_crop", w / ((float)pw * cover), h / ((float)ph * cover));
	setPair(d->effect, "uv_flip", scale.x < 0.0f ? -1.0f : 1.0f, scale.y < 0.0f ? -1.0f : 1.0f);
	setParam(d->effect, "radius", look.corner * std::min(w, h) / 2.0f * (1.0f - full));
	setParam(d->effect, "rim", look.rim * unit);
	setParam(d->effect, "glow", glow);
	setParam(d->effect, "glow_strength", look.glowStrength);
	setParam(d->effect, "frame", frame);
	setParam(d->effect, "opacity", shown);
	setParam(d->effect, "turn", (float)std::fmod((double)now / 1.0e9 * kTurnsPerSecond, 1.0));
	const float *colors[] = {look.colorA, look.colorB, look.colorC};
	const char *names[] = {"color_a", "color_b", "color_c"};
	for (int i = 0; i < 3; ++i) {
		vec4 color;
		vec4_set(&color, colors[i][0], colors[i][1], colors[i][2], colors[i][3]);
		gs_effect_set_vec4(gs_effect_get_param_by_name(d->effect, names[i]), &color);
	}

	const bool previous = gs_framebuffer_srgb_enabled();
	gs_enable_framebuffer_srgb(true);
	gs_blend_state_push();
	gs_blend_function(GS_BLEND_ONE, GS_BLEND_INVSRCALPHA);
	gs_matrix_push();
	gs_matrix_translate3f(x, y, 0.0f);
	gs_matrix_rotaa4f(0.0f, 0.0f, 1.0f, degrees * kPi / 180.0f);
	gs_matrix_translate3f(-quadW / 2.0f, -quadH / 2.0f, 0.0f);
	while (gs_effect_loop(d->effect, "Draw"))
		gs_draw_sprite(gs_texrender_get_texture(d->shot), 0, (uint32_t)std::lround(quadW),
			       (uint32_t)std::lround(quadH));
	gs_matrix_pop();
	gs_blend_state_pop();
	gs_enable_framebuffer_srgb(previous);
}

/* ---- The source ---- */

const char *getName(void *)
{
	return obs_module_text("Stage.Name");
}

void update(void *data, obs_data_t *settings)
{
	auto *d = static_cast<Data *>(data);
	Look look;
	setColor(look.colorA, obs_data_get_int(settings, "color_a"));
	setColor(look.colorB, obs_data_get_int(settings, "color_b"));
	setColor(look.colorC, obs_data_get_int(settings, "color_c"));
	look.rim = (float)obs_data_get_int(settings, "rim");
	look.glow = (float)obs_data_get_int(settings, "glow");
	look.glowStrength = (float)obs_data_get_int(settings, "glow_strength") / 100.0f;
	look.corner = (float)obs_data_get_int(settings, "corner") / 100.0f;
	look.swing = (float)obs_data_get_int(settings, "swing");
	look.seconds = (double)obs_data_get_int(settings, "duration_ms") / 1000.0;
	std::lock_guard<std::mutex> lock(d->mutex);
	d->look = look;
}

void defaults(obs_data_t *settings)
{
	/* Colors are stored as 0xAABBGGRR. */
	obs_data_set_default_int(settings, "color_a", 0xFFFF4D7C);
	obs_data_set_default_int(settings, "color_b", 0xFFE6E02E);
	obs_data_set_default_int(settings, "color_c", 0xFFB04DFF);
	obs_data_set_default_int(settings, "rim", 10);
	obs_data_set_default_int(settings, "glow", 70);
	obs_data_set_default_int(settings, "glow_strength", 80);
	obs_data_set_default_int(settings, "corner", 55);
	obs_data_set_default_int(settings, "swing", 8);
	obs_data_set_default_int(settings, "duration_ms", 700);
}

obs_properties_t *properties(void *data)
{
	obs_properties_t *props = obs_properties_create();
	obs_properties_add_button2(props, "toggle", obs_module_text("Stage.Toggle"), clicked<toggleFull>, data);
	obs_properties_add_button2(props, "window", obs_module_text("Stage.Window"), clicked<toggleShown>, data);
	obs_properties_add_color(props, "color_a", obs_module_text("Stage.ColorA"));
	obs_properties_add_color(props, "color_b", obs_module_text("Stage.ColorB"));
	obs_properties_add_color(props, "color_c", obs_module_text("Stage.ColorC"));
	obs_properties_add_int_slider(props, "rim", obs_module_text("Stage.Rim"), 0, 30, 1);
	obs_properties_add_int_slider(props, "glow", obs_module_text("Stage.Glow"), 0, 160, 1);
	obs_properties_add_int_slider(props, "glow_strength", obs_module_text("Stage.GlowStrength"), 0, 100, 1);
	obs_properties_add_int_slider(props, "corner", obs_module_text("Stage.Corner"), 0, 100, 1);
	obs_properties_add_int_slider(props, "swing", obs_module_text("Stage.Swing"), 0, 25, 1);
	obs_properties_add_int_slider(props, "duration_ms", obs_module_text("Stage.Duration"), 200, 2000, 50);
	obs_properties_add_text(props, "hint", obs_module_text("Stage.Hint"), OBS_TEXT_INFO);
	return props;
}

void *create(obs_data_t *settings, obs_source_t *source)
{
	char *path = obs_module_file("cam_stage.effect");
	if (!path) {
		obs_log(LOG_WARNING, "[Zoominator] webcam window: shader file not found");
		return nullptr;
	}
	char *error = nullptr;
	obs_enter_graphics();
	gs_effect_t *effect = gs_effect_create_from_file(path, &error);
	obs_leave_graphics();
	bfree(path);
	if (!effect) {
		obs_log(LOG_WARNING, "[Zoominator] webcam window: shader failed to load: %s",
			error ? error : "(no message)");
		bfree(error);
		return nullptr;
	}
	bfree(error);

	auto *d = new Data();
	d->context = source;
	d->effect = effect;
	d->toggleKey = obs_hotkey_register_source(source, "zoominator_cam_stage.toggle",
						  obs_module_text("Stage.Toggle"), hotkey<toggleFull>, d);
	d->hideKey = obs_hotkey_register_source(source, "zoominator_cam_stage.window", obs_module_text("Stage.Window"),
						hotkey<toggleShown>, d);
	obs_frontend_add_event_callback(frontendEvent, d);
	update(d, settings);
	return d;
}

void destroy(void *data)
{
	auto *d = static_cast<Data *>(data);
	if (!d)
		return;
	obs_frontend_remove_event_callback(frontendEvent, d);
	if (d->toggleKey != OBS_INVALID_HOTKEY_ID)
		obs_hotkey_unregister(d->toggleKey);
	if (d->hideKey != OBS_INVALID_HOTKEY_ID)
		obs_hotkey_unregister(d->hideKey);
	reset(d);
	obs_enter_graphics();
	gs_texrender_destroy(d->shot);
	gs_effect_destroy(d->effect);
	obs_leave_graphics();
	delete d;
}

uint32_t width(void *)
{
	obs_video_info ovi = {};
	return obs_get_video_info(&ovi) ? ovi.base_width : 0;
}

uint32_t height(void *)
{
	obs_video_info ovi = {};
	return obs_get_video_info(&ovi) ? ovi.base_height : 0;
}

} // namespace

void registerSource()
{
	obs_source_info info = {};
	info.id = kId;
	info.type = OBS_SOURCE_TYPE_INPUT;
	info.output_flags = OBS_SOURCE_VIDEO | OBS_SOURCE_CUSTOM_DRAW | OBS_SOURCE_SRGB;
	info.get_name = getName;
	info.create = create;
	info.destroy = destroy;
	info.update = update;
	info.get_defaults = defaults;
	info.get_properties = properties;
	info.video_render = render;
	info.get_width = width;
	info.get_height = height;
	obs_register_source(&info);
}

} // namespace zoominator_stage
