/* ============================================================================
 * fun.c — 关于 WinShell 与娱乐命令：about、fortune、cowsay
 *
 * 这三个命令不属于 GNU coreutils，是 WinShell 自己的“元信息 + 小彩蛋”：
 *   - about   报告版本、作者、协议、仓库、平台与实时统计的命令数量；
 *   - fortune 打印内置的中英文短句，可 -i 指定编号或 -l 列出全部；
 *   - cowsay  把参数或标准输入放进对话气泡，再用 ASCII 小牛说出来。
 *
 * cowsay 的折行按 UTF-8 粗略显示宽度计算：CJK 全角占 2 列、组合字符占 0 列，
 * 优先在空格处断开，中文没有空格时在字符边界断开；TAB 按 4 个空格展开。
 * 输出全部走 out/outf（ws_io），重定向与管道行为与其它 applet 一致。
 * ==========================================================================*/
#include "shell.h"
#include <ctype.h>
#include <time.h>

/* ----------------------------------------------------------------- about */

static const char *about_arch(void) {
    SYSTEM_INFO si;
    GetNativeSystemInfo(&si);
    switch (si.wProcessorArchitecture) {
    case PROCESSOR_ARCHITECTURE_AMD64: return "x86_64";
    case PROCESSOR_ARCHITECTURE_ARM64: return "ARM64";
    case PROCESSOR_ARCHITECTURE_INTEL: return "x86";
    default: return "unknown";
    }
}

int applet_about(int argc, char **argv) {
    int short_out = 0;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-s") == 0 || strcmp(argv[i], "--short") == 0) {
            short_out = 1;
            continue;
        }
        errf("about: 未知参数 '%s'\n用法：about [-s|--short]\n", argv[i]);
        return 2;
    }
    if (short_out) {
        outf("WinShell %s · DOCA 1.0 · https://github.com/yunfan007/winshell\n",
             WS_VERSION);
        return 0;
    }
    size_t applets = 0;
    (void)applet_table(&applets);
    size_t builtins = builtin_count();
    outf("WinShell %s — 把 GNU/Linux 的命令行，搬进 Windows。\n\n", WS_VERSION);
    out("  作者    YunFan（GitHub @yunfan007）\n");
    out("  协议    DOCA 1.0（Dfrisc 开放内容协议）\n");
    out("  仓库    https://github.com/yunfan007/winshell\n");
    outf("  平台    Windows · %s\n", about_arch());
    outf("  规模    %zu 个内建 · %zu 个外部命令\n", builtins, applets);
    out("  手册    man <命令> · help 查看全部命令\n\n");
    out("  “路径是 C:\\...，肌肉记忆是 /usr/bin。”\n");
    return 0;
}

/* --------------------------------------------------------------- fortune */

static const char *const g_fortunes[] = {
    "路漫漫其修远兮，吾将上下而求索。 —— 屈原",
    "纸上得来终觉浅，绝知此事要躬行。 —— 陆游",
    "山重水复疑无路，柳暗花明又一村。 —— 陆游",
    "长风破浪会有时，直挂云帆济沧海。 —— 李白",
    "不积跬步，无以至千里；不积小流，无以成江海。 —— 荀子",
    "知之为知之，不知为不知，是知也。 —— 《论语》",
    "工欲善其事，必先利其器。 —— 《论语》",
    "千里之行，始于足下。 —— 老子",
    "天下难事，必作于易；天下大事，必作于细。 —— 老子",
    "博观而约取，厚积而薄发。 —— 苏轼",
    "问渠那得清如许？为有源头活水来。 —— 朱熹",
    "业精于勤，荒于嬉；行成于思，毁于随。 —— 韩愈",
    "沉舟侧畔千帆过，病树前头万木春。 —— 刘禹锡",
    "欲穷千里目，更上一层楼。 —— 王之涣",
    "宝剑锋从磨砺出，梅花香自苦寒来。 —— 《警世贤文》",
    "程序员的三大美德：懒惰、急躁和傲慢。 —— Larry Wall",
    "过早的优化是万恶之源。 —— Donald Knuth",
    "简单是可靠的前提。 —— Edsger W. Dijkstra",
    "Talk is cheap. Show me the code. —— Linus Torvalds",
    "代码是写给人看的，顺便能在机器上跑。 —— Harold Abelson",
    "任何足够复杂的 C 程序，都藏着一个尚未触发的段错误。 —— 佚名",
    "如果第一次就运行成功，那一定是哪里没编译。 —— 佚名",
    "没有什么是加一层抽象解决不了的——除了性能。 —— 佚名",
    "写注释的时候只有两个人懂：你和三个月后的你。 —— 佚名",
    "今天不修的小 bug，明天会带着朋友回来。 —— 佚名",
    "Windows 的路径是反斜杠，但人的肌肉记忆不是。 —— WinShell",
    "sudo 不是魔法，只是你忘了自己有多大的权限。 —— 佚名",
    "读文档五分钟，省得调试两小时。 —— 佚名",
    "正则表达式：问题来了又走，留下了两个问题。 —— Jamie Zawinski",
    "人生苦短，我用……算了，先把这条命令跑通。 —— 佚名",
    "好的工具应该像空气：平时感觉不到，需要时一直在。 —— WinShell",
    "别怕报错，报错至少告诉你哪条路走不通。 —— 佚名",
    "版本控制不会让你不犯错，但会让你错得可以撤回。 —— 佚名",
    "先让它跑起来，再让它跑对，最后让它跑快。 —— Kent Beck",
    "所谓工程，就是把不可能拆成一堆完成不了的小任务。 —— 佚名",
    "能用一条命令解决的，就别写十个脚本。 —— WinShell 座右铭",
};

