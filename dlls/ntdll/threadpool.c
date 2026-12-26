/*
 * Thread pooling
 *
 * Copyright (c) 2006 Robert Shearman
 * Copyright (c) 2014-2016 Sebastian Lackner
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301, USA
 */

#include <assert.h>
#include <stdarg.h>
#include <stddef.h>
#include <limits.h>

#include "ntstatus.h"
#define WIN32_NO_STATUS
#include "winternl.h"

#include "wine/debug.h"
#include "wine/list.h"

#include "ntdll_misc.h"

WINE_DEFAULT_DEBUG_CHANNEL(threadpool);

#if defined(__aarch64__) || defined(__arm64ec__) || defined(_M_ARM64) || defined(_M_ARM64EC)
#define THREADPOOL_CACHE_LINE 128
#else
#define THREADPOOL_CACHE_LINE 64
#endif

#define THREADPOOL_CS_SPIN_COUNT       256
#define THREADPOOL_SIMPLE_FREELIST_MAX 128
#define THREADPOOL_IOQUEUE_BATCH_SIZE  64
#define THREADPOOL_OVERSUB_SPAWN_MS    20
#define THREADPOOL_OVERSUB_BUSY_MS     200
#define THREADPOOL_MONITOR_BATCH_SIZE  64

#if defined(__GNUC__) || defined(__clang__)
#define tp_read_ptr_acquire(ptr)       __atomic_load_n( (ptr), __ATOMIC_ACQUIRE )
#define tp_write_ptr_release(ptr, val) __atomic_store_n( (ptr), (val), __ATOMIC_RELEASE )
#else
#define tp_read_ptr_acquire(ptr)       ((void *)ReadLongPtrAcquire( (LONG_PTR volatile *)(ptr) ))
#define tp_write_ptr_release(ptr, val) InterlockedExchangePointer( (void **)(ptr), (val) )
#endif

/*
 * Old thread pooling API
 */

#define EXPIRE_NEVER       (~(ULONGLONG)0)
#define TIMER_QUEUE_MAGIC  0x516d6954   /* TimQ */

static RTL_CRITICAL_SECTION_DEBUG critsect_compl_debug;

static struct
{
    HANDLE                  compl_port;
    RTL_CRITICAL_SECTION    threadpool_compl_cs;
}
old_threadpool =
{
    NULL,                                                             /* compl_port */
    { &critsect_compl_debug, -1, 0, 0, 0, THREADPOOL_CS_SPIN_COUNT }, /* threadpool_compl_cs */
};

static RTL_CRITICAL_SECTION_DEBUG critsect_compl_debug =
{
    0, 0, &old_threadpool.threadpool_compl_cs,
    { &critsect_compl_debug.ProcessLocksList, &critsect_compl_debug.ProcessLocksList },
      0, 0, { (DWORD_PTR)(__FILE__ ": threadpool_compl_cs") }
};

struct timer_queue;
struct queue_timer
{
    struct timer_queue *q;
    struct list entry;
    ULONG runcount;             /* number of callbacks pending execution */
    RTL_WAITORTIMERCALLBACKFUNC callback;
    PVOID param;
    DWORD period;
    ULONG flags;
    ULONGLONG expire;
    BOOL destroy;               /* timer should be deleted; once set, never unset */
    HANDLE event;               /* removal event */
};

struct timer_queue
{
    DWORD magic;
    RTL_CRITICAL_SECTION cs;
    struct list timers;         /* sorted by expiration time */
    BOOL quit;                  /* queue should be deleted; once set, never unset */
    HANDLE event;
    HANDLE thread;
};

/*
 * Object-oriented thread pooling API
 */

#define THREADPOOL_WORKER_TIMEOUT 60000
#define MAXIMUM_WAITQUEUE_OBJECTS (MAXIMUM_WAIT_OBJECTS - 1)

/* internal threadpool representation */
struct threadpool
{
    LONG                    refcount;
    char                    pad_refcount[THREADPOOL_CACHE_LINE - sizeof(LONG)];
    CRITICAL_SECTION        cs;
    /* Pools of work items, locked via .cs, order matches TP_CALLBACK_PRIORITY - high, normal, low. */
    struct list             pools[3];
    RTL_CONDITION_VARIABLE  update_event;
    /* information about worker threads and object cache, locked via .cs */
    LONG                    objcount;
    BOOL                    shutdown;
    int                     max_workers;
    int                     min_workers;
    int                     fast_max_workers;
    int                     num_workers;
    int                     num_pending_items;
    int                     num_pending_long_items;
    int                     num_running_workers;
    int                     num_long_workers;
    int                     num_sleepers;
    int                     num_pending_wakes;
    ULONG                   completed_callbacks;
    BOOL                    monitor_armed;
    ULONG                   last_oversub_completed;
    ULONGLONG               last_oversub_time_ms;
    ULONGLONG               oversub_busy_since_ms;
    unsigned int            oversub_stall_streak;
    struct list             monitor_entry;
    struct list             simple_freelist;
    unsigned int            simple_freelist_count;
    TP_POOL_STACK_INFORMATION stack_info;
    ULONGLONG               timeout;
};
C_ASSERT( offsetof(struct threadpool, cs) >= THREADPOOL_CACHE_LINE );

struct tp_pool_action
{
    struct threadpool          *pool;
    BOOL                        wake_worker;
    BOOL                        pin_pool_for_wake;
    BOOL                        spawn_worker;
    BOOL                        arm_monitor;
    TP_POOL_STACK_INFORMATION   stack_info;
};

enum threadpool_objtype
{
    TP_OBJECT_TYPE_SIMPLE,
    TP_OBJECT_TYPE_RTL_WORK,
    TP_OBJECT_TYPE_WORK,
    TP_OBJECT_TYPE_TIMER,
    TP_OBJECT_TYPE_WAIT,
    TP_OBJECT_TYPE_IO,
};

struct io_completion
{
    IO_STATUS_BLOCK iosb;
    ULONG_PTR cvalue;
};

/* internal threadpool object representation */
struct threadpool_object
{
    void                   *win32_callback; /* leave space for kernelbase to store win32 callback */
    LONG                    refcount;
    BOOL                    shutdown;
    BOOL                    holds_pool_ref;
    /* read-only information */
    enum threadpool_objtype type;
    struct threadpool       *pool;
    struct threadpool_group *group;
    PVOID                   userdata;
    PTP_CLEANUP_GROUP_CANCEL_CALLBACK group_cancel_callback;
    PTP_SIMPLE_CALLBACK     finalization_callback;
    BOOL                    may_run_long;
    HMODULE                 race_dll;
    TP_CALLBACK_PRIORITY    priority;
    /* information about the group, locked via .group->cs */
    struct list             group_entry;
    BOOL                    is_group_member;
    /* information about the pool, locked via .pool->cs */
    struct list             pool_entry;
    RTL_CONDITION_VARIABLE  finished_event;
    RTL_CONDITION_VARIABLE  group_finished_event;
    HANDLE                  completed_event;
    LONG                    num_pending_callbacks;
    LONG                    num_running_callbacks;
    LONG                    num_associated_callbacks;
    LONG                    num_finished_waiters;
    LONG                    num_group_finished_waiters;
    LONG                    update_serial;
    /* arguments for callback */
    union
    {
        struct
        {
            PTP_SIMPLE_CALLBACK callback;
        } simple;
        struct
        {
            PRTL_WORK_ITEM_ROUTINE callback;
        } rtl_work;
        struct
        {
            PTP_WORK_CALLBACK callback;
        } work;
        struct
        {
            PTP_TIMER_CALLBACK callback;
            /* information about the timer, locked via timerqueue.cs */
            BOOL            timer_initialized;
            BOOL            timer_pending;
            struct list     timer_entry;
            BOOL            timer_set;
            ULONGLONG       timeout;
            LONG            period;
            LONG            window_length;
        } timer;
        struct
        {
            PTP_WAIT_CALLBACK callback;
            LONG            signaled;
            /* information about the wait object, locked via waitqueue.cs */
            struct waitqueue_bucket *bucket;
            BOOL            wait_pending;
            struct list     wait_entry;
            ULONGLONG       timeout;
            HANDLE          handle;
            HANDLE          duped_handle;
            DWORD           flags;
            RTL_WAITORTIMERCALLBACKFUNC rtl_callback;
        } wait;
        struct
        {
            PTP_IO_CALLBACK callback;
            /* locked via .pool->cs */
            unsigned int    pending_count, skipped_count, completion_count, completion_max;
            BOOL            shutting_down;
            struct io_completion *completions;
        } io;
    } u;
};
C_ASSERT( offsetof(struct threadpool_object, win32_callback) == 0 );

/* internal threadpool instance representation */
struct threadpool_instance
{
    struct threadpool_object *object;
    DWORD                   threadid;
    BOOL                    associated;
    BOOL                    may_run_long;
    BOOL                    wait_thread;
    BOOL                    long_counted;
    struct
    {
        CRITICAL_SECTION    *critical_section;
        HANDLE              mutex;
        HANDLE              semaphore;
        LONG                semaphore_count;
        HANDLE              event;
        HMODULE             library;
    } cleanup;
};

/* internal threadpool group representation */
struct threadpool_group
{
    LONG                    refcount;
    BOOL                    shutdown;
    CRITICAL_SECTION        cs;
    /* list of group members, locked via .cs */
    struct list             members;
};

/* global timerqueue object */
static RTL_CRITICAL_SECTION_DEBUG timerqueue_debug;

static struct
{
    CRITICAL_SECTION        cs;
    LONG                    objcount;
    BOOL                    thread_running;
    struct list             pending_timers;
    RTL_CONDITION_VARIABLE  update_event;
}
timerqueue =
{
    { &timerqueue_debug, -1, 0, 0, 0, THREADPOOL_CS_SPIN_COUNT }, /* cs */
    0,                                                            /* objcount */
    FALSE,                                                        /* thread_running */
    LIST_INIT( timerqueue.pending_timers ),                       /* pending_timers */
    RTL_CONDITION_VARIABLE_INIT                                   /* update_event */
};

static RTL_CRITICAL_SECTION_DEBUG timerqueue_debug =
{
    0, 0, &timerqueue.cs,
    { &timerqueue_debug.ProcessLocksList, &timerqueue_debug.ProcessLocksList },
      0, 0, { (DWORD_PTR)(__FILE__ ": timerqueue.cs") }
};

/* global waitqueue object */
static RTL_CRITICAL_SECTION_DEBUG waitqueue_debug;

static struct
{
    CRITICAL_SECTION        cs;
    LONG                    num_buckets;
    struct list             buckets;
}
waitqueue =
{
    { &waitqueue_debug, -1, 0, 0, 0, THREADPOOL_CS_SPIN_COUNT }, /* cs */
    0,                                                           /* num_buckets */
    LIST_INIT( waitqueue.buckets )                               /* buckets */
};

static RTL_CRITICAL_SECTION_DEBUG waitqueue_debug =
{
    0, 0, &waitqueue.cs,
    { &waitqueue_debug.ProcessLocksList, &waitqueue_debug.ProcessLocksList },
      0, 0, { (DWORD_PTR)(__FILE__ ": waitqueue.cs") }
};

struct waitqueue_bucket
{
    struct list             bucket_entry;
    LONG                    objcount;
    struct list             reserved;
    struct list             waiting;
    HANDLE                  update_event;
    BOOL                    alertable;
};

/* global I/O completion queue object */
static RTL_CRITICAL_SECTION_DEBUG ioqueue_debug;

static struct
{
    CRITICAL_SECTION        cs;
    LONG                    objcount;
    BOOL                    thread_running;
    HANDLE                  port;
    RTL_CONDITION_VARIABLE  update_event;
}
ioqueue =
{
    .cs = { &ioqueue_debug, -1, 0, 0, 0, THREADPOOL_CS_SPIN_COUNT },
};

static RTL_CRITICAL_SECTION_DEBUG ioqueue_debug =
{
    0, 0, &ioqueue.cs,
    { &ioqueue_debug.ProcessLocksList, &ioqueue_debug.ProcessLocksList },
      0, 0, { (DWORD_PTR)(__FILE__ ": ioqueue.cs") }
};

/* global oversubscription starvation monitor */
static RTL_CRITICAL_SECTION_DEBUG oversub_monitor_debug;

static struct
{
    CRITICAL_SECTION        cs;
    BOOL                    thread_running;
    ULONG                   wake_serial;
    struct list             pools;
    RTL_CONDITION_VARIABLE  update_event;
}
oversub_monitor =
{
    { &oversub_monitor_debug, -1, 0, 0, 0, THREADPOOL_CS_SPIN_COUNT }, /* cs */
    FALSE,                                                             /* thread_running */
    0,                                                                 /* wake_serial */
    LIST_INIT( oversub_monitor.pools ),                                /* pools */
    RTL_CONDITION_VARIABLE_INIT                                        /* update_event */
};

static RTL_CRITICAL_SECTION_DEBUG oversub_monitor_debug =
{
    0, 0, &oversub_monitor.cs,
    { &oversub_monitor_debug.ProcessLocksList, &oversub_monitor_debug.ProcessLocksList },
      0, 0, { (DWORD_PTR)(__FILE__ ": oversub_monitor.cs") }
};

static inline struct threadpool *impl_from_TP_POOL( TP_POOL *pool )
{
    return (struct threadpool *)pool;
}

static inline struct threadpool_object *impl_from_TP_WORK( TP_WORK *work )
{
    struct threadpool_object *object = (struct threadpool_object *)work;
    assert( object->type == TP_OBJECT_TYPE_WORK );
    return object;
}

static inline struct threadpool_object *impl_from_TP_TIMER( TP_TIMER *timer )
{
    struct threadpool_object *object = (struct threadpool_object *)timer;
    assert( object->type == TP_OBJECT_TYPE_TIMER );
    return object;
}

static inline struct threadpool_object *impl_from_TP_WAIT( TP_WAIT *wait )
{
    struct threadpool_object *object = (struct threadpool_object *)wait;
    assert( object->type == TP_OBJECT_TYPE_WAIT );
    return object;
}

static inline struct threadpool_object *impl_from_TP_IO( TP_IO *io )
{
    struct threadpool_object *object = (struct threadpool_object *)io;
    assert( object->type == TP_OBJECT_TYPE_IO );
    return object;
}

static inline struct threadpool_group *impl_from_TP_CLEANUP_GROUP( TP_CLEANUP_GROUP *group )
{
    return (struct threadpool_group *)group;
}

static inline struct threadpool_instance *impl_from_TP_CALLBACK_INSTANCE( TP_CALLBACK_INSTANCE *instance )
{
    return (struct threadpool_instance *)instance;
}

static void CALLBACK threadpool_worker_proc( void *param );
static void CALLBACK oversub_monitor_thread_proc( void *param );
static void tp_oversub_monitor_arm( struct threadpool *pool );
static void tp_oversub_monitor_notify( void );
static void tp_object_submit_locked( struct threadpool_object *object, BOOL signaled,
                                     struct tp_pool_action *action );
static void tp_object_submit( struct threadpool_object *object, BOOL signaled );
static void tp_object_execute( struct threadpool_object *object, BOOL wait_thread,
                               BOOL *wake_group_out, BOOL *wake_finished_out );
static void tp_object_prepare_shutdown( struct threadpool_object *object );
static void tp_object_destroy( struct threadpool_object *object );
static BOOL tp_object_release( struct threadpool_object *object );
static NTSTATUS tp_simple_try_post_fast( enum threadpool_objtype type,
                                         PTP_SIMPLE_CALLBACK simple_cb,
                                         PRTL_WORK_ITEM_ROUTINE rtl_cb,
                                         PVOID userdata, TP_CALLBACK_ENVIRON *environment );
static BOOL tp_threadpool_release( struct threadpool *pool );
static struct threadpool *default_threadpool = NULL;

static BOOL array_reserve(void **elements, unsigned int *capacity, unsigned int count, unsigned int size)
{
    unsigned int new_capacity, max_capacity;
    void *new_elements;

    if (count <= *capacity)
        return TRUE;

    max_capacity = ~(SIZE_T)0 / size;
    if (count > max_capacity)
        return FALSE;

    new_capacity = max(4, *capacity);
    while (new_capacity < count && new_capacity <= max_capacity / 2)
        new_capacity *= 2;
    if (new_capacity < count)
        new_capacity = max_capacity;

    if (!(new_elements = RtlReAllocateHeap( GetProcessHeap(), 0, *elements, new_capacity * size )))
        return FALSE;

    *elements = new_elements;
    *capacity = new_capacity;

    return TRUE;
}

static void set_thread_name(const WCHAR *name)
{
    THREAD_NAME_INFORMATION info;

    RtlInitUnicodeString(&info.ThreadName, name);
    NtSetInformationThread(GetCurrentThread(), ThreadNameInformation, &info, sizeof(info));
}

/***********************************************************************
 *              RtlQueueWorkItem   (NTDLL.@)
 *
 * Queues a work item into a thread in the thread pool.
 *
 * PARAMS
 *  function [I] Work function to execute.
 *  context  [I] Context to pass to the work function when it is executed.
 *  flags    [I] Flags. See notes.
 *
 * RETURNS
 *  Success: STATUS_SUCCESS.
 *  Failure: Any NTSTATUS code.
 *
 * NOTES
 *  Flags can be one or more of the following:
 *|WT_EXECUTEDEFAULT - Executes the work item in a non-I/O worker thread.
 *|WT_EXECUTEINIOTHREAD - Executes the work item in an I/O worker thread.
 *|WT_EXECUTEINPERSISTENTTHREAD - Executes the work item in a thread that is persistent.
 *|WT_EXECUTELONGFUNCTION - Hints that the execution can take a long time.
 *|WT_TRANSFER_IMPERSONATION - Executes the function with the current access token.
 */
NTSTATUS WINAPI RtlQueueWorkItem( PRTL_WORK_ITEM_ROUTINE function, PVOID context, ULONG flags )
{
    TP_CALLBACK_ENVIRON environment;

    TRACE( "%p %p %lu\n", function, context, flags );

    memset( &environment, 0, sizeof(environment) );
    environment.Version = 1;
    environment.u.s.LongFunction = (flags & WT_EXECUTELONGFUNCTION) != 0;
    environment.u.s.Persistent   = (flags & WT_EXECUTEINPERSISTENTTHREAD) != 0;

    return tp_simple_try_post_fast( TP_OBJECT_TYPE_RTL_WORK, NULL, function, context, &environment );
}

/***********************************************************************
 * iocp_poller - get completion events and run callbacks
 */
