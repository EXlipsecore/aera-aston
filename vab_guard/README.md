# vab_guard

`aston-vab-guard` runs in two distinct modes with very different risk
profiles. Read both sections before changing either.

## Bare mode (every boot, via `beforemodules.sh`, before module loading)

Purely defensive, never writes to super's partition table:

1. **Unmerged Virtual A/B shield** - if the target slot has an OTA snapshot
   that never finished merging, the slot's dynamic partitions are replaced
   with a zeroed loop device instead of being read as live (possibly
   half-written) data.
2. **Kernel module ABI (vermagic) shield** - compares the `vermagic` string
   baked into a `.ko` on the installed `vendor`/`vendor_dlkm` against the
   recovery kernel's own `uname -r`. If they don't match (e.g. you switched
   to a ROM built against a different kernel than AERA's prebuilt kernel),
   those partitions are shielded with a zeroed loop device *before* AERA's
   module loader gets a chance to `insmod` anything from them. The
   practical effect is a safe fallback (no GPU acceleration) instead of a
   kernel panic.

Both actions only ever *replace a partition's view* with zeroed loop
content - never touch super's partition table - so this is safe to run
unconditionally on every boot regardless of what state super is in.

## `--precreate-oplus` (only from `pre_rom_flash.sh`, only on a detected stock flash)

Stock OxygenOS/ColorOS full OTAs can omit `my_company` and `my_preload`
from `payload.bin` while the stock ROM's own `fstab.qcom` still mounts both
*without* `nofail`. If a device was running a custom ROM whose super never
had those partitions, a plain custom-ROM-to-stock transition can leave the
stock ROM's own first-stage init stalled waiting on partitions that don't
exist. `EnsureOplusSuperStubs()` writes small placeholder EROFS partitions
into super so they exist.

This is the only operation anywhere in this binary that writes to super's
LP metadata, so it is deliberately gated hard and bails (does nothing) if
any of the following aren't true:

- invoked with exactly `--precreate-oplus` (never from bare/boot-time mode)
- no pending/unmerged VAB OTA
- super's on-disk size (`BLKGETSIZE64`) is plausible (>= 256 MiB) and
  agrees with what its own LP metadata geometry claims, within 16 MiB
- super's existing LP metadata parses cleanly via `MetadataBuilder`/
  `ReadMetadata` - an empty, partial, or unrecognized super is left alone
  rather than guessed at
- a `my_product<slot>` partition already exists with nonzero size, i.e.
  this only acts on a super that already looks like a real, populated
  layout, not a blank one
- the prebuilt stub image (`/system/etc/oplus_my_company.img` /
  `oplus_my_preload.img`) exists and is exactly the expected size
- **the device reports an unlocked verified-boot state**
  (`ro.boot.verifiedbootstate=orange` and
  `ro.boot.vbmeta.device_state=unlocked`) - see caveat below

## Known, unresolved caveat - read before relying on this

The stub images built by the `aston_oplus_stub_c_gen`/`aston_oplus_stub_p_gen`
genrules in the top-level `Android.bp` are AVB-footed with this tree's own
`security/testkey_rsa2048.pem`, **not** Oplus's real production signing
key (which is not available here). The footer exists so the partitions have
a structurally valid AVB descriptor, not because it is expected to validate
against Oplus's real vbmeta chain.

This is why the verified-boot-state check above exists: on the unlocked/
orange-state devices AERA already targets (bootloader unlocked, vbmeta
verification disabled - the normal state for any device capable of running
a third-party recovery or custom ROM) AVB signature mismatches on
individual partitions are not enforced, so the wrong signing key is not
expected to matter in practice. On a locked/verified boot chain, a
wrong-key-signed partition would very likely fail verification and the
guard refuses to run at all rather than risk that.

**This entire code path is unverified on real hardware.** It is believed
correct based on reading `liblp`/AVB/first-stage-mount semantics, not
confirmed by an actual stock-ROM flash and boot. Treat it as "should help,
gated to fail safe if its assumptions are wrong" rather than "guaranteed
to work."

`pre_rom_flash.sh`'s stock-payload detection (`grep` for the `my_product`
marker in the first 2 MiB of the file) assumes it is invoked by AERA's
recovery core with the flash target's path as `$1`. That invocation itself
lives outside this device tree (in the recovery core, not here) and has
not been inspected as part of this change - only the device-tree side of
the hook has been verified to exist and parse correctly.
