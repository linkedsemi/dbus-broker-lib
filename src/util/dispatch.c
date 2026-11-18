/*
 * Event Dispatcher
 *
 * This event dispatcher provides a simple wrapper around edge-triggered epoll.
 * It consists of a DispatchContext to represent the epoll-set, and a
 * DispatchFile for each file-descriptor added to that epoll-set. All events
 * are delivered in edge-triggered mode and cached in the DispatchFile. By
 * default, this means that we will get woken up for each event once, and cache
 * it. Since we don't use level-triggered mode, a continuous unhandled event
 * will not cause any further wakeups, unless the event is triggered by the
 * kernel again.
 *
 * On top of this edge-triggered mirror of the kernel space, we provide a
 * level-triggered callback mechanism. That is, on each dispatch-file you can
 * `select` and `deselect` events you're interested in. As long as an event is
 * selected, you will get notified of it in level-triggered mode (that is,
 * until you handled it). Since our cache is distinct from the kernel data, we
 * need explicit notification of when an event is handled. Therefore, you must
 * clear any event when you handled it. This usually means catching EAGAIN
 * and then clearing the event.
 *
 * Every DispatchFile has 3 event masks:
 *
 *     * kernel_mask: This mask is constant and must be provided at
 *                    initialization time. It describes the events that we
 *                    asked the kernel to report via epoll_ctl(2). For
 *                    performance reasons we never modify this mask. If there
 *                    ever arises a need to update this mask according to our
 *                    user-mask, this can be added later on.
 *
 *     * user_mask: This mask reflects the events that the user selected and
 *                  thus is interested in. It must always be a subset of
 *                  @kernel_mask. As long as an event is set in the event-mask
 *                  and in @user_mask, its callback will be invoked in a
 *                  level-triggered manner.
 *
 *     * events: This mask reflects the events the kernel signalled. That is,
 *               those events are always a subset of @kernel_mask and cached as
 *               soon as the kernel signalled them.
 *               You must explicitly clear events once you handled them. The
 *               kernel never tells us about falling edges, so we must detect
 *               them manually (usually via EAGAIN).
 *
 * Zephyr port (the __ZEPHYR__ branches below): there is no epoll, so every
 * round rebuilds a poll(2) set from @user_mask and the result is interpreted as
 * level triggered. The loop blocks in poll() until a file becomes ready, and
 * only work that is already pending (@ready_list non-empty) is dispatched
 * without waiting first. See DISPATCH_IDLE_TIMEOUT_MS and
 * DISPATCH_MAX_BUSY_MS for the two policy knobs and why they are what they are.
 */

#include <c-list.h>
#include <c-stdaux.h>
#include <stdlib.h>

#ifdef __ZEPHYR__
#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/posix/poll.h>
#include <zephyr/sys/timeutil.h>
#include <zephyr/net/socket.h>

/* "The broker is still dispatching" counter, read by the application watchdog
 * (openbmc_zephyr_app/app/src/watchdog_feed.c).
 *
 * Bumped once per dispatch round below. A feeder thread that sees it unchanged
 * across a whole feed interval stops feeding the hardware watchdog, so a
 * deadlocked or wedged dispatch loop resets the SoC instead of hanging forever.
 *
 * Deliberately kept OUTSIDE the TEMPORARY DIAGNOSTIC block that follows: that
 * block is scheduled for removal together with src/thread_stats.c, and the
 * watchdog must not lose its heartbeat when it goes.
 */
volatile uint32_t z_dispatch_heartbeat;

/* TEMPORARY DIAGNOSTIC, read by openbmc_zephyr_app/app/src/thread_stats.c.
 *
 * The Zephyr branch below replaces epoll_wait() with one poll() over every
 * registered file plus the wake-up pipe, so these counters answer the questions
 * the CPU-share sample cannot: is the broker really moving data, or is it
 * spinning on readiness it already handled, how big is the poll() set really
 * (i.e. what CONFIG_ZVFS_POLL_MAX has to be), and with which timeout the loop
 * actually ends up polling.
 *
 * Remove together with src/thread_stats.c and CONFIG_THREAD_RUNTIME_STATS.
 */
