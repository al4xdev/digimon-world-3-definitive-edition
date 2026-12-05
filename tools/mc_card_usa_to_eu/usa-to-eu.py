#!/usr/bin/env python3
"""Convert a Digimon World 3 USA v3 save slot to the EU v4 layout used by
Digimon World 3: Definitive Edition.

This is a layout conversion, not an arbitrary version-byte patch. It maps the
region-specific event-flag groups documented in the DW3 decomp source.

Usage:
    python dw3_usa_v3_to_eu_v4.py input.mcr output.mcd

The input file is never modified. The output is a new raw 128 KiB PS1
memory-card image.
"""
from __future__ import annotations

import argparse
import struct
import sys
from pathlib import Path

CARD_SIZE = 0x20000
CARD_BLOCK_SIZE = 0x2000
SAVE_BLOCKS = 4
SLOT_HEADER = 0x300
SLOT_STRIDE = 0x2700
SLOT_COUNT = 3
USA_SAVE_SIZE = 0x26BC
EU_SAVE_SIZE = 0x26C4

SAVE_NAMES = {
    b"BASLUS-01436DMW3-USA",
    b"BESLES-03936DMW3-EUR",
    b"BISLPS-03446DMW3-JPN",
}
USA_ID = b"BASLUS-01436DMW3-USA"

# (group name, offset in USA GameState, size in bytes)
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

# (group name, offset in EU GameState, size in bytes)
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


def xor_sum(data: bytes | bytearray) -> int:
    value = 0
    for byte in data:
        value ^= byte
    return value


def find_dw3_save_block(card: bytes) -> tuple[int, bytes]:
    """Return (first data block, save identifier), verifying directory chain."""
    if len(card) != CARD_SIZE:
        raise ValueError(f"expected a 128 KiB memory card, got {len(card)} bytes")
    if card[:2] != b"MC":
        raise ValueError("not a raw PS1 memory card: missing 'MC' header")

    found: list[tuple[int, bytes]] = []
    for directory_index in range(1, 16):
        entry_offset = directory_index * 0x80
        entry = card[entry_offset:entry_offset + 0x80]
        if entry[0] != 0x51:
            continue
        save_id = entry[0x0A:0x1E].rstrip(b"\0")
        if save_id not in SAVE_NAMES:
            continue

        chain = [directory_index]
        current = directory_index
        while True:
            next_block = struct.unpack_from("<H", card, current * 0x80 + 8)[0]
            if next_block == 0xFFFF:
                break
            current = next_block + 1
            if not 1 <= current <= 15 or current in chain or len(chain) > 15:
                raise ValueError(f"invalid directory chain for DW3 save at block {directory_index}")
            chain.append(current)

        expected = list(range(directory_index, directory_index + SAVE_BLOCKS))
        if chain != expected:
            raise ValueError(
                f"DW3 save is not stored in {SAVE_BLOCKS} contiguous blocks; found chain {chain}"
            )
        found.append((directory_index, save_id))

    if not found:
        raise ValueError("no DW3 save found in the memory-card directory")
    if len(found) != 1:
        raise ValueError(f"found multiple DW3 save files at blocks {[x[0] for x in found]}; refusing to guess")
    return found[0]


