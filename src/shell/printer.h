#ifndef SHELL_PRINTER_H
#define SHELL_PRINTER_H

#include "shell/ast.h"

/* A function's body as text that defines it again, laid out as `declare -f` shows it: from the `{` of its body to the
 * `}`, without its name. The caller frees it. */
char *shellFunctionText(const ShellFunction *function);

#endif
