#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Prepare UniXNU kernel and ArmCpu GICv2 patches for the Kenzo (MSM8956) board build."""

from pathlib import Path
import subprocess
import sys


root = Path(sys.argv[1]).resolve()
device_root = Path(__file__).resolve().parents[1]

# 1. Drop the Sheng-only PMGR progress hunk from the generic XNU boot-progress patch.
patch = root / "patches/xnu/zzz-boot-progress.patch"
text = patch.read_text()
lines = text.splitlines(keepends=True)
start_marker = "@@ -773,7 +775,9 @@"
next_marker = "@@ -1010,7 +1014,9 @@"

starts = [i for i, line in enumerate(lines) if line.rstrip("\r\n") == start_marker]
if not starts:
    if "sheng_pmgr_run" in text:
        raise SystemExit(f"unsupported Sheng-only hunk layout in {patch}")
    print("Generic boot-progress patch already has no Sheng-only PMGR hunk.")
else:
    if len(starts) != 1:
        raise SystemExit(f"expected one Sheng-only PMGR hunk in {patch}")
    start = starts[0]
    ends = [i for i in range(start + 1, len(lines)) if lines[i].rstrip("\r\n") == next_marker]
    if len(ends) != 1:
        raise SystemExit(f"cannot locate the following generic hunk in {patch}")
    end = ends[0]
    hunk = "".join(lines[start:end])
    if "XNU_SHENG_PMGR" not in hunk or "sheng_pmgr_run" not in hunk:
        raise SystemExit(f"refusing to alter unexpected patch content in {patch}")
    lines[end] = lines[end].replace("+1014,9", "+1012,9", 1)
    patch.write_text("".join(lines[:start] + lines[end:]))
    print("Removed the optional Sheng PMGR progress hunk from the generic boot-progress patch.")

# 2. Apply Kenzo/MSM8956 GICv2 + Virtual Timer PPI 20 + CNTFRQ_EL0 fallback patch to drivers/ArmCpu.
armcpu_dir = root / "drivers/ArmCpu"
armcpu_src = armcpu_dir / "ArmCpu.cpp"
armcpu_patch = device_root / "patches/armcpu-gicv2.patch"
if not armcpu_src.is_file():
    raise SystemExit(f"ArmCpu source not found at {armcpu_src}")
if not armcpu_patch.is_file():
    raise SystemExit(f"ArmCpu GICv2 patch not found at {armcpu_patch}")

if "gGicV2" in armcpu_src.read_text():
    print("ArmCpu GICv2 support already applied.")
else:
    subprocess.run(["git", "apply", str(armcpu_patch)], cwd=armcpu_dir, check=True)
    print(f"Applied {armcpu_patch.name} to {armcpu_src}.")

# 3. Guard XNU-12377-only VNODE_LOOKUP_NOFOLLOW_ANY macro in AppleKeyStoreState headers
#    so ipados-17.7.11-21H461 (XNU 10063.141.1) builds cleanly.
aks_guard = (
    "#include <sys/vnode_if.h>\n"
    "#ifndef VNODE_LOOKUP_NOFOLLOW_ANY\n"
    "#define VNODE_LOOKUP_NOFOLLOW_ANY VNODE_LOOKUP_NOFOLLOW\n"
    "#endif\n"
)
for hdr_name in ("NativeKeyStoreKeybagFile.h", "NativeKeyStoreIdentityFile.h"):
    hdr_path = root / "drivers/AppleKeyStoreState" / hdr_name
    if not hdr_path.is_file():
        continue
    hdr_text = hdr_path.read_text()
    if "VNODE_LOOKUP_NOFOLLOW_ANY" in hdr_text and "#ifndef VNODE_LOOKUP_NOFOLLOW_ANY" not in hdr_text:
        if "#include <sys/vnode_if.h>\n" not in hdr_text:
            raise SystemExit(f"cannot locate <sys/vnode_if.h> include in {hdr_path}")
        hdr_path.write_text(hdr_text.replace("#include <sys/vnode_if.h>\n", aks_guard, 1))
        print(f"Added XNU-10063 VNODE_LOOKUP_NOFOLLOW_ANY fallback to {hdr_path}.")

# 4. Guard Xcode 26.3+ -Wno-unnecessary-virtual-specifier with -Wno-unknown-warning-option
#    in upstream scripts/build-arm-driver.py so macos-15 (Xcode 26.0.1) builds cleanly too.
arm_driver_script = root / "scripts/build-arm-driver.py"
if arm_driver_script.is_file():
    ad_text = arm_driver_script.read_text()
    target_flag = "'-Wno-unnecessary-virtual-specifier'"
    guarded_flag = "'-Wno-unknown-warning-option', '-Wno-unnecessary-virtual-specifier'"
    if target_flag in ad_text and "-Wno-unknown-warning-option" not in ad_text:
        arm_driver_script.write_text(ad_text.replace(target_flag, guarded_flag, 1))
        print(f"Guarded -Wno-unnecessary-virtual-specifier in {arm_driver_script}.")
