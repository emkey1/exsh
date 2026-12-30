/* Commands back as text, in the layout of bash's `declare -f`: a level is four blanks, and each word stands as it was
 * written. */
#include "shell/printer.h"
#include "common/stack_guard.h"
#include <ctype.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    char *text;
    size_t length;
    size_t capacity;
    int depth;
    /* The bodies of here-documents, which come after the line that their commands are on. */
    const ShellRedirection *waiting[16];
    size_t waiting_count;
    bool failed;
} Printer;

static void put(Printer *out, const char *text) {
    const size_t len = text ? strlen(text) : 0;
    if (out->length + len + 1 > out->capacity) {
        size_t capacity = out->capacity ? out->capacity : 256;
        while (capacity < out->length + len + 1) {
            capacity *= 2;
        }
        char *grown = (char *)realloc(out->text, capacity);
        if (!grown) {
            out->failed = true;
            return;
        }
        out->text = grown;
        out->capacity = capacity;
    }
    if (len > 0) {
        memcpy(out->text + out->length, text, len);
    }
    out->length += len;
    out->text[out->length] = '\0';
}

static void putIndent(Printer *out) {
    for (int i = 0; i < out->depth; ++i) {
        put(out, "    ");
    }
}

/* What ends a here-document, without its quotes. */
static void putDelimiter(Printer *out, const ShellRedirection *redir) {
    const ShellWord *word = shellRedirectionGetWordTarget(redir);
    for (const char *at = word && word->written ? word->written : ""; *at; ++at) {
        if (*at != '\'' && *at != '"' && *at != '\\') {
            const char one[2] = {*at, '\0'};
            put(out, one);
        }
    }
}

static void putHereDocuments(Printer *out) {
    for (size_t i = 0; i < out->waiting_count; ++i) {
        const char *body = shellRedirectionGetHereDocument(out->waiting[i]);
        const size_t len = body ? strlen(body) : 0;
        if (i == 0) {
            put(out, "\n");
        }
        put(out, body);
        if (len > 0 && body[len - 1] != '\n') {
            put(out, "\n");
        }
        putDelimiter(out, out->waiting[i]);
        put(out, "\n");
    }
    out->waiting_count = 0;
}

static void newLine(Printer *out) {
    put(out, "\n");
    putIndent(out);
}

/* The `;` behind a command, which one that ends in `&` or in a here-document's text doesn't take. */
static void putSemicolon(Printer *out) {
    if (out->waiting_count > 0) {
        putHereDocuments(out);
    } else if (out->length > 0 && out->text[out->length - 1] != '&' && out->text[out->length - 1] != '\n') {
        put(out, ";");
    }
}

static void putWord(Printer *out, const ShellWord *word) {
    if (word) {
        put(out, word->written ? word->written : word->text);
    }
}

static void putWords(Printer *out, const ShellWordArray *words, size_t from, const char *between) {
    for (size_t i = from; i < words->count; ++i) {
        if (i > from) {
            put(out, between);
        }
        putWord(out, words->items[i]);
    }
}

static const char *redirectionSign(ShellRedirectionType type) {
    switch (type) {
        case SHELL_REDIRECT_INPUT: return "< ";
        case SHELL_REDIRECT_READ_WRITE: return "<> ";
        case SHELL_REDIRECT_OUTPUT: return "> ";
        case SHELL_REDIRECT_APPEND: return ">> ";
        case SHELL_REDIRECT_HEREDOC: return "<<";
        case SHELL_REDIRECT_HERE_STRING: return "<<< ";
        case SHELL_REDIRECT_DUP_INPUT: return "<&";
        case SHELL_REDIRECT_DUP_OUTPUT: return ">&";
        case SHELL_REDIRECT_CLOBBER: return ">| ";
        case SHELL_REDIRECT_OUTPUT_AND_ERROR: return "&> ";
        case SHELL_REDIRECT_APPEND_OUTPUT_AND_ERROR: return "&>> ";
    }
    return "";
}

