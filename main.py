import os
import json
import base64
import asyncio
import logging
from fastapi import FastAPI, WebSocket, WebSocketDisconnect
import websockets
from dotenv import load_dotenv

# Load environment variables
load_dotenv()

# Configure logging
logging.basicConfig(
    level=logging.INFO,
    format="%(asctime)s - %(levelname)s - %(message)s"
)
logger = logging.getLogger("gemini-bridge")

GEMINI_MODEL = "models/gemini-2.5-flash-native-audio-latest"

app = FastAPI(title="Gemini Live ESP32 Bridge")


@app.on_event("startup")
async def startup_event():
    print("Server started")
    api_key_set = bool(os.getenv("GEMINI_API_KEY"))
    logger.info("Server started. GEMINI_API_KEY configured: %s", api_key_set)


@app.api_route("/", methods=["GET", "HEAD"])
async def health_check():
    """
    HTTP Health Check Endpoint for Render.
    """
    return {
        "status": "running",
        "service": "Gemini Live ESP32 Bridge"
    }


async def esp32_to_gemini(esp32_ws: WebSocket, gemini_ws):
    """
    Task 1: Stream raw 16kHz PCM audio chunks from ESP32 to Gemini Live WebSocket.
    """
    try:
        while True:
            try:
                message = await esp32_ws.receive()
            except (WebSocketDisconnect, RuntimeError):
                break

            if not message or message.get("type") == "websocket.disconnect":
                break

            bytes_data = message.get("bytes")
            if bytes_data:
                if len(bytes_data) == 0:
                    continue

                print(f"Audio chunk received:\n{len(bytes_data)} bytes")
                logger.info("Audio chunk received: %d bytes", len(bytes_data))

                # Base64 encode PCM audio chunk
                base64_audio = base64.b64encode(bytes_data).decode("utf-8")

                realtime_payload = {
                    "realtimeInput": {
                        "mediaChunks": [
                            {
                                "mimeType": "audio/pcm;rate=24000",
                                "data": base64_audio
                            }
                        ]
                    }
                }

                await gemini_ws.send(json.dumps(realtime_payload))
            elif message.get("text"):
                text_msg = message.get("text")
                logger.debug("Text received from ESP32: %s", text_msg)
                try:
                    data = json.loads(text_msg)
                    if data.get("type") == "stop_recording":
                        # Sending turnComplete manually while streaming realtimeInput 
                        # often crashes the Gemini VAD state machine (Error 1007/1011).
                        # Instead, we send 1.5 seconds of absolute silence. 
                        # Gemini's VAD will hear the silence and naturally conclude the turn!
                        
                        silence_duration_sec = 1.5
                        silence_bytes = b'\x00' * int(24000 * 2 * silence_duration_sec)
                        base64_audio = base64.b64encode(silence_bytes).decode("utf-8")

                        realtime_payload = {
                            "realtimeInput": {
                                "mediaChunks": [
                                    {
                                        "mimeType": "audio/pcm;rate=24000",
                                        "data": base64_audio
                                    }
                                ]
                            }
                        }
                        await gemini_ws.send(json.dumps(realtime_payload))
                        print(f"Sent {silence_duration_sec}s of silence to trigger VAD")
                        logger.info("Sent silence to trigger Gemini VAD")
                except Exception as e:
                    logger.error("Failed to parse text message from ESP32: %s", e)

    except (WebSocketDisconnect, asyncio.CancelledError):
        pass
    except Exception as e:
        logger.error("Error in esp32_to_gemini task: %s", e)


