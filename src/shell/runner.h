#ifndef SHELL_RUNNER_H
#define SHELL_RUNNER_H

#include <stdbool.h>

#include "core/globals.h"
#if defined(PSCAL_TARGET_IOS)
#include "common/path_virtualization.h"
#endif

#ifdef __cplusplus
extern "C" {
#endif

typedef struct ShellRunOptions {
    int dump_ast_json;
    int dump_bytecode;
    int dump_bytecode_only;
    int no_cache;
    int vm_trace_head;
    bool quiet;
    bool verbose_errors;
    bool exit_on_signal;
    bool suppress_warnings;
    /* -n: only what the parser says about it. */
    bool parse_only;
    /* eval and source: the source runs as part of the caller, not with a copy of its state. */
    bool share_runtime_context;
    /* In its own context all the same, with the function's locals to read. */
    bool inherit_locals;
    /* $(...), <(...) or >(...): a lone `<file` for its text is what the file holds. */
    bool is_substitution;
    /* And it is in `{ } &`, as iOS starts <(...). */
    bool runs_as_job;
    /* A line at the prompt or the startup file: what it sets outlasts its context. */
    bool keep_line_state;
    /* eval, $(...) and <(...): the text's lines count on from the command holding it. */
    int first_line;
    const char *frontend_path;
    /* --bundle (core/bundle.h): compile the script and write it, with its text, to this
     * executable path instead of running it. */
    const char *bundle_out;
    /* This executable is a bundle: run the chunk it carries, as a cache hit runs (the text
     * given is the script's own, parsed for what goes on after a discarded command). */
    const struct PscalBundle *bundle;
    /* --native: the script's code translated to C and compiled (desktop). */
    bool native;
    /* --build: the bundle written for bundle_out also carries that C, compiled. */
    bool build;
} ShellRunOptions;

typedef struct ShellSymbolTableScope {
    HashTable *saved_global;
    HashTable *saved_const_global;
    HashTable *saved_procedure_table;
    HashTable *saved_current_procedure_table;
    HashTable *new_global;
    HashTable *new_const_global;
    HashTable *new_procedure_table;
    bool active;
} ShellSymbolTableScope;

void shellSymbolTableScopeInit(ShellSymbolTableScope *scope);
bool shellSymbolTableScopePush(ShellSymbolTableScope *scope);
void shellSymbolTableScopePop(ShellSymbolTableScope *scope);
bool shellSymbolTableScopeIsActive(void);

/* The script this shell runs, which sits under its calls as "main". */
void shellRuntimeSetScriptName(const char *path);
const char *shellRuntimeGetScriptName(void);
/* What a shell started as a command on this thread takes over from its caller is the environment only. */
void *shellRuntimeCallerPutAside(void);
void shellRuntimeCallerBack(void *saved);

bool shellTextIsFunction(const char *text, const char *name);
int shellRunSource(const char *source,
                   const char *path,
                   const ShellRunOptions *options,
                   bool *out_exit_requested);
#if defined(PSCAL_TARGET_IOS)
int shellMaybeExecShebangTool(const char *path, char *const *argv, char ***other);
#endif

#ifdef __cplusplus
}
#endif

#endif /* SHELL_RUNNER_H */
