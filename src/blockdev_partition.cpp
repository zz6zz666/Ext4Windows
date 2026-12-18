// Ext4Windows — Mount ext4 partitions as Windows drive letters
// Copyright (C) 2026 Mateus Cruz
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation; either version 2 of the License, or
// (at your option) any later version.
//
// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
// GNU General Public License for more details.
//
// You should have received a copy of the GNU General Public License along
// with this program; if not, see <https://www.gnu.org/licenses/>.

#include "blockdev_partition.hpp"
#include "debug_log.hpp"

#include <windows.h>
#include <winioctl.h>
#include <cstdio>
#include <cstring>

extern "C" {
#include <ext4_errno.h>
}

static constexpr uint32_t DEFAULT_BLOCK_SIZE = 512;
// Large-sector (4Kn) disks expose 4096-byte logical sectors. The raw
// partition handle must be accessed in multiples of its real sector size;
// lwext4's physical block size is updated from the handle in part_open().
static constexpr uint32_t MAX_BLOCK_SIZE = 4096;

// Internal data for a partition-backed block device.
// Uses Windows HANDLE (CreateFile/ReadFile/WriteFile) for raw disk I/O.
struct partition_blockdev_data {
    HANDLE handle;
    bool read_only;
    bool retain_handle_between_mounts;
    wchar_t path[256];
    uint8_t block_buf[MAX_BLOCK_SIZE];
    ext4_blockdev_iface iface;
    ext4_blockdev bdev;
};

// Helper: get partition size from an open handle
static bool get_partition_size(HANDLE h, LARGE_INTEGER* out_size)
{
    if (GetFileSizeEx(h, out_size))
        return true;

    // For raw devices, GetFileSizeEx may not work.
    // Try IOCTL_DISK_GET_LENGTH_INFO instead.
    GET_LENGTH_INFORMATION len_info = {};
    DWORD returned = 0;
    if (DeviceIoControl(h, IOCTL_DISK_GET_LENGTH_INFO,
            nullptr, 0, &len_info, sizeof(len_info), &returned, nullptr)) {
        out_size->QuadPart = len_info.Length.QuadPart;
        return true;
    }

    return false;
}

// Query the logical sector size exposed by the underlying disk. 512-byte
// disks are common, while 4Kn disks require 4096-byte aligned transfers for
// FILE_FLAG_NO_BUFFERING handles.
static uint32_t query_logical_sector_size(HANDLE h)
{
    STORAGE_PROPERTY_QUERY query = {};
    query.PropertyId = StorageAccessAlignmentProperty;
    query.QueryType = PropertyStandardQuery;

    STORAGE_ACCESS_ALIGNMENT_DESCRIPTOR alignment = {};
    DWORD bytes_returned = 0;
    if (DeviceIoControl(h, IOCTL_STORAGE_QUERY_PROPERTY,
            &query, sizeof(query), &alignment, sizeof(alignment),
            &bytes_returned, nullptr) &&
        bytes_returned >= sizeof(alignment)) {
        DWORD sector = alignment.BytesPerLogicalSector;
        if (sector >= DEFAULT_BLOCK_SIZE && sector <= MAX_BLOCK_SIZE &&
            (sector & (sector - 1)) == 0) {
            return static_cast<uint32_t>(sector);
        }
    }

    DISK_GEOMETRY_EX geometry = {};
    bytes_returned = 0;
    if (DeviceIoControl(h, IOCTL_DISK_GET_DRIVE_GEOMETRY_EX,
            nullptr, 0, &geometry, sizeof(geometry),
            &bytes_returned, nullptr)) {
        DWORD sector = geometry.Geometry.BytesPerSector;
        if (sector >= DEFAULT_BLOCK_SIZE && sector <= MAX_BLOCK_SIZE &&
            (sector & (sector - 1)) == 0) {
            return static_cast<uint32_t>(sector);
        }
    }

    dbg("query_logical_sector_size: falling back to %u (err=%lu)",
        DEFAULT_BLOCK_SIZE, GetLastError());
    return DEFAULT_BLOCK_SIZE;
}

