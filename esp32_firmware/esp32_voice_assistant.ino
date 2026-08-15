/*
 * ============================================================
 * ESP32-C3 SuperMini — Voice Assistant (Core 3.3.11 Compatible)
 * Stage A: Mic + Spk + WebSocket
 * ============================================================
 */

#include <WiFi.h>
#include <WebSocketsClient.h>
#include <driver/i2s_std.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/queue.h>
#include <cstring>

// ============================================================
// CONFIGURATION
// ============================================================

// WiFi
const char* WIFI_SSID     = "YOUR_WIFI_SSID";
const char* WIFI_PASSWORD = "YOUR_WIFI_PASSWORD";

// WebSocket server
const char* WS_HOST       = "cool-5cew.onrender.com";
const uint16_t WS_PORT    = 443;
const char* WS_PATH       = "/audio";
const bool WS_USE_SSL     = true;

// I2S Pins
#define I2S_BCK_IO        GPIO_NUM_6   
#define I2S_WS_IO         GPIO_NUM_7   
#define I2S_MIC_DIN_IO    GPIO_NUM_10  
#define I2S_SPK_DOUT_IO   GPIO_NUM_3   

// Audio Format
#define SAMPLE_RATE       24000 
#define MIC_CHUNK_SAMPLES 512

// ============================================================
// GLOBALS
// ============================================================

WebSocketsClient webSocket;
volatile bool wsConnected = false;
volatile bool isRecording = false; // Toggle for microphone streaming

SemaphoreHandle_t wsMutex; // Mutex to prevent WebSocket thread collisions

// I2S ESP-IDF v5 Channel Handles
i2s_chan_handle_t tx_chan; // Speaker
i2s_chan_handle_t rx_chan; // Microphone

QueueHandle_t audioRxQueue;

// Struct for audio queue
typedef struct {
    uint8_t* data;
    size_t length;
} AudioChunk_t;

// ============================================================
// I2S HARDWARE INIT (ESP-IDF v5 API)
// ============================================================

void setupI2S() {
    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    esp_err_t err = i2s_new_channel(&chan_cfg, &tx_chan, &rx_chan);
    if (err != ESP_OK) {
        Serial.printf("[I2S] Failed to create channels: %d\n", err);
        return;
    }

    i2s_std_config_t rx_std_cfg = {
        .clk_cfg  = I2S_STD_CLK_DEFAULT_CONFIG(SAMPLE_RATE),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_32BIT, I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {
            .mclk = I2S_GPIO_UNUSED,
            .bclk = I2S_BCK_IO,
            .ws   = I2S_WS_IO,
            .dout = I2S_GPIO_UNUSED,
            .din  = I2S_MIC_DIN_IO,
            .invert_flags = {
                .mclk_inv = false,
                .bclk_inv = false,
                .ws_inv   = false,
            },
        },
    };

    i2s_std_config_t tx_std_cfg = {
        .clk_cfg  = I2S_STD_CLK_DEFAULT_CONFIG(SAMPLE_RATE),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_32BIT, I2S_SLOT_MODE_MONO),
        .gpio_cfg = {
            .mclk = I2S_GPIO_UNUSED,
            .bclk = I2S_BCK_IO,
            .ws   = I2S_WS_IO,
            .dout = I2S_SPK_DOUT_IO,
            .din  = I2S_GPIO_UNUSED,
            .invert_flags = {
                .mclk_inv = false,
                .bclk_inv = false,
                .ws_inv   = false,
            },
        },
    };

    err = i2s_channel_init_std_mode(rx_chan, &rx_std_cfg);
    if (err != ESP_OK) {
        Serial.printf("[I2S] Failed to init RX channel: %d\n", err);
        return;
    }

    err = i2s_channel_init_std_mode(tx_chan, &tx_std_cfg);
    if (err != ESP_OK) {
        Serial.printf("[I2S] Failed to init TX channel: %d\n", err);
        return;
    }

    err = i2s_channel_enable(rx_chan);
    if (err != ESP_OK) {
        Serial.printf("[I2S] Failed to enable RX channel: %d\n", err);
        return;
    }

    err = i2s_channel_enable(tx_chan);
    if (err != ESP_OK) {
        Serial.printf("[I2S] Failed to enable TX channel: %d\n", err);
        return;
    }

    Serial.println("[I2S] Initialized ESP-IDF v5 Driver (Mic Stereo RX + Speaker Mono TX)");
}

// ============================================================
// FreeRTOS TASK 1: MICROPHONE CAPTURE -> WEBSOCKET
// ============================================================

void micTask(void *pvParameters) {
    int32_t raw_samples[MIC_CHUNK_SAMPLES];
    int16_t pcm_samples[MIC_CHUNK_SAMPLES];
    uint32_t chunksSent = 0;

    for (;;) {
        if (!wsConnected) {
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }

        size_t bytesRead = 0;
        esp_err_t err = i2s_channel_read(rx_chan, raw_samples, sizeof(raw_samples), &bytesRead, portMAX_DELAY);
        
        if (err == ESP_OK && bytesRead > 0) {
            if (!isRecording) {
                continue; // Skip sending to Gemini if not recording
            }

            int total_samples = bytesRead / 4; 
            
            int pcm_count = 0;
            for (int i = 0; i < total_samples; i += 2) {
                // INMP441 is connected to LEFT channel
                pcm_samples[pcm_count++] = (int16_t)(raw_samples[i] >> 14);
            }

            // Safely send over WebSocket using Mutex
            if (xSemaphoreTake(wsMutex, portMAX_DELAY) == pdTRUE) {
                webSocket.sendBIN((uint8_t*)pcm_samples, pcm_count * 2);
                xSemaphoreGive(wsMutex);
            }

            chunksSent++;
            if (chunksSent % 50 == 0) {
                Serial.printf("AUDIO SENT bytes=%d\n", pcm_count * 2);
            }
        }
    }
}

