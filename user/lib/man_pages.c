#include "man_pages.h"

/* Freestanding Unix/POSIX manual pages catalog and bounded roff-lite renderer.
 * Zero libc, zero malloc, zero float/SSE, zero Olive OS version numbers. */

static const ManPage g_man_pages[] = {
    /* ---------- Section 1: Editors & Documentation ---------- */
    {
        "cc", "occ", 1,
        "native x86_64 ELF64 C11 / C23 / C2y compiler",
        "cc [options] <file.c> [-o <out>]\ncc -run <file.c>\ncc -S <file.c>\ncc -E <file.c>\ncc --bench <file.c>",
        "Compiles a single freestanding C11, C23 (ISO/IEC 9899:2024), or\n"
        "partial C2y working-draft translation unit directly into a\n"
        "W^X-compliant x86_64 + SSE2 ELF64 executable using Olive OS's\n"
        "on-demand runtime.\n\n"
        "Supported subset includes structs, unions, bitfields, anonymous\n"
        "members, designated and empty ({}) initializers, compound literals,\n"
        "multi-dim arrays, function pointers, VLAs, float/double (SSE2),\n"
        "struct pass/return by value, _Generic, _Static_assert/static_assert,\n"
        "_Alignas/_Alignof, offsetof, _Atomic, <threads.h>, scalar integer\n"
        "constexpr, auto, typeof/typeof_unqual, nullptr, _BitInt(1..64),\n"
        "0b/0o literals, digit separators, [[attributes]], #elifdef,\n"
        "__VA_OPT__, #embed (basic), <stdckdint.h>, <stdbit.h>, defer,\n"
        "_Countof/countof, named loops, if/switch decls, and case lo ... hi:.\n\n"
        "UNSUPPORTED / LIMITATIONS:\n"
        "  - Single-translation-unit only: no .o object files, no multi-file\n"
        "    linking, no static/shared libraries, no inline asm (asm/__asm__).\n"
        "    Bounded pools: 48 KiB .text, 16 KiB .data, 64 KiB max ELF,\n"
        "    8192 tokens, 192 funcs/globals/locals, 12 call parameters.\n"
        "  - Types & literals: no long double (aliased to 64-bit double),\n"
        "    no _Complex/_Imaginary, no _Decimal32/64/128, no _BitInt(N>64),\n"
        "    no __int128, no wide/UTF literals (L/u8/u/U) or <wchar.h>,\n"
        "    <uchar.h>, <locale.h>; no per-thread _Thread_local TLS; no\n"
        "    volatile reordering barriers or restrict alias optimization.\n"
        "  - Declarations & diagnostics: no K&R parameter lists, no nested\n"
        "    or non-constant global aggregate initializers, no struct/union\n"
        "    constexpr (scalar integer only), no setjmp/longjmp, <signal.h>,\n"
        "    <fenv.h>, or <tgmath.h>; incomplete C11/C23 type-checking and\n"
        "    -Wall diagnostics.\n"
        "  - Preprocessor: no trigraphs/digraphs, #line, #warning, #pragma\n"
        "    STDC, or #embed parameters (limit/prefix/suffix/if_empty).\n"
        "  - Runtime & ABI: freestanding Olive OS runtime only (no FILE* I/O\n"
        "    fopen/fread/fwrite/scanf, polynomial <math.h> approximations\n"
        "    without full libm ULP guarantees or atan2/asin/acos, no atexit/\n"
        "    getenv/system). Aggregates use an internal pass-by-copy/sret\n"
        "    convention, not SysV AMD64 eightbyte-struct ABI compatibility\n"
        "    with external object code.",
        "-std=c11|c23|c2y  Select ISO C standard mode (default c2y)\n"
        "-O0|-O1|-O2       Select peephole optimization level (default -O1)\n"
        "-DNAME[=VAL]      Predefine object-like macro\n"
        "-UNAME            Undefine macro\n"
        "-I<dir>           Add #include search directory\n"
        "-E                Preprocess only and write result to stdout\n"
        "-S                Print ELF64 stats, compile time, and peephole savings\n"
        "-Wall / -Werror   Enable warnings / treat warnings as errors\n"
        "-o path           Write ELF64 binary to path (default a.out)\n"
        "-run              Compile and execute in an isolated Ring 3 process\n"
        "--bench           Run 50 compile iterations and report throughput",
        "cc -run /home/hello.c\n"
        "cc -run /home/c11_suite.c\n"
        "cc -run /home/c23_c2y.c\n"
        "cc --bench /home/c23_c2y.c",
        "vi(1), sh(1), man(1)"
    },
    {
        "vi", "view ex", 1,
        "modal screen-oriented text editor",
        "vi [-R] [-c cmd]... [file]\nview [file]\nex [-c cmd]... [file]",
        "Edit files in RAMFS or inspect read-only files on /mnt/volN.\n"
        "Starts in Normal mode; press i/a/o/O/I/A to enter Insert mode, Esc to\n"
        "return to Normal mode, v/V for Visual mode, / or ? to search, and :\n"
        "for Ex command mode. Use -c cmd for non-interactive batch editing.",
        "-R       Open file read-only (same as view)\n"
        "-c cmd   Execute Ex command after loading file (batch mode if given)",
        "vi /home/demo.sh\n"
        "view /mnt/vol0/README.TXT\n"
        "vi -c \"a hello olive\" -c \"1s/olive/world/\" -c \"wq\" /tmp/out.txt",
        "vi-keys(7), cat(1), sed(1), man(1)"
    },
    {
        "man", NULL, 1,
        "format and display Olive OS manual pages",
        "man [section] <topic>\nman -k <keyword> | -f <topic> | -l | -w <topic>",
        "Displays formatted manual pages from RAMFS (/usr/share/man/man<sec>/\n"
        "and /etc/man/) rendered with a bounded roff-lite parser, or from the\n"
        "built-in Olive OS manual catalog.",
        "-k kw    Search page names and summaries (same as apropos)\n"
        "-f topic Print one-line summary (same as whatis)\n"
        "-l       List all built-in manual pages\n"
        "-w topic Show where the manual page is located",
        "man vi\n"
        "man 7 olive\n"
        "man -k regex\n"
        "man -l | wc -l",
        "apropos(1), whatis(1), olive(7), posix(7)"
    },
    {
        "apropos", NULL, 1,
        "search manual page names and descriptions",
        "apropos <keyword>",
        "Searches all built-in manual page names, aliases, and one-line summaries\n"
        "for a case-insensitive substring match.",
        NULL,
        "apropos audio\n"
        "apropos regex",
        "man(1), whatis(1)"
    },
    {
        "whatis", NULL, 1,
        "display one-line manual page descriptions",
        "whatis <topic>...",
        "Prints the one-line summary for each named manual page.",
        NULL,
        "whatis awk grep sed",
        "man(1), apropos(1)"
    },

    /* ---------- Section 1: Files & Directories ---------- */
    {
        "ls", "ll la l", 1,
        "list directory contents",
        "ls [-laA1hRrSFd] [path...]",
        "Lists files and directories in the unified Olive VFS (RAMFS at / and\n"
        "read-only FAT32 volumes at /mnt/volN).",
        "-l   Long listing with mode, owner, and size\n"
        "-a   Include entries starting with '.'\n"
        "-h   Human-readable sizes with -l\n"
        "-R   Recurse into subdirectories (skips /mnt)\n"
        "-r   Reverse sort order\n"
        "-S   Sort by file size\n"
        "-F   Append / to directories and * to executables\n"
        "-d   List directory itself rather than its contents",
        "ls -la /\n"
        "ls -lh /home\n"
        "ls /mnt/vol0/EFI/OLIVE",
        "cd(1), pwd(1), stat(1), find(1), tree(1), vfs(5)"
    },
    {
        "cd", NULL, 1,
        "change the shell working directory",
        "cd [dir | -]",
        "Changes the current directory in the unified VFS. With no argument,\n"
        "changes to $HOME. With '-', swaps to $OLDPWD and prints it.",
        NULL,
        "cd /home\n"
        "cd /mnt/vol0/EFI/OLIVE\n"
        "cd -",
        "pwd(1), ls(1), realpath(1)"
    },
    {
        "pwd", NULL, 1,
        "print current working directory",
        "pwd",
        "Writes the normalized absolute path of the current working directory.",
        NULL,
        "pwd",
        "cd(1), realpath(1)"
    },
    {
        "mkdir", NULL, 1,
        "create directories in RAMFS",
        "mkdir [-p] <dir...>",
        "Creates one or more directories in RAMFS. Read-only /mnt and /dev paths\n"
        "are rejected.",
        "-p   Create parent directories as needed; succeed if already exists",
        "mkdir -p /tmp/a/b",
        "rmdir(1), rm(1), ls(1)"
    },
    {
        "rmdir", NULL, 1,
        "remove empty directories from RAMFS",
        "rmdir [-p] <dir...>",
        "Removes empty directories from RAMFS.",
        "-p   Accepted for POSIX compatibility",
        "rmdir /tmp/empty",
        "mkdir(1), rm(1)"
    },
    {
        "touch", NULL, 1,
        "create empty files in RAMFS",
        "touch <file...>",
        "Creates an empty file in RAMFS if it does not already exist.",
        NULL,
        "touch /tmp/note.txt",
        "cat(1), rm(1), stat(1)"
    },
    {
        "cp", NULL, 1,
        "copy files",
        "cp [-r] <src> <dst>",
        "Copies a file from RAMFS or read-only /mnt/volN into RAMFS. If dst is a\n"
        "directory, the source basename is appended.",
        "-r   Accepted for POSIX compatibility",
        "cp /mnt/vol0/README.TXT /tmp/readme.txt",
        "mv(1), rm(1), cat(1)"
    },
    {
        "mv", NULL, 1,
        "move or rename files in RAMFS",
        "mv <src> <dst>",
        "Moves or renames a file within RAMFS by copying and removing the source.",
        NULL,
        "mv /tmp/old.txt /tmp/new.txt",
        "cp(1), rm(1)"
    },
    {
        "rm", NULL, 1,
        "remove files or directories from RAMFS",
        "rm [-rfR] <path...>",
        "Removes files from RAMFS. Protected virtual paths (/, /dev, /mnt) cannot\n"
        "be deleted.",
        "-r, -R   Recursively remove directory contents\n"
        "-f       Ignore missing files and empty arguments",
        "rm /tmp/note.txt\n"
        "rm -rf /tmp/work",
        "rmdir(1), mkdir(1)"
    },
    {
        "clip", "pbcopy pbpaste", 1,
        "manage the Olive OS system clipboard and history",
        "clip [list|info|get [idx]|set [-s] [-m mime] [text...]|select|pin|delete|clear [-a]]\n"
        "pbcopy [-s] [-m mime] [-c] [text...]\n"
        "pbpaste [idx]",
        "Interacts with the compositor-brokered system clipboard (16-entry history,\n"
        "8 KiB max entry, MIME sanitization, pinning, deduplication, and 30s TTL\n"
        "with zero-scrubbing for sensitive items). Only the focused GUI window can\n"
        "read, write, list, select, or clear clipboard entries; unfocused apps get\n"
        "permission denied. 'clip info' exposes only sequence, count, and length.\n"
        "Press Alt+V in the desktop to toggle the clipboard history menu.",
        "-s        Mark item sensitive (masked preview, unpinnable, 30s auto-wipe)\n"
        "-m mime   Set MIME type (e.g. text/plain, text/html, text/uri-list)\n"
        "-c        Clear entire clipboard history (pbcopy)\n"
        "-a        Clear all history entries (clip clear)",
        "printf 'hello' | pbcopy && pbpaste\n"
        "clip set -m text/html '<b>hi</b>'\n"
        "clip set -s 'secret-token'\n"
        "clip list\n"
        "clip select 1 && pbpaste",
        "tmux(1), vi(1)"
    },
    {
        "suspend", "pm lid", 1,
        "suspend Olive OS (s2idle) and configure laptop lid switch policy",
        "suspend [wake_after_ms]\n"
        "pm [status|suspend [ms]|lid [suspend|blank|ignore|poweroff|sim <open|closed|real>]|blank <on|off>]\n"
        "acpi [lid|liddebug|suspend [ms]]",
        "Enters ACPI s2idle (Modern Standby / S0ix) low-power sleep after flushing\n"
        "all writable FAT32 volumes and drive caches, blanking display/backlight,\n"
        "muting Intel HDA audio, pausing watchdogs, and parking secondary CPU cores\n"
        "in deep idle (MWAIT when bare-metal supported, HLT otherwise). On wake,\n"
        "resyncs wall-clock time from CMOS RTC and restores display, audio, APs,\n"
        "and watchdogs.\n"
        "\n"
        "Laptop lid state is discovered from ACPI PNP0C0D / _LID AML in userspace\n"
        "and monitored by the kernel against already-registered EC I/O or MMIO.",
        "suspend [ms]    Enter s2idle; optional auto-wake timer in milliseconds\n"
        "pm status       Show sleep modes, MWAIT hint, lid state, policy, and stats\n"
        "pm lid <pol>    Set close action: suspend, blank, ignore, or poweroff\n"
        "pm lid sim <m>  Test lid transitions: open, closed, or real\n"
        "pm blank on|off Manually blank or restore display output\n"
        "acpi liddebug   Print PNP0C0D / _LID AML field discovery diagnostics",
        "pm status\n"
        "suspend 2000\n"
        "pm lid blank\n"
        "acpi liddebug",
        "acpi(1), timedatectl(1)"
    },
    {
        "cat", NULL, 1,
        "concatenate and print files",
        "cat [-nbEs] [file...]",
        "Reads files (or standard input when omitted or '-') and writes them to\n"
        "standard output.",
        "-n   Number all output lines\n"
        "-b   Number non-empty output lines\n"
        "-E   Display '$' at end of each line\n"
        "-s   Squeeze consecutive blank lines",
        "cat /etc/os-release\n"
        "cat -n /home/demo.sh",
        "head(1), tail(1), nl(1), tac(1)"
    },
    {
        "stat", NULL, 1,
        "display file or directory metadata",
        "stat <path...>",
        "Shows path, byte size, entry type, octal/symbolic mode, and RW/RO status.",
        NULL,
        "stat /home/demo.sh /mnt/vol0/README.TXT",
        "ls(1), chmod(1)"
    },
    {
        "chmod", NULL, 1,
        "change file permission bits in RAMFS",
        "chmod <mode> <file...>",
        "Updates POSIX mode bits on RAMFS entries using octal (0755) or symbolic\n"
        "(+x, -w) syntax.",
        NULL,
        "chmod 0755 /tmp/script.sh\n"
        "chmod +x /tmp/script.sh",
        "stat(1), ls(1)"
    },
    {
        "basename", NULL, 1,
        "strip directory and optional suffix from path",
        "basename <path> [suffix]",
        "Prints the final path component, optionally stripping a trailing suffix.",
        NULL,
        "basename /home/demo.sh .sh",
        "dirname(1), realpath(1)"
    },
    {
        "dirname", NULL, 1,
        "strip final component from path",
        "dirname <path>",
        "Prints the parent directory portion of a pathname.",
        NULL,
        "dirname /home/demo.sh",
        "basename(1), realpath(1)"
    },
    {
        "realpath", "readlink", 1,
        "print normalized absolute pathname",
        "realpath <path>",
        "Resolves '.', '..', '~', and relative paths against $PWD.",
        NULL,
        "realpath ../etc/hostname",
        "pwd(1), cd(1)"
    },
    {
        "find", NULL, 1,
        "search for files in a directory hierarchy",
        "find [path] [-name pat] [-iname pat] [-type f|d] [-maxdepth n]",
        "Recursively walks the unified VFS (skipping /mnt unless rooted there).",
        "-name pat     Match basename with glob pattern\n"
        "-iname pat    Case-insensitive glob match\n"
        "-type f|d     Filter regular files or directories\n"
        "-maxdepth n   Limit traversal depth",
        "find / -name '*.sh'\n"
        "find /etc -type f",
        "tree(1), ls(1), grep(1)"
    },
    {
        "tree", NULL, 1,
        "display directory hierarchy as an ASCII tree",
        "tree [-L depth] [path]",
        "Prints a visual directory listing rooted at path (default '.').",
        "-L depth   Maximum display depth (default 3)",
        "tree -L 2 /",
        "find(1), ls(1)"
    },
    {
        "du", NULL, 1,
        "estimate RAMFS space usage",
        "du [-h] [path]",
        "Sums the byte sizes of all RAMFS entries under path.",
        "-h   Human-readable size units",
        "du -h /home",
        "df(1), stat(1)"
    },
    {
        "df", NULL, 1,
        "report filesystem disk space usage",
        "df [-h]",
        "Shows RAMFS capacity/usage and lists mounted read-only FAT32 volumes.",
        NULL,
        "df",
        "du(1), lsblk(1)"
    },
    {
        "cmp", NULL, 1,
        "compare two files byte by byte",
        "cmp [-s] <file1> <file2>",
        "Reports the first differing byte and line number, or exits 0 if equal.",
        "-s   Silent mode; exit status only",
        "cmp -s a.txt b.txt",
        "diff(1), cksum(1)"
    },
    {
        "diff", NULL, 1,
        "compare two files line by line",
        "diff [-q] <file1> <file2>",
        "Prints line-level differences prefixed with '-' and '+'.",
        "-q   Report only whether files differ",
        "diff a.txt b.txt",
        "cmp(1)"
    },
    {
        "cksum", NULL, 1,
        "compute POSIX CRC-32 checksum and byte count",
        "cksum [file]",
        "Prints the 32-bit CRC checksum, byte length, and filename.",
        NULL,
        "cksum /etc/hostname",
        "cmp(1)"
    },

    /* ---------- Section 1: Text & Stream Utilities ---------- */
    {
        "grep", "egrep fgrep", 1,
        "search lines matching a regex or fixed pattern",
        "grep [-ivnclqFwxoE] [-e pattern] [pattern] [file...]",
        "Filters lines from files or stdin using Olive's bounded POSIX regex\n"
        "engine supporting ^ $ . * + ? [...] [^...] | \\d \\w \\s.",
        "-i   Case-insensitive matching\n"
        "-v   Invert match (select non-matching lines)\n"
        "-n   Prefix output with 1-based line numbers\n"
        "-c   Print only count of matching lines\n"
        "-l   Print only names of matching files\n"
        "-q   Quiet mode; exit 0 on first match\n"
        "-F   Interpret pattern as a fixed literal string\n"
        "-w   Match whole words only\n"
        "-x   Match whole lines only\n"
        "-o   Print only the matched substring",
        "grep -n sum /home/demo.sh\n"
        "for i in 1 2 3; do echo item-$i; done | grep -c item",
        "sed(1), awk(1), find(1)"
    },
    {
        "sed", NULL, 1,
        "stream editor for filtering and transforming text",
        "sed [-n] [-e script] <script> [file]",
        "Applies address-scoped s/pat/repl/[gip], d (delete), or p (print)\n"
        "commands line by line.",
        "-n         Suppress automatic printing of pattern space\n"
        "-e script  Specify edit script explicitly",
        "echo 'hello olive' | sed 's/olive/POSIX/g'\n"
        "sed -n '2p' /etc/os-release",
        "grep(1), awk(1), tr(1)"
    },
    {
        "awk", NULL, 1,
        "pattern scanning and column processing language",
        "awk [-F sep] '<program>' [file]",
        "Supports field splitting, optional /regex/ filtering, {print $N},\n"
        "{print NR}, {print NF}, and {s+=$N} END {print s}.",
        "-F sep   Set field separator character (default whitespace)",
        "seq 1 5 | awk '{s+=$1} END {print s}'\n"
        "echo 'a:b:c' | awk -F: '{print $2}'",
        "cut(1), grep(1), sed(1)"
    },
    {
        "head", NULL, 1,
        "output the first part of files",
        "head [-n lines] [-c bytes] [file]",
        "Prints the first N lines (default 10) or bytes of input.",
        "-n N   Output first N lines\n"
        "-c N   Output first N bytes",
        "head -n 5 /etc/os-release",
        "tail(1), cat(1)"
    },
    {
        "tail", NULL, 1,
        "output the last part of files",
        "tail [-n lines] [-c bytes] [file]",
        "Prints the last N lines (default 10) or bytes of input.",
        "-n N   Output last N lines\n"
        "-c N   Output last N bytes",
        "tail -n 3 /home/demo.sh",
        "head(1), cat(1)"
    },
    {
        "wc", NULL, 1,
        "print line, word, and byte counts",
        "wc [-lwcL] [file...]",
        "Counts newlines, whitespace-separated words, bytes, and max line length.",
        "-l   Print line count\n"
        "-w   Print word count\n"
        "-c   Print byte count\n"
        "-L   Print length of longest line",
        "wc -l /home/demo.sh\n"
        "ls / | wc -l",
        "cat(1), grep(1)"
    },
    {
        "cut", NULL, 1,
        "remove sections from each line of input",
        "cut [-d delim] [-f field] [-c range] [file]",
        "Extracts a delimiter-separated field or character range from each line.",
        "-d ch      Field delimiter (default tab)\n"
        "-f N       Select 1-based field N\n"
        "-c A-B     Select character range A..B",
        "echo 'alpha,beta,gamma' | cut -d, -f2",
        "awk(1), tr(1)"
    },
    {
        "tr", NULL, 1,
        "translate or delete characters from stdin",
        "tr [-ds] <set1> [set2]",
        "Supports ranges (a-z) and classes ([:lower:], [:upper:], [:digit:],\n"
        "[:space:]).",
        "-d   Delete characters in set1\n"
        "-s   Squeeze repeated output characters in set1",
        "echo hello | tr a-z A-Z\n"
        "echo 'a 1 b 2' | tr -d '[:digit:]'",
        "sed(1), cut(1)"
    },
    {
        "sort", NULL, 1,
        "sort lines of text",
        "sort [-rnuf] [file]",
        "Sorts up to 256 lines lexicographically or numerically.",
        "-r   Reverse sort order\n"
        "-n   Compare numeric values\n"
        "-u   Output only unique lines\n"
        "-f   Fold lowercase to uppercase when comparing",
        "printf 'c\\na\\nb\\na\\n' | sort -u",
        "uniq(1), wc(1)"
    },
    {
        "uniq", NULL, 1,
        "report or omit adjacent repeated lines",
        "uniq [-cdui] [file]",
        "Filters adjacent matching lines from input (typically piped from sort).",
        "-c   Prefix lines by occurrence count\n"
        "-d   Print only duplicate lines\n"
        "-u   Print only unique lines\n"
        "-i   Ignore case",
        "printf 'a\\na\\nb\\n' | uniq -c",
        "sort(1)"
    },
    {
        "tee", NULL, 1,
        "copy stdin to stdout and files",
        "tee [-a] [file...]",
        "Writes stdin to stdout and to each specified RAMFS file.",
        "-a   Append to files instead of overwriting",
        "echo log | tee -a /tmp/out.log",
        "cat(1)"
    },
    {
        "nl", NULL, 1,
        "number non-empty lines of input",
        "nl [file]",
        "Prefixes non-empty lines with a right-aligned 6-column line number.",
        NULL,
        "nl /home/demo.sh",
        "cat(1)"
    },
    {
        "rev", NULL, 1,
        "reverse characters on each line",
        "rev [file]",
        "Outputs each line with its characters in reverse order.",
        NULL,
        "echo olive | rev",
        "tac(1)"
    },
    {
        "tac", NULL, 1,
        "print lines in reverse order",
        "tac [file]",
        "Outputs lines from last to first (up to 256 lines).",
        NULL,
        "seq 1 5 | tac",
        "cat(1), rev(1)"
    },
    {
        "fold", NULL, 1,
        "wrap each input line to a fixed width",
        "fold [-w width] [file]",
        "Wraps lines at the given column width (default 80).",
        "-w N   Wrap at column N",
        "echo 'abcdefghij' | fold -w 4",
        "cat(1)"
    },
    {
        "hexdump", "od xxd", 1,
        "display hexadecimal and ASCII dump of input",
        "hexdump [file]\nod [file]\nxxd [file]",
        "Formats up to 512 bytes as offset, 16 hex bytes, and printable ASCII.",
        NULL,
        "echo hello | hexdump",
        "strings(1), base64(1)"
    },
    {
        "strings", NULL, 1,
        "print printable character sequences",
        "strings [-n min] [file]",
        "Scans input for printable ASCII runs of at least min length (default 4).",
        "-n min   Minimum string length (1..64)",
        "strings -n 5 /etc/os-release",
        "hexdump(1)"
    },
    {
        "seq", NULL, 1,
        "print a sequence of numbers",
        "seq [-s sep] [first [step]] last",
        "Generates integer sequences (capped at 512 emitted values).",
        "-s sep   Separator string (default newline)",
        "seq 1 5\n"
        "seq -s , 0 2 10",
        "awk(1), yes(1)"
    },
    {
        "yes", NULL, 1,
        "output a string repeatedly",
        "yes [string]",
        "Repeats string (default 'y') up to 256 lines for safe piping.",
        NULL,
        "yes ok | head -n 3",
        "head(1), seq(1)"
    },
    {
        "xargs", NULL, 1,
        "build and execute command lines from stdin",
        "xargs [command [initial-args...]]",
        "Reads whitespace-separated words from stdin and appends them as\n"
        "arguments to command (default echo).",
        NULL,
        "seq 1 3 | xargs echo nums:",
        "echo(1), find(1)"
    },
    {
        "base64", NULL, 1,
        "encode or decode base64 data",
        "base64 [-d] [file]",
        "Encodes input bytes to standard Base64 or decodes with -d.",
        "-d, --decode   Decode Base64 input",
        "echo -n olive | base64\n"
        "echo b2xpdmU= | base64 -d",
        "hexdump(1), cksum(1)"
    },

    /* ---------- Section 1: Shell Builtins ---------- */
    {
        "echo", NULL, 1,
        "display a line of text",
        "echo [-neE] [arg...]",
        "Writes arguments separated by single spaces to stdout.",
        "-n   Suppress trailing newline\n"
        "-e   Interpret backslash escapes (\\n, \\t, \\r, \\xHH, \\0OOO)\n"
        "-E   Disable backslash escape interpretation",
        "echo -n olive\n"
        "echo -e 'a\\tb'",
        "printf(1)"
    },
    {
        "printf", NULL, 1,
        "format and print data",
        "printf <format> [arg...]",
        "Formats arguments using %s %c %d %i %u %x %X %o %% with optional width,\n"
        "zero-padding, precision, and backslash escapes.",
        NULL,
        "printf '%04d %x\\n' 7 255",
        "echo(1)"
    },
    {
        "test", "[", 1,
        "evaluate conditional expressions",
        "test <expr>\n[ <expr> ]",
        "Evaluates file tests (-e -f -d -s -r -w -x), string tests (-z -n = !=),\n"
        "integer tests (-eq -ne -lt -le -gt -ge), and logic (! -a -o ( )).",
        NULL,
        "if [ -f /etc/hostname ]; then echo ok; fi",
        "posix(7), expr(1)"
    },
    {
        "expr", NULL, 1,
        "evaluate integer arithmetic expressions",
        "expr <expression>",
        "Evaluates 64-bit integer expressions using the POSIX arithmetic engine.",
        NULL,
        "expr 6 '*' 7",
        "posix(7)"
    },
    {
        "export", "unset env set", 1,
        "inspect or modify shell variables and options",
        "export [-p] [NAME[=VAL]...]\nunset [-fv] <name...>\nset [-exu|+exu] [-- args...]\nenv [K=V cmd]",
        "Manages shell variables, exported environment entries, positional\n"
        "parameters, and execution flags (-e errexit, -x xtrace, -u nounset).",
        NULL,
        "export FOO=bar\n"
        "set -x",
        "alias(1), posix(7)"
    },
    {
        "alias", "unalias type which command", 1,
        "manage command aliases and inspect command types",
        "alias [name[=value]...]\nunalias [-a] <name...>\ntype <cmd...>\nwhich <cmd...>",
        "Defines shorthand command aliases (default: ll, la, l) and identifies\n"
        "whether a word is an alias, shell function, or builtin.",
        "-a   Remove all aliases (unalias)",
        "alias gs='grep -n'\n"
        "type ll ls",
        "posix(7)"
    },
    {
        "sh", "source . eval", 1,
        "execute POSIX shell scripts",
        "sh [-c cmd] [script]\nsource <script>\n. <script>\neval <args...>",
        "Executes commands from a string (-c) or a script file in RAMFS or\n"
        "/mnt/volN.",
        "-c cmd   Execute cmd string",
        "sh /home/demo.sh\n"
        "sh -c 'echo $((6 * 7))'",
        "posix(7)"
    },
    {
        "history", "clear sleep time exit", 1,
        "command history, timing, screen control, and exit",
        "history | clear | sleep <sec> | time <cmd> | exit [code]",
        "Displays recent commands, clears the terminal, sleeps up to 60 seconds,\n"
        "measures command runtime in milliseconds, or sets exit flow.",
        NULL,
        "history\n"
        "time ls -la /",
        "posix(7)"
    },

    /* ---------- Section 1: System & Olive OS Hardware Commands ---------- */
    {
        "uname", "hostname whoami id nproc", 1,
        "print system and identity information",
        "uname [-asnrvmpo]\nhostname | whoami | id [-ugun] | nproc",
        "Prints Olive OS rolling-release system identity, hostname, user ID, and\n"
        "online CPU core count. Olive OS uses no version numbers.",
        "-a   Print all uname fields\n"
        "-s   Kernel name (Olive)\n"
        "-n   Network hostname\n"
        "-r   Release channel (rolling)\n"
        "-m   Machine architecture (x86_64)\n"
        "-o   Operating system (Olive OS)",
        "uname -a\n"
        "id",
        "sysinfo(1), olive(7)"
    },
    {
        "free", "uptime dmesg ps", 1,
        "inspect memory, uptime, kernel log, and threads",
        "free [-h] | uptime | dmesg | ps",
        "Displays RAM usage, monotonic uptime, kernel ring buffer, and all\n"
        "active kernel and Ring 3 threads.",
        "-h   Human-readable memory units (free)",
        "free -h\n"
        "ps | grep app-",
        "sysinfo(1), mem(1), klog(1), date(1)"
    },
    {
        "date", NULL, 1,
        "print or set the system date and time",
        "date [-u] [-I] [-R] [-d <spec>] [-s <spec>] [+<format>]",
        "Displays the wall-clock date and time in the active system time zone,\n"
        "or in UTC with -u. Honors the TZ variable for per-command overrides\n"
        "and supports strftime-style formats (%Y, %m, %d, %H, %M, %S, %Z, %z, %s).",
        "-u   Print or interpret time in UTC\n"
        "-I   ISO-8601 date (%F)\n"
        "-R   RFC-2822 timestamp\n"
        "-d   Format the given datetime or @epoch\n"
        "-s   Set the system wall-clock time (requires CAP_SYSINFO WRITE)",
        "date\n"
        "date -u +%F\\ %T\n"
        "TZ=Asia/Tokyo date +%Z%z",
        "timedatectl(1), uptime(1)"
    },
    {
        "timedatectl", "tz", 1,
        "query and change the system time zone and clock",
        "timedatectl [status | list-timezones [filter] | set-timezone <zone> | set-time <dt>]",
        "Shows local time, universal time, active time zone abbreviation, UTC\n"
        "offset, DST state, and wall-clock synchronization status. Built-in IANA\n"
        "time zones cover 35 regions with automatic DST rules and UTC+/-HH:MM.",
        "status           Show current clock and time zone summary\n"
        "list-timezones   List available IANA time zones (optional filter)\n"
        "set-timezone     Set active system time zone\n"
        "set-time         Set wall-clock UTC/local time",
        "timedatectl\n"
        "timedatectl list-timezones Europe\n"
        "timedatectl set-timezone Asia/Jerusalem",
        "date(1)"
    },
    {
        "acpi", NULL, 1,
        "inspect ACPI tables, AML devices, thermal, battery, and EC",
        "acpi [info|tables|devices|thermal|battery|ec [reg]|dump <SIG>|poweroff|reboot]",
        "Queries the minimal Ring 0 ACPI broker and Ring 3 pure-integer AML\n"
        "parser for firmware tables, _HID devices, Intel DTS thermal, battery\n"
        "status, and read-only Embedded Controller bytes.",
        NULL,
        "acpi tables\n"
        "acpi devices\n"
        "acpi battery\n"
        "acpi dump FACP",
        "reboot(1), shutdown(1), olive(7)"
    },
    {
        "gpu", "gpubench brightness", 1,
        "inspect Intel Xe graphics and control backlight PWM",
        "gpu | gpubench | brightness [5..100]",
        "Displays display adapter/acceleration state, benchmarks the Gen12 BCS0\n"
        "blitter (or software fallback), and adjusts eDP backlight brightness.",
        NULL,
        "gpu\n"
        "gpubench\n"
        "brightness 80",
        "audio(1), lspci(1)"
    },
    {
        "audio", "volume beep chime", 1,
        "inspect and control Intel HDA audio",
        "audio | volume [0..100|mute|unmute] | beep [freq] [ms] | chime",
        "Reports Intel HDA codec/topology state, sets volume or mute, and plays\n"
        "integer Q15 tones or the Olive startup chime.",
        NULL,
        "audio\n"
        "volume 80\n"
        "beep 440 200",
        "gpu(1), olive(7)"
    },
    {
        "lsblk", "diskls diskcat", 1,
        "inspect read-only UFS, NVMe, and USB storage volumes",
        "lsblk | diskls [vol] [path] | diskcat <vol> <path>",
        "Lists registered read-only block devices and FAT32 volumes. Mounted\n"
        "volumes are also exposed directly under /mnt/volN in POSIX commands.",
        NULL,
        "lsblk\n"
        "diskls 0 /EFI/OLIVE\n"
        "diskcat 0 /README.TXT",
        "df(1), vfs(5)"
    },
    {
        "net", "wifi ping nslookup curl", 1,
        "networking, WiFi, DNS, ICMP, and HTTP/HTTPS client",
        "net | wifi [scan|connect <ssid> [pass]|disconnect]\n"
        "ping <host> | nslookup <host> | curl <url>",
        "Interfaces with isolated Ring 3 netd (IPv4/DHCP/DNS/TCP/TLS 1.3) and\n"
        "Intel e1000e or native Realtek RTL8851BE (rtw89) WiFi.",
        NULL,
        "net\n"
        "ping 10.0.2.2\n"
        "wifi scan",
        "olive(7)"
    },
    {
        "lspci", "lsusb usb input cpus mem sysinfo caps klog", 1,
        "hardware, kernel diagnostics, and capability inspection",
        "lspci | lsusb | input | cpus | mem | sysinfo | caps | klog",
        "Queries kernel diagnostic streams via the read-only SYSINFO capability.\n"
        "Output can be piped into grep, wc, sed, or redirected to RAMFS.",
        NULL,
        "lspci | grep 8086 | wc -l\n"
        "caps",
        "ps(1), acpi(1), olive(7)"
    },
    {
        "sectest", "faultstorm ipcbench fputest", 1,
        "adversarial security, fault isolation, and IPC benchmarks",
        "sectest | faultstorm | ipcbench | fputest",
        "Verifies Ring 3 kernel pointer rejection, capability attenuation, ELF\n"
        "W^X, VMA/TLB shootdown, ACPI broker bounds, 3x4 hardware fault storms,\n"
        "IPC latency, and SSE2/FXSAVE64 state preservation.",
        NULL,
        "sectest\n"
        "faultstorm\n"
        "ipcbench",
        "olive(7)"
    },
    {
        "reboot", "poweroff shutdown", 1,
        "reboot or cleanly shut down the machine via ACPI",
        "reboot | poweroff | shutdown",
        "Triggers ACPI reset or clean S5 poweroff.",
        NULL,
        "shutdown",
        "acpi(1)"
    },

    /* ---------- Section 5: Filesystems & Config Formats ---------- */
    {
        "ramfs", NULL, 5,
        "in-memory Ring 3 filesystem service",
        "/ (RAMFS, 64 entries, 48-byte paths, 8 KiB max file)",
        "Isolated Ring 3 server (ramfs.elf) providing read/write storage in RAM.\n"
        "Stores file mode, directory flag, and monotonic modification time.\n"
        "Seeded at boot with /etc, /home/demo.sh, /tmp, README.TXT, TARGET.TXT.",
        NULL,
        "ls -la /\n"
        "df",
        "vfs(5), os-release(5)"
    },
    {
        "os-release", NULL, 5,
        "rolling-release system identification file",
        "/etc/os-release",
        "Contains key=value pairs describing Olive OS. Olive OS follows a\n"
        "rolling-release model with BUILD=rolling and no version numbers.",
        NULL,
        "cat /etc/os-release",
        "uname(1), olive(7)"
    },
    {
        "vfs", NULL, 5,
        "unified POSIX virtual filesystem namespace",
        "/  /dev/null  /dev/zero  /mnt/volN/...",
        "The POSIX shell merges three namespaces: read/write RAMFS at /,\n"
        "virtual sink/zero devices under /dev, and strictly read-only FAT32\n"
        "disk volumes under /mnt/volN. Writes to /mnt are always rejected.",
        NULL,
        "ls /mnt/vol0\n"
        "echo ignored > /dev/null",
        "ramfs(5), lsblk(1)"
    },

    /* ---------- Section 7: Overviews & Reference ---------- */
    {
        "olive", NULL, 7,
        "overview of the Olive OS capability microkernel",
        "Olive OS (rolling, x86_64 UEFI, RAM-only)",
        "Olive OS is a freestanding C11/assembly capability-based microkernel\n"
        "with zero Linux kernel code, targeting Intel N150 laptops and QEMU.\n"
        "Built-in GUI apps run in separate Ring 3 processes protected by per-app\n"
        "CR3 page tables, capability tables, and the Olive Crash Shield.",
        NULL,
        "help\n"
        "man 7 posix\n"
        "man 7 vi-keys",
        "posix(7), vi-keys(7), man(1)"
    },
    {
        "posix", NULL, 7,
        "POSIX shell grammar, expansions, and redirections",
        "cmd1 | cmd2 ; cmd3 && cmd4 || cmd5",
        "Supports single/double quotes, backslash escapes, variables ($VAR,\n"
        "${VAR:-def}, ${#VAR}, $?, $$, $#), arithmetic $((expr)), command\n"
        "substitution $(cmd)/`cmd`, globbing (* ? [...]), pipelines (up to 8\n"
        "stages), redirections (< > >> <<< 2> 2>&1 &>), aliases, functions,\n"
        "and compound commands (if/elif/else/fi, for, while, until, case).",
        NULL,
        "x=6; echo $((x * 7))\n"
        "for f in /etc/*; do basename $f; done",
        "man(1), sh(1), grep(1)"
    },
    {
        "vi-keys", NULL, 7,
        "vi modal editor quick-reference keybindings",
        "Normal | Insert | Replace | Visual | Command (:) | Search (/ ?)",
        "MOTIONS:   h j k l / arrows, 0 ^ $, w b e, gg G <N>G, f F t T ;, %, { }\n"
        "           Ctrl+F/PgDn, Ctrl+B/PgUp, Ctrl+D, Ctrl+U\n"
        "INSERT:    i I a A o O R   (Esc returns to Normal)\n"
        "EDIT:      x X Del, dd dw d$ D dG, cc cw c$ C s S, r<c>, J, ~, >> <<\n"
        "COPY/UNDO: yy Y yw y$ p P, u (multi-level undo), v V (visual select)\n"
        "SEARCH:    /pat  ?pat  n  N  *\n"
        "EX CMDS:   :w :q :q! :wq :x :e <f> :r <f> :<N> :$ :%d :s/p/r/[g]\n"
        "           :%s/p/r/[g] :set nu|nonu|ic|noic :help   (ZZ=save+quit, ZQ=q!)",
        NULL,
        "vi /home/demo.sh",
        "vi(1)"
    },
    {
        "tmux", NULL, 1,
        "terminal multiplexer with split panes, windows, and copy mode",
        "tmux [new [-s name] | split-window [-h|-v] | new-window [-n name] |\n"
        "      select-window -t <n> | select-pane [-L|-R|-U|-D|-t <id>] |\n"
        "      resize-pane [-L|-R|-U|-D|-Z] | kill-pane | kill-window |\n"
        "      rename-window <name> | list-windows | list-panes | list-sessions |\n"
        "      set-buffer <text> | show-buffer | paste-buffer | send-keys ...]",
        "Multiplexes up to 4 windows and 4 split panes per window inside the\n"
        "Olive Desktop Terminal. Each pane maintains its own scrollback, input\n"
        "line, history, cwd, environment, aliases, functions, and optional SSH\n"
        "session. Prefix key is Ctrl+B.",
        "Ctrl+B %    Split left/right    Ctrl+B \"   Split top/bottom\n"
        "Ctrl+B c    New window          Ctrl+B n/p Next/prev window\n"
        "Ctrl+B ,    Rename window       Ctrl+B z   Toggle pane zoom\n"
        "Ctrl+B o    Cycle pane focus    Ctrl+B x   Kill active pane\n"
        "Ctrl+B [    Copy/scroll mode    Ctrl+B ]   Paste buffer",
        "tmux new -s dev\n"
        "tmux split-window -h\n"
        "tmux new-window -n build\n"
        "tmux send-keys -t 1 pwd Enter",
        "ssh(1), sh(1), vi(1)"
    },
    {
        "ssh", NULL, 1,
        "encrypted SSH-2.0 remote shell and command client",
        "ssh [-p port] [-i keyfile] [-l user] [-o StrictHostKeyChecking=no]\n"
        "    [user@]host [command...]",
        "Connects to SSH-2.0 servers via the isolated netd process using\n"
        "curve25519-sha256 KEX, host key signature verification (ssh-ed25519,\n"
        "rsa-sha2-256, rsa-sha2-512, ecdsa-sha2-nistp256) with known_hosts\n"
        "pinning, chacha20-poly1305@openssh.com / aes128-gcm@openssh.com /\n"
        "aes128-ctr+hmac-sha2-256 encryption, and publickey or password auth.\n"
        "Type '~.' on an empty line to disconnect an interactive session.",
        "-p port  Remote TCP port (default 22)\n"
        "-i file  Ed25519 private key path (default /home/.ssh/id_ed25519)\n"
        "-l user  Remote username\n"
        "-o opt   StrictHostKeyChecking=no skips unknown-host confirmation",
        "ssh alice@192.168.1.10\n"
        "ssh -p 2222 alice@example.com uname -a",
        "ssh-keygen(1), tmux(1), net(1)"
    },
    {
        "ssh-keygen", NULL, 1,
        "generate Ed25519 SSH-2.0 authentication key pairs",
        "ssh-keygen [-t ed25519] [-f path]",
        "Generates an Ed25519 key pair in RAMFS. The private key is stored with\n"
        "strict owner-only permissions (mode 0600) and the OpenSSH-format public\n"
        "key is written to <path>.pub (mode 0644).",
        "-t type  Key algorithm (ed25519)\n"
        "-f path  Output private key path (default /home/.ssh/id_ed25519)",
        "ssh-keygen\n"
        "ssh-keygen -f /home/.ssh/work_ed25519",
        "ssh(1), chmod(1)"
    },
};

