/*
 * SPDX-FileCopyrightText: 2026 Gianluigi Tiesi <sherpya@gmail.com>
 * SPDX-License-Identifier: MIT
 */

/* Exercise the normal Win32 file APIs on the mounted NT 4 volume. */
#include <windows.h>
#include "mounts.h"

static BYTE source[150003], result[sizeof(source)];

static void print(const char *text)
{
    DWORD n;
    WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), text, lstrlenA(text), &n, NULL);
}

static BOOL failed(const char *where, DWORD error)
{
    char line[160];
    wsprintfA(line, "%s (Win32 %lu)\r\n", where, error);
    print(line);
    return FALSE;
}

static BOOL verify(const char *path, DWORD length)
{
    HANDLE f = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (f == INVALID_HANDLE_VALUE)
        return failed("Open for verification", GetLastError());
    DWORD n = 0, end = 0;
    BYTE eof;
    BOOL ok = ReadFile(f, result, sizeof(result), &n, NULL) && ReadFile(f, &eof, 1, &end, NULL);
    if (!ok)
        failed("ReadFile", GetLastError());
    else if (n != length || end)
        ok = failed("Unexpected length or EOF", ERROR_INVALID_DATA);
    else {
        for (DWORD i = 0; i < length; ++i)
            if (source[i] != result[i]) {
                ok = failed("Byte comparison", ERROR_INVALID_DATA);
                break;
            }
    }
    CloseHandle(f);
    return ok;
}

static BOOL checkDirectoryEntries(const char *rootPath, const char *directory)
{
    char pattern[MAX_PATH];
    BOOL root = !directory;
    if (root)
        wsprintfA(pattern, "%s.*", rootPath);
    else
        wsprintfA(pattern, "%s\\*", directory);
    WIN32_FIND_DATAA item;
    HANDLE search = FindFirstFileA(pattern, &item);
    if (search == INVALID_HANDLE_VALUE) {
        DWORD err = GetLastError();
        if (root && (err == ERROR_FILE_NOT_FOUND || err == ERROR_NO_MORE_FILES))
            return TRUE;
        return failed("Start directory listing", err);
    }
    BOOL ok = TRUE;
    unsigned index = 0;
    do {
        BOOL dot = !lstrcmpA(item.cFileName, ".");
        BOOL parent = !lstrcmpA(item.cFileName, "..");
        if (dot != (!root && index == 0) || parent != (!root && index == 1) ||
            ((dot || parent) && !(item.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY))) {
            ok = failed(root ? "Unexpected dot entry at the drive root" : "Subdirectory dot entry order",
                        ERROR_INVALID_DATA);
            break;
        }
        ++index;
    } while (FindNextFileA(search, &item));
    if (ok && GetLastError() != ERROR_NO_MORE_FILES)
        ok = failed("Continue directory listing", GetLastError());
    if (ok && !root && index < 2)
        ok = failed("Missing subdirectory dot entries", ERROR_INVALID_DATA);
    FindClose(search);
    return ok;
}

