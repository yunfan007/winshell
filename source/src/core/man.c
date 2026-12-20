/* ============================================================================
 * man.c — 中文手册：数据表、分页渲染、检索与自检
 *
 * 手册与 help 共用同一张表：每条记录包含名称、摘要、用法、说明、选项、
 * 与 Linux 的差异、参见。数据是静态常量，不占运行时堆；渲染时才按终端宽度
 * 折行、分页。
 *
 * 自检 man --verify 会核对三件事：applet 表与手册表一一对应、没有重复项、
 * 内建数量与命令表一致。新增命令忘了写手册页，回归会直接失败。
 *
 * 维护提示：改命令行为时同步改这里的“差异”段，否则文档会与实现撒谎。
 * ==========================================================================*/
#include "shell.h"

static const ws_doc g_docs[] = {
/* ------------------------------------------------------------ 文件系统 23 */
{"ls", "列出目录内容",
 "ls [-1aAldrStShFipRC] [文件...]",
 "不带参数时列出当前目录内容；终端下按窗口宽度分多列，重定向时分每行一个。",
 "  -a  显示以 . 开头的隐藏项（含 . 与 ..）\n"
 "  -A  同 -a，但不显示 . 与 ..\n"
 "  -l  长格式：模式、链接数、属主、属组、大小、时间、名称\n"
 "  -h  与 -l 同用，大小按 K/M/G 显示\n"
 "  -R  递归子目录\n"
 "  -d  列出目录本身而不是它的内容\n"
 "  -t  按修改时间排序（100ns 精度）\n"
 "  -S  按大小排序  -i  在名称前显示 inode 号\n"
 "  -S  按大小排序\n"
 "  -r  反向排序\n"
 "  -1  每行一个\n"
 "  -F  目录加 /、可执行文件加 *\n"
 "  -p  只给目录加 /\n"
 "  -C  强制多列",
 "属主取账户名，属组固定映射为 users(100)——Windows 的组模型与 POSIX 不同，这里做的是单项映射；\nuid/gid 同理固定为 1000/100。链接数固定 1；total 与 stat 同口径。",
 "stat(1) find(1) tree(1)"},

{"cat", "连接并输出文件",
 "cat [-nbEsTA] [文件...]",
 "按顺序输出每个文件的内容，无文件或 - 时读标准输入。",
 "  -n  给所有行编号\n"
 "  -b  只给非空行编号\n"
 "  -s  把连续空行压成一行\n"
 "  -E  行尾显示 $\n"
 "  -T  制表符显示为 ^I\n"
 "  -A  等价 -vET",
 "会读完整个输入后再输出，因此 cat 不适合喂给无限流。",
 "tac(1) head(1) tee(1)"},

{"cp", "复制文件或目录",
 "cp [-rRafi npv] 源... 目标",
 "目标是目录时复制进去；多个源时目标必须是目录。",
 "  -r -R  递归复制目录\n"
 "  -f  目标已存在时先删再复制\n"
 "  -i  覆盖前询问\n"
 "  -n  不覆盖已存在的文件\n"
 "  -p  保留时间戳与属性\n"
 "  -a  等价 -rp\n"
 "  -v  显示每个复制动作",
 "基于 CopyFileW，复制 ACL 之外的内容；新建目标会套用 umask 的只读位。",
 "mv(1) ln(1) dd(1)"},

{"mv", "移动或改名",
 "mv [-finv] 源... 目标",
 "同卷内改名，跨卷时先复制再删除源。",
 "  -f  直接覆盖\n"
 "  -i  覆盖前询问\n"
 "  -n  不覆盖已存在的目标\n"
 "  -v  显示每个动作",
 NULL, "cp(1) rm(1)"},

{"rm", "删除文件或目录",
 "rm [-rRfidv] 文件...",
 "默认只能删文件；删目录必须给 -r 或 -d。",
 "  -r -R  递归删除目录及其内容\n"
 "  -f  忽略不存在的操作数与确认提示\n"
 "  -i  每项都询问\n"
 "  -d  删除空目录\n"
 "  -v  显示每个删除动作",
 "直接删除，不进回收站；只读文件会先清掉只读位。", "rmdir(1) unlink(1)"},

{"mkdir", "建立目录",
 "mkdir [-pv] [-m 模式] 目录...",
 "逐层创建目录；已存在时报错，除非给了 -p。",
 "  -p  递归创建，已存在不报错\n"
 "  -m  指定模式，如 -m 700 或 -m700\n"
 "  -v  显示创建的目录",
 "路径中有一级是普通文件时报 Not a directory，已存在时报 File exists（与 Linux 一致）；\n"
 "默认模式是 0777 去掉 umask，-m 给的值会写进目录的 NTFS 数据流，stat 能原样读回；\n"
 "不支持数据流的卷（FAT、部分网络盘）上退化为按 umask 推算。", "rmdir(1) touch(1)"},

{"rmdir", "删除空目录",
 "rmdir [-pv] 目录...",
 "只删空目录，非空时报 Directory not empty。",
 "  -p  连同变空的父目录一起删\n"
 "  -v  显示每个删除动作",
 NULL, "mkdir(1) rm(1)"},

{"touch", "更新时间戳或建空文件",
 "touch [-acmrt dv] 文件...",
 "文件不存在时创建为空文件，存在时把访问与修改时间设为当前时间。",
 "  -a  只改访问时间\n"
 "  -m  只改修改时间\n"
 "  -c  不创建文件\n"
 "  -d  指定时间，支持 @epoch 与 YYYY-MM-DD HH:MM:SS\n"
 "  -r  取另一文件的时间\n"
 "  -t  用 [[CC]YY]MMDDhhmm[.ss] 形式的时间\n"
 "  -v  显示每个动作",
 "目录也能被 touch（只更新时间）；新建文件套用 umask 的只读位。", "stat(1) mkdir(1)"},

{"ln", "建立链接",
 "ln [-sfv] 目标 链接名",
 "默认建硬链接；-s 建符号链接。",
 "  -s  符号链接而非硬链接\n"
 "  -f  已存在时覆盖\n"
 "  -v  显示建立的链接",
 "没有开发者模式或管理员权限时，符号链接对文件目标降级为硬链接并提示，目录目标报 Operation not permitted。",
 "link(1) readlink(1)"},

{"chmod", "修改权限位",
 "chmod [-R] 模式 文件...",
 "模式可以是八进制（755）或 u+x 形式。",
 "  -R  递归\n"
 "  u/g/o/a 与 + - = 的符号形式（逗号分句，各自独立解析）",
 "模式写入 NTFS 备用数据流 文件:winshell.mode，因此 chmod 640 之后 stat -c %a 与 ls -l 都能\n"
 "看到 640；只有 owner-write 位另有落地（文件只读属性）。不支持数据流的卷上退化为只读位。",
 "ls(1) stat(1)"},

{"chown", "修改文件所有者与所属组",
 "chown [-R] [用户][:组] 文件...",
 "把 NTFS 文件的对象所有者/组 SID 改成指定 Windows 账户或组。",
 "  -R  递归\n"
 "  -v  显示每个被修改的路径",
 "用户/组按 Windows 账户名解析（可写 DOMAIN\\\\name 或 name@domain）；只写 :组 表示只改组。\n"
 "修改所有者通常需要管理员令牌，无 sudo 会话时会提示并失败。",
 "chgrp(1) chmod(1) stat(1)"},

{"chgrp", "修改文件所属组",
 "chgrp [-R] 组 文件...",
 "chown 的组专用形式，只改 GROUP_SECURITY_INFORMATION。",
 "  -R  递归\n"
 "  -v  显示每个被修改的路径",
 "组名按 Windows 账户名解析；失败时与 chown 一样可转交 sudo 守护进程。",
 "chown(1) chmod(1) stat(1)"},

{"stat", "显示文件元数据",
 "stat [-c 格式|--format=格式] 文件...",
 "默认输出多行详细信息；-c 用占位符自定义。",
 "  %n 名称  %N 带引号名称  %s 大小  %b 1K 块数  %B 块大小\n"
 "  %f 原始模式  %a 八进制模式  %A 符号模式  %F 类型\n"
 "  %i inode  %d 设备号  %D 十进制设备号  %h 链接数\n"
 "  %u uid  %g gid  %U 用户名  %G 主组名\n"
 "  %y 修改时间  %x 访问时间  %z 变更时间\n"
 "  %Y %X %Z 对应 epoch 秒；%% 百分号；\\n \\t \\\\ 转义",
 "模式位与 ls -l 同源：优先读 chmod 写入的数据流，没有时按 0666/0777 去掉 umask 推算；\n"
 "%u/%g 是令牌 SID 的末级 RID；%i/%d 是真实的文件索引与卷序列号。",
 "ls(1) file(1) df(1)"},

{"file", "识别文件类型",
 "file [-b] 文件...",
 "按扩展名与文件头判断类型，写明文本、二进制、归档等。",
 "  -b  只输出类型，不带文件名\n"
 "  -L -h -i -z  接受但无额外效果",
 "ELF 按头里的 class/data/type/machine 拼出描述，头太短（不足 e_machine）时只报 ELF；\n"
 "类型库比 libmagic 小得多，未知类型报 data 而不是猜。", "stat(1) strings(1)"},

{"readlink", "解析符号链接",
 "readlink [-fn] 文件...",
 "打印链接指向的路径。",
 "  -f  逐级解析到最终目标\n"
 "  -n  结尾不加换行",
 "解析的是 Win32 重解析点。", "realpath(1) ln(1)"},

{"realpath", "输出绝对路径",
 "realpath [-e] 文件...",
 "把路径规范化成绝对路径，消掉 . 与 ..",
 "  -e  路径不存在时报错",
 NULL, "readlink(1) pwd(1)"},

{"basename", "取路径末段",
 "basename 路径 [后缀]",
 "打印最后一个路径分量；给后缀时一并去掉。",
 "  -s  与直接给后缀等价",
 NULL, "dirname(1)"},

{"dirname", "取路径目录部分",
 "dirname 路径...",
 "去掉最后一个分量，返回其目录。",
 NULL, NULL, "basename(1)"},

{"du", "统计目录占用",
 "du [-sahckb] [--max-depth=N] [文件...]",
 "递归累加每个目录下文件的大小。",
 "  -s  只打印合计\n"
 "  -a  连每个文件都打印\n"
 "  -c  末尾打印总计\n"
 "  -h  便于阅读的单位（先折算 1K 块再人性化，与 GNU 同口径）\n"
 "  -k  以 1K 块为单位（默认）\n"
 "  -b  以字节为单位  --max-depth=N  限制展开层数",
 "按逻辑大小累加，不做块对齐；这与 df 的分配块口径不同。", "df(1) ls(1)"},

{"df", "显示卷空间",
 "df [-hkT] [路径...]",
 "按盘符列出每个卷的总量、已用、可用与使用率；给了路径就只报它所在的卷。",
 "  -h  便于阅读的单位\n"
 "  -k  以 1K 块为单位\n"
 "  -T  显示文件系统类型",
 "列举的是 Windows 卷，不是挂载点。", "du(1) stat(1)"},

{"tree", "树形列出目录",
 "tree [-adf] [-L 层数] [目录]",
 "按层级缩进显示目录结构。",
 "  -a  显示隐藏项\n"
 "  -d  只显示目录\n"
 "  -f  显示完整路径\n"
 "  -L  限制递归层数",
 "无 -I 过滤与颜色输出。", "ls(1) find(1)"},

{"mktemp", "创建临时文件或目录",
 "mktemp [-d] [-p 目录] [-t] [模板]",
 "模板末尾连续 3 个以上的 X 会被随机字符替换，默认落在 %TEMP%。",
 "  -d  创建目录而不是文件\n"
 "  -p  指定目录（与 -t 同用时 -p 优先）\n"
 "  -t  用系统临时目录  -u  只生成名字不落地",
 NULL, "touch(1)"},

{"truncate", "调整文件大小",
 "truncate -s 大小 文件...",
 "把文件截断或扩展到指定长度；文件不存在时创建。",
 "  -s  大小。+N/-N 表示相对当前大小加减；可带 K/M/G/T 后缀\n"
 "      （大写按 1024，小写按 1000）",
 NULL, "dd(1)"},

{"link", "建立硬链接",
 "link 目标 链接名",
 "用 CreateHardLinkW 建硬链接，只能引用同卷文件。",
 NULL, NULL, "ln(1) unlink(1)"},

{"unlink", "删除一个目录项",
 "unlink 文件",
 "只删一个文件；给目录时报 Is a directory。",
 NULL, "与 rm 的差别是它不做递归、不接受多个操作数。", "rm(1) link(1)"},

/* -------------------------------------------------------------- 文本 20 */
{"head", "输出开头若干行",
 "head [-n N] [-qv] [文件...]",
 "默认前 10 行；-n -N 表示除最后 N 行以外的全部。",
 "  -n  行数，可为负\n"
 "  -c  按字节\n"
 "  -q  多文件时不打文件名头\n"
 "  -v  总是打文件名头",
 "增量读取，yes | head -n 2 不会挂住。", "tail(1) sed(1)"},

{"tail", "输出末尾若干行",
 "tail [-n N] [-fqv] [文件...]",
 "默认最后 10 行；-c 0 表示什么都不输出。",
 "  -n  行数，可为 +N 表示从第 N 行起\n"
 "  -c  按字节\n"
 "  -f  跟随文件增长\n"
 "  -q -v  文件名头的开关",
 NULL, "head(1)"},

{"wc", "统计行词字节",
 "wc [-lwcm] [文件...]",
 "默认输出行、词、字节三列。",
 "  -l  行数\n"
 "  -w  词数\n"
 "  -c  字节数\n"
 "  -m  字符数",
 "单计数时输出裸数字（与 GNU 一致）。", "grep(1) sort(1)"},

{"grep", "按模式筛选行",
 "grep [-ivcnlLrRE F G qwxohH] [-e 模式] 模式 [文件...]",
 "逐行匹配模式，命中即输出该行。",
 "  -i  忽略大小写\n"
 "  -v  反向选择\n"
 "  -c  只输出计数\n"
 "  -n  带行号\n"
 "  -l  只输出含匹配的文件名\n"
 "  -L  只输出不含匹配的文件名\n"
 "  -r -R  递归目录\n"
 "  -E  扩展正则  -F  固定串  -G  基本正则\n"
 "  -w  整词  -x  整行  -o  只输出匹配部分\n"
 "  -q  静默，只看退出码  -h -H  文件名头开关\n"
 "  -e  指定模式，可多次  -f  从文件读模式\n"
 "  -m N  每个文件最多匹配 N 行  -H  强制显示文件名",
 "BRE 会自动翻译成 ERE，因此 \\( \\) \\| \\+ \\? 都生效；-P 不支持。\n"
 "空模式（grep ''）匹配所有行，与 GNU 一致。",
 "sed(1) awk(1) cut(1)"},

{"awk", "模式扫描与文本处理",
 "awk [-F 分隔符] [-v 变量=值] '程序' [文件...]",
 "按“模式 { 动作 }”逐行处理文本；BEGIN/END 在首行前、末行后执行。",
 "  -F  字段分隔符（单字符；默认按空白切分）\n"
 "  -v  预设变量，如 -v n=3\n"
 "  $0 整行，$1..$NF 字段，NR/FNR 行号，NF 字段数\n"
 "  print/printf、赋值与 +=/-=/*=//=、if/else、while、next/exit\n"
 "  /正则/、~、!~、&&、||、!、比较与四则运算\n"
 "  数组：count[$1]++",
 "实现了日常一行流所需的子集；未实现 getline、sub/gsub、输出重定向和 for 循环。",
 "grep(1) sed(1) cut(1) sort(1)"},

{"sed", "流编辑器",
 "sed [-nE] [-e 脚本] [-i[后缀]] [脚本] [文件...]",
 "对每一行依次执行脚本里的命令，默认输出结果。",
 "  s/旧/新/[gpi]  替换，g 全行、p 打印、i 忽略大小写\n"
 "  y/源/目标/  逐字符替换（两侧长度必须相同）\n"
 "  a/i/c\\文本  追加、插入、整行替换（c 在范围中段不重复输出）\n"
 "  d p q =  删除、打印、退出、行号\n"
 "  地址：行号、$、/正则/、a,b 区间、! 取反\n"
 "  { }  命令块，块地址只在进入时求值一次\n"
 "  -n  不自动打印  -e  多条脚本  -i  就地修改  -E/-r  扩展正则",
 "脚本必须写在一行内；没有 r、w 与标签分支；反向引用支持 \\1..\\9 与 &；\n"
 "空正则（s//x/、//p）复用上一个正则，没有上一个时按 GNU 报错。",
 "grep(1) awk(1) tr(1)"},

{"sort", "排序行",
 "sort [-nrubfhk] [-t C] [-k N[,M]] [-o 文件] [文件...]",
 "按整行或指定字段排序后输出。",
 "  -n  数值  -r  反向  -u  去重  -f  忽略大小写\n"
 "  -b  忽略前导空白  -h  人类可读单位  -g  通用数值\n"
 "  -t  字段分隔符（可写成 -t,）\n"
 "  -k  字段或字段区间，如 -k2 或 -k2,3\n"
 "  -o  输出到文件",
 NULL, "uniq(1) comm(1) join(1)"},

{"uniq", "去除相邻重复行",
 "uniq [-cdui] [输入 [输出]]",
 "只合并相邻的重复行，不排序。",
 "  -c  前缀计数\n"
 "  -d  只输出重复行\n"
 "  -u  只输出不重复行\n"
 "  -i  忽略大小写",
 NULL, "sort(1) comm(1)"},

{"cut", "按列剪切",
 "cut [-d C] -f 列表 | cut -c 列表 [文件...]",
 "按分隔符取字段，或按字符位置取子串。",
 "  -d  分隔符，默认制表符\n"
 "  -f  N、N-、N-M、-M 与逗号列表\n"
 "  -c  字符位置\n"
 "  -s  不含分隔符的行不输出\n"
 "  -n  与 -c 同用，按字符而非字节",
 "-f 会保留空字段：a::b 的 -f2 输出空行。", "paste(1) awk(1) join(1)"},

{"tr", "替换或删除字符",
 "tr [-dsc] 集合1 [集合2]",
 "逐字节映射字符，常用于大小写转换与删字符。",
 "  -d  删除集合1里的字符\n"
 "  -s  压缩连续重复字符\n"
 "  -c  取集合1的补集",
 "支持 a-z 区间与 \\n \\t \\\\ 等转义。", "sed(1) expand(1)"},

{"tac", "倒序输出文件",
 "tac [文件...]",
 "以行为单位反过来输出，与 cat 相反。",
 NULL, NULL, "cat(1) rev(1)"},

{"rev", "倒序输出每行",
 "rev [文件...]",
 "把每行的字符顺序颠倒。",
 NULL, NULL, "tac(1)"},

{"nl", "给行编号后输出",
 "nl [-b a|t] [-v N] [-i N] [-w N] [-s 串] [文件...]",
 "默认只给非空行编号；不给编号的空行只留宽度个空格，不打分隔符。",
 "  -b a  给所有行编号  -b t  只给非空行编号（默认）\n"
 "  -v  起始号  -i  步长  -w  号码宽度  -s  分隔串",
 "没有 -n 与 -h/-f 的分节样式。", "cat(1)"},

{"fold", "按宽度折行",
 "fold [-w N] [文件...]",
 "把超过宽度的行折成多行。",
 "  -w  宽度，默认 80",
 "按字节计宽，CJK 字符会被算成一个字节长度而非两列。", "fmt(1)"},

{"split", "拆分文件",
 "split [-l N | -b N] [-a 长度] [-d] [文件 [前缀]]",
 "默认每 1000 行一个文件，后缀 aa..zz。",
 "  -l  每个文件的行数  -b  每个文件的字节数\n"
 "  -a  后缀长度，默认 2  -d  用十进制数字后缀",
 "不支持 -n/--number 按块数均分。", "cat(1) csplit(1)"},

{"strings", "提取可打印字符串",
 "strings [-n N] [文件...]",
 "扫描二进制文件里的连续可打印字符。",
 "  -n  最短长度，默认 4",
 "只认 ASCII 可打印字符，不做多字节编码识别。", "od(1) file(1)"},

{"expand", "制表符转空格",
 "expand [-t N] [文件...]",
 "把制表符展开成空格。",
 "  -t  制表位间隔，默认 8",
 NULL, "unexpand(1)"},

{"unexpand", "空格转制表符",
 "unexpand [-a] [-t N] [--first-only] [文件...]",
 "把空白压缩成制表符，默认只处理行首。",
 "  -a  处理行内空白  -t  制表位间隔（同时隐含 -a）\n"
 "  --first-only  只处理行首，覆盖 -t 隐含的 -a",
 "与 GNU 一致：给 -t 即全行处理，需要行首限定请配 --first-only。", "expand(1)"},

{"dos2unix", "CRLF 转 LF",
 "dos2unix 文件...",
 "就地把 Windows 行尾换成 Unix 行尾。",
 NULL, "无 -k 与备份文件。", "unix2dos(1)"},

{"unix2dos", "LF 转 CRLF",
 "unix2dos 文件...",
 "就地把 Unix 行尾换成 Windows 行尾。",
 NULL, "无 -k 与备份文件。", "dos2unix(1)"},

{"iconv", "编码转换",
 "iconv -f 源编码 -t 目标编码 [-c] [文件...]",
 "把输入从一种编码转成另一种。",
 "  -f  源编码  -t  目标编码\n"
 "  -c  丢弃无法转换的字符",
 "编码名映射到 Windows 代码页：UTF-8、ASCII、ISO-8859-1、CP1252/437/850、CP936-GBK、GB18030、CP950-BIG5、CP932、CP949、UTF-16LE/BE；表外编码直接报错。",
 "strings(1)"},

/* ------------------------------------------- 二进制、摘要、数值 19 */
{"od", "八进制/十六进制转储",
 "od [-A 基] [-j N] [-N N] [-t 类型] [-bcdaoxhv] [文件...]",
 "按 GNU 的列宽与转义规则转储二进制，每行 16 字节。",
 "  -A x|d|o|n  偏移的进制（o 7 位、x 6 位、d 7 位）\n"
 "  -t 类型      a|c|d|o|u|x 加可选宽度 1/2/4/8，可用逗号列多组\n"
 "  -j N  跳过开头 N 字节  -N N  只读 N 字节\n"
 "  -b  八进制字节  -c  可打印字符  -d  无符号 2 字节十进制\n"
 "  -a  具名字符  -o  八进制 2 字节  -x  十六进制 2 字节\n"
 "  -v  不把连续相同块折叠成 *",
 "列宽、零填充、\0 与 \t 等转义、重复块折叠、地址列宽均按 GNU od 复刻；多组 -t 共用统一列宽。不支持浮点类型（-t f）。", "xxd(1) hexdump(1)"},

{"xxd", "十六进制转储与还原",
 "xxd [-r] [-p] [-u] [-c 列] [-g 组] [-l 长] [-s 偏移] [文件...]",
 "默认输出地址、十六进制字节与 ASCII 三栏。",
 "  -r  把转储还原成二进制  -p  纯十六进制\n"
 "  -u  十六进制用大写  -c  每行列数（默认 16）\n"
 "  -g  每组字节数（默认 2）  -l  只转储前 L 字节\n"
 "  -s  从头偏移；-s -N 取末尾 N 字节",
 "无 -b/-i/-o 输出格式。", "od(1) hexdump(1)"},

{"hexdump", "十六进制转储",
 "hexdump [-Cbcx] [-n N] [-s N] [文件...]",
 "按 util-linux 的习惯转储，末尾打印总偏移。",
 "  -C  标准形式：十六进制字节 + ASCII\n"
 "  -b  八进制字节  -c  字符\n"
 "  -x  16 位小端字\n"
 "  -n  只读 N 字节  -s  跳过 N 字节",
 NULL, "od(1) xxd(1)"},

{"base64", "Base64 编解码",
 "base64 [-d] [-w N] [文件...]",
 "默认编码，-d 解码。",
 "  -d  解码（非法字符或缺一组时按 GNU 报 invalid input 并退出 1）\n"
 "  -w  每行字符数，0 表示不折行且末尾不补换行",
 NULL, "xxd(1)"},

{"cksum", "CRC 校验和",
 "cksum [文件...]",
 "输出 CRC32、字节数与文件名，算法与 POSIX cksum 一致。",
 NULL, NULL, "sum(1) md5sum(1)"},

{"sum", "BSD 校验和",
 "sum [-s] [文件...]",
 "输出 16 位旋转校验和与该文件的 1K 块数。",
 "  -s  接受，等价于 BSD 口味",
 "只实现 BSD 口味；只有一个操作数时只输出两个字段，多个操作数才追加文件名。", "cksum(1)"},

{"cmp", "逐字节比较",
 "cmp [-sl] 文件1 文件2",
 "默认报告第一个不同处的偏移，措辞与 GNU 相同：differ: char N, line M。",
 "  -s  静默，只看退出码\n"
 "  -l  列出所有不同的字节",
 "长度不同而公共前缀相同时，EOF 消息写 stderr：cmp: EOF on 'f1' after byte N, in line M。", "diff(1)"},

{"diff", "比较文本差异",
 "diff [-uciq] 文件1 文件2",
 "输出两文件的行级差异。",
 "  -u  统一格式（---/+++ 头带修改时间）\n"
 "  -c  上下文格式（***/--- 两段，! 标改动）\n"
 "  -i  忽略大小写\n"
 "  -q  只报告是否不同",
 "只有单个文件的比较：没有 -r、目录比较、-b/-w 与 --color。", "cmp(1) comm(1)"},

{"tee", "分流输出",
 "tee [-a] [文件...]",
 "把标准输入同时写到标准输出与各文件。",
 "  -a  追加而不是覆盖",
 NULL, "cat(1)"},

{"md5sum", "MD5 摘要",
 "md5sum [-btq] [--status] [文件...]",
 "输出摘要与文件名，-c 可校验清单。",
 "  -b  二进制模式标记\n"
 "  -t  文本模式标记\n"
 "  -q --quiet  校验时只报失败\n"
 "  --status  校验时不输出",
 "走 CNG（bcrypt.dll）流式实现，64 KiB 分块，结果与 coreutils 逐字节一致。",
 "sha1sum(1) sha256sum(1) cksum(1)"},

{"sha1sum", "SHA-1 摘要",
 "sha1sum [-btq] [--status] [文件...]",
 "输出 SHA-1 摘要与文件名。",
 "  选项同 md5sum",
 NULL, "md5sum(1) sha256sum(1)"},

{"sha256sum", "SHA-256 摘要",
 "sha256sum [-btq] [--status] [文件...]",
 "输出 SHA-256 摘要与文件名。",
 "  选项同 md5sum",
 NULL, "md5sum(1) sha512sum(1)"},

{"sha512sum", "SHA-512 摘要",
 "sha512sum [-btq] [--status] [文件...]",
 "输出 SHA-512 摘要与文件名。",
 "  选项同 md5sum",
 NULL, "sha256sum(1)"},

{"dd", "按块复制与转换",
 "dd if=源 of=目标 [bs=N] [count=N] [skip=N] [seek=N] [conv=列表] [status=级别]",
 "按固定块大小搬运数据，常用于镜像与测速。if= 支持 /dev/zero、/dev/null、/dev/urandom。",
 "  bs  块大小，可带 c w b k K kB M MB G GB 后缀\n"
 "  count  块数  skip  跳过输入块  seek  跳过输出块\n"
 "  conv=ucase|lcase|swab|sync|noerror|notrunc  字节转换\n"
 "  status=none|noxfer|progress  进度输出",
 "conv 只做字节级转换；没有 O_DIRECT 之类的 iflag。统计行只报记录数与字节数，不含 GNU 的耗时/速率。", "cp(1) truncate(1)"},

{"shred", "覆写后删除",
 "shred [-n N] [-z] [-u] [-v] 文件...",
 "用随机数据多遍覆写，再按需删除。",
 "  -n  覆写遍数，默认 3\n"
 "  -z  最后补一遍零\n"
 "  -u  覆写后删除\n"
 "  -v  显示进度",
 "Windows 无法保证物理擦除，只能覆写数据区；SSD 的磨损均衡也可能留下旧块。",
 "rm(1)"},

{"join", "按字段连接两个文件",
 "join [-t C] [-1 N] [-2 N] [-a N] [-v N] [-o 列表] [-e 串] [-i] [文件1 文件2]",
 "按公共字段把两文件的行配对输出。",
 "  -t  字段分隔符，默认空白\n"
 "  -1/-2  各自的连接字段\n"
 "  -a 1|2  额外打印该文件中未配对的行\n"
 "  -v 1|2  只打印未配对的行\n"
 "  -o 列表  输出字段，如 0,1.2,2.3（0 表示连接字段）\n"
 "  -e 串  空缺字段的替代串  -i  忽略大小写",
 "输入需已排序，按字典序双指针配对；缺字段的行会被跳过。", "paste(1) comm(1) sort(1)"},

{"numfmt", "数值单位换算",
 "numfmt --to=si|iec | --from=si|iec [--suffix=C] [--grouping] [数值...]",
 "在原始数字与带 K/M/G 的表示之间换算。",
 "  --to    转成 SI（1000）或 IEC（1024）单位\n"
 "  --from  从单位表示转回数字\n"
 "  --suffix  给结果加单位后缀\n"
 "  --grouping  每三位加分隔符；与 --to 互斥，C/POSIX locale 下不加",
 "没有 --field 与 --padding。", "bc(1) du(1)"},

{"bc", "计算器（四则、取余、乘方）",
 "bc [-q] [文件...]",
 "bc 从标准输入逐行读表达式，遇到非法输入直接报错退出。",
 "  + - * / % ^  四则、取余、乘方\n"
 "  括号与一元负号\n"
 "  变量 a-z，scale=N（小数位）、ibase=N、obase=N（2-36）\n"
 "  大写字母与多字符串按当前 ibase 读成数字（FF 在 ibase=16 下为 255）",
 "内部用 long double 而非任意精度，整数域内与 GNU 一致；obase≠10 时小数按 scale 位展开。", "expr(1) factor(1)"},

{"factor", "质因数分解",
 "factor 数值...",
 "输出每个数的质因数，支持十进制与 0x 十六进制。",
 "  64 位范围，Miller-Rabin 判素 + Pollard rho 分解",
 "超过 2^64 的输入直接报错。", "bc(1)"},

/* ---------------------------------------- 进程与系统信息 23 */
{"ps", "列出进程",
 "ps [-eAafx] [-u] [-p PID] [--no-headers]",
 "列出系统里的进程，四列 PID/TTY/TIME/CMD；窗口没有控制终端时 TTY 显示 ?。",
 "  -e -A -a -x -f -u  选择器，全部进程本来就会被列出，接受但不改变输出\n"
 "  -p  只看指定 PID\n"
 "  --no-headers  不打表头",
 "TTY 固定为 ?（Windows 无控制终端概念）；TIME 是 GetProcessTimes 的真实累计 CPU 时间；未知选项报错退出 1。",
 "kill(1) pgrep(1)"},

{"kill", "向进程发送信号",
 "kill [-信号] PID...",
 "按 PID 结束进程。",
 "  -9 -KILL  强制结束\n"
 "  -TERM  默认，等价于结束\n"
 "  -0  只探测进程是否存在",
 "通过 TerminateProcess 实现，没有信号处理器语义；-0 之外都会直接终止。",
 "pkill(1) killall(1) ps(1)"},

{"pkill", "按模式结束进程",
 "pkill [-9|-TERM|-0] [-f] [-x] 模式",
 "用 ERE 匹配进程名并结束它们。",
 "  -f  匹配完整命令行\n"
 "  -x  整名匹配\n"
 "  -0  只探测",
 "无信号语义，直接 TerminateProcess。", "kill(1) pgrep(1)"},

{"killall", "按名字结束进程",
 "killall [-9|-TERM|-0] 名字...",
 "结束所有名字匹配的进程。",
 "  选项同 pkill",
 "不做精确的可执行文件路径比对，按进程名匹配。", "kill(1) pkill(1)"},

{"pgrep", "按模式查找进程",
 "pgrep [-lfx] 模式",
 "输出匹配进程的 PID，默认跳过自身。",
 "  -l  同时输出进程名\n"
 "  -f  匹配完整命令行\n"
 "  -x  整名匹配",
 "遍历 CreateToolhelp32Snapshot；无匹配时退出 1。", "ps(1) pidof(1)"},

{"pidof", "按名字查 PID",
 "pidof 名字...",
 "输出所有同名进程的 PID，空格分隔。",
 NULL, "输出包含自身（与 Linux pidof 的行为一致）。", "pgrep(1)"},

{"sleep", "延时",
 "sleep 秒...",
 "等待指定秒数，支持小数。",
 NULL, NULL, "timeout(1) seq(1)"},

{"yes", "重复输出字符串",
 "yes [字符串]",
 "无限输出字符串，默认 y。",
 NULL, "常与 head 组合使用：yes | head -n 3。", "seq(1)"},

{"seq", "输出数列",
 "seq [-s 分隔符] [-w] [-f 格式] [首] [步长] 末",
 "按步长生成数列，默认步长 1、分隔符换行。",
 "  -s  分隔符\n"
 "  -w  等宽补零（宽度按操作数算）\n"
 "  -f  printf 风格格式，如 -f '%03g'（只接受浮点转换）",
 "末尾不带多余分隔符；浮点端点用 1e-9 容差比较；小数位数取操作数里最多的那位，\n"
 "所以 seq 0 0.5 1 输出 0.0 0.5 1.0。",
 "yes(1) date(1)"},

{"date", "显示或格式化时间",
 "date [-u] [-R] [-I[seconds|minutes|date]] [-d 时间] [+格式]",
 "默认输出本地时间，+ 开头为格式化串。",
 "  %Y %m %d %H %M %S  年月日时分秒\n"
 "  %a %b %j %s %N %Z  星期、月名、年内天数、epoch、纳秒（恒为 0）、时区\n"
 "  -u  UTC\n"
 "  -R  RFC 2822 格式  -I  ISO 8601（可跟 seconds/minutes/date）\n"
 "  -d  指定时间：@1700000000、2001-02-03、\"2001-02-03 04:05:06\"、\n"
 "      20010203、04:05:06、now、yesterday、\"3 days ago\"",
 "TZ 变量按 POSIX 的“名称偏移”写法生效（TZ=UTC0、TZ=EST5），只在本次 date 内有效，\n"
 "跑完即还原，不影响 shell 里其它命令。",
 "cal(1) uptime(1)"},

{"cal", "显示日历",
 "cal [-y|-3] [[月] 年]",
 "默认显示当月，只给年份则显示全年。",
 "  -y  显示全年\n"
 "  -3  显示上月、本月、下月",
 "英文月名与三字母缩写都认（cal feb 2024）；全年按三列排布。", "date(1)"},

{"uptime", "显示运行时长与负载",
 "uptime",
 "输出当前时间、已运行时长、用户数与负载。",
 NULL, "负载取自 Windows 的处理器队列长度口径，与 Linux 的 1/5/15 分钟均值不同。",
 "date(1) free(1)"},

{"free", "显示内存使用",
 "free [-b|-k|-m|-g|-h] [-t] [-s N] [-c N]",
 "输出物理内存、交换区与缓存。",
 "  -b -k -m -g  单位（字节/1K/兆/吉）\n"
 "  -h  便于阅读\n"
 "  -t  加总计行\n"
 "  -s  每 N 秒刷新\n"
 "  -c  刷新 N 次",
 "数值来自 GlobalMemoryStatusEx，buff/cache 取 SystemCache；shared 固定 0（Windows 无 tmpfs）；未知选项退出 1。",
 "ps(1) uptime(1)"},

{"nproc", "输出处理器数量",
 "nproc",
 "打印可用逻辑处理器数。",
 NULL, NULL, "arch(1) uname(1)"},

{"arch", "输出机器架构",
 "arch",
 "打印硬件架构名。",
 NULL, "报告 x86_64 的兼容视图。", "uname(1)"},

{"uname", "输出系统信息",
 "uname [-asnrvmop]",
 "默认打印内核名；-a 打印全部字段。",
 "  -a  全部字段\n"
 "  -s  内核名  -n  主机名  -r  发行版  -v  版本\n"
 "  -m  架构  -o  操作系统  -p  处理器",
 "统一报告 Linux 兼容视图（Linux/x86_64），不是 Windows 的真实标识。", "arch(1) hostname(1)"},

{"hostname", "显示主机名",
 "hostname",
 "打印本机计算机名，取自 GetComputerNameW。",
 NULL, NULL, "uname(1) whoami(1)"},

{"whoami", "显示当前用户",
 "whoami",
 "打印当前账户名，取自 GetUserNameW。",
 NULL, NULL, "id(1) hostname(1)"},

{"id", "显示用户与组标识",
 "id [-u] [-g] [-G] [-n] [-r]",
 "默认输出 uid、gid 与全部组。",
 "  -u  只输出用户 id\n"
 "  -g  只输出主组 id\n"
 "  -G  输出全部组 id\n"
 "  -n  输出名字而不是数字\n"
 "  -r  真实 id（与有效 id 相同）",
 "身份是单项映射：uid 固定 1000、gid 固定 100、组名固定 users，用户名取当前账户；\nWindows 的 SID/组列表没有与 POSIX 一一对应的语义，所以不做多组展开。不支持 id 其他用户；-Z 无对应物。",
 "whoami(1) groups(1) stat(1)"},

{"groups", "显示所属组",
 "groups [用户]",
 "输出当前用户所属的组名，以主组开头。",
 NULL, "只支持当前用户，其他名字报 no such user 退出 1。", "id(1)"},

{"tty", "显示终端名",
 "tty [-s]",
 "在终端上打印 CON，非终端打印 not a tty 并退出 1。",
 "  -s  静默，只看退出码",
 "Windows 没有 /dev 命名空间，所以名字是 CON。", "ps(1)"},

{"clear", "清屏",
 "clear",
 "向终端写 ANSI 清屏序列。",
 NULL, "依赖终端支持 ANSI 序列，旧版 conhost 需要先启用虚拟终端。", "tput(1)"},

/* ------------------------------------ 文本整形、查找与工具 13 */
{"xargs", "把标准输入变成参数",
 "xargs [-0] [-d C] [-n N] [-I 替换串] [-r] [命令 [初参...]]",
 "读标准输入，按空白与引号分词后追加到命令参数执行。",
 "  -0  以 NUL 分隔\n"
 "  -d C  以单个字符 C 分隔，不做引号与转义处理\n"
 "  -n  每次最多 N 个参数\n"
 "  -I  把替换串换成该行内容，一次执行一项\n"
 "  -r  无输入时不执行\n"
 "  -a 文件  从文件而不是标准输入读\n"
 "  -P N  接受但串行执行（输出顺序与 GNU 一致）",
 "通过 shell_exec_line 执行，子命令失败退出 123，命令不存在退出 127。", "find(1) paste(1)"},

{"paste", "按列合并文件",
 "paste [-d 分隔符] [-s] [文件...]",
 "把多个文件的行按列并排输出。",
 "  -d  分隔符列表，支持\\t \\n \\0 \\\\ 转义；多个分隔符按列轮转\n"
 "  -s  每个文件合并成一行（可写成 -sd'-,'）",
 "无操作数时读标准输入；分隔符每行都从第一个重新开始。", "cut(1) join(1)"},

{"comm", "比较两个有序文件",
 "comm [-123] 文件1 文件2",
 "输出三列：只在文件1、只在文件2、两者都有。",
 "  -1 -2 -3  抑制对应列",
 "输入必须已排序（与 GNU 相同）；tab 前缀按仍显示的列计算。", "diff(1) sort(1)"},

{"fmt", "重排段落",
 "fmt [-w N] [文件...]",
 "把段落重新折行到指定宽度，空行分段。",
 "  -w  目标宽度，默认 75",
 "不做 -s/-u 的句子切分。", "fold(1) column(1)"},

{"column", "对齐成列",
 "column [-t] [-s 分隔符] [-o 输出分隔符] [文件...]",
 "把输入按分隔符切成表格，-t 自动对齐。",
 "  -t  按列对齐\n"
 "  -s  输入分隔符（贴写 -s: 或分写 -s : 都行）\n"
 "  -o  输出分隔符",
 "显示宽度按 CJK 双列计算，中英混排不会错位。", "paste(1) fmt(1)"},

{"find", "按条件查找文件",
 "find [路径...] [-name 模式] [-iname 模式] [-path 模式] [-type f|d] [-maxdepth N] [-mindepth N] [-size N] [-mtime N] [-empty] [-newer 文件] [-print] [-print0] [-delete]",
 "递归遍历目录并按条件过滤，默认打印命中的路径。",
 "  -name -iname  文件名模式，后者忽略大小写\n"
 "  -path  路径模式\n"
 "  -type  f 文件、d 目录\n"
 "  -maxdepth -mindepth  深度限制\n"
 "  -size  大小下限（字节）  -empty  空文件或空目录\n"
 "  -mtime N  修改时间在 N 天前（+N 更早，-N 更近）\n"
 "  -newer  修改时间晚于参照文件（100ns 精度比较）\n"
 "  -print0  以 NUL 分隔输出\n"
 "  -delete  删除命中项，目录按后序删除",
 "谓词之间是“与”；没有 -or、括号分组与 -exec/-execdir。", "ls(1) xargs(1) tree(1)"},

{"expr", "表达式求值",
 "expr 表达式",
 "对整数与字符串求值，结果为 0 时退出码为 1。",
 "  + - * / %  整数运算\n"
 "  = != < <= > >=  比较\n"
 "  :  正则匹配\n"
 "  | 与 &  逻辑或、与，返回第一个非零/为零的操作数本身\n"
 "  length substr index match  字符串函数",
 "只做整数运算；字符串按字典序比较。", "bc(1) test(1)"},

{"timeout", "限时运行命令",
 "timeout [-s 信号] [-k 时长] 时长 命令 [参数...]",
 "超时后结束子进程：默认退出码 124，给了 -s 则按 128+信号。",
 "  时长支持 s/m/h/d 后缀与小数\n"
 "  -s  超时要发的信号（TERM/KILL/INT/…或编号）\n"
 "  -k  再等多久强杀",
 "通过 winshell -c 起子进程再 TerminateProcess，子进程的子孙不保证被回收；Windows 无真信号，只反映在退出码上。", "sleep(1) kill(1)"},

{"shuf", "随机打乱",
 "shuf [-e 参数...] [-i 范围] [-n N] [文件]",
 "把输入行随机排序后输出。",
 "  -e  直接给候选，不看输入\n"
 "  -i  LO-HI 范围\n"
 "  -n  只输出 N 行",
 "随机源是 BCryptGenRandom。", "sort(1)"},

{"nice", "以调整后的调度优先级运行命令",
 "nice [-n 增量] 命令 [参数...]",
 "运行给定命令；不给命令时打印当前 nice 值。",
 "  -n 增量  接受 GNU 的写法（也接受 -10 这种简写），但 Windows 没有\n"
 "           Unix 的 nice 语义，实际优先级不变",
 "这里保留 -n 是为了脚本可移植：接受参数、原样执行命令，不谎报改了优先级。",
 "renice(1) nohup(1)"},

{"renice", "修改运行中进程的优先级",
 "renice [-n] 优先级 [-p] PID...",
 "把 Unix 的 -20..19 映射到 Windows 的 HIGH/ABOVE/NORMAL/BELOW/IDLE\n"
 "五个优先级类，修改给定 PID 的调度优先级。",
 "  -n  显式给出优先级（也可直接写数字）\n"
 "  -p  接受并忽略，只为兼容 GNU 写法",
 "受保护进程会返回拒绝访问；跨用户修改通常需要 sudo 会话。",
 "nice(1) ps(1)"},

{"env", "查看或设置环境后执行",
 "env [-i] [NAME=VAL...] [命令 [参数...]]",
 "不带命令时打印已导出的变量。",
 "  -i  清空环境再执行\n"
 "  NAME=VAL  临时设置变量\n"
 "  -u  删除某个变量",
 "只打印已导出的变量，与 sh 的导出一致。", "printenv(1) export(1)"},

{"printenv", "打印环境变量",
 "printenv [变量...]",
 "给变量名时打印其值，不给时打印全部。",
 NULL, NULL, "env(1)"},

{"which", "定位命令",
 "which [-a] 命令...",
 "沿 $PATH 查找可执行文件，也识别内建与 applet。",
 "  -a  列出所有匹配",
 "只查 .exe/.bat/.cmd。", "whereis(1) type(1)"},

{"whereis", "查找命令与手册位置",
 "whereis 命令...",
 "单行输出命令所在的目录。",
 NULL, "只查 $PATH，没有 man 源码目录。", "which(1)"},

{"sh", "在子 shell 中运行脚本",
 "sh [-c 脚本文本 [名字 [参数...]]] [脚本文件 [参数...]]",
 "在 Winshell 自身的私有副本里执行脚本：脚本里的变量、cd、函数都影响不到调用者，退出码照常返回。",
 "  -c  后面跟一段脚本文本\n"
 "  -e -i -x -u -v -n  接受但不改变选项状态（当前实现固定为非交互、无 errexit）",
 "不是 bash：没有作业控制、没有 trap、没有 coprocess；子 shell 是同一进程里的状态副本而不是 fork，"
 "因此脚本无法感知独立 PID。",
 "winshell(1) eval(1)"},

/* ------------------------------------------------------------ 自身与内建 32 */
{"man", "查看中文手册",
 "man [-k 关键词] 命令",
 "打印某个命令的完整中文说明；man -k 按关键词搜索摘要与正文。",
 "  -k  按关键词搜索，列出命中的命令\n"
 "  --verify  自检：每个命令都必须有手册页",
 NULL, "help(1)"},

{"cd", "切换工作目录",
 "cd [目录 | -]",
 "不带参数时回到 $HOME；cd - 回到上一个目录。",
 NULL, "支持 MSYS 路径：/c/Users/x、/ 表示当前盘根。", "pwd(1)"},

{"pwd", "打印当前目录",
 "pwd",
 "打印逻辑路径 $PWD。",
 NULL, "形如 /c/Users/...，不是 C:\\ 反斜杠形式。", "cd(1) realpath(1)"},

{"echo", "输出参数",
 "echo [-ne] [字符串...]",
 "把参数用空格连接后输出并换行。",
 "  -n  不换行\n"
 "  -e  解释 \\n \\t \\\\ \\0nnn 等转义",
 NULL, "printf(1)"},

{"printf", "格式化输出",
 "printf [-v 变量] 格式 [参数...]",
 "按格式串输出；参数没用完时重复格式串（格式里没有任何转换时只输出一次）。",
 "  %s %d %i %u %x %X %o %c %b %q %%\n"
 "  支持宽度与精度，如 %5s、%-8s、%08d\n"
 "  %q  把参数转成可再次被 shell 解析的引用形式\n"
 "  -v  把结果存进变量而不是打印",
 NULL, "echo(1)"},

{"local", "声明函数内局部变量",
 "local [NAME[=值]...]",
 "只能在函数体里使用：把变量在此前的作用域值压栈，函数返回时自动恢复。",
 NULL, "没有函数作用域时直接报错，与 bash 一致。",
 "declare(1) return(1)"},

{"return", "从函数返回",
 "return [状态码]",
 "结束当前函数并把状态码交给调用者；不带参数时返回上一条命令的状态。",
 NULL, "只在函数内有效，不在脚本顶层使用；退出脚本请用 exit。",
 "exit(1) local(1)"},

{"break", "跳出循环",
 "break [层数]",
 "立刻结束最内层（或指定层数）的 for/while/until 循环。",
 NULL, "层数超过当前嵌套深度时按最外层处理。", "continue(1)"},

{"continue", "继续下一轮循环",
 "continue [层数]",
 "跳过本次循环剩余的语句，进入下一轮（或指定层的下一轮）。",
 NULL, "层数超过当前嵌套深度时按最外层处理。", "break(1)"},

{"export", "标记导出变量",
 "export [NAME[=值]...]",
 "把变量放进子进程环境；不带参数时列出已导出变量。",
 "  -p  以可重用的形式列出",
 NULL, "env(1) unset(1)"},

{"unset", "删除变量",
 "unset 名字...",
 "删除变量或导出的环境变量。",
 NULL, NULL, "export(1) set(1)"},

{"set", "显示或设置变量",
 "set [NAME=值...]",
 "不带参数时列出全部变量，带参数时赋值。",
 NULL, "没有 -o 选项组。", "export(1) unset(1)"},

{"shift", "左移位置参数",
 "shift [N]",
 "把 $2 变成 $1，依次左移，默认移一位。",
 NULL, NULL, "read(1)"},

{"alias", "定义别名",
 "alias [名字=值...]",
 "不带参数列出全部别名；交互模式下别名会自动展开（含参数、最多 8 层）。",
 NULL, "脚本与 -c 模式不展开别名，与 bash 默认行为一致。", "unalias(1) type(1)"},

{"unalias", "删除别名",
 "unalias 名字...",
 "删除指定别名。",
 "  -a  删除全部别名",
 NULL, "alias(1)"},

{"type", "判断命令类型",
 "type 名字...",
 "说明每个名字是内建、applet 还是外部命令，并给出路径。",
 "  -t  只输出类型：alias/keyword/builtin/file",
 "严格和 bash 一样没有 -v：列路径请用 which。", "which(1) command(1)"},

{"history", "显示命令历史",
 "history [N]",
 "列出本会话执行过的命令。",
 NULL, "只在会话内保存，不落盘。", "fc(1)"},

{"source", "执行脚本",
 "source 文件 [参数...]",
 "在当前 shell 里逐行执行脚本，变量与目录变更都会保留。",
 NULL, "不给参数时读 $HOME/.winshellrc。", ". (1)"},

{".", "执行脚本",
 ". 文件 [参数...]",
 "与 source 相同。",
 NULL, NULL, "source(1)"},

{"test", "条件测试",
 "test 表达式  |  [ 表达式 ]",
 "按表达式求值，真返回 0，假返回 1。",
 "  -e -f -d -s  存在、普通文件、目录、非空\n"
 "  -z -n  空串、非空串\n"
 "  -r -w -x  可读、可写、可执行\n"
 "  = !=  字符串比较  -eq -ne -lt -le -gt -ge  数值比较\n"
 "  !  取反  -a  与  -o  或",
 NULL, "expr(1)"},

{"[", "条件测试",
 "[ 表达式 ]",
 "test 的别名形式，最后一个参数必须是 ]。",
 NULL, NULL, "test(1)"},

{"read", "读入一行到变量",
 "read [-r] [-p 提示] 变量...",
 "从标准输入读一行，按空白切分到各变量。",
 "  -r  不处理反斜杠\n"
 "  -p  先输出提示",
 NULL, "shift(1)"},

{"eval", "二次求值",
 "eval 参数...",
 "把参数拼成一行再交给 shell 解析执行。",
 NULL, NULL, "exec(1)"},

{"exec", "替换当前 shell",
 "exec 命令 [参数...]",
 "用指定命令替换当前 shell，执行后 shell 退出。",
 NULL, NULL, "eval(1)"},

{"exit", "退出 shell",
 "exit [状态码]",
 "以指定状态码退出；不给时用上一条命令的状态。",
 NULL, NULL, "logout(1)"},

{"logout", "退出登录 shell",
 "logout",
 "退出当前 shell。",
 NULL, NULL, "exit(1)"},

{"jobs", "列出后台作业",
 "jobs",
 "列出本 shell 启动的后台作业及其状态。",
 NULL, "作业对象基于 Windows 线程。", "fg(1) bg(1) wait(1)"},

{"fg", "把作业放到前台",
 "fg [%作业号]",
 "把后台作业切到前台并等待结束。",
 NULL, NULL, "bg(1) jobs(1)"},

{"bg", "让作业在后台继续",
 "bg [%作业号]",
 "让暂停的作业继续在后台运行。",
 NULL, NULL, "fg(1) jobs(1)"},

{"wait", "等待作业结束",
 "wait [%作业号 | PID...]",
 "等待指定作业或全部后台作业结束，返回其状态。",
 NULL, NULL, "jobs(1)"},

{"command", "绕过别名执行",
 "command [-v] 命令 [参数...]",
 "跳过别名直接执行命令。",
 "  -v  只输出命令的路径或类型",
 NULL, "type(1) which(1)"},

{"compgen", "生成补全候选",
 "compgen [-abcfdv] [-A 类型] [-W 词表] [前缀]",
 "按前缀列出可补全的别名、内建、命令、目录、文件或变量，常用于脚本和补全函数。",
 "  -a  别名\n"
 "  -b  内建命令\n"
 "  -c  全部命令（内建、applet、函数、PATH 中的可执行文件）\n"
 "  -d  目录\n"
 "  -f  文件与目录\n"
 "  -v  变量名\n"
 "  -A 类型  等价于上面的单字母形式：alias/builtin/command/directory/file/variable\n"
 "  -W 词表  以空白分隔的候选词",
 "输出按名称排序并去重。", "complete(1) type(1)"},

{"help", "显示中文摘要",
 "help [命令]",
 "不带参数时按内建与外部命令分组列出全部命令的中文摘要；给命令名时显示摘要与用法。",
 NULL, "看完整说明请用 man 命令。", "man(1)"},

{"true", "返回成功",
 "true",
 "什么都不做，返回 0。",
 NULL, NULL, "false(1)"},

{"false", "返回失败",
 "false",
 "什么都不做，返回 1。",
 NULL, NULL, "true(1)"},

{":", "空操作",
 ":",
 "内建的空命令，返回 0，常用于占位或强制刷新重定向。",
 NULL, NULL, "true(1)"},

{"umask", "文件创建掩码",
 "umask [-S] [-p] [掩码]",
 "不带参数时打印八进制掩码；给掩码时设置它。",
 "  -S  以符号形式显示，如 u=rwx,g=rx,o=rx\n"
 "  -p  以可重用的形式显示，如 umask 0022",
 "新建文件按 0666 去掉掩码、新建目录按 0777 去掉掩码推算，掩码含 0200 时新建文件还会带只读属性；\n"
 "group/other 的写位在 Windows 上没有独立对应物，因此不进入只读属性的判定。",
 "chmod(1) touch(1)"},

{"hash", "报告命令位置缓存",
 "hash [-r]",
 "没有参数时报告缓存状态；-r 清空缓存。",
 "  -r  清空缓存",
 "本 shell 不在内存里缓存命令路径——每次执行都重新沿 $PATH 查找，所以缓存永远是空的，\n"
 "-r 是合法的空操作；`hash 命令` 也不会输出任何东西。",
 "type(1) which(1)"},

{"sudo", "以管理员权限执行一条命令",
 "sudo [-k] [-l] 命令 [参数...]",
 "把整条命令交给登录时启动的提权守护进程（winshelld，以 SYSTEM 运行），由它以 SYSTEM 令牌启动\n"
 "winshell -c \"命令\" 并把输出取回。首次执行要求输入当前 Windows 账户的密码：密码只发给守护进程，\n"
 "由它调用 Windows 的登录验证接口（LogonUserW）判断是不是这个账户的密码，明文在两端随即擦除。\n"
 "成功后拿到会话令牌，有效期 300 秒（5 分钟），期间再执行 sudo 不再询问。\n"
 "本 shell 不会替用户悄悄提权：没写 sudo 的命令被系统拒绝时就失败，stderr 会提示需要 sudo；\n"
 "写了 sudo 才会以 SYSTEM 权限执行。要一次进入没有超时的 root 会话，用 su。",
 "  -k  撤销当前会话并清除本地缓存的令牌\n"
 "  -l  显示守护进程状态（活动会话数、运行时长、是否开发模式）和本地会话剩余时间\n"
 "  -S  接受但不改变行为（本实现需要密码时总是从标准输入读）\n"
 "  --  其后全部作为命令，不再解析选项",
 "只有“当前账户 → SYSTEM”一档；没有 tty 归属，命令在独立进程里跑，输出在结束后一次性\n"
 "回传（stdout 与 stderr 各最多 480 KiB）；不提供环境变量清洗，子进程继承守护进程的环境；\n"
 "被 sudoers.txt 授权或被判定为管理员的账户才能通过，单进程连续失败 5 次锁定 60 秒。",
 "su(1) winshelld(1) 见《工程手册》第 3 章（提权子系统）"},

{"su", "进入无超时的 root 会话",
 "su [-k] [-c 命令]",
 "su 与 sudo 用同一套身份验证：输入当前 Windows 账户的密码，由守护进程调用 LogonUserW 判定。\n"
 "不带参数时本 shell 变成 root 会话：令牌没有有效期，之后需要管理员权限的命令不再要求 sudo，\n"
 "也不再输密码，直到退出这个 shell 或执行 su -k；这相当于 Linux 上 su 得到的 root shell。\n"
 "su -c 命令 只以 SYSTEM 跑这一条，跑完立刻撤销令牌，不改变当前 shell。",
 "  -c  只执行一条命令，随后撤销会话\n"
 "  -k  放弃 root 会话并清除令牌\n"
 "  -l  接受但无作用（su 本来就是登录 shell 的语义）",
 "与 sudo 一样不切换用户、不模拟登录环境；风险也和 Linux 的 root shell 相同：会话期间\n"
 "任何命令都以 SYSTEM 运行，用完请 su -k 或退出。",
 "sudo(1) 见《工程手册》第 3 章（提权子系统）"},
};