def convert_slot(slot: bytes, slot_number: int) -> tuple[bytes, str]:
    """Return converted v4 slot bytes and a concise status message."""
    if len(slot) != SLOT_STRIDE:
        raise ValueError(f"slot {slot_number}: unexpected slot length")

    version = slot[2]
    if version == 0:
        return slot, f"slot {slot_number}: empty, unchanged"
    if version == 4:
        if xor_sum(slot[4:EU_SAVE_SIZE]) != slot[0]:
            raise ValueError(f"slot {slot_number}: version 4 checksum is invalid")
        return slot, f"slot {slot_number}: already EU v4, checksum valid, unchanged"
    if version != 3:
        raise ValueError(f"slot {slot_number}: version {version} is unsupported (expected v3 or v4)")

    if xor_sum(slot[4:USA_SAVE_SIZE]) != slot[0]:
        raise ValueError(f"slot {slot_number}: USA v3 checksum is invalid; refusing to modify")

    # EU's flags40 is two bytes shorter than USA's. Refuse to discard any set
    # bits in the two USA-only trailing bytes.
    usa_flags40_offset = 0x26A0
    eu_flags40_size = 0x1A
    usa_flags40_size = 0x1C
    discarded = slot[usa_flags40_offset + eu_flags40_size:
                     usa_flags40_offset + usa_flags40_size]
    if any(discarded):
        raise ValueError(
            f"slot {slot_number}: USA-only trailing flags40 bytes are nonzero "
            f"({discarded.hex(' ')}); automatic conversion would lose flags"
        )

    converted = bytearray(slot)
    # Data before the flag groups (0x0000..0x2643) has the same layout in USA/EU.
    # Rebuild the whole EU flag area with zeroes, then copy the common part of
    # each semantically corresponding named group to its EU offset.
    converted[0x2644:EU_SAVE_SIZE] = b"\0" * (EU_SAVE_SIZE - 0x2644)

    eu = {name: (offset, size) for name, offset, size in EU_GROUPS}
    for name, usa_offset, usa_size in USA_GROUPS:
        eu_offset, eu_size = eu[name]
        common_size = min(usa_size, eu_size)
        converted[eu_offset:eu_offset + common_size] = slot[usa_offset:usa_offset + common_size]

    # The target game reads the EU save layout, whose version byte is 4.
    converted[2] = 4
    converted[0] = 0
    converted[0] = xor_sum(converted[4:EU_SAVE_SIZE])

    # Verify the result independently before returning it.
    if xor_sum(converted[4:EU_SAVE_SIZE]) != converted[0]:
        raise AssertionError(f"slot {slot_number}: internal checksum verification failed")
    if converted[:2] != slot[:2] or converted[3:0x2644] != slot[3:0x2644]:
        raise AssertionError(f"slot {slot_number}: common save data unexpectedly changed")

    return bytes(converted), f"slot {slot_number}: USA v3 -> EU v4 converted; checksum 0x{converted[0]:02X}"


def convert_card(input_path: Path, output_path: Path) -> list[str]:
    if input_path.resolve() == output_path.resolve():
        raise ValueError("input and output paths must be different; the source will not be overwritten")
    card = input_path.read_bytes()
    block, save_id = find_dw3_save_block(card)
    save_base = block * CARD_BLOCK_SIZE
    messages = [f"DW3 save identifier: {save_id.decode('ascii', errors='replace')}",
                f"DW3 file starts at memory-card block {block} (offset 0x{save_base:X})"]

    output = bytearray(card)
    any_converted = False
    for slot_number in range(SLOT_COUNT):
        offset = save_base + SLOT_HEADER + slot_number * SLOT_STRIDE
        original_slot = bytes(output[offset:offset + SLOT_STRIDE])
        new_slot, message = convert_slot(original_slot, slot_number)
        output[offset:offset + SLOT_STRIDE] = new_slot
        messages.append(message)
        if original_slot != new_slot:
            any_converted = True

    if not any_converted:
        raise ValueError("no USA v3 slots found; nothing was converted")

    # Validate that the output remains a valid raw card and every non-empty DW3
    # slot now has a valid v4 checksum.
    if output[:2] != b"MC" or len(output) != CARD_SIZE:
        raise AssertionError("output memory-card structure validation failed")
    for slot_number in range(SLOT_COUNT):
        offset = save_base + SLOT_HEADER + slot_number * SLOT_STRIDE
        slot = output[offset:offset + SLOT_STRIDE]
        if slot[2] == 4 and xor_sum(slot[4:EU_SAVE_SIZE]) != slot[0]:
            raise AssertionError(f"output slot {slot_number} failed checksum validation")

    output_path.parent.mkdir(parents=True, exist_ok=True)
    output_path.write_bytes(output)
    messages.append(f"Output written: {output_path}")
    messages.append("Input file was not modified.")
    return messages


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("input", type=Path, help="source raw PS1 memory card (.mcr/.mcd)")
    parser.add_argument("output", type=Path, help="new converted memory card (.mcd)")
    args = parser.parse_args()
    try:
        for message in convert_card(args.input, args.output):
            print(message)
    except (OSError, ValueError) as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
