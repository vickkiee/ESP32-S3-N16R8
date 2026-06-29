#include <esp_log.h>
#include <esp_err.h>
#include <nvs_flash.h>
#include <esp_event.h>
#include <time.h>
#include <sys/time.h>
#include <string.h>
#include <vector>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/ringbuf.h>
#include <esp_wifi.h>
#include <esp_sntp.h>
#include <esp_http_client.h>

#define MINIMP3_IMPLEMENTATION
#include "minimp3.h"

// Include Xiaozhi hardware drivers
#include "board.h"
#include "display/display.h"
#include "audio_codec.h"
#include "lvgl.h"

#define TAG "internet_radio"

// --- Configuration ---
#define WIFI_SSID "DIGIFIBRA-DA55_EXT"
#define WIFI_PASS "PDX44GCDUJ"

#define ALARM_HOUR 17
#define ALARM_MINUTE 47

// A highly reliable, pure HTTP stream that won't force HTTPS redirects
#define RADIO_STREAM_URL "http://stream.srg-ssr.ch/m/rsj/mp3_128"

#define RING_BUFFER_SIZE (32 * 1024) 
RingbufHandle_t mp3_ring_buf = NULL;
bool radio_playing = false;

static EventGroupHandle_t s_wifi_event_group;
#define WIFI_CONNECTED_BIT BIT0

lv_obj_t *time_label;
lv_obj_t *status_label;
LV_FONT_DECLARE(lv_font_montserrat_48);

// --- 1. HTTP Client Event Handler ---
esp_err_t http_stream_event_handler(esp_http_client_event_t *evt) {
    if (evt->event_id == HTTP_EVENT_ON_DATA) {
        if (mp3_ring_buf != NULL) {
            xRingbufferSend(mp3_ring_buf, evt->data, evt->data_len, pdMS_TO_TICKS(500));
        }
    }
    return ESP_OK;
}

// --- 2. The Downloader Task ---
void http_stream_task(void *pvParameter) {
    while (1) {
        if (radio_playing) {
            ESP_LOGI(TAG, "Connecting to Radio Stream...");
            esp_http_client_config_t config = {};
            config.url = RADIO_STREAM_URL;
            config.event_handler = http_stream_event_handler;
            config.buffer_size = 2048;
            config.timeout_ms = 10000; // Give it more time to connect

            esp_http_client_handle_t client = esp_http_client_init(&config);
            esp_err_t err = esp_http_client_perform(client); 

            if (err != ESP_OK) {
                ESP_LOGE(TAG, "HTTP Stream dropped, reconnecting in 3 seconds...");
                vTaskDelay(pdMS_TO_TICKS(3000)); // Don't aggressively loop on failure!
            }
            esp_http_client_cleanup(client);
        } else {
            vTaskDelay(pdMS_TO_TICKS(1000));
        }
    }
}

// --- 3. The Decoder Task ---
void mp3_decoder_task(void *pvParameter) {
    
    // SAFELY allocate massive objects on the Heap
    mp3dec_t* minimp3 = (mp3dec_t*)malloc(sizeof(mp3dec_t));
    uint8_t* mp3_buf = (uint8_t*)malloc(8192); 
    short* pcm_buf = (short*)malloc(MINIMP3_MAX_SAMPLES_PER_FRAME * sizeof(short));

    if (!minimp3 || !mp3_buf || !pcm_buf) {
        ESP_LOGE(TAG, "CRITICAL: Out of memory for MP3 Decoder!");
        vTaskDelete(NULL); 
    }

    mp3dec_init(minimp3);
    mp3dec_frame_info_t info;
    int mp3_buf_len = 0;

    AudioCodec* codec = Board::GetInstance().GetAudioCodec();

    while (1) {
        if (radio_playing && codec && mp3_ring_buf) {
            
            size_t bytes_needed = 8192 - mp3_buf_len;
            if (bytes_needed > 0) {
                size_t item_size = 0;
                uint8_t* data = (uint8_t*)xRingbufferReceiveUpTo(mp3_ring_buf, &item_size, pdMS_TO_TICKS(10), bytes_needed);
                if (data) {
                    memcpy(mp3_buf + mp3_buf_len, data, item_size);
                    mp3_buf_len += item_size;
                    vRingbufferReturnItem(mp3_ring_buf, data);
                }
            }

            // Only attempt decode if we have data
            if (mp3_buf_len > 0) {
                int samples = mp3dec_decode_frame(minimp3, mp3_buf, mp3_buf_len, pcm_buf, &info);
                
                if (samples > 0) {
                    std::vector<int16_t> pcm_vector(pcm_buf, pcm_buf + (samples * info.channels));
                    codec->OutputData(pcm_vector);

                    memmove(mp3_buf, mp3_buf + info.frame_bytes, mp3_buf_len - info.frame_bytes);
                    mp3_buf_len -= info.frame_bytes;
                } else {
                    vTaskDelay(pdMS_TO_TICKS(10)); // Awaiting more data
                }
            } else {
                vTaskDelay(pdMS_TO_TICKS(10)); 
            }
        } else {
            vTaskDelay(pdMS_TO_TICKS(100)); // Idle
        }
    }
}

