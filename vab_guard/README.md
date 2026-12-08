# vab_guard

Protective-only port of the guard used in the sibling
`android_device_oneplus_aston-AERA` tree. Runs once, before vendor kernel
modules are loaded (see `beforemodules.sh`), and does exactly two things,
both purely defensive:

1. **Unmerged Virtual A/B shield** - if the target slot has an OTA snapshot
   that never finished merging, the slot's dynamic partitions are replaced
   with a zeroed loop device instead of being read as live (possibly
   half-written) data.
2. **Kernel module ABI (vermagic) shield** - compares the `vermagic` string
   baked into a `.ko` on the installed `vendor`/`vendor_dlkm` against the
   recovery kernel's own `uname -r`. If they don't match (e.g. you switched
   to a ROM built against a different kernel than AERA's prebuilt kernel),
   those partitions are shielded with a zeroed loop device *before* AERA's
   module loader gets a chance to `insmod` anything from them. A mismatched
   `.ko` loaded into the wrong kernel can crash the kernel itself, not just
   fail cleanly in userspace - this prevents that attempt from happening at
   all. The practical effect is a safe fallback (no GPU acceleration /
   `libEGL_adreno.so` disabled) instead of a kernel panic.

Both actions only ever *replace a partition's view* with zeroed loop
content - they never touch super's partition table - so this is safe to run
unconditionally on every boot, regardless of what state super or the
installed ROM is in.

## Deliberately not included here

The sibling tree also has an `EnsureOplusSuperStubs()` feature that
auto-creates `my_company`/`my_preload` stub partitions for stock
OxygenOS/ColorOS installs by rewriting super's LP metadata, and runs it
*unconditionally on every plain boot* (via `beforemodules.sh` with no
arguments). That read-modify-write of super metadata, run unconditionally
regardless of super's actual state, was identified as the likely cause of
reproducible black-screen/EDL bricks when super was empty, partial, or
left over from a different ROM (e.g. right after `fastboot wipe-super`, or
switching between custom ROMs).

This tree does not port that function. If/when Oplus stub support is
needed:
- it must only run from an explicit "flash stock ROM" action
  (`pre_rom_flash.sh`), never from a bare/boot-time invocation;
- it must validate the super block's actual on-disk size (`BLKGETSIZE64`)
  against what the rebuilt metadata assumes before calling
  `UpdatePartitionTable()`, and abort instead of writing if they disagree
  or if the existing metadata doesn't round-trip cleanly through
  `ReadMetadata()` first.
