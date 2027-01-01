/**
 * @file power_mgmt.cpp
 * @brief 电源管理模块实现（修复EC11静态低电平误唤醒与外设关断）
 */

#include "power_mgmt.h"
#include "config.h"
#include <Arduino.h>
#include <Preferences.h>
#include <driver/rtc_io.h>
#include <driver/gpio.h>
#include <esp_sleep.h>
#include <esp_wifi.h>
#include <esp_now.h>
#include <string.h>

// ESP32-C2无RTC内存支持，所有状态通过NVS持久化
static Preferences g_preferences;
static uint32_t g_last_activity_time = 0;
static wakeup_reason_t g_wakeup_reason = WAKEUP_REASON_UNKNOWN;

static bool is_mac_zero(const uint8_t *mac) {
    for (int i = 0; i < 6; i++) {
        if (mac[i] != 0) {
            return false;
        }
    }
    return true;
}

static void print_mac(const uint8_t *mac) {
    Serial.printf("%02X:%02X:%02X:%02X:%02X:%02X",
                  mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
}

bool power_mgmt_init(void) {
    LOG_I("Initializing power management...");

    esp_sleep_wakeup_cause_t wakeup_cause = esp_sleep_get_wakeup_cause();

    switch (wakeup_cause) {
        case ESP_SLEEP_WAKEUP_UNDEFINED:
            g_wakeup_reason = WAKEUP_REASON_POWER_ON;
            LOG_I("Power on reset or software reset");
            break;

        case ESP_SLEEP_WAKEUP_GPIO:
        {
            uint64_t wakeup_pin_mask = esp_sleep_get_gpio_wakeup_status();
            LOG_I("Wakeup by GPIO, mask: 0x%llx", wakeup_pin_mask);

            if (wakeup_pin_mask & (1ULL << CONFIG_ENCODER_PIN_A) ||
                wakeup_pin_mask & (1ULL << CONFIG_ENCODER_PIN_B)) {
                g_wakeup_reason = WAKEUP_REASON_ENCODER;
            } else if (wakeup_pin_mask & (1ULL << CONFIG_ENCODER_PIN_BTN)) {
                g_wakeup_reason = WAKEUP_REASON_BUTTON;
            } else {
                g_wakeup_reason = WAKEUP_REASON_TIMEOUT;
            }
            break;
        }

        default:
            g_wakeup_reason = WAKEUP_REASON_TIMEOUT;
            LOG_I("Wakeup by other reason: %d", wakeup_cause);
            break;
    }

    // 唤醒极性改为在进入 Deep Sleep 前动态采样配置，避免 EC11 停在低电平位时立刻误唤醒
    g_last_activity_time = millis();
    LOG_I("Power management initialized");
    return true;
}

wakeup_reason_t power_mgmt_get_wakeup_reason(void) {
    return g_wakeup_reason;
}

void power_mgmt_enter_deep_sleep(void) {
    LOG_I("Entering deep sleep...");

    // 1. 关闭状态指示 LED
    digitalWrite(CONFIG_LED_INDICATOR_PIN, LOW);

    // 2. 停止 ESP-NOW 与 WiFi 射频，确保进入最低功耗状态
    esp_now_deinit();
    esp_wifi_stop();

    // 3. 清除旧唤醒源并按当前引脚电平动态配置唤醒极性
    esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_ALL);

    uint64_t wake_low_mask = 0;   // 当前高电平 -> 配置低电平唤醒
    uint64_t wake_high_mask = 0;  // 当前低电平 -> 配置高电平唤醒

    const gpio_num_t wake_pins[] = {
        (gpio_num_t)CONFIG_ENCODER_PIN_A,
        (gpio_num_t)CONFIG_ENCODER_PIN_B,
        (gpio_num_t)CONFIG_ENCODER_PIN_BTN
    };

    for (gpio_num_t pin : wake_pins) {
        gpio_pullup_en(pin);
        gpio_pulldown_dis(pin);
        gpio_sleep_set_pull_mode(pin, GPIO_PULLUP_ONLY);

        if (digitalRead(pin) == HIGH) {
            wake_low_mask |= (1ULL << pin);
        } else {
            wake_high_mask |= (1ULL << pin);
        }
    }

    if (wake_low_mask != 0) {
        esp_deep_sleep_enable_gpio_wakeup(wake_low_mask, ESP_GPIO_WAKEUP_GPIO_LOW);
    }
    if (wake_high_mask != 0) {
        esp_deep_sleep_enable_gpio_wakeup(wake_high_mask, ESP_GPIO_WAKEUP_GPIO_HIGH);
    }

    LOG_D("Deep sleep wakeup masks -> LOW: 0x%llx, HIGH: 0x%llx", wake_low_mask, wake_high_mask);

    Serial.flush();
    delay(50);

    // 进入深度睡眠（不会返回，唤醒后系统重启）
    esp_deep_sleep_start();
}

