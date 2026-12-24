#!/usr/bin/env python3
"""Create the KV buckets example/iceoryx2_cache_poc's tests and demos need.

Talks to a local, throwaway nats-server directly, so CI doesn't also need the
`nats` CLI. Usage: create_kv_buckets.py [PORT]
"""
import json
import socket
import sys
import time

BUCKETS = [
    "mil_by_name", "mil_by_id", "mil_by_security",
    "mil_bridge_test", "mil_security_key_test", "mil_composite_key_test",
]


def connect(port):
    deadline = time.monotonic() + 15
    while True:
        try:
            return socket.create_connection(("127.0.0.1", port), timeout=5)
        except OSError:
            if time.monotonic() > deadline:
                raise
            time.sleep(0.2)


def main():
    stream = connect(int(sys.argv[1]) if len(sys.argv) > 1 else 4222).makefile("rwb")
    stream.readline()  # INFO
    stream.write(b'CONNECT {"verbose":false}\r\nSUB reply 1\r\n')
    for bucket in BUCKETS:
        # What `nats kv add` creates, but in memory.
        config = json.dumps({
            "name": f"KV_{bucket}", "subjects": [f"$KV.{bucket}.>"], "storage": "memory",
            "retention": "limits", "discard": "new", "max_msgs_per_subject": 1, "num_replicas": 1,
            "allow_direct": True, "allow_rollup_hdrs": True, "deny_delete": True,
        }).encode()
        stream.write(b"PUB $JS.API.STREAM.CREATE.KV_%s reply %d\r\n%s\r\n" % (bucket.encode(), len(config), config))
        stream.flush()
        while not (line := stream.readline()).startswith(b"MSG"):
            if not line:
                sys.exit("connection closed by nats-server")
        reply = json.loads(stream.read(int(line.split()[-1]) + 2))
        if "error" in reply:
            sys.exit(f"{bucket}: {reply['error']}")
        print(f"created {bucket}")


if __name__ == "__main__":
    main()
