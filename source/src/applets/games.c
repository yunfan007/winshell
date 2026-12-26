/* ============================================================================
 * games.c — 行内小游戏：guess、rps、tictactoe、minesweeper
 *
 * 这些不是 GNU coreutils 命令，而是 WinShell 自带的休息时小玩具：
 *   - guess       猜数字（1..N，可 -s 固定种子复现）
 *   - rps         石头剪刀布，可单轮或交互式多轮计分
 *   - tictactoe   井字棋，玩家执 X 对电脑执 O（电脑会堵/抢三连）
 *   - minesweeper 扫雷，默认 8x8 / 10 雷，首次翻开保证安全
 *
 * 输入统一走 game_read_line：控制台用 ReadConsoleW（与 shell 行编辑一致），
 * 管道/重定向逐字节 ReadFile 读到换行，因此 echo -e "..." | tictactoe 可玩，
 * 也可以用标准输入自动化测试。输出全部走 out/outf，受管重定向控制。
 * 随机数用固定实现的 xorshift64*，-s/--seed 可让每局可复现。
 * ==========================================================================*/
#include "shell.h"
#include <ctype.h>
#include <limits.h>
#include <stdio.h>
#include <time.h>

/* --------------------------------------------------------------- common */

typedef struct {
    unsigned long long state;
} game_rng;

static unsigned long long game_rng_next(game_rng *rng) {
    unsigned long long x = rng->state;
    x ^= x >> 12;
    x ^= x << 25;
    x ^= x >> 27;
    rng->state = x;
    return x * 2685821657736338717ULL;
}

static void game_rng_seed(game_rng *rng, int seeded, unsigned long long seed) {
    if (seeded) {
        rng->state = seed ? seed : 0x9E3779B97F4A7C15ULL;
    } else {
        rng->state = (unsigned long long)GetTickCount64() ^
                     ((unsigned long long)GetCurrentProcessId() << 32) ^
                     (unsigned long long)time(NULL);
        if (!rng->state) rng->state = 0x9E3779B97F4A7C15ULL;
    }
}

static int game_parse_ull(const char *s, unsigned long long *out) {
    if (!s || !*s) return -1;
    unsigned long long v = 0;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        if (!isdigit(*p)) return -1;
        unsigned d = (unsigned)(*p - '0');
        if (v > (ULLONG_MAX - d) / 10ULL) return -1;
        v = v * 10ULL + d;
    }
    *out = v;
    return 0;
}

static int game_parse_int_range(const char *s, int min, int max, int *out) {
    unsigned long long v = 0;
    if (game_parse_ull(s, &v) != 0) return -1;
    if (v < (unsigned long long)min || v > (unsigned long long)max) return -1;
    *out = (int)v;
    return 0;
}

/* 返回 0 不是 -s；1 已消费；-1 参数错误（已向 stderr 报错）。 */
static int game_option_seed(int argc, char **argv, int *i,
                            unsigned long long *seed, int *seeded,
                            const char *prog) {
    const char *a = argv[*i];
    const char *value = NULL;
    if (strcmp(a, "-s") == 0 || strcmp(a, "--seed") == 0) {
        if (*i + 1 >= argc) {
            errf("%s: -s 需要一个非负整数种子\n", prog);
            return -1;
        }
        value = argv[++(*i)];
    } else if (strncmp(a, "-s", 2) == 0 && a[2]) {
        value = a + 2;
    } else {
        return 0;
    }
    if (game_parse_ull(value, seed) != 0) {
        errf("%s: 种子必须是 0..%llu 的整数（收到 '%s'）\n",
             prog, (unsigned long long)ULLONG_MAX, value);
        return -1;
    }
    *seeded = 1;
    return 1;
}

static void game_trim(char *s) {
    size_t n = strlen(s);
    while (n > 0 && (s[n - 1] == '\n' || s[n - 1] == '\r' ||
                     s[n - 1] == ' ' || s[n - 1] == '\t'))
        s[--n] = '\0';
    size_t start = 0;
    while (s[start] == ' ' || s[start] == '\t') start++;
    if (start > 0) memmove(s, s + start, strlen(s + start) + 1);
}

