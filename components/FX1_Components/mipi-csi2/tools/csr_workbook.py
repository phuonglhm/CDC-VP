#!/usr/bin/env python3
"""Production generator of the CSI-2 RX register map.

Reads the CSR workbook (FTEL_IP_MIPI_CSI2_RX_CONTROLLER_CSR_V1_4.xlsx, IP 1.2.0;
sheets "Register Definition" and "Memory Map"), checks it and writes the C99
register header used by the model, the C driver and the firmware.

Checks:
- every register's fields cover bits 31..0 exactly once;
- the field reset values compose to the register reset value; a field that
  reads a build parameter (reset "-") is excluded and listed in *_PARAM_MASK;
- offsets are unique and word aligned;
- every register of "Register Definition" appears in "Memory Map" with the same
  symbol, offset and reset value, and with access "Mixed" exactly when its
  non-Reserved fields have more than one access type (otherwise that type);
  "Memory Map" lists no register that "Register Definition" lacks.

A cell that holds only whitespace is empty (the v1.4 workbook has one in the
REGISTER column of a field row).

The workbook is the source of truth; this script never edits it. The CSR test
oracle (tests/data/csr_v14_table.inc) is NOT written here: it comes from the
independent parser tools/csr_oracle.py, which reads the .xlsx XML directly.
Requires openpyxl.
"""
import argparse
import csv
import hashlib
import os
import re
import sys

import openpyxl

ACCESS = ("RO", "RW", "WO", "RW1C")


def cell(v):
    """Cell text with surrounding whitespace removed; None for an empty cell."""
    if v is None:
        return None
    s = str(v).strip()
    return s or None


def parse_bits(text):
    m = re.fullmatch(r"\[(\d+)(?::(\d+))?\]", text.strip())
    if not m:
        raise ValueError(f"bad bit range {text!r}")
    hi = int(m.group(1))
    lo = int(m.group(2)) if m.group(2) is not None else hi
    return hi, lo


def parse_int(text):
    text = str(text).strip().replace("_", "")
    return None if text in ("-", "") else int(text, 0)


def load(path):
    wb = openpyxl.load_workbook(path, data_only=True, read_only=True)
    ws = wb["Register Definition"]
    regs, cur = [], None
    for row_no, row in enumerate(ws.iter_rows(min_row=4, values_only=True), start=4):
        reg, off, field, bits, acc, reset, desc = [cell(c) for c in (tuple(row) + (None,) * 7)[:7]]
        if reg:
            if off is None:
                raise ValueError(f"row {row_no}: register {reg!r} without offset")
            cur = {"name": reg, "offset": int(off, 16), "reset": parse_int(reset),
                   "desc": desc or "", "row": row_no, "fields": []}
            regs.append(cur)
        elif field:
            if cur is None:
                raise ValueError(f"row {row_no}: field {field!r} before any register")
            if bits is None or acc is None or reset is None:
                raise ValueError(f"row {row_no}: field {field!r} incomplete")
            hi, lo = parse_bits(bits)
            cur["fields"].append({"name": field, "hi": hi, "lo": lo, "access": acc,
                                  "reset": parse_int(reset), "desc": " ".join((desc or "").split()),
                                  "row": row_no})
        elif any(c is not None for c in (off, bits, acc, reset, desc)):
            raise ValueError(f"row {row_no}: data without register or field name")
    mm = []
    ws = wb["Memory Map"]
    for row_no, row in enumerate(ws.iter_rows(min_row=5, values_only=True), start=5):
        no, group, name, symbol, off, acc, reset, desc = [cell(c) for c in (tuple(row) + (None,) * 8)[:8]]
        if symbol:
            mm.append({"symbol": symbol, "offset": int(off, 16), "access": acc,
                       "reset": parse_int(reset), "row": row_no})
    return regs, mm


def is_reserved(f):
    return f["name"].lower() == "reserved"


def fmask(f):
    return ((1 << (f["hi"] - f["lo"] + 1)) - 1) << f["lo"]


