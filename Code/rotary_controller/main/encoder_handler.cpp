/**
 * @file encoder_handler.cpp
 * @brief 编码器和按键处理模块实现（修复台灯断电重启后短按状态不同步问题）
 */

#include "encoder_handler.h"
#include "config.h"
#include <Arduino.h>
#include <AiEsp32RotaryEncoder.h>
#include <Button2.h>

// ==================== 模块私有变量 ====================
static AiEsp32RotaryEncoder *g_rotary_encoder = NULL;
static Button2 *g_encoder_button = NULL;
static encoder_mode_t g_current_mode = ENCODER_MODE_BRIGHTNESS;
static int32_t g_last_encoder_value = 0;
static uint32_t g_last_activity_time = 0;
static bool g_activity_flag = false;

// ==================== 编码器中断处理 ====================
void IRAM_ATTR encoder_isr(void) {
    if (g_rotary_encoder != NULL) {
        g_rotary_encoder->readEncoder_ISR();
    }
}

// ==================== 按键回调函数 ====================
static encoder_event_t g_button_event = ENCODER_EVENT_NONE;
static uint32_t g_button_press_start_time = 0;
static bool g_button_was_pressed = false;
static bool g_encoder_rotated_during_press = false;

static void on_button_click(Button2 &btn) {
    LOG_I("Button clicked");
    g_button_event = ENCODER_EVENT_BTN_CLICK;
    g_last_activity_time = millis();
    g_activity_flag = true;
}

static void on_button_long_press(Button2 &btn) {
    if (g_encoder_rotated_during_press) {
        LOG_D("Long press ignored (encoder was rotated during press)");
        return;
    }

    LOG_I("Button long pressed");
    g_button_event = ENCODER_EVENT_BTN_LONG_PRESS;
    g_last_activity_time = millis();
    g_activity_flag = true;
}

// ==================== 公开函数实现 ====================

bool encoder_init(void) {
    LOG_I("Initializing encoder and button...");

    g_rotary_encoder = new AiEsp32RotaryEncoder(
        CONFIG_ENCODER_PIN_A,
        CONFIG_ENCODER_PIN_B,
        -1,
        CONFIG_ENCODER_STEPS
    );

    if (g_rotary_encoder == NULL) {
        LOG_E("Failed to create encoder object");
        return false;
    }

    g_rotary_encoder->areEncoderPinsPulldownforEsp32 = false;
    g_rotary_encoder->begin();
    g_rotary_encoder->setup(encoder_isr);
    g_rotary_encoder->setBoundaries(CONFIG_ENCODER_MIN_VALUE, CONFIG_ENCODER_MAX_VALUE, false);
    g_rotary_encoder->setAcceleration(CONFIG_ENCODER_ACCELERATION);

    g_last_encoder_value = g_rotary_encoder->readEncoder();

    g_encoder_button = new Button2(CONFIG_ENCODER_PIN_BTN);
    if (g_encoder_button == NULL) {
        LOG_E("Failed to create button object");
        delete g_rotary_encoder;
        g_rotary_encoder = NULL;
        return false;
    }

    g_encoder_button->begin(CONFIG_ENCODER_PIN_BTN, INPUT_PULLUP, true);
    g_encoder_button->setDebounceTime(CONFIG_BTN_DEBOUNCE_MS);
    g_encoder_button->setLongClickTime(CONFIG_BTN_LONG_PRESS_MS);
    g_encoder_button->setClickHandler(on_button_click);
    g_encoder_button->setLongClickDetectedHandler(on_button_long_press);

    g_last_activity_time = millis();
    g_activity_flag = false;

    LOG_I("Encoder and button initialized");
    return true;
}

