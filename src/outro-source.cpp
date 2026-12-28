#include "outro-source.hpp"

#include <obs-module.h>
#include <obs-frontend-api.h>
#include <util/platform.h>

#include <QCoreApplication>
#include <QFont>
#include <QImage>
#include <QPainter>
#include <QPainterPath>
#include <QConicalGradient>
#include <QLinearGradient>
#include <QString>
#include <QStringList>
#include <QTimer>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <mutex>
#include <vector>

#include "paint-helpers.hpp"
#include "zoominator-controller.hpp"

namespace zoominator_outro {
namespace {

constexpr const char *kId = "zoominator_outro";
constexpr const char *kSplitId = "zoominator_split_overlay";
/* The chat slides up from the bottom like an app opening, and back down on leaving. */
/* How far a slide is at p (0..1): starts gently, speeds up and settles gently. */
double eased(double p)
{
	p = std::clamp(p, 0.0, 1.0);
	return p < 0.5 ? 4.0 * p * p * p : 1.0 - std::pow(2.0 - 2.0 * p, 3.0) / 2.0;
}

/* How long the two halves stay together, seconds, and how far their slanted edge leans (share of the height). */
constexpr double kHoldSec = 0.6, kLean = 0.09;

/* The painted parts of the chat. */
enum Piece {
	HeaderPart, /* back arrow, name, status and call icons */
	Ring,       /* round the large webcam */
	NamePart,
	FirstBubble,
	SecondBubble,
	TypingBubble,
	TypingDot,
	ReplyBubble, /* the message the viewer is invited to send */
	InputBar,
	Placeholder,
	Typed, /* the reply while it is typed into the input bar */
	InputIcons,
	Send,
	Blank,     /* where the webcam goes, for when there is none */
	RightWord, /* the two words of the page name, one on each half */
	LeftWord,
	PieceCount
};

/* The chat is designed on a 1080x1920 column and scaled to fit the canvas. */
constexpr double kRefW = 1080.0, kRefH = 1920.0;

struct Look {
	QString headline, line, button, reply, handle;
	QColor background;
	int camSize = 38;   /* diameter of the large webcam, share of the column width, % */
	int camY = 27;      /* middle of the large webcam, share of the column height, % */
	int slideMs = 900;  /* time to come in, and the same to leave */
	bool halves = true; /* in behind two halves that meet, instead of from the bottom */
};

/* A painted part: its texture and where it goes, in canvas pixels. */
struct Part {
	gs_texture_t *texture = nullptr;
	float x = 0.0f, y = 0.0f, w = 0.0f, h = 0.0f;
};

struct Data {
	obs_source_t *context = nullptr;
	gs_effect_t *effect = nullptr; /* title.effect */
	gs_eparam_t *pImage = nullptr, *pOpacity = nullptr;
	gs_effect_t *circle = nullptr;     /* outro.effect */
	gs_texrender_t *camShot = nullptr; /* graphics thread only */

	std::mutex mutex; /* guards look, dirty, the canvas size and the webcam */
	Look look;
	bool dirty = true;
	int canvasW = 0, canvasH = 0;

	/* The webcam while shown: a strong ref, the part of its picture that goes in the circle and its mirroring. */
	obs_source_t *camSource = nullptr;
	float camShare = 1.0f; /* side of that square as a share of the picture's shorter side */
	obs_sceneitem_crop camCrop = {};
	uint32_t camFlip = 0;

	std::atomic<uint64_t> shownSince{0};   /* 0 = not shown */
	std::atomic<uint64_t> leavingSince{0}; /* 0 = not sliding out */

	/* Graphics thread only. */
	Part parts[PieceCount];
	gs_texture_t *backdrop = nullptr; /* one pixel of the background colour */
	int replyLength = 1;
	float lineCenter = 0.5f; /* where the halves meet, between the words (share of the width) */

	/* UI thread only. */
	QString camName; /* empty = the webcam chosen in Zoominator's settings */
	bool busy = false;
	bool shown = false;

