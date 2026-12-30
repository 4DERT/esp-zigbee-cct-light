#include "zb_app.h"

#include "esp_attr.h"
#include "esp_check.h"
#include "esp_log.h"
#include "freertos/event_groups.h"
#include "ha/esp_zigbee_ha_standard.h"

#include "led_controller.h"
#include "zb_attr_handlers.h"
#include "zb_clusters_config.h"
#include "zigbee_cct_light_model.h"

static const char *TAG = "zbapp";

#define CONNECTED_BIT BIT0

// Diagnostic state preserved across software resets (like factory_reset / panic)
RTC_NOINIT_ATTR static uint32_t last_zb_reason;
static uint32_t retry_delay_ms = 2000;

static EventGroupHandle_t connected_event_group;

static void bdb_start_top_level_commissioning_cb(uint8_t mode_mask) {
    ESP_RETURN_ON_FALSE(esp_zb_bdb_start_top_level_commissioning(mode_mask) == ESP_OK, , TAG, "Failed to start Zigbee bdb commissioning");
}

static void rejoin_fallback_cb(uint8_t param) {
    // Only trigger re-initialization if the stack's automatic rejoin has not succeeded yet
    if (!appzb_is_connected() && !esp_zb_bdb_is_factory_new()) {
        ESP_LOGW(TAG, "Automatic rejoin did not finish, restarting BDB initialization");
        esp_zb_bdb_start_top_level_commissioning(ESP_ZB_BDB_MODE_INITIALIZATION);
    }
}

static void schedule_commissioning_retry(uint8_t mode_mask) {
    esp_zb_scheduler_alarm((esp_zb_callback_t)bdb_start_top_level_commissioning_cb, mode_mask, retry_delay_ms);
    // Exponential backoff up to 60 seconds
    if (retry_delay_ms < 60000) {
        retry_delay_ms *= 2;
        if (retry_delay_ms > 60000) {
            retry_delay_ms = 60000;
        }
    }
}

void esp_zb_app_signal_handler(esp_zb_app_signal_t *signal_struct) {
    uint32_t *p_sg_p = signal_struct->p_app_signal;
    esp_err_t err_status = signal_struct->esp_err_status;
    esp_zb_app_signal_type_t sig_type = *p_sg_p;
    switch (sig_type) {
    case ESP_ZB_ZDO_SIGNAL_SKIP_STARTUP:
        ESP_LOGI(TAG, "Initialize Zigbee stack");
        esp_zb_bdb_start_top_level_commissioning(ESP_ZB_BDB_MODE_INITIALIZATION);
        break;
    case ESP_ZB_BDB_SIGNAL_DEVICE_FIRST_START:
    case ESP_ZB_BDB_SIGNAL_DEVICE_REBOOT:
        if (err_status == ESP_OK) {
            retry_delay_ms = 2000;
            ESP_LOGI(TAG, "Device started up in%s factory-reset mode (prev reason: 0x%lx)", esp_zb_bdb_is_factory_new() ? "" : " non",
                     last_zb_reason);
            if (esp_zb_bdb_is_factory_new()) {
                ESP_LOGI(TAG, "Start network steering");
                esp_zb_bdb_start_top_level_commissioning(ESP_ZB_BDB_MODE_NETWORK_STEERING);
            } else {
                ESP_LOGI(TAG, "Device rebooted");
                xEventGroupSetBits(connected_event_group, CONNECTED_BIT);
            }
        } else {
            last_zb_reason = 0x1000 | (sig_type & 0xFF);
            xEventGroupClearBits(connected_event_group, CONNECTED_BIT);
            ESP_LOGW(TAG, "%s failed with status: %s, retrying in %lu ms", esp_zb_zdo_signal_to_string(sig_type), esp_err_to_name(err_status),
                     retry_delay_ms);
            schedule_commissioning_retry(ESP_ZB_BDB_MODE_INITIALIZATION);
        }
        break;

    case ESP_ZB_BDB_SIGNAL_STEERING:
        if (err_status == ESP_OK) {
            retry_delay_ms = 2000;
            // ... your existing log ...
            xEventGroupSetBits(connected_event_group, CONNECTED_BIT);
        } else {
            ESP_LOGI(TAG, "Network steering failed (status: %d), retrying in %lu ms", err_status, retry_delay_ms);
            schedule_commissioning_retry(ESP_ZB_BDB_MODE_NETWORK_STEERING);
        }
        break;

    case ESP_ZB_ZDO_SIGNAL_LEAVE: {
        esp_zb_zdo_signal_leave_params_t *leave_params = (esp_zb_zdo_signal_leave_params_t *)esp_zb_app_signal_get_params(p_sg_p);

        xEventGroupClearBits(connected_event_group, CONNECTED_BIT);

        if (!leave_params) {
            // Never wipe NVS if leave parameters are missing
            last_zb_reason = 0x2000;
            ESP_LOGW(TAG, "ZDO Leave received with NULL params - attempting rejoin instead of factory reset");
            esp_zb_scheduler_alarm(rejoin_fallback_cb, 0, 10000);
            break;
        }

        if (leave_params->leave_type == ESP_ZB_NWK_LEAVE_TYPE_REJOIN) {
            last_zb_reason = 0x2001;
            ESP_LOGI(TAG, "Leave with Rejoin requested. Preserving NVS and scheduling fallback check...");
            esp_zb_scheduler_alarm(rejoin_fallback_cb, 0, 10000);
        } else {
            last_zb_reason = 0x2002;
            ESP_LOGW(TAG, "Leave without Rejoin received (type=%d) - factory resetting!", leave_params->leave_type);
            zcctlm_clear_nvs();
            esp_zb_factory_reset();
        }
        break;
    }
#if USE_DEEP_SLEEP
    case ESP_ZB_COMMON_SIGNAL_CAN_SLEEP:
        ESP_LOGV(TAG, "Zigbee can sleep");
        break;
#endif
    default:
        ESP_LOGI(TAG, "ZDO signal: %s (0x%x), status: %s", esp_zb_zdo_signal_to_string(sig_type), sig_type, esp_err_to_name(err_status));
        break;
    }
}

