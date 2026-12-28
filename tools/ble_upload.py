#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 TurnerSketch
"""Upload files to a LilyGo T-Dongle S3 over Bluetooth LE (GATT).

The dongle only supports Bluetooth LE (ESP32-S3 has no Classic Bluetooth), so
the standard phone "Send via Bluetooth" (OPP) menu cannot be used.  Instead:

  1. Enable "BLE file upload" on the dongle's /settings web page.
  2. Run this script on a PC (or any device with Python + bleak).

Usage:
    pip install bleak
    python tools/ble_upload.py photo.jpg video.mp4

Files are stored in the root folder of the microSD card.  Use --chunk N if the
BLE connection rejects large writes (default: MTU - 3, at most 244 bytes).
"""

import argparse
import asyncio
import os
import sys

try:
    from bleak import BleakClient, BleakScanner
except ImportError:
    print("The 'bleak' package is required: pip install bleak", file=sys.stderr)
    raise SystemExit(2)

DEVICE_NAME = "TDongle-S3 BLE"
SVC_UUID = "7d2e0001-6a4b-4c3d-9f10-54444f4e474c"
CTL_UUID = "7d2e0002-6a4b-4c3d-9f10-54444f4e474c"
DATA_UUID = "7d2e0003-6a4b-4c3d-9f10-54444f4e474c"
STAT_UUID = "7d2e0004-6a4b-4c3d-9f10-54444f4e474c"


async def find_device(name, timeout):
    print(f"Scanning for '{name}' ({timeout:.0f} s)...")
    devices = await BleakScanner.discover(timeout=timeout)
    for d in devices:
        if d.name == name or (d.name and name in d.name):
            return d
    return None


async def read_status(client):
    value = await client.read_gatt_char(STAT_UUID)
    return bytes(value).decode("utf-8", "replace").strip("\x00")


async def upload_one(client, path, chunk_size):
    name = os.path.basename(path)
    size = os.path.getsize(path)

    await client.write_gatt_char(CTL_UUID, ("START " + name).encode("utf-8"), response=True)
    status = await read_status(client)
    if not status.startswith("READY"):
        raise RuntimeError("device refused the file: " + status)

    sent = 0
    last_print = 0
    with open(path, "rb") as f:
        while True:
            chunk = f.read(chunk_size)
            if not chunk:
                break
            await client.write_gatt_char(DATA_UUID, chunk, response=True)
            sent += len(chunk)
            if sent - last_print >= 64 * 1024 or sent == size:
                last_print = sent
                pct = (sent * 100 // size) if size else 100
                print(f"\r  {name}: {sent}/{size} bytes ({pct}%)", end="", flush=True)
    print()

    await client.write_gatt_char(CTL_UUID, b"END", response=True)
    status = await read_status(client)
    if not status.startswith("OK"):
        raise RuntimeError("upload failed: " + status)
    return status


async def main_async(args):
    for path in args.files:
        if not os.path.isfile(path):
            print(f"Not a file: {path}", file=sys.stderr)
            return 2

    dev = await find_device(args.name, args.timeout)
    if not dev:
        print(
            f"Device '{args.name}' not found. Make sure the dongle is in WiFi mode, "
            "BLE upload is enabled in /settings, and Bluetooth is on.",
            file=sys.stderr,
        )
        return 1

    print(f"Connecting to {dev.name} ({dev.address})...")
    async with BleakClient(dev, timeout=20.0) as client:
        mtu = 0
        try:
            mtu = int(getattr(client, "mtu_size", 0) or 0)
        except Exception:
            mtu = 0
        if args.chunk:
            chunk = args.chunk
        elif mtu > 23:
            chunk = min(244, mtu - 3)
        else:
            chunk = 244
        print(f"Connected. MTU: {mtu or 'unknown'}, chunk size: {chunk} bytes")

        failed = False
        for path in args.files:
            try:
                status = await upload_one(client, path, chunk)
                print(f"OK: {path} -> {status}")
            except Exception as exc:  # noqa: BLE001
                print(f"\nFAILED: {path}: {exc}", file=sys.stderr)
                try:
                    await client.write_gatt_char(CTL_UUID, b"ABORT", response=True)
                except Exception:
                    pass
                failed = True
                break
        return 1 if failed else 0


def main():
    parser = argparse.ArgumentParser(description="Upload files to T-Dongle S3 over BLE")
    parser.add_argument("files", nargs="+", help="files to upload to the microSD root")
    parser.add_argument("--name", default=DEVICE_NAME, help=f"BLE device name (default: {DEVICE_NAME})")
    parser.add_argument("--timeout", type=float, default=8.0, help="scan timeout in seconds")
    parser.add_argument("--chunk", type=int, default=0, help="write size in bytes (default: MTU - 3)")
    args = parser.parse_args()
    try:
        raise SystemExit(asyncio.run(main_async(args)))
    except KeyboardInterrupt:
        raise SystemExit(130)


if __name__ == "__main__":
    main()
