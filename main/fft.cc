#include <esp_log.h>
#include <esp_err.h>
#include <nvs_flash.h>
#include <esp_event.h> // <--- ADD THIS LINE HERE
#include <time.h>
#include <sys/time.h>
#include <string.h>
#include <math.h>
#include <vector>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

// Include the Xiaozhi hardware drivers
#include "board.h"
#include "display/display.h"
#include "audio_codec.h"
#include "lvgl.h"

#define TAG "fft_visualizer"

// --- FFT & Visualizer Configuration ---
#define FFT_SAMPLES 128     // Must be a power of 2
#define NUM_BARS 36         // 36 bars = 1 every 10 degrees
#define INNER_RADIUS 65     // Leave room for the clock in the middle!
#define MAX_OUTER_RADIUS 115 // Keep it inside the 240x240 screen

lv_obj_t *time_label;
LV_FONT_DECLARE(lv_font_montserrat_48);

// LVGL Line Objects and Point Arrays
lv_obj_t* spectrum_bars[NUM_BARS];
lv_point_precise_t bar_points[NUM_BARS][2];

// --- Custom, Lightweight FFT Algorithm ---
// Separates raw audio waveforms into frequency buckets (Bass to Treble)
void compute_fft(float *vReal, float *vImag, uint16_t samples) {
    uint16_t j = 0;
    for (uint16_t i = 0; i < (samples - 1); i++) {
        if (i < j) {
            float temp = vReal[j]; vReal[j] = vReal[i]; vReal[i] = temp;
            temp = vImag[j]; vImag[j] = vImag[i]; vImag[i] = temp;
        }
        uint16_t k = (samples >> 1);
        while (k <= j) { j -= k; k >>= 1; }
        j += k;
    }
    
    float c1 = -1.0, c2 = 0.0;
    uint16_t l2 = 1;
    for (uint8_t l = 0; l < log2(samples); l++) {
        uint16_t l1 = l2;
        l2 <<= 1;
        float u1 = 1.0, u2 = 0.0;
        for (j = 0; j < l1; j++) {
            for (uint16_t i = j; i < samples; i += l2) {
                uint16_t i1 = i + l1;
                float t1 = u1 * vReal[i1] - u2 * vImag[i1];
                float t2 = u1 * vImag[i1] + u2 * vReal[i1];
                vReal[i1] = vReal[i] - t1;
                vImag[i1] = vImag[i] - t2;
                vReal[i] += t1;
                vImag[i] += t2;
            }
            float z = u1 * c1 - u2 * c2;
            u2 = u1 * c2 + u2 * c1;
            u1 = z;
        }
        c2 = -sqrt((1.0 - c1) / 2.0);
        c1 = sqrt((1.0 + c1) / 2.0);
    }
}

