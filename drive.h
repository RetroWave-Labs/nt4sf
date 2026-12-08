/*
 * SPDX-FileCopyrightText: 2026 Gianluigi Tiesi <sherpya@gmail.com>
 * SPDX-License-Identifier: MIT
 */

#ifndef NT4SF_DRIVE_H
#define NT4SF_DRIVE_H
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
/* Names are returned as counted UTF-16 strings. */
struct SfShare {
    uint32_t root;
    uint16_t name[257], nameBytes;
    char preferred, letter;
    uint8_t writable;
};
/* NT-facing metadata, timestamps in 100 ns units since 1601. */
struct SfInfo {
    int64_t size, allocation, birth, access, write, change;
    uint32_t attributes, inodeDevice;
    uint64_t inode;
};
struct SfEntry {
    struct SfInfo info;
    unsigned nameBytes;
    uint16_t name[255];
};
struct SfVolume {
    int64_t units, freeUnits;
    uint32_t sector, sectorsPerUnit, serial;
};
enum SfAccess {
    SF_DATA_READ = 1,
    SF_WRITE = 2,
    SF_APPEND_ONLY = 4,
    SF_DIRECTORY = 8,
    SF_READ_ATTR = 16,
    SF_WRITE_ATTR = 32,
    SF_DENY_READ = 64,
    SF_DENY_WRITE = 128
};
/* NT create dispositions and IoStatus.Information use the NT numeric values. */
long sfConnect(struct SfShare **shares, unsigned *count);
void sfUnmap(struct SfShare *share);
void sfDisconnect(struct SfShare *shares, unsigned count);
long sfLookup(const struct SfShare *share, const uint16_t *path, unsigned bytes, struct SfInfo *info);
long sfOpenPath(const struct SfShare *share, const uint16_t *path, unsigned bytes, unsigned access,
                unsigned disposition, unsigned attributes, uint64_t *handle, struct SfInfo *info, unsigned *action);
long sfGetInfo(const struct SfShare *share, uint64_t handle, struct SfInfo *info);
long sfSetBasic(const struct SfShare *share, uint64_t handle, const struct SfInfo *info);
long sfSetSize(const struct SfShare *share, uint64_t handle, int64_t size);
long sfWriteAt(const struct SfShare *share, uint64_t handle, uint64_t *offset, const void *data, unsigned size,
               unsigned *used, int append);
long sfFlush(const struct SfShare *share, uint64_t handle);
long sfRename(const struct SfShare *share, const uint16_t *from, unsigned fromBytes, const uint16_t *to,
              unsigned toBytes, int directory, int replace);
long sfRemove(const struct SfShare *share, const uint16_t *path, unsigned bytes, int directory);
void sfClosePath(const struct SfShare *share, uint64_t handle);
long sfReadAt(const struct SfShare *share, uint64_t handle, uint64_t offset, void *target, unsigned size,
              unsigned *used);
long sfNextEntry(const struct SfShare *share, uint64_t handle, const uint16_t *pattern, unsigned bytes, int restart,
                 struct SfEntry *entry);
long sfVolumeInfo(const struct SfShare *share, uint64_t handle, struct SfVolume *volume);
#ifdef __cplusplus
}
#endif
#endif
