// 小闹's face (AX 2026-12-23: 「整体很呆板」, 「没有说话的时候嘴巴一张一合」, 「待机有点无聊 … 呈现一些有用的信息」).
// The eyes follow whoever the camera sees, at once, while the head rests; the mouth opens with the sound that leaves the
// loudspeaker; while it waits, the face moves up and the time and the home's news (/xiaonao/next, "board") stand below it.
// Fingers (AX, the same evening: 「点按 长按 左右划 上下划 让我去看不同的 information」): sideways through the pages the server wrote
// ("pages"), up and down through a page's rows or the news, a tap to talk (on a page: back), a long press to hear it read.
#include "hal_xiaonao.h"
#include "xiaonao_secrets.h"  // XIAONAO_NEXT_URL
#include "board/hal_bridge.h"
#include "hal.h"
#include <application.h>
#include <board.h>
#include <esp_heap_caps.h>
#include <esp_http_client.h>
#include <esp_timer.h>
#include <freertos/idf_additions.h>
#include <lvgl.h>
#include <stackchan/stackchan.h>
#include <stackchan/avatar/avatar.h>
#include <atomic>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <string>
#include <vector>

using namespace stackchan;

LV_FONT_DECLARE(XiaonaoClock40);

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

struct Row {
    const char *left, *right;  // into pages_text
    char mark;                 // 'T' the title of a page, '!' wants something of them, 0
};
std::string pages_text;
std::vector<Row> rows;  // all pages, one after another
constexpr int kRows = 6;  // on the screen at once
std::atomic<bool> reading{false};
std::atomic<bool> told_to_sleep{false};  // by voice; until it is touched

int64_t now_us()
{
    return esp_timer_get_time();
}

int pick(int from, int to)
{
    return Random::getInstance().getInt(from, to);
}

// Asks the server to say a page, from row `top`; it comes back as an announcement. Page -1: it was touched, awake again.
void read_page(int what)
{
    std::string url = XIAONAO_NEXT_URL;
    url.replace(url.find("/next"), 5, "/read");
    url += "&page=" + std::to_string(what < 0 ? -1 : what / 100) + "&top=" + std::to_string(what < 0 ? 0 : what % 100);
    auto http = Board::GetInstance().GetNetwork()->CreateHttp(4);
    http->SetTimeout(5000);
    if (http->Open("GET", url)) http->ReadAll();
    http->Close();
}

void read_task(void* what)
{
    read_page(static_cast<int>(reinterpret_cast<intptr_t>(what)));  // what it holds is freed: nothing after the delete runs
    reading = false;
    vTaskDeleteWithCaps(nullptr);
}

void ask_server(int what)
{
    if (reading.exchange(true)) return;
    if (xTaskCreatePinnedToCoreWithCaps(read_task, "xiaonao-read", 1024 * 6, reinterpret_cast<void*>(static_cast<intptr_t>(what)), 2, nullptr,
                                        0, MALLOC_CAP_SPIRAM) != pdPASS) reading = false;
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
            if (!told_to_sleep && (asleep_ || (away_since_ != 0 && now - away_since_ > 60 * 1000000LL && waiting))) greet(face, now);
            away_since_ = 0;
        } else if (away_since_ == 0) {
            away_since_ = now;
        }
        // a page stays while it is being read out
        if (now - read_at_ > 60 * 1000000LL ? (!waiting || (page_ != 0 && now - touched_ > 30 * 1000000LL)) : state == kDeviceStateListening) turn_to(0);
        const bool sleepy = told_to_sleep ? waiting && page_ == 0 : waiting && now - touched_ > 60 * 1000000LL && away_since_ != 0 && now - away_since_ > kSleepS * 1000000LL;
        if (sleepy != asleep_) sleep(face, sleepy);

        if (!waiting || asleep_) stop(face);
        if (act_ != Act::None && now > act_end_) stop(face);
        if (waiting && !asleep_ && page_ == 0 && act_ == Act::None && now > next_act_ && clock_base >= 0) begin(face, company, now);

        if (page_ == 0) look(face, company, talking && !sounding, now);
        mouth(face, talking, sounding);
        board(face, waiting, now);
    }

