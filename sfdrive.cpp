/*
 * SPDX-FileCopyrightText: 2006-2026 Oracle and/or its affiliates.
 * SPDX-FileCopyrightText: 2026 Gianluigi Tiesi <sherpya@gmail.com>
 * SPDX-License-Identifier: MIT
 */

/* The single filesystem worker owns the HGCM session, its handles and the scratch buffers. */
#include <VBox/VBoxGuestLibSharedFolders.h>
#include <iprt/err.h>
#include <iprt/time.h>
typedef long NTSTATUS; /* MinGW ntstatus.h requires the NT scalar declaration. */
#include <ntstatus.h>
#include "drive.h"
#include "probe.h"

static VBGLSFCLIENT client;
static SHFLCREATEPARMS createParams;
static SHFLVOLINFO volumeInfo;
static union {
    SHFLDIRINFO dir;
    unsigned char bytes[4096];
} listing;

static long ntStatus(int rc)
{
    switch (rc) {
        case VINF_SUCCESS:
            return STATUS_SUCCESS;
        case VERR_NO_MORE_FILES:
            return STATUS_NO_MORE_FILES;
        case VERR_PATH_NOT_FOUND:
            return STATUS_OBJECT_PATH_NOT_FOUND;
        case VERR_FILE_NOT_FOUND:
            return STATUS_OBJECT_NAME_NOT_FOUND;
        case VERR_NOT_A_DIRECTORY:
            return STATUS_NOT_A_DIRECTORY;
        case VERR_IS_A_DIRECTORY:
            return STATUS_FILE_IS_A_DIRECTORY;
        case VERR_ALREADY_EXISTS:
            return STATUS_OBJECT_NAME_COLLISION;
        case VERR_DIR_NOT_EMPTY:
            return STATUS_DIRECTORY_NOT_EMPTY;
        case VERR_DISK_FULL:
            return STATUS_DISK_FULL;
        case VERR_FILENAME_TOO_LONG:
            return STATUS_NAME_TOO_LONG;
        case VERR_NOT_SUPPORTED:
            return STATUS_NOT_SUPPORTED;
        case VERR_ACCESS_DENIED:
            return STATUS_ACCESS_DENIED;
        case VERR_SHARING_VIOLATION:
            return STATUS_SHARING_VIOLATION;
        case VERR_INVALID_NAME:
            return STATUS_OBJECT_NAME_INVALID;
        case VERR_NO_MEMORY:
            return STATUS_INSUFFICIENT_RESOURCES;
        case VERR_WRITE_PROTECT:
            return STATUS_MEDIA_WRITE_PROTECTED;
        default:
            return STATUS_UNEXPECTED_IO_ERROR;
    }
}

static SHFLSTRING *makeString(const uint16_t *text, unsigned bytes)
{
    if ((bytes & 1) || bytes > 65532)
        return NULL;
    SHFLSTRING *name = static_cast<SHFLSTRING *>(nt4sfAlloc(SHFLSTRING_HEADER_SIZE + bytes + 2));
    if (name) {
        name->u16Size = bytes + 2;
        name->u16Length = bytes;
        if (bytes)
            __builtin_memcpy(name->String.utf16, text, bytes);
        name->String.utf16[bytes / 2] = 0;
    }
    return name;
}

/* HGCM may wait while a kernel stack is swapped out. Use resident buffers
   for the host's results. Discovery runs once, before the worker starts. */
static SHFLMAPPING mappings[SHFL_MAX_MAPPINGS];
static uint16_t nameBuffer[SHFLSTRING_HEADER_SIZE / 2 + SHFL_MAX_LEN + 1];
static uint16_t mountBuffer[SHFLSTRING_HEADER_SIZE / 2 + 4097];
static_assert(sizeof(SfShare::name) == (SHFL_MAX_LEN + 1) * sizeof(uint16_t), "share name capacity");

