#pragma once

// 小闹 (ax-home README § 小闹): this robot belongs to one home's own voice server.
namespace xiaonao {
void prepare();  // before the first network use: start the assistant at boot, never power off when idle, know the Wi-Fi
void start();    // with the assistant: wait for what the server wants said unasked
void start_eye();  // turn to whoever is in front of it (hal_xiaonao_eye.cpp)
}  // namespace xiaonao