static const usize g_man_count = sizeof(g_man_pages) / sizeof(g_man_pages[0]);

usize man_page_count(void) {
    return g_man_count;
}

const ManPage *man_page_at(usize idx) {
    return (idx < g_man_count) ? &g_man_pages[idx] : NULL;
}

static bool alias_contains(const char *aliases, const char *topic) {
    if (!aliases || !topic || !topic[0]) return false;
    const char *p = aliases;
    while (*p) {
        while (*p == ' ') p++;
        if (!*p) break;
        const char *s = p;
        while (*p && *p != ' ') p++;
        usize len = (usize)(p - s);
        if (psh_strlen(topic) == len && psh_strncasecmp(s, topic, len) == 0) return true;
    }
    return false;
}

static bool ci_substr(const char *hay, const char *needle) {
    if (!hay || !needle || !needle[0]) return false;
    usize nl = psh_strlen(needle);
    usize hl = psh_strlen(hay);
    if (nl > hl) return false;
    for (usize i = 0; i + nl <= hl; i++) {
        if (psh_strncasecmp(hay + i, needle, nl) == 0) return true;
    }
    return false;
}

const ManPage *man_find(const char *topic, u8 section) {
    if (!topic || !topic[0]) return NULL;
    for (usize i = 0; i < g_man_count; i++) {
        if (section != 0 && g_man_pages[i].section != section) continue;
        if (psh_strcasecmp(g_man_pages[i].name, topic) == 0 ||
            alias_contains(g_man_pages[i].aliases, topic)) {
            return &g_man_pages[i];
        }
    }
    return NULL;
}