static bool validText(const SHFLSTRING *text, unsigned capacity)
{
    if (!ShflStringIsValidOut(text, capacity) || (text->u16Length & 1) ||
        text->u16Length + sizeof(uint16_t) > text->u16Size)
        return false;
    unsigned chars = text->u16Length / 2;
    for (unsigned i = 0; i < chars; ++i) {
        uint16_t c = text->String.utf16[i];
        if (!c || (c >= 0xdc00 && c <= 0xdfff))
            return false;
        if (c >= 0xd800 && c <= 0xdbff) {
            if (++i == chars || text->String.utf16[i] < 0xdc00 || text->String.utf16[i] > 0xdfff)
                return false;
        }
    }
    return text->String.utf16[chars] == 0;
}

static int queryShare(SHFLROOT root, uint32_t *version, SfShare *share)
{
    PSHFLSTRING name = ShflStringInitBuffer(nameBuffer, sizeof(nameBuffer));
    PSHFLSTRING mount = ShflStringInitBuffer(mountBuffer, sizeof(mountBuffer));
    VBoxSFQueryMapInfo req = {};
    VBGL_HGCM_HDR_INIT(&req.callInfo, client.idClient, SHFL_FN_QUERY_MAP_INFO, SHFL_CPARMS_QUERY_MAP_INFO);
    req.root.SetUInt32(root);
    req.name.SetPtr(name, sizeof(nameBuffer));
    req.mountPoint.SetPtr(mount, sizeof(mountBuffer));
    req.flags.SetUInt64(SHFL_MIQF_DRIVE_LETTER);
    req.rootIdVersion.SetUInt32(0);
    int rc = VbglR0HGCMCall(client.handle, &req.callInfo, sizeof(req));
    /* A root from the enumeration may have disappeared in the meantime. */
    if (rc == VERR_INVALID_PARAMETER)
        return VERR_FILE_NOT_FOUND;
    if (rc != VINF_SUCCESS)
        return RT_FAILURE(rc) ? rc : VERR_INVALID_PARAMETER;
    if (!(req.flags.u.value64 & SHFL_MIF_AUTO_MOUNT))
        return VERR_FILE_NOT_FOUND;
    if (!validText(name, sizeof(nameBuffer)) || !name->u16Length || !validText(mount, sizeof(mountBuffer)))
        return VERR_INVALID_PARAMETER;
    *version = req.rootIdVersion.u.value32;
    share->root = root;
    share->nameBytes = name->u16Length;
    __builtin_memcpy(share->name, name->String.utf16, name->u16Length + 2U);
    share->writable = !!(req.flags.u.value64 & SHFL_MIF_WRITABLE);
    share->preferred = share->letter = 0;
    if (mount->u16Length >= 4 && mount->String.utf16[1] == ':') {
        uint16_t letter = mount->String.utf16[0];
        if (letter >= 'a' && letter <= 'z')
            letter -= 'a' - 'A';
        if (letter >= 'A' && letter <= 'Z')
            share->preferred = (char)letter;
    }
    return VINF_SUCCESS;
}

extern "C" void sfUnmap(SfShare *share)
{
    if (share->root != SHFL_ROOT_NIL) {
        VBGLSFMAP map = {share->root};
        VbglR0SfUnmapFolder(&client, &map);
        share->root = SHFL_ROOT_NIL;
    }
}

extern "C" void sfDisconnect(SfShare *shares, unsigned count)
{
    while (count)
        sfUnmap(&shares[--count]);
    VbglR0SfDisconnect(&client);
    if (shares)
        nt4sfFree(shares);
}

