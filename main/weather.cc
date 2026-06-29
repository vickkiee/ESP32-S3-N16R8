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
#include <esp_http_client.h>
#include <cJSON.h>

// Include the Xiaozhi hardware drivers
#include "board.h"
#include "display/display.h"
#include "lvgl.h"

#define TAG "weather_station"

// --- Wi-Fi Credentials ---
#define WIFI_SSID "DIGIFIBRA-DA55_EXT"
#define WIFI_PASS "PDX44GCDUJ"

// --- Weather API Configuration (Tarragona, Spain) ---
// Fetches current temperature, humidity, and weather condition codes
#define WEATHER_URL "http://api.open-meteo.com/v1/forecast?latitude=41.1189&longitude=1.2445&current=temperature_2m,relative_humidity_2m,weather_code"

static EventGroupHandle_t s_wifi_event_group;
#define WIFI_CONNECTED_BIT BIT0

// Global UI Objects
lv_obj_t *time_label;
lv_obj_t *date_label;
lv_obj_t *temp_label;
lv_obj_t *weather_label;

LV_FONT_DECLARE(lv_font_montserrat_48);

// Global Weather Strings
char current_temp[16] = "--°C";
char current_condition[32] = "Loading...";

// --- Map Open-Meteo WMO Codes to Readable text ---
const char* get_weather_desc(int code) {
    if (code == 0) return "Clear Sky";
    if (code >= 1 && code <= 3) return "Partly Cloudy";
    if (code >= 45 && code <= 48) return "Foggy";
    if (code >= 51 && code <= 55) return "Drizzle";
    if (code >= 61 && code <= 65) return "Rainy";
    if (code >= 71 && code <= 75) return "Snowy";
    if (code >= 80 && code <= 82) return "Rain Showers";
    if (code >= 95 && code <= 99) return "Thunderstorm";
    return "Cloudy";
}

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

    xEventGroupWaitBits(s_wifi_event_group, WIFI_CONNECTED_BIT, pdFALSE, pdFALSE, portMAX_DELAY);
}

void initialize_sntp(void) {
    esp_sntp_setoperatingmode(SNTP_OPMODE_POLL);
    esp_sntp_setservername(0, "pool.ntp.org");
    esp_sntp_init();
    setenv("TZ", "CET-1CEST,M3.5.0,M10.5.0/3", 1);
    tzset();
}

// --- HTTP Weather Fetching Task ---
void weather_update_task(void *pvParameter) {
    // Wait a brief moment for the network connection to completely stabilize
    vTaskDelay(pdMS_TO_TICKS(5000));
    
    char *response_buffer = (char*)malloc(2048);
    Display* display = Board::GetInstance().GetDisplay();

    while (1) {
        if (response_buffer == NULL) {
            ESP_LOGE(TAG, "Failed to allocate memory for HTTP response");
            vTaskDelay(pdMS_TO_TICKS(10000));
            continue;
        }

        esp_http_client_config_t config = {};
        config.url = WEATHER_URL;
        config.timeout_ms = 5000;
        
        esp_http_client_handle_t client = esp_http_client_init(&config);
        
        if (esp_http_client_open(client, 0) == ESP_OK) {
            
            // Fetch headers, but IGNORE the exact content_length 
            // because Open-Meteo uses "Chunked Transfer Encoding" (length = -1).
            esp_http_client_fetch_headers(client);
            
            // Read up to 2047 bytes directly from the stream
            int bytes_read = esp_http_client_read_response(client, response_buffer, 2047);
            
            if (bytes_read > 0) {
                response_buffer[bytes_read] = '\0'; // Null-terminate string
                
                // Parse the JSON Payload
                cJSON *root = cJSON_Parse(response_buffer);
                if (root) {
                    cJSON *current = cJSON_GetObjectItem(root, "current");
                    if (current) {
                        double temp = cJSON_GetObjectItem(current, "temperature_2m")->valuedouble;
                        double humidity = cJSON_GetObjectItem(current, "relative_humidity_2m")->valuedouble;
                        int code = cJSON_GetObjectItem(current, "weather_code")->valueint;
                        
                        // Thread-safe update of our strings
                        display->Lock();
                        snprintf(current_temp, sizeof(current_temp), "%.1f°C", temp);
                        snprintf(current_condition, sizeof(current_condition), "%s | %.0f%% RH", get_weather_desc(code), humidity);
                        display->Unlock();
                        
                        ESP_LOGI(TAG, "Weather updated: %s, %s", current_temp, current_condition);
                    } else {
                        ESP_LOGE(TAG, "JSON missing 'current' object!");
                    }
                    cJSON_Delete(root);
                } else {
                    ESP_LOGE(TAG, "Failed to parse JSON!");
                }
            } else {
                 ESP_LOGE(TAG, "Failed to read HTTP response body");
            }
        } else {
            ESP_LOGE(TAG, "HTTP Request Failed");
        }
        esp_http_client_cleanup(client);

        // Fetch weather update once every 15 minutes
        vTaskDelay(pdMS_TO_TICKS(15 * 60 * 1000));
    }
    free(response_buffer);
}

