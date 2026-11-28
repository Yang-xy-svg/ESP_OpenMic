"""Recorder first-board checks. See main/BLE.md for setup and interpretation."""
import argparse
import asyncio
import secrets
import time
from contextlib import ExitStack

from bleak import BleakClient


COMMAND = "0000fff3-0000-1000-8000-00805f9b34fb"


async def run(address, port, packets):
    passed = True
    with ExitStack() as resources:
        if port:
            from serial import Serial
            serial = resources.enter_context(Serial(port, 115200, timeout=0.25))
        async with BleakClient(address) as device:
            async def command(message):
                await device.write_gatt_char(COMMAND, message.encode(), response=True)
                return bytes(await device.read_gatt_char(COMMAND)).decode()

            start = time.monotonic()
            for _ in range(packets):
                challenge = "ECHO:" + secrets.token_hex(7)
                if await command(challenge) != challenge:
                    raise ValueError("BLE echo mismatch")
            elapsed = time.monotonic() - start
            print(f"BLE PASS: {packets} verified round trips in {elapsed:.2f} s")

            if await command("SD_TEST") != "SD:PENDING":
                raise ValueError("SD test was not accepted")
            for _ in range(40):
                await asyncio.sleep(0.25)
                result = await command("SD_RESULT")
                if result != "SD:PENDING":
                    break
            print(result)
            passed &= result == "SD:PASS"

            levels = await command("MIC_LEVEL")
            print(levels, "(boot RMS L,R; threshold >300 per channel)")
            passed &= levels.startswith("MIC:") and levels[4:] != "NO_SAMPLE" and all(
                int(v) > 300 for v in levels[4:].split(",")
            ) and len(levels[4:].split(",")) == 2

            token = secrets.token_hex(4)
            if port:
                serial.reset_input_buffer()
            result = await command("USB:" + token)
            print(result)
            if port:
                deadline = time.monotonic() + 5
                received = bytearray()
                marker = ("OPENMIC_USB " + token).encode()
                while marker not in received and time.monotonic() < deadline:
                    received.extend(await asyncio.to_thread(serial.read, 512))
                ok = marker in received and result == "USB:HOST"
                print("USB RX PASS" if ok else "USB RX FAIL")
                passed &= ok
            else:
                print("USB RX SKIPPED (supply --port to verify console data)")
    return 0 if passed else 1


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("address", help="BLE address or platform device identifier")
    parser.add_argument("--port", help="USB Serial/JTAG port, e.g. COM5")
    parser.add_argument("--packets", type=int, default=32)
    args = parser.parse_args()
    if args.packets < 1:
        parser.error("--packets must be positive")
    raise SystemExit(asyncio.run(run(args.address, args.port, args.packets)))
