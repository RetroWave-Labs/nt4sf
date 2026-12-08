/*
 * SPDX-FileCopyrightText: 2026 Gianluigi Tiesi <sherpya@gmail.com>
 * SPDX-License-Identifier: MIT
 */

/* Synchronous VBoxGuest transport. All callers run in the system process. */
#include <ntifs.h>
#include "probe.h"

static NTSTATUS g_firstIoError;

static NTSTATUS nt4sfRecordStatus(NTSTATUS status)
{
    if (!NT_SUCCESS(status) && NT_SUCCESS(g_firstIoError))
        g_firstIoError = status;
    return status;
}

long nt4sfOpen(void **device)
{
    UNICODE_STRING name;
    OBJECT_ATTRIBUTES attributes;
    IO_STATUS_BLOCK io;
    RtlInitUnicodeString(&name, L"\\Device\\VBoxGuest");
    InitializeObjectAttributes(&attributes, &name, OBJ_CASE_INSENSITIVE, NULL, NULL);
    return nt4sfRecordStatus(ZwCreateFile(device, FILE_READ_DATA | FILE_WRITE_DATA | SYNCHRONIZE, &attributes, &io,
                                          NULL, 0, FILE_SHARE_READ | FILE_SHARE_WRITE, FILE_OPEN,
                                          FILE_NON_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT, NULL, 0));
}

long nt4sfIoctl(void *device, unsigned code, void *buffer, unsigned inSize, unsigned outSize)
{
    IO_STATUS_BLOCK io;
    NTSTATUS status = ZwDeviceIoControlFile(device, NULL, NULL, NULL, &io, code, buffer, inSize, buffer, outSize);
    if (status == STATUS_PENDING)
        status = ZwWaitForSingleObject(device, FALSE, NULL);
    if (NT_SUCCESS(status)) {
        status = io.Status;
        if (NT_SUCCESS(status) && io.Information != outSize)
            status = STATUS_INFO_LENGTH_MISMATCH;
    }
    return nt4sfRecordStatus(status);
}

void nt4sfClose(void *device)
{
    nt4sfRecordStatus(ZwClose(device));
}

void *nt4sfAlloc(unsigned size)
{
    return ExAllocatePoolWithTag(NonPagedPool, size, 0x4653344e); /* N4SF */
}

void nt4sfFree(void *buffer)
{
    ExFreePool(buffer);
}

long nt4sfTransportStatus(void)
{
    return g_firstIoError;
}