static size_t fortune_count(void) {
    return sizeof(g_fortunes) / sizeof(g_fortunes[0]);
}

static size_t fun_random_index(size_t n) {
    if (n <= 1) return 0;
    unsigned long long seed = (unsigned long long)GetTickCount64() ^
                              ((unsigned long long)GetCurrentProcessId() << 32) ^
                              (unsigned long long)time(NULL);
    return (size_t)(seed % (unsigned long long)n);
}

/* 解析 1..max 的正整数编号；拒绝前导空白、正负号、小数与溢出。 */
static int fun_parse_positive(const char *s, size_t max, size_t *out) {
    if (!s || !*s) return -1;
    size_t v = 0;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        if (!isdigit(*p)) return -1;
        if (v > max / 10 || (v == max / 10 && (size_t)(*p - '0') > max % 10))
            return -1;
        v = v * 10 + (size_t)(*p - '0');
    }
    if (v < 1 || v > max) return -1;
    *out = v;
    return 0;
}

int applet_fortune(int argc, char **argv) {
    const size_t count = fortune_count();
    int list = 0;
    int have_idx = 0;
    size_t idx = 0;
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (strcmp(a, "-l") == 0) {
            list = 1;
            continue;
        }
        if (strcmp(a, "-i") == 0) {
            if (i + 1 >= argc) {
                errf("fortune: -i 需要一个编号\n用法：fortune [-i 编号] [-l]\n");
                return 2;
            }
            a = argv[++i];
            if (fun_parse_positive(a, count, &idx) != 0) {
                errf("fortune: 编号必须是 1..%zu 之间的整数（收到 '%s'）\n", count, a);
                return 1;
            }
            have_idx = 1;
            continue;
        }
        if (strncmp(a, "-i", 2) == 0 && a[2]) {
            if (fun_parse_positive(a + 2, count, &idx) != 0) {
                errf("fortune: 编号必须是 1..%zu 之间的整数（收到 '%s'）\n", count, a + 2);
                return 1;
            }
            have_idx = 1;
            continue;
        }
        if (strcmp(a, "--") == 0) {
            if (i + 1 < argc) {
                errf("fortune: 不接受位置参数 '%s'\n用法：fortune [-i 编号] [-l]\n", argv[i + 1]);
                return 2;
            }
            break;
        }
        errf("fortune: 未知参数 '%s'\n用法：fortune [-i 编号] [-l]\n", a);
        return 2;
    }
    if (list) {
        for (size_t k = 0; k < count; k++)
            outf("%2zu. %s\n", k + 1, g_fortunes[k]);
        return 0;
    }
    if (!have_idx) idx = fun_random_index(count) + 1;
    outf("%s\n", g_fortunes[idx - 1]);
    return 0;
}

/* ---------------------------------------------------------------- cowsay */

/* 解码一个 UTF-8 码点并返回占用字节数；非法首字节按 U+FFFD 单字节前进。 */
static size_t fun_utf8_next(const char *s, size_t n, unsigned *cp) {
    unsigned char c = (unsigned char)s[0];
    size_t len = 1;
    unsigned v = c;
    if ((c & 0xE0) == 0xC0 && n >= 2) {
        len = 2;
        v = c & 0x1F;
    } else if ((c & 0xF0) == 0xE0 && n >= 3) {
        len = 3;
        v = c & 0x0F;
    } else if ((c & 0xF8) == 0xF0 && n >= 4) {
        len = 4;
        v = c & 0x07;
    } else if (c >= 0x80) {
        *cp = 0xFFFD;
        return 1;
    }
    for (size_t i = 1; i < len; i++) {
        if (((unsigned char)s[i] & 0xC0) != 0x80) {
            *cp = 0xFFFD;
            return 1;
        }
        v = (v << 6) | ((unsigned char)s[i] & 0x3F);
    }
    *cp = v;
    return len;
}

