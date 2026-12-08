/*
 * SPDX-FileCopyrightText: 2026 Gianluigi Tiesi <sherpya@gmail.com>
 * SPDX-License-Identifier: MIT
 */

/* Shared between the demand-start NT 4 driver and its test runner. */
#ifndef NT4SF_PROBE_H
#define NT4SF_PROBE_H

#define NT4SF_SERVICE "Nt4SfProbe"
#define NT4SF_RESULT "ProbeResult"
#define NT4SF_FILE "nt4sf-test.txt"
#define NT4SF_MAX_BYTES 512

enum Nt4SfStep { SF_CONNECT, SF_MAP, SF_OPEN, SF_READ, SF_CLOSE, SF_UNMAP, SF_DISCONNECT, SF_DONE };

struct Nt4SfReport {
    unsigned step;
    int vboxStatus;
    long ntStatus;
    unsigned length;
    unsigned char data[NT4SF_MAX_BYTES];
};

#ifdef __cplusplus
extern "C" {
#endif
/* All transport calls run synchronously in DriverEntry, in the system process. */
long nt4sfTransportStatus(void);
long nt4sfOpen(void **device);
long nt4sfIoctl(void *device, unsigned code, void *buffer, unsigned inSize, unsigned outSize);
void nt4sfClose(void *device);
void *nt4sfAlloc(unsigned size);
void nt4sfFree(void *buffer);
void nt4sfProbe(struct Nt4SfReport *report);
#ifdef __cplusplus
}
#endif
#endif
