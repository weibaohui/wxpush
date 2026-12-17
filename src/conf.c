/*
 * conf.c —— 简单的 key=value 配置读写。
 * 配置文件固定放在 ~/.config/wxpush/conf.ini（可被 WXPUSH_CONF_DIR 覆盖），
 * 里面保存 bot_token 等凭据，因此强制 0600。
 */
#include "conf.h"

#include <errno.h>
#include <pwd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include "util.h"

/* 配置里的默认值；登录成功后会写入真实值 */
static const char *DEFAULT_BASE = "https://ilinkai.weixin.qq.com/";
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
        return 0; /* 尚未登录，使用默认值 */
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
    }
    return 0;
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
