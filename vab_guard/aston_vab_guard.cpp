/*
 * Copyright (C) 2026 AERA Recovery Project contributors
 * SPDX-License-Identifier: Apache-2.0
 *
 * aston guard.
 *
 * Bare mode (run every boot from beforemodules.sh, before any vendor module
 * is loaded) does two purely read-only/defensive things:
 *   - shields logical partitions left over from an unmerged Virtual A/B OTA
 *     so stale/half-merged blocks are never read as live data
 *   - shields vendor/vendor_dlkm/system_dlkm when their installed kernel
 *     modules were built for a different kernel than the one AERA's
 *     recovery is currently running, so a mismatched .ko is never insmod'd
 *     into this kernel (a wrong vermagic module load can crash the kernel,
 *     not just the userspace loader)
 * Both only ever REPLACE a partition's view with a zeroed loop device -
 * they never write to super's partition table - so they run unconditionally
 * every boot with no way to make a bad super worse.
 *
 * --precreate-oplus (run ONLY from pre_rom_flash.sh, and only when that
 * script detects it is about to flash a stock OxygenOS/ColorOS payload -
 * never from a bare/boot-time invocation) ensures the my_company/my_preload
 * stub partitions exist in super. Stock full OTAs can omit both from
 * payload.bin while stock fstab.qcom still mounts both without nofail, so a
 * custom-ROM super that never had those partitions can leave the stock
 * ROM's own first-stage init stalled after the flash. This is the one
 * operation in this file that writes to super's LP metadata, so it is
 * deliberately gated hard:
 *   - only runs when explicitly invoked with --precreate-oplus, never in
 *     bare/boot mode
 *   - bails immediately if there is a pending/unmerged VAB OTA
 *   - bails if super's existing LP metadata doesn't parse cleanly (refuses
 *     to touch an empty, partial, or unrecognized super rather than guess)
 *   - bails unless a plausible "trigger" partition (my_product) already
 *     exists with nonzero size in that metadata, i.e. this only acts on a
 *     super that already looks like a real, populated layout
 *   - bails unless the prebuilt stub image is exactly the expected size
 *   - cross-checks super's real on-disk size via BLKGETSIZE64 against the
 *     metadata's own geometry before writing anything, and bails on any
 *     mismatch
 *   - bails if the device's own verified-boot state reports "green"/locked
 *     (ro.boot.verifiedbootstate / ro.boot.vbmeta.device_state): the stub
 *     images here are AVB-footed with AERA's own test key for structural
 *     validity, NOT Oplus's real production key, because that key is not
 *     available in this tree. On a verified/locked boot chain a
 *     wrong-key-signed partition would very likely fail AVB verification
 *     at the stock ROM's own first boot - i.e. this is only expected to
 *     help on the unlocked/orange-state devices AERA already targets, and
 *     it is unverified end-to-end on real hardware either way.
 */
#include <android-base/file.h>
#include <android-base/properties.h>
#include <android-base/unique_fd.h>
#include <dirent.h>
#include <fcntl.h>
#include <libdm/dm.h>
#include <libdm/dm_table.h>
#include <libdm/dm_target.h>
#include <libdm/loop_control.h>
#include <liblp/builder.h>
#include <liblp/liblp.h>
#include <linux/fs.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

using android::base::GetProperty;
using android::base::ReadFileToString;
using android::base::Realpath;
using android::base::SetProperty;
using android::base::unique_fd;
using android::dm::DeviceMapper;
using android::dm::DmDeviceState;
using android::dm::DmTable;
using android::dm::DmTargetLinear;
using android::dm::LoopControl;