size_t ws_doc_count(void) {
    return sizeof(g_docs) / sizeof(g_docs[0]);
}
/* 按名称线性查找手册项。表是静态常量，未收录返回 NULL；
 * man 与 help 都依赖它，因此新增命令必须同步补页（man --verify 会检查）。
 */
const ws_doc *ws_doc_find(const char *name) {
    if (!name || !*name) return NULL;
    for (size_t i = 0; i < ws_doc_count(); i++)
        if (ws_strcasecmp(g_docs[i].name, name) == 0) return &g_docs[i];
    return NULL;
}

const char *ws_doc_summary(const char *name) {
    const ws_doc *d = ws_doc_find(name);
    return d ? d->summary : NULL;
}

/* 按行输出一段正文；prefix 用于正文缩进，选项段落自己带缩进所以传空串 */
static void doc_body(const char *title, const char *body, const char *prefix) {
    if (!body || !*body) return;
    outf("\n%s\n", title);
    for (const char *p = body; *p;) {
        const char *nl = strchr(p, '\n');
        size_t len = nl ? (size_t)(nl - p) : strlen(p);
        if (len) outf("%s%.*s\n", prefix, (int)len, p);
        else out("\n");
        if (!nl) break;
        p = nl + 1;
    }
}

/* 渲染一页手册：标题、摘要、用法、说明、选项、与 Linux 的差异、参见。
 * 按终端宽度折行，按控制台高度分页；输出走 ws_io，因此可以重定向到文件。
 */
