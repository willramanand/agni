#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE // dl_iterate_phdr (struct dl_phdr_info) for the panic trace (H1.6)
#endif
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifndef _WIN32
#include <pthread.h>
#include <time.h>
#include <unistd.h>
#endif
#ifdef __linux__
#include <sys/resource.h>
#include <sys/syscall.h>
#endif
// Variant marker for tests/runtime_embed.cpp (clang defines __OPTIMIZE__ at -O1 and up).
// Unreferenced and in its own section (-fdata-sections): linker GC drops it from programs.
#ifdef __OPTIMIZE__
#define AGNI_RUNTIME_OPT "O2"
#else
#define AGNI_RUNTIME_OPT "O0"
#endif
#if AGNI_TRACE_RESOURCES
#define AGNI_RUNTIME_TRACE "1"
#else
#define AGNI_RUNTIME_TRACE "0"
#endif
const char agni_runtime_variant[] = "agni-runtime-variant opt=" AGNI_RUNTIME_OPT " trace=" AGNI_RUNTIME_TRACE;
// H1.6 (D86): raw trace after the panic line, symbolized out of process (`crux symbolize`, D85):
//   agni-trace build-id=<hex>
//   agni-frame <n> 0x<image-relative return address>
// Only frames inside the executable image are printed (system DLL / libc frames are dropped);
// addresses are return addresses (the symbolizer looks up address - 1). Build id: PE RSDS GUID
// + age (PDB linked) else TimeDateStamp + SizeOfImage; ELF NT_GNU_BUILD_ID (`--build-id`).
#define AGNI_TRACE_FRAMES 64
static void agni_hex(const unsigned char* bytes, size_t size)
{
    for (size_t i = 0; i < size; ++i)
    {
        fprintf(stderr, "%02x", bytes[i]);
    }
}
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
// std::sync / std::thread futex waits (R8.4): WaitOnAddress / WakeByAddress* live in
// Synchronization.lib. An import library adds nothing to a program that never calls them.
// Guarded so GNU/MinGW targets never emit MSVC /DEFAULTLIB directives in .drectve.
#if defined(_MSC_VER) && !defined(__MINGW32__)
#pragma comment(lib, "synchronization.lib")
#endif
extern IMAGE_DOS_HEADER __ImageBase;
int agni_rt_is_executable(void);
__attribute__((noinline)) static void agni_trace(unsigned skip)
{
    const IMAGE_DOS_HEADER* dos =
        agni_rt_is_executable() ? (const IMAGE_DOS_HEADER*)GetModuleHandleW(NULL) : &__ImageBase;
    const unsigned char* base = (const unsigned char*)dos;
    const IMAGE_NT_HEADERS* nt = (const IMAGE_NT_HEADERS*)(base + dos->e_lfanew);
    const DWORD image = nt->OptionalHeader.SizeOfImage;
    fputs("agni-trace build-id=", stderr);
    const IMAGE_DATA_DIRECTORY* directory = &nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_DEBUG];
    int found = 0;
    if (directory->VirtualAddress && directory->Size)
    {
        const IMAGE_DEBUG_DIRECTORY* entry = (const IMAGE_DEBUG_DIRECTORY*)(base + directory->VirtualAddress);
        for (DWORD i = 0; i < directory->Size / sizeof(*entry) && !found; ++i)
        {
            const unsigned char* record = base + entry[i].AddressOfRawData;
            if (entry[i].Type == IMAGE_DEBUG_TYPE_CODEVIEW && entry[i].AddressOfRawData && entry[i].SizeOfData >= 24 &&
                !memcmp(record, "RSDS", 4))
            {
                agni_hex(record + 4, 20); // GUID (16) + age (4), as stored
                found = 1;
            }
        }
    }
    if (!found)
    {
        unsigned char stamp[8];
        memcpy(stamp, &nt->FileHeader.TimeDateStamp, 4);
        memcpy(stamp + 4, &image, 4);
        agni_hex(stamp, sizeof(stamp));
    }
    fputc('\n', stderr);
    void* frames[AGNI_TRACE_FRAMES];
    const USHORT count = RtlCaptureStackBackTrace(1 + skip, AGNI_TRACE_FRAMES, frames, NULL);
    unsigned printed = 0;
    for (USHORT i = 0; i < count; ++i)
    {
        const unsigned char* pc = (const unsigned char*)frames[i];
        if (pc >= base && pc < base + image)
        {
            fprintf(stderr, "agni-frame %u 0x%llx\n", printed++, (unsigned long long)(pc - base));
        }
    }
}
#elif defined(__linux__)
#include <elf.h>
#include <link.h>
#include <unwind.h>
typedef struct
{
    uintptr_t bias, begin, end;
    const unsigned char* id;
    size_t id_size;
} AgniImage;
static int agni_image(struct dl_phdr_info* info, size_t size, void* data)
{
    (void)size;
    AgniImage* image = (AgniImage*)data;
    image->bias = info->dlpi_addr;
    for (int i = 0; i < info->dlpi_phnum; ++i)
    {
        const ElfW(Phdr)* header = &info->dlpi_phdr[i];
        if (header->p_type == PT_LOAD)
        {
            const uintptr_t begin = info->dlpi_addr + header->p_vaddr;
            const uintptr_t end = begin + header->p_memsz;
            if (!image->begin || begin < image->begin)
            {
                image->begin = begin;
            }
            if (end > image->end)
            {
                image->end = end;
            }
        }
        else if (header->p_type == PT_NOTE && !image->id)
        {
            const unsigned char* note = (const unsigned char*)(info->dlpi_addr + header->p_vaddr);
            const unsigned char* limit = note + header->p_memsz;
            while ((size_t)(limit - note) >= sizeof(ElfW(Nhdr)))
            {
                const ElfW(Nhdr)* nh = (const ElfW(Nhdr)*)note;
                const size_t name_bytes = ((size_t)nh->n_namesz + 3u) & ~(size_t)3u;
                const size_t desc_bytes = ((size_t)nh->n_descsz + 3u) & ~(size_t)3u;
                const size_t rem = (size_t)(limit - note) - sizeof(*nh);
                if (name_bytes > rem || (size_t)nh->n_descsz > rem - name_bytes)
                {
                    break;
                }
                const unsigned char* name = note + sizeof(*nh);
                const unsigned char* desc = name + name_bytes;
                if (nh->n_type == NT_GNU_BUILD_ID && nh->n_namesz == 4 && !memcmp(name, "GNU", 4))
                {
                    image->id = desc;
                    image->id_size = nh->n_descsz;
                    break;
                }
                if (desc_bytes > rem - name_bytes)
                {
                    break;
                }
                note = desc + desc_bytes;
            }
        }
    }
    return 1; // the first object is the executable
}
typedef struct
{
    const AgniImage* image;
    unsigned skip, printed, seen;
} AgniWalk;
static _Unwind_Reason_Code agni_frame(struct _Unwind_Context* context, void* data)
{
    AgniWalk* walk = (AgniWalk*)data;
    const uintptr_t pc = _Unwind_GetIP(context);
    if (walk->seen++ < walk->skip || !pc)
    {
        return _URC_NO_REASON;
    }
    if (walk->printed >= AGNI_TRACE_FRAMES)
    {
        return _URC_END_OF_STACK;
    }
    if (pc >= walk->image->begin && pc < walk->image->end)
    {
        fprintf(stderr, "agni-frame %u 0x%llx\n", walk->printed++, (unsigned long long)(pc - walk->image->bias));
    }
    return _URC_NO_REASON;
}
__attribute__((noinline)) static void agni_trace(unsigned skip)
{
    AgniImage image = {0, 0, 0, NULL, 0};
    dl_iterate_phdr(agni_image, &image);
    fputs("agni-trace build-id=", stderr);
    agni_hex(image.id, image.id_size);
    fputc('\n', stderr);
    AgniWalk walk = {&image, 1 + skip, 0, 0};
    _Unwind_Backtrace(agni_frame, &walk);
}
#else
// H1.6b (D525): other hosts (macOS) print the header only, no frames, until an image walk exists
// for them (Mach-O LC_UUID + dyld image base).
static void agni_trace(unsigned skip)
{
    (void)skip;
    fputs("agni-trace build-id=\n", stderr);
}
#endif
void agni_rt_flush_stdout(void);       // runtime/stdout.c (R6a.4f)
void agni_rt_flush_stdout_local(void); // runtime/stdout.c: this image's buffer only (RO review 12)
// R8.1 slice 3 (history.md#concurrency section 1, D868): std::thread registers these hooks before
// it starts its first thread; until then no other Crux thread exists and a panic prints exactly as
// before (no thread label, no extra imports in programs that never start a thread). `label` writes
// the calling thread's name (at most `capacity` bytes, the count returned); `current` returns the
// calling thread's OS id (never 0).
typedef size_t (*AgniThreadLabel)(char* out, size_t capacity);
typedef uint64_t (*AgniThreadCurrent)(void);
typedef void (*AgniThreadStackInit)(void);
static AgniThreadLabel agni_thread_label;
static AgniThreadCurrent agni_thread_current;
static AgniThreadStackInit agni_thread_stack_init;
static uint64_t agni_main_thread;
static int agni_hooks_set;
// 0 = no panic yet; else the OS id of the one thread allowed to print its panic.
static uint64_t agni_panic_owner;

