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


#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "freertos/timers.h"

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

// 按键相关定义
#define BUTTON_GPIO         GPIO_NUM_5   // 使用 GPIO5
#define BUTTON_TASK_STACK   2048
#define BUTTON_TASK_PRIO    5
#define BUTTON_DEBOUNCE_MS  50           // 去抖动时间 50ms
static TaskHandle_t button_task_handle = NULL;
static TimerHandle_t button_debounce_timer = NULL;


// ========== 函数声明 ==========
static esp_err_t light_sensor_init(void);
static void button_timer_callback(TimerHandle_t xTimer);
static void button_isr_handler(void *arg);
static void button_init(void);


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
    // 新增：初始化按键中断
    button_init();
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

//按键初始化函数
static void button_init(void)
{
    // 创建去抖动定时器（一次性，自动重载为 pdFALSE）
    button_debounce_timer = xTimerCreate("btn_timer",
                                         pdMS_TO_TICKS(BUTTON_DEBOUNCE_MS),
                                         pdFALSE, // 一次性
                                         NULL,
                                         button_timer_callback);
    if (button_debounce_timer == NULL) {
        ESP_LOGE("BUTTON", "Failed to create debounce timer");
        return;
    }

    // 配置 GPIO
    gpio_config_t io_conf = {
        .pin_bit_mask = (1ULL << BUTTON_GPIO),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_NEGEDGE // 下降沿触发
    };
    gpio_config(&io_conf);

    // 安装 GPIO ISR 服务（如果尚未安装）
    gpio_install_isr_service(0);
    // 添加中断处理程序
    gpio_isr_handler_add(BUTTON_GPIO, button_isr_handler, NULL);

    ESP_LOGI("BUTTON", "Button interrupt initialized on GPIO%d", BUTTON_GPIO);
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
                     for (int j = 0; j < 3; j++) {
                        led_state[j].previous = msg.onoff;
                    }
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


//去抖定时器回调函数
static void button_timer_callback(TimerHandle_t xTimer)
{
    // 读取按键当前电平
    int level = gpio_get_level(BUTTON_GPIO);
    if (level == 0) { // 按下状态（低电平）
        ESP_LOGI("BUTTON", "Button pressed (debounced)");

        // 获取当前 LED 状态（以绿灯为例）
        uint8_t current_onoff = led_state[1].previous; // 0=关,1=开

        // 构造切换消息
        led_msg_t msg = {
            .pin = LED_G,
            .onoff = !current_onoff
        };

        // 发送到 LED 队列
        if (xQueueSend(led_queue, &msg, 0) != pdTRUE) {
            ESP_LOGE("BUTTON", "Failed to send command");
        }
    }
}

//实现中断服务程序
static void IRAM_ATTR button_isr_handler(void *arg)
{
    BaseType_t xHigherPriorityTaskWoken = pdFALSE;

    // 停止定时器（如果正在运行）
    xTimerStopFromISR(button_debounce_timer, &xHigherPriorityTaskWoken);
    // 重新启动定时器
    xTimerStartFromISR(button_debounce_timer, &xHigherPriorityTaskWoken);

    // 如果需要上下文切换
    if (xHigherPriorityTaskWoken) {
        portYIELD_FROM_ISR();
    }
}
