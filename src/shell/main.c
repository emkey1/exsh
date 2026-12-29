#include <ctype.h>
#include <errno.h>
#include <glob.h>
#include <limits.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <signal.h>
#include <pthread.h>
#include <termios.h>
#include <time.h>
#include <stdint.h>
#include <stdarg.h>
#include <wchar.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <dirent.h>
#include <pwd.h>
#if defined(PSCAL_TARGET_IOS)
#include <dlfcn.h>
#endif

void shellHistoryConfigurePersistenceFromEnv(void);
void shellHistoryLoadFromFile(void);

#include "shell/parser.h"
#include "shell/semantics.h"
#include "shell/codegen.h"
#include "shell/opt.h"
#include "shell/builtins.h"
#include "vm/vm.h"
#include "shell/runner.h"
#include "shell/interactive_width.h"
#include "core/preproc.h"
#include "core/build_info.h"
#include "core/cache.h"
#include "core/bundle.h"
#include "compiler/bytecode.h"
#include "backend_ast/builtin.h"
#include "ext_builtins/register.h"
#include "core/globals.h"
#include "core/utils.h"
#include "vm/vm.h"
#include "vm/vm_fx_policy.h"
#include "ext_builtins/plugin_loader.h"
#include "symbol/symbol.h"
#include "common/frontend_kind.h"
#include "common/runtime_tty.h"
#if defined(PSCAL_TARGET_IOS)
#include "common/path_truncate.h"
#define PATH_VIRTUALIZATION_NO_MACROS 1
#include "common/path_virtualization.h"
#undef PATH_VIRTUALIZATION_NO_MACROS
#include "runtime/vproc/vproc.h"
#include "runtime/vproc/tty/pscal_pty.h"
#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif
/* The iOS build run on a Mac, for tests, reads a host terminal; the apps read their tabs'. */
#if (defined(TARGET_OS_IPHONE) && TARGET_OS_IPHONE) || defined(PSCAL_MAC_APP)
#define EXSH_HOST_TERMINAL 0
#else
#define EXSH_HOST_TERMINAL 1
#endif
#if defined(__has_include)
#  if __has_include("PSCALRuntime.h")
#    include "PSCALRuntime.h"
#    define PSCAL_HAS_RUNTIME_INTERPOSE_BOOTSTRAP 1
#  else
#    define PSCAL_HAS_RUNTIME_INTERPOSE_BOOTSTRAP 0
#  endif
#else
#  define PSCAL_HAS_RUNTIME_INTERPOSE_BOOTSTRAP 0
#endif
#if !PSCAL_HAS_RUNTIME_INTERPOSE_BOOTSTRAP
#  if defined(__APPLE__)
extern void PSCALRuntimeInterposeBootstrap(void) __attribute__((weak_import));
#    if defined(PSCAL_TARGET_IOS)
extern void pscalRuntimeDebugLog(const char *message) __attribute__((weak_import));
#    endif
#  else
extern void PSCALRuntimeInterposeBootstrap(void) __attribute__((weak));
#    if defined(PSCAL_TARGET_IOS)
extern void pscalRuntimeDebugLog(const char *message) __attribute__((weak));
#    endif
#  endif
#endif
#endif

static _Thread_local struct termios gInteractiveOriginalTermios;
static _Thread_local volatile sig_atomic_t gInteractiveTermiosValid = 0;
static _Thread_local struct sigaction gInteractiveOldSigtstpAction;
static _Thread_local volatile sig_atomic_t gInteractiveHasOldSigtstp = 0;
/* A signal that ends the shell came while it waited at the prompt. */
static _Thread_local bool gPromptSignalEnded = false;
static _Thread_local bool gInteractiveLineDrawn = false;
/* The line as drawn ended on the last column of a row, so the cursor is already on a new row. */
static _Thread_local bool gInteractiveLineFilledRow = false;
/* What the last draw left on the screen: a hash of the prompt and the line, the line's length,
 * and whether the cursor was after its last glyph. A key typed at the end of that line is drawn
 * as the one glyph it adds. */
static _Thread_local uint64_t gInteractiveDrawnHash = 0;
static _Thread_local size_t gInteractiveDrawnLength = 0;
static _Thread_local bool gInteractiveDrawnAtEnd = false;
/* And for drawing only what changed: the line's bytes, a hash of the prompt, the width it was
 * drawn at, the column the cursor was left on and where the line ended. */
static _Thread_local char *gInteractiveDrawnText = NULL;
static _Thread_local size_t gInteractiveDrawnTextCap = 0;
static _Thread_local uint64_t gInteractiveDrawnPromptHash = 0;
static _Thread_local size_t gInteractiveDrawnWidth = 0;
static _Thread_local size_t gInteractiveDrawnCursorCol = 0;
static _Thread_local size_t gInteractiveDrawnEndRow = 0;
static _Thread_local size_t gInteractiveDrawnEndCol = 0;
/* A byte read while finishing a UTF-8 character that turned out not to belong to it: the editor
 * takes it as the next key. */
static _Thread_local int gInteractivePendingByte = -1;

static void shellSetPromptReadActive(bool active) {
#if defined(PSCAL_TARGET_IOS)
    int pid = vprocGetPidShim();
    if (pid <= 0) {
        pid = vprocGetShellSelfPid();
    }
    if (pid > 0) {
        vprocSetShellPromptReadActive(pid, active);
    }
#else
    (void)active;
#endif
}

#if defined(PSCAL_TARGET_IOS)
static _Thread_local VProc *gShellSelfVproc = NULL;
static _Thread_local bool gShellSelfVprocActivated = false;
static _Thread_local int gShellNestedDepth = 0;
static void shellNotifyPromptReady(void);
static void shellDebugLog(const char *message) {
    if (!message || message[0] == '\0') {
        return;
    }
#if defined(__APPLE__)
    static void (*log_line)(const char *message) = NULL;
    static int log_line_checked = 0;
    if (!log_line_checked) {
        log_line_checked = 1;
        log_line = (void (*)(const char *))dlsym(RTLD_DEFAULT, "PSCALRuntimeLogLine");
    }
    if (log_line) {
        log_line(message);
        return;
    }
#endif
    if (&pscalRuntimeDebugLog != NULL) {
        pscalRuntimeDebugLog(message);
    }
}

static void shellDebugLogf(const char *format, ...) {
    char buffer[1024];
    va_list args;
    va_start(args, format);
    int written = vsnprintf(buffer, sizeof(buffer), format, args);
    va_end(args);
    if (written <= 0) {
        return;
    }
#if defined(__APPLE__)
    static void (*log_line)(const char *message) = NULL;
    static int log_line_checked = 0;
    if (!log_line_checked) {
        log_line_checked = 1;
        log_line = (void (*)(const char *))dlsym(RTLD_DEFAULT, "PSCALRuntimeLogLine");
    }
    if (log_line) {
        log_line(buffer);
        return;
    }
#endif
    if (&pscalRuntimeDebugLog != NULL) {
        pscalRuntimeDebugLog(buffer);
    }
}

static void shellAdoptControllingTty(VProcSessionStdio *session_stdio) {
    if (!session_stdio) {
        return;
    }
    struct pscal_fd *tty_fd = session_stdio->stdin_pscal_fd
        ? session_stdio->stdin_pscal_fd
        : session_stdio->pty_slave;
    if (!tty_fd || !tty_fd->ops || !tty_fd->ops->ioctl) {
        return;
    }
    int rc = tty_fd->ops->ioctl(tty_fd, TIOCSCTTY_, NULL);
    if (rc < 0 && getenv("PSCALI_VPROC_DEBUG")) {
        shellDebugLogf("[vproc] TIOCSCTTY failed rc=%d\n", rc);
    }
}
static void shellSetupSelfVproc(void) {
    if (gShellSelfVproc) {
        return;
    }

    VProcSessionStdio *session_stdio = vprocSessionStdioCurrent();
    bool is_default_stdio = vprocSessionStdioIsDefault(session_stdio);
    if (session_stdio && is_default_stdio &&
        session_stdio->stdin_host_fd < 0 &&
        session_stdio->stdout_host_fd < 0 &&
        session_stdio->stderr_host_fd < 0) {
        vprocSessionStdioInit(session_stdio, 0);
    }
    if (session_stdio && is_default_stdio && vprocSessionStdioNeedsRefresh(session_stdio)) {
        vprocSessionStdioRefresh(session_stdio, 0);
    }

    int kernel_pid = vprocEnsureKernelPid();
    if (kernel_pid > 0 && session_stdio && session_stdio->kernel_pid <= 0) {
        session_stdio->kernel_pid = kernel_pid;
    }
    if (session_stdio && is_default_stdio) {
        vprocSessionStdioSetDefault(session_stdio);
    }

    int session_stdin = (session_stdio && session_stdio->stdin_host_fd >= 0) ? session_stdio->stdin_host_fd : -2;
    int session_stdout = (session_stdio && session_stdio->stdout_host_fd >= 0) ? session_stdio->stdout_host_fd : -1;
    int session_stderr = (session_stdio && session_stdio->stderr_host_fd >= 0) ? session_stdio->stderr_host_fd : -1;
    bool use_pscal_stdio = session_stdio && session_stdio->stdin_pscal_fd;
    if (getenv("PSCALI_VPROC_DEBUG")) {
        shellDebugLogf("[vproc] setup self stdio=%p default=%d pscal=%d host=(%d,%d,%d)\n",
                       (void *)session_stdio,
                       session_stdio ? (int)vprocSessionStdioIsDefault(session_stdio) : -1,
                       use_pscal_stdio ? 1 : 0,
                       session_stdin,
                       session_stdout,
                       session_stderr);
    }
    if (use_pscal_stdio) {
        session_stdin = -2;
        session_stdout = -2;
        session_stderr = -2;
    }
    if (gShellSelfVproc) {
        if (!gShellSelfVprocActivated) {
            vprocActivate(gShellSelfVproc);
            gShellSelfVprocActivated = true;
        }
        if (use_pscal_stdio) {
            (void)vprocAdoptPscalStdio(gShellSelfVproc,
                                       session_stdio->stdin_pscal_fd,
                                       session_stdio->stdout_pscal_fd,
                                       session_stdio->stderr_pscal_fd);
            shellAdoptControllingTty(session_stdio);
        }
        return;
    }

    VProcOptions opts = vprocDefaultOptions();
    opts.stdin_fd = session_stdin;
    opts.stdout_fd = session_stdout;
    opts.stderr_fd = session_stderr;
    int shell_pid_hint = vprocReservePid();
    opts.pid_hint = shell_pid_hint;
    gShellSelfVproc = vprocCreate(&opts);
    if (!gShellSelfVproc) {
        /* Some iOS entrypoints may not have stdio wired up at the time the
         * shell starts. Fall back to /dev/null for stdin so we still get a
         * stable session leader entry for job control and process listings. */
        opts.stdin_fd = -2;
        gShellSelfVproc = vprocCreate(&opts);
    }
    if (gShellSelfVproc) {
        vprocRegisterThread(gShellSelfVproc, pthread_self());
        int shell_pid = vprocPid(gShellSelfVproc);
        vprocSetShellSelfPid(shell_pid);
        vprocSetShellSelfTid(pthread_self());
        if (kernel_pid > 0 && kernel_pid != shell_pid) {
            vprocSetParent(shell_pid, kernel_pid);
        }
        (void)vprocSetSid(shell_pid, shell_pid);
        (void)vprocSetPgid(shell_pid, shell_pid);
        (void)vprocSetForegroundPgid(shell_pid, shell_pid);
        vprocSetCommandLabel(shell_pid, "shell");
        vprocRegisterTidHint(shell_pid, pthread_self());
        vprocSetUnwindsItself(shell_pid, true);
        /* Always activate the shell's vproc so shims and stdio inheritance work
         * consistently for pipelines and background workers. */
        vprocActivate(gShellSelfVproc);
        if (use_pscal_stdio) {
            (void)vprocAdoptPscalStdio(gShellSelfVproc,
                                       session_stdio->stdin_pscal_fd,
                                       session_stdio->stdout_pscal_fd,
                                       session_stdio->stderr_pscal_fd);
            shellAdoptControllingTty(session_stdio);
        }
        gShellSelfVprocActivated = true;
    } else if (shell_pid_hint > 0) {
        /* Ensure the shell has a stable synthetic pid even if the fd table
         * could not be initialised. */
        vprocSetShellSelfPid(shell_pid_hint);
        vprocSetShellSelfTid(pthread_self());
        if (kernel_pid > 0 && kernel_pid != shell_pid_hint) {
            vprocSetParent(shell_pid_hint, kernel_pid);
        }
        (void)vprocSetSid(shell_pid_hint, shell_pid_hint);
        (void)vprocSetPgid(shell_pid_hint, shell_pid_hint);
        (void)vprocSetForegroundPgid(shell_pid_hint, shell_pid_hint);
        vprocSetCommandLabel(shell_pid_hint, "shell");
        vprocRegisterTidHint(shell_pid_hint, pthread_self());
        if (getenv("PSCALI_VPROC_DEBUG")) {
            shellDebugLogf("[vproc] shell self-vproc init failed; using pid=%d without fd table\n", shell_pid_hint);
        }
    }
}

static void shellTeardownSelfVproc(int status) {
    if (!gShellSelfVproc) {
        return;
    }
    extern VProcSessionStdio *vprocSessionStdioCurrent(void);
    VProcSessionStdio *session_stdio = vprocSessionStdioCurrent();
    int sid = vprocGetSid(vprocPid(gShellSelfVproc));
    if (sid <= 0) {
        sid = vprocGetSid(vprocGetShellSelfPid());
    }
    if (sid > 0) {
        vprocTerminateSession(sid);
    }
    if (gShellSelfVprocActivated) {
        vprocDeactivate();
        gShellSelfVprocActivated = false;
    }
    int shell_pid = vprocPid(gShellSelfVproc);
    vprocMarkExit(gShellSelfVproc, status);
    if (shell_pid > 0) {
        /* The interactive shell has no external waiter; retire its synthetic
         * task entry eagerly so stale parent/sid state does not linger. */
        vprocDiscard(shell_pid);
    }
    vprocDestroy(gShellSelfVproc);
    gShellSelfVproc = NULL;
    if (session_stdio) {
        if (session_stdio->stdin_host_fd >= 0) close(session_stdio->stdin_host_fd);
        if (session_stdio->stdout_host_fd >= 0) close(session_stdio->stdout_host_fd);
        if (session_stdio->stderr_host_fd >= 0) close(session_stdio->stderr_host_fd);
        session_stdio->stdin_host_fd = -1;
        session_stdio->stdout_host_fd = -1;
        session_stdio->stderr_host_fd = -1;
    }

    vprocSetKernelPid(0);
}

static void shellEnsureSelfVprocActive(void) {
    if (!gShellSelfVproc || gShellNestedDepth > 0) {
        return;
    }
    int self_pid = vprocPid(gShellSelfVproc);
    if (self_pid > 0) {
        vprocSetShellSelfPid(self_pid);
        vprocSetShellSelfTid(pthread_self());
    }
    VProc *current = vprocCurrent();
    if (current == gShellSelfVproc) {
        return;
    }
    size_t unwind_steps = 0;
    while (current && current != gShellSelfVproc && unwind_steps < 64) {
        vprocDeactivate();
        unwind_steps++;
        current = vprocCurrent();
    }
    if (current != gShellSelfVproc) {
        vprocActivate(gShellSelfVproc);
    }
    gShellSelfVprocActivated = true;
}
#endif

static bool interactiveUpdateScratch(char **scratch, const char *buffer, size_t length);
static size_t interactiveCommonPrefixLength(char **items, size_t count);

static int interactiveTerminalWidth(void) {
    struct winsize ws;
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0 && ws.ws_col > 0) {
        return ws.ws_col;
    }
    const char *columns_env = getenv("COLUMNS");
    if (columns_env && *columns_env) {
        char *endptr = NULL;
        long value = strtol(columns_env, &endptr, 10);
        if (endptr && *endptr == '\0' && value > 0 && value <= INT_MAX) {
            return (int)value;
        }
    }
    return 80;
}

/* Where \n, \r or \t leaves the cursor. A tab stops at the last column, it doesn't wrap. */
static void interactiveAdvanceControl(size_t term_width,
                                      size_t *row,
                                      size_t *col,
                                      unsigned char ch) {
    if (!row || !col) {
        return;
    }
    if (ch == '\n') {
        (*row)++;
        *col = 0;
        return;
    }
    if (ch == '\r') {
        *col = 0;
        return;
    }
    size_t next_tab_stop = ((*col) / 8 + 1) * 8;
    if (term_width > 0 && next_tab_stop >= term_width) {
        next_tab_stop = term_width - 1;
    }
    *col = next_tab_stop;
}

/* A terminal wraps when the next glyph arrives, not when the last column fills, so col equals
 * term_width while a row is full and nothing has followed it. A glyph that doesn't fit in what is
 * left of a row goes to the next row whole. */
static void interactiveWrapForGlyph(size_t term_width, size_t *row, size_t *col, size_t width) {
    if (width > 0 && term_width > 0 && *col + width > term_width) {
        (*row)++;
        *col = 0;
    }
}

static const unsigned char *interactiveSkipAnsiSequence(const unsigned char *p) {
    if (!p || *p != '\033') {
        return p;
    }
    ++p;
    if (!*p) {
        return p;
    }

    if (*p == '[') {
        ++p;
        while (*p && !(*p >= '@' && *p <= '~')) {
            ++p;
        }
        if (*p) {
            ++p;
        }
        return p;
    }

    if (*p == ']' || *p == 'P' || *p == '^' || *p == '_') {
        ++p;
        while (*p) {
            if (*p == '\a') {
                ++p;
                break;
            }
            if (*p == '\033' && p[1] == '\\') {
                p += 2;
                break;
            }
            ++p;
        }
        return p;
    }

    if ((*p >= '(' && *p <= '/') || *p == '%') {
        ++p;
        if (*p) {
            ++p;
        }
        return p;
    }

    if (*p) {
        ++p;
    }
    return p;
}

static bool interactiveInCodeRanges(uint32_t cp, const InteractiveCodeRange *ranges, size_t count) {
    size_t lo = 0;
    size_t hi = count;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (cp < ranges[mid].lo) {
            hi = mid;
        } else if (cp > ranges[mid].hi) {
            lo = mid + 1;
        } else {
            return true;
        }
    }
    return false;
}

/* The cells a glyph takes and the bytes it is. The terminal decodes UTF-8 whatever this shell's
 * locale says, and the shell runs in the C locale, where mbrtowc hands back each byte and wcwidth
 * calls it unprintable: the terminal gives the prompt's ⚡ two cells, and it used to count as
 * none. A byte that starts no character is one byte and one cell. */
static int interactiveGlyphWidth(const char *s, size_t max_len, size_t *out_bytes) {
    if (out_bytes) {
        *out_bytes = 1;
    }
    if (!s || max_len == 0) {
        return 0;
    }
    const unsigned char *u = (const unsigned char *)s;
    if (u[0] < 0x80) {
        return (u[0] >= 0x20 && u[0] < 0x7F) ? 1 : 0;
    }
    size_t expected = 0;
    uint32_t cp = 0;
    if (u[0] >= 0xC2 && u[0] <= 0xDF) {
        expected = 2;
        cp = u[0] & 0x1Fu;
    } else if (u[0] >= 0xE0 && u[0] <= 0xEF) {
        expected = 3;
        cp = u[0] & 0x0Fu;
    } else if (u[0] >= 0xF0 && u[0] <= 0xF4) {
        expected = 4;
        cp = u[0] & 0x07u;
    }
    if (expected == 0 || expected > max_len) {
        return 1;
    }
    for (size_t i = 1; i < expected; ++i) {
        if ((u[i] & 0xC0) != 0x80) {
            return 1;
        }
        cp = (cp << 6) | (u[i] & 0x3Fu);
    }
    if (out_bytes) {
        *out_bytes = expected;
    }
    if (cp < 0xA0 ||
        interactiveInCodeRanges(cp,
                                kInteractiveZeroWidthRanges,
                                sizeof(kInteractiveZeroWidthRanges) / sizeof(kInteractiveZeroWidthRanges[0]))) {
        return 0;
    }
    return interactiveInCodeRanges(cp,
                                   kInteractiveWideRanges,
                                   sizeof(kInteractiveWideRanges) / sizeof(kInteractiveWideRanges[0]))
               ? 2
               : 1;
}

/* The cursor moves and deletes by the glyph: half a character left behind is a cell the terminal
 * and this count disagree on. Marks that take no cell stay with the glyph they follow. */
static size_t interactivePrevGlyph(const char *buffer, size_t cursor) {
    while (cursor > 0) {
        size_t start = cursor - 1;
        while (start > 0 && cursor - start < 4 && ((unsigned char)buffer[start] & 0xC0) == 0x80) {
            start--;
        }
        size_t bytes = 1;
        int width = interactiveGlyphWidth(buffer + start, cursor - start, &bytes);
        if (bytes != cursor - start) {
            return cursor - 1;
        }
        cursor = start;
        if (width > 0 || (unsigned char)buffer[start] < 0x80) {
            break;
        }
    }
    return cursor;
}

static size_t interactiveNextGlyph(const char *buffer, size_t length, size_t cursor) {
    if (cursor >= length) {
        return length;
    }
    size_t bytes = 1;
    (void)interactiveGlyphWidth(buffer + cursor, length - cursor, &bytes);
    cursor += bytes;
    while (cursor < length && (unsigned char)buffer[cursor] >= 0x80) {
        if (interactiveGlyphWidth(buffer + cursor, length - cursor, &bytes) > 0) {
            break;
        }
        cursor += bytes;
    }
    return cursor;
}

static void interactiveComputeDisplayMetrics(const char *prompt,
                                             const char *buffer,
                                             size_t length,
                                             size_t cursor,
                                             size_t term_width,
                                             size_t *out_cursor_row,
                                             size_t *out_cursor_col,
                                             size_t *out_end_row,
                                             size_t *out_end_col,
                                             bool *out_filled_row) {
    size_t row = 0;
    size_t col = 0;

    if (prompt) {
        const char *p = prompt;
        while (*p) {
            if ((unsigned char)*p == '\033') {
                const unsigned char *next = interactiveSkipAnsiSequence((const unsigned char *)p);
                if (next == (const unsigned char *)p) {
                    ++p;
                } else {
                    p = (const char *)next;
                }
                continue;
            }
            if (*p == '\n' || *p == '\r' || *p == '\t') {
                interactiveAdvanceControl(term_width, &row, &col, (unsigned char)*p);
                ++p;
                continue;
            }
            size_t bytes = 1;
            int width = interactiveGlyphWidth(p, strlen(p), &bytes);
            interactiveWrapForGlyph(term_width, &row, &col, (size_t)width);
            col += (size_t)width;
            p += bytes;
        }
    }

    if (buffer && length > 0) {
        size_t byte_index = 0;
        while (byte_index < length) {
            unsigned char c = (unsigned char)buffer[byte_index];
            bool control = (c == '\n' || c == '\r' || c == '\t');
            size_t bytes = 1;
            int width = 0;
            if (!control) {
                width = interactiveGlyphWidth(buffer + byte_index, length - byte_index, &bytes);
                interactiveWrapForGlyph(term_width, &row, &col, (size_t)width);
            }
            if (byte_index <= cursor && cursor < byte_index + bytes && out_cursor_row && out_cursor_col) {
                bool row_full = term_width > 0 && col >= term_width;
                *out_cursor_row = row_full ? row + 1 : row;
                *out_cursor_col = row_full ? 0 : col;
            }
            if (control) {
                interactiveAdvanceControl(term_width, &row, &col, c);
            } else {
                col += (size_t)width;
            }
            byte_index += bytes;
        }
    }

    /* Text that ends on the last column ends on the next row, once the redraw has made the
     * terminal wrap. */
    bool filled_row = term_width > 0 && col >= term_width;
    if (filled_row) {
        row++;
        col = 0;
    }

    if (cursor >= length && out_cursor_row && out_cursor_col) {
        *out_cursor_row = row;
        *out_cursor_col = col;
    }

    if (out_end_row) {
        *out_end_row = row;
    }
    if (out_end_col) {
        *out_end_col = col;
    }
    if (out_filled_row) {
        *out_filled_row = filled_row;
    }
}

static int shellTcgetattr(int fd, struct termios *termios) {
#if defined(PSCAL_TARGET_IOS)
    if (!termios) {
        errno = EINVAL;
        return -1;
    }
#if defined(TIOCGETA)
    if (vprocIoctlShim(fd, TIOCGETA, termios) == 0) {
        return 0;
    }
#elif defined(TCGETS)
    if (vprocIoctlShim(fd, TCGETS, termios) == 0) {
        return 0;
    }
#endif
#endif
    return tcgetattr(fd, termios);
}

