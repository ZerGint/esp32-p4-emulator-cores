#pragma once

#include <stddef.h>
#include <stdbool.h>
#include <stdint.h>

#define PAPP_SERVICES_ABI 2u

/* Optional allocation hint for apps with latency-sensitive working sets. */
#define PAPP_MEM_CAP_INTERNAL (1u << 0)

#define PAPP_TASK_CORE_ANY (-1)

typedef void (*papp_task_entry_t)(void *argument);

typedef enum {
    PAPP_GAME_MENU_KEEP_OPEN = 0,
    PAPP_GAME_MENU_CLOSE = 1,
} papp_game_menu_action_result_t;

typedef papp_game_menu_action_result_t (*papp_game_menu_action_t)(
    void *action_context, size_t selection, bool *has_save,
    const char **status_text, bool *status_success);

typedef struct {
    uint32_t x;
    uint32_t y;
    uint32_t width;
    uint32_t height;
} papp_video_viewport_t;

enum {
    PAPP_VIDEO_GEOMETRY_INTEGER_2X_CENTERED = 1u,
};

typedef struct {
    const uint16_t *pixels;
    size_t buffer_size_bytes;
    uint32_t width;
    uint32_t height;
    uint32_t stride_pixels;
    papp_video_viewport_t viewport;
    uint32_t geometry;
} papp_video_frame_rgb565_t;

enum {
    PAPP_BUTTON_A = 1u << 0,
    PAPP_BUTTON_B = 1u << 1,
    PAPP_BUTTON_START = 1u << 2,
    PAPP_BUTTON_SELECT = 1u << 3,
    PAPP_BUTTON_UP = 1u << 4,
    PAPP_BUTTON_DOWN = 1u << 5,
    PAPP_BUTTON_LEFT = 1u << 6,
    PAPP_BUTTON_RIGHT = 1u << 7,
    PAPP_BUTTON_EXIT = 1u << 8,
    PAPP_BUTTON_X = 1u << 9,
    PAPP_BUTTON_Y = 1u << 10,
    PAPP_BUTTON_LB = 1u << 11,
    PAPP_BUTTON_RB = 1u << 12,
    PAPP_BUTTON_GUIDE = 1u << 13,
    PAPP_BUTTON_SHARE = 1u << 14,
    PAPP_BUTTON_L3 = 1u << 15,
    PAPP_BUTTON_R3 = 1u << 16,
};

