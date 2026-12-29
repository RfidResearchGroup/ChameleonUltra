#!/usr/bin/env python3
"""Report the firmware's flash and static RAM use, and compare two builds.

  size_report.py collect --device ultra --objects firmware/objects -o size.json
  size_report.py show size.json
  size_report.py compare base.json head.json

collect reads application.out (sections and symbols), application.map (bytes per object
file) and the GCC -fstack-usage .su files under the objects directory. It needs only the
Python standard library.
"""

import argparse
import glob
import json
import os
import re
import struct
import sys

# The app may use the flash from 0x27000 up to the FDS pages. FDS keeps 22 virtual pages
# of 8 KB (FDS_VIRTUAL_PAGES in sdk_config.h) directly under the bootloader at 0xF3000.
# application.ld's FLASH region runs past them, up to the bootloader.
APP_FLASH_START = 0x27000
APP_FLASH_LIMIT = 0xC7000
RAM_START = 0x20000000
NOINIT_START = 0x20038000
NOINIT_SIZE = 0x8000

# A change over one of these gets a note in the report. They are the starting thresholds
# proposed in issue 585.
FLASH_NOTE = 8 * 1024
RAM_NOTE = 1024
FRAME_NOTE = 1024
DETAIL_MIN = 64


def read_elf(path):
    """Return the ELF's sections and its symbols with a size."""
    data = open(path, "rb").read()
    if data[:4] != b"\x7fELF" or data[4] != 1 or data[5] != 1:
        raise SystemExit(f"{path}: not a 32-bit little-endian ELF")
    (shoff,) = struct.unpack_from("<I", data, 0x20)
    shentsize, shnum, shstrndx = struct.unpack_from("<HHH", data, 0x2E)
    raw = [
        struct.unpack_from("<IIIIIIIIII", data, shoff + i * shentsize)
        for i in range(shnum)
    ]

    def cstr(table, off):
        start = raw[table][4] + off
        return data[start : data.index(b"\0", start)].decode()

    sections = []
    for name, stype, flags, addr, offset, size, link, *_ in raw:
        sections.append(
            {
                "name": cstr(shstrndx, name),
                "type": stype,
                "alloc": bool(flags & 2),
                "addr": addr,
                "size": size,
            }
        )
    symbols = []
    for i, (_, stype, _, _, offset, size, link, *_rest) in enumerate(raw):
        if stype != 2:  # SHT_SYMTAB
            continue
        for off in range(offset, offset + size, 16):
            name, value, ssize, info, _, shndx = struct.unpack_from(
                "<IIIBBH", data, off
            )
            kind = info & 0xF
            symbols.append(
                {
                    "name": cstr(link, name),
                    "value": value,
                    "size": ssize,
                    "kind": {1: "object", 2: "func"}.get(kind, "other"),
                    "shndx": shndx,
                }
            )
    return sections, symbols


def region(addr):
    if addr < RAM_START:
        return "flash"
    return "noinit" if addr >= NOINIT_START else "ram"


def read_map(path):
    """Return the bytes per object file and region, from a GNU ld map.

    The map gives a string section's size before the linker merges duplicate strings,
    and it leaves out padding. The files' sums can differ from the totals by a few
    hundred bytes."""
    lines = open(path, errors="replace").read().split("\n")
    start = next(
        i
        for i, line in enumerate(lines)
        if line.startswith("Linker script and memory map")
    )
    per = {}
    out = None
    pending = False
    for line in lines[start:]:
        m = re.match(
            r"^(\.[\w.]+)(?:\s+0x([0-9a-f]+)\s+0x([0-9a-f]+))?(?:\s+load address 0x[0-9a-f]+)?\s*$",
            line,
        )
        if m:  # An output section. A long name puts its address on the next line.
            out = (m.group(1), int(m.group(2), 16) if m.group(2) else None)
            continue
        m = re.match(r"^\s+0x([0-9a-f]+)\s+0x([0-9a-f]+)\s*$", line)
        if m and out and out[1] is None:
            out = (out[0], int(m.group(1), 16))
            continue
        if re.match(r"^\s(\.\S+|COMMON)\s*$", line):
            pending = True
            continue
        m = re.match(
            r"^\s(\.\S+|COMMON)?\s+0x([0-9a-f]{8,})\s+0x([0-9a-f]+)\s+(\S+)", line
        )
        if not (m and out and out[1] is not None) or not (m.group(1) or pending):
            pending = False
            continue
        pending = False
        # Skip the heap, the stack and the debug sections. The debug sections sit at 0.
        if out[0] in (".heap", ".stack_dummy") or out[1] < APP_FLASH_START:
            continue
        size = int(m.group(3), 16)
        obj = re.sub(r"\.o$", "", re.sub(r".*/", "", m.group(4)))
        where = per.setdefault(obj, {"flash": 0, "ram": 0, "noinit": 0})
        reg = region(out[1])
        where[reg] += size
        if out[0] == ".data" or out[0].startswith(".fs_data"):
            where["flash"] += size  # .data's initial values are stored in flash
    return {k: v for k, v in per.items() if any(v.values())}