static int shellTcsetattr(int fd, int action, const struct termios *termios) {
#if defined(PSCAL_TARGET_IOS)
    if (!termios) {
        errno = EINVAL;
        return -1;
    }
    unsigned long cmd = 0;
#if defined(TIOCSETA) && defined(TIOCSETAW) && defined(TIOCSETAF)
    switch (action) {
        case TCSANOW:
            cmd = TIOCSETA;
            break;
        case TCSADRAIN:
            cmd = TIOCSETAW;
            break;
        case TCSAFLUSH:
            cmd = TIOCSETAF;
            break;
    }
#elif defined(TCSETS) && defined(TCSETSW) && defined(TCSETSF)
    switch (action) {
        case TCSANOW:
            cmd = TCSETS;
            break;
        case TCSADRAIN:
            cmd = TCSETSW;
            break;
        case TCSAFLUSH:
            cmd = TCSETSF;
            break;
    }
#endif
    if (cmd != 0) {
        if (vprocIoctlShim(fd, cmd, (void *)termios) == 0) {
            return 0;
        }
    }
#endif
    return tcsetattr(fd, action, termios);
}

static void interactiveRestoreTerminal(void) {
    if (gInteractiveTermiosValid) {
        /* Not a flush: the lines pasted after this one are on their way to the next prompt. */
        (void)shellTcsetattr(STDIN_FILENO, TCSADRAIN, &gInteractiveOriginalTermios);
        gInteractiveTermiosValid = 0;
    }
}

static void interactiveRestoreSigtstpHandler(void) {
    if (gInteractiveHasOldSigtstp) {
        (void)sigaction(SIGTSTP, &gInteractiveOldSigtstpAction, NULL);
        gInteractiveHasOldSigtstp = 0;
    }
}

/* exsh's release, MAJOR.MINOR.PATCH from VERSION, given by the build. */
#ifndef EXSH_RELEASE_VERSION
#define EXSH_RELEASE_VERSION "unknown"
#endif

static const char *SHELL_USAGE =
    "EXtensible SHell (sh/bash/zsh replacement)\n\n"
    "Usage: exsh <options> <script.sh> [args...]\n"
    "   Options:\n"
    "     -c <command> [arg0] [args...]  Execute command string. Optional arg0 becomes $0.\n"
    "     -s [args...]                Read the commands from standard input.\n"
    "     -a -e -f -m -u -v -x -B -C -E -T, -o <name>\n"
    "                                 As `set` with them; + in place of - turns one off. They combine: -euc.\n"
    "     -O <name>                   As `shopt -s <name>`; +O turns it off.\n"
    "     -n                          Check the syntax, run nothing.\n"
    "     -i                          Read the startup file and be interactive, whatever is run.\n"
    "     -l, --login                 Read /etc/profile and ~/.profile first; --noprofile does not.\n"
    "     --rcfile <file>, --norc     Another startup file than ~/.exshrc, or none.\n"
    "     --                          End of the options.\n"
    "     --version, or -v alone      Display version information.\n"
    "     --dump-ast-json             Dump parsed AST as JSON.\n"
    "     --dump-bytecode             Disassemble generated bytecode.\n"
    "     --dump-bytecode-only        Disassemble bytecode and exit.\n"
    "     --dump-ext-builtins         List builtin commands.\n"
    "     --no-cache                  Compile fresh; neither read nor write cached bytecode.\n"
    "     --native                    Translate the script to C, compile it with the system C compiler\n"
    "                                 (cached in ~/.pscal/native_cache) and run that; the VM if it fails.\n"
    "     --prune-cache               Remove cached bytecode whose source file is gone, then exit.\n"
    "     --semantic-warnings         Emit semantic analysis warnings.\n"
    "     --vm-trace-head=N           Trace first N VM instructions.\n"
    "     --verbose                 Print compilation/cache status messages.\n"
    "     --bundle <script> [-o <out>]  Write the script as one executable (this shell plus its\n"
    "                                 bytecode and text) instead of running it; <out> defaults\n"
    "                                 to the script's name without extension.\n"
    "     --build <script> [-o <out>]   As --bundle, and the script translated to C and compiled with\n"
    "                                 the system C compiler goes in too; the executable runs that.\n"
    "     -d                          Enable verbose VM error diagnostics.\n";

#ifndef PSCAL_NO_CLI_ENTRYPOINTS
/* Set by main() when this executable is a bundle (core/bundle.h): exsh_main
 * runs the script it carries, with every word after argv[0] a positional
 * parameter, and reads no options. */
static PSCAL_THREAD_LOCAL PscalBundle *s_self_bundle = NULL;
#endif

static ssize_t shellReadFd(int fd, void *buf, size_t count) {
    if (count == 0) {
        return 0;
    }
#if defined(PSCAL_TARGET_IOS)
    return vprocReadShim(fd, buf, count);
#else
    return read(fd, buf, count);
#endif
}

static char *readStreamFd(int fd) {
    if (fd < 0) {
        return NULL;
    }
    size_t capacity = 4096;
    char *buffer = (char *)malloc(capacity);
    if (!buffer) {
        return NULL;
    }
    size_t length = 0;
    while (true) {
        if (capacity - length <= 1) {
            size_t new_capacity = capacity * 2;
            char *new_buffer = (char *)realloc(buffer, new_capacity);
            if (!new_buffer) {
                free(buffer);
                return NULL;
            }
            buffer = new_buffer;
            capacity = new_capacity;
        }
        size_t chunk_size = capacity - length - 1;
        ssize_t read_count = shellReadFd(fd, buffer + length, chunk_size);
        if (read_count < 0) {
            if (errno == EINTR) {
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                usleep(1000);
                continue;
            }
            free(buffer);
            return NULL;
        }
        if (read_count == 0) {
            break;
        }
        length += (size_t)read_count;
    }
    shellDropNulls(buffer, length);
    return buffer;
}

static char *readLineFd(int fd, ssize_t *out_len, int *out_error) {
    if (out_len) {
        *out_len = 0;
    }
    if (out_error) {
        *out_error = 0;
    }
    if (fd < 0) {
        if (out_error) {
            *out_error = EBADF;
        }
        return NULL;
    }
    size_t capacity = 128;
    char *buffer = (char *)malloc(capacity);
    if (!buffer) {
        if (out_error) {
            *out_error = ENOMEM;
        }
        return NULL;
    }
    size_t length = 0;
    while (true) {
        unsigned char ch = 0;
        ssize_t read_count = shellReadFd(fd, &ch, 1);
        if (read_count < 0) {
            if (errno == EINTR) {
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                usleep(1000);
                continue;
            }
            if (out_error) {
                *out_error = errno;
            }
            free(buffer);
            return NULL;
        }
        if (read_count == 0) {
            if (length == 0) {
                free(buffer);
                return NULL;
            }
            break;
        }
        if (length + 2 > capacity) {
            size_t new_capacity = capacity * 2;
            char *new_buffer = (char *)realloc(buffer, new_capacity);
            if (!new_buffer) {
                if (out_error) {
                    *out_error = ENOMEM;
                }
                free(buffer);
                return NULL;
            }
            buffer = new_buffer;
            capacity = new_capacity;
        }
        buffer[length++] = (char)ch;
        if (ch == '\n') {
            break;
        }
    }
    buffer[length] = '\0';
    if (out_len) {
        *out_len = (ssize_t)length;
    }
    return buffer;
}

static bool promptBufferEnsureCapacity(char **buffer, size_t *capacity, size_t needed) {
    if (!buffer || !capacity) {
        return false;
    }
    if (needed <= *capacity) {
        return true;
    }
    size_t new_capacity = *capacity ? *capacity : 64;
    while (new_capacity < needed) {
        if (new_capacity > SIZE_MAX / 2) {
            new_capacity = needed;
            break;
        }
        new_capacity *= 2;
    }
    char *new_buffer = (char *)realloc(*buffer, new_capacity);
    if (!new_buffer) {
        return false;
    }
    *buffer = new_buffer;
    *capacity = new_capacity;
    return true;
}

static bool promptBufferAppendChar(char **buffer,
                                   size_t *length,
                                   size_t *capacity,
                                   char c) {
    if (!buffer || !length || !capacity) {
        return false;
    }
    size_t needed = (*length) + 2;
    if (!promptBufferEnsureCapacity(buffer, capacity, needed)) {
        return false;
    }
    (*buffer)[*length] = c;
    (*length)++;
    (*buffer)[*length] = '\0';
    return true;
}

static bool promptBufferAppendString(char **buffer,
                                     size_t *length,
                                     size_t *capacity,
                                     const char *text) {
    if (!text) {
        return true;
    }
    size_t text_len = strlen(text);
    if (text_len == 0) {
        return true;
    }
    size_t needed = (*length) + text_len + 1;
    if (!promptBufferEnsureCapacity(buffer, capacity, needed)) {
        return false;
    }
    memcpy((*buffer) + *length, text, text_len);
    *length += text_len;
    (*buffer)[*length] = '\0';
    return true;
}

static bool shellRunStartupFile(const char *rc_path, const ShellRunOptions *base_options, int *out_status);

static bool shellRunStartupConfig(const ShellRunOptions *base_options, int *out_status) {
    if (out_status) {
        *out_status = EXIT_SUCCESS;
    }
    const char *skip_rc = getenv("EXSH_SKIP_RC");
    if (skip_rc && skip_rc[0] && strcmp(skip_rc, "0") != 0) {
        return false;
    }
    const char *no_rc = getenv("EXSH_NO_RC");
    if (no_rc && no_rc[0] && strcmp(no_rc, "0") != 0) {
        return false;
    }
    const char *home = getenv("HOME");
    if (!home || !*home) {
        return false;
    }
    size_t home_len = strlen(home);
    const char *rc_name = ".exshrc";
    bool needs_separator = (home_len > 0 && home[home_len - 1] == '/') ? false : true;
    size_t rc_name_len = strlen(rc_name);
    size_t path_len = home_len + (needs_separator ? 1 : 0) + rc_name_len + 1;
    char *rc_path = (char *)malloc(path_len);
    if (!rc_path) {
        return false;
    }
    if (needs_separator) {
        int written = snprintf(rc_path, path_len, "%s/%s", home, rc_name);
        if (written < 0 || (size_t)written >= path_len) {
            free(rc_path);
            return false;
        }
    } else {
        int written = snprintf(rc_path, path_len, "%s%s", home, rc_name);
        if (written < 0 || (size_t)written >= path_len) {
            free(rc_path);
            return false;
        }
    }
    const char *disable_name = ".exshrc.disable";
    size_t disable_len = strlen(disable_name);
    size_t disable_path_len = home_len + (needs_separator ? 1 : 0) + disable_len + 1;
    char *disable_path = (char *)malloc(disable_path_len);
    if (disable_path) {
        if (needs_separator) {
            snprintf(disable_path, disable_path_len, "%s/%s", home, disable_name);
        } else {
            snprintf(disable_path, disable_path_len, "%s%s", home, disable_name);
        }
        if (access(disable_path, F_OK) == 0) {
            fprintf(stderr,
                    "exsh: startup file disabled by '%s'\n",
                    disable_path);
            free(disable_path);
            free(rc_path);
            return false;
        }
        free(disable_path);
    }
    const bool exits = shellRunStartupFile(rc_path, base_options, out_status);
    free(rc_path);
    return exits;
}

/* True when the file ended the shell, with *OUT_STATUS. */
static bool shellRunStartupFile(const char *rc_path, const ShellRunOptions *base_options, int *out_status) {
    if (access(rc_path, F_OK) != 0) {
        return false;
    }
    size_t source_length = 0;
    char *source = pscalReadTextFile(rc_path, &source_length);
    if (!source) {
        fprintf(stderr, "exsh: %s: %s\n", rc_path, strerror(errno));
        return false;
    }
    shellDropNulls(source, source_length);
    if (source[0] == '#' && source[1] == '!') {
        const char *line_end = strchr(source, '\n');
        size_t line_len = line_end ? (size_t)(line_end - source) : strlen(source);
        bool looks_like_exsh = false;
        if (line_len > 2) {
            const char *interp = source + 2;
            const char *interp_end = source + line_len;
            for (const char *p = interp; p + 3 < interp_end; ++p) {
                if (p[0] == 'e' && p[1] == 'x' && p[2] == 's' && p[3] == 'h') {
                    looks_like_exsh = true;
                    break;
                }
            }
        }
        if (!looks_like_exsh) {
            fprintf(stderr,
                    "exsh: skipping startup file '%s' (non-exsh shebang)\n",
                    rc_path);
            free(source);
            return false;
        }
    }

    ShellRunOptions rc_options = {0};
    if (base_options) {
        rc_options.verbose_errors = base_options->verbose_errors;
        rc_options.frontend_path = base_options->frontend_path;
        rc_options.suppress_warnings = base_options->suppress_warnings;
    } else {
        rc_options.suppress_warnings = true;
    }
    rc_options.no_cache = 1;
    rc_options.keep_line_state = true;
    rc_options.quiet = base_options ? base_options->quiet : true;

    const char *restore_path = (base_options && base_options->frontend_path)
                                   ? base_options->frontend_path
                                   : NULL;
    gParamCount = 0;
    gParamValues = NULL;
    shellRuntimeSetArg0(rc_path);
    shellRuntimeSetScriptName(rc_path);
    bool exit_requested = false;
    /* It is sourced as far as `return` goes, as ~/.bashrc is. */
    shellRuntimePushScript();
    int status = shellRunSource(source, rc_path, &rc_options, &exit_requested);
    shellRuntimePopScript();
    shellRuntimeSetScriptName(NULL);
    free(source);
    shellRuntimeSetArg0(restore_path);
    if (out_status) {
        *out_status = status;
    }
    return exit_requested;
}

static bool promptBufferAppendTime(char **buffer,
                                   size_t *length,
                                   size_t *capacity,
                                   const char *format) {
    time_t now = time(NULL);
    struct tm tm_info;
    struct tm *tm_ptr = localtime(&now);
    if (!tm_ptr) {
        return true;
    }
    tm_info = *tm_ptr;
    char formatted[64];
    size_t written = strftime(formatted, sizeof(formatted), format, &tm_info);
    if (written == 0) {
        return true;
    }
    formatted[written] = '\0';
    return promptBufferAppendString(buffer, length, capacity, formatted);
}

