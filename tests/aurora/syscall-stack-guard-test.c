/* SPDX-License-Identifier: MIT
 *
 * Host-runnable regression test for ntdll Unix syscall stack sizing,
 * THP suppression (MADV_NOHUGEPAGE), ARM64EC ChpeV2CpuAreaInfo alloc/free,
 * and host-page-sized kernel_stack_guard_size (4 KiB, 16 KiB, and 64 KiB).
 */
#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

typedef uint8_t BYTE;
typedef int BOOL;
typedef uint32_t NTSTATUS;
typedef uint32_t ULONG;
typedef uintptr_t ULONG_PTR;
typedef uintptr_t UINT_PTR;
typedef uint64_t ULONG64;
typedef size_t SIZE_T;
typedef unsigned long long ULONGLONG;
typedef void *HANDLE;

#define TRUE 1
#define FALSE 0
#define STATUS_SUCCESS 0
#define STATUS_FREE_VM_NOT_AT_BASE 0xc000009fU
#define MEM_RELEASE 0x8000

#define max(a, b) (((a) > (b)) ? (a) : (b))
#define ROUND_ADDR(addr, mask) ((void *)((UINT_PTR)(addr) & ~(UINT_PTR)(mask)))
#define ROUND_SIZE(addr, size, mask) \
    (((SIZE_T)(size) + ((UINT_PTR)(addr) & (mask)) + (mask)) & ~(SIZE_T)(mask))

#define VPROT_READ       0x01
#define VPROT_WRITE      0x02
#define VPROT_EXEC       0x04
#define VPROT_WRITECOPY  0x08
#define VPROT_GUARD      0x10
#define VPROT_COMMITTED  0x20
#define VPROT_WRITEWATCH 0x40

static const SIZE_T page_size = 0x1000;
static const unsigned int page_shift = 12;
static const UINT_PTR granularity_mask = 0xffff;
static const ULONG_PTR limit_4g = (ULONG_PTR)((ULONGLONG)1 << 32);

static UINT_PTR host_page_size = 0x1000;
static UINT_PTR host_page_mask = 0xfff;
SIZE_T kernel_stack_guard_size = 0x1000;

struct ntdll_thread_data
{
    void *kernel_stack;
};

static struct ntdll_thread_data mock_thread_data;
static struct ntdll_thread_data *ntdll_get_thread_data(void)
{
    return &mock_thread_data;
}

typedef struct _INITIAL_TEB
{
    void *OldStackBase;
    void *OldStackLimit;
    void *StackBase;
    void *StackLimit;
    void *DeallocationStack;
} INITIAL_TEB;

typedef struct _ARM64EC_NT_CONTEXT
{
    unsigned char raw[0x4d0];
} ARM64EC_NT_CONTEXT;

typedef struct _CHPE_V2_CPU_AREA_INFO
{
    unsigned char       InSimulation;
    unsigned char       InSyscallCallback;
    ULONG64             EmulatorStackBase;
    ULONG64             EmulatorStackLimit;
    ARM64EC_NT_CONTEXT *ContextAmd64;
    ULONG              *SuspendDoorbell;
    ULONG64             LoadingModuleModflag;
    void               *EmulatorData[4];
    ULONG64             EmulatorDataInline;
} CHPE_V2_CPU_AREA_INFO;

typedef struct _TEB
{
    CHPE_V2_CPU_AREA_INFO *ChpeV2CpuAreaInfo;
} TEB;

struct file_view
{
    void *base;
    size_t size;
};

static struct
{
    SIZE_T MaximumStackSize;
    SIZE_T CommittedStackSize;
} main_image_info = { 0x100000, 0x10000 };

static pthread_mutex_t virtual_mutex = PTHREAD_MUTEX_INITIALIZER;
static void server_enter_uninterrupted_section( pthread_mutex_t *m, sigset_t *s ) { (void)m; (void)s; }
static void server_leave_uninterrupted_section( pthread_mutex_t *m, sigset_t *s ) { (void)m; (void)s; }
#define VIRTUAL_DEBUG_DUMP_VIEW(v) do { (void)(v); } while (0)

