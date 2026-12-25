/*
 * cli.c —— 通用命令/子命令注册与分发。
 * 统一处理 -h/--help、usage 与错误提示；帮助内容由命令表自动生成，
 * 新注册的命令和嵌套子命令无需各自实现帮助逻辑。
 */
#include "cli.h"

#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

#define PATH_CAP 256

static int is_help_arg(const char *arg)
{
    return strcmp(arg, "-h") == 0 || strcmp(arg, "--help") == 0;
}

/* 在选项展示规格中查找 arg，例如 "-t, --title <标题>" 匹配 "-t" 与 "--title" */
static int option_spec_matches(const char *spec, const char *arg)
{
    const char *p = spec;

    if (spec == NULL || arg == NULL) {
        return 0;
    }
    while (*p != '\0' && *p != '<') {
        const char *start;
        size_t len;

        while (*p == ' ' || *p == ',') {
            p += 1;
        }
        if (*p == '\0' || *p == '<') {
            break;
        }
        start = p;
        while (*p != '\0' && *p != ',' && *p != ' ' && *p != '<') {
            p += 1;
        }
        len = (size_t)(p - start);
        if (strlen(arg) == len && strncmp(arg, start, len) == 0) {
            return 1;
        }
    }
    return 0;
}

/* 规格中的 <...> 占位符表示选项需要取值 */
static int option_takes_value(const char *spec)
{
    return spec != NULL && strchr(spec, '<') != NULL;
}

/*
 * 在 `--` 之前出现 -h/--help 即请求帮助；`--` 之后全部视为业务参数。
 * 选项绑定的值（如 `-t --help` 中的 --help）属于选项参数，不视为帮助请求。
 */
static int args_request_help(const WxCliCommand *cmd, int argc, char **argv)
{
    int i;

    for (i = 0; i < argc; i++) {
        size_t k;

        if (strcmp(argv[i], "--") == 0) {
            return 0;
        }
        if (is_help_arg(argv[i])) {
            return 1;
        }
        if (cmd == NULL || cmd->options == NULL || argv[i][0] != '-') {
            continue;
        }
        for (k = 0; k < cmd->option_count; k++) {
            if (option_spec_matches(cmd->options[k].spec, argv[i])) {
                if (option_takes_value(cmd->options[k].spec) &&
                    i + 1 < argc) {
                    i += 1;
                }
                break;
            }
        }
    }
    return 0;
}

static void append_path(char *path, size_t cap, const char *name)
{
    size_t len = strlen(path);

    if (len + 1 < cap) {
        snprintf(path + len, cap - len, " %s", name);
    }
}

/* 估算终端显示宽度：ASCII 记 1，其他 UTF-8 字符按 2 列计 */
static size_t text_width(const char *s)
{
    const unsigned char *p = (const unsigned char *)s;
    size_t width = 0;

    while (*p != '\0') {
        if (*p < 0x80) {
            width += 1;
            p += 1;
        } else {
            width += 2;
            p += 1;
            while ((*p & 0xC0) == 0x80) {
                p += 1;
            }
        }
    }
    return width;
}

static void print_option(FILE *out, const char *spec, const char *desc,
                         size_t width)
{
    size_t w = text_width(spec);

    fprintf(out, "  %s", spec);
    while (w < width + 2) {
        fputc(' ', out);
        w += 1;
    }
    fprintf(out, "%s\n", desc != NULL ? desc : "");
}

const WxCliCommand *wx_cli_find_subcommand(const WxCliCommand *cmd,
                                           const char *name)
{
    size_t i;

    if (cmd == NULL || name == NULL) {
        return NULL;
    }
    for (i = 0; i < cmd->subcommand_count; i++) {
        if (strcmp(cmd->subcommands[i].name, name) == 0) {
            return &cmd->subcommands[i];
        }
    }
    return NULL;
}

void wx_cli_print_usage(FILE *out, const WxCliCommand *cmd, const char *path)
{
    if (cmd != NULL && cmd->usage != NULL && cmd->usage[0] != '\0') {
        fprintf(out, "用法：%s %s\n", path, cmd->usage);
    } else {
        fprintf(out, "用法：%s\n", path);
    }
}

int wx_cli_usage_error(const WxCliCommand *cmd, const char *path,
                       const char *fmt, ...)
{
    va_list ap;

    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
    wx_cli_print_usage(stderr, cmd, path);
    fprintf(stderr, "运行 %s --help 查看完整帮助\n", path);
    return 1;
}