static bool promptBufferAppendWorkingDir(char **buffer,
                                         size_t *length,
                                         size_t *capacity,
                                         bool basename_only) {
    char cwd[PATH_MAX];
#if defined(PSCAL_TARGET_IOS)
    if (!pscalPathVirtualized_getcwd(cwd, sizeof(cwd))) {
#else
    if (!getcwd(cwd, sizeof(cwd))) {
#endif
        return true;
    }
    char display[PATH_MAX + 2];
    strncpy(display, cwd, sizeof(display));
    display[sizeof(display) - 1] = '\0';

    const char *home = getenv("HOME");
    if (home && *home) {
        size_t home_len = strlen(home);
        if (home_len > 0 && strncmp(display, home, home_len) == 0 &&
            (display[home_len] == '/' || display[home_len] == '\0')) {
            char replaced[PATH_MAX + 2];
            replaced[0] = '~';
            size_t rest_len = strlen(display + home_len);
            if (rest_len > sizeof(replaced) - 2) {
                rest_len = sizeof(replaced) - 2;
            }
            memcpy(replaced + 1, display + home_len, rest_len + 1);
            strncpy(display, replaced, sizeof(display));
            display[sizeof(display) - 1] = '\0';
        }
    }

    size_t disp_len = strlen(display);
    while (disp_len > 1 && display[disp_len - 1] == '/') {
        display[disp_len - 1] = '\0';
        disp_len--;
    }

    const char *segment = display;
    if (basename_only) {
        if (strcmp(display, "~") == 0) {
            segment = "~";
        } else {
            char *slash = strrchr(display, '/');
            if (slash) {
                if (slash == display) {
                    if (slash[1] == '\0') {
                        segment = "/";
                    } else {
                        segment = slash + 1;
                    }
                } else if (slash[1] != '\0') {
                    segment = slash + 1;
                } else {
                    *slash = '\0';
                    slash = strrchr(display, '/');
                    if (!slash) {
                        segment = display;
                    } else if (slash[1] != '\0') {
                        segment = slash + 1;
                    } else if (slash == display) {
                        segment = "/";
                    }
                }
            }
        }
    }

    return promptBufferAppendString(buffer, length, capacity, segment);
}

#if defined(PSCAL_TARGET_IOS)
static int shellLookupUserNameFromContainerPasswd(uid_t uid, char *out, size_t out_len);
#endif

static char *shellFormatPrompt(const char *input) {
    if (!input) {
        return NULL;
    }
    char *buffer = NULL;
    size_t length = 0;
    size_t capacity = 0;

    for (size_t i = 0; input[i]; ++i) {
        char c = input[i];
        if (c != '\\') {
            if (!promptBufferAppendChar(&buffer, &length, &capacity, c)) {
                free(buffer);
                return NULL;
            }
            continue;
        }

        ++i;
        char next = input[i];
        if (next == '\0') {
            if (!promptBufferAppendChar(&buffer, &length, &capacity, '\\')) {
                free(buffer);
                return NULL;
            }
            break;
        }

        switch (next) {
            case '[':
            case ']':
                break;
            case '\\':
                if (!promptBufferAppendChar(&buffer, &length, &capacity, '\\')) {
                    free(buffer);
                    return NULL;
                }
                break;
            case 'a':
                if (!promptBufferAppendChar(&buffer, &length, &capacity, '\a')) {
                    free(buffer);
                    return NULL;
                }
                break;
            case 'e':
            case 'E':
                if (!promptBufferAppendChar(&buffer, &length, &capacity, '\033')) {
                    free(buffer);
                    return NULL;
                }
                break;
            case 'n':
                if (!promptBufferAppendChar(&buffer, &length, &capacity, '\n')) {
                    free(buffer);
                    return NULL;
                }
                break;
            case 'r':
                if (!promptBufferAppendChar(&buffer, &length, &capacity, '\r')) {
                    free(buffer);
                    return NULL;
                }
                break;
            case 't':
                if (!promptBufferAppendTime(&buffer, &length, &capacity, "%H:%M:%S")) {
                    free(buffer);
                    return NULL;
                }
                break;
            case 'T':
                if (!promptBufferAppendTime(&buffer, &length, &capacity, "%I:%M:%S")) {
                    free(buffer);
                    return NULL;
                }
                break;
            case '@':
                if (!promptBufferAppendTime(&buffer, &length, &capacity, "%I:%M%p")) {
                    free(buffer);
                    return NULL;
                }
                break;
            case 'A':
                if (!promptBufferAppendTime(&buffer, &length, &capacity, "%H:%M")) {
                    free(buffer);
                    return NULL;
                }
                break;
            case 'd':
                if (!promptBufferAppendTime(&buffer, &length, &capacity, "%a %b %d")) {
                    free(buffer);
                    return NULL;
                }
                break;
            case 'D':
                if (!promptBufferAppendTime(&buffer, &length, &capacity, "%m/%d/%y")) {
                    free(buffer);
                    return NULL;
                }
                break;
            case 'w':
                if (!promptBufferAppendWorkingDir(&buffer, &length, &capacity, false)) {
                    free(buffer);
                    return NULL;
                }
                break;
            case 'W':
                if (!promptBufferAppendWorkingDir(&buffer, &length, &capacity, true)) {
                    free(buffer);
                    return NULL;
                }
                break;
            case 'u': {
                const char *user = NULL;
#if defined(PSCAL_TARGET_IOS)
                char user_buf[128];
                if (shellLookupUserNameFromContainerPasswd(getuid(), user_buf, sizeof(user_buf)) == 0 &&
                    user_buf[0] != '\0') {
                    user = user_buf;
                } else if (vprocLookupPasswdName(getuid(), user_buf, sizeof(user_buf)) == 0 &&
                    user_buf[0] != '\0') {
                    user = user_buf;
                }
#endif
                if (!user || !*user) {
                    struct passwd *pw = getpwuid(getuid());
                    if (pw && pw->pw_name && *pw->pw_name) {
                        user = pw->pw_name;
                    }
                }
                if (!user || !*user) {
                    user = getenv("USER");
                }
                if (!user || !*user) {
                    user = getenv("USERNAME");
                }
                if (!user || !*user) {
                    user = getenv("LOGNAME");
                }
                if (user && *user) {
                    if (!promptBufferAppendString(&buffer, &length, &capacity, user)) {
                        free(buffer);
                        return NULL;
                    }
                }
                break;
            }
            case 'h':
            case 'H': {
                char hostname[256];
                if (gethostname(hostname, sizeof(hostname)) == 0) {
                    hostname[sizeof(hostname) - 1] = '\0';
                    if (next == 'h') {
                        char *dot = strchr(hostname, '.');
                        if (dot) {
                            *dot = '\0';
                        }
                    }
                    if (!promptBufferAppendString(&buffer, &length, &capacity, hostname)) {
                        free(buffer);
                        return NULL;
                    }
                }
                break;
            }
            case 's':
                if (!promptBufferAppendString(&buffer, &length, &capacity, "exsh")) {
                    free(buffer);
                    return NULL;
                }
                break;
            case '$': {
                char symbol = (geteuid() == 0) ? '#' : '$';
                if (!promptBufferAppendChar(&buffer, &length, &capacity, symbol)) {
                    free(buffer);
                    return NULL;
                }
                break;
            }
            case '0':
            case '1':
            case '2':
            case '3':
            case '4':
            case '5':
            case '6':
            case '7': {
                int value = next - '0';
                size_t consumed = 0;
                while (consumed < 2 && input[i + 1] >= '0' && input[i + 1] <= '7') {
                    value = (value * 8) + (input[i + 1] - '0');
                    ++i;
                    ++consumed;
                }
                if (!promptBufferAppendChar(&buffer, &length, &capacity, (char)value)) {
                    free(buffer);
                    return NULL;
                }
                break;
            }
            case 'x':
            case 'X': {
                int value = 0;
                size_t consumed = 0;
                while (consumed < 2) {
                    char hex = input[i + 1];
                    if (!isxdigit((unsigned char)hex)) {
                        break;
                    }
                    value *= 16;
                    if (hex >= '0' && hex <= '9') {
                        value += hex - '0';
                    } else {
                        value += 10 + (tolower((unsigned char)hex) - 'a');
                    }
                    ++i;
                    ++consumed;
                }
                if (consumed == 0) {
                    if (!promptBufferAppendChar(&buffer, &length, &capacity, next)) {
                        free(buffer);
                        return NULL;
                    }
                } else {
                    if (!promptBufferAppendChar(&buffer, &length, &capacity, (char)value)) {
                        free(buffer);
                        return NULL;
                    }
                }
                break;
            }
            default:
                if (!promptBufferAppendChar(&buffer, &length, &capacity, next)) {
                    free(buffer);
                    return NULL;
                }
                break;
        }
    }

    if (!buffer) {
        buffer = strdup("");
    }
    return buffer;
}

/* PS2, shown while a compound command typed over several lines is still open. */
static char *shellResolveContinuationPrompt(void) {
    const char *env_prompt = getenv("PS2");
    if (!env_prompt || !*env_prompt) {
        env_prompt = "> ";
    }
    char *formatted = shellFormatPrompt(env_prompt);
    if (formatted) {
        return formatted;
    }
    return strdup(env_prompt);
}

static char *shellResolveInteractivePrompt(void) {
    const char *env_prompt = getenv("PS1");
    if (!env_prompt || !*env_prompt) {
        env_prompt = "\\e[38;5;39mexsh\\e[0m \\e[1;35m\\W\\e[0m ⚡ ";
    }
    char *formatted = shellFormatPrompt(env_prompt);
    if (formatted) {
        return formatted;
    }
    return strdup(env_prompt);
}

#if defined(PSCAL_TARGET_IOS)
static const char *shellResolveEtcFilePath(const char *leaf, char *buf, size_t buf_len) {
    if (!leaf || !buf || buf_len == 0) {
        return NULL;
    }
    const char *direct = getenv("PSCALI_ETC_ROOT");
    if (direct && direct[0] == '/' &&
        snprintf(buf, buf_len, "%s/%s", direct, leaf) < (int)buf_len &&
        access(buf, R_OK) == 0) {
        return buf;
    }

    const char *container = getenv("PSCALI_CONTAINER_ROOT");
    const char *home = getenv("HOME");
    const char *roots[][3] = {
        { container, "Documents/etc", leaf },
        { container, "etc", leaf },
        { home, "Documents/etc", leaf },
        { home, "etc", leaf },
    };
    for (size_t i = 0; i < sizeof(roots) / sizeof(roots[0]); ++i) {
        const char *base = roots[i][0];
        const char *sub = roots[i][1];
        if (!base || base[0] != '/') {
            continue;
        }
        if (snprintf(buf, buf_len, "%s/%s/%s", base, sub, leaf) >= (int)buf_len) {
            continue;
        }
        if (access(buf, R_OK) == 0) {
            return buf;
        }
    }
    return NULL;
}

static int shellLookupUserNameFromContainerPasswd(uid_t uid, char *out, size_t out_len) {
    if (!out || out_len == 0) {
        return -1;
    }
    out[0] = '\0';

    char path[PATH_MAX];
    const char *passwd_path = shellResolveEtcFilePath("passwd", path, sizeof(path));
    if (!passwd_path) {
        return -1;
    }
    FILE *fp = fopen(passwd_path, "r");
    if (!fp) {
        return -1;
    }

    int found = -1;
    char *line = NULL;
    size_t cap = 0;
    while (getline(&line, &cap, fp) != -1) {
        if (line[0] == '#' || line[0] == '\n' || line[0] == '\0') {
            continue;
        }
        char *saveptr = NULL;
        char *tok_name = strtok_r(line, ":\n", &saveptr);
        (void)strtok_r(NULL, ":\n", &saveptr); /* passwd */
        char *tok_uid = strtok_r(NULL, ":\n", &saveptr);
        if (!tok_name || !tok_uid) {
            continue;
        }
        uid_t row_uid = (uid_t)strtoul(tok_uid, NULL, 10);
        if (row_uid != uid) {
            continue;
        }
        size_t name_len = strlen(tok_name);
        if (name_len < out_len) {
            memcpy(out, tok_name, name_len + 1);
            found = 0;
            break;
        }
    }

    free(line);
    fclose(fp);
    return found;
}
#endif

static void shellSyncIdentityEnvFromPasswd(void) {
    uid_t uid = getuid();
    const char *name = NULL;
#if defined(PSCAL_TARGET_IOS)
    char name_buf[128];
    if (shellLookupUserNameFromContainerPasswd(uid, name_buf, sizeof(name_buf)) == 0 &&
        name_buf[0] != '\0') {
        name = name_buf;
    } else if (vprocLookupPasswdName(uid, name_buf, sizeof(name_buf)) == 0 &&
        name_buf[0] != '\0') {
        name = name_buf;
    }
#endif
    if (!name || !*name) {
        struct passwd *pw = getpwuid(uid);
        if (pw && pw->pw_name && *pw->pw_name) {
            name = pw->pw_name;
        }
    }
    if (!name || !*name) {
        return;
    }
    setenv("USER", name, 1);
    setenv("LOGNAME", name, 1);
    setenv("USERNAME", name, 1);
}

static void shellWriteStdout(const char *buf, size_t len) {
    if (!buf || len == 0) {
        return;
    }
    size_t off = 0;
    while (off < len) {
#if defined(PSCAL_TARGET_IOS)
        ssize_t w = vprocWriteShim(STDOUT_FILENO, buf + off, len - off);
#else
        ssize_t w = write(STDOUT_FILENO, buf + off, len - off);
#endif
        if (w < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        if (w == 0) {
            break;
        }
        off += (size_t)w;
    }
}

static void shellWriteStdoutStr(const char *str) {
    if (!str) {
        return;
    }
    shellWriteStdout(str, strlen(str));
}

static void shellWriteStdoutChar(char ch) {
    shellWriteStdout(&ch, 1);
}

/* FNV-1a, carried on from `hash`. */
#define INTERACTIVE_HASH_SEED 1469598103934665603ull
static uint64_t interactiveHashBytes(uint64_t hash, const char *bytes, size_t len) {
    for (size_t i = 0; i < len; ++i) {
        hash ^= (unsigned char)bytes[i];
        hash *= 1099511628211ull;
    }
    return hash;
}

/* A draw's bytes, gathered for one write. With no memory (`data` NULL) each piece is written
 * as it comes. */
typedef struct {
    char *data;
    size_t len;
    size_t cap;
} InteractiveOut;

static void interactiveOutAppend(InteractiveOut *out, const char *bytes, size_t len) {
    if (len == 0) {
        return;
    }
    if (!out->data || out->len + len > out->cap) {
        if (out->data && out->len > 0) {
            shellWriteStdout(out->data, out->len);
            out->len = 0;
        }
        shellWriteStdout(bytes, len);
        return;
    }
    memcpy(out->data + out->len, bytes, len);
    out->len += len;
}

/* Keeps what was drawn, for the next draw to compare with. Without the memory for it the next
 * draw is a whole one. */
static void interactiveRememberDrawn(uint64_t prompt_hash, const char *buffer, size_t length,
                                     size_t term_width, size_t cursor_col, size_t end_row,
                                     size_t end_col) {
    gInteractiveDrawnPromptHash = prompt_hash;
    gInteractiveDrawnWidth = term_width;
    gInteractiveDrawnCursorCol = cursor_col;
    gInteractiveDrawnEndRow = end_row;
    gInteractiveDrawnEndCol = end_col;
    if (length + 1 > gInteractiveDrawnTextCap) {
        size_t cap = length + 64;
        char *grown = (char *)realloc(gInteractiveDrawnText, cap);
        if (!grown) {
            free(gInteractiveDrawnText);
            gInteractiveDrawnText = NULL;
            gInteractiveDrawnTextCap = 0;
            return;
        }
        gInteractiveDrawnText = grown;
        gInteractiveDrawnTextCap = cap;
    }
    if (length > 0) {
        memcpy(gInteractiveDrawnText, buffer, length);
    }
    gInteractiveDrawnText[length] = '\0';
}

static bool interactiveHasControlBytes(const char *text, size_t length) {
    for (size_t i = 0; i < length; ++i) {
        unsigned char c = (unsigned char)text[i];
        if (c < 0x20 || c == 0x7f) {
            return true;
        }
    }
    return false;
}

/* Moves the cursor from one row and column of the line to another. */
static void interactiveOutMove(InteractiveOut *out, size_t from_row, size_t from_col,
                               size_t to_row, size_t to_col) {
    char seq[32];
    if (to_row != from_row) {
        size_t n = to_row > from_row ? to_row - from_row : from_row - to_row;
        int len = snprintf(seq, sizeof(seq), "\033[%zu%c", n, to_row > from_row ? 'B' : 'A');
        interactiveOutAppend(out, seq, (size_t)len);
    }
    if (to_col != from_col) {
        if (to_col == 0) {
            interactiveOutAppend(out, "\r", 1);
        } else {
            size_t n = to_col > from_col ? to_col - from_col : from_col - to_col;
            int len = snprintf(seq, sizeof(seq), "\033[%zu%c", n, to_col > from_col ? 'C' : 'D');
            interactiveOutAppend(out, seq, (size_t)len);
        }
    }
}

/* An edit inside the line, a deletion or a cursor move, with the prompt and the width as they
 * were: the terminal keeps the glyphs before the first one that changed, so the draw starts
 * there, writes the rest of the line, clears what the old line left beyond its new end, and
 * puts the cursor back. Drawing the whole line for these redrew the prompt each time. A line
 * that ends on the last column, or holds a control character, is drawn whole. */
static bool interactiveDrawChanges(uint64_t prompt_hash, const char *prompt, const char *buffer,
                                   size_t length, size_t term_width, size_t previous_row,
                                   size_t cursor_row, size_t cursor_col, size_t end_row,
                                   size_t end_col, bool filled_row) {
    if (!gInteractiveLineDrawn || gInteractiveLineFilledRow || filled_row || term_width == 0 ||
        !gInteractiveDrawnText || prompt_hash != gInteractiveDrawnPromptHash ||
        term_width != gInteractiveDrawnWidth || gInteractiveDrawnLength >= gInteractiveDrawnTextCap ||
        interactiveHasControlBytes(gInteractiveDrawnText, gInteractiveDrawnLength) ||
        (buffer && interactiveHasControlBytes(buffer, length))) {
        return false;
    }
    const char *old = gInteractiveDrawnText;
    const size_t old_length = gInteractiveDrawnLength;
    size_t same = 0;
    const size_t shorter = old_length < length ? old_length : length;
    while (same < shorter && old[same] == buffer[same]) {
        ++same;
    }
    /* Start on a glyph's first byte. */
    while (same > 0 && same < length && ((unsigned char)buffer[same] & 0xC0) == 0x80) {
        --same;
    }
    while (same > 0 && same < old_length && ((unsigned char)old[same] & 0xC0) == 0x80) {
        --same;
    }
    size_t from_row = 0;
    size_t from_col = 0;
    interactiveComputeDisplayMetrics(prompt, buffer, same, same, term_width,
                                     &from_row, &from_col, NULL, NULL, NULL);

    InteractiveOut out;
    out.len = 0;
    out.cap = (length - same) + 64;
    out.data = (char *)malloc(out.cap);
    const bool old_ran_further = gInteractiveDrawnEndRow > end_row ||
        (gInteractiveDrawnEndRow == end_row && gInteractiveDrawnEndCol > end_col);
    size_t at_row = previous_row;
    size_t at_col = gInteractiveDrawnCursorCol;
    if (same < length || old_ran_further) {
        interactiveOutMove(&out, at_row, at_col, from_row, from_col);
        at_row = from_row;
        at_col = from_col;
        if (same < length) {
            interactiveOutAppend(&out, buffer + same, length - same);
            at_row = end_row;
            at_col = end_col;
        }
        if (old_ran_further) {
            interactiveOutAppend(&out, "\033[J", 3);
        }
    }
    /* Only the cursor moved: straight there. */
    interactiveOutMove(&out, at_row, at_col, cursor_row, cursor_col);
    if (out.data) {
        if (out.len > 0) {
            shellWriteStdout(out.data, out.len);
        }
        free(out.data);
    }
    return true;
}

/* Draws the prompt and the line again, from where the last draw left the cursor:
 * *displayed_prompt_lines is how many rows that is below the row the prompt starts on. */
static void redrawInteractiveLine(const char *prompt,
                                  const char *buffer,
                                  size_t length,
                                  size_t cursor,
                                  size_t *displayed_length,
                                  size_t *displayed_prompt_lines) {
    size_t previous_prompt_lines =
        displayed_prompt_lines ? *displayed_prompt_lines : 0;
    size_t term_width = (size_t)interactiveTerminalWidth();

    size_t cursor_row = 0;
    size_t cursor_col = 0;
    size_t end_row = 0;
    size_t end_col = 0;
    bool filled_row = false;
    interactiveComputeDisplayMetrics(prompt,
                                     buffer,
                                     length,
                                     cursor,
                                     term_width,
                                     &cursor_row,
                                     &cursor_col,
                                     &end_row,
                                     &end_col,
                                     &filled_row);

    /* The prompt and all of the line but its last byte, then that byte: the first is what the
     * last draw hashed if this line is that one with a key added at its end. */
    uint64_t hash_before_last = INTERACTIVE_HASH_SEED;
    if (prompt) {
        hash_before_last = interactiveHashBytes(hash_before_last, prompt, strlen(prompt));
    }
    const uint64_t prompt_hash = hash_before_last;
    if (buffer && length > 0) {
        hash_before_last = interactiveHashBytes(hash_before_last, buffer, length - 1);
    }
    const uint64_t hash_now = (buffer && length > 0)
        ? interactiveHashBytes(hash_before_last, buffer + length - 1, 1)
        : hash_before_last;

    /* A plain character typed at the end of the line, which stays on its row and short of the
     * last column: the terminal has everything else already, and the cursor is where the
     * character goes. Drawing the whole line again for each key cleared the screen below it
     * and printed the prompt again, in several writes a terminal could show one at a time. */
    if (gInteractiveLineDrawn && gInteractiveDrawnAtEnd && !gInteractiveLineFilledRow && !filled_row &&
        buffer && length > 0 && cursor == length && gInteractiveDrawnLength == length - 1 &&
        (unsigned char)buffer[length - 1] >= 0x20 && (unsigned char)buffer[length - 1] < 0x7f &&
        cursor_row == previous_prompt_lines && end_row == cursor_row && end_col == cursor_col &&
        hash_before_last == gInteractiveDrawnHash) {
        shellWriteStdout(buffer + length - 1, 1);
        if (displayed_length) {
            *displayed_length = length;
        }
        gInteractiveDrawnHash = hash_now;
        gInteractiveDrawnLength = length;
        interactiveRememberDrawn(prompt_hash, buffer, length, term_width, cursor_col, end_row, end_col);
        return;
    }

    if (interactiveDrawChanges(prompt_hash, prompt, buffer, length, term_width, previous_prompt_lines,
                               cursor_row, cursor_col, end_row, end_col, filled_row)) {
        if (displayed_length) {
            *displayed_length = length;
        }
        if (displayed_prompt_lines) {
            *displayed_prompt_lines = cursor_row;
        }
        gInteractiveDrawnHash = hash_now;
        gInteractiveDrawnLength = length;
        gInteractiveDrawnAtEnd = cursor == length;
        interactiveRememberDrawn(prompt_hash, buffer, length, term_width, cursor_col, end_row, end_col);
        return;
    }

    size_t rows_to_prompt = gInteractiveLineDrawn ? previous_prompt_lines : 0;
    const size_t rows_moved = end_row > cursor_row ? end_row - cursor_row : cursor_row - end_row;
    const size_t cols_moved = end_col > cursor_col ? end_col - cursor_col : cursor_col - end_col;
    const size_t prompt_len = prompt ? strlen(prompt) : 0;
    /* One write for the whole draw. Each move is three bytes; the rest is "\r", "\033[J" and
     * " \r". Without the memory for it the pieces go out one by one, as they used to. */
    InteractiveOut out;
    out.len = 0;
    out.cap = prompt_len + length + 3 * (rows_to_prompt + rows_moved + cols_moved) + 8;
    out.data = (char *)malloc(out.cap);

    for (size_t i = 0; i < rows_to_prompt; ++i) {
        interactiveOutAppend(&out, "\033[A", 3);
    }
    interactiveOutAppend(&out, "\r\033[J", 4);
    if (prompt) {
        interactiveOutAppend(&out, prompt, prompt_len);
    }
    if (buffer && length > 0) {
        interactiveOutAppend(&out, buffer, length);
    }
    if (filled_row) {
        /* The terminal's cursor is still on the last column, waiting for a glyph. A space takes
         * it to the next row, where the count above says it is, as readline does. */
        interactiveOutAppend(&out, " \r", 2);
    }

    for (size_t i = 0; i < rows_moved; ++i) {
        interactiveOutAppend(&out, end_row > cursor_row ? "\033[A" : "\033[B", 3);
    }
    for (size_t i = 0; i < cols_moved; ++i) {
        interactiveOutAppend(&out, end_col > cursor_col ? "\033[D" : "\033[C", 3);
    }
    if (out.data) {
        shellWriteStdout(out.data, out.len);
        free(out.data);
    }

    if (displayed_length) {
        *displayed_length = length;
    }
    if (displayed_prompt_lines) {
        *displayed_prompt_lines = cursor_row;
    }
    gInteractiveLineFilledRow = filled_row;
    gInteractiveLineDrawn = true;
    gInteractiveDrawnHash = hash_now;
    gInteractiveDrawnLength = length;
    gInteractiveDrawnAtEnd = cursor == length;
    interactiveRememberDrawn(prompt_hash, buffer, length, term_width, cursor_col, end_row, end_col);
}

/* Puts the cursor after the last glyph of the line. The line can run on below the cursor, and
 * what prints next must not land on it. */
static void interactiveMoveToLineEnd(const char *prompt,
                                     const char *buffer,
                                     size_t length,
                                     size_t cursor,
                                     size_t *displayed_length,
                                     size_t *displayed_prompt_lines) {
    if (cursor < length) {
        redrawInteractiveLine(prompt,
                              buffer,
                              length,
                              length,
                              displayed_length,
                              displayed_prompt_lines);
    }
}

/* Goes to the row below the line, for what prints next. The next redraw starts there. */
static void interactiveLeaveLine(const char *prompt,
                                 const char *buffer,
                                 size_t length,
                                 size_t cursor,
                                 size_t *displayed_length,
                                 size_t *displayed_prompt_lines) {
    interactiveMoveToLineEnd(prompt, buffer, length, cursor, displayed_length, displayed_prompt_lines);
    if (!gInteractiveLineFilledRow) {
        shellWriteStdoutChar('\n');
    }
    gInteractiveLineDrawn = false;
}

static bool interactiveEnsureCapacity(char **buffer, size_t *capacity, size_t needed) {
    if (!buffer || !capacity) {
        return false;
    }
    if (needed <= *capacity) {
        return true;
    }
    size_t new_capacity = *capacity ? *capacity : 128;
    while (new_capacity < needed) {
        if (new_capacity > SIZE_MAX / 2) {
            new_capacity = needed;
            break;
        }
        new_capacity *= 2;
    }
    char *new_buffer = (char *)realloc(*buffer, new_capacity);
    if (!new_buffer) {
        return false;
    }
    *buffer = new_buffer;
    *capacity = new_capacity;
    return true;
}

static bool interactiveSetKillBuffer(char **kill_buffer, const char *text, size_t length) {
    if (!kill_buffer) {
        return false;
    }
    char *replacement = NULL;
    if (text && length > 0) {
        replacement = (char *)malloc(length + 1);
        if (!replacement) {
            return false;
        }
        memcpy(replacement, text, length);
        replacement[length] = '\0';
    }
    free(*kill_buffer);
    *kill_buffer = replacement;
    return true;
}

static bool interactiveInsertText(char **buffer,
                                  size_t *length,
                                  size_t *capacity,
                                  size_t *cursor,
                                  const char *text,
                                  size_t text_len) {
    if (!buffer || !length || !capacity || !cursor || !text) {
        return false;
    }
    if (!interactiveEnsureCapacity(buffer, capacity, (*length) + text_len + 1)) {
        return false;
    }
    if (*cursor < *length) {
        memmove((*buffer) + *cursor + text_len,
                (*buffer) + *cursor,
                (*length) - *cursor);
    }
    memcpy((*buffer) + *cursor, text, text_len);
    *cursor += text_len;
    *length += text_len;
    (*buffer)[*length] = '\0';
    return true;
}

static bool interactiveMapMacOptionComposedRune(wchar_t wc, unsigned char *out_key) {
    if (!out_key) {
        return false;
    }
    switch ((uint32_t)wc) {
        case 0x0192: /* ƒ (Option+f) */
            *out_key = 'f';
            return true;
        case 0x222B: /* ∫ (Option+b) */
            *out_key = 'b';
            return true;
        case 0x2202: /* ∂ (Option+d) */
            *out_key = 'd';
            return true;
        case 0x2020: /* † (Option+t) */
            *out_key = 't';
            return true;
        case 0x2265: /* ≥ (Option+.) */
            *out_key = '.';
            return true;
        default:
            break;
    }
    return false;
}

/* Every key the editor reads comes through here, so a byte handed back by the UTF-8 reader is
 * the next one taken. */
static ssize_t interactiveReadKeyByte(unsigned char *out) {
    if (gInteractivePendingByte >= 0) {
        *out = (unsigned char)gInteractivePendingByte;
        gInteractivePendingByte = -1;
        return 1;
    }
    return shellRuntimeReadKey(STDIN_FILENO, out);
}

/* Reads the rest of the character a byte >= 0x80 starts. The shell runs in the C locale, so this
 * decodes UTF-8 itself; mbrtowc there gives each byte alone. Returns true with the code point
 * for a whole, well-formed character. Otherwise the bytes read so far are in `bytes` (at least
 * the first), to be taken literally as bash does, and a byte that could not continue the
 * character is kept for the next read. */
static bool interactiveReadUtf8Codepoint(unsigned char first,
                                         uint32_t *out_cp,
                                         char *bytes,
                                         size_t *out_len) {
    if (!out_cp || !bytes || !out_len) {
        return false;
    }
    bytes[0] = (char)first;
    *out_len = 1;
    *out_cp = first;
    if (first < 0x80) {
        return true;
    }

    size_t expected = 0;
    uint32_t cp = 0;
    unsigned char lo = 0x80, hi = 0xBF; /* the second byte's range (RFC 3629) */
    if (first >= 0xC2 && first <= 0xDF) {
        expected = 2;
        cp = first & 0x1Fu;
    } else if (first >= 0xE0 && first <= 0xEF) {
        expected = 3;
        cp = first & 0x0Fu;
        if (first == 0xE0) {
            lo = 0xA0;
        } else if (first == 0xED) {
            hi = 0x9F;
        }
    } else if (first >= 0xF0 && first <= 0xF4) {
        expected = 4;
        cp = first & 0x07u;
        if (first == 0xF0) {
            lo = 0x90;
        } else if (first == 0xF4) {
            hi = 0x8F;
        }
    } else {
        return false;
    }

    for (size_t i = 1; i < expected; ++i) {
        unsigned char next = 0;
        if (interactiveReadKeyByte(&next) <= 0) {
            return false;
        }
        unsigned char min = (i == 1) ? lo : 0x80;
        unsigned char max = (i == 1) ? hi : 0xBF;
        if (next < min || next > max) {
            gInteractivePendingByte = next;
            return false;
        }
        bytes[i] = (char)next;
        *out_len = i + 1;
        cp = (cp << 6) | (next & 0x3Fu);
    }
    *out_cp = cp;
    return true;
}

static void interactiveReverseBytes(char *buffer, size_t start, size_t end) {
    while (start + 1 < end) {
        char tmp = buffer[start];
        buffer[start++] = buffer[--end];
        buffer[end] = tmp;
    }
}

/* Swaps the spans [a, b) and [b, c) of the line. */
static void interactiveSwapSpans(char *buffer, size_t a, size_t b, size_t c) {
    if (a >= b || b >= c) {
        return;
    }
    interactiveReverseBytes(buffer, a, b);
    interactiveReverseBytes(buffer, b, c);
    interactiveReverseBytes(buffer, a, c);
}

static bool interactiveHistoryNavigateUp(const char *prompt,
                                         char **buffer,
                                         size_t *length,
                                         size_t *cursor,
                                         size_t *capacity,
                                         size_t *displayed_length,
                                         size_t *displayed_prompt_lines,
                                         size_t *history_index,
                                         char **scratch) {
    if (!prompt || !buffer || !length || !cursor || !capacity || !displayed_length ||
        !displayed_prompt_lines || !history_index || !scratch) {
        return false;
    }
    size_t history_count = shellRuntimeHistoryCount();
    if (*history_index >= history_count) {
        return false;
    }
    if (*history_index == 0) {
        if (!interactiveUpdateScratch(scratch, *buffer, *length)) {
            return false;
        }
    }
    (*history_index)++;
    char *entry = NULL;
    if (!shellRuntimeHistoryGetEntry((*history_index) - 1, &entry)) {
        (*history_index)--;
        return false;
    }
    size_t entry_len = strlen(entry);
    if (!interactiveEnsureCapacity(buffer, capacity, entry_len + 1)) {
        free(entry);
        (*history_index)--;
        return false;
    }
    memcpy(*buffer, entry, entry_len);
    (*buffer)[entry_len] = '\0';
    *length = entry_len;
    *cursor = *length;
    redrawInteractiveLine(prompt,
                          *buffer,
                          *length,
                          *cursor,
                          displayed_length,
                          displayed_prompt_lines);
    free(entry);
    return true;
}

static bool interactiveHistoryNavigateDown(const char *prompt,
                                           char **buffer,
                                           size_t *length,
                                           size_t *cursor,
                                           size_t *capacity,
                                           size_t *displayed_length,
                                           size_t *displayed_prompt_lines,
                                           size_t *history_index,
                                           char **scratch) {
    if (!prompt || !buffer || !length || !cursor || !capacity || !displayed_length ||
        !displayed_prompt_lines || !history_index || !scratch) {
        return false;
    }
    if (*history_index == 0) {
        return false;
    }
    (*history_index)--;
    const char *replacement = "";
    char *entry = NULL;
    if (*history_index > 0) {
        if (shellRuntimeHistoryGetEntry((*history_index) - 1, &entry)) {
            replacement = entry;
        }
    } else if (*scratch) {
        replacement = *scratch;
    }
    size_t entry_len = strlen(replacement);
    if (!interactiveEnsureCapacity(buffer, capacity, entry_len + 1)) {
        free(entry);
        (*history_index)++;
        return false;
    }
    memcpy(*buffer, replacement, entry_len);
    (*buffer)[entry_len] = '\0';
    *length = entry_len;
    *cursor = *length;
    redrawInteractiveLine(prompt,
                          *buffer,
                          *length,
                          *cursor,
                          displayed_length,
                          displayed_prompt_lines);
    if (*history_index == 0) {
        interactiveUpdateScratch(scratch, *buffer, *length);
    }
    free(entry);
    return true;
}

static bool interactiveExtractLastArgument(size_t skip_commands,
                                           char **out_argument) {
    if (!out_argument) {
        return false;
    }
    *out_argument = NULL;
    size_t history_count = shellRuntimeHistoryCount();
    size_t index = skip_commands;
    while (index < history_count) {
        char *entry = NULL;
        if (!shellRuntimeHistoryGetEntry(index, &entry)) {
            index++;
            continue;
        }
        size_t len = strlen(entry);
        if (len == 0) {
            free(entry);
            index++;
            continue;
        }
        ssize_t pos = (ssize_t)len - 1;
        while (pos >= 0 && isspace((unsigned char)entry[pos])) {
            pos--;
        }
        if (pos < 0) {
            free(entry);
            index++;
            continue;
        }
        ssize_t end = pos;
        while (pos >= 0 && !isspace((unsigned char)entry[pos])) {
            pos--;
        }
        size_t arg_len = (size_t)(end - pos);
        char *argument = (char *)malloc(arg_len + 1);
        if (!argument) {
            free(entry);
            return false;
        }
        memcpy(argument, entry + pos + 1, arg_len);
        argument[arg_len] = '\0';
        free(entry);
        *out_argument = argument;
        return true;
    }
    return true;
}

static bool interactiveFindHistoryMatch(const char *query,
                                        size_t start_offset,
                                        char **out_entry,
                                        size_t *out_reverse_index) {
    if (out_entry) {
        *out_entry = NULL;
    }
    size_t history_count = shellRuntimeHistoryCount();
    size_t query_len = query ? strlen(query) : 0;
    for (size_t reverse_index = start_offset; reverse_index < history_count; ++reverse_index) {
        char *candidate = NULL;
        if (!shellRuntimeHistoryGetEntry(reverse_index, &candidate)) {
            continue;
        }
        bool matches = (query_len == 0) ||
                       (candidate && strstr(candidate, query) != NULL);
        if (matches) {
            if (out_entry) {
                *out_entry = candidate;
            } else {
                free(candidate);
            }
            if (out_reverse_index) {
                *out_reverse_index = reverse_index;
            }
            return true;
        }
        free(candidate);
    }
    return false;
}

static void interactiveRenderSearchPrompt(const char *query,
                                          const char *match,
                                          size_t *displayed_length,
                                          size_t *displayed_prompt_lines) {
    const char *shown_query = query ? query : "";
    size_t size = strlen("(reverse-i-search) '") + strlen(shown_query) + strlen("': ") + 1;
    char *search_prompt = (char *)malloc(size);
    if (!search_prompt) {
        shellWriteStdoutChar('\a');
        return;
    }
    snprintf(search_prompt, size, "(reverse-i-search) '%s': ", shown_query);
    size_t match_length = match ? strlen(match) : 0;
    redrawInteractiveLine(search_prompt,
                          match,
                          match_length,
                          match_length,
                          displayed_length,
                          displayed_prompt_lines);
    free(search_prompt);
}

static bool interactiveReverseSearch(const char *prompt,
                                     char **buffer,
                                     size_t *length,
                                     size_t *capacity,
                                     size_t *cursor,
                                     size_t *displayed_length,
                                     size_t *displayed_prompt_lines,
                                     size_t *history_index,
                                     char **scratch,
                                     bool *out_submit_line) {
    if (!prompt || !buffer || !length || !capacity || !cursor || !displayed_length ||
        !displayed_prompt_lines || !history_index || !scratch || !out_submit_line) {
        return false;
    }
    *out_submit_line = false;

    char *saved_line = (char *)malloc((*length) + 1);
    if (!saved_line) {
        return false;
    }
    memcpy(saved_line, *buffer, *length);
    saved_line[*length] = '\0';
    size_t saved_length = *length;
    size_t saved_cursor = *cursor;

    size_t query_capacity = 32;
    char *query = (char *)malloc(query_capacity);
    if (!query) {
        free(saved_line);
        return false;
    }
    size_t query_length = 0;
    query[0] = '\0';

    char *match = NULL;
    size_t match_index = 0;
    bool has_match = interactiveFindHistoryMatch(query, 0, &match, &match_index);
    interactiveRenderSearchPrompt(query, has_match ? match : NULL, displayed_length, displayed_prompt_lines);

    while (true) {
        unsigned char input = 0;
        ssize_t count = interactiveReadKeyByte(&input);
        if (count <= 0) {
            break;
        }

        if (input == 7) { /* Ctrl-G */
            if (!interactiveEnsureCapacity(buffer, capacity, saved_length + 1)) {
                break;
            }
            memcpy(*buffer, saved_line, saved_length + 1);
            *length = saved_length;
            *cursor = saved_cursor;
            redrawInteractiveLine(prompt,
                                  *buffer,
                                  *length,
                                  *cursor,
                                  displayed_length,
                                  displayed_prompt_lines);
            interactiveUpdateScratch(scratch, *buffer, *length);
            free(match);
            free(query);
            free(saved_line);
            return true;
        }

        if (input == '\r' || input == '\n') {
            if (has_match && match) {
                size_t match_len = strlen(match);
                if (!interactiveEnsureCapacity(buffer, capacity, match_len + 1)) {
                    break;
                }
                memcpy(*buffer, match, match_len + 1);
                *length = match_len;
                *cursor = *length;
                redrawInteractiveLine(prompt,
                                      *buffer,
                                      *length,
                                      *cursor,
                                      displayed_length,
                                      displayed_prompt_lines);
                interactiveUpdateScratch(scratch, *buffer, *length);
                *history_index = 0;
                *out_submit_line = true;
            }
            break;
        }

        if (input == 18) { /* Ctrl-R cycles matches */
            if (has_match) {
                size_t next_start = match_index + 1;
                free(match);
                match = NULL;
                has_match = interactiveFindHistoryMatch(query, next_start, &match, &match_index);
                if (!has_match) {
                    shellWriteStdoutChar('\a');
                }
            }
            interactiveRenderSearchPrompt(query, has_match ? match : NULL, displayed_length, displayed_prompt_lines);
            continue;
        }

        if (input == 127 || input == 8) { /* Backspace */
            if (query_length > 0) {
                query_length = interactivePrevGlyph(query, query_length);
                query[query_length] = '\0';
                size_t next_start = 0;
                free(match);
                match = NULL;
                has_match = interactiveFindHistoryMatch(query, next_start, &match, &match_index);
                if (!has_match) {
                    shellWriteStdoutChar('\a');
                }
            } else {
                shellWriteStdoutChar('\a');
            }
            interactiveRenderSearchPrompt(query, has_match ? match : NULL, displayed_length, displayed_prompt_lines);
            continue;
        }

        if (isprint(input) || input >= 0x80) {
            /* A character beyond ASCII joins the query whole. */
            char typed[4];
            size_t typed_len = 1;
            uint32_t typed_cp = 0;
            typed[0] = (char)input;
            if (input >= 0x80) {
                (void)interactiveReadUtf8Codepoint(input, &typed_cp, typed, &typed_len);
            }
            if (query_length + typed_len + 1 > query_capacity) {
                size_t new_capacity = query_capacity * 2 + typed_len;
                char *new_query = (char *)realloc(query, new_capacity);
                if (!new_query) {
                    break;
                }
                query = new_query;
                query_capacity = new_capacity;
            }
            memcpy(query + query_length, typed, typed_len);
            query_length += typed_len;
            query[query_length] = '\0';
            size_t next_start = 0;
            free(match);
            match = NULL;
            has_match = interactiveFindHistoryMatch(query, next_start, &match, &match_index);
            if (!has_match) {
                shellWriteStdoutChar('\a');
            }
            interactiveRenderSearchPrompt(query, has_match ? match : NULL, displayed_length, displayed_prompt_lines);
            continue;
        }

        shellWriteStdoutChar('\a');
    }

    redrawInteractiveLine(prompt,
                          *buffer,
                          *length,
                          *cursor,
                          displayed_length,
                          displayed_prompt_lines);

    free(match);
    free(query);
    free(saved_line);
    return true;
}

static bool interactiveUpdateScratch(char **scratch, const char *buffer, size_t length) {
    if (!scratch) {
        return false;
    }
    char *new_scratch = (char *)realloc(*scratch, length + 1);
    if (!new_scratch) {
        return false;
    }
    if (buffer && length > 0) {
        memcpy(new_scratch, buffer, length);
    }
    new_scratch[length] = '\0';
    *scratch = new_scratch;
    return true;
}

static size_t interactivePreviousWord(const char *buffer, size_t length, size_t cursor) {
    if (!buffer || length == 0 || cursor == 0) {
        return 0;
    }
    size_t pos = cursor;
    while (pos > 0) {
        unsigned char c = (unsigned char)buffer[pos - 1];
        if (c != ' ' && c != '\t' && c != '\r' && c != '\n') {
            break;
        }
        pos--;
    }
    while (pos > 0) {
        unsigned char c = (unsigned char)buffer[pos - 1];
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
            break;
        }
        pos--;
    }
    return pos;
}

static size_t interactiveNextWord(const char *buffer, size_t length, size_t cursor) {
    if (!buffer || cursor >= length) {
        return length;
    }
    size_t pos = cursor;
    while (pos < length) {
        unsigned char c = (unsigned char)buffer[pos];
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
            break;
        }
        pos++;
    }
    while (pos < length) {
        unsigned char c = (unsigned char)buffer[pos];
        if (c != ' ' && c != '\t' && c != '\r' && c != '\n') {
            break;
        }
        pos++;
    }
    return pos;
}

