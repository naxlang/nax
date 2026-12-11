//
// Created by weiwenhao on 2023/11/16.
//

#include "sysmon.h"

#include "processor.h"

#define CO_TIMEOUT (10 * 1000 * 1000ULL) // ns
#define SYSMON_INTERVAL (5 * 1000 * 1000ULL) // ns
#define GC_EVAL_INTERVAL (100 * 1000 * 1000ULL) // ns

static uv_once_t sysmon_once = UV_ONCE_INIT;
static uv_mutex_t sysmon_lock;
static uv_cond_t sysmon_cond;
static bool sysmon_notified;
static _Atomic bool sysmon_idle;

static void sysmon_init(void) {
    if (uv_mutex_init(&sysmon_lock) != 0 || uv_cond_init(&sysmon_cond) != 0) {
        fputs("sysmon: failed to initialize wait state\n", stderr);
        abort();
    }
}

static void sysmon_notify(void) {
    uv_mutex_lock(&sysmon_lock);
    // Keep the notification pending even if sysmon has yet to start waiting.
    if (!sysmon_notified) {
        sysmon_notified = true;
        uv_cond_signal(&sysmon_cond);
    }
    uv_mutex_unlock(&sysmon_lock);
}

void sysmon_notify_runnable(void) {
    if (atomic_load(&sysmon_idle)) {
        sysmon_notify();
    }
}

void sysmon_notify_stw(void) {
    uv_once(&sysmon_once, sysmon_init);
    sysmon_notify();
}

// 等待 1000ms 的时间，如果无法抢占则 deadlock
#define PREEMPT_TIMEOUT 1000

