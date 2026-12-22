/*
 * NexIOS RTOS — Development Roadmap / Kernel Core
 * Copyright (C) 2026 Arnold Hasshold
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <https://www.gnu.org/licenses/>.
 */

/// @file driver.cpp
/// @brief Implementation of the driver registry.

#include <kernel/driver/driver.hpp>
#include <kernel/ipc/driver_client.hpp>
#if !CONFIG_DRIVER_PD_BLOCK && !CONFIG_BLOCK_SRV
#include <kernel/driver/ahci.hpp>
#include <kernel/driver/ata_pio.hpp>
#include <kernel/driver/virtio_blk.hpp>
#include <kernel/vfs/fat32_fs.hpp>
#include <kernel/core/global_state.hpp>
#endif
#include <kernel/memory/mempool.hpp>
#include <kernel/test/resource_tracker.hpp>

namespace kernel {

constinit Driver *DriverRegistry::drivers_[MAX_DRIVERS] = {};
constinit size_t DriverRegistry::count_ = 0;

void DriverRegistry::init() {
    count_ = 0;
}

void DriverRegistry::register_driver(const char *name, const char *description,
                                     bool (*init)(), void (*exit)(),
                                     uint32_t irq_line) {
    if (count_ >= MAX_DRIVERS)
        return;
    auto *drv = static_cast<Driver *>(MemPool::alloc(sizeof(Driver)));
    if (!drv)
        return;
    *drv = {name, description, init, exit, DriverState::UNLOADED, irq_line};
    kernel::test::ResourceTracker::instance().track_driver_add();
    drivers_[count_++] = drv;
}

bool DriverRegistry::load(const char *name) {
    for (size_t i = 0; i < count_; ++i) {
        auto *drv = drivers_[i];
        if (!drv || !drv->name)
            continue;
        const char *a = drv->name;
        const char *b = name;
        while (*a && *b && *a == *b) {
            ++a;
            ++b;
        }
        if (*a || *b)
            continue;

        if (drv->state == DriverState::LOADED)
            return true;
        if (!drv->init)
            return false;
        bool ok = drv->init();
        drv->state = ok ? DriverState::LOADED : DriverState::ERROR;
        return ok;
    }
    return false;
}

void DriverRegistry::unload(const char *name) {
    for (size_t i = 0; i < count_; ++i) {
        auto *drv = drivers_[i];
        if (!drv || !drv->name)
            continue;
        const char *a = drv->name;
        const char *b = name;
        while (*a && *b && *a == *b) {
            ++a;
            ++b;
        }
        if (*a || *b)
            continue;

        if (drv->state == DriverState::LOADED && drv->exit) {
            drv->exit();
        }
        drv->state = DriverState::UNLOADED;
        kernel::test::ResourceTracker::instance().track_driver_remove();
        MemPool::free(drv);
        drivers_[i] = nullptr;
        return;
    }
}

void DriverRegistry::unload_all() {
    for (size_t i = 0; i < count_; ++i) {
        auto *drv = drivers_[i];
        if (!drv)
            continue;

        if (drv->state == DriverState::LOADED && drv->exit) {
            drv->exit();
        }
        drv->state = DriverState::UNLOADED;
        kernel::test::ResourceTracker::instance().track_driver_remove();
        MemPool::free(drv);
        drivers_[i] = nullptr;
    }
    count_ = 0;
}

const Driver *DriverRegistry::find(const char *name) {
    for (size_t i = 0; i < count_; ++i) {
        auto *drv = drivers_[i];
        if (!drv || !drv->name)
            continue;
        const char *a = drv->name;
        const char *b = name;
        while (*a && *b && *a == *b) {
            ++a;
            ++b;
        }
        if (*a == '\0' && *b == '\0')
            return drv;
    }
    return nullptr;
}

} // namespace kernel

extern "C" void debug_write(const char *msg);

