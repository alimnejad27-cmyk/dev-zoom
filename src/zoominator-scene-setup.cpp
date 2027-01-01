/* "Build the scene": puts back everything a recording needs after sources were deleted. What is already in the scene
 * is left as it is. */
#include "zoominator-internal.hpp"
#include "zoominator-phone.hpp"

#include <obs-module.h>

#include <QLabel>
#include <QPushButton>
#include <QTimer>
#include <QVBoxLayout>

#include <cstring>

namespace {

constexpr const char *kScreenKinds[] = {"monitor_capture", "display_capture", "screen_capture", "window_capture",
					"game_capture"};

QString text(const char *key)
{
	return QString::fromUtf8(obs_module_text(key));
}

bool isScreenCapture(obs_source_t *source)
{
	const char *id = obs_source_get_id(source);
	for (const char *kind : kScreenKinds)
		if (id && strcmp(id, kind) == 0)
			return true;
	return false;
}

/* The first screen capture among the scene's items, or nullptr. */
obs_sceneitem_t *screenItem(obs_scene_t *scene)
{
	obs_sceneitem_t *found = nullptr;
	obs_scene_enum_items(
		scene,
		[](obs_scene_t *, obs_sceneitem_t *item, void *param) {
			if (!isScreenCapture(obs_sceneitem_get_source(item)))
				return true;
			*static_cast<obs_sceneitem_t **>(param) = item;
			return false;
		},
		&found);
	return found;
}

/* A new display capture shows nothing until a monitor is chosen: takes the first real one. */
void chooseMonitor(obs_source_t *source)
{
	obs_properties_t *props = obs_source_properties(source);
	obs_property_t *list = obs_properties_get(props, "monitor_id");
	for (size_t i = 0; list && i < obs_property_list_item_count(list); ++i) {
		const char *value = obs_property_list_item_string(list, i);
		if (!value || !*value || strcmp(value, "DUMMY") == 0)
			continue;
		obs_data_t *settings = obs_data_create();
		obs_data_set_string(settings, "monitor_id", value);
		obs_source_update(source, settings);
		obs_data_release(settings);
		break;
	}
	obs_properties_destroy(props);
}

/* Makes sure the scene shows the screen, below everything else. Returns the capture's name if it was added. */
QString addScreen(obs_scene_t *scene)
{
	if (screenItem(scene))
		return {};

	obs_source_t *source = nullptr;
	obs_enum_sources(
		[](void *param, obs_source_t *candidate) {
			if (!isScreenCapture(candidate))
				return true;
			*static_cast<obs_source_t **>(param) = obs_source_get_ref(candidate);
			return false;
		},
		&source);
	if (!source) {
		source = obs_source_create("monitor_capture", "Display Capture", nullptr, nullptr);
		if (source)
			chooseMonitor(source);
	}
	if (!source)
		return {};

	QString name;
	if (obs_sceneitem_t *item = obs_scene_add(scene, source)) {
		/* Fitted to the canvas, as "Fit to screen" does. */
		obs_video_info ovi = {};
		if (obs_get_video_info(&ovi)) {
			vec2 bounds;
			vec2_set(&bounds, (float)ovi.base_width, (float)ovi.base_height);
			obs_sceneitem_set_bounds_type(item, OBS_BOUNDS_SCALE_INNER);
			obs_sceneitem_set_bounds(item, &bounds);
		}
		obs_sceneitem_set_order(item, OBS_ORDER_MOVE_BOTTOM);
		name = QString::fromUtf8(obs_source_get_name(source));
	}
	obs_source_release(source);
	return name;
}

/* Makes sure the camera is in the scene: the chosen source if it still exists, otherwise DroidCam. "name" is the
 * chosen webcam and is updated; "created" says a new DroidCam source was made. True if something was added. */
bool addCamera(obs_scene_t *scene, QString &name, bool &created)
{
	obs_source_t *source = name.isEmpty() ? nullptr : obs_get_source_by_name(name.toUtf8().constData());
	if (!source)
		source = zoominator_phone::findSource();
	if (!source && obs_source_get_display_name("droidcam_obs")) {
		const QByteArray newName = name.isEmpty() ? QByteArray("DroidCam OBS") : name.toUtf8();
		source = obs_source_create("droidcam_obs", newName.constData(), nullptr, nullptr);
		created = source != nullptr;
	}
	if (!source)
		return false;

	name = QString::fromUtf8(obs_source_get_name(source));
	const bool add = !find_scene_item_for_source(scene, source) && obs_scene_add(scene, source);
	obs_source_release(source);
	return add;
}

/* Which types of Zoominator's own sources the scene still lacks are added; returns their names. */
QStringList addOwnSources(obs_scene_t *scene)
{
	/* Bottom to top. */
	static constexpr const char *kOwn[][2] = {{"zoominator_cam_stage", "Stage.Name"},
						  {"zoominator_outro", "Outro.Name"},
						  {"zoominator_titles", "Title.Name"},
						  {"zoominator_split_overlay", "Split.OverlayName"}};
	QStringList added;
	for (const auto &own : kOwn) {
		struct Finder {
			const char *id;
			bool there;
		} finder{own[0], false};
		obs_scene_enum_items(
			scene,
			[](obs_scene_t *, obs_sceneitem_t *item, void *param) {
				auto *f = static_cast<Finder *>(param);
				const char *id = obs_source_get_id(obs_sceneitem_get_source(item));
				f->there = id && strcmp(id, f->id) == 0;
				return !f->there;
			},
			&finder);
		if (finder.there)
			continue;
		zoominator_add_to_current_scene(own[0], own[1]);
		added << text(own[1]);
	}
	return added;
}

} // namespace

void ZoominatorDialog::buildSceneSetup(QWidget *page, QVBoxLayout *lay)
{
	auto *button = new QPushButton(text("Dialog.Setup.Build"), page);
	auto *result = new QLabel(text("Dialog.Setup.About"), page);
	result->setWordWrap(true);
	lay->addWidget(button, 0, Qt::AlignLeft);
	lay->addSpacing(6);
	lay->addWidget(result);
	lay->addSpacing(16);
	connect(button, &QPushButton::clicked, this, [this, result]() { buildScene(result); });
}

void ZoominatorDialog::buildScene(QLabel *result)
{
	obs_source_t *sceneSource = obs_frontend_get_current_scene();
	obs_scene_t *scene = sceneSource ? obs_scene_from_source(sceneSource) : nullptr;
	if (!scene) {
		obs_source_release(sceneSource);
		return;
	}
	applyToController(); /* what is in the window is kept */
	auto &c = ZoominatorController::instance();

	QStringList added;
	const QString screen = addScreen(scene);
	if (!screen.isEmpty()) {
		c.includedSources.insert(screen); /* the zoom moves it */
		added << screen;
	}
	bool newPhone = false;
	if (addCamera(scene, c.cam.sourceName, newPhone))
		added << c.cam.sourceName;
	added << addOwnSources(scene);
	obs_source_release(sceneSource);

	const int keys = zoominator_set_missing_keys();
	c.saveSettings();
	c.rebuildRuntimeHooks();
	loadFromController();

	if (added.isEmpty() && keys == 0)
		result->setText(text("Dialog.Setup.Nothing"));
	else
		result->setText(text("Dialog.Setup.Done").arg(added.join(QStringLiteral(", "))).arg(keys));
	/* A new DroidCam source has no phone yet. */
	if (newPhone)
		QTimer::singleShot(500, this, []() { zoominator_phone::reconnect(); });
}