static void put_indented(PshBuf *out, const char *text, int indent) {
    if (!text || !text[0]) return;
    bool bol = true;
    for (const char *p = text; *p; p++) {
        if (bol && *p != '\n') {
            for (int i = 0; i < indent; i++) psh_buf_putc(out, ' ');
            bol = false;
        }
        psh_buf_putc(out, *p);
        if (*p == '\n') bol = true;
    }
    if (!bol) psh_buf_putc(out, '\n');
}

static void put_header_bar(PshBuf *out, const char *name, u8 sec) {
    char tag[48];
    usize tp = 0;
    for (usize i = 0; name[i] && tp + 6 < sizeof(tag); i++) tag[tp++] = psh_toupper(name[i]);
    tag[tp++] = '(';
    if (sec >= 1 && sec <= 9) tag[tp++] = (char)('0' + sec);
    else tag[tp++] = '1';
    tag[tp++] = ')';
    tag[tp] = 0;

    const char *center = "Olive OS Manual";
    usize tlen = psh_strlen(tag);
    usize clen = psh_strlen(center);
    usize width = 72;
    psh_buf_puts(out, tag);
    usize left_pad = (width > tlen * 2 + clen) ? (width - tlen * 2 - clen) / 2 : 2;
    for (usize i = 0; i < left_pad; i++) psh_buf_putc(out, ' ');
    psh_buf_puts(out, center);
    usize right_pad = (width > tlen * 2 + clen + left_pad) ? (width - tlen * 2 - clen - left_pad) : 2;
    for (usize i = 0; i < right_pad; i++) psh_buf_putc(out, ' ');
    psh_buf_puts(out, tag);
    psh_buf_putc(out, '\n');
    psh_buf_putc(out, '\n');
}