// --- The Clock & UI Refresh Task ---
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
        
        if (timeinfo.tm_year < (2024 - 1900)) {
            if (time_label) lv_label_set_text(time_label, "Syncing...");
            if (date_label) lv_label_set_text(date_label, "Connecting Wi-Fi");
        } else {
            strftime(time_str, sizeof(time_str), "%H:%M", &timeinfo); // Dropped seconds for a cleaner look
            strftime(date_str, sizeof(date_str), "%A, %b %d", &timeinfo);
            
            if (time_label) lv_label_set_text(time_label, time_str);
            if (date_label) lv_label_set_text(date_label, date_str);
            if (temp_label) lv_label_set_text(temp_label, current_temp);
            if (weather_label) lv_label_set_text(weather_label, current_condition);
        }
        
        display->Unlock();
        vTaskDelay(pdMS_TO_TICKS(1000)); 
    }
}

extern "C" void app_main(void)
{
    ESP_ERROR_CHECK(esp_event_loop_create_default());

    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);

    // Initialize Hardware using Xiaozhi Drivers
    Board& board = Board::GetInstance();
    Display* display = board.GetDisplay();

    // Setup UI Layout
    display->Lock();
    lv_obj_clean(lv_screen_active());
    lv_obj_set_style_bg_color(lv_screen_active(), lv_color_hex(0x0a0a12), 0); // Subtle midnight blue background

    // 1. Time Label (Shifted slightly upward to make space)
    time_label = lv_label_create(lv_screen_active());
    lv_obj_set_style_text_color(time_label, lv_color_hex(0xFFFFFF), 0); 
    lv_obj_set_style_text_font(time_label, &lv_font_montserrat_48, 0); 
    lv_obj_align(time_label, LV_ALIGN_CENTER, 0, -45);

    // 2. Date Label
    date_label = lv_label_create(lv_screen_active());
    lv_obj_set_style_text_color(date_label, lv_color_hex(0x999999), 0); 
    lv_obj_align_to(date_label, time_label, LV_ALIGN_OUT_BOTTOM_MID, 0, 5);

    // 3. Live Temperature Label (Bright Amber/Orange color)
    temp_label = lv_label_create(lv_screen_active());
    lv_obj_set_style_text_color(temp_label, lv_color_hex(0xFF9F43), 0);
    lv_obj_set_style_text_font(temp_label, &lv_font_montserrat_48, 0); // Reuses the large font size
    lv_obj_align(temp_label, LV_ALIGN_CENTER, 0, 25);

    // 4. Detailed Weather Condition + Humidity Label
    weather_label = lv_label_create(lv_screen_active());
    lv_obj_set_style_text_color(weather_label, lv_color_hex(0x00D2D3), 0); // Soft teal color
    lv_obj_align_to(weather_label, temp_label, LV_ALIGN_OUT_BOTTOM_MID, 0, 5);
    
    display->Unlock();

    // Fire off Tasks
    xTaskCreate(clock_update_task, "clock_update_task", 4096, NULL, 5, NULL);
    xTaskCreate(weather_update_task, "weather_update_task", 4096, NULL, 4, NULL);

    // Connect to Internet
    wifi_init_sta();
    initialize_sntp();
}