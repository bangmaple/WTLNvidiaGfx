# HP ProBook 4 G1i (Arrow Lake-H, Arc 140T) branch: `hp-probook-4-g1i`

This branch is the exact source of the XeGfx kexts that run the macOS desktop on the Intel Arc 140T (8086:7D51)
of an HP ProBook 4 G1i. The full machine setup (OpenCore EFI, SSDTs, other kexts, notes) is in
<https://github.com/bangmaple/HP-PROBOOK-4-G1i-HACKINTOSH>.

Base: upstream [watchthelight-labs/WTLNvidiaGfx](https://github.com/watchthelight-labs/WTLNvidiaGfx) branch `xe`
(also on `xe-2.6.2`), commit `5a19a73f` (xegfx 0.0.44). All credit for XeGfx, NvGfx and the NullMoth base goes to
their authors. Licenses are unchanged (see `LICENSE`, `NOTICE`, and `gpu/xegfx/LICENSE`). Some patches come from
other hackintosh projects and keep their credit in the commit messages: ArrowWhatever
(github.com/Mountainatic/ArrowWhatever) and the ThinkBook 14 G7 project (github.com/Fromnowon/ThinkBook-14-G7-IAH-Hackintosh).

## Builds on this branch

| Kext | Version | sha256 of the binary | Build |
|---|---|---|---|
| XeGfx (core) | 0.0.61 (gpu-audit-20261223), installed and running | `901718fd57c9d3db3f481884a16a4afb52223b8b382b62b97af268c2c41ec2b5` | `tools/hp/build-xegfx-core.sh <tree>` |
| XeGfxAccel | 0.1.31, running | `1ac507acecad0d4d7e925d34fe99050ca10e48004eeb9cd36e30541cd8bb2c9f` | `OUTROOT=out bash build/nvgfx/build_nvaccel.sh xegfxaccel` |
| XeGfxDisplay | 0.7.13 (H11) | `41c3437b6bfde1dd...` | `KEXTROOT=$PWD/kexts/XeGfxDisplay bash tools/hp/build-xegfxdisplay.sh` |
| XeGfxAGDC | 0.1.1 | `8740bef4162dbfecc4f96f4f2e5eb037dd6d0144768ac51fc74d0e81799b6032` | `OUTROOT=out bash build/nvgfx/build_xegfxagdc.sh` |
| XeGfxIntelFB | 0.5 | unchanged from upstream | `build/nvgfx` |

The Display and AGDC hashes were rebuilt from this branch bit for bit, and so was XeGfxAccel up to 0.1.30
(`SDKROOT=/Library/Developer/CommandLineTools/SDKs/MacOSX15.4.sdk`, ad-hoc signed with `codesign -f -s -`).
The XeGfx 0.0.59 and XeGfxAccel 0.1.31 hashes are those of the installed binaries. They were built from local trees
whose sources match this branch; they were not rebuilt from a fresh clone. The core build needs the Linux i915/drm
sources the upstream harness links (`gpu/xegfx/harness`) and the MTL GuC/HuC/GSC/DMC firmware from linux-firmware.
Its `-ffile-prefix-map` points at the original build path, which the hash depends on.

## What changed and why (one commit per kext)

1. **Kernel, display and media GT history** (squash of the local `hp-xe` .. `hp-gt1fix2` branches): compiled-in
   panel EDID for the CMN 0x148d 1920x1200 panel, S0ix system sleep (i915 dev_pm_ops driver, IOPM child of the GPU,
   sleep gate, GGTT PTE save/restore), `_callout_stop_safe` panic fix, HDMI mirror on pipe B, VideoToolbox
   out-of-process decode nub (`xegfx-vt-oop`), media GT1 bring-up fixes (GuC flush, RC6 restore, WC maps).
2. **Core 0.0.55** (core18c..core19c, see item 6): shmem page runs and page pool (core15-17); the pool now trims on memory pressure and to its low
   watermark each second (core18, `debug.xegfx_shmem_pool_policy`); thread shadow table 4096 -> 65536 slots so it
   cannot fill and lookups stay short (core18b).
3. **XeGfxAccel 0.1.30** (0.1.26 base): external displays (head5/head6, zero copy, rotation), GPU sensors, scanout coherency,
   pipelined flips, and X13/X14: a flip never scans out an unfinished composite, and short GPU waits keep the
   frame's mark (fixes ~2 s of distortion after unplugging AC).
4. **XeGfxDisplay 0.7.13** (0.7.5 base): external framebuffer class (extended desktop, two externals), panel mode ids, rotation,
   fastboot console copy, backlight save/restore, backlight dark at display-off and sleep entry.
5. **XeGfxAGDC 0.1.1**: external framebuffers get a slot in the AGDC table, so WindowServer builds a pipe for them.

6. **Newer core, accel and display work (2026-12-20/21)**:
   - core18c (0.0.52): `debug.xegfx_gt*` sysctls refuse reads (EAGAIN) while the GPU is in D3hot, where BAR reads give 0xFFFFFFFF.
   - core19 (0.0.53): the DMC firmware `mtl_dmc.bin` is embedded in the kext (it never loaded before, so runtime power management
     was disabled); PSR runtime gate `debug.xegfx_psr` (default off) and NVRAM `xegfx-disp-psr`, `xegfx-disp-nodmc`.
   - core19b (0.0.54): registers `debug.xegfx_psr`. core19c (0.0.55): `debug.xegfx_dc` and `debug.xegfx_psr_info` read-outs,
     `xgPsrFlush` platform function, GSC proxy failure downgraded to an info line (no CSME/MEI on macOS).
   - XeGfxAccel 0.1.28 (logs bad `set_id_mode` bits), 0.1.29 (CPU rotate+scale copy, `debug.xegfxaccel_x3scale`), 0.1.30 (PSR flush).
   - XeGfxDisplay 0.7.6..0.7.13 (H3..H11): hotplug of a rotated external display (mode lists, scaled "looks like" sizes,
     hi-res mode flag, Default mode so System Settings lists the display); 0.7.8..0.7.10 are trace-only builds.

The userland pieces (Mesa ANV performance patches and the XeMTL binary-patch scripts) are in
<https://github.com/bangmaple/xegfx-anv-patches>. XeMTLDriver itself is not published here.

7. **Memory shrinker and screenshot lock counts (2026-12-21/22)**:
   - XeGfxAccel 0.1.31: XGDR user-client selector 14 (surface id to read-only and write lock counts, read-only), used
     by the xesnap "lockwait" in WindowServer. That path did not catch the screenshot lock (it is taken after commit);
     later xesnap builds fix it in userland. See the xegfx-anv-patches repository.
   - core 0.0.56: under memory pressure, idle shmem buffer objects are copied to a pageable store and their wired pages
     freed; they are restored when used again. The shmem pool pressure trim also works now.
     sha256 `6a29c3b2147f887f10cfd7a6d5e4e504f92f0e6e210a8aa4bfa16be397c038ac`.
   - core 0.0.57: a buffer restored in the last 120 s is skipped (in the 0.0.56 test about 40 % of stored pages came
     straight back). sha256 `c9a972b964e525e919e89b24758eda7e302eb063a3a09fbff930d7f4f7cc2114`.
   - core 0.0.58: a restored buffer stays resident until freed, one pass per pressure rise (0.0.57 under a held warning
     level restored 73 % of stored pages). sha256 `977eba393e29a2c8ef1d478e72cd574461d19fd2d0ab12a923590835ec500fa3`.
   - core 0.0.59: repeat a pass every 10 s while pressure stays, as long as the last pass stored a new buffer (with 0.0.58
     the single pass hit a hot 128 MB buffer and nothing else was reclaimed). Its effect
     under pressure has no written test result yet.
   - Switches: `debug.xegfx_shrink` (default 1, 0 stops new evictions), stats in `debug.xegfx_shrink_stats`.

## Core 0.0.61 to 0.0.64 (2026-12-23)

| Version | State | sha256 of the XeGfx binary |
|---|---|---|
| 0.0.61 | **installed and running** | `901718fd57c9d3db3f481884a16a4afb52223b8b382b62b97af268c2c41ec2b5` |
| 0.0.63 | built and staged, never loaded; superseded by 0.0.64 | `f078af9ea58f720d55d657745740fe2f5d77c27635c519e673e1fb1d7ce7d890` |
| 0.0.64 | built and staged, **never loaded**; its RCU change is still being audited | `5048680309d0ede2f696a11b8fde30d2697bd18532882f64d12a00728f7f318b` |

- 0.0.61: three CPU-time changes in the submit path, bits of `debug.xegfx_fast` (default 7): 1 = early GT wake with
  interrupts on, 2 = lock-free page lookup, 4 = no zero-then-flush for reused pages. A user-space test showed that an
  earlier wake shortens submit; no gain of the kext change itself has a written measurement. 0.0.60 was never installed.
- 0.0.63: eight Linux i915 fixes (execbuffer, shmem page leak, busy query and VMA lifetime under RCU, waitboost count,
  GuC deregister) and the Balancer/DCC switch `debug.xegfx_slpc_fw` (default 0; state in `debug.xegfx_slpc_state`).
  Found by reading source; none is tied to a crash seen on this machine.
- 0.0.64: 0.0.63 plus `linux_rcu.c`, which waits for a grace period without holding the thread lock with interrupts
  masked. The disassembly shows the old lock; that it ever caused a panic or stutter here is not proven.

The binaries were built from local trees whose `gpu/` sources match these commits; they were not rebuilt from a clone.

## Boot-args used on this machine (OCXE profile)

`xegfxaccelboot=1 xegfx.irqoff_check=0 xegfxx11=1 xegfxpcipm=3 xegfxfastboot=3 xegfxs2idlerc6=1 xegfxx8diag=0`

Opt-in switches added by this branch: `xegfxslpblank=0` (no backlight dark at sleep), `xegfx-disp-ext=1` (NVRAM,
external display), `xegfx-vt-oop` (NVRAM, VideoToolbox nub), `xegfx-media-gt` (NVRAM, media GT one-shot),
`debug.xegfx_shmem_pool_policy=0|1`, `debug.xegfx_shmem_pool=0`.

This is a test driver for one laptop. It can panic or hang other machines. Keep a boot entry without it.