static void solo_processor_sysmon() {
    // - 监控状态处于 running solo processor, 需要做的工作有
    // 1. 遍历 solo_processor 需要先获取 solo processor lock
    // 2. 如果 solo processor exit 需要进行清理
    // 3. 如果 solo processor.need_stw == true, 则需要辅助 processor 进入 safe_point
    //        TRACEF("[wait_sysmon.solo] wait solo_processor_locker");
    //        mutex_lock(&solo_processor_locker);
    //        TRACEF("[wait_sysmon.solo] get solo_processor_locker, solo_p_count=%d", solo_processor_count);
    //
    //        n_processor_t *prev = NULL;
    //        n_processor_t *p = solo_processor_list;
    //        while (p) {
    //            if (p->status == P_STATUS_EXIT) {
    //                RDEBUGF("[wait_sysmon.solo] p=%p, index=%d, exited, prev=%p,  will remove from solo_processor_list=%p",
    //                        p, p->index, prev,
    //                        solo_processor_list);
    //
    //                n_processor_t *exited = p;
    //                if (prev) {
    //                    prev->next = p->next;
    //                    p = p->next;
    //                } else {
    //                    solo_processor_list = p->next;
    //                    p = p->next;
    //                }
    //
    //                processor_free(exited);
    //                RDEBUGF("[wait_sysmon.solo] p=%p remove from solo processor list, prev=%p, solo_processor_list=%p",
    //                        exited, prev,
    //                        solo_processor_list);
    //
    //                continue;
    //            }
    //
    //            // solo processor 仅需要 stw 的时候进行抢占, 由于锁定了 solo_processor_locker, 所以其他线程此时
    //            // 无法对 p->need_stw 进行解锁。
    //            if (p->need_stw == 0) {
    //                TRACEF("[wait_sysmon.solo] processor_index=%d, current not need stw, will skip", p->index);
    //
    //                prev = p;
    //                p = p->next;
    //                continue;
    //            }
    //
    //            // 不知道是不是自己的 stw 锁，难道需要重复解锁？什么时候解锁比较合适？processor_stop_stw() 之后？
    //            // 什么时候将 safe_point 配置为 false 呢？也在 processor_stop_stw 之后？
    //            if (processor_safe(p)) {
    //                RDEBUGF("[wait_sysmon.solo] processor_index=%d, in safe_point, will skip", p->index);
    //
    //                prev = p;
    //                p = p->next;
    //                continue;
    //            }
    //
    //            if (p->status != P_STATUS_RUNNING && p->status != P_STATUS_TPLCALL && p->status != P_STATUS_RTCALL) {
    //                RDEBUGF("[wait_sysmon.solo] p->status=%d, not running/tplcall/rtcall, p_index=%d, will skip", p->status,
    //                        p->index);
    //
    //                prev = p;
    //                p = p->next;
    //                continue;
    //            }
    //
    //            // 仅仅超时才考虑进行抢占或者辅助 safe_point
    //            uint64_t co_start_at = p->co_started_at;
    //            if (co_start_at == 0) {
    //                RDEBUGF("[wait_sysmon.share] p_index=%d, co=%p co_stared_at = 0, will skip", p->index, p->coroutine);
    //                continue;
    //            }
    //            uint64_t time = (uv_hrtime() - co_start_at);
    //            if (time < CO_TIMEOUT) {
    //                RDEBUGF("[wait_sysmon.share] p_index=%d, co=%p run not timeout(%lu ms), will skip", p->index,
    //                        p->coroutine,
    //                        time / 1000 / 1000);
    //                continue;
    //            }
    //
    //            RDEBUGF("[wait_sysmon.solo] run timeout, will get thread_locker, p_index_%d=%d(%lu)", p->share, p->index,
    //                    (uint64_t) p->thread_id);
    //            continue; // TODO 暂时取消辅助 GC，以协作式 GC 为主
    //
    //
    //            int trylock = mutex_times_trylock(&p->thread_locker, 10);
    //            if (trylock == -1) {
    //                RDEBUGF("[wait_sysmon.solo] trylock failed, p_index_%d=%d(%lu), p_status=%d", p->share, p->index,
    //                        (uint64_t) p->thread_id,
    //                        p->status);
    //                continue;
    //            }
    //
    //            DEBUGF("[wait_sysmon.solo.thread_locker] success get thread_locker, p_index_%d=%d(%lu), p_status=%d",
    //                   p->share, p->index,
    //                   (uint64_t) p->thread_id, p->status);
    //
    //            if (p->need_stw == 0) {
    //                RDEBUGF("[wait_sysmon.solo.thread_locker] not need stw, p_index_%d=%d(%lu), will goto unlock", p->share,
    //                        p->index,
    //                        (uint64_t) p->thread_id);
    //
    //                goto SOLO_UNLOCK_NEXT;
    //            }
    //
    //            if (processor_safe(p)) {
    //                RDEBUGF("[wait_sysmon.solo.thread_locker] already in safe_point, p_index_%d=%d(%lu), will goto unlock",
    //                        p->share, p->index,
    //                        (uint64_t) p->thread_id);
    //
    //                goto SOLO_UNLOCK_NEXT;
    //            }
    //
    //            if (p->status != P_STATUS_RUNNING && p->status != P_STATUS_TPLCALL && p->status != P_STATUS_RTCALL) {
    //                DEBUGF(
    //                        "[wait_sysmon.solo.thread_locker] p->status=%d, not running/tplcall/rtcall, p_index=%d, goto unlock",
    //                        p->status,
    //                        p->index);
    //
    //                goto SOLO_UNLOCK_NEXT;
    //            }
    //
    //            co_start_at = p->co_started_at;
    //            if (co_start_at == 0) {
    //                DEBUGF("[wait_sysmon.solo.thread_locker] p_index=%d, p_status=%d, co_stared_at = 0, goto unlock",
    //                       p->index, p->status);
    //                goto SOLO_UNLOCK_NEXT;
    //            }
    //            time = (uv_hrtime() - co_start_at);
    //            if (time < CO_TIMEOUT) {
    //                DEBUGF("[wait_sysmon.solo.thread_locker] p_index=%d, not run timeout(%lu ms),  goto unlock", p->index,
    //                       time / 1000 / 1000);
    //                goto SOLO_UNLOCK_NEXT;
    //            }
    //
    //            DEBUGF(
    //                    "[wait_sysmon.solo.thread_locker] p_index=%d run timeout(%lu ms) need assist to safe_point, will exclude rtcall status",
    //                    p->index, time / 1000 / 1000);
    //
    //            // 禁止 rtcall 状态
    //            while (true) {
    //                // rtcall -> running/dispatch
    //                if (p->status != P_STATUS_RTCALL) {
    //                    break;
    //                }
    //
    //                // 进入到 STW 安全状态
    //                if (p->status == P_STATUS_DISPATCH) {
    //                    DEBUGF(
    //                            "[wait_sysmon.solo.thread_locker] p_index=%d(%lu), p_status=%d co=%p change dispatch, will unlock",
    //                            p->index,
    //                            (uint64_t) p->thread_id, p->status, p->coroutine);
    //                    goto SOLO_UNLOCK_NEXT;
    //                }
    //
    //                usleep(1 * 1000);
    //            }
    //
    //            DEBUGF(
    //                    "[wait_sysmon.solo.thread_locker] p_index=%d(%lu), p_status=%d co=%p not eq rtcall, will get gc_stw_locker",
    //                    p->index,
    //                    (uint64_t) p->thread_id, p->status, p->coroutine);
    //
    //            // gc_stw_locker 禁止 tplcall -> running
    ////            mutex_lock(&p->gc_solo_stw_locker);
    //            DEBUGF("[wait_sysmon.solo.thread_locker] success get gc_stw_locker, p_index_%d=%d(%lu), p_status=%d",
    //                   p->share, p->index, (uint64_t) p->thread_id, p->status);
    //
    //            assert(p->status == P_STATUS_RUNNING || p->status == P_STATUS_TPLCALL || p->status == P_STATUS_DISPATCH);
    //
    //            DEBUGF("[wait_sysmon.solo.thread_locker] p_index=%d(%lu), p_status=%d co=%p not eq rtcall", p->index,
    //                   (uint64_t) p->thread_id,
    //                   p->status, p->coroutine);
    //
    //            // 判断完以后可能已经进入到了 dispatch, 进入到 dispatch 意味着可以主动进入 stw 状态, 但是此时预缓存了 p->need_stw,
    //            // 倒也不用担心开启了新一轮的 gc
    //            uint64_t need_stw = p->need_stw;
    //            if (p->status == P_STATUS_TPLCALL) {
    //                // gc_solo_stw_locker 获取成功， 辅助进入 gc 状态
    //                if (p->safe_point < need_stw) {
    //                    p->safe_point = need_stw;
    //                }
    //                DEBUGF(
    //                        "[wait_sysmon.solo.thread_locker] p_index=%d(%lu), p_status=%d co=%p in tplcall, assist to safe point, goto unlock",
    //                        p->index, (uint64_t) p->thread_id, p->status, p->coroutine);
    //                goto SOLO_UNLOCK_NEXT;
    //            }
    //
    //            if (p->status == P_STATUS_DISPATCH) {
    //                DEBUGF("[wait_sysmon.solo.thread_locker] p_index=%d(%lu), p_status=%d co=%p in dispatch, goto unlock",
    //                       p->index,
    //                       (uint64_t) p->thread_id, p->status, p->coroutine);
    //                goto SOLO_UNLOCK_NEXT;
    //            }
    //
    //            assert(p->status == P_STATUS_RUNNING);
    //
    //            DEBUGF(
    //                    "[wait_sysmon.solo.thread_locker] p_index=%d(%lu),p_status=%d co=%p running timeout will send SIGURG",
    //                    p->index,
    //                    (uint64_t) p->thread_id, p->status, p->coroutine);
    //
    //            if (pthread_kill(p->thread_id, SIGURG) != 0) {
    //                assert(false && "error sending SIGURG to thread");
    //            }
    //
    //            DEBUGF("[wait_sysmon.solo.thread_locker] p_index=%d send SIGURG success", p->index);
    //            p->status = P_STATUS_PREEMPT;
    //        SOLO_UNLOCK_NEXT:
    //            mutex_unlock(&p->thread_locker);
    //
    //            DEBUGF("[wait_sysmon.solo.thread_locker] unlocker, p_index_%d=%d", p->share, p->index);
    //
    //            prev = p;
    //            p = p->next;
    //        }
    //
    //        mutex_unlock(&solo_processor_locker);
    //        DEBUGF("[wait_sysmon.solo] solo_processor_locker unlock");
}