/* Simulated per-4K-page vprot table + recorded mprotect/madvise calls */
#define MAX_SIM_PAGES (16384) /* 64 MiB */
static BYTE sim_vprot[MAX_SIM_PAGES];
static char *sim_base;
static size_t sim_size;
static struct file_view sim_view;
static int sim_view_allocated;
static int sim_use_real_backing;

struct mprotect_record
{
    void *addr;
    size_t size;
    int prot;
};
static struct mprotect_record mprotect_log[16];
static int mprotect_log_count;

struct madvise_record
{
    void *addr;
    size_t size;
    int advice;
};
static struct madvise_record madvise_log[16];
static int madvise_log_count;

static int sim_madvise( void *addr, size_t len, int advice )
{
    assert( madvise_log_count < 16 );
    madvise_log[madvise_log_count++] = (struct madvise_record){ addr, len, advice };
    return 0;
}

static NTSTATUS map_view( struct file_view **view_ret, void *base, size_t size, int top_down,
                          unsigned int vprot, ULONG_PTR limit_low, ULONG_PTR limit_high,
                          unsigned int align )
{
    size_t pages = size >> page_shift;
    (void)base; (void)top_down; (void)limit_low; (void)limit_high; (void)align;
    assert( pages <= MAX_SIM_PAGES );
    if (sim_use_real_backing)
    {
        /* Backed by real 64 KiB-aligned memory (matching Wine's granularity_mask)
         * so ARM64EC cpu_area writes actually execute. */
        const size_t align = 0x10000;
        char *raw = mmap( NULL, size + align, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0 );
        uintptr_t start, aligned;
        size_t prefix, suffix;
        assert( raw != MAP_FAILED );
        start = (uintptr_t)raw;
        aligned = (start + align - 1) & ~(align - 1);
        prefix = aligned - start;
        suffix = align - prefix;
        if (prefix) assert( munmap( raw, prefix ) == 0 );
        if (suffix) assert( munmap( (char *)aligned + size, suffix ) == 0 );
        sim_base = (char *)aligned;
    }
    else
    {
        sim_base = (char *)0x100000000ULL; /* 64 KiB aligned */
    }
    sim_size = size;
    memset( sim_vprot, (BYTE)vprot, pages );
    sim_view.base = sim_base;
    sim_view.size = size;
    sim_view_allocated = 1;
    *view_ret = &sim_view;
    mprotect_log_count = 0;
    madvise_log_count = 0;
    return STATUS_SUCCESS;
}

static void set_page_vprot( const void *addr, size_t size, BYTE vprot )
{
    size_t off = (size_t)((const char *)addr - sim_base);
    size_t start = off >> page_shift;
    size_t count = size >> page_shift;
    assert( start + count <= (sim_size >> page_shift) );
    memset( sim_vprot + start, vprot, count );
}

static BYTE get_host_page_vprot( const void *addr )
{
    size_t off = (size_t)((const char *)ROUND_ADDR( addr, host_page_mask ) - sim_base);
    size_t idx = off >> page_shift;
    BYTE vprot = 0;
    size_t i;
    for (i = 0; i < host_page_size / page_size; i++) vprot |= sim_vprot[idx + i];
    return vprot;
}

#include "unix_private_extract.inc"
#include "get_unix_prot.inc"

static int mprotect_range( void *base, size_t size, BYTE set, BYTE clear )
{
    size_t i, count;
    char *addr = ROUND_ADDR( base, host_page_mask );
    int prot, next;
    BYTE vprot;

    size = ROUND_SIZE( base, size, host_page_mask );
    vprot = get_host_page_vprot( addr );
    prot = get_unix_prot( (vprot & ~clear) | set );
    for (count = i = 1; i < size / host_page_size; i++, count++)
    {
        vprot = get_host_page_vprot( addr + count * host_page_size );
        next = get_unix_prot( (vprot & ~clear) | set );
        if (next == prot) continue;
        assert( mprotect_log_count < 16 );
        mprotect_log[mprotect_log_count++] = (struct mprotect_record){ addr, count * host_page_size, prot };
        addr += count * host_page_size;
        prot = next;
        count = 0;
    }
    assert( mprotect_log_count < 16 );
    mprotect_log[mprotect_log_count++] = (struct mprotect_record){ addr, count * host_page_size, prot };
    return 0;
}

