/*
 * SPDX-FileCopyrightText: 2026 Gianluigi Tiesi <sherpya@gmail.com>
 * SPDX-License-Identifier: MIT
 */

/* NT 4 network filesystem for the shared drive. */
#include <ntifs.h>
#include "drive.h"
#include "probe.h"

#define MAX_NAME_BYTES 65532U
#define WRITE_ACCESS                                                                                                   \
    (FILE_WRITE_DATA | FILE_APPEND_DATA | FILE_WRITE_EA | FILE_WRITE_ATTRIBUTES | FILE_DELETE_CHILD | DELETE |         \
     WRITE_DAC | WRITE_OWNER | GENERIC_WRITE | GENERIC_ALL)
#define IO_CHUNK 65536U

typedef struct {
    struct SfShare *share;
    LIST_ENTRY opens;
    WCHAR linkText[RTL_NUMBER_OF(L"\\DosDevices\\X:")];
    UNICODE_STRING link;
} DRIVE_VOLUME;

typedef struct {
    LIST_ENTRY link;
    DRIVE_VOLUME *volume;
    uint64_t handle;
    struct SfInfo info;
    UNICODE_STRING path, filter;
    ACCESS_MASK access;
    unsigned share, desiredShare;
    uint64_t fileId;
    UCHAR dotMask, dotsLeft;
    BOOLEAN rewindHost;
    BOOLEAN cleaned, scanStarted, hasPending, returnedEntry, deleteOnClose, removed, targetDirectory;
    struct SfEntry pending;
} OPEN_FILE;

static LIST_ENTRY requests;
static uint64_t nextFileId;
static KSPIN_LOCK queueLock;
static KSEMAPHORE wake;
static HANDLE thread;
static PKTHREAD workerThread;
static LIST_ENTRY stopRequest;
static struct SfShare *shares;
static unsigned shareCount;

/* NT 4 x86 structures accessed by the dispatch layer. */
_Static_assert(FIELD_OFFSET(DRIVER_OBJECT, MajorFunction) == 0x38, "NT x86 dispatch");
_Static_assert(FIELD_OFFSET(FILE_OBJECT, FsContext2) == 0x10, "NT x86 file context");
_Static_assert(FIELD_OFFSET(FILE_OBJECT, FileName) == 0x30, "NT x86 filename");
_Static_assert(sizeof(IO_STACK_LOCATION) == 0x24, "NT x86 IRP stack");
_Static_assert(FIELD_OFFSET(FILE_FULL_DIR_INFORMATION, FileNameLength) ==
                   FIELD_OFFSET(FILE_DIRECTORY_INFORMATION, FileNameLength),
               "directory prefix");
_Static_assert(FIELD_OFFSET(FILE_BOTH_DIR_INFORMATION, FileNameLength) ==
                   FIELD_OFFSET(FILE_DIRECTORY_INFORMATION, FileNameLength),
               "directory prefix");

static NTSTATUS combinePath(UNICODE_STRING *dest, const UNICODE_STRING *parent, const UNICODE_STRING *name)
{
    unsigned skip = 0, prefix = parent ? parent->Length : 0;
    if (name && (name->Length & 1))
        return STATUS_OBJECT_NAME_INVALID;
    if (name && name->Length && name->Buffer[0] == L'\\') {
        if (parent)
            return STATUS_OBJECT_NAME_INVALID;
        skip = 2;
    }
    unsigned tail = name ? name->Length - skip : 0;
    unsigned slash = !prefix || (tail && parent->Buffer[prefix / 2 - 1] != L'\\') ? 2 : 0;
    unsigned bytes = prefix + slash + tail;
    if (bytes > MAX_NAME_BYTES)
        return STATUS_NAME_TOO_LONG;
    WCHAR *p = nt4sfAlloc(bytes + 2);
    if (!p)
        return STATUS_INSUFFICIENT_RESOURCES;
    if (prefix)
        RtlCopyMemory(p, parent->Buffer, prefix);
    if (slash)
        p[prefix / 2] = L'\\';
    if (tail)
        RtlCopyMemory(p + (prefix + slash) / 2, name->Buffer + skip / 2, tail);
    p[bytes / 2] = 0;
    dest->Buffer = p;
    dest->Length = bytes;
    dest->MaximumLength = bytes + 2;
    return STATUS_SUCCESS;
}

/* Win32 resolves dot components before dispatch. Reject alternate streams and
   ambiguous raw NT paths before passing them to a host filesystem. */
static BOOLEAN validPath(const UNICODE_STRING *path)
{
    const WCHAR *p = path->Buffer;
    unsigned length = path->Length / 2, first = 1;
    for (unsigned i = 1; i <= length; ++i) {
        if (i == length || p[i] == L'\\') {
            unsigned count = i - first;
            if ((!count && i != length) || count > 255 || (count == 1 && p[first] == '.') ||
                (count == 2 && p[first] == '.' && p[first + 1] == '.'))
                return FALSE;
            first = i + 1;
        } else if (p[i] < 32 || p[i] == '/' || p[i] == ':' || p[i] == '*' || p[i] == '?' || p[i] == '"' ||
                   p[i] == '<' || p[i] == '>' || p[i] == '|')
            return FALSE;
    }
    return TRUE;
}

static UNICODE_STRING parentPath(const UNICODE_STRING *path)
{
    UNICODE_STRING parent = *path;
    while (parent.Length > 2 && parent.Buffer[parent.Length / 2 - 1] != L'\\')
        parent.Length -= 2;
    if (parent.Length > 2)
        parent.Length -= 2;
    parent.MaximumLength = parent.Length;
    return parent;
}

static BOOLEAN busyPath(const OPEN_FILE *owner, const UNICODE_STRING *path)
{
    const LIST_ENTRY *opens = &owner->volume->opens;
    for (LIST_ENTRY *node = opens->Flink; node != opens; node = node->Flink) {
        OPEN_FILE *other = CONTAINING_RECORD(node, OPEN_FILE, link);
        if (other == owner || other->path.Length < path->Length)
            continue;
        UNICODE_STRING prefix = other->path;
        prefix.Length = path->Length;
        if (RtlEqualUnicodeString(path, &prefix, TRUE) &&
            (other->path.Length == path->Length || other->path.Buffer[path->Length / 2] == L'\\'))
            return TRUE;
    }
    return FALSE;
}

/* SHFL rename and remove operate on names. Check the opened object's identity
   when the host supplies it, including before a deferred delete-on-close. */
static BOOLEAN sameObject(const struct SfInfo *a, const struct SfInfo *b)
{
    return !a->inode || !b->inode || (a->inode == b->inode && a->inodeDevice == b->inodeDevice);
}