// ============================================================
// FreeRTOS TASK 2: SPEAKER PLAYBACK
// ============================================================

void spkTask(void *pvParameters) {
    AudioChunk_t chunk;
    
    for (;;) {
        if (audioRxQueue == NULL) {
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }

        if (xQueueReceive(audioRxQueue, &chunk, portMAX_DELAY) == pdTRUE) {
            
            int num_samples = chunk.length / 2;
            int16_t* pcm_samples = (int16_t*)chunk.data;
            
            int32_t* i2s_data = (int32_t*)malloc(num_samples * 4);
            if (i2s_data) {
                for (int i = 0; i < num_samples; i++) {
                    i2s_data[i] = ((int32_t)pcm_samples[i]) << 16;
                }

                size_t bytesWritten = 0;
                i2s_channel_write(tx_chan, i2s_data, num_samples * 4, &bytesWritten, portMAX_DELAY);
                free(i2s_data);
            }
            
            free(chunk.data);
        }
    }
}

// ============================================================
// WEBSOCKET HANDLER
// ============================================================

void onWebSocketEvent(WStype_t type, uint8_t* payload, size_t length) {
    switch (type) {
        case WStype_CONNECTED:
            wsConnected = true;
            Serial.println("[WS] WebSocket connected!");
            Serial.println("[WS] Type anything in Serial Monitor to START/STOP recording.");
            break;

        case WStype_DISCONNECTED:
            wsConnected = false;
            Serial.println("[WS] WebSocket disconnected!");
            
            if (audioRxQueue != NULL) {
                AudioChunk_t strayChunk;
                while(xQueueReceive(audioRxQueue, &strayChunk, 0) == pdTRUE) {
                    free(strayChunk.data);
                }
            }
            break;

        case WStype_BIN:
            if (length > 0) {
                Serial.printf("GEMINI AUDIO RECEIVED bytes=%u\n", length);
                
                AudioChunk_t chunk;
                chunk.length = length;
                chunk.data = (uint8_t*)malloc(length);
                
                if (chunk.data) {
                    std::memcpy(chunk.data, payload, length);
                    if (audioRxQueue != NULL) {
                        if (xQueueSend(audioRxQueue, &chunk, 0) != pdPASS) {
                            free(chunk.data);
                        }
                    } else {
                        free(chunk.data);
                    }
                }
            }
            break;

        default:
            break;
    }
}

void setupWebSocket() {


    if (WS_USE_SSL) {
        webSocket.beginSSL(WS_HOST, WS_PORT, WS_PATH);
    } else {
        webSocket.begin(WS_HOST, WS_PORT, WS_PATH);
    }
    webSocket.onEvent(onWebSocketEvent);
    webSocket.setReconnectInterval(5000);
}

// ============================================================
// MAIN SETUP & LOOP
// ============================================================

void setup() {
    Serial.begin(115200);
    delay(1000);

    Serial.println("\n========================================");
    Serial.println(" ESP32-C3 SuperMini Voice Assistant");
    Serial.println("========================================");

    WiFi.mode(WIFI_STA);
    WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
    
    Serial.print("[WiFi] Connecting");
    int count = 0;
    while (WiFi.status() != WL_CONNECTED) {
        delay(500);
        Serial.print(".");
        count++;

        if(count > 40) {
            Serial.println("\n[WiFi] Failed");
            Serial.print("Status: ");
            Serial.println(WiFi.status());
            ESP.restart();
        }
    }
    Serial.printf("\n[WiFi] Connected! IP: %s\n", WiFi.localIP().toString().c_str());

    setupI2S();

    // Create Mutex for WebSocket thread safety
    wsMutex = xSemaphoreCreateMutex();

    audioRxQueue = xQueueCreate(10, sizeof(AudioChunk_t));

    xTaskCreate(micTask, "MicTask", 8192, NULL, 1, NULL);
    xTaskCreate(spkTask, "SpkTask", 8192, NULL, 1, NULL);

    setupWebSocket();
}

void loop() {
    if (WiFi.status() != WL_CONNECTED) {
        Serial.println("[WiFi] Disconnected! Reconnecting...");
        WiFi.disconnect();
        WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
        while (WiFi.status() != WL_CONNECTED) {
            delay(1000);
            Serial.print(".");
        }
        Serial.println("\n[WiFi] Reconnected!");
    }

    if (xSemaphoreTake(wsMutex, pdMS_TO_TICKS(10)) == pdTRUE) {
        webSocket.loop();
        xSemaphoreGive(wsMutex);
    }

    if (Serial.available() > 0) {
        String input = Serial.readStringUntil('\n');
        input.trim();
        if (input.length() > 0) {
            isRecording = !isRecording;
            if (isRecording) {
                Serial.println("\n[APP] *** RECORDING STARTED *** (Sending audio to Gemini)");
            } else {
                Serial.println("\n[APP] *** RECORDING STOPPED *** (Audio paused)");
                if (xSemaphoreTake(wsMutex, portMAX_DELAY) == pdTRUE) {
                    webSocket.sendTXT("{\"type\": \"stop_recording\"}");
                    xSemaphoreGive(wsMutex);
                }
            }
        }
    }
}
