"""Reject non-GUI binaries and imports that would need a sidecar DLL."""

import os
from pathlib import Path
import re
import subprocess
import sys

exe = Path(sys.argv[1])
headers = subprocess.check_output(
    ["x86_64-w64-mingw32-objdump", "-p", exe], text=True, env={**os.environ, "LC_ALL": "C"}
)
if not re.search(r"file format (pei|coff)-x86-64\b", headers) or "(Windows GUI)" not in headers:
    sys.exit("Expected a Windows x64 GUI executable")

system = {
    "advapi32.dll", "comctl32.dll", "comdlg32.dll", "gdi32.dll", "kernel32.dll",
    "msvcrt.dll", "ntdll.dll", "ole32.dll", "oleaut32.dll", "shell32.dll", "ucrtbase.dll", "user32.dll",
}
imports = {name.lower() for name in re.findall(r"DLL Name:\s*(\S+)", headers)}
extra = {dll for dll in imports - system if not dll.startswith("api-ms-win-")}
if not imports or extra:
    sys.exit(f"Unexpected DLL imports: {sorted(extra)} (total imports: {len(imports)})")

image = exe.read_bytes()
for label in ["会議録音", "マイク入力", "録音を開始"]:
    if label.encode("utf-16le") not in image:
        sys.exit(f"Missing Japanese dialog resource: {label}")
print(f"{exe}: Windows x64 GUI, {len(imports)} system DLL imports, Japanese dialog resources")
