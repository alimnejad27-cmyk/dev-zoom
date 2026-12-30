#include "split-transition.hpp"

#include <obs-module.h>
#include <obs-frontend-api.h>

#include <QColor>
#include <QFont>
#include <QImage>
#include <QPainter>
#include <QPainterPath>
#include <QPolygonF>
#include <QString>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <mutex>

#include "paint-helpers.hpp"
#include "plugin-support.h"

namespace zoominator_split {
namespace {

constexpr const char *kId = "zoominator_split_transition";
constexpr const char *kOverlayId = "zoominator_split_overlay";

/* The dividing line leans like "/": this many pixels sideways per pixel of height. */
constexpr double kSlant = 0.232;

/* How far each half is from its closed place (1 = fully off screen), measured frame by frame from the reference
 * video: come in, pause a little open, close, hold, open a little, pause, leave. Times in seconds. */
struct Key {
	float t;
	float off;
};
constexpr Key kKeys[] = {
	{0.00f, 1.000f}, {0.06f, 0.660f}, {0.13f, 0.427f}, {0.20f, 0.298f}, {0.26f, 0.234f}, {0.33f, 0.208f},
	{0.53f, 0.197f}, {0.66f, 0.173f}, {0.73f, 0.124f}, {0.80f, 0.048f}, {0.86f, 0.013f}, {0.95f, 0.000f},
	{1.73f, 0.000f}, {1.86f, 0.007f}, {1.93f, 0.039f}, {2.00f, 0.114f}, {2.06f, 0.162f}, {2.13f, 0.182f},
	{2.33f, 0.190f}, {2.46f, 0.224f}, {2.53f, 0.288f}, {2.60f, 0.416f}, {2.66f, 0.649f}, {2.73f, 1.000f},
};
constexpr float kLength = 2.73f;
/* When a change behind the closed halves is made, and when they start to part. */
constexpr float kCoveredAt = 1.05f, kPartAt = 1.73f;
/* Seconds of movement smeared into one picture. */
constexpr float kShutter = 0.04f;

/* The sound effects: a whoosh as the halves come in, a soft hit as they meet, a whoosh as they leave. */
constexpr int kSounds = 3;
constexpr const char *kSoundFiles[kSounds] = {"sounds/split_close.wav", "sounds/split_hit.wav",
					      "sounds/split_open.wav"};
/* Output channels that carry them into the recording (the zoom sounds use 58 to 61). */
constexpr uint32_t kSoundChannel[kSounds] = {55, 56, 57};
/* When the hit and the opening sound start, in seconds of the reference timing. */
constexpr float kHitAt = 0.90f;
constexpr float kOpenAt = 1.78f;
/* Where the overlay stops when it is told to stay: closed, the words in place and the jolt over. */
constexpr float kHoldAt = 1.40f;
/* When the halves are seen to meet: the jolt starts here. */
constexpr float kImpactAt = 0.92f;

/* Speed of a half at key i. Zero where it stops or turns, so the curve never overshoots a pause. */
float slopeAt(int i)
{
	const int n = (int)(sizeof(kKeys) / sizeof(kKeys[0]));
	const auto secant = [](int k) {
		return (kKeys[k + 1].off - kKeys[k].off) / (kKeys[k + 1].t - kKeys[k].t);
	};
	if (i == 0)
		return secant(0);
	if (i == n - 1)
		return secant(n - 2);
	const float before = secant(i - 1);
	const float after = secant(i);
	return before * after <= 0.0f ? 0.0f : 2.0f * before * after / (before + after);
}

/* A smooth curve through the keys: straight lines between them would change speed, and blur, in visible steps. */
float offsetAt(float seconds)
{
	const int n = (int)(sizeof(kKeys) / sizeof(kKeys[0]));
	if (seconds <= kKeys[0].t)
		return kKeys[0].off;
	for (int i = 1; i < n; ++i) {
		if (seconds <= kKeys[i].t) {
			const Key &from = kKeys[i - 1];
			const Key &to = kKeys[i];
			const float h = to.t - from.t;
			const float k = (seconds - from.t) / h;
			const float k2 = k * k;
			const float k3 = k2 * k;
			return (2 * k3 - 3 * k2 + 1) * from.off + (k3 - 2 * k2 + k) * h * slopeAt(i - 1) +
			       (-2 * k3 + 3 * k2) * to.off + (k3 - k2) * h * slopeAt(i);
		}
	}
	return kKeys[n - 1].off;
}

/* The stop while half open, in milliseconds, that the keys above have at the default length. A shorter one blends
 * the movement into a path without any stop. */
constexpr int kUsualPauseMs = 220;

/* The user's timing over the animation's own clock. The travelling parts get longer with softness, each of the two
 * half-open stops lasts the chosen time, and the closed part stays. Everything else (sounds, jolt, hold) is timed
 * on the animation's clock, so it follows. */
struct Timing {
	double scale = 1.0;    /* real seconds per second of the animation */
	double softness = 0.0; /* 0..1: travelling takes up to three times as long */
	double pause = 0.0;    /* seconds each half-open stop lasts */

