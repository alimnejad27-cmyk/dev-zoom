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

/* Where dictor-fa's installer puts it; `chosen` wins when it is not empty. */
QString programPath(const QString &chosen);

/* Opens a window that transcribes `video`, lets the lines be corrected and saves them next to it as .srt. */
void open(const QString &video, const QString &chosenProgram);
void closeAll();

} // namespace zoominator_subtitles
