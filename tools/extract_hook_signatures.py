#!/usr/bin/env python3
"""Offline PE32+ .pdata masked signature extractor & uniqueness verifier for EDPE.

Usage:
    python tools/extract_hook_signatures.py <path/to/EliteDangerous64.exe>

Pure Python 3 standard library (no external dependencies).
Scans the ENTIRE .pdata table (IMAGE_DIRECTORY_ENTRY_EXCEPTION) for every hook
without early exit, verifying strictly matches == 1, chained UNW_FLAG_CHAININFO
spans, body witnesses, and the r1/r2/r3 PadReader cluster invariant.
"""

from __future__ import annotations

import argparse
import bisect
import pathlib
import struct
import sys
import time
from dataclasses import dataclass
from typing import List, Optional, Sequence, Tuple

UNW_FLAG_CHAININFO = 0x04
DEFAULT_MAX_CHAINED_SPAN = 4096
MAX_CHAIN_DEPTH = 8
MAX_CHAINED_CHUNKS = 16
PAD_CLUSTER_MAX_SPREAD = 0x2000


@dataclass(frozen=True)
class HookTarget:
    name: str
    cpp_prefix: str
    rva: int
    preferred_len: int = 64
    max_len: int = 256
    min_func_size: int = 0
    max_func_size: int = 0
    witnesses_u32: Tuple[int, ...] = ()
    any_witnesses_u32: Tuple[int, ...] = ()
    is_station_opt: bool = True
    is_eng01: bool = False


# Build 337764 (Elite Dangerous Odyssey 4.5.x) verified RVAs
TARGETS_337764: Tuple[HookTarget, ...] = (
    HookTarget(
        name="ViewConstRefresh",
        cpp_prefix="kViewConstRefresh",
        rva=0x0594B70,
        preferred_len=64,
        min_func_size=0x0200,
        max_func_size=0x1000,
        witnesses_u32=(0x250,),
        any_witnesses_u32=(0x28C, 0x290, 0x220, 0x230, 0x228, 0x22C, 0x264),
        is_station_opt=False,
    ),
    HookTarget(
        name="AdmissionStore",
        cpp_prefix="kAdmissionStore",
        rva=0x439FEA0,
        preferred_len=64,
        min_func_size=0x05E9,
        max_func_size=0x1000,
    ),
    HookTarget(
        name="RigVeto",
        cpp_prefix="kRigVeto",
        rva=0x43A8E80,
        preferred_len=64,
        min_func_size=0x0222,
        max_func_size=0x1000,
        witnesses_u32=(0x3A8, 0x370, 0x629),
    ),
    HookTarget(
        name="ProducerB0",
        cpp_prefix="kProducerB0",
        rva=0x43A0C60,
        preferred_len=64,
        min_func_size=0x0100,
        max_func_size=0x1000,
    ),
    HookTarget(
        name="ProducerB1",
        cpp_prefix="kProducerB1",
        rva=0x370ED20,
        preferred_len=64,
        min_func_size=0x0100,
        max_func_size=0x1000,
    ),
    HookTarget(
        name="PadReader0",
        cpp_prefix="kPadReader0",
        rva=0x12F0900,
        preferred_len=64,
        min_func_size=0x0040,
        max_func_size=0x0200,
    ),
    HookTarget(
        name="PadReader1",
        cpp_prefix="kPadReader1",
        rva=0x12F7D90,
        preferred_len=64,
        min_func_size=0x0030,
        max_func_size=0x0200,
    ),
    HookTarget(
        name="PadReader2",
        cpp_prefix="kPadReader2",
        rva=0x12F7BF0,
        preferred_len=64,
        min_func_size=0x0028,
        max_func_size=0x0100,
    ),
    HookTarget(
        name="PadReader3",
        cpp_prefix="kPadReader3",
        rva=0x12F8130,
        preferred_len=64,
        min_func_size=0x0038,
        max_func_size=0x0200,
    ),
    HookTarget(
        name="RenderFrame",
        cpp_prefix="kRenderFrame",
        rva=0x28D0100,
        preferred_len=58,
        min_func_size=0x1000,
        max_func_size=0x2800,
        witnesses_u32=(0x3564, 0x10C8),
        is_station_opt=False,
        is_eng01=True,
    ),
    HookTarget(
        name="RebuildRenderTargets",
        cpp_prefix="kRebuildRenderTargets",
        rva=0x28D70A0,
        preferred_len=62,
        min_func_size=0x0400,
        max_func_size=0x1000,
        witnesses_u32=(0x10C8, 0x3564, 0x359C),
        is_station_opt=False,
        is_eng01=True,
    ),
)