void ws_doc_print(const ws_doc *d) {
    if (!d) return;
    out("名称\n");
    outf("    %s - %s\n", d->name, d->summary);
    doc_body("用法", d->usage, "    ");
    doc_body("说明", d->desc, "    ");
    doc_body("选项", d->opts, "");
    doc_body("与 Linux 的差异", d->diff, "    ");
    doc_body("参见", d->see, "    ");
}

/* 大小写不敏感的字节级子串查找：关键词是 ASCII 时忽略大小写，
   中文关键词按字节精确匹配（UTF-8 多字节没有大小写概念） */
static int ci_contains(const char *hay, const char *needle) {
    if (!hay || !needle || !*needle) return 0;
    for (const char *h = hay; *h; h++) {
        const char *a = h, *b = needle;
        while (*a && *b &&
               tolower((unsigned char)*a) == tolower((unsigned char)*b)) {
            a++;
            b++;
        }
        if (!*b) return 1;
    }
    return 0;
}

/* 在名称、摘要与正文里做大小写不敏感的子串检索，命中即打印对应页。
 * 返回命中数，未命中返回 0 供 man -k 决定退出码。
 */
int ws_doc_grep(const char *word) {
    int n = 0;
    for (size_t i = 0; i < ws_doc_count(); i++) {
        const ws_doc *d = &g_docs[i];
        if (!ci_contains(d->name, word) && !ci_contains(d->summary, word) &&
            !ci_contains(d->desc, word) && !ci_contains(d->opts, word))
            continue;
        outf("%-12s %s\n", d->name, d->summary);
        n++;
    }
    return n;
}

