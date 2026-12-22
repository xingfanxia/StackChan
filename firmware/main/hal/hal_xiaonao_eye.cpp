// 小闹 looks at whoever is in front of it. A small grey picture goes to the home's own server (/xiaonao/eye), which
// answers where the nearest person's head is and keeps nothing; the CoreS3 has no time left for that beside the wake word.
#include "hal_xiaonao.h"
#include "board/hal_bridge.h"
#include "board/stackchan_camera.h"
#include "hal.h"
#include "xiaonao_secrets.h"
#include <application.h>
#include <board.h>
#include <esp_heap_caps.h>
#include <esp_jpeg_enc.h>
#include <esp_http_client.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <esp_wifi.h>
#include <freertos/idf_additions.h>
#include <stackchan/stackchan.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

using namespace stackchan;

static const char* TAG = "XIAONAO-EYE";

static constexpr int kWidth = 320, kHeight = 240;
static constexpr int kSearchMs = 300, kFollowMs = 20;  // between pictures
static constexpr int64_t kKeepUs = 8 * 1000000;         // after the last face it stops looking around by itself this long
// tenths of a degree from the middle of the picture to its edge, less than the lens sees, so that it closes in instead of swinging
static constexpr int kMaxYaw = 1100;
static constexpr int kSearch[][2] = {{0, 250}, {-350, 250}, {-700, 250}, {-1050, 250}, {350, 250}, {700, 250}, {1050, 250}, {0, 500}};
static constexpr float kHalfYaw = 260, kHalfPitch = 180;
// Out of view: after this many pictures without the person it looks where they were going, this far and then further
static constexpr int kMisses = 3, kMissesStill = 12, kChaseStep = 380;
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
    bool body;    // no face to be seen: the head's place on the body
};

class Eye {
public:
    int pictures = 0, faces = 0, blind = 0, lost = 0, bytes = 0;
    int64_t spent = 0, seeing = 0;

    bool init()
    {
        // 77 KB of grey took 0.7 s over the Wi-Fi, a JPEG is 5 KB (2026-12-23)
        grey_ = static_cast<uint8_t*>(jpeg_calloc_align(kSize, 16));
        jpeg_ = static_cast<uint8_t*>(heap_caps_malloc(kMaxJpeg, MALLOC_CAP_SPIRAM));
        jpeg_enc_config_t how = DEFAULT_JPEG_ENC_CONFIG();
        how.src_type          = JPEG_PIXEL_FORMAT_GRAY;
        how.subsampling       = JPEG_SUBSAMPLE_GRAY;
        how.quality           = 60;
        if (jpeg_ == nullptr || jpeg_enc_open(&how, &encoder_) != JPEG_ERR_OK) return false;
        esp_http_client_config_t cfg = {};
        cfg.url                      = XIAONAO_EYE_URL;
        cfg.method                   = HTTP_METHOD_POST;
        cfg.timeout_ms               = 3000;
        cfg.keep_alive_enable        = true;
        http_                        = esp_http_client_init(&cfg);
        if (grey_ == nullptr || http_ == nullptr) return false;
        esp_http_client_set_header(http_, "Content-Type", "image/jpeg");
        return true;
    }