/* Intercept madvise() inside the extracted virtual_alloc_thread_stack() */
#define madvise sim_madvise
#include "virtual_alloc_thread_stack.inc"
#undef madvise

/* Helpers for extracted ARM64EC setup (thread.c) and free (virtual.c) blocks */
static BOOL is_arm64ec( void ) { return TRUE; }
static HANDLE GetCurrentProcess( void ) { return (HANDLE)(uintptr_t)-1; }

static NTSTATUS last_free_status;
static void *last_free_addr;
static NTSTATUS NtFreeVirtualMemory( HANDLE process, void **addr_ptr, SIZE_T *size_ptr, ULONG type )
{
    void *base = ROUND_ADDR( *addr_ptr, page_size - 1 );
    (void)process;
    assert( type == MEM_RELEASE );
    last_free_addr = base;
    /* Mirror virtual.c:6327: MEM_RELEASE with size == 0 requires exact view->base! */
    if (!*size_ptr && base != sim_view.base)
    {
        last_free_status = STATUS_FREE_VM_NOT_AT_BASE;
        return STATUS_FREE_VM_NOT_AT_BASE;
    }
    if (sim_use_real_backing && sim_view_allocated)
        assert( munmap( sim_view.base, sim_view.size ) == 0 );
    sim_view_allocated = 0;
    last_free_status = STATUS_SUCCESS;
    return STATUS_SUCCESS;
}

static NTSTATUS run_extracted_arm64ec_setup( TEB *teb )
{
    INITIAL_TEB stack;
    NTSTATUS status = STATUS_SUCCESS;
#include "thread_arm64ec_setup.inc"
    return status;
}

static void run_extracted_arm64ec_free( TEB *teb )
{
    void *ptr;
    SIZE_T size;
#include "virtual_free_chpev2.inc"
}

static void run_extracted_virtual_init_guard( void )
{
#include "virtual_init_guard.inc"
}

/* Mock Wine logging macros for loader.c extraction */
static int err_log_count;
static int warn_log_count;
static char log_sink[256];
static const char *debugstr_a( const char *s ) { return s ? s : "(null)"; }
#define ERR(...)  do { err_log_count++; snprintf(log_sink, sizeof(log_sink), __VA_ARGS__); } while (0)
#define WARN(...) do { warn_log_count++; snprintf(log_sink, sizeof(log_sink), __VA_ARGS__); } while (0)

#include "loader_stack_size.inc"

static void run_loader_env_parse( const char *sgi )
{
    const char *env_str;
    err_log_count = 0;
    warn_log_count = 0;
    kernel_stack_size = DEFAULT_KERNEL_STACK_SIZE;
#include "loader_env_parse.inc"
}

