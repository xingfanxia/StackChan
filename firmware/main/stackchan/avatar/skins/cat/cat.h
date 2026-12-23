// 小闹 as 小肥, the cat of AX's chips and score app (AX 2026-12-23: 「弄成萌萌的小猫」). One picture fills the screen; pupils, lids and mouth
// are small pictures over it (cat_art.c, made by ax-home's scripts/home-server/xiaonao/face/cat_art.py), so a look or a word redraws only those.
#pragma once
#include "../default/default.h"

namespace stackchan::avatar {

class CatAvatar : public Avatar {
public:
    ~CatAvatar() override;
    void init(lv_obj_t* parent, const lv_font_t* font = &lv_font_montserrat_16);
    static void ears(int left, int right);  // of the cat on the screen: 0 at rest, 1 and 2 pricked

private:
    lv_obj_t* panel_ = nullptr;
    lv_obj_t *ear_l_ = nullptr, *ear_r_ = nullptr;
    static CatAvatar* there_;
};

class CatEye : public Feature {
public:
    CatEye(lv_obj_t* parent, bool left);
    ~CatEye() override;
    void setPosition(const uitk::Vector2i& position) override;
    void setWeight(int weight) override;  // the lid: 0 shut, 100 open
    void setEmotion(const Emotion& emotion) override;
    void setVisible(bool visible) override;
    void setSize(int size) override;  // large: surprised

private:
    void choose();
    lv_obj_t *pupil_ = nullptr, *lid_ = nullptr;
    bool left_;
    Emotion mood_ = Emotion::Neutral;
};

class CatMouth : public Feature {
public:
    explicit CatMouth(lv_obj_t* parent);
    ~CatMouth() override;
    void setPosition(const uitk::Vector2i& position) override;
    void setWeight(int weight) override;
    void setRotation(int rotation) override;  // to one side
    void setVisible(bool visible) override;

private:
    lv_obj_t* image_ = nullptr;
};

}  // namespace stackchan::avatar