volatile uint32_t z_dispatch_rounds;      /* calls into poll() */
volatile uint32_t z_dispatch_events;      /* fds reporting revents, summed */
volatile uint32_t z_dispatch_idle_rounds; /* poll() returned 0 (nothing ready) */
volatile uint32_t z_dispatch_sleep_ms;    /* time burned in the k_msleep() below */
volatile uint32_t z_dispatch_nfds;        /* poll() set size of the last round */
volatile uint32_t z_dispatch_peak_nfds;   /* largest set size seen */
volatile int32_t z_dispatch_timeout_last; /* timeout the last poll() was given */
volatile uint32_t z_dispatch_poll_ms_sum; /* total ms spent inside poll() */
volatile uint32_t z_dispatch_poll_ms_last;
volatile uint32_t z_dispatch_short_returns; /* poll() returned 0 without waiting */

/* How long poll() may block when there is nothing left to dispatch.
 *
 * -1 (default) blocks until a file becomes ready. That is safe by construction
 * here: the broker is the only thread that touches this context, so every
 * change to a file's interest mask (dispatch_file_select/deselect, done in the
 * dispatch callbacks) is already visible to poll() by the time it is called.
 * The only cross-thread wake-up source, dispatch_context_terminate(), writes to
 * terminate_pipe, which is always part of the poll set.
 *
 * A positive value makes the loop poll periodically instead. That is only
 * useful to diagnose a suspected missed wake-up, because it costs a full
 * round (a scan of the whole fd set) per period, forever, on an idle system.
 *
 * History: this used to be 100 ms, preceded by an unconditional k_msleep(10)
 * before every single poll(). That sleep was there because the loop "never
 * blocked" -- which turned out to be the symptom of a latched k_poll_signal in
 * Zephyr's AF_UNIX poll path (see af_unix.c's unix_accept()), not a property of
 * this loop: an unreset signal makes poll() return 0 immediately, and the sleep
 * merely throttled the resulting spin to ~100 rounds/s. With that root cause
 * fixed, both the sleep and the timeout are gone, together with the 10 ms of
 * latency they added to every message.
 */
/*
 * 5000 ms, not -1: the application watchdog (watchdog_feed.c) treats
 * z_dispatch_heartbeat -- incremented once per round, i.e. once per poll()
 * that returned -- as proof that the broker thread is still running. With an
 * infinite timeout an idle bus makes poll() block forever, no round ever
 * completes, and the feeder cannot tell "nothing to do" from "wedged": it stops
 * feeding and the board resets while perfectly healthy. A one-shot 30 s window
 * with no D-Bus traffic at all (fresh boot, host powered off) is enough to hit
 * that, and it did.
 *
 * A finite timeout keeps the health check meaningful in both directions: an
 * idle broker wakes every 5 s and bumps the heartbeat, while a broker stuck
 * inside the loop (or one whose thread died) still stops bumping it. The cost
 * is one scan of the fd set every 5 s on an idle system (~tens of us), not the
 * per-round spin that DISPATCH_MAX_BUSY_MS exists to bound.
 */
#ifndef DISPATCH_IDLE_TIMEOUT_MS
#define DISPATCH_IDLE_TIMEOUT_MS (5000)
#endif

/* Fairness guard.
 *
 * The broker thread runs at preempt priority 0 -- above every application
 * thread -- and CONFIG_TIMESLICE_SIZE=0 means equal priorities never rotate, so
 * a loop that keeps finding work owns the core outright. Normally blocking in
 * poll() is what hands the CPU back. If the fd set keeps reporting readiness
 * that dispatch cannot consume (level-triggered poll() vs. edge-triggered
 * epoll: e.g. a socket holding data that the socket layer refuses to read
 * because the previous message has not been dequeued yet), the loop would spin.
 *
 * Once this many consecutive rounds have returned within the clock's
 * resolution -- i.e. sub-millisecond rounds, which means poll() never handed
 * the CPU to anybody and nothing took any measurable time -- the loop gives up
 * one tick (10 ms at CONFIG_SYS_CLOCK_TICKS_PER_SEC=100). A round that takes at
 * least a millisecond (blocked, or did real work) resets the budget, so
 * ordinary traffic never pays for the guard and a hot spin is capped at a
 * fraction of the core instead of taking it over.
 *
 * A poll() that returns 0 *without waiting at all* (see
 * z_dispatch_short_returns) is not that case but a broken wait: it never
 * consumed the timeout, so the guard above cannot see it (every such round is
 * long enough to reset the budget on this SoC). It is handled separately and
 * immediately, because 3000 rounds/s at priority 0 is what starves the whole
 * system.
 */
