/*
 * login.c —— 扫码登录流程。
 *
 * 步骤：GET 取二维码 → 终端展示（可选导出 PNG）→ 每 2 秒轮询扫码状态
 * → 拿到 bot_token 与 baseurl 后写回配置。
 * 只使用 iLink 的 GET 接口，因此请求头里不带 token。
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "ilink.h"
#include "qr.h"
#include "third_party/yyjson/yyjson.h"
#include "util.h"

#define DEFAULT_BASE "https://ilinkai.weixin.qq.com/"

/* 从 JSON 对象取字符串字段，不存在或类型不符返回 NULL */
static const char *jstr(yyjson_val *obj, const char *key)
{
    yyjson_val *v = yyjson_obj_get(obj, key);
    return (v != NULL && yyjson_is_str(v)) ? yyjson_get_str(v) : NULL;
}

/* 从响应里取出 qrcode 与 qrcode_img_content，缺失返回 -1 */
static int parse_qrcode(yyjson_doc *doc, char *qrcode, size_t qcap, char *img,
                        size_t icap)
{
    yyjson_val *root = yyjson_doc_get_root(doc);

    if (jstr(root, "qrcode") != NULL) {
        snprintf(qrcode, qcap, "%s", jstr(root, "qrcode"));
    }
    if (jstr(root, "qrcode_img_content") != NULL) {
        snprintf(img, icap, "%s", jstr(root, "qrcode_img_content"));
    }
    return (qrcode[0] != '\0' && img[0] != '\0') ? 0 : -1;
}

/* 展示二维码与备用链接 */
static void show_qrcode(const char *img, const char *png_path)
{
    printf("请用微信扫描二维码，并在手机上确认登录：\n\n");
    if (wx_qr_render(img, stdout) != 0) {
        fprintf(stderr, "（终端二维码渲染失败，请使用下方链接）\n");
    }
    printf("\n二维码链接（也可复制到手机打开）：\n%s\n", img);
    if (png_path != NULL && png_path[0] != '\0') {
        if (wx_qr_write_png(img, png_path) == 0) {
            printf("二维码已保存到 %s\n", png_path);
        } else {
            fprintf(stderr, "提示：PNG 导出不可用（仅 macOS 支持），已跳过\n");
        }
    }
}

/* 轮询一次扫码状态，结果写入 token/newbase/status */
static void poll_status(const WxConf *c, const char *base, const char *key_enc,
                        char *token, size_t tcap, char *newbase, size_t bcap,
                        char *status, size_t scap, int first)
{
    char endpoint[1200];
    char err[512];
    yyjson_doc *doc = NULL;
    yyjson_val *root;

    if (!first) {
        sleep(2);
    }
    snprintf(endpoint, sizeof(endpoint), "ilink/bot/get_qrcode_status?qrcode=%s",
             key_enc);
    if (wx_ilink_get_json(c, base, endpoint, 40000, &doc, err,
                          sizeof(err)) != 0) {
        return; /* 网关抖动按“等待”处理 */
    }
    root = yyjson_doc_get_root(doc);
    if (jstr(root, "status") != NULL) {
        snprintf(status, scap, "%s", jstr(root, "status"));
    }
    if (jstr(root, "bot_token") != NULL) {
        snprintf(token, tcap, "%s", jstr(root, "bot_token"));
    }
    if (jstr(root, "baseurl") != NULL) {
        snprintf(newbase, bcap, "%s", jstr(root, "baseurl"));
    }
    yyjson_doc_free(doc);
}

int wx_ilink_login(WxConf *c, const char *png_path)
{
    const char *env = getenv("WXPUSH_ILINK_BASE");
    char base[WX_BASE_URL_MAX];
    char qrcode[512] = "";
    char img[2048] = "";
    char key_enc[1024];
    char err[512];
    yyjson_doc *doc = NULL;
    int i;

    snprintf(base, sizeof(base), "%s",
             (env != NULL && env[0] != '\0') ? env : DEFAULT_BASE);
    printf("正在获取登录二维码…\n");
    if (wx_ilink_get_json(c, base, "ilink/bot/get_bot_qrcode?bot_type=3",
                          20000, &doc, err, sizeof(err)) != 0) {
        fprintf(stderr, "错误：获取二维码失败：%s\n", err);
        return WX_ILINK_ERR;
    }
    if (parse_qrcode(doc, qrcode, sizeof(qrcode), img, sizeof(img)) != 0) {
        yyjson_doc_free(doc);
        fprintf(stderr, "错误：二维码响应缺少 qrcode / qrcode_img_content\n");
        return WX_ILINK_ERR;
    }
    yyjson_doc_free(doc);

    show_qrcode(img, png_path);
    wx_url_encode(key_enc, sizeof(key_enc), qrcode);

    for (i = 0; i < 150; i++) {
        char status[64] = "";
        char token[WX_TOKEN_MAX] = "";
        char newbase[WX_BASE_URL_MAX] = "";

        poll_status(c, base, key_enc, token, sizeof(token), newbase,
                    sizeof(newbase), status, sizeof(status), i == 0);

        if (token[0] != '\0' || strcmp(status, "confirmed") == 0 ||
            strcmp(status, "binded_redirect") == 0) {
            if (token[0] == '\0') {
                fprintf(stderr, "错误：登录状态已确认但未返回 bot_token\n");
                return WX_ILINK_ERR;
            }
            snprintf(c->bot_token, sizeof(c->bot_token), "%s", token);
            snprintf(c->base_url, sizeof(c->base_url), "%s",
                     newbase[0] != '\0' ? newbase : base);
            if (c->channel_version[0] == '\0') {
                snprintf(c->channel_version, sizeof(c->channel_version), "%s",
                         WXPUSH_CHANNEL_VERSION);
            }
            {
                WxConf latest;
                int lock_rc;
                int lock_fd = -1;
                int saved = 0;

                lock_rc = wx_conf_lock(c->path, 60000, &lock_fd);
                if (lock_rc != 0) {
                    if (lock_rc == 1) {
                        fprintf(stderr, "错误：等待配置锁超时，登录凭据未保存\n");
                    } else {
                        fprintf(stderr, "错误：无法锁定配置：%s\n",
                                strerror(errno));
                    }
                    return WX_ILINK_ERR;
                }
                if (wx_conf_load(&latest) == 0) {
                    if (strcmp(latest.bot_token, c->bot_token) != 0) {
                        latest.to_user_id[0] = '\0';
                        latest.context_token[0] = '\0';
                        latest.context_token_at = 0;
                        latest.get_updates_buf[0] = '\0';
                    }
                    snprintf(latest.bot_token, sizeof(latest.bot_token), "%s",
                             c->bot_token);
                    snprintf(latest.base_url, sizeof(latest.base_url), "%s",
                             c->base_url);
                    if (wx_conf_save(&latest) == 0) {
                        *c = latest;
                        saved = 1;
                    }
                }
                wx_conf_unlock(&lock_fd);
                if (!saved) {
                    fprintf(stderr, "错误：登录成功但保存配置失败\n");
                    return WX_ILINK_ERR;
                }
            }
            printf("\n登录成功，凭据已保存到 %s\n", c->path);
            return WX_ILINK_OK;
        }
        if (strcmp(status, "expired") == 0) {
            fprintf(stderr, "二维码已过期，请重新运行 wxpush login\n");
            return WX_ILINK_ERR;
        }
        if (strcmp(status, "scaned") == 0) {
            printf("已扫码，请在手机上确认…\n");
            fflush(stdout);
        }
    }
    fprintf(stderr, "等待扫码超时，请重新运行 wxpush login\n");
    return WX_ILINK_ERR;
}