static int run(void)
{
    const char *args = nt4sfArguments();
    char root[] = "?:\\";
    if (*args) {
        char letter = args[0];
        if (letter >= 'a' && letter <= 'z')
            letter -= 'a' - 'A';
        if (letter < 'A' || letter > 'Z' || args[1] != ':' || args[2]) {
            print("Usage: NT4CHECK [drive:]\r\n");
            return 1;
        }
        root[0] = letter;
    } else {
        unsigned count = 0;
        for (char letter = 'A'; letter <= 'Z'; ++letter) {
            if (!nt4sfIsDrive(letter))
                continue;
            root[0] = letter;
            print(root);
            print("\r\n");
            ++count;
        }
        if (count != 1) {
            print(count ? "Specify the shared drive to test: NT4CHECK drive:\r\n" : "No NT4 shared drives found.\r\n");
            return 1;
        }
    }
    if (!nt4sfIsDrive(root[0])) {
        print("The selected drive is not mounted by this driver.\r\n");
        return 1;
    }
    print("Testing ");
    print(root);
    print("\r\n");
    DWORD flags;
    if (!GetVolumeInformationA(root, NULL, 0, NULL, NULL, &flags, NULL, 0)) {
        failed("Query shared volume", GetLastError());
        return 1;
    }
    if (!checkDirectoryEntries(root, NULL))
        return 1;
    char dir[40], original[64], copy[64], saved[64];
    DWORD seed = GetTickCount();
    BOOL created = FALSE;
    for (unsigned i = 0; i < 128; ++i) {
        wsprintfA(dir, "%sN4%06lX.TMP", root, (seed + i) & 0xffffff);
        if (CreateDirectoryA(dir, NULL)) {
            created = TRUE;
            break;
        }
        DWORD err = GetLastError();
        if (err == ERROR_ALREADY_EXISTS || err == ERROR_FILE_EXISTS)
            continue;
        if ((flags & FILE_READ_ONLY_VOLUME) && (err == ERROR_WRITE_PROTECT || err == ERROR_ACCESS_DENIED)) {
            print("PASS: volume reports read-only and refuses directory creation.\r\n");
            return 0;
        }
        failed("Create test directory", err);
        return 1;
    }
    if (!created) {
        failed("No unused test directory name", ERROR_ALREADY_EXISTS);
        return 1;
    }
    wsprintfA(original, "%s\\SOURCE.BIN", dir);
    wsprintfA(copy, "%s\\COPY.BIN", dir);
    wsprintfA(saved, "%s\\SAVED.BIN", dir);
    print("Test directory: ");
    print(dir);
    print("\r\n");
    int rc = 1;
    HANDLE f = INVALID_HANDLE_VALUE;
    BOOL haveOriginal = FALSE, haveCopy = FALSE, haveSaved = FALSE;
    DWORD n;
    if (flags & FILE_READ_ONLY_VOLUME) {
        failed("Writable directory on a read-only volume", ERROR_INVALID_DATA);
        goto out;
    }
    for (unsigned i = 0; i < sizeof(source); ++i)
        source[i] = (BYTE)(i * 11U + 23);
    f = CreateFileA(original, GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
    if (f == INVALID_HANDLE_VALUE) {
        failed("Create file", GetLastError());
        goto out;
    }
    haveOriginal = TRUE;
    if (!WriteFile(f, source, sizeof(source), &n, NULL) || !FlushFileBuffers(f)) {
        failed("Write or flush", GetLastError());
        goto out;
    }
    if (n != sizeof(source)) {
        failed("Short write", ERROR_WRITE_FAULT);
        goto out;
    }
    CloseHandle(f);
    f = INVALID_HANDLE_VALUE;
    if (!checkDirectoryEntries(root, dir))
        goto out;
    if (!verify(original, sizeof(source)))
        goto out;
    if (!CopyFileA(original, copy, TRUE)) {
        failed("CopyFile", GetLastError());
        goto out;
    }
    haveCopy = TRUE;
    if (!verify(copy, sizeof(source)))
        goto out;
    f = CreateFileA(original, GENERIC_WRITE, 0, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (f == INVALID_HANDLE_VALUE) {
        failed("Open for truncation", GetLastError());
        goto out;
    }
    if (SetFilePointer(f, 19, NULL, FILE_BEGIN) != 19 || !SetEndOfFile(f)) {
        failed("Truncate", GetLastError());
        goto out;
    }
    CloseHandle(f);
    f = INVALID_HANDLE_VALUE;
    f = CreateFileA(original, FILE_APPEND_DATA, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (f == INVALID_HANDLE_VALUE) {
        failed("Open for append", GetLastError());
        goto out;
    }
    if (!WriteFile(f, source + 19, 5, &n, NULL)) {
        failed("Append", GetLastError());
        goto out;
    }
    if (n != 5) {
        failed("Short append", ERROR_WRITE_FAULT);
        goto out;
    }
    CloseHandle(f);
    f = INVALID_HANDLE_VALUE;
    if (!MoveFileA(copy, saved)) {
        failed("Rename", GetLastError());
        goto out;
    }
    haveCopy = FALSE;
    haveSaved = TRUE;
    if (!MoveFileExA(original, saved, MOVEFILE_REPLACE_EXISTING)) {
        failed("Replace via rename", GetLastError());
        goto out;
    }
    haveOriginal = FALSE;
    if (verify(saved, 24))
        rc = 0;
out:
    if (f != INVALID_HANDLE_VALUE)
        CloseHandle(f);
    if (haveOriginal && !DeleteFileA(original)) {
        failed("Delete SOURCE.BIN", GetLastError());
        rc = 1;
    }
    if (haveCopy && !DeleteFileA(copy)) {
        failed("Delete COPY.BIN", GetLastError());
        rc = 1;
    }
    if (haveSaved && !DeleteFileA(saved)) {
        failed("Delete SAVED.BIN", GetLastError());
        rc = 1;
    }
    if (!RemoveDirectoryA(dir)) {
        failed("Remove test directory", GetLastError());
        rc = 1;
    }
    if (!rc)
        print("PASS: directory entries, binary copy, flush, truncate, append, rename, replace and delete.\r\n");
    return rc;
}

void WINAPI entry(void)
{
    ExitProcess(run());
}