extern "C" long sfConnect(SfShare **shares, unsigned *count)
{
    *shares = NULL;
    *count = 0;
    int rc = VbglR0SfConnect(&client);
    if (RT_FAILURE(rc))
        return ntStatus(rc);

    VBoxSFQueryMappings req = {};
    VBGL_HGCM_HDR_INIT(&req.callInfo, client.idClient, SHFL_FN_QUERY_MAPPINGS, SHFL_CPARMS_QUERY_MAPPINGS);
    req.flags.SetUInt32(SHFL_MF_AUTOMOUNT | SHFL_MF_UCS2);
    req.numberOfMappings.SetUInt32(RT_ELEMENTS(mappings));
    req.mappings.SetPtr(mappings, sizeof(mappings));
    rc = VbglR0HGCMCall(client.handle, &req.callInfo, sizeof(req));
    unsigned offered = req.numberOfMappings.u.value32;
    if (RT_SUCCESS(rc) && (rc != VINF_SUCCESS || offered > RT_ELEMENTS(mappings)))
        rc = VERR_INVALID_PARAMETER;
    SfShare *list = NULL;
    unsigned used = 0;
    if (RT_SUCCESS(rc) && offered) {
        list = static_cast<SfShare *>(nt4sfAlloc(offered * sizeof(*list)));
        if (!list)
            rc = VERR_NO_MEMORY;
    }
    for (unsigned i = 0; RT_SUCCESS(rc) && i < offered; ++i) {
        if (mappings[i].u32Status != SHFL_MS_NEW || mappings[i].root == SHFL_ROOT_NIL)
            continue;
        SHFLROOT root = mappings[i].root;
        bool duplicate = false;
        for (unsigned j = 0; j < used; ++j)
            if (list[j].root == root)
                duplicate = true;
        if (duplicate)
            continue;
        uint32_t version, current;
        rc = queryShare(root, &version, &list[used]);
        if (rc == VERR_FILE_NOT_FOUND) {
            rc = VINF_SUCCESS;
            continue;
        }
        if (RT_FAILURE(rc))
            break;
        VBGLSFMAP map;
        PSHFLSTRING name = reinterpret_cast<SHFLSTRING *>(nameBuffer);
        name->u16Size = name->u16Length + sizeof(uint16_t);
        rc = VbglR0SfMapFolder(&client, name, &map);
        if (rc == VERR_FILE_NOT_FOUND) {
            rc = VINF_SUCCESS;
            continue;
        }
        if (RT_FAILURE(rc))
            break;
        /* A host can remove a mapping and reuse its root during discovery. */
        rc = queryShare(map.root, &current, &list[used]);
        if (RT_FAILURE(rc) || map.root != root || current != version) {
            VbglR0SfUnmapFolder(&client, &map);
            if (rc == VERR_FILE_NOT_FOUND)
                rc = VINF_SUCCESS;
            continue;
        }
        ++used;
    }
    if (RT_FAILURE(rc)) {
        sfDisconnect(list, used);
        return ntStatus(rc);
    }
    *shares = list;
    *count = used;
    return STATUS_SUCCESS;
}

static void copyInfo(const SfShare *share, SfInfo &out, const SHFLFSOBJINFO &in)
{
    out.inode = in.Attr.enmAdditional == SHFLFSOBJATTRADD_UNIX ? in.Attr.u.Unix.INodeId : 0;
    out.inodeDevice = out.inode ? in.Attr.u.Unix.INodeIdDevice : 0;
    out.size = in.cbObject;
    out.allocation = in.cbAllocated;
    out.birth = RTTimeSpecGetNtTime(&in.BirthTime);
    out.write = RTTimeSpecGetNtTime(&in.ModificationTime);
    out.change = RTTimeSpecGetNtTime(&in.ChangeTime);
    out.access = RTTimeSpecGetNtTime(&in.AccessTime);
    out.attributes = (in.Attr.fMode >> RTFS_DOS_SHIFT) & 0x37;
    if (!share->writable)
        out.attributes |= 1;
    if (RTFS_IS_DIRECTORY(in.Attr.fMode))
        out.attributes |= 0x10;
    if (!out.attributes)
        out.attributes = 0x80;
}