bool man_format_page(const ManPage *pg, PshBuf *out) {
    if (!pg || !out) return false;
    put_header_bar(out, pg->name, pg->section);

    psh_buf_puts(out, "NAME\n");
    psh_buf_puts(out, "    ");
    psh_buf_puts(out, pg->name);
    if (pg->aliases && pg->aliases[0]) {
        psh_buf_puts(out, " (");
        psh_buf_puts(out, pg->aliases);
        psh_buf_putc(out, ')');
    }
    psh_buf_puts(out, " - ");
    psh_buf_puts(out, pg->summary);
    psh_buf_puts(out, "\n\n");

    if (pg->synopsis && pg->synopsis[0]) {
        psh_buf_puts(out, "SYNOPSIS\n");
        put_indented(out, pg->synopsis, 4);
        psh_buf_putc(out, '\n');
    }
    if (pg->description && pg->description[0]) {
        psh_buf_puts(out, "DESCRIPTION\n");
        put_indented(out, pg->description, 4);
        psh_buf_putc(out, '\n');
    }
    if (pg->options && pg->options[0]) {
        psh_buf_puts(out, "OPTIONS\n");
        put_indented(out, pg->options, 4);
        psh_buf_putc(out, '\n');
    }
    if (pg->examples && pg->examples[0]) {
        psh_buf_puts(out, "EXAMPLES\n");
        put_indented(out, pg->examples, 4);
        psh_buf_putc(out, '\n');
    }
    if (pg->see_also && pg->see_also[0]) {
        psh_buf_puts(out, "SEE ALSO\n");
        put_indented(out, pg->see_also, 4);
    }
    return true;
}

