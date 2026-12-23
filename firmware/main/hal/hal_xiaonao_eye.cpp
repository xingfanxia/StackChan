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
static constexpr int kSearchMs = 300, kFollowMs = 10;  // between pictures
static constexpr int64_t kKeepUs = 8 * 1000000;         // after the last face it stops looking around by itself this long
static constexpr int kMaxYaw = 1100;
// AX 2026-12-23: 「它现在乱动头的频率太高了 而且…电机噪音巨吵 还是先没必要不乱动了吧」. The eyes on the screen still follow; the head turns
// only when it is told to (the tool set_head_angles). Everything below that turns it is kept for a quieter motor.
static constexpr bool kTurnsHead = false;
static constexpr int kSearch[][2] = {{0, 250}, {-350, 250}, {-700, 250}, {-1050, 250}, {350, 250}, {700, 250}, {1050, 250}, {0, 500}};
// tenths of a degree from the middle of the picture to its edge, about
static constexpr float kHalfYaw = 300, kHalfPitch = 200;
// The head rests while the person is in the picture. AX 2026-12-23, when it corrected itself after every look: 「我人微动就会一直
// 乱动 应该是我人完全出视野了才动」, 「不是连续地动 是脉冲式的一点点挪动」. It turns when their head has been at the picture's edge
// (kEdge of the way to it) for kAtEdge looks, or is gone past it; then once, in one even move, and looks again after it.
static constexpr float kEdge = 0.75f;
static constexpr int kAtEdge = 2, kMisses = 2, kMissesMiddle = 5, kChaseStep = 420;
// AX 2026-12-23: 「我稍微快一点离开他面前 他就跟不上」. Somebody on their way out (tenths of a degree a second) is turned to at once.
static constexpr float kLeaving = 220;
static constexpr int kGlide = 1150;  // tenths of a degree per second

// Y of a YUYV (or UYVY) frame
// The driver has one buffer, filled right after the last picture was taken from it: while pictures follow each other that one
// is new enough (0.1 s) and there is no wait for the next; after a pause or a move of the head it is old.
static int64_t taken = 0;

static bool take_grey(uint8_t* out)
{
    auto eye = hal_bridge::board_get_eye();
    if (eye == nullptr) return false;
    auto lock = eye->TryLockFrame();
    const bool old = esp_timer_get_time() - taken > 220000;
    if (!lock.owns_lock() || !eye->StreamCaptures(old ? 1 : 0)) return false;
    taken = esp_timer_get_time();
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
        const bool cat = strstr(answer, "cat") != nullptr;
        xiaonao::saw(face.x, face.y, cat);
        if (cat) return false;  // the eyes follow it, the head is for people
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
    int misses = 0, edge = 0;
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
    // One move from start to end; pictures taken on the way would only blur.
    auto glide = [&](int yaw, int pitch) {
        yaw   = std::clamp(yaw, -kMaxYaw, kMaxYaw);
        pitch = std::clamp(pitch, 0, 700);
        {
            LvglLockGuard lock;
            motion.glide(yaw, pitch, kGlide);
        }
        for (int i = 0; i < 100; i++) {
            vTaskDelay(pdMS_TO_TICKS(20));
            LvglLockGuard lock;
            if (!motion.isMoving()) break;
        }
        vTaskDelay(pdMS_TO_TICKS(40));
        taken = 0;
    };
    // Notes where the person is. center: turn to them wherever in the picture they are (just found), not only from its edge.
    auto see = [&](bool center) {
        const int64_t at  = esp_timer_get_time();
        const float where = from.x + face.x * kHalfYaw, passed = (at - seen) / 1e6f;
        speed  = seen != 0 && passed < 3 ? 0.5f * speed + 0.5f * (where - place) / std::max(passed, 0.1f) : 0;
        place  = where;
        seen   = at;
        misses = 0;
        chased = false;
        const bool out = std::fabs(face.x) > kEdge || std::fabs(face.y) > kEdge + 0.1f;
        edge           = out ? edge + 1 : 0;
        const bool leaving = std::fabs(speed) > kLeaving && speed * face.x > 0 && std::fabs(face.x) > 0.3f &&
                             std::fabs(face.x + speed * 0.4f / kHalfYaw) > 0.95f;
        if (!kTurnsHead || !hold(true) || !(center || leaving || edge >= kAtEdge)) return;
        edge = 0;
        // a head turned after somebody walking gets there when they are further on
        const float ahead = std::fabs(speed) > 150 && speed * face.x > 0 ? std::clamp(speed * 0.6f, -350.0f, 350.0f) : 0;
        const int yaw     = where + ahead;
        const int pitch   = std::fabs(face.y) > 0.35f ? from.y - face.y * kHalfPitch : from.y;
        ESP_LOGI(TAG, "%s at %.2f %.2f (%.2f wide), %d a second: head %d,%d -> %d,%d", face.body ? "body" : "face", face.x, face.y, face.width,
                 (int)speed, (int)from.x, (int)from.y, yaw, pitch);
        glide(yaw, pitch);
        speed = 0;  // the next look is compared across the head's own move: not a walk
    };

    auto look_at = [&](int yaw, int pitch) {
        glide(yaw, pitch);
        return awake() && eye.look(face, from);
    };
    // Gone past the picture's edge: after them that way, twice; then the head goes back to the middle.
    auto chase = [&](int side) {
        chased = true;
        uitk::Vector2i start;
        {
            LvglLockGuard lock;
            start = motion.getCurrentAngles();
        }
        for (const int step : {kChaseStep, 2 * kChaseStep}) {
            if (look_at(start.x + side * step, start.y)) {
                ESP_LOGI(TAG, "lost at %d, going %d a second: found again", (int)place, (int)speed);
                see(true);
                return;
            }
        }
        ESP_LOGI(TAG, "lost at %d, going %d a second: not found", (int)place, (int)speed);
        glide(0, 250);  // AX 2026-12-23: 「找不到人就回到居中」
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
        if (kTurnsHead && !follow && talking && !was_talking && hold(true)) {
            // A talk begins with nobody in view: turn from side to side until somebody is. Only then: turning by itself
            // every two minutes looked aimless (AX 2026-12-22).
            for (const auto& at : kSearch) {
                if (look_at(at[0], at[1])) {
                    ESP_LOGI(TAG, "found somebody at %d,%d", (int)from.x, (int)from.y);
                    see(true);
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
            see(false);
        } else if (kTurnsHead && follow && !chased && eye.pictures > before) {
            // which way: the side they were near or walking to. Last seen in the middle, hardly moving: more looks first, as
            // one may just have missed them; then the side they were a little on.
            const float off = place - from.x;
            const int sure  = std::fabs(off) > 0.45f * kHalfYaw ? (off < 0 ? -1 : 1) : std::fabs(speed) > 150 && speed * off > 0 ? (speed < 0 ? -1 : 1) : 0;
            if (++misses >= (sure ? kMisses : kMissesMiddle) && hold(true)) chase(sure ? sure : off < 0 ? -1 : 1);
        }
    }
}

void xiaonao::start_eye()
{
    xTaskCreatePinnedToCoreWithCaps(eye_task, "xiaonao_eye", 1024 * 6, nullptr, 1, nullptr, 0, MALLOC_CAP_SPIRAM);
}