namespace kernel {
namespace driver_client {

void boot_init_driver_registry() {
    DriverRegistry::init();
    DriverRegistry::register_driver("keyboard", "PS/2 Tastaturtreiber",
                                    nullptr, nullptr, 1);
    DriverRegistry::register_driver("timer", "PIT Timer (1000 Hz)", nullptr,
                                    nullptr, 0);
    DriverRegistry::register_driver("framebuffer",
                                    "Framebuffer Grafiktreiber", nullptr,
                                    nullptr, 0);
    DriverRegistry::register_driver("pcspkr", "PC Speaker Soundtreiber",
                                    nullptr, nullptr, 0);
}

size_t driver_count() noexcept { return DriverRegistry::count(); }

const char *driver_name(size_t index) noexcept {
    const Driver *drv = DriverRegistry::get(index);
    return drv != nullptr ? drv->name : nullptr;
}

const char *driver_description(size_t index) noexcept {
    const Driver *drv = DriverRegistry::get(index);
    return drv != nullptr ? drv->description : nullptr;
}

int driver_state(size_t index) noexcept {
    const Driver *drv = DriverRegistry::get(index);
    return drv != nullptr ? static_cast<int>(drv->state) : 0;
}

bool driver_load(const char *name) noexcept {
    return DriverRegistry::load(name);
}

const char *driver_loaded_name(const char *fallback) noexcept {
    const Driver *drv = DriverRegistry::find(fallback);
    return drv != nullptr ? drv->name : fallback;
}

bool boot_probe_block_and_mount_fat32(const char *mount_point) {
#if !CONFIG_DRIVER_PD_BLOCK && !CONFIG_BLOCK_SRV
#if defined(CONFIG_ARCH_X86_64)
    {
        auto *ahci = kernel::block::AhciDriver::probe();
        if (ahci) {
            debug_write("[BOOT] AHCI drive found\n");
            auto *part_mem = kernel::MemPool::alloc(
                sizeof(kernel::fat32::Fat32Partition));
            if (!part_mem) {
                debug_write("[BOOT] FAT32 OOM\n");
            } else {
                auto *part = static_cast<kernel::fat32::Fat32Partition *>(
                    part_mem);
                new (part_mem) kernel::fat32::Fat32Partition(*ahci);
                if (part->mount()) {
                    debug_write("[BOOT] FAT32 partition mounted via AHCI\n");
                    kernel::gs::try_set_fat32_partition(part);
                    if (kernel::vfs::mount_fat32(mount_point) == 0) {
                        debug_write(
                            "[BOOT] FAT32 filesystem mounted at /mnt\n");
                        return true;
                    }
                    debug_write("[BOOT] mount_fat32 failed\n");
                } else {
                    debug_write("[BOOT] FAT32 partition mount failed\n");
                    part->~Fat32Partition();
                    kernel::MemPool::free(part);
                }
            }
            return false;
        }
        debug_write("[BOOT] No AHCI drive found, trying legacy ATA PIO\n");
        auto *ata = kernel::block::AtaPioDriver::probe_first_drive();
        if (ata) {
            debug_write("[BOOT] ATA drive found\n");
            auto *part_mem = kernel::MemPool::alloc(
                sizeof(kernel::fat32::Fat32Partition));
            if (!part_mem) {
                debug_write("[BOOT] FAT32 OOM\n");
            } else {
                auto *part = static_cast<kernel::fat32::Fat32Partition *>(
                    part_mem);
                new (part_mem) kernel::fat32::Fat32Partition(*ata);
                if (part->mount()) {
                    debug_write("[BOOT] FAT32 partition mounted via PIO\n");
                    kernel::gs::try_set_fat32_partition(part);
                    if (kernel::vfs::mount_fat32(mount_point) == 0) {
                        debug_write(
                            "[BOOT] FAT32 filesystem mounted at /mnt\n");
                        return true;
                    }
                    debug_write("[BOOT] mount_fat32 failed\n");
                } else {
                    debug_write("[BOOT] FAT32 partition mount failed\n");
                    part->~Fat32Partition();
                    kernel::MemPool::free(part);
                }
            }
            return false;
        }
        debug_write("[BOOT] No ATA drive found\n");
    }
#endif
    {
        auto *vblk = kernel::block::VirtioBlkDriver::probe();
        if (vblk) {
            debug_write("[BOOT] Virtio-blk drive found\n");
            auto *part_mem = kernel::MemPool::alloc(
                sizeof(kernel::fat32::Fat32Partition));
            if (!part_mem) {
                debug_write("[BOOT] FAT32 OOM\n");
            } else {
                auto *part = static_cast<kernel::fat32::Fat32Partition *>(
                    part_mem);
                new (part_mem) kernel::fat32::Fat32Partition(*vblk);
                if (part->mount()) {
                    debug_write(
                        "[BOOT] FAT32 partition mounted via virtio-blk\n");
                    if (!kernel::gs::get_fat32_partition()) {
                        kernel::gs::try_set_fat32_partition(part);
                        if (kernel::vfs::mount_fat32(mount_point) == 0) {
                            debug_write(
                                "[BOOT] FAT32 filesystem mounted at /mnt\n");
                            return true;
                        }
                        debug_write("[BOOT] mount_fat32 failed\n");
                    }
                } else {
                    debug_write("[BOOT] FAT32 partition mount failed\n");
                    part->~Fat32Partition();
                    kernel::MemPool::free(part);
                }
            }
        } else {
            debug_write("[BOOT] No virtio-blk device found\n");
        }
    }
#else
    (void)mount_point;
#endif
    return false;
}

} // namespace driver_client
} // namespace kernel