encoder_event_t encoder_process(const lamp_state_t *current_state, lamp_state_t *new_state) {
    if (g_rotary_encoder == NULL || g_encoder_button == NULL ||
        current_state == NULL || new_state == NULL) {
        return ENCODER_EVENT_NONE;
    }

    encoder_event_t event = ENCODER_EVENT_NONE;

    // 优先检测编码器旋转
    if (g_rotary_encoder->encoderChanged()) {
        int32_t current_value = g_rotary_encoder->readEncoder();
        int32_t delta = current_value - g_last_encoder_value;
        g_last_encoder_value = current_value;

        LOG_D("Encoder changed: delta=%ld", delta);

        g_last_activity_time = millis();
        g_activity_flag = true;

        if (g_encoder_button->isPressed()) {
            if (!g_encoder_rotated_during_press) {
                LOG_D("Entered color temp adjustment mode");
            }
            g_encoder_rotated_during_press = true;
        }

        memcpy(new_state, current_state, sizeof(lamp_state_t));

        if (delta > 0) {
            event = ENCODER_EVENT_ROTATE_CW;
        } else if (delta < 0) {
            event = ENCODER_EVENT_ROTATE_CCW;
        }

        if (!current_state->is_on) {
            LOG_I("Lamp off, turning on by rotation");
            new_state->is_on = true;
            lamp_calculate_duty(new_state);
            return event;
        }

        if (g_current_mode == ENCODER_MODE_BRIGHTNESS) {
            int32_t new_brightness = (int32_t)current_state->brightness + (delta * CONFIG_BRIGHTNESS_STEP);
            if (new_brightness < CONFIG_MIN_BRIGHTNESS) {
                new_brightness = CONFIG_MIN_BRIGHTNESS;
            }
            if (new_brightness > CONFIG_MAX_BRIGHTNESS) {
                new_brightness = CONFIG_MAX_BRIGHTNESS;
            }
            new_state->brightness = (uint16_t)new_brightness;
            LOG_D("Brightness adjusted to %u", new_state->brightness);
        }
        else if (g_current_mode == ENCODER_MODE_TEMPERATURE) {
            float temp_delta = (float)delta * CONFIG_TEMPERATURE_STEP / 255.0f;
            float new_temp = current_state->temperature + temp_delta;
            if (new_temp < 0.0f) {
                new_temp = 0.0f;
            }
            if (new_temp > 1.0f) {
                new_temp = 1.0f;
            }
            new_state->temperature = new_temp;
            LOG_D("Temperature adjusted to %.2f", new_state->temperature);
        }

        lamp_calculate_duty(new_state);
    }

    // 更新按键状态
    g_encoder_button->loop();

    // 检测超长按（重置配对）
    if (g_encoder_button->isPressed()) {
        if (!g_button_was_pressed) {
            g_button_press_start_time = millis();
            g_button_was_pressed = true;
            g_encoder_rotated_during_press = false;
        } else {
            uint32_t press_duration = millis() - g_button_press_start_time;
            if (press_duration >= CONFIG_BTN_RESET_PRESS_MS) {
                if (!g_encoder_rotated_during_press) {
                    LOG_I("RESET: 6s press detected! (rotated_flag=%d)", g_encoder_rotated_during_press);
                    g_button_event = ENCODER_EVENT_BTN_RESET;
                    g_button_was_pressed = false;
                } else {
                    LOG_I("RESET ignored (encoder was rotated during press)");
                    g_button_was_pressed = false;
                }
            }
        }
    } else {
        g_button_was_pressed = false;
    }

    // 切换亮度/色温模式
    if (g_encoder_button->isPressed()) {
        if (g_current_mode != ENCODER_MODE_TEMPERATURE) {
            g_current_mode = ENCODER_MODE_TEMPERATURE;
            LOG_D("Switched to TEMPERATURE mode");
        }
    } else {
        if (g_current_mode != ENCODER_MODE_BRIGHTNESS) {
            g_current_mode = ENCODER_MODE_BRIGHTNESS;
            LOG_D("Switched to BRIGHTNESS mode");
        }
    }

    // 处理按键事件
    if (g_button_event != ENCODER_EVENT_NONE) {
        if (g_button_event == ENCODER_EVENT_BTN_RESET) {
            event = ENCODER_EVENT_BTN_RESET;
        } else {
            memcpy(new_state, current_state, sizeof(lamp_state_t));

            if (g_button_event == ENCODER_EVENT_BTN_CLICK) {
                // 短按：无论本地记录的开关状态如何，都发送开灯指令（防止台灯断电重启后状态不同步）
                LOG_I("Short press: turning on lamp");
                new_state->is_on = true;
                lamp_calculate_duty(new_state);
                event = ENCODER_EVENT_BTN_CLICK;
            }
            else if (g_button_event == ENCODER_EVENT_BTN_LONG_PRESS) {
                // 长按2秒：关灯
                LOG_I("Long press: turning off lamp");
                new_state->is_on = false;
                new_state->duty_ch0 = 0;
                new_state->duty_ch1 = 0;
                event = ENCODER_EVENT_BTN_LONG_PRESS;
            }
        }

        g_button_event = ENCODER_EVENT_NONE;
    }

    return event;
}

encoder_mode_t encoder_get_mode(void) {
    return g_current_mode;
}

void encoder_reset(void) {
    if (g_rotary_encoder != NULL) {
        g_rotary_encoder->setEncoderValue(0);
        g_last_encoder_value = 0;
        LOG_D("Encoder reset");
    }
}

bool encoder_has_activity(void) {
    return g_activity_flag;
}

uint32_t encoder_get_last_activity_time(void) {
    return g_last_activity_time;
}
