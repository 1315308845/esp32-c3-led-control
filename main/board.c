/* board.c - Board-specific hooks */

/*
 * SPDX-FileCopyrightText: 2017 Intel Corporation
 * SPDX-FileContributor: 2018-2021 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdio.h>

#include "driver/gpio.h"
#include "esp_log.h"
#include "board.h"

//新增
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"

//新增光控灯
#include "esp_adc/adc_oneshot.h"

static QueueHandle_t led_queue = NULL;
static TaskHandle_t led_task_handle = NULL;

typedef struct {
    uint8_t pin;   // GPIO 引脚号
    uint8_t onoff; // 开关状态 (LED_ON / LED_OFF)
} led_msg_t;

#define TAG "BOARD"

struct _led_state led_state[3] = {
    { LED_OFF, LED_OFF, LED_R, "red"   },
    { LED_OFF, LED_OFF, LED_G, "green" },
    { LED_OFF, LED_OFF, LED_B, "blue"  },
};

/*....................................................光敏传感器相关定义begin..............................................*/

#define LIGHT_SENSOR_ADC_UNIT     ADC_UNIT_1      // 使用ADC1
#define LIGHT_SENSOR_ADC_CHANNEL   ADC_CHANNEL_4   // GPIO4对应ADC1_CH4
#define LIGHT_SENSOR_GPIO          GPIO_NUM_4      // 实际GPIO引脚号

// 光照阈值（需要根据实际测试调整）
#define LIGHT_THRESHOLD_DARK       1000    // 低于此值判定为"暗"
#define LIGHT_THRESHOLD_BRIGHT     2000    // 高于此值判定为"亮"
#define LIGHT_HYSTERESIS           200     // 滞回区间，避免频繁抖动

// 任务相关
#define LIGHT_TASK_STACK_SIZE      3072
#define LIGHT_TASK_PRIORITY        5
#define LIGHT_CHECK_INTERVAL_MS    500     // 每500ms检查一次

// 光照状态枚举
typedef enum {
    LIGHT_STATE_BRIGHT,
    LIGHT_STATE_DARK
} light_state_t;

// 静态变量
static adc_oneshot_unit_handle_t adc_handle = NULL;
static light_state_t current_light_state = LIGHT_STATE_BRIGHT;
static TaskHandle_t light_task_handle = NULL;

/*....................................................光敏传感器相关定义end..............................................*/

// ========== 函数声明（新增部分） ==========


static esp_err_t light_sensor_init(void);



void board_led_operation(uint8_t pin, uint8_t onoff)
{
    if (led_queue == NULL) {
        ESP_LOGE(TAG, "LED queue not initialized");
        return;
    }

    led_msg_t msg = { .pin = pin, .onoff = onoff };
    // 发送消息，不等待（队列满则立即返回失败）
    if (xQueueSend(led_queue, &msg, 0) != pdTRUE) {
        ESP_LOGE(TAG, "Failed to send LED command to queue");
    }
    }



static void board_led_init(void)
{
    for (int i = 0; i < 3; i++) {
        gpio_reset_pin(led_state[i].pin);
        gpio_set_direction(led_state[i].pin, GPIO_MODE_OUTPUT);
        gpio_set_level(led_state[i].pin, LED_OFF);
        led_state[i].previous = LED_OFF;
    }
}

void board_init(void)
{
    board_led_init();
     led_queue = xQueueCreate(10, sizeof(led_msg_t));
     if (led_queue == NULL) {
        ESP_LOGE(TAG, "Failed to create LED queue");
        return;
    }

    // 创建 LED 任务，栈大小 2048 字，优先级 10
    xTaskCreate(led_task, "led_task", 2048, NULL, 10, &led_task_handle);

    // ==== 新增：初始化光敏传感器 ====
    esp_err_t ret = light_sensor_init();
    if (ret != ESP_OK) {
        ESP_LOGE("LIGHT", "Light sensor init failed, auto light control disabled");
        return;
    }
    
    // ==== 新增：创建光控任务 ====
    xTaskCreate(light_control_task, "light_ctrl", 
                LIGHT_TASK_STACK_SIZE, NULL, 
                LIGHT_TASK_PRIORITY, &light_task_handle);
    
    ESP_LOGI("LIGHT", "Auto light control task created");
}