private:
    enum class Act { None, Smile, Wink, Glance, Surprise, Wiggle, Yawn };
    Act act_ = Act::None;
    int64_t act_end_ = 0, next_act_ = 0, away_since_ = 0, next_wander_ = 0, cat_greeted_ = 0, card_at_ = 0;
    bool asleep_ = false, locked_ = false;
    int bright_ = 0;
    float x_ = 0, y_ = 0, mouth_ = 0;
    int wander_x_ = 0, wander_y_ = 0;
    int put_x_ = 999, put_y_ = 999, put_mouth_ = -1;
    lv_obj_t *time_ = nullptr, *news_ = nullptr;
    size_t card_ = 0;
    int minute_ = -1;
    lv_obj_t* glass_ = nullptr;  // over everything: takes the fingers, and is the paper of a page
    int page_ = 0, top_ = 0;     // 0: the face; the first row shown
    int64_t touched_ = 0, talked_ = 0, read_at_ = -100 * 1000000LL;

    static int first_row(int page)  // of the page after its title; rows.size() + 1 if there is no such page
    {
        for (size_t i = 0; i < rows.size(); i++) {
            if (rows[i].mark == 'T' && --page == 0) return i + 1;
        }
        return rows.size() + 1;
    }
    static int row_count(int page)
    {
        const int first = first_row(page);
        int n           = 0;
        while (first + n < static_cast<int>(rows.size()) && rows[first + n].mark != 'T') n++;
        return n;
    }
    static int page_count()
    {
        return std::count_if(rows.begin(), rows.end(), [](const Row& r) { return r.mark == 'T'; });
    }

    void turn_to(int page)
    {
        if (page == page_ || glass_ == nullptr) return;
        page_ = page;
        top_  = 0;
        lv_obj_set_style_bg_opa(glass_, page ? LV_OPA_COVER : LV_OPA_TRANSP, 0);
        lv_obj_invalidate(glass_);
    }

    void talk(int64_t now)  // begins it, or ends it
    {
        if (now - talked_ < 2000000 || !hal_bridge::is_xiaozhi_ready()) return;
        talked_ = now;
        hal_bridge::toggle_xiaozhi_chat_state();
    }

    void touched(lv_event_code_t what)
    {
        const int64_t now = now_us();
        touched_          = now;
        if (asleep_) {  // the first touch only wakes it
            if (told_to_sleep.exchange(false)) ask_server(-1);
            lv_indev_wait_release(lv_indev_active());
            return;
        }
        const bool waiting = Application::GetInstance().GetDeviceState() == kDeviceStateIdle;
        if (what == LV_EVENT_SHORT_CLICKED) {
            if (waiting) return turn_to((page_ + 1) % (page_count() + 1));
            talk(now);  // ends it
        } else if (!waiting) {
            return;
        } else if (what == LV_EVENT_LONG_PRESSED) {
            if (page_ == 0) return talk(now);
            read_at_ = now;
            ask_server(page_ * 100 + top_);
        } else if (what == LV_EVENT_GESTURE) {
            const auto way = lv_indev_get_gesture_dir(lv_indev_active());
            lv_indev_wait_release(lv_indev_active());  // not a tap as well
            const int pages = page_count() + 1;
            if (way == LV_DIR_LEFT) turn_to((page_ + 1) % pages);
            else if (way == LV_DIR_RIGHT) turn_to((page_ + pages - 1) % pages);
            else if (page_ == 0 && !cards.empty()) {
                if (way == LV_DIR_BOTTOM) card_ += cards.size() * 2 - 2;  // card_ is the one after what is shown
                card_ %= cards.size();
                card_at_ = 0;
            } else if (page_ != 0) {
                const int to = top_ + (way == LV_DIR_TOP ? kRows : -kRows);
                if (to >= 0 && to < row_count(page_)) {
                    top_ = to;
                    lv_obj_invalidate(glass_);
                }
            }
        }
    }

    void draw(lv_layer_t* layer)
    {
        if (page_ == 0 || text_font == nullptr) return;
        const int first = first_row(page_), count = row_count(page_);
        if (first > static_cast<int>(rows.size())) return;
        lv_draw_label_dsc_t word;
        lv_draw_label_dsc_init(&word);
        word.font        = text_font;
        word.flag        = LV_TEXT_FLAG_EXPAND;  // one line; the server keeps left and right apart (board.py as_text)
        const auto write = [&](const char* text, int x1, int x2, int y, uint32_t color, lv_text_align_t align) {
            word.text  = text;
            word.color = lv_color_hex(color);
            if (align == LV_TEXT_ALIGN_RIGHT) {
                lv_point_t size;
                lv_text_get_size(&size, text, text_font, 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_EXPAND);
                x1 = x2 - size.x;
            }
            word.align = LV_TEXT_ALIGN_LEFT;
            const lv_area_t at{x1, y, x2, y + 27};
            lv_draw_label(layer, &word, &at);
        };
        write(rows[first - 1].left, 14, 200, 8, 0x7FB2FF, LV_TEXT_ALIGN_LEFT);
        write(rows[first - 1].right, 200, 306, 8, 0x7C8698, LV_TEXT_ALIGN_RIGHT);
        for (int i = 0; i < kRows && top_ + i < count; i++) {
            const auto& r = rows[first + top_ + i];
            const int y   = 42 + i * 30;
            const bool hot = r.mark == '!';
            write(r.left, 14, 306, y, hot ? 0xFFB020 : 0xA8B1BF, LV_TEXT_ALIGN_LEFT);
            write(r.right, 120, 306, y, hot ? 0xFFB020 : 0xF2F4F8, LV_TEXT_ALIGN_RIGHT);
        }
        lv_draw_rect_dsc_t dot;
        lv_draw_rect_dsc_init(&dot);
        dot.radius      = 3;
        const int pages = page_count() + 1;
        for (int i = 0; i < pages; i++) {  // which page
            dot.bg_color = lv_color_hex(i == page_ ? 0xF2F4F8 : 0x4A5262);
            const int x  = 160 - pages * 7 + i * 14 + 4;
            const lv_area_t at{x, 228, x + 5, 233};
            lv_draw_rect(layer, &dot, &at);
        }
        for (int i = 0; count > kRows && i <= (count - 1) / kRows; i++) {  // more rows above or below
            dot.bg_color = lv_color_hex(i == top_ / kRows ? 0xF2F4F8 : 0x4A5262);
            const lv_area_t at{312, 110 + i * 12, 315, 119 + i * 12};
            lv_draw_rect(layer, &dot, &at);
        }
    }

    void lay_glass()
    {
        glass_ = lv_obj_create(lv_screen_active());
        lv_obj_remove_style_all(glass_);
        lv_obj_set_size(glass_, 320, 240);
        lv_obj_align(glass_, LV_ALIGN_CENTER, 0, 0);
        lv_obj_set_style_bg_color(glass_, lv_color_hex(0x000000), 0);
        lv_obj_remove_flag(glass_, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_remove_flag(glass_, LV_OBJ_FLAG_GESTURE_BUBBLE);
        lv_obj_add_flag(glass_, LV_OBJ_FLAG_CLICKABLE);
        for (const auto what : {LV_EVENT_SHORT_CLICKED, LV_EVENT_LONG_PRESSED, LV_EVENT_GESTURE, LV_EVENT_DRAW_MAIN_END}) {
            lv_obj_add_event_cb(glass_, [](lv_event_t* e) {
                auto* me = static_cast<Face*>(lv_event_get_user_data(e));
                if (lv_event_get_code(e) == LV_EVENT_DRAW_MAIN_END) me->draw(lv_event_get_layer(e));
                else me->touched(lv_event_get_code(e));
            }, what, this);
        }
    }

public:
    void turn(int page)
    {
        touched_ = now_us();
        turn_to(page <= page_count() ? page : 0);
    }

    void pages_changed()
    {
        if (page_ == 0) return;
        if (page_ > page_count()) turn_to(0);
        else if (top_ >= row_count(page_)) top_ = 0;
        lv_obj_invalidate(glass_);
    }

private:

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
            eye->setWeight(asleep_ ? 14 : 100);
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
        } else if (!asleep_ && now - std::max(person_at.load(), cat_at.load()) < 700000) {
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
        const int px = std::lround(x_), py = std::lround(y_ + breath);
        // a redraw costs the talk's sound its time: only when it moved by a pixel or so
        if (std::abs(px - put_x_) < 3 && std::abs(py - put_y_) < 3) return;
        put_x_ = px, put_y_ = py;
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
        if (time_ == nullptr) {
            if (!show) return;
            lv_obj_remove_flag(lv_screen_active(), LV_OBJ_FLAG_SCROLLABLE);
            time_ = lv_label_create(lv_screen_active());
            lv_obj_set_style_text_font(time_, &XiaonaoClock40, 0);
            lv_obj_align(time_, LV_ALIGN_CENTER, 0, 73);  // on the table's edge, between the paws
            news_ = lv_label_create(lv_screen_active());
            lv_obj_set_style_text_align(news_, LV_TEXT_ALIGN_CENTER, 0);
            lv_obj_set_width(news_, 300);
            lv_label_set_long_mode(news_, LV_LABEL_LONG_MODE_DOTS);
            lv_obj_align(news_, LV_ALIGN_CENTER, 0, 106);
            lv_obj_add_flag(time_, LV_OBJ_FLAG_HIDDEN);
            lv_obj_add_flag(news_, LV_OBJ_FLAG_HIDDEN);
            lay_glass();
        }
        if (lv_obj_has_flag(time_, LV_OBJ_FLAG_HIDDEN) == show) {
            for (auto* o : {time_, news_}) show ? lv_obj_remove_flag(o, LV_OBJ_FLAG_HIDDEN) : lv_obj_add_flag(o, LV_OBJ_FLAG_HIDDEN);
            minute_  = -1;
            card_at_ = 0;
        }
        if (!show) return;
        const int minute = (clock_base + now / 1000000) / 60 % 1440;
        if (minute != minute_) {
            minute_ = minute;
            lv_label_set_text_fmt(time_, "%02d:%02d", minute / 60, minute % 60);
            lv_obj_set_style_text_color(time_, lv_color_hex(0xFFFAEE), 0);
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
        lv_obj_set_style_text_color(news_, lv_color_hex(c.hot ? 0xFFD23F : 0xBCE2CC), 0);
        if (c.hot && !asleep_ && act_ == Act::None) act(face, Act::Glance, 1100, now);
    }
};

