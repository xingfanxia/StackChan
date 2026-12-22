// 小闹 looks at whoever is in front of it. A small grey picture goes to the home's own server (/xiaonao/eye), which
// answers where the nearest face is and keeps nothing; the CoreS3 has no time left for finding faces beside the wake word.
#include "hal_xiaonao.h"
#include "board/hal_bridge.h"
#include "board/stackchan_camera.h"
#include "hal.h"
#include "xiaonao_secrets.h"
#include <application.h>
#include <board.h>
#include <esp_heap_caps.h>
#include <esp_http_client.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/idf_additions.h>
#include <stackchan/stackchan.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

using namespace stackchan;

static const char* TAG = "XIAONAO-EYE";

static constexpr int kWidth = 320, kHeight = 240;
static constexpr int kSearchMs = 700, kFollowMs = 250;  // between pictures
static constexpr int64_t kKeepUs = 8 * 1000000;         // after the last face it stops looking around by itself this long
// tenths of a degree from the middle of the picture to its edge, less than the lens sees, so that it closes in instead of swinging
static constexpr int kMaxYaw = 1100;
static constexpr int64_t kSearchEveryUs = 120 * 1000000LL;  // with nobody in view
static constexpr int kSearch[][2] = {{0, 250}, {-350, 250}, {-700, 250}, {-1050, 250}, {350, 250}, {700, 250}, {1050, 250}, {0, 500}};
static constexpr float kHalfYaw = 240, kHalfPitch = 180;
static constexpr float kNear = 0.14f;  // closer to the middle than this: looking at them already

// Y of a YUYV (or UYVY) frame
static bool take_grey(uint8_t* out)
{
    auto eye = hal_bridge::board_get_eye();
    if (eye == nullptr) return false;
    auto lock = eye->TryLockFrame();
    // the driver has one buffer, filled right after the last picture: the first is old
    if (!lock.owns_lock() || !eye->StreamCaptures(1)) return false;
    if (eye->GetFrameWidth() != kWidth || eye->GetFrameHeight() != kHeight || eye->GetFrameSize() < kWidth * kHeight * 2) {
        return false;
    }
    const uint8_t* in = eye->GetFrameData() + (eye->GetFrameFormat() == V4L2_PIX_FMT_UYVY ? 1 : 0);
    for (int i = 0; i < kWidth * kHeight; i++) out[i] = in[i * 2];
    return true;
}

struct Face {
    float x, y;   // its middle, -1 to 1 from the picture's middle: right and down
    float width;  // of the picture's, 0 to 1
};

class Eye {
public:
    int pictures = 0, faces = 0, moving = 0, blind = 0, lost = 0;
    int64_t spent = 0;

    bool init()
    {
        grey_                        = static_cast<uint8_t*>(heap_caps_malloc(kSize, MALLOC_CAP_SPIRAM));
        esp_http_client_config_t cfg = {};
        cfg.url                      = XIAONAO_EYE_URL;
        cfg.method                   = HTTP_METHOD_POST;
        cfg.timeout_ms               = 3000;
        cfg.keep_alive_enable        = true;
        http_                        = esp_http_client_init(&cfg);
        if (grey_ == nullptr || http_ == nullptr) return false;
        esp_http_client_set_header(http_, "Content-Type", "application/octet-stream");
        return true;
    }

    // from: where the head was when the picture was taken
    bool look(Face& face, uitk::Vector2i& from)
    {
        {
            LvglLockGuard lock;
            auto& motion = GetStackChan().motion();
            if (motion.isMoving()) {  // a blurred picture, and an angle that is not true any more
                moving++;
                return false;
            }
            from = motion.getCurrentAngles();
        }
        const int64_t t = esp_timer_get_time();
        if (!take_grey(grey_)) {
            blind++;
            vTaskDelay(pdMS_TO_TICKS(2000));
            return false;
        }
        char answer[48] = {};
        if (!send(answer, sizeof(answer) - 1)) {
            lost++;
            esp_http_client_close(http_);
            vTaskDelay(pdMS_TO_TICKS(2000));
            return false;
        }
        spent += esp_timer_get_time() - t;
        pictures++;
        if (sscanf(answer, "%f %f %f", &face.x, &face.y, &face.width) != 3) return false;
        faces++;
        return true;
    }

private:
    static constexpr int kSize      = kWidth * kHeight;
    uint8_t* grey_                  = nullptr;
    esp_http_client_handle_t http_ = nullptr;

    bool send(char* answer, int room)
    {
        if (esp_http_client_open(http_, kSize) != ESP_OK) return false;
        for (int sent = 0; sent < kSize;) {
            const int n = esp_http_client_write(http_, reinterpret_cast<const char*>(grey_) + sent, std::min(kSize - sent, 8192));
            if (n <= 0) return false;
            sent += n;
        }
        if (esp_http_client_fetch_headers(http_) < 0 || esp_http_client_get_status_code(http_) != 200) return false;
        esp_http_client_read_response(http_, answer, room);
        return true;
    }
};