static size_t interactiveFindWordStart(const char *buffer, size_t length, size_t cursor) {
    if (!buffer || length == 0) {
        return length;
    }
    if (cursor > length) {
        cursor = length;
    }
    size_t index = cursor;
    while (index > 0) {
        unsigned char c = (unsigned char)buffer[index - 1];
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
            break;
        }
        index--;
    }
    return index;
}

static bool interactiveExtractCommandToken(const char *buffer,
                                           size_t length,
                                           size_t word_start,
                                           size_t *out_start,
                                           size_t *out_len) {
    if (!buffer || word_start > length) {
        return false;
    }

    size_t command_start = 0;
    for (size_t i = 0; i < word_start; ++i) {
        unsigned char c = (unsigned char)buffer[i];
        if (c == ';' || c == '&' || c == '|' || c == '\n' || c == '\r' ||
            c == '(' || c == ')') {
            command_start = i + 1;
        }
    }

    while (command_start < word_start &&
           isspace((unsigned char)buffer[command_start])) {
        command_start++;
    }

    if (command_start >= length) {
        return false;
    }

    size_t command_end = command_start;
    while (command_end < length) {
        unsigned char c = (unsigned char)buffer[command_end];
        if (isspace(c) || c == ';' || c == '&' || c == '|' ||
            c == '(' || c == ')') {
            break;
        }
        command_end++;
    }

    if (command_end <= command_start) {
        return false;
    }

    if (out_start) {
        *out_start = command_start;
    }
    if (out_len) {
        *out_len = command_end - command_start;
    }
    return true;
}

static bool interactiveWordLooksDynamic(const char *word) {
    if (!word || !*word) {
        return false;
    }
    bool escaped = false;
    for (const char *cursor = word; *cursor; ++cursor) {
        if (escaped) {
            escaped = false;
            continue;
        }
        if (*cursor == '\\') {
            escaped = true;
            continue;
        }
        if (*cursor == '\'' || *cursor == '"' || *cursor == '$' || *cursor == '`') {
            return true;
        }
    }
    return false;
}

static size_t interactiveCommonPrefixLength(char **items, size_t count) {
    if (!items || count == 0) {
        return 0;
    }
    const char *first = items[0];
    if (!first) {
        return 0;
    }
    size_t prefix_len = strlen(first);
    for (size_t i = 1; i < count && prefix_len > 0; ++i) {
        const char *item = items[i];
        if (!item) {
            prefix_len = 0;
            break;
        }
        size_t j = 0;
        while (j < prefix_len && first[j] == item[j]) {
            ++j;
        }
        prefix_len = j;
    }
    return prefix_len;
}

static void interactiveFreeMatches(char **matches, size_t count) {
    if (!matches) {
        return;
    }
    for (size_t i = 0; i < count; ++i) {
        free(matches[i]);
    }
    free(matches);
}

typedef struct PSCALRuntimeContext PSCALRuntimeContext;

typedef struct {
    const char *prefix;
    size_t prefix_len;
    char ***matches;
    size_t *count;
    size_t *capacity;
} InteractiveCompletionContext;

static bool __attribute__((unused)) interactivePathHasShebang(const char *path) {
    if (!path || !*path) {
        return false;
    }
    int fd =
#if defined(PSCAL_TARGET_IOS)
        pscalPathVirtualized_open(path, O_RDONLY);
#else
        open(path, O_RDONLY);
#endif
    if (fd < 0) {
        return false;
    }
    char header[2];
    ssize_t n = read(fd, header, sizeof(header));
    close(fd);
    return n == 2 && header[0] == '#' && header[1] == '!';
}

static bool interactiveAddCompletionMatch(const char *name,
                                          const char *prefix,
                                          size_t prefix_len,
                                          char ***matches,
                                          size_t *count,
                                          size_t *capacity) {
    if (!name || !*name || !matches || !count || !capacity) {
        return true;
    }
    if (prefix_len > 0 && strncasecmp(name, prefix, prefix_len) != 0) {
        return true;
    }
    for (size_t i = 0; i < *count; ++i) {
        const char *existing = (*matches)[i];
        if (existing && strcasecmp(existing, name) == 0) {
            return true;
        }
    }
    if (*count >= *capacity) {
        size_t new_cap = (*capacity > 0) ? (*capacity * 2) : 8;
        char **resized = (char **)realloc(*matches, new_cap * sizeof(char *));
        if (!resized) {
            return false;
        }
        *matches = resized;
        *capacity = new_cap;
    }
    char *copy = strdup(name);
    if (!copy) {
        return false;
    }
    (*matches)[(*count)++] = copy;
    return true;
}

static void interactiveBuiltinCompletionVisitor(const char *name,
                                                const char *canonical,
                                                int id,
                                                void *context) {
    (void)canonical;
    (void)id;
    InteractiveCompletionContext *ctx = (InteractiveCompletionContext *)context;
    if (!ctx) {
        return;
    }
    (void)interactiveAddCompletionMatch(name,
                                        ctx->prefix,
                                        ctx->prefix_len,
                                        ctx->matches,
                                        ctx->count,
                                        ctx->capacity);
}

static bool interactiveCollectPathExecutables(const char *prefix,
                                              size_t prefix_len,
                                              char ***matches,
                                              size_t *count,
                                              size_t *capacity) {
    const char *path_env = getenv("PATH");
    if (!path_env || !*path_env) {
        return true;
    }

    char *copy = strdup(path_env);
    if (!copy) {
        return false;
    }

    bool ok = true;
    char *saveptr = NULL;
    char *dir = strtok_r(copy, ":", &saveptr);
    while (ok && dir) {
        const char *real_dir = (*dir == '\0') ? "." : dir;
        DIR *d =
#if defined(PSCAL_TARGET_IOS)
            pscalPathVirtualized_opendir(real_dir);
#else
            opendir(real_dir);
#endif
        if (d) {
            struct dirent *ent = NULL;
            while (ok && (ent = readdir(d)) != NULL) {
                if (ent->d_name[0] == '\0') {
                    continue;
                }
                if (ent->d_name[0] == '.' && prefix_len == 0) {
                    continue;
                }
                char full[PATH_MAX];
                size_t dir_len = strlen(real_dir);
                size_t name_len = strlen(ent->d_name);
                if (dir_len + 1 + name_len + 1 >= sizeof(full)) {
                    continue;
                }
                memcpy(full, real_dir, dir_len);
                if (dir_len > 0 && real_dir[dir_len - 1] != '/') {
                    full[dir_len] = '/';
                    dir_len += 1;
                }
                memcpy(full + dir_len, ent->d_name, name_len + 1);
                struct stat st;
                if (
#if defined(PSCAL_TARGET_IOS)
                    pscalPathVirtualized_stat(full, &st)
#else
                    stat(full, &st)
#endif
                    != 0) {
                    continue;
                }
                if (!S_ISREG(st.st_mode) && !S_ISLNK(st.st_mode)) {
                    continue;
                }
                bool runnable = (
#if defined(PSCAL_TARGET_IOS)
                    pscalPathVirtualized_access(full, X_OK)
#else
                    access(full, X_OK)
#endif
                    == 0);
#if defined(PSCAL_TARGET_IOS)
                if (!runnable && (st.st_mode & 0111) != 0) {
                    runnable = true;
                }
                if (!runnable &&
                    pscalPathVirtualized_access(full, R_OK) == 0 &&
                    interactivePathHasShebang(full)) {
                    runnable = true;
                }
#endif
                if (!runnable) {
                    continue;
                }
                if (!interactiveAddCompletionMatch(ent->d_name,
                                                   prefix,
                                                   prefix_len,
                                                   matches,
                                                   count,
                                                   capacity)) {
                    ok = false;
                    break;
                }
            }
#if defined(PSCAL_TARGET_IOS)
            pscalPathVirtualized_closedir(d);
#else
            closedir(d);
#endif
        }
        dir = strtok_r(NULL, ":", &saveptr);
    }

#if defined(PSCAL_TARGET_IOS)
    if (ok) {
        const char *fallback_dirs[] = { "/bin", "/Documents/bin" };
        for (size_t i = 0; ok && i < sizeof(fallback_dirs) / sizeof(fallback_dirs[0]); ++i) {
            const char *real_dir = fallback_dirs[i];
            DIR *d = pscalPathVirtualized_opendir(real_dir);
            if (!d) {
                continue;
            }
            struct dirent *ent = NULL;
            while (ok && (ent = readdir(d)) != NULL) {
                if (ent->d_name[0] == '\0') {
                    continue;
                }
                if (ent->d_name[0] == '.' && prefix_len == 0) {
                    continue;
                }
                char full[PATH_MAX];
                size_t dir_len = strlen(real_dir);
                size_t name_len = strlen(ent->d_name);
                if (dir_len + 1 + name_len + 1 >= sizeof(full)) {
                    continue;
                }
                memcpy(full, real_dir, dir_len);
                if (dir_len > 0 && real_dir[dir_len - 1] != '/') {
                    full[dir_len] = '/';
                    dir_len += 1;
                }
                memcpy(full + dir_len, ent->d_name, name_len + 1);
                struct stat st;
                if (pscalPathVirtualized_stat(full, &st) != 0) {
                    continue;
                }
                if (!S_ISREG(st.st_mode) && !S_ISLNK(st.st_mode)) {
                    continue;
                }
                bool runnable = (pscalPathVirtualized_access(full, X_OK) == 0);
                if (!runnable && (st.st_mode & 0111) != 0) {
                    runnable = true;
                }
                if (!runnable &&
                    pscalPathVirtualized_access(full, R_OK) == 0 &&
                    interactivePathHasShebang(full)) {
                    runnable = true;
                }
                if (!runnable) {
                    continue;
                }
                if (!interactiveAddCompletionMatch(ent->d_name,
                                                   prefix,
                                                   prefix_len,
                                                   matches,
                                                   count,
                                                   capacity)) {
                    ok = false;
                    break;
                }
            }
            pscalPathVirtualized_closedir(d);
        }
    }
#endif

    free(copy);
    return ok;
}

static void interactivePrintMatchesInColumns(char *const *items, size_t count) {
    if (!items || count == 0) {
        return;
    }

    size_t valid_count = 0;
    size_t max_len = 0;
    for (size_t i = 0; i < count; ++i) {
        if (!items[i]) {
            continue;
        }
        size_t len = strlen(items[i]);
        if (len > max_len) {
            max_len = len;
        }
        valid_count++;
    }
    if (valid_count == 0) {
        return;
    }

    char **entries = (char **)malloc(valid_count * sizeof(char *));
    if (!entries) {
        for (size_t i = 0; i < count; ++i) {
            if (!items[i]) {
                continue;
            }
            shellWriteStdoutStr(items[i]);
            shellWriteStdoutChar('\n');
        }
        return;
    }

    size_t index = 0;
    for (size_t i = 0; i < count; ++i) {
        if (!items[i]) {
            continue;
        }
        entries[index++] = items[i];
    }

    int width = interactiveTerminalWidth();
    if (width <= 0) {
        width = 80;
    }

    size_t col_width = (max_len > 0 ? max_len : 1) + 2;
    if ((size_t)width <= col_width) {
        col_width = (max_len > 0 ? max_len : 1) + 1;
    }

    size_t columns = (size_t)width / col_width;
    if (columns == 0) {
        columns = 1;
    }
    size_t rows = (valid_count + columns - 1) / columns;

    for (size_t row = 0; row < rows; ++row) {
        for (size_t col = 0; col < columns; ++col) {
            size_t entry_index = col * rows + row;
            if (entry_index >= valid_count) {
                continue;
            }
            const char *entry = entries[entry_index];
            size_t len = strlen(entry);
            shellWriteStdoutStr(entry);
            if (col + 1 < columns) {
                size_t next_index = (col + 1) * rows + row;
                if (next_index < valid_count) {
                    size_t padding = (col_width > len) ? (col_width - len) : 1;
                    for (size_t pad = 0; pad < padding; ++pad) {
                        shellWriteStdoutChar(' ');
                    }
                }
            }
        }
        shellWriteStdoutChar('\n');
    }

    free(entries);
}

static bool interactiveHandleTabCompletion(const char *prompt,
                                           char **buffer,
                                           size_t *length,
                                           size_t *cursor,
                                           size_t *capacity,
                                           size_t *displayed_length,
                                           size_t *displayed_prompt_lines,
                                           char **scratch) {
    if (!buffer || !*buffer || !length || !capacity || !cursor) {
        return false;
    }
    size_t insertion_point = *cursor;
    if (insertion_point > *length) {
        insertion_point = *length;
    }
    size_t suffix_len = *length - insertion_point;
    size_t word_start = interactiveFindWordStart(*buffer, *length, insertion_point);
    char *word = *buffer + word_start;
    size_t word_len = insertion_point - word_start;
    if (interactiveWordLooksDynamic(word)) {
        return false;
    }
    for (size_t i = 0; i < word_len; ++i) {
        if (word[i] == '*' || word[i] == '?' || word[i] == '[') {
            return false;
        }
    }

    const char *glob_base = word;
    size_t glob_base_len = word_len;
    bool had_trailing_slash = (word_len > 0 && word[word_len - 1] == '/');
    while (glob_base_len > 1 && glob_base[glob_base_len - 1] == '/') {
        glob_base_len--;
    }

    size_t command_start = 0;
    size_t command_len = 0;
    bool completing_command = false;
    bool command_is_cd = false;
    if (interactiveExtractCommandToken(*buffer,
                                       insertion_point,
                                       word_start,
                                       &command_start,
                                       &command_len)) {
        completing_command = (word_start == command_start);
        if (command_len == 2 && strncasecmp(*buffer + command_start, "cd", command_len) == 0) {
            command_is_cd = true;
        }
    }

    if (completing_command && strchr(word, '/') == NULL) {
        char **matches = NULL;
        size_t match_count = 0;
        size_t match_capacity = 0;

        InteractiveCompletionContext ctx = {
            .prefix = word,
            .prefix_len = word_len,
            .matches = &matches,
            .count = &match_count,
            .capacity = &match_capacity
        };
        shellVisitBuiltins(interactiveBuiltinCompletionVisitor, &ctx);
        bool path_ok = interactiveCollectPathExecutables(word, word_len, &matches, &match_count, &match_capacity);
        if (match_count > 0) {
            size_t replacement_len = 0;
            bool append_space = false;
            if (match_count == 1) {
                replacement_len = strlen(matches[0]);
                append_space = true;
            } else {
                replacement_len = interactiveCommonPrefixLength(matches, match_count);
                if (replacement_len <= word_len) {
                    interactiveLeaveLine(prompt,
                                         *buffer,
                                         *length,
                                         *cursor,
                                         displayed_length,
                                         displayed_prompt_lines);
                    interactivePrintMatchesInColumns(matches, match_count);
                    interactiveFreeMatches(matches, match_count);

                    redrawInteractiveLine(prompt,
                                          *buffer,
                                          *length,
                                          *cursor,
                                          displayed_length,
                                          displayed_prompt_lines);
                    if (scratch) {
                        interactiveUpdateScratch(scratch, *buffer, *length);
                    }
                    return true;
                }
            }

            size_t inserted_len = replacement_len + (append_space ? 1 : 0);
            size_t total_len = word_start + inserted_len + suffix_len;
            if (!interactiveEnsureCapacity(buffer, capacity, total_len + 1)) {
                interactiveFreeMatches(matches, match_count);
                return false;
            }

            memmove(*buffer + word_start + inserted_len,
                    *buffer + insertion_point,
                    suffix_len + 1);
            memcpy(*buffer + word_start, matches[0], replacement_len);
            if (append_space) {
                (*buffer)[word_start + replacement_len] = ' ';
                replacement_len += 1;
            }
            *length = word_start + replacement_len + suffix_len;
            (*buffer)[*length] = '\0';

            *cursor = word_start + replacement_len;
            redrawInteractiveLine(prompt,
                                  *buffer,
                                  *length,
                                  *cursor,
                                  displayed_length,
                                  displayed_prompt_lines);
            if (scratch) {
                interactiveUpdateScratch(scratch, *buffer, *length);
            }
            interactiveFreeMatches(matches, match_count);
            return true;
        }
        interactiveFreeMatches(matches, match_count);
        if (!path_ok) {
            return false;
        }
    }

    size_t pattern_len = glob_base_len + (had_trailing_slash ? 3 : 2);
    char *pattern = (char *)malloc(pattern_len);
    if (!pattern) {
        return false;
    }
    memcpy(pattern, glob_base, glob_base_len);
    size_t write_idx = glob_base_len;
    if (had_trailing_slash) {
        if (write_idx == 0 || pattern[write_idx - 1] != '/') {
            pattern[write_idx++] = '/';
        }
    }
    pattern[write_idx++] = '*';
    pattern[write_idx] = '\0';

    glob_t results;
    memset(&results, 0, sizeof(results));
    int glob_flags = GLOB_TILDE | GLOB_MARK;
    int glob_status =
#if defined(PSCAL_TARGET_IOS)
        pscalPathVirtualized_glob(pattern, glob_flags, NULL, &results);
#else
        glob(pattern, glob_flags, NULL, &results);
#endif
    free(pattern);
    if (glob_status != 0 || results.gl_pathc == 0) {
        globfree(&results);
        return false;
    }

    /* command_is_cd is computed above when finding the command token. */
    if (command_is_cd) {
        size_t original_pathc = results.gl_pathc;
        size_t write_index = 0;
        for (size_t i = 0; i < results.gl_pathc; ++i) {
            const char *match = results.gl_pathv[i];
            if (!match) {
                continue;
            }
            size_t match_len = strlen(match);
            bool is_directory = (match_len > 0 && match[match_len - 1] == '/');
            if (!is_directory) {
                struct stat st;
#if defined(PSCAL_TARGET_IOS)
                if (pscalPathVirtualized_stat(match, &st) == 0 && S_ISDIR(st.st_mode)) {
                    is_directory = true;
                }
#else
                if (stat(match, &st) == 0 && S_ISDIR(st.st_mode)) {
                    is_directory = true;
                }
#endif
                if (!is_directory) {
                    DIR *d = opendir(match);
                    if (d) {
                        is_directory = true;
                        closedir(d);
                    }
                }
            }
            if (is_directory) {
                results.gl_pathv[write_index++] = results.gl_pathv[i];
            }
        }
        if (write_index > 0) {
            results.gl_pathc = write_index;
        } else {
            /*
             * If directory detection fails under a virtualized filesystem, keep
             * the original matches instead of making tab completion a no-op.
             */
            results.gl_pathc = original_pathc;
        }
    }

    size_t replacement_len = 0;
    bool append_space = false;
    bool append_slash = false;
    if (results.gl_pathc == 1) {
        const char *match = results.gl_pathv[0];
        if (!match) {
            globfree(&results);
            return false;
        }
        replacement_len = strlen(match);
        if (replacement_len > 0 && match[replacement_len - 1] != '/') {
            append_space = true;
        }
    } else {
        replacement_len = interactiveCommonPrefixLength(results.gl_pathv, results.gl_pathc);
        if (replacement_len <= word_len) {
            interactiveLeaveLine(prompt,
                                 *buffer,
                                 *length,
                                 *cursor,
                                 displayed_length,
                                 displayed_prompt_lines);
            interactivePrintMatchesInColumns(results.gl_pathv, results.gl_pathc);
            globfree(&results);

            redrawInteractiveLine(prompt,
                                  *buffer,
                                  *length,
                                  *cursor,
                                  displayed_length,
                                  displayed_prompt_lines);
            if (scratch) {
                interactiveUpdateScratch(scratch, *buffer, *length);
            }
            return true;
        }
    }

    /* Double-check directory matches so we keep the trailing slash. */
#if defined(PSCAL_TARGET_IOS)
    if (results.gl_pathv[0] && replacement_len > 0) {
        const char *visible = results.gl_pathv[0];
        struct stat st;
        if (pscalPathVirtualized_stat(visible, &st) == 0 && S_ISDIR(st.st_mode)) {
            if (visible[replacement_len - 1] != '/') {
                append_slash = true;
            }
            append_space = false;
        }
    }
#endif

    size_t inserted_len = replacement_len + (append_slash ? 1 : 0) + (append_space ? 1 : 0);
    size_t total_len = word_start + inserted_len + suffix_len;
    if (!interactiveEnsureCapacity(buffer, capacity, total_len + 1)) {
        globfree(&results);
        return false;
    }

    memmove(*buffer + word_start + inserted_len,
            *buffer + insertion_point,
            suffix_len + 1);
    memcpy(*buffer + word_start, results.gl_pathv[0], replacement_len);
    if (append_slash) {
        (*buffer)[word_start + replacement_len] = '/';
        replacement_len += 1;
    }
    if (append_space) {
        (*buffer)[word_start + replacement_len] = ' ';
        replacement_len += 1;
    }
    *length = word_start + replacement_len + suffix_len;
    (*buffer)[*length] = '\0';
    globfree(&results);

    *cursor = word_start + replacement_len;
    redrawInteractiveLine(prompt,
                          *buffer,
                          *length,
                          *cursor,
                          displayed_length,
                          displayed_prompt_lines);
    if (scratch) {
        interactiveUpdateScratch(scratch, *buffer, *length);
    }
    return true;
}

