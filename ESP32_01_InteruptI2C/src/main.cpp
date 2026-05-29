#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include <Arduino.h>

#include "driver/gpio.h"
#include "driver/i2c.h"
#include "esp_err.h"
#include "esp_log.h"
#include "esp_rom_sys.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

static const char *TAG = "INT_SEM_DEMO";

#define DHT22_GPIO              GPIO_NUM_4
#define BUTTON_GPIO             GPIO_NUM_14
#define LED_GPIO                GPIO_NUM_2

#define I2C_PORT                I2C_NUM_0
#define I2C_SDA_GPIO            GPIO_NUM_21
#define I2C_SCL_GPIO            GPIO_NUM_22
#define I2C_FREQ_HZ             100000
#define LCD_I2C_ADDR            0x27

#define LCD_RS                  0x01
#define LCD_EN                  0x04
#define LCD_BL                  0x08

#define BUTTON_DEBOUNCE_MS      200

static SemaphoreHandle_t xButtonSemaphore = NULL;
static SemaphoreHandle_t xLcdMutex = NULL;

static esp_err_t lcd_write_expander(uint8_t data)
{
    return i2c_master_write_to_device(I2C_PORT, LCD_I2C_ADDR, &data, 1, pdMS_TO_TICKS(50));
}

static esp_err_t lcd_pulse_enable(uint8_t data)
{
    esp_err_t err = lcd_write_expander(data | LCD_EN);
    if (err != ESP_OK) {
        return err;
    }
    esp_rom_delay_us(1);

    err = lcd_write_expander(data & ~LCD_EN);
    if (err != ESP_OK) {
        return err;
    }
    esp_rom_delay_us(50);
    return ESP_OK;
}

static esp_err_t lcd_send_nibble(uint8_t nibble, bool rs)
{
    uint8_t data = (nibble & 0xF0) | LCD_BL | (rs ? LCD_RS : 0x00);
    esp_err_t err = lcd_write_expander(data);
    if (err != ESP_OK) {
        return err;
    }
    return lcd_pulse_enable(data);
}

static esp_err_t lcd_send_byte(uint8_t value, bool rs)
{
    esp_err_t err = lcd_send_nibble(value & 0xF0, rs);
    if (err != ESP_OK) {
        return err;
    }
    return lcd_send_nibble((value << 4) & 0xF0, rs);
}

static void lcd_command(uint8_t cmd)
{
    lcd_send_byte(cmd, false);
    if (cmd == 0x01 || cmd == 0x02) {
        vTaskDelay(pdMS_TO_TICKS(2));
    }
}

static void lcd_data(uint8_t data)
{
    lcd_send_byte(data, true);
}

static void lcd_set_cursor(uint8_t row, uint8_t col)
{
    static const uint8_t row_addr[] = {0x00, 0x40};
    lcd_command(0x80 | (row_addr[row % 2] + (col % 16)));
}

static void lcd_print(const char *text)
{
    for (size_t i = 0; i < 16 && text[i] != '\0'; i++) {
        lcd_data((uint8_t)text[i]);
    }
}

static void lcd_show_lines(const char *line1, const char *line2)
{
    if (xSemaphoreTake(xLcdMutex, pdMS_TO_TICKS(200)) == pdTRUE) {
        lcd_command(0x01);
        lcd_set_cursor(0, 0);
        lcd_print(line1);
        lcd_set_cursor(1, 0);
        lcd_print(line2);
        xSemaphoreGive(xLcdMutex);
    }
}

