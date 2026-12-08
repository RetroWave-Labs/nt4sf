/*
 * SPDX-FileCopyrightText: 2026 Gianluigi Tiesi <sherpya@gmail.com>
 * SPDX-License-Identifier: MIT
 */

/* Launch the probe once using the documented Service Control Manager APIs. */
#include <windows.h>
#include "probe.h"

#ifdef NT4SF_MOUNT
#define SERVICE_NAME "Nt4SfDrive"
#define SOURCE_NAME "NT4DRIVE.SYS"
#define SERVICE_TITLE "NT4 VirtualBox shared drive"
#define SERVICE_KIND SERVICE_FILE_SYSTEM_DRIVER
#define DRIVER_SUFFIX "\\drivers\\NT4DRIVE.SYS"
#else
#define SERVICE_NAME NT4SF_SERVICE
#define SOURCE_NAME "NT4SF.SYS"
#define SERVICE_TITLE "NT4 Shared Folders read probe"
#define SERVICE_KIND SERVICE_KERNEL_DRIVER
#define DRIVER_SUFFIX "\\drivers\\NT4SFPRB.SYS"
#endif
#define SERVICE_KEY "SYSTEM\\CurrentControlSet\\Services\\" SERVICE_NAME
static const char imagePath[] = "\\SystemRoot\\System32" DRIVER_SUFFIX;

static void print(const char *text)
{
    DWORD written;
    WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), text, lstrlenA(text), &written, NULL);
}

static void errorCode(const char *what, DWORD code)
{
    char line[160];
    wsprintfA(line, "%s (Win32 %lu)\r\n", what, code);
    print(line);
}

#ifdef NT4SF_MOUNT
#include "mounts.h"

static void listDrives(void)
{
    char root[] = "X:\\";
    BOOL found = FALSE;
    for (char letter = 'A'; letter <= 'Z'; ++letter) {
        if (!nt4sfIsDrive(letter))
            continue;
        char label[260] = "";
        root[0] = letter;
        GetVolumeInformationA(root, label, sizeof(label), NULL, NULL, NULL, NULL, 0);
        print(root);
        print("  ");
        print(label);
        print("\r\n");
        found = TRUE;
    }
    if (!found)
        print("No shared drives mounted. Check Auto-mount and available letters, then restart Windows.\r\n");
}
#endif

#if defined(NT4SF_MOUNT) && !defined(NT4SF_BOOT)
static int runShell(void)
{
    char cmd[MAX_PATH];
    DWORD n = GetSystemDirectoryA(cmd, sizeof(cmd));
    if (!n || n > sizeof(cmd) - sizeof("\\cmd.exe"))
        return 1;
    lstrcpyA(cmd + n, "\\cmd.exe");
    STARTUPINFOA startup = {0};
    PROCESS_INFORMATION process;
    startup.cb = sizeof(startup);
    listDrives();
    print("Type exit to release the shared drives. Close files and Explorer windows using them first.\r\n");
    if (!CreateProcessA(cmd, NULL, NULL, NULL, TRUE, 0, NULL, NULL, &startup, &process)) {
        errorCode("Start cmd.exe", GetLastError());
        return 1;
    }
    CloseHandle(process.hThread);
    DWORD wait = WaitForSingleObject(process.hProcess, INFINITE);
    CloseHandle(process.hProcess);
    return wait == WAIT_OBJECT_0 ? 0 : 1;
}
#elif !defined(NT4SF_BOOT)
static int readReport(BOOL started)
{
    static const char *const steps[] = {"connect", "map shared", "open " NT4SF_FILE, "read",
                                        "close",   "unmap",      "disconnect",       "done"};
    struct Nt4SfReport report;
    DWORD size = sizeof(report), type = 0, written;
    HKEY key;
    LONG err = RegOpenKeyExA(HKEY_LOCAL_MACHINE, SERVICE_KEY, 0, KEY_QUERY_VALUE, &key);
    if (err == ERROR_SUCCESS) {
        err = RegQueryValueExA(key, NT4SF_RESULT, NULL, &type, (BYTE *)&report, &size);
        RegCloseKey(key);
    }
    if (err != ERROR_SUCCESS) {
        if (started || err != ERROR_FILE_NOT_FOUND)
            errorCode("Read driver report", err);
        else
            print("Driver did not publish a report.\r\n");
        return 1;
    }
    if (size != sizeof(report) || type != REG_BINARY || report.step > SF_DONE || report.length > sizeof(report.data)) {
        print("Invalid driver report\r\n");
        return 1;
    }
    if (report.step != SF_DONE || report.ntStatus < 0 || report.vboxStatus < 0) {
        char line[180];
        wsprintfA(line, "Failed at %s: VBox rc=%d, NTSTATUS=0x%08lx\r\n", steps[report.step], report.vboxStatus,
                  (unsigned long)report.ntStatus);
        print(line);
        return 1;
    }
    char line[90];
    wsprintfA(line, "Read %u bytes from shared\\%s\r\n", report.length, NT4SF_FILE);
    print(line);
    if (!WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), report.data, report.length, &written, NULL) ||
        written != report.length)
        return 1;
    print("\r\n");
    return 0;
}