	struct Span {
		double end; /* on the animation's clock */
		bool travel, halfOpen;
	};
	static constexpr Span kSpans[] = {{0.33, true, false},   {0.66, false, true}, {0.95, true, false},
					  {1.73, false, false},  {2.13, true, false}, {2.46, false, true},
					  {kLength, true, false}};

	double length(double from, const Span &span) const
	{
		if (span.halfOpen)
			return pause;
		return (span.end - from) * scale * (span.travel ? 1.0 + 2.0 * softness : 1.0);
	}

	/* Real seconds from the start until the animation's clock shows "at". */
	double real(double at) const
	{
		double from = 0.0, sum = 0.0;
		for (const Span &span : kSpans) {
			if (at <= span.end)
				return sum + length(from, span) * (at - from) / (span.end - from);
			sum += length(from, span);
			from = span.end;
		}
		return sum;
	}

	/* The other way round. */
	double clock(double seconds) const
	{
		double from = 0.0;
		for (const Span &span : kSpans) {
			const double whole = length(from, span);
			if (whole > 0.0 && seconds <= whole)
				return from + (span.end - from) * std::max(0.0, seconds) / whole;
			seconds -= whole;
			from = span.end;
		}
		return kLength;
	}

	double total() const { return real(kLength); }
};

struct Style {
	QString rightText;
	QString leftText;
	QColor rightBox;
	QColor rightInk;
	QColor leftBox;
	QColor leftInk;
	QString fontFile;
	double textScale = 1.0;

	bool operator==(const Style &o) const
	{
		return rightText == o.rightText && leftText == o.leftText && rightBox == o.rightBox &&
		       rightInk == o.rightInk && leftBox == o.leftBox && leftInk == o.leftInk &&
		       fontFile == o.fontFile && textScale == o.textScale;
	}
};

struct Data {
	obs_source_t *context = nullptr;
	gs_effect_t *effect = nullptr;
	gs_eparam_t *pA = nullptr, *pB = nullptr, *pLeft = nullptr, *pRight = nullptr;
	gs_eparam_t *pShowB = nullptr, *pShift = nullptr, *pBlur = nullptr;
	gs_eparam_t *pLineCenter = nullptr, *pLineLean = nullptr, *pGlowColor = nullptr, *pGlow = nullptr;
	gs_eparam_t *pShade = nullptr, *pPunch = nullptr;

	std::atomic<int> softness{0}; /* % */
	std::atomic<int> pauseMs{kUsualPauseMs};
	std::atomic<bool> glowOn{true}, impactOn{true}, shadowOn{true};
	std::atomic<uint32_t> glowColor{0xFF29A6EB};

	std::mutex mutex; /* guards everything below */
	Style style;
	QImage left, right;
	double lineShift = 0.0; /* how far the dividing line sits from the middle of the canvas, in pixels */
	bool dirty = true;      /* the pictures changed and the textures must be uploaded again */
	gs_texture_t *texLeft = nullptr, *texRight = nullptr;

	obs_source_t *sound[kSounds] = {}; /* private media sources, null when silent */
	std::atomic<int> stage{0};         /* 1: hit still to play, 2: opening sound still to play */
	QString soundKey;                  /* which files the sources hold (only touched by update) */