esp_err_t zb_action_handler(esp_zb_core_action_callback_id_t callback_id, const void *message) {
    esp_err_t ret = ESP_OK;
    switch (callback_id) {
    case ESP_ZB_CORE_SET_ATTR_VALUE_CB_ID:
        ret = zb_attribute_handler((esp_zb_zcl_set_attr_value_message_t *)message);
        break;

    default:
        ESP_LOGW(TAG, "(zb_action_handler) -> Receive Zigbee action(0x%x) callback", callback_id);
        break;
    }
    return ret;
}

static void esp_zb_task(void *pvParameters) {
    /* initialize Zigbee stack with Zigbee end-device config */
    // esp_zb_cfg_t zb_nwk_cfg = ESP_ZB_ZED_CONFIG();
    esp_zb_cfg_t zb_nwk_cfg = ESP_ZB_ZED_CONFIG();
    zb_nwk_cfg.nwk_cfg.zed_cfg.ed_timeout = ESP_ZB_ED_AGING_TIMEOUT_256MIN;
    zb_nwk_cfg.nwk_cfg.zed_cfg.keep_alive = 3000; // Poll every 3 s
#if USE_DEEP_SLEEP
    esp_zb_sleep_enable(true);
#endif
    esp_zb_init(&zb_nwk_cfg);

    // Endpoint
    esp_zb_cluster_list_t *cluster_list = zb_create_cluster_list();
    esp_zb_ep_list_t *ep_list = esp_zb_ep_list_create();

    esp_zb_endpoint_config_t ep_cfg = {
        .endpoint = HA_ESP_LIGHT_ENDPOINT,
        .app_profile_id = ESP_ZB_AF_HA_PROFILE_ID,
        .app_device_id = ESP_ZB_HA_ON_OFF_LIGHT_DEVICE_ID,
        .app_device_version = 4,
    };
    esp_zb_ep_list_add_ep(ep_list, cluster_list, ep_cfg);

    esp_zb_device_register(ep_list);
    esp_zb_core_action_handler_register(zb_action_handler);
    esp_zb_set_primary_network_channel_set(ESP_ZB_PRIMARY_CHANNEL_MASK);

    ESP_ERROR_CHECK(esp_zb_start(false));
    esp_zb_stack_main_loop();
}

// public
void appzb_init() {
    connected_event_group = xEventGroupCreate();

    esp_zb_platform_config_t config = {
        .radio_config = ESP_ZB_DEFAULT_RADIO_CONFIG(),
        .host_config = ESP_ZB_DEFAULT_HOST_CONFIG(),
    };

    /* load Zigbee platform config to initialization */
    ESP_ERROR_CHECK(esp_zb_platform_config(&config));

    xTaskCreate(esp_zb_task, "Zigbee_main", 8192, NULL, 5, NULL);
}

bool appzb_is_connected() {
    EventBits_t bits = xEventGroupGetBits(connected_event_group);
    return (bits & CONNECTED_BIT) != 0;
}

void appzb_wait_until_connected() { xEventGroupWaitBits(connected_event_group, CONNECTED_BIT, false, true, portMAX_DELAY); }

void appzb_factory_reset() {
    ESP_LOGI(TAG, "Factory resetting Zigbee stack, device will reboot!");
    zcctlm_clear_nvs();
    esp_zb_factory_reset();
}