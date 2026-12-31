#include "outro-source.hpp"

#include <obs-module.h>
#include <obs-frontend-api.h>
#include <util/platform.h>

#include <QCoreApplication>
#include <QFont>
#include <QImage>
#include <QPainter>
#include <QPainterPath>
#include <QString>
#include <QStringList>
#include <QTimer>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <mutex>
#include <vector>

#include "paint-helpers.hpp"
#include "rich-text.hpp"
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

/* Flat colors, as in Instagram Direct: the viewer's own messages and buttons, and the incoming ones. */
const QColor directBlue(0x37, 0x97, 0xf0), incoming(38, 38, 38);

/* The painted parts of the chat. */
enum Piece {
	HeaderPart, /* back arrow, name, status and call icons */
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
	Blank,        /* where the webcam goes, for when there is none */
	AvatarBig,    /* the page picture, when one is chosen: it stands in while the webcam has no picture */
	AvatarSmall,  /* the same, sized for the small circles so that it stays sharp */
	Heart,        /* the reaction on the message once it is sent */
	CallToAction, /* the large button that takes the input bar's place at the end */
	PieceCount
};

/* The sounds of the conversation: what plays, and when in seconds of the chat's own time. */
enum Sound { SentSound, LikeSound, ArriveSound, SoundCount };
constexpr const char *kSoundFiles[SoundCount] = {"sounds/chat_send.wav", "sounds/chat_like.wav", "sounds/chat_in.wav"};
/* Output channels that carry them into the recording (titles, the split and the zoom use 54 to 61). */
constexpr uint32_t kSoundChannel[SoundCount] = {51, 52, 53};
struct Cue {
	double at;
	Sound sound;
};
constexpr Cue kCues[] = {{1.85, SentSound}, {2.35, LikeSound}, {3.1, ArriveSound}, {4.3, ArriveSound}};

/* When the button takes the input bar's place, in seconds of the chat's own time. */
constexpr double kInviteAt = 5.3;

/* The chat is designed on a 1080x1920 column and scaled to fit the canvas. */
constexpr double kRefW = 1080.0, kRefH = 1920.0;

struct Look {
	QString headline, line, button, reply, handle, avatar, cta;
	QColor background;
	int camSize = 34;   /* diameter of the large webcam, share of the column width, % */
	int camY = 27;      /* middle of the large webcam, share of the column height, % */
	int slideMs = 900;  /* time to slide in from the bottom, and the same to leave */
	bool halves = true; /* change behind the split overlay instead of sliding in from the bottom */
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

	obs_source_t *sound[SoundCount] = {}; /* private media sources, null when silent; guarded by mutex */

	std::atomic<uint64_t> shownSince{0};   /* 0 = not shown */
	std::atomic<uint64_t> leavingSince{0}; /* 0 = not sliding out */
	std::atomic<float> openSec{0.0f};      /* from shownSince until the split halves part */

	/* Graphics thread only. */
	Part parts[PieceCount];
	gs_texture_t *backdrop = nullptr; /* one pixel of the background colour */
	int replyLength = 1;
	uint64_t heardSince = 0; /* the showing whose sounds are being played */
	double heardUpTo = 0.0;  /* its chat time when they were last looked at */