static NTSTATUS checkNameBinding(OPEN_FILE *o)
{
    struct SfInfo named;
    NTSTATUS status = sfLookup(o->volume->share, o->path.Buffer, o->path.Length, &named);
    if (!NT_SUCCESS(status))
        return status;
    return sameObject(&o->info, &named) ? STATUS_SUCCESS : STATUS_FILE_RENAMED;
}

static NTSTATUS openFile(PIRP irp, PIO_STACK_LOCATION sp)
{
    PFILE_OBJECT file = sp->FileObject;
    DRIVE_VOLUME *volume = sp->DeviceObject->DeviceExtension;
    ULONG options = sp->Parameters.Create.Options;
    unsigned disposition = options >> 24;
    ACCESS_MASK access = sp->Parameters.Create.SecurityContext->DesiredAccess;
    BOOLEAN target = !!(sp->Flags & SL_OPEN_TARGET_DIRECTORY);
    if (disposition > FILE_OVERWRITE_IF)
        return STATUS_INVALID_PARAMETER;
    if (!volume->share->writable &&
        (disposition != FILE_OPEN || (options & FILE_DELETE_ON_CLOSE) || (access & WRITE_ACCESS)))
        return STATUS_MEDIA_WRITE_PROTECTED;
    if ((options & FILE_OPEN_BY_FILE_ID) || (sp->Flags & SL_OPEN_PAGING_FILE))
        return STATUS_NOT_SUPPORTED;
    if ((options & FILE_DELETE_ON_CLOSE) && !(access & DELETE))
        return STATUS_ACCESS_DENIED;
    if (file->RelatedFileObject && file->RelatedFileObject->DeviceObject != file->DeviceObject)
        return STATUS_OBJECT_PATH_NOT_FOUND;
    OPEN_FILE *parent = file->RelatedFileObject ? file->RelatedFileObject->FsContext2 : NULL;
    if (file->RelatedFileObject && (!parent || parent->volume != volume || parent->cleaned ||
                                    !(parent->info.attributes & FILE_ATTRIBUTE_DIRECTORY)))
        return STATUS_OBJECT_PATH_NOT_FOUND;
    OPEN_FILE *o = nt4sfAlloc(sizeof(*o));
    if (!o)
        return STATUS_INSUFFICIENT_RESOURCES;
    RtlZeroMemory(o, sizeof(*o));
    o->volume = volume;
    NTSTATUS status = combinePath(&o->path, parent ? &parent->path : NULL, &file->FileName);
    if (!NT_SUCCESS(status))
        goto fail;
    if (!validPath(&o->path)) {
        status = STATUS_OBJECT_NAME_INVALID;
        goto fail;
    }
    BOOLEAN wantsDir = !!(options & FILE_DIRECTORY_FILE);
    unsigned targetAction = 0;
    UNICODE_STRING leaf = {0};
    if (target) {
        if (o->path.Length <= 2 || o->path.Buffer[o->path.Length / 2 - 1] == L'\\') {
            status = STATUS_OBJECT_NAME_INVALID;
            goto fail;
        }
        struct SfInfo existing;
        status = sfLookup(o->volume->share, o->path.Buffer, o->path.Length, &existing);
        if (!NT_SUCCESS(status) && status != STATUS_OBJECT_NAME_NOT_FOUND)
            goto fail;
        targetAction = NT_SUCCESS(status) ? FILE_EXISTS : FILE_DOES_NOT_EXIST;
        UNICODE_STRING dir = parentPath(&o->path);
        unsigned first = dir.Length == 2 ? 2 : dir.Length + 2;
        leaf.Buffer = o->path.Buffer + first / 2;
        leaf.Length = o->path.Length - first;
        if (leaf.Length > file->FileName.Length) {
            status = STATUS_OBJECT_NAME_INVALID;
            goto fail;
        }
        o->path.Length = dir.Length;
        o->targetDirectory = wantsDir = TRUE;
        disposition = FILE_OPEN;
    } else if (o->path.Buffer[o->path.Length / 2 - 1] == L'\\') {
        wantsDir = TRUE;
        if (o->path.Length > 2)
            o->path.Length -= 2;
    }
    if (!target && o->path.Length == 2 && (disposition != FILE_OPEN || (options & FILE_DELETE_ON_CLOSE))) {
        status = STATUS_ACCESS_DENIED;
        goto fail;
    }
    o->access = access;
    o->share = sp->Parameters.Create.ShareAccess;
    o->deleteOnClose = !target && (options & FILE_DELETE_ON_CLOSE) != 0;
    if (access & (FILE_READ_DATA | FILE_EXECUTE))
        o->desiredShare |= FILE_SHARE_READ;
    if (access & (FILE_WRITE_DATA | FILE_APPEND_DATA))
        o->desiredShare |= FILE_SHARE_WRITE;
    if (access & DELETE)
        o->desiredShare |= FILE_SHARE_DELETE;
    const LIST_ENTRY *opens = &volume->opens;
    for (LIST_ENTRY *node = opens->Flink; node != opens; node = node->Flink) {
        OPEN_FILE *other = CONTAINING_RECORD(node, OPEN_FILE, link);
        if ((other->deleteOnClose || other->removed) && o->path.Length > other->path.Length &&
            o->path.Buffer[other->path.Length / 2] == L'\\') {
            UNICODE_STRING prefix = o->path;
            prefix.Length = other->path.Length;
            if (RtlEqualUnicodeString(&prefix, &other->path, TRUE)) {
                status = STATUS_DELETE_PENDING;
                goto fail;
            }
        }
        if (!RtlEqualUnicodeString(&o->path, &other->path, TRUE))
            continue;
        if (other->deleteOnClose || other->removed) {
            status = STATUS_DELETE_PENDING;
            goto fail;
        }
        if ((o->desiredShare & ~other->share) || (other->desiredShare & ~o->share)) {
            status = STATUS_SHARING_VIOLATION;
            goto fail;
        }
        o->fileId = other->fileId;
    }
    if (o->deleteOnClose && busyPath(o, &o->path)) {
        status = STATUS_SHARING_VIOLATION;
        goto fail;
    }
    if (!target &&
        (disposition == FILE_OVERWRITE || disposition == FILE_OVERWRITE_IF || disposition == FILE_SUPERSEDE ||
         o->deleteOnClose || (access & (FILE_WRITE_DATA | FILE_APPEND_DATA)))) {
        struct SfInfo previous;
        status = sfLookup(o->volume->share, o->path.Buffer, o->path.Length, &previous);
        if (NT_SUCCESS(status)) {
            if (!(previous.attributes & FILE_ATTRIBUTE_DIRECTORY) && (previous.attributes & FILE_ATTRIBUTE_READONLY)) {
                status = STATUS_ACCESS_DENIED;
                goto fail;
            }
            if ((previous.attributes & FILE_ATTRIBUTE_DIRECTORY) &&
                (disposition == FILE_OVERWRITE || disposition == FILE_OVERWRITE_IF || disposition == FILE_SUPERSEDE)) {
                status = STATUS_FILE_IS_A_DIRECTORY;
                goto fail;
            }
        } else if (status != STATUS_OBJECT_NAME_NOT_FOUND && status != STATUS_OBJECT_PATH_NOT_FOUND)
            goto fail;
    }
    unsigned flags = wantsDir ? SF_DIRECTORY : 0;
    if (access & (FILE_READ_DATA | FILE_EXECUTE))
        flags |= SF_DATA_READ;
    if (access & FILE_WRITE_DATA)
        flags |= SF_WRITE;
    else if (access & FILE_APPEND_DATA)
        flags |= SF_APPEND_ONLY;
    if (access & FILE_READ_ATTRIBUTES)
        flags |= SF_READ_ATTR;
    if (access & FILE_WRITE_ATTRIBUTES)
        flags |= SF_WRITE_ATTR;
    if (!(o->share & FILE_SHARE_READ))
        flags |= SF_DENY_READ;
    if (!(o->share & FILE_SHARE_WRITE))
        flags |= SF_DENY_WRITE;
    unsigned action;
    status = sfOpenPath(o->volume->share, o->path.Buffer, o->path.Length, flags, disposition,
                        sp->Parameters.Create.FileAttributes, &o->handle, &o->info, &action);
    if (!NT_SUCCESS(status))
        goto fail;
    if (!target && (o->info.attributes & FILE_ATTRIBUTE_DIRECTORY) && (options & FILE_NON_DIRECTORY_FILE))
        status = STATUS_FILE_IS_A_DIRECTORY;
    else if (!(o->info.attributes & FILE_ATTRIBUTE_DIRECTORY) && wantsDir)
        status = STATUS_NOT_A_DIRECTORY;
    if (!NT_SUCCESS(status)) {
        sfClosePath(o->volume->share, o->handle);
        goto fail;
    }
    if (target) {
        RtlCopyMemory(file->FileName.Buffer, leaf.Buffer, leaf.Length);
        file->FileName.Length = leaf.Length;
    }
    o->path.Buffer[o->path.Length / 2] = 0;
    if (!o->fileId)
        o->fileId = ++nextFileId;
    InsertTailList(&volume->opens, &o->link);
    file->FsContext2 = o;
    irp->IoStatus.Information = target ? targetAction : action;
    return STATUS_SUCCESS;
fail:
    if (o->path.Buffer)
        nt4sfFree(o->path.Buffer);
    nt4sfFree(o);
    return status;
}

