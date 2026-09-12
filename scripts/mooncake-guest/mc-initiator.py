"""Mooncake TransferEngine RDMA initiator: random write/clear/read-back loop.

Writes random bytes locally, transfer_sync_write to target, clears local,
transfer_sync_read back, byte-compares. Any mismatch prints MISMATCH.
Exits nonzero with /tmp/mc-initiator-result.txt when fails > 0.

Env:
  TARGET_SERVER_NAME / INITIATOR_SERVER_NAME / MC_METADATA_SERVER / PROTOCOL
  CIRCLE  number of rounds, default 50 (lengths random 16-256 bytes)
"""
import ctypes
import os
import random
import string
import sys
import time

from mooncake.engine import TransferEngine

target = os.getenv("TARGET_SERVER_NAME", "127.0.0.1:12345")
me = os.getenv("INITIATOR_SERVER_NAME", "127.0.0.1:12347")
meta = os.getenv("MC_METADATA_SERVER", "http://127.0.0.1:8080/metadata")
proto = os.getenv("PROTOCOL", "rdma")
circles = int(os.getenv("CIRCLE", "50"))

a = TransferEngine()
assert a.initialize(me, meta, proto, "") == 0, "init failed"
buf = (ctypes.c_char * (4 << 20))()
assert a.register_memory(ctypes.addressof(buf), len(buf)) == 0, "register failed"
src = ctypes.addressof(buf)
dst = 0
for _ in range(30):
    dst = a.get_first_buffer_address(target)
    if dst:
        break
    time.sleep(1)
assert dst != 0, "no target buffer"
print(f"src={hex(src)} dst={hex(dst)}", flush=True)
ctypes._buf_ref = buf
random.seed(1234)
fails = 0
for i in range(circles):
    ln = random.randint(16, 256)
    data = "".join(random.choices(string.ascii_letters + string.digits, k=ln)).encode()
    assert a.write_bytes_to_buffer(src, data, len(data)) == 0
    assert a.transfer_sync_write(target, src, dst, len(data)) == 0, f"[{i}] write failed"
    assert a.write_bytes_to_buffer(src, bytes(len(data)), len(data)) == 0
    assert a.transfer_sync_read(target, src, dst, len(data)) == 0, f"[{i}] read failed"
    back = a.read_bytes_from_buffer(src, len(data))
    if back != data:
        print(f"[{i}] MISMATCH len={ln}", flush=True)
        fails += 1
print(f"done circles={circles} fails={fails}", flush=True)
open("/tmp/mc-initiator-result.txt", "w").write(f"circles={circles} fails={fails}\n")
sys.exit(1 if fails else 0)
