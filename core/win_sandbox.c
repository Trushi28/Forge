/* win_sandbox.c: the worker plugin sandbox on Windows (see core/sandbox.h).
 *
 * Each worker runs in an AppContainer of its own with no capabilities: no
 * network (loopback included), and no file the user can open unless it
 * grants the container, which Forge never does. The worker's .exe is copied
 * into the container's own folder and started from there, with a private
 * Temp folder beside it, so no ACL on the user's files is ever changed. The
 * environment is rebuilt from nothing (SystemRoot, PATH, the temp folder).
 *
 * A job object adds the limits: 512 MiB of memory and 30 s of CPU time, one
 * process (no children), no clipboard or desktop, no error dialogs, and the
 * worker dies with the job when Forge closes it or exits.
 *
 * The container profile, and with it the copy and the temp folder, is
 * deleted when the worker has ended (win_sandbox_release). */
#ifdef _WIN32
#include "win_proc.h"
#include <windows.h>
#include <objbase.h>
#include <sddl.h>
#include <userenv.h>
#include <errno.h>
#include <io.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <wchar.h>

#define SANDBOX_MEMORY (512ull * 1024u * 1024u)
#define SANDBOX_CPU_100NS (30ll * 10000000ll)
#define SANDBOX_MAX 64
#define ENV_CAP 4096

static struct { pid_t pid; wchar_t name[64]; } g_live[SANDBOX_MAX];

static void set_err(char *err, size_t cap, const char *what, unsigned long code) {
    if (err && cap) snprintf(err, cap, "%s (0x%08lx)", what, code);
}

/* One container per worker file: "forge.worker." and a hash of its path. */
static void container_name(const char *key, wchar_t out[64]) {
    unsigned long long h = 1469598103934665603ull;
    for (const unsigned char *p = (const unsigned char *)key; *p; p++) {
        h ^= *p;
        h *= 1099511628211ull;
    }
    swprintf(out, 64, L"forge.worker.%016llx", h);
}

/* The container's SID (FreeSid it) and folder (...\Packages\NAME\AC), made
   if it does not exist yet. */
static bool container_open(const wchar_t *name, PSID *sid, wchar_t *folder, size_t cap,
                           char *err, size_t err_cap) {
    *sid = NULL;
    HRESULT hr = CreateAppContainerProfile(name, L"Forge worker", L"Sandbox of a Forge worker plugin",
                                           NULL, 0, sid);
    if (hr == HRESULT_FROM_WIN32(ERROR_ALREADY_EXISTS))
        hr = DeriveAppContainerSidFromAppContainerName(name, sid);
    if (FAILED(hr)) {
        set_err(err, err_cap, "cannot create an AppContainer", (unsigned long)hr);
        return false;
    }
    LPWSTR sid_text = NULL;
    PWSTR path = NULL;
    if (!ConvertSidToStringSidW(*sid, &sid_text)) {
        set_err(err, err_cap, "cannot name the AppContainer", GetLastError());
        FreeSid(*sid);
        return false;
    }
    hr = GetAppContainerFolderPath(sid_text, &path);
    LocalFree(sid_text);
    if (FAILED(hr) || !path || wcslen(path) + 32 >= cap) {
        set_err(err, err_cap, "cannot find the AppContainer's folder", (unsigned long)hr);
        if (path) CoTaskMemFree(path);
        FreeSid(*sid);
        return false;
    }
    swprintf(folder, cap, L"%ls", path);
    CoTaskMemFree(path);
    return true;
}

