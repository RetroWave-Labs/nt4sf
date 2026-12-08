/*
 * SPDX-FileCopyrightText: 2006-2026 Oracle and/or its affiliates.
 * SPDX-FileCopyrightText: 2026 Gianluigi Tiesi <sherpya@gmail.com>
 * SPDX-License-Identifier: MIT
 */

/* Guest-side Shared Folders probe. Structures and HGCM marshalling come from VBox. */
#include <VBox/VBoxGuestLibSharedFolders.h>
#include <VBox/VBoxGuest.h>
#include <iprt/err.h>
#include "probe.h"

/* VBox's Windows build excludes the legacy create/read/close wrappers. Use the
   corresponding public request structures over the ordinary buffered HGCM ioctl. */
template <size_t N> struct SfName {
    uint16_t size;
    uint16_t length;
    RTUTF16 text[N];

    void set(const char (&ascii)[N])
    {
        size = sizeof(text);
        length = sizeof(text) - 2;
        for (size_t i = 0; i < N; ++i)
            text[i] = static_cast<unsigned char>(ascii[i]);
    }
    SHFLSTRING *ptr()
    {
        return reinterpret_cast<SHFLSTRING *>(this);
    }
};

/* VBoxGuest can pin linear HGCM parameters across a wait. Keep those data off the kernel stack. */
struct SfBuffers {
    SfName<sizeof("shared")> share;
    SfName<sizeof(NT4SF_FILE)> path;
    SHFLCREATEPARMS file;
};

static int sfOpen(VBGLSFCLIENT &client, SHFLROOT root, SfBuffers &buffers)
{
    SHFLCREATEPARMS &parms = buffers.file;
    VBoxSFCreate req = {};
    VBGL_HGCM_HDR_INIT(&req.callInfo, client.idClient, SHFL_FN_CREATE, SHFL_CPARMS_CREATE);
    req.root.SetUInt32(root);
    req.path.SetPtr(buffers.path.ptr(), sizeof(buffers.path));
    req.parms.SetPtr(&parms, sizeof(parms));
    parms.Handle = SHFL_HANDLE_NIL;
    parms.CreateFlags = SHFL_CF_ACT_OPEN_IF_EXISTS | SHFL_CF_ACT_FAIL_IF_NEW | SHFL_CF_ACCESS_READ;
    int rc = VbglR0HGCMCall(client.handle, &req.callInfo, sizeof(req));
    if (RT_SUCCESS(rc) && parms.Handle == SHFL_HANDLE_NIL)
        return parms.Result == SHFL_PATH_NOT_FOUND ? VERR_PATH_NOT_FOUND : VERR_FILE_NOT_FOUND;
    return rc;
}

static int sfRead(VBGLSFCLIENT &client, SHFLROOT root, const SHFLCREATEPARMS &file, Nt4SfReport &report)
{
    if (!RTFS_IS_FILE(file.Info.Attr.fMode))
        return VERR_NOT_A_FILE;
    if (file.Info.cbObject < 0 || (uint64_t)file.Info.cbObject > sizeof(report.data))
        return VERR_TOO_MUCH_DATA;
    const unsigned size = static_cast<unsigned>(file.Info.cbObject);
    while (report.length < size) {
        const unsigned left = size - report.length;
        VBoxSFRead req = {};
        VBGL_HGCM_HDR_INIT(&req.callInfo, client.idClient, SHFL_FN_READ, SHFL_CPARMS_READ);
        req.root.SetUInt32(root);
        req.handle.SetUInt64(file.Handle);
        req.offset.SetUInt64(report.length);
        req.cb.SetUInt32(left);
        req.buffer.SetPtr(report.data + report.length, left);
        req.buffer.type = VMMDevHGCMParmType_LinAddr_Out;
        int rc = VbglR0HGCMCall(client.handle, &req.callInfo, sizeof(req));
        if (RT_FAILURE(rc))
            return rc;
        unsigned got = req.cb.u.value32;
        if (!got || got > left)
            return VERR_READ_ERROR;
        report.length += got;
    }
    return VINF_SUCCESS;
}

static int sfClose(VBGLSFCLIENT &client, SHFLROOT root, SHFLHANDLE file)
{
    VBoxSFClose req = {};
    VBGL_HGCM_HDR_INIT(&req.callInfo, client.idClient, SHFL_FN_CLOSE, SHFL_CPARMS_CLOSE);
    req.root.SetUInt32(root);
    req.handle.SetUInt64(file);
    return VbglR0HGCMCall(client.handle, &req.callInfo, sizeof(req));
}

/* Preserve the first failure, but always release the file, mapping and session. */
static bool sfStep(Nt4SfReport &report, Nt4SfStep step, int rc)
{
    if (RT_FAILURE(rc) && RT_SUCCESS(report.vboxStatus)) {
        report.step = step;
        report.vboxStatus = rc;
    }
    return RT_SUCCESS(rc);
}

extern "C" void nt4sfProbe(Nt4SfReport *report)
{
    VBGLSFCLIENT client = {};
    VBGLSFMAP map = {SHFL_ROOT_NIL};
    if (!sfStep(*report, SF_CONNECT, VbglR0SfConnect(&client)))
        return;
    SfBuffers *buffers = static_cast<SfBuffers *>(nt4sfAlloc(sizeof(SfBuffers)));
    if (buffers) {
        buffers->share.set("shared");
        buffers->path.set(NT4SF_FILE);
        buffers->file = {};
        if (sfStep(*report, SF_MAP, VbglR0SfMapFolder(&client, buffers->share.ptr(), &map))) {
            if (sfStep(*report, SF_OPEN, sfOpen(client, map.root, *buffers))) {
                sfStep(*report, SF_READ, sfRead(client, map.root, buffers->file, *report));
                sfStep(*report, SF_CLOSE, sfClose(client, map.root, buffers->file.Handle));
            }
            sfStep(*report, SF_UNMAP, VbglR0SfUnmapFolder(&client, &map));
        }
        nt4sfFree(buffers);
    } else
        sfStep(*report, SF_MAP, VERR_NO_MEMORY);
    sfStep(*report, SF_DISCONNECT, VbglR0HGCMDisconnect(client.handle, client.idClient));
    if (RT_SUCCESS(report->vboxStatus))
        report->step = SF_DONE;
}
