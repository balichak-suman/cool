/*
 * ============================================================
 * ESP32-C3 Voice Assistant — Gemini Live Bridge Client
 * ============================================================
 *
 * FIXES APPLIED:
 * 1. Sample rate changed to 24000 Hz to match Gemini Native Audio.
 * 2. I2S configured for 32-bit to fix the INMP441 full-duplex hardware bug.
 * 3. 32-bit to 16-bit conversion applied on microphone read.
 * 4. 16-bit to 32-bit conversion applied on speaker write.
 * 5. Audio handling split into two FreeRTOS tasks (RX and TX).
 * 
 * IMPORTANT HARDWARE NOTE (ESP32-C3):
 * The ESP32-C3 contains exactly ONE I2S peripheral (I2S_NUM_0).
 * It is impossible to use completely separate BCLK and LRC(WS) pins for 
 * RX and TX simultaneously in full-duplex mode.
 * The mic and speaker MUST share the BCLK and WS pins. 
 * I have used your requested pins as follows:
 *   - Clocks (Shared): BCLK = GPIO 6, WS = GPIO 7
 *   - Mic Data (RX)  : SD  = GPIO 10
 *   - Spk Data (TX)  : DIN = GPIO 3 (your requested speaker data pin)
 * Please physically wire MAX98357A BCLK to GPIO 6 and LRC to GPIO 7.
 * ============================================================
 */

#include <WiFi.h>
#include <WebSocketsClient.h>
#include <driver/i2s.h>

// ============================================================
// CONFIGURATION
// ============================================================

// WiFi
const char* WIFI_SSID     = "YOUR_WIFI_SSID";
const char* WIFI_PASSWORD = "YOUR_WIFI_PASSWORD";

// WebSocket server (your Render.com deployment)
const char* WS_HOST       = "your-app.onrender.com";
const uint16_t WS_PORT    = 443;
const char* WS_PATH       = "/audio";
const bool WS_USE_SSL     = true;

// I2S Pins (Clocks must be shared on ESP32-C3)
#define I2S_BCK           6    // Shared BCLK (Mic + Speaker)
#define I2S_WS            7    // Shared WS/LRC (Mic + Speaker)
#define I2S_MIC_DIN       10   // Mic SD
#define I2S_SPK_DOUT      3    // Speaker DIN

// Audio Format
#define SAMPLE_RATE       24000 // Gemini Native Audio rate
#define I2S_PORT          I2S_NUM_0

// FreeRTOS Task Config
#define TASK_STACK_SIZE   8192
#define MIC_CHUNK_SAMPLES 512

// ============================================================
// GLOBALS
// ============================================================

WebSocketsClient webSocket;
volatile bool wsConnected = false;

// Task handles
TaskHandle_t micTaskHandle = NULL;
TaskHandle_t spkTaskHandle = NULL;

// Buffer for receiving Gemini audio from WS
// Using FreeRTOS message buffer or queue for thread-safety between WS and Spk
QueueHandle_t audioRxQueue;

// ============================================================
// I2S HARDWARE INIT
// ============================================================

void setupI2S() {
    // Configure I2S for 32-bit to fix INMP441 full-duplex bug
    const i2s_config_t cfg = {
        .mode                 = (i2s_mode_t)(I2S_MODE_MASTER | I2S_MODE_TX | I2S_MODE_RX),
        .sample_rate          = SAMPLE_RATE,
        .bits_per_sample      = I2S_BITS_PER_SAMPLE_32BIT, // Critical for INMP441 bug
        .channel_format       = I2S_CHANNEL_FMT_ONLY_LEFT,
        .communication_format = I2S_COMM_FORMAT_STAND_I2S,
        .intr_alloc_flags     = ESP_INTR_FLAG_LEVEL1,
        .dma_buf_count        = 8,
        .dma_buf_len          = MIC_CHUNK_SAMPLES,
        .use_apll             = false,
        .tx_desc_auto_clear   = true,
        .fixed_mclk           = 0,
    };

    const i2s_pin_config_t pins = {
        .bck_io_num   = I2S_BCK,
        .ws_io_num    = I2S_WS,
        .data_out_num = I2S_SPK_DOUT,
        .data_in_num  = I2S_MIC_DIN,
    };

    i2s_driver_install(I2S_PORT, &cfg, 0, NULL);
    i2s_set_pin(I2S_PORT, &pins);
    i2s_zero_dma_buffer(I2S_PORT);
    
    Serial.println("[I2S] Initialized 24000Hz, 32-bit (for hardware bug bypass)");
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
        esp_err_t err = i2s_read(I2S_PORT, raw_samples, sizeof(raw_samples), &bytesRead, portMAX_DELAY);
        
        if (err == ESP_OK && bytesRead > 0) {
            int num_samples = bytesRead / 4; // 32-bit = 4 bytes per sample
            
            // Convert 32-bit INMP441 output to standard 16-bit PCM
            for (int i = 0; i < num_samples; i++) {
                // The INMP441 outputs 24-bit data in the 32-bit frame.
                // Shift right by 14 to fit into 16-bit and scale volume slightly.
                pcm_samples[i] = (int16_t)(raw_samples[i] >> 14);
            }

            // Send 16-bit PCM to server
            webSocket.sendBIN((uint8_t*)pcm_samples, num_samples * 2);

            chunksSent++;
            if (chunksSent % 50 == 0) {
                Serial.printf("AUDIO SENT bytes=%u\n", num_samples * 2);
            }
        }
    }
}