class PeImage:
    def __init__(self, data: bytes) -> None:
        self.data = data
        if len(data) < 0x100 or data[:2] != b"MZ":
            raise ValueError("Not a valid MZ/PE executable")
        e_lfanew = struct.unpack_from("<I", data, 0x3C)[0]
        if data[e_lfanew : e_lfanew + 4] != b"PE\x00\x00":
            raise ValueError("Missing PE\\0\\0 signature")
        machine, num_sec, self.time_date_stamp, _, _, opt_sz, _ = struct.unpack_from(
            "<HHIIIHH", data, e_lfanew + 4
        )
        if machine != 0x8664:
            raise ValueError(f"Unsupported machine 0x{machine:04X} (expected x64 0x8664)")
        opt_off = e_lfanew + 24
        magic = struct.unpack_from("<H", data, opt_off)[0]
        if magic != 0x020B:
            raise ValueError(f"Unsupported optional header magic 0x{magic:04X} (expected PE32+ 0x020B)")
        self.size_of_image = struct.unpack_from("<I", data, opt_off + 56)[0]
        exc_rva, exc_sz = struct.unpack_from("<II", data, opt_off + 112 + 3 * 8)
        if exc_rva == 0 or exc_sz < 12:
            raise ValueError("Missing IMAGE_DIRECTORY_ENTRY_EXCEPTION (.pdata)")

        self.sections: List[Tuple[str, int, int, int, int]] = []
        self.text_sec: Optional[Tuple[int, int, int, int]] = None
        sec_off = opt_off + opt_sz
        for i in range(num_sec):
            o = sec_off + i * 40
            name = data[o : o + 8].rstrip(b"\x00").decode("ascii", "replace")
            vsz, vrva, rsz, rptr = struct.unpack_from("<IIII", data, o + 8)
            self.sections.append((name, vrva, vsz, rptr, rsz))
            if name == ".text":
                self.text_sec = (vrva, vsz, rptr, rsz)
        if self.text_sec is None:
            raise ValueError("Missing .text section")

        self.text_start, text_vsz, self.text_raw, text_rsz = self.text_sec
        self.text_end = self.text_start + min(text_vsz, text_rsz)

        pdata_off = self.rva_to_offset(exc_rva)
        if pdata_off is None or pdata_off + exc_sz > len(data):
            raise ValueError(".pdata out of file bounds")
        self.pdata_count = exc_sz // 12
        self.entries: List[Tuple[int, int, int]] = [
            struct.unpack_from("<III", data, pdata_off + i * 12)
            for i in range(self.pdata_count)
        ]
        self.begins: List[int] = [e[0] for e in self.entries]

    def rva_to_offset(self, rva: int) -> Optional[int]:
        for _, vrva, vsz, rptr, rsz in self.sections:
            if vrva <= rva < vrva + max(vsz, rsz):
                delta = rva - vrva
                if delta < rsz:
                    return rptr + delta
        return None

    def find_entry_index(self, rva: int) -> Optional[int]:
        idx = bisect.bisect_left(self.begins, rva)
        if idx < self.pdata_count and self.begins[idx] == rva:
            return idx
        return None

    def is_chained(self, unwind_rva: int) -> bool:
        if unwind_rva == 0 or (unwind_rva & 1) != 0:
            return True
        uoff = self.rva_to_offset(unwind_rva)
        if uoff is None or uoff + 4 > len(self.data):
            return True
        flags = (self.data[uoff] >> 3) & 0x1F
        return (flags & UNW_FLAG_CHAININFO) != 0

    def is_chained_to_primary(self, unwind_rva: int, primary_begin: int) -> bool:
        cur = unwind_rva
        for _ in range(MAX_CHAIN_DEPTH):
            if cur == 0 or (cur & 1) != 0:
                return False
            uoff = self.rva_to_offset(cur)
            if uoff is None or uoff + 4 > len(self.data):
                return False
            hdr = struct.unpack_from("<I", self.data, uoff)[0]
            flags = (hdr & 0xFF) >> 3
            if (flags & UNW_FLAG_CHAININFO) == 0:
                return False
            count_of_codes = (hdr >> 16) & 0xFF
            aligned_codes = (count_of_codes + 1) & ~1
            chain_off = uoff + 4 + aligned_codes * 2
            if chain_off + 12 > len(self.data):
                return False
            parent_begin, _, parent_unwind = struct.unpack_from("<III", self.data, chain_off)
            if parent_begin == primary_begin:
                return True
            cur = parent_unwind
        return False

    def resolve_chained_span(self, entry_idx: int, max_span: int = DEFAULT_MAX_CHAINED_SPAN) -> Tuple[int, int]:
        begin_rva, end_rva, _ = self.entries[entry_idx]
        if begin_rva < self.text_start or end_rva <= begin_rva or end_rva > self.text_end:
            return 0, 0
        chunks = 1
        j = entry_idx + 1
        while j < self.pdata_count and chunks < MAX_CHAINED_CHUNKS and (end_rva - begin_rva) < max_span:
            nb, ne, nu = self.entries[j]
            if nb != end_rva or ne <= end_rva or ne > self.text_end:
                break
            if not self.is_chained_to_primary(nu, begin_rva):
                break
            end_rva = ne
            j += 1
            chunks += 1
        return end_rva - begin_rva, chunks


