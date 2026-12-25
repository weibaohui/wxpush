/*
 * cli_check.c —— 自测 CLI 注册/分发层：嵌套子命令继承 --help、
 * 缺失/未知子命令报错，以及帮助请求不会触发业务处理函数。
 */
#define _POSIX_C_SOURCE 200809L

#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "cli.h"

static int calls = 0;
static const char *last_flag_value = NULL;

static int leaf_handler(const WxCliCommand *cmd, const char *path, int argc,
                        char **argv)
{
    int i;

    (void)cmd;
    (void)path;
    calls++;
    last_flag_value = NULL;
    for (i = 0; i + 1 < argc; i++) {
        if (strcmp(argv[i], "-f") == 0 || strcmp(argv[i], "--flag") == 0) {
            last_flag_value = argv[i + 1];
            break;
        }
    }
    printf("leaf called\n");
    return 0;
}

static const WxCliOption leaf_options[] = {
    {"-f, --flag <value>", "示例 flag"},
};
static const char *const leaf_examples[] = {
    "tool group leaf --flag x",
};

static const WxCliCommand group_children[] = {
    {
        .name = "leaf",
        .summary = "嵌套叶子命令",
        .usage = "[-f, --flag <value>]",
        .options = leaf_options,
        .option_count = 1,
        .examples = leaf_examples,
        .example_count = 1,
        .handler = leaf_handler,
    },
};

static const WxCliCommand root_children[] = {
    {
        .name = "group",
        .summary = "嵌套分组命令",
        .usage = "<子命令>",
        .subcommands = group_children,
        .subcommand_count = 1,
    },
    {
        .name = "leaf",
        .summary = "顶层叶子命令",
        .handler = leaf_handler,
    },
};

static const char *const root_examples[] = {
    "tool --help",
};

static const WxCliCommand test_root = {
    .name = "tool",
    .summary = "测试根命令",
    .usage = "<命令> [选项]",
    .examples = root_examples,
    .example_count = 1,
    .subcommands = root_children,
    .subcommand_count = 2,
};

typedef struct {
    int rc;
    char out[4096];
    char err[4096];
} RunResult;

static size_t read_all(FILE *fp, char *buf, size_t cap)
{
    size_t n;

    rewind(fp);
    n = fread(buf, 1, cap - 1, fp);
    buf[n] = '\0';
    return n;
}

static RunResult capture_run(int argc, char **argv)
{
    RunResult r;
    FILE *out = tmpfile();
    FILE *err = tmpfile();
    int saved_out = dup(STDOUT_FILENO);
    int saved_err = dup(STDERR_FILENO);

    memset(&r, 0, sizeof(r));
    fflush(stdout);
    fflush(stderr);
    dup2(fileno(out), STDOUT_FILENO);
    dup2(fileno(err), STDERR_FILENO);
    calls = 0;
    last_flag_value = NULL;
    r.rc = wx_cli_run(&test_root, argc, argv);
    fflush(stdout);
    fflush(stderr);
    dup2(saved_out, STDOUT_FILENO);
    dup2(saved_err, STDERR_FILENO);
    close(saved_out);
    close(saved_err);
    read_all(out, r.out, sizeof(r.out));
    read_all(err, r.err, sizeof(r.err));
    fclose(out);
    fclose(err);
    return r;
}

static int failures = 0;

static void check(int cond, const char *desc)
{
    if (cond) {
        printf("  ok   %s\n", desc);
    } else {
        printf("  FAIL %s\n", desc);
        failures++;
    }
}

static int has(const char *text, const char *needle)
{
    return strstr(text, needle) != NULL;
}