static DWORD CALLBACK iocp_poller(LPVOID Arg)
{
    HANDLE cport = Arg;

    while( TRUE )
    {
        PRTL_OVERLAPPED_COMPLETION_ROUTINE callback;
        LPVOID overlapped;
        IO_STATUS_BLOCK iosb;
        NTSTATUS res = NtRemoveIoCompletion( cport, (PULONG_PTR)&callback, (PULONG_PTR)&overlapped, &iosb, NULL );
        if (res)
        {
            ERR("NtRemoveIoCompletion failed: 0x%lx\n", res);
        }
        else
        {
            DWORD transferred = 0;
            DWORD err = 0;

            if (iosb.Status == STATUS_SUCCESS)
                transferred = iosb.Information;
            else
                err = RtlNtStatusToDosError(iosb.Status);

            callback( err, transferred, overlapped );
        }
    }
    return 0;
}

/***********************************************************************
 *              RtlSetIoCompletionCallback  (NTDLL.@)
 *
 * Binds a handle to a thread pool's completion port, and possibly
 * starts a non-I/O thread to monitor this port and call functions back.
 *
 * PARAMS
 *  FileHandle [I] Handle to bind to a completion port.
 *  Function   [I] Callback function to call on I/O completions.
 *  Flags      [I] Not used.
 *
 * RETURNS
 *  Success: STATUS_SUCCESS.
 *  Failure: Any NTSTATUS code.
 *
 */
NTSTATUS WINAPI RtlSetIoCompletionCallback(HANDLE FileHandle, PRTL_OVERLAPPED_COMPLETION_ROUTINE Function, ULONG Flags)
{
    IO_STATUS_BLOCK iosb;
    FILE_COMPLETION_INFORMATION info;
    HANDLE cport;

    if (Flags) FIXME("Unknown value Flags=0x%lx\n", Flags);

    cport = tp_read_ptr_acquire( &old_threadpool.compl_port );
    if (!cport)
    {
        NTSTATUS res = STATUS_SUCCESS;

        RtlEnterCriticalSection(&old_threadpool.threadpool_compl_cs);
        cport = old_threadpool.compl_port;
        if (!cport)
        {
            res = NtCreateIoCompletion( &cport, IO_COMPLETION_ALL_ACCESS, NULL, 0 );
            if (!res)
            {
                /* FIXME native can start additional threads in case of e.g. hung callback function. */
                res = RtlQueueWorkItem( iocp_poller, cport, WT_EXECUTEDEFAULT );
                if (!res)
                    tp_write_ptr_release( &old_threadpool.compl_port, cport );
                else
                {
                    NtClose( cport );
                    cport = NULL;
                }
            }
        }
        RtlLeaveCriticalSection(&old_threadpool.threadpool_compl_cs);
        if (res) return res;
    }

    info.CompletionPort = cport;
    info.CompletionKey = (ULONG_PTR)Function;

    return NtSetInformationFile( FileHandle, &iosb, &info, sizeof(info), FileCompletionInformation );
}

static inline PLARGE_INTEGER get_nt_timeout( PLARGE_INTEGER pTime, ULONG timeout )
{
    if (timeout == INFINITE) return NULL;
    pTime->QuadPart = (ULONGLONG)timeout * -10000;
    return pTime;
}


/************************** Timer Queue Impl **************************/

static void queue_remove_timer(struct queue_timer *t)
{
    /* We MUST hold the queue cs while calling this function.  This ensures
       that we cannot queue another callback for this timer.  The runcount
       being zero makes sure we don't have any already queued.  */
    struct timer_queue *q = t->q;

    assert(t->runcount == 0);
    assert(t->destroy);

    list_remove(&t->entry);
    if (t->event)
        NtSetEvent(t->event, NULL);
    RtlFreeHeap(GetProcessHeap(), 0, t);

    if (q->quit && list_empty(&q->timers))
        NtSetEvent(q->event, NULL);
}

static void timer_cleanup_callback(struct queue_timer *t)
{
    struct timer_queue *q = t->q;
    RtlEnterCriticalSection(&q->cs);

    assert(0 < t->runcount);
    --t->runcount;

    if (t->destroy && t->runcount == 0)
        queue_remove_timer(t);

    RtlLeaveCriticalSection(&q->cs);
}

static DWORD WINAPI timer_callback_wrapper(LPVOID p)
{
    struct queue_timer *t = p;
    t->callback(t->param, TRUE);
    timer_cleanup_callback(t);
    return 0;
}

static inline ULONGLONG queue_current_time(void)
{
    LARGE_INTEGER now, freq;
    NtQueryPerformanceCounter(&now, &freq);
    return now.QuadPart * 1000 / freq.QuadPart;
}

static void queue_add_timer(struct queue_timer *t, ULONGLONG time,
                            BOOL set_event)
{
    /* We MUST hold the queue cs while calling this function.  */
    struct timer_queue *q = t->q;
    struct list *ptr = &q->timers;

    assert(!q->quit || (t->destroy && time == EXPIRE_NEVER));

    if (time != EXPIRE_NEVER)
        LIST_FOR_EACH(ptr, &q->timers)
        {
            struct queue_timer *cur = LIST_ENTRY(ptr, struct queue_timer, entry);
            if (time < cur->expire)
                break;
        }
    list_add_before(ptr, &t->entry);

    t->expire = time;

    /* If we insert at the head of the list, we need to expire sooner
       than expected.  */
    if (set_event && &t->entry == list_head(&q->timers))
        NtSetEvent(q->event, NULL);
}

static inline void queue_move_timer(struct queue_timer *t, ULONGLONG time,
                                    BOOL set_event)
{
    /* We MUST hold the queue cs while calling this function.  */
    list_remove(&t->entry);
    queue_add_timer(t, time, set_event);
}

static void queue_timer_expire(struct timer_queue *q)
{
    struct queue_timer *t = NULL;

    RtlEnterCriticalSection(&q->cs);
    if (list_head(&q->timers))
    {
        ULONGLONG now, next;
        t = LIST_ENTRY(list_head(&q->timers), struct queue_timer, entry);
        if (!t->destroy && t->expire <= ((now = queue_current_time())))
        {
            ++t->runcount;
            if (t->period)
            {
                next = t->expire + t->period;
                /* avoid trigger cascade if overloaded / hibernated */
                if (next < now)
                    next = now + t->period;
            }
            else
                next = EXPIRE_NEVER;
            queue_move_timer(t, next, FALSE);
        }
        else
            t = NULL;
    }
    RtlLeaveCriticalSection(&q->cs);

    if (t)
    {
        if (t->flags & WT_EXECUTEINTIMERTHREAD)
            timer_callback_wrapper(t);
        else
        {
            ULONG flags
                = (t->flags
                   & (WT_EXECUTEINIOTHREAD | WT_EXECUTEINPERSISTENTTHREAD
                      | WT_EXECUTELONGFUNCTION | WT_TRANSFER_IMPERSONATION));
            NTSTATUS status = RtlQueueWorkItem(timer_callback_wrapper, t, flags);
            if (status != STATUS_SUCCESS)
                timer_cleanup_callback(t);
        }
    }
}

static ULONG queue_get_timeout(struct timer_queue *q)
{
    struct queue_timer *t;
    ULONG timeout = INFINITE;

    RtlEnterCriticalSection(&q->cs);
    if (list_head(&q->timers))
    {
        t = LIST_ENTRY(list_head(&q->timers), struct queue_timer, entry);
        assert(!t->destroy || t->expire == EXPIRE_NEVER);

        if (t->expire != EXPIRE_NEVER)
        {
            ULONGLONG time = queue_current_time();
            timeout = t->expire < time ? 0 : t->expire - time;
        }
    }
    RtlLeaveCriticalSection(&q->cs);

    return timeout;
}

static void WINAPI timer_queue_thread_proc(LPVOID p)
{
    struct timer_queue *q = p;
    ULONG timeout_ms;

    set_thread_name(L"wine_threadpool_timer_queue");
    timeout_ms = INFINITE;
    for (;;)
    {
        LARGE_INTEGER timeout;
        NTSTATUS status;
        BOOL done = FALSE;

        status = NtWaitForSingleObject(
            q->event, FALSE, get_nt_timeout(&timeout, timeout_ms));

        if (status == STATUS_WAIT_0)
        {
            /* There are two possible ways to trigger the event.  Either
               we are quitting and the last timer got removed, or a new
               timer got put at the head of the list so we need to adjust
               our timeout.  */
            RtlEnterCriticalSection(&q->cs);
            if (q->quit && list_empty(&q->timers))
                done = TRUE;
            RtlLeaveCriticalSection(&q->cs);
        }
        else if (status == STATUS_TIMEOUT)
            queue_timer_expire(q);

        if (done)
            break;

        timeout_ms = queue_get_timeout(q);
    }

    NtClose(q->event);
    RtlDeleteCriticalSection(&q->cs);
    q->magic = 0;
    RtlFreeHeap(GetProcessHeap(), 0, q);
    RtlExitUserThread( 0 );
}

static void queue_destroy_timer(struct queue_timer *t)
{
    /* We MUST hold the queue cs while calling this function.  */
    t->destroy = TRUE;
    if (t->runcount == 0)
        /* Ensure a timer is promptly removed.  If callbacks are pending,
           it will be removed after the last one finishes by the callback
           cleanup wrapper.  */
        queue_remove_timer(t);
    else
        /* Make sure no destroyed timer masks an active timer at the head
           of the sorted list.  */
        queue_move_timer(t, EXPIRE_NEVER, FALSE);
}

/***********************************************************************
 *              RtlCreateTimerQueue   (NTDLL.@)
 *
 * Creates a timer queue object and returns a handle to it.
 *
 * PARAMS
 *  NewTimerQueue [O] The newly created queue.
 *
 * RETURNS
 *  Success: STATUS_SUCCESS.
 *  Failure: Any NTSTATUS code.
 */
NTSTATUS WINAPI RtlCreateTimerQueue(PHANDLE NewTimerQueue)
{
    NTSTATUS status;
    struct timer_queue *q = RtlAllocateHeap(GetProcessHeap(), 0, sizeof *q);
    if (!q)
        return STATUS_NO_MEMORY;

    RtlInitializeCriticalSectionEx(&q->cs, THREADPOOL_CS_SPIN_COUNT, 0);
    list_init(&q->timers);
    q->quit = FALSE;
    q->magic = TIMER_QUEUE_MAGIC;
    status = NtCreateEvent(&q->event, EVENT_ALL_ACCESS, NULL, SynchronizationEvent, FALSE);
    if (status != STATUS_SUCCESS)
    {
        RtlFreeHeap(GetProcessHeap(), 0, q);
        return status;
    }
    status = RtlCreateUserThread(GetCurrentProcess(), NULL, FALSE, 0, 0, 0,
                                 timer_queue_thread_proc, q, &q->thread, NULL);
    if (status != STATUS_SUCCESS)
    {
        NtClose(q->event);
        RtlFreeHeap(GetProcessHeap(), 0, q);
        return status;
    }

    *NewTimerQueue = q;
    return STATUS_SUCCESS;
}

/***********************************************************************
 *              RtlDeleteTimerQueueEx   (NTDLL.@)
 *
 * Deletes a timer queue object.
 *
 * PARAMS
 *  TimerQueue      [I] The timer queue to destroy.
 *  CompletionEvent [I] If NULL, return immediately.  If INVALID_HANDLE_VALUE,
 *                      wait until all timers are finished firing before
 *                      returning.  Otherwise, return immediately and set the
 *                      event when all timers are done.
 *
 * RETURNS
 *  Success: STATUS_SUCCESS if synchronous, STATUS_PENDING if not.
 *  Failure: Any NTSTATUS code.
 */
NTSTATUS WINAPI RtlDeleteTimerQueueEx(HANDLE TimerQueue, HANDLE CompletionEvent)
{
    struct timer_queue *q = TimerQueue;
    struct queue_timer *t, *temp;
    HANDLE thread;
    NTSTATUS status;

    if (!q || q->magic != TIMER_QUEUE_MAGIC)
        return STATUS_INVALID_HANDLE;

    thread = q->thread;

    RtlEnterCriticalSection(&q->cs);
    q->quit = TRUE;
    if (list_head(&q->timers))
        /* When the last timer is removed, it will signal the timer thread to
           exit...  */
        LIST_FOR_EACH_ENTRY_SAFE(t, temp, &q->timers, struct queue_timer, entry)
            queue_destroy_timer(t);
    else
        /* However if we have none, we must do it ourselves.  */
        NtSetEvent(q->event, NULL);
    RtlLeaveCriticalSection(&q->cs);

    if (CompletionEvent == INVALID_HANDLE_VALUE)
    {
        NtWaitForSingleObject(thread, FALSE, NULL);
        status = STATUS_SUCCESS;
    }
    else
    {
        if (CompletionEvent)
        {
            FIXME("asynchronous return on completion event unimplemented\n");
            NtWaitForSingleObject(thread, FALSE, NULL);
            NtSetEvent(CompletionEvent, NULL);
        }
        status = STATUS_PENDING;
    }

    NtClose(thread);
    return status;
}

static struct timer_queue *get_timer_queue(HANDLE TimerQueue)
{
    static struct timer_queue *default_timer_queue;
    struct timer_queue *ret;

    if (TimerQueue)
        return TimerQueue;

    ret = tp_read_ptr_acquire( &default_timer_queue );
    if (!ret)
    {
        HANDLE q;
        NTSTATUS status = RtlCreateTimerQueue(&q);
        if (status == STATUS_SUCCESS)
        {
            PVOID p = InterlockedCompareExchangePointer( (void **)&default_timer_queue, q, NULL );
            if (p)
            {
                /* Got beat to the punch.  */
                RtlDeleteTimerQueueEx(q, NULL);
                ret = p;
            }
            else ret = q;
        }
    }
    return ret;
}

/***********************************************************************
 *              RtlCreateTimer   (NTDLL.@)
 *
 * Creates a new timer associated with the given queue.
 *
 * PARAMS
 *  TimerQueue [I] The queue to hold the timer.
 *  NewTimer   [O] The newly created timer.
 *  Callback   [I] The callback to fire.
 *  Parameter  [I] The argument for the callback.
 *  DueTime    [I] The delay, in milliseconds, before first firing the
 *                 timer.
 *  Period     [I] The period, in milliseconds, at which to fire the timer
 *                 after the first callback.  If zero, the timer will only
 *                 fire once.  It still needs to be deleted with
 *                 RtlDeleteTimer.
 * Flags       [I] Flags controlling the execution of the callback.  In
 *                 addition to the WT_* thread pool flags (see
 *                 RtlQueueWorkItem), WT_EXECUTEINTIMERTHREAD and
 *                 WT_EXECUTEONLYONCE are supported.
 *
 * RETURNS
 *  Success: STATUS_SUCCESS.
 *  Failure: Any NTSTATUS code.
 */
NTSTATUS WINAPI RtlCreateTimer(HANDLE TimerQueue, HANDLE *NewTimer,
                               RTL_WAITORTIMERCALLBACKFUNC Callback,
                               PVOID Parameter, DWORD DueTime, DWORD Period,
                               ULONG Flags)
{
    NTSTATUS status;
    struct queue_timer *t;
    struct timer_queue *q = get_timer_queue(TimerQueue);

    if (!q) return STATUS_NO_MEMORY;
    if (q->magic != TIMER_QUEUE_MAGIC) return STATUS_INVALID_HANDLE;

    t = RtlAllocateHeap(GetProcessHeap(), 0, sizeof *t);
    if (!t)
        return STATUS_NO_MEMORY;

    t->q = q;
    t->runcount = 0;
    t->callback = Callback;
    t->param = Parameter;
    t->period = Period;
    t->flags = Flags;
    t->destroy = FALSE;
    t->event = NULL;

    status = STATUS_SUCCESS;
    RtlEnterCriticalSection(&q->cs);
    if (q->quit)
        status = STATUS_INVALID_HANDLE;
    else
        queue_add_timer(t, queue_current_time() + DueTime, TRUE);
    RtlLeaveCriticalSection(&q->cs);

    if (status == STATUS_SUCCESS)
        *NewTimer = t;
    else
        RtlFreeHeap(GetProcessHeap(), 0, t);

    return status;
}

/***********************************************************************
 *              RtlUpdateTimer   (NTDLL.@)
 *
 * Changes the time at which a timer expires.
 *
 * PARAMS
 *  TimerQueue [I] The queue that holds the timer.
 *  Timer      [I] The timer to update.
 *  DueTime    [I] The delay, in milliseconds, before next firing the timer.
 *  Period     [I] The period, in milliseconds, at which to fire the timer
 *                 after the first callback.  If zero, the timer will not
 *                 refire once.  It still needs to be deleted with
 *                 RtlDeleteTimer.
 *
 * RETURNS
 *  Success: STATUS_SUCCESS.
 *  Failure: Any NTSTATUS code.
 */
NTSTATUS WINAPI RtlUpdateTimer(HANDLE TimerQueue, HANDLE Timer,
                               DWORD DueTime, DWORD Period)
{
    struct queue_timer *t = Timer;
    struct timer_queue *q = t->q;

    RtlEnterCriticalSection(&q->cs);
    /* Can't change a timer if it was once-only or destroyed.  */
    if (t->expire != EXPIRE_NEVER)
    {
        t->period = Period;
        queue_move_timer(t, queue_current_time() + DueTime, TRUE);
    }
    RtlLeaveCriticalSection(&q->cs);

    return STATUS_SUCCESS;
}

/***********************************************************************
 *              RtlDeleteTimer   (NTDLL.@)
 *
 * Cancels a timer-queue timer.
 *
 * PARAMS
 *  TimerQueue      [I] The queue that holds the timer.
 *  Timer           [I] The timer to update.
 *  CompletionEvent [I] If NULL, return immediately.  If INVALID_HANDLE_VALUE,
 *                      wait until the timer is finished firing all pending
 *                      callbacks before returning.  Otherwise, return
 *                      immediately and set the timer is done.
 *
 * RETURNS
 *  Success: STATUS_SUCCESS if the timer is done, STATUS_PENDING if not,
             or if the completion event is NULL.
 *  Failure: Any NTSTATUS code.
 */
