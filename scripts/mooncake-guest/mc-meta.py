"""HTTP metadata server for Mooncake TransferEngine tests.

Runs the example KVBootstrapServer from the Mooncake tree on port 8080.
Requires: aiohttp. The Mooncake tree location is configurable via env.
"""
import os
import sys
import time

MOONCAKE_TREE = os.getenv("MOONCAKE_TREE", "/ws/mooncake")
sys.path.insert(
    0,
    os.path.join(
        MOONCAKE_TREE,
        "mooncake-transfer-engine/example/http-metadata-server-python",
    ),
)
from bootstrap_server import KVBootstrapServer  # noqa: E402

PORT = int(os.getenv("MC_META_PORT", "8080"))

srv = KVBootstrapServer(port=PORT)
srv.run()
print(f"metadata server on {PORT}", flush=True)
while True:
    time.sleep(3600)