typedef struct {
    uint32_t abi_version;
    uint32_t struct_size;
    void *context;
    void (*log)(void *context, const char *message);
    int (*display_fill)(void *context, uint16_t rgb565);
    int (*input_read)(void *context, uint32_t *buttons);
    int (*audio_submit)(void *context, const int16_t *samples, uint32_t count,
                        uint32_t sample_rate);
    void (*request_exit)(void *context);
    /* Appended in service ABI 2. Keep struct_size checks for compatibility. */
    int64_t (*time_us)(void *context);
    void *(*mem_alloc)(void *context, size_t size);
    void (*mem_free)(void *context, void *ptr);
    void *(*file_open_read)(void *context, const char *path);
    size_t (*file_read)(void *context, void *stream, void *buffer,
                        size_t bytes);
    int (*file_seek)(void *context, void *stream, int64_t offset, int whence);
    int (*file_close)(void *context, void *stream);
    int (*display_frame_rgb565)(void *context, const uint16_t *pixels,
                                uint32_t width, uint32_t height,
                                uint32_t stride_pixels);
    /* Yield/sleep until a monotonic deadline; lets apps pace frames without
     * spinning when the emulation core is ahead of real time. */
    int (*sleep_until_us)(void *context, int64_t deadline_us);
    int64_t (*file_size)(void *context, void *stream);
    /* Optional launcher-selected ROM path; NULL means no ROM was selected. */
    const char *rom_path;
    /* Optional ABI-2 tail extension. Callers must verify struct_size through
     * this field before reading it. pixels points to the first visible index;
     * stride_pixels is the row pitch in indexed pixels (not bytes). Indexed
     * NES frames remain app-owned; the launcher consumes them synchronously
     * into its inactive display buffer. */
    int (*display_frame_indexed_rgb565)(void *context, const uint8_t *pixels,
                                        const uint16_t *palette_rgb565,
                                        uint32_t width, uint32_t height,
                                        uint32_t stride_pixels);
    /* Optional ABI-2 tail extension. Internal requests may fall back to
     * external memory when the requested capability is unavailable. */
    void *(*mem_alloc_caps)(void *context, size_t size, uint32_t caps);
    /* Optional ABI-2 tail extension for bounded PAPP worker pipelines.
     * ESP-IDF's task-create API interprets stack_depth_bytes as bytes. A created
     * worker must be joined before app_entry returns so its code stays mapped. */
    void *(*task_create_pinned)(void *context, papp_task_entry_t entry,
                                const char *name, uint32_t stack_depth_bytes,
                                void *argument, uint32_t priority, int32_t core);
    int (*task_join)(void *context, void *task, uint32_t timeout_ms);
    void *(*queue_create)(void *context, uint32_t length, uint32_t item_size);
    int (*queue_send)(void *context, void *queue, const void *item,
                      uint32_t timeout_ms);
    int (*queue_receive)(void *context, void *queue, void *item,
                         uint32_t timeout_ms);
    void (*queue_delete)(void *context, void *queue);
    /* Optional ABI-2 tail extension; older PAPPs ignore it. */
    int (*snes_iram_convert_rgb565)(void *context, const uint16_t *source,
                                    uint16_t *destination,
                                    uint32_t source_width,
                                    uint32_t source_height,
                                    uint32_t source_pitch,
                                    uint32_t *accelerator_us);
    /* Optional ABI-2 tail extension for one bounded SNES planar tile decode.
     * Table pointers refer to four 4x16 uint32_t lookup tables. */
    int (*snes_iram_decode_tile)(void *context, const uint8_t *vram,
                                 uint32_t tile_addr, uint32_t bitshift,
                                 uint32_t depth, uint8_t *cache,
                                 const uint32_t *odd_high,
                                 const uint32_t *odd_low,
                                 const uint32_t *even_high,
                                 const uint32_t *even_low,
                                 uint8_t *tile_state,
                                 uint32_t *accelerator_us,
                                 uint32_t *reject_reason);
    /* Optional ABI-2 tail extension; synchronous native-size RGB565 frame. */
    int (*display_frame_native_rgb565)(
        void *context, const papp_video_frame_rgb565_t *frame);
    /* Optional tail extensions for app-owned save states and modal menus. */
    void *(*file_open_write)(void *context, const char *path);
    size_t (*file_write)(void *context, void *stream, const void *buffer,
                         size_t bytes);
    int64_t (*file_tell)(void *context, void *stream);
    int (*file_mkdir)(void *context, const char *path);
    int (*game_menu_select)(void *context, const char *title,
                            const char *const *items, size_t item_count,
                            size_t initial_selection);
    /* Modal menu variant for apps whose Save/Load action must keep the menu
     * visible and report its result in the footer. Added as ABI-2 tail. */
    int (*game_menu_run)(void *context, const char *title,
                         const char *const *items, size_t item_count,
                         size_t initial_selection, bool has_save,
                         papp_game_menu_action_t action,
                         void *action_context);
    /* Optional ABI-2 tail extension for independent gamepad players.
     * player is zero-based (0=P1, 1=P2); invalid players return no buttons.
     * Older PAPPs keep using input_read(), which continues to read P1. */
    int (*input_read_player)(void *context, unsigned player,
                             uint32_t *buttons);
    /* Optional ABI-2 tail extension: the touch state of the last input_read() (so call that
     * first, every frame). Returns 1 and the position in the 256x240 frame (the area the launcher
     * shows 2x in the middle of the screen) while a finger is inside that area, 0 otherwise.
     * Works whether or not a gamepad is connected. */
    int (*touch_read)(void *context, int32_t *x, int32_t *y);
} papp_services_v2_t;

#define PAPP_SERVICES_V2_NATIVE_RGB565_SIZE \
    (offsetof(papp_services_v2_t, display_frame_native_rgb565) + \
     sizeof(((papp_services_v2_t *)0)->display_frame_native_rgb565))

#define PAPP_SERVICES_HAS_FIELD(services, member) \
    ((services) != NULL && \
     (services)->struct_size >= \
         offsetof(papp_services_v2_t, member) + sizeof((services)->member))

#define PAPP_SERVICES_V2_BASE_SIZE \
    (offsetof(papp_services_v2_t, rom_path) + sizeof(((papp_services_v2_t *)0)->rom_path))

typedef int (*papp_entry_v2_t)(const papp_services_v2_t *services);
