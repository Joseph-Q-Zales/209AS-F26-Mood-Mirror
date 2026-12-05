#!/usr/bin/env python3
"""Provision Walk-up Wi-Fi credentials locally over USB."""
import argparse
import binascii
import getpass
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import warnings

ROOT = Path(__file__).resolve().parents[1]
APP_OFFSET = 0x10000
SETTINGS_OFFSET = APP_OFFSET + 0x400000 - 4096


def network_record(ssid, password):
    """Encode the settings record read by the firmware at startup.

    Parameters
    ----------
    ssid : str
        Network name, 1–32 bytes when UTF-8 encoded.
    password : str
        WPA2 passphrase, 8–63 bytes when UTF-8 encoded.

    Returns
    -------
    bytes
        A 108-byte record with a format marker, padded fields and little-endian CRC32.

    Raises
    ------
    ValueError
        If either field contains a NUL byte or exceeds its encoded length bounds.
    """
    name = ssid.encode("utf-8")
    if not 1 <= len(name) <= 32 or b"\0" in name:
        raise ValueError("SSID must be 1–32 bytes without NUL.")
    phrase = password.encode("utf-8")
    if not 8 <= len(phrase) <= 63 or b"\0" in phrase:
        raise ValueError("Wi-Fi requires an 8–63 byte passphrase.")
    body = struct.pack("<8sB63s32s", b"MMWIFI02", len(phrase), phrase, name)
    return body + struct.pack("<I", binascii.crc32(body))


def main():
    """Write Wi-Fi settings to a board over USB.

    Notes
    -----
    The command takes the port and SSID from the command line and reads the
    passphrase from a hidden terminal prompt. It compares partition tables
    before writing the final settings sector through an anonymous file.

    Raises
    ------
    SystemExit
        If the firmware overlaps reserved flash or the partition tables differ.
    subprocess.CalledProcessError
        If esptool cannot read the partition table or write the settings.
    """
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--port", required=True)
    parser.add_argument("--ssid", required=True)
    args = parser.parse_args()
    build = ROOT / "build"
    app = build / "mood_mirror_walkup_wifi_ha.bin"
    if app.stat().st_size > 0x400000 - 8192:
        raise SystemExit("Application overlaps reserved settings sectors.")
    tool = [sys.executable, "-m", "esptool", "--chip", "esp32s3", "--port", args.port,
            "--baud", "115200"]
    with tempfile.TemporaryDirectory(prefix="walkup-install-") as directory:
        table = Path(directory) / "table.bin"
        subprocess.run(tool + ["read_flash", "0x8000", "0xc00", str(table)], check=True)
        if table.read_bytes() != (build / "partition_table/partition-table.bin").read_bytes():
            raise SystemExit("Board partition table differs from the Walk-up layout. Flash canceled.")
        with warnings.catch_warnings():
            warnings.simplefilter("error", getpass.GetPassWarning)
            record = network_record(args.ssid, getpass.getpass("Wi-Fi password (hidden): "))
        # Pass an anonymous seekable file to esptool. No password in a path,
        # command-line argument, build artifact, or project file.
        with tempfile.TemporaryFile(dir=directory) as secret:
            secret.write(record)
            secret.seek(0)
            fd = secret.fileno()
            subprocess.run(tool + ["--no-stub", "write_flash", "--flash_size", "8MB",
                                   hex(SETTINGS_OFFSET), f"/dev/fd/{fd}"],
                           pass_fds=(fd,), check=True)
    print("Wi-Fi settings updated. Find walkup-mirror in your router's clients and open its IP address over HTTP.")


if __name__ == "__main__":
    main()