def check(regs, mm):
    errors = []
    offsets = [r["offset"] for r in regs]
    if len(set(offsets)) != len(offsets):
        errors.append("duplicate offsets")
    for r in regs:
        if r["offset"] % 4:
            errors.append(f"{r['name']}: offset not word aligned")
        covered = 0
        value = 0
        for f in r["fields"]:
            mask = fmask(f)
            if f["access"] not in ACCESS:
                errors.append(f"{r['name']}.{f['name']}: unknown access {f['access']!r}")
            if is_reserved(f) and f["access"] != "RO":
                errors.append(f"{r['name']}.{f['name']}: Reserved field not RO")
            if covered & mask:
                errors.append(f"{r['name']}.{f['name']}: overlapping bits")
            covered |= mask
            value |= ((f["reset"] or 0) << f["lo"]) & mask
        if covered != 0xFFFFFFFF:
            errors.append(f"{r['name']}: fields cover 0x{covered:08X}, not all 32 bits")
        if r["reset"] is None:
            errors.append(f"{r['name']}: no register reset value")
        elif value != (r["reset"] & ~param_mask(r)):
            errors.append(f"{r['name']}: field resets give 0x{value:08X}, register says 0x{r['reset']:08X}")
    by_sym = {m["symbol"]: m for m in mm}
    if len(by_sym) != len(mm):
        errors.append("Memory Map: duplicate symbols")
    for r in regs:
        m = by_sym.get(r["name"])
        if m is None:
            errors.append(f"{r['name']}: missing from Memory Map")
            continue
        types = {f["access"] for f in r["fields"] if not is_reserved(f)}
        want = "Mixed" if len(types) > 1 else (types.pop() if types else "RO")
        if m["offset"] != r["offset"]:
            errors.append(f"{r['name']}: Memory Map offset 0x{m['offset']:02X} != 0x{r['offset']:02X}")
        if m["reset"] != r["reset"]:
            errors.append(f"{r['name']}: Memory Map reset {m['reset']} != {r['reset']}")
        if m["access"] != want:
            errors.append(f"{r['name']}: Memory Map access {m['access']!r}, fields give {want!r}")
    for sym in by_sym.keys() - {r["name"] for r in regs}:
        errors.append(f"Memory Map register {sym} not in Register Definition")
    return errors


def param_mask(r):
    m = 0
    for f in r["fields"]:
        if f["reset"] is None:
            m |= fmask(f)
    return m


def access_mask(r, acc):
    m = 0
    for f in r["fields"]:
        if not is_reserved(f) and f["access"] == acc:
            m |= fmask(f)
    return m


def cross_check_csv(regs, path):
    errors = []
    wb = {(r["name"], f["name"], f["hi"], f["lo"]): (f["access"], f["reset"], f["row"])
          for r in regs for f in r["fields"]}
    with open(path, newline="") as fh:
        rows = list(csv.DictReader(fh))
    seen = set()
    for row in rows:
        key = (row["register"], row["field"]) + parse_bits(row["bits"])
        seen.add(key)
        if key not in wb:
            errors.append(f"CSV row not in workbook: {key}")
            continue
        acc, reset, sheet_row = wb[key]
        if row["access"] != acc or parse_int(row["field_reset"]) != reset or int(row["field_row"]) != sheet_row:
            errors.append(f"CSV mismatch {key}: csv={row['access']},{row['field_reset']},{row['field_row']} "
                          f"workbook={acc},{reset},{sheet_row}")
    for key in wb.keys() - seen:
        errors.append(f"workbook field missing from CSV: {key}")
    return errors


def markdown(regs):
    out = ["| Offset | Register | Reset | Field | Bits | Access | Field reset | Row |",
           "|---|---|---|---|---|---|---|---|"]
    for r in regs:
        first = True
        for f in sorted(r["fields"], key=lambda f: f["lo"]):
            bits = f"[{f['hi']}:{f['lo']}]" if f["hi"] != f["lo"] else f"[{f['hi']}]"
            reset = "param" if f["reset"] is None else f"0x{f['reset']:X}"
            head = (f"0x{r['offset']:02X}", r["name"], f"0x{r['reset']:08X}") if first else ("", "", "")
            out.append(f"| {head[0]} | {head[1]} | {head[2]} | {f['name']} | {bits} | {f['access']} | {reset} | {f['row']} |")
            first = False
    return "\n".join(out)


def ident(name):
    return re.sub(r"[^A-Za-z0-9]", "_", name).upper()


