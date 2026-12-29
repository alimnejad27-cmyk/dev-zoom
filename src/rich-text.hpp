#pragma once

/* Text with color emoji drawn from the pictures in data/emoji, so that they look the same on every system. An
 * emoji without a picture there is left to the system's fonts. */

#include <obs-module.h>

#include <QImage>
#include <QString>
#include <QTextOption>
#include <QTextCursor>
#include <QTextDocument>
#include <QUrl>

#include <algorithm>
#include <cmath>
#include <memory>

/* The picture of one emoji, or a null image. */
inline QImage emojiImage(char32_t code)
{
	const QByteArray name = "emoji/" + QByteArray::number((uint)code, 16) + ".png";
	char *path = obs_module_file(name.constData());
	const QImage image = path ? QImage(QString::fromUtf8(path)) : QImage();
	bfree(path);
	return image;
}

/* The text laid out for painting with drawContents(), at most maxWidth wide before it wraps. */
inline std::unique_ptr<QTextDocument> richText(const QString &text, const QFont &font, const QColor &ink,
					       Qt::Alignment align, double maxWidth)
{
	auto doc = std::make_unique<QTextDocument>();
	doc->setDocumentMargin(0);
	doc->setDefaultFont(font);
	const bool rtl = std::any_of(text.begin(), text.end(), [](QChar c) {
		return c.direction() == QChar::DirR || c.direction() == QChar::DirAL;
	});
	QTextOption option(align | Qt::AlignAbsolute);
	option.setTextDirection(rtl ? Qt::RightToLeft : Qt::LeftToRight);
	option.setWrapMode(QTextOption::WrapAtWordBoundaryOrAnywhere);
	doc->setDefaultTextOption(option);

	QTextCursor cursor(doc.get());
	QTextCharFormat plain;
	plain.setForeground(ink);
	const int side = (int)std::lround(font.pixelSize() * 1.2);
	QString run;
	const auto points = text.toUcs4();
	for (int i = 0; i < points.size(); ++i) {
		const char32_t code = points[i];
		const QImage image = code > 0x2000 ? emojiImage(code) : QImage();
		if (image.isNull()) {
			run += QString::fromUcs4(&code, 1);
			continue;
		}
		cursor.insertText(run, plain);
		run.clear();
		const QString name = QStringLiteral("emoji:%1").arg((uint)code);
		doc->addResource(QTextDocument::ImageResource, QUrl(name),
				 image.scaled(side * 2, side * 2, Qt::IgnoreAspectRatio, Qt::SmoothTransformation));
		QTextImageFormat picture;
		picture.setName(name);
		picture.setWidth(side);
		picture.setHeight(side);
		picture.setVerticalAlignment(QTextCharFormat::AlignMiddle);
		cursor.insertImage(picture);
		/* The "show as a picture" mark that may follow has done its work. */
		if (i + 1 < points.size() && points[i + 1] == 0xFE0F)
			++i;
	}
	cursor.insertText(run, plain);
	doc->setTextWidth(std::min(maxWidth, std::ceil(doc->idealWidth()) + 1.0));
	return doc;
}
