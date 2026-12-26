#ifndef SHELL_CODEGEN_H
#define SHELL_CODEGEN_H

#include <stdbool.h>

#include "shell/ast.h"
#include "compiler/bytecode.h"

#ifdef __cplusplus
extern "C" {
#endif

/* False when some of the program has no bytecode, which has been reported: it must not run. */
bool shellCompile(const ShellProgram *program, BytecodeChunk *chunk);

/* For the text of a substitution, before it is compiled. Run as a job, it is in `{ } &`. */
void shellProgramMarkFileRead(ShellProgram *program, bool as_job);

#ifdef __cplusplus
}
#endif

#endif /* SHELL_CODEGEN_H */
