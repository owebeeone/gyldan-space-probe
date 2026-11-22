// Gyldan space probe.
//
// Checks how each operating system and filesystem reports running out of disk
// space for stores through a shared file mapping, and whether the mechanism
// proposed for growing Gyldan segments behaves as expected:
//
//   - A segment file is sparse at its full length; nothing is reserved ahead.
//   - POSIX: a SIGBUS or SIGSEGV on the writer's own store into the mapping is
//     handled by mapping that page to anonymous memory holding the same
//     contents, marking the file invalid and returning, so the store completes.
//     The writer throws a C++ exception at its next check.
//   - Windows: the structured exception is caught (__try/__except, or the /EHa
//     translator in probe_eha) and turned into a C++ exception.
//
// Every run prints one JSON object per line. See README.md for the scenarios
// and the expected results.

#if defined(_WIN32)
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  ifndef _WIN32_WINNT
#    define _WIN32_WINNT 0x0A00
#  endif
#  include <windows.h>
#  include <winioctl.h>
#  if defined(PROBE_EHA)
#    include <eh.h>
#  endif
#else
#  include <fcntl.h>
#  include <signal.h>
#  include <sys/mman.h>
#  include <sys/stat.h>
#  include <sys/statvfs.h>
#  include <sys/utsname.h>
#  include <unistd.h>
#  if defined(__APPLE__)
#    include <sys/clonefile.h>
#    include <sys/mount.h>
#    include <sys/param.h>
#  elif defined(__linux__)
#    include <linux/fs.h>
#    include <sys/ioctl.h>
#    include <sys/vfs.h>
#  endif
#endif

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace {

using u64 = std::uint64_t;
constexpr std::size_t kNone = static_cast<std::size_t>(-1);

// ---------------------------------------------------------------- output

class Json {
public:
    Json& str(const char* k, const std::string& v) {
        key(k);
        s_ += '"';
        for (char c : v) {
            if (c == '"' || c == '\\') { s_ += '\\'; s_ += c; }
            else if (static_cast<unsigned char>(c) < 0x20) { char b[8]; std::snprintf(b, sizeof b, "\\u%04x", c); s_ += b; }
            else s_ += c;
        }
        s_ += '"';
        return *this;
    }
    Json& num(const char* k, long long v) { key(k); s_ += std::to_string(v); return *this; }
    Json& flag(const char* k, bool v) { key(k); s_ += v ? "true" : "false"; return *this; }
    void emit() const { std::printf("%s}\n", s_.c_str()); std::fflush(stdout); }

private:
    void key(const char* k) { s_ += first_ ? "" : ","; first_ = false; s_ += '"'; s_ += k; s_ += "\":"; }
    std::string s_ = "{";
    bool first_ = true;
};

// ---------------------------------------------------------------- options

enum class Variant { none, anon_copy, private_remap, seh, translator };

struct Options {
    std::string scenario, dir, label, variant_name = "default";
    Variant variant = Variant::none;
    u64 size_mib = 0;
    long long leave_kib = -1;
    u64 after_fault = 0;
    unsigned sleep_s = 0;
    bool clone = false;
    u64 iterations = 2000;
    u64 durable_pages = 32;
};

u64 pattern(u64 page, u64 salt) { return ((page + 1) * 0x9E3779B97F4A7C15ull ^ salt) | 1; }

// ---------------------------------------------------------------- platform: POSIX

#if !defined(_WIN32)
using Handle = int;
const Handle kNoHandle = -1;

long long last_error() { return errno; }
std::size_t page_size() { return static_cast<std::size_t>(sysconf(_SC_PAGESIZE)); }
std::string os_name() { utsname u{}; uname(&u); return std::string(u.sysname) + " " + u.release + " " + u.machine; }

long long free_bytes(const std::string& dir) {
    struct statvfs s{};
    if (statvfs(dir.c_str(), &s) != 0) return -1;
    return static_cast<long long>(s.f_bavail) * static_cast<long long>(s.f_frsize);
}

// Includes space reserved for root (ext4 keeps about 5%); the probe usually runs as root.
long long free_bytes_all(const std::string& dir) {
    struct statvfs s{};
    if (statvfs(dir.c_str(), &s) != 0) return -1;
    return static_cast<long long>(s.f_bfree) * static_cast<long long>(s.f_frsize);
}

std::string fs_name(const std::string& dir) {
    struct statfs s{};
    if (statfs(dir.c_str(), &s) != 0) return "unknown";
#  if defined(__APPLE__)
    return s.f_fstypename;
#  else
    switch (static_cast<unsigned long>(s.f_type)) {
    case 0xEF53: return "ext4";
    case 0x58465342: return "xfs";
    case 0x9123683E: return "btrfs";
    case 0x01021994: return "tmpfs";
    case 0x4d44: return "vfat";
    case 0x2011BAB0: return "exfat";
    case 0xF2F52010: return "f2fs";
    case 0x6969: return "nfs";
    case 0x01021997: return "9p";
    case 0x65735546: return "fuse";
    }
    char b[32];
    std::snprintf(b, sizeof b, "0x%lx", static_cast<unsigned long>(s.f_type));
    return b;
#  endif
}

Handle open_file(const std::string& p, bool create) {
    return ::open(p.c_str(), create ? (O_RDWR | O_CREAT | O_TRUNC) : O_RDWR, 0644);
}
void close_file(Handle h) { if (h >= 0) ::close(h); }
bool make_sparse(Handle) { return true; }  // a length set by ftruncate is sparse where the filesystem supports it
bool set_length(Handle h, u64 n) { return ftruncate(h, static_cast<off_t>(n)) == 0; }

long long allocated_bytes(Handle h, const std::string&) {
    struct stat s{};
    if (fstat(h, &s) != 0) return -1;
    return static_cast<long long>(s.st_blocks) * 512;
}

bool write_at(Handle h, u64 off, const void* p, std::size_t n) {
    return pwrite(h, p, n, static_cast<off_t>(off)) == static_cast<ssize_t>(n);
}
bool read_at(Handle h, u64 off, void* p, std::size_t n) {
    return pread(h, p, n, static_cast<off_t>(off)) == static_cast<ssize_t>(n);
}
// Matches gyldan-files: F_FULLFSYNC on macOS, falling back to fsync where unsupported.
bool sync_file(Handle h) {
#  if defined(__APPLE__)
    if (fcntl(h, F_FULLFSYNC) == 0) return true;
    if (errno != ENOTSUP && errno != EOPNOTSUPP && errno != EINVAL) return false;
#  endif
    return fsync(h) == 0;
}

bool write_zeros(Handle h, u64 off, u64 n) {
    static std::vector<char> zeros(1u << 20, 0);
    for (u64 done = 0; done < n;) {
        std::size_t k = static_cast<std::size_t>(std::min<u64>(n - done, zeros.size()));
        if (!write_at(h, off + done, zeros.data(), k)) return false;
        done += k;
    }
    return true;
}

// Extends the file from off (its current length) by n bytes with storage allocated.
bool grow_allocated(Handle h, u64 off, u64 n) {
#  if defined(__linux__)
    int rc = posix_fallocate(h, static_cast<off_t>(off), static_cast<off_t>(n));
    if (rc == 0) return true;
    errno = rc;
    if (rc != EOPNOTSUPP && rc != EINVAL) return false;
#  elif defined(__APPLE__)
    fstore_t st{F_ALLOCATEALL, F_PEOFPOSMODE, 0, static_cast<off_t>(n), 0};
    if (fcntl(h, F_PREALLOCATE, &st) != -1) return ftruncate(h, static_cast<off_t>(off + n)) == 0;
    if (errno != ENOTSUP && errno != EINVAL) return false;
#  endif
    return write_zeros(h, off, n);
}

bool clone_file(Handle src, const std::string& src_path, const std::string& dst_path, u64) {
#  if defined(__APPLE__)
    (void)src;
    return clonefile(src_path.c_str(), dst_path.c_str(), 0) == 0;
#  elif defined(__linux__)
    (void)src_path;
    Handle d = open_file(dst_path, true);
    if (d < 0) return false;
    bool ok = ioctl(d, FICLONE, src) == 0;
    int e = errno;
    close_file(d);
    errno = e;
    return ok;
#  else
    (void)src; (void)src_path; (void)dst_path;
    errno = ENOTSUP;
    return false;
#  endif
}

struct Mapping { char* base = nullptr; std::size_t len = 0; };

bool map_shared(Handle h, std::size_t len, Mapping& m) {
    void* p = mmap(nullptr, len, PROT_READ | PROT_WRITE, MAP_SHARED, h, 0);
    if (p == MAP_FAILED) return false;
    m.base = static_cast<char*>(p);
    m.len = len;
    return true;
}
bool flush_mapping(Mapping& m) { return msync(m.base, m.len, MS_SYNC) == 0; }
void unmap(Mapping& m) { if (m.base) munmap(m.base, m.len); m = {}; }
void sleep_seconds(unsigned s) { ::sleep(s); }

// ---------------------------------------------------------------- platform: Windows

#else
using Handle = HANDLE;
const Handle kNoHandle = INVALID_HANDLE_VALUE;

long long last_error() { return static_cast<long long>(GetLastError()); }

std::wstring wide(const std::string& s) {
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, nullptr, 0);
    std::wstring w(static_cast<std::size_t>(n > 0 ? n : 1), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, &w[0], n);
    w.resize(n > 0 ? static_cast<std::size_t>(n - 1) : 0);
    return w;
}