// --- The Audio Sampling & Rendering Task ---
void spectrum_task(void *pvParameter) {
    AudioCodec* codec = Board::GetInstance().GetAudioCodec();
    if (codec) {
        codec->EnableInput(true); // Wake up the microphone!
        ESP_LOGI(TAG, "Microphone enabled for FFT");
    }

    std::vector<int16_t> audio_buffer(FFT_SAMPLES);
    float vReal[FFT_SAMPLES];
    float vImag[FFT_SAMPLES];
    float smoothed_magnitudes[NUM_BARS] = {0}; // For smooth bar animations

    Display* display = Board::GetInstance().GetDisplay();

    while(1) {
        if (codec && codec->InputData(audio_buffer)) {
            
            // 1. Apply a "Hann Window" to smooth the raw audio edges
            for (int i = 0; i < FFT_SAMPLES; i++) {
                float multiplier = 0.5 * (1.0 - cos(2.0 * M_PI * i / (FFT_SAMPLES - 1)));
                vReal[i] = audio_buffer[i] * multiplier;
                vImag[i] = 0;
            }

            // 2. Run the heavy math!
            compute_fft(vReal, vImag, FFT_SAMPLES);

            // 3. Bucket the frequencies into our 36 UI bars
            // We only use the first half of the FFT result (Nyquist limit)
            int bins_per_bar = (FFT_SAMPLES / 2) / NUM_BARS;
            if (bins_per_bar == 0) bins_per_bar = 1; 

            display->Lock();
            for (int i = 0; i < NUM_BARS; i++) {
                float sum = 0;
                for (int j = 0; j < bins_per_bar; j++) {
                    int index = i * bins_per_bar + j + 1; // Skip DC offset (index 0)
                    sum += sqrt(vReal[index] * vReal[index] + vImag[index] * vImag[index]);
                }
                float magnitude = sum / bins_per_bar;

                // Apply a simple low-pass filter for smooth animation (drop off slowly)
                smoothed_magnitudes[i] = (smoothed_magnitudes[i] * 0.6) + (magnitude * 0.4);

                // Scale the magnitude to physical screen pixels
                // (Divide by 5000 is a baseline sensitivity. Change this if it's too sensitive/not sensitive enough!)
                float length = smoothed_magnitudes[i] / 5000.0; 
                
                int outer_r = INNER_RADIUS + (int)length;
                if (outer_r > MAX_OUTER_RADIUS) outer_r = MAX_OUTER_RADIUS; // Cap it at screen edge

                // Calculate X/Y coordinates in a perfect circle
                float angle = (i * (360.0 / NUM_BARS)) * (M_PI / 180.0);
                
                bar_points[i][0].x = 120 + INNER_RADIUS * cos(angle); // Fixed inner point
                bar_points[i][0].y = 120 + INNER_RADIUS * sin(angle);
                bar_points[i][1].x = 120 + outer_r * cos(angle);      // Dynamic outer point
                bar_points[i][1].y = 120 + outer_r * sin(angle);

                lv_line_set_points(spectrum_bars[i], bar_points[i], 2);
            }
            display->Unlock();
        }
        
        // Yield to let the clock update (~30 frames per second)
        vTaskDelay(pdMS_TO_TICKS(30)); 
    }
}

// --- Background Clock Task ---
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
            if (time_label) lv_label_set_text(time_label, "...");
        } else {
            strftime(time_str, sizeof(time_str), "%H:%M", &timeinfo);
            if (time_label) lv_label_set_text(time_label, time_str);
        }
        display->Unlock();

        vTaskDelay(pdMS_TO_TICKS(1000)); 
    }
}

extern "C" void app_main(void)
{
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    nvs_flash_init();

    Board& board = Board::GetInstance();
    Display* display = board.GetDisplay();

    // Setup UI Layout
    display->Lock();
    lv_obj_clean(lv_screen_active());
    lv_obj_set_style_bg_color(lv_screen_active(), lv_color_hex(0x05050A), 0); // Pitch black background

    // Create the 36 circular visualizer lines
    for(int i = 0; i < NUM_BARS; i++) {
        spectrum_bars[i] = lv_line_create(lv_screen_active());
        
        // Style the lines: 4px wide with rounded edges
        lv_obj_set_style_line_width(spectrum_bars[i], 4, 0);
        lv_obj_set_style_line_rounded(spectrum_bars[i], true, 0);
        
        // Give the bass lines (lower index) a different color than the treble lines (higher index)
        if (i < NUM_BARS / 3) {
            lv_obj_set_style_line_color(spectrum_bars[i], lv_color_hex(0xFF3366), 0); // Neon Pink (Bass)
        } else if (i < (NUM_BARS / 3) * 2) {
            lv_obj_set_style_line_color(spectrum_bars[i], lv_color_hex(0x33CCFF), 0); // Cyan (Mids)
        } else {
            lv_obj_set_style_line_color(spectrum_bars[i], lv_color_hex(0x66FF66), 0); // Lime (Treble)
        }
    }

    // Keep the clock dead center, inside the visualizer ring
    time_label = lv_label_create(lv_screen_active());
    lv_obj_set_style_text_color(time_label, lv_color_hex(0xFFFFFF), 0); 
    lv_obj_set_style_text_font(time_label, &lv_font_montserrat_48, 0); 
    lv_obj_align(time_label, LV_ALIGN_CENTER, 0, 0);
    
    display->Unlock();

    // Start the heavy lifting tasks!
    xTaskCreate(clock_update_task, "clock", 4096, NULL, 4, NULL);
    // Pin the FFT task to Core 1 so it doesn't interrupt the Wi-Fi/System on Core 0
    xTaskCreatePinnedToCore(spectrum_task, "spectrum", 8192, NULL, 5, NULL, 1); 
}