/*
 * main.c —— wxpush 命令行入口：参数解析与命令分发。
 * 具体协议细节在 ilink.c / login.c / send.c 中实现。
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "conf.h"
#include "ilink.h"
#include "media.h"
#include "qr.h"
#include "send.h"
#include "util.h"

#define EXIT_ERR 1

static void usage(FILE *out)
{
    fprintf(out,
            "wxpush —— 把提醒文字和媒体推送到个人微信（iLink / ClawBot）\n\n"
            "用法：\n"
            "  wxpush login [--png <path>]   扫码登录，保存 bot_token\n"
            "  wxpush bind [--wait <秒>]     等待你给 ClawBot 发消息，抓取会话凭据；\n"
            "                                --wait 为总等待窗口，默认 60 秒\n"
            "  wxpush send [选项] [内容]     发送提醒；内容可来自参数或 stdin\n"
            "  wxpush send -t \"标题\" \"内容\" 带一行标题发送\n"
            "  wxpush send --image <path>    发送图片（jpg/jpeg/png/gif/webp/bmp）\n"
            "  wxpush send --audio <path>    发送音频（作为可播放的音频文件附件）\n"
            "  wxpush send --video <path>    发送视频（建议 H.264/AAC MP4）\n"
            "  wxpush send --voice <path>    发送原生语音气泡（实验性；当前微信\n"
            "                                客户端可能不显示第三方语音气泡）\n"
            "                                --image/--audio/--video/--voice 可同时\n"
            "                                附带 -t 或一段说明文字作为前置消息\n"
            "  wxpush status                 查看登录与配置状态\n"
            "  wxpush daemon [--poll-timeout 35]\n"
            "                                常驻长轮询，持续刷新 context_token；\n"
            "                                --poll-timeout 为客户端长轮询超时秒数\n"
            "  wxpush qr \"文本\"              在终端预览二维码（调试用）\n"
            "  wxpush help                   显示本帮助\n\n"
            "示例：\n"
            "  wxpush login\n"
            "  echo \"该喝水了\" | wxpush send\n"
            "  wxpush send -t \"提醒\" \"18:30 开会\"\n"
            "  wxpush send --image /tmp/screenshot.png\n"
            "  wxpush send -t \"语音简报\" --audio /tmp/brief.mp3\n"
            "  wxpush send --video /tmp/clip.mp4\n");
}

/* 检查登录态，未登录时打印统一提示 */
static int require_login(const WxConf *c)
{
    if (c->bot_token[0] == '\0') {
        fprintf(stderr, "还没登录，请先运行 wxpush login\n");
        return 0;
    }
    return 1;
}

static int cmd_login(int argc, char **argv)
{
    const char *png = NULL;
    WxConf c;
    int i;

    for (i = 0; i < argc; i++) {
        if (strcmp(argv[i], "--png") == 0 && i + 1 < argc) {
            png = argv[++i];
        } else {
            fprintf(stderr, "未知参数：%s\n", argv[i]);
            return EXIT_ERR;
        }
    }
    if (wx_conf_load(&c) != 0) {
        fprintf(stderr, "错误：无法定位配置目录\n");
        return EXIT_ERR;
    }
    return wx_ilink_login(&c, png) == WX_ILINK_OK ? 0 : EXIT_ERR;
}

static int cmd_bind(int argc, char **argv)
{
    long wait_ms = 0; /* 0 表示使用环境变量或默认 60 秒 */
    WxConf c;
    char err[512] = "";
    int got = 0;
    int i;
    int rc;

    for (i = 0; i < argc; i++) {
        if (strcmp(argv[i], "--wait") == 0 && i + 1 < argc) {
            char *end = NULL;
            long sec = strtol(argv[++i], &end, 10);
            if (end == argv[i] || *end != '\0' || sec <= 0 || sec > 86400) {
                fprintf(stderr, "无效的 --wait：%s\n", argv[i]);
                return EXIT_ERR;
            }
            wait_ms = sec * 1000L;
        } else {
            fprintf(stderr, "未知参数：%s\n", argv[i]);
            return EXIT_ERR;
        }
    }
    if (wx_conf_load(&c) != 0 || !require_login(&c)) {
        return EXIT_ERR;
    }
    printf("请在微信里给 ClawBot 发任意一条消息，正在等待（最多 %ld 秒）…\n",
           wait_ms > 0 ? wait_ms / 1000 : 60);
    fflush(stdout);
    rc = wx_ilink_bind(&c, wait_ms, &got, err, sizeof(err));
    if (rc == WX_ILINK_TOKEN_EXPIRED) {
        fprintf(stderr, "bot_token 已失效，请重新运行 wxpush login\n");
        return EXIT_ERR;
    }
    if (rc == WX_ILINK_UNCOMMITTED) {
        fprintf(stderr,
                "已收到消息，但会话状态未能提交到磁盘：%s\n"
                "恢复责任：请稍后重新运行 wxpush bind；若服务端不再重放"
                "这条消息，请在微信里给 ClawBot 再发一条消息后重新绑定。\n",
                err);
        return EXIT_ERR;
    }
    if (rc == WX_ILINK_ERR) {
        fprintf(stderr, "绑定失败：%s\n", err);
        return EXIT_ERR;
    }
    if (rc != WX_ILINK_OK || !got) {
        fprintf(stderr,
                "没有收到消息：请先在微信里给 ClawBot 发一条任意消息\n");
        return EXIT_ERR;
    }
    printf("绑定成功：wxid=%s\n", c.to_user_id);
    return 0;
}

