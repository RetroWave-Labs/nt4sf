/*
 * SPDX-FileCopyrightText: 2006-2026 Oracle and/or its affiliates.
 * SPDX-FileCopyrightText: 2026 Gianluigi Tiesi <sherpya@gmail.com>
 * SPDX-License-Identifier: MIT
 */

/* VBoxGuest buffered HGCM adapter. Structures and HGCM marshalling come from VBox. */
#include <VBox/VBoxGuestLibSharedFolders.h>
#include <VBox/VBoxGuest.h>
#include <iprt/err.h>
#include "probe.h"

/* The upstream slow-path wrappers need no global state with a file handle per client. */
DECLR0VBGL(int) VbglR0InitClient(void)
{
    return VINF_SUCCESS;
}
DECLR0VBGL(void) VbglR0TerminateClient(void)
{
}

static int sfIoctl(void *device, unsigned code, VBGLREQHDR *header)
{
    if (nt4sfIoctl(device, code, header, header->cbIn, header->cbOut) < 0)
        return VERR_DEV_IO_ERROR;
    return VINF_SUCCESS;
}

DECLR0VBGL(int) VbglR0HGCMConnect(VBGLHGCMHANDLE *handle, const char *service, HGCMCLIENTID *id)
{
    void *device = NULL;
    VBGLIOCHGCMCONNECT req = {};
    VBGLREQHDR_INIT(&req.Hdr, HGCM_CONNECT);
    req.u.In.Loc.type = VMMDevHGCMLoc_LocalHost_Existing;
    size_t i = 0;
    while (service[i]) {
        if (i + 1 >= sizeof(req.u.In.Loc.u.host.achName))
            return VERR_BUFFER_OVERFLOW;
        req.u.In.Loc.u.host.achName[i] = service[i];
        ++i;
    }
    if (nt4sfOpen(&device) < 0)
        return VERR_OPEN_FAILED;
    int rc = sfIoctl(device, VBGL_IOCTL_HGCM_CONNECT, &req.Hdr);
    if (RT_SUCCESS(rc))
        rc = req.Hdr.rc;
    if (RT_FAILURE(rc)) {
        nt4sfClose(device);
        return rc;
    }
    *handle = static_cast<VBGLHGCMHANDLE>(device);
    *id = req.u.Out.idClient;
    return VINF_SUCCESS;
}

DECLR0VBGL(int) VbglR0HGCMDisconnect(VBGLHGCMHANDLE handle, HGCMCLIENTID id)
{
    VBGLIOCHGCMDISCONNECT req = {};
    VBGLREQHDR_INIT(&req.Hdr, HGCM_DISCONNECT);
    req.u.In.idClient = id;
    int rc = sfIoctl(handle, VBGL_IOCTL_HGCM_DISCONNECT, &req.Hdr);
    nt4sfClose(handle);
    return RT_SUCCESS(rc) ? req.Hdr.rc : rc;
}

DECLR0VBGL(int) VbglR0HGCMCallRaw(VBGLHGCMHANDLE handle, VBGLIOCHGCMCALL *req, uint32_t size)
{
    if (req->Hdr.cbIn != size || req->Hdr.cbOut != size)
        return VERR_INVALID_PARAMETER;
    return sfIoctl(handle, VBGL_IOCTL_HGCM_CALL(size), &req->Hdr);
}

DECLR0VBGL(int) VbglR0HGCMCall(VBGLHGCMHANDLE handle, VBGLIOCHGCMCALL *req, uint32_t size)
{
    int rc = VbglR0HGCMCallRaw(handle, req, size);
    return RT_SUCCESS(rc) ? req->Hdr.rc : rc;
}