std::size_t page_size() { SYSTEM_INFO si; GetSystemInfo(&si); return si.dwPageSize; }

std::string os_name() {
    using RtlGetVersionFn = LONG(WINAPI*)(PRTL_OSVERSIONINFOW);
    RTL_OSVERSIONINFOW v{};
    v.dwOSVersionInfoSize = sizeof v;
    auto f = reinterpret_cast<RtlGetVersionFn>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlGetVersion"));
    if (f) f(&v);
    return "Windows " + std::to_string(v.dwMajorVersion) + "." + std::to_string(v.dwMinorVersion) + "." +
           std::to_string(v.dwBuildNumber);
}

long long free_bytes(const std::string& dir) {
    ULARGE_INTEGER a, t, f;
    if (!GetDiskFreeSpaceExW(wide(dir).c_str(), &a, &t, &f)) return -1;
    return static_cast<long long>(a.QuadPart);
}

long long free_bytes_all(const std::string& dir) {
    ULARGE_INTEGER a, t, f;
    if (!GetDiskFreeSpaceExW(wide(dir).c_str(), &a, &t, &f)) return -1;
    return static_cast<long long>(f.QuadPart);
}

std::string fs_name(const std::string& dir) {
    wchar_t root[MAX_PATH];
    if (!GetVolumePathNameW(wide(dir).c_str(), root, MAX_PATH)) return "unknown";
    wchar_t fs[64];
    if (!GetVolumeInformationW(root, nullptr, 0, nullptr, nullptr, nullptr, fs, 64)) return "unknown";
    char out[64];
    WideCharToMultiByte(CP_UTF8, 0, fs, -1, out, sizeof out, nullptr, nullptr);
    return out;
}