static bool awake()
{
    const auto state = Application::GetInstance().GetDeviceState();
    return state == kDeviceStateIdle || state == kDeviceStateListening || state == kDeviceStateSpeaking;
}

static void eye_task(void*)
{
    auto& motion = GetStackChan().motion();
    vTaskDelay(pdMS_TO_TICKS(10000));
    while (Application::GetInstance().GetDeviceState() != kDeviceStateIdle) vTaskDelay(pdMS_TO_TICKS(1000));
    vTaskDelay(pdMS_TO_TICKS(3000));  // the wake word's model loads when it first turns idle
    esp_log_level_set("EspVideo", ESP_LOG_ERROR);  // it warns once a picture
    static Eye eye;
    if (hal_bridge::board_get_eye() == nullptr || !eye.init()) {
        ESP_LOGE(TAG, "no camera");
        vTaskDelete(nullptr);
    }
    ESP_LOGI(TAG, "camera on, internal RAM free %u, least %u", (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL));

    int64_t seen = 0, searched = 0, since = esp_timer_get_time();
    bool locked = false, talking = false;
    Face face;
    uitk::Vector2i from;
    // holds the head: the idle motion stays off it (not while another gesture has it, a shake's)
    auto hold = [&](bool want) {
        LvglLockGuard lock;
        if (want && !locked && !motion.isModifyLocked()) motion.setModifyLock(locked = true);
        if (!want && locked) motion.setModifyLock(locked = false);
        return locked;
    };
    auto turn_to_face = [&]() {
        seen           = esp_timer_get_time();
        const float dx = std::fabs(face.x) > kNear ? face.x : 0, dy = std::fabs(face.y) > kNear * 1.5f ? face.y : 0;
        if (!hold(true) || (dx == 0 && dy == 0)) return;
        const int yaw   = std::clamp<int>(from.x + dx * kHalfYaw, -kMaxYaw, kMaxYaw);
        const int pitch = std::clamp<int>(from.y - dy * kHalfPitch, 0, 700);
        LvglLockGuard lock;
        motion.moveWithSpeed(yaw, pitch, 220 + std::fabs(dx) * 200);
        ESP_LOGI(TAG, "face at %.2f %.2f (%.2f wide): head %d,%d -> %d,%d", face.x, face.y, face.width, (int)from.x, (int)from.y, yaw,
                 pitch);
    };

    while (true) {
        const int64_t now = esp_timer_get_time();
        if (now - since > 30 * 1000000) {
            ESP_LOGI(TAG, "30 s: %d pictures (%d ms each), %d with a face; %d times moving, %d no picture, %d no answer; RAM %u",
                     eye.pictures, eye.pictures ? (int)(eye.spent / 1000 / eye.pictures) : 0, eye.faces, eye.moving, eye.blind, eye.lost,
                     (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
            eye.pictures = eye.faces = eye.moving = eye.blind = eye.lost = 0;
            eye.spent                                                    = 0;
            since                                                        = now;
        }
        if (!awake()) {
            vTaskDelay(pdMS_TO_TICKS(500));
            continue;
        }
        const bool was_talking = talking;
        talking                = Application::GetInstance().GetDeviceState() != kDeviceStateIdle;
        const bool follow      = seen != 0 && now - seen < kKeepUs;
        if (!follow && ((talking && !was_talking) || now - searched > kSearchEveryUs) && hold(true)) {
            // Nobody in view: turn from side to side until somebody is. At once when a talk begins.
            for (const auto& at : kSearch) {
                {
                    LvglLockGuard lock;
                    motion.moveWithSpeed(at[0], at[1], 450);
                }
                for (int i = 0; i < 20; i++) {
                    vTaskDelay(pdMS_TO_TICKS(100));
                    LvglLockGuard lock;
                    if (!motion.isMoving()) break;
                }
                vTaskDelay(pdMS_TO_TICKS(150));
                if (awake() && eye.look(face, from)) {
                    ESP_LOGI(TAG, "found somebody at %d,%d", (int)from.x, (int)from.y);
                    turn_to_face();
                    break;
                }
            }
            searched = esp_timer_get_time();
            continue;
        }
        if (!follow) hold(false);
        vTaskDelay(pdMS_TO_TICKS(follow ? kFollowMs : kSearchMs));
        if (awake() && eye.look(face, from)) turn_to_face();
    }
}

void xiaonao::start_eye()
{
    xTaskCreatePinnedToCoreWithCaps(eye_task, "xiaonao_eye", 1024 * 6, nullptr, 1, nullptr, 0, MALLOC_CAP_SPIRAM);
}
