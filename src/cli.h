#ifndef WXPUSH_CLI_H
#define WXPUSH_CLI_H

#include <stddef.h>
#include <stdio.h>

typedef struct WxCliCommand WxCliCommand;

typedef struct {
    /*
     * 展示用规格，如 "-t, --title <标题>" 或 "--image <path>"。
     * 带 <...> 占位符表示该选项需要一个参数值，帮助扫描会跳过其值。
     */
    const char *spec;
    const char *desc;
} WxCliOption;

/*
 * 命令处理函数。cmd 是当前命令的元数据，path 是完整命令路径
 * （如 "wxpush send"），argc/argv 是当前命令后的参数。
 */
typedef int (*WxCliHandler)(const WxCliCommand *cmd, const char *path,
                            int argc, char **argv);

struct WxCliCommand {
    const char *name;
    const char *summary;
    const char *usage; /* 可选，不含命令路径，如 "[选项] [内容]" */
    const WxCliOption *options;
    size_t option_count;
    const char *const *examples;
    size_t example_count;
    const WxCliCommand *subcommands;
    size_t subcommand_count;
    WxCliHandler handler; /* NULL 表示仅用于分组，必须继续指定子命令 */
};

/*
 * 统一分发入口：递归解析命令路径，在任意层级统一处理 -h/--help；
 * 缺少或未知子命令时输出带 usage 的错误并返回非 0。
 */
int wx_cli_run(const WxCliCommand *root, int argc, char **argv);

/* 查找直接子命令，未找到返回 NULL */
const WxCliCommand *wx_cli_find_subcommand(const WxCliCommand *cmd,
                                           const char *name);

/* 输出完整帮助：命令说明、用法、可用子命令、选项与示例 */
void wx_cli_print_help(FILE *out, const WxCliCommand *cmd, const char *path);

/* 输出单行用法，例如 "用法：wxpush send [选项] [内容]\n" */
void wx_cli_print_usage(FILE *out, const WxCliCommand *cmd, const char *path);

/*
 * 打印错误信息、用法和 --help 提示到 stderr，返回 1 以便调用方直接返回。
 * fmt 与 printf 相同，不应带结尾换行。
 */
int wx_cli_usage_error(const WxCliCommand *cmd, const char *path,
                       const char *fmt, ...);

/* 按参数中的命令路径输出对应帮助，用于 `wxpush help [命令...]` */
int wx_cli_help_path(const WxCliCommand *root, int argc, char **argv);

#endif /* WXPUSH_CLI_H */
