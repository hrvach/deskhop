# Usage: bin2uf2.py <input.bin> <output.uf2> <pico|pico2>
#
# Converts the firmware to UF2, the format Pico accepts when you copy a file to it.
# UF2 is a list of 512-byte blocks. Each one holds 256 bytes of firmware and the flash address where they go.

import sys

FLASH_START = 0x10000000
BYTES_PER_BLOCK = 256

UF2_MARKER = 0x0a324655     # "UF2\n"
BLOCK_START_MARKER = 0x9e5d5157
BLOCK_END_MARKER = 0x0ab16f30

# Pico ignores the file if this doesn't match the chip
CHIP_ID = {'pico': 0xe48bff56, 'pico2': 0xe48bff59}
CHIP_ID_PRESENT = 0x2000


def to_bytes(numbers):
    return b''.join(number.to_bytes(4, 'little') for number in numbers)


def make_block(firmware_part, block_number, total_blocks, chip_id):
    header = [
        UF2_MARKER,
        BLOCK_START_MARKER,
        CHIP_ID_PRESENT,
        FLASH_START + block_number * BYTES_PER_BLOCK,
        BYTES_PER_BLOCK,
        block_number,
        total_blocks,
        chip_id,
    ]
    padded_part = firmware_part.ljust(476, b'\0')

    return to_bytes(header) + padded_part + to_bytes([BLOCK_END_MARKER])


bin_filename, uf2_filename, board = sys.argv[1:]

with open(bin_filename, 'rb') as f:
    firmware = f.read()

parts = [firmware[i:i + BYTES_PER_BLOCK] for i in range(0, len(firmware), BYTES_PER_BLOCK)]

with open(uf2_filename, 'wb') as f:
    for block_number, part in enumerate(parts):
        f.write(make_block(part, block_number, len(parts), CHIP_ID[board]))
