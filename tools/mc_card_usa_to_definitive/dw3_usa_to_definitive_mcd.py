#!/usr/bin/env python3
"""Convert a Digimon World 3 USA PS1 memory card to the EU MCD format used by
Digimon World 3: Definitive Edition.

This is an MCD-only converter. It does NOT read, create, or modify
card1.def.json; the Definitive Edition launcher handles that file's migration.

It combines two required operations:
  1. USA save layout v3 -> EU save layout v4, by mapping the named event-flag
     groups between the two GameState layouts.
  2. USA directory identifier -> EU directory identifier, followed by a fresh
     XOR checksum for the modified 128-byte directory frame.

Usage:
  python dw3_usa_to_definitive_mcd.py input.mcr output.mcd
  python dw3_usa_to_definitive_mcd.py card1.mcd converted/card1.mcd --dry-run

The input file is never modified. Existing EU v4 slots are validated and kept.
Empty slots are kept unchanged. The script refuses unsupported versions or
non-zero USA-only flag bytes that cannot be represented in the EU layout.
"""
from __future__ import annotations

import argparse
import struct
import sys
from pathlib import Path

CARD_SIZE = 0x20000
FRAME_SIZE = 0x80
CARD_BLOCK_SIZE = 0x2000
SAVE_BLOCK_COUNT = 4
SLOT_HEADER_SIZE = 0x300
SLOT_STRIDE = 0x2700
SLOT_COUNT = 3
USA_SAVE_SIZE = 0x26BC
EU_SAVE_SIZE = 0x26C4

USA_ID = b"BASLUS-01436DMW3-USA"
EU_ID = b"BESLES-03936DMW3-EUR"
SUPPORTED_IDS = {USA_ID, EU_ID}

# (group name, offset in USA GameState, byte size)
USA_GROUPS = [
    ("flags02", 0x2644, 0x0D),
    ("flags04", 0x2651, 0x02),
    ("flags06", 0x2653, 0x01),
    ("flags08", 0x2654, 0x01),
    ("flags0A", 0x2655, 0x02),
    ("flags0C", 0x2657, 0x08),
    ("flags0E", 0x265F, 0x0C),
    ("flags10", 0x266B, 0x02),
    ("flags18", 0x266D, 0x01),
    ("flags1A", 0x266E, 0x09),
    ("flags1C", 0x2677, 0x0B),
    ("flags20", 0x2682, 0x1E),
    ("flags40", 0x26A0, 0x1C),
]

# (group name, offset in EU GameState, byte size)
EU_GROUPS = [
    ("flags02", 0x2644, 0x12),
    ("flags04", 0x2656, 0x02),
    ("flags06", 0x2658, 0x01),
    ("flags08", 0x2659, 0x01),
    ("flags0A", 0x265A, 0x04),
    ("flags0C", 0x265E, 0x08),
    ("flags0E", 0x2666, 0x0C),
    ("flags10", 0x2672, 0x04),
    ("flags18", 0x2676, 0x02),
    ("flags1A", 0x2678, 0x09),
    ("flags1C", 0x2681, 0x0B),
    ("flags20", 0x268C, 0x1E),
    ("flags40", 0x26AA, 0x1A),
]


def xor_bytes(data: bytes | bytearray) -> int:
    value = 0
    for byte in data:
        value ^= byte
    return value


def get_directory_entries(card: bytes | bytearray):
    """Yield (directory_index, frame_offset, frame, state, save_id)."""
    for index in range(1, 16):
        frame_offset = index * FRAME_SIZE
        frame = card[frame_offset:frame_offset + FRAME_SIZE]
        if len(frame) != FRAME_SIZE:
            continue
        save_id = bytes(frame[0x0A:0x1E]).rstrip(b"\0")
        yield index, frame_offset, frame, frame[0], save_id