static HANDLE make_job(char *err, size_t err_cap) {
    HANDLE job = CreateJobObjectW(NULL, NULL);
    if (!job) {
        set_err(err, err_cap, "cannot create a job object", GetLastError());
        return NULL;
    }
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits;
    memset(&limits, 0, sizeof limits);
    limits.BasicLimitInformation.LimitFlags =
        JOB_OBJECT_LIMIT_PROCESS_MEMORY | JOB_OBJECT_LIMIT_PROCESS_TIME |
        JOB_OBJECT_LIMIT_ACTIVE_PROCESS | JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE |
        JOB_OBJECT_LIMIT_DIE_ON_UNHANDLED_EXCEPTION;
    limits.BasicLimitInformation.PerProcessUserTimeLimit.QuadPart = SANDBOX_CPU_100NS;
    limits.BasicLimitInformation.ActiveProcessLimit = 1;
    limits.ProcessMemoryLimit = (SIZE_T)SANDBOX_MEMORY;
    JOBOBJECT_BASIC_UI_RESTRICTIONS ui;
    ui.UIRestrictionsClass = JOB_OBJECT_UILIMIT_DESKTOP | JOB_OBJECT_UILIMIT_DISPLAYSETTINGS |
                             JOB_OBJECT_UILIMIT_EXITWINDOWS | JOB_OBJECT_UILIMIT_GLOBALATOMS |
                             JOB_OBJECT_UILIMIT_HANDLES | JOB_OBJECT_UILIMIT_READCLIPBOARD |
                             JOB_OBJECT_UILIMIT_SYSTEMPARAMETERS | JOB_OBJECT_UILIMIT_WRITECLIPBOARD;
    if (!SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof limits) ||
        !SetInformationJobObject(job, JobObjectBasicUIRestrictions, &ui, sizeof ui)) {
        set_err(err, err_cap, "cannot set the job's limits", GetLastError());
        CloseHandle(job);
        return NULL;
    }
    return job;
}

static HANDLE inheritable(HANDLE h) {
    HANDLE copy = NULL;
    if (!h || h == INVALID_HANDLE_VALUE) return NULL;
    if (!DuplicateHandle(GetCurrentProcess(), h, GetCurrentProcess(), &copy, 0, TRUE, DUPLICATE_SAME_ACCESS))
        return NULL;
    return copy;
}

/* "NAME=VALUE\0...\0\0": only what a program needs to start, and the
   container's own folders under the names programs look for. Windows
   rewrites LOCALAPPDATA, TEMP and TMP for an AppContainer process, and
   refuses to start one (ERROR_ENVVAR_NOT_FOUND) when they are missing. */
static void build_env(wchar_t *out, size_t cap, const wchar_t *folder, const wchar_t *tmp) {
    wchar_t root[MAX_PATH] = L"C:\\Windows", drive[16] = L"C:", data[MAX_PATH] = L"C:\\ProgramData";
    DWORD n = GetEnvironmentVariableW(L"SystemRoot", root, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) wcscpy(root, L"C:\\Windows");
    n = GetEnvironmentVariableW(L"SystemDrive", drive, 16);
    if (n == 0 || n >= 16) wcscpy(drive, L"C:");
    n = GetEnvironmentVariableW(L"ProgramData", data, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) wcscpy(data, L"C:\\ProgramData");
    size_t len = 0;
#define ENV_ADD(...) len += (size_t)swprintf(out + len, cap - len, __VA_ARGS__) + 1
    ENV_ADD(L"APPDATA=%ls", folder);
    ENV_ADD(L"HOME=%ls", tmp);
    ENV_ADD(L"LOCALAPPDATA=%ls", folder);
    ENV_ADD(L"PATH=%ls\\System32;%ls", root, root);
    ENV_ADD(L"ProgramData=%ls", data);
    ENV_ADD(L"SystemDrive=%ls", drive);
    ENV_ADD(L"SystemRoot=%ls", root);
    ENV_ADD(L"TEMP=%ls", tmp);
    ENV_ADD(L"TMP=%ls", tmp);
    ENV_ADD(L"TMPDIR=%ls", tmp);
    ENV_ADD(L"USERPROFILE=%ls", tmp);
    ENV_ADD(L"windir=%ls", root);
#undef ENV_ADD
    out[len] = L'\0';
}

/* Only for the probe's diagnosis: leave one part of the sandbox out. */
#define LEAVE_OUT_CONTAINER 1u
#define LEAVE_OUT_JOB 2u

/* Start exe in the container with the three handles as its stdin, stdout
   and stderr, and put it in a job. Returns the process (running) and job
   (NULL with LEAVE_OUT_JOB).

   The process has no console at all (DETACHED_PROCESS): a worker talks
   through pipes, and a console would need a console host started inside
   the container, which cannot reach the desktop there and fails the
   process at start with STATUS_DLL_INIT_FAILED. */