static esp_err_t lcd_init(void)
{
    i2c_config_t conf = {};
    conf.mode = I2C_MODE_MASTER;
    conf.sda_io_num = I2C_SDA_GPIO;
    conf.scl_io_num = I2C_SCL_GPIO;
    conf.sda_pullup_en = GPIO_PULLUP_ENABLE;
    conf.scl_pullup_en = GPIO_PULLUP_ENABLE;
    conf.master.clk_speed = I2C_FREQ_HZ;

    ESP_ERROR_CHECK(i2c_param_config(I2C_PORT, &conf));
    ESP_ERROR_CHECK(i2c_driver_install(I2C_PORT, conf.mode, 0, 0, 0));

    vTaskDelay(pdMS_TO_TICKS(50));
    lcd_send_nibble(0x30, false);
    vTaskDelay(pdMS_TO_TICKS(5));
    lcd_send_nibble(0x30, false);
    esp_rom_delay_us(200);
    lcd_send_nibble(0x30, false);
    lcd_send_nibble(0x20, false);

    lcd_command(0x28);
    lcd_command(0x0C);
    lcd_command(0x06);
    lcd_command(0x01);
    return ESP_OK;
}

static bool dht_wait_level(int expected_level, uint32_t timeout_us)
{
    int64_t start = esp_timer_get_time();
    while (gpio_get_level(DHT22_GPIO) != expected_level) {
        if ((uint32_t)(esp_timer_get_time() - start) > timeout_us) {
            return false;
        }
    }
    return true;
}

static esp_err_t dht22_read(float *temperature_c, float *humidity)
{
    uint8_t data[5] = {0};

    gpio_set_direction(DHT22_GPIO, GPIO_MODE_OUTPUT);
    gpio_set_level(DHT22_GPIO, 0);
    vTaskDelay(pdMS_TO_TICKS(2));
    gpio_set_level(DHT22_GPIO, 1);
    esp_rom_delay_us(30);
    gpio_set_direction(DHT22_GPIO, GPIO_MODE_INPUT);

    if (!dht_wait_level(0, 100)) {
        return ESP_ERR_TIMEOUT;
    }
    if (!dht_wait_level(1, 100)) {
        return ESP_ERR_TIMEOUT;
    }
    if (!dht_wait_level(0, 100)) {
        return ESP_ERR_TIMEOUT;
    }

    for (int i = 0; i < 40; i++) {
        if (!dht_wait_level(1, 80)) {
            return ESP_ERR_TIMEOUT;
        }
        int64_t pulse_start = esp_timer_get_time();
        if (!dht_wait_level(0, 120)) {
            return ESP_ERR_TIMEOUT;
        }
        uint32_t high_pulse_us = (uint32_t)(esp_timer_get_time() - pulse_start);

        data[i / 8] <<= 1;
        if (high_pulse_us > 50) {
            data[i / 8] |= 1;
        }
    }

    uint8_t checksum = (uint8_t)(data[0] + data[1] + data[2] + data[3]);
    if (checksum != data[4]) {
        return ESP_ERR_INVALID_CRC;
    }

    uint16_t raw_h = (uint16_t)((data[0] << 8) | data[1]);
    uint16_t raw_t = (uint16_t)(((data[2] & 0x7F) << 8) | data[3]);

    *humidity = raw_h / 10.0f;
    *temperature_c = raw_t / 10.0f;
    if (data[2] & 0x80) {
        *temperature_c = -*temperature_c;
    }

    return ESP_OK;
}

static void IRAM_ATTR button_isr_handler(void *arg)
{
    BaseType_t xHigherPriorityTaskWoken = pdFALSE;
    xSemaphoreGiveFromISR(xButtonSemaphore, &xHigherPriorityTaskWoken);
    if (xHigherPriorityTaskWoken == pdTRUE) {
        portYIELD_FROM_ISR();
    }
}

