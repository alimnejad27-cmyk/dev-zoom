#pragma once

#include <QList>
#include <QString>
#include <QStringList>

/* Subtitles for a recording: the words and their times come from the offline zoominator-stt program (tools/stt). */
namespace zoominator_subtitles {

struct Cue {
	qint64 start = 0, end = 0; /* ms from the start of the video */
	QString text;
	int words = 1; /* how many spoken words it holds */
};

QList<Cue> parseSrt(const QString &srt);
/* zoominator-stt writes one cue per word; this puts them together into cues of up to `lines` lines. A line takes up
 * to `perLine` words and, unless `maxChars` is 0, up to that many characters (the lines are separated by '\n'). A
 * pause or the end of a sentence starts a new cue early. */
QList<Cue> intoLines(const QList<Cue> &words, int perLine, int maxChars, int lines);
/* The words again, carrying the corrections typed into cues made from them (`texts`, one for each cue). */
QList<Cue> corrected(const QList<Cue> &words, const QList<Cue> &cues, const QStringList &texts);
QString toSrt(const QList<Cue> &cues);

/* The program in the plugin's data folder (cmake/stt.cmake). */
QString programPath();

/* Opens a window that transcribes `video`, lets the lines be corrected and re-split, and saves them as .srt in
 * OBS's recording folder. */
void open(const QString &video, int perLine, int maxChars, int lines);
void closeAll();

} // namespace zoominator_subtitles