static char *interactiveExpandTilde(const char *line) {
    if (!line) {
        return NULL;
    }
    const char *home = getenv("HOME");
    if (!home || !*home) {
        return strdup(line);
    }
    size_t home_len = strlen(home);
    size_t capacity = strlen(line) + home_len + 1;
    char *result = (char *)malloc(capacity);
    if (!result) {
        return NULL;
    }
    size_t out_len = 0;
    bool in_single_quote = false;
    bool in_double_quote = false;
    bool escaped = false;
    for (size_t i = 0; line[i] != '\0'; ++i) {
        unsigned char c = (unsigned char)line[i];
        if (escaped) {
            if (!interactiveEnsureCapacity(&result, &capacity, out_len + 2)) {
                free(result);
                return NULL;
            }
            result[out_len++] = (char)c;
            escaped = false;
            continue;
        }
        if (c == '\\') {
            if (!interactiveEnsureCapacity(&result, &capacity, out_len + 2)) {
                free(result);
                return NULL;
            }
            result[out_len++] = (char)c;
            escaped = true;
            continue;
        }
        if (c == '\'' && !in_double_quote) {
            in_single_quote = !in_single_quote;
        } else if (c == '"' && !in_single_quote) {
            in_double_quote = !in_double_quote;
        }
        bool expand = false;
        if (!in_single_quote && !in_double_quote && c == '~') {
            char prev = (i > 0) ? line[i - 1] : '\0';
            if (i == 0 || prev == ' ' || prev == '\t' || prev == '\n' || prev == '\r' || prev == '=') {
                char next = line[i + 1];
                if (next == '/' || next == '\0') {
                    expand = true;
                }
            }
        }
        if (expand) {
            if (!interactiveEnsureCapacity(&result, &capacity, out_len + home_len + 1)) {
                free(result);
                return NULL;
            }
            memcpy(result + out_len, home, home_len);
            out_len += home_len;
            continue;
        }
        if (!interactiveEnsureCapacity(&result, &capacity, out_len + 2)) {
            free(result);
            return NULL;
        }
        result[out_len++] = (char)c;
    }
    char *new_result = (char *)realloc(result, out_len + 1);
    if (new_result) {
        result = new_result;
    }
    result[out_len] = '\0';
    return result;
}

static bool interactiveHandleAltShortcut(unsigned char key,
                                         const char *prompt,
                                         char **buffer,
                                         size_t *length,
                                         size_t *cursor,
                                         size_t *capacity,
                                         size_t *displayed_length,
                                         size_t *displayed_prompt_lines,
                                         size_t *history_index,
                                         char **scratch,
                                         char **kill_buffer,
                                         size_t *alt_dot_offset,
                                         bool *alt_dot_active) {
    if (!prompt || !buffer || !*buffer || !length || !cursor || !capacity ||
        !displayed_length || !displayed_prompt_lines || !history_index ||
        !scratch || !kill_buffer || !alt_dot_offset || !alt_dot_active) {
        return false;
    }

    if (key == 'f' || key == 'F') { /* Alt+F */
        *alt_dot_active = false;
        *alt_dot_offset = 0;
        size_t next = interactiveNextWord(*buffer, *length, *cursor);
        if (next != *cursor) {
            *cursor = next;
            redrawInteractiveLine(prompt,
                                  *buffer,
                                  *length,
                                  *cursor,
                                  displayed_length,
                                  displayed_prompt_lines);
        } else {
            shellWriteStdoutChar('\a');
        }
        return true;
    }

    if (key == 'b' || key == 'B') { /* Alt+B */
        *alt_dot_active = false;
        *alt_dot_offset = 0;
        size_t prev = interactivePreviousWord(*buffer, *length, *cursor);
        if (prev != *cursor) {
            *cursor = prev;
            redrawInteractiveLine(prompt,
                                  *buffer,
                                  *length,
                                  *cursor,
                                  displayed_length,
                                  displayed_prompt_lines);
        } else {
            shellWriteStdoutChar('\a');
        }
        return true;
    }

    if (key == 'd' || key == 'D') { /* Alt+D */
        *alt_dot_active = false;
        *alt_dot_offset = 0;
        size_t next = interactiveNextWord(*buffer, *length, *cursor);
        if (next > *cursor) {
            size_t removed_len = next - *cursor;
            if (!interactiveSetKillBuffer(kill_buffer, *buffer + *cursor, removed_len)) {
                shellWriteStdoutChar('\a');
                return true;
            }
            memmove(*buffer + *cursor, *buffer + next, *length - next + 1);
            *length -= removed_len;
            redrawInteractiveLine(prompt,
                                  *buffer,
                                  *length,
                                  *cursor,
                                  displayed_length,
                                  displayed_prompt_lines);
            *history_index = 0;
            interactiveUpdateScratch(scratch, *buffer, *length);
        } else {
            shellWriteStdoutChar('\a');
        }
        return true;
    }

    if (key == 't' || key == 'T') { /* Alt+T */
        *alt_dot_active = false;
        *alt_dot_offset = 0;
        if (*length > 0 && *cursor > 0) {
            size_t current_start = *cursor;
            if (current_start > 0 && isspace((unsigned char)(*buffer)[current_start])) {
                while (current_start < *length &&
                       isspace((unsigned char)(*buffer)[current_start])) {
                    current_start++;
                }
                if (current_start >= *length) {
                    shellWriteStdoutChar('\a');
                    return true;
                }
            } else {
                while (current_start > 0 &&
                       !isspace((unsigned char)(*buffer)[current_start - 1])) {
                    current_start--;
                }
            }
            size_t current_end = current_start;
            while (current_end < *length &&
                   !isspace((unsigned char)(*buffer)[current_end])) {
                current_end++;
            }
            size_t prev_end = current_start;
            while (prev_end > 0 && isspace((unsigned char)(*buffer)[prev_end - 1])) {
                prev_end--;
            }
            if (prev_end == 0) {
                shellWriteStdoutChar('\a');
                return true;
            }
            size_t prev_start = prev_end;
            while (prev_start > 0 &&
                   !isspace((unsigned char)(*buffer)[prev_start - 1])) {
                prev_start--;
            }
            size_t word1_len = prev_end - prev_start;
            size_t middle_len = current_start - prev_end;
            size_t word2_len = current_end - current_start;
            char *temp = (char *)malloc(*length + 1);
            if (!temp) {
                shellWriteStdoutChar('\a');
                return true;
            }
            memcpy(temp, *buffer, prev_start);
            size_t offset = prev_start;
            memcpy(temp + offset, *buffer + current_start, word2_len);
            offset += word2_len;
            memcpy(temp + offset, *buffer + prev_end, middle_len);
            offset += middle_len;
            memcpy(temp + offset, *buffer + prev_start, word1_len);
            offset += word1_len;
            memcpy(temp + offset, *buffer + current_end, *length - current_end + 1);
            memcpy(*buffer, temp, *length + 1);
            free(temp);
            *cursor = prev_start + word2_len + middle_len + word1_len;
            redrawInteractiveLine(prompt,
                                  *buffer,
                                  *length,
                                  *cursor,
                                  displayed_length,
                                  displayed_prompt_lines);
            *history_index = 0;
            interactiveUpdateScratch(scratch, *buffer, *length);
        } else {
            shellWriteStdoutChar('\a');
        }
        return true;
    }

    if (key == '.') { /* Alt+. */
        if (!*alt_dot_active) {
            *alt_dot_offset = 0;
        } else {
            (*alt_dot_offset)++;
        }
        char *argument = NULL;
        if (!interactiveExtractLastArgument(*alt_dot_offset, &argument)) {
            shellWriteStdoutChar('\a');
            *alt_dot_active = false;
            *alt_dot_offset = 0;
            return true;
        }
        if (!argument) {
            shellWriteStdoutChar('\a');
            *alt_dot_active = false;
            *alt_dot_offset = 0;
            return true;
        }
        size_t arg_len = strlen(argument);
        if (!interactiveInsertText(buffer,
                                   length,
                                   capacity,
                                   cursor,
                                   argument,
                                   arg_len)) {
            shellWriteStdoutChar('\a');
            free(argument);
            *alt_dot_active = false;
            *alt_dot_offset = 0;
            return true;
        }
        free(argument);
        redrawInteractiveLine(prompt,
                              *buffer,
                              *length,
                              *cursor,
                              displayed_length,
                              displayed_prompt_lines);
        *history_index = 0;
        interactiveUpdateScratch(scratch, *buffer, *length);
        *alt_dot_active = true;
        return true;
    }

    return false;
}