    // from: where the head was when the picture was taken
    bool look(Face& face, uitk::Vector2i& from)
    {
        const int64_t t = esp_timer_get_time();
        if (!take_grey(grey_)) {
            blind++;
            vTaskDelay(pdMS_TO_TICKS(2000));
            return false;
        }
        {   // while the head turns too: the picture is the one just finished, so the angle is where the head is now
            LvglLockGuard lock;
            from = GetStackChan().motion().getCurrentAngles();
        }
        int size = 0;
        if (jpeg_enc_process(encoder_, grey_, kSize, jpeg_, kMaxJpeg, &size) != JPEG_ERR_OK) {
            blind++;
            return false;
        }
        bytes += size;
        seeing += esp_timer_get_time() - t;
        char answer[48] = {};
        if (!send(size, answer, sizeof(answer) - 1)) {
            lost++;
            esp_http_client_close(http_);
            vTaskDelay(pdMS_TO_TICKS(2000));
            return false;
        }
        spent += esp_timer_get_time() - t;
        pictures++;
        if (sscanf(answer, "%f %f %f", &face.x, &face.y, &face.width) != 3) return false;
        faces++;
        face.body = strstr(answer, "body") != nullptr;
        return true;
    }

private:
    static constexpr int kSize = kWidth * kHeight, kMaxJpeg = 40 * 1024;
    uint8_t *grey_ = nullptr, *jpeg_ = nullptr;
    jpeg_enc_handle_t encoder_ = nullptr;
    esp_http_client_handle_t http_ = nullptr;

    bool send(int size, char* answer, int room)
    {
        if (esp_http_client_open(http_, size) != ESP_OK) return false;
        for (int sent = 0; sent < size;) {
            const int n = esp_http_client_write(http_, reinterpret_cast<const char*>(jpeg_) + sent, size - sent);
            if (n <= 0) return false;
            sent += n;
        }
        if (esp_http_client_fetch_headers(http_) < 0 || esp_http_client_get_status_code(http_) != 200) return false;
        esp_http_client_read_response(http_, answer, room);
        return true;
    }
};