#endif

static LONG setDriverImagePath(void)
{
    HKEY key;
    LONG err = RegOpenKeyExA(HKEY_LOCAL_MACHINE, SERVICE_KEY, 0, KEY_SET_VALUE, &key);
    if (err == ERROR_SUCCESS) {
        /* Match the NT 4 workaround in VBoxGuestAdditionsNT4.nsh. */
        err = RegSetValueExA(key, "ImagePath", 0, REG_SZ, (const BYTE *)imagePath, sizeof(imagePath));
        RegCloseKey(key);
    }
    return err;
}

#ifndef NT4SF_BOOT
static int startDriver(SC_HANDLE service, BOOL *canRemove)
{
    LONG err = setDriverImagePath();
    if (err != ERROR_SUCCESS) {
        errorCode("Set driver ImagePath", err);
        return 1;
    }
    print("ImagePath = ");
    print(imagePath);
    print("\r\n");
    BOOL started = StartServiceA(service, 0, NULL);
    if (!started)
        errorCode("StartService", GetLastError());
#ifdef NT4SF_MOUNT
    int result = started ? runShell() : 1;
#else
    int result = readReport(started);
#endif
    if (started) {
        SERVICE_STATUS status;
        if (!ControlService(service, SERVICE_CONTROL_STOP, &status)) {
            errorCode("ControlService(STOP)", GetLastError());
            *canRemove = FALSE;
            result = 1;
        }
    } else
        result = 1;
    return result;
}

#endif

static int driverPaths(char *source, char *local)
{
    DWORD length = GetModuleFileNameA(NULL, source, MAX_PATH);
    if (!length || length >= MAX_PATH) {
        errorCode("Locate executable", length ? ERROR_FILENAME_EXCED_RANGE : GetLastError());
        return 1;
    }
    char *file = source + length;
    while (file > source && file[-1] != '\\')
        --file;
    if (file == source || (size_t)(file - source) + sizeof(SOURCE_NAME) > MAX_PATH) {
        print("Invalid executable path\r\n");
        return 1;
    }
    lstrcpyA(file, SOURCE_NAME);
    length = GetSystemDirectoryA(local, MAX_PATH);
    if (!length || length > MAX_PATH - sizeof(DRIVER_SUFFIX)) {
        errorCode("Locate system drivers directory", length ? ERROR_FILENAME_EXCED_RANGE : GetLastError());
        return 1;
    }
    lstrcpyA(local + length, DRIVER_SUFFIX);

    return 0;
}