#ifndef DISPATCH_MAX_BUSY_MS
#define DISPATCH_MAX_BUSY_MS 20
#endif
#else
#include <sys/epoll.h>
#endif

#include "util/dispatch.h"
#include "util/error.h"

// LOG_MODULE_DECLARE(dbus_broker, LOG_LEVEL_INF);

#ifdef __ZEPHYR__
/*
 * Grow the fd tables of @ctx so that at least @need files fit. The poll() set
 * gets one extra slot for the wake-up pipe, which is appended past the last
 * file on every round.
 *
 * The tables are rebuilt in fresh memory and only committed once all of them
 * were obtained: realloc() frees the old block on success, so failing halfway
 * through leaves the context pointing at freed memory. The previous version did
 * exactly that (two realloc()s, then free() of the new block on failure).
 */
static int dispatch_context_grow(DispatchContext *ctx, size_t need) {
        size_t new_size = ctx->n_fds_allocated ? ctx->n_fds_allocated : 8;
        struct pollfd *fds;
        DispatchFile **files;
        struct pollfd *poll_fds;

        while (new_size < need)
                new_size *= 2;

        fds = malloc(new_size * sizeof(*fds));
        files = malloc(new_size * sizeof(*files));
        poll_fds = malloc((new_size + 1) * sizeof(*poll_fds));
        if (!fds || !files || !poll_fds) {
                free(fds);
                free(files);
                free(poll_fds);
                return -ENOMEM;
        }

        if (ctx->n_fds_used) {
                memcpy(fds, ctx->fds, ctx->n_fds_used * sizeof(*fds));
                memcpy(files, ctx->files, ctx->n_fds_used * sizeof(*files));
        }

        free(ctx->fds);
        free(ctx->files);
        free(ctx->poll_fds);

        ctx->fds = fds;
        ctx->files = files;
        ctx->poll_fds = poll_fds;
        ctx->n_fds_allocated = new_size;

        return 0;
}

#endif

/**
 * dispatch_file_init() - initialize dispatch file
 * @file:               dispatch file
 * @ctx:                dispatch context
 * @fn:                 callback function
 * @fd:                 file descriptor
 * @mask:               EPOLL* event mask
 * @events:             initial EPOLL* event mask before calling into the kernel
 *
 * This initializes a new dispatch-file and registers it with the given
 * dispatch-context. The file-descriptor @fd is added to the epoll-set of @ctx
 * with the event mask @mask.
 *
 * Note that all event handling is always edge-triggered. Hence, EPOLLET must
 * not be passed in @mask, but is added automatically. Furthermore, the event
 * mask in @mask is used to select kernel events for edge-triggered mode. To
 * actually get notified via your callback, you must select the user-mask via
 * dispatch_file_select().
 *
 * The file-descriptor @fd is *NOT* consumed by this function. That is, the
 * caller still owns it, and is responsible to close it when done. However, the
 * caller must make sure to call dispatch_file_deinit() *BEFORE* closing the
 * FD.
 *
 * Return: 0 on success, negative error code on failure.
 */