NTSTATUS WINAPI RtlDeleteTimer(HANDLE TimerQueue, HANDLE Timer,
                               HANDLE CompletionEvent)
{
    struct queue_timer *t = Timer;
    struct timer_queue *q;
    NTSTATUS status = STATUS_PENDING;
    HANDLE event = NULL;

    if (!Timer)
        return STATUS_INVALID_PARAMETER_1;
    q = t->q;
    if (CompletionEvent == INVALID_HANDLE_VALUE)
    {
        status = NtCreateEvent(&event, EVENT_ALL_ACCESS, NULL, SynchronizationEvent, FALSE);
        if (status == STATUS_SUCCESS)
            status = STATUS_PENDING;
    }
    else if (CompletionEvent)
        event = CompletionEvent;

    RtlEnterCriticalSection(&q->cs);
    t->event = event;
    if (t->runcount == 0 && event)
        status = STATUS_SUCCESS;
    queue_destroy_timer(t);
    RtlLeaveCriticalSection(&q->cs);

    if (CompletionEvent == INVALID_HANDLE_VALUE && event)
    {
        if (status == STATUS_PENDING)
        {
            NtWaitForSingleObject(event, FALSE, NULL);
            status = STATUS_SUCCESS;
        }
        NtClose(event);
    }

    return status;
}

/***********************************************************************
 *           timerqueue_thread_proc    (internal)
 */
static void CALLBACK timerqueue_thread_proc( void *param )
{
    ULONGLONG timeout_lower, timeout_upper, new_timeout;
    struct threadpool_object *other_timer;
    LARGE_INTEGER now, timeout;
    struct list *ptr;

    TRACE( "starting timer queue thread\n" );
    set_thread_name(L"wine_threadpool_timerqueue");

    RtlEnterCriticalSection( &timerqueue.cs );
    for (;;)
    {
        NtQuerySystemTime( &now );

        /* Check for expired timers. */
        while ((ptr = list_head( &timerqueue.pending_timers )))
        {
            struct threadpool_object *timer = LIST_ENTRY( ptr, struct threadpool_object, u.timer.timer_entry );
            assert( timer->type == TP_OBJECT_TYPE_TIMER );
            assert( timer->u.timer.timer_pending );
            if (timer->u.timer.timeout > now.QuadPart)
                break;

            /* Queue a new callback in one of the worker threads. */
            list_remove( &timer->u.timer.timer_entry );
            timer->u.timer.timer_pending = FALSE;
            tp_object_submit( timer, FALSE );

            /* Insert the timer back into the queue, except it's marked for shutdown. */
            if (timer->u.timer.period && !timer->shutdown)
            {
                timer->u.timer.timeout += (ULONGLONG)timer->u.timer.period * 10000;
                if (timer->u.timer.timeout <= now.QuadPart)
                    timer->u.timer.timeout = now.QuadPart + 1;

                LIST_FOR_EACH_ENTRY( other_timer, &timerqueue.pending_timers,
                                     struct threadpool_object, u.timer.timer_entry )
                {
                    assert( other_timer->type == TP_OBJECT_TYPE_TIMER );
                    if (timer->u.timer.timeout < other_timer->u.timer.timeout)
                        break;
                }
                list_add_before( &other_timer->u.timer.timer_entry, &timer->u.timer.timer_entry );
                timer->u.timer.timer_pending = TRUE;
            }
        }

        timeout_lower = timeout_upper = MAXLONGLONG;

        /* Determine next timeout and use the window length to optimize wakeup times. */
        LIST_FOR_EACH_ENTRY( other_timer, &timerqueue.pending_timers,
                             struct threadpool_object, u.timer.timer_entry )
        {
            assert( other_timer->type == TP_OBJECT_TYPE_TIMER );
            if (other_timer->u.timer.timeout >= timeout_upper)
                break;

            timeout_lower = other_timer->u.timer.timeout;
            new_timeout   = timeout_lower + (ULONGLONG)other_timer->u.timer.window_length * 10000;
            if (new_timeout < timeout_upper)
                timeout_upper = new_timeout;
        }

        /* Wait for timer update events or until the next timer expires. */
        if (timerqueue.objcount)
        {
            timeout.QuadPart = timeout_lower;
            RtlSleepConditionVariableCS( &timerqueue.update_event, &timerqueue.cs, &timeout );
            continue;
        }

        /* All timers have been destroyed, if no new timers are created
         * within some amount of time, then we can shutdown this thread. */
        timeout.QuadPart = (ULONGLONG)THREADPOOL_WORKER_TIMEOUT * -10000;
        if (RtlSleepConditionVariableCS( &timerqueue.update_event, &timerqueue.cs,
            &timeout ) == STATUS_TIMEOUT && !timerqueue.objcount)
        {
            break;
        }
    }

    timerqueue.thread_running = FALSE;
    RtlLeaveCriticalSection( &timerqueue.cs );

    TRACE( "terminating timer queue thread\n" );
    RtlExitUserThread( 0 );
}

/***********************************************************************
 *           tp_spawn_worker_thread_unlocked    (internal)
 *
 * Spawn a new worker thread for a pre-reserved slot (caller already
 * incremented pool->num_workers and pool->refcount under pool->cs).
 */
static NTSTATUS tp_spawn_worker_thread_unlocked( struct threadpool *pool,
                                                 const TP_POOL_STACK_INFORMATION *stack_info )
{
    HANDLE thread;
    NTSTATUS status;

    status = RtlCreateUserThread( GetCurrentProcess(), NULL, FALSE, 0,
                                  stack_info->StackReserve, stack_info->StackCommit,
                                  threadpool_worker_proc, pool, &thread, NULL );
    if (status == STATUS_SUCCESS)
        NtClose( thread );
    return status;
}

static ULONGLONG tp_monotonic_ms( void )
{
    LARGE_INTEGER now, freq;

    NtQueryPerformanceCounter( &now, &freq );
    if (freq.QuadPart >= 1000)
        return (ULONGLONG)now.QuadPart / (ULONGLONG)(freq.QuadPart / 1000);
    if (freq.QuadPart > 0)
        return (ULONGLONG)now.QuadPart * 1000 / (ULONGLONG)freq.QuadPart;
    return 0;
}

static void tp_pool_arm_monitor_locked( struct threadpool *pool, struct tp_pool_action *action )
{
    ULONGLONG now_ms;

    if (pool->monitor_armed)
        return;

    now_ms = tp_monotonic_ms();
    pool->monitor_armed          = TRUE;
    pool->last_oversub_completed = pool->completed_callbacks;
    pool->last_oversub_time_ms   = now_ms;
    pool->oversub_busy_since_ms  = now_ms;
    pool->oversub_stall_streak   = 0;
    InterlockedIncrement( &pool->refcount );
    action->arm_monitor          = TRUE;
}

static void tp_rollback_worker_spawn( struct threadpool *pool )
{
    struct tp_pool_action action;

    action.pool = pool;
    action.wake_worker = FALSE;
    action.pin_pool_for_wake = FALSE;
    action.spawn_worker = FALSE;
    action.arm_monitor = FALSE;

    RtlEnterCriticalSection( &pool->cs );
    assert( pool->num_workers > 0 );
    pool->num_workers--;
    if (!pool->shutdown && pool->num_pending_wakes < pool->num_pending_items &&
        pool->num_sleepers > pool->num_pending_wakes)
    {
        pool->num_pending_wakes++;
        action.wake_worker = TRUE;
    }
    if (pool->num_pending_items > 0 &&
        pool->num_running_workers + pool->num_pending_items > pool->num_workers &&
        pool->num_workers < pool->max_workers)
    {
        tp_pool_arm_monitor_locked( pool, &action );
    }
    RtlLeaveCriticalSection( &pool->cs );

    /* Caller still owns the reserved worker refcount until tp_threadpool_release(). */
    if (action.wake_worker)
        RtlWakeConditionVariable( &pool->update_event );
    if (action.arm_monitor)
        tp_oversub_monitor_arm( pool );

    tp_threadpool_release( pool );
}

static int tp_default_fast_max_workers( int max_workers )
{
    int cpus = (int)NtCurrentTeb()->Peb->NumberOfProcessors;

    if (cpus < 8)
        cpus = 8;
    return min( max_workers, cpus );
}

static void tp_pool_plan_wakeup_locked( struct threadpool *pool, BOOL may_run_long,
                                        struct tp_pool_action *action )
{
    action->pool = pool;
    action->wake_worker = FALSE;
    action->pin_pool_for_wake = FALSE;
    action->spawn_worker = FALSE;
    action->arm_monitor = FALSE;

    if (pool->shutdown)
        return;

    if (pool->num_pending_wakes < pool->num_pending_items &&
        pool->num_sleepers > pool->num_pending_wakes)
    {
        pool->num_pending_wakes++;
        action->wake_worker = TRUE;
    }

    if (pool->num_running_workers + pool->num_pending_items > pool->num_workers &&
        pool->num_workers < pool->max_workers)
    {
        int fast_limit = pool->fast_max_workers;
        int long_reserve = pool->num_long_workers + pool->num_pending_long_items;

        if (long_reserve > pool->max_workers - fast_limit)
            fast_limit = pool->max_workers;
        else
            fast_limit += long_reserve;

        if (pool->num_workers < fast_limit || may_run_long)
        {
            pool->num_workers++;
            InterlockedIncrement( &pool->refcount );
            action->stack_info = pool->stack_info;
            action->spawn_worker = TRUE;

            if (pool->num_running_workers + pool->num_pending_items > pool->num_workers &&
                pool->num_workers < pool->max_workers)
            {
                tp_pool_arm_monitor_locked( pool, action );
            }
        }
        else
        {
            tp_pool_arm_monitor_locked( pool, action );
        }
    }

    /* Keep a custom pool alive across an unlocked CV wake when no worker spawn or monitor ref is held. */
    if (action->wake_worker && !action->spawn_worker && !action->arm_monitor &&
        pool != tp_read_ptr_acquire( &default_threadpool ))
    {
        InterlockedIncrement( &pool->refcount );
        action->pin_pool_for_wake = TRUE;
    }
}

static void tp_pool_execute_action_unlocked( const struct tp_pool_action *action )
{
    if (action->wake_worker)
    {
        RtlWakeConditionVariable( &action->pool->update_event );
        if (action->pin_pool_for_wake)
            tp_threadpool_release( action->pool );
    }

    if (action->spawn_worker)
    {
        NTSTATUS status = tp_spawn_worker_thread_unlocked( action->pool, &action->stack_info );
        if (status != STATUS_SUCCESS)
            tp_rollback_worker_spawn( action->pool );
    }

    if (action->arm_monitor)
        tp_oversub_monitor_arm( action->pool );
}

struct tp_monitor_spawn
{
    struct threadpool          *pool;
    TP_POOL_STACK_INFORMATION   stack_info;
    int                         count;
};

struct tp_monitor_wake
{
    struct threadpool          *pool;
    BOOL                        pin_pool;
};

static void tp_oversub_monitor_notify( void )
{
    BOOL wake;

    RtlEnterCriticalSection( &oversub_monitor.cs );
    oversub_monitor.wake_serial++;
    wake = oversub_monitor.thread_running;
    RtlLeaveCriticalSection( &oversub_monitor.cs );

    if (wake)
        RtlWakeConditionVariable( &oversub_monitor.update_event );
}

static void tp_oversub_monitor_arm( struct threadpool *pool )
{
    BOOL spawn_thread = FALSE;
    BOOL wake = FALSE;

    RtlEnterCriticalSection( &oversub_monitor.cs );
    list_add_tail( &oversub_monitor.pools, &pool->monitor_entry );
    oversub_monitor.wake_serial++;
    if (!oversub_monitor.thread_running)
    {
        oversub_monitor.thread_running = TRUE;
        spawn_thread = TRUE;
    }
    else
    {
        wake = TRUE;
    }
    RtlLeaveCriticalSection( &oversub_monitor.cs );

    if (wake)
    {
        RtlWakeConditionVariable( &oversub_monitor.update_event );
        return;
    }

    if (spawn_thread)
    {
        HANDLE thread;
        NTSTATUS status = RtlCreateUserThread( GetCurrentProcess(), NULL, FALSE, 0, 0, 0,
                                               oversub_monitor_thread_proc, NULL, &thread, NULL );
        if (status == STATUS_SUCCESS)
        {
            NtClose( thread );
        }
        else
        {
            for (;;)
            {
                struct threadpool *to_release[THREADPOOL_MONITOR_BATCH_SIZE];
                unsigned int num_releases = 0, i;
                struct threadpool *p, *next;
                BOOL done;

                RtlEnterCriticalSection( &oversub_monitor.cs );
                LIST_FOR_EACH_ENTRY_SAFE( p, next, &oversub_monitor.pools, struct threadpool, monitor_entry )
                {
                    RtlEnterCriticalSection( &p->cs );
                    list_remove( &p->monitor_entry );
                    p->monitor_armed = FALSE;
                    RtlLeaveCriticalSection( &p->cs );
                    to_release[num_releases++] = p;
                    if (num_releases == ARRAY_SIZE(to_release))
                        break;
                }
                done = list_empty( &oversub_monitor.pools );
                if (done)
                    oversub_monitor.thread_running = FALSE;
                RtlLeaveCriticalSection( &oversub_monitor.cs );

                for (i = 0; i < num_releases; ++i)
                    tp_threadpool_release( to_release[i] );

                if (done)
                    break;
            }
        }
    }
}

static void CALLBACK oversub_monitor_thread_proc( void *param )
{
    TRACE( "starting oversubscription monitor thread\n" );
    set_thread_name( L"wine_threadpool_monitor" );

    RtlEnterCriticalSection( &oversub_monitor.cs );
    for (;;)
    {
        struct tp_monitor_spawn to_spawn[THREADPOOL_MONITOR_BATCH_SIZE];
        struct tp_monitor_wake  to_wake[THREADPOOL_MONITOR_BATCH_SIZE];
        struct threadpool      *to_release[THREADPOOL_MONITOR_BATCH_SIZE];
        unsigned int num_spawns = 0, num_wakes = 0, num_releases = 0, i;
        ULONGLONG now_ms, min_wait_ms;
        ULONG serial;
        BOOL batch_full = FALSE;
        struct threadpool *pool, *next;

        if (list_empty( &oversub_monitor.pools ))
        {
            LARGE_INTEGER idle_timeout;
            idle_timeout.QuadPart = (LONGLONG)THREADPOOL_WORKER_TIMEOUT * -10000;
            if (RtlSleepConditionVariableCS( &oversub_monitor.update_event, &oversub_monitor.cs,
                                             &idle_timeout ) == STATUS_TIMEOUT &&
                list_empty( &oversub_monitor.pools ))
            {
                break;
            }
            continue;
        }

        serial = oversub_monitor.wake_serial;
        now_ms = tp_monotonic_ms();
        min_wait_ms = THREADPOOL_OVERSUB_SPAWN_MS;

        LIST_FOR_EACH_ENTRY_SAFE( pool, next, &oversub_monitor.pools, struct threadpool, monitor_entry )
        {
            if (num_spawns == ARRAY_SIZE(to_spawn) ||
                num_wakes == ARRAY_SIZE(to_wake) ||
                num_releases == ARRAY_SIZE(to_release))
            {
                batch_full = TRUE;
                break;
            }

            RtlEnterCriticalSection( &pool->cs );

            if (!pool->num_pending_items || pool->num_workers >= pool->max_workers)
            {
                list_remove( &pool->monitor_entry );
                pool->monitor_armed = FALSE;
                to_release[num_releases++] = pool;
                RtlLeaveCriticalSection( &pool->cs );
                continue;
            }

            if (pool->num_pending_wakes < pool->num_pending_items &&
                pool->num_sleepers > pool->num_pending_wakes)
            {
                BOOL pin = (pool != tp_read_ptr_acquire( &default_threadpool ));
                pool->num_pending_wakes++;
                if (pin)
                    InterlockedIncrement( &pool->refcount );
                to_wake[num_wakes].pool = pool;
                to_wake[num_wakes].pin_pool = pin;
                num_wakes++;
            }

            if (pool->num_sleepers == 0)
            {
                int spawn_count = 0;

                if (pool->completed_callbacks != pool->last_oversub_completed)
                {
                    ULONGLONG busy_elapsed = (now_ms > pool->oversub_busy_since_ms)
                                             ? (now_ms - pool->oversub_busy_since_ms) : 0;

                    pool->last_oversub_completed = pool->completed_callbacks;
                    pool->last_oversub_time_ms = now_ms;
                    pool->oversub_stall_streak = 0;

                    if (busy_elapsed >= THREADPOOL_OVERSUB_BUSY_MS &&
                        pool->num_running_workers + pool->num_pending_items > pool->num_workers)
                    {
                        spawn_count = 1;
                        pool->oversub_busy_since_ms = now_ms;
                    }
                }
                else
                {
                    ULONGLONG elapsed = (now_ms > pool->last_oversub_time_ms)
                                        ? (now_ms - pool->last_oversub_time_ms) : 0;

                    if (elapsed >= THREADPOOL_OVERSUB_SPAWN_MS)
                    {
                        int need = pool->num_running_workers + pool->num_pending_items - pool->num_workers;
                        int avail = pool->max_workers - pool->num_workers;
                        int step = 1 << min( pool->oversub_stall_streak, 3u );

                        if (need < 1)
                            need = 1;
                        spawn_count = min( min( need, avail ), step );
                        pool->last_oversub_time_ms = now_ms;
                        pool->oversub_busy_since_ms = now_ms;
                        if (pool->oversub_stall_streak < 3)
                            pool->oversub_stall_streak++;
                    }
                    else
                    {
                        ULONGLONG rem = THREADPOOL_OVERSUB_SPAWN_MS - elapsed;
                        if (rem < min_wait_ms)
                            min_wait_ms = rem;
                    }
                }

                if (spawn_count > 0)
                {
                    pool->num_workers += spawn_count;
                    InterlockedExchangeAdd( &pool->refcount, spawn_count );
                    to_spawn[num_spawns].pool = pool;
                    to_spawn[num_spawns].stack_info = pool->stack_info;
                    to_spawn[num_spawns].count = spawn_count;
                    num_spawns++;
                }
            }

            RtlLeaveCriticalSection( &pool->cs );
        }

        if (num_spawns || num_wakes || num_releases)
        {
            RtlLeaveCriticalSection( &oversub_monitor.cs );

            for (i = 0; i < num_wakes; ++i)
            {
                RtlWakeConditionVariable( &to_wake[i].pool->update_event );
                if (to_wake[i].pin_pool)
                    tp_threadpool_release( to_wake[i].pool );
            }

            for (i = 0; i < num_spawns; ++i)
            {
                int j;
                for (j = 0; j < to_spawn[i].count; ++j)
                {
                    if (tp_spawn_worker_thread_unlocked( to_spawn[i].pool, &to_spawn[i].stack_info ) != STATUS_SUCCESS)
                        tp_rollback_worker_spawn( to_spawn[i].pool );
                }
            }

            for (i = 0; i < num_releases; ++i)
                tp_threadpool_release( to_release[i] );

            RtlEnterCriticalSection( &oversub_monitor.cs );
            if (batch_full)
                continue;
        }

        if (list_empty( &oversub_monitor.pools ))
            continue;

        if (oversub_monitor.wake_serial != serial)
            continue;

        {
            LARGE_INTEGER wait_timeout;
            if (min_wait_ms < 1)
                min_wait_ms = 1;
            wait_timeout.QuadPart = (LONGLONG)min_wait_ms * -10000;
            RtlSleepConditionVariableCS( &oversub_monitor.update_event, &oversub_monitor.cs, &wait_timeout );
        }
    }

    oversub_monitor.thread_running = FALSE;
    RtlLeaveCriticalSection( &oversub_monitor.cs );

    TRACE( "terminating oversubscription monitor thread\n" );
    RtlExitUserThread( 0 );
}

