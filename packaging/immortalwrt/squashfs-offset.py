"""Find the SquashFS partition in an x86/64 ImageBuilder EFI image."""
import struct
import sys

SECTOR_SIZE = 512

with open(sys.argv[1], 'rb') as image:
    image.seek(SECTOR_SIZE)
    header = image.read(SECTOR_SIZE)
    if header[:8] != b'EFI PART':
        raise SystemExit('The image has no GPT header')
    table_sector, count, entry_size = struct.unpack_from('<QII', header, 72)
    image.seek(table_sector * SECTOR_SIZE)
    table = image.read(count * entry_size)
    for entry in range(count):
        start, end = struct.unpack_from('<QQ', table, entry * entry_size + 32)
        if not 0 < start <= end:
            continue
        offset = start * SECTOR_SIZE
        image.seek(offset)
        if image.read(4) == b'hsqs':
            print(offset)
            break
    else:
        raise SystemExit('The EFI image has no SquashFS partition')
