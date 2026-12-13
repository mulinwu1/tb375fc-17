#!/usr/bin/env bash
# Build the v21 UEFI FD from the device repository's stage1c FD sources + v21 patches.
# Runs in the UniXNU framework checkout (pre_build of macos.yml); DEVICE_DIR is the device repo.
set -euo pipefail
DEVICE="${DEVICE_DIR:?DEVICE_DIR is not set}"
MU="${RUNNER_TEMP:?}/Mu-Silicium"
EDK2="${RUNNER_TEMP:?}/edk2-202511"
OTTI="${RUNNER_TEMP:?}/otti"

rm -rf "$OTTI"
git clone --quiet --filter=blob:none --sparse --depth 1 https://github.com/otti83/hackiOS-TB375FC-pub.git "$OTTI"
git -C "$OTTI" sparse-checkout set tools/windows-stage/stage1c-out/fd/sources

rm -rf "$MU" "$EDK2"
git clone --quiet https://github.com/Project-Silicium/Mu-Silicium.git "$MU"
git -C "$MU" checkout --quiet 964a886f3d1ad3f35137435b11287c8d6827437b
git -C "$MU" submodule update --init --depth 1 Common/Mu Common/Mu_OEM_Sample Silicium-ACPI Binaries
git clone --quiet --filter=blob:none https://github.com/microsoft/mu_basecore.git "$EDK2"
git -C "$EDK2" checkout --quiet 7e2a44a7129856365a8d71eff83de38877b47e66
git -C "$EDK2" submodule update --init --depth 1 BaseTools/Source/C/BrotliCompress/brotli MdeModulePkg/Library/BrotliCustomDecompressLib/brotli MdePkg/Library/BaseFdtLib/libfdt MdePkg/Library/MipiSysTLib/mipisyst SecurityPkg/DeviceSecurity/SpdmLib/libspdm

cp -a "$DEVICE/uefi-tb375fc/Platforms/." "$MU/Platforms/"
cp -a "$DEVICE/uefi-tb375fc/Silicon/." "$MU/Silicon/"
cp -a "$DEVICE/uefi-tb375fc/Resources/." "$MU/Resources/"
dtc -I dts -O dtb -i "$DEVICE/soc/mt6897/dts" -o "$MU/Resources/DTBs/tb375fc.dtb" "$MU/Resources/DTBs/dts/tb375fc.dts"

S="$OTTI/tools/windows-stage/stage1c-out/fd/sources"
P="$MU/Platforms/Lenovo/tb375fcPkg"
cp "$S/MemoryMapLib.c" "$P/Library/MemoryMapLib/MemoryMapLib.c"
cp "$S/PlatformSec.c" "$MU/Silicon/MediaTek/MT6897Pkg/Library/PlatformSecLib/PlatformSec.c"
cp -r "$S/RamoopsSerialPortLib" "$P/Library/"
python3 - "$P/tb375fc.dsc" <<'PY'
import re, sys
dsc = sys.argv[1]
d = open(dsc).read()
ui = [
    'UniXNUPkg/Application/UniXNU/UniXNU.inf',
    'UniXNUPkg/Driver/UniXNUDxe/UniXNUDxe.inf',
    'UniXNUPkg/Driver/UniXNURamDiskDxe/UniXNURamDiskDxe.inf',
    'DarwinBootPkg/Driver/DarwinBoot.inf',
]
m = re.search(r'\[Components\](.*?)(?=\n\[|\Z)', d, re.S)
body = m.group(1)
added = []
for inf in ui:
    if inf not in body:
        body += f'\n  {inf}'
        added.append(inf)
d = d[:m.start(1)] + body + d[m.end(1):]
if 'RamoopsSerialPortLib' not in d:
    d += ('\n[LibraryClasses]\n'
          '  SerialPortLib|tb375fcPkg/Library/RamoopsSerialPortLib/RamoopsSerialPortLib.inf\n'
          '\n[LibraryClasses.common.SEC]\n'
          '  SerialPortLib|tb375fcPkg/Library/RamoopsSerialPortLib/RamoopsSerialPortLibSec.inf\n')
open(dsc, 'w').write(d)
print('merged UI components:', added)
PY
python3 - "$MU/Silicon/MediaTek/MT6897Pkg/Library/PlatformSecLib/PlatformSecLib.inf" <<'PY'
import sys
p = sys.argv[1]
s = open(p).read()
old = '  IoLib\n  MemoryMapHelperLib\n'
new = '  IoLib\n  MemoryMapHelperLib\n  SerialPortLib\n'
if old in s and 'SerialPortLib' not in s:
    open(p, 'w').write(s.replace(old, new, 1))
    print('PlatformSecLib.inf: SerialPortLib added')
PY

# v21 memory-map / DarwinBoot edits
W="$RUNNER_TEMP/v21work"
rm -rf "$W"; mkdir -p "$W"
ln -s "$MU" "$W/Mu-Silicium"
ln -s "$PWD" "$W/tree"
git -C "$PWD/drivers/DarwinBoot" checkout 3c75734014cdab0acd9541e88057b7606ee7ae08 2>/dev/null || true
cp "$DEVICE/fd-patches/darwinboot/DarwinBoot.c" "$PWD/drivers/DarwinBoot/DarwinBootPkg/Driver/DarwinBoot.c"
cp "$DEVICE/fd-patches/darwinboot/Entry.S" "$PWD/drivers/DarwinBoot/DarwinBootPkg/Driver/Entry.S" 2>/dev/null || true
python3 -I "$DEVICE/fd-patches/v21/edit-v21.py" "$W"

# menu timeout 10 s
python3 - "$PWD/package/UniXNUPkg/Library/UniXNULib/Config.c" <<'PY' || true
import sys
p = sys.argv[1]
s = open(p).read()
if '"timeout = -1\\n"' in s:
    open(p, 'w').write(s.replace('"timeout = -1\\n"', '"timeout = 10\\n"', 1))
    print('timeout set to 10')
PY

brew install iasl nasm >/dev/null 2>&1 || true
CONF="$RUNNER_TEMP/edk2-conf"
mkdir -p "$CONF"
for n in target tools_def build_rule; do
  [ -f "$CONF/$n.txt" ] || cp "$EDK2/BaseTools/Conf/$n.template" "$CONF/$n.txt"
done
export WORKSPACE="$MU"
export EDK_TOOLS_PATH="$EDK2/BaseTools"
export CONF_PATH="$CONF"
export PACKAGES_PATH="$MU:$MU/Platforms/Lenovo:$MU/Silicon/MediaTek:$MU/Silicon/Silicium:$MU/Common/Mu:$MU/Common/Mu_OEM_Sample:$PWD/package:$PWD/drivers/DarwinBoot:$EDK2"
export PYTHON_COMMAND=python3
export PYTHONHASHSEED=0
export PATH="$EDK2/BaseTools/BinWrappers/PosixLike:$EDK2/BaseTools/Source/C/bin:$PATH"
export CLANG_BIN="$(brew --prefix llvm)/bin"

cd "$MU"
rm -rf "$MU/Build"
build -p tb375fcPkg/tb375fc.dsc -a AARCH64 -b DEBUG -t CLANGPDB -n "$(sysctl -n hw.ncpu)" \
      -D FD_BASE=0x40000000 -D FD_SIZE=0x800000 -D FD_BLOCKS=2048
FD="$MU/Build/tb375fcPkg/DEBUG_CLANGPDB/FV/SILICIUM_UEFI.fd"
ls -l "$FD"
sha256sum "$FD"