static void check_virtual_guard_for_page_size( UINT_PTR hps )
{
    INITIAL_TEB stack;
    NTSTATUS st;
    SIZE_T subpages, i;
    char *base;
    TEB teb;

    host_page_size = hps;
    host_page_mask = hps - 1;
    kernel_stack_guard_size = 0;
    run_extracted_virtual_init_guard();
    assert( kernel_stack_guard_size == max( page_size, (SIZE_T)host_page_size ) );

    sim_use_real_backing = 0;
    st = virtual_alloc_thread_stack( &stack, limit_4g, 0,
                                     DEFAULT_KERNEL_STACK_SIZE, DEFAULT_KERNEL_STACK_SIZE, FALSE );
    assert( st == STATUS_SUCCESS );

    base = stack.DeallocationStack;
    assert( base == sim_base );
    assert( (char *)stack.StackBase == base + DEFAULT_KERNEL_STACK_SIZE );
    assert( (char *)stack.StackLimit == base + kernel_stack_guard_size );

    /* All 4K subpages in the bottom host page must be strictly COMMITTED|READ (no WRITE). */
    subpages = host_page_size / page_size;
    for (i = 0; i < subpages; i++)
        assert( sim_vprot[i] == (VPROT_COMMITTED | VPROT_READ) );

    /* The very next 4K page above the guard must remain writable. */
    assert( sim_vprot[subpages] == (VPROT_COMMITTED | VPROT_READ | VPROT_WRITE) );

    /* The host-page mprotect call must cover the full host page with PROT_READ (never PROT_WRITE). */
    assert( mprotect_log_count == 1 );
    assert( mprotect_log[0].addr == base );
    assert( mprotect_log[0].size == host_page_size );
    assert( mprotect_log[0].prot == PROT_READ );
    assert( (mprotect_log[0].prot & PROT_WRITE) == 0 );

#ifdef MADV_NOHUGEPAGE
    /* Kernel stack mapping must request MADV_NOHUGEPAGE before being touched. */
    assert( madvise_log_count == 1 );
    assert( madvise_log[0].addr == base );
    assert( madvise_log[0].size == DEFAULT_KERNEL_STACK_SIZE );
    assert( madvise_log[0].advice == MADV_NOHUGEPAGE );
#endif

    /* Contrast check: if only 4 KiB had been set on a >4 KiB host page, PROT_WRITE would leak! */
    if (hps > 0x1000)
    {
        memset( sim_vprot, VPROT_READ | VPROT_WRITE | VPROT_COMMITTED, subpages );
        set_page_vprot( base, 0x1000, VPROT_COMMITTED | VPROT_READ );
        assert( (get_unix_prot( get_host_page_vprot( base ) ) & PROT_WRITE) != 0 );
    }

    /* Check is_inside_syscall_stack_guard() across the entire host-page guard range. */
    mock_thread_data.kernel_stack = base;
    assert( !is_inside_syscall_stack_guard( base - 1 ) );
    assert( is_inside_syscall_stack_guard( base ) );
    assert( is_inside_syscall_stack_guard( base + 0x1000 - 1 ) );
    if (hps >= 0x4000)
    {
        assert( is_inside_syscall_stack_guard( base + 0x1000 ) );
        assert( is_inside_syscall_stack_guard( base + 0x2000 ) );
        assert( is_inside_syscall_stack_guard( base + hps - 1 ) );
    }
    assert( !is_inside_syscall_stack_guard( base + hps ) );

    /* Check get_min_kernel_stack() leaves 8 KiB headroom above the guard page. */
    assert( get_min_kernel_stack() == kernel_stack_guard_size + 0x2000 );
    assert( get_min_kernel_stack() > kernel_stack_guard_size );
    /* Verify KeUserModeCallback overflow check fires inside guard and inside headroom, not above. */
    assert( (base + get_min_kernel_stack() > base + kernel_stack_guard_size) );
    assert( (base + get_min_kernel_stack() > base + kernel_stack_guard_size + 0x1fff) );
    assert( !(base + get_min_kernel_stack() > base + kernel_stack_guard_size + 0x2000) );

    /* Non-tautological ARM64EC test using extracted thread.c setup + virtual.c free blocks! */
    sim_use_real_backing = 1;
    memset( &teb, 0, sizeof(teb) );
    st = run_extracted_arm64ec_setup( &teb );
    assert( st == STATUS_SUCCESS );
    assert( teb.ChpeV2CpuAreaInfo != NULL );
    assert( (char *)teb.ChpeV2CpuAreaInfo == sim_base + kernel_stack_guard_size );
    assert( teb.ChpeV2CpuAreaInfo->EmulatorStackBase == (ULONG_PTR)(sim_base + sim_size) );
    assert( teb.ChpeV2CpuAreaInfo->EmulatorStackLimit == (ULONG_PTR)(sim_base + kernel_stack_guard_size + page_size) );
    assert( teb.ChpeV2CpuAreaInfo->EmulatorStackLimit >=
            (ULONG_PTR)teb.ChpeV2CpuAreaInfo + sizeof(CHPE_V2_CPU_AREA_INFO) );

    last_free_status = 0xdeadbeefU;
    last_free_addr = NULL;
    run_extracted_arm64ec_free( &teb );
    assert( last_free_status == STATUS_SUCCESS );
    assert( last_free_addr == sim_base );
    assert( sim_view_allocated == 0 );
    sim_use_real_backing = 0;
}