def decode_x64_insn(buf: Sequence[int], pos: int) -> Tuple[int, List[int]]:
    """Decode one x86-64 instruction length and return byte offsets to mask (0x00).

    Masks ONLY 4-byte rel32 operands (E8, E9, 0F 80..8F) and RIP-relative disp32
    (ModRM mod == 00 and rm == 101). Fixes everything else (0xFF).
    """
    n = len(buf)
    start = pos
    if pos >= n:
        return 0, []

    op66 = False
    rex = 0
    while pos < n:
        b = buf[pos]
        if b in (0xF0, 0xF2, 0xF3, 0x2E, 0x36, 0x3E, 0x26, 0x64, 0x65, 0x67):
            pos += 1
        elif b == 0x66:
            op66 = True
            pos += 1
        else:
            break
    if pos < n and 0x40 <= buf[pos] <= 0x4F:
        rex = buf[pos]
        pos += 1
    if pos >= n:
        return 0, []

    op = buf[pos]
    pos += 1
    rex_w = (rex & 0x08) != 0
    mask_offs: List[int] = []

    def parse_modrm(p: int) -> Optional[int]:
        if p >= n:
            return None
        modrm = buf[p]
        p += 1
        mod = (modrm >> 6) & 3
        rm = modrm & 7
        if mod != 3 and rm == 4:
            if p >= n:
                return None
            sib = buf[p]
            p += 1
            if mod == 0 and (sib & 7) == 5:
                if p + 4 > n:
                    return None
                p += 4
        if mod == 0 and rm == 5:
            if p + 4 > n:
                return None
            mask_offs.extend(range(p, p + 4))
            p += 4
        elif mod == 1:
            if p + 1 > n:
                return None
            p += 1
        elif mod == 2:
            if p + 4 > n:
                return None
            p += 4
        return p

    if op == 0x0F:
        if pos >= n:
            return 0, []
        op2 = buf[pos]
        pos += 1
        if 0x80 <= op2 <= 0x8F:
            if pos + 4 > n:
                return 0, []
            mask_offs.extend(range(pos, pos + 4))
            return (pos + 4) - start, mask_offs
        if op2 in (
            0x10, 0x11, 0x1F, 0x28, 0x29, 0x2E, 0x2F,
            0x40, 0x41, 0x42, 0x43, 0x44, 0x45, 0x46, 0x47,
            0x48, 0x49, 0x4A, 0x4B, 0x4C, 0x4D, 0x4E, 0x4F,
            0x57,
            0x90, 0x91, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97,
            0x98, 0x99, 0x9A, 0x9B, 0x9C, 0x9D, 0x9E, 0x9F,
            0xAF, 0xB6, 0xB7, 0xBE, 0xBF,
        ):
            p = parse_modrm(pos)
            return (0, []) if p is None else (p - start, mask_offs)
        return 0, []

    if op in (0xE8, 0xE9):
        if pos + 4 > n:
            return 0, []
        mask_offs.extend(range(pos, pos + 4))
        return (pos + 4) - start, mask_offs
    if op == 0xEB or (0x70 <= op <= 0x7F):
        return (0, []) if pos + 1 > n else ((pos + 1) - start, mask_offs)
    if op in (
        0x50, 0x51, 0x52, 0x53, 0x54, 0x55, 0x56, 0x57,
        0x58, 0x59, 0x5A, 0x5B, 0x5C, 0x5D, 0x5E, 0x5F,
        0x90, 0x99, 0xC3, 0xCC,
    ):
        return pos - start, mask_offs
    if 0xB0 <= op <= 0xB7:
        return (0, []) if pos + 1 > n else ((pos + 1) - start, mask_offs)
    if 0xB8 <= op <= 0xBF:
        imm = 8 if rex_w else (2 if op66 else 4)
        return (0, []) if pos + imm > n else ((pos + imm) - start, mask_offs)
    if op in (
        0x01, 0x03, 0x09, 0x0B, 0x21, 0x23, 0x29, 0x2B,
        0x31, 0x32, 0x33, 0x38, 0x39, 0x3A, 0x3B,
        0x63, 0x84, 0x85, 0x88, 0x89, 0x8A, 0x8B, 0x8D,
    ):
        p = parse_modrm(pos)
        return (0, []) if p is None else (p - start, mask_offs)
    if op in (0x80, 0x83, 0xC0, 0xC1, 0xC6):
        p = parse_modrm(pos)
        return (0, []) if (p is None or p + 1 > n) else ((p + 1) - start, mask_offs)
    if op in (0x81, 0xC7):
        imm = 2 if op66 else 4
        p = parse_modrm(pos)
        return (0, []) if (p is None or p + imm > n) else ((p + imm) - start, mask_offs)
    if op == 0xF6:
        if pos >= n:
            return 0, []
        reg = (buf[pos] >> 3) & 7
        p = parse_modrm(pos)
        if p is None:
            return 0, []
        if reg in (0, 1):
            if p + 1 > n:
                return 0, []
            p += 1
        return p - start, mask_offs
    if op == 0xF7:
        if pos >= n:
            return 0, []
        reg = (buf[pos] >> 3) & 7
        p = parse_modrm(pos)
        if p is None:
            return 0, []
        if reg in (0, 1):
            imm = 2 if op66 else 4
            if p + imm > n:
                return 0, []
            p += imm
        return p - start, mask_offs
    if op == 0xFF:
        p = parse_modrm(pos)
        return (0, []) if p is None else (p - start, mask_offs)
    return 0, []


