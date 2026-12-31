"""Compare an independently compiled display overlay with the bytes built into the kernel."""
import hashlib
import re
import subprocess
from pathlib import Path

here = Path(__file__).resolve().parent
source = (here.parent / "init/zj_overlay.c").read_text(encoding="utf-8")
array = source.split("unsigned char zj_overlay_blob[] = {", 1)[1].split("};", 1)[0]
embedded = bytes(int(n, 16) for n in re.findall(r"0x([0-9a-fA-F]{2})\b", array))
compiled = subprocess.check_output(
    ["dtc", "-q", "-@", "-I", "dts", "-O", "dtb", str(here / "zj_disp_overlay.dts")]
)
if not embedded or compiled != embedded:
    raise SystemExit("DTS does not match the embedded overlay")
print(f"Matched {len(compiled)} bytes; SHA-256 {hashlib.sha256(compiled).hexdigest()}")
