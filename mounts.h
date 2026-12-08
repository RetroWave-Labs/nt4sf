/*
 * SPDX-FileCopyrightText: 2026 Gianluigi Tiesi <sherpya@gmail.com>
 * SPDX-License-Identifier: MIT
 */

/* $Id$ */
/** @file Win32 helpers for the NT 4 shared drive launcher and checker. */
#ifndef NT4SF_MOUNTS_H
#define NT4SF_MOUNTS_H

#include <windows.h>

static BOOL nt4sfIsDrive(char letter)
{
    char drive[] = "X:";
    char expected[] = "\\Device\\Nt4SfDriveX";
    char target[MAX_PATH];
    drive[0] = letter;
    expected[sizeof(expected) - 2] = letter;
    return QueryDosDeviceA(drive, target, sizeof(target)) && !lstrcmpiA(target, expected);
}

static inline const char *nt4sfArguments(void)
{
    const char *args = GetCommandLineA();
    while (*args == ' ' || *args == '\t')
        ++args;
    BOOL quoted = FALSE;
    while (*args && (quoted || (*args != ' ' && *args != '\t'))) {
        if (*args == '"')
            quoted = !quoted;
        ++args;
    }
    while (*args == ' ' || *args == '\t')
        ++args;
    return args;
}

#endif