/***********************************************************************
 *           tp_timerqueue_lock    (internal)
 *
 * Acquires a lock on the global timerqueue. When the lock is acquired
 * successfully, it is guaranteed that the timer thread is running.
 */
static NTSTATUS tp_timerqueue_lock( struct threadpool_object *timer )
{
    NTSTATUS status = STATUS_SUCCESS;
    assert( timer->type == TP_OBJECT_TYPE_TIMER );

    timer->u.timer.timer_initialized    = FALSE;
    timer->u.timer.timer_pending        = FALSE;
    timer->u.timer.timer_set            = FALSE;
    timer->u.timer.timeout              = 0;
    timer->u.timer.period               = 0;
    timer->u.timer.window_length        = 0;

    RtlEnterCriticalSection( &timerqueue.cs );

    /* Make sure that the timerqueue thread is running. */
    if (!timerqueue.thread_running)
    {
        HANDLE thread;
        status = RtlCreateUserThread( GetCurrentProcess(), NULL, FALSE, 0, 0, 0,
                                      timerqueue_thread_proc, NULL, &thread, NULL );
        if (status == STATUS_SUCCESS)
        {
            timerqueue.thread_running = TRUE;
            NtClose( thread );
        }
    }

    if (status == STATUS_SUCCESS)
    {
        timer->u.timer.timer_initialized = TRUE;
        timerqueue.objcount++;
    }

    RtlLeaveCriticalSection( &timerqueue.cs );
    return status;
}

/***********************************************************************
 *           tp_timerqueue_unlock    (internal)
 *
 * Releases a lock on the global timerqueue.
 */
static void tp_timerqueue_unlock( struct threadpool_object *timer )
{
    BOOL wake = FALSE;

    assert( timer->type == TP_OBJECT_TYPE_TIMER );

    RtlEnterCriticalSection( &timerqueue.cs );
    if (timer->u.timer.timer_initialized)
    {
        /* If timer was pending, remove it. */
        if (timer->u.timer.timer_pending)
        {
            list_remove( &timer->u.timer.timer_entry );
            timer->u.timer.timer_pending = FALSE;
        }

        /* If the last timer object was destroyed, then wake up the thread. */
        if (!--timerqueue.objcount)
        {
            assert( list_empty( &timerqueue.pending_timers ) );
            wake = TRUE;
        }

        timer->u.timer.timer_initialized = FALSE;
    }
    RtlLeaveCriticalSection( &timerqueue.cs );

    if (wake)
        RtlWakeAllConditionVariable( &timerqueue.update_event );
}

/***********************************************************************
 *           waitqueue_thread_proc    (internal)
 */
static void CALLBACK waitqueue_thread_proc( void *param )
{
    struct threadpool_object *objects[MAXIMUM_WAITQUEUE_OBJECTS];
    LONG update_serials[MAXIMUM_WAITQUEUE_OBJECTS];
    HANDLE handles[MAXIMUM_WAITQUEUE_OBJECTS + 1];
    struct waitqueue_bucket *bucket = param;
    struct threadpool_object *wait, *next;
    LARGE_INTEGER now, timeout;
    DWORD num_handles;
    NTSTATUS status;

    TRACE( "starting wait queue thread\n" );
    set_thread_name(L"wine_threadpool_waitqueue");

    RtlEnterCriticalSection( &waitqueue.cs );

    for (;;)
    {
        NtQuerySystemTime( &now );
        timeout.QuadPart = MAXLONGLONG;
        num_handles = 0;

        LIST_FOR_EACH_ENTRY_SAFE( wait, next, &bucket->waiting, struct threadpool_object,
                                  u.wait.wait_entry )
        {
            assert( wait->type == TP_OBJECT_TYPE_WAIT );
            assert( wait->u.wait.wait_pending );
            if (wait->u.wait.timeout <= now.QuadPart)
            {
                /* Wait object timed out. */
                if ((wait->u.wait.flags & WT_EXECUTEONLYONCE))
                {
                    list_remove( &wait->u.wait.wait_entry );
                    list_add_tail( &bucket->reserved, &wait->u.wait.wait_entry );
                    wait->u.wait.wait_pending = FALSE;
                }
                if ((wait->u.wait.flags & (WT_EXECUTEINWAITTHREAD | WT_EXECUTEINIOTHREAD)))
                {
                    InterlockedIncrement( &wait->refcount );
                    RtlEnterCriticalSection( &wait->pool->cs );
                    wait->num_pending_callbacks++;
                    tp_object_execute( wait, TRUE, NULL, NULL );
                    RtlLeaveCriticalSection( &wait->pool->cs );
                    tp_object_release( wait );
                }
                else tp_object_submit( wait, FALSE );
            }
            else
            {
                if (wait->u.wait.timeout < timeout.QuadPart)
                    timeout.QuadPart = wait->u.wait.timeout;

                assert( num_handles < MAXIMUM_WAITQUEUE_OBJECTS );
                InterlockedIncrement( &wait->refcount );
                objects[num_handles] = wait;
                /* NtWaitForMultipleObjects() fails if any invalid handles are passed, and one invalid handle
                 * should not affect other waiting items. The calling app is allowed to close waitable timer
                 * handles immediately after submission, so we need a duplicate for those in particular. */
                handles[num_handles] = wait->u.wait.duped_handle ? wait->u.wait.duped_handle : wait->u.wait.handle;
                update_serials[num_handles] = wait->update_serial;
                num_handles++;
            }
        }

        if (!bucket->objcount)
        {
            /* All wait objects have been destroyed, if no new wait objects are created
             * within some amount of time, then we can shutdown this thread. */
            assert( num_handles == 0 );
            RtlLeaveCriticalSection( &waitqueue.cs );
            timeout.QuadPart = (ULONGLONG)THREADPOOL_WORKER_TIMEOUT * -10000;
            status = NtWaitForMultipleObjects( 1, &bucket->update_event, WaitAny, bucket->alertable, &timeout );
            RtlEnterCriticalSection( &waitqueue.cs );

            if (status == STATUS_TIMEOUT && !bucket->objcount)
                break;
        }
        else
        {
            handles[num_handles] = bucket->update_event;
            RtlLeaveCriticalSection( &waitqueue.cs );
            status = NtWaitForMultipleObjects( num_handles + 1, handles, WaitAny, bucket->alertable, &timeout );
            RtlEnterCriticalSection( &waitqueue.cs );

            if (status >= STATUS_WAIT_0 && status < STATUS_WAIT_0 + num_handles)
            {
                wait = objects[status - STATUS_WAIT_0];
                assert( wait->type == TP_OBJECT_TYPE_WAIT );
                if (wait->u.wait.bucket && wait->update_serial == update_serials[status - STATUS_WAIT_0])
                {
                    /* Wait object signaled. */
                    assert( wait->u.wait.bucket == bucket );
                    if ((wait->u.wait.flags & WT_EXECUTEONLYONCE))
                    {
                        list_remove( &wait->u.wait.wait_entry );
                        list_add_tail( &bucket->reserved, &wait->u.wait.wait_entry );
                        wait->u.wait.wait_pending = FALSE;
                    }
                    if ((wait->u.wait.flags & (WT_EXECUTEINWAITTHREAD | WT_EXECUTEINIOTHREAD)))
                    {
                        RtlEnterCriticalSection( &wait->pool->cs );
                        wait->u.wait.signaled++;
                        wait->num_pending_callbacks++;
                        tp_object_execute( wait, TRUE, NULL, NULL );
                        RtlLeaveCriticalSection( &wait->pool->cs );
                    }
                    else tp_object_submit( wait, TRUE );
                }
                else
                {
                    WARN("wait object %p triggered while object was %s.\n",
                            wait, wait->u.wait.bucket ? "updated" : "destroyed");
                }
            }

            /* Release temporary references to wait objects. */
            while (num_handles)
            {
                wait = objects[--num_handles];
                assert( wait->type == TP_OBJECT_TYPE_WAIT );
                tp_object_release( wait );
            }
        }

        /* Try to merge bucket with other threads. */
        if (waitqueue.num_buckets > 1 && bucket->objcount &&
            bucket->objcount <= MAXIMUM_WAITQUEUE_OBJECTS * 1 / 3)
        {
            struct waitqueue_bucket *other_bucket;
            LIST_FOR_EACH_ENTRY( other_bucket, &waitqueue.buckets, struct waitqueue_bucket, bucket_entry )
            {
                if (other_bucket != bucket && other_bucket->objcount && other_bucket->alertable == bucket->alertable &&
                    other_bucket->objcount + bucket->objcount <= MAXIMUM_WAITQUEUE_OBJECTS * 2 / 3)
                {
                    other_bucket->objcount += bucket->objcount;
                    bucket->objcount = 0;

                    /* Update reserved list. */
                    LIST_FOR_EACH_ENTRY( wait, &bucket->reserved, struct threadpool_object, u.wait.wait_entry )
                    {
                        assert( wait->type == TP_OBJECT_TYPE_WAIT );
                        wait->u.wait.bucket = other_bucket;
                    }
                    list_move_tail( &other_bucket->reserved, &bucket->reserved );

                    /* Update waiting list. */
                    LIST_FOR_EACH_ENTRY( wait, &bucket->waiting, struct threadpool_object, u.wait.wait_entry )
                    {
                        assert( wait->type == TP_OBJECT_TYPE_WAIT );
                        wait->u.wait.bucket = other_bucket;
                    }
                    list_move_tail( &other_bucket->waiting, &bucket->waiting );

                    /* Move bucket to the end, to keep the probability of
                     * newly added wait objects as small as possible. */
                    list_remove( &bucket->bucket_entry );
                    list_add_tail( &waitqueue.buckets, &bucket->bucket_entry );

                    NtSetEvent( other_bucket->update_event, NULL );
                    break;
                }
            }
        }
    }

    /* Remove this bucket from the list. */
    list_remove( &bucket->bucket_entry );
    if (!--waitqueue.num_buckets)
        assert( list_empty( &waitqueue.buckets ) );

    RtlLeaveCriticalSection( &waitqueue.cs );

    TRACE( "terminating wait queue thread\n" );

    assert( bucket->objcount == 0 );
    assert( list_empty( &bucket->reserved ) );
    assert( list_empty( &bucket->waiting ) );
    NtClose( bucket->update_event );

    RtlFreeHeap( GetProcessHeap(), 0, bucket );
    RtlExitUserThread( 0 );
}

/***********************************************************************
 *           tp_waitqueue_lock    (internal)
 */
static NTSTATUS tp_waitqueue_lock( struct threadpool_object *wait )
{
    struct waitqueue_bucket *bucket;
    NTSTATUS status;
    HANDLE thread;
    BOOL alertable = (wait->u.wait.flags & WT_EXECUTEINIOTHREAD) != 0;
    assert( wait->type == TP_OBJECT_TYPE_WAIT );

    wait->u.wait.signaled       = 0;
    wait->u.wait.bucket         = NULL;
    wait->u.wait.wait_pending   = FALSE;
    wait->u.wait.timeout        = 0;
    wait->u.wait.handle         = NULL;
    wait->u.wait.duped_handle   = NULL;

    RtlEnterCriticalSection( &waitqueue.cs );

    /* Try to assign to existing bucket if possible. */
    LIST_FOR_EACH_ENTRY( bucket, &waitqueue.buckets, struct waitqueue_bucket, bucket_entry )
    {
        if (bucket->objcount < MAXIMUM_WAITQUEUE_OBJECTS && bucket->alertable == alertable)
        {
            list_add_tail( &bucket->reserved, &wait->u.wait.wait_entry );
            wait->u.wait.bucket = bucket;
            bucket->objcount++;

            status = STATUS_SUCCESS;
            goto out;
        }
    }

    /* Create a new bucket and corresponding worker thread. */
    bucket = RtlAllocateHeap( GetProcessHeap(), 0, sizeof(*bucket) );
    if (!bucket)
    {
        status = STATUS_NO_MEMORY;
        goto out;
    }

    bucket->objcount = 0;
    bucket->alertable = alertable;
    list_init( &bucket->reserved );
    list_init( &bucket->waiting );

    status = NtCreateEvent( &bucket->update_event, EVENT_ALL_ACCESS,
                            NULL, SynchronizationEvent, FALSE );
    if (status)
    {
        RtlFreeHeap( GetProcessHeap(), 0, bucket );
        goto out;
    }

    status = RtlCreateUserThread( GetCurrentProcess(), NULL, FALSE, 0, 0, 0,
                                  waitqueue_thread_proc, bucket, &thread, NULL );
    if (status == STATUS_SUCCESS)
    {
        list_add_tail( &waitqueue.buckets, &bucket->bucket_entry );
        waitqueue.num_buckets++;

        list_add_tail( &bucket->reserved, &wait->u.wait.wait_entry );
        wait->u.wait.bucket = bucket;
        bucket->objcount++;

        NtClose( thread );
    }
    else
    {
        NtClose( bucket->update_event );
        RtlFreeHeap( GetProcessHeap(), 0, bucket );
    }

out:
    RtlLeaveCriticalSection( &waitqueue.cs );
    return status;
}

/***********************************************************************
 *           tp_waitqueue_unlock    (internal)
 */
static void tp_waitqueue_unlock( struct threadpool_object *wait )
{
    assert( wait->type == TP_OBJECT_TYPE_WAIT );

    RtlEnterCriticalSection( &waitqueue.cs );
    if (wait->u.wait.bucket)
    {
        struct waitqueue_bucket *bucket = wait->u.wait.bucket;
        assert( bucket->objcount > 0 );

        list_remove( &wait->u.wait.wait_entry );
        wait->u.wait.bucket = NULL;
        bucket->objcount--;

        NtSetEvent( bucket->update_event, NULL );
    }
    RtlLeaveCriticalSection( &waitqueue.cs );
}

static void CALLBACK ioqueue_thread_proc( void *param )
{
    FILE_IO_COMPLETION_INFORMATION entries[THREADPOOL_IOQUEUE_BATCH_SIZE];
    struct tp_pool_action actions[THREADPOOL_IOQUEUE_BATCH_SIZE];
    struct threadpool_object *to_release[THREADPOOL_IOQUEUE_BATCH_SIZE];
    NTSTATUS status;
    ULONG count, i;

    TRACE( "starting I/O completion thread\n" );
    set_thread_name(L"wine_threadpool_ioqueue");

    for (;;)
    {
        struct threadpool *locked_pool = NULL;
        unsigned int num_actions = 0, num_releases = 0;
        BOOL check_idle = FALSE;

        status = NtRemoveIoCompletionEx( ioqueue.port, entries, ARRAY_SIZE(entries),
                                         &count, NULL, FALSE );
        if (status != STATUS_SUCCESS)
        {
            ERR( "NtRemoveIoCompletionEx failed, status %#lx.\n", status );
            count = 0;
        }

        RtlEnterCriticalSection( &ioqueue.cs );

        for (i = 0; i < count; ++i)
        {
            struct threadpool_object *io = (struct threadpool_object *)entries[i].CompletionKey;
            BOOL destroy = FALSE, skip = FALSE;

            TRACE( "io %p, iosb.Status %#lx.\n", io, entries[i].IoStatusBlock.Status );

            if (!io)
                continue;

            if (io->pool != locked_pool)
            {
                if (locked_pool)
                    RtlLeaveCriticalSection( &locked_pool->cs );
                locked_pool = io->pool;
                RtlEnterCriticalSection( &locked_pool->cs );
            }

            if (io->shutdown)
                continue;

            if (io->u.io.shutting_down)
            {
                if (!io->u.io.pending_count)
                {
                    if (io->u.io.skipped_count)
                        --io->u.io.skipped_count;

                    if (io->u.io.skipped_count)
                        skip = TRUE;
                    else
                        destroy = TRUE;
                }
            }

            if (skip)
                continue;

            if (destroy)
            {
                --ioqueue.objcount;
                TRACE( "Releasing io %p.\n", io );
                io->shutdown = TRUE;
                to_release[num_releases++] = io;
            }
            else
            {
                TRACE( "pending_count %u.\n", io->u.io.pending_count );

                if (io->u.io.pending_count)
                {
                    struct io_completion *completion;
                    struct tp_pool_action action;

                    --io->u.io.pending_count;
                    if (!array_reserve( (void **)&io->u.io.completions, &io->u.io.completion_max,
                            io->u.io.completion_count + 1, sizeof(*io->u.io.completions) ))
                    {
                        ERR( "Failed to allocate memory.\n" );
                        continue;
                    }

                    completion = &io->u.io.completions[io->u.io.completion_count++];
                    completion->iosb = entries[i].IoStatusBlock;
                    completion->cvalue = entries[i].CompletionValue;

                    tp_object_submit_locked( io, FALSE, &action );
                    if (action.wake_worker || action.spawn_worker || action.arm_monitor)
                        actions[num_actions++] = action;
                }
            }
        }

        if (locked_pool)
            RtlLeaveCriticalSection( &locked_pool->cs );

        if (!ioqueue.objcount)
        {
            if (num_actions || num_releases)
            {
                check_idle = TRUE;
                RtlLeaveCriticalSection( &ioqueue.cs );
            }
            else
            {
                LARGE_INTEGER timeout;
                /* All I/O objects have been destroyed; if no new objects are
                 * created within some amount of time, then we can shutdown this
                 * thread. */
                timeout.QuadPart = (ULONGLONG)THREADPOOL_WORKER_TIMEOUT * -10000;
                if (RtlSleepConditionVariableCS( &ioqueue.update_event, &ioqueue.cs,
                        &timeout ) == STATUS_TIMEOUT && !ioqueue.objcount)
                    break;
                RtlLeaveCriticalSection( &ioqueue.cs );
                continue;
            }
        }
        else
        {
            RtlLeaveCriticalSection( &ioqueue.cs );
        }

        for (i = 0; i < num_actions; ++i)
            tp_pool_execute_action_unlocked( &actions[i] );

        for (i = 0; i < num_releases; ++i)
            tp_object_release( to_release[i] );

        if (check_idle)
        {
            RtlEnterCriticalSection( &ioqueue.cs );
            if (!ioqueue.objcount)
            {
                LARGE_INTEGER timeout;
                timeout.QuadPart = (ULONGLONG)THREADPOOL_WORKER_TIMEOUT * -10000;
                if (RtlSleepConditionVariableCS( &ioqueue.update_event, &ioqueue.cs,
                        &timeout ) == STATUS_TIMEOUT && !ioqueue.objcount)
                    break;
            }
            RtlLeaveCriticalSection( &ioqueue.cs );
        }
    }

    ioqueue.thread_running = FALSE;
    RtlLeaveCriticalSection( &ioqueue.cs );

    TRACE( "terminating I/O completion thread\n" );

    RtlExitUserThread( 0 );
}

