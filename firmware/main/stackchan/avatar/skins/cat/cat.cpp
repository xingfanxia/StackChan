#include "cat.h"

using namespace uitk;
using namespace stackchan::avatar;

extern "C" {
LV_IMAGE_DECLARE(cat_back);
LV_IMAGE_DECLARE(cat_pupil);
LV_IMAGE_DECLARE(cat_pupil_big);
LV_IMAGE_DECLARE(cat_lid_half_l);
LV_IMAGE_DECLARE(cat_lid_half_r);
LV_IMAGE_DECLARE(cat_lid_shut_l);
LV_IMAGE_DECLARE(cat_lid_shut_r);
LV_IMAGE_DECLARE(cat_lid_happy_l);
LV_IMAGE_DECLARE(cat_lid_happy_r);
LV_IMAGE_DECLARE(cat_lid_angry_l);
LV_IMAGE_DECLARE(cat_lid_angry_r);
LV_IMAGE_DECLARE(cat_lid_sad_l);
LV_IMAGE_DECLARE(cat_lid_sad_r);
LV_IMAGE_DECLARE(cat_mouth_0);
LV_IMAGE_DECLARE(cat_mouth_1);
LV_IMAGE_DECLARE(cat_mouth_2);
LV_IMAGE_DECLARE(cat_mouth_3);
LV_IMAGE_DECLARE(cat_ear_l_1);
LV_IMAGE_DECLARE(cat_ear_l_2);
LV_IMAGE_DECLARE(cat_ear_r_1);
LV_IMAGE_DECLARE(cat_ear_r_2);
}

// the places of cat_art.py's scene()
static constexpr int kEyeL = 113, kEyeR = 206, kEyeY = 99, kEye = 64, kPupil = 36, kMouthY = 113, kMouth = 64, kEarL = 52, kEarR = 188;

static lv_obj_t* picture(lv_obj_t* parent, const lv_image_dsc_t* what)
{
    auto* o = lv_image_create(parent);
    lv_image_set_src(o, what);
    return o;
}

static void show(lv_obj_t* o, const lv_image_dsc_t* what)
{
    if (lv_image_get_src(o) != what) lv_image_set_src(o, what);
}

static void hide(lv_obj_t* o, bool hidden)
{
    if (lv_obj_has_flag(o, LV_OBJ_FLAG_HIDDEN) == hidden) return;
    hidden ? lv_obj_add_flag(o, LV_OBJ_FLAG_HIDDEN) : lv_obj_remove_flag(o, LV_OBJ_FLAG_HIDDEN);
}

void CatAvatar::init(lv_obj_t* parent, const lv_font_t* font)
{
    panel_ = lv_obj_create(parent);
    lv_obj_remove_style_all(panel_);
    lv_obj_set_size(panel_, 320, 240);
    lv_obj_align(panel_, LV_ALIGN_CENTER, 0, 0);
    lv_obj_remove_flag(panel_, LV_OBJ_FLAG_SCROLLABLE);
    picture(panel_, &cat_back);
    ear_l_ = picture(panel_, &cat_ear_l_1);
    ear_r_ = picture(panel_, &cat_ear_r_1);
    lv_obj_set_pos(ear_l_, kEarL, 0);
    lv_obj_set_pos(ear_r_, kEarR, 0);
    there_ = this;
    ears(0, 0);
    _key_elements.leftEye  = std::make_unique<CatEye>(panel_, true);
    _key_elements.rightEye = std::make_unique<CatEye>(panel_, false);
    _key_elements.mouth    = std::make_unique<CatMouth>(panel_);
    // what is said stands on the table's edge
    _key_elements.speechBubble = std::make_unique<DefaultSpeechBubble>(panel_, lv_color_hex(0xFFFAEE), lv_color_hex(0x17462F), font);
}

CatAvatar* CatAvatar::there_ = nullptr;