int dispatch_file_init(DispatchFile *file,
                       DispatchContext *ctx,
                       DispatchFn fn,
                       int fd,
                       uint32_t mask,
                       uint32_t events) {
#ifdef __ZEPHYR__
        // Expand arrays if needed.
        if (ctx->n_fds_used >= ctx->n_fds_allocated) {
            int ret = dispatch_context_grow(ctx, ctx->n_fds_used + 1);

            if (ret)
                return error_origin(ret);
        }

        ctx->fds[ctx->n_fds_used].fd = fd;
        ctx->fds[ctx->n_fds_used].events = mask;
        ctx->fds[ctx->n_fds_used].revents = events;
        ctx->files[ctx->n_fds_used] = file;

        ctx->n_fds_used++;

#else
        int r;

        c_assert(!(mask & EPOLLET));
        c_assert(!(events & ~mask));

        r = epoll_ctl(ctx->epoll_fd,
                      EPOLL_CTL_ADD,
                      fd,
                      &(struct epoll_event) {
                                .events = mask | EPOLLET,
                                .data.ptr = file,
                      });
        if (r < 0)
                return error_origin(-errno);
#endif

        file->context = ctx;
        file->ready_link = (CList)C_LIST_INIT(file->ready_link);
        file->fn = fn;
        file->fd = fd;
        file->user_mask = events;  // Set initial user_mask from events parameter
        file->kernel_mask = mask;
        file->events = events;

        ++file->context->n_files;

#ifdef __ZEPHYR__
        // Wake up the poll thread AFTER setting file masks, so poll sees correct user_mask/kernel_mask
        // BUGFIX: terminated pipe write was previously before user_mask/kernel_mask were set,
        // causing the next poll to see uninitialized masks (both 0), meaning events=0x0 for new fds
        char byte = 1;
        ssize_t write_result = write(ctx->terminate_pipe[1], &byte, 1);
        if (write_result < 0) {
            printk("[dispatch] dispatch_file_init: failed to write to terminate_pipe, errno=%d\n", errno);
        }
#endif

        return 0;
}

/**
 * dispatch_file_deinit() - deinitialize dispatch file
 * @file:               dispatch file
 *
 * This deinitialized the dispatch-file @file and unregisters it from its
 * context. The file is put into a deinitialized state, hence, it is safe to
 * call this function multiple times.
 *
 * The file-descriptor provided via dispatch_file_init() is *NOT* closed, but
 * left unchanged. However, the caller must make sure to call
 * dispatch_file_deinit() *BEFORE* closing the FD.
 */
void dispatch_file_deinit(DispatchFile *file) {
        if (!file->context) {
                printk("[dispatch] dispatch_file_deinit: file->context is NULL, nothing to do\n");
                return;
        }
        
#ifdef __ZEPHYR__
        // Find and remove from the poll array
        bool found = false;
        for (size_t i = 0; i < file->context->n_fds_used; i++) {
            if (file->context->files[i] == file) {
                found = true;
                
                // Move last element to current position to fill gap
                if (i < file->context->n_fds_used - 1) {
                    file->context->fds[i] = file->context->fds[file->context->n_fds_used - 1];
                    file->context->files[i] = file->context->files[file->context->n_fds_used - 1];
                }
                file->context->n_fds_used--;
                
                // Clear ready link
                c_list_unlink(&file->ready_link);
                --file->context->n_files;
                
                break;
            }
        }
        
        if (!found) {
            printk("[dispatch] dispatch_file_deinit: file=%p not found in context! n_files=%zu, n_fds_used=%zu\n", 
                    file, file->context->n_files, file->context->n_fds_used);
        }
#else
                int r;

                r = epoll_ctl(file->context->epoll_fd, EPOLL_CTL_DEL, file->fd, NULL);
                c_assert(r >= 0);

                --file->context->n_files;
                c_list_unlink(&file->ready_link);
#endif

        file->fd = -1;
        file->fn = NULL;
        file->context = NULL;
}

/**
 * dispatch_file_select() - select notification mask
 * @file:               dispatch file
 * @mask:               event mask
 *
 * This selects the events specified in @mask for notification. That is, if
 * those events are signalled by the kernel, the callback of @file will be
 * invoked for those events.
 *
 * Once you lost interest in a given event, you must deselect it via
 * dispatch_file_deselect(). Otherwise, you will keep being notified of the
 * event.
 *
 * Once you handled an event fully, you must clear it via dispatch_file_clear()
 * to tell the dispatcher that you should only be invoked for the event
 * when the kernel signals it again.
 */
void dispatch_file_select(DispatchFile *file, uint32_t mask) {
        c_assert(!(mask & ~file->kernel_mask));

        file->user_mask |= mask;
        if ((file->user_mask & file->events) && !c_list_is_linked(&file->ready_link))
                c_list_link_tail(&file->context->ready_list, &file->ready_link);
}