	/* UI thread only. */
	QString camName; /* empty = the webcam chosen in Zoominator's settings */
	bool busy = false;
	bool shown = false;
	unsigned turn = 0; /* a pending change is dropped when this has moved on */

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
QImage paintBubble(const QString &text, const QFont &font, const QColor &fill, double scale, double &w, double &h)
{
	const auto doc = richText(text, font, Qt::white, Qt::AlignHCenter, 800.0);
	const QSizeF need = doc->size();
	w = std::ceil(need.width()) + 88.0;
	h = std::max(114.0, std::ceil(need.height()) + 40.0);

	QImage image = blankImage(w, h, scale);
	RefPainter p(image, scale);
	p.setRenderHint(QPainter::SmoothPixmapTransform);
	p.setBrush(fill);
	p.drawRoundedRect(QRectF(0, 0, w, h), 56, 56);
	p.translate((w - need.width()) / 2.0, (h - need.height()) / 2.0);
	doc->drawContents(&p);
	p.end();
	return image;
}

/* The icons are from Remix Icon 4.6.0 (Apache License 2.0, https://github.com/Remix-Design/RemixIcon): filled
 * outlines on a 24 x 24 grid, copied from its SVG files. */
void drawIcon(QPainter &p, double x, double y, double size, const QPainterPath &path)
{
	p.save();
	p.translate(x, y);
	p.scale(size / 24.0, size / 24.0);
	p.setPen(Qt::NoPen);
	p.setBrush(Qt::white);
	p.drawPath(path);
	p.restore();
}

QPainterPath backIcon()
{
	QPainterPath path;
	path.setFillRule(Qt::WindingFill);
	path.moveTo(13.172, 12.001);
	path.lineTo(8.222, 7.051);
	path.lineTo(9.636, 5.637);
	path.lineTo(16, 12.001);
	path.lineTo(9.636, 18.365);
	path.lineTo(8.222, 16.95);
	path.lineTo(13.172, 12.001);
	path.closeSubpath();
	return path;
}

QPainterPath callIcon()
{
	QPainterPath path;
	path.setFillRule(Qt::WindingFill);
	path.moveTo(9.366, 10.682);
	path.cubicTo(10.302, 12.329, 11.671, 13.698, 13.318, 14.634);
	path.lineTo(14.202, 13.396);
	path.cubicTo(14.496, 12.985, 15.052, 12.857, 15.496, 13.1);
	path.cubicTo(16.902, 13.868, 18.457, 14.335, 20.079, 14.464);
	path.cubicTo(20.599, 14.505, 21, 14.939, 21, 15.461);
	path.lineTo(21, 19.923);
	path.cubicTo(21, 20.436, 20.612, 20.866, 20.102, 20.918);
	path.cubicTo(19.572, 20.973, 19.038, 21, 18.5, 21);
	path.cubicTo(9.94, 21, 3, 14.06, 3, 5.5);
	path.cubicTo(3, 4.962, 3.027, 4.428, 3.082, 3.898);
	path.cubicTo(3.134, 3.388, 3.564, 3, 4.077, 3);
	path.lineTo(8.539, 3);
	path.cubicTo(9.061, 3, 9.495, 3.401, 9.536, 3.921);
	path.cubicTo(9.665, 5.543, 10.132, 7.098, 10.9, 8.504);
	path.cubicTo(11.143, 8.948, 11.015, 9.504, 10.604, 9.798);
	path.lineTo(9.366, 10.682);
	path.closeSubpath();
	path.moveTo(6.844, 10.025);
	path.lineTo(8.744, 8.668);
	path.cubicTo(8.205, 7.505, 7.836, 6.272, 7.647, 5);
	path.lineTo(5.009, 5);
	path.cubicTo(5.003, 5.166, 5, 5.333, 5, 5.5);
	path.cubicTo(5, 12.956, 11.044, 19, 18.5, 19);
	path.cubicTo(18.667, 19, 18.834, 18.997, 19, 18.991);
	path.lineTo(19, 16.353);
	path.cubicTo(17.728, 16.164, 16.495, 15.794, 15.332, 15.256);
	path.lineTo(13.975, 17.156);
	path.cubicTo(13.426, 16.942, 12.896, 16.692, 12.387, 16.406);
	path.lineTo(12.329, 16.373);
	path.cubicTo(10.37, 15.259, 8.741, 13.63, 7.627, 11.671);
	path.lineTo(7.594, 11.613);
	path.cubicTo(7.308, 11.104, 7.058, 10.574, 6.844, 10.025);
	path.closeSubpath();
	return path;
}

QPainterPath videoIcon()
{
	QPainterPath path;
	path.setFillRule(Qt::WindingFill);
	path.moveTo(17, 9.2);
	path.lineTo(22.213, 5.551);
	path.cubicTo(22.439, 5.392, 22.751, 5.447, 22.91, 5.674);
	path.cubicTo(22.968, 5.758, 23, 5.858, 23, 5.96);
	path.lineTo(23, 18.04);
	path.cubicTo(23, 18.316, 22.776, 18.54, 22.5, 18.54);
	path.cubicTo(22.397, 18.54, 22.297, 18.508, 22.213, 18.449);
	path.lineTo(17, 14.8);
	path.lineTo(17, 19);
	path.cubicTo(17, 19.552, 16.552, 20, 16, 20);
	path.lineTo(2, 20);
	path.cubicTo(1.448, 20, 1, 19.552, 1, 19);
	path.lineTo(1, 5);
	path.cubicTo(1, 4.448, 1.448, 4, 2, 4);
	path.lineTo(16, 4);
	path.cubicTo(16.552, 4, 17, 4.448, 17, 5);
	path.lineTo(17, 9.2);
	path.closeSubpath();
	path.moveTo(17, 12.359);
	path.lineTo(21, 15.159);
	path.lineTo(21, 8.841);
	path.lineTo(17, 11.641);
	path.lineTo(17, 12.359);
	path.closeSubpath();
	path.moveTo(3, 6);
	path.lineTo(3, 18);
	path.lineTo(15, 18);
	path.lineTo(15, 6);
	path.lineTo(3, 6);
	path.closeSubpath();
	path.moveTo(5, 8);
	path.lineTo(7, 8);
	path.lineTo(7, 10);
	path.lineTo(5, 10);
	path.lineTo(5, 8);
	path.closeSubpath();
	return path;
}

QPainterPath cameraIcon()
{
	QPainterPath path;
	path.setFillRule(Qt::WindingFill);
	path.moveTo(9.828, 5);
	path.lineTo(7.828, 7);
	path.lineTo(4, 7);
	path.lineTo(4, 19);
	path.lineTo(20, 19);
	path.lineTo(20, 7);
	path.lineTo(16.172, 7);
	path.lineTo(14.172, 5);
	path.lineTo(9.828, 5);
	path.closeSubpath();
	path.moveTo(9, 3);
	path.lineTo(15, 3);
	path.lineTo(17, 5);
	path.lineTo(21, 5);
	path.cubicTo(21.552, 5, 22, 5.448, 22, 6);
	path.lineTo(22, 20);
	path.cubicTo(22, 20.552, 21.552, 21, 21, 21);
	path.lineTo(3, 21);
	path.cubicTo(2.448, 21, 2, 20.552, 2, 20);
	path.lineTo(2, 6);
	path.cubicTo(2, 5.448, 2.448, 5, 3, 5);
	path.lineTo(7, 5);
	path.lineTo(9, 3);
	path.closeSubpath();
	path.moveTo(12, 18);
	path.cubicTo(8.962, 18, 6.5, 15.538, 6.5, 12.5);
	path.cubicTo(6.5, 9.462, 8.962, 7, 12, 7);
	path.cubicTo(15.038, 7, 17.5, 9.462, 17.5, 12.5);
	path.cubicTo(17.5, 15.538, 15.038, 18, 12, 18);
	path.closeSubpath();
	path.moveTo(12, 16);
	path.cubicTo(13.933, 16, 15.5, 14.433, 15.5, 12.5);
	path.cubicTo(15.5, 10.567, 13.933, 9, 12, 9);
	path.cubicTo(10.067, 9, 8.5, 10.567, 8.5, 12.5);
	path.cubicTo(8.5, 14.433, 10.067, 16, 12, 16);
	path.closeSubpath();
	return path;
}

QPainterPath micIcon()
{
	QPainterPath path;
	path.setFillRule(Qt::WindingFill);
	path.moveTo(12, 3);
	path.cubicTo(10.343, 3, 9, 4.343, 9, 6);
	path.lineTo(9, 10);
	path.cubicTo(9, 11.657, 10.343, 13, 12, 13);
	path.cubicTo(13.657, 13, 15, 11.657, 15, 10);
	path.lineTo(15, 6);
	path.cubicTo(15, 4.343, 13.657, 3, 12, 3);
	path.closeSubpath();
	path.moveTo(12, 1);
	path.cubicTo(14.761, 1, 17, 3.239, 17, 6);
	path.lineTo(17, 10);
	path.cubicTo(17, 12.761, 14.761, 15, 12, 15);
	path.cubicTo(9.238, 15, 7, 12.761, 7, 10);
	path.lineTo(7, 6);
	path.cubicTo(7, 3.239, 9.238, 1, 12, 1);
	path.closeSubpath();
	path.moveTo(3.055, 11);
	path.lineTo(5.071, 11);
	path.cubicTo(5.556, 14.392, 8.473, 17, 12, 17);
	path.cubicTo(15.526, 17, 18.444, 14.392, 18.929, 11);
	path.lineTo(20.945, 11);
	path.cubicTo(20.484, 15.172, 17.171, 18.484, 13, 18.945);
	path.lineTo(13, 23);
	path.lineTo(11, 23);
	path.lineTo(11, 18.945);
	path.cubicTo(6.828, 18.484, 3.516, 15.172, 3.055, 11);
	path.closeSubpath();
	return path;
}

QPainterPath pictureIcon()
{
	QPainterPath path;
	path.setFillRule(Qt::WindingFill);
	path.moveTo(2.992, 21);
	path.cubicTo(2.444, 21, 2, 20.555, 2, 20.007);
	path.lineTo(2, 3.993);
	path.cubicTo(2, 3.445, 2.455, 3, 2.992, 3);
	path.lineTo(21.008, 3);
	path.cubicTo(21.556, 3, 22, 3.445, 22, 3.993);
	path.lineTo(22, 20.007);
	path.cubicTo(22, 20.555, 21.545, 21, 21.008, 21);
	path.lineTo(2.992, 21);
	path.closeSubpath();
	path.moveTo(20, 15);
	path.lineTo(20, 5);
	path.lineTo(4, 5);
	path.lineTo(4, 19);
	path.lineTo(14, 9);
	path.lineTo(20, 15);
	path.closeSubpath();
	path.moveTo(20, 17.828);
	path.lineTo(14, 11.828);
	path.lineTo(6.828, 19);
	path.lineTo(20, 19);
	path.lineTo(20, 17.828);
	path.closeSubpath();
	path.moveTo(8, 11);
	path.cubicTo(6.895, 11, 6, 10.105, 6, 9);
	path.cubicTo(6, 7.895, 6.895, 7, 8, 7);
	path.cubicTo(9.105, 7, 10, 7.895, 10, 9);
	path.cubicTo(10, 10.105, 9.105, 11, 8, 11);
	path.closeSubpath();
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
	/* A plain text face in two weights, as the app being copied uses. */
	char *path = obs_module_file("fonts/Vazirmatn-Regular.ttf");
	const QString plain = fontFamilyOfFile(QString::fromUtf8(path ? path : ""));
	bfree(path);
	path = obs_module_file("fonts/Vazirmatn-SemiBold.ttf");
	const QString strong = fontFamilyOfFile(QString::fromUtf8(path ? path : ""));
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
		drawLine(p, QRectF(300, 14, 530, 62), chatFont(strong, 38, QFont::DemiBold), Qt::white, look.handle,
			 Qt::AlignRight);
		drawLine(p, QRectF(300, 76, 530, 44), chatFont(plain, 30, QFont::Normal), grey, status, Qt::AlignRight);
		p.end();
		put(HeaderPart, image, 0, 110);
	}