void wx_cli_print_help(FILE *out, const WxCliCommand *cmd, const char *path)
{
    size_t i;
    size_t name_width = 0;
    size_t option_width = text_width("-h, --help");

    fprintf(out, "%s —— %s\n\n", path,
            cmd->summary != NULL ? cmd->summary : "");

    fprintf(out, "用法：\n");
    if (cmd->usage != NULL && cmd->usage[0] != '\0') {
        fprintf(out, "  %s %s\n", path, cmd->usage);
    } else {
        fprintf(out, "  %s\n", path);
    }
    fprintf(out, "  %s -h | --help\n", path);

    fprintf(out, "\n可用子命令：\n");
    if (cmd->subcommand_count > 0) {
        for (i = 0; i < cmd->subcommand_count; i++) {
            size_t w = strlen(cmd->subcommands[i].name);
            if (w > name_width) {
                name_width = w;
            }
        }
        for (i = 0; i < cmd->subcommand_count; i++) {
            fprintf(out, "  %-*s  %s\n", (int)name_width,
                    cmd->subcommands[i].name,
                    cmd->subcommands[i].summary != NULL
                        ? cmd->subcommands[i].summary
                        : "");
        }
    } else {
        fprintf(out, "  （无）\n");
    }

    fprintf(out, "\n选项：\n");
    for (i = 0; i < cmd->option_count; i++) {
        size_t w = text_width(cmd->options[i].spec);
        if (w > option_width) {
            option_width = w;
        }
    }
    for (i = 0; i < cmd->option_count; i++) {
        print_option(out, cmd->options[i].spec, cmd->options[i].desc,
                     option_width);
    }
    print_option(out, "-h, --help", "显示帮助（退出码 0）", option_width);

    if (cmd->example_count > 0) {
        fprintf(out, "\n示例：\n");
        for (i = 0; i < cmd->example_count; i++) {
            fprintf(out, "  %s\n", cmd->examples[i]);
        }
    }
}

static int missing_subcommand(const WxCliCommand *cmd, const WxCliCommand *root,
                              const char *path)
{
    if (cmd == root) {
        return wx_cli_usage_error(cmd, path,
                                  "缺少子命令：请指定要执行的命令");
    }
    return wx_cli_usage_error(cmd, path, "缺少子命令：请指定 %s 的子命令",
                              path);
}

int wx_cli_run(const WxCliCommand *root, int argc, char **argv)
{
    const WxCliCommand *cur = root;
    char path[PATH_CAP];
    int i = 0;

    if (root == NULL) {
        return 1;
    }
    snprintf(path, sizeof(path), "%s", root->name);

    while (cur != NULL) {
        if (i >= argc) {
            if (cur->handler != NULL) {
                return cur->handler(cur, path, argc - i, argv + i);
            }
            return missing_subcommand(cur, root, path);
        }
        if (is_help_arg(argv[i])) {
            wx_cli_print_help(stdout, cur, path);
            return 0;
        }
        if (cur->subcommand_count > 0) {
            const WxCliCommand *child =
                wx_cli_find_subcommand(cur, argv[i]);

            if (child != NULL) {
                cur = child;
                append_path(path, sizeof(path), child->name);
                i += 1;
                continue;
            }
            if (cur->handler == NULL) {
                if (argv[i][0] == '-' && argv[i][1] != '\0') {
                    return wx_cli_usage_error(cur, path, "未知参数：%s",
                                              argv[i]);
                }
                if (cur == root) {
                    return wx_cli_usage_error(cur, path, "未知命令：%s",
                                              argv[i]);
                }
                return wx_cli_usage_error(cur, path, "未知子命令：%s",
                                          argv[i]);
            }
        }
        if (args_request_help(cur, argc - i, argv + i)) {
            wx_cli_print_help(stdout, cur, path);
            return 0;
        }
        if (cur->handler == NULL) {
            return missing_subcommand(cur, root, path);
        }
        return cur->handler(cur, path, argc - i, argv + i);
    }
    return 1;
}

int wx_cli_help_path(const WxCliCommand *root, int argc, char **argv)
{
    const WxCliCommand *cur = root;
    char path[PATH_CAP];
    int i;

    if (root == NULL) {
        return 1;
    }
    snprintf(path, sizeof(path), "%s", root->name);
    for (i = 0; i < argc; i++) {
        const WxCliCommand *child;

        if (is_help_arg(argv[i])) {
            wx_cli_print_help(stdout, cur, path);
            return 0;
        }
        child = wx_cli_find_subcommand(cur, argv[i]);
        if (child == NULL) {
            if (cur == root) {
                return wx_cli_usage_error(root, path, "未知命令：%s",
                                          argv[i]);
            }
            return wx_cli_usage_error(cur, path, "未知子命令：%s", argv[i]);
        }
        cur = child;
        append_path(path, sizeof(path), child->name);
    }
    wx_cli_print_help(stdout, cur, path);
    return 0;
}
