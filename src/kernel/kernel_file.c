/*
 * kernel_file.c - Xbox File I/O
 *
 * Implements the Nt*File kernel functions. All Xbox device paths are
 * translated through kernel_path.c before use.
 *
 * The Xbox kernel uses NT-style file I/O with ANSI strings in
 * OBJECT_ATTRIBUTES (unlike Windows NT, which uses Unicode).
 *
 * Two backends:
 *   _WIN32  -> Win32 CreateFileW / ReadFile / FindFirstFileW ...
 *   POSIX   -> open / read / write / stat / opendir ...
 * The Xbox semantics (disposition mapping, IO_STATUS_BLOCK, info classes)
 * are identical on both; only the host syscalls differ.
 */

#define _GNU_SOURCE   /* FNM_CASEFOLD */
#include "kernel.h"
#include <string.h>
#include <stdio.h>
#include <stddef.h>
#include <stdlib.h>

#ifndef STATUS_BUFFER_TOO_SMALL
#define STATUS_BUFFER_TOO_SMALL ((NTSTATUS)0xC0000023L)
#endif
#ifndef STATUS_INFO_LENGTH_MISMATCH
#define STATUS_INFO_LENGTH_MISMATCH ((NTSTATUS)0xC0000004L)
#endif

static INIT_ONCE s_dir_cs_once = INIT_ONCE_STATIC_INIT;

static BOOL CALLBACK initialize_dir_cs(PINIT_ONCE once, PVOID parameter, PVOID *context)
{
    (void)once;
    (void)context;
    InitializeCriticalSection((LPCRITICAL_SECTION)parameter);
    return TRUE;
}

static void ensure_dir_cs(CRITICAL_SECTION *cs)
{
    InitOnceExecuteOnce(&s_dir_cs_once, initialize_dir_cs, cs, NULL);
}

#if !defined(_WIN32)
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <dirent.h>
#include <fnmatch.h>
#endif

/* Object handles and unsupported-code notes, defined in kernel_io.c. Declared
 * here, not in kernel.h, because only this file and kernel_bridge.c use them. */
extern NTSTATUS xbox_OpenSymbolicLink(const char* name, HANDLE* out);
extern const char* xbox_SymbolicLinkHandleTarget(HANDLE h);
extern int xbox_CloseObjectHandle(HANDLE h);
extern void xbox_NoteUnsupportedIoctl(const char* what, ULONG code);
static void xbox_dir_context_close(HANDLE FileHandle);

/* Get the ANSI path from OBJECT_ATTRIBUTES (platform-independent). */
static const char* get_xbox_path(PXBOX_OBJECT_ATTRIBUTES ObjectAttributes)
{
    if (!ObjectAttributes || !ObjectAttributes->ObjectName ||
        !ObjectAttributes->ObjectName->Buffer)
        return NULL;
    return ObjectAttributes->ObjectName->Buffer;
}

/* Default emulated volume geometry: 512-byte sectors and 16 KB clusters.
 * Host capacity is expressed in these allocation units; this is not a claim
 * that every Xbox device or FATX volume has the same geometry. */
#define XBOX_BYTES_PER_SECTOR       512u
#define XBOX_SECTORS_PER_CLUSTER    32u      /* 512 * 32 = 16384 */

/* The utility drive is the exception. XAPI formats a title's cache partition
 * (Harddisk0\Partition3-5, the Z: drive) with the cluster size the XBE asks
 * for: the top two bits of the header's init flags (0x10124) scale 16 KB, so
 * 0, 1, 2 give 16, 32 and 64 KB. After formatting, XMountUtilityDrive checks
 * SectorsPerAllocationUnit * BytesPerSector against that same size and fails
 * with STATUS_UNRECOGNIZED_VOLUME otherwise, and XAPI then boots to the
 * dashboard with an error before the title's main runs. Turok: Evolution
 * (init flags 0x80000007, 64 KB) does exactly that against a fixed 16 KB.
 *
 * A title whose flags leave those bits clear gets 16 KB, as before. Only the
 * cache partitions get it; E: and the rest keep the 16 KB above. */
static ULONG s_utility_sectors_per_cluster = XBOX_SECTORS_PER_CLUSTER;

/* Called by xbox_MemoryLayoutInit with the XBE header's init flags, so this
 * file needs no guest memory of its own. Until then, 16 KB. */
void xbox_file_set_init_flags(uint32_t init_flags)
{
    /* 0..2 name 16, 32 and 64 KB; 3 names nothing, so it gets the largest. */
    uint32_t shift = init_flags >> 30;
    s_utility_sectors_per_cluster = XBOX_SECTORS_PER_CLUSTER << (shift > 2 ? 2 : shift);
}

static ULONG xbox_utility_sectors_per_cluster(void)
{
    return s_utility_sectors_per_cluster;
}

/* "PartitionN.img" with N in 3..5: the image kernel_path.c backs
 * \Device\Harddisk0\PartitionN with, i.e. a cache partition. `name` is the
 * last path component. */
static int xbox_is_cache_partition_image(const char *name)
{
    static const char head[] = "partition";
    static const char tail[] = ".img";
    int i;
    for (i = 0; i < 9; i++)
        if ((name[i] | 0x20) != head[i]) return 0;
    if (name[9] < '3' || name[9] > '5') return 0;
    for (i = 0; i < 4; i++)
        if ((name[10 + i] | (tail[i] == '.' ? 0 : 0x20)) != tail[i]) return 0;
    return name[14] == '\0';
}

/* Volume handles opened on a cache partition. The free-space open of a
 * partition is redirected to the directory holding its image (see
 * NtCreateFile), so by the time NtQueryVolumeInformationFile sees the handle
 * nothing about it says which partition it was. NtCreateFile records it here
 * while it still knows, and NtClose forgets it before the handle value can be
 * reused. A full table only means a later query reports 16 KB, which is what
 * every handle got before. */
#define XBOX_CACHE_VOL_MAX 16
static PVOID volatile s_cache_vol[XBOX_CACHE_VOL_MAX];

static void cache_vol_mark(HANDLE h)
{
    int i;
    for (i = 0; i < XBOX_CACHE_VOL_MAX; i++)
        if (InterlockedCompareExchangePointer(&s_cache_vol[i], (PVOID)h, NULL) == NULL)
            return;
}

static int cache_vol_take(HANDLE h, int remove)
{
    int i;
    for (i = 0; i < XBOX_CACHE_VOL_MAX; i++)
        if (s_cache_vol[i] == (PVOID)h) {
            if (remove)
                InterlockedCompareExchangePointer(&s_cache_vol[i], NULL, (PVOID)h);
            return 1;
        }
    return 0;
}

/* ======================================================================== */
/* Shared by both backends. kernel_bridge.c calls xbox_LastFileError()
 * unconditionally, so defining it only under _WIN32 leaves every POSIX link
 * with an undefined symbol -- invisible until something links an executable,
 * because a static archive never resolves its own references.
 *
 * Both backends set it on a failed open: the Win32 error, or on POSIX the
 * Win32 code its errno corresponds to (NtCreateFile only). */
/* A bridge reads this after its host open returns. Streaming workers can open
 * simultaneously, so another thread must not replace that call's reason. */
static XBOX_THREAD_LOCAL uint32_t g_xbox_last_file_error;

/* Startup configuration; immutable while file operations are running. */
static int s_share_read_only;
void xbox_SetReadOnlyFileSharing(BOOLEAN enabled)
{
    s_share_read_only = enabled != FALSE;
}


uint32_t xbox_LastFileError(void)
{
    return g_xbox_last_file_error;
}

#if defined(_WIN32)
/* ====================  Win32 backend  =================================== */
/* ======================================================================== */

static INIT_ONCE s_file_hitch_once = INIT_ONCE_STATIC_INIT;
static volatile LONG s_file_hitch_ready;
static int s_file_hitch_enabled;
static LARGE_INTEGER s_file_hitch_frequency;

/* Opt-in evidence for failed shared-file opens. The ledger does not change
 * the effective access or sharing policy: it records opens, never retries or
 * closes an owner's handle. It is diagnostic only, not handle ownership. */
typedef struct XboxFileDiagOpen {
    struct XboxFileDiagOpen *next;
    HANDLE handle;
    DWORD thread;
    ULONG access, share, disposition, options;
    WCHAR path[MAX_PATH];
} XboxFileDiagOpen;

static INIT_ONCE s_file_diag_once = INIT_ONCE_STATIC_INIT;
static volatile LONG s_file_diag_ready;
static int s_file_diag_enabled;
static SRWLOCK s_file_diag_lock = SRWLOCK_INIT;
static XboxFileDiagOpen *s_file_diag_opens;

static BOOL CALLBACK file_diag_initialize(PINIT_ONCE once, PVOID parameter,
                                         PVOID *context)
{
    const char *setting = getenv("RECOMP_FILE_DIAGNOSTICS");
    (void)once; (void)parameter; (void)context;
    s_file_diag_enabled = setting && *setting && strcmp(setting, "0") != 0;
    InterlockedExchange(&s_file_diag_ready, 1);
    return TRUE;
}

static void file_diag_init(void)
{
    if (!s_file_diag_ready)
        InitOnceExecuteOnce(&s_file_diag_once, file_diag_initialize, NULL, NULL);
}

static int file_diag_path(const WCHAR *path, WCHAR normalized[MAX_PATH])
{
    WCHAR unc[MAX_PATH];
    DWORD length;
    if (!_wcsnicmp(path, L"\\\\?\\UNC\\", 8)) {
        if (swprintf_s(unc, MAX_PATH, L"\\\\%s", path + 8) < 0) return 0;
        path = unc;
    } else if (!_wcsnicmp(path, L"\\\\?\\", 4)) {
        path += 4;
    }
    length = GetFullPathNameW(path, MAX_PATH, normalized, NULL);
    return length && length < MAX_PATH;
}

static void file_diag_open(HANDLE handle, const WCHAR *path, ULONG access,
                           ULONG share, ULONG disposition, ULONG options)
{
    XboxFileDiagOpen *entry;
    WCHAR normalized[MAX_PATH];
    DWORD error = GetLastError();
    file_diag_init();
    if (!s_file_diag_enabled || !file_diag_path(path, normalized)) goto done;
    entry = malloc(sizeof *entry);
    if (!entry) {
        fprintf(stderr, "[FILE_DIAG] file open could not be recorded handle=%p\n", handle);
        goto done;
    }
    entry->handle = handle;
    entry->thread = GetCurrentThreadId();
    entry->access = access; entry->share = share;
    entry->disposition = disposition; entry->options = options;
    wcscpy_s(entry->path, MAX_PATH, normalized);
    AcquireSRWLockExclusive(&s_file_diag_lock);
    entry->next = s_file_diag_opens;
    s_file_diag_opens = entry;
    ReleaseSRWLockExclusive(&s_file_diag_lock);
done:
    SetLastError(error);
}

static BOOL file_diag_close_native(HANDLE handle)
{
    XboxFileDiagOpen **link, *entry = NULL;
    DWORD error;
    BOOL closed;
    if (!s_file_diag_enabled) return CloseHandle(handle);
    /* Serialize the close with ledger publication: once CloseHandle returns,
     * another thread may already get this same native handle value. Removing
     * by value after releasing the lock could erase that newer open's record. */
    AcquireSRWLockExclusive(&s_file_diag_lock);
    closed = CloseHandle(handle);
    error = GetLastError();
    if (closed) {
        for (link = &s_file_diag_opens; *link; link = &(*link)->next) {
            if ((*link)->handle != handle) continue;
            entry = *link;
            *link = entry->next;
            break;
        }
    }
    ReleaseSRWLockExclusive(&s_file_diag_lock);
    free(entry);
    SetLastError(error);
    return closed;
}

/* SystemExtendedHandleInformation is used only on the failed-open path.
 * Duplicate current-process handles long enough to query their disk paths,
 * then close the duplicates. No foreign-process handles are opened, and no
 * original handle is altered. A handle can disappear concurrently; such a
 * failed duplicate is simply omitted rather than treated as an owner. */
typedef struct XboxFileDiagHandleEntry {
    PVOID object;
    ULONG_PTR process_id, handle;
    ULONG access;
    USHORT backtrace, type;
    ULONG attributes, reserved;
} XboxFileDiagHandleEntry;
typedef struct XboxFileDiagHandles {
    ULONG_PTR count, reserved;
    XboxFileDiagHandleEntry entries[1];
} XboxFileDiagHandles;
typedef LONG (NTAPI *XboxFileDiagQuerySystem)(ULONG, PVOID, ULONG, PULONG);