//ADC初始化函数
static esp_err_t light_sensor_init(void)
{
    esp_err_t ret;
    
    // 1. 创建ADC单次采集句柄
    adc_oneshot_unit_init_cfg_t init_config = {
        .unit_id = LIGHT_SENSOR_ADC_UNIT,
        .ulp_mode = ADC_ULP_MODE_DISABLE,
    };
    ret = adc_oneshot_new_unit(&init_config, &adc_handle);
    if (ret != ESP_OK) {
        ESP_LOGE("LIGHT", "Failed to initialize ADC unit: %d", ret);
        return ret;
    }
    
    // 2. 配置ADC通道
    adc_oneshot_chan_cfg_t config = {
        .bitwidth = ADC_BITWIDTH_12,           // 12位精度，范围0-4095
        .atten = ADC_ATTEN_DB_11,               // 11dB衰减，测量范围0-3.3V
    };
    ret = adc_oneshot_config_channel(adc_handle, LIGHT_SENSOR_ADC_CHANNEL, &config);
    if (ret != ESP_OK) {
        ESP_LOGE("LIGHT", "Failed to configure ADC channel: %d", ret);
        adc_oneshot_del_unit(adc_handle);
        return ret;
    }
    
    ESP_LOGI("LIGHT", "Light sensor initialized on GPIO%d", LIGHT_SENSOR_GPIO);
    return ESP_OK;
}

static void led_task(void *arg) {
    led_msg_t msg;
    while (1) {
        if (xQueueReceive(led_queue, &msg, portMAX_DELAY) == pdTRUE) {
            int found = 0;
            for (int i = 0; i < 3; i++) {
                if (led_state[i].pin != msg.pin) {
                    continue;
                }
                found = 1;
                if (msg.onoff == led_state[i].previous) {
                    ESP_LOGW(TAG, "led %s is already %s",
                             led_state[i].name, (msg.onoff ? "on" : "off"));
                } else {
                    gpio_set_level(msg.pin, msg.onoff);
                    led_state[i].previous = msg.onoff;
                }
                break;
            }
            if (!found) {
                ESP_LOGE(TAG, "LED pin %d not found!", msg.pin);
            }
        }
    }
}


//光控任务实现

static void light_control_task(void *pvParameters)
{
    int adc_raw = 0;
    esp_err_t ret;
    light_state_t new_state;
    
    // 确保队列已存在
    if (led_queue == NULL) {
        ESP_LOGE("LIGHT", "LED queue not initialized!");
        vTaskDelete(NULL);
        return;
    }
    
    while (1) {
        // 读取ADC值[citation:4][citation:8]
        ret = adc_oneshot_read(adc_handle, LIGHT_SENSOR_ADC_CHANNEL, &adc_raw);
        if (ret != ESP_OK) {
            ESP_LOGE("LIGHT", "ADC read failed: %d", ret);
            vTaskDelay(pdMS_TO_TICKS(LIGHT_CHECK_INTERVAL_MS));
            continue;
        }
        
        // 根据光照强度判断状态（加入滞回比较，避免临界抖动）[citation:6]
        if (adc_raw < LIGHT_THRESHOLD_DARK) {
            new_state = LIGHT_STATE_BRIGHT;
        } else if (adc_raw > LIGHT_THRESHOLD_BRIGHT) {
            new_state = LIGHT_STATE_DARK;
        } else {
            // 在中间区域保持原有状态（滞回）
            new_state = current_light_state;
        }
        
        // 如果状态发生变化，通过LED队列控制灯
        if (new_state != current_light_state) {
            ESP_LOGI("LIGHT", "Light state changed: %s -> %s (ADC=%d)",
                     current_light_state == LIGHT_STATE_BRIGHT ? "BRIGHT" : "DARK",
                     new_state == LIGHT_STATE_BRIGHT ? "BRIGHT" : "DARK",
                     adc_raw);
            
            // 构造LED消息
            led_msg_t msg;
            msg.pin = LED_G;  // 使用绿灯（即GPIO7）
            
            if (new_state == LIGHT_STATE_DARK) {
                msg.onoff = LED_ON;   // 光线变暗，开灯
            } else {
                msg.onoff = LED_OFF;  // 光线变亮，关灯
            }
            
            // 发送到LED队列（非阻塞）
            if (xQueueSend(led_queue, &msg, 0) != pdTRUE) {
                ESP_LOGE("LIGHT", "Failed to send command to LED queue");
            }
            
            current_light_state = new_state;
        }
        
        // 等待下一次检查
        vTaskDelay(pdMS_TO_TICKS(LIGHT_CHECK_INTERVAL_MS));
    }
}