static bool start_contained(PSID sid, const wchar_t *exe, wchar_t *cmdline, const wchar_t *cwd,
                            const wchar_t *env, HANDLE in, HANDLE out, HANDLE errh, unsigned leave_out,
                            PROCESS_INFORMATION *pi, HANDLE *job_out, char *err, size_t err_cap) {
    HANDLE list[3];
    int count = 0;
    HANDLE std3[3] = {in, out, errh};
    for (int i = 0; i < 3; i++) {
        bool seen = false;
        for (int k = 0; k < count; k++) seen |= list[k] == std3[i];
        if (std3[i] && !seen) list[count++] = std3[i];
    }
    SIZE_T size = 0;
    InitializeProcThreadAttributeList(NULL, 3, 0, &size);
    LPPROC_THREAD_ATTRIBUTE_LIST attrs = (LPPROC_THREAD_ATTRIBUTE_LIST)HeapAlloc(GetProcessHeap(), 0, size);
    SECURITY_CAPABILITIES caps;
    memset(&caps, 0, sizeof caps);
    caps.AppContainerSid = sid;                      /* and no capabilities */
    DWORD child_policy = PROCESS_CREATION_CHILD_PROCESS_RESTRICTED;
    bool ok = attrs && InitializeProcThreadAttributeList(attrs, 3, 0, &size) &&
              UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, list,
                                        (SIZE_T)count * sizeof(HANDLE), NULL, NULL) &&
              ((leave_out & LEAVE_OUT_CONTAINER) ||
               UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_SECURITY_CAPABILITIES, &caps,
                                         sizeof caps, NULL, NULL));
    /* No child processes (Windows 10 1709 and later); the job's one-process
       limit covers older systems. */
    if (ok)
        (void)UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_CHILD_PROCESS_POLICY,
                                        &child_policy, sizeof child_policy, NULL, NULL);
    if (!ok) {
        set_err(err, err_cap, "cannot prepare the AppContainer process", GetLastError());
        if (attrs) HeapFree(GetProcessHeap(), 0, attrs);
        return false;
    }
    STARTUPINFOEXW si;
    memset(&si, 0, sizeof si);
    si.StartupInfo.cb = sizeof si;
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    si.StartupInfo.hStdInput = in;
    si.StartupInfo.hStdOutput = out;
    si.StartupInfo.hStdError = errh;
    si.lpAttributeList = attrs;
    memset(pi, 0, sizeof *pi);
    ok = CreateProcessW(exe, cmdline, NULL, NULL, TRUE,
                        EXTENDED_STARTUPINFO_PRESENT | CREATE_SUSPENDED | DETACHED_PROCESS |
                            CREATE_UNICODE_ENVIRONMENT,
                        (LPVOID)env, cwd, &si.StartupInfo, pi);
    DWORD create_error = ok ? 0 : GetLastError();
    DeleteProcThreadAttributeList(attrs);
    HeapFree(GetProcessHeap(), 0, attrs);
    if (!ok) {
        set_err(err, err_cap, "cannot start a program in the AppContainer", create_error);
        SetLastError(create_error);           /* for the caller, after the calls above */
        return false;
    }
    *job_out = NULL;
    if (leave_out & LEAVE_OUT_JOB) {
        ResumeThread(pi->hThread);
        return true;
    }
    HANDLE job = make_job(err, err_cap);
    if (!job || !AssignProcessToJobObject(job, pi->hProcess)) {
        if (job) {
            set_err(err, err_cap, "cannot put the worker in its job object", GetLastError());
            CloseHandle(job);
        }
        TerminateProcess(pi->hProcess, 1);
        WaitForSingleObject(pi->hProcess, 5000);
        CloseHandle(pi->hThread);
        CloseHandle(pi->hProcess);
        return false;
    }
    ResumeThread(pi->hThread);
    *job_out = job;
    return true;
}

/* Run the probe program and wait for it: 1 and its exit code, 0 if it did
   not finish, -1 if it did not start (GetLastError says why). */