static int part_open(struct ext4_blockdev* bdev)
{
    auto* data = static_cast<partition_blockdev_data*>(bdev->bdif->p_user);

    // If handle is already open (from create_partition_blockdev_from_handle),
    // just get the size and return.
    if (data->handle != INVALID_HANDLE_VALUE) {
        dbg("part_open: using pre-opened handle");
    } else {
        DWORD access = data->read_only ? GENERIC_READ : (GENERIC_READ | GENERIC_WRITE);

        data->handle = CreateFileW(data->path, access,
            FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
            OPEN_EXISTING, FILE_FLAG_NO_BUFFERING, nullptr);

        if (data->handle == INVALID_HANDLE_VALUE) {
            dbg("part_open: CreateFileW failed for '%ls' (err=%lu)",
                data->path, GetLastError());
            return EIO;
        }
    }

    // Get partition size
    LARGE_INTEGER size;
    if (!get_partition_size(data->handle, &size)) {
        dbg("part_open: cannot get size (err=%lu)", GetLastError());
        CloseHandle(data->handle);
        data->handle = INVALID_HANDLE_VALUE;
        return EIO;
    }

    // lwext4 uses ph_bsize for all physical I/O and asserts that the ext4
    // logical block size is a multiple of it. Set the real sector size before
    // ext4_fs_init() reads the superblock through this block device.
    uint32_t sector_size = query_logical_sector_size(data->handle);
    uint64_t total_size = size.QuadPart > 0
        ? static_cast<uint64_t>(size.QuadPart) : 0;
    uint64_t block_count = total_size / sector_size;
    if (block_count == 0) {
        dbg("part_open: partition too small (size=%llu sector=%u)",
            total_size, sector_size);
        CloseHandle(data->handle);
        data->handle = INVALID_HANDLE_VALUE;
        return EIO;
    }

    bdev->bdif->ph_bsize = sector_size;
    bdev->bdif->ph_bcnt = block_count;
    bdev->part_offset = 0;
    bdev->part_size = block_count * sector_size;

    dbg("part_open: size=%llu sector=%u blocks=%llu",
        bdev->part_size, sector_size, bdev->bdif->ph_bcnt);

    return EOK;
}

static int part_bread(struct ext4_blockdev* bdev, void* buf, uint64_t blk_id,
                       uint32_t blk_cnt)
{
    auto* data = static_cast<partition_blockdev_data*>(bdev->bdif->p_user);
    uint32_t sector_size = bdev->bdif->ph_bsize;

    if (blk_cnt == 0)
        return EOK;

    // Guard against integer overflow: blk_cnt * sector_size
    if (sector_size == 0 || blk_cnt > 0xFFFFFFFFULL / sector_size)
        return ENOMEM;

    if (blk_id > static_cast<uint64_t>(INT64_MAX) / sector_size)
        return EIO;

    LARGE_INTEGER offset;
    offset.QuadPart = static_cast<int64_t>(blk_id * sector_size);

    if (!SetFilePointerEx(data->handle, offset, nullptr, FILE_BEGIN)) {
        dbg("part_bread: SetFilePointerEx failed blk=%llu err=%lu",
            blk_id, GetLastError());
        return EIO;
    }

    DWORD bytes_to_read = static_cast<DWORD>(blk_cnt * sector_size);
    DWORD bytes_read = 0;

    // FILE_FLAG_NO_BUFFERING requires the read buffer to be aligned to the
    // disk sector size. lwext4 may pass unaligned buffers, so we use an
    // aligned intermediate buffer and copy the data.
    void* aligned_buf = _aligned_malloc(bytes_to_read, sector_size);
    if (!aligned_buf)
        return ENOMEM;

    if (!ReadFile(data->handle, aligned_buf, bytes_to_read, &bytes_read, nullptr)) {
        dbg("part_bread: ReadFile failed blk=%llu cnt=%u sector=%u err=%lu",
            blk_id, blk_cnt, sector_size, GetLastError());
        _aligned_free(aligned_buf);
        return EIO;
    }

    if (bytes_read != bytes_to_read) {
        dbg("part_bread: short read blk=%llu expected=%lu got=%lu",
            blk_id, bytes_to_read, bytes_read);
        _aligned_free(aligned_buf);
        return EIO;
    }

    memcpy(buf, aligned_buf, bytes_to_read);
    _aligned_free(aligned_buf);

    return EOK;
}

