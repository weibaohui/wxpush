/*
 * conf.c —— 简单的 key=value 配置读写。
 * 配置文件固定放在 ~/.config/wxpush/conf.ini（可被 WXPUSH_CONF_DIR 覆盖），
 * 里面保存 bot_token 等凭据，因此强制 0600。
 */
#define _POSIX_C_SOURCE 200809L

#include "conf.h"

#include <errno.h>
#include <fcntl.h>
#include <pwd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#include "util.h"

/* 配置里的默认值；登录成功后会写入真实值 */
static const char *DEFAULT_BASE = "https://ilinkai.weixin.qq.com/";
static const char *DEFAULT_CDN_BASE = "https://novac2c.cdn.weixin.qq.com/c2c";
#define DEFAULT_CHANNEL_VERSION "2.4.10"

/* 把字符串安全拷入定长字段 */
static void set_field(char *dst, size_t cap, const char *src)
{
    size_t n = strlen(src);

    if (n >= cap) {
        n = cap - 1;
    }
    memcpy(dst, src, n);
    dst[n] = '\0';
}

/* 逐级创建目录，已存在视为成功 */
int wx_conf_mkdir_p(const char *path)
{
    char tmp[WX_PATH_MAX_];
    size_t len;
    size_t i;

    if (path == NULL || path[0] == '\0') {
        return -1;
    }
    len = strlen(path);
    if (len >= sizeof(tmp)) {
        return -1;
    }
    memcpy(tmp, path, len + 1);
    if (tmp[len - 1] == '/') {
        tmp[len - 1] = '\0';
    }

    for (i = 1; tmp[i] != '\0'; i++) {
        if (tmp[i] == '/') {
            tmp[i] = '\0';
            if (mkdir(tmp, 0700) != 0 && errno != EEXIST) {
                return -1;
            }
            tmp[i] = '/';
        }
    }
    if (mkdir(tmp, 0700) != 0 && errno != EEXIST) {
        return -1;
    }
    return 0;
}

static void lock_sleep_ms(long ms)
{
    struct timespec ts;

    if (ms <= 0) {
        return;
    }
    ts.tv_sec = (time_t)(ms / 1000);
    ts.tv_nsec = (long)((ms % 1000) * 1000000L);
    nanosleep(&ts, NULL);
}