/* 把标题与正文合成最终文本 */
static char *compose_text(const char *title, const char *text)
{
    size_t n;
    char *out;

    if (title == NULL || title[0] == '\0') {
        return strdup(text != NULL ? text : "");
    }
    if (text == NULL || text[0] == '\0') {
        return strdup(title);
    }
    n = strlen(title) + strlen(text) + 2;
    out = malloc(n);
    if (out != NULL) {
        snprintf(out, n, "%s\n%s", title, text);
    }
    return out;
}

static int cmd_send(int argc, char **argv)
{
    const char *title = NULL;
    const char *text = NULL;
    const char *image = NULL;
    const char *audio = NULL;
    const char *video = NULL;
    const char *voice = NULL;
    char *stdin_text = NULL;
    char *composed;
    WxConf c;
    int i;
    int rc;
    int media_count = 0;
    WxMediaKind kind = WX_MEDIA_IMAGE;
    const char *media_path = NULL;

    for (i = 0; i < argc; i++) {
        if (strcmp(argv[i], "-t") == 0 || strcmp(argv[i], "--title") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "参数 %s 缺少标题内容\n", argv[i]);
                return EXIT_ERR;
            }
            title = argv[++i];
        } else if (strcmp(argv[i], "--image") == 0 ||
                   strcmp(argv[i], "--audio") == 0 ||
                   strcmp(argv[i], "--video") == 0 ||
                   strcmp(argv[i], "--voice") == 0) {
            const char *opt = argv[i];

            media_count++;
            if (i + 1 >= argc) {
                fprintf(stderr, "参数 %s 缺少文件路径\n", opt);
                return EXIT_ERR;
            }
            if (strcmp(opt, "--image") == 0) {
                image = argv[++i];
            } else if (strcmp(opt, "--audio") == 0) {
                audio = argv[++i];
            } else if (strcmp(opt, "--video") == 0) {
                video = argv[++i];
            } else {
                voice = argv[++i];
            }
        } else if (strcmp(argv[i], "--") == 0) {
            for (i++; i < argc; i++) {
                if (text == NULL) {
                    text = argv[i];
                } else {
                    fprintf(stderr, "提示：只接受一段内容，多余参数已忽略\n");
                    break;
                }
            }
            break;
        } else if (argv[i][0] == '-' && argv[i][1] == '-') {
            fprintf(stderr, "未知参数：%s\n", argv[i]);
            return EXIT_ERR;
        } else if (text == NULL) {
            text = argv[i];
        } else {
            fprintf(stderr, "提示：只接受一段内容，多余参数已忽略\n");
            break;
        }
    }

    if (media_count > 1) {
        fprintf(stderr,
                "错误：一次只能发送一种媒体（--image/--audio/--video/--voice "
                "只能选一个）\n");
        return EXIT_ERR;
    }

    if (wx_conf_load(&c) != 0) {
        fprintf(stderr, "错误：无法定位配置目录\n");
        return EXIT_ERR;
    }
    if (c.bot_token[0] == '\0') {
        fprintf(stderr, "还没登录，请先运行 wxpush login\n");
        return EXIT_ERR;
    }

    if (image != NULL) {
        kind = WX_MEDIA_IMAGE;
        media_path = image;
    } else if (audio != NULL) {
        kind = WX_MEDIA_AUDIO;
        media_path = audio;
    } else if (video != NULL) {
        kind = WX_MEDIA_VIDEO;
        media_path = video;
    } else if (voice != NULL) {
        kind = WX_MEDIA_VOICE;
        media_path = voice;
    }

    if (media_path != NULL) {
        int want_caption;

        if (text == NULL && !isatty(STDIN_FILENO)) {
            stdin_text = wx_read_stdin();
            if (stdin_text == NULL) {
                fprintf(stderr, "错误：读取标准输入失败\n");
                return EXIT_ERR;
            }
            wx_rtrim(stdin_text);
            if (stdin_text[0] != '\0') {
                text = stdin_text;
            }
        }
        want_caption = (title != NULL && title[0] != '\0') ||
                       (text != NULL && text[0] != '\0');
        if (!want_caption) {
            composed = NULL;
        } else {
            composed = compose_text(title, text);
            if (composed == NULL) {
                free(stdin_text);
                fprintf(stderr, "错误：内存不足\n");
                return EXIT_ERR;
            }
        }
        free(stdin_text);
        rc = wx_send_media(&c, kind, media_path, composed);
        free(composed);
        return rc;
    }

    if (text == NULL) {
        if (isatty(STDIN_FILENO)) {
            fprintf(stderr,
                    "缺少内容：wxpush send \"内容\"、echo ... | wxpush send，"
                    "或使用 --image/--audio/--video <path>\n");
            return EXIT_ERR;
        }
        stdin_text = wx_read_stdin();
        if (stdin_text == NULL) {
            fprintf(stderr, "错误：读取标准输入失败\n");
            return EXIT_ERR;
        }
        wx_rtrim(stdin_text);
        text = stdin_text;
    }
    if (text[0] == '\0') {
        fprintf(stderr, "错误：内容为空\n");
        free(stdin_text);
        return EXIT_ERR;
    }

    composed = compose_text(title, text);
    free(stdin_text);
    if (composed == NULL) {
        fprintf(stderr, "错误：内存不足\n");
        return EXIT_ERR;
    }
    if (wx_send_ensure_context(&c) != 0) {
        free(composed);
        return EXIT_ERR;
    }
    rc = wx_send_text(&c, composed);
    free(composed);
    return rc;
}

