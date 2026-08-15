import asyncio
import math
import struct
import sys
import websockets


def generate_pcm_chunk(num_samples: int = 512, frequency: float = 440.0, sample_rate: int = 16000) -> bytes:
    """
    Generate a 16-bit 16kHz mono PCM audio chunk (sine wave).
    Matches ESP32 INMP441 audio format: PCM, 16-bit signed, 16000Hz, mono.
    """
    buf = bytearray()
    for i in range(num_samples):
        # 16-bit signed PCM sample (-32768 to 32767)
        sample = int(8000 * math.sin(2 * math.pi * frequency * (i / sample_rate)))
        buf.extend(struct.pack('<h', sample))
    return bytes(buf)


async def test_esp32_bridge(url: str = "ws://127.0.0.1:8000/audio"):
    """
    Simulates an ESP32-C3 microcontroller sending PCM audio chunks to the FastAPI bridge server.
    """
    print(f"Connecting to Gemini Live ESP32 Bridge at: {url}")
    try:
        async with websockets.connect(url) as ws:
            print("Successfully connected to bridge server!")

            async def send_audio_stream():
                print("Streaming simulated 16kHz PCM audio chunks...")
                # Send 20 audio chunks (approx 0.64 seconds total audio)
                for i in range(20):
                    chunk = generate_pcm_chunk(num_samples=512)
                    await ws.send(chunk)
                    print(f"Sent audio chunk #{i + 1}: {len(chunk)} bytes")
                    await asyncio.sleep(0.032)  # 32ms per 512-sample frame at 16kHz

                print("Finished sending audio. Waiting for Gemini response...")

            async def receive_audio_stream():
                try:
                    while True:
                        data = await asyncio.wait_for(ws.recv(), timeout=8.0)
                        if isinstance(data, bytes):
                            print(f"Received Gemini response audio: {len(data)} bytes")
                        else:
                            print(f"Received text message: {data}")
                except asyncio.TimeoutError:
                    print("Finished listening (timeout reached).")

            await asyncio.gather(send_audio_stream(), receive_audio_stream())

    except Exception as e:
        print(f"Error during test: {e}")


if __name__ == "__main__":
    target_url = sys.argv[1] if len(sys.argv) > 1 else "ws://127.0.0.1:8000/audio"
    asyncio.run(test_esp32_bridge(target_url))