/* `out_interrupted`: Ctrl-C has ended the line, and with it the command begun on the lines before. */
static char *readInteractiveLine(const char *prompt,
                                 bool *out_eof,
                                 bool *out_editor_failed,
                                 bool *out_interrupted) {
    const bool has_real_tty = pscalRuntimeStdinHasRealTTY();
    if (out_eof) {
        *out_eof = false;
    }
    if (out_editor_failed) {
        *out_editor_failed = false;
    }
    if (out_interrupted) {
        *out_interrupted = false;
    }
    if (!prompt) {
        prompt = "";
    }

    struct termios original_termios;
    struct termios raw_termios;
    struct sigaction sigtstp_action;
    if (has_real_tty) {
        if (shellTcgetattr(STDIN_FILENO, &original_termios) != 0) {
            if (out_editor_failed) {
                *out_editor_failed = true;
            }
            return NULL;
        }

        raw_termios = original_termios;
        /* ISIG off: Ctrl-C arrives as a byte. One sent as a signal does the same (below). */
        raw_termios.c_lflag &= ~(ICANON | ECHO | ISIG);
        raw_termios.c_cc[VMIN] = 1;
        raw_termios.c_cc[VTIME] = 0;
        gInteractiveOriginalTermios = original_termios;
        /* Not a flush: commands run in line mode, so what was typed during the last
         * one may be waiting in the terminal. It belongs to this prompt. */
        if (shellTcsetattr(STDIN_FILENO, TCSADRAIN, &raw_termios) != 0) {
            if (out_editor_failed) {
                *out_editor_failed = true;
            }
            return NULL;
        }
        gInteractiveTermiosValid = 1;

        memset(&sigtstp_action, 0, sizeof(sigtstp_action));
        sigemptyset(&sigtstp_action.sa_mask);
#if !defined(PSCAL_TARGET_IOS)
        sigtstp_action.sa_handler = SIG_IGN;
        if (sigaction(SIGTSTP, &sigtstp_action, &gInteractiveOldSigtstpAction) != 0) {
            interactiveRestoreTerminal();
            if (out_editor_failed) {
                *out_editor_failed = true;
            }
            return NULL;
        }
        gInteractiveHasOldSigtstp = 1;
#endif
    } else {
        memset(&original_termios, 0, sizeof(original_termios));
        memset(&raw_termios, 0, sizeof(raw_termios));
        memset(&sigtstp_action, 0, sizeof(sigtstp_action));
        gInteractiveTermiosValid = 0;
    }

    size_t capacity = 128;
    char *buffer = (char *)malloc(capacity);
    if (!buffer) {
        interactiveRestoreSigtstpHandler();
        interactiveRestoreTerminal();
        if (out_editor_failed) {
            *out_editor_failed = true;
        }
        return NULL;
    }
    buffer[0] = '\0';
    size_t length = 0;
    size_t displayed_length = 0;
    size_t displayed_prompt_lines = 0;
    gInteractiveLineDrawn = false;
    size_t cursor = 0;
    size_t history_index = 0;
    char *scratch = NULL;
    interactiveUpdateScratch(&scratch, buffer, length);
    char *kill_buffer = NULL;
    size_t alt_dot_offset = 0;
    bool alt_dot_active = false;

    redrawInteractiveLine(prompt,
                          buffer,
                          length,
                          cursor,
                          &displayed_length,
                          &displayed_prompt_lines);
#if defined(PSCAL_TARGET_IOS)
    shellNotifyPromptReady();
#endif

    bool done = false;
    bool eof_requested = false;
    bool interrupted = false;

    shellSetPromptReadActive(true);
    while (!done) {
        unsigned char ch = 0;
        ssize_t read_count = interactiveReadKeyByte(&ch);
        if (read_count < 0 && errno == EINTR && shellRuntimeInterruptPending()) {
            ch = 3; /* It was sent, not typed. */
            read_count = 1;
        }
        if (read_count < 0) {
            if (errno == EINTR) {
#if defined(PSCAL_TARGET_IOS)
                /* The read woke for a signal that ends this shell, as halt sends from a job:
                 * it ends now, not when the next line is typed. */
                shellRuntimeProcessPendingSignals();
                if (shellRuntimeConsumeExitRequested()) {
                    gPromptSignalEnded = true;
                    eof_requested = true;
                    break;
                }
#else
                if (shellRuntimeSignalWillEndShell()) {
                    interactiveRestoreTerminal();
                    shellRuntimeProcessPendingSignals();
                }
#endif
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                usleep(1000);
                continue;
            }
            eof_requested = true;
            break;
        }

        if (read_count == 0) {
            eof_requested = true;
            break;
        }

        if (getenv("PSCALI_PROMPT_DEBUG")) {
            fprintf(stderr, "[prompt-read] ch=%d\\n", (int)ch);
        }

        if (ch == '\r' || ch == '\n') {
            interactiveLeaveLine(prompt,
                                 buffer,
                                 length,
                                 cursor,
                                 &displayed_length,
                                 &displayed_prompt_lines);
            done = true;
            alt_dot_active = false;
            break;
        }

        if (ch == 4) { /* Ctrl-D */
            alt_dot_active = false;
            alt_dot_offset = 0;
            if (length == 0) {
                eof_requested = true;
                break;
            }
            if (cursor < length) {
                size_t next = interactiveNextGlyph(buffer, length, cursor);
                memmove(buffer + cursor, buffer + next, length - next);
                length -= next - cursor;
                buffer[length] = '\0';
                redrawInteractiveLine(prompt,
                                      buffer,
                                      length,
                                      cursor,
                                      &displayed_length,
                                      &displayed_prompt_lines);
                history_index = 0;
                interactiveUpdateScratch(&scratch, buffer, length);
            } else {
                shellWriteStdoutChar('\a');
            }
            continue;
        }

        if (ch == 3 && shellRuntimeInterruptIgnored()) {
            continue;
        }
        if (ch == 3) { /* Ctrl-C */
            alt_dot_active = false;
            alt_dot_offset = 0;
            interactiveMoveToLineEnd(prompt,
                                     buffer,
                                     length,
                                     cursor,
                                     &displayed_length,
                                     &displayed_prompt_lines);
            shellWriteStdoutStr("^C\n");
            gInteractiveLineDrawn = false;
            shellRuntimeNoteInterrupt(); /* for a trap; without one it ends here */
            interrupted = true;
            break;
        }

        if (ch == 26) { /* Ctrl-Z */
#if defined(PSCAL_TARGET_IOS)
            /* At the prompt, treat Ctrl-Z as a logical shell event only.
             * Foreground job suspend while commands run is handled by the
             * session input reader via vproc job-control dispatch. */
            alt_dot_active = false;
            alt_dot_offset = 0;
            interactiveMoveToLineEnd(prompt,
                                     buffer,
                                     length,
                                     cursor,
                                     &displayed_length,
                                     &displayed_prompt_lines);
            shellWriteStdoutStr("^Z\n");
            gInteractiveLineDrawn = false;
            shellRuntimeSetPromptStatus(128 + SIGTSTP);
            length = 0;
            cursor = 0;
            buffer[0] = '\0';
            history_index = 0;
            interactiveUpdateScratch(&scratch, buffer, length);
            redrawInteractiveLine(prompt,
                                  buffer,
                                  length,
                                  cursor,
                                  &displayed_length,
                                  &displayed_prompt_lines);
            continue;
#endif
            if (!has_real_tty) {
                shellWriteStdoutStr("job control (Ctrl-Z) not supported on this terminal\n");
                continue;
            }
            alt_dot_active = false;
            alt_dot_offset = 0;
            interactiveRestoreSigtstpHandler();
            interactiveRestoreTerminal();
            raise(SIGTSTP);
            if (shellTcsetattr(STDIN_FILENO, TCSADRAIN, &raw_termios) != 0) {
                if (out_editor_failed) {
                    *out_editor_failed = true;
                }
                done = true;
                break;
            }
            gInteractiveTermiosValid = 1;
            if (sigaction(SIGTSTP, &sigtstp_action, &gInteractiveOldSigtstpAction) != 0) {
                interactiveRestoreTerminal();
                if (out_editor_failed) {
                    *out_editor_failed = true;
                }
                done = true;
                break;
            }
            gInteractiveHasOldSigtstp = 1;
            redrawInteractiveLine(prompt,
                                  buffer,
                                  length,
                                  cursor,
                                  &displayed_length,
                                  &displayed_prompt_lines);
            continue;
        }

        if (ch == 12) { /* Ctrl-L */
            alt_dot_active = false;
            alt_dot_offset = 0;
            shellWriteStdoutStr("\033[H\033[J");
            redrawInteractiveLine(prompt,
                                  buffer,
                                  length,
                                  cursor,
                                  &displayed_length,
                                  &displayed_prompt_lines);
            continue;
        }

        if (ch == 19) { /* Ctrl-S */
            alt_dot_active = false;
            alt_dot_offset = 0;
            tcflow(STDOUT_FILENO, TCOOFF);
            continue;
        }

        if (ch == 17) { /* Ctrl-Q */
            alt_dot_active = false;
            alt_dot_offset = 0;
            tcflow(STDOUT_FILENO, TCOON);
            continue;
        }

        if (ch == 16) { /* Ctrl-P */
            alt_dot_active = false;
            alt_dot_offset = 0;
            if (!interactiveHistoryNavigateUp(prompt,
                                              &buffer,
                                              &length,
                                              &cursor,
                                              &capacity,
                                              &displayed_length,
                                              &displayed_prompt_lines,
                                              &history_index,
                                              &scratch)) {
                shellWriteStdoutChar('\a');
            }
            continue;
        }

        if (ch == 14) { /* Ctrl-N */
            alt_dot_active = false;
            alt_dot_offset = 0;
            if (!interactiveHistoryNavigateDown(prompt,
                                                &buffer,
                                                &length,
                                                &cursor,
                                                &capacity,
                                                &displayed_length,
                                                &displayed_prompt_lines,
                                                &history_index,
                                                &scratch)) {
                shellWriteStdoutChar('\a');
            }
            continue;
        }

        if (ch == 18) { /* Ctrl-R */
            alt_dot_active = false;
            alt_dot_offset = 0;
            bool submit_line = false;
            if (!interactiveReverseSearch(prompt,
                                          &buffer,
                                          &length,
                                          &capacity,
                                          &cursor,
                                          &displayed_length,
                                          &displayed_prompt_lines,
                                          &history_index,
                                          &scratch,
                                          &submit_line)) {
                shellWriteStdoutChar('\a');
            } else if (submit_line) {
                interactiveLeaveLine(prompt,
                                     buffer,
                                     length,
                                     cursor,
                                     &displayed_length,
                                     &displayed_prompt_lines);
                done = true;
                break;
            }
            continue;
        }

        if (ch == 21) { /* Ctrl-U */
            alt_dot_active = false;
            alt_dot_offset = 0;
            if (cursor > 0) {
                if (!interactiveSetKillBuffer(&kill_buffer, buffer, cursor)) {
                    shellWriteStdoutChar('\a');
                    continue;
                }
                memmove(buffer, buffer + cursor, length - cursor + 1);
                length -= cursor;
                cursor = 0;
                redrawInteractiveLine(prompt,
                                      buffer,
                                      length,
                                      cursor,
                                      &displayed_length,
                                      &displayed_prompt_lines);
                history_index = 0;
                interactiveUpdateScratch(&scratch, buffer, length);
            } else {
                shellWriteStdoutChar('\a');
            }
            continue;
        }

        if (ch == 11) { /* Ctrl-K */
            alt_dot_active = false;
            alt_dot_offset = 0;
            if (cursor < length) {
                if (!interactiveSetKillBuffer(&kill_buffer, buffer + cursor, length - cursor)) {
                    shellWriteStdoutChar('\a');
                    continue;
                }
                buffer[cursor] = '\0';
                length = cursor;
                redrawInteractiveLine(prompt,
                                      buffer,
                                      length,
                                      cursor,
                                      &displayed_length,
                                      &displayed_prompt_lines);
                history_index = 0;
                interactiveUpdateScratch(&scratch, buffer, length);
            } else {
                interactiveSetKillBuffer(&kill_buffer, NULL, 0);
                shellWriteStdoutChar('\a');
            }
            continue;
        }

        if (ch == 23) { /* Ctrl-W */
            alt_dot_active = false;
            alt_dot_offset = 0;
            size_t prev = interactivePreviousWord(buffer, length, cursor);
            if (prev < cursor) {
                size_t removed_len = cursor - prev;
                if (!interactiveSetKillBuffer(&kill_buffer, buffer + prev, removed_len)) {
                    shellWriteStdoutChar('\a');
                    continue;
                }
                memmove(buffer + prev, buffer + cursor, length - cursor + 1);
                length -= removed_len;
                cursor = prev;
                redrawInteractiveLine(prompt,
                                      buffer,
                                      length,
                                      cursor,
                                      &displayed_length,
                                      &displayed_prompt_lines);
                history_index = 0;
                interactiveUpdateScratch(&scratch, buffer, length);
            } else {
                shellWriteStdoutChar('\a');
            }
            continue;
        }

        if (ch == 25) { /* Ctrl-Y */
            alt_dot_offset = 0;
            if (kill_buffer && *kill_buffer) {
                size_t kill_len = strlen(kill_buffer);
                if (!interactiveInsertText(&buffer,
                                           &length,
                                           &capacity,
                                           &cursor,
                                           kill_buffer,
                                           kill_len)) {
                    shellWriteStdoutChar('\a');
                    continue;
                }
                redrawInteractiveLine(prompt,
                                      buffer,
                                      length,
                                      cursor,
                                      &displayed_length,
                                      &displayed_prompt_lines);
                history_index = 0;
                interactiveUpdateScratch(&scratch, buffer, length);
            } else {
                shellWriteStdoutChar('\a');
            }
            alt_dot_active = false;
            continue;
        }

        if (ch == 20) { /* Ctrl-T */
            alt_dot_active = false;
            alt_dot_offset = 0;
            /* By the glyph, as bash in a UTF-8 locale: at the end of the line the last two
             * swap, elsewhere the one before the cursor and the one under it. */
            size_t mid = (cursor == length) ? interactivePrevGlyph(buffer, length) : cursor;
            size_t first = (cursor > 0) ? interactivePrevGlyph(buffer, mid) : mid;
            size_t last = (cursor == length) ? length : interactiveNextGlyph(buffer, length, cursor);
            if (cursor > 0 && first < mid && mid < last) {
                interactiveSwapSpans(buffer, first, mid, last);
                cursor = last;
                redrawInteractiveLine(prompt,
                                      buffer,
                                      length,
                                      cursor,
                                      &displayed_length,
                                      &displayed_prompt_lines);
                history_index = 0;
                interactiveUpdateScratch(&scratch, buffer, length);
            } else {
                shellWriteStdoutChar('\a');
            }
            continue;
        }

        if (ch == 1) { /* Ctrl-A */
            alt_dot_active = false;
            alt_dot_offset = 0;
            if (cursor > 0) {
                cursor = 0;
                redrawInteractiveLine(prompt,
                                      buffer,
                                      length,
                                      cursor,
                                      &displayed_length,
                                      &displayed_prompt_lines);
            } else {
                shellWriteStdoutChar('\a');
            }
            continue;
        }

        if (ch == 5) { /* Ctrl-E */
            alt_dot_active = false;
            alt_dot_offset = 0;
            if (cursor < length) {
                cursor = length;
                redrawInteractiveLine(prompt,
                                      buffer,
                                      length,
                                      cursor,
                                      &displayed_length,
                                      &displayed_prompt_lines);
            } else {
                shellWriteStdoutChar('\a');
            }
            continue;
        }

        if (ch == 2) { /* Ctrl-B */
            alt_dot_active = false;
            alt_dot_offset = 0;
            if (cursor > 0) {
                cursor = interactivePrevGlyph(buffer, cursor);
                redrawInteractiveLine(prompt,
                                      buffer,
                                      length,
                                      cursor,
                                      &displayed_length,
                                      &displayed_prompt_lines);
            } else {
                shellWriteStdoutChar('\a');
            }
            continue;
        }

        if (ch == 6) { /* Ctrl-F */
            alt_dot_active = false;
            alt_dot_offset = 0;
            if (cursor < length) {
                cursor = interactiveNextGlyph(buffer, length, cursor);
                redrawInteractiveLine(prompt,
                                      buffer,
                                      length,
                                      cursor,
                                      &displayed_length,
                                      &displayed_prompt_lines);
            } else {
                shellWriteStdoutChar('\a');
            }
            continue;
        }

        if (ch == 127 || ch == 8) { /* Backspace */
            alt_dot_active = false;
            alt_dot_offset = 0;
            if (cursor > 0) {
                size_t prev = interactivePrevGlyph(buffer, cursor);
                memmove(buffer + prev, buffer + cursor, length - cursor + 1);
                length -= cursor - prev;
                cursor = prev;
                redrawInteractiveLine(prompt,
                                      buffer,
                                      length,
                                      cursor,
                                      &displayed_length,
                                      &displayed_prompt_lines);
                history_index = 0;
                interactiveUpdateScratch(&scratch, buffer, length);
            } else {
                shellWriteStdoutChar('\a');
                /* Ensure the prompt stays intact even when backspace is hit at
                 * the start of input. */
                redrawInteractiveLine(prompt,
                                      buffer,
                                      length,
                                      cursor,
                                      &displayed_length,
                                      &displayed_prompt_lines);
            }
            continue;
        }

        if (ch == 27) { /* Escape sequence */
            unsigned char seq[3];
            if (interactiveReadKeyByte(&seq[0]) <= 0) {
                continue;
            }
            if (seq[0] == '[') {
                unsigned char csi[16];
                size_t csi_len = 0;
                bool csi_complete = false;
                while (csi_len + 1 < sizeof(csi)) {
                    unsigned char next = 0;
                    if (interactiveReadKeyByte(&next) <= 0) {
                        break;
                    }
                    csi[csi_len++] = next;
                    if (next >= '@' && next <= '~') {
                        csi_complete = true;
                        break;
                    }
                }
                if (!csi_complete || csi_len == 0) {
                    continue;
                }
                csi[csi_len] = '\0';
                unsigned char final = csi[csi_len - 1];
                if (final == 'A') { /* Up arrow */
                    alt_dot_active = false;
                    alt_dot_offset = 0;
                    if (!interactiveHistoryNavigateUp(prompt,
                                                      &buffer,
                                                      &length,
                                                      &cursor,
                                                      &capacity,
                                                      &displayed_length,
                                                      &displayed_prompt_lines,
                                                      &history_index,
                                                      &scratch)) {
                        shellWriteStdoutChar('\a');
                    }
                    continue;
                } else if (final == 'B') { /* Down arrow */
                    alt_dot_active = false;
                    alt_dot_offset = 0;
                    if (!interactiveHistoryNavigateDown(prompt,
                                                        &buffer,
                                                        &length,
                                                        &cursor,
                                                        &capacity,
                                                        &displayed_length,
                                                        &displayed_prompt_lines,
                                                        &history_index,
                                                        &scratch)) {
                        shellWriteStdoutChar('\a');
                    }
                    continue;
                } else if (final == 'C') { /* Right arrow */
                    alt_dot_active = false;
                    alt_dot_offset = 0;
                    if (cursor < length) {
                        cursor = interactiveNextGlyph(buffer, length, cursor);
                        redrawInteractiveLine(prompt,
                                              buffer,
                                              length,
                                              cursor,
                                              &displayed_length,
                                              &displayed_prompt_lines);
                    } else {
                        shellWriteStdoutChar('\a');
                    }
                    continue;
                } else if (final == 'D') { /* Left arrow */
                    alt_dot_active = false;
                    alt_dot_offset = 0;
                    if (cursor > 0) {
                        cursor = interactivePrevGlyph(buffer, cursor);
                        redrawInteractiveLine(prompt,
                                              buffer,
                                              length,
                                              cursor,
                                              &displayed_length,
                                              &displayed_prompt_lines);
                    } else {
                        shellWriteStdoutChar('\a');
                    }
                    continue;
                } else if (final == 'Z' || (final == '~' && csi_len >= 2 && csi[0] == '9')) {
                    /* Some iOS/iPadOS keyboard paths emit Tab as CSI Z/backtab (or 9~). */
                    alt_dot_active = false;
                    alt_dot_offset = 0;
                    if (!interactiveHandleTabCompletion(prompt,
                                                        &buffer,
                                                        &length,
                                                        &cursor,
                                                        &capacity,
                                                        &displayed_length,
                                                        &displayed_prompt_lines,
                                                        &scratch)) {
                        shellWriteStdoutChar('\a');
                    } else {
                        history_index = 0;
                    }
                    continue;
                } else if (final == '~' && csi_len >= 2 && csi[0] == '3') { /* Delete */
                        alt_dot_active = false;
                        alt_dot_offset = 0;
                        if (cursor < length) {
                            size_t next = interactiveNextGlyph(buffer, length, cursor);
                            memmove(buffer + cursor, buffer + next, length - next);
                            length -= next - cursor;
                            buffer[length] = '\0';
                            redrawInteractiveLine(prompt,
                                                  buffer,
                                                  length,
                                                  cursor,
                                                  &displayed_length,
                                                  &displayed_prompt_lines);
                            history_index = 0;
                            interactiveUpdateScratch(&scratch, buffer, length);
                        } else {
                            shellWriteStdoutChar('\a');
                        }
                    continue;
                }
                continue;
            }
            if (seq[0] >= 0x80) {
                /* Meta with a character beyond ASCII is bound to nothing: take the whole
                 * character, so its other bytes don't land on the line. */
                uint32_t meta_cp = 0;
                char meta_bytes[4];
                size_t meta_len = 0;
                (void)interactiveReadUtf8Codepoint(seq[0], &meta_cp, meta_bytes, &meta_len);
                alt_dot_active = false;
                alt_dot_offset = 0;
                shellWriteStdoutChar('\a');
                continue;
            }
            if (interactiveHandleAltShortcut(seq[0],
                                             prompt,
                                             &buffer,
                                             &length,
                                             &cursor,
                                             &capacity,
                                             &displayed_length,
                                             &displayed_prompt_lines,
                                             &history_index,
                                             &scratch,
                                             &kill_buffer,
                                             &alt_dot_offset,
                                             &alt_dot_active)) {
                continue;
            }
            alt_dot_active = false;
            alt_dot_offset = 0;
            continue;
        }

        if (ch == '\t') { /* Tab completion */
            alt_dot_active = false;
            alt_dot_offset = 0;
            if (!interactiveHandleTabCompletion(prompt,
                                                &buffer,
                                                &length,
                                                &cursor,
                                                &capacity,
                                                &displayed_length,
                                                &displayed_prompt_lines,
                                                &scratch)) {
                shellWriteStdoutChar('\a');
            } else {
                history_index = 0;
            }
            continue;
        }

        if (ch >= 0x80) {
            /* A character beyond ASCII goes in whole. Bytes that make no character go in as
             * they are, as bash takes them. The few runes macOS's Option key composes for a
             * Meta shortcut still run the shortcut. */
            uint32_t cp = 0;
            char utf8_bytes[4];
            size_t utf8_len = 0;
            unsigned char alt_key = 0;
            bool whole = interactiveReadUtf8Codepoint(ch, &cp, utf8_bytes, &utf8_len);
            if (whole && interactiveMapMacOptionComposedRune((wchar_t)cp, &alt_key) &&
                interactiveHandleAltShortcut(alt_key,
                                             prompt,
                                             &buffer,
                                             &length,
                                             &cursor,
                                             &capacity,
                                             &displayed_length,
                                             &displayed_prompt_lines,
                                             &history_index,
                                             &scratch,
                                             &kill_buffer,
                                             &alt_dot_offset,
                                             &alt_dot_active)) {
                continue;
            }
            alt_dot_active = false;
            alt_dot_offset = 0;
            if (!interactiveInsertText(&buffer, &length, &capacity, &cursor, utf8_bytes, utf8_len)) {
                shellWriteStdoutChar('\a');
                continue;
            }
            redrawInteractiveLine(prompt,
                                  buffer,
                                  length,
                                  cursor,
                                  &displayed_length,
                                  &displayed_prompt_lines);
            history_index = 0;
            interactiveUpdateScratch(&scratch, buffer, length);
            continue;
        }

        if (ch == 0) {
            /* A byte 0 is the end-of-file key typed while a command ran and nothing read it:
             * the raw prompt reads it as that, as on Linux. Nothing to do, and no bell. */
            continue;
        }
        if (!isprint(ch)) {
            alt_dot_active = false;
            alt_dot_offset = 0;
            shellWriteStdoutChar('\a');
            continue;
        }

        alt_dot_active = false;
        alt_dot_offset = 0;

        if (length + 1 >= capacity) {
            size_t new_capacity = capacity * 2;
            if (new_capacity <= length + 1) {
                new_capacity = length + 2;
            }
            char *new_buffer = (char *)realloc(buffer, new_capacity);
            if (!new_buffer) {
                shellWriteStdoutChar('\a');
                continue;
            }
            buffer = new_buffer;
            capacity = new_capacity;
        }

        if (cursor < length) {
            memmove(buffer + cursor + 1, buffer + cursor, length - cursor);
        }
        buffer[cursor] = (char)ch;
        cursor++;
        length++;
        buffer[length] = '\0';
        redrawInteractiveLine(prompt,
                              buffer,
                              length,
                              cursor,
                              &displayed_length,
                              &displayed_prompt_lines);
        history_index = 0;
        interactiveUpdateScratch(&scratch, buffer, length);
    }
    shellSetPromptReadActive(false);
    if (getenv("PSCALI_PROMPT_DEBUG")) {
        fprintf(stderr, "[prompt-read] loop-exit done=%d eof=%d len=%zu\n", (int)done, (int)eof_requested, length);
    }

    interactiveRestoreSigtstpHandler();
    if (getenv("PSCALI_PROMPT_DEBUG")) {
        fprintf(stderr, "[prompt-read] restoring-termios\n");
    }
    interactiveRestoreTerminal();
    if (getenv("PSCALI_PROMPT_DEBUG")) {
        fprintf(stderr, "[prompt-read] restored-termios\n");
    }
    free(scratch);
    free(kill_buffer);

    if (interrupted) {
        free(buffer);
        if (out_interrupted) {
            *out_interrupted = true;
        }
        return NULL;
    }

    if (eof_requested && (length == 0 || gPromptSignalEnded)) {
        free(buffer);
        if (out_eof) {
            *out_eof = true;
        }
        return NULL;
    }

    if (!done) {
        free(buffer);
        if (out_editor_failed) {
            *out_editor_failed = true;
        }
        return NULL;
    }

    char *result = (char *)realloc(buffer, length + 1);
    if (!result) {
        result = buffer;
    }
    result[length] = '\0';
    return result;
}

/* Read one more physical line for a command that is not finished yet.  Mirrors
 * the session loop's own read, but prompts with PS2 and skips history-event
 * expansion: a continuation line belongs to the command already being built.
 * Returns NULL when input ran out. */
static char *readContinuationLine(bool tty, bool *out_eof, bool *out_interrupted) {
    if (out_eof) {
        *out_eof = false;
    }
    if (out_interrupted) {
        *out_interrupted = false;
    }
    char *prompt_storage = shellResolveContinuationPrompt();
    const char *prompt = prompt_storage ? prompt_storage : "> ";
    char *line = NULL;
    if (tty) {
        bool interactive_eof = false;
        bool editor_failed = false;
        bool interactive_interrupted = false;
        line = readInteractiveLine(prompt, &interactive_eof, &editor_failed,
                                   &interactive_interrupted);
        if (!line && (interactive_eof || interactive_interrupted)) {
            free(prompt_storage);
            if (out_eof && interactive_eof) {
                *out_eof = true;
            }
            if (out_interrupted && interactive_interrupted) {
                *out_interrupted = true;
            }
            return NULL;
        }
        /* The line editor gave up - fall through to the plain read. */
    }
    if (!line) {
        if (pscalRuntimeStdinIsInteractive()) {
            shellWriteStdoutStr(prompt);
        }
        ssize_t read = 0;
        int read_err = 0;
        line = readLineFd(STDIN_FILENO, &read, &read_err);
        if (!line) {
            shellRuntimeEnsureStandardFds();
            if (out_eof) {
                *out_eof = true;
            }
        }
    }
    free(prompt_storage);
    return line;
}

/* Append `more` to `line` as a fresh physical line, freeing both on failure.
 * Returns the joined buffer, or NULL if it could not grow. */
static char *appendContinuationLine(char *line, const char *more) {
    size_t line_len = line ? strlen(line) : 0;
    size_t more_len = more ? strlen(more) : 0;
    bool needs_newline = (line_len == 0 || line[line_len - 1] != '\n');
    char *joined = (char *)realloc(line, line_len + (needs_newline ? 1 : 0) + more_len + 1);
    if (!joined) {
        free(line);
        return NULL;
    }
    if (needs_newline) {
        joined[line_len++] = '\n';
    }
    if (more_len) {
        memcpy(joined + line_len, more, more_len);
    }
    joined[line_len + more_len] = '\0';
    return joined;
}

#if defined(PSCAL_TARGET_IOS)
/* As bash's checkwinsize: the terminal says how big it is, and the variables follow. A tab's
 * environment is its own, so nothing else keeps them current. */
static void shellSyncWindowVariables(void) {
    struct winsize ws;
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) != 0 || ws.ws_col == 0 || ws.ws_row == 0) {
        return;
    }
    char buffer[16];
    snprintf(buffer, sizeof(buffer), "%u", (unsigned)ws.ws_col);
    const char *current = getenv("COLUMNS");
    if (!current || strcmp(current, buffer) != 0) {
        setenv("COLUMNS", buffer, 1);
    }
    snprintf(buffer, sizeof(buffer), "%u", (unsigned)ws.ws_row);
    current = getenv("LINES");
    if (!current || strcmp(current, buffer) != 0) {
        setenv("LINES", buffer, 1);
    }
}
#endif

static int runInteractiveSession(const ShellRunOptions *options) {
    ShellRunOptions exec_opts = *options;
    exec_opts.no_cache = 1;
    exec_opts.quiet = options->quiet;
    exec_opts.exit_on_signal = false;
    exec_opts.keep_line_state = true;

    int last_status = shellRuntimeLastStatus();
    gPromptSignalEnded = false;
    bool tty = pscalRuntimeStdinIsInteractive();
    const char *force_no_tty = getenv("PSCAL_FORCE_NO_TTY");
    if (force_no_tty && *force_no_tty && force_no_tty[0] != '0') {
        tty = false;
    }
    shellHistoryConfigurePersistenceFromEnv();
    shellHistoryLoadFromFile();

    while (true) {
#if defined(PSCAL_TARGET_IOS)
        shellEnsureSelfVprocActive();
        shellSyncWindowVariables();
#endif
        shellRuntimeForgetInterrupt();
        shellRuntimeEnsureStandardFds();
        shellRuntimeRestoreForeground();
        /* What came while no line ran: Ctrl-C at the prompt, where there is a trap for it. */
        shellRuntimeProcessPendingSignals();
        if (shellRuntimeConsumeExitRequested()) {
            last_status = shellRuntimeLastStatus();
            break;
        }
        if (pscalRuntimeStdinIsInteractive()) {
            shellRuntimeJobsBeforePrompt();
        }
        char *prompt_storage = shellResolveInteractivePrompt();
        const char *prompt = prompt_storage ? prompt_storage : "exsh$ ";
        char *line = NULL;
        bool interactive_eof = false;
        bool editor_failed = false;
        if (tty) {
            bool interrupted = false;
            line = readInteractiveLine(prompt, &interactive_eof, &editor_failed, &interrupted);
            if (interrupted) {
                last_status = 128 + SIGINT;
                shellRuntimeSetPromptStatus(last_status);
                free(prompt_storage);
                continue;
            }
            if (!line && editor_failed) {
#if defined(PSCAL_TARGET_IOS)
                if (pscalRuntimeStdinIsInteractive() && !pscalRuntimeStdinHasRealTTY()) {
                    usleep(1000);
                    free(prompt_storage);
                    continue;
                }
#endif
                tty = false;
            }
            if (!line && interactive_eof) {
                shellWriteStdoutChar('\n');
                free(prompt_storage);
                if (gPromptSignalEnded) {
                    last_status = shellRuntimeLastStatus();
                }
                break;
            }
        }
        ssize_t read = 0;
        if (!line) {
            if (pscalRuntimeStdinIsInteractive()) {
                shellWriteStdoutStr(prompt);
            }
            int read_err = 0;
            line = readLineFd(STDIN_FILENO, &read, &read_err);
            if (!line) {
                int saved_errno = read_err;
                shellRuntimeEnsureStandardFds();
                if (saved_errno == EBADF || saved_errno == EIO) {
                    free(prompt_storage);
                    continue;
                }
                if (pscalRuntimeStdinIsInteractive()) {
                    shellWriteStdoutChar('\n');
                }
                free(prompt_storage);
                break;
            }
        } else {
            read = (ssize_t)strlen(line);
        }
        if (getenv("PSCALI_PROMPT_DEBUG")) {
            fprintf(stderr, "[prompt-loop] line-read bytes=%zd text='%s'\n", read, line ? line : "(null)");
        }
        free(prompt_storage);
        bool only_whitespace = true;
        for (ssize_t i = 0; i < read; ++i) {
            if (line[i] != ' ' && line[i] != '\t' && line[i] != '\n' && line[i] != '\r') {
                only_whitespace = false;
                break;
            }
        }
        if (only_whitespace) {
            free(line);
            continue;
        }

        char *expanded_line = NULL;
        bool used_history = false;
        char *history_error = NULL;
        if (!shellRuntimeExpandHistoryReference(line, &expanded_line, &used_history, &history_error)) {
            if (history_error) {
                fprintf(stderr, "exsh: %s: event not found\n", history_error);
                free(history_error);
            } else {
                fprintf(stderr, "exsh: history expansion failed\n");
            }
            free(line);
            continue;
        }
        if (used_history && pscalRuntimeStdinIsInteractive()) {
            shellWriteStdoutStr(expanded_line);
            shellWriteStdoutChar('\n');
        }
        if (history_error) {
            free(history_error);
        }
        free(line);
        line = expanded_line;
        if (getenv("PSCALI_PROMPT_DEBUG")) {
            fprintf(stderr, "[prompt-loop] post-history line='%s'\n", line ? line : "(null)");
        }

        /* A compound command typed over several lines - `for x in ...; do` with
         * its body below - arrives here one physical line at a time.  Keep
         * reading with the secondary prompt until the construct closes.  If
         * input runs out first, fall through and let the real parse error
         * print, which is what a script hitting the same text would see. */
        bool continuation_eof = false;
        bool continuation_interrupted = false;
        while (line && !continuation_eof && !continuation_interrupted &&
               shellSourceIsIncomplete(line)) {
            if (getenv("PSCALI_PROMPT_DEBUG")) {
                fprintf(stderr, "[prompt-loop] incomplete, reading continuation\n");
            }
            char *more = readContinuationLine(tty, &continuation_eof,
                                              &continuation_interrupted);
            if (!more) {
                break;
            }
            line = appendContinuationLine(line, more);
            free(more);
        }
        if (gPromptSignalEnded) {
            free(line);
            last_status = shellRuntimeLastStatus();
            break;
        }
        if (!line) {
            fprintf(stderr, "exsh: out of memory reading continuation line\n");
            continue;
        }
        if (continuation_interrupted) {
            /* Ctrl-C at the secondary prompt throws the half-built command
             * away, as it does at the primary one. */
            free(line);
            shellRuntimeSetPromptStatus(128 + SIGINT);
            last_status = 128 + SIGINT;
            continue;
        }
        if (continuation_eof && pscalRuntimeStdinIsInteractive()) {
            shellWriteStdoutChar('\n');
        }

        char *expanded_tilde = interactiveExpandTilde(line);
        if (!expanded_tilde) {
            fprintf(stderr, "exsh: failed to expand home directory\n");
            free(line);
            continue;
        }
        if (getenv("PSCALI_PROMPT_DEBUG")) {
            fprintf(stderr, "[prompt-loop] running line='%s'\n", expanded_tilde);
        }
        shellRuntimeRecordHistory(line);
        bool exit_requested = false;
        /* An interrupt noted while this shell sat at its prompt was never this line's. A Ctrl-C at
         * this prompt is the editor's, which has dealt with it. */
        shellRuntimeForgetInterrupt();
        /* A command gets the terminal as it is anywhere else: line mode with echo, ISIG on,
         * Ctrl-D as end of file, and raw mode only if it asks. A tab's terminal turns Ctrl-C
         * and Ctrl-Z into signals to the foreground group itself, as Linux's line discipline
         * does (L20). On a Mac the iOS build's interactive shell runs on such a terminal too,
         * behind the host terminal bridge. */
        last_status = shellRunSource(expanded_tilde, "<stdin>", &exec_opts, &exit_requested);
        /* What the line's last command was sent runs before the next prompt. */
        shellRuntimeProcessPendingSignals();
        if (shellRuntimeConsumeExitRequested()) {
            exit_requested = true;
            last_status = shellRuntimeLastStatus();
        }
        if (shellRuntimeTakeLineInterrupt()) {
            last_status = 128 + SIGINT;
        }
        shellRuntimeSetPromptStatus(last_status);
        free(expanded_tilde);
        free(line);
        if (exit_requested) {
            break;
        }
    }

    shellRuntimeRunExitTrap();
    return last_status;
}

