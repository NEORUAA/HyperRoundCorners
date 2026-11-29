#!/usr/bin/env python3
"""Generate HWUI profiles for the reviewed ARM64 ELF builds (requires Capstone 5)."""

import argparse
from collections import Counter
import lzma
import struct
from pathlib import Path

# Keep the order of HwuiFunction. These are symbol RVAs reviewed in each image.
LAYOUTS = (
    ("bixi", "3e205ada757ca16805f9c0d3462c2cf5", 0x66E9B, (
        0x7C14FC, 0x54E35C, 0xAC69C0, 0x5B0A6C, 0x54A8A8, 0x418358, 0x53BEBC,
        0x6D2D30, 0x455BA8, 0xA43878, 0x54F0C8, 0xAC6B70,
        0xA489A0, 0xA4B760, 0xA4B464, 0xA9645C, 0x578FE0, 0xA95F20, 0x4D51CC,
        0xA40164, 0x6C1908, 0x6C1568, 0x6BF13C, 0x6C1350,
        0x5C5910, 0x516220, 0x51C164, 0x4654D4, 0x455734,
        0x682B04, 0x553350, 0x4E3248, 0xA4B0A8,
    )),
    ("pandora", "8282fa40f0a37f2cee884ca8d77fe08f", 0x66E5B, (
        0x7C0F28, 0x54B8A0, 0xAC5CF0, 0x5AFB8C, 0x547DEC, 0x418358, 0x539400,
        0x6D99D0, 0x455BA8, 0xA42BB0, 0x54C60C, 0xAC5EA0,
        0xA47CD8, 0xA4AA98, 0xA4A79C, 0xA9578C, 0x576538, 0xA95250, 0x4D24E8,
        0xA3F49C, 0x6C54E0, 0x6C5140, 0x6C2D14, 0x6C4F28,
        0x5C4A30, 0x513760, 0x5196A8, 0x4654D4, 0x455734,
        0x6275FC, 0x550894, 0x4E0440, 0xA4A3E0,
    )),
)

def sections(data):
    if data[:6] != b"\x7fELF\x02\x01" or struct.unpack_from("<H", data, 18)[0] != 183:
        raise ValueError("Expected a little-endian ARM64 ELF")
    offset = struct.unpack_from("<Q", data, 40)[0]
    stride, count, name_index = struct.unpack_from("<HHH", data, 58)
    headers = [struct.unpack_from("<IIQQQQIIQQ", data, offset + i * stride) for i in range(count)]
    names = headers[name_index][4]
    return {data[names + h[0]:data.index(b"\0", names + h[0])].decode(): h for h in headers}

def content(data, header):
    return data[header[4]:header[4] + header[5]]

def data_segments(data):
    offset = struct.unpack_from("<Q", data, 32)[0]
    stride, count = struct.unpack_from("<HH", data, 54)
    segments = []
    for index in range(count):
        kind, flags, _, address, _, _, size, _ = struct.unpack_from("<IIQQQQQQ", data, offset + index * stride)
        if kind == 1 and flags & 5 == 4:  # PT_LOAD with PF_R, without PF_X
            segments.append((address, address + size, bool(flags & 2)))
    return segments

def reference_offsets(code, address, segments, disassembler):
    from capstone import CS_GRP_BRANCH_RELATIVE, CS_GRP_CALL, CS_GRP_JUMP, CS_GRP_RET
    from capstone.arm64 import ARM64_OP_IMM

    instructions = list(disassembler.disasm(code, address))
    if len(instructions) != len(code) // 4:
        raise ValueError(f"Could not decode function at {address:#x}")

    targets = set()
    for instruction in instructions:
        if instruction.id and instruction.group(CS_GRP_BRANCH_RELATIVE):
            operand = instruction.operands[-1]
            if operand.type == ARM64_OP_IMM:
                targets.add(operand.imm)

    # Track page addresses only across proven straight-line register definitions.
    # Clear provenance at a branch target, control-flow boundary, or data word.
    pages = {}
    references = []
    # ADD Xd, Xn, #imm12 and unsigned-offset LDRB W, LDR W/S/X, STR W.
    address_operands = {
        0x91000000: 1,
        0x39400000: 1,
        0xb9400000: 4,
        0xbd400000: 4,
        0xf9400000: 8,
        0xb9000000: 4,
    }
    aliases = {"fp": "x29", "lr": "x30"}
    for instruction in instructions:
        pc = instruction.address
        if pc in targets:
            pages.clear()
        if not instruction.id:
            pages.clear()
            continue

        word = struct.unpack("<I", instruction.bytes)[0]
        source = (word >> 5) & 31
        opcode = word & 0xffc00000
        scale = address_operands.get(opcode)
        if scale and source in pages:
            producer, page = pages[source]
            target = page + ((word >> 10) & 0xfff) * scale
            for start, end, writable in segments:
                if start <= target and target + scale <= end and (opcode != 0xb9000000 or writable):
                    references.append((pc - address, producer - address, writable))
                    break

        for register in instruction.regs_access()[1]:
            name = instruction.reg_name(register)
            name = aliases.get(name, name)
            if name.startswith(("x", "w")) and name[1:].isdigit():
                pages.pop(int(name[1:]), None)

        if word & 0x9f000000 == 0x90000000 and word & 31 != 31:
            pages[word & 31] = (pc, instruction.operands[1].imm)
        if any(instruction.group(group) for group in (CS_GRP_JUMP, CS_GRP_CALL, CS_GRP_RET)):
            pages.clear()
    return references

