#include "driver/gpio.h"
#if CONFIG_SYS_TEMP_SENSOR_ENABLE
#include "driver/temperature_sensor.h"
#endif /* CONFIG_SYS_TEMP_SENSOR_ENABLE */
#include "esp_app_desc.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "nvs_flash.h"
#include <math.h>
#include <string.h>
#if CONFIG_MQTT_EN
#include "cJSON.h"
#include "mqtt_service.h"
#endif /* CONFIG_MQTT_EN */
#include "wifi_service.h"

#define LED_PIN  GPIO_NUM_10
#define K1_PIN   GPIO_NUM_6
#define K2_PIN   GPIO_NUM_7
#define IN1_PIN  GPIO_NUM_1
#define IN2_PIN  GPIO_NUM_0

#define LED_ON() gpio_set_level(LED_PIN, 1)
#define LED_BLINK()                                                                                                    \
    {                                                                                                                  \
        LED_ON();                                                                                                      \
        xTimerStart(led_timer, 0);                                                                                     \
    }
#define LED_OFF()             gpio_set_level(LED_PIN, 0)

#define K_ON_1()              gpio_set_level(K1_PIN, 1)
#define K_ON_2()              gpio_set_level(K2_PIN, 1)
#define K_OFF_1()             gpio_set_level(K1_PIN, 0)
#define K_OFF_2()             gpio_set_level(K2_PIN, 0)

#define RELAY_TIMER_DEFINE(r) static TimerHandle_t relay_timer_##r = NULL
#define RELAY_GET_TIMER(r)    relay_timer_##r
#define RELAY_ON(r)           K_ON_##r()
#define RELAY_OFF(r)          K_OFF_##r()
#define RELAY_TIMER_CREATE(r)                                                                                          \
    relay_timer_##r =                                                                                                  \
        xTimerCreate("Relay" #r, pdMS_TO_TICKS(CONFIG_RELAY_PULSE_DURATION), pdFALSE, 0, RelayTimerCallback)
#define RELAY_PULSE(r)                                                                                                 \
    {                                                                                                                  \
        RELAY_ON(r);                                                                                                   \
        xTimerStart(RELAY_GET_TIMER(r), 0);                                                                            \
    }

#define IS_IN_ACTIVE_1() (gpio_get_level(IN1_PIN) == 0)
#define IS_IN_ACTIVE_2() (gpio_get_level(IN2_PIN) == 0)

typedef struct
{
#if CONFIG_SYS_TEMP_SENSOR_ENABLE
    float temp;           /*! SoC temperature */
#endif                    /* CONFIG_SYS_TEMP_SENSOR_ENABLE */
    uint32_t reconn_cntr; /*! Reconnect counter */
    bool connected;       /*! Connected */
    char ip_addr[16];     /*! IP address string */
} sys_info_t;

static TimerHandle_t led_timer = NULL;
static const char *TAG         = "MAIN";
static sys_info_t sys_info     = {
#if CONFIG_SYS_TEMP_SENSOR_ENABLE
    .temp = -273.F,
#endif /* CONFIG_SYS_TEMP_SENSOR_ENABLE */
    .reconn_cntr = 0,
    .connected   = false,
    .ip_addr     = {'\0'}
};
RELAY_TIMER_DEFINE(1);
RELAY_TIMER_DEFINE(2);

void LedTimerCallback(TimerHandle_t xTimer);
void RelayTimerCallback(TimerHandle_t xTimer);
int32_t SendState(void);
int32_t SendSysInfo(sys_info_t *sys_info);

void relay_pulse(uint8_t relay_num)
{
    if (relay_num == 1)
    {
        RELAY_PULSE(1);
    }
    else if (relay_num == 2)
    {
        RELAY_PULSE(2);
    }
}

void app_main(void)
{
#if CONFIG_SYS_SENDING_PERIOD
    TickType_t sys_info_tick = xTaskGetTickCount();
#endif /* CONFIG_SYS_SENDING_PERIOD */
    TickType_t state_info_tick = xTaskGetTickCount();

    /* Initialize NVS */
    esp_err_t ret              = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND)
    {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);

#if CONFIG_SYS_TEMP_SENSOR_ENABLE
    temperature_sensor_handle_t temp_sensor        = NULL;
    temperature_sensor_config_t temp_sensor_config = TEMPERATURE_SENSOR_CONFIG_DEFAULT(10, 50);
    ESP_ERROR_CHECK(temperature_sensor_install(&temp_sensor_config, &temp_sensor));

    ESP_LOGI(TAG, "Enable temperature sensor");
    ESP_ERROR_CHECK(temperature_sensor_enable(temp_sensor));
#endif /* CONFIG_SYS_TEMP_SENSOR_ENABLE */

    /* Create LED timer */
    led_timer = xTimerCreate("LED", pdMS_TO_TICKS(10), pdFALSE, 0, LedTimerCallback);

    /* Create relay timers */
    RELAY_TIMER_CREATE(1);
    RELAY_TIMER_CREATE(2);

    /* LED Config */
    gpio_config_t io_conf = {};
    io_conf.intr_type     = GPIO_INTR_DISABLE;
    io_conf.mode          = GPIO_MODE_OUTPUT;
    io_conf.pin_bit_mask  = (1ULL << LED_PIN);
    io_conf.pull_down_en  = 0;
    io_conf.pull_up_en    = 0;
    gpio_config(&io_conf);
    LED_OFF();

    /* Relays config */
    RELAY_OFF(1);
    RELAY_OFF(2);

    io_conf.intr_type    = GPIO_INTR_DISABLE;
    io_conf.mode         = GPIO_MODE_OUTPUT;
    io_conf.pin_bit_mask = (1ULL << K1_PIN) | (1ULL << K2_PIN);
    io_conf.pull_down_en = 0;
    io_conf.pull_up_en   = 0;
    gpio_config(&io_conf);

    /* Inputs config */
    io_conf.intr_type    = GPIO_INTR_DISABLE;
    io_conf.mode         = GPIO_MODE_INPUT;
    io_conf.pin_bit_mask = (1ULL << IN1_PIN) | (1ULL << IN2_PIN);
    io_conf.pull_down_en = 0;
    io_conf.pull_up_en   = 1;
    gpio_config(&io_conf);

    /* Initialize WiFi */
    esp_err_t wifi_ret = WifiServiceInit();
    if (wifi_ret != ESP_OK)
    {
        ESP_LOGE(TAG, "WiFi service initialization failed: %s", esp_err_to_name(wifi_ret));

        // TODO
    }

    while (true)
    {
#if CONFIG_SYS_SENDING_PERIOD
        /* System information sending */
        if (WifiServiceIsConnected() &&
            (sys_info_tick + pdMS_TO_TICKS(CONFIG_SYS_SENDING_PERIOD) < xTaskGetTickCount()))
        {
#if CONFIG_SYS_TEMP_SENSOR_ENABLE
            ESP_ERROR_CHECK(temperature_sensor_get_celsius(temp_sensor, &sys_info.temp));
#endif /* CONFIG_SYS_TEMP_SENSOR_ENABLE */

            if (SendSysInfo(&sys_info) > 0)
            {
                LED_BLINK();
            }

            sys_info_tick = xTaskGetTickCount();
        }
#endif /* CONFIG_SYS_SENDING_PERIOD */

        if (state_info_tick + pdMS_TO_TICKS(CONFIG_STATE_SENDING_PERIOD) < xTaskGetTickCount())
        {
            SendState();
            state_info_tick = xTaskGetTickCount();
        }

        vTaskDelay(pdMS_TO_TICKS(10));
    }
}