/* Strip surrounding quotes when parsing roff macro arguments */
static void roff_copy_arg(const char **pp, const char *end, char *dst, usize cap) {
    const char *p = *pp;
    while (p < end && (*p == ' ' || *p == '\t')) p++;
    usize o = 0;
    if (p < end && *p == '"') {
        p++;
        while (p < end && *p != '"' && o + 1 < cap) dst[o++] = *p++;
        if (p < end && *p == '"') p++;
    } else {
        while (p < end && *p != ' ' && *p != '\t' && o + 1 < cap) dst[o++] = *p++;
    }
    dst[o] = 0;
    *pp = p;
}

static void roff_wrap_emit(PshBuf *out, const char *s, usize len, int *col, int indent) {
    usize i = 0;
    while (i < len) {
        while (i < len && (s[i] == ' ' || s[i] == '\t')) i++;
        if (i >= len) break;
        usize ws = i;
        while (i < len && s[i] != ' ' && s[i] != '\t') i++;
        usize wl = i - ws;
        if (*col > indent && *col + 1 + (int)wl > 76) {
            psh_buf_putc(out, '\n');
            *col = 0;
        }
        if (*col == 0) {
            for (int k = 0; k < indent; k++) psh_buf_putc(out, ' ');
            *col = indent;
        } else {
            psh_buf_putc(out, ' ');
            (*col)++;
        }
        psh_buf_putn(out, s + ws, wl);
        *col += (int)wl;
    }
}

