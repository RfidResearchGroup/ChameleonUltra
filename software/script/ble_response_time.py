#!/usr/bin/env python3
"""Times ChameleonUltra responses of different sizes over BLE.

    uv run --with bleak script/ble_response_time.py [--address ADDRESS] [--sniff]

Close other BLE apps and the CLI first, and unplug USB or leave its port closed: an open USB port gets all
the responses. Run it on the old and the new firmware with the same computer or phone at the same distance.

"wait" is the time from sending the command to the first notification. "transfer" is the time from the first
to the last one, which is the part that a deeper notification queue shortens. All commands only read, but
--sniff (Ultra only, about 4 KB) switches to reader mode for a moment and turns on the LF field.
"""

import argparse
import asyncio
import statistics
import struct
import time

from bleak import BleakClient, BleakScanner  # pyrefly: ignore
from chameleon_com import ChameleonCom
from chameleon_enum import Command

NUS_RX = "6e400002-b5a3-f393-e0a9-e50e24dcca9e"
NUS_TX = "6e400003-b5a3-f393-e0a9-e50e24dcca9e"
HEADER_SIZE = 9  # SOF, LRC, command, status, length, LRC
# The device asks for its own connection parameters 5 s after connecting. Measure once they have settled.
SETTLE_S = 8


class Link:
    def __init__(self, client: BleakClient):
        self.client = client
        self.com = ChameleonCom()
        self.received = bytearray()
        self.times: list[float] = []
        self.done = asyncio.Event()

    def on_notify(self, _, data: bytearray):
        self.times.append(time.perf_counter())
        self.received += data
        if len(self.received) >= HEADER_SIZE:
            (length,) = struct.unpack_from("!H", self.received, 6)
            if len(self.received) >= HEADER_SIZE + length + 1:
                self.done.set()

    async def request(self, cmd: Command, data: bytes = b"") -> tuple[float, float]:
        """Send a command and return the wait and transfer times in ms."""
        self.received.clear()
        self.times.clear()
        self.done.clear()
        start = time.perf_counter()
        frame = self.com.make_data_frame_bytes(cmd, data)
        await self.client.write_gatt_char(NUS_RX, frame, response=False)
        await asyncio.wait_for(self.done.wait(), 15)

        body, lrc = self.received[HEADER_SIZE:-1], self.received[-1]
        if self.com.lrc_calc(body) != lrc:
            raise RuntimeError(f"{cmd.name}: response is corrupted")
        return (self.times[0] - start) * 1000, (self.times[-1] - self.times[0]) * 1000

    async def measure(self, cmd: Command, data: bytes, runs: int):
        results = [await self.request(cmd, data) for _ in range(runs)]
        wait, transfer = zip(*results)
        print(
            f"{len(self.received):6} {len(self.times):6} {statistics.median(wait):9.1f}"
            f" {statistics.median(transfer):9.1f} {max(transfer):9.1f}  {cmd.name}"
        )


async def main():
    parser = argparse.ArgumentParser(description="Time responses over BLE")
    parser.add_argument("--address", help="default: the first Chameleon found")
    parser.add_argument("--runs", type=int, default=20)
    parser.add_argument("--sniff", action="store_true", help="add a 4 KB response")
    args = parser.parse_args()

    device = args.address or await BleakScanner.find_device_by_filter(
        lambda d, _: (d.name or "").startswith("Chameleon")
    )
    if device is None:
        raise SystemExit("No Chameleon found")

    async with BleakClient(device) as client:
        link = Link(client)
        await client.start_notify(NUS_TX, link.on_notify)
        await asyncio.sleep(SETTLE_S)
        print(f"MTU {client.mtu_size}, {args.runs} runs, median and worst times in ms")
        print(" bytes  notif      wait  transfer     worst")
        await link.measure(Command.GET_APP_VERSION, b"", args.runs)
        for blocks in (8, 32):
            data = bytes([0, blocks])
            await link.measure(Command.MF1_READ_EMU_BLOCK_DATA, data, args.runs)
        await link.measure(Command.GET_DEVICE_CAPABILITIES, b"", args.runs)
        if args.sniff:
            await link.request(Command.GET_DEVICE_MODE)
            mode = bytes(link.received[HEADER_SIZE:-1])
            await link.request(Command.CHANGE_DEVICE_MODE, b"\x01")
            try:
                await link.measure(Command.LF_SNIFF, b"", args.runs)
            finally:
                await link.request(Command.CHANGE_DEVICE_MODE, mode)


if __name__ == "__main__":
    asyncio.run(main())