Handle open_file(const std::string& p, bool create) {
    return CreateFileW(wide(p).c_str(), GENERIC_READ | GENERIC_WRITE,
                       FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                       create ? CREATE_ALWAYS : OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
}
void close_file(Handle h) { if (h != INVALID_HANDLE_VALUE) CloseHandle(h); }

bool make_sparse(Handle h) {
    DWORD br = 0;
    return DeviceIoControl(h, FSCTL_SET_SPARSE, nullptr, 0, nullptr, 0, &br, nullptr) != 0;
}

bool set_length(Handle h, u64 n) {
    FILE_END_OF_FILE_INFO e{};
    e.EndOfFile.QuadPart = static_cast<LONGLONG>(n);
    return SetFileInformationByHandle(h, FileEndOfFileInfo, &e, sizeof e) != 0;
}

// For a sparse file this is the storage actually allocated.
long long allocated_bytes(Handle, const std::string& path) {
    DWORD hi = 0;
    DWORD lo = GetCompressedFileSizeW(wide(path).c_str(), &hi);
    if (lo == INVALID_FILE_SIZE && GetLastError() != NO_ERROR) return -1;
    return (static_cast<long long>(hi) << 32) | lo;
}

bool write_at(Handle h, u64 off, const void* p, std::size_t n) {
    OVERLAPPED o{};
    o.Offset = static_cast<DWORD>(off);
    o.OffsetHigh = static_cast<DWORD>(off >> 32);
    DWORD w = 0;
    return WriteFile(h, p, static_cast<DWORD>(n), &w, &o) && w == n;
}
bool read_at(Handle h, u64 off, void* p, std::size_t n) {
    OVERLAPPED o{};
    o.Offset = static_cast<DWORD>(off);
    o.OffsetHigh = static_cast<DWORD>(off >> 32);
    DWORD r = 0;
    return ReadFile(h, p, static_cast<DWORD>(n), &r, &o) && r == n;
}
bool sync_file(Handle h) { return FlushFileBuffers(h) != 0; }

bool grow_allocated(Handle h, u64 off, u64 n) {
    FILE_ALLOCATION_INFO a{};
    a.AllocationSize.QuadPart = static_cast<LONGLONG>(off + n);
    if (!SetFileInformationByHandle(h, FileAllocationInfo, &a, sizeof a)) return false;
    return set_length(h, off + n);
}

bool clone_file(Handle src, const std::string&, const std::string& dst_path, u64 size) {
    Handle d = open_file(dst_path, true);
    if (d == INVALID_HANDLE_VALUE) return false;
    bool ok = set_length(d, size);
    if (ok) {
        DUPLICATE_EXTENTS_DATA x{};
        x.FileHandle = src;
        x.ByteCount.QuadPart = static_cast<LONGLONG>(size);
        DWORD br = 0;
        ok = DeviceIoControl(d, FSCTL_DUPLICATE_EXTENTS_TO_FILE, &x, sizeof x, nullptr, 0, &br, nullptr) != 0;
    }
    DWORD e = GetLastError();
    CloseHandle(d);
    SetLastError(e);
    return ok;
}

struct Mapping { char* base = nullptr; std::size_t len = 0; HANDLE section = nullptr; };

bool map_shared(Handle h, std::size_t len, Mapping& m) {
    HANDLE s = CreateFileMappingW(h, nullptr, PAGE_READWRITE, static_cast<DWORD>(static_cast<u64>(len) >> 32),
                                  static_cast<DWORD>(len), nullptr);
    if (!s) return false;
    void* p = MapViewOfFile(s, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, len);
    if (!p) { DWORD e = GetLastError(); CloseHandle(s); SetLastError(e); return false; }
    m.base = static_cast<char*>(p);
    m.len = len;
    m.section = s;
    return true;
}
bool flush_mapping(Mapping& m) { return FlushViewOfFile(m.base, m.len) != 0; }
void unmap(Mapping& m) { if (m.base) UnmapViewOfFile(m.base); if (m.section) CloseHandle(m.section); m = {}; }
void sleep_seconds(unsigned s) { Sleep(s * 1000u); }
#endif

// ---------------------------------------------------------------- fault handling

struct FaultState {
    std::atomic<long long> faults{0};
    std::atomic<long long> declined{0};
    std::atomic<long long> swap_failures{0};
    std::atomic<bool> invalid{false};
    std::atomic<std::uintptr_t> first_address{0};
    std::atomic<long long> first_code{0};    // POSIX si_code; Windows NTSTATUS from ExceptionInformation[2]
    std::atomic<long long> first_signal{0};  // POSIX signal number; Windows exception code
};

FaultState g_fault;
char* g_base = nullptr;
std::size_t g_len = 0;
std::size_t g_page = 0;
Variant g_variant = Variant::none;

void record_fault(std::uintptr_t address, long long code, long long signal_or_exception) {
    if (g_fault.faults.fetch_add(1) == 0) {
        g_fault.first_address = address;
        g_fault.first_code = code;
        g_fault.first_signal = signal_or_exception;
    }
    g_fault.invalid = true;
}

#if !defined(_WIN32)
Handle g_fd = -1;
volatile sig_atomic_t g_in_store = 0;
std::atomic<std::uintptr_t> g_last_swapped{0};
std::atomic<long long> g_refaults{0};
std::atomic<long long> g_fallbacks{0};
#  if !defined(__linux__)
alignas(65536) char g_copy[65536];
#  endif

// Reads the page's current contents through the file. Reading through the mapping can fault
// again (on tmpfs a read of an unallocated page needs memory too); pread of a hole returns zeros.
bool read_page(char* dst, char* page) {
    ssize_t n = pread(g_fd, dst, g_page, static_cast<off_t>(page - g_base));
    if (n < 0) return false;
    if (static_cast<std::size_t>(n) < g_page) std::memset(dst + n, 0, g_page - static_cast<std::size_t>(n));
    return true;
}

// Replaces one page of the shared mapping with anonymous memory holding the same contents.
bool swap_anon(char* page) {
#  if defined(__linux__)
    void* tmp = mmap(nullptr, g_page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (tmp == MAP_FAILED) return false;
    if (!read_page(static_cast<char*>(tmp), page)) { munmap(tmp, g_page); return false; }
    return mremap(tmp, g_page, g_page, MREMAP_MAYMOVE | MREMAP_FIXED, page) != MAP_FAILED;
#  else
    // No mremap: the page reads as zero between the mmap and the copy back.
    if (!read_page(g_copy, page)) return false;
    if (mmap(page, g_page, PROT_READ | PROT_WRITE, MAP_FIXED | MAP_PRIVATE | MAP_ANON, -1, 0) == MAP_FAILED)
        return false;
    std::memcpy(page, g_copy, g_page);
    return true;
#  endif
}

// Replaces one page of the shared mapping with private memory holding the same contents.
// refault: this page was already swapped and faulted again.
bool swap_page(char* page, bool refault) {
    if (g_variant == Variant::private_remap) {
        if (refault) {  // the private copy itself needs the file page (tmpfs): use anonymous memory
            g_fallbacks.fetch_add(1);
            return swap_anon(page);
        }
        off_t off = static_cast<off_t>(page - g_base);
        return mmap(page, g_page, PROT_READ | PROT_WRITE, MAP_FIXED | MAP_PRIVATE, g_fd, off) != MAP_FAILED;
    }
    if (g_variant == Variant::anon_copy && !refault) return swap_anon(page);
    return false;  // anonymous memory faulted again: give up rather than loop
}

void on_fault(int sig, siginfo_t* si, void*) {
    char* a = static_cast<char*>(si->si_addr);
    if (g_in_store && a >= g_base && a < g_base + g_len) {
        record_fault(reinterpret_cast<std::uintptr_t>(a), si->si_code, sig);
        char* page = reinterpret_cast<char*>(reinterpret_cast<std::uintptr_t>(a) & ~static_cast<std::uintptr_t>(g_page - 1));
        const bool refault = g_last_swapped.load() == reinterpret_cast<std::uintptr_t>(page);
        if (refault) g_refaults.fetch_add(1);
        if (swap_page(page, refault)) {  // the store runs again, now into private memory
            g_last_swapped = reinterpret_cast<std::uintptr_t>(page);
            return;
        }
        g_fault.swap_failures.fetch_add(1);
    } else {
        g_fault.declined.fetch_add(1);
    }
    signal(sig, SIG_DFL);  // decline: the instruction faults again and the default action ends the process
}

void install_handler() {
    static std::vector<char> alt(256 * 1024);
    stack_t ss{};
    ss.ss_sp = alt.data();
    ss.ss_size = alt.size();
    sigaltstack(&ss, nullptr);
    struct sigaction sa{};
    sa.sa_sigaction = on_fault;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGBUS, &sa, nullptr);
    sigaction(SIGSEGV, &sa, nullptr);
}
#else
int seh_filter(EXCEPTION_POINTERS* ep) {
    const EXCEPTION_RECORD* r = ep->ExceptionRecord;
    if ((r->ExceptionCode == EXCEPTION_IN_PAGE_ERROR || r->ExceptionCode == EXCEPTION_ACCESS_VIOLATION) &&
        r->NumberParameters >= 2) {
        char* a = reinterpret_cast<char*>(r->ExceptionInformation[1]);
        if (a >= g_base && a < g_base + g_len) {
            long long status = r->NumberParameters >= 3 ? static_cast<long long>(r->ExceptionInformation[2]) : 0;
            record_fault(reinterpret_cast<std::uintptr_t>(a), status, static_cast<long long>(r->ExceptionCode));
            return EXCEPTION_EXECUTE_HANDLER;
        }
    }
    g_fault.declined.fetch_add(1);
    return EXCEPTION_CONTINUE_SEARCH;
}

// Stores pages [first, end). Returns the page whose store faulted, or kNone.
// No C++ objects with destructors may live in this function (__try).
std::size_t store_range_seh(char* base, std::size_t page, std::size_t first, std::size_t end, u64 salt) {
    volatile std::size_t i = first;
    __try {
        for (; i < end; i = i + 1) *reinterpret_cast<volatile u64*>(base + i * page) = pattern(i, salt);
    } __except (seh_filter(GetExceptionInformation())) {
        return i;
    }
    return kNone;
}

#  if defined(PROBE_EHA)
struct SehFault { unsigned code; };
void translator(unsigned code, EXCEPTION_POINTERS* ep) {
    if (seh_filter(ep) == EXCEPTION_EXECUTE_HANDLER) throw SehFault{code};
}
#  endif
#endif

void arm(Mapping& m, Handle h, Variant v) {
    g_base = m.base;
    g_len = m.len;
    g_variant = v;
#if !defined(_WIN32)
    g_fd = h;
    if (v == Variant::anon_copy || v == Variant::private_remap) install_handler();
#else
    (void)h;
#endif
}

struct SpaceExhausted : std::runtime_error {
    std::size_t page;
    explicit SpaceExhausted(std::size_t p) : std::runtime_error("backing store write failed"), page(p) {}
};

struct StoreRun {
    std::size_t stored = 0;           // stores that returned, counting those completed after a fault
    std::size_t first_invalid = kNone;  // first page whose store faulted
    bool thrown = false;
    std::size_t thrown_at = 0;
    long long ms = 0;
};

// The writer checks the invalid mark after every store: that is the point where it throws.
// after_fault: how many further pages it stores after the first fault before throwing.
void store_loop(Mapping& m, std::size_t first, std::size_t pages, u64 salt, u64 after_fault, StoreRun& r) {
#if !defined(_WIN32)
    for (std::size_t i = first; i < pages; ++i) {
        volatile u64* p = reinterpret_cast<volatile u64*>(m.base + i * g_page);
        g_in_store = 1;
        std::atomic_signal_fence(std::memory_order_seq_cst);
        *p = pattern(i, salt);
        std::atomic_signal_fence(std::memory_order_seq_cst);
        g_in_store = 0;
        r.stored = i + 1;
        if (g_fault.invalid.load()) {
            if (r.first_invalid == kNone) r.first_invalid = i;
            if (i - r.first_invalid >= after_fault) throw SpaceExhausted(i);
        }
    }
#else
    if (g_variant == Variant::seh) {
        std::size_t next = first;
        while (next < pages) {
            std::size_t f = store_range_seh(m.base, g_page, next, pages, salt);
            if (f == kNone) { r.stored = pages; return; }
            r.stored = f;
            if (r.first_invalid == kNone) r.first_invalid = f;
            if (f - r.first_invalid >= after_fault) throw SpaceExhausted(f);
            next = f + 1;  // a writer that carries on skips the page it could not store
        }
        return;
    }
#  if defined(PROBE_EHA)
    if (g_variant == Variant::translator) {
        _se_translator_function prev = _set_se_translator(translator);
        volatile std::size_t i = first;
        while (i < pages) {
            try {
                for (; i < pages; i = i + 1) {
                    *reinterpret_cast<volatile u64*>(m.base + i * g_page) = pattern(i, salt);
                    r.stored = i + 1;
                }
            } catch (const SehFault&) {
                if (r.first_invalid == kNone) r.first_invalid = i;
                if (i - r.first_invalid >= after_fault) { _set_se_translator(prev); throw SpaceExhausted(i); }
                i = i + 1;
            }
        }
        _set_se_translator(prev);
        return;
    }
#  endif
    for (std::size_t i = first; i < pages; ++i) {
        *reinterpret_cast<volatile u64*>(m.base + i * g_page) = pattern(i, salt);
        r.stored = i + 1;
    }
#endif
}

// ---------------------------------------------------------------- scenarios

void describe(Json& j, const Options& o) {
    j.str("event", "result").str("scenario", o.scenario).str("label", o.label).str("os", os_name())
        .str("fs", fs_name(o.dir)).str("variant", o.variant_name).num("page_size", static_cast<long long>(g_page));
}

int finish(Json& j, const char* outcome) { j.str("outcome", outcome); j.emit(); return 0; }

std::string join(const std::string& dir, const char* name) { return dir + "/" + name; }

// Fills the volume until fewer than leave bytes are free (leave 0: until a write fails).
long long fill_volume(const std::string& dir, long long leave) {
    Handle h = open_file(join(dir, "filler.bin"), true);
    if (h == kNoHandle) return -1;
    u64 off = 0;
    u64 chunk = 1ull << 30;
    while (chunk >= 4096) {
        long long fr = free_bytes(dir);
        if (fr - leave < static_cast<long long>(chunk)) {
            if (fr - leave < 4096) break;
            chunk /= 2;
            continue;
        }
        if (grow_allocated(h, off, chunk)) off += chunk;
        else chunk /= 2;
    }
    if (leave == 0) {
        char z[512] = {};
        for (int k = 0; k < 256 && write_at(h, off, z, sizeof z); ++k) off += sizeof z;
    }
    sync_file(h);
    close_file(h);
    return static_cast<long long>(off);
}

// sparse-fill: a sparse file larger than the free space, stored into page by page.
// overwrite:   an allocated file (optionally cloned so its blocks are shared) on a full volume, overwritten.
int run_store(const Options& o, bool overwrite) {
    Json j;
    describe(j, o);
    const u64 size = (o.size_mib ? o.size_mib : (overwrite ? 8 : 32)) << 20;
    const std::size_t pages = static_cast<std::size_t>(size / g_page);
    const u64 old_salt = 0x1111, new_salt = 0x2222;
    const std::string path = join(o.dir, overwrite ? "data.bin" : "sparse.bin");

    Handle h = open_file(path, true);
    if (h == kNoHandle) { j.num("error", last_error()); return finish(j, "open_failed"); }

    if (overwrite) {
        std::vector<char> buf(g_page);
        for (std::size_t i = 0; i < pages; ++i) {
            u64 v = pattern(i, old_salt);
            for (std::size_t k = 0; k < g_page; k += sizeof v) std::memcpy(&buf[k], &v, sizeof v);
            if (!write_at(h, static_cast<u64>(i) * g_page, buf.data(), g_page)) {
                j.num("error", last_error());
                return finish(j, "setup_write_failed");
            }
        }
        sync_file(h);
        if (o.clone) {
            bool ok = clone_file(h, path, join(o.dir, "clone.bin"), size);
            j.flag("clone_ok", ok);
            if (!ok) { j.num("clone_error", last_error()); return finish(j, "clone_unsupported"); }
        }
        j.num("filled", fill_volume(o.dir, o.leave_kib >= 0 ? o.leave_kib * 1024 : 0));
    } else {
        j.num("filled", fill_volume(o.dir, o.leave_kib >= 0 ? o.leave_kib * 1024 : 1 << 20));
    }
    const long long free0 = free_bytes(o.dir);
    j.num("free_before", free0).num("free_before_all", free_bytes_all(o.dir)).num("file_length", static_cast<long long>(size));

    if (!overwrite) {
        j.flag("sparse_flag", make_sparse(h));
        if (!set_length(h, size)) { j.num("error", last_error()); close_file(h); return finish(j, "create_failed"); }
    }
    j.num("allocated_before", allocated_bytes(h, path));

    Mapping m;
    if (!map_shared(h, static_cast<std::size_t>(size), m)) { j.num("error", last_error()); return finish(j, "map_failed"); }
    arm(m, h, o.variant);

    StoreRun r;
    auto t0 = std::chrono::steady_clock::now();
    try {
        store_loop(m, 0, pages, new_salt, o.after_fault, r);
    } catch (const SpaceExhausted& e) {
        r.thrown = true;
        r.thrown_at = e.page;
    }
    r.ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();

    const bool fault = g_fault.faults.load() > 0;
    j.num("pages", static_cast<long long>(pages)).num("pages_stored", static_cast<long long>(r.stored))
        .num("store_ms", r.ms).flag("fault_at_store", fault).num("faults", g_fault.faults.load())
        .num("declined", g_fault.declined.load()).num("swap_failures", g_fault.swap_failures.load())
        .flag("exception_thrown", r.thrown);
#if !defined(_WIN32)
    j.num("refaults", g_refaults.load()).num("fallbacks_to_anon", g_fallbacks.load());
#endif
    if (fault) {
        std::size_t fp = (g_fault.first_address.load() - reinterpret_cast<std::uintptr_t>(m.base)) / g_page;
        j.num("first_fault_page", static_cast<long long>(fp)).num("first_fault_code", g_fault.first_code.load())
            .num("first_fault_signal", g_fault.first_signal.load())
            .num("expected_capacity_pages", free0 > 0 ? free0 / static_cast<long long>(g_page) : -1);
#if !defined(_WIN32)
        if (r.first_invalid != kNone)
            j.flag("store_completed_in_memory",
                   *reinterpret_cast<volatile u64*>(m.base + r.first_invalid * g_page) == pattern(r.first_invalid, new_salt));
#endif
    }

    if (o.sleep_s) sleep_seconds(o.sleep_s);
    const bool flushed = flush_mapping(m);
    j.flag("flush_ok", flushed).num("flush_error", flushed ? 0 : last_error());
    const bool synced = sync_file(h);
    j.flag("sync_ok", synced).num("sync_error", synced ? 0 : last_error());
    unmap(m);
    j.num("allocated_final", allocated_bytes(h, path));
    close_file(h);

    // Read back through the file. Pages stored before the first fault must hold the new value.
    long long ok_before = 0, lost_before = 0, new_after = 0, old_after = 0, zero_after = 0;
    Handle rb = open_file(path, false);
    const std::size_t limit = r.first_invalid == kNone ? r.stored : r.first_invalid;
    for (std::size_t i = 0; rb != kNoHandle && i < r.stored; ++i) {
        u64 v = 0;
        read_at(rb, static_cast<u64>(i) * g_page, &v, sizeof v);
        if (i < limit) (v == pattern(i, new_salt) ? ok_before : lost_before)++;
        else if (v == pattern(i, new_salt)) ++new_after;
        else if (v == pattern(i, old_salt)) ++old_after;
        else if (v == 0) ++zero_after;
    }
    close_file(rb);
    j.num("readback_ok_before_fault", ok_before).num("readback_lost_before_fault", lost_before)
        .num("readback_new_after_fault", new_after).num("readback_old_after_fault", old_after)
        .num("readback_zero_after_fault", zero_after).num("free_after", free_bytes(o.dir));

    const char* outcome;
    if (fault && r.thrown) outcome = lost_before ? "fault_caught_with_loss" : "fault_caught";
    else if (fault) outcome = "fault_not_thrown";
    else if (!flushed || !synced) outcome = lost_before ? "error_at_flush_with_loss" : "error_at_flush";
    else if (lost_before) outcome = "silent_loss";
    else outcome = "no_exhaustion";
    return finish(j, outcome);
}

// alloc-timing: does a store through the mapping into a hole allocate at the store, or only at write-back?
int run_alloc_timing(const Options& o) {
    Json j;
    describe(j, o);
    const u64 size = (o.size_mib ? o.size_mib : 64) << 20;
    const std::string path = join(o.dir, "timing.bin");
    Handle h = open_file(path, true);
    if (h == kNoHandle) { j.num("error", last_error()); return finish(j, "open_failed"); }
    j.flag("sparse_flag", make_sparse(h));
    if (!set_length(h, size)) { j.num("error", last_error()); close_file(h); return finish(j, "create_failed"); }
    Mapping m;
    if (!map_shared(h, static_cast<std::size_t>(size), m)) { j.num("error", last_error()); return finish(j, "map_failed"); }
    const long long a0 = allocated_bytes(h, path);
    *reinterpret_cast<volatile u64*>(m.base + 3 * g_page) = pattern(3, 1);
    const long long a1 = allocated_bytes(h, path);
    const bool fl = flush_mapping(m);
    const long long a2 = allocated_bytes(h, path);
    sync_file(h);
    const long long a3 = allocated_bytes(h, path);
    u64 v = pattern(7, 1);
    write_at(h, 7 * static_cast<u64>(g_page), &v, sizeof v);
    const long long a4 = allocated_bytes(h, path);
    unmap(m);
    close_file(h);
    j.num("allocated_initial", a0).num("allocated_after_mapped_store", a1).flag("flush_ok", fl)
        .num("allocated_after_flush", a2).num("allocated_after_sync", a3).num("allocated_after_syscall_write", a4);
    const char* outcome = a1 > a0 ? "allocates_at_store" : (a2 > a0 || a3 > a0) ? "allocates_at_writeback" : "no_allocation_seen";
    return finish(j, outcome);
}

// commit-fail: a durable checkpoint (stores, then flush and sync, which must succeed), then a
// second transaction that runs out of space. Reports where the failure appears and whether a
// second sync after a failed one reports success. Leaves commit.bin for verify after a remount.
int run_commit_fail(const Options& o) {
    Json j;
    describe(j, o);
    const u64 size = (o.size_mib ? o.size_mib : 32) << 20;
    const std::size_t pages = static_cast<std::size_t>(size / g_page);
    const std::size_t durable = static_cast<std::size_t>(std::min<u64>(o.durable_pages, pages));
    const u64 salt = 0x3333;
    j.num("filled", fill_volume(o.dir, o.leave_kib >= 0 ? o.leave_kib * 1024 : 4 << 20));
    j.num("free_before", free_bytes(o.dir)).num("free_before_all", free_bytes_all(o.dir))
        .num("durable_pages", static_cast<long long>(durable)).num("pages", static_cast<long long>(pages));
    const std::string path = join(o.dir, "commit.bin");
    Handle h = open_file(path, true);
    if (h == kNoHandle) { j.num("error", last_error()); return finish(j, "open_failed"); }
    j.flag("sparse_flag", make_sparse(h));
    if (!set_length(h, size)) { j.num("error", last_error()); close_file(h); return finish(j, "create_failed"); }
    Mapping m;
    if (!map_shared(h, static_cast<std::size_t>(size), m)) { j.num("error", last_error()); return finish(j, "map_failed"); }
    arm(m, h, o.variant);

    StoreRun cp;
    try { store_loop(m, 0, durable, salt, 0, cp); } catch (const SpaceExhausted&) { cp.thrown = true; }
    const bool cp_flush = flush_mapping(m), cp_sync = sync_file(h);
    j.flag("checkpoint_fault", cp.thrown || g_fault.faults.load() > 0).flag("checkpoint_flush_ok", cp_flush)
        .flag("checkpoint_sync_ok", cp_sync);
    if (cp.thrown || !cp_flush || !cp_sync) { unmap(m); close_file(h); return finish(j, "checkpoint_failed"); }

    StoreRun r;
    try {
        store_loop(m, durable, pages, salt, 0, r);
    } catch (const SpaceExhausted& e) {
        r.thrown = true;
        r.thrown_at = e.page;
    }
    const bool fault = g_fault.faults.load() > 0;
    j.flag("fault_at_store", fault).flag("exception_thrown", r.thrown).num("pages_stored", static_cast<long long>(r.stored));
    if (fault)
        j.num("first_fault_page",
              static_cast<long long>((g_fault.first_address.load() - reinterpret_cast<std::uintptr_t>(m.base)) / g_page));
    const bool fl = flush_mapping(m);
    const long long fl_e = fl ? 0 : last_error();
    const bool s1 = sync_file(h);
    const long long s1_e = s1 ? 0 : last_error();
    const bool s2 = sync_file(h);
    const long long s2_e = s2 ? 0 : last_error();
    j.flag("flush_ok", fl).num("flush_error", fl_e).flag("sync_ok", s1).num("sync_error", s1_e)
        .flag("second_sync_ok", s2).num("second_sync_error", s2_e);
    unmap(m);
    close_file(h);
    const char* outcome;
    if (fault && r.thrown) outcome = "fault_caught";
    else if (fault) outcome = "fault_not_thrown";
    else if (!fl || !s1) outcome = s2 ? "error_at_sync_then_second_sync_ok" : "error_at_sync_repeated";
    else outcome = "no_exhaustion";
    return finish(j, outcome);
}

// verify: after the volume is remounted, checks that the checkpoint written by commit-fail is on disk.
int run_verify(const Options& o) {
    Json j;
    describe(j, o);
    const u64 size = (o.size_mib ? o.size_mib : 32) << 20;
    const std::size_t pages = static_cast<std::size_t>(size / g_page);
    const std::size_t durable = static_cast<std::size_t>(std::min<u64>(o.durable_pages, pages));
    const u64 salt = 0x3333;
    const std::string path = join(o.dir, "commit.bin");
    Handle h = open_file(path, false);
    if (h == kNoHandle) { j.num("error", last_error()); return finish(j, "file_missing"); }
    u64 first = 0;
    if (!read_at(h, 0, &first, sizeof first) && allocated_bytes(h, path) == 0) {
        close_file(h);  // commit-fail could not create the file (no sparse files here): nothing to verify
        return finish(j, "no_checkpoint_file");
    }
    long long ok = 0, bad = 0, later_present = 0, later_zero = 0, later_other = 0;
    for (std::size_t i = 0; i < pages; ++i) {
        u64 v = 0;
        read_at(h, static_cast<u64>(i) * g_page, &v, sizeof v);
        if (i < durable) (v == pattern(i, salt) ? ok : bad)++;
        else if (v == pattern(i, salt)) ++later_present;
        else if (v == 0) ++later_zero;
        else ++later_other;
    }
    j.num("checkpoint_ok", ok).num("checkpoint_bad", bad).num("later_pages_present", later_present)
        .num("later_pages_zero", later_zero).num("later_pages_other", later_other)
        .num("allocated", allocated_bytes(h, path));
    close_file(h);
    return finish(j, bad ? "checkpoint_damaged" : "checkpoint_intact");
}

#if !defined(_WIN32)
// swap-race: while one thread reads a page, another swaps it to private memory and back.
// Reports how often the reader saw anything other than the page's contents.
int run_swap_race(const Options& o) {
    Json j;
    describe(j, o);
    const std::string path = join(o.dir, "race.bin");
    Handle h = open_file(path, true);
    if (h == kNoHandle) { j.num("error", last_error()); return finish(j, "open_failed"); }
    std::vector<unsigned char> buf(4 * g_page, 0xAB);
    write_at(h, 0, buf.data(), buf.size());
    sync_file(h);
    Mapping m;
    if (!map_shared(h, buf.size(), m)) { j.num("error", last_error()); return finish(j, "map_failed"); }
    arm(m, h, Variant::none);
    char* target = m.base + g_page;
    u64 expected;
    std::memset(&expected, 0xAB, sizeof expected);
    bool all_clean = true;
    for (Variant v : {Variant::anon_copy, Variant::private_remap}) {
        g_variant = v;
        std::atomic<bool> stop{false};
        std::atomic<long long> bad{0}, reads{0};
        std::thread reader([&] {
            while (!stop.load(std::memory_order_relaxed)) {
                if (*reinterpret_cast<volatile u64*>(target) != expected) bad.fetch_add(1, std::memory_order_relaxed);
                reads.fetch_add(1, std::memory_order_relaxed);
            }
        });
        long long failures = 0;
        for (u64 it = 0; it < o.iterations; ++it) {
            if (!swap_page(target, false)) ++failures;
            if (mmap(target, g_page, PROT_READ | PROT_WRITE, MAP_FIXED | MAP_SHARED, h, static_cast<off_t>(g_page)) == MAP_FAILED)
                ++failures;
        }
        stop = true;
        reader.join();
        const char* name = v == Variant::anon_copy ? "anon_copy" : "private_remap";
        j.num((std::string(name) + "_wrong_reads").c_str(), bad.load())
            .num((std::string(name) + "_reads").c_str(), reads.load())
            .num((std::string(name) + "_failures").c_str(), failures);
        if (bad.load() || failures) all_clean = false;
    }
    j.num("iterations", static_cast<long long>(o.iterations));
    unmap(m);
    close_file(h);
    return finish(j, all_clean ? "no_wrong_reads" : "wrong_reads_seen");
}

// read-fault: a read beyond end of file, outside any store, must not be swallowed.
// Expected: the process ends with SIGBUS; the driver records the exit status.
int run_read_fault(const Options& o) {
    Json start;
    start.str("event", "start").str("scenario", o.scenario).str("label", o.label).str("os", os_name()).str("fs", fs_name(o.dir));
    start.emit();
    const std::string path = join(o.dir, "readfault.bin");
    Handle h = open_file(path, true);
    std::vector<unsigned char> buf(2 * g_page, 0xCD);
    write_at(h, 0, buf.data(), buf.size());
    Mapping m;
    if (!map_shared(h, buf.size(), m)) { Json j; describe(j, o); j.num("error", last_error()); return finish(j, "map_failed"); }
    arm(m, h, Variant::anon_copy);
    set_length(h, g_page);  // the mapping's second page is now beyond end of file
    volatile u64 v = *reinterpret_cast<volatile u64*>(m.base + g_page);
    (void)v;
    Json j;
    describe(j, o);
    j.num("declined", g_fault.declined.load());
    return finish(j, "read_fault_swallowed");
}
#endif

Variant parse_variant(const std::string& s) {
#if defined(_WIN32)
    if (s == "default" || s == "seh") return Variant::seh;
    if (s == "translator") return Variant::translator;
#else
    if (s == "default" || s == "anon-copy") return Variant::anon_copy;
    if (s == "private-remap") return Variant::private_remap;
#endif
    if (s == "none") return Variant::none;
    throw std::invalid_argument("variant not available on this platform: " + s);
}

int usage() {
    std::fprintf(stderr,
                 "usage: probe <scenario> --dir <dir> [--label L] [--variant V] [--size-mib N] [--leave-kib N]\n"
                 "             [--after-fault N] [--sleep S] [--clone 0|1] [--iterations N]\n"
                 "             [--durable-pages N]\n"
                 "scenarios: alloc-timing sparse-fill overwrite commit-fail verify swap-race read-fault\n"
                 "variants:  POSIX anon-copy (default), private-remap, none\n"
                 "           Windows seh (default), translator (probe_eha only), none\n");
    return 2;
}

}  // namespace

