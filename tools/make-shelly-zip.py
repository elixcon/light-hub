#!/usr/bin/env python3
"""Package this project for a stock Shelly Gen4's own OTA installer.

A stock Gen4 takes a zip whose manifest names boot, pt, otadata, nvs, app and
fs. Its installer will not accept our partition table directly ("pt check
failed : Cannot relocate nvs"), and a pt part kept at Shelly's own address
(0x10000) is only written to Shelly's PT1 journal, which an ESP-IDF bootloader
does not read.

What works (matching oxynatOr/free-shelly-ota's verified Gen4 findings):

  - start from the official Shelly firmware zip for that model (`--stock-zip`),
    keeping its manifest structure, `nvs` and `fs` intact;
  - replace `boot` with our ESP-IDF bootloader (header flash size patched to
    match the 8 MB chip, verified against Shelly's bootloader header) and raise
    `boot.min_version` to 1.0.9 so the installer writes it over Shelly OS
    loader 1.0.3 (`Boot: cur 010003ff, ..., min 010009ff, update? 1`);
  - keep Shelly's own `partition-table.bin` byte-for-byte, but set `pt.addr`
    to 0x8000 (where our bootloader reads it); the installer logs
    `PT is being moved from 0x10000 to 0x8000` and writes it there while
    leaving Shelly's table at 0x10000 untouched;
  - replace `otadata` with 0xFF (clean erased state) and `app` with our
    updater image, which lands in `app_0` at 0x20000.

After the reboot, our bootloader reads the stock table at 0x8000 and starts
`app_0` (our updater). Because 0x20000 is already where our factory partition
starts, the ordinary conversion (updater/main/convert.c) copies nothing: it
writes our real partition table and 4 MB bootloader, erases what is left of
the Shelly firmware, and comes back ready for the coordinator.

Get the stock package Shelly would install on the unit first:

    curl -sk https://updates.shelly.cloud/update/<app code>   # e.g. Mini1G4
    # take .stable.url from the answer, download that zip, pass it as --stock-zip

    idf.py build
    python3 tools/make-shelly-zip.py --stock-zip Mini1G4.zip

Check the unit's hardware code and update target slot before flashing: the
installer writes the slot the unit is not running from, and our bootloader
starts `app_0` (slot 0). Verify `Storing core dumps to app_0` in the unit's
UDP debug log; if it targets slot 1, flash the official stock zip once first
and wait ~2 minutes for it to commit. See docs/converting.md.
"""
import argparse, datetime, hashlib, json, math, os, re, struct, sys, zipfile

# Shelly's hardware codes. Only codes confirmed against real hardware belong
# here; read an unknown unit's from its stock web UI or Shelly.GetDeviceInfo.
HARDWARE = {
    "shelly-1-gen4":        "S1G4",
    "shelly-1pm-gen4":      "S1PMG4",
    "shelly-2pm-gen4":      "S2PMG4",
    "shelly-1-mini-gen4":   "Mini1G4",
    "shelly-1pm-mini-gen4": "Mini1PMG4",
}
CODE_TO_HARDWARE = {v: k for k, v in HARDWARE.items()}

PLATFORM = "esp32c6"
CHIP_ID_C6 = 0x000D
# Stock Gen4 devices ship Shelly OS loader 1.0.3 (cur 010003ff). The installer
# only writes the package's bootloader when cur < min_version, so 1.0.9 forces
# `update? 1` and installs our ESP-IDF bootloader.
BOOT_MIN = "1.0.9"
# Used only by the --stock-pt fallback (without --stock-zip).
MANIFEST_VER = "99.0.0"

IMAGE_MAGIC = 0xE9
APP_DESC_MAGIC = 0xABCD5432
UPDATER_PROJECT = "elixcon_light_hub_updater"
FLASH_LIMIT = 4 * 1024 * 1024   # what partitions.csv is built for


def die(msg):
    sys.exit("make-shelly-zip: " + msg)


def read(path, what):
    if not os.path.isfile(path):
        die(f"no {what} at {path} - run `idf.py build` first, or pass its path")
    with open(path, "rb") as f:
        return f.read()