	obs_hotkey_id hotkey = OBS_INVALID_HOTKEY_ID;
};

/* An empty picture of w x h reference units, at the canvas' scale. */
QImage blankImage(double w, double h, double scale)
{
	QImage image(std::max(1, (int)std::ceil(w * scale)), std::max(1, (int)std::ceil(h * scale)),
		     QImage::Format_ARGB32_Premultiplied);
	image.fill(Qt::transparent);
	return image;
}

/* A painter that draws in reference units. */
struct RefPainter : QPainter {
	RefPainter(QImage &image, double scale) : QPainter(&image)
	{
		setRenderHint(QPainter::Antialiasing);
		setRenderHint(QPainter::TextAntialiasing);
		this->scale(scale, scale);
		setPen(Qt::NoPen);
	}
};

bool isRightToLeft(const QString &text)
{
	return std::any_of(text.begin(), text.end(),
			   [](QChar c) { return c.direction() == QChar::DirR || c.direction() == QChar::DirAL; });
}

QFont chatFont(const QString &family, int pixelSize, QFont::Weight weight)
{
	QFont font(family);
	font.setPixelSize(pixelSize);
	font.setWeight(weight);
	return font;
}

/* drawText (not glyph outlines) so that emoji in a message come from a fallback font. */
void drawLine(QPainter &p, const QRectF &box, const QFont &font, const QColor &ink, const QString &text,
	      Qt::Alignment align)
{
	p.save();
	p.setFont(font);
	p.setPen(ink);
	p.setLayoutDirection(isRightToLeft(text) ? Qt::RightToLeft : Qt::LeftToRight);
	p.drawText(box, int(align | Qt::AlignAbsolute) | Qt::AlignVCenter | Qt::TextDontClip, text);
	p.restore();
}

/* A message bubble as wide as its text, at most maxWidth of text. */
QImage paintBubble(const QString &text, const QFont &font, const QBrush *gradient, double scale, double &w, double &h)
{
	const int flags = Qt::TextWordWrap | Qt::AlignCenter;
	const QFontMetricsF metrics(font);
	const QRectF need = metrics.boundingRect(QRectF(0, 0, 780, 4000), flags, text);
	w = std::ceil(need.width()) + 96.0;
	h = std::max(108.0, std::ceil(need.height()) + 36.0);

	QImage image = blankImage(w, h, scale);
	RefPainter p(image, scale);
	if (gradient)
		p.setBrush(*gradient);
	else
		p.setBrush(QColor(38, 38, 38));
	p.drawRoundedRect(QRectF(0, 0, w, h), 54, 54);
	p.setFont(font);
	p.setPen(Qt::white);
	p.setLayoutDirection(isRightToLeft(text) ? Qt::RightToLeft : Qt::LeftToRight);
	p.drawText(QRectF(8, 0, w - 16, h), flags, text);
	p.end();
	return image;
}

/* The icons are simple line drawings on a 24 x 24 grid. */
void drawIcon(QPainter &p, double x, double y, double size, const QPainterPath &path)
{
	p.save();
	p.translate(x, y);
	p.scale(size / 24.0, size / 24.0);
	p.setBrush(Qt::NoBrush);
	p.setPen(QPen(Qt::white, 1.8, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
	p.drawPath(path);
	p.restore();
}

QPainterPath backIcon()
{
	QPainterPath path(QPointF(9, 5));
	path.lineTo(16, 12);
	path.lineTo(9, 19);
	return path;
}

QPainterPath callIcon()
{
	QPainterPath path(QPointF(5, 4));
	path.lineTo(9, 4);
	path.lineTo(11, 9);
	path.lineTo(8, 11);
	path.cubicTo(9.5, 14, 11, 15.5, 14, 17);
	path.lineTo(16, 14);
	path.lineTo(21, 16);
	path.lineTo(21, 19);
	path.cubicTo(21, 20, 20, 21, 19, 21);
	path.cubicTo(10, 20.5, 3.5, 14, 3, 6);
	path.cubicTo(3, 5, 4, 4, 5, 4);
	return path;
}

QPainterPath videoIcon()
{
	QPainterPath path;
	path.addRoundedRect(3, 6, 12, 12, 3, 3);
	path.moveTo(15, 10);
	path.lineTo(21, 7);
	path.lineTo(21, 17);
	path.lineTo(15, 14);
	return path;
}

QPainterPath cameraIcon()
{
	QPainterPath path;
	path.addRoundedRect(3, 7, 18, 13, 4, 4);
	path.addEllipse(QPointF(12, 13.5), 3.5, 3.5);
	path.moveTo(8, 7);
	path.lineTo(10, 4);
	path.lineTo(14, 4);
	path.lineTo(16, 7);
	return path;
}

QPainterPath micIcon()
{
	QPainterPath path;
	path.addRoundedRect(9, 3, 6, 11, 3, 3);
	path.moveTo(5, 11);
	path.cubicTo(5, 20, 19, 20, 19, 11);
	path.moveTo(12, 18);
	path.lineTo(12, 21);
	return path;
}

QPainterPath pictureIcon()
{
	QPainterPath path;
	path.addRoundedRect(3, 3, 18, 18, 4, 4);
	path.addEllipse(QPointF(9, 9), 1.6, 1.6);
	path.moveTo(4, 18);
	path.lineTo(10, 12);
	path.lineTo(15, 17);
	path.lineTo(17, 15);
	path.lineTo(21, 19);
	return path;
}

/* The webcam's diameter and middle on this canvas, in pixels. */
void camPlace(const Look &look, int cw, int ch, double &size, double &cx, double &cy)
{
	const double scale = std::min(cw / kRefW, ch / kRefH);
	size = kRefW * scale * look.camSize / 100.0;
	cx = cw / 2.0;
	cy = (ch - kRefH * scale) / 2.0 + kRefH * scale * look.camY / 100.0;
}

/* Paints and uploads everything. Caller holds d->mutex and is on the graphics thread. */
void buildTextures(Data *d, int cw, int ch)
{
	const Look &look = d->look;
	char *path = obs_module_file("fonts/Arad-Black.ttf");
	const QString black = fontFamilyOfFile(QString::fromUtf8(path ? path : ""));
	bfree(path);
	path = obs_module_file("fonts/Arad-ExtraBold.ttf");
	const QString bold = fontFamilyOfFile(QString::fromUtf8(path ? path : ""));
	bfree(path);

	const double scale = std::min(cw / kRefW, ch / kRefH);
	const double left = (cw - kRefW * scale) / 2.0;
	const double top = (ch - kRefH * scale) / 2.0;

	for (Part &part : d->parts) {
		gs_texture_destroy(part.texture);
		part = Part();
	}
	/* Uploads a picture and places its top left corner at (x, y) of the reference column. */
	const auto put = [&](Piece piece, const QImage &picture, double x, double y) {
		const QImage image = picture.convertToFormat(QImage::Format_ARGB32);
		const uint8_t *bits = image.constBits();
		Part &part = d->parts[piece];
		part.texture =
			gs_texture_create((uint32_t)image.width(), (uint32_t)image.height(), GS_BGRA, 1, &bits, 0);
		part.x = (float)std::round(left + x * scale);
		part.y = (float)std::round(top + y * scale);
		part.w = (float)image.width();
		part.h = (float)image.height();
	};

	const QColor grey(142, 142, 142);
	const QString status = QString::fromUtf8("فعال");
	const QString send = QString::fromUtf8("ارسال");

	{
		QImage image = blankImage(kRefW, 140, scale);
		RefPainter p(image, scale);
		drawIcon(p, 984, 40, 56, backIcon());
		drawIcon(p, 50, 40, 56, videoIcon());
		drawIcon(p, 150, 40, 56, callIcon());
		drawLine(p, QRectF(300, 14, 530, 62), chatFont(black, 40, QFont::Black), Qt::white, look.handle,
			 Qt::AlignRight);
		drawLine(p, QRectF(300, 76, 530, 44), chatFont(bold, 30, QFont::ExtraBold), grey, status,
			 Qt::AlignRight);
		p.end();
		put(HeaderPart, image, 0, 110);
	}

	const double diameter = kRefW * look.camSize / 100.0;
	const double camY = kRefH * look.camY / 100.0;
	{
		const double side = diameter + 48.0;
		QImage image = blankImage(side, side, scale);
		RefPainter p(image, scale);
		QConicalGradient colors(side / 2.0, side / 2.0, 90);
		const QColor stops[] = {QColor(0xfe, 0xda, 0x75), QColor(0x4f, 0x5b, 0xd5), QColor(0x96, 0x2f, 0xbf),
					QColor(0xd6, 0x29, 0x76), QColor(0xfa, 0x7e, 0x1e), QColor(0xfe, 0xda, 0x75)};
		for (int i = 0; i < 6; ++i)
			colors.setColorAt(i / 5.0, stops[i]);
		p.setBrush(Qt::NoBrush);
		p.setPen(QPen(QBrush(colors), 12));
		p.drawEllipse(QRectF(6, 6, side - 12, side - 12));
		p.end();
		put(Ring, image, (kRefW - side) / 2.0, camY - side / 2.0);
	}
	{
		QImage image = blankImage(64, 64, scale);
		RefPainter p(image, scale);
		p.setBrush(QColor(52, 58, 72));
		p.drawEllipse(QRectF(0, 0, 64, 64));
		p.end();
		put(Blank, image, 0, 0);
	}

	const double nameTop = camY + diameter / 2.0 + 58.0;
	{
		QImage image = blankImage(kRefW, 80, scale);
		RefPainter p(image, scale);
		drawLine(p, QRectF(40, 0, kRefW - 80, 80), chatFont(black, 52, QFont::Black), Qt::white, look.handle,
			 Qt::AlignHCenter);
		p.end();
		put(NamePart, image, 0, nameTop);
	}

	/* Incoming messages line up on the right, the viewer's own on the left. */
	const QFont message = chatFont(bold, 42, QFont::ExtraBold);
	const double incomingRight = kRefW - 150.0;
	double y = nameTop + 120.0;
	double w = 0.0, h = 0.0;
	if (!look.headline.isEmpty()) {
		const QImage image = paintBubble(look.headline, message, nullptr, scale, w, h);
		put(FirstBubble, image, incomingRight - w, y);
		y += h + 32.0;
	}
	if (!look.line.isEmpty()) {
		const QImage image = paintBubble(look.line, message, nullptr, scale, w, h);
		put(SecondBubble, image, incomingRight - w, y);
		y += h + 32.0;
	}
	{
		QImage image = blankImage(200, 108, scale);
		RefPainter p(image, scale);
		p.setBrush(QColor(38, 38, 38));
		p.drawRoundedRect(QRectF(0, 0, 200, 108), 54, 54);
		p.end();
		put(TypingBubble, image, incomingRight - 200.0, 0);

		QImage dot = blankImage(20, 20, scale);
		RefPainter q(dot, scale);
		q.setBrush(QColor(153, 153, 153));
		q.drawEllipse(QRectF(0, 0, 20, 20));
		q.end();
		put(TypingDot, dot, incomingRight - 200.0 + 52.0, 44);
	}
	y += 40.0;
	if (!look.reply.isEmpty()) {
		const QFont own = chatFont(black, 46, QFont::Black);
		const QRectF need = QFontMetricsF(own).boundingRect(QRectF(0, 0, 780, 4000),
								    Qt::TextWordWrap | Qt::AlignCenter, look.reply);
		QLinearGradient colors(0, 0, std::ceil(need.width()) + 96.0, 0);
		colors.setColorAt(0.0, QColor(0x3b, 0x7b, 0xff));
		colors.setColorAt(0.6, QColor(0x8a, 0x3f, 0xfc));
		colors.setColorAt(1.0, QColor(0xc8, 0x37, 0xab));
		const QBrush brush(colors);
		const QImage image = paintBubble(look.reply, own, &brush, scale, w, h);
		put(ReplyBubble, image, 50, y);
		y += h + 90.0;
	} else {
		y += 100.0;
	}

	const double barTop = y;
	{
		QImage image = blankImage(1000, 132, scale);
		RefPainter p(image, scale);
		p.setPen(QPen(QColor(51, 51, 51), 3));
		p.setBrush(Qt::NoBrush);
		p.drawRoundedRect(QRectF(2, 2, 996, 128), 64, 64);
		p.setPen(Qt::NoPen);
		p.setBrush(QColor(0x3b, 0x7b, 0xff));
		p.drawEllipse(QRectF(1000 - 112, 17, 98, 98));
		drawIcon(p, 1000 - 89, 40, 52, cameraIcon());
		p.end();
		put(InputBar, image, 40, barTop);
	}
	const QFont input = chatFont(bold, 40, QFont::ExtraBold);
	const auto inputText = [&](Piece piece, const QString &text, const QColor &ink) {
		if (text.isEmpty())
			return;
		/* As wide as the text, so that typing can uncover it from its start. */
		const double width = std::min(660.0, std::ceil(QFontMetricsF(input).horizontalAdvance(text)) + 8.0);
		QImage image = blankImage(width, 80, scale);
		RefPainter p(image, scale);
		p.setClipRect(QRectF(0, 0, width, 80));
		drawLine(p, QRectF(0, 0, width - 4, 80), input, ink, text, Qt::AlignRight);
		p.end();
		put(piece, image, 40 + 1000 - 145 - width, barTop + 26);
	};
	inputText(Placeholder, look.button, grey);
	inputText(Typed, look.reply, Qt::white);
	d->replyLength = std::max(1, (int)look.reply.size());
	{
		QImage image = blankImage(150, 60, scale);
		RefPainter p(image, scale);
		drawIcon(p, 0, 2, 56, pictureIcon());
		drawIcon(p, 90, 2, 56, micIcon());
		p.end();
		put(InputIcons, image, 80, barTop + 36);
	}
	{
		QImage image = blankImage(150, 80, scale);
		RefPainter p(image, scale);
		drawLine(p, QRectF(0, 0, 150, 80), chatFont(black, 40, QFont::Black), QColor(0x4f, 0x9b, 0xff), send,
			 Qt::AlignLeft);
		p.end();
		put(Send, image, 92, barTop + 26);
	}

	{
		/* The first word of the page name goes on the right half, the rest on the left one; each stays
		 * whole and the slanted edge passes through the space between them. */
		const QString first = look.handle.section(QLatin1Char(' '), 0, 0);
		const QString rest = look.handle.section(QLatin1Char(' '), 1);
		const double gap = rest.isEmpty() ? 0.0 : 90.0;
		int pixels = 132;
		const auto wide = [&](const QString &word) {
			return word.isEmpty() ? 0.0
					      : std::ceil(QFontMetricsF(chatFont(black, pixels, QFont::Black))
								  .horizontalAdvance(word)) +
							8.0;
		};
		while (pixels > 48 && wide(first) + gap + wide(rest) > 1000.0)
			pixels -= 4;
		const double right = wide(first), leftWide = wide(rest);
		/* The pair is centred; where its space falls is where the halves meet. */
		const double meet = (kRefW - (right + gap + leftWide)) / 2.0 + leftWide + gap / 2.0;
		const auto word = [&](Piece piece, const QString &said, const QColor &ink, double width, double x) {
			if (said.isEmpty())
				return;
			QImage image = blankImage(width, 220, scale);
			RefPainter p(image, scale);
			drawLine(p, QRectF(0, 0, width, 220), chatFont(black, pixels, QFont::Black), ink, said,
				 Qt::AlignHCenter);
			p.end();
			put(piece, image, x, kRefH / 2.0 - 110.0);
		};
		word(RightWord, first, Qt::white, right, meet + gap / 2.0);
		word(LeftWord, rest, QColor(0xff, 0xa6, 0x23), leftWide, meet - gap / 2.0 - leftWide);
		d->lineCenter = rest.isEmpty() ? 0.5f : (float)((left + meet * scale) / cw);
	}

	const uint8_t pixel[4] = {(uint8_t)look.background.blue(), (uint8_t)look.background.green(),
				  (uint8_t)look.background.red(), 255};
	const uint8_t *bits = pixel;
	gs_texture_destroy(d->backdrop);
	d->backdrop = gs_texture_create(1, 1, GS_BGRA, 1, &bits, 0);
	d->canvasW = cw;
	d->canvasH = ch;
	d->dirty = false;
}

/* ---- The change of the scene (UI thread) ---- */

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

/* The split overlays of the scene, bottom to top. */
std::vector<obs_sceneitem_t *> splitItems(obs_scene_t *scene)
{
	std::vector<obs_sceneitem_t *> found;
	obs_scene_enum_items(
		scene,
		[](obs_scene_t *, obs_sceneitem_t *item, void *param) {
			const char *id = obs_source_get_id(obs_sceneitem_get_source(item));
			if (id && strcmp(id, kSplitId) == 0 && obs_sceneitem_visible(item))
				static_cast<std::vector<obs_sceneitem_t *> *>(param)->push_back(item);
			return true;
		},
		&found);
	return found;
}

/* Lets go of the webcam and lets the plugin manage its layers again. */
void hide(Data *d)
{
	d->shownSince = 0;
	d->leavingSince = 0;
	d->busy = false;
	if (!d->shown)
		return;
	d->shown = false;
	active = false;
	obs_source_t *cam = nullptr;
	{
		std::lock_guard<std::mutex> lock(d->mutex);
		std::swap(cam, d->camSource);
	}
	obs_source_release(cam);
}

/* Covers the scene with the outro; the webcam is drawn into it, so the scene's own items stay where they are. */
void show(Data *d)
{
	obs_source_t *sceneSource = obs_frontend_get_current_scene();
	if (!sceneSource)
		return;
	obs_scene_t *scene = obs_scene_from_source(sceneSource);
	obs_sceneitem_t *self = scene ? findItem(scene, d->context) : nullptr;
	if (self) {
		const auto splits = splitItems(scene);
		active = true;
		d->shown = true;
		obs_sceneitem_set_order(self, OBS_ORDER_MOVE_TOP);

		const QString name = d->camName.isEmpty() ? ZoominatorController::instance().cam.sourceName
							  : d->camName;
		obs_source_t *camSource = obs_get_source_by_name(name.toUtf8().constData());
		if (camSource == d->context) {
			obs_source_release(camSource);
			camSource = nullptr;
		}

		/* The item's crop and mirroring apply to the circle too. */
		obs_sceneitem_crop crop = {};
		uint32_t flip = 0;
		if (obs_sceneitem_t *cam = camSource ? findItem(scene, camSource) : nullptr) {
			obs_sceneitem_get_crop(cam, &crop);
			vec2 scale = {};
			obs_sceneitem_get_scale(cam, &scale);
			flip = (scale.x < 0.0f ? GS_FLIP_U : 0) | (scale.y < 0.0f ? GS_FLIP_V : 0);
		}

		/* Zoominator's webcam ring draws its circle smaller than the picture, to leave room for its own
		 * ring and glow; only the picture inside them goes into the outro's circle. */
		float share = 1.0f;
		const auto &ring = ZoominatorController::instance().cam;
		if (camSource && ring.ringEnabled && name == ring.sourceName) {
			const float half = 0.5f * std::min((float)obs_source_get_width(camSource),
							   (float)obs_source_get_height(camSource));
			const float pad = std::min((float)(ring.ringPx + ring.glowPx), half * 0.6f);
			if (half > 0.0f)
				share = (half - pad) / half;
		}

		obs_source_t *previous = nullptr;
		{
			std::lock_guard<std::mutex> lock(d->mutex);
			previous = d->camSource;
			d->camSource = camSource; /* ownership transferred */
			d->camShare = share;
			d->camCrop = crop;
			d->camFlip = flip;
		}
		obs_source_release(previous);

		/* A split overlay the user is holding closed stays in front. */
		for (obs_sceneitem_t *split : splits)
			obs_sceneitem_set_order(split, OBS_ORDER_MOVE_TOP);
		d->leavingSince = 0;
		d->shownSince = os_gettime_ns();
	}
	obs_source_release(sceneSource);
}

/* Brings the outro in, or takes it out and then lets go of the webcam. */
void toggle(Data *d)
{
	if (d->busy)
		return;
	if (!d->shown) {
		show(d);
		return;
	}

	d->busy = true;
	d->leavingSince = os_gettime_ns();
	obs_weak_source_t *weak = obs_source_get_weak_source(d->context);
	int leaveMs = 0;
	{
		std::lock_guard<std::mutex> lock(d->mutex);
		leaveMs = d->look.halves ? 2 * d->look.slideMs + (int)(kHoldSec * 1000.0) : d->look.slideMs;
	}
	QTimer::singleShot(leaveMs, qApp, [d, weak]() {
		/* The source may have been removed while it was sliding out. */
		if (obs_source_t *alive = obs_weak_source_get_source(weak)) {
			/* hide() already ran if the scene changed in the meantime. */
			if (d->leavingSince)
				hide(d);
			obs_source_release(alive);
		}
		obs_weak_source_release(weak);
	});
}

void toggleTask(void *param)
{
	auto *weak = static_cast<obs_weak_source_t *>(param);
	if (obs_source_t *source = obs_weak_source_get_source(weak)) {
		if (auto *d = static_cast<Data *>(obs_obj_get_data(source)))
			toggle(d);
		obs_source_release(source);
	}
	obs_weak_source_release(weak);
}

void hotkey(void *data, obs_hotkey_id, obs_hotkey_t *, bool pressed)
{
	auto *d = static_cast<Data *>(data);
	if (pressed && obs_source_active(d->context))
		obs_queue_task(OBS_TASK_UI, toggleTask, obs_source_get_weak_source(d->context), false);
}

bool toggleClicked(obs_properties_t *, obs_property_t *, void *data)
{
	if (data)
		toggle(static_cast<Data *>(data));
	return false;
}

/* The outro does not follow to another scene. */
void frontendEvent(enum obs_frontend_event event, void *data)
{
	if (event == OBS_FRONTEND_EVENT_SCENE_CHANGED || event == OBS_FRONTEND_EVENT_SCENE_COLLECTION_CHANGING ||
	    event == OBS_FRONTEND_EVENT_SCRIPTING_SHUTDOWN)
		hide(static_cast<Data *>(data));
}

const char *getName(void *)
{
	return obs_module_text("Outro.Name");
}

void update(void *data, obs_data_t *settings)
{
	auto *d = static_cast<Data *>(data);
	auto text = [settings](const char *key) {
		return QString::fromUtf8(obs_data_get_string(settings, key)).trimmed();
	};
	Look look;
	look.headline = text("headline");
	look.line = text("line");
	look.button = text("button");
	look.reply = text("reply");
	look.handle = text("handle");
	look.background = colorFromObs(obs_data_get_int(settings, "background"));
	look.camSize = (int)obs_data_get_int(settings, "cam_size");
	look.camY = (int)obs_data_get_int(settings, "cam_y");
	look.slideMs = (int)obs_data_get_int(settings, "slide_ms");
	look.halves = strcmp(obs_data_get_string(settings, "entry"), "bottom") != 0;
	d->camName = text("cam");

	std::lock_guard<std::mutex> lock(d->mutex);
	d->look = look;
	d->dirty = true;
}

void *create(obs_data_t *settings, obs_source_t *source)
{
	char *path = obs_module_file("title.effect");
	if (!path) {
		obs_log(LOG_WARNING, "[Zoominator] outro: shader file not found");
		return nullptr;
	}
	char *error = nullptr;
	obs_enter_graphics();
	gs_effect_t *effect = gs_effect_create_from_file(path, &error);
	obs_leave_graphics();
	bfree(path);
	if (!effect) {
		obs_log(LOG_WARNING, "[Zoominator] outro: shader failed to load: %s", error ? error : "(no message)");
		bfree(error);
		return nullptr;
	}
	bfree(error);

	auto *d = new Data();
	d->context = source;
	d->effect = effect;
	char *circlePath = obs_module_file("outro.effect");
	obs_enter_graphics();
	d->circle = circlePath ? gs_effect_create_from_file(circlePath, nullptr) : nullptr;
	obs_leave_graphics();
	bfree(circlePath);
	if (!d->circle) {
		obs_log(LOG_WARNING, "[Zoominator] outro: circle shader failed to load");
		obs_enter_graphics();
		gs_effect_destroy(effect);
		obs_leave_graphics();
		delete d;
		return nullptr;
	}
	d->pImage = gs_effect_get_param_by_name(effect, "image");
	d->pOpacity = gs_effect_get_param_by_name(effect, "opacity");
	d->hotkey = obs_hotkey_register_source(source, "zoominator_outro.toggle", obs_module_text("Outro.Toggle"),
					       hotkey, d);
	obs_frontend_add_event_callback(frontendEvent, d);
	update(d, settings);
	return d;
}

void destroy(void *data)
{
	auto *d = static_cast<Data *>(data);
	obs_frontend_remove_event_callback(frontendEvent, d);
	if (d->hotkey != OBS_INVALID_HOTKEY_ID)
		obs_hotkey_unregister(d->hotkey);
	if (d->shown)
		active = false;
	obs_source_release(d->camSource);
	obs_enter_graphics();
	for (const Part &part : d->parts)
		gs_texture_destroy(part.texture);
	gs_texture_destroy(d->backdrop);
	gs_texrender_destroy(d->camShot);
	gs_effect_destroy(d->effect);
	gs_effect_destroy(d->circle);
	obs_leave_graphics();
	delete d;
}

/* Removed from the last scene while shown. */
void removed(void *param, calldata_t *)
{
	hide(static_cast<Data *>(param));
}

/* One part, faded and scaled by "grow" round the point (ax, ay) of it (0..1). "shown" uncovers it from the right. */
void drawPart(Data *d, const Part &part, float x, float y, float opacity, float grow = 1.0f, float ax = 0.5f,
	      float ay = 0.5f, float shown = 1.0f)
{
	if (!part.texture || opacity <= 0.0f || shown <= 0.0f)
		return;
	const uint32_t full = (uint32_t)part.w;
	const uint32_t visible = std::min(full, (uint32_t)std::ceil(part.w * shown));
	gs_effect_set_texture_srgb(d->pImage, part.texture);
	gs_effect_set_float(d->pOpacity, std::min(opacity, 1.0f));
	gs_matrix_push();
	gs_matrix_translate3f(x + part.w * ax * (1.0f - grow) + (float)(full - visible),
			      y + part.h * ay * (1.0f - grow), 0.0f);
	gs_matrix_scale3f(grow, grow, 1.0f);
	while (gs_effect_loop(d->effect, "Draw"))
		gs_draw_sprite_subregion(part.texture, 0, full - visible, 0, visible, (uint32_t)part.h);
	gs_matrix_pop();
}

/* A message popping up: a quick overshoot that settles. "at" is when it starts, in seconds. */
void popPart(Data *d, const Part &part, double t, double at, float ax)
{
	const double p = std::clamp((t - at) / 0.35, 0.0, 1.0);
	const double k = 1.0 + 2.7 * std::pow(p - 1.0, 3.0) + 1.7 * std::pow(p - 1.0, 2.0);
	drawPart(d, part, part.x, part.y, (float)(p * 3.0), (float)(0.6 + 0.4 * k), ax, 1.0f);
}

/* Draws the webcam's picture into d->camShot: the middle square of what its item shows. */
bool shootCam(Data *d, obs_source_t *cam, float share, const obs_sceneitem_crop &crop, uint32_t side)
{
	const float sw = (float)obs_source_get_width(cam);
	const float sh = (float)obs_source_get_height(cam);
	const float rw = sw - (float)(crop.left + crop.right);
	const float rh = sh - (float)(crop.top + crop.bottom);
	const float square = std::min(rw, rh) * share;
	if (square < 1.0f)
		return false;
	const float x = (float)crop.left + (rw - square) / 2.0f;
	const float y = (float)crop.top + (rh - square) / 2.0f;

	if (!d->camShot)
		d->camShot = gs_texrender_create(GS_RGBA, GS_ZS_NONE);
	gs_texrender_reset(d->camShot);
	if (!gs_texrender_begin(d->camShot, side, side))
		return false;
	vec4 clear;
	vec4_zero(&clear);
	gs_clear(GS_CLEAR_COLOR, &clear, 0.0f, 0);
	gs_ortho(x, x + square, y, y + square, -100.0f, 100.0f);
	gs_blend_state_push();
	gs_blend_function_separate(GS_BLEND_SRCALPHA, GS_BLEND_INVSRCALPHA, GS_BLEND_ONE, GS_BLEND_INVSRCALPHA);
	/* The way a scene renders its items: the texture ends up sRGB encoded. */
	const bool linear = gs_set_linear_srgb(true);
	const bool framebuffer = gs_framebuffer_srgb_enabled();
	gs_enable_framebuffer_srgb(true);
	obs_source_video_render(cam);
	gs_enable_framebuffer_srgb(framebuffer);
	gs_set_linear_srgb(linear);
	gs_blend_state_pop();
	gs_texrender_end(d->camShot);
	return true;
}

/* The webcam in a circle, or a plain disc where there is no picture. */
void drawCircle(Data *d, gs_texture_t *picture, uint32_t flip, float cx, float cy, float diameter, float opacity)
{
	if (opacity <= 0.0f)
		return;
	const Part &blank = d->parts[Blank];
	if (!picture) {
		const float grow = diameter / std::max(1.0f, blank.w);
		drawPart(d, blank, cx - blank.w / 2.0f, cy - blank.h / 2.0f, opacity, grow);
		return;
	}
	gs_effect_set_texture_srgb(gs_effect_get_param_by_name(d->circle, "image"), picture);
	gs_effect_set_float(gs_effect_get_param_by_name(d->circle, "opacity"), std::min(opacity, 1.0f));
	gs_effect_set_float(gs_effect_get_param_by_name(d->circle, "diameter"), diameter);
	gs_matrix_push();
	gs_matrix_translate3f(cx - diameter / 2.0f, cy - diameter / 2.0f, 0.0f);
	const uint32_t size = (uint32_t)std::lround(diameter);
	while (gs_effect_loop(d->circle, "Draw"))
		gs_draw_sprite(picture, flip, size, size);
	gs_matrix_pop();
}

/* The whole chat at the canvas' size, t seconds into its messages. */
void drawChat(Data *d, gs_texture_t *picture, uint32_t flip, int cw, int ch, double camX, double camY, double camSize,
	      double t)
{
	const float scale = (float)std::min(cw / kRefW, ch / kRefH);
	const float big = (float)camSize;

	gs_effect_set_texture_srgb(d->pImage, d->backdrop);
	gs_effect_set_float(d->pOpacity, 1.0f);
	while (gs_effect_loop(d->effect, "Draw"))
		gs_draw_sprite(d->backdrop, 0, (uint32_t)cw, (uint32_t)ch);

	const Part *parts = d->parts;
	const float top = parts[HeaderPart].y;
	drawPart(d, parts[HeaderPart], parts[HeaderPart].x, top, 1.0f);
	const float headX = cw / 2.0f + (1080.0f - 176.0f - 540.0f) * scale;
	drawCircle(d, picture, flip, headX, top + 70.0f * scale, 92.0f * scale, 1.0f);

	drawPart(d, parts[Ring], parts[Ring].x, parts[Ring].y, 1.0f);
	drawCircle(d, picture, flip, (float)camX, (float)camY, big, 1.0f);
	drawPart(d, parts[NamePart], parts[NamePart].x, parts[NamePart].y, 1.0f);

	popPart(d, parts[FirstBubble], t, 0.6, 1.0f);
	popPart(d, parts[SecondBubble], t, 1.8, 1.0f);

	/* The small webcam sits by the latest incoming message, or by the dots while one is being written. */
	const Part *first = parts[FirstBubble].texture ? &parts[FirstBubble] : nullptr;
	const Part *second = parts[SecondBubble].texture ? &parts[SecondBubble] : nullptr;
	const bool typingFirst = first && t > 0.0 && t < 0.6;
	const bool typingSecond = second && t > 1.1 && t < 1.8;
	const Part *next = typingFirst ? first : (typingSecond ? second : nullptr);
	if (next) {
		const Part &bubble = parts[TypingBubble];
		drawPart(d, bubble, bubble.x, next->y, 1.0f);
		for (int i = 0; i < 3; ++i) {
			const Part &dot = parts[TypingDot];
			const float hop = (float)std::max(0.0, std::sin(t * 10.0 - i)) * 12.0f * scale;
			drawPart(d, dot, dot.x + (float)i * 38.0f * scale, next->y + 44.0f * scale - hop, 1.0f);
		}
	}
	const Part *beside = next;
	if (!beside)
		beside = (second && t >= 1.8) ? second : (t >= 0.6 ? first : nullptr);
	if (beside) {
		const float height = next ? parts[TypingBubble].h : beside->h;
		drawCircle(d, picture, flip, cw / 2.0f + (1080.0f - 84.0f - 540.0f) * scale,
			   beside->y + height - 44.0f * scale, 88.0f * scale, 1.0f);
	}

	/* The viewer's message is typed into the bar, sent, and pops up. */
	const bool typing = parts[Typed].texture && t >= 2.5 && t < 3.85;
	const double typed = std::clamp((t - 2.5) / 1.1, 0.0, 1.0);
	const int letters = (int)std::lround(typed * d->replyLength);
	drawPart(d, parts[InputBar], parts[InputBar].x, parts[InputBar].y, 1.0f);
	if (typing && letters > 0) {
		drawPart(d, parts[Typed], parts[Typed].x, parts[Typed].y, 1.0f, 1.0f, 0.5f, 0.5f,
			 (float)letters / (float)d->replyLength);
		drawPart(d, parts[Send], parts[Send].x, parts[Send].y, 1.0f);
	} else {
		drawPart(d, parts[Placeholder], parts[Placeholder].x, parts[Placeholder].y, 1.0f);
		drawPart(d, parts[InputIcons], parts[InputIcons].x, parts[InputIcons].y, 1.0f);
	}
	popPart(d, parts[ReplyBubble], t, 3.85, 0.0f);
}

/* How far the halves are from closed (1 = off screen) "at" seconds after they set off. */
double halvesAway(double at, double slideSec)
{
	if (at < slideSec)
		return 1.0 - eased(at / slideSec);
	return eased((at - slideSec - kHoldSec) / slideSec);
}

/* The two flat halves with their lit edges, and their words. */
void drawHalves(Data *d, int cw, int ch, double away, double time)
{
	if (away >= 1.0)
		return;
	const float lean = (float)(kLean * ch / cw);
	/* Far enough for the slanted edge to leave the canvas, glow and all. */
	const float reach = std::max(d->lineCenter, 1.0f - d->lineCenter) + lean + 0.05f;
	const float shift = (float)away * reach;
	const auto param = [d](const char *name) {
		return gs_effect_get_param_by_name(d->circle, name);
	};
	vec2 size;
	vec2_set(&size, (float)cw, (float)ch);
	gs_effect_set_vec2(param("canvas"), &size);
	gs_effect_set_float(param("line_center"), d->lineCenter);
	gs_effect_set_float(param("line_lean"), lean);
	gs_effect_set_float(param("shift"), shift);
	gs_effect_set_float(param("time"), (float)time);
	while (gs_effect_loop(d->circle, "Halves"))
		gs_draw_sprite(nullptr, 0, (uint32_t)cw, (uint32_t)ch);

	const Part &right = d->parts[RightWord];
	const Part &left = d->parts[LeftWord];
	drawPart(d, right, right.x + shift * (float)cw, right.y, 1.0f);
	drawPart(d, left, left.x - shift * (float)cw, left.y, 1.0f);
}

void render(void *data, gs_effect_t *)
{
	auto *d = static_cast<Data *>(data);
	const uint64_t since = d->shownSince.load();
	obs_video_info ovi = {};
	if (!since || !obs_get_video_info(&ovi))
		return;
	const int cw = (int)ovi.base_width;
	const int ch = (int)ovi.base_height;
	obs_source_t *cam = nullptr;
	float share = 1.0f;
	obs_sceneitem_crop crop = {};
	uint32_t flip = 0;
	double camX, camY, camSize, slideSec;
	bool halves = true;
	{
		std::lock_guard<std::mutex> lock(d->mutex);
		if (d->dirty || d->canvasW != cw || d->canvasH != ch)
			buildTextures(d, cw, ch);
		cam = d->camSource ? obs_source_get_ref(d->camSource) : nullptr;
		share = d->camShare;
		crop = d->camCrop;
		flip = d->camFlip;
		camPlace(d->look, cw, ch, camSize, camX, camY);
		slideSec = std::max(1, d->look.slideMs) / 1000.0;
		halves = d->look.halves;
	}

	const uint64_t now = os_gettime_ns();
	const double age = (double)(now - since) / 1.0e9;
	const uint64_t leaving = d->leavingSince.load();
	const double left = leaving && now > leaving ? (double)(now - leaving) / 1.0e9 : 0.0;
	/* From the bottom the chat itself moves; with the halves it appears and disappears while they are closed. */
	const float away = (float)std::max(1.0 - eased(age / slideSec), eased(left / slideSec));
	const bool covered = halves && (age < slideSec || left >= slideSec);
	/* The messages start as the chat comes into view. */
	const double t = age - (halves ? slideSec * 1.5 + kHoldSec : slideSec - 0.1);
	const float big = (float)camSize;

	gs_texture_t *picture = nullptr;
	if (cam && shootCam(d, cam, share, crop, (uint32_t)std::max(16.0f, std::round(big))))
		picture = gs_texrender_get_texture(d->camShot);
	obs_source_release(cam);

	const bool previous = gs_framebuffer_srgb_enabled();
	gs_enable_framebuffer_srgb(true);
	gs_blend_state_push();
	gs_blend_function(GS_BLEND_ONE, GS_BLEND_INVSRCALPHA);
	if (!halves) {
		gs_matrix_push();
		gs_matrix_translate3f(0.0f, std::round((float)ch * away), 0.0f);
		drawChat(d, picture, flip, cw, ch, camX, camY, camSize, t);
		gs_matrix_pop();
	} else {
		if (!covered)
			drawChat(d, picture, flip, cw, ch, camX, camY, camSize, t);
		drawHalves(d, cw, ch, left > 0.0 ? halvesAway(left, slideSec) : halvesAway(age, slideSec), age);
	}

	gs_blend_state_pop();
	gs_enable_framebuffer_srgb(previous);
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

void defaults(obs_data_t *settings)
{
	obs_data_set_default_string(settings, "headline", "کسب‌وکار شما برای ما مهمه");
	obs_data_set_default_string(settings, "line",
				    "فروشگاهی می‌سازیم که خرید ازش راحت باشه");
	obs_data_set_default_string(settings, "button", "برای مشاوره پیام بدید");
	obs_data_set_default_string(settings, "reply", "سلام، مشاوره می‌خوام 👋");
	obs_data_set_default_string(settings, "handle", "مهندسین سایت");
	obs_data_set_default_string(settings, "cam", "");
	/* Colours are stored as 0xAABBGGRR. */
	obs_data_set_default_int(settings, "background", 0xFF000000);
	obs_data_set_default_int(settings, "cam_size", 38);
	obs_data_set_default_int(settings, "cam_y", 27);
	obs_data_set_default_int(settings, "slide_ms", 900);
	obs_data_set_default_string(settings, "entry", "halves");
}

obs_properties_t *properties(void *data)
{
	obs_properties_t *props = obs_properties_create();
	obs_properties_add_button2(props, "toggle", obs_module_text("Outro.Toggle"), toggleClicked, data);
	obs_properties_add_text(props, "handle", obs_module_text("Outro.Handle"), OBS_TEXT_DEFAULT);
	obs_properties_add_text(props, "headline", obs_module_text("Outro.Headline"), OBS_TEXT_DEFAULT);
	obs_properties_add_text(props, "line", obs_module_text("Outro.Line"), OBS_TEXT_DEFAULT);
	obs_properties_add_text(props, "button", obs_module_text("Outro.Button"), OBS_TEXT_DEFAULT);
	obs_properties_add_text(props, "reply", obs_module_text("Outro.Reply"), OBS_TEXT_DEFAULT);
	obs_property_t *cam = obs_properties_add_list(props, "cam", obs_module_text("Outro.Cam"), OBS_COMBO_TYPE_LIST,
						      OBS_COMBO_FORMAT_STRING);
	obs_property_list_add_string(cam, obs_module_text("Outro.CamDefault"), "");
	obs_enum_sources(
		[](void *param, obs_source_t *source) {
			const uint32_t flags = obs_source_get_output_flags(source);
			const char *id = obs_source_get_id(source);
			if ((flags & OBS_SOURCE_VIDEO) && (flags & OBS_SOURCE_ASYNC) && id) {
				const char *name = obs_source_get_name(source);
				obs_property_list_add_string(static_cast<obs_property_t *>(param), name, name);
			}
			return true;
		},
		cam);
	obs_properties_add_int_slider(props, "cam_size", obs_module_text("Outro.CamSize"), 24, 56, 1);
	obs_properties_add_int_slider(props, "cam_y", obs_module_text("Outro.CamY"), 22, 34, 1);
	obs_property_t *entry = obs_properties_add_list(props, "entry", obs_module_text("Outro.Entry"),
							OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_STRING);
	obs_property_list_add_string(entry, obs_module_text("Outro.EntryHalves"), "halves");
	obs_property_list_add_string(entry, obs_module_text("Outro.EntryBottom"), "bottom");
	obs_properties_add_int_slider(props, "slide_ms", obs_module_text("Outro.SlideTime"), 300, 2500, 50);
	obs_properties_add_color(props, "background", obs_module_text("Outro.Background"));
	obs_properties_add_text(props, "hint", obs_module_text("Outro.Hint"), OBS_TEXT_INFO);
	return props;
}

void *createAndWatch(obs_data_t *settings, obs_source_t *source)
{
	void *d = create(settings, source);
	if (d)
		signal_handler_connect(obs_source_get_signal_handler(source), "remove", removed, d);
	return d;
}

} // namespace

void registerSource()
{
	obs_source_info info = {};
	info.id = kId;
	info.type = OBS_SOURCE_TYPE_INPUT;
	info.output_flags = OBS_SOURCE_VIDEO | OBS_SOURCE_CUSTOM_DRAW | OBS_SOURCE_SRGB;
	info.get_name = getName;
	info.create = createAndWatch;
	info.destroy = destroy;
	info.update = update;
	info.get_defaults = defaults;
	info.get_properties = properties;
	info.video_render = render;
	info.get_width = width;
	info.get_height = height;
	obs_register_source(&info);
}

} // namespace zoominator_outro
