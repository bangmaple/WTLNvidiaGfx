#!/bin/bash
# X1 external display (HDMI mirror on pipe B) -- installs ONLY the XeGfx core built in the hp-xe-extdisp worktree.
# Keeps XeGfxDisplay (fbwake v3), XeGfxAccel and the rest untouched. Rebuilds the Aux KC only.
#   sudo bash install-xegfx-extdisp.sh            install the X1 core (saves the current core first)
#   sudo bash install-xegfx-extdisp.sh --off      restore the saved core
# The feature is also gated at run time by NVRAM xegfx-disp-ext (absent/0 = the old eDP-only behaviour):
#   sudo nvram 7C436110-AB2A-4BBB-A880-FE41995C9F82:xegfx-disp-ext=%01%00%00%00     # HDMI mirror
#   sudo nvram -d 7C436110-AB2A-4BBB-A880-FE41995C9F82:xegfx-disp-ext               # off
set -euo pipefail
[ "$(id -u)" -eq 0 ] || { echo "Run with sudo" >&2; exit 1; }
HERE="$(cd "$(dirname "$0")" && pwd)"
NEW="${XEGFX_EXT_KEXT:-$HERE/../../out-extdisp/XeGfx.kext}"
DST=/Library/Extensions/XeGfx.kext
SAVE=/var/db/hp-xegfx-pre-extdisp
AUX=/Library/KernelCollections/AuxiliaryKernelExtensions.kc
rebuild_aux() {
  rm -f /private/tmp/AuxKC.new
  kmutil create -n aux --volume-root / --allow-missing-kdk \
    -B /System/Library/KernelCollections/BootKernelExtensions.kc \
    -S /System/Library/KernelCollections/SystemKernelExtensions.kc \
    --repository /Library/Extensions -A /private/tmp/AuxKC.new -z
  ditto --noextattr /private/tmp/AuxKC.new "$AUX"
  echo "Aux KC rebuilt: $(stat -f %z "$AUX") bytes"
}
if [ "${1:-}" = "--off" ]; then
  [ -d "$SAVE/XeGfx.kext" ] || { echo "nothing saved in $SAVE" >&2; exit 1; }
  rm -rf "$DST"; ditto --noextattr "$SAVE/XeGfx.kext" "$DST"; chown -R root:wheel "$DST"
  rebuild_aux; echo "Previous XeGfx core restored. Reboot."; exit 0
fi
B="$NEW/Contents/MacOS/XeGfx"
[ -f "$B" ] || { echo "no core at $NEW" >&2; exit 1; }
grep -aq 'kms: X1 commit' "$B" || { echo "$NEW is not the X1 build" >&2; exit 1; }
grep -aq 'power-down request outside system sleep' "$B" || { echo "$NEW is not the xg_pm v2 build" >&2; exit 1; }
[ -f "$NEW/Contents/Resources/mtl_guc_70.bin" ] || { echo "$NEW has no embedded GuC firmware" >&2; exit 1; }
otool -tV -p __callout_stop_safe "$B" | sed -n 3,60p | grep -q mach_absolute_time || { echo "$NEW lacks the panic fix" >&2; exit 1; }
[ -d "$SAVE/XeGfx.kext" ] || { mkdir -p "$SAVE"; ditto --noextattr "$DST" "$SAVE/XeGfx.kext"; echo "saved current core to $SAVE"; }
rm -rf "$DST"; ditto --noextattr "$NEW" "$DST"; chown -R root:wheel "$DST"; chmod -R go-w "$DST"
rebuild_aux
grep -aq 'family wake work' /Library/Extensions/XeGfxDisplay.kext/Contents/MacOS/XeGfxDisplay && echo "XeGfxDisplay fbwake still in place."
echo "X1 core installed. Set NVRAM xegfx-disp-ext=1 (see header), connect HDMI, reboot into the XeGfx entry."
