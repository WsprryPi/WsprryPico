#!/usr/bin/env python3
"""Read-only linked flash reservation and UF2 payload-boundary check."""
import pathlib
import re
import struct
import subprocess
import sys


FLASH_ORIGIN = 0x10000000
CURRENT_APPLICATION_END = 0x103DA000  # First byte of the Signal journals.


def validate_current_image(map_text, uf2):
    length = CURRENT_APPLICATION_END - FLASH_ORIGIN
    if not re.search(rf"^FLASH\s+{FLASH_ORIGIN:#010x}\s+{length:#010x}\s+xr$", map_text, re.M):
        raise ValueError("Linked FLASH must end at the Signal journals")
    validate_uf2(uf2)


def validate_uf2(uf2, application_end=CURRENT_APPLICATION_END):
    if not uf2 or len(uf2) % 512:
        raise ValueError("Invalid UF2 block length")
    for offset in range(0, len(uf2), 512):
        magic0, magic1, flags, address, size = struct.unpack_from("<5I", uf2, offset)
        if ((magic0, magic1) != (0x0A324655, 0x9E5D5157) or
                struct.unpack_from("<I", uf2, offset + 508)[0] != 0x0AB16F30 or
                not 0 < size <= 476):
            raise ValueError("Invalid UF2 header")
        # Pinned picotool emits the RP2350-E10 absolute-family block. Its
        # payload can occupy the final physical page, outside all journals.
        family = struct.unpack_from("<I", uf2, offset + 28)[0]
        workaround = (address == 0x10FFFF00 and flags == 0xA000 and
                      family == 0xE48BFF57 and size == 256 and
                      uf2[offset + 32:offset + 288] == bytes([0xEF]) * 256 and
                      struct.unpack_from("<I", uf2, offset + 288)[0] == 0x9957E304)
        if not workaround and not flags & 1 and not (
                0x10000000 <= address < address + size <= application_end):
            raise ValueError("UF2 payload outside reserved application region")


def main():
    elf = pathlib.Path(sys.argv[1])
    subprocess.run([sys.executable, str(pathlib.Path(__file__).with_name("check_endpoint_image.py")),
                    str(elf)], check=True)
    map_text = pathlib.Path(str(elf) + ".map").read_text()
    # The current Signal layout reserves 0x3da000 onward. Earlier layout
    # boundaries remain available for historical inspection.
    match = re.search(r"^FLASH\s+0x10000000\s+(0x003(?:da000|ea000|ec000|ee000|f[03]000))\s+xr$", map_text, re.MULTILINE)
    if not match:
        raise SystemExit("Missing BTstack, profile, standalone and boot-sector flash reservations")
    try:
        validate_uf2(elf.with_suffix(".uf2").read_bytes(),
                     application_end=0x10000000+int(match.group(1),16))
    except ValueError as error:
        raise SystemExit(str(error)) from None
    print(f"Linked FLASH ends at {0x10000000+int(match.group(1),16):#x}; reserved journals remain outside the image")


if __name__ == '__main__':
    main()