/* 读一行：控制台走 ReadConsoleW，管道/重定向逐字节读到 '\n'。
 * 返回 1 读到一行（可能为空行），-1 遇到 EOF 或读失败。 */
static int game_read_line(char *buf, size_t cap) {
    if (!buf || cap == 0) return -1;
    buf[0] = '\0';
    /* 行内输出是 16 KiB 缓冲的：阻塞读输入前必须先把提示刷到终端，
     * 否则交互运行时屏幕一片空白，只能盲输。 */
    if (ws_io) io_flush(ws_io);
    HANDLE h = ws_io ? ws_io->in : GetStdHandle(STD_INPUT_HANDLE);
    DWORD mode = 0;
    if (GetConsoleMode(h, &mode)) {
        /* 控制台按行读取需要行输入与回显；shell 的行编辑器之后通常已经恢复，
         * 但若外部把模式改成原始模式，这里临时补上并在读完后还原。 */
        DWORD read_mode = mode | ENABLE_LINE_INPUT | ENABLE_ECHO_INPUT;
        int restore = 0;
        if (read_mode != mode && SetConsoleMode(h, read_mode)) restore = 1;
        wchar_t wbuf[512];
        DWORD got = 0;
        BOOL ok = ReadConsoleW(h, wbuf, 510, &got, NULL);
        if (restore) SetConsoleMode(h, mode);
        if (!ok || got == 0) return -1;
        char *u = w_to_u8_n(wbuf, (size_t)got);
        if (u) {
            size_t len = strlen(u);
            if (len >= cap) len = cap - 1;
            memcpy(buf, u, len);
            buf[len] = '\0';
            xfree(u);
        }
        game_trim(buf);
        return 1;
    }
    size_t len = 0;
    int any = 0;
    for (;;) {
        char c = 0;
        DWORD got = 0;
        if (!ReadFile(h, &c, 1, &got, NULL) || got == 0) {
            if (!any) return -1;
            break;
        }
        any = 1;
        if (c == '\n') break;
        if (c == '\r') continue;
        if (len + 1 < cap) buf[len++] = c;
    }
    buf[len] = '\0';
    game_trim(buf);
    return 1;
}

/* ---------------------------------------------------------------- guess */

int applet_guess(int argc, char **argv) {
    unsigned long long seed = 0;
    int seeded = 0;
    int maxv = 100;
    int positional = 0;
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (strcmp(a, "-h") == 0 || strcmp(a, "--help") == 0) {
            out("用法：guess [-s 种子] [最大值]\n"
                "  猜一个 1..最大值（默认 100）之间的整数；q 退出。\n");
            return 0;
        }
        int opt = game_option_seed(argc, argv, &i, &seed, &seeded, "guess");
        if (opt < 0) return 2;
        if (opt > 0) continue;
        if (strcmp(a, "--") == 0) {
            i++;
            if (i >= argc) break;
            a = argv[i];
            if (positional) {
                errf("guess: 多余参数 '%s'\n用法：guess [-s 种子] [最大值]\n", a);
                return 2;
            }
            if (game_parse_int_range(a, 2, 1000000, &maxv) != 0) {
                errf("guess: 最大值必须是 2..1000000 的整数（收到 '%s'）\n", a);
                return 2;
            }
            positional = 1;
            if (i + 1 < argc) {
                errf("guess: 多余参数 '%s'\n用法：guess [-s 种子] [最大值]\n", argv[i + 1]);
                return 2;
            }
            break;
        }
        if (a[0] == '-' && a[1]) {
            errf("guess: 未知选项 '%s'\n用法：guess [-s 种子] [最大值]\n", a);
            return 2;
        }
        if (positional) {
            errf("guess: 多余参数 '%s'\n用法：guess [-s 种子] [最大值]\n", a);
            return 2;
        }
        if (game_parse_int_range(a, 2, 1000000, &maxv) != 0) {
            errf("guess: 最大值必须是 2..1000000 的整数（收到 '%s'）\n", a);
            return 2;
        }
        positional = 1;
    }

    game_rng rng;
    game_rng_seed(&rng, seeded, seed);
    int target = (int)(game_rng_next(&rng) % (unsigned long long)maxv) + 1;
    outf("我想了一个 1 到 %d 之间的整数，猜猜看（q 退出）。\n", maxv);
    int guesses = 0;
    for (;;) {
        outf("第 %d 次猜测：", guesses + 1);
        char line[128];
        if (game_read_line(line, sizeof line) < 0) {
            out("\n输入结束，已退出。\n");
            return 1;
        }
        if (strcmp(line, "q") == 0 || strcmp(line, "Q") == 0 ||
            strcmp(line, "quit") == 0 || strcmp(line, "exit") == 0) {
            out("已退出。\n");
            return 1;
        }
        int guess = 0;
        if (game_parse_int_range(line, 1, maxv, &guess) != 0) {
            outf("请输入 1..%d 的整数（q 退出）。\n", maxv);
            continue;
        }
        guesses++;
        if (guess < target) {
            out("太小了。\n");
        } else if (guess > target) {
            out("太大了。\n");
        } else {
            outf("猜对了！答案就是 %d，用了 %d 次。\n", target, guesses);
            return 0;
        }
        if (guesses >= 100) {
            outf("已经猜了 100 次，答案是 %d。\n", target);
            return 1;
        }
    }
}

