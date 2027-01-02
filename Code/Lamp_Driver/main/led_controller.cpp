/**
 * @file led_controller.cpp
 * @brief LED控制模块实现（45分钟久坐呼吸提醒 + 已开灯时重复收到开灯命令不闪烁）
 */

#include "led_controller.h"
#include "config.h"
#include <Arduino.h>
#include <math.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

static lamp_state_t g_current_state = {0};    // 当前实际状态
static lamp_state_t g_last_state = {0};       // 上次开灯状态（用于恢复）
static bool g_is_initialized = false;

// 久坐呼吸提醒状态
static volatile uint32_t g_sedentary_start_ms = 0;
static volatile bool g_is_breathing = false;
static uint32_t g_breath_start_ms = 0;
static uint32_t g_last_breath_update_ms = 0;
static uint16_t g_last_breath_ch0 = 0;
static uint16_t g_last_breath_ch1 = 0;

bool led_ctrl_init(void) {
    LOG_I("Initializing LED controller...");

    if (!ledcSetClockSource(LEDC_USE_XTAL_CLK)) {
        LOG_E("Failed to set LEDC clock source");
        return false;
    }

    if (!ledcAttach(CONFIG_LED_CH0_PIN, CONFIG_PWM_FREQUENCY, CONFIG_PWM_RESOLUTION)) {
        LOG_E("Failed to attach LED CH0");
        return false;
    }

    if (!ledcAttach(CONFIG_LED_CH1_PIN, CONFIG_PWM_FREQUENCY, CONFIG_PWM_RESOLUTION)) {
        LOG_E("Failed to attach LED CH1");
        ledcDetach(CONFIG_LED_CH0_PIN);
        return false;
    }

    ledcWrite(CONFIG_LED_CH0_PIN, 0);
    ledcWrite(CONFIG_LED_CH1_PIN, 0);

    g_current_state.is_on = false;
    g_current_state.brightness = 255;
    g_current_state.temperature = 0.5f;
    g_current_state.duty_ch0 = 0;
    g_current_state.duty_ch1 = 0;

    g_last_state.is_on = false;
    g_last_state.brightness = 255;
    g_last_state.temperature = 0.5f;
    lamp_calculate_duty(&g_last_state);

    g_is_breathing = false;
    g_sedentary_start_ms = 0;
    g_is_initialized = true;

    LOG_I("LED controller initialized: CH0=GPIO%d, CH1=GPIO%d, Freq=%dHz, Res=%dbit",
          CONFIG_LED_CH0_PIN, CONFIG_LED_CH1_PIN,
          CONFIG_PWM_FREQUENCY, CONFIG_PWM_RESOLUTION);

    return true;
}

bool led_ctrl_set_state(const lamp_state_t *target_state) {
    if (!g_is_initialized || target_state == NULL) {
        return false;
    }

    uint16_t start_ch0 = g_current_state.duty_ch0;
    uint16_t start_ch1 = g_current_state.duty_ch1;

    if (g_is_breathing) {
        g_is_breathing = false;
        g_sedentary_start_ms = millis();
        start_ch0 = g_last_breath_ch0;
        start_ch1 = g_last_breath_ch1;
    }

    uint32_t fade_time_ch0 = abs((int)target_state->duty_ch0 - (int)start_ch0) * CONFIG_LED_STEP_FADE_TIME_MS;
    uint32_t fade_time_ch1 = abs((int)target_state->duty_ch1 - (int)start_ch1) * CONFIG_LED_STEP_FADE_TIME_MS;

    LOG_D("LED fade: CH0 %d->%d (%lums), CH1 %d->%d (%lums)",
          start_ch0, target_state->duty_ch0, (unsigned long)fade_time_ch0,
          start_ch1, target_state->duty_ch1, (unsigned long)fade_time_ch1);

    ledcFade(CONFIG_LED_CH0_PIN, start_ch0, target_state->duty_ch0, fade_time_ch0);
    ledcFade(CONFIG_LED_CH1_PIN, start_ch1, target_state->duty_ch1, fade_time_ch1);

    bool was_off = !g_current_state.is_on;
    memcpy(&g_current_state, target_state, sizeof(lamp_state_t));
    if (was_off && g_current_state.is_on) {
        g_sedentary_start_ms = millis();
    }

    LOG_I("LED state set: on=%d, brightness=%u, temp=%.2f",
          g_current_state.is_on,
          g_current_state.brightness,
          g_current_state.temperature);

    return true;
}

bool led_ctrl_power_on(const lamp_state_t *target_state) {
    if (!g_is_initialized) {
        return false;
    }

    lamp_state_t on_state;
    if (target_state != NULL) {
        memcpy(&on_state, target_state, sizeof(lamp_state_t));
    } else {
        memcpy(&on_state, &g_last_state, sizeof(lamp_state_t));
    }

    on_state.is_on = true;
    lamp_calculate_duty(&on_state);

    // 若台灯本身已经亮着，平滑过渡到目标亮度即可，避免从0重渐亮引起闪烁
    if (g_current_state.is_on) {
        return led_ctrl_set_state(&on_state);
    }

    LOG_I("Power ON: brightness=%u, temp=%.2f", on_state.brightness, on_state.temperature);

    g_is_breathing = false;
    ledcFade(CONFIG_LED_CH0_PIN, 0, on_state.duty_ch0, CONFIG_LED_POWER_FADE_TIME_MS);
    ledcFade(CONFIG_LED_CH1_PIN, 0, on_state.duty_ch1, CONFIG_LED_POWER_FADE_TIME_MS);

    memcpy(&g_current_state, &on_state, sizeof(lamp_state_t));
    g_sedentary_start_ms = millis();
    return true;
}