static NTSTATUS tp_ioqueue_lock( struct threadpool_object *io, HANDLE file )
{
    NTSTATUS status = STATUS_SUCCESS;
    BOOL wake = FALSE;

    assert( io->type == TP_OBJECT_TYPE_IO );

    RtlEnterCriticalSection( &ioqueue.cs );

    if (!ioqueue.port && (status = NtCreateIoCompletion( &ioqueue.port,
            IO_COMPLETION_ALL_ACCESS, NULL, 0 )))
    {
        RtlLeaveCriticalSection( &ioqueue.cs );
        return status;
    }

    if (!ioqueue.thread_running)
    {
        HANDLE thread;

        if (!(status = RtlCreateUserThread( GetCurrentProcess(), NULL, FALSE,
                                            0, 0, 0, ioqueue_thread_proc, NULL, &thread, NULL )))
        {
            ioqueue.thread_running = TRUE;
            NtClose( thread );
        }
    }

    if (status == STATUS_SUCCESS)
    {
        FILE_COMPLETION_INFORMATION info;
        IO_STATUS_BLOCK iosb;

        info.CompletionPort = ioqueue.port;
        info.CompletionKey = (ULONG_PTR)io;

        status = NtSetInformationFile( file, &iosb, &info, sizeof(info), FileCompletionInformation );
    }

    if (status == STATUS_SUCCESS)
    {
        if (!ioqueue.objcount++)
            wake = TRUE;
    }

    RtlLeaveCriticalSection( &ioqueue.cs );

    if (wake)
        RtlWakeConditionVariable( &ioqueue.update_event );

    return status;
}

/***********************************************************************
 *           tp_threadpool_alloc    (internal)
 *
 * Allocates a new threadpool object.
 */
static NTSTATUS tp_threadpool_alloc( struct threadpool **out )
{
    IMAGE_NT_HEADERS *nt = RtlImageNtHeader( NtCurrentTeb()->Peb->ImageBaseAddress );
    struct threadpool *pool;
    unsigned int i;

    pool = RtlAllocateHeap( GetProcessHeap(), 0, sizeof(*pool) );
    if (!pool)
        return STATUS_NO_MEMORY;

    pool->refcount              = 1;

    RtlInitializeCriticalSectionEx( &pool->cs, THREADPOOL_CS_SPIN_COUNT,
                                    RTL_CRITICAL_SECTION_FLAG_FORCE_DEBUG_INFO );
    pool->cs.DebugInfo->Spare[0] = (DWORD_PTR)(__FILE__ ": threadpool.cs");

    for (i = 0; i < ARRAY_SIZE(pool->pools); ++i)
        list_init( &pool->pools[i] );
    RtlInitializeConditionVariable( &pool->update_event );

    pool->objcount                = 0;
    pool->shutdown                = FALSE;
    pool->max_workers             = 500;
    pool->min_workers             = 0;
    pool->fast_max_workers        = tp_default_fast_max_workers( pool->max_workers );
    pool->num_workers             = 0;
    pool->num_pending_items       = 0;
    pool->num_pending_long_items  = 0;
    pool->num_running_workers     = 0;
    pool->num_long_workers        = 0;
    pool->num_sleepers            = 0;
    pool->num_pending_wakes       = 0;
    pool->completed_callbacks     = 0;
    pool->monitor_armed           = FALSE;
    pool->last_oversub_completed  = 0;
    pool->last_oversub_time_ms    = 0;
    pool->oversub_busy_since_ms   = 0;
    pool->oversub_stall_streak    = 0;
    memset( &pool->monitor_entry, 0, sizeof(pool->monitor_entry) );
    list_init( &pool->simple_freelist );
    pool->simple_freelist_count   = 0;
    pool->stack_info.StackReserve = nt->OptionalHeader.SizeOfStackReserve;
    pool->stack_info.StackCommit  = nt->OptionalHeader.SizeOfStackCommit;
    pool->timeout = (ULONGLONG)THREADPOOL_WORKER_TIMEOUT * -10000;

    TRACE( "allocated threadpool %p\n", pool );

    *out = pool;
    return STATUS_SUCCESS;
}

/***********************************************************************
 *           tp_threadpool_shutdown    (internal)
 *
 * Prepares the shutdown of a threadpool object and notifies all worker
 * threads to terminate (after all remaining work items have been
 * processed).
 */
static void tp_threadpool_shutdown( struct threadpool *pool )
{
    BOOL wake, wake_monitor;

    assert( pool != tp_read_ptr_acquire( &default_threadpool ) );

    RtlEnterCriticalSection( &pool->cs );
    pool->shutdown = TRUE;
    wake = (pool->num_sleepers > 0);
    wake_monitor = pool->monitor_armed;
    pool->num_pending_wakes = pool->num_sleepers;
    RtlLeaveCriticalSection( &pool->cs );

    if (wake)
        RtlWakeAllConditionVariable( &pool->update_event );
    if (wake_monitor)
        tp_oversub_monitor_notify();
}

/***********************************************************************
 *           tp_threadpool_release    (internal)
 *
 * Releases a reference to a threadpool object.
 */
static BOOL tp_threadpool_release( struct threadpool *pool )
{
    struct list *ptr;
    unsigned int i;

    if (InterlockedDecrement( &pool->refcount ))
        return FALSE;

    TRACE( "destroying threadpool %p\n", pool );

    assert( pool->shutdown );
    assert( !pool->objcount );
    assert( !pool->num_pending_items );
    assert( !pool->num_pending_long_items );
    assert( !pool->num_running_workers );
    assert( !pool->num_long_workers );
    assert( !pool->monitor_armed );
    for (i = 0; i < ARRAY_SIZE(pool->pools); ++i)
        assert( list_empty( &pool->pools[i] ) );

    while ((ptr = list_head( &pool->simple_freelist )))
    {
        struct threadpool_object *object = LIST_ENTRY( ptr, struct threadpool_object, pool_entry );
        list_remove( ptr );
        pool->simple_freelist_count--;
        RtlFreeHeap( GetProcessHeap(), 0, object );
    }
    assert( !pool->simple_freelist_count );

    pool->cs.DebugInfo->Spare[0] = 0;
    RtlDeleteCriticalSection( &pool->cs );

    RtlFreeHeap( GetProcessHeap(), 0, pool );
    return TRUE;
}

static NTSTATUS tp_get_default_threadpool( struct threadpool **out )
{
    struct threadpool *pool = tp_read_ptr_acquire( &default_threadpool );

    if (!pool)
    {
        NTSTATUS status = tp_threadpool_alloc( &pool );
        if (status != STATUS_SUCCESS)
            return status;

        if (InterlockedCompareExchangePointer( (void **)&default_threadpool, pool, NULL ) != NULL)
        {
            tp_threadpool_shutdown( pool );
            tp_threadpool_release( pool );
            pool = tp_read_ptr_acquire( &default_threadpool );
        }
    }

    *out = pool;
    return STATUS_SUCCESS;
}

/***********************************************************************
 *           tp_threadpool_lock    (internal)
 *
 * Acquires a lock on a threadpool, specified with an TP_CALLBACK_ENVIRON
 * block. When the lock is acquired successfully, it is guaranteed that
 * there is at least one worker thread to process tasks.
 */
static NTSTATUS tp_threadpool_lock( struct threadpool **out, TP_CALLBACK_ENVIRON *environment )
{
    struct threadpool *pool = NULL;
    NTSTATUS status = STATUS_SUCCESS;

    if (environment)
    {
        /* Validate environment parameters. */
        if (environment->Version == 3)
        {
            TP_CALLBACK_ENVIRON_V3 *environment3 = (TP_CALLBACK_ENVIRON_V3 *)environment;

            switch (environment3->CallbackPriority)
            {
                case TP_CALLBACK_PRIORITY_HIGH:
                case TP_CALLBACK_PRIORITY_NORMAL:
                case TP_CALLBACK_PRIORITY_LOW:
                    break;
                default:
                    return STATUS_INVALID_PARAMETER;
            }
        }

        pool = (struct threadpool *)environment->Pool;
    }

    if (!pool)
    {
        status = tp_get_default_threadpool( &pool );
        if (status != STATUS_SUCCESS)
            return status;
    }

    RtlEnterCriticalSection( &pool->cs );

    /* Make sure that the threadpool has at least one thread without holding pool->cs
     * across RtlCreateUserThread(). */
    while (!pool->num_workers)
    {
        TP_POOL_STACK_INFORMATION stack_info = pool->stack_info;
        pool->num_workers++;
        InterlockedIncrement( &pool->refcount );
        RtlLeaveCriticalSection( &pool->cs );

        status = tp_spawn_worker_thread_unlocked( pool, &stack_info );
        if (status != STATUS_SUCCESS)
        {
            tp_rollback_worker_spawn( pool );
            return status;
        }

        RtlEnterCriticalSection( &pool->cs );
    }

    /* Keep a reference, and increment objcount to ensure that the
     * last thread doesn't terminate. */
    InterlockedIncrement( &pool->refcount );
    pool->objcount++;

    RtlLeaveCriticalSection( &pool->cs );

    *out = pool;
    return STATUS_SUCCESS;
}

/***********************************************************************
 *           tp_threadpool_unlock    (internal)
 *
 * Releases a lock on a threadpool.
 */
static void tp_threadpool_unlock( struct threadpool *pool )
{
    RtlEnterCriticalSection( &pool->cs );
    pool->objcount--;
    RtlLeaveCriticalSection( &pool->cs );
    tp_threadpool_release( pool );
}

/***********************************************************************
 *           tp_group_alloc    (internal)
 *
 * Allocates a new threadpool group object.
 */
static NTSTATUS tp_group_alloc( struct threadpool_group **out )
{
    struct threadpool_group *group;

    group = RtlAllocateHeap( GetProcessHeap(), 0, sizeof(*group) );
    if (!group)
        return STATUS_NO_MEMORY;

    group->refcount     = 1;
    group->shutdown     = FALSE;

    RtlInitializeCriticalSectionEx( &group->cs, THREADPOOL_CS_SPIN_COUNT,
                                    RTL_CRITICAL_SECTION_FLAG_FORCE_DEBUG_INFO );
    group->cs.DebugInfo->Spare[0] = (DWORD_PTR)(__FILE__ ": threadpool_group.cs");

    list_init( &group->members );

    TRACE( "allocated group %p\n", group );

    *out = group;
    return STATUS_SUCCESS;
}

/***********************************************************************
 *           tp_group_shutdown    (internal)
 *
 * Marks the group object for shutdown.
 */
static void tp_group_shutdown( struct threadpool_group *group )
{
    group->shutdown = TRUE;
}

/***********************************************************************
 *           tp_group_release    (internal)
 *
 * Releases a reference to a group object.
 */
static BOOL tp_group_release( struct threadpool_group *group )
{
    if (InterlockedDecrement( &group->refcount ))
        return FALSE;

    TRACE( "destroying group %p\n", group );

    assert( group->shutdown );
    assert( list_empty( &group->members ) );

    group->cs.DebugInfo->Spare[0] = 0;
    RtlDeleteCriticalSection( &group->cs );

    RtlFreeHeap( GetProcessHeap(), 0, group );
    return TRUE;
}

/***********************************************************************
 *           tp_object_initialize    (internal)
 *
 * Initializes members of a threadpool object.
 */
static void tp_object_initialize( struct threadpool_object *object, struct threadpool *pool,
                                  PVOID userdata, TP_CALLBACK_ENVIRON *environment )
{
    BOOL is_simple_callback = (object->type == TP_OBJECT_TYPE_SIMPLE);

    object->refcount                = 1;
    object->shutdown                = FALSE;
    object->holds_pool_ref          = TRUE;

    object->pool                    = pool;
    object->group                   = NULL;
    object->userdata                = userdata;
    object->group_cancel_callback   = NULL;
    object->finalization_callback   = NULL;
    object->may_run_long            = 0;
    object->race_dll                = NULL;
    object->priority                = TP_CALLBACK_PRIORITY_NORMAL;

    memset( &object->group_entry, 0, sizeof(object->group_entry) );
    object->is_group_member         = FALSE;

    memset( &object->pool_entry, 0, sizeof(object->pool_entry) );
    RtlInitializeConditionVariable( &object->finished_event );
    RtlInitializeConditionVariable( &object->group_finished_event );
    object->completed_event         = NULL;
    object->num_pending_callbacks   = 0;
    object->num_running_callbacks   = 0;
    object->num_associated_callbacks = 0;
    object->num_finished_waiters    = 0;
    object->num_group_finished_waiters = 0;
    object->update_serial           = 0;

    if (environment)
    {
        if (environment->Version != 1 && environment->Version != 3)
            FIXME( "unsupported environment version %lu\n", environment->Version );

        object->group = impl_from_TP_CLEANUP_GROUP( environment->CleanupGroup );
        object->group_cancel_callback   = environment->CleanupGroupCancelCallback;
        object->finalization_callback   = environment->FinalizationCallback;
        object->may_run_long            = environment->u.s.LongFunction != 0;
        object->race_dll                = environment->RaceDll;
        if (environment->Version == 3)
        {
            TP_CALLBACK_ENVIRON_V3 *environment_v3 = (TP_CALLBACK_ENVIRON_V3 *)environment;

            object->priority = environment_v3->CallbackPriority;
            assert( object->priority < ARRAY_SIZE(pool->pools) );
        }

        if (environment->ActivationContext)
            FIXME( "activation context not supported yet\n" );

        if (environment->u.s.Persistent)
            FIXME( "persistent threads not supported yet\n" );
    }

    if (object->race_dll)
        LdrAddRefDll( 0, object->race_dll );

    TRACE( "allocated object %p of type %u\n", object, object->type );

    /* For simple callbacks we have to run tp_object_submit before adding this object
     * to the cleanup group. As soon as the cleanup group members are released ->shutdown
     * will be set, and tp_object_submit would fail with an assertion. */

    if (is_simple_callback)
        tp_object_submit( object, FALSE );

    if (object->group)
    {
        struct threadpool_group *group = object->group;
        InterlockedIncrement( &group->refcount );

        RtlEnterCriticalSection( &group->cs );
        list_add_tail( &group->members, &object->group_entry );
        object->is_group_member = TRUE;
        RtlLeaveCriticalSection( &group->cs );
    }

    if (is_simple_callback)
        tp_object_release( object );
}

/***********************************************************************
 *           tp_object_submit_locked    (internal)
 *
 * Enqueues a threadpool object callback while holding object->pool->cs
 * and records any wake/spawn action to execute once pool->cs is dropped.
 */
static void tp_object_submit_locked( struct threadpool_object *object, BOOL signaled,
                                     struct tp_pool_action *action )
{
    struct threadpool *pool = object->pool;

    assert( !object->shutdown );
    assert( !pool->shutdown );

    /* Queue work item and increment refcount. */
    InterlockedIncrement( &object->refcount );
    if (!object->num_pending_callbacks++)
        list_add_tail( &pool->pools[object->priority], &object->pool_entry );
    pool->num_pending_items++;
    if (object->may_run_long)
        pool->num_pending_long_items++;

    /* Count how often the object was signaled. */
    if (object->type == TP_OBJECT_TYPE_WAIT && signaled)
        object->u.wait.signaled++;

    tp_pool_plan_wakeup_locked( pool, object->may_run_long, action );
}

/***********************************************************************
 *           tp_object_submit    (internal)
 *
 * Submits a threadpool object to the associated threadpool. This
 * function has to be VOID because TpPostWork can never fail on Windows.
 */
static void tp_object_submit( struct threadpool_object *object, BOOL signaled )
{
    struct threadpool *pool = object->pool;
    struct tp_pool_action action;

    RtlEnterCriticalSection( &pool->cs );
    tp_object_submit_locked( object, signaled, &action );
    RtlLeaveCriticalSection( &pool->cs );

    tp_pool_execute_action_unlocked( &action );
}

static BOOL object_is_finished( struct threadpool_object *object, BOOL group )
{
    if (object->num_pending_callbacks)
        return FALSE;
    if (object->type == TP_OBJECT_TYPE_IO && object->u.io.pending_count)
        return FALSE;

    if (group)
        return !object->num_running_callbacks;
    else
        return !object->num_associated_callbacks;
}

/***********************************************************************
 *           tp_object_cancel    (internal)
 *
 * Cancels all currently pending callbacks for a specific object.
 */
static void tp_object_cancel( struct threadpool_object *object )
{
    struct threadpool *pool = object->pool;
    LONG pending_callbacks = 0;
    BOOL wake_group = FALSE, wake_finished = FALSE;

    RtlEnterCriticalSection( &pool->cs );
    if (object->num_pending_callbacks)
    {
        pending_callbacks = object->num_pending_callbacks;
        object->num_pending_callbacks = 0;
        assert( pool->num_pending_items >= pending_callbacks );
        pool->num_pending_items -= pending_callbacks;
        if (object->may_run_long)
        {
            assert( pool->num_pending_long_items >= pending_callbacks );
            pool->num_pending_long_items -= pending_callbacks;
        }
        list_remove( &object->pool_entry );

        if (object->type == TP_OBJECT_TYPE_WAIT)
            object->u.wait.signaled = 0;
        else if (object->type == TP_OBJECT_TYPE_IO)
        {
            assert( object->u.io.completion_count >= (unsigned int)pending_callbacks );
            object->u.io.completion_count -= pending_callbacks;
        }
    }
    if (object->type == TP_OBJECT_TYPE_IO)
    {
        object->u.io.skipped_count += object->u.io.pending_count;
        object->u.io.pending_count = 0;
    }
    if (object->num_group_finished_waiters && object_is_finished( object, TRUE ))
        wake_group = TRUE;
    if (object->num_finished_waiters && object_is_finished( object, FALSE ))
        wake_finished = TRUE;
    if ((wake_group || wake_finished) && !pending_callbacks)
        InterlockedIncrement( &object->refcount );
    RtlLeaveCriticalSection( &pool->cs );

    if (wake_group)
        RtlWakeAllConditionVariable( &object->group_finished_event );
    if (wake_finished)
        RtlWakeAllConditionVariable( &object->finished_event );
    if ((wake_group || wake_finished) && !pending_callbacks)
        tp_object_release( object );

    while (pending_callbacks--)
        tp_object_release( object );
}