#ifndef NT4SF_BOOT
static int run(void)
{
    char source[MAX_PATH], local[MAX_PATH];
    if (driverPaths(source, local))
        return 1;
    SC_HANDLE scm = OpenSCManagerA(NULL, NULL, SC_MANAGER_CREATE_SERVICE);
    if (!scm) {
        errorCode("OpenSCManager (run as Administrator)", GetLastError());
        return 1;
    }
    SC_HANDLE service =
        CreateServiceA(scm, SERVICE_NAME, SERVICE_TITLE, SERVICE_START | SERVICE_STOP | SERVICE_QUERY_STATUS | DELETE,
                       SERVICE_KIND, SERVICE_DEMAND_START, SERVICE_ERROR_NORMAL, local, NULL, NULL, NULL, NULL, NULL);
    if (!service) {
        errorCode("CreateService", GetLastError());
        CloseServiceHandle(scm);
        return 1;
    }
    int result = 1;
    print("Copy ");
    print(source);
    print(" -> ");
    print(local);
    print("\r\n");
    BOOL canRemove = TRUE;
    BOOL copied = CopyFileA(source, local, TRUE);
    if (!copied)
        errorCode("Copy driver (destination must be unused)", GetLastError());
    else
        result = startDriver(service, &canRemove);
    if (!canRemove)
        print("Driver still active. Service and local driver retained for cleanup.\r\n");
    else if (!DeleteService(service)) {
        errorCode("DeleteService", GetLastError());
        canRemove = FALSE;
        result = 1;
    }
    CloseServiceHandle(service);
    CloseServiceHandle(scm);
    if (copied && canRemove) {
        /* CopyFile preserves the CD file's read-only attribute. */
        if (!SetFileAttributesA(local, FILE_ATTRIBUTE_NORMAL) || !DeleteFileA(local)) {
            errorCode("Remove local driver copy", GetLastError());
            result = 1;
        }
    }
    return result;
}

#else

static const DWORD ownerTag = 0x4e345346;

static LONG ownerRecord(BOOL create)
{
    HKEY key;
    LONG err = RegOpenKeyExA(HKEY_LOCAL_MACHINE, SERVICE_KEY, 0, create ? KEY_SET_VALUE : KEY_QUERY_VALUE, &key);
    if (err != ERROR_SUCCESS)
        return err;
    if (create)
        err = RegSetValueExA(key, "Nt4SfInstaller", 0, REG_DWORD, (const BYTE *)&ownerTag, sizeof(ownerTag));
    else {
        DWORD type, value = 0, size = sizeof(value);
        err = RegQueryValueExA(key, "Nt4SfInstaller", NULL, &type, (BYTE *)&value, &size);
        if (!err && (type != REG_DWORD || value != ownerTag || size != sizeof(value)))
            err = ERROR_INVALID_DATA;
        if (!err) {
            char path[MAX_PATH];
            size = sizeof(path);
            err = RegQueryValueExA(key, "ImagePath", NULL, &type, (BYTE *)path, &size);
            if (!err && ((type != REG_SZ && type != REG_EXPAND_SZ) || size != sizeof(imagePath) ||
                         path[size - 1] != 0 || lstrcmpiA(path, imagePath)))
                err = ERROR_INVALID_DATA;
        }
    }
    RegCloseKey(key);
    return err;
}

/* On removal the service stays identifiable until its own file has been removed.
   A retry can finish either step after a previous stop or deletion failed. */
static BOOL removeImage(const char *local)
{
    DWORD attrs = GetFileAttributesA(local);
    if (attrs == INVALID_FILE_ATTRIBUTES)
        return GetLastError() == ERROR_FILE_NOT_FOUND;
    if ((attrs & FILE_ATTRIBUTE_READONLY) && !SetFileAttributesA(local, attrs & ~FILE_ATTRIBUTE_READONLY))
        return FALSE;
    return DeleteFileA(local);
}

