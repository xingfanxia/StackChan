// 小闹's face (AX 2026-12-23: 「整体很呆板」, 「没有说话的时候嘴巴一张一合」, 「待机有点无聊 … 呈现一些有用的信息」).
// The eyes follow whoever the camera sees, at once, while the head rests; the mouth opens with the sound that leaves the
// loudspeaker; while it waits, the face moves up and the time and the home's news (/xiaonao/next, "board") stand below it.
#include "hal_xiaonao.h"
#include "board/hal_bridge.h"
#include "hal.h"
#include <application.h>
#include <esp_heap_caps.h>
#include <esp_timer.h>
#include <lvgl.h>
#include <stackchan/stackchan.h>
#include <stackchan/avatar/avatar.h>
#include <atomic>
#include <algorithm>
#include <cmath>
#include <string>
#include <vector>

using namespace stackchan;

LV_FONT_DECLARE(XiaonaoClock60);

namespace {

constexpr int kSleepS = 300;  // nobody for this long: it sleeps, the screen dimmed

// written by other tasks, read by the face
std::atomic<float> seen_x{0}, seen_y{0};
std::atomic<int64_t> person_at{0}, cat_at{0}, sound_at{0};
std::atomic<int> loudness{0};

struct Card {
    std::string text;
    bool hot;
};
std::vector<Card> cards;  // under the display's lock, as is what follows
int64_t clock_base = -1;  // seconds of the day at start-up
const lv_font_t* text_font = nullptr;
bool cards_new = false;

int64_t now_us()
{
    return esp_timer_get_time();
}

int pick(int from, int to)
{
    return Random::getInstance().getInt(from, to);
}

class Face : public Modifier {
public:
    void _update(Modifiable& robot) override
    {
        if (!robot.hasAvatar()) return;
        auto& face          = robot.avatar();
        const int64_t now   = now_us();
        const auto state    = Application::GetInstance().GetDeviceState();
        const bool waiting  = state == kDeviceStateIdle;
        const bool talking  = state == kDeviceStateSpeaking || state == kDeviceStateNotifying;
        const int64_t last  = std::max(person_at.load(), waiting ? int64_t(0) : now);
        const bool company  = last != 0 && now - last < 1500000;
        const bool sounding = now - sound_at < 200000 && loudness > 0;

        if (company) {
            if (asleep_ || (away_since_ != 0 && now - away_since_ > 60 * 1000000LL && waiting)) greet(face, now);
            away_since_ = 0;
        } else if (away_since_ == 0) {
            away_since_ = now;
        }
        const bool sleepy = waiting && away_since_ != 0 && now - away_since_ > kSleepS * 1000000LL;
        if (sleepy != asleep_) sleep(face, sleepy);

        if (!waiting || asleep_) stop(face);
        if (act_ != Act::None && now > act_end_) stop(face);
        if (waiting && !asleep_ && act_ == Act::None && now > next_act_ && clock_base >= 0) begin(face, company, now);

        look(face, company, talking && !sounding, now);
        mouth(face, talking, sounding);
        board(face, waiting, now);
    }

private:
    enum class Act { None, Smile, Wink, Glance, Surprise, Wiggle, Yawn };
    Act act_ = Act::None;
    int64_t act_end_ = 0, next_act_ = 0, away_since_ = 0, next_wander_ = 0, cat_greeted_ = 0, card_at_ = 0;
    bool asleep_ = false, locked_ = false;
    int bright_ = 0;
    float x_ = 0, y_ = 0, lift_ = 0, mouth_ = 0;
    int wander_x_ = 0, wander_y_ = 0;
    int put_x_ = 999, put_y_ = 999, put_lift_ = -1, put_mouth_ = -1;
    lv_obj_t *time_ = nullptr, *news_ = nullptr;
    size_t card_ = 0;
    int minute_ = -1;

    // Blinking stays away from the eyes while a gesture has them. False if they are shut, or somebody else's.
    bool take(avatar::Avatar& face)
    {
        if (locked_) return true;
        if (face.isModifyLocked() || face.leftEye().getWeight() < 40) return false;
        face.setModifyLock(locked_ = true);
        return true;
    }

    void stop(avatar::Avatar& face)
    {
        if (act_ == Act::None) return;
        act_ = Act::None;
        face.setEmotion(avatar::Emotion::Neutral);
        for (auto* eye : {&face.leftEye(), &face.rightEye()}) {
            eye->setSize(0);
            eye->setWeight(100);
        }
        face.mouth().setRotation(0);
        if (locked_ && !asleep_) face.setModifyLock(locked_ = false);
    }

