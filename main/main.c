#include "driver/gpio.h"
#if CONFIG_SYS_TEMP_SENSOR_ENABLE
#include "driver/temperature_sensor.h"
#endif /* CONFIG_SYS_TEMP_SENSOR_ENABLE */
#include "esp_app_desc.h"
#include "esp_attr.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/timers.h"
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
    {                                                                                                                  \
        relay_timer_##r =                                                                                              \
            xTimerCreate("Relay" #r, pdMS_TO_TICKS(CONFIG_RELAY_PULSE_DURATION), pdFALSE, 0, RelayTimerCallback);      \
        assert(relay_timer_##r != NULL);                                                                               \
    }
#define RELAY_PULSE(r)                                                                                                 \
    {                                                                                                                  \
        RELAY_ON(r);                                                                                                   \
        xTimerStart(RELAY_GET_TIMER(r), 0);                                                                            \
    }

#define OPEN_CLOSE_RELAY 2

#define IS_IN_ACTIVE_1() (gpio_get_level(IN1_PIN) == 0)
#define IS_IN_ACTIVE_2() (gpio_get_level(IN2_PIN) == 0)

#define INVERT_INPUTS    0

#if INVERT_INPUTS
#define IS_GATE_CLOSED() (!IS_IN_ACTIVE_1() && IS_IN_ACTIVE_2())
#define IS_GATE_OPENED() (IS_IN_ACTIVE_1() && !IS_IN_ACTIVE_2())
#else
#define IS_GATE_CLOSED() (IS_IN_ACTIVE_1() && !IS_IN_ACTIVE_2())
#define IS_GATE_OPENED() (!IS_IN_ACTIVE_1() && IS_IN_ACTIVE_2())
#endif /* INVERT_INPUTS */

#define STATE_EVENT_INPUT_CHANGED BIT0

/* Time to wait for the mechanical gate contacts to stop bouncing before the
 * new state is sampled. Tune to your sensor (20-100 ms is typical). */
#define INPUT_DEBOUNCE_MS 80

typedef struct
{
#if CONFIG_SYS_TEMP_SENSOR_ENABLE
    float temp;           /*! SoC temperature */
#endif                    /* CONFIG_SYS_TEMP_SENSOR_ENABLE */
    uint32_t reconn_cntr; /*! Reconnect counter */
    char ip_addr[16];     /*! IP address string */
} sys_info_t;

typedef struct 
{
    uint32_t open_count;
    uint32_t close_count;
    TickType_t last_open_time;
    TickType_t last_close_time;
} state_info_t;

static TimerHandle_t led_timer              = NULL;
static EventGroupHandle_t state_event_group = NULL;
static const char *TAG                      = "MAIN";
static sys_info_t sys_info                  = {
#if CONFIG_SYS_TEMP_SENSOR_ENABLE
    .temp = -273.F,
#endif /* CONFIG_SYS_TEMP_SENSOR_ENABLE */
    .reconn_cntr = 0,
    .ip_addr     = {'\0'}
};
static state_info_t state_info = {
    .open_count = 0,
    .close_count = 0,
    .last_open_time = 0,
    .last_close_time = 0
};
RELAY_TIMER_DEFINE(1);
RELAY_TIMER_DEFINE(2);

void LedTimerCallback(TimerHandle_t xTimer);
void RelayTimerCallback(TimerHandle_t xTimer);
int32_t SendState(void);
int32_t SendSysInfo(sys_info_t *sys_info);

static void IRAM_ATTR input_gpio_isr_handler(void *arg)
{
    BaseType_t higher_priority_task_woken = pdFALSE;

    /* Do not sample GPIOs here: during contact bounce levels are unstable.
     * Just wake the main task; it debounces and samples the stable state. */
    if (state_event_group != NULL)
    {
        xEventGroupSetBitsFromISR(state_event_group, STATE_EVENT_INPUT_CHANGED, &higher_priority_task_woken);
    }

    if (higher_priority_task_woken != pdFALSE)
    {
        portYIELD_FROM_ISR();
    }
}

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

void gate_set(bool open)
{
    if (open && IS_GATE_CLOSED())
    {
        ESP_LOGI(TAG, "Open gate");
        RELAY_PULSE(OPEN_CLOSE_RELAY);
    }
    else if (!open && IS_GATE_OPENED())
    {
        ESP_LOGI(TAG, "Close gate");
        RELAY_PULSE(OPEN_CLOSE_RELAY);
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
    assert(led_timer != NULL);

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
    io_conf.intr_type    = GPIO_INTR_ANYEDGE;
    io_conf.mode         = GPIO_MODE_INPUT;
    io_conf.pin_bit_mask = (1ULL << IN1_PIN) | (1ULL << IN2_PIN);
    io_conf.pull_down_en = 0;
    io_conf.pull_up_en   = 1;
    gpio_config(&io_conf);

    if (state_event_group == NULL)
    {
        state_event_group = xEventGroupCreate();
        if (state_event_group == NULL)
        {
            ESP_LOGE(TAG, "Failed to create state_event_group");
        }
    }

    esp_err_t isr_ret = gpio_install_isr_service(0);
    if (isr_ret != ESP_OK && isr_ret != ESP_ERR_INVALID_STATE)
    {
        ESP_ERROR_CHECK(isr_ret);
    }
    ESP_ERROR_CHECK(gpio_isr_handler_add(IN1_PIN, input_gpio_isr_handler, (void *) (uintptr_t) IN1_PIN));
    ESP_ERROR_CHECK(gpio_isr_handler_add(IN2_PIN, input_gpio_isr_handler, (void *) (uintptr_t) IN2_PIN));

    /* Initialize WiFi */
    esp_err_t wifi_ret = WifiServiceInit();
    if (wifi_ret != ESP_OK)
    {
        ESP_LOGE(TAG, "WiFi service initialization failed: %s", esp_err_to_name(wifi_ret));

        // TODO
    }

    while (true)
    {
        EventBits_t bits = xEventGroupWaitBits(
            state_event_group, STATE_EVENT_INPUT_CHANGED, pdTRUE, pdFALSE, pdMS_TO_TICKS(100)
        );

        if (bits & STATE_EVENT_INPUT_CHANGED)
        {
            /* Debounce: wait until bouncing stops, then consume any extra
             * edges that arrived during the settling window. */
            vTaskDelay(pdMS_TO_TICKS(INPUT_DEBOUNCE_MS));
            xEventGroupClearBits(state_event_group, STATE_EVENT_INPUT_CHANGED);

            if (IS_GATE_OPENED())
            {
                state_info.open_count++;
                state_info.last_open_time = xTaskGetTickCount();
            }
            else if (IS_GATE_CLOSED())
            {
                state_info.close_count++;
                state_info.last_close_time = xTaskGetTickCount();
            }
        }

        /* Send state on change or timeout */
        if ((bits & STATE_EVENT_INPUT_CHANGED) ||
            (state_info_tick + pdMS_TO_TICKS(CONFIG_STATE_SENDING_PERIOD) < xTaskGetTickCount()))
        {
            SendState();
            state_info_tick = xTaskGetTickCount();
        }

#if CONFIG_SYS_SENDING_PERIOD
        /* System information sending */
        if (WifiServiceIsConnected() &&
            (sys_info_tick + pdMS_TO_TICKS(CONFIG_SYS_SENDING_PERIOD) < xTaskGetTickCount()))
        {
#if CONFIG_SYS_TEMP_SENSOR_ENABLE
            esp_err_t temp_ret = temperature_sensor_get_celsius(temp_sensor, &sys_info.temp);
            if (temp_ret != ESP_OK)
            {
                ESP_LOGW(TAG, "Failed to read temperature sensor: %s", esp_err_to_name(temp_ret));
            }
#endif /* CONFIG_SYS_TEMP_SENSOR_ENABLE */

            if (SendSysInfo(&sys_info) > 0)
            {
                LED_BLINK();
            }

            sys_info_tick = xTaskGetTickCount();
        }
#endif /* CONFIG_SYS_SENDING_PERIOD */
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

    cJSON_AddNumberToObject(message, "opened", IS_GATE_OPENED() ? 1 : 0);
    cJSON_AddNumberToObject(message, "closed", IS_GATE_CLOSED() ? 1 : 0);
    cJSON_AddBoolToObject(message, "in1", IS_IN_ACTIVE_1());
    cJSON_AddBoolToObject(message, "in2", IS_IN_ACTIVE_2());
    cJSON_AddNumberToObject(message, "open_counter", state_info.open_count);
    cJSON_AddNumberToObject(message, "close_counter", state_info.close_count);

    char *msg_to_send = cJSON_PrintUnformatted(message);
    if (msg_to_send == NULL)
    {
        ESP_LOGE(TAG, "Failed to serialize state JSON (OOM)");
        cJSON_Delete(message);
        return -1;
    }

    if (MQTT_Send("state", msg_to_send) == MQTT_SERVICE_OK)
    {
        retval = (int32_t) strlen(msg_to_send);
    }

    free(msg_to_send);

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
    cJSON_AddStringToObject(message, "app", app_desc->version);
    cJSON_AddStringToObject(message, "idf", esp_get_idf_version());
    
    /* Calculate lifetime in days, hours, minutes, and seconds */
    uint32_t lifetime_seconds = pdTICKS_TO_MS(xTaskGetTickCount()) / 1000;
    uint32_t days = lifetime_seconds / 86400;
    uint32_t hours = (lifetime_seconds % 86400) / 3600;
    uint32_t minutes = (lifetime_seconds % 3600) / 60;
    uint32_t seconds = lifetime_seconds % 60;
    char lifetime_str[32];
    snprintf(lifetime_str, sizeof(lifetime_str), "%lud %luh %lum %lus", days, hours, minutes, seconds);
    cJSON_AddStringToObject(message, "lifetime", lifetime_str);

    cJSON_AddNumberToObject(message, "recon", WifiServiceGetReconnectCounter());
#if CONFIG_SYS_TEMP_SENSOR_ENABLE
    cJSON_AddNumberToObject(message, "temp", roundf(sys_info->temp));
#endif /* CONFIG_SYS_TEMP_SENSOR_ENABLE */
    WifiServiceGetIpAddress(sys_info->ip_addr, sizeof(sys_info->ip_addr));
    cJSON_AddStringToObject(message, "ip", sys_info->ip_addr);

    /* Get WiFi RSSI */
    wifi_ap_record_t ap_info;
    if (esp_wifi_sta_get_ap_info(&ap_info) == ESP_OK)
    {
        cJSON_AddNumberToObject(message, "rssi", ap_info.rssi);
    }
    else
    {
        cJSON_AddNumberToObject(message, "rssi", 0);
    }

    switch (esp_reset_reason())
    {
    case ESP_RST_POWERON:
        cJSON_AddStringToObject(message, "reset_reason", "poweron");
        break;
    case ESP_RST_SW:
        cJSON_AddStringToObject(message, "reset_reason", "software");
        break;
    case ESP_RST_WDT:
    case ESP_RST_TASK_WDT:
    case ESP_RST_INT_WDT:
        cJSON_AddStringToObject(message, "reset_reason", "watchdog");
        break;
    case ESP_RST_PANIC:
        cJSON_AddStringToObject(message, "reset_reason", "panic");
        break;
    default:
        cJSON_AddStringToObject(message, "reset_reason", "unknown");
        break;
    }

    char *msg_to_send = cJSON_PrintUnformatted(message);
    if (msg_to_send == NULL)
    {
        ESP_LOGE(TAG, "Failed to serialize sys info JSON (OOM)");
        cJSON_Delete(message);
        return -1;
    }

    if (MQTT_Send("sys", msg_to_send) == MQTT_SERVICE_OK)
    {
        retval = (int32_t) strlen(msg_to_send);
    }

    free(msg_to_send);

    cJSON_Delete(message);
#endif /* CONFIG_MQTT_EN */

    return retval;
}
