/* The phone as webcam: reconnects the DroidCam source without opening its properties. */

#include "zoominator-phone.hpp"

#include <QTimer>

#include <cstring>

#include "plugin-support.h"
#include "zoominator-controller.hpp"

namespace zoominator_phone {
namespace {

constexpr const char *kDroidCamId = "droidcam_obs";
constexpr int kEveryMs = 8000;
constexpr int kTries = 15; /* two minutes: time to open the app on the phone */

bool activated(obs_source_t *source)
{
	obs_data_t *settings = obs_source_get_settings(source);
	const bool on = obs_data_get_bool(settings, "activated");
	obs_data_release(settings);
	return on;
}

bool press(obs_source_t *source, obs_properties_t *props, const char *button)
{
	obs_property_t *property = obs_properties_get(props, button);
	if (!property)
		return false;
	obs_property_button_clicked(property, source);
	return true;
}

} // namespace

obs_source_t *findSource()
{
	obs_source_t *found = nullptr;
	obs_enum_sources(
		[](void *param, obs_source_t *source) {
			const char *id = obs_source_get_id(source);
			if (!id || strcmp(id, kDroidCamId) != 0)
				return true;
			*static_cast<obs_source_t **>(param) = obs_source_get_ref(source);
			return false;
		},
		&found);
	return found;
}

State state()
{
	obs_source_t *source = findSource();
	if (!source)
		return State::Missing;
	const State now = !activated(source)                  ? State::Off
			  : obs_source_get_width(source) == 0 ? State::Waiting
							      : State::On;
	obs_source_release(source);
	return now;
}

bool reconnect()
{
	obs_source_t *source = findSource();
	if (!source)
		return false;
	obs_properties_t *props = obs_source_properties(source);
	/* The connect button is a toggle. */
	if (activated(source))
		press(source, props, "connect");
	press(source, props, "refresh");
	press(source, props, "connect");
	obs_properties_destroy(props);
	const bool on = activated(source);
	obs_log(LOG_INFO, "[Zoominator] phone camera: reconnect %s", on ? "activated DroidCam" : "found no phone");
	obs_source_release(source);
	return on;
}

void watchAtStart()
{
	auto *controller = &ZoominatorController::instance();
	auto *timer = new QTimer(controller);
	timer->setInterval(kEveryMs);
	QObject::connect(timer, &QTimer::timeout, controller, [timer, controller, tries = 0]() mutable {
		obs_source_t *source = controller->phoneAutoConnect ? findSource() : nullptr;
		const bool done = !source || obs_source_get_width(source) > 0 || ++tries > kTries;
		const bool shown = source && obs_source_showing(source);
		obs_source_release(source);
		if (done) {
			timer->stop();
			timer->deleteLater();
		} else if (shown) {
			reconnect();
		}
	});
	timer->start();
}

} // namespace zoominator_phone
