#ifndef MESSER_AUDIT_H
#define MESSER_AUDIT_H

#include <stdio.h>

#include "ast.h"

/* messer audit: the security-relevant spots of a checked program (see
   audit.c). Returns 1 when something high or medium was found. */
int audit_report(Module *m, bool all, bool release, FILE *out);

#endif