static void file_diag_host_handles(const WCHAR *failed_path)
{
    XboxFileDiagQuerySystem query = (XboxFileDiagQuerySystem)GetProcAddress(
        GetModuleHandleW(L"ntdll.dll"), "NtQuerySystemInformation");
    XboxFileDiagHandles *snapshot = NULL;
    ULONG capacity = 1024u * 1024u, needed = 0;
    LONG status;
    unsigned owners = 0;
    if (!query) goto unavailable;
    for (;;) {
        snapshot = malloc(capacity);
        if (!snapshot) goto unavailable;
        status = query(64u, snapshot, capacity, &needed);
        if (status >= 0) break;
        free(snapshot); snapshot = NULL;
        if ((ULONG)status != 0xC0000004u || capacity >= 32u * 1024u * 1024u)
            goto unavailable;
        capacity *= 2;
        if (needed > capacity) capacity = needed;
        if (capacity > 32u * 1024u * 1024u) goto unavailable;
    }
    if (snapshot->count > (capacity - offsetof(XboxFileDiagHandles, entries)) /
                           sizeof snapshot->entries[0]) goto unavailable;
    for (ULONG_PTR i = 0; i < snapshot->count; ++i) {
        const XboxFileDiagHandleEntry *item = &snapshot->entries[i];
        HANDLE duplicate;
        WCHAR path[MAX_PATH], normalized[MAX_PATH];
        DWORD length;
        int tracked = 0;
        if (item->process_id != GetCurrentProcessId()) continue;
        if (!DuplicateHandle(GetCurrentProcess(), (HANDLE)item->handle,
                GetCurrentProcess(), &duplicate, 0, FALSE, DUPLICATE_SAME_ACCESS)) continue;
        if (GetFileType(duplicate) != FILE_TYPE_DISK) {
            CloseHandle(duplicate);
            continue;
        }
        length = GetFinalPathNameByHandleW(duplicate, path, MAX_PATH,
                                         FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
        CloseHandle(duplicate);
        if (!length || length >= MAX_PATH || !file_diag_path(path, normalized) ||
            _wcsicmp(normalized, failed_path)) continue;
        AcquireSRWLockShared(&s_file_diag_lock);
        for (XboxFileDiagOpen *entry = s_file_diag_opens; entry; entry = entry->next)
            if (entry->handle == (HANDLE)item->handle &&
                !_wcsicmp(entry->path, failed_path)) { tracked = 1; break; }
        ReleaseSRWLockShared(&s_file_diag_lock);
        fprintf(stderr, "[FILE_DIAG] host_same_file handle=%p granted=0x%08lX guest_tracked=%d\n",
                (HANDLE)item->handle, (unsigned long)item->access, tracked);
        ++owners;
    }
    fprintf(stderr, "[FILE_DIAG] current_process_same_file_handles=%u; external or transient ownership is not determined\n",
            owners);
    free(snapshot);
    return;
unavailable:
    free(snapshot);
    fprintf(stderr, "[FILE_DIAG] current-process handle inventory unavailable; lock ownership unresolved\n");
}

static void file_diag_failure(const WCHAR *path, DWORD error)
{
    WCHAR normalized[MAX_PATH];
    unsigned owners = 0;
    file_diag_init();
    if (!s_file_diag_enabled || error != ERROR_SHARING_VIOLATION ||
        !file_diag_path(path, normalized))
        goto done;
    fprintf(stderr, "[FILE_DIAG] sharing failure pid=%lu thread=%lu path=%ls\n",
            (unsigned long)GetCurrentProcessId(), (unsigned long)GetCurrentThreadId(), normalized);
    AcquireSRWLockShared(&s_file_diag_lock);
    for (XboxFileDiagOpen *entry = s_file_diag_opens; entry; entry = entry->next) {
        if (_wcsicmp(entry->path, normalized)) continue;
        fprintf(stderr, "[FILE_DIAG] guest_same_file handle=%p open_thread=%lu access=0x%08X share=0x%X disposition=%u options=0x%X\n",
                entry->handle, (unsigned long)entry->thread, (unsigned)entry->access,
                (unsigned)entry->share, (unsigned)entry->disposition, (unsigned)entry->options);
        ++owners;
    }
    ReleaseSRWLockShared(&s_file_diag_lock);
    fprintf(stderr, "[FILE_DIAG] active_guest_same_file_handles=%u\n", owners);
    file_diag_host_handles(normalized);
    fflush(stderr);
done:
    SetLastError(error);
}

static BOOL CALLBACK file_hitch_init(PINIT_ONCE once, PVOID parameter,
                                     PVOID *context)
{
    const char *setting = getenv("RECOMP_HITCH_TRACE");
    (void)once; (void)parameter; (void)context;
    s_file_hitch_enabled = setting && *setting && strcmp(setting, "0") != 0;
    if (s_file_hitch_enabled)
        QueryPerformanceFrequency(&s_file_hitch_frequency);
    InterlockedExchange(&s_file_hitch_ready, 1);
    return TRUE;
}

static int64_t file_hitch_begin(void)
{
    LARGE_INTEGER now;
    if (!s_file_hitch_ready)
        InitOnceExecuteOnce(&s_file_hitch_once, file_hitch_init, NULL, NULL);
    if (!s_file_hitch_enabled) return 0;
    QueryPerformanceCounter(&now);
    return now.QuadPart;
}

static void file_hitch_end(int64_t started, HANDLE handle, ULONG length,
                           PLARGE_INTEGER offset, DWORD bytes, BOOL result,
                           DWORD error)
{
    LARGE_INTEGER ended;
    double ms, duration;
    if (!started) return;
    QueryPerformanceCounter(&ended);
    ms = 1000.0 / (double)s_file_hitch_frequency.QuadPart;
    duration = (ended.QuadPart - started) * ms;
    if (duration >= 8.0)
        fprintf(stderr,
            "[HITCH] phase=file_read qpc_ms=%.3f start_qpc_ms=%.3f "
            "duration_ms=%.3f thread=%lu handle=%p length=%u offset=%lld "
            "bytes=%lu error=%lu\n",
            ended.QuadPart * ms, started * ms, duration,
            (unsigned long)GetCurrentThreadId(), handle, (unsigned)length,
            offset ? (long long)offset->QuadPart : -1LL,
            (unsigned long)bytes, (unsigned long)(result ? ERROR_SUCCESS : error));
    /* Timing and diagnostics must not replace the read's last-error value. */
    SetLastError(error);
}

/* Convert Xbox create disposition to Win32 */
static DWORD xbox_disposition_to_win32(ULONG Disposition)
{
    switch (Disposition) {
        case XBOX_FILE_SUPERSEDE:    return CREATE_ALWAYS;
        case XBOX_FILE_OPEN:         return OPEN_EXISTING;
        case XBOX_FILE_CREATE:       return CREATE_NEW;
        case XBOX_FILE_OPEN_IF:      return OPEN_ALWAYS;
        case XBOX_FILE_OVERWRITE:    return TRUNCATE_EXISTING;
        case XBOX_FILE_OVERWRITE_IF: return CREATE_ALWAYS;
        default:                     return OPEN_EXISTING;
    }
}

/* Convert Xbox access mask to Win32 */
static DWORD xbox_access_to_win32(ACCESS_MASK Access)
{
    DWORD result = 0;
    if (Access & XBOX_GENERIC_READ)           result |= GENERIC_READ;
    if (Access & XBOX_GENERIC_WRITE)          result |= GENERIC_WRITE;
    if (Access & XBOX_GENERIC_ALL)            result |= GENERIC_ALL;
    if (Access & XBOX_FILE_READ_DATA)         result |= FILE_READ_DATA;
    if (Access & XBOX_FILE_WRITE_DATA)        result |= FILE_WRITE_DATA;
    if (Access & XBOX_FILE_APPEND_DATA)       result |= FILE_APPEND_DATA;
    if (Access & XBOX_FILE_READ_ATTRIBUTES)   result |= FILE_READ_ATTRIBUTES;
    if (Access & XBOX_FILE_WRITE_ATTRIBUTES)  result |= FILE_WRITE_ATTRIBUTES;
    if (Access & XBOX_SYNCHRONIZE)            result |= SYNCHRONIZE;
    if (Access & XBOX_DELETE)                  result |= DELETE;
    if (result == 0 || result == SYNCHRONIZE)
        result |= GENERIC_READ;
    return result;
}

/* Convert Xbox share access to Win32 */
static DWORD xbox_share_to_win32(ULONG Share)
{
    DWORD result = 0;
    if (Share & 0x01) result |= FILE_SHARE_READ;
    if (Share & 0x02) result |= FILE_SHARE_WRITE;
    if (Share & 0x04) result |= FILE_SHARE_DELETE;
    return result;
}

/* FATX overwrite semantics (Win32 side; the POSIX backend below has the
 * same rule and the long story, at s_overwrite_pending).
 *
 * An overwrite open (FILE_SUPERSEDE, FILE_OVERWRITE, FILE_OVERWRITE_IF) of an
 * existing file sets its size to 0 on FATX, but FATX keeps no valid-data
 * length, so a later SetEndOfFile that grows the file brings back the bytes
 * already on disk. A title's z: texture cache can depend on it: it writes
 * x.tmp, reopens it with CREATE_ALWAYS, only sets the end of file to the true
 * size, and renames it to x.dat. CREATE_ALWAYS / TRUNCATE_EXISTING on NTFS (and
 * Wine's ftruncate) zero-fill on the regrow, so every cache file came out as
 * zeros of the right length.
 *
 * So an overwrite of an existing non-empty file opens it with OPEN_EXISTING
 * and marks the handle pending. If the first thing done with it is setting
 * the end of file, that is a plain SetEndOfFile to the new size, which keeps
 * the bytes below it. Anything else (read, write, size query, allocation,
 * close) first truncates to 0, the normal overwrite. A position query does
 * not settle: XAPI SetEndOfFile makes one before it sets the end of file. */
#define FATX_PENDING_MAX 64
static HANDLE s_overwrite_pending[FATX_PENDING_MAX];
static SRWLOCK s_overwrite_lock = SRWLOCK_INIT;

static int disposition_overwrites(ULONG disposition)
{
    return disposition == XBOX_FILE_SUPERSEDE
        || disposition == XBOX_FILE_OVERWRITE
        || disposition == XBOX_FILE_OVERWRITE_IF;
}

/* Mark h pending. Returns 0 if the table is full. */
static int overwrite_mark(HANDLE h)
{
    int i, ok = 0;
    AcquireSRWLockExclusive(&s_overwrite_lock);
    for (i = 0; i < FATX_PENDING_MAX; i++)
        if (!s_overwrite_pending[i]) { s_overwrite_pending[i] = h; ok = 1; break; }
    ReleaseSRWLockExclusive(&s_overwrite_lock);
    return ok;
}

/* Take the pending mark without truncating. Returns 1 if h was pending. */
static int overwrite_take(HANDLE h)
{
    int i, was = 0;
    if (!h || h == INVALID_HANDLE_VALUE)
        return 0;
    AcquireSRWLockExclusive(&s_overwrite_lock);
    for (i = 0; i < FATX_PENDING_MAX; i++)
        if (s_overwrite_pending[i] == h) { s_overwrite_pending[i] = NULL; was = 1; break; }
    ReleaseSRWLockExclusive(&s_overwrite_lock);
    return was;
}

/* Truncate to 0, keeping the file pointer where it was. */
static void truncate_to_zero(HANDLE h)
{
    LARGE_INTEGER cur, zero;
    zero.QuadPart = 0;
    if (!SetFilePointerEx(h, zero, &cur, FILE_CURRENT))
        cur.QuadPart = 0;
    SetFilePointerEx(h, zero, NULL, FILE_BEGIN);
    if (!SetEndOfFile(h))
        xbox_log(XBOX_LOG_WARN, XBOX_LOG_FILE,
                 "overwrite: truncate failed err=%u", GetLastError());
    SetFilePointerEx(h, cur, NULL, FILE_BEGIN);
}

/* Finish a pending overwrite: truncate to 0. */
static void overwrite_settle(HANDLE h)
{
    if (overwrite_take(h))
        truncate_to_zero(h);
}

/* The access a handle was granted (0 if it cannot be read), for failure
 * reports: ERROR_ACCESS_DENIED on a handle says little without it. */
static ULONG handle_granted_access(HANDLE h)
{
    typedef LONG (WINAPI *query_object_fn)(HANDLE, int, PVOID, ULONG, PULONG);
    static query_object_fn query;
    ULONG info[14];                 /* PUBLIC_OBJECT_BASIC_INFORMATION */
    if (!query)
        query = (query_object_fn)GetProcAddress(GetModuleHandleW(L"ntdll.dll"),
                                                "NtQueryObject");
    if (!query || query(h, 0 /* ObjectBasicInformation */, info, sizeof info, NULL) < 0)
        return 0;
    return info[1];                 /* GrantedAccess */
}

/* Setting a file's end or its allocation needs write access, on the Xbox as
 * on NT: the I/O manager answers STATUS_ACCESS_DENIED for a handle opened
 * without FILE_WRITE_DATA before the file system sees the call. XAPI's
 * SetEndOfFile on a save a title opened only to read (one did that for every
 * slot it loaded) used to reach the host call, fail with err=5 and print a
 * warning each time. Unknown access (the query failed) is treated as
 * writable, so the host call still decides. */
static int handle_may_write(HANDLE h)
{
    ULONG granted = handle_granted_access(h);
    return !granted || (granted & (FILE_WRITE_DATA | GENERIC_WRITE | GENERIC_ALL)) != 0;
}

/* The missing-file report's high/low split: a miss under a directory that
 * exists is a file the dump lacks; one under a directory that does not is
 * usually a title probing a loose-file layout it never shipped. Same answer
 * as the POSIX version below for the same tree. */
int xbox_host_parent_exists(const xbox_host_char *host_path)
{
    WCHAR dir[MAX_PATH];
    const WCHAR *cut;
    DWORD attrs;

    if (!host_path)
        return 0;
    cut = wcsrchr(host_path, L'\\');
    {
        const WCHAR *fwd = wcsrchr(host_path, L'/');
        if (fwd && (!cut || fwd > cut)) cut = fwd;
    }
    if (!cut || cut == host_path || (size_t)(cut - host_path) >= MAX_PATH)
        return 0;
    memcpy(dir, host_path, (size_t)(cut - host_path) * sizeof(WCHAR));
    dir[cut - host_path] = 0;
    attrs = GetFileAttributesW(dir);
    return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY);
}