    void act(avatar::Avatar& face, Act what, int ms, int64_t now)
    {
        if (!take(face)) return;
        act_     = what;
        act_end_ = now + ms * 1000LL;
        next_act_ = act_end_ + pick(9000, 24000) * 1000LL;
        auto &left = face.leftEye(), &right = face.rightEye();
        switch (what) {
            case Act::Smile: face.setEmotion(avatar::Emotion::Happy); break;
            case Act::Wink: (pick(0, 1) ? left : right).setWeight(12); break;
            case Act::Surprise:
                left.setSize(70);
                right.setSize(70);
                break;
            case Act::Wiggle: face.mouth().setRotation(pick(0, 1) ? 70 : 3530); break;
            case Act::Yawn:
                left.setWeight(18);
                right.setWeight(18);
                break;
            default: break;
        }
    }

    void begin(avatar::Avatar& face, bool company, int64_t now)
    {
        if (now - cat_at < 1000000 && now - cat_greeted_ > 60 * 1000000LL) {
            cat_greeted_ = now;
            face.addDecorator(std::make_unique<avatar::HeartDecorator>(lv_screen_active(), 3000, 400));
            act(face, Act::Smile, 3000, now);
            return;
        }
        if (!company) return;
        const int64_t hour = (clock_base + now / 1000000) / 3600 % 24;
        const int n        = pick(0, 99);
        if (hour >= 1 && hour < 6 && n < 35) act(face, Act::Yawn, 1700, now);
        else if (n < 35) act(face, Act::Smile, 1300, now);
        else if (n < 55) act(face, Act::Wink, 320, now);
        else if (n < 80) act(face, Act::Glance, 1100, now);
        else act(face, Act::Wiggle, 900, now);
    }

    void greet(avatar::Avatar& face, int64_t now)
    {
        if (asleep_) sleep(face, false);
        act(face, Act::Surprise, 600, now);
        next_act_ = act_end_ + 200000;  // then a smile, most of the time
    }

    void sleep(avatar::Avatar& face, bool want)
    {
        if (want && !take(face)) return;
        asleep_ = want;
        if (want) {
            bright_ = hal_bridge::board_get_backlight_brightness();
            hal_bridge::board_set_backlight_brightness(std::min(bright_, 20), false);
            for (auto* eye : {&face.leftEye(), &face.rightEye()}) eye->setWeight(14);
        } else {
            hal_bridge::board_set_backlight_brightness(bright_, false);
            for (auto* eye : {&face.leftEye(), &face.rightEye()}) eye->setWeight(100);
            if (locked_) face.setModifyLock(locked_ = false);
        }
    }

    void look(avatar::Avatar& face, bool company, bool thinking, int64_t now)
    {
        float to_x = 0, to_y = 0;
        if (act_ == Act::Glance) {
            to_y = 95;  // at what is written below
        } else if (thinking) {
            to_x = 45;
            to_y = -80;
        } else if (now - std::max(person_at.load(), cat_at.load()) < 700000) {
            // the picture's right is the robot's right, the left of the screen
            to_x = -95 * std::clamp(seen_x.load() * 1.2f, -1.0f, 1.0f);
            to_y = 70 * std::clamp(seen_y.load(), -1.0f, 1.0f);
        } else if (!asleep_ && !company) {
            if (now > next_wander_) {
                next_wander_ = now + pick(1800, 5500) * 1000LL;
                wander_x_    = pick(0, 3) == 0 ? 0 : pick(-70, 70);
                wander_y_    = pick(-25, 25);
            }
            to_x = wander_x_;
            to_y = wander_y_;
        }
        x_ += (to_x - x_) * 0.35f;
        y_ += (to_y - y_) * 0.35f;
        const float breath = 5 * std::sin(now / 1e6f * (asleep_ ? 1.1f : 1.6f));
        const int px = std::lround(x_), py = std::lround(y_ + breath), lift = std::lround(lift_);
        // a redraw costs the talk's sound its time: only when it moved by a pixel or so
        if (std::abs(px - put_x_) < 3 && std::abs(py - put_y_) < 3 && lift == put_lift_) return;
        put_x_ = px, put_y_ = py, put_lift_ = lift;
        avatar::face_lift = lift;
        face.leftEye().setPosition({px, py});
        face.rightEye().setPosition({px, py});
        face.mouth().setPosition({px / 4, py / 3});
    }