def fingerprint(data, instructions=False, references=()):
    fnv = 0xcbf29ce484222325
    if instructions:
        relocated = {offset for offset, _, _ in references}
        canonical = []
        for i, (word,) in enumerate(struct.iter_unpack("<I", data)):
            if word & 0x7c000000 == 0x14000000:
                delta = (word & 0x03ffffff) << 2
                if delta & (1 << 27):
                    delta -= 1 << 28
                if not 0 <= 4 * i + delta < len(data):
                    word &= 0xfc000000
            elif word & 0x1f000000 == 0x10000000:
                word &= 0x9f00001f
            elif 4 * i in relocated:
                word &= ~0x003ffc00
            canonical.append(struct.pack("<I", word))
        data = b"".join(canonical)
    for byte in data:
        fnv = ((fnv ^ byte) * 0x100000001b3) & 0xffffffffffffffff
    return fnv

def layout(path, spec):
    from capstone import CS_ARCH_ARM64, CS_MODE_LITTLE_ENDIAN, Cs

    name, build_id, shader, offsets = spec
    data = path.read_bytes()
    sections_ = sections(data)
    note = content(data, sections_[".note.gnu.build-id"])
    if note[:16] != struct.pack("<III4s", 4, 16, 3, b"GNU\0") or note[16:32].hex() != build_id:
        raise ValueError(f"{path}: Expected {name} Build ID {build_id}")
    debug = lzma.decompress(content(data, sections_[".gnu_debugdata"]))
    symbols = content(debug, sections(debug)[".symtab"]) + content(data, sections_[".dynsym"])
    sizes = {}
    for _, info, _, _, address, size in struct.iter_unpack("<IBBHQQ", symbols):
        if info & 15 == 2 and size:
            sizes[address] = max(sizes.get(address, 0), size)
    text = sections_[".text"]
    instructions = memoryview(data)[text[4]:text[4]+text[5]]
    disassembler = Cs(CS_ARCH_ARM64, CS_MODE_LITTLE_ENDIAN)
    disassembler.detail = True
    disassembler.skipdata = True
    segments = data_segments(data)
    # Count only the short anchors considered by the resolver.
    spans = []
    anchors = set()
    for address in offsets:
        start = address - text[3]
        extent = max(64, sizes[address])
        code = instructions[start:start + extent].tobytes()
        if len(code) != extent or extent % 4 or extent > 0xffff:
            raise ValueError(f"Invalid function extent at {address:#x}")
        refs = reference_offsets(code[:sizes[address]], address, segments, disassembler)
        relocated = {offset for offset, _, _ in refs}
        def fixed(word):
            return word & 0x7c000000 != 0x14000000 and word & 0x1f000000 != 0x10000000
        pairs = [(i, struct.unpack_from("<Q", code, i)[0])
                 for i in range(0, min(len(code) - 7, 96), 4)
                 if i not in relocated and i + 4 not in relocated and
                 all(fixed(word) for word in struct.unpack_from("<II", code, i))]
        spans.append((code, pairs, refs))
        anchors.update(word for _, word in pairs)
    counts = Counter()
    words = struct.iter_unpack("<I", instructions)
    previous = next(words)[0]
    for (word,) in words:
        pair = previous | word << 32
        if pair in anchors:
            counts[pair] += 1
        previous = word
    recipes = []
    for code, pairs, refs in spans:
        anchor_at, anchor = min(pairs, key=lambda pair: (counts[pair[1]], pair[0]))
        recipes.append((anchor_at, anchor, len(code), fingerprint(code, True, refs), refs))
    shader_section = sections_[".rodata"]
    shader_start = shader - shader_section[3] + shader_section[4]
    shader_bytes = data[shader_start:data.index(b"\0", shader_start)]
    return name, build_id, shader, offsets, recipes, shader_bytes

def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("bixi", type=Path)
    parser.add_argument("pandora", type=Path)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    layouts = [layout(path, spec) for path, spec in zip((args.bixi, args.pandora), LAYOUTS)]
    shader = layouts[0][-1]
    if any(entry[-1] != shader for entry in layouts):
        raise ValueError("The reviewed Bloom shader differs between profiles")
    reference_table = []
    reference_ranges = {(): (0, 0)}
    for _, _, _, _, recipes, _ in layouts:
        for _, _, _, _, refs in recipes:
            key = tuple(refs)
            if key not in reference_ranges:
                reference_ranges[key] = (len(reference_table), len(key))
                reference_table.extend(refs)

    lines = ["// Generated by tools/generate_hwui_profiles.py.",
             f"constexpr size_t kBloomShaderSize = {len(shader)};",
             f"constexpr uint64_t kBloomShaderHash = 0x{fingerprint(shader):016x}ULL;",
             "constexpr std::array kDataReferences{"]
    for offset, producer, writable in reference_table:
        lines.append(f"    DataReference{{{offset}, {producer}, {'true' if writable else 'false'}}},")
    lines.extend(["};", "constexpr std::array kLayouts{"])
    for name, build_id, shader_offset, offsets, recipes, _ in layouts:
        lines.append(f'    KnownLayout{{"{name}",')
        lines.append("        {" + ", ".join(f"0x{b:02x}" for b in bytes.fromhex(build_id)) + "},")
        lines.append(f"        0x{shader_offset:x},")
        lines.append("        {" + ", ".join(f"0x{a:x}" for a in offsets) + "},")
        lines.append("        {{")
        for at, word, size, hash_, refs in recipes:
            ref_start, ref_count = reference_ranges[tuple(refs)]
            lines.append(f"            {{{at}, 0x{word:016x}ULL, {size}, 0x{hash_:016x}ULL, "
                         f"{ref_start}, {ref_count}}},")
        lines.extend(["        }},", "    },"])
    lines.extend(["};", ""])
    args.output.write_text("\n".join(lines))

if __name__ == "__main__":
    main()
