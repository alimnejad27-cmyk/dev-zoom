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
/* dictor-fa writes one cue per word; this puts them together into cues of up to `lines` lines of `perLine` words
 * (the lines are separated by '\n'). A pause or the end of a sentence starts a new cue early. */
QList<Cue> intoLines(const QList<Cue> &words, int perLine, int lines);
QString toSrt(const QList<Cue> &cues);

/* The copy of dictor-fa that is built into the plugin's data folder (cmake/dictor-fa.cmake). */
QString programPath();

/* Opens a window that transcribes `video`, lets the lines be corrected and saves them next to it as .srt. */
void open(const QString &video, int perLine, int lines);
void closeAll();

} // namespace zoominator_subtitles
