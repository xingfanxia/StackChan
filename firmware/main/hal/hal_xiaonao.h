#pragma once
#include <cstddef>
#include <cstdint>
#include <cJSON.h>

// 小闹 (ax-home README § 小闹): this robot belongs to one home's own voice server.
namespace xiaonao {
void prepare();  // before the first network use: start the assistant at boot, never power off when idle, know the Wi-Fi
void start();    // with the assistant: wait for what the server wants said unasked
void start_eye();  // turn to whoever is in front of it (hal_xiaonao_eye.cpp)
void start_ear();  // the microphone's sound to the home server, which knows the name (hal_xiaonao_ear.cpp)
void hear(const int16_t* data, size_t samples);  // 16 kHz mono, while the robot waits for its name
void heard(const int16_t* data, size_t samples);  // what goes to the voice server during a talk: 16 kHz mono
void start_face();  // eyes, mouth and the standby screen (hal_xiaonao_face.cpp)
void saw(float x, float y, bool cat);  // where in the picture, -1 to 1 from its middle: right and down
void said(const int16_t* data, size_t samples);  // what the loudspeaker plays now
void use_font(const void* font);  // the display's own, with Chinese
void send_screen(int page);  // what the screen shows to /xiaonao/shot, turned to that page first (-2: as it listens, -3: as it thinks); never the camera
void show(const cJSON* clock, const cJSON* board, const cJSON* pages, bool asleep);  // seconds of the day; [[text, important], ...]; see take_pages
}  // namespace xiaonao
