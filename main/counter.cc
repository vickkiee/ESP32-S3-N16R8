#include <esp_log.h>
#include <esp_err.h>
#include <nvs_flash.h>
#include <esp_event.h>
#include <math.h>
#include <vector>
#include <string.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/event_groups.h>
#include <esp_wifi.h>

// Include Xiaozhi hardware drivers
#include "board.h"
#include "display/display.h"
#include "audio_codec.h"
#include "lvgl.h"

#define TAG "touch_lesson"

// --- Wi-Fi Credentials (REQUIRED to pacify the AI framework!) ---
#define WIFI_SSID "DIGIFIBRA-DA55_EXT"
#define WIFI_PASS "PDX44GCDUJ"

static EventGroupHandle_t s_wifi_event_group;
#define WIFI_CONNECTED_BIT BIT0

LV_FONT_DECLARE(lv_font_montserrat_48);
lv_obj_t *count_label;
int click_count = 0; 

// --- Wi-Fi Event Handler ---
static void wifi_event_handler(void* arg, esp_event_base_t event_base, int32_t event_id, void* event_data) {
    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START) esp_wifi_connect();
    else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED) esp_wifi_connect();
    else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) xEventGroupSetBits(s_wifi_event_group, WIFI_CONNECTED_BIT);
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
    
    ESP_LOGI(TAG, "Waiting for Wi-Fi to stabilize system...");
    xEventGroupWaitBits(s_wifi_event_group, WIFI_CONNECTED_BIT, pdFALSE, pdFALSE, portMAX_DELAY);
    ESP_LOGI(TAG, "Wi-Fi Connected! System is now stable.");
}

// --- Output Function: Audio ---
void play_beep() {
    AudioCodec* codec = Board::GetInstance().GetAudioCodec();
    if (!codec) return;

    int sample_rate = codec->output_sample_rate(); 
    if (sample_rate == 0) sample_rate = 16000; 

    int duration_ms = 80; 
    int frequency = 1046;  
    int total_samples = (sample_rate * duration_ms) / 1000;
    
    std::vector<int16_t> audio_buffer(total_samples);

    for (int i = 0; i < total_samples; i++) {
        float t = (float)i / sample_rate;
        audio_buffer[i] = (int16_t)(sin(t * 2.0 * M_PI * frequency) * 15000.0);
    }

    codec->OutputData(audio_buffer);
}

// --- Processing Function: The Callback ---
static void btn_event_cb(lv_event_t * e) {
    lv_event_code_t code = lv_event_get_code(e);

    if(code == LV_EVENT_PRESSED) {
        ESP_LOGW(TAG, "Touch Registered!");
        
        click_count++;
        lv_label_set_text_fmt(count_label, "%d", click_count);
        play_beep();
    }
}

extern "C" void app_main(void)
{
    // 1. HARDWARE FIX: Wait 2 full seconds for 3.3V power rails to stabilize the touch screen
    vTaskDelay(pdMS_TO_TICKS(2000));

    // 2. SOFTWARE FIX: Mute the noisy AI framework logs so they don't spam the console
    esp_log_level_set("Application", ESP_LOG_NONE);
    esp_log_level_set("BackgroundTask", ESP_LOG_NONE);

    ESP_ERROR_CHECK(esp_event_loop_create_default());
    nvs_flash_init();

    // 3. Initialize the Board (This will now have enough power to ping the touch chip!)
    Board& board = Board::GetInstance();
    
    // 4. Pacify the AI framework by connecting to Wi-Fi
    wifi_init_sta();

    // 5. Turn on the speaker
    AudioCodec* codec = board.GetAudioCodec();
    if (codec) {
        codec->SetOutputVolume(80);
        codec->EnableOutput(true);
    }

    // 6. Build the UI
    Display* display = board.GetDisplay();
    display->Lock();
    lv_obj_clean(lv_screen_active());
    
    lv_obj_t * btn = lv_button_create(lv_screen_active());
    lv_obj_set_size(btn, 240, 240);
    lv_obj_align(btn, LV_ALIGN_CENTER, 0, 0);
    lv_obj_set_style_radius(btn, LV_RADIUS_CIRCLE, 0); 
    lv_obj_set_style_bg_color(btn, lv_color_hex(0x0077CC), 0); 

    count_label = lv_label_create(btn);
    lv_label_set_text(count_label, "0");
    lv_obj_set_style_text_font(count_label, &lv_font_montserrat_48, 0); 
    lv_obj_center(count_label);

    lv_obj_add_event_cb(btn, btn_event_cb, LV_EVENT_ALL, NULL);
    display->Unlock();

    // 7. DIAGNOSTIC: Check if the 2-second power delay worked
    lv_indev_t * indev = lv_indev_get_next(NULL);
    if (indev == NULL) {
        ESP_LOGE(TAG, "CRITICAL ERROR: Touch Driver MISSING.");
    } else {
        ESP_LOGI(TAG, "SUCCESS: Touch Driver is ALIVE.");
    }

    // Keep main_task safely alive!
    while (1) {
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}