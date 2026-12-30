#ifndef SHELL_WORD_SCAN_H
#define SHELL_WORD_SCAN_H

#include <stdbool.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include "common/stack_guard.h"

/* Where an expansion ends in raw shell text. Quotes and nested expansions hide
 * closers, so `$(echo ")")`, `${x:-"}"}` and `${x:-${y}}` all need more than a
 * depth count. The lexer, the parser and the word expander must agree on this,
 * or a recorded substitution stops lining up with its word.
 *
 * Each takes the offset just past the opener and returns the offset just past
 * the closer, or SHELL_SCAN_UNTERMINATED. */
#define SHELL_SCAN_UNTERMINATED ((size_t)-1)

/* The most levels of `$(`, `${`, `$((`, `<(` and `>(`, one inside another. Each is read again when the
 * one around it runs, so what a level costs grows with how many there are. */
#define SHELL_SCAN_MOST_LEVELS 1000

/* What to do about text that goes deeper than that, or than the stack has room for. It counts as
 * unterminated too. A file that includes this says so first. */
#ifndef SHELL_SCAN_TOO_DEEP
#error "define SHELL_SCAN_TOO_DEEP() before including word_scan.h"
#endif

#if defined(__GNUC__) || defined(__clang__)
#define SHELL_SCAN_FN static __attribute__((unused))
#else
#define SHELL_SCAN_FN static
#endif

/* One reading of a text. `$((` is read as arithmetic, and again as a command if it turns out to be
 * none, and so is every `$((` in it: twice the work for each level, and 30 levels took minutes. So
 * from the first one that is no arithmetic on, where each `$(` ends is kept, by its offset. */
typedef struct {
    const char *s;
    size_t len;
    size_t *ends;
    int levels;
    bool too_deep;
} ShellScan;

SHELL_SCAN_FN size_t shellScanDollarParenIn(ShellScan *scan, size_t i);
SHELL_SCAN_FN size_t shellScanBraceParamIn(ShellScan *scan, size_t i, bool in_double);
SHELL_SCAN_FN size_t shellScanArithmeticIn(ShellScan *scan, size_t i);

SHELL_SCAN_FN size_t shellScanSingleQuoted(const char *s, size_t len, size_t i) {
    while (i < len && s[i] != '\'') {
        i++;
    }
    return i < len ? i + 1 : SHELL_SCAN_UNTERMINATED;
}

SHELL_SCAN_FN size_t shellScanBacktick(const char *s, size_t len, size_t i) {
    while (i < len && s[i] != '`') {
        i += s[i] == '\\' ? 2 : 1;
    }
    return i < len ? i + 1 : SHELL_SCAN_UNTERMINATED;
}

/* What follows \u (up to 4 hexadecimal digits) or \U (up to 8), written to out as UTF-8: up to 6 bytes. Returns the
 * offset past the digits, which is `i` when there are none. */
SHELL_SCAN_FN size_t shellScanUnicode(const char *s, size_t len, size_t i, size_t most, char *out, size_t *out_len) {
    const size_t start = i;
    uint32_t value = 0;
    while (i < len && i - start < most && s[i] && strchr("0123456789abcdefABCDEF", s[i])) {
        const char d = s[i++];
        value = value * 16 + (uint32_t)(d <= '9' ? d - '0' : (d | 0x20) - 'a' + 10);
    }
    size_t n = 0;
    if (i > start && value < 0x80) {
        out[n++] = (char)value;
    } else if (i > start && value <= 0x7fffffff) {
        int more = 1;
        while (value >> (5 * more + 6)) {
            more++;
        }
        out[n++] = (char)((0xffu << (7 - more)) | (value >> (6 * more)));
        while (more-- > 0) {
            out[n++] = (char)(0x80 | ((value >> (6 * more)) & 0x3f));
        }
    }
    *out_len = n;
    return i;
}

/* The body of $'...', from just past the opening quote. Writes the decoded bytes to out
 * when given (it needs len - i bytes) and returns the offset past the closing quote. A
 * NUL ends the string; the rest of the quotes is still read. */
