/*
 * SPDX-FileCopyrightText: 2026 Gianluigi Tiesi <sherpya@gmail.com>
 * SPDX-License-Identifier: MIT
 */

/* NT 4 x86, demand-start diagnostic driver. All work happens at PASSIVE_LEVEL. */
#include <ntifs.h>
#include "probe.h"

/* The only DRIVER_OBJECT member this driver accesses. */
_Static_assert(FIELD_OFFSET(DRIVER_OBJECT, DriverUnload) == 0x34, "NT x86 DRIVER_OBJECT layout");
_Static_assert(sizeof(IO_STATUS_BLOCK) == 8, "NT x86 IO_STATUS_BLOCK layout");
_Static_assert(sizeof(struct Nt4SfReport) == 16 + NT4SF_MAX_BYTES, "report ABI");

static VOID NTAPI nt4sfUnload(PDRIVER_OBJECT driver)
{
    (void)driver;
}

NTSTATUS NTAPI DriverEntry(PDRIVER_OBJECT driver, PUNICODE_STRING registryPath)
{
    OBJECT_ATTRIBUTES attributes;
    UNICODE_STRING value;
    HANDLE key;
    NTSTATUS status;
    struct Nt4SfReport *report;

    /* DriverEntry runs in the system process. We close all handles before returning. */
    InitializeObjectAttributes(&attributes, registryPath, OBJ_CASE_INSENSITIVE, NULL, NULL);
    status = ZwOpenKey(&key, KEY_SET_VALUE, &attributes);
    if (!NT_SUCCESS(status))
        return status;
    report = nt4sfAlloc(sizeof(*report));
    if (!report) {
        ZwClose(key);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    RtlZeroMemory(report, sizeof(*report));
    nt4sfProbe(report);
    report->ntStatus = nt4sfTransportStatus();
    RtlInitUnicodeString(&value, L"ProbeResult");
    status = ZwSetValueKey(key, &value, 0, REG_BINARY, report, sizeof(*report));
    if (NT_SUCCESS(status) && (report->step != SF_DONE || !NT_SUCCESS(report->ntStatus)))
        status = STATUS_UNSUCCESSFUL;
    nt4sfFree(report);
    ZwClose(key);
    if (NT_SUCCESS(status))
        driver->DriverUnload = nt4sfUnload;
    return status;
}