/* ------------------------------------------------------------------ rps */

static const char *const g_rps_names[3] = {"石头", "剪刀", "布"};

static int rps_parse_move(const char *s) {
    if (strcmp(s, "石头") == 0 || strcmp(s, "rock") == 0 ||
        strcmp(s, "r") == 0 || strcmp(s, "R") == 0)
        return 0;
    if (strcmp(s, "剪刀") == 0 || strcmp(s, "scissors") == 0 ||
        strcmp(s, "s") == 0 || strcmp(s, "S") == 0)
        return 1;
    if (strcmp(s, "布") == 0 || strcmp(s, "paper") == 0 ||
        strcmp(s, "p") == 0 || strcmp(s, "P") == 0)
        return 2;
    return -1;
}

int applet_rps(int argc, char **argv) {
    unsigned long long seed = 0;
    int seeded = 0;
    int fixed_move = -1;
    int positional = 0;
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (strcmp(a, "-h") == 0 || strcmp(a, "--help") == 0) {
            out("用法：rps [-s 种子] [石头|剪刀|布|rock|paper|scissors]\n"
                "  带出拳参数时玩一轮；不带时循环输入计分，q 退出。\n");
            return 0;
        }
        int opt = game_option_seed(argc, argv, &i, &seed, &seeded, "rps");
        if (opt < 0) return 2;
        if (opt > 0) continue;
        if (strcmp(a, "--") == 0) {
            i++;
            if (i < argc) {
                a = argv[i];
                int m = rps_parse_move(a);
                if (m < 0) {
                    errf("rps: 只能出 石头/剪刀/布（或 rock/paper/scissors），收到 '%s'\n", a);
                    return 2;
                }
                if (positional) {
                    errf("rps: 不接受多余参数 '%s'\n用法：rps [-s 种子] [石头|剪刀|布]\n", a);
                    return 2;
                }
                fixed_move = m;
                positional = 1;
                if (i + 1 < argc) {
                    errf("rps: 不接受多余参数 '%s'\n用法：rps [-s 种子] [石头|剪刀|布]\n", argv[i + 1]);
                    return 2;
                }
            }
            break;
        }
        if (a[0] == '-' && a[1]) {
            errf("rps: 未知选项 '%s'\n用法：rps [-s 种子] [石头|剪刀|布]\n", a);
            return 2;
        }
        if (positional) {
            errf("rps: 不接受多余参数 '%s'\n用法：rps [-s 种子] [石头|剪刀|布]\n", a);
            return 2;
        }
        int m = rps_parse_move(a);
        if (m < 0) {
            errf("rps: 只能出 石头/剪刀/布（或 rock/paper/scissors），收到 '%s'\n", a);
            return 2;
        }
        fixed_move = m;
        positional = 1;
    }

    game_rng rng;
    game_rng_seed(&rng, seeded, seed);
    if (fixed_move >= 0) {
        int computer = (int)(game_rng_next(&rng) % 3ULL);
        outf("你出 %s，电脑出 %s —— ", g_rps_names[fixed_move], g_rps_names[computer]);
        int diff = (fixed_move - computer + 3) % 3;
        if (diff == 0) out("平局。\n");
        else if (diff == 2) out("你赢了！\n");
        else out("你输了。\n");
        return 0;
    }

    out("石头剪刀布！输入 石头/剪刀/布（或 rock/paper/scissors），q 退出。\n");
    int wins = 0, draws = 0, losses = 0;
    for (;;) {
        out("请出拳：");
        char line[128];
        if (game_read_line(line, sizeof line) < 0) {
            out("\n输入结束，已退出。\n");
            break;
        }
        if (strcmp(line, "q") == 0 || strcmp(line, "Q") == 0 ||
            strcmp(line, "quit") == 0 || strcmp(line, "exit") == 0)
            break;
        if (!line[0]) continue;
        int mine = rps_parse_move(line);
        if (mine < 0) {
            out("看不懂，请输入 石头、剪刀 或 布（q 退出）。\n");
            continue;
        }
        int computer = (int)(game_rng_next(&rng) % 3ULL);
        outf("你出 %s，电脑出 %s —— ", g_rps_names[mine], g_rps_names[computer]);
        int diff = (mine - computer + 3) % 3;
        if (diff == 0) {
            draws++;
            out("平局。\n");
        } else if (diff == 2) {
            wins++;
            out("你赢了！\n");
        } else {
            losses++;
            out("你输了。\n");
        }
    }
    if (wins + draws + losses > 0)
        outf("战绩：胜 %d 平 %d 负 %d。\n", wins, draws, losses);
    return 0;
}