static long create(const SfShare *share, const uint16_t *path, unsigned bytes, uint32_t flags, unsigned attributes)
{
    SHFLSTRING *name = makeString(path, bytes);
    if (!name)
        return STATUS_INSUFFICIENT_RESOURCES;
    createParams = {};
    createParams.Handle = SHFL_HANDLE_NIL;
    createParams.CreateFlags = flags;
    createParams.Info.Attr.fMode = (attributes & 0xb7) << RTFS_DOS_SHIFT;
    VBoxSFCreate req = {};
    VBGL_HGCM_HDR_INIT(&req.callInfo, client.idClient, SHFL_FN_CREATE, SHFL_CPARMS_CREATE);
    req.root.SetUInt32(share->root);
    req.path.SetPtr(name, ShflStringSizeOfBuffer(name));
    req.parms.SetPtr(&createParams, sizeof(createParams));
    int rc = VbglR0HGCMCall(client.handle, &req.callInfo, sizeof(req));
    nt4sfFree(name);
    if (RT_FAILURE(rc))
        return ntStatus(rc);
    if (createParams.Result == SHFL_PATH_NOT_FOUND)
        return STATUS_OBJECT_PATH_NOT_FOUND;
    if (createParams.Result == SHFL_FILE_NOT_FOUND)
        return STATUS_OBJECT_NAME_NOT_FOUND;
    return STATUS_SUCCESS;
}

extern "C" long sfLookup(const SfShare *share, const uint16_t *path, unsigned bytes, SfInfo *info)
{
    long status = create(share, path, bytes, SHFL_CF_LOOKUP, 0);
    if (status >= 0)
        copyInfo(share, *info, createParams.Info);
    return status;
}

extern "C" long sfOpenPath(const SfShare *share, const uint16_t *path, unsigned bytes, unsigned access,
                           unsigned disposition, unsigned attributes, uint64_t *handle, SfInfo *info, unsigned *action)
{
    static const uint32_t modes[] = {SHFL_CF_ACT_REPLACE_IF_EXISTS | SHFL_CF_ACT_CREATE_IF_NEW,
                                     SHFL_CF_ACT_OPEN_IF_EXISTS | SHFL_CF_ACT_FAIL_IF_NEW,
                                     SHFL_CF_ACT_FAIL_IF_EXISTS | SHFL_CF_ACT_CREATE_IF_NEW,
                                     SHFL_CF_ACT_OPEN_IF_EXISTS | SHFL_CF_ACT_CREATE_IF_NEW,
                                     SHFL_CF_ACT_OVERWRITE_IF_EXISTS | SHFL_CF_ACT_FAIL_IF_NEW,
                                     SHFL_CF_ACT_OVERWRITE_IF_EXISTS | SHFL_CF_ACT_CREATE_IF_NEW};
    if (disposition >= RT_ELEMENTS(modes))
        return STATUS_INVALID_PARAMETER;
    uint32_t flags = modes[disposition];
    if (access & SF_DATA_READ)
        flags |= SHFL_CF_ACCESS_READ;
    if (access & SF_WRITE)
        flags |= SHFL_CF_ACCESS_WRITE;
    if (access & SF_APPEND_ONLY)
        flags |= SHFL_CF_ACCESS_WRITE | SHFL_CF_ACCESS_APPEND;
    if (access & SF_DIRECTORY)
        flags |= SHFL_CF_DIRECTORY;
    if (access & SF_READ_ATTR)
        flags |= SHFL_CF_ACCESS_ATTR_READ;
    if (access & SF_WRITE_ATTR)
        flags |= SHFL_CF_ACCESS_ATTR_WRITE;
    if (access & SF_DENY_WRITE)
        flags |= SHFL_CF_ACCESS_DENYWRITE;
    if (access & SF_DENY_READ)
        flags |= SHFL_CF_ACCESS_DENYREAD;
    long status = create(share, path, bytes, flags, attributes);
    if (status < 0)
        return status;
    if (createParams.Handle == SHFL_HANDLE_NIL)
        return createParams.Result == SHFL_FILE_EXISTS ? STATUS_OBJECT_NAME_COLLISION : STATUS_UNEXPECTED_IO_ERROR;
    *handle = createParams.Handle;
    *action = createParams.Result == SHFL_FILE_CREATED    ? 2
              : createParams.Result == SHFL_FILE_REPLACED ? (disposition == 0 ? 0 : 3)
                                                          : 1;
    copyInfo(share, *info, createParams.Info);
    return STATUS_SUCCESS;
}