Face* the_face = nullptr;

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

void xiaonao::send_screen(int page)
{
    lv_draw_buf_t* picture = nullptr;
    {
        LvglLockGuard lock;
        if (the_face) the_face->turn(page);
        picture = lv_snapshot_take(lv_screen_active(), LV_COLOR_FORMAT_RGB565);
    }
    if (picture == nullptr) return;
    std::string url = XIAONAO_NEXT_URL;
    url.replace(url.find("/next"), 5, "/shot");
    esp_http_client_config_t cfg = {};
    cfg.url                      = url.c_str();
    cfg.method                   = HTTP_METHOD_POST;
    cfg.timeout_ms               = 8000;
    auto http                    = esp_http_client_init(&cfg);
    const int size               = 320 * 240 * 2;
    if (http && esp_http_client_open(http, size) == ESP_OK) {
        for (int at = 0, n = 1; at < size && n > 0; at += n) {
            n = esp_http_client_write(http, reinterpret_cast<const char*>(picture->data) + at, std::min(size - at, 4096));
        }
        esp_http_client_fetch_headers(http);
    }
    if (http) esp_http_client_cleanup(http);
    LvglLockGuard lock;
    lv_draw_buf_destroy(picture);
}

void xiaonao::use_font(const void* font)
{
    text_font = static_cast<const lv_font_t*>(font);
}