def verify_esp_image(image, what):
    """Verify length, XOR segment checksum and appended SHA-256 of an ESP image."""
    if len(image) < 24 or image[0] != IMAGE_MAGIC:
        die(f"{what} does not start with an ESP32 image header (0xE9)")
    segs = image[1]
    if not 1 <= segs <= 16:
        die(f"{what} has implausible segment count {segs}")
    pos = 24
    chk = 0xEF
    for _ in range(segs):
        if pos + 8 > len(image):
            die(f"{what} is truncated in segment header")
        seg_len, = struct.unpack_from("<I", image, pos + 4)
        seg_end = pos + 8 + seg_len
        if seg_end > len(image):
            die(f"{what} is truncated in segment data")
        for b in image[pos + 8:seg_end]:
            chk ^= b
        pos = seg_end
    body_end = ((pos + 1 + 15) // 16) * 16
    total = body_end + (32 if image[23] == 1 else 0)
    if total != len(image):
        die(f"{what} length is {len(image)}, expected {total}")
    if image[body_end - 1] != chk:
        die(f"{what} XOR checksum does not match")
    if image[23] == 1 and hashlib.sha256(image[:body_end]).digest() != image[body_end:]:
        die(f"{what} appended SHA-256 does not match")


def app_desc(image, path):
    """(project_name, version) from the esp_app_desc_t at offset 32."""
    if len(image) < 32 + 256 or image[0] != IMAGE_MAGIC:
        die(f"{path} does not start with an ESP32 application image")
    magic, = struct.unpack_from("<I", image, 32)
    if magic != APP_DESC_MAGIC:
        die(f"{path} has no app descriptor - this looks like a bootloader or a merged image")
    chip_id, = struct.unpack_from("<H", image, 12)
    if chip_id != CHIP_ID_C6:
        die(f"{path} has chip id 0x{chip_id:04x}, expected 0x{CHIP_ID_C6:04x} ({PLATFORM})")
    version = image[48:80].split(b"\0")[0].decode("ascii", "replace")
    project = image[80:112].split(b"\0")[0].decode("ascii", "replace")
    return project, version


# esp_image_header_t: byte 3 is the flash size (high nibble) and speed (low),
# byte 23 says whether a SHA-256 of the image is appended.
FLASH_NIBBLE = {1: 0, 2: 1, 4: 2, 8: 3, 16: 4, 32: 5, 64: 6, 128: 7}


def set_flash_size(image, mb, path):
    """The same header patch esptool makes when it writes at offset 0.

    The bootloader takes the chip size from its own header and refuses a
    partition table with any row past it (esp_partition_table_verify), so the
    one in the package has to be built for - or told about - the whole chip the
    unit's own table describes. Our own table never reaches past 4 MB, and the
    conversion writes the updater's own bootloader over this one.
    """
    if mb not in FLASH_NIBBLE:
        die(f"no image header flash size for {mb} MB")
    out = bytearray(image)
    out[3] = (FLASH_NIBBLE[mb] << 4) | (out[3] & 0x0F)
    if out[23] == 1:
        if hashlib.sha256(bytes(image[:-32])).digest() != image[-32:]:
            die(f"{path} says it carries a SHA-256 and does not; refusing to patch its header")
        out[-32:] = hashlib.sha256(bytes(out[:-32])).digest()
    return bytes(out)


def check_boot_header_matches(ours, official):
    """Refuse to ship a bootloader whose flash/chip header differs from Shelly's."""
    checks = (
        ("flash mode", slice(2, 3)),
        ("flash size/frequency", slice(3, 4)),
        ("chip id", slice(12, 14)),
        ("minimum chip revision", slice(14, 15)),
    )
    for label, sl in checks:
        if ours[sl] != official[sl]:
            die(f"our bootloader differs from the stock bootloader in {label}: "
                f"ours=0x{ours[sl].hex()}, stock=0x{official[sl].hex()}; "
                f"refusing to build a package that might not boot")


def parse_table(blob, path):
    """[(label, type, subtype, addr, size)] from a binary partition table."""
    parts = []
    for off in range(0, len(blob) - 31, 32):
        e = blob[off:off + 32]
        magic, = struct.unpack_from("<H", e, 0)
        if magic == 0xFFFF:
            break
        if magic == 0xEBEB:     # the MD5 entry
            continue
        if magic != 0x50AA:
            die(f"{path} is not a partition table")
        ptype, subtype = e[2], e[3]
        addr, size = struct.unpack_from("<II", e, 4)
        parts.append((e[12:28].split(b"\0")[0].decode("ascii", "replace"), ptype, subtype, addr, size))
    if not parts:
        die(f"{path} holds no partitions")
    return parts


def read_stock_zip(path):
    """Read and verify the official Shelly ZIP: (manifest, member_order, files)."""
    if not os.path.isfile(path):
        die(f"no stock zip at {path}")
    with zipfile.ZipFile(path) as z:
        names = z.namelist()
        if "manifest.json" not in names:
            die(f"{path} has no manifest.json - is it a Shelly firmware package?")
        manifest = json.loads(z.read("manifest.json"))
        for key in ("name", "version", "parts"):
            if key not in manifest:
                die(f"{path}: manifest lacks '{key}'")
        if manifest.get("platform") and manifest["platform"] != PLATFORM:
            die(f"{path}: platform is '{manifest['platform']}', expected '{PLATFORM}'")
        files = {}
        for name in names:
            files[name] = z.read(name)
        for key, part in manifest["parts"].items():
            src = part.get("src")
            if src is None:
                continue
            if src not in files:
                die(f"{path}: part '{key}' references missing file '{src}'")
            data = files[src]
            if len(data) != part.get("size"):
                die(f"{path}: part '{key}' size {len(data)} != manifest {part.get('size')}")
            if hashlib.sha256(data).hexdigest() != part.get("cs_sha256"):
                die(f"{path}: part '{key}' SHA-256 does not match manifest (corrupt ZIP?)")
        for req in ("boot", "pt", "app", "fs"):
            if req not in manifest["parts"] or "src" not in manifest["parts"][req]:
                die(f"{path}: manifest is missing required part '{req}'")
    return manifest, names, files


def rows_under(table, start, end, pt_addr):
    """Which rows of our table a written range lands in."""
    if end <= pt_addr:
        return "the bootloader"
    if start == pt_addr:
        return "the partition table itself"
    hit = []
    for label, _t, _s, addr, size in table:
        if start < addr + size and addr < end:
            whole = start <= addr and addr + size <= end
            hit.append(label if whole else label + " (part)")
    return ", ".join(hit) if hit else "nothing"


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--hardware", choices=sorted(HARDWARE), help="Shelly model (inferred from --stock-zip if omitted)")
    ap.add_argument("--app-code", help="Shelly hardware code, for a unit not in the table")
    ap.add_argument("--compatible", help="override manifest 'compatible' (default: kept from stock zip, or <app-code>*)")
    ap.add_argument("--version", help="version for the filename (default: the updater's own)")
    ap.add_argument("--build-dir", default="build", help="build directory (default: build)")
    ap.add_argument("--bootloader", help="override the bootloader image")
    ap.add_argument("--boot-min", default=BOOT_MIN,
                    help=f"boot part min_version (default: {BOOT_MIN}, above Shelly OS loader 1.0.3 so the "
                         f"installer writes our bootloader)")
    ap.add_argument("--table", help="override our own table (checked, not shipped)")
    ap.add_argument("--stock-zip", help="the official Shelly firmware package this unit would install (recommended)")
    ap.add_argument("--stock-pt", help="that package's partition-table.bin, if it is already unpacked (fallback)")
    ap.add_argument("--app", help="override the updater image")
    ap.add_argument("--pt-addr", default=None, help="where the table is written (default: the build's own offset)")
    ap.add_argument("-o", "--out", help="output path (default: <build-dir>/<stem>.zip)")
    args = ap.parse_args()

    if not re.fullmatch(r"\d+\.\d+\.\d+", args.boot_min):
        die(f"--boot-min must look like 1.0.9, got {args.boot_min!r}")

    bd = args.build_dir
    boot_path = args.bootloader or os.path.join(bd, "bootloader", "bootloader.bin")
    boot = read(boot_path, "bootloader")
    # Not shipped: what the conversion will install once the updater runs. It is
    # read to check that the address the package depends on is still ours.
    table_path = args.table or os.path.join(bd, "partition_table", "partition-table-full.bin")
    table_bin = read(table_path, "partition table")
    app_path = args.app or os.path.join(bd, "updater", "elixcon_light_hub_updater.bin")
    app = read(app_path, "updater image")

    stock_manifest = None
    stock_order = None
    stock_files = None
    stock_boot = None
    if args.stock_zip:
        stock_manifest, stock_order, stock_files = read_stock_zip(args.stock_zip)
        stock_bin = stock_files[stock_manifest["parts"]["pt"]["src"]]
        stock_boot = stock_files[stock_manifest["parts"]["boot"]["src"]]
        stock_source = args.stock_zip
    elif args.stock_pt:
        stock_bin = read(args.stock_pt, "stock partition table")
        stock_source = args.stock_pt
        print("make-shelly-zip: warning: --stock-pt synthesizes a manifest and skips the stock bootloader "
              "header check; prefer --stock-zip", file=sys.stderr)
    else:
        die("pass --stock-zip <the firmware package Shelly would install on this unit> "
            "(curl -sk https://updates.shelly.cloud/update/<app code>, then download .stable.url)")

    requested_code = args.app_code or (args.hardware and HARDWARE[args.hardware])
    if stock_manifest is not None:
        zip_code = stock_manifest["name"]
        if requested_code and requested_code != zip_code:
            die(f"{args.stock_zip} is for '{zip_code}', but arguments asked for '{requested_code}'")
        app_code = requested_code or zip_code
    else:
        app_code = requested_code
        if not app_code:
            die("pass --hardware <model> or --app-code <code from the unit's stock firmware>")
    hardware = args.hardware or CODE_TO_HARDWARE.get(app_code, app_code.lower())

    # Where our table belongs. Taken from the build, because the bootloader in
    # this package reads it from wherever that build put it.
    cfg_path = os.path.join(bd, "config", "sdkconfig.json")
    cfg = json.load(open(cfg_path)) if os.path.isfile(cfg_path) else {}
    built_at = cfg.get("PARTITION_TABLE_OFFSET")
    pt_addr = int(args.pt_addr, 0) if args.pt_addr else built_at
    if pt_addr is None:
        die(f"no PARTITION_TABLE_OFFSET in {cfg_path} - pass --pt-addr")
    if built_at is not None and pt_addr != built_at:
        die(f"--pt-addr 0x{pt_addr:x} is not where this build's bootloader looks for the table "
            f"(0x{built_at:x}); the device would not boot")

    # The checks. There is no second chance on the device: an installed package
    # that does not boot needs the UART pads.
    verify_esp_image(app, app_path)
    project, version = app_desc(app, app_path)
    if project != UPDATER_PROJECT:
        die(f"{app_path} is '{project}', not the updater - use "
            f"{os.path.join(bd, 'updater', UPDATER_PROJECT + '.bin')}")
    version = args.version or version

    stock = parse_table(stock_bin, stock_source)
    stock_by_name = {p[0]: p for p in stock}
    for req in ("otadata", "nvs", "app_0", "app_1", "fs_0"):
        if req not in stock_by_name:
            die(f"the stock table has no '{req}' row")
    stock_app_addr, stock_app_size = stock_by_name["app_0"][3], stock_by_name["app_0"][4]
    stock_ota_addr, stock_ota_size = stock_by_name["otadata"][3], stock_by_name["otadata"][4]
    stock_nvs_addr, stock_nvs_size = stock_by_name["nvs"][3], stock_by_name["nvs"][4]
    stock_fs_addr, stock_fs_size = stock_by_name["fs_0"][3], stock_by_name["fs_0"][4]

    # The relocated table must not overlap any partition in the stock layout.
    for label, _t, _s, addr, size in stock:
        if addr < pt_addr + 0x1000 and pt_addr < addr + size:
            die(f"partition table at 0x{pt_addr:x} would overlap stock partition '{label}' "
                f"(0x{addr:x}-0x{addr + size:x})")

    table = parse_table(table_bin, table_path)
    factory = [p for p in table if p[1] == 0x00 and p[2] == 0x00]
    if len(factory) != 1:
        die(f"{table_path} has {len(factory)} factory app partitions; the updater needs exactly one "
            f"(the full table, not the derived one the coordinator is built against)")
    label, _t, _s, faddr, fsize = factory[0]
    if faddr != stock_app_addr:
        die(f"'{label}' is at 0x{faddr:x}, but the package can only place the app where the stock "
            f"table's app_0 is, at 0x{stock_app_addr:x}")
    if len(app) > min(fsize, stock_app_size):
        die(f"the updater is {len(app)} bytes and does not fit ('{label}' is {fsize}, app_0 is {stock_app_size})")
    end = max(a + s for _l, _t, _s, a, s in table)
    if end > FLASH_LIMIT:
        die(f"the table reaches 0x{end:x}, past the {FLASH_LIMIT >> 20} MB this project is built for")
    if boot[0] != IMAGE_MAGIC:
        die("the bootloader does not start with an ESP32 image header")
    if len(boot) > pt_addr:
        die(f"the bootloader is {len(boot)} bytes and the table at 0x{pt_addr:x} would cut it")

    # The stock table describes the whole 8 MB (or 16 MB) chip, and the
    # bootloader that reads it must know that much flash, or it rejects every
    # row past its own idea of the chip and the unit does not boot.
    stock_end = max(a + sz for _l, _t, _s, a, sz in stock)
    need_mb = 1 << max(0, math.ceil(math.log2(max(stock_end, end) / (1024 * 1024))))
    boot = set_flash_size(boot, need_mb, boot_path)
    verify_esp_image(boot, f"{boot_path} (patched to {need_mb} MB)")
    if stock_boot is not None:
        verify_esp_image(stock_boot, f"{args.stock_zip} bootloader")
        check_boot_header_matches(boot, stock_boot)

    clean_otadata = b"\xff" * stock_ota_size

    v_clean = version.lstrip("v")
    stem = f"elixcon-light-hub-{hardware}-v{v_clean}-shelly-gen4-ota"
    summary_parts = []

    if stock_manifest is not None:
        # Patch the official manifest in place so every key Shelly's installer
        # expects (ptn, encrypt, nvs, fs, version, build_id, compatible) stays
        # identical to an official release package.
        manifest = json.loads(json.dumps(stock_manifest))
        parts = manifest["parts"]
        if args.compatible:
            manifest["compatible"] = args.compatible
        old_pt_addr = parts["pt"].get("addr", 0x10000)
        if old_pt_addr == pt_addr:
            die(f"the stock table is already at 0x{pt_addr:x}; Shelly's installer would write it to its "
                f"PT1 journal instead of flash")

        blobs = dict(stock_files)
        order = list(stock_order)

        boot_src = parts["boot"]["src"]
        blobs[boot_src] = boot
        parts["boot"]["size"] = len(boot)
        parts["boot"]["cs_sha256"] = hashlib.sha256(boot).hexdigest()
        parts["boot"]["min_version"] = args.boot_min

        parts["pt"]["addr"] = pt_addr

        if "otadata" in parts and "src" in parts["otadata"]:
            ota_src = parts["otadata"]["src"]
            blobs[ota_src] = clean_otadata
            parts["otadata"]["size"] = len(clean_otadata)
            parts["otadata"]["cs_sha256"] = hashlib.sha256(clean_otadata).hexdigest()

        app_src = parts["app"]["src"]
        blobs[app_src] = app
        parts["app"]["size"] = len(app)
        parts["app"]["cs_sha256"] = hashlib.sha256(app).hexdigest()

        blobs["manifest.json"] = json.dumps(manifest, separators=(",", ":")).encode()

        for name, spec in parts.items():
            if "addr" in spec:
                waddr = spec["addr"]
            elif spec.get("ptn") in stock_by_name:
                waddr = stock_by_name[spec["ptn"]][3]
            else:
                waddr = 0
            wlen = spec.get("size", 0)
            summary_parts.append((name, waddr, wlen))
    else:
        compatible = args.compatible or app_code + "*"
        old_pt_addr = 0x10000
        fs = b"\xff" * stock_fs_size
        now = datetime.datetime.now(datetime.timezone.utc)
        parts_list = [
            ("boot", "bootloader.bin", boot, 0x0,
             {"type": "boot", "addr": 0x0, "min_version": args.boot_min, "encrypt": True}),
            ("pt", "partition-table.bin", stock_bin, pt_addr,
             {"type": "pt", "addr": pt_addr, "encrypt": True}),
            ("otadata", "boot_state.bin", clean_otadata, stock_ota_addr,
             {"type": "otadata", "ptn": "otadata", "encrypt": True}),
            ("nvs", None, None, stock_nvs_addr,
             {"type": "nvs", "size": stock_nvs_size, "fill": 0xFF, "ptn": "nvs"}),
            ("app", f"{app_code}.bin", app, stock_app_addr,
             {"type": "app", "ptn": "app_0", "encrypt": True}),
            ("fs", "fs.img", fs, stock_fs_addr,
             {"type": "fs", "ptn": "fs_0", "fs_size": stock_fs_size, "encrypt": True}),
        ]
        manifest_parts = {}
        blobs = {}
        order = ["manifest.json"]
        for name, member, data, waddr, extra in parts_list:
            if member is not None:
                manifest_parts[name] = {"src": member, "size": len(data),
                                        "cs_sha256": hashlib.sha256(data).hexdigest(), **extra}
                blobs[member] = data
                order.append(member)
                summary_parts.append((name, waddr, len(data)))
            else:
                manifest_parts[name] = dict(extra)
                summary_parts.append((name, waddr, extra["size"]))
        manifest = {
            "name": app_code,
            "platform": PLATFORM,
            "version": MANIFEST_VER,
            "build_id": now.strftime("%Y%m%d-%H%M%S") + f"/{stem}",
            "build_timestamp": now.strftime("%Y-%m-%dT%H:%M:%SZ"),
            "parts": manifest_parts,
            "compatible": compatible,
        }
        blobs["manifest.json"] = json.dumps(manifest, separators=(",", ":")).encode()

    out = args.out or os.path.join(bd, stem + ".zip")
    with zipfile.ZipFile(out, "w", zipfile.ZIP_STORED) as z:
        for member in order:
            z.writestr(member, blobs[member])

    # Read the finished file back rather than trust what went in.
    with zipfile.ZipFile(out) as z:
        if z.namelist() != order:
            die(f"{out} came out as {z.namelist()}")
        got = json.loads(z.read("manifest.json"))
        for name, spec in got["parts"].items():
            if "src" not in spec:
                continue
            data = z.read(spec["src"])
            if len(data) != spec["size"] or hashlib.sha256(data).hexdigest() != spec["cs_sha256"]:
                die(f"the {name} part does not match its manifest entry in {out}")

    compatible = manifest.get("compatible", "")
    base_ver = f", stock {manifest['version']}" if stock_manifest is not None else ""
    print(f"{out}")
    print(f"  {UPDATER_PROJECT} {version}, name={app_code}, compatible={compatible}{base_ver}, "
          f"{os.path.getsize(out) / 1024 / 1024:.1f} MB")
    hdr_note = f"header {need_mb} MB, matched stock header" if stock_boot is not None else f"header {need_mb} MB"
    print(f"  boot min_version={args.boot_min} ({hdr_note}), "
          f"pt 0x{old_pt_addr:x} -> 0x{pt_addr:x}")
    print(f"  target slot must be 0 (check 'Storing core dumps to app_0' in UDP log); "
          f"no way back without UART")
    print(f"  then Convert on its page finishes the layout\n")
    print(f"  {'part':8} {'writes':>21}  lands in")
    for name, addr, length in summary_parts:
        print(f"  {name:8} 0x{addr:06x}-0x{addr + length:06x}  "
              f"{rows_under(table, addr, addr + length, pt_addr)}")


if __name__ == "__main__":
    main()
