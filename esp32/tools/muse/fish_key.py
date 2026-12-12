#!/usr/bin/env python3
"""Provision only the runtime Fish TTS key, without resetting the board."""
import argparse
import os
from pathlib import Path
import stat
import sys
import time


class ProvisionError(Exception):
    pass


def read_key(filename):
    path = Path(filename).expanduser()
    repository = Path(__file__).resolve().parents[3]
    if path.resolve().is_relative_to(repository):
        raise ProvisionError("Key file must be outside the repository.")
    flags = os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK
    try:
        fd = os.open(path, flags)
        with os.fdopen(fd, "rb") as source:
            info = os.fstat(source.fileno())
            if not stat.S_ISREG(info.st_mode) or info.st_mode & 0o077:
                raise ProvisionError("Key file must be regular and private (chmod 600).")
            if info.st_uid != os.getuid():
                raise ProvisionError("Key file must belong to the current user.")
            key = source.read(131)
    except OSError:
        raise ProvisionError("Cannot safely read the key file.") from None
    # Permit one conventional final newline, but never trim key whitespace.
    if key.endswith(b"\n"):
        key = key[:-1]
        if key.endswith(b"\r"):
            key = key[:-1]
    if not (4 <= len(key) <= 128 and key.startswith(b"sk-")
            and all(33 <= c <= 126 for c in key)):
        raise ProvisionError("Invalid Fish key file contents.")
    return key


def wait_ack(connection, expected):
    deadline = time.monotonic() + 8
    line = bytearray()
    oversized = False
    while time.monotonic() < deadline:
        chunk = connection.read(1)
        if not chunk:
            continue
        if chunk == b"\n":
            response = bytes(line).removesuffix(b"\r")
            if not oversized and response == expected:
                return
            if not oversized and response == b"@fish_key error":
                raise ProvisionError("Device rejected the Fish key command.")
            line.clear()
            oversized = False
        elif len(line) < 64:
            line.extend(chunk)
        else:
            oversized = True
    raise ProvisionError("No Fish acknowledgement; command was not retried.")


def provision(port, key):
    try:
        import serial
    except ImportError:
        raise ProvisionError("Install pyserial: python3 -m pip install pyserial") from None
    try:
        import termios
    except ImportError:
        raise ProvisionError("Provisioning requires a POSIX serial port.") from None

    class NoResetSerial(serial.Serial):
        # pyserial normally asserts both lines on open. Leave the device's
        # existing modem-control state untouched, including during open.
        def _update_dtr_state(self):
            pass

        def _update_rts_state(self):
            pass

    try:
        with NoResetSerial(port, 115200, timeout=0.1, write_timeout=2,
                           exclusive=True) as connection:
            # Match chat.py's close handling: dropping DTR on close can reset.
            attrs = termios.tcgetattr(connection.fileno())
            attrs[2] &= ~termios.HUPCL
            termios.tcsetattr(connection.fileno(), termios.TCSANOW, attrs)
            connection.reset_input_buffer()
            # Older firmware must never receive the secret via its generic
            # setup fallback. Probe support without writing any NVS value.
            probe = b">fish_key?\n"
            if connection.write(probe) != len(probe):
                raise ProvisionError("Fish support probe failed.")
            wait_ack(connection, b"@fish_key error")
            command = b">fish_key=" + key + b"\n"
            if connection.write(command) != len(command):
                raise ProvisionError("Serial write incomplete; command was not retried.")
            wait_ack(connection, b"@fish_key ok")
    except (serial.SerialException, OSError, termios.error):
        # Never include exception text: serial implementations may include data.
        raise ProvisionError("Serial operation failed; command was not retried.") from None


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--port", required=True, help="explicit serial device path")
    parser.add_argument("--key-file", default="~/.local/share/muse-gadget/fish-tts/api-key")
    parser.add_argument("--clear", action="store_true", help="clear only the Fish TTS key")
    args = parser.parse_args()
    try:
        key = b"" if args.clear else read_key(args.key_file)
        provision(args.port, key)
    except ProvisionError as error:
        print(str(error), file=sys.stderr)
        return 1
    print("@fish_key ok")
    return 0


if __name__ == "__main__":
    sys.exit(main())