static bool processor_sysmon(void) {
    bool active = false;
    // - 监控长时间被占用的 share processor 进行抢占式调度
    PROCESSOR_FOR(processor_list) {
        if (!p->thread_waked) {
            continue;
        }

        uint64_t stw_time = global_safepoint.value;

        // 普通 yield 需要同 processor 存在待运行任务；GC STW 不受此限制。
        if (stw_time == 0 && p->runnable_list.count == 0) {
            DEBUGF("[processor_sysmon] p_index=%d p_status=%d runnable_list.count == 0 cannot preempt, will skip", p->index, p->status);
            continue;
        }
        active = true;

        // running 既 coroutine running
        if (p->status != P_STATUS_RUNNING) {
            DEBUGF("[processor_sysmon] p_index=%d p_status=%d cannot preempt, will skip", p->index, p->status);
            continue;
        }

        coroutine_t *co = p->coroutine;
        assert(co); // p co 切换期间不会清空 co 了
        if (co->flag & FLAG(CO_FLAG_RTFN)) { // rt fn 包括 gc_work/signal_handle
            DEBUGF("[processor_sysmon] p_index=%d(%lu), co=%p is runtime fn, will skip", p->index,
                   (uint64_t) p->thread_id, p->coroutine);
            continue;
        }

        if (stw_time != 0) {
            co->safepoint = stw_time;
            DEBUGF("[processor_sysmon] p_index=%d(%lu), co=%p set gc safepoint=%lu", p->index,
                   (uint64_t) p->thread_id, co, stw_time);
            continue;
        }

        uint64_t co_start_at = p->co_started_at;
        if (co_start_at == 0) {
            DEBUGF("[wait_sysmon.share] p_index=%d, co=%p/%p co_stared_at = 0, will skip", p->index, p->coroutine,
                   co);
            continue;
        }
        uint64_t safepoint_time = uv_hrtime();
        uint64_t time = (safepoint_time - co_start_at);
        if (time < CO_TIMEOUT) {
            DEBUGF("[processor_sysmon] p_index=%d, co=%p/%p run not timeout(%lu ms), will skip", p->index,
                   p->coroutine, co,
                   time / 1000 / 1000);
            continue;
        }

        if (co->safepoint == 0) {
            co->safepoint = safepoint_time;
        }

        DEBUGF("[processor_sysmon] p_index=%d(%lu), co=%p run timeout=%d ms(co_start=%ld) set safepoint=%lu", p->index,
               (uint64_t) p->thread_id, p->coroutine, time / 1000 / 1000, co_start_at / 1000 / 1000,
               co->safepoint);
    }
    return active;
}