/* ----------------------------------------------------------- tictactoe */

static const int g_ttt_lines[8][3] = {
    {0, 1, 2}, {3, 4, 5}, {6, 7, 8},
    {0, 3, 6}, {1, 4, 7}, {2, 5, 8},
    {0, 4, 8}, {2, 4, 6},
};

static int ttt_has_win(const char b[9], char mark) {
    for (int i = 0; i < 8; i++) {
        if (b[g_ttt_lines[i][0]] == mark &&
            b[g_ttt_lines[i][1]] == mark &&
            b[g_ttt_lines[i][2]] == mark)
            return 1;
    }
    return 0;
}

static int ttt_cell_empty(char cell) {
    return cell != 'X' && cell != 'O';
}

static int ttt_find_win_move(const char b[9], char mark) {
    for (int i = 0; i < 9; i++) {
        if (!ttt_cell_empty(b[i])) continue;
        char copy[9];
        memcpy(copy, b, sizeof copy);
        copy[i] = mark;
        if (ttt_has_win(copy, mark)) return i;
    }
    return -1;
}

static int ttt_pick_from(const char b[9], const int *cells, int count, game_rng *rng) {
    int free_cells[9];
    int n = 0;
    for (int i = 0; i < count; i++)
        if (ttt_cell_empty(b[cells[i]])) free_cells[n++] = cells[i];
    if (n == 0) return -1;
    return free_cells[(int)(game_rng_next(rng) % (unsigned long long)n)];
}

static int ttt_ai_move(const char b[9], game_rng *rng) {
    int move = ttt_find_win_move(b, 'O');
    if (move >= 0) return move;
    move = ttt_find_win_move(b, 'X');
    if (move >= 0) return move;
    if (ttt_cell_empty(b[4])) return 4;
    static const int corners[4] = {0, 2, 6, 8};
    static const int edges[4] = {1, 3, 5, 7};
    move = ttt_pick_from(b, corners, 4, rng);
    if (move >= 0) return move;
    move = ttt_pick_from(b, edges, 4, rng);
    if (move >= 0) return move;
    for (int i = 0; i < 9; i++)
        if (ttt_cell_empty(b[i])) return i;
    return -1;
}

