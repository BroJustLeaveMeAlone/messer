#ifndef MESSER_PROCESS_H
#define MESSER_PROCESS_H

/* Run a program and wait for it. argv is NULL-terminated; argv[0] is looked
   up on PATH. If stdout_path / stderr_path are given, that output goes to
   those files. Returns the exit code, or -1 if the program couldn't start. */
int run_process(const char *const *argv, const char *stdout_path, const char *stderr_path);

/* A fresh path in the system temp directory: <tmp>/messer-<pid>-<n><suffix> */
char *temp_path(const char *suffix);

/* Set an environment variable for this process and its children. */
void set_env(const char *name, const char *value);

#ifdef _WIN32
#define EXE_SUFFIX ".exe"
#else
#define EXE_SUFFIX ""
#endif

#endif
