/* Subtitles after a recording: runs zoominator-stt (tools/stt) on the video as its own program, shows the lines for
 * correction and writes them as an .srt file beside the video. The video itself is never changed. */
#include "zoominator-subtitles.hpp"
#include "zoominator-internal.hpp"

#include <obs-module.h>
#include <obs-frontend-api.h>

#include <memory>

#include <QComboBox>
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
#include <QSpinBox>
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

QList<Cue> intoLines(const QList<Cue> &words, int perLine, int maxChars, int lines)
{
	static const QString ends = QStringLiteral(".!?\u061F");
	perLine = std::max(perLine, 1);
	lines = std::max(lines, 1);
	QList<Cue> out;
	int inLine = 0, line = 0;
	qsizetype chars = 0;
	for (const Cue &word : words) {
		const bool full = inLine >= perLine || (maxChars > 0 && chars + 1 + word.text.size() > maxChars);
		const bool fresh = out.isEmpty() || word.start - out.last().end > kPauseMs ||
				   ends.contains(out.last().text.back()) || (full && line + 1 >= lines);
		if (fresh) {
			out.append(word);
			line = 0;
		} else {
			out.last().text += QLatin1Char(full ? '\n' : ' ') + word.text;
			out.last().end = word.end;
			++out.last().words;
			if (full)
				++line;
		}
		if (fresh || full) {
			inLine = 1;
			chars = word.text.size();
		} else {
			++inLine;
			chars += 1 + word.text.size();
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

QList<Cue> corrected(const QList<Cue> &words, const QList<Cue> &cues, const QStringList &texts)
{
	static const QRegularExpression space(QStringLiteral("\\s+"));
	QList<Cue> out;
	qsizetype at = 0;
	for (qsizetype i = 0; i < cues.size() && i < texts.size(); ++i) {
		const QList<Cue> said = words.mid(at, cues[i].words);
		at += cues[i].words;
		if (said.isEmpty() || texts[i] == cues[i].text) {
			out += said;
			continue;
		}
		const QStringList typed = texts[i].split(space, Qt::SkipEmptyParts);
		if (typed.size() == said.size()) {
			/* Words were only corrected: each keeps its own time. */
			for (qsizetype w = 0; w < typed.size(); ++w)
				out.append({said[w].start, said[w].end, typed[w]});
			continue;
		}
		/* Words were added or removed: the cue's time is shared out by their length. */
		qint64 total = 0, before = 0;
		for (const QString &word : typed)
			total += word.size();
		const qint64 start = said.first().start, span = said.last().end - start;
		for (const QString &word : typed) {
			const qint64 from = start + span * before / total;
			before += word.size();
			out.append({from, start + span * before / total, word});
		}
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
	char *path = obs_module_file("stt/zoominator-stt.exe");
	const QString program = QString::fromUtf8(path ? path : "");
	bfree(path);
	return program;
}

void open(const QString &video, int model, int perLine, int maxChars, int lines)
{
	auto *dialog = new QDialog(static_cast<QWidget *>(obs_frontend_get_main_window()));
	windows.removeAll(nullptr);
	windows.append(dialog);
	dialog->setAttribute(Qt::WA_DeleteOnClose);
	dialog->setWindowTitle(text("Subtitles.Window").arg(QFileInfo(video).fileName()));
	dialog->resize(680, 520);

	auto *lay = new QVBoxLayout(dialog);
	auto *status = new QLabel(text("Subtitles.Ready"), dialog);
	status->setWordWrap(true);
	status->setTextInteractionFlags(Qt::TextSelectableByMouse);
	lay->addWidget(status);

	/* Nothing runs until Start is pressed, so that these can be set first. */
	auto *top = new QHBoxLayout;
	top->addWidget(new QLabel(text("Subtitles.Model"), dialog));
	auto *comboModel = new QComboBox(dialog);
	comboModel->addItem(text("Subtitles.ModelFa"));
	comboModel->addItem(text("Subtitles.ModelEnFa"));
	comboModel->setCurrentIndex(model);
	top->addWidget(comboModel);
	auto *start = new QPushButton(text("Subtitles.Start"), dialog);
	start->setAutoDefault(false);
	top->addWidget(start);
	top->addStretch(1);
	lay->addLayout(top);

	/* How the words are cut into lines, changeable at any time without transcribing again. */
	auto *split = new QHBoxLayout;
	const auto number = [dialog, split](const char *label, int lowest, int highest, int value) {
		split->addWidget(new QLabel(text(label), dialog));
		auto *spin = new QSpinBox(dialog);
		spin->setRange(lowest, highest);
		spin->setValue(value);
		spin->setKeyboardTracking(false);
		split->addWidget(spin);
		split->addSpacing(12);
		return spin;
	};
	QSpinBox *spinWords = number("Subtitles.WordsPerLine", 1, 20, perLine);
	QSpinBox *spinChars = number("Subtitles.CharsPerLine", 0, 80, maxChars);
	spinChars->setSpecialValueText(text("Subtitles.NoLimit"));
	QSpinBox *spinLines = number("Subtitles.Lines", 1, 3, lines);
	split->addStretch(1);
	lay->addLayout(split);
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

	auto words = std::make_shared<QList<Cue>>();
	auto cues = std::make_shared<QList<Cue>>();
	const auto typed = [table]() {
		QStringList texts;
		for (int row = 0; row < table->rowCount(); ++row)
			texts << table->item(row, 1)->text();
		return texts;
	};
	const auto fill = [table, words, cues, spinWords, spinChars, spinLines]() {
		*cues = intoLines(*words, spinWords->value(), spinChars->value(), spinLines->value());
		table->setRowCount((int)cues->size());
		for (int row = 0; row < table->rowCount(); ++row) {
			const Cue &cue = cues->at(row);
			auto *time = new QTableWidgetItem(
				stamp(cue.start).mid(3, 7).replace(QLatin1Char(','), QLatin1Char('.'))); /* mm:ss.t */
			time->setFlags(Qt::ItemIsEnabled);
			auto *line = new QTableWidgetItem(cue.text);
			line->setTextAlignment(Qt::AlignRight | Qt::AlignAbsolute | Qt::AlignVCenter);
			table->setItem(row, 0, time);
			table->setItem(row, 1, line);
		}
	};
	const auto resplit = [status, words, cues, typed, fill]() {
		if (words->isEmpty())
			return; /* nothing transcribed yet: the numbers are just being set */
		*words = corrected(*words, *cues, typed());
		fill();
		status->setText(text("Subtitles.Changed"));
	};
	for (QSpinBox *spin : {spinWords, spinChars, spinLines})
		QObject::connect(spin, &QSpinBox::valueChanged, dialog, resplit);

	QObject::connect(save, &QPushButton::clicked, dialog, [status, cues, typed, srtPath]() {
		/* A cell still being typed into is committed when the button takes the focus. A copy is written:
		 * `cues` stays as it was split, so that corrections are still seen at the next re-split. */
		QList<Cue> out = *cues;
		const QStringList texts = typed();
		for (qsizetype row = 0; row < out.size(); ++row)
			out[row].text = texts[row];
		status->setText(text(writeSrt(srtPath, out) ? "Subtitles.Saved" : "Subtitles.SaveFailed")
					.arg(QDir::toNativeSeparators(srtPath)));
	});

	const QString program = programPath();
	if (program.isEmpty()) {
		status->setText(text("Subtitles.NoProgram"));
		start->setEnabled(false);
		dialog->show();
		return;
	}

	auto *process = new QProcess(dialog);
	QObject::connect(process, &QProcess::errorOccurred, dialog,
			 [process, status, start, comboModel](QProcess::ProcessError error) {
				 if (error != QProcess::FailedToStart)
					 return;
				 status->setText(text("Subtitles.Failed").arg(process->errorString()));
				 start->setEnabled(true);
				 comboModel->setEnabled(true);
			 });
	QObject::connect(
		process, &QProcess::finished, dialog,
		[process, status, start, comboModel, save, words, cues, fill, srtPath](int code,
										       QProcess::ExitStatus how) {
			comboModel->setEnabled(true);
			start->setEnabled(true);
			if (how != QProcess::NormalExit || code != 0) {
				const QString why = QString::fromUtf8(process->readAllStandardError()).trimmed();
				status->setText(
					text("Subtitles.Failed").arg(why.isEmpty() ? QString::number(code) : why));
				return;
			}
			*words = parseSrt(QString::fromUtf8(process->readAllStandardOutput()));
			if (words->isEmpty()) {
				status->setText(text("Subtitles.NoSpeech"));
				return;
			}
			fill();
			save->setEnabled(true);
			/* Again only for another model: the same one would give the same words, without the corrections. */
			start->setEnabled(false);
			start->setText(text("Subtitles.Again"));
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
	QObject::connect(comboModel, &QComboBox::currentIndexChanged, dialog, [start]() { start->setEnabled(true); });
	QObject::connect(start, &QPushButton::clicked, dialog, [=]() {
		start->setEnabled(false);
		comboModel->setEnabled(false);
		save->setEnabled(false);
		words->clear();
		cues->clear();
		table->setRowCount(0);
		status->setText(text("Subtitles.Working"));
		const bool both = comboModel->currentIndex() == 1;
		process->start(program, {QDir::toNativeSeparators(video),
					 both ? QStringLiteral("en-fa") : QStringLiteral("fa")});
	});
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