static BOOL stopOwned(SC_HANDLE service)
{
    SERVICE_STATUS status;
    DWORD start = GetTickCount();
    do {
        if (!QueryServiceStatus(service, &status))
            return FALSE;
        if (status.dwCurrentState == SERVICE_STOPPED)
            return TRUE;
        if (status.dwCurrentState == SERVICE_RUNNING) {
            if (!ControlService(service, SERVICE_CONTROL_STOP, &status))
                return FALSE;
        } else if (status.dwCurrentState != SERVICE_STOP_PENDING && status.dwCurrentState != SERVICE_START_PENDING) {
            SetLastError(ERROR_SERVICE_CANNOT_ACCEPT_CTRL);
            return FALSE;
        }
        Sleep(100);
    } while (GetTickCount() - start < 10000);
    SetLastError(ERROR_SERVICE_REQUEST_TIMEOUT);
    return FALSE;
}

static BOOL configureStart(SC_HANDLE service, DWORD start)
{
    return ChangeServiceConfigA(service, SERVICE_NO_CHANGE, start, SERVICE_ERROR_IGNORE, NULL, NULL, NULL, NULL, NULL,
                                NULL, NULL);
}

static DWORD sameImage(const char *source, const char *local, BOOL *same)
{
    static BYTE a[4096], b[4096];
    HANDLE src = CreateFileA(source, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    if (src == INVALID_HANDLE_VALUE)
        return GetLastError();
    HANDLE dst = CreateFileA(local, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    DWORD err = ERROR_SUCCESS;
    *same = FALSE;
    if (dst == INVALID_HANDLE_VALUE)
        err = GetLastError();
    else {
        for (;;) {
            DWORD na, nb;
            if (!ReadFile(src, a, sizeof(a), &na, NULL) || !ReadFile(dst, b, sizeof(b), &nb, NULL)) {
                err = GetLastError();
                break;
            }
            if (na != nb)
                break;
            DWORD i = 0;
            while (i < na && a[i] == b[i])
                ++i;
            if (i < na)
                break;
            if (!na) {
                *same = TRUE;
                break;
            }
        }
        CloseHandle(dst);
    }
    CloseHandle(src);
    return err;
}

/* Stage and back up on the same volume before stopping the old service.
   Replace the image by rename so its configured path always exists. */
static BOOL upgradeDriver(SC_HANDLE service, const char *source, const char *local, BOOL wasRunning)
{
    char staged[MAX_PATH], backup[MAX_PATH];
    if ((unsigned)lstrlenA(local) + sizeof(".bak") > MAX_PATH) {
        errorCode("Stage update", ERROR_FILENAME_EXCED_RANGE);
        return FALSE;
    }
    lstrcatA(lstrcpyA(staged, local), ".new");
    lstrcatA(lstrcpyA(backup, local), ".bak");
    if (!CopyFileA(source, staged, TRUE)) {
        errorCode("Stage new driver", GetLastError());
        return FALSE;
    }
    BOOL ok = FALSE, backedUp = FALSE, replaced = FALSE, stopped = FALSE;
    DWORD attrs = GetFileAttributesA(local);
    if (attrs == INVALID_FILE_ATTRIBUTES)
        errorCode("Read driver attributes", GetLastError());
    else if (!CopyFileA(local, backup, TRUE))
        errorCode("Back up installed driver", GetLastError());
    else {
        backedUp = TRUE;
        if (!stopOwned(service))
            errorCode("Stop installed driver (close files on the shared drives)", GetLastError());
        else {
            stopped = TRUE;
            if ((attrs & FILE_ATTRIBUTE_READONLY) && !SetFileAttributesA(local, attrs & ~FILE_ATTRIBUTE_READONLY))
                errorCode("Prepare installed driver", GetLastError());
            else if (!SetFileAttributesA(staged, FILE_ATTRIBUTE_NORMAL) ||
                     !MoveFileExA(staged, local, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
                errorCode("Replace installed driver", GetLastError());
            else {
                replaced = TRUE;
                if (!StartServiceA(service, 0, NULL))
                    errorCode("Start updated driver", GetLastError());
                else if (configureStart(service, SERVICE_AUTO_START))
                    ok = TRUE;
                else {
                    errorCode("Enable automatic start", GetLastError());
                    if (!stopOwned(service)) {
                        errorCode("Stop updated driver for rollback", GetLastError());
                        print("Previous driver retained at ");
                        print(backup);
                        print("\r\n");
                        return FALSE;
                    }
                }
            }
        }
    }
    if (!ok && stopped) {
        if (replaced && !MoveFileExA(backup, local, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
            errorCode("Restore installed driver", GetLastError());
            print("Previous driver retained at ");
            print(backup);
            print("\r\n");
            backedUp = FALSE;
        } else {
            if (!SetFileAttributesA(local, attrs))
                errorCode("Restore driver attributes", GetLastError());
            if (wasRunning && !StartServiceA(service, 0, NULL))
                errorCode("Restart previous driver", GetLastError());
        }
    }
    if (!replaced && !removeImage(staged))
        errorCode("Remove staged driver", GetLastError());
    if (backedUp && !removeImage(backup))
        errorCode("Remove driver backup", GetLastError());
    return ok;
}

static BOOL startOrUpgrade(SC_HANDLE service, const char *source, const char *local)
{
    SERVICE_STATUS state;
    if (!QueryServiceStatus(service, &state)) {
        errorCode("Query installed service", GetLastError());
        return FALSE;
    }
    if (state.dwServiceType != SERVICE_FILE_SYSTEM_DRIVER) {
        errorCode("Unexpected service type", ERROR_INVALID_DATA);
        return FALSE;
    }
    if (state.dwCurrentState != SERVICE_RUNNING && state.dwCurrentState != SERVICE_STOPPED) {
        errorCode("Service is changing state", ERROR_SERVICE_CANNOT_ACCEPT_CTRL);
        return FALSE;
    }
    BOOL same = FALSE;
    DWORD err = sameImage(source, local, &same);
    if (err) {
        errorCode("Compare installed driver", err);
        return FALSE;
    }
    if (!same) {
        if (!upgradeDriver(service, source, local, state.dwCurrentState == SERVICE_RUNNING))
            return FALSE;
    } else {
        if (state.dwCurrentState == SERVICE_STOPPED && !StartServiceA(service, 0, NULL)) {
            errorCode("Start installed driver", GetLastError());
            return FALSE;
        }
        if (!configureStart(service, SERVICE_AUTO_START)) {
            errorCode("Enable automatic start", GetLastError());
            return FALSE;
        }
    }
    print("Nt4SfDrive is installed and running.\r\n");
    return TRUE;
}

static int installBoot(SC_HANDLE scm, const char *source, const char *local)
{
    const char dependencies[] = "VBoxGuest\0";
    DWORD rights = SERVICE_QUERY_STATUS | SERVICE_CHANGE_CONFIG | SERVICE_START | SERVICE_STOP | DELETE;
    SC_HANDLE service = CreateServiceA(scm, SERVICE_NAME, SERVICE_TITLE, rights, SERVICE_KIND, SERVICE_DEMAND_START,
                                       SERVICE_ERROR_IGNORE, local, NULL, NULL, dependencies, NULL, NULL);
    if (!service) {
        DWORD err = GetLastError();
        if (err == ERROR_SERVICE_EXISTS && ownerRecord(FALSE) == ERROR_SUCCESS) {
            service = OpenServiceA(scm, SERVICE_NAME, rights);
            if (!service) {
                errorCode("Open installed service", GetLastError());
                return 1;
            }
            BOOL ok = startOrUpgrade(service, source, local);
            CloseServiceHandle(service);
            return ok ? 0 : 1;
        }
        errorCode("Create service (close any manual mount first)", err);
        return 1;
    }
    BOOL copied = FALSE, started = FALSE, rollback = TRUE;
    copied = CopyFileA(source, local, TRUE);
    if (!copied)
        errorCode("Copy driver (destination must be unused)", GetLastError());
    else {
        LONG err = setDriverImagePath();
        if (!err)
            err = ownerRecord(TRUE);
        if (err)
            errorCode("Set driver configuration", err);
        else if (!(started = StartServiceA(service, 0, NULL)))
            errorCode("Start Nt4SfDrive", GetLastError());
        else if (!configureStart(service, SERVICE_AUTO_START))
            errorCode("Enable automatic start", GetLastError());
        else {
            print("Nt4SfDrive will start automatically after VBoxGuest at boot.\r\n");
            rollback = FALSE;
        }
    }
    if (rollback) {
        if (started && !stopOwned(service))
            errorCode("Rollback: stop service", GetLastError());
        else if (copied && !removeImage(local))
            errorCode("Rollback: remove driver", GetLastError());
        else if (!DeleteService(service))
            errorCode("Rollback: remove service", GetLastError());
    }
    CloseServiceHandle(service);
    return rollback ? 1 : 0;
}

static int removeBoot(SC_HANDLE scm, const char *local)
{
    SC_HANDLE service =
        OpenServiceA(scm, SERVICE_NAME, SERVICE_QUERY_STATUS | SERVICE_STOP | SERVICE_CHANGE_CONFIG | DELETE);
    if (!service) {
        DWORD err = GetLastError();
        if (err == ERROR_SERVICE_DOES_NOT_EXIST) {
            print("Nt4SfDrive is not installed.\r\n");
            return 0;
        }
        errorCode("Open installed service", err);
        return 1;
    }
    int result = 1;
    LONG err = ownerRecord(FALSE);
    if (err)
        errorCode("Verify installed driver (close any manual mount first)", err);
    else if (!stopOwned(service))
        errorCode("Stop driver (close files on the shared drives)", GetLastError());
    else if (!configureStart(service, SERVICE_DEMAND_START))
        errorCode("Disable automatic start", GetLastError());
    else if (!removeImage(local))
        errorCode("Remove installed driver", GetLastError());
    else if (!DeleteService(service))
        errorCode("Remove service", GetLastError());
    else {
        print("Unmounted and removed Nt4SfDrive.\r\n");
        result = 0;
    }
    CloseServiceHandle(service);
    return result;
}

static int run(void)
{
    const char *args = nt4sfArguments();
    if (*args == '/')
        ++args;
    BOOL install = !lstrcmpiA(args, "install");
    if (!install && lstrcmpiA(args, "remove")) {
        print("Usage: NT4BOOT install | remove\r\n");
        return 1;
    }
    char source[MAX_PATH], local[MAX_PATH];
    if (driverPaths(source, local))
        return 1;
    SC_HANDLE scm = OpenSCManagerA(NULL, NULL, SC_MANAGER_CONNECT | (install ? SC_MANAGER_CREATE_SERVICE : 0));
    if (!scm) {
        errorCode("OpenSCManager (run as Administrator)", GetLastError());
        return 1;
    }
    HANDLE lock = CreateMutexA(NULL, FALSE, "Nt4SfBootInstaller");
    int result = 1;
    if (!lock)
        errorCode("Open installer mutex", GetLastError());
    else {
        DWORD wait = WaitForSingleObject(lock, 15000);
        if (wait == WAIT_OBJECT_0 || wait == WAIT_ABANDONED) {
            result = install ? installBoot(scm, source, local) : removeBoot(scm, local);
            if (!result && install)
                listDrives();
            ReleaseMutex(lock);
        } else
            print("Another installer operation is in progress.\r\n");
        CloseHandle(lock);
    }
    CloseServiceHandle(scm);
    return result;
}

#endif

void WINAPI entry(void)
{
    ExitProcess(run());
}