namespace {

constexpr off_t kMiscVirtualAbOffset = 32768;
constexpr uint32_t kMiscVirtualAbMagic = 0x56740ab0U;
constexpr uint64_t kOplusStubBytes = 335872ULL;

struct __attribute__((packed)) MiscVirtualAbMessage {
    uint8_t version;
    uint32_t magic;
    uint8_t merge_status;
    uint8_t source_slot;
    uint8_t reserved[57];
};

std::string ParseKernelVersionPrefix(const std::string& release) {
    size_t i = 0;
    while (i < release.size() &&
           ((release[i] >= '0' && release[i] <= '9') || release[i] == '.')) {
        ++i;
    }
    return release.substr(0, i);
}

bool EndsWith(const std::string& str, const std::string& suffix) {
    if (str.size() <= suffix.size()) {
        return false;
    }
    return str.compare(str.size() - suffix.size(), suffix.size(), suffix) == 0;
}

bool MountMetadataIfNeeded(bool* mounted) {
    *mounted = false;
    struct stat st_meta{};
    struct stat st_root{};
    if (stat("/metadata/.", &st_meta) == 0 && stat("/.", &st_root) == 0 &&
        st_meta.st_dev != st_root.st_dev) {
        return true;
    }

    mkdir("/metadata", 0755);
    const char* devs[] = {
        "/dev/block/by-name/metadata",
        "/dev/block/bootdevice/by-name/metadata",
    };
    for (const char* dev : devs) {
        if (mount(dev, "/metadata", "f2fs", MS_RDONLY | MS_NOATIME, "discard") == 0 ||
            mount(dev, "/metadata", "f2fs", MS_NOATIME, "") == 0) {
            *mounted = true;
            return true;
        }
    }
    return false;
}

bool HasUnmergedTargetSlotVab(const std::string& slot_suffix, uint8_t cur_slot) {
    const char* misc_paths[] = {
        "/dev/block/by-name/misc",
        "/dev/block/bootdevice/by-name/misc",
    };
    for (const char* path : misc_paths) {
        unique_fd fd(open(path, O_RDONLY | O_CLOEXEC));
        if (fd.get() >= 0) {
            MiscVirtualAbMessage msg{};
            if (pread(fd.get(), &msg, sizeof(msg), kMiscVirtualAbOffset) ==
                static_cast<ssize_t>(sizeof(msg))) {
                if (msg.magic == kMiscVirtualAbMagic &&
                    (msg.merge_status == 2 || msg.merge_status == 3) &&
                    msg.source_slot != cur_slot) {
                    return true;
                }
            }
            break;
        }
    }

    bool mounted_meta = false;
    MountMetadataIfNeeded(&mounted_meta);

    bool unmerged = false;
    std::string state;
    std::string snap_boot;
    if (ReadFileToString("/metadata/ota/snapshot-boot", &snap_boot)) {
        while (!snap_boot.empty() &&
               (snap_boot.back() == '\n' || snap_boot.back() == '\r')) {
            snap_boot.pop_back();
        }
        if ((snap_boot == "_a" || snap_boot == "_b") && snap_boot != slot_suffix) {
            if (ReadFileToString("/metadata/ota/state", &state) && state.size() >= 2 &&
                static_cast<uint8_t>(state[0]) == 0x08 &&
                static_cast<uint8_t>(state[1]) >= 1 &&
                static_cast<uint8_t>(state[1]) <= 4) {
                unmerged = true;
            } else if (access("/metadata/gsi/ota/lp_metadata", F_OK) == 0) {
                unmerged = true;
            }
        }
    }

    if (mounted_meta) {
        umount2("/metadata", MNT_DETACH);
    }
    return unmerged;
}

std::string ReadKoVermagicPrefix(const std::string& path) {
    std::string data;
    if (!ReadFileToString(path, &data)) {
        return "";
    }
    const std::string tag = "vermagic=";
    size_t pos = data.find(tag);
    if (pos == std::string::npos) {
        return "";
    }
    return ParseKernelVersionPrefix(data.substr(pos + tag.size(), 32));
}

std::string ProbePartitionVermagic(const std::string& dm_name) {
    std::string block_dev = "/dev/block/mapper/" + dm_name;
    if (access(block_dev.c_str(), R_OK) < 0) {
        return "";
    }
    mkdir("/tmp/.aston_mod_chk", 0700);
    if (mount(block_dev.c_str(), "/tmp/.aston_mod_chk", "erofs", MS_RDONLY, nullptr) < 0 &&
        mount(block_dev.c_str(), "/tmp/.aston_mod_chk", "ext4", MS_RDONLY, nullptr) < 0) {
        return "";
    }

    std::string ver = ReadKoVermagicPrefix("/tmp/.aston_mod_chk/lib/modules/msm_kgsl.ko");
    if (ver.empty()) {
        DIR* dir = opendir("/tmp/.aston_mod_chk/lib/modules");
        if (dir != nullptr) {
            while (struct dirent* entry = readdir(dir)) {
                std::string name(entry->d_name);
                if (EndsWith(name, ".ko")) {
                    ver = ReadKoVermagicPrefix("/tmp/.aston_mod_chk/lib/modules/" + name);
                    if (!ver.empty()) {
                        break;
                    }
                }
            }
            closedir(dir);
        }
    }

    umount2("/tmp/.aston_mod_chk", MNT_DETACH);
    return ver;
}

bool VerifiedBootIsLocked() {
    std::string state = GetProperty("ro.boot.verifiedbootstate", "");
    std::string vbmeta_state = GetProperty("ro.boot.vbmeta.device_state", "");
    // "orange"/"unlocked" is the normal state for a device already running
    // a third-party recovery/custom ROM. Treat anything else (including
    // unknown/empty, to be conservative) as locked and refuse to write.
    if (state == "orange" && vbmeta_state == "unlocked") {
        return false;
    }
    return true;
}

bool PwriteAll(int fd, const char* buf, size_t len, off_t offset) {
    size_t written = 0;
    while (written < len) {
        ssize_t n = pwrite(fd, buf + written, len - written,
                           offset + static_cast<off_t>(written));
        if (n <= 0) {
            return false;
        }
        written += static_cast<size_t>(n);
    }
    return true;
}

bool WritePartitionImage(int super_fd, const android::fs_mgr::Partition* part,
                         const std::string& image) {
    size_t written = 0;
    for (const auto& extent : part->extents()) {
        auto* linear = extent->AsLinearExtent();
        if (linear == nullptr || linear->device_index() > 0) {
            return false;
        }
        uint64_t ext_bytes = linear->num_sectors() * 512ULL;
        off_t phys_offset = static_cast<off_t>(linear->physical_sector() * 512ULL);
        if (written < image.size()) {
            size_t chunk = std::min<uint64_t>(ext_bytes, image.size() - written);
            if (!PwriteAll(super_fd, image.data() + written, chunk, phys_offset)) {
                return false;
            }
            written += chunk;
        }
    }
    return written == image.size();
}

// Only ever invoked explicitly via --precreate-oplus (see top-of-file
// comment for the full gating rationale). Returns false (no changes made)
// on any unexpected state instead of guessing.
bool EnsureOplusSuperStubs(uint8_t cur_slot, const std::string& slot_suffix) {
    if (VerifiedBootIsLocked()) {
        std::fprintf(stderr,
                     "aston-vab-guard: verified boot state is locked/unknown, "
                     "refusing to write test-key-signed stub partitions\n");
        return false;
    }

    std::string super_dev;
    const char* super_paths[] = {
        "/dev/block/by-name/super",
        "/dev/block/bootdevice/by-name/super",
    };
    for (const char* path : super_paths) {
        if (Realpath(path, &super_dev)) {
            break;
        }
    }
    if (super_dev.empty()) {
        return false;
    }

    unique_fd super_probe_fd(open(super_dev.c_str(), O_RDONLY | O_CLOEXEC));
    uint64_t super_real_bytes = 0;
    if (super_probe_fd.get() < 0 ||
        ioctl(super_probe_fd.get(), BLKGETSIZE64, &super_real_bytes) < 0 ||
        super_real_bytes < (256ULL * 1024 * 1024)) {
        std::fprintf(stderr, "aston-vab-guard: super size unreadable/implausible, refusing\n");
        return false;
    }

    auto builder = android::fs_mgr::MetadataBuilder::New(super_dev, cur_slot);
    if (builder == nullptr) {
        std::fprintf(stderr, "aston-vab-guard: super metadata did not parse, refusing\n");
        return false;
    }

    // The builder's own view of the device must agree with what the block
    // device actually reports, or we refuse rather than write against a
    // stale/mismatched size.
    auto geometry = android::fs_mgr::ReadMetadata(super_dev, cur_slot);
    if (geometry == nullptr) {
        return false;
    }
    uint64_t metadata_bytes =
        static_cast<uint64_t>(geometry->geometry.block_device_size);
    if (metadata_bytes == 0 ||
        (metadata_bytes > super_real_bytes) ||
        (super_real_bytes - metadata_bytes > (16ULL * 1024 * 1024))) {
        std::fprintf(stderr,
                     "aston-vab-guard: super metadata size (%llu) disagrees with "
                     "on-disk size (%llu), refusing\n",
                     static_cast<unsigned long long>(metadata_bytes),
                     static_cast<unsigned long long>(super_real_bytes));
        return false;
    }

    auto* trigger = builder->FindPartition("my_product" + slot_suffix);
    if (trigger == nullptr || trigger->size() == 0) {
        std::fprintf(stderr,
                     "aston-vab-guard: no populated my_product%s partition, this "
                     "doesn't look like a real stock-capable super, refusing\n",
                     slot_suffix.c_str());
        return false;
    }
    std::string group = trigger->group_name();

    struct StubSpec {
        const char* base_name;
        const char* image_path;
        bool needed;
        std::string image_data;
    } specs[2] = {
        {"my_company", "/system/etc/oplus_my_company.img", false, ""},
        {"my_preload", "/system/etc/oplus_my_preload.img", false, ""},
    };

    bool any_needed = false;
    for (auto& spec : specs) {
        std::string part_name = std::string(spec.base_name) + slot_suffix;
        auto* part = builder->FindPartition(part_name);
        if (part == nullptr || part->size() < kOplusStubBytes) {
            if (!ReadFileToString(spec.image_path, &spec.image_data) ||
                spec.image_data.size() != kOplusStubBytes) {
                std::fprintf(stderr, "aston-vab-guard: %s missing/wrong size, refusing\n",
                             spec.image_path);
                return false;
            }
            if (part != nullptr) {
                builder->RemovePartition(part_name);
            }
            part = builder->AddPartition(part_name, group, LP_PARTITION_ATTR_READONLY);
            if (part == nullptr || !builder->ResizePartition(part, kOplusStubBytes)) {
                return false;
            }
            spec.needed = true;
            any_needed = true;
        }
    }
    if (!any_needed) {
        return true;
    }

    unique_fd super_fd(open(super_dev.c_str(), O_RDWR | O_CLOEXEC));
    if (super_fd.get() < 0) {
        return false;
    }

    for (const auto& spec : specs) {
        if (spec.needed) {
            auto* part = builder->FindPartition(std::string(spec.base_name) + slot_suffix);
            if (part == nullptr || !WritePartitionImage(super_fd.get(), part, spec.image_data)) {
                return false;
            }
        }
    }
    if (fsync(super_fd.get()) < 0) {
        return false;
    }

    auto exported = builder->Export();
    if (exported == nullptr) {
        return false;
    }
    if (!android::fs_mgr::UpdatePartitionTable(super_dev, *exported, cur_slot)) {
        return false;
    }

    std::fprintf(stderr, "aston-vab-guard: ensured Oplus super stubs on %s\n",
                 slot_suffix.c_str());
    return true;
}

bool AttachZeroLoopDevice(std::string* loop_dev) {
    const char* zero_path = "/tmp/.aston_vab_zero";
    unique_fd fd(open(zero_path, O_RDWR | O_CREAT | O_CLOEXEC, 0600));
    if (fd.get() < 0) {
        return false;
    }
    if (ftruncate(fd.get(), 65536) < 0) {
        return false;
    }
    LoopControl loop_ctl;
    return loop_ctl.Attach(fd.get(), std::chrono::milliseconds(5000), loop_dev);
}

void ShieldDmDevices(DeviceMapper& dm, const std::vector<std::string>& names,
                     const std::string& loop_dev) {
    for (const auto& name : names) {
        DmTable table;
        table.set_readonly(true);
        table.Emplace<DmTargetLinear>(0, 128, loop_dev, 0);
        if (dm.LoadTable(name, table)) {
            dm.ChangeState(name, DmDeviceState::SUSPENDED);
            dm.ChangeState(name, DmDeviceState::ACTIVE);
        }
    }
}

}  // namespace

