/* Subtitles after a recording: runs "dictor-fa transcribe" on the video as its own program, shows the lines for
 * correction and writes them as an .srt file beside the video. The video itself is never changed. */
#include "zoominator-subtitles.hpp"
#include "zoominator-internal.hpp"

#include <obs-module.h>
#include <obs-frontend-api.h>

#include <memory>

#include <QDialog>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QLabel>
#include <QMainWindow>
#include <QPlainTextEdit>
#include <QPointer>
#include <QProcess>
#include <QPushButton>
#include <QRegularExpression>
#include <QStyledItemDelegate>
#include <QTableWidget>
#include <QVBoxLayout>

#include <algorithm>

namespace zoominator_subtitles {
namespace {

constexpr qint64 kPauseMs = 600;    /* a silence this long starts a new line */
constexpr qint64 kShortestMs = 700; /* shorter lines cannot be read */

QList<QPointer<QDialog>> windows;

/* The table's own editor is a single line and would lose the break between two subtitle lines. */
class LineEditor : public QStyledItemDelegate {
public:
	using QStyledItemDelegate::QStyledItemDelegate;
	QWidget *createEditor(QWidget *parent, const QStyleOptionViewItem &, const QModelIndex &) const override
	{
		auto *edit = new QPlainTextEdit(parent);
		edit->setVerticalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
		return edit;
	}
	/* Taller than its row, so that another line can be typed. */
	void updateEditorGeometry(QWidget *editor, const QStyleOptionViewItem &option,
				  const QModelIndex &) const override
	{
		editor->setGeometry(option.rect.adjusted(0, 0, 0, std::max(0, 72 - option.rect.height())));
	}
};

QString text(const char *key)
{
	return QString::fromUtf8(obs_module_text(key));
}

QString stamp(qint64 ms)
{
	return QStringLiteral("%1:%2:%3,%4")
		.arg(ms / 3600000, 2, 10, QLatin1Char('0'))
		.arg(ms / 60000 % 60, 2, 10, QLatin1Char('0'))
		.arg(ms / 1000 % 60, 2, 10, QLatin1Char('0'))
		.arg(ms % 1000, 3, 10, QLatin1Char('0'));
}

bool writeSrt(const QString &path, const QList<Cue> &cues)
{
	QFile file(path);
	if (!file.open(QIODevice::WriteOnly))
		return false;
	const QByteArray data = toSrt(cues).toUtf8();
	return file.write(data) == data.size();
}

} // namespace

QList<Cue> parseSrt(const QString &srt)
{
	static const QRegularExpression times(
		QStringLiteral("^(\\d+):(\\d\\d):(\\d\\d),(\\d\\d\\d) --> (\\d+):(\\d\\d):(\\d\\d),(\\d\\d\\d)$"));
	const auto ms = [](const QRegularExpressionMatch &m, int at) {
		return ((m.captured(at).toLongLong() * 60 + m.captured(at + 1).toLongLong()) * 60 +
			m.captured(at + 2).toLongLong()) *
			       1000 +
		       m.captured(at + 3).toLongLong();
	};
	QList<Cue> cues;
	const QStringList lines = QString(srt).remove(QLatin1Char('\r')).split(QLatin1Char('\n'));
	for (qsizetype i = 0; i < lines.size(); ++i) {
		const QRegularExpressionMatch m = times.match(lines[i].trimmed());
		if (!m.hasMatch())
			continue;
		QStringList said;
		while (i + 1 < lines.size() && !lines[i + 1].trimmed().isEmpty())
			said << lines[++i].trimmed();
		if (!said.isEmpty())
			cues.append({ms(m, 1), ms(m, 5), said.join(QLatin1Char(' '))});
	}
	return cues;
}

QList<Cue> intoLines(const QList<Cue> &words, int perLine, int lines)
{
	static const QString ends = QStringLiteral(".!?\u061F");
	perLine = std::max(perLine, 1);
	const int most = perLine * std::max(lines, 1);
	QList<Cue> out;
	int count = 0;
	for (const Cue &word : words) {
		const bool fresh = out.isEmpty() || count >= most || word.start - out.last().end > kPauseMs ||
				   ends.contains(out.last().text.back());
		if (fresh) {
			out.append(word);
			count = 1;
		} else {
			out.last().text += QLatin1Char(count % perLine ? ' ' : '\n') + word.text;
			out.last().end = word.end;
			++count;
		}
	}
	for (qsizetype i = 0; i < out.size(); ++i) {
		qint64 end = std::max(out[i].end, out[i].start + kShortestMs);
		if (i + 1 < out.size())
			end = std::min(end, std::max(out[i + 1].start, out[i].end));
		out[i].end = end;
	}
	return out;
}

QString toSrt(const QList<Cue> &cues)
{
	QString out;
	int number = 0;
	for (const Cue &cue : cues) {
		QStringList said;
		for (const QString &line : cue.text.split(QLatin1Char('\n')))
			if (!line.trimmed().isEmpty())
				said << line.trimmed();
		if (said.isEmpty())
			continue; /* an emptied line is a removed line */
		out += QStringLiteral("%1\n%2 --> %3\n%4\n\n")
			       .arg(++number)
			       .arg(stamp(cue.start), stamp(cue.end), said.join(QLatin1Char('\n')));
	}
	return out;
}

QString programPath()
{
	char *path = obs_module_file("dictor-fa/dictor-fa.exe");
	const QString program = QString::fromUtf8(path ? path : "");
	bfree(path);
	return program;
}

void open(const QString &video, int perLine, int lines)
{
	auto *dialog = new QDialog(static_cast<QWidget *>(obs_frontend_get_main_window()));
	windows.removeAll(nullptr);
	windows.append(dialog);
	dialog->setAttribute(Qt::WA_DeleteOnClose);
	dialog->setWindowTitle(text("Subtitles.Window").arg(QFileInfo(video).fileName()));
	dialog->resize(680, 520);

	auto *lay = new QVBoxLayout(dialog);
	auto *status = new QLabel(text("Subtitles.Working"), dialog);
	status->setWordWrap(true);
	status->setTextInteractionFlags(Qt::TextSelectableByMouse);
	lay->addWidget(status);
	auto *table = new QTableWidget(0, 2, dialog);
	table->setHorizontalHeaderLabels({text("Subtitles.Time"), text("Subtitles.Line")});
	table->horizontalHeader()->setSectionResizeMode(0, QHeaderView::ResizeToContents);
	table->horizontalHeader()->setSectionResizeMode(1, QHeaderView::Stretch);
	table->verticalHeader()->hide();
	table->setItemDelegateForColumn(1, new LineEditor(table));
	/* Room for every line of a cue, also while it is being edited. */
	table->verticalHeader()->setSectionResizeMode(QHeaderView::ResizeToContents);
	lay->addWidget(table, 1);
	auto *buttons = new QHBoxLayout;
	auto *save = new QPushButton(text("Subtitles.Save"), dialog);
	auto *close = new QPushButton(text("Subtitles.Close"), dialog);
	save->setEnabled(false);
	save->setAutoDefault(false);
	close->setAutoDefault(false);
	buttons->addWidget(save);
	buttons->addStretch(1);
	buttons->addWidget(close);
	lay->addLayout(buttons);
	QObject::connect(close, &QPushButton::clicked, dialog, &QDialog::reject);

	const QFileInfo info(video);
	const QString srtPath = info.dir().filePath(info.completeBaseName() + QStringLiteral(".srt"));
	auto cues = std::make_shared<QList<Cue>>();

	QObject::connect(save, &QPushButton::clicked, dialog, [table, status, cues, srtPath]() {
		/* A cell still being typed into is committed when the button takes the focus. */
		for (int row = 0; row < table->rowCount(); ++row)
			(*cues)[row].text = table->item(row, 1)->text();
		status->setText(text(writeSrt(srtPath, *cues) ? "Subtitles.Saved" : "Subtitles.SaveFailed")
					.arg(QDir::toNativeSeparators(srtPath)));
	});

	const QString program = programPath();
	if (program.isEmpty()) {
		status->setText(text("Subtitles.NoProgram"));
		dialog->show();
		return;
	}

	auto *process = new QProcess(dialog);
	QObject::connect(process, &QProcess::errorOccurred, dialog, [process, status](QProcess::ProcessError error) {
		if (error == QProcess::FailedToStart)
			status->setText(text("Subtitles.Failed").arg(process->errorString()));
	});
	QObject::connect(
		process, &QProcess::finished, dialog,
		[process, table, status, save, cues, srtPath, perLine, lines](int code, QProcess::ExitStatus how) {
			if (how != QProcess::NormalExit || code != 0) {
				const QString why = QString::fromUtf8(process->readAllStandardError()).trimmed();
				status->setText(
					text("Subtitles.Failed").arg(why.isEmpty() ? QString::number(code) : why));
				return;
			}
			*cues = intoLines(parseSrt(QString::fromUtf8(process->readAllStandardOutput())), perLine,
					  lines);
			if (cues->isEmpty()) {
				status->setText(text("Subtitles.NoSpeech"));
				return;
			}
			table->setRowCount((int)cues->size());
			for (int row = 0; row < table->rowCount(); ++row) {
				const Cue &cue = cues->at(row);
				auto *time = new QTableWidgetItem(stamp(cue.start).mid(3, 7).replace(
					QLatin1Char(','), QLatin1Char('.'))); /* mm:ss.t */
				time->setFlags(Qt::ItemIsEnabled);
				auto *line = new QTableWidgetItem(cue.text);
				line->setTextAlignment(Qt::AlignRight | Qt::AlignAbsolute | Qt::AlignVCenter);
				table->setItem(row, 0, time);
				table->setItem(row, 1, line);
			}
			save->setEnabled(true);
			/* Written at once so nothing is lost; a file that is already there may hold corrections. */
			if (!QFileInfo::exists(srtPath))
				writeSrt(srtPath, *cues);
			status->setText(text("Subtitles.Check").arg(QDir::toNativeSeparators(srtPath)));
		});
	/* Closing the window stops the work. */
	QObject::connect(dialog, &QDialog::finished, process, [process]() {
		process->disconnect();
		process->kill();
	});
	process->start(program, {QStringLiteral("transcribe"), QDir::toNativeSeparators(video),
				 QStringLiteral("--lang"), QStringLiteral("fa"), QStringLiteral("--srt")});
	dialog->show();
	/* In case the next recording starts while this window is still open. */
	zoominator_hide_from_capture((quintptr)dialog->winId());
}

void closeAll()
{
	for (const QPointer<QDialog> &window : windows)
		delete window.data();
	windows.clear();
}

} // namespace zoominator_subtitles