static void putRedirections(Printer *out, const ShellRedirectionArray *redirections, bool first) {
    for (size_t i = 0; redirections && i < redirections->count; ++i) {
        const ShellRedirection *redir = redirections->items[i];
        if (i > 0 || !first) {
            put(out, " ");
        }
        if (redir->io_number) {
            put(out, redir->io_number);
        } else if (redir->type == SHELL_REDIRECT_DUP_OUTPUT) {
            put(out, "1");
        } else if (redir->type == SHELL_REDIRECT_DUP_INPUT) {
            put(out, "0");
        }
        put(out, redirectionSign(redir->type));
        put(out, redir->strips_tabs ? "-" : "");
        const ShellWord *target = shellRedirectionGetWordTarget(redir);
        if (target) {
            putWord(out, target);
        } else {
            put(out, shellRedirectionGetDupTarget(redir));
        }
        if (redir->type == SHELL_REDIRECT_HEREDOC) {
            if (out->waiting_count < sizeof(out->waiting) / sizeof(out->waiting[0])) {
                out->waiting[out->waiting_count++] = redir;
            } else {
                out->failed = true;
            }
        }
    }
}

static void putCommand(Printer *out, const ShellCommand *command);

static void putPipeline(Printer *out, const ShellPipeline *pipeline) {
    if (pipeline->timed) {
        put(out, pipeline->time_posix ? "time -p " : "time ");
    }
    if (shellPipelineHasExplicitNegation(pipeline)) {
        put(out, "! ");
    }
    for (size_t i = 0; i < pipeline->command_count; ++i) {
        if (i > 0) {
            put(out, shellPipelineGetMergeStderr(pipeline, i - 1) ? " 2>&1 |" : " |");
            if (out->waiting_count > 0) {
                putHereDocuments(out);
                put(out, " ");
            }
            put(out, " ");
        }
        putCommand(out, pipeline->commands[i]);
    }
}

/* A list, each command on a line of its own but for one behind a job, from where the text stands. */
static void putProgram(Printer *out, const ShellProgram *program) {
    for (size_t i = 0; program && i < program->commands.count; ++i) {
        const ShellCommand *command = program->commands.items[i];
        const bool last = i + 1 == program->commands.count;
        putCommand(out, command);
        if (command->exec.runs_in_background) {
            put(out, " &");
            if (out->waiting_count > 0) {
                putHereDocuments(out);
                put(out, " ");
            }
            put(out, last ? "" : " ");
        } else if (!last) {
            putSemicolon(out);
            newLine(out);
        }
    }
}

/* The list one level further in, and then a new line for the word that ends it. */
static void putBlock(Printer *out, const ShellProgram *program, bool separated) {
    out->depth++;
    newLine(out);
    putProgram(out, program);
    out->depth--;
    if (separated || out->waiting_count > 0) {
        putSemicolon(out);
    }
    newLine(out);
}

/* Between `if` and `then`. */
static void putCondition(Printer *out, const ShellCommand *command) {
    if (command->type == SHELL_COMMAND_BRACE_GROUP && command->data.brace_group.is_condition) {
        putProgram(out, command->data.brace_group.body);
    } else {
        putCommand(out, command);
        put(out, command->exec.runs_in_background ? " &" : "");
    }
    putSemicolon(out);
}

static void putLoop(Printer *out, const ShellLoop *loop) {
    if (loop->is_cstyle_for) {
        put(out, "for ((");
        put(out, loop->cstyle_init);
        put(out, "; ");
        put(out, loop->cstyle_condition);
        put(out, "; ");
        put(out, loop->cstyle_update);
        put(out, "))");
        newLine(out);
        put(out, "do");
    } else if (loop->is_for) {
        put(out, loop->is_select ? "select " : "for ");
        putWord(out, loop->for_variable);
        put(out, " in ");
        for (size_t i = 0; i < loop->for_values.count; ++i) {
            put(out, i > 0 ? " " : "");
            /* A loop that names no list goes over the arguments. */
            if (loop->for_values.items[i]->written) {
                putWord(out, loop->for_values.items[i]);
            } else {
                put(out, "\"$@\"");
            }
        }
        put(out, ";");
        newLine(out);
        put(out, "do");
    } else {
        put(out, loop->is_until ? "until " : "while ");
        putCondition(out, loop->condition);
        put(out, " do");
    }
    putBlock(out, loop->body, true);
    put(out, "done");
}