static NTSTATUS cleanup(OPEN_FILE *o)
{
    NTSTATUS status = STATUS_SUCCESS;
    if (!o->cleaned) {
        RemoveEntryList(&o->link);
        if (o->deleteOnClose && !o->removed) {
            status = checkNameBinding(o);
            if (NT_SUCCESS(status))
                status = sfRemove(o->volume->share, o->path.Buffer, o->path.Length,
                                  !!(o->info.attributes & FILE_ATTRIBUTE_DIRECTORY));
        }
        sfClosePath(o->volume->share, o->handle);
        o->cleaned = TRUE;
    }
    return status;
}

static NTSTATUS readFile(PIRP irp, PIO_STACK_LOCATION sp, OPEN_FILE *o)
{
    if ((irp->Flags & IRP_PAGING_IO) || (o->info.attributes & FILE_ATTRIBUTE_DIRECTORY))
        return STATUS_INVALID_DEVICE_REQUEST;
    unsigned size = sp->Parameters.Read.Length, total = 0;
    if (!size)
        return STATUS_SUCCESS;
    LONGLONG pos = sp->Parameters.Read.ByteOffset.QuadPart;
    if (pos == (LONG)FILE_USE_FILE_POINTER_POSITION && (sp->FileObject->Flags & FO_SYNCHRONOUS_IO))
        pos = sp->FileObject->CurrentByteOffset.QuadPart;
    if (pos < 0 || (uint64_t)pos + size > INT64_MAX)
        return STATUS_INVALID_PARAMETER;
    UCHAR *data = irp->AssociatedIrp.SystemBuffer;
    if (!data)
        return STATUS_INVALID_USER_BUFFER;
    NTSTATUS status = STATUS_SUCCESS;
    while (total < size) {
        unsigned n = size - total, got = 0;
        if (n > IO_CHUNK)
            n = IO_CHUNK;
        status = sfReadAt(o->volume->share, o->handle, pos + total, data + total, n, &got);
        if (!NT_SUCCESS(status) || !got)
            break;
        total += got;
    }
    if (total) {
        if (sp->FileObject->Flags & FO_SYNCHRONOUS_IO)
            sp->FileObject->CurrentByteOffset.QuadPart = pos + total;
        irp->IoStatus.Information = total;
        return STATUS_SUCCESS;
    }
    return NT_SUCCESS(status) ? STATUS_END_OF_FILE : status;
}

