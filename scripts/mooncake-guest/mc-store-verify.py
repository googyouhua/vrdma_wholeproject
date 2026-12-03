"""Mooncake Store verification over vRDMA (CPU, small segments).

Covers put/get byte-exactness plus the finalized remove() semantics
(verified against master_service.cpp + live runs):
- remove() on a fresh key                    -> 0, key gone
- read (is_exist/get) refreshes the lease; remove() within the
  lease (default TTL 10s)                    -> -706 OBJECT_HAS_LEASE, key kept
- remove(key, force=True)                    -> 0, always deletes
- remove() on missing/expired key            -> -704 OBJECT_NOT_FOUND

Requires a running mooncake_master, e.g.:
  mooncake_master --enable_http_metadata_server \\
      --http_metadata_server_port 8081 --port 50051

Env:
  MC_METADATA_SERVER  e.g. http://127.0.0.1:8081/metadata
  MC_MASTER           e.g. 127.0.0.1:50051
  PROTOCOL            rdma (device must exist, see DEVICE_NAME)
  DEVICE_NAME         RDMA device, e.g. vrdma0 (NOT the ibp6s0 default)
"""
import os

from mooncake.store import MooncakeDistributedStore

OBJECT_NOT_FOUND = -704
OBJECT_HAS_LEASE = -706

META = os.getenv("MC_METADATA_SERVER", "http://127.0.0.1:8081/metadata")
MASTER = os.getenv("MC_MASTER", "127.0.0.1:50051")
PROTO = os.getenv("PROTOCOL", "rdma")
DEV = os.getenv("DEVICE_NAME", "vrdma0")
SEGMENT_MB = int(os.getenv("SEGMENT_MB", "64"))
LOCAL_MB = int(os.getenv("LOCAL_MB", "64"))

store = MooncakeDistributedStore()
ret = store.setup(
    "localhost",
    META,
    SEGMENT_MB * 1024 * 1024,
    LOCAL_MB * 1024 * 1024,
    PROTO,
    DEV,
    MASTER,
)
assert ret == 0, f"setup failed: {ret} (check DEVICE_NAME matches ibv_devices)"
print("setup OK", flush=True)

keys = [f"rdma-verify-key-{i}" for i in range(5)]
vals = [f"kvcache-payload-{i}-" + "x" * 100 for i in range(5)]
for k, v in zip(keys, vals):
    assert store.put(k, v.encode()) == 0, f"put {k} failed"
print("put OK x5", flush=True)
for k, v in zip(keys, vals):
    assert store.is_exist(k) == 1, f"exist {k} failed"
    assert store.get(k) == v.encode(), f"mismatch {k}"
print("get OK x5, all bytes match", flush=True)

store.put("del-direct", b"v")
assert store.remove("del-direct") == 0
assert store.is_exist("del-direct") == 0
print("remove fresh key -> 0, gone", flush=True)

store.put("del-leased", b"v")
assert store.is_exist("del-leased") == 1
assert store.remove("del-leased") == OBJECT_HAS_LEASE, "expected -706"
assert store.get("del-leased") == b"v", "leased key must be kept"
print("remove leased key -> -706 OBJECT_HAS_LEASE, kept", flush=True)

assert store.remove("del-leased", force=True) == 0
assert store.is_exist("del-leased") == 0
print("remove force=True -> 0, gone", flush=True)

assert store.remove("no-such-key") == OBJECT_NOT_FOUND
print("remove missing key -> -704 OBJECT_NOT_FOUND", flush=True)

store.close()
print("STORE_VERIFY_PASS", flush=True)
