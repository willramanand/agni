// RO.6 (`docs/history.md#vortex-mid-gaps`): crash minidump/report handler and P0007 stack
// overflow. Included at the end of runtime/panic.c so Windows builds keep zero static dbghelp
// import unless std::crash::install / dump_now runs.

#ifdef _WIN32

#include <dbghelp.h>
#include <sddl.h>
#include <signal.h>
#include <tlhelp32.h>
// Owner-only dump / report DACL (ConvertStringSecurityDescriptorToSecurityDescriptorW). An import
// library adds nothing to a program that never installs the handler.
#if defined(_MSC_VER) && !defined(__MINGW32__)
#pragma comment(lib, "advapi32.lib")
#endif

typedef BOOL(WINAPI* AgniMiniDumpWriteDumpFn)(HANDLE, DWORD, HANDLE, MINIDUMP_TYPE, PMINIDUMP_EXCEPTION_INFORMATION,
                                              PMINIDUMP_USER_STREAM_INFORMATION, PMINIDUMP_CALLBACK_INFORMATION);

#define AGNI_CRASH_ERR_NOT_EXE (-1)
#define AGNI_CRASH_ERR_ALREADY (-2)
#define AGNI_CRASH_ERR_INVALID (-3)
#define AGNI_CRASH_DIR_CAP (MAX_PATH * 2)
// How long a faulting thread or dump_now waits for the dump thread (design: at most 30 s).
#define AGNI_CRASH_WAIT_MS 30000

static int agni_crash_installed = 0;
static long agni_crash_busy = 0;
static long agni_crash_in_filter = 0;
static long agni_filter_readers = 0;
static uint64_t agni_crash_seq = 0;
#if !defined(__OPTIMIZE__)
static void agni_fr_record_exception(EXCEPTION_POINTERS* ep);
#endif
static LPTOP_LEVEL_EXCEPTION_FILTER agni_prev_filter = NULL;

typedef struct
{
    DWORD tid;
    PEXCEPTION_POINTERS ep;
    const wchar_t* dir_w;
    PSECURITY_DESCRIPTOR sd;
    int dump_kind;
    uint32_t keep_last;
    int quit;
    int err;
} AgniCrashRequest;

// Per-install worker state. Heap-allocated so a timed-out worker stays completely isolated
// (its own events, module handle, DACL, directory buffers, and request slot) from later
// installations and is never freed or reused until its thread exits.
enum
{
    AGNI_WORKER_IDLE = 0,
    AGNI_WORKER_BUSY = 1,
    AGNI_WORKER_TIMED_OUT = 2,
    AGNI_WORKER_QUIT = 3
};

#define AGNI_CRASH_EX_CHAIN_CAP 8

typedef struct AgniCrashWorker
{
    EXCEPTION_POINTERS ep_copy;
    EXCEPTION_RECORD ep_recs[AGNI_CRASH_EX_CHAIN_CAP];
    CONTEXT ep_ctx;
    HANDLE req_ev;
    HANDLE done_ev;
    HANDLE thread;
    HMODULE dbghelp_mod;
    AgniMiniDumpWriteDumpFn minidump_fn;
    // Owner-only DACL for dumps / reports ("D:P(A;;FA;;;OW)", built at install: the filter never
    // allocates).
    PSECURITY_DESCRIPTOR sd;
    wchar_t default_dir_w[AGNI_CRASH_DIR_CAP];
    // The directory of the request in flight. The request never points at a caller's stack, so a
    // dump_now that timed out cannot leave the dump thread reading a dead frame.
    wchar_t req_dir_w[AGNI_CRASH_DIR_CAP];
    int dump_kind;
    uint32_t keep_last;
    AgniCrashRequest req;
    long req_state;
    long stop_requested;
    int quit_sent;
    struct AgniCrashWorker* next_retired;
} AgniCrashWorker;

static PEXCEPTION_POINTERS agni_snapshot_exception(AgniCrashWorker* w, EXCEPTION_POINTERS* ep)
{
    if (!ep)
    {
        return NULL;
    }
    w->ep_copy.ExceptionRecord = NULL;
    w->ep_copy.ContextRecord = NULL;
    if (ep->ExceptionRecord)
    {
        size_t count = 0;
        const EXCEPTION_RECORD* src = ep->ExceptionRecord;
        while (src && count < AGNI_CRASH_EX_CHAIN_CAP)
        {
            w->ep_recs[count] = *src;
            w->ep_recs[count].ExceptionRecord = NULL;
            if (count > 0)
            {
                w->ep_recs[count - 1].ExceptionRecord = &w->ep_recs[count];
            }
            src = src->ExceptionRecord;
            ++count;
        }
        w->ep_copy.ExceptionRecord = &w->ep_recs[0];
    }
    if (ep->ContextRecord)
    {
        w->ep_ctx = *ep->ContextRecord;
        w->ep_copy.ContextRecord = &w->ep_ctx;
    }
    return &w->ep_copy;
}

static AgniCrashWorker* agni_active_worker = NULL;
static AgniCrashWorker* agni_retired_workers = NULL;

// A protected DACL with one ACE: full access for the file's owner (OWNER RIGHTS), nobody else.
// Free with LocalFree. NULL on failure (the caller then refuses to write).
static PSECURITY_DESCRIPTOR agni_crash_owner_only_sd(void)
{
    PSECURITY_DESCRIPTOR sd = NULL;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(L"D:P(A;;FA;;;OW)", SDDL_REVISION_1, &sd, NULL))
    {
        return NULL;
    }
    return sd;
}

