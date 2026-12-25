#ifndef WXPUSH_CONF_H
#define WXPUSH_CONF_H

#include <stddef.h>

/* 各字段长度上限，按协议里实际长度留足冗余 */
#define WX_BASE_URL_MAX 512
#define WX_TOKEN_MAX 2048
#define WX_WXID_MAX 256
#define WX_CTX_MAX 4096
#define WX_BUF_MAX 8192
#define WX_VER_MAX 64
#define WX_PATH_MAX_ 2048

/* 运行时配置，对应 ~/.config/wxpush/conf.ini */
typedef struct {
    char base_url[WX_BASE_URL_MAX];
    char cdn_base_url[WX_BASE_URL_MAX];
    char bot_token[WX_TOKEN_MAX];
    char to_user_id[WX_WXID_MAX];
    char context_token[WX_CTX_MAX];
    long long context_token_at; /* 最近一次刷新 context_token 的毫秒时间戳 */
    char channel_version[WX_VER_MAX];
    char get_updates_buf[WX_BUF_MAX];
    char path[WX_PATH_MAX_]; /* 配置文件完整路径 */
} WxConf;

/* 一次 getupdates 响应带来的增量更新（字符串指针仅在合并调用期间有效） */
typedef struct {
    int has_context; /* 1 表示响应带来了新的用户消息凭据 */
    const char *to_user_id;
    const char *context_token;
    long long context_token_at;
    int has_buf; /* 1 表示响应带有 get_updates_buf */
    const char *get_updates_buf;
} WxConfPollUpdate;

/*
 * 解析配置目录：优先环境变量 WXPUSH_CONF_DIR，否则 ~/.config/wxpush。
 * out 需至少 WX_PATH_MAX_ 字节；返回 0 成功。
 */
int wx_conf_dir(char *out, size_t cap);

/* 载入配置；文件不存在时填入默认值并返回 0，解析异常返回 -1 */
int wx_conf_load(WxConf *c);

/* 以 0600 权限原子写回配置；返回 0 成功 */
int wx_conf_save(const WxConf *c);

/*
 * 把一次 getupdates 响应合并进磁盘最新配置（而不是整体覆盖）：
 *   - base_url / bot_token 等非会话字段保留 disk 最新值；
 *   - context_token / context_token_at / to_user_id 仅在 has_context 且
 *     响应时间戳 >= disk->context_token_at 时采用；
 *   - get_updates_buf 仅在 disk 当前游标仍等于本次请求发出的 sent_buf
 *     时推进到响应游标（CAS），否则保留 disk 游标以免回退或覆盖更新游标。
 * merged 可与 disk 指向同一对象。
 */
void wx_conf_merge_poll(WxConf *merged, const WxConf *disk,
                        const char *sent_buf,
                        const WxConfPollUpdate *update);

/*
 * 获取配置文件旁的独占锁，协调 login 与 getupdates 的读取/提交。
 * timeout_ms < 0 表示不设截止时间；否则等待不超过该值。
 * 返回 0 取得锁，1 等待超时，-1 其它错误。
 */
int wx_conf_lock(const char *conf_path, long timeout_ms, int *lock_fd);

/* 释放 wx_conf_lock 取得的锁并关闭 fd */
void wx_conf_unlock(int *lock_fd);

/* 确保目录存在（递归创建），返回 0 成功 */
int wx_conf_mkdir_p(const char *path);

/* 若配置文件存在且权限不是 0600，打印警告并 chmod */
void wx_conf_check_perms(const char *path);

#endif /* WXPUSH_CONF_H */