static void ttt_print(const char b[9]) {
    out("+---+---+---+\n");
    for (int r = 0; r < 3; r++) {
        out("|");
        for (int c = 0; c < 3; c++) {
            int idx = r * 3 + c;
            char ch = ttt_cell_empty(b[idx]) ? (char)('1' + idx) : b[idx];
            outf(" %c |", ch);
        }
        out("\n+---+---+---+\n");
    }
}

int applet_tictactoe(int argc, char **argv) {
    unsigned long long seed = 0;
    int seeded = 0;
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (strcmp(a, "-h") == 0 || strcmp(a, "--help") == 0) {
            out("用法：tictactoe [-s 种子]\n"
                "  你执 X 先走，输入落子位置 1-9；q 退出。\n");
            return 0;
        }
        int opt = game_option_seed(argc, argv, &i, &seed, &seeded, "tictactoe");
        if (opt < 0) return 2;
        if (opt > 0) continue;
        errf("tictactoe: 未知参数 '%s'\n用法：tictactoe [-s 种子]\n", a);
        return 2;
    }
    game_rng rng;
    game_rng_seed(&rng, seeded, seed);
    char board[9];
    memset(board, 0, sizeof board);
    int moves = 0;
    out("井字棋：你执 X 先走，输入 1-9 落子，q 退出。\n");
    for (;;) {
        ttt_print(board);
        out("轮到你（X），落子位置：");
        char line[128];
        if (game_read_line(line, sizeof line) < 0) {
            out("\n输入结束，已退出。\n");
            return 1;
        }
        if (strcmp(line, "q") == 0 || strcmp(line, "Q") == 0 ||
            strcmp(line, "quit") == 0 || strcmp(line, "exit") == 0) {
            out("已退出。\n");
            return 1;
        }
        int pos = 0;
        if (game_parse_int_range(line, 1, 9, &pos) != 0) {
            out("请输入 1-9 的整数（q 退出）。\n");
            continue;
        }
        int idx = pos - 1;
        if (!ttt_cell_empty(board[idx])) {
            out("这个位置已经有子了。\n");
            continue;
        }
        board[idx] = 'X';
        moves++;
        if (ttt_has_win(board, 'X')) {
            ttt_print(board);
            out("你赢了！\n");
            return 0;
        }
        if (moves == 9) {
            ttt_print(board);
            out("平局。\n");
            return 0;
        }
        int ai = ttt_ai_move(board, &rng);
        if (ai >= 0) {
            board[ai] = 'O';
            moves++;
        }
        if (ttt_has_win(board, 'O')) {
            ttt_print(board);
            out("电脑赢了。\n");
            return 0;
        }
        if (moves == 9) {
            ttt_print(board);
            out("平局。\n");
            return 0;
        }
    }
}

/* ---------------------------------------------------------- minesweeper */

#define MS_MAX 12

typedef struct {
    int rows;
    int cols;
    int mines;
    int opened;
    int placed;
    unsigned char mine[MS_MAX][MS_MAX];
    unsigned char open[MS_MAX][MS_MAX];
    unsigned char flag[MS_MAX][MS_MAX];
    unsigned char adj[MS_MAX][MS_MAX];
} ms_board;

static void ms_place_mines(ms_board *b, int safe_r, int safe_c, game_rng *rng) {
    int candidates[MS_MAX * MS_MAX];
    int n = 0;
    for (int r = 0; r < b->rows; r++) {
        for (int c = 0; c < b->cols; c++) {
            if (r == safe_r && c == safe_c) continue;
            candidates[n++] = r * b->cols + c;
        }
    }
    for (int i = 0; i < b->mines && i < n; i++) {
        int span = n - i;
        int j = i + (int)(game_rng_next(rng) % (unsigned long long)span);
        int tmp = candidates[i];
        candidates[i] = candidates[j];
        candidates[j] = tmp;
        int id = candidates[i];
        b->mine[id / b->cols][id % b->cols] = 1;
    }
    for (int r = 0; r < b->rows; r++) {
        for (int c = 0; c < b->cols; c++) {
            int count = 0;
            for (int dr = -1; dr <= 1; dr++) {
                for (int dc = -1; dc <= 1; dc++) {
                    if (dr == 0 && dc == 0) continue;
                    int nr = r + dr, nc = c + dc;
                    if (nr < 0 || nr >= b->rows || nc < 0 || nc >= b->cols) continue;
                    if (b->mine[nr][nc]) count++;
                }
            }
            b->adj[r][c] = (unsigned char)count;
        }
    }
    b->placed = 1;
}

