// 小闹's name is listened for on the home's own server (/xiaonao/hear): the model for own words on the CoreS3 (MultiNet) heard
// AX's 小闹小闹 with 0.03 of 1. While the robot waits for its name the microphone's sound, 32 KB a second, goes to the home
// server, is kept there for 2.4 s in memory, and the answer comes the way every text does (/xiaonao/next).
#include "hal_xiaonao.h"
#include "xiaonao_secrets.h"
#include <esp_heap_caps.h>
#include <esp_http_client.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/idf_additions.h>
#include <freertos/stream_buffer.h>
#include <climits>

static const char* TAG = "XIAONAO-EAR";
static constexpr size_t kBlock = 3200;       // 0.1 s
static constexpr size_t kRoom  = 32000 * 2;  // 2 s: a slow moment of the Wi-Fi
static StreamBufferHandle_t sound = nullptr;
static volatile size_t dropped    = 0;

void xiaonao::hear(const int16_t* data, size_t samples)
{
    if (sound == nullptr) return;
    const size_t size = samples * sizeof(int16_t);
    // all or nothing: half a sample would turn everything after it into noise
    if (xStreamBufferSpacesAvailable(sound) < size) {
        dropped = dropped + size;
        return;
    }
    xStreamBufferSend(sound, data, size, 0);
}

static void ear_task(void*)
{
    static uint8_t* block = static_cast<uint8_t*>(heap_caps_malloc(kBlock, MALLOC_CAP_SPIRAM));
    esp_http_client_config_t cfg = {};
    cfg.url                      = XIAONAO_HEAR_URL;
    cfg.method                   = HTTP_METHOD_POST;
    cfg.timeout_ms               = 5000;
    esp_http_client_handle_t http = esp_http_client_init(&cfg);
    esp_http_client_set_header(http, "Content-Type", "application/octet-stream");
    int64_t since = esp_timer_get_time();
    size_t sent = 0;
    while (true) {
        // sound comes only once the robot waits for its name, and by then there is a network (before: lwIP stops the program)
        if (xStreamBufferIsEmpty(sound)) {
            vTaskDelay(pdMS_TO_TICKS(200));
            continue;
        }
        // one request without an end, as far as the protocol goes: 2 GB is 18 hours, then the next
        if (esp_http_client_open(http, INT_MAX) != ESP_OK) {
            ESP_LOGW(TAG, "no server");
            esp_http_client_close(http);
            vTaskDelay(pdMS_TO_TICKS(5000));
            xStreamBufferReset(sound);
            continue;
        }
        ESP_LOGI(TAG, "listening through the home server");
        while (true) {
            const size_t n = xStreamBufferReceive(sound, block, kBlock, pdMS_TO_TICKS(1000));
            bool ok        = true;
            for (size_t at = 0; ok && at < n;) {
                const int w = esp_http_client_write(http, reinterpret_cast<const char*>(block) + at, n - at);
                ok          = w > 0;
                at += ok ? w : 0;
            }
            if (!ok) break;
            sent += n;
            if (esp_timer_get_time() - since > 30 * 1000000) {
                ESP_LOGI(TAG, "30 s: %u KB sent, %u KB lost; RAM %u, least %u", (unsigned)(sent / 1024), (unsigned)(dropped / 1024),
                         (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL), (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL));
                since = esp_timer_get_time();
                sent    = 0;
                dropped = 0;
            }
        }
        ESP_LOGW(TAG, "connection lost");
        esp_http_client_close(http);
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}

void xiaonao::start_ear()
{
    sound = xStreamBufferCreateWithCaps(kRoom, kBlock, MALLOC_CAP_SPIRAM);
    if (sound == nullptr) return;
    xTaskCreatePinnedToCoreWithCaps(ear_task, "xiaonao_ear", 1024 * 5, nullptr, 3, nullptr, 0, MALLOC_CAP_SPIRAM);
}
