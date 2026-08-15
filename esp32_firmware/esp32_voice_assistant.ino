/*
 * ============================================================
 * ESP32-C3 SuperMini — Voice Assistant (Core 3.3.11 Compatible)
 * Stage A: Mic + Spk + WebSocket (No OLED/MPU6050)
 * ============================================================
 * 
 * Hardware:
 *   - ESP32-C3 SuperMini
 *   - INMP441 Microphone (I2S)
 *   - MAX98357A Amplifier (I2S)
 * 
 * Pinout (Shared Clocks on I2S0):
 *   BCLK (Mic SCK & Spk BCLK) -> GPIO 6
 *   WS   (Mic WS  & Spk LRC)  -> GPIO 7
 *   DIN  (Mic SD)             -> GPIO 10 (RX)
 *   DOUT (Spk DIN)            -> GPIO 3  (TX)
 * 
 * Requirements Met:
 *   - Uses ESP-IDF v5 I2S API (driver/i2s_std.h) for Arduino Core 3.x
 *   - 24000Hz Sample Rate, 16-bit output over WS
 *   - 32-bit I2S config + manual shift for INMP441 24-bit output
 *   - Full-duplex RX/TX using i2s_chan_handle_t
 *   - FreeRTOS tasks for Mic (TX to WS) and Spk (RX from WS)
 * ============================================================
 */

#include <WiFi.h>
#include <WebSocketsClient.h>
#include <driver/i2s_std.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/queue.h>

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
    // 1. Create channels for I2S0 (RX and TX on same port)
    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    esp_err_t err = i2s_new_channel(&chan_cfg, &tx_chan, &rx_chan);
    if (err != ESP_OK) {
        Serial.printf("[I2S] Failed to create channels: %s\n", esp_err_to_name(err));
        return;
    }

    // 2. Configure Standard Mode (Philips I2S)
    i2s_std_config_t std_cfg = {
        .clk_cfg  = I2S_STD_CLK_DEFAULT_CONFIG(SAMPLE_RATE),
        // Use 32-bit slot for correct INMP441 reading (shifted to 16 later)
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_32BIT, I2S_SLOT_MODE_MONO),
        .gpio_cfg = {
            .mclk = I2S_GPIO_UNUSED,
            .bclk = I2S_BCK_IO,
            .ws   = I2S_WS_IO,
            .dout = I2S_SPK_DOUT_IO,
            .din  = I2S_MIC_DIN_IO,
            .invert_flags = {
                .mclk_inv = false,
                .bclk_inv = false,
                .ws_inv   = false,
            },
        },
    };

    // 3. Initialize both channels
    i2s_channel_init_std_mode(tx_chan, &std_cfg);
    i2s_channel_init_std_mode(rx_chan, &std_cfg);

    // 4. Enable channels
    i2s_channel_enable(tx_chan);
    i2s_channel_enable(rx_chan);

    Serial.println("[I2S] Initialized ESP-IDF v5 Driver (24000Hz, Mono, 32-bit hardware slot)");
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
        // Read 32-bit samples from I2S v5 API
        esp_err_t err = i2s_channel_read(rx_chan, raw_samples, sizeof(raw_samples), &bytesRead, portMAX_DELAY);
        
        if (err == ESP_OK && bytesRead > 0) {
            int num_samples = bytesRead / 4; 
            
            // Convert 32-bit INMP441 output to standard 16-bit PCM
            for (int i = 0; i < num_samples; i++) {
                // The INMP441 outputs 24-bit data. Shift right by 14 to fit 16-bit scale.
                pcm_samples[i] = (int16_t)(raw_samples[i] >> 14);
            }

            // Send 16-bit PCM to server
            webSocket.sendBIN((uint8_t*)pcm_samples, num_samples * 2);

            chunksSent++;
            if (chunksSent % 50 == 0) {
                Serial.printf("AUDIO SENT bytes=%d (chunk %u)\n", num_samples * 2, chunksSent);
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
        // Wait for audio chunk from WebSocket event
        if (xQueueReceive(audioRxQueue, &chunk, portMAX_DELAY) == pdTRUE) {
            
            int num_samples = chunk.length / 2; // received as 16-bit PCM
            int16_t* pcm_samples = (int16_t*)chunk.data;
            
            // Allocate buffer for 32-bit converted data
            int32_t* i2s_data = (int32_t*)malloc(num_samples * 4);
            if (i2s_data) {
                for (int i = 0; i < num_samples; i++) {
                    // Shift left by 16 to convert 16-bit PCM up to 32-bit I2S output slot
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
            Serial.println("[WS] MIC STREAMING started.");
            break;

        case WStype_DISCONNECTED:
            wsConnected = false;
            Serial.println("[WS] WebSocket disconnected!");
            
            // Clear pending audio in queue
            AudioChunk_t strayChunk;
            while(xQueueReceive(audioRxQueue, &strayChunk, 0) == pdTRUE) {
                free(strayChunk.data);
            }
            break;

        case WStype_BIN:
            // Gemini Audio Received
            if (length > 0) {
                Serial.printf("GEMINI AUDIO RECEIVED bytes=%u\n", length);
                
                AudioChunk_t chunk;
                chunk.length = length;
                chunk.data = (uint8_t*)malloc(length);
                
                if (chunk.data) {
                    memcpy(chunk.data, payload, length);
                    if (xQueueSend(audioRxQueue, &chunk, 0) != pdPASS) {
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
    Serial.println(" Core 3.3.11 | IDF v5 I2S | 24kHz");
    Serial.println("========================================");

    // Setup WiFi with reconnect logic
    WiFi.mode(WIFI_STA);
    WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
    
    Serial.print("[WiFi] Connecting");
    while (WiFi.status() != WL_CONNECTED) {
        delay(500);
        Serial.print(".");
    }
    Serial.printf("\n[WiFi] Connected! IP: %s\n", WiFi.localIP().toString().c_str());

    // Setup I2S Hardware
    setupI2S();

    // Create FreeRTOS Queue for audio passing (depth = 10 chunks)
    audioRxQueue = xQueueCreate(10, sizeof(AudioChunk_t));

    // Start FreeRTOS Tasks
    xTaskCreatePinnedToCore(micTask, "MicTask", 8192, NULL, 1, NULL, 0);
    xTaskCreatePinnedToCore(spkTask, "SpkTask", 8192, NULL, 1, NULL, 0);

    // Setup WebSocket
    setupWebSocket();
}

void loop() {
    // Keep WiFi alive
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

    // Process WebSocket events and pings
    webSocket.loop();
}
