#include <esp_log.h>
#include <esp_err.h>
#include <nvs.h>
#include <nvs_flash.h>
#include <driver/gpio.h>
#include <esp_event.h>
#include <time.h>
#include <sys/time.h>
#include <string.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/event_groups.h>
#include <esp_wifi.h>
#include <esp_sntp.h>

// Include the Xiaozhi hardware drivers
#include "board.h"
#include "display/display.h"
#include "lvgl.h"

#define TAG "main"

// --- Wi-Fi Credentials ---
#define WIFI_SSID "DIGIFIBRA-DA55_EXT"
#define WIFI_PASS "PDX44GCDUJ"

static EventGroupHandle_t s_wifi_event_group;
#define WIFI_CONNECTED_BIT BIT0

lv_obj_t *time_label;
lv_obj_t *date_label;

LV_FONT_DECLARE(lv_font_montserrat_48);

// --- Wi-Fi Event Handler ---
static void wifi_event_handler(void* arg, esp_event_base_t event_base, int32_t event_id, void* event_data) {
    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED) {
        esp_wifi_connect();
        ESP_LOGI(TAG, "Reconnecting to Wi-Fi...");
    } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        xEventGroupSetBits(s_wifi_event_group, WIFI_CONNECTED_BIT);
        ESP_LOGI(TAG, "Connected to Wi-Fi!");
    }
}

// --- Wi-Fi Initialization ---
void wifi_init_sta(void) {
    s_wifi_event_group = xEventGroupCreate();
    esp_netif_init();
    esp_netif_create_default_wifi_sta();
    
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    esp_wifi_init(&cfg);

    esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler, NULL, NULL);
    esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_event_handler, NULL, NULL);

    wifi_config_t wifi_config = {};
    strcpy((char*)wifi_config.sta.ssid, WIFI_SSID);
    strcpy((char*)wifi_config.sta.password, WIFI_PASS);

    esp_wifi_set_mode(WIFI_MODE_STA);
    esp_wifi_set_config(WIFI_IF_STA, &wifi_config);
    esp_wifi_start();

    ESP_LOGI(TAG, "Waiting for Wi-Fi connection...");
    xEventGroupWaitBits(s_wifi_event_group, WIFI_CONNECTED_BIT, pdFALSE, pdFALSE, portMAX_DELAY);
}

// --- SNTP Time Sync Initialization ---
void initialize_sntp(void) {
    ESP_LOGI(TAG, "Initializing SNTP for Time Sync");
    esp_sntp_setoperatingmode(SNTP_OPMODE_POLL);
    esp_sntp_setservername(0, "pool.ntp.org");
    esp_sntp_init();

    // Set timezone to Tarragona, Spain (Central European Time)
    setenv("TZ", "CET-1CEST,M3.5.0,M10.5.0/3", 1);
    tzset();
}

// --- The Clock Task ---
void clock_update_task(void *pvParameter) {
    time_t now;
    struct tm timeinfo;
    char time_str[16];
    char date_str[32];

    Display* display = Board::GetInstance().GetDisplay();

    while (1) {
        time(&now);
        localtime_r(&now, &timeinfo);
        
        display->Lock();
        
        // If the year is less than 2024, it means NTP hasn't synced from the internet yet
        if (timeinfo.tm_year < (2024 - 1900)) {
            if (time_label) lv_label_set_text(time_label, "Syncing...");
            if (date_label) lv_label_set_text(date_label, "Waiting for Wi-Fi");
        } else {
            // Once synced, format and display the real time
            strftime(time_str, sizeof(time_str), "%H:%M:%S", &timeinfo);
            strftime(date_str, sizeof(date_str), "%A, %b %d", &timeinfo);
            
            if (time_label) lv_label_set_text(time_label, time_str);
            if (date_label) lv_label_set_text(date_label, date_str);
        }
        
        display->Unlock();

        vTaskDelay(pdMS_TO_TICKS(1000)); 
    }
}

extern "C" void app_main(void)
{
    // 1. Core System Init
    ESP_ERROR_CHECK(esp_event_loop_create_default());

    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_LOGW(TAG, "Erasing NVS flash to fix corruption");
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);

    // 2. Hardware Init
    Board& board = Board::GetInstance();
    Display* display = board.GetDisplay();

    // 3. Hijack the LVGL Screen
    display->Lock();
    lv_obj_clean(lv_screen_active());
    lv_obj_set_style_bg_color(lv_screen_active(), lv_color_hex(0x000000), 0);

    time_label = lv_label_create(lv_screen_active());
    lv_obj_set_style_text_color(time_label, lv_color_hex(0xFFFFFF), 0); 
    lv_obj_set_style_text_font(time_label, &lv_font_montserrat_48, 0); 
    lv_obj_align(time_label, LV_ALIGN_CENTER, 0, -10);

    date_label = lv_label_create(lv_screen_active());
    lv_obj_set_style_text_color(date_label, lv_color_hex(0x888888), 0); 
    lv_obj_align_to(date_label, time_label, LV_ALIGN_OUT_BOTTOM_MID, 0, 10);
    display->Unlock();

    // 4. Start the clock tick task (It will show "Syncing..." initially)
    xTaskCreate(clock_update_task, "clock_update_task", 4096, NULL, 5, NULL);

    // 5. Connect to Wi-Fi and Sync Time
    wifi_init_sta();
    initialize_sntp();
}