def locate_dw3_save(card: bytes | bytearray) -> tuple[int, int, bytes]:
    """Find exactly one DW3 memory-card file and validate its 4-block chain.

    Returns (first_data_block_index, directory_frame_offset, save_id).
    """
    if len(card) != CARD_SIZE:
        raise ValueError(f"expected a 128 KiB memory card, got {len(card)} bytes")
    if card[:2] != b"MC":
        raise ValueError("not a raw PS1 memory card: missing 'MC' header")

    matches = [
        (index, frame_offset, save_id)
        for index, frame_offset, _frame, state, save_id in get_directory_entries(card)
        if state == 0x51 and save_id in SUPPORTED_IDS
    ]
    if not matches:
        raise ValueError("no USA/EU Digimon World 3 save found in the memory-card directory")
    if len(matches) != 1:
        raise ValueError(
            "found multiple USA/EU Digimon World 3 saves; refusing to guess which one to convert"
        )

    first_block, frame_offset, save_id = matches[0]
    chain: list[int] = []
    current = first_block
    while True:
        if current < 1 or current > 15 or current in chain or len(chain) >= 15:
            raise ValueError(f"invalid memory-card directory chain starting at block {first_block}")
        chain.append(current)
        entry_offset = current * FRAME_SIZE
        next_block = struct.unpack_from("<H", card, entry_offset + 8)[0]
        if next_block == 0xFFFF:
            break
        current = next_block + 1

    expected = list(range(first_block, first_block + SAVE_BLOCK_COUNT))
    if chain != expected:
        raise ValueError(
            f"DW3 save is not stored in {SAVE_BLOCK_COUNT} contiguous blocks; "
            f"found directory chain {chain}"
        )
    if expected[-1] > 15:
        raise ValueError("DW3 save extends beyond the memory-card data blocks")
    return first_block, frame_offset, save_id


def convert_slot(slot: bytes, slot_number: int) -> tuple[bytes, str]:
    """Convert one 0x2700-byte USA v3 save slot to EU v4, or validate/keep it."""
    if len(slot) != SLOT_STRIDE:
        raise ValueError(f"slot {slot_number}: unexpected slot length {len(slot):#x}")

    version = slot[2]
    if version == 0:
        return slot, f"slot {slot_number}: empty, unchanged"

    if version == 4:
        actual = xor_bytes(slot[4:EU_SAVE_SIZE])
        if actual != slot[0]:
            raise ValueError(
                f"slot {slot_number}: EU v4 checksum mismatch "
                f"(stored 0x{slot[0]:02X}, calculated 0x{actual:02X})"
            )
        return slot, f"slot {slot_number}: EU v4 checksum valid, unchanged"

    if version != 3:
        raise ValueError(
            f"slot {slot_number}: unsupported save version {version}; expected 0, 3, or 4"
        )

    actual = xor_bytes(slot[4:USA_SAVE_SIZE])
    if actual != slot[0]:
        raise ValueError(
            f"slot {slot_number}: USA v3 checksum mismatch "
            f"(stored 0x{slot[0]:02X}, calculated 0x{actual:02X}); refusing to modify"
        )

    # USA stores two more bytes at the end of flags40 than the EU layout.
    # Do not silently discard them if they contain active bits.
    usa_flags40_offset = 0x26A0
    usa_flags40_size = 0x1C
    eu_flags40_size = 0x1A
    usa_only_tail = slot[
        usa_flags40_offset + eu_flags40_size:
        usa_flags40_offset + usa_flags40_size
    ]
    if any(usa_only_tail):
        raise ValueError(
            f"slot {slot_number}: USA-only trailing flags40 bytes are nonzero "
            f"({usa_only_tail.hex(' ')}); conversion would discard data"
        )

    converted = bytearray(slot)
    converted[0x2644:EU_SAVE_SIZE] = b"\0" * (EU_SAVE_SIZE - 0x2644)
    eu_groups = {name: (offset, size) for name, offset, size in EU_GROUPS}

    for name, usa_offset, usa_size in USA_GROUPS:
        eu_offset, eu_size = eu_groups[name]
        copy_size = min(usa_size, eu_size)
        converted[eu_offset:eu_offset + copy_size] = slot[usa_offset:usa_offset + copy_size]

    converted[2] = 4
    converted[0] = xor_bytes(converted[4:EU_SAVE_SIZE])

    if xor_bytes(converted[4:EU_SAVE_SIZE]) != converted[0]:
        raise AssertionError(f"slot {slot_number}: converted checksum verification failed")
    if converted[:2] != slot[:2] or converted[3:0x2644] != slot[3:0x2644]:
        raise AssertionError(f"slot {slot_number}: common save data unexpectedly changed")

    return bytes(converted), (
        f"slot {slot_number}: USA v3 -> EU v4 converted; "
        f"checksum 0x{converted[0]:02X}"
    )