static int agni_worker_try_begin(AgniCrashWorker* w)
{
    long expected = AGNI_WORKER_IDLE;
    if (__atomic_compare_exchange_n(&w->req_state, &expected, AGNI_WORKER_BUSY, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
    {
        return 1;
    }
    // Acquire exclusive TIMED_OUT -> BUSY ownership BEFORE polling the auto-reset done_ev so
    // concurrent callers can never consume done_ev and lose the CAS (which would wedge the slot).
    if (expected == AGNI_WORKER_TIMED_OUT &&
        __atomic_compare_exchange_n(&w->req_state, &expected, AGNI_WORKER_BUSY, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
    {
        if (WaitForSingleObject(w->done_ev, 0) == WAIT_OBJECT_0)
        {
            return 1;
        }
        __atomic_store_n(&w->req_state, AGNI_WORKER_TIMED_OUT, __ATOMIC_RELEASE);
    }
    return 0;
}

static void agni_worker_finish(AgniCrashWorker* w)
{
    __atomic_store_n(&w->req_state, AGNI_WORKER_IDLE, __ATOMIC_RELEASE);
}

static void agni_worker_mark_timed_out(AgniCrashWorker* w)
{
    long expected = AGNI_WORKER_BUSY;
    __atomic_compare_exchange_n(&w->req_state, &expected, AGNI_WORKER_TIMED_OUT, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}

static void agni_destroy_worker(AgniCrashWorker* w)
{
    if (!w)
    {
        return;
    }
    if (w->thread)
    {
        CloseHandle(w->thread);
    }
    if (w->req_ev)
    {
        CloseHandle(w->req_ev);
    }
    if (w->done_ev)
    {
        CloseHandle(w->done_ev);
    }
    if (w->dbghelp_mod)
    {
        FreeLibrary(w->dbghelp_mod);
    }
    if (w->sd)
    {
        LocalFree(w->sd);
    }
    free(w);
}

// Reaps any retired workers whose threads have exited; must hold agni_crash_busy.
static void agni_reap_retired_workers(void)
{
    AgniCrashWorker** link = &agni_retired_workers;
    while (*link)
    {
        AgniCrashWorker* rw = *link;
        if (WaitForSingleObject(rw->thread, 0) == WAIT_OBJECT_0)
        {
            *link = rw->next_retired;
            agni_destroy_worker(rw);
            continue;
        }
        if (!rw->quit_sent && agni_worker_try_begin(rw))
        {
            rw->req.quit = 1;
            __atomic_store_n(&rw->req_state, AGNI_WORKER_QUIT, __ATOMIC_RELEASE);
            SetEvent(rw->req_ev);
            rw->quit_sent = 1;
        }
        link = &rw->next_retired;
    }
}

static void agni_crash_stack_init(void)
{
    ULONG guarantee = 65536;
    SetThreadStackGuarantee(&guarantee);
}

static int agni_utf8_to_wide_dir(const char* dir_utf8, size_t dir_len, wchar_t* out, size_t out_cap)
{
    if (!dir_utf8 || dir_len == 0 || dir_len > 32767)
    {
        return AGNI_CRASH_ERR_INVALID;
    }
    int needed = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, dir_utf8, (int)dir_len, out, (int)(out_cap - 1));
    if (needed <= 0)
    {
        DWORD err = GetLastError();
        return err ? (int)err : AGNI_CRASH_ERR_INVALID;
    }
    while (needed > 1 && (out[needed - 1] == L'\\' || out[needed - 1] == L'/'))
    {
        --needed;
    }
    out[needed] = L'\0';
    DWORD attr = GetFileAttributesW(out);
    if (attr == INVALID_FILE_ATTRIBUTES)
    {
        DWORD err = GetLastError();
        return err ? (int)err : (int)ERROR_PATH_NOT_FOUND;
    }
    if ((attr & FILE_ATTRIBUTE_DIRECTORY) == 0)
    {
        return (int)ERROR_DIRECTORY;
    }
    return 0;
}

static void agni_write_stderr_raw(const char* text)
{
    if (!text)
    {
        return;
    }
    HANDLE h = GetStdHandle(STD_ERROR_HANDLE);
    if (h != NULL && h != INVALID_HANDLE_VALUE)
    {
        DWORD written = 0;
        WriteFile(h, text, (DWORD)strlen(text), &written, NULL);
    }
}

// Whether `name` is a runtime-generated Windows dump name: <16 hex>-<pid>-<6+ digits>.dmp
// (only those and their matching .txt companions are ever counted or pruned).
static int agni_crash_is_report_name_w(const wchar_t* name)
{
    if (!name)
    {
        return 0;
    }
    size_t i = 0;
    for (; i < 16; ++i)
    {
        wchar_t c = name[i];
        if (!((c >= L'0' && c <= L'9') || (c >= L'a' && c <= L'f')))
        {
            return 0;
        }
    }
    if (name[i++] != L'-')
    {
        return 0;
    }
    size_t digits = 0;
    while (name[i] >= L'0' && name[i] <= L'9')
    {
        ++i;
        ++digits;
    }
    if (digits == 0 || name[i++] != L'-')
    {
        return 0;
    }
    digits = 0;
    while (name[i] >= L'0' && name[i] <= L'9')
    {
        ++i;
        ++digits;
    }
    return digits >= 6 && wcscmp(name + i, L".dmp") == 0;
}

static void agni_prune_crash_dir(const wchar_t* dir_w, uint32_t keep_last)
{
    if (keep_last == 0 || !dir_w || !dir_w[0])
    {
        return;
    }
    wchar_t pattern[AGNI_CRASH_DIR_CAP + 16];
    int pn = swprintf(pattern, AGNI_CRASH_DIR_CAP + 16, L"%ls\\*.dmp", dir_w);
    if (pn < 0 || pn >= AGNI_CRASH_DIR_CAP + 16)
    {
        return;
    }
    for (;;)
    {
        WIN32_FIND_DATAW fd;
        HANDLE hf = FindFirstFileW(pattern, &fd);
        if (hf == INVALID_HANDLE_VALUE)
        {
            return;
        }
        uint32_t count = 0;
        wchar_t oldest[MAX_PATH];
        oldest[0] = L'\0';
        do
        {
            if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0)
            {
                continue;
            }
            if (!agni_crash_is_report_name_w(fd.cFileName))
            {
                continue;
            }
            ++count;
            if (!oldest[0] || wcscmp(fd.cFileName, oldest) < 0)
            {
                wcsncpy(oldest, fd.cFileName, MAX_PATH - 1);
                oldest[MAX_PATH - 1] = L'\0';
            }
        } while (FindNextFileW(hf, &fd));
        FindClose(hf);
        if (count <= keep_last || !oldest[0])
        {
            return;
        }
        wchar_t target[AGNI_CRASH_DIR_CAP + MAX_PATH + 4];
        int tn = swprintf(target, AGNI_CRASH_DIR_CAP + MAX_PATH + 4, L"%ls\\%ls", dir_w, oldest);
        if (tn < 0 || tn >= AGNI_CRASH_DIR_CAP + MAX_PATH + 4)
        {
            return;
        }
        if (!DeleteFileW(target))
        {
            // A locked / ACL-protected oldest dump stays the oldest: retrying it would spin
            // forever (and hang dump_now behind the dump thread). Leave the rest (RO review 10).
            return;
        }
        size_t len = wcslen(oldest);
        if (len >= 4 && wcscmp(oldest + len - 4, L".dmp") == 0)
        {
            oldest[len - 4] = L'\0';
            tn = swprintf(target, AGNI_CRASH_DIR_CAP + MAX_PATH + 4, L"%ls\\%ls.txt", dir_w, oldest);
            if (tn >= 0 && tn < AGNI_CRASH_DIR_CAP + MAX_PATH + 4)
            {
                DeleteFileW(target);
            }
        }
    }
}

static int agni_execute_dump_request(const AgniCrashRequest* req, AgniMiniDumpWriteDumpFn md_fn)
{
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    uint64_t ts = ((uint64_t)ft.dwHighDateTime << 32) | (uint64_t)ft.dwLowDateTime;
    uint64_t seq = __atomic_add_fetch(&agni_crash_seq, 1, __ATOMIC_RELAXED);
    DWORD pid = GetCurrentProcessId();

    wchar_t base_name[96];
    swprintf(base_name, 96, L"%016llx-%lu-%06llu", (unsigned long long)ts, (unsigned long)pid, (unsigned long long)seq);

    wchar_t dmp_path[AGNI_CRASH_DIR_CAP + 128];
    swprintf(dmp_path, AGNI_CRASH_DIR_CAP + 128, L"%ls\\%ls.dmp", req->dir_w, base_name);

    if (req->sd == NULL)
    {
        return (int)ERROR_INVALID_SECURITY_DESCR;
    }
    SECURITY_ATTRIBUTES sa;
    sa.nLength = sizeof(sa);
    sa.lpSecurityDescriptor = req->sd; // owner-only, never the directory's inherited ACL
    sa.bInheritHandle = FALSE;

    HANDLE h_dmp = CreateFileW(dmp_path, GENERIC_WRITE, 0, &sa, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h_dmp == INVALID_HANDLE_VALUE)
    {
        DWORD err = GetLastError();
        return err ? (int)err : (int)ERROR_ACCESS_DENIED;
    }

    MINIDUMP_TYPE dtype =
        req->dump_kind == 1 ? (MINIDUMP_TYPE)(MiniDumpWithFullMemory | MiniDumpWithHandleData | MiniDumpWithThreadInfo)
                            : MiniDumpNormal;
    MINIDUMP_EXCEPTION_INFORMATION mei;
    PMINIDUMP_EXCEPTION_INFORMATION mei_ptr = NULL;
    if (req->ep != NULL)
    {
        mei.ThreadId = req->tid;
        mei.ExceptionPointers = req->ep;
        mei.ClientPointers = FALSE;
        mei_ptr = &mei;
    }

    int result = 0;
    if (!md_fn(GetCurrentProcess(), pid, h_dmp, dtype, mei_ptr, NULL, NULL))
    {
        DWORD err = GetLastError();
        result = err ? (int)err : (int)ERROR_WRITE_FAULT;
    }
    CloseHandle(h_dmp);

    if (req->ep != NULL)
    {
        DWORD ex_code = req->ep->ExceptionRecord ? req->ep->ExceptionRecord->ExceptionCode : 0;
        uint64_t ex_addr =
            req->ep->ExceptionRecord ? (uint64_t)(uintptr_t)req->ep->ExceptionRecord->ExceptionAddress : 0;
        wchar_t txt_path[AGNI_CRASH_DIR_CAP + 128];
        swprintf(txt_path, AGNI_CRASH_DIR_CAP + 128, L"%ls\\%ls.txt", req->dir_w, base_name);
        HANDLE h_txt = CreateFileW(txt_path, GENERIC_WRITE, 0, &sa, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
        char report[512];
        int is_so = (ex_code == EXCEPTION_STACK_OVERFLOW);
        int n = snprintf(report, sizeof(report),
                         "agni-crash-1\ncode=0x%08lx\naddress=0x%llx\nthread=%lu\n%s"
                         "dump=%016llx-%lu-%06llu.dmp\n",
                         (unsigned long)ex_code, (unsigned long long)ex_addr, (unsigned long)req->tid,
                         is_so ? "error=P0007 stack overflow\n" : "", (unsigned long long)ts, (unsigned long)pid,
                         (unsigned long long)seq);
        if (h_txt != INVALID_HANDLE_VALUE && n > 0)
        {
            DWORD written = 0;
            WriteFile(h_txt, report, (DWORD)n, &written, NULL);
            CloseHandle(h_txt);
        }
        if (is_so)
        {
            agni_write_stderr_raw("P0007 stack overflow (agni-crash-1)\n");
        }
        else
        {
            char msg[160];
            snprintf(msg, sizeof(msg), "agni-crash-1 code=0x%08lx thread=%lu\n", (unsigned long)ex_code,
                     (unsigned long)req->tid);
            agni_write_stderr_raw(msg);
        }
    }

    if (result == 0)
    {
        agni_prune_crash_dir(req->dir_w, req->keep_last);
    }
    return result;
}

static DWORD WINAPI agni_crash_worker(LPVOID param)
{
    AgniCrashWorker* w = (AgniCrashWorker*)param;
    for (;;)
    {
        WaitForSingleObject(w->req_ev, INFINITE);
        if (w->req.quit || __atomic_load_n(&w->stop_requested, __ATOMIC_ACQUIRE))
        {
            SetEvent(w->done_ev);
            return 0;
        }
        AgniMiniDumpWriteDumpFn fn = w->minidump_fn;
        w->req.err = fn ? agni_execute_dump_request(&w->req, fn) : (int)ERROR_MOD_NOT_FOUND;
        SetEvent(w->done_ev);
        if (__atomic_load_n(&w->stop_requested, __ATOMIC_ACQUIRE))
        {
            return 0;
        }
    }
}

static LONG WINAPI agni_unhandled_exception_filter(EXCEPTION_POINTERS* ep)
{
    if (__atomic_exchange_n(&agni_crash_in_filter, 1, __ATOMIC_ACQ_REL) != 0)
    {
        for (;;)
        {
            Sleep(1000);
        }
    }
#if !defined(__OPTIMIZE__)
    agni_fr_record_exception(ep);
#endif
    __atomic_fetch_add(&agni_filter_readers, 1, __ATOMIC_SEQ_CST);
    AgniCrashWorker* w = __atomic_load_n(&agni_active_worker, __ATOMIC_SEQ_CST);
    LPTOP_LEVEL_EXCEPTION_FILTER prev = __atomic_load_n(&agni_prev_filter, __ATOMIC_ACQUIRE);
    if (w != NULL && agni_worker_try_begin(w))
    {
        w->req.tid = GetCurrentThreadId();
        // Snapshot EXCEPTION_POINTERS/RECORD/CONTEXT into worker-owned storage so a timed-out
        // worker never dereferences a dangling OS exception frame after CONTINUE_EXECUTION.
        w->req.ep = agni_snapshot_exception(w, ep);
        w->req.dir_w = w->default_dir_w;
        w->req.sd = w->sd;
        w->req.dump_kind = w->dump_kind;
        w->req.keep_last = w->keep_last;
        w->req.quit = 0;
        w->req.err = 0;
        SetEvent(w->req_ev);
        if (WaitForSingleObject(w->done_ev, AGNI_CRASH_WAIT_MS) == WAIT_OBJECT_0)
        {
            agni_worker_finish(w);
        }
        else
        {
            agni_worker_mark_timed_out(w);
        }
    }
    __atomic_fetch_sub(&agni_filter_readers, 1, __ATOMIC_SEQ_CST);
    // Design: the fault continues to the previous filter, else to the OS (WER, a JIT / attached
    // debugger, the exception exit status), never swallowed here (RO review 8).
    LONG action = prev != NULL ? prev(ep) : EXCEPTION_CONTINUE_SEARCH;
    if (action == EXCEPTION_CONTINUE_EXECUTION)
    {
        // Release entry guard once the previous filter resumes execution. Any timed-out worker
        // still retains exclusive ownership of w->req via AGNI_WORKER_TIMED_OUT.
        __atomic_store_n(&agni_crash_in_filter, 0, __ATOMIC_RELEASE);
    }
    return action;
}

int agni_rt_crash_install(const char* dir_utf8, size_t dir_len, int dump_kind, uint32_t keep_last)
{
    if (agni_rt_is_executable() == 0)
    {
        return AGNI_CRASH_ERR_NOT_EXE;
    }
    while (__atomic_exchange_n(&agni_crash_busy, 1, __ATOMIC_ACQUIRE) != 0)
    {
    }
    if (agni_crash_installed)
    {
        __atomic_store_n(&agni_crash_busy, 0, __ATOMIC_RELEASE);
        return AGNI_CRASH_ERR_ALREADY;
    }
    agni_reap_retired_workers();
    if (agni_retired_workers != NULL)
    {
        // A prior generation's dump worker has not acknowledged shutdown yet: never overlap
        // installations or reuse dbghelp concurrently.
        __atomic_store_n(&agni_crash_busy, 0, __ATOMIC_RELEASE);
        return (int)ERROR_BUSY;
    }
    wchar_t dir_w[AGNI_CRASH_DIR_CAP];
    int dir_err = agni_utf8_to_wide_dir(dir_utf8, dir_len, dir_w, AGNI_CRASH_DIR_CAP);
    if (dir_err != 0)
    {
        __atomic_store_n(&agni_crash_busy, 0, __ATOMIC_RELEASE);
        return dir_err;
    }
    AgniCrashWorker* w = (AgniCrashWorker*)calloc(1, sizeof(*w));
    if (!w)
    {
        __atomic_store_n(&agni_crash_busy, 0, __ATOMIC_RELEASE);
        return (int)ERROR_OUTOFMEMORY;
    }
    w->dbghelp_mod = LoadLibraryExW(L"dbghelp.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!w->dbghelp_mod)
    {
        DWORD err = GetLastError();
        free(w);
        __atomic_store_n(&agni_crash_busy, 0, __ATOMIC_RELEASE);
        return err ? (int)err : (int)ERROR_MOD_NOT_FOUND;
    }
    w->minidump_fn = (AgniMiniDumpWriteDumpFn)(void*)GetProcAddress(w->dbghelp_mod, "MiniDumpWriteDump");
    if (!w->minidump_fn)
    {
        DWORD err = GetLastError();
        agni_destroy_worker(w);
        __atomic_store_n(&agni_crash_busy, 0, __ATOMIC_RELEASE);
        return err ? (int)err : (int)ERROR_PROC_NOT_FOUND;
    }
    w->sd = agni_crash_owner_only_sd();
    w->req_ev = CreateEventW(NULL, FALSE, FALSE, NULL);
    w->done_ev = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (!w->req_ev || !w->done_ev || !w->sd)
    {
        DWORD err = GetLastError();
        agni_destroy_worker(w);
        __atomic_store_n(&agni_crash_busy, 0, __ATOMIC_RELEASE);
        return err ? (int)err : (int)ERROR_OUTOFMEMORY;
    }
    wcsncpy(w->default_dir_w, dir_w, AGNI_CRASH_DIR_CAP - 1);
    w->default_dir_w[AGNI_CRASH_DIR_CAP - 1] = L'\0';
    w->dump_kind = dump_kind;
    w->keep_last = keep_last;
    w->req_state = AGNI_WORKER_IDLE;
    w->stop_requested = 0;

    w->thread = CreateThread(NULL, 0, agni_crash_worker, w, 0, NULL);
    if (!w->thread)
    {
        DWORD err = GetLastError();
        agni_destroy_worker(w);
        __atomic_store_n(&agni_crash_busy, 0, __ATOMIC_RELEASE);
        return err ? (int)err : (int)ERROR_OUTOFMEMORY;
    }
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
    agni_crash_stack_init();
    agni_rt_set_thread_stack_init_hook(agni_crash_stack_init);
    __atomic_store_n(&agni_active_worker, w, __ATOMIC_SEQ_CST);
    LPTOP_LEVEL_EXCEPTION_FILTER prev = SetUnhandledExceptionFilter(agni_unhandled_exception_filter);
    __atomic_store_n(&agni_prev_filter, prev, __ATOMIC_RELEASE);
    agni_crash_installed = 1;
    __atomic_store_n(&agni_crash_busy, 0, __ATOMIC_RELEASE);
    return 0;
}

int agni_rt_crash_dump_now(const char* dir_utf8, size_t dir_len, int dump_kind, uint32_t keep_last)
{
    wchar_t dir_w[AGNI_CRASH_DIR_CAP];
    int dir_err = agni_utf8_to_wide_dir(dir_utf8, dir_len, dir_w, AGNI_CRASH_DIR_CAP);
    if (dir_err != 0)
    {
        return dir_err;
    }
    while (__atomic_exchange_n(&agni_crash_busy, 1, __ATOMIC_ACQUIRE) != 0)
    {
    }
    agni_reap_retired_workers();
    AgniCrashWorker* w = __atomic_load_n(&agni_active_worker, __ATOMIC_ACQUIRE);
    int res = 0;
    if (w != NULL)
    {
        if (!agni_worker_try_begin(w))
        {
            __atomic_store_n(&agni_crash_busy, 0, __ATOMIC_RELEASE);
            return (int)ERROR_BUSY;
        }
        wcsncpy(w->req_dir_w, dir_w, AGNI_CRASH_DIR_CAP - 1);
        w->req_dir_w[AGNI_CRASH_DIR_CAP - 1] = L'\0';
        w->req.tid = GetCurrentThreadId();
        w->req.ep = NULL;
        w->req.dir_w = w->req_dir_w;
        w->req.sd = w->sd;
        w->req.dump_kind = dump_kind;
        w->req.keep_last = keep_last;
        w->req.quit = 0;
        w->req.err = 0;
        SetEvent(w->req_ev);
        // Bounded (RO review 10): a dump thread stuck in dbghelp or on a locked file cannot
        // hang the caller.
        if (WaitForSingleObject(w->done_ev, AGNI_CRASH_WAIT_MS) == WAIT_OBJECT_0)
        {
            res = w->req.err;
            agni_worker_finish(w);
        }
        else
        {
            agni_worker_mark_timed_out(w);
            res = (int)ERROR_TIMEOUT;
        }
    }
    else
    {
        if (agni_retired_workers != NULL)
        {
            __atomic_store_n(&agni_crash_busy, 0, __ATOMIC_RELEASE);
            return (int)ERROR_BUSY;
        }
        HMODULE temp_mod = LoadLibraryExW(L"dbghelp.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!temp_mod)
        {
            DWORD err = GetLastError();
            __atomic_store_n(&agni_crash_busy, 0, __ATOMIC_RELEASE);
            return err ? (int)err : (int)ERROR_MOD_NOT_FOUND;
        }
        AgniMiniDumpWriteDumpFn fn = (AgniMiniDumpWriteDumpFn)(void*)GetProcAddress(temp_mod, "MiniDumpWriteDump");
        if (!fn)
        {
            DWORD err = GetLastError();
            FreeLibrary(temp_mod);
            __atomic_store_n(&agni_crash_busy, 0, __ATOMIC_RELEASE);
            return err ? (int)err : (int)ERROR_PROC_NOT_FOUND;
        }
        PSECURITY_DESCRIPTOR sd = agni_crash_owner_only_sd();
        AgniCrashRequest req;
        req.tid = GetCurrentThreadId();
        req.ep = NULL;
        req.dir_w = dir_w;
        req.sd = sd;
        req.dump_kind = dump_kind;
        req.keep_last = keep_last;
        req.quit = 0;
        req.err = 0;
        res = agni_execute_dump_request(&req, fn);
        if (sd)
        {
            LocalFree(sd);
        }
        FreeLibrary(temp_mod);
    }
    __atomic_store_n(&agni_crash_busy, 0, __ATOMIC_RELEASE);
    return res;
}

void agni_rt_crash_uninstall(void)
{
    while (__atomic_exchange_n(&agni_crash_busy, 1, __ATOMIC_ACQUIRE) != 0)
    {
    }
    if (!agni_crash_installed)
    {
        agni_reap_retired_workers();
        __atomic_store_n(&agni_crash_busy, 0, __ATOMIC_RELEASE);
        return;
    }
    LPTOP_LEVEL_EXCEPTION_FILTER prev = __atomic_exchange_n(&agni_prev_filter, NULL, __ATOMIC_SEQ_CST);
    SetUnhandledExceptionFilter(prev);
    agni_rt_set_thread_stack_init_hook(NULL);
    AgniCrashWorker* w = __atomic_exchange_n(&agni_active_worker, NULL, __ATOMIC_SEQ_CST);
    agni_crash_installed = 0;
    while (__atomic_load_n(&agni_filter_readers, __ATOMIC_SEQ_CST) != 0)
    {
        Sleep(1);
    }
    if (w != NULL)
    {
        __atomic_store_n(&w->stop_requested, 1, __ATOMIC_RELEASE);
        int worker_exited = 0;
        if (agni_worker_try_begin(w))
        {
            w->req.quit = 1;
            __atomic_store_n(&w->req_state, AGNI_WORKER_QUIT, __ATOMIC_RELEASE);
            SetEvent(w->req_ev);
            w->quit_sent = 1;
            worker_exited = WaitForSingleObject(w->thread, 5000) == WAIT_OBJECT_0;
        }
        else
        {
            w->quit_sent = 0;
            worker_exited = WaitForSingleObject(w->thread, 0) == WAIT_OBJECT_0;
        }
        if (worker_exited)
        {
            agni_destroy_worker(w);
        }
        else
        {
            // Keep the live worker and all its state completely isolated from future installs.
            w->next_retired = agni_retired_workers;
            agni_retired_workers = w;
        }
    }
    agni_reap_retired_workers();
    __atomic_store_n(&agni_crash_busy, 0, __ATOMIC_RELEASE);
}

// ============================================================================
// Pillar 5b: Runtime Panic & Fault Flight Recorder (Windows)
// Zero constructors / zero .CRT$XCU sections.
// - In -O0/dev builds, agni_rt_mark_executable() calls
//   agni_rt_flight_recorder_auto_init() to install exception/SIGABRT handlers
//   when AGNI_FLIGHT_RECORDER=<dir> is set.
// - In -O2/release builds, panic/crash paths lazily inspect
//   AGNI_FLIGHT_RECORDER with zero startup overhead.
// ============================================================================

#if !defined(__OPTIMIZE__)
#if defined(_MSC_VER) && !defined(__clang__)
#define AGNI_FR_NOINLINE __declspec(noinline)
#else
#define AGNI_FR_NOINLINE __attribute__((noinline))
#endif

#define AGNI_FR_TRAILER_RESERVE 32u

typedef struct
{
    char* data;
    size_t cap;
    size_t len;
    int overflow;
} AgniFrBuf;

static void agni_fr_put_char(AgniFrBuf* b, char c)
{
    if (b->len + 1 < b->cap)
    {
        b->data[b->len++] = c;
        b->data[b->len] = '\0';
    }
    else
    {
        b->overflow = 1;
    }
}

static void agni_fr_put_bytes(AgniFrBuf* b, const char* s, size_t n)
{
    if (!s || n == 0)
    {
        return;
    }
    if (b->len + 1 >= b->cap || n > b->cap - 1 - b->len)
    {
        b->overflow = 1;
        return;
    }
    memcpy(b->data + b->len, s, n);
    b->len += n;
    b->data[b->len] = '\0';
}

static void agni_fr_put_str(AgniFrBuf* b, const char* s)
{
    if (s)
    {
        agni_fr_put_bytes(b, s, strlen(s));
    }
}

static void agni_fr_put_u64(AgniFrBuf* b, uint64_t val)
{
    char tmp[32];
    size_t n = 0;
    do
    {
        tmp[n++] = (char)('0' + (val % 10));
        val /= 10;
    } while (val && n < sizeof(tmp));
    while (n > 0)
    {
        agni_fr_put_char(b, tmp[--n]);
    }
}

static void agni_fr_put_hex(AgniFrBuf* b, uint64_t val)
{
    static const char k_hex[] = "0123456789abcdef";
    char tmp[32];
    size_t n = 0;
    do
    {
        tmp[n++] = k_hex[val & 0xFU];
        val >>= 4;
    } while (val && n < sizeof(tmp));
    agni_fr_put_bytes(b, "0x", 2);
    while (n > 0)
    {
        agni_fr_put_char(b, tmp[--n]);
    }
}

// Writes a JSON string capped to `max_bytes` of escaped content (truncating with
// "..." without setting `b->overflow`, so oversized messages/symbols never drop
// the whole crash report).
static void agni_fr_put_json_str_capped(AgniFrBuf* b, const char* s, size_t n, size_t max_bytes)
{
    static const char k_hex[] = "0123456789abcdef";
    agni_fr_put_char(b, '"');
    if (s)
    {
        size_t written = 0;
        int truncated = 0;
        for (size_t i = 0; i < n; ++i)
        {
            unsigned char c = (unsigned char)s[i];
            char esc[6];
            size_t elen = 1;
            switch (c)
            {
            case '"':
                esc[0] = '\\';
                esc[1] = '"';
                elen = 2;
                break;
            case '\\':
                esc[0] = '\\';
                esc[1] = '\\';
                elen = 2;
                break;
            case '\b':
                esc[0] = '\\';
                esc[1] = 'b';
                elen = 2;
                break;
            case '\f':
                esc[0] = '\\';
                esc[1] = 'f';
                elen = 2;
                break;
            case '\n':
                esc[0] = '\\';
                esc[1] = 'n';
                elen = 2;
                break;
            case '\r':
                esc[0] = '\\';
                esc[1] = 'r';
                elen = 2;
                break;
            case '\t':
                esc[0] = '\\';
                esc[1] = 't';
                elen = 2;
                break;
            default:
                if (c < 0x20U)
                {
                    esc[0] = '\\';
                    esc[1] = 'u';
                    esc[2] = '0';
                    esc[3] = '0';
                    esc[4] = k_hex[(c >> 4) & 0xFU];
                    esc[5] = k_hex[c & 0xFU];
                    elen = 6;
                }
                else
                {
                    esc[0] = (char)c;
                }
                break;
            }
            if (written + elen + 3 > max_bytes || b->len + elen + 4 + AGNI_FR_TRAILER_RESERVE >= b->cap)
            {
                truncated = 1;
                break;
            }
            memcpy(b->data + b->len, esc, elen);
            b->len += elen;
            b->data[b->len] = '\0';
            written += elen;
        }
        if (truncated && b->len + 4 + AGNI_FR_TRAILER_RESERVE < b->cap)
        {
            memcpy(b->data + b->len, "...", 3);
            b->len += 3;
            b->data[b->len] = '\0';
        }
    }
    agni_fr_put_char(b, '"');
}

typedef BOOL(WINAPI* AgniFrSymInitFn)(HANDLE, PCSTR, BOOL);
typedef DWORD(WINAPI* AgniFrSymSetOptsFn)(DWORD);
typedef BOOL(WINAPI* AgniFrSymFromAddrFn)(HANDLE, DWORD64, PDWORD64, PSYMBOL_INFO);
typedef BOOL(WINAPI* AgniFrSymGetLineFn)(HANDLE, DWORD64, PDWORD, PIMAGEHLP_LINE64);
typedef BOOL(WINAPI* AgniFrSymCleanupFn)(HANDLE);

// 0 = unchecked, 1 = enabled (agni_fr_dir_w populated), -1 = unset/disabled.
static int agni_fr_state = 0;
#if !defined(__OPTIMIZE__)
static int agni_fr_handlers_installed = 0;
static LPTOP_LEVEL_EXCEPTION_FILTER agni_fr_prev_filter = NULL;
static void(__cdecl* agni_fr_prev_abrt)(int) = NULL;
#endif
static uint64_t agni_fr_owner_tid = 0;
static int agni_fr_done = 0;
static wchar_t agni_fr_dir_w[AGNI_CRASH_DIR_CAP];
static char agni_fr_buf[65536];

static int agni_fr_ensure_dir(void)
{
    int st = __atomic_load_n(&agni_fr_state, __ATOMIC_ACQUIRE);
    if (st != 0)
    {
        return st > 0;
    }
    wchar_t tmp[AGNI_CRASH_DIR_CAP];
    DWORD len = GetEnvironmentVariableW(L"AGNI_FLIGHT_RECORDER", tmp, AGNI_CRASH_DIR_CAP);
    if (len == 0 || len >= AGNI_CRASH_DIR_CAP)
    {
        __atomic_store_n(&agni_fr_state, -1, __ATOMIC_RELEASE);
        return 0;
    }
    while (len > 1 && (tmp[len - 1] == L'\\' || tmp[len - 1] == L'/'))
    {
        --len;
    }
    tmp[len] = L'\0';
    memcpy(agni_fr_dir_w, tmp, (size_t)(len + 1) * sizeof(wchar_t));
    __atomic_store_n(&agni_fr_state, 1, __ATOMIC_RELEASE);
    return 1;
}

static uint64_t agni_fr_ts_ms(void)
{
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    uint64_t ticks = ((uint64_t)ft.dwHighDateTime << 32) | (uint64_t)ft.dwLowDateTime;
    const uint64_t k_epoch_diff = 116444736000000000ULL;
    return ticks > k_epoch_diff ? (ticks - k_epoch_diff) / 10000ULL : 0ULL;
}

static void agni_fr_mkdirs_w(const wchar_t* dir_w)
{
    wchar_t tmp[AGNI_CRASH_DIR_CAP];
    size_t len = wcslen(dir_w);
    if (len == 0 || len >= AGNI_CRASH_DIR_CAP)
    {
        return;
    }
    memcpy(tmp, dir_w, (len + 1) * sizeof(wchar_t));
    size_t start = 0;
    if (len >= 3 && tmp[1] == L':' && (tmp[2] == L'\\' || tmp[2] == L'/'))
    {
        start = 3;
    }
    else if (len >= 2 && (tmp[0] == L'\\' || tmp[0] == L'/') && (tmp[1] == L'\\' || tmp[1] == L'/'))
    {
        start = 2;
    }
    for (size_t i = start; i < len; ++i)
    {
        if (tmp[i] == L'\\' || tmp[i] == L'/')
        {
            wchar_t saved = tmp[i];
            tmp[i] = L'\0';
            if (tmp[0] != L'\0')
            {
                CreateDirectoryW(tmp, NULL);
            }
            tmp[i] = saved;
        }
    }
    CreateDirectoryW(tmp, NULL);
}

static const char* agni_fr_exc_name(DWORD code, char out[32])
{
    switch (code)
    {
    case EXCEPTION_ACCESS_VIOLATION:
        return "EXCEPTION_ACCESS_VIOLATION";
    case EXCEPTION_STACK_OVERFLOW:
        return "EXCEPTION_STACK_OVERFLOW";
    case EXCEPTION_ILLEGAL_INSTRUCTION:
        return "EXCEPTION_ILLEGAL_INSTRUCTION";
    case EXCEPTION_INT_DIVIDE_BY_ZERO:
        return "EXCEPTION_INT_DIVIDE_BY_ZERO";
    case EXCEPTION_FLT_DIVIDE_BY_ZERO:
        return "EXCEPTION_FLT_DIVIDE_BY_ZERO";
    case EXCEPTION_ARRAY_BOUNDS_EXCEEDED:
        return "EXCEPTION_ARRAY_BOUNDS_EXCEEDED";
    case EXCEPTION_DATATYPE_MISALIGNMENT:
        return "EXCEPTION_DATATYPE_MISALIGNMENT";
    case EXCEPTION_BREAKPOINT:
        return "EXCEPTION_BREAKPOINT";
    case EXCEPTION_IN_PAGE_ERROR:
        return "EXCEPTION_IN_PAGE_ERROR";
    default:
        snprintf(out, 32, "EXCEPTION_0x%08lx", (unsigned long)code);
        return out;
    }
}

AGNI_FR_NOINLINE static int agni_fr_emit_frame(AgniFrBuf* b, unsigned index, DWORD64 addr, int is_return, HANDLE proc,
                                               AgniFrSymFromAddrFn sym_from_addr, AgniFrSymGetLineFn sym_get_line)
{
    const size_t saved_len = b->len;
    const int saved_overflow = b->overflow;
    if (b->len + 128 + AGNI_FR_TRAILER_RESERVE >= b->cap)
    {
        return 0;
    }
    if (index > 0)
    {
        agni_fr_put_char(b, ',');
    }
    DWORD64 lookup = (is_return && addr > 0) ? (addr - 1) : addr;
    char sym_name[256];
    sym_name[0] = '\0';
    char file_name[512];
    file_name[0] = '\0';
    uint64_t line_no = 0;

    if (sym_from_addr)
    {
        union
        {
            SYMBOL_INFO info;
            char raw[sizeof(SYMBOL_INFO) + 256];
        } sym_storage;
        memset(&sym_storage, 0, sizeof(sym_storage));
        PSYMBOL_INFO si = &sym_storage.info;
        si->SizeOfStruct = sizeof(SYMBOL_INFO);
        si->MaxNameLen = 255;
        DWORD64 disp64 = 0;
        if (sym_from_addr(proc, lookup, &disp64, si) && si->NameLen > 0)
        {
            size_t copy_len = si->NameLen < 255 ? (size_t)si->NameLen : 255;
            memcpy(sym_name, si->Name, copy_len);
            sym_name[copy_len] = '\0';
        }
    }
    if (sym_get_line)
    {
        IMAGEHLP_LINE64 li;
        memset(&li, 0, sizeof(li));
        li.SizeOfStruct = sizeof(li);
        DWORD disp32 = 0;
        if (sym_get_line(proc, lookup, &disp32, &li) && li.FileName)
        {
            size_t copy_len = strlen(li.FileName);
            if (copy_len >= sizeof(file_name))
            {
                copy_len = sizeof(file_name) - 1;
            }
            memcpy(file_name, li.FileName, copy_len);
            file_name[copy_len] = '\0';
            line_no = (uint64_t)li.LineNumber;
        }
    }

    agni_fr_put_str(b, "{\"index\":");
    agni_fr_put_u64(b, (uint64_t)index);
    agni_fr_put_str(b, ",\"address\":");
    agni_fr_put_char(b, '"');
    agni_fr_put_hex(b, (uint64_t)addr);
    agni_fr_put_char(b, '"');
    agni_fr_put_str(b, ",\"symbol\":");
    agni_fr_put_json_str_capped(b, sym_name, strlen(sym_name), 512);
    agni_fr_put_str(b, ",\"file\":");
    agni_fr_put_json_str_capped(b, file_name, strlen(file_name), 1024);
    agni_fr_put_str(b, ",\"line\":");
    agni_fr_put_u64(b, line_no);
    agni_fr_put_char(b, '}');

    if (b->overflow || b->len + AGNI_FR_TRAILER_RESERVE >= b->cap)
    {
        b->len = saved_len;
        b->data[b->len] = '\0';
        b->overflow = saved_overflow;
        return 0;
    }
    return 1;
}

static void agni_fr_write_json_body(const char* sig_name, const AgniPanicInfo* panic_info, EXCEPTION_POINTERS* ep,
                                    DWORD fault_tid, void* const* captured_frames, USHORT captured_count,
                                    int allow_dbghelp)
{
    agni_fr_mkdirs_w(agni_fr_dir_w);

    DWORD pid = GetCurrentProcessId();
    uint64_t ts = agni_fr_ts_ms();

    wchar_t tmp_path[AGNI_CRASH_DIR_CAP + 128];
    wchar_t final_path[AGNI_CRASH_DIR_CAP + 128];
    swprintf(final_path, AGNI_CRASH_DIR_CAP + 128, L"%ls\\agni-crash-%lu-%llu.crash.json", agni_fr_dir_w,
             (unsigned long)pid, (unsigned long long)ts);
    swprintf(tmp_path, AGNI_CRASH_DIR_CAP + 128, L"%ls\\agni-crash-%lu-%llu.crash.json.tmp", agni_fr_dir_w,
             (unsigned long)pid, (unsigned long long)ts);

    AgniFrBuf b;
    b.data = agni_fr_buf;
    b.cap = sizeof(agni_fr_buf);
    b.len = 0;
    b.overflow = 0;
    b.data[0] = '\0';

    agni_fr_put_str(&b, "{\"schema_version\":\"1.0\",\"signal\":");
    agni_fr_put_json_str_capped(&b, sig_name ? sig_name : "unknown", sig_name ? strlen(sig_name) : 7, 128);

    agni_fr_put_str(&b, ",\"panic_message\":");
    if (panic_info && panic_info->message.ptr)
    {
        agni_fr_put_json_str_capped(&b, panic_info->message.ptr, panic_info->message.len, 4096);
    }
    else
    {
        agni_fr_put_str(&b, "null");
    }

    agni_fr_put_str(&b, ",\"panic_file\":");
    if (panic_info && panic_info->file.ptr)
    {
        agni_fr_put_json_str_capped(&b, panic_info->file.ptr, panic_info->file.len, 1024);
    }
    else
    {
        agni_fr_put_str(&b, "null");
    }

    agni_fr_put_str(&b, ",\"panic_line\":");
    agni_fr_put_u64(&b, panic_info ? panic_info->line : 0ULL);

    agni_fr_put_str(&b, ",\"process_id\":");
    agni_fr_put_u64(&b, (uint64_t)pid);
    agni_fr_put_str(&b, ",\"thread_id\":");
    agni_fr_put_u64(&b, (uint64_t)fault_tid);

    // Enumerate process threads via Toolhelp32.
    agni_fr_put_str(&b, ",\"threads\":[");
    unsigned th_count = 0;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap != INVALID_HANDLE_VALUE)
    {
        THREADENTRY32 te;
        memset(&te, 0, sizeof(te));
        te.dwSize = sizeof(te);
        if (Thread32First(snap, &te))
        {
            do
            {
                if (te.th32OwnerProcessID == pid && th_count < 128)
                {
                    const size_t saved_len = b.len;
                    const int saved_ov = b.overflow;
                    if (th_count > 0)
                    {
                        agni_fr_put_char(&b, ',');
                    }
                    agni_fr_put_str(&b, "{\"thread_id\":");
                    agni_fr_put_u64(&b, (uint64_t)te.th32ThreadID);
                    agni_fr_put_str(&b, ",\"current\":");
                    agni_fr_put_str(&b, te.th32ThreadID == fault_tid ? "true" : "false");
                    agni_fr_put_char(&b, '}');
                    if (b.overflow || b.len + AGNI_FR_TRAILER_RESERVE >= b.cap)
                    {
                        b.len = saved_len;
                        b.data[b.len] = '\0';
                        b.overflow = saved_ov;
                        break;
                    }
                    ++th_count;
                }
            } while (Thread32Next(snap, &te));
        }
        CloseHandle(snap);
    }
    if (th_count == 0)
    {
        agni_fr_put_str(&b, "{\"thread_id\":");
        agni_fr_put_u64(&b, (uint64_t)fault_tid);
        agni_fr_put_str(&b, ",\"current\":true}");
    }
    agni_fr_put_char(&b, ']');

    // Symbolize stack frames dynamically via dbghelp.dll only when safe.
    HANDLE proc = GetCurrentProcess();
    HMODULE dbg = NULL;
    AgniFrSymInitFn sym_init = NULL;
    AgniFrSymSetOptsFn sym_set_opts = NULL;
    AgniFrSymFromAddrFn sym_from_addr = NULL;
    AgniFrSymGetLineFn sym_get_line = NULL;
    AgniFrSymCleanupFn sym_cleanup = NULL;
    int sym_inited = 0;
    if (allow_dbghelp)
    {
        dbg = LoadLibraryExW(L"dbghelp.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (dbg)
        {
            sym_init = (AgniFrSymInitFn)(void*)GetProcAddress(dbg, "SymInitialize");
            sym_set_opts = (AgniFrSymSetOptsFn)(void*)GetProcAddress(dbg, "SymSetOptions");
            sym_from_addr = (AgniFrSymFromAddrFn)(void*)GetProcAddress(dbg, "SymFromAddr");
            sym_get_line = (AgniFrSymGetLineFn)(void*)GetProcAddress(dbg, "SymGetLineFromAddr64");
            sym_cleanup = (AgniFrSymCleanupFn)(void*)GetProcAddress(dbg, "SymCleanup");
            if (sym_set_opts)
            {
                sym_set_opts(SYMOPT_LOAD_LINES | SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS);
            }
            if (sym_init)
            {
                sym_inited = sym_init(proc, NULL, TRUE) ? 1 : 0;
            }
        }
    }

    AgniFrSymFromAddrFn active_from_addr = sym_inited ? sym_from_addr : NULL;
    AgniFrSymGetLineFn active_get_line = sym_inited ? sym_get_line : NULL;

    agni_fr_put_str(&b, ",\"frames\":[");
    unsigned out_idx = 0;
    if (ep && ep->ExceptionRecord && ep->ExceptionRecord->ExceptionAddress)
    {
        DWORD64 fault_addr = (DWORD64)(uintptr_t)ep->ExceptionRecord->ExceptionAddress;
        if (agni_fr_emit_frame(&b, out_idx, fault_addr, 0, proc, active_from_addr, active_get_line))
        {
            ++out_idx;
        }
    }
    for (USHORT i = 0; i < captured_count && out_idx < 64; ++i)
    {
        DWORD64 addr = (DWORD64)(uintptr_t)captured_frames[i];
        if (!agni_fr_emit_frame(&b, out_idx, addr, 1, proc, active_from_addr, active_get_line))
        {
            break;
        }
        ++out_idx;
    }
    agni_fr_put_str(&b, "]}\n");

    if (sym_inited && sym_cleanup)
    {
        sym_cleanup(proc);
    }
    if (dbg)
    {
        FreeLibrary(dbg);
    }

    if (b.overflow)
    {
        return;
    }

    HANDLE h = CreateFileW(tmp_path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h != INVALID_HANDLE_VALUE)
    {
        size_t total = 0;
        int write_ok = 1;
        while (total < b.len)
        {
            DWORD chunk = (DWORD)((b.len - total) > 65536 ? 65536 : (b.len - total));
            DWORD written = 0;
            if (!WriteFile(h, b.data + total, chunk, &written, NULL) || written == 0)
            {
                write_ok = 0;
                break;
            }
            total += (size_t)written;
        }
        CloseHandle(h);
        if (write_ok)
        {
            MoveFileExW(tmp_path, final_path, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
        }
        else
        {
            DeleteFileW(tmp_path);
        }
    }
}

typedef struct
{
    const char* sig_name;
    EXCEPTION_POINTERS* ep;
    DWORD fault_tid;
} AgniFrSoReq;

static AgniFrSoReq agni_fr_so_req;

static DWORD WINAPI agni_fr_so_worker(LPVOID param)
{
    AgniFrSoReq* req = (AgniFrSoReq*)param;
    agni_fr_write_json_body(req->sig_name, NULL, req->ep, req->fault_tid, NULL, 0, 1);
    return 0;
}

AGNI_FR_NOINLINE static void agni_fr_write_json(const char* sig_name, const AgniPanicInfo* panic_info,
                                                EXCEPTION_POINTERS* ep, unsigned skip_frames)
{
    if (!agni_fr_ensure_dir())
    {
        return;
    }
    const uint64_t self_tid = (uint64_t)GetCurrentThreadId();
    uint64_t expected = 0;
    if (!__atomic_compare_exchange_n(&agni_fr_owner_tid, &expected, self_tid, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
    {
        if (expected == self_tid)
        {
            return;
        }
        // Wait for the owning thread to finish writing before allowing process exit.
        while (__atomic_load_n(&agni_fr_done, __ATOMIC_ACQUIRE) == 0)
        {
            Sleep(10);
        }
        return;
    }

    const int is_so = (ep && ep->ExceptionRecord && ep->ExceptionRecord->ExceptionCode == EXCEPTION_STACK_OVERFLOW);
    if (is_so)
    {
        // Offload DbgHelp symbolization to a fresh stack on stack overflow.
        // Static storage avoids UAF if the worker outlives the 5s wait.
        agni_fr_so_req.sig_name = sig_name;
        agni_fr_so_req.ep = ep;
        agni_fr_so_req.fault_tid = (DWORD)self_tid;
        HANDLE worker = CreateThread(NULL, 128 * 1024, agni_fr_so_worker, &agni_fr_so_req, 0, NULL);
        if (worker != NULL)
        {
            WaitForSingleObject(worker, 5000);
            CloseHandle(worker);
        }
        else
        {
            agni_fr_write_json_body(sig_name, NULL, ep, (DWORD)self_tid, NULL, 0, 0);
        }
    }
    else
    {
        void* frames[64];
        USHORT count = RtlCaptureStackBackTrace(1 + skip_frames, 64, frames, NULL);
        agni_fr_write_json_body(sig_name, panic_info, ep, (DWORD)self_tid, frames, count, 1);
    }
    __atomic_store_n(&agni_fr_done, 1, __ATOMIC_RELEASE);
}

AGNI_FR_NOINLINE static void agni_fr_record_exception(EXCEPTION_POINTERS* ep)
{
    if (!agni_fr_ensure_dir())
    {
        return;
    }
    char code_buf[32];
    DWORD code = (ep && ep->ExceptionRecord) ? ep->ExceptionRecord->ExceptionCode : 0;
    agni_fr_write_json(agni_fr_exc_name(code, code_buf), NULL, ep, 1);
}

AGNI_FR_NOINLINE static void agni_flight_record_panic(const AgniPanicInfo* info)
{
    if (!agni_fr_ensure_dir())
    {
        return;
    }
    agni_fr_write_json("panic", info, NULL, 1);
}

static LONG WINAPI agni_fr_exception_filter(EXCEPTION_POINTERS* ep)
{
#if !defined(__OPTIMIZE__)
    agni_fr_record_exception(ep);
#endif
    if (agni_fr_prev_filter != NULL)
    {
        return agni_fr_prev_filter(ep);
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

static void __cdecl agni_fr_abrt_handler(int signo)
{
    agni_fr_write_json("SIGABRT", NULL, NULL, 1);
    signal(signo, agni_fr_prev_abrt ? agni_fr_prev_abrt : SIG_DFL);
    raise(signo);
}

static void agni_rt_flight_recorder_auto_init(void)
{
    if (__atomic_load_n(&agni_fr_handlers_installed, __ATOMIC_ACQUIRE) != 0)
    {
        return;
    }
    if (!agni_fr_ensure_dir())
    {
        return;
    }
    if (__atomic_exchange_n(&agni_fr_handlers_installed, 1, __ATOMIC_ACQ_REL) != 0)
    {
        return;
    }
    agni_fr_mkdirs_w(agni_fr_dir_w);
    agni_crash_stack_init();
    agni_rt_set_thread_stack_init_hook(agni_crash_stack_init);
    agni_fr_prev_filter = SetUnhandledExceptionFilter(agni_fr_exception_filter);
    agni_fr_prev_abrt = signal(SIGABRT, agni_fr_abrt_handler);
}
#endif

#else

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#if defined(__linux__) || defined(__APPLE__)
#include <dlfcn.h>
#if defined(__APPLE__)
#include <unwind.h>
#endif
#endif

#define AGNI_CRASH_ERR_NOT_EXE (-1)
#define AGNI_CRASH_ERR_ALREADY (-2)
#define AGNI_CRASH_ERR_INVALID (-3)
// Per-thread signal stack (the handler runs here when the thread's own stack overflowed).
#define AGNI_CRASH_ALTSTACK_SIZE (64 * 1024)
// How far below a thread's lowest stack address a fault still counts as an overflow: the main
// thread's guard gap (Linux stack_guard_gap, 256 pages) and one large frame past it.
#define AGNI_CRASH_GUARD_SLACK (1024 * 1024)
// Report names: <16 hex ns timestamp>-<pid>-<6-digit seq>.txt (as the Windows <name>.dmp).
#define AGNI_CRASH_NAME_CAP 64

static int agni_crash_installed = 0;
static pthread_mutex_t agni_crash_posix_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_t agni_install_thread;
static char agni_crash_dir_posix[1024];
static uint32_t agni_crash_keep_last = 5;
static uint64_t agni_crash_seq = 0;
#if !defined(__OPTIMIZE__)
static void agni_fr_record_signal(int signo, const siginfo_t* info);
#endif
static stack_t agni_prev_altstack;
static int agni_have_prev_altstack = 0;
static void* agni_install_altstack = NULL;
static pthread_key_t agni_altstack_key;
static int agni_altstack_key_ok = 0;
static struct sigaction agni_old_segv, agni_old_bus, agni_old_ill, agni_old_fpe, agni_old_abrt;
// Each signal stack this file maps starts with this header: the owning thread's stack [lo, hi)
// for the P0007 test, recorded by the stack-init hook (never in the handler: pthread_getattr_np
// is not async-signal-safe). The handler finds it through sigaltstack (the bottom of the stack
// it runs on, so always mapped); a foreign signal stack fails the magic check. Not __thread: the
// runtime object is linked into shared libraries too, where local-exec TLS cannot link.
#define AGNI_ALTSTACK_MAGIC 0x6372757873746b31ULL // "agnistk1"
typedef struct AgniAltstackHeader
{
    uint64_t magic;
    uintptr_t lo;
    uintptr_t hi;
    uint64_t check; // magic ^ lo ^ hi
} AgniAltstackHeader;

// Async-signal-safe full string write. Returns 0 on success or positive errno on failure.
static int agni_write_fd_str(int fd, const char* s)
{
    size_t len = 0;
    while (s[len])
    {
        ++len;
    }
    while (len > 0)
    {
        ssize_t w = write(fd, s, len);
        if (w < 0)
        {
            if (errno == EINTR)
            {
                continue;
            }
            return errno ? errno : EIO;
        }
        if (w == 0)
        {
            return EIO;
        }
        s += w;
        len -= (size_t)w;
    }
    return 0;
}

// `val` in decimal or lower-case hex, at least `width` digits (zero padded).
static void agni_fmt_u64(char* out, uint64_t val, int hex, int width)
{
    char tmp[32];
    int n = 0;
    if (hex)
    {
        do
        {
            unsigned d = (unsigned)(val & 0xFU);
            tmp[n++] = (char)(d < 10 ? ('0' + d) : ('a' + (d - 10)));
            val >>= 4;
        } while (val);
    }
    else
    {
        do
        {
            tmp[n++] = (char)('0' + (val % 10));
            val /= 10;
        } while (val);
    }
    while (n < width && n < (int)sizeof(tmp))
    {
        tmp[n++] = '0';
    }
    for (int i = 0; i < n; ++i)
    {
        out[i] = tmp[n - 1 - i];
    }
    out[n] = '\0';
}

// Async-signal-safe: a fresh report name (clock_gettime, getpid and an atomic are all safe).
static void agni_crash_name(char* out)
{
    struct timespec ts;
    uint64_t ns = 0;
    if (clock_gettime(CLOCK_REALTIME, &ts) == 0)
    {
        ns = (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
    }
    uint64_t seq = __atomic_add_fetch(&agni_crash_seq, 1, __ATOMIC_RELAXED);
    char part[32];
    size_t n = 0;
    agni_fmt_u64(part, ns, 1, 16);
    for (size_t i = 0; part[i]; ++i)
    {
        out[n++] = part[i];
    }
    out[n++] = '-';
    agni_fmt_u64(part, (uint64_t)getpid(), 0, 1);
    for (size_t i = 0; part[i]; ++i)
    {
        out[n++] = part[i];
    }
    out[n++] = '-';
    agni_fmt_u64(part, seq, 0, 6);
    for (size_t i = 0; part[i]; ++i)
    {
        out[n++] = part[i];
    }
    const char* suffix = ".txt";
    for (size_t i = 0; suffix[i]; ++i)
    {
        out[n++] = suffix[i];
    }
    out[n] = '\0';
}

// `<dir>/<name>` into `path` (cap bytes); 0 when it does not fit.
static int agni_crash_join(char* path, size_t cap, const char* dir, const char* name)
{
    size_t n = 0;
    for (size_t i = 0; dir[i]; ++i)
    {
        if (n + 1 >= cap)
        {
            return 0;
        }
        path[n++] = dir[i];
    }
    if (n + 1 >= cap)
    {
        return 0;
    }
    path[n++] = '/';
    for (size_t i = 0; name[i]; ++i)
    {
        if (n + 1 >= cap)
        {
            return 0;
        }
        path[n++] = name[i];
    }
    path[n] = '\0';
    return 1;
}

// Whether `name` is a std-generated report name (only those are ever pruned).
static int agni_crash_is_report_name(const char* name)
{
    size_t i = 0;
    for (; i < 16; ++i)
    {
        char c = name[i];
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f')))
        {
            return 0;
        }
    }
    if (name[i++] != '-')
    {
        return 0;
    }
    size_t digits = 0;
    while (name[i] >= '0' && name[i] <= '9')
    {
        ++i;
        ++digits;
    }
    if (digits == 0 || name[i++] != '-')
    {
        return 0;
    }
    digits = 0;
    while (name[i] >= '0' && name[i] <= '9')
    {
        ++i;
        ++digits;
    }
    return digits >= 6 && strcmp(name + i, ".txt") == 0;
}

static int agni_crash_name_cmp(const void* a, const void* b)
{
    return strcmp((const char*)a, (const char*)b);
}

// Keeps the newest `keep` std-generated reports in `dir` (names sort by timestamp first).
// `limited == 0` keeps everything. `limited != 0 && keep == 0` removes all owned reports
// (e.g., reserving a slot for a fault report when `keep_last == 1`).
// Never runs in the signal handler (opendir / qsort allocate).
static void agni_prune_crash_dir_posix_impl(const char* dir, int limited, uint32_t keep)
{
    if (!limited || !dir || !dir[0])
    {
        return;
    }
    DIR* d = opendir(dir);
    if (!d)
    {
        return;
    }
    char (*names)[AGNI_CRASH_NAME_CAP] = NULL;
    size_t count = 0;
    size_t cap = 0;
    struct dirent* e;
    while ((e = readdir(d)) != NULL)
    {
        if (strlen(e->d_name) >= AGNI_CRASH_NAME_CAP || !agni_crash_is_report_name(e->d_name))
        {
            continue;
        }
        if (count == cap)
        {
            size_t next = cap ? cap * 2 : 16;
            void* grown = realloc(names, next * AGNI_CRASH_NAME_CAP);
            if (!grown)
            {
                break;
            }
            names = grown;
            cap = next;
        }
        memcpy(names[count], e->d_name, strlen(e->d_name) + 1);
        ++count;
    }
    closedir(d);
    if (count > keep)
    {
        qsort(names, count, AGNI_CRASH_NAME_CAP, agni_crash_name_cmp);
        for (size_t i = 0; i < count - keep; ++i)
        {
            char path[1152];
            if (agni_crash_join(path, sizeof(path), dir, names[i]) && unlink(path) != 0)
            {
                break; // a file we may not remove stays the oldest: stop, never spin
            }
        }
    }
    free(names);
}

// `keep_last == 0` means unlimited retention; otherwise reserves `reserve` slots within `keep_last`.
static void agni_prune_crash_dir_posix(const char* dir, uint32_t keep_last, uint32_t reserve)
{
    if (keep_last == 0)
    {
        return;
    }
    uint32_t keep = keep_last > reserve ? keep_last - reserve : 0;
    agni_prune_crash_dir_posix_impl(dir, 1, keep);
}

static void agni_altstack_free(void* stack)
{
    if (stack)
    {
        stack_t off;
        memset(&off, 0, sizeof(off));
        off.ss_flags = SS_DISABLE;
        sigaltstack(&off, NULL);
        munmap(stack, AGNI_CRASH_ALTSTACK_SIZE);
    }
}

static void agni_record_stack_bounds(AgniAltstackHeader* h)
{
    uintptr_t lo = 0;
    uintptr_t hi = 0;
#if defined(__linux__)
    pthread_attr_t attr;
    if (pthread_getattr_np(pthread_self(), &attr) == 0)
    {
        void* addr = NULL;
        size_t size = 0;
        if (pthread_attr_getstack(&attr, &addr, &size) == 0 && addr && size)
        {
            lo = (uintptr_t)addr;
            hi = (uintptr_t)addr + size;
        }
        pthread_attr_destroy(&attr);
    }
#elif defined(__APPLE__)
    hi = (uintptr_t)pthread_get_stackaddr_np(pthread_self());
    size_t size = pthread_get_stacksize_np(pthread_self());
    lo = (hi && size) ? hi - size : 0;
    if (!lo)
    {
        hi = 0;
    }
#endif
    h->lo = lo;
    h->hi = hi;
    h->magic = AGNI_ALTSTACK_MAGIC;
    h->check = AGNI_ALTSTACK_MAGIC ^ (uint64_t)lo ^ (uint64_t)hi;
}

// The header at the bottom of the signal stack this thread has registered, or NULL when it is
// not one this file mapped. Async-signal-safe (one syscall, reads of the registered stack).
static AgniAltstackHeader* agni_current_altstack_header(void)
{
    stack_t cur;
    if (sigaltstack(NULL, &cur) != 0 || (cur.ss_flags & SS_DISABLE) != 0 || !cur.ss_sp ||
        cur.ss_size < sizeof(AgniAltstackHeader))
    {
        return NULL;
    }
    AgniAltstackHeader* h = (AgniAltstackHeader*)cur.ss_sp;
    if (h->magic != AGNI_ALTSTACK_MAGIC || h->check != (AGNI_ALTSTACK_MAGIC ^ (uint64_t)h->lo ^ (uint64_t)h->hi))
    {
        return NULL;
    }
    return h;
}

// Maps a signal stack whose header holds the calling thread's stack bounds; NULL on failure.
static void* agni_altstack_map(void)
{
    void* stack = mmap(NULL, AGNI_CRASH_ALTSTACK_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (stack == MAP_FAILED)
    {
        return NULL;
    }
    agni_record_stack_bounds((AgniAltstackHeader*)stack);
    return stack;
}

// The stack-init hook (std threads in run_job; thread::adopt_current): gives the thread its own
// signal stack holding its stack bounds, freed at thread exit (RO review 6). Idempotent: a
// thread on one of ours refreshes the bounds; a foreign signal stack is kept as is.
static void agni_crash_stack_init(void)
{
    stack_t cur;
    if (sigaltstack(NULL, &cur) == 0 && (cur.ss_flags & SS_DISABLE) == 0)
    {
        AgniAltstackHeader* h = agni_current_altstack_header();
        if (h)
        {
            agni_record_stack_bounds(h);
        }
        return;
    }
    void* stack = agni_altstack_map();
    if (!stack)
    {
        return;
    }
    stack_t ss;
    memset(&ss, 0, sizeof(ss));
    ss.ss_sp = stack;
    ss.ss_size = AGNI_CRASH_ALTSTACK_SIZE;
    if (sigaltstack(&ss, NULL) != 0)
    {
        munmap(stack, AGNI_CRASH_ALTSTACK_SIZE);
        return;
    }
    if (agni_altstack_key_ok)
    {
        pthread_setspecific(agni_altstack_key, stack);
    }
}

// P0007 = a SIGSEGV / SIGBUS whose address lies in, or just below, the faulting thread's stack.
// Not the si_code: main-thread guard-gap faults are SEGV_MAPERR and a write to a read-only page
// is SEGV_ACCERR (RO review 7).
static int agni_is_stack_overflow(int signo, const siginfo_t* info)
{
    if ((signo != SIGSEGV && signo != SIGBUS) || !info)
    {
        return 0;
    }
    const AgniAltstackHeader* h = agni_current_altstack_header();
    if (!h || h->hi == 0)
    {
        return 0;
    }
    uintptr_t addr = (uintptr_t)info->si_addr;
    uintptr_t floor = h->lo > AGNI_CRASH_GUARD_SLACK ? h->lo - AGNI_CRASH_GUARD_SLACK : 0;
    return addr >= floor && addr < h->hi;
}

static void agni_posix_crash_handler(int signo, siginfo_t* info, void* uctx)
{
    (void)uctx;
    int saved_errno = errno;
    char name[AGNI_CRASH_NAME_CAP];
    char path[1152];
    agni_crash_name(name);
    int fd = -1;
    if (agni_crash_join(path, sizeof(path), agni_crash_dir_posix, name))
    {
        fd = open(path, O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC | O_NOFOLLOW, 0600);
    }
    char num[32];
    char addr[32];
    agni_fmt_u64(num, (uint64_t)signo, 0, 1);
    agni_fmt_u64(addr, info ? (uint64_t)(uintptr_t)info->si_addr : 0, 1, 1);
    const int so = agni_is_stack_overflow(signo, info);
#if !defined(__OPTIMIZE__)
    agni_fr_record_signal(signo, info);
#endif

    if (fd >= 0)
    {
        (void)agni_write_fd_str(fd, "agni-crash-1\nsignal=");
        (void)agni_write_fd_str(fd, num);
        (void)agni_write_fd_str(fd, "\naddress=0x");
        (void)agni_write_fd_str(fd, addr);
        (void)agni_write_fd_str(fd, "\n");
        if (so)
        {
            (void)agni_write_fd_str(fd, "error=P0007 stack overflow\n");
        }
        close(fd);
    }
    (void)agni_write_fd_str(STDERR_FILENO, "agni-crash-1 signal=");
    (void)agni_write_fd_str(STDERR_FILENO, num);
    if (so)
    {
        (void)agni_write_fd_str(STDERR_FILENO, " P0007 stack overflow");
    }
    (void)agni_write_fd_str(STDERR_FILENO, "\n");

    // Re-raise under the previous disposition (SIG_DFL unless someone else had one) so a core
    // is written when policy allows and the parent sees WIFSIGNALED (RO review 8). The signal
    // stays blocked until this handler returns; a hardware fault re-executes into the same
    // signal, a raised one (abort) is delivered pending.
    const struct sigaction* old = signo == SIGSEGV  ? &agni_old_segv
                                  : signo == SIGBUS ? &agni_old_bus
                                  : signo == SIGILL ? &agni_old_ill
                                  : signo == SIGFPE ? &agni_old_fpe
                                                    : &agni_old_abrt;
    if (sigaction(signo, old, NULL) != 0)
    {
        struct sigaction dfl;
        memset(&dfl, 0, sizeof(dfl));
        dfl.sa_handler = SIG_DFL;
        sigemptyset(&dfl.sa_mask);
        sigaction(signo, &dfl, NULL);
    }
    raise(signo);
    errno = saved_errno;
}

int agni_rt_crash_install(const char* dir_utf8, size_t dir_len, int dump_kind, uint32_t keep_last)
{
    (void)dump_kind;
    if (agni_rt_is_executable() == 0)
    {
        return AGNI_CRASH_ERR_NOT_EXE;
    }
    pthread_mutex_lock(&agni_crash_posix_lock);
    if (__atomic_load_n(&agni_crash_installed, __ATOMIC_RELAXED))
    {
        pthread_mutex_unlock(&agni_crash_posix_lock);
        return AGNI_CRASH_ERR_ALREADY;
    }
    if (!dir_utf8 || dir_len == 0 || dir_len >= sizeof(agni_crash_dir_posix) || memchr(dir_utf8, '\0', dir_len) != NULL)
    {
        pthread_mutex_unlock(&agni_crash_posix_lock);
        return AGNI_CRASH_ERR_INVALID;
    }
    memcpy(agni_crash_dir_posix, dir_utf8, dir_len);
    agni_crash_dir_posix[dir_len] = '\0';
    while (dir_len > 1 && agni_crash_dir_posix[dir_len - 1] == '/')
    {
        agni_crash_dir_posix[--dir_len] = '\0';
    }
    agni_crash_keep_last = keep_last;
    // Room for this run's fault report within keep_last (the handler cannot prune).
    agni_prune_crash_dir_posix(agni_crash_dir_posix, keep_last, 1);

    if (!agni_altstack_key_ok && pthread_key_create(&agni_altstack_key, agni_altstack_free) == 0)
    {
        agni_altstack_key_ok = 1;
    }
    // The installing thread: reuse an existing Agni signal stack (e.g. after a cross-thread
    // drop) so reinstall never leaks an untracked mmap; otherwise map and own a new one.
    AgniAltstackHeader* existing = agni_current_altstack_header();
    if (existing != NULL)
    {
        agni_record_stack_bounds(existing);
        agni_install_thread = pthread_self();
        agni_install_altstack = NULL;
        agni_have_prev_altstack = 0;
    }
    else
    {
        void* stack = agni_altstack_map();
        if (!stack)
        {
            int err = errno ? errno : ENOMEM;
            pthread_mutex_unlock(&agni_crash_posix_lock);
            return err;
        }
        stack_t ss;
        memset(&ss, 0, sizeof(ss));
        ss.ss_sp = stack;
        ss.ss_size = AGNI_CRASH_ALTSTACK_SIZE;
        if (sigaltstack(&ss, &agni_prev_altstack) != 0)
        {
            int err = errno;
            munmap(stack, AGNI_CRASH_ALTSTACK_SIZE);
            pthread_mutex_unlock(&agni_crash_posix_lock);
            return err;
        }
        if (agni_altstack_key_ok && pthread_getspecific(agni_altstack_key) == NULL)
        {
            pthread_setspecific(agni_altstack_key, stack);
        }
        agni_install_thread = pthread_self();
        agni_install_altstack = stack;
        agni_have_prev_altstack = 1;
    }

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = agni_posix_crash_handler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_ONSTACK | SA_SIGINFO | SA_RESETHAND;
    sigaction(SIGSEGV, &sa, &agni_old_segv);
    sigaction(SIGBUS, &sa, &agni_old_bus);
    sigaction(SIGILL, &sa, &agni_old_ill);
    sigaction(SIGFPE, &sa, &agni_old_fpe);
    sigaction(SIGABRT, &sa, &agni_old_abrt);
    // std threads (run_job) and adopted threads get their own signal stack (RO review 6).
    agni_rt_set_thread_stack_init_hook(agni_crash_stack_init);
    __atomic_store_n(&agni_crash_installed, 1, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&agni_crash_posix_lock);
    return 0;
}

int agni_rt_crash_dump_now(const char* dir_utf8, size_t dir_len, int dump_kind, uint32_t keep_last)
{
    (void)dump_kind;
    if (!dir_utf8 || dir_len == 0 || dir_len >= 1024 || memchr(dir_utf8, '\0', dir_len) != NULL)
    {
        return AGNI_CRASH_ERR_INVALID;
    }
    char dir[1024];
    memcpy(dir, dir_utf8, dir_len);
    dir[dir_len] = '\0';
    while (dir_len > 1 && dir[dir_len - 1] == '/')
    {
        dir[--dir_len] = '\0';
    }
    char name[AGNI_CRASH_NAME_CAP];
    char path[1152];
    agni_crash_name(name);
    if (!agni_crash_join(path, sizeof(path), dir, name))
    {
        return AGNI_CRASH_ERR_INVALID;
    }
    int fd = open(path, O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0)
    {
        return errno;
    }
    int write_err = agni_write_fd_str(fd, "agni-crash-1\ndump=manual\n");
    int close_rc = close(fd);
    int close_err = close_rc != 0 ? (errno ? errno : EIO) : 0;
    if (write_err != 0 || close_err != 0)
    {
        (void)unlink(path);
        return write_err != 0 ? write_err : close_err;
    }
    // While the handler is installed, reserve one slot for a fault report.
    uint32_t reserve = __atomic_load_n(&agni_crash_installed, __ATOMIC_ACQUIRE) ? 1u : 0u;
    agni_prune_crash_dir_posix(dir, keep_last, reserve);
    return 0;
}

void agni_rt_crash_uninstall(void)
{
    pthread_mutex_lock(&agni_crash_posix_lock);
    if (!__atomic_load_n(&agni_crash_installed, __ATOMIC_RELAXED))
    {
        pthread_mutex_unlock(&agni_crash_posix_lock);
        return;
    }
    agni_rt_set_thread_stack_init_hook(NULL);
    sigaction(SIGSEGV, &agni_old_segv, NULL);
    sigaction(SIGBUS, &agni_old_bus, NULL);
    sigaction(SIGILL, &agni_old_ill, NULL);
    sigaction(SIGFPE, &agni_old_fpe, NULL);
    sigaction(SIGABRT, &agni_old_abrt, NULL);
    if (agni_have_prev_altstack)
    {
        if (pthread_equal(pthread_self(), agni_install_thread))
        {
            if (sigaltstack(&agni_prev_altstack, NULL) == 0 && agni_install_altstack)
            {
                if (agni_altstack_key_ok && pthread_getspecific(agni_altstack_key) == agni_install_altstack)
                {
                    pthread_setspecific(agni_altstack_key, NULL);
                }
                munmap(agni_install_altstack, AGNI_CRASH_ALTSTACK_SIZE);
            }
        }
        // Else: cross-thread drop must not alter caller's sigaltstack or unmap the installing
        // thread's live signal stack; agni_altstack_key frees it when the installing thread exits.
        agni_install_altstack = NULL;
        agni_have_prev_altstack = 0;
    }
    __atomic_store_n(&agni_crash_installed, 0, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&agni_crash_posix_lock);
}

// ============================================================================
// Pillar 5b: Runtime Panic & Fault Flight Recorder (POSIX)
// Zero constructors / zero .init_array sections.
// - In -O0/dev builds, agni_rt_mark_executable() calls
//   agni_rt_flight_recorder_auto_init() to install signal handlers when
//   AGNI_FLIGHT_RECORDER=<dir> is set.
// - In -O2/release builds, panic/crash paths lazily inspect
//   AGNI_FLIGHT_RECORDER with zero startup overhead.
// ============================================================================

#if !defined(__OPTIMIZE__)
#define AGNI_FR_NOINLINE __attribute__((noinline))
#define AGNI_FR_TRAILER_RESERVE 32u

typedef struct
{
    char* data;
    size_t cap;
    size_t len;
    int overflow;
} AgniFrBuf;

static void agni_fr_put_char(AgniFrBuf* b, char c)
{
    if (b->len + 1 < b->cap)
    {
        b->data[b->len++] = c;
        b->data[b->len] = '\0';
    }
    else
    {
        b->overflow = 1;
    }
}

static void agni_fr_put_bytes(AgniFrBuf* b, const char* s, size_t n)
{
    if (!s || n == 0)
    {
        return;
    }
    if (b->len + 1 >= b->cap || n > b->cap - 1 - b->len)
    {
        b->overflow = 1;
        return;
    }
    memcpy(b->data + b->len, s, n);
    b->len += n;
    b->data[b->len] = '\0';
}

static void agni_fr_put_str(AgniFrBuf* b, const char* s)
{
    if (s)
    {
        agni_fr_put_bytes(b, s, strlen(s));
    }
}

static void agni_fr_put_u64(AgniFrBuf* b, uint64_t val)
{
    char tmp[32];
    agni_fmt_u64(tmp, val, 0, 1);
    agni_fr_put_str(b, tmp);
}

static void agni_fr_put_hex(AgniFrBuf* b, uint64_t val)
{
    char tmp[32];
    agni_fmt_u64(tmp, val, 1, 1);
    agni_fr_put_bytes(b, "0x", 2);
    agni_fr_put_str(b, tmp);
}

static void agni_fr_put_json_str_capped(AgniFrBuf* b, const char* s, size_t n, size_t max_bytes)
{
    static const char k_hex[] = "0123456789abcdef";
    agni_fr_put_char(b, '"');
    if (s)
    {
        size_t written = 0;
        int truncated = 0;
        for (size_t i = 0; i < n; ++i)
        {
            unsigned char c = (unsigned char)s[i];
            char esc[6];
            size_t elen = 1;
            switch (c)
            {
            case '"':
                esc[0] = '\\';
                esc[1] = '"';
                elen = 2;
                break;
            case '\\':
                esc[0] = '\\';
                esc[1] = '\\';
                elen = 2;
                break;
            case '\b':
                esc[0] = '\\';
                esc[1] = 'b';
                elen = 2;
                break;
            case '\f':
                esc[0] = '\\';
                esc[1] = 'f';
                elen = 2;
                break;
            case '\n':
                esc[0] = '\\';
                esc[1] = 'n';
                elen = 2;
                break;
            case '\r':
                esc[0] = '\\';
                esc[1] = 'r';
                elen = 2;
                break;
            case '\t':
                esc[0] = '\\';
                esc[1] = 't';
                elen = 2;
                break;
            default:
                if (c < 0x20U)
                {
                    esc[0] = '\\';
                    esc[1] = 'u';
                    esc[2] = '0';
                    esc[3] = '0';
                    esc[4] = k_hex[(c >> 4) & 0xFU];
                    esc[5] = k_hex[c & 0xFU];
                    elen = 6;
                }
                else
                {
                    esc[0] = (char)c;
                }
                break;
            }
            if (written + elen + 3 > max_bytes || b->len + elen + 4 + AGNI_FR_TRAILER_RESERVE >= b->cap)
            {
                truncated = 1;
                break;
            }
            memcpy(b->data + b->len, esc, elen);
            b->len += elen;
            b->data[b->len] = '\0';
            written += elen;
        }
        if (truncated && b->len + 4 + AGNI_FR_TRAILER_RESERVE < b->cap)
        {
            memcpy(b->data + b->len, "...", 3);
            b->len += 3;
            b->data[b->len] = '\0';
        }
    }
    agni_fr_put_char(b, '"');
}

// 0 = unchecked, 1 = enabled (agni_fr_dir populated), -1 = unset/disabled.
static int agni_fr_state = 0;
#if !defined(__OPTIMIZE__)
static int agni_fr_handlers_installed = 0;
static struct sigaction agni_fr_old_segv, agni_fr_old_bus, agni_fr_old_ill, agni_fr_old_fpe, agni_fr_old_abrt;
#endif
static uint64_t agni_fr_owner_tid = 0;
static int agni_fr_done = 0;
static char agni_fr_dir[1024];
static char agni_fr_buf[65536];

static int agni_fr_ensure_dir(void)
{
    int st = __atomic_load_n(&agni_fr_state, __ATOMIC_ACQUIRE);
    if (st != 0)
    {
        return st > 0;
    }
    const char* val = getenv("AGNI_FLIGHT_RECORDER");
    if (!val || val[0] == '\0')
    {
        __atomic_store_n(&agni_fr_state, -1, __ATOMIC_RELEASE);
        return 0;
    }
    size_t len = strlen(val);
    if (len == 0 || len >= sizeof(agni_fr_dir))
    {
        __atomic_store_n(&agni_fr_state, -1, __ATOMIC_RELEASE);
        return 0;
    }
    memcpy(agni_fr_dir, val, len + 1);
    while (len > 1 && agni_fr_dir[len - 1] == '/')
    {
        agni_fr_dir[--len] = '\0';
    }
    __atomic_store_n(&agni_fr_state, 1, __ATOMIC_RELEASE);
    return 1;
}

static uint64_t agni_fr_ts_ms(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_REALTIME, &ts) == 0)
    {
        return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000L);
    }
    return 0ULL;
}

static uint64_t agni_fr_current_tid(void)
{
#if defined(__linux__)
    return (uint64_t)syscall(SYS_gettid);
#else
    return (uint64_t)(uintptr_t)pthread_self();
#endif
}

static void agni_fr_mkdirs_posix(const char* dir)
{
    char tmp[1024];
    size_t len = strlen(dir);
    if (len == 0 || len >= sizeof(tmp))
    {
        return;
    }
    memcpy(tmp, dir, len + 1);
    for (size_t i = 1; i < len; ++i)
    {
        if (tmp[i] == '/')
        {
            tmp[i] = '\0';
            mkdir(tmp, 0755);
            tmp[i] = '/';
        }
    }
    mkdir(tmp, 0755);
}

static const char* agni_fr_sig_name(int signo, char out[24])
{
    switch (signo)
    {
    case SIGSEGV:
        return "SIGSEGV";
    case SIGBUS:
        return "SIGBUS";
    case SIGILL:
        return "SIGILL";
    case SIGFPE:
        return "SIGFPE";
    case SIGABRT:
        return "SIGABRT";
    default:
        out[0] = 'S';
        out[1] = 'I';
        out[2] = 'G';
        agni_fmt_u64(out + 3, (uint64_t)(signo >= 0 ? signo : 0), 0, 1);
        return out;
    }
}

#if defined(__linux__) && defined(SYS_getdents64)
struct AgniFrDirent64
{
    uint64_t d_ino;
    int64_t d_off;
    unsigned short d_reclen;
    unsigned char d_type;
    char d_name[1];
};
#endif

static void agni_fr_emit_threads(AgniFrBuf* b, uint64_t self_tid)
{
    unsigned th_count = 0;
#if defined(__linux__) && defined(SYS_getdents64)
    int tfd = open("/proc/self/task", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (tfd >= 0)
    {
        _Alignas(8) char dent_buf[4096];
        for (;;)
        {
            long nread = syscall(SYS_getdents64, tfd, dent_buf, sizeof(dent_buf));
            if (nread <= 0)
            {
                break;
            }
            for (long pos = 0; pos < nread && th_count < 128 && b->len + 1024 < b->cap;)
            {
                const struct AgniFrDirent64* d = (const struct AgniFrDirent64*)(const void*)(dent_buf + pos);
                if (d->d_reclen == 0)
                {
                    break;
                }
                const char* nm = d->d_name;
                if (nm[0] >= '0' && nm[0] <= '9')
                {
                    uint64_t tid = 0;
                    int ok = 1;
                    for (size_t i = 0; nm[i]; ++i)
                    {
                        if (nm[i] < '0' || nm[i] > '9')
                        {
                            ok = 0;
                            break;
                        }
                        tid = tid * 10ULL + (uint64_t)(nm[i] - '0');
                    }
                    if (ok && tid > 0)
                    {
                        const size_t saved_len = b->len;
                        const int saved_ov = b->overflow;
                        if (th_count > 0)
                        {
                            agni_fr_put_char(b, ',');
                        }
                        agni_fr_put_str(b, "{\"thread_id\":");
                        agni_fr_put_u64(b, tid);
                        agni_fr_put_str(b, ",\"current\":");
                        agni_fr_put_str(b, tid == self_tid ? "true" : "false");
                        agni_fr_put_char(b, '}');
                        if (b->overflow || b->len + AGNI_FR_TRAILER_RESERVE >= b->cap)
                        {
                            b->len = saved_len;
                            b->data[b->len] = '\0';
                            b->overflow = saved_ov;
                            close(tfd);
                            return;
                        }
                        ++th_count;
                    }
                }
                pos += (long)d->d_reclen;
            }
        }
        close(tfd);
    }
#endif
    if (th_count == 0)
    {
        agni_fr_put_str(b, "{\"thread_id\":");
        agni_fr_put_u64(b, self_tid);
        agni_fr_put_str(b, ",\"current\":true}");
    }
}

#if defined(__linux__) || defined(__APPLE__)
typedef struct
{
    AgniFrBuf* buf;
    unsigned skip;
    unsigned seen;
    unsigned index;
} AgniFrUnwindCtx;

AGNI_FR_NOINLINE static _Unwind_Reason_Code agni_fr_unwind_cb(struct _Unwind_Context* context, void* data)
{
    AgniFrUnwindCtx* ctx = (AgniFrUnwindCtx*)data;
    int ip_before_insn = 0;
    uintptr_t pc = _Unwind_GetIPInfo(context, &ip_before_insn);
    if (!pc)
    {
        return _URC_NO_REASON;
    }
    if (ctx->seen++ < ctx->skip)
    {
        return _URC_NO_REASON;
    }
    if (ctx->index >= 64 || ctx->buf->len + 128 + AGNI_FR_TRAILER_RESERVE >= ctx->buf->cap)
    {
        return _URC_END_OF_STACK;
    }
    const size_t saved_len = ctx->buf->len;
    const int saved_ov = ctx->buf->overflow;
    if (ctx->index > 0)
    {
        agni_fr_put_char(ctx->buf, ',');
    }
    const char* sym = "";
    const char* file = "";
    Dl_info dli;
    memset(&dli, 0, sizeof(dli));
    uintptr_t lookup = (!ip_before_insn && pc > 0) ? (pc - 1) : pc;
    if (dladdr((void*)lookup, &dli))
    {
        if (dli.dli_sname)
        {
            sym = dli.dli_sname;
        }
        if (dli.dli_fname)
        {
            file = dli.dli_fname;
        }
    }
    agni_fr_put_str(ctx->buf, "{\"index\":");
    agni_fr_put_u64(ctx->buf, (uint64_t)ctx->index);
    agni_fr_put_str(ctx->buf, ",\"address\":\"");
    agni_fr_put_hex(ctx->buf, (uint64_t)pc);
    agni_fr_put_str(ctx->buf, "\",\"symbol\":");
    agni_fr_put_json_str_capped(ctx->buf, sym, strlen(sym), 512);
    agni_fr_put_str(ctx->buf, ",\"file\":");
    agni_fr_put_json_str_capped(ctx->buf, file, strlen(file), 1024);
    agni_fr_put_str(ctx->buf, ",\"line\":0}");
    if (ctx->buf->overflow || ctx->buf->len + AGNI_FR_TRAILER_RESERVE >= ctx->buf->cap)
    {
        ctx->buf->len = saved_len;
        ctx->buf->data[ctx->buf->len] = '\0';
        ctx->buf->overflow = saved_ov;
        return _URC_END_OF_STACK;
    }
    ++ctx->index;
    return _URC_NO_REASON;
}
#endif

AGNI_FR_NOINLINE static void agni_fr_write_json(const char* sig_name, const AgniPanicInfo* panic_info,
                                                const siginfo_t* info, unsigned skip_frames)
{
    if (!agni_fr_ensure_dir())
    {
        return;
    }
    const uint64_t tid = agni_fr_current_tid();
    uint64_t expected = 0;
    if (!__atomic_compare_exchange_n(&agni_fr_owner_tid, &expected, tid, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
    {
        if (expected == tid)
        {
            return;
        }
        // Wait for owning thread to finish writing before allowing process exit.
        struct timespec req = {0, 10000000L};
        while (__atomic_load_n(&agni_fr_done, __ATOMIC_ACQUIRE) == 0)
        {
            nanosleep(&req, NULL);
        }
        return;
    }

    uint64_t pid = (uint64_t)getpid();
    uint64_t ts = agni_fr_ts_ms();

    char fname[96];
    char part[32];
    size_t n = 0;
    const char* pfx = "agni-crash-";
    for (size_t i = 0; pfx[i]; ++i)
    {
        fname[n++] = pfx[i];
    }
    agni_fmt_u64(part, pid, 0, 1);
    for (size_t i = 0; part[i]; ++i)
    {
        fname[n++] = part[i];
    }
    fname[n++] = '-';
    agni_fmt_u64(part, ts, 0, 1);
    for (size_t i = 0; part[i]; ++i)
    {
        fname[n++] = part[i];
    }
    const char* sfx = ".crash.json";
    for (size_t i = 0; sfx[i]; ++i)
    {
        fname[n++] = sfx[i];
    }
    fname[n] = '\0';

    char final_path[1200];
    char tmp_path[1208];
    if (!agni_crash_join(final_path, sizeof(final_path), agni_fr_dir, fname))
    {
        __atomic_store_n(&agni_fr_done, 1, __ATOMIC_RELEASE);
        return;
    }
    size_t fp_len = strlen(final_path);
    if (fp_len + 5 >= sizeof(tmp_path))
    {
        __atomic_store_n(&agni_fr_done, 1, __ATOMIC_RELEASE);
        return;
    }
    memcpy(tmp_path, final_path, fp_len);
    memcpy(tmp_path + fp_len, ".tmp", 5);

    AgniFrBuf b;
    b.data = agni_fr_buf;
    b.cap = sizeof(agni_fr_buf);
    b.len = 0;
    b.overflow = 0;
    b.data[0] = '\0';

    agni_fr_put_str(&b, "{\"schema_version\":\"1.0\",\"signal\":");
    agni_fr_put_json_str_capped(&b, sig_name ? sig_name : "unknown", sig_name ? strlen(sig_name) : 7, 128);

    agni_fr_put_str(&b, ",\"panic_message\":");
    if (panic_info && panic_info->message.ptr)
    {
        agni_fr_put_json_str_capped(&b, panic_info->message.ptr, panic_info->message.len, 4096);
    }
    else
    {
        agni_fr_put_str(&b, "null");
    }

    agni_fr_put_str(&b, ",\"panic_file\":");
    if (panic_info && panic_info->file.ptr)
    {
        agni_fr_put_json_str_capped(&b, panic_info->file.ptr, panic_info->file.len, 1024);
    }
    else
    {
        agni_fr_put_str(&b, "null");
    }

    agni_fr_put_str(&b, ",\"panic_line\":");
    agni_fr_put_u64(&b, panic_info ? panic_info->line : 0ULL);

    agni_fr_put_str(&b, ",\"process_id\":");
    agni_fr_put_u64(&b, pid);
    agni_fr_put_str(&b, ",\"thread_id\":");
    agni_fr_put_u64(&b, tid);

    agni_fr_put_str(&b, ",\"threads\":[");
    agni_fr_emit_threads(&b, tid);
    agni_fr_put_str(&b, "],\"frames\":[");

    (void)info;
#if defined(__linux__) || defined(__APPLE__)
    AgniFrUnwindCtx ctx;
    ctx.buf = &b;
    ctx.skip = skip_frames;
    ctx.seen = 0;
    ctx.index = 0;
    _Unwind_Backtrace(agni_fr_unwind_cb, &ctx);
#else
    (void)skip_frames;
#endif
    agni_fr_put_str(&b, "]}\n");

    if (!b.overflow)
    {
        agni_fr_mkdirs_posix(agni_fr_dir);
        int fd = open(tmp_path, O_CREAT | O_TRUNC | O_WRONLY | O_CLOEXEC | O_NOFOLLOW, 0600);
        if (fd >= 0)
        {
            size_t off = 0;
            int write_ok = 1;
            while (off < b.len)
            {
                ssize_t w = write(fd, b.data + off, b.len - off);
                if (w <= 0)
                {
                    if (w < 0 && errno == EINTR)
                    {
                        continue;
                    }
                    write_ok = 0;
                    break;
                }
                off += (size_t)w;
            }
            close(fd);
            if (write_ok)
            {
                rename(tmp_path, final_path);
            }
            else
            {
                unlink(tmp_path);
            }
        }
    }
    __atomic_store_n(&agni_fr_done, 1, __ATOMIC_RELEASE);
}

AGNI_FR_NOINLINE static void agni_fr_record_signal(int signo, const siginfo_t* info)
{
    if (!agni_fr_ensure_dir())
    {
        return;
    }
    char sig_buf[24];
    agni_fr_write_json(agni_fr_sig_name(signo, sig_buf), NULL, info, 2);
}

AGNI_FR_NOINLINE static void agni_flight_record_panic(const AgniPanicInfo* info)
{
    if (!agni_fr_ensure_dir())
    {
        return;
    }
    agni_fr_write_json("panic", info, NULL, 2);
}

static void agni_fr_sig_handler(int signo, siginfo_t* info, void* uctx)
{
    (void)uctx;
    int saved_errno = errno;
#if !defined(__OPTIMIZE__)
    agni_fr_record_signal(signo, info);
#endif
    const struct sigaction* old = signo == SIGSEGV  ? &agni_fr_old_segv
                                  : signo == SIGBUS ? &agni_fr_old_bus
                                  : signo == SIGILL ? &agni_fr_old_ill
                                  : signo == SIGFPE ? &agni_fr_old_fpe
                                                    : &agni_fr_old_abrt;
    if (sigaction(signo, old, NULL) != 0)
    {
        struct sigaction dfl;
        memset(&dfl, 0, sizeof(dfl));
        dfl.sa_handler = SIG_DFL;
        sigemptyset(&dfl.sa_mask);
        sigaction(signo, &dfl, NULL);
    }
    raise(signo);
    errno = saved_errno;
}

static void agni_rt_flight_recorder_auto_init(void)
{
    if (__atomic_load_n(&agni_fr_handlers_installed, __ATOMIC_ACQUIRE) != 0)
    {
        return;
    }
    if (!agni_fr_ensure_dir())
    {
        return;
    }
    if (__atomic_exchange_n(&agni_fr_handlers_installed, 1, __ATOMIC_ACQ_REL) != 0)
    {
        return;
    }
    agni_fr_mkdirs_posix(agni_fr_dir);

    if (!agni_altstack_key_ok && pthread_key_create(&agni_altstack_key, agni_altstack_free) == 0)
    {
        agni_altstack_key_ok = 1;
    }
    stack_t cur;
    if (sigaltstack(NULL, &cur) != 0 || (cur.ss_flags & SS_DISABLE) != 0)
    {
        void* stack = agni_altstack_map();
        if (stack)
        {
            stack_t ss;
            memset(&ss, 0, sizeof(ss));
            ss.ss_sp = stack;
            ss.ss_size = AGNI_CRASH_ALTSTACK_SIZE;
            if (sigaltstack(&ss, NULL) != 0)
            {
                munmap(stack, AGNI_CRASH_ALTSTACK_SIZE);
            }
        }
    }
    agni_rt_set_thread_stack_init_hook(agni_crash_stack_init);

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = agni_fr_sig_handler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_ONSTACK | SA_SIGINFO | SA_RESETHAND;
    sigaction(SIGSEGV, &sa, &agni_fr_old_segv);
    sigaction(SIGBUS, &sa, &agni_fr_old_bus);
    sigaction(SIGILL, &sa, &agni_fr_old_ill);
    sigaction(SIGFPE, &sa, &agni_fr_old_fpe);
    sigaction(SIGABRT, &sa, &agni_fr_old_abrt);
}
#endif

#endif
