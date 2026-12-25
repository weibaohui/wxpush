/*
 * wait.c —— bind / send 共用的「总等待窗口内循环长轮询」。
 *
 * iLink 的 getupdates 挂起时长并不固定：同一条连接可能 0.3 秒就返回，
 * 也可能 18 秒才返回，甚至超过客户端的单次超时。因此首次绑定不能只发
 * 一次长轮询就下结论，而是在一个总等待窗口内反复请求：
 *   - 单次长轮询默认 35 秒，并跟随响应里的 longpolling_timeout_ms；
 *   - 单次请求超时不超过窗口剩余时间；
 *   - 客户端超时（WX_ILINK_TIMEOUT）视为正常空响应：不报错，立即下一轮；
 *   - 等待配置锁也受窗口剩余时间约束，长轮询期间不持锁；
 *   - 普通错误等 2 秒重试（不因一次网络抖动直接失败），连续失败同样处理；
 *   - ret == -14 立即返回，由调用方提示重新 login；
 *   - 已收到消息但写回锁失败/未落盘时返回 WX_ILINK_UNCOMMITTED，
 *     由调用方区分“未收到消息”与“收到但未提交”并给出恢复说明；
 *   - 窗口结束仍无消息返回 WX_ILINK_NO_MSG，由调用方给出提示。
 */
#define _POSIX_C_SOURCE 200809L

#include <stdio.h>
#include <stdlib.h>
#include <time.h>

#include "ilink.h"
#include "util.h"

#define DEFAULT_WINDOW_MS 60000L
#define DEFAULT_POLL_TIMEOUT_MS 35000L
#define DEFAULT_RETRY_MS 2000L

/* 毫秒级睡眠，兼容 C99 + POSIX */
static void sleep_ms(long ms)
{
    struct timespec ts;

    if (ms <= 0) {
        return;
    }
    ts.tv_sec = (time_t)(ms / 1000);
    ts.tv_nsec = (long)((ms % 1000) * 1000000L);
    nanosleep(&ts, NULL);
}

int wx_ilink_bind(WxConf *c, long window_ms, int *got, char *err,
                  size_t errlen)
{
    long poll_ms = (long)wx_env_ms("WXPUSH_POLL_TIMEOUT_MS",
                                   DEFAULT_POLL_TIMEOUT_MS, 0,
                                   WX_ENV_TIMEOUT_MAX_MS);
    long retry_ms = (long)wx_env_ms("WXPUSH_RETRY_MS", DEFAULT_RETRY_MS, 0,
                                    WX_ENV_TIMEOUT_MAX_MS);
    long long deadline;
    int failures = 0;

    if (poll_ms <= 0) {
        poll_ms = DEFAULT_POLL_TIMEOUT_MS;
    }
    if (window_ms <= 0) {
        window_ms = (long)wx_env_ms("WXPUSH_BIND_WAIT_MS",
                                    DEFAULT_WINDOW_MS, 0,
                                    WX_ENV_TIMEOUT_MAX_MS);
        if (window_ms <= 0) {
            window_ms = DEFAULT_WINDOW_MS;
        }
    }
    deadline = wx_now_ms() + (long long)window_ms;
    *got = 0;
    if (errlen > 0) {
        err[0] = '\0';
    }

    for (;;) {
        long remaining = (long)(deadline - wx_now_ms());
        long timeout_ms;
        long next_poll_ms = 0;
        char perr[512] = "";
        int rc;

        if (remaining <= 0) {
            break;
        }
        timeout_ms = poll_ms < remaining ? poll_ms : remaining;
        rc = wx_ilink_poll(c, timeout_ms, deadline, got, &next_poll_ms, perr,
                           sizeof(perr));
        if (next_poll_ms > 0) {
            poll_ms = next_poll_ms;
        }
        if (rc == WX_ILINK_OK && *got) {
            return WX_ILINK_OK;
        }
        if (rc == WX_ILINK_TOKEN_EXPIRED) {
            snprintf(err, errlen, "%s", perr);
            return rc;
        }
        if (rc == WX_ILINK_UNCOMMITTED) {
            snprintf(err, errlen, "%s", perr);
            return rc;
        }
        if (rc == WX_ILINK_TIMEOUT || rc == WX_ILINK_OK ||
            rc == WX_ILINK_NO_MSG || rc == WX_ILINK_LOCK_TIMEOUT) {
            failures = 0;
            continue; /* 客户端超时 = 正常空响应，立即下一轮 */
        }

        /* 普通错误：等待 2 秒后重试；每 3 次才提示一次，避免刷屏 */
        failures++;
        if (failures == 1 || (failures % 3) == 0) {
            fprintf(stderr, "警告：%s（%ld 秒后自动重试）\n", perr,
                    retry_ms / 1000);
        }
        sleep_ms(retry_ms);
    }

    if (*got) {
        return WX_ILINK_OK;
    }
    return WX_ILINK_NO_MSG;
}