extern "C" void sfClosePath(const SfShare *share, uint64_t handle)
{
    VBoxSFClose req = {};
    VBGL_HGCM_HDR_INIT(&req.callInfo, client.idClient, SHFL_FN_CLOSE, SHFL_CPARMS_CLOSE);
    req.root.SetUInt32(share->root);
    req.handle.SetUInt64(handle);
    VbglR0HGCMCall(client.handle, &req.callInfo, sizeof(req));
}

extern "C" long sfReadAt(const SfShare *share, uint64_t handle, uint64_t offset, void *target, unsigned size,
                         unsigned *used)
{
    VBoxSFRead req = {};
    VBGL_HGCM_HDR_INIT(&req.callInfo, client.idClient, SHFL_FN_READ, SHFL_CPARMS_READ);
    req.root.SetUInt32(share->root);
    req.handle.SetUInt64(handle);
    req.offset.SetUInt64(offset);
    req.cb.SetUInt32(size);
    req.buffer.SetPtr(target, size);
    req.buffer.type = VMMDevHGCMParmType_LinAddr_Out;
    int rc = VbglR0HGCMCall(client.handle, &req.callInfo, sizeof(req));
    if (RT_FAILURE(rc))
        return ntStatus(rc);
    if (req.cb.u.value32 > size)
        return STATUS_DATA_ERROR;
    *used = req.cb.u.value32;
    return STATUS_SUCCESS;
}

extern "C" long sfNextEntry(const SfShare *share, uint64_t handle, const uint16_t *pattern, unsigned bytes, int restart,
                            SfEntry *entry)
{
    SHFLSTRING *filter = pattern ? makeString(pattern, bytes) : NULL;
    if (pattern && !filter)
        return STATUS_INSUFFICIENT_RESOURCES;
    uint32_t size = sizeof(listing), count = 0;
    VBGLSFMAP map = {share->root};
    int rc = VbglR0SfDirInfo(&client, &map, handle, filter, SHFL_LIST_RETURN_ONE | (restart ? SHFL_LIST_RESTART : 0), 0,
                             &size, &listing.dir, &count);
    if (filter)
        nt4sfFree(filter);
    if (rc != VINF_SUCCESS)
        return ntStatus(rc);
    const unsigned header = RT_OFFSETOF(SHFLDIRINFO, name.String);
    const SHFLSTRING &name = listing.dir.name;
    if (count != 1 || size < header || size > sizeof(listing) || name.u16Size > size - header || !name.u16Length ||
        (name.u16Length & 1) || name.u16Length > sizeof(entry->name) || name.u16Length + 2U != name.u16Size ||
        name.String.utf16[name.u16Length / 2] != 0)
        return STATUS_DATA_ERROR;
    for (unsigned i = 0; i < name.u16Length / 2U; ++i)
        if (!name.String.utf16[i] || name.String.utf16[i] == '\\' || name.String.utf16[i] == '/')
            return STATUS_DATA_ERROR;
    copyInfo(share, entry->info, listing.dir.Info);
    entry->nameBytes = name.u16Length;
    __builtin_memcpy(entry->name, name.String.utf16, name.u16Length);
    return STATUS_SUCCESS;
}