/* 粗略终端显示宽度：CJK/全角 2 列，组合记号和零宽字符 0 列，其余 1 列。 */
static int fun_cp_width(unsigned cp) {
    if (cp == 0) return 0;
    if (cp < 0x20 || (cp >= 0x7F && cp < 0xA0)) return 0;
    if ((cp >= 0x0300 && cp <= 0x036F) || (cp >= 0x1AB0 && cp <= 0x1AFF) ||
        (cp >= 0x1DC0 && cp <= 0x1DFF) || (cp >= 0x200B && cp <= 0x200F) ||
        (cp >= 0x20D0 && cp <= 0x20FF) || (cp >= 0xFE00 && cp <= 0xFE0F) ||
        (cp >= 0xFE20 && cp <= 0xFE2F))
        return 0;
    int wide = (cp >= 0x1100 && cp <= 0x115F) || (cp >= 0x2E80 && cp <= 0xA4CF) ||
               (cp >= 0xAC00 && cp <= 0xD7A3) || (cp >= 0xF900 && cp <= 0xFAFF) ||
               (cp >= 0xFE30 && cp <= 0xFE6F) || (cp >= 0xFF00 && cp <= 0xFF60) ||
               (cp >= 0xFFE0 && cp <= 0xFFE6) || (cp >= 0x20000 && cp <= 0x3FFFD);
    return wide ? 2 : 1;
}

static size_t fun_disp_width(const char *s, size_t n) {
    size_t w = 0;
    for (size_t i = 0; i < n;) {
        unsigned cp;
        size_t clen = fun_utf8_next(s + i, n - i, &cp);
        w += (size_t)fun_cp_width(cp);
        i += clen;
    }
    return w;
}

/* 统一行尾为 LF、TAB 展开成 4 个空格、去掉末尾换行，结果替换 sb。 */
static void fun_normalize(strbuf *sb) {
    strbuf out;
    sb_init(&out);
    for (size_t i = 0; i < sb->len; i++) {
        char c = sb->data[i];
        if (c == '\r') {
            if (i + 1 < sb->len && sb->data[i + 1] == '\n') i++;
            sb_addc(&out, '\n');
        } else if (c == '\t') {
            sb_add(&out, "    ", 4);
        } else if (c != '\0') {
            sb_addc(&out, c);
        }
    }
    while (out.len > 0 && out.data[out.len - 1] == '\n') out.len--;
    if (out.data) out.data[out.len] = 0;
    sb_free(sb);
    *sb = out;
}

/* 压入一行（去掉行尾空格，空行也保留）。 */
static void fun_push_line(strvec *lines, strbuf *cur) {
    while (cur->len > 0 && cur->data[cur->len - 1] == ' ') cur->len--;
    if (cur->data) cur->data[cur->len] = 0;
    sv_push_own(lines, xstrndup(cur->data ? cur->data : "", cur->len));
    sb_reset(cur);
}

/* 把一段不含换行的文本按显示宽度 maxw 折行；优先在最后一个空格处断开。 */
static void fun_wrap_into(strvec *lines, const char *s, size_t n, size_t maxw,
                          int nowrap) {
    if (nowrap) {
        sv_push_own(lines, xstrndup(s, n));
        return;
    }
    strbuf cur;
    sb_init(&cur);
    size_t curw = 0;
    size_t break_len = 0;
    for (size_t i = 0; i < n;) {
        unsigned cp;
        size_t clen = fun_utf8_next(s + i, n - i, &cp);
        size_t w = (size_t)fun_cp_width(cp);
        if (cp == ' ' && cur.len == 0) {
            i += clen;
            continue;
        }
        if (cur.len > 0 && curw + w > maxw) {
            if (break_len > 0 && break_len < cur.len) {
                size_t bl = break_len;
                while (bl > 0 && cur.data[bl - 1] == ' ') bl--;
                sv_push_own(lines, xstrndup(cur.data, bl));
                size_t rest = break_len;
                while (rest < cur.len && cur.data[rest] == ' ') rest++;
                size_t rlen = cur.len - rest;
                char *copy = xstrndup(cur.data + rest, rlen);
                sb_reset(&cur);
                sb_add(&cur, copy, rlen);
                xfree(copy);
                curw = fun_disp_width(cur.data, cur.len);
                break_len = 0;
            } else {
                fun_push_line(lines, &cur);
                curw = 0;
                break_len = 0;
            }
            if (cp == ' ') {
                i += clen;
                continue;
            }
        }
        sb_add(&cur, s + i, clen);
        curw += w;
        if (cp == ' ') break_len = cur.len;
        i += clen;
    }
    if (cur.len > 0 || n == 0) fun_push_line(lines, &cur);
    sb_free(&cur);
}

