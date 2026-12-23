#include "config.h"
#include <plugin-support.h>
#include <util/platform.h>

#define CONFIG_FILE "config.json"
#define OLD_CONFIG_FILE "slack_config.json" //make it backwards compatible.

static obs_data_t *load_file(const char *name)
{
    char *path = obs_module_config_path(name);
    if (!path) {
        return NULL;
    }

    obs_data_t *data = obs_data_create_from_json_file(path);
    bfree(path);
    return data;
}

obs_data_t *config_open(void)
{
    obs_data_t *data = load_file(CONFIG_FILE);
    if (!data) {
        data = load_file(OLD_CONFIG_FILE);
    }
    if (!data) {
        data = obs_data_create();
    }
    return data;
}

void config_write(obs_data_t *data)
{
    char *dir = obs_module_config_path("");
    if (dir) {
        os_mkdirs(dir);
        bfree(dir);
    }

    char *path = obs_module_config_path(CONFIG_FILE);
    if (!path) {
        return;
    }

    if (!obs_data_save_json(data, path)) {
        obs_log(LOG_WARNING, "config: could not save %s", path);
    }
    bfree(path);
}