// ============================================================
// FreeRTOS TASK 2: SPEAKER PLAYBACK
// ============================================================

// Structure to hold received audio chunks
typedef struct {
    uint8_t* data;
    size_t length;
} AudioChunk_t;

void spkTask(void *pvParameters) {
    AudioChunk_t chunk;
    
    for (;;) {
        // Wait for audio chunk from WebSocket event
        if (xQueueReceive(audioRxQueue, &chunk, portMAX_DELAY) == pdTRUE) {
            
            int num_samples = chunk.length / 2; // received as 16-bit PCM
            int16_t* pcm_samples = (int16_t*)chunk.data;
            
            // Allocate buffer for 32-bit converted data (since I2S is set to 32-bit)
            int32_t* i2s_data = (int32_t*)malloc(num_samples * 4);
            if (i2s_data) {
                for (int i = 0; i < num_samples; i++) {
                    // Shift left by 16 to convert 16-bit PCM to 32-bit for I2S output
                    i2s_data[i] = ((int32_t)pcm_samples[i]) << 16;
                }

                size_t bytesWritten = 0;
                i2s_write(I2S_PORT, i2s_data, num_samples * 4, &bytesWritten, portMAX_DELAY);
                free(i2s_data);
            }
            
            // Free the original chunk data allocated in onWebSocketEvent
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
            Serial.println("CONNECTED");
            Serial.println("MIC STREAMING");
            break;

        case WStype_DISCONNECTED:
            wsConnected = false;
            Serial.println("DISCONNECTED");
            // Clear out any pending audio in the queue
            AudioChunk_t strayChunk;
            while(xQueueReceive(audioRxQueue, &strayChunk, 0) == pdTRUE) {
                free(strayChunk.data);
            }
            break;

        case WStype_BIN:
            // Gemini Audio Received
            if (length > 0) {
                Serial.printf("GEMINI AUDIO RECEIVED bytes=%u\n", length);
                
                // Copy data so WebSocket can free its payload, pass to Spk Task
                AudioChunk_t chunk;
                chunk.length = length;
                chunk.data = (uint8_t*)malloc(length);
                
                if (chunk.data) {
                    memcpy(chunk.data, payload, length);
                    // Send to queue, if queue is full, discard to prevent memory leak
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

    Serial.println("========================================");
    Serial.println(" ESP32-C3 Voice Assistant (24kHz Native)");
    Serial.println("========================================");

    // Setup WiFi
    WiFi.mode(WIFI_STA);
    WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
    while (WiFi.status() != WL_CONNECTED) {
        delay(500);
        Serial.print(".");
    }
    Serial.printf("\n[WiFi] Connected IP %s\n", WiFi.localIP().toString().c_str());

    // Setup I2S Hardware
    setupI2S();

    // Create FreeRTOS Queue for audio passing
    audioRxQueue = xQueueCreate(10, sizeof(AudioChunk_t));

    // Start FreeRTOS Tasks
    xTaskCreatePinnedToCore(micTask, "MicTask", TASK_STACK_SIZE, NULL, 1, &micTaskHandle, 0);
    xTaskCreatePinnedToCore(spkTask, "SpkTask", TASK_STACK_SIZE, NULL, 1, &spkTaskHandle, 0);

    // Setup WebSocket
    setupWebSocket();
}

void loop() {
    // Only handle WebSocket background tasks in main loop
    webSocket.loop();
}