static int part_bwrite(struct ext4_blockdev* bdev, const void* buf,
                        uint64_t blk_id, uint32_t blk_cnt)
{
    auto* data = static_cast<partition_blockdev_data*>(bdev->bdif->p_user);
    uint32_t sector_size = bdev->bdif->ph_bsize;

    if (data->read_only)
        return EPERM;

    if (blk_cnt == 0)
        return EOK;

    // Guard against integer overflow: blk_cnt * sector_size
    if (sector_size == 0 || blk_cnt > 0xFFFFFFFFULL / sector_size)
        return ENOMEM;

    if (blk_id > static_cast<uint64_t>(INT64_MAX) / sector_size)
        return EIO;

    LARGE_INTEGER offset;
    offset.QuadPart = static_cast<int64_t>(blk_id * sector_size);

    if (!SetFilePointerEx(data->handle, offset, nullptr, FILE_BEGIN))
        return EIO;

    DWORD bytes_to_write = static_cast<DWORD>(blk_cnt * sector_size);
    DWORD bytes_written = 0;

    // Use aligned buffer for FILE_FLAG_NO_BUFFERING compatibility
    void* aligned_buf = _aligned_malloc(bytes_to_write, sector_size);
    if (!aligned_buf)
        return ENOMEM;

    memcpy(aligned_buf, buf, bytes_to_write);

    if (!WriteFile(data->handle, aligned_buf, bytes_to_write, &bytes_written, nullptr)) {
        dbg("part_bwrite: WriteFile failed blk=%llu cnt=%u sector=%u err=%lu",
            blk_id, blk_cnt, sector_size, GetLastError());
        _aligned_free(aligned_buf);
        return EIO;
    }

    _aligned_free(aligned_buf);

    if (bytes_written != bytes_to_write)
        return EIO;

    return EOK;
}

static int part_close(struct ext4_blockdev* bdev)
{
    auto* data = static_cast<partition_blockdev_data*>(bdev->bdif->p_user);

    // A handle duplicated from the elevated helper cannot be reopened by
    // pathname in this non-elevated process. Keep it alive across the logical
    // read-only safety probe and the following read-write mount. The owning
    // block-device object closes it in destroy_partition_blockdev().
    if (data->retain_handle_between_mounts) {
        dbg("part_close: retaining inherited handle for remount");
        return EOK;
    }

    if (data->handle != INVALID_HANDLE_VALUE) {
        CloseHandle(data->handle);
        data->handle = INVALID_HANDLE_VALUE;
    }
    return EOK;
}

struct ext4_blockdev* create_partition_blockdev(const wchar_t* device_path,
                                                bool read_only)
{
    auto* data = new partition_blockdev_data{};

    wcsncpy(data->path, device_path, 255);
    data->path[255] = L'\0';
    data->handle = INVALID_HANDLE_VALUE;
    data->read_only = read_only;
    data->retain_handle_between_mounts = false;

    // Set up the interface
    std::memset(&data->iface, 0, sizeof(data->iface));
    data->iface.open = part_open;
    data->iface.bread = part_bread;
    data->iface.bwrite = part_bwrite;
    data->iface.close = part_close;
    data->iface.ph_bsize = DEFAULT_BLOCK_SIZE;
    data->iface.ph_bcnt = 0; // Set during open
    data->iface.ph_bbuf = data->block_buf;
    data->iface.p_user = data;

    // Set up the block device
    std::memset(&data->bdev, 0, sizeof(data->bdev));
    data->bdev.bdif = &data->iface;
    data->bdev.part_offset = 0;
    data->bdev.part_size = 0; // Set during open

    return &data->bdev;
}

struct ext4_blockdev* create_partition_blockdev_from_handle(void* handle,
                                                            bool read_only)
{
    auto* data = new partition_blockdev_data{};

    wcsncpy(data->path, L"(inherited handle)", 255);
    data->path[255] = L'\0';
    data->handle = static_cast<HANDLE>(handle);
    data->read_only = read_only;
    data->retain_handle_between_mounts = true;

    // Set up the interface
    std::memset(&data->iface, 0, sizeof(data->iface));
    data->iface.open = part_open;
    data->iface.bread = part_bread;
    data->iface.bwrite = part_bwrite;
    data->iface.close = part_close;
    data->iface.ph_bsize = DEFAULT_BLOCK_SIZE;
    data->iface.ph_bcnt = 0;
    data->iface.ph_bbuf = data->block_buf;
    data->iface.p_user = data;

    // Set up the block device
    std::memset(&data->bdev, 0, sizeof(data->bdev));
    data->bdev.bdif = &data->iface;
    data->bdev.part_offset = 0;
    data->bdev.part_size = 0;

    return &data->bdev;
}

void destroy_partition_blockdev(struct ext4_blockdev* bdev)
{
    if (!bdev) return;

    auto* data = reinterpret_cast<partition_blockdev_data*>(
        reinterpret_cast<char*>(bdev) - offsetof(partition_blockdev_data, bdev));

    if (data->handle != INVALID_HANDLE_VALUE)
        CloseHandle(data->handle);

    delete data;
}
