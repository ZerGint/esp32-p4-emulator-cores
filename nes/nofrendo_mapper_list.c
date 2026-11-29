/* Mapper registry for the supported Nofrendo PAPP build. */
#include <noftypes.h>
#include <nes_mmc.h>

extern mapintf_t map0_intf;
extern mapintf_t map1_intf;
extern mapintf_t map2_intf;
extern mapintf_t map3_intf;
extern mapintf_t map4_intf;
extern mapintf_t map227_intf;

const mapintf_t *mappers[] = {
    &map0_intf,
    &map1_intf,
    &map2_intf,
    &map3_intf,
    &map4_intf,
    &map227_intf,
    NULL,
};
