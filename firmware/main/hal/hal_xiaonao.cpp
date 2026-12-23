#include "hal_xiaonao.h"
#include "hal.h"
#include "board/hal_bridge.h"
#include "xiaonao_secrets.h"  // made by the build (xiaonao/build.sh), never committed: XIAONAO_WIFI_SSID, _PASSWORD, _NEXT_URL
#include <application.h>
#include <board.h>
#include <cJSON.h>
#include <esp_app_desc.h>
#include <esp_heap_caps.h>
#include <esp_system.h>
#include <freertos/idf_additions.h>
#include <mooncake_log.h>
#include <settings.h>
#include <ssid_manager.h>
#include <algorithm>
#include <memory>
#include <string>

static const std::string_view _tag = "XIAONAO";

void xiaonao::prepare()
{
    {
        Settings settings("xiaonao", true);
        if (settings.GetInt("prepared", 0) < 1) {  // once, so that a later choice in SETUP stays
            auto config                      = GetHAL().getXiaozhiConfig();
            config.idleShutdownTimeSeconds   = 0;
            config.allowShutdownWhenCharging = false;
            config.startAiAgentOnBoot        = true;
            GetHAL().setXiaozhiConfig(config);
            Settings app("app_config", true);
            app.SetBool("is_configed", true);
            settings.SetInt("prepared", 1);
        }
        if (settings.GetInt("prepared", 0) < 2) {  // the head moves for a reason only (AX: 「莫名其妙随机动」)
            auto config                    = GetHAL().getXiaozhiConfig();
            config.idleRandomMovementLevel = 0;
            GetHAL().setXiaozhiConfig(config);
            settings.SetInt("prepared", 2);
        }
    }
    auto& ssids      = SsidManager::GetInstance();
    const auto& list = ssids.GetSsidList();
    if (std::none_of(list.begin(), list.end(), [](const auto& i) { return i.ssid == XIAONAO_WIFI_SSID; })) {
        ssids.AddSsid(XIAONAO_WIFI_SSID, XIAONAO_WIFI_PASSWORD);
    }
}

static const std::string kName = "哎小闹";  // instead of a text: somebody has called it

// The server has another firmware than the one that runs (xiaonao_api.py): fetched over the Wi-Fi into the other half of the
// flash. One that does not come up as far as the server is undone by the boot loader.
static void upgrade()
{
    std::string url = XIAONAO_NEXT_URL;
    url.replace(url.find("/next"), 5, "/firmware");
    auto& app = Application::GetInstance();
    app.Schedule([url, &app]() { app.UpgradeFirmware(url); });
    vTaskDelay(pdMS_TO_TICKS(150000));  // done, it has restarted before that
    esp_restart();                      // it failed or hangs (the server restarted meanwhile): the old one goes on
}

static std::string next_text()
{
    static const std::string running = []() {
        char hash[17];
        esp_app_get_elf_sha256(hash, sizeof(hash));
        return std::string(hash);
    }();
    auto http = Board::GetInstance().GetNetwork()->CreateHttp(3);
    http->SetTimeout(35000);
    // With every wait: battery %, charging, the chip's last reset reason and what last switched the power off and on
    // (AXP2101 registers 0x21, 0x20), so that a robot found dark can be explained afterwards.
    if (!http->Open("GET", std::string(XIAONAO_NEXT_URL) + "&power=" + std::to_string(hal_bridge::board_get_battery_level()) + "," +
                               std::to_string(hal_bridge::board_is_battery_charging()) + "," + std::to_string(esp_reset_reason()) + "," +
                               std::to_string(hal_bridge::board_get_power_sources()) + "&app=" + running)) {
        vTaskDelay(pdMS_TO_TICKS(10000));
        return "";
    }
    const int status = http->GetStatusCode().value_or(-1);
    std::string body = status == 200 ? http->ReadAll() : "";
    http->Close();
    if (status != 200 && status != 204) {
        vTaskDelay(pdMS_TO_TICKS(10000));
    }
    std::unique_ptr<cJSON, decltype(&cJSON_Delete)> root(cJSON_Parse(body.c_str()), cJSON_Delete);
    if (root && cJSON_IsTrue(cJSON_GetObjectItem(root.get(), "wake"))) return kName;
    if (root && cJSON_IsTrue(cJSON_GetObjectItem(root.get(), "upgrade"))) {
        if (Application::GetInstance().GetDeviceState() == kDeviceStateIdle) upgrade();
        return "";
    }
    if (root) xiaonao::show(cJSON_GetObjectItem(root.get(), "clock"), cJSON_GetObjectItem(root.get(), "board"),
                            cJSON_GetObjectItem(root.get(), "pages"), cJSON_IsTrue(cJSON_GetObjectItem(root.get(), "asleep")));
    if (const cJSON* shot = root ? cJSON_GetObjectItem(root.get(), "shot") : nullptr; cJSON_IsNumber(shot)) xiaonao::send_screen(shot->valueint);
    const cJSON* text = root ? cJSON_GetObjectItem(root.get(), "text") : nullptr;
    return cJSON_IsString(text) ? text->valuestring : "";
}

static void wait_task(void*)
{
    auto& app = Application::GetInstance();
    while (true) {
        // Only while idle: a text fetched during a talk would have nowhere to go.
        if (app.GetDeviceState() != kDeviceStateIdle) {
            vTaskDelay(pdMS_TO_TICKS(1000));
            continue;
        }
        const auto text = next_text();
        if (text.empty()) {
            continue;
        }
        if (text == kName) {
            if (app.GetDeviceState() == kDeviceStateIdle) app.WakeWordInvoke(kName);  // it may have been touched meanwhile
            vTaskDelay(pdMS_TO_TICKS(1000));
            continue;
        }
        for (int i = 0; i < 120 && app.GetDeviceState() != kDeviceStateIdle; i++) {
            vTaskDelay(pdMS_TO_TICKS(1000));
        }
        mclog::tagInfo(_tag, "saying: {}", text);
        // The server speaks a [device_call] text word for word, then listens for an answer.
        app.WakeWordInvoke("[device_call]" + text);
        vTaskDelay(pdMS_TO_TICKS(5000));
    }
}

void xiaonao::start()
{
    start_face();
    start_ear();
    start_eye();
    xTaskCreatePinnedToCoreWithCaps(wait_task, "xiaonao", 1024 * 8, nullptr, 2, nullptr, 0, MALLOC_CAP_SPIRAM);
}