void man_render_roff(const char *src, usize len, PshBuf *out) {
    if (!src || !out) return;
    usize pos = 0;
    int col = 0;
    int indent = 4;
    bool pending_tp = false;
    u32 lines = 0;

    while (pos < len && lines < 512U) {
        lines++;
        usize ls = pos;
        while (pos < len && src[pos] != '\n') pos++;
        usize le = pos;
        if (pos < len && src[pos] == '\n') pos++;

        const char *line = src + ls;
        usize llen = le - ls;
        if (llen > 0 && line[llen - 1] == '\r') llen--;

        if (llen >= 3 && line[0] == '.' && line[1] == '\\' && line[2] == '"') continue;
        if (llen >= 1 && line[0] == '.') {
            const char *p = line + 1;
            const char *end = line + llen;
            char mac[16]; usize mp = 0;
            while (p < end && *p != ' ' && *p != '\t' && mp + 1 < sizeof(mac)) mac[mp++] = *p++;
            mac[mp] = 0;

            if (psh_strcmp(mac, "TH") == 0) {
                char title[48], sec_s[8];
                roff_copy_arg(&p, end, title, sizeof(title));
                roff_copy_arg(&p, end, sec_s, sizeof(sec_s));
                u8 sec = (sec_s[0] >= '1' && sec_s[0] <= '9') ? (u8)(sec_s[0] - '0') : 1;
                if (col > 0) { psh_buf_putc(out, '\n'); col = 0; }
                put_header_bar(out, title[0] ? title : "PAGE", sec);
                indent = 4; pending_tp = false;
            } else if (psh_strcmp(mac, "SH") == 0) {
                if (col > 0) { psh_buf_putc(out, '\n'); col = 0; }
                psh_buf_putc(out, '\n');
                while (p < end && (*p == ' ' || *p == '\t')) p++;
                for (const char *q = p; q < end; q++) {
                    if (*q != '"') psh_buf_putc(out, psh_toupper(*q));
                }
                psh_buf_putc(out, '\n');
                indent = 4; pending_tp = false;
            } else if (psh_strcmp(mac, "SS") == 0) {
                if (col > 0) { psh_buf_putc(out, '\n'); col = 0; }
                psh_buf_puts(out, "  ");
                while (p < end && (*p == ' ' || *p == '\t')) p++;
                for (const char *q = p; q < end; q++) {
                    if (*q != '"') psh_buf_putc(out, *q);
                }
                psh_buf_putc(out, '\n');
                indent = 4; pending_tp = false;
            } else if (psh_strcmp(mac, "PP") == 0 || psh_strcmp(mac, "P") == 0 || psh_strcmp(mac, "LP") == 0) {
                if (col > 0) { psh_buf_putc(out, '\n'); col = 0; }
                psh_buf_putc(out, '\n');
                indent = 4; pending_tp = false;
            } else if (psh_strcmp(mac, "TP") == 0) {
                if (col > 0) { psh_buf_putc(out, '\n'); col = 0; }
                psh_buf_putc(out, '\n');
                indent = 4; pending_tp = true;
            } else if (psh_strcmp(mac, "BR") == 0 || psh_strcmp(mac, "IR") == 0 ||
                       psh_strcmp(mac, "B") == 0 || psh_strcmp(mac, "I") == 0) {
                char tok[128]; usize tp = 0;
                while (p < end && (*p == ' ' || *p == '\t')) p++;
                while (p < end && tp + 1 < sizeof(tok)) {
                    if (*p != '"') tok[tp++] = *p;
                    p++;
                }
                tok[tp] = 0;
                roff_wrap_emit(out, tok, tp, &col, indent);
                if (pending_tp) { psh_buf_putc(out, '\n'); col = 0; indent = 8; pending_tp = false; }
            }
            continue;
        }

        if (llen == 0) {
            if (col > 0) { psh_buf_putc(out, '\n'); col = 0; }
            psh_buf_putc(out, '\n');
            pending_tp = false;
            continue;
        }
        roff_wrap_emit(out, line, llen, &col, indent);
        if (pending_tp) {
            psh_buf_putc(out, '\n'); col = 0; indent = 8; pending_tp = false;
        }
    }
    if (col > 0) psh_buf_putc(out, '\n');
}