static NTSTATUS writeFile(PIRP irp, PIO_STACK_LOCATION sp, OPEN_FILE *o)
{
    if (!o->volume->share->writable)
        return STATUS_MEDIA_WRITE_PROTECTED;
    if (!(o->access & (FILE_WRITE_DATA | FILE_APPEND_DATA)))
        return STATUS_ACCESS_DENIED;
    if ((irp->Flags & IRP_PAGING_IO) || (o->info.attributes & FILE_ATTRIBUTE_DIRECTORY))
        return STATUS_INVALID_DEVICE_REQUEST;
    unsigned size = sp->Parameters.Write.Length;
    if (!size)
        return STATUS_SUCCESS;
    UCHAR *data = irp->AssociatedIrp.SystemBuffer;
    if (!data)
        return STATUS_INVALID_USER_BUFFER;
    BOOLEAN append = !(o->access & FILE_WRITE_DATA);
    LONGLONG pos = sp->Parameters.Write.ByteOffset.QuadPart;
    BOOLEAN endWrite = pos == (LONG)FILE_WRITE_TO_END_OF_FILE;
    uint64_t handle = o->handle;
    if (append || endWrite) {
        NTSTATUS status = sfGetInfo(o->volume->share, o->handle, &o->info);
        if (!NT_SUCCESS(status))
            return status;
        pos = o->info.size;
    } else if (pos == (LONG)FILE_USE_FILE_POINTER_POSITION && (sp->FileObject->Flags & FO_SYNCHRONOUS_IO))
        pos = sp->FileObject->CurrentByteOffset.QuadPart;
    if (pos < 0 || (uint64_t)pos + size > INT64_MAX)
        return STATUS_INVALID_PARAMETER;
    if (endWrite && !append) {
        /* SHFL append is an open flag. Use an O_APPEND handle for this IRP so
           independent host writers cannot race a seek followed by a write. */
        NTSTATUS status = checkNameBinding(o);
        if (!NT_SUCCESS(status))
            return status;
        struct SfInfo info;
        unsigned action;
        status = sfOpenPath(o->volume->share, o->path.Buffer, o->path.Length, SF_APPEND_ONLY, FILE_OPEN, 0, &handle,
                            &info, &action);
        if (!NT_SUCCESS(status))
            return status;
        if (!sameObject(&info, &o->info)) {
            sfClosePath(o->volume->share, handle);
            return STATUS_FILE_RENAMED;
        }
        append = TRUE;
    }
    uint64_t offset = pos;
    unsigned total = 0;
    NTSTATUS status = STATUS_SUCCESS;
    while (total < size) {
        unsigned n = size - total, written = 0;
        if (n > IO_CHUNK)
            n = IO_CHUNK;
        status = sfWriteAt(o->volume->share, handle, &offset, data + total, n, &written, append);
        if (!NT_SUCCESS(status))
            break;
        total += written;
    }
    if (handle != o->handle)
        sfClosePath(o->volume->share, handle);
    if (total) {
        if ((int64_t)offset > o->info.size)
            o->info.size = offset;
        if (sp->FileObject->Flags & FO_SYNCHRONOUS_IO)
            sp->FileObject->CurrentByteOffset.QuadPart = offset;
        irp->IoStatus.Information = total;
        if (sp->FileObject->Flags & FO_WRITE_THROUGH)
            return sfFlush(o->volume->share, o->handle);
        return STATUS_SUCCESS;
    }
    return status;
}

static unsigned dirHeader(FILE_INFORMATION_CLASS type)
{
    switch (type) {
        case FileNamesInformation:
            return FIELD_OFFSET(FILE_NAMES_INFORMATION, FileName);
        case FileDirectoryInformation:
            return FIELD_OFFSET(FILE_DIRECTORY_INFORMATION, FileName);
        case FileFullDirectoryInformation:
            return FIELD_OFFSET(FILE_FULL_DIR_INFORMATION, FileName);
        case FileBothDirectoryInformation:
            return FIELD_OFFSET(FILE_BOTH_DIR_INFORMATION, FileName);
        default:
            return 0;
    }
}

static NTSTATUS queryDirectory(PIRP irp, PIO_STACK_LOCATION sp, OPEN_FILE *o)
{
    if (!(o->info.attributes & FILE_ATTRIBUTE_DIRECTORY))
        return STATUS_NOT_A_DIRECTORY;
    if (sp->MinorFunction != IRP_MN_QUERY_DIRECTORY || (sp->Flags & SL_INDEX_SPECIFIED))
        return STATUS_NOT_SUPPORTED;
    FILE_INFORMATION_CLASS type = sp->Parameters.QueryDirectory.FileInformationClass;
    unsigned header = dirHeader(type), size = sp->Parameters.QueryDirectory.Length;
    if (!header)
        return STATUS_INVALID_INFO_CLASS;
    if (size < header)
        return STATUS_INFO_LENGTH_MISMATCH;
    UCHAR *buffer = irp->AssociatedIrp.SystemBuffer;
    if (!buffer)
        return STATUS_INVALID_USER_BUFFER;
    if (!o->scanStarted) {
        PUNICODE_STRING mask = sp->Parameters.QueryDirectory.FileName;
        if (mask && mask->Length) {
            if ((mask->Length & 1) || mask->Length > 510)
                return STATUS_OBJECT_NAME_INVALID;
            for (unsigned i = 0; i < mask->Length / 2U; ++i)
                if (mask->Buffer[i] < 32 || mask->Buffer[i] == '/' || mask->Buffer[i] == '\\' || mask->Buffer[i] == ':')
                    return STATUS_OBJECT_NAME_INVALID;
            NTSTATUS status = combinePath(&o->filter, &o->path, mask);
            if (!NT_SUCCESS(status))
                return status;
        }
        if (o->path.Length > sizeof(WCHAR)) {
            UNICODE_STRING dot = RTL_CONSTANT_STRING(L".");
            UNICODE_STRING parent = RTL_CONSTANT_STRING(L"..");
            if (!mask || !mask->Length || (mask->Length == sizeof(WCHAR) && mask->Buffer[0] == L'*'))
                o->dotMask = 3;
            else {
                if (FsRtlIsNameInExpression(mask, &dot, FALSE, NULL))
                    o->dotMask |= 1;
                if (FsRtlIsNameInExpression(mask, &parent, FALSE, NULL))
                    o->dotMask |= 2;
            }
        }
        o->dotsLeft = o->dotMask;
        o->scanStarted = TRUE;
    }
    if (sp->Flags & SL_RESTART_SCAN) {
        o->hasPending = o->returnedEntry = FALSE;
        o->dotsLeft = o->dotMask;
        o->rewindHost = TRUE;
    }
    struct SfEntry *e = &o->pending;
    /* NT 4 Explorer expects . and .. first in a subdirectory. At the drive
       root neither exists. Leave the host cursor untouched until both pass. */
    if (!o->hasPending && o->dotsLeft) {
        unsigned dots = o->dotsLeft & 1 ? 1 : 2;
        e->info = o->info;
        e->info.attributes = FILE_ATTRIBUTE_DIRECTORY;
        e->info.size = e->info.allocation = 0;
        e->nameBytes = dots * sizeof(WCHAR);
        e->name[0] = e->name[1] = L'.';
        o->dotsLeft &= ~dots;
        o->hasPending = TRUE;
    }
    while (!o->hasPending) {
        NTSTATUS status =
            sfNextEntry(o->volume->share, o->handle, o->filter.Buffer, o->filter.Length, o->rewindHost, e);
        o->rewindHost = FALSE;
        if (status == STATUS_NO_MORE_FILES && !o->returnedEntry)
            return STATUS_NO_SUCH_FILE;
        if (!NT_SUCCESS(status))
            return status;
        if (e->name[0] == L'.' &&
            (e->nameBytes == sizeof(WCHAR) || (e->nameBytes == 2 * sizeof(WCHAR) && e->name[1] == L'.')))
            continue;
        o->hasPending = TRUE;
    }
    RtlZeroMemory(buffer, header);
    if (type == FileNamesInformation)
        ((PFILE_NAMES_INFORMATION)buffer)->FileNameLength = e->nameBytes;
    else {
        /* The first fields of the three NT 4 directory layouts are identical. */
        PFILE_DIRECTORY_INFORMATION d = (PFILE_DIRECTORY_INFORMATION)buffer;
        d->CreationTime.QuadPart = e->info.birth;
        d->LastAccessTime.QuadPart = e->info.access;
        d->LastWriteTime.QuadPart = e->info.write;
        d->ChangeTime.QuadPart = e->info.change;
        d->EndOfFile.QuadPart = e->info.size;
        d->AllocationSize.QuadPart = e->info.allocation;
        d->FileAttributes = e->info.attributes;
        d->FileNameLength = e->nameBytes;
    }
    unsigned bytes = e->nameBytes;
    if (bytes > size - header)
        bytes = (size - header) & ~1U;
    RtlCopyMemory(buffer + header, e->name, bytes);
    irp->IoStatus.Information = header + bytes;
    if (bytes != e->nameBytes)
        return STATUS_BUFFER_OVERFLOW;
    o->hasPending = FALSE;
    o->returnedEntry = TRUE;
    return STATUS_SUCCESS;
}

