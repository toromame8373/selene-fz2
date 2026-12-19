#!/usr/bin/env python3
"""Minimal FRQ1 client for the FZ2 CFW (manual/diagnostic use).

The production path is the C programs (fz2-tune + ts_grab via the
fz2-ts wrapper); this module is for one-off probing from Python.
Device opening is lazy, transfers time out, transient USB errors
retry, and close() releases the device.  Set FZ2_QUIET=1 to silence
the per-frame log.
"""
import os
import struct
import sys
import time

import usb.core
import usb.util

STAGING = 0x000C4620
HOOK = 0x000EA6FC
VID, PID = 0x04BB, 0x0541
QUIET = bool(os.environ.get("FZ2_QUIET"))

_dev = None
seq = 0


def dev():
    global _dev
    if _dev is None:
        _dev = usb.core.find(idVendor=VID, idProduct=PID)
        if _dev is None:
            raise RuntimeError(f"device {VID:04x}:{PID:04x} not found")
    return _dev


def close():
    global _dev
    if _dev is not None:
        usb.util.dispose_resources(_dev)
        _dev = None


def xfer(dir_, addr, subop, data=None, length=0, timeout=5000, tries=3):
    wv = (((addr >> 16) & 0xFF) << 8) | subop
    wi = addr & 0xFFFF
    last = None
    for t in range(tries):
        try:
            if dir_ == 0x40:
                return dev().ctrl_transfer(0x40, 0xBC, wv, wi, data, timeout)
            return bytes(dev().ctrl_transfer(0xC0, 0xBC, wv, wi, length, timeout))
        except usb.core.USBError as e:
            last = e
            # Timeout / no-device will not heal by resending, and a
            # timed-out dispatch may already have run.
            if e.errno in (110, 19):  # ETIMEDOUT, ENODEV
                raise
            time.sleep(0.1 * (t + 1))
    raise last


def hook_resident():
    """Read-only CFW presence check (hook jump stub), no frame sent."""
    b = xfer(0xC0, HOOK, 0x00, length=8)
    return (len(b) == 8 and b[0] == 0x9B and (b[1] & 0x0F) == 12
            and b[4] == 0x97 and b[5] == 0x0C and b[6] == 0x9F and b[7] == 0xA0)


def call(cmd, arg0=0, arg1=0, data=b""):
    global seq
    seq += 1
    frame = struct.pack(">IIIIII", 0x46525131, seq, cmd, 0, arg0, arg1) \
        + data.ljust(40, b"\0")[:40]
    assert len(frame) == 64
    xfer(0x40, STAGING, 0xC1, frame)
    rep = xfer(0xC0, STAGING, 0x00, length=64)
    if len(rep) != 64:
        raise RuntimeError(f"short reply: {len(rep)} bytes")
    magic, rseq, rcmd, status, a0, a1 = struct.unpack(">IIIiII", rep[:24])
    if magic != 0x46525131 or rseq != seq or rcmd != cmd or status == 0:
        raise RuntimeError(
            f"no CFW answer (magic {magic:08x} seq {rseq} echo 0x{rcmd:02x} "
            f"status {status}); is the CFW installed in RAM?")
    if not QUIET:
        print(f"cmd 0x{cmd:02x} status {status} data {rep[24:].hex()}")
    return status, rep[24:]


def i2c(addr, w=b"", rn=0):
    arg = (addr & 0x7F) | (len(w) << 8) | (rn << 16)
    st, data = call(0x46, arg, 0, bytes(w))
    return st, data[:rn]


if __name__ == "__main__":
    mode = sys.argv[1] if len(sys.argv) > 1 else "probe"
    try:
        if mode == "probe":
            print("hook resident:", hook_resident())
            if hook_resident():
                call(0x10)  # IDENTIFY
        elif mode == "stop":
            call(0x12)  # STOP
        else:
            print(f"usage: {sys.argv[0]} [probe|stop]", file=sys.stderr)
            sys.exit(2)
    finally:
        close()