// The Wi-Fi's own sleep: when idle the application asks for the deepest, and then the home server's answer, sent within 0.1 s,
// waited 0.7 s at the access point (tcpdump, 2026-12-23): one look a second. It is on USB power; keep the radio awake.
static void keep_wifi_awake()
{
    wifi_ps_type_t how;
    if (esp_wifi_get_ps(&how) == ESP_OK && how != WIFI_PS_NONE) esp_wifi_set_ps(WIFI_PS_NONE);
}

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

    int64_t seen = 0, since = esp_timer_get_time();
    bool locked = false, talking = false, chased = false;
    int misses = 0;
    float place = 0, speed = 0;  // where the person is (tenths of a degree, as the head's yaw) and how fast that changes, per second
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
        const int64_t at = esp_timer_get_time();
        const float where = from.x + face.x * kHalfYaw, passed = (at - seen) / 1e6f;
        speed  = seen != 0 && passed < 3 ? 0.5f * speed + 0.5f * (where - place) / std::max(passed, 0.1f) : 0;
        place  = where;
        seen   = at;
        misses = 0;
        chased = false;
        const float dx = std::fabs(face.x) > kNear ? face.x : 0, dy = std::fabs(face.y) > kNear * 1.5f ? face.y : 0;
        if (!hold(true) || (dx == 0 && dy == 0)) return;
        // somebody walking is further on by the time the head is there
        const float ahead = std::fabs(speed) > 60 && speed * dx > 0 ? std::clamp(speed * 0.4f, -200.0f, 200.0f) : 0;
        const int yaw     = std::clamp<int>(from.x + dx * kHalfYaw + ahead, -kMaxYaw, kMaxYaw);
        const int pitch = std::clamp<int>(from.y - dy * kHalfPitch, 0, 700);
        LvglLockGuard lock;
        motion.moveWithSpeed(yaw, pitch, 420 + std::fabs(dx) * 130);
        ESP_LOGI(TAG, "%s at %.2f %.2f (%.2f wide): head %d,%d -> %d,%d", face.body ? "body" : "face", face.x, face.y, face.width, (int)from.x, (int)from.y, yaw,
                 pitch);
    };

    auto look_at = [&](int yaw, int pitch, int fast = 250) {
        {
            LvglLockGuard lock;
            motion.moveWithSpeed(yaw, pitch, fast);  // a sweep at 250: the supply collapsed in one at 450 (2026-12-22, AXP2101 off source 0x20)
        }
        for (int i = 0; i < 20; i++) {
            vTaskDelay(pdMS_TO_TICKS(100));
            LvglLockGuard lock;
            if (!motion.isMoving()) break;
        }
        vTaskDelay(pdMS_TO_TICKS(150));
        return awake() && eye.look(face, from);
    };
    // The person has left the picture: after them, the way they were going; no way known (they sat still): a look to each side.
    auto chase = [&]() {
        chased = true;
        int start, pitch;
        {
            LvglLockGuard lock;
            start = motion.getCurrentAngles().x;
            pitch = motion.getCurrentAngles().y;
        }
        const float way = std::fabs(speed) > 60 ? speed : std::fabs(place - start) > 80 ? place - start : 0;
        const int side  = way < 0 ? -1 : 1;
        const int steps[] = {side * kChaseStep, way != 0 ? side * 2 * kChaseStep : -side * kChaseStep, way != 0 ? -side * kChaseStep : 0};
        for (const int step : steps) {
            const int yaw = std::clamp(start + step, -kMaxYaw, kMaxYaw);
            if (look_at(yaw, pitch, 380)) {
                ESP_LOGI(TAG, "lost at %d, going %d a second: found again at %d", (int)place, (int)speed, yaw);
                turn_to_face();
                return;
            }
        }
        ESP_LOGI(TAG, "lost at %d, going %d a second: not found", (int)place, (int)speed);
        look_at(std::clamp<int>(place, -kMaxYaw, kMaxYaw), pitch);  // where they were last: they may come back
    };

    while (true) {
        const int64_t now = esp_timer_get_time();
        keep_wifi_awake();
        if (now - since > 30 * 1000000) {
            ESP_LOGI(TAG, "30 s: %d pictures (%d ms each, the camera %d), %d with a face, %d KB; %d no picture, %d no answer; RAM %u",
                     eye.pictures, eye.pictures ? (int)(eye.spent / 1000 / eye.pictures) : 0,
                     eye.pictures ? (int)(eye.seeing / 1000 / eye.pictures) : 0, eye.faces, eye.pictures ? eye.bytes / 1024 / eye.pictures : 0, eye.blind, eye.lost,
                     (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
            eye.pictures = eye.faces = eye.bytes = eye.blind = eye.lost = 0;
            eye.spent = eye.seeing                                       = 0;
            since                                                        = now;
        }
        if (!awake()) {
            vTaskDelay(pdMS_TO_TICKS(500));
            continue;
        }
        const bool was_talking = talking;
        talking                = Application::GetInstance().GetDeviceState() != kDeviceStateIdle;
        const bool follow      = seen != 0 && now - seen < kKeepUs;
        if (!follow && talking && !was_talking && hold(true)) {
            // A talk begins with nobody in view: turn from side to side until somebody is. Only then: turning by itself
            // every two minutes looked aimless (AX 2026-12-22).
            for (const auto& at : kSearch) {
                if (look_at(at[0], at[1])) {
                    ESP_LOGI(TAG, "found somebody at %d,%d", (int)from.x, (int)from.y);
                    turn_to_face();
                    break;
                }
            }
            continue;
        }
        if (!follow) hold(false);
        vTaskDelay(pdMS_TO_TICKS(follow ? kFollowMs : kSearchMs));
        if (!awake()) continue;
        const int before = eye.pictures;
        if (eye.look(face, from)) {
            turn_to_face();
        } else if (follow && !chased && eye.pictures > before) {
            const bool going = std::fabs(speed) > 60 || std::fabs(place - from.x) > 80;
            if (++misses >= (going ? kMisses : kMissesStill) && hold(true)) chase();
        }
    }
}

void xiaonao::start_eye()
{
    xTaskCreatePinnedToCoreWithCaps(eye_task, "xiaonao_eye", 1024 * 6, nullptr, 1, nullptr, 0, MALLOC_CAP_SPIRAM);
}