/* Translate an Xbox OBJECT_ATTRIBUTES path to a Win32 wide path */
static BOOL translate_obj_path(PXBOX_OBJECT_ATTRIBUTES ObjectAttributes,
                               WCHAR* win_path, DWORD buf_size)
{
    const char* xbox_path = get_xbox_path(ObjectAttributes);
    if (!xbox_path)
        return FALSE;
    if (ObjectAttributes->RootDirectory && xbox_path[0] != '\\' &&
        !(xbox_path[0] && xbox_path[1] == ':')) {
        /* XDeleteSaveGame opens each child relative to its save directory. */
        DWORD used = GetFinalPathNameByHandleW(ObjectAttributes->RootDirectory,
            win_path, buf_size, FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
        if (!used || used >= buf_size || used + 1 >= buf_size) return FALSE;
        if (win_path[used - 1] != L'\\') win_path[used++] = L'\\';
        int count = MultiByteToWideChar(CP_ACP, 0, xbox_path, -1,
            win_path + used, (int)(buf_size - used));
        return count != 0;
    }
    return xbox_translate_path(xbox_path, win_path, buf_size);
}

NTSTATUS __stdcall xbox_NtCreateFile(
    PHANDLE FileHandle, ACCESS_MASK DesiredAccess,
    PXBOX_OBJECT_ATTRIBUTES ObjectAttributes, PXBOX_IO_STATUS_BLOCK IoStatusBlock,
    PLARGE_INTEGER AllocationSize, ULONG FileAttributes, ULONG ShareAccess,
    ULONG CreateDisposition, ULONG CreateOptions)
{
    WCHAR win_path[MAX_PATH];
    HANDLE h;
    DWORD flags_and_attrs = FILE_ATTRIBUTE_NORMAL;
    (void)AllocationSize;
    g_xbox_last_file_error = 0;

    if (!FileHandle || !ObjectAttributes)
        return STATUS_INVALID_PARAMETER;

    if (!translate_obj_path(ObjectAttributes, win_path, MAX_PATH)) {
        xbox_log(XBOX_LOG_ERROR, XBOX_LOG_FILE, "NtCreateFile: path translation failed");
        return STATUS_OBJECT_PATH_NOT_FOUND;
    }

    /* A partition device opened as a directory.
     *
     * The path layer maps \Device\Harddisk0\PartitionN to a PartitionN.img
     * backing file, but a title asking for free space opens the partition with
     * FILE_DIRECTORY_FILE | FILE_OPEN_FOR_FREE_SPACE_QUERY -- it wants the
     * volume, not the bytes. Opening a regular file as a directory fails, and
     * the title reads STATUS_OBJECT_PATH_NOT_FOUND as "no such volume".
     *
     * Half-Life 2's CRT probes partition0 this way during startup and treats
     * the failure as fatal. Redirecting to the directory that holds the image
     * gives a handle that is valid for exactly what the caller is going to do
     * with it, which is NtQueryVolumeInformationFile. */
    int cache_volume = 0;
    if ((CreateOptions & XBOX_FILE_DIRECTORY_FILE) &&
        GetFileAttributesW(win_path) != INVALID_FILE_ATTRIBUTES &&
        !(GetFileAttributesW(win_path) & FILE_ATTRIBUTE_DIRECTORY)) {
        WCHAR *slash = wcsrchr(win_path, L'\\');
        if (slash && slash != win_path) {
            /* Partition3-5.img: the utility drive, whose cluster size the
             * title chose (see xbox_utility_sectors_per_cluster). */
            char leaf[16];
            if (wcslen(slash + 1) < sizeof leaf &&
                WideCharToMultiByte(CP_ACP, 0, slash + 1, -1, leaf, sizeof leaf, NULL, NULL))
                cache_volume = xbox_is_cache_partition_image(leaf);
            *slash = 0;
            xbox_log(XBOX_LOG_INFO, XBOX_LOG_FILE,
                     "NtCreateFile: directory open of a device image, "
                     "using its containing directory instead");
        }
    }

    /* Application opt-in may broaden read sharing for read-only host files. */
    DWORD share = xbox_share_to_win32(ShareAccess);
    if (s_share_read_only && !(xbox_access_to_win32(DesiredAccess) & (GENERIC_WRITE | GENERIC_ALL | FILE_WRITE_DATA |
          FILE_APPEND_DATA | FILE_WRITE_ATTRIBUTES | DELETE)))
        share |= FILE_SHARE_READ;
    /* An existing directory opens without FILE_DIRECTORY_FILE too, but Win32
     * only allows that with backup semantics. */
    if (!(CreateOptions & (XBOX_FILE_DIRECTORY_FILE | XBOX_FILE_NON_DIRECTORY_FILE))) {
        DWORD existing = GetFileAttributesW(win_path);
        if (existing != INVALID_FILE_ATTRIBUTES && (existing & FILE_ATTRIBUTE_DIRECTORY))
            CreateOptions |= XBOX_FILE_DIRECTORY_FILE;
    }

    if (CreateOptions & XBOX_FILE_DIRECTORY_FILE) {
        if (CreateDisposition == XBOX_FILE_CREATE || CreateDisposition == XBOX_FILE_OPEN_IF)
            CreateDirectoryW(win_path, NULL);
        h = CreateFileW(win_path, xbox_access_to_win32(DesiredAccess),
            share, NULL, OPEN_EXISTING,
            FILE_FLAG_BACKUP_SEMANTICS, NULL);
        if (cache_volume && h != INVALID_HANDLE_VALUE)
            cache_vol_mark(h);
    } else {
        DWORD access = xbox_access_to_win32(DesiredAccess);
        /* Read-only opens go through the host cache even when the title asks
         * for no buffering: reads are synchronous here, and a title that holds
         * a lock across an async stream read otherwise waits out every disk
         * stall; read-ahead hides most of them. Writers keep no buffering. */
        if ((CreateOptions & XBOX_FILE_NO_INTERMEDIATE_BUFFERING)
            && (access & (GENERIC_WRITE | GENERIC_ALL | FILE_WRITE_DATA | FILE_APPEND_DATA)))
            flags_and_attrs |= FILE_FLAG_NO_BUFFERING;
        if (FileAttributes & XBOX_FILE_ATTRIBUTE_READONLY)
            flags_and_attrs |= FILE_ATTRIBUTE_READONLY;
        WIN32_FILE_ATTRIBUTE_DATA fad;
        /* An overwrite of an existing non-empty file is deferred (see
         * s_overwrite_pending). It needs write access to settle later. */
        int defer = disposition_overwrites(CreateDisposition)
                 && (access & (GENERIC_WRITE | GENERIC_ALL | FILE_WRITE_DATA))
                 && GetFileAttributesExW(win_path, GetFileExInfoStandard, &fad)
                 && !(fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
                 && (fad.nFileSizeHigh || fad.nFileSizeLow);
        h = INVALID_HANDLE_VALUE;
        if (defer) {
            h = CreateFileW(win_path, access, share,
                NULL, OPEN_EXISTING, flags_and_attrs, NULL);
            if (h != INVALID_HANDLE_VALUE)
                overwrite_take(h);          /* a stale mark; see below */
            if (h != INVALID_HANDLE_VALUE && !overwrite_mark(h))
                truncate_to_zero(h);        /* no slot to defer in */
            else if (h != INVALID_HANDLE_VALUE)
                XBOX_TRACE(XBOX_LOG_FILE, "NtCreateFile: overwrite of %S deferred", win_path);
        }
        if (h == INVALID_HANDLE_VALUE) {    /* not deferred, or it vanished */
            h = CreateFileW(win_path, access, share, NULL,
                xbox_disposition_to_win32(CreateDisposition), flags_and_attrs, NULL);
            /* A HANDLE value is reused once closed, and a pending handle
             * closed by DuplicateHandle(DUPLICATE_CLOSE_SOURCE) never went
             * through xbox_NtClose, so its mark may still be in the table.
             * Clear it, or this unrelated file is truncated on first use. */
            if (h != INVALID_HANDLE_VALUE)
                overwrite_take(h);
        }
    }

    if (h == INVALID_HANDLE_VALUE) {
        DWORD err = GetLastError();
        NTSTATUS status;
        file_diag_failure(win_path, err);
        const char *result = (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND)
            ? "NOT_FOUND" : "FAILED";
        fprintf(stderr, "[NtCreateFile] %s path=%ls err=%lu access=0x%08X share=0x%X disposition=%u options=0x%X\n",
                result, win_path, (unsigned long)err, (unsigned)DesiredAccess,
                (unsigned)ShareAccess, (unsigned)CreateDisposition,
                (unsigned)CreateOptions);
        /* Kept for the caller's trace. An NTSTATUS says "it did not open";
         * only the Win32 error distinguishes a title probing for a file that
         * is genuinely absent from one it cannot open because this runtime
         * already holds it open with a share mode the second open forbids --
         * and those need opposite responses. */
        g_xbox_last_file_error = (uint32_t)err;
        /* A warning, not a compiled-out trace: a failed open is how a title
         * silently decides a volume or asset is missing, and in a Release
         * build that decision was invisible. */
        xbox_log(XBOX_LOG_WARN, XBOX_LOG_FILE,
                 "NtCreateFile %s: %S (err=%u)", result, win_path, err);
        switch (err) {
            case ERROR_FILE_NOT_FOUND: status = STATUS_OBJECT_NAME_NOT_FOUND; break;
            case ERROR_PATH_NOT_FOUND: status = STATUS_OBJECT_PATH_NOT_FOUND; break;
            case ERROR_ACCESS_DENIED:  status = STATUS_ACCESS_DENIED; break;
            case ERROR_ALREADY_EXISTS: status = STATUS_OBJECT_NAME_COLLISION; break;
            /* A short-lived host file lock is not a missing asset or a
             * generic I/O failure. Preserve it through the guest's error
             * conversion without retrying or altering existing handles. */
            case ERROR_SHARING_VIOLATION: status = STATUS_SHARING_VIOLATION; break;
            case ERROR_TOO_MANY_OPEN_FILES: status = STATUS_TOO_MANY_OPENED_FILES; break;
            default:                   status = STATUS_UNSUCCESSFUL; break;
        }
        if (IoStatusBlock) {
            IoStatusBlock->Status = status;
            IoStatusBlock->Information = 0;
        }
        return status;
    }

    file_diag_open(h, win_path, DesiredAccess, ShareAccess,
                   CreateDisposition, CreateOptions);
    *FileHandle = h;
    if (IoStatusBlock) {
        IoStatusBlock->Status = STATUS_SUCCESS;
        IoStatusBlock->Information = (CreateDisposition == XBOX_FILE_CREATE) ? 2 : 1;
    }
    XBOX_TRACE(XBOX_LOG_FILE, "NtCreateFile: %S -> handle=%p", win_path, h);
    return STATUS_SUCCESS;
}

NTSTATUS __stdcall xbox_NtReadFile(
    HANDLE FileHandle, HANDLE Event, PIO_APC_ROUTINE ApcRoutine, PVOID ApcContext,
    PXBOX_IO_STATUS_BLOCK IoStatusBlock, PVOID Buffer, ULONG Length,
    PLARGE_INTEGER ByteOffset)
{
    DWORD bytes_read = 0;
    BOOL result;
    OVERLAPPED ov;
    DWORD error;
    int64_t hitch_started;
    (void)ApcRoutine; (void)ApcContext;

    if (!IoStatusBlock)
        return STATUS_INVALID_PARAMETER;

    overwrite_settle(FileHandle);
    hitch_started = file_hitch_begin();

    if (ByteOffset && ByteOffset->QuadPart >= 0) {
        memset(&ov, 0, sizeof(ov));
        ov.Offset = ByteOffset->LowPart;
        ov.OffsetHigh = ByteOffset->HighPart;
        result = ReadFile(FileHandle, Buffer, Length, &bytes_read, &ov);
    } else {
        result = ReadFile(FileHandle, Buffer, Length, &bytes_read, NULL);
    }
    error = GetLastError();
    file_hitch_end(hitch_started, FileHandle, Length, ByteOffset, bytes_read,
                   result, error);

    if (result || error == ERROR_HANDLE_EOF) {
        IoStatusBlock->Information = bytes_read;
        if (bytes_read == 0 && Length > 0) {
            IoStatusBlock->Status = STATUS_END_OF_FILE;
            return STATUS_END_OF_FILE;
        }
        IoStatusBlock->Status = STATUS_SUCCESS;
        if (Event) SetEvent(Event);
        return STATUS_SUCCESS;
    }

    {
        fprintf(stderr, "[NtReadFile] FAILED handle=%p len=%u err=%lu\n",
                FileHandle, Length, (unsigned long)error);
        XBOX_TRACE(XBOX_LOG_FILE, "NtReadFile(handle=%p, len=%u) failed err=%u",
                   FileHandle, Length, error);
    }
    IoStatusBlock->Status = STATUS_UNSUCCESSFUL;
    IoStatusBlock->Information = 0;
    return STATUS_UNSUCCESSFUL;
}

NTSTATUS __stdcall xbox_NtWriteFile(
    HANDLE FileHandle, HANDLE Event, PIO_APC_ROUTINE ApcRoutine, PVOID ApcContext,
    PXBOX_IO_STATUS_BLOCK IoStatusBlock, PVOID Buffer, ULONG Length,
    PLARGE_INTEGER ByteOffset)
{
    DWORD bytes_written = 0;
    BOOL result;
    OVERLAPPED ov;
    (void)ApcRoutine; (void)ApcContext;

    if (!IoStatusBlock)
        return STATUS_INVALID_PARAMETER;

    overwrite_settle(FileHandle);
    if (ByteOffset && ByteOffset->QuadPart >= 0) {
        memset(&ov, 0, sizeof(ov));
        ov.Offset = ByteOffset->LowPart;
        ov.OffsetHigh = ByteOffset->HighPart;
        result = WriteFile(FileHandle, Buffer, Length, &bytes_written, &ov);
    } else {
        result = WriteFile(FileHandle, Buffer, Length, &bytes_written, NULL);
    }

    if (result) {
        IoStatusBlock->Status = STATUS_SUCCESS;
        IoStatusBlock->Information = bytes_written;
        if (Event) SetEvent(Event);
        return STATUS_SUCCESS;
    }

    XBOX_TRACE(XBOX_LOG_FILE, "NtWriteFile(handle=%p, len=%u) failed err=%u",
               FileHandle, Length, GetLastError());
    IoStatusBlock->Status = STATUS_UNSUCCESSFUL;
    IoStatusBlock->Information = 0;
    return STATUS_UNSUCCESSFUL;
}


NTSTATUS __stdcall xbox_NtClose(HANDLE Handle)
{
    XBOX_TRACE(XBOX_LOG_FILE, "NtClose(handle=%p)", Handle);
    if (xbox_CloseObjectHandle(Handle))
        return STATUS_SUCCESS;  /* object handle: a link or directory, nothing to close */
    if (Handle && Handle != INVALID_HANDLE_VALUE) {
        overwrite_settle(Handle);
        cache_vol_take(Handle, 1);
        xbox_dir_context_close(Handle);
        return STATUS_SUCCESS;
    }
    return STATUS_INVALID_HANDLE;
}

NTSTATUS __stdcall xbox_NtDeleteFile(PXBOX_OBJECT_ATTRIBUTES ObjectAttributes)
{
    WCHAR win_path[MAX_PATH];
    if (!translate_obj_path(ObjectAttributes, win_path, MAX_PATH))
        return STATUS_OBJECT_PATH_NOT_FOUND;
    /* Deletes are rare, and the ones that matter remove saves: always in the
     * log (XBOX_TRACE is compiled out of release builds). */
    xbox_log(XBOX_LOG_INFO, XBOX_LOG_FILE, "delete %S", win_path);
    if (DeleteFileW(win_path))    return STATUS_SUCCESS;
    if (RemoveDirectoryW(win_path)) return STATUS_SUCCESS;
    return STATUS_OBJECT_NAME_NOT_FOUND;
}

NTSTATUS __stdcall xbox_NtQueryInformationFile(
    HANDLE FileHandle, PXBOX_IO_STATUS_BLOCK IoStatusBlock,
    PVOID FileInformation, ULONG Length, XBOX_FILE_INFORMATION_CLASS FileInformationClass)
{
    (void)Length;
    if (!IoStatusBlock || !FileInformation)
        return STATUS_INVALID_PARAMETER;

    /* Not for a position query: XAPI SetEndOfFile makes one before it
     * sets the end of file, and a pending overwrite must survive it. */
    if (FileInformationClass != XboxFilePositionInformation)
        overwrite_settle(FileHandle);

    switch (FileInformationClass) {
        case XboxFileBasicInformation: {
            PXBOX_FILE_BASIC_INFORMATION info = (PXBOX_FILE_BASIC_INFORMATION)FileInformation;
            BY_HANDLE_FILE_INFORMATION fi;
            if (!GetFileInformationByHandle(FileHandle, &fi))
                return STATUS_UNSUCCESSFUL;
            info->CreationTime.LowPart    = fi.ftCreationTime.dwLowDateTime;
            info->CreationTime.HighPart   = fi.ftCreationTime.dwHighDateTime;
            info->LastAccessTime.LowPart  = fi.ftLastAccessTime.dwLowDateTime;
            info->LastAccessTime.HighPart = fi.ftLastAccessTime.dwHighDateTime;
            info->LastWriteTime.LowPart   = fi.ftLastWriteTime.dwLowDateTime;
            info->LastWriteTime.HighPart  = fi.ftLastWriteTime.dwHighDateTime;
            info->ChangeTime = info->LastWriteTime;
            info->FileAttributes = fi.dwFileAttributes;
            IoStatusBlock->Status = STATUS_SUCCESS;
            IoStatusBlock->Information = sizeof(XBOX_FILE_BASIC_INFORMATION);
            return STATUS_SUCCESS;
        }
        case XboxFileStandardInformation: {
            PXBOX_FILE_STANDARD_INFORMATION info = (PXBOX_FILE_STANDARD_INFORMATION)FileInformation;
            BY_HANDLE_FILE_INFORMATION fi;
            if (!GetFileInformationByHandle(FileHandle, &fi))
                return STATUS_UNSUCCESSFUL;
            info->AllocationSize.QuadPart = ((LONGLONG)fi.nFileSizeHigh << 32) | fi.nFileSizeLow;
            info->AllocationSize.QuadPart = (info->AllocationSize.QuadPart + 4095) & ~4095LL;
            info->EndOfFile.QuadPart = ((LONGLONG)fi.nFileSizeHigh << 32) | fi.nFileSizeLow;
            info->NumberOfLinks = fi.nNumberOfLinks;
            info->DeletePending = FALSE;
            info->Directory = (fi.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ? TRUE : FALSE;
            IoStatusBlock->Status = STATUS_SUCCESS;
            IoStatusBlock->Information = sizeof(XBOX_FILE_STANDARD_INFORMATION);
            return STATUS_SUCCESS;
        }
        case XboxFilePositionInformation: {
            PXBOX_FILE_POSITION_INFORMATION info = (PXBOX_FILE_POSITION_INFORMATION)FileInformation;
            LARGE_INTEGER pos, zero;
            zero.QuadPart = 0;
            if (!SetFilePointerEx(FileHandle, zero, &pos, FILE_CURRENT))
                return STATUS_UNSUCCESSFUL;
            info->CurrentByteOffset = pos;
            IoStatusBlock->Status = STATUS_SUCCESS;
            IoStatusBlock->Information = sizeof(XBOX_FILE_POSITION_INFORMATION);
            return STATUS_SUCCESS;
        }
        case XboxFileNetworkOpenInformation: {
            PXBOX_FILE_NETWORK_OPEN_INFORMATION info = (PXBOX_FILE_NETWORK_OPEN_INFORMATION)FileInformation;
            BY_HANDLE_FILE_INFORMATION fi;
            if (!GetFileInformationByHandle(FileHandle, &fi))
                return STATUS_UNSUCCESSFUL;
            info->CreationTime.LowPart    = fi.ftCreationTime.dwLowDateTime;
            info->CreationTime.HighPart   = fi.ftCreationTime.dwHighDateTime;
            info->LastAccessTime.LowPart  = fi.ftLastAccessTime.dwLowDateTime;
            info->LastAccessTime.HighPart = fi.ftLastAccessTime.dwHighDateTime;
            info->LastWriteTime.LowPart   = fi.ftLastWriteTime.dwLowDateTime;
            info->LastWriteTime.HighPart  = fi.ftLastWriteTime.dwHighDateTime;
            info->ChangeTime = info->LastWriteTime;
            info->EndOfFile.QuadPart = ((LONGLONG)fi.nFileSizeHigh << 32) | fi.nFileSizeLow;
            info->AllocationSize.QuadPart = (info->EndOfFile.QuadPart + 4095) & ~4095LL;
            info->FileAttributes = fi.dwFileAttributes;
            IoStatusBlock->Status = STATUS_SUCCESS;
            IoStatusBlock->Information = sizeof(XBOX_FILE_NETWORK_OPEN_INFORMATION);
            return STATUS_SUCCESS;
        }
        default:
            xbox_log(XBOX_LOG_WARN, XBOX_LOG_FILE,
                "NtQueryInformationFile: unhandled class %d", FileInformationClass);
            return STATUS_NOT_IMPLEMENTED;
    }
}

NTSTATUS __stdcall xbox_NtSetInformationFile(
    HANDLE FileHandle, PXBOX_IO_STATUS_BLOCK IoStatusBlock,
    PVOID FileInformation, ULONG Length, XBOX_FILE_INFORMATION_CLASS FileInformationClass)
{
    (void)Length;
    if (!IoStatusBlock || !FileInformation)
        return STATUS_INVALID_PARAMETER;

    switch (FileInformationClass) {
        case XboxFilePositionInformation: {
            PXBOX_FILE_POSITION_INFORMATION info = (PXBOX_FILE_POSITION_INFORMATION)FileInformation;
            if (!SetFilePointerEx(FileHandle, info->CurrentByteOffset, NULL, FILE_BEGIN)) {
                xbox_log(XBOX_LOG_WARN, XBOX_LOG_FILE,
                    "SetFilePosition failed: offset=%lld err=%u",
                    (long long)info->CurrentByteOffset.QuadPart, GetLastError());
                return STATUS_UNSUCCESSFUL;
            }
            IoStatusBlock->Status = STATUS_SUCCESS;
            return STATUS_SUCCESS;
        }
        case XboxFileEndOfFileInformation: {
            PXBOX_FILE_END_OF_FILE_INFORMATION info = (PXBOX_FILE_END_OF_FILE_INFORMATION)FileInformation;
            LARGE_INTEGER cur, zero = {0};
            if (!handle_may_write(FileHandle)) {
                XBOX_TRACE(XBOX_LOG_FILE, "SetEndOfFile on a read-only handle: access denied");
                IoStatusBlock->Status = STATUS_ACCESS_DENIED;
                return STATUS_ACCESS_DENIED;
            }
            /* A pending overwrite ends here: SetEndOfFile to the new size
             * keeps the old bytes below it (see s_overwrite_pending). */
            overwrite_take(FileHandle);
            SetFilePointerEx(FileHandle, zero, &cur, FILE_CURRENT);
            SetFilePointerEx(FileHandle, info->EndOfFile, NULL, FILE_BEGIN);
            if (!SetEndOfFile(FileHandle)) {
                DWORD err = GetLastError();
                WCHAR p[MAX_PATH];
                if (!GetFinalPathNameByHandleW(FileHandle, p, MAX_PATH, 0))
                    wcscpy_s(p, MAX_PATH, L"?");
                xbox_log(XBOX_LOG_WARN, XBOX_LOG_FILE,
                    "SetEndOfFile failed: size=%lld err=%u access=0x%08X %S",
                    (long long)info->EndOfFile.QuadPart, err,
                    (unsigned)handle_granted_access(FileHandle), p);
                SetFilePointerEx(FileHandle, cur, NULL, FILE_BEGIN);
                return err == ERROR_ACCESS_DENIED ? STATUS_ACCESS_DENIED
                                                  : STATUS_UNSUCCESSFUL;
            }
            if (cur.QuadPart <= info->EndOfFile.QuadPart)
                SetFilePointerEx(FileHandle, cur, NULL, FILE_BEGIN);
            IoStatusBlock->Status = STATUS_SUCCESS;
            return STATUS_SUCCESS;
        }
        case XboxFileAllocationInformation: {
            /* Reserve space for a file. Halo's save path calls this before
             * writing, and an unimplemented class here returned
             * STATUS_NOT_IMPLEMENTED, which the title turned into DOS error
             * 317 and reported as "couldn't open or create saved game file".
             *
             * Same payload shape as EndOfFile: one LARGE_INTEGER. Windows
             * FileAllocationInfo is the direct equivalent; if the filesystem
             * declines it, fall back to setting the size, since the caller
             * only needs the space to exist. */
            PXBOX_FILE_END_OF_FILE_INFORMATION info =
                (PXBOX_FILE_END_OF_FILE_INFORMATION)FileInformation;
            FILE_ALLOCATION_INFO fai;
            if (!handle_may_write(FileHandle)) {
                IoStatusBlock->Status = STATUS_ACCESS_DENIED;
                return STATUS_ACCESS_DENIED;
            }
            overwrite_settle(FileHandle);
            fai.AllocationSize = info->EndOfFile;
            if (!SetFileInformationByHandle(FileHandle, FileAllocationInfo,
                                            &fai, sizeof(fai))) {
                LARGE_INTEGER cur, zero = {0};
                SetFilePointerEx(FileHandle, zero, &cur, FILE_CURRENT);
                SetFilePointerEx(FileHandle, info->EndOfFile, NULL, FILE_BEGIN);
                SetEndOfFile(FileHandle);
                SetFilePointerEx(FileHandle, cur, NULL, FILE_BEGIN);
            }
            IoStatusBlock->Status = STATUS_SUCCESS;
            return STATUS_SUCCESS;
        }
        case XboxFileDispositionInformation: {
            PXBOX_FILE_DISPOSITION_INFORMATION info = (PXBOX_FILE_DISPOSITION_INFORMATION)FileInformation;
            FILE_DISPOSITION_INFO fdi;
            fdi.DeleteFile = info->DeleteFile;
            if (info->DeleteFile) {
                WCHAR p[MAX_PATH];
                if (!GetFinalPathNameByHandleW(FileHandle, p, MAX_PATH, 0))
                    wcscpy_s(p, MAX_PATH, L"(handle)");
                xbox_log(XBOX_LOG_INFO, XBOX_LOG_FILE, "delete %S", p);
            }
            if (!SetFileInformationByHandle(FileHandle, FileDispositionInfo, &fdi, sizeof(fdi)))
                xbox_log(XBOX_LOG_WARN, XBOX_LOG_FILE,
                         "SetFileDispositionInfo failed: err=%u", GetLastError());
            IoStatusBlock->Status = STATUS_SUCCESS;
            return STATUS_SUCCESS;
        }
        case XboxFileBasicInformation: {
            PXBOX_FILE_BASIC_INFORMATION info = (PXBOX_FILE_BASIC_INFORMATION)FileInformation;
            FILETIME ct, at, wt;
            ct.dwLowDateTime = info->CreationTime.LowPart;
            ct.dwHighDateTime = info->CreationTime.HighPart;
            at.dwLowDateTime = info->LastAccessTime.LowPart;
            at.dwHighDateTime = info->LastAccessTime.HighPart;
            wt.dwLowDateTime = info->LastWriteTime.LowPart;
            wt.dwHighDateTime = info->LastWriteTime.HighPart;
            SetFileTime(FileHandle, &ct, &at, &wt);
            IoStatusBlock->Status = STATUS_SUCCESS;
            return STATUS_SUCCESS;
        }
        default:
            /* stderr, not xbox_log: WARN is filtered out by default, and an
             * unimplemented info class is exactly the kind of silent gap that
             * surfaces far away. Halo's save path hits one, gets
             * STATUS_NOT_IMPLEMENTED, converts it to DOS error 317 and asserts
             * "couldn't open or create saved game file". */
            fprintf(stderr, "  [FILE] NtSetInformationFile: unhandled class %d\n",
                    (int)FileInformationClass);
            fflush(stderr);
            return STATUS_NOT_IMPLEMENTED;
    }
}

NTSTATUS __stdcall xbox_NtQueryVolumeInformationFile(
    HANDLE FileHandle, PXBOX_IO_STATUS_BLOCK IoStatusBlock,
    PVOID FsInformation, ULONG Length, XBOX_FS_INFORMATION_CLASS FsInformationClass)
{
    if (!IoStatusBlock || !FsInformation)
        return STATUS_INVALID_PARAMETER;

    switch (FsInformationClass) {
        case XboxFileFsSizeInformation: {
            if (Length < sizeof(XBOX_FILE_FS_SIZE_INFORMATION)) {
                IoStatusBlock->Status = STATUS_INFO_LENGTH_MISMATCH;
                IoStatusBlock->Information = 0;
                return STATUS_INFO_LENGTH_MISMATCH;
            }
            PXBOX_FILE_FS_SIZE_INFORMATION info = (PXBOX_FILE_FS_SIZE_INFORMATION)FsInformation;
            ULARGE_INTEGER free_bytes, total_bytes, total_free;
            ULONG spc = cache_vol_take(FileHandle, 0)
                      ? xbox_utility_sectors_per_cluster() : XBOX_SECTORS_PER_CLUSTER;
            if (GetDiskFreeSpaceExW(NULL, &free_bytes, &total_bytes, &total_free)) {
                info->BytesPerSector = XBOX_BYTES_PER_SECTOR;
                info->SectorsPerAllocationUnit = spc;
                ULONGLONG cs = (ULONGLONG)info->BytesPerSector * info->SectorsPerAllocationUnit;
                info->TotalAllocationUnits.QuadPart = total_bytes.QuadPart / cs;
                info->AvailableAllocationUnits.QuadPart = free_bytes.QuadPart / cs;
            } else {
                info->BytesPerSector = XBOX_BYTES_PER_SECTOR;
                info->SectorsPerAllocationUnit = spc;
                info->TotalAllocationUnits.QuadPart = 1048576;
                info->AvailableAllocationUnits.QuadPart = 524288;
            }
            IoStatusBlock->Status = STATUS_SUCCESS;
            IoStatusBlock->Information = sizeof(XBOX_FILE_FS_SIZE_INFORMATION);
            return STATUS_SUCCESS;
        }
        default:
            xbox_log(XBOX_LOG_WARN, XBOX_LOG_FILE,
                "NtQueryVolumeInformationFile: unhandled class %d", FsInformationClass);
            return STATUS_NOT_IMPLEMENTED;
    }
}

NTSTATUS __stdcall xbox_NtFlushBuffersFile(HANDLE FileHandle, PXBOX_IO_STATUS_BLOCK IoStatusBlock)
{
    FlushFileBuffers(FileHandle);
    if (IoStatusBlock) {
        IoStatusBlock->Status = STATUS_SUCCESS;
        IoStatusBlock->Information = 0;
    }
    return STATUS_SUCCESS;
}

NTSTATUS __stdcall xbox_NtQueryFullAttributesFile(
    PXBOX_OBJECT_ATTRIBUTES ObjectAttributes,
    PXBOX_FILE_NETWORK_OPEN_INFORMATION FileInformation)
{
    WCHAR win_path[MAX_PATH];
    WIN32_FILE_ATTRIBUTE_DATA fad;

    if (!FileInformation)
        return STATUS_INVALID_PARAMETER;
    if (!translate_obj_path(ObjectAttributes, win_path, MAX_PATH))
        return STATUS_OBJECT_PATH_NOT_FOUND;

    if (!GetFileAttributesExW(win_path, GetFileExInfoStandard, &fad)) {
        DWORD err = GetLastError();
        if (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND)
            return STATUS_OBJECT_NAME_NOT_FOUND;
        return STATUS_UNSUCCESSFUL;
    }

    FileInformation->CreationTime.LowPart    = fad.ftCreationTime.dwLowDateTime;
    FileInformation->CreationTime.HighPart   = fad.ftCreationTime.dwHighDateTime;
    FileInformation->LastAccessTime.LowPart  = fad.ftLastAccessTime.dwLowDateTime;
    FileInformation->LastAccessTime.HighPart = fad.ftLastAccessTime.dwHighDateTime;
    FileInformation->LastWriteTime.LowPart   = fad.ftLastWriteTime.dwLowDateTime;
    FileInformation->LastWriteTime.HighPart  = fad.ftLastWriteTime.dwHighDateTime;
    FileInformation->ChangeTime = FileInformation->LastWriteTime;
    FileInformation->EndOfFile.QuadPart = ((LONGLONG)fad.nFileSizeHigh << 32) | fad.nFileSizeLow;
    FileInformation->AllocationSize.QuadPart = (FileInformation->EndOfFile.QuadPart + 4095) & ~4095LL;
    FileInformation->FileAttributes = fad.dwFileAttributes;
    return STATUS_SUCCESS;
}

#define MAX_DIR_CONTEXTS 64
typedef struct {
    HANDLE file_handle;
    HANDLE find_handle;
    BOOL   first_done;
    BOOL   initial_query;
    BOOL   pending;
    BOOL   exhausted;
    WCHAR  pattern[MAX_PATH];
    WIN32_FIND_DATAW find_data;
} DIR_CONTEXT;

static DIR_CONTEXT s_dir_contexts[MAX_DIR_CONTEXTS];
static CRITICAL_SECTION s_dir_cs;

static DIR_CONTEXT* find_or_create_dir_context(HANDLE FileHandle, BOOL create)
{
    ensure_dir_cs(&s_dir_cs);
    EnterCriticalSection(&s_dir_cs);
    for (int i = 0; i < MAX_DIR_CONTEXTS; i++) {
        if (s_dir_contexts[i].file_handle == FileHandle) {
            return &s_dir_contexts[i];
        }
    }
    if (!create) { LeaveCriticalSection(&s_dir_cs); return NULL; }
    for (int i = 0; i < MAX_DIR_CONTEXTS; i++) {
        if (s_dir_contexts[i].file_handle == NULL) {
            s_dir_contexts[i].file_handle = FileHandle;
            s_dir_contexts[i].first_done = FALSE;
            s_dir_contexts[i].initial_query = TRUE;
            s_dir_contexts[i].pending = FALSE;
            s_dir_contexts[i].exhausted = FALSE;
            return &s_dir_contexts[i];
        }
    }
    LeaveCriticalSection(&s_dir_cs);
    return NULL;
}

/* A closed directory handle takes its enumeration with it. Host handle values
 * are reused, and a search abandoned part-way (a title that stops at the first
 * match) otherwise carried on under the next directory opened at the same
 * value: its first answer was the old search's next entry. */
static void xbox_dir_context_close(HANDLE FileHandle)
{
    ensure_dir_cs(&s_dir_cs);
    EnterCriticalSection(&s_dir_cs);
    for (int i = 0; i < MAX_DIR_CONTEXTS; i++) {
        if (s_dir_contexts[i].file_handle == FileHandle) {
            if (s_dir_contexts[i].find_handle &&
                s_dir_contexts[i].find_handle != INVALID_HANDLE_VALUE)
                FindClose(s_dir_contexts[i].find_handle);
            s_dir_contexts[i].find_handle = NULL;
            s_dir_contexts[i].file_handle = NULL;
            s_dir_contexts[i].first_done = FALSE;
            s_dir_contexts[i].initial_query = FALSE;
            s_dir_contexts[i].pending = FALSE;
            s_dir_contexts[i].exhausted = FALSE;
        }
    }
    file_diag_close_native(FileHandle);
    LeaveCriticalSection(&s_dir_cs);
}

NTSTATUS __stdcall xbox_NtQueryDirectoryFile(
    HANDLE FileHandle, HANDLE Event, PIO_APC_ROUTINE ApcRoutine, PVOID ApcContext,
    PXBOX_IO_STATUS_BLOCK IoStatusBlock, PVOID FileInformation, ULONG Length,
    XBOX_FILE_INFORMATION_CLASS FileInformationClass,
    PXBOX_ANSI_STRING FileName, BOOLEAN RestartScan)
{
    DIR_CONTEXT* ctx;
    PXBOX_FILE_DIRECTORY_INFORMATION entry;
    (void)Event; (void)ApcRoutine; (void)ApcContext;

    if (!IoStatusBlock || !FileInformation)
        return STATUS_INVALID_PARAMETER;
    IoStatusBlock->Information = 0;
    if (FileInformationClass != XboxFileDirectoryInformation) {
        IoStatusBlock->Status = STATUS_INVALID_INFO_CLASS;
        return STATUS_INVALID_INFO_CLASS;
    }

    ULONG header_size = (ULONG)offsetof(XBOX_FILE_DIRECTORY_INFORMATION, FileName);
    if (Length < sizeof(XBOX_FILE_DIRECTORY_INFORMATION)) {
        IoStatusBlock->Status = STATUS_INFO_LENGTH_MISMATCH;
        return STATUS_INFO_LENGTH_MISMATCH;
    }

    ctx = find_or_create_dir_context(FileHandle, TRUE);
    if (!ctx) {
        IoStatusBlock->Status = STATUS_INSUFFICIENT_RESOURCES;
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    if (ctx->exhausted && !RestartScan) {
        IoStatusBlock->Status = STATUS_NO_MORE_FILES;
        LeaveCriticalSection(&s_dir_cs);
        return STATUS_NO_MORE_FILES;
    }

    if (RestartScan || !ctx->first_done) {
        if (!ctx->first_done) {
            if (FileName && FileName->Buffer && FileName->Length > 0) {
                if (FileName->Length >= MAX_PATH) {
                    IoStatusBlock->Status = STATUS_INVALID_PARAMETER;
                    LeaveCriticalSection(&s_dir_cs);
                    return STATUS_INVALID_PARAMETER;
                }
                int pattern_chars = MultiByteToWideChar(CP_ACP, 0, FileName->Buffer,
                    FileName->Length, ctx->pattern, MAX_PATH - 1);
                if (pattern_chars <= 0 || pattern_chars >= MAX_PATH) {
                    IoStatusBlock->Status = STATUS_INVALID_PARAMETER;
                    LeaveCriticalSection(&s_dir_cs);
                    return STATUS_INVALID_PARAMETER;
                }
                ctx->pattern[pattern_chars] = L'\0';
            } else {
                ctx->pattern[0] = L'\0';
            }
        }
        if (ctx->find_handle && ctx->find_handle != INVALID_HANDLE_VALUE) {
            FindClose(ctx->find_handle);
            ctx->find_handle = NULL;
        }
        WCHAR search_path[MAX_PATH];
        WCHAR dir_path[MAX_PATH];
        DWORD path_len = GetFinalPathNameByHandleW(FileHandle, dir_path, MAX_PATH,
                                                   FILE_NAME_NORMALIZED);
        if (path_len == 0 || path_len >= MAX_PATH) {
            IoStatusBlock->Status = STATUS_UNSUCCESSFUL;
            LeaveCriticalSection(&s_dir_cs);
            return STATUS_UNSUCCESSFUL;
        }
        WCHAR* clean_path = dir_path;
        if (wcsncmp(clean_path, L"\\\\?\\", 4) == 0)
            clean_path += 4;
        if (ctx->pattern[0]) {
            swprintf_s(search_path, MAX_PATH, L"%s\\%s", clean_path, ctx->pattern);
        } else {
            swprintf_s(search_path, MAX_PATH, L"%s\\*", clean_path);
        }
        ctx->find_handle = FindFirstFileW(search_path, &ctx->find_data);
        ctx->first_done = TRUE;
        if (ctx->find_handle == INVALID_HANDLE_VALUE) {
            ctx->find_handle = NULL;
            ctx->first_done = TRUE;
            ctx->exhausted = TRUE;
            IoStatusBlock->Status = STATUS_NO_MORE_FILES;
            LeaveCriticalSection(&s_dir_cs);
            return STATUS_NO_MORE_FILES;
        }
        ctx->first_done = TRUE;
        ctx->initial_query = TRUE;
        ctx->pending = TRUE;
        ctx->exhausted = FALSE;
    } else if (!ctx->pending) {
        if (!FindNextFileW(ctx->find_handle, &ctx->find_data)) {
            FindClose(ctx->find_handle);
            ctx->find_handle = NULL;
            ctx->first_done = TRUE;
            ctx->exhausted = TRUE;
            IoStatusBlock->Status = STATUS_NO_MORE_FILES;
            LeaveCriticalSection(&s_dir_cs);
            return STATUS_NO_MORE_FILES;
        }
        ctx->pending = TRUE;
    }

    /* FATX enumeration never exposes the host's dot directories. */
    while (!wcscmp(ctx->find_data.cFileName, L".") ||
           !wcscmp(ctx->find_data.cFileName, L"..")) {
        if (!FindNextFileW(ctx->find_handle, &ctx->find_data)) {
            FindClose(ctx->find_handle);
            ctx->find_handle = NULL;
            ctx->first_done = TRUE;
            ctx->exhausted = TRUE;
            ctx->pending = FALSE;
            IoStatusBlock->Status = STATUS_NO_MORE_FILES;
            LeaveCriticalSection(&s_dir_cs);
            return STATUS_NO_MORE_FILES;
        }
        ctx->pending = TRUE;
    }

    char filename_ansi[MAX_PATH];
    int name_len = WideCharToMultiByte(CP_ACP, 0, ctx->find_data.cFileName, -1,
                                       filename_ansi, MAX_PATH, NULL, NULL);
    if (name_len <= 0) {
        IoStatusBlock->Status = STATUS_UNSUCCESSFUL;
        LeaveCriticalSection(&s_dir_cs);
        return STATUS_UNSUCCESSFUL;
    }
    name_len--;

    ULONG available_name = Length - header_size;
    ULONG copied_name = (ULONG)name_len < available_name ? (ULONG)name_len : available_name;
    if (copied_name < (ULONG)name_len && !ctx->initial_query) {
        IoStatusBlock->Status = STATUS_SUCCESS;
        IoStatusBlock->Information = 0;
        LeaveCriticalSection(&s_dir_cs);
        return STATUS_SUCCESS;
    }
    entry = (PXBOX_FILE_DIRECTORY_INFORMATION)FileInformation;
    memset(entry, 0, header_size);
    entry->NextEntryOffset = 0;
    entry->FileIndex = 0;
    entry->CreationTime.LowPart   = ctx->find_data.ftCreationTime.dwLowDateTime;
    entry->CreationTime.HighPart  = ctx->find_data.ftCreationTime.dwHighDateTime;
    entry->LastAccessTime.LowPart = ctx->find_data.ftLastAccessTime.dwLowDateTime;
    entry->LastAccessTime.HighPart = ctx->find_data.ftLastAccessTime.dwHighDateTime;
    entry->LastWriteTime.LowPart  = ctx->find_data.ftLastWriteTime.dwLowDateTime;
    entry->LastWriteTime.HighPart = ctx->find_data.ftLastWriteTime.dwHighDateTime;
    entry->ChangeTime = entry->LastWriteTime;
    entry->EndOfFile.QuadPart = ((LONGLONG)ctx->find_data.nFileSizeHigh << 32) | ctx->find_data.nFileSizeLow;
    entry->AllocationSize.QuadPart = (entry->EndOfFile.QuadPart + 4095) & ~4095LL;
    entry->FileAttributes = ctx->find_data.dwFileAttributes;
    entry->FileNameLength = name_len;
    if (copied_name)
        memcpy(entry->FileName, filename_ansi, copied_name);
    IoStatusBlock->Information = header_size + copied_name;
    if (copied_name < (ULONG)name_len) {
        ctx->initial_query = FALSE;
        IoStatusBlock->Status = STATUS_BUFFER_OVERFLOW;
        LeaveCriticalSection(&s_dir_cs);
        return STATUS_BUFFER_OVERFLOW;
    }
    ctx->pending = FALSE;
    ctx->initial_query = FALSE;
    IoStatusBlock->Status = STATUS_SUCCESS;
    LeaveCriticalSection(&s_dir_cs);
    return STATUS_SUCCESS;
}


/* Rename an open file. See the POSIX version for the cases; this one asks
 * the handle to do it (FileRenameInfo), which needs DELETE access, and falls
 * back to MoveFileExW on the path the handle names. Tested under Proton
 * only. */
NTSTATUS __stdcall xbox_RenameFileByHandle(
    HANDLE FileHandle, PXBOX_OBJECT_ATTRIBUTES NewName, BOOLEAN ReplaceIfExists)
{
    WCHAR src[MAX_PATH], dst[MAX_PATH];
    const char *name = get_xbox_path(NewName);
    DWORD n;

    if (!name || !*name)
        return STATUS_INVALID_PARAMETER;
    n = GetFinalPathNameByHandleW(FileHandle, src, MAX_PATH,
                                  FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    if (!n || n >= MAX_PATH)
        return STATUS_INVALID_HANDLE;

    if (!NewName->RootDirectory && !strchr(name, '\\') && !strchr(name, ':')) {
        WCHAR *slash = wcsrchr(src, L'\\');
        size_t dir = slash ? (size_t)(slash - src) + 1 : 0;
        memcpy(dst, src, dir * sizeof(WCHAR));
        if (!MultiByteToWideChar(CP_ACP, 0, name, -1, dst + dir,
                                 (int)(MAX_PATH - dir)))
            return STATUS_OBJECT_NAME_INVALID;
    } else if (!translate_obj_path(NewName, dst, MAX_PATH)) {
        return STATUS_OBJECT_PATH_NOT_FOUND;
    }

    {
        size_t len = wcslen(dst);
        size_t bytes = sizeof(FILE_RENAME_INFO) + len * sizeof(WCHAR);
        FILE_RENAME_INFO *fri = (FILE_RENAME_INFO *)calloc(1, bytes);
        BOOL ok = FALSE;
        if (fri) {
            fri->ReplaceIfExists = ReplaceIfExists ? TRUE : FALSE;
            fri->RootDirectory = NULL;
            fri->FileNameLength = (DWORD)(len * sizeof(WCHAR));
            memcpy(fri->FileName, dst, (len + 1) * sizeof(WCHAR));
            ok = SetFileInformationByHandle(FileHandle, FileRenameInfo, fri,
                                            (DWORD)bytes);
            free(fri);
        }
        if (!ok)
            ok = MoveFileExW(src, dst,
                             ReplaceIfExists ? MOVEFILE_REPLACE_EXISTING : 0);
        if (!ok) {
            DWORD e = GetLastError();
            return e == ERROR_ALREADY_EXISTS || e == ERROR_FILE_EXISTS
                 ? STATUS_OBJECT_NAME_COLLISION
                 : e == ERROR_ACCESS_DENIED ? STATUS_ACCESS_DENIED
                 : STATUS_UNSUCCESSFUL;
        }
    }
    fprintf(stderr, "  [FILE] rename %S -> %S\n", src, dst);
    fflush(stderr);
    return STATUS_SUCCESS;
}

/* ======================================================================== */
#else /* !_WIN32 */
/* ====================  POSIX backend  =================================== */
/* ======================================================================== */

/* Convert Xbox access mask + disposition to POSIX open() flags. */
static int posix_open_flags(ACCESS_MASK access, ULONG disposition)
{
    int wantWrite = (access & (XBOX_GENERIC_WRITE | XBOX_GENERIC_ALL |
                               XBOX_FILE_WRITE_DATA | XBOX_FILE_APPEND_DATA)) != 0;
    int rw = wantWrite ? O_RDWR : O_RDONLY;
    int extra;

    switch (disposition) {
        case XBOX_FILE_SUPERSEDE:    extra = O_CREAT | O_TRUNC; break;
        case XBOX_FILE_OPEN:         extra = 0;                 break;
        case XBOX_FILE_CREATE:       extra = O_CREAT | O_EXCL;  break;
        case XBOX_FILE_OPEN_IF:      extra = O_CREAT;           break;
        case XBOX_FILE_OVERWRITE:    extra = O_TRUNC;           break;
        case XBOX_FILE_OVERWRITE_IF: extra = O_CREAT | O_TRUNC; break;
        default:                     extra = 0;                 break;
    }
    /* O_TRUNC / O_CREAT imply write intent */
    if ((extra & (O_TRUNC | O_CREAT)) && rw == O_RDONLY)
        rw = O_RDWR;
    if (access & XBOX_FILE_APPEND_DATA)
        extra |= O_APPEND;
    return rw | extra;
}

/* FATX overwrite semantics.
 *
 * An overwrite open (FILE_SUPERSEDE, FILE_OVERWRITE, FILE_OVERWRITE_IF) of an
 * existing file sets its size to 0 on FATX, but FATX keeps no valid-data
 * length: growing the file again with SetEndOfFile, without writing, brings
 * back the bytes already on disk. A title can rely on this when it builds a
 * utility-drive texture cache:
 *
 *   CreateFile(x.tmp, CREATE_ALWAYS, NO_BUFFERING|OVERLAPPED)
 *   SetEndOfFile(size rounded up to 512); WriteFile(all of it); CloseHandle
 *   CreateFile(x.tmp, CREATE_ALWAYS)      <- the second overwrite
 *   SetEndOfFile(true size); CloseHandle; rename x.tmp -> x.dat
 *
 * The second open only trims the sector padding. With O_TRUNC the host
 * filesystem zero-fills on the regrow, so every cache file came out as zeros
 * of the right length, and the game later loaded zero textures from them.
 *
 * So an overwrite of an existing non-empty file is opened without O_TRUNC
 * and marked pending. If the first thing done with the handle is setting
 * the end of file, that is a plain ftruncate to the new size, which keeps
 * the old bytes below it as FATX does. Anything else (read, write, size
 * query, allocation, close) first truncates to 0, which is the normal
 * overwrite. The table is indexed by host fd. */
#define FATX_PENDING_MAX 4096
static volatile unsigned char s_overwrite_pending[FATX_PENDING_MAX];

static int disposition_overwrites(ULONG disposition)
{
    return disposition == XBOX_FILE_SUPERSEDE
        || disposition == XBOX_FILE_OVERWRITE
        || disposition == XBOX_FILE_OVERWRITE_IF;
}

/* Finish a pending overwrite: truncate to 0. */
static void overwrite_settle(int fd)
{
    if (fd >= 0 && fd < FATX_PENDING_MAX && s_overwrite_pending[fd]) {
        s_overwrite_pending[fd] = 0;
        if (ftruncate(fd, 0) != 0) { /* nothing more to do */ }
    }
}

/* Take the pending mark without truncating (end-of-file set). Returns 1 if
 * the handle was pending. */
static int overwrite_take(int fd)
{
    if (fd >= 0 && fd < FATX_PENDING_MAX && s_overwrite_pending[fd]) {
        s_overwrite_pending[fd] = 0;
        return 1;
    }
    return 0;
}

static void unix_to_filetime(time_t sec, long nsec, LARGE_INTEGER* out)
{
    /* 100-ns ticks since 1601-01-01 */
    ULONGLONG t = 116444736000000000ULL
                + (ULONGLONG)sec * 10000000ULL
                + (ULONGLONG)nsec / 100ULL;
    out->LowPart  = (DWORD)(t & 0xFFFFFFFFULL);
    out->HighPart = (LONG)(t >> 32);
}

static ULONG mode_to_xbox_attrs(mode_t m)
{
    ULONG a = 0;
    if (S_ISDIR(m))      a |= XBOX_FILE_ATTRIBUTE_DIRECTORY;
    if (!(m & S_IWUSR))  a |= XBOX_FILE_ATTRIBUTE_READONLY;
    if (a == 0)          a = XBOX_FILE_ATTRIBUTE_NORMAL;
    return a;
}

/* See the Win32 version: the same test, the same answer. */
int xbox_host_parent_exists(const xbox_host_char *host_path)
{
    char dir[MAX_PATH];
    const char *cut;
    struct stat st;

    if (!host_path)
        return 0;
    cut = strrchr(host_path, '/');
    if (!cut || cut == host_path || (size_t)(cut - host_path) >= sizeof dir)
        return 0;
    memcpy(dir, host_path, (size_t)(cut - host_path));
    dir[cut - host_path] = '\0';
    return stat(dir, &st) == 0 && S_ISDIR(st.st_mode);
}

static NTSTATUS errno_to_status(int e)
{
    switch (e) {
        case ENOENT:  return STATUS_OBJECT_NAME_NOT_FOUND;
        case ENOTDIR: return STATUS_OBJECT_PATH_NOT_FOUND;
        case EACCES:
        case EPERM:   return STATUS_ACCESS_DENIED;
        case EEXIST:  return STATUS_OBJECT_NAME_COLLISION;
        case ENOMEM:  return STATUS_NO_MEMORY;
        case EMFILE:
        case ENFILE:  return STATUS_TOO_MANY_OPENED_FILES;
        default:      return STATUS_UNSUCCESSFUL;
    }
}

/* Win32 error for a failed host open, as xbox_LastFileError reports it. */
static DWORD errno_to_win32(int e)
{
    switch (e) {
        case ENOENT:  return ERROR_FILE_NOT_FOUND;
        case ENOTDIR: return ERROR_PATH_NOT_FOUND;
        case EACCES:
        case EISDIR:
        case EPERM:   return ERROR_ACCESS_DENIED;
        case EEXIST:  return ERROR_ALREADY_EXISTS;
        default:      return ERROR_GEN_FAILURE;
    }
}

/* Xbox access mask to the Win32 bits the share rules read. Mirrors
 * xbox_access_to_win32 in the Win32 backend. */
static DWORD posix_access_to_win32(ACCESS_MASK Access)
{
    DWORD result = 0;
    if (Access & XBOX_GENERIC_READ)          result |= GENERIC_READ;
    if (Access & XBOX_GENERIC_WRITE)         result |= GENERIC_WRITE;
    if (Access & XBOX_GENERIC_ALL)           result |= GENERIC_ALL;
    if (Access & XBOX_FILE_READ_DATA)        result |= FILE_READ_DATA;
    if (Access & XBOX_FILE_WRITE_DATA)       result |= FILE_WRITE_DATA;
    if (Access & XBOX_FILE_APPEND_DATA)      result |= FILE_APPEND_DATA;
    if (Access & XBOX_FILE_READ_ATTRIBUTES)  result |= FILE_READ_ATTRIBUTES;
    if (Access & XBOX_FILE_WRITE_ATTRIBUTES) result |= FILE_WRITE_ATTRIBUTES;
    if (Access & XBOX_SYNCHRONIZE)           result |= SYNCHRONIZE;
    if (Access & XBOX_DELETE)                result |= DELETE;
    if (result == 0 || result == SYNCHRONIZE)
        result |= GENERIC_READ;
    return result;
}

/* Xbox share bits (FILE_SHARE_READ/WRITE/DELETE) are the Win32 values. */
static DWORD posix_share_to_win32(ULONG Share)
{
    return (DWORD)(Share & (FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE));
}

/* Host path for OBJECT_ATTRIBUTES. A relative name resolves under its
 * RootDirectory handle's host path, as the Win32 backend does with
 * GetFinalPathNameByHandle; everything else goes through the path table. */
static BOOL posix_translate_obj_path(PXBOX_OBJECT_ATTRIBUTES ObjectAttributes,
                                     char* host_path, DWORD buf_size)
{
    const char* xbox_path = get_xbox_path(ObjectAttributes);
    const char* root;
    size_t used;

    if (!xbox_path)
        return FALSE;
    if (!ObjectAttributes->RootDirectory || xbox_path[0] == '\\' ||
        (xbox_path[0] && xbox_path[1] == ':'))
        return xbox_translate_path(xbox_path, host_path, buf_size);

    root = w32_handle_path(ObjectAttributes->RootDirectory);
    if (!root)
        return FALSE;
    used = (size_t)snprintf(host_path, buf_size, "%s", root);
    if (used + 2 >= buf_size)
        return FALSE;
    if (xbox_path[0]) {
        host_path[used++] = '/';
        for (; *xbox_path && used + 1 < buf_size; xbox_path++)
            host_path[used++] = *xbox_path == '\\' ? '/' : *xbox_path;
    }
    host_path[used] = '\0';
    return *xbox_path == '\0';   /* FALSE if the name did not fit */
}

NTSTATUS __stdcall xbox_NtCreateFile(
    PHANDLE FileHandle, ACCESS_MASK DesiredAccess,
    PXBOX_OBJECT_ATTRIBUTES ObjectAttributes, PXBOX_IO_STATUS_BLOCK IoStatusBlock,
    PLARGE_INTEGER AllocationSize, ULONG FileAttributes, ULONG ShareAccess,
    ULONG CreateDisposition, ULONG CreateOptions)
{
    char host_path[MAX_PATH];
    DWORD win_access, share;
    int truncate = 0;
    (void)AllocationSize; (void)FileAttributes;
    g_xbox_last_file_error = 0;

    if (!FileHandle || !ObjectAttributes)
        return STATUS_INVALID_PARAMETER;

    if (!posix_translate_obj_path(ObjectAttributes, host_path, MAX_PATH)) {
        xbox_log(XBOX_LOG_ERROR, XBOX_LOG_FILE, "NtCreateFile: path translation failed");
        return STATUS_OBJECT_PATH_NOT_FOUND;
    }

    int fd;

    /* FILE_NON_DIRECTORY_FILE means "fail if this is a directory", and
     * nothing here enforced it. Win32 gets the refusal for free: CreateFileW
     * without FILE_FLAG_BACKUP_SEMANTICS cannot open one. POSIX open() opens a
     * directory read-only quite happily, so the caller got a handle it was
     * promised it would not, and found out later.
     *
     * STATUS_ACCESS_DENIED, not the STATUS_FILE_IS_A_DIRECTORY a real NT
     * kernel returns here: the Win32 backend reaches this through
     * CreateFileW failing with ERROR_ACCESS_DENIED, which maps to
     * STATUS_ACCESS_DENIED above. Matching the other backend matters more
     * than matching NT, because a title that switches on the status would
     * otherwise take a different branch per host. */
    if (CreateOptions & XBOX_FILE_NON_DIRECTORY_FILE) {
        struct stat st;
        if (stat(host_path, &st) == 0 && S_ISDIR(st.st_mode)) {
            XBOX_TRACE(XBOX_LOG_FILE,
                       "NtCreateFile: %s is a directory, refused for "
                       "FILE_NON_DIRECTORY_FILE", host_path);
            if (IoStatusBlock) {
                IoStatusBlock->Status = STATUS_ACCESS_DENIED;
                IoStatusBlock->Information = 0;
            }
            return STATUS_ACCESS_DENIED;
        }
    }

    int cache_volume = 0;
    struct stat st;
    /* A partition device opened as a directory (a free-space query) gets the
     * directory that holds its image, as in the Win32 backend. */
    if ((CreateOptions & XBOX_FILE_DIRECTORY_FILE) && stat(host_path, &st) == 0 &&
        !S_ISDIR(st.st_mode)) {
        char *slash = strrchr(host_path, '/');
        if (slash && slash != host_path) {
            cache_volume = xbox_is_cache_partition_image(slash + 1);
            *slash = 0;
        }
    }
    /* Preserve caller sharing unless the application opts into shared reads. */
    win_access = posix_access_to_win32(DesiredAccess);
    share = posix_share_to_win32(ShareAccess);
    if (s_share_read_only && !(win_access & (GENERIC_WRITE | GENERIC_ALL | FILE_WRITE_DATA |
          FILE_APPEND_DATA | FILE_WRITE_ATTRIBUTES | DELETE)))
        share |= FILE_SHARE_READ;

    if (CreateOptions & XBOX_FILE_DIRECTORY_FILE) {
        if (CreateDisposition == XBOX_FILE_CREATE || CreateDisposition == XBOX_FILE_OPEN_IF)
            mkdir(host_path, 0755);   /* EEXIST is fine */
        fd = open(host_path, O_RDONLY | O_DIRECTORY);
    } else {
        /* O_TRUNC is left to w32_open_handle_shared, so a refused open
         * cannot empty a file another open still holds. An overwrite of an
         * existing non-empty file is deferred instead (s_overwrite_pending). */
        int flags = posix_open_flags(DesiredAccess, CreateDisposition);
        int defer = disposition_overwrites(CreateDisposition)
                 && stat(host_path, &st) == 0 && S_ISREG(st.st_mode)
                 && st.st_size > 0;
        truncate = (flags & O_TRUNC) != 0 && !defer;
        fd = open(host_path, flags & ~O_TRUNC, 0644);
        /* open(2) reads a directory happily. FILE_NON_DIRECTORY_FILE must
         * still refuse one, as the Win32 backend does (access denied). */
        if (fd >= 0 && (CreateOptions & XBOX_FILE_NON_DIRECTORY_FILE) &&
            fstat(fd, &st) == 0 && S_ISDIR(st.st_mode)) {
            close(fd);
            fd = -1;
            errno = EISDIR;
        }
        if (fd >= 0 && fd < FATX_PENDING_MAX)
            s_overwrite_pending[fd] = (unsigned char)defer;
        else if (fd >= 0 && defer)
            truncate = 1;                   /* no slot to defer in: truncate now */
    }

    HANDLE handle = INVALID_HANDLE_VALUE;
    int e = 0;
    DWORD err = ERROR_SUCCESS;
    if (fd < 0) {
        e = errno;
        err = errno_to_win32(e);
        /* ENOENT covers a missing file and a missing directory alike. The
         * console and the Win32 backend (ERROR_PATH_NOT_FOUND) tell them
         * apart, and a title may branch on which, so POSIX does too. */
        if (e == ENOENT && !xbox_host_parent_exists(host_path))
            err = ERROR_PATH_NOT_FOUND;
    } else {
        handle = w32_open_handle_shared(fd, host_path, win_access, share, truncate);
        if (handle == INVALID_HANDLE_VALUE) {
            err = GetLastError();
            close(fd);
        }
    }
    if (handle == INVALID_HANDLE_VALUE) {
        NTSTATUS status = err == ERROR_SHARING_VIOLATION ? STATUS_SHARING_VIOLATION
                        : err == ERROR_PATH_NOT_FOUND ? STATUS_OBJECT_PATH_NOT_FOUND
                        : fd < 0 ? errno_to_status(e) : STATUS_UNSUCCESSFUL;
        const char *result = status == STATUS_SHARING_VIOLATION ? "SHARING_VIOLATION"
                           : e == ENOENT || e == ENOTDIR ? "NOT_FOUND" : "FAILED";
        /* Logged in release builds too: a failed open is how a title decides
         * a volume or asset is missing. The Win32 reason is kept for the
         * bridge, which turns a sharing conflict into the title's error. */
        fprintf(stderr, "[NtCreateFile] %s path=%s errno=%d err=%lu access=0x%08X disposition=%u options=0x%X\n",
                result, host_path, e, (unsigned long)err,
                (unsigned)DesiredAccess, (unsigned)CreateDisposition, (unsigned)CreateOptions);
        g_xbox_last_file_error = (uint32_t)err;
        if (IoStatusBlock) {
            IoStatusBlock->Status = status;
            IoStatusBlock->Information = 0;
        }
        return status;
    }

    *FileHandle = handle;
    if (cache_volume && *FileHandle && *FileHandle != INVALID_HANDLE_VALUE)
        cache_vol_mark(*FileHandle);
    if (IoStatusBlock) {
        IoStatusBlock->Status = STATUS_SUCCESS;
        IoStatusBlock->Information = (CreateDisposition == XBOX_FILE_CREATE) ? 2 : 1;
    }
    XBOX_TRACE(XBOX_LOG_FILE, "NtCreateFile: %s -> handle=%p", host_path, *FileHandle);
    return STATUS_SUCCESS;
}

NTSTATUS __stdcall xbox_NtReadFile(
    HANDLE FileHandle, HANDLE Event, PIO_APC_ROUTINE ApcRoutine, PVOID ApcContext,
    PXBOX_IO_STATUS_BLOCK IoStatusBlock, PVOID Buffer, ULONG Length,
    PLARGE_INTEGER ByteOffset)
{
    (void)ApcRoutine; (void)ApcContext;
    if (!IoStatusBlock)
        return STATUS_INVALID_PARAMETER;

    int fd = w32_handle_fd(FileHandle);
    if (fd < 0) {
        IoStatusBlock->Status = STATUS_INVALID_HANDLE;
        return STATUS_INVALID_HANDLE;
    }

    overwrite_settle(fd);
    if (ByteOffset && ByteOffset->QuadPart >= 0)
        lseek(fd, (off_t)ByteOffset->QuadPart, SEEK_SET);

    ssize_t n = read(fd, Buffer, Length);
    if (n < 0) {
        XBOX_TRACE(XBOX_LOG_FILE, "NtReadFile(handle=%p) errno=%d", FileHandle, errno);
        IoStatusBlock->Status = STATUS_UNSUCCESSFUL;
        IoStatusBlock->Information = 0;
        return STATUS_UNSUCCESSFUL;
    }

    IoStatusBlock->Information = (ULONG_PTR)n;
    if (n == 0 && Length > 0) {
        IoStatusBlock->Status = STATUS_END_OF_FILE;
        return STATUS_END_OF_FILE;
    }
    IoStatusBlock->Status = STATUS_SUCCESS;
    if (Event) SetEvent(Event);
    return STATUS_SUCCESS;
}

NTSTATUS __stdcall xbox_NtWriteFile(
    HANDLE FileHandle, HANDLE Event, PIO_APC_ROUTINE ApcRoutine, PVOID ApcContext,
    PXBOX_IO_STATUS_BLOCK IoStatusBlock, PVOID Buffer, ULONG Length,
    PLARGE_INTEGER ByteOffset)
{
    (void)ApcRoutine; (void)ApcContext;
    if (!IoStatusBlock)
        return STATUS_INVALID_PARAMETER;

    int fd = w32_handle_fd(FileHandle);
    if (fd < 0) {
        IoStatusBlock->Status = STATUS_INVALID_HANDLE;
        return STATUS_INVALID_HANDLE;
    }

    overwrite_settle(fd);
    if (ByteOffset && ByteOffset->QuadPart >= 0)
        lseek(fd, (off_t)ByteOffset->QuadPart, SEEK_SET);

    ssize_t n = write(fd, Buffer, Length);
    if (n < 0) {
        XBOX_TRACE(XBOX_LOG_FILE, "NtWriteFile(handle=%p) errno=%d", FileHandle, errno);
        IoStatusBlock->Status = STATUS_UNSUCCESSFUL;
        IoStatusBlock->Information = 0;
        return STATUS_UNSUCCESSFUL;
    }

    IoStatusBlock->Status = STATUS_SUCCESS;
    IoStatusBlock->Information = (ULONG_PTR)n;
    if (Event) SetEvent(Event);
    return STATUS_SUCCESS;
}

NTSTATUS __stdcall xbox_NtClose(HANDLE Handle)
{
    XBOX_TRACE(XBOX_LOG_FILE, "NtClose(handle=%p)", Handle);
    if (xbox_CloseObjectHandle(Handle))
        return STATUS_SUCCESS;  /* object handle: a link or directory, nothing to close */
    if (Handle && Handle != INVALID_HANDLE_VALUE) {
        overwrite_settle(w32_handle_fd(Handle));
        cache_vol_take(Handle, 1);
        xbox_dir_context_close(Handle);
        return STATUS_SUCCESS;
    }
    return STATUS_INVALID_HANDLE;
}

NTSTATUS __stdcall xbox_NtDeleteFile(PXBOX_OBJECT_ATTRIBUTES ObjectAttributes)
{
    char host_path[MAX_PATH];
    if (!posix_translate_obj_path(ObjectAttributes, host_path, MAX_PATH))
        return STATUS_OBJECT_PATH_NOT_FOUND;
    xbox_log(XBOX_LOG_INFO, XBOX_LOG_FILE, "delete %s", host_path);
    if (unlink(host_path) == 0) return STATUS_SUCCESS;
    if (rmdir(host_path)  == 0) return STATUS_SUCCESS;
    return STATUS_OBJECT_NAME_NOT_FOUND;
}

NTSTATUS __stdcall xbox_NtQueryInformationFile(
    HANDLE FileHandle, PXBOX_IO_STATUS_BLOCK IoStatusBlock,
    PVOID FileInformation, ULONG Length, XBOX_FILE_INFORMATION_CLASS FileInformationClass)
{
    (void)Length;
    if (!IoStatusBlock || !FileInformation)
        return STATUS_INVALID_PARAMETER;

    int fd = w32_handle_fd(FileHandle);
    if (fd < 0)
        return STATUS_INVALID_HANDLE;

    struct stat st;
    if (FileInformationClass != XboxFilePositionInformation) {
        /* Not for a position query: XAPI SetEndOfFile makes one before it
         * sets the end of file, and a pending overwrite must survive it. */
        overwrite_settle(fd);
        if (fstat(fd, &st) != 0)
            return STATUS_UNSUCCESSFUL;
    }

    switch (FileInformationClass) {
        case XboxFileBasicInformation: {
            PXBOX_FILE_BASIC_INFORMATION info = (PXBOX_FILE_BASIC_INFORMATION)FileInformation;
            unix_to_filetime(st.st_ctime, 0, &info->CreationTime);
            unix_to_filetime(st.st_atime, 0, &info->LastAccessTime);
            unix_to_filetime(st.st_mtime, 0, &info->LastWriteTime);
            info->ChangeTime = info->LastWriteTime;
            info->FileAttributes = mode_to_xbox_attrs(st.st_mode);
            IoStatusBlock->Status = STATUS_SUCCESS;
            IoStatusBlock->Information = sizeof(XBOX_FILE_BASIC_INFORMATION);
            return STATUS_SUCCESS;
        }
        case XboxFileStandardInformation: {
            PXBOX_FILE_STANDARD_INFORMATION info = (PXBOX_FILE_STANDARD_INFORMATION)FileInformation;
            info->EndOfFile.QuadPart = st.st_size;
            info->AllocationSize.QuadPart = (st.st_size + 4095) & ~4095LL;
            info->NumberOfLinks = (ULONG)st.st_nlink;
            info->DeletePending = FALSE;
            info->Directory = S_ISDIR(st.st_mode) ? TRUE : FALSE;
            IoStatusBlock->Status = STATUS_SUCCESS;
            IoStatusBlock->Information = sizeof(XBOX_FILE_STANDARD_INFORMATION);
            return STATUS_SUCCESS;
        }
        case XboxFilePositionInformation: {
            PXBOX_FILE_POSITION_INFORMATION info = (PXBOX_FILE_POSITION_INFORMATION)FileInformation;
            off_t pos = lseek(fd, 0, SEEK_CUR);
            if (pos < 0) return STATUS_UNSUCCESSFUL;
            info->CurrentByteOffset.QuadPart = pos;
            IoStatusBlock->Status = STATUS_SUCCESS;
            IoStatusBlock->Information = sizeof(XBOX_FILE_POSITION_INFORMATION);
            return STATUS_SUCCESS;
        }
        case XboxFileNetworkOpenInformation: {
            PXBOX_FILE_NETWORK_OPEN_INFORMATION info = (PXBOX_FILE_NETWORK_OPEN_INFORMATION)FileInformation;
            unix_to_filetime(st.st_ctime, 0, &info->CreationTime);
            unix_to_filetime(st.st_atime, 0, &info->LastAccessTime);
            unix_to_filetime(st.st_mtime, 0, &info->LastWriteTime);
            info->ChangeTime = info->LastWriteTime;
            info->EndOfFile.QuadPart = st.st_size;
            info->AllocationSize.QuadPart = (st.st_size + 4095) & ~4095LL;
            info->FileAttributes = mode_to_xbox_attrs(st.st_mode);
            IoStatusBlock->Status = STATUS_SUCCESS;
            IoStatusBlock->Information = sizeof(XBOX_FILE_NETWORK_OPEN_INFORMATION);
            return STATUS_SUCCESS;
        }
        default:
            xbox_log(XBOX_LOG_WARN, XBOX_LOG_FILE,
                "NtQueryInformationFile: unhandled class %d", FileInformationClass);
            return STATUS_NOT_IMPLEMENTED;
    }
}

NTSTATUS __stdcall xbox_NtSetInformationFile(
    HANDLE FileHandle, PXBOX_IO_STATUS_BLOCK IoStatusBlock,
    PVOID FileInformation, ULONG Length, XBOX_FILE_INFORMATION_CLASS FileInformationClass)
{
    (void)Length;
    if (!IoStatusBlock || !FileInformation)
        return STATUS_INVALID_PARAMETER;

    int fd = w32_handle_fd(FileHandle);
    if (fd < 0)
        return STATUS_INVALID_HANDLE;

    switch (FileInformationClass) {
        case XboxFilePositionInformation: {
            PXBOX_FILE_POSITION_INFORMATION info = (PXBOX_FILE_POSITION_INFORMATION)FileInformation;
            if (lseek(fd, (off_t)info->CurrentByteOffset.QuadPart, SEEK_SET) < 0)
                return STATUS_UNSUCCESSFUL;
            IoStatusBlock->Status = STATUS_SUCCESS;
            return STATUS_SUCCESS;
        }
        case XboxFileEndOfFileInformation: {
            PXBOX_FILE_END_OF_FILE_INFORMATION info = (PXBOX_FILE_END_OF_FILE_INFORMATION)FileInformation;
            /* A pending overwrite ends here: ftruncate to the new size keeps
             * the old bytes below it (see s_overwrite_pending). */
            /* Needs write access, as on the Xbox (see handle_may_write in
             * the Win32 backend). */
            if ((fcntl(fd, F_GETFL) & O_ACCMODE) == O_RDONLY) {
                IoStatusBlock->Status = STATUS_ACCESS_DENIED;
                return STATUS_ACCESS_DENIED;
            }
            overwrite_take(fd);
            if (ftruncate(fd, (off_t)info->EndOfFile.QuadPart) != 0)
                return STATUS_UNSUCCESSFUL;
            IoStatusBlock->Status = STATUS_SUCCESS;
            return STATUS_SUCCESS;
        }
        case XboxFileAllocationInformation: {
            /* Reserve space before writing. The Win32 backend already handles
             * this; POSIX fell through to STATUS_NOT_IMPLEMENTED. A title calls it as it copies textures
             * into the utility-drive cache.
             *
             * NT semantics: an allocation below the end of file truncates to
             * it; one above only reserves space and leaves the size alone.
             * POSIX has no portable reservation, and the caller only needs the
             * write that follows to succeed, so growing is a no-op. */
            PXBOX_FILE_END_OF_FILE_INFORMATION info =
                (PXBOX_FILE_END_OF_FILE_INFORMATION)FileInformation;
            struct stat st;
            if ((fcntl(fd, F_GETFL) & O_ACCMODE) == O_RDONLY) {
                IoStatusBlock->Status = STATUS_ACCESS_DENIED;
                return STATUS_ACCESS_DENIED;
            }
            overwrite_settle(fd);
            if (fstat(fd, &st) == 0 && (off_t)info->EndOfFile.QuadPart < st.st_size
                    && ftruncate(fd, (off_t)info->EndOfFile.QuadPart) != 0)
                return STATUS_UNSUCCESSFUL;
            IoStatusBlock->Status = STATUS_SUCCESS;
            return STATUS_SUCCESS;
        }
        case XboxFileDispositionInformation: {
            PXBOX_FILE_DISPOSITION_INFORMATION info = (PXBOX_FILE_DISPOSITION_INFORMATION)FileInformation;
            /* POSIX: unlinking an open file removes it on last close -- this
             * matches NT "delete on close" semantics exactly. */
            if (info->DeleteFile) {
                const char* p = w32_handle_path(FileHandle);
                if (p) {
                    xbox_log(XBOX_LOG_INFO, XBOX_LOG_FILE, "delete %s", p);
                    unlink(p);
                }
            }
            IoStatusBlock->Status = STATUS_SUCCESS;
            return STATUS_SUCCESS;
        }
        case XboxFileBasicInformation:
            /* Setting file times is non-essential for the game; accept it. */
            IoStatusBlock->Status = STATUS_SUCCESS;
            return STATUS_SUCCESS;
        default:
            /* stderr, not xbox_log: WARN is filtered out by default, and an
             * unimplemented info class is exactly the kind of silent gap that
             * surfaces far away. Halo's save path hits one, gets
             * STATUS_NOT_IMPLEMENTED, converts it to DOS error 317 and asserts
             * "couldn't open or create saved game file". */
            fprintf(stderr, "  [FILE] NtSetInformationFile: unhandled class %d\n",
                    (int)FileInformationClass);
            fflush(stderr);
            return STATUS_NOT_IMPLEMENTED;
    }
}

/* Rename an open file (NtSetInformationFile, FileRenameInformation).
 *
 * A title can build each utility-drive cache file as z:\...\name.tmp, then
 * rename it to name.dat and later open the .dat. With this class
 * unimplemented the rename failed, so every .dat open failed with
 * STATUS_OBJECT_NAME_NOT_FOUND and the title rebuilt the cache instead.
 *
 * The new name is resolved the way NT does:
 *   RootDirectory set    relative to that directory handle
 *   bare name, no root   within the file's own directory
 *   anything else        a full Xbox path, through the path table
 * POSIX rename() replaces an existing target, so ReplaceIfExists = FALSE is
 * checked first. The handle keeps working (the fd follows the inode), and its
 * recorded path is updated so a later delete-on-close removes the new name. */
NTSTATUS __stdcall xbox_RenameFileByHandle(
    HANDLE FileHandle, PXBOX_OBJECT_ATTRIBUTES NewName, BOOLEAN ReplaceIfExists)
{
    char dst[MAX_PATH];
    const char *src = w32_handle_path(FileHandle);
    const char *name = get_xbox_path(NewName);
    struct stat st;

    if (!src)
        return STATUS_INVALID_HANDLE;
    if (!name || !*name)
        return STATUS_INVALID_PARAMETER;

    if (NewName->RootDirectory
            || (!strchr(name, '\\') && !strchr(name, ':'))) {
        const char *base = NewName->RootDirectory
                         ? w32_handle_path(NewName->RootDirectory) : src;
        const char *slash;
        size_t dir;
        char *p;

        if (!base)
            return STATUS_INVALID_HANDLE;
        if (NewName->RootDirectory) {
            dir = strlen(base);
        } else {
            slash = strrchr(base, '/');
            dir = slash ? (size_t)(slash - base) : 0;
        }
        if (dir + 1 + strlen(name) >= sizeof dst)
            return STATUS_OBJECT_NAME_INVALID;
        memcpy(dst, base, dir);
        dst[dir] = '/';
        strcpy(dst + dir + 1, name[0] == '\\' ? name + 1 : name);
        for (p = dst + dir + 1; *p; p++)
            if (*p == '\\') *p = '/';
    } else if (!xbox_translate_path(name, dst, MAX_PATH)) {
        return STATUS_OBJECT_PATH_NOT_FOUND;
    }

    if (strcmp(src, dst) != 0) {
        if (!ReplaceIfExists && stat(dst, &st) == 0)
            return STATUS_OBJECT_NAME_COLLISION;
        if (rename(src, dst) != 0) {
            int e = errno;
            fprintf(stderr, "  [FILE] rename %s -> %s FAILED (%s)\n",
                    src, dst, strerror(e));
            fflush(stderr);
            return errno_to_status(e);
        }
    }
    fprintf(stderr, "  [FILE] rename %s -> %s\n", src, dst);
    fflush(stderr);
    w32_handle_set_path(FileHandle, dst);
    return STATUS_SUCCESS;
}

NTSTATUS __stdcall xbox_NtQueryVolumeInformationFile(
    HANDLE FileHandle, PXBOX_IO_STATUS_BLOCK IoStatusBlock,
    PVOID FsInformation, ULONG Length, XBOX_FS_INFORMATION_CLASS FsInformationClass)
{

    if (!IoStatusBlock || !FsInformation)
        return STATUS_INVALID_PARAMETER;

    switch (FsInformationClass) {
        case XboxFileFsSizeInformation: {
            if (Length < sizeof(XBOX_FILE_FS_SIZE_INFORMATION)) {
                IoStatusBlock->Status = STATUS_INFO_LENGTH_MISMATCH;
                IoStatusBlock->Information = 0;
                return STATUS_INFO_LENGTH_MISMATCH;
            }
            PXBOX_FILE_FS_SIZE_INFORMATION info = (PXBOX_FILE_FS_SIZE_INFORMATION)FsInformation;
            struct statvfs vfs;
            int fd = w32_handle_fd(FileHandle);
            /* Xbox geometry, not the host's -- see the note on
             * XBOX_SECTORS_PER_CLUSTER above. */
            info->BytesPerSector = XBOX_BYTES_PER_SECTOR;
            info->SectorsPerAllocationUnit = cache_vol_take(FileHandle, 0)
                ? xbox_utility_sectors_per_cluster() : XBOX_SECTORS_PER_CLUSTER;
            if (fd >= 0 && fstatvfs(fd, &vfs) == 0) {
                ULONGLONG cs = (ULONGLONG)info->BytesPerSector * info->SectorsPerAllocationUnit;
                ULONGLONG total = (ULONGLONG)vfs.f_blocks * vfs.f_frsize;
                ULONGLONG avail = (ULONGLONG)vfs.f_bavail * vfs.f_frsize;
                info->TotalAllocationUnits.QuadPart = total / cs;
                info->AvailableAllocationUnits.QuadPart = avail / cs;
            } else {
                info->TotalAllocationUnits.QuadPart = 1048576;
                info->AvailableAllocationUnits.QuadPart = 524288;
            }
            IoStatusBlock->Status = STATUS_SUCCESS;
            IoStatusBlock->Information = sizeof(XBOX_FILE_FS_SIZE_INFORMATION);
            return STATUS_SUCCESS;
        }
        default:
            xbox_log(XBOX_LOG_WARN, XBOX_LOG_FILE,
                "NtQueryVolumeInformationFile: unhandled class %d", FsInformationClass);
            return STATUS_NOT_IMPLEMENTED;
    }
}

NTSTATUS __stdcall xbox_NtFlushBuffersFile(HANDLE FileHandle, PXBOX_IO_STATUS_BLOCK IoStatusBlock)
{
    int fd = w32_handle_fd(FileHandle);
    if (fd >= 0) fsync(fd);
    if (IoStatusBlock) {
        IoStatusBlock->Status = STATUS_SUCCESS;
        IoStatusBlock->Information = 0;
    }
    return STATUS_SUCCESS;
}

NTSTATUS __stdcall xbox_NtQueryFullAttributesFile(
    PXBOX_OBJECT_ATTRIBUTES ObjectAttributes,
    PXBOX_FILE_NETWORK_OPEN_INFORMATION FileInformation)
{
    char host_path[MAX_PATH];
    struct stat st;

    if (!FileInformation)
        return STATUS_INVALID_PARAMETER;
    if (!posix_translate_obj_path(ObjectAttributes, host_path, MAX_PATH))
        return STATUS_OBJECT_PATH_NOT_FOUND;
    if (stat(host_path, &st) != 0)
        return STATUS_OBJECT_NAME_NOT_FOUND;

    unix_to_filetime(st.st_ctime, 0, &FileInformation->CreationTime);
    unix_to_filetime(st.st_atime, 0, &FileInformation->LastAccessTime);
    unix_to_filetime(st.st_mtime, 0, &FileInformation->LastWriteTime);
    FileInformation->ChangeTime = FileInformation->LastWriteTime;
    FileInformation->EndOfFile.QuadPart = st.st_size;
    FileInformation->AllocationSize.QuadPart = (st.st_size + 4095) & ~4095LL;
    FileInformation->FileAttributes = mode_to_xbox_attrs(st.st_mode);
    return STATUS_SUCCESS;
}

/* Directory enumeration state, keyed by the directory's Nt handle. */
#define MAX_DIR_CONTEXTS 64
typedef struct {
    HANDLE handle;
    DIR*   dir;
    char   pattern[MAX_PATH];
    BOOL   initial_query;
    BOOL   pending;
    BOOL   exhausted;
    BOOL   pattern_set;
    char   pending_name[MAX_PATH];
    struct stat pending_stat;
} DIR_CONTEXT;

static DIR_CONTEXT s_dir_contexts[MAX_DIR_CONTEXTS];
static CRITICAL_SECTION s_dir_cs;

static void xbox_dir_context_close(HANDLE FileHandle)
{
    ensure_dir_cs(&s_dir_cs);
    EnterCriticalSection(&s_dir_cs);
    for (int i = 0; i < MAX_DIR_CONTEXTS; i++) {
        DIR_CONTEXT *ctx = &s_dir_contexts[i];
        if (ctx->handle != FileHandle)
            continue;
        if (ctx->dir) {
            closedir(ctx->dir);
            ctx->dir = NULL;
        }
        ctx->handle = NULL;
        ctx->initial_query = FALSE;
        ctx->pending = FALSE;
        ctx->exhausted = FALSE;
        ctx->pattern_set = FALSE;
        ctx->pattern[0] = '\0';
    }
    CloseHandle(FileHandle);
    LeaveCriticalSection(&s_dir_cs);
}

NTSTATUS __stdcall xbox_NtQueryDirectoryFile(
    HANDLE FileHandle, HANDLE Event, PIO_APC_ROUTINE ApcRoutine, PVOID ApcContext,
    PXBOX_IO_STATUS_BLOCK IoStatusBlock, PVOID FileInformation, ULONG Length,
    XBOX_FILE_INFORMATION_CLASS FileInformationClass,
    PXBOX_ANSI_STRING FileName, BOOLEAN RestartScan)
{
    (void)Event; (void)ApcRoutine; (void)ApcContext;
    if (!IoStatusBlock || !FileInformation)
        return STATUS_INVALID_PARAMETER;
    IoStatusBlock->Information = 0;
    if (FileInformationClass != XboxFileDirectoryInformation) {
        IoStatusBlock->Status = STATUS_INVALID_INFO_CLASS;
        return STATUS_INVALID_INFO_CLASS;
    }

    ULONG header_size = (ULONG)offsetof(XBOX_FILE_DIRECTORY_INFORMATION, FileName);
    if (Length < sizeof(XBOX_FILE_DIRECTORY_INFORMATION)) {
        IoStatusBlock->Status = STATUS_INFO_LENGTH_MISMATCH;
        return STATUS_INFO_LENGTH_MISMATCH;
    }

    ensure_dir_cs(&s_dir_cs);
    EnterCriticalSection(&s_dir_cs);

    /* Locate or create the per-handle enumeration context. */
    DIR_CONTEXT* ctx = NULL;
    for (int i = 0; i < MAX_DIR_CONTEXTS; i++)
        if (s_dir_contexts[i].handle == FileHandle) { ctx = &s_dir_contexts[i]; break; }
    if (!ctx) {
        for (int i = 0; i < MAX_DIR_CONTEXTS; i++)
            if (s_dir_contexts[i].handle == NULL) { ctx = &s_dir_contexts[i]; break; }
        if (!ctx) {
            IoStatusBlock->Status = STATUS_INSUFFICIENT_RESOURCES;
            LeaveCriticalSection(&s_dir_cs);
            return STATUS_INSUFFICIENT_RESOURCES;
        }
        ctx->handle = FileHandle;
        ctx->dir = NULL;
        ctx->initial_query = TRUE;
        ctx->pending = FALSE;
        ctx->exhausted = FALSE;
        ctx->pattern_set = FALSE;
    }

    if (ctx->exhausted && !RestartScan) {
        IoStatusBlock->Status = STATUS_NO_MORE_FILES;
        LeaveCriticalSection(&s_dir_cs);
        return STATUS_NO_MORE_FILES;
    }
    if (RestartScan || (!ctx->exhausted && ctx->dir == NULL)) {
        if (!ctx->pattern_set) {
            if (FileName && FileName->Buffer && FileName->Length >= sizeof(ctx->pattern)) {
                IoStatusBlock->Status = STATUS_INVALID_PARAMETER;
                LeaveCriticalSection(&s_dir_cs);
                return STATUS_INVALID_PARAMETER;
            }
            if (FileName && FileName->Buffer && FileName->Length > 0) {
                USHORT n = FileName->Length;
                memcpy(ctx->pattern, FileName->Buffer, n);
                ctx->pattern[n] = '\0';
            } else {
                strcpy(ctx->pattern, "*");
            }
            ctx->pattern_set = TRUE;
        }
        if (ctx->dir) { closedir(ctx->dir); ctx->dir = NULL; }
        const char* dpath = w32_handle_path(FileHandle);
        if (!dpath) { LeaveCriticalSection(&s_dir_cs); return STATUS_UNSUCCESSFUL; }
        ctx->dir = opendir(dpath);
        if (!ctx->dir) {
            ctx->handle = NULL;
            LeaveCriticalSection(&s_dir_cs);
            IoStatusBlock->Status = STATUS_NO_MORE_FILES;
            return STATUS_NO_MORE_FILES;
        }
        ctx->initial_query = TRUE;
        ctx->pending = FALSE;
        ctx->exhausted = FALSE;
    }

    /* Advance to the next entry matching the search pattern. */
    if (!ctx->pending) {
        struct dirent* de;
        const char* dpath = w32_handle_path(FileHandle);
        if (!dpath) {
            LeaveCriticalSection(&s_dir_cs);
            IoStatusBlock->Status = STATUS_UNSUCCESSFUL;
            return STATUS_UNSUCCESSFUL;
        }
        errno = 0;
        for (;;) {
            de = readdir(ctx->dir);
            if (!de) {
                int read_error = errno;
                closedir(ctx->dir);
                ctx->dir = NULL;
                ctx->pending = FALSE;
                ctx->exhausted = TRUE;
                LeaveCriticalSection(&s_dir_cs);
                IoStatusBlock->Status = read_error ? errno_to_status(read_error) : STATUS_NO_MORE_FILES;
                return IoStatusBlock->Status;
            }
            if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, ".."))
                continue;
            if (fnmatch(ctx->pattern, de->d_name, FNM_CASEFOLD) == 0)
                break;
        }
        size_t name_length = strlen(de->d_name);
        if (name_length >= sizeof(ctx->pending_name)) {
            LeaveCriticalSection(&s_dir_cs);
            IoStatusBlock->Status = STATUS_UNSUCCESSFUL;
            return STATUS_UNSUCCESSFUL;
        }
        memcpy(ctx->pending_name, de->d_name, name_length + 1);
        if (fstatat(dirfd(ctx->dir), ctx->pending_name, &ctx->pending_stat, 0) != 0) {
            NTSTATUS status = errno_to_status(errno);
            ctx->pending = FALSE;
            IoStatusBlock->Status = status;
            LeaveCriticalSection(&s_dir_cs);
            return status;
        }
        ctx->pending = TRUE;
    }

    size_t name_len = strlen(ctx->pending_name);
    struct stat st = ctx->pending_stat;
    char name[MAX_PATH];
    memcpy(name, ctx->pending_name, name_len + 1);

    ULONG copied_name = (ULONG)name_len < Length - header_size
        ? (ULONG)name_len : Length - header_size;
    if (copied_name < name_len && !ctx->initial_query) {
        IoStatusBlock->Status = STATUS_SUCCESS;
        IoStatusBlock->Information = 0;
        LeaveCriticalSection(&s_dir_cs);
        return STATUS_SUCCESS;
    }
    PXBOX_FILE_DIRECTORY_INFORMATION entry = (PXBOX_FILE_DIRECTORY_INFORMATION)FileInformation;
    memset(entry, 0, header_size + copied_name);
    entry->NextEntryOffset = 0;
    entry->FileIndex = 0;
    unix_to_filetime(st.st_ctime, 0, &entry->CreationTime);
    unix_to_filetime(st.st_atime, 0, &entry->LastAccessTime);
    unix_to_filetime(st.st_mtime, 0, &entry->LastWriteTime);
    entry->ChangeTime = entry->LastWriteTime;
    entry->EndOfFile.QuadPart = st.st_size;
    entry->AllocationSize.QuadPart = (st.st_size + 4095) & ~4095LL;
    entry->FileAttributes = mode_to_xbox_attrs(st.st_mode);
    entry->FileNameLength = (ULONG)name_len;

    if (copied_name)
        memcpy(entry->FileName, name, copied_name);
    IoStatusBlock->Information = header_size + copied_name;
    if (copied_name < name_len) {
        ctx->initial_query = FALSE;
        IoStatusBlock->Status = STATUS_BUFFER_OVERFLOW;
        LeaveCriticalSection(&s_dir_cs);
        return STATUS_BUFFER_OVERFLOW;
    }
    ctx->pending = FALSE;
    ctx->initial_query = FALSE;
    IoStatusBlock->Status = STATUS_SUCCESS;
    LeaveCriticalSection(&s_dir_cs);
    return STATUS_SUCCESS;
}

#endif /* _WIN32 */

/* ======================================================================== */
/* ====================  Platform-independent  ============================ */
/* ======================================================================== */

NTSTATUS __stdcall xbox_NtOpenFile(
    PHANDLE FileHandle, ACCESS_MASK DesiredAccess,
    PXBOX_OBJECT_ATTRIBUTES ObjectAttributes, PXBOX_IO_STATUS_BLOCK IoStatusBlock,
    ULONG ShareAccess, ULONG OpenOptions)
{
    /* NtOpenFile is NtCreateFile with FILE_OPEN disposition */
    return xbox_NtCreateFile(FileHandle, DesiredAccess, ObjectAttributes,
        IoStatusBlock, NULL, 0, ShareAccess, XBOX_FILE_OPEN, OpenOptions);
}

NTSTATUS __stdcall xbox_IoCreateFile(
    PHANDLE FileHandle, ACCESS_MASK DesiredAccess,
    PXBOX_OBJECT_ATTRIBUTES ObjectAttributes, PXBOX_IO_STATUS_BLOCK IoStatusBlock,
    PLARGE_INTEGER AllocationSize, ULONG FileAttributes, ULONG ShareAccess,
    ULONG Disposition, ULONG CreateOptions, ULONG Options)
{
    (void)Options;
    return xbox_NtCreateFile(FileHandle, DesiredAccess, ObjectAttributes, IoStatusBlock,
        AllocationSize, FileAttributes, ShareAccess, Disposition, CreateOptions);
}

NTSTATUS __stdcall xbox_NtFsControlFile(
    HANDLE FileHandle, HANDLE Event, PIO_APC_ROUTINE ApcRoutine, PVOID ApcContext,
    PXBOX_IO_STATUS_BLOCK IoStatusBlock, ULONG FsControlCode,
    PVOID InputBuffer, ULONG InputBufferLength,
    PVOID OutputBuffer, ULONG OutputBufferLength)
{
    (void)FileHandle; (void)Event; (void)ApcRoutine; (void)ApcContext;
    (void)InputBuffer; (void)InputBufferLength; (void)OutputBuffer; (void)OutputBufferLength;
    xbox_NoteUnsupportedIoctl("NtFsControlFile", FsControlCode);
    if (IoStatusBlock) {
        IoStatusBlock->Status = STATUS_NOT_IMPLEMENTED;
        IoStatusBlock->Information = 0;
    }
    return STATUS_NOT_IMPLEMENTED;
}

NTSTATUS __stdcall xbox_NtDeviceIoControlFile(
    HANDLE FileHandle, HANDLE Event, PIO_APC_ROUTINE ApcRoutine, PVOID ApcContext,
    PXBOX_IO_STATUS_BLOCK IoStatusBlock, ULONG IoControlCode,
    PVOID InputBuffer, ULONG InputBufferLength,
    PVOID OutputBuffer, ULONG OutputBufferLength)
{
    (void)FileHandle; (void)Event; (void)ApcRoutine; (void)ApcContext;
    (void)InputBuffer; (void)InputBufferLength; (void)OutputBuffer; (void)OutputBufferLength;
    xbox_NoteUnsupportedIoctl("NtDeviceIoControlFile", IoControlCode);
    if (IoStatusBlock) {
        IoStatusBlock->Status = STATUS_NOT_IMPLEMENTED;
        IoStatusBlock->Information = 0;
    }
    return STATUS_NOT_IMPLEMENTED;
}

/* The link's name comes from the OBJECT_ATTRIBUTES. Path translation (kernel_path.c)
 * maps the drive letters; this only answers which link a handle names. */
NTSTATUS __stdcall xbox_NtOpenSymbolicLinkObject(
    PHANDLE LinkHandle, PXBOX_OBJECT_ATTRIBUTES ObjectAttributes)
{
    char name[128];
    PXBOX_ANSI_STRING s;

    if (!LinkHandle || !ObjectAttributes || !(s = ObjectAttributes->ObjectName) ||
        !s->Buffer || s->Length >= sizeof(name))
        return STATUS_INVALID_PARAMETER;
    memcpy(name, s->Buffer, s->Length);
    name[s->Length] = '\0';
    return xbox_OpenSymbolicLink(name, LinkHandle);
}

NTSTATUS __stdcall xbox_NtQuerySymbolicLinkObject(
    HANDLE LinkHandle, PXBOX_ANSI_STRING LinkTarget, PULONG ReturnedLength)
{
    const char* target = xbox_SymbolicLinkHandleTarget(LinkHandle);
    USHORT len;

    if (!target)
        return STATUS_INVALID_HANDLE;
    len = (USHORT)strlen(target);
    if (ReturnedLength)
        *ReturnedLength = (ULONG)len;
    if (!LinkTarget || !LinkTarget->Buffer || len >= LinkTarget->MaximumLength)
        return (NTSTATUS)0xC0000023L; /* STATUS_BUFFER_TOO_SMALL */
    memcpy(LinkTarget->Buffer, target, len + 1);
    LinkTarget->Length = len;
    return STATUS_SUCCESS;
}