SHELL_SCAN_FN size_t shellScanAnsiC(const char *s, size_t len, size_t i, char *out, size_t *out_len) {
    size_t n = 0;
    bool stopped = false;
    while (i < len && s[i] != '\'') {
        unsigned char c = (unsigned char)s[i++];
        int value = c;
        bool keep_backslash = false;
        if (c == '\\' && i < len) {
            unsigned char esc = (unsigned char)s[i++];
            switch (esc) {
                case 'a': value = '\a'; break;
                case 'b': value = '\b'; break;
                case 'e':
                case 'E': value = 27; break;
                case 'f': value = '\f'; break;
                case 'n': value = '\n'; break;
                case 'r': value = '\r'; break;
                case 't': value = '\t'; break;
                case 'v': value = '\v'; break;
                case '\\':
                case '\'':
                case '"':
                case '?': value = esc; break;
                case 'x': {
                    int digits = 0;
                    value = 0;
                    while (digits < 2 && i < len && strchr("0123456789abcdefABCDEF", s[i]) && s[i]) {
                        char d = s[i++];
                        value = value * 16 + (d <= '9' ? d - '0' : ((d | 0x20) - 'a' + 10));
                        digits++;
                    }
                    if (digits == 0) {
                        keep_backslash = true;
                        value = 'x';
                    }
                    break;
                }
                case 'u':
                case 'U': {
                    char bytes[6];
                    size_t count = 0;
                    const size_t behind = shellScanUnicode(s, len, i, esc == 'u' ? 4 : 8, bytes, &count);
                    if (behind == i) {
                        keep_backslash = true;
                        value = esc;
                        break;
                    }
                    i = behind;
                    stopped = stopped || (count == 1 && !bytes[0]);
                    for (size_t k = 0; out && !stopped && k < count; ++k) {
                        out[n++] = bytes[k];
                    }
                    continue;
                }
                case 'c':
                    if (i < len) {
                        char ctl = s[i++];
                        value = ctl == '?' ? 127 : (ctl & 0x1f);
                    } else {
                        value = 'c';
                    }
                    break;
                default:
                    if (esc >= '0' && esc <= '7') {
                        int digits = 1;
                        value = esc - '0';
                        while (digits < 3 && i < len && s[i] >= '0' && s[i] <= '7') {
                            value = value * 8 + (s[i++] - '0');
                            digits++;
                        }
                        value &= 0xff;
                    } else {
                        keep_backslash = true;
                        value = esc;
                    }
                    break;
            }
        }
        if (value == 0) {
            stopped = true;
        }
        if (out && !stopped) {
            if (keep_backslash) {
                out[n++] = '\\';
            }
            out[n++] = (char)value;
        }
    }
    if (out_len) {
        *out_len = n;
    }
    return i < len ? i + 1 : SHELL_SCAN_UNTERMINATED;
}

/* Whether there is room for one more level. */
SHELL_SCAN_FN bool shellScanEnter(ShellScan *scan) {
    if (scan->too_deep || scan->levels == SHELL_SCAN_MOST_LEVELS || pscalStackLow()) {
        scan->too_deep = true;
        return false;
    }
    scan->levels++;
    return true;
}

/* s[i] is `$`. Returns i + 1 when no bracketed expansion starts there. */
SHELL_SCAN_FN size_t shellScanDollarIn(ShellScan *scan, size_t i, bool in_double) {
    const char *s = scan->s;
    size_t len = scan->len;
    if (i + 1 >= len) {
        return i + 1;
    }
    if (s[i + 1] == '\'' && !in_double) {
        return shellScanAnsiC(s, len, i + 2, NULL, NULL);
    }
    if (s[i + 1] != '{' && s[i + 1] != '(') {
        return i + 1;
    }
    if (scan->ends && scan->ends[i]) {
        return scan->ends[i];
    }
    if (!shellScanEnter(scan)) {
        return SHELL_SCAN_UNTERMINATED;
    }
    size_t end = SHELL_SCAN_UNTERMINATED;
    if (s[i + 1] == '{') {
        end = shellScanBraceParamIn(scan, i + 2, in_double);
    } else {
        if (i + 2 < len && s[i + 2] == '(') {
            end = shellScanArithmeticIn(scan, i + 3);
            if (end == SHELL_SCAN_UNTERMINATED && !scan->ends) {
                scan->ends = (size_t *)calloc(len, sizeof(size_t));
            }
        }
        if (end == SHELL_SCAN_UNTERMINATED) {
            end = shellScanDollarParenIn(scan, i + 2);
        }
        if (scan->ends) {
            scan->ends[i] = end;
        }
    }
    scan->levels--;
    return end;
}

SHELL_SCAN_FN size_t shellScanDoubleQuotedIn(ShellScan *scan, size_t i) {
    const char *s = scan->s;
    size_t len = scan->len;
    while (i < len) {
        char c = s[i];
        if (c == '"') {
            return i + 1;
        }
        if (c == '\\') {
            i += 2;
        } else if (c == '`') {
            i = shellScanBacktick(s, len, i + 1);
        } else if (c == '$') {
            i = shellScanDollarIn(scan, i, true);
        } else {
            i++;
        }
        if (i == SHELL_SCAN_UNTERMINATED) {
            return i;
        }
    }
    return SHELL_SCAN_UNTERMINATED;
}