// "title\tright\tT\nleft\tright\t\n..." (server/board.py)
static void take_pages(const char* text)
{
    rows.clear();
    pages_text.reserve(1024);  // the big heap, not the small internal one
    pages_text = text;
    rows.reserve(64);
    for (char* line = pages_text.data(); *line;) {
        char* end = line + std::strcspn(line, "\n");
        const bool more = *end != 0;
        *end = 0;
        char* right = std::strchr(line, '\t');
        char* mark  = right ? std::strchr(right + 1, '\t') : nullptr;
        if (mark) {
            *right = *mark = 0;
            rows.push_back({line, right + 1, mark[1]});
        }
        if (!more) break;
        line = end + 1;
    }
    if (the_face) the_face->pages_changed();
}

void xiaonao::show(const cJSON* clock, const cJSON* board, const cJSON* pages, bool asleep)
{
    if (!reading) told_to_sleep = asleep;
    LvglLockGuard lock;
    if (cJSON_IsString(pages)) take_pages(pages->valuestring);
    if (cJSON_IsNumber(clock)) clock_base = (static_cast<int64_t>(clock->valuedouble) - now_us() / 1000000 % 86400 + 2 * 86400) % 86400;
    if (!cJSON_IsArray(board)) return;
    std::vector<Card> now;
    const cJSON* card;
    cJSON_ArrayForEach(card, board)
    {
        const cJSON* text = cJSON_GetArrayItem(card, 0);
        if (cJSON_IsString(text)) now.push_back({text->valuestring, cJSON_IsTrue(cJSON_GetArrayItem(card, 1)) != 0});
    }
    const bool hot = !now.empty() && (cards.empty() || (cards[0].text != now[0].text && (now[0].hot || cards[0].hot)));
    cards.swap(now);
    if (hot) cards_new = true;  // something waits for them, or no longer does: at once
}

void xiaonao::start_face()
{
    LvglLockGuard lock;
    auto face = std::make_unique<Face>();
    the_face  = face.get();
    GetStackChan().addModifier(std::move(face));
}