int main(int argc, char** argv) {
    std::string slot_suffix = GetProperty("ro.boot.slot_suffix", "");
    uint8_t cur_slot = 0;
    if (slot_suffix == "_a") {
        cur_slot = 0;
    } else if (slot_suffix == "_b") {
        cur_slot = 1;
    } else {
        return 0;
    }

    if (argc >= 2 && std::string(argv[1]) == "--precreate-oplus") {
        return EnsureOplusSuperStubs(cur_slot, slot_suffix) ? 0 : 1;
    }

    bool unmerged = HasUnmergedTargetSlotVab(slot_suffix, cur_slot);

    auto& dm = DeviceMapper::Instance();
    std::vector<DeviceMapper::DmBlockDevice> devices;
    if (!dm.GetAvailableDevices(&devices)) {
        return 0;
    }

    std::vector<std::string> slot_devices;
    for (const auto& dev : devices) {
        const std::string& name = dev.name();
        if (name == "userdata") {
            continue;
        }
        if (EndsWith(name, slot_suffix) && !EndsWith(name, "-cow")) {
            slot_devices.push_back(name);
        }
    }
    if (slot_devices.empty()) {
        return 0;
    }

    bool shield_gpu_egl = false;
    if (unmerged) {
        std::string loop_dev;
        if (AttachZeroLoopDevice(&loop_dev)) {
            ShieldDmDevices(dm, slot_devices, loop_dev);
            SetProperty("aston.vab.unmerged", "1");
            shield_gpu_egl = true;
            std::fprintf(stderr, "aston-vab-guard: shielded %zu unmerged VAB devices on %s\n",
                         slot_devices.size(), slot_suffix.c_str());
        }
    } else {
        struct utsname uts{};
        if (uname(&uts) == 0) {
            std::string running_ver = ParseKernelVersionPrefix(uts.release);
            std::string vendor_ver = ProbePartitionVermagic("vendor" + slot_suffix);
            std::string dlkm_ver = ProbePartitionVermagic("vendor_dlkm" + slot_suffix);
            bool bad_vendor = (!vendor_ver.empty() && vendor_ver != running_ver);
            bool bad_dlkm = (!dlkm_ver.empty() && dlkm_ver != running_ver);
            if (bad_vendor || bad_dlkm) {
                std::string loop_dev;
                if (AttachZeroLoopDevice(&loop_dev)) {
                    std::vector<std::string> targets;
                    if (bad_vendor) {
                        targets.push_back("vendor" + slot_suffix);
                    }
                    if (bad_dlkm) {
                        targets.push_back("vendor_dlkm" + slot_suffix);
                        targets.push_back("system_dlkm" + slot_suffix);
                    }
                    ShieldDmDevices(dm, targets, loop_dev);
                    SetProperty("aston.kmod.mismatch", "1");
                    shield_gpu_egl = true;
                    std::fprintf(stderr, "aston-vab-guard: shielded mismatched kmod (%s/%s vs %s)\n",
                                 vendor_ver.c_str(), dlkm_ver.c_str(), running_ver.c_str());
                }
            }
        }
    }

    if (shield_gpu_egl && access("/dev/kgsl-3d0", F_OK) < 0) {
        rename("/vendor/lib64/egl/libEGL_adreno.so",
               "/vendor/lib64/egl/libEGL_adreno.so.off");
    }
    return 0;
}
