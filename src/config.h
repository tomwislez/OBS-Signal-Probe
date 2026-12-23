#pragma once

#include <obs-module.h>

obs_data_t *config_open(void);        /* never NULL, caller releases */
void config_write(obs_data_t *data);