void CatAvatar::ears(int left, int right)
{
    if (there_ == nullptr) return;
    if (left) show(there_->ear_l_, left > 1 ? &cat_ear_l_2 : &cat_ear_l_1);
    if (right) show(there_->ear_r_, right > 1 ? &cat_ear_r_2 : &cat_ear_r_1);
    hide(there_->ear_l_, left == 0);
    hide(there_->ear_r_, right == 0);
}

CatAvatar::~CatAvatar()
{
    if (there_ == this) there_ = nullptr;
    _key_elements = {};  // they are on the panel
    if (panel_) lv_obj_delete(panel_);
}

CatEye::CatEye(lv_obj_t* parent, bool left) : left_(left)
{
    pupil_ = picture(parent, &cat_pupil);
    lid_   = picture(parent, &cat_lid_shut_l);
    lv_obj_set_pos(lid_, (left_ ? kEyeL : kEyeR) - kEye / 2, kEyeY - kEye / 2);
    setWeight(100);
    setPosition(_position);
}

CatEye::~CatEye()
{
    lv_obj_delete(lid_);
    lv_obj_delete(pupil_);
}

void CatEye::setPosition(const Vector2i& position)
{
    Element::setPosition(position);  // the pupil stays in the green
    lv_obj_set_pos(pupil_, (left_ ? kEyeL : kEyeR) - kPupil / 2 + _position.x * 7 / 100, kEyeY - kPupil / 2 + _position.y * 5 / 100);
}

void CatEye::choose()
{
    const lv_image_dsc_t* lid = nullptr;
    if (_weight < 25) lid = left_ ? &cat_lid_shut_l : &cat_lid_shut_r;
    else if (mood_ == Emotion::Happy) lid = left_ ? &cat_lid_happy_l : &cat_lid_happy_r;
    else if (_weight < 60 || mood_ == Emotion::Sleepy) lid = left_ ? &cat_lid_half_l : &cat_lid_half_r;
    else if (mood_ == Emotion::Angry) lid = left_ ? &cat_lid_angry_l : &cat_lid_angry_r;
    else if (mood_ == Emotion::Sad) lid = left_ ? &cat_lid_sad_l : &cat_lid_sad_r;
    if (lid) show(lid_, lid);
    hide(lid_, lid == nullptr || !_visible);
    show(pupil_, _size > 30 ? &cat_pupil_big : &cat_pupil);
}

void CatEye::setWeight(int weight)
{
    Feature::setWeight(weight);
    choose();
}

void CatEye::setSize(int size)
{
    Feature::setSize(size);
    choose();
}

void CatEye::setEmotion(const Emotion& emotion)
{
    if (getIgnoreEmotion()) return;
    mood_ = emotion;
    setWeight(100);
}

void CatEye::setVisible(bool visible)
{
    Element::setVisible(visible);
    hide(pupil_, !visible);
    choose();
}

CatMouth::CatMouth(lv_obj_t* parent)
{
    image_ = picture(parent, &cat_mouth_0);
    setPosition(_position);
}

CatMouth::~CatMouth()
{
    lv_obj_delete(image_);
}

void CatMouth::setPosition(const Vector2i& position)
{
    Element::setPosition(position);
    const int aside = _rotation == 0 ? 0 : _rotation < 1800 ? 5 : -5;
    lv_obj_set_pos(image_, 160 - kMouth / 2 + _position.x * 8 / 100 + aside, kMouthY + _position.y * 5 / 100);
}

void CatMouth::setWeight(int weight)
{
    Feature::setWeight(weight);
    show(image_, _weight < 5 ? &cat_mouth_0 : _weight < 30 ? &cat_mouth_1 : _weight < 62 ? &cat_mouth_2 : &cat_mouth_3);
}

void CatMouth::setRotation(int rotation)
{
    Element::setRotation(rotation);
    setPosition(_position);
}

void CatMouth::setVisible(bool visible)
{
    Element::setVisible(visible);
    hide(image_, !visible);
}
