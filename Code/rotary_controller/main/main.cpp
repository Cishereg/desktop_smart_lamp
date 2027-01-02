/**
 * @file main.cpp
 * @brief 智能台灯控制器主程序
 *
 * 系统架构：
 * - ESP-NOW通信：与驱动器通信
 * - 编码器处理：用户交互输入
 * - 电源管理：深度睡眠和快速唤醒
 */

#include "Arduino.h"
#include "config.h"
#include "lamp_state.h"
#include "esp_now_ctrl.h"
#include "encoder_handler.h"
#include "power_mgmt.h"

// ==================== 全局状态 ====================
static lamp_state_t g_current_lamp_state = {0};
static lamp_state_t g_new_lamp_state = {0};
static bool g_state_changed = false;
static bool g_nvs_dirty = false;  // 仅在休眠前保存一次NVS，减少Flash擦写与耗电

// ==================== 启动初始化 ====================

bool initialize_system(void) {
    if (!power_mgmt_init()) {
        LOG_E("Power management init failed");
        return false;
    }

    power_mgmt_print_startup_info();

    if (!encoder_init()) {
        LOG_E("Encoder init failed");
        return false;
    }

    if (!espnow_ctrl_init()) {
        LOG_E("ESP-NOW init failed");
        return false;
    }

    return true;
}

void restore_state(void) {
    if (!power_mgmt_load_lamp_state(&g_current_lamp_state)) {
        LOG_I("Using default lamp state");
        lamp_state_init_default(&g_current_lamp_state);
    }

    LOG_I("Lamp state: on=%d, brightness=%u, temp=%.2f",
          g_current_lamp_state.is_on,
          g_current_lamp_state.brightness,
          g_current_lamp_state.temperature);

    memcpy(&g_new_lamp_state, &g_current_lamp_state, sizeof(lamp_state_t));
}

void start_pairing(void) {
    if (!espnow_ctrl_is_paired()) {
        LOG_I("Not paired, starting auto pairing...");
        espnow_ctrl_auto_pair();
    } else {
        LOG_I("Already paired");
    }
}

// ==================== Arduino Setup ====================

void setup() {

#if CONFIG_LOG_LEVEL_DEBUG
    Serial.begin(CONFIG_SERIAL_BAUD_RATE);
    delay(100);
#endif

    LOG_I("======================================");
    LOG_I("  Smart Lamp Controller Starting");
    LOG_I("======================================");

    if (!initialize_system()) {
        LOG_E("System initialization failed!");
        delay(1000);
        power_mgmt_enter_deep_sleep();
        return;
    }

    restore_state();
    start_pairing();

    LOG_I("Waiting for pairing to complete...");
    uint32_t pairing_start = millis();
    while (!espnow_ctrl_is_paired() && (millis() - pairing_start < 10000)) {
        espnow_ctrl_process();
        delay(100);
    }

    if (espnow_ctrl_is_paired()) {
        LOG_I("Pairing completed successfully!");
    } else {
        LOG_W("Pairing timeout, will retry in loop");
    }

    pinMode(CONFIG_LED_INDICATOR_PIN, OUTPUT);
    digitalWrite(CONFIG_LED_INDICATOR_PIN, LOW);

    LOG_I("System ready, paired: %d", espnow_ctrl_is_paired());
    LOG_I("======================================");
}

// ==================== Arduino Loop ====================

void loop() {
    static uint32_t last_sleep_check = 0;
    uint32_t current_time = millis();

    // 处理ESP-NOW配对状态机
    if (!espnow_ctrl_is_paired()) {
        espnow_ctrl_process();
    }

    // 处理编码器和按键事件
    encoder_event_t event = encoder_process(&g_current_lamp_state, &g_new_lamp_state);

    // 处理重置事件
    if (event == ENCODER_EVENT_BTN_RESET) {
        LOG_I("=== RESET: Clearing pairing ===");

        bool nvs_cleared = power_mgmt_clear_nvs();
        LOG_I("NVS clear result: %d", nvs_cleared);

        espnow_ctrl_clear_pairing();
        LOG_I("Pairing cleared from memory");

        LOG_I("Restarting in 2 seconds...");
        delay(2000);
        ESP.restart();
    }

    if (event != ENCODER_EVENT_NONE) {
        // 短按强制发送开灯指令（即使本地记录为已开灯），避免台灯断电重启后状态不同步
        bool force_send = (event == ENCODER_EVENT_BTN_CLICK);
        if (force_send || memcmp(&g_current_lamp_state, &g_new_lamp_state, sizeof(lamp_state_t)) != 0) {
            g_state_changed = true;
            g_nvs_dirty = true;

            LOG_I("State changed: on=%d, brightness=%u, temp=%.2f",
                  g_new_lamp_state.is_on,
                  g_new_lamp_state.brightness,
                  g_new_lamp_state.temperature);

            power_mgmt_update_activity();
        }
    }

    // 发送状态变化到驱动器
    if (g_state_changed && espnow_ctrl_is_paired()) {
        command_type_t cmd;

        if (event == ENCODER_EVENT_BTN_CLICK || (!g_current_lamp_state.is_on && g_new_lamp_state.is_on)) {
            cmd = CMD_POWER_ON;
        } else if (g_current_lamp_state.is_on && !g_new_lamp_state.is_on) {
            cmd = CMD_POWER_OFF;
        } else {
            cmd = CMD_SET_LAMP_STATE;
        }

        if (espnow_ctrl_send_command(cmd, &g_new_lamp_state)) {
            LOG_D("Command sent successfully");
            memcpy(&g_current_lamp_state, &g_new_lamp_state, sizeof(lamp_state_t));
        } else {
            LOG_W("Failed to send command");
        }

        g_state_changed = false;
    }

    // 状态指示LED（已配对时常亮，未配对时闪烁）
    if (espnow_ctrl_is_paired()) {
        digitalWrite(CONFIG_LED_INDICATOR_PIN, HIGH);
    } else {
        digitalWrite(CONFIG_LED_INDICATOR_PIN, (millis() / 500) % 2);
    }

    // 定期检查是否应该进入睡眠
    if (current_time - last_sleep_check >= CONFIG_SLEEP_CHECK_INTERVAL_MS) {
        last_sleep_check = current_time;

        uint32_t last_activity = encoder_get_last_activity_time();
        bool paired_idle = espnow_ctrl_is_paired() && power_mgmt_should_sleep(last_activity);
        bool unpaired_timeout = !espnow_ctrl_is_paired() &&
            (espnow_ctrl_get_pairing_state() == PAIRING_STATE_TIMEOUT ||
             (current_time - last_activity >= CONFIG_UNPAIRED_SLEEP_TIMEOUT_MS));

        if (paired_idle || unpaired_timeout) {
            LOG_I("Idle/unpaired timeout, entering deep sleep...");

            if (g_nvs_dirty) {
                power_mgmt_save_lamp_state(&g_current_lamp_state);
                g_nvs_dirty = false;
            }

            power_mgmt_enter_deep_sleep();
            // 注：Deep Sleep不会返回，系统将重启
        }
    }

    delay(10);
}