#if defined(PSCAL_TARGET_IOS)
int exsh_main(int argc, char **argv);
extern void smallclueAppSetCommandRunner(int (*runner)(int argc, char **argv));
extern void smallclueUtmpTerminalOpened(uint64_t session, pid_t pid);
extern void smallclueUtmpTerminalClosed(uint64_t session);

/* What smallclue runs when a program started from an applet is a frontend or a script. Its
 * thread may have no context of its own, and a new thread's default is one that other shells
 * may be using. */
static int exshRunChildCommand(int argc, char **argv) {
    char **shell_argv = (char **)calloc((size_t)argc + 5, sizeof(char *));
    if (!shell_argv) {
        return 126;
    }
    shell_argv[0] = (char *)"exsh";
    shell_argv[1] = (char *)"-c";
    /* As on Linux the program takes this task over, so that a signal for it reaches its traps. As a command of this shell
     * it had a task of its own, and the signal ended the shell. */
    shell_argv[2] = (char *)"exec -- \"$@\"";
    shell_argv[3] = (char *)"exsh";
    memcpy(shell_argv + 4, argv, (size_t)argc * sizeof(char *));
    ShellRuntimeState *context = shellRuntimeCreateContext();
    if (context) {
        /* Or it takes the jobs of the shell above for its own, and that one's `wait` finds them gone. */
        shellRuntimeContextStartedAsCommand(context);
    }
    ShellRuntimeState *previous = context ? shellRuntimeActivateContext(context) : NULL;
    int status = exsh_main(argc + 4, shell_argv);
    if (context) {
        shellRuntimeActivateContext(previous);
        shellRuntimeDestroyContext(context);
    }
    free(shell_argv);
    return status;
}
#endif

#if defined(PSCAL_TARGET_IOS)
/* Whether renaming gave another path, and didn't only take a slash off the end. */
static bool exshPathsDiffer(const char *before, const char *after) {
    size_t length = strlen(after);
    return strncmp(before, after, length) != 0 || (before[length] != '\0' && strcmp(before + length, "/") != 0);
}

/* The app's name for a host path under the root (/home for .../Documents/home), in out. With
 * resolve, another spelling of the root (/private/var against /var) is found through realpath. */
static bool exshAppPathName(const char *host, char *out, size_t out_size, bool resolve) {
    if (!host || host[0] != '/') {
        return false;
    }
    if (pathTruncateStrip(host, out, out_size) && exshPathsDiffer(host, out)) {
        return true;
    }
    return resolve && out_size >= PATH_MAX && pscalPathVirtualized_realpath(host, out) != NULL &&
           exshPathsDiffer(host, out);
}

/* A colon list with each host path renamed; "~", "." and the app's own names stay as they are. */
static void exshNameEnvListInAppTerms(const char *name) {
    const char *value = getenv(name);
    if (!value || !*value) {
        return;
    }
    size_t cap = strlen(value) * 2 + PATH_MAX + 1;
    char *out = (char *)malloc(cap);
    char *copy = strdup(value);
    if (!out || !copy) {
        free(out);
        free(copy);
        return;
    }
    out[0] = '\0';
    size_t len = 0;
    bool changed = false;
    char *cursor = copy;
    for (;;) {
        char *colon = strchr(cursor, ':');
        if (colon) {
            *colon = '\0';
        }
        char named[PATH_MAX];
        const char *part = cursor;
        if (exshAppPathName(cursor, named, sizeof(named), false)) {
            part = named;
            changed = true;
        }
        size_t part_len = strlen(part);
        if (len + part_len + 2 > cap) {
            changed = false;
            break;
        }
        if (cursor != copy) {
            out[len++] = ':';
        }
        memcpy(out + len, part, part_len);
        len += part_len;
        out[len] = '\0';
        if (!colon) {
            break;
        }
        cursor = colon + 1;
    }
    if (changed) {
        setenv(name, out, 1);
    }
    free(out);
    free(copy);
}

/* The app starts a tab with host paths in its environment (.../Documents/home for $HOME), while pwd,
 * realpath and /proc/self/fd give the app's names. This tab's copy of the environment gets the app's
 * names (/home, /tmp, /bin); the process's keeps the host's for what reads that one and takes no
 * app paths (Swift, Go, libgit2). On the iOS-flavoured host the root is $HOME itself, whose name
 * would be "/": there nothing is renamed. */
static void exshNameEnvironmentInAppTerms(void) {
    const char *home = getenv("HOME");
    char named[PATH_MAX];
    if (!home || home[0] != '/' || !pathTruncateEnabled()) {
        return;
    }
    if (!exshAppPathName(home, named, sizeof(named), true)) {
        return;
    }
    if (strcmp(named, "/") == 0) {
        return;
    }
    setenv("HOME", named, 1);
    const char *tmp = getenv("TMPDIR");
    if (tmp && exshAppPathName(tmp, named, sizeof(named), true) && strcmp(named, "/") != 0) {
        setenv("TMPDIR", named, 1);
    } else if (tmp) {
        /* The host's own, which a sandboxed Mac app's process can get back at any time: no path here. */
        setenv("TMPDIR", "/tmp", 1);
    }
    exshNameEnvListInAppTerms("PATH");
    exshNameEnvListInAppTerms("SESSIONPATH");
}
#endif

/* What bash takes before a script or -c, besides the options of `set`. */
typedef struct {
    const char *rc_file; /* --rcfile */
    bool command;        /* -c: the first word that is no option is what to run */
    bool from_stdin;     /* -s: such words are parameters */
    bool interactive;    /* -i */
    bool login;          /* -l */
    bool parse_only;     /* -n */
    bool monitor;        /* -m, which waits until the shell has its signals */
    bool no_rc;
    bool no_profile;
} ExshInvocation;

/* 1 when the word at *INDEX, and maybe the next, is one of them. The options are set in the shell that the script starts
 * as a copy of. -1 when one was named that there is not, which is reported. */
static int exshTakeOption(int argc, char **argv, int *index, ExshInvocation *how) {
    const char *word = argv[*index];
    if (strncmp(word, "--", 2) == 0) {
        if (strcmp(word, "--login") == 0) {
            how->login = true;
        } else if (strcmp(word, "--norc") == 0) {
            how->no_rc = true;
        } else if (strcmp(word, "--noprofile") == 0) {
            how->no_profile = true;
        } else if (strcmp(word, "--posix") == 0) {
            (void)shellRuntimeSetOption("posix", true);
        } else if ((strcmp(word, "--rcfile") == 0 || strcmp(word, "--init-file") == 0) && *index + 1 < argc) {
            how->rc_file = argv[++*index];
        } else {
            return strcmp(word, "--noediting") == 0;
        }
        return 1;
    }
    const bool on = word[0] == '-';
    if ((!on && word[0] != '+') || !word[1]) {
        return 0;
    }
    for (const char *letter = word + 1; *letter; ++letter) {
        bool *own = *letter == 'c'   ? &how->command
                    : *letter == 's' ? &how->from_stdin
                    : *letter == 'i' ? &how->interactive
                    : *letter == 'l' ? &how->login
                    : *letter == 'n' ? &how->parse_only
                    : *letter == 'm' ? &how->monitor
                                     : NULL;
        if (own) {
            *own = on;
        } else if (*letter == 'o' || *letter == 'O') {
            const char *name = *index + 1 < argc ? argv[++*index] : NULL;
            if (!name || !(*letter == 'o' ? shellRuntimeSetOption(name, on) : shellRuntimeSetShopt(name, on))) {
                fprintf(stderr, "exsh: %s: %s\n", name ? name : word,
                        name ? "invalid option name" : "option requires an argument");
                return -1;
            }
        } else if (!shellRuntimeSetOptionLetter(*letter, on) && !strchr("bhpHP", *letter)) {
            return 0;
        }
    }
    return 1;
}

/* The files a shell reads before it does anything else. True when one of them ended it, with *OUT_STATUS. */
static bool exshRunStartup(const ExshInvocation *how, bool interactive, const ShellRunOptions *options, int *out_status) {
    *out_status = EXIT_SUCCESS;
    if (how->login && !how->no_profile) {
        const char *home = getenv("HOME");
        char own[PATH_MAX];
        if (shellRunStartupFile("/etc/profile", options, out_status)) {
            return true;
        }
        if (home && *home && snprintf(own, sizeof(own), "%s/.profile", home) < (int)sizeof(own) &&
            shellRunStartupFile(own, options, out_status)) {
            return true;
        }
    }
    if (!interactive || how->no_rc) {
        return false;
    }
    return how->rc_file ? shellRunStartupFile(how->rc_file, options, out_status) : shellRunStartupConfig(options, out_status);
}

static bool exshMakesBundle(int argc, char **argv) {
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--bundle") == 0 || strcmp(argv[i], "--build") == 0) {
            return true;
        }
        if (argv[i][0] != '-' && (i == 1 || strcmp(argv[i - 1], "-o") != 0)) {
            return false;
        }
    }
    return false;
}

int exsh_main(int argc, char **argv) {
#if defined(PSCAL_TARGET_IOS)
    smallclueAppSetCommandRunner(exshRunChildCommand);
#endif
    FrontendKind previousKind = frontendPushKind(FRONTEND_KIND_SHELL);
#if defined(PSCAL_TARGET_IOS)
    /* In a vproc, in a session that has its shell, this is that shell's command:
     * `exsh x`, `sh -c ...` or a #! script, on the caller's thread and inside the
     * vproc that holds its stdio and redirections. A vproc of its own would write
     * to the terminal, tearing that down would end the caller's session, and $1,
     * $0 and the interactive flag are the caller's too. */
    const bool nested = vprocCurrent() != NULL && vprocGetShellSelfPid() > 0;
    /* A shell that is no one's command has an environment of its own, as a process does. libc's
     * is the whole app's: this copy of it is what the app gave this tab to start with, and no
     * other tab sees what changes after that. */
    VProcEnv *own_env = NULL;
#if defined(PSCAL_TARGET_IOS)
    if (!nested && !vprocEnvCurrent()) {
        own_env = vprocEnvCapture();
        vprocEnvActivate(own_env);
    }
#endif
    /* Centralize SIGINT ownership: block it process-wide before any thread is
     * created, so every thread (shell VM, session readers, tool workers,
     * frontends) inherits SIGINT blocked. A foreground Ctrl-C can then never be
     * delivered asynchronously to a SIG_DFL disposition (which would kill the
     * whole shell); the tool-runner's dedicated sigwait catcher dequeues it and
     * pokes the worker with SIGUSR1 (longjmp interrupt) + sets the VM abort
     * flag. The interactive line editor handles its own Ctrl-C byte. */
    {
        sigset_t block_set;
        sigemptyset(&block_set);
        sigaddset(&block_set, SIGINT);
        /* Also block SIGUSR1 process-wide: it is the tool-runner's worker
         * "poke" used to interrupt blocked applet read()s. Blocking it by
         * default means VM-frontend workers (which never unblock it) treat a
         * stray poke as a harmless no-op instead of being terminated by
         * SIGUSR1's default disposition; applet workers explicitly unblock it.
         * A nested shell's thread has it blocked already: in a vproc this call
         * sets the virtual mask, where it would hold back a script's own trap. */
        if (!nested) {
            sigaddset(&block_set, SIGUSR1);
        }
        pthread_sigmask(SIG_BLOCK, &block_set, NULL);
    }
    /* SIGPIPE ignored for the host process, as the app does before it starts a shell. signal()
     * here and in shellRunSource goes to the vproc's own table, so on the host build a write
     * to a FIFO whose reader had gone ended the whole shell with 141. A write gets EPIPE. */
    if (!nested) {
        struct sigaction ignore_pipe;
        memset(&ignore_pipe, 0, sizeof(ignore_pipe));
        sigemptyset(&ignore_pipe.sa_mask);
        ignore_pipe.sa_handler = SIG_IGN;
        (void)vprocHostSigaction(SIGPIPE, &ignore_pipe, NULL);
    }
    const bool saved_interactive = shellRuntimeIsInteractive();
    char *saved_arg0 = NULL;
    ShellCwdScope cwd_scope = {0};
    void *caller = NULL;
    if (nested) {
        const char *caller_arg0 = shellRuntimeGetArg0();
        saved_arg0 = caller_arg0 ? strdup(caller_arg0) : NULL;
        caller = shellRuntimeCallerPutAside();
        gShellNestedDepth++;
        shellCwdScopeEnter(&cwd_scope);
    }
#define EXSH_RETURN(value)                             \
    do {                                               \
        int __exsh_rc = (value);                       \
        if (nested) {                                  \
            shellCwdScopeLeave(&cwd_scope);            \
            shellRuntimeSetInteractive(saved_interactive); \
            shellRuntimeSetArg0(saved_arg0);           \
            free(saved_arg0);                          \
            shellRuntimeCallerBack(caller);            \
            gShellNestedDepth--;                       \
        } else {                                       \
            shellTeardownSelfVproc(__exsh_rc);         \
        }                                              \
        if (own_env) {                                 \
            vprocEnvActivate(NULL);                    \
            vprocEnvRelease(own_env);                  \
        }                                              \
        frontendPopKind(previousKind);                 \
        return __exsh_rc;                              \
    } while (0)
#else
#define EXSH_RETURN(value)                             \
    do {                                               \
        int __exsh_rc = (value);                       \
        frontendPopKind(previousKind);                 \
        return __exsh_rc;                              \
    } while (0)
#endif
    ShellRunOptions options = {0};
    /* --native and --build apply to the script or the -c text only: not to each line
     * at a prompt, nor to startup files. */
    bool native_flag = false;
    bool build_flag = false;
    options.frontend_path = (argc > 0) ? argv[0] : "exsh";
    options.quiet = true;
    options.suppress_warnings = true;

    registerShellFrontendBuiltins();
    vmSetSuppressStateDump(true);

#if defined(PSCAL_TARGET_IOS)
    if (getenv("PSCALI_PIPE_DEBUG")) {
        char logbuf[1024];
        int written = snprintf(logbuf, sizeof(logbuf), "[exsh-ios] argc=%d", argc);
        for (int i = 0; i < argc && written < (int)sizeof(logbuf) - 8; ++i) {
            int n = snprintf(logbuf + written, sizeof(logbuf) - (size_t)written,
                             " argv[%d]='%s'", i, argv[i] ? argv[i] : "(null)");
            if (n <= 0) {
                break;
            }
            written += n;
        }
        shellDebugLog(logbuf);
    }
    setvbuf(stdout, NULL, _IONBF, 0);
    setvbuf(stderr, NULL, _IONBF, 0);
    if (!nested) {
        shellSetupSelfVproc();
        /* A tab's login, now that its shell has a pid and before its startup
         * file can ask who is on. */
        VProcSessionStdio *terminal = vprocSessionStdioCurrent();
        if (terminal && terminal->session_id != 0) {
            smallclueUtmpTerminalOpened(terminal->session_id, vprocGetShellSelfPid());
        }
    }
#endif

    shellRuntimeSetArg0(options.frontend_path);
    shellRuntimeSetInteractive(false);
    shellRuntimeNoteIgnoredSignals();

    int dump_ext_builtins_flag = 0;
    int prune_cache_flag = 0;
    const char *path = NULL;
    int arg_start_index = argc;
    int bundle_flag = 0;
    const char *bundle_out = NULL;
    char *bundle_default_out = NULL;
    const PscalBundle *self_bundle = NULL;
#ifndef PSCAL_NO_CLI_ENTRYPOINTS
    self_bundle = s_self_bundle;
    s_self_bundle = NULL;
#endif
    if (self_bundle) {
        path = argc > 0 ? argv[0] : "exsh";
        arg_start_index = 1;
    }
    const char *command_string = NULL;
    const char *command_arg0 = NULL;
    int command_param_start = -1;

    /* Self-hosted jobspec test helper for environments (iOS) where the test
     * script file is not present on disk. Invoked as `exsh testjobs`. */
    static const char *kJobspecSelfTest =
        "set -e\n"
        "set -m\n"
        "echo --DB1--\n"
        "if [[ foo == foo ]]; then echo OK; else echo BAD; exit 1; fi\n"
        "echo --J1--\n"
        "sleep 60 &\n"
        "sleep 60 &\n"
        "jobs\n"
        "echo --K1--\n"
        "kill %1\n"
        "sleep 1\n"
        "echo --J2--\n"
        "jobs\n"
        "echo --K2--\n"
        "kill %2 || true\n"
        "sleep 1\n"
        "echo --J3--\n"
        "jobs\n"
        "echo --M1--\n"
        "sleep 60 &\n"
        "sleep 60 &\n"
        "sleep 60 &\n"
        "echo --J4--\n"
        "jobs\n"
        "echo --Kmid--\n"
        "kill %2\n"
        "sleep 1\n"
        "echo --J5--\n"
        "jobs\n"
        "echo --Kall--\n"
        "kill %1 || true\n"
        "kill %3 || true\n";

    ExshInvocation how = {0};
    const bool makes_bundle = !self_bundle && exshMakesBundle(argc, argv);
    for (int i = self_bundle ? argc : 1; i < argc; ++i) {
        /* -v and -h are options of `set` too, when there is something to run with them. */
        const bool alone = i + 1 == argc;
        int taken = 0;
        if ((alone && strcmp(argv[i], "-h") == 0) || strcmp(argv[i], "--help") == 0) {
            printf("%s", SHELL_USAGE);
            EXSH_RETURN(vmExitWithCleanup(EXIT_SUCCESS));
        } else if ((alone && strcmp(argv[i], "-v") == 0) || strcmp(argv[i], "--version") == 0) {
            printf("exsh %s\n", EXSH_RELEASE_VERSION);
            printf("Shell Frontend Version: %s (latest tag: %s)\n",
                   pscal_program_version_string(), pscal_git_tag_string());
            EXSH_RETURN(vmExitWithCleanup(EXIT_SUCCESS));
        } else if (strcmp(argv[i], "--dump-ast-json") == 0) {
            options.dump_ast_json = 1;
        } else if (strcmp(argv[i], "--dump-bytecode") == 0) {
            options.dump_bytecode = 1;
        } else if (strcmp(argv[i], "--dump-bytecode-only") == 0) {
            options.dump_bytecode = 1;
            options.dump_bytecode_only = 1;
        } else if (strcmp(argv[i], "--dump-ext-builtins") == 0) {
            dump_ext_builtins_flag = 1;
        } else if (strcmp(argv[i], "--prune-cache") == 0) {
            prune_cache_flag = 1;
        } else if (strcmp(argv[i], "--no-cache") == 0) {
            options.no_cache = 1;
        } else if (strcmp(argv[i], "--native") == 0) {
            native_flag = true;
        } else if (strcmp(argv[i], "--build") == 0) {
            bundle_flag = 1;
            build_flag = true;
        } else if (strcmp(argv[i], "--semantic-warnings") == 0) {
            options.suppress_warnings = false;
        } else if (strncmp(argv[i], "--vm-trace-head=", 16) == 0) {
            options.vm_trace_head = atoi(argv[i] + 16);
        } else if (strcmp(argv[i], "--verbose") == 0) {
            options.quiet = false;
        } else if (strcmp(argv[i], "-d") == 0) {
            options.verbose_errors = true;
        } else if (strcmp(argv[i], "--bundle") == 0) {
            bundle_flag = 1;
        } else if (makes_bundle && strcmp(argv[i], "-o") == 0 && i + 1 < argc) {
            bundle_out = argv[++i];
        } else if (pscalFxIsCliFlag(argv[i])) {
            const char *fx_value = (i + 1 < argc) ? argv[i + 1] : NULL;
            if (!pscalFxHandleCliFlag(argv[i], fx_value)) {
                EXSH_RETURN(EXIT_FAILURE);
            }
            i++;
        } else if (pscalExtIsCliFlag(argv[i])) {
            const char *ext_value = (i + 1 < argc) ? argv[i + 1] : NULL;
            if (!pscalExtHandleCliFlag(argv[i], ext_value)) {
                EXSH_RETURN(EXIT_FAILURE);
            }
            i++;
        } else if ((taken = exshTakeOption(argc, argv, &i, &how)) != 0) {
            if (taken < 0) {
                EXSH_RETURN(vmExitWithCleanup(2));
            }
        } else {
            const bool over = strcmp(argv[i], "--") == 0 || strcmp(argv[i], "-") == 0;
            if (!over && argv[i][0] == '-') {
                fprintf(stderr, "Unknown option: %s\n%s\n", argv[i], SHELL_USAGE);
                EXSH_RETURN(EXIT_FAILURE);
            }
            i += over;
            if (how.command && i < argc) {
                command_string = argv[i];
                command_arg0 = i + 1 < argc ? argv[i + 1] : NULL;
                command_param_start = i + 2;
            } else if (how.from_stdin) {
                arg_start_index = i;
            } else if (i < argc && !over && strcmp(argv[i], "testjobs") == 0) {
                command_string = kJobspecSelfTest;
                command_param_start = argc;
                command_arg0 = argv[0];
            } else if (i < argc) {
                path = argv[i];
                arg_start_index = i + 1;
            }
            break;
        }
    }
    if (how.command && !command_string) {
        const char *program = options.frontend_path ? options.frontend_path : "exsh";
        const char *slash = strrchr(program, '/');
        const char *backslash = strrchr(program, '\\');
        if (backslash && (!slash || backslash > slash)) {
            slash = backslash;
        }
        fprintf(stderr, "%s: -c: option requires an argument\n", slash && slash[1] ? slash + 1 : program);
        EXSH_RETURN(vmExitWithCleanup(2));
    }
    options.parse_only = how.parse_only;

    if (dump_ext_builtins_flag) {
        shellDumpBuiltins(stdout);
        EXSH_RETURN(vmExitWithCleanup(EXIT_SUCCESS));
    }

    if (prune_cache_flag) {
        EXSH_RETURN(vmExitWithCleanup(pruneBytecodeCache(stdout, !options.quiet)));
    }

    if (bundle_flag) {
        if (!path) {
            fprintf(stderr, "exsh: --bundle needs a script file\n");
            EXSH_RETURN(vmExitWithCleanup(2));
        }
        if (!pscalBundleTrailingArgs("exsh", argc, argv, arg_start_index, &bundle_out)) {
            EXSH_RETURN(vmExitWithCleanup(2));
        }
        arg_start_index = argc;
        if (!bundle_out) {
            bundle_default_out = pscalBundleDefaultOutput(path);
            bundle_out = bundle_default_out;
        }
    }

    shellSyncIdentityEnvFromPasswd();
    setenv("EXSH_LAST_STATUS", "0", 1);
    unsetenv("BASH"); /* the caller's: this shell names itself */
#if defined(PSCAL_TARGET_IOS)
    if (!nested) {
        exshNameEnvironmentInAppTerms();
    }
#endif
    {
        /* An inherited $PWD counts only if it names where we are. */
        const char *pwd = getenv("PWD");
        struct stat named;
        struct stat here;
        char cwd[PATH_MAX];
#if defined(PSCAL_TARGET_IOS)
        /* The names here are the app's. */
        bool same = pwd && pwd[0] == '/' && pscalPathVirtualized_stat(pwd, &named) == 0 &&
                    pscalPathVirtualized_stat(".", &here) == 0 &&
                    named.st_dev == here.st_dev && named.st_ino == here.st_ino;
        if (!same && pscalPathVirtualized_getcwd(cwd, sizeof(cwd))) {
            setenv("PWD", cwd, 1);
        }
#else
        bool same = pwd && pwd[0] == '/' && stat(pwd, &named) == 0 && stat(".", &here) == 0 &&
                    named.st_dev == here.st_dev && named.st_ino == here.st_ino;
        if (!same && getcwd(cwd, sizeof(cwd))) {
            setenv("PWD", cwd, 1);
        }
#endif
    }
    shellRuntimeInitExports();
    shellRuntimeInitSignals();
    if (how.monitor) {
        (void)shellRuntimeSetOption("monitor", true);
    }
    const bool at_terminal = !path && !command_string && pscalRuntimeStdinIsInteractive();
    const bool interactive = at_terminal || how.interactive;
    shellRuntimeSetInteractive(interactive);
    shellRuntimeSetCommandsFrom(path ? 0 : command_string ? 'c' : 's');
    if (at_terminal) {
        shellRuntimeInitJobControl();
    }
    int startup_status = EXIT_SUCCESS;
    if (exshRunStartup(&how, interactive, &options, &startup_status)) {
        EXSH_RETURN(vmExitWithCleanup(startup_status));
    }

    if (path) {
        errno = 0;
        char *src = NULL;
        if (self_bundle) {
            src = strdup(self_bundle->source ? self_bundle->source : "");
            if (!self_bundle->source) {
                fprintf(stderr, "%s: this bundle carries no script text\n", path);
                free(src);
                EXSH_RETURN(vmExitWithCleanup(EXIT_FAILURE));
            }
        } else {
            size_t length = 0;
            src = pscalReadTextFile(path, &length);
            if (src && shellTextLooksBinary(src, length, 80)) {
                fprintf(stderr, "exsh: %s: cannot execute binary file\n", path);
                free(src);
                EXSH_RETURN(126);
            }
            if (src) shellDropNulls(src, length);
        }
        if (!src) {
            /* As a shell reports a script it could not find or could not read. */
            int error = errno;
            fprintf(stderr, "exsh: %s: %s\n", path, strerror(error));
            EXSH_RETURN(error == ENOENT ? 127 : 126);
        }
        if (!shellRuntimeSetParameters(argv + arg_start_index, argc - arg_start_index)) {
            free(src);
            EXSH_RETURN(EXIT_FAILURE);
        }
        shellRuntimeSetArg0(path);
        shellRuntimeSetScriptName(path);
        bool exit_requested = false;
        ShellRunOptions script_options = options;
        script_options.exit_on_signal = true;
        script_options.bundle = self_bundle;
        script_options.bundle_out = bundle_out;
        script_options.native = native_flag;
        script_options.build = build_flag;
        int status = shellRunSource(src, path, &script_options, &exit_requested);
        (void)exit_requested;
        free(src);
        free(bundle_default_out);
        shellRuntimeSetArg0(options.frontend_path);
        EXSH_RETURN(vmExitWithCleanup(status));
    }

    if (command_string) {
        if (command_arg0) {
            shellRuntimeSetArg0(command_arg0);
        }
        if (command_param_start < 0 || command_param_start > argc) {
            command_param_start = argc;
        }
        if (!shellRuntimeSetParameters(argv + command_param_start, argc - command_param_start)) {
            EXSH_RETURN(EXIT_FAILURE);
        }
        ShellRunOptions command_options = options;
        command_options.native = native_flag;
        command_options.no_cache = 1;
        command_options.exit_on_signal = true;
        bool exit_requested = false;
        int status = shellRunSource(command_string, "<command>", &command_options, &exit_requested);
        (void)exit_requested;
        shellRuntimeSetArg0(options.frontend_path);
        EXSH_RETURN(vmExitWithCleanup(status));
    }

    if (!shellRuntimeSetParameters(argv + arg_start_index, how.from_stdin ? argc - arg_start_index : 0)) {
        EXSH_RETURN(EXIT_FAILURE);
    }
    if (at_terminal) {
        int status = runInteractiveSession(&options);
        EXSH_RETURN(vmExitWithCleanup(status));
    }

    char *stdin_src = readStreamFd(STDIN_FILENO);
    if (!stdin_src) {
        EXSH_RETURN(EXIT_FAILURE);
    }

    ShellRunOptions stdin_opts = options;
    stdin_opts.no_cache = 1;
    stdin_opts.exit_on_signal = true;
    bool exit_requested = false;
    int status = shellRunSource(stdin_src, "<stdin>", &stdin_opts, &exit_requested);
    (void)exit_requested;
    free(stdin_src);
    EXSH_RETURN(vmExitWithCleanup(status));
}
#undef EXSH_RETURN

