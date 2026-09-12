"""Mooncake TransferEngine RDMA target (receiver) for vRDMA validation.

Registers a 256 MB buffer (stays under the guest contiguous-DMA limit;
do NOT raise toward 2 GB, see docs/mooncake-vrdma-validation.md) and
sleeps so an initiator can transfer_sync_write/read against it.

Env:
  TARGET_SERVER_NAME  e.g. 127.0.0.1:12345
  MC_METADATA_SERVER  e.g. http://127.0.0.1:8080/metadata
  PROTOCOL            rdma (or tcp for baseline)
  BUFFER_MB           registered megabytes, default 256
"""
import ctypes
import os
import time

from mooncake.engine import TransferEngine

srv = os.getenv("TARGET_SERVER_NAME", "127.0.0.1:12345")
meta = os.getenv("MC_METADATA_SERVER", "http://127.0.0.1:8080/metadata")
proto = os.getenv("PROTOCOL", "rdma")
size_mb = int(os.getenv("BUFFER_MB", "256"))

t = TransferEngine()
assert t.initialize(srv, meta, proto, "") == 0, "init failed"
buf = (ctypes.c_char * (size_mb << 20))()
assert t.register_memory(ctypes.addressof(buf), len(buf)) == 0, "register failed"
addr = ctypes.addressof(buf)
print(f"target ready {srv} addr={hex(addr)} len={len(buf)}", flush=True)
open("/tmp/mc-target-addr.txt", "w").write(hex(addr))
ctypes._buf_ref = buf  # keep the ctypes buffer alive
while True:
    time.sleep(3600)
