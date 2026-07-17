import sys
import json
import base64
import asyncio
import websockets
import os

async def send_audio(file_path):
    try:
        with open(file_path, "rb") as f:
            audio_bytes = f.read()
        audio_b64 = base64.b64encode(audio_bytes).decode("utf-8")
    except Exception as e:
        print(f"ERROR: Failed to read audio file: {e}", flush=True)
        return

    import glob
    # Clean up any stale permission files from previous crashed sessions
    for stale in glob.glob("/tmp/companion_permission*.txt"):
        try:
            os.remove(stale)
        except Exception:
            pass

    try:
        async with websockets.connect("ws://127.0.0.1:8000/ws") as websocket:
            # Send audio payload
            payload = {
                "type": "companion_audio",
                "audio": audio_b64
            }
            await websocket.send(json.dumps(payload))

            # Listen for responses
            while True:
                response = await websocket.recv()
                data = json.loads(response)
                msg_type = data.get("type")
                
                if msg_type == "companion_status":
                    print(f"STATUS:{data.get('content')}", flush=True)
                elif msg_type == "companion_response":
                    print(f"RESPONSE:{data.get('content')}", flush=True)
                    break
                elif msg_type == "companion_permission_request":
                    tool_name = data.get("tool_name")
                    args = data.get("args")
                    # Serialize args compactly to fit OLED screen
                    args_str = json.dumps(args)
                    print(f"PERMISSION_REQUEST:{tool_name}:{args_str}", flush=True)
                    
                    # Poll for ALLOW/DENY response from daemon
                    granted = False
                    while True:
                        await asyncio.sleep(0.1)
                        if os.path.exists("/tmp/companion_permission.txt"):
                            try:
                                with open("/tmp/companion_permission.txt", "r") as f:
                                    resp = f.read().strip()
                                if resp in ("ALLOW", "DENY"):
                                    os.remove("/tmp/companion_permission.txt")
                                    granted = (resp == "ALLOW")
                                    break
                            except Exception:
                                pass
                    
                    # Send response back to assistant WebSocket
                    await websocket.send(json.dumps({
                        "type": "companion_permission_response",
                        "content": {"granted": granted}
                    }))
    except Exception as e:
        print(f"ERROR: WebSocket connection failed: {e}", flush=True)

if __name__ == "__main__":
    if len(sys.argv) < 2:
        print("ERROR: Missing audio file path", flush=True)
        sys.exit(1)
    asyncio.run(send_audio(sys.argv[1]))