def convert_mcd(input_path: Path, output_path: Path, dry_run: bool = False) -> list[str]:
    if input_path.resolve() == output_path.resolve():
        raise ValueError("input and output paths must differ; the source will never be overwritten")

    original = input_path.read_bytes()
    save_block, directory_offset, original_id = locate_dw3_save(original)
    save_base = save_block * CARD_BLOCK_SIZE
    output = bytearray(original)

    messages = [
        f"Input: {input_path}",
        f"DW3 directory identifier: {original_id.decode('ascii')}",
        f"DW3 data starts at block {save_block} (file offset 0x{save_base:X})",
    ]

    original_frame = original[directory_offset:directory_offset + FRAME_SIZE]
    old_dir_xor = original_frame[0x7F]
    calculated_dir_xor = xor_bytes(original_frame[:0x7F])
    if old_dir_xor == calculated_dir_xor:
        messages.append(f"directory checksum: valid (0x{old_dir_xor:02X})")
    else:
        messages.append(
            f"WARNING: input directory checksum mismatch "
            f"(stored 0x{old_dir_xor:02X}, calculated 0x{calculated_dir_xor:02X}); will repair"
        )

    converted_count = 0
    for slot_number in range(SLOT_COUNT):
        slot_offset = save_base + SLOT_HEADER_SIZE + slot_number * SLOT_STRIDE
        slot = bytes(output[slot_offset:slot_offset + SLOT_STRIDE])
        converted, status = convert_slot(slot, slot_number)
        output[slot_offset:slot_offset + SLOT_STRIDE] = converted
        messages.append(status)
        if slot != converted and slot[2] == 3:
            converted_count += 1

    # Relabel only the directory entry; save payload and directory chain remain intact.
    frame = bytearray(output[directory_offset:directory_offset + FRAME_SIZE])
    if original_id == USA_ID:
        frame[0x0A:0x1E] = EU_ID
        messages.append("directory identifier: USA -> EU")
    else:
        messages.append("directory identifier: already EU")
    frame[0x7F] = xor_bytes(frame[:0x7F])
    output[directory_offset:directory_offset + FRAME_SIZE] = frame
    messages.append(f"directory XOR checksum: 0x{frame[0x7F]:02X}")

    # Final verification: locate the renamed save, validate directory XOR,
    # and verify every non-empty slot as EU v4.
    final_block, final_dir_offset, final_id = locate_dw3_save(output)
    if final_id != EU_ID or final_block != save_block:
        raise AssertionError("final directory identifier or save location verification failed")
    final_frame = output[final_dir_offset:final_dir_offset + FRAME_SIZE]
    if final_frame[0x7F] != xor_bytes(final_frame[:0x7F]):
        raise AssertionError("final directory checksum verification failed")

    for slot_number in range(SLOT_COUNT):
        slot_offset = save_base + SLOT_HEADER_SIZE + slot_number * SLOT_STRIDE
        slot = output[slot_offset:slot_offset + SLOT_STRIDE]
        if slot[2] == 0:
            continue
        if slot[2] != 4 or xor_bytes(slot[4:EU_SAVE_SIZE]) != slot[0]:
            raise AssertionError(f"final slot {slot_number} failed EU v4 validation")

    messages.append(f"converted v3 slots: {converted_count}")
    messages.append("JSON: not read or modified (launcher handles JSON migration)")

    if dry_run:
        messages.append("DRY RUN: no output file written")
    else:
        output_path.parent.mkdir(parents=True, exist_ok=True)
        output_path.write_bytes(output)
        messages.append(f"Output written: {output_path}")
        messages.append("Input file was not modified")
    return messages


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("input", type=Path, help="source raw PS1 memory card (.mcr/.mcd)")
    parser.add_argument("output", type=Path, help="new converted raw memory card (.mcd)")
    parser.add_argument("--dry-run", action="store_true", help="validate and report without writing output")
    args = parser.parse_args()

    try:
        for message in convert_mcd(args.input, args.output, dry_run=args.dry_run):
            print(message)
    except (OSError, ValueError) as exc:
        print(f"ERROR: {exc}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
