#!/bin/bash
# fullbuild.sh TREE: compile every source of an XeGfx core tree into out/obj with the same flags + prefix map as the
# per-file builds (build-idrfix-x6b.sh cc1), because the objects of the core13 trees were purged. Then link.
set -euo pipefail
TREE=$(cd "$1" && pwd); X=$TREE/gpu/xegfx
[ ! -e "$TREE/.git" ] || { echo "$TREE has a .git link: refusing"; exit 1; }
export SDKROOT=/Library/Developer/CommandLineTools/SDKs/MacOSX15.4.sdk XEGFX_OVERLAY=$TREE/gpu/xkpi
(cd "$X" && TREE="$TREE" python3 - <<'PY'
import sys, os, concurrent.futures as cf
sys.path.insert(0, "harness"); import score
score.OBJ = os.path.abspath("out/obj"); score.ensure_links()
_f = score.flags; score.flags = lambda m: _f(m) + ["-ffile-prefix-map=" + os.environ["TREE"] + "=" + os.environ["HOME"] + "/hackintosh/src/NvGfx-combined"]
jobs = [(m, p) for m in "shim,kern,lkpi,drm,dmabuf,ttm,i915".split(",") for p in score.sources(m)]
with cf.ThreadPoolExecutor(max_workers=os.cpu_count()) as ex: res = list(ex.map(score.compile_one, jobs))
bad = [r for r in res if not r[2]]
print("compiled", len(res), "failed", len(bad)); [print("FAIL", r[0], r[1], r[3][:300]) for r in bad[:20]]
sys.exit(1 if bad else 0)
PY
)
FW=$(mktemp -d); trap 'rm -rf "$FW"' EXIT
cp ~/src/xe-src/fw/LICENSE.i915 ~/src/xe-src/fw/mtl_guc_70.bin ~/src/xe-src/linux-firmware/i915/mtl_huc_gsc.bin \
   ~/src/xe-src/linux-firmware/i915/mtl_gsc_1.bin ~/src/xe-src/linux-firmware/i915/mtl_dmc.bin "$FW/"  # core19: mtl_dmc.bin (only trees whose link.sh lists it embed it)
(cd "$X" && XEGFX_FW=$FW bash tools/link.sh > "$X/out/link-last.txt" 2>&1) || { tail -30 "$X/out/link-last.txt"; echo "link failed"; exit 1; }
echo "sha: $(shasum -a 256 "$X/out/XeGfx.kext/Contents/MacOS/XeGfx" | cut -c1-64)"
