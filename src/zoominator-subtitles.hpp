#pragma once

#include <QList>
#include <QString>

/* Subtitles for a recording: the words and their times come from the offline "dictor-fa" program. */
namespace zoominator_subtitles {

struct Cue {
	qint64 start = 0, end = 0; /* ms from the start of the video */
	QString text;
};

QList<Cue> parseSrt(const QString &srt);
/* dictor-fa writes one cue per word; this puts them together into short lines. */
QList<Cue> intoLines(const QList<Cue> &words);
QString toSrt(const QList<Cue> &cues);

/* The copy of dictor-fa that is built into the plugin's data folder (cmake/dictor-fa.cmake). */
QString programPath();

/* Opens a window that transcribes `video`, lets the lines be corrected and saves them next to it as .srt. */
void open(const QString &video);
void closeAll();

} // namespace zoominator_subtitles
