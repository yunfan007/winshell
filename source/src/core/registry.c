/* ============================================================================
 * registry.c — applet 注册表与分派
 *
 * 一张静态表把命令名映射到 applet 入口与一句中文摘要；help、type、command -v
 * 和实际执行都读这张表，因此三者永远不会不一致。表按功能分组，查找用线性
 * 扫描（约一百项，成本可忽略），新条目直接追加即可，无需维持字母序。
 *
 * 新增 applet 的步骤：实现 int applet_xxx(int, char **)、在表里加一行、
 * 在 man.c 加手册页，然后跑 man --verify 与回归。
 * ==========================================================================*/
#include "shell.h"

/* file system */
int applet_man(int argc, char **argv);
int applet_ls(int argc, char **argv);
int applet_cat(int argc, char **argv);
int applet_cp(int argc, char **argv);
int applet_mv(int argc, char **argv);
int applet_rm(int argc, char **argv);
int applet_mkdir(int argc, char **argv);
int applet_rmdir(int argc, char **argv);
int applet_touch(int argc, char **argv);
int applet_ln(int argc, char **argv);
int applet_chmod(int argc, char **argv);
int applet_chown(int argc, char **argv);
int applet_chgrp(int argc, char **argv);
int applet_stat(int argc, char **argv);
int applet_file(int argc, char **argv);
int applet_readlink(int argc, char **argv);
int applet_realpath(int argc, char **argv);
int applet_basename(int argc, char **argv);
int applet_dirname(int argc, char **argv);
int applet_du(int argc, char **argv);
int applet_df(int argc, char **argv);
int applet_tree(int argc, char **argv);
int applet_mktemp(int argc, char **argv);
int applet_truncate(int argc, char **argv);
int applet_head(int argc, char **argv);
int applet_tail(int argc, char **argv);
int applet_wc(int argc, char **argv);
int applet_grep(int argc, char **argv);
int applet_awk(int argc, char **argv);
int applet_sed(int argc, char **argv);
int applet_sort(int argc, char **argv);
int applet_uniq(int argc, char **argv);
int applet_cut(int argc, char **argv);
int applet_tr(int argc, char **argv);
int applet_tac(int argc, char **argv);
int applet_rev(int argc, char **argv);
int applet_nl(int argc, char **argv);
int applet_fold(int argc, char **argv);
int applet_split(int argc, char **argv);
int applet_strings(int argc, char **argv);
int applet_expand(int argc, char **argv);
int applet_unexpand(int argc, char **argv);
int applet_dos2unix(int argc, char **argv);
int applet_unix2dos(int argc, char **argv);
int applet_od(int argc, char **argv);
int applet_xxd(int argc, char **argv);
int applet_base64(int argc, char **argv);
int applet_cksum(int argc, char **argv);
int applet_cmp(int argc, char **argv);
int applet_diff(int argc, char **argv);
int applet_tee(int argc, char **argv);
int applet_md5sum(int argc, char **argv);
int applet_sha1sum(int argc, char **argv);
int applet_sha256sum(int argc, char **argv);
int applet_sha512sum(int argc, char **argv);
int applet_factor(int argc, char **argv);
int applet_dd(int argc, char **argv);
int applet_shred(int argc, char **argv);
int applet_join(int argc, char **argv);
int applet_tty(int argc, char **argv);
int applet_id(int argc, char **argv);
int applet_groups(int argc, char **argv);
int applet_link(int argc, char **argv);
int applet_unlink(int argc, char **argv);
int applet_sum(int argc, char **argv);
int applet_numfmt(int argc, char **argv);
int applet_ps(int argc, char **argv);
int applet_kill(int argc, char **argv);
int applet_sleep(int argc, char **argv);
int applet_yes(int argc, char **argv);
int applet_seq(int argc, char **argv);
int applet_sh(int argc, char **argv);
int applet_timeout(int argc, char **argv);
int applet_date(int argc, char **argv);
int applet_cal(int argc, char **argv);
int applet_uptime(int argc, char **argv);
int applet_clear(int argc, char **argv);
int applet_nproc(int argc, char **argv);
int applet_arch(int argc, char **argv);
int applet_uname(int argc, char **argv);
int applet_hostname(int argc, char **argv);
int applet_whoami(int argc, char **argv);
int applet_free(int argc, char **argv);
int applet_find(int argc, char **argv);
int applet_expr(int argc, char **argv);
int applet_shuf(int argc, char **argv);
int applet_env(int argc, char **argv);
int applet_nice(int argc, char **argv);
int applet_renice(int argc, char **argv);
int applet_printenv(int argc, char **argv);
int applet_which(int argc, char **argv);
int applet_whereis(int argc, char **argv);
int applet_xargs(int argc, char **argv);
int applet_paste(int argc, char **argv);
int applet_comm(int argc, char **argv);
int applet_fmt(int argc, char **argv);
int applet_column(int argc, char **argv);
int applet_hexdump(int argc, char **argv);
int applet_bc(int argc, char **argv);
int applet_pgrep(int argc, char **argv);
int applet_pkill(int argc, char **argv);
int applet_killall(int argc, char **argv);
int applet_pidof(int argc, char **argv);
int applet_iconv(int argc, char **argv);
int applet_about(int argc, char **argv);
int applet_fortune(int argc, char **argv);
int applet_cowsay(int argc, char **argv);
int applet_guess(int argc, char **argv);
int applet_rps(int argc, char **argv);
int applet_tictactoe(int argc, char **argv);
int applet_minesweeper(int argc, char **argv);