int applet_cowsay(int argc, char **argv) {
    int nowrap = 0;
    size_t maxw = 40;
    int first = argc;
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (strcmp(a, "--") == 0) {
            first = i + 1;
            break;
        }
        if (a[0] != '-' || a[1] == 0) {
            first = i;
            break;
        }
        if (strcmp(a, "-n") == 0) {
            nowrap = 1;
            continue;
        }
        const char *warg = NULL;
        if (strcmp(a, "-W") == 0) {
            if (i + 1 >= argc) {
                errf("cowsay: -W 需要一个列宽\n用法：cowsay [-n] [-W 列宽] [文本...]\n");
                return 2;
            }
            warg = argv[++i];
        } else if (strncmp(a, "-W", 2) == 0) {
            warg = a + 2;
        } else {
            errf("cowsay: 未知选项 '%s'\n用法：cowsay [-n] [-W 列宽] [文本...]\n", a);
            return 2;
        }
        if (fun_parse_positive(warg, 1000, &maxw) != 0) {
            errf("cowsay: 列宽必须是 1..1000 之间的整数（收到 '%s'）\n", warg);
            return 2;
        }
    }
    strbuf raw;
    sb_init(&raw);
    if (first < argc) {
        for (int i = first; i < argc; i++) {
            if (i > first) sb_addc(&raw, ' ');
            sb_adds(&raw, argv[i]);
        }
    } else {
        HANDLE hin = ws_io ? ws_io->in : GetStdHandle(STD_INPUT_HANDLE);
        DWORD mode = 0;
        if (GetConsoleMode(hin, &mode)) {
            /* 交互终端下不空等 EOF，直接来一句问候；管道/重定向仍读标准输入 */
            static const char *const hello[] = {
                "哞～ 今天也要写出没有 bug 的代码！",
                "哞～ 记得先 man 一下，再动手！",
                "哞～ 世界很大，命令行很小，慢慢来。",
                "哞～ 喝口水，伸个懒腰，再继续写。",
            };
            size_t n = sizeof(hello) / sizeof(hello[0]);
            sb_adds(&raw, hello[fun_random_index(n)]);
        } else if (read_stdin_all(&raw) < 0) {
            sb_free(&raw);
            return 1;
        }
    }
    fun_normalize(&raw);
    const char *msg = raw.data ? raw.data : "";
    strvec lines;
    sv_init(&lines);
    size_t start = 0;
    for (size_t i = 0; i <= raw.len; i++) {
        if (i == raw.len || msg[i] == '\n') {
            fun_wrap_into(&lines, msg + start, i - start, maxw, nowrap);
            start = i + 1;
        }
    }
    size_t wmax = 0;
    for (size_t k = 0; k < lines.count; k++) {
        size_t w = fun_disp_width(lines.items[k], strlen(lines.items[k]));
        if (w > wmax) wmax = w;
    }
    if (wmax < 1) wmax = 1;

    out(" ");
    for (size_t k = 0; k < wmax + 2; k++) out("_");
    out("\n");
    for (size_t k = 0; k < lines.count; k++) {
        const char *l = lines.items[k];
        size_t w = fun_disp_width(l, strlen(l));
        int pad = (int)(wmax - w);
        if (lines.count == 1) {
            outf("< %s%*s >\n", l, pad, "");
        } else if (k == 0) {
            outf(" / %s%*s \\\n", l, pad, "");
        } else if (k + 1 == lines.count) {
            outf(" \\ %s%*s /\n", l, pad, "");
        } else {
            outf(" | %s%*s |\n", l, pad, "");
        }
    }
    out(" ");
    for (size_t k = 0; k < wmax + 2; k++) out("-");
    out("\n");
    out("        \\   ^__^\n");
    out("         \\  (oo)\\_______\n");
    out("            (__)\\       )\\/\\\n");
    out("                ||----w |\n");
    out("                ||     ||\n");
    sv_free(&lines);
    sb_free(&raw);
    return 0;
}