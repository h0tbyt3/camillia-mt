#!/usr/bin/env python3
"""WDG Link test client -- talks to a T-Deck running Camillia WDGwars EDITION
(or to a WDGWatch / PipBoy-3000) over BLE NUS, using the same JSON-lines
protocol as the Watch Dogs Go game.

    pip install bleak
    python wdg_link_client.py                 # scan, connect, interactive shell
    python wdg_link_client.py --addr AA:BB:.. # connect to a known address

First connection: the OS asks for a PIN -> type the 6 digits shown on the
T-Deck. On Linux/uConsole pair once with bluetoothctl if your bleak/BlueZ
setup has no agent (see docs/WDG_LINK.md).

Shell: type a command name ("status", "nodes", "recon_wifi") or raw JSON
({"cmd":"lora_send","params":{"text":"hola"}}). "send <text>" is a shortcut
for lora_send. Ctrl-D or "quit" to exit. Events are printed as they arrive.
"""
import argparse
import asyncio
import json
import sys

from bleak import BleakClient, BleakScanner

NUS_RX = "6E400002-B5A3-F393-E0A9-E50E24DCCA9E"  # write (client -> device)
NUS_TX = "6E400003-B5A3-F393-E0A9-E50E24DCCA9E"  # notify (device -> client)

_rx_buf = ""


def on_notify(_sender, data: bytearray):
    global _rx_buf
    _rx_buf += data.decode("utf-8", errors="replace")
    while "\n" in _rx_buf:
        line, _rx_buf = _rx_buf.split("\n", 1)
        if not line.strip():
            continue
        try:
            msg = json.loads(line)
            print(json.dumps(msg, indent=2, ensure_ascii=False))
        except json.JSONDecodeError:
            print("<< (no json) " + line)


def build(line: str) -> str:
    line = line.strip()
    if line.startswith("{"):
        return line
    if line.startswith("send "):
        return json.dumps({"cmd": "lora_send", "params": {"text": line[5:]}})
    if line.startswith("dm "):
        _, to, text = line.split(" ", 2)
        return json.dumps({"cmd": "lora_send", "params": {"to": to, "text": text}})
    parts = line.split()
    cmd, args = parts[0], parts[1:]
    if cmd == "nodes" and args:
        return json.dumps({"cmd": "nodes", "params": {"offset": int(args[0]),
                                                      "limit": int(args[1]) if len(args) > 1 else 20}})
    if cmd == "recon_ble" and args:
        return json.dumps({"cmd": "recon_ble", "params": {"duration": int(args[0])}})
    return json.dumps({"cmd": cmd})


async def write_line(client, text: str):
    data = (text + "\n").encode()
    for i in range(0, len(data), 20):
        await client.write_gatt_char(NUS_RX, data[i:i + 20], response=True)


async def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--addr", help="BLE address (skip the scan)")
    ap.add_argument("--prefix", default="PipBoy-", help="advertised name prefix")
    args = ap.parse_args()

    addr = args.addr
    if not addr:
        print(f"Scanning for {args.prefix}* ...")
        devs = await BleakScanner.discover(timeout=8)
        hits = [d for d in devs if (d.name or "").startswith(args.prefix)]
        if not hits:
            sys.exit("not found")
        for d in hits:
            print(f"  {d.address}  {d.name}")
        addr = hits[0].address

    async with BleakClient(addr) as client:
        print(f"connected to {addr}; pairing if needed (PIN on the T-Deck screen)")
        try:
            await client.pair()
        except Exception as e:  # already bonded, or the OS agent handles it
            print(f"(pair: {e})")
        await client.start_notify(NUS_TX, on_notify)
        await write_line(client, json.dumps({"cmd": "version"}))

        loop = asyncio.get_running_loop()

        async def heartbeat():
            # The device drops a link that stays silent for 60 s, like WDGWatch.
            while True:
                await asyncio.sleep(30)
                await write_line(client, json.dumps({"cmd": "ping"}))

        hb = asyncio.create_task(heartbeat())
        try:
            while True:
                line = await loop.run_in_executor(None, sys.stdin.readline)
                if not line or line.strip() in ("quit", "exit"):
                    break
                if line.strip():
                    await write_line(client, build(line))
        finally:
            hb.cancel()


if __name__ == "__main__":
    asyncio.run(main())
