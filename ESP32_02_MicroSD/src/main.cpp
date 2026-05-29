#include <Arduino.h>
#include <Wire.h>
#include <DHT.h>
#include <LiquidCrystal_I2C.h>
#include <SPI.h>
#include <SD.h>

// Hardware configuration
#define DHT_PIN          4
#define DHT_TYPE         DHT22
#define LCD_I2C_ADDR     0x27
#define LCD_COLS         16
#define LCD_ROWS         2
#define SD_CS_PIN        5
#define SD_MOSI_PIN      23
#define SD_MISO_PIN      19
#define SD_SCK_PIN       18

// Shared sensor data protected with mutex (thread-safe)
static float g_temperature = 0.0f;
static float g_humidity = 0.0f;
static SemaphoreHandle_t g_dataMutex = nullptr;

static DHT dht(DHT_PIN, DHT_TYPE);
static LiquidCrystal_I2C lcd(LCD_I2C_ADDR, LCD_COLS, LCD_ROWS);
static SPIClass sdSpi(VSPI);

void Task_DHT22(void *pvParameters)
{
    (void)pvParameters;
    for (;;) {
        float temp = dht.readTemperature();
        float hum = dht.readHumidity();

        if (!isnan(temp) && !isnan(hum)) {
            if (xSemaphoreTake(g_dataMutex, pdMS_TO_TICKS(50)) == pdTRUE) {
                g_temperature = temp;
                g_humidity = hum;
                xSemaphoreGive(g_dataMutex);
            }
            Serial.printf("[Task_DHT22][Core %d] T=%.2f C, H=%.2f %%\n", xPortGetCoreID(), temp, hum);
        } else {
            Serial.printf("[Task_DHT22][Core %d] Gagal baca DHT22\n", xPortGetCoreID());
        }

        vTaskDelay(pdMS_TO_TICKS(500));
    }
}

void Task_LCD(void *pvParameters)
{
    (void)pvParameters;
    for (;;) {
        float temp = 0.0f;
        float hum = 0.0f;

        if (xSemaphoreTake(g_dataMutex, pdMS_TO_TICKS(50)) == pdTRUE) {
            temp = g_temperature;
            hum = g_humidity;
            xSemaphoreGive(g_dataMutex);
        }

        lcd.clear();
        lcd.setCursor(0, 0);
        lcd.print("Temp:");
        lcd.print(temp, 1);
        lcd.print("C");
        lcd.setCursor(0, 1);
        lcd.print("Hum :");
        lcd.print(hum, 1);
        lcd.print("%");

        Serial.printf("[Task_LCD][Core %d] LCD update T=%.1f C, H=%.1f %%\n", xPortGetCoreID(), temp, hum);

        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}

void Task_SDLog(void *pvParameters)
{
    (void)pvParameters;
    for (;;) {
        float temp = 0.0f;
        float hum = 0.0f;

        if (xSemaphoreTake(g_dataMutex, pdMS_TO_TICKS(50)) == pdTRUE) {
            temp = g_temperature;
            hum = g_humidity;
            xSemaphoreGive(g_dataMutex);
        }

        File logFile = SD.open("/log_dht22.txt", FILE_APPEND);
        if (logFile) {
            uint32_t ts = millis();
            logFile.printf("%lu,%.2f,%.2f\n", (unsigned long)ts, temp, hum);
            logFile.close();
            Serial.printf("[Task_SDLog][Core %d] Log tersimpan: %lu,%.2f,%.2f\n", xPortGetCoreID(), (unsigned long)ts, temp, hum);
        } else {
            Serial.printf("[Task_SDLog][Core %d] Gagal buka log_dht22.txt\n", xPortGetCoreID());
        }

        vTaskDelay(pdMS_TO_TICKS(2000));
    }
}

void setup()
{
    Serial.begin(115200);
    delay(500);
    Serial.println("\nESP32 FreeRTOS DHT22 + LCD + SD Logger");

    g_dataMutex = xSemaphoreCreateMutex();
    if (g_dataMutex == nullptr) {
        Serial.println("Gagal membuat mutex, sistem berhenti.");
        while (true) {
            delay(1000);
        }
    }

    dht.begin();

    Wire.begin();
    lcd.init();
    lcd.backlight();
    lcd.setCursor(0, 0);
    lcd.print("Init SD Card...");

    sdSpi.begin(SD_SCK_PIN, SD_MISO_PIN, SD_MOSI_PIN, SD_CS_PIN);
    if (!SD.begin(SD_CS_PIN, sdSpi)) {
        Serial.println("Inisialisasi SD Card gagal.");
        lcd.clear();
        lcd.setCursor(0, 0);
        lcd.print("SD Init Failed");
    } else {
        Serial.println("SD Card siap.");
        lcd.clear();
        lcd.setCursor(0, 0);
        lcd.print("SD Init Success");
    }

    xTaskCreatePinnedToCore(Task_DHT22, "Task_DHT22", 4096, nullptr, 3, nullptr, 1);
    xTaskCreatePinnedToCore(Task_LCD, "Task_LCD", 4096, nullptr, 2, nullptr, 1);
    xTaskCreatePinnedToCore(Task_SDLog, "Task_SDLog", 4096, nullptr, 1, nullptr, 1);

    Serial.println("Task dibuat: DHT22(P3), LCD(P2), SDLog(P1) di Core 1");
}

void loop()
{
    vTaskDelay(pdMS_TO_TICKS(1000));
}
