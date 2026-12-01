#!/usr/bin/env python3
"""Independent CSR oracle of the CSI-2 RX register map (CSR14 workbook).

This parser shares no code with tools/csr_workbook.py (the production
generator) and needs only the Python standard library: it reads the .xlsx as a
zip of SpreadsheetML (workbook, relationships, shared strings, the
"Register Definition" sheet) directly.

Modes:
  csr_oracle.py WORKBOOK --json OUT.json --table OUT.inc
      parse the workbook, write the field snapshot (with the workbook SHA-256)
      and the C++ initializer rows of the CSR contract test.
  csr_oracle.py --from-json SNAPSHOT.json --check-header fx1_csi2_regs.h [--check-table T.inc]
      (CTest, no workbook needed) check every offset, reset, parameter mask,
      access mask and field shift/width/mask of the generated header, the
      register and field counts and IP_VERSION against the snapshot, and that
      the committed test table is the one the snapshot gives.
Exit 0 only when every check passes; each mismatch is printed.
"""
import argparse
import hashlib
import json
import re
import sys
import zipfile
from xml.etree import ElementTree as ET

NS = {"m": "http://schemas.openxmlformats.org/spreadsheetml/2006/main",
      "r": "http://schemas.openxmlformats.org/officeDocument/2006/relationships",
      "p": "http://schemas.openxmlformats.org/package/2006/relationships"}
SHEET = "Register Definition"


def col_index(ref):
    letters = "".join(ch for ch in ref if ch.isalpha())
    n = 0
    for ch in letters:
        n = n * 26 + (ord(ch.upper()) - 64)
    return n - 1


def read_rows(path):
    """Rows of the Register Definition sheet: {row number: {column index: text}}."""
    z = zipfile.ZipFile(path)
    wb = ET.fromstring(z.read("xl/workbook.xml"))
    rid = None
    for s in wb.find("m:sheets", NS):
        if s.get("name") == SHEET:
            rid = s.get("{%s}id" % NS["r"])
    if rid is None:
        raise SystemExit(f"sheet {SHEET!r} not found")
    rels = ET.fromstring(z.read("xl/_rels/workbook.xml.rels"))
    target = next(r.get("Target") for r in rels if r.get("Id") == rid)
    target = target.lstrip("/")
    if not target.startswith("xl/"):
        target = "xl/" + target
    strings = []
    if "xl/sharedStrings.xml" in z.namelist():
        for si in ET.fromstring(z.read("xl/sharedStrings.xml")).findall("m:si", NS):
            strings.append("".join(t.text or "" for t in si.iter("{%s}t" % NS["m"])))
    rows = {}
    for row in ET.fromstring(z.read(target)).iter("{%s}row" % NS["m"]):
        rn = int(row.get("r"))
        cells = {}
        for c in row.findall("m:c", NS):
            t = c.get("t")
            v = c.find("m:v", NS)
            if t == "s":
                text = strings[int(v.text)]
            elif t == "inlineStr":
                text = "".join(x.text or "" for x in c.iter("{%s}t" % NS["m"]))
            else:
                text = v.text if v is not None else None
            if text is not None and text.strip() != "":
                cells[col_index(c.get("r"))] = text.strip()
        rows[rn] = cells
    return rows


def number(text):
    t = text.replace("_", "").strip()
    if t == "-":
        return None
    return int(t, 16) if t.lower().startswith("0x") else int(t)


def bit_range(text):
    inner = text.strip()
    if not (inner.startswith("[") and inner.endswith("]")):
        raise SystemExit(f"bad bit range {text!r}")
    parts = inner[1:-1].split(":")
    hi = int(parts[0])
    lo = int(parts[1]) if len(parts) == 2 else hi
    return hi, lo


def parse(path):
    rows = read_rows(path)
    regs = []
    for rn in sorted(rows):
        if rn < 4:
            continue
        c = rows[rn]
        if 0 in c:  # REGISTER column
            regs.append({"name": c[0], "offset": int(c[1], 16), "reset": number(c[5]), "row": rn, "fields": []})
        elif 2 in c:  # BIT NAME column
            hi, lo = bit_range(c[3])
            regs[-1]["fields"].append({"name": c[2], "hi": hi, "lo": lo, "access": c[4],
                                       "reset": number(c[5]), "row": rn})
    return regs


def mask(hi, lo):
    return ((1 << (hi - lo + 1)) - 1) << lo