static bool try_ramfs_man(PosixShell *sh, const char *topic, u8 section,
                          char *found_path, usize path_cap, PshBuf *out) {
    static const u8 secs[] = { 1, 5, 7 };
    char cand[PSH_MAX_PATH];
    for (int i = 0; i < 3; i++) {
        if (section != 0 && secs[i] != section) continue;
        psh_copy_lim(cand, "/usr/share/man/man", sizeof(cand));
        usize cl = psh_strlen(cand);
        if (cl + 2 < sizeof(cand)) { cand[cl++] = (char)('0' + secs[i]); cand[cl] = 0; }
        psh_cat_lim(cand, "/", sizeof(cand));
        psh_cat_lim(cand, topic, sizeof(cand));
        psh_cat_lim(cand, ".", sizeof(cand));
        cl = psh_strlen(cand);
        if (cl + 2 < sizeof(cand)) { cand[cl++] = (char)('0' + secs[i]); cand[cl] = 0; }
        i64 got = psh_vfs_read(sh, cand, sh->cmd_tmp_c.data, PSH_IO_CAP);
        if (got >= 0) {
            if (found_path) psh_copy_lim(found_path, cand, path_cap);
            if (out) man_render_roff(sh->cmd_tmp_c.data, (usize)got, out);
            return true;
        }
    }
    psh_copy_lim(cand, "/etc/man/", sizeof(cand));
    psh_cat_lim(cand, topic, sizeof(cand));
    i64 got = psh_vfs_read(sh, cand, sh->cmd_tmp_c.data, PSH_IO_CAP);
    if (got >= 0) {
        if (found_path) psh_copy_lim(found_path, cand, path_cap);
        if (out) man_render_roff(sh->cmd_tmp_c.data, (usize)got, out);
        return true;
    }
    return false;
}