static void putConditional(Printer *out, const ShellConditional *conditional) {
    put(out, "if ");
    putCondition(out, conditional->condition);
    put(out, " then");
    putBlock(out, conditional->then_branch, true);
    if (conditional->else_branch) {
        put(out, "else");
        putBlock(out, conditional->else_branch, true);
    }
    put(out, "fi");
}

static void putCase(Printer *out, const ShellCase *case_stmt) {
    put(out, "case ");
    putWord(out, case_stmt->subject);
    put(out, " in ");
    out->depth++;
    for (size_t i = 0; i < case_stmt->clauses.count; ++i) {
        const ShellCaseClause *clause = case_stmt->clauses.items[i];
        newLine(out);
        putWords(out, &clause->patterns, 0, " | ");
        put(out, ")");
        if (clause->body && clause->body->commands.count > 0) {
            putBlock(out, clause->body, false);
        } else {
            put(out, "\n");
            newLine(out);
        }
        put(out, clause->terminator == SHELL_CASE_FALL_THROUGH ? ";&" : clause->terminator == SHELL_CASE_TEST_NEXT ? ";;&" : ";;");
    }
    out->depth--;
    newLine(out);
    put(out, "esac");
}

static void putGroup(Printer *out, const ShellProgram *body) {
    put(out, "{ ");
    putBlock(out, body, false);
    put(out, "}");
}

/* A body that is no group is shown in one. */
static void putFunctionBody(Printer *out, const ShellProgram *body) {
    const ShellCommand *only = body && body->commands.count == 1 ? body->commands.items[0] : NULL;
    if (only && only->type == SHELL_COMMAND_BRACE_GROUP) {
        putCommand(out, only);
    } else {
        putGroup(out, body);
    }
}

static void putCommand(Printer *out, const ShellCommand *command) {
    if (!command || pscalStackLow()) {
        out->failed = true;
        return;
    }
    const ShellRedirectionArray *redirections = shellCommandGetRedirections(command);
    bool first = false;
    switch (command->type) {
        case SHELL_COMMAND_SIMPLE:
            putWords(out, &command->data.simple.words, 0, " ");
            first = command->data.simple.words.count == 0;
            break;
        case SHELL_COMMAND_ARITHMETIC:
            put(out, "((");
            put(out, command->data.arithmetic.expression);
            put(out, "))");
            break;
        case SHELL_COMMAND_PIPELINE:
            putPipeline(out, command->data.pipeline);
            return;
        case SHELL_COMMAND_LOGICAL:
            for (size_t i = 0; i < command->data.logical->count; ++i) {
                if (i > 0) {
                    put(out, command->data.logical->connectors[i] == SHELL_LOGICAL_AND ? " && " : " || ");
                    if (out->waiting_count > 0) {
                        putHereDocuments(out);
                        put(out, " ");
                    }
                }
                putPipeline(out, command->data.logical->pipelines[i]);
            }
            return;
        case SHELL_COMMAND_SUBSHELL:
            put(out, "( ");
            putProgram(out, command->data.subshell.body);
            if (out->waiting_count > 0) {
                putHereDocuments(out);
            }
            put(out, " )");
            break;
        case SHELL_COMMAND_BRACE_GROUP:
            putGroup(out, command->data.brace_group.body);
            break;
        case SHELL_COMMAND_LOOP:
            putLoop(out, command->data.loop);
            break;
        case SHELL_COMMAND_CONDITIONAL:
            putConditional(out, command->data.conditional);
            break;
        case SHELL_COMMAND_CASE:
            putCase(out, command->data.case_stmt);
            break;
        case SHELL_COMMAND_FUNCTION: {
            const ShellFunction *function = command->data.function;
            put(out, "function ");
            put(out, function->name);
            put(out, " () ");
            newLine(out);
            putFunctionBody(out, function->body);
            break;
        }
    }
    putRedirections(out, redirections, first);
}

char *shellFunctionText(const ShellFunction *function) {
    Printer out = {0};
    putFunctionBody(&out, function->body);
    if (out.failed) {
        free(out.text);
        return NULL;
    }
    return out.text;
}
