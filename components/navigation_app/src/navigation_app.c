#include <navigation_app.h>
#include <lvgl.h>
#include <ui_theme.h>
#include <ui_utils.h>
#include <common_types.h>
#include <common_apis.h>
#include <app_types.h>
#include <global_locks.h>
#include <stdint.h>
#include <stdlib.h>
#include <stddef.h>
#include <string.h>

#include "assets/navigate_ico.h"

#define MAX_MAP_FRAME_SIZE 1024

typedef struct {
    size_t len;
    uint8_t* data;
} map_frame;

static lv_obj_t* background = NULL;
static lv_obj_t* map_base = NULL;
static const char* TAG = "Navigation App";
static map_frame frame = {
    .len = 0,
    .data = NULL,
};
static application_t navigation_app;

static int32_t get_road_width(uint8_t highway_type) {
    switch(highway_type) {
        case 0:
        case 1 :
        case 2 :
        case 3 :
            return 4;
        case 4 :
            return 3;
        case 5 :
        default :
            return 2;

    }
}

static void map_draw_event(lv_event_t * e) {
    if(lv_event_get_code(e) != LV_EVENT_DRAW_MAIN)
        return;

    if(frame.data != NULL && frame.len >= 2U) {
        lv_layer_t * layer = lv_event_get_layer(e);
        lv_draw_line_dsc_t line_dsc;
        lv_draw_line_dsc_init(&line_dsc);
        line_dsc.opa = LV_OPA_COVER;
        const lv_color_t color_red = lv_color_make(255, 0, 0);
        const lv_color_t color_white   = lv_color_white();
        uint16_t polyline_size = (uint16_t)frame.data[0] | ((uint16_t)frame.data[1] << 8);
        size_t i = 2;
        for (size_t p = 0; p < polyline_size && i + 2 <= frame.len; p++) {
            uint8_t road_type = frame.data[i++];
            uint8_t count = frame.data[i++];
            line_dsc.color = (road_type == 0)
                             ? color_red
                             : color_white;
            line_dsc.width = get_road_width(road_type);

            if (count < 2 || (size_t)count * 2 + i > frame.len) break;

            uint8_t p1x = frame.data[i++];
            uint8_t p1y = frame.data[i++];
            for (uint8_t k = 1; k < count; k++) {
                uint8_t p2x = frame.data[i++];
                uint8_t p2y = frame.data[i++];

                if (p1x >= 128 || p2x >= 128 || p1y >= 160 || p2y >= 160) {
                    ESP_LOGE(TAG, "Invalid segment %u,%u -> %u,%u", p1x, p1y, p2x, p2y);
                }
                else {
                    line_dsc.p1.x = p1x;
                    line_dsc.p1.y = p1y;
                    line_dsc.p2.x = p2x;
                    line_dsc.p2.y = p2y;

                    lv_draw_line(layer, &line_dsc);
                }

                p1x = p2x;
                p1y = p2y;
            }
        }
    }
}

static void draw_app_ui(lv_obj_t* parent) {
    if(frame.data) {
        ESP_LOGE(TAG, "Frame buffer already exists, attempting free");
        free(frame.data);
        frame.data = NULL;
        frame.len = 0;
    }
    frame.data = malloc(MAX_MAP_FRAME_SIZE);
    frame.len = 0;
    if (!frame.data) {
        ESP_LOGE(TAG, "Failed to allocate map frame");
        return;
    }
    WITH_UI_LOCK() {
        background = lv_obj_create(parent);
        lv_obj_set_size(background, 128, 160);
        remove_shadow_and_outline(background);
        lv_obj_set_style_bg_color(background, lv_color_black(), LV_STATE_DEFAULT);
        map_base = lv_obj_create(background);
        lv_obj_set_size(map_base, lv_pct(100), lv_pct(100));
        lv_obj_set_style_bg_opa(map_base, LV_OPA_TRANSP, LV_STATE_DEFAULT);
        remove_shadow_and_outline(map_base);
        lv_obj_add_event_cb(map_base, map_draw_event, LV_EVENT_DRAW_MAIN, NULL);
        lv_obj_t* dir_img = lv_image_create(background);
        lv_image_set_src(dir_img, &navigate_ico);
        lv_image_set_scale(dir_img, 128);
        lv_obj_align(dir_img, LV_ALIGN_CENTER, 0, 0);
    }
    uint8_t cmd = 0x01;
    request_resource(&navigation_app, MAP_NAVIGATION_REQUEST, &cmd);
    acquire_wakelock(&navigation_app);
}

static void receive_event(const app_update_t* update) {
    ESP_LOGD(TAG, "Received a new frame");
    if(update == NULL) return;
    if(update->req != MAP_NAVIGATION_REQUEST) return;
    generic_buffer_t incoming_frame;
    memcpy(&incoming_frame, update->data, sizeof(incoming_frame));
    WITH_UI_LOCK() {
        if(incoming_frame.data == NULL || incoming_frame.len > MAX_MAP_FRAME_SIZE ||
           frame.data == NULL || incoming_frame.len < 2U) {
            ESP_LOGE(TAG, "Invalid incoming frame : %zu %p",
                     incoming_frame.len, incoming_frame.data);
        }
        else {
            memcpy(frame.data, incoming_frame.data, incoming_frame.len);
            frame.len = incoming_frame.len;
            if(map_base)
                lv_obj_invalidate(map_base);
        }
    }
}

static void delete_app_ui() {
    WITH_UI_LOCK() {
        if(background)
            lv_obj_delete(background);
        background = NULL;
        map_base = NULL;
        if(frame.data) {
            free(frame.data);
            frame.data = NULL;
            frame.len = 0;
        }
    }
    uint8_t cmd = 0x02;
    request_resource(&navigation_app, MAP_NAVIGATION_REQUEST, &cmd);
    release_wakelock(&navigation_app);
}

static application_t navigation_app = {
    .ico = &navigate_ico,
    .name = "Navigate",
    .draw_app = draw_app_ui,
    .close_app = delete_app_ui,
    .handle_event = receive_event,
    .app_perms = APP_PERM_BLE | APP_PERM_WAKELOCK,
};

application_t* get_navigation_app(void) {
    return &navigation_app;
}