bool led_ctrl_power_off(void) {
    if (!g_is_initialized) {
        return false;
    }

    LOG_I("Power OFF");

    uint16_t start_ch0 = g_current_state.duty_ch0;
    uint16_t start_ch1 = g_current_state.duty_ch1;

    if (g_is_breathing) {
        g_is_breathing = false;
        start_ch0 = g_last_breath_ch0;
        start_ch1 = g_last_breath_ch1;
    }

    if (g_current_state.is_on) {
        led_ctrl_save_last_state();
    }

    ledcFade(CONFIG_LED_CH0_PIN, start_ch0, 0, CONFIG_LED_POWER_FADE_TIME_MS);
    ledcFade(CONFIG_LED_CH1_PIN, start_ch1, 0, CONFIG_LED_POWER_FADE_TIME_MS);

    g_current_state.is_on = false;
    g_current_state.duty_ch0 = 0;
    g_current_state.duty_ch1 = 0;

    return true;
}

bool led_ctrl_get_current_state(lamp_state_t *state_out) {
    if (!g_is_initialized || state_out == NULL) {
        return false;
    }
    memcpy(state_out, &g_current_state, sizeof(lamp_state_t));
    return true;
}

void led_ctrl_save_last_state(void) {
    if (!g_is_initialized) {
        return;
    }
    g_last_state.brightness = g_current_state.brightness;
    g_last_state.temperature = g_current_state.temperature;
    g_last_state.is_on = false;
    lamp_calculate_duty(&g_last_state);
    LOG_D("Last state saved: brightness=%u, temp=%.2f",
          g_last_state.brightness, g_last_state.temperature);
}

bool led_ctrl_restore_last_state(lamp_state_t *state_out) {
    if (!g_is_initialized || state_out == NULL) {
        return false;
    }
    memcpy(state_out, &g_last_state, sizeof(lamp_state_t));
    LOG_D("Last state restored: brightness=%u, temp=%.2f",
          state_out->brightness, state_out->temperature);
    return true;
}

void led_ctrl_loop(void) {
    if (!g_is_initialized || !g_current_state.is_on) {
        g_is_breathing = false;
        return;
    }

    uint32_t now = millis();

    // 1. 检查是否满45分钟
    if (!g_is_breathing) {
        if (now - g_sedentary_start_ms >= CONFIG_SEDENTARY_TIMEOUT_MS) {
            g_is_breathing = true;
            g_breath_start_ms = now;
            g_last_breath_update_ms = 0;
            g_last_breath_ch0 = g_current_state.duty_ch0;
            g_last_breath_ch1 = g_current_state.duty_ch1;
            LOG_I("Sedentary reminder triggered, start breathing...");
        }
        return;
    }

    // 2. 按20ms节拍平滑刷新呼吸亮度（保持当前色温比例）
    if (now - g_last_breath_update_ms < CONFIG_BREATH_UPDATE_MS) {
        return;
    }
    g_last_breath_update_ms = now;

    uint32_t elapsed = now - g_breath_start_ms;
    uint32_t total_duration = (uint32_t)CONFIG_BREATH_PERIOD_MS * CONFIG_BREATH_CYCLES;

    if (elapsed >= total_duration) {
        if (g_is_breathing && g_current_state.is_on) {
            ledcWrite(CONFIG_LED_CH0_PIN, g_current_state.duty_ch0);
            ledcWrite(CONFIG_LED_CH1_PIN, g_current_state.duty_ch1);
        }
        g_is_breathing = false;
        g_sedentary_start_ms = now;
        LOG_I("Sedentary reminder finished, timer reset");
        return;
    }

    float phase = (float)(elapsed % CONFIG_BREATH_PERIOD_MS) / (float)CONFIG_BREATH_PERIOD_MS;
    float factor = CONFIG_BREATH_MIN_RATIO +
                   (1.0f - CONFIG_BREATH_MIN_RATIO) * 0.5f * (1.0f + cosf(2.0f * (float)M_PI * phase));

    uint16_t ch0 = (uint16_t)(g_current_state.duty_ch0 * factor);
    uint16_t ch1 = (uint16_t)(g_current_state.duty_ch1 * factor);

    if (g_is_breathing && g_current_state.is_on) {
        g_last_breath_ch0 = ch0;
        g_last_breath_ch1 = ch1;
        ledcWrite(CONFIG_LED_CH0_PIN, ch0);
        ledcWrite(CONFIG_LED_CH1_PIN, ch1);
    }
}