static void ms_reveal(ms_board *b, int r, int c) {
    int queue[MS_MAX * MS_MAX];
    int head = 0, tail = 0;
    queue[tail++] = r * b->cols + c;
    while (head < tail) {
        int id = queue[head++];
        int cr = id / b->cols;
        int cc = id % b->cols;
        if (b->open[cr][cc] || b->flag[cr][cc] || b->mine[cr][cc]) continue;
        b->open[cr][cc] = 1;
        b->opened++;
        if (b->adj[cr][cc] != 0) continue;
        for (int dr = -1; dr <= 1; dr++) {
            for (int dc = -1; dc <= 1; dc++) {
                if (dr == 0 && dc == 0) continue;
                int nr = cr + dr, nc = cc + dc;
                if (nr < 0 || nr >= b->rows || nc < 0 || nc >= b->cols) continue;
                if (b->open[nr][nc] || b->flag[nr][nc] || b->mine[nr][nc]) continue;
                int nid = nr * b->cols + nc;
                int seen = 0;
                for (int k = head; k < tail; k++)
                    if (queue[k] == nid) { seen = 1; break; }
                if (!seen) queue[tail++] = nid;
            }
        }
    }
}

static void ms_draw(const ms_board *b, int reveal_mines) {
    out("    ");
    for (int c = 0; c < b->cols; c++) outf("%2d", c + 1);
    out("\n");
    for (int r = 0; r < b->rows; r++) {
        outf("%2d  ", r + 1);
        for (int c = 0; c < b->cols; c++) {
            char ch;
            if (b->open[r][c]) {
                if (b->mine[r][c]) ch = '*';
                else if (b->adj[r][c] == 0) ch = '.';
                else ch = (char)('0' + b->adj[r][c]);
            } else if (b->flag[r][c]) {
                ch = 'F';
            } else if (reveal_mines && b->mine[r][c]) {
                ch = '*';
            } else {
                ch = '#';
            }
            outf(" %c", ch);
        }
        out("\n");
    }
    out("\n");
}

/* 解析 "r 行 列" 或 "f 行 列"；成功返回 1，空行返回 0，错误返回 -1。 */
static int ms_parse_command(const char *s, char *verb, int *row, int *col) {
    while (*s == ' ' || *s == '\t') s++;
    if (!*s) return 0;
    char c = *s++;
    if (c != 'r' && c != 'R' && c != 'f' && c != 'F') return -1;
    while (*s == ' ' || *s == '\t') s++;
    if (!isdigit((unsigned char)*s)) return -1;
    int r = 0;
    while (isdigit((unsigned char)*s)) {
        r = r * 10 + (*s - '0');
        if (r > 1000) return -1;
        s++;
    }
    while (*s == ' ' || *s == '\t') s++;
    if (!isdigit((unsigned char)*s)) return -1;
    int c2 = 0;
    while (isdigit((unsigned char)*s)) {
        c2 = c2 * 10 + (*s - '0');
        if (c2 > 1000) return -1;
        s++;
    }
    while (*s == ' ' || *s == '\t') s++;
    if (*s) return -1;
    *verb = c;
    *row = r;
    *col = c2;
    return 1;
}