extern "C" long sfVolumeInfo(const SfShare *share, uint64_t handle, SfVolume *out)
{
    VBoxSFInformation req = {};
    VBGL_HGCM_HDR_INIT(&req.callInfo, client.idClient, SHFL_FN_INFORMATION, SHFL_CPARMS_INFORMATION);
    req.root.SetUInt32(share->root);
    req.handle.SetUInt64(handle);
    req.flags.SetUInt32(SHFL_INFO_GET | SHFL_INFO_VOLUME);
    req.cb.SetUInt32(sizeof(volumeInfo));
    req.info.SetPtr(&volumeInfo, sizeof(volumeInfo));
    int rc = VbglR0HGCMCall(client.handle, &req.callInfo, sizeof(req));
    if (RT_FAILURE(rc))
        return ntStatus(rc);
    if (req.cb.u.value32 != sizeof(volumeInfo) || !volumeInfo.ulBytesPerSector ||
        !volumeInfo.ulBytesPerAllocationUnit || volumeInfo.ulBytesPerAllocationUnit % volumeInfo.ulBytesPerSector ||
        volumeInfo.ullTotalAllocationBytes < 0 || volumeInfo.ullAvailableAllocationBytes < 0)
        return STATUS_DATA_ERROR;
    out->units = volumeInfo.ullTotalAllocationBytes / volumeInfo.ulBytesPerAllocationUnit;
    out->freeUnits = volumeInfo.ullAvailableAllocationBytes / volumeInfo.ulBytesPerAllocationUnit;
    out->sector = volumeInfo.ulBytesPerSector;
    out->sectorsPerUnit = volumeInfo.ulBytesPerAllocationUnit / volumeInfo.ulBytesPerSector;
    out->serial = volumeInfo.ulSerial;
    return STATUS_SUCCESS;
}

extern "C" long sfWriteAt(const SfShare *share, uint64_t handle, uint64_t *offset, const void *data, unsigned size,
                          unsigned *used, int append)
{
    VBoxSFWrite req = {};
    VBGL_HGCM_HDR_INIT(&req.callInfo, client.idClient, SHFL_FN_WRITE, SHFL_CPARMS_WRITE);
    req.root.SetUInt32(share->root);
    req.handle.SetUInt64(handle);
    req.offset.SetUInt64(*offset);
    req.cb.SetUInt32(size);
    req.buffer.SetPtr(const_cast<void *>(data), size);
    req.buffer.type = VMMDevHGCMParmType_LinAddr_In;
    int rc = VbglR0HGCMCall(client.handle, &req.callInfo, sizeof(req));
    if (RT_FAILURE(rc))
        return ntStatus(rc);
    uint64_t next = req.offset.u.value64;
    unsigned count = req.cb.u.value32;
    if (next > INT64_MAX || count > size)
        return STATUS_DATA_ERROR;
    if (!append) {
        /* The host returns the true end offset even when cb still holds the request size. */
        if (next < *offset || next - *offset > count)
            return STATUS_DATA_ERROR;
        count = (unsigned)(next - *offset);
    }
    *offset = next;
    *used = count;
    return count || !size ? STATUS_SUCCESS : STATUS_DISK_FULL;
}

extern "C" long sfFlush(const SfShare *share, uint64_t handle)
{
    VBGLSFMAP map = {share->root};
    return ntStatus(VbglR0SfFlush(&client, &map, handle));
}

static long objectInfo(const SfShare *share, uint64_t handle, uint32_t flags, SHFLFSOBJINFO &data)
{
    VBoxSFInformation req = {};
    VBGL_HGCM_HDR_INIT(&req.callInfo, client.idClient, SHFL_FN_INFORMATION, SHFL_CPARMS_INFORMATION);
    req.root.SetUInt32(share->root);
    req.handle.SetUInt64(handle);
    req.flags.SetUInt32(flags);
    req.cb.SetUInt32(sizeof(data));
    req.info.SetPtr(&data, sizeof(data));
    int rc = VbglR0HGCMCall(client.handle, &req.callInfo, sizeof(req));
    if (RT_FAILURE(rc))
        return ntStatus(rc);
    return req.cb.u.value32 == sizeof(data) ? STATUS_SUCCESS : STATUS_DATA_ERROR;
}

/* Kernel-stack linear HGCM parameters may be paged while the worker waits. */
static SHFLFSOBJINFO fileInfo;
extern "C" long sfGetInfo(const SfShare *share, uint64_t handle, SfInfo *info)
{
    fileInfo = {};
    long status = objectInfo(share, handle, SHFL_INFO_GET | SHFL_INFO_FILE, fileInfo);
    if (status >= 0)
        copyInfo(share, *info, fileInfo);
    return status;
}