int main(int argc, char** argv) {
#if defined(_WIN32)
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
#endif
    if (argc < 2) return usage();
    Options o;
    o.scenario = argv[1];
    for (int i = 2; i + 1 < argc; i += 2) {
        std::string k = argv[i], v = argv[i + 1];
        if (k == "--dir") o.dir = v;
        else if (k == "--label") o.label = v;
        else if (k == "--variant") o.variant_name = v;
        else if (k == "--size-mib") o.size_mib = std::strtoull(v.c_str(), nullptr, 10);
        else if (k == "--leave-kib") o.leave_kib = std::strtoll(v.c_str(), nullptr, 10);
        else if (k == "--after-fault") o.after_fault = std::strtoull(v.c_str(), nullptr, 10);
        else if (k == "--sleep") o.sleep_s = static_cast<unsigned>(std::strtoul(v.c_str(), nullptr, 10));
        else if (k == "--clone") o.clone = v == "1";
        else if (k == "--iterations") o.iterations = std::strtoull(v.c_str(), nullptr, 10);
        else if (k == "--durable-pages") o.durable_pages = std::strtoull(v.c_str(), nullptr, 10);
        else return usage();
    }
    if (o.dir.empty()) return usage();
    g_page = page_size();
    try {
        o.variant = parse_variant(o.variant_name);
        if (o.scenario == "alloc-timing") return run_alloc_timing(o);
        if (o.scenario == "sparse-fill") return run_store(o, false);
        if (o.scenario == "overwrite") return run_store(o, true);
        if (o.scenario == "commit-fail") return run_commit_fail(o);
        if (o.scenario == "verify") return run_verify(o);
#if !defined(_WIN32)
        if (o.scenario == "swap-race") return run_swap_race(o);
        if (o.scenario == "read-fault") return run_read_fault(o);
#else
        if (o.scenario == "swap-race" || o.scenario == "read-fault") {
            Json j;
            describe(j, o);
            return finish(j, "not_applicable");
        }
#endif
    } catch (const std::exception& e) {
        Json j;
        describe(j, o);
        j.str("error_text", e.what());
        return finish(j, "probe_error");
    }
    return usage();
}