int applet_minesweeper(int argc, char **argv) {
    unsigned long long seed = 0;
    int seeded = 0;
    int rows = 8, cols = 8, mines = 10;
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (strcmp(a, "-h") == 0 || strcmp(a, "--help") == 0) {
            out("用法：minesweeper [-s 种子] [-r 行] [-c 列] [-m 雷数]\n"
                "  默认 8x8 / 10 雷；命令：r 行 列 翻开，f 行 列 插旗，q 退出。\n");
            return 0;
        }
        int opt = game_option_seed(argc, argv, &i, &seed, &seeded, "minesweeper");
        if (opt < 0) return 2;
        if (opt > 0) continue;
        int which = 0;
        if (strcmp(a, "-r") == 0) which = 1;
        else if (strcmp(a, "-c") == 0) which = 2;
        else if (strcmp(a, "-m") == 0) which = 3;
        else {
            errf("minesweeper: 未知参数 '%s'\n用法：minesweeper [-s 种子] [-r 行] [-c 列] [-m 雷数]\n", a);
            return 2;
        }
        if (i + 1 >= argc) {
            errf("minesweeper: %s 需要一个整数\n", a);
            return 2;
        }
        const char *value = argv[++i];
        int parsed = 0;
        int min = which == 3 ? 1 : 2;
        int max = which == 3 ? MS_MAX * MS_MAX - 1 : MS_MAX;
        if (game_parse_int_range(value, min, max, &parsed) != 0) {
            errf("minesweeper: %s 必须是 %d..%d 的整数（收到 '%s'）\n", a, min, max, value);
            return 2;
        }
        if (which == 1) rows = parsed;
        else if (which == 2) cols = parsed;
        else mines = parsed;
    }
    if (mines >= rows * cols) {
        errf("minesweeper: 雷数 %d 必须小于格子数 %d（%dx%d）\n", mines, rows * cols, rows, cols);
        return 2;
    }
    if (mines < 1) {
        errf("minesweeper: 雷数至少为 1\n");
        return 2;
    }

    game_rng rng;
    game_rng_seed(&rng, seeded, seed);
    ms_board board;
    memset(&board, 0, sizeof board);
    board.rows = rows;
    board.cols = cols;
    board.mines = mines;
    outf("扫雷：%dx%d，%d 颗雷。首次翻开的格子保证安全。\n", rows, cols, mines);
    out("命令：r 行 列 翻开，f 行 列 插旗/取消，q 退出。\n");
    ms_draw(&board, 0);
    for (;;) {
        out("minesweeper> ");
        char line[128];
        if (game_read_line(line, sizeof line) < 0) {
            out("\n输入结束，已退出。\n");
            return 1;
        }
        if (strcmp(line, "q") == 0 || strcmp(line, "Q") == 0 ||
            strcmp(line, "quit") == 0 || strcmp(line, "exit") == 0) {
            out("已退出。\n");
            return 1;
        }
        char verb = 0;
        int row = 0, col = 0;
        int parsed = ms_parse_command(line, &verb, &row, &col);
        if (parsed == 0) continue;
        if (parsed < 0) {
            out("用法：r 行 列（翻开）、f 行 列（插旗）、q 退出。\n");
            continue;
        }
        if (row < 1 || row > rows || col < 1 || col > cols) {
            outf("坐标超出范围：行 1..%d，列 1..%d。\n", rows, cols);
            continue;
        }
        int r = row - 1, c = col - 1;
        if (verb == 'f' || verb == 'F') {
            if (board.open[r][c]) {
                out("这个格子已经翻开了，不能再插旗。\n");
            } else {
                board.flag[r][c] = (unsigned char)!board.flag[r][c];
                ms_draw(&board, 0);
            }
            continue;
        }
        if (board.open[r][c]) {
            out("这个格子已经翻开了。\n");
            continue;
        }
        if (board.flag[r][c]) {
            out("这个格子插着旗，先输入 f 取消标记。\n");
            continue;
        }
        if (!board.placed) ms_place_mines(&board, r, c, &rng);
        if (board.mine[r][c]) {
            board.open[r][c] = 1;
            ms_draw(&board, 1);
            out("踩到雷了！\n");
            return 1;
        }
        ms_reveal(&board, r, c);
        ms_draw(&board, 0);
        if (board.opened == rows * cols - mines) {
            out("扫雷成功！所有安全格都翻开了。\n");
            return 0;
        }
    }
}