i32 man_cmd_apropos(PosixShell *sh, int argc, char **argv, PshBuf *out, PshBuf *err) {
    (void)sh;
    if (argc < 2) { psh_buf_puts(err, "usage: apropos <keyword>\n"); return 2; }
    const char *kw = argv[1];
    u32 hits = 0;
    for (usize i = 0; i < g_man_count; i++) {
        const ManPage *pg = &g_man_pages[i];
        if (ci_substr(pg->name, kw) ||
            (pg->aliases && ci_substr(pg->aliases, kw)) ||
            ci_substr(pg->summary, kw) ||
            (pg->description && ci_substr(pg->description, kw))) {
            psh_buf_puts(out, pg->name);
            psh_buf_puts(out, " (");
            psh_buf_put_u64(out, pg->section);
            psh_buf_puts(out, ") - ");
            psh_buf_puts(out, pg->summary);
            psh_buf_putc(out, '\n');
            hits++;
        }
    }
    if (hits == 0) {
        psh_buf_puts(err, kw);
        psh_buf_puts(err, ": nothing appropriate\n");
        return 1;
    }
    return 0;
}

i32 man_cmd_whatis(PosixShell *sh, int argc, char **argv, PshBuf *out, PshBuf *err) {
    (void)sh;
    if (argc < 2) { psh_buf_puts(err, "usage: whatis <topic>...\n"); return 2; }
    i32 rc = 0;
    for (int i = 1; i < argc; i++) {
        const ManPage *pg = man_find(argv[i], 0);
        if (!pg) {
            psh_buf_puts(err, argv[i]);
            psh_buf_puts(err, ": nothing appropriate\n");
            rc = 1;
            continue;
        }
        psh_buf_puts(out, pg->name);
        psh_buf_puts(out, " (");
        psh_buf_put_u64(out, pg->section);
        psh_buf_puts(out, ") - ");
        psh_buf_puts(out, pg->summary);
        psh_buf_putc(out, '\n');
    }
    return rc;
}

i32 man_cmd_man(PosixShell *sh, int argc, char **argv, PshBuf *out, PshBuf *err) {
    if (argc < 2) {
        psh_buf_puts(err, "usage: man [section] <topic> | -k <kw> | -f <topic> | -l | -w <topic>\n");
        return 2;
    }
    if (psh_strcmp(argv[1], "-l") == 0 || psh_strcmp(argv[1], "--list") == 0) {
        for (usize i = 0; i < g_man_count; i++) {
            psh_buf_puts(out, g_man_pages[i].name);
            psh_buf_puts(out, " (");
            psh_buf_put_u64(out, g_man_pages[i].section);
            psh_buf_puts(out, ") - ");
            psh_buf_puts(out, g_man_pages[i].summary);
            psh_buf_putc(out, '\n');
        }
        return 0;
    }
    if (psh_strcmp(argv[1], "-k") == 0) {
        if (argc < 3) { psh_buf_puts(err, "usage: man -k <keyword>\n"); return 2; }
        char *sub[2] = { (char *)"apropos", argv[2] };
        return man_cmd_apropos(sh, 2, sub, out, err);
    }
    if (psh_strcmp(argv[1], "-f") == 0) {
        if (argc < 3) { psh_buf_puts(err, "usage: man -f <topic>\n"); return 2; }
        char *sub[2] = { (char *)"whatis", argv[2] };
        return man_cmd_whatis(sh, 2, sub, out, err);
    }
    bool where = false;
    int i = 1;
    if (psh_strcmp(argv[i], "-w") == 0) { where = true; i++; }
    if (i >= argc) { psh_buf_puts(err, "man: missing topic\n"); return 2; }

    u8 sec = 0;
    const char *topic = argv[i];
    if (i + 1 < argc && argv[i][0] >= '1' && argv[i][0] <= '9' && argv[i][1] == 0) {
        sec = (u8)(argv[i][0] - '0');
        topic = argv[i + 1];
    }

    char found[PSH_MAX_PATH];
    if (where) {
        if (try_ramfs_man(sh, topic, sec, found, sizeof(found), NULL)) {
            psh_buf_puts(out, found); psh_buf_putc(out, '\n'); return 0;
        }
        const ManPage *pg = man_find(topic, sec);
        if (pg) {
            psh_buf_puts(out, "builtin:"); psh_buf_puts(out, pg->name);
            psh_buf_putc(out, '('); psh_buf_put_u64(out, pg->section); psh_buf_puts(out, ")\n");
            return 0;
        }
        psh_buf_puts(err, "No manual entry for "); psh_buf_puts(err, topic); psh_buf_putc(err, '\n');
        return 1;
    }

    if (try_ramfs_man(sh, topic, sec, NULL, 0, out)) return 0;
    const ManPage *pg = man_find(topic, sec);
    if (!pg) {
        psh_buf_puts(err, "No manual entry for "); psh_buf_puts(err, topic); psh_buf_putc(err, '\n');
        return 1;
    }
    man_format_page(pg, out);
    return 0;
}