def build_masked_pattern(code: bytes, max_len: int) -> Tuple[bytes, bytes]:
    pos = 0
    mask = bytearray()
    limit = min(len(code), max_len)
    while pos < limit:
        insn_len, mask_offs = decode_x64_insn(code, pos)
        if insn_len == 0 or pos + insn_len > limit:
            break
        mask_set = set(mask_offs)
        for i in range(pos, pos + insn_len):
            mask.append(0x00 if i in mask_set else 0xFF)
        pos += insn_len
    return code[:pos], bytes(mask)


def scan_full_pdata(
    pe: PeImage,
    pat_bytes: bytes,
    pat_mask: bytes,
    min_func_size: int = 0,
    max_func_size: int = 0,
    witnesses_u32: Tuple[int, ...] = (),
    any_witnesses_u32: Tuple[int, ...] = (),
) -> Tuple[List[int], float]:
    t0 = time.perf_counter()
    plen = len(pat_bytes)
    fixed = [(i, pat_bytes[i]) for i in range(plen) if pat_mask[i] == 0xFF]
    b0_val = pat_bytes[0]
    b1_val = pat_bytes[1] if plen >= 2 and pat_mask[1] == 0xFF else None
    w_bytes = [struct.pack("<I", w) for w in witnesses_u32]
    any_w_bytes = [struct.pack("<I", w) for w in any_witnesses_u32]

    data = pe.data
    text_start = pe.text_start
    text_end = pe.text_end
    text_raw = pe.text_raw
    hits: List[int] = []

    for idx, (begin_rva, end_rva, unwind_rva) in enumerate(pe.entries):
        if begin_rva < text_start or end_rva <= begin_rva or begin_rva >= text_end or begin_rva + plen > text_end:
            continue
        off = text_raw + (begin_rva - text_start)
        if data[off] != b0_val:
            continue
        if b1_val is not None and data[off + 1] != b1_val:
            continue
        if not all(data[off + k] == v for k, v in fixed):
            continue
        if pe.is_chained(unwind_rva):
            continue
        span, _ = pe.resolve_chained_span(idx)
        if span < plen:
            continue
        if min_func_size and span < min_func_size:
            continue
        if max_func_size and span > max_func_size:
            continue
        if w_bytes or any_w_bytes:
            body = data[off : off + min(span, 2048)]
            if w_bytes and not all(wb in body for wb in w_bytes):
                continue
            if any_w_bytes and not any(wb in body for wb in any_w_bytes):
                continue
        hits.append(begin_rva)

    elapsed_ms = (time.perf_counter() - t0) * 1000.0
    return hits, elapsed_ms