static void basicInfo(PFILE_BASIC_INFORMATION out, const struct SfInfo *in)
{
    out->CreationTime.QuadPart = in->birth;
    out->LastAccessTime.QuadPart = in->access;
    out->LastWriteTime.QuadPart = in->write;
    out->ChangeTime.QuadPart = in->change;
    out->FileAttributes = in->attributes;
}

static void standardInfo(PFILE_STANDARD_INFORMATION out, const struct SfInfo *in)
{
    out->AllocationSize.QuadPart = in->allocation;
    out->EndOfFile.QuadPart = in->size;
    out->NumberOfLinks = 1;
    out->Directory = !!(in->attributes & FILE_ATTRIBUTE_DIRECTORY);
}

/* Query information and query volume information have buffered output. */
#define FIXED_OUTPUT(type, name)                                                                                       \
    if (size < sizeof(type))                                                                                           \
        return STATUS_INFO_LENGTH_MISMATCH;                                                                            \
    type *name = (type *)buffer;                                                                                       \
    RtlZeroMemory(name, sizeof(*name));                                                                                \
    irp->IoStatus.Information = sizeof(*name)

static NTSTATUS nameResult(PIRP irp, unsigned size, unsigned header, const WCHAR *name, unsigned bytes)
{
    unsigned copied = bytes;
    if (copied > size - header)
        copied = (size - header) & ~1U;
    RtlCopyMemory((UCHAR *)irp->AssociatedIrp.SystemBuffer + header, name, copied);
    irp->IoStatus.Information = header + copied;
    return copied == bytes ? STATUS_SUCCESS : STATUS_BUFFER_OVERFLOW;
}