static void check_loader_stack_sizes( void )
{
#ifdef _WIN64
    assert( DEFAULT_KERNEL_STACK_SIZE == 0x400000 );
    assert( MAX_KERNEL_STACK_SIZE == 0x4000000 );
#else
    assert( DEFAULT_KERNEL_STACK_SIZE == 0x100000 );
    assert( MAX_KERNEL_STACK_SIZE == 0x1000000 );
#endif

    /* Test under 4 KiB, 16 KiB, and 64 KiB guard sizes. */
    static const SIZE_T guards[] = { 0x1000, 0x4000, 0x10000 };
    size_t g;
    for (g = 0; g < sizeof(guards) / sizeof(guards[0]); g++)
    {
        kernel_stack_guard_size = guards[g];

        unsetenv( "WINE_KERNEL_STACK_SIZE" );
        run_loader_env_parse( NULL );
        assert( kernel_stack_size == DEFAULT_KERNEL_STACK_SIZE );
        assert( err_log_count == 0 );
        assert( warn_log_count == 0 );

        /* Explicit valid overrides */
        setenv( "WINE_KERNEL_STACK_SIZE", "1024", 1 );
        run_loader_env_parse( NULL );
        assert( kernel_stack_size == 0x100000 );
#ifdef _WIN64
        assert( err_log_count == 1 );
#else
        assert( err_log_count == 0 );
#endif

        setenv( "WINE_KERNEL_STACK_SIZE", "8192", 1 );
        run_loader_env_parse( NULL );
        assert( kernel_stack_size == 0x800000 );
        assert( err_log_count == 1 );

        /* Unaligned KiB value rounds up to kernel_stack_guard_size */
        setenv( "WINE_KERNEL_STACK_SIZE", "2049", 1 );
        run_loader_env_parse( NULL );
        assert( (kernel_stack_size & (kernel_stack_guard_size - 1)) == 0 );
        assert( kernel_stack_size >= 2049 * 1024 );
        assert( kernel_stack_size < 2049 * 1024 + kernel_stack_guard_size );

        /* Too small clamps to min_size (>= 128 KiB and >= PTHREAD_STACK_MIN) */
        setenv( "WINE_KERNEL_STACK_SIZE", "1", 1 );
        run_loader_env_parse( NULL );
        assert( kernel_stack_size >= 0x20000 );
        assert( kernel_stack_size >= kernel_stack_guard_size + 0x10000 );
#ifdef PTHREAD_STACK_MIN
        assert( kernel_stack_size >= (SIZE_T)PTHREAD_STACK_MIN );
#endif
        assert( (kernel_stack_size & (kernel_stack_guard_size - 1)) == 0 );

        /* Huge / overflow clamps to MAX_KERNEL_STACK_SIZE */
        setenv( "WINE_KERNEL_STACK_SIZE", "99999999999999999999999999", 1 );
        run_loader_env_parse( NULL );
        assert( kernel_stack_size == MAX_KERNEL_STACK_SIZE );

        /* Invalid values are ignored safely */
        static const char *const bad_vals[] = { "", "0", "-1", "-999999999999999999999", "4096abc", "abc" };
        size_t b;
        for (b = 0; b < sizeof(bad_vals) / sizeof(bad_vals[0]); b++)
        {
            setenv( "WINE_KERNEL_STACK_SIZE", bad_vals[b], 1 );
            run_loader_env_parse( NULL );
            assert( kernel_stack_size == DEFAULT_KERNEL_STACK_SIZE );
            assert( warn_log_count == 1 );
            assert( err_log_count == 0 );
        }

        /* SteamGameId=702700 hack stays valid & aligned to kernel_stack_guard_size */
        unsetenv( "WINE_KERNEL_STACK_SIZE" );
        run_loader_env_parse( "702700" );
        assert( (kernel_stack_size & (kernel_stack_guard_size - 1)) == 0 );
        if (kernel_stack_guard_size == 0x1000)
            assert( kernel_stack_size == 200 * 1024 );
        else if (kernel_stack_guard_size == 0x4000)
            assert( kernel_stack_size == 208 * 1024 );
        else if (kernel_stack_guard_size == 0x10000)
            assert( kernel_stack_size == 256 * 1024 );
    }
    unsetenv( "WINE_KERNEL_STACK_SIZE" );
}

/* Real-memory SIGSEGV fault test on a host-page-aligned (>= 16 KiB) read-only guard page */
static sigjmp_buf fault_jmp;
static void *fault_addr;

