# Gemini Live ESP32 Bridge (`gemini-live-esp32-bridge`)

A production-ready Python FastAPI WebSocket bridge server designed to connect an **ESP32-C3** microcontroller (with an INMP441 I2S microphone) to **Google Gemini 2.5 Flash Native Audio** via WebSockets.

---

## 🏗️ System Architecture

```
ESP32-C3 + INMP441 Microphone
            │
            │ WebSocket raw PCM stream (ws://.../audio)
            │ 16kHz, 16-bit, Mono
            ▼
FastAPI Bridge Server (Render.com)
            │
            │ Gemini Live WebSocket API (wss://...)
            │ Real-time BidiGenerateContent
            ▼
Google Gemini 2.5 Flash Native Audio
```

The ESP32 does not directly manage Gemini authentication or WebSocket protocols. The bridge server handles authentication, Base64 encoding/decoding, streaming payload formatting, and bi-directional real-time audio forwarding.

---

## 🚀 Quick Start (Local Setup)

### 1. Prerequisites
- Python 3.11+
- A Google Gemini API Key

### 2. Installation
Clone or navigate to the project directory and create a virtual environment:

```bash
python3 -m venv venv
source venv/bin/activate
pip install -r requirements.txt
```

### 3. Environment Configuration
Copy `.env.example` to `.env` and fill in your Gemini API Key:

```bash
cp .env.example .env
```

Edit `.env`:
```env
GEMINI_API_KEY=your_actual_gemini_api_key_here
PORT=8000
```

### 4. Run the Server Locally

```bash
uvicorn main:app --host 0.0.0.0 --port 8000 --reload
```

Verify that the health check endpoint is working:
```bash
curl http://localhost:8000/
```
Expected output:
```json
{
  "status": "running",
  "service": "Gemini Live ESP32 Bridge"
}
```

---

## 🧪 Testing with Python WebSocket Client

Before flashing your ESP32-C3 hardware, test the full audio streaming pipeline using the included Python client (`test_client.py`).

1. Ensure your local server is running with a valid `GEMINI_API_KEY` set in `.env`.
2. In a separate terminal, run:

```bash
python3 test_client.py
```

To test against a remote server (e.g. deployed on Render):
```bash
python3 test_client.py wss://your-app-name.onrender.com/audio
```

### What `test_client.py` does:
- Generates 16kHz 16-bit mono PCM audio chunks simulating the INMP441 microphone.
- Streams chunks to `ws://127.0.0.1:8000/audio`.
- Listens for returning binary audio chunks from Gemini 2.5 Flash and logs byte counts.

---

## 🌐 ESP32 Connection Format

Configure your ESP32 WebSocket client to connect to:

```
ws://<YOUR_RENDER_APP_NAME>.onrender.com/audio
```

- **Protocols**: Standard WebSocket (`ws://` or `wss://` for SSL).
- **Endpoint**: `/audio`
- **Audio Output Format from ESP32**: Raw PCM binary, 16-bit signed, 16000 Hz sample rate, mono channel.
- **Audio Return Format to ESP32**: Raw binary audio bytes (streamed chunk-by-chunk).

---

## ☁️ Deploying on Render.com

This repository includes a pre-configured `render.yaml` Blueprint file.

### Step-by-Step Deployment:
1. Push this repository to GitHub / GitLab.
2. Log into [Render Dashboard](https://dashboard.render.com).
3. Click **New +** -> **Blueprint**.
4. Connect your repository. Render will automatically detect `render.yaml`.
5. Under Environment Variables in Render, set:
   - `GEMINI_API_KEY`: `your_actual_gemini_api_key`
6. Click **Apply**. Render will build and deploy the web service.

---

## 📂 Project Structure

```
.
├── main.py            # FastAPI WebSocket server & Gemini bridge logic
├── test_client.py     # Python test client to verify audio streaming
├── requirements.txt   # Python dependencies
├── render.yaml        # Render.com Blueprint configuration
├── .env.example       # Example environment configuration
└── README.md          # Project documentation
```