static const applet_def g_applets[] = {
    {"man", applet_man, "show the Chinese manual page for a command"},
    {"ls", applet_ls, "list directory contents"},
    {"cat", applet_cat, "concatenate files and print"},
    {"cp", applet_cp, "copy files and directories"},
    {"mv", applet_mv, "move (rename) files"},
    {"rm", applet_rm, "remove files or directories"},
    {"mkdir", applet_mkdir, "create directories"},
    {"rmdir", applet_rmdir, "remove empty directories"},
    {"touch", applet_touch, "change file timestamps / create files"},
    {"ln", applet_ln, "create links"},
    {"chmod", applet_chmod, "change file mode bits"},
    {"chown", applet_chown, "change file owner and group"},
    {"chgrp", applet_chgrp, "change group ownership"},
    {"stat", applet_stat, "display file status"},
    {"file", applet_file, "determine file type"},
    {"readlink", applet_readlink, "print resolved symbolic links"},
    {"realpath", applet_realpath, "print the resolved path"},
    {"basename", applet_basename, "strip directory and suffix"},
    {"dirname", applet_dirname, "strip last component"},
    {"du", applet_du, "estimate file space usage"},
    {"df", applet_df, "report file system space"},
    {"tree", applet_tree, "list contents in a tree"},
    {"mktemp", applet_mktemp, "create a temporary file or directory"},
    {"truncate", applet_truncate, "shrink or extend the size of a file"},

    {"head", applet_head, "output the first part of files"},
    {"tail", applet_tail, "output the last part of files"},
    {"wc", applet_wc, "print newline, word and byte counts"},
    {"grep", applet_grep, "print lines matching a pattern"},
    {"awk", applet_awk, "pattern scanning and text processing language"},
    {"sed", applet_sed, "stream editor"},
    {"sort", applet_sort, "sort lines of text files"},
    {"uniq", applet_uniq, "report or omit repeated lines"},
    {"cut", applet_cut, "remove sections from each line"},
    {"tr", applet_tr, "translate or delete characters"},
    {"tac", applet_tac, "concatenate and print files in reverse"},
    {"rev", applet_rev, "reverse lines characterwise"},
    {"nl", applet_nl, "number lines of files"},
    {"fold", applet_fold, "wrap each input line to fit a width"},
    {"split", applet_split, "split a file into pieces"},
    {"strings", applet_strings, "print printable characters"},
    {"expand", applet_expand, "convert tabs to spaces"},
    {"unexpand", applet_unexpand, "convert spaces to tabs"},
    {"dos2unix", applet_dos2unix, "convert CRLF line endings to LF"},
    {"unix2dos", applet_unix2dos, "convert LF line endings to CRLF"},

    {"od", applet_od, "dump files in octal and other formats"},
    {"xxd", applet_xxd, "make a hexdump or do the reverse"},
    {"base64", applet_base64, "base64 encode or decode data"},
    {"cksum", applet_cksum, "checksum and count the bytes in a file"},
    {"cmp", applet_cmp, "compare two files byte by byte"},
    {"diff", applet_diff, "compare files line by line"},
    {"tee", applet_tee, "duplicate standard input"},
    {"md5sum", applet_md5sum, "compute MD5 message digest"},
    {"sha1sum", applet_sha1sum, "compute SHA1 message digest"},
    {"sha256sum", applet_sha256sum, "compute SHA256 message digest"},
    {"sha512sum", applet_sha512sum, "compute SHA512 message digest"},
    {"factor", applet_factor, "print prime factors of integers"},
    {"dd", applet_dd, "copy and convert raw blocks"},
    {"shred", applet_shred, "overwrite a file before deleting it"},
    {"join", applet_join, "join lines of two files on a common field"},
    {"tty", applet_tty, "print the terminal name"},
    {"id", applet_id, "print user and group ids (RID mapping)"},
    {"groups", applet_groups, "print group names of the current user"},
    {"link", applet_link, "create a hard link"},
    {"unlink", applet_unlink, "remove one directory entry"},
    {"sum", applet_sum, "BSD 16-bit checksum and block count"},
    {"numfmt", applet_numfmt, "reformat numbers to human readable units"},

    {"ps", applet_ps, "report process status"},
    {"kill", applet_kill, "send a signal to a process"},
    {"sleep", applet_sleep, "delay for a specified amount of time"},
    {"yes", applet_yes, "output a string repeatedly"},
    {"seq", applet_seq, "print a sequence of numbers"},
    {"timeout", applet_timeout, "run a command with a time limit"},
    {"date", applet_date, "display the current date and time"},
    {"cal", applet_cal, "display a calendar"},
    {"uptime", applet_uptime, "tell how long the system has been running"},
    {"clear", applet_clear, "clear the terminal screen"},
    {"nproc", applet_nproc, "print the number of processing units"},
    {"arch", applet_arch, "print machine architecture"},
    {"uname", applet_uname, "print system information"},
    {"hostname", applet_hostname, "show the system host name"},
    {"whoami", applet_whoami, "print effective user name"},
    {"free", applet_free, "display amount of free memory"},
    {"find", applet_find, "search for files in a directory tree"},
    {"expr", applet_expr, "evaluate expressions"},
    {"shuf", applet_shuf, "generate random permutations"},
    {"env", applet_env, "run a program in a modified environment"},
    {"nice", applet_nice, "run a program with modified scheduling priority"},
    {"renice", applet_renice, "alter priority of running processes"},
    {"printenv", applet_printenv, "print all or part of the environment"},
    {"which", applet_which, "locate a command"},
    {"whereis", applet_whereis, "locate the binary and source for a command"},
    {"sh", applet_sh, "run a shell script in a subshell"},

    /* text shaping and shell glue */
    {"xargs", applet_xargs, "build and execute command lines from standard input"},
    {"paste", applet_paste, "merge lines of files"},
    {"comm", applet_comm, "compare two sorted files line by line"},
    {"fmt", applet_fmt, "reflow text to a given width"},
    {"column", applet_column, "columnate lists"},
    {"hexdump", applet_hexdump, "display file contents in hexadecimal"},

    /* calculators and process lookups */
    {"bc", applet_bc, "arbitrary precision calculator (decimal long double)"},
    {"pgrep", applet_pgrep, "look up processes by name pattern"},
    {"pkill", applet_pkill, "terminate processes by name pattern"},
    {"killall", applet_killall, "terminate processes by exact name"},
    {"pidof", applet_pidof, "print the pid of a named process"},
    {"iconv", applet_iconv, "convert text between encodings"},

    /* about and fun */
    {"about", applet_about, "show information about WinShell"},
    {"fortune", applet_fortune, "print a random quote"},
    {"cowsay", applet_cowsay, "make an ASCII cow say something"},
    {"guess", applet_guess, "guess a number"},
    {"rps", applet_rps, "play rock-paper-scissors"},
    {"tictactoe", applet_tictactoe, "play tic-tac-toe against the computer"},
    {"minesweeper", applet_minesweeper, "play a small minesweeper game"},

    {NULL, NULL, NULL},
};

/* 线性查找：表按功能分组而非字母序，约一百项的开销可以忽略。未命中返回
 * NULL，调用方据此给出 127 与“command not found”。
 */
const applet_def *applet_lookup(const char *name) {
    if (!name) return NULL;
    for (size_t i = 0; g_applets[i].name; i++)
        if (strcmp(g_applets[i].name, name) == 0) return &g_applets[i];
    return NULL;
}

const applet_def *applet_table(size_t *count) {
    size_t n = 0;
    while (g_applets[n].name) n++;
    if (count) *count = n;
    return g_applets;
}