bool power_mgmt_should_sleep(uint32_t last_activity_time) {
    uint32_t idle_time = millis() - last_activity_time;
    return (idle_time >= CONFIG_SLEEP_TIMEOUT_MS);
}

void power_mgmt_update_activity(void) {
    g_last_activity_time = millis();
}

uint32_t power_mgmt_get_last_activity_time(void) {
    return g_last_activity_time;
}

bool power_mgmt_save_pairing_info(const uint8_t *peer_mac, uint8_t peer_channel) {
    if (peer_mac == NULL) return false;
    if (!g_preferences.begin(CONFIG_NVS_NAMESPACE, false)) {
        LOG_E("Failed to open NVS namespace");
        return false;
    }
    g_preferences.putBytes(CONFIG_NVS_KEY_PEER_MAC, peer_mac, 6);
    g_preferences.putUChar(CONFIG_NVS_KEY_PEER_CHANNEL, peer_channel);
    g_preferences.putBool(CONFIG_NVS_KEY_IS_PAIRED, true);
    g_preferences.end();
    LOG_I("Pairing info saved to NVS");
    return true;
}

bool power_mgmt_load_pairing_info(uint8_t *peer_mac_out, uint8_t *peer_channel_out) {
    if (peer_mac_out == NULL || peer_channel_out == NULL) return false;
    if (!g_preferences.begin(CONFIG_NVS_NAMESPACE, true)) {
        LOG_W("NVS namespace not found (first boot?)");
        return false;
    }
    bool is_paired = g_preferences.getBool(CONFIG_NVS_KEY_IS_PAIRED, false);
    if (!is_paired) {
        g_preferences.end();
        LOG_W("No pairing info in NVS");
        return false;
    }
    size_t len = g_preferences.getBytes(CONFIG_NVS_KEY_PEER_MAC, peer_mac_out, 6);
    if (len != 6) {
        g_preferences.end();
        LOG_E("Invalid MAC address in NVS");
        return false;
    }
    *peer_channel_out = g_preferences.getUChar(CONFIG_NVS_KEY_PEER_CHANNEL, 1);
    g_preferences.end();
    if (is_mac_zero(peer_mac_out)) {
        LOG_W("Zero MAC in NVS");
        return false;
    }
    LOG_I("Pairing info loaded from NVS: ");
    print_mac(peer_mac_out);
    Serial.printf(", channel: %d\n", *peer_channel_out);
    return true;
}

bool power_mgmt_save_lamp_state(const lamp_state_t *state) {
    if (state == NULL) return false;
    if (!g_preferences.begin(CONFIG_NVS_NAMESPACE, false)) {
        LOG_E("Failed to open NVS namespace");
        return false;
    }
    g_preferences.putBytes(CONFIG_NVS_KEY_LAMP_STATE, state, sizeof(lamp_state_t));
    g_preferences.end();
    LOG_D("Lamp state saved to NVS");
    return true;
}

bool power_mgmt_load_lamp_state(lamp_state_t *state_out) {
    if (state_out == NULL) return false;
    if (!g_preferences.begin(CONFIG_NVS_NAMESPACE, true)) return false;
    size_t len = g_preferences.getBytes(CONFIG_NVS_KEY_LAMP_STATE, state_out, sizeof(lamp_state_t));
    g_preferences.end();
    if (len != sizeof(lamp_state_t)) {
        LOG_W("Invalid lamp state in NVS");
        return false;
    }
    LOG_D("Lamp state loaded from NVS: brightness=%u, temp=%.2f",
          state_out->brightness, state_out->temperature);
    return true;
}

bool power_mgmt_clear_nvs(void) {
    if (!g_preferences.begin(CONFIG_NVS_NAMESPACE, false)) {
        LOG_E("Failed to open NVS namespace");
        return false;
    }
    g_preferences.clear();
    g_preferences.end();
    LOG_W("NVS cleared");
    return true;
}

void power_mgmt_print_startup_info(void) {
    LOG_I("=== Smart Lamp Controller v1.0 ===");
    LOG_I("Compiled: %s %s", __DATE__, __TIME__);
    LOG_I("Free heap: %lu bytes", (unsigned long)ESP.getFreeHeap());

    switch (g_wakeup_reason) {
        case WAKEUP_REASON_POWER_ON:  LOG_I("Wakeup: Power On"); break;
        case WAKEUP_REASON_ENCODER:   LOG_I("Wakeup: Encoder Rotation"); break;
        case WAKEUP_REASON_BUTTON:    LOG_I("Wakeup: Button Press"); break;
        case WAKEUP_REASON_TIMEOUT:   LOG_I("Wakeup: Timeout/Other"); break;
        default:                      LOG_I("Wakeup: Unknown"); break;
    }
}