// --- 4. System Initialization & Alarm Logic ---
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
    xEventGroupWaitBits(s_wifi_event_group, WIFI_CONNECTED_BIT, pdFALSE, pdFALSE, portMAX_DELAY);
}

void clock_update_task(void *pvParameter) {
    time_t now;
    struct tm timeinfo;
    char time_str[16];
    Display* display = Board::GetInstance().GetDisplay();

    while (1) {
        time(&now);
        localtime_r(&now, &timeinfo);
        
        display->Lock();
        if (timeinfo.tm_year < (2024 - 1900)) {
            lv_label_set_text(time_label, "Syncing...");
        } else {
            strftime(time_str, sizeof(time_str), "%H:%M", &timeinfo);
            lv_label_set_text(time_label, time_str);
        }
        display->Unlock();

        // Trigger Alarm 
        if (timeinfo.tm_year > 100 && timeinfo.tm_hour == ALARM_HOUR && timeinfo.tm_min == ALARM_MINUTE && !radio_playing) {
            ESP_LOGW(TAG, "ALARM TRIGGERED - Starting Radio!");
            
            display->Lock();
            lv_obj_set_style_text_color(status_label, lv_color_hex(0x00FF00), 0);
            lv_label_set_text(status_label, "RADIO PLAYING");
            display->Unlock();

            AudioCodec* codec = Board::GetInstance().GetAudioCodec();
            if (codec) {
                codec->SetOutputVolume(90);
                codec->EnableOutput(true);
            }
            radio_playing = true; 
        }

        vTaskDelay(pdMS_TO_TICKS(1000)); 
    }
}

extern "C" void app_main(void)
{
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    nvs_flash_init();

    Board& board = Board::GetInstance();
    Display* display = board.GetDisplay();

    // Safely create the Ring Buffer
    mp3_ring_buf = xRingbufferCreate(RING_BUFFER_SIZE, RINGBUF_TYPE_BYTEBUF);
    if (mp3_ring_buf == NULL) {
        ESP_LOGE(TAG, "Failed to create MP3 ring buffer! Audio will not play.");
    }

    display->Lock();
    lv_obj_clean(lv_screen_active());
    lv_obj_set_style_bg_color(lv_screen_active(), lv_color_hex(0x111111), 0); 

    status_label = lv_label_create(lv_screen_active());
    lv_label_set_text(status_label, "ALARM SET");
    lv_obj_set_style_text_color(status_label, lv_color_hex(0x888888), 0); 
    lv_obj_align(status_label, LV_ALIGN_TOP_MID, 0, 30);

    time_label = lv_label_create(lv_screen_active());
    lv_obj_set_style_text_color(time_label, lv_color_hex(0xFFFFFF), 0); 
    lv_obj_set_style_text_font(time_label, &lv_font_montserrat_48, 0); 
    lv_obj_align(time_label, LV_ALIGN_CENTER, 0, 0);
    display->Unlock();

    wifi_init_sta();
    esp_sntp_setoperatingmode(SNTP_OPMODE_POLL);
    esp_sntp_setservername(0, "pool.ntp.org");
    esp_sntp_init();
    setenv("TZ", "CET-1CEST,M3.5.0,M10.5.0/3", 1);
    tzset();

    // MASSIVELY increased Stack Sizes to prevent MMU panics!
    xTaskCreate(clock_update_task, "clock", 4096, NULL, 4, NULL);
    xTaskCreatePinnedToCore(http_stream_task, "http_stream", 24576, NULL, 5, NULL, 0); // Core 0
    xTaskCreatePinnedToCore(mp3_decoder_task, "mp3_decode", 32768, NULL, 6, NULL, 1);  // Core 1
}