/**
 * dispatch_file_deselect() - deselect notification mask
 * @file:               dispatch file
 * @mask:               event mask
 *
 * This is the inverse of dispatch_file_select() and removes a given event mask
 * from the user-mask. The callback will no longer be invoked for those events.
 */
void dispatch_file_deselect(DispatchFile *file, uint32_t mask) {
        c_assert(!(mask & ~file->kernel_mask));

        file->user_mask &= ~mask;
        if (!(file->events & file->user_mask))
                c_list_unlink(&file->ready_link);
}

/**
 * dispatch_file_clear() - clear kernel event mask
 * @file:               dispatch file
 * @mask:               event mask
 *
 * This clears the events in @mask from the pending kernel event mask. That is,
 * those events are now considered as 'handled'. The kernel must notify us of
 * them again to reconsider them.
 */
void dispatch_file_clear(DispatchFile *file, uint32_t mask) {
        c_assert(!(mask & ~file->kernel_mask));

        file->events &= ~mask;
        if (!(file->events & file->user_mask))
                c_list_unlink(&file->ready_link);
}

/**
 * dispatch_context_init() - initialize dispatch context
 * @ctx:                dispatch context
 *
 * This initializes a new dispatch context.
 *
 * Return: 0 on success, negative error code on failure.
 */
int dispatch_context_init(DispatchContext *ctx) {
        *ctx = (DispatchContext)DISPATCH_CONTEXT_NULL(*ctx);

#ifdef __ZEPHYR__
        // Allocate initial space for the fd tables and the poll() scratch set
        int ret = dispatch_context_grow(ctx, 8);
        if (ret)
            return error_origin(ret);

        // Initialize termination pipe
        ret = socketpair(AF_UNIX, SOCK_STREAM, 0, ctx->terminate_pipe);
        if (ret < 0) {
            printk("[dispatch] socketpair failed: %d\n", errno);
            free(ctx->fds);
            free(ctx->files);
            free(ctx->poll_fds);
            ctx->fds = NULL;
            ctx->files = NULL;
            ctx->poll_fds = NULL;
            ctx->n_fds_allocated = 0;
            return error_origin(-errno);
        }
#else
        ctx->epoll_fd = epoll_create1(EPOLL_CLOEXEC);
        if (ctx->epoll_fd < 0)
                return error_origin(-errno);
#endif

        return 0;
}

/**
 * dispatch_context_deinit() - deinitialize dispatch context
 * @ctx:                dispatch context
 *
 * This deinitializes a dispatch context. The caller must make sure no
 * dispatch-file is registered on it.
 *
 * The context will be set into an deinitialized state afterwards. Hence, it is
 * safe to call this function multiple times.
 */
void dispatch_context_deinit(DispatchContext *ctx) {

        
        c_assert(!ctx->n_files);
        c_assert(c_list_is_empty(&ctx->ready_list));

#ifdef __ZEPHYR__
        free(ctx->fds);
        free(ctx->files);
        free(ctx->poll_fds);
        ctx->fds = NULL;
        ctx->files = NULL;
        ctx->poll_fds = NULL;

        // Close termination pipes
        if (ctx->terminate_pipe[0] != -1) {
            close(ctx->terminate_pipe[0]);
        }
        if (ctx->terminate_pipe[1] != -1) {
            close(ctx->terminate_pipe[1]);
        }

        ctx->n_fds_allocated = 0;
        ctx->n_fds_used = 0;
#else
        ctx->epoll_fd = c_close(ctx->epoll_fd);
#endif
}

/**
 * dispatch_context_poll() - fetch events from kernel
 * @ctx:                dispatch context
 * @timeout:            poll timeout
 *
 * This calls into epoll_wait(2) to fetch events on all registered
 * dispatch-files from the kernel. @timeout is passed unmodified to
 * epoll_wait().
 *
 * The events fetched from the kernel are merged into our list of
 * dispatch-files. Nothing is dispatched! The data is merely fetched from the
 * kernel.
 *
 * Return: 0 on success, negative error code on failure.
 */
int dispatch_context_poll(DispatchContext *ctx, int timeout) {
#ifdef __ZEPHYR__
    size_t total_fds = ctx->n_fds_used;
    struct pollfd *pfds = ctx->poll_fds;

//     LOG_INF("[dispatch] dispatch_context_poll: total_fds=%zu", total_fds);

    // Check if arrays are valid
    if ((total_fds > 0 && (!ctx->fds || !ctx->files)) ||
        !pfds || ctx->n_fds_allocated < total_fds) {
        printk("[dispatch] dispatch_context_poll: invalid fd tables, n_fds_used=%zu allocated=%zu\n",
                total_fds, ctx->n_fds_allocated);
        return error_origin(-EFAULT);
    }

    /* Build the poll() set from the interest masks, i.e. what epoll_ctl()
     * registered on Linux. The array belongs to the context (see
     * dispatch_context_grow()), so a round no longer allocates: this used to be
     * two malloc()/free() pairs per round, on a loop that runs hundreds of
     * times per second. */
    for (size_t i = 0; i < total_fds; i++) {
        DispatchFile *f = ctx->files[i];

        if (!f) {
            printk("[dispatch] dispatch_context_poll: files[%u] is NULL!\n", i);
            return error_origin(-EFAULT);
        }
        pfds[i].fd = ctx->fds[i].fd;
        pfds[i].events = f->user_mask;  // 监听 user_mask 中的事件
        pfds[i].revents = 0;
    }

    // Add terminate_pipe[0] to poll set for wake-up notifications
    pfds[total_fds].fd = ctx->terminate_pipe[0];
    pfds[total_fds].events = POLLIN;
    pfds[total_fds].revents = 0;

    // Validate all FDs before calling poll
    for (size_t i = 0; i < total_fds + 1; i++) {
        if (pfds[i].fd < 0) {
            printk("[dispatch] dispatch_context_poll: Invalid fd at index %zu: fd=%d\n", i, pfds[i].fd);
            return error_origin(-EINVAL);
        }
    }

    /* Recorded for the diagnostics, so a sample shows what this round asked
     * for (negative = wait for the next event, 0 = non-blocking). */
    z_dispatch_timeout_last = timeout;

    /* Fairness guard, see DISPATCH_MAX_BUSY_MS. Only time spent without ever
     * blocking counts, so neither an idle loop (blocked right below) nor a lone
     * request/reply exchange ever pays for it. */
    if (ctx->busy_ms >= DISPATCH_MAX_BUSY_MS) {
        int64_t sleep_t0 = k_uptime_get();

        k_msleep(1);  // one tick: 10 ms with CONFIG_SYS_CLOCK_TICKS_PER_SEC=100
        z_dispatch_sleep_ms += (uint32_t)(k_uptime_get() - sleep_t0);
        ctx->busy_ms = 0;
    }

    int64_t poll_t0 = k_uptime_get();
    int result = poll(pfds, total_fds + 1, timeout);

    /* How long poll() actually slept: tells a blocking wait from an early
     * return (the fd was already ready, EINTR, a wait queue that is signalled
     * for good, ...).
     *
     * Three cases:
     *   - it waited (>= 1 ms): the CPU was handed over, reset the guard;
     *   - it returned 0 without waiting: a broken wait, handled below;
     *   - it returned something within the clock's resolution: busy, but it
     *     did dispatch work, so it only counts towards DISPATCH_MAX_BUSY_MS. */
    z_dispatch_poll_ms_last = (uint32_t)(k_uptime_get() - poll_t0);
    z_dispatch_poll_ms_sum += z_dispatch_poll_ms_last;

    if (z_dispatch_poll_ms_last != 0) {
        ctx->busy_ms = 0;
    } else if (result == 0 && timeout != 0) {
        /* poll() neither waited nor found anything -- see the comment above
         * DISPATCH_MAX_BUSY_MS. Hand the CPU back for one tick: without this
         * the loop spins at ~3000 rounds/s on preempt priority 0 and nothing
         * else in the system ever runs. */
        int64_t sleep_t0 = k_uptime_get();

        z_dispatch_short_returns++;
        k_msleep(1);
        z_dispatch_sleep_ms += (uint32_t)(k_uptime_get() - sleep_t0);
        ctx->busy_ms = 0;
    } else {
        if (ctx->busy_ms < DISPATCH_MAX_BUSY_MS)
            ctx->busy_ms += 1;
    }

    z_dispatch_rounds++;
    z_dispatch_heartbeat++;  /* read by the application watchdog */
    z_dispatch_nfds = (uint32_t)(total_fds + 1);
    if (z_dispatch_nfds > z_dispatch_peak_nfds) {
        z_dispatch_peak_nfds = z_dispatch_nfds;
    }
    if (result == 0) {
        z_dispatch_idle_rounds++;
    }

    if (result < 0) {
        if (errno == EINTR)
            return 0;
        printk("[dispatch] dispatch_context_poll: poll error, errno=%d\n", errno);
        return error_origin(-errno);
    }

    // Clear the terminate_pipe by reading once
    // Note: Zephyr's socketpair recv doesn't support MSG_DONTWAIT, so we only read once
    if (pfds[total_fds].revents & POLLIN) {
        char buffer[32];
        ssize_t read_bytes = recv(ctx->terminate_pipe[0], buffer, sizeof(buffer), 0);
        if (read_bytes <= 0) {
            printk("[dispatch] dispatch_context_poll: recv returned %zd, errno=%d\n", read_bytes, errno);
        }
    }

    // 处理结果并更新文件事件
    // 注意：poll 是电平触发，不同于 epoll 的边沿触发
    // 对于 poll，revents 表示的是当前状态，而不是边沿事件
    // 因此我们只关心 user_mask 中请求的事件，并直接用 revents 的对应位来更新
    for (size_t i = 0; i < total_fds; i++) {
        DispatchFile *f = ctx->files[i];

        // 检查 NULL 指针和野指针
        if (!f || f->fd < 0) {
            printk("[dispatch] dispatch_context_poll: fd[%u] has invalid DispatchFile\n", i);
            continue;
        }

        // 验证 context 指针
        if (f->context != ctx) {
            printk("[dispatch] dispatch_context_poll: fd[%u] DispatchFile has wrong context\n", i);
            continue;
        }

        if (pfds[i].revents)
            z_dispatch_events++;

        /* Only events somebody selected are of interest. The mask is assigned
         * rather than accumulated, because revents describes the current state
         * (level triggered), not an edge.
         *
         * Note that revents can be non-zero while nothing survives the mask
         * (POLLHUP/POLLERR on a file that deselected them, events == 0 on
         * purpose, ...). Such a file must be taken off the ready list as well,
         * otherwise dispatch() would call it with no pending events. */
        f->events = pfds[i].revents & f->kernel_mask & f->user_mask;
        if (f->events) {
            if (!c_list_is_linked(&f->ready_link))
                c_list_link_tail(&f->context->ready_list, &f->ready_link);
        } else {
            if (c_list_is_linked(&f->ready_link))
                c_list_unlink(&f->ready_link);
        }
    }

#else
        _c_cleanup_(c_freep) void *buffer = NULL;
        struct epoll_event *events, *e;
        DispatchFile *f;
        size_t n;
        int r;

        n = ctx->n_files * sizeof(*events);
        if (n > 128UL * 1024UL) {
                buffer = malloc(n);
                if (!buffer)
                        return error_origin(-ENOMEM);

                events = buffer;
        } else {
                events = alloca(n);
        }

        r = epoll_wait(ctx->epoll_fd, events, ctx->n_files, timeout);
        if (r < 0) {
                if (errno == EINTR)
                        return 0;

                return error_origin(-errno);
        }

        while (r > 0) {
                e = &events[--r];
                f = e->data.ptr;

                c_assert(f->context == ctx);

                f->events |= e->events & f->kernel_mask;
                if ((f->events & f->user_mask) && !c_list_is_linked(&f->ready_link))
                        c_list_link_tail(&f->context->ready_list, &f->ready_link);
        }

#endif
        return 0;
}