static void test_segv_handler( int sig, siginfo_t *info, void *uctx )
{
    (void)sig; (void)uctx;
    fault_addr = info->si_addr;
    siglongjmp( fault_jmp, 1 );
}

static void check_real_guard_fault( void )
{
    const size_t ps = (size_t)sysconf( _SC_PAGESIZE );
    const size_t guard = max( (size_t)0x4000, ps ); /* >= 16 KiB and >= host page size */
    const size_t total = 0x400000;                  /* 4 MiB stack */
    char *mem;
    struct sigaction sa, old_sa;
    const size_t probe_offsets[] = { 0, 0x1000, 0x2000, guard - 1 };
    size_t i;

    mem = mmap( NULL, total, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0 );
    assert( mem != MAP_FAILED );
    assert( mprotect( mem, guard, PROT_READ ) == 0 );

    kernel_stack_guard_size = guard;
    mock_thread_data.kernel_stack = mem;

    memset( &sa, 0, sizeof(sa) );
    sa.sa_sigaction = test_segv_handler;
    sa.sa_flags = SA_SIGINFO;
    assert( sigaction( SIGSEGV, &sa, &old_sa ) == 0 );

    /* Writing just above the guard must succeed. */
    mem[guard] = 0x42;
    assert( mem[guard] == 0x42 );

    /* Writing anywhere inside the guard must fault cleanly and match is_inside_syscall_stack_guard(). */
    for (i = 0; i < sizeof(probe_offsets) / sizeof(probe_offsets[0]); i++)
    {
        volatile char *p = mem + probe_offsets[i];
        fault_addr = NULL;
        if (sigsetjmp( fault_jmp, 1 ) == 0)
        {
            *p = 0x55;
            assert( !"expected SIGSEGV on write to guard page" );
        }
        assert( fault_addr == (void *)p );
        assert( is_inside_syscall_stack_guard( (const char *)fault_addr ) );
    }

    assert( sigaction( SIGSEGV, &old_sa, NULL ) == 0 );
    assert( munmap( mem, total ) == 0 );
}

/* Real pthread tests: 2 MiB-aligned THP control vs MADV_NOHUGEPAGE + 1.28 MiB deep stack */
struct stack_thread_arg
{
    int deep;
    volatile uint64_t sink;
    uintptr_t top_sp;
    uintptr_t min_sp;
};

__attribute__((noinline))
static uint64_t recurse_stack( int depth, struct stack_thread_arg *a )
{
    volatile unsigned char buf[16384];
    uintptr_t here = (uintptr_t)&buf[0];
    uint64_t sub = 0;
    size_t off;

    if (!a->top_sp || here > a->top_sp) a->top_sp = here;
    if (!a->min_sp || here < a->min_sp) a->min_sp = here;

    for (off = 0; off < sizeof(buf); off += 4096)
        buf[off] = (unsigned char)(depth ^ (int)(off >> 12));
    buf[sizeof(buf) - 1] = (unsigned char)(depth ^ 0xa5);
    if (depth > 1)
        sub = recurse_stack( depth - 1, a );
    /* Read buf AFTER recursion so every frame stays live simultaneously. */
    return sub + buf[0] + buf[sizeof(buf) - 1];
}

static void *stack_worker( void *arg )
{
    struct stack_thread_arg *a = arg;
    if (a->deep)
        a->sink = recurse_stack( 80, a ); /* 80 * 16 KiB = 1.28 MiB > 1 MiB */
    else
        a->sink = 1;
    return NULL;
}

static size_t count_resident_pages( void *base, size_t len )
{
    long ps = sysconf( _SC_PAGESIZE );
    size_t npages = (len + (size_t)ps - 1) / (size_t)ps;
    unsigned char *vec = calloc( npages, 1 );
    size_t resident = 0, i;
    assert( vec != NULL );
    assert( mincore( base, len, vec ) == 0 );
    for (i = 0; i < npages; i++)
        if (vec[i] & 1) resident++;
    free( vec );
    return resident;
}