static NTSTATUS queryFile(PIRP irp, PIO_STACK_LOCATION sp, OPEN_FILE *o)
{
    unsigned size = sp->Parameters.QueryFile.Length;
    void *buffer = irp->AssociatedIrp.SystemBuffer;
    if (!buffer)
        return STATUS_INVALID_USER_BUFFER;
    FILE_INFORMATION_CLASS type = sp->Parameters.QueryFile.FileInformationClass;
    if (type == FileBasicInformation || type == FileNetworkOpenInformation || type == FileStandardInformation ||
        type == FileAllInformation) {
        NTSTATUS status = sfGetInfo(o->volume->share, o->handle, &o->info);
        if (!NT_SUCCESS(status))
            return status;
    }
    switch (type) {
        case FileAllInformation: {
            PFILE_ALL_INFORMATION p = buffer;
            unsigned header = FIELD_OFFSET(FILE_ALL_INFORMATION, NameInformation.FileName);
            if (size < header)
                return STATUS_INFO_LENGTH_MISMATCH;
            /* The I/O manager supplies access, mode and alignment. */
            RtlZeroMemory(p, FIELD_OFFSET(FILE_ALL_INFORMATION, AccessInformation));
            basicInfo(&p->BasicInformation, &o->info);
            standardInfo(&p->StandardInformation, &o->info);
            p->StandardInformation.DeletePending = o->deleteOnClose || o->removed;
            p->InternalInformation.IndexNumber.QuadPart = o->info.inode ? o->info.inode : o->fileId;
            p->PositionInformation.CurrentByteOffset = sp->FileObject->CurrentByteOffset;
            p->NameInformation.FileNameLength = o->path.Length;
            return nameResult(irp, size, header, o->path.Buffer, o->path.Length);
        }
        case FileBasicInformation: {
            FIXED_OUTPUT(FILE_BASIC_INFORMATION, p);
            basicInfo(p, &o->info);
            break;
        }
        case FileStandardInformation: {
            FIXED_OUTPUT(FILE_STANDARD_INFORMATION, p);
            standardInfo(p, &o->info);
            p->DeletePending = o->deleteOnClose || o->removed;
            break;
        }
        case FilePositionInformation: {
            FIXED_OUTPUT(FILE_POSITION_INFORMATION, p);
            p->CurrentByteOffset = sp->FileObject->CurrentByteOffset;
            break;
        }
        case FileNetworkOpenInformation: {
            FIXED_OUTPUT(FILE_NETWORK_OPEN_INFORMATION, p);
            p->CreationTime.QuadPart = o->info.birth;
            p->LastAccessTime.QuadPart = o->info.access;
            p->LastWriteTime.QuadPart = o->info.write;
            p->ChangeTime.QuadPart = o->info.change;
            p->AllocationSize.QuadPart = o->info.allocation;
            p->EndOfFile.QuadPart = o->info.size;
            p->FileAttributes = o->info.attributes;
            break;
        }
        case FileNameInformation: {
            unsigned header = FIELD_OFFSET(FILE_NAME_INFORMATION, FileName);
            if (size < header)
                return STATUS_INFO_LENGTH_MISMATCH;
            ((PFILE_NAME_INFORMATION)buffer)->FileNameLength = o->path.Length;
            return nameResult(irp, size, header, o->path.Buffer, o->path.Length);
        }
        case FileInternalInformation: {
            FIXED_OUTPUT(FILE_INTERNAL_INFORMATION, p);
            p->IndexNumber.QuadPart = o->info.inode ? o->info.inode : o->fileId;
            break;
        }
        case FileEaInformation: {
            FIXED_OUTPUT(FILE_EA_INFORMATION, p);
            break;
        }
        default:
            return STATUS_INVALID_INFO_CLASS;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS queryVolume(PIRP irp, PIO_STACK_LOCATION sp, OPEN_FILE *o)
{
    unsigned size = sp->Parameters.QueryVolume.Length;
    void *buffer = irp->AssociatedIrp.SystemBuffer;
    if (!buffer)
        return STATUS_INVALID_USER_BUFFER;
    struct SfVolume v;
    switch (sp->Parameters.QueryVolume.FsInformationClass) {
        case FileFsDeviceInformation: {
            FIXED_OUTPUT(FILE_FS_DEVICE_INFORMATION, p);
            /* NT 4 GetFileType recognizes a shared disk by its volume type.
               The device object itself remains a network filesystem. */
            p->DeviceType = FILE_DEVICE_DISK;
            p->Characteristics = FILE_REMOTE_DEVICE | (o->volume->share->writable ? 0 : FILE_READ_ONLY_DEVICE);
            break;
        }
        case FileFsAttributeInformation: {
            unsigned header = FIELD_OFFSET(FILE_FS_ATTRIBUTE_INFORMATION, FileSystemName);
            PFILE_FS_ATTRIBUTE_INFORMATION p = buffer;
            if (size < header)
                return STATUS_INFO_LENGTH_MISMATCH;
            p->FileSystemAttributes = FILE_CASE_PRESERVED_NAMES | FILE_UNICODE_ON_DISK |
                                      (o->volume->share->writable ? 0 : FILE_READ_ONLY_VOLUME);
            p->MaximumComponentNameLength = 255;
            p->FileSystemNameLength = sizeof(L"VBoxSF") - 2;
            return nameResult(irp, size, header, L"VBoxSF", p->FileSystemNameLength);
        }
        case FileFsVolumeInformation: {
            unsigned header = FIELD_OFFSET(FILE_FS_VOLUME_INFORMATION, VolumeLabel);
            PFILE_FS_VOLUME_INFORMATION p = buffer;
            if (size < header)
                return STATUS_INFO_LENGTH_MISMATCH;
            NTSTATUS status = sfVolumeInfo(o->volume->share, o->handle, &v);
            if (!NT_SUCCESS(status))
                return status;
            RtlZeroMemory(p, header);
            p->VolumeSerialNumber = v.serial;
            p->VolumeLabelLength = o->volume->share->nameBytes;
            return nameResult(irp, size, header, o->volume->share->name, p->VolumeLabelLength);
        }
        case FileFsSizeInformation: {
            NTSTATUS status = sfVolumeInfo(o->volume->share, o->handle, &v);
            if (!NT_SUCCESS(status))
                return status;
            FIXED_OUTPUT(FILE_FS_SIZE_INFORMATION, p);
            p->TotalAllocationUnits.QuadPart = v.units;
            p->AvailableAllocationUnits.QuadPart = v.freeUnits;
            p->SectorsPerAllocationUnit = v.sectorsPerUnit;
            p->BytesPerSector = v.sector;
            break;
        }
        default:
            return STATUS_INVALID_INFO_CLASS;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS renameFile(PIRP irp, PIO_STACK_LOCATION sp, OPEN_FILE *o)
{
    FILE_RENAME_INFORMATION *r = irp->AssociatedIrp.SystemBuffer;
    unsigned size = sp->Parameters.SetFile.Length;
    unsigned header = FIELD_OFFSET(FILE_RENAME_INFORMATION, FileName);
    if (!r || size < header || !r->FileNameLength || r->FileNameLength > size - header ||
        r->FileNameLength > MAX_NAME_BYTES || (r->FileNameLength & 1))
        return STATUS_INVALID_PARAMETER;
    if (!(o->access & DELETE) || o->path.Length == 2)
        return STATUS_ACCESS_DENIED;
    if (o->removed || o->deleteOnClose)
        return STATUS_DELETE_PENDING;
    if (busyPath(o, &o->path))
        return STATUS_SHARING_VIOLATION;

    UNICODE_STRING parent = parentPath(&o->path);
    UNICODE_STRING leaf;
    PFILE_OBJECT target = sp->Parameters.SetFile.FileObject;
    if (target) {
        if (target->DeviceObject != sp->FileObject->DeviceObject)
            return STATUS_NOT_SAME_DEVICE;
        OPEN_FILE *dir = target->FsContext2;
        if (!dir || dir->volume != o->volume || dir->cleaned || !dir->targetDirectory)
            return STATUS_INVALID_PARAMETER;
        parent = dir->path;
        leaf = target->FileName;
    } else {
        if (r->RootDirectory)
            return STATUS_INVALID_PARAMETER;
        leaf.Length = leaf.MaximumLength = (USHORT)r->FileNameLength;
        leaf.Buffer = r->FileName;
    }
    if (!leaf.Length || (leaf.Length & 1))
        return STATUS_OBJECT_NAME_INVALID;
    for (unsigned i = 0; i < leaf.Length / 2U; ++i)
        if (leaf.Buffer[i] == L'\\')
            return STATUS_OBJECT_NAME_INVALID;
    UNICODE_STRING dest = {0};
    NTSTATUS status = combinePath(&dest, &parent, &leaf);
    if (!NT_SUCCESS(status))
        return status;
    BOOLEAN directory = !!(o->info.attributes & FILE_ATTRIBUTE_DIRECTORY);
    if (!validPath(&dest))
        status = STATUS_OBJECT_NAME_INVALID;
    else if (busyPath(o, &dest))
        status = STATUS_SHARING_VIOLATION;
    else if (r->ReplaceIfExists && !RtlEqualUnicodeString(&o->path, &dest, TRUE)) {
        struct SfInfo existing;
        status = sfLookup(o->volume->share, dest.Buffer, dest.Length, &existing);
        if (status == STATUS_OBJECT_NAME_NOT_FOUND)
            status = STATUS_SUCCESS;
        else if (NT_SUCCESS(status) && (existing.attributes & (FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_DIRECTORY)))
            status = STATUS_ACCESS_DENIED;
    }
    if (NT_SUCCESS(status))
        status = checkNameBinding(o);
    if (NT_SUCCESS(status))
        status = sfRename(o->volume->share, o->path.Buffer, o->path.Length, dest.Buffer, dest.Length, directory,
                          r->ReplaceIfExists);
    if (NT_SUCCESS(status)) {
        nt4sfFree(o->path.Buffer);
        o->path = dest;
        if (o->filter.Buffer)
            nt4sfFree(o->filter.Buffer);
        RtlZeroMemory(&o->filter, sizeof(o->filter));
        o->hasPending = o->scanStarted = o->returnedEntry = FALSE;
    } else
        nt4sfFree(dest.Buffer);
    return status;
}

static NTSTATUS setFile(PIRP irp, PIO_STACK_LOCATION sp, OPEN_FILE *o)
{
    unsigned size = sp->Parameters.SetFile.Length;
    void *buffer = irp->AssociatedIrp.SystemBuffer;
    FILE_INFORMATION_CLASS type = sp->Parameters.SetFile.FileInformationClass;
    if (!buffer)
        return STATUS_INVALID_USER_BUFFER;
    if (type == FilePositionInformation) {
        PFILE_POSITION_INFORMATION p = buffer;
        if (size < sizeof(*p) || p->CurrentByteOffset.QuadPart < 0)
            return STATUS_INVALID_PARAMETER;
        sp->FileObject->CurrentByteOffset = p->CurrentByteOffset;
        return STATUS_SUCCESS;
    }
    if (!o->volume->share->writable)
        return STATUS_MEDIA_WRITE_PROTECTED;
    switch (type) {
        case FileAllocationInformation:
        case FileEndOfFileInformation: {
            if (!(o->access & FILE_WRITE_DATA))
                return STATUS_ACCESS_DENIED;
            if (o->info.attributes & FILE_ATTRIBUTE_DIRECTORY)
                return STATUS_FILE_IS_A_DIRECTORY;
            if (size < sizeof(LARGE_INTEGER))
                return STATUS_INFO_LENGTH_MISMATCH;
            LONGLONG bytes = ((LARGE_INTEGER *)buffer)->QuadPart;
            if (bytes < 0)
                return STATUS_INVALID_PARAMETER;
            if (type == FileAllocationInformation) {
                NTSTATUS status = sfGetInfo(o->volume->share, o->handle, &o->info);
                if (!NT_SUCCESS(status) || bytes >= o->info.size)
                    return status;
            }
            return sfSetSize(o->volume->share, o->handle, bytes);
        }
        case FileBasicInformation: {
            if (!(o->access & FILE_WRITE_ATTRIBUTES))
                return STATUS_ACCESS_DENIED;
            if (size < sizeof(FILE_BASIC_INFORMATION))
                return STATUS_INFO_LENGTH_MISMATCH;
            const FILE_BASIC_INFORMATION *b = buffer;
            struct SfInfo info = {0};
            info.birth = b->CreationTime.QuadPart;
            info.write = b->LastWriteTime.QuadPart;
            info.access = b->LastAccessTime.QuadPart;
            info.change = b->ChangeTime.QuadPart;
            info.attributes = b->FileAttributes;
            return sfSetBasic(o->volume->share, o->handle, &info);
        }
        case FileDispositionInformation: {
            if (!(o->access & DELETE) || o->path.Length == 2)
                return STATUS_ACCESS_DENIED;
            if (size < sizeof(FILE_DISPOSITION_INFORMATION))
                return STATUS_INFO_LENGTH_MISMATCH;
            if (!((PFILE_DISPOSITION_INFORMATION)buffer)->DeleteFile)
                return o->removed ? STATUS_CANNOT_DELETE : STATUS_SUCCESS;
            if (o->removed)
                return STATUS_SUCCESS;
            if (busyPath(o, &o->path))
                return STATUS_SHARING_VIOLATION;
            NTSTATUS status = sfGetInfo(o->volume->share, o->handle, &o->info);
            if (!NT_SUCCESS(status))
                return status;
            if (o->info.attributes & FILE_ATTRIBUTE_READONLY)
                return STATUS_CANNOT_DELETE;
            status = checkNameBinding(o);
            if (NT_SUCCESS(status))
                status = sfRemove(o->volume->share, o->path.Buffer, o->path.Length,
                                  !!(o->info.attributes & FILE_ATTRIBUTE_DIRECTORY));
            if (NT_SUCCESS(status))
                o->removed = sp->FileObject->DeletePending = TRUE;
            return status;
        }
        case FileRenameInformation:
            return renameFile(irp, sp, o);
        default:
            return STATUS_INVALID_INFO_CLASS;
    }
}

static NTSTATUS processRequest(PIRP irp)
{
    PIO_STACK_LOCATION sp = IoGetCurrentIrpStackLocation(irp);
    if (sp->MajorFunction == IRP_MJ_CREATE)
        return openFile(irp, sp);
    OPEN_FILE *o = sp->FileObject->FsContext2;
    if (sp->MajorFunction == IRP_MJ_CLEANUP || sp->MajorFunction == IRP_MJ_CLOSE) {
        NTSTATUS status = STATUS_SUCCESS;
        if (o) {
            status = cleanup(o);
            if (sp->MajorFunction == IRP_MJ_CLOSE) {
                sp->FileObject->FsContext2 = NULL;
                if (o->filter.Buffer)
                    nt4sfFree(o->filter.Buffer);
                nt4sfFree(o->path.Buffer);
                nt4sfFree(o);
            }
        }
        return status;
    }
    if (!o || o->cleaned)
        return STATUS_FILE_CLOSED;
    switch (sp->MajorFunction) {
        case IRP_MJ_READ:
            return readFile(irp, sp, o);
        case IRP_MJ_DIRECTORY_CONTROL:
            return queryDirectory(irp, sp, o);
        case IRP_MJ_QUERY_INFORMATION:
            return queryFile(irp, sp, o);
        case IRP_MJ_QUERY_VOLUME_INFORMATION:
            return queryVolume(irp, sp, o);
        case IRP_MJ_WRITE:
            return writeFile(irp, sp, o);
        case IRP_MJ_SET_INFORMATION:
            return setFile(irp, sp, o);
        case IRP_MJ_FLUSH_BUFFERS:
            if (!o->volume->share->writable || (o->info.attributes & FILE_ATTRIBUTE_DIRECTORY))
                return STATUS_SUCCESS;
            return sfFlush(o->volume->share, o->handle);
        default:
            return STATUS_INVALID_DEVICE_REQUEST;
    }
}

static VOID NTAPI worker(PVOID unused)
{
    (void)unused;
    workerThread = KeGetCurrentThread();
    for (;;) {
        KeWaitForSingleObject(&wake, Executive, KernelMode, FALSE, NULL);
        PLIST_ENTRY node = ExInterlockedRemoveHeadList(&requests, &queueLock);
        if (node == &stopRequest)
            break;
        PIRP irp = CONTAINING_RECORD(node, IRP, Tail.Overlay.ListEntry);
        UCHAR major = IoGetCurrentIrpStackLocation(irp)->MajorFunction;
        irp->IoStatus.Information = 0;
        irp->IoStatus.Status =
            irp->Cancel && major != IRP_MJ_CLOSE && major != IRP_MJ_CLEANUP ? STATUS_CANCELLED : processRequest(irp);
        IoCompleteRequest(irp, IO_NO_INCREMENT);
    }
    PsTerminateSystemThread(STATUS_SUCCESS);
}

static NTSTATUS NTAPI dispatch(PDEVICE_OBJECT dev, PIRP irp)
{
    DRIVE_VOLUME *volume = dev->DeviceExtension;
    UCHAR major = IoGetCurrentIrpStackLocation(irp)->MajorFunction;
    switch (major) {
        case IRP_MJ_CREATE:
        case IRP_MJ_CLEANUP:
        case IRP_MJ_CLOSE:
        case IRP_MJ_READ:
        case IRP_MJ_WRITE:
        case IRP_MJ_FLUSH_BUFFERS:
        case IRP_MJ_DIRECTORY_CONTROL:
        case IRP_MJ_QUERY_INFORMATION:
        case IRP_MJ_QUERY_VOLUME_INFORMATION:
        case IRP_MJ_SET_INFORMATION:
            /* Completing an IRP can drop the last file reference on this thread
               and synchronously send a cleanup or close back to this device. */
            if (KeGetCurrentThread() == workerThread) {
                irp->IoStatus.Information = 0;
                NTSTATUS status = processRequest(irp);
                irp->IoStatus.Status = status;
                IoCompleteRequest(irp, IO_NO_INCREMENT);
                return status;
            }
            IoMarkIrpPending(irp);
            ExInterlockedInsertTailList(&requests, &irp->Tail.Overlay.ListEntry, &queueLock);
            KeReleaseSemaphore(&wake, IO_NO_INCREMENT, 1, FALSE);
            return STATUS_PENDING;
        default:
            break;
    }
    NTSTATUS status = STATUS_INVALID_DEVICE_REQUEST;
    if (!volume->share->writable &&
        (major == IRP_MJ_SET_EA || major == IRP_MJ_SET_VOLUME_INFORMATION || major == IRP_MJ_SET_SECURITY))
        status = STATUS_MEDIA_WRITE_PROTECTED;
    if (major == IRP_MJ_SHUTDOWN)
        status = STATUS_SUCCESS;
    irp->IoStatus.Information = 0;
    irp->IoStatus.Status = status;
    IoCompleteRequest(irp, IO_NO_INCREMENT);
    return status;
}

static void stopWorker(void)
{
    ExInterlockedInsertTailList(&requests, &stopRequest, &queueLock);
    KeReleaseSemaphore(&wake, IO_NO_INCREMENT, 1, FALSE);
    ZwWaitForSingleObject(thread, FALSE, NULL);
    ZwClose(thread);
}

/* Claim a letter atomically. A pre-existing DOS link is never replaced. */
static NTSTATUS attachDrive(PDRIVER_OBJECT driver, struct SfShare *share, char letter)
{
    WCHAR nameText[] = L"\\Device\\Nt4SfDriveX";
    nameText[RTL_NUMBER_OF(nameText) - 2] = letter;
    UNICODE_STRING name;
    RtlInitUnicodeString(&name, nameText);
    PDEVICE_OBJECT device;
    NTSTATUS status =
        IoCreateDevice(driver, sizeof(DRIVE_VOLUME), &name, FILE_DEVICE_NETWORK_FILE_SYSTEM,
                       FILE_REMOTE_DEVICE | (share->writable ? 0 : FILE_READ_ONLY_DEVICE), FALSE, &device);
    if (!NT_SUCCESS(status))
        return status;
    DRIVE_VOLUME *volume = device->DeviceExtension;
    volume->share = share;
    InitializeListHead(&volume->opens);
    RtlCopyMemory(volume->linkText, L"\\DosDevices\\X:", sizeof(volume->linkText));
    volume->linkText[RTL_NUMBER_OF(volume->linkText) - 3] = letter;
    RtlInitUnicodeString(&volume->link, volume->linkText);
    device->Flags |= DO_BUFFERED_IO;
    status = IoCreateSymbolicLink(&volume->link, &name);
    if (!NT_SUCCESS(status))
        IoDeleteDevice(device);
    else
        share->letter = letter;
    return status;
}

static NTSTATUS attachDrives(PDRIVER_OBJECT driver)
{
    NTSTATUS status;
    for (unsigned i = 0; i < shareCount; ++i) {
        if (!shares[i].preferred)
            continue;
        status = attachDrive(driver, &shares[i], shares[i].preferred);
        if (!NT_SUCCESS(status) && status != STATUS_OBJECT_NAME_COLLISION)
            return status;
    }
    /* Give all explicit choices priority, including when a previous share's
       preference was already occupied. Follow VBoxService's fallback order. */
    char letter = 'Z';
    for (unsigned i = 0; i < shareCount; ++i) {
        while (!shares[i].letter && letter >= 'B') {
            status = attachDrive(driver, &shares[i], letter--);
            if (!NT_SUCCESS(status) && status != STATUS_OBJECT_NAME_COLLISION)
                return status;
        }
        if (!shares[i].letter)
            sfUnmap(&shares[i]);
    }
    return STATUS_SUCCESS;
}

static VOID NTAPI unload(PDRIVER_OBJECT driver)
{
    for (PDEVICE_OBJECT d = driver->DeviceObject; d; d = d->NextDevice)
        IoDeleteSymbolicLink(&((DRIVE_VOLUME *)d->DeviceExtension)->link);
    stopWorker();
    for (PDEVICE_OBJECT d = driver->DeviceObject, next; d; d = next) {
        next = d->NextDevice;
        IoDeleteDevice(d);
    }
    sfDisconnect(shares, shareCount);
}

NTSTATUS NTAPI DriverEntry(PDRIVER_OBJECT driver, PUNICODE_STRING registry)
{
    (void)registry;
    NTSTATUS status = sfConnect(&shares, &shareCount);
    if (!NT_SUCCESS(status))
        return status;
    InitializeListHead(&requests);
    KeInitializeSpinLock(&queueLock);
    KeInitializeSemaphore(&wake, 0, MAXLONG);
    for (unsigned major = 0;
         major <= IRP_MJ_MAXIMUM_FUNCTION &&
         FIELD_OFFSET(DRIVER_OBJECT, MajorFunction) + (major + 1) * sizeof(PDRIVER_DISPATCH) <= (USHORT)driver->Size;
         ++major)
        driver->MajorFunction[major] = dispatch;
    status = PsCreateSystemThread(&thread, SYNCHRONIZE, NULL, NULL, NULL, worker, NULL);
    if (!NT_SUCCESS(status)) {
        sfDisconnect(shares, shareCount);
        return status;
    }
    status = attachDrives(driver);
    if (!NT_SUCCESS(status)) {
        unload(driver);
        return status;
    }
    driver->DriverUnload = unload;
    for (PDEVICE_OBJECT d = driver->DeviceObject; d; d = d->NextDevice)
        d->Flags &= ~DO_DEVICE_INITIALIZING;
    return STATUS_SUCCESS;
}