def expected_defines(regs):
    """What the header must define, computed from the snapshot."""
    d = {"FX1_CSI2_REGISTER_COUNT": len(regs),
         "FX1_CSI2_FIELD_COUNT": sum(len(r["fields"]) for r in regs)}
    for r in regs:
        n = "FX1_CSI2_" + re.sub(r"[^A-Za-z0-9]", "_", r["name"]).upper()
        d[n] = r["offset"]
        pm = 0
        acc = {}
        for f in r["fields"]:
            m = mask(f["hi"], f["lo"])
            if f["reset"] is None:
                pm |= m
            if f["name"].lower() == "reserved":
                continue
            acc[f["access"]] = acc.get(f["access"], 0) | m
            fn = n + "_" + re.sub(r"[^A-Za-z0-9]", "_", f["name"]).upper()
            d[fn + "_SHIFT"] = f["lo"]
            d[fn + "_WIDTH"] = f["hi"] - f["lo"] + 1
            d[fn + "_MASK"] = m
        d[n + "_RESET"] = r["reset"] & ~pm & 0xFFFFFFFF
        if pm:
            d[n + "_PARAM_MASK"] = pm
        for a, m in acc.items():
            d[f"{n}_{a}_MASK"] = m
        if r["name"] == "IP_VERSION":
            d["FX1_CSI2_IP_VERSION_EXPECTED"] = r["reset"]
    return d


def header_defines(path):
    d = {}
    for line in open(path):
        m = re.match(r"#define\s+(FX1_CSI2_\w+)\s+(0x[0-9A-Fa-f]+|\d+)u\b", line)
        if m:
            d[m.group(1)] = int(m.group(2), 0)
    return d


def table(regs, digest):
    out = [f"// GENERATED by tools/csr_oracle.py (independent of the production generator) from the CSR14",
           f"// workbook, SHA-256 {digest}. Do not edit.",
           "// {offset, register, field, hi, lo, access, reset (-1 = build parameter), excel row}"]
    for r in regs:
        for f in sorted(r["fields"], key=lambda f: f["lo"]):
            acc = "RSVD" if f["name"].lower() == "reserved" else f["access"]
            reset = -1 if f["reset"] is None else f["reset"]
            out.append(f'{{0x{r["offset"]:02X}, "{r["name"]}", "{f["name"]}", {f["hi"]}, {f["lo"]}, '
                       f'Acc::{acc}, {reset}, {f["row"]}}},')
    return "\n".join(out) + "\n"


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("workbook", nargs="?")
    ap.add_argument("--json")
    ap.add_argument("--table")
    ap.add_argument("--from-json")
    ap.add_argument("--check-header")
    ap.add_argument("--check-table")
    a = ap.parse_args()
    errors = []
    if a.workbook:
        digest = hashlib.sha256(open(a.workbook, "rb").read()).hexdigest()
        regs = parse(a.workbook)
        snap = {"workbook_sha256": digest, "registers": regs}
        if a.json:
            with open(a.json, "w") as fh:
                json.dump(snap, fh, indent=1)
                fh.write("\n")
        if a.table:
            with open(a.table, "w") as fh:
                fh.write(table(regs, digest))
    elif a.from_json:
        snap = json.load(open(a.from_json))
        regs, digest = snap["registers"], snap["workbook_sha256"]
    else:
        ap.error("give a workbook or --from-json")
    if a.check_header:
        want = expected_defines(regs)
        have = header_defines(a.check_header)
        for k, v in sorted(want.items()):
            if k not in have:
                errors.append(f"header lacks {k}")
            elif have[k] != v:
                errors.append(f"header {k} = 0x{have[k]:X}, oracle 0x{v:X}")
        for k in sorted(have.keys() - want.keys()):
            if k not in ("FX1_CSI2_CSR_APERTURE_BYTES", "FX1_CSI2_CSR_DECODED_BYTES"):
                errors.append(f"header defines {k}, unknown to the oracle")
        if digest not in open(a.check_header).read():
            errors.append("header does not name the workbook SHA-256 of the snapshot")
    if a.check_table:
        if open(a.check_table).read() != table(regs, digest):
            errors.append(f"{a.check_table} differs from the table the snapshot gives")
    n = sum(len(r["fields"]) for r in regs)
    print(f"oracle: registers={len(regs)} fields={n} checks_failed={len(errors)}")
    for e in errors:
        print("MISMATCH:", e)
    return 1 if errors else 0


if __name__ == "__main__":
    sys.exit(main())