/* Check whether the VMA covering `addr` carries a given VmFlags token (e.g. "nh"). */
static int vma_has_flag( const void *addr, const char *flag )
{
    FILE *f = fopen( "/proc/self/smaps", "r" );
    char line[512];
    uintptr_t target = (uintptr_t)addr;
    int in_vma = 0, found = 0;

    if (!f) return -1;
    while (fgets( line, sizeof(line), f ))
    {
        unsigned long long start, end;
        if (sscanf( line, "%llx-%llx ", &start, &end ) == 2)
        {
            in_vma = (target >= (uintptr_t)start && target < (uintptr_t)end);
        }
        else if (in_vma && strncmp( line, "VmFlags:", 8 ) == 0)
        {
            char *tok, *save = NULL;
            for (tok = strtok_r( line + 8, " \t\r\n", &save ); tok;
                 tok = strtok_r( NULL, " \t\r\n", &save ))
            {
                if (strcmp( tok, flag ) == 0) { found = 1; break; }
            }
            break;
        }
    }
    fclose( f );
    return found;
}

/* Allocate a mapping whose base AND top are strictly 2 MiB-aligned (worst case for THP). */
static char *alloc_2m_aligned_stack( size_t size )
{
    const size_t align = 2 * 1024 * 1024;
    char *raw = mmap( NULL, size + align, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0 );
    uintptr_t start, aligned;
    size_t prefix, suffix;

    assert( raw != MAP_FAILED );
    start = (uintptr_t)raw;
    aligned = (start + align - 1) & ~(align - 1);
    prefix = aligned - start;
    suffix = align - prefix;
    if (prefix) assert( munmap( raw, prefix ) == 0 );
    if (suffix) assert( munmap( (char *)aligned + size, suffix ) == 0 );
    return (char *)aligned;
}