async def gemini_to_esp32(gemini_ws, esp32_ws: WebSocket):
    """
    Task 2: Receive streaming responses from Gemini Live and forward binary PCM audio to ESP32.
    """
    try:
        async for raw_response in gemini_ws:
            if not raw_response:
                continue

            try:
                response = json.loads(raw_response)
                # Log a snippet of the raw response for debugging
                snippet = str(raw_response)[:300]
                logger.info("Raw Gemini msg: %s", snippet)
            except Exception as parse_err:
                logger.error("Failed to parse Gemini JSON response: %s", parse_err)
                continue

            server_content = response.get("serverContent")
            if not server_content or not isinstance(server_content, dict):
                # We might receive other messages like tool calls or turnComplete alone
                continue

            model_turn = server_content.get("modelTurn")
            if not model_turn or not isinstance(model_turn, dict):
                continue

            parts = model_turn.get("parts")
            if not parts or not isinstance(parts, list):
                continue

            for part in parts:
                if not isinstance(part, dict):
                    continue

                # Handle text response debugging
                text_content = part.get("text")
                if text_content:
                    print(f"Gemini text response:\n{text_content}")
                    logger.info("Gemini text response: %s", text_content)

                # Handle inline audio data
                inline_data = part.get("inlineData")
                if inline_data and isinstance(inline_data, dict):
                    mime_type = inline_data.get("mimeType", "")
                    raw_audio_b64 = inline_data.get("data")

                    if raw_audio_b64 and ("audio" in mime_type.lower() or not mime_type):
                        try:
                            audio_bytes = base64.b64decode(raw_audio_b64)
                            logger.info("Gemini audio received: %d bytes", len(audio_bytes))

                            # The ESP32 cannot handle massive 46KB WebSocket frames.
                            # We must slice the audio into smaller chunks (e.g., 1920 bytes) 
                            # to match the ESP32's I2S buffer and prevent fragmentation drops.
                            CHUNK_SIZE = 1920
                            for i in range(0, len(audio_bytes), CHUNK_SIZE):
                                chunk = audio_bytes[i : i + CHUNK_SIZE]
                                await esp32_ws.send_bytes(chunk)
                                
                        except Exception as decode_err:
                            logger.error("Error decoding/sending audio bytes: %s", decode_err)

    except (WebSocketDisconnect, asyncio.CancelledError):
        pass
    except Exception as e:
        logger.error("Error in gemini_to_esp32 task: %s", e)