#ifndef PSCAL_NO_CLI_ENTRYPOINTS
#if defined(PSCAL_TARGET_IOS) && EXSH_HOST_TERMINAL
static bool hostBridgeWanted(int argc, char **argv);
static int hostBridgeRun(int argc, char **argv);
#endif
#if defined(__APPLE__) && !defined(PSCAL_TARGET_IOS)
/* A stage or a subshell is a fork of this process, which has a second thread while it reads what a $(...) writes. The
 * Objective-C runtime ends such a child when it first needs a class, as SystemInfo does to ask for the GPU, unless the
 * program has the first of these sections, which says that its other threads leave the runtime alone. It is looked for
 * only in a program with Objective-C in it, which is what the second says: version 0, and the flags every compiler sets. */
__attribute__((used, section("__DATA,__objc_fork_ok"))) static const int kForkedChildMayUseObjc = 1;
__attribute__((used, section("__DATA,__objc_imageinfo,regular,no_dead_strip"))) static const unsigned kObjcImageInfo[2] = {0, 64};
#endif

int main(int argc, char **argv) {
#if defined(PSCAL_TARGET_IOS) && EXSH_HOST_TERMINAL
    if (hostBridgeWanted(argc, argv)) {
        return hostBridgeRun(argc, argv);
    }
#endif
    PscalBundle bundle;
    int bundled = pscalBundleOpenSelf(FRONTEND_KIND_SHELL, &bundle);
    if (bundled < 0) {
        return EXIT_FAILURE;
    }
    if (bundled > 0) {
        s_self_bundle = &bundle;
        int status = exsh_main(argc, argv);
        pscalBundleFree(&bundle);
        return status;
    }
    return exsh_main(argc, argv);
}
#elif defined(PSCAL_TARGET_IOS) && defined(SDL)
#include "SDL_main.h"
int SDL_main(int argc, char **argv) {
    return exsh_main(argc, argv);
}
#endif

#if defined(PSCAL_TARGET_IOS)
typedef struct {
    int argc;
    char **argv;
    struct pscal_fd *pty_master;
    struct pscal_fd *pty_slave;
    uint64_t session_id;
    PSCALRuntimeContext *runtime_ctx;
} ShellSessionContext;

/* Ensure shell session threads have enough stack for frontends (rea/clike). */
#define SHELL_SESSION_THREAD_STACK_SZ (32 * 1024 * 1024)

extern void pscalRuntimeShellSessionExited(uint64_t session_id, int status) __attribute__((weak));
extern void pscalRuntimeKernelSessionExited(uint64_t session_id, int status) __attribute__((weak));
extern int32_t pscalRuntimePromptReadyForSession(uint64_t session_id) __attribute__((weak));
extern void pscalRuntimeRegisterShellThread(uint64_t session_id, pthread_t tid) __attribute__((weak));
extern ShellRuntimeState *pscalRuntimeShellContextForSession(uint64_t session_id) __attribute__((weak));
extern void PSCALRuntimeRegisterSessionContext(uint64_t session_id) __attribute__((weak));
extern void PSCALRuntimeUnregisterSessionContext(uint64_t session_id) __attribute__((weak));
extern PSCALRuntimeContext *PSCALRuntimeGetCurrentRuntimeContext(void) __attribute__((weak));
extern void PSCALRuntimeSetCurrentRuntimeContext(PSCALRuntimeContext *ctx) __attribute__((weak));
extern void PSCALRuntimeSetCurrentRuntimeStdio(VProcSessionStdio *stdio_ctx) __attribute__((weak));
extern int smallclueMain(int argc, char **argv) __attribute__((weak));
typedef struct SmallclueApplet SmallclueApplet;
extern const SmallclueApplet *smallclueFindApplet(const char *name) __attribute__((weak));

#if EXSH_HOST_TERMINAL && !defined(PSCAL_NO_CLI_ENTRYPOINTS)
/* The session the host terminal bridge runs, and how it ended. */
#define EXSH_HOST_BRIDGE_SESSION_ID 1
static pthread_mutex_t gHostBridgeMu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t gHostBridgeCv = PTHREAD_COND_INITIALIZER;
static bool gHostBridgeDone = false;
static int gHostBridgeStatus = 0;
#endif

static void shellSessionNotifyExit(uint64_t session_id, int status) {
#if EXSH_HOST_TERMINAL && !defined(PSCAL_NO_CLI_ENTRYPOINTS)
    if (session_id == EXSH_HOST_BRIDGE_SESSION_ID) {
        pthread_mutex_lock(&gHostBridgeMu);
        gHostBridgeDone = true;
        gHostBridgeStatus = status;
        pthread_cond_broadcast(&gHostBridgeCv);
        pthread_mutex_unlock(&gHostBridgeMu);
    }
#endif
    if (pscalRuntimeShellSessionExited) {
        pscalRuntimeShellSessionExited(session_id, status);
    }
    if (pscalRuntimeKernelSessionExited) {
        pscalRuntimeKernelSessionExited(session_id, status);
    }
}

static void shellNotifyPromptReady(void) {
    if (!pscalRuntimePromptReadyForSession) {
        return;
    }
    VProcSessionStdio *session_stdio = vprocSessionStdioCurrent();
    if (!session_stdio || session_stdio->session_id == 0) {
        return;
    }
    (void)pscalRuntimePromptReadyForSession(session_stdio->session_id);
}

static char **shellCopyArgv(int argc, char **argv) {
    if (argc <= 0 || !argv) {
        return NULL;
    }
    char **copy = (char **)calloc((size_t)argc, sizeof(char *));
    if (!copy) {
        return NULL;
    }
    for (int i = 0; i < argc; ++i) {
        const char *src = argv[i] ? argv[i] : "";
        copy[i] = strdup(src);
        if (!copy[i]) {
            for (int j = 0; j < i; ++j) {
                free(copy[j]);
            }
            free(copy);
            return NULL;
        }
    }
    return copy;
}

static void shellFreeArgv(char **argv, int argc) {
    if (!argv) {
        return;
    }
    for (int i = 0; i < argc; ++i) {
        free(argv[i]);
    }
    free(argv);
}

static void shellCloseSessionFds(ShellSessionContext *ctx) {
    if (!ctx) {
        return;
    }
    if (ctx->pty_master) {
        pscal_fd_close(ctx->pty_master);
        ctx->pty_master = NULL;
    }
    if (ctx->pty_slave) {
        pscal_fd_close(ctx->pty_slave);
        ctx->pty_slave = NULL;
    }
}

static bool shellIoDebugEnabled(void) {
    const char *env = getenv("PSCALI_IO_DEBUG");
    if (!env || env[0] == '\0') {
        return false;
    }
    return strcmp(env, "0") != 0;
}

static int shellRunSessionArgv(int argc, char **argv) {
    const char *arg0 = (argc > 0 && argv && argv[0]) ? argv[0] : "exsh";
    const char *slash = strrchr(arg0, '/');
    const char *call_name = (slash && slash[1] != '\0') ? slash + 1 : arg0;

#if defined(PSCAL_TARGET_IOS)
    /* Only a task of this thread's own. A new tab's thread has none yet, and getpid there
     * names the first tab's shell, or the app itself before any shell: both took this name. */
    VProc *self_vp = vprocCurrent();
    if (self_vp && call_name && call_name[0] != '\0') {
        vprocSetCommandLabel(vprocPid(self_vp), call_name);
    }
#endif

    if (strcmp(call_name, "exsh") == 0 ||
        strcmp(call_name, "sh") == 0 ||
        strcmp(call_name, "shell") == 0) {
        return exsh_main(argc, argv);
    }

    if (&smallclueMain != NULL && &smallclueFindApplet != NULL) {
        if (strcmp(call_name, "smallclue") == 0 || smallclueFindApplet(call_name) != NULL) {
            return smallclueMain(argc, argv);
        }
    }

    return exsh_main(argc, argv);
}

static void shellSessionTerminalClosed(void *arg) {
    smallclueUtmpTerminalClosed(((ShellSessionContext *)arg)->session_id);
}

static void *shellRunSessionThread(void *arg) {
    ShellSessionContext *ctx = (ShellSessionContext *)arg;
    if (!ctx) {
        return NULL;
    }
    PSCALRuntimeContext *prev_runtime_ctx = NULL;
    bool runtime_ctx_swapped = false;
    if (PSCALRuntimeGetCurrentRuntimeContext) {
        prev_runtime_ctx = PSCALRuntimeGetCurrentRuntimeContext();
    }
    if (PSCALRuntimeSetCurrentRuntimeContext && ctx->runtime_ctx) {
        PSCALRuntimeSetCurrentRuntimeContext(ctx->runtime_ctx);
        runtime_ctx_swapped = true;
        if (getenv("PSCALI_VPROC_DEBUG")) {
            shellDebugLogf("[session] id=%llu runtime_ctx=%p\n",
                           (unsigned long long)ctx->session_id,
                           (void *)ctx->runtime_ctx);
        }
    }
    int status = 255;
    int kernel_pid = vprocEnsureKernelPid();
    VProcSessionStdio *session_stdio = vprocSessionStdioCreate();
    if (!session_stdio) {
        vprocSessionPtyUnregister(ctx->session_id);
        shellCloseSessionFds(ctx);
        shellSessionNotifyExit(ctx->session_id, status);
        shellFreeArgv(ctx->argv, ctx->argc);
        free(ctx);
        if (runtime_ctx_swapped && PSCALRuntimeSetCurrentRuntimeContext) {
            PSCALRuntimeSetCurrentRuntimeContext(prev_runtime_ctx);
        }
        return NULL;
    }
    if (vprocSessionStdioInitWithPty(session_stdio,
                                     ctx->pty_slave,
                                     ctx->pty_master,
                                     ctx->session_id,
                                     kernel_pid) != 0) {
        vprocSessionStdioDestroy(session_stdio);
        shellCloseSessionFds(ctx);
        shellSessionNotifyExit(ctx->session_id, status);
        shellFreeArgv(ctx->argv, ctx->argc);
        free(ctx);
        if (runtime_ctx_swapped && PSCALRuntimeSetCurrentRuntimeContext) {
            PSCALRuntimeSetCurrentRuntimeContext(prev_runtime_ctx);
        }
        return NULL;
    }
    vprocSessionStdioActivate(session_stdio);
    if (PSCALRuntimeSetCurrentRuntimeStdio) {
        PSCALRuntimeSetCurrentRuntimeStdio(session_stdio);
    }
    if (shellIoDebugEnabled()) {
        shellDebugLogf("[session-io] activate id=%llu stdio=%p pty_active=%d\n",
                       (unsigned long long)ctx->session_id,
                       (void *)session_stdio,
                       session_stdio->pty_active ? 1 : 0);
    }
    if (getenv("PSCALI_VPROC_DEBUG")) {
        shellDebugLogf("[session] id=%llu stdio=%p pty_slave=%p pty_master=%p\n",
                       (unsigned long long)ctx->session_id,
                       (void *)session_stdio,
                       (void *)session_stdio->pty_slave,
                       (void *)session_stdio->pty_master);
    }
    if (pscalRuntimeRegisterShellThread) {
        pscalRuntimeRegisterShellThread(ctx->session_id, pthread_self());
    }
    ctx->pty_slave = NULL;
    ctx->pty_master = NULL;

    ShellRuntimeState *session_ctx = NULL;
    bool session_ctx_owned = false;
    if (pscalRuntimeShellContextForSession) {
        session_ctx = pscalRuntimeShellContextForSession(ctx->session_id);
    }
    if (!session_ctx) {
        session_ctx = shellRuntimeCreateContext();
        session_ctx_owned = (session_ctx != NULL);
    }
    /* In a handler, since exit() on this thread is pthread_exit in the app, and a
     * shell that ended that way is still a terminal that ended. */
    pthread_cleanup_push(shellSessionTerminalClosed, ctx);
    if (session_ctx) {
        ShellRuntimeState *prev_ctx = shellRuntimeActivateContext(session_ctx);
        shellRuntimeInitSignals();
        status = shellRunSessionArgv(ctx->argc, ctx->argv);
        shellRuntimeActivateContext(prev_ctx);
        if (session_ctx_owned) {
            shellRuntimeDestroyContext(session_ctx);
        }
    }
    pthread_cleanup_pop(1);

    if (PSCALRuntimeSetCurrentRuntimeStdio) {
        PSCALRuntimeSetCurrentRuntimeStdio(NULL);
    }
    if (session_stdio) {
        vprocSessionStdioActivate(NULL);
        vprocSessionStdioDestroy(session_stdio);
    }

    shellSessionNotifyExit(ctx->session_id, status);
    shellFreeArgv(ctx->argv, ctx->argc);
    free(ctx);
    if (runtime_ctx_swapped && PSCALRuntimeSetCurrentRuntimeContext) {
        PSCALRuntimeSetCurrentRuntimeContext(prev_runtime_ctx);
    }
    return NULL;
}

int PSCALRuntimeCreateShellSession(int argc,
                                   char **argv,
                                   uint64_t session_id,
                                   int *out_read_fd,
                                   int *out_write_fd) {
    if (argc <= 0 || !argv) {
        errno = EINVAL;
        return -1;
    }
    if (!out_read_fd || !out_write_fd) {
        errno = EINVAL;
        return -1;
    }
    *out_read_fd = -1;
    *out_write_fd = -1;

#if PSCAL_HAS_RUNTIME_INTERPOSE_BOOTSTRAP
    PSCALRuntimeInterposeBootstrap();
#else
    if (PSCALRuntimeInterposeBootstrap) {
        PSCALRuntimeInterposeBootstrap();
    }
#endif
    (void)vprocEnsureKernelPid();

    if (shellIoDebugEnabled()) {
        shellDebugLogf("[session-io] create id=%llu argc=%d argv0=%s\n",
                       (unsigned long long)session_id,
                       argc,
                       (argc > 0 && argv && argv[0]) ? argv[0] : "(null)");
    }
    struct pscal_fd *pty_master = NULL;
    struct pscal_fd *pty_slave = NULL;
    int pty_num = -1;
    int pty_err = pscalPtyOpenMaster(O_RDWR, &pty_master, &pty_num);
    if (pty_err < 0) {
        errno = pscalCompatErrno(pty_err);
        return -1;
    }
    pty_err = pscalPtyUnlock(pty_master);
    if (pty_err < 0) {
        if (pty_master) pscal_fd_close(pty_master);
        errno = pscalCompatErrno(pty_err);
        return -1;
    }
    pty_err = pscalPtyOpenSlave(pty_num, O_RDWR, &pty_slave);
    if (pty_err < 0) {
        if (pty_master) pscal_fd_close(pty_master);
        errno = pscalCompatErrno(pty_err);
        return -1;
    }

    ShellSessionContext *ctx = (ShellSessionContext *)calloc(1, sizeof(ShellSessionContext));
    if (!ctx) {
        errno = ENOMEM;
        if (pty_master) pscal_fd_close(pty_master);
        if (pty_slave) pscal_fd_close(pty_slave);
        return -1;
    }
    ctx->argc = argc;
    ctx->pty_master = pty_master;
    ctx->pty_slave = pty_slave;
    ctx->session_id = session_id;
    ctx->runtime_ctx = PSCALRuntimeGetCurrentRuntimeContext
        ? PSCALRuntimeGetCurrentRuntimeContext()
        : NULL;
    if (shellIoDebugEnabled()) {
        shellDebugLogf("[session-io] setup id=%llu ctx=%p pty=(%p,%p)\n",
                       (unsigned long long)session_id,
                       (void *)ctx->runtime_ctx,
                       (void *)pty_master,
                       (void *)pty_slave);
    }
    ctx->argv = shellCopyArgv(argc, argv);
    if (!ctx->argv) {
        shellCloseSessionFds(ctx);
        free(ctx);
        errno = ENOMEM;
        return -1;
    }

    if (PSCALRuntimeRegisterSessionContext) {
        PSCALRuntimeRegisterSessionContext(session_id);
    }
    vprocSessionPtyRegister(session_id, pty_slave, pty_master);

    pthread_t thread;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    size_t stack_size = (size_t)SHELL_SESSION_THREAD_STACK_SZ;
    if (stack_size < (size_t)PTHREAD_STACK_MIN) {
        stack_size = (size_t)PTHREAD_STACK_MIN;
    }
    int attr_err = pthread_attr_setstacksize(&attr, stack_size);
    int err = vprocHostPthreadCreate(&thread, attr_err == 0 ? &attr : NULL, shellRunSessionThread, ctx);
    pthread_attr_destroy(&attr);
    if (err != 0) {
        if (PSCALRuntimeUnregisterSessionContext) {
            PSCALRuntimeUnregisterSessionContext(session_id);
        }
        vprocSessionPtyUnregister(session_id);
        shellFreeArgv(ctx->argv, ctx->argc);
        shellCloseSessionFds(ctx);
        free(ctx);
        errno = err;
        return -1;
    }
    pthread_detach(thread);
    *out_read_fd = -1;
    *out_write_fd = -1;
    if (shellIoDebugEnabled()) {
        shellDebugLogf("[session-io] launched id=%llu\n",
                       (unsigned long long)session_id);
    }
    return 0;
}
#else
int PSCALRuntimeCreateShellSession(int argc,
                                   char **argv,
                                   uint64_t session_id,
                                   int *out_read_fd,
                                   int *out_write_fd) {
    (void)argc;
    (void)argv;
    (void)session_id;
    (void)out_read_fd;
    (void)out_write_fd;
    errno = ENOTSUP;
    return -1;
}
#endif

#if defined(PSCAL_TARGET_IOS) && EXSH_HOST_TERMINAL && !defined(PSCAL_NO_CLI_ENTRYPOINTS)
/* The iOS build run on a Mac, at a host terminal. The shell runs on a terminal of the app's kind,
 * a vproc pty, which does the line discipline, Ctrl-C and job control as in a tab (L20), and this
 * is the view in front of it, as a tab's is: the host terminal is raw, its keys go in as typed,
 * the pty's output comes out, and its size follows the host's. The vproc shims are force-included
 * here, so everything that has to reach the host goes through vproc's host calls. */
#pragma push_macro("ioctl")
#pragma push_macro("isatty")
#undef ioctl
#undef isatty
/* The system headers came after the shims, so they declared these under the shims' names. */
extern int ioctl(int fd, unsigned long request, ...);
extern int isatty(int fd);

static volatile sig_atomic_t gHostBridgeResized = 0;

static void hostBridgeOnResize(int sig) {
    (void)sig;
    gHostBridgeResized = 1;
}

static void hostBridgeOutput(uint64_t session_id, const unsigned char *data, size_t len, void *context) {
    (void)session_id;
    (void)context;
    while (len > 0) {
        ssize_t n = vprocHostWrite(STDOUT_FILENO, data, len);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return;
        }
        data += n;
        len -= (size_t)n;
    }
}

static void hostBridgeSendSize(void) {
    struct winsize ws;
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0 && ws.ws_col > 0 && ws.ws_row > 0) {
        (void)vprocSetSessionWinsize(EXSH_HOST_BRIDGE_SESSION_ID, ws.ws_col, ws.ws_row);
    }
}

/* An interactive start: no command string, script or operand, only options. */
static bool hostBridgeWanted(int argc, char **argv) {
    if (!isatty(STDIN_FILENO) || !isatty(STDOUT_FILENO)) {
        return false;
    }
    for (int i = 1; i < argc; ++i) {
        if (!argv[i] || argv[i][0] != '-' || strcmp(argv[i], "-c") == 0 || strcmp(argv[i], "--") == 0 ||
            strcmp(argv[i], "-s") == 0) {
            return false;
        }
    }
    return true;
}

static int hostBridgeRun(int argc, char **argv) {
    struct termios saved;
    const bool have_saved = tcgetattr(STDIN_FILENO, &saved) == 0;
    if (have_saved) {
        struct termios raw = saved;
        cfmakeraw(&raw);
        (void)tcsetattr(STDIN_FILENO, TCSANOW, &raw);
    }
    struct sigaction resize;
    memset(&resize, 0, sizeof(resize));
    resize.sa_handler = hostBridgeOnResize;
    sigemptyset(&resize.sa_mask);
    (void)vprocHostSigaction(SIGWINCH, &resize, NULL);

    vprocSessionSetOutputHandler(EXSH_HOST_BRIDGE_SESSION_ID, hostBridgeOutput, NULL);
    hostBridgeSendSize();
    int read_fd = -1;
    int write_fd = -1;
    if (PSCALRuntimeCreateShellSession(argc, argv, EXSH_HOST_BRIDGE_SESSION_ID, &read_fd, &write_fd) != 0) {
        if (have_saved) {
            (void)tcsetattr(STDIN_FILENO, TCSANOW, &saved);
        }
        fprintf(stderr, "exsh: cannot start a terminal session: %s\n", strerror(errno));
        return 127;
    }
    hostBridgeSendSize();

    int status = 0;
    for (;;) {
        pthread_mutex_lock(&gHostBridgeMu);
        const bool done = gHostBridgeDone;
        status = gHostBridgeStatus;
        pthread_mutex_unlock(&gHostBridgeMu);
        if (done) {
            break;
        }
        if (gHostBridgeResized) {
            gHostBridgeResized = 0;
            hostBridgeSendSize();
        }
        struct pollfd pfd = {.fd = STDIN_FILENO, .events = POLLIN, .revents = 0};
        const int ready = vprocHostPoll(&pfd, 1, 100);
        if (ready <= 0) {
            continue;
        }
        unsigned char keys[512];
        const ssize_t n = vprocHostRead(STDIN_FILENO, keys, sizeof(keys));
        if (n > 0) {
            (void)vprocSessionWriteToMasterMode(EXSH_HOST_BRIDGE_SESSION_ID, keys, (size_t)n, true);
        } else if (n == 0 || (errno != EINTR && errno != EAGAIN)) {
            /* The host terminal went: the shell's terminal hangs up, as on Linux. */
            (void)vprocTerminateSessionById(EXSH_HOST_BRIDGE_SESSION_ID);
            status = 128 + SIGHUP;
            break;
        }
    }
    vprocSessionClearOutputHandler(EXSH_HOST_BRIDGE_SESSION_ID);
    if (have_saved) {
        (void)tcsetattr(STDIN_FILENO, TCSANOW, &saved);
    }
    return status;
}

#pragma pop_macro("isatty")
#pragma pop_macro("ioctl")
#endif