int wx_conf_lock(const char *conf_path, long timeout_ms, int *lock_fd)
{
    char dir[WX_PATH_MAX_];
    char path[WX_PATH_MAX_ + 8];
    char *slash;
    struct flock lock;
    long long deadline = 0;
    int fd;
    int saved_errno;

    if (conf_path == NULL || conf_path[0] == '\0' || lock_fd == NULL) {
        errno = EINVAL;
        return -1;
    }
    *lock_fd = -1;
    if (snprintf(path, sizeof(path), "%s.lock", conf_path) >=
        (int)sizeof(path)) {
        errno = ENAMETOOLONG;
        return -1;
    }
    if (snprintf(dir, sizeof(dir), "%s", conf_path) >= (int)sizeof(dir)) {
        errno = ENAMETOOLONG;
        return -1;
    }
    slash = strrchr(dir, '/');
    if (slash != NULL) {
        *slash = '\0';
        if (wx_conf_mkdir_p(dir) != 0) {
            return -1;
        }
    }
    fd = open(path, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (fd < 0) {
        return -1;
    }
    memset(&lock, 0, sizeof(lock));
    lock.l_type = F_WRLCK;
    lock.l_whence = SEEK_SET;
    if (timeout_ms >= 0) {
        deadline = wx_now_ms() + timeout_ms;
    }
    for (;;) {
        if (fcntl(fd, F_SETLK, &lock) == 0) {
            *lock_fd = fd;
            return 0;
        }
        saved_errno = errno;
        if (saved_errno != EACCES && saved_errno != EAGAIN &&
            saved_errno != EINTR) {
            close(fd);
            errno = saved_errno;
            return -1;
        }
        if (timeout_ms >= 0) {
            long long now = wx_now_ms();
            long wait_ms;

            if (now >= deadline) {
                close(fd);
                errno = ETIMEDOUT;
                return 1;
            }
            wait_ms = (long)(deadline - now);
            lock_sleep_ms(wait_ms > 20 ? 20 : wait_ms);
        } else {
            lock_sleep_ms(20);
        }
    }
}

void wx_conf_unlock(int *lock_fd)
{
    if (lock_fd != NULL && *lock_fd >= 0) {
        struct flock lock;

        memset(&lock, 0, sizeof(lock));
        lock.l_type = F_UNLCK;
        lock.l_whence = SEEK_SET;
        fcntl(*lock_fd, F_SETLK, &lock);
        close(*lock_fd);
        *lock_fd = -1;
    }
}

int wx_conf_dir(char *out, size_t cap)
{
    const char *env = getenv("WXPUSH_CONF_DIR");
    const char *home;

    if (env != NULL && env[0] != '\0') {
        if (strlen(env) >= cap) {
            return -1;
        }
        set_field(out, cap, env);
        return 0;
    }

    home = getenv("HOME");
    if (home == NULL || home[0] == '\0') {
        struct passwd *pw = getpwuid(getuid());
        if (pw != NULL) {
            home = pw->pw_dir;
        }
    }
    if (home == NULL || home[0] == '\0') {
        return -1;
    }
    if (strlen(home) + sizeof("/.config/wxpush") >= cap) {
        return -1;
    }
    snprintf(out, cap, "%s/.config/wxpush", home);
    return 0;
}

/* 按 key 匹配并写入对应字段 */
static void apply_kv(WxConf *c, const char *key, const char *val)
{
    if (strcmp(key, "ilink.base_url") == 0) {
        set_field(c->base_url, sizeof(c->base_url), val);
    } else if (strcmp(key, "ilink.cdn_base_url") == 0) {
        set_field(c->cdn_base_url, sizeof(c->cdn_base_url), val);
    } else if (strcmp(key, "ilink.bot_token") == 0) {
        set_field(c->bot_token, sizeof(c->bot_token), val);
    } else if (strcmp(key, "ilink.to_user_id") == 0) {
        set_field(c->to_user_id, sizeof(c->to_user_id), val);
    } else if (strcmp(key, "ilink.context_token") == 0) {
        set_field(c->context_token, sizeof(c->context_token), val);
    } else if (strcmp(key, "ilink.context_token_at") == 0) {
        c->context_token_at = atoll(val);
    } else if (strcmp(key, "ilink.channel_version") == 0) {
        set_field(c->channel_version, sizeof(c->channel_version), val);
    } else if (strcmp(key, "ilink.get_updates_buf") == 0) {
        set_field(c->get_updates_buf, sizeof(c->get_updates_buf), val);
    }
}

int wx_conf_load(WxConf *c)
{
    char dir[WX_PATH_MAX_];
    FILE *fp;
    char line[WX_BUF_MAX + WX_CTX_MAX];

    if (c == NULL) {
        return -1;
    }
    memset(c, 0, sizeof(*c));
    set_field(c->base_url, sizeof(c->base_url), DEFAULT_BASE);
    set_field(c->cdn_base_url, sizeof(c->cdn_base_url), DEFAULT_CDN_BASE);
    set_field(c->channel_version, sizeof(c->channel_version),
              DEFAULT_CHANNEL_VERSION);
    c->context_token_at = 0;

    if (wx_conf_dir(dir, sizeof(dir)) != 0) {
        return -1;
    }
    snprintf(c->path, sizeof(c->path), "%s/conf.ini", dir);
    wx_conf_check_perms(c->path);

    fp = fopen(c->path, "r");
    if (fp == NULL) {
        int saved_errno = errno;

        if (errno == ENOENT) {
            return 0; /* 尚未登录，使用默认值 */
        }
        fprintf(stderr, "错误：无法读取配置 %s：%s\n", c->path,
                strerror(saved_errno));
        errno = saved_errno;
        return -1;
    }
    while (fgets(line, sizeof(line), fp) != NULL) {
        char *eq;
        wx_rtrim(line);
        if (line[0] == '\0' || line[0] == '#' || line[0] == ';') {
            continue;
        }
        eq = strchr(line, '=');
        if (eq == NULL) {
            continue;
        }
        *eq = '\0';
        apply_kv(c, line, eq + 1);
    }
    fclose(fp);

    /* 环境变量优先级最高，方便测试与临时切换网关 */
    {
        const char *env = getenv("WXPUSH_ILINK_BASE");
        if (env != NULL && env[0] != '\0') {
            set_field(c->base_url, sizeof(c->base_url), env);
        }
        env = getenv("WXPUSH_CDN_BASE");
        if (env != NULL && env[0] != '\0') {
            set_field(c->cdn_base_url, sizeof(c->cdn_base_url), env);
        }
    }
    return 0;
}

void wx_conf_merge_poll(WxConf *merged, const WxConf *disk,
                        const char *sent_buf,
                        const WxConfPollUpdate *update)
{
    WxConf out;

    if (merged == NULL || disk == NULL) {
        return;
    }
    out = *disk;
    if (update != NULL) {
        if (update->has_context && update->to_user_id != NULL &&
            update->context_token != NULL &&
            update->context_token_at >= disk->context_token_at) {
            set_field(out.to_user_id, sizeof(out.to_user_id),
                      update->to_user_id);
            set_field(out.context_token, sizeof(out.context_token),
                      update->context_token);
            out.context_token_at = update->context_token_at;
        }
        if (update->has_buf && update->get_updates_buf != NULL &&
            sent_buf != NULL &&
            strcmp(disk->get_updates_buf, sent_buf) == 0) {
            set_field(out.get_updates_buf, sizeof(out.get_updates_buf),
                      update->get_updates_buf);
        }
    }
    *merged = out;
}

void wx_conf_check_perms(const char *path)
{
    struct stat st;

    if (path == NULL || stat(path, &st) != 0) {
        return;
    }
    if ((st.st_mode & 0777) != 0600) {
        fprintf(stderr,
                "警告：%s 权限为 0%o，包含凭据，已自动改为 0600\n",
                path, (unsigned int)(st.st_mode & 0777));
        if (chmod(path, 0600) != 0) {
            fprintf(stderr, "警告：修改权限失败：%s\n", strerror(errno));
        }
    }
}

int wx_conf_save(const WxConf *c)
{
    char dir[WX_PATH_MAX_];
    char tmp[WX_PATH_MAX_ + 8];
    FILE *fp;

    if (c == NULL || wx_conf_dir(dir, sizeof(dir)) != 0) {
        return -1;
    }
    if (wx_conf_mkdir_p(dir) != 0) {
        fprintf(stderr, "错误：无法创建配置目录 %s：%s\n", dir,
                strerror(errno));
        return -1;
    }
    snprintf(tmp, sizeof(tmp), "%s.tmp", c->path);

    fp = fopen(tmp, "w");
    if (fp == NULL) {
        fprintf(stderr, "错误：无法写入配置 %s：%s\n", tmp, strerror(errno));
        return -1;
    }
    if (fchmod(fileno(fp), 0600) != 0) {
        /* 继续写，至少数据不丢；权限问题在下方检查 */
    }
    fprintf(fp, "ilink.base_url=%s\n", c->base_url);
    fprintf(fp, "ilink.cdn_base_url=%s\n", c->cdn_base_url);
    fprintf(fp, "ilink.bot_token=%s\n", c->bot_token);
    fprintf(fp, "ilink.to_user_id=%s\n", c->to_user_id);
    fprintf(fp, "ilink.context_token=%s\n", c->context_token);
    fprintf(fp, "ilink.context_token_at=%lld\n", c->context_token_at);
    fprintf(fp, "ilink.channel_version=%s\n", c->channel_version);
    fprintf(fp, "ilink.get_updates_buf=%s\n", c->get_updates_buf);
    if (fclose(fp) != 0) {
        return -1;
    }
    if (rename(tmp, c->path) != 0) {
        fprintf(stderr, "错误：无法更新配置 %s：%s\n", c->path,
                strerror(errno));
        unlink(tmp);
        return -1;
    }
    if (chmod(c->path, 0600) != 0) {
        fprintf(stderr, "警告：无法设置配置权限：%s\n", strerror(errno));
    }
    return 0;
}