/***********************************************************************
 *           tp_object_wait    (internal)
 *
 * Waits until all pending and running callbacks of a specific object
 * have been processed.
 */
static void tp_object_wait( struct threadpool_object *object, BOOL group_wait )
{
    struct threadpool *pool = object->pool;

    RtlEnterCriticalSection( &pool->cs );
    if (!object_is_finished( object, group_wait ))
    {
        LONG *waiters = group_wait ? &object->num_group_finished_waiters : &object->num_finished_waiters;
        RTL_CONDITION_VARIABLE *event = group_wait ? &object->group_finished_event : &object->finished_event;

        (*waiters)++;
        do
        {
            RtlSleepConditionVariableCS( event, &pool->cs, NULL );
        }
        while (!object_is_finished( object, group_wait ));
        (*waiters)--;
    }
    RtlLeaveCriticalSection( &pool->cs );
}

static void tp_ioqueue_unlock( struct threadpool_object *io )
{
    assert( io->type == TP_OBJECT_TYPE_IO );

    RtlEnterCriticalSection( &ioqueue.cs );

    assert(ioqueue.objcount);

    if (!io->shutdown && !--ioqueue.objcount)
        NtSetIoCompletion( ioqueue.port, 0, 0, STATUS_SUCCESS, 0 );

    RtlLeaveCriticalSection( &ioqueue.cs );
}

/***********************************************************************
 *           tp_object_prepare_shutdown    (internal)
 *
 * Prepares a threadpool object for shutdown.
 */
static void tp_object_prepare_shutdown( struct threadpool_object *object )
{
    if (object->type == TP_OBJECT_TYPE_TIMER)
        tp_timerqueue_unlock( object );
    else if (object->type == TP_OBJECT_TYPE_WAIT)
        tp_waitqueue_unlock( object );
    else if (object->type == TP_OBJECT_TYPE_IO)
        tp_ioqueue_unlock( object );
}

static void tp_wait_close_duped_handle( struct threadpool_object *wait )
{
    if (wait->u.wait.duped_handle)
    {
        NtClose( wait->u.wait.duped_handle );
        wait->u.wait.duped_handle = NULL;
    }
}

/***********************************************************************
 *           tp_object_destroy    (internal)
 *
 * Destroys a threadpool object whose reference count has reached zero.
 * Must be called without holding object->pool->cs.
 */
static void tp_object_destroy( struct threadpool_object *object )
{
    TRACE( "destroying object %p of type %u\n", object, object->type );

    assert( object->shutdown );
    assert( !object->num_pending_callbacks );
    assert( !object->num_running_callbacks );
    assert( !object->num_associated_callbacks );

    /* release reference to the group */
    if (object->group)
    {
        struct threadpool_group *group = object->group;

        RtlEnterCriticalSection( &group->cs );
        if (object->is_group_member)
        {
            list_remove( &object->group_entry );
            object->is_group_member = FALSE;
        }
        RtlLeaveCriticalSection( &group->cs );

        tp_group_release( group );
    }

    if (object->type == TP_OBJECT_TYPE_WAIT)
        tp_wait_close_duped_handle( object );
    else if (object->type == TP_OBJECT_TYPE_IO)
        RtlFreeHeap( GetProcessHeap(), 0, object->u.io.completions );

    if (object->holds_pool_ref)
        tp_threadpool_unlock( object->pool );

    if (object->race_dll)
        LdrUnloadDll( object->race_dll );

    if (object->completed_event && object->completed_event != INVALID_HANDLE_VALUE)
        NtSetEvent( object->completed_event, NULL );

    RtlFreeHeap( GetProcessHeap(), 0, object );
}

/***********************************************************************
 *           tp_object_release    (internal)
 *
 * Releases a reference to a threadpool object.
 */
static BOOL tp_object_release( struct threadpool_object *object )
{
    if (InterlockedDecrement( &object->refcount ))
        return FALSE;

    tp_object_destroy( object );
    return TRUE;
}

static struct list *threadpool_get_next_item( const struct threadpool *pool )
{
    struct list *ptr;
    unsigned int i;

    for (i = 0; i < ARRAY_SIZE(pool->pools); ++i)
    {
        if ((ptr = list_head( &pool->pools[i] )))
            break;
    }

    return ptr;
}

/***********************************************************************
 *           tp_object_execute    (internal)
 *
 * Executes a threadpool object callback, object->pool->cs has to be
 * held.
 */
static void tp_object_execute( struct threadpool_object *object, BOOL wait_thread,
                               BOOL *wake_group_out, BOOL *wake_finished_out )
{
    TP_CALLBACK_INSTANCE *callback_instance;
    struct threadpool_instance instance;
    struct io_completion completion;
    struct threadpool *pool = object->pool;
    TP_WAIT_RESULT wait_result = 0;
    BOOL wake_group = FALSE, wake_finished = FALSE, long_counted = FALSE;
    NTSTATUS status;

    object->num_pending_callbacks--;

    /* For wait objects check if they were signaled or have timed out. */
    if (object->type == TP_OBJECT_TYPE_WAIT)
    {
        wait_result = object->u.wait.signaled ? WAIT_OBJECT_0 : WAIT_TIMEOUT;
        if (wait_result == WAIT_OBJECT_0) object->u.wait.signaled--;
    }
    else if (object->type == TP_OBJECT_TYPE_IO)
    {
        assert( object->u.io.completion_count );
        completion = object->u.io.completions[--object->u.io.completion_count];
    }

    /* Leave critical section and do the actual callback. */
    if (!wait_thread)
    {
        pool->num_running_workers++;
        if (object->may_run_long)
        {
            pool->num_long_workers++;
            long_counted = TRUE;
        }
    }
    object->num_associated_callbacks++;
    object->num_running_callbacks++;
    RtlLeaveCriticalSection( &pool->cs );
    if (wait_thread) RtlLeaveCriticalSection( &waitqueue.cs );

    /* Initialize threadpool instance struct. */
    callback_instance = (TP_CALLBACK_INSTANCE *)&instance;
    instance.object                     = object;
    instance.threadid                   = GetCurrentThreadId();
    instance.associated                 = TRUE;
    instance.may_run_long               = object->may_run_long;
    instance.wait_thread                = wait_thread;
    instance.long_counted               = long_counted;
    instance.cleanup.critical_section   = NULL;
    instance.cleanup.mutex              = NULL;
    instance.cleanup.semaphore          = NULL;
    instance.cleanup.semaphore_count    = 0;
    instance.cleanup.event              = NULL;
    instance.cleanup.library            = NULL;

    switch (object->type)
    {
        case TP_OBJECT_TYPE_SIMPLE:
        {
            TRACE( "executing simple callback %p(%p, %p)\n",
                   object->u.simple.callback, callback_instance, object->userdata );
            object->u.simple.callback( callback_instance, object->userdata );
            TRACE( "callback %p returned\n", object->u.simple.callback );
            break;
        }

        case TP_OBJECT_TYPE_RTL_WORK:
        {
            TRACE( "executing work item %p(%p)\n",
                   object->u.rtl_work.callback, object->userdata );
            object->u.rtl_work.callback( object->userdata );
            TRACE( "work item %p returned\n", object->u.rtl_work.callback );
            break;
        }

        case TP_OBJECT_TYPE_WORK:
        {
            TRACE( "executing work callback %p(%p, %p, %p)\n",
                   object->u.work.callback, callback_instance, object->userdata, object );
            object->u.work.callback( callback_instance, object->userdata, (TP_WORK *)object );
            TRACE( "callback %p returned\n", object->u.work.callback );
            break;
        }

        case TP_OBJECT_TYPE_TIMER:
        {
            TRACE( "executing timer callback %p(%p, %p, %p)\n",
                   object->u.timer.callback, callback_instance, object->userdata, object );
            object->u.timer.callback( callback_instance, object->userdata, (TP_TIMER *)object );
            TRACE( "callback %p returned\n", object->u.timer.callback );
            break;
        }

        case TP_OBJECT_TYPE_WAIT:
        {
            TRACE( "executing wait callback %p(%p, %p, %p, %lu)\n",
                   object->u.wait.callback, callback_instance, object->userdata, object, wait_result );
            object->u.wait.callback( callback_instance, object->userdata, (TP_WAIT *)object, wait_result );
            TRACE( "callback %p returned\n", object->u.wait.callback );
            break;
        }

        case TP_OBJECT_TYPE_IO:
        {
            TRACE( "executing I/O callback %p(%p, %p, %#Ix, %p, %p)\n",
                    object->u.io.callback, callback_instance, object->userdata,
                    completion.cvalue, &completion.iosb, (TP_IO *)object );
            object->u.io.callback( callback_instance, object->userdata,
                    (void *)completion.cvalue, &completion.iosb, (TP_IO *)object );
            TRACE( "callback %p returned\n", object->u.io.callback );
            break;
        }

        default:
            assert(0);
            break;
    }

    /* Execute finalization callback. */
    if (object->finalization_callback)
    {
        TRACE( "executing finalization callback %p(%p, %p)\n",
               object->finalization_callback, callback_instance, object->userdata );
        object->finalization_callback( callback_instance, object->userdata );
        TRACE( "callback %p returned\n", object->finalization_callback );
    }

    /* Execute cleanup tasks. */
    if (instance.cleanup.critical_section)
    {
        RtlLeaveCriticalSection( instance.cleanup.critical_section );
    }
    if (instance.cleanup.mutex)
    {
        status = NtReleaseMutant( instance.cleanup.mutex, NULL );
        if (status != STATUS_SUCCESS) goto skip_cleanup;
    }
    if (instance.cleanup.semaphore)
    {
        status = NtReleaseSemaphore( instance.cleanup.semaphore, instance.cleanup.semaphore_count, NULL );
        if (status != STATUS_SUCCESS) goto skip_cleanup;
    }
    if (instance.cleanup.event)
    {
        status = NtSetEvent( instance.cleanup.event, NULL );
        if (status != STATUS_SUCCESS) goto skip_cleanup;
    }
    if (instance.cleanup.library)
    {
        LdrUnloadDll( instance.cleanup.library );
    }

skip_cleanup:
    if (wait_thread) RtlEnterCriticalSection( &waitqueue.cs );
    RtlEnterCriticalSection( &pool->cs );

    if (!wait_thread)
    {
        assert( pool->num_running_workers > 0 );
        pool->num_running_workers--;
        if (instance.long_counted)
        {
            assert( pool->num_long_workers > 0 );
            pool->num_long_workers--;
        }
        pool->completed_callbacks++;
    }

    /* Simple callbacks are automatically shutdown after execution. */
    if (object->type == TP_OBJECT_TYPE_SIMPLE || object->type == TP_OBJECT_TYPE_RTL_WORK)
        object->shutdown = TRUE;

    object->num_running_callbacks--;
    if (object->num_group_finished_waiters && object_is_finished( object, TRUE ))
        wake_group = TRUE;

    if (instance.associated)
    {
        object->num_associated_callbacks--;
        if (object->num_finished_waiters && object_is_finished( object, FALSE ))
            wake_finished = TRUE;
    }

    if (wake_group_out)
        *wake_group_out = wake_group;
    else if (wake_group)
        RtlWakeAllConditionVariable( &object->group_finished_event );

    if (wake_finished_out)
        *wake_finished_out = wake_finished;
    else if (wake_finished)
        RtlWakeAllConditionVariable( &object->finished_event );
}

/***********************************************************************
 *           threadpool_worker_proc    (internal)
 */
static void CALLBACK threadpool_worker_proc( void *param )
{
    struct threadpool *pool = param;
    LARGE_INTEGER timeout;
    struct list *ptr;

    TRACE( "starting worker thread for pool %p\n", pool );
    set_thread_name(L"wine_threadpool_worker");

    RtlEnterCriticalSection( &pool->cs );
    for (;;)
    {
        while ((ptr = threadpool_get_next_item( pool )))
        {
            struct threadpool_object *object = LIST_ENTRY( ptr, struct threadpool_object, pool_entry );
            BOOL wake_group = FALSE, wake_finished = FALSE;

            assert( object->num_pending_callbacks > 0 );
            assert( pool->num_pending_items > 0 );

            /* If further pending callbacks are queued, move the work item to
             * the end of the pool list. Otherwise remove it from the pool. */
            list_remove( &object->pool_entry );
            if (object->num_pending_callbacks > 1)
                list_add_tail( &pool->pools[object->priority], &object->pool_entry );

            pool->num_pending_items--;
            if (object->may_run_long)
            {
                assert( pool->num_pending_long_items > 0 );
                pool->num_pending_long_items--;
            }
            tp_object_execute( object, FALSE, &wake_group, &wake_finished );

            if (!object->holds_pool_ref)
            {
                assert( object->refcount == 1 );
                assert( !wake_group && !wake_finished );
                pool->objcount--;
                if (pool->simple_freelist_count < THREADPOOL_SIMPLE_FREELIST_MAX)
                {
                    list_add_head( &pool->simple_freelist, &object->pool_entry );
                    pool->simple_freelist_count++;
                }
                else
                {
                    RtlLeaveCriticalSection( &pool->cs );
                    RtlFreeHeap( GetProcessHeap(), 0, object );
                    RtlEnterCriticalSection( &pool->cs );
                }
                continue;
            }

            if (wake_group || wake_finished)
            {
                /* Keep our reference to object until after waking waiters outside pool->cs. */
                RtlLeaveCriticalSection( &pool->cs );
                if (wake_group)
                    RtlWakeAllConditionVariable( &object->group_finished_event );
                if (wake_finished)
                    RtlWakeAllConditionVariable( &object->finished_event );
                tp_object_release( object );
                RtlEnterCriticalSection( &pool->cs );
            }
            else if (!InterlockedDecrement( &object->refcount ))
            {
                /* Run final destruction outside pool->cs to avoid holding pool->cs across
                 * group->cs, LdrUnloadDll, NtSetEvent, and RtlFreeHeap. */
                RtlLeaveCriticalSection( &pool->cs );
                tp_object_destroy( object );
                RtlEnterCriticalSection( &pool->cs );
            }
        }

        /* Shutdown worker thread if requested. */
        if (pool->shutdown)
            break;

        /* Wait for new tasks or until the timeout expires. A thread only terminates
         * when no new tasks are available, and the number of threads can be
         * decreased without violating the min_workers limit. An exception is when
         * min_workers == 0, then objcount is used to detect if the last thread
         * can be terminated. */
        timeout.QuadPart = pool->timeout;
        pool->num_sleepers++;
        {
            NTSTATUS wait_status = RtlSleepConditionVariableCS( &pool->update_event, &pool->cs, &timeout );
            pool->num_sleepers--;
            if (pool->num_pending_wakes > 0)
                pool->num_pending_wakes--;

            if (wait_status == STATUS_TIMEOUT &&
                !threadpool_get_next_item( pool ) && (pool->num_workers > max( pool->min_workers, 1 ) ||
                (!pool->min_workers && !pool->objcount)))
            {
                break;
            }
        }
    }
    pool->num_workers--;
    RtlLeaveCriticalSection( &pool->cs );

    TRACE( "terminating worker thread for pool %p\n", pool );
    tp_threadpool_release( pool );
    RtlExitUserThread( 0 );
}

/***********************************************************************
 *           TpAllocCleanupGroup    (NTDLL.@)
 */
NTSTATUS WINAPI TpAllocCleanupGroup( TP_CLEANUP_GROUP **out )
{
    TRACE( "%p\n", out );

    return tp_group_alloc( (struct threadpool_group **)out );
}

/***********************************************************************
 *           TpAllocIoCompletion    (NTDLL.@)
 */
NTSTATUS WINAPI TpAllocIoCompletion( TP_IO **out, HANDLE file, PTP_IO_CALLBACK callback,
                                     void *userdata, TP_CALLBACK_ENVIRON *environment )
{
    struct threadpool_object *object;
    struct threadpool *pool;
    NTSTATUS status;

    TRACE( "%p %p %p %p %p\n", out, file, callback, userdata, environment );

    if (!(object = RtlAllocateHeap( GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*object) )))
        return STATUS_NO_MEMORY;

    if ((status = tp_threadpool_lock( &pool, environment )))
    {
        RtlFreeHeap( GetProcessHeap(), 0, object );
        return status;
    }

    object->type = TP_OBJECT_TYPE_IO;
    object->u.io.callback = callback;
    if (!(object->u.io.completions = RtlAllocateHeap( GetProcessHeap(), 0, 8 * sizeof(*object->u.io.completions) )))
    {
        tp_threadpool_unlock( pool );
        RtlFreeHeap( GetProcessHeap(), 0, object );
        return STATUS_NO_MEMORY;
    }
    object->u.io.completion_max = 8;

    if ((status = tp_ioqueue_lock( object, file )))
    {
        tp_threadpool_unlock( pool );
        RtlFreeHeap( GetProcessHeap(), 0, object->u.io.completions );
        RtlFreeHeap( GetProcessHeap(), 0, object );
        return status;
    }

    tp_object_initialize( object, pool, userdata, environment );

    *out = (TP_IO *)object;
    return STATUS_SUCCESS;
}

/***********************************************************************
 *           TpAllocPool    (NTDLL.@)
 */
NTSTATUS WINAPI TpAllocPool( TP_POOL **out, PVOID reserved )
{
    TRACE( "%p %p\n", out, reserved );

    if (reserved)
        FIXME( "reserved argument is nonzero (%p)\n", reserved );

    return tp_threadpool_alloc( (struct threadpool **)out );
}

/***********************************************************************
 *           TpAllocTimer    (NTDLL.@)
 */
