/*
 * daemon.c —— wxpush daemon 连续长轮询循环。
 *
 * 与官方 Node SDK（@tencent-weixin/openclaw-weixin 2.4.10）的
 * src/monitor/monitor.ts + src/api/api.ts 对齐：
 *   - 默认长轮询超时 35 秒，可用 --poll-timeout 或 WXPUSH_POLL_TIMEOUT_MS 覆盖
 *   - 响应里的 longpolling_timeout_ms > 0 时更新下一轮超时
 *   - 客户端超时视为正常空响应：不报错、不等待、立即发下一轮
 *   - 成功/空响应立即继续，连续失败计数清零
 *   - 其它错误：第 1~2 次等 2 秒重试，第 3 次等 30 秒并清零计数
 *   - ret == -14：提示重新登录并退出
 */
#define _POSIX_C_SOURCE 200809L

#include <stdio.h>
#include <stdlib.h>
#include <time.h>

#include "ilink.h"
#include "util.h"

#define DEFAULT_POLL_TIMEOUT_MS 35000L
#define DEFAULT_RETRY_MS 2000L
#define DEFAULT_BACKOFF_MS 30000L
#define MAX_CONSECUTIVE_FAILURES 3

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

int wx_ilink_daemon(WxConf *c, long poll_timeout_ms)
{
    long retry_ms = (long)wx_env_ms("WXPUSH_RETRY_MS", DEFAULT_RETRY_MS, 0,
                                    WX_ENV_TIMEOUT_MAX_MS);
    long backoff_ms = (long)wx_env_ms("WXPUSH_BACKOFF_MS",
                                      DEFAULT_BACKOFF_MS, 0,
                                      WX_ENV_TIMEOUT_MAX_MS);
    int failures = 0;
    int was_failure = 0;

    if (poll_timeout_ms <= 0) {
        poll_timeout_ms = (long)wx_env_ms("WXPUSH_POLL_TIMEOUT_MS",
                                          DEFAULT_POLL_TIMEOUT_MS, 0,
                                          WX_ENV_TIMEOUT_MAX_MS);
    }
    if (poll_timeout_ms <= 0) {
        poll_timeout_ms = DEFAULT_POLL_TIMEOUT_MS;
    }

    printf("wxpush daemon 已启动，持续监听消息（Ctrl-C 退出）…\n");
    fflush(stdout);
    for (;;) {
        char err[512] = "";
        long next_poll_ms = 0;
        int got = 0;
        int rc = wx_ilink_poll(c, poll_timeout_ms, 0, &got, &next_poll_ms,
                               err, sizeof(err));

        if (next_poll_ms > 0) {
            poll_timeout_ms = next_poll_ms;
        }
        if (rc == WX_ILINK_TOKEN_EXPIRED) {
            fprintf(stderr, "错误：%s，请重新运行 wxpush login\n", err);
            return WX_ILINK_TOKEN_EXPIRED;
        }
        if (rc == WX_ILINK_LOCK_TIMEOUT) {
            fprintf(stderr, "提示：%s，稍后重试\n", err);
            failures = 0;
            sleep_ms(retry_ms);
            continue;
        }
        if (rc == WX_ILINK_UNCOMMITTED) {
            fprintf(stderr,
                    "警告：已收到消息但会话状态未保存到磁盘，daemon 下一轮"
                    "会从磁盘重读，不会补交这份响应；其他命令或重启后也"
                    "看不到这次更新。请稍后重新运行 wxpush bind，或让用户"
                    "再发一条消息以重新获取凭据\n");
            failures = 0;
            sleep_ms(retry_ms);
            continue;
        }
        if (rc == WX_ILINK_OK || rc == WX_ILINK_NO_MSG ||
            rc == WX_ILINK_TIMEOUT) {
            failures = 0;
            if (got) {
                printf("已刷新 context_token（用户 %s）\n", c->to_user_id);
                fflush(stdout);
            }
            if (was_failure) {
                fprintf(stderr, "网络或服务已恢复，继续长轮询\n");
                was_failure = 0;
            }
            continue;
        }
        fprintf(stderr, "警告：%s\n", err);
        failures++;
        was_failure = 1;
        if (failures >= MAX_CONSECUTIVE_FAILURES) {
            sleep_ms(backoff_ms);
            failures = 0;
        } else {
            sleep_ms(retry_ms);
        }
    }
}
