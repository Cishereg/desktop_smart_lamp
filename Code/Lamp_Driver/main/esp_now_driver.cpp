/**
 * @file esp_now_driver.cpp
 * @brief 驱动器ESP-NOW通信模块实现（断电重启自动重认控制器 + 修复ESP32-C2格式警告编译错误）
 */

#include "esp_now_driver.h"
#include "led_controller.h"
#include "config.h"
#include <Arduino.h>
#include <WiFi.h>
#include <esp_wifi.h>
#include <string.h>

#define MAX_CONTROLLERS 3  // 最多支持3个控制器

typedef struct {
    uint8_t mac[6];
    uint8_t channel;
    bool is_active;
} controller_info_t;

static controller_info_t g_controllers[MAX_CONTROLLERS] = {};
static uint8_t g_controller_count = 0;
static esp_now_peer_info_t g_peer_info = {};

static void print_mac(const uint8_t *mac) {
    Serial.printf("%02X:%02X:%02X:%02X:%02X:%02X",
                  mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
}

static bool mac_equal(const uint8_t *mac1, const uint8_t *mac2) {
    return memcmp(mac1, mac2, 6) == 0;
}

static int find_controller_index(const uint8_t *mac) {
    for (int i = 0; i < MAX_CONTROLLERS; i++) {
        if (g_controllers[i].is_active && mac_equal(g_controllers[i].mac, mac)) {
            return i;
        }
    }
    return -1;
}

void espnow_driver_on_data_sent(const esp_now_send_info_t *tx_info, esp_now_send_status_t status) {
    const uint8_t *mac_addr = tx_info ? tx_info->des_addr : nullptr;
    if (status == ESP_NOW_SEND_SUCCESS) {
        LOG_D("Send OK to ");
        print_mac(mac_addr);
        Serial.println();
    } else {
        LOG_W("Send FAIL to ");
        print_mac(mac_addr);
        Serial.println();
    }
}

void espnow_driver_on_data_recv(const esp_now_recv_info_t *recv_info, const uint8_t *data, int len) {
    if (recv_info == nullptr || data == NULL || len < 1) {
        return;
    }

    const uint8_t *mac_addr = recv_info->src_addr;
    uint8_t msg_type = data[0];

    if (msg_type == MSG_TYPE_PAIRING) {
        if (len < (int)sizeof(pairing_message_t)) {
            LOG_W("Invalid pairing message size: %d", len);
            return;
        }

        pairing_message_t *pairing_msg = (pairing_message_t *)data;
        if (pairing_msg->device_id == DEVICE_ID_CONTROLLER) {
            LOG_I("=== Pairing Request Received ===");
            LOG_I("Controller MAC (from message body): ");
            print_mac(pairing_msg->mac_addr);
            Serial.printf("\nController Channel: %d\n", (int)pairing_msg->channel);

            if (espnow_driver_add_controller(pairing_msg->mac_addr, pairing_msg->channel)) {
                LOG_I("Controller added successfully, sending response...");
                if (espnow_driver_send_pairing_response(pairing_msg->mac_addr, pairing_msg->channel)) {
                    LOG_I("Pairing response sent successfully");
                } else {
                    LOG_E("Failed to send pairing response");
                }
            } else {
                LOG_E("Failed to add controller");
            }
        } else {
            LOG_W("Pairing request from unknown device type: %d", (int)pairing_msg->device_id);
        }
    }
    else if (msg_type == MSG_TYPE_DATA) {
        if (len < (int)sizeof(data_message_t)) {
            LOG_W("Invalid data message size: %d", len);
            return;
        }

        data_message_t *data_msg = (data_message_t *)data;

        // 台灯断电重启后内存中的控制器列表为空：收到来自旋钮控制器的控制包时自动重新注册
        if (find_controller_index(data_msg->sender_mac) < 0 &&
            data_msg->device_id == DEVICE_ID_CONTROLLER) {
            LOG_I("Auto re-registering controller after driver reboot");
            espnow_driver_add_controller(data_msg->sender_mac, (uint8_t)WiFi.channel());
        }

        if (find_controller_index(data_msg->sender_mac) >= 0) {
            LOG_D("Command received: %d, seq: %d", (int)data_msg->command, (int)data_msg->seq_num);
            espnow_driver_handle_command(
                (command_type_t)data_msg->command,
                &data_msg->lamp_state,
                data_msg->sender_mac
            );
        } else {
            LOG_W("Command from unpaired controller (callback MAC): ");
            print_mac(mac_addr);
            Serial.printf(", sender_mac: ");
            print_mac(data_msg->sender_mac);
            Serial.println();
        }
    }
}

bool espnow_driver_init(void) {
    LOG_I("Initializing ESP-NOW driver...");
    WiFi.mode(WIFI_STA);
    WiFi.STA.begin();

    LOG_I("Driver MAC: %s", WiFi.macAddress().c_str());
    LOG_I("WiFi channel: %ld", (long)WiFi.channel());

    if (esp_now_init() != ESP_OK) {
        LOG_E("ESP-NOW init failed");
        return false;
    }

    esp_now_register_send_cb(espnow_driver_on_data_sent);
    esp_now_register_recv_cb(espnow_driver_on_data_recv);

    LOG_I("ESP-NOW driver initialized successfully");
    return true;
}

bool espnow_driver_add_controller(const uint8_t *controller_mac, uint8_t channel) {
    if (controller_mac == NULL) return false;

    int index = find_controller_index(controller_mac);
    if (index >= 0) {
        LOG_I("Controller already paired");
        return true;
    }

    index = -1;
    for (int i = 0; i < MAX_CONTROLLERS; i++) {
        if (!g_controllers[i].is_active) {
            index = i;
            break;
        }
    }

    if (index < 0) {
        LOG_E("Controller list full");
        return false;
    }

    esp_now_del_peer(controller_mac);
    memset(&g_peer_info, 0, sizeof(esp_now_peer_info_t));
    memcpy(g_peer_info.peer_addr, controller_mac, 6);
    g_peer_info.channel = channel;
    g_peer_info.encrypt = false;

    esp_err_t result = esp_now_add_peer(&g_peer_info);
    if (result != ESP_OK) {
        LOG_E("Failed to add peer: 0x%x", (unsigned int)result);
        return false;
    }

    memcpy(g_controllers[index].mac, controller_mac, 6);
    g_controllers[index].channel = channel;
    g_controllers[index].is_active = true;
    g_controller_count++;

    LOG_I("Controller added successfully [%d/%d]", (int)g_controller_count, MAX_CONTROLLERS);
    return true;
}

bool espnow_driver_send_pairing_response(const uint8_t *controller_mac, uint8_t controller_channel) {
    if (controller_mac == NULL) return false;

    pairing_message_t pairing_msg;
    memset(&pairing_msg, 0, sizeof(pairing_msg));
    pairing_msg.msg_type = MSG_TYPE_PAIRING;
    pairing_msg.device_id = DEVICE_ID_DRIVER;
    WiFi.macAddress(pairing_msg.mac_addr);
    pairing_msg.channel = (uint8_t)WiFi.channel();
    pairing_msg.timestamp = millis();

    bool send_success = false;
    for (int i = 0; i < 3; i++) {
        esp_err_t result = esp_now_send(controller_mac, (uint8_t *)&pairing_msg, sizeof(pairing_msg));
        if (result == ESP_OK) {
            send_success = true;
            break;
        }
        LOG_W("Pairing response send failed (attempt %d/3): 0x%x", i + 1, (unsigned int)result);
        delay(100);
    }

    if (!send_success) {
        LOG_E("Failed to send pairing response after 3 attempts");
        return false;
    }
    return true;
}

bool espnow_driver_send_state_response(const uint8_t *controller_mac, const lamp_state_t *state) {
    if (controller_mac == NULL || state == NULL) return false;

    data_message_t data_msg;
    memset(&data_msg, 0, sizeof(data_msg));
    data_msg.msg_type = MSG_TYPE_DATA;
    data_msg.device_id = DEVICE_ID_DRIVER;
    data_msg.command = CMD_STATE_RESPONSE;
    data_msg.seq_num = 0;
    memcpy(&data_msg.lamp_state, state, sizeof(lamp_state_t));

    esp_err_t result = esp_now_send(controller_mac, (uint8_t *)&data_msg, sizeof(data_msg));
    if (result != ESP_OK) {
        LOG_E("Failed to send state response: 0x%x", (unsigned int)result);
        return false;
    }
    return true;
}

bool espnow_driver_is_paired_with(const uint8_t *controller_mac) {
    if (controller_mac == NULL) return false;
    return (find_controller_index(controller_mac) >= 0);
}

void espnow_driver_handle_command(command_type_t cmd, const lamp_state_t *state, const uint8_t *controller_mac) {
    lamp_state_t current_state;

    switch (cmd) {
        case CMD_POWER_ON:
            LOG_I("Command: POWER ON");
            led_ctrl_power_on(state != NULL ? state : NULL);
            break;

        case CMD_POWER_OFF:
            LOG_I("Command: POWER OFF");
            led_ctrl_power_off();
            break;

        case CMD_SET_LAMP_STATE:
            LOG_I("Command: SET STATE (brightness=%u, temp=%.2f)",
                  (unsigned int)state->brightness, (double)state->temperature);
            led_ctrl_set_state(state);
            break;

        default:
            LOG_W("Unknown command: %d", (int)cmd);
            return;
    }

    if (led_ctrl_get_current_state(&current_state)) {
        espnow_driver_send_state_response(controller_mac, &current_state);
    }
}