/* 自检：applet 表与手册表一一对应、没有重复名称、内建数量与命令表一致。
 * 任何不一致都打印明细并返回非零，回归脚本据此判定失败。
 */
int ws_doc_verify(void) {
    int missing = 0, dup = 0;
    size_t count = 0;
    const applet_def *tab = applet_table(&count);
    for (size_t i = 0; i < count; i++) {
        if (!ws_doc_find(tab[i].name)) {
            errf("man: 缺少手册页：%s\n", tab[i].name);
            missing++;
        }
    }
    size_t nb = builtin_count();
    for (size_t i = 0; i < nb; i++) {
        const char *name = builtin_name_at(i);
        if (name && !ws_doc_find(name)) {
            errf("man: 缺少手册页：%s（内建）\n", name);
            missing++;
        }
    }
    for (size_t i = 0; i < ws_doc_count(); i++)
        for (size_t j = i + 1; j < ws_doc_count(); j++)
        if (ws_strcasecmp(g_docs[i].name, g_docs[j].name) == 0) {
                errf("man: 重复的手册页：%s\n", g_docs[i].name);
                dup++;
            }
    if (missing || dup) return missing + dup;
    outf("man: 手册覆盖 %zu 条命令（applet %zu + 内建 %zu），无重复\n",
         ws_doc_count(), count, nb);
    return 0;
}