extern "C" long sfSetSize(const SfShare *share, uint64_t handle, int64_t size)
{
    fileInfo = {};
    fileInfo.cbObject = size;
    return objectInfo(share, handle, SHFL_INFO_SET | SHFL_INFO_SIZE, fileInfo);
}

extern "C" long sfSetBasic(const SfShare *share, uint64_t handle, const SfInfo *info)
{
    /* IPRT stores signed nanoseconds. NT represents a wider time interval. */
    const int64_t first = RTTIME_NT_TIME_OFFSET_UNIX - INT64_MAX / 100;
    const int64_t last = RTTIME_NT_TIME_OFFSET_UNIX + INT64_MAX / 100;
    const int64_t times[] = {info->birth, info->access, info->write, info->change};
    for (unsigned i = 0; i < RT_ELEMENTS(times); ++i)
        if (times[i] > 0 && (times[i] < first || times[i] > last))
            return STATUS_INVALID_PARAMETER;
    fileInfo = {};
    if (info->birth > 0)
        RTTimeSpecSetNtTime(&fileInfo.BirthTime, info->birth);
    if (info->access > 0)
        RTTimeSpecSetNtTime(&fileInfo.AccessTime, info->access);
    if (info->write > 0)
        RTTimeSpecSetNtTime(&fileInfo.ModificationTime, info->write);
    if (info->change > 0)
        RTTimeSpecSetNtTime(&fileInfo.ChangeTime, info->change);
    fileInfo.Attr.fMode = (info->attributes & 0xb7) << RTFS_DOS_SHIFT;
    return objectInfo(share, handle, SHFL_INFO_SET | SHFL_INFO_FILE, fileInfo);
}

extern "C" long sfRemove(const SfShare *share, const uint16_t *path, unsigned bytes, int directory)
{
    SHFLSTRING *name = makeString(path, bytes);
    if (!name)
        return STATUS_INSUFFICIENT_RESOURCES;
    VBoxSFRemove req = {};
    VBGL_HGCM_HDR_INIT(&req.callInfo, client.idClient, SHFL_FN_REMOVE, SHFL_CPARMS_REMOVE);
    req.root.SetUInt32(share->root);
    req.path.SetPtr(name, ShflStringSizeOfBuffer(name));
    req.flags.SetUInt32(directory ? SHFL_REMOVE_DIR : SHFL_REMOVE_FILE);
    int rc = VbglR0HGCMCall(client.handle, &req.callInfo, sizeof(req));
    nt4sfFree(name);
    return ntStatus(rc);
}

extern "C" long sfRename(const SfShare *share, const uint16_t *from, unsigned fromBytes, const uint16_t *to,
                         unsigned toBytes, int directory, int replace)
{
    SHFLSTRING *src = makeString(from, fromBytes);
    if (!src)
        return STATUS_INSUFFICIENT_RESOURCES;
    SHFLSTRING *dst = makeString(to, toBytes);
    int rc = VERR_NO_MEMORY;
    if (dst) {
        VBoxSFRename req = {};
        VBGL_HGCM_HDR_INIT(&req.callInfo, client.idClient, SHFL_FN_RENAME, SHFL_CPARMS_RENAME);
        req.root.SetUInt32(share->root);
        req.src.SetPtr(src, ShflStringSizeOfBuffer(src));
        req.dest.SetPtr(dst, ShflStringSizeOfBuffer(dst));
        req.flags.SetUInt32((directory ? SHFL_RENAME_DIR : SHFL_RENAME_FILE) |
                            (replace ? SHFL_RENAME_REPLACE_IF_EXISTS : 0));
        rc = VbglR0HGCMCall(client.handle, &req.callInfo, sizeof(req));
        nt4sfFree(dst);
    }
    nt4sfFree(src);
    return ntStatus(rc);
}