/* Only `${` nests inside a parameter expansion: a plain `{` does not. */
SHELL_SCAN_FN size_t shellScanBraceParamIn(ShellScan *scan, size_t i, bool in_double) {
    const char *s = scan->s;
    size_t len = scan->len;
    while (i < len) {
        char c = s[i];
        if (c == '}') {
            return i + 1;
        }
        if (c == '\\') {
            i += 2;
        } else if (c == '\'' && !in_double) {
            i = shellScanSingleQuoted(s, len, i + 1);
        } else if (c == '"') {
            i = shellScanDoubleQuotedIn(scan, i + 1);
        } else if (c == '`') {
            i = shellScanBacktick(s, len, i + 1);
        } else if (c == '$') {
            i = shellScanDollarIn(scan, i, in_double);
        } else {
            i++;
        }
        if (i == SHELL_SCAN_UNTERMINATED) {
            return i;
        }
    }
    return SHELL_SCAN_UNTERMINATED;
}

/* After `$((` or `((`: two openers are pending. Refuses text whose last two
 * closers are not adjacent, which makes it `$( (cmd); cmd )` or a nested subshell. */
SHELL_SCAN_FN size_t shellScanArithmeticIn(ShellScan *scan, size_t i) {
    const char *s = scan->s;
    size_t len = scan->len;
    int depth = 2;
    while (i < len) {
        char c = s[i];
        if (c == '(') {
            depth++;
            i++;
        } else if (c == ')') {
            depth--;
            if (depth == 1) {
                return (i + 1 < len && s[i + 1] == ')') ? i + 2 : SHELL_SCAN_UNTERMINATED;
            }
            i++;
        } else if (c == '\\') {
            i += 2;
        } else if (c == '\'') {
            i = shellScanSingleQuoted(s, len, i + 1);
        } else if (c == '"') {
            i = shellScanDoubleQuotedIn(scan, i + 1);
        } else if (c == '`') {
            i = shellScanBacktick(s, len, i + 1);
        } else if (c == '$') {
            i = shellScanDollarIn(scan, i, false);
        } else {
            i++;
        }
        if (i == SHELL_SCAN_UNTERMINATED) {
            return i;
        }
    }
    return SHELL_SCAN_UNTERMINATED;
}

SHELL_SCAN_FN bool shellScanIsWordEnd(const char *s, size_t len, size_t i) {
    return i >= len || strchr(" \t\r\n;&|()<>", s[i]) != NULL;
}

SHELL_SCAN_FN bool shellScanWordIs(const char *s, size_t len, size_t i, const char *word) {
    size_t n = strlen(word);
    return i + n <= len && memcmp(s + i, word, n) == 0 && shellScanIsWordEnd(s, len, i + n);
}

/* A command inside `$(...)` may hold a case statement, whose patterns close a
 * parenthesis they never opened. `)` at a case's own depth is one of those. */
SHELL_SCAN_FN size_t shellScanDollarParenIn(ShellScan *scan, size_t i) {
    const char *s = scan->s;
    size_t len = scan->len;
    size_t end = SHELL_SCAN_UNTERMINATED;
    int few_cases[8];
    int *case_depths = few_cases;
    size_t case_capacity = sizeof(few_cases) / sizeof(few_cases[0]);
    size_t case_count = 0;
    int depth = 1;
    bool word_start = true;
    bool command_pos = true;
    while (i < len) {
        char c = s[i];
        switch (c) {
            case '(':
                /* <(cmd) and >(cmd) are commands of their own, as $(cmd) is. */
                if (i > 0 && (s[i - 1] == '<' || s[i - 1] == '>')) {
                    if (!shellScanEnter(scan)) {
                        goto done;
                    }
                    i = shellScanDollarParenIn(scan, i + 1);
                    scan->levels--;
                    if (i == SHELL_SCAN_UNTERMINATED) {
                        goto done;
                    }
                } else {
                    depth++;
                    i++;
                }
                word_start = command_pos = true;
                continue;
            case ')':
                i++;
                word_start = command_pos = true;
                if (case_count > 0 && depth == case_depths[case_count - 1]) {
                    continue;
                }
                if (--depth == 0) {
                    end = i;
                    goto done;
                }
                continue;
            case ' ':
            case '\t':
            case '\r':
                i++;
                word_start = true;
                continue;
            case '\n':
            case ';':
            case '&':
            case '|':
                i++;
                word_start = command_pos = true;
                continue;
            case '#':
                if (word_start) {
                    while (i < len && s[i] != '\n') {
                        i++;
                    }
                    continue;
                }
                break;
            default:
                break;
        }
        if (word_start) {
            if (case_count > 0 && shellScanWordIs(s, len, i, "esac")) {
                case_count--;
                command_pos = false;
                word_start = false;
                i += 4;
                continue;
            }
            if (command_pos) {
                if (shellScanWordIs(s, len, i, "case")) {
                    if (case_count == case_capacity) {
                        int *grown = (int *)malloc(case_capacity * 2 * sizeof(int));
                        if (!grown) {
                            goto done;
                        }
                        memcpy(grown, case_depths, case_count * sizeof(int));
                        if (case_depths != few_cases) {
                            free(case_depths);
                        }
                        case_depths = grown;
                        case_capacity *= 2;
                    }
                    case_depths[case_count++] = depth;
                    command_pos = false;
                    word_start = false;
                    i += 4;
                    continue;
                }
                command_pos = shellScanWordIs(s, len, i, "then") || shellScanWordIs(s, len, i, "do") ||
                              shellScanWordIs(s, len, i, "else") || shellScanWordIs(s, len, i, "elif") ||
                              shellScanWordIs(s, len, i, "if") || shellScanWordIs(s, len, i, "while") ||
                              shellScanWordIs(s, len, i, "until") || shellScanWordIs(s, len, i, "!") ||
                              shellScanWordIs(s, len, i, "{");
            }
        }
        word_start = false;
        if (c == '\\') {
            i += 2;
        } else if (c == '\'') {
            i = shellScanSingleQuoted(s, len, i + 1);
        } else if (c == '"') {
            i = shellScanDoubleQuotedIn(scan, i + 1);
        } else if (c == '`') {
            i = shellScanBacktick(s, len, i + 1);
        } else if (c == '$') {
            i = shellScanDollarIn(scan, i, false);
        } else {
            i++;
        }
        if (i == SHELL_SCAN_UNTERMINATED) {
            goto done;
        }
    }
done:
    if (case_depths != few_cases) {
        free(case_depths);
    }
    return end;
}

