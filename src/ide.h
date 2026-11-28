#ifndef MESSER_IDE_H
#define MESSER_IDE_H

#include <stdio.h>

#include "ast.h"

/* messer ide: every name in the main file with its kind, type, definition
   and documentation, as JSON (see ide.c). The module must be checked. */
void ide_report(Module *m, Arena *arena, FILE *out);

#endif