@app.websocket("/audio")
async def audio_websocket(esp32_ws: WebSocket):
    """
    WebSocket endpoint for ESP32-C3 connection.
    Bridges communication between ESP32 and Google Gemini Live API (BidiGenerateContent).
    """
    await esp32_ws.accept()
    print("ESP32 connected")
    logger.info("ESP32 connected")

    api_key = os.getenv("GEMINI_API_KEY")
    if not api_key or api_key in ("YOUR_KEY", "YOUR_GEMINI_API_KEY_HERE"):
        logger.error("GEMINI_API_KEY environment variable is not configured properly.")
        await esp32_ws.close(code=1008, reason="GEMINI_API_KEY not configured")
        print("ESP32 disconnected")
        return

    # Gemini Live API v1beta BidiGenerateContent WebSocket URL
    gemini_url = (
        "wss://generativelanguage.googleapis.com/ws/"
        f"google.ai.generativelanguage.v1beta.GenerativeService.BidiGenerateContent?key={api_key}"
    )

    masked_key = api_key[:4] + "..." + api_key[-4:] if len(api_key) > 8 else "***"
    masked_url = (
        "wss://generativelanguage.googleapis.com/ws/"
        f"google.ai.generativelanguage.v1beta.GenerativeService.BidiGenerateContent?key={masked_key}"
    )

    print(f"Connecting Gemini Live WebSocket URL:\n{masked_url}")
    logger.info("Connecting Gemini Live WebSocket URL: %s", masked_url)

    try:
        # websockets 12.0: no extra_headers (Content-Type breaks WS upgrade)
        # ping_interval=None: Gemini manages its own keepalive; library pings
        # cause premature close if Gemini doesn't respond to them.
        async with websockets.connect(
            gemini_url,
            ping_interval=None,
            ping_timeout=None,
            max_size=2**24,
            close_timeout=10,
        ) as gemini_ws:
            print("Gemini Live WebSocket connected")
            logger.info("Gemini Live WebSocket connected")

            # Setup message per Gemini Live API v1beta BidiGenerateContent schema
            setup_message = {
                "setup": {
                    "model": GEMINI_MODEL,
                    "generationConfig": {
                        "responseModalities": ["AUDIO"]
                    }
                }
            }

            print(f"Sending setup JSON:\n{json.dumps(setup_message, indent=2)}")
            logger.info("Sending setup JSON: %s", json.dumps(setup_message))

            await gemini_ws.send(json.dumps(setup_message))

            # Wait for first Gemini response and log it completely
            try:
                raw_init_msg = await asyncio.wait_for(gemini_ws.recv(), timeout=15.0)
                print(f"Complete first Gemini server response:\n{raw_init_msg}")
                logger.info("Complete first Gemini response: %s", raw_init_msg)

                init_data = json.loads(raw_init_msg)

                # Handle API errors (INVALID_ARGUMENT, NOT_FOUND, PERMISSION_DENIED, etc.)
                if "error" in init_data:
                    error_info = init_data.get("error", {})
                    error_code = error_info.get("code")
                    error_status = error_info.get("status")
                    error_message = error_info.get("message", "Unknown error")

                    error_formatted = json.dumps(init_data, indent=2)
                    print(f"Gemini API Error [{error_status} / {error_code}]:\n{error_formatted}")
                    logger.error("Gemini API Error [%s]: %s", error_status, error_message)

                    await esp32_ws.close(code=1011, reason=f"Gemini Error: {error_status}")
                    return

                if "setupComplete" not in init_data:
                    setup_complete_received = False
                    while not setup_complete_received:
                        raw_msg = await asyncio.wait_for(gemini_ws.recv(), timeout=15.0)
                        print(f"Gemini server response during setup:\n{raw_msg}")
                        msg_data = json.loads(raw_msg)

                        if "error" in msg_data:
                            print(f"Gemini API Error:\n{json.dumps(msg_data, indent=2)}")
                            await esp32_ws.close(code=1011, reason="Gemini setup rejected")
                            return

                        if "setupComplete" in msg_data:
                            setup_complete_received = True
                            print("Gemini setupComplete received.")
                            break
                else:
                    print("Gemini setupComplete received.")

            except asyncio.TimeoutError:
                print("Gemini setup failed - Timed out waiting for setupComplete (15s)")
                logger.error("Timed out waiting for Gemini setupComplete response.")
                await esp32_ws.close(code=1011, reason="Gemini setup timeout")
                return
            except websockets.exceptions.ConnectionClosedError as e:
                print(f"Gemini closed during setup - code: {e.code}, reason: {e.reason}")
                logger.error("Gemini closed during setup: code=%s, reason=%s", e.code, e.reason)
                await esp32_ws.close(code=1011, reason="Gemini closed during setup")
                return
            except Exception as setup_err:
                print(f"Gemini setup failed - {type(setup_err).__name__}: {setup_err}")
                logger.error("Error during Gemini setup phase: %s: %s", type(setup_err).__name__, setup_err)
                await esp32_ws.close(code=1011, reason="Gemini setup failed")
                return

            logger.info("Setup complete. Starting bi-directional audio streaming.")

            # Start streaming tasks after setupComplete is confirmed
            task1 = asyncio.create_task(esp32_to_gemini(esp32_ws, gemini_ws))
            task2 = asyncio.create_task(gemini_to_esp32(gemini_ws, esp32_ws))

            done, pending = await asyncio.wait(
                [task1, task2],
                return_when=asyncio.FIRST_COMPLETED
            )

            for task in pending:
                task.cancel()
                try:
                    await task
                except asyncio.CancelledError:
                    pass

    except websockets.exceptions.ConnectionClosedError as e:
        print(f"Gemini WebSocket closed - code: {e.code}, reason: {e.reason}")
        logger.error("Gemini WebSocket closed: code=%s, reason=%s", e.code, e.reason)
    except websockets.exceptions.ConnectionClosedOK as e:
        print(f"Gemini WebSocket closed normally - code: {e.code}, reason: {e.reason}")
        logger.info("Gemini WebSocket closed normally: code=%s, reason=%s", e.code, e.reason)
    except websockets.exceptions.InvalidStatusCode as e:
        # websockets 12.0: InvalidStatusCode has status_code and headers
        status_code = e.status_code
        print(f"Gemini connection rejected - HTTP status: {status_code}")
        logger.error("Gemini InvalidStatusCode: HTTP %s", status_code)
    except websockets.exceptions.WebSocketException as e:
        print(f"Gemini WebSocket error: {type(e).__name__}: {e}")
        logger.error("Gemini WebSocket exception: %s: %s", type(e).__name__, e)
    except Exception as e:
        print(f"Gemini connection failed - {type(e).__name__}: {e}")
        logger.error("Gemini connection error: %s: %s", type(e).__name__, e)
    finally:
        print("ESP32 disconnected")
        logger.info("ESP32 disconnected")
        try:
            await esp32_ws.close()
        except Exception:
            pass


if __name__ == "__main__":
    import uvicorn
    port = int(os.getenv("PORT", 8000))
    uvicorn.run("main:app", host="0.0.0.0", port=port, reload=True)