static bool sysmon_work_pending(void) {
    if (global_safepoint.value != 0) {
        return true;
    }
    PROCESSOR_FOR(processor_list) {
        if (!rt_linked_fixalloc_empty(&p->runnable_list)) {
            return true;
        }
    }
    return false;
}

static void sysmon_wait_until(uint64_t deadline) {
    uv_mutex_lock(&sysmon_lock);
    while (!sysmon_notified) {
        uint64_t now = uv_hrtime();
        if (now >= deadline) {
            break;
        }
        uv_cond_timedwait(&sysmon_cond, &sysmon_lock, deadline - now);
    }
    sysmon_notified = false;
    uv_mutex_unlock(&sysmon_lock);
}

static void wait_sysmon(void *arg) {
    uint64_t next_gc = uv_hrtime() + GC_EVAL_INTERVAL;
    while (true) {
        uint64_t now = uv_hrtime();
        if (now >= next_gc) {
            next_gc = now + GC_EVAL_INTERVAL;
            runtime_eval_gc();
        }

        bool active = processor_sysmon();
        atomic_store(&sysmon_idle, !active);
        // Publish the idle state before checking queues under their locks. An
        // enqueue concurrent with parking either appears here or signals us.
        if (!active && sysmon_work_pending()) {
            atomic_store(&sysmon_idle, false);
            processor_sysmon();
            active = true;
        }
        uint64_t deadline = next_gc;
        if (active) {
            uint64_t next_scan = uv_hrtime() + SYSMON_INTERVAL;
            if (next_scan < deadline) {
                deadline = next_scan;
            }
        }
        sysmon_wait_until(deadline);
    }
}

void wait_sysmond(void) {
    uv_once(&sysmon_once, sysmon_init);
    uv_thread_t thread_id;

    int result = uv_thread_create(&thread_id, wait_sysmon, NULL);
    if (result != 0) {
        fprintf(stderr, "sysmon: failed to start thread: %s\n", uv_strerror(result));
        abort();
    }
    DEBUGF("[wait_sysmond] sysmon thread created");
}
