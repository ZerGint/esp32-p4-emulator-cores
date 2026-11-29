#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

void picodrive_platform_init(void);
int picodrive_load_rom(const char *path);
void picodrive_request_quit(void);
void picodrive_run(void);
void picodrive_shutdown(void);
bool picodrive_menu_exit_requested(void);