NTSTATUS WINAPI TpAllocTimer( TP_TIMER **out, PTP_TIMER_CALLBACK callback, PVOID userdata,
                              TP_CALLBACK_ENVIRON *environment )
{
    struct threadpool_object *object;
    struct threadpool *pool;
    NTSTATUS status;

    TRACE( "%p %p %p %p\n", out, callback, userdata, environment );

    object = RtlAllocateHeap( GetProcessHeap(), 0, sizeof(*object) );
    if (!object)
        return STATUS_NO_MEMORY;

    status = tp_threadpool_lock( &pool, environment );
    if (status)
    {
        RtlFreeHeap( GetProcessHeap(), 0, object );
        return status;
    }

    object->type = TP_OBJECT_TYPE_TIMER;
    object->u.timer.callback = callback;

    status = tp_timerqueue_lock( object );
    if (status)
    {
        tp_threadpool_unlock( pool );
        RtlFreeHeap( GetProcessHeap(), 0, object );
        return status;
    }

    tp_object_initialize( object, pool, userdata, environment );

    *out = (TP_TIMER *)object;
    return STATUS_SUCCESS;
}

static NTSTATUS tp_alloc_wait( TP_WAIT **out, PTP_WAIT_CALLBACK callback, PVOID userdata,
                               TP_CALLBACK_ENVIRON *environment, DWORD flags )
{
    struct threadpool_object *object;
    struct threadpool *pool;
    NTSTATUS status;

    object = RtlAllocateHeap( GetProcessHeap(), 0, sizeof(*object) );
    if (!object)
        return STATUS_NO_MEMORY;

    status = tp_threadpool_lock( &pool, environment );
    if (status)
    {
        RtlFreeHeap( GetProcessHeap(), 0, object );
        return status;
    }

    object->type = TP_OBJECT_TYPE_WAIT;
    object->u.wait.callback = callback;
    object->u.wait.flags = flags;

    status = tp_waitqueue_lock( object );
    if (status)
    {
        tp_threadpool_unlock( pool );
        RtlFreeHeap( GetProcessHeap(), 0, object );
        return status;
    }

    tp_object_initialize( object, pool, userdata, environment );

    *out = (TP_WAIT *)object;
    return STATUS_SUCCESS;
}

/***********************************************************************
 *           TpAllocWait     (NTDLL.@)
 */
NTSTATUS WINAPI TpAllocWait( TP_WAIT **out, PTP_WAIT_CALLBACK callback, PVOID userdata,
                             TP_CALLBACK_ENVIRON *environment )
{
    TRACE( "%p %p %p %p\n", out, callback, userdata, environment );
    return tp_alloc_wait( out, callback, userdata, environment, WT_EXECUTEONLYONCE );
}

/***********************************************************************
 *           TpAllocWork    (NTDLL.@)
 */
NTSTATUS WINAPI TpAllocWork( TP_WORK **out, PTP_WORK_CALLBACK callback, PVOID userdata,
                             TP_CALLBACK_ENVIRON *environment )
{
    struct threadpool_object *object;
    struct threadpool *pool;
    NTSTATUS status;

    TRACE( "%p %p %p %p\n", out, callback, userdata, environment );

    object = RtlAllocateHeap( GetProcessHeap(), 0, sizeof(*object) );
    if (!object)
        return STATUS_NO_MEMORY;

    status = tp_threadpool_lock( &pool, environment );
    if (status)
    {
        RtlFreeHeap( GetProcessHeap(), 0, object );
        return status;
    }

    object->type = TP_OBJECT_TYPE_WORK;
    object->u.work.callback = callback;
    tp_object_initialize( object, pool, userdata, environment );

    *out = (TP_WORK *)object;
    return STATUS_SUCCESS;
}

/***********************************************************************
 *           TpCancelAsyncIoOperation    (NTDLL.@)
 */
void WINAPI TpCancelAsyncIoOperation( TP_IO *io )
{
    struct threadpool_object *this = impl_from_TP_IO( io );
    BOOL wake_group = FALSE, wake_finished = FALSE;

    TRACE( "%p\n", io );

    RtlEnterCriticalSection( &this->pool->cs );

    TRACE("pending_count %u.\n", this->u.io.pending_count);

    this->u.io.pending_count--;
    if (this->num_group_finished_waiters && object_is_finished( this, TRUE ))
        wake_group = TRUE;
    if (this->num_finished_waiters && object_is_finished( this, FALSE ))
        wake_finished = TRUE;
    if (wake_group || wake_finished)
        InterlockedIncrement( &this->refcount );

    RtlLeaveCriticalSection( &this->pool->cs );

    if (wake_group)
        RtlWakeAllConditionVariable( &this->group_finished_event );
    if (wake_finished)
        RtlWakeAllConditionVariable( &this->finished_event );
    if (wake_group || wake_finished)
        tp_object_release( this );
}

/***********************************************************************
 *           TpCallbackLeaveCriticalSectionOnCompletion    (NTDLL.@)
 */
VOID WINAPI TpCallbackLeaveCriticalSectionOnCompletion( TP_CALLBACK_INSTANCE *instance, CRITICAL_SECTION *crit )
{
    struct threadpool_instance *this = impl_from_TP_CALLBACK_INSTANCE( instance );

    TRACE( "%p %p\n", instance, crit );

    if (!this->cleanup.critical_section)
        this->cleanup.critical_section = crit;
}

/***********************************************************************
 *           TpCallbackMayRunLong    (NTDLL.@)
 */
NTSTATUS WINAPI TpCallbackMayRunLong( TP_CALLBACK_INSTANCE *instance )
{
    struct threadpool_instance *this = impl_from_TP_CALLBACK_INSTANCE( instance );
    struct threadpool_object *object = this->object;
    struct threadpool *pool;
    TP_POOL_STACK_INFORMATION stack_info;
    BOOL spawn_worker = FALSE;
    NTSTATUS status = STATUS_SUCCESS;

    TRACE( "%p\n", instance );

    if (this->threadid != GetCurrentThreadId())
    {
        ERR("called from wrong thread, ignoring\n");
        return STATUS_UNSUCCESSFUL; /* FIXME */
    }

    if (this->may_run_long)
        return STATUS_SUCCESS;

    pool = object->pool;
    RtlEnterCriticalSection( &pool->cs );

    if (!this->wait_thread && !this->long_counted)
    {
        pool->num_long_workers++;
        this->long_counted = TRUE;
    }

    /* Start new worker threads if required without holding pool->cs across thread creation. */
    if (pool->num_running_workers + pool->num_pending_items >= pool->num_workers)
    {
        if (pool->num_workers < pool->max_workers)
        {
            pool->num_workers++;
            InterlockedIncrement( &pool->refcount );
            stack_info = pool->stack_info;
            spawn_worker = TRUE;
        }
        else
        {
            status = STATUS_TOO_MANY_THREADS;
        }
    }

    RtlLeaveCriticalSection( &pool->cs );

    if (spawn_worker)
    {
        status = tp_spawn_worker_thread_unlocked( pool, &stack_info );
        if (status != STATUS_SUCCESS)
            tp_rollback_worker_spawn( pool );
    }

    this->may_run_long = TRUE;
    return status;
}

/***********************************************************************
 *           TpCallbackReleaseMutexOnCompletion    (NTDLL.@)
 */
VOID WINAPI TpCallbackReleaseMutexOnCompletion( TP_CALLBACK_INSTANCE *instance, HANDLE mutex )
{
    struct threadpool_instance *this = impl_from_TP_CALLBACK_INSTANCE( instance );

    TRACE( "%p %p\n", instance, mutex );

    if (!this->cleanup.mutex)
        this->cleanup.mutex = mutex;
}

/***********************************************************************
 *           TpCallbackReleaseSemaphoreOnCompletion    (NTDLL.@)
 */
VOID WINAPI TpCallbackReleaseSemaphoreOnCompletion( TP_CALLBACK_INSTANCE *instance, HANDLE semaphore, DWORD count )
{
    struct threadpool_instance *this = impl_from_TP_CALLBACK_INSTANCE( instance );

    TRACE( "%p %p %lu\n", instance, semaphore, count );

    if (!this->cleanup.semaphore)
    {
        this->cleanup.semaphore = semaphore;
        this->cleanup.semaphore_count = count;
    }
}

/***********************************************************************
 *           TpCallbackSetEventOnCompletion    (NTDLL.@)
 */
VOID WINAPI TpCallbackSetEventOnCompletion( TP_CALLBACK_INSTANCE *instance, HANDLE event )
{
    struct threadpool_instance *this = impl_from_TP_CALLBACK_INSTANCE( instance );

    TRACE( "%p %p\n", instance, event );

    if (!this->cleanup.event)
        this->cleanup.event = event;
}

/***********************************************************************
 *           TpCallbackUnloadDllOnCompletion    (NTDLL.@)
 */
VOID WINAPI TpCallbackUnloadDllOnCompletion( TP_CALLBACK_INSTANCE *instance, HMODULE module )
{
    struct threadpool_instance *this = impl_from_TP_CALLBACK_INSTANCE( instance );

    TRACE( "%p %p\n", instance, module );

    if (!this->cleanup.library)
        this->cleanup.library = module;
}

/***********************************************************************
 *           TpDisassociateCallback    (NTDLL.@)
 */
VOID WINAPI TpDisassociateCallback( TP_CALLBACK_INSTANCE *instance )
{
    struct threadpool_instance *this = impl_from_TP_CALLBACK_INSTANCE( instance );
    struct threadpool_object *object = this->object;
    struct threadpool *pool;
    BOOL wake_finished = FALSE;

    TRACE( "%p\n", instance );

    if (this->threadid != GetCurrentThreadId())
    {
        ERR("called from wrong thread, ignoring\n");
        return;
    }

    if (!this->associated)
        return;

    pool = object->pool;
    RtlEnterCriticalSection( &pool->cs );

    object->num_associated_callbacks--;
    if (object->num_finished_waiters && object_is_finished( object, FALSE ))
        wake_finished = TRUE;

    RtlLeaveCriticalSection( &pool->cs );

    if (wake_finished)
        RtlWakeAllConditionVariable( &object->finished_event );

    this->associated = FALSE;
}

/***********************************************************************
 *           TpIsTimerSet    (NTDLL.@)
 */
BOOL WINAPI TpIsTimerSet( TP_TIMER *timer )
{
    struct threadpool_object *this = impl_from_TP_TIMER( timer );

    TRACE( "%p\n", timer );

    return this->u.timer.timer_set;
}

/***********************************************************************
 *           TpPostWork    (NTDLL.@)
 */
VOID WINAPI TpPostWork( TP_WORK *work )
{
    struct threadpool_object *this = impl_from_TP_WORK( work );

    TRACE( "%p\n", work );

    tp_object_submit( this, FALSE );
}

/***********************************************************************
 *           TpReleaseCleanupGroup    (NTDLL.@)
 */
VOID WINAPI TpReleaseCleanupGroup( TP_CLEANUP_GROUP *group )
{
    struct threadpool_group *this = impl_from_TP_CLEANUP_GROUP( group );

    TRACE( "%p\n", group );

    tp_group_shutdown( this );
    tp_group_release( this );
}

/***********************************************************************
 *           TpReleaseCleanupGroupMembers    (NTDLL.@)
 */
VOID WINAPI TpReleaseCleanupGroupMembers( TP_CLEANUP_GROUP *group, BOOL cancel_pending, PVOID userdata )
{
    struct threadpool_group *this = impl_from_TP_CLEANUP_GROUP( group );
    struct threadpool_object *object, *next;
    struct list members;

    TRACE( "%p %u %p\n", group, cancel_pending, userdata );

    RtlEnterCriticalSection( &this->cs );

    /* Unset group, increase references, and mark objects for shutdown */
    LIST_FOR_EACH_ENTRY_SAFE( object, next, &this->members, struct threadpool_object, group_entry )
    {
        assert( object->group == this );
        assert( object->is_group_member );

        if (InterlockedIncrement( &object->refcount ) == 1)
        {
            /* Object is basically already destroyed, but group reference
             * was not deleted yet. We can safely ignore this object. */
            InterlockedDecrement( &object->refcount );
            list_remove( &object->group_entry );
            object->is_group_member = FALSE;
            continue;
        }

        object->is_group_member = FALSE;
        tp_object_prepare_shutdown( object );
    }

    /* Move members to a new temporary list */
    list_init( &members );
    list_move_tail( &members, &this->members );

    RtlLeaveCriticalSection( &this->cs );

    /* Cancel pending callbacks if requested */
    if (cancel_pending)
    {
        LIST_FOR_EACH_ENTRY( object, &members, struct threadpool_object, group_entry )
        {
            tp_object_cancel( object );
        }
    }

    /* Wait for remaining callbacks to finish */
    LIST_FOR_EACH_ENTRY_SAFE( object, next, &members, struct threadpool_object, group_entry )
    {
        tp_object_wait( object, TRUE );

        if (!object->shutdown)
        {
            /* Execute group cancellation callback if defined, and if this was actually a group cancel. */
            if (cancel_pending && object->group_cancel_callback)
            {
                TRACE( "executing group cancel callback %p(%p, %p)\n",
                       object->group_cancel_callback, object->userdata, userdata );
                object->group_cancel_callback( object->userdata, userdata );
                TRACE( "callback %p returned\n", object->group_cancel_callback );
            }

            if (object->type != TP_OBJECT_TYPE_SIMPLE)
                tp_object_release( object );
        }

        object->shutdown = TRUE;
        tp_object_release( object );
    }
}

/***********************************************************************
 *           TpReleaseIoCompletion    (NTDLL.@)
 */
void WINAPI TpReleaseIoCompletion( TP_IO *io )
{
    struct threadpool_object *this = impl_from_TP_IO( io );
    BOOL can_destroy;

    TRACE( "%p\n", io );

    RtlEnterCriticalSection( &this->pool->cs );
    this->u.io.shutting_down = TRUE;
    can_destroy = !this->u.io.pending_count && !this->u.io.skipped_count;
    RtlLeaveCriticalSection( &this->pool->cs );

    if (can_destroy)
    {
        tp_object_prepare_shutdown( this );
        this->shutdown = TRUE;
        tp_object_release( this );
    }
}

/***********************************************************************
 *           TpReleasePool    (NTDLL.@)
 */
VOID WINAPI TpReleasePool( TP_POOL *pool )
{
    struct threadpool *this = impl_from_TP_POOL( pool );

    TRACE( "%p\n", pool );

    tp_threadpool_shutdown( this );
    tp_threadpool_release( this );
}

/***********************************************************************
 *           TpReleaseTimer     (NTDLL.@)
 */
VOID WINAPI TpReleaseTimer( TP_TIMER *timer )
{
    struct threadpool_object *this = impl_from_TP_TIMER( timer );

    TRACE( "%p\n", timer );

    tp_object_prepare_shutdown( this );
    this->shutdown = TRUE;
    tp_object_release( this );
}

/***********************************************************************
 *           TpReleaseWait    (NTDLL.@)
 */
VOID WINAPI TpReleaseWait( TP_WAIT *wait )
{
    struct threadpool_object *this = impl_from_TP_WAIT( wait );

    TRACE( "%p\n", wait );

    tp_object_prepare_shutdown( this );
    this->shutdown = TRUE;
    tp_object_release( this );
}

/***********************************************************************
 *           TpReleaseWork    (NTDLL.@)
 */
VOID WINAPI TpReleaseWork( TP_WORK *work )
{
    struct threadpool_object *this = impl_from_TP_WORK( work );

    TRACE( "%p\n", work );

    tp_object_prepare_shutdown( this );
    this->shutdown = TRUE;
    tp_object_release( this );
}

/***********************************************************************
 *           TpSetPoolMaxThreads    (NTDLL.@)
 */
VOID WINAPI TpSetPoolMaxThreads( TP_POOL *pool, DWORD maximum )
{
    struct threadpool *this = impl_from_TP_POOL( pool );
    struct tp_pool_action action;
    BOOL run_action = FALSE;

    TRACE( "%p %lu\n", pool, maximum );

    RtlEnterCriticalSection( &this->cs );
    this->max_workers = max( maximum, 1 );
    this->min_workers = min( this->min_workers, this->max_workers );
    this->fast_max_workers = (this->max_workers <= 32) ? this->max_workers
                                                       : tp_default_fast_max_workers( this->max_workers );
    this->fast_max_workers = max( this->fast_max_workers, this->min_workers );
    if (!this->shutdown && this->num_pending_items > 0)
    {
        tp_pool_plan_wakeup_locked( this, FALSE, &action );
        run_action = TRUE;
    }
    RtlLeaveCriticalSection( &this->cs );

    if (run_action)
        tp_pool_execute_action_unlocked( &action );
}

/***********************************************************************
 *           TpSetPoolMinThreads    (NTDLL.@)
 */
BOOL WINAPI TpSetPoolMinThreads( TP_POOL *pool, DWORD minimum )
{
    struct threadpool *this = impl_from_TP_POOL( pool );
    NTSTATUS status = STATUS_SUCCESS;

    TRACE( "%p %lu\n", pool, minimum );

    RtlEnterCriticalSection( &this->cs );

    while (this->num_workers < (int)minimum)
    {
        TP_POOL_STACK_INFORMATION stack_info = this->stack_info;
        this->num_workers++;
        InterlockedIncrement( &this->refcount );
        RtlLeaveCriticalSection( &this->cs );

        status = tp_spawn_worker_thread_unlocked( this, &stack_info );
        if (status != STATUS_SUCCESS)
        {
            tp_rollback_worker_spawn( this );
            return FALSE;
        }

        RtlEnterCriticalSection( &this->cs );
    }

    this->min_workers = minimum;
    this->max_workers = max( this->min_workers, this->max_workers );
    this->fast_max_workers = max( this->fast_max_workers, this->min_workers );

    RtlLeaveCriticalSection( &this->cs );
    return TRUE;
}

/***********************************************************************
 *           TpSetPoolWorkerThreadIdleTimeout    (NTDLL.@)
 */
VOID WINAPI TpSetPoolWorkerThreadIdleTimeout( TP_POOL *pool, LONGLONG timeout )
{
    struct threadpool *this = impl_from_TP_POOL( pool );

    TRACE( "%p %I64d\n", pool, timeout );

    RtlEnterCriticalSection( &this->cs );
    this->timeout = min( timeout, -10000000 );
    RtlLeaveCriticalSection( &this->cs );
}

/***********************************************************************
 *           TpSetTimer    (NTDLL.@)
 */
