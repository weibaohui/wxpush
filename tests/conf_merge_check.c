/*
 * conf_merge_check.c —— 自测用：校验 getupdates 合并写回的时间戳保护与游标 CAS。
 */
#include <stdio.h>
#include <string.h>

#include "conf.h"

static int failures = 0;

static void expect_str(const char *label, const char *got, const char *want)
{
    if (strcmp(got, want) != 0) {
        fprintf(stderr, "%s: got '%s', want '%s'\n", label, got, want);
        failures++;
    }
}

static void expect_ll(const char *label, long long got, long long want)
{
    if (got != want) {
        fprintf(stderr, "%s: got %lld, want %lld\n", label, got, want);
        failures++;
    }
}

static void base_disk(WxConf *disk)
{
    memset(disk, 0, sizeof(*disk));
    snprintf(disk->base_url, sizeof(disk->base_url), "%s",
             "https://disk.example/");
    snprintf(disk->cdn_base_url, sizeof(disk->cdn_base_url), "%s",
             "https://cdn.example/c2c");
    snprintf(disk->bot_token, sizeof(disk->bot_token), "%s", "token-disk");
    snprintf(disk->to_user_id, sizeof(disk->to_user_id), "%s", "wxid-disk");
    snprintf(disk->context_token, sizeof(disk->context_token), "%s",
             "ctx-disk");
    disk->context_token_at = 2000;
    snprintf(disk->channel_version, sizeof(disk->channel_version), "%s",
             "2.4.10");
    snprintf(disk->get_updates_buf, sizeof(disk->get_updates_buf), "%s",
             "buf-disk");
    snprintf(disk->path, sizeof(disk->path), "%s", "/tmp/conf.ini");
}

static void check_empty_update(void)
{
    WxConf disk;
    WxConf merged;
    WxConfPollUpdate update;

    base_disk(&disk);
    memset(&update, 0, sizeof(update));
    wx_conf_merge_poll(&merged, &disk, "buf-disk", &update);
    expect_str("empty: bot_token", merged.bot_token, "token-disk");
    expect_str("empty: context", merged.context_token, "ctx-disk");
    expect_str("empty: user", merged.to_user_id, "wxid-disk");
    expect_ll("empty: token_at", merged.context_token_at, 2000);
    expect_str("empty: cursor", merged.get_updates_buf, "buf-disk");
}

static void check_context_timestamp(void)
{
    WxConf disk;
    WxConf merged;
    WxConfPollUpdate update;

    base_disk(&disk);
    memset(&update, 0, sizeof(update));
    update.has_context = 1;
    update.to_user_id = "wxid-old";
    update.context_token = "ctx-old";
    update.context_token_at = 1000;
    wx_conf_merge_poll(&merged, &disk, "buf-disk", &update);
    expect_str("older ctx: context", merged.context_token, "ctx-disk");
    expect_str("older ctx: user", merged.to_user_id, "wxid-disk");
    expect_ll("older ctx: token_at", merged.context_token_at, 2000);

    update.to_user_id = "wxid-equal";
    update.context_token = "ctx-equal";
    update.context_token_at = 2000;
    wx_conf_merge_poll(&merged, &disk, "buf-disk", &update);
    expect_str("equal ctx: context", merged.context_token, "ctx-equal");
    expect_str("equal ctx: user", merged.to_user_id, "wxid-equal");
    expect_ll("equal ctx: token_at", merged.context_token_at, 2000);

    update.to_user_id = "wxid-new";
    update.context_token = "ctx-new";
    update.context_token_at = 2500;
    wx_conf_merge_poll(&merged, &disk, "buf-disk", &update);
    expect_str("newer ctx: context", merged.context_token, "ctx-new");
    expect_str("newer ctx: user", merged.to_user_id, "wxid-new");
    expect_ll("newer ctx: token_at", merged.context_token_at, 2500);
    expect_str("newer ctx: bot_token", merged.bot_token, "token-disk");
    expect_str("newer ctx: base_url", merged.base_url,
               "https://disk.example/");
    expect_str("newer ctx: channel", merged.channel_version, "2.4.10");
}

static void check_cursor_cas(void)
{
    WxConf disk;
    WxConf merged;
    WxConfPollUpdate update;

    base_disk(&disk);
    memset(&update, 0, sizeof(update));
    update.has_buf = 1;
    update.get_updates_buf = "buf-from-stale-request";
    wx_conf_merge_poll(&merged, &disk, "buf-sent", &update);
    expect_str("cas mismatch: cursor", merged.get_updates_buf, "buf-disk");

    wx_conf_merge_poll(&merged, &disk, "buf-disk", &update);
    expect_str("cas match: cursor", merged.get_updates_buf,
               "buf-from-stale-request");

    update.has_buf = 0;
    update.get_updates_buf = "buf-should-not-apply";
    wx_conf_merge_poll(&merged, &disk, "buf-disk", &update);
    expect_str("no buf in response: cursor", merged.get_updates_buf,
               "buf-disk");
}

static void check_in_place_merge(void)
{
    WxConf disk;
    WxConfPollUpdate update;

    base_disk(&disk);
    memset(&update, 0, sizeof(update));
    update.has_buf = 1;
    update.get_updates_buf = "buf-in-place";
    wx_conf_merge_poll(&disk, &disk, "buf-disk", &update);
    expect_str("in-place: cursor", disk.get_updates_buf, "buf-in-place");
    expect_str("in-place: context", disk.context_token, "ctx-disk");
}

int main(void)
{
    check_empty_update();
    check_context_timestamp();
    check_cursor_cas();
    check_in_place_merge();
    if (failures != 0) {
        return 1;
    }
    printf("conf_merge_check ok\n");
    return 0;
}
