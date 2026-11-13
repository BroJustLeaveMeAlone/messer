#include "process.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "common.h"

#ifdef _WIN32

#include <windows.h>

/* Quote one argument following the rules the C runtime uses to split a
   command line (backslashes only matter before a quote). */
static void quote_arg(StrBuf *sb, const char *a) {
    if (*a && !strpbrk(a, " \t\n\v\"")) {
        sb_puts(sb, a);
        return;
    }
    sb_putc(sb, '"');
    for (const char *p = a;; p++) {
        int backslashes = 0;
        while (*p == '\\') {
            backslashes++;
            p++;
        }
        if (!*p) {
            for (int i = 0; i < backslashes * 2; i++) sb_putc(sb, '\\');
            break;
        }
        if (*p == '"') {
            for (int i = 0; i < backslashes * 2 + 1; i++) sb_putc(sb, '\\');
        } else {
            for (int i = 0; i < backslashes; i++) sb_putc(sb, '\\');
        }
        sb_putc(sb, *p);
    }
    sb_putc(sb, '"');
}

static HANDLE open_for_child(const char *path) {
    SECURITY_ATTRIBUTES sa = {sizeof sa, NULL, TRUE};
    return CreateFileA(path, GENERIC_WRITE, FILE_SHARE_READ, &sa, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
}

int run_process(const char *const *argv, const char *stdout_path, const char *stderr_path) {
    StrBuf cmd = {0};
    for (int i = 0; argv[i]; i++) {
        if (i) sb_putc(&cmd, ' ');
        quote_arg(&cmd, argv[i]);
    }

    STARTUPINFOA si;
    memset(&si, 0, sizeof si);
    si.cb = sizeof si;
    HANDLE out = INVALID_HANDLE_VALUE, err = INVALID_HANDLE_VALUE;
    if (stdout_path || stderr_path) {
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
        si.hStdOutput = GetStdHandle(STD_OUTPUT_HANDLE);
        si.hStdError = GetStdHandle(STD_ERROR_HANDLE);
        if (stdout_path) si.hStdOutput = out = open_for_child(stdout_path);
        if (stderr_path && stdout_path && strcmp(stderr_path, stdout_path) == 0)
            si.hStdError = out; /* same file: share one handle (a second open would fail) */
        else if (stderr_path)
            si.hStdError = err = open_for_child(stderr_path);
    }

    PROCESS_INFORMATION pi;
    BOOL ok = CreateProcessA(NULL, cmd.data, NULL, NULL, TRUE, 0, NULL, NULL, &si, &pi);
    sb_free(&cmd);
    int code = -1;
    if (ok) {
        WaitForSingleObject(pi.hProcess, INFINITE);
        DWORD exit_code = 0;
        GetExitCodeProcess(pi.hProcess, &exit_code);
        code = (int)exit_code;
        CloseHandle(pi.hProcess);
        CloseHandle(pi.hThread);
    }
    if (out != INVALID_HANDLE_VALUE) CloseHandle(out);
    if (err != INVALID_HANDLE_VALUE) CloseHandle(err);
    return code;
}

char *temp_path(const char *suffix) {
    static int counter;
    char dir[MAX_PATH + 1];
    DWORD n = GetTempPathA(sizeof dir, dir);
    if (n == 0 || n > MAX_PATH) strcpy(dir, ".\\");
    StrBuf sb = {0};
    sb_printf(&sb, "%smesser-%lu-%d%s", dir, (unsigned long)GetCurrentProcessId(), ++counter, suffix);
    return sb.data;
}

void set_env(const char *name, const char *value) { SetEnvironmentVariableA(name, value); }

#else /* POSIX */

#include <fcntl.h>
#include <sys/wait.h>
#include <unistd.h>

int run_process(const char *const *argv, const char *stdout_path, const char *stderr_path) {
    fflush(stdout);
    fflush(stderr);
    pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        if (stdout_path) {
            int fd = open(stdout_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
            if (fd >= 0) dup2(fd, 1);
        }
        if (stderr_path) {
            int fd = open(stderr_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
            if (fd >= 0) dup2(fd, 2);
        }
        execvp(argv[0], (char *const *)argv);
        _exit(127);
    }
    int status;
    if (waitpid(pid, &status, 0) < 0) return -1;
    if (WIFEXITED(status)) {
        int code = WEXITSTATUS(status);
        return code == 127 ? -1 : code;
    }
    if (WIFSIGNALED(status)) return 128 + WTERMSIG(status);
    return -1;
}

char *temp_path(const char *suffix) {
    static int counter;
    const char *dir = getenv("TMPDIR");
    if (!dir || !*dir) dir = "/tmp";
    StrBuf sb = {0};
    sb_printf(&sb, "%s/messer-%ld-%d%s", dir, (long)getpid(), ++counter, suffix);
    return sb.data;
}

void set_env(const char *name, const char *value) { setenv(name, value, 1); }

#endif