static int probe_run(PSID sid, const wchar_t *exe, const wchar_t *cmdline, const wchar_t *cwd,
                     const wchar_t *env, HANDLE nul, unsigned leave_out, DWORD *code, char *err, size_t cap) {
    wchar_t line[2 * MAX_PATH + 128];        /* CreateProcessW may write to it */
    PROCESS_INFORMATION pi;
    HANDLE job = NULL;
    wcscpy(line, cmdline);
    if (!start_contained(sid, exe, line, cwd, env, nul, nul, nul, leave_out, &pi, &job, err, cap)) return -1;
    int result = 1;
    if (WaitForSingleObject(pi.hProcess, 10000) != WAIT_OBJECT_0) {
        if (job) TerminateJobObject(job, 1);
        else TerminateProcess(pi.hProcess, 1);
        WaitForSingleObject(pi.hProcess, 5000);
        result = 0;
    } else if (!GetExitCodeProcess(pi.hProcess, code)) {
        *code = 0;
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    if (job) CloseHandle(job);
    return result;
}

bool win_sandbox_probe(char *err, size_t cap) {
    /* The check is that the sandbox holds, not only that it starts: cmd.exe
       in the container tries to read a file of ours, which must fail (exit
       7). A system that accepts the calls without enforcing them (Wine, for
       one) gets 1 and no worker runs. */
    wchar_t temp[MAX_PATH], secret[MAX_PATH + 64], root[MAX_PATH], exe[MAX_PATH + 32],
        cmdline[2 * MAX_PATH + 128], folder[MAX_PATH];
    if (!GetTempPathW(MAX_PATH, temp)) {
        set_err(err, cap, "no temp folder", GetLastError());
        return false;
    }
    swprintf(secret, MAX_PATH + 64, L"%lsforge-sandbox-probe-%lu.txt", temp, GetCurrentProcessId());
    HANDLE f = CreateFileW(secret, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_TEMPORARY, NULL);
    if (f == INVALID_HANDLE_VALUE) {
        set_err(err, cap, "cannot write the probe file", GetLastError());
        return false;
    }
    DWORD wrote = 0;
    WriteFile(f, "x", 1, &wrote, NULL);
    CloseHandle(f);

    const wchar_t *name = L"forge.worker.probe";
    PSID sid = NULL;
    bool ok = false;
    if (container_open(name, &sid, folder, MAX_PATH, err, cap)) {
        DWORD n = GetEnvironmentVariableW(L"SystemRoot", root, MAX_PATH);
        if (n == 0 || n >= MAX_PATH) wcscpy(root, L"C:\\Windows");
        swprintf(exe, MAX_PATH + 32, L"%ls\\System32\\cmd.exe", root);
        swprintf(cmdline, 2 * MAX_PATH + 128, L"\"%ls\" /d /c type \"%ls\" && exit 1 || exit 7", exe, secret);
        wchar_t tmp[MAX_PATH + 16], env[ENV_CAP];
        swprintf(tmp, MAX_PATH + 16, L"%ls\\Temp", folder);
        CreateDirectoryW(tmp, NULL);
        build_env(env, ENV_CAP, folder, tmp);
        SECURITY_ATTRIBUTES sa = {sizeof sa, NULL, TRUE};
        HANDLE nul = CreateFileW(L"NUL", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                 &sa, OPEN_EXISTING, 0, NULL);
        DWORD code = 0;
        int run = -1;
        if (nul == INVALID_HANDLE_VALUE) set_err(err, cap, "cannot open NUL", GetLastError());
        else run = probe_run(sid, exe, cmdline, tmp, env, nul, 0, &code, err, cap);
        if (run == 1 && code == 7) {
            ok = true;
        } else if (run == 1 && code == 1) {
            set_err(err, cap, "this system starts AppContainers without enforcing them", 0);
        } else if (run == 0) {
            set_err(err, cap, "the sandbox probe did not finish", 0);
        } else if (run == 1 || GetLastError() == ERROR_ENVVAR_NOT_FOUND) {
            /* It started but died, or would not start: run it again with one
               part of the sandbox left out, only to name the part at fault.
               No worker ever runs like this. */
            DWORD failed = run == 1 ? code : ERROR_ENVVAR_NOT_FOUND, c2 = 0, c3 = 0;
            char ignored[200];
            int no_job = probe_run(sid, exe, cmdline, tmp, env, nul, LEAVE_OUT_JOB, &c2, ignored, sizeof ignored);
            int no_box = probe_run(sid, exe, cmdline, tmp, env, nul, LEAVE_OUT_CONTAINER, &c3, ignored,
                                   sizeof ignored);
            const char *why = no_job == 1 && (c2 == 7 || c2 == 1)
                                  ? "the job object's limits stop the program in the AppContainer"
                              : no_box == 1 && (c3 == 7 || c3 == 1)
                                  ? "a program does not start in an AppContainer here"
                                  : "the probe program does not start even outside the sandbox";
            set_err(err, cap, why, failed);
        }
        if (nul != INVALID_HANDLE_VALUE) CloseHandle(nul);
        FreeSid(sid);
        DeleteAppContainerProfile(name);
    }
    DeleteFileW(secret);
    return ok;
}

pid_t win_sandbox_spawn(const char *worker, int in_fd, int out_fd) {
    char err[200] = "";
    wchar_t name[64], folder[MAX_PATH], tmp[MAX_PATH + 16], bin[MAX_PATH + 16], exe[MAX_PATH + 32],
        src[MAX_PATH], cmdline[MAX_PATH + 40], env[ENV_CAP];
    container_name(worker, name);
    if (!MultiByteToWideChar(CP_ACP, 0, worker, -1, src, MAX_PATH)) {
        errno = ENAMETOOLONG;
        return -1;
    }
    PSID sid = NULL;
    if (!container_open(name, &sid, folder, MAX_PATH, err, sizeof err)) {
        fprintf(stderr, "forge: worker sandbox: %s\n", err);
        errno = EACCES;
        return -1;
    }
    swprintf(tmp, MAX_PATH + 16, L"%ls\\Temp", folder);
    swprintf(bin, MAX_PATH + 16, L"%ls\\Worker", folder);
    swprintf(exe, MAX_PATH + 32, L"%ls\\worker.exe", bin);
    CreateDirectoryW(tmp, NULL);
    CreateDirectoryW(bin, NULL);
    pid_t pid = -1;
    if (!CopyFileW(src, exe, FALSE)) {
        set_err(err, sizeof err, "cannot copy the worker into its AppContainer", GetLastError());
    } else {
        swprintf(cmdline, MAX_PATH + 40, L"\"%ls\"", exe);
        build_env(env, ENV_CAP, folder, tmp);
        SECURITY_ATTRIBUTES sa = {sizeof sa, NULL, TRUE};
        HANDLE nul = CreateFileW(L"NUL", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa,
                                 OPEN_EXISTING, 0, NULL);
        HANDLE in = inheritable((HANDLE)_get_osfhandle(in_fd));
        HANDLE out = inheritable((HANDLE)_get_osfhandle(out_fd));
        PROCESS_INFORMATION pi;
        HANDLE job = NULL;
        if (in && out && nul != INVALID_HANDLE_VALUE &&
            start_contained(sid, exe, cmdline, tmp, env, in, out, nul, 0, &pi, &job, err, sizeof err)) {
            CloseHandle(pi.hThread);
            pid = win_child_adopt(pi.hProcess, pi.dwProcessId, job);
            if (pid < 0) {
                set_err(err, sizeof err, "too many programs running", 0);
                TerminateJobObject(job, 1);
                WaitForSingleObject(pi.hProcess, 5000);
                CloseHandle(job);
                CloseHandle(pi.hProcess);
            }
        } else if (!err[0]) {
            set_err(err, sizeof err, "cannot pass the pipes to the worker", GetLastError());
        }
        if (in) CloseHandle(in);
        if (out) CloseHandle(out);
        if (nul != INVALID_HANDLE_VALUE) CloseHandle(nul);
    }
    FreeSid(sid);
    if (pid < 0) {
        fprintf(stderr, "forge: worker sandbox: %s\n", err);
        DeleteAppContainerProfile(name);
        errno = EACCES;
        return -1;
    }
    for (int i = 0; i < SANDBOX_MAX; i++) {
        if (g_live[i].pid) continue;
        g_live[i].pid = pid;
        wcscpy(g_live[i].name, name);
        break;
    }
    return pid;
}

void win_sandbox_release(pid_t pid) {
    for (int i = 0; i < SANDBOX_MAX; i++) {
        if (g_live[i].pid != pid || pid <= 0) continue;
        DeleteAppContainerProfile(g_live[i].name);
        memset(&g_live[i], 0, sizeof g_live[i]);
        return;
    }
}

#endif /* _WIN32 */