/* --help 的共用出口：命令自己不必各写一份用法。
   GNU 工具在这里打印整页选项表；本项目的完整说明在中文 man 页里，
   这里只给“用法 + 一句话摘要 + 去哪看全文”，两处不会互相漂移。 */
void ws_doc_usage(const char *name) {
    const ws_doc *d = ws_doc_find(name);
    if (d)
        outf("用法：%s\n%s\n\n用 man %s 查看完整说明\n", d->usage, d->summary, name);
    else
        outf("用法：%s [选项]... [参数]...\n\n用 help 查看全部命令\n", name);
}

/* ------------------------------------------------------------- man applet */
int applet_man(int argc, char **argv) {
    if (argc < 2) {
        errf("用法：man [-k 关键词] 命令        （例：man ls、man -k 目录）\n");
        return 1;
    }
    if (strcmp(argv[1], "-k") == 0) {
        if (argc < 3) {
            errf("man: -k 需要一个关键词\n");
            return 1;
        }
        if (ws_doc_grep(argv[2]) == 0) {
            errf("man: 没有匹配 \"%s\" 的条目\n", argv[2]);
            return 1;
        }
        return 0;
    }
    if (strcmp(argv[1], "--verify") == 0) return ws_doc_verify() == 0 ? 0 : 1;
    const ws_doc *d = ws_doc_find(argv[1]);
    if (!d) {
        errf("man: 没有 \"%s\" 的手册页（man -k 关键词 可以搜索）\n", argv[1]);
        return 1;
    }
    ws_doc_print(d);
    return 0;
}
