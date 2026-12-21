import sys
import struct
import binascii

TOTAL_IMAGE_SIZE = 262144
FLASH_SECTOR_SIZE = 4096
MAGIC_VALUE = 0xf00d

if len(sys.argv) == 3 and sys.argv[1] == '--verify':
    bin_filename = sys.argv[2]
    with open(bin_filename, 'rb') as f:
        data = f.read()
    assert len(data) == TOTAL_IMAGE_SIZE, f"Expected {TOTAL_IMAGE_SIZE} bytes, got {len(data)}"
    expected_crc = binascii.crc32(data[:-FLASH_SECTOR_SIZE]) & 0xFFFFFFFF
    meta_offset = TOTAL_IMAGE_SIZE - FLASH_SECTOR_SIZE
    magic, ver, stored_crc = struct.unpack('<IHxxI', data[meta_offset:meta_offset + 12])
    assert magic == MAGIC_VALUE, f"Invalid metadata magic: 0x{magic:x}"
    assert stored_crc == expected_crc, f"CRC mismatch: stored=0x{stored_crc:08x}, expected=0x{expected_crc:08x}"
    sys.exit(0)

elf_filename = sys.argv[1]
output_filename = sys.argv[2]
version = sys.argv[3]

with open(elf_filename, 'rb') as f:
    data = f.read()
    assert len(data) == TOTAL_IMAGE_SIZE, f"Expected {TOTAL_IMAGE_SIZE} bytes, got {len(data)}"

    data = data[:-FLASH_SECTOR_SIZE]
    crc32_value = binascii.crc32(data) & 0xFFFFFFFF

with open(output_filename, 'wb') as f:
    f.write(struct.pack('<IHxxI', MAGIC_VALUE, int(version), crc32_value))