void LedTimerCallback(TimerHandle_t xTimer)
{
    LED_OFF();
}

void RelayTimerCallback(TimerHandle_t xTimer)
{
    if (xTimer == RELAY_GET_TIMER(1))
    {
        RELAY_OFF(1);
    }
    else if (xTimer == RELAY_GET_TIMER(2))
    {
        RELAY_OFF(2);
    }
}

int32_t SendState(void)
{
    int32_t retval = -1;

#if CONFIG_MQTT_EN
    /* Construct JSON method object */
    cJSON *message = cJSON_CreateObject();
    if (message == NULL)
    {
        return -1;
    }

    cJSON_AddBoolToObject(message, "in1", IS_IN_ACTIVE_1());
    cJSON_AddBoolToObject(message, "in2", IS_IN_ACTIVE_2());

    char *msg_to_send = cJSON_PrintUnformatted(message);

    if (MQTT_Send("sys", msg_to_send) == MQTT_SERVICE_OK)
    {
        retval = strlen(msg_to_send);
    }

    if (msg_to_send != NULL)
    {
        free(msg_to_send);
    }

    cJSON_Delete(message);
#endif /* CONFIG_MQTT_EN */

    return retval;
}

/**
 * @brief Sends JSON with system information
 *
 * @return int32_t
 */
int32_t SendSysInfo(sys_info_t *sys_info)
{
    int32_t retval = -1;

#if CONFIG_MQTT_EN
    /* Construct JSON method object */
    cJSON *message = cJSON_CreateObject();
    if (message == NULL)
    {
        return -1;
    }

    const esp_app_desc_t *app_desc = esp_app_get_description();
    cJSON_AddStringToObject(message, "AppVer", app_desc->version);
    cJSON_AddStringToObject(message, "IdfVer", esp_get_idf_version());
    cJSON_AddNumberToObject(message, "LifeTime", pdTICKS_TO_MS(xTaskGetTickCount()) / 1000);
    cJSON_AddNumberToObject(message, "ResetReason", esp_reset_reason());
    cJSON_AddNumberToObject(message, "ReconnCntr", WifiServiceGetReconnectCounter());
#if CONFIG_SYS_TEMP_SENSOR_ENABLE
    cJSON_AddNumberToObject(message, "Temp", roundf(sys_info->temp));
#endif /* CONFIG_SYS_TEMP_SENSOR_ENABLE */
    cJSON_AddStringToObject(message, "IP", sys_info->ip_addr);

    /* Get WiFi RSSI */
    wifi_ap_record_t ap_info;
    ESP_ERROR_CHECK(esp_wifi_sta_get_ap_info(&ap_info));
    cJSON_AddNumberToObject(message, "WiFiRSSI", ap_info.rssi);

    char *msg_to_send = cJSON_PrintUnformatted(message);

    if (MQTT_Send("sys", msg_to_send) == MQTT_SERVICE_OK)
    {
        retval = strlen(msg_to_send);
    }

    if (msg_to_send != NULL)
    {
        free(msg_to_send);
    }

    cJSON_Delete(message);
#endif /* CONFIG_MQTT_EN */

    return retval;
}