static uint64_t agni_os_thread_id(void)
{
#ifdef _WIN32
    return (uint64_t)GetCurrentThreadId();
#else
    return (uint64_t)(uintptr_t)pthread_self();
#endif
}

void agni_rt_set_thread_stack_init_hook(AgniThreadStackInit hook)
{
    __atomic_store_n(&agni_thread_stack_init, hook, __ATOMIC_RELEASE);
}

void agni_rt_crash_thread_stack_init(void)
{
    const AgniThreadStackInit fn = __atomic_load_n(&agni_thread_stack_init, __ATOMIC_ACQUIRE);
    if (fn)
    {
        fn();
    }
}
// R8.1 slice 4 (D-R8.10): the entry shim of a program importing std::thread calls this before
// `main`, so the main thread is `main` before any thread starts. The id is std::sys's
// current_thread_id (GetCurrentThreadId / pthread_self).
void agni_rt_record_main_thread(void)
{
#ifdef _WIN32
    const uint64_t id = GetCurrentThreadId();
#else
    const uint64_t id = (uint64_t)(uintptr_t)pthread_self();
#endif
    __atomic_store_n(&agni_main_thread, id, __ATOMIC_RELEASE);
}
// R8.5: whether the caller is the process's initial thread when no entry shim recorded one
// (a library build): 1 yes, 0 no, -1 unknown (Windows has no such query; the first
// claimer stands in).
static int agni_initial_thread(void)
{
#if defined(__APPLE__)
    return pthread_main_np() != 0;
#elif defined(__linux__)
    return syscall(SYS_gettid) == (long)getpid();
#else
    return -1;
#endif
}
// The first call installs the hooks. `main_thread` (the caller's id) becomes the main thread
// only when no entry shim recorded one (a library build) and the caller may be the process's
// initial thread (Linux / macOS know; Windows takes the first starter).
void agni_rt_threads_started(AgniThreadLabel label, AgniThreadCurrent current, uint64_t main_thread)
{
    if (__atomic_load_n(&agni_main_thread, __ATOMIC_ACQUIRE) == 0 && agni_initial_thread() != 0)
    {
        uint64_t none = 0;
        __atomic_compare_exchange_n(&agni_main_thread, &none, main_thread, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
    }
    if (!__atomic_exchange_n(&agni_hooks_set, 1, __ATOMIC_ACQ_REL))
    {
        __atomic_store_n(&agni_thread_current, current, __ATOMIC_RELEASE);
        __atomic_store_n(&agni_thread_label, label, __ATOMIC_RELEASE);
    }
}
// The main thread's id (entry shim or first starter), or 0 when neither ran yet.
uint64_t agni_rt_main_thread(void)
{
    return __atomic_load_n(&agni_main_thread, __ATOMIC_ACQUIRE);
}
// R8.5: std::thread's MainThread.with. Returns the main thread's id; when none was recorded yet
// (a library build before any start), `id` claims it if it may be the initial thread.
uint64_t agni_rt_claim_main_thread(uint64_t id)
{
    uint64_t main_thread = __atomic_load_n(&agni_main_thread, __ATOMIC_ACQUIRE);
    if (main_thread != 0 || agni_initial_thread() == 0)
    {
        return main_thread;
    }
    if (__atomic_compare_exchange_n(&agni_main_thread, &main_thread, id, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
    {
        return id;
    }
    return main_thread;
}
// A panic ends the process with status 3 on every host (HX1.6): Windows abort() with the
// report / message off exits 3; POSIX abort() would raise SIGABRT (status -6 / 134), so it
// leaves through _exit(3) instead (no atexit handlers, no stdio flush beyond the caller's).
// A libFuzzer binary keeps abort(): its SIGABRT handler writes the crash-* reproducer, and _exit
// reaches neither that handler nor libFuzzer's atexit callback. Probe the public driver:
// upstream Linux releases keep __libfuzzer_is_present local to their archive. The weak probe is
// ELF only: Mach-O ld64 refuses an undefined weak data reference without -U, so Darwin exits 3
// unconditionally until a macOS host runs the fuzzer (H9).
// A host that embeds a Crux static library and reports aborts itself (cruxc's Crux frontend,
// D-P3.18: its SIGABRT crash report is the E9000 ICE) defines
// agni_panic_host_abort, so a panic raises SIGABRT there too.
#if defined(__linux__)
extern int LLVMFuzzerRunDriver(int*, char***, int (*)(const uint8_t*, size_t)) __attribute__((weak));
extern const int agni_panic_host_abort __attribute__((weak));
#endif
static _Noreturn void agni_panic_exit(void)
{
#ifdef _WIN32
    _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
    abort();
#else
#if defined(__linux__)
    if (&LLVMFuzzerRunDriver != NULL || &agni_panic_host_abort != NULL)
    {
        abort();
    }
#endif
    _exit(3);
#endif
}
// A panicking thread that lost the race waits here until the winner's exit ends the process.
static _Noreturn void agni_panic_park(void)
{
    for (;;)
    {
#if defined(__x86_64__) || defined(__i386__)
        __builtin_ia32_pause();
#elif defined(__aarch64__)
        __asm__ __volatile__("yield");
#endif
    }
}
typedef struct
{
    const char* ptr;
    size_t len;
} AgniStrView;

typedef struct
{
    AgniStrView message;
    AgniStrView file;
    AgniStrView thread;
    uint64_t line;
    uint64_t column;
    uint64_t thread_id;
} AgniPanicInfo;

// Pillar 5b: runtime flight recorder hooks (debug/dev -O0 builds; implemented in runtime/crash.c).
#if !defined(__OPTIMIZE__)
static void agni_flight_record_panic(const AgniPanicInfo* info);
static void agni_rt_flight_recorder_auto_init(void);
#endif

typedef void (*AgniPanicHook)(const AgniPanicInfo*);
typedef struct
{
    uint32_t version;
    void* (*allocate)(size_t, size_t, const char*, const char*, unsigned, unsigned);
    void (*deallocate)(void*, size_t, size_t, const char*);
    void (*note_drop)(const char*);
    void (*flush_stdout)(void);
    void (*panic)(const char*, const char*, unsigned, unsigned);
    uint64_t (*main_thread)(void);
    uint64_t (*claim_main_thread)(uint64_t);
    void* (*try_allocate)(size_t, size_t, const char*);
} AgniHostRt;

static int agni_executable = 0;
static AgniPanicHook agni_panic_hook = NULL;
static const AgniHostRt* agni_host_rt = NULL;

void agni_rt_bind_host(const AgniHostRt* host)
{
    if (host && host->version == 2 && ((host->allocate != NULL) == (host->deallocate != NULL)) &&
        ((host->try_allocate != NULL) == (host->deallocate != NULL)))
    {
        __atomic_store_n(&agni_host_rt, host, __ATOMIC_RELEASE);
    }
}

void agni_rt_mark_executable(void)
{
    agni_executable = 1;
#if !defined(__OPTIMIZE__)
    agni_rt_flight_recorder_auto_init();
#endif
}

int agni_rt_is_executable(void)
{
    return agni_executable;
}

void agni_rt_set_panic_hook(AgniPanicHook hook)
{
    agni_panic_hook = hook;
}

// An empty text for absent panic fields. Writable + zero-initialized on purpose: an ASan
// build pads a `""` literal with a redzone, and the linker may fold another image's
// empty literal (the MSVC STL's) onto it, which then reads into the redzone.
static char agni_no_text[1];

// LD-033: registered only when an --error-traces binary calls agni_error_trace_record; zero
// cost and no TLS linkage when error tracing is disabled.
static void (*agni_error_trace_reporter)(void) = NULL;

// `skip` = runtime frames above this one the trace drops, so `agni-frame 0` is the code that
// panicked (or a panic hook calling agni_rt_panic_report), never the runtime (H1.6 D85).
__attribute__((noinline)) static void agni_report(const AgniPanicInfo* info, unsigned skip)
{
    agni_rt_flush_stdout(); // skips while another thread holds the buffer (R8.5)
    if (info->thread.len > 0 && info->thread.ptr)
    {
        fprintf(stderr, "thread '%.*s' panicked at %.*s:%llu:%llu: %.*s\n", (int)info->thread.len, info->thread.ptr,
                (int)info->file.len, info->file.ptr ? info->file.ptr : agni_no_text, (unsigned long long)info->line,
                (unsigned long long)info->column, (int)info->message.len,
                info->message.ptr ? info->message.ptr : agni_no_text);
    }
    else
    {
        fprintf(stderr, "%.*s:%llu:%llu: %.*s\n", (int)info->file.len, info->file.ptr ? info->file.ptr : agni_no_text,
                (unsigned long long)info->line, (unsigned long long)info->column, (int)info->message.len,
                info->message.ptr ? info->message.ptr : agni_no_text);
    }
    agni_trace(skip + 1);
    {
        void (*err_reporter)(void) = __atomic_load_n(&agni_error_trace_reporter, __ATOMIC_ACQUIRE);
        if (err_reporter)
        {
            err_reporter();
        }
    }
    fflush(stderr);
}

void agni_rt_panic_report(const AgniPanicInfo* info)
{
    if (info)
    {
        agni_report(info, 1);
    }
}

_Noreturn void agni_rt_panic_exit(void)
{
    agni_panic_exit();
}

_Noreturn void agni_panic(const char* category, const char* file, unsigned line, unsigned column)
{
    const AgniHostRt* host = __atomic_load_n(&agni_host_rt, __ATOMIC_ACQUIRE);
    if (host && host->panic && host->panic != agni_panic)
    {
        agni_rt_flush_stdout_local(); // a guest's own std::io bytes; the host flushes its own
        host->panic(category, file, line, column);
        agni_panic_exit();
    }
    // RO.4: Always serialize concurrent panics across threads (even C-spawned threads when
    // std::thread was never imported), so panic output never interleaves.
    const uint64_t self = agni_os_thread_id();
    uint64_t none = 0;
    if (!__atomic_compare_exchange_n(&agni_panic_owner, &none, self, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
    {
        if (none != self)
        {
            agni_panic_park();
        }
        fprintf(stderr, "agni recursive panic: %s at %s:%u:%u\n", category ? category : agni_no_text,
                file ? file : agni_no_text, line, column);
        agni_trace(1);
        fflush(stderr);
        agni_panic_exit();
    }
    char name[64];
    size_t name_len = 0;
    const AgniThreadLabel label = __atomic_load_n(&agni_thread_label, __ATOMIC_ACQUIRE);
    if (label)
    {
        // The label hook writes into this fixed buffer and allocates nothing, so it cannot
        // panic again (a panic inside it would land in the owner branch above and abort).
        name_len = label(name, sizeof name);
        if (name_len > sizeof name)
        {
            name_len = sizeof name;
        }
    }
    const AgniPanicInfo info = {
        {category ? category : agni_no_text, category ? strlen(category) : 0},
        {file ? file : agni_no_text, file ? strlen(file) : 0},
        {name, name_len},
        (uint64_t)line,
        (uint64_t)column,
        self,
    };
#if !defined(__OPTIMIZE__)
    agni_flight_record_panic(&info);
#endif
    if (agni_panic_hook)
    {
        agni_panic_hook(&info);
        agni_panic_exit();
    }
    agni_report(&info, 1);
    agni_panic_exit();
}
// R5.1a (history.md#r5-alloc-collections): every block has a power-of-two alignment. Up to
// AGNI_MALLOC_ALIGN the plain malloc family serves it (x64 / arm64 malloc returns 16-byte
// blocks). Above it: Linux aligned_alloc (size rounded up to a multiple of align); Windows
// over-allocates with malloc and keeps the raw block pointer just below the payload (D817:
// _aligned_malloc would pull libucrt align.obj into every program, +7 KiB hello world), so free
// needs the align. Sizes past isize::MAX are refused before any arithmetic (D954 limit) and
// size + align is checked, so no padding sum can wrap.
#define AGNI_MALLOC_ALIGN 16
#define AGNI_SIZE_LIMIT ((size_t)PTRDIFF_MAX)
// HX1.6: ASan runtime variants poison the slack of an over-aligned block and check the
// size / align a free claims against the block (the sanitizer interface, no extra header).
#if defined(__has_feature)
#if __has_feature(address_sanitizer)
#define AGNI_ASAN 1
void __asan_poison_memory_region(void const volatile* address, size_t size);
void __asan_unpoison_memory_region(void const volatile* address, size_t size);
int __sanitizer_get_ownership(const volatile void* pointer);
size_t __sanitizer_get_allocated_size(const volatile void* pointer);
#endif
#endif
// Windows over-aligned blocks reserve this much past size + align, so a raw block that is
// already align-aligned (payload = raw + align) still has poisoned slack past the payload:
// a byte past the user size always reports use-after-poison, whatever malloc returned.
#ifdef AGNI_ASAN
#define AGNI_ASAN_SLACK ((size_t)AGNI_MALLOC_ALIGN)
#else
#define AGNI_ASAN_SLACK ((size_t)0)
#endif
#if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
#define AGNI_THREAD_LOCAL _Thread_local
#elif defined(_MSC_VER)
#define AGNI_THREAD_LOCAL __declspec(thread)
#else
#define AGNI_THREAD_LOCAL __thread
#endif
typedef struct AgniAllocSlot
{
    uint64_t allocs;
    uint64_t deallocs;
    struct AgniAllocSlot* next;
} AgniAllocSlot;
static uint64_t agni_exited_alloc_count;
static uint64_t agni_exited_dealloc_count;
static AgniAllocSlot* agni_alloc_slots;
static AGNI_THREAD_LOCAL AgniAllocSlot* agni_tls_slot;
static AGNI_THREAD_LOCAL uint64_t agni_thread_alloc_count;
static AGNI_THREAD_LOCAL uint64_t agni_thread_dealloc_count;
static AGNI_THREAD_LOCAL int agni_tls_exited;
#ifdef _WIN32
static SRWLOCK agni_alloc_lock = SRWLOCK_INIT;
static INIT_ONCE agni_alloc_fls_once = INIT_ONCE_STATIC_INIT;
static DWORD agni_alloc_fls_index = FLS_OUT_OF_INDEXES;
static void agni_alloc_lock_acquire(void)
{
    AcquireSRWLockExclusive(&agni_alloc_lock);
}
static void agni_alloc_lock_release(void)
{
    ReleaseSRWLockExclusive(&agni_alloc_lock);
}
static void WINAPI agni_alloc_slot_dtor(void* raw)
{
#else
static pthread_mutex_t agni_alloc_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_once_t agni_alloc_key_once = PTHREAD_ONCE_INIT;
static pthread_key_t agni_alloc_key;
static int agni_alloc_key_ready;
static void agni_alloc_lock_acquire(void)
{
    pthread_mutex_lock(&agni_alloc_lock);
}
static void agni_alloc_lock_release(void)
{
    pthread_mutex_unlock(&agni_alloc_lock);
}
static void agni_alloc_slot_dtor(void* raw)
{
#endif
    AgniAllocSlot* slot = (AgniAllocSlot*)raw;
    if (!slot)
    {
        return;
    }
    agni_tls_slot = NULL;
    agni_tls_exited = 1;
    agni_alloc_lock_acquire();
    AgniAllocSlot** link = &agni_alloc_slots;
    while (*link)
    {
        if (*link == slot)
        {
            *link = slot->next;
            break;
        }
        link = &(*link)->next;
    }
    __atomic_fetch_add(&agni_exited_alloc_count, slot->allocs, __ATOMIC_RELAXED);
    __atomic_fetch_add(&agni_exited_dealloc_count, slot->deallocs, __ATOMIC_RELAXED);
    agni_alloc_lock_release();
    free(slot);
}
#ifdef _WIN32
static BOOL CALLBACK agni_alloc_fls_init(PINIT_ONCE once, PVOID param, PVOID* ctx)
{
    (void)once;
    (void)param;
    (void)ctx;
    agni_alloc_fls_index = FlsAlloc(agni_alloc_slot_dtor);
    return TRUE;
}
#else
static void agni_alloc_key_init(void)
{
    if (pthread_key_create(&agni_alloc_key, agni_alloc_slot_dtor) == 0)
    {
        agni_alloc_key_ready = 1;
    }
}
#endif
__attribute__((noinline)) static AgniAllocSlot* agni_alloc_slot_register(void)
{
    if (agni_tls_exited)
    {
        return NULL;
    }
#ifdef _WIN32
    InitOnceExecuteOnce(&agni_alloc_fls_once, agni_alloc_fls_init, NULL, NULL);
    if (agni_alloc_fls_index == FLS_OUT_OF_INDEXES)
    {
        return NULL;
    }
#else
    pthread_once(&agni_alloc_key_once, agni_alloc_key_init);
    if (!agni_alloc_key_ready)
    {
        return NULL;
    }
#endif
    AgniAllocSlot* slot = (AgniAllocSlot*)calloc(1, sizeof(AgniAllocSlot));
    if (!slot)
    {
        return NULL;
    }
#ifdef _WIN32
    if (!FlsSetValue(agni_alloc_fls_index, slot))
    {
        free(slot);
        return NULL;
    }
#else
    if (pthread_setspecific(agni_alloc_key, slot) != 0)
    {
        free(slot);
        return NULL;
    }
#endif
    agni_alloc_lock_acquire();
    slot->next = agni_alloc_slots;
    agni_alloc_slots = slot;
    agni_alloc_lock_release();
    agni_tls_slot = slot;
    return slot;
}
static inline void agni_count_alloc(void)
{
    ++agni_thread_alloc_count;
    AgniAllocSlot* slot = agni_tls_slot;
    if (__builtin_expect(slot != NULL, 1))
    {
        __atomic_store_n(&slot->allocs, __atomic_load_n(&slot->allocs, __ATOMIC_RELAXED) + 1, __ATOMIC_RELAXED);
        return;
    }
    slot = agni_alloc_slot_register();
    if (slot)
    {
        __atomic_store_n(&slot->allocs, __atomic_load_n(&slot->allocs, __ATOMIC_RELAXED) + 1, __ATOMIC_RELAXED);
    }
    else
    {
        __atomic_fetch_add(&agni_exited_alloc_count, 1, __ATOMIC_RELAXED);
    }
}
static inline void agni_count_dealloc(void)
{
    ++agni_thread_dealloc_count;
    AgniAllocSlot* slot = agni_tls_slot;
    if (__builtin_expect(slot != NULL, 1))
    {
        __atomic_store_n(&slot->deallocs, __atomic_load_n(&slot->deallocs, __ATOMIC_RELAXED) + 1, __ATOMIC_RELAXED);
        return;
    }
    slot = agni_alloc_slot_register();
    if (slot)
    {
        __atomic_store_n(&slot->deallocs, __atomic_load_n(&slot->deallocs, __ATOMIC_RELAXED) + 1, __ATOMIC_RELAXED);
    }
    else
    {
        __atomic_fetch_add(&agni_exited_dealloc_count, 1, __ATOMIC_RELAXED);
    }
}
uint64_t agni_rt_allocation_count(void)
{
    agni_alloc_lock_acquire();
    uint64_t total = __atomic_load_n(&agni_exited_alloc_count, __ATOMIC_RELAXED);
    for (const AgniAllocSlot* s = agni_alloc_slots; s != NULL; s = s->next)
    {
        total += __atomic_load_n(&s->allocs, __ATOMIC_RELAXED);
    }
    agni_alloc_lock_release();
    return total;
}
uint64_t agni_rt_deallocation_count(void)
{
    agni_alloc_lock_acquire();
    uint64_t total = __atomic_load_n(&agni_exited_dealloc_count, __ATOMIC_RELAXED);
    for (const AgniAllocSlot* s = agni_alloc_slots; s != NULL; s = s->next)
    {
        total += __atomic_load_n(&s->deallocs, __ATOMIC_RELAXED);
    }
    agni_alloc_lock_release();
    return total;
}
uint64_t agni_rt_thread_allocation_count(void)
{
    return agni_thread_alloc_count;
}
uint64_t agni_rt_thread_deallocation_count(void)
{
    return agni_thread_dealloc_count;
}
static int agni_align_valid(size_t align)
{
    return align && !(align & (align - 1));
}
static void* agni_block_allocate(size_t size, size_t align)
{
    if (!size)
    {
        size = 1;
    }
    if (size > AGNI_SIZE_LIMIT || !agni_align_valid(align))
    {
        return NULL;
    }
    if (align <= AGNI_MALLOC_ALIGN)
    {
        void* block = malloc(size);
        if (block)
        {
            agni_count_alloc();
        }
        return block;
    }
#ifdef _WIN32
    // align >= 32 > the 16-byte malloc alignment, so payload - raw is in [16, align]: room for
    // the raw pointer below the payload.
    // align is a power of two <= 2^63, so align + AGNI_ASAN_SLACK cannot wrap.
    size_t pad = align + AGNI_ASAN_SLACK;
    if (pad > AGNI_SIZE_LIMIT - size)
    {
        return NULL;
    }
    char* raw = malloc(size + pad);
    if (!raw)
    {
        return NULL;
    }
    char* payload = (char*)(((uintptr_t)raw + align) & ~(uintptr_t)(align - 1));
    memcpy(payload - sizeof raw, &raw, sizeof raw);
#ifdef AGNI_ASAN
    // Only the payload and the raw-pointer word below it stay addressable.
    __asan_poison_memory_region(raw, (size_t)(payload - sizeof raw - raw));
    __asan_poison_memory_region(payload + size, (size_t)(raw + size + pad - (payload + size)));
#endif
    agni_count_alloc();
    return payload;
#else
    // posix_memalign takes the exact size (aligned_alloc wants a multiple of align): no slack
    // past the payload, so ASan sees an overflow at the first byte past it.
    void* block = NULL;
    if (posix_memalign(&block, align, size))
    {
        return NULL;
    }
    agni_count_alloc();
    return block;
#endif
}
#ifdef AGNI_ASAN
// A free whose size / align differ from the block's allocation is UB; the ASan variants stop.
// A block ASan does not own (double free, foreign pointer) is left to free()'s own report.
static void agni_block_check(void* block, size_t size, size_t align)
{
    const void* chunk = block;
    size_t expected = size ? size : 1;
    int bad = !agni_align_valid(align) || ((uintptr_t)block & (align - 1)) != 0;
#ifdef _WIN32
    if (!bad && align > AGNI_MALLOC_ALIGN)
    {
        // An over-aligned payload is never the malloc block itself.
        bad = __sanitizer_get_ownership(block);
        if (!bad)
        {
            memcpy(&chunk, (char*)block - sizeof chunk, sizeof chunk);
            expected += align + AGNI_ASAN_SLACK;
        }
    }
#endif
    if (bad || (__sanitizer_get_ownership(chunk) && __sanitizer_get_allocated_size(chunk) != expected))
    {
        agni_panic("P0009: free with a size or align the block was not allocated with", "<runtime>", 0, 0);
    }
}
#endif
static void agni_block_free(void* block, size_t size, size_t align)
{
    if (block)
    {
        agni_count_dealloc();
    }
#ifdef AGNI_ASAN
    agni_block_check(block, size, align);
#else
    (void)size;
#endif
#ifdef _WIN32
    if (align > AGNI_MALLOC_ALIGN)
    {
        char* raw;
        memcpy(&raw, (char*)block - sizeof raw, sizeof raw);
#ifdef AGNI_ASAN
        __asan_unpoison_memory_region(raw, (size ? size : 1) + align + AGNI_ASAN_SLACK);
#endif
        free(raw);
        return;
    }
#endif
    (void)align;
    free(block);
}
#if AGNI_TRACE_RESOURCES
// The trace id sits in the 8 bytes before the payload; the header area is max(16, align) bytes,
// so the payload keeps the block's alignment.
static uint64_t next_resource;
static size_t agni_header_size(size_t align)
{
    return align > AGNI_MALLOC_ALIGN ? align : AGNI_MALLOC_ALIGN;
}
// Reserves a unique, non-wrapping trace id in [1, UINT64_MAX], or 0 when exhausted.
static uint64_t agni_next_resource_id(void)
{
    uint64_t cur = __atomic_load_n(&next_resource, __ATOMIC_RELAXED);
    for (;;)
    {
        if (cur == UINT64_MAX)
        {
            return 0;
        }
        if (__atomic_compare_exchange_n(&next_resource, &cur, cur + 1, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED))
        {
            return cur + 1;
        }
    }
}
static void* agni_trace_allocate(size_t bytes, size_t align, const char* type)
{
    const size_t header = agni_header_size(align);
    if (bytes > AGNI_SIZE_LIMIT - header || __atomic_load_n(&next_resource, __ATOMIC_RELAXED) == UINT64_MAX)
    {
        return NULL;
    }
    char* block = agni_block_allocate(header + bytes, align);
    if (!block)
    {
        return NULL;
    }
    const uint64_t id = agni_next_resource_id();
    if (id == 0)
    {
        agni_block_free(block, header + bytes, align);
        return NULL;
    }
    char* payload = block + header;
    memcpy(payload - sizeof id, &id, sizeof id);
    fprintf(stderr, "agni.alloc %llu %s\n", (unsigned long long)id, type);
    return payload;
}
#endif
// H1.5 (D84, D511): test-only fault, ASan variants only (trace or not): one byte read past the
// new block, so ASan reports heap-buffer-overflow with the Crux allocation site as caller frame.
#if defined(__has_feature)
#if __has_feature(address_sanitizer)
#define AGNI_ASAN_FAULT 1
static void agni_asan_fault(const void* block, size_t bytes)
{
    // Relaxed atomics: threads may race on the first read; each computes the same answer.
    static int fault = -1;
    int seen = __atomic_load_n(&fault, __ATOMIC_RELAXED);
    if (seen < 0)
    {
        const char* value = getenv("AGNI_INTERNAL_RUNTIME_FAULT");
        seen = value && value[0] == 'h' && !strcmp(value, "heap-overflow");
        __atomic_store_n(&fault, seen, __ATOMIC_RELAXED);
    }
    if (seen)
    {
        volatile const char* past = (const char*)block + bytes;
        (void)*past;
    }
}
// H1.5 slice 5c (D514): the configured absolute llvm-symbolizer (agni_asan_options.h, force-
// included by CMake), so the report names Crux file:line with nothing on PATH. A user's
// ASAN_SYMBOLIZER_PATH still wins (these defaults would override it); ASAN_OPTIONS parses last.
// An empty ASAN_SYMBOLIZER_PATH counts as unset (D514): the baked path stays.
#if defined(AGNI_ASAN_SYMBOLIZER) && !defined(_WIN32)
__attribute__((no_sanitize("address"), used, visibility("default"))) const char* __asan_default_options(void)
{
    const char* user = getenv("ASAN_SYMBOLIZER_PATH");
    return user && *user ? "" : "external_symbolizer_path=\"" AGNI_ASAN_SYMBOLIZER "\"";
}
#endif
#endif
#endif
// RF1.l (spec 6 `try new`): agni_allocate's block, but NULL on failure instead of P0005, so
// the caller returns `AllocError.out_of_memory`. Freed by agni_deallocate like any owner.
// AGNI_INTERNAL_RUNTIME_FAULT=try-alloc fails every call (tests reach the error path).
void* agni_try_allocate(size_t bytes, size_t align, const char* type)
{
    const AgniHostRt* host = __atomic_load_n(&agni_host_rt, __ATOMIC_ACQUIRE);
    if (__builtin_expect(host && host->try_allocate && host->try_allocate != agni_try_allocate, 0))
    {
        return host->try_allocate(bytes, align, type);
    }
    // Relaxed atomics: threads may race on the first read; each computes the same answer.
    static int fault = -1;
    int seen = __atomic_load_n(&fault, __ATOMIC_RELAXED);
    if (seen < 0)
    {
        const char* value = getenv("AGNI_INTERNAL_RUNTIME_FAULT");
        seen = value && !strcmp(value, "try-alloc");
        __atomic_store_n(&fault, seen, __ATOMIC_RELAXED);
    }
    if (seen || !agni_align_valid(align))
    {
        return NULL;
    }
    if (!bytes)
    {
        bytes = 1;
    }
#if AGNI_TRACE_RESOURCES
    void* payload = agni_trace_allocate(bytes, align, type);
    if (!payload)
    {
        return NULL;
    }
#ifdef AGNI_ASAN_FAULT
    agni_asan_fault(payload, bytes);
#endif
    return payload;
#else
    (void)type;
    void* pointer = agni_block_allocate(bytes, align);
#ifdef AGNI_ASAN_FAULT
    // Same test fault as agni_allocate, so ASan fault injection covers `try new` too.
    if (pointer)
    {
        agni_asan_fault(pointer, bytes);
    }
#endif
    return pointer;
#endif
}
void* agni_allocate(size_t bytes, size_t align, const char* type, const char* file, unsigned line, unsigned column)
{
    const AgniHostRt* host = __atomic_load_n(&agni_host_rt, __ATOMIC_ACQUIRE);
    if (__builtin_expect(host && host->allocate && host->allocate != agni_allocate, 0))
    {
        return host->allocate(bytes, align, type, file, line, column);
    }
    if (!bytes)
    {
        bytes = 1;
    }
    if (!agni_align_valid(align))
    {
        agni_panic("P0005: allocation failed", file, line, column);
    }
#if AGNI_TRACE_RESOURCES
    void* payload = agni_trace_allocate(bytes, align, type);
    if (!payload)
    {
        agni_panic("P0005: allocation failed", file, line, column);
    }
#ifdef AGNI_ASAN_FAULT
    agni_asan_fault(payload, bytes);
#endif
    return payload;
#else
    (void)type;
    void* pointer = agni_block_allocate(bytes, align);
    if (!pointer)
    {
        agni_panic("P0005: allocation failed", file, line, column);
    }
#ifdef AGNI_ASAN_FAULT
    agni_asan_fault(pointer, bytes);
#endif
    return pointer;
#endif
}
void agni_deallocate(void* pointer, size_t bytes, size_t align, const char* type)
{
    const AgniHostRt* host = __atomic_load_n(&agni_host_rt, __ATOMIC_ACQUIRE);
    if (__builtin_expect(host && host->deallocate && host->deallocate != agni_deallocate, 0))
    {
        host->deallocate(pointer, bytes, align, type);
        return;
    }
#if AGNI_TRACE_RESOURCES
    char* payload = pointer;
    uint64_t id;
    memcpy(&id, payload - sizeof id, sizeof id);
    fprintf(stderr, "agni.free %llu %s\n", (unsigned long long)id, type);
    agni_block_free(payload - agni_header_size(align), agni_header_size(align) + (bytes ? bytes : 1), align);
#else
    (void)type;
    agni_block_free(pointer, bytes, align);
#endif
}
// R5.1b: the raw `std::memory` trio (alloc / free / realloc). NULL on failure (the
// caller's `u8*?`), never a panic; the compiler validates align before the call (P0010). No
// trace header: these blocks never meet agni_deallocate.
void* agni_rt_allocate(size_t size, size_t align)
{
    return agni_block_allocate(size, align);
}
void agni_rt_deallocate(void* pointer, size_t size, size_t align)
{
    if (pointer)
    {
        agni_block_free(pointer, size, align);
    }
}
// On failure the old block stays live and untouched (C realloc contract).
void* agni_rt_reallocate(void* pointer, size_t old_size, size_t align, size_t new_size)
{
    if (!pointer)
    {
        return agni_block_allocate(new_size, align);
    }
    if (!new_size)
    {
        new_size = 1;
    }
    if (new_size > AGNI_SIZE_LIMIT || !agni_align_valid(align))
    {
        return NULL;
    }
    if (align <= AGNI_MALLOC_ALIGN)
    {
#ifdef AGNI_ASAN
        agni_block_check(pointer, old_size, align);
#endif
        return realloc(pointer, new_size);
    }
    void* moved = agni_block_allocate(new_size, align);
    if (!moved)
    {
        return NULL;
    }
    memcpy(moved, pointer, old_size < new_size ? old_size : new_size);
    agni_block_free(pointer, old_size, align);
    return moved;
}
void agni_note_drop(const char* type)
{
    const AgniHostRt* host = __atomic_load_n(&agni_host_rt, __ATOMIC_ACQUIRE);
    if (host && host->note_drop && host->note_drop != agni_note_drop)
    {
        host->note_drop(type);
        return;
    }
#if AGNI_TRACE_RESOURCES
    fprintf(stderr, "agni.drop %s\n", type);
#else
    (void)type;
#endif
}
// L3 (D639): the `main` of a `cruxc --test` build. Protocol with `crux test` (stdout, one
// line each, flushed before the test runs so a panic's abort loses nothing):
//   --agni-test-list           prints `list` (`<module>\t<expected panic or ->\t<name>` lines)
//   --agni-test-run I J ...    runs tests I, J, ... in order: `agni-test-begin I` before and
//                              `agni-test-end I` after each; a panic aborts the process and
//                              `crux test` restarts it after the failed test.
//   no arguments               runs every test in order (a direct run).
// Unreferenced (and in its own section) outside test builds: linker GC drops it.
typedef void (*AgniTest)(void);
#ifndef _WIN32
void agni_rt_set_args(int argc, char** argv); // args.c, included below
#endif
int agni_test_main(int argc, char** argv, uint64_t count, const AgniTest* tests, const char* list)
{
    agni_rt_record_main_thread(); // R8.5: the runner's thread is `main`, not the first starter
#ifndef _WIN32
    // HX1.6: std::env::args() inside a test sees the test binary's argv (runner flags included,
    // as Rust's harness does); Windows reads GetCommandLineW itself.
    agni_rt_set_args(argc, argv);
#endif
    if (argc == 2 && strcmp(argv[1], "--agni-test-list") == 0)
    {
        fputs(list, stdout);
        fflush(stdout);
        return 0;
    }
    const int selected = argc >= 2 && strcmp(argv[1], "--agni-test-run") == 0;
    if (argc >= 2 && !selected)
    {
        fputs("agni test binary: usage: [--agni-test-list | --agni-test-run INDEX...]\n", stderr);
        return 2;
    }
    const uint64_t runs = selected ? (uint64_t)(argc - 2) : count;
    for (uint64_t k = 0; k < runs; ++k)
    {
        uint64_t index = k;
        if (selected)
        {
            char* end = NULL;
            index = strtoull(argv[k + 2], &end, 10);
            if (end == argv[k + 2] || *end != '\0' || index >= count)
            {
                fprintf(stderr, "agni test binary: no test %s\n", argv[k + 2]);
                return 2;
            }
        }
        printf("\nagni-test-begin %llu\n", (unsigned long long)index);
        fflush(stdout);
        tests[index]();
        agni_rt_flush_stdout(); // the case's std::io output before the end marker (R6a.4f)
        printf("\nagni-test-end %llu\n", (unsigned long long)index);
        fflush(stdout);
    }
    return 0;
}
// VG (G1b): `main` of a `cruxc --bench` build. Matches `std::test::Bencher` in stdlib/std/test.agni.
typedef struct
{
    uint64_t remaining;
    uint64_t iters;
    uint64_t bytes_per_iter;
    uint64_t start_ns;
    uint64_t end_ns;
    uint64_t start_cpu_ns;
    uint64_t end_cpu_ns;
    uint64_t state;
} AgniBencher;
typedef void (*AgniBench)(AgniBencher*);
static uint64_t agni_bench_now_ns(void)
{
#ifdef _WIN32
    LARGE_INTEGER f, c;
    if (!QueryPerformanceFrequency(&f) || !QueryPerformanceCounter(&c) || f.QuadPart <= 0)
    {
        return 0;
    }
    uint64_t ticks = (uint64_t)c.QuadPart;
    uint64_t freq = (uint64_t)f.QuadPart;
    return (ticks / freq) * 1000000000ULL + ((ticks % freq) * 1000000000ULL) / freq;
#else
    struct timespec ts;
#if defined(__APPLE__)
    clockid_t clk = CLOCK_MONOTONIC;
#else
    clockid_t clk = CLOCK_MONOTONIC;
#endif
    if (clock_gettime(clk, &ts) != 0)
    {
        return 0;
    }
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
#endif
}
int agni_bench_main(int argc, char** argv, uint64_t count, const AgniBench* benches, const char* list)
{
    agni_rt_record_main_thread();
#ifndef _WIN32
    agni_rt_set_args(argc, argv);
#endif
    if (argc == 2 && strcmp(argv[1], "--agni-bench-list") == 0)
    {
        fputs(list, stdout);
        fflush(stdout);
        return 0;
    }
    int has_run = 0;
    uint64_t target_index = 0;
    uint64_t warmup_ms = 300;
    uint64_t samples = 25;
    for (int i = 1; i < argc; ++i)
    {
        if (strcmp(argv[i], "--agni-bench-run") == 0 && i + 1 < argc)
        {
            has_run = 1;
            target_index = strtoull(argv[++i], NULL, 10);
        }
        else if (strcmp(argv[i], "--warmup-ms") == 0 && i + 1 < argc)
        {
            warmup_ms = strtoull(argv[++i], NULL, 10);
        }
        else if (strcmp(argv[i], "--samples") == 0 && i + 1 < argc)
        {
            samples = strtoull(argv[++i], NULL, 10);
            if (samples < 1)
            {
                samples = 1;
            }
        }
        else
        {
            fprintf(stderr, "agni bench binary: usage: [--agni-bench-list | --agni-bench-run I "
                            "[--warmup-ms M] [--samples S]]\n");
            return 2;
        }
    }
    if (has_run && target_index >= count)
    {
        fprintf(stderr, "agni bench binary: no bench %llu\n", (unsigned long long)target_index);
        return 2;
    }
    uint64_t start_idx = has_run ? target_index : 0;
    uint64_t end_idx = has_run ? (target_index + 1) : count;
    for (uint64_t idx = start_idx; idx < end_idx; ++idx)
    {
        // Warmup + calibration: scale N until one batch >= 10 ms (capped for zero-work benches).
        uint64_t n = 1;
        uint64_t warmup_budget = warmup_ms * 1000000ULL;
        uint64_t target_sample_ns = 10000000ULL;
        uint64_t warmup_start = agni_bench_now_ns();
        for (;;)
        {
            AgniBencher b = {n, n, 0, 0, 0, 0, 0, 0};
            benches[idx](&b);
            uint64_t dt = b.end_ns >= b.start_ns ? b.end_ns - b.start_ns : 0;
            uint64_t elapsed = agni_bench_now_ns() - warmup_start;
            if (dt >= target_sample_ns || n >= (1ULL << 30))
            {
                if (dt > target_sample_ns * 2 && n > 1)
                {
                    uint64_t scaled = (n * target_sample_ns) / dt;
                    n = scaled > 0 ? scaled : 1;
                }
                break;
            }
            if (elapsed >= warmup_budget && n >= 16)
            {
                if (dt > 0)
                {
                    uint64_t est = (n * target_sample_ns) / dt;
                    if (est > n)
                    {
                        n = est > (1ULL << 30) ? (1ULL << 30) : est;
                    }
                }
                break;
            }
            uint64_t next_n = n * 2;
            if (dt > 0 && dt < target_sample_ns / 8)
            {
                next_n = (n * target_sample_ns) / dt;
                if (next_n <= n)
                {
                    next_n = n * 2;
                }
                if (next_n > n * 64)
                {
                    next_n = n * 64;
                }
            }
            n = next_n > (1ULL << 30) ? (1ULL << 30) : next_n;
        }
        printf("agni-bench-begin %llu\n", (unsigned long long)idx);
        fflush(stdout);
        uint64_t total_cpu_ns = 0;
        uint64_t bytes_per_iter = 0;
        for (uint64_t s = 0; s < samples; ++s)
        {
            AgniBencher b = {n, n, 0, 0, 0, 0, 0, 0};
            benches[idx](&b);
            uint64_t wall_ns = b.end_ns >= b.start_ns ? b.end_ns - b.start_ns : 0;
            uint64_t cpu_ns = b.end_cpu_ns >= b.start_cpu_ns ? b.end_cpu_ns - b.start_cpu_ns : 0;
            total_cpu_ns += cpu_ns;
            if (b.bytes_per_iter > 0)
            {
                bytes_per_iter = b.bytes_per_iter;
            }
            printf("agni-bench-sample %llu %llu %llu\n", (unsigned long long)idx, (unsigned long long)n,
                   (unsigned long long)wall_ns);
        }
        agni_rt_flush_stdout();
        printf("agni-bench-end %llu %llu %llu\n", (unsigned long long)idx, (unsigned long long)total_cpu_ns,
               (unsigned long long)bytes_per_iter);
        fflush(stdout);
    }
    return 0;
}
// R6a.3: startup hooks (args, SIGPIPE) in the same precompiled object.
#include "args.c"
// R6a.4f: std::io's global buffered stdout storage + exit flush hook.
#include "stdout.c"
// H7.4: std::arch::has_feature detection (no constructor; pulled in only by a check).
#include "cpu.c"
// RO.6: crash dump / report handler + P0007 stack overflow guard (unloaded until std::crash).
#include "crash.c"

// LD-033: opt-in per-thread error-return trace ring buffer (compiled with -ffunction-sections
// -fdata-sections and unreferenced unless the binary was built with --error-traces).
#define AGNI_ERROR_TRACE_CAP 64u
#define AGNI_ERROR_TRACE_ORIGIN 0u
#define AGNI_ERROR_TRACE_PROPAGATE 1u

typedef struct
{
    const char* fn;
    const char* file;
    uint32_t line;
    uint32_t col;
    uint32_t kind;
} AgniErrorTraceEntry;

typedef struct
{
    AgniErrorTraceEntry entries[AGNI_ERROR_TRACE_CAP];
    uint32_t count;
    uint64_t total;
} AgniErrorTraceRing;

static int agni_error_trace_tls_state = 0; // 0 = uninit, 1 = creating, 2 = ready, -1 = failed
#ifdef _WIN32
static DWORD agni_error_trace_tls_key = 0;
static void WINAPI agni_error_trace_fls_free(PVOID ptr)
{
    free(ptr);
}
#else
static pthread_key_t agni_error_trace_tls_key;
#endif

static int agni_error_trace_init_key(void)
{
    int state = __atomic_load_n(&agni_error_trace_tls_state, __ATOMIC_ACQUIRE);
    if (state == 2)
    {
        return 1;
    }
    if (state < 0)
    {
        return 0;
    }
    int expected = 0;
    if (__atomic_compare_exchange_n(&agni_error_trace_tls_state, &expected, 1, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
    {
#ifdef _WIN32
        DWORD key = FlsAlloc(agni_error_trace_fls_free);
        if (key == FLS_OUT_OF_INDEXES)
        {
            __atomic_store_n(&agni_error_trace_tls_state, -1, __ATOMIC_RELEASE);
            return 0;
        }
        agni_error_trace_tls_key = key;
#else
        if (pthread_key_create(&agni_error_trace_tls_key, free) != 0)
        {
            __atomic_store_n(&agni_error_trace_tls_state, -1, __ATOMIC_RELEASE);
            return 0;
        }
#endif
        __atomic_store_n(&agni_error_trace_tls_state, 2, __ATOMIC_RELEASE);
        return 1;
    }
    for (;;)
    {
        state = __atomic_load_n(&agni_error_trace_tls_state, __ATOMIC_ACQUIRE);
        if (state == 2)
        {
            return 1;
        }
        if (state < 0)
        {
            return 0;
        }
    }
}

static AgniErrorTraceRing* agni_error_trace_ring_get(int create)
{
    if (!agni_error_trace_init_key())
    {
        return NULL;
    }
#ifdef _WIN32
    AgniErrorTraceRing* ring = (AgniErrorTraceRing*)FlsGetValue(agni_error_trace_tls_key);
    if (!ring && create)
    {
        ring = (AgniErrorTraceRing*)calloc(1, sizeof(AgniErrorTraceRing));
        if (ring && !FlsSetValue(agni_error_trace_tls_key, ring))
        {
            free(ring);
            ring = NULL;
        }
    }
#else
    AgniErrorTraceRing* ring = (AgniErrorTraceRing*)pthread_getspecific(agni_error_trace_tls_key);
    if (!ring && create)
    {
        ring = (AgniErrorTraceRing*)calloc(1, sizeof(AgniErrorTraceRing));
        if (ring && pthread_setspecific(agni_error_trace_tls_key, ring) != 0)
        {
            free(ring);
            ring = NULL;
        }
    }
#endif
    return ring;
}

static const AgniErrorTraceEntry* agni_error_trace_at(uint32_t index)
{
    const AgniErrorTraceRing* ring = agni_error_trace_ring_get(0);
    if (!ring || index >= ring->count)
    {
        return NULL;
    }
    uint64_t oldest =
        ring->total > (uint64_t)AGNI_ERROR_TRACE_CAP ? ring->total - (uint64_t)AGNI_ERROR_TRACE_CAP : 0ULL;
    uint32_t slot = (uint32_t)((oldest + (uint64_t)index) % (uint64_t)AGNI_ERROR_TRACE_CAP);
    return &ring->entries[slot];
}

void agni_rt_error_trace_print(void)
{
    const AgniErrorTraceRing* ring = agni_error_trace_ring_get(0);
    if (!ring || ring->count == 0)
    {
        return;
    }
    fprintf(stderr, "agni-error-trace count=%u\n", (unsigned)ring->count);
    for (uint32_t i = 0; i < ring->count; ++i)
    {
        const AgniErrorTraceEntry* entry = agni_error_trace_at(i);
        if (!entry)
        {
            continue;
        }
        const char* kind = entry->kind == AGNI_ERROR_TRACE_ORIGIN ? "err" : "try";
        fprintf(stderr, "  %s %s at %s:%u:%u\n", kind, entry->fn ? entry->fn : "<unknown>",
                entry->file ? entry->file : "<unknown>", (unsigned)entry->line, (unsigned)entry->col);
    }
    fflush(stderr);
}

void agni_error_trace_record(uint32_t kind, const char* fn, const char* file, uint32_t line, uint32_t col)
{
    if (!__atomic_load_n(&agni_error_trace_reporter, __ATOMIC_RELAXED))
    {
        __atomic_store_n(&agni_error_trace_reporter, agni_rt_error_trace_print, __ATOMIC_RELEASE);
    }
    AgniErrorTraceRing* ring = agni_error_trace_ring_get(1);
    if (!ring)
    {
        return;
    }
    if (kind == AGNI_ERROR_TRACE_ORIGIN)
    {
        ring->count = 0u;
        ring->total = 0ULL;
    }
    uint32_t slot = (uint32_t)(ring->total % (uint64_t)AGNI_ERROR_TRACE_CAP);
    ring->entries[slot].fn = fn;
    ring->entries[slot].file = file;
    ring->entries[slot].line = line;
    ring->entries[slot].col = col;
    ring->entries[slot].kind = kind;
    ring->total += 1ULL;
    if (ring->count < AGNI_ERROR_TRACE_CAP)
    {
        ring->count += 1u;
    }
}

uint32_t agni_rt_error_trace_count(void)
{
    const AgniErrorTraceRing* ring = agni_error_trace_ring_get(0);
    return ring ? ring->count : 0u;
}

void agni_rt_error_trace_clear(void)
{
    AgniErrorTraceRing* ring = agni_error_trace_ring_get(0);
    if (ring)
    {
        ring->count = 0u;
        ring->total = 0ULL;
    }
}

uint32_t agni_rt_error_trace_kind(uint32_t index)
{
    const AgniErrorTraceEntry* entry = agni_error_trace_at(index);
    return entry ? entry->kind : 0u;
}

uint32_t agni_rt_error_trace_line(uint32_t index)
{
    const AgniErrorTraceEntry* entry = agni_error_trace_at(index);
    return entry ? entry->line : 0u;
}

uint32_t agni_rt_error_trace_col(uint32_t index)
{
    const AgniErrorTraceEntry* entry = agni_error_trace_at(index);
    return entry ? entry->col : 0u;
}

const char* agni_rt_error_trace_fn(uint32_t index)
{
    const AgniErrorTraceEntry* entry = agni_error_trace_at(index);
    return entry && entry->fn ? entry->fn : agni_no_text;
}

const char* agni_rt_error_trace_file(uint32_t index)
{
    const AgniErrorTraceEntry* entry = agni_error_trace_at(index);
    return entry && entry->file ? entry->file : agni_no_text;
}

const AgniHostRt* agni_rt_host_table(void)
{
    static const AgniHostRt table = {
        2,          agni_allocate,       agni_deallocate,           agni_note_drop,    agni_rt_flush_stdout,
        agni_panic, agni_rt_main_thread, agni_rt_claim_main_thread, agni_try_allocate,
    };
    return &table;
}

void agni_rt_set_thread_priority(int32_t level)
{
#ifdef _WIN32
    int prio = THREAD_PRIORITY_NORMAL;
    if (level <= -2)
    {
        prio = THREAD_PRIORITY_LOWEST;
    }
    else if (level == -1)
    {
        prio = THREAD_PRIORITY_BELOW_NORMAL;
    }
    else if (level == 1)
    {
        prio = THREAD_PRIORITY_ABOVE_NORMAL;
    }
    else if (level >= 2)
    {
        prio = THREAD_PRIORITY_HIGHEST;
    }
    (void)SetThreadPriority(GetCurrentThread(), prio);
#elif defined(__linux__)
    int nice_val = 0;
    if (level <= -2)
    {
        nice_val = 10;
    }
    else if (level == -1)
    {
        nice_val = 5;
    }
    else if (level == 1)
    {
        nice_val = -5;
    }
    else if (level >= 2)
    {
        nice_val = -10;
    }
    (void)setpriority(PRIO_PROCESS, 0, nice_val);
#elif defined(__APPLE__)
    qos_class_t qos = QOS_CLASS_DEFAULT;
    if (level <= -2)
    {
        qos = QOS_CLASS_BACKGROUND;
    }
    else if (level == -1)
    {
        qos = QOS_CLASS_UTILITY;
    }
    else if (level == 1)
    {
        qos = QOS_CLASS_USER_INITIATED;
    }
    else if (level >= 2)
    {
        qos = QOS_CLASS_USER_INTERACTIVE;
    }
    (void)pthread_set_qos_class_self_np(qos, 0);
#else
    (void)level;
#endif
}