	const double diameter = kRefW * look.camSize / 100.0;
	const double camY = kRefH * look.camY / 100.0;
	{
		QImage image = blankImage(64, 64, scale);
		RefPainter p(image, scale);
		p.setBrush(QColor(52, 58, 72));
		p.drawEllipse(QRectF(0, 0, 64, 64));
		p.end();
		put(Blank, image, 0, 0);
	}

	const QImage chosen = look.avatar.isEmpty() ? QImage() : QImage(look.avatar);
	if (!chosen.isNull()) {
		const int side = std::min(chosen.width(), chosen.height());
		const QImage square =
			chosen.copy((chosen.width() - side) / 2, (chosen.height() - side) / 2, side, side);
		const auto sized = [&](double pixels) {
			const int size = std::max(16, (int)std::lround(pixels));
			return square.scaled(size, size, Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
		};
		put(AvatarBig, sized(diameter * scale), 0, 0);
		put(AvatarSmall, sized(92.0 * scale), 0, 0);
	}

	const double nameTop = camY + diameter / 2.0 + 58.0;
	{
		QImage image = blankImage(kRefW, 170, scale);
		RefPainter p(image, scale);
		drawLine(p, QRectF(40, 0, kRefW - 80, 80), chatFont(strong, 48, QFont::DemiBold), Qt::white,
			 look.handle, Qt::AlignHCenter);
		p.setPen(Qt::NoPen);
		p.setBrush(incoming);
		const QRectF button((kRefW - 280.0) / 2.0, 96, 280, 68);
		p.drawRoundedRect(button, 16, 16);
		drawLine(p, button, chatFont(strong, 30, QFont::DemiBold), Qt::white,
			 QString::fromUtf8("مشاهده پروفایل"), Qt::AlignHCenter);
		p.end();
		put(NamePart, image, 0, nameTop);
	}

	/* The viewer writes first and the page answers. Incoming messages line up on the right, the viewer's own on
	 * the left. */
	const QFont message = chatFont(plain, 44, QFont::Normal);
	const double incomingRight = kRefW - 150.0;
	double y = nameTop + 208.0;
	double w = 0.0, h = 0.0;
	if (!look.reply.isEmpty()) {
		const QFont own = chatFont(plain, 44, QFont::Normal);
		const QImage image = paintBubble(look.reply, own, directBlue, scale, w, h);
		put(ReplyBubble, image, 50, y);

		/* A reaction on it, the way Direct hangs one under a message. */
		QImage heart = blankImage(84, 68, scale);
		RefPainter q(heart, scale);
		q.setRenderHint(QPainter::SmoothPixmapTransform);
		q.setPen(QPen(look.background, 5));
		q.setBrush(incoming);
		q.drawRoundedRect(QRectF(2.5, 2.5, 79, 63), 31.5, 31.5);
		q.drawImage(QRectF(22, 14, 40, 40), emojiImage(0x2764));
		q.end();
		put(Heart, heart, 80, y + h - 22.0);
		y += h + 62.0;
	}

	if (!look.headline.isEmpty()) {
		const QImage image = paintBubble(look.headline, message, incoming, scale, w, h);
		put(FirstBubble, image, incomingRight - w, y);
		y += h + 32.0;
	}
	if (!look.line.isEmpty()) {
		const QImage image = paintBubble(look.line, message, incoming, scale, w, h);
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
	y += 58.0;

	const double barTop = y;
	if (!look.cta.isEmpty()) {
		QImage image = blankImage(1000, 132, scale);
		RefPainter p(image, scale);
		p.setBrush(directBlue);
		p.drawRoundedRect(QRectF(0, 0, 1000, 132), 20, 20);
		drawLine(p, QRectF(20, 0, 960, 132), chatFont(strong, 50, QFont::DemiBold), Qt::white, look.cta,
			 Qt::AlignHCenter);
		p.end();
		put(CallToAction, image, 40, barTop);
	}
	{
		QImage image = blankImage(1000, 132, scale);
		RefPainter p(image, scale);
		p.setPen(QPen(QColor(51, 51, 51), 3));
		p.setBrush(Qt::NoBrush);
		p.drawRoundedRect(QRectF(2, 2, 996, 128), 64, 64);
		p.setPen(Qt::NoPen);
		p.setBrush(directBlue);
		p.drawEllipse(QRectF(1000 - 112, 17, 98, 98));
		drawIcon(p, 1000 - 89, 40, 52, cameraIcon());
		p.end();
		put(InputBar, image, 40, barTop);
	}
	const QFont input = chatFont(plain, 38, QFont::Normal);
	const auto inputText = [&](Piece piece, const QString &text, const QColor &ink) {
		if (text.isEmpty())
			return;
		/* As wide as the text, so that typing can uncover it from its start. */
		const auto doc = richText(text, input, ink, Qt::AlignRight, 660.0);
		const double width = std::ceil(doc->size().width());
		QImage image = blankImage(width, 80, scale);
		RefPainter p(image, scale);
		p.setRenderHint(QPainter::SmoothPixmapTransform);
		p.setClipRect(QRectF(0, 0, width, 80));
		p.translate(0, (80.0 - doc->size().height()) / 2.0);
		doc->drawContents(&p);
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
		drawLine(p, QRectF(0, 0, 150, 80), chatFont(strong, 40, QFont::DemiBold), directBlue, send,
			 Qt::AlignLeft);
		p.end();
		put(Send, image, 92, barTop + 26);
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

/* ---- The sounds ---- */

void releaseSounds(Data *d)
{
	for (int i = 0; i < SoundCount; ++i) {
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

void loadSounds(Data *d, obs_data_t *settings)
{
	const bool on = obs_data_get_bool(settings, "sound_on");
	const float volume = (float)obs_data_get_int(settings, "sound_volume") / 100.0f;
	if (!on) {
		releaseSounds(d);
		return;
	}
	for (int i = 0; i < SoundCount; ++i) {
		{
			/* Already loaded: only the volume can have changed. */
			std::lock_guard<std::mutex> lock(d->mutex);
			if (d->sound[i]) {
				obs_source_set_volume(d->sound[i], volume);
				continue;
			}
		}
		char *path = obs_module_file(kSoundFiles[i]);
		if (!path)
			continue;
		obs_data_t *s = obs_data_create();
		obs_data_set_bool(s, "is_local_file", true);
		obs_data_set_string(s, "local_file", path);
		obs_data_set_bool(s, "looping", false);
		obs_data_set_bool(s, "close_when_inactive", false);
		obs_data_set_bool(s, "restart_on_activate", false);
		obs_data_set_bool(s, "hw_decode", false);
		obs_data_set_bool(s, "clear_on_media_end", false);
		obs_source_t *source = obs_source_create_private("ffmpeg_source", "Zoominator Outro sound", s);
		obs_data_release(s);
		bfree(path);
		if (!source)
			continue;
		obs_source_set_volume(source, volume);
		std::lock_guard<std::mutex> lock(d->mutex);
		d->sound[i] = source;
	}
}

/* UI thread: puts this source's sounds on the output channels, silent until they are restarted. */
void connectSounds(Data *d)
{
	for (int i = 0; i < SoundCount; ++i) {
		obs_source_t *source = nullptr;
		{
			std::lock_guard<std::mutex> lock(d->mutex);
			source = obs_source_get_ref(d->sound[i]);
		}
		obs_set_output_source(kSoundChannel[i], source);
		obs_source_release(source);
	}
}

/* Graphics thread: plays what the chat has reached at time t since it was last drawn. */
void playCues(Data *d, uint64_t since, double t)
{
	if (d->heardSince != since) {
		d->heardSince = since;
		d->heardUpTo = 0.0;
	}
	for (const Cue &cue : kCues) {
		if (d->heardUpTo >= cue.at || t < cue.at)
			continue;
		/* A message that is left empty makes no sound. */
		const Piece piece = cue.sound != ArriveSound ? ReplyBubble : cue.at < 4.0 ? FirstBubble : SecondBubble;
		if (!d->parts[piece].texture)
			continue;
		std::lock_guard<std::mutex> lock(d->mutex);
		if (d->sound[cue.sound])
			obs_source_media_restart(d->sound[cue.sound]);
	}
	d->heardUpTo = std::max(d->heardUpTo, t);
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
	++d->turn;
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
		if (camSource && ring.ringEnabled && !ring.glass && name == ring.sourceName) {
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
		connectSounds(d);
		d->leavingSince = 0;
		d->shownSince = os_gettime_ns();
	}
	obs_source_release(sceneSource);
}

/* Runs "change" after "ms", unless the source is removed or the scene changes before that. */
void later(Data *d, int ms, void (*change)(Data *))
{
	d->busy = true;
	const unsigned turn = d->turn;
	obs_weak_source_t *weak = obs_source_get_weak_source(d->context);
	QTimer::singleShot(ms, qApp, [d, weak, turn, change]() {
		if (obs_source_t *alive = obs_weak_source_get_source(weak)) {
			if (d->turn == turn) {
				d->busy = false;
				change(d);
			}
			obs_source_release(alive);
		}
		obs_weak_source_release(weak);
	});
}

/* Starts the split overlay of the scene, the one its own keys run, and says when the change can be made behind
 * it. False while it is opening. Without one in the scene the change is made at once. */
bool coverWithSplit(int &delayMs, int &openMs)
{
	delayMs = openMs = 0;
	bool accepted = true;
	obs_source_t *sceneSource = obs_frontend_get_current_scene();
	if (!sceneSource)
		return accepted;
	if (obs_scene_t *scene = obs_scene_from_source(sceneSource)) {
		const auto splits = splitItems(scene);
		if (!splits.empty()) {
			obs_sceneitem_set_order(splits.back(), OBS_ORDER_MOVE_TOP);
			obs_source_t *split = obs_sceneitem_get_source(splits.back());
			calldata_t cd = {};
			if (proc_handler_call(obs_source_get_proc_handler(split), "cover", &cd)) {
				accepted = calldata_bool(&cd, "accepted");
				delayMs = (int)calldata_int(&cd, "delay_ms");
				openMs = (int)calldata_int(&cd, "open_ms");
			}
			calldata_free(&cd);
		}
	}
	obs_source_release(sceneSource);
	return accepted;
}

/* Brings the outro in, or takes it out and then lets go of the webcam. */
void toggle(Data *d)
{
	if (d->busy)
		return;
	bool halves = true;
	int slideMs = 0;
	{
		std::lock_guard<std::mutex> lock(d->mutex);
		halves = d->look.halves;
		slideMs = d->look.slideMs;
	}

	if (!halves) {
		if (!d->shown) {
			d->openSec = 0.0f;
			show(d);
			return;
		}
		d->leavingSince = os_gettime_ns();
		later(d, slideMs, hide);
		return;
	}

	int delayMs = 0, openMs = 0;
	if (!coverWithSplit(delayMs, openMs))
		return;
	d->openSec = (float)openMs / 1000.0f;
	later(d, delayMs, d->shown ? hide : show);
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
	look.avatar = text("avatar");
	look.cta = text("cta");
	look.background = colorFromObs(obs_data_get_int(settings, "background"));
	look.camSize = (int)obs_data_get_int(settings, "cam_size");
	look.camY = (int)obs_data_get_int(settings, "cam_y");
	look.slideMs = (int)obs_data_get_int(settings, "slide_ms");
	look.halves = strcmp(obs_data_get_string(settings, "entry"), "bottom") != 0;
	d->camName = text("cam");
	loadSounds(d, settings);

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
	releaseSounds(d);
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

/* 0..1 over "length" seconds from "at", fast at first and settling gently. */
float settle(double t, double at, double length)
{
	const double p = std::clamp((t - at) / length, 0.0, 1.0);
	return (float)(1.0 - std::pow(1.0 - p, 3.0));
}

/* The whole chat at the canvas' size, t seconds into its messages. "picture" goes in the large circle. */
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
	/* The chosen page picture goes in the small circles, upright however the webcam is flipped. */
	gs_texture_t *little = picture;
	uint32_t littleFlip = flip;
	if (parts[AvatarSmall].texture) {
		little = parts[AvatarSmall].texture;
		littleFlip = 0;
	}

	/* The camera closes in slowly on the conversation once it is all there. */
	const Part &reply = parts[ReplyBubble];
	const double zoomAt = std::clamp((t - 4.8) / 3.5, 0.0, 1.0);
	const float zoom = 1.0f + (reply.texture ? 0.035f * (float)(zoomAt * zoomAt * (3.0 - 2.0 * zoomAt)) : 0.0f);
	const Part &last = parts[SecondBubble].texture ? parts[SecondBubble] : reply;
	const float pivotX = cw / 2.0f, pivotY = (reply.y + last.y + last.h) / 2.0f;
	gs_matrix_push();
	gs_matrix_translate3f(pivotX * (1.0f - zoom), pivotY * (1.0f - zoom), 0.0f);
	gs_matrix_scale3f(zoom, zoom, 1.0f);

	const float top = parts[HeaderPart].y;
	drawPart(d, parts[HeaderPart], parts[HeaderPart].x, top, 1.0f);
	const float headX = cw / 2.0f + (1080.0f - 176.0f - 540.0f) * scale;
	drawCircle(d, little, littleFlip, headX, top + 70.0f * scale, 92.0f * scale, 1.0f);

	/* The picture, then the name and button, arrive one after the other. */
	const float face = settle(t, -0.1, 0.5);
	drawCircle(d, picture, flip, (float)camX, (float)camY, big * (0.6f + 0.4f * face), face);
	const float name = settle(t, 0.1, 0.45);
	drawPart(d, parts[NamePart], parts[NamePart].x, parts[NamePart].y + (1.0f - name) * 60.0f * scale, name);

	popPart(d, parts[FirstBubble], t, 3.1, 1.0f);
	popPart(d, parts[SecondBubble], t, 4.3, 1.0f);

	/* The small webcam sits by the latest incoming message, or by the dots while one is being written. */
	const Part *first = parts[FirstBubble].texture ? &parts[FirstBubble] : nullptr;
	const Part *second = parts[SecondBubble].texture ? &parts[SecondBubble] : nullptr;
	const bool typingFirst = first && t > 2.5 && t < 3.1;
	const bool typingSecond = second && t > 3.6 && t < 4.3;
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
		beside = (second && t >= 4.3) ? second : (t >= 3.1 ? first : nullptr);
	if (beside) {
		const float height = next ? parts[TypingBubble].h : beside->h;
		drawCircle(d, little, littleFlip, cw / 2.0f + (1080.0f - 84.0f - 540.0f) * scale,
			   beside->y + height - 44.0f * scale, 88.0f * scale, 1.0f);
	}

	/* The viewer's message is typed into the bar, sent, and pops up. */
	const bool typing = parts[Typed].texture && t >= 0.5 && t < 1.85;
	const double typed = std::clamp((t - 0.5) / 1.1, 0.0, 1.0);
	const int letters = (int)std::lround(typed * d->replyLength);
	/* Once the conversation has been read, the button says what to do next. */
	const bool invite = parts[CallToAction].texture && t >= kInviteAt;
	if (!invite) {
		drawPart(d, parts[InputBar], parts[InputBar].x, parts[InputBar].y, 1.0f);
		if (typing && letters > 0) {
			drawPart(d, parts[Typed], parts[Typed].x, parts[Typed].y, 1.0f, 1.0f, 0.5f, 0.5f,
				 (float)letters / (float)d->replyLength);
			drawPart(d, parts[Send], parts[Send].x, parts[Send].y, 1.0f);
		} else {
			drawPart(d, parts[Placeholder], parts[Placeholder].x, parts[Placeholder].y, 1.0f);
			drawPart(d, parts[InputIcons], parts[InputIcons].x, parts[InputIcons].y, 1.0f);
		}
	}
	popPart(d, parts[CallToAction], t, kInviteAt, 0.5f);
	popPart(d, parts[ReplyBubble], t, 1.85, 0.0f);
	popPart(d, parts[Heart], t, 2.35, 0.5f);
	gs_matrix_pop();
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
	/* From the bottom the chat itself moves; with the split overlay it is simply there behind the halves. */
	const float away = halves ? 0.0f : (float)std::max(1.0 - eased(age / slideSec), eased(left / slideSec));
	/* The messages start as the chat comes into view. */
	/* The halves take a moment to leave the middle, so the chat waits that long before it comes to life. */
	const double t = age - (halves ? (double)d->openSec.load() + 0.65 : slideSec - 0.1);
	const float big = (float)camSize;

	if (!leaving)
		playCues(d, since, t);

	gs_texture_t *picture = nullptr;
	if (cam && shootCam(d, cam, share, crop, (uint32_t)std::max(16.0f, std::round(big))))
		picture = gs_texrender_get_texture(d->camShot);
	obs_source_release(cam);
	if (!picture && d->parts[AvatarBig].texture) {
		picture = d->parts[AvatarBig].texture;
		flip = 0;
	}

	const bool previous = gs_framebuffer_srgb_enabled();
	gs_enable_framebuffer_srgb(true);
	gs_blend_state_push();
	gs_blend_function(GS_BLEND_ONE, GS_BLEND_INVSRCALPHA);
	gs_matrix_push();
	gs_matrix_translate3f(0.0f, std::round((float)ch * away), 0.0f);
	drawChat(d, picture, flip, cw, ch, camX, camY, camSize, t);
	gs_matrix_pop();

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
	obs_data_set_default_string(settings, "headline", "سلام، درخدمت شما هستیم");
	obs_data_set_default_string(settings, "line",
				    "فروشگاهی می‌سازیم که خرید ازش راحت باشه");
	obs_data_set_default_string(settings, "button", "برای مشاوره پیام بدید");
	obs_data_set_default_string(settings, "reply",
				    "مشاوره طراحی سایت فروشگاهی می‌خوام 👋");
	obs_data_set_default_string(settings, "handle", "مهندسین سایت");
	obs_data_set_default_string(settings, "avatar", "");
	obs_data_set_default_string(settings, "cta", "برای مشاوره دایرکت بدید");
	obs_data_set_default_string(settings, "cam", "");
	/* Colours are stored as 0xAABBGGRR. */
	obs_data_set_default_int(settings, "background", 0xFF000000);
	obs_data_set_default_int(settings, "cam_size", 34);
	obs_data_set_default_int(settings, "cam_y", 27);
	obs_data_set_default_int(settings, "slide_ms", 900);
	obs_data_set_default_string(settings, "entry", "halves");
	obs_data_set_default_bool(settings, "sound_on", true);
	obs_data_set_default_int(settings, "sound_volume", 50);
}

obs_properties_t *properties(void *data)
{
	obs_properties_t *props = obs_properties_create();
	obs_properties_add_button2(props, "toggle", obs_module_text("Outro.Toggle"), toggleClicked, data);
	obs_properties_add_text(props, "handle", obs_module_text("Outro.Handle"), OBS_TEXT_DEFAULT);
	obs_properties_add_text(props, "reply", obs_module_text("Outro.Reply"), OBS_TEXT_DEFAULT);
	obs_properties_add_text(props, "headline", obs_module_text("Outro.Headline"), OBS_TEXT_DEFAULT);
	obs_properties_add_text(props, "line", obs_module_text("Outro.Line"), OBS_TEXT_DEFAULT);
	obs_properties_add_text(props, "button", obs_module_text("Outro.Button"), OBS_TEXT_DEFAULT);
	obs_properties_add_text(props, "cta", obs_module_text("Outro.Cta"), OBS_TEXT_DEFAULT);
	obs_properties_add_path(props, "avatar", obs_module_text("Outro.Avatar"), OBS_PATH_FILE,
				"Images (*.png *.jpg *.jpeg)", nullptr);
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
	obs_properties_add_bool(props, "sound_on", obs_module_text("Outro.SoundOn"));
	obs_properties_add_int_slider(props, "sound_volume", obs_module_text("Outro.SoundVolume"), 0, 100, 1);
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
