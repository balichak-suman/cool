"""
Test: Send text prompt to force Gemini audio response and capture field names.
"""
import asyncio, json, os
import websockets
from dotenv import load_dotenv
load_dotenv()

API_KEY = os.getenv("GEMINI_API_KEY")
URL = f"wss://generativelanguage.googleapis.com/ws/google.ai.generativelanguage.v1beta.GenerativeService.BidiGenerateContent?key={API_KEY}"
MODEL = "models/gemini-2.5-flash-native-audio-latest"

async def main():
    async with websockets.connect(URL, ping_interval=None, max_size=2**24) as ws:
        setup = {"setup": {"model": MODEL, "generationConfig": {"responseModalities": ["AUDIO"]}}}
        await ws.send(json.dumps(setup))
        init = await ws.recv()
        print(f"Setup: {init}\n")

        # Send a text message to trigger Gemini to speak
        text_msg = {
            "clientContent": {
                "turns": [
                    {"role": "user", "parts": [{"text": "Say hello in one short sentence."}]}
                ],
                "turnComplete": True
            }
        }
        print(f"Sending text prompt: {json.dumps(text_msg)}")
        await ws.send(json.dumps(text_msg))

        # Capture all responses
        print("\nListening for responses...")
        try:
            for i in range(100):
                raw = await asyncio.wait_for(ws.recv(), timeout=15.0)
                if isinstance(raw, bytes):
                    raw = raw.decode("utf-8", errors="replace")
                data = json.loads(raw)
                keys = list(data.keys())
                print(f"\n--- Response #{i+1} ---")
                print(f"Top-level keys: {keys}")
                # Print structure for serverContent/server_content
                for k in keys:
                    v = data[k]
                    if isinstance(v, dict):
                        print(f"  {k} keys: {list(v.keys())}")
                        for k2, v2 in v.items():
                            if isinstance(v2, dict):
                                print(f"    {k2} keys: {list(v2.keys())}")
                                for k3, v3 in v2.items():
                                    if isinstance(v3, list) and len(v3) > 0 and isinstance(v3[0], dict):
                                        print(f"      {k3}[0] keys: {list(v3[0].keys())}")
                                        for k4, v4 in v3[0].items():
                                            if isinstance(v4, dict):
                                                print(f"        {k4} keys: {list(v4.keys())}")
                                            elif isinstance(v4, str) and len(v4) > 100:
                                                print(f"        {k4}: <{len(v4)} chars>")
                                            else:
                                                print(f"        {k4}: {v4}")
                            elif isinstance(v2, list):
                                print(f"    {k2}: list[{len(v2)}]")
                            elif isinstance(v2, str) and len(v2) > 100:
                                print(f"    {k2}: <{len(v2)} chars>")
                            else:
                                print(f"    {k2}: {v2}")
                    else:
                        print(f"  {k}: {v}")
        except asyncio.TimeoutError:
            print("\nDone (timeout).")

asyncio.run(main())