VOID WINAPI TpSetTimer( TP_TIMER *timer, LARGE_INTEGER *timeout, LONG period, LONG window_length )
{
    struct threadpool_object *this = impl_from_TP_TIMER( timer );
    struct threadpool_object *other_timer;
    BOOL submit_timer = FALSE;
    BOOL wake_timer = FALSE;
    ULONGLONG timestamp;

    TRACE( "%p %p %lu %lu\n", timer, timeout, period, window_length );

    RtlEnterCriticalSection( &timerqueue.cs );

    assert( this->u.timer.timer_initialized );
    this->u.timer.timer_set = timeout != NULL;

    /* Convert relative timeout to absolute timestamp and handle a timeout
     * of zero, which means that the timer is submitted immediately. */
    if (timeout)
    {
        timestamp = timeout->QuadPart;
        if ((LONGLONG)timestamp < 0)
        {
            LARGE_INTEGER now;
            NtQuerySystemTime( &now );
            timestamp = now.QuadPart - timestamp;
        }
        else if (!timestamp)
        {
            if (!period)
                timeout = NULL;
            else
            {
                LARGE_INTEGER now;
                NtQuerySystemTime( &now );
                timestamp = now.QuadPart + (ULONGLONG)period * 10000;
            }
            submit_timer = TRUE;
        }
    }

    /* First remove existing timeout. */
    if (this->u.timer.timer_pending)
    {
        list_remove( &this->u.timer.timer_entry );
        this->u.timer.timer_pending = FALSE;
    }

    /* If the timer was enabled, then add it back to the queue. */
    if (timeout)
    {
        this->u.timer.timeout       = timestamp;
        this->u.timer.period        = period;
        this->u.timer.window_length = window_length;

        LIST_FOR_EACH_ENTRY( other_timer, &timerqueue.pending_timers,
                             struct threadpool_object, u.timer.timer_entry )
        {
            assert( other_timer->type == TP_OBJECT_TYPE_TIMER );
            if (this->u.timer.timeout < other_timer->u.timer.timeout)
                break;
        }
        list_add_before( &other_timer->u.timer.timer_entry, &this->u.timer.timer_entry );

        /* Wake up the timer thread when the timeout has to be updated. */
        if (list_head( &timerqueue.pending_timers ) == &this->u.timer.timer_entry )
            wake_timer = TRUE;

        this->u.timer.timer_pending = TRUE;
    }

    RtlLeaveCriticalSection( &timerqueue.cs );

    if (wake_timer)
        RtlWakeAllConditionVariable( &timerqueue.update_event );

    if (submit_timer)
       tp_object_submit( this, FALSE );
}

/***********************************************************************
 *           TpSetWait    (NTDLL.@)
 */
VOID WINAPI TpSetWait( TP_WAIT *wait, HANDLE handle, LARGE_INTEGER *timeout )
{
    struct threadpool_object *this = impl_from_TP_WAIT( wait );
    ULONGLONG timestamp = MAXLONGLONG;
    BOOL same_handle;

    TRACE( "%p %p %p\n", wait, handle, timeout );

    RtlEnterCriticalSection( &waitqueue.cs );

    assert( this->u.wait.bucket );

    same_handle = this->u.wait.handle == handle;
    tp_wait_close_duped_handle( this );
    if (handle && NtDuplicateObject( NtCurrentProcess(), handle, NtCurrentProcess(),
        &this->u.wait.duped_handle, 0, 0, DUPLICATE_SAME_ACCESS ) != STATUS_SUCCESS)
    {
        WARN( "Failed to duplicate handle.\n" );
    }
    this->u.wait.handle = handle;

    if (handle || this->u.wait.wait_pending)
    {
        struct waitqueue_bucket *bucket = this->u.wait.bucket;
        list_remove( &this->u.wait.wait_entry );

        /* Convert relative timeout to absolute timestamp. */
        if (handle && timeout)
        {
            timestamp = timeout->QuadPart;
            if ((LONGLONG)timestamp < 0)
            {
                LARGE_INTEGER now;
                NtQuerySystemTime( &now );
                timestamp = now.QuadPart - timestamp;
            }
        }

        /* Add wait object back into one of the queues. */
        if (handle)
        {
            list_add_tail( &bucket->waiting, &this->u.wait.wait_entry );
            this->u.wait.wait_pending = TRUE;
            this->u.wait.timeout = timestamp;
        }
        else
        {
            list_add_tail( &bucket->reserved, &this->u.wait.wait_entry );
            this->u.wait.wait_pending = FALSE;
        }

        /* Wake up the wait queue thread. */
        if (!same_handle)
            ++this->update_serial;
        NtSetEvent( bucket->update_event, NULL );
    }

    RtlLeaveCriticalSection( &waitqueue.cs );
}

static NTSTATUS tp_simple_try_post_fast( enum threadpool_objtype type,
                                         PTP_SIMPLE_CALLBACK simple_cb,
                                         PRTL_WORK_ITEM_ROUTINE rtl_cb,
                                         PVOID userdata, TP_CALLBACK_ENVIRON *environment )
{
    PTP_SIMPLE_CALLBACK finalization_callback = NULL;
    TP_CALLBACK_PRIORITY priority = TP_CALLBACK_PRIORITY_NORMAL;
    struct threadpool_object *object = NULL;
    struct threadpool *pool = NULL;
    struct tp_pool_action action;
    BOOL may_run_long = FALSE;
    struct list *ptr;
    NTSTATUS status;

    assert( type == TP_OBJECT_TYPE_SIMPLE || type == TP_OBJECT_TYPE_RTL_WORK );

    if (environment)
    {
        if (environment->Version == 3)
        {
            TP_CALLBACK_ENVIRON_V3 *environment3 = (TP_CALLBACK_ENVIRON_V3 *)environment;

            switch (environment3->CallbackPriority)
            {
                case TP_CALLBACK_PRIORITY_HIGH:
                case TP_CALLBACK_PRIORITY_NORMAL:
                case TP_CALLBACK_PRIORITY_LOW:
                    priority = environment3->CallbackPriority;
                    break;
                default:
                    return STATUS_INVALID_PARAMETER;
            }
        }
        else if (environment->Version != 1)
        {
            FIXME( "unsupported environment version %lu\n", environment->Version );
        }

        if (environment->ActivationContext)
            FIXME( "activation context not supported yet\n" );

        if (environment->u.s.Persistent)
            FIXME( "persistent threads not supported yet\n" );

        pool = (struct threadpool *)environment->Pool;
        finalization_callback = environment->FinalizationCallback;
        may_run_long = environment->u.s.LongFunction != 0;
    }

    if (!pool)
    {
        status = tp_get_default_threadpool( &pool );
        if (status != STATUS_SUCCESS)
            return status;
    }

    RtlEnterCriticalSection( &pool->cs );

    while (!pool->num_workers)
    {
        TP_POOL_STACK_INFORMATION stack_info = pool->stack_info;
        pool->num_workers++;
        InterlockedIncrement( &pool->refcount );
        RtlLeaveCriticalSection( &pool->cs );

        status = tp_spawn_worker_thread_unlocked( pool, &stack_info );
        if (status != STATUS_SUCCESS)
        {
            tp_rollback_worker_spawn( pool );
            return status;
        }

        RtlEnterCriticalSection( &pool->cs );
    }

    if ((ptr = list_head( &pool->simple_freelist )))
    {
        list_remove( ptr );
        pool->simple_freelist_count--;
        object = LIST_ENTRY( ptr, struct threadpool_object, pool_entry );
    }
    else
    {
        RtlLeaveCriticalSection( &pool->cs );
        object = RtlAllocateHeap( GetProcessHeap(), 0, sizeof(*object) );
        if (!object)
            return STATUS_NO_MEMORY;

        RtlEnterCriticalSection( &pool->cs );
        while (!pool->num_workers)
        {
            TP_POOL_STACK_INFORMATION stack_info = pool->stack_info;
            pool->num_workers++;
            InterlockedIncrement( &pool->refcount );
            RtlLeaveCriticalSection( &pool->cs );

            status = tp_spawn_worker_thread_unlocked( pool, &stack_info );
            if (status != STATUS_SUCCESS)
            {
                tp_rollback_worker_spawn( pool );
                RtlFreeHeap( GetProcessHeap(), 0, object );
                return status;
            }

            RtlEnterCriticalSection( &pool->cs );
        }
    }

    assert( !pool->shutdown );

    object->win32_callback             = NULL;
    object->refcount                   = 1;
    object->shutdown                   = FALSE;
    object->holds_pool_ref             = FALSE;
    object->type                       = type;
    object->pool                       = pool;
    object->group                      = NULL;
    object->userdata                   = userdata;
    object->group_cancel_callback      = NULL;
    object->finalization_callback      = finalization_callback;
    object->may_run_long               = may_run_long;
    object->race_dll                   = NULL;
    object->priority                   = priority;
    object->is_group_member            = FALSE;
    RtlInitializeConditionVariable( &object->finished_event );
    RtlInitializeConditionVariable( &object->group_finished_event );
    object->completed_event            = NULL;
    object->num_pending_callbacks      = 1;
    object->num_running_callbacks      = 0;
    object->num_associated_callbacks   = 0;
    object->num_finished_waiters       = 0;
    object->num_group_finished_waiters = 0;
    object->update_serial              = 0;
    if (type == TP_OBJECT_TYPE_SIMPLE)
        object->u.simple.callback = simple_cb;
    else
        object->u.rtl_work.callback = rtl_cb;

    list_add_tail( &pool->pools[priority], &object->pool_entry );
    pool->objcount++;
    pool->num_pending_items++;
    if (may_run_long)
        pool->num_pending_long_items++;

    tp_pool_plan_wakeup_locked( pool, may_run_long, &action );
    RtlLeaveCriticalSection( &pool->cs );

    tp_pool_execute_action_unlocked( &action );
    return STATUS_SUCCESS;
}

/***********************************************************************
 *           TpSimpleTryPost    (NTDLL.@)
 */
NTSTATUS WINAPI TpSimpleTryPost( PTP_SIMPLE_CALLBACK callback, PVOID userdata,
                                 TP_CALLBACK_ENVIRON *environment )
{
    struct threadpool_object *object;
    struct threadpool *pool;
    NTSTATUS status;

    TRACE( "%p %p %p\n", callback, userdata, environment );

    if (!environment || (!environment->CleanupGroup && !environment->RaceDll))
        return tp_simple_try_post_fast( TP_OBJECT_TYPE_SIMPLE, callback, NULL, userdata, environment );

    object = RtlAllocateHeap( GetProcessHeap(), 0, sizeof(*object) );
    if (!object)
        return STATUS_NO_MEMORY;

    status = tp_threadpool_lock( &pool, environment );
    if (status)
    {
        RtlFreeHeap( GetProcessHeap(), 0, object );
        return status;
    }

    object->type = TP_OBJECT_TYPE_SIMPLE;
    object->u.simple.callback = callback;
    tp_object_initialize( object, pool, userdata, environment );

    return STATUS_SUCCESS;
}

/***********************************************************************
 *           TpStartAsyncIoOperation    (NTDLL.@)
 */
void WINAPI TpStartAsyncIoOperation( TP_IO *io )
{
    struct threadpool_object *this = impl_from_TP_IO( io );

    TRACE( "%p\n", io );

    RtlEnterCriticalSection( &this->pool->cs );

    this->u.io.pending_count++;

    RtlLeaveCriticalSection( &this->pool->cs );
}

/***********************************************************************
 *           TpWaitForIoCompletion    (NTDLL.@)
 */
void WINAPI TpWaitForIoCompletion( TP_IO *io, BOOL cancel_pending )
{
    struct threadpool_object *this = impl_from_TP_IO( io );

    TRACE( "%p %d\n", io, cancel_pending );

    if (cancel_pending)
        tp_object_cancel( this );
    tp_object_wait( this, FALSE );
}

/***********************************************************************
 *           TpWaitForTimer    (NTDLL.@)
 */
VOID WINAPI TpWaitForTimer( TP_TIMER *timer, BOOL cancel_pending )
{
    struct threadpool_object *this = impl_from_TP_TIMER( timer );

    TRACE( "%p %d\n", timer, cancel_pending );

    if (cancel_pending)
        tp_object_cancel( this );
    tp_object_wait( this, FALSE );
}

/***********************************************************************
 *           TpWaitForWait    (NTDLL.@)
 */
VOID WINAPI TpWaitForWait( TP_WAIT *wait, BOOL cancel_pending )
{
    struct threadpool_object *this = impl_from_TP_WAIT( wait );

    TRACE( "%p %d\n", wait, cancel_pending );

    if (cancel_pending)
        tp_object_cancel( this );
    tp_object_wait( this, FALSE );
}

/***********************************************************************
 *           TpWaitForWork    (NTDLL.@)
 */
VOID WINAPI TpWaitForWork( TP_WORK *work, BOOL cancel_pending )
{
    struct threadpool_object *this = impl_from_TP_WORK( work );

    TRACE( "%p %u\n", work, cancel_pending );

    if (cancel_pending)
        tp_object_cancel( this );
    tp_object_wait( this, FALSE );
}

/***********************************************************************
 *           TpSetPoolStackInformation    (NTDLL.@)
 */
NTSTATUS WINAPI TpSetPoolStackInformation( TP_POOL *pool, TP_POOL_STACK_INFORMATION *stack_info )
{
    struct threadpool *this = impl_from_TP_POOL( pool );

    TRACE( "%p %p\n", pool, stack_info );

    if (!stack_info)
        return STATUS_INVALID_PARAMETER;

    RtlEnterCriticalSection( &this->cs );
    this->stack_info = *stack_info;
    RtlLeaveCriticalSection( &this->cs );

    return STATUS_SUCCESS;
}

/***********************************************************************
 *           TpQueryPoolStackInformation    (NTDLL.@)
 */
NTSTATUS WINAPI TpQueryPoolStackInformation( TP_POOL *pool, TP_POOL_STACK_INFORMATION *stack_info )
{
    struct threadpool *this = impl_from_TP_POOL( pool );

    TRACE( "%p %p\n", pool, stack_info );

    if (!stack_info)
        return STATUS_INVALID_PARAMETER;

    RtlEnterCriticalSection( &this->cs );
    *stack_info = this->stack_info;
    RtlLeaveCriticalSection( &this->cs );

    return STATUS_SUCCESS;
}

static void CALLBACK rtl_wait_callback( TP_CALLBACK_INSTANCE *instance, void *userdata, TP_WAIT *wait, TP_WAIT_RESULT result )
{
    struct threadpool_object *object = impl_from_TP_WAIT(wait);
    object->u.wait.rtl_callback( userdata, result != STATUS_WAIT_0 );
}

/***********************************************************************
 *              RtlRegisterWait   (NTDLL.@)
 *
 * Registers a wait for a handle to become signaled.
 *
 * PARAMS
 *  NewWaitObject [I] Handle to the new wait object. Use RtlDeregisterWait() to free it.
 *  Object   [I] Object to wait to become signaled.
 *  Callback [I] Callback function to execute when the wait times out or the handle is signaled.
 *  Context  [I] Context to pass to the callback function when it is executed.
 *  Milliseconds [I] Number of milliseconds to wait before timing out.
 *  Flags    [I] Flags. See notes.
 *
 * RETURNS
 *  Success: STATUS_SUCCESS.
 *  Failure: Any NTSTATUS code.
 *
 * NOTES
 *  Flags can be one or more of the following:
 *|WT_EXECUTEDEFAULT - Executes the work item in a non-I/O worker thread.
 *|WT_EXECUTEINIOTHREAD - Executes the work item in an I/O worker thread.
 *|WT_EXECUTEINPERSISTENTTHREAD - Executes the work item in a thread that is persistent.
 *|WT_EXECUTELONGFUNCTION - Hints that the execution can take a long time.
 *|WT_TRANSFER_IMPERSONATION - Executes the function with the current access token.
 */
NTSTATUS WINAPI RtlRegisterWait( HANDLE *out, HANDLE handle, RTL_WAITORTIMERCALLBACKFUNC callback,
                                 void *context, ULONG milliseconds, ULONG flags )
{
    struct threadpool_object *object;
    TP_CALLBACK_ENVIRON environment;
    LARGE_INTEGER timeout;
    NTSTATUS status;
    TP_WAIT *wait;

    TRACE( "out %p, handle %p, callback %p, context %p, milliseconds %lu, flags %lx\n",
            out, handle, callback, context, milliseconds, flags );

    memset( &environment, 0, sizeof(environment) );
    environment.Version = 1;
    environment.u.s.LongFunction = (flags & WT_EXECUTELONGFUNCTION) != 0;
    environment.u.s.Persistent   = (flags & WT_EXECUTEINPERSISTENTTHREAD) != 0;

    flags &= (WT_EXECUTEONLYONCE | WT_EXECUTEINWAITTHREAD | WT_EXECUTEINIOTHREAD);
    if ((status = tp_alloc_wait( &wait, rtl_wait_callback, context, &environment, flags )))
        return status;

    object = impl_from_TP_WAIT(wait);
    object->u.wait.rtl_callback = callback;

    RtlEnterCriticalSection( &waitqueue.cs );
    TpSetWait( (TP_WAIT *)object, handle, get_nt_timeout( &timeout, milliseconds ) );

    *out = object;
    RtlLeaveCriticalSection( &waitqueue.cs );

    return STATUS_SUCCESS;
}

/***********************************************************************
 *              RtlDeregisterWaitEx   (NTDLL.@)
 *
 * Cancels a wait operation and frees the resources associated with calling
 * RtlRegisterWait().
 *
 * PARAMS
 *  WaitObject [I] Handle to the wait object to free.
 *
 * RETURNS
 *  Success: STATUS_SUCCESS.
 *  Failure: Any NTSTATUS code.
 */
NTSTATUS WINAPI RtlDeregisterWaitEx( HANDLE handle, HANDLE event )
{
    struct threadpool_object *object = handle;
    NTSTATUS status;

    TRACE( "handle %p, event %p\n", handle, event );

    if (!object) return STATUS_INVALID_HANDLE;

    TpSetWait( (TP_WAIT *)object, NULL, NULL );

    if (event == INVALID_HANDLE_VALUE) TpWaitForWait( (TP_WAIT *)object, TRUE );
    else
    {
        assert( object->completed_event == NULL );
        object->completed_event = event;
    }

    RtlEnterCriticalSection( &object->pool->cs );
    if (object->num_pending_callbacks + object->num_running_callbacks
        + object->num_associated_callbacks) status = STATUS_PENDING;
    else status = STATUS_SUCCESS;
    RtlLeaveCriticalSection( &object->pool->cs );

    TpReleaseWait( (TP_WAIT *)object );
    return status;
}

/***********************************************************************
 *              RtlDeregisterWait   (NTDLL.@)
 *
 * Cancels a wait operation and frees the resources associated with calling
 * RtlRegisterWait().
 *
 * PARAMS
 *  WaitObject [I] Handle to the wait object to free.
 *
 * RETURNS
 *  Success: STATUS_SUCCESS.
 *  Failure: Any NTSTATUS code.
 */
NTSTATUS WINAPI RtlDeregisterWait(HANDLE WaitHandle)
{
    return RtlDeregisterWaitEx(WaitHandle, NULL);
}