/**
 * dispatch_context_dispatch() - dispatch pending events
 * @ctx:                dispatch context
 *
 * This runs one dispatch round on the given dispatch context. That is, it
 * dispatches all pending events and calls into the callbacks of the respective
 * dispatch-file.
 *
 * The first non-zero return code of any dispatch-file callback will break the
 * loop and cause a propagation of that error code to the caller.
 *
 * Return: 0 on success, otherwise the first non-zero return code of any
 *         dispatched file stops dispatching and is returned unmodified.
 */
int dispatch_context_dispatch(DispatchContext *ctx) {
        CList todo = (CList)C_LIST_INIT(todo);
        DispatchFile *file;
        int r;

#ifdef __ZEPHYR__
        int timeout;

        /*
         * Block in poll() only when there is nothing left to dispatch.
         *
         * Every ready file is dispatched exactly once per round, and files
         * whose callbacks left work pending are re-linked onto ready_list. A
         * non-empty ready_list is therefore work that the kernel will not
         * report again, and waiting for an event on it is what used to cost up
         * to 100 ms per round; polling without blocking costs one round.
         *
         * In every other case block until a file becomes ready. No wake-up can
         * be missed: interest masks are only changed by the callbacks of this
         * same thread, i.e. before poll() is entered again, and the only
         * cross-thread wake-up (dispatch_context_terminate()) writes to
         * terminate_pipe, which is always part of the set.
         */
        if (ctx->source)
                timeout = 0;            /* polled by the caller (sd-event) */
        else if (c_list_is_empty(&ctx->ready_list))
                timeout = DISPATCH_IDLE_TIMEOUT_MS;
        else
                timeout = 0;

        r = dispatch_context_poll(ctx, timeout);
#else
        /* Use non-blocking poll (timeout=0) to avoid blocking in dispatch phase.
         * The blocking should happen in sd_event_wait, not here. */
        r = dispatch_context_poll(ctx, ctx->source ? 0 : -1);
#endif

        if (r)
                return error_fold(r);

        /*
         * We want to dispatch @ctx->ready_list exactly once here. The trivial
         * approach would be to iterate it via c_list_for_each(). However, we
         * want to allow callbacks to modify their event masks, so we must
         * allow them to add and remove files arbitrarily. At the same time, we
         * want to prevent dispatching a single file twice, so we must make
         * sure to detect detach+reattach cycles to avoid starvation.
         *
         * Therefore, we simply fetch the entire ready-list into @todo and
         * handle it one-by-one, moving them back onto the ready-list. This is
         * safe against entry-removal in the callbacks, and it has a clearly
         * determined runtime.
         */
        c_list_swap(&todo, &ctx->ready_list);

        while ((file = c_list_first_entry(&todo, DispatchFile, ready_link))) {
                if (!file) {
                        printk("[dispatch] dispatch_context_dispatch: file is NULL!\n");
                        break;
                }
                if (file->fd < 0) {
                        c_list_unlink(&file->ready_link);
                        continue;
                }
                if (!file->fn) {
                        printk("[dispatch] dispatch_context_dispatch: file->fn is NULL!\n");
                        c_list_unlink(&file->ready_link);
                        continue;
                }
                if (file->context != ctx) {
                        printk("[dispatch] dispatch_context_dispatch: file->context mismatch: file=%p, ctx=%p\n", file->context, ctx);
                        c_list_unlink(&file->ready_link);
                        continue;
                }
                c_list_unlink(&file->ready_link);

                r = file->fn(file);
                if (error_trace(r)) {
                        c_list_splice(&ctx->ready_list, &todo);
                        break;
                }

                /* Only re-add to ready_list if there are pending events to handle.
                 * This prevents endless loops when all events have been cleared. */
                if (file->events & file->user_mask) {
                        c_list_link_tail(&ctx->ready_list, &file->ready_link);
                }
        }

        c_assert(c_list_is_empty(&todo));
        return r;
}

/**
 * dispatch_context_terminate() - signal termination
 */
void dispatch_context_terminate(DispatchContext *ctx) {
#ifdef __ZEPHYR__
    // 发送终止信号到管道
    char byte = 1;
    write(ctx->terminate_pipe[1], &byte, 1);  // 写入到写端
#else
    // On Linux, we might send a signal to interrupt the main loop
    // This is typically handled by signalfd in the original code
    // For direct termination, we could use a pipe write or similar
    // For now, we'll leave it empty as the original signalfd mechanism
    // handles termination differently
#endif
}