	/* Overlay only: a play request from the hotkey or the button, and the playback position. */
	std::atomic<bool> playRequested{false};
	std::atomic<float> progress{-1.0f}; /* 0..1 while playing, -1 when idle; written by videoTick */
	std::atomic<int> durationMs{1800};
	std::atomic<bool> changed{false}; /* the overlay's settings, so it shows itself again */
	double previewIn = 0.0;           /* seconds until it does; graphics thread only */
	std::atomic<bool> holdRequested{false};
	bool holding = false; /* stay closed until asked again; graphics thread only */
	double elapsed = 0.0; /* seconds, graphics thread only */
	obs_hotkey_id hotkey = OBS_INVALID_HOTKEY_ID;
	obs_hotkey_id holdHotkey = OBS_INVALID_HOTKEY_ID;
};

Timing timingOf(const Data *d)
{
	Timing timing;
	timing.scale = std::max(1, d->durationMs.load()) / 1000.0 / kLength;
	timing.softness = std::clamp(d->softness.load(), 0, 100) / 100.0;
	timing.pause = std::max(0, d->pauseMs.load()) / 1000.0;
	return timing;
}

/* How far the halves are from closed, "real" seconds after the start. */
float offsetAfter(const Timing &timing, double real)
{
	const float kept = offsetAt((float)timing.clock(real));
	const float stop = (float)std::min(1.0, timing.pause * 1000.0 / kUsualPauseMs);
	if (stop >= 1.0f)
		return kept;
	/* One easing movement in, the hold, and one out. */
	const double closed = timing.real(0.95), part = timing.real(kPartAt);
	double away = 0.0;
	if (real < closed)
		away = std::pow(1.0 - std::max(0.0, real) / closed, 3.0);
	else if (real > part)
		away = std::pow(std::min(1.0, (real - part) / (timing.total() - part)), 3.0);
	return stop * kept + (1.0f - stop) * (float)away;
}

/* The word as an outline, baseline at y = 0. */
QPainterPath wordPath(const QString &family, const QString &text, double pixelSize)
{
	QFont font(family);
	font.setPixelSize(std::max(1, (int)std::lround(pixelSize)));
	QPainterPath path;
	path.addText(0.0, 0.0, font, text);
	/* Joined Persian letters overlap; the default odd-even rule would punch holes there. */
	path.setFillRule(Qt::WindingFill);
	return path;
}

/* Largest (side = 1) or smallest (side = -1) x of the outline, measured parallel to the slanted line. */
double slantedEdge(const QPainterPath &path, double midY, int side)
{
	double best = -1e12;
	const auto polygons = path.toSubpathPolygons();
	for (const QPolygonF &polygon : polygons) {
		for (const QPointF &p : polygon)
			best = std::max(best, side * (p.x() + kSlant * (p.y() - midY)));
	}
	return side * best;
}

/* One half as a canvas-sized picture: its coloured box with its word, the rest transparent. */
QImage halfImage(int w, int h, double cx, bool right, const QColor &box, const QColor &ink, const QPainterPath &word)
{
	const double lean = kSlant * h / 2.0;
	QPolygonF shape;
	if (right)
		shape << QPointF(cx + lean, 0) << QPointF(w, 0) << QPointF(w, h) << QPointF(cx - lean, h);
	else
		/* One pixel past the line, so no gap shows where the halves meet. */
		shape << QPointF(0, 0) << QPointF(cx + lean + 1, 0) << QPointF(cx - lean + 1, h) << QPointF(0, h);

	QImage image(w, h, QImage::Format_ARGB32_Premultiplied);
	image.fill(Qt::transparent);
	QPainter p(&image);
	p.setRenderHint(QPainter::Antialiasing);
	p.setPen(Qt::NoPen);
	p.setBrush(box);
	p.drawPolygon(shape);
	QPainterPath clip;
	clip.addPolygon(shape);
	p.setClipPath(clip);
	p.setBrush(ink);
	p.drawPath(word);
	p.end();
	return image.convertToFormat(QImage::Format_ARGB32);
}

/* Draws both halves for the current canvas size. Caller holds d->mutex. */
void buildImages(Data *d, int w, int h)
{
	const Style &s = d->style;
	const QString family = fontFamilyOfFile(s.fontFile);

	/* Fit the wider word into its half; a tall canvas has less width to spare, so it may use more of it. */
	const double maxWidth = w * (h > w ? 0.44 : 0.38);
	const double maxSize = h * 0.20;
	const double probe = 200.0;
	const double widest = std::max({wordPath(family, s.rightText, probe).boundingRect().width(),
					wordPath(family, s.leftText, probe).boundingRect().width(), 1.0});
	const double size = std::min(maxSize, probe * maxWidth / widest) * s.textScale;

	QPainterPath right = wordPath(family, s.rightText, size);
	QPainterPath left = wordPath(family, s.leftText, size);

	/* Both words share one baseline, and together they sit in the middle of the height. */
	const QRectF ink = right.boundingRect().united(left.boundingRect());
	const double baseline = h / 2.0 - ink.center().y();
	right.translate(0, baseline);
	left.translate(0, baseline);

	/* Halves of one color show no dividing line, so the words need a real space between them. */
	const double gap = size * (s.rightBox == s.leftBox ? 0.14 : 0.09);
	right.translate(w / 2.0 + gap - slantedEdge(right, h / 2.0, -1), 0);
	left.translate(w / 2.0 - gap - slantedEdge(left, h / 2.0, 1), 0);

	/* The words differ in width, so centre the whole phrase and let the dividing line move with it. */
	const QRectF placed = right.boundingRect().united(left.boundingRect());
	d->lineShift = w / 2.0 - placed.center().x();
	right.translate(d->lineShift, 0);
	left.translate(d->lineShift, 0);

	const double line = w / 2.0 + d->lineShift;
	d->right = halfImage(w, h, line, true, s.rightBox, s.rightInk, right);
	d->left = halfImage(w, h, line, false, s.leftBox, s.leftInk, left);
	d->dirty = true;
}

void releaseSounds(Data *d)
{
	for (int i = 0; i < kSounds; ++i) {
		obs_source_t *old = nullptr;
		{
			std::lock_guard<std::mutex> lock(d->mutex);
			std::swap(old, d->sound[i]);
		}
		if (!old)
			continue;
		obs_source_t *onChannel = obs_get_output_source(kSoundChannel[i]);
		if (onChannel == old)
			obs_set_output_source(kSoundChannel[i], nullptr);
		obs_source_release(onChannel);
		obs_source_release(old);
	}
}

obs_source_t *makeSound(const char *file, float volume)
{
	obs_data_t *s = obs_data_create();
	obs_data_set_bool(s, "is_local_file", true);
	obs_data_set_string(s, "local_file", file);
	obs_data_set_bool(s, "looping", false);
	obs_data_set_bool(s, "close_when_inactive", false);
	obs_data_set_bool(s, "restart_on_activate", false);
	obs_data_set_bool(s, "hw_decode", false);
	obs_data_set_bool(s, "clear_on_media_end", false);
	obs_source_t *source = obs_source_create_private("ffmpeg_source", "Zoominator Split sound", s);
	obs_data_release(s);
	if (source)
		obs_source_set_volume(source, volume);
	return source;
}

/* A file the user picked replaces all three sounds and plays once, from the start. */
void loadSounds(Data *d, obs_data_t *settings)
{
	const bool on = obs_data_get_bool(settings, "sound_on");
	const float volume = (float)obs_data_get_int(settings, "sound_volume") / 100.0f;
	const char *own = obs_data_get_string(settings, "sound_file");
	const QString key = on ? QStringLiteral("on:") + QString::fromUtf8(own) : QStringLiteral("off");
	if (key == d->soundKey) {
		/* Same files: only the volume can have changed. */
		std::lock_guard<std::mutex> lock(d->mutex);
		for (obs_source_t *source : d->sound) {
			if (source)
				obs_source_set_volume(source, volume);
		}
		return;
	}
	d->soundKey = key;
	releaseSounds(d);
	if (!on)
		return;
	obs_source_t *made[kSounds] = {};
	if (*own) {
		made[0] = makeSound(own, volume);
	} else {
		for (int i = 0; i < kSounds; ++i) {
			char *path = obs_module_file(kSoundFiles[i]);
			if (path)
				made[i] = makeSound(path, volume);
			bfree(path);
		}
	}
	std::lock_guard<std::mutex> lock(d->mutex);
	for (int i = 0; i < kSounds; ++i)
		d->sound[i] = made[i];
}

void restartSound(Data *d, int i)
{
	std::lock_guard<std::mutex> lock(d->mutex);
	if (d->sound[i])
		obs_source_media_restart(d->sound[i]);
}

struct StartTask {
	obs_source_t *sound[kSounds];
};

/* Puts this transition's sounds on the output channels and plays the first one (UI thread). */
void startSounds(void *param)
{
	auto *task = static_cast<StartTask *>(param);
	for (int i = 0; i < kSounds; ++i) {
		obs_set_output_source(kSoundChannel[i], task->sound[i]);
		if (i == 0 && task->sound[i])
			obs_source_media_restart(task->sound[i]);
		obs_source_release(task->sound[i]);
	}
	delete task;
}

/* Queues this effect's sounds and plays the first; the other two follow from renderHalves. */
void queueSounds(Data *d)
{
	auto *task = new StartTask();
	{
		std::lock_guard<std::mutex> lock(d->mutex);
		for (int i = 0; i < kSounds; ++i)
			task->sound[i] = obs_source_get_ref(d->sound[i]);
	}
	d->stage = 1;
	obs_queue_task(OBS_TASK_UI, startSounds, task, false);
}

const char *getName(void *)
{
	return obs_module_text("Split.Name");
}

void update(void *data, obs_data_t *settings)
{
	auto *d = static_cast<Data *>(data);
	Style s;
	s.rightText = QString::fromUtf8(obs_data_get_string(settings, "right_text"));
	s.leftText = QString::fromUtf8(obs_data_get_string(settings, "left_text"));
	s.rightBox = colorFromObs(obs_data_get_int(settings, "right_box"));
	s.rightInk = colorFromObs(obs_data_get_int(settings, "right_ink"));
	s.leftBox = colorFromObs(obs_data_get_int(settings, "left_box"));
	s.leftInk = colorFromObs(obs_data_get_int(settings, "left_ink"));
	s.textScale = (double)obs_data_get_int(settings, "text_scale") / 100.0;

	s.fontFile = QString::fromUtf8(obs_data_get_string(settings, "font_file"));
	if (s.fontFile.isEmpty()) {
		const bool extraBold = obs_data_get_int(settings, "font_weight") == 800;
		char *path = obs_module_file(extraBold ? "fonts/Arad-ExtraBold.ttf" : "fonts/Arad-Black.ttf");
		s.fontFile = QString::fromUtf8(path ? path : "");
		bfree(path);
	}

	d->durationMs = (int)obs_data_get_int(settings, "duration_ms");
	d->softness = (int)obs_data_get_int(settings, "softness");
	d->pauseMs = (int)obs_data_get_int(settings, "half_pause_ms");
	if (obs_source_get_type(d->context) == OBS_SOURCE_TYPE_TRANSITION)
		obs_transition_enable_fixed(d->context, true, (uint32_t)std::lround(timingOf(d).total() * 1000.0));

	loadSounds(d, settings);

	d->glowOn = obs_data_get_bool(settings, "glow_on");
	d->impactOn = obs_data_get_bool(settings, "impact_on");
	d->shadowOn = obs_data_get_bool(settings, "shadow_on");
	d->glowColor = (uint32_t)obs_data_get_int(settings, "glow_color") | 0xFF000000u;

	obs_video_info ovi = {};
	const bool haveVideo = obs_get_video_info(&ovi);

	std::lock_guard<std::mutex> lock(d->mutex);
	const bool sameCanvas = haveVideo && d->left.width() == (int)ovi.base_width &&
				d->left.height() == (int)ovi.base_height;
	if (s == d->style && sameCanvas)
		return;
	d->style = s;
	d->left = QImage();
	d->right = QImage();
	if (haveVideo)
		buildImages(d, (int)ovi.base_width, (int)ovi.base_height);
}

void *create(obs_data_t *settings, obs_source_t *source)
{
	char *path = obs_module_file("split_transition.effect");
	if (!path) {
		obs_log(LOG_WARNING, "[Zoominator] split transition: shader file not found");
		return nullptr;
	}
	char *error = nullptr;
	obs_enter_graphics();
	gs_effect_t *effect = gs_effect_create_from_file(path, &error);
	obs_leave_graphics();
	bfree(path);
	if (!effect) {
		obs_log(LOG_WARNING, "[Zoominator] split transition: shader failed to load: %s",
			error ? error : "(no message)");
		bfree(error);
		return nullptr;
	}
	bfree(error);

	auto *d = new Data();
	d->context = source;
	d->effect = effect;
	d->pA = gs_effect_get_param_by_name(effect, "tex_a");
	d->pB = gs_effect_get_param_by_name(effect, "tex_b");
	d->pLeft = gs_effect_get_param_by_name(effect, "tex_left");
	d->pRight = gs_effect_get_param_by_name(effect, "tex_right");
	d->pShowB = gs_effect_get_param_by_name(effect, "show_b");
	d->pShift = gs_effect_get_param_by_name(effect, "shift");
	d->pBlur = gs_effect_get_param_by_name(effect, "blur");
	d->pLineCenter = gs_effect_get_param_by_name(effect, "line_center");
	d->pLineLean = gs_effect_get_param_by_name(effect, "line_lean");
	d->pGlowColor = gs_effect_get_param_by_name(effect, "glow_color");
	d->pGlow = gs_effect_get_param_by_name(effect, "glow");
	d->pShade = gs_effect_get_param_by_name(effect, "shade");
	d->pPunch = gs_effect_get_param_by_name(effect, "punch");
	update(d, settings);
	return d;
}

void destroy(void *data)
{
	auto *d = static_cast<Data *>(data);
	releaseSounds(d);
	obs_enter_graphics();
	gs_texture_destroy(d->texLeft);
	gs_texture_destroy(d->texRight);
	gs_effect_destroy(d->effect);
	obs_leave_graphics();
	delete d;
}

gs_texture_t *upload(const QImage &image)
{
	const uint8_t *bits = image.constBits();
	return gs_texture_create((uint32_t)image.width(), (uint32_t)image.height(), GS_BGRA, 1, &bits, 0);
}

/* Draws the halves at position t (0..1). A transition passes the two scenes; the overlay passes none and the
 * halves are blended over whatever is below it. */
void renderHalves(Data *d, gs_texture_t *a, gs_texture_t *b, float t, uint32_t cx, uint32_t cy)
{

	double lineShift = 0.0;
	{
		std::lock_guard<std::mutex> lock(d->mutex);
		/* The canvas size may have changed since the pictures were drawn. */
		if (d->left.width() != (int)cx || d->left.height() != (int)cy)
			buildImages(d, (int)cx, (int)cy);
		if (d->dirty) {
			gs_texture_destroy(d->texLeft);
			gs_texture_destroy(d->texRight);
			d->texLeft = upload(d->left);
			d->texRight = upload(d->right);
			d->dirty = false;
		}
		lineShift = d->lineShift;
	}
	if (!d->texLeft || !d->texRight)
		return;

	const Timing timing = timingOf(d);
	const double real = t * timing.total();
	const float seconds = (float)timing.clock(real);
	/* Each plays once, even when the transition is drawn twice a frame (preview and program). */
	int expected = 1;
	if (seconds >= kHitAt && d->stage.compare_exchange_strong(expected, 2))
		restartSound(d, 1);
	expected = 2;
	if (seconds >= kOpenAt && d->stage.compare_exchange_strong(expected, 0))
		restartSound(d, 2);
	const float off = offsetAfter(timing, real);
	/* A half that is fully open has moved this share of the canvas width. */
	const float travel = 0.5f + (float)((kSlant * cy / 2.0 + std::fabs(lineShift)) / cx);
	/* Motion blur: the distance covered around this moment. The shader fades the ends of the streak, so it looks
	 * about half as long as this. */
	const double shutter = kShutter * timing.scale / 2.0;
	const float blur =
		std::fabs(offsetAfter(timing, real + shutter) - offsetAfter(timing, real - shutter)) * travel;

	const bool previous = gs_framebuffer_srgb_enabled();
	gs_enable_framebuffer_srgb(true);
	const bool overlay = !a;
	if (!overlay) {
		gs_effect_set_texture_srgb(d->pA, a);
		gs_effect_set_texture_srgb(d->pB, b);
	}
	gs_effect_set_texture_srgb(d->pLeft, d->texLeft);
	gs_effect_set_texture_srgb(d->pRight, d->texRight);
	/* Nothing is drawn along the edges while they are off screen. */
	const float open = off * travel;
	const float onScreen = std::clamp((travel - open) / 0.15f, 0.0f, 1.0f);
	const float since = seconds - kImpactAt;
	const float hit = d->impactOn && since >= 0.0f ? std::exp(-since / 0.10f) : 0.0f;
	vec4 glowColor;
	vec4_from_rgba_srgb(&glowColor, d->glowColor.load());
	gs_effect_set_float(d->pLineCenter, (float)(0.5 + lineShift / cx));
	gs_effect_set_float(d->pLineLean, (float)(kSlant * cy / 2.0 / cx));
	gs_effect_set_vec4(d->pGlowColor, &glowColor);
	gs_effect_set_float(d->pGlow, d->glowOn ? onScreen : 0.0f);
	gs_effect_set_float(d->pShade, d->shadowOn ? 0.7f * onScreen : 0.0f);
	gs_effect_set_float(d->pPunch, 0.015f * hit);
	/* The scene changes while the screen is completely covered. */
	gs_effect_set_float(d->pShowB, seconds >= kLength / 2.0f ? 1.0f : 0.0f);
	gs_effect_set_float(d->pShift, off * travel);
	gs_effect_set_float(d->pBlur, blur);
	const char *technique = blur > 0.0f ? "Draw" : "DrawStill";
	if (overlay) {
		technique = blur > 0.0f ? "Overlay" : "OverlayStill";
		/* The shader returns premultiplied colour. */
		gs_blend_state_push();
		gs_blend_function(GS_BLEND_ONE, GS_BLEND_INVSRCALPHA);
	}
	while (gs_effect_loop(d->effect, technique))
		gs_draw_sprite(nullptr, 0, cx, cy);
	if (overlay)
		gs_blend_state_pop();
	gs_enable_framebuffer_srgb(previous);
}

void draw(void *data, gs_texture_t *a, gs_texture_t *b, float t, uint32_t cx, uint32_t cy)
{
	renderHalves(static_cast<Data *>(data), a, b, t, cx, cy);
}

void transitionStart(void *data)
{
	queueSounds(static_cast<Data *>(data));
}

void videoRender(void *data, gs_effect_t *)
{
	auto *d = static_cast<Data *>(data);
	obs_transition_video_render(d->context, draw);
}

float mixA(void *, float t)
{
	return 1.0f - t;
}

float mixB(void *, float t)
{
	return t;
}

bool audioRender(void *data, uint64_t *ts_out, struct obs_source_audio_mix *audio, uint32_t mixers, size_t channels,
		 size_t sample_rate)
{
	auto *d = static_cast<Data *>(data);
	return obs_transition_audio_render(d->context, ts_out, audio, mixers, channels, sample_rate, mixA, mixB);
}

enum gs_color_space colorSpace(void *data, size_t, const enum gs_color_space *)
{
	auto *d = static_cast<Data *>(data);
	return obs_transition_video_get_color_space(d->context);
}

void defaults(obs_data_t *settings)
{
	obs_data_set_default_string(settings, "right_text", "مهندسین");
	obs_data_set_default_string(settings, "left_text", "سایت");
	/* Colours are stored as 0xAABBGGRR. */
	obs_data_set_default_int(settings, "right_box", 0xFFFFF2EC);
	obs_data_set_default_int(settings, "right_ink", 0xFFFF6000);
	obs_data_set_default_int(settings, "left_box", 0xFFFFF2EC);
	obs_data_set_default_int(settings, "left_ink", 0xFFFF6000);
	obs_data_set_default_int(settings, "font_weight", 900);
	obs_data_set_default_string(settings, "font_file", "");
	obs_data_set_default_int(settings, "text_scale", 85);
	obs_data_set_default_int(settings, "duration_ms", 1800);
	obs_data_set_default_int(settings, "softness", 55);
	obs_data_set_default_int(settings, "half_pause_ms", kUsualPauseMs);
	obs_data_set_default_bool(settings, "glow_on", true);
	obs_data_set_default_int(settings, "glow_color", 0xFFFFF2EC);
	obs_data_set_default_bool(settings, "impact_on", true);
	obs_data_set_default_bool(settings, "shadow_on", true);
	obs_data_set_default_bool(settings, "sound_on", true);
	obs_data_set_default_int(settings, "sound_volume", 50);
	obs_data_set_default_string(settings, "sound_file", "");
}

void addSettings(obs_properties_t *props)
{
	obs_properties_add_text(props, "right_text", obs_module_text("Split.RightText"), OBS_TEXT_DEFAULT);
	obs_properties_add_color(props, "right_box", obs_module_text("Split.RightBox"));
	obs_properties_add_color(props, "right_ink", obs_module_text("Split.RightInk"));
	obs_properties_add_text(props, "left_text", obs_module_text("Split.LeftText"), OBS_TEXT_DEFAULT);
	obs_properties_add_color(props, "left_box", obs_module_text("Split.LeftBox"));
	obs_properties_add_color(props, "left_ink", obs_module_text("Split.LeftInk"));
	obs_property_t *weight = obs_properties_add_list(props, "font_weight", obs_module_text("Split.Weight"),
							 OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_INT);
	obs_property_list_add_int(weight, "Arad Black", 900);
	obs_property_list_add_int(weight, "Arad ExtraBold", 800);
	obs_properties_add_path(props, "font_file", obs_module_text("Split.FontFile"), OBS_PATH_FILE,
				"Fonts (*.ttf *.otf)", nullptr);
	obs_properties_add_int_slider(props, "text_scale", obs_module_text("Split.TextScale"), 50, 140, 1);
	obs_properties_add_int_slider(props, "duration_ms", obs_module_text("Split.Duration"), 1000, 6000, 10);
	obs_properties_add_int_slider(props, "softness", obs_module_text("Split.Softness"), 0, 100, 1);
	obs_properties_add_int_slider(props, "half_pause_ms", obs_module_text("Split.Pause"), 0, 3000, 10);
	obs_properties_add_bool(props, "glow_on", obs_module_text("Split.GlowOn"));
	obs_properties_add_color(props, "glow_color", obs_module_text("Split.GlowColor"));
	obs_properties_add_bool(props, "impact_on", obs_module_text("Split.ImpactOn"));
	obs_properties_add_bool(props, "shadow_on", obs_module_text("Split.ShadowOn"));
	obs_properties_add_bool(props, "sound_on", obs_module_text("Split.SoundOn"));
	obs_properties_add_int_slider(props, "sound_volume", obs_module_text("Split.SoundVolume"), 0, 100, 1);
	obs_properties_add_path(props, "sound_file", obs_module_text("Split.SoundFile"), OBS_PATH_FILE,
				"Audio (*.wav *.mp3 *.ogg *.m4a *.flac)", nullptr);
}

obs_properties_t *properties(void *)
{
	obs_properties_t *props = obs_properties_create();
	addSettings(props);
	return props;
}

/* ---- The overlay: the same animation as a source, started by a hotkey or a button ---- */

const char *overlayName(void *)
{
	return obs_module_text("Split.OverlayName");
}

void overlayHotkey(void *data, obs_hotkey_id, obs_hotkey_t *, bool pressed)
{
	auto *d = static_cast<Data *>(data);
	/* A copy in a scene that is not on air stays quiet. */
	if (pressed && obs_source_active(d->context))
		d->playRequested = true;
}

void overlayHoldHotkey(void *data, obs_hotkey_id, obs_hotkey_t *, bool pressed)
{
	auto *d = static_cast<Data *>(data);
	if (pressed && obs_source_active(d->context))
		d->holdRequested = true;
}

bool overlayHoldClicked(obs_properties_t *, obs_property_t *, void *data)
{
	if (data)
		static_cast<Data *>(data)->holdRequested = true;
	return false;
}

bool overlayPlayClicked(obs_properties_t *, obs_property_t *, void *data)
{
	if (data)
		static_cast<Data *>(data)->playRequested = true;
	return false;
}

/* Lets the outro change the scene behind the halves: starts the animation, unless the halves already cover the
 * picture or are on their way there. "delay_ms" is how long until they cover it and "open_ms" how long from then
 * until they part again. Nothing is accepted while they are opening. */
void overlayCoverProc(void *data, calldata_t *cd)
{
	auto *d = static_cast<Data *>(data);
	const Timing timing = timingOf(d);
	const float progress = d->progress.load();
	const bool idle = progress < 0.0f;
	/* Where the animation's clock is. */
	const double at = idle ? 0.0 : timing.clock(progress * timing.total());
	const bool accepted = idle || at < kPartAt;
	if (idle)
		d->playRequested = true;
	const double covered = std::max((double)kCoveredAt, at);
	calldata_set_bool(cd, "accepted", accepted);
	calldata_set_int(cd, "delay_ms", (long long)((timing.real(covered) - timing.real(at)) * 1000.0));
	calldata_set_int(cd, "open_ms", (long long)((timing.real(kPartAt) - timing.real(covered)) * 1000.0));
}

void *overlayCreate(obs_data_t *settings, obs_source_t *source)
{
	auto *d = static_cast<Data *>(create(settings, source));
	if (d)
		proc_handler_add(obs_source_get_proc_handler(source),
				 "void cover(out bool accepted, out int delay_ms, out int open_ms)", overlayCoverProc,
				 d);
	if (d)
		d->hotkey = obs_hotkey_register_source(source, "zoominator_split_overlay.play",
						       obs_module_text("Split.Play"), overlayHotkey, d);
	if (d)
		d->holdHotkey = obs_hotkey_register_source(source, "zoominator_split_overlay.hold",
							   obs_module_text("Split.Hold"), overlayHoldHotkey, d);
	return d;
}

void overlayDestroy(void *data)
{
	auto *d = static_cast<Data *>(data);
	if (d->hotkey != OBS_INVALID_HOTKEY_ID)
		obs_hotkey_unregister(d->hotkey);
	if (d->holdHotkey != OBS_INVALID_HOTKEY_ID)
		obs_hotkey_unregister(d->holdHotkey);
	destroy(d);
}

void overlayUpdate(void *data, obs_data_t *settings)
{
	update(data, settings);
	static_cast<Data *>(data)->changed = true;
}

/* Plays once after a change to the settings, when they have stopped moving (a slider sends many). Never into a
 * recording or a stream, and not over an overlay that is being held closed: that one shows the change as it is. */
void previewChange(Data *d, float seconds)
{
	if (d->changed.exchange(false))
		d->previewIn = 0.4;
	if (d->previewIn <= 0.0)
		return;
	d->previewIn -= seconds;
	if (d->previewIn > 0.0 || (d->holding && d->progress.load() >= 0.0f) || obs_frontend_recording_active() ||
	    obs_frontend_streaming_active())
		return;
	d->holding = false;
	d->elapsed = 0.0;
	d->progress = 0.0f;
	queueSounds(d);
}

void overlayTick(void *data, float seconds)
{
	auto *d = static_cast<Data *>(data);
	previewChange(d, seconds);
	const bool idle = d->progress.load() < 0.0f;
	const bool play = d->playRequested.exchange(false);
	const bool hold = d->holdRequested.exchange(false);
	/* While it is playing or held, only the hold request counts: it lets a held overlay go. */
	if ((play || hold) && idle) {
		d->holding = hold;
		d->elapsed = 0.0;
		d->progress = 0.0f;
		queueSounds(d);
		return;
	}
	if (idle)
		return;
	if (hold)
		d->holding = false;
	const Timing timing = timingOf(d);
	const double length = timing.total();
	const double stop = timing.real(kHoldAt);
	d->elapsed += seconds;
	if (d->holding)
		d->elapsed = std::min(d->elapsed, stop);
	const double t = d->elapsed / length;
	d->progress = t >= 1.0 ? -1.0f : (float)t;
}

void overlayRender(void *data, gs_effect_t *)
{
	auto *d = static_cast<Data *>(data);
	const float t = d->progress.load();
	obs_video_info ovi = {};
	if (t < 0.0f || !obs_get_video_info(&ovi))
		return;
	renderHalves(d, nullptr, nullptr, t, ovi.base_width, ovi.base_height);
}

uint32_t overlayWidth(void *)
{
	obs_video_info ovi = {};
	return obs_get_video_info(&ovi) ? ovi.base_width : 0;
}

uint32_t overlayHeight(void *)
{
	obs_video_info ovi = {};
	return obs_get_video_info(&ovi) ? ovi.base_height : 0;
}

obs_properties_t *overlayProperties(void *data)
{
	/* The buttons come first, to be at hand without scrolling. */
	obs_properties_t *props = obs_properties_create();
	obs_properties_add_button2(props, "play", obs_module_text("Split.Play"), overlayPlayClicked, data);
	obs_properties_add_button2(props, "hold", obs_module_text("Split.Hold"), overlayHoldClicked, data);
	obs_properties_add_text(props, "hotkey_hint", obs_module_text("Split.HotkeyHint"), OBS_TEXT_INFO);
	addSettings(props);
	return props;
}

void registerOverlay()
{
	obs_source_info info = {};
	info.id = kOverlayId;
	info.type = OBS_SOURCE_TYPE_INPUT;
	info.output_flags = OBS_SOURCE_VIDEO | OBS_SOURCE_CUSTOM_DRAW | OBS_SOURCE_SRGB;
	info.get_name = overlayName;
	info.create = overlayCreate;
	info.destroy = overlayDestroy;
	info.update = overlayUpdate;
	info.get_defaults = defaults;
	info.get_properties = overlayProperties;
	info.video_tick = overlayTick;
	info.video_render = overlayRender;
	info.get_width = overlayWidth;
	info.get_height = overlayHeight;
	obs_register_source(&info);
}

} // namespace

void registerTransition()
{
	obs_source_info info = {};
	info.id = kId;
	info.type = OBS_SOURCE_TYPE_TRANSITION;
	info.get_name = getName;
	info.create = create;
	info.destroy = destroy;
	info.update = update;
	info.get_defaults = defaults;
	info.get_properties = properties;
	info.video_render = videoRender;
	info.audio_render = audioRender;
	info.video_get_color_space = colorSpace;
	info.transition_start = transitionStart;
	obs_register_source(&info);

	registerOverlay();
}

} // namespace zoominator_split