def verify_admission_store_witnesses(code: bytes) -> bool:
    if len(code) < 0x5E9:
        return False
    w0 = code[0x029]
    if w0 not in (0x48, 0x4C, 0x8B, 0x8D, 0x44, 0x41, 0x0F):
        return False
    if b"\x18" not in code[0x05D : 0x05D + 10]:
        return False
    if struct.pack("<I", 0x234) not in code[0x5C7 : 0x5C7 + 12]:
        return False
    if struct.pack("<I", 0x208) not in code[0x5DD : 0x5DD + 12]:
        return False
    return True


def format_cpp_array(var_name: str, payload: bytes) -> str:
    lines = [f"inline constexpr std::array<uint8_t, {len(payload)}> {var_name} = {{"]
    for i in range(0, len(payload), 12):
        chunk = ", ".join(f"0x{b:02X}" for b in payload[i : i + 12])
        lines.append(f"    {chunk},")
    lines.append("};")
    return "\n".join(lines)


def main() -> int:
    parser = argparse.ArgumentParser(description="Extract and verify EDPE .pdata masked signatures.")
    parser.add_argument("exe_path", help="Path to EliteDangerous64.exe")
    parser.add_argument("--no-cpp", action="store_true", help="Skip printing C++ constexpr arrays")
    args = parser.parse_args()

    exe_path = pathlib.Path(args.exe_path)
    if not exe_path.is_file():
        print(f"ERROR: file not found: {exe_path}", file=sys.stderr)
        return 2

    pe = PeImage(exe_path.read_bytes())
    print(
        f"PE32+ stamp=0x{pe.time_date_stamp:08X} SizeOfImage=0x{pe.size_of_image:08X} "
        f".text=0x{pe.text_start:X}..0x{pe.text_end:X} .pdata={pe.pdata_count} entries"
    )
    print()
    print(
        f"{'Hook':<18} {'RVA':<11} {'Span':<7} {'Chunks':<7} {'PatLen':<7} "
        f"{'Matches':<8} {'ScanMs':<8} {'Status'}"
    )
    print("-" * 82)

    all_ok = True
    cpp_blocks: List[str] = []
    pad_rvas = {}

    for target in TARGETS_337764:
        entry_idx = pe.find_entry_index(target.rva)
        if entry_idx is None:
            print(f"{target.name:<18} 0x{target.rva:07X}  MISSING .pdata entry!")
            all_ok = False
            continue
        span, chunks = pe.resolve_chained_span(entry_idx)
        foff = pe.rva_to_offset(target.rva)
        if foff is None or span <= 0:
            print(f"{target.name:<18} 0x{target.rva:07X}  UNREADABLE!")
            all_ok = False
            continue

        code = pe.data[foff : foff + span]
        limit = min(target.preferred_len, span)
        pat_bytes = b""
        pat_mask = b""
        hits: List[int] = []
        scan_ms = 0.0

        while True:
            pat_bytes, pat_mask = build_masked_pattern(code, limit)
            if len(pat_bytes) == 0:
                break
            hits, scan_ms = scan_full_pdata(
                pe,
                pat_bytes,
                pat_mask,
                min_func_size=target.min_func_size,
                max_func_size=target.max_func_size,
                witnesses_u32=target.witnesses_u32,
                any_witnesses_u32=target.any_witnesses_u32,
            )
            if len(hits) == 1 or limit >= min(target.max_len, span):
                break
            limit = min(limit + 16, target.max_len, span)

        ok = len(hits) == 1 and hits[0] == target.rva
        extra_note = ""
        if target.name == "AdmissionStore":
            w_ok = verify_admission_store_witnesses(code)
            extra_note = " storeWitness=OK" if w_ok else " storeWitness=FAIL"
            ok = ok and w_ok
        elif target.name == "RigVeto":
            w_offs = [code.find(struct.pack("<I", w)) for w in target.witnesses_u32]
            extra_note = " witnesses=" + "/".join(f"0x{w:X}@+0x{o:X}" for w, o in zip(target.witnesses_u32, w_offs))
        elif target.is_eng01:
            w_offs = [code.find(struct.pack("<I", w)) for w in target.witnesses_u32]
            extra_note = " eng01=" + "/".join(f"0x{w:X}@+0x{o:X}" for w, o in zip(target.witnesses_u32, w_offs))
        elif target.name in ("PadReader1", "PadReader2", "PadReader3"):
            pad_rvas[target.name] = target.rva

        status = f"OK{extra_note}" if ok else f"FAIL{extra_note}"
        if not ok:
            all_ok = False

        print(
            f"{target.name:<18} 0x{target.rva:07X}  0x{span:<4X}  {chunks:<7d} {len(pat_bytes):<7d} "
            f"{len(hits):<8d} {scan_ms:<8.1f} {status}"
        )

        if (target.is_station_opt or target.is_eng01) and ok:
            cpp_blocks.append(
                "\n".join(
                    [
                        f"// {target.name} (RVA 0x{target.rva:07X}, span 0x{span:X}, {chunks} chunk(s), {len(pat_bytes)}B, matches=1)",
                        format_cpp_array(f"{target.cpp_prefix}Bytes", pat_bytes),
                        format_cpp_array(f"{target.cpp_prefix}Mask", pat_mask),
                        f"inline constexpr edpe::rva_resolver::MaskedPattern {target.cpp_prefix}Pattern = {{",
                        f"    {target.cpp_prefix}Bytes.data(),",
                        f"    {target.cpp_prefix}Mask.data(),",
                        f"    static_cast<uint16_t>({target.cpp_prefix}Bytes.size()),",
                        f"    0x{target.min_func_size:04X}u,",
                        f"    0x{target.max_func_size:04X}u,",
                        "};",
                    ]
                )
            )

    print()
    if len(pad_rvas) == 3:
        spread = max(pad_rvas.values()) - min(pad_rvas.values())
        cluster_ok = spread <= PAD_CLUSTER_MAX_SPREAD
        if not cluster_ok:
            all_ok = False
        print(
            f"PadReader r1/r2/r3 cluster spread: 0x{spread:X} "
            f"(limit 0x{PAD_CLUSTER_MAX_SPREAD:X}) -> {'OK' if cluster_ok else 'FAIL'}"
        )
    else:
        print("PadReader r1/r2/r3 cluster spread: INCOMPLETE -> FAIL")
        all_ok = False

    if not args.no_cpp and cpp_blocks:
        print("\n// === Generated StationOpt MaskedPatterns (verified matches == 1) ===\n")
        print("\n\n".join(cpp_blocks))

    return 0 if all_ok else 1


if __name__ == "__main__":
    raise SystemExit(main())