    void mouth(avatar::Avatar& face, bool talking, bool sounding)
    {
        float to = 0;
        if (talking && sounding) to = std::clamp(26.0f * std::log2(std::max(loudness.load(), 1) / 220.0f), 0.0f, 90.0f);
        else if (act_ == Act::Yawn) to = 75;
        else if (act_ == Act::Surprise) to = 35;
        mouth_ += (to - mouth_) * (to > mouth_ ? 0.7f : 0.5f);
        const int w = mouth_ < 4 ? 0 : std::lround(mouth_ / 5) * 5;
        if (w != put_mouth_) face.mouth().setWeight(put_mouth_ = w);
    }

    void board(avatar::Avatar& face, bool waiting, int64_t now)
    {
        const bool show = waiting && clock_base >= 0 && text_font != nullptr;
        const float to  = show ? 46 : 0;
        lift_ = std::fabs(to - lift_) < 1 ? to : lift_ + (to - lift_) * 0.25f;
        if (time_ == nullptr) {
            if (!show) return;
            time_ = lv_label_create(lv_screen_active());
            lv_obj_set_style_text_font(time_, &XiaonaoClock60, 0);
            lv_obj_align(time_, LV_ALIGN_CENTER, 0, 42);
            news_ = lv_label_create(lv_screen_active());
            lv_obj_set_style_text_align(news_, LV_TEXT_ALIGN_CENTER, 0);
            lv_obj_set_width(news_, 312);
            lv_label_set_long_mode(news_, LV_LABEL_LONG_MODE_DOTS);
            lv_obj_align(news_, LV_ALIGN_CENTER, 0, 96);
            lv_obj_add_flag(time_, LV_OBJ_FLAG_HIDDEN);
            lv_obj_add_flag(news_, LV_OBJ_FLAG_HIDDEN);
        }
        const bool visible = show && lift_ > 40;
        if (lv_obj_has_flag(time_, LV_OBJ_FLAG_HIDDEN) == visible) {
            for (auto* o : {time_, news_}) visible ? lv_obj_remove_flag(o, LV_OBJ_FLAG_HIDDEN) : lv_obj_add_flag(o, LV_OBJ_FLAG_HIDDEN);
            minute_  = -1;
            card_at_ = 0;
        }
        if (!visible) return;
        const int minute = (clock_base + now / 1000000) / 60 % 1440;
        if (minute != minute_) {
            minute_ = minute;
            lv_label_set_text_fmt(time_, "%02d:%02d", minute / 60, minute % 60);
            lv_obj_set_style_text_color(time_, lv_color_hex(0xE8ECF2), 0);
        }
        if (!cards_new && now - card_at_ < 7000000) return;
        card_at_ = now;
        if (cards_new) card_ = 0;
        cards_new = false;
        lv_obj_set_style_text_font(news_, text_font, 0);
        if (cards.empty()) {
            lv_label_set_text(news_, "");
            return;
        }
        const auto& c = cards[card_++ % cards.size()];
        lv_label_set_text(news_, c.text.c_str());
        lv_obj_set_style_text_color(news_, lv_color_hex(c.hot ? 0xFFB020 : 0xB4BCC8), 0);
        if (c.hot && !asleep_ && act_ == Act::None) act(face, Act::Glance, 1100, now);
    }
};

}  // namespace

void xiaonao::saw(float x, float y, bool cat)
{
    seen_x = x;
    seen_y = y;
    (cat ? cat_at : person_at) = now_us();
}

void xiaonao::said(const int16_t* data, size_t samples)
{
    int64_t sum = 0;
    for (size_t i = 0; i < samples; i += 8) sum += std::abs(data[i]);
    loudness = samples ? sum * 8 / samples : 0;
    if (loudness > 60) sound_at = now_us();
}

void xiaonao::use_font(const void* font)
{
    text_font = static_cast<const lv_font_t*>(font);
}

void xiaonao::show(const cJSON* clock, const cJSON* board)
{
    LvglLockGuard lock;
    if (cJSON_IsNumber(clock)) clock_base = (static_cast<int64_t>(clock->valuedouble) - now_us() / 1000000 % 86400 + 2 * 86400) % 86400;
    if (!cJSON_IsArray(board)) return;
    std::vector<Card> now;
    const cJSON* card;
    cJSON_ArrayForEach(card, board)
    {
        const cJSON* text = cJSON_GetArrayItem(card, 0);
        if (cJSON_IsString(text)) now.push_back({text->valuestring, cJSON_IsTrue(cJSON_GetArrayItem(card, 1)) != 0});
    }
    const bool hot = !now.empty() && now[0].hot && (cards.empty() || cards[0].text != now[0].text);
    cards.swap(now);
    if (hot) cards_new = true;  // something waits for them: at once
}

void xiaonao::start_face()
{
    LvglLockGuard lock;
    GetStackChan().addModifier(std::make_unique<Face>());
}