def read_su(objects):
    frames = {}
    # The bootloader's objects sit beside the application's, in objects/bootloader.
    for path in glob.glob(
        os.path.join(objects, "application", "**", "*.su"), recursive=True
    ):
        for line in open(path, errors="replace"):
            parts = line.rstrip("\n").split("\t")
            if len(parts) != 3:
                continue
            where, size, qual = parts
            loc, func = where.rsplit(":", 1)
            name = f"{func} ({os.path.basename(loc.split(':')[0])})"
            frames[name] = {"bytes": int(size), "qualifier": qual}
    return frames


def collect(args):
    objects = args.objects
    sections, symbols = read_elf(os.path.join(objects, "application.out"))
    sym = {s["name"]: s["value"] for s in symbols}
    flash = sum(
        s["size"]
        for s in sections
        if s["alloc"] and s["type"] != 8 and s["addr"] < NOINIT_START
    )
    static_ram = sum(
        s["size"]
        for s in sections
        if s["alloc"]
        and region(s["addr"]) == "ram"
        and s["name"] not in (".heap", ".stack_dummy")
    )
    noinit = sum(
        s["size"] for s in sections if s["alloc"] and region(s["addr"]) == "noinit"
    )
    app_ram = sym["__StackTop"] - min(
        s["addr"] for s in sections if s["alloc"] and region(s["addr"]) == "ram"
    )
    report = {
        "device": args.device,
        "flash_used": flash,
        "flash_available": APP_FLASH_LIMIT - APP_FLASH_START,
        "static_ram": static_ram,
        "app_ram": app_ram,
        "heap_reserved": sym["__HeapLimit"] - sym["__HeapBase"],
        "stack_reserved": sym["__StackTop"] - sym["__StackLimit"],
        "ram_unclaimed": sym["__StackLimit"] - sym["__HeapLimit"],
        "noinit": noinit,
        "noinit_available": NOINIT_SIZE,
        "symbols": {},
        "objects": {},
        "frames": read_su(objects),
    }
    shaddr = [s["addr"] for s in sections]
    for s in symbols:
        if s["size"] and s["kind"] != "other" and 0 < s["shndx"] < len(shaddr):
            key = f"{s['name']} ({region(shaddr[s['shndx']])})"
            report["symbols"][key] = report["symbols"].get(key, 0) + s["size"]
    map_path = os.path.join(objects, "application.map")
    if os.path.exists(map_path):
        report["objects"] = read_map(map_path)
    json.dump(
        report,
        open(args.out, "w") if args.out else sys.stdout,
        indent=1,
        sort_keys=True,
    )


def safe(text):
    """Return a name from the JSON with only plain characters.

    The JSON comes from the PR's own build."""
    return re.sub(r"[^\w.()/ -]", "?", str(text))[:80]


def load(path):
    r = json.load(open(path))
    out = {"device": "lite" if r.get("device") == "lite" else "ultra"}
    for k in (
        "flash_used",
        "flash_available",
        "static_ram",
        "app_ram",
        "heap_reserved",
        "stack_reserved",
        "ram_unclaimed",
        "noinit",
        "noinit_available",
    ):
        out[k] = int(r[k])
    out["symbols"] = {safe(k): int(v) for k, v in r.get("symbols", {}).items()}
    out["objects"] = {
        safe(k): {reg: int(v.get(reg, 0)) for reg in ("flash", "ram", "noinit")}
        for k, v in r.get("objects", {}).items()
    }
    out["frames"] = {
        safe(k): {"bytes": int(v["bytes"]), "qualifier": safe(v.get("qualifier", ""))}
        for k, v in r.get("frames", {}).items()
    }
    return out


def n(v):
    return f"{v:,}"


def d(v):
    return "0" if v == 0 else f"{v:+,}"


def kb(v):
    return f"{v / 1024:.1f} KB"


def largest_frame(r):
    if not r["frames"]:
        return None
    name, f = max(r["frames"].items(), key=lambda kv: kv[1]["bytes"])
    return name, f["bytes"]


def summary_rows(r):
    return [
        ("Flash used", r["flash_used"], f"of {kb(r['flash_available'])}"),
        ("Flash free", r["flash_available"] - r["flash_used"], ""),
        ("Static RAM (`.data` + `.bss`)", r["static_ram"], f"of {kb(r['app_ram'])}"),
        (
            "RAM between heap and stack",
            r["ram_unclaimed"],
            f"heap {kb(r['heap_reserved'])}, stack {kb(r['stack_reserved'])} reserved",
        ),
        ("`.noinit`", r["noinit"], f"of {kb(r['noinit_available'])}"),
    ]


