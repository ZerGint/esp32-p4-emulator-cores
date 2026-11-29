#include <stdint.h>

#include "gui.h"
#include "papp_services.h"

rgb_t gui_pal[GUI_TOTALCOLORS];
extern void nes_papp_log(const char *message);

void gui_tick(int ticks) { (void)ticks; }
void gui_setrefresh(int frequency) { (void)frequency; }
int gui_init(void) { return 0; }
void gui_shutdown(void) {}
void gui_frame(bool draw) { (void)draw; }

void gui_sendmsg(int color, char *format, ...)
{
    (void)color;
    if (format != NULL) nes_papp_log(format);
}
