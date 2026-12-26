/* The quick titles window: a key opens a small box for the feature titles, so they can be written right before a
 * recording without going through OBS. One title per line; saved into the "Zoominator Titles" source. */
#include "zoominator-internal.hpp"

#include <obs-module.h>

#include <QDialog>
#include <QHBoxLayout>
#include <QLabel>
#include <QPlainTextEdit>
#include <QPointer>
#include <QPushButton>
#include <QShortcut>
#include <QVBoxLayout>

#include <cstring>

namespace {

constexpr const char *kTitlesId = "zoominator_titles";

QPointer<QDialog> window;

QString text(const char *key)
{
	return QString::fromUtf8(obs_module_text(key));
}

/* The titles source of the current scene, else any; the caller releases it. */
obs_source_t *findTitles()
{
	obs_source_t *found = nullptr;
	obs_source_t *sceneSource = obs_frontend_get_current_scene();
	if (obs_scene_t *scene = sceneSource ? obs_scene_from_source(sceneSource) : nullptr) {
		obs_scene_enum_items(
			scene,
			[](obs_scene_t *, obs_sceneitem_t *item, void *param) {
				obs_source_t *source = obs_sceneitem_get_source(item);
				const char *id = obs_source_get_id(source);
				if (!id || strcmp(id, kTitlesId) != 0)
					return true;
				*static_cast<obs_source_t **>(param) = obs_source_get_ref(source);
				return false;
			},
			&found);
	}
	obs_source_release(sceneSource);
	if (found)
		return found;
	obs_enum_sources(
		[](void *param, obs_source_t *source) {
			const char *id = obs_source_get_id(source);
			if (!id || strcmp(id, kTitlesId) != 0)
				return true;
			*static_cast<obs_source_t **>(param) = obs_source_get_ref(source);
			return false;
		},
		&found);
	return found;
}

/* What the titles source holds, or nothing when there is no source yet. */
QString currentTitles()
{
	obs_source_t *source = findTitles();
	if (!source)
		return QString();
	obs_data_t *settings = obs_source_get_settings(source);
	const QString titles = QString::fromUtf8(obs_data_get_string(settings, "titles"));
	obs_data_release(settings);
	obs_source_release(source);
	return titles;
}

/* Puts the titles into the source of the current scene, adding one if needed, and starts over from the first. */
void saveTitles(const QString &titles)
{
	zoominator_add_to_current_scene(kTitlesId, "Title.Name");
	obs_source_t *source = findTitles();
	if (!source)
		return;
	obs_data_t *settings = obs_source_get_settings(source);
	if (titles != QString::fromUtf8(obs_data_get_string(settings, "titles"))) {
		obs_data_set_string(settings, "titles", titles.toUtf8().constData());
		obs_source_update(source, settings);
		calldata_t cd = {};
		proc_handler_call(obs_source_get_proc_handler(source), "rewind", &cd);
		calldata_free(&cd);
		obs_frontend_save();
	}
	obs_data_release(settings);
	obs_source_release(source);
}

} // namespace

bool ZoominatorController::quickTitlesFocused()
{
	return window && window->isActiveWindow();
}

void ZoominatorController::closeQuickTitles()
{
	delete window.data();
}

/* Main thread. Opens the window; while it is open the same key saves and closes it. */
void ZoominatorController::toggleQuickTitles()
{
	if (shuttingDown)
		return;
	if (window) {
		window->accept();
		return;
	}

	/* No parent: it must come up even while OBS is minimized. */
	auto *dialog = new QDialog(nullptr, Qt::Dialog | Qt::WindowStaysOnTopHint);
	window = dialog;
	dialog->setAttribute(Qt::WA_DeleteOnClose);
	dialog->setWindowTitle(text("QuickTitles.Window"));
	dialog->resize(440, 300);

	auto *lay = new QVBoxLayout(dialog);
	auto *help = new QLabel(text("QuickTitles.Help"), dialog);
	help->setWordWrap(true);
	lay->addWidget(help);
	auto *edit = new QPlainTextEdit(dialog);
	edit->setLayoutDirection(Qt::RightToLeft);
	QFont font = edit->font();
	font.setPointSizeF(font.pointSizeF() * 1.3);
	edit->setFont(font);
	edit->setPlainText(currentTitles());
	edit->moveCursor(QTextCursor::End);
	lay->addWidget(edit, 1);

	auto *buttons = new QHBoxLayout;
	auto *save = new QPushButton(text("QuickTitles.Save"), dialog);
	auto *clear = new QPushButton(text("Reels.Keys.Clear"), dialog);
	auto *cancel = new QPushButton(text("QuickTitles.Cancel"), dialog);
	save->setDefault(true);
	clear->setAutoDefault(false);
	cancel->setAutoDefault(false);
	buttons->addWidget(save);
	buttons->addWidget(clear);
	buttons->addStretch(1);
	buttons->addWidget(cancel);
	lay->addLayout(buttons);

	QObject::connect(save, &QPushButton::clicked, dialog, &QDialog::accept);
	QObject::connect(cancel, &QPushButton::clicked, dialog, &QDialog::reject);
	QObject::connect(clear, &QPushButton::clicked, edit, [edit]() {
		edit->clear();
		edit->setFocus();
	});
	for (const int key : {Qt::Key_Return, Qt::Key_Enter}) {
		auto *shortcut =
			new QShortcut(QKeySequence(QKeyCombination(Qt::ControlModifier, Qt::Key(key))), dialog);
		QObject::connect(shortcut, &QShortcut::activated, dialog, &QDialog::accept);
	}
	QObject::connect(dialog, &QDialog::accepted, dialog, [edit]() { saveTitles(edit->toPlainText()); });

	/* The window that had the keyboard gets it back afterwards. */
	const quintptr before = zoominator_foreground_window();
	QObject::connect(dialog, &QDialog::finished, dialog, [before]() { zoominator_bring_to_front(before); });

	zoominator_hide_from_capture((quintptr)dialog->winId());
	dialog->show();
	zoominator_bring_to_front((quintptr)dialog->winId());
	dialog->raise();
	dialog->activateWindow();
	edit->setFocus();
}