/* From behind the `[` of NAME[SUBSCRIPT]: past the `]` that closes it. */
SHELL_SCAN_FN size_t shellScanSubscriptIn(ShellScan *scan, size_t i) {
    const char *s = scan->s;
    size_t len = scan->len;
    int depth = 1;
    while (i < len) {
        char c = s[i];
        if (c == ']') {
            i++;
            if (--depth == 0) {
                return i;
            }
        } else if (c == '\\') {
            i += 2;
        } else if (c == '\'') {
            i = shellScanSingleQuoted(s, len, i + 1);
        } else if (c == '"') {
            i = shellScanDoubleQuotedIn(scan, i + 1);
        } else if (c == '`') {
            i = shellScanBacktick(s, len, i + 1);
        } else if (c == '$') {
            i = shellScanDollarIn(scan, i, false);
        } else {
            depth += c == '[' ? 1 : 0;
            i++;
        }
        if (i == SHELL_SCAN_UNTERMINATED) {
            return i;
        }
    }
    return SHELL_SCAN_UNTERMINATED;
}

/* What everything outside this file calls: a reading of its own each. */
SHELL_SCAN_FN size_t shellScanDone(ShellScan *scan, size_t end) {
    free(scan->ends);
    if (scan->too_deep && end == SHELL_SCAN_UNTERMINATED) {
        SHELL_SCAN_TOO_DEEP();
    }
    return end;
}

SHELL_SCAN_FN size_t shellScanDollarParen(const char *s, size_t len, size_t i) {
    ShellScan scan = {s, len, NULL, 0, false};
    return shellScanDone(&scan, shellScanDollarParenIn(&scan, i));
}

SHELL_SCAN_FN size_t shellScanBraceParam(const char *s, size_t len, size_t i, bool in_double) {
    ShellScan scan = {s, len, NULL, 0, false};
    return shellScanDone(&scan, shellScanBraceParamIn(&scan, i, in_double));
}

SHELL_SCAN_FN size_t shellScanArithmetic(const char *s, size_t len, size_t i) {
    ShellScan scan = {s, len, NULL, 0, false};
    return shellScanDone(&scan, shellScanArithmeticIn(&scan, i));
}

SHELL_SCAN_FN size_t shellScanDollar(const char *s, size_t len, size_t i, bool in_double) {
    ShellScan scan = {s, len, NULL, 0, false};
    return shellScanDone(&scan, shellScanDollarIn(&scan, i, in_double));
}

SHELL_SCAN_FN size_t shellScanDoubleQuoted(const char *s, size_t len, size_t i) {
    ShellScan scan = {s, len, NULL, 0, false};
    return shellScanDone(&scan, shellScanDoubleQuotedIn(&scan, i));
}

SHELL_SCAN_FN size_t shellScanSubscript(const char *s, size_t len, size_t i) {
    ShellScan scan = {s, len, NULL, 0, false};
    return shellScanDone(&scan, shellScanSubscriptIn(&scan, i));
}

#endif /* SHELL_WORD_SCAN_H */
