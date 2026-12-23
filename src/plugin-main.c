#include <obs-module.h>
#include <obs-frontend-api.h>
#include <plugin-support.h>
#include <windows.h>
#include <shellapi.h>
#include "dispatcher.h"
#include "signal-monitor-filter.h"

OBS_DECLARE_MODULE()
OBS_MODULE_USE_DEFAULT_LOCALE(PLUGIN_NAME, "en-US")

static void open_dashboard_from_menu(void *private_data)
{
	UNUSED_PARAMETER(private_data);
	ShellExecuteA(NULL, "open", dispatcher_get_dashboard_url(), NULL, NULL, SW_SHOWNORMAL);
}

bool obs_module_load(void)
{
	obs_register_source(&signal_monitor_filter);
	if (!dispatcher_start()) {
		obs_log(LOG_WARNING, "dispatcher: failed to start webserver");
	}
	obs_frontend_add_tools_menu_item("Signal Monitor Dashboard", open_dashboard_from_menu, NULL);
	obs_log(LOG_INFO, "plugin loaded successfully (version %s)", PLUGIN_VERSION);
	return true;
}

void obs_module_unload(void)
{
	dispatcher_stop();
	obs_log(LOG_INFO, "plugin unloaded");
}