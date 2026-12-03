#!/usr/bin/env python3
import json
import sys

import websocket


def main():
    url = sys.argv[1] if len(sys.argv) > 1 else "ws://127.0.0.1:5002/metadata"
    try:
        connection = websocket.create_connection(url, timeout=5)
    except (OSError, websocket.WebSocketException) as error:
        print("can't connect to {}: {}".format(url, error), file=sys.stderr)
        return 1
    print("connected:", url)

    try:
        while True:
            try:
                message = connection.recv()
            except websocket.WebSocketTimeoutException:
                continue  # no frames yet (no camera or detector idle): keep waiting
            try:
                frame = json.loads(message)
            except ValueError:
                continue
            detections = frame.get("detections", [])
            print(
                "frame={} detector={} objects={}".format(
                    frame.get("frame_id"), frame.get("detector"), len(detections)
                )
            )
    except KeyboardInterrupt:
        print("stopped")
        return 0
    except (OSError, websocket.WebSocketException) as error:
        print("connection lost:", error, file=sys.stderr)
        return 1
    finally:
        # The server only sends frames and never answers a close handshake,
        # so drop the socket instead of waiting for a close frame.
        connection.shutdown()


if __name__ == "__main__":
    try:
        sys.exit(main())
    except KeyboardInterrupt:
        sys.exit(0)