def show(args):
    r = load(args.json)
    print(f"### {r['device'].capitalize()}\n")
    print("| | bytes | |\n|---|---:|---|")
    for label, v, note in summary_rows(r):
        print(f"| {label} | {n(v)} | {note} |")
    print()
    for reg, title in (("flash", "flash"), ("ram", "RAM")):
        top = sorted(
            ((v, k) for k, v in r["symbols"].items() if k.endswith(f"({reg})")),
            reverse=True,
        )[: args.top]
        print(
            f"<details><summary>Largest symbols in {title}</summary>\n\n| symbol | bytes |\n|---|---:|"
        )
        for v, k in top:
            print(f"| `{k.rsplit(' ', 1)[0]}` | {n(v)} |")
        print("\n</details>\n")
    if r["frames"]:
        top = sorted(r["frames"].items(), key=lambda kv: -kv[1]["bytes"])[: args.top]
        print(
            "<details><summary>Largest stack frames</summary>\n\n| function | bytes | |\n|---|---:|---|"
        )
        for k, f in top:
            print(f"| `{k}` | {n(f['bytes'])} | {f['qualifier']} |")
        print("\n</details>\n")


def changes(a, b, key=lambda v: v):
    out = []
    for k in set(a) | set(b):
        va, vb = key(a.get(k, 0)), key(b.get(k, 0))
        if va != vb:
            out.append((vb - va, k, va, vb))
    return sorted(out, key=lambda x: (-abs(x[0]), x[1]))


def compare(args):
    a, b = load(args.base), load(args.head)
    print(f"### {b['device'].capitalize()}\n")
    print("| | base | this PR | change |\n|---|---:|---:|---:|")
    for (label, va, _), (_, vb, _) in zip(summary_rows(a), summary_rows(b)):
        print(f"| {label} | {n(va)} | {n(vb)} | {d(vb - va)} |")
    fa, fb = largest_frame(a), largest_frame(b)
    if fa and fb:
        print(f"| Largest stack frame | {n(fa[1])} | {n(fb[1])} | {d(fb[1] - fa[1])} |")
    print()

    notes = []
    if b["flash_used"] - a["flash_used"] > FLASH_NOTE:
        notes.append(f"flash grows by more than {kb(FLASH_NOTE)}")
    if b["static_ram"] - a["static_ram"] > RAM_NOTE:
        notes.append(f"static RAM grows by more than {kb(RAM_NOTE)}")
    grown = [
        k
        for dl, k, va, vb in changes(
            a["frames"], b["frames"], key=lambda f: f["bytes"] if f else 0
        )
        if vb > FRAME_NOTE and dl > 0
    ]
    if grown:
        notes.append(
            "a stack frame over 1 KB is new or larger: "
            + ", ".join(f"`{k}`" for k in grown[:3])
        )
    if notes:
        print("**Worth a look:** " + "; ".join(notes) + ".\n")

    rows = [r for r in changes(a["symbols"], b["symbols"]) if abs(r[0]) >= DETAIL_MIN][
        : args.top
    ]
    objs = []
    for dl, k, va, vb in changes(
        a["objects"], b["objects"], key=lambda o: (o or {}).get("flash", 0)
    ):
        if abs(dl) >= DETAIL_MIN:
            objs.append((dl, k, "flash"))
    for dl, k, va, vb in changes(
        a["objects"], b["objects"], key=lambda o: (o or {}).get("ram", 0)
    ):
        if abs(dl) >= DETAIL_MIN:
            objs.append((dl, k, "RAM"))
    frames = [
        r
        for r in changes(a["frames"], b["frames"], key=lambda f: f["bytes"] if f else 0)
        if abs(r[0]) >= DETAIL_MIN
    ][: args.top]
    if rows or objs or frames:
        print(
            f"<details><summary>What changed (by {DETAIL_MIN} bytes or more)</summary>\n"
        )
        if objs:
            print("| file | in | change |\n|---|---|---:|")
            for dl, k, reg in sorted(objs, key=lambda x: -abs(x[0]))[: args.top]:
                print(f"| `{k}` | {reg} | {d(dl)} |")
            print()
        if rows:
            print("| symbol | in | base | this PR | change |\n|---|---|---:|---:|---:|")
            for dl, k, va, vb in rows:
                name, reg = k.rsplit(" ", 1)
                reg = {"(ram)": "RAM", "(noinit)": "`.noinit`"}.get(reg, "flash")
                print(f"| `{name}` | {reg} | {n(va)} | {n(vb)} | {d(dl)} |")
            print()
        if frames:
            print("| stack frame | base | this PR | change |\n|---|---:|---:|---:|")
            for dl, k, va, vb in frames:
                print(f"| `{k}` | {n(va)} | {n(vb)} | {d(dl)} |")
            print()
        print("</details>\n")


def main():
    p = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    sub = p.add_subparsers(dest="cmd", required=True)
    c = sub.add_parser("collect")
    c.add_argument("--device", required=True)
    c.add_argument("--objects", default="firmware/objects")
    c.add_argument("-o", "--out")
    s = sub.add_parser("show")
    s.add_argument("json")
    s.add_argument("--top", type=int, default=15)
    m = sub.add_parser("compare")
    m.add_argument("base")
    m.add_argument("head")
    m.add_argument("--top", type=int, default=20)
    args = p.parse_args()
    {"collect": collect, "show": show, "compare": compare}[args.cmd](args)


if __name__ == "__main__":
    main()