static int cmd_status(void)
{
    WxConf c;

    if (wx_conf_load(&c) != 0) {
        fprintf(stderr, "错误：无法定位配置目录\n");
        return EXIT_ERR;
    }
    printf("配置文件：%s\n", c.path);
    printf("登录状态：%s\n", c.bot_token[0] != '\0' ? "已登录" : "未登录");
    printf("接口地址：%s\n", c.base_url);
    printf("协议版本：%s\n", c.channel_version[0] != '\0' ? c.channel_version
                                                         : WXPUSH_CHANNEL_VERSION);
    printf("用户 wxid：%s\n", c.to_user_id[0] != '\0' ? c.to_user_id : "（未绑定）");
    if (c.context_token[0] != '\0') {
        long long age_ms = c.context_token_at > 0
                               ? wx_now_ms() - c.context_token_at
                               : -1;
        long long age = age_ms >= 0 ? age_ms / 1000 : -1;
        if (age < 0) {
            printf("会话凭据：已获取（刷新时间未知）\n");
        } else if (age >= 100) {
            printf("会话凭据：已获取（%lld 秒前刷新，可能已过期）\n", age);
        } else {
            printf("会话凭据：已获取（%lld 秒前刷新）\n", age);
        }
    } else {
        printf("会话凭据：未获取（请先给 ClawBot 发一条消息）\n");
    }
    printf("轮询游标：%s\n", c.get_updates_buf[0] != '\0' ? "已保存" : "空");
    return 0;
}

static int cmd_daemon(int argc, char **argv)
{
    long poll_ms = 0; /* 0 表示使用环境变量或默认 35 秒 */
    WxConf c;
    int i;

    for (i = 0; i < argc; i++) {
        if (strcmp(argv[i], "--poll-timeout") == 0 && i + 1 < argc) {
            char *end = NULL;
            long sec = strtol(argv[++i], &end, 10);
            if (end == argv[i] || *end != '\0' || sec <= 0 || sec > 86400) {
                fprintf(stderr, "无效的 --poll-timeout：%s\n", argv[i]);
                return EXIT_ERR;
            }
            poll_ms = sec * 1000L;
        } else {
            fprintf(stderr, "未知参数：%s\n", argv[i]);
            return EXIT_ERR;
        }
    }
    if (wx_conf_load(&c) != 0 || !require_login(&c)) {
        return EXIT_ERR;
    }
    return wx_ilink_daemon(&c, poll_ms) == WX_ILINK_OK ? 0 : EXIT_ERR;
}

int main(int argc, char **argv)
{
    const char *cmd;

    if (argc < 2) {
        usage(stderr);
        return EXIT_ERR;
    }
    cmd = argv[1];

    if (strcmp(cmd, "help") == 0 || strcmp(cmd, "-h") == 0 ||
        strcmp(cmd, "--help") == 0) {
        usage(stdout);
        return 0;
    }
    if (strcmp(cmd, "login") == 0) {
        return cmd_login(argc - 2, argv + 2);
    }
    if (strcmp(cmd, "bind") == 0) {
        return cmd_bind(argc - 2, argv + 2);
    }
    if (strcmp(cmd, "send") == 0) {
        return cmd_send(argc - 2, argv + 2);
    }
    if (strcmp(cmd, "status") == 0) {
        return cmd_status();
    }
    if (strcmp(cmd, "daemon") == 0) {
        return cmd_daemon(argc - 2, argv + 2);
    }
    if (strcmp(cmd, "qr") == 0) {
        if (argc < 3) {
            fprintf(stderr, "用法：wxpush qr \"文本\"\n");
            return EXIT_ERR;
        }
        return wx_qr_render(argv[2], stdout) == 0 ? 0 : EXIT_ERR;
    }

    fprintf(stderr, "未知命令：%s\n\n", cmd);
    usage(stderr);
    return EXIT_ERR;
}