int main(void)
{
    RunResult r;
    char *root_help[] = {"--help"};
    char *root_h[] = {"-h"};
    char *group_help[] = {"group", "--help"};
    char *leaf_help[] = {"group", "leaf", "--help"};
    char *leaf_h[] = {"group", "leaf", "-h"};
    char *leaf_after_args[] = {"group", "leaf", "--flag", "x", "--help"};
    char *leaf_value_help[] = {"group", "leaf", "--flag", "--help"};
    char *leaf_value_h[] = {"group", "leaf", "-f", "-h"};
    char *leaf_value_then_help[] = {"group", "leaf", "--flag", "--help",
                                    "--help"};
    char *leaf_escaped[] = {"group", "leaf", "--", "--help"};
    char *no_args[] = {NULL};
    char *only_group[] = {"group"};
    char *unknown_root[] = {"bogus"};
    char *unknown_root_help[] = {"bogus", "--help"};
    char *unknown_child[] = {"group", "bogus"};
    char *unknown_group_flag[] = {"group", "--bogus"};
    char *run_leaf[] = {"leaf"};

    r = capture_run(1, root_help);
    check(r.rc == 0, "根命令 --help 退出码 0");
    check(has(r.out, "tool —— 测试根命令"), "根命令 --help 含描述");
    check(has(r.out, "用法："), "根命令 --help 含用法");
    check(has(r.out, "可用子命令："), "根命令 --help 含子命令段");
    check(has(r.out, "group") && has(r.out, "嵌套分组命令"),
          "根命令 --help 列出子命令说明");
    check(has(r.out, "选项："), "根命令 --help 含选项段");
    check(has(r.out, "-h, --help"), "根命令 --help 列出帮助 flag");
    check(has(r.out, "示例："), "根命令 --help 含示例");
    check(r.err[0] == '\0', "根命令 --help stderr 为空");
    check(calls == 0, "根命令 --help 不调用业务函数");

    r = capture_run(1, root_h);
    check(r.rc == 0 && has(r.out, "tool —— 测试根命令") &&
              has(r.out, "可用子命令："),
          "根命令 -h 输出顶层帮助");

    r = capture_run(2, group_help);
    check(r.rc == 0, "嵌套分组 --help 退出码 0");
    check(has(r.out, "tool group —— 嵌套分组命令"),
          "嵌套分组 --help 含完整路径与描述");
    check(has(r.out, "可用子命令：") && has(r.out, "leaf"),
          "嵌套分组 --help 列出子命令");
    check(has(r.out, "用法：") && has(r.out, "tool group <子命令>"),
          "嵌套分组 --help 含完整用法");
    check(calls == 0, "嵌套分组 --help 不调用业务函数");

    r = capture_run(3, leaf_help);
    check(r.rc == 0, "嵌套子命令 --help 退出码 0");
    check(has(r.out, "tool group leaf —— 嵌套叶子命令"),
          "嵌套子命令 --help 含完整路径与描述");
    check(has(r.out, "用法：") &&
              has(r.out, "tool group leaf [-f, --flag <value>]"),
          "嵌套子命令 --help 含完整用法");
    check(has(r.out, "-f, --flag <value>") && has(r.out, "示例 flag"),
          "嵌套子命令 --help 含 flag 说明");
    check(has(r.out, "示例：") &&
              has(r.out, "tool group leaf --flag x"),
          "嵌套子命令 --help 含示例");
    check(calls == 0, "嵌套子命令 --help 不调用业务函数");

    r = capture_run(3, leaf_h);
    check(r.rc == 0 && has(r.out, "tool group leaf ——"),
          "嵌套子命令 -h 输出帮助");

    r = capture_run(5, leaf_after_args);
    check(r.rc == 0 && has(r.out, "tool group leaf ——") && calls == 0,
          "参数后出现 --help 仍只显示帮助");

    r = capture_run(4, leaf_value_help);
    check(r.rc == 0 && calls == 1 && last_flag_value != NULL &&
              strcmp(last_flag_value, "--help") == 0 &&
              !has(r.out, "用法："),
          "选项值 --help 正常传给业务函数");

    r = capture_run(4, leaf_value_h);
    check(r.rc == 0 && calls == 1 && last_flag_value != NULL &&
              strcmp(last_flag_value, "-h") == 0 &&
              !has(r.out, "用法："),
          "选项值 -h 正常传给业务函数");

    r = capture_run(5, leaf_value_then_help);
    check(r.rc == 0 && calls == 0 && has(r.out, "用法："),
          "跳过选项值后仍识别后续 --help");

    r = capture_run(4, leaf_escaped);
    check(r.rc == 0 && calls == 1 && has(r.out, "leaf called"),
          "-- 之后的内容不作为帮助 flag");

    r = capture_run(0, no_args);
    check(r.rc != 0, "缺失子命令退出码非 0");
    check(has(r.err, "缺少子命令") && has(r.err, "用法：tool <命令> [选项]"),
          "缺失子命令报错带 usage");
    check(r.out[0] == '\0' && calls == 0, "缺失子命令不执行任何业务");

    r = capture_run(1, only_group);
    check(r.rc != 0, "嵌套分组缺失子命令退出码非 0");
    check(has(r.err, "缺少子命令") && has(r.err, "用法：tool group <子命令>"),
          "嵌套分组缺失子命令报错带 usage");
    check(r.out[0] == '\0' && calls == 0, "嵌套分组缺失子命令不执行任何业务");

    r = capture_run(1, unknown_root);
    check(r.rc != 0 && has(r.err, "未知命令：bogus") &&
              has(r.err, "用法：tool <命令> [选项]"),
          "未知根子命令报错带 usage");
    check(r.out[0] == '\0' && calls == 0, "未知根子命令不写 stdout");

    r = capture_run(2, unknown_root_help);
    check(r.rc != 0 && has(r.err, "未知命令：bogus") &&
              has(r.err, "用法：tool <命令> [选项]"),
          "未知根子命令 --help 仍报错");
    check(r.out[0] == '\0' && calls == 0,
          "未知根子命令 --help 不输出帮助也不执行业务");

    r = capture_run(2, unknown_child);
    check(r.rc != 0 && has(r.err, "未知子命令：bogus") &&
              has(r.err, "用法：tool group <子命令>"),
          "未知嵌套子命令报错带 usage");
    check(r.out[0] == '\0' && calls == 0, "未知嵌套子命令不执行业务");

    r = capture_run(2, unknown_group_flag);
    check(r.rc != 0 && has(r.err, "未知参数：--bogus") &&
              has(r.err, "用法：tool group <子命令>"),
          "分组命令未知 flag 报错带 usage");
    check(calls == 0, "分组命令未知 flag 不执行业务");

    r = capture_run(1, run_leaf);
    check(r.rc == 0 && calls == 1 && has(r.out, "leaf called"),
          "正常命令仍调用业务函数");

    if (failures == 0) {
        printf("cli_check: all checks passed\n");
        return 0;
    }
    printf("cli_check: %d checks failed\n", failures);
    return 1;
}
