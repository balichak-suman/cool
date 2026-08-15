"""
Standalone diagnostic: Tests Gemini Live API WebSocket connection.
Run:  GEMINI_API_KEY=<your-key> python3 diagnose_gemini.py
"""
import asyncio
import json
import os
import sys
import traceback

# Ensure websockets is importable
try:
    import websockets
    print(f"websockets version: {websockets.__version__}")
except ImportError:
    print("ERROR: websockets not installed")
    sys.exit(1)

from dotenv import load_dotenv
load_dotenv()

API_KEY = os.getenv("GEMINI_API_KEY", "")
if not API_KEY or API_KEY in ("YOUR_KEY", "YOUR_GEMINI_API_KEY_HERE"):
    print("ERROR: Set GEMINI_API_KEY environment variable or .env file")
    sys.exit(1)

print(f"API key length: {len(API_KEY)}")
print(f"API key prefix: {API_KEY[:8]}...")

MODEL = "models/gemini-2.5-flash-native-audio-latest"

# All possible URL variants to try
URLS = {
    "v1beta": (
        "wss://generativelanguage.googleapis.com/ws/"
        f"google.ai.generativelanguage.v1beta.GenerativeService.BidiGenerateContent?key={API_KEY}"
    ),
    "v1alpha": (
        "wss://generativelanguage.googleapis.com/ws/"
        f"google.ai.generativelanguage.v1alpha.GenerativeService.BidiGenerateContent?key={API_KEY}"
    ),
}

SETUP_MESSAGE = {
    "setup": {
        "model": MODEL,
        "generationConfig": {
            "responseModalities": ["AUDIO"]
        }
    }
}


async def test_connection(label: str, url: str):
    masked = url.replace(API_KEY, API_KEY[:4] + "..." + API_KEY[-4:])
    print(f"\n{'='*60}")
    print(f"TEST: {label}")
    print(f"URL:  {masked}")
    print(f"{'='*60}")

    try:
        print("  [1] Attempting WebSocket handshake...")
        async with websockets.connect(
            url,
            ping_interval=None,
            ping_timeout=None,
            max_size=2**24,
            close_timeout=10,
        ) as ws:
            print(f"  [2] WebSocket handshake SUCCESS")
            print(f"      Protocol: {ws.subprotocol}")

            print(f"  [3] Sending setup: {json.dumps(SETUP_MESSAGE)}")
            await ws.send(json.dumps(SETUP_MESSAGE))

            print(f"  [4] Waiting for first response (timeout 15s)...")
            try:
                raw = await asyncio.wait_for(ws.recv(), timeout=15.0)
                print(f"  [5] First response received ({len(raw)} chars):")
                print(f"      {raw}")

                data = json.loads(raw)
                if "setupComplete" in data:
                    print(f"  [6] SUCCESS: setupComplete received!")
                elif "error" in data:
                    err = data["error"]
                    print(f"  [6] ERROR from Gemini:")
                    print(f"      Code:    {err.get('code')}")
                    print(f"      Status:  {err.get('status')}")
                    print(f"      Message: {err.get('message')}")
                else:
                    print(f"  [6] Unexpected response (no setupComplete, no error):")
                    print(f"      {json.dumps(data, indent=2)}")

            except asyncio.TimeoutError:
                print(f"  [5] TIMEOUT: No response within 15s")

    except websockets.exceptions.InvalidStatusCode as e:
        print(f"  FAIL: HTTP {e.status_code} during WebSocket handshake")
        if hasattr(e, 'headers') and e.headers:
            for k, v in e.headers.raw_items():
                print(f"      {k}: {v}")
    except websockets.exceptions.ConnectionClosedError as e:
        print(f"  FAIL: Connection closed: code={e.code}, reason={e.reason}")
    except websockets.exceptions.WebSocketException as e:
        print(f"  FAIL: WebSocket error: {type(e).__name__}: {e}")
    except Exception as e:
        print(f"  FAIL: {type(e).__name__}: {e}")
        traceback.print_exc()


async def main():
    print("Gemini Live API Connection Diagnostic")
    print(f"Model: {MODEL}")
    print(f"Setup: {json.dumps(SETUP_MESSAGE, indent=2)}")

    for label, url in URLS.items():
        await test_connection(label, url)

    print(f"\n{'='*60}")
    print("DIAGNOSTIC COMPLETE")
    print(f"{'='*60}")


if __name__ == "__main__":
    asyncio.run(main())