def c_header(regs, workbook, digest):
    """C99 register map: offsets, field shift/mask/width, register resets and access masks."""
    ipv = next(r["reset"] for r in regs if r["name"] == "IP_VERSION")
    nfields = sum(len(r["fields"]) for r in regs)
    out = ["/*",
           " * FX1 MIPI CSI-2 RX controller register map for C firmware (C99).",
           " *",
           f" * GENERATED by tools/csr_workbook.py from {os.path.basename(workbook)}",
           f" * (SHA-256 {digest}),",
           f" * IP_VERSION 0x{ipv:08X}, {len(regs)} registers, {nfields} fields including Reserved.",
           " * Do not edit; regenerate.",
           " * Offsets are relative to the CSI-2 CSR base (VP placeholder 0x11040000,",
           " * fx1/fx1_memory_map.h). Registers are 32-bit; address bits [1:0] are not",
           " * decoded and WSTRB selects the bytes written (workbook Register_Description).",
           " * *_RESET has 0 in the bits of a field that reads a build parameter",
           " * (reset \"-\"); those bits are *_PARAM_MASK. *_RW_MASK / *_RO_MASK /",
           " * *_WO_MASK / *_RW1C_MASK: bits of the non-Reserved fields of that access.",
           " */",
           "#ifndef FX1_CSI2_REGS_H", "#define FX1_CSI2_REGS_H", "",
           f"#define FX1_CSI2_IP_VERSION_EXPECTED 0x{ipv:08X}u",
           "#define FX1_CSI2_CSR_APERTURE_BYTES 0x1000u",
           "#define FX1_CSI2_CSR_DECODED_BYTES  0x100u",
           f"#define FX1_CSI2_REGISTER_COUNT     {len(regs)}u",
           f"#define FX1_CSI2_FIELD_COUNT        {nfields}u", ""]
    for r in regs:
        n = ident(r["name"])
        out.append(f"/* {r['name']} (0x{r['offset']:02X}): {r['desc']} */")
        out.append(f"#define FX1_CSI2_{n} 0x{r['offset']:02X}u")
        out.append(f"#define FX1_CSI2_{n}_RESET 0x{(r['reset'] & ~param_mask(r)):08X}u")
        pm = param_mask(r)
        if pm:
            out.append(f"#define FX1_CSI2_{n}_PARAM_MASK 0x{pm:08X}u")
        for acc in ACCESS:
            m = access_mask(r, acc)
            if m:
                out.append(f"#define FX1_CSI2_{n}_{acc}_MASK 0x{m:08X}u")
        for f in sorted(r["fields"], key=lambda f: f["lo"]):
            if is_reserved(f):
                continue
            fn = f"FX1_CSI2_{n}_{ident(f['name'])}"
            w = f["hi"] - f["lo"] + 1
            out.append(f"#define {fn}_SHIFT {f['lo']}u")
            out.append(f"#define {fn}_WIDTH {w}u")
            out.append(f"#define {fn}_MASK 0x{fmask(f):08X}u")
        out.append("")
    out += ["#endif /* FX1_CSI2_REGS_H */", ""]
    return "\n".join(out)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("workbook")
    ap.add_argument("--csv", help="review field CSV to cross-check (columns register,field,bits,access,field_reset,field_row)")
    ap.add_argument("--markdown", action="store_true", help="print the register/field table")
    ap.add_argument("--c-header", help="write the C99 register header to this path")
    args = ap.parse_args()
    digest = hashlib.sha256(open(args.workbook, "rb").read()).hexdigest()
    regs, mm = load(args.workbook)
    errors = check(regs, mm)
    if args.csv:
        errors += cross_check_csv(regs, args.csv)
    nfields = sum(len(r["fields"]) for r in regs)
    print(f"registers={len(regs)} fields={nfields} memory_map={len(mm)} errors={len(errors)}", file=sys.stderr)
    for e in errors:
        print("ERROR:", e, file=sys.stderr)
    if errors:
        return 1
    if hashlib.sha256(open(args.workbook, "rb").read()).hexdigest() != digest:
        print("ERROR: workbook changed while reading", file=sys.stderr)
        return 1
    if args.markdown:
        print(markdown(regs))
    if args.c_header:
        with open(args.c_header, "w") as fh:
            fh.write(c_header(regs, args.workbook, digest))
    return 0


if __name__ == "__main__":
    sys.exit(main())