static void check_real_pthread_4m_stack( void )
{
    const size_t stack_1m = 0x100000; /* 1 MiB */
    const size_t stack_4m = 0x400000; /* 4 MiB */
    const size_t ps = (size_t)sysconf( _SC_PAGESIZE );
    const size_t guard = max( (size_t)0x4000, ps );
    char *mem;
    pthread_attr_t attr;
    pthread_t th;
    struct stack_thread_arg arg;
    size_t shallow_1m_rss, shallow_4m_nohp_rss, shallow_4m_hp_rss = 0, deep_rss;

    /* 1a. Baseline shallow thread on 1 MiB stack. */
    mem = mmap( NULL, stack_1m, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0 );
    assert( mem != MAP_FAILED );
#ifdef MADV_NOHUGEPAGE
    madvise( mem, stack_1m, MADV_NOHUGEPAGE );
#endif
    assert( mprotect( mem, guard, PROT_READ ) == 0 );
    assert( pthread_attr_init( &attr ) == 0 );
    assert( pthread_attr_setstack( &attr, mem, stack_1m ) == 0 );
    assert( pthread_attr_setguardsize( &attr, 0 ) == 0 );
    memset( &arg, 0, sizeof(arg) );
    assert( pthread_create( &th, &attr, stack_worker, &arg ) == 0 );
    assert( pthread_join( th, NULL ) == 0 );
    assert( arg.sink == 1 );
    shallow_1m_rss = count_resident_pages( mem, stack_1m ) * ps;
    assert( pthread_attr_destroy( &attr ) == 0 );
    assert( munmap( mem, stack_1m ) == 0 );

    /* 1b. 2 MiB-aligned 4 MiB stack WITH MADV_NOHUGEPAGE: zero extra RSS regardless of THP mode. */
    mem = alloc_2m_aligned_stack( stack_4m );
#ifdef MADV_NOHUGEPAGE
    {
        int nohp_ok = (madvise( mem, stack_4m, MADV_NOHUGEPAGE ) == 0);
        assert( nohp_ok || errno == EINVAL );
        assert( mprotect( mem, guard, PROT_READ ) == 0 );
        if (nohp_ok)
        {
            /* Verify VM_NOHUGEPAGE ("nh") survives mprotect() VMA splitting. */
            assert( vma_has_flag( mem + guard, "nh" ) == 1 );
            assert( vma_has_flag( mem + stack_4m - ps, "nh" ) == 1 );
        }
    }
#else
    assert( mprotect( mem, guard, PROT_READ ) == 0 );
#endif
    assert( pthread_attr_init( &attr ) == 0 );
    assert( pthread_attr_setstack( &attr, mem, stack_4m ) == 0 );
    assert( pthread_attr_setguardsize( &attr, 0 ) == 0 );
    memset( &arg, 0, sizeof(arg) );
    assert( pthread_create( &th, &attr, stack_worker, &arg ) == 0 );
    assert( pthread_join( th, NULL ) == 0 );
    assert( arg.sink == 1 );
    shallow_4m_nohp_rss = count_resident_pages( mem, stack_4m ) * ps;
    assert( shallow_4m_nohp_rss < 256 * 1024 );
    assert( shallow_4m_nohp_rss <= shallow_1m_rss + ps );
    assert( pthread_attr_destroy( &attr ) == 0 );
    assert( munmap( mem, stack_4m ) == 0 );

#ifdef MADV_HUGEPAGE
    /* 1c. Control: 2 MiB-aligned 4 MiB stack WITH MADV_HUGEPAGE (demonstrates THP inflation). */
    mem = alloc_2m_aligned_stack( stack_4m );
    madvise( mem, stack_4m, MADV_HUGEPAGE );
    assert( mprotect( mem, guard, PROT_READ ) == 0 );
    assert( pthread_attr_init( &attr ) == 0 );
    assert( pthread_attr_setstack( &attr, mem, stack_4m ) == 0 );
    assert( pthread_attr_setguardsize( &attr, 0 ) == 0 );
    memset( &arg, 0, sizeof(arg) );
    assert( pthread_create( &th, &attr, stack_worker, &arg ) == 0 );
    assert( pthread_join( th, NULL ) == 0 );
    shallow_4m_hp_rss = count_resident_pages( mem, stack_4m ) * ps;
    assert( pthread_attr_destroy( &attr ) == 0 );
    assert( munmap( mem, stack_4m ) == 0 );
#endif

    /* 2. Deep >1.2 MiB Unix call stack succeeds cleanly on 4 MiB MADV_NOHUGEPAGE stack. */
    mem = alloc_2m_aligned_stack( stack_4m );
#ifdef MADV_NOHUGEPAGE
    assert( madvise( mem, stack_4m, MADV_NOHUGEPAGE ) == 0 || errno == EINVAL );
#endif
    assert( mprotect( mem, guard, PROT_READ ) == 0 );
    assert( pthread_attr_init( &attr ) == 0 );
    assert( pthread_attr_setstack( &attr, mem, stack_4m ) == 0 );
    assert( pthread_attr_setguardsize( &attr, 0 ) == 0 );
    memset( &arg, 0, sizeof(arg) );
    arg.deep = 1;
    assert( pthread_create( &th, &attr, stack_worker, &arg ) == 0 );
    assert( pthread_join( th, NULL ) == 0 );
    assert( arg.sink != 0 );
    assert( arg.top_sp > arg.min_sp );
    assert( (arg.top_sp - arg.min_sp) >= 1200 * 1024 );

    deep_rss = count_resident_pages( mem, stack_4m ) * ps;
    assert( deep_rss >= 1200 * 1024 );
    assert( deep_rss < 2048 * 1024 );

    assert( pthread_attr_destroy( &attr ) == 0 );
    assert( munmap( mem, stack_4m ) == 0 );

    printf( "  [_WIN64=%d] shallow_1m=%zu KiB, shallow_4m_nohp=%zu KiB, shallow_4m_hp_ctrl=%zu KiB, deep_1.28M=%zu KiB\n",
#ifdef _WIN64
            1,
#else
            0,
#endif
            shallow_1m_rss / 1024, shallow_4m_nohp_rss / 1024, shallow_4m_hp_rss / 1024, deep_rss / 1024 );
}

int main( void )
{
    check_virtual_guard_for_page_size( 0x1000 );
    check_virtual_guard_for_page_size( 0x4000 );
    check_virtual_guard_for_page_size( 0x10000 );
    check_loader_stack_sizes();
    check_real_guard_fault();
    check_real_pthread_4m_stack();
    printf( "PASS: syscall-stack-guard-test (_WIN64=%d)\n",
#ifdef _WIN64
            1
#else
            0
#endif
    );
    return 0;
}
