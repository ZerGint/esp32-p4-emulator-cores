#pragma once

#include <stdbool.h>

void odroid_compat_init(const char *rom_path);
void odroid_compat_request_exit(void);
bool odroid_compat_exit_requested(void);