static void task_button_handler(void *pvParameters)
{
    TickType_t last_press_tick = 0;

    while (1) {
        if (xSemaphoreTake(xButtonSemaphore, portMAX_DELAY) == pdTRUE) {
            TickType_t now = xTaskGetTickCount();
            if ((now - last_press_tick) < pdMS_TO_TICKS(BUTTON_DEBOUNCE_MS)) {
                continue;
            }
            last_press_tick = now;

            float temperature = 0.0f;
            float humidity = 0.0f;
            char line2[17] = {0};

            lcd_show_lines("Interrupt", "Triggered!");

            // flash LED briefly to indicate interrupt
            gpio_set_level(LED_GPIO, 1);
            vTaskDelay(pdMS_TO_TICKS(200));
            gpio_set_level(LED_GPIO, 0);

            esp_err_t err = dht22_read(&temperature, &humidity);
            if (err == ESP_OK) {
                ESP_LOGI(TAG, "Interrupt Triggered! Temp: %.1f C, Humidity: %.1f %%", temperature, humidity);
                snprintf(line2, sizeof(line2), "T:%4.1fC H:%4.1f", temperature, humidity);
                lcd_show_lines("DHT22 Result", line2);
            } else {
                ESP_LOGW(TAG, "Interrupt Triggered! DHT22 read failed: %s", esp_err_to_name(err));
                lcd_show_lines("Interrupt", "DHT22 Error");
            }

            vTaskDelay(pdMS_TO_TICKS(1200));
        }
    }
}

static void task_normal_display(void *pvParameters)
{
    bool visible = true;

    while (1) {
        if (visible) {
            lcd_show_lines("Sistem Ready...", "Menunggu Tombol");
        } else {
            lcd_show_lines("", "");
        }
        // heartbeat LED: on when display visible, off otherwise
        gpio_set_level(LED_GPIO, visible ? 1 : 0);
        visible = !visible;
        vTaskDelay(pdMS_TO_TICKS(2000));
    }
}

void setup(void)
{
    gpio_config_t dht_conf = {};
    dht_conf.pin_bit_mask = (1ULL << DHT22_GPIO);
    dht_conf.mode = GPIO_MODE_INPUT;
    dht_conf.pull_up_en = GPIO_PULLUP_ENABLE;
    dht_conf.pull_down_en = GPIO_PULLDOWN_DISABLE;
    dht_conf.intr_type = GPIO_INTR_DISABLE;
    ESP_ERROR_CHECK(gpio_config(&dht_conf));

    gpio_config_t btn_conf = {};
    btn_conf.pin_bit_mask = (1ULL << BUTTON_GPIO);
    btn_conf.mode = GPIO_MODE_INPUT;
    btn_conf.pull_up_en = GPIO_PULLUP_ENABLE;
    btn_conf.pull_down_en = GPIO_PULLDOWN_DISABLE;
    btn_conf.intr_type = GPIO_INTR_NEGEDGE;
    ESP_ERROR_CHECK(gpio_config(&btn_conf));

    gpio_config_t led_conf = {};
    led_conf.pin_bit_mask = (1ULL << LED_GPIO);
    led_conf.mode = GPIO_MODE_OUTPUT;
    led_conf.pull_up_en = GPIO_PULLUP_DISABLE;
    led_conf.pull_down_en = GPIO_PULLDOWN_DISABLE;
    led_conf.intr_type = GPIO_INTR_DISABLE;
    ESP_ERROR_CHECK(gpio_config(&led_conf));
    gpio_set_level(LED_GPIO, 0);

    xButtonSemaphore = xSemaphoreCreateBinary();
    xLcdMutex = xSemaphoreCreateMutex();
    if (xButtonSemaphore == NULL || xLcdMutex == NULL) {
        ESP_LOGE(TAG, "Failed to create semaphore/mutex");
        return;
    }

    ESP_ERROR_CHECK(lcd_init());
    lcd_show_lines("Sistem Ready...", "Menunggu Tombol");

    ESP_ERROR_CHECK(gpio_install_isr_service(ESP_INTR_FLAG_IRAM));
    ESP_ERROR_CHECK(gpio_isr_handler_add(BUTTON_GPIO, button_isr_handler, NULL));

    xTaskCreate(task_button_handler, "Task_ButtonHandler", 4096, NULL, 4, NULL);
    xTaskCreate(task_normal_display, "Task_NormalDisplay", 3072, NULL, 1, NULL);

    ESP_LOGI(TAG, "System started. Press button on GPIO14 to trigger interrupt.");
}

void loop(void)
{
    vTaskDelay(pdMS_TO_TICKS(